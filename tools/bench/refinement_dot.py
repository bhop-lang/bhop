#!/usr/bin/env python3
"""Compare both loop directions and isolate the effect of integer SIMD."""
import argparse
from pathlib import Path
from refinement_windows import compare


def variants(driver, checked):
    source = 'refinement_byte_dot.bhop' if checked else 'refinement_dot.bhop'
    refined = Path(__file__).with_name(source).read_text()
    refined = refined.replace('0..a.len()', f'0..{driver}.len()')
    plain = refined.replace(' where (self.len() == a.len())', '')
    manual = plain.replace('    var sum:', '    assert(a.len() == b.len());\n    var sum:')
    scalar = refined.replace('@noinline', '@noinline\n@optimize(no_vectorize)')
    if len({refined, plain, manual, scalar}) != 4 or f'0..{driver}.len()' not in plain:
        raise ValueError('review dot benchmark variants')
    return {'plain': plain, 'manual': manual, 'scalar': scalar, 'refined': refined}


def reference(checked):
    total = 0
    prefix = 0
    for i in range(4159):
        if checked:
            prefix += (i * 13 % 256) * ((i + 17) % 256)
        else:
            prefix = (prefix + i * 16777619 * (i + 17)) % (1 << 32)
        if i >= 4095:
            total += prefix
    return total * 256


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', default='build/bhopc')
    parser.add_argument('--runs', type=int, default=31)
    parser.add_argument('--asm', action='store_true', help='inspect macOS arm64 with llvm-objdump')
    parser.add_argument('--checked', action='store_true', help='checked u8 products accumulated in u32')
    args = parser.parse_args()
    for driver in ('a', 'b'):
        print(f'loop bound: {driver}.len()')
        work = Path('build/refinement-byte-dot' if args.checked else 'build/refinement-dot') / driver
        sources = variants(driver, args.checked)
        compare(args, work, sources, reference(args.checked), 'dot', 16384)
        if args.asm:
            for name in sources:
                asm = (work / f'{name}.s').read_text()
                op = 'uadalp.4s' if args.checked else 'mla.4s'
                print(name, f'NEON {op} sites:', asm.count(op))
