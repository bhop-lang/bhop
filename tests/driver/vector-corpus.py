"""Generate and run the larger vectorization usability matrix (see docs/vectorization.md)."""
import argparse
import collections
from fnmatch import fnmatchcase
import json
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile

from vector_cases import cases


# Small exact inputs for non-byte arithmetic; exercise signed values as well.
def samples():
    lengths = [0, 1, 2, 3, 7, 8, 9, 15, 16, 17, 30, 31, 32, 33, 47, 48, 49, 63, 64, 65, 95, 96, 97, 127, 128, 129, 255, 256, 257]
    keys = [(0, 255), (255, 0), (128, 128), (48, 58), (32, 127), (65, 91), (9, 13), (254, 255)]
    for i, n in enumerate(lengths):
        yield n, i % 16, *keys[i % len(keys)], 0
    for i in range(16):
        yield 257, i, *keys[i % len(keys)], 0
    for pattern in (1, 2, 3, 4):
        for n in (16, 33, 129):
            yield n, n % 16, 48, 58, pattern


def expected(case, sample):
    n, offset, p, q, pattern = sample
    a = [((i+offset)*193+7) % 256 for i in range(n)]
    b = [((i+offset)*29+17) % 256 for i in range(n)]
    if pattern == 1: a = [p] * n
    if pattern == 2: a = [q] * n
    if pattern == 3: a = [p if i % 2 else q for i in range(n)]
    if pattern == 4: a = [q] * (n-1) + [p]
    if case.dtype != 'u8':
        bias = 0 if case.dtype.startswith('u') else 16
        a, b = ([x % 32 - bias for x in seq] for seq in (a, b))
    value = case.oracle(a, b, p, q)
    if not case.outputs:
        return [173] + value + [173]
    return [value] if case.outputs == 1 else list(value)


def program(batch):
    dtype = batch[0].dtype
    bias = 0 if dtype.startswith('u') else 16
    calls = []
    for case in batch:
        call = f'{case.name}(a[off..stop], b[off..stop], p, q'
        if case.outputs == 0:
            calls.append(f'''    {{
        var outbuf = [259]u8{{}};
        for (i in 0..(n+2)) {{ outbuf[i] = 173; }}
        {call}, mut outbuf[1..(n+1)]);
        for (i in 0..(n+2)) {{ emit(outbuf[i] as i64); }}
    }}''')
        elif case.outputs == 1:
            calls.append(f'    emit({call}));')
        else:
            names = 'uvw'[:case.outputs]
            outputs = ' '.join(f'emit({v});' for v in names)
            calls.append(f'    {{ let ({", ".join(names)}) = {call}); {outputs} }}')
    init = 'a[i] = x; b[i] = y;' if dtype == 'u8' else (
        f'a[i] = (((x as i64) % 32) - {bias}) as {dtype}; b[i] = (((y as i64) % 32) - {bias}) as {dtype};')
    scenarios = '\n'.join('    run(' + ', '.join(map(str, s)) + ');' for s in samples())
    return ('import "std/io";\n' + '\n'.join(c.source() for c in batch) + f'''
@noinline fn emit(v: i64) {{ io.print("{{}}\\n", v); }}
@noinline fn run(n: i64, off: i64, p: u8, q: u8, pattern: i64) {{
    let stop = off+n;
    var a = [272]{dtype}{{}};
    var b = [272]{dtype}{{}};
    for (i in off..stop) {{
        var x = ((i*193+7) & 255) as u8;
        let y = ((i*29+17) & 255) as u8;
        if (pattern == 1) {{ x = p; }}
        if (pattern == 2) {{ x = q; }}
        if (pattern == 3) {{ x = if ((i-off)%2 == 0) q else p; }}
        if (pattern == 4) {{ x = if (i == stop-1) p else q; }}
        {init}
    }}
''' + '\n'.join(calls) + '\n}\npub fn main() {\n' + scenarios + '\n}\n')


def check(exe, batch):
    run = sp.run([exe], stdout=sp.PIPE, text=True, timeout=90)
    results = iter(run.stdout.splitlines())
    for sample in samples():
        for case in batch:
            want = expected(case, sample)
            got = [next(results, None) for _ in want]
            if got != list(map(str, want)):
                raise SystemExit(f'{exe}: {case.name} {sample}: expected {want}, got {got}')
    if run.returncode or next(results, None) is not None:
        raise SystemExit(f'{exe}: invalid output or exit status {run.returncode}')


def observe(args, batch, root, index):
    src = root / f'matrix{index}.bhop'
    src.write_text(program(batch))
    build = ['build', src, '--opt=3', '--verify-lir']
    exe = root / 'native'
    sp.run([args.compiler, *build, '-o', exe], check=True)
    check(exe, batch)
    if args.wasm:
        runner = Path(__file__).resolve().parents[1] / 'runner' / 'bhopc-wasm64.py'
        exe = root / 'web'
        sp.run([sys.executable, runner, *build, '-o', exe], check=True,
               env=dict(os.environ, BHOPC=str(Path(args.compiler).resolve())))
        check(exe, batch)
    reports = collections.defaultdict(list)
    cmd = [args.compiler, *build, '--target=aarch64-linux', '--optimization-report=json', '--emit-obj', root / 'arm.o']
    result = sp.run(cmd, stderr=sp.PIPE, text=True)
    if result.returncode:
        sys.stderr.write(result.stderr)
        result.check_returncode()
    for line in result.stderr.splitlines():
        row = json.loads(line)
        name = row['function'].rsplit('.', 1)[-1]
        reports[name].append({k: row[k] for k in ('header', 'status', 'reason')})
    for case in batch:
        rows = reports[case.name]
        helper = reports[case.name + '_inner']
        yield dict(name=case.name, family=case.family, required=case.required,
                   vectorized=any(r['status'] == 'vectorized' for r in rows),
                   helper_required=case.helper_required,
                   helper_vectorized=any(r['status'] == 'vectorized' for r in helper),
                   observations=rows, helper=helper)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', default='build/bhopc')
    parser.add_argument('--case', default='*', help='glob over case names')
    parser.add_argument('--list', action='store_true')
    parser.add_argument('--baseline', action='store_true', help='record missed SIMD without failing; always check results')
    parser.add_argument('--wasm', action='store_true', help='also run through the Node host')
    parser.add_argument('--json', type=Path, help='save per-case ARM64 report evidence')
    parser.add_argument('--sources', type=Path, help='keep generated .bhop programs here')
    args = parser.parse_args()
    selected = [c for c in cases() if fnmatchcase(c.name, args.case)]
    if not selected:
        parser.error('no matching cases')
    if len(set(c.name for c in selected)) != len(selected):
        parser.error('duplicate case names')
    if args.list:
        print('\n'.join(c.name for c in selected))
        return
    groups = collections.defaultdict(list)
    for case in selected:
        groups[case.family, case.dtype].append(case)
    records = []
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        if args.sources:
            args.sources.mkdir(parents=True, exist_ok=True)
        for (family, dtype), group in groups.items():
            start = len(records)
            for i in range(0, len(group), 40):
                batch = group[i:i+40]
                if args.sources:
                    (args.sources / f'{family}_{dtype}_{i}.bhop').write_text(program(batch))
                try:
                    records.extend(observe(args, batch, root, len(records)))
                except (sp.SubprocessError, SystemExit):
                    print(f'Failed batch: {batch[0].name} .. {batch[-1].name}', file=sys.stderr)
                    raise
            hits = sum(r['vectorized'] for r in records[start:])
            summary = f'{family:14} {dtype:4} {hits:3}/{len(group)} vectorized'
            if family in ('nested_call', 'chunk'):
                helpers = sum(r['helper_vectorized'] for r in records[start:])
                helper_count = sum(bool(c.helper) for c in group)
                summary += f'; {helpers}/{helper_count} helper bodies vectorized'
            print(summary, flush=True)
    if args.json:
        args.json.write_text(json.dumps(records, indent=2) + '\n')
    missed = [r['name'] for r in records if r['required'] and not r['vectorized']]
    missed.extend(r['name'] + '_inner' for r in records if r['helper_required'] and not r['helper_vectorized'])
    total = sum(r['vectorized'] for r in records)
    print(f'{len(records)} kernels x {len(list(samples()))} inputs passed; '
          f'{total} kernels with reported SIMD; {len(missed)} required SIMD misses')
    if missed:
        print(' '.join(missed))
        if not args.baseline:
            raise SystemExit(1)


if __name__ == '__main__':
    main()
