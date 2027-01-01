"""Packed-site reload: immutable VFS snapshots, disk overrides and rollback."""
from __future__ import annotations

import argparse
from contextlib import closing
import http.client
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
import time

from test_extensions_runtime import SQLITE_ADDON_PROBE

ROOT = Path(__file__).resolve().parents[1]
PROBE = r'''
#include <xsbase.h>
#include <libtcc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(XS_USE_GRAPHQLITE) || defined(XS_USE_SQLITE_VEC)
#include <sqlite3.h>
#ifdef XS_USE_GRAPHQLITE
#include <graphqlite.h>
#endif
#ifdef XS_USE_SQLITE_VEC
#include <sqlite-vec.h>
#endif
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "SQLite reload probe: %s\n", #x); exit(5); } } while (0)
''' + SQLITE_ADDON_PROBE + r'''
#endif
#define PROBE_VERSION "pack-v1"
extern int tcc_vfs_open(const char*, int, ...);
extern int tcc_vfs_read(int, void*, size_t);
extern int tcc_vfs_close(int);
extern FILE* tcc_vfs_fopen(const char*, const char*);
extern int tcc_vfs_fclose(FILE*);
extern int tcc_vfs_mount_memory(const char*, const void*, size_t);
extern int tcc_vfs_unmount(const char*);

static int CheckLibrary(void) {
    // /tcc/lib/ + this exact archive name occupies 1027 bytes before the suffix.
    char name[1050] = ":.//";
    for (int i = 0; i < 503; ++i) strcat(name, "./");
    strcat(name, "libtcc1.a");
    TCCState *state = xsCreateTCC();
    if (!state) return 0;
    int loaded = tcc_add_library(state, name);
    strcat(name, ".missing");
    int missing = tcc_add_library(state, name);
    tcc_delete(state);
    return loaded == 0 && missing < 0;
}

static int CheckSources(void) {
    const char* key = "/xs/site/Headers/Used.h";
    char data[8];
    int original = tcc_vfs_open(key, 0);
    if (original < 0 || !tcc_vfs_mount_memory(key, "overlay", 7)) return 0;
    int dynamic = tcc_vfs_open(key, 0);
    if (dynamic < 0 || !tcc_vfs_unmount(key)) return 0;
    // Both descriptors keep their original data after unmount.
    if (tcc_vfs_read(original, data, 8) != 8 || memcmp(data, "#include", 8) ||
        tcc_vfs_read(dynamic, data, 8) != 7 || memcmp(data, "overlay", 7)) return 0;
    if (tcc_vfs_close(original) || tcc_vfs_close(dynamic)) return 0;
    FILE* restored = tcc_vfs_fopen(key, "rb");
    return restored && !tcc_vfs_fclose(restored) && CheckLibrary();
}
static XS_HostInfo* owner;
void ServiceInit(XS_HostInfo* host) { owner = host; }
XS_RequestResult RequestProc(XS_HttpReq* req) {
    char path[128], body[160], response[512];
    size_t n = req->head->Target.Size;
    int status = 200, length;
    XS_ReloadId id = 0;
    if (req->host != owner || n >= sizeof(path)) return XS_FALLBACK;
    memcpy(path, req->head->Target.Data, n); path[n] = 0;
    if (!strcmp(path, "/revision")) {
#if defined(XS_USE_GRAPHQLITE) || defined(XS_USE_SQLITE_VEC)
        CheckExtensionDb(OpenExtensionDb());
#endif
        snprintf(body, sizeof(body), "%s", PROBE_VERSION);
    }
    else if (!strcmp(path, "/config"))
        strcpy(body, xrtValueObjectGet(req->server->Custom, XRT_STR_LITERAL("override")) ? "disk" : "pack");
    else if (!strcmp(path, "/sources"))
        strcpy(body, CheckSources() ? "restored" : "failed");
    else if (!strcmp(path, "/submit/all")) id = xsReloadAllSubmit();
    else if (!strcmp(path, "/submit/server")) id = xsReloadServerSubmit("t");
    else if (!strcmp(path, "/submit/host")) {
        XS_ServerInfo* server = xsServerFind("t");
        XS_HostInfo* host = server ? xsHostFind(server, req->host->Name) : NULL;
        id = host ? xsReloadHostSubmit(host) : 0;
        xsServerRelease(server);
    }
    else if (!strncmp(path, "/status/", 8)) {
        XS_ReloadResult result;
        XS_ReloadId ticket = 0;
        for (size_t i = 8; i < n; ++i) ticket = ticket * 10 + (unsigned)(path[i] - '0');
        if (!xsReloadQuery(ticket, &result)) {
            status = 404; strcpy(body, "unknown");
        } else {
            const char* state = result.State == XS_RELOAD_SUCCEEDED ? "succeeded" :
                (result.State == XS_RELOAD_FAILED || result.State == XS_RELOAD_SUPERSEDED ||
                 result.State == XS_RELOAD_CANCELLED) ? "failed" : "pending";
            snprintf(body, sizeof(body), "{\"state\":\"%s\",\"revision\":%llu}",
                state, (unsigned long long)result.Revision);
        }
    } else return XS_FALLBACK;
    if (!strncmp(path, "/submit/", 8)) {
        status = id ? 202 : 503;
        snprintf(body, sizeof(body), "%llu", (unsigned long long)id);
    }
    length = snprintf(response, sizeof(response),
        "HTTP/1.1 %d Test\r\nContent-Length: %u\r\n\r\n%s",
        status, (unsigned)strlen(body), body);
    xrtNetStreamSend(req->tcp, response, (size_t)length);
    return XS_OK;
}
'''


def request(conn: http.client.HTTPConnection, path: str, host: str = "h0.local") -> tuple[int, str]:
    conn.request("GET", path, headers={"Host": host})
    response = conn.getresponse()
    return response.status, response.read().decode("utf-8")


def get(port: int, path: str, host: str = "h0.local") -> tuple[int, str]:
    with closing(http.client.HTTPConnection("127.0.0.1", port, timeout=5)) as conn:
        return request(conn, path, host)


def reload_site(port: int, kind: str, expected: str = "succeeded") -> int:
    status, body = get(port, "/submit/" + kind)
    assert status == 202 and int(body) > 0, (status, body)
    status_path = "/status/" + body
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        status, body = get(port, status_path)
        result = json.loads(body) if status == 200 else {}
        if result.get("state") in ("succeeded", "failed"):
            assert result["state"] == expected, result
            return int(result["revision"])
        time.sleep(0.03)
    raise AssertionError("reload did not reach a terminal state")


def check_hosts(port: int, expected: str) -> None:
    for i in range(4):
        assert get(port, "/revision", f"h{i}.local") == (200, expected)


def check(exe: Path) -> None:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    with tempfile.TemporaryDirectory(prefix="xs-packed-reload-") as temporary:
        root = Path(temporary)
        site, run = root / "site", root / "run"
        (site / "wwwroot").mkdir(parents=True)
        (run / "wwwroot").mkdir(parents=True)
        (site / "wwwroot/index.txt").write_text("packed static", encoding="utf-8")
        (site / "wwwroot/index.html").write_text("default index", encoding="utf-8")
        (site / "alternate").mkdir()
        (site / "alternate/index.html").write_text("alternate index", encoding="utf-8")
        # Nested source lookup uses TCC's ASCII-insensitive keys. Unused
        # headers must stay outside the shared archive data cache.
        headers = site / "Headers"
        headers.mkdir()
        (headers / "Used.h").write_text('#include "nested.inc"\n', encoding="utf-8")
        (headers / "Nested.inc").write_text('#define PROBE_VERSION "pack-v1"\n', encoding="utf-8")
        (headers / "Unused.h").write_text("/* unused */\n" * 8192, encoding="utf-8")
        # More than 511 UTF-8 bytes while still fitting short Windows temp paths.
        include = Path(*(["文" * 57] * 3))
        assert len(include.as_posix().encode("utf-8")) > 511
        (site / include).mkdir(parents=True)
        (site / include / "sdk.h").write_text('#include <headers/used.h>\n', encoding="utf-8")
        directory = Path("script")
        if os.name != "nt":
            # Exercise a real archive key beyond the old 1024-byte buffer.
            directory = directory.joinpath(*(["nested-" + "a" * 174] * 6))
            assert len(directory.as_posix()) > 1024
        scripts = site / directory
        scripts.mkdir(parents=True)
        overrides = run / directory
        overrides.mkdir(parents=True)
        # The first 1023 bytes of a valid include must not resolve a different file.
        prefix = f"/xs/site/{include.as_posix()}/".encode("utf-8")
        padded = "./" * 246 + "edge.h"
        assert len(prefix) + len(padded) == 1023
        (site / include / "edge.h").write_text('#error "truncated include"\n', encoding="utf-8")
        (site / include / "edge.h.real.h").write_text('#include "sdk.h"\n', encoding="utf-8")
        boundary = "./" * 1782 + "edge.h"
        assert len(prefix) + len(boundary) == 4095
        (scripts / "Local.h").write_text(
            f'#if !__has_include(<{boundary}>) || __has_include(<{boundary}.real.h>)\n'
            '#error "incorrect include boundary"\n#endif\n'
            f'#define SDK_HEADER "{padded}.real.h"\n#include SDK_HEADER\n', encoding="utf-8")
        (site / "Local.h").write_text('#error "package root shadowed script directory"\n', encoding="utf-8")
        packaged = PROBE.replace('#define PROBE_VERSION "pack-v1"', '#include "Local.h"')
        (scripts / "main.c").write_text(packaged, encoding="utf-8")
        # Missing paths still obey the config limit, even above 1 KiB.
        missing = "absent/" * 160 + "sdk"
        hosts = [{"enabled": True, "name": f"h{i}", "host": f"h{i}.local",
                  "path": "wwwroot", "devlang": "c", "devfile": (directory / "main.c").as_posix(),
                  "dev_inc": f"{missing};  ; \t{include.as_posix()}  ", "dev_lib": missing}
                 for i in range(4)]
        hosts[0]["static"] = {"index": ["missing.html", "index.txt"],
                              "error_pages": {"404": "index.txt"}}
        config = {"services": [{"enabled": True, "class": "http", "name": "t",
                                "ip": "127.0.0.1", "port": port,
                                "host_default": hosts[0], "hosts": hosts[1:]}]}
        (site / "xs.json").write_text(json.dumps(config), encoding="utf-8")
        if os.name != "nt":
            # A missing absolute path must not alias an entry under the package root.
            external = root / "external.c"
            mirror = site / external.relative_to(external.anchor)
            mirror.parent.mkdir(parents=True)
            mirror.write_text(PROBE, encoding="utf-8")
        packed = run / exe.name
        subprocess.run([str(exe), "pack", str(site), "-o", str(packed)],
                       check=True, capture_output=True, encoding="utf-8")
        shutil.copymode(exe, packed)
        # Verify cold-start selection separately from the VFS-only run below.
        disk_config = run / "xs.json"
        disk_config.write_text("{broken", encoding="utf-8")
        invalid = subprocess.run([str(packed)], cwd=site, capture_output=True, timeout=10)
        assert invalid.returncode == 1 and b"config load failed" in invalid.stdout
        config["services"][0]["override"] = True
        hosts[0]["path"] = "alternate"
        packed_index = hosts[0]["static"]["index"]
        hosts[0]["static"]["index"] = []
        hosts[0]["static"]["error_pages"]["404"] = "index.html"
        disk_config.write_text(json.dumps(config), encoding="utf-8")
        # A file occupying the disk root must reject startup and reload.
        blocked = run / "alternate"
        blocked.write_bytes(b"not a directory")
        invalid = subprocess.run([str(packed)], cwd=site, capture_output=True, timeout=10)
        assert invalid.returncode != 0 and b"cannot open static root" in invalid.stdout, invalid.stdout
        blocked.unlink()
        with subprocess.Popen([str(packed)], cwd=site, stdout=subprocess.DEVNULL,
                              stderr=subprocess.STDOUT) as cold:
            try:
                deadline = time.monotonic() + 15
                while True:
                    try:
                        assert get(port, "/config") == (200, "disk")
                        break
                    except OSError:
                        assert cold.poll() is None and time.monotonic() < deadline
                        time.sleep(0.05)
                reload_site(port, "all")
                assert get(port, "/config") == (200, "disk")
                assert get(port, "/") == (404, "alternate index")
                assert get(port, "/", "h1.local") == (200, "default index")
                blocked.write_bytes(b"not a directory")
                reload_site(port, "all", "failed")
                assert get(port, "/") == (404, "alternate index")
                blocked.unlink()
                hosts[0]["static"]["index"] = ["index.html", 123]
                disk_config.write_text(json.dumps(config), encoding="utf-8")
                reload_site(port, "all", "failed")
                assert get(port, "/") == (404, "alternate index")
                hosts[0]["path"] = "wwwroot"
                hosts[0]["static"]["index"] = packed_index
                hosts[0]["static"]["error_pages"]["404"] = "index.txt"
                with closing(http.client.HTTPConnection("127.0.0.1", port, timeout=5)) as old:
                    assert request(old, "/missing") == (404, "alternate index")
                    original = old.sock
                    disk_config.unlink()
                    reload_site(port, "all")
                    assert get(port, "/config") == (200, "pack")
                    assert get(port, "/") == (200, "packed static")
                    assert get(port, "/missing") == (404, "packed static")
                    assert request(old, "/missing") == (404, "alternate index")
                    assert request(old, "/index.html") == (200, "alternate index")
                    assert original is not None and old.sock is original
            finally:
                if cold.poll() is None:
                    cold.kill()
        del config["services"][0]["override"]
        print("PASS packed cold start and reload honor the same config override", flush=True)
        with (root / "server.log").open("wb") as output:
            # Deliberately use a different CWD: snapshots must resolve at the app.
            process = subprocess.Popen([str(packed)], cwd=site, stdout=output,
                                       stderr=subprocess.STDOUT, env=dict(os.environ, XS_VFS_DEBUG="1"))
            try:
                deadline = time.monotonic() + 15
                while time.monotonic() < deadline:
                    try:
                        if get(port, "/revision") == (200, "pack-v1"):
                            break
                    except OSError:
                        pass
                    if process.poll() is not None:
                        raise AssertionError("packed process exited before startup")
                    time.sleep(0.05)
                check_hosts(port, "pack-v1")
                assert get(port, "/sources") == (200, "restored")
                local = overrides / "Local.h"
                local.write_text('#define PROBE_VERSION "disk-header"\n', encoding="utf-8")
                # Keep the old generation, but route every request to its own script.
                with closing(http.client.HTTPConnection("127.0.0.1", port, timeout=5)) as old:
                    old.connect()
                    original = old.sock
                    for i in range(4):
                        old.request("GET", "/revision", headers={"Host": f"h{i}.local"})
                        response = old.getresponse()
                        assert response.status == 200 and response.read() == b"pack-v1"
                        assert old.sock is original
                        if i == 0:
                            reload_site(port, "all")
                            check_hosts(port, "disk-header")
                local.unlink()
                reload_site(port, "all")
                check_hosts(port, "pack-v1")
                print("PASS sibling header, disk override and fallback to packed header", flush=True)
                revisions = []
                for kind in ("all", "server", "host"):
                    revisions.append(reload_site(port, kind))
                    check_hosts(port, "pack-v1")
                    assert get(port, "/index.txt") == (200, "packed static")
                    assert get(port, "/") == (200, "packed static")
                    print("PASS VFS-only reload:", kind, flush=True)
                assert len(set(revisions)) == 1 and revisions[0] != 0
                (run / "xs.json").write_text("{ broken config", encoding="utf-8")
                reload_site(port, "all", "failed")
                check_hosts(port, "pack-v1")
                if os.name != "nt":
                    saved = hosts[0]["devfile"]
                    hosts[0]["devfile"] = str(external)
                    (run / "xs.json").write_text(json.dumps(config), encoding="utf-8")
                    reload_site(port, "all", "failed")
                    check_hosts(port, "pack-v1")
                    hosts[0]["devfile"] = saved
                    print("PASS missing external script has no archive fallback", flush=True)
                config["probe_marker"] = "disk override"
                (run / "xs.json").write_text(json.dumps(config), encoding="utf-8")
                (overrides / "main.c").write_text(PROBE.replace('"pack-v1"', '"disk-v2"'), encoding="utf-8")
                revision = reload_site(port, "all")
                assert revision != revisions[0]
                check_hosts(port, "disk-v2")
                print("PASS disk config + source overrides", flush=True)
                # Several candidates borrow the same source before a late host
                # fails text validation. Rollback must leave all live hosts intact.
                original = hosts[-1]["devfile"]
                hosts[-1]["devfile"] = (directory / "invalid.c").as_posix()
                (overrides / "invalid.c").write_bytes(b"/* bad text */\0")
                (run / "xs.json").write_text(json.dumps(config), encoding="utf-8")
                reload_site(port, "server", "failed")
                check_hosts(port, "disk-v2")
                hosts[-1]["devfile"] = original
                (run / "xs.json").write_text(json.dumps(config), encoding="utf-8")
                assert reload_site(port, "host") == revision
                check_hosts(port, "disk-v2")
                print("PASS shared source rollback and snapshot reuse after late host failure", flush=True)
                for directive in ('#include <{name}>', '#define LONG "{name}"\n#include LONG'):
                    source = directive.format(name="a" * 4096) + "\n" + PROBE
                    (overrides / "main.c").write_text(source, encoding="utf-8")
                    reload_site(port, "server", "failed")
                    check_hosts(port, "disk-v2")
                (overrides / "main.c").write_text("not valid C", encoding="utf-8")
                reload_site(port, "server", "failed")
                check_hosts(port, "disk-v2")
                print("PASS malformed config/source preserve the active generation", flush=True)
                (run / "xs.json").unlink()
                (overrides / "main.c").unlink()
                assert reload_site(port, "all") == revisions[0]
                check_hosts(port, "pack-v1")
                print("PASS removal of disk overrides restores VFS snapshots", flush=True)
                trace = (root / "server.log").read_text(encoding="utf-8", errors="replace")
                assert f"[vfs] open source: {directory.as_posix()}/Local.h" in trace
                assert f"[vfs] open source: {include.as_posix()}/edge.h.real.h" in trace
                assert f"[vfs] open source: {include.as_posix()}/sdk.h" in trace
                assert "[vfs] open source: Headers/Used.h" in trace
                assert "[vfs] open source: Headers/Nested.inc" in trace
                assert "[vfs] open source: Headers/Unused.h" not in trace
                print("PASS on-demand packed sources and nested case-insensitive includes", flush=True)
            except Exception:
                print((root / "server.log").read_text(encoding="utf-8", errors="replace"))
                raise
            finally:
                if process.poll() is None:
                    process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    args = parser.parse_args()
    check(args.exe.resolve())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
