#!/usr/bin/env python3
"""xs3 TCC VFS 资源构建：把 res/tcc（TCC 环境）与 SDK 三件套打包进二进制。

VFS 布局（与 XS_TccCreate 的 include/lib 路径一一对应）：
  /xs/xsbase.h /xs/xrt_decl.h /xs/libtcc.h   ← SDK（源：src/sdk + lib，单一事实源）
  /tcc/include_win/** /tcc/include/**         ← TCC 头（Windows）
  /tcc/include_linux/**                       ← TCC 头（Linux）
  /tcc/lib/**                                 ← libtcc1.a 与 .def 导入库

压缩：LZMA（tools/tcc_vfs_lzma_pack.exe），压缩无收益或过小则 STORE。
用法：python tools/gen_tcc_resources.py [sqlite] [xtp] [--store]
输出：.build/generated/tcc_builtin_resources.c
"""
from __future__ import annotations

import argparse
import hashlib
import os
import subprocess
import sys
import tempfile
from pathlib import Path

from xs_extensions import select_extensions

ROOT = Path(__file__).resolve().parent.parent
RES_TCC = ROOT / "res" / "tcc"
PACK_TOOL = ROOT / "tools" / (
    "tcc_vfs_lzma_pack.exe" if os.name == "nt" else "tcc_vfs_lzma_pack"
)
OUTPUT = ROOT / ".build" / "generated" / "tcc_builtin_resources.c"

# (虚拟路径, 源文件) —— SDK 三件套来自源码目录，res 只承载 TCC 环境
SDK_FILES = [
    ("/xs/xsbase.h", ROOT / "src" / "sdk" / "xsbase.h"),
    ("/xs/xrt_decl.h", ROOT / "lib" / "xrt_decl.h"),
    ("/xs/libtcc.h", ROOT / "lib" / "libtcc.h"),
] + [
    ("/xs/xrt.h", ROOT / "lib" / "xrtshim" / "xrt" / "xrt.h"),
] + [
    ("/xs/xrt/" + path.relative_to(ROOT / "lib/xrtshim/xrt").as_posix(), path)
    for path in sorted((ROOT / "lib" / "xrtshim" / "xrt").rglob("*.h"))
    if path != ROOT / "lib/xrtshim/xrt/xrt.h"
]

# (虚拟目录前缀, 源目录) —— 整目录递归收录
RES_DIRS = [
    ("/tcc/include_win", RES_TCC / "include_win"),
    ("/tcc/include", RES_TCC / "include"),
    ("/tcc/include_linux", RES_TCC / "include_linux"),
    ("/tcc/lib", RES_TCC / "lib"),
]

MIN_COMPRESS_SIZE = 64
GENERATOR_FORMAT = b"xs-tcc-vfs-resource-format-v3\0"


def input_digest(items: list[tuple[str, Path]], force_store: bool) -> str:
    """资源内容没变时跳过 LZMA 压缩和大型 C 文件重写。"""
    digest = hashlib.sha256(GENERATOR_FORMAT)
    digest.update(b"store\0" if force_store else b"lzma\0")
    digest.update(Path(__file__).read_bytes())
    for source in (
        ROOT / "tools" / "tcc_vfs_lzma_pack.c",
        ROOT / "tcc" / "LzmaEnc.c",
        ROOT / "tcc" / "LzFind.c",
        ROOT / "tcc" / "CpuArch.c",
    ):
        digest.update(source.read_bytes())
    for virtual, source in items:
        digest.update(virtual.encode("utf-8"))
        digest.update(b"\0")
        digest.update(source.read_bytes())
    return digest.hexdigest()


def normalize_virtual_name(text: str) -> str:
    """与 tcc_vfs_normalize_key 对齐：小写、正斜杠、去首尾斜杠（资源名必须预规范化）"""
    return text.replace("\\", "/").strip("/").lower()


def collect(selected: dict | None = None,
            sysroot: Path | None = None) -> list[tuple[str, Path]]:
    items: list[tuple[str, Path]] = []
    seen: set[str] = set()

    def add(virtual: str, source: Path) -> None:
        key = normalize_virtual_name(virtual)
        if key in seen:
            raise ValueError(f"duplicate VFS resource: {virtual}")
        if not source.is_file():
            raise ValueError(f"missing VFS source: {source}")
        seen.add(key)
        items.append((key, source))

    for virtual, source in SDK_FILES:
        if not source.is_file():
            raise RuntimeError(f"missing SDK source: {source}")
        add(virtual, source)
    for entry in (selected or {}).values():
        for virtual, source in entry["headers"].items():
            add(f"/xs/{virtual}", ROOT / source)
    for prefix, directory in RES_DIRS:
        if not directory.is_dir():
            raise RuntimeError(f"missing VFS source directory: {directory}")
        for path in sorted(directory.rglob("*")):
            if path.is_file():
                add(f"{prefix}/{path.relative_to(directory)}", path)
    # 可选 libc sysroot（如 musl 工具链的目标目录，含 include/ 与 lib/）：
    #   include/** → 虚拟 /xsroot/usr/include，配合宿主 -DCONFIG_SYSROOT="/xsroot"
    #   lib/libc.a → 虚拟 /xsroot/usr/lib，脚本经 TCC 静态链入完整 libc
    # VFS 为磁盘优先兜底，虚拟前缀不会命中真实磁盘，保证任何目标机一致。
    # 注意：不能收 libc.so —— tcc 搜库时 .so 优先于 .a，而静态二进制无法 dlopen。
    if sysroot is not None:
        if not sysroot.is_dir():
            raise RuntimeError(f"missing sysroot directory: {sysroot}")
        incdir = sysroot / "include"
        if not incdir.is_dir():
            raise RuntimeError(f"missing sysroot include directory: {incdir}")
        for path in sorted(incdir.rglob("*")):
            if path.is_file():
                virtual = f"/xsroot/usr/include/{path.relative_to(incdir)}"
                key = normalize_virtual_name(virtual)
                # 内核 UAPI 存在仅大小写不同的重复头（xt_CONNMARK.h / xt_connmark.h）；
                # VFS 键本身不区分大小写，保留首个即可服务两种拼写。
                if key in seen:
                    print(f"[vfs] skip case-duplicate sysroot header: {virtual}")
                    continue
                add(virtual, path)
        libc_a = sysroot / "lib" / "libc.a"
        if libc_a.is_file():
            add("/xsroot/usr/lib/libc.a", libc_a)
    return items


def c_bytes(data: bytes) -> str:
    return ",\n\t".join(
        ",".join(str(b) for b in data[i:i + 16])
        for i in range(0, len(data), 16)
    )


def sdk_declarations(data: bytes) -> bytes:
    """Expose exactly the memory diagnostics exported by the selected host."""
    marker = b"#undef XRT_EXCLUDE_MEMORY_DEBUG"
    if data.count(marker) != 1:
        raise ValueError("unexpected XRT declaration header, check memory debug guards")
    return (b"#if !XS_MEMORY_DEBUG && !defined(XRT_EXCLUDE_MEMORY_DEBUG)\n"
            b"#define XRT_EXCLUDE_MEMORY_DEBUG 1\n#endif\n" + data.replace(marker, b""))


def resource_payloads(items, pack_tool: Path, scratch: Path, force_store: bool, batch_pack: bool):
    # 短相对文件名限制 Windows 命令行长度。自定义工具默认保持单文件调用。
    width = 256 if batch_pack and not force_store else 1
    for start in range(0, len(items), width):
        entries, paths = [], []
        for i, (virtual, source) in enumerate(items[start:start + width]):
            data = source.read_bytes()
            if virtual == "xs/xrt_decl.h":
                data = sdk_declarations(data)
            dst = None
            if not force_store and len(data) > MIN_COMPRESS_SIZE:
                src, dst = scratch / f"{i}.in", scratch / f"{i}.out"
                src.write_bytes(data)
                paths.extend((src, dst))
            entries.append((virtual, data, dst))
        if paths:
            if not pack_tool.is_file():
                raise RuntimeError(f"missing pack tool: {pack_tool}（先执行 build.bat/sh 的工具构建步骤）")
            if batch_pack:
                subprocess.run([str(pack_tool.resolve()), "--batch", *(p.name for p in paths)],
                               cwd=scratch, check=True)
            else:
                subprocess.run([str(pack_tool), *map(str, paths), "9"], check=True)
        for virtual, data, dst in entries:
            packed = dst.read_bytes() if dst else data
            yield virtual, len(data), packed if len(packed) < len(data) else data
        for path in paths:
            path.unlink(missing_ok=True)


def generate(selected: dict | None = None, *, output: Path = OUTPUT,
             pack_tool: Path = PACK_TOOL, force_store: bool = False,
             sysroot: Path | None = None, batch_pack: bool = False) -> int:
    items = collect(selected, sysroot)
    source_hash = input_digest(items, force_store)
    marker = f"input-sha256: {source_hash}"
    if output.is_file():
        with output.open("r", encoding="utf-8") as existing:
            if marker in existing.readline():
                print(f"cached {output} ({source_hash[:12]})")
                return 0
    parts = [
        f"/* 由 tools/gen_tcc_resources.py 生成，勿手改；{marker} */",
        '#include "tcc_builtin_vfs.h"',
        "",
    ]
    total_raw = total_packed = 0
    rows: list[tuple[str, int, int, str]] = []
    output.parent.mkdir(parents=True, exist_ok=True)
    # Each invocation owns its scratch files, including concurrent variants.
    with tempfile.TemporaryDirectory(prefix="xs-vfs-", dir=output.parent) as temp:
        resources = resource_payloads(items, pack_tool, Path(temp), force_store, batch_pack)
        for index, (virtual, raw, payload) in enumerate(resources):
            method = "TCC_BUILTIN_RESOURCE_LZMA" if len(payload) < raw else "TCC_BUILTIN_RESOURCE_STORE"
            parts.append(f"static const unsigned char xs_resource_{index}[] = {{\n\t{c_bytes(payload)}\n}};")
            parts.append("")
            rows.append((virtual, raw, len(payload), method))
            total_raw += raw
            total_packed += len(payload)
    parts.append("const TCCBuiltinResource tcc_builtin_resources[] = {")
    for index, (virtual, raw, packed_len, method) in enumerate(rows):
        parts.append(f"\t{{ \"{virtual}\", xs_resource_{index}, {packed_len}, {raw}, {method} }},")
    parts.append("};")
    parts.append(f"const unsigned int tcc_builtin_resources_count = {len(rows)};")
    # Write beside the target, then replace; an interrupted generation cannot
    # leave a partial C source looking like a valid cached resource file.
    with tempfile.NamedTemporaryFile("w", encoding="utf-8", newline="\n",
                                     dir=output.parent, delete=False) as fp:
        temporary = Path(fp.name)
        try:
            fp.write("\n".join(parts) + "\n")
        except BaseException:
            fp.close()
            temporary.unlink(missing_ok=True)
            raise
    try:
        temporary.replace(output)
    finally:
        temporary.unlink(missing_ok=True)
    lzma_count = sum(1 for *_, m in rows if m == "TCC_BUILTIN_RESOURCE_LZMA")
    print(f"generated {output}")
    print(f"resources: {len(rows)} (lzma {lzma_count}, store {len(rows) - lzma_count})")
    print(f"raw {total_raw/1024:.0f} KB -> packed {total_packed/1024:.0f} KB")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("extensions", nargs="*", metavar="LIB")
    parser.add_argument("--store", action="store_true", help="disable compression")
    parser.add_argument("--output", type=Path, default=OUTPUT)
    parser.add_argument("--pack-tool", type=Path, default=PACK_TOOL)
    parser.add_argument("--batch-pack", action="store_true", help="use the bundled packer's --batch mode")
    parser.add_argument("--sysroot", type=Path, default=None,
                        help="toolchain target dir with include/ + lib/libc.a "
                             "(e.g. musl x86_64-linux-musl); embedded at virtual /xsroot")
    args = parser.parse_intermixed_args()
    try:
        selected = select_extensions(args.extensions)
        return generate(selected, output=args.output.resolve(),
                        pack_tool=args.pack_tool.resolve(), force_store=args.store, batch_pack=args.batch_pack,
                        sysroot=args.sysroot.resolve() if args.sysroot else None)
    except (ValueError, OSError, RuntimeError, subprocess.CalledProcessError) as error:
        print(f"[vfs] failed: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
