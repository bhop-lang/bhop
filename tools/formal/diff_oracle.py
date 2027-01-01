#!/usr/bin/env python3
"""Differential oracle driver: Lean-proved Core-O / Core-T executable vs bhopc.

Runs the exact Lean-proved checkers and evaluators compiled into
`formal/lean/.lake/build/bin/bhop_oracle` side-by-side against `bhopc check`
and (for accepted Core-O programs) `bhopc build --sanitize` + execution.

The opt-in `--suite projected` checks paired proposal fixtures, not the
normative `all` suites. Lean supplies the model verdict and scalar values;
the source-to-model pairing is hand-written, not a verified translation.
"""

from __future__ import annotations

import argparse
import json
import os
import random
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import List, Optional, Tuple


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
# Core-O AST + S-expr serializer + BunnyHopper (.bhop) printer
# ---------------------------------------------------------------------------

@dataclass(frozen=True)
class OTy:
    kind: str  # "int" | "bool" | "box" | "opt" | "ref"
    inner: Optional["OTy"] = None
    is_mut: bool = False

    def sexpr(self) -> str:
        if self.kind in ("int", "bool"):
            return self.kind
        if self.kind in ("box", "opt"):
            assert self.inner is not None
            return f"({self.kind} {self.inner.sexpr()})"
        if self.kind == "ref":
            assert self.inner is not None
            m = "true" if self.is_mut else "false"
            return f"(ref {m} {self.inner.sexpr()})"
        raise ValueError(self.kind)

    def bhop(self) -> str:
        if self.kind == "int":
            return "i64"
        if self.kind == "bool":
            return "bool"
        if self.kind == "box":
            assert self.inner is not None
            return f"Box[{self.inner.bhop()}]"
        if self.kind == "opt":
            assert self.inner is not None
            if self.inner.kind == "int":
                return "OptInt"
            if self.inner.kind == "bool":
                return "OptBool"
            if self.inner.kind == "ref":
                return f"?{self.inner.bhop()}"
            return f"OptCell[{self.inner.bhop()}]"
        if self.kind == "ref":
            assert self.inner is not None
            return f"&mut {self.inner.bhop()}" if self.is_mut else f"&{self.inner.bhop()}"
        raise ValueError(self.kind)

    def is_plain(self) -> bool:
        if self.kind in ("int", "bool"):
            return True
        if self.kind == "opt":
            assert self.inner is not None
            return self.inner.is_plain()
        return False

    def is_scoped(self) -> bool:
        if self.kind == "ref":
            return True
        if self.kind == "opt":
            assert self.inner is not None
            return self.inner.is_scoped()
        return False


T_INT = OTy("int")
T_BOOL = OTy("bool")
T_BOX_INT = OTy("box", T_INT)
T_OPT_INT = OTy("opt", T_INT)
T_OPT_BOOL = OTy("opt", T_BOOL)


def t_ref(is_mut: bool, inner: OTy) -> OTy:
    return OTy("ref", inner, is_mut)


@dataclass
class RVal:
    op: str
    args: tuple

    def sexpr(self) -> str:
        if self.op == "int":
            return f"(int {self.args[0]})"
        if self.op == "bool":
            return f"(bool {'true' if self.args[0] else 'false'})"
        if self.op in ("copy", "move", "box-new", "read-deref", "some"):
            return f"({self.op} {self.args[0]})"
        if self.op in ("borrow", "reborrow", "call-scoped"):
            m = "true" if self.args[0] else "false"
            return f"({self.op} {m} {self.args[1]})"
        if self.op == "none":
            return f"(none {self.args[0].sexpr()})"
        raise ValueError(self.op)


@dataclass
class Stmt:
    op: str
    args: tuple

    def sexpr(self) -> str:
        if self.op == "let":
            x, is_mut, ty, rval = self.args
            m = "true" if is_mut else "false"
            return f"(let {x} {m} {ty.sexpr()} {rval.sexpr()})"
        if self.op == "assign":
            x, rval = self.args
            return f"(assign {x} {rval.sexpr()})"
        if self.op == "write-deref":
            r, n = self.args
            return f"(write-deref {r} {n})"
        if self.op == "call-excl":
            x1, m1, x2, m2 = self.args
            return (
                f"(call-excl {x1} {'true' if m1 else 'false'} "
                f"{x2} {'true' if m2 else 'false'})"
            )
        if self.op == "block":
            inner = " ".join(s.sexpr() for s in self.args[0])
            return f"(block {inner})" if inner else "(block)"
        if self.op == "if-let":
            v, is_mut, recv, body = self.args
            m = "true" if is_mut else "false"
            inner = " ".join(s.sexpr() for s in body)
            return f"(if-let {v} {m} {recv} {inner})" if inner else f"(if-let {v} {m} {recv})"
        raise ValueError(self.op)


COREO_PRELUDE = """\
import "std/io";

struct OptInt { has: bool; val: i64; }
fn OptInt.none() OptInt { return OptInt{ has = false, val = 0 }; }
fn OptInt.some(v: i64) OptInt { return OptInt{ has = true, val = v }; }
fn OptInt.get_ref(self) ?&i64 {
    if (!self.has) { return null; }
    return &self.val;
}
fn OptInt.get_mut(mut self) ?&mut i64 {
    if (!self.has) { return null; }
    return &mut self.val;
}

struct OptBool { has: bool; val: bool; }
fn OptBool.none() OptBool { return OptBool{ has = false, val = false }; }
fn OptBool.some(v: bool) OptBool { return OptBool{ has = true, val = v }; }
fn OptBool.get_ref(self) ?&bool {
    if (!self.has) { return null; }
    return &self.val;
}
fn OptBool.get_mut(mut self) ?&mut bool {
    if (!self.has) { return null; }
    return &mut self.val;
}

fn excl_rr_i64(a: i64, b: i64) { let _ = a; let _ = b; }
fn excl_mr_i64(a: mut i64, b: i64) { let _ = a; let _ = b; }
fn excl_rm_i64(a: i64, b: mut i64) { let _ = a; let _ = b; }
fn excl_mm_i64(a: mut i64, b: mut i64) { let _ = a; let _ = b; }

fn excl_rr_box(a: Box[i64], b: Box[i64]) { let _ = *a; let _ = *b; }
fn excl_mr_box(a: mut Box[i64], b: Box[i64]) { let _ = *a; let _ = *b; }
fn excl_rm_box(a: Box[i64], b: mut Box[i64]) { let _ = *a; let _ = *b; }
fn excl_mm_box(a: mut Box[i64], b: mut Box[i64]) { let _ = *a; let _ = *b; }
"""


def render_coreo_rval(rval: RVal, var_types: dict[int, OTy]) -> str:
    op = rval.op
    if op == "int":
        return str(rval.args[0])
    if op == "bool":
        return "true" if rval.args[0] else "false"
    if op == "copy":
        return f"v{rval.args[0]}"
    if op == "move":
        return f"move v{rval.args[0]}"
    if op == "box-new":
        x = rval.args[0]
        inner_ty = var_types.get(x, T_INT).bhop()
        return f"Box[{inner_ty}].new(v{x})"
    if op == "read-deref":
        return f"*v{rval.args[0]}"
    if op == "borrow":
        is_mut, x = rval.args
        return f"&mut v{x}" if is_mut else f"&v{x}"
    if op == "reborrow":
        is_mut, r = rval.args
        return f"&mut *v{r}" if is_mut else f"&*v{r}"
    if op == "call-scoped":
        is_mut, recv = rval.args
        return f"v{recv}.get_mut()" if is_mut else f"v{recv}.get_ref()"
    if op == "none":
        inner: OTy = rval.args[0]
        if inner.kind == "int":
            return "OptInt.none()"
        if inner.kind == "bool":
            return "OptBool.none()"
        if inner.kind == "ref":
            return "null"
        return f"OptCell[{inner.bhop()}].none()"
    if op == "some":
        x = rval.args[0]
        inner_ty = var_types.get(x, T_INT)
        if inner_ty.kind == "int":
            return f"OptInt.some(v{x})"
        if inner_ty.kind == "bool":
            return f"OptBool.some(v{x})"
        return f"OptCell[{inner_ty.bhop()}].some(v{x})"
    raise ValueError(op)


def render_coreo_kee(stmts: List[Stmt], emit_prints: bool = True) -> str:
    lines: List[str] = [COREO_PRELUDE, "pub fn main() {"]
    var_types: dict[int, OTy] = {}
    top_level_vars: List[Tuple[int, OTy]] = []
    moved_vars: set[int] = set()
    top_mut_borrowed: set[int] = set()

    def emit_stmts(ss: List[Stmt], indent: str, depth: int) -> None:
        for s in ss:
            if s.op == "let":
                x, is_mut, ty, rval = s.args
                var_types[x] = ty
                if depth == 0:
                    top_level_vars.append((x, ty))
                    if rval.op == "borrow" and rval.args[0]:
                        top_mut_borrowed.add(rval.args[1])
                rhs = render_coreo_rval(rval, var_types)
                if rval.op == "move":
                    moved_vars.add(rval.args[0])
                kw = "var" if is_mut else "let"
                # BunnyHopper requires unannotated `let` for explicit borrows/reborrows.
                if rval.op in ("borrow", "reborrow") and not is_mut:
                    lines.append(f"{indent}{kw} v{x} = {rhs};")
                else:
                    lines.append(f"{indent}{kw} v{x}: {ty.bhop()} = {rhs};")
            elif s.op == "assign":
                x, rval = s.args
                rhs = render_coreo_rval(rval, var_types)
                if rval.op == "move":
                    moved_vars.add(rval.args[0])
                moved_vars.discard(x)
                lines.append(f"{indent}v{x} = {rhs};")
            elif s.op == "write-deref":
                r, n = s.args
                lines.append(f"{indent}*v{r} = {n};")
            elif s.op == "call-excl":
                x1, m1, x2, m2 = s.args
                ty1 = var_types.get(x1, T_INT)
                suf = "box" if ty1.kind == "box" else "i64"
                mode_tag = ("m" if m1 else "r") + ("m" if m2 else "r")
                a1 = f"mut v{x1}" if m1 else f"v{x1}"
                a2 = f"mut v{x2}" if m2 else f"v{x2}"
                lines.append(f"{indent}excl_{mode_tag}_{suf}({a1}, {a2});")
            elif s.op == "block":
                lines.append(f"{indent}{{")
                emit_stmts(s.args[0], indent + "    ", depth + 1)
                lines.append(f"{indent}}}")
            elif s.op == "if-let":
                v, is_mut, recv, body = s.args
                recv_ty = var_types.get(recv, T_OPT_INT)
                inner_ty = recv_ty.inner if recv_ty.inner else T_INT
                var_types[v] = t_ref(is_mut, inner_ty)
                meth = "get_mut" if is_mut else "get_ref"
                lines.append(f"{indent}if let (v{v} = v{recv}.{meth}()) {{")
                emit_stmts(body, indent + "    ", depth + 1)
                lines.append(f"{indent}}}")

    emit_stmts(stmts, "    ", 0)

    if emit_prints:
        for x, ty in top_level_vars:
            if x in moved_vars or x in top_mut_borrowed:
                continue
            if ty.kind == "int":
                lines.append(f'    io.print("v{x}={{}}\\n", v{x});')
            elif ty.kind == "bool":
                lines.append(f'    io.print("v{x}={{}}\\n", v{x});')
            elif ty.kind == "opt" and ty.inner and ty.inner.kind in ("int", "bool"):
                lines.append(
                    f'    if (v{x}.has) {{ io.print("v{x}={{}}\\n", v{x}.val); }} '
                    f'else {{ io.print("v{x}=null\\n"); }}'
                )

    lines.append("}")
    return "\n".join(lines) + "\n"


def coreo_sexpr(stmts: List[Stmt]) -> str:
    inner = " ".join(s.sexpr() for s in stmts)
    return f"(core-o {inner})" if inner else "(core-o)"


# ---------------------------------------------------------------------------
# Core-T AST + S-expr serializer + BunnyHopper (.bhop) printer
# ---------------------------------------------------------------------------

@dataclass(frozen=True)
class TTy:
    kind: str  # prim name | "opt" | "pair"
    a: Optional["TTy"] = None
    b: Optional["TTy"] = None

    def sexpr(self) -> str:
        if self.kind == "opt":
            assert self.a is not None
            return f"(opt {self.a.sexpr()})"
        if self.kind == "pair":
            assert self.a is not None and self.b is not None
            return f"(pair {self.a.sexpr()} {self.b.sexpr()})"
        return self.kind

    def bhop(self) -> str:
        if self.kind == "opt":
            assert self.a is not None
            return f"?{self.a.bhop()}"
        if self.kind == "pair":
            assert self.a is not None and self.b is not None
            return f"({self.a.bhop()}, {self.b.bhop()})"
        return self.kind


@dataclass
class TExpr:
    op: str
    args: tuple

    def sexpr(self) -> str:
        if self.op == "null":
            return "null"
        if self.op == "var":
            return f"(var {self.args[0]})"
        if self.op == "int":
            return f"(int {self.args[0]})"
        if self.op == "float":
            return f"(float {self.args[0]})"
        if self.op == "bool":
            return f"(bool {'true' if self.args[0] else 'false'})"
        if self.op == "let":
            x, ann, rhs, body = self.args
            ann_s = ann.sexpr() if ann is not None else "none"
            return f"(let {x} {ann_s} {rhs.sexpr()} {body.sexpr()})"
        if self.op == "if":
            c, t, e = self.args
            return f"(if {c.sexpr()} {t.sexpr()} {e.sexpr()})"
        if self.op == "coalesce":
            l, r = self.args
            return f"(coalesce {l.sexpr()} {r.sexpr()})"
        if self.op == "unwrap-opt":
            return f"(unwrap-opt {self.args[0].sexpr()})"
        if self.op == "pair":
            a, b = self.args
            return f"(pair {a.sexpr()} {b.sexpr()})"
        raise ValueError(self.op)


def render_coret_kee(exp_ty: Optional[TTy], expr: TExpr) -> str:
    """Render a Core-T expression as a valid BunnyHopper function body."""
    stmts: List[str] = []

    def lower(e: TExpr) -> str:
        if e.op == "null":
            return "null"
        if e.op == "var":
            return f"t{e.args[0]}"
        if e.op == "int":
            return str(e.args[0])
        if e.op == "float":
            return f"{e.args[0]}.0"
        if e.op == "bool":
            return "true" if e.args[0] else "false"
        if e.op == "let":
            x, ann, rhs, body = e.args
            rhs_s = lower(rhs)
            if ann is not None:
                stmts.append(f"    let t{x}: {ann.bhop()} = {rhs_s};")
            else:
                stmts.append(f"    let t{x} = {rhs_s};")
            return lower(body)
        if e.op == "if":
            c, t, el = e.args
            return f"(if ({lower(c)}) {lower(t)} else {lower(el)})"
        if e.op == "coalesce":
            l, r = e.args
            return f"({lower(l)} ?? {lower(r)})"
        if e.op == "unwrap-opt":
            return f"({lower(e.args[0])}!)"
        if e.op == "pair":
            a, b = e.args
            return f"({lower(a)}, {lower(b)})"
        raise ValueError(e.op)

    final_expr = lower(expr)
    if exp_ty is not None:
        stmts.append(f"    let _res: {exp_ty.bhop()} = {final_expr};")
    else:
        stmts.append(f"    let _res = {final_expr};")
    body = "\n".join(stmts)
    return f"pub fn main() {{\n{body}\n}}\n"


def coret_sexpr(exp_ty: Optional[TTy], expr: TExpr) -> str:
    exp_s = exp_ty.sexpr() if exp_ty is not None else "none"
    return f"(core-t {exp_s} {expr.sexpr()})"


# ---------------------------------------------------------------------------
# Targeted adversarial suites
# ---------------------------------------------------------------------------

def targeted_coreo_cases() -> List[Tuple[str, List[Stmt]]]:
    return [
        ("co_mut_borrow_write_block", [
            Stmt("let", (0, True, T_INT, RVal("int", (42,)))),
            Stmt("block", ([
                Stmt("let", (1, False, t_ref(True, T_INT), RVal("borrow", (True, 0)))),
                Stmt("write-deref", (1, 99)),
            ],)),
        ]),
        ("co_assign_while_shared_borrowed", [
            Stmt("let", (0, True, T_INT, RVal("int", (42,)))),
            Stmt("let", (1, False, t_ref(False, T_INT), RVal("borrow", (False, 0)))),
            Stmt("assign", (0, RVal("int", (7,)))),
            Stmt("let", (2, False, T_INT, RVal("read-deref", (1,)))),
        ]),
        ("co_assign_while_mut_borrowed", [
            Stmt("let", (0, True, T_INT, RVal("int", (42,)))),
            Stmt("let", (1, False, t_ref(True, T_INT), RVal("borrow", (True, 0)))),
            Stmt("assign", (0, RVal("int", (7,)))),
            Stmt("let", (2, False, T_INT, RVal("read-deref", (1,)))),
        ]),
        ("co_move_box_while_borrowed", [
            Stmt("let", (0, False, T_INT, RVal("int", (5,)))),
            Stmt("let", (1, True, T_BOX_INT, RVal("box-new", (0,)))),
            Stmt("let", (2, False, t_ref(False, T_BOX_INT), RVal("borrow", (False, 1)))),
            Stmt("let", (3, False, T_BOX_INT, RVal("move", (1,)))),
        ]),
        ("co_double_mut_borrow", [
            Stmt("let", (0, True, T_INT, RVal("int", (10,)))),
            Stmt("let", (1, False, t_ref(True, T_INT), RVal("borrow", (True, 0)))),
            Stmt("let", (2, False, t_ref(True, T_INT), RVal("borrow", (True, 0)))),
            Stmt("write-deref", (1, 1)),
            Stmt("write-deref", (2, 2)),
        ]),
        ("co_shared_then_mut_borrow", [
            Stmt("let", (0, True, T_INT, RVal("int", (10,)))),
            Stmt("let", (1, False, t_ref(False, T_INT), RVal("borrow", (False, 0)))),
            Stmt("let", (2, False, t_ref(True, T_INT), RVal("borrow", (True, 0)))),
            Stmt("let", (3, False, T_INT, RVal("read-deref", (1,)))),
            Stmt("write-deref", (2, 2)),
        ]),
        ("co_mut_then_shared_borrow", [
            Stmt("let", (0, True, T_INT, RVal("int", (10,)))),
            Stmt("let", (1, False, t_ref(True, T_INT), RVal("borrow", (True, 0)))),
            Stmt("let", (2, False, t_ref(False, T_INT), RVal("borrow", (False, 0)))),
            Stmt("write-deref", (1, 1)),
            Stmt("let", (3, False, T_INT, RVal("read-deref", (2,)))),
        ]),
        ("co_two_shared_borrows_ok", [
            Stmt("let", (0, False, T_INT, RVal("int", (10,)))),
            Stmt("let", (1, False, t_ref(False, T_INT), RVal("borrow", (False, 0)))),
            Stmt("let", (2, False, t_ref(False, T_INT), RVal("borrow", (False, 0)))),
            Stmt("let", (3, False, T_INT, RVal("read-deref", (1,)))),
            Stmt("let", (4, False, T_INT, RVal("read-deref", (2,)))),
        ]),
        ("co_reborrow_mut_scoped_ok", [
            Stmt("let", (0, True, T_INT, RVal("int", (10,)))),
            Stmt("block", ([
                Stmt("let", (1, False, t_ref(True, T_INT), RVal("borrow", (True, 0)))),
                Stmt("block", ([
                    Stmt("let", (2, False, t_ref(True, T_INT), RVal("reborrow", (True, 1)))),
                    Stmt("write-deref", (2, 55)),
                ],)),
                Stmt("write-deref", (1, 77)),
            ],)),
        ]),
        ("co_reborrow_mut_conflict", [
            Stmt("let", (0, True, T_INT, RVal("int", (10,)))),
            Stmt("let", (1, False, t_ref(True, T_INT), RVal("borrow", (True, 0)))),
            Stmt("let", (2, False, t_ref(True, T_INT), RVal("reborrow", (True, 1)))),
            Stmt("write-deref", (1, 77)),
            Stmt("write-deref", (2, 55)),
        ]),
        ("co_use_after_move_box", [
            Stmt("let", (0, False, T_INT, RVal("int", (1,)))),
            Stmt("let", (1, False, T_BOX_INT, RVal("box-new", (0,)))),
            Stmt("let", (2, False, T_BOX_INT, RVal("move", (1,)))),
            Stmt("let", (3, False, T_BOX_INT, RVal("move", (1,)))),
        ]),
        ("co_box_write_and_read", [
            Stmt("let", (0, False, T_INT, RVal("int", (10,)))),
            Stmt("let", (1, True, T_BOX_INT, RVal("box-new", (0,)))),
            Stmt("write-deref", (1, 20)),
            Stmt("let", (2, False, T_INT, RVal("read-deref", (1,)))),
        ]),
        ("co_box_block_drop", [
            Stmt("let", (0, False, T_INT, RVal("int", (10,)))),
            Stmt("block", ([
                Stmt("let", (1, False, T_BOX_INT, RVal("box-new", (0,)))),
                Stmt("let", (2, False, T_INT, RVal("read-deref", (1,)))),
            ],)),
        ]),
        ("co_box_reassign_drops_old", [
            Stmt("let", (0, False, T_INT, RVal("int", (1,)))),
            Stmt("let", (1, False, T_INT, RVal("int", (2,)))),
            Stmt("let", (2, True, T_BOX_INT, RVal("box-new", (0,)))),
            Stmt("assign", (2, RVal("box-new", (1,)))),
            Stmt("let", (3, False, T_INT, RVal("read-deref", (2,)))),
        ]),
        ("co_if_let_mut_some_ok", [
            Stmt("let", (0, False, T_INT, RVal("int", (10,)))),
            Stmt("let", (1, True, T_OPT_INT, RVal("some", (0,)))),
            Stmt("if-let", (2, True, 1, [
                Stmt("write-deref", (2, 55)),
            ])),
        ]),
        ("co_if_let_mut_none_ok", [
            Stmt("let", (0, True, T_OPT_INT, RVal("none", (T_INT,)))),
            Stmt("if-let", (1, True, 0, [
                Stmt("write-deref", (1, 55)),
            ])),
        ]),
        ("co_if_let_mut_conflict_outer", [
            Stmt("let", (0, False, T_INT, RVal("int", (10,)))),
            Stmt("let", (1, True, T_OPT_INT, RVal("some", (0,)))),
            Stmt("if-let", (2, True, 1, [
                Stmt("assign", (1, RVal("none", (T_INT,)))),
                Stmt("write-deref", (2, 55)),
            ])),
        ]),
        ("co_if_let_shared_conflict_outer", [
            Stmt("let", (0, False, T_INT, RVal("int", (10,)))),
            Stmt("let", (1, True, T_OPT_INT, RVal("some", (0,)))),
            Stmt("if-let", (2, False, 1, [
                Stmt("assign", (1, RVal("none", (T_INT,)))),
                Stmt("let", (3, False, T_INT, RVal("read-deref", (2,)))),
            ])),
        ]),
        ("co_call_excl_mut_mut_same", [
            Stmt("let", (0, False, T_INT, RVal("int", (1,)))),
            Stmt("let", (1, True, T_BOX_INT, RVal("box-new", (0,)))),
            Stmt("call-excl", (1, True, 1, True)),
        ]),
        ("co_call_excl_mut_read_same_box", [
            Stmt("let", (0, False, T_INT, RVal("int", (1,)))),
            Stmt("let", (1, True, T_BOX_INT, RVal("box-new", (0,)))),
            Stmt("call-excl", (1, True, 1, False)),
        ]),
        ("co_call_excl_read_read_same_box", [
            Stmt("let", (0, False, T_INT, RVal("int", (1,)))),
            Stmt("let", (1, False, T_BOX_INT, RVal("box-new", (0,)))),
            Stmt("call-excl", (1, False, 1, False)),
        ]),
        ("co_scoped_no_reassign", [
            Stmt("let", (0, False, T_INT, RVal("int", (1,)))),
            Stmt("let", (1, False, T_INT, RVal("int", (2,)))),
            Stmt("let", (2, True, t_ref(False, T_INT), RVal("borrow", (False, 0)))),
            Stmt("assign", (2, RVal("borrow", (False, 1)))),
            Stmt("let", (3, False, T_INT, RVal("read-deref", (2,)))),
        ]),
    ]


def targeted_coret_cases() -> List[Tuple[str, Optional[TTy], TExpr]]:
    i64 = TTy("i64")
    i32 = TTy("i32")
    u8 = TTy("u8")
    f64 = TTy("f64")
    bty = TTy("bool")
    opt_i64 = TTy("opt", i64)
    opt_i32 = TTy("opt", i32)
    return [
        ("ct_lit_default_int", None, TExpr("int", (42,))),
        ("ct_lit_default_float", None, TExpr("float", (3,))),
        ("ct_lit_ctx_u8", u8, TExpr("int", (7,))),
        ("ct_lit_ctx_i32", i32, TExpr("int", (7,))),
        ("ct_lit_ctx_f64_from_int", f64, TExpr("int", (7,))),
        ("ct_lit_ctx_i64_from_float_reject", i64, TExpr("float", (7,))),
        ("ct_lit_ctx_bool_reject", bty, TExpr("int", (7,))),
        ("ct_null_no_ctx_reject", None, TExpr("null", ())),
        ("ct_null_opt_ok", opt_i64, TExpr("null", ())),
        ("ct_opt_wrap_lit", opt_i64, TExpr("int", (5,))),
        ("ct_opt_wrap_var", opt_i64, TExpr("let", (0, i64, TExpr("int", (5,)), TExpr("var", (0,))))),
        ("ct_coalesce_val", i64, TExpr("let", (0, opt_i64, TExpr("null", ()), TExpr("coalesce", (TExpr("var", (0,)), TExpr("int", (9,))))))),
        ("ct_coalesce_opt", opt_i64, TExpr("let", (0, opt_i64, TExpr("null", ()), TExpr("coalesce", (TExpr("var", (0,)), TExpr("null", ())))))),
        ("ct_unwrap_opt", i64, TExpr("let", (0, opt_i64, TExpr("int", (5,)), TExpr("unwrap-opt", (TExpr("var", (0,)),))))),
        ("ct_if_same", i64, TExpr("if", (TExpr("bool", (True,)), TExpr("int", (1,)), TExpr("int", (2,))))),
        ("ct_if_mismatch_reject", None, TExpr("if", (TExpr("bool", (True,)), TExpr("int", (1,)), TExpr("bool", (False,))))),
        ("ct_if_opt_expected", opt_i64, TExpr("if", (TExpr("bool", (True,)), TExpr("int", (1,)), TExpr("null", ())))),
        ("ct_let_ann_mismatch_reject", None, TExpr("let", (0, bty, TExpr("int", (1,)), TExpr("var", (0,))))),
        ("ct_pair_ok", TTy("pair", i64, bty), TExpr("pair", (TExpr("int", (1,)), TExpr("bool", (True,))))),
        ("ct_widen_i32_to_i64", i64, TExpr("let", (0, i32, TExpr("int", (1,)), TExpr("var", (0,))))),
        ("ct_widen_i32_to_opt_i64", opt_i64, TExpr("let", (0, i32, TExpr("int", (1,)), TExpr("var", (0,))))),
        ("ct_no_narrow_i64_to_i32", i32, TExpr("let", (0, i64, TExpr("int", (1,)), TExpr("var", (0,))))),
        ("ct_opt_i32_to_opt_i64_reject", opt_i64, TExpr("let", (0, opt_i32, TExpr("null", ()), TExpr("var", (0,))))),
    ]


# ---------------------------------------------------------------------------
# Seeded random generators
# ---------------------------------------------------------------------------

def gen_random_coreo(rng: random.Random, adversarial: bool) -> List[Stmt]:
    next_id = [0]

    def fresh() -> int:
        v = next_id[0]
        next_id[0] += 1
        return v

    # env: list of (var_id, ty, is_mut, depth)
    def gen_block(env: List[Tuple[int, OTy, bool, int]], depth: int, max_stmts: int) -> List[Stmt]:
        local_env = list(env)
        stmts: List[Stmt] = []
        n = rng.randint(1, max_stmts)
        for _ in range(n):
            choices = ["let_int", "let_bool", "let_opt"]
            ints = [v for v, t, _, _ in local_env if t == T_INT]
            mut_ints = [v for v, t, m, _ in local_env if t == T_INT and m]
            boxes = [v for v, t, _, _ in local_env if t == T_BOX_INT]
            mut_boxes = [v for v, t, m, _ in local_env if t == T_BOX_INT and m]
            opts = [v for v, t, _, _ in local_env if t == T_OPT_INT]
            mut_opts = [v for v, t, m, _ in local_env if t == T_OPT_INT and m]
            mut_refs = [v for v, t, _, _ in local_env if t == t_ref(True, T_INT)]
            any_refs = [v for v, t, _, _ in local_env if t.kind == "ref" and t.inner == T_INT]

            if ints:
                choices += ["let_box", "borrow_shared", "let_opt_some"]
            if mut_ints:
                choices += ["assign_int", "borrow_mut"]
            if boxes:
                choices += ["move_box", "read_box", "call_excl_box"]
            if mut_boxes:
                choices += ["write_box"]
            if mut_refs:
                choices += ["write_ref", "reborrow_mut"]
            if any_refs:
                choices += ["read_ref", "reborrow_shared"]
            if opts and depth < 2:
                choices += ["if_let_shared"]
            if mut_opts and depth < 2:
                choices += ["if_let_mut", "assign_opt"]
            if depth < 2:
                choices += ["block"]

            op = rng.choice(choices)
            if op == "let_int":
                x = fresh()
                m = rng.choice([True, False])
                stmts.append(Stmt("let", (x, m, T_INT, RVal("int", (rng.randint(-20, 50),)))))
                local_env.append((x, T_INT, m, depth))
            elif op == "let_bool":
                x = fresh()
                stmts.append(Stmt("let", (x, False, T_BOOL, RVal("bool", (rng.choice([True, False]),)))))
                local_env.append((x, T_BOOL, False, depth))
            elif op == "let_opt":
                x = fresh()
                m = rng.choice([True, False])
                stmts.append(Stmt("let", (x, m, T_OPT_INT, RVal("none", (T_INT,)))))
                local_env.append((x, T_OPT_INT, m, depth))
            elif op == "let_opt_some":
                src = rng.choice(ints)
                x = fresh()
                m = rng.choice([True, False])
                stmts.append(Stmt("let", (x, m, T_OPT_INT, RVal("some", (src,)))))
                local_env.append((x, T_OPT_INT, m, depth))
            elif op == "let_box":
                src = rng.choice(ints)
                x = fresh()
                m = rng.choice([True, False])
                stmts.append(Stmt("let", (x, m, T_BOX_INT, RVal("box-new", (src,)))))
                local_env.append((x, T_BOX_INT, m, depth))
            elif op == "assign_int":
                dst = rng.choice(mut_ints)
                stmts.append(Stmt("assign", (dst, RVal("int", (rng.randint(0, 99),)))))
            elif op == "assign_opt":
                dst = rng.choice(mut_opts)
                stmts.append(Stmt("assign", (dst, RVal("none", (T_INT,)))))
            elif op == "borrow_shared":
                src = rng.choice(ints)
                x = fresh()
                stmts.append(Stmt("let", (x, False, t_ref(False, T_INT), RVal("borrow", (False, src)))))
                local_env.append((x, t_ref(False, T_INT), False, depth))
            elif op == "borrow_mut":
                src = rng.choice(mut_ints)
                x = fresh()
                stmts.append(Stmt("let", (x, False, t_ref(True, T_INT), RVal("borrow", (True, src)))))
                local_env.append((x, t_ref(True, T_INT), False, depth))
            elif op == "reborrow_mut":
                src = rng.choice(mut_refs)
                x = fresh()
                stmts.append(Stmt("let", (x, False, t_ref(True, T_INT), RVal("reborrow", (True, src)))))
                local_env.append((x, t_ref(True, T_INT), False, depth))
            elif op == "reborrow_shared":
                src = rng.choice(any_refs)
                x = fresh()
                stmts.append(Stmt("let", (x, False, t_ref(False, T_INT), RVal("reborrow", (False, src)))))
                local_env.append((x, t_ref(False, T_INT), False, depth))
            elif op == "read_ref":
                src = rng.choice(any_refs)
                x = fresh()
                stmts.append(Stmt("let", (x, False, T_INT, RVal("read-deref", (src,)))))
                local_env.append((x, T_INT, False, depth))
            elif op == "write_ref":
                src = rng.choice(mut_refs)
                stmts.append(Stmt("write-deref", (src, rng.randint(1, 99))))
            elif op == "read_box":
                src = rng.choice(boxes)
                x = fresh()
                stmts.append(Stmt("let", (x, False, T_INT, RVal("read-deref", (src,)))))
                local_env.append((x, T_INT, False, depth))
            elif op == "write_box":
                src = rng.choice(mut_boxes)
                stmts.append(Stmt("write-deref", (src, rng.randint(1, 99))))
            elif op == "move_box":
                src = rng.choice(boxes)
                x = fresh()
                m = rng.choice([True, False])
                stmts.append(Stmt("let", (x, m, T_BOX_INT, RVal("move", (src,)))))
                local_env.append((x, T_BOX_INT, m, depth))
                if not adversarial:
                    local_env = [e for e in local_env if e[0] != src]
            elif op == "call_excl_box":
                b1 = rng.choice(boxes)
                b2 = b1 if adversarial and rng.random() < 0.6 else rng.choice(boxes)
                m1 = (b1 in mut_boxes) and rng.choice([True, False])
                m2 = (b2 in mut_boxes) and rng.choice([True, False])
                stmts.append(Stmt("call-excl", (b1, m1, b2, m2)))
            elif op == "block":
                stmts.append(Stmt("block", (gen_block(local_env, depth + 1, 3),)))
            elif op == "if_let_shared":
                recv = rng.choice(opts)
                v = fresh()
                body_env = local_env + [(v, t_ref(False, T_INT), False, depth + 1)]
                stmts.append(Stmt("if-let", (v, False, recv, gen_block(body_env, depth + 1, 2))))
            elif op == "if_let_mut":
                recv = rng.choice(mut_opts)
                v = fresh()
                body_env = local_env + [(v, t_ref(True, T_INT), False, depth + 1)]
                stmts.append(Stmt("if-let", (v, True, recv, gen_block(body_env, depth + 1, 2))))
        return stmts

    return gen_block([], 0, 5)


def gen_random_coret(rng: random.Random) -> Tuple[Optional[TTy], TExpr]:
    prims = [TTy("i8"), TTy("i32"), TTy("i64"), TTy("u8"), TTy("u32"), TTy("f64"), TTy("bool")]
    tys = prims + [TTy("opt", TTy("i64")), TTy("opt", TTy("i32")), TTy("opt", TTy("bool"))]
    next_id = [0]

    def fresh() -> int:
        v = next_id[0]
        next_id[0] += 1
        return v

    def gen_expr(vars_in_scope: List[int], depth: int) -> TExpr:
        if depth <= 0:
            opts = ["int", "float", "bool", "null"]
            if vars_in_scope:
                opts += ["var", "var"]
            op = rng.choice(opts)
            if op == "int":
                return TExpr("int", (rng.randint(0, 50),))
            if op == "float":
                return TExpr("float", (rng.randint(0, 20),))
            if op == "bool":
                return TExpr("bool", (rng.choice([True, False]),))
            if op == "null":
                return TExpr("null", ())
            return TExpr("var", (rng.choice(vars_in_scope),))
        op = rng.choice(["let", "if", "coalesce", "unwrap-opt", "pair", "leaf"])
        if op == "leaf":
            return gen_expr(vars_in_scope, 0)
        if op == "let":
            x = fresh()
            ann = rng.choice([None, rng.choice(tys)])
            rhs = gen_expr(vars_in_scope, depth - 1)
            body = gen_expr(vars_in_scope + [x], depth - 1)
            return TExpr("let", (x, ann, rhs, body))
        if op == "if":
            c = TExpr("bool", (rng.choice([True, False]),))
            thn = gen_expr(vars_in_scope, depth - 1)
            els = gen_expr(vars_in_scope, depth - 1)
            # Avoid the 2-branch mixed untyped-int / untyped-float `if` without
            # expected type, where spec §5.12 defaults both constants together to f64
            # while Core-T's one-pass `if` checks `thn` before `els`.
            if (thn.op == "int" and els.op == "float") or (thn.op == "float" and els.op == "int"):
                els = TExpr("int", (rng.randint(0, 50),))
            return TExpr("if", (c, thn, els))
        if op == "coalesce":
            return TExpr("coalesce", (gen_expr(vars_in_scope, depth - 1), gen_expr(vars_in_scope, depth - 1)))
        if op == "unwrap-opt":
            return TExpr("unwrap-opt", (gen_expr(vars_in_scope, depth - 1),))
        return TExpr("pair", (gen_expr(vars_in_scope, depth - 1), gen_expr(vars_in_scope, depth - 1)))

    exp_ty = rng.choice([None, rng.choice(tys)])
    return exp_ty, gen_expr([], 2)


# ---------------------------------------------------------------------------
# bhopc runner (check + optional build --sanitize)
# ---------------------------------------------------------------------------

IGNORED_HYGIENE_SLUGS = {"unused-binding", "unused-mut"}


def run_bhopc_check(bhopc: Path, src: str, tmpdir: Path, name: str) -> Tuple[bool, List[str]]:
    path = tmpdir / f"{name}.bhop"
    path.write_text(src, encoding="utf-8")
    proc = subprocess.run(
        [str(bhopc), "check", str(path), "--diagnostics=json"],
        capture_output=True,
        text=True,
    )
    slugs: List[str] = []
    for line in (proc.stdout + "\n" + proc.stderr).splitlines():
        line = line.strip()
        if not line.startswith("{"):
            continue
        try:
            d = json.loads(line)
            if d.get("severity") == "error":
                slugs.append(d.get("slug", "unknown"))
        except json.JSONDecodeError:
            pass
    real_errors = [s for s in slugs if s not in IGNORED_HYGIENE_SLUGS]
    if proc.returncode == 0:
        return True, []
    # If every single diagnostic was a pure unused-binding / unused-mut hygiene error,
    # the type/ownership checker accepted the program.
    if slugs and not real_errors:
        return True, []
    return False, real_errors or [f"exit-{proc.returncode}"]


def run_bhopc_sanitize(
    bhopc: Path, src: str, tmpdir: Path, name: str, use_sanitize: bool = True
) -> Tuple[bool, str, str]:
    path = tmpdir / f"{name}_run.bhop"
    exe = tmpdir / f"{name}_run"
    path.write_text(src, encoding="utf-8")
    cmd = [str(bhopc), "build", str(path), "-o", str(exe)]
    if use_sanitize:
        cmd.append("--sanitize")
    bproc = subprocess.run(
        cmd,
        capture_output=True,
        text=True,
    )
    if bproc.returncode != 0:
        return False, "", f"build failed: {bproc.stderr.strip() or bproc.stdout.strip()}"
    rproc = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
    if rproc.returncode != 0:
        return False, rproc.stdout, f"runtime exit {rproc.returncode}: {rproc.stderr.strip()}"
    return True, rproc.stdout, ""


def parse_oracle_values(oracle_out: str) -> dict[str, str]:
    vals: dict[str, str] = {}
    for tok in oracle_out.split()[2:]:
        if "=" in tok:
            k, v = tok.split("=", 1)
            vals[k] = v
    return vals


def parse_runtime_values(stdout: str) -> dict[str, str]:
    vals: dict[str, str] = {}
    for line in stdout.splitlines():
        line = line.strip()
        if "=" in line:
            k, v = line.split("=", 1)
            vals[k] = v
    return vals


# ---------------------------------------------------------------------------
# Proposed lexical loans: ordinary conformance files with inline Lean inputs
# ---------------------------------------------------------------------------

def run_projected(oracle: LeanOracle, args: argparse.Namespace) -> int:
    # Use the same directive, diagnostic and runtime contracts as tests/run.py.
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tests"))
    import run as conformance

    compiler = conformance.compiler_command(str(args.bhopc))
    paths = sorted((Path(__file__).parent / "fixtures/projected").glob("*.bhop"))
    if not compiler or not paths:
        raise RuntimeError("projected suite needs an executable compiler and fixtures")
    counts = dict(accept=0, reject=0, ran=0, over_accept=0, over_reject=0,
                  wrong_diagnostic=0, failure=0)
    for path in paths:
        test = conformance.load(str(path))
        if test.error:
            raise ValueError(f"{path}: {test.error}")
        sx = " ".join(line[len("// model: "):] for line in path.read_text(encoding="utf-8").splitlines()
                      if line.startswith("// model: "))
        if not sx.startswith("(projected "):
            raise ValueError(f"{path}: missing projected model")
        out = oracle.query(sx)
        # Never count malformed input, stuck evaluation, or an accidental trap
        # as a negative. Also pin the model independently of either compiler.
        if any(d[0] == "error" for d in test.diags):
            expected = "REJECT"
        elif test.panic:
            expected = "TRAP"
        elif test.stdout:
            expected = "OK " + test.stdout.decode().rstrip("\n")
        else:
            raise ValueError(f"{path}: expected an error, a trap or scalar output")
        if out != expected:
            raise ValueError(f"{path}: Lean returned {out!r}, expected {expected!r}: {sx}")

        detail = ""
        try:
            reported, status = conformance.compile_step(test, compiler, "check", [])
            if expected == "REJECT" and status == 0:
                result = "over_accept"
            elif expected != "REJECT" and status != 0:
                result = "over_reject"
            elif sorted(reported) != sorted(test.diags):
                result = "wrong_diagnostic"
            elif status != 0:
                result = "reject"
            else:
                result = "accept"
                if counts["ran"] < args.sanitize_limit:
                    with conformance.execution_directory() as workdir:
                        conformance.run_test(test, compiler, None if args.no_sanitize else "address", workdir)
                    counts["ran"] += 1
            if result not in ("accept", "reject"):
                detail = f" expected={sorted(test.diags)} got={reported}"
        except (conformance.Failure, OSError) as exc:
            result, detail = "failure", f" {exc}"
        counts[result] += 1
        if args.verbose or detail:
            print(f"[projected] {path.stem}: Lean={out} {result}{detail}")
    print(f"Projected: {len(paths)} cases | " + " ".join(f"{k}={v}" for k, v in counts.items()))
    return int(counts["accept"] + counts["reject"] != len(paths))


# ---------------------------------------------------------------------------
# Main driver
# ---------------------------------------------------------------------------

def main() -> int:
    repo_root = Path(__file__).resolve().parents[2]
    ap = argparse.ArgumentParser(description="Differential oracle: Lean Core-O/Core-T vs bhopc")
    ap.add_argument(
        "--oracle",
        type=Path,
        default=repo_root / "formal/lean/.lake/build/bin/bhop_oracle",
    )
    ap.add_argument(
        "--bhopc",
        type=Path,
        default=repo_root / "bootstrap/build/bhopc",
    )
    ap.add_argument("--suite", choices=["all", "core-o", "core-t", "projected"], default="all",
                    help="all = Core-O and Core-T; projected is a separate fixed proposal corpus")
    ap.add_argument("--fuzz", type=int, default=100, help="Random cases per calculus")
    ap.add_argument("--seed", type=int, default=42)
    ap.add_argument("--sanitize-limit", type=int, default=15, help="Max accepted Core-O cases to run under ASan/UBSan")
    ap.add_argument("--no-sanitize", action="store_true", help="Build without --sanitize (for native compilers without ASan/UBSan)")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    if not args.oracle.exists():
        print(f"error: bhop_oracle not found at {args.oracle} (run `lake build bhop_oracle` in formal/lean)", file=sys.stderr)
        return 2
    if not args.bhopc.exists():
        print(f"error: bhopc not found at {args.bhopc} (run `make -C bootstrap`)", file=sys.stderr)
        return 2

    rng = random.Random(args.seed)
    oracle = LeanOracle(args.oracle)

    stats = {
        "core_o_total": 0,
        "core_o_agree_accept": 0,
        "core_o_agree_reject": 0,
        "core_o_soundness_bugs": [],
        "core_o_completeness_gaps": [],
        "core_o_stuck": [],
        "core_o_sanitize_ok": 0,
        "core_o_sanitize_fail": [],
        "core_o_value_mismatch": [],
        "core_t_total": 0,
        "core_t_agree_accept": 0,
        "core_t_agree_reject": 0,
        "core_t_soundness_bugs": [],
        "core_t_completeness_gaps": [],
    }

    try:
        if args.suite == "projected":
            return run_projected(oracle, args)
        with tempfile.TemporaryDirectory(prefix="bhop_diff_oracle_") as td:
            tmpdir = Path(td)

            # ---- Core-O ----
            if args.suite in ("all", "core-o"):
                cases: List[Tuple[str, List[Stmt]]] = targeted_coreo_cases()
                for i in range(args.fuzz):
                    cases.append((f"co_fuzz_{i}", gen_random_coreo(rng, adversarial=(i % 2 == 1))))

                sanitized_run = 0
                for name, stmts in cases:
                    stats["core_o_total"] += 1
                    sx = coreo_sexpr(stmts)
                    out = oracle.query(sx)
                    if out == "PARSE_ERROR":
                        raise RuntimeError(f"Oracle PARSE_ERROR on {name}: {sx}")
                    if out == "STUCK":
                        stats["core_o_stuck"].append((name, sx))
                        continue
                    oracle_accept = out.startswith("OK")
                    check_src = render_coreo_kee(stmts, emit_prints=False)
                    bhopc_accept, slugs = run_bhopc_check(args.bhopc, check_src, tmpdir, name)

                    if oracle_accept and bhopc_accept:
                        stats["core_o_agree_accept"] += 1
                        if sanitized_run < args.sanitize_limit:
                            run_src = render_coreo_kee(stmts, emit_prints=True)
                            ok_build, stdout, err = run_bhopc_sanitize(args.bhopc, run_src, tmpdir, name, use_sanitize=not args.no_sanitize)
                            if not ok_build and "unused-binding" in err:
                                pass
                            elif not ok_build:
                                stats["core_o_sanitize_fail"].append((name, err, run_src))
                            else:
                                sanitized_run += 1
                                expected_vals = parse_oracle_values(out)
                                actual_vals = parse_runtime_values(stdout)
                                mismatches = {
                                    k: (expected_vals.get(k), v)
                                    for k, v in actual_vals.items()
                                    if expected_vals.get(k) != v
                                }
                                if mismatches:
                                    stats["core_o_value_mismatch"].append(
                                        (name, expected_vals, actual_vals, run_src)
                                    )
                                else:
                                    stats["core_o_sanitize_ok"] += 1
                    elif (not oracle_accept) and (not bhopc_accept):
                        stats["core_o_agree_reject"] += 1
                    elif (not oracle_accept) and bhopc_accept:
                        stats["core_o_soundness_bugs"].append((name, sx, check_src))
                    else:
                        stats["core_o_completeness_gaps"].append((name, slugs, sx, check_src))

                    if args.verbose:
                        print(f"[core-o] {name}: oracle={'ACCEPT' if oracle_accept else 'REJECT'} bhopc={'ACCEPT' if bhopc_accept else 'REJECT'} {slugs}")

            # ---- Core-T ----
            if args.suite in ("all", "core-t"):
                tcases: List[Tuple[str, Optional[TTy], TExpr]] = targeted_coret_cases()
                for i in range(args.fuzz):
                    exp_ty, expr = gen_random_coret(rng)
                    tcases.append((f"ct_fuzz_{i}", exp_ty, expr))

                for name, exp_ty, expr in tcases:
                    stats["core_t_total"] += 1
                    sx = coret_sexpr(exp_ty, expr)
                    out = oracle.query(sx)
                    if out == "PARSE_ERROR":
                        raise RuntimeError(f"Oracle PARSE_ERROR on {name}: {sx}")
                    oracle_accept = out.startswith("ACCEPT")
                    src = render_coret_kee(exp_ty, expr)
                    bhopc_accept, slugs = run_bhopc_check(args.bhopc, src, tmpdir, name)

                    if oracle_accept and bhopc_accept:
                        stats["core_t_agree_accept"] += 1
                    elif (not oracle_accept) and (not bhopc_accept):
                        stats["core_t_agree_reject"] += 1
                    elif (not oracle_accept) and bhopc_accept:
                        stats["core_t_soundness_bugs"].append((name, sx, src))
                    else:
                        stats["core_t_completeness_gaps"].append((name, slugs, sx, src))

                    if args.verbose:
                        print(f"[core-t] {name}: oracle={out} bhopc={'ACCEPT' if bhopc_accept else 'REJECT'} {slugs}")
    finally:
        oracle.close()

    # ---- Summary report ----
    print("=== Differential Oracle Summary ===")
    if args.suite in ("all", "core-o"):
        print(
            f"Core-O: {stats['core_o_total']} cases | "
            f"agree_accept={stats['core_o_agree_accept']} "
            f"agree_reject={stats['core_o_agree_reject']} | "
            f"soundness_bugs={len(stats['core_o_soundness_bugs'])} "
            f"completeness_gaps={len(stats['core_o_completeness_gaps'])} | "
            f"sanitize_ok={stats['core_o_sanitize_ok']} "
            f"sanitize_fail={len(stats['core_o_sanitize_fail'])} "
            f"value_mismatch={len(stats['core_o_value_mismatch'])}"
        )
        for name, sx, src in stats["core_o_soundness_bugs"][:5]:
            print(f"\n[CRITICAL Core-O SOUNDNESS BUG] {name}\n  sexpr: {sx}\n{src}")
        for name, slugs, sx, src in stats["core_o_completeness_gaps"][:5]:
            print(f"\n[Core-O completeness gap] {name} slugs={slugs}\n  sexpr: {sx}")
        for name, err, src in stats["core_o_sanitize_fail"][:3]:
            print(f"\n[CRITICAL Core-O SANITIZER FAIL] {name}: {err}\n{src}")
        for name, exp, act, src in stats["core_o_value_mismatch"][:3]:
            print(f"\n[CRITICAL Core-O VALUE MISMATCH] {name}: oracle={exp} runtime={act}\n{src}")

    if args.suite in ("all", "core-t"):
        print(
            f"Core-T: {stats['core_t_total']} cases | "
            f"agree_accept={stats['core_t_agree_accept']} "
            f"agree_reject={stats['core_t_agree_reject']} | "
            f"soundness_bugs={len(stats['core_t_soundness_bugs'])} "
            f"completeness_gaps={len(stats['core_t_completeness_gaps'])}"
        )
        for name, sx, src in stats["core_t_soundness_bugs"][:5]:
            print(f"\n[CRITICAL Core-T SOUNDNESS BUG] {name}\n  sexpr: {sx}\n{src}")
        for name, slugs, sx, src in stats["core_t_completeness_gaps"][:5]:
            print(f"\n[Core-T completeness gap] {name} slugs={slugs}\n  sexpr: {sx}")

    critical = (
        len(stats["core_o_soundness_bugs"])
        + len(stats["core_o_stuck"])
        + len(stats["core_o_sanitize_fail"])
        + len(stats["core_o_value_mismatch"])
        + len(stats["core_t_soundness_bugs"])
    )
    return 1 if critical > 0 else 0


if __name__ == "__main__":
    sys.exit(main())
