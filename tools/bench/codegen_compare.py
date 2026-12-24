"""Compare isolated native codegen hints on existing algorithms workloads."""
import argparse
import json
from pathlib import Path
import random
from statistics import median
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
CASES = [('subset-sum', 'prefer_branches'), ('smith-waterman', 'prefer_branches'),
         ('lcs', 'prefer_selects'), ('primes', 'no_unroll')]


def compare(compiler, work, case, option, repeats):
    source = (ROOT / 'tools/bench/algorithms/main.bhop').read_text()
    name = case.replace('-', '_')
    marker = f'kernel fn {name}('
    if source.count(marker) != 1:
        raise ValueError(f'expected one {marker}')
    src = work / 'main.bhop'
    binaries = [work / 'baseline', work / 'steered']
    metrics = ('code_bytes', 'branches', 'selects', 'spilled_vregs')
    stats = []
    for binary, hint in zip(binaries, ['', f'@optimize({option})']):
        # Same input filename and line numbers for both builds.
        src.write_text(source.replace(marker, hint + '\n' + marker))
        result = subprocess.run([compiler, 'build', '--opt=3', '--stats=json', src,
                                 '-o', binary], cwd=ROOT, capture_output=True, text=True)
        if result.returncode:
            raise RuntimeError(result.stderr)
        report = json.loads(result.stderr.splitlines()[0])
        fn, = [f for f in report['functions'] if f['name'].endswith('_' + name)]
        stats.append([fn[key] for key in metrics])
    samples = [[], []]
    answers = set()
    rng = random.Random(42)
    for trial in range(5 + repeats):
        for i in rng.sample([0, 1], 2):
            answer, ns = map(int, subprocess.check_output([binaries[i], case]).split())
            answers.add(answer)
            if trial >= 5:
                samples[i].append(ns)
    if len(answers) != 1:
        raise ValueError(f'{case}: answer mismatch {answers}')
    print(case, option, 'answer', answers.pop(), 'median ns', *map(median, samples),
          'bytes/branches/selects/spilled_vregs', *stats)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', type=Path, default=ROOT / 'build/bhopc')
    parser.add_argument('--repeats', type=int, default=31)
    args = parser.parse_args()
    if args.repeats < 1:
        parser.error('expected positive repeat count')
    with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
        for case, option in CASES:
            compare(args.compiler.resolve(), Path(tmp), case, option, args.repeats)
