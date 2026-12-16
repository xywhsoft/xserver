"""Replay reloads with idle sockets retained on older generations. Local loopback only."""
import argparse
import http.client
import json
import os
from pathlib import Path
import random
import shutil
import subprocess
import tempfile
import time

from lifecycle_reload_test import ROOT, free_port, submit_reload, wait_reload, write_config
from pressure_test import stop_process, wait_ready


def usage(pid):
    proc = Path("/proc") / str(pid)
    if proc.is_dir():
        fields = (proc / "statm").read_text().split()
        return {"rss": int(fields[1]) * os.sysconf("SC_PAGE_SIZE"), "handles": len(list((proc / "fd").iterdir()))}
    if os.name == "nt":
        stats = subprocess.check_output(["powershell.exe", "-NoProfile", "-Command",
            f"Get-Process -Id {pid} | Select-Object WorkingSet64,HandleCount | ConvertTo-Json -Compress"])
        info = json.loads(stats)
        return {"rss": info["WorkingSet64"], "handles": info["HandleCount"]}
    return {}


def verify(client, marker):
    old = client.sock
    client.request("GET", "/configstat")
    response = client.getresponse()
    assert response.status == 200 and response.read() == str(marker).encode()
    assert client.sock is not None and (old is None or client.sock is old), "unexpected reconnect"


def exercise(exe, site, count, cycles, seconds):
    port = free_port()
    cfg = site / "xs.json"
    rng = random.Random(3906503)

    def update(marker):
        write_config(cfg, port, marker=marker)
        config = json.loads(cfg.read_text())
        config["engine"].update(workers=4, stream_limit=count + 12)
        config["services"][0].update(connection_limit=count + 12, idle_timeout=0, header_timeout=1000)
        cfg.write_text(json.dumps(config))

    update(1)
    clients = []
    with (site / "run.log").open("wb") as log:
        proc = subprocess.Popen([str(exe), str(cfg)], cwd=site, stdout=log, stderr=subprocess.STDOUT,
                                creationflags=subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0)
        try:
            assert wait_ready(port)
            print(json.dumps({"pid": proc.pid, "stage": "ready", **usage(proc.pid)}), flush=True)
            for _ in range(count):
                client = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
                verify(client, 1)
                clients.append((client, 1))
            marker = 1
            start = time.monotonic()
            while marker <= cycles or time.monotonic() - start < seconds:
                marker += 1
                update(marker)
                before = time.monotonic()
                result = wait_reload(port, submit_reload(port, "/reload-all"))
                assert result["status"] == "succeeded", result
                elapsed = round((time.monotonic() - before) * 1000, 1)
                client = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
                verify(client, marker)
                clients.append((client, marker))
                if len(clients) > count + 8:
                    clients.pop(count)[0].close()
                for old, version in rng.sample(clients, min(len(clients), 32)):
                    verify(old, version)
                if marker == 2 or marker % 10 == 0:
                    print(json.dumps({"generation": marker, "held": len(clients),
                          "reload_ms": elapsed, **usage(proc.pid)}), flush=True)
                if seconds:
                    time.sleep(1)
            rng.shuffle(clients)
            for old, version in clients:
                verify(old, version)
            for old, _ in clients:
                old.close()
            time.sleep(1)
            assert wait_ready(port)
            print(json.dumps({"stage": "drained", "generations": marker, **usage(proc.pid)}), flush=True)
        finally:
            for old, _ in clients:
                old.close()
            stopped = stop_process(proc)
    output = (site / "run.log").read_bytes()
    assert stopped and b"[xs] bye" in output, output[-1024:]
    finals = [line for line in output.splitlines() if b"generation finalized:" in line]
    assert len(finals) == marker and len({line.split(b"cookie=")[-1] for line in finals}) == marker
    assert all(b"(connections=0)" in line for line in finals)
    print("PASS", marker, "generations finalized exactly once, zero connections")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", required=True, type=Path)
    parser.add_argument("--connections", type=int, default=500)
    parser.add_argument("--cycles", type=int, default=24)
    parser.add_argument("--seconds", type=int, default=0, help="minimum reload duration, one second between cycles")
    args = parser.parse_args()
    if min(args.connections, args.cycles) < 1 or args.seconds < 0:
        parser.error("invalid workload")
    with tempfile.TemporaryDirectory(prefix="xs-soak-") as tmp:
        site = Path(tmp)
        for folder in ("script", "wwwroot"):
            shutil.copytree(ROOT / "release" / folder, site / folder)
        exercise(args.exe.resolve(), site, args.connections, args.cycles, args.seconds)


if __name__ == "__main__":
    main()
