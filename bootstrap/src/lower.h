/* Lowering: from checked bodies (check.h) to KIR (kir.h). See
 * bootstrap/DESIGN.md section 5.2.
 *
 * Reads the CheckedBody tables (types, resolutions, constants,
 * conversions) and emits one KirBody per function, then runs the KIR
 * flow checks (definite assignment, missing return) on each. */
#ifndef BHOPC_LOWER_H
#define BHOPC_LOWER_H

#include "kir.h"

/* Lowers every function body. Requires a program without errors. */
KirProgram *lower_program(Compiler *c, CheckResult *r);

/* After the checker found errors: lowers, and checks the moves and
 * overlaps of, the bodies of non-generic functions that have none, and
 * discards their KIR, so that one run reports the errors of both phases. */
void lower_clean_bodies(Compiler *c, CheckResult *r);

/* Whether borrowed parameter i of function d is passed by pointer (a
 * borrow source a second-class result may point into): the C signature
 * of d's instances, which cgen.c also writes for their callers. */
bool lower_param_by_ref(Compiler *c, DeclId d, uint32_t i);

/* Whether a call through a `fn` value of function type ft lends the
 * argument for borrowed parameter i by reference, and a literal of that
 * type takes it so: as lower_param_by_ref, from ft's clauses. */
bool lower_fn_type_by_ref(Compiler *c, TypeId ft, uint32_t i);

/* The tables of nominal type t's own code (incr_code.c): its drop glue
 * (0: none), made with the glue of its parts. */
uint32_t lower_type_glue(Compiler *c, KirProgram *kp, TypeId t);

/* The bodies that type declaration d owns (incr_code.c): the defaults of
 * its fields that are calls (4.4) and its `where` check (14.4), made as
 * lowering of their uses would make them. */
void lower_decl_extras(Compiler *c, KirProgram *kp, CheckResult *r, DeclId d);

/* For KIR the build cache keeps (incr_kir.c): the tables lowering makes
 * on first use, made again in another run from what names them. */
uint32_t lower_drop_glue(Compiler *c, KirProgram *kp, TypeId t);
uint32_t lower_formatter(Compiler *c, KirProgram *kp, TypeId t);
void lower_spawn_glue(Compiler *c, KirProgram *kp, TypeId tt, uint32_t flags);
bool lower_spawn_copied(Compiler *c, TypeId t);
uint32_t lower_vtable(Compiler *c, KirProgram *kp, TypeId t, TypeId iface);
uint32_t lower_add_path(Compiler *c, KirProgram *kp, const uint32_t *v, uint32_t n);
/* A new KirVtNode (first, idx, rest); returns its index. */
uint32_t lower_vtnode(Compiler *c, KirProgram *kp, uint32_t first, uint32_t idx, uint32_t rest);
/* The compare glue of (t, op, flags), *made when new: its body is then
 * the caller's to add. */
InstId lower_compare_inst(Compiler *c, KirProgram *kp, TypeId t, uint8_t op, uint8_t flags, bool *made);
/* Lowers the body of declaration d, checked in r, into kp, with the
 * analyses on KIR; NULL when d has none. */
KirBody *lower_one(Compiler *c, KirProgram *kp, CheckResult *r, DeclId d);

#endif
