"""xs3 四协议本地回环压力基线。

用法：python tools/pressure_test.py [duration_sec] [--exe path]
每项输出请求总数、RPS 和错误数；临时配置使用动态端口，进程始终等待回收。
"""

from __future__ import annotations

import argparse
import base64
import http.client
import json
import os
from pathlib import Path
import signal
import shutil
import socket
import subprocess
import tempfile
import threading
import time

from smoke_config import randomize_config


ROOT = Path(__file__).resolve().parent.parent
RELEASE = ROOT / "release"
DEFAULT_EXE = RELEASE / ("xs.exe" if os.name == "nt" else "xs")
DURATION = 5.0
THREADS = 4
PORTS: dict[str, int] = {}

# 防回归阈值（本地回环；宽松基线，只拦截数量级回退）
THRESHOLDS = {
    "http": 3000,
    "tcp": 5000,
    "udp": 5000,
    "ws": 2000,
}


def wait_ready(port: int, timeout: float = 10.0) -> bool:
    # Listeners bind before all scripts have initialized.
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=1)
        try:
            conn.request("GET", "/ready")
            response = conn.getresponse()
            if response.status == 200 and response.read() == b"ready":
                return True
        except (OSError, http.client.HTTPException):
            pass
        finally:
            conn.close()
        time.sleep(0.05)
    return False


def stop_process(proc: subprocess.Popen[object]) -> bool:
    if proc.poll() is not None:
        return False
    try:
        proc.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGTERM)
        return proc.wait(timeout=12) == 0
    except (OSError, ValueError, subprocess.TimeoutExpired):
        proc.kill()
        proc.wait(timeout=5)
        return False


def bench(name, worker, mixed=False):
    counts = [0] * THREADS
    errors = [0] * THREADS
    stop = time.monotonic() + DURATION
    threads = []

    def run(idx):
        try:
            counts[idx], errors[idx] = worker(stop, idx)
        except Exception:  # noqa: BLE001
            errors[idx] += 1

    for i in range(THREADS):
        thread = threading.Thread(target=run, args=(i,))
        thread.start()
        threads.append(thread)
    for thread in threads:
        thread.join()
    total, errs = sum(counts), sum(errors)
    rps = total / DURATION
    ok = errs == 0 and total > 0 and (mixed or rps >= THRESHOLDS[name])
    print(f"{'OK ' if ok else 'FAIL'} {name:5s} total={total:<8} "
          f"rps={rps:<9.0f} errors={errs}")
    return ok


def http_worker(stop, _idx):
    n = err = 0
    connection = http.client.HTTPConnection("127.0.0.1", PORTS["main"], timeout=5)
    while time.monotonic() < stop:
        try:
            connection.request("GET", "/text")
            response = connection.getresponse()
            if response.read() != b"xs3 http ok" or response.status != 200:
                err += 1
            else:
                n += 1
        except Exception:  # noqa: BLE001
            err += 1
            connection.close()
            connection = http.client.HTTPConnection(
                "127.0.0.1", PORTS["main"], timeout=5)
    connection.close()
    return n, err


def tcp_worker(stop, _idx):
    n = err = 0
    with socket.create_connection(("127.0.0.1", PORTS["tcp-echo"]), timeout=5) as stream, \
            stream.makefile("rb") as reader:
        banner = reader.readline(512)
        if not banner.startswith(b"[xs3-tcp] host=") or not banner.endswith(b" ok\n"):
            raise ConnectionError("invalid TCP greeting")
        payload = b"pressure"
        while time.monotonic() < stop:
            try:
                stream.sendall(payload)
                if reader.read(len(payload)) != payload:
                    err += 1
                    break
                n += 1
            except Exception:  # noqa: BLE001
                err += 1
                break
    return n, err


def udp_worker(stop, _idx):
    n = err = 0
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as datagram:
        datagram.settimeout(2)
        payload = b"pressure"
        while time.monotonic() < stop:
            try:
                datagram.sendto(payload, ("127.0.0.1", PORTS["telemetry"]))
                data, _ = datagram.recvfrom(2048)
                if data != payload:
                    err += 1
                else:
                    n += 1
            except Exception:  # noqa: BLE001
                err += 1
                break
    return n, err


def ws_worker(stop, _idx):
    n = err = 0
    with socket.create_connection(("127.0.0.1", PORTS["ws-echo"]), timeout=5) as stream, \
            stream.makefile("rb") as reader:
        key = base64.b64encode(os.urandom(16)).decode()
        stream.sendall((
            "GET / HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n"
        ).encode())
        # Keep the socket timeout and any frame bytes buffered with the 101.
        status = reader.readline(4096)
        if not status.startswith(b"HTTP/1.1 101 ") or not status.endswith(b"\r\n"):
            raise ConnectionError("WebSocket upgrade failed")
        remaining = 4096 - len(status)
        while True:
            line = reader.readline(remaining)
            if line == b"\r\n":
                break
            if not line.endswith(b"\r\n"):
                raise ConnectionError("truncated or oversized WebSocket upgrade")
            remaining -= len(line)

        # The sample sends one short unmasked text frame per message.
        welcome = b"\x81\x12[xs3-ws] connected"
        if reader.read(len(welcome)) != welcome:
            raise ConnectionError("invalid WebSocket greeting")
        payload = b"pressure"
        expected = bytes((0x81, len(payload))) + payload
        mask = os.urandom(4)
        frame = bytearray([0x81, 0x80 | len(payload)]) + mask + bytes(
            value ^ mask[index % 4] for index, value in enumerate(payload))
        while time.monotonic() < stop:
            try:
                stream.sendall(frame)
                if reader.read(len(expected)) != expected:
                    err += 1
                    break
                n += 1
            except Exception:  # noqa: BLE001
                err += 1
                break
    return n, err


def main() -> int:
    global DURATION, THREADS, PORTS

    parser = argparse.ArgumentParser()
    parser.add_argument("duration", nargs="?", type=float, default=5.0)
    parser.add_argument("--mixed", action="store_true",
                        help="run all four protocols concurrently with --threads per protocol")
    parser.add_argument("--threads", type=int, default=4)
    parser.add_argument("--exe", type=Path, default=DEFAULT_EXE)
    args = parser.parse_args()
    if args.duration <= 0 or args.threads <= 0:
        parser.error("duration and threads must be positive")
    executable = args.exe.resolve()
    if not executable.is_file():
        parser.error(f"missing executable: {executable}")
    DURATION = args.duration
    THREADS = args.threads

    config = json.loads((RELEASE / "xs.json").read_text(encoding="utf-8"))
    PORTS = randomize_config(config)
    ok = True
    with tempfile.TemporaryDirectory(prefix="xs-pressure-") as temp_name:
        temp_dir = Path(temp_name)
        for directory in ("script", "wwwroot", "hosts", "tls", "devsdk"):
            shutil.copytree(RELEASE / directory, temp_dir / directory)
        config_path = temp_dir / "xs.json"
        config_path.write_text(json.dumps(config, ensure_ascii=False, indent=2), encoding="utf-8")
        popen_options: dict[str, object] = {}
        if os.name == "nt":
            popen_options["creationflags"] = subprocess.CREATE_NEW_PROCESS_GROUP
        else:
            popen_options["start_new_session"] = True
        with (temp_dir / "xs_pressure.log").open("w", encoding="utf-8") as log_file:
            proc = subprocess.Popen(
                [str(executable), str(config_path)], cwd=str(RELEASE),
                stdout=log_file, stderr=subprocess.STDOUT, **popen_options)
            try:
                if not wait_ready(PORTS["main"]):
                    print("FAIL startup")
                    return 1
                time.sleep(0.5)
                print(f"pressure: {THREADS} threads x {DURATION:.1f}s per protocol")
                workers = {"http": http_worker, "tcp": tcp_worker, "udp": udp_worker, "ws": ws_worker}
                if args.mixed:
                    from concurrent.futures import ThreadPoolExecutor
                    with ThreadPoolExecutor(max_workers=len(workers)) as pool:
                        jobs = [pool.submit(bench, name, worker, True) for name, worker in workers.items()]
                        ok = all(job.result() for job in jobs)
                else:
                    for name, worker in workers.items():
                        ok = bench(name, worker) and ok
            finally:
                stopped = stop_process(proc)
        output = (temp_dir / "xs_pressure.log").read_text(encoding="utf-8", errors="replace")
        if not stopped or "engine stopped" not in output or "[xs] bye" not in output:
            print("FAIL graceful shutdown", output[-1200:])
            ok = False
    print("PRESSURE PASS" if ok else "PRESSURE FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
