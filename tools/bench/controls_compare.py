"""Check code shape and correctness, not elapsed time, for native controls."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile

SOURCE = Path(__file__).with_name('controls') / 'main.bhop'


def compare(compiler, work):
    src = work / 'main.bhop'
    exe = work / 'probe'
    print('policy: usable bytes / SIMD ops, bypass bytes / calls')
    for policy in ('default', 'no_vectorize', 'no_unroll', 'unroll = 2',
                   'unroll = 4', 'unroll = 8', 'specialize'):
        text = SOURCE.read_text()
        if policy != 'default':
            marker = 'fn calibrate' if policy == 'specialize' else '@noinline kernel fn usable'
            text = text.replace(marker, f'@optimize({policy}) {marker}')
        src.write_text(text)
        result = subprocess.run([compiler, 'build', '--opt=3', '--stats=json', src,
                                 '-o', exe], capture_output=True, text=True)
        if result.returncode:
            raise RuntimeError(result.stderr)
        subprocess.run([exe], check=True, timeout=10)
        stats = json.loads(result.stderr.splitlines()[0])['functions']
        loop, = [f for f in stats if f['name'].endswith('_usable')]
        fast, = [f for f in stats if f['name'].endswith('_bypass')]
        print(f"{policy}: {loop['code_bytes']} / {loop['simd_ops']}, "
              f"{fast['code_bytes']} / {fast['calls']}")


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', default='build/bhopc')
    with tempfile.TemporaryDirectory() as directory:
        compare(parser.parse_args().compiler, Path(directory))
