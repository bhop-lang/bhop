/* Internal shared types and declarations for AST -> KIR lowering
 * (`lower.c`, `lower_call.c`). */
#ifndef BHOP_LOWER_INTERNAL_H
#define BHOP_LOWER_INTERNAL_H

#include "lower.h"
#include "incr.h"
#include "kplace.h"
#include "cname.h"
#include "memcheck.h"

typedef struct LoopFrame {
    NodeId node;
    BlockId brk, cont;
    uint32_t defers;            /* Lower.defers.len when the loop began */
} LoopFrame;

/* A scheduled `defer` or `errdefer` (6.8, 9.6) of a block being lowered,
 * or the destruction of an owner (7.4): a local, a `move` parameter or a
 * temporary. Both run at every exit from their scope, in one reverse
 * order. */
typedef struct DeferEntry {
    NodeId stmt;                /* the deferred statement */
    NodeId node;                /* the DEFER or ERRDEFER node (its binding) */
    bool err;                   /* errdefer */
    bool out_param_drop;        /* drop initialized `out` param on error exit */
    LocalId drop;               /* nonzero: destroys this owner, by its flag */
    LocalId dead;               /* nonzero: this user local's scope ends (KS_STORAGE_DEAD) */
    LocalId back;               /* nonzero: copies this temporary back to back_place (7.4) */
    KirPlace back_place;        /* the place of a `mut` operand copied when its statement began */
    uint32_t rungs;             /* its rungs on the cleanup ladders (Lower.rungs), a list */
} DeferEntry;

/* A rung of a cleanup ladder (6.8; DESIGN.md 5.2): the block that runs
 * one entry's cleanup in one mode and then goes to the rung below it, the
 * last one to `target` (a return block, or a loop's exit or head). The
 * exits that leave an entry towards one target share its rung. */
typedef struct Rung {
    BlockId target;
    uint8_t mode;               /* DeferMode */
    BlockId block;
    uint32_t next;              /* the entry's next rung, or 0 */
} Rung;

/* How an exit runs the deferred statements it leaves. */
typedef enum DeferMode {
    DM_NORMAL,                  /* `defer` only: a block's end, break, continue,
                                   a successful return */
    DM_ERROR,                   /* both: `fail`, `try` passing an error on */
    DM_DYNAMIC,                 /* `errdefer` only when _0 holds an error:
                                   `return u` of an error union */
} DeferMode;

/* A `scope` block being lowered: its handle, and Lower.defers.len after
 * the entry that ends the handle's scope. An exit that leaves the entries
 * from there on leaves the scope, and waits for its tasks first. */
typedef struct TaskScope {
    LocalId handle;
    uint32_t defers;
    bool fail_fast;
    NodeId node;                /* the `scope` statement */
} TaskScope;

/* A copied argument (7.3): its slot in the call's operands, the place's
 * expression, the temporary, and whether it is a module-level variable
 * (copied when the call is made) and a `mut` operand (copied back). */
typedef struct MemCopy {
    uint32_t slot;
    NodeId x;
    LocalId t;
    bool global, mut;
} MemCopy;

typedef struct Lower {
    Compiler *c;
    KirProgram *kp;
    const CheckedBody *cb;
    const Ast *ast;
    KirBody *b;
    BlockId bb;
    LocalId *lmap;              /* checker local -> KIR local */
    bool total;                 /* compare: floats by the total order of `eq`
                                   and `cmp` (8.5), inside arrays and tuples too */
    LocalId *caught;            /* checker local of a `catch (e)` binding -> a copy
                                   of the caught error union, whose trace a
                                   `fail e` continues (9.8); 0 for none */
    KirPlace *payload;          /* checker local (LK_PAYLOAD) -> its payload's place
                                   in the matched enum */
    Vec(LoopFrame) loops;
    Vec(DeferEntry) defers;     /* active, innermost last */
    Vec(Rung) rungs;            /* [0] unused */
    BlockId ret_block[2];       /* the shared return of a success and of an
                                   error, or 0 */
    bool reading;               /* the place being lowered is only read */
    bool sharing;               /* ... or only borrowed shared, by `&e` */
    bool has_match_tag;         /* match scrutinee enum discriminant hoisted */
    bool in_kernel;             /* inside a `kernel fn` (12.2: wrapping integer + - * unary -) */
    KirOperand match_tag;       /* hoisted discriminant for depth == 0 */
    TypeId ret;
    const ConstValue *field_default;   /* CheckResult.field_default */
    const CheckResult *r;
    /* A closure body (lower_closure): by checker local, whether the
     * closure captured it, and then its place through the environment. */
    bool *captured;
    KirPlace *capture;
    /* Lowering the bindings of a moving match (6.6): they own what they
     * bind (owned_binding). */
    bool move_bind;
    Vec(KirPlace) take_keys;    /* taken(): the wrapper contents taken out in this arm, */
    Vec(LocalId) take_owners;   /* and the temporaries that own them */
    bool mut_bind;              /* `match (mut e)`, `if let (p = mut e)`: bindings
                                   are mutable borrows of their parts (6.6) */
    U32Map packed_seen;         /* nodes reported as packed-field-reference */
    NodeId mv_store_rhs;        /* the value assigned to a `mut` parameter of a
                                   mutable-view type, which the store rule of
                                   7.5 judges instead of `own` */
    /* Tasks (11.2-11.5; DESIGN.md 7.3): the SPAWN whose call lower_call
     * lowers next; in a `select`, the receiver of a `move self` operation
     * (`join_op`), which moves on its arm's path instead; and the `scope`
     * blocks being lowered, innermost last. */
    NodeId spawn;
    LocalId out_flags[16];      /* caller drop flags to set true after successful call */
    uint32_t n_out_flags;
    bool spawn_quiet;           /* its arguments had errors: the handle is not lent */
    NodeId keep_recv;
    Vec(TaskScope) task_scopes;
    /* Spawning from a function literal (11.2): the spawn whose arguments
     * spawn_checks is checking, and the locals the SPF_LIT spawns lend
     * (spawn node, checker local, per entry), shared by a body and the
     * literals it forms, read by lend_literal_spawns. */
    NodeId checking_spawn;
    Vec(uint32_t) *lit_lends;
    NodeId raw_unwrap;          /* the unwrap of `try` being lowered as its error
                                   union (lower_unwrap) */
    BlockId chain_exit;         /* where a null link of the innermost optional
                                   chain goes (lower_chain) */
    U32Map part_head;           /* owner local + 1 -> its last KirPart, index + 1 */
    U32Map deref_owner;         /* a `&T` name of a consuming loop + 1 -> the local
                                   + 1 that owns its element (6.5, bind_consumed) */
    /* The body of a block (5.15; lower_block_value): a closure whose _0 is
     * the `bool` its call gives. A jump that leaves the block stores its
     * code (BLK_*) at blk_code, in the environment, and returns false; a
     * `return` stores the enclosing function's result at blk_ret (its _0,
     * reached through the environment) first. blk_escapes: the codes of
     * the labelled jumps that leave it, which the caller dispatches. */
    bool blk;
    KirPlace blk_code, blk_ret;
    Vec(uint32_t) blk_escapes;
    Vec(uint32_t) blk_exits;    /* code, block: the exit blocks made */
    /* The copy resolution of 7.3 (memcheck.c, mem_arg): the copies of the
     * calls being lowered, written back after their call; the index
     * temporaries of places fixed for a copy, by index node (reloc_mode
     * 1 records them, 2 locates the place again with them); the copies of
     * the operands of `match`, `if let` and `for` (7.4), by node. */
    Vec(MemCopy) mem_copies;
    U32Map reloc;
    int reloc_mode;
    U32Map snaps;
    bool snapping;
} Lower;

enum { BLK_BREAK = 1, BLK_RETURN = 2, BLK_JUMP = 4 };

/* Shared core helpers defined in lower.c */
KirOperand arith(Lower *L, BinaryOp op, TypeId t, KirOperand a, KirOperand b, NodeId at);
void assign(Lower *L, KirPlace p, KirRvalue rv, Span s);
bool lower_auto_deref(Lower *L, NodeId e);
KirOperand bit_method(Lower *L, NodeId e, BuiltinMethod bm);
void blk_dispatch(Lower *L, LocalId env, const uint32_t *esc, uint32_t nesc, NodeId at);
KirOperand bool_const(Lower *L, bool v);
KirOperand borrow_arg(Lower *L, KirOperand o, NodeId at);
KirOperand borrow_arg_(Lower *L, KirOperand o, NodeId at, bool recv);
KirOperand borrow_recv(Lower *L, KirOperand o, NodeId at);
KirPlace box_dyn_place(Lower *L, KirPlace bp, bool mut, NodeId at);
void branch(Lower *L, KirOperand cond, BlockId yes, BlockId no, Span s);
KirOperand builtin_cmp(Lower *L, TypeId t, KirOperand a, KirOperand b, NodeId at);
KirOperand clone_elem(Lower *L, TypeId t, KirPlace p, NodeId at);
DeclId clone_method(Compiler *c, TypeId t);
KirOperand clone_value(Lower *L, TypeId t, KirPlace p, NodeId at, int depth);
KirOperand coerce(Lower *L, NodeId e, KirOperand o);
KirOperand compare(Lower *L, BinaryOp op, TypeId t, KirOperand a, KirOperand b, NodeId at, int depth);
KirOperand const_operand(Lower *L, TypeId t, ConstValue v, NodeId at, int depth);
KirOperand convert_error_res(Lower *L, NodeId at, Res r, KirOperand ev, TypeId to);
void dead_block(Lower *L);
KirPlace deref_place(Lower *L, KirPlace rp, NodeId at);
void do_return(Lower *L, DeferMode mode, NodeId at);
uint32_t drop_glue(Lower *L, TypeId t, int depth);
void drop_place(Lower *L, KirPlace p, LocalId flag, Span s);
KirOperand dyn_call(Lower *L, KirOperand recv, Sym name, const KirOperand *args, uint32_t na, TypeId rt, bool mut_self, NodeId at);
bool error_member(Lower *L, DeclId d, const char *name);
uint32_t formatter(Lower *L, TypeId t, NodeId at, int depth);
void go(Lower *L, BlockId target, Span s);
bool has_spec(Compiler *c, Sym f);
void hash_value(Lower *L, TypeId t, KirPlace p, KirOperand h, NodeId at, int depth);
KirOperand held_callee(Lower *L, NodeId e, KirOperand o);
bool kprint_direct(Compiler *c, TypeId t, int depth);
KirOperand len_of(Lower *L, KirPlace p, NodeId at);
KirOperand lend_by_ref(Lower *L, NodeId a, TypeId pt);
KirOperand lent_value(Lower *L, NodeId e);
KirPlace local_place(Lower *L, uint32_t l);
KirOperand lower_block_value(Lower *L, uint32_t ci_index, NodeId owner, NodeId body, TypeId bt, LocalId *env_out, uint32_t **esc, uint32_t *nesc);
KirOperand lower_expr(Lower *L, NodeId e);
InstId lower_fn_inst(Lower *L, DeclId d, const TypeId *targs, uint32_t ntargs);
KirOperand lower_pack(Lower *L, const uint32_t *args, uint32_t n, TypeId st, NodeId at);
bool lower_place(Lower *L, NodeId e, KirPlace *out);
bool lower_place_auto(Lower *L, NodeId e, KirPlace *out);
KirOperand lower_range_value(Lower *L, NodeId e);
KirPlace hold_string(Lower *L, KirPlace text, NodeId at);
KirOperand lower_slice(Lower *L, NodeId e);
KirOperand lower_try_as(Lower *L, NodeId e, NodeId arg);
bool managed(Lower *L, TypeId t);
void mark_part(Lower *L);
bool needs_drop(Lower *L, TypeId t);
BlockId lower_new_block(Lower *L);
const Node *node(Lower *L, NodeId n);
TypeId ntype(Lower *L, NodeId n);
KirPlace operand_place(Lower *L, KirOperand o, NodeId at);
KirOperand own(Lower *L, NodeId e, KirOperand o);
KirOperand own_implicit(Lower *L, NodeId e, KirOperand o);
LocalId owning_temp(Lower *L, TypeId t, NodeId at);
void packed_ref(Lower *L, KirPlace p, TypeId need, NodeId at);
KirPlace place_of(Lower *L, NodeId e);
KirPlace place_of_operand(Lower *L, KirOperand o, NodeId at);
KirOperand range_contains(Lower *L, NodeId e);
KirOperand range_field(Lower *L, KirPlace r, uint32_t i, TypeId t);
KirOperand range_len(Lower *L, NodeId e);
KirOperand range_next_at(Lower *L, KirPlace rp, NodeId e);
LocalId result_temp(Lower *L, TypeId t, NodeId at);
void runtime_call(Lower *L, const char *fn, const KirOperand *ops, uint32_t n, NodeId at);
void runtime_call_aux(Lower *L, const char *fn, const KirOperand *ops, uint32_t n, NodeId at, uint32_t aux);
KirRvalue rv_ops(Lower *L, uint8_t kind, TypeId t, const KirOperand *ops, uint32_t n);
KirRvalue rv_use(Lower *L, KirOperand o);
KirOperand seq_contains(Lower *L, NodeId e);
KirPlace seq_place(Lower *L, KirPlace p, bool mut, NodeId at);
Span span(Lower *L, NodeId n);
KirOperand stable(Lower *L, KirOperand o, NodeId at);
LocalId temp(Lower *L, TypeId t, NodeId at);
void terminate(Lower *L, KirTerm t);
KirOperand to_dyn(Lower *L, NodeId at, KirOperand o, TypeId to);
KirOperand to_temp(Lower *L, KirRvalue rv, NodeId at);
KirOperand total_compare(Lower *L, BinaryOp op, TypeId t, KirOperand a, KirOperand b, NodeId at);
bool tracked(Lower *L, TypeId t);
KirOperand usize_const(Lower *L, uint64_t v);
KirOperand value(Lower *L, NodeId e);
KirOperand view_method(Lower *L, NodeId e, Res r);
uint32_t vtable(Lower *L, TypeId t, TypeId iface, NodeId at);
KirOperand whole_slice(Lower *L, KirPlace p, TypeId st, NodeId at);

/* Call, builtin call, and spawn lowering defined in lower_call.c */
KirOperand lower_call(Lower *L, NodeId e);
void lower_refinement_guard(Lower *L, KirOperand val, DeclId d, Span sp, BlockId reject_bb);
void lower_block(Lower *L, NodeId b);
KirOperand method_call(Lower *L, Res r, const KirOperand *args, uint32_t na, NodeId at);
KirOperand lower_spawn(Lower *L, NodeId e);
KirPlace param_index_place(Lower *L, NodeId e);
KirOperand param_seq_call(Lower *L, TypeId t, const char *name, const KirOperand *args, uint32_t na, bool reserve, NodeId at);
bool param_seq_method(Compiler *c, TypeId t, const char *name, uint32_t na, IfaceMethod *im);
KirPlace snapshot(Lower *L, NodeId e);
uint32_t spawn_root(Lower *L, NodeId e);

#endif /* BHOP_LOWER_INTERNAL_H */
