#!/usr/bin/env python3
"""Shared Windows/Linux build: python tools/build.py [sqlite] [xtp] ..."""
from __future__ import annotations

import argparse
import hashlib
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import gen_tcc_resources as vfs
from build_provenance import file_digest, source_digest, write_metadata
from compiler_paths import linux_tcc_triplet
from xs_extensions import ROOT, host_header, load_registry, select_extensions


def source_revision() -> str:
    """Permit a verifiable source-archive revision on build-only servers."""
    override = os.environ.get("XS_BUILD_COMMIT", "").strip()
    if override:
        if re.fullmatch(r"[0-9a-fA-F]{7,40}", override) is None:
            raise ValueError("XS_BUILD_COMMIT must contain 7 to 40 hexadecimal characters")
        return override.lower()
    try:
        value = subprocess.check_output(["git", "rev-parse", "--short", "HEAD"],
            text=True, cwd=ROOT, stderr=subprocess.DEVNULL).strip()
        if subprocess.run(["git", "diff", "--quiet", "HEAD", "--"],
            cwd=ROOT, stderr=subprocess.DEVNULL).returncode:
            value += "-dirty"
        return value
    except (OSError, subprocess.CalledProcessError):
        return "unknown"


def run(command: list[str], dry_run: bool = False) -> None:
    print(subprocess.list2cmdline(command) if os.name == "nt" else shlex.join(command),
          flush=True)
    if not dry_run:
        subprocess.run(command, cwd=ROOT, check=True)


def link(cc: str, objects: list[str], options: list[str], output: Path,
         symbols: bool = False) -> None:
    """Keep hundreds of object paths below Windows' process command limit."""
    response = output.parent / "link.rsp"
    response.write_text("\n".join('"' + path.replace("\\", "\\\\")
                                  .replace('"', '\\"') + '"' for path in objects)
                        + "\n", encoding="utf-8", newline="\n")
    run([cc, "@" + str(response), "-O2", *([] if symbols else ["-s"]), "-o", str(output), *options])


def split_symbols(cc: str, output: Path, directory: Path) -> dict:
    """Archive symbols by stripped executable digest, outside the site/pack inputs."""
    objcopy = subprocess.check_output([cc, "-print-prog-name=objcopy"], text=True).strip()
    debug = output.with_name(output.name + ".debug")
    run([objcopy, "--only-keep-debug", str(output), str(debug)])
    run([objcopy, "--strip-all", str(output)])
    archive = directory / "symbols" / file_digest(output) / debug.name
    publish(debug, archive)
    print(f"[build] archived {archive}", flush=True)
    return {"debug_sha256": file_digest(archive)}


def publish(source: Path, output: Path) -> None:
    """Keep the previous executable intact on compiler/linker/copy failure."""
    if source.resolve() == output.resolve():
        return
    output.parent.mkdir(parents=True, exist_ok=True)
    fd, name = tempfile.mkstemp(prefix="xs-publish-", suffix=".tmp", dir=output.parent)
    os.close(fd)
    temporary = Path(name)
    try:
        shutil.copy2(source, temporary)
        os.replace(temporary, output)
    finally:
        temporary.unlink(missing_ok=True)


def build(args: argparse.Namespace, selected: dict) -> Path:
    # A build must not mix SDK declarations with a locally patched vendor TU.
    # Older checkouts without a lock still retain their original build contract.
    if (ROOT / "lib/xrt_sources.lock.json").is_file():
        from sync_xrt import check_lock
        check_lock()
    if {'graphqlite', 'sqlite-vec'} & selected.keys():
        from vendor_sqlite_extensions import check_lock
        check_lock()
    platform = "windows" if os.name == "nt" else "linux"
    suffix = ".exe" if platform == "windows" else ""
    variant = "+".join(selected) or "default"
    # Large extension sets otherwise exceed Windows compiler/linker path limits.
    if len(variant) > 80:
        variant = "extensions-" + hashlib.sha256(variant.encode("utf-8")).hexdigest()[:32]
    memory_debug = getattr(args, "memory_debug", False)
    target = "xsd" if memory_debug else "xs"
    gui = target + "w.exe"
    directory = args.build_dir.resolve() / platform
    if memory_debug:
        directory /= target
    directory /= variant
    output = (args.output or ROOT / "release" / (target + suffix)).resolve()
    other = "xs" if memory_debug else "xsd"
    if output.name.lower() in {other + suffix, "xsw.exe", "xsdw.exe"}:
        raise ValueError(f"reserved output name for another variant: {output.name}")
    packer = directory / ("vfs_pack" + suffix)
    resources = directory / "tcc_builtin_resources.c"
    linked = directory / (target + suffix)
    source_hash = source_digest(ROOT) if not args.dry_run else ""
    print(f"[build] target={target} platform={platform} extensions={', '.join(selected) or '(none)'}",
          flush=True)
    print(f"[build] directory={directory}", flush=True)
    if not args.dry_run:
        directory.mkdir(parents=True, exist_ok=True)
        header = directory / "xs_build_extensions.h"
        content = host_header(selected)
        if not header.is_file() or header.read_text(encoding="utf-8") != content:
            header.write_text(content, encoding="utf-8", newline="\n")

    # vfs_pack 在构建机上即刻执行：musl 交叉场景下动态链会因宿主无 musl
    # loader 而 ENOENT（伪装成"文件不存在"），Linux 一律静态链
    run([args.cc, "tools/tcc_vfs_lzma_pack.c", "tcc/LzmaEnc.c", "tcc/LzFind.c",
         "tcc/CpuArch.c", "-I", "tcc", "-DZ7_ST", "-O2", "-s",
         *(["-static"] if platform == "linux" else []), "-o", str(packer)],
        args.dry_run)
    if args.dry_run:
        gen_cmd = [sys.executable, "tools/gen_tcc_resources.py", *selected,
             "--output", str(resources), "--pack-tool", str(packer), "--batch-pack"]
        if args.sysroot is not None:
            gen_cmd += ["--sysroot", str(args.sysroot)]
        run(gen_cmd, True)
    else:
        vfs.generate(selected, output=resources, pack_tool=packer, batch_pack=True,
                     sysroot=args.sysroot.resolve() if args.sysroot else None)

    flags = ["-I", str(ROOT / "lib"), "-I", str(ROOT / "tcc"),
             "-I", str(ROOT), "-I", str(directory), "-DCONFIG_TCC_BUILTIN_VFS"]
    flags.append(f"-DXS_MEMORY_DEBUG={int(memory_debug)}")
    if not memory_debug:
        flags.append("-DXRT_EXCLUDE_MEMORY_DEBUG=1")
    flags += [f"-D{entry['macro']}=1" for entry in selected.values()]
    # 特性宏：宿主编译也拉起扩展的完整声明闭包（unity TU 经 sources[].defines 同源）
    for entry in selected.values():
        features = entry.get("feature_macro", [])
        features = [features] if isinstance(features, str) else features
        flags += [f"-D{feature}=1" for feature in features]
    # 扩展可声明宿主编译所需的额外 include 目录（清单驱动，无逐库分支）
    flags += [f"-I{d}" for entry in selected.values()
              for d in entry.get("host_includes", [])]
    if args.sysroot is not None:
        flags.append('-DCONFIG_SYSROOT="/xsroot"')
    # 版本标识：commit / 构建日期 / 平台，注入启动横幅与 --version（见 xs_version.h）
    if not args.dry_run:
        commit = source_revision()
        flags.append(f'-DXS_BUILD_COMMIT="{commit}"')
        flags.append(f'-DXS_BUILD_DATE="{time.strftime("%Y-%m-%d")}"')
        flags.append(f'-DXS_BUILD_PLATFORM="{platform}"')
    if platform == "linux":
        triplet = "<compiler-triplet>" if args.dry_run else linux_tcc_triplet(args.cc)
        flags.append(f'-DCONFIG_TRIPLET="{triplet}"')
    objects: list[str] = []
    build_options = {"memory_debug": memory_debug, "compiler": args.cc,
                     "cflags": getattr(args, "cflag", []), "link_extra": args.link_extra or ""}
    symbols = getattr(args, "debug_symbols", False)
    if symbols:
        flags.append("-g1")

    def compile_source(source: str, name: str, extra: list[str],
                       lang: str = "c") -> None:
        obj = str(directory / (name + ".o"))
        run([args.cc, "-x", lang, "-c", source, *flags, "-O2", *extra,
             *getattr(args, "cflag", []), "-o", obj],
            args.dry_run)
        objects.append(obj)

    for name, entry in selected.items():
        for index, source in enumerate(entry["sources"]):
            # platforms 过滤：源可以声明只参与指定平台（如 webview 的 C++ 实现单元）
            if "platforms" in source and platform not in source["platforms"]:
                continue
            extra = ["-D" + value for value in source.get("defines", [])]
            compile_source(source["path"], f"extension-{name}-{index}",
                           extra + source.get("flags", []), source.get("lang", "c"))
    compile_source("main.c", "main", ["-Wall"])
    core = {
        "tcc-libtcc": "tcc/libtcc.c",
        "tcc-vfs": "tcc/tcc_builtin_vfs.c",
        "lzma-dec": "tcc/LzmaDec.c",
        "lzma-enc": ("tcc/LzmaEnc.c", "-DZ7_ST"),
        "lzma-find": ("tcc/LzFind.c", "-DZ7_ST"),
        "cpu-arch": ("tcc/CpuArch.c", "-DZ7_ST"),
        "resources": str(resources),
    }
    if platform == "windows":
        core["tcc-utf8"] = "tcc/tcc_utf8_io.c"
    for name, source in core.items():
        if isinstance(source, tuple):
            compile_source(source[0], name, [source[1]])
        else:
            compile_source(source, name, [])
    if platform == "windows":
        icon = str(directory / "icon.o")
        run(["windres", "res/xs.rc", "-O", "coff", "-o", icon], args.dry_run)
        objects.append(icon)
        libraries = ["-lws2_32", "-lshell32", "-liphlpapi"]
    else:
        libraries = ["-ldl", "-lpthread", "-lm", "-lrt"]
    for entry in selected.values():
        libraries += entry.get("link_flags", {}).get(platform, [])
    if args.link_extra:
        libraries += shlex.split(args.link_extra)
    if args.dry_run:
        staged = directory / "link-stage" / (target + suffix)
        strip_flags = [] if symbols else ["-s"]
        run([args.cc, *objects, "-O2", *strip_flags, "-o", str(staged), *libraries], True)
        if platform == "windows":
            # GUI 子系统变体：同一批 objects 重链为无控制台的 xsw.exe 或 xsdw.exe
            staged_gui = directory / "link-stage" / gui
            run([args.cc, *objects, "-O2", *strip_flags, "-mwindows",
                 "-o", str(staged_gui), *libraries], True)
    else:
        # Even --output=<variant>/xs is protected from a failed linker.
        with tempfile.TemporaryDirectory(prefix="xs-link-", dir=directory) as temp:
            staged = Path(temp) / (target + suffix)
            link(args.cc, objects, libraries, staged, symbols)
            debug = split_symbols(args.cc, staged, directory) if symbols else {}
            if source_digest(ROOT) != source_hash:
                raise RuntimeError("build inputs changed while compiling; retry from stable sources")
            publish(staged, linked)
            publish(linked, output)
            banner = subprocess.check_output([str(output), "--version"], cwd=ROOT,
                text=True, encoding="utf-8", errors="replace").strip()
            write_metadata(output, source_hash=source_hash, commit=commit,
                           platform=platform, extensions=list(selected), banner=banner,
                           build_options={**build_options, **debug})
            if platform == "windows":
                staged_gui = Path(temp) / gui
                link(args.cc, objects, ["-mwindows", *libraries], staged_gui, symbols)
                debug = split_symbols(args.cc, staged_gui, directory) if symbols else {}
                publish(staged_gui, output.with_name(gui))
                write_metadata(output.with_name(gui), source_hash=source_hash,
                               commit=commit, platform=platform,
                               extensions=list(selected), banner=banner,
                               build_options={**build_options, **debug})
                print(f"[build] built {output.with_name(gui)}", flush=True)
    print(f"[build] {'would publish' if args.dry_run else 'built'} {output}", flush=True)
    return output


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Build xs with any combination of optional extension libraries.",
        epilog="Examples: build.bat sqlite xtp | bash build.sh xtp sqlite")
    parser.add_argument("extensions", nargs="*", metavar="LIB", help="optional xs or xsd target followed by libraries")
    parser.add_argument("--list-extensions", action="store_true", help="list registered libraries")
    parser.add_argument("--dry-run", action="store_true", help="print commands without writing/building")
    parser.add_argument("--memory-debug", action="store_true",
                        help="build xsd with XRT memory diagnostics (default: xs without them)")
    parser.add_argument("--debug-symbols", action="store_true",
                        help="archive matching host DWARF symbols under the build directory")
    parser.add_argument("--build-dir", type=Path, default=ROOT / ".build",
                        help="artifact root; platform/extension variants are isolated below it")
    parser.add_argument("--output", type=Path, help="output executable (default: release/xs[.exe] or release/xsd[.exe])")
    parser.add_argument("--cc", default="gcc", help="C compiler executable (default: gcc)")
    parser.add_argument("--cflag", action="append", default=[],
                        help="extra compiler argument (repeat --cflag=-DNAME=value to tune host policy)")
    parser.add_argument("--sysroot", type=Path, default=None,
                        help="embed libc headers (e.g. musl include) at virtual /xsroot/usr/include "
                             "and compile libtcc with -DCONFIG_SYSROOT=/xsroot")
    parser.add_argument("--link-extra", default="", help="extra flags appended to the final link")
    args = parser.parse_intermixed_args(argv)
    try:
        if args.extensions and args.extensions[0] in ("xs", "xsd"):
            target = args.extensions.pop(0)
            if target == "xs" and args.memory_debug:
                parser.error("xs and --memory-debug conflict, use xsd")
            args.memory_debug = target == "xsd"
        if any(re.match(r"-[DU](XS_MEMORY_DEBUG|XRT_(EXCLUDE|FEATURE|MODULE)_MEMORY_DEBUG)", flag)
               for flag in args.cflag):
            parser.error("select xs or xsd instead of overriding memory debug macros")
        registry = load_registry()
        selected = select_extensions(args.extensions, registry)
    except (ValueError, OSError) as error:
        parser.error(str(error))
    if args.list_extensions:
        for name, entry in registry.items():
            print(f"{name:12} {entry['macro']:20} {', '.join(entry['headers'])}")
        return 0
    try:
        build(args, selected)
    except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as error:
        print(f"[build] failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
