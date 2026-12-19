#!/usr/bin/env python3
"""Differential execution and source-variant equivalence runner (#74).

Compares execution results (exit status, stdout, panic kind) across:
  - bootstrap C backend (when --bootstrap is supplied)
  - self-hosted debug (--opt=debug)
  - self-hosted default (no --opt flag)
  - self-hosted advanced (--opt=3 --verify-lir)

Covers both curated conformance fixtures (with explicit capability exclusions)
and generated source-variant equivalence families:
  - filename & declaration order permutations (#68 class)
  - @inline / @noinline & mixed kernel/ordinary arithmetic contexts (#65 class)
  - helper extraction & equivalent temporaries
  - explicit vs inferred generic arguments
  - conditional moves, observable drop order, aliasing, and control-flow joins
"""
import argparse
import os
from pathlib import Path
import random
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
PANIC_RE = re.compile(r"panic\[([^\]]+)\]")

# Deterministic conformance fixtures exercised across all backends/opt levels.
DEFAULT_CONFORMANCE_CORPUS = [
    "tests/conformance/12-kernels/kernel-poly-wraps-in-kernel.bhop",
    "tests/conformance/12-kernels/kernel-wrapper-inline-wrap.bhop",
    "tests/conformance/12-kernels/kernel-poly-ordinary-overflow-panic.bhop",
    "tests/conformance/09-errors/catch-diverging-move-flow.bhop",
    "tests/conformance/06-statements/for-mut-owned-temp.bhop",
    "tests/conformance/std/sort-owned-elements.bhop",
    "tests/conformance/std/sort-by-key-str-inferred.bhop",
    "tests/conformance/10-modules/type-alias-cross-file-ab",
    "tests/conformance/10-modules/type-alias-cross-file-zy",
    "tests/conformance/10-modules/const-enum-payload",
]


def extract_panic_kind(stderr_text):
    m = PANIC_RE.search(stderr_text)
    return m.group(1) if m else None


def build_and_run(label, compiler, build_flags, target_path, work_dir, verify_backend=None):
    exe = work_dir / f"bin_{label}"
    cmd = [str(compiler), "build"] + list(build_flags) + [str(target_path), "-o", str(exe)]
    if verify_backend is not None:
        cmd.append("--verbose")
    r_build = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
    if r_build.returncode != 0:
        return {
            "stage": "build",
            "cmd": cmd,
            "returncode": r_build.returncode,
            "stdout": r_build.stdout,
            "stderr": r_build.stderr,
            "panic": None,
        }
    if verify_backend is not None and f"backend={verify_backend}" not in r_build.stderr:
        raise AssertionError(f"{label}: expected backend={verify_backend} in verbose stderr, got:\n{r_build.stderr}")
    r_run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
    return {
        "stage": "run",
        "cmd": cmd,
        "returncode": r_run.returncode,
        "stdout": r_run.stdout,
        "stderr": r_run.stderr,
        "panic": extract_panic_kind(r_run.stderr),
    }


def parse_fixture_expectation(target_path):
    """Parse test-contract expectation headers from a conformance fixture (matching tests/run.py)."""
    src_file = target_path / "main.bhop" if target_path.is_dir() else target_path
    if not src_file.is_file():
        return {"expect_panic": None, "expect_exit": 0, "expect_stdout": None}
    expect_panic = None
    expect_exit = 0
    expect_stdout = None
    lines = src_file.read_text(encoding="utf-8").splitlines()
    i = 0
    while i < len(lines):
        raw = lines[i]
        s = raw.strip()
        if not s.startswith("//"):
            if s:
                break
            i += 1
            continue
        body = s[2:].strip()
        i += 1
        if body.startswith("expect-panic:"):
            expect_panic = body.split(":", 1)[1].strip() or "*"
        elif body == "expect-panic":
            expect_panic = "*"
        elif body.startswith("expect-exit:"):
            expect_exit = int(body.split(":", 1)[1].strip())
        elif body == "expect-stdout:":
            block = []
            while i < len(lines):
                if lines[i].startswith("//   "):
                    block.append(lines[i][5:] + "\n")
                elif lines[i] == "//":
                    block.append("\n")
                else:
                    break
                i += 1
            expect_stdout = "".join(block)
        elif body.startswith("expect:"):
            spec = body.split(":", 1)[1].strip()
            if spec.startswith("panic"):
                parts = spec.split(None, 1)
                expect_panic = parts[1].strip() if len(parts) > 1 else "*"
    return {
        "expect_panic": expect_panic,
        "expect_exit": expect_exit,
        "expect_stdout": expect_stdout,
    }


def check_expectation(key, exp):
    """Return error string if observable_key violates fixture expectation, else None."""
    stage, rc, stdout, panic = key
    if stage != "run":
        return f"build failed (stage={stage}, rc={rc})"
    if exp["expect_panic"] is not None:
        if rc != 101:
            return f"expected panic exit 101 (panic[{exp['expect_panic']}]), got exit {rc}"
        if exp["expect_panic"] != "*" and panic != exp["expect_panic"]:
            return f"expected panic[{exp['expect_panic']}], got panic={panic!r}"
        if exp["expect_stdout"] is not None and stdout != exp["expect_stdout"]:
            return f"expected stdout {exp['expect_stdout']!r}, got {stdout!r}"
        return None
    if panic is not None:
        return f"unexpected panic[{panic}]"
    if rc != exp["expect_exit"]:
        return f"expected exit {exp['expect_exit']}, got {rc}"
    if exp["expect_stdout"] is not None and stdout != exp["expect_stdout"]:
        return f"expected stdout {exp['expect_stdout']!r}, got {stdout!r}"
    return None


def observable_key(res):
    return (res["stage"], res["returncode"], res["stdout"], res["panic"])


def save_mismatch(artifact_dir, case_name, seed, sources, results):
    out = Path(artifact_dir) / case_name
    out.mkdir(parents=True, exist_ok=True)
    for rel, text in sources.items():
        p = out / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text, encoding="utf-8")
    lines = [f"case={case_name}", f"seed={seed}", ""]
    for label, res in results.items():
        lines.append(f"=== {label} ===")
        lines.append(f"cmd: {' '.join(res['cmd'])}")
        lines.append(f"stage={res['stage']} rc={res['returncode']} panic={res['panic']!r}")
        lines.append(f"stdout={res['stdout']!r}")
        lines.append(f"stderr={res['stderr']!r}")
        lines.append("")
    (out / "repro.txt").write_text("\n".join(lines), encoding="utf-8")
    return out


def variant_families(rng):
    """Return list of (family_name, [(variant_name, {rel_path: content}), ...])."""
    families = []

    # 1. Mixed kernel/ordinary arithmetic with @inline / @noinline / wrapper depth variants (#65 class)
    arith_variants = []
    for attr_helper in ("", "@inline", "@noinline"):
        for attr_wrap in ("", "@inline", "@noinline"):
            vname = f"helper_{attr_helper or 'plain'}_wrap_{attr_wrap or 'plain'}".replace("@", "")
            code = f"""import "std/io";
{attr_helper} kernel? fn step(x: i32) i32 {{ return x + 1; }}
{attr_wrap} kernel fn wrap_k(x: i32) i32 {{ return step(x); }}
kernel fn wrap_k2(x: i32) i32 {{ return wrap_k(x); }}
pub fn main() {{
    let a = step(41);
    let b = wrap_k(i32.MAX);
    let c = wrap_k2(i32.MAX);
    io.print("{{}} {{}} {{}}\\n", a, b, c);
}}
"""
            arith_variants.append((vname, {"main.bhop": code}))
    families.append(("kernel-inline-variants", arith_variants))

    # 2. Cross-file alias & declaration filename permutations (#68 class)
    names = ["a", "b", "c", "m", "x", "y", "z"]
    perm_variants = []
    for label, (f1, f2, f3) in (
        ("asc", ("a.bhop", "b.bhop", "c.bhop")),
        ("desc", ("z.bhop", "y.bhop", "x.bhop")),
        ("shuffled", tuple(f"{n}.bhop" for n in rng.sample(names, 3))),
    ):
        perm_variants.append((
            label,
            {
                f1: "type A = B;\n",
                f2: "type B = C[i64];\n",
                f3: "type C[T] = List[T];\n",
                "main.bhop": (
                    'import "std/io";\n'
                    "pub fn main() {\n"
                    "    var xs: A = List[i64].new();\n"
                    "    xs.push(10); xs.push(32);\n"
                    '    io.print("{}\\n", xs[0] + xs[1]);\n'
                    "}\n"
                ),
            },
        ))
    families.append(("cross-file-alias-permutations", perm_variants))

    # 3. Conditional moves, observable drop order, aliasing & helper extraction / temporaries
    drop_direct = """import "std/io";
struct Tag { id: i64; }
fn Tag.drop(mut self) { io.print("drop:{}\\n", self.id); }
fn take_tag(t: move Tag) i64 { return t.id * 2; }
fn run(flag: bool) i64 {
    let a = Tag{ id = 1 };
    let b = Tag{ id = 2 };
    var out: i64 = 0;
    if (flag) {
        out = take_tag(move a);
    } else {
        out = a.id + 10;
    }
    return out + b.id;
}
pub fn main() {
    io.print("r1={}\\n", run(true));
    io.print("r2={}\\n", run(false));
}
"""
    drop_extracted = """import "std/io";
struct Tag { id: i64; }
fn Tag.drop(mut self) { io.print("drop:{}\\n", self.id); }
@noinline fn take_tag(t: move Tag) i64 { let v = t.id; return v * 2; }
@noinline fn read_tag(t: Tag) i64 { let id = t.id; return id + 10; }
fn run(flag: bool) i64 {
    let a = Tag{ id = 1 };
    let b = Tag{ id = 2 };
    var out: i64 = 0;
    if (flag) {
        out = take_tag(move a);
    } else {
        out = read_tag(a);
    }
    let bid = b.id;
    return out + bid;
}
pub fn main() {
    let r1 = run(true);
    io.print("r1={}\\n", r1);
    let r2 = run(false);
    io.print("r2={}\\n", r2);
}
"""
    families.append((
        "conditional-move-and-drop-order",
        [("direct", {"main.bhop": drop_direct}), ("extracted-temps", {"main.bhop": drop_extracted})],
    ))

    # 4. Explicit vs inferred generic arguments
    gen_inferred = """import "std/io";
import "std/sort";
struct Item { key: str; }
pub fn main() {
    var xs = List[Item].new();
    xs.push(Item{ key = "zeta" });
    xs.push(Item{ key = "Alpha" });
    xs.push(Item{ key = "beta" });
    sort.sort_by_key(mut xs[..], fn(m) => m.key.to_ascii_lower());
    io.print("{} {} {}\\n", xs[0].key, xs[1].key, xs[2].key);
}
"""
    gen_explicit = """import "std/io";
import "std/sort";
struct Item { key: str; }
fn key_of(m: Item) str { return m.key.to_ascii_lower(); }
pub fn main() {
    var xs = List[Item].new();
    xs.push(Item{ key = "zeta" });
    xs.push(Item{ key = "Alpha" });
    xs.push(Item{ key = "beta" });
    sort.sort_by_key[Item, str](mut xs[..], key_of);
    io.print("{} {} {}\\n", xs[0].key, xs[1].key, xs[2].key);
}
"""
    families.append((
        "generic-explicit-vs-inferred",
        [("inferred", {"main.bhop": gen_inferred}), ("explicit", {"main.bhop": gen_explicit})],
    ))

    return families


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", default=None, help="Path to self-hosted bhopc")
    ap.add_argument("--bootstrap", default=None, help="Optional path to bootstrap C compiler")
    ap.add_argument("--seed", type=int, default=42)
    ap.add_argument("--artifact-dir", default=None, help="Directory to save mismatch reproducers")
    ap.add_argument("--corpus-limit", type=int, default=0, help="Optional limit on conformance corpus cases (0 = all)")
    ap.add_argument("--self-test", action="store_true", help="Verify runner rejects universal build failure and persists artifacts")
    args = ap.parse_args()

    if args.self_test:
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            fake_comp = td_path / "fail_compiler.py"
            fake_comp.write_text("#!/usr/bin/env python3\nimport sys\nsys.stderr.write('simulated build failure\\n')\nsys.exit(1)\n", encoding="utf-8")
            fake_comp.chmod(0o755)
            art_dir = td_path / "persisted_artifacts"
            r = subprocess.run(
                [sys.executable, str(Path(__file__).resolve()),
                 "--compiler", str(fake_comp), "--bootstrap", str(fake_comp),
                 "--corpus-limit", "1", "--artifact-dir", str(art_dir)],
                capture_output=True, text=True, timeout=60,
            )
            assert r.returncode != 0, ("self-test: universal build failure must exit nonzero!", r.stdout, r.stderr)
            assert (art_dir / "conf_0" / "repro.txt").is_file(), ("self-test: repro artifact must persist after exit!", list(art_dir.rglob("*")))
        # Verify expected-panic requires exit 101 (rejects SIGSEGV / exit 139) and validates stdout.
        panic_exp = {"expect_panic": "integer-overflow", "expect_exit": 0, "expect_stdout": "before\n"}
        assert check_expectation(("run", 139, "before\n", "integer-overflow"), panic_exp) is not None, "must reject exit 139 on expected panic"
        assert check_expectation(("run", -11, "before\n", "integer-overflow"), panic_exp) is not None, "must reject signal -11 on expected panic"
        assert check_expectation(("run", 101, "wrong\n", "integer-overflow"), panic_exp) is not None, "must reject wrong stdout on expected panic"
        assert check_expectation(("run", 101, "before\n", "integer-overflow"), panic_exp) is None, "exact exit 101 + panic kind + stdout must pass"
        print("differential-variants: self-test passed")
        return

    if not args.compiler:
        ap.error("--compiler is required unless --self-test is passed")

    compiler = Path(args.compiler).resolve()
    bootstrap = Path(args.bootstrap).resolve() if args.bootstrap else None
    rng = random.Random(args.seed)
    persistent_art_dir = Path(args.artifact_dir).resolve() if args.artifact_dir else (ROOT / "build" / "differential-failures")

    configs = [
        ("self-debug", compiler, ["--opt=debug"], "native"),
        ("self-default", compiler, [], "native"),
        ("self-opt3-verify", compiler, ["--opt=3", "--verify-kir", "--verify-lir"], "native"),
    ]
    skipped = []
    if bootstrap and bootstrap.is_file():
        configs.insert(0, ("bootstrap-c", bootstrap, ["--backend=c", "--opt=2"], None))
    else:
        skipped.append("bootstrap-c (no --bootstrap compiler provided)")

    checked = 0
    failures = []

    with tempfile.TemporaryDirectory() as td:
        base = Path(td)

        # Part A: Conformance corpus across all configs (must agree AND satisfy fixture expectations)
        corpus = DEFAULT_CONFORMANCE_CORPUS[:args.corpus_limit] if args.corpus_limit > 0 else DEFAULT_CONFORMANCE_CORPUS
        for rel in corpus:
            target = ROOT / rel
            if not target.exists():
                skipped.append(f"{rel} (missing)")
                continue
            exp = parse_fixture_expectation(target)
            cdir = base / f"conf_{checked}"
            cdir.mkdir()
            results = {}
            for label, comp, flags, vback in configs:
                results[label] = build_and_run(label, comp, flags, target, cdir, verify_backend=vback)
            keys = {label: observable_key(res) for label, res in results.items()}
            exp_errs = {label: err for label, k in keys.items() if (err := check_expectation(k, exp)) is not None}
            if len(set(keys.values())) != 1 or exp_errs:
                art = save_mismatch(persistent_art_dir, f"conf_{checked}", args.seed, {}, results)
                failures.append((rel, keys, exp_errs, art))
            checked += 1

        # Part B: Source-variant families across all configs AND across variants
        for fam_name, variants in variant_families(rng):
            fam_keys = {}
            fam_results = {}
            fam_sources = {}
            for vname, files in variants:
                vdir = base / f"{fam_name}_{vname}"
                vdir.mkdir(parents=True)
                for rpath, content in files.items():
                    (vdir / rpath).write_text(content, encoding="utf-8")
                    fam_sources[f"{vname}/{rpath}"] = content
                target = vdir if len(files) > 1 else (vdir / "main.bhop")
                for label, comp, flags, vback in configs:
                    res = build_and_run(f"{vname}_{label}", comp, flags, target, vdir, verify_backend=vback)
                    full_label = f"{vname}:{label}"
                    fam_results[full_label] = res
                    fam_keys[full_label] = observable_key(res)
            # Every variant under every config must build, exit 0 without panic, and match identically
            bad_runs = {
                k: v for k, v in fam_keys.items()
                if v[0] != "run" or v[1] != 0 or v[3] is not None
            }
            if len(set(fam_keys.values())) != 1 or bad_runs:
                art = save_mismatch(persistent_art_dir, fam_name, args.seed, fam_sources, fam_results)
                failures.append((fam_name, fam_keys, bad_runs, art))
            checked += 1

    print(f"differential-variants: checked={checked} configs={[c[0] for c in configs]} skipped={skipped} failures={len(failures)}")
    if failures:
        for name, keys, extra, art in failures:
            print(f"MISMATCH in {name} (repro: {art}):")
            if extra:
                print(f"  expectation_errors: {extra}")
            for k, v in keys.items():
                print(f"  {k}: {v}")
        sys.exit(1)


if __name__ == "__main__":
    main()
