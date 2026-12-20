"""Bounded admission probes for loopback tests using the sample HTTP script."""
from contextlib import contextmanager
import http.client
import json
import socket
import ssl
import time

from lifecycle_reload_test import wait_reload


REQUEST = b"GET /text HTTP/1.1\r\nHost: localhost\r\n\r\n"
BODY = b"xs3 http ok"


def assert_refused(port):
    # The listener must still be reachable. Any response bytes mean admission.
    with socket.create_connection(("127.0.0.1", port), timeout=3) as sock:
        try:
            sock.sendall(REQUEST)
            assert not sock.recv(1), "over-limit client received a response"
        except ConnectionError:
            pass


@contextmanager
def admitted_http(port, timeout=3, *, tls=False):
    # Client close does not release the server's slot until the owning worker
    # handles its terminal event. Retry only the read-only admission probe.
    if tls:
        client = http.client.HTTPSConnection("127.0.0.1", port, timeout=3,
                                             context=ssl._create_unverified_context())
    else:
        client = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
    deadline = time.monotonic() + timeout
    try:
        while True:
            try:
                client.request("GET", "/text")
                reply = client.getresponse()
                assert reply.status == 200 and reply.read() == BODY
                assert client.sock is not None, "admission probe lost its keep-alive connection"
                break
            except (ConnectionError, ssl.SSLEOFError):
                client.close()
                assert time.monotonic() < deadline, "admission did not recover"
                time.sleep(.04)
        yield client
    finally:
        client.close()


def reload_all(port):
    # Keep the admitted slot for the single non-idempotent submission.
    with admitted_http(port) as client:
        client.request("GET", "/reload-all")
        reply = client.getresponse()
        body = reply.read()
        assert reply.status == 202, (reply.status, body)
        ticket = int(json.loads(body)["reload_id"])
        assert ticket > 0, body
    return wait_reload(port, ticket)
