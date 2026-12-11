"""Run the host path probe from outside its installation directory."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time


def main():
    probe = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        install = root / "BunnyHopper \u65e5\U0001f600"
        install.mkdir()
        (root / "empty").mkdir()
        (root / "resource.bin").write_bytes(b"\r\n\x1a\x00\xff")
        binary = install / ("compiler \u5de5" + probe.suffix)
        shutil.copy2(probe, binary)
        result = subprocess.run([binary], cwd=root, check=True, stdout=subprocess.PIPE)
        # Windows can briefly retain the executable mapping after process exit.
        for attempt in range(20):
            try:
                binary.unlink()
                break
            except PermissionError:
                if attempt == 19:
                    raise
                time.sleep(0.1)
        assert result.stdout.decode("utf-8").splitlines() == [binary.name]


if __name__ == "__main__":
    main()
