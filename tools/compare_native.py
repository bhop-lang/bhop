"""Compare two bhopc binaries on the same sources. Run from the repository root."""

import argparse
import filecmp
import re
import subprocess
import tempfile
from pathlib import Path


def diagnostics(data):
    # The external assembler embeds the per-invocation scratch directory.
    # Keep the actual source path, locations, message and assembly text exact.
    if b'error[invalid-inline-asm]' in data:
        return re.sub(rb'/\.bhopc-asm\.[0-9]+-[0-9a-f]+/snippet\.s:', b'/<asm>/snippet.s:', data)
    return data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('reference')
    parser.add_argument('candidate')
    parser.add_argument('sources', nargs='+')
    parser.add_argument('--opt', action='append', help='Repeat for multiple levels; default: 3')
    parser.add_argument('--target', action='append')
    parser.add_argument('--jobs', action='append', type=int)
    parser.add_argument('--freestanding', action='store_true')
    parser.add_argument('--no-simd', action='store_true')
    parser.add_argument('--expect-error', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        obj = Path(tmp) / 'out.o'
        baseline = Path(tmp) / 'reference.o'
        for source in args.sources:
            for target in args.target or [None]:
                for level in args.opt or ['3']:
                    for jobs in args.jobs or [0]:
                        flags = ['--no-opt' if level == 'none' else f'--opt={level}', f'--jobs={jobs}']
                        if target:
                            flags.append(f'--target={target}')
                        if args.freestanding:
                            flags.append('--freestanding')
                        if args.no_simd:
                            flags.append('--no-simd')
                        print(source, *flags, flush=True)
                        cmd = ['build', *flags, '--emit-obj', str(obj), source]
                        # Reuse the exact same output path for both invocations.
                        ref = subprocess.run([args.reference, *cmd], capture_output=True)
                        if ref.returncode != int(args.expect_error):
                            raise SystemExit(f'unexpected reference status {ref.returncode}: {ref.stderr!r}')
                        if not args.expect_error:
                            obj.replace(baseline)
                        elif obj.exists():
                            raise SystemExit('reference emitted an object on failure')
                        got = subprocess.run([args.candidate, *cmd], capture_output=True)
                        if (ref.returncode, ref.stdout, diagnostics(ref.stderr)) != (got.returncode, got.stdout, diagnostics(got.stderr)):
                            raise SystemExit(f'driver mismatch:\n{ref}\n{got}')
                        if args.expect_error:
                            if obj.exists():
                                raise SystemExit('candidate emitted an object on failure')
                        else:
                            if not filecmp.cmp(baseline, obj, shallow=False):
                                raise SystemExit('object bytes differ')
                            obj.unlink()


if __name__ == '__main__':
    main()
