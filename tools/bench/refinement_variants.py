#!/usr/bin/env python3
"""Differential matrix probes. Assembly inspection is optional, never an oracle."""
import argparse
from pathlib import Path
import re
from statistics import median
import subprocess

WORK = Path('build/refinement-variants')
SOURCE = Path(__file__).with_name('refinement_matmul.bhop').read_text()


def matrix(n=64, seed=0, order='normal', guard='contract'):
    size = n * 8
    code = SOURCE.replace('512', str(size)).replace('[8192]', f'[{16*size}]')
    code = code.replace('0..64 as', f'0..{n} as').replace('acc: u32 = 0', f'acc: u32 = {seed}')
    for axis in 'rc':
        offset = f'{n}*{axis}'
        index = f'k+{offset}' if order in ('both', axis) else f'{offset}+k'
        code = code.replace(f'64*{axis}+k', index)
    if guard != 'contract':
        code = code.replace(f' where (self.len() == {size})', '')
        join = ' || ' if guard == 'combined' else ') { return; }\n    if ('
        code = code.replace('    for (r', f'    if (a.len() != {size}{join}bt.len() != {size}) {{ return; }}\n    for (r')
    # Keep output conversion in range even for longer dots. Verify every
    # output of every distinct input block outside the timed loop.
    code = code.replace('>> 14', '>> 16')
    code = code.replace('    var total:', '''    for (block in 0..16 as usize) {
        let start = block * SIZE;
        matmul(a[start..start+SIZE], bt[..], mut output[..]);
        for (v in output) { io.print("{} ", v); }
    }
    var total:'''.replace('SIZE', str(size)))
    a = [(13*i + i//64) % 256 for i in range(16*size)]
    b = [(17*i + i//16) % 256 for i in range(size)]
    ref = [(seed + 8192 + sum(a[i+k]*b[j+k] for k in range(n))) >> 16
           for i in range(0, len(a), n) for j in range(0, size, n)]
    return code, ref + [sum(ref)*512]


def cases():
    yield 'original', matrix()
    for order in ('r', 'c', 'both'):
        yield 'commute-'+order, matrix(order=order)
    yield 'seed', matrix(seed=65537)
    for guard in ('separate', 'combined'):
        yield guard, matrix(guard=guard)
    for n in (63, 65, 96, 127, 128):
        yield str(n), matrix(n)
    yield 'mixed', matrix(97, 65537, 'both', 'combined')


def neon(exe):
    asm = subprocess.check_output(['llvm-objdump', '-d', '--no-show-raw-insn', exe], text=True)
    body = re.search(r'(?ms)^[0-9a-f]+ <_?m0_matmul>:\n(.*?)(?:\n\n|\Z)', asm)[1]
    exe.with_suffix('.s').write_text(body)
    return bool(re.search(r'\b(?:umull2?|umlal2?|udot)\b.*\bv\d+', body))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', default='build/bhopc')
    parser.add_argument('--runs', type=int, default=1)
    parser.add_argument('--asm', action='store_true')
    parser.add_argument('--opt', type=int, default=3)
    args = parser.parse_args()
    WORK.mkdir(parents=True, exist_ok=True)
    for name, (source, expected) in cases():
        exe = WORK / name
        src = exe.with_suffix('.bhop')
        src.write_text(source)
        subprocess.run([args.compiler, 'build', f'--opt={args.opt}', '-o', exe, src], check=True)
        times = []
        for _ in range(args.runs):
            *actual, elapsed = map(int, subprocess.check_output([exe]).split())
            if actual != expected:
                raise ValueError(f'{name}: matrix output or checksum mismatch')
            times.append(elapsed)
        print(name, 'ok', f'{median(times)/1e6:.3f} ms', f'NEON={neon(exe)}' if args.asm else '')


if __name__ == '__main__':
    main()
