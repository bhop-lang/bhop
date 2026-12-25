#!/usr/bin/env python3
"""Compare indexing contracts in the existing BFS maze and graph churn workloads."""
import argparse
from pathlib import Path
import random
import re
from statistics import median
import subprocess
import time

from bfs_compare import EXPECTED_PATH_LEN, maze_input
from graph_compare import expected

HERE = Path(__file__).parent
WORK = Path('build/refinement-apps')


def replace(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f'workload changed: expected one {old!r}')
    return source.replace(old, new)


def maze_variants(source):
    # Keep the queue, adjacency lists, path and traversal order unchanged.
    # Compare fixed parent storage separately from the cost of proving indices.
    allocation = '    var parent = seq.filled(edges.len(), usize.MAX);'
    fixed_storage = """    var parent = [99]usize{};
    for (i in 0..parent.len()) { parent[i] = usize.MAX; }"""
    fixed = replace(source, allocation, '    assert(edges.len() == 99);\n' + fixed_storage)
    fixed = replace(fixed, 'import "std/seq";', '')
    manual = replace(fixed, '    queue.push_back(start);', '    assert(start < edges.len());\n    queue.push_back(start);')
    manual = replace(manual, '        if (record)', '        assert(u < 99);\n        if (record)')
    manual = replace(manual, '            if (parent[v]', '            assert(v < 99);\n            if (parent[v]')
    refined = replace(fixed, '    assert(edges.len() == 99);\n', '')
    refined = replace(refined, 'fn bfs(edges: []List[usize], start: usize,', '''type Cell = usize where (self < 99);
fn bfs(edges: []List[usize] where (self.len() == 99), start: usize where (self < edges.len()),''')
    refined = replace(refined, 'let u = queue.pop_front() ?? break;', 'let u = ((queue.pop_front() ?? break) as Cell) as usize;')
    refined = replace(refined, 'for (v in edges[u]) {', 'for (raw in edges[u]) {\n            let v = (raw as Cell) as usize;')
    def dynamic(text):
        return 'import "std/seq";\n' + replace(text, fixed_storage, allocation)

    return {'original': source, 'manual': dynamic(manual), 'refined': dynamic(refined),
            'fixed': fixed, 'fixed_manual': manual, 'fixed_refined': refined}


def ring_variants(source):
    # Only borrow the ID table for a read-only phase; g remains mutable.
    # Never assume that a NodeId is valid after removal or reinsertion.
    steps = '    let steps = [_]usize{ 1, 17, 257 };'
    plain = replace(source, steps + '\n', '')
    helpers = ''
    for name in ('connect_ring', 'repair_ring'):
        start = plain.index('    for (i in 0..N) {\n        for (step in steps)')
        end = plain.index('\n    }', start) + len('\n    }')
        helpers += f'@noinline\nfn {name}(g: mut collections.Graph[u64], ids: []collections.NodeId) {{\n{steps}\n'
        helpers += plain[start:end] + '\n}\n\n'
        plain = plain[:start] + f'    {name}(mut g, ids);' + plain[end:]
    plain = replace(plain, 'pub fn main()', helpers + 'pub fn main()')
    param = 'ids: []collections.NodeId'
    if plain.count(param) != 2 or 'const N: usize = 49152;' not in plain:
        raise ValueError('review graph size and slice parameters')
    manual = plain.replace(param + ') {', param + ') {\n    assert(ids.len() == N);')
    refined = plain.replace(param, param + ' where (self.len() == 49152)')
    return {'original': source, 'slice': plain, 'manual': manual, 'refined': refined}


def run(case, args):
    maze = case == 'bfs'
    source = (HERE / case / 'main.bhop').read_text()
    variants = maze_variants(source) if maze else ring_variants(source)
    work = WORK / case
    work.mkdir(parents=True, exist_ok=True)
    for name, text in variants.items():
        src = work / (name + '.bhop')
        src.write_text(text)
        subprocess.run([args.compiler, 'build', '--opt=3', '-o', work / name, src], check=True)
        if args.asm:
            asm = subprocess.check_output(['llvm-objdump', '-d', '--no-show-raw-insn', work / name], text=True)
            (work / (name + '.s')).write_text(asm)
            symbols = ('bfs',) if maze else ('connect_ring', 'repair_ring')
            for symbol in symbols:
                match = re.search(rf'(?ms)^[0-9a-f]+ <_?m0_{symbol}>:\n(.*?)(?:\n\n|\Z)', asm)
                if match:
                    print(name, symbol, 'index panic sites:', match[1].count('<_bhop_panic_index>'))
    data = maze_input(args.solves) if maze else None
    if maze:
        # Wrong size, invalid start, then a reachable invalid neighbor.
        bad_inputs = (b'1 0 0 1\n0\n', b'99 99 0 1\n' + b'0\n' * 99,
                      b'99 0 1 1\n1 99\n' + b'0\n' * 98)
        for name in ('refined', 'fixed_refined'):
            for bad in bad_inputs:
                result = subprocess.run([work / name], input=bad, capture_output=True, timeout=10)
                if not result.returncode or b'panic[invalid-argument]' not in result.stderr:
                    raise ValueError(f'{name}: missing maze contract panic')
    else:
        answer = expected('ring')
    trace = None
    times = {key: [] for key in variants}
    rng = random.Random(42)
    for trial in range(-2, args.runs):
        order = list(variants)
        if trial != -2:
            rng.shuffle(order)
        for key in order:
            start = time.perf_counter_ns()
            output = subprocess.check_output([work / key], input=data, timeout=60)
            ns = time.perf_counter_ns() - start
            if maze:
                *rows, last = output.splitlines()
                if trace is None:
                    trace = rows
                total, seconds, nanos = map(int, last.split())
                if rows != trace or total != EXPECTED_PATH_LEN * args.solves:
                    raise ValueError(f'{key}: BFS trace or total mismatch')
                ns = seconds * 10**9 + nanos
            elif tuple(map(int, output.split())) != answer:
                raise ValueError(f'{key}: graph snapshot mismatch')
            if trial >= 0:
                times[key].append(ns / 1e6)
    for key, samples in times.items():
        mid = median(samples)
        mad = median(abs(x-mid) for x in samples)
        print(f'{case} {key}: {mid:.3f} ms (MAD {mad:.3f})')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', default='build/bhopc')
    parser.add_argument('--runs', type=int, default=31)
    parser.add_argument('--solves', type=int, default=50000)
    parser.add_argument('--asm', action='store_true', help='inspect macOS ARM64 with llvm-objdump')
    args = parser.parse_args()
    if min(args.runs, args.solves) < 1:
        parser.error('runs and solves must be positive')
    for case in ('bfs', 'graph'):
        run(case, args)
