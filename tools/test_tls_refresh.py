"""Local TLS refresh during handoff, rebind, rollback and service removal."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import tempfile
import time

from reload_matrix_test import ROOT, free_port, http_get, submit_reload, wait_port, wait_reload


HANDLERS = r"""
        if ( PathIs(pReq, "/refresh") ) {
            if ( xsTlsRefresh("target", NULL, 0) ) return ReplyLit(pReq, 200, "text/plain", "ok");
            return ReplyLit(pReq, 409, "text/plain", "unchanged");
        }
#if XS_MEMORY_DEBUG
        if ( PathIs(pReq, "/live") ) {
            xmemdebugsnapshot snapshot;
            char buf[64];
            xrtMemDebugSnapshot(&snapshot);
            int n = snprintf(buf, sizeof(buf), "%llu", (unsigned long long)snapshot.LiveCount);
            return Reply(pReq, 200, "text/plain", buf, n);
        }
#endif
"""


def check(exe: Path, site: Path) -> None:
    used = set()
    port = free_port(socket.SOCK_STREAM, used)
    source = (ROOT / "release/script/http_main.c").read_text(encoding="utf-8")
    mark = 'if ( PathIs(pReq, "/text") ) {'
    assert source.count(mark) == 1
    (site / "probe.c").write_text(source.replace(mark, HANDLERS + mark), encoding="utf-8")
    cert = site / "cert.pem"
    key = ROOT / "release/tls/xtps_key.pem"
    config = site / "xs.json"
    log = site / "run.log"
    main = dict(name="main", ip="127.0.0.1", port=port, devfile="probe.c")
    main["class"] = "http"

    def configure(*services):
        config.write_text(json.dumps({"engine": {"workers": 2}, "services": [main, *services]}),
                          encoding="utf-8")

    def reload(*services):
        configure(*services)
        result = wait_reload(port, submit_reload(port, "/reload-all"))
        assert result["status"] == "succeeded", result

    def refresh():
        return http_get(port, "/refresh")[0]

    def target():
        return dict(main, name="target", port=free_port(socket.SOCK_STREAM, used), tls=True,
                    port_tls=free_port(socket.SOCK_STREAM, used),
                    host_default={"tls_cert": str(cert), "tls_key": str(key)})

    configure()
    flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
    with log.open("wb") as output:
        proc = subprocess.Popen([str(exe), str(config)], cwd=site, creationflags=flags,
                                stdout=output, stderr=subprocess.STDOUT)
        try:
            wait_port(port)
            debug = "XRT memory debug: on" in log.read_text(encoding="utf-8", errors="replace")
            live = []
            for i in range(6):
                shutil.copyfile(ROOT / "release/tls/xtps_cert.pem", cert)
                service = target()
                reload(service)
                assert refresh() == 200
                cert.unlink()
                assert refresh() == 409
                assert http_get(service["port_tls"], "/text", tls=True) == (200, "xs3 http ok")
                reload()
                deadline = time.monotonic() + 10
                while log.read_text(encoding="utf-8", errors="replace").count(
                        "generation finalized: server 'target'") < i + 1:
                    assert time.monotonic() < deadline, "retired TLS service did not finalize"
                    time.sleep(0.02)
                if debug:
                    time.sleep(0.1)
                    live.append(min(int(http_get(port, "/live")[1]) for _ in range(3)))
            if debug:
                assert live[-1] <= live[1] + 2, live
                print("PASS TLS refresh live allocations after removal", live)

            shutil.copyfile(ROOT / "release/tls/xtps_cert.pem", cert)
            reload(service)
            with ThreadPoolExecutor(max_workers=3) as pool:
                def repeat():
                    for _ in range(20):
                        assert refresh() in (200, 409)

                jobs = [pool.submit(repeat) for _ in range(3)]
                reload(service)
                service = target()
                reload(service)
                for job in jobs:
                    job.result()
            assert refresh() == 200
            assert http_get(service["port_tls"], "/text", tls=True) == (200, "xs3 http ok")
            reload()
            assert refresh() == 409
            print("PASS TLS refresh, missing certificate, handoff, rebind and removal")
        except Exception:
            print(log.read_text(encoding="utf-8", errors="replace")[-3000:])
            raise
        finally:
            if proc.poll() is None:
                proc.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGTERM)
                try:
                    proc.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
                    raise
            assert proc.returncode == 0, proc.returncode


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    with tempfile.TemporaryDirectory(prefix="xs-tls-refresh-") as root:
        check(parser.parse_args().exe.resolve(), Path(root))
