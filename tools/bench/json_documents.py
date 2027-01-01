"""Pinned document inputs shared by the standalone and Rust comparison runners."""
import argparse
import hashlib
import math
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
from urllib.request import urlopen

HERE = Path(__file__).resolve().parent
CACHE = HERE.parents[1] / 'build/bench/json-data'
REV = '17b13dd2d7a5e5fdd5594e847077932f955b5e2b'
HASHES = {
    'canada': 'f83b3b354030d5dd58740c68ac4fecef64cb730a0d12a90362a7f23077f50d78',
    'citm_catalog': 'a73e7a883f6ea8de113dff59702975e60119b4b58d451d518a929f31c92e2059',
    'twitter': 'a08b769f32b95f426cbc3abafcec65c1a19d3eb544d4ddf320eae142c99efc5d',
}
ARRAY_KEYS = {'canada': 'features', 'citm_catalog': 'performances', 'twitter': 'statuses'}
SOURCES = (HERE / 'vs_rust/json_models.bhop', HERE / 'json_documents.bhop')


def add_options(parser: argparse.ArgumentParser):
    parser.add_argument('--real-world', action='store_true',
                        help='run Canada, CITM Catalog and Twitter instead of generated lists')
    parser.add_argument('--fixture-dir', type=Path,
                        help='read pinned documents locally without downloading (implies --real-world)')


def documents(directory=None):
    result = {}
    for case, expected in HASHES.items():
        path = (directory or CACHE) / f'{case}.json'
        download = directory is None and not path.exists()
        if download:
            url = f'https://raw.githubusercontent.com/serde-rs/json-benchmark/{REV}/data/{path.name}'
            with urlopen(url, timeout=60) as response:
                raw = response.read(4 << 20)
        else:
            raw = path.read_bytes()
        if hashlib.sha256(raw).hexdigest() != expected:
            raise ValueError(f'{path}: expected the original bytes from serde-rs/json-benchmark {REV}')
        if download:
            CACHE.mkdir(parents=True, exist_ok=True)
            with tempfile.NamedTemporaryFile(dir=CACHE, delete=False) as tmp:
                tmp.write(raw)
            Path(tmp.name).replace(path)
        result[case] = raw
    return result


def derive(compiler, work, env):
    # Share the models with vs_rust, not its best-of-N timing protocol.
    source = work / 'documents'
    source.mkdir(exist_ok=True)
    for path in SOURCES:
        shutil.copyfile(path, source / path.name)
    # The bootstrap C compiler can build these codecs, but its own derive
    # still omits required move markers for owned nested collections.
    root = HERE.parents[1]
    if compiler == root / 'bootstrap/build' / compiler.name:
        compiler = root / 'build' / compiler.name
    subprocess.run([compiler, 'derive', source / SOURCES[0].name], env=env,
                   check=True, capture_output=True, timeout=120)
    return source


def matches(source, result, typed):
    # Only typed models can introduce absent Option fields or round through f32.
    if isinstance(source, dict) and isinstance(result, dict):
        return (source.keys() <= result.keys() and
                all(matches(v, result[k], typed) for k, v in source.items()) and
                all(typed and result[k] is None for k in result.keys() - source.keys()))
    if isinstance(source, list) and isinstance(result, list):
        return len(source) == len(result) and all(matches(a, b, typed) for a, b in zip(source, result))
    if typed and type(source) is int and type(result) is float:
        # Some f32 coordinates are written as integers in canada.json.
        return source == result
    if isinstance(source, float) and type(result) in (float, int):
        if typed:
            return struct.pack('f', source) == struct.pack('f', result)
        return math.isclose(source, result, rel_tol=1e-15)
    return type(source) is type(result) and source == result
