/* The overlap rule of spec 7.3, 7.4 and 7.5 (K3; bootstrap/REDESIGN-STATUS.md).
 *
 * memcheck_body walks a checked body's AST once. For every call (and every
 * assignment, `match`, `if let` and `for`) it finds the operands: the
 * places given as receiver and arguments, by path (root, field and tuple
 * steps, one "some element" mark per indexing; `*b` of a box and a handle
 * are transparent), and the places of the enclosing function that a
 * function literal or block given to the call, or the arm or loop body,
 * names. It reports `overlapping-arguments` and decides which operands
 * lowering copies (the copy resolution of 7.3). Moves and definite
 * assignment stay in kir.c (kir_check_body); this pass needs no flow
 * analysis.
 *
 * Lowering asks memcheck_flags for its decisions, keyed by AST node. */
#ifndef BHOPC_MEMCHECK_H
#define BHOPC_MEMCHECK_H

#include "check.h"

enum {
    /* On an argument (the MUT_ARG node, or the argument expression) or a
     * receiver: copied by the resolution of 7.3. A read operand is copied
     * when it is fixed; a `mut` operand is copied into a temporary when it
     * is fixed and copied back after the call, the place located again
     * with the index values fixed at the call. */
    MC_COPY = 1u << 0,
    /* On an argument: a module-level `var` or `task_local var` given to a
     * read or `mut` parameter, copied when the call is made, after every
     * argument is evaluated, and copied back after the call for `mut`. */
    MC_GLOBAL = 1u << 1,
    /* On the operand of a `match`, an `if let` or a `for`: copied when the
     * statement begins, and the bindings refer to the copy (7.4): a plain
     * or counted operand that the body changes, or a module-level
     * variable. */
    MC_SNAP = 1u << 2,
    /* On an argument for a `move` parameter that is a copy of a counted
     * local: an earlier operand of the same call passed by reference
     * overlaps it, so it is not its last use (7.2). */
    MC_KEEP = 1u << 3,
    /* With MC_SNAP, on a `mut` operand: the copy is copied back to the
     * place when the statement ends, at every exit (7.4). */
    MC_SNAP_BACK = 1u << 4,
};

/* Checks body cb (reporting when `report`) and keeps its decisions for
 * memcheck_flags. A generic definition's body reports; its instances
 * only decide. */
void memcheck_body(Compiler *c, const CheckedBody *cb, bool report);

/* The decisions for node n of body cb (MC_*); computes them, silently,
 * when cb is not the body memcheck_body last ran on. */
uint32_t memcheck_flags(Compiler *c, const CheckedBody *cb, NodeId n);

/* Drops the `use-after-move` diagnostics from index `from` on that
 * repeat an `overlapping-arguments` error on the same line (7.3: "It is
 * reported once"). */
void memcheck_filter_diags(Compiler *c, uint32_t from);

#endif
