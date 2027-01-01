"""Run the TechEmpower-shaped loads in a private Linux network namespace."""
import csv
import http.client
import json
import os
import re
import subprocess as sp
import time
from collections import defaultdict
from contextlib import contextmanager
from pathlib import Path
from statistics import median

WEB = [('plaintext', 256), ('json', 256)]
DB = [('db', 16), ('fortunes', 16), ('db', 256), ('queries?q=20', 256),
      ('fortunes', 256), ('updates?q=20', 256)]
GROUPS = [(['axum', 'bhop-web'], WEB), (['axum-pg', 'axum-pg-pool', 'bhop-db'], DB)]
QUICK = os.getenv('QUICK') == '1'
ROUNDS = int(os.getenv('ROUNDS', 1 if QUICK else 5))
SECONDS = int(os.getenv('SECS', 1 if QUICK else 5))


def get(path):
    conn = http.client.HTTPConnection('127.0.0.1', 8000, timeout=8)
    try:
        conn.request('GET', '/' + path)
        response = conn.getresponse()
        body = response.read()
        if response.status != 200 or len(body) != int(response.getheader('Content-Length')):
            raise ValueError(f'Bad response to {path}: {response.status}')
        if not response.getheader('Date') or not response.getheader('Server'):
            raise ValueError(f'Missing headers on {path}')
        return json.loads(body) if response.getheader('Content-Type').startswith('application/json') else body
    finally:
        conn.close()


@contextmanager
def start(name, first):
    cmd = ['/w/bin/web', name[5:]] if name.startswith('bhop-') else ['/w/bin/' + name]
    proc = sp.Popen(['taskset', '-c', os.getenv('APP_CPUS', '0,1'), *cmd], stdout=sp.DEVNULL)
    try:
        for _ in range(100):
            if proc.poll() is not None:
                raise RuntimeError(f'{name} exited with {proc.returncode}')
            try:
                get(first)
                break
            except ConnectionRefusedError:
                time.sleep(.05)
        else:
            raise TimeoutError(name)
        yield proc
    finally:
        proc.terminate()
        proc.wait(timeout=5)


def parity():
    fortunes = None
    for names, cases in GROUPS:
        for name in names:
            with start(name, cases[0][0]):
                if cases is WEB:
                    if get('plaintext') != b'Hello, World!' or get('json') != {'message': 'Hello, World!'}:
                        raise ValueError(name)
                    continue
                html = get('fortunes')
                if fortunes is None:
                    fortunes = html
                if html != fortunes or html.count(b'<tr>') != 14 or b'<script>' in html:
                    raise ValueError(f'fortunes mismatch: {name}')
                for path, n in [('db', 1)] + [(f'{p}?q={q}', size) for p in ('queries', 'updates')
                                              for q, size in [('', 1), ('0', 1), ('abc', 1), (3, 3), (20, 20), (501, 500)]]:
                    rows = [get(path)] if path == 'db' else get(path)
                    if len(rows) != n or not all(set(row) == {'id', 'randomNumber'} and
                            all(type(x) is int and 1 <= x <= 10000 for x in row.values()) for row in rows):
                        raise ValueError(f'{name}: {path}')
    print('HTTP parity passed', flush=True)


def load(path, connections, seconds):
    text = sp.check_output(['taskset', '-c', '4,5', 'wrk', '-t2', f'-c{connections}', f'-d{seconds}s',
                            '--timeout', '8', '-s', '/w/report.lua', f'http://127.0.0.1:8000/{path}',
                            '--', '16' if path == 'plaintext' else '1'], text=True, timeout=seconds + 15)
    line = re.search(r'^CSV (.*)$', text, re.M)
    if not line:
        raise ValueError(text)
    requests, micros, p50, p99, errors = map(int, line[1].split())
    if errors or not requests:
        raise ValueError(text)
    return round(requests * 1e6 / micros), p50, p99


def main():
    os.environ.update(POSTGRES_MIN_POOL_SIZE='16', POSTGRES_MAX_POOL_SIZE='16')
    parity()
    samples = defaultdict(list)
    with Path('/w/results/web.csv').open('w') as f:
        writer = csv.writer(f)
        writer.writerow(['server', 'test', 'connections', 'round', 'req_s', 'p50_us', 'p99_us', 'peak_rss_kib'])
        for k in range(1, ROUNDS + 1):
            for names, cases in GROUPS:
                for i in range(len(names)):
                    name = names[(i + k) % len(names)]
                    with start(name, cases[0][0]) as proc:
                        load(cases[0][0], 64, 1)
                        for path, count in cases:
                            base = Path('/proc') / str(proc.pid)
                            (base / 'clear_refs').write_text('5')
                            rate, p50, p99 = load(path, count, SECONDS)
                            peak = re.search(r'VmHWM:\s+(\d+)', (base / 'status').read_text())[1]
                            writer.writerow([name, path, count, k, rate, p50, p99, peak])
                            f.flush()
                            samples[path, count, name].append(rate)
                    print(f'{name} round {k} complete', flush=True)
    for key, values in sorted(samples.items()):
        print(*key, median(values), 'req/s')


if __name__ == '__main__':
    main()
