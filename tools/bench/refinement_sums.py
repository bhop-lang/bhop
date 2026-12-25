#!/usr/bin/env python3
"""Checked sums with no source refinements: compare the same code without SIMD."""
import argparse
from pathlib import Path
from refinement_windows import compare


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', default='build/bhopc')
    parser.add_argument('--runs', type=int, default=31)
    parser.add_argument('--asm', action='store_true', help='inspect macOS arm64 with llvm-objdump')
    args = parser.parse_args()
    template = Path(__file__).with_suffix('.bhop').read_text()
    for bits in (8, 16):
        print(f'checked u{bits} sum')
        work = Path('build/refinement-sums') / str(bits)
        checked = template.replace('u16', f'u{bits}').replace('65535', str(2**bits - 1))
        scalar = checked.replace('@noinline', '@noinline\n@optimize(no_vectorize)')
        values = [(i * 131) % (2**bits) for i in range(4160)]
        expected = 256 * sum(sum(values[:n]) for n in range(4096, 4160))
        sources = {'scalar': scalar, 'checked': checked}
        compare(args, work, sources, expected, 'sum_checked', 16384, 'checked', ('scalar',))
        if args.asm:
            for name in sources:
                asm = (work / f'{name}.s').read_text()
                print(name, 'NEON uadalp.4s sites:', asm.count('uadalp.4s'))
