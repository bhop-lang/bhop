#!/usr/bin/env python3
"""Fail-closed subprocess runner with hard address-space, CPU and wall limits.

Example: python3 tools/run_bounded.py --memory-mib 1024 --cpu-seconds 20 \
    --wall-seconds 30 -- bootstrap/build/bhopc check example.bhop

No RLIMIT_RSS fallback: it does not enforce an allocation limit on macOS.
Output goes to bounded temporary files, not an unbounded PIPE.
"""
import argparse
import json
import os
import resource
import signal
import subprocess
import sys
import tempfile


class LimitsUnavailable(RuntimeError):
    pass


def verify_address_space_limit():
    """Probe with at most 96 MiB before launching a potentially unsafe command."""
    probe = """import resource
resource.setrlimit(resource.RLIMIT_CPU, (2, 2))
resource.setrlimit(resource.RLIMIT_AS, (64 * 1024**2, 64 * 1024**2))
try:
    allocation = bytearray(96 * 1024**2)
except MemoryError:
    raise SystemExit(0)
raise SystemExit(1)
"""
    try:
        result = subprocess.run([sys.executable, "-c", probe],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                timeout=5)
    except (OSError, subprocess.SubprocessError) as exc:
        raise LimitsUnavailable(f"cannot verify hard RLIMIT_AS: {exc}") from exc
    if result.returncode != 0:
        raise LimitsUnavailable("hard RLIMIT_AS is unavailable or unenforced; "
                                "refusing to launch the command")


def run_bounded(command, memory_mib=1024, cpu_seconds=20, wall_seconds=30,
                output_bytes=1024 * 1024):
    """Return exit status and bounded output; raise if limits unavailable.

    The watchdog kills the process group on timeout and removes surviving
    descendants when the direct child exits. Resource limits are per process,
    not an aggregate budget: do not use this for parallel builds.
    """
    if not command or min(memory_mib, cpu_seconds, wall_seconds, output_bytes) <= 0:
        raise ValueError("command and positive limits required")
    verify_address_space_limit()

    def limits():
        resource.setrlimit(resource.RLIMIT_AS, (memory_mib * 1024**2,) * 2)
        resource.setrlimit(resource.RLIMIT_CPU, (cpu_seconds,) * 2)
        resource.setrlimit(resource.RLIMIT_FSIZE, (output_bytes,) * 2)
        resource.setrlimit(resource.RLIMIT_CORE, (0, 0))

    with tempfile.TemporaryFile() as out, tempfile.TemporaryFile() as err:
        try:
            proc = subprocess.Popen(command, stdout=out, stderr=err,
                                    start_new_session=True, preexec_fn=limits)
        except (OSError, subprocess.SubprocessError) as exc:
            raise LimitsUnavailable(f"command not launched with limits: {exc}") from exc
        timed_out = False
        try:
            proc.wait(timeout=wall_seconds)
        except subprocess.TimeoutExpired:
            timed_out = True
        finally:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            proc.wait()
        out.seek(0)
        err.seek(0)
        return {"returncode": proc.returncode, "timed_out": timed_out,
                "stdout": out.read(output_bytes).decode("utf-8", "replace"),
                "stderr": err.read(output_bytes).decode("utf-8", "replace"),
                "limits": {"memory_mib_per_process": memory_mib,
                           "cpu_seconds_per_process": cpu_seconds,
                           "wall_seconds": wall_seconds,
                           "output_bytes_per_stream": output_bytes}}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--memory-mib", type=int, default=1024)
    parser.add_argument("--cpu-seconds", type=int, default=20)
    parser.add_argument("--wall-seconds", type=int, default=30)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = args.command[1:] if args.command[:1] == ["--"] else args.command
    if not command:
        parser.error("a command is required after --")
    try:
        result = run_bounded(command, args.memory_mib, args.cpu_seconds, args.wall_seconds)
    except LimitsUnavailable as exc:
        print(f"run_bounded: {exc}", file=sys.stderr)
        return 125
    except ValueError as exc:
        parser.error(str(exc))
    print(json.dumps(result, indent=2))
    if result["timed_out"]:
        return 124
    return result["returncode"] if result["returncode"] >= 0 else 128 - result["returncode"]


if __name__ == "__main__":
    sys.exit(main())
