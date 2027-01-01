"""Loopback tests for connection admission, WS memory rejection and recovery."""
import argparse
import contextlib
import json
import os
from pathlib import Path
import select
import shutil
import signal
import socket
import ssl
import struct
import subprocess
import tempfile
import time

from http_admission import admitted_http, assert_refused, reload_all
from lifecycle_reload_test import ROOT, free_port
from test_guard import Site


WS_SOURCE = r'''
#include <xsbase.h>
void WsBinary(XS_HostInfo* host,xwsstream* ws,xbytesview data) {
    (void)host;(void)xrtWsStreamSend(ws,XWS_OPCODE_BINARY,data);
}
'''


def exact(sock, size):
    data = b''
    while len(data) < size:
        part = sock.recv(size-len(data))
        if not part: raise EOFError('connection closed')
        data += part
    return data


def encoded_frame(opcode, payload, final=True):
    mask = b'test'
    head = bytes([(0x80 if final else 0) | opcode])
    head += bytes([0x80 | len(payload)]) if len(payload) < 126 else b'\xfe'+struct.pack('!H', len(payload))
    return head+mask+bytes(byte ^ mask[i % 4] for i, byte in enumerate(payload))


def send_frame(sock, opcode, payload=b'', final=True):
    sock.sendall(encoded_frame(opcode, payload, final))


def receive_frame(sock):
    first, second = exact(sock, 2)
    assert not second & 0x80
    size = second & 0x7f
    if size == 126: size = struct.unpack('!H', exact(sock, 2))[0]
    if size == 127: size = struct.unpack('!Q', exact(sock, 8))[0]
    assert size < 65536
    return first & 15, exact(sock, size)


def connect_ws(port):
    # The previous HTTP poll can still hold the last slot during shutdown.
    deadline = time.monotonic() + 3
    while True:
        sock = socket.create_connection(('127.0.0.1', port), timeout=3)
        try:
            return upgrade_ws(sock)
        except (ConnectionError, EOFError):
            sock.close()
            if time.monotonic() >= deadline:
                raise
            time.sleep(.04)
        except BaseException:
            sock.close()
            raise


UPGRADE = (b'GET / HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n'
           b'Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\n'
           b'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n')


def upgrade_ws(sock, padding=b'', frame=b''):
    sock.sendall(UPGRADE + padding + b'\r\n' + frame)
    expect_upgrade(sock)
    return sock


def expect_upgrade(sock):
    head = b''
    while not head.endswith(b'\r\n\r\n'):
        head += exact(sock, 1)
        assert len(head) < 8192
    assert head.startswith(b'HTTP/1.1 101 '), head
    return head


def stream_generation(exe, packed):
    # A single reload replaces all three scripts. Each old connection must keep
    # its own script alive until its terminal callback, even after a new accept.
    source = r'''
#include <xsbase.h>
#include <stdio.h>
#define TAG "old"
void EventData(XS_HostInfo* h, XS_StreamConn* c, xnetbuf* b) {
    xrtNetBufConsume(b, 1);
    xrtNetStreamSend(c->tcp, TAG, 3);
}
void WsBinary(XS_HostInfo* h, xwsstream* ws, xbytesview data) {
    xrtWsStreamText(ws, XRT_STR_LITERAL(TAG));
}
XS_RequestResult RequestProc(XS_HttpReq* r) {
    static const char reply[] = "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\n" TAG;
    xrtNetStreamSend(r->tcp, reply, sizeof(reply)-1);
    return XS_TAKEOVER;
}
void ServiceUnit(XS_HostInfo* h) { printf("unit-" TAG "-%s\n", h->Server->Name); }
'''
    with tempfile.TemporaryDirectory(prefix='xs-stream-generation-') as raw:
        site = Site(exe, Path(raw))
        (site.site/'app.c').write_bytes((ROOT/'release/script/http_main.c').read_bytes())
        (site.site/'stream.c').write_text(source, encoding='utf8')
        del site.data['guard']
        ports = {}
        for name, kind in [('tcp', 'tcp'), ('ws', 'ws'), ('taken', 'http')]:
            port = free_port()
            while port == site.port or port in ports.values():
                port = free_port()
            ports[name] = port
            site.data['services'].append({'class': kind, 'name': name, 'ip': '127.0.0.1',
                                          'port': port, 'devfile': 'stream.c'})

        def connections(stack, tag):
            tcp, ws, taken = [stack.enter_context(socket.create_connection(('127.0.0.1', port), timeout=5))
                              for port in ports.values()]
            upgrade_ws(ws)
            taken.sendall(b'GET / HTTP/1.1\r\nHost: localhost\r\n\r\n')
            reply = b'HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\n' + tag
            assert exact(taken, len(reply)) == reply
            tcp.sendall(b'?')
            assert exact(tcp, 3) == tag
            send_frame(ws, 2, b'?')
            assert receive_frame(ws) == (1, tag)
            return tcp, ws

        with site.running(packed=packed, ready=False):
            site.wait('[xs] running')
            with contextlib.ExitStack() as stack:
                tcp, ws = connections(stack, b'old')
                send_frame(ws, 2, b'fragment', final=False)
                send_frame(ws, 9, b'barrier')
                assert receive_frame(ws) == (10, b'barrier')
                override = (site.site.parent if packed else site.site)/'stream.c'
                override.write_text(source.replace('"old"', '"new"'), encoding='utf8')
                result = reload_all(site.port)
                assert result['status'] == 'succeeded', result
                connections(stack, b'new')
                tcp.sendall(b'?')
                assert exact(tcp, 3) == b'old'
                send_frame(ws, 0, b'end')
                assert receive_frame(ws) == (1, b'old')
                assert 'unit-old-' not in site.log()
            for name in ports:
                site.wait('unit-old-' + name)
        assert site.proc.returncode == 0, site.log()
        for tag in ('old', 'new'):
            for name in ports:
                assert site.log().count(f'unit-{tag}-{name}') == 1, site.log()


def handshake_limit(exe, packed):
    # Reach the parser's 64 KiB limit before the default receive buffer fills.
    # Keep individual lines below 8 KiB and the field count below 16.
    limit = 65536
    padding = (b'X-Pad: ' + b'a' * 7900 + b'\r\n') * 8 + b'X-End: '
    padding += b'b' * (limit - len(UPGRADE) - len(padding) - 4)
    with tempfile.TemporaryDirectory(prefix='xs-ws-head-') as raw:
        site = Site(exe, Path(raw))
        (site.site/'app.c').write_text(WS_SOURCE, encoding='utf-8')
        shutil.copytree(ROOT/'release/tls', site.site/'tls')
        secure = free_port()
        while secure == site.port:
            secure = free_port()
        site.service['class'] = 'ws'
        protocols = [b'x' * size for size in (357, 358, 4096)]
        site.service['ws_protocol'] = b', '.join(protocols).decode('ascii')
        site.service.update(tls=True, ip_tls='127.0.0.1', port_tls=secure, idle_timeout=0)
        site.service['host_default'].update(tls_cert='tls/xtps_cert.pem', tls_key='tls/xtps_key.pem')
        site.data = {'engine': {'workers': 2}, 'services': [site.service]}
        with site.running(packed=packed, ready=False):
            site.wait('[xs] running')
            assert '(subprotocols configured)' in site.log(), site.log()
            def connect(endpoint):
                sock = socket.create_connection(('127.0.0.1', endpoint), timeout=3)
                if endpoint == secure:
                    return ssl._create_unverified_context().wrap_socket(sock, server_hostname='localhost')
                return sock

            for endpoint in (site.port, secure):
                # Configuring supported protocols does not require a match.
                for offer in (b'', b'Sec-WebSocket-Protocol: other\r\n'):
                    with connect(endpoint) as sock:
                        sock.sendall(UPGRADE + offer + b'\r\n')
                        assert b'Sec-WebSocket-Protocol:' not in expect_upgrade(sock)
                # A 357-byte token fills the entire 512-byte response buffer.
                for protocol in protocols:
                    with connect(endpoint) as sock:
                        field = b'Sec-WebSocket-Protocol: ' + protocol
                        sock.sendall(UPGRADE + field + b'\r\n\r\n' + encoded_frame(2, b'negotiated'))
                        assert field in expect_upgrade(sock).split(b'\r\n')
                        assert receive_frame(sock) == (2, b'negotiated')
                with connect(endpoint) as sock:
                    # Split the final CRLFCRLF across reads, then hand the first
                    # frame to the stream with the last byte of the header.
                    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                    for part in (UPGRADE, padding[:16000], padding[16000:32000], b'\r', b'\n', b'\r'):
                        sock.sendall(part)
                        time.sleep(.01)
                    sock.sendall(b'\n' + encoded_frame(2, b'first'))
                    expect_upgrade(sock)
                    assert receive_frame(sock) == (2, b'first')
                    send_frame(sock, 2)
                    assert receive_frame(sock) == (2, b'')
                with connect(endpoint) as sock:
                    upgrade_ws(sock, padding + b'\r\n', encoded_frame(2, b'ok'))
                    assert receive_frame(sock) == (2, b'ok')
                with connect(endpoint) as sock, sock.makefile('rb') as reader:
                    sock.sendall(UPGRADE + padding + b'bbbb')
                    line = reader.readline()
                    assert line.startswith(b'HTTP/1.1 431 '), line
        assert site.proc.returncode == 0, site.log()


@contextlib.contextmanager
def ws_site(exe, packed, *, process, service, message, source=WS_SOURCE, workers=2):
    with tempfile.TemporaryDirectory(prefix='xs-ws-budgets-') as raw:
        site = Site(exe, Path(raw))
        (site.site/'app.c').write_text(source, encoding='utf-8')
        site.data = {'engine': {'workers': workers, 'ws_memory_limit': process}, 'services': [
            {'class': 'ws', 'name': 'ws', 'ip': '127.0.0.1', 'port': site.port,
             'ws_message_limit': message, 'ws_memory_limit': service, 'devfile': 'app.c'}]}
        with site.running(packed=packed, ready=False):
            site.wait('[xs] running')
            yield site.port
        assert site.proc.returncode == 0, site.log()


def rejected_fragment(exe, packed):
    with ws_site(exe, packed, process=4096, service=8192, message=8192) as port:
        with connect_ws(port) as first, connect_ws(port) as second:
            send_frame(first, 2, b'a'*4096, final=False)
            send_frame(first, 9, b'barrier')
            assert receive_frame(first) == (10, b'barrier')
            send_frame(first, 0, b'b')
            opcode, data = receive_frame(first)
            assert opcode == 8 and int.from_bytes(data[:2], 'big') == 1013
            # Keep the first close handshake outstanding. The rejected
            # fragment is no longer deliverable and must release its bytes.
            send_frame(second, 2, b'c'*4096)
            assert receive_frame(second) == (2, b'c'*4096)


def abort_in_callback(exe, packed):
    # A script may still read its borrowed payload after aborting its stream.
    source = r'''
#include <xsbase.h>
static bool intact;
void WsBinary(XS_HostInfo* host, xwsstream* ws, xbytesview data) {
    (void)host;
    if (data.Size && data.Data[0] == '!') {
        intact = false;
        (void)xrtWsStreamAbort(ws);
        for (size_t i = 0; i < data.Size; ++i) if (data.Data[i] != '!') return;
        intact = true;
    } else if (intact) (void)xrtWsStreamSend(ws, XWS_OPCODE_BINARY, data);
}
'''
    with ws_site(exe, packed, process=4096, service=4096, message=4096, workers=1, source=source) as port:
        with connect_ws(port) as probe:
            for size in (128, 4096):
                with connect_ws(port) as peer:
                    peer.sendall(encoded_frame(2, b'!' * 64, False) + encoded_frame(0, b'!' * (size-64)))
                    try:
                        assert peer.recv(1) == b''
                    except ConnectionResetError:
                        pass
                send_frame(probe, 2, b'x' * 4096)
                assert receive_frame(probe) == (2, b'x' * 4096)


def bounded_growth(exe, packed):
    # A power-of-two allocation would exceed the remaining process budget.
    for limit in (513, 6000):
        with ws_site(exe, packed, process=limit, service=8192, message=8192) as port:
            with connect_ws(port) as sock:
                data = b'a'*limit
                send_frame(sock, 2, data[:-1], final=False)
                send_frame(sock, 0, data[-1:])
                assert receive_frame(sock) == (2, data)
                send_frame(sock, 2, data+b'b')
                opcode, payload = receive_frame(sock)
                assert opcode == 8 and int.from_bytes(payload[:2], 'big') == 1013

    # Leave exactly 1904 bytes free in the service budget.
    with ws_site(exe, packed, process=0, service=6000, message=6000) as port:
        with connect_ws(port) as first, connect_ws(port) as second:
            send_frame(first, 2, b'a'*4096, final=False)
            send_frame(first, 9, b'barrier')
            assert receive_frame(first) == (10, b'barrier')
            send_frame(second, 2, b'b'*1904)
            assert receive_frame(second) == (2, b'b'*1904)
            send_frame(first, 0)
            assert receive_frame(first) == (2, b'a'*4096)


def completed_messages(exe, packed):
    for process, service, message, count in [
        (0, 65536, 16384, 32), (0, 1024, 1024, 4), (1024, 8192, 1024, 4),
        (0, 1536, 1024, 4),  # Only 256 bytes per idle slot.
        (0, 4096, 256, 4),   # All messages fit in the inline area.
    ]:
        with ws_site(exe, packed, process=process, service=service, message=message) as port:
            with contextlib.ExitStack() as stack:
                clients = [stack.enter_context(connect_ws(port)) for _ in range(count)]
                for i, sock in enumerate(clients + clients[::-1]):
                    # Cross the inline threshold on both 32- and 64-bit hosts.
                    payload = bytes([i])*min(message, 1024)
                    send_frame(sock, 2, payload)
                    assert receive_frame(sock) == (2, payload), (process, service, i)
                    # A pong orders the next client after the echo callback has returned.
                    send_frame(sock, 9, b'barrier')
                    assert receive_frame(sock) == (10, b'barrier')
                if count == 32:
                    # Several simultaneous partial messages share each worker.
                    # Returning one buffer must not overwrite a different prefix.
                    for i, sock in enumerate(clients[:8]):
                        send_frame(sock, 2, bytes([i])*768, final=False)
                        send_frame(sock, 9, b'barrier')
                        assert receive_frame(sock) == (10, b'barrier')
                    for i in reversed(range(8)):
                        send_frame(clients[i], 0, b'end')
                        assert receive_frame(clients[i]) == (2, bytes([i])*768+b'end')


def unhandled_messages(exe, packed):
    text_only = r'''
#include <xsbase.h>
void WsText(XS_HostInfo* host, xwsstream* ws, xstrview text) {
    (void)host; (void)xrtWsStreamText(ws, text);
}
'''
    for source, handled, ignored in [(WS_SOURCE, 2, 1), (text_only, 1, 2)]:
        with ws_site(exe, packed, process=4096, service=4096, message=4096, source=source) as port:
            with connect_ws(port) as first, connect_ws(port) as second:
                # The ignored prefix must leave room for a complete application message.
                send_frame(first, ignored, b'a'*4096, final=False)
                send_frame(first, 9, b'barrier')
                assert receive_frame(first) == (10, b'barrier')
                send_frame(second, handled, b'b'*4096, final=False)
                send_frame(second, 9, b'barrier')
                assert receive_frame(second) == (10, b'barrier')
                # The ignored opcode is still allowed while that budget is full.
                send_frame(first, 0)
                send_frame(first, ignored, b'ignored')
                send_frame(first, 9, b'next')
                assert receive_frame(first) == (10, b'next')
                send_frame(second, 0)
                assert receive_frame(second) == (handled, b'b'*4096)
                send_frame(second, 9, b'done')
                assert receive_frame(second) == (10, b'done')
                send_frame(first, handled, b'echo')
                assert receive_frame(first) == (handled, b'echo')
                # XRT must still enforce the per-message size limit.
                send_frame(first, ignored, b'x'*4097)
                code, data = receive_frame(first)
                assert code == 8 and int.from_bytes(data[:2], 'big') == 1009


def control_callbacks(exe, packed):
    source = WS_SOURCE + r'''
void WsPing(XS_HostInfo* host, xwsstream* ws, xbytesview data) {
    (void)host; (void)xrtWsStreamSend(ws, XWS_OPCODE_BINARY, data);
}
void WsPong(XS_HostInfo* host, xwsstream* ws, xbytesview data) {
    (void)host; (void)xrtWsStreamSend(ws, XWS_OPCODE_TEXT, data);
}
'''
    with ws_site(exe, packed, process=0, service=4096, message=4096, source=source) as port:
        with connect_ws(port) as sock:
            # Control callbacks must not disturb an ignored or a buffered message.
            for opcode in (1, 2):
                sock.sendall(encoded_frame(opcode, b'begin', False) + encoded_frame(9, b'p\x00')
                             + encoded_frame(10, b'reply') + encoded_frame(0, b'end')
                             + encoded_frame(2, b'next'))
                assert receive_frame(sock) == (10, b'p\x00')  # XRT AutoPong
                assert receive_frame(sock) == (2, b'p\x00')
                assert receive_frame(sock) == (1, b'reply')
                if opcode == 2:
                    assert receive_frame(sock) == (2, b'beginend')
                assert receive_frame(sock) == (2, b'next')


def cache_pressure(exe, packed):
    # One worker keeps all reservations and the idle block on the same owner.
    with ws_site(exe, packed, process=0, service=2048, message=1024, workers=1) as port:
        with contextlib.ExitStack() as stack:
            peers = [stack.enter_context(connect_ws(port)) for _ in range(8)]
            send_frame(peers[0], 2, b'w'*1024)
            assert receive_frame(peers[0]) == (2, b'w'*1024)
            for i, c in enumerate(peers):
                send_frame(c, 2, bytes([i])*256, final=False)
                send_frame(c, 9, b'held')
                assert receive_frame(c) == (10, b'held'), i
            with connect_ws(port) as excess:
                send_frame(excess, 2, b'x')
                op, data = receive_frame(excess)
                assert op == 8 and int.from_bytes(data[:2], 'big') == 1013
            for i, c in enumerate(peers):
                send_frame(c, 0)
                assert receive_frame(c) == (2, bytes([i])*256)

    # A different peer can refill the cache while a heap message is growing.
    with ws_site(exe, packed, process=0, service=8192, message=6144, workers=1) as port:
        with connect_ws(port) as first, connect_ws(port) as second:
            send_frame(first, 2, b'a'*4096, final=False)
            send_frame(first, 9, b'held')
            assert receive_frame(first) == (10, b'held')
            send_frame(second, 2, b'w'*2048)
            assert receive_frame(second) == (2, b'w'*2048)
            send_frame(second, 2, b'b'*256, final=False)
            send_frame(second, 9, b'held')
            assert receive_frame(second) == (10, b'held')
            send_frame(first, 0, b'c'*2048)
            assert receive_frame(first) == (2, b'a'*4096+b'c'*2048)
            send_frame(second, 0)
            assert receive_frame(second) == (2, b'b'*256)


def repeated_growth(exe, packed):
    # Sample two small control messages around a batch after warming all
    # levels. Each engine runs in its own test process with a single worker.
    source = r'''
#include <xsbase.h>
void WsOpen(XS_HostInfo* host, xwsstream* ws) {
    (void)host; (void)ws;
    xrtMemStatsEnable(true);
}
void WsBinary(XS_HostInfo* host, xwsstream* ws, xbytesview data) {
    (void)host;
    xmemstats stats;
    if (data.Size == 1) {
        xrtMemStatsGet(&stats);
        data.Data = (const uint8*)&stats.ReallocBytes;
        data.Size = sizeof(stats.ReallocBytes);
    }
    (void)xrtWsStreamSend(ws, XWS_OPCODE_BINARY, data);
}
'''
    with ws_site(exe, packed, process=0, service=65536, message=32768,
                 workers=1, source=source) as port:
        with connect_ws(port) as c:
            def sample():
                send_frame(c, 2, b'?')
                code, data = receive_frame(c)
                assert code == 2
                return struct.unpack('=Q', data)[0]

            def split(i):
                payload = bytes([i])*1024 + bytes([i+1])*7168
                c.sendall(encoded_frame(2, payload[:1024], False)
                          + encoded_frame(0, payload[1024:]))
                assert receive_frame(c) == (2, payload)

            # Shorter buffers in the first and last size classes must not
            # prevent reuse when the steady-state messages are larger.
            for size in (513, 4097):
                send_frame(c, 2, b'w'*size)
                assert receive_frame(c) == (2, b'w'*size)
            for i in range(8):
                split(i)
            before = sample()
            for i in range(8, 40):
                split(i)
            used = sample() - before
            # Allow incidental runtime activity but not repeated message growth.
            assert before > 0 and used < 8192, (before, used)


def remote_cache_pressure(exe, packed, size, count, warm):
    source = WS_SOURCE + r'''
void WsOpen(XS_HostInfo* host, xwsstream* ws) {
    (void)host;
    xrtWsStreamText(ws, xrtStrView(xrtNetWorkerIndex(xrtWsStreamWorker(ws)) ? "1" : "0"));
}
'''
    with ws_site(exe, packed, process=0, service=size*count, message=size, source=source) as port:
        with contextlib.ExitStack() as stack:
            lanes = [[], []]
            for _ in range(4*count+8):
                c = stack.enter_context(connect_ws(port))
                op, tag = receive_frame(c)
                assert op == 1 and tag in (b'0', b'1')
                lanes[int(tag)].append(c)
                if all(lanes) and max(map(len, lanes)) >= count:
                    break
            idle, busy = sorted(lanes, key=len)
            assert idle and len(busy) >= count, list(map(len, lanes))
            # Leave charged buffers on the worker with no new traffic.
            for n in warm:
                send_frame(idle[0], 2, b'w'*n)
                assert receive_frame(idle[0]) == (2, b'w'*n)
            send_frame(idle[0], 9, b'ready')
            assert receive_frame(idle[0]) == (10, b'ready')
            for i, c in enumerate(busy[:count]):
                send_frame(c, 2, bytes([i])*size, final=False)
                send_frame(c, 9, b'held')
                reply = receive_frame(c)
                assert reply == (10, b'held'), (i, reply)
            with connect_ws(port) as excess:
                assert receive_frame(excess)[0] == 1
                send_frame(excess, 2, b'x')
                op, data = receive_frame(excess)
                assert op == 8 and int.from_bytes(data[:2], 'big') == 1013
            for i, c in enumerate(busy[:count]):
                send_frame(c, 0)
                assert receive_frame(c) == (2, bytes([i])*size)
            send_frame(idle[0], 2, b'r'*1024)
            assert receive_frame(idle[0]) == (2, b'r'*1024)


def small_fragments(exe, packed):
    # Keep 16 messages live at once, both inside and above inline capacity.
    for size, process in [(64, 0), (64, 1024), (1024, 0), (1024, 16384),
                          (2048, 0), (2048, 32768)]:
        budget = size * 16
        with ws_site(exe, packed, process=process, service=budget, message=budget) as port:
            with contextlib.ExitStack() as stack:
                peers = [stack.enter_context(connect_ws(port)) for _ in range(16)]
                for i, peer in enumerate(peers):
                    send_frame(peer, 2, bytes([i])*size, final=False)
                    send_frame(peer, 9, b'held')
                    assert receive_frame(peer) == (10, b'held'), (size, process, i)
                with connect_ws(port) as excess:
                    send_frame(excess, 2, b'x')
                    opcode, data = receive_frame(excess)
                    assert opcode == 8 and int.from_bytes(data[:2], 'big') == 1013
                for i, peer in reversed(list(enumerate(peers))):
                    send_frame(peer, 0)
                    assert receive_frame(peer) == (2, bytes([i])*size)
                    send_frame(peer, 9, b'done')
                    assert receive_frame(peer) == (10, b'done')
                # Newly available space must cover the whole message,
                # including its prefix when the accumulator goes to the heap.
                send_frame(peers[0], 2, b'a'*64, final=False)
                send_frame(peers[0], 0, b'b'*(budget-64))
                assert receive_frame(peers[0]) == (2, b'a'*64+b'b'*(budget-64))

    # Alternate a tiny prefix and a larger suffix on a warm worker.
    with ws_site(exe, packed, process=0, service=65536, message=8192) as port:
        with connect_ws(port) as c:
            for n in (0, 1, 255, 256, 511, 512, 513):
                send_frame(c, 2, b'x'*n, final=False)
                send_frame(c, 0, b'y'*(8192-n))
                assert receive_frame(c) == (2, b'x'*n+b'y'*(8192-n))


def frame_reservation(exe, packed):
    # A masked 2 KiB frame can arrive in two 1 KiB data callbacks. Leave
    # both senders halfway through and try to claim their remaining space.
    for final in (True, False):
        with ws_site(exe, packed, process=0, service=4096, message=4096, workers=1) as port:
            with connect_ws(port) as a, connect_ws(port) as b, connect_ws(port) as excess:
                frames = [encoded_frame(2, bytes([i])*2048, final) for i in range(2)]
                for c, f in zip((a, b), frames):
                    c.sendall(f[:-1024])
                assert not select.select([a, b], [], [], .05)[0]
                send_frame(excess, 2, b'x', final=False)
                send_frame(excess, 9, b'held')
                op, data = receive_frame(excess)
                assert op == 8 and int.from_bytes(data[:2], 'big') == 1013, (final, op, data)
                for i, (c, f) in enumerate(zip((a, b), frames)):
                    c.sendall(f[-1024:])
                    if not final:
                        send_frame(c, 0)
                    assert receive_frame(c) == (2, bytes([i])*2048)

    # The length hint must not reserve an entire large frame on its first chunk.
    with ws_site(exe, packed, process=8192, service=16384, message=16384, workers=1) as port:
        with connect_ws(port) as a, connect_ws(port) as b:
            frame = encoded_frame(2, b'a'*16384)
            a.sendall(frame[:-15360])
            assert not select.select([a], [], [], .05)[0]
            send_frame(b, 2, b'b'*4096)
            assert receive_frame(b) == (2, b'b'*4096)


def warm_incomplete_messages(exe, packed):
    # A peer delaying the last byte must not retain a previous, larger
    # heap block and crowd out messages that fit in the service budget.
    for single, warm, count in [(True, 4096, 8), (False, 8192, 4)]:
        with ws_site(exe, packed, process=0, service=warm*2, message=warm, workers=1) as port:
            with contextlib.ExitStack() as stack:
                peers = [stack.enter_context(connect_ws(port)) for _ in range(count)]
                send_frame(peers[0], 2, b'w'*warm)
                assert receive_frame(peers[0]) == (2, b'w'*warm)
                payloads = [bytes([i])*1024 for i in range(count)]
                frames = [encoded_frame(2, data, final=single) for data in payloads]
                for c, frame in zip(peers, frames):
                    c.sendall(frame[:-1] if single else frame)
                    if not single:
                        send_frame(c, 9, b'held')
                        assert receive_frame(c) == (10, b'held')
                if single:
                    assert not select.select(peers, [], [], .05)[0], 'premature WS response'
                for c, data, frame in zip(peers, payloads, frames):
                    if single:
                        c.sendall(frame[-1:])
                    else:
                        send_frame(c, 0, b'end'*1024)
                        data += b'end'*1024
                    assert receive_frame(c) == (2, data)


def single_frame_growth(exe, packed):
    # Split TCP delivery of a single frame. No message can finish until
    # its last byte arrives, so all these allocations must coexist.
    for process, service, count, size in [(0, 4096, 4, 1024), (18000, 32768, 3, 6000)]:
        with ws_site(exe, packed, process=process, service=service, message=service) as port:
            with contextlib.ExitStack() as stack:
                peers = [stack.enter_context(connect_ws(port)) for _ in range(count)]
                payloads = [bytes([i])*size for i in range(count)]
                frames = [encoded_frame(2, data) for data in payloads]
                for peer, frame in zip(peers, frames):
                    peer.sendall(frame[:-1])
                assert not select.select(peers, [], [], .05)[0], 'premature WS response'
                for peer, frame, data in zip(peers, frames, payloads):
                    peer.sendall(frame[-1:])
                    assert receive_frame(peer) == (2, data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    args = parser.parse_args()
    exe = args.exe.resolve()
    for packed in (False, True):
        stream_generation(exe, packed)
    print('PASS TCP, WS and HTTP takeover keep their original scripts through reload')
    for packed in (False, True):
        handshake_limit(exe, packed)
    print('PASS WS/WSS handshake head boundary and pipelined first frame')
    for packed in (False, True):
        single_frame_growth(exe, packed)
    print('PASS split single-frame messages fit their combined memory budget')
    for packed in (False, True):
        frame_reservation(exe, packed)
    print('PASS WS reserves small frames across mask chunks and caps the initial growth hint')
    for packed in (False, True):
        warm_incomplete_messages(exe, packed)
    print('PASS pending WS messages skip oversized idle buffers')
    for packed in (False, True):
        cache_pressure(exe, packed)
    print('PASS WS frees idle worker storage before rejecting active messages')
    for packed in (False, True):
        remote_cache_pressure(exe, packed, 2048, 2, (1024,))
        remote_cache_pressure(exe, packed, 8192, 5, (1024, 2048, 4096, 8192))
    print('PASS WS reclaims idle buffers from other workers under pressure')
    for packed in (False, True):
        repeated_growth(exe, packed)
    print('PASS WS reuses buffers across successive growth steps')
    for packed in (False, True):
        small_fragments(exe, packed)
    print('PASS small WS fragments share the full budget and survive buffer growth')
    for packed in (False, True):
        unhandled_messages(exe, packed)
    print('PASS WS skips unhandled payloads without bypassing message size limits')
    for packed in (False, True):
        control_callbacks(exe, packed)
    print('PASS WS control callbacks interleaved with ignored and buffered messages')
    for packed in (False, True):
        rejected_fragment(exe, packed)
    print('PASS rejected WS fragments release memory before close acknowledgement')
    for packed in (False, True):
        abort_in_callback(exe, packed)
    print('PASS WS callbacks retain their payload through abort and return the full budget')
    for packed in (False, True):
        bounded_growth(exe, packed)
    print('PASS WS growth respects actual payload and both memory ceilings')
    for packed in (False, True):
        completed_messages(exe, packed)
    print('PASS idle WS connections leave room for other senders')
    with tempfile.TemporaryDirectory(prefix='xs-host-budgets-') as raw:
        site = Path(raw)
        (site/'http.c').write_bytes((ROOT/'release/script/http_main.c').read_bytes())
        (site/'ws.c').write_text(WS_SOURCE, encoding='utf-8')
        http_port, ws_port = free_port(), free_port()
        while http_port == ws_port: ws_port = free_port()
        config = {'engine': {'workers': 2, 'stream_limit': 2, 'ws_memory_limit': 1024}, 'services': [
            {'class':'http','name':'http','ip':'127.0.0.1','port':http_port,
             'connection_limit':1,'devfile':'http.c'},
            {'class':'ws','name':'ws','ip':'127.0.0.1','port':ws_port,
             'ws_message_limit':1024,'ws_memory_limit':1024,'devfile':'ws.c'}]}
        path = site/'xs.json'
        path.write_text(json.dumps(config), encoding='utf-8')
        with (site/'host.log').open('w+', encoding='utf-8') as log:
            process = subprocess.Popen([str(exe), str(path)], stdout=log, stderr=log,
                creationflags=subprocess.CREATE_NEW_PROCESS_GROUP if os.name == 'nt' else 0)
            try:
                with admitted_http(http_port, timeout=15):
                    assert_refused(http_port)
                with admitted_http(http_port, timeout=5):
                    print('PASS connection budget rejects excess admission and recovers after close')

                with contextlib.ExitStack() as sockets:
                    first = sockets.enter_context(connect_ws(ws_port))
                    send_frame(first, 2, b'a'*800, final=False)
                    send_frame(first, 9, b'barrier')
                    assert receive_frame(first) == (10, b'barrier')
                    # Two live WS streams must also exhaust HTTP admission.
                    second = sockets.enter_context(connect_ws(ws_port))
                    assert_refused(http_port)
                    send_frame(second, 2, b'b'*800)
                    opcode, payload = receive_frame(second)
                    assert opcode == 8 and struct.unpack('!H', payload[:2])[0] == 1013, (opcode, payload)
                    second.close()
                    # A draining generation still owns the fragmented message.
                    result = reload_all(http_port)
                    assert result['status'] == 'succeeded', result
                    with connect_ws(ws_port) as fresh:
                        send_frame(fresh, 2, b'b'*800)
                        opcode, payload = receive_frame(fresh)
                        assert opcode == 8 and struct.unpack('!H', payload[:2])[0] == 1013
                    first.close()
                    time.sleep(.15)
                    third = sockets.enter_context(connect_ws(ws_port))
                    send_frame(third, 2, b'c'*800)
                    assert receive_frame(third) == (2, b'c'*800)
                print('PASS shared stream and WS memory limits across protocols and reloads')
                config['engine']['stream_limit'] = 3
                path.write_text(json.dumps(config), encoding='utf-8')
                result = reload_all(http_port)
                assert result['status'] == 'failed', result
            except BaseException:
                log.flush(); log.seek(0); print(log.read())
                raise
            finally:
                if process.poll() is None:
                    process.send_signal(signal.CTRL_BREAK_EVENT if os.name == 'nt' else signal.SIGTERM)
                    try: process.wait(timeout=12)
                    except subprocess.TimeoutExpired:
                        process.kill(); process.wait(); raise AssertionError('host shutdown stalled')
                assert process.returncode == 0, process.returncode
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
