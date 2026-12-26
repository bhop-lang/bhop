#!/usr/bin/env python3
"""Compare dynamic and contract-proven SIMD dispatch on identical valid inputs."""
import argparse
from pathlib import Path
import re
from refinement_windows import compare


def variants(start, stride, queries):
    template = Path(__file__).with_name('refinement_byte_dot.bhop').read_text()
    dynamic = template.replace('4096 + (q & 63)', f'{start} + (q & {stride})').replace(
        '16384 as usize', f'{queries} as usize')
    static = dynamic.replace('a: []u8,', 'a: []u8 where (self.len() <= 65536 && self.len() % 64 == 0),')
    manual = dynamic.replace('    var sum:', '    assert(a.len() <= 65536 && a.len() % 64 == 0);\n    var sum:')
    if len({dynamic, static, manual}) != 3:
        raise ValueError('review chunk benchmark variants')
    return {'dynamic': dynamic, 'manual': manual, 'static': static}


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', default='build/bhopc')
    parser.add_argument('--runs', type=int, default=31)
    parser.add_argument('--asm', action='store_true', help='inspect macOS arm64 with llvm-objdump')
    args = parser.parse_args()
    for start, queries in [(64, 1048576), (4096, 32768)]:
        work = Path('build/refinement-chunks') / str(start)
        sizes = (start, start + 64)
        print('byte lengths:', sizes)
        expected = queries // 2 * sum((13*i % 256) * ((i+17) % 256) for n in sizes for i in range(n))
        sources = variants(start, 64, queries)
        compare(args, work, sources, expected, 'dot', queries, 'static', ('dynamic', 'manual'))
        if args.asm:
            for name in sources:
                asm = (work / f'{name}.s').read_text().split('bl\t')[0]
                print(name, 'uadalp:', asm.count('uadalp.4s'), 'scalar byte loads:',
                      len(re.findall(r'\sldrb\s', asm)), 'conditional branches:',
                      len(re.findall(r'\s(?:b\.\w+|cbn?z|tbn?z)\s', asm)))
