#!/usr/bin/env python3
"""Native refinement experiment. Run from the repository root after make compiler."""
import argparse
from pathlib import Path
import random
import re
from statistics import median
import subprocess
import time

from backends import bhop_commands, styled_source

WORK = Path('build/refinement-bench')
CASES = {'held-karp': 160, 'floyd-warshall': 70136, 'matrix-chain': 348790}
MODES = ('plain', 'manual', 'local', 'signature')


def variant(source, mode):
    if mode == 'plain':
        return source
    # Keep every algorithm and the benchmark timer unchanged. The manual
    # control checks the same facts without declaring a type.
    start = 'fn cost(i: usize, j: usize) i32 {'
    split = '''fn(low, k) =>
                math.min[i32](low, costs[i][k] + costs[k + 1][j] + scale * dims[k + 1])'''
    if source.count(start) != 1 or source.count(split) != 1:
        raise ValueError('functional benchmark changed; review variant construction')
    if mode == 'manual':
        head = start + '\n    assert(i < 96); assert(j < 96);\n   '
        check = 'assert(k < 111); let s = k;'
    else:
        head = 'type Node = distinct usize where (self < 96);\n'
        if mode == 'signature':
            for args in ('i, j', '0, j + 1', 'k + 1, j + 1', 'j + 1, 0'):
                call = f'cost({args})'
                if source.count(call) != 1:
                    raise ValueError(f'expected one {call}')
                a, b = args.split(', ')
                source = source.replace(call, f'cost(({a}) as Node, ({b}) as Node)')
            head += '''fn cost(a: Node, b: Node) i32 {
    let i = a as usize;
    let j = b as usize;
   '''
        else:
            head += '''fn cost(a: usize, b: usize) i32 {
    let i = (a as Node) as usize;
    let j = (b as Node) as usize;
   '''
        source = source.replace('fn matrix_chain()',
                                'type Split = distinct usize where (self < 111);\nfn matrix_chain()')
        check = 'let s = (k as Split) as usize;'
    return source.replace(start, head).replace(split, '''fn(low, k) {
                %s
                return math.min[i32](low, costs[i][s] + costs[s + 1][j] + scale * dims[s + 1]);
            }''' % check)


def inspect(exe):
    asm = subprocess.check_output(['llvm-objdump', '-d', '--no-show-raw-insn', exe], text=True)
    exe.with_suffix('.s').write_text(asm)
    # Count the straight-line fast path only, not embedded panic strings.
    functions = dict(re.findall(r'(?ms)^[0-9a-f]+ <([^>]+)>:\n(.*?)(?=\n\n|\Z)', asm))
    for suffix in ('m0_cost', 'bhop_closure_67_9'):
        body = next((v for k, v in functions.items() if k.endswith(suffix)), None)
        if not body:
            raise ValueError(f'{suffix} missing; review symbols in {exe}.s')
        hot = re.split(r'\bret\b', body, maxsplit=1)[0]
        branches = len(re.findall(r'\s(?:b\.\w+|cbn?z|tbn?z)\s', hot))
        print(exe.name, suffix, 'instructions through ret:', len(hot.splitlines()),
              'conditional branches:', branches, 'index panic calls:', body.count('<_bhop_panic_index>'))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', default='build/bhopc')
    parser.add_argument('--builds', type=int, default=5)
    parser.add_argument('--runs', type=int, default=41)
    parser.add_argument('--asm', action='store_true', help='inspect macOS arm64 with llvm-objdump')
    args = parser.parse_args()
    WORK.mkdir(exist_ok=True, parents=True)
    source = styled_source('algorithms', None, 'functional').read_text()
    commands = {}
    for mode in MODES:
        path = WORK / (mode + '.bhop')
        path.write_text(variant(source, mode))
        cmd = bhop_commands(args.compiler, path, WORK, ['native'])['bhop-native']
        cmd[-1] = str(WORK / mode)
        commands[mode] = cmd
    rng = random.Random(42)
    for case in ('build', *CASES):
        samples = {mode: [] for mode in MODES}
        build = case == 'build'
        for trial in range(-1 if build else -3, args.builds if build else args.runs):
            for mode in rng.sample(MODES, len(MODES)):
                if build:
                    t = time.perf_counter_ns()
                    subprocess.run(commands[mode], check=True)
                    ns = time.perf_counter_ns() - t
                else:
                    answer, ns = map(int, subprocess.check_output([WORK / mode, case]).split())
                    if answer != CASES[case]:
                        raise ValueError((case, mode, answer))
                if trial >= 0:
                    samples[mode].append(ns)
        print(case, 'median ms', {m: round(median(v)/1e6, 4) for m, v in samples.items()}, flush=True)
    if args.asm:
        for mode in MODES:
            inspect(WORK / mode)


if __name__ == '__main__':
    main()
