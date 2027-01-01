"""Run native semantics, cross-compile ARM64 and check the actual vector loops.
Use --baseline for a pre-report compiler (record only, no codegen expectations).
"""
import argparse
import json
from pathlib import Path
import re
import subprocess as sp
import tempfile

SRC = Path(__file__).with_suffix('.bhop')
COUNTS = 'count_each count_pair count_range count_while count_if_expr count_mod count_control count_literal count_offset range_lt range_literal range_expr range_helper'.split()
SEARCHES = ['first_eq', 'first_escape']


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--compiler', default='build/bhopc')
    p.add_argument('--objdump', default='llvm-objdump')
    p.add_argument('--baseline', action='store_true')
    args = p.parse_args()
    build = [args.compiler, 'build', str(SRC), '--opt=3', '--verify-lir']
    with tempfile.TemporaryDirectory() as td:
        exe = Path(td) / 'forms'
        obj = Path(td) / 'forms.o'
        sp.run([*build, '-o', exe], check=True)
        assert sp.check_output([exe], text=True) == 'checks passed\n'
        arm = [*build, '--target=aarch64-linux', '--emit-obj', obj]
        sp.run(arm, check=True)
        raw = obj.read_bytes()
        asm = sp.check_output([args.objdump, '-d', obj], text=True)
        if not args.baseline:
            for jobs in (1, 4):
                run = sp.run([*arm, '--optimization-report=json', f'--jobs={jobs}'],
                             stderr=sp.PIPE, text=True, check=True)
                rows = [json.loads(line) for line in run.stderr.splitlines()]
                assert obj.read_bytes() == raw, 'report changed codegen'
                if jobs == 1:
                    reference = rows
                else:
                    assert rows == reference, 'report order depends on jobs'
            assert any(row['status'] == 'scalar' for row in rows)
            assert any(row['status'] == 'explicit' for row in rows)
            assert all(row['function'] and row['path'] and row['reason'] for row in rows)
    functions = re.split(r'(?m)^\w+ <([^>]+)>:\n', asm)
    bodies = dict(zip(functions[1::2], functions[2::2]))
    for name in COUNTS + SEARCHES + ['vector_escape', 'xor_contract', 'dot_contract', 'dot_assert']:
        body = next(v for k, v in bodies.items() if k == name or k.endswith('.' + name) or k.endswith('_' + name))
        # Check actual vector comparisons / arithmetic, not just Q-register moves.
        vector = re.search(r'\b(?:cm(?:eq|hi|hs)|umull|eor)(?:\.\w+)?\s+v\d+', body) is not None
        print(f'{name:20s}', 'SIMD' if vector else 'scalar')
        if not args.baseline:
            assert vector, name
            if name in COUNTS + SEARCHES:
                assert any(row['function'].endswith(name) and row['status'] == 'vectorized'
                           for row in rows), name


if __name__ == '__main__':
    main()
