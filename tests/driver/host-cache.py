"""Exercise cache replacement from independent writers sharing the same key."""
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    binary = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        (root / "file").touch()
        subprocess.run([binary], cwd=root, check=True)
        assert (root / "restored.bin").read_bytes() == b"new"
        assert (root / "build \u00e4.jsonl").read_bytes() == b'{"event": "test"}\n'
        [entry] = (root / "cache \u00e4/nested/data").glob("*/*")
        entry.write_bytes(b"truncated")
        subprocess.run([binary, "damaged"], cwd=root, check=True)
        processes = [subprocess.Popen([binary, value], cwd=root) for value in "abab"]
        statuses = [proc.wait(timeout=60) for proc in processes]
        assert statuses == [0] * len(processes), statuses
        assert not list(root.rglob("*.tmp*"))


if __name__ == "__main__":
    main()
