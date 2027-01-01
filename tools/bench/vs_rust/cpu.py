"""Run inside the Linux benchmark container after setup."""
import csv
import json
import math
import os
import re
import subprocess as sp
from pathlib import Path
from statistics import median
from time import perf_counter

BIN = Path('/w/bin')
OUT = Path('/w/results')
FILES = ('canada', 'citm_catalog', 'twitter')
QUICK = os.getenv('QUICK') == '1'


def brc():
    with open('/tmp/measurements.txt', 'rb') as f:
        while f.read(8 << 20):
            pass
    expected = None
    with (OUT / 'brc.csv').open('w') as f:
        writer = csv.writer(f)
        writer.writerow(['workers', 'program', 'round', 'seconds'])
        for workers in (1, 4):
            programs = {'brrr': [BIN / 'brrr'], 'bhop': [BIN / 'brc', str(workers)]}
            for name in ('rust', 'rust-checked'):
                if (BIN / name).exists():
                    programs[name] = [BIN / name, 'measurements.txt']
            cmd = ['taskset', '-c', f'0-{workers-1}']
            for name, args in programs.items():
                output = sp.check_output(cmd + args, cwd='/tmp').strip()
                if name == 'bhop':  # do not split station names containing commas
                    output = b'{' + b', '.join(output.splitlines()) + b'}'
                if expected is None:
                    expected = output
                if output != expected or output.count(b'=') != 413:
                    raise ValueError(f'1BRC output mismatch: {workers} workers, {name}')
            samples = {name: [] for name in programs}
            order = list(programs)
            for k in range(1, 1 + (2 if QUICK else 7)):
                for name in order:
                    start = perf_counter()
                    sp.run(cmd + programs[name], cwd='/tmp', stdout=sp.DEVNULL, check=True)
                    duration = perf_counter() - start
                    writer.writerow([workers, name, k, duration])
                    samples[name].append(duration)
                order.reverse()
                f.flush()
            for name, values in samples.items():
                print(f'1BRC {workers} CPU(s) {name}: {median(values):.3f} s', flush=True)


def compare(a, b, typed):
    # Serde's Option serializes absent fields as null; Canada uses f32 pairs.
    if isinstance(a, dict) and isinstance(b, dict):
        return (a.keys() <= b.keys() and
                all(compare(v, b[k], typed) for k, v in a.items()) and
                all(typed and b[k] is None for k in b.keys() - a.keys()))
    if isinstance(a, list) and isinstance(b, list):
        return len(a) == len(b) and all(compare(x, y, typed) for x, y in zip(a, b))
    if isinstance(a, float) and typed:
        return math.isclose(a, b, rel_tol=1e-6)
    return a == b


def json_bench():
    os.chdir('/w/src/json')
    sp.run([BIN / 'json', '0'], check=True)
    for file in FILES:
        source = json.loads(Path(f'data/{file}.json').read_bytes())
        for mode in ('dom', 'struct'):
            output = json.loads(Path(f'{file}-{mode}.json').read_bytes())
            if not compare(source, output, mode == 'struct'):
                raise ValueError(f'JSON round trip mismatch: {file} {mode}')
    trials = '4' if QUICK else '256'
    samples = {}
    with (OUT / 'json.csv').open('w') as f:
        writer = csv.writer(f)
        writer.writerow(['round', 'program', 'file', 'dom_parse', 'dom_write', 'struct_parse', 'struct_write'])
        for k in range(1, 2 if QUICK else 4):
            for name in ('json-benchmark', 'json-checked', 'json'):
                args = [trials] if name == 'json' else ['-n', trials]
                text = sp.check_output(['taskset', '-c', '0', BIN / name, *args], text=True)
                (OUT / f'{name}-{k}.txt').write_text(text)
                rows = {}
                for line in text.splitlines():
                    if name == 'json':
                        file, mode, parse, write = line.split()
                        rows.setdefault(('bhop', file), []).extend([int(parse), int(write)])
                    elif line.startswith('==='):
                        lib = line.split()[1] + ('-checked' if name == 'json-checked' else '')
                    elif line.startswith('data/'):
                        file = Path(line.split()[0]).stem
                        rows[lib, file] = list(map(int, re.findall(r'(\d+) MB/s', line)))
                if len(rows) != (3 if name == 'json' else 6):
                    raise ValueError(text)
                for key, values in rows.items():
                    if len(values) != (3 if key[0].startswith('simd-json') else 4):
                        raise ValueError(text)
                    writer.writerow([k, *key, *values])
                    samples.setdefault(key, []).append(values)
                f.flush()
                print(f'JSON {name} round {k} complete', flush=True)
    print('MB/s: DOM parse, DOM write, struct parse, struct write')
    for key, values in samples.items():
        print(*key, *map(median, zip(*values)))


if __name__ == '__main__':
    brc()
    json_bench()
