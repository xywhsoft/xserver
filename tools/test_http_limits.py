"""HTTP/TLS deadlines, pipeline continuation, reload and process admission."""
import argparse
import http.client
import json
import os
from pathlib import Path
import select
import shutil
import signal
import socket
import ssl
import subprocess
import tempfile
import time

from http_admission import BODY, REQUEST, admitted_http, assert_refused, reload_all
from lifecycle_reload_test import ROOT, free_port, submit_reload, wait_port, wait_reload, write_config


def connect(port, tls=False, slow=False, paced=False):
    sock = socket.socket()
    sock.settimeout(4)
    if paced:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
    if slow:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2048)
    sock.connect(("127.0.0.1", port))
    if tls:
        sock = ssl._create_unverified_context().wrap_socket(sock, server_hostname="localhost")
    return sock


def check_pipeline(sock, count):
    sock.sendall(REQUEST * count)
    data = bytearray()
    while data.count(BODY) < count:
        block = sock.recv(65536)
        assert block, (count, data.count(BODY), data[-100:])
        data.extend(block)
    assert data.count(b"200 OK") == count and data.endswith(BODY), data[-100:]


def file_pipeline(sock, paced=False):
    # Wait longer than send_timeout in total, while continuing to receive.
    sock.sendall(b"GET /file.bin HTTP/1.1\r\nHost: localhost\r\n\r\n" + REQUEST * 40)
    with sock.makefile("rb") as reader:
        for i in range(41):
            assert reader.readline().startswith(b"HTTP/1.1 200 ")
            headers = http.client.parse_headers(reader)
            size = int(headers["Content-Length"])
            if not i:
                assert size == 8 << 20
                # A queued IOCP write (including Windows Server's 512 KiB
                # TransmitFile) may take several deadlines to finish even
                # when the client is making steady progress.
                block = (32 if paced else 128) << 10
                for part in range(size // block):
                    assert reader.read(block) == b"f" * block
                    if not paced or part < 24:
                        time.sleep(.08 if paced else .015)
            else:
                assert reader.read(size) == BODY
    check_pipeline(sock, 1)


def file_idle(exe, packed):
    # A slow, steady reader can go several idle periods without a low-water
    # callback. Exercise the disk and VFS send paths, with and without a
    # separate send deadline, then verify that idle keep-alive still expires.
    from test_guard import Site
    with tempfile.TemporaryDirectory(prefix="xs-file-idle-") as raw:
        site = Site(exe, Path(raw))
        shutil.copyfile(ROOT/"release/script/http_main.c", site.site/"app.c")
        shutil.copytree(ROOT/"release/tls", site.site/"tls")
        (site.site/"web/file.bin").write_bytes(b"f" * (8 << 20))
        secure = free_port()
        while secure == site.port:
            secure = free_port()
        site.service.update(tls=True, ip_tls="127.0.0.1", port_tls=secure,
                            idle_timeout=400, send_timeout=500 if packed else 0)
        site.service["host_default"].update(tls_cert="tls/xtps_cert.pem", tls_key="tls/xtps_key.pem")
        site.data = {"engine": {"workers": 2}, "services": [site.service]}
        with site.running(packed=packed, ready=False):
            site.wait("[xs] running")
            for target, tls in ((site.port, False), (secure, True)):
                with connect(target, tls, paced=True) as sock:
                    file_pipeline(sock, paced=True)
                    sock.settimeout(2)
                    assert sock.recv(1) == b"", "idle keep-alive survived the download"
            if not packed:
                # With no send_timeout, mere backlog must not count as activity.
                # The old generation must drain even if neither client reads again.
                with connect(site.port, slow=True) as plain, connect(secure, True, slow=True) as tls:
                    for sock in (plain, tls):
                        sock.sendall(b"GET /file.bin HTTP/1.1\r\nHost: localhost\r\n\r\n")
                        assert sock.recv(1) == b"H"
                    assert reload_all(site.port)["status"] == "succeeded"
                    site.wait("generation finalized: server 'http' (connections=0)", timeout=9)
        assert site.proc.returncode == 0, site.log()[-1000:]


def trickle(sock, prefix):
    start = time.monotonic()
    sock.sendall(prefix)
    sock.settimeout(.06)
    while time.monotonic() - start < 1.8:
        try:
            try:
                assert not sock.recv(1), "unexpected response"
                break
            except socket.timeout:
                sock.sendall(b"x")
        except (ConnectionError, ssl.SSLError):
            break
    else:
        raise AssertionError("incomplete request survived its deadline")
    assert time.monotonic() - start >= .20, "connection closed before the configured timeout"


LIMIT = 32768
POST = b"POST /echo HTTP/1.1\r\nHost: localhost\r\n"
CHUNKED = POST + b"Transfer-Encoding: chunked\r\n\r\n"


def fixed(n):
    return POST + b"Content-Length: %d\r\n\r\n" % n


def response(reader, status=200, expected=None):
    line = reader.readline()
    assert line.startswith(b"HTTP/1.1 %d " % status), line
    headers = http.client.parse_headers(reader)
    data = reader.read(int(headers["Content-Length"]))
    if expected is not None:
        assert data == expected, (len(data), data[:80])
    if status == 503:
        assert headers["Connection"] == "close" and not data


def body_budget(port, secure, cfg, config):
    def request(data, status=200, expected=None):
        # With one slot held, the last client's close may still be pending.
        # Admit a GET first, then send the body-budget probe exactly once.
        with admitted_http(port) as client, client.sock.makefile("rb") as reader:
            client.sock.sendall(data)
            response(reader, status, expected)

    full = b"x" * LIMIT
    request(fixed(LIMIT + 1), 503)
    request(fixed(1 << 21), 413)
    request(fixed(LIMIT) + full, 200, full)  # previous timeouts released their reservations
    config["services"][0]["body_timeout"] = 4000
    cfg.write_text(json.dumps(config), encoding="utf8")
    assert reload_all(port)["status"] == "succeeded"
    with connect(secure, True) as old, old.makefile("rb") as reader:
        old.sendall(REQUEST + fixed(LIMIT))
        response(reader, 200, BODY)
        assert reload_all(port)["status"] == "succeeded"
        request(fixed(1) + b"x", 503)
        request(REQUEST, 200, BODY)
        old.sendall(full)
        response(reader, 200, full)
        request(fixed(LIMIT) + full, 200, full)

    for target, tls in ((port, False), (secure, True)):
        with connect(target, tls) as held, held.makefile("rb") as reader:
            prefix = b"2\r\nab\r\n0\r\nX-Sum: "
            held.sendall(REQUEST + CHUNKED + prefix)
            response(reader, 200, BODY)
            time.sleep(.05)
            free = LIMIT - len(prefix)
            request(fixed(free) + full[:free], 200, full[:free])
            request(fixed(free + 1), 503)  # includes the incomplete trailer
            held.sendall(b"yes\r\n\r\n" + REQUEST)
            response(reader, 200, b"ab")
            response(reader, 200, BODY)
            # Exactly one budget per message, even if both arrive in one read.
            data = b"z" * (LIMIT - 13)
            wire = b"%x\r\n" % len(data) + data + b"\r\n0\r\n\r\n"
            assert len(wire) == LIMIT
            held.sendall(CHUNKED + wire + fixed(LIMIT) + full)
            response(reader, 200, data)
            response(reader, 200, full)
            # A split trailer crossing the probe window and an ignored body before a pipeline.
            padding = b"X-Pad: " + b"z" * 6000 + b"\r\n"
            ignored = REQUEST[:-2] + padding * 7 + b"Transfer-Encoding: chunked\r\n\r\n"
            held.sendall(ignored + b"3ff0\r\n" + b"c" * 16368 + b"\r\n0\r\nX-End: test\r\n\r\n" + REQUEST)
            response(reader, 200, BODY)
            response(reader, 200, BODY)
            held.sendall(CHUNKED + b"8000\r\n" + full[:100])
            time.sleep(.05)
            held.sendall(full[100:])
            response(reader, 503)
        if tls:
            # A rejected upload spans multiple TLS records. Even a trailing record
            # must leave transport reads unblocked so EOF releases the second slot.
            with connect(secure, True) as rejected, rejected.makefile("rb") as reader:
                rejected.sendall(fixed(LIMIT + 1) + full)
                response(reader, 503)
            with connect(port) as probe:
                check_pipeline(probe, 1)
                with admitted_http(port):
                    check_pipeline(probe, 1)
        request(fixed(LIMIT) + full, 200, full)
        # Both incomplete uploads need the entire budget. Either worker
        # can win, but only the rejected upload can reply before completion.
        with admitted_http(target, tls=tls) as first, admitted_http(target, tls=tls) as second:
            uploads = [first.sock, second.sock]
            for sock in uploads:
                sock.sendall(fixed(LIMIT) + b"x")
            ready, _, _ = select.select(uploads, [], [], 3)
            assert len(ready) == 1, "expected exactly one rejected upload"
            with ready[0].makefile("rb") as reader:
                response(reader, 503)
            ready[0].close()
            request(fixed(1), 503)
        # The peer closed first. Wait for its worker to receive the terminal event.
        start = time.monotonic()
        while True:
            client = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
            try:
                client.request("POST", "/echo", full)
                reply = client.getresponse()
                if reply.status == 200:
                    assert reply.read() == full
                    break
                assert reply.status == 503, reply.status
            except (ConnectionError, http.client.RemoteDisconnected):
                pass
            finally:
                client.close()
            assert time.monotonic() - start < 2, "body admission did not recover"
            time.sleep(.03)
    print("PASS HTTP/TLS body budget, split trailer, pipelining, disconnect and cross-generation recovery")


def head_boundary(port, tls, limit):
    # The last LF completes the head exactly at the limit, with the body
    # and another request already queued. Only the head counts.
    body = b"x" * 4096
    prefix = fixed(len(body))[:-2] + b"X-Pad: "
    head = prefix + b"a" * (limit - len(prefix) - 4) + b"\r\n\r\n"
    partial = REQUEST[:-2] + b"X-Pad: "
    partial += b"b" * (limit - len(partial))
    for split in (False, True):
        with connect(port, tls) as sock, sock.makefile("rb") as reader:
            def send(data):
                if split:
                    sock.sendall(REQUEST + data[:limit - 1])
                    response(reader, 200, BODY)
                    data = data[limit - 1:]
                sock.sendall(data)

            send(head + body + REQUEST)
            response(reader, 200, body)
            response(reader, 200, BODY)
            send(partial)
            response(reader, 431)


def interrupted_preparation(exe, packed, shutdown):
    from test_guard import Site
    with tempfile.TemporaryDirectory(prefix="xs-interrupt-") as raw:
        site = Site(exe, Path(raw))
        command = (ROOT / "release/script/http_main.c").read_text(encoding="utf8")
        # The only live ServiceUnit can still query the controller after it joins.
        unit = "void ServiceUnit(XS_HostInfo* pHost)\n{"
        assert unit in command
        (site.site / "app.c").write_text(command.replace(unit, unit + """
    XS_ReloadResult r;
    if (xsReloadQuery(1, &r) && r.State == XS_RELOAD_CANCELLED)
        puts("Shutdown cancelled active reload");
"""), encoding="utf8")
        (site.site / "candidate.c").write_text(command, encoding="utf8")
        site.service.update(name="main", idle_timeout=0)
        site.data = {"engine": {"workers": 2}, "services": [site.service]}
        token = "candidate.c ("
        with site.running(packed=packed, ready=False):
            site.wait("[xs] running")
            if packed:
                site.config = Path(raw) / "xs.json"
            # Observe real preparation before superseding it. Only the first
            # snapshot contains these hosts, even after the disk override changes.
            site.service["hosts"] = [
                dict(site.service["host_default"], name=f"h{i}", host=f"h{i}.local", devfile="candidate.c")
                for i in range(48)
            ]
            site.save()
            first = submit_reload(site.port, "/reload-svr")
            assert first == 1
            site.wait(token)
            if not shutdown:
                del site.service["hosts"]
                site.save()
                latest = submit_reload(site.port, "/reload-all")
                observed = site.log().count(token)
                assert wait_reload(site.port, first)["status"] == "superseded"
                assert wait_reload(site.port, latest)["status"] == "succeeded"
                # At most the compilation already in progress may finish.
                assert site.log().count(token) <= observed + 1, site.log()
                with admitted_http(site.port):
                    pass
        assert site.proc.returncode == 0, site.log()
        trace = site.log()
        assert trace.count("generation finalized:") == (1 if shutdown else 2), trace
        if shutdown:
            assert "Shutdown cancelled active reload" in trace, trace
        assert "candidate failed:" not in trace, trace


def reload_after_finalization(site, path, count):
    # The finalizer logs before it releases the budget slot. Only that
    # transient rejection can be retried after all expected log entries.
    site.wait("generation finalized:", count)
    deadline = time.monotonic() + 5
    while True:
        result = wait_reload(site.port, submit_reload(site.port, path))
        if result["status"] == "succeeded":
            return
        assert result["status"] == "failed" and "retired generation budget" in result["message"], result
        assert time.monotonic() < deadline, result
        time.sleep(.03)


def failed_batch_preparation(exe, packed, bind_conflict):
    # Keep the main reaper inside ServiceUnit. Both a late compile error and
    # a partial bind must allow recovery before this callback returns.
    from test_guard import Site
    with tempfile.TemporaryDirectory(prefix="xs-prepare-rollback-") as raw:
        site = Site(exe, Path(raw))
        release = Path(raw) / "release.flag"
        command = (ROOT / "release/script/http_main.c").read_text(encoding="utf8")
        unit = "void ServiceUnit(XS_HostInfo* pHost)\n{"
        assert unit in command
        (site.site / "app.c").write_text(command.replace(unit, unit + """
    if (!g_Ready) {
        puts("Unit before Init");
        return;
    }
    if (!g_ReloadCount) {
        puts("Holding first Unit");
        fflush(stdout);
        for (int i = 0; i < 3000; ++i) {
            FILE *flag = fopen(RELEASE_FILE, "rb");
            if (flag) { fclose(flag); break; }
            xrtSleep(10);
        }
        puts("Released first Unit");
        fflush(stdout);
    }
""".replace("RELEASE_FILE", json.dumps(release.as_posix()))), encoding="utf8")
        (site.site / "bad.c").write_text("int broken( {", encoding="utf8")
        site.service.update(name="main", idle_timeout=0)
        site.data = {"engine": {"workers": 2, "retired_limit": 2}, "services": [site.service]}

        def reload_all_now():
            return wait_reload(site.port, submit_reload(site.port, "/reload-all"))

        with site.running(packed=packed, ready=False):
            site.wait("[xs] running")
            if packed:
                site.config = Path(raw) / "xs.json"
            try:
                assert reload_all_now()["status"] == "succeeded"
                site.wait("Holding first Unit")
                with socket.socket() as blocker:
                    if hasattr(socket, "SO_EXCLUSIVEADDRUSE"):
                        blocker.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
                    blocker.bind(("127.0.0.1", 0))
                    blocker.listen()
                    extra = dict(site.service, name="extra", port=free_port())
                    last = dict(site.service, name="last", port=blocker.getsockname()[1],
                                host_default=site.service["host_default"].copy())
                    if not bind_conflict:
                        last["host_default"]["devfile"] = "bad.c"
                    site.data["services"].extend([extra, last])
                    site.save()
                    result = reload_all_now()
                    reason = "listen failed" if bind_conflict else "script compile failed"
                    assert result["status"] == "failed" and reason in result["message"], result
                    assert ("server 'extra' http bound" in site.log()) == bind_conflict, site.log()
                    with admitted_http(site.port):
                        pass

                if bind_conflict:
                    # Only the three unpublished candidates may finalize here.
                    reload_after_finalization(site, "/reload-all", 3)
                else:
                    last["host_default"]["devfile"] = "app.c"
                    site.save()
                    result = reload_all_now()
                    assert result["status"] == "succeeded", result
                for port in (site.port, extra["port"], last["port"]):
                    with admitted_http(port):
                        pass
                assert "Released first Unit" not in site.log(), site.log()
                # Both real replacements still count against the budget.
                result = wait_reload(site.port, submit_reload(site.port, "/reload-svr"))
                assert result["status"] == "failed" and "retired generation budget" in result["message"], result
            finally:
                release.touch()
        assert site.proc.returncode == 0, site.log()
        assert "Unit before Init" not in site.log(), site.log()
        assert site.log().count("generation finalized:") == (8 if bind_conflict else 5), site.log()


def retirement_preflight(exe, packed):
    # Pin the first generation. A rejected reload must not compile another
    # script or enqueue a throwaway generation while the budget is full.
    from test_guard import Site
    with tempfile.TemporaryDirectory(prefix="xs-retire-budget-") as raw:
        site = Site(exe, Path(raw))
        shutil.copyfile(ROOT/"release/script/http_main.c", site.site/"app.c")
        site.service.update(name="main", idle_timeout=0)
        site.data = {"engine": {"workers": 2, "retired_limit": 1}, "services": [site.service]}

        def reload_path(path):
            return wait_reload(site.port, submit_reload(site.port, path))

        with site.running(packed=packed, ready=False):
            site.wait("[xs] running")
            with admitted_http(site.port) as old:
                original = old.sock
                assert reload_path("/reload")["status"] == "succeeded"
                for path in ("/reload", "/reload-svr", "/reload-all"):
                    result = reload_path(path)
                    assert result["status"] == "failed" and "retired generation budget" in result["message"], result
                old.request("GET", "/text")
                reply = old.getresponse()
                assert reply.status == 200 and reply.read() == BODY and old.sock is original
                assert site.log().count("[xs] script loaded:") == 2, site.log()

            reload_after_finalization(site, "/reload-svr", 1)
            with admitted_http(site.port):
                pass
        assert site.proc.returncode == 0, site.log()
        assert site.log().count("generation finalized:") == 3, site.log()


def head_limits_and_retirement(exe, packed):
    # Keep both clients open after close_notify. The retiring generation
    # must still enforce the earlier HTTP deadlines and release its body.
    from test_guard import Site
    with tempfile.TemporaryDirectory(prefix="xs-retire-http-") as raw:
        site = Site(exe, Path(raw))
        shutil.copyfile(ROOT/"release/script/http_main.c", site.site/"app.c")
        shutil.copytree(ROOT/"release/tls", site.site/"tls")
        secure = free_port()
        while secure == site.port:
            secure = free_port()
        # A non-repeating block boundary before and after the move from
        # 64 KiB to 256 KiB disk reads, with a short final block.
        small = bytes(range(251)) * 2611
        (site.site/"web/other.bin").write_bytes(small)
        (site.site/"web/large.bin").write_bytes(b"f" * (8 << 20))
        site.service.update(tls=True, ip_tls="127.0.0.1", port_tls=secure,
                            idle_timeout=0, retire_timeout=200, header_timeout=900, body_timeout=900,
                            header_limit=512)
        site.service["host_default"].update(tls_cert="tls/xtps_cert.pem", tls_key="tls/xtps_key.pem")
        site.data = {"engine": {"workers": 2, "http_body_limit": LIMIT}, "services": [site.service]}
        with site.running(packed=packed, ready=False):
            site.wait("[xs] running")
            for target, tls in ((site.port, False), (secure, True)):
                head_boundary(target, tls, site.service["header_limit"])
            # No send or idle deadline can evict the stalled readers. Their
            # downloads must not hold up an unrelated static response.
            with connect(site.port, slow=True) as a, connect(site.port, slow=True) as b:
                for sock in (a, b):
                    sock.sendall(b"GET /large.bin HTTP/1.1\r\nHost: localhost\r\n\r\n")
                    assert sock.recv(1) == b"H"
                time.sleep(.15)
                with admitted_http(site.port) as client:
                    client.request("GET", "/other.bin")
                    reply = client.getresponse()
                    assert reply.status == 200 and reply.read() == small
                    check_pipeline(client.sock, 1)
            with connect(secure, True) as head, connect(secure, True) as body:
                start = time.monotonic()
                for sock, prefix in ((head, REQUEST[:-2]), (body, fixed(LIMIT) + b"x")):
                    sock.sendall(REQUEST + prefix)
                    with sock.makefile("rb") as reader:
                        response(reader, 200, BODY)
                assert reload_all(site.port)["status"] == "succeeded"
                site.wait("generation finalized: server 'http' (connections=0)", timeout=3)
                assert time.monotonic() - start >= .8
                with admitted_http(site.port) as client:
                    client.request("POST", "/echo", b"y" * LIMIT)
                    reply = client.getresponse()
                    assert reply.status == 200 and reply.read() == b"y" * LIMIT
        assert site.proc.returncode == 0, site.log()[-1000:]


def http10_persistence(port, tls):
    head = b"HEAD /file.bin HTTP/1.0\r\n"
    with connect(port, tls) as sock, sock.makefile("rb") as reader:
        sock.sendall(head + b"\r\n" + REQUEST)
        assert reader.readline().startswith(b"HTTP/1.0 200 ")
        assert int(http.client.parse_headers(reader)["Content-Length"]) == 8 << 20
        assert reader.read(1) == b"", "HTTP/1.0 reused without a keep-alive request"
    with connect(port, tls) as sock, sock.makefile("rb") as reader:
        sock.sendall(head + b"Connection: keep-alive\r\n\r\n" + head + b"\r\n")
        assert reader.readline().startswith(b"HTTP/1.0 200 ")
        assert http.client.parse_headers(reader)["Connection"] == "keep-alive"
        assert reader.readline().startswith(b"HTTP/1.0 200 ")
        http.client.parse_headers(reader)
        assert reader.read(1) == b""


def exercise(port, secure, cfg, config):
    for tls, target in [(False, port), (True, secure)]:
        http10_persistence(target, tls)
        for prefix in (b"GET /text HTTP/1.1\r\nHost: ",
                       b"POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 100\r\n\r\nx",
                       b"POST /echo HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n64\r\nx"):
            with connect(target, tls) as sock:
                trickle(sock, prefix)
        with connect(target, tls) as sock:
            # A head can end mid-block or cross into a later TCP read/TLS record.
            # The last byte completes it with the next two requests in the same write.
            fields = b"".join(b"X-Pad-%d: " % i + b"x" * 512 + b"\r\n" for i in range(20))
            sock.sendall(REQUEST[:-2] + fields + b"\r")
            time.sleep(.04)
            sock.sendall(b"\n" + REQUEST * 2)
            with sock.makefile("rb") as reader:
                for _ in range(3):
                    response(reader, 200, BODY)
            check_pipeline(sock, 129)
            time.sleep(.55)
            check_pipeline(sock, 1)
            file_pipeline(sock)
        if os.name == "nt" and not tls:
            with connect(target, paced=True) as sock:
                file_pipeline(sock, paced=True)
        with connect(port) as held, connect(target, tls, slow=True) as stuck:
            check_pipeline(held, 1)
            stuck.sendall(b"GET /big.bin HTTP/1.1\r\nHost: localhost\r\n\r\n")
            assert stuck.recv(1) == b"H"
            assert_refused(port)
            with admitted_http(port):
                check_pipeline(held, 1)
        print("PASS", "TLS" if tls else "HTTP", "fixed deadlines, idle reuse, 129 responses and stalled send recovery")

    with admitted_http(port) as old:
        original = old.sock
        result = reload_all(port)
        assert result["status"] == "succeeded", result
        with admitted_http(port):
            assert_refused(port)
        result = reload_all(port)
        assert result["status"] == "failed" and "retired generation budget" in result["message"], result
        old.request("GET", "/text")
        reply = old.getresponse()
        assert reply.status == 200 and reply.read() == BODY and old.sock is original
    time.sleep(.3)
    result = reload_all(port)
    assert result["status"] == "succeeded", result
    for key in ("stream_buffer_limit", "http_body_limit", "retired_limit"):
        config["engine"][key] += 1
        cfg.write_text(json.dumps(config), encoding="utf8")
        result = reload_all(port)
        assert result["status"] == "failed" and key in result["message"], result
        config["engine"][key] -= 1
    print("PASS cross-generation buffer and retirement limits, rollback and recovery")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    args = parser.parse_args()
    for packed in (False, True):
        for shutdown in (False, True):
            interrupted_preparation(args.exe.resolve(), packed, shutdown)
    print("PASS superseded preparation, shutdown cancellation and generation cleanup")
    for packed in (False, True):
        for bind_conflict in (False, True):
            failed_batch_preparation(args.exe.resolve(), packed, bind_conflict)
        retirement_preflight(args.exe.resolve(), packed)
    print("PASS compile and bind rollback, host/server/all retirement budget preflight and recovery")
    for packed in (False, True):
        head_limits_and_retirement(args.exe.resolve(), packed)
    print("PASS HTTP/TLS head limits, concurrent file downloads and retiring TLS deadlines")
    for packed in (False, True):
        file_idle(args.exe.resolve(), packed)
    print("PASS HTTP/TLS idle during paced disk and VFS downloads and after drain")
    port, secure = free_port(), free_port()
    while secure == port:
        secure = free_port()
    with tempfile.TemporaryDirectory(prefix="xs-limits-") as temp:
        app = Path(temp)
        cfg = app / "xs.json"
        shutil.copytree(ROOT / "release/script", app / "script")
        (app / "wwwroot").mkdir()
        (app / "wwwroot/file.bin").write_bytes(b"f" * (8 << 20))
        with (app / "wwwroot/big.bin").open("wb") as big:
            big.truncate(32 << 20)
        write_config(cfg, port, marker=1)
        config = json.loads(cfg.read_text(encoding="utf8"))
        config["engine"].update(workers=4, stream_limit=3, stream_buffer_limit=4 << 20,
                                http_body_limit=LIMIT, retired_limit=1)
        service = config["services"][0]
        service.update(tls=True, ip_tls="127.0.0.1", port_tls=secure, header_timeout=350,
                       body_timeout=350, send_timeout=500, sample_private="XS_DO_NOT_LOG_CUSTOM")
        service["host_default"].update(tls_cert=str(ROOT / "release/tls/xtps_cert.pem"),
                                       tls_key=str(ROOT / "release/tls/xtps_key.pem"))
        cfg.write_text(json.dumps(config), encoding="utf8")
        with (app / "xs.log").open("w+b") as log:
            proc = subprocess.Popen([str(args.exe.resolve()), str(cfg)], cwd=app,
                                    stdout=log, stderr=subprocess.STDOUT,
                                    creationflags=subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0)
            try:
                wait_port(port)
                exercise(port, secure, cfg, config)
                body_budget(port, secure, cfg, config)
            finally:
                if proc.poll() is None:
                    proc.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGTERM)
                    try:
                        proc.wait(timeout=12)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait()
                log.seek(0)
                output = log.read()
                if proc.returncode:
                    print(output[-2000:])
                assert proc.returncode == 0 and b"XS_DO_NOT_LOG_CUSTOM" not in output, proc.returncode


if __name__ == "__main__":
    main()
