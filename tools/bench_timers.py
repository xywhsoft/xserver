"""Measure the first-to-last callback interval for a timer burst on one local worker."""
import argparse
from pathlib import Path
import re
import statistics
import tempfile

from test_guard import Site, SCRIPT, get


def exercise(exe, count, rounds):
    code = SCRIPT.replace('XS_RequestResult RequestProc', r"""
static unsigned delivered;
static double start;
static void Tick(void* data) {
    (void)data;
    if (++delivered == 1) start = xrtTimer();
    if (delivered == BATCH)
        printf("complete %u elapsed_us=%llu\n", delivered,
               (unsigned long long)((xrtTimer() - start) * 1000000));
}
XS_RequestResult RequestProc""").replace('xsGuardProgress(req->host);', r"""{
        delivered = 0;
        unsigned accepted = 0;
        for (unsigned i=0; i<BATCH; ++i)
            if (xsTimerAfter(req->host, 1, Tick, NULL)) ++accepted;
        printf("accepted %u\n", accepted);
    }""")
    with tempfile.TemporaryDirectory(prefix='xs-timers-') as root:
        site = Site(exe, Path(root))
        site.data['engine']['workers'] = 1
        site.guard['enabled'] = False
        (site.site/'app.c').write_text(f'#define BATCH {count}\n' + code, encoding='utf8')
        with site.running(ready=False):
            site.wait('[xs] running')
            for n in range(1, rounds + 2):
                assert get(site.port, '/touch') == (200, b'ready')
                site.wait(f'accepted {count}\n', n)
                site.wait(f'complete {count} elapsed_us=', n, timeout=30)
        assert site.proc.returncode == 0, site.log()
        samples = [int(x) for x in re.findall(r'elapsed_us=(\d+)', site.log())][1:]
        assert len(samples) == rounds, site.log()
        print(f'timers={count} median_us={statistics.median(samples)} samples_us={samples}', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--counts', nargs='+', type=int, default=[2048, 8192, 16384])
    parser.add_argument('--rounds', type=int, default=5)
    args = parser.parse_args()
    if args.rounds < 1 or min(args.counts) < 2 or max(args.counts) > 65536:
        parser.error('expected at least one round with 2..65536 timers')
    for count in args.counts:
        exercise(args.exe.resolve(), count, args.rounds)
