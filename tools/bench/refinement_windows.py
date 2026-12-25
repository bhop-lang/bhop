#!/usr/bin/env python3
"""Run from the repo root. Compare the same box-filter workload at native -O3."""
import argparse
from pathlib import Path
import random
import re
from statistics import median
import subprocess

WORK = Path('build/refinement-windows')
SOURCE = Path(__file__).with_suffix('.bhop')


def reference(width):
    half = width // 2
    # Python integers; exploit the half-width query period instead of timing a reference.
    rows = []
    for r in range(32):
        row = [0]
        for x in range(width):
            row.append(row[-1] + ((13 * x + 37 * r) % 256))
        rows.append(row)
    total = 0
    for q in range(half):
        lo, hi = q * 37 % half, half + 1 + q * 83 % half
        count = (300000 + half - 1 - q) // half
        total += count * sum((row[hi] - row[lo]) ** 2 for row in rows)
    return total


def variants(width):
    refined = SOURCE.read_text()
    for number in (1025, 1024, 513, 511):
        replacement = width + (number - 1024) if number >= 1024 else width // 2 + (number - 512)
        refined = refined.replace(str(number), str(replacement))
    plain = re.sub(r'^type Checked = .*;\n', '', refined, flags=re.M)
    plain = plain.replace('w: Checked', 'w: Window').replace(' as Checked;', ';')
    manual = plain.replace('    var result:', f'    assert(w.lo <= w.hi && w.hi <= {width});\n    var result:')
    if 'Checked' in plain or manual == plain:
        raise ValueError('review benchmark variants')
    return {'plain': plain, 'manual': manual, 'refined': refined}


def inspect(exe, symbol):
    asm = subprocess.check_output(['llvm-objdump', '-d', '--no-show-raw-insn', exe], text=True)
    body = re.search(rf'(?ms)^[0-9a-f]+ <_?m0_{symbol}>:\n(.*?)(?:\n\n|\Z)', asm)[1]
    exe.with_suffix('.s').write_text(body)
    print(exe.name, 'index panic call sites:', body.count('<_bhop_panic_index>'))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', default='build/bhopc')
    parser.add_argument('--runs', type=int, default=31)
    parser.add_argument('--asm', action='store_true', help='inspect macOS arm64 with llvm-objdump')
    parser.add_argument('--width', type=int, choices=(128, 256, 512, 1024), default=1024)
    args = parser.parse_args()
    compare(args, WORK, variants(args.width), reference(args.width), 'energy', 300000)


def compare(args, work, sources, expected, symbol, queries, candidate='refined', controls=('plain', 'manual'), compilers=None):
    work.mkdir(exist_ok=True, parents=True)
    samples = {}
    for name, text in sources.items():
        src = work / (name + '.bhop')
        src.write_text(text)
        exe = work / name
        compiler = (compilers or {}).get(name, args.compiler)
        subprocess.run([compiler, 'build', '--opt=3', '-o', exe, src], check=True)
        samples[name] = []
        if args.asm:
            inspect(exe, symbol)
    rng = random.Random(42)
    for trial in range(-3, args.runs):
        for name in rng.sample(list(samples), len(samples)):
            checksum, ns = map(int, subprocess.check_output([work / name], text=True).split())
            if checksum != expected:
                raise ValueError(f'{name}: {checksum} != {expected}')
            if trial >= 0:
                samples[name].append(ns)
    print('checksum:', expected, 'runs per variant:', args.runs)
    for name, times in samples.items():
        mid = median(times)
        mad = median(abs(t - mid) for t in times)
        print(f'{name}: {mid / 1e6:.3f} ms (MAD {mad / 1e6:.3f}), {mid / queries:.2f} ns/query')
    for base in controls:
        delta = 1 - median(samples[candidate]) / median(samples[base])
        print(f'{candidate} time reduction vs {base}: {delta:+.1%}')


if __name__ == '__main__':
    main()
