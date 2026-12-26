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


def built_maze(source, *, byte_edges=False, padded=False, manual=False, recheck=False):
    # Check the full-width input before any narrowing, including unreachable rows.
    if manual:
        check = 'fn cell(n: usize) usize { assert(n < 99); return n; }'
        size = '    assert(count == 99);'
    else:
        check = '''type Cell = usize where (self < 99);
fn cell(n: usize) usize { return n as Cell; }'''
        size = '    _ = count as MazeSize;'
        check = 'type MazeSize = usize where (self == 99);\n' + check
    text = replace(source, 'fn next_usize(', check + '\n\nfn next_usize(')
    text = replace(text, '    let start = next_usize(tokens, mut pos);',
                   size + '\n    let start = cell(next_usize(tokens, mut pos));')
    text = replace(text, 'let goal = next_usize(tokens, mut pos);', 'let goal = cell(next_usize(tokens, mut pos));')
    text = replace(text, 'row.push(next_usize(tokens, mut pos));',
                   'row.push(cell(next_usize(tokens, mut pos))' + (' as u8' if byte_edges else '') + ');')
    if byte_edges:
        text = text.replace('[]List[usize]', '[]List[u8]').replace('List[List[usize]]', 'List[List[u8]]')
        text = replace(text, 'var row = List[usize]', 'var row = List[u8]')
        text = replace(text, 'for (v in edges[u]) {', 'for (raw in edges[u]) {\n            let v = raw as usize;')
    if padded:
        text = replace(text, 'import "std/seq";', '')
        text = replace(text, 'var parent = seq.filled(edges.len(), usize.MAX);', '''var parent = [256]usize{};
    for (i in 0..parent.len()) { parent[i] = usize.MAX; }''')
    if recheck:
        text = replace(text, 'let v = raw as usize;', 'let v = cell(raw as usize);')
    return text


def compact_maze(source, **options):
    # Zero means unseen. A visited entry stores the predecessor plus one.
    # Keep the arithmetic checked; all real cells and their successors fit.
    text = built_maze(source, byte_edges=True, **options)
    text = replace(text, 'import "std/seq";', '')
    text = replace(text, 'var parent = seq.filled(edges.len(), usize.MAX);', 'var parent = [256]u8{};')
    text = replace(text, 'parent[start] = start;', 'parent[start] = (start + 1) as u8;')
    text = replace(text, 'u, parent[u]', 'u, (parent[u] as usize) - 1')
    text = replace(text, 'at = parent[at];', 'at = (parent[at] as usize) - 1;')
    text = replace(text, 'parent[v] == usize.MAX', 'parent[v] == 0')
    return replace(text, 'parent[v] = u;', 'parent[v] = (u + 1) as u8;')


def fifo_maze(source, **options):
    # Mark before enqueue: each vertex enters this non-wrapping FIFO once.
    # Keep ordinary checked indexing even though the 99 slots suffice.
    text = compact_maze(source, **options)
    text = replace(text, 'var queue = Deque[usize].new();', '''var queue = [99]u8{};
    var head: usize = 0;
    var tail: usize = 1;''')
    text = replace(text, 'queue.push_back(start);', 'queue[0] = start as u8;')
    text = replace(text, 'let u = queue.pop_front() ?? break;', '''if (head == tail) { break; }
        let u = queue[head] as usize;
        head += 1;''')
    return replace(text, 'queue.push_back(v);', 'queue[tail] = raw;\n                tail += 1;')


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
    if maze and args.construction:
        variants = {
            'original': source, 'refined': variants['refined'],
            'built': built_maze(source), 'byte': built_maze(source, byte_edges=True),
            'padded': built_maze(source, padded=True),
            'byte_padded': built_maze(source, byte_edges=True, padded=True),
            'manual_padded': built_maze(source, byte_edges=True, padded=True, manual=True),
            'rechecked': built_maze(source, byte_edges=True, padded=True, recheck=True),
            'compact': compact_maze(source), 'compact_manual': compact_maze(source, manual=True),
            'compact_recheck': compact_maze(source, recheck=True),
            'fifo': fifo_maze(source), 'fifo_manual': fifo_maze(source, manual=True),
            'fifo_recheck': fifo_maze(source, recheck=True),
        }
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
        names = list(variants)[1:] if args.construction else ('refined', 'fixed_refined')
        for name in names:
            cases = bad_inputs
            if args.construction and name != 'refined':
                # Out-of-range goal and unreachable neighbor that would wrap to 0.
                cases += (b'99 0 99 1\n' + b'0\n' * 99, b'99 0 0 1\n' + b'0\n' * 98 + b'1 256\n')
            for bad in cases:
                result = subprocess.run([work / name], input=bad, capture_output=True, timeout=10)
                panic = b'panic[assert-failed]' if 'manual' in name else b'panic[invalid-argument]'
                if not result.returncode or panic not in result.stderr:
                    raise ValueError(f'{name}: missing maze contract panic')
        if args.construction:
            # Full queue, duplicate edges, self-loop, no path, and start == goal.
            row = ('101 0 1 ' + ' '.join(map(str, range(99))) + '\n').encode()
            for graph in (b'99 0 98 2\n' + row + b'0\n' * 98,
                          b'99 0 98 2\n' + b'0\n' * 99, b'99 98 98 2\n' + b'0\n' * 99):
                reference = None
                for name in variants:
                    out = subprocess.check_output([work / name], input=graph, timeout=10).splitlines()
                    signature = (out[:-1], out[-1].split()[0])
                    if reference is None:
                        reference = signature
                    elif signature != reference:
                        raise ValueError(f'{name}: boundary graph mismatch')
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
    parser.add_argument("--construction", action="store_true", help="compare BFS validation at input vs traversal")
    parser.add_argument('--asm', action='store_true', help='inspect macOS ARM64 with llvm-objdump')
    args = parser.parse_args()
    if min(args.runs, args.solves) < 1:
        parser.error('runs and solves must be positive')
    for case in (('bfs',) if args.construction else ('bfs', 'graph')):
        run(case, args)
