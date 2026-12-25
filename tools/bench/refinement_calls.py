#!/usr/bin/env python3
"""Paired native comparison against a saved compiler, using identical sources."""
import argparse
from pathlib import Path
import re
from refinement_windows import compare
from refinement_chunks import variants as chunks
from refinement_packets import variants as packets


def workloads():
    queries = 1048576
    for start in (64, 4096):
        n = queries if start == 64 else 32768
        total = n // 2 * sum((13*i % 256) * ((i+17) % 256) for size in (start, start+64) for i in range(size))
        yield f'dot-{start}', chunks(start, 64, n)['static'], total, 'dot', n
    source = packets(False)['slice']
    total = 4000 * sum((13*i + 7*r) % 256 for r in range(64) for i in range(4*(r+1)))
    yield 'packet-control', source, total, 'checksum', 256000
    # Same ring, two frame sizes and a checked sum, with no length load.
    framed = source.replace('p: []u8', 'p: []u8 where (self.len() <= 128 && self.len() % 64 == 0)').replace(
        'for (byte in p) { sum +%= byte', 'for (i in 0..p.len()) { sum += p[i]').replace(
        'ring[q & 63].length', '64 + (q & 64)').replace('length = 4 * (r + 1)', 'length = 256')
    total = 2000 * sum((13*i + 7*r) % 256 for r in range(64) for size in (64, 128) for i in range(size))
    yield 'packet-chunks', framed, total, 'checksum', 256000
    # Every seed permutes full periods of the same 16-entry palette.
    table = Path(__file__).with_name('refinement_elements.bhop').read_text()
    total = 16384 * (1024 // 16) * sum(7 * i for i in range(16))
    yield 'elements', table, total, 'remap', 16384 * 1024
    heap = table.replace('var table = [32]usize{};', 'var table = List[usize].with_capacity(32);').replace(
        'table[j] = (a[j] as Lane) as usize;', 'table.push((a[j] as Lane) as usize);')
    yield 'heap-elements', heap, total, 'remap', 16384 * 1024


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--baseline', required=True)
    parser.add_argument('--compiler', default='build/bhopc')
    parser.add_argument('--runs', type=int, default=31)
    parser.add_argument('--asm', action='store_true')
    args = parser.parse_args()
    for name, source, expected, symbol, count in workloads():
        print(name)
        work = Path('build/refinement-calls') / name
        compare(args, work, {'before': source, 'after': source}, expected, symbol, count,
                'after', ('before',), compilers={'before': args.baseline})
        if args.asm:
            for version in ('before', 'after'):
                asm = (work / f'{version}.s').read_text().split('bl\t')[0]
                print(version, 'conditional branches:', len(re.findall(r'\s(?:b\.\w+|cbn?z|tbn?z)\s', asm)))
