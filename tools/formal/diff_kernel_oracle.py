#!/usr/bin/env python3
"""Differential oracle driver: Lean-proved KernelTile & KernelUniform vs bhopc.

Runs the exact Lean-proved executable checkers compiled into
`formal/lean/.lake/build/bin/bhop_oracle` side-by-side against `bhopc`:

1. **Kernel Tile Transfer Bounds (`BunnyHopper.KernelTile.transferFitsU64` / `transferFitsSplit32`)**:
   Compiles a small tile-transfer harness with both `--backend=c` and
   `--backend=native`, and executes targeted edge cases + seeded random
   transfers (`load_or`, `load_t_or`, `store_bounds` on 8x8, 8x16, 16x8).
   Optional Metal and PTX modes dispatch the same kernels on hardware. Check
   `OK` vs `TRAP` (including empty rectangles, transpose, and 64-bit overflow).

2. **Kernel Workgroup/Subgroup Uniformity (`BunnyHopper.KernelUniform.checkProg`)**:
   Generates paired `(S-expr, .bhop)` kernel programs (targeted adversarial
   cases + seeded random fuzzer) and compares Lean's proved `checkProg`
   verdict against `bhopc check --diagnostics=json` (`non-uniform-workgroup-op`).

Each reference checker verdict comes
directly from `formal/lean/.lake/build/bin/bhop_oracle`.
"""

from __future__ import annotations

import argparse
import json
import os
import random
import re
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import List, Optional, Tuple


U64_MAX = (1 << 64) - 1
U64_HALF = 1 << 63
U32_MOD = 1 << 32
BUF_CAP = 512


# ---------------------------------------------------------------------------
# Lean oracle client (persistent streaming subprocess)
# ---------------------------------------------------------------------------

class LeanOracle:
    def __init__(self, binary: Path):
        self.proc = subprocess.Popen(
            [str(binary)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
        )

    def query(self, sexpr: str) -> str:
        assert self.proc.stdin is not None and self.proc.stdout is not None
        self.proc.stdin.write(sexpr + "\n")
        self.proc.stdin.flush()
        line = self.proc.stdout.readline()
        if not line:
            err = self.proc.stderr.read() if self.proc.stderr else ""
            raise RuntimeError(f"bhop_oracle exited unexpectedly: {err}")
        return line.strip()

    def close(self) -> None:
        if self.proc.stdin:
            self.proc.stdin.close()
        self.proc.wait(timeout=5)


# ---------------------------------------------------------------------------
# Part A: Kernel Tile Transfer Bounds differential suite
# ---------------------------------------------------------------------------

# (op_id, op_name, rows, cols, transposed)
TILE_OPS: List[Tuple[int, str, int, int, bool]] = [
    (0, "load_or_8x8",       8,  8, False),
    (1, "load_t_or_8x8",     8,  8, True),
    (2, "store_bounds_8x8",  8,  8, False),
    (3, "load_or_8x16",      8, 16, False),
    (4, "load_t_or_8x16",    8, 16, True),
    (5, "load_or_16x8",     16,  8, False),
    (6, "load_t_or_16x8",   16,  8, True),
    (7, "store_bounds_16x8", 16, 8, False),
]


@dataclass(frozen=True)
class TileCase:
    name: str
    op_id: int
    rows: int
    cols: int
    transposed: bool
    offset: int
    stride: int
    valid_rows: int
    valid_cols: int
    slice_len: int

    def sexpr(self) -> str:
        tr = "true" if self.transposed else "false"
        return (
            f"(kernel-tile {self.rows} {self.cols} {tr} "
            f"{self.offset} {self.stride} {self.valid_rows} {self.valid_cols} {self.slice_len})"
        )


def tile_source(backend: str) -> str:
    """Use identical kernel bodies for direct calls and explicit device entries."""
    kernels = []
    calls = []
    for op, name, rows, cols, transposed in TILE_OPS:
        tile = f"tile[f32, {rows}, {cols}]"
        if name.startswith("store"):
            body = f"{tile}.fill(-7.0).store_bounds(dst, off, stride, vr, vc);"
        else:
            load = "load_t_or" if transposed else "load_or"
            body = f"{tile}.{load}(src, off, stride, vr, vc, -3.0).store(dst, 0, {cols});"
        kernels.append(f"kernel fn k_{name}(src: []f32, dst: []mut f32, off: usize, "
                       f"stride: usize, vr: usize, vc: usize) {{ {body} }}")
        calls.append(f"if (op == {op}) {{ k_{name}(src[..src_len], mut dst[..dst_len], "
                     "off, stride, vr, vc); }")
    imports = 'import "std/io";\nimport "std/os";'
    launch = "\n".join(calls)
    if backend in ("metal", "ptx"):
        imports += f'\nimport "pkg/{backend}";'
        names = ", ".join(f'"k_{name}"' for _, name, *_ in TILE_OPS)
        if backend == "metal":
            dispatch = """
    var batch = metal.Batch.new();
    unsafe {
        batch.add[u8](names[op], bindings[..], params[..], [3]u32{32, 1, 1});
        batch.run(mut session) catch (e) {
            match (e) { .ExecutionFailed => { trapped = true; } _ => panic("Metal dispatch failed"), }
        };
    }"""
        else:
            dispatch = """
    unsafe {
        session.launch(names[op], bindings[..], params[..], 32) catch (e) {
            match (e) { .IndexOutOfBounds => { trapped = true; } _ => panic("PTX dispatch failed"), }
        };
    }"""
        launch = f"""
    var session = {backend}.Session.open() catch (_) {{ panic("required {backend} device unavailable"); }};
    let input = session.zeros(sizeof([513]f32)) catch panic("input allocation");
    let output = session.zeros(sizeof([513]f32)) catch panic("output allocation");
    unsafe {{
        input.upload(0, raw_slice(ptr_cast[u8](src[..].ptr()), sizeof([513]f32))) catch panic("input upload");
        output.upload(0, raw_slice(ptr_cast[u8](dst[..].ptr()), sizeof([513]f32))) catch panic("output upload");
    }}
    let storing = {" || ".join(f"op == {op}" for op, name, *_ in TILE_OPS if name.startswith("store"))};
    let sizes = [{len(TILE_OPS)}]usize{{{", ".join(str(r*c) for _, _, r, c, _ in TILE_OPS)}}};
    let lanes = sizes[op];
    let destination = if (storing) output.slice(0, 4 * dst_len) catch panic("output binding")
                      else {backend}.output[f32](mut dst[0..lanes]);
    let bindings = [2]{backend}.Transfer{{
        input.slice(0, 4 * src_len) catch panic("input binding"),
        destination
    }};
    let names = [{len(TILE_OPS)}]str{{{names}}};
    let scalars = [4]usize{{ off, stride, vr, vc }};
    var params = [32]u8{{}};
    for (j in 0..4 as usize) {{
        for (i in 0..8 as usize) {{ params[8*j+i] = ((scalars[j] >> (8*i)) & 255) as u8; }}
    }}
    {dispatch}
    if (storing) {{ unsafe {{
        output.download(0, mut raw_slice_mut(ptr_cast[u8](ptr_of(mut dst[0])), sizeof([513]f32))) catch panic("download");
    }} }}
"""
    return imports + "\n" + "\n".join(kernels) + """
fn number(s: str) usize {
    var acc: usize = 0;
    for (c in s.bytes()) { acc = acc * 10 + ((c - 48) as usize); }
    return acc;
}
pub fn main() {
    let args = os.args() catch panic("args");
    let op = number(args[1]);
    let off = number(args[2]);
    let stride = number(args[3]);
    let vr = number(args[4]);
    let vc = number(args[5]);
    let src_len = number(args[6]);
    let dst_len = number(args[7]);
    var src = [513]f32{};
    var dst = [513]f32{};
    for (i in 0..src.len()) { src[i] = (i + 1) as f32; dst[i] = -9.0; }
    var trapped = false;
""" + launch + """
    io.print("{}\\n", trapped);
    for (v in dst) { io.print("{}\\n", v as i32); }
}
"""


def targeted_tile_cases() -> List[TileCase]:
    cases: List[TileCase] = []

    def add(name: str, op_id: int, off: int, stride: int, vr: int, vc: int, slen: int) -> None:
        _, _, rows, cols, tr = TILE_OPS[op_id]
        cases.append(TileCase(name, op_id, rows, cols, tr, off, stride, vr, vc, slen))

    # Exact boundaries (8x8)
    add("8x8_exact_ok", 0, 0, 8, 8, 8, 64)
    add("8x8_exact_oob", 0, 0, 8, 8, 8, 63)
    add("8x8_store_exact_ok", 2, 0, 8, 8, 8, 64)
    add("8x8_store_exact_oob", 2, 0, 8, 8, 8, 63)
    add("8x8_offset_exact_ok", 0, 10, 11, 8, 8, 10 + 7 * 11 + 8)
    add("8x8_offset_exact_oob", 0, 10, 11, 8, 8, 10 + 7 * 11 + 7)

    # Empty rectangles with extreme overflow-inducing offset/stride
    add("empty_vr0_extreme", 0, U64_MAX, U64_HALF, 0, 8, 0)
    add("empty_vc0_extreme", 2, U64_MAX, U64_HALF, 8, 0, 0)
    add("empty_both_transpose", 1, U64_MAX, U64_MAX, 0, 0, 0)

    # Single active row (rlast = 0): huge stride does NOT overflow
    add("single_row_huge_stride_ok", 0, 0, U64_MAX, 1, 8, 8)
    add("single_row_huge_stride_oob", 0, 0, U64_MAX, 1, 8, 7)
    add("single_row_off_overflow", 0, U64_MAX, 0, 1, 2, 64)

    # Stride overflow / wrap-around traps
    add("stride_wrap_2p63_load", 0, 0, U64_HALF, 3, 1, 64)
    add("stride_wrap_2p63_store", 2, 0, U64_HALF, 3, 1, 64)
    add("stride_split32_hi_oob", 0, 0, U32_MOD, 2, 1, 64)
    add("offset_plus_rspan_overflow", 2, U64_MAX - 7, 8, 2, 1, 64)
    add("rspan_plus_clast_overflow", 0, 0, U64_MAX, 2, 2, 64)

    # Clamping valid_rows/valid_cols > mem_rows/mem_cols
    add("clamp_u64max_ok", 0, 0, 8, U64_MAX, U64_MAX, 64)
    add("clamp_u64max_oob", 0, 0, 8, U64_MAX, U64_MAX, 63)

    # Rectangular 8x16 and 16x8, normal vs transposed (verifying mem_rows/mem_cols swap)
    # load_or 8x16: mem_rows=8, mem_cols=16 -> last = 7*16 + 15 = 127 -> len 128 OK, 127 TRAP
    add("8x16_norm_exact_ok", 3, 0, 16, 8, 16, 128)
    add("8x16_norm_exact_oob", 3, 0, 16, 8, 16, 127)
    # load_t_or 8x16: mem_rows=16, mem_cols=8 -> with stride=10, last = 15*10 + 7 = 157 -> len 158 OK, 157 TRAP
    add("8x16_trans_exact_ok", 4, 0, 10, 16, 8, 158)
    add("8x16_trans_exact_oob", 4, 0, 10, 16, 8, 157)
    # load_or 16x8: mem_rows=16, mem_cols=8 -> with stride=9, last = 15*9 + 7 = 142 -> len 143 OK, 142 TRAP
    add("16x8_norm_exact_ok", 5, 0, 9, 16, 8, 143)
    add("16x8_norm_exact_oob", 5, 0, 9, 16, 8, 142)
    # load_t_or 16x8: mem_rows=8, mem_cols=16 -> with stride=20, last = 7*20 + 15 = 155 -> len 156 OK, 155 TRAP
    add("16x8_trans_exact_ok", 6, 0, 20, 8, 16, 156)
    add("16x8_trans_exact_oob", 6, 0, 20, 8, 16, 155)
    # store_bounds 16x8 with stride=0 (broadcast/overlapping rows)
    add("16x8_store_stride0_ok", 7, 5, 0, 16, 8, 13)
    add("16x8_store_stride0_oob", 7, 5, 0, 16, 8, 12)

    return cases


def random_tile_cases(rng: random.Random, count: int) -> List[TileCase]:
    cases: List[TileCase] = []
    edge_u64s = [0, 1, 2, 7, 8, 16, 32, 64, U32_MOD - 1, U32_MOD, U64_HALF, U64_MAX - 8, U64_MAX]
    for i in range(count):
        op_id, op_name, rows, cols, tr = rng.choice(TILE_OPS)
        mem_r = cols if tr else rows
        mem_c = rows if tr else cols
        mode = rng.random()
        if mode < 0.45:
            # Near-boundary normal case
            vr = rng.randint(0, mem_r + 3)
            vc = rng.randint(0, mem_c + 3)
            stride = rng.randint(0, 24)
            off = rng.randint(0, 32)
            ar = min(mem_r, vr)
            ac = min(mem_c, vc)
            if ar == 0 or ac == 0:
                slen = rng.randint(0, BUF_CAP)
            else:
                last = off + (ar - 1) * stride + (ac - 1)
                delta = rng.choice([-2, -1, 0, 1, 2, 5])
                slen = max(0, min(BUF_CAP, last + 1 + delta))
        elif mode < 0.75:
            # Overflow / extreme u64 stress
            vr = rng.choice([0, 1, 2, 3, mem_r, U64_MAX])
            vc = rng.choice([0, 1, 2, mem_c, U64_MAX])
            stride = rng.choice(edge_u64s)
            off = rng.choice(edge_u64s)
            slen = rng.randint(0, BUF_CAP)
        else:
            # Fully random small-to-medium parameters
            vr = rng.randint(0, 20)
            vc = rng.randint(0, 20)
            stride = rng.randint(0, 40)
            off = rng.randint(0, 100)
            slen = rng.randint(0, BUF_CAP)
        cases.append(TileCase(f"fuzz_{i:03d}_{op_name}", op_id, rows, cols, tr, off, stride, vr, vc, slen))
    return cases


def build_tile_harness(bhopc: Path, tmpdir: Path, backend: str) -> Path:
    project = tmpdir / backend
    project.mkdir()
    (project / "main.bhop").write_text(tile_source(backend), encoding="utf-8")
    device = backend in ("metal", "ptx")
    if device:
        entries = " ".join("k_" + name for _, name, *_ in TILE_OPS)
        (project / "bhop.manifest").write_text(f"kernel {backend} {entries}\n")
    flags = [] if device else [f"--backend={backend}"]
    out_bin = tmpdir / f"tile_harness_{backend}"
    res = subprocess.run(
        [str(bhopc), "build", *flags, "-o", str(out_bin), str(project)],
        capture_output=True,
        text=True,
        timeout=60,
    )
    if res.returncode != 0:
        raise RuntimeError(
            f"failed to build tile harness ({backend}):\n{res.stdout}\n{res.stderr}"
        )
    return out_bin


def run_tile_harness(binary: Path, c: TileCase, backend: str) -> Tuple[str, str]:
    res = subprocess.run(
        [
            str(binary),
            str(c.op_id),
            str(c.offset),
            str(c.stride),
            str(c.valid_rows),
            str(c.valid_cols),
            str(BUF_CAP if TILE_OPS[c.op_id][1].startswith("store") else c.slice_len),
            str(c.slice_len if TILE_OPS[c.op_id][1].startswith("store") else BUF_CAP),
        ],
        capture_output=True,
        text=True,
        timeout=10,
    )
    if res.returncode != 0:
        if backend in ("c", "native") and res.stderr.startswith("panic[index-out-of-bounds]:"):
            return ("TRAP", res.stderr)
        return ("UNEXPECTED", res.stderr or f"exit {res.returncode}")
    lines = res.stdout.splitlines()
    if not lines or lines[0] not in ("true", "false"):
        return ("UNEXPECTED", res.stdout)
    trapped = lines[0] == "true"
    expected = [-9] * (BUF_CAP + 1)
    if not trapped:
        store = TILE_OPS[c.op_id][1].startswith("store")
        for r in range(c.rows):
            for col in range(c.cols):
                y, x = (col, r) if c.transposed else (r, col)
                active = y < c.valid_rows and x < c.valid_cols
                index = c.offset + y * c.stride + x
                if active and index >= c.slice_len:
                    return ("UNEXPECTED", f"accepted address {index} outside logical slice")
                if store and active:
                    expected[index] = -7
                elif not store:
                    expected[r * c.cols + col] = index + 1 if active else -3
    if lines[1:] != list(map(str, expected)):
        for i, (actual, wanted) in enumerate(zip(lines[1:], expected)):
            if actual != str(wanted):
                return ("VALUE_MISMATCH", f"dst[{i}]={actual}, expected {wanted}")
        return ("VALUE_MISMATCH", f"got {len(lines)-1} destination elements, expected {len(expected)}")
    return ("TRAP" if trapped else "OK", "")


# ---------------------------------------------------------------------------
# Part B: Kernel Uniformity differential suite
# ---------------------------------------------------------------------------

@dataclass(frozen=True)
class KExpr:
    kind: str
    n: int = 0
    a: Optional["KExpr"] = None
    b: Optional["KExpr"] = None

    def sexpr(self) -> str:
        if self.kind == "const":
            return f"(const {self.n})"
        if self.kind in ("wg-id", "sg-idx", "sg-lane", "local-idx"):
            return self.kind
        if self.kind == "var":
            return f"(var {self.n})"
        if self.kind == "slice-read":
            assert self.a is not None
            return f"(slice-read {self.a.sexpr()})"
        if self.kind == "bcast":
            assert self.a is not None and self.b is not None
            return f"(bcast {self.a.sexpr()} {self.b.sexpr()})"
        if self.kind in ("add", "eq"):
            assert self.a is not None and self.b is not None
            return f"({self.kind} {self.a.sexpr()} {self.b.sexpr()})"
        raise ValueError(self.kind)

    def bhop(self) -> str:
        if self.kind == "const":
            return f"({self.n} as u32)"
        if self.kind == "wg-id":
            return "(workgroup.id_x() as u32)"
        if self.kind == "sg-idx":
            return "(subgroup.index() as u32)"
        if self.kind == "sg-lane":
            return "subgroup.lane()"
        if self.kind == "local-idx":
            return "(workgroup.local_index() as u32)"
        if self.kind == "var":
            return f"v{self.n}"
        if self.kind == "slice-read":
            assert self.a is not None
            return f"(out[({self.a.bhop()}) as usize] as u32)"
        if self.kind == "bcast":
            assert self.a is not None and self.b is not None
            return f"subgroup.broadcast({self.a.bhop()}, {self.b.bhop()})"
        if self.kind == "add":
            assert self.a is not None and self.b is not None
            return f"({self.a.bhop()} + {self.b.bhop()})"
        if self.kind == "eq":
            assert self.a is not None and self.b is not None
            return f"eq_u32({self.a.bhop()}, {self.b.bhop()})"
        raise ValueError(self.kind)


def ke_const(n: int) -> KExpr: return KExpr("const", n=n)
def ke_wg_id() -> KExpr: return KExpr("wg-id")
def ke_sg_idx() -> KExpr: return KExpr("sg-idx")
def ke_sg_lane() -> KExpr: return KExpr("sg-lane")
def ke_local_idx() -> KExpr: return KExpr("local-idx")
def ke_var(x: int) -> KExpr: return KExpr("var", n=x)
def ke_read(idx: KExpr) -> KExpr: return KExpr("slice-read", a=idx)
def ke_bcast(val: KExpr, src: KExpr) -> KExpr: return KExpr("bcast", a=val, b=src)
def ke_add(a: KExpr, b: KExpr) -> KExpr: return KExpr("add", a=a, b=b)
def ke_eq(a: KExpr, b: KExpr) -> KExpr: return KExpr("eq", a=a, b=b)


@dataclass(frozen=True)
class KStmt:
    kind: str
    var_idx: int = 0
    e1: Optional[KExpr] = None
    e2: Optional[KExpr] = None
    thn: Tuple["KStmt", ...] = ()
    els: Tuple["KStmt", ...] = ()

    def sexpr(self) -> str:
        if self.kind == "wg-barrier":
            return "wg-barrier"
        if self.kind == "assign":
            assert self.e1 is not None
            return f"(assign {self.var_idx} {self.e1.sexpr()})"
        if self.kind == "slice-write":
            assert self.e1 is not None and self.e2 is not None
            return f"(slice-write {self.e1.sexpr()} {self.e2.sexpr()})"
        if self.kind == "tile-fill-store":
            assert self.e1 is not None and self.e2 is not None
            return f"(tile-fill-store {self.e1.sexpr()} {self.e2.sexpr()})"
        if self.kind == "if":
            assert self.e1 is not None
            t_s = " ".join(s.sexpr() for s in self.thn)
            e_s = " ".join(s.sexpr() for s in self.els)
            return f"(if {self.e1.sexpr()} ({t_s}) ({e_s}))"
        raise ValueError(self.kind)

    def bhop(self, indent: str = "    ") -> str:
        if self.kind == "wg-barrier":
            return f"{indent}workgroup.barrier();"
        if self.kind == "assign":
            assert self.e1 is not None
            return f"{indent}v{self.var_idx} = {self.e1.bhop()};"
        if self.kind == "slice-write":
            assert self.e1 is not None and self.e2 is not None
            return f"{indent}out[({self.e1.bhop()}) as usize] = ({self.e2.bhop()}) as f32;"
        if self.kind == "tile-fill-store":
            assert self.e1 is not None and self.e2 is not None
            return f"{indent}tile[f32, 8, 8].fill(({self.e1.bhop()}) as f32).store(out, ({self.e2.bhop()}) as usize, 8);"
        if self.kind == "if":
            assert self.e1 is not None
            if self.e1.kind == "eq":
                assert self.e1.a is not None and self.e1.b is not None
                cond_s = f"({self.e1.a.bhop()}) == ({self.e1.b.bhop()})"
            else:
                cond_s = f"({self.e1.bhop()}) != (0 as u32)"
            lines = [f"{indent}if ({cond_s}) {{"]
            for s in self.thn:
                lines.append(s.bhop(indent + "    "))
            if self.els:
                lines.append(f"{indent}}} else {{")
                for s in self.els:
                    lines.append(s.bhop(indent + "    "))
            lines.append(f"{indent}}}")
            return "\n".join(lines)
        raise ValueError(self.kind)


def ks_barrier() -> KStmt: return KStmt("wg-barrier")
def ks_assign(x: int, e: KExpr) -> KStmt: return KStmt("assign", var_idx=x, e1=e)
def ks_write(idx: KExpr, e: KExpr) -> KStmt: return KStmt("slice-write", e1=idx, e2=e)
def ks_tile(val: KExpr, off: KExpr) -> KStmt: return KStmt("tile-fill-store", e1=val, e2=off)
def ks_if(cond: KExpr, thn: List[KStmt], els: Optional[List[KStmt]] = None) -> KStmt:
    return KStmt("if", e1=cond, thn=tuple(thn), els=tuple(els or []))


@dataclass(frozen=True)
class UniformCase:
    name: str
    stmts: Tuple[KStmt, ...]

    def sexpr(self) -> str:
        body = " ".join(s.sexpr() for s in self.stmts)
        return f"(kernel-uniform {body})" if body else "(kernel-uniform)"

    def bhop(self) -> str:
        body = "\n".join(s.bhop("    ") for s in self.stmts)
        return (
            "kernel fn eq_u32(a: u32, b: u32) u32 {\n"
            "    if (a == b) { return 1; }\n"
            "    return 0;\n"
            "}\n"
            "kernel fn k(out: []mut f32) {\n"
            "    var v0: u32 = 0;\n"
            "    var v1: u32 = 0;\n"
            "    var v2: u32 = 0;\n"
            f"{body}\n"
            "}\n"
            "pub fn main() {}\n"
        )


def targeted_uniform_cases() -> List[UniformCase]:
    return [
        # Disjoint slice write does NOT taint descriptor, DOES taint elements
        UniformCase("disjoint_write_tile_ok", (
            ks_write(ke_add(ke_const(64), ke_local_idx()), ke_local_idx()),
            ks_tile(ke_const(1), ke_const(0)),
        )),
        UniformCase("mutated_slice_read_reject", (
            ks_write(ke_add(ke_const(64), ke_local_idx()), ke_local_idx()),
            ks_tile(ke_read(ke_const(0)), ke_const(0)),
        )),
        # Read BEFORE lane-varying write is uniform; read AFTER is tainted
        UniformCase("read_before_write_ok", (
            ks_assign(0, ke_read(ke_const(0))),
            ks_write(ke_const(0), ke_sg_lane()),
            ks_tile(ke_var(0), ke_const(0)),
        )),
        UniformCase("read_after_write_reject", (
            ks_write(ke_const(0), ke_sg_lane()),
            ks_assign(0, ke_read(ke_const(0))),
            ks_tile(ke_var(0), ke_const(0)),
        )),
        # Subgroup broadcast: srcLane uniform vs srcLane lane-varying
        UniformCase("bcast_uniform_src_tile_ok", (
            ks_if(ke_eq(ke_bcast(ke_sg_lane(), ke_const(0)), ke_const(0)), [
                ks_tile(ke_const(1), ke_const(0)),
            ]),
        )),
        UniformCase("bcast_lane_src_tile_reject", (
            ks_if(ke_eq(ke_bcast(ke_sg_lane(), ke_sg_lane()), ke_const(0)), [
                ks_tile(ke_const(1), ke_const(0)),
            ]),
        )),
        UniformCase("bcast_uniform_src_wg_barrier_reject", (
            ks_if(ke_eq(ke_bcast(ke_sg_lane(), ke_const(0)), ke_const(0)), [
                ks_barrier(),
            ]),
        )),
        # subgroup.index() is subgroup-uniform, NOT workgroup-uniform
        UniformCase("sg_idx_branch_tile_ok", (
            ks_if(ke_eq(ke_sg_idx(), ke_const(0)), [
                ks_tile(ke_sg_idx(), ke_sg_idx()),
            ]),
        )),
        UniformCase("sg_idx_branch_barrier_reject", (
            ks_if(ke_eq(ke_sg_idx(), ke_const(0)), [
                ks_barrier(),
            ]),
        )),
        # workgroup.id_x() is both workgroup- and subgroup-uniform
        UniformCase("wg_id_branch_barrier_and_tile_ok", (
            ks_if(ke_eq(ke_wg_id(), ke_const(0)), [
                ks_barrier(),
                ks_tile(ke_wg_id(), ke_const(0)),
            ]),
        )),
        # Control-flow taint into variable + strong overwrite
        UniformCase("cf_taint_var_reject", (
            ks_if(ke_eq(ke_sg_lane(), ke_const(0)), [
                ks_assign(0, ke_const(1)),
            ]),
            ks_tile(ke_var(0), ke_const(0)),
        )),
        UniformCase("cf_taint_strong_overwrite_ok", (
            ks_if(ke_eq(ke_sg_lane(), ke_const(0)), [
                ks_assign(0, ke_const(1)),
            ]),
            ks_assign(0, ke_const(2)),
            ks_tile(ke_var(0), ke_const(0)),
        )),
        UniformCase("cf_taint_both_branches_reject", (
            ks_if(ke_eq(ke_sg_lane(), ke_const(0)), [
                ks_assign(0, ke_const(1)),
            ], [
                ks_assign(0, ke_const(1)),
            ]),
            ks_tile(ke_var(0), ke_const(0)),
        )),
        # Non-uniform tile offset
        UniformCase("non_uniform_tile_offset_reject", (
            ks_tile(ke_const(1), ke_sg_lane()),
        )),
        # Nested uniform + divergent branches
        UniformCase("nested_wg_then_sg_tile_ok", (
            ks_if(ke_eq(ke_wg_id(), ke_const(1)), [
                ks_barrier(),
                ks_if(ke_eq(ke_sg_idx(), ke_const(0)), [
                    ks_tile(ke_const(3), ke_const(0)),
                ]),
            ]),
        )),
    ]


def gen_random_expr(rng: random.Random, depth: int = 0) -> KExpr:
    if depth >= 2 or rng.random() < 0.55:
        choice = rng.choice([
            "const", "const", "wg-id", "sg-idx", "sg-lane", "local-idx",
            "var", "var", "read",
        ])
        if choice == "const":
            return ke_const(rng.randint(0, 4))
        if choice == "wg-id":
            return ke_wg_id()
        if choice == "sg-idx":
            return ke_sg_idx()
        if choice == "sg-lane":
            return ke_sg_lane()
        if choice == "local-idx":
            return ke_local_idx()
        if choice == "var":
            return ke_var(rng.randint(0, 2))
        return ke_read(ke_const(rng.randint(0, 3)))
    op = rng.choice(["add", "eq", "bcast", "read"])
    if op == "add":
        return ke_add(gen_random_expr(rng, depth + 1), gen_random_expr(rng, depth + 1))
    if op == "eq":
        return ke_eq(gen_random_expr(rng, depth + 1), gen_random_expr(rng, depth + 1))
    if op == "bcast":
        return ke_bcast(gen_random_expr(rng, depth + 1), gen_random_expr(rng, depth + 1))
    return ke_read(gen_random_expr(rng, depth + 1))


def gen_random_stmts(rng: random.Random, n: int, depth: int = 0) -> List[KStmt]:
    stmts: List[KStmt] = []
    for _ in range(n):
        kinds = ["assign", "assign", "slice-write", "tile", "barrier"]
        if depth < 2:
            kinds.extend(["if", "if"])
        kind = rng.choice(kinds)
        if kind == "assign":
            stmts.append(ks_assign(rng.randint(0, 2), gen_random_expr(rng)))
        elif kind == "slice-write":
            stmts.append(ks_write(gen_random_expr(rng), gen_random_expr(rng)))
        elif kind == "tile":
            stmts.append(ks_tile(gen_random_expr(rng), gen_random_expr(rng)))
        elif kind == "barrier":
            stmts.append(ks_barrier())
        else:
            cond = ke_eq(gen_random_expr(rng), ke_const(0)) if rng.random() < 0.7 else gen_random_expr(rng)
            thn = gen_random_stmts(rng, rng.randint(1, 2), depth + 1)
            els = gen_random_stmts(rng, rng.randint(0, 2), depth + 1) if rng.random() < 0.5 else []
            stmts.append(ks_if(cond, thn, els))
    return stmts


def random_uniform_cases(rng: random.Random, count: int) -> List[UniformCase]:
    cases: List[UniformCase] = []
    for i in range(count):
        stmts = gen_random_stmts(rng, rng.randint(2, 5))
        # Ensure at least one collective/tile op so the test is non-trivial
        if not any(s.kind in ("tile-fill-store", "wg-barrier", "if") for s in stmts):
            stmts.append(ks_tile(ke_var(0), ke_const(0)))
        cases.append(UniformCase(f"fuzz_{i:03d}", tuple(stmts)))
    return cases


def check_uniform_bhopc(bhopc: Path, tmpdir: Path, case: UniformCase) -> Tuple[str, List[str]]:
    src = tmpdir / f"{case.name}.bhop"
    src.write_text(case.bhop(), encoding="utf-8")
    res = subprocess.run(
        [str(bhopc), "check", "--diagnostics=json", str(src)],
        capture_output=True,
        text=True,
        timeout=30,
    )
    if res.returncode == 0:
        return ("OK", [])
    slugs: List[str] = []
    for stream in (res.stdout, res.stderr):
        for line in stream.splitlines():
            line = line.strip()
            if not line.startswith("{"):
                continue
            try:
                obj = json.loads(line)
            except json.JSONDecodeError:
                continue
            slug = obj.get("slug") or obj.get("code")
            if isinstance(slug, str):
                slugs.append(slug)
            diags = obj.get("diagnostics")
            if isinstance(diags, list):
                for d in diags:
                    if isinstance(d, dict) and isinstance(d.get("slug"), str):
                        slugs.append(d["slug"])
    if "non-uniform-workgroup-op" in slugs:
        return ("REJECT", slugs)
    return (f"CHECK_ERROR({slugs or [res.stderr.strip()[:120]]})", slugs)


# ---------------------------------------------------------------------------
# Main runner
# ---------------------------------------------------------------------------

def check_workgroup(oracle: LeanOracle, bhopc: Path, tmp: Path, target: str) -> None:
    fixtures = Path(__file__).with_name("fixtures")
    project = tmp / f"workgroup-{target}"
    project.mkdir()
    kernels = (fixtures / "kernel-workgroup.bhop").read_text()
    expected = [n for x in (0, 37) for n in oracle.query(f"(kernel-lane {x})").split()]
    device = target in ("metal", "ptx")
    if device:
        host = (fixtures / "kernel-workgroup-host.bhop.in").read_text()
        host = host.replace("TARGET", target).replace("SESSION", "mut gpu" if target == "metal" else "gpu")
        host = host.replace("BOUNDS_ERROR", "ExecutionFailed" if target == "metal" else "IndexOutOfBounds")
        (project / "bhop.manifest").write_text(f"kernel {target} single geometry handoff fail_before_barrier\n")
        expected.append(str(0x87654321))
    else:
        host = """
pub fn main() {
    for (v in [2]u32{ 0, 37 }) {
        let input = [1]u32{ v };
        var out = [7]u32{};
        single(input[..], mut out[..], 0);
        for (x in out) { io.print("{}\\n", x); }
    }
    var coords = [7]usize{};
    geometry(mut coords[..]);
    for (x in coords) { io.print("{}\\n", x); }
}
"""
        expected.extend(("0", "0", "1", "0", "0", "1", "1"))
    (project / "main.bhop").write_text('import "std/io";\n' + host + kernels)
    exe = tmp / f"group-{target}"
    flags = [] if device else [f"--backend={target}"]
    subprocess.run([bhopc, "build", *flags, project, "-o", exe], timeout=60, check=True)
    proc = subprocess.run([exe], capture_output=True, text=True, timeout=30)
    lines = proc.stdout.splitlines()
    if device and not proc.returncode:
        # Physical subgroup width is a device property. Check that the local
        # coordinates partition this full workgroup into distinct lanes.
        start = len(expected) - 1
        coords = list(map(int, lines[start:start + 896]))
        if len(coords) != 896:
            raise RuntimeError(f"{target}: missing geometry records")
        width = coords[5]
        pairs = set()
        for i in range(128):
            group, local, size, sg, lane, w, num = coords[7*i:7*i+7]
            if ((group, local, size, w) != (0, i, 128, width) or width <= 0
                    or not 0 <= lane < width or num != coords[6] or not 0 <= sg < num <= 128):
                raise RuntimeError(f"{target}: invalid geometry at lane {i}: {coords[7*i:7*i+7]}")
            pairs.add((sg, lane))
        if len(pairs) != 128 or len({sg for sg, _ in pairs}) != coords[6]:
            raise RuntimeError(f"{target}: duplicate subgroup/lane coordinates")
        del lines[start:start + 896]
    if proc.returncode or lines != expected:
        raise RuntimeError(f"workgroup {target}: expected {expected}, got {proc}")
    print(f"Kernel workgroup ({target}): passed")


def check_call_specialization(oracle: LeanOracle, bhopc: Path, tmp: Path, backends: List[str]) -> None:
    src = Path(__file__).with_name("fixtures") / "kernel-call.bhop"
    dump = subprocess.run([bhopc, "check", "--dump-kir", src], capture_output=True,
                          text=True, timeout=60, check=True).stdout
    bodies = {int(inst): (name, body) for name, inst, body in
              re.findall(r"^fn (\w+)#(\d+)\([^\n]*\{\n(.*?)^\}", dump, re.M | re.S)}

    def callee(body: str, name: str) -> str:
        match = re.search(r"Call\(fn " + name + r"#(\d+),", body)
        if not match or bodies[int(match[1])][0] != name:
            raise RuntimeError(f"missing resolved call to {name}")
        return bodies[int(match[1])][1]

    main_body, = (body for name, body in bodies.values() if name == "main")
    wrapped = callee(main_body, "wrapped")
    checked = callee(callee(main_body, "forward"), "leaf")
    wrapping = callee(callee(wrapped, "forward"), "leaf")
    closure = re.search(r"FnValue\(fn wrapped#(\d+),", wrapped)
    if ("AddWrap(" not in wrapping or not re.search(r"Add\([^\n]+ checked;", checked)
            or not closure or "AddWrap(" not in bodies[int(closure[1])][1]):
        raise RuntimeError("incorrect specialization of leaf or captured callback")
    callee(wrapped, "apply")

    cases = [(False, 41, 0), (True, 2147483647, 3), (True, -1, -7), (True, 2147483646, 2)]
    expected = [oracle.query(f"(kernel-call {str(mode).lower()} {x} {cap})")
                for mode, x, cap in cases]
    trap = oracle.query("(kernel-call false 2147483647 0)")
    if trap != "integer-overflow":
        raise RuntimeError(f"unexpected checked oracle outcome {trap}")
    for backend in backends:
        exe = tmp / f"call-{backend}"
        subprocess.run([bhopc, "build", f"--backend={backend}", src, "-o", exe], check=True, timeout=60)
        normal = subprocess.run([exe], capture_output=True, text=True, timeout=10)
        overflow = subprocess.run([exe, "overflow"], capture_output=True, text=True, timeout=10)
        if normal.returncode or normal.stdout.splitlines() != expected:
            raise RuntimeError(f"{backend} specialization: expected {expected}, got {normal}")
        if not overflow.returncode or not overflow.stderr.startswith(f"panic[{trap}]:"):
            raise RuntimeError(f"{backend} checked specialization: {overflow}")
    print(f"Kernel call specialization ({'/'.join(backends)}): resolved KIR, values and trap passed")


def main() -> int:
    repo_root = Path(__file__).resolve().parents[2]
    ap = argparse.ArgumentParser(description="Differential oracle: Lean KernelTile & KernelUniform vs bhopc")
    ap.add_argument("--oracle", type=Path, default=repo_root / "formal/lean/.lake/build/bin/bhop_oracle")
    ap.add_argument("--bhopc", type=Path, default=repo_root / "bootstrap/build/bhopc")
    ap.add_argument("--only", choices=("all", "tile", "uniform", "calls", "workgroup"), default="all")
    ap.add_argument("--backends", choices=("both", "c", "native", "metal", "ptx"), default="both")
    ap.add_argument("--tile-fuzz", type=int, default=100)
    ap.add_argument("--uniform-fuzz", type=int, default=100)
    ap.add_argument("--seed", type=int, default=20261204)
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    if not args.oracle.exists():
        print(f"error: oracle binary not found at {args.oracle} (run `make lean`)", file=sys.stderr)
        return 2
    if not args.bhopc.exists():
        print(f"error: bhopc binary not found at {args.bhopc} (run `make compiler`)", file=sys.stderr)
        return 2

    rng = random.Random(args.seed)
    oracle = LeanOracle(args.oracle)
    failures = 0

    try:
        with tempfile.TemporaryDirectory(prefix="bhop-kernel-diff-") as td:
            tmpdir = Path(td)

            if args.only in ("all", "workgroup"):
                for target in (["c", "native"] if args.backends == "both" else [args.backends]):
                    check_workgroup(oracle, args.bhopc, tmpdir, target)

            if args.only in ("all", "calls"):
                cpu_targets = [args.backends] if args.backends in ("c", "native") else ["c", "native"]
                check_call_specialization(oracle, args.bhopc, tmpdir, cpu_targets)

            # ---- Part A: Tile Transfer Bounds ----
            if args.only in ("all", "tile"):
                backends = ["c", "native"] if args.backends == "both" else [args.backends]
                harnesses = {b: build_tile_harness(args.bhopc, tmpdir, b) for b in backends}
                tile_cases = targeted_tile_cases() + random_tile_cases(rng, args.tile_fuzz)
                tile_ok = 0
                tile_trap = 0
                tile_fail = 0
                for c in tile_cases:
                    lean_v = oracle.query(c.sexpr())
                    if lean_v not in ("OK", "TRAP"):
                        print(f"[TILE FAIL] {c.name}: unexpected Lean oracle response {lean_v!r} for {c.sexpr()}")
                        tile_fail += 1
                        continue
                    if lean_v == "OK":
                        tile_ok += 1
                    else:
                        tile_trap += 1
                    mismatch = False
                    for b in backends:
                        got_v, detail = run_tile_harness(harnesses[b], c, b)
                        if got_v != lean_v:
                            tag = "SOUNDNESS_BUG" if (lean_v == "TRAP" and got_v == "OK") else "MISMATCH"
                            print(
                                f"[TILE {tag}] {c.name} ({b}): lean={lean_v} got={got_v} "
                                f"sexpr={c.sexpr()} detail={detail}"
                            )
                            mismatch = True
                    if mismatch:
                        tile_fail += 1
                    elif args.verbose:
                        print(f"[TILE PASS] {c.name}: {lean_v}")
                print(
                    f"KernelTile differential ({'/'.join(backends)}): "
                    f"{len(tile_cases)} cases ({tile_ok} OK, {tile_trap} TRAP), {tile_fail} failures"
                )
                failures += tile_fail

            # ---- Part B: Kernel Uniformity ----
            if args.only in ("all", "uniform"):
                uniform_cases = targeted_uniform_cases() + random_uniform_cases(rng, args.uniform_fuzz)
                uni_ok = 0
                uni_rej = 0
                uni_fail = 0
                for c in uniform_cases:
                    lean_v = oracle.query(c.sexpr())
                    if lean_v not in ("OK", "REJECT"):
                        print(f"[UNIFORM FAIL] {c.name}: unexpected Lean oracle response {lean_v!r} for {c.sexpr()}")
                        uni_fail += 1
                        continue
                    if lean_v == "OK":
                        uni_ok += 1
                    else:
                        uni_rej += 1
                    got_v, slugs = check_uniform_bhopc(args.bhopc, tmpdir, c)
                    if got_v != lean_v:
                        tag = "CHECKER_DISAGREEMENT"
                        print(
                            f"[UNIFORM {tag}] {c.name}: lean={lean_v} bhopc={got_v} slugs={slugs}\n"
                            f"  sexpr: {c.sexpr()}\n"
                            f"  kee:\n{c.bhop()}"
                        )
                        uni_fail += 1
                    elif args.verbose:
                        print(f"[UNIFORM PASS] {c.name}: {lean_v}")
                print(
                    f"KernelUniform differential: "
                    f"{len(uniform_cases)} cases ({uni_ok} OK, {uni_rej} REJECT), {uni_fail} failures"
                )
                failures += uni_fail
    finally:
        oracle.close()

    return 0 if failures == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
