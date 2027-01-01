"""Run native semantics, cross-compile ARM64 and check the actual vector loops.
Use --baseline for a pre-report compiler (record only, no codegen expectations).
"""
import argparse
import json
import os
from pathlib import Path
import sys
import re
import subprocess as sp
import tempfile

SRC = Path(__file__).with_suffix('.bhop')
COUNTS = 'count_each count_pair count_range count_while count_if_expr count_mod count_control count_literal count_offset range_lt range_literal range_expr range_helper'.split()
COUNTS += ['count_pair_keys', 'count_mixed', 'count_escape', 'count_two_limits', 'count_interval']
SEARCHES = ['first_eq', 'first_escape', 'first_pair', 'first_mixed', 'first_space', 'first_closed', 'first_except']
# A positive SIMD result alone cannot distinguish three separate reductions
# from a single OR of three lane masks.
FUSED = {'first_pair': 2, 'first_mixed': 2, 'first_escape': 3, 'first_space': 4,
         'count_pair_keys': 2, 'count_mixed': 2, 'count_escape': 3,
         'count_interval': 2, 'first_closed': 2, 'first_except': 2}


def disassemble(objdump, obj):
    asm = sp.check_output([objdump, '-d', obj], text=True)
    functions = re.split(r'(?m)^\w+ <([^>]+)>:\n', asm)
    return dict(zip(functions[1::2], functions[2::2]))


def body_for(bodies, name):
    return next(v for k, v in bodies.items() if k == name or k.endswith(('.' + name, '_' + name)))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--compiler', default='build/bhopc')
    p.add_argument('--objdump', default='llvm-objdump')
    p.add_argument('--baseline', action='store_true')
    p.add_argument('--wasm', action='store_true', help='also run wasm64-web under Node')
    args = p.parse_args()
    build = [args.compiler, 'build', str(SRC), '--opt=3', '--verify-lir']
    with tempfile.TemporaryDirectory() as td:
        exe = Path(td) / 'forms'
        obj = Path(td) / 'forms.o'
        sp.run([*build, '-o', exe], check=True)
        assert sp.check_output([exe], text=True) == 'checks passed\n'
        if args.wasm:
            runner = SRC.parents[1] / 'runner' / 'bhopc-wasm64.py'
            wasm = Path(td) / 'web'
            sp.run([sys.executable, runner, *build[1:], '-o', wasm], check=True,
                   env=dict(os.environ, BHOPC=str(Path(args.compiler).resolve())))
            assert sp.check_output([wasm], text=True) == 'checks passed\n'
        if not args.baseline:
            sp.run([*build, '--target=x86_64-linux', '--emit-obj', obj], check=True)
            x64 = disassemble(args.objdump, obj)
            for name in ['count_control', 'range_lt', 'first_escape']:
                assert 'psubusb' in body_for(x64, name), name
            for name, op in [('count_interval', 'pandn'), ('first_closed', 'pand')]:
                body = body_for(x64, name)
                assert 'pmaxub' in body and re.search(rf'\b{op}\b', body), name
            assert 'pminub' in body_for(x64, 'first_closed')
            for name, arity in FUSED.items():
                body = body_for(x64, name)
                assert len(re.findall(r'\bpor\b', body)) == arity - 1, name
                assert len(re.findall(r'\b(?:pmovmskb|psadbw)\b', body)) == 1, name
        arm = [*build, '--target=aarch64-linux', '--emit-obj', obj]
        sp.run(arm, check=True)
        raw = obj.read_bytes()
        bodies = disassemble(args.objdump, obj)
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
            # Panic tests must retain the fast path they are intended to guard.
            for case, helper in [('multi-input-order', 'multi_sd'), ('multi-product-overflow', 'multi_sd'),
                                 ('scan-bounds', 'scan_x'), ('position-overflow', 'multi_sdc'),
                                 ('masked-bounds', 'mask_c')]:
                fixture = SRC.parents[1] / 'conformance' / '05-expressions' / f'byte-{case}.bhop'
                result = sp.run([args.compiler, 'build', str(fixture), '--opt=3', '--verify-lir',
                                 '--target=aarch64-linux', '--optimization-report=json', '--emit-obj', obj],
                                stderr=sp.PIPE, text=True, check=True)
                assert any(json.loads(line)['reason'] == '__bhop_simd_' + helper
                           for line in result.stderr.splitlines()), case
            for name in ('total_i16', 'total_u16', 'total_i32', 'total_u32'):
                assert ('sadalp' if '_i' in name else 'uadalp') in body_for(bodies, name), name
                assert 'paddq' in body_for(x64, name), name
            last = body_for(bodies, 'last_and_sum')
            assert 'cmhs' in last and 'shrn' in last and 'clz' in last and 'uaddlv' in last
            last = body_for(x64, 'last_and_sum')
            assert all(op in last for op in ('pmaxub', 'pmovmskb', 'bsr', 'psadbw'))
            transitions = body_for(bodies, 'transitions')
            assert 'umull2' in transitions and 'cmeq' in transitions and 'ext' in transitions
            transitions = body_for(x64, 'transitions')
            assert 'pmaddwd' in transitions and 'pcmpeqb' in transitions
            assert 'bsl' in body_for(bodies, 'masked_xor')
            assert 'pandn' in body_for(x64, 'masked_xor')
            products = body_for(bodies, 'shared_products')
            assert len(re.findall(r'\b(?:ldr|ldur)\s+q\d+', products)) == 2
            assert products.count('umull2') == 2 and 'uaddlv' in products
            products = body_for(x64, 'shared_products')
            assert products.count('movdqu') == 2 and products.count('pmaddwd') == 4
            assert body_for(x64, 'scan_xor').count('pslldq') == 4
            assert len(re.findall(r'\bext\b', body_for(bodies, 'scan_xor'))) == 4
            for name in ('shared_counts', 'shared_extrema'):
                arm_body = body_for(bodies, name)
                x64_body = body_for(x64, name)
                assert len(re.findall(r'\b(?:ldr|ldur)\s+q\d+', arm_body)) == 1, name
                assert x64_body.count('movdqu') == 1, name
                assert any(row['function'].endswith(name) and row['status'] == 'vectorized'
                           and row['reason'].startswith('__bhop_simd_multi_') for row in rows), name
                if name == 'shared_counts':
                    assert 'uaddlv' in arm_body and arm_body.count('addv') == 2, name
                    assert x64_body.count('psadbw') == 3 and 'pmaxub' in x64_body, name
                else:
                    assert 'uminv' in arm_body and 'umaxv' in arm_body and re.search(r'\beor\s+v', arm_body), name
                    assert all(op in x64_body for op in ('pminub', 'pmaxub', 'pxor')), name
            assert any(row['status'] == 'scalar' for row in rows)
            assert any(row['status'] == 'explicit' for row in rows)
            assert all(row['function'] and row['path'] and row['reason'] for row in rows)
            assert not any(row['function'].endswith('count_and_sum') and row['status'] == 'vectorized'
                           for row in rows), 'count prefix dropped a live recurrence'
    for name in COUNTS + SEARCHES + ['vector_escape', 'xor_contract', 'dot_contract', 'dot_assert']:
        body = body_for(bodies, name)
        # Check actual vector comparisons / arithmetic, not just Q-register moves.
        vector = re.search(r'\b(?:cm(?:eq|hi|hs)|umull|eor)(?:\.\w+)?\s+v\d+', body) is not None
        print(f'{name:20s}', 'SIMD' if vector else 'scalar')
        if not args.baseline:
            assert vector, name
            if name in ('count_interval', 'first_closed'):
                assert re.search(r'\band\s+v\d+', body) and 'cmhs' in body, name
            if name in FUSED:
                assert len(re.findall(r'\borr\s+v\d+', body)) == FUSED[name] - 1, name
                assert len(re.findall(r'\b(?:umaxv|addv)\b', body)) == 1, name
                assert len(re.findall(r'\b(?:ldr|ldur)\s+q\d+', body)) == 1, name
                if name in ('first_space', 'first_escape', 'count_escape'):
                    assert not re.search(r'\bdup\s+v\d+\.16b,\s+w', body), name
            status = 'explicit' if name == 'vector_escape' else 'vectorized'
            assert any(row['function'].endswith(name) and row['status'] == status
                       for row in rows), name


if __name__ == '__main__':
    main()
