#!/usr/bin/env python3
"""Runs the BunnyHopper scaling tests against a compiler.

    python3 tests/scale/run.py [--compiler PATH] [--only NAME[,NAME...]]
                               [--large] [--n N] [--steps K] [--no-build]
                               [--timeout S] [--mem-limit MB] [--jobs N]
                               [--keep DIR]

Each generator tests/scale/<name>.py prints one BunnyHopper program for a size
n. The runner compiles it at n, 2n and 4n, measures user time and peak
resident memory (median of three runs), and fails a generator whose time or
memory grows by more than RATIO between two consecutive sizes.

A build scaling generator (one that defines edit(n)) prints a program of n
modules and an edit. The runner builds it with an empty cache at each size
(growth at most RATIO), then applies the edit and builds again with that
cache: the rebuild's build log must hold the same count of each event at
every size, and its time and memory may grow by at most REBUILD_RATIO. A
generator whose edit redoes work for each module names the events that grow
by one per module in REBUILD_PER_N: those counts, less n, must be the same at
every size, and the rebuild may grow by RATIO. These measurements are the least of three runs, not the median.

A run-time generator (RUN = True) is also built at each size and its
program run: the program's user time and peak memory may grow by at most
RATIO. When it also defines baseline(n), a program doing the same work
without the feature, the program's time may instead be at most
BASELINE_RATIO times the baseline's at each size. See tests/scale/README.md and
docs/test-contract.md section 6.
"""

import argparse
import importlib.util
import json
import os
import resource
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time

# Load modules without writing __pycache__ directories into tests/.
sys.dont_write_bytecode = True

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
DEFAULT_COMPILER = os.path.join(ROOT, "bootstrap", "build", "bhopc")

RATIO = 2.3          # the most time or memory may grow per doubling (C5)
TIME_FLOOR = 0.05    # seconds: a time below this counts as this
MEM_FLOOR = 32.0     # MB: a peak RSS below this counts as this
RUNS = 3             # each measurement is the median of this many runs
REBUILD_RATIO = 1.2  # the most a rebuild after one edit may grow per doubling
REBUILD_TIME_FLOOR = 0.25  # seconds: rebuilds this fast are flat; below it, noise dominates
BASELINE_RATIO = 2.0  # the most a run-time generator's program may cost over its baseline


class Generator:
    def __init__(self, name, path):
        self.name = name
        spec = importlib.util.spec_from_file_location("scale_" + name, path)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        self.generate = mod.generate
        self.sizes = getattr(mod, "SIZES")
        self.build = getattr(mod, "BUILD", False)
        self.edit = getattr(mod, "edit", None)     # a build scaling generator
        # Events of the rebuild whose count grows by one per unit of n,
        # for an edit whose work is proportional to n (test-contract 6).
        self.rebuild_per_n = getattr(mod, "REBUILD_PER_N", {})
        # A run-time generator: its programs are built and run (test-contract 6).
        self.run = getattr(mod, "RUN", False)
        # A program that reserves more address space than it touches (task
        # stacks) runs without --mem-limit's cap; it bounds its own memory.
        self.reserves = getattr(mod, "RESERVES_ADDRESS_SPACE", False)
        self.baseline = getattr(mod, "baseline", None)
        doc = (mod.__doc__ or "").strip().splitlines()
        self.summary = doc[0] if doc else ""


def find_generators(only):
    names = sorted(f[:-3] for f in os.listdir(HERE)
                   if f.endswith(".py") and f != "run.py"
                   and not f.startswith("_"))
    if only:
        wanted = [w for o in only for w in o.split(",") if w]
        unknown = [w for w in wanted if w not in names]
        if unknown:
            sys.exit("run.py: no generator named %s (have: %s)"
                     % (", ".join(unknown), ", ".join(names)))
        names = [n for n in names if n in wanted]
    return [Generator(n, os.path.join(HERE, n + ".py")) for n in names]


def write_program(program, dest):
    """Writes a generated program under dest; returns the path for bhopc.

    A generator returns a str (one .bhop file, checked as a module of its own
    and built as a program) or a dict {relative path: text} (a directory
    program with a main.bhop)."""
    if isinstance(program, str):
        path = os.path.join(dest, "prog.bhop")
        with open(path, "w") as f:
            f.write(program)
        return path
    root = os.path.join(dest, "prog")
    for rel, text in program.items():
        p = os.path.join(root, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "w") as f:
            f.write(text)
    return root


def measure(cmd, timeout, mem_limit_mb, cwd=None):
    """Runs cmd once. Returns (status, user seconds, peak RSS MB, stderr).

    The usage comes from wait4, so it covers bhopc and the processes it
    waited for (the C compiler during a build). status is None on timeout."""
    def limit():
        if mem_limit_mb:
            b = int(mem_limit_mb) * 1024 * 1024
            resource.setrlimit(resource.RLIMIT_AS, (b, b))
        os.setsid()
    errf = tempfile.TemporaryFile()
    try:
        proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL,
                                stdout=subprocess.DEVNULL, stderr=errf,
                                preexec_fn=limit, cwd=cwd)
    except OSError as e:
        # The compiler went away (a rebuild under way): report, don't crash.
        errf.close()
        return 127, 0.0, 0.0, "cannot run %s: %s" % (cmd[0], e)
    deadline = time.monotonic() + timeout
    while True:
        pid, status, ru = os.wait4(proc.pid, os.WNOHANG)
        if pid:
            break
        if time.monotonic() > deadline:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except OSError:
                pass
            _, status, ru = os.wait4(proc.pid, 0)
            proc.returncode = -9
            errf.close()
            return None, ru.ru_utime, ru.ru_maxrss / 1024.0, ""
        time.sleep(0.005)
    proc.returncode = os.waitstatus_to_exitcode(status)
    errf.seek(0)
    err = errf.read().decode("utf-8", errors="replace")
    errf.close()
    return proc.returncode, ru.ru_utime, ru.ru_maxrss / 1024.0, err


def first_lines(err, k=2):
    lines = [l for l in err.splitlines() if l.strip()]
    return " / ".join(l[:160] for l in lines[:k])


def growth(a, b, floor):
    return max(b, floor) / max(a, floor)


PROBE_N = 2           # the size at which a skipped feature is probed


def implemented_at(gen, step, compiler, args, workdir):
    """Whether the compiler handles the generator's program at PROBE_N."""
    dest = os.path.join(workdir, "%s-probe" % gen.name)
    shutil.rmtree(dest, ignore_errors=True)
    os.makedirs(dest)
    path = write_program(gen.generate(PROBE_N), dest)
    cmd = compiler + [step, path]
    if step == "build":
        cmd += ["-o", os.path.join(dest, "a.out")]
    status, _, _, err = measure(cmd, args.timeout, args.mem_limit)
    return not (status == 2 and "not implemented" in err)


def run_step(gen, step, sizes, compiler, args, workdir):
    """Measures one step (check or build) at every size; returns a line."""
    points = []          # (n, time, rss)
    for n in sizes:
        program = gen.generate(n)
        dest = os.path.join(workdir, "%s-%d" % (gen.name, n))
        shutil.rmtree(dest, ignore_errors=True)
        os.makedirs(dest)
        path = write_program(program, dest)
        cmd = compiler + [step, path]
        if step == "build":
            cmd += ["-o", os.path.join(dest, "a.out")]
        times, mems = [], []
        for _ in range(RUNS):
            status, t, m, err = measure(cmd, args.timeout, args.mem_limit)
            if status is None:
                return points, "FAIL", "n=%d: did not finish in %d s" % (
                    n, args.timeout)
            if status == 2 and "not implemented" in err:
                # A feature the compiler lacks skips the generator; a
                # compiler that gives up only past some size fails it.
                if n == sizes[0] and not implemented_at(gen, step, compiler,
                                                        args, workdir):
                    return points, "SKIP", "n=%d: %s" % (
                        n, first_lines(err, 1))
                return points, "FAIL", "n=%d: bhopc %s gave up: %s" % (
                    n, step, first_lines(err, 1))
            if status != 0:
                what = "exited %d" % status if status >= 0 else \
                    "killed by signal %d" % -status
                hint = "(no output; out of memory under --mem-limit?)" \
                    if status == -9 else "(no output)"
                return points, "FAIL", "n=%d: bhopc %s %s: %s" % (
                    n, step, what, first_lines(err) or hint)
            times.append(t)
            mems.append(m)
        points.append((n, statistics.median(times), statistics.median(mems)))
    problems = []
    for (n0, t0, m0), (n1, t1, m1) in zip(points, points[1:]):
        tg = growth(t0, t1, args.time_floor)
        mg = growth(m0, m1, args.mem_floor)
        if tg > RATIO:
            problems.append("time x%.2f from n=%d to %d" % (tg, n0, n1))
        if mg > RATIO:
            problems.append("memory x%.2f from n=%d to %d" % (mg, n0, n1))
    return points, ("FAIL" if problems else "ok"), "; ".join(problems)


def run_program(gen, make, tag, sizes, compiler, args, workdir):
    """Builds make(n) at every size (not measured) and runs the program.
    Returns (points, error): points are (n, user time, peak RSS) of the
    program, each the median of RUNS runs."""
    points = []
    for n in sizes:
        dest = os.path.join(workdir, "%s-%s-%d" % (gen.name, tag, n))
        shutil.rmtree(dest, ignore_errors=True)
        os.makedirs(dest)
        path = write_program(make(n), dest)
        exe = os.path.join(dest, "a.out")
        status, _, _, err = measure(compiler + ["build", path, "-o", exe],
                                    args.timeout, args.mem_limit)
        if status is None:
            return points, "n=%d: bhopc build of the %s did not finish in " \
                "%d s" % (n, tag, args.timeout)
        if status != 0:
            return points, "n=%d: bhopc build of the %s exited %d: %s" % (
                n, tag, status, first_lines(err) or "(no output)")
        times, mems = [], []
        for _ in range(RUNS):
            status, t, m, err = measure([exe], args.timeout,
                                        0 if gen.reserves else args.mem_limit)
            if status is None:
                return points, "n=%d: the %s did not finish in %d s" % (
                    n, tag, args.timeout)
            if status != 0:
                return points, "n=%d: the %s exited %d: %s" % (
                    n, tag, status, first_lines(err) or "(no output)")
            times.append(t)
            mems.append(m)
        points.append((n, statistics.median(times), statistics.median(mems)))
    return points, ""


def run_runtime(gen, sizes, compiler, args, workdir):
    """The run step of a run-time generator; returns (points, verdict, why).

    Without a baseline, the program's run time and peak memory may grow by
    RATIO per doubling. With one, its time is at most BASELINE_RATIO times
    the baseline's at each size (both counted at least the time floor), and
    growth is not checked: the baseline grows as the machine makes the same
    work grow (caches), which no compiler controls."""
    points, err = run_program(gen, gen.generate, "program", sizes, compiler,
                              args, workdir)
    if err:
        return points, "FAIL", err
    problems = []
    for (n0, t0, m0), (n1, t1, m1) in ([] if gen.baseline else
                                        zip(points, points[1:])):
        tg = growth(t0, t1, args.time_floor)
        mg = growth(m0, m1, args.mem_floor)
        if tg > RATIO:
            problems.append("time x%.2f from n=%d to %d" % (tg, n0, n1))
        if mg > RATIO:
            problems.append("memory x%.2f from n=%d to %d" % (mg, n0, n1))
    if gen.baseline:
        base, err = run_program(gen, gen.baseline, "baseline", sizes,
                                compiler, args, workdir)
        if err:
            return points, "FAIL", err
        for (n, t, _), (_, bt, _) in zip(points, base):
            r = growth(bt, t, args.time_floor)
            if r > BASELINE_RATIO:
                problems.append("n=%d: time x%.2f of the baseline's %.3fs"
                                % (n, r, bt))
    return points, ("FAIL" if problems else "ok"), "; ".join(problems)


# Build scaling generators (test-contract section 6). Each compile runs in a
# work directory as tests/build does: bhopc build prog -o prog.exe
# --cache=cache --build-log=build.log, so every path given is relative.

CACHE_FLAGS = ("--cache", "--build-log")


def build_cmd(compiler):
    return compiler + ["build", "prog", "-o", "prog.exe", "--cache=cache",
                       "--build-log=build.log"]


def lacks_cache(status, err):
    """Whether a failed run says the compiler has no build cache yet."""
    if status != 2:
        return False
    if "not implemented" in err:
        return True
    return "unknown option" in err and any(f in err for f in CACHE_FLAGS)


def reset(work, program, cache_from=None):
    """Makes work/prog equal program, and work/cache empty or a copy of
    cache_from."""
    for d in ("prog", "cache"):
        shutil.rmtree(os.path.join(work, d), ignore_errors=True)
    for f in ("prog.exe", "build.log"):
        try:
            os.remove(os.path.join(work, f))
        except OSError:
            pass
    write_program(program, work)
    if cache_from:
        shutil.copytree(cache_from, os.path.join(work, "cache"))


def apply_edit(work, edited):
    for rel, text in edited.items():
        p = os.path.join(work, "prog", rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "w") as f:
            f.write(text)


def log_counts(work):
    """The count of each event in work/build.log, other events (x-...)
    left out; None when the log is missing or not JSON lines."""
    counts = {}
    try:
        with open(os.path.join(work, "build.log")) as f:
            for line in f:
                if not line.strip():
                    continue
                e = json.loads(line).get("event")
                if not isinstance(e, str):
                    return None
                if not e.startswith("x-"):
                    counts[e] = counts.get(e, 0) + 1
    except (OSError, ValueError, AttributeError):
        return None
    return counts


def show_counts(counts):
    return " ".join("%s=%d" % kv for kv in sorted(counts.items())) or "none"


def ratio_problems(points, ratio, args, time_floor=None):
    problems = []
    for (n0, t0, m0), (n1, t1, m1) in zip(points, points[1:]):
        tg = growth(t0, t1, max(args.time_floor, time_floor or 0))
        mg = growth(m0, m1, args.mem_floor)
        if tg > ratio:
            problems.append("time x%.2f from n=%d to %d" % (tg, n0, n1))
        if mg > ratio:
            problems.append("memory x%.2f from n=%d to %d" % (mg, n0, n1))
    return problems


def run_rebuild(gen, sizes, compiler, args, workdir):
    """Measures a build scaling generator. Returns two (step, points,
    verdict, why) results: the build from an empty cache and the rebuild
    after the edit."""
    cold, warm, counts, flat = [], [], [], []

    def cold_result():
        problems = ratio_problems(cold, RATIO, args)
        return ("build", cold, "FAIL" if problems else "ok",
                "; ".join(problems))

    for n in sizes:
        program = gen.generate(n)
        work = os.path.join(workdir, "%s-%d" % (gen.name, n))
        shutil.rmtree(work, ignore_errors=True)
        os.makedirs(work)
        saved = os.path.join(workdir, "%s-%d.cache" % (gen.name, n))
        shutil.rmtree(saved, ignore_errors=True)
        cmd = build_cmd(compiler)

        # The build from an empty cache, RUNS times; the last cache is kept.
        times, mems = [], []
        for _ in range(RUNS):
            reset(work, program)
            status, t, m, err = measure(cmd, args.timeout, args.mem_limit,
                                        cwd=work)
            if status is None:
                return [("build", cold, "FAIL", "n=%d: did not finish in "
                         "%d s" % (n, args.timeout))]
            if lacks_cache(status, err):
                if n == sizes[0] and not rebuild_implemented(gen, compiler,
                                                             args, workdir):
                    return [("build", cold, "SKIP", "n=%d: no build cache: "
                             "%s" % (n, first_lines(err, 1)))]
                return [("build", cold, "FAIL", "n=%d: bhopc build gave up: "
                         "%s" % (n, first_lines(err, 1)))]
            if status != 0:
                return [("build", cold, "FAIL", "n=%d: bhopc build exited "
                         "%s: %s" % (n, status, first_lines(err)
                                     or "(no output)"))]
            times.append(t)
            mems.append(m)
        # The least of the runs: noise only ever adds time, and the 1.2
        # bound on the rebuild is tighter than run-to-run variation.
        cold.append((n, min(times), min(mems)))
        shutil.copytree(os.path.join(work, "cache"), saved)

        # The rebuild after the edit, each time from the cache just built.
        times, mems, seen = [], [], None
        edited = gen.edit(n)
        for _ in range(RUNS):
            reset(work, program, cache_from=saved)
            apply_edit(work, edited)
            status, t, m, err = measure(cmd, args.timeout, args.mem_limit,
                                        cwd=work)
            if status != 0:
                what = "did not finish" if status is None else \
                    "exited %d: %s" % (status, first_lines(err)
                                       or "(no output)")
                return [cold_result(),
                        ("rebuild", warm, "FAIL", "n=%d: the rebuild %s"
                         % (n, what))]
            c = log_counts(work)
            if c is None:
                return [cold_result(),
                        ("rebuild", warm, "FAIL", "n=%d: no build log, or "
                         "one that is not JSON lines" % n)]
            if not c.get("check"):
                return [cold_result(),
                        ("rebuild", warm, "FAIL", "n=%d: the rebuild "
                         "checked nothing, so it missed the edit" % n)]
            if seen is None:
                seen = c
            times.append(t)
            mems.append(m)
        warm.append((n, min(times), min(mems)))
        counts.append((n, seen))
        for e, k in gen.rebuild_per_n.items():
            seen = dict(seen)
            seen[e] = seen.get(e, 0) - k * n
        flat.append((n, seen))
        # The work directory may be on a tmpfs: free its program, cache and
        # executable before the next, larger size.
        shutil.rmtree(saved, ignore_errors=True)
        if not args.keep:
            shutil.rmtree(work, ignore_errors=True)

    results = [cold_result()]
    if gen.rebuild_per_n:
        problems = ratio_problems(warm, RATIO, args, REBUILD_TIME_FLOOR)
    else:
        problems = ratio_problems(warm, REBUILD_RATIO, args,
                                  REBUILD_TIME_FLOOR)
    n0, c0 = counts[0]
    f0 = flat[0][1]
    for (n1, c1), (_, f1) in zip(counts[1:], flat[1:]):
        if f1 != f0:
            per = (" (%s less n)" % ", ".join(sorted(gen.rebuild_per_n))
                   if gen.rebuild_per_n else "")
            problems.append("log at n=%d has %s, at n=%d %s%s"
                            % (n0, show_counts(c0), n1, show_counts(c1), per))
    why = "; ".join(problems)
    why = ("log " + show_counts(c0) + ("; " + why if why else ""))
    results.append(("rebuild", warm, "FAIL" if problems else "ok", why))
    return results


def rebuild_implemented(gen, compiler, args, workdir):
    """Whether the compiler builds the generator's program at PROBE_N with
    a cache."""
    work = os.path.join(workdir, "%s-probe" % gen.name)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    reset(work, gen.generate(PROBE_N))
    status, _, _, err = measure(build_cmd(compiler), args.timeout,
                                args.mem_limit, cwd=work)
    return not lacks_cache(status, err)


def format_line(name, step, points, verdict, why, args):
    meas = "  ".join("n=%d %.3fs %.0fMB" % p for p in points)
    rat = ""
    if len(points) > 1:
        rat = " ratios t " + " ".join(
            "%.2f" % growth(a[1], b[1], args.time_floor)
            for a, b in zip(points, points[1:])) + " m " + " ".join(
            "%.2f" % growth(a[2], b[2], args.mem_floor)
            for a, b in zip(points, points[1:]))
    line = "%-4s %-24s %-7s %s%s" % (verdict, name, step, meas, rat)
    if why:
        line += "  -- " + why
    return line


def run_generator(gen, compiler, args, workdir, emit):
    """Runs every step of one generator, passing each result line to emit.
    Returns "ok", "FAIL" or "SKIP"."""
    n = args.n or gen.sizes[1 if args.large else 0]
    sizes = [n << i for i in range(max(1, args.steps))]
    if gen.edit:
        if args.no_build:
            emit(format_line(gen.name, "build", [], "SKIP", "--no-build",
                             args))
            return "SKIP"
        verdicts = []
        for step, points, verdict, why in run_rebuild(gen, sizes, compiler,
                                                      args, workdir):
            emit(format_line(gen.name, step, points, verdict, why, args))
            verdicts.append(verdict)
    else:
        steps = ["check"] + (["build"] if (gen.build or gen.run)
                             and not args.no_build else []) + \
            (["run"] if gen.run and not args.no_build else [])
        verdicts = []
        for step in steps:
            if step == "run":
                points, verdict, why = run_runtime(gen, sizes, compiler,
                                                   args, workdir)
            else:
                points, verdict, why = run_step(gen, step, sizes, compiler,
                                                args, workdir)
            emit(format_line(gen.name, step, points, verdict, why, args))
            verdicts.append(verdict)
            if verdict == "SKIP":
                break
    if "FAIL" in verdicts:
        return "FAIL"
    return "SKIP" if "SKIP" in verdicts else "ok"


# The state a worker of run_parallel reads; set before the pool forks.
_POOL = None


def _pool_job(i):
    gens, compiler, args, workdir = _POOL
    lines = []
    return i, run_generator(gens[i], compiler, args, workdir, lines.append), \
        lines


def run_parallel(gens, compiler, args, workdir):
    """Runs the generators args.jobs at a time; each generator's own sizes
    stay in sequence. The measurements are user time, which load inflates
    only a little, but a generator whose growth crosses RATIO while others
    run is run again alone, and that run decides it. Returns the outcomes
    in the order of gens, and prints each generator's lines as it ends."""
    import multiprocessing
    global _POOL
    _POOL = (gens, compiler, args, workdir)
    outcomes = [None] * len(gens)
    ctx = multiprocessing.get_context("fork")
    with ctx.Pool(args.jobs) as pool:
        for i, outcome, lines in pool.imap_unordered(_pool_job,
                                                     range(len(gens))):
            outcomes[i] = outcome
            if outcome != "FAIL":
                for line in lines:
                    print(line, flush=True)
    for i, gen in enumerate(gens):
        if outcomes[i] == "FAIL":
            outcomes[i] = run_generator(
                gen, compiler, args, workdir,
                lambda line: print(line + "  (run alone)", flush=True))
    return outcomes


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Run the BunnyHopper scaling tests (tests/scale/README.md).")
    ap.add_argument("--compiler", default=DEFAULT_COMPILER,
                    help="the compiler to test (default bootstrap/build/bhopc)")
    ap.add_argument("--only", action="append", default=[],
                    help="run only these generators (repeatable, or a "
                    "comma-separated list)")
    ap.add_argument("--large", action="store_true",
                    help="use each generator's nightly sizes")
    ap.add_argument("--n", type=int,
                    help="the first size for every generator (overrides "
                    "the generator's own)")
    ap.add_argument("--steps", type=int, default=3,
                    help="how many sizes, each double the last (default 3: "
                    "n, 2n, 4n)")
    ap.add_argument("--no-build", action="store_true",
                    help="skip bhopc build, and the run step, even for "
                    "generators that ask for them")
    ap.add_argument("--timeout", type=float, default=60,
                    help="seconds one compile, or one run of a run-time "
                    "generator's program, may take (default 60)")
    ap.add_argument("--mem-limit", type=int, default=4096,
                    help="address-space limit per compile in MB, 0 for none "
                    "(default 4096)")
    ap.add_argument("--time-floor", type=float, default=TIME_FLOOR,
                    help="user time in seconds below which growth is "
                    "noise (default %g)" % TIME_FLOOR)
    ap.add_argument("--mem-floor", type=float, default=MEM_FLOOR,
                    help="peak RSS in MB below which growth is noise "
                    "(default %g)" % MEM_FLOOR)
    ap.add_argument("--jobs", type=int, default=1,
                    help="run this many generators at once (default 1); a "
                    "generator that fails among others is run again alone, "
                    "and that run decides it")
    ap.add_argument("--keep", metavar="DIR",
                    help="write the generated programs under DIR and keep "
                    "them")
    args = ap.parse_args(argv)
    # One C compile at a time, so that a compile's time and memory are
    # those of one process tree, whatever the machine.
    os.environ.setdefault("BHOPC_JOBS", "1")

    compiler = os.path.abspath(args.compiler)
    if not os.access(compiler, os.X_OK):
        print("run.py: no compiler at %s (build it, or pass --compiler PATH)"
              % args.compiler)
        return 2
    compiler = [compiler]

    gens = find_generators(args.only)
    workdir = args.keep or tempfile.mkdtemp(prefix="bhop-scale-")
    os.makedirs(workdir, exist_ok=True)
    failed = skipped = 0     # generators, not steps
    try:
        if args.jobs <= 1:
            outcomes = [run_generator(gen, compiler, args, workdir,
                                      lambda line: print(line, flush=True))
                        for gen in gens]
        else:
            outcomes = run_parallel(gens, compiler, args, workdir)
        for outcome in outcomes:
            if outcome == "FAIL":
                failed += 1
            elif outcome == "SKIP":
                skipped += 1
    finally:
        if not args.keep:
            shutil.rmtree(workdir, ignore_errors=True)
    print("%d generators, %d failed, %d skipped" % (len(gens), failed,
                                                    skipped))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
