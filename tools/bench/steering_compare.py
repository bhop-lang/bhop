"""Compare branch policies on new kernels without training the optimizer on them."""
import argparse
import json
from pathlib import Path
import random
from statistics import median
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / 'tools/bench/steering/main.bhop'
KERNELS = ('excess_energy', 'excess_cube', 'clipped_sum')
POLICIES = ('default', 'prefer_branches', 'prefer_selects', 'unlikely')
LIMITS = (65470, 32767)  # About 0.1% and 50% excursions.


def compile_variants(compiler, work):
    src = work / 'main.bhop'
    for policy in POLICIES:
        text = SOURCE.read_text()
        if policy == 'unlikely':
            text = text.replace('if (x > limit)', 'if (hint.unlikely(x > limit))')
        elif policy != 'default':
            text = text.replace('@noinline', f'@optimize({policy}) @noinline')
        src.write_text(text)
        result = subprocess.run([compiler, 'build', '--opt=3', '--stats=json', src,
                                 '-o', work / policy], cwd=ROOT, capture_output=True, text=True)
        if result.returncode:
            raise RuntimeError(result.stderr)
        stats = json.loads(result.stderr.splitlines()[0])['functions']
        print(policy, 'branches/selects:', end=' ')
        for name in KERNELS:
            fn, = [f for f in stats if f['name'].endswith('_' + name)]
            print(f"{name}={fn['branches']}/{fn['selects']}", end=' ')
        print()


def reference(seed):
    samples = []
    for _ in range(262144):
        seed = (1664525 * seed + 1013904223) & 0xffffffff
        samples.append(seed >> 16)
    expected = {}
    for limit in LIMITS:
        excess = [x - limit for x in samples if x > limit]
        expected['clipped_sum', limit] = sum(samples) - sum(excess)
        expected['excess_energy', limit] = sum(x*x for x in excess)
        expected['excess_cube', limit] = sum(x**3 for x in excess)
    return {k: (v * 32) % (1 << 64) for k, v in expected.items()}


def run(work, repeats):
    rng = random.Random(42)
    cases = [(k, n) for k in KERNELS for n in LIMITS]
    timings = {case: {p: [] for p in POLICIES} for case in cases}
    for trial in range(3 + repeats):
        seed = rng.randrange(1 << 32)
        expected = reference(seed)
        for case in rng.sample(cases, len(cases)):
            for policy in rng.sample(POLICIES, len(POLICIES)):
                cmd = [work / policy, case[0], str(case[1]), str(seed)]
                answer, ns = map(int, subprocess.check_output(cmd).split())
                if answer != expected[case]:
                    raise ValueError(f'{cmd}: {answer} != {expected[case]}')
                if trial >= 3:
                    timings[case][policy].append(ns)
    print('Median ms (paired speedup vs default):', *POLICIES)
    for case, times in timings.items():
        print(*case, end=' ')
        for values in times.values():
            ratio = median(a/b for a, b in zip(times['default'], values))
            print(f'{median(values)/1e6:.3f} ({ratio:.2f}x)', end=' ')
        print()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', type=Path, default=ROOT / 'build/bhopc')
    parser.add_argument('--repeats', type=int, default=21)
    args = parser.parse_args()
    if args.repeats < 1:
        parser.error('expected positive repeat count')
    with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
        compile_variants(args.compiler.resolve(), Path(tmp))
        run(Path(tmp), args.repeats)
