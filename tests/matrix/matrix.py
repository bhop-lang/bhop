#!/usr/bin/env python3
"""Generate ordinary conformance files and run them with tests/run.py."""

import argparse
import json
import re
import shutil
import sys
import tempfile
from collections import Counter, defaultdict
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import run as harness
from cases import checks
from constants import exact_cases
from conversions import conversions
from spec import ROOT, Spec, require


def write_batch(folder, name, cases):
    runtime = bool(cases[0].runtime)
    imported = any(c.imported for c in cases)
    path = folder / name if imported else folder / (name + '.bhop')
    src = ['// Spec: 2.7, 3.2–3.6, 4.2, 5.3–5.6, 8.4–8.5', '// Milestone: 4']
    if runtime:
        src.append('// expect-stderr:')
        src.extend(f'//   {i} true' for i in range(len(cases)))
    if imported:
        (path / 'values').mkdir(parents=True)
        mod = [c.imported.replace('$', str(i)) for i, c in enumerate(cases) if c.imported]
        (path / 'values' / 'values.bhop').write_text('\n'.join(mod) + '\n', encoding='utf-8')
        src.append('import "values";')
        if not runtime:
            src.append('pub fn main() {}')
    locations = {}
    for i, case in enumerate(cases):
        src.append('// ' + case.name)
        locations[len(src) + 1] = case.name
        line = case.source.replace('$', str(i)).strip()
        if case.error:
            line += f' //~ error[{case.error}]'
        src.append(line)
    if runtime:
        src.append('pub fn main() {')
        for i, case in enumerate(cases):
            expr = case.runtime.replace('$', str(i))
            src.append(f'    kprint("{i} {{}}\\n", {expr});')
        src.append('}')
    file = path / 'main.bhop' if imported else path
    file.write_text('\n'.join(src) + '\n', encoding='utf-8')
    test = harness.load(str(path))
    require(not test.error, f'{path}: {test.error}')
    return test, locations


def failure(test, locations, reason):
    # Keep the harness's complete explanation, including diagnostics that
    # cannot be attributed to an individual case (e.g. in an import).
    lines = re.findall(r' on (?:line |main\.bhop:)(\d+)', reason)
    ids = sorted({locations[int(n)] for n in lines if int(n) in locations})
    return {'batch': Path(test.path).name, 'cases': ids or list(locations.values()), 'reason': reason}


def batches(folder, cases, size):
    groups = defaultdict(list)
    for case in cases:
        suite = case.name.split('/')[0]
        groups[suite + '-' + case.kind].append(case)
    for name, group in sorted(groups.items()):
        for i in range(0, len(group), size):
            yield write_batch(folder, f'{name}-{i // size:04}', group[i:i+size])


def validate(spec, cases, full):
    by_id = {c.name: c for c in cases}
    require(len(by_id) == len(cases), 'duplicate case ID')
    for c in cases:
        require('\n' not in c.source and not (c.error and c.runtime), f'bad fixture: {c.name}')
    # Independently check the products most likely to lose negative rows.
    def expect(name, error=None):
        require(name in by_id, f'missing case: {name}')
        if error is not None:
            require(by_id[name].error == error, f'wrong expectation: {name}')

    for ty in (spec.types if full else spec.scalar):
        for form, op in spec.ops:
            expect(f'operators/{ty}/{form}/{op}')
        for op in spec.compound:
            expect(f'compound/{ty}/{op}')
        for mode in spec.modes:
            expect(f'parameters/{ty}/{mode}/direct', '')
    scalar = set(spec.scalar) - {'never', 'void'}
    for a in scalar:
        for b in scalar:
            expect(f'casts/{a}/{b}')
            for context in ('let', *spec.modes):
                expect(f'implicit/{a}/{b}/{context}', '' if a == b else 'type-mismatch')
            if a != b:
                for op in spec.comparisons:
                    expect(f'mixed/{a}/{b}/{op}')
                    require(by_id[f'mixed/{a}/{b}/{op}'].error, f'implicit comparison: {a} {op} {b}')
    for op in spec.comparisons:
        for order in ('float-first', 'integer-first'):
            expect(f'comparisons/{order}/literal/literal/{op}', '')
            expect(f'comparisons/{order}/let/let/{op}', 'operand-type-mismatch')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--compiler', default=harness.DEFAULT_COMPILER)
    p.add_argument('--compare', help='also run the same expectations against this compiler')
    p.add_argument('--opt', default='3')
    p.add_argument('--jobs', type=int, default=4)
    p.add_argument('--batch', type=int, default=16, help='use 1 for isolated reproducers')
    p.add_argument('--full', action='store_true', help='expand all shapes, mixed operators and call forms')
    p.add_argument('--only', choices=['check', 'runtime', 'accept', 'reject'])
    p.add_argument('--match', default='', help='substring of case ID')
    p.add_argument('--case', help='exact case ID (including operators)')
    action = p.add_mutually_exclusive_group()
    action.add_argument('--generate', action='store_true', help='emit and validate, without compiling')
    action.add_argument('--validate', action='store_true', help='validate and discard, without compiling')
    p.add_argument('--keep', action='store_true')
    args = p.parse_args()
    require(args.jobs > 0 and args.batch > 0, 'jobs and batch must be positive')
    spec = Spec()
    print(f'{len(spec.scalar)} scalar/string names, {len(spec.shapes)} numeric shapes, '
          f'{len(spec.aliases)} aliases, {len(spec.ops)} operators, {len(spec.modes)} parameter modes')
    cases = [case for generate in (checks, conversions, exact_cases) for case in generate(spec, args.full)]
    validate(spec, cases, args.full)
    cases = [c for c in cases if args.match in c.name and (not args.case or c.name == args.case)
             and (not args.only or args.only == c.kind or args.only == 'check' and not c.runtime)]
    print(' '.join(f'{kind}={n}' for kind, n in sorted(Counter(c.kind for c in cases).items())))
    require(cases, 'no matching cases')
    counts = Counter(c.name.split('/')[0] for c in cases)
    print(' '.join(f'{name}={n}' for name, n in sorted(counts.items())))
    (ROOT / 'build').mkdir(exist_ok=True)
    folder = Path(tempfile.mkdtemp(prefix='matrix-', dir=ROOT / 'build'))
    print(f'{len(cases)} cases in {folder}', flush=True)
    tests = list(batches(folder, cases, args.batch))
    failures = 0
    if not (args.generate or args.validate):
        for binary in [args.compiler] + ([args.compare] if args.compare else []):
            compiler = harness.compiler_command(binary)
            require(compiler, f'compiler not found: {binary}')
            failed = []
            with ThreadPoolExecutor(args.jobs) as pool:
                results = pool.map(lambda pair: harness.execute(pair[0], compiler, None, opt=args.opt), tests)
                for (test, locations), reason in zip(tests, results):
                    if reason:
                        item = failure(test, locations, reason)
                        failed.append(item)
                        print(f'FAIL {item["batch"]} ({item["cases"][0]}): {reason}')
            print(f'{binary}: {len(tests) - len(failed)} batches passed, {len(failed)} failed')
            if failed:
                report = folder / ('primary.json' if binary == args.compiler else 'comparison.json')
                report.write_text(json.dumps({'compiler': binary, 'failures': failed}, indent=2) + '\n',
                                  encoding='utf-8')
                failures += len(failed)
    if not (args.generate or args.keep or failures):
        shutil.rmtree(folder)
    return int(bool(failures))


if __name__ == '__main__':
    try:
        sys.exit(main())
    except ValueError as exc:
        sys.exit(f'matrix: {exc}')
