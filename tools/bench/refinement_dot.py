#!/usr/bin/env python3
"""Compare both loop directions and isolate the effect of integer SIMD."""
import argparse
from pathlib import Path
from refinement_windows import compare


def variants(driver):
    refined = Path(__file__).with_suffix('.bhop').read_text()
    refined = refined.replace('0..a.len()', f'0..{driver}.len()')
    plain = refined.replace(' where (self.len() == a.len())', '')
    manual = plain.replace('    var sum:', '    assert(a.len() == b.len());\n    var sum:')
    scalar = refined.replace('@noinline', '@noinline\n@optimize(no_vectorize)')
    if len({refined, plain, manual, scalar}) != 4 or f'0..{driver}.len()' not in plain:
        raise ValueError('review dot benchmark variants')
    return {'plain': plain, 'manual': manual, 'scalar': scalar, 'refined': refined}


def reference():
    total = 0
    prefix = 0
    for i in range(4159):
        prefix = (prefix + i * 16777619 * (i + 17)) % (1 << 32)
        if i >= 4095:
            total += prefix
    return total * 256


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', default='build/bhopc')
    parser.add_argument('--runs', type=int, default=31)
    parser.add_argument('--asm', action='store_true', help='inspect macOS arm64 with llvm-objdump')
    args = parser.parse_args()
    for driver in ('a', 'b'):
        print(f'loop bound: {driver}.len()')
        work = Path('build/refinement-dot') / driver
        sources = variants(driver)
        compare(args, work, sources, reference(), 'dot', 16384)
        if args.asm:
            for name in sources:
                asm = (work / f'{name}.s').read_text()
                print(name, 'NEON mla.4s sites:', asm.count('mla.4s'))
