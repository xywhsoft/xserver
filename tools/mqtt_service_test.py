"""Exercise the native MQTT service with independent loopback MQTT peers."""

import argparse
from contextlib import closing
import json
import os
from pathlib import Path
import signal
import shutil
import socket
import subprocess
import tempfile
import time

from lifecycle_reload_test import free_port, submit_reload, wait_reload
from test_protocol_examples import read_packet
from xrudp_service_test import wait_text


ROOT = Path(__file__).resolve().parents[1]
USERNAME = b"fixture-user"
PASSWORD = b"fixture-password"
PASSWORD_ENV = "XS_MQTT_FIXTURE_PASSWORD"


def mqtt_string(data):
    return len(data).to_bytes(2, "big") + data


def send(peer, kind, body):
    assert len(body) < 128
    peer.sendall(bytes((kind, len(body))) + body)


def connect(peer, identity, *, clean=True, expiry=False, password=PASSWORD, present=0, reason=0):
    properties = b"\x05\x11\x00\x00\x00\x1e" if expiry else b"\x00"
    flags = 2 if clean else 0
    credentials = b""
    if password is not None:
        flags |= 0xc0
        credentials = mqtt_string(USERNAME) + mqtt_string(password)
    send(peer, 0x10, b"\x00\x04MQTT\x05" + bytes((flags, 0, 20)) + properties
         + mqtt_string(identity) + credentials)
    kind, data = read_packet(peer)
    assert kind == 0x20 and data[:2] == bytes((present, reason)), (kind, data)


def expect_closed(peer):
    try:
        assert peer.recv(1) == b""
    except ConnectionResetError:
        pass


def wait_listener_closed(port):
    deadline = time.monotonic() + 9
    while time.monotonic() < deadline:
        try:
            # Windows can take about two seconds to report loopback refusal.
            with socket.create_connection(("127.0.0.1", port), timeout=3):
                pass
        except ConnectionRefusedError:
            return
        except TimeoutError:
            pass
        time.sleep(0.02)
    raise AssertionError("disabled MQTT listener is still open")


def rejected(exe, path, expected, env):
    process = subprocess.run([str(exe), str(path)], cwd=path.parent, env=env,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             encoding="utf-8", errors="replace", timeout=12)
    assert process.returncode == 1 and expected in process.stdout, process.stdout


def run_test(exe, app, without_xmqtt):
    broker_port, admin_port = free_port(), free_port()
    while admin_port == broker_port:
        admin_port = free_port()
    config = app / "xs.json"
    broker = {"name": "broker", "class": "mqtt", "enabled": True, "port": broker_port,
              "connection_limit": 2,
              "mqtt": {"username": USERNAME.decode(), "password_env": PASSWORD_ENV, "allow_311": True}}
    admin = {"name": "admin", "class": "http", "enabled": True, "ip": "127.0.0.1",
             "port": admin_port, "devfile": "admin.c"}

    def configure(*services):
        config.write_text(json.dumps({"engine": {"workers": 2}, "services": services}), encoding="utf-8")

    configure(broker)
    env = dict(os.environ, **{PASSWORD_ENV: PASSWORD.decode()})
    if without_xmqtt:
        rejected(exe, config, "requires an xs build with the xmqtt extension", env)
        print("PASS native MQTT service requires xmqtt")
        return
    missing_secret = env.copy()
    missing_secret.pop(PASSWORD_ENV)
    rejected(exe, config, "password environment variable", missing_secret)
    configure({**broker, "ip": "0.0.0.0", "mqtt": {}})
    rejected(exe, config, "requires authentication outside loopback", env)
    configure({**broker, "tls": True})
    rejected(exe, config, "supports plain TCP only", env)
    with socket.socket() as occupied:
        if os.name == "nt":
            occupied.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        occupied.bind(("127.0.0.1", 0))
        occupied.listen()
        configure({**broker, "port": occupied.getsockname()[1]})
        rejected(exe, config, "listen failed", env)

    shutil.copy2(ROOT / "release/script/http_main.c", app / "admin.c")
    configure(admin, broker)
    trace = app / "xs.log"
    with trace.open("wb") as log:
        process = subprocess.Popen([str(exe), str(config)], cwd=app, env=env, stdout=log,
                                   stderr=subprocess.STDOUT,
                                   creationflags=subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0)
        try:
            wait_text(trace, "[xs] running", process)

            def dial():
                return closing(socket.create_connection(("127.0.0.1", broker_port), timeout=6))

            with dial() as legacy:
                send(legacy, 0x10, b"\x00\x04MQTT\x04\xc2\x00\x14" + mqtt_string(b"legacy")
                     + mqtt_string(USERNAME) + mqtt_string(PASSWORD))
                assert read_packet(legacy) == (0x20, b"\x00\x00")
                send(legacy, 0xe0, b"")
                expect_closed(legacy)
            with dial() as denied:
                connect(denied, b"denied", password=b"wrong", reason=0x87)
                expect_closed(denied)
            topic = mqtt_string(b"xs/test")

            def publish(pub, sub, payload):
                send(pub, 0x32, topic + b"\x00\x02\x00" + payload)
                kind, data = read_packet(pub)
                assert kind == 0x40 and data[:2] == b"\x00\x02" and (len(data) == 2 or data[2] == 0)
                assert read_packet(sub) == (0x30, topic + b"\x00" + payload)

            with dial() as pub:
                connect(pub, b"publisher")
                with dial() as sub:
                    connect(sub, b"subscriber", expiry=True)
                    send(sub, 0x82, b"\x00\x01\x00" + topic + b"\x00")
                    assert read_packet(sub) == (0x90, b"\x00\x01\x00\x00")
                    with dial() as excess:
                        expect_closed(excess)
                    publish(pub, sub, b"before")
                    send(sub, 0xe0, b"")
                    expect_closed(sub)

                result = wait_reload(admin_port, submit_reload(admin_port, "/reload-all"))
                assert result["status"] == "succeeded", result
                assert "server reload 'broker': candidate active on retained listener" in trace.read_text(
                    encoding="utf-8", errors="replace")
                with dial() as sub:
                    connect(sub, b"subscriber", clean=False, expiry=True, present=1)
                    publish(pub, sub, b"after")
                    configure(admin, {**broker, "connection_limit": 3})
                    result = wait_reload(admin_port, submit_reload(admin_port, "/reload-all"))
                    assert result["status"] == "failed", result
                    publish(pub, sub, b"rollback")

                configure(admin, {**broker, "enabled": False})
                result = wait_reload(admin_port, submit_reload(admin_port, "/reload-all"))
                assert result["status"] == "succeeded", result
                expect_closed(pub)
                wait_listener_closed(broker_port)
                configure(admin, {**broker, "mqtt": {}})
                result = wait_reload(admin_port, submit_reload(admin_port, "/reload-all"))
                assert result["status"] == "succeeded", result
                with dial() as live:
                    connect(live, b"subscriber", clean=False, expiry=True, password=None)
                    process.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGTERM)
                    expect_closed(live)
                    assert process.wait(timeout=15) == 0
            assert "[xs] engine stopped" in trace.read_text(encoding="utf-8", errors="replace")
        except BaseException:
            print(trace.read_text(encoding="utf-8", errors="replace"))
            raise
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
    print("PASS native MQTT authentication, quota, QoS 1, session resume, reload rollback and shutdown")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    parser.add_argument("--without-xmqtt", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="xs-mqtt-service-") as directory:
        run_test(args.exe.resolve(), Path(directory), args.without_xmqtt)


if __name__ == "__main__":
    main()
