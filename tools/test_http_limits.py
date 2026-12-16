"""HTTP/TLS deadlines, pipeline continuation, reload and process admission."""
import argparse
import http.client
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import ssl
import subprocess
import tempfile
import time

from lifecycle_reload_test import ROOT, free_port, get, submit_reload, wait_port, wait_reload, write_config


REQUEST = b"GET /text HTTP/1.1\r\nHost: localhost\r\n\r\n"
BODY = b"xs3 http ok"


def connect(port, tls=False, slow=False):
    sock = socket.socket()
    sock.settimeout(4)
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


def file_pipeline(sock):
    # Wait longer than send_timeout in total, while continuing to receive.
    sock.sendall(b"GET /file.bin HTTP/1.1\r\nHost: localhost\r\n\r\n" + REQUEST * 40)
    with sock.makefile("rb") as reader:
        for i in range(41):
            assert reader.readline().startswith(b"HTTP/1.1 200 ")
            headers = http.client.parse_headers(reader)
            size = int(headers["Content-Length"])
            if not i:
                assert size == 8 << 20
                for _ in range(64):
                    assert reader.read(128 << 10) == b"f" * (128 << 10)
                    time.sleep(.015)
            else:
                assert reader.read(size) == BODY
    check_pipeline(sock, 1)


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


def admitted(port):
    try:
        return get(port, "/text") == (200, BODY.decode())
    except (ConnectionError, http.client.RemoteDisconnected):
        return False


def recover(port):
    start = time.monotonic()
    while not admitted(port):
        assert time.monotonic() - start < 3, "admission did not recover"
        time.sleep(.04)


def exercise(port, secure, cfg, config):
    for tls, target in [(False, port), (True, secure)]:
        for prefix in (b"GET /text HTTP/1.1\r\nHost: ",
                       b"POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 100\r\n\r\nx",
                       b"POST /echo HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n64\r\nx"):
            with connect(target, tls) as sock:
                trickle(sock, prefix)
        with connect(target, tls) as sock:
            check_pipeline(sock, 129)
            time.sleep(.55)
            check_pipeline(sock, 1)
            file_pipeline(sock)
        with connect(port) as held, connect(target, tls, slow=True) as stuck:
            check_pipeline(held, 1)
            stuck.sendall(b"GET /big.bin HTTP/1.1\r\nHost: localhost\r\n\r\n")
            assert stuck.recv(1) == b"H"
            assert not admitted(port), "buffer reservations did not block a third client"
            recover(port)
            check_pipeline(held, 1)
        print("PASS", "TLS" if tls else "HTTP", "fixed deadlines, idle reuse, 129 responses and stalled send recovery")

    recover(port)
    with connect(port) as old:
        check_pipeline(old, 1)
        result = wait_reload(port, submit_reload(port, "/reload-all"))
        assert result["status"] == "succeeded", result
        with connect(port) as fresh:
            check_pipeline(fresh, 1)
            assert not admitted(port)
        recover(port)
        result = wait_reload(port, submit_reload(port, "/reload-all"))
        assert result["status"] == "failed" and "retired generation budget" in result["message"], result
        check_pipeline(old, 1)
    time.sleep(.3)
    result = wait_reload(port, submit_reload(port, "/reload-all"))
    assert result["status"] == "succeeded", result
    for key in ("stream_buffer_limit", "retired_limit"):
        config["engine"][key] += 1
        cfg.write_text(json.dumps(config), encoding="utf8")
        result = wait_reload(port, submit_reload(port, "/reload-all"))
        assert result["status"] == "failed" and key in result["message"], result
        config["engine"][key] -= 1
    print("PASS cross-generation buffer and retirement limits, rollback and recovery")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    args = parser.parse_args()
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
        config["engine"].update(workers=1, stream_limit=3, stream_buffer_limit=4 << 20, retired_limit=1)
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
