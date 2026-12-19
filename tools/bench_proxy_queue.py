"""Measure proxy queue fairness and end-to-end latency using loopback only."""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from functools import partial
from unittest.mock import patch
import contextlib
import http.client
import json
import math
from pathlib import Path
import threading
import time

import test_proxy as proxy


def prepare_backend(site, args):
    # The default listen backlog is only five on some Python versions.
    # A burst of simultaneous dials must fit before the accept thread runs.
    parallel = min(args.clients, args.connections)
    with patch.object(proxy.Server, 'request_queue_size', max(proxy.Server.request_queue_size, parallel)):
        site.setUp()
        if args.https:
            site.use_https_backend(defer_handshake=True)

    # Start reusable handlers before the timed burst. One spare handler
    # covers a replacement dial racing the previous connection's close.
    handlers = site.stack.enter_context(ThreadPoolExecutor(args.connections + 1))
    ready = threading.Event()
    try:
        started = [handlers.submit(ready.wait) for _ in range(parallel + 1)]
    finally:
        ready.set()
    for task in started:
        task.result()
    site.back.process_request = partial(handlers.submit, site.back.process_request_thread)


def measure(args):
    class DelayedBackend(proxy.Backend):
        disable_nagle_algorithm = True

        def setup(self):
            super().setup()
            if args.https:
                if args.handshake_ms:
                    time.sleep(args.handshake_ms / 1000)
                self.connection.do_handshake()

        def do_GET(self):
            if args.delay_ms:
                time.sleep(args.delay_ms / 1000)
            super().do_GET()

    site = proxy.Proxy()
    start = 0.0

    def start_clients():
        nonlocal start
        start = time.perf_counter()

    # Connect before timing. Include all responses, including rejections,
    # in the latency distribution so a starved client remains visible.
    gate = threading.Barrier(args.clients, action=start_clients, timeout=10)

    def exercise(index):
        path = f'/work/{index}'
        results = []
        timeout = 5 + (args.queue_ms + args.delay_ms) / 1000
        with contextlib.closing(http.client.HTTPConnection('127.0.0.1', site.front, timeout=timeout)) as c:
            c.connect()
            gate.wait()
            while time.perf_counter() < start + args.seconds:
                before = time.perf_counter()
                response, body = site.get(path, c)
                latency = (time.perf_counter() - before) * 1000
                port = None
                if response.status == 200:
                    echoed, port, *_ = json.loads(body)
                    if echoed != path:
                        raise AssertionError((path, echoed))
                elif response.status != 503:
                    raise AssertionError((path, response.status))
                results.append((response.status, latency, port))
        return results

    try:
        prepare_backend(site, args)
        site.back.RequestHandlerClass = DelayedBackend
        site.cfg['engine']['workers'] = args.workers
        site.group.update(max_connections=args.connections, max_waiting=args.clients,
                          queue_timeout=args.queue_ms)
        with site.running(), ThreadPoolExecutor(args.clients) as pool:
            groups = list(pool.map(exercise, range(args.clients)))
            elapsed = time.perf_counter() - start
            if site.get('/recovered')[0].status != 200:
                raise AssertionError('pool did not recover after the burst')
    finally:
        site.doCleanups()

    responses = [item for group in groups for item in group]
    latencies = sorted(latency for _, latency, _ in responses)
    codes = Counter(status for status, _, _ in responses)
    successes = [sum(status == 200 for status, _, _ in group) for group in groups]
    return {
        'https': args.https, 'handshake_ms': args.handshake_ms,
        'workers': args.workers, 'clients': args.clients, 'connections': args.connections,
        'delay_ms': args.delay_ms, 'queue_ms': args.queue_ms, 'elapsed_s': round(elapsed, 3),
        'statuses': codes, 'successes_per_client': successes,
        'successes_per_second': round(codes[200] / elapsed, 1),
        'upstream_ports': len({port for _, _, port in responses if port is not None}),
        'p50_ms': round(latencies[math.ceil(.50 * len(latencies)) - 1], 3),
        'p99_ms': round(latencies[math.ceil(.99 * len(latencies)) - 1], 3),
    }


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--workers', type=int, default=4)
    parser.add_argument('--connections', type=int, default=1)
    parser.add_argument('--clients', type=int, default=12)
    parser.add_argument('--delay-ms', type=int, default=2)
    parser.add_argument('--queue-ms', type=int, default=200)
    parser.add_argument('--seconds', type=int, default=2)
    parser.add_argument('--https', action='store_true', help='verify a temporary localhost TLS certificate')
    parser.add_argument('--handshake-ms', type=int, default=0, help='extra delay once per upstream TLS connection')
    args = parser.parse_args()
    if args.handshake_ms < 0 or (args.handshake_ms and not args.https):
        parser.error('handshake-ms must be nonnegative and requires --https')
    if min(args.workers, args.connections, args.clients, args.seconds, args.queue_ms) < 1:
        parser.error('workers, connections, clients, seconds and queue-ms must be positive')
    if args.delay_ms < 0:
        parser.error('delay-ms must be nonnegative')
    proxy.EXE = args.exe.resolve()
    print(json.dumps(measure(args)))
