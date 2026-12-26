#!/usr/bin/env python3
"""Paired native timings including full-output checksum walks, not setup."""
import argparse
from pathlib import Path
from collections import Counter
from refinement_windows import compare


def workloads():
    image = [(i * 19 + i // 64) % 256 for i in range(16384)]
    gray = [(77*r + 150*g + 29*b + 128) // 256
            for r, g, b in zip(image[:12288:3], image[1:12288:3], image[2:12288:3])]
    yield 'rgb', 'grayscale', sum(gray) * 2048, 32768
    blur = [(sum(x*k for x, k in zip(image[i:i+5], (1, 4, 6, 4, 1))) + 8) // 16
            for row in range(16) for i in range(row*260, row*260+256)]
    yield 'blur', 'blur', sum(blur) * 2048, 32768
    total = 0
    for start in range(0, len(image), 1024):
        counts = Counter(image[start:start+1024])
        for value, count in counts.items():
            rank = sum(n for v, n in counts.items() if v <= value)
            total += count * ((rank * 255 + 512) // 1024)
    yield 'histogram', 'equalize', total * 512, 8192
    inputs = [(13*i + i//64) % 256 for i in range(8192)]
    weights = [(17*i + i//16) % 256 for i in range(4608)]

    def layer(x, start, size):
        assert len(x) == 64
        return [(sum(x[j]*weights[p+j] for j in range(64)) + 8192) // 16384
                for p in range(start, start + size*64, 64)]

    rows = [inputs[i:i+64] for i in range(0, len(inputs), 64)]
    yield 'matmul', 'matmul', sum(sum(layer(row, 0, 8)) for row in rows) * 512, 8192
    scores = [layer(layer(row, 0, 64), 4096, 8) for row in rows[:16]]
    yield 'layers', 'activate', sum(map(sum, scores)) * 2048, 32768


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--baseline', required=True)
    parser.add_argument('--compiler', default='build/bhopc')
    parser.add_argument('--runs', type=int, default=31)
    parser.add_argument('--asm', action='store_true')
    args = parser.parse_args()
    for name, symbol, expected, queries in workloads():
        print(name)
        source = Path(__file__).with_name(f'refinement_{name}.bhop').read_text()
        work = Path('build/refinement-vision') / name
        compare(args, work, {'before': source, 'after': source}, expected, symbol, queries,
                'after', ('before',), compilers={'before': args.baseline})
