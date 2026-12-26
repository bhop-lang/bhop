#!/usr/bin/env python3
"""Compare indexed packet scans with a manually validated loop and a slice."""
import argparse
from pathlib import Path
from refinement_windows import compare


def variants(framed):
    refined = Path(__file__).with_suffix('.bhop').read_text()
    predicate = 'self.length <= self.data.len()'
    if framed:
        chain = 'self.length <= self.received && self.received <= self.data.len()'
        refined = refined.replace('length: usize;', 'length: usize; received: usize;').replace(
            predicate, chain).replace('length = 4 * (r + 1),', 'length = 4 * (r + 1), received = 193 + r,')
        predicate = chain
    plain = ''.join(line for line in refined.splitlines(True) if not line.startswith('type ValidPacket'))
    plain = plain.replace(' as ValidPacket;', ';').replace('ValidPacket', 'Packet')
    guard = predicate.replace('self.', 'p.')
    manual = plain.replace('    var sum:', f'    assert({guard});\n    var sum:')
    sliced = plain.replace('checksum(p: Packet)', 'checksum(p: []u8)').replace(
        'for (i in 0..p.length) { sum +%= p.data[i]', 'for (byte in p) { sum +%= byte').replace(
        'checksum(ring[q & 63])', 'checksum(ring[q & 63].data[0..ring[q & 63].length])')
    if len({plain, manual, sliced, refined}) != 4:
        raise ValueError('review packet benchmark variants')
    sources = {'plain': plain, 'manual': manual, 'slice': sliced, 'refined': refined}
    if framed:
        sources['split'] = manual.replace(' && ', ');\n    assert(')
        sources['checked_slice'] = manual.replace(
            'for (i in 0..p.length) { sum +%= p.data[i]',
            'for (byte in p.data[0..p.length]) { sum +%= byte')
    return sources


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', default='build/bhopc')
    parser.add_argument('--runs', type=int, default=31)
    parser.add_argument('--asm', action='store_true', help='inspect macOS arm64 with llvm-objdump')
    parser.add_argument('--framed', action='store_true', help='bound payload by received length, then capacity')
    args = parser.parse_args()
    expected = 4000 * sum((13*i + 7*r) % 256 for r in range(64) for i in range(4*(r+1)))
    compare(args, Path('build/refinement-packets'), variants(args.framed), expected, 'checksum', 256000)
