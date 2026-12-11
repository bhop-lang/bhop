"""Check partial extraction, simultaneous first use and persistent reuse."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    binary = Path(sys.argv[1]).resolve()
    variables = ["XDG_CACHE_HOME"]
    if os.name == "nt":
        variables.append("LOCALAPPDATA")
    for variable in variables:
        with tempfile.TemporaryDirectory() as work:
            root = Path(work) / "cache \u00e4"
            env = os.environ.copy()
            env.pop("XDG_CACHE_HOME", None)
            env[variable] = str(root)
            bundle = root / "bhopc/bundle-fixture"
            bundle.mkdir(parents=True)
            obstacle = bundle / "runtime"
            obstacle.touch()
            assert subprocess.run([binary], env=env).returncode == 1
            assert not (bundle / ".ready").exists()
            obstacle.unlink()

            processes = [subprocess.Popen([binary], env=env, stdout=subprocess.PIPE)
                         for _ in range(4)]
            for proc in processes:
                stdout, _ = proc.communicate(timeout=60)
                assert proc.returncode == 0
                archive, cache = map(Path, stdout.decode("utf-8").splitlines())
                assert archive == bundle / "runtime/libbhop_rt.a"
                assert cache == root / "bhopc/build" and cache.is_dir()
            for relative in ["std/nested/data", "runtime/libbhop_rt.a"]:
                assert (bundle / relative).read_bytes() == bytes([0, 10, 13, 26, 255])
            ready = bundle / ".ready"
            assert ready.read_bytes() == b"ok\n"
            stamp = ready.stat().st_mtime_ns
            subprocess.run([binary], env=env, check=True, stdout=subprocess.PIPE)
            assert ready.stat().st_mtime_ns == stamp


if __name__ == "__main__":
    main()
