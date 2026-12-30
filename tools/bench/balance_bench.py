#!/usr/bin/env python3
"""Load-balance benchmark: CPU-bound tasks of uneven length on the workers.

A developer tool, not a test (docs/scheduler-plan.md section 3, step 7).
Every pattern starts in one spawned task, so that its tasks begin on one
worker and reach the others only by being taken from its queue:

    flat    one task spawns `--flat` tasks and joins them; a task's work
            is 1 to 128 units, chosen by a hash of its index, so a few
            long tasks and many short ones are mixed in spawn order
    tree    nested fan-out: each task below the root spawns 4 children
            in a scope and joins them, `--depth` levels; the leaves work
            1 to 128 units
    fine    the same tree with leaves of 1 to 8 small units (about 0.25
            to 2 microseconds), where the spawns and the steals cost as
            much as the work
    even    the flat pattern's work in as many equal tasks as there are
            workers: what the machine gives when the work is spread
            perfectly, the ceiling for the others

A unit is `--unit` steps of a multiply-add chain (about 1 ns a step). The
program is built once and run with BHOP_WORKERS at each of
`--workers`, `--repeats` times, each run doing every pattern `--rounds`
times, so that the later rounds find the workers started, the cores at
speed and the stacks cached; the table gives the best wall time of
each pattern, its speedup over the first worker count, and the speedup
as a share of the ideal (the worker count, or the work over its longest
task when that is lower). A machine with hyperthreads or slower cores
cannot reach the ideal at its full thread count however well the work
is spread.

    make -C bootstrap -j8
    python3 tools/bench/balance_bench.py
    python3 tools/bench/balance_bench.py --compiler /path/to/bhopc --workers 1,4,16

Run it on an otherwise idle machine; the numbers are wall time.
"""

import argparse
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def program(flat, depth, unit, rounds):
    return f"""\
import "std/io";
import "std/os";
import "std/time";

const ROUNDS: u64 = {rounds};
const FLAT: u64 = {flat};
const DEPTH: u64 = {depth};
const UNIT: u64 = {unit};
const FINE_UNIT: u64 = 250;

fn mix(x: u64) u64 {{
    var z = x +% 0x9E3779B97F4A7C15;
    z = (z ^ (z >> 30)) *% 0xBF58476D1CE4E5B9;
    z = (z ^ (z >> 27)) *% 0x94D049BB133111EB;
    return z ^ (z >> 31);
}}

// Steps of a multiply-add chain, which the C compiler cannot shorten.
fn work(seed: u64, steps: u64) u64 {{
    var x = seed | 1;
    var i: u64 = 0;
    while (i < steps) {{
        x = x *% 6364136223846793005 +% 1442695040888963407;
        i += 1;
    }}
    return x >> 33;
}}

// 1 to 128 units, by a hash of the index.
fn units(i: u64) u64 {{
    return (1 as u64) << (mix(i) % 8);
}}

fn flat() u64 {{
    var sum: u64 = 0;
    task_scope {{
        var hs = List[Task[u64]].new();
        for (i in 0..FLAT) {{
            hs.push(spawn work(i, units(i) * UNIT));
        }}
        while (true) {{
            let h = hs.pop() ?? break;
            sum = sum +% h.join();
        }}
    }}
    return sum;
}}

fn tree(id: u64, depth: u64, fine: bool) u64 {{
    if (depth == 0) {{
        if (fine) {{
            return work(id, ((1 as u64) << (mix(id) % 4)) * FINE_UNIT);
        }}
        return work(id, units(id) * UNIT);
    }}
    var sum: u64 = 0;
    task_scope {{
        let a = spawn tree(id * 4, depth - 1, fine);
        let b = spawn tree(id * 4 + 1, depth - 1, fine);
        let c = spawn tree(id * 4 + 2, depth - 1, fine);
        let d = spawn tree(id * 4 + 3, depth - 1, fine);
        sum = a.join() +% b.join() +% c.join() +% d.join();
    }}
    return sum;
}}

fn even() u64 {{
    var total: u64 = 0;
    for (i in 0..FLAT) {{
        total += units(i) * UNIT;
    }}
    let text = os.env("BHOP_WORKERS") ?? "1";
    let n = parse_int[u64](text.as_bytes(), 10) catch 1;
    var sum: u64 = 0;
    task_scope {{
        var hs = List[Task[u64]].new();
        for (i in 0..n) {{
            hs.push(spawn work(i, total / n));
        }}
        while (true) {{
            let h = hs.pop() ?? break;
            sum = sum +% h.join();
        }}
    }}
    return sum;
}}

fn run(which: i64) u64 {{
    if (which == 0) {{ return flat(); }}
    if (which == 3) {{ return even(); }}
    return tree(1, DEPTH, which == 2);
}}

// The pattern in a spawned task; its wall time in ns and its checksum.
fn timed(which: i64) (i64, u64) {{
    let t0 = time.now();
    var sum: u64 = 0;
    task_scope {{
        let h = spawn run(which);
        sum = h.join();
    }}
    return (time.now().since(t0) as i64, sum);
}}

pub fn main() i32 {{
    for (_ in 0..ROUNDS) {{
        for (which in 0..4) {{
            let (ns, sum) = timed(which);
            io.print("{{}} {{}} {{}}\\n", which, ns, sum);
        }}
    }}
    return 0;
}}
"""


def plan(flat, depth, unit):
    """The work of each pattern and its longest task, in steps."""
    def mix(x):
        m = (1 << 64) - 1
        z = (x + 0x9E3779B97F4A7C15) & m
        z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & m
        z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & m
        return z ^ (z >> 31)

    def units(i):
        return 1 << (mix(i) % 8)

    out = {}
    w = [units(i) * unit for i in range(flat)]
    out[0] = (sum(w), max(w))
    leaves = range(4 ** depth, 2 * 4 ** depth)      # ids of the leaves: 1 shifted by 2 bits per level
    w = [units(i) * unit for i in leaves]
    out[1] = (sum(w), max(w))
    w = [(1 << (mix(i) % 4)) * 250 for i in leaves]
    out[2] = (sum(w), max(w))
    out[3] = (1, 0)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--compiler", default=os.path.join(ROOT, "build/bhopc"))
    ap.add_argument("--flat", type=int, default=4000)
    ap.add_argument("--depth", type=int, default=6)
    ap.add_argument("--unit", type=int, default=10000)
    ap.add_argument("--workers", default="1,4,16")
    ap.add_argument("--repeats", type=int, default=3)
    ap.add_argument("--rounds", type=int, default=3)
    args = ap.parse_args()
    counts = [int(w) for w in args.workers.split(",")]
    names = ["flat", "tree", "fine", "even"]
    work = plan(args.flat, args.depth, args.unit)
    with tempfile.TemporaryDirectory(prefix="balance-") as tmp:
        src = os.path.join(tmp, "balance.bhop")
        exe = os.path.join(tmp, "balance")
        with open(src, "w") as fh:
            fh.write(program(args.flat, args.depth, args.unit, args.rounds))
        b = subprocess.run([args.compiler, "build", src, "-o", exe, "--opt=2"],
                           capture_output=True, text=True)
        if b.returncode != 0:
            sys.exit("bhopc build failed:\n" + b.stdout + b.stderr)
        print("flat: %d tasks; tree and fine: %d leaves; best of %d runs of %d rounds; "
              "ms, speedup, share of ideal" % (args.flat, 4 ** args.depth, args.repeats, args.rounds))
        print("%8s" % "workers" + "".join("%24s" % n for n in names))
        best = {}
        sums = {}
        for w in counts:
            env = dict(os.environ, BHOP_WORKERS=str(w))
            for _ in range(args.repeats):
                r = subprocess.run([exe], env=env, capture_output=True, text=True)
                if r.returncode != 0:
                    sys.exit("run failed (workers %d): %s" % (w, r.stderr.strip()))
                for line in r.stdout.split("\n"):
                    f = line.split()
                    if len(f) != 3:
                        continue
                    i, ns, s = int(f[0]), int(f[1]), int(f[2])
                    if i != 3 and sums.setdefault(i, s) != s:
                        sys.exit("pattern %s: checksum %d, then %d" % (names[i], sums[i], s))
                    key = (w, i)
                    best[key] = ns if key not in best else min(best[key], ns)
            cells = []
            for i in range(4):
                ns = best.get((w, i))
                base = best.get((counts[0], i))
                if ns is None or base is None:
                    cells.append("?")
                    continue
                speedup = base / ns * counts[0]
                total, longest = work[i]
                ideal = min(w, total / longest) if longest else w
                cells.append("%.1f %5.2fx %4.0f%%" % (ns / 1e6, speedup, 100 * speedup / ideal))
            print("%8d" % w + "".join("%24s" % c for c in cells))


if __name__ == "__main__":
    main()
