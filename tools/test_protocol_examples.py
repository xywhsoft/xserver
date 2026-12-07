"""Exercise the HTTP JSON-RPC example and MQTT client on a real XS binary."""
import argparse
from contextlib import closing
import http.client
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import tempfile

from lifecycle_reload_test import free_port, wait_port


ROOT = Path(__file__).resolve().parents[1]
RPC_BODY = b'{"jsonrpc":"2.0","method":"echo","params":[42],"id":1}'


def check_rpc(exe, directory):
    source = ROOT / "dev/xrpc_http"
    shutil.copy2(source / "main.c", directory / "main.c")
    config = json.loads((source / "xs.json").read_text(encoding="utf-8"))
    port = free_port()
    config["services"][0].update(port=port, idle_timeout=1000)
    path = directory / "rpc.json"
    path.write_text(json.dumps(config), encoding="utf-8")
    env = dict(os.environ, XS_RPC_TOKEN="loopback-test-token")
    auth = {"Authorization": "Bearer " + env["XS_RPC_TOKEN"]}
    with (directory / "rpc.log").open("w", encoding="utf-8") as log:
        process = subprocess.Popen([str(exe), str(path)], cwd=directory, env=env,
                                   stdout=log, stderr=subprocess.STDOUT,
                                   creationflags=subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0)
        try:
            wait_port(port)
            connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
            try:
                def request(body, headers=auth, method="POST", chunked=False):
                    connection.request(method, "/rpc", body=body, headers=headers, encode_chunked=chunked)
                    response = connection.getresponse()
                    data = response.read()
                    return response.status, json.loads(data) if response.getheader("Content-Type") == "application/json" else data

                assert request(RPC_BODY, {}) == (401, b"")
                assert request(RPC_BODY, {"Authorization": "Bearer invalid"}) == (401, b"")
                assert request(None, method="GET") == (405, b"")
                assert request(RPC_BODY) == (200, {"jsonrpc": "2.0", "id": 1, "result": [42]})
                transport = connection.sock
                escaped = RPC_BODY.replace(b'"echo"', br'"\u0065cho"')
                assert request([escaped[:20], escaped[20:]], chunked=True)[1]["result"] == [42]
                assert connection.sock is transport
                notify = b'{"jsonrpc":"2.0","method":"echo"}'
                assert request(notify) == (204, b"")
                assert request(b"[" + notify + b"]") == (204, b"")
                status, batch = request(b"[" + notify + b"," + RPC_BODY + b",1]")
                assert status == 200 and len(batch) == 2, batch
                assert batch[0]["result"] == [42] and batch[1]["error"]["code"] == -32600, batch
                status, parse = request(b"{")
                assert status == 200 and parse["id"] is None and parse["error"]["code"] == -32700, parse
                status, missing = request(RPC_BODY.replace(b"echo", b"missing"))
                assert status == 200 and missing["error"]["code"] == -32601, missing
                assert request(b"[" + b",".join([notify] * 17) + b"]")[0] == 400
                assert request(None, {**auth, "Content-Length": "8193"})[0] == 413
            finally:
                connection.close()

            partial = b"POST /rpc HTTP/1.1\r\nHost: localhost\r\nContent-Length: 60\r\n\r\n{"
            with socket.create_connection(("127.0.0.1", port), timeout=5) as peer:
                peer.sendall(partial)
                assert peer.recv(1) == b"", "incomplete request kept past the idle limit"
            with socket.create_connection(("127.0.0.1", port), timeout=5) as peer:
                peer.sendall(partial)  # Early disconnect during the body.
            with closing(http.client.HTTPConnection("127.0.0.1", port, timeout=5)) as connection:
                assert request(RPC_BODY)[0] == 200
        finally:
            if process.poll() is None:
                process.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGTERM)
            try:
                process.wait(timeout=15)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait(timeout=5)
                raise
            if process.returncode != 0:
                raise AssertionError((directory / "rpc.log").read_text(encoding="utf-8", errors="replace"))
    print("PASS HTTP JSON-RPC authorization, keep-alive, chunked input, batches, limits and disconnects")


def read_exact(peer, size):
    data = bytearray()
    while len(data) < size:
        block = peer.recv(size - len(data))
        if not block:
            raise EOFError("MQTT peer closed before completing a packet")
        data += block
    return bytes(data)


def read_packet(peer):
    kind = read_exact(peer, 1)[0]
    size = 0
    for shift in range(0, 28, 7):
        byte = read_exact(peer, 1)[0]
        size |= (byte & 127) << shift
        if byte < 128:
            assert size <= 2048, size
            return kind, read_exact(peer, size)
    raise AssertionError("invalid MQTT remaining length")


def broker_connection(peer, first, payload):
    peer.settimeout(8)
    kind, connect = read_packet(peer)
    assert kind == 0x10 and connect[:7] == b"\x00\x04MQTT\x05", connect
    assert bool(connect[7] & 2) == first and connect.endswith(b"xs-reconnect-probe"), connect
    peer.sendall(b"\x20\x03\x00\x00\x00")
    kind, publish = read_packet(peer)
    topic = b"\x00\x0cxs/reconnect"
    assert kind == 0x32 and publish.startswith(topic), (kind, publish)
    packet_id = publish[len(topic):len(topic) + 2]
    assert len(packet_id) == 2 and packet_id != b"\0\0", publish
    assert publish[len(topic) + 2:] == b"\x00" + payload, publish
    peer.sendall(b"\x40\x02" + packet_id)
    if first:
        peer.shutdown(socket.SHUT_WR)


def check_mqtt(exe, directory):
    shutil.copy2(ROOT / "tools/mqtt_reconnect_probe.c", directory / "mqtt.c")
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(2)
        listener.settimeout(12)
        path = directory / "mqtt.json"
        path.write_text(json.dumps({"engine": {"workers": 1}, "services": [{
            "name": "mqtt-client", "class": "custom", "enabled": True, "devfile": "mqtt.c",
            "peer_port": listener.getsockname()[1],
        }]}), encoding="utf-8")
        process = subprocess.Popen([str(exe), str(path)], cwd=directory, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, text=True, encoding="utf-8", errors="replace")
        try:
            for first, payload in ((True, b"first"), (False, b"second")):
                peer, address = listener.accept()
                with peer:
                    assert address[0] == "127.0.0.1"
                    broker_connection(peer, first, payload)
                    if not first:
                        # Keep the replacement online while the script retires the controller.
                        log, _ = process.communicate(timeout=12)
            assert process.returncode == 0 and "PASS MQTT 5 QoS 1 publish" in log, log
        except BaseException:
            if process.poll() is None:
                process.kill()
            log, _ = process.communicate(timeout=5)
            print(log)
            raise
    print("PASS MQTT client with an independent loopback peer and two QoS 1 acknowledgments")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    parser.add_argument("protocols", nargs="+", choices=("xrpc", "xmqtt"))
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="xs-protocol-examples-") as directory:
        directory = Path(directory)
        exe = directory / args.exe.name
        shutil.copy2(args.exe, exe)
        for protocol in args.protocols:
            (check_rpc if protocol == "xrpc" else check_mqtt)(exe, directory)


if __name__ == "__main__":
    main()
