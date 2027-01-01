"""End-to-end supervisor tests on disposable loopback sites. No product files are overwritten."""
import argparse
from contextlib import contextmanager
import http.client
import json
import os
from pathlib import Path
import re
import shutil
import signal
import socket
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
WINDOWS = os.name == 'nt'

SCRIPT = r'''
#include <xsbase.h>
#include <stdlib.h>
#include <stdio.h>
static int Is(XS_HttpReq* req, const char* path) {
    return req->head->Target.Size == strlen(path) &&
        !memcmp(req->head->Target.Data, path, strlen(path));
}
XS_RequestResult RequestProc(XS_HttpReq* req) {
    if (Is(req, "/exit")) exit(23);
    if (Is(req, "/hang")) xrtSleep(10000);
    if (Is(req, "/pause")) xrtSleep(1500);
    if (Is(req, "/short")) xrtSleep(120);
    if (Is(req, "/touch")) xsGuardProgress(req->host);
    if (Is(req, "/reload")) xsReloadAllSubmit();
    if (Is(req, "/ready") || Is(req, "/touch") || Is(req, "/short") || Is(req, "/reload")) {
        static const char reply[]="HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nready";
        size_t n;
        if (req->tls) xrtTlsStreamSend(req->tls,reply,sizeof(reply)-1,&n);
        else xrtNetStreamSend(req->tcp,reply,sizeof(reply)-1);
        return XS_OK;
    }
    return XS_FALLBACK;
}
'''


def port(udp=False):
    with socket.socket(type=socket.SOCK_DGRAM if udp else socket.SOCK_STREAM) as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def get(endpoint, path='/ready'):
    conn = http.client.HTTPConnection('127.0.0.1', endpoint, timeout=3)
    try:
        conn.request('GET', path)
        res = conn.getresponse()
        return res.status, res.read()
    finally:
        conn.close()


def fire(endpoint, path):
    with socket.create_connection(('127.0.0.1', endpoint), timeout=2) as s:
        s.sendall(f'GET {path} HTTP/1.1\r\nHost: localhost\r\n\r\n'.encode())


class Site:
    def __init__(self, exe, root):
        self.exe = exe
        self.env = os.environ.copy()
        self.site = root / '站点'
        self.site.mkdir()
        self.diag = root / '诊断'
        self.trace = root / 'trace.log'
        self.config = self.site / 'xs.json'
        (self.site / 'web').mkdir()
        (self.site / 'app.c').write_text(SCRIPT, encoding='utf8')
        self.port = port()
        self.guard = {
            'enabled': True, 'startup_timeout': 8000, 'stop_timeout': 1000,
            'workers': {'interval': 100, 'warn_after': 400, 'capture_after': 700,
                        'restart_after': 1000},
            'restart': {'delay': 100, 'window': 20000, 'max_attempts': 2},
            'diagnostics': {'directory': '../诊断', 'on_hang': 'off', 'timeout': 3000},
            'probes': {'interval': 200, 'timeout': 700, 'failures': 2, 'confirm_after': 300,
                       'targets': [{'service': 'http', 'type': 'http', 'body': 'ready'}]}}
        self.service = {'class': 'http', 'enabled': True, 'ip': '127.0.0.1', 'name': 'http',
                        'port': self.port, 'host_default': {'name': 'app', 'path': 'web',
                        'devfile': 'app.c', 'devlang': 'c'}}
        self.data = {'engine': {'workers': 2}, 'guard': self.guard, 'services': [self.service]}

    def save(self):
        self.config.write_text(json.dumps(self.data, ensure_ascii=False), encoding='utf8')

    def log(self):
        return self.trace.read_text(encoding='utf8', errors='replace')

    def wait(self, token, count=1, timeout=10):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            trace = self.log()
            if trace.count(token) >= count:
                return
            if self.proc.poll() is not None:
                break
            time.sleep(.035)
        raise AssertionError((token, count, self.log()[-3000:]))

    def pids(self):
        return [int(x) for x in re.findall(r'pid=(\d+) started parent=', self.log())]

    def incidents(self):
        return [json.loads(f.read_text(encoding='utf8')) for f in self.diag.glob('xs-incident-*.json')]

    @contextmanager
    def running(self, packed=False, ready=True, relative=False):
        self.save()
        cmd = [self.exe, self.config.relative_to(self.site.parent) if relative else self.config]
        if packed:
            app = self.site.parent / ('packed.exe' if WINDOWS else 'packed')
            subprocess.run([self.exe, 'pack', self.site, '-o', app], check=True, capture_output=True)
            shutil.copymode(self.exe, app)
            cmd = [app]
            self.diag = self.site.parent / '诊断'
        flags = subprocess.CREATE_NEW_PROCESS_GROUP if WINDOWS else 0
        with self.trace.open('wb') as trace:
            self.proc = subprocess.Popen(cmd, cwd=self.site.parent, stdout=trace, env=self.env,
                                         stderr=subprocess.STDOUT, creationflags=flags)
            try:
                if ready:
                    self.wait('ready workers=')
                yield
            finally:
                if self.proc.poll() is None:
                    self.proc.send_signal(signal.CTRL_BREAK_EVENT if WINDOWS else signal.SIGTERM)
                    try:
                        self.proc.wait(timeout=8)
                    except subprocess.TimeoutExpired:
                        self.proc.kill()
                        self.proc.wait()
                        raise
        if ready:
            assert self.proc.returncode == 0, self.log()
            assert 'supervisor stopped code=0' in self.log(), self.log()

    def reject(self, expected):
        self.save()
        result = subprocess.run([self.exe, self.config], capture_output=True, timeout=8)
        assert result.returncode != 0 and expected.encode() in result.stdout + result.stderr, result


def config_checks(s):
    for value in ('', 'Restart', 'restart_if', 'log\x00extra', 1):
        s.guard['workers']['single_stall'] = value
        s.reject('guard.single_stall')
    del s.guard['workers']['single_stall']
    s.guard['workers']['warn'] = 400
    s.reject('guard.workers')
    del s.guard['workers']['warn']
    s.guard['workers']['interval'] = -1
    s.reject('guard.interval')
    s.guard['workers']['interval'] = 100
    s.guard['probes']['targets'][0]['service'] = 'typo'
    s.reject('service/protocol')
    s.guard['probes']['targets'][0]['service'] = 'http'
    s.guard['diagnostics']['directory'] = 'web/private'
    s.reject('diagnostics.directory')
    s.guard['diagnostics']['directory'] = '../诊断'
    s.guard['enabled'] = False
    with s.running(ready=False):
        s.wait('[xs] running')
        assert get(s.port) == (200, b'ready')
        assert '[guard]' not in s.log()


def lifecycle(s):
    with s.running():
        s.wait('probe ok service=http')
        assert get(s.port, '/short') == (200, b'ready')
        s.reject('lock unavailable')
        for i in range(2):
            fire(s.port, '/exit')
            s.wait('probe ok service=http', i + 2)
            assert get(s.port) == (200, b'ready')
        fire(s.port, '/exit')
        s.wait('restart limit reached')
        assert len(set(s.pids())) == 3
        assert len([x for x in s.incidents() if x['reason'] == 'unexpected_exit']) == 3
    assert len(s.pids()) == 3


def stalled(s):
    s.data['engine']['workers'] = 1
    s.guard['diagnostics']['on_hang'] = 'stacks'
    with s.running():
        s.wait('probe ok service=http')
        fire(s.port, '/hang')
        s.wait('probe ok service=http', 2, timeout=16)
        assert len(set(s.pids())) == 2
        snapshot = next(x for x in s.incidents() if x['reason'] == 'all_workers_stalled')
        w = snapshot['workers'][0]
        assert w['posted'] > w['ack'] and w['tid'] and w['script'] and w['callback']
        assert abs(time.time() - snapshot['time_ms'] / 1000) < 60
        assert snapshot['history']
        assert any(row['id'] == w['script'] and row['service'] == 'http' and
                   row['RequestProc'] != '0' for row in snapshot['scripts'])
        if WINDOWS:
            dump = next(s.diag.glob('*.dmp'))
            assert dump.read_bytes()[:4] == b'MDMP'
        assert get(s.port) == (200, b'ready')


def partial(s):
    with s.running():
        s.wait('probe ok service=http')
        fire(s.port, '/pause')
        s.wait('incident=worker_stall')
        s.wait('worker recovered')
        assert any(x['reason'] == 'worker_stall' for x in s.incidents())
        assert len(s.pids()) == 1


def service_checks(s):
    s.guard['probes']['targets'][0]['body'] = 'mismatch'
    s.guard['probes']['targets'][0]['action'] = 'restart_if_confirmed'
    with s.running():
        s.wait('incident=probe_failure')
        assert get(s.port) == (200, b'ready')
        time.sleep(.45)
        assert len(s.pids()) == 1 and len(s.incidents()) == 1
        assert s.incidents()[0]['service'] == 'http'
    s.guard['probes']['targets'][0]['action'] = 'restart'
    with s.running():
        s.wait('ready workers=', 2)
        assert len(set(s.pids())) == 2


def probe_after_dump(s):
    # A missing test CA makes the first probe fail during setup, before the
    # next service has started its first turn. A dump pauses all targets.
    shutil.copytree(ROOT / 'release/tls', s.site / 'tls')
    s.service.update(tls=True, ip_tls='127.0.0.1', port_tls=port())
    s.service['host_default'].update(tls_cert='tls/xtps_cert.pem', tls_key='tls/xtps_key.pem')
    s.data['services'].append({'class': 'http', 'name': 'healthy', 'ip': '127.0.0.1', 'port': port(),
                               'host_default': {'name': 'app', 'path': 'web', 'devfile': 'app.c'}})
    s.guard['diagnostics']['on_hang'] = 'stacks'
    s.guard['probes'].update(failures=1, confirm_after=0, targets=[
        dict(service='http', type='https', ca='missing-test-ca.pem'),
        dict(service='healthy', type='http', body='ready')])
    with s.running():
        s.wait('probe ok service=healthy')
        trace = s.log()
        assert 'probe failed service=http reason=connect_or_setup' in trace
        assert 'probe failed service=healthy' not in trace
        assert [x['service'] for x in s.incidents()] == ['http']
        # Log timestamps use wall time. Allow one monitor tick of rounding
        # when checking the 200 ms recovery interval after the dump.
        dumped = int(re.search(r'\[guard\] (\d+) pid=\d+ dump=', trace)[1])
        started = int(re.search(r'\[guard\] (\d+) pid=\d+ target=healthy ', trace)[1])
        assert started - dumped >= 180, trace

    # Both requests start in the same pass. Capturing a response mismatch
    # for the first must not count as a timeout on the healthy peer.
    s.guard['diagnostics']['on_hang'] = 'off'
    s.guard['probes']['targets'][0] = dict(service='http', type='http', body='mismatch')
    with s.running():
        s.wait('incident=probe_failure')
        s.wait('probe ok service=healthy')
        trace = s.log()
        assert 'probe failed service=http reason=protocol' in trace
        assert 'probe failed service=healthy' not in trace
        assert trace.count('incident=probe_failure') == 1
        assert len(s.pids()) == 1


def relative_config(s):
    # The executable, working directory and config directory are all distinct.
    (s.site/'web'/'local.txt').write_bytes(b'from site')
    with s.running(relative=True):
        s.wait('probe ok service=http')
        assert get(s.port, '/local.txt') == (200, b'from site')
        # Parent and child share the trace. A supervisor write can split a
        # script printf, so verify a route served only by the new script.
        assert get(s.port, '/reloaded')[0] == 404
        fresh = SCRIPT.replace('"/touch"', '"/reloaded"')
        (s.site/'app.c').write_text(fresh, encoding='utf8')
        assert get(s.port, '/reload') == (200, b'ready')
        s.wait('probe ok service=http', 2)
        assert get(s.port, '/reloaded') == (200, b'ready')
        fire(s.port, '/exit')
        s.wait('ready workers=', 2)
        assert get(s.port, '/reloaded') == (200, b'ready')
        assert get(s.port, '/local.txt') == (200, b'from site')
        assert len(set(s.pids())) == 2, s.log()


def reload_queue(s):
    # ServiceInit runs on the reload controller. Its first invocation lets us
    # fill the queue deterministically without racing a consumer or sleeping.
    s.guard['enabled'] = False
    code = SCRIPT + r'''
void ServiceInit(XS_HostInfo* h) {
    XS_ReloadId ids[64];
    XS_ReloadResult result;
    char name[32];
    if (!xsReloadQuery(1, &result) || result.State != XS_RELOAD_PREPARING) return;
    for (unsigned i=0; i<64; ++i) {
        snprintf(name, sizeof(name), "pending-%u", i);
        if (!(ids[i] = xsReloadServerSubmit(name))) return;
    }
    if (xsReloadServerSubmit("overflow")) return;
    unsigned positions[] = {63, 0, 32, 32};
    for (unsigned j=0; j<4; ++j) {
        unsigned i = positions[j];
        XS_ReloadId old = ids[i];
        snprintf(name, sizeof(name), "pending-%u", i);
        if (!(ids[i] = xsReloadServerSubmit(name))) return;
        if (!xsReloadQuery(old, &result) || result.State != XS_RELOAD_SUPERSEDED) return;
        if (xsReloadServerSubmit("overflow")) return;
    }
    if (!xsReloadAllSubmit()) return;
    for (unsigned i=0; i<64; ++i)
        if (!xsReloadQuery(ids[i], &result) || result.State != XS_RELOAD_SUPERSEDED) return;
    printf("pending queue verified\n");
}
'''
    with s.running(ready=False):
        s.wait('[xs] running')
        (s.site / 'app.c').write_text(code, encoding='utf8')
        assert get(s.port, '/reload') == (200, b'ready')
        s.wait('pending queue verified', timeout=5)
        s.wait('[xs] reload all: revision ', count=2, timeout=5)
        assert get(s.port) == (200, b'ready')
    assert s.proc.returncode == 0 and s.log().count('pending queue verified') == 1, s.log()


def reload_checks(s):
    with s.running():
        s.wait('probe ok service=http')
        s.guard['stop_timeout'] = 1234
        s.save()
        get(s.port, '/reload')
        time.sleep(.4)
        assert s.log().count('target=http generation=') == 1
        s.guard['stop_timeout'] = 1000
        new = port()
        s.service['port'] = new
        s.save()
        get(s.port, '/reload')
        s.wait('probe ok service=http', 2)
        assert f'port={new}' in s.log() and get(new) == (200, b'ready')
        assert 'probe failed' not in s.log()


def protocols(s):
    for kind in ('ws', 'udp', 'tcp'):
        script = (ROOT / f'release/script/{kind}_main.c').read_text(encoding='utf8')
        script = script.replace('void EventOpen(', 'void NoBanner(')
        (s.site / f'{kind}.c').write_text(script, encoding='utf8')
        s.data['services'].append({'class': kind, 'name': kind, 'ip': '127.0.0.1',
                                   'port': port(kind == 'udp'), 'devfile': f'{kind}.c'})
        t = {'service': kind, 'type': 'ws_ping' if kind == 'ws' else kind}
        if kind != 'ws':
            t.update(send='test', body='test')
        s.guard['probes']['targets'].append(t)
    with s.running():
        for kind in ('tcp', 'udp', 'ws'):
            s.wait(f'probe ok service={kind}', timeout=5)
        assert 'probe failed' not in s.log()


def short_ws_probe(s):
    # At the 50 ms configuration minimum, waiting 20 ms between each
    # connect, upgrade, Ping and Pong makes even a local success impossible.
    # Allow retries if the OS deschedules the test, but require a real Pong.
    shutil.copyfile(ROOT / 'release/script/ws_main.c', s.site / 'ws.c')
    s.data['services'].append({'class': 'ws', 'name': 'socket', 'ip': '127.0.0.1',
                               'port': port(), 'devfile': 'ws.c'})
    s.guard['probes'].update(timeout=50, interval=100,
                             targets=[dict(service='socket', type='ws_ping', action='log')])
    with s.running():
        s.wait('probe ok service=socket', timeout=5)
        assert len(s.pids()) == 1, s.log()


def packed(s):
    s.guard['diagnostics']['directory'] = '诊断'
    with s.running(packed=True):
        s.wait('probe ok service=http')
        fire(s.port, '/exit')
        s.wait('probe ok service=http', 2)
        assert len(s.pids()) == s.log().count('config loaded: app-pack:') - 1 == 2


def startup_failure(s):
    (s.site / 'app.c').write_text('invalid C', encoding='utf8')
    with s.running(ready=False):
        assert s.proc.wait(timeout=8) == 1
        assert len(s.pids()) == 1 and 'incident=startup_failed' in s.log()


def progress(s):
    s.guard['probes']['targets'] = [{'service': 'http', 'type': 'progress', 'action': 'capture'}]
    with s.running():
        s.wait('target=http generation=')
        get(s.port, '/touch')
        s.wait('probe ok service=http')
        s.wait('incident=probe_failure')
        get(s.port, '/touch')
        s.wait('probe ok service=http', 2)
        assert len(s.pids()) == 1


def parent_death(s):
    with s.running(ready=False):
        s.wait('probe ok service=http')
        if WINDOWS:
            import ctypes
            kernel = ctypes.WinDLL('kernel32')
            kernel.OpenProcess.restype = ctypes.c_void_p
            process = ctypes.c_void_p(kernel.OpenProcess(0x100000, False, s.pids()[0]))
            assert process.value
        s.proc.kill()
        s.proc.wait(timeout=4)
        if WINDOWS:
            try:
                assert kernel.WaitForSingleObject(process, 5000) == 0, 'orphaned business process'
            finally:
                kernel.CloseHandle(process)
        else:
            end = time.monotonic() + 5
            while time.monotonic() < end:
                try:
                    with socket.create_connection(('127.0.0.1', s.port), timeout=.5):
                        pass
                except ConnectionRefusedError:
                    break
                time.sleep(.05)
            else:
                raise AssertionError('orphaned business listener')
    with s.running():
        s.wait('probe ok service=http')


def startup_timeout(s):
    s.guard['startup_timeout'] = 600
    s.guard['stop_timeout'] = 300
    (s.site / 'app.c').write_text(SCRIPT + 'void ServiceInit(XS_HostInfo* h){xrtSleep(8000);}')
    with s.running(ready=False):
        s.wait('incident=startup_timeout')
        s.wait('incident=stop_timeout')
        s.wait('started parent=', 2)
        assert len(set(s.pids())) == 2 and 'ready workers=' not in s.log()


def retention(s):
    s.diag.mkdir()
    s.guard['restart']['on_unexpected_exit'] = False
    old = s.diag / 'xs-incident-1-2-3.json'
    old.write_text('{}')
    os.utime(old, (1000000000, 1000000000))
    other = s.diag / 'keep.txt'
    other.write_text('unrelated')
    s.guard['diagnostics']['max_bytes'] = 8192
    large = s.diag / 'xs-incident-2-3-4.dmp'
    large.write_bytes(b'x' * 10000)
    with s.running(ready=False):
        s.wait('probe ok service=http')
        assert not old.exists() and not large.exists() and other.is_file()
        # Retained diagnostics can precede the current child's exit in directory order.
        prior = s.diag / 'xs-incident-100-1-9.json'
        prior.write_text(json.dumps({'reason': 'worker_stall', 'pid': 1, 'worker': 0}))
        fire(s.port, '/exit')
        assert s.proc.wait(timeout=6) == 1
        pids = s.pids()
        assert len(pids) == 1
        exits = [row for row in s.incidents() if row['reason'] == 'unexpected_exit' and row['pid'] == pids[0]]
        assert len(exits) == 1 and exits[0]['code'] == 23


def chunked(s):
    script = SCRIPT.replace(r'Content-Length: 5\r\n\r\nready',
                            r'Transfer-Encoding: chunked\r\n\r\n2\r\nre\r\n3\r\nady\r\n0\r\n\r\n')
    (s.site / 'app.c').write_text(script)
    with s.running():
        s.wait('probe ok service=http')
        assert get(s.port) == (200, b'ready')


def informational(s):
    # A 1xx status precedes the real health result. Deliver the interim
    # heads and final headers together, and the body on a later read.
    s.guard['probes']['targets'][0]['action'] = 'log'
    script = SCRIPT.replace(r'HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nready',
                            r'HTTP/1.1 103 Early Hints\r\n\r\nHTTP/1.1 102 Processing\r\n\r\n'
                            r'HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n')
    script = script.replace('else xrtNetStreamSend(req->tcp,reply,sizeof(reply)-1);', '''
        else {
            xrtNetStreamSend(req->tcp,reply,sizeof(reply)-1);
            xrtSleep(60);
            xrtNetStreamSend(req->tcp,"ready",5);
        }''')
    path = s.site/'app.c'
    path.write_text(script, encoding='utf8')
    with s.running():
        s.wait('probe ok service=http', timeout=3)
        assert 'probe failed service=http' not in s.log(), s.log()
    path.write_text(script.replace('"ready",5', '"error",5'), encoding='utf8')
    with s.running():
        s.wait('probe failed service=http', timeout=3)
        assert 'probe ok service=http' not in s.log(), s.log()


def worker_progress(s):
    s.guard['probes']['targets'] = [dict(service='http', type='progress', action='log')]
    s.guard['workers']['single_stall'] = 'restart'
    s.guard['stop_timeout'] = 3000
    code = SCRIPT.replace('if (Is(req, "/pause")) xrtSleep(1500);', r'''
    if (Is(req, "/pause")) {
        for (int i=0; i<16; i++) {
            if (xsGuardProgress(req->host)) printf("job unit %d\n", i);
            xrtSleep(100);
        }
    }''')
    (s.site / 'app.c').write_text(code, encoding='utf8')
    with s.running():
        fire(s.port, '/pause')
        s.wait('incident=worker_stall')
        s.wait('job unit 15')
        s.wait('worker recovered')
        assert len(s.pids()) == 1, s.log()
    s.guard['workers']['progress_grace'] = 100
    with s.running():
        fire(s.port, '/pause')
        s.wait('ready workers=', 2)
        assert len(s.pids()) == 2, s.log()


def worker_policy(s):
    s.guard.pop('probes')
    s.guard['workers']['single_stall'] = 'restart'
    with s.running():
        fire(s.port, '/hang')
        s.wait('incident=worker_stall')
        s.wait('ready workers=', 2)
        assert len(set(s.pids())) == 2 and get(s.port) == (200, b'ready')


def stop_backoff(s):
    s.guard['restart']['delay'] = 5000
    with s.running():
        fire(s.port, '/exit')
        s.wait('backoff_ms=5000')
    assert len(s.pids()) == 1


def disabled(s):
    s.service['enabled'] = False
    s.guard['probes']['targets'][0]['action'] = 'restart'
    with s.running():
        time.sleep(1)
        assert 'probe failed' not in s.log() and len(s.pids()) == 1


def mqtt(s):
    s.env.update(XS_GUARD_BROKER='test-only-secret', XS_GUARD_PROBE='test-only-secret')
    s.data['services'].append(dict(name='broker', port=port(), ip='127.0.0.1',
                              mqtt=dict(username='probe', password_env='XS_GUARD_BROKER'),
                              **{'class': 'mqtt'}))
    s.guard['probes']['targets'] = [dict(service='broker', type='mqtt', username='probe',
                                         password_env='XS_GUARD_PROBE', action='restart')]
    with s.running():
        s.wait('probe ok service=broker')
        assert 'test-only-secret' not in s.log() and 'probe ok service=http' not in s.log()
    s.env['XS_GUARD_PROBE'] = 'bad-secret'
    with s.running():
        s.wait('reason=mqtt_credentials_or_rejection')
        time.sleep(1.2)
        assert len(s.pids()) == 1 and 'bad-secret' not in s.log()


def make_test_ca(site):
    """Generate disposable localhost credentials for loopback tests."""
    openssl = shutil.which('openssl')
    if not openssl and WINDOWS:
        binary = Path(os.environ.get('ProgramFiles', 'C:/Program Files')) / 'Git/usr/bin/openssl.exe'
        if binary.is_file():
            openssl = str(binary)
    if not openssl:
        print('SKIP temporary CA (openssl unavailable)')
        return False
    def run(*args):
        subprocess.run([openssl, *args], cwd=site, check=True, capture_output=True, timeout=10)
    run('req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '2',
        '-subj', '/CN=XS Guard Test CA', '-keyout', 'ca.key', '-out', 'ca.pem',
        '-addext', 'basicConstraints=critical,CA:true', '-addext', 'keyUsage=critical,keyCertSign')
    run('req', '-newkey', 'rsa:2048', '-nodes', '-subj', '/CN=localhost',
        '-out', 'server.csr', '-keyout', 'server.key')
    (site / 'ext').write_text('subjectAltName=DNS:localhost\nbasicConstraints=CA:false\n'
                                'keyUsage=digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth\n')
    run('x509', '-req', '-in', 'server.csr', '-CA', 'ca.pem', '-CAkey', 'ca.key',
        '-CAcreateserial', '-days', '1', '-out', 'server.pem', '-extfile', 'ext')
    return True


def prepare_https(s):
    if not make_test_ca(s.site):
        return False
    s.service.update(tls=True, port_tls=port(), ip_tls='127.0.0.1')
    s.service['host_default'].update(tls_cert='server.pem', tls_key='server.key')
    s.guard['probes']['targets'][0].update(type='https', ca='ca.pem', host='localhost')
    return True


def tls_probe(s):
    if not prepare_https(s):
        return False
    shutil.copyfile(ROOT / 'release/script/ws_main.c', s.site / 'ws.c')
    s.data['services'].append({'class': 'ws', 'name': 'secure', 'ip': '127.0.0.1',
                               'port': port(), 'tls': True, 'port_tls': port(),
                               'ip_tls': '127.0.0.1', 'devfile': 'ws.c',
                               'host_default': {'tls_cert': 'server.pem', 'tls_key': 'server.key'}})
    s.guard['probes']['targets'].append(dict(service='secure', type='wss_ping', ca='ca.pem'))
    with s.running():
        s.wait('probe ok service=http', timeout=5)
        s.wait('probe ok service=secure', timeout=5)
        assert 'probe failed' not in s.log(), s.log()
    s.guard['probes']['targets'][0]['host'] = 'wrong.example'
    with s.running():
        s.wait('incident=probe_failure', timeout=6)
        assert 'probe ok service=http' not in s.log(), s.log()


def tls_close_delimited(s):
    if not prepare_https(s):
        return False
    # Use the production timeout for framing checks. tls_probe covers the short deadline.
    del s.guard['probes']['timeout']
    s.guard['probes']['targets'][0]['action'] = 'log'
    # Without a length, the last plaintext and close_notify can arrive in
    # the same read. Keep each individual field below the HTTP line limit.
    head = 'HTTP/1.1 200 OK\r\nConnection: close\r\n'
    tail = '\r\nready'
    padded = head + ('X-Pad: ' + 'x' * 6000 + '\r\n') * 2 + 'X-End: '
    pad = 'y' * (16384 - len(padded + '\r\n' + tail))
    exact = padded + pad + '\r\n' + tail
    overflow = padded + pad + 'y\r\n' + tail
    assert len(exact) == 16384 and len(overflow) == 16385
    for reply, valid in [(head + tail, True), (exact, True), (overflow, False),
                         (head + 'Content-Length: 6\r\n' + tail, False)]:
        script = SCRIPT.replace(r'"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nready"', json.dumps(reply))
        assert script != SCRIPT
        (s.site / 'app.c').write_text(script, encoding='utf8')
        with s.running():
            ok = 'probe ok service=http'
            failed = 'probe failed service=http'
            s.wait(ok if valid else failed + ' reason=protocol', timeout=5)
            trace = s.log()
            assert (failed if valid else ok) not in trace, (len(reply), trace)


def timer_cancel_pressure(s):
    # Cancel more timers than the ordinary command queue can hold in one
    # callback. The owning worker must reclaim the slots before it returns.
    s.guard['enabled'] = False
    s.data['engine']['workers'] = 1
    code = SCRIPT.replace('XS_RequestResult RequestProc', r'''
#define COUNT 8192
static uint64 ids[COUNT];
static void Late(void* data) { printf("unexpected late callback\n"); }
XS_RequestResult RequestProc''').replace('xsGuardProgress(req->host);', r'''{
        unsigned accepted = 0, cancelled = 0;
        xnetworker* worker = xrtNetEngineWorker(req->server->Engine, 0);
        xnetworkerstats before, after;
        if (!xrtNetWorkerStats(worker, &before)) return XS_FALLBACK;
        for (unsigned i=0; i<COUNT; ++i) {
            ids[i] = xsTimerAfter(req->server->DefaultHost, 30000, Late, NULL);
            if (ids[i]) ++accepted;
        }
        for (unsigned i=0; i<COUNT; ++i)
            if (xsTimerCancel(ids[i])) ++cancelled;
        if (!xrtNetWorkerStats(worker, &after)) return XS_FALLBACK;
        printf("cancel batch %u %u retained %d\n", accepted, cancelled,
               (int)after.ActiveTimers - (int)before.ActiveTimers);
    }''')
    (s.site / 'app.c').write_text(code, encoding='utf8')
    with s.running(ready=False):
        s.wait('[xs] running')
        assert get(s.port, '/touch') == (200, b'ready')
        s.wait('cancel batch ')
    assert 'cancel batch 8192 8192 retained 0' in s.log(), s.log()
    assert s.proc.returncode == 0 and 'unexpected late' not in s.log(), s.log()


def timer_cancel_cross_worker(s):
    # Timer callbacks belong to worker 0. Cancel from worker 1, then check
    # worker 0 after it has processed the queued cancellation.
    s.guard['enabled'] = False
    code = SCRIPT + r'''
static uint64 id;
static void Late(void* data) { printf("unexpected late callback\n"); }
static void Check(xnetworker* worker, ptr data) {
    xnetworkerstats stats;
    if (xrtNetWorkerStats(worker, &stats) && !stats.ActiveTimers && !xsTimerCancel(id))
        printf("cross-worker timer released\n");
}
static void Cancel(xnetworker* worker, ptr data) {
    if (xsTimerCancel(id) && !xsTimerCancel(id))
        xrtNetEnginePost(data, 0, Check, NULL);
}
static void Start(void* data) {
    xrtNetEnginePost(data, 1, Cancel, data);
}
void ServiceInit(XS_HostInfo* h) {
    id = xsTimerAfter(h, 30000, Late, NULL);
    if (id) xsTimerAfter(h, 1, Start, h->Server->Engine);
}
'''
    (s.site / 'app.c').write_text(code, encoding='utf8')
    with s.running(ready=False):
        s.wait('[xs] running')
        s.wait('cross-worker timer released', timeout=3)
    assert s.proc.returncode == 0 and 'unexpected late' not in s.log(), s.log()


def timer_unlink(s):
    # More than four IDs per bucket. Mix head, tail and middle cancellations
    # with natural expiry, and check every ID again after callbacks complete.
    s.guard['enabled'] = False
    s.data['engine']['workers'] = 1
    code = SCRIPT.replace('XS_RequestResult RequestProc', r'''
#define COUNT 1025
static uint64 ids[COUNT];
static unsigned seen[COUNT];
static unsigned delivered;
static void Tick(void* data) {
    unsigned i = (unsigned*)data - seen;
    if (++seen[i] != 1 || i % 3 == 0 || xsTimerCancel(ids[i])) printf("bad callback %u\n", i);
    if (++delivered == COUNT - (COUNT + 2) / 3) printf("timers complete\n");
}
XS_RequestResult RequestProc''').replace('xsGuardProgress(req->host);', r'''{
        for (unsigned i=0; i<COUNT; ++i) {
            ids[i] = xsTimerAfter(req->host, 5 + i % 7, Tick, seen+i);
            if (!ids[i]) printf("bad submit %u\n", i);
        }
        for (unsigned i=0; i<COUNT; i+=3)
            if (!xsTimerCancel(ids[i]) || xsTimerCancel(ids[i])) printf("bad cancel %u\n", i);
    }
    if (Is(req, "/ready")) {
        for (unsigned i=0; i<COUNT; ++i)
            if (seen[i] != (i % 3 != 0) || xsTimerCancel(ids[i])) printf("bad result %u\n", i);
        printf("timer ids verified\n");
    }''')
    (s.site / 'app.c').write_text(code, encoding='utf8')
    with s.running(ready=False):
        s.wait('[xs] running')
        assert get(s.port, '/touch') == (200, b'ready')
        s.wait('timers complete')
        assert get(s.port) == (200, b'ready')
        s.wait('timer ids verified')
    assert s.proc.returncode == 0 and 'bad ' not in s.log(), s.log()


def timer_retirement_pressure(s):
    # One worker is held in the reload request while the controller retires
    # more long-delay timers than can fit in its command queue.
    s.data['engine']['workers'] = 1
    s.guard['workers'].update(warn_after=3000, capture_after=4000, restart_after=5000)
    s.guard['probes']['targets'][0]['action'] = 'log'
    code = SCRIPT.replace('XS_RequestResult RequestProc', r'''
static void Late(void* p) { printf("unexpected late callback\n"); }
XS_RequestResult RequestProc''').replace('xsGuardProgress(req->host);', r'''{
        int accepted = 0;
        for (int i=0; i<512; ++i)
            if (xsTimerAfter(req->host, 30000, Late, NULL)) ++accepted;
        printf("batch accepted %d\n", accepted);
    }''').replace('xsReloadAllSubmit();', r'''{
        xsReloadServerSubmit("http");
        xrtSleep(450);
    }''')
    (s.site/'app.c').write_text(code, encoding='utf8')
    with s.running():
        for _ in range(12):
            assert get(s.port, '/touch') == (200, b'ready')
        s.wait('batch accepted 512', count=12, timeout=2)
        assert get(s.port, '/reload') == (200, b'ready')
        s.wait("generation finalized: server 'http'", timeout=4)
        assert get(s.port) == (200, b'ready')
        assert 'unexpected late callback' not in s.log() and len(s.pids()) == 1, s.log()


def init_timer_pressure(s):
    # Hold the sole worker in the old generation while the new one publishes.
    # The number of accepted timers fits the heap, but not the command queue.
    s.data['engine']['workers'] = 1
    s.guard['enabled'] = False
    (s.site/'app.c').write_text(SCRIPT.replace('xsReloadAllSubmit();', '''
        { xsReloadServerSubmit("http"); xrtSleep(650); }'''), encoding='utf8')
    with s.running(ready=False):
        s.wait('[xs] running')
        (s.site/'app.c').write_text(SCRIPT + r'''
static unsigned count;
static void Tick(void* arg) {
    if (arg) printf("unexpected cancelled init callback\n");
    if (++count == 6144) printf("delivered all init callbacks\n");
}
void ServiceInit(XS_HostInfo* h) {
    unsigned accepted = 0;
    for (unsigned i=0; i<6144; ++i)
        if (xsTimerAfter(h, 1, Tick, NULL)) ++accepted;
    uint64 id = xsTimerAfter(h, 1, Tick, h);
    if (xsTimerCancel(id)) printf("accepted %u init timers\n", accepted);
}
''', encoding='utf8')
        assert get(s.port, '/reload') == (200, b'ready')
        s.wait('accepted 6144 init timers')
        s.wait('delivered all init callbacks', timeout=4)
        assert get(s.port) == (200, b'ready')
    trace = s.log()
    assert s.proc.returncode == 0 and 'failed to submit' not in trace, trace[-2000:]
    assert 'unexpected cancelled init callback' not in trace, trace[-2000:]


def init_timer_shutdown(s):
    # Shut down a newly published generation while its batch is still queued.
    s.data['engine']['workers'] = 1
    s.guard['enabled'] = False
    (s.site/'app.c').write_text(SCRIPT.replace('xsReloadAllSubmit();', '''
        { xsReloadServerSubmit("http"); xrtSleep(850); }'''), encoding='utf8')
    with s.running(ready=False):
        s.wait('[xs] running')
        (s.site/'app.c').write_text(SCRIPT + r'''
static void Tick(void* arg) { printf("unexpected stale timer\n"); }
void ServiceInit(XS_HostInfo* h) {
    unsigned accepted = 0;
    for (unsigned i=0; i<6144; ++i)
        if (xsTimerAfter(h, 30000, Tick, NULL)) ++accepted;
    printf("init batch %u\n", accepted);
}
void ServiceUnit(XS_HostInfo* h) { printf("batch unit\n"); }
''', encoding='utf8')
        fire(s.port, '/reload')
        s.wait("server reload 'http': candidate active")
    trace = s.log()
    assert s.proc.returncode == 0 and 'init batch 6144' in trace, trace[-2000:]
    assert trace.count('batch unit') == 1 and 'unexpected stale timer' not in trace, trace[-2000:]
    assert trace.count("generation finalized: server 'http'") == 2, trace[-2000:]


def init_timers(s):
    s.data['engine']['workers'] = 1
    other = port()
    s.data['services'].append(dict(s.service, name='neighbor', port=other))
    src = SCRIPT.replace('xsReloadAllSubmit()', 'xsReloadServerSubmit("http")')
    (s.site / 'app.c').write_text(src, encoding='utf8')
    with s.running():
        (s.site / 'app.c').write_text(src + r'''
static uint64 delayed;
static void Tick(void* arg) {
    if (xsTimerCancel(delayed)) printf("cancel after publish\n");
    printf("timer %s\n", (const char*)arg);
}
void ServiceInit(XS_HostInfo* h) {
    uint64 id = xsTimerAfter(h, 10, Tick, "cancelled");
    if (xsTimerCancel(id)) printf("cancel ok\n");
    delayed = xsTimerAfter(h, 60000, Tick, "cancelled");
    xsTimerAfter(h, 10, Tick, "delivered");
    printf("slow init begin\n");
    xrtSleep(900);
    printf("slow init end\n");
}
''', encoding='utf8')
        assert get(s.port, '/reload') == (200, b'ready')
        s.wait('slow init begin')
        time.sleep(.1)
        assert get(other) == (200, b'ready')
        assert 'slow init end' not in s.log(), s.log()
        s.wait('timer delivered')
        log = s.log()
        assert log.index('cancel ok') < log.index('slow init end') < log.index('timer delivered')
        assert 'cancel after publish' in log and 'timer cancelled' not in log and len(s.pids()) == 1, log


def shutdown_order(s):
    code = SCRIPT + r'''
static void Late(void* unused) { printf("unexpected late timer\n"); }
void ServiceInit(XS_HostInfo* h) {
    if (xsTimerAfter(h, 60000, Late, NULL)) printf("timer accepted %s\n", h->Server->Name);
}
void ServiceUnit(XS_HostInfo* h) {
    xrtSleep(120);
    printf("unit complete %s\n", h->Server->Name);
}
'''
    (s.site / 'app.c').write_text(code, encoding='utf8')
    s.data['services'].append(dict(s.service, port=port(), name='another'))
    s.guard['stop_timeout'] = 4000

    def check():
        log = s.log()
        assert 'unexpected late timer' not in log
        for name in ('http', 'another'):
            assert log.count('timer accepted ' + name) == 1, log
            marker = 'unit complete ' + name
            assert log.count(marker) == 1 and log.index(marker) < log.index('engine stopped'), log

    with s.running():
        assert get(s.port) == (200, b'ready')
    check()
    s.data['services'].append({'class': 'tcp', 'ip': '127.0.0.1', 'port': port(), 'name': 'invalid'})
    with s.running(ready=False):
        assert s.proc.wait(timeout=8) == 1
        assert len(s.pids()) == 1 and 'incident=startup_failed' in s.log(), s.log()
    check()


def timer_owner(s):
    s.data['services'].append(dict(s.service, port=port(), name='another'))
    code = SCRIPT.replace('XS_RequestResult RequestProc', '''
static void Tick(void* p) { printf("self timer fired\\n"); }
XS_RequestResult RequestProc''').replace('if (Is(req, "/exit")) exit(23);', r'''
    if (Is(req, "/touch")) {
        XS_ServerInfo* other = xsServerFind("another");
        if (other) {
            if (!xsTimerAfter(other->DefaultHost, 60000, Tick, NULL))
                printf("foreign timer rejected\n");
            xsServerRelease(other);
        }
        xsTimerAfter(req->host, 10, Tick, NULL);
    }''')
    (s.site / 'app.c').write_text(code, encoding='utf8')
    with s.running():
        # Keep supervisor startup messages out of the script's callback trace.
        s.wait('probe ok service=http')
        assert get(s.port, '/touch') == (200, b'ready')
        s.wait('foreign timer rejected')
        s.wait('self timer fired')
    assert s.log().count('self timer fired') == 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    args = parser.parse_args()
    cases = [config_checks, lifecycle, stalled, partial, service_checks, probe_after_dump, reload_checks,
             reload_queue, relative_config, protocols, short_ws_probe, packed, startup_failure, progress, parent_death, startup_timeout,
             retention, chunked, informational, tls_probe, tls_close_delimited, worker_policy, worker_progress,
             stop_backoff, disabled, timer_owner, shutdown_order, init_timers,
             timer_unlink, timer_cancel_pressure, timer_cancel_cross_worker, timer_retirement_pressure,
             init_timer_pressure, init_timer_shutdown]
    if b'xmqtt' in subprocess.check_output([args.exe.resolve(), '--version']):
        cases.append(mqtt)
    for case in cases:
        with tempfile.TemporaryDirectory(prefix='xs-guard-') as root:
            if case(Site(args.exe.resolve(), Path(root))) is False:
                continue
            print('PASS guard', case.__name__, flush=True)


if __name__ == '__main__':
    main()
