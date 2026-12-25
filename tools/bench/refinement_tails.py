#!/usr/bin/env python3
"""A/B checked byte dots across compiler builds at and around SIMD boundaries."""
import argparse
from pathlib import Path
import random
from statistics import median
import subprocess


def run(args, delta):
    work = Path('build/refinement-tails') / str(delta)
    work.mkdir(parents=True, exist_ok=True)
    src = work / 'dot.bhop'
    sizes = [64 + delta, 128 + delta]
    text = Path(__file__).with_name('refinement_byte_dot.bhop').read_text()
    text = text.replace('4096 + (q & 63)', f'{sizes[0]} + (q & 64)').replace('16384 as usize', '524288 as usize')
    src.write_text(text)
    expected = 4096 * 64 * sum((i * 13 % 256) * ((i + 17) % 256) for n in sizes for i in range(n))
    samples = {}
    for name, compiler in [('before', args.before), ('after', args.compiler)]:
        subprocess.run([compiler, 'build', '--opt=3', '-o', work / name, src], check=True)
        samples[name] = []
    rng = random.Random(42)
    for trial in range(-3, args.runs):
        for name in rng.sample(list(samples), 2):
            value, ns = map(int, subprocess.check_output([work / name], text=True).split())
            if value != expected:
                raise ValueError(f'{name}: {value} != {expected}')
            if trial >= 0:
                samples[name].append(ns)
    before, after = [median(samples[key]) / 1e6 for key in ('before', 'after')]
    print(f'{sizes} bytes: {before:.3f} -> {after:.3f} ms, {before / after:.2f}x')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--before', required=True, help='compiler built from 37a4bdc')
    parser.add_argument('--compiler', default='build/bhopc')
    parser.add_argument('--runs', type=int, default=31)
    args = parser.parse_args()
    for delta in (-1, 0, 1):
        run(args, delta)
