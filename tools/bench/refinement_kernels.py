#!/usr/bin/env python3
"""Compare identical checked kernels across compilers against integer references."""
import argparse
from pathlib import Path
import re
from refinement_windows import compare


QUERIES = 1 << 20


def workloads():
    image = [(19*i + i//32) % 256 for i in range(16384)]
    pixels = [(sum(image[i:i+64]) + 32) // 64 for i in range(0, len(image), 64)]
    yield 'tiles', 'downsample', sum(pixels) * (QUERIES // len(pixels))
    inputs = [(13*i + i//64) % 256 for i in range(4096)]
    weights = [(17*i + i//16) % 256 for i in range(4096)]
    outputs = [(sum(inputs[r+i] * weights[c+i] for i in range(64)) + 8192) // 16384
               for r in range(0, 4096, 64) for c in range(0, 4096, 64)]
    yield 'dense', 'neuron', sum(outputs) * (QUERIES // len(outputs))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--baseline', required=True)
    parser.add_argument('--compiler', default='build/bhopc')
    parser.add_argument('--runs', type=int, default=31)
    parser.add_argument('--asm', action='store_true')
    args = parser.parse_args()
    for name, symbol, expected in workloads():
        print(name)
        source = Path(__file__).with_name(f'refinement_{name}.bhop').read_text()
        work = Path('build/refinement-kernels') / name
        compare(args, work, {'before': source, 'after': source}, expected, symbol, QUERIES,
                'after', ('before',), compilers={'before': args.baseline})
        if args.asm:
            for version in ('before', 'after'):
                asm = (work / f'{version}.s').read_text()
                print(version, 'scalar byte loads:', len(re.findall(r'\sldrb\s', asm)))
