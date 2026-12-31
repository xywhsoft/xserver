"""Fast registry/build-plan tests: python tools/test_extensions.py."""
from __future__ import annotations

import contextlib
import copy
import io
import json
import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import build
import gen_tcc_resources as vfs
from xs_extensions import ROOT, host_header, load_registry, select_extensions, source_path


class SiteVfsFormatTests(unittest.TestCase):
    """站点 VFS：xs_vfs.h 与 xs_pack.h 的格式常量/魔数逐字段一致。"""

    def test_format_constants_consistent(self):
        vfs = (ROOT / "src/core/xs_vfs.h").read_text(encoding="utf-8")
        pack = (ROOT / "src/core/xs_pack.h").read_text(encoding="utf-8")
        self.assertIn('#include "xs_vfs.h"', pack)
        for name in ("XS_VFS_TRAILER_SIZE", "XS_VFS_HEADER_SIZE",
                     "XS_VFS_MAX_ENTRIES"):
            self.assertIn(f"#define {name}", vfs)
            self.assertNotIn(f"#define {name}", pack)
            self.assertIn(name, pack)
        for field in ("TRAILER", "HEADER"):
            magic = f"XS_VFS_{field}_MAGIC"
            self.assertIn(f"{magic}[8]", vfs)
            self.assertIn(magic, pack)
            self.assertNotIn(f"XS_PACK_{field}_MAGIC", pack)
        self.assertIn("XS_VFS_TRAILER_SIZE 24u", vfs)
        self.assertIn("XS_VFS_HEADER_SIZE  64u", vfs)

    def test_main_wires_vfs_and_pack(self):
        main = (ROOT / "main.c").read_text(encoding="utf-8")
        self.assertIn("XS_VFS_IMPLEMENTATION", main)
        self.assertIn("XS_PACK_IMPLEMENTATION", main)
        self.assertIn('strcmp(argv[i], "pack")', main)
        self.assertIn("XS_VfsBootstrap", main)
        self.assertIn("XS_ConfigLoadMemory", main)

    def test_http_layer_has_vfs_fallback(self):
        http = (ROOT / "src/protocol/http.h").read_text(encoding="utf-8")
        self.assertIn("XS_HttpVfsServe", http)
        self.assertIn("XS_HttpSendFileData", http)
        self.assertIn("xrtNetStreamSendRef", http)
        self.assertIn("pSendMem", http)

    def test_tls_reads_via_appfile(self):
        tls = (ROOT / "src/core/tls.h").read_text(encoding="utf-8")
        self.assertIn("XS_AppReadAll", tls)
        self.assertIn("XS_AppFree", tls)
        self.assertNotIn("= xrtFileReadAll(sCertPath", tls)


class ResourcePackingTests(unittest.TestCase):
    def test_batch_preserves_order_and_store_fallback(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            large, tiny = folder / 'large', folder / 'tiny'
            large.write_bytes(b'a' * 128)
            tiny.write_bytes(b'b')
            items = [('large', large)] * 256 + [('tiny', tiny), ('last', large)]

            def pack(argv, cwd, check):
                self.assertTrue(check)
                self.assertEqual(argv[1], '--batch')
                for src, dst in zip(argv[2::2], argv[3::2]):
                    data = (cwd / src).read_bytes()
                    (cwd / dst).write_bytes(b'z' if src == '0.in' else data + b'!')

            with patch('gen_tcc_resources.subprocess.run', side_effect=pack) as run:
                rows = list(vfs.resource_payloads(items, large, folder, False, True))
            self.assertEqual(run.call_count, 2)
            self.assertEqual(rows, [('large', 128, b'z')] + [('large', 128, b'a' * 128)] * 255
                             + [('tiny', 1, b'b'), ('last', 128, b'a' * 128)])
            self.assertEqual(set(folder.iterdir()), {large, tiny})

    def test_failed_batch_preserves_previous_output(self):
        with tempfile.TemporaryDirectory() as tmp:
            target = Path(tmp) / 'resources.c'
            target.write_bytes(b'previous')
            with patch.object(vfs, 'collect', return_value=[('test', Path(__file__))]), \
                 patch('gen_tcc_resources.subprocess.run', side_effect=subprocess.CalledProcessError(1, 'pack')), \
                 self.assertRaises(subprocess.CalledProcessError):
                vfs.generate(output=target, pack_tool=Path(__file__), batch_pack=True)
            self.assertEqual(target.read_bytes(), b'previous')
            self.assertEqual(list(Path(tmp).iterdir()), [target])


class ExtensionTests(unittest.TestCase):
    def test_selection(self):
        for names, expected in (
            ([], []), (["sqlite"], ["sqlite"]), (["xtp"], ["xtp", "xws", "xrudp"]),
            (["xllm"], ["xllm"]),
            (["sqlite", "xtp"], ["sqlite", "xtp", "xws", "xrudp"]),
            (["xtp", "SQLITE", "xtp", "sqlite"], ["sqlite", "xtp", "xws", "xrudp"]),
            (["xllm", "sqlite", "XTP"], ["sqlite", "xtp", "xllm", "xws", "xrudp"]),
            (["xllm-session"], ["xllm", "xllm-session"]),
        ):
            with self.subTest(names=names):
                self.assertEqual(list(select_extensions(names)), expected)
        with self.assertRaisesRegex(ValueError, "unknown extension"):
            select_extensions(["sqilte"])

    def test_headers_and_symbols_follow_selection(self):
        for names in ([], ["sqlite"], ["xtp"], ["sqlite", "xtp"],
                      ["xllm"], ["sqlite", "xtp", "xllm"]):
            with self.subTest(names=names):
                selected = select_extensions(names)
                resources = dict(vfs.collect(selected))
                header = host_header(selected)
                self.assertIn("xs/xsbase.h", resources)
                for name, entry in load_registry().items():
                    enabled = name in selected
                    self.assertEqual(entry["symbols"] in header, enabled)
                    self.assertEqual(entry["macro"] in header, enabled)
                    for virtual in entry["headers"]:
                        self.assertEqual("xs/" + virtual in resources, enabled)

    def test_unknown_argument_is_early_and_non_mutating(self):
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp) / "must-not-exist"
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr), self.assertRaises(SystemExit) as caught:
                build.main(["sqlite", "typo", "--build-dir", str(directory)])
            self.assertEqual(caught.exception.code, 2)
            self.assertIn("unknown extension", stderr.getvalue())
            self.assertFalse(directory.exists())

    def test_dry_run_deduplicates_and_preserves_spaced_paths(self):
        with tempfile.TemporaryDirectory(prefix="xs build plan ") as temp:
            directory = Path(temp) / "objects"
            output = Path(temp) / "result with spaces.exe"
            stdout = io.StringIO()
            with contextlib.redirect_stdout(stdout):
                code = build.main(["xtp", "--dry-run", "sqlite", "xtp",
                                   "--build-dir", str(directory), "--output", str(output)])
            self.assertEqual(code, 0)
            text = stdout.getvalue()
            self.assertEqual(text.count("-c lib/xtp/src/codec/codec.c "), 1)
            self.assertEqual(text.count("-c lib/sqlite3.c "), 1)
            self.assertIn("extensions=sqlite, xtp", text)
            self.assertIn(str(output.resolve()), text)
            self.assertFalse(directory.exists())
            self.assertFalse(output.exists())

    @unittest.skipUnless(shutil.which("gcc"), "requires gcc")
    def test_xssh_preserves_memory_debug_target(self):
        # The compiler host includes xrt first, then the extension headers.
        # Promotion by a later modular header must not change the selected mode.
        entry = load_registry()["xssh"]
        source = b"""
#include <xrt.h>
#include <xssh.h>
#if !defined(XSSH_FEATURE_SSH) || !defined(XSSH_FEATURE_CLIENT_SESSION)
#error missing SSH production features
#endif
#if XS_MEMORY_DEBUG != defined(XRT_FEATURE_MEMORY_DEBUG)
#error SSH headers changed the host memory debug mode
#endif
"""
        for debug in (0, 1):
            with self.subTest(debug=debug):
                args = ["gcc", "-x", "c", "-fsyntax-only", "-Ilib", f"-DXS_MEMORY_DEBUG={debug}"]
                if not debug:
                    args.append("-DXRT_EXCLUDE_MEMORY_DEBUG=1")
                args.extend("-D" + feature + "=1" for feature in entry["feature_macro"])
                args.extend("-I" + folder for folder in entry["host_includes"])
                result = subprocess.run([*args, "-"], input=source, cwd=ROOT, capture_output=True)
                self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace"))

    def test_memory_debug_targets(self):
        plans = {}
        suffix = ".exe" if os.name == "nt" else ""
        for target in ("", "xs", "xsd", "--memory-debug"):
            with contextlib.redirect_stdout(io.StringIO()) as stdout:
                args = ([target] if target else []) + ["sqlite", "--dry-run", "--debug-symbols"]
                self.assertEqual(build.main(args), 0)
            debug = target in ("xsd", "--memory-debug")
            name = "xsd" if debug else "xs"
            plans[target] = stdout.getvalue()
            commands = [line for line in plans[target].splitlines() if " -c " in line]
            self.assertTrue(commands)
            for command in commands:
                self.assertIn(f"-DXS_MEMORY_DEBUG={int(debug)}", command)
                self.assertEqual("-DXRT_EXCLUDE_MEMORY_DEBUG=1" in command, not debug)
                self.assertIn("-g1", command)
            self.assertIn(str(ROOT / "release" / (name + suffix)), plans[target])
            self.assertIn(str(Path("link-stage") / (name + suffix)), plans[target])
            if os.name == "nt":
                self.assertIn(name + "w.exe", plans[target])
        self.assertEqual(plans[""], plans["xs"])
        self.assertEqual(plans["--memory-debug"], plans["xsd"])
        self.assertNotEqual(plans["xs"].splitlines()[1], plans["xsd"].splitlines()[1])
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(build.main(["xsd", "--dry-run", "--output", "xs" + suffix]), 1)
            with self.assertRaises(SystemExit):
                build.main(["xs", "--memory-debug", "--dry-run"])

    def test_empty_build_has_no_optional_objects_or_macros(self):
        stdout = io.StringIO()
        with contextlib.redirect_stdout(stdout):
            self.assertEqual(build.main(["--dry-run"]), 0)
        text = stdout.getvalue()
        self.assertNotIn("-DXS_USE_", text)
        self.assertNotIn("extension-sqlite", text)
        self.assertNotIn("extension-xtp", text)

    def test_all_build_paths_fit_windows_compiler_limits(self):
        stdout = io.StringIO()
        with contextlib.redirect_stdout(stdout):
            self.assertEqual(build.main(['all', '--dry-run', '--build-dir', str(ROOT/'.build/test')]), 0)
        directory = next(line.removeprefix('[build] directory=')
                         for line in stdout.getvalue().splitlines() if line.startswith('[build] directory='))
        self.assertLess(len(str(Path(directory)/'xs-link-12345678/link.rsp')), 240)

    def test_addition_needs_no_build_or_host_branch(self):
        registry = load_registry()
        registry["demo"] = copy.deepcopy(registry["xtp"])
        registry["demo"]["macro"] = "XS_USE_DEMO"
        registry["demo"]["headers"] = {"demo.h": "lib/xtp/include/xtp.h"}
        registry["demo"]["link_flags"] = {"linux": ["-lm"]}
        selected = select_extensions(["demo"], registry)
        self.assertIn('tcc_define_symbol(pTcc, "XS_USE_DEMO", "1")', host_header(selected))
        self.assertIn("xs/demo.h", dict(vfs.collect(selected)))

    def test_collisions_and_path_bounds(self):
        registry = load_registry()
        registry["xtp"]["headers"] = {"SQLITE3.H": "lib/xtp/include/xtp.h"}
        with self.assertRaisesRegex(ValueError, "collision"):
            select_extensions(["sqlite", "xtp"], registry)
        registry["xtp"]["headers"] = {"xsbase.h": "lib/xtp/include/xtp.h"}
        with self.assertRaisesRegex(ValueError, "duplicate VFS"):
            vfs.collect(select_extensions(["xtp"], registry))
        with self.assertRaisesRegex(ValueError, "out-of-project"):
            source_path("../not-an-extension.h")

    def test_registry_typos_are_not_silently_ignored(self):
        for field, value in (("macro", None), ("sources", []), ("flags", [])):
            with self.subTest(field=field), tempfile.TemporaryDirectory() as temp:
                registry = load_registry()
                registry["xtp"][field] = value
                path = Path(temp) / "extensions.json"
                path.write_text(json.dumps(registry), encoding="utf-8")
                with self.assertRaises(ValueError):
                    load_registry(path)

    def test_xtp_import_covers_every_external_api(self):
        from sync_xrt import public_functions
        entry = load_registry()["xtp"]
        apis = set(public_functions([ROOT / p for p in entry["headers"].values()], "xtp"))
        imports = (ROOT / entry["symbols"]).read_text(encoding="utf-8")
        symbols = re.findall(r"XS_XTP_SYMBOL\((\w+)\)", imports)
        self.assertTrue({"xtpCreate", "xtpSubmit", "xtpReply", "xtpXrudpWrite"} <= set(symbols))
        self.assertEqual(len(symbols), len(set(symbols)))
        self.assertEqual(set(symbols), apis)

    def test_xllm_session_import_covers_every_external_api(self):
        from sync_xrt import public_functions
        registry = load_registry()
        apis = set(public_functions([ROOT / p for p in registry["xllm-session"]["headers"].values()], "xllm"))
        apis -= set(public_functions([ROOT / p for p in registry["xllm"]["headers"].values()], "xllm"))
        imports = (ROOT / "src/script/import_xllm_session.inc").read_text(encoding="utf-8")
        symbols = re.findall(r"XS_XLLM_SESSION_SYMBOL\((\w+)\)", imports)
        self.assertEqual(len(symbols), len(set(symbols)))
        self.assertEqual(set(symbols), apis)

    def test_xllm_import_covers_every_external_api(self):
        from sync_xrt import public_functions
        entry = load_registry()["xllm"]
        apis = set(public_functions([ROOT / p for p in entry["headers"].values()], "xllm"))
        imports = (ROOT / "src/script/import_xllm.inc").read_text(encoding="utf-8")
        symbols = re.findall(r"XS_XLLM_SYMBOL\((\w+)\)", imports)
        self.assertTrue({"xllmClientSetModelProfile", "xllmModelProfileValidateRequest"} <= set(symbols))
        self.assertEqual(len(symbols), len(set(symbols)))
        self.assertEqual(set(symbols), apis)

    def test_xrudp_native_objects_vfs_and_exports_are_complete(self):
        from sync_xrt import public_functions
        entry = load_registry()["xrudp"]
        selected = select_extensions(["xrudp"])
        self.assertEqual(list(selected), ["xrudp"])
        self.assertEqual(entry["macro"], "XS_USE_XRUDP")
        self.assertIn("XRUDP_MODULE_ALL", entry["feature_macro"])
        actual = {p.relative_to(ROOT).as_posix() for p in (ROOT / "lib/xrudp/src").rglob("*.c")}
        self.assertEqual({p["path"] for p in entry["sources"]}, actual)
        self.assertFalse(any("single" in path for path in actual))
        self.assertIn("xs/xrudp.h", dict(vfs.collect(selected)))
        imports = (ROOT / entry["symbols"]).read_text(encoding="utf-8")
        symbols = re.findall(r"XS_XRUDP_SYMBOL\((\w+)\)", imports)
        apis = public_functions([ROOT / p for p in entry["headers"].values()], "xrt")
        self.assertGreaterEqual(len(symbols), 213)
        self.assertEqual(len(symbols), len(set(symbols)))
        self.assertEqual(set(symbols), set(apis))
        self.assertTrue({"xrtRudpEndpointBind", "xrtRudpEndpointDiscover", "xrtRudpEndpointPunch",
                         "xrtRudpPeerMessageWrite", "xrtRudpPeerDatagramWrite"} <= set(symbols))

    def test_requires_expands_dependencies(self):
        self.assertEqual(list(select_extensions(["xsmtp"])), ["xmail", "xsmtp"])
        self.assertEqual(list(select_extensions(["xsmtp", "xpop3", "ximap"])),
                         ["xmail", "xsmtp", "xpop3", "ximap"])
        # 显式选依赖 + 自动展开不重复、顺序仍按清单
        self.assertEqual(list(select_extensions(["xmail", "ximap"])),
                         list(select_extensions(["ximap"])))

    def test_all_selects_entire_registry(self):
        registry = load_registry()
        self.assertEqual(list(select_extensions(["all"])), list(registry))
        # 大小写不敏感、可与显式名混用、重复无副作用
        self.assertEqual(list(select_extensions(["ALL", "sqlite", "xtp"])), list(registry))
        self.assertEqual(list(select_extensions(["all", "all"])), list(registry))

    def test_md4c_import_covers_every_external_api(self):
        symbols = re.findall(r"XS_MD4C_SYMBOL\((\w+)\)",
                             (ROOT / "src/script/import_md4c.inc").read_text(encoding="utf-8"))
        self.assertEqual(symbols, ["md_parse", "md_html"])

    def test_host_header_exposes_runtime_extension_list(self):
        header = host_header(select_extensions(["sqlite", "xacme"]))
        self.assertIn("g_XS_ExtensionNames[] = {", header)
        self.assertIn('"sqlite",', header)
        self.assertIn('"xacme",', header)
        self.assertIn("#define XS_EXTENSION_COUNT 2", header)
        self.assertNotIn('"xtp",', header)
        empty = host_header(select_extensions([]))
        self.assertIn("#define XS_EXTENSION_COUNT 0", empty)

    def test_requires_rejects_bad_references(self):
        base = load_registry()
        for mutate, message in (
            (lambda r: r["xsmtp"].__setitem__("requires", ["no-such-lib"]), "unknown extension"),
            (lambda r: r["xsmtp"].__setitem__("requires", ["xsmtp"]), "cannot reference itself"),
            (lambda r: r["xsmtp"].__setitem__("requires", "xmail"), "string list"),
        ):
            with self.subTest(message=message):
                registry = copy.deepcopy(base)
                mutate(registry)
                with self.assertRaisesRegex(ValueError, message):
                    select_extensions(["xsmtp"], registry)

    def test_requires_cycle_is_detected(self):
        registry = load_registry()
        registry["xmail"]["requires"] = ["ximap"]
        with self.assertRaisesRegex(ValueError, "cycle"):
            select_extensions(["xsmtp"], registry)

    def test_mail_import_coverage(self):
        decl = re.compile(r"XRT_API[^;{}]*?\b(xrt[A-Z][A-Za-z0-9]*)\s*\(", re.S)
        for lib, macro, count in (("xmail", "XS_XMAIL_SYMBOL", 89),
                                  ("xsmtp", "XS_XSMTP_SYMBOL", 43),
                                  ("xpop3", "XS_XPOP3_SYMBOL", 47),
                                  ("ximap", "XS_XIMAP_SYMBOL", 101)):
            with self.subTest(lib=lib):
                apis = set()
                for header in (ROOT / "lib" / lib / "include" / "xrt").glob("*.h"):
                    apis |= set(decl.findall(header.read_text(encoding="utf-8")))
                symbols = re.findall(rf"{macro}\((\w+)\)",
                                     (ROOT / f"src/script/import_{lib}.inc").read_text(encoding="utf-8"))
                self.assertGreaterEqual(len(symbols), count)
                self.assertEqual(len(symbols), len(set(symbols)))
                self.assertEqual(set(symbols), apis)

    def test_xacme_import_covers_its_api(self):
        from sync_xrt import public_functions
        symbols = re.findall(r"XS_XACME_SYMBOL\((\w+)\)",
                             (ROOT / "src/script/import_xacme.inc").read_text(encoding="utf-8"))
        self.assertEqual(len(symbols), len(set(symbols)))
        # 全部公开 xrtAcme*（include/xrt/ 13 头）+ flow 入口（VFS xacme/）
        headers = "".join(
            h.read_text(encoding="utf-8")
            for h in sorted((ROOT / "lib" / "xacme" / "include" / "xrt").glob("*.h")))
        apis = set(re.findall(r"XRT_API[^;{}]*?\b(xrtAcme\w+)\s*\(", headers, re.S))
        self.assertEqual({x for x in symbols if x.startswith("xrtAcme")}, apis)
        entry = load_registry()["xacme"]
        self.assertEqual(set(symbols), set(public_functions(
            [ROOT / p for p in entry["headers"].values()], "(?:xrt|xacme)")))

    def test_qrcodegen_import_covers_every_external_api(self):
        symbols = re.findall(r"XS_QRCODEGEN_SYMBOL\((\w+)\)",
                             (ROOT / "src/script/import_qrcodegen.inc").read_text(encoding="utf-8"))
        self.assertEqual(len(symbols), 10)
        # 上游 9 个：声明为 bool/size_t/int + enum 返回的函数
        header = (ROOT / "lib" / "qrcodegen" / "qrcodegen.h").read_text(encoding="utf-8")
        apis = set(re.findall(r"^(?:bool|void|int|size_t) (qrcodegen_\w+)\(", header, re.M))
        self.assertEqual({x for x in symbols if x != "qrcodegen_png"}, apis)
        self.assertIn("qrcodegen_png", symbols)

    def test_publish_failure_preserves_existing_binary(self):
        with tempfile.TemporaryDirectory() as temp:
            source, target = Path(temp) / "new", Path(temp) / "xs"
            source.write_bytes(b"new")
            target.write_bytes(b"existing")
            with patch("build.shutil.copy2", side_effect=OSError("injected")):
                with self.assertRaises(OSError):
                    build.publish(source, target)
            self.assertEqual(target.read_bytes(), b"existing")
            self.assertEqual({p.name for p in Path(temp).iterdir()}, {"new", "xs"})
            build.publish(source, target)
            self.assertEqual(target.read_bytes(), b"new")

    def test_link_failure_preserves_variant_executable(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            platform = "windows" if os.name == "nt" else "linux"
            target = root / platform / "default" / ("xs.exe" if os.name == "nt" else "xs")
            target.parent.mkdir(parents=True)
            target.write_bytes(b"previous executable")

            def fake_run(command, dry_run=False):
                if any(arg.startswith("@") for arg in command):
                    Path(command[command.index("-o") + 1]).write_bytes(b"incomplete link")
                    raise subprocess.CalledProcessError(1, command)

            with patch("build.run", side_effect=fake_run), \
                 patch("build.vfs.generate"), \
                 patch("build.subprocess.check_output", return_value="test-triplet\n"), \
                 contextlib.redirect_stdout(io.StringIO()), \
                 contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(build.main(["--build-dir", str(root), "--output", str(target)]), 1)
            self.assertEqual(target.read_bytes(), b"previous executable")
            self.assertFalse(list(target.parent.glob("xs-link-*")))

    @unittest.skipUnless(shutil.which("gcc"), "requires gcc")
    def test_link_response_preserves_spaced_object_paths(self):
        with tempfile.TemporaryDirectory(prefix="xs response paths ") as temp:
            directory = Path(temp)
            source = directory / "source with spaces.c"
            obj = directory / "object with spaces.o"
            output = directory / ("result.exe" if os.name == "nt" else "result")
            source.write_text("int main(void) { return 0; }\n", encoding="utf-8")
            subprocess.run(["gcc", "-c", str(source), "-o", str(obj)], check=True)
            with contextlib.redirect_stdout(io.StringIO()):
                build.link("gcc", [str(obj)], [], output)
            self.assertEqual(subprocess.run([str(output)]).returncode, 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
