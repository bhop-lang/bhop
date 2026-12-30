#!/usr/bin/env python3
"""Spawn-cost benchmark: what spawning and finishing an empty task costs.

A developer tool, not a test (docs/scheduler-plan.md section 3, step 6).
The program times three loops of `--count` empty tasks, each from the main
task and from a spawned one:

    join    one scope; each task is spawned and joined before the next
    batch   scopes of 100; every task is spawned, and the scope's end waits
    scoped  each task in a scope of its own, spawned and joined in it

and prints the best of `--repeats` runs per loop, in nanoseconds per task,
with BHOP_WORKERS at each of `--workers`. `join` and `scoped` include a
wake of the waiting task; `batch` is the spawn and the finish alone.

    make -C bootstrap -j8
    python3 tools/bench/spawn_bench.py
    python3 tools/bench/spawn_bench.py --compiler /path/to/bhopc --workers 1,4

Run it on an otherwise idle machine; the numbers are wall time.
"""

import argparse
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def program(count, repeats):
    return f"""\
import "std/io";
import "std/time";

const N: i64 = {count};
const REPEATS: i64 = {repeats};

fn empty() {{}}

fn joined() i64 {{
    let t0 = time.now();
    task_scope {{
        for (_ in 0..N) {{
            let h = spawn empty();
            h.join();
        }}
    }}
    return time.now().since(t0) as i64;
}}

fn batch() i64 {{
    let t0 = time.now();
    for (_ in 0..N / 100) {{
        task_scope {{
            for (_ in 0..100) {{
                spawn empty();
            }}
        }}
    }}
    return time.now().since(t0) as i64;
}}

fn scoped() i64 {{
    let t0 = time.now();
    for (_ in 0..N) {{
        task_scope {{
            let h = spawn empty();
            h.join();
        }}
    }}
    return time.now().since(t0) as i64;
}}

fn run(which: i64) i64 {{
    if (which == 0) {{ return joined(); }}
    if (which == 1) {{ return batch(); }}
    return scoped();
}}

fn in_task(which: i64) i64 {{
    var t: i64 = 0;
    task_scope {{
        let h = spawn run(which);
        t = h.join();
    }}
    return t;
}}

pub fn main() i32 {{
    for (which in 0..3) {{
        var m: i64 = 0;
        var t: i64 = 0;
        for (_ in 0..REPEATS) {{
            let a = run(which);
            if (m == 0 || a < m) {{ m = a; }}
            let b = in_task(which);
            if (t == 0 || b < t) {{ t = b; }}
        }}
        io.print("{{}} {{}} {{}}\\n", which, m / N, t / N);
    }}
    return 0;
}}
"""


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--compiler", default=os.path.join(ROOT, "build/bhopc"))
    ap.add_argument("--count", type=int, default=200000)
    ap.add_argument("--workers", default="1,4,16")
    ap.add_argument("--repeats", type=int, default=3)
    args = ap.parse_args()
    counts = [int(w) for w in args.workers.split(",")]
    names = ["join", "batch", "scoped"]
    with tempfile.TemporaryDirectory(prefix="spawn-") as tmp:
        src = os.path.join(tmp, "spawn.bhop")
        exe = os.path.join(tmp, "spawn")
        with open(src, "w") as fh:
            fh.write(program(args.count, args.repeats))
        b = subprocess.run([args.compiler, "build", src, "-o", exe, "--opt=2"],
                           capture_output=True, text=True)
        if b.returncode != 0:
            sys.exit("bhopc build failed:\n" + b.stdout + b.stderr)
        print("%d empty tasks per loop, ns per task (best of %d), from main / from a task"
              % (args.count, args.repeats))
        print("%8s" % "workers" + "".join("%16s" % n for n in names))
        for w in counts:
            env = dict(os.environ, BHOP_WORKERS=str(w))
            r = subprocess.run([exe], env=env, capture_output=True, text=True)
            if r.returncode != 0:
                sys.exit("run failed (workers %d): %s" % (w, r.stderr.strip()))
            cells = {}
            for line in r.stdout.split("\n"):
                f = line.split()
                if len(f) == 3:
                    cells[int(f[0])] = "%d / %d" % (int(f[1]), int(f[2]))
            print("%8d" % w + "".join("%16s" % cells.get(i, "?") for i in range(3)))


if __name__ == "__main__":
    main()
