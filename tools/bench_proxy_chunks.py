"""Measure end-to-end time and wire size for a burst of tiny HTTP chunks."""
import argparse
import io
import http.client
from pathlib import Path
import statistics
import time

import test_proxy as proxy


class Reply:
    def __init__(self, wire):
        self.wire = wire

    def makefile(self, mode):
        return io.BytesIO(self.wire)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--rounds', type=int, default=7)
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error('at least one round is required')
    proxy.EXE = args.exe.resolve()
    site = proxy.Proxy()
    samples, sizes = [], []
    try:
        site.setUp()
        site.cfg['engine']['workers'] = 1
        with site.running():
            for _ in range(args.rounds + 1):
                with proxy.connect(site.front) as sock, sock.makefile('rb') as reader:
                    start = time.perf_counter_ns()
                    sock.sendall(b'GET /small-chunks HTTP/1.1\r\nHost: api.test\r\nConnection: close\r\n\r\n')
                    wire = reader.read()
                    samples.append((time.perf_counter_ns() - start) // 1000)
                    sizes.append(len(wire))
                response = http.client.HTTPResponse(Reply(wire))
                response.begin()
                assert response.status == 200 and response.read() == proxy.SMALL_BODY
    finally:
        site.doCleanups()
    print(f'chunks={len(proxy.SMALL_BODY)} median_us={statistics.median(samples[1:])} '
          f'median_bytes={statistics.median(sizes[1:])} samples_us={samples[1:]}')


if __name__ == '__main__':
    main()
