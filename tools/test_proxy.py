"""Loopback reverse-proxy regressions. Backends stay alive while xs stops."""
import argparse
import contextlib
import concurrent.futures
import http.client
import http.server
import json
import os
from pathlib import Path
import select
import shutil
import signal
import ssl
import struct
import socket
import socketserver
import subprocess
import tempfile
import threading
import time
import unittest


def port(udp=False):
    with socket.socket(type=socket.SOCK_DGRAM if udp else socket.SOCK_STREAM) as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def connect(p):
    return socket.create_connection(('127.0.0.1', p), timeout=4)


SMALL_BODY = bytes(range(256)) * 128
SMALL_CHUNKS = b''.join(b'1\r\n' + bytes([i]) + b'\r\n' for i in SMALL_BODY) + b'0\r\n\r\n'


class Backend(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *args):
        pass

    def do_HEAD(self):
        size = (1 << 64) - 1 if self.path == '/head-max' else 999
        self.wfile.write(b'HTTP/1.1 200 OK\r\nContent-Length: %d\r\n\r\n' % size)

    def do_GET(self):
        if self.path == '/empty':
            self.wfile.write(b'HTTP/1.1 204 No Content\r\n\r\n')
            return
        if self.path == '/fragment':
            for data in [b'HTTP/1.1 103 Early Hints\r\n\r\nHT', b'TP/1.1 200 OK\r\nTransfer-Enc',
                         b'oding: chunked\r\n\r\n3\r', b'\nabc\r\n0\r\nX-Trail: y\r\n\r\n']:
                self.wfile.write(data)
                time.sleep(.025)
            return
        if self.path == '/broken':
            self.wfile.write(b'HTTP/1.1 200 OK\r\nContent-Length: 20\r\n\r\nincomplete')
            self.close_connection = True
            return
        if self.path == '/wait':
            self.server.entered.set()
            self.server.release.wait(3)
        if self.path in ('/ws', '/bad'):
            key = b's3pPLMBiTxaQ9kYGzzhZRbK+xOo=' if self.path == '/ws' else b'invalid'
            self.wfile.write(b'HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
                             b'Sec-WebSocket-Protocol: demo\r\nSec-WebSocket-Accept: '+key+b'\r\n\r\n\x81\x02hi')
            self.close_connection = True
            if self.rfile.read(8) == b'\x81\x82\x00\x00\x00\x00ok':
                self.wfile.write(b'\x81\x02ok')
            return
        if self.path == '/login':
            self.send_response(302)
            self.send_header('Location', f'http://127.0.0.1:{self.server.server_port}/profile?q=1')
            self.send_header('Set-Cookie', 'sid=123; Domain=internal.test; Path=/; HttpOnly')
            self.send_header('Content-Length', '0')
            self.end_headers()
            return
        if self.path == '/events':
            self.wfile.write(b'HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n'
                             b'Content-Type: text/event-stream\r\n\r\n9\r\ndata: 1\n\n\r\n')
            self.server.release.wait(4)
            self.wfile.write(b'0\r\n\r\n')
            return
        if self.path == '/large':
            return self.reply(bytes(range(256))*8192)
        if self.path == '/eof':
            self.wfile.write(b'HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nbye')
            self.close_connection = True
            return
        if self.path == '/small-chunks':
            self.wfile.write(b'HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n' + SMALL_CHUNKS)
            return
        if self.path == '/chunks':
            self.wfile.write(b'HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n'
                             b'3\r\nabc\r\n2\r\nde\r\n0\r\n\r\n')
            return
        if self.path == '/invalid':
            self.wfile.write(b'HTTP/1.1 200 OK\r\nContent-Length: 8\r\nContent-Length: 9\r\n\r\n')
            return
        body = json.dumps([self.path, self.client_address[1], dict(self.headers), self.server.server_port]).encode()
        self.reply(body)

    def reply(self, body):
        self.send_response(200)
        self.send_header('Set-Cookie', 'a=1')
        self.send_header('Set-Cookie', 'b=2')
        self.send_header('Connection', 'X-Private')
        self.send_header('X-Private', 'secret')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        if self.path == '/reject':
            self.wfile.write(b'HTTP/1.1 413 Rejected\r\nContent-Length: 0\r\n\r\n')
            return
        if self.headers.get('Transfer-Encoding') == 'chunked':
            body = bytearray()
            while True:
                line = self.rfile.readline()
                if not line:  # The proxy cancels the upstream on a rejected upload.
                    self.close_connection = True
                    return
                n = int(line, 16)
                body.extend(self.rfile.read(n))
                self.rfile.read(2)
                if not n:
                    break
        else:
            body = self.rfile.read(int(self.headers['Content-Length']))
        self.reply(body)


class Server(http.server.ThreadingHTTPServer):
    def handle_error(self, request, client_address):
        # Test fixtures deliberately close clients during replies.
        import sys
        if not isinstance(sys.exc_info()[1], ConnectionError):
            super().handle_error(request, client_address)


@contextlib.contextmanager
def backend(context=None, listen=0, *, defer_handshake=False):
    with Server(('127.0.0.1', listen), Backend) as server:
        if context:
            server.socket = context.wrap_socket(server.socket, server_side=True,
                                                do_handshake_on_connect=not defer_handshake)
        server.entered = threading.Event()
        server.release = threading.Event()
        thread = threading.Thread(target=server.serve_forever, args=(.03,), daemon=True)
        thread.start()
        try:
            yield server
        finally:
            server.release.set()
            server.shutdown()
            thread.join()


class Proxy(unittest.TestCase):
    def setUp(self):
        self.stack = contextlib.ExitStack()
        self.addCleanup(self.stack.close)
        self.root = Path(self.stack.enter_context(tempfile.TemporaryDirectory(prefix='xs-proxy-')))
        self.back = self.stack.enter_context(backend())
        self.front = port()
        self.group = {'endpoints': [f'http://127.0.0.1:{self.back.server_port}']}
        self.route = {'prefix': '/api', 'upstream': 'python'}
        self.full = {'prefix': '/', 'upstream': 'python'}
        self.s = {'name': 'edge', 'class': 'http', 'ip': '127.0.0.1', 'port': self.front,
                  'upstreams': {'python': self.group},
                  'host_default': {'name': 'home', 'path': 'web', 'proxy_routes': [self.route]},
                  'hosts': [{'name': 'py', 'host': 'api.test', 'proxy_routes': [self.full]}]}
        self.cfg = {'engine': {'workers': 2}, 'services': [self.s]}
        (self.root/'web').mkdir()
        (self.root/'web'/'local.txt').write_bytes(b'local')
        self.path = self.root/'xs.json'

    def save(self):
        self.path.write_text(json.dumps(self.cfg), encoding='utf8')

    @contextlib.contextmanager
    def running(self, packed=False, stderr=subprocess.STDOUT):
        self.save()
        cmd = [EXE, self.path]
        if packed:
            packed_dir = Path(self.stack.enter_context(tempfile.TemporaryDirectory(prefix='xs-packed-')))
            app = packed_dir / ('edge.exe' if os.name == 'nt' else 'edge')
            subprocess.run([EXE, 'pack', self.root, '-o', app], check=True, capture_output=True, timeout=20)
            shutil.copymode(EXE, app)
            (app.parent/'private.txt').write_bytes(b'not public')
            cmd = [app]
        log = self.root/'xs.log'
        flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == 'nt' else 0
        with log.open('wb') as out:
            p = subprocess.Popen(cmd, stdout=out, stderr=stderr,
                                 cwd=app.parent if packed else self.root, creationflags=flags)
            try:
                deadline = time.monotonic()+8
                while b'[xs] running' not in log.read_bytes():
                    if time.monotonic() > deadline or p.poll() is not None:
                        self.fail(log.read_text(errors='replace'))
                    time.sleep(.02)
                yield p
            finally:
                if p.poll() is None:
                    p.send_signal(signal.CTRL_BREAK_EVENT if os.name == 'nt' else signal.SIGTERM)
                    try:
                        p.wait(timeout=9)
                    except subprocess.TimeoutExpired:
                        p.kill()
                        p.wait()
                        self.fail('xs stop timeout '+log.read_text(errors='replace')[-1200:])
                self.assertEqual(p.returncode, 0, log.read_text(errors='replace')[-1200:])

    def reject(self, expected):
        self.save()
        p = subprocess.run([EXE, self.path], cwd=self.root, capture_output=True, timeout=6)
        self.assertNotEqual(p.returncode, 0)
        self.assertIn(expected.encode(), p.stdout+p.stderr)

    def client(self):
        c = http.client.HTTPConnection('127.0.0.1', self.front, timeout=4)
        self.addCleanup(c.close)
        return c

    def get(self, path, c=None, host='api.test', method='GET', body=None, **headers):
        c = c or self.client()
        c.request(method, path, body=body, headers={'Host': host, **headers})
        res = c.getresponse()
        return res, res.read()

    def test_disabled_default_errors(self):
        self.s['host_default'].update(enabled=False, static={
            'error_pages': {'404': 'local.txt', '400': 'local.txt'}})
        self.s['hosts'].append({'name': 'static', 'host': 'static.test', 'path': 'web'})
        for packed in (False, True):
            with self.subTest(packed=packed), self.running(packed=packed):
                self.assertEqual(self.get('/local.txt', host='static.test')[1], b'local')
                reply, body = self.get('/local.txt', host='absent.test')
                self.assertEqual(reply.status, 404)
                self.assertIn(b'<h1>404</h1>', body)
                with connect(self.front) as s, s.makefile('rb') as r:
                    s.sendall(b'GET / HTTP/1.1\r\n\r\n')
                    self.assertIn(b'400 ', r.readline())
                    self.assertIn(b'<h1>400</h1>', r.read())
                self.assertEqual(self.get('/empty')[0].status, 204)

    def test_routes(self):
        with self.running():
            c = self.client()
            r, b = self.get('/hello?a=b%2Fc', c, **{'X-Forwarded-For': 'fake', 'X-Real-IP': 'fake',
                                                  'Connection': 'hIdE', 'Hide': 'secret',
                                                  'FoRwArDeD': 'fake', 'Forwarder': 'same length',
                                                  'Forwarded-By': 'longer'})
            self.assertEqual(r.status, 200)
            path, peer, h, _ = json.loads(b)
            self.assertEqual(path, '/hello?a=b%2Fc')
            self.assertEqual(h['Host'], 'api.test')
            self.assertEqual(h['X-Forwarded-For'], '127.0.0.1')
            self.assertEqual(h['X-Forwarded-Proto'], 'http')
            self.assertNotIn('Hide', h)
            self.assertNotIn('forwarded', {name.lower() for name in h})
            self.assertEqual(h['Forwarder'], 'same length')
            self.assertEqual(h['Forwarded-By'], 'longer')
            self.assertNotIn('X-Real-IP', h)
            self.assertNotIn('X-Private', r.headers)
            self.assertEqual(r.headers.get_all('Set-Cookie'), ['a=1', 'b=2'])
            self.assertEqual(self.get('/local.txt', c, 'www.test')[1], b'local')
            self.assertEqual(json.loads(self.get('/again', c)[1])[1], peer)
            self.assertEqual(self.get('/api/users', c, 'www.test')[0].status, 200)
            self.assertEqual(self.get('/apix', c, 'www.test')[0].status, 404)
            self.assertEqual(self.get('/api/%2e%2e', c, 'www.test')[0].status, 400)

    def test_forwarded_ipv6(self):
        try:
            with socket.socket(socket.AF_INET6) as listener:
                listener.bind(('::1', 0))
                port6 = listener.getsockname()[1]
        except OSError as exc:
            self.skipTest(f'IPv6 loopback unavailable: {exc}')
        self.s.update(ip='::1', port=port6)
        with self.running(), contextlib.closing(http.client.HTTPConnection('::1', port6, timeout=4)) as client:
            for size in (8, 2048):
                response, body = self.get('/hello', client, **{
                    'X-Forwarded-For': 'discard', 'X-Padding': 'x' * size})
                self.assertEqual(response.status, 200)
                headers = json.loads(body)[2]
                self.assertEqual(headers['X-Forwarded-For'], '::1')
                self.assertEqual(headers['X-Forwarded-Proto'], 'http')
                self.assertEqual(headers['X-Padding'], 'x' * size)

    def test_fixed_body_pipeline(self):
        # The decoded body stops before the next request, even in a shared span.
        self.route.update(stream_request=True)
        with self.running():
            for path, host in [(b'/post', b'api.test'), (b'/api/post', b'www.test')]:
                with connect(self.front) as s, s.makefile('rb') as r:
                    for n in (33, 16384, 32800):
                        payload = (bytes(range(256)) * 129)[:n]
                        s.sendall(b'POST ' + path + b' HTTP/1.1\r\nHost: ' + host +
                                  b'\r\nContent-Length: %d\r\n\r\n' % n + payload +
                                  b'GET /empty HTTP/1.1\r\nHost: api.test\r\n\r\n')
                        self.assertIn(b'200 OK', r.readline())
                        self.assertEqual(http.client.parse_headers(r)['Content-Length'], str(n))
                        self.assertEqual(r.read(n), payload)
                        self.assertIn(b'204 No Content', r.readline())
                        http.client.parse_headers(r)

    def test_bodies(self):
        with self.running():
            c = self.client()
            self.assertEqual(self.get('/chunks', c)[1], b'abcde')
            for b in [b'sample', iter([b'sam', b'ple'])]:
                self.assertEqual(self.get('/post', c, method='POST', body=b)[1], b'sample')
            self.assertEqual(self.get('/invalid', c)[0].status, 502)

    def test_idle_link_global_budget(self):
        # One downstream plus one upstream consumes either process-wide limit.
        # An idle connection in a different group must yield to the waiting group.
        self.s['upstreams']['second'] = dict(self.group, queue_timeout=1000)
        self.group['queue_timeout'] = 1000
        self.route['upstream'] = 'second'
        for workers, key, value in [(1, 'stream_limit', 2), (3, 'stream_limit', 2),
                                    (2, 'stream_buffer_limit', (2 << 20) + (256 << 10))]:
            self.cfg['engine'] = {'workers': workers, key: value}
            with self.subTest(workers=workers, limit=key), self.running():
                with contextlib.closing(self.client()) as c:
                    for host in ('api.test', 'www.test', 'api.test'):
                        response, data = self.get('/api/other', c, host)
                        self.assertEqual(response.status, 200, host)
                        peer = json.loads(data)[1]
                        self.assertEqual(json.loads(self.get('/api/again', c, host)[1])[1], peer)

    def test_local_idle_handoff(self):
        # This worker holds the only upstream slot in a different group.
        # A queue deadline shorter than the 25 ms sweep must still be usable.
        self.cfg['engine'].update(workers=1, stream_limit=2)
        self.group.update(queue_timeout=20)
        self.s['upstreams']['second'] = dict(self.group)
        self.route['upstream'] = 'second'
        with self.running():
            c = self.client()
            for host in ('api.test', 'www.test') * 4:
                response, data = self.get('/api/other', c, host)
                self.assertEqual(response.status, 200, host)
                self.assertEqual(json.loads(data)[2]['Host'], host)

    def test_active_link_global_budget(self):
        self.cfg['engine'].update(workers=2, stream_limit=3)
        self.s['upstreams']['second'] = dict(self.group, queue_timeout=1200)
        self.route['upstream'] = 'second'
        with self.running():
            first, second = self.client(), self.client()
            first.request('GET', '/wait', headers={'Host': 'api.test'})
            self.assertTrue(self.back.entered.wait(1))
            second.request('GET', '/api/other', headers={'Host': 'www.test'})
            # The pending request cannot reclaim an active link.
            self.assertFalse(select.select([first.sock, second.sock], [], [], .15)[0])
            self.back.release.set()
            self.assertEqual(json.loads(first.getresponse().read())[0], '/wait')
            self.assertEqual(json.loads(second.getresponse().read())[0], '/api/other')

    def test_idle_link_frontend_admission(self):
        self.cfg['engine'].update(stream_limit=2)
        with self.running():
            first = self.client()
            self.assertEqual(self.get('/empty', first)[0].status, 204)
            # Only the pool can give back a slot while the first client stays open.
            deadline = time.monotonic() + 1.5
            while True:
                with contextlib.closing(self.client()) as second:
                    try:
                        reply, data = self.get('/local.txt', second, 'www.test')
                    except ConnectionError:
                        if time.monotonic() >= deadline:
                            self.fail('idle upstream blocked admission of a local client')
                        time.sleep(.05)
                        continue
                    self.assertEqual((reply.status, data), (200, b'local'))
                    break
            self.assertEqual(self.get('/local.txt', first, 'www.test')[1], b'local')

    def test_no_queue_cross_site(self):
        closed = threading.Event()

        class ClosingBackend(Backend):
            def finish(self):
                super().finish()
                closed.set()

        self.back.RequestHandlerClass = ClosingBackend
        self.group.update(max_connections=1, max_waiting=0, max_idle_per_worker=1)
        for workers in (1, 3):
            self.cfg['engine']['workers'] = workers
            with self.running():
                for i, host in enumerate(('api.test', 'www.test') * 4):
                    # The backend can observe EOF before the owning worker
                    # gets Close and refunds the slot. Only that transition
                    # may reject a new request when queuing is disabled.
                    deadline = time.monotonic() + 1
                    while True:
                        with contextlib.closing(self.client()) as c:
                            res, body = self.get('/api/other', c, host)
                        if res.status != 503 or not i or time.monotonic() >= deadline:
                            break
                        time.sleep(.01)
                    self.assertEqual(res.status, 200)
                    self.assertEqual(json.loads(body)[2]['Host'], host)
                    self.assertTrue(closed.wait(1), 'full no-queue pool kept its final upstream idle')
                    closed.clear()

    def test_keepalive_expiry_before_next_sweep(self):
        self.cfg['engine']['workers'] = 1
        self.group.update(keepalive_timeout=3, max_connections=1, queue_timeout=1000)
        with self.running():
            c = self.client()
            ports = []
            for _ in range(6):
                response, data = self.get('/peer', c)
                self.assertEqual(response.status, 200)
                ports.append(json.loads(data)[1])
                # A connection may expire between two regular 25 ms timer ticks.
                time.sleep(.008)
            self.assertTrue(all(a != b for a, b in zip(ports, ports[1:])), ports)

    def test_queue_reuse(self):
        self.cfg['engine']['workers'] = 1
        self.group.update(max_connections=1, max_waiting=8, queue_timeout=2000)
        received = []

        class RecordingBackend(Backend):
            def do_GET(self):
                received.append(self.path)
                super().do_GET()

        self.back.RequestHandlerClass = RecordingBackend
        with self.running():
            first = self.client()
            first.request('GET', '/wait', headers={'Host': 'api.test'})
            self.assertTrue(self.back.entered.wait(1))
            queued = []
            for i in range(self.group['max_waiting']):
                c = self.client()
                c.request('GET', f'/item/{i}', headers={'Host': 'api.test'})
                queued.append(c)
                # Confirm the worker has also handled a subsequent local request.
                self.assertEqual(self.get('/local.txt', host='www.test')[1], b'local')
            self.assertEqual(self.get('/excess')[0].status, 503)
            self.back.release.set()
            ports = set()
            for c in [first, *queued]:
                res = c.getresponse()
                self.assertEqual(res.status, 200)
                ports.add(json.loads(res.read())[1])
            self.assertEqual(received, ['/wait'] + [f'/item/{i}' for i in range(len(queued))])
            self.assertEqual(len(ports), 1)
            self.assertEqual(self.get('/ok')[0].status, 200)

    def test_queue_idle_retention(self):
        self.exercise_idle_retention(queued=True)

    def test_no_queue_idle_retention(self):
        self.exercise_idle_retention(queued=False)

    def exercise_idle_retention(self, queued):
        # Populate one worker's pool with one idle link per site. A single
        # request on the other worker needs exactly one of those credits.
        closed = []
        closed_one = threading.Event()

        class RecordingBackend(Backend):
            disable_nagle_algorithm = True

            def finish(self):
                closed.append(self.client_address[1])
                closed_one.set()
                super().finish()

        self.back.RequestHandlerClass = RecordingBackend
        self.cfg['engine'].update(workers=2)
        self.group.update(max_connections=6, max_idle_per_worker=6, queue_timeout=1500)
        if not queued:
            self.group.update(max_waiting=0)
        hosts = [f'cached{i}.test' for i in range(6 if queued else 5)]
        for i, host in enumerate(hosts):
            self.s['hosts'].append({'name': f'cached{i}', 'host': host, 'proxy_routes': [dict(self.full)]})
        with self.running():
            first = self.client()
            cached = {host: json.loads(self.get('/warm', first, host)[1])[1] for host in hosts}
            peers = set(cached.values())
            self.assertEqual(len(peers), len(hosts))
            if not queued:
                # Hold the last slot open. A full no-queue pool never caches it.
                first.request('GET', '/wait', headers={'Host': 'api.test'})
                self.assertTrue(self.back.entered.wait(1))
            other = self.client()
            self.assertEqual(self.get('/other', other)[0].status, 200 if queued else 503)
            self.assertTrue(closed_one.wait(1))
            time.sleep(.1)
            evicted = peers.intersection(closed)
            self.assertEqual(len(evicted), 1, closed)
            if queued:
                # The other worker obtained its slot. Every remaining site
                # must still have its original warm link, even after a sweep.
                for host, peer in cached.items():
                    if peer not in evicted:
                        self.assertEqual(json.loads(self.get('/reuse', first, host)[1])[1], peer)
            else:
                self.assertEqual(self.get('/retry', other)[0].status, 200)
                self.back.release.set()
                response = first.getresponse()
                self.assertEqual(response.status, 200)
                response.read()

    def test_worker_idle_handoff(self):
        self.group.update(max_connections=1)
        self.exercise_worker_idle_handoff()

    def test_worker_process_idle_handoff(self):
        # Two frontends and one upstream exhaust either global budget.
        # The clients are on different workers and use different pools.
        self.route.update(prefix='/', upstream='second')
        for key, limit in [('stream_limit', 3), ('stream_buffer_limit', (4 << 20) + (256 << 10))]:
            self.cfg['engine'] = {key: limit}
            with self.subTest(limit=key):
                self.exercise_worker_idle_handoff('www.test')

    def exercise_worker_idle_handoff(self, other_host='api.test'):
        # Alternate the only slot between workers. Use the median server-side
        # wait to distinguish a prompt handoff from a 25 ms sweep, without
        # making a single OS scheduling pause a request timeout.
        self.cfg['engine'].update(workers=2)
        self.group.update(queue_timeout=500, access_log=True)
        if other_host != 'api.test':
            self.s['upstreams']['second'] = dict(self.group)
        with self.running(), contextlib.closing(self.client()) as first, contextlib.closing(self.client()) as second:
            for c, host in ((first, 'api.test'), (second, other_host)) * 8:
                self.assertEqual(self.get('/empty', c, host)[0].status, 204)
        log = (self.root/'xs.log').read_text(errors='replace')
        lines = [line for line in log.splitlines()
                 if '[xs] proxy group=' in line and 'status=204 phase=complete' in line]
        self.assertEqual(len(lines), 16, log[-1000:])
        workers = [line.split('worker=')[1].split()[0] for line in lines]
        self.assertTrue(all(a != b for a, b in zip(workers, workers[1:])), workers)
        waits = [int(line.split('queue_ms=')[1].split()[0]) for line in lines[1:]]
        self.assertLess(sorted(waits)[len(waits)//2], 10, waits)

    def test_queue_worker_turn(self):
        self.assertEqual(self.exercise_queue_turn(15), ['/wait', '/queued', '/late'])

    def test_queue_worker_stalled(self):
        self.assertEqual(self.exercise_queue_turn(300), ['/wait', '/late', '/queued'])

    def test_queue_pool_turn(self):
        self.assertEqual(self.exercise_queue_turn(15, held_on='late'), ['/wait', '/queued', '/late'])

    def test_queue_pool_stalled(self):
        self.assertEqual(self.exercise_queue_turn(300, held_on='late'), ['/wait', '/late', '/queued'])

    def test_queue_pool_close_turn(self):
        # The backend closes the link itself, so no reusable link can be donated.
        self.assertEqual(self.exercise_queue_turn(15, held_on='late', close_upstream=True),
                         ['/wait', '/queued', '/late'])

    def test_queue_pool_close_stalled(self):
        self.assertEqual(self.exercise_queue_turn(300, held_on='late', close_upstream=True),
                         ['/wait', '/late', '/queued'])

    def test_queue_busy_waiter_turn(self):
        # The queued worker already owns a link occupied by a long request.
        # A natural close must reach it even before the first demand sweep.
        self.assertEqual(self.exercise_queue_turn(15, held_on='queued', close_upstream=True),
                         ['/wait', '/queued', '/late'])

    def test_queue_busy_waiter_stalled(self):
        self.assertEqual(self.exercise_queue_turn(300, held_on='queued', close_upstream=True),
                         ['/wait', '/late', '/queued'])

    def configure_local_pause(self, pause_ms):
        self.s['host_default'].update(devfile='pause.c', devlang='c')
        (self.root/'pause.c').write_text(r"""
#include <xsbase.h>
#include <stdio.h>
XS_RequestResult RequestProc(XS_HttpReq* req) {
    (void)req;
    printf("local request started\n");
    // A system sleep can overshoot the entire 25 ms priority window.
    // Keep the short test pause on the same monotonic clock as the proxy.
    if (PAUSE_MS < 25) {
        double until = xrtTimer() + PAUSE_MS / 1000.0;
        while (xrtTimer() < until) {}
    } else {
        xrtSleep(PAUSE_MS);
    }
    return XS_FALLBACK;
}
""".replace('PAUSE_MS', str(pause_ms)), encoding='utf8')

    @contextlib.contextmanager
    def queue_clients(self, count):
        # The listener rotates workers in accept completion order. A completed
        # connect() alone does not guarantee that the server has dispatched it.
        # Confirm each assignment before opening the next connection, without
        # touching the proxy pool or running the default host's pause script.
        self.s['hosts'].append({'name': 'local', 'host': 'local.test', 'path': 'web'})
        with self.running():
            clients = [self.client() for _ in range(count)]
            for c in clients:
                self.assertEqual(self.get('/local.txt', c, host='local.test')[1], b'local')
                self.assertIsNotNone(c.sock)
            yield clients

    def exercise_queue_turn(self, pause_ms, *, held_on=None, close_upstream=False):
        # The other worker has an older waiter and is servicing a local
        # request when a slot becomes available. Hold the second connection
        # on either /late's worker or /queued's worker in the two-slot cases.
        order = []
        held = threading.Event()
        release = threading.Event()
        self.addCleanup(release.set)

        class OrderedBackend(Backend):
            disable_nagle_algorithm = True

            def end_headers(self):
                if close_upstream and self.path == '/wait':
                    self.send_header('Connection', 'close')
                super().end_headers()

            def do_GET(self):
                if self.path == '/held':
                    held.set()
                    release.wait(4)
                else:
                    order.append(self.path)
                super().do_GET()

        self.back.RequestHandlerClass = OrderedBackend
        self.cfg['engine'].update(workers=2)
        # Even client indices share /late's worker, odd ones share /queued's.
        count = {None: 4, 'late': 5, 'queued': 6}[held_on]
        self.group.update(max_connections=2 if held_on else 1, queue_timeout=1000)
        self.configure_local_pause(pause_ms)
        with self.queue_clients(count) as clients:
            first, queued, late, busy = clients[:4]
            first.request('GET', '/wait', headers={'Host': 'api.test'})
            self.assertTrue(self.back.entered.wait(1))
            if held_on:
                clients[-1].request('GET', '/held', headers={'Host': 'api.test'})
                self.assertTrue(held.wait(2))
            queued.request('GET', '/queued', headers={'Host': 'api.test'})
            time.sleep(.005 if held_on == 'queued' else .04)
            busy.request('GET', '/local.txt', headers={'Host': 'www.test'})
            self.wait_log(b'local request started')
            self.back.release.set()
            self.assertEqual(json.loads(first.getresponse().read())[0], '/wait')
            self.assertEqual(self.get('/late', late)[0].status, 200)
            self.assertEqual(json.loads(queued.getresponse().read())[0], '/queued')
            self.assertEqual(busy.getresponse().read(), b'local')
            if held_on:
                release.set()
                self.assertEqual(json.loads(clients[-1].getresponse().read())[0], '/held')
        return order

    def test_queue_workers(self):
        # Replacing the only upstream must not start a new OS thread on every
        # handoff. Keep two handlers so an extra upstream would still be seen.
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            self.back.process_request = lambda sock, addr: pool.submit(
                self.back.process_request_thread, sock, addr)
            self.exercise_queue_workers()

    def test_queue_tls_reuse(self):
        class SlowHandshake(Backend):
            disable_nagle_algorithm = True

            def setup(self):
                super().setup()
                time.sleep(.04)
                self.connection.do_handshake()

        self.use_https_backend(defer_handshake=True)
        self.back.RequestHandlerClass = SlowHandshake
        # A long TLS handshake must not consume the entire local service turn.
        ports = self.exercise_queue_workers()
        self.assertLess(len(ports), self.group['max_waiting'] // 2)

    def test_queue_tls_progress(self):
        self.exercise_queue_tls_progress(stagger=False)

    def test_queue_tls_stagger(self):
        self.exercise_queue_tls_progress(stagger=True)

    def exercise_queue_tls_progress(self, stagger):
        # One warm TLS link per worker. Requests near the tail of a healthy
        # FIFO already waited through several sweeps before reaching its head.
        class DelayedBackend(Backend):
            disable_nagle_algorithm = True

            def setup(self):
                super().setup()
                time.sleep(.16 if stagger else .03)
                self.connection.do_handshake()

            def do_GET(self):
                time.sleep(.01)
                super().do_GET()

        self.use_https_backend(defer_handshake=True)
        self.back.RequestHandlerClass = DelayedBackend
        self.cfg['engine'].update(workers=2)
        self.group.update(max_connections=2, max_waiting=48, queue_timeout=5000)
        with self.queue_clients(48) as clients:
            ports = {json.loads(self.get('/warm', c)[1])[1] for c in clients[:2]}
            self.assertEqual(len(ports), 2)
            if stagger:
                # Send two requests to one worker just before its peer
                # sees traffic. Replacing its warm link costs a handshake.
                clients[1], clients[2] = clients[2], clients[1]
            for i, c in enumerate(clients):
                if stagger and i == 2:
                    time.sleep(.005)
                c.request('GET', f'/step/{i}', headers={'Host': 'api.test'})
            for i, c in enumerate(clients):
                res = c.getresponse()
                self.assertEqual(res.status, 200)
                path, port, *_ = json.loads(res.read())
                self.assertEqual(path, f'/step/{i}')
                ports.add(port)
            # Allow occasional stalls without accepting repeated replacement.
            self.assertLess(len(ports), len(clients) // 6, ports)

    def test_queue_short_idle_handoff(self):
        # A 75 ms deadline cannot spare two sweeps waiting to ask an idle
        # peer. Keep one local request active and borrow the other slot.
        self.cfg['engine'].update(workers=2)
        self.group.update(max_connections=2, queue_timeout=75, access_log=True)
        with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool, self.queue_clients(3) as clients:
            self.back.process_request = lambda sock, addr: pool.submit(
                self.back.process_request_thread, sock, addr)
            first, other, queued = clients
            for _ in range(5):
                for c in (first, other):
                    self.assertEqual(self.get('/warm', c)[0].status, 200)
                self.back.entered.clear()
                self.back.release.clear()
                first.request('GET', '/wait', headers={'Host': 'api.test'})
                try:
                    self.assertTrue(self.back.entered.wait(1))
                    self.assertEqual(self.get('/empty', queued)[0].status, 204)
                finally:
                    self.back.release.set()
                first.getresponse().read()
        log = (self.root/'xs.log').read_text(errors='replace')
        waits = [int(line.split('queue_ms=')[1].split()[0]) for line in log.splitlines()
                 if '[xs] proxy group=python' in line and 'status=204 phase=complete' in line]
        self.assertEqual(len(waits), 5, log[-1200:])
        self.assertLess(sorted(waits)[2], 25, waits)

    def test_queue_worker_share(self):
        self.exercise_queue_share((3, 1))

    def test_queue_worker_balanced(self):
        self.exercise_queue_share((2, 2))

    def test_queue_worker_balanced_resume(self):
        # Both workers request relief while the first four requests stall.
        # Once all four resume, neither worker should have to redial.
        self.exercise_queue_share((2, 2), stalled=True)

    def test_queue_worker_occupied(self):
        # Two of the three slots are held by long requests. Giving up
        # the third would stop all short requests on the first worker.
        self.exercise_queue_share((3, 1), occupied=True)

    def exercise_queue_share(self, split, occupied=False, stalled=False):
        # Identical queues should use two slots each even if one worker
        # initially acquires three. Observe the busy part of the burst,
        # before either queue drains and ordinary idle handoff takes over.
        seeded = threading.Event()
        release_long = threading.Event()
        total_peak = 0
        lock = threading.Lock()
        seen = [0, 0]
        ports = [set(), set()]
        peak = [0, 0]
        active = [0, 0]

        class Busy(Backend):
            disable_nagle_algorithm = True

            def do_GET(self):
                nonlocal total_peak
                worker = int(self.path[-1])
                with lock:
                    seen[worker] += 1
                    active[worker] += 1
                    total_peak = max(total_peak, sum(active))
                    if max(seen) <= 36:
                        ports[worker].add(self.client_address[1])
                        peak[worker] = max(peak[worker], active[worker])
                    else:
                        release_long.set()
                    if sum(seen) == 4:
                        seeded.set()
                self.server.release.wait(4)
                if self.path.startswith('/hold/'):
                    release_long.wait(3)
                time.sleep(.015)
                with lock:
                    active[worker] -= 1
                super().do_GET()

        self.back.RequestHandlerClass = Busy
        # Four initial connections and a spare for a replacement. Starting
        # an OS thread during handoff can outlast the entire busy window.
        # Keep the fifth handler available to expose over-admission too.
        pool = self.stack.enter_context(concurrent.futures.ThreadPoolExecutor(max_workers=5))
        ready = threading.Barrier(6, timeout=10)
        jobs = [pool.submit(ready.wait) for _ in range(5)]
        ready.wait()
        for job in jobs:
            job.result()
        self.back.process_request = lambda sock, addr: pool.submit(
            self.back.process_request_thread, sock, addr)


        self.cfg['engine'].update(workers=2)
        self.group.update(max_connections=4, max_waiting=96, queue_timeout=5000)
        with self.queue_clients(96) as clients:
            paths = ['/hold/0' if occupied and i in (0, 2) else f'/step/{i % 2}'
                     for i in range(len(clients))]

            def send(seed):
                for i, c in enumerate(clients):
                    if (i // 2 < split[i % 2]) == seed:
                        c.request('GET', paths[i], headers={'Host': 'api.test'})

            try:
                send(True)
                self.assertTrue(seeded.wait(3))
                self.assertEqual(tuple(seen), split)
                send(False)
                if stalled:
                    time.sleep(.150)
            finally:
                self.back.release.set()
            for i, c in enumerate(clients):
                res = c.getresponse()
                self.assertEqual(res.status, 200)
                self.assertEqual(json.loads(res.read())[0], paths[i])
        self.assertEqual(seen, [48, 48])
        self.assertEqual(total_peak, 4)
        self.assertEqual(peak, [split[0], 1 if occupied else 2], ports)
        if occupied or split == (2, 2):
            self.assertEqual(tuple(map(len, ports)), split)

    def test_queue_worker_expansion(self):
        self.exercise_queue_worker_expansion()

    def test_queue_worker_busy_owner(self):
        self.exercise_queue_worker_expansion(busy_owner=True)

    def test_queue_worker_late_idle(self):
        self.exercise_queue_worker_expansion(late_idle=True)

    def exercise_queue_worker_expansion(self, *, busy_owner=False, late_idle=False):
        # Warm two workers, then load only the first one. Even if
        # its own link is making progress it should claim the idle slot.
        class DelayedBackend(Backend):
            disable_nagle_algorithm = True

            def do_GET(self):
                time.sleep(.025 if late_idle else .01)
                if late_idle and self.path == '/step' and not self.server.release.is_set():
                    # Only this upstream can serve /step until we release the
                    # other one. Allow several sweeps with no idle owner.
                    self.server.steps += 1
                    if self.server.steps == 6:
                        self.server.release.set()
                super().do_GET()

        self.back.RequestHandlerClass = DelayedBackend
        workers = 4 if late_idle else 2
        self.cfg['engine'].update(workers=workers)
        self.group.update(max_connections=2, max_waiting=24, queue_timeout=5000)
        if busy_owner:
            self.configure_local_pause(115)
        with self.queue_clients(24 * workers) as clients:
            other = clients[workers - 1]
            warm = [json.loads(self.get('/warm', c)[1])[1] for c in (clients[0], other)]
            self.assertNotEqual(*warm)
            if busy_owner:
                # Local checkouts can serve several requests before the
                # idle owner returns to the event loop.
                other.request('GET', '/local.txt', headers={'Host': 'www.test'})
                self.wait_log(b'local request started')
            elif late_idle:
                self.back.steps = 0
                other.request('GET', '/wait', headers={'Host': 'api.test'})
                self.assertTrue(self.back.entered.wait(1))
            for c in clients[::workers]:
                c.request('GET', '/step', headers={'Host': 'api.test'})
            ports = set()
            for c in clients[::workers]:
                res = c.getresponse()
                self.assertEqual(res.status, 200)
                ports.add(json.loads(res.read())[1])
            if busy_owner:
                self.assertEqual(other.getresponse().read(), b'local')
            elif late_idle:
                self.assertEqual(self.back.steps, 6)
                self.assertEqual(json.loads(other.getresponse().read())[1], warm[1])
            self.assertIn(warm[0], ports)
            self.assertNotIn(warm[1], ports)
            self.assertEqual(len(ports), 2)

    def exercise_queue_workers(self):
        # Hold one worker's only upstream until both workers have queued work.
        self.cfg['engine']['workers'] = 2
        self.group.update(max_connections=1, max_waiting=32, queue_timeout=2500, access_log=True)
        with self.running():
            first = self.client()
            first.request('GET', '/wait', headers={'Host': 'api.test'})
            self.assertTrue(self.back.entered.wait(1))
            queued = []
            for i in range(self.group['max_waiting']):
                c = self.client()
                c.request('GET', f'/queued/{i}', headers={'Host': 'api.test'})
                queued.append(c)
            self.assertEqual(self.get('/excess')[0].status, 503)
            self.back.release.set()
            first.getresponse().read()
            ports = set()
            for i, c in enumerate(queued):
                res = c.getresponse()
                self.assertEqual(res.status, 200)
                path, port, *_ = json.loads(res.read())
                self.assertEqual(path, f'/queued/{i}')
                ports.add(port)
        log = (self.root/'xs.log').read_text(errors='replace')
        workers = [line.split('worker=')[1].split()[0] for line in log.splitlines()
                   if '[xs] proxy group=python' in line and 'status=200 phase=complete' in line]
        self.assertEqual(len(workers), 1 + len(queued))
        self.assertEqual(len(set(workers[:12])), 2, workers)
        self.assertIn('status=503 phase=queue', log)
        return ports

    def test_tls_connect_deadline(self):
        # A handshake finishing between the deadline and the timer sweep
        # must never let the HTTP request reach the upstream.
        delivered = threading.Event()

        class LateHandshake(Backend):
            def handle(self):
                time.sleep(.008)
                try:
                    self.connection.do_handshake()
                except OSError:
                    return
                super().handle()

            def do_GET(self):
                delivered.set()
                super().do_GET()

        self.use_https_backend(defer_handshake=True)
        self.back.RequestHandlerClass = LateHandshake
        self.group.update(connect_timeout=5, max_idle_per_worker=0)
        with self.running():
            for _ in range(8):
                self.assertEqual(self.get('/empty')[0].status, 504)
        self.assertFalse(delivered.is_set())

    def test_fragmented_response_head(self):
        # The first partial head must not set the scan offset for the next
        # one. Split CRLFs and finish the final head together with the body.
        class SplitHead(Backend):
            disable_nagle_algorithm = True

            def do_GET(self):
                parts = (b'HTTP/1.1 103 Early Hints\r\nX-Hint: ' + b'x' * 1024,
                         b'\r\n\r', b'\nHTTP/1.1 200 OK\r\nX-Pad: ' + b'a' * 4000,
                         b'b' * 4000 + b'\r', b'\nContent-Length: 4\r\n\r', b'\nbody')
                for part in parts:
                    self.wfile.write(part)
                    time.sleep(.01)

        self.back.RequestHandlerClass = SplitHead
        with self.running():
            c = self.client()
            for _ in range(2):
                res, body = self.get('/split', c)
                self.assertEqual((res.status, body), (200, b'body'))
                self.assertIsNone(res.getheader('X-Hint'))
                self.assertEqual(res.getheader('X-Pad'), 'a' * 4000 + 'b' * 4000)

    def test_final_header_deadline(self):
        # Neither informational responses nor a partial final header
        # can extend the deadline for the complete final header.
        class LateHeader(Backend):
            disable_nagle_algorithm = True

            def do_GET(self):
                head = b'HTTP/1.1 204 No Content\r\n'
                if self.path == '/partial':
                    self.wfile.write(b'HTTP/1.1 103 Early Hints\r\n\r\n' + head)
                    head = b''
                time.sleep(.012)
                self.wfile.write(head + b'\r\n')

        self.back.RequestHandlerClass = LateHeader
        self.group.update(response_header_timeout=5)
        with self.running():
            for path in ('/late', '/partial'):
                with self.subTest(path=path):
                    for _ in range(4):
                        self.assertEqual(self.get(path)[0].status, 504)

    def test_response_idle_deadline(self):
        class LateBody(Backend):
            disable_nagle_algorithm = True

            def do_GET(self):
                if self.path != '/body':
                    return super().do_GET()
                self.wfile.write(b'HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\na')
                self.server.release.wait(2)
                self.wfile.write(b'b')

        self.back.RequestHandlerClass = LateBody
        self.group.update(read_idle_timeout=5, access_log=True)
        with self.running():
            c = self.client()
            c.request('GET', '/body', headers={'Host': 'api.test'})
            with c.getresponse() as res:
                self.assertEqual(res.status, 200)
                self.assertEqual(res.read(1), b'a')
                time.sleep(.012)
                self.back.release.set()
                # The status was already sent. No tail or second response.
                self.assertEqual(res.read(1), b'')
            self.wait_log(b'status=504 phase=body')
            self.assertEqual(self.get('/empty')[0].status, 204)

    def test_tunnel_idle_deadline(self):
        self.full.update(websocket=True)
        self.group.update(read_idle_timeout=5, access_log=True)
        with self.running(), connect(self.front) as s, s.makefile('rb') as f:
            s.sendall(b'GET /ws HTTP/1.1\r\nHost: api.test\r\nConnection: Upgrade\r\n'
                      b'Upgrade: websocket\r\nSec-WebSocket-Version: 13\r\n'
                      b'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Protocol: demo\r\n\r\n')
            self.assertIn(b'101 Switching', f.readline())
            http.client.parse_headers(f)
            self.assertEqual(f.read(4), b'\x81\x02hi')
            time.sleep(.012)
            # Either the sweep or this client frame can notice expiry first.
            with contextlib.suppress(ConnectionError):
                s.sendall(b'\x81\x82\x00\x00\x00\x00ok')
                self.assertEqual(f.read(4), b'')
            self.wait_log(b'status=504 phase=websocket')
            self.assertEqual(self.get('/empty')[0].status, 204)

    def test_timeouts(self):
        self.group.update(max_connections=1, max_waiting=1, queue_timeout=100,
                          response_header_timeout=650)
        with self.running():
            a = self.client()
            a.request('GET', '/wait', headers={'Host': 'api.test'})
            self.assertTrue(self.back.entered.wait(2))
            self.assertEqual(self.get('/busy')[0].status, 503)
            self.assertEqual(a.getresponse().status, 504)
            self.back.release.set()
            self.assertEqual(self.get('/ok')[0].status, 200)

    def test_many_chunks(self):
        with self.running(), connect(self.front) as s:
            self.assertEqual(self.get('/small-chunks')[1], SMALL_BODY)
            # Terminating chunk, trailer and pipelined request share one write.
            s.sendall(b'POST /post HTTP/1.1\r\nHost: api.test\r\nTransfer-Encoding: chunked\r\n\r\n'
                      + SMALL_CHUNKS[:-2] + b'X-Extra: end\r\n\r\n'
                      b'GET /local.txt HTTP/1.1\r\nHost: www.test\r\nConnection: close\r\n\r\n')
            with s.makefile('rb') as data:
                packet = data.read()
            self.assertEqual(packet.count(b'HTTP/1.1 200'), 2)
            self.assertIn(b'\r\n\r\n' + SMALL_BODY + b'HTTP/1.1 200', packet)
            self.assertTrue(packet.endswith(b'local'))

    def use_https_frontend(self):
        secure = port()
        while secure == self.front:
            secure = port()
        shutil.copytree(Path(__file__).resolve().parents[1]/'release/tls', self.root/'tls')
        self.s['host_default'].update(tls_cert='tls/xtps_cert.pem', tls_key='tls/xtps_key.pem')
        self.s.update(tls=True, ip_tls='127.0.0.1', port_tls=secure)
        return secure

    def small_upload_window(self):
        limit = 4096
        secure = self.use_https_frontend()
        self.s.update(recv_limit=limit, header_limit=limit, body_timeout=0, idle_timeout=0)
        self.full.update(stream_request=True, body_limit=65536)
        return secure

    def test_queued_upload_window(self):
        secure = self.small_upload_window()
        limit = self.s['recv_limit']
        self.group.update(max_connections=1, max_waiting=1, queue_timeout=3000)
        tls = ssl._create_unverified_context()
        data = bytes(range(256)) * 32
        prefix = b'POST /post HTTP/1.1\r\nHost: api.test\r\nExpect: 100-continue\r\n'
        requests = [b'Content-Length: 8192\r\n\r\n' + data,
                    b'Transfer-Encoding: chunked\r\n\r\n2000\r\n' + data + b'\r\n0\r\n\r\n']
        for packed in (False, True):
            for budget in (16384, limit):
                self.cfg['engine'].update(workers=1, http_body_limit=budget)
                with self.subTest(packed=packed, budget=budget), self.running(packed=packed):
                    for wire in requests:
                        self.back.entered.clear()
                        self.back.release.clear()
                        first = self.client()
                        first.request('GET', '/wait', headers={'Host': 'api.test'})
                        self.assertTrue(self.back.entered.wait(2))
                        with connect(secure) as raw, tls.wrap_socket(raw, server_hostname='localhost') as s, \
                                s.makefile('rb') as r:
                            try:
                                # One TLS record can carry more than the HTTP receive window.
                                s.sendall(prefix + wire)
                                self.assertIn(b'100 Continue', r.readline())
                                self.assertEqual(r.readline(), b'\r\n')
                                if budget == limit:
                                    # Admission precedes queueing. No second body byte fits.
                                    with connect(self.front) as extra, extra.makefile('rb') as reply:
                                        extra.sendall(prefix + b'Content-Length: 1\r\n\r\n')
                                        self.assertIn(b'503 ', reply.readline())
                            finally:
                                self.back.release.set()
                                first.getresponse().read()
                                first.close()
                            self.assertIn(b'200 OK', r.readline())
                            self.assertEqual(http.client.parse_headers(r)['Content-Length'], str(len(data)))
                            self.assertEqual(r.read(len(data)), data)

    def test_streaming_trailer_window(self):
        class Receiving(Backend):
            def do_POST(self):
                self.server.entered.set()
                super().do_POST()

        self.back.RequestHandlerClass = Receiving
        secure = self.small_upload_window()
        limit = self.s['recv_limit']
        self.cfg['engine'].update(workers=1, http_body_limit=16384)
        self.group.update(max_connections=1, max_waiting=1, write_idle_timeout=15000, access_log=True)
        prefix = (b'POST /post HTTP/1.1\r\nHost: api.test\r\nExpect: 100-continue\r\n'
                  b'Transfer-Encoding: chunked\r\n\r\n1\r\nx\r\n0\r\n')
        field = b'X-End: '
        field += b'a' * (limit - len(field) - 4)
        tls = ssl._create_unverified_context()
        for packed in (False, True):
            with self.running(packed=packed):
                for endpoint in (self.front, secure):
                    for tail in (b'\r\n\r\n', b'bbbb', b'b\r\n\r\n'):
                        with contextlib.ExitStack() as stack:
                            s = stack.enter_context(connect(endpoint))
                            if endpoint == secure:
                                s = stack.enter_context(tls.wrap_socket(s, server_hostname='localhost'))
                            r = stack.enter_context(s.makefile('rb'))
                            self.back.entered.clear()
                            s.sendall(prefix)
                            self.assertIn(b'100 Continue', r.readline())
                            self.assertTrue(self.back.entered.wait(2))
                            self.assertEqual(r.readline(), b'\r\n')
                            if tail == b'\r\n\r\n':
                                # The final LF fills the window. Leave the next request untouched.
                                s.sendall(field + tail[:-1])
                                s.sendall(b'\nGET /empty HTTP/1.1\r\nHost: api.test\r\n\r\n')
                                self.assertIn(b'200 OK', r.readline())
                                self.assertEqual(http.client.parse_headers(r)['Content-Length'], '1')
                                self.assertEqual(r.read(1), b'x')
                                self.assertIn(b'204 ', r.readline())
                                http.client.parse_headers(r)
                            else:
                                s.sendall(field + tail)
                                try:
                                    self.assertIn(b'400 ', r.readline())
                                except ConnectionResetError:
                                    # TCP can reset on close with an extra byte still in the kernel.
                                    self.assertEqual((endpoint, tail), (self.front, b'b\r\n\r\n'))
                                # A second chunked upload needs the full budget and only link.
                                self.assertEqual(self.get('/post', method='POST', body=iter([b'ok']))[1], b'ok')
            self.assertEqual((self.root/'xs.log').read_bytes().count(b' status=400 '), 4)

    def test_trailer_progress(self):
        # A partial trailer stays in the input buffer until its final empty
        # line. Each new byte is real progress even when none can be consumed.
        def finish_field(sock):
            for _ in range(12):
                time.sleep(.1)
                sock.sendall(b'a')
            sock.sendall(b'\r\n\r\n')

        class SlowTrailer(Backend):
            disable_nagle_algorithm = True

            def do_GET(self):
                if self.path != '/slow':
                    return super().do_GET()
                self.wfile.write(b'HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n'
                                 b'2\r\nok\r\n0\r\nX-Trace: ')
                finish_field(self.connection)

        self.back.RequestHandlerClass = SlowTrailer
        self.cfg['engine']['workers'] = 1
        self.group.update(read_idle_timeout=800, write_idle_timeout=800, max_connections=1)
        self.full['stream_request'] = True
        with self.running(), connect(self.front) as s, s.makefile('rb') as r:
            s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            s.sendall(b'GET /slow HTTP/1.1\r\nHost: api.test\r\n\r\n')
            self.assertIn(b'200 OK', r.readline())
            self.assertEqual(http.client.parse_headers(r)['Transfer-Encoding'], 'chunked')
            self.assertEqual(r.read(12), b'2\r\nok\r\n0\r\n\r\n')
            s.sendall(b'POST /post HTTP/1.1\r\nHost: api.test\r\nTransfer-Encoding: chunked\r\n\r\n'
                      b'2\r\nok\r\n0\r\nX-Trace: ')
            finish_field(s)
            s.sendall(b'GET /empty HTTP/1.1\r\nHost: api.test\r\n\r\n')
            self.assertIn(b'200 OK', r.readline())
            self.assertEqual(http.client.parse_headers(r)['Content-Length'], '2')
            self.assertEqual(r.read(2), b'ok')
            self.assertIn(b'204 ', r.readline())

    def test_trailer_storage(self):
        def fields(count):
            return b''.join(b'X-End-%d: yes\r\n' % i for i in range(count))

        class Trailers(Backend):
            def do_GET(self):
                if self.path not in ('/eight', '/nine'):
                    return super().do_GET()
                self.wfile.write(b'HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n'
                                 b'2\r\nok\r\n0\r\n' + fields(8 if self.path == '/eight' else 9) + b'\r\n')

        self.back.RequestHandlerClass = Trailers
        self.cfg['engine']['workers'] = 1
        self.route.update(stream_request=True)
        with self.running():
            c = self.client()
            for _ in range(3):
                self.assertEqual(self.get('/eight', c)[1], b'ok')
                self.assertEqual(self.get('/empty', c)[0].status, 204)
            with self.assertRaises(http.client.IncompleteRead):
                self.get('/nine', c)
            for path, host in [(b'/post', b'api.test'), (b'/api/post', b'www.test')]:
                prefix = (b'POST ' + path + b' HTTP/1.1\r\nHost: ' + host +
                          b'\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nok\r\n0\r\n')
                with connect(self.front) as s, s.makefile('rb') as r:
                    s.sendall(prefix + fields(8) + b'\r\nGET /empty HTTP/1.1\r\nHost: api.test\r\n\r\n')
                    self.assertIn(b'200 OK', r.readline())
                    self.assertEqual(http.client.parse_headers(r)['Content-Length'], '2')
                    self.assertEqual(r.read(2), b'ok')
                    self.assertIn(b'204 No Content', r.readline())
                    http.client.parse_headers(r)
                    s.sendall(prefix + fields(9) + b'\r\n')
                    self.assertIn(b'400 ', r.readline())

    def test_pipeline(self):
        with self.running(), connect(self.front) as s:
            s.sendall(b'GET /chunks HTTP/1.1\r\nHost: api.test\r\n\r\n'
                      b'GET /local.txt HTTP/1.1\r\nHost: www.test\r\nConnection: close\r\n\r\n')
            data = s.makefile('rb')
            with data:
                packet = data.read()
            self.assertEqual(packet.count(b'HTTP/1.1 200'), 2)
            self.assertTrue(packet.endswith(b'local'))
            self.assertEqual(self.get('/large')[1], bytes(range(256))*8192)
            self.assertEqual(self.get('/eof')[1], b'bye')

    def test_proxy_after_pipeline_yield(self):
        # Switch hosts at the 32-request yield boundary, then resume the script.
        from test_guard import SCRIPT
        from test_http_limits import connect as http_connect, response
        secure = self.use_https_frontend()
        self.s['host_default']['devfile'] = 'app.c'
        (self.root/'app.c').write_text(SCRIPT, encoding='utf8')
        ready = b'GET /ready HTTP/1.1\r\nHost: www.test\r\n'
        pipeline = ((ready + b'\r\n') * 32 + b'GET /empty HTTP/1.1\r\nHost: api.test\r\n\r\n'
                    + ready + b'Connection: close\r\n\r\n')
        for packed in (False, True):
            with self.subTest(packed=packed), self.running(packed=packed):
                for target, tls in ((self.front, False), (secure, True)):
                    with self.subTest(tls=tls), http_connect(target, tls) as s, s.makefile('rb') as reader:
                        s.sendall(pipeline)
                        for _ in range(32):
                            response(reader, expected=b'ready')
                        self.assertIn(b'204 No Content', reader.readline())
                        http.client.parse_headers(reader)
                        response(reader, expected=b'ready')
                        self.assertEqual(reader.read(1), b'')

    def test_downstream_drain_reuse(self):
        # Resume a large proxy response, then reuse the same stream for a
        # different host and a second proxy request after the write queue drains.
        secure = self.use_https_frontend()
        for packed in (False, True):
            with self.subTest(packed=packed), self.running(packed=packed):
                for c in (http.client.HTTPConnection('127.0.0.1', self.front, timeout=8),
                          http.client.HTTPSConnection('127.0.0.1', secure, timeout=8,
                                                      context=ssl._create_unverified_context())):
                    with contextlib.closing(c):
                        c.connect()
                        stream = c.sock
                        stream.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
                        c.request('GET', '/large', headers={'Host': 'api.test'})
                        with c.getresponse() as response:
                            self.assertEqual(response.status, 200)
                            self.assertTrue(response.read() == bytes(range(256))*8192)
                        self.assertEqual(self.get('/local.txt', c, 'www.test')[1], b'local')
                        self.assertEqual(self.get('/chunks', c)[1], b'abcde')
                        self.assertIs(c.sock, stream)

    def use_https_backend(self, *, defer_handshake=False):
        from test_guard import make_test_ca
        if not make_test_ca(self.root):
            self.skipTest('openssl missing')
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(self.root/'server.pem', self.root/'server.key')
        self.back = self.stack.enter_context(backend(context, defer_handshake=defer_handshake))
        self.group.update(endpoints=[f'https://127.0.0.1:{self.back.server_port}'],
                          ca='ca.pem', tls_name='localhost')

    def test_tls(self):
        self.use_https_backend()
        self.s.update(tls=True, ip_tls='127.0.0.1', port_tls=port())
        self.s['host_default'].update(tls_cert='server.pem', tls_key='server.key')
        with self.running():
            ctx = ssl.create_default_context(cafile=str(self.root/'ca.pem'))
            with contextlib.closing(http.client.HTTPSConnection('localhost', self.s['port_tls'],
                                                               context=ctx, timeout=5)) as c:
                r, data = self.get('/api', c, 'localhost')
                self.assertEqual(r.status, 200, (self.root/'xs.log').read_text(errors='replace'))
                self.assertEqual(json.loads(data)[2]['X-Forwarded-Proto'], 'https')
            self.assertEqual(self.get('/large')[1], bytes(range(256))*8192)
        self.group.update(tls_name='wrong.example')
        with self.running():
            self.assertEqual(self.get('/')[0].status, 502)

    def test_request_options(self):
        self.full.update(websocket=True)
        with self.running():
            for fields, status in [(b'Upgrade: websocket', 400),
                                   (b'Expect: other', 417),
                                   (b'Expect: 100-continue\r\neXPeCt: 100-Continue', 417),
                                   (b'Upgrade: websocket\r\nExpect: other', 417)]:
                with self.subTest(fields=fields), connect(self.front) as s:
                    s.sendall(b'GET / HTTP/1.1\r\nHost: api.test\r\n' + fields + b'\r\n\r\n')
                    with s.makefile('rb') as reader:
                        self.assertEqual(int(reader.readline().split()[1]), status)

    def test_framing(self):
        with self.running():
            c = self.client()
            for path, size in [('/head', '999'), ('/head-max', '18446744073709551615')]:
                r, body = self.get(path, c, method='HEAD')
                self.assertEqual((r.status, r.headers.get('Content-Length'), body), (200, size, b''))
            self.assertEqual(self.get('/empty', c)[0].status, 204)
            self.assertEqual(self.get('/fragment', c)[1], b'abc')
            with self.assertRaises(http.client.IncompleteRead):
                self.get('/broken', c)
            self.assertEqual(self.get('/chunks')[1], b'abcde')
            for fields in [b'Content-Length: 1\r\nTransfer-Encoding: chunked',
                           b'Content-Length: 2\r\nContent-Length: 4', b'Connection: Host']:
                with connect(self.front) as s:
                    s.sendall(b'POST /post HTTP/1.1\r\nHost: api.test\r\n'+fields+b'\r\n\r\n0\r\n\r\n')
                    self.assertIn(b'400', s.recv(128))

    def test_packed(self):
        with self.running(packed=True):
            self.assertEqual(self.get('/local.txt', host='www.test')[1], b'local')
            self.assertEqual(self.get('/chunks')[1], b'abcde')

    def test_isolation(self):
        del self.s['host_default']['path']
        self.route['prefix'] = '/py'
        self.s['host_default']['proxy_routes'].append({'exact': '/py/only', 'upstream': 'alt'})
        with backend() as other:
            self.s['upstreams']['alt'] = {'endpoints': [f'http://127.0.0.1:{other.server_port}']}
            with self.running(packed=True):
                self.assertEqual(self.get('/private.txt', host='www.test')[0].status, 404)
                self.assertEqual(self.get('/web/local.txt', host='www.test')[0].status, 404)
                self.assertEqual(json.loads(self.get('/py/only', host='www.test')[1])[-1], other.server_port)
                self.assertEqual(json.loads(self.get('/py/only/more', host='www.test')[1])[-1],
                                 self.back.server_port)

    def test_pressure(self):
        self.group.update(max_connections=6, max_idle_per_worker=3, queue_timeout=2500)
        def exercise(i):
            with contextlib.closing(http.client.HTTPConnection('127.0.0.1', self.front, timeout=6)) as c:
                for j in range(12):
                    path = f'/client/{i}/{j}'
                    r, b = self.get(path, c)
                    self.assertEqual(r.status, 200)
                    self.assertEqual(json.loads(b)[0], path)
        with self.running(), concurrent.futures.ThreadPoolExecutor(12) as pool:
            list(pool.map(exercise, range(24)))

    def test_access_log(self):
        self.group['access_log'] = True
        with self.running():
            self.assertEqual(self.get('/ok?secret=private', Cookie='private')[0].status, 200)
        log = (self.root/'xs.log').read_bytes()
        self.assertIn(b'proxy group=python', log)
        self.assertIn(b'status=200 phase=complete', log)
        self.assertIn(b'queue_p99_le_ms=', log)
        self.assertNotIn(b'private', log)

    def test_access_log_backpressure(self):
        self.cfg['engine']['workers'] = 1
        self.group['access_log'] = True
        # Deliberately leave stderr unread past pipe + queue capacity.
        for resume in (True, False):
            output = []
            with self.running(stderr=subprocess.PIPE) as p:
                self.addCleanup(p.stderr.close)
                with contextlib.closing(self.client()) as c:
                    for _ in range(640):
                        self.assertEqual(self.get('/chunks', c)[0].status, 200)
                    self.assertEqual(self.get('/local.txt', c, 'www.test')[1], b'local')
                    if resume:
                        reader = threading.Thread(target=lambda: output.append(p.stderr.read()), daemon=True)
                        reader.start()
            if resume:
                reader.join(3)
                self.assertTrue(output)
                self.assertIn(b'log backlog dropped=', output[0])

    def test_dns(self):
        self.group.update(endpoints=[f'http://localhost:{self.back.server_port}'], dns_refresh=1000)
        with self.running():
            self.assertEqual(json.loads(self.get('/ok')[1])[-1], self.back.server_port)
            time.sleep(1.1)
            self.assertEqual(json.loads(self.get('/new')[1])[-1], self.back.server_port)
        self.group.update(endpoints=[f'http://localhost:{self.front}'])
        with self.running():
            self.assertEqual(self.get('/loop')[0].status, 502)

    def test_balance(self):
        with backend() as other:
            self.group['endpoints'].append(f'http://127.0.0.1:{other.server_port}')
            with self.running():
                c = self.client()
                peers = [json.loads(self.get('/ok', c)[1])[-1] for _ in range(6)]
                self.assertEqual(peers, [self.back.server_port, other.server_port]*3)

    def test_queue_cooldown(self):
        # Both waiters chose their peers before the first upstream failed.
        # The request already sent to that upstream must never be replayed.
        dropped = []

        class Offline(Backend):
            def do_GET(self):
                dropped.append(self.path)
                if self.path == '/hold':
                    self.server.entered.set()
                    self.server.release.wait(5)
                self.close_connection = True

        self.cfg['engine']['workers'] = 1
        self.group.update(max_connections=1, max_waiting=2, queue_timeout=3000,
                          failure_timeout=60000, retry_connect=False)
        self.back.RequestHandlerClass = Offline
        with backend() as other:
            self.group['endpoints'].append(f'http://127.0.0.1:{other.server_port}')
            for both in (False, True):
                dropped.clear()
                self.back.entered.clear()
                self.back.release.clear()
                other.RequestHandlerClass = Offline if both else Backend
                with self.subTest(both=both), self.running(packed=both):
                    first = self.client()
                    first.request('GET', '/hold', headers={'Host': 'api.test'})
                    self.assertTrue(self.back.entered.wait(2))
                    queued = [self.client(), self.client()]
                    for i, c in enumerate(queued):
                        c.request('GET', f'/item/{i}', headers={'Host': 'api.test'})
                        self.assertEqual(self.get('/local.txt', host='www.test')[1], b'local')
                    self.assertEqual(self.get('/excess')[0].status, 503)
                    self.back.release.set()
                    with first.getresponse() as res:
                        self.assertEqual(res.status, 502)
                    for i, c in enumerate(queued):
                        with c.getresponse() as res:
                            if both:
                                self.assertEqual(res.status, 502 if i == 0 else 503)
                            else:
                                self.assertEqual(res.status, 200)
                                path, _, _, peer = json.loads(res.read())
                                self.assertEqual((path, peer), (f'/item/{i}', other.server_port))
                    self.assertEqual(dropped, ['/hold', '/item/0'] if both else ['/hold'])

    def test_failover(self):
        failed = port()
        self.group['endpoints'].insert(0, f'http://127.0.0.1:{failed}')
        self.group.update(failure_timeout=400, retry_connect=True, connect_timeout=250)
        with self.running():
            self.assertEqual(json.loads(self.get('/ok')[1])[-1], self.back.server_port)
            with backend(listen=failed):
                self.assertEqual(json.loads(self.get('/ok')[1])[-1], self.back.server_port)
                time.sleep(.5)
                self.assertEqual(json.loads(self.get('/ok')[1])[-1], failed)
        with self.running():
            self.assertIn(self.get('/post', method='POST', body=b'x')[0].status, (502, 504))
            self.assertEqual(self.get('/ok')[0].status, 200)

    @staticmethod
    def reset_on_close(s):
        fmt = 'HH' if os.name == 'nt' else 'ii'
        s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack(fmt, 1, 0))

    def reset_client(self, path):
        s = connect(self.front)
        self.reset_on_close(s)
        s.sendall(f'GET {path} HTTP/1.1\r\nHost: api.test\r\n\r\n'.encode())
        return s

    def wait_log(self, marker, timeout=2):
        deadline = time.monotonic() + timeout
        path = self.root/'xs.log'
        while marker not in path.read_bytes():
            if time.monotonic() >= deadline:
                self.fail(path.read_text(errors='replace')[-1200:])
            time.sleep(.01)

    def test_waiting_reset(self):
        self.cfg['engine']['workers'] = 1
        self.group.update(max_connections=1, max_waiting=1, queue_timeout=2400, access_log=True)
        with self.running():
            first = self.client()
            first.request('GET', '/wait', headers={'Host': 'api.test'})
            self.assertTrue(self.back.entered.wait(1))
            with self.reset_client('/gone'):
                self.assertEqual(self.get('/excess')[0].status, 503)
            # The queue slot must be refunded before /wait responds or times out.
            self.wait_log(b'status=499 phase=cancel', 1)
            # A clean half-close, in contrast, still expects a complete response.
            live = self.client()
            live.request('GET', '/live', headers={'Host': 'api.test'})
            live.sock.shutdown(socket.SHUT_WR)
            self.assertEqual(self.get('/full-again')[0].status, 503)
            self.back.release.set()
            first.getresponse().read()
            res = live.getresponse()
            self.assertEqual(res.status, 200)
            self.assertEqual(json.loads(res.read())[0], '/live')

    def test_buffered_waiting_reset(self):
        data = b'x' * 32768
        self.exercise_upload_waiting_reset(65536, [
            (b'Content-Length: 32768', data),
            (b'Transfer-Encoding: chunked', b'8000\r\n' + data + b'\r\n0\r\nX-T: end\r\n\r\n')])

    def test_stream_waiting_eof(self):
        self.full.update(stream_request=True, body_limit=16384)
        self.cfg['engine'].update(workers=1, http_body_limit=16384)
        self.group.update(max_connections=1, max_waiting=1, queue_timeout=2400)
        prefix = b'POST /post HTTP/1.1\r\nHost: api.test\r\nExpect: 100-continue\r\n'
        fixed = b'Content-Length: 16384\r\n\r\n'
        chunked = b'Transfer-Encoding: chunked\r\n\r\n'
        for packed in (False, True):
            self.back.entered.clear()
            self.back.release.clear()
            with self.subTest(packed=packed), self.running(packed=packed):
                first = self.client()
                first.request('GET', '/wait', headers={'Host': 'api.test'})
                self.assertTrue(self.back.entered.wait(1))
                try:
                    # Each upload needs the full body budget and the only queue slot.
                    # EOF before the last byte must release both while /wait is busy.
                    for body, status in ((fixed, 400), (fixed + b'part', 400),
                                         (chunked + b'8\r\npart', 400),
                                         (chunked + b'1\r\nx\r\n0\r\nX-T: end\r\n', 400),
                                         (chunked + b'4001\r\n', 413)):
                        with connect(self.front) as s, s.makefile('rb') as r:
                            s.sendall(prefix + body)
                            self.assertIn(b'100 Continue', r.readline())
                            self.assertEqual(r.readline(), b'\r\n')
                            self.assertEqual(self.get('/excess')[0].status, 503)
                            s.settimeout(1)
                            s.shutdown(socket.SHUT_WR)
                            self.assertEqual(int(r.readline().split()[1]), status)
                    # A complete, half-closed upload must still wait and be sent intact.
                    with connect(self.front) as s, s.makefile('rb') as r:
                        s.sendall(prefix + chunked + b'2\r\nok\r\n0\r\nX-T: end\r\n\r\n')
                        self.assertIn(b'100 Continue', r.readline())
                        self.assertEqual(r.readline(), b'\r\n')
                        s.shutdown(socket.SHUT_WR)
                        self.assertEqual(self.get('/excess')[0].status, 503)
                        self.back.release.set()
                        first.getresponse().read()
                        self.assertIn(b'200 OK', r.readline())
                        self.assertEqual(http.client.parse_headers(r)['Content-Length'], '2')
                        self.assertEqual(r.read(2), b'ok')
                finally:
                    self.back.release.set()

    def test_stream_waiting_reset(self):
        self.full.update(stream_request=True)
        self.exercise_upload_waiting_reset(16384, [
            (b'Content-Length: 32768', b''),
            (b'Content-Length: 32768', b'partial'),
            (b'Transfer-Encoding: chunked', b'8000\r\npartial'),
            (b'Content-Length: 8', b'complete'),
            (b'Content-Length: 32768', b'x' * 20480)])

    def exercise_upload_waiting_reset(self, budget, cases):
        # Confirm the only queue slot is taken before disconnecting.
        # Neither the upstream nor the body budget can be borrowed twice.
        tls_port = port()
        while tls_port == self.front:
            tls_port = port()
        self.s.update(tls=True, ip_tls='127.0.0.1', port_tls=tls_port)
        tls = Path(__file__).resolve().parents[1]/'release'/'tls'
        self.s['host_default'].update(tls_cert=str(tls/'xtps_cert.pem'), tls_key=str(tls/'xtps_key.pem'))
        self.cfg['engine'].update(workers=1, http_body_limit=budget)
        self.group.update(max_connections=1, max_waiting=1, queue_timeout=2400, access_log=True)
        with self.running():
            first = self.client()
            first.request('GET', '/wait', headers={'Host': 'api.test'})
            self.assertTrue(self.back.entered.wait(1))
            cancelled = 0
            for secure in (False, True):
                for framing, payload in cases:
                    with contextlib.ExitStack() as stack:
                        s = stack.enter_context(connect(tls_port if secure else self.front))
                        if secure:
                            ctx = ssl._create_unverified_context()
                            s = stack.enter_context(ctx.wrap_socket(s, server_hostname='localhost'))
                        self.reset_on_close(s)
                        s.sendall(b'POST /post HTTP/1.1\r\nHost: api.test\r\nExpect: 100-continue\r\n'
                                  + framing + b'\r\n\r\n' + payload)
                        with s.makefile('rb') as r:
                            self.assertIn(b'100 Continue', r.readline())
                            self.assertEqual(r.readline(), b'\r\n')
                        self.assertEqual(self.get('/excess')[0].status, 503)
                    cancelled += 1
                    deadline = time.monotonic() + 1
                    while (self.root/'xs.log').read_bytes().count(b'status=499 phase=cancel') < cancelled:
                        if time.monotonic() >= deadline:
                            self.fail(f'queue not refunded after reset {secure=} {framing=}')
                        time.sleep(.01)
            data = bytes(range(256)) * 256
            if self.full.get('stream_request'):
                # Wait for the server to acknowledge the head before probing
                # the queue. The rest of this live upload exceeds one window.
                with connect(self.front) as live, live.makefile('rb') as r:
                    live.sendall(b'POST /post HTTP/1.1\r\nHost: api.test\r\nExpect: 100-continue\r\n'
                                 b'Content-Length: 65536\r\n\r\n' + data)
                    self.assertIn(b'100 Continue', r.readline())
                    self.assertEqual(r.readline(), b'\r\n')
                    live.shutdown(socket.SHUT_WR)
                    self.assertEqual(self.get('/excess')[0].status, 503)
                    self.back.release.set()
                    first.getresponse().read()
                    self.assertIn(b'200 OK', r.readline())
                    self.assertEqual(http.client.parse_headers(r)['Content-Length'], str(len(data)))
                    self.assertEqual(r.read(len(data)), data)
            else:
                self.back.release.set()
                first.getresponse().read()
                self.assertEqual(self.get('/post', method='POST', body=data)[1], data)

    def test_paused_pipeline_reset(self):
        # A following request pauses reads while /wait still owns the only link.
        self.cfg['engine']['workers'] = 1
        self.group.update(max_connections=1, max_waiting=1, queue_timeout=1800, access_log=True)
        packet = (b'GET /wait HTTP/1.1\r\nHost: api.test\r\n\r\n'
                  b'GET /empty HTTP/1.1\r\nHost: api.test\r\nConnection: close\r\n\r\n')
        for reset in (False, True):
            self.back.entered.clear()
            self.back.release.clear()
            with self.subTest(reset=reset), self.running():
                try:
                    with connect(self.front) as peer:
                        if reset:
                            self.reset_on_close(peer)
                        peer.sendall(packet)
                        self.assertTrue(self.back.entered.wait(2))
                        if not reset:
                            peer.shutdown(socket.SHUT_WR)
                            # Keep the write half closed across several proxy ticks.
                            time.sleep(.2)
                            self.back.release.set()
                            with http.client.HTTPResponse(peer) as response:
                                response.begin()
                                self.assertEqual(json.loads(response.read())[0], '/wait')
                    if reset:
                        self.wait_log(b'status=499 phase=cancel', 1)
                        self.assertEqual(self.get('/empty')[0].status, 204)
                finally:
                    self.back.release.set()

    def test_paused_reset_batches(self):
        class Held(Backend):
            def do_GET(self):
                if self.path != '/hold':
                    return super().do_GET()
                self.server.entered.set()
                self.server.release.wait(12)
                self.reply(b'held')

        # More than two poll batches, with live requests around the boundaries.
        count = 69
        live = {0, 31, 32, 64, 68}
        self.back.RequestHandlerClass = Held
        self.cfg['engine']['workers'] = 1
        self.group.update(max_connections=1, max_waiting=count, queue_timeout=10000, access_log=True)
        with self.running(), contextlib.ExitStack() as clients:
            held = clients.enter_context(contextlib.closing(self.client()))
            held.request('GET', '/hold', headers={'Host': 'api.test'})
            self.assertTrue(self.back.entered.wait(2))
            try:
                readers = {}
                with contextlib.ExitStack() as dropped:
                    for i in range(count):
                        stack = clients if i in live else dropped
                        peer = stack.enter_context(connect(self.front))
                        if i not in live:
                            self.reset_on_close(peer)
                        peer.sendall(b'POST /post HTTP/1.1\r\nHost: api.test\r\nExpect: 100-continue\r\n'
                                     b'Content-Length: 1\r\n\r\n' + bytes([i]) +
                                     b'GET /empty HTTP/1.1\r\nHost: api.test\r\nConnection: close\r\n\r\n')
                        r = stack.enter_context(peer.makefile('rb'))
                        self.assertIn(b'100 Continue', r.readline())
                        self.assertEqual(r.readline(), b'\r\n')
                        if i in live:
                            readers[i] = r
                            peer.shutdown(socket.SHUT_WR)
                    self.assertEqual(self.get('/excess')[0].status, 503)
                deadline = time.monotonic() + 3
                while (self.root/'xs.log').read_bytes().count(b'status=499 phase=cancel') < count - len(live):
                    if time.monotonic() >= deadline:
                        self.fail('paused requests still occupy the queue after reset')
                    time.sleep(.02)
            finally:
                self.back.release.set()
            self.assertEqual(held.getresponse().read(), b'held')
            for i, r in readers.items():
                self.assertIn(b'200 OK', r.readline())
                self.assertEqual(http.client.parse_headers(r)['Content-Length'], '1')
                self.assertEqual(r.read(1), bytes([i]))
                self.assertIn(b'204 No Content', r.readline())

    def test_client_reset(self):
        self.group.update(max_connections=1, queue_timeout=1000)
        with self.running():
            with self.reset_client('/wait'):
                self.assertTrue(self.back.entered.wait(1))
            # The only slot must be available before the backend is released.
            self.assertEqual(self.get('/chunks')[1], b'abcde')
            self.back.release.set()
            for _ in range(8):
                with self.reset_client('/large') as c, c.makefile('rb') as f:
                    self.assertIn(b'200', f.readline())
            self.assertEqual(self.get('/chunks')[1], b'abcde')

    def test_simultaneous_reset(self):
        # Fill every slot on each pass. Leaking even one will strand the next
        # pass's last request while its three neighbours still hold theirs.
        capacity = 4
        with socket.socket() as listener, concurrent.futures.ThreadPoolExecutor(1) as pool:
            listener.bind(('127.0.0.1', 0))
            listener.listen()
            listener.settimeout(3)
            self.group.update(endpoints=[f'http://127.0.0.1:{listener.getsockname()[1]}'],
                              max_connections=capacity, max_waiting=capacity, queue_timeout=1500)

            def reset(group, gate):
                gate.wait(timeout=3)
                for sock in group:
                    sock.close()

            with self.running():
                for batch in range(9):
                    with contextlib.ExitStack() as stack:
                        clients, peers = [], []
                        for i in range(capacity):
                            c = stack.enter_context(self.reset_client(f'/pending/{i}'))
                            peer = stack.enter_context(listener.accept()[0])
                            peer.settimeout(3)
                            self.reset_on_close(peer)
                            with peer.makefile('rb') as reader:
                                self.assertIn(f'/pending/{i} '.encode(), reader.readline())
                                http.client.parse_headers(reader)
                            if batch < 8 and i % 2:
                                peer.sendall(b'HTTP/1.1 200 OK\r\nContent-Length: 65536\r\n\r\npartial')
                                self.assertEqual(c.recv(1), b'H')
                            clients.append(c)
                            peers.append(peer)
                        if batch == 8:
                            for peer, client in zip(peers, clients):
                                peer.sendall(b'HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok')
                                with http.client.HTTPResponse(client) as response:
                                    response.begin()
                                    self.assertEqual((response.status, response.read()), (200, b'ok'))
                            break
                        gate = threading.Barrier(2)
                        other = pool.submit(reset, peers, gate)
                        reset(clients, gate)
                        other.result(timeout=3)

    def test_udp_start_failure(self):
        with socket.socket(type=socket.SOCK_DGRAM) as held:
            if hasattr(socket, 'SO_EXCLUSIVEADDRUSE'):
                held.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
            held.bind(('127.0.0.1', 0))
            service = {'class': 'udp', 'name': 'grams', 'ip': '127.0.0.1', 'port': held.getsockname()[1]}
            self.cfg['services'] = [service]
            service['proxy'] = {'endpoint': f'udp://127.0.0.1:{port(True)}'}
            service['proxy']['max_per_ip'] = 0
            self.reject("udp server 'grams' invalid proxy")
            del service['proxy']['max_per_ip']
            self.reject("udp server 'grams' bind failed")
            del service['proxy']
            service['devfile'] = 'udp.c'
            script = self.root/'udp.c'
            script.write_text('#include <xsbase.h>\nvoid ServiceInit(XS_HostInfo* h) {}\n', encoding='utf8')
            self.reject('requires script exporting EventDgram')
            script.write_text('#include <xsbase.h>\nvoid EventDgram(XS_HostInfo* h, xnetudp* udp, '
                              'const xnetudpmessage* msg) {}\n', encoding='utf8')
            self.reject("udp server 'grams' bind failed")

    def test_udp_reload(self):
        from test_guard import SCRIPT
        self.s['host_default'].update(devfile='app.c', devlang='c')
        (self.root/'app.c').write_text(SCRIPT, encoding='utf8')
        with contextlib.ExitStack() as stack:
            client, a, b = [stack.enter_context(socket.socket(type=socket.SOCK_DGRAM)) for _ in range(3)]
            for s in (client, a, b):
                s.bind(('127.0.0.1', 0))
                s.settimeout(1)
            p = port(True)
            opts = {'endpoint': f'udp://127.0.0.1:{a.getsockname()[1]}'}
            self.cfg['services'].append({'name': 'datagram', 'class': 'udp', 'ip': '127.0.0.1',
                                         'port': p, 'proxy': opts})
            with self.running():
                client.connect(('127.0.0.1', p))
                client.send(b'old')
                msg, old = a.recvfrom(1024)
                self.assertEqual(msg, b'old')
                opts['endpoint'] = f'udp://127.0.0.1:{b.getsockname()[1]}'
                self.save()
                self.assertEqual(self.get('/reload', host='www.test')[1], b'ready')
                b.settimeout(.05)
                for _ in range(40):
                    client.send(b'new')
                    try:
                        msg, new = b.recvfrom(1024)
                        break
                    except socket.timeout:
                        pass
                else:
                    self.fail('new UDP peer not selected')
                self.assertEqual(msg, b'new')
                a.sendto(b'stale', old)
                b.sendto(b'fresh', new)
                self.assertEqual(client.recv(1024), b'fresh')

    def test_udp_idle_boundary(self):
        # Exercise the gap between the configured deadline and the next
        # 25 ms sweep. A late reply must not extend or revive the old mapping.
        with socket.socket(type=socket.SOCK_DGRAM) as back, socket.socket(type=socket.SOCK_DGRAM) as client:
            back.bind(('127.0.0.1', 0))
            back.settimeout(1)
            client.settimeout(1)
            p = port(True)
            opts = {'endpoint': f'udp://127.0.0.1:{back.getsockname()[1]}',
                    'max_connections': 1, 'max_per_ip': 1, 'idle_timeout': 54}
            self.cfg['services'] = [{'class': 'udp', 'name': 'grams', 'ip': '127.0.0.1',
                                     'port': p, 'proxy': opts}]
            with self.running():
                client.connect(('127.0.0.1', p))
                client.send(b'start')
                _, peer = back.recvfrom(64)
                peers = {peer}
                for _ in range(5):
                    time.sleep(.058)
                    # Only one mapping is allowed. Preserve the burst across
                    # asynchronous close, without relying on OS port allocation.
                    for data in (b'first', b'next', b'end'):
                        client.send(data)
                    data, peer = back.recvfrom(64)
                    self.assertEqual(data, b'first')
                    peers.add(peer)
                    for data in (b'next', b'end'):
                        self.assertEqual(back.recvfrom(64), (data, peer))
                    back.sendto(b'live', peer)
                    self.assertEqual(client.recv(64), b'live')
                self.assertGreater(len(peers), 1)
                time.sleep(.058)
                back.sendto(b'late', peer)
                self.assertFalse(select.select([client], [], [], .12)[0], 'expired UDP reply forwarded')

    def test_udp_limits(self):
        with socket.socket(type=socket.SOCK_DGRAM) as back, socket.socket(type=socket.SOCK_DGRAM) as a:
            back.bind(('127.0.0.1', 0))
            back.settimeout(.35)
            p = port(True)
            self.cfg['services'] = [{'name': 'grams', 'class': 'udp', 'ip': '127.0.0.1', 'port': p,
                                     'proxy': {'endpoint': f'udp://127.0.0.1:{back.getsockname()[1]}',
                                               'packets_per_second': 1, 'max_datagram': 8192}}]
            with self.running():
                data = bytes(range(256))*32
                a.sendto(data, ('127.0.0.1', p))
                self.assertEqual(back.recv(9000), data)
                a.sendto(b'extra', ('127.0.0.1', p))
                with self.assertRaises(socket.timeout):
                    back.recv(9000)

    def test_udp(self):
        # Each quota must reject a third port without blocking existing mappings.
        cases = [(ip, limit, False) for ip in ('127.0.0.1', '0.0.0.0')
                 for limit in ('max_connections', 'max_per_ip')]
        for ip, limit, packed in cases + [('127.0.0.1', 'max_per_ip', True)]:
            self.cfg['engine']['workers'] = 8 if packed else 2
            with self.subTest(ip=ip, limit=limit, packed=packed), socket.socket(type=socket.SOCK_DGRAM) as back:
                back.bind(('127.0.0.1', 0))
                back.settimeout(1)
                p = port(True)
                options = {'endpoint': f'udp://127.0.0.1:{back.getsockname()[1]}',
                           limit: 2, 'idle_timeout': 300, 'max_datagram': 32}
                self.cfg['services'] = [{'name': 'udp', 'class': 'udp', 'ip': ip,
                                         'port': p, 'proxy': options}]
                with self.running(packed=packed), contextlib.ExitStack() as stack:
                    a, b, c = [stack.enter_context(socket.socket(type=socket.SOCK_DGRAM)) for _ in range(3)]
                    for s in [a, b, c]:
                        s.connect(('127.0.0.1', p))
                        s.settimeout(1)
                    a.send(b'a')
                    data, first = back.recvfrom(64)
                    self.assertEqual(data, b'a')
                    b.send(b'b')
                    data, second = back.recvfrom(64)
                    self.assertEqual(data, b'b')
                    self.assertNotEqual(first, second)
                    back.sendto(b'two', second)
                    back.sendto(b'one', first)
                    self.assertEqual(a.recv(32), b'one')
                    self.assertEqual(b.recv(32), b'two')
                    c.send(b'full')
                    a.send(b'x'*33)
                    a.send(b'next')
                    self.assertEqual(back.recvfrom(64), (b'next', first))
                    time.sleep(.42)
                    c.send(b'after')
                    data, peer = back.recvfrom(64)
                    self.assertEqual(data, b'after')
                    c.send(b'')
                    self.assertEqual(back.recvfrom(64), (b'', peer))
                    back.sendto(b'', peer)
                    self.assertEqual(c.recv(64), b'')

    def test_tcp(self):
        class Echo(socketserver.StreamRequestHandler):
            def handle(self):
                self.wfile.write(b'ready')
                data = self.rfile.read()
                self.wfile.write(data[::-1])
        with socketserver.ThreadingTCPServer(('127.0.0.1', 0), Echo) as server:
            server.daemon_threads = True
            t = threading.Thread(target=server.serve_forever, args=(.03,), daemon=True)
            t.start()
            self.cfg['services'] = [{'name': 'tcp', 'class': 'tcp', 'port': self.front, 'ip': '127.0.0.1',
                                     'proxy': {'endpoint': f'tcp://127.0.0.1:{server.server_address[1]}'}}]
            try:
                with self.running(), connect(self.front) as s, s.makefile('rb') as f:
                    self.assertEqual(f.read(5), b'ready')
                    data = bytes(range(256))*8192
                    s.sendall(data)
                    s.shutdown(socket.SHUT_WR)
                    response = f.read()
                    self.assertEqual(len(response), len(data))
                    self.assertEqual(response, data[::-1])
            finally:
                server.shutdown()
                t.join()
            self.cfg['services'][0]['devfile'] = 'bad.c'
            self.reject('cannot combine proxy')

    def test_tcp_half_close(self):
        # Backend sends FIN first. The remaining client upload must survive
        # a brief pause but cannot hold the only upstream slot forever.
        with socket.socket() as listener:
            listener.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8192)
            listener.bind(('127.0.0.1', 0))
            listener.listen()
            listener.settimeout(3)
            endpoint = f'tcp://127.0.0.1:{listener.getsockname()[1]}'
            self.cfg['services'] = [{'name': 'tcp', 'class': 'tcp', 'port': self.front, 'ip': '127.0.0.1',
                                     'idle_timeout': 600, 'proxy': {'endpoint': endpoint, 'max_connections': 1}}]
            payload = bytes(range(256)) * 512
            for resume in [True, False]:
                with self.running(), connect(self.front) as s, listener.accept()[0] as peer:
                    peer.settimeout(3)
                    peer.shutdown(socket.SHUT_WR)
                    self.assertEqual(s.recv(1), b'')
                    s.sendall(payload)
                    s.shutdown(socket.SHUT_WR)
                    if resume:
                        time.sleep(.08)
                        with peer.makefile('rb') as reader:
                            self.assertTrue(reader.read() == payload)
                        continue
                    listener.settimeout(.15)
                    deadline = time.monotonic() + 2.5
                    while True:
                        try:
                            with connect(self.front) as probe:
                                probe.sendall(b'x')
                                with listener.accept()[0] as next_peer:
                                    next_peer.settimeout(2)
                                    self.assertEqual(next_peer.recv(1), b'x')
                                    next_peer.sendall(b'y')
                                    self.assertEqual(probe.recv(1), b'y')
                            break
                        except (ConnectionError, TimeoutError):
                            if time.monotonic() >= deadline:
                                self.fail('half-closed relay still owns the upstream slot')
                            time.sleep(.03)

    def test_websocket(self):
        self.full.update(websocket=True)
        with self.running():
            for path, status in [('/bad', 502), ('/ws', 101), ('/api', 400)]:
                with connect(self.front) as s:
                    host = 'www.test' if path == '/api' else 'api.test'
                    s.sendall(f'GET {path} HTTP/1.1\r\nHost: {host}\r\n'.encode() +
                              b'Connection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\n'
                              b'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n'
                              b'Sec-WebSocket-Protocol: demo, other\r\n\r\n\x81\x82\x00\x00\x00\x00ok')
                    with s.makefile('rb') as f:
                        self.assertIn(str(status).encode(), f.readline())
                        if status == 101:
                            h = http.client.parse_headers(f)
                            self.assertEqual(h['Sec-WebSocket-Protocol'], 'demo')
                            self.assertEqual(f.read(8), b'\x81\x02hi\x81\x02ok')

    @contextlib.contextmanager
    def stalled_upload(self, s, blocks):
        def upload():
            with contextlib.suppress(OSError):
                for block in blocks:
                    s.sendall(block)

        sender = threading.Thread(target=upload, daemon=True)
        sender.start()
        try:
            yield
        finally:
            self.back.release.set()
            with contextlib.suppress(OSError):
                s.shutdown(socket.SHUT_RDWR)
            sender.join(2)
        self.assertFalse(sender.is_alive())

    def test_websocket_write_timeout(self):
        class Heartbeat(Backend):
            disable_nagle_algorithm = True

            def do_GET(self):
                if self.path != '/wait-ws':
                    return super().do_GET()
                self.close_connection = True
                self.wfile.write(b'HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\n'
                                 b'Upgrade: websocket\r\nSec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n')
                # Prove one-way traffic stays alive without a pending upload.
                for _ in range(10):
                    if self.server.release.wait(.035):
                        return
                    self.wfile.write(b'\x81\x01x')

                # Read just the first masked header, then stop consuming the
                # upload. Send a distinct batch so the client cannot count
                # earlier heartbeats or race three sleeps against the timeout.
                if self.rfile.read(8) != b'\x82\xfe\x40\x00' + bytes(4):
                    return
                while not self.server.release.wait(.035):
                    self.wfile.write(b'\x81\x01y' * 3)

        self.back.RequestHandlerClass = Heartbeat
        self.back.socket.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8192)
        self.full.update(websocket=True)
        self.group.update(max_connections=1, max_waiting=0, write_idle_timeout=250,
                          read_idle_timeout=5000, access_log=True)
        with self.running(), connect(self.front) as s, s.makefile('rb') as f:
            s.sendall(b'GET /wait-ws HTTP/1.1\r\nHost: api.test\r\nConnection: Upgrade\r\n'
                      b'Upgrade: websocket\r\nSec-WebSocket-Version: 13\r\n'
                      b'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n')
            self.assertIn(b'101 Switching', f.readline())
            http.client.parse_headers(f)
            # No pending writes yet. One-way traffic should outlive the write deadline.
            self.assertEqual(f.read(30), b'\x81\x01x' * 10)

            frames = (b'\x82\xfe\x40\x00' + i.to_bytes(4, 'big') + b'x' * 16384 for i in range(1024))
            with self.stalled_upload(s, frames):
                self.assertEqual(f.read(9), b'\x81\x01y' * 3)
                self.wait_log(b'status=504 phase=websocket')
                self.assertEqual(self.get('/ok')[0].status, 200)

    def test_rewrite(self):
        self.route.update(strip_prefix=True, rewrite_location=True, cookie_path=True,
                          cookie_domain='internal.test')
        with self.running():
            r, _ = self.get('/api/login', host='www.test')
            self.assertEqual(r.status, 302)
            self.assertEqual(r.headers['Location'], '/api/profile?q=1')
            self.assertEqual(r.headers['Set-Cookie'], 'sid=123; Path=/api/; HttpOnly')
            self.assertEqual(json.loads(self.get('/api?x=2', host='www.test')[1])[0], '/?x=2')
            self.assertEqual(json.loads(self.get('/api/a?x=2', host='www.test')[1])[0], '/a?x=2')

    def test_stalled_downstream(self):
        self.check_stalled_downstream(16 << 20, b'status=504 phase=body')

    def test_stalled_tail(self):
        # With a small receive window on Windows the final block can still be
        # queued when the backend finishes. Other kernels may absorb it all.
        self.check_stalled_downstream(128 << 10, b'[xs] proxy ', close=True)

    def test_truncated_response(self):
        payload = bytes(range(256)) * 512

        class Truncated(Backend):
            def do_GET(self):
                if self.path not in ('/short', '/chunked'):
                    return super().do_GET()
                self.close_connection = True
                if self.path == '/short':
                    header = b'Content-Length: %d\r\n\r\n' % (len(payload) + 1)
                else:
                    header = b'Transfer-Encoding: chunked\r\n\r\n%x\r\n' % (len(payload) + 1)
                self.wfile.write(b'HTTP/1.1 200 OK\r\n' + header + payload)
                self.server.entered.set()

        self.back.RequestHandlerClass = Truncated
        self.group.update(max_connections=1, max_waiting=0, write_idle_timeout=2500)
        with self.running():
            for path in ['/short', '/chunked']:
                self.back.entered.clear()
                with socket.socket() as s:
                    s.settimeout(4)
                    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8192)
                    s.connect(('127.0.0.1', self.front))
                    s.sendall(f'GET {path} HTTP/1.1\r\nHost: api.test\r\n\r\n'.encode())
                    s.shutdown(socket.SHUT_WR)
                    self.assertTrue(self.back.entered.wait(2))
                    with http.client.HTTPResponse(s) as r:
                        r.begin()
                        self.assertEqual(r.status, 200)
                        with self.assertRaises(http.client.IncompleteRead) as caught:
                            r.read()
                        self.assertTrue(caught.exception.partial == payload)
                self.assertEqual(self.get('/ok')[0].status, 200)

    def test_stalled_truncated_tail(self):
        for mode, status in [('short', 502), ('chunked', 502), ('timeout', 504)]:
            with self.subTest(mode=mode):
                self.check_stalled_downstream(128 << 10, f'status={status} phase=body'.encode(), mode=mode)

    def check_stalled_downstream(self, size, marker, close=False, mode='complete'):
        class LargeReply(Backend):
            def do_GET(self):
                if self.path != '/huge':
                    return super().do_GET()
                self.close_connection = mode != 'complete'
                if mode == 'chunked':
                    self.wfile.write(b'HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n%x\r\n' % (size + 1))
                else:
                    length = size if mode == 'complete' else size + 1
                    self.wfile.write(b'HTTP/1.1 200 OK\r\nContent-Length: %d\r\n\r\n' % length)
                block = b'y' * 65536
                for _ in range(size // len(block)):
                    self.wfile.write(block)
                if mode == 'timeout':
                    self.server.release.wait(3)

        self.back.RequestHandlerClass = LargeReply
        self.s.update(connection_limit=1)
        self.group.update(max_connections=1, max_waiting=0, write_idle_timeout=400 if mode == 'timeout' else 250,
                          read_idle_timeout=150 if mode == 'timeout' else 5000, access_log=True)
        with self.running(), socket.socket() as s:
            s.settimeout(3)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8192)
            s.connect(('127.0.0.1', self.front))
            header = b'Connection: close\r\n' if close else b''
            s.sendall(b'GET /huge HTTP/1.1\r\nHost: api.test\r\n' + header + b'\r\n')
            self.assertEqual(s.recv(1), b'H')
            self.wait_log(marker)
            # Keep the slow socket open. The close callback must return the only slot.
            deadline = time.monotonic() + 1
            while True:
                try:
                    with contextlib.closing(self.client()) as c:
                        self.assertEqual(self.get('/ok', c)[0].status, 200)
                    break
                except ConnectionError:
                    if time.monotonic() >= deadline:
                        self.fail('slow reader still owns the only client slot')
                    time.sleep(.025)

    def test_streaming(self):
        self.full.update(stream_request=True, body_limit=3000000)
        with self.running():
            payload = bytes(range(256))*8192
            for b in [payload, iter([payload[:3], payload[3:]])]:
                self.assertEqual(self.get('/post', method='POST', body=b)[1], payload)
            with connect(self.front) as s:
                s.sendall(b'POST /reject HTTP/1.1\r\nHost: api.test\r\nExpect: 100-continue\r\n'
                          b'Content-Length: 2600000\r\n\r\n')
                with s.makefile('rb') as f:
                    self.assertIn(b'100 Continue', f.readline())
                    self.assertEqual(f.readline(), b'\r\n')
                    self.assertIn(b'413 Rejected', f.readline())
            with connect(self.front) as s:
                s.sendall(b'POST /post HTTP/1.1\r\nHost: api.test\r\nExpect: 100-continue\r\n'
                          b'Content-Length: 3000001\r\n\r\n')
                self.assertIn(b'413', s.recv(100))

    def test_upload_resume(self):
        def send_blocks(s, data):
            for offset in range(0, len(data), 32768):
                s.sendall(data[offset:offset + 32768])

        class PauseUpload(Backend):
            def do_POST(self):
                if self.rfile.peek(1):
                    self.server.entered.set()
                    self.server.release.wait(3)
                super().do_POST()

        self.back.RequestHandlerClass = PauseUpload
        self.back.socket.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
        payload = bytes(range(256)) * 32768
        self.full.update(stream_request=True, body_limit=len(payload))
        self.cfg['engine'].update(http_body_limit=16384)
        self.group.update(write_idle_timeout=3000)
        with self.running(), concurrent.futures.ThreadPoolExecutor(1) as pool:
            for chunked in [False, True]:
                self.back.entered.clear()
                self.back.release.clear()
                with connect(self.front) as s, s.makefile('rb') as f:
                    s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 65536)
                    framing = b'Transfer-Encoding: chunked' if chunked else b'Content-Length: %d' % len(payload)
                    s.sendall(b'POST /post HTTP/1.1\r\nHost: api.test\r\n' + framing + b'\r\n\r\n')
                    prefix = b'400\r\n' + payload[:1024] + b'\r\n' if chunked else payload[:1024]
                    s.sendall(prefix)
                    self.assertTrue(self.back.entered.wait(2), 'first bytes were buffered')
                    rest = payload[1024:]
                    if chunked:
                        rest = b'%x\r\n' % len(rest) + rest + b'\r\n0\r\n\r\n'
                    # A second request in the same write must survive upload backpressure.
                    sent = pool.submit(send_blocks, s, rest + b'GET /empty HTTP/1.1\r\nHost: api.test\r\n\r\n')
                    try:
                        with self.assertRaises(concurrent.futures.TimeoutError):
                            sent.result(timeout=.15)
                    finally:
                        self.back.release.set()
                    sent.result(timeout=4)
                    self.assertIn(b'200 OK', f.readline())
                    headers = http.client.parse_headers(f)
                    self.assertEqual(int(headers['Content-Length']), len(payload))
                    self.assertTrue(f.read(len(payload)) == payload, 'upload data changed')
                    self.assertIn(b'204 No Content', f.readline())

    def test_stream_body_deadline(self):
        self.cfg['engine'].update(workers=1, http_body_limit=16384)
        self.s.update(body_timeout=300)
        self.full.update(stream_request=True)
        self.group.update(max_connections=1, max_waiting=0, write_idle_timeout=2500)
        with self.running():
            for framing in (b'Content-Length: 4096\r\n\r\n',
                            b'Transfer-Encoding: chunked\r\n\r\n1000\r\n'):
                with connect(self.front) as s:
                    s.sendall(b'POST /post HTTP/1.1\r\nHost: api.test\r\n' + framing + b'a')
                    start = time.monotonic()
                    s.settimeout(.05)
                    while time.monotonic() - start < 1.5:
                        try:
                            try:
                                assert not s.recv(1), 'partial upload got a response'
                                break
                            except socket.timeout:
                                s.sendall(b'b')
                        except ConnectionError:
                            break
                    else:
                        self.fail('streaming upload extended body_timeout')
                    self.assertGreater(time.monotonic() - start, .18)
                # Return the upstream slot and the full budget before the next upload.
                payload = b'd' * 16384
                self.assertEqual(self.get('/post', method='POST', body=payload)[1], payload)

    def test_early_reply_stops_body_deadline(self):
        class EarlyReply(Backend):
            def do_POST(self):
                self.close_connection = True
                self.wfile.write(b'HTTP/1.1 413 Rejected\r\nContent-Length: 4\r\n\r\nno')
                self.server.release.wait(3)
                self.wfile.write(b'pe')

        self.back.RequestHandlerClass = EarlyReply
        self.cfg['engine'].update(workers=1, http_body_limit=16384)
        self.s.update(body_timeout=300)
        self.full.update(stream_request=True)
        self.group.update(max_connections=1, max_waiting=1, write_idle_timeout=2500)
        with self.running(), connect(self.front) as s, s.makefile('rb') as r:
            # Allow idle reuse and start the backend handler before the upload clock.
            s.sendall(b'GET /empty HTTP/1.1\r\nHost: api.test\r\n\r\n')
            self.assertIn(b'204 No Content', r.readline())
            http.client.parse_headers(r)
            s.sendall(b'POST /early HTTP/1.1\r\nHost: api.test\r\nContent-Length: 4096\r\n\r\na')
            self.assertIn(b'413 Rejected', r.readline())
            http.client.parse_headers(r)
            self.assertEqual(r.read(2), b'no')
            time.sleep(.5)
            self.back.release.set()
            self.assertEqual(r.read(2), b'pe')

    def test_early_reply_cooldown(self):
        class RejectUpload(Backend):
            def do_POST(self):
                self.close_connection = True
                body = b'nope' if self.path == '/complete' else b'no'
                self.wfile.write(b'HTTP/1.1 413 Rejected\r\nContent-Length: 4\r\n\r\n' + body)
                if self.path == '/stall':
                    self.server.release.wait(5)

            def do_GET(self):
                self.reply(b'primary')

        self.cfg['engine']['workers'] = 1
        self.full.update(stream_request=True)
        self.group.update(read_idle_timeout=150, failure_timeout=60000, access_log=True)
        self.back.RequestHandlerClass = RejectUpload
        with backend() as other:
            self.group['endpoints'].append(f'http://127.0.0.1:{other.server_port}')
            for path, code in ((b'/stall', 504), (b'/truncate', 502), (b'/complete', 413)):
                with self.subTest(path=path), self.running(packed=code == 502):
                    try:
                        with connect(self.front) as s, s.makefile('rb') as r:
                            s.sendall(b'POST ' + path + b' HTTP/1.1\r\nHost: api.test\r\n'
                                      b'Content-Length: 4096\r\n\r\na')
                            self.assertIn(b'413 Rejected', r.readline())
                            self.assertEqual(http.client.parse_headers(r)['Connection'], 'close')
                            self.assertEqual(r.read(), b'nope' if code == 413 else b'no')
                    finally:
                        self.back.release.set()
                    # Only a failed response body takes the first peer out of rotation.
                    statuses = [self.get('/empty')[0].status for _ in range(2)]
                    self.wait_log(f'peer=0 status={code} '.encode())
                    with self.subTest(check='rotation'):
                        self.assertEqual(statuses, [204, 200] if code == 413 else [204, 204])
                    phase = 'complete' if code == 413 else 'body'
                    self.assertIn(f'peer=0 status={code} phase={phase}'.encode(),
                                  (self.root/'xs.log').read_bytes())

    def test_early_reply_reset(self):
        class Reject(Backend):
            def do_POST(self):
                self.close_connection = True
                self.wfile.write(b'HTTP/1.1 413 Rejected\r\nContent-Length: 4\r\n\r\nn')
                self.server.resume.wait(4)
                self.wfile.write(b'o')
                self.server.release.wait(8)
                self.wfile.write(b'pe')

        tls_port = self.small_upload_window()
        self.cfg['engine']['workers'] = 1
        self.back.RequestHandlerClass = Reject
        self.back.resume = threading.Event()
        self.group.update(max_connections=1, max_waiting=1, queue_timeout=1500,
                          read_idle_timeout=6000, access_log=True)
        window = self.s['recv_limit']
        for secure, size in ((False, 1), (True, window), (False, window + 1), (True, 2 * window)):
            self.back.resume.clear()
            self.back.release.clear()
            with self.subTest(secure=secure, size=size), self.running(packed=secure):
                try:
                    with contextlib.ExitStack() as stack:
                        s = stack.enter_context(connect(tls_port if secure else self.front))
                        if secure:
                            ctx = ssl._create_unverified_context()
                            s = stack.enter_context(ctx.wrap_socket(s, server_hostname='localhost'))
                        self.reset_on_close(s)
                        s.sendall(b'POST /early HTTP/1.1\r\nHost: api.test\r\nContent-Length: 32768\r\n\r\na')
                        with s.makefile('rb') as r:
                            self.assertIn(b'413 Rejected', r.readline())
                            self.assertEqual(http.client.parse_headers(r)['Connection'], 'close')
                            self.assertEqual(r.read(1), b'n')
                            # Late upload bytes must not hide the reset behind a paused reader.
                            s.sendall(b'b' * size)
                            self.back.resume.set()
                            self.assertEqual(r.read(1), b'o')
                    # The only slot must be refunded while the rejected response is still open.
                    self.assertEqual(self.get('/empty')[0].status, 204)
                    self.wait_log(b'status=499 phase=cancel')
                finally:
                    self.back.release.set()

    def test_early_reply_body_budget(self):
        class RejectUpload(Backend):
            def do_POST(self):
                if self.path != '/early':
                    return super().do_POST()
                self.close_connection = True
                self.wfile.write(b'HTTP/1.1 413 Rejected\r\nContent-Length: 4\r\n\r\nno')
                self.server.release.wait(4)
                self.wfile.write(b'pe')

        self.back.RequestHandlerClass = RejectUpload
        self.cfg['engine'].update(workers=1, http_body_limit=16384)
        self.full.update(stream_request=True)
        self.group.update(max_connections=4, max_waiting=0)
        data = bytes(range(256)) * 64
        with self.running():
            for framing in (b'Content-Length: 65536\r\n\r\n', b'Transfer-Encoding: chunked\r\n\r\n10000\r\n'):
                self.back.release.clear()
                with connect(self.front) as s, s.makefile('rb') as r:
                    s.sendall(b'POST /early HTTP/1.1\r\nHost: api.test\r\n' + framing + b'partial')
                    self.assertIn(b'413 Rejected', r.readline())
                    self.assertEqual(http.client.parse_headers(r)['Connection'], 'close')
                    self.assertEqual(r.read(2), b'no')
                    s.sendall(b'late')
                    # The rejected upload must not hold the only body window
                    # until its response finishes. No-body traffic still works.
                    try:
                        self.assertEqual(self.get('/empty')[0].status, 204)
                        reply, body = self.get('/post', method='POST', body=data)
                        self.assertEqual(reply.status, 200)
                        self.assertEqual(body, data)
                    finally:
                        self.back.release.set()
                    self.assertEqual(r.read(), b'pe')

    def test_upload_idle_deadline(self):
        class ReadPrefix(Backend):
            def do_POST(self):
                if self.rfile.read(1) == b'a':
                    self.server.entered.set()
                    if self.rfile.read(1) == b'b':
                        self.wfile.write(b'HTTP/1.1 204 No Content\r\n\r\n')

        self.back.RequestHandlerClass = ReadPrefix
        self.full.update(stream_request=True)
        self.group.update(write_idle_timeout=5, access_log=True)
        with self.running(), connect(self.front) as s, s.makefile('rb') as f:
            # Start the backend handler before the 5 ms upload deadline.
            # Keep the same downstream socket so the worker can reuse this link.
            s.sendall(b'GET /empty HTTP/1.1\r\nHost: api.test\r\n\r\n')
            self.assertIn(b'204 No Content', f.readline())
            http.client.parse_headers(f)
            s.sendall(b'POST /slow HTTP/1.1\r\nHost: api.test\r\nContent-Length: 2\r\n\r\na')
            self.assertTrue(self.back.entered.wait(2))
            time.sleep(.012)
            # A timer may already have sent the error and closed the stream.
            with contextlib.suppress(ConnectionError):
                if not select.select([s], [], [], 0)[0]:
                    s.sendall(b'b')
                self.assertIn(b'504', f.readline())
            self.wait_log(b'status=504 phase=upload')
            self.assertEqual(self.get('/empty')[0].status, 204)

    def test_upload_after_handshake(self):
        class SlowHandshake(Backend):
            def handle(self):
                time.sleep(.035)
                self.connection.do_handshake()
                super().handle()

        self.use_https_backend(defer_handshake=True)
        self.back.RequestHandlerClass = SlowHandshake
        self.full.update(stream_request=True)
        self.group.update(connect_timeout=1000, write_idle_timeout=15)
        with self.running():
            self.assertEqual(self.get('/post', method='POST', body=b'ab')[1], b'ab')

    def test_upload_timeout(self):
        class StopReading(Backend):
            def do_POST(self):
                if self.path != '/stall':
                    return super().do_POST()
                self.close_connection = True
                self.server.entered.set()
                self.server.release.wait(4)

        self.cfg['engine'].update(http_body_limit=16384)
        self.back.RequestHandlerClass = StopReading
        self.back.socket.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8192)
        self.group.update(max_connections=1, max_waiting=0, write_idle_timeout=250,
                          response_header_timeout=5000, access_log=True)
        self.full.update(stream_request=True, body_limit=16 << 20)
        with self.running(), connect(self.front) as s:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 65536)
            s.sendall(b'POST /stall HTTP/1.1\r\nHost: api.test\r\nContent-Length: 16777216\r\n\r\n')
            self.assertTrue(self.back.entered.wait(2))

            with self.stalled_upload(s, (b'x' * 32768 for _ in range(512))):
                self.wait_log(b'status=504 phase=upload')
                # The first request consumed the only stream window and upstream slot.
                payload = bytes(range(256)) * 64
                response, body = self.get('/post', method='POST', body=payload)
                self.assertEqual(response.status, 200)
                self.assertEqual(body, payload)

    def test_events(self):
        with self.running():
            c = self.client()
            c.request('GET', '/events', headers={'Host': 'api.test'})
            r = c.getresponse()
            self.assertEqual(r.read(9), b'data: 1\n\n')
            self.assertEqual(self.get('/local.txt', host='www.test')[1], b'local')
            self.back.release.set()
            self.assertEqual(r.read(), b'')

    def test_retire_timeout(self):
        from test_guard import SCRIPT, ROOT
        from reload_matrix_test import ws_open, ws_echo, tcp_echo, tcp_greeting
        self.s['host_default'].update(devfile='app.c', devlang='c')
        (self.root/'app.c').write_text(SCRIPT, encoding='utf8')
        endpoints = {}
        for kind in ('tcp', 'ws'):
            filename = kind + '_main.c'
            shutil.copy2(ROOT/'release'/'script'/filename, self.root/filename)
            endpoints[kind] = port()
            self.cfg['services'].append({'class': kind, 'ip': '127.0.0.1', 'port': endpoints[kind],
                                         'name': kind, 'devfile': filename, 'idle_timeout': 0,
                                         'retire_timeout': 400})
        with self.running(), connect(endpoints['tcp']) as tcp, ws_open(endpoints['ws']) as ws:
            tcp_greeting(tcp)
            time.sleep(.5)
            tcp_echo(tcp, b'before')
            ws_echo(ws, b'before')
            for service in self.cfg['services'][1:]:
                service['retire_timeout'] = 0
            self.save()
            self.assertEqual(self.get('/reload', host='www.test')[1], b'ready')
            for old in (tcp, ws):
                old.settimeout(3)
                try:
                    self.assertEqual(old.recv(1), b'')
                except ConnectionResetError:
                    pass  # WS retirement uses the registry's abort path.
            with connect(endpoints['tcp']) as new, ws_open(endpoints['ws']) as new_ws:
                tcp_greeting(new)
                tcp_echo(new, b'after')
                ws_echo(new_ws, b'after')

    def test_queue_reload(self):
        from test_guard import SCRIPT
        self.s['host_default'].update(devfile='app.c', devlang='c')
        (self.root/'app.c').write_text(SCRIPT, encoding='utf8')
        self.cfg['engine']['workers'] = 3
        self.group.update(max_connections=1, max_waiting=2, queue_timeout=2300, access_log=True)
        headers = {'Host': 'api.test'}

        def fill_last_slot(first, second):
            # Workers can receive these connections in either order. Exactly one
            # must be rejected before the queue deadline, the other must wait.
            pending = {}
            for path in (first, second):
                client = self.client()
                client.request('GET', path, headers=headers)
                pending[client.sock] = (client, path)
            ready, _, _ = select.select(list(pending), [], [], 1.5)
            self.assertEqual(len(ready), 1, 'expected one immediate queue rejection')
            rejected, _ = pending.pop(ready[0])
            response = rejected.getresponse()
            self.assertEqual(response.status, 503)
            response.read()
            rejected.close()
            return next(iter(pending.values()))

        with backend() as other, self.running():
            held = self.client()
            held.request('GET', '/wait', headers=headers)
            self.assertTrue(self.back.entered.wait(1))
            with self.reset_client('/old-queued'):
                self.group['endpoints'] = [f'http://127.0.0.1:{other.server_port}']
                self.save()
                with contextlib.closing(self.client()) as admin:
                    self.assertEqual(self.get('/reload', admin, host='www.test')[1], b'ready')
                self.wait_log(b'[xs] reload all: revision')
                new = fill_last_slot('/new-queued', '/both-full')
            # A cancelled old-generation waiter must leave the shared ring.
            self.wait_log(b'status=499 phase=cancel', 1)
            last = fill_last_slot('/after-cancel', '/full-again')
            self.back.release.set()
            self.assertEqual(json.loads(held.getresponse().read())[-1], self.back.server_port)
            for c, path in (new, last):
                res = c.getresponse()
                self.assertEqual(res.status, 200)
                message = json.loads(res.read())
                self.assertEqual((message[0], message[-1]), (path, other.server_port))
            self.wait_log(b"generation finalized: server 'edge' (connections=0)")
            self.assertEqual(self.get('/ok')[0].status, 200)

    def test_reload_idle_proxy_only(self):
        from test_guard import SCRIPT
        self.s.update(idle_timeout=0, retire_timeout=0)
        self.s['host_default'].update(devfile='app.c', devlang='c')
        (self.root/'app.c').write_text(SCRIPT, encoding='utf8')
        for packed in (False, True):
            with self.subTest(packed=packed), self.running(packed=packed):
                proxy, local, admin = self.client(), self.client(), self.client()
                self.assertEqual(self.get('/ok', proxy)[0].status, 200)
                self.assertEqual(self.get('/local.txt', local, host='www.test')[1], b'local')
                old = local.sock
                self.assertIsNotNone(old)
                self.assertIsNotNone(proxy.sock)
                self.assertEqual(self.get('/reload', admin, host='www.test')[1], b'ready')
                admin.close()
                self.wait_log(b'[xs] reload all: revision')
                proxy.sock.settimeout(3)
                self.assertEqual(proxy.sock.recv(1), b'')
                self.assertEqual(self.get('/local.txt', local, host='www.test')[1], b'local')
                self.assertIs(local.sock, old)
                local.close()
                proxy.close()
                self.wait_log(b"generation finalized: server 'edge' (connections=0)")

    def test_reload_drain(self):
        from test_guard import SCRIPT
        self.cfg['engine']['retired_limit'] = 1
        self.s.update(idle_timeout=0, retire_timeout=800)
        self.s['host_default'].update(devfile='app.c', devlang='c')
        (self.root/'app.c').write_text(SCRIPT, encoding='utf8')
        with backend() as other, self.running():
            idle = self.client()
            self.assertEqual(self.get('/ok', idle)[0].status, 200)
            stream = self.client()
            stream.request('GET', '/events', headers={'Host': 'api.test'})
            response = stream.getresponse()
            self.assertEqual(response.read(9), b'data: 1\n\n')
            self.group['endpoints'] = [f'http://127.0.0.1:{other.server_port}']
            self.save()
            self.assertEqual(self.get('/reload', host='www.test')[1], b'ready')
            idle.sock.settimeout(2)
            self.assertEqual(idle.sock.recv(1), b'')
            with self.assertRaises(http.client.IncompleteRead):
                response.read()
            self.back.release.set()
            for _ in range(100):
                if b"generation finalized: server 'edge'" in (self.root/'xs.log').read_bytes():
                    break
                time.sleep(.02)
            self.assertEqual(json.loads(self.get('/ok')[1])[-1], other.server_port)
            self.group['endpoints'] = [f'http://127.0.0.1:{self.back.server_port}']
            self.save()
            self.assertEqual(self.get('/reload', host='www.test')[1], b'ready')
            for _ in range(100):
                if json.loads(self.get('/ok')[1])[-1] == self.back.server_port:
                    break
                time.sleep(.02)
            else:
                self.fail((self.root/'xs.log').read_text(errors='replace'))

    def test_reload_compile_diagnostic(self):
        from test_guard import SCRIPT
        self.s['host_default'].update(devfile='app.c', devlang='c')
        entry = self.root/'app.c'
        entry.write_text(SCRIPT, encoding='utf8')
        with self.running():
            entry.write_text('#error xs_reload_diagnostic\n', encoding='utf8')
            self.assertEqual(self.get('/reload', host='www.test')[1], b'ready')
            # The diagnostic must be visible while the original service is still running.
            self.wait_log(b'xs_reload_diagnostic')
            self.wait_log(b'script compile failed')
            self.assertEqual(self.get('/chunks')[1], b'abcde')

    def test_reload_rollback(self):
        from test_guard import SCRIPT
        self.s['host_default'].update(devfile='app.c', devlang='c')
        (self.root/'app.c').write_text(SCRIPT, encoding='utf8')
        with self.running():
            self.full['upstream'] = 'missing'
            self.save()
            self.assertEqual(self.get('/reload', host='www.test')[1], b'ready')
            for _ in range(100):
                if b'invalid upstreams' in (self.root/'xs.log').read_bytes():
                    break
                time.sleep(.02)
            self.assertEqual(self.get('/chunks')[1], b'abcde')
        self.assertIn(b'invalid upstreams', (self.root/'xs.log').read_bytes())

    def test_reload(self):
        from test_guard import SCRIPT
        self.s['host_default'].update(devfile='app.c', devlang='c')
        (self.root/'app.c').write_text(SCRIPT, encoding='utf8')
        with backend() as other, self.running():
            c = self.client()
            c.request('GET', '/wait', headers={'Host': 'api.test'})
            self.assertTrue(self.back.entered.wait(2))
            self.group['endpoints'] = [f'http://127.0.0.1:{other.server_port}']
            self.save()
            self.assertEqual(self.get('/reload', host='www.test')[1], b'ready')
            for _ in range(50):
                if json.loads(self.get('/new')[1])[-1] == other.server_port:
                    break
                time.sleep(.03)
            else:
                self.fail('new backend not selected')
            self.back.release.set()
            self.assertEqual(json.loads(c.getresponse().read())[-1], self.back.server_port)
            if c.sock is not None:
                self.assertEqual(c.sock.recv(1), b"")

    def test_validation(self):
        self.route['upstream'] = 'missing'
        self.reject('proxy_routes')
        self.route['upstream'] = 'python'
        self.group['endpoints'] = [f'http://127.0.0.1:{self.front}']
        self.reject('upstreams')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--exe', type=Path, required=True)
    args, other = parser.parse_known_args()
    EXE = args.exe.resolve()
    unittest.main(argv=[__file__, *other], verbosity=2)
