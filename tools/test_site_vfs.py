"""站点 VFS 端到端测试：pack → 无参启动 → HTTP 断言 → 磁盘覆盖 → --no-vfs。

python tools/test_site_vfs.py [--exe release/xs.exe]
覆盖 Phase 1+2 验收线：格式往返（list/extract/strip）、包内服务、
磁盘优先约束三场景、--no-vfs；外加静态索引兑底回归：磁盘目录存在
但索引页仅在包内（目录/尾斜杠两种形态）、无磁盘根的 static.index
候选、超长 dev_inc 段不破坏启动。全部使用临时目录与子进程，结束
即清理。
"""
from __future__ import annotations

import argparse
import contextlib
import http.client
import json
import random
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PORT = 0
PASSED = 0
FAILED = 0
# Names and values total 1792 bytes, leaving 256 bytes for framing and built-ins.
STACK_HEADERS = {"aLLoW": "HEAD, GET", **{f"X-Part-{i}": str(i) * 246 for i in range(7)}}
LARGE_HEADERS = {f"X-Part-{i}": str(i) * 300 for i in range(8)}
MIME_CASES = {
    "bundle.min.Js": "text/javascript; charset=utf-8",
    "face.WoFf2": "font/woff2",
    "face.woff2extra": "application/octet-stream",
    "image.png.bin": "application/octet-stream",
    "readme": "application/octet-stream",
}


def check(name: str, cond: bool, detail: str = "") -> None:
    global PASSED, FAILED
    if cond:
        PASSED += 1
        print(f"  PASS: {name}")
    else:
        FAILED += 1
        print(f"  FAIL: {name} {detail}")


def check_mime(source: str) -> None:
    with contextlib.closing(http.client.HTTPConnection("127.0.0.1", PORT, timeout=5)) as conn:
        for name, expected in MIME_CASES.items():
            conn.request("GET", "/" + name)
            with conn.getresponse() as response:
                body = response.read()
                actual = response.getheader("Content-Type")
                check(f"{source} Content-Type for {name}",
                      response.status == 200 and body == name.encode() and actual == expected,
                      f"status={response.status} type={actual}")


def check_file_pipeline(port: int, secure: bool, files: dict[int, bytes]) -> None:
    # With these .bin headers, 1967 bytes exactly fill a 2048-byte response.
    cases = [("GET", 1967), ("HEAD", 1967), ("GET", 1968), ("GET", 0), ("GET", 1)] * 8
    with contextlib.ExitStack() as stack:
        sock = stack.enter_context(socket.create_connection(("127.0.0.1", port), timeout=8))
        if secure:
            sock = stack.enter_context(ssl._create_unverified_context().wrap_socket(sock))
        reader = stack.enter_context(sock.makefile("rb"))
        requests = [f"{method} /{n}.bin HTTP/1.1\r\nHost: h.local\r\n" for method, n in cases]
        requests[-1] += "Connection: close\r\n"
        sock.sendall("".join(req + "\r\n" for req in requests).encode())
        for method, n in cases:
            assert reader.readline().startswith(b"HTTP/1.1 200 ")
            assert int(http.client.parse_headers(reader)["Content-Length"]) == n
            if method == "GET":
                assert reader.read(n) == files[n]
        check(f"{'TLS' if secure else 'TCP'} packed file pipeline and final close", reader.read(1) == b"")


def run_xs(exe: Path, *args: str, cwd: Path | None = None) -> subprocess.CompletedProcess:
    return subprocess.run([str(exe), *args], capture_output=True, text=True,
                         encoding="utf-8", errors="replace", timeout=120,
                         cwd=str(cwd or ROOT))


def http_get(path: str = "/", port: int | None = None,
             host: str | None = None) -> tuple[int, bytes]:
    try:
        conn = http.client.HTTPConnection("127.0.0.1", PORT if port is None else port,
                                          timeout=5)
        conn.request("GET", path, headers={"Host": host} if host else {})
        resp = conn.getresponse()
        body = resp.read()
        conn.close()
        return resp.status, body
    except OSError:
        return 0, b""


def check_live_override(www: Path, packed: bytes) -> None:
    # A slow reader keeps the disk file open while the overlay is withdrawn.
    # The in-flight response must retain its original content and length.
    path = www / "big.js"
    payload = bytes(range(256)) * 32768
    path.write_bytes(payload)
    with contextlib.closing(http.client.HTTPConnection("127.0.0.1", PORT, timeout=10)) as conn:
        conn.connect()
        conn.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 64 << 10)
        conn.request("GET", "/big.js")
        with conn.getresponse() as response:
            check("live disk override started",
                  response.status == 200 and response.length == len(payload))
            first = response.read(1024)
            path.rename(www / "withdrawn.js")
            check("new reader sees pack after rename",
                  http_get("/big.js") == (200, packed))
            check("in-flight reader retains disk file", first + response.read() == payload)


def wait_up(port: int, timeout: float = 10.0) -> bool:
    deadline = time.time() + timeout
    while time.time() < deadline:
        code, _ = http_get("/", port)
        if code != 0:
            return True
        time.sleep(0.3)
    return False


def wait_down(proc: subprocess.Popen) -> None:
    proc.terminate()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()


def make_site(dir_: Path, dev_inc: str | None = None) -> None:
    www = dir_ / "wwwroot"
    www.mkdir(parents=True)
    (www / "index.html").write_text(
        "<html><body>pack-index</body></html>", encoding="utf-8")
    (www / "about.html").write_text(
        "<html><body>pack-about</body></html>", encoding="utf-8")
    (www / "big.js").write_text("var x = 1;\n" * 5000, encoding="utf-8")
    (www / "empty.txt").write_bytes(b"")
    (www / "a+b.txt").write_bytes(b"literal plus")
    # Keep a compressed entry above 64 KiB to cover whole-entry reads of larger assets.
    (www / "compressed.bin").write_bytes(random.Random(0x9173).randbytes(80 << 10) * 4)
    # 子目录索引页：磁盘根存在但子目录不在时，尾斜杠请求应从包内兑底
    docs = www / "docs"
    docs.mkdir()
    (docs / "index.html").write_text(
        "<html><body>pack-docs-index</body></html>", encoding="utf-8")
    # 多个 host 重复编译同一份包内源码，捕获提前释放 VFS 缓存的问题。
    (dir_ / "main.c").write_text(
        "#include <xsbase.h>\n"
        "XS_RequestResult RequestProc(XS_HttpReq* req)\n"
        "{ (void)req; return XS_FALLBACK; }\n", encoding="utf-8")
    hosts = [{"enabled": True, "name": f"h{i}", "host": f"h{i}.local",
              "path": "wwwroot", "devlang": "c", "devfile": "main.c"}
             for i in range(4)]
    hosts[1]["static"] = {"headers": STACK_HEADERS, "error_pages": {"405": "about.html"},
                          "index": ["about.html", "index.html"]}
    hosts[2]["static"] = {"headers": LARGE_HEADERS, "error_pages": {"405": "about.html"}}
    hosts[3]["host"] += ";" + ";".join(f"alias{i:03d}.local" for i in reversed(range(128)))
    hosts[3]["static"] = {"headers": {"X-Site": "last"}, "error_pages": {"404": "about.html", "500": "about.html"}}
    hosts.insert(2, {"name": "off", "enabled": False, "host": "disabled.local"})
    # 绝对路径保持用户写法。嵌套站点的磁盘根和包内根应指向同一目录。
    run = dir_.parent / "run"
    external = dir_.parent / "wwwroot"
    if external.anchor == "/":
        # POSIX 绝对路径不能因 VFS 折叠开头的斜杠而命中包内同名条目。
        mirror = dir_ / external.relative_to(external.anchor)
        mirror.mkdir(parents=True)
        (mirror / "about.html").write_bytes(b"unrelated")
    hosts.extend([
        {"name": "nested", "host": "nested.local", "path": run.as_posix() + "/./wwwroot/docs/",
         "static": {"error_pages": {"404": "index.html"}}},
        {"name": "external", "host": "external.local", "path": str(external)},
        {"name": "empty", "host": "empty.local", "path": ""},
        {"name": "app", "host": "app.local", "path": "."},
    ])
    if dev_inc is not None:
        # 回归：超长 dev_inc 段（512~1007）曾写穿 512 栈缓冲
        for h in hosts:
            h["dev_inc"] = dev_inc
    (dir_ / "xs.json").write_text(
        json.dumps({"services": [{"enabled": True, "class": "http", "name": "t",
                   "ip": "127.0.0.1", "port": PORT,
                   "host_default": hosts[0], "hosts": hosts[1:]}]}), encoding="utf-8")


def main() -> int:
    global PORT
    parser = argparse.ArgumentParser()
    parser.add_argument("--exe", default="release/xs.exe")
    args = parser.parse_args()
    exe = ROOT / args.exe
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        PORT = sock.getsockname()[1]

    with tempfile.TemporaryDirectory(prefix="xs-vfs-test-") as tmp:
        tmp_path = Path(tmp)
        site = tmp_path / "site"
        # 回归（script.h dev_inc）：绝对路径段落在 512~1007 区间，
        # 修复前会写穿 512 字节栈缓冲，修复后安全跳过、服务正常
        long_dev_inc = str(site / (("d/" * 299) + "e"))
        assert 512 <= len(long_dev_inc) < 1008, len(long_dev_inc)
        make_site(site, dev_inc=long_dev_inc)

        # ---- 1. pack ----
        packed = tmp_path / "packed.exe"
        r = run_xs(exe, "pack", str(site), "-o", str(packed))
        check("pack exits 0", r.returncode == 0, r.stdout + r.stderr)
        check("pack output exists", packed.exists())

        # ---- 2. --list ----
        r = run_xs(exe, "pack", "--list", str(packed))
        check("list exits 0", r.returncode == 0, r.stderr)
        expected = sorted(p.relative_to(site).as_posix() for p in site.rglob("*") if p.is_file())
        listed = [line.split(maxsplit=4)[-1] for line in r.stdout.splitlines()
                  if line.startswith(("lzma ", "store "))]
        check("list matches all site files in order",
              listed == expected and f"-- {len(expected)} entries " in r.stdout, r.stdout)
        compressed_line = next(line for line in r.stdout.splitlines() if line.endswith('wwwroot/compressed.bin'))
        check('large compressed fixture exceeds 64 KiB',
              compressed_line.split()[0] == 'lzma' and int(compressed_line.split()[3]) > (64 << 10),
              compressed_line)

        # ---- 3. --extract round-trip ----
        out = tmp_path / "extracted"
        r = run_xs(exe, "pack", "--extract", str(packed), "-d", str(out))
        check("extract exits 0", r.returncode == 0, r.stderr)
        same = ((out / "wwwroot" / "index.html").read_text(encoding="utf-8")
                == (site / "wwwroot" / "index.html").read_text(encoding="utf-8"))
        check("extract round-trip identical", same)
        check("extract preserves empty file", (out / "wwwroot" / "empty.txt").read_bytes() == b"")

        # ---- 4. --strip identity ----
        stripped = tmp_path / "stripped.exe"
        r = run_xs(exe, "pack", "--strip", str(packed), "-o", str(stripped))
        check("strip exits 0", r.returncode == 0, r.stderr)
        check("strip byte-identical to original",
              stripped.read_bytes() == exe.read_bytes())

        # ---- 5. 无参启动：包内服务 ----
        rundir = tmp_path / "run"
        rundir.mkdir()
        (rundir / "wwwroot").mkdir()          # 空目录：pRoot 成功打开，
        (tmp_path / "wwwroot").mkdir()
        (tmp_path / "wwwroot" / "index.html").write_bytes(b"external")
        runexe = rundir / "app.exe"            # 运行期投递文件可被磁盘层看到
        shutil.copy2(packed, runexe)
        # pack 写出的是字节文件；POSIX 夹具须继承宿主的可执行权限。
        shutil.copymode(exe, runexe)
        proc = subprocess.Popen([str(runexe)], cwd=str(rundir),
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, encoding="utf-8", errors="replace")
        try:
            check("server up from pack", wait_up(PORT))
            code, body = http_get("/index.html")
            check("GET /index.html 200", code == 200)
            check("content from pack", b"pack-index" in body)
            nested = (site / "wwwroot/docs/index.html").read_bytes()
            check("absolute nested root serves packed index", http_get("/", host="nested.local") == (200, nested))
            check("absolute nested root serves packed error page",
                  http_get("/missing", host="nested.local") == (404, nested))
            check("external root serves disk only", http_get("/", host="external.local") == (200, b"external")
                  and http_get("/about.html", host="external.local")[0] == 404)
            for host in ("empty.local", "app.local"):
                check(f"{host} has no package fallback", http_get("/wwwroot/index.html", host=host)[0] == 404)
            for i in range(1, 4):
                code, body = http_get("/index.html", host=f"h{i}.local")
                check(f"shared packed script host h{i}",
                      code == 200 and b"pack-index" in body)
            conn = http.client.HTTPConnection("127.0.0.1", PORT, timeout=5)
            try:
                for host, allow in [("h0.local", "GET, HEAD"), ("h1.local", "HEAD, GET"),
                                    ("h2.local", "GET, HEAD")]:
                    conn.request("POST", "/index.html", b"body", {"Host": host})
                    with conn.getresponse() as response:
                        data = response.read()
                        check(f"405 advertises static methods once on {host}",
                              response.status == 405 and response.headers.get_all("Allow") == [allow]
                              and (b"405" if host == "h0.local" else b"pack-about") in data)
                index_body = (site / "wwwroot/index.html").read_bytes()
                for host, fields in [("h1.local", STACK_HEADERS), ("h2.local", LARGE_HEADERS)]:
                    for method in ("HEAD", "GET"):
                        conn.request(method, "/index.html", headers={"Host": host})
                        with conn.getresponse() as response:
                            data = response.read()
                            check(f"{method} with eight custom headers on {host}",
                                  response.status == 200 and data == (index_body if method == "GET" else b"")
                                  and response.getheader("Content-Length") == str(len(index_body))
                                  and all(response.getheader(k) == v for k, v in fields.items()))
                for key, site_header in [("Alias000.LOCAL:80", "last"), ("alias064.local", "last"),
                                         ("alias127.local", "last"), ("missing.local", None)]:
                    conn.request("GET", "/index.html", headers={"Host": key})
                    response = conn.getresponse()
                    check(f"alias and cache index {key}",
                          response.getheader("X-Site") == site_header and b"pack-index" in response.read())
            finally:
                conn.close()
            code, body = http_get("/about.html")
            check("GET /about.html 200", code == 200 and b"pack-about" in body)
            for url in ("/a+b.txt?v=1?2", "/a%2Bb.txt?x=%20", "http://localhost/a+b.txt?x=2"):
                check(f"static path and query {url}", http_get(url) == (200, b"literal plus"))
            check("a packed file is not a directory", http_get("/about.html/")[0] == 404)
            code, body = http_get("/big.js")
            check("GET /big.js 200 (large asset)",
                  code == 200 and len(body) >= 54000)
            for attempt in range(2):
                code, body = http_get('/compressed.bin')
                check(f'compressed packed asset matches on read {attempt + 1}',
                      code == 200 and body == (site/'wwwroot'/'compressed.bin').read_bytes())
            for attempt in range(2):
                code, body = http_get("/empty.txt")
                check(f"empty packed file returns 200 on read {attempt + 1}",
                      code == 200 and body == b"", f"status={code} body={body!r}")
            # 目录请求的包内索引兑底：磁盘 wwwroot 存在但为空，
            # 索引页仅在包内（回归：旧代码循环外兑底用已置空路径，恒 404）
            code, body = http_get("/")
            check("GET / falls back to packed index",
                  code == 200 and b"pack-index" in body, f"status={code}")
            # 磁盘 miss + 尾斜杠：docs 子目录仅在包内，按索引候选兑底
            code, body = http_get("/docs/")
            check("GET /docs/ falls back to packed subindex",
                  code == 200 and b"pack-docs-index" in body, f"status={code}")
            code, body = http_get("/docs")
            check("GET /docs (no slash) is not a directory hit",
                  code == 404, f"status={code}")
            code, _ = http_get("/missing.html")
            check("missing 404", code == 404)
            code, _ = http_get("/../xs.json")
            check("traversal blocked", code in (403, 404))

            check("packed custom 404 on selected host",
                  http_get("/missing.html", host="h3.local") == (404, b"<html><body>pack-about</body></html>"))
            with contextlib.closing(http.client.HTTPConnection("127.0.0.1", PORT, timeout=5)) as conn:
                conn.request("HEAD", "/missing.html", headers={"Host": "h3.local"})
                response = conn.getresponse()
                check("packed custom error keeps site headers",
                      response.status == 404 and response.getheader("X-Site") == "last"
                      and response.getheader("Content-Type").startswith("text/html") and not response.read())
            check("default host keeps its own error page", b"pack-about" not in http_get("/missing.html")[1])

            # ---- 6. 磁盘优先：放覆盖文件 ----
            www = rundir / "wwwroot"
            (www / "index.html").write_text(
                "<html><body>disk-wins</body></html>", encoding="utf-8")
            time.sleep(0.5)
            code, body = http_get("/index.html")
            check("disk override wins", code == 200 and b"disk-wins" in body)
            check("directory request does not serve the overridden packed file",
                  http_get("/index.html/?v=1")[0] == 404)
            check("first packed index precedes second disk candidate",
                  b"pack-about" in http_get("/", host="h1.local")[1])
            for name in MIME_CASES:
                (www / name).write_bytes(name.encode())
            check_mime("disk")
            code, body = http_get("/about.html")
            check("pack fallback for others",
                  code == 200 and b"pack-about" in body)

            check_live_override(www, (site / "wwwroot" / "big.js").read_bytes())
            (www / "about.html").write_bytes(b"disk-error")
            check("disk wins for the same index candidate",
                  http_get("/", host="h1.local") == (200, b"disk-error"))
            check("custom 404 disk override",
                  http_get("/missing.html", host="h3.local") == (404, b"disk-error"))
            (www / "about.html").unlink()
            check("packed 404 restored", b"pack-about" in http_get("/missing.html", host="h3.local")[1])

            # ---- 7. 删覆盖恢复包内 ----
            (www / "index.html").unlink()
            time.sleep(0.5)
            code, body = http_get("/index.html")
            check("pack restored after override removed",
                  code == 200 and b"pack-index" in body)
        finally:
            wait_down(proc)

        # Damage a stored body only. The archive index and other entries remain valid.
        data = runexe.read_bytes()
        assert data.count(b"pack-about") == 1
        runexe.write_bytes(data.replace(b"pack-about", b"pack-abouX"))
        proc = subprocess.Popen([str(runexe)], cwd=str(rundir),
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        try:
            check("valid entries still readable", wait_up(PORT) and http_get("/")[0] == 200)
            check("unreadable indexed file returns 500", http_get("/about.html")[0] == 500)
            check("unreadable first index does not fall through to the second",
                  http_get("/", host="h1.local")[0] == 500)
            for url, status in [("/missing", 404), ("/about.html", 500)]:
                code, body = http_get(url, host="h3.local")
                check(f"unreadable custom {status} falls back without recursion",
                      code == status and f"<h1>{status}</h1>".encode() in body)
        finally:
            wait_down(proc)
        shutil.copy2(packed, runexe)
        shutil.copymode(exe, runexe)

        # ---- 8. --no-vfs ----
        proc = subprocess.Popen([str(runexe), "--no-vfs"], cwd=str(rundir),
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, encoding="utf-8", errors="replace")
        try:
            time.sleep(2)
            output = proc.stdout.read() if proc.stdout is not None else ""
        finally:
            wait_down(proc)
        # 磁盘上无 xs.json → 应走磁盘路径并失败（而非读包）
        check("--no-vfs ignores pack",
              proc.returncode not in (0,) and "app pack" not in (output or ""),
              output or "")

        # ---- 9. 无磁盘根：static.index 候选（回归：旧代码写死 index.html） ----
        siteidx = tmp_path / "siteidx"
        www2 = siteidx / "wwwroot"
        www2.mkdir(parents=True)
        (www2 / "home.html").write_text(
            "<html><body>pack-home-index</body></html>", encoding="utf-8")
        (siteidx / "main.c").write_text(
            "#include <xsbase.h>\n"
            "XS_RequestResult RequestProc(XS_HttpReq* req)\n"
            "{ (void)req; return XS_FALLBACK; }\n", encoding="utf-8")
        large = bytes(range(256)) * 16384
        (www2 / "large.bin").write_bytes(large)
        files = {n: large[:n] for n in (0, 1, 1967, 1968)}
        for n, data in files.items():
            (www2 / f"{n}.bin").write_bytes(data)
        for name in MIME_CASES:
            (www2 / name).write_bytes(name.encode())
        with socket.socket() as tls_sock:
            tls_sock.bind(("127.0.0.1", 0))
            tls_port = tls_sock.getsockname()[1]
        (siteidx / "xs.json").write_text(
            json.dumps({"services": [{"enabled": True, "class": "http",
                       "name": "t2", "ip": "127.0.0.1", "port": PORT,
                       "tls": True, "ip_tls": "127.0.0.1", "port_tls": tls_port,
                       "host_default": {"enabled": True, "name": "h",
                                        "tls_cert": str(ROOT / "release/tls/xtps_cert.pem"),
                                        "tls_key": str(ROOT / "release/tls/xtps_key.pem"),
                                        "host": "h.local", "path": "wwwroot",
                                        "devlang": "c", "devfile": "main.c",
                                        "static": {"error_pages": {"404": "large.bin"},
                                                   "index": ["home.html",
                                                              "index.html"]}}}]}),
            encoding="utf-8")
        packed2 = tmp_path / "packed2.exe"
        r = run_xs(exe, "pack", str(siteidx), "-o", str(packed2))
        check("pack static.index site exits 0", r.returncode == 0,
              r.stdout + r.stderr)
        rundir2 = tmp_path / "run2"
        rundir2.mkdir()          # 不建 wwwroot：pRoot 打开失败，纯包内模式
        runexe2 = rundir2 / "app.exe"
        shutil.copy2(packed2, runexe2)
        shutil.copymode(exe, runexe2)
        proc = subprocess.Popen([str(runexe2)], cwd=str(rundir2),
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, encoding="utf-8", errors="replace")
        try:
            check("server up without disk root", wait_up(PORT))
            check_mime("packed")
            check_file_pipeline(PORT, False, files)
            check_file_pipeline(tls_port, True, files)
            conn = http.client.HTTPSConnection("127.0.0.1", tls_port, timeout=8,
                                                context=ssl._create_unverified_context())
            try:
                conn.request("GET", "/large.bin")
                response = conn.getresponse()
                check("TLS packed data across partial writes", response.read() == large)
                for method in ("HEAD", "GET"):
                    conn.request(method, "/missing")
                    response = conn.getresponse()
                    payload = response.read()
                    check(f"TLS packed custom 404 {method} without disk root",
                          response.status == 404 and int(response.getheader("Content-Length")) == len(large)
                          and payload == (large if method == "GET" else b""))
                conn.request("GET", "/home.html")
                check("TLS packed next request", b"pack-home-index" in conn.getresponse().read())
            finally:
                conn.close()
            code, body = http_get("/")
            check("GET / honors static.index candidates",
                  code == 200 and b"pack-home-index" in body, f"status={code}")
            check("trailing slash requires a directory without a disk root",
                  http_get("/home.html/")[0] == 404)
            code, _ = http_get("/index.html")
            check("second candidate not present as file", code == 404,
                  f"status={code}")
        finally:
            wait_down(proc)

    print(f"\n{PASSED} pass, {FAILED} fail")
    return 1 if FAILED > 0 else 0


if __name__ == "__main__":
    sys.exit(main())
