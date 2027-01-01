/* The checker's internal interface, shared by check.c (contexts, constants,
 * declarations), check_expr.c (expressions), check_stmt.c (statements and
 * patterns) and check_match.c (exhaustiveness). See bootstrap/DESIGN.md
 * section 4. Not used outside the checker. */
#ifndef BHOPC_CHECK_INTERNAL_H
#define BHOPC_CHECK_INTERNAL_H

#include "check.h"
#include "exact.h"

/* Per-node flags of FileTables.flags. */
enum {
    NFL_CONST = NODE_CONST, /* a constant expression (5.9) */
    NFL_UNTYPED = 1u << 1,  /* an untyped numeric constant: `exact` holds its value */
    NFL_ROOT = 1u << 2,     /* untyped, and its value meets its type here (not
                               consumed by an untyped parent): it gets a
                               ConstValue and must fit its final type */
    NFL_DONE = 1u << 3,     /* its ConstValue is final */
    NFL_BAD = 1u << 4,      /* evaluation failed (reported); users stay silent */
    NFL_VALUEPATH = 1u << 5,/* a MEMBER that resolve_path found to be a value */
    NFL_WRITE = 1u << 6,    /* on the place spine of an assignment target (`=` or compound) */
    NFL_TYPED = 1u << 7,    /* a typed constant expression (5.9): it involves a
                               typed `const`, `as`, `sizeof`, `alignof` or `len()` */
    NFL_PLAIN_WRITE = 1u << 8, /* on the place spine of a plain `=` target: a
                                  union field here is written, not read (3.9) */
    NFL_INDEX_LOOP = NODE_INDEX_LOOP,   /* FOR: rule 4 of 6.5, through `at_mut` and `len`, or
                                           rule 3 by index, through `at` and `len` */
    NFL_MAP_LOOP = NODE_MAP_LOOP,       /* FOR: rule 5 of 6.5, a Map's entries in place */
    NFL_UNWRAP = NODE_UNWRAP,           /* an error union `try` unwraps (9.3) */
    NFL_DEREF = NODE_DEREF,             /* coerce converts the target of the reference (7.3) */
    NFL_MOVING = NODE_MOVING,           /* a moving match or `if let`, a consuming loop */
    NFL_BLOCK_LOOP = NODE_BLOCK_LOOP,   /* FOR: a call of `each` with the body as a block */
};

/* The side tables of one file, shared by every body and constant of it
 * (each node belongs to one of them). */
typedef struct FileTables {
    uint32_t n;
    TypeId *type;
    TypeId *coerce;
    Res *res;
    ConstValue *konst;
    Exact *exact;
    uint16_t *flags;
} FileTables;

/* Evaluation state of a module-level const/let/var. */
enum { DE_TODO, DE_RUNNING, DE_DONE };
#define MAX_EVAL_DEPTH 64          /* nesting of lazy declaration evaluation */

/* An instantiation of a generic function, first used at node `at` of
 * file `file`. */
/* The limits on instances (8.4): type arguments deeper than 32 are an
 * error; the number of instances is the compiler's limit
 * (`too-many-instances`), at least 10,000 by the spec. */
enum { INST_MAX_DEPTH = 32, INST_MAX_COUNT = 50000 };

typedef struct PendingInstance {
    DeclId fn;
    const TypeId *args;
    uint32_t n;
    TypeId targs;
    uint32_t file;
    NodeId at;
    uint32_t node;              /* its node of the instance graph (Program.igraph) */
    bool beyond;                /* beyond a limit: not checked (8.4) */
} PendingInstance;

struct CheckState {
    FileTables **files;         /* by file id, created on first use */
    uint32_t nfiles;            /* allocated `files` entries minus one */
    CheckResult *result;
    uint8_t *decl_eval;         /* by DeclId: DE_* */
    bool *decl_bad;             /* evaluation failed; for a `once let`, its
                                   initializer is not pure (check_once_let) */
    bool *decl_input;           /* fixed compiler-input type, through direct const aliases */
    Exact *decl_exact;          /* untyped `const`s: the exact value */
    uint32_t eval_depth;        /* nesting of lazy declaration evaluation */
    uint8_t *field_eval;        /* by field index: DE_* of its default */
    uint32_t *field_file;       /* by field index: the file declaring it */
    DeclId *field_owner;        /* by field index: the struct or enum declaring it */
    /* Declaration arrays have ndecls + 1 entries, grown geometrically.
     * Instantiations of generic types (instantiate_type) add declarations
     * and fields later, whose defaults are their generic's (Field.origin). */
    uint32_t ndecls, nfields;
    /* The instantiations of generic functions to check (8.2): keyed by
     * a TY_TARGS of the function (a u32 constant argument) and the type
     * arguments, valued by an index into `inst`. */
    U32Map inst_keys;
    /* The conversions to `dyn I` whose methods are needed already
     * (need_dyn_methods): a TY_TARGS of the type, the interface and the
     * build cache's unit, so the table of each (type, interface) is
     * walked once per unit, not once per conversion (8.6). */
    U32Map dyn_done;
    /* Instances are checked in a scratch FileTables per file (by file
     * id, `scratch_busy` while in use), then their nodes are copied out
     * (instance_tables_done), so memory grows with the instances' own
     * sizes, not with instances times file size. `node_range`: the first
     * and last node of a generic function's declaration, by DeclId. */
    FileTables **scratch;
    uint32_t nscratch;
    bool scratch_busy;
    U32Map range_lo, range_hi;
    Vec(PendingInstance) inst;
    /* The body of each generic function checked in generic mode (by
     * DeclId, 1 + an index into gen_bodies): its `try` unwraps are those
     * of every instance (9.3, OC14). `gen_quiet` while one is checked
     * only for them (generic_body). */
    U32Map gen_at;
    Vec(const CheckedBody *) gen_bodies;
    bool gen_quiet;
    /* spec_applies' memo (check_format.c): the TY_TARGS type of (the
     * specification's features, a type) -> FA_* state, with the stack of
     * questions being decided and the lowest position assumed. */
    U32Map fmt_memo;
    Vec(TypeId) fmt_stack;
    uint32_t fmt_low;
};

/* ---- Inference variables (DESIGN.md 4.2) ---------------------------------- */

/* The class of a variable: what it may stand for. Merging two variables
 * keeps the larger class. VC_ANY: any type (a type argument or a closure
 * result being inferred, 8.2); an unbound one is `cannot-infer-type`. */
enum { VC_ANY = 0, VC_INT = 1, VC_FLOAT = 2 };

typedef struct InferVar {
    uint32_t parent;            /* union-find; itself for a representative */
    uint8_t cls;                /* VC_ANY, VC_INT or VC_FLOAT */
    TypeId bound;               /* the type it stands for, or 0 */
    NodeId at;                  /* VC_ANY: where it is reported if unbound */
    bool busy;                  /* a walk is inside its binding (var_enter) */
} InferVar;

/* A binding of a variable to a type that mentions variables, the only
 * kind of union that can close a cycle (Checker.binds). */
typedef struct VarBind {
    uint32_t var;               /* the representative bound */
    TypeId type;
    NodeId site;                /* the expression being checked when it was made */
} VarBind;

/* ---- Generic uses (8.2) --------------------------------------------------------- */

/* An instantiation in a body: a call or use as a value of generic function
 * d, or a generic type written without its arguments. `args` holds d's
 * ntparams arguments, some of them inference variables until the end of
 * the body. At the end its constraints are checked, and for a function the
 * arguments are stored in the Res of node `res` (aux: a TY_TARGS type). */
typedef struct GenericUse {
    NodeId at;
    NodeId res;                 /* 0 for a type */
    DeclId d;
    TypeId *args;
    bool written;               /* the arguments were written, and their
                                   constraints checked then */
    bool value;                 /* a function used as a value (3.7) */
} GenericUse;

/* ---- Scopes, loops, deferred checks ----------------------------------------- */

typedef struct ScopeEntry {
    Sym name;
    uint32_t local;
    uint32_t prev;              /* the entry this one hides, plus one, or 0 */
    uint32_t scope;             /* the id of the block that declares it */
} ScopeEntry;

typedef struct LexicalPlace {
    uint32_t root;             /* local + 1, or zero for a non-local */
    NodeId leaf;
    uint32_t depth;            /* normalized projection count */
} LexicalPlace;

typedef struct LexicalLoan {
    LexicalPlace place;
    uint32_t depth;            /* scope depth at creation */
    bool is_mut;
    bool from_input;
} LexicalLoan;

/* A conditional or match retains only loans made by result expressions, never loans
 * from guards or statements local to a block arm. */
typedef struct BranchLoans {
    uint32_t first_local;
    Vec(LexicalLoan) results;
} BranchLoans;

typedef struct IntegerFact {
    uint32_t local;
    uint32_t depth;
    IntegerInterval bounds;
    bool is_length;
} IntegerFact;

typedef struct LoopCtx {
    Sym label;
    NodeId node;
} LoopCtx;

typedef enum DeferredKind {
    DF_NEG_SIGNED,              /* unary `-`: the operand must be signed or a float */
    DF_INTEGER,                 /* the operand must be an integer type */
    DF_CAST,                    /* validate `as` once the operand's type is known */
    DF_KPRINT,                  /* a `kprint` argument must be a Format type */
    DF_PATTERN,                 /* a literal pattern must fit the scrutinee's type */
    DF_DYN_METHODS,             /* the conversion of node to `dyn` needs the methods
                                   of its type, which had type variables */
    DF_COMPARE,                 /* `==` (node) of values of operand's type: the
                                   `eq` methods of its elements (need_compare) */
    DF_COMPARE_ORD,             /* the same for an ordering, `cmp` */
    DF_INDEX_AT,                /* the `at` and `at_mut` instances of the indexed
                                   operand's generic type, once inferred (5.7) */
    DF_CLONE,                   /* the `clone` methods of the elements of an array,
                                   tuple or optional operand's `clone` (8.5) */
    DF_TO_ERROR,                /* the conversion at node of an error of type
                                   `operand` (a TypeId with variables) to `Error`:
                                   it must convert, and needs its `format` */
    DF_TO_ERROR_END,            /* the same at an unwrap of `try`, node, which
                                   reports at its last token (9.3, OC16) */
    DF_ZERO_VALUE,              /* `[N]{}` (node) with an inferred element type:
                                   it must have a zero value (5.8) */
    DF_SHARE_SEND,              /* share(node): inferred payload TypeId operand must be Send */
    DF_CAPTURE_SEND,            /* capture at node: inferred TypeId operand must be Send */
    DF_SPAWN,                   /* `spawn` (node) of call operand: its result
                                   must be sendable, and in a `fail_fast`
                                   scope its error must convert (11.2) */
} DeferredKind;

/* A `scope` block being checked: the hidden local that holds its handle
 * (its name's, when it has one), lits.len where it began, and whether it
 * is `fail_fast`. Every local declared after the handle is inside it. */
typedef struct TaskFrame {
    uint32_t handle;
    uint32_t lits;
    bool fail_fast;
} TaskFrame;

typedef struct Deferred {
    uint8_t kind;
    NodeId node;                /* the operator node */
    NodeId operand;
} Deferred;

/* Whether the expression of an `assert` is being checked (14.2). */
typedef enum ContractCtx {
    CC_NONE,
    CC_ASSERT,
} ContractCtx;

/* What one walk over inferred types has computed for each type it has
 * met: open addressing; a slot is empty unless its generation is `gen`.
 * The outermost call of a walk starts a generation (tmemo_enter), so a
 * type graph shared like `(t, t)` nested n deep costs n, not 2^n: the
 * bindings do not change during a walk. */
typedef struct WalkMemo {
    uint32_t *key, *val, *at;
    uint32_t cap, count, gen, nest;
} WalkMemo;

/* A `match` or `if let` being checked whose bindings may turn out to own
 * their parts (6.4 to 6.6), or a borrowing `for` whose names stand for
 * its elements (6.5): the uses of its bindings, and of their fields and
 * elements, that may move them, in order (move_frame_close). */
typedef struct MoveFrame {
    NodeId node, operand;
    uint32_t lits;              /* lits.len where it began */
    bool scoped_if_let;         /* `if let` over a fresh scoped value (loans tracked in lexical_loans) */
    bool match_result;          /* checking the result expression, not a guard or local statement */
    Vec(uint32_t) cands;
} MoveFrame;

/* One checking context: a function body, or a module-level constant
 * initializer, field default, enum value or array length. */

typedef struct Checker {
    Compiler *c;
    struct CheckState *cs;
    uint32_t file;
    const Ast *ast;
    FileTables *t;
    DeclId fn;                  /* the function, or 0 in a constant context */
    TypeId ret;                 /* its result type */
    NodeId ret_operand;         /* the operand of the `return` being checked, past parentheses: a
                                   tuple literal there may hold mutable views (3.6) */
    Vec(NodeId) ret_nulls;      /* `null` values of `return`s met while a function literal's
                                   result was not yet given, checked once its body is (5.11) */
    CheckedBody *body;          /* NULL in a constant context */
    uint32_t errors_at_start;
    uint32_t diags_at_start;    /* c->diags.len when the checker began */

    Vec(InferVar) vars;
    Vec(NodeId) typed;          /* nodes with a type, resolved at the end */
    Vec(NodeId) consts;         /* constant nodes, in completion order */
    Vec(Deferred) deferred;
    Vec(VarBind) binds;         /* in order: for the acyclicity check (check_acyclic) */
    /* The pairs of types one call of unify has met (unify_rec): open
     * addressing; a slot is empty unless its generation is umemo_gen. */
    uint64_t *umemo_key;
    uint32_t *umemo_at;
    uint32_t umemo_cap, umemo_count, umemo_gen;
    NodeId site;                /* the expression being checked, for VarBind.site */
    WalkMemo zmemo;             /* zonk: type -> resolved type */
    WalkMemo vmemo;             /* any_var_rec: types walked without a hit */
    WalkMemo dmemo;             /* default_lits, default_var_of: types walked */
    Vec(NodeId) matches;        /* matches, analyzed at the end */
    Vec(NodeId) if_lets;        /* `if let` arms without pattern errors, each followed by
                                   its `else` keyword (ELSE) or 0, for analyze_if_let */

    Vec(ScopeEntry) entries;
    U32Map names;               /* Sym -> entry index + 1 */
    Vec(uint32_t) scope_marks;  /* entries.len at each open scope */
    Vec(uint32_t) scope_ids;
    Vec(uint8_t) scope_has_defer;
    Vec(LexicalLoan) lexical_loans; /* in lexical creation order */
    Vec(IntegerFact) integer_facts; /* flow-sensitive refinement facts */
    U32Map loan_errors;         /* already diagnosed places */
    uint32_t call_floor;        /* first pending call loan + 1 */
    NodeId short_borrow;        /* direct operand of a non-scoped call */
    uint32_t collection_loops; /* enclosing for bodies that may lend a collection */
    NodeId lexical_use;      /* sole expression allowed to name the handle */
    NodeId lexical_receiver;    /* direct method receiver or forwarded scoped arg */
    NodeId lexical_init;       /* direct binding initializer allowed to return a scoped value */
    uint32_t next_scope;
    Vec(LoopCtx) loops;
    uint32_t unsafe_depth;
    bool in_kernel_callback; /* literal passed directly to a kernel closure parameter */
    /* A callee that is not public, whose `not-public` waits for its call
     * to fit (diagnostics.md): a call with another number of arguments
     * reports no `not-public`. callee_path: the callee whose path
     * resolution defers it; priv_at: the callee to report at, or 0;
     * priv_d: the function. */
    NodeId callee_path, priv_at;
    DeclId priv_d;
    uint32_t defer_depth;       /* inside a deferred statement (6.8) */
    uint32_t defer_loops;       /* loops.len where the innermost one began */
    uint32_t header_loops;      /* checking a loop's header, which is outside
                                   the loop (6.5): loops.len there plus one,
                                   or 0 */
    bool borrowed_arg;          /* converting an argument for a borrowed parameter */
    bool move_arg;              /* converting an argument for a `move` parameter */
    bool in_mut_arg;            /* checking a `mut` argument, whose purity
                                   (14.1) the argument reports */
    bool in_scoped_init;        /* inside a scoped struct literal, return, or ref arg */
    /* `o ?? b` with b an `if` or `match` expression, checked with the
     * expected type T: branches of the optional's own type `?T` are
     * accepted, and b is then a `?T` (5.5); 0 elsewhere. */
    TypeId coalesce_alt;
    bool for_mut;               /* checking the operand of a `for` with a
                                   `mut` name (6.5) */
    /* The expression being checked is a borrowed argument, or a branch of
     * an `if` or `match` expression that is one: each branch is lent as
     * it would be there alone (5.12). Cleared by every other expression. */
    bool lend_branches;
    /* Moving matches and borrowing loops (MoveFrame): the open frames,
     * innermost last; local + 1 -> the depth of the frame that binds it;
     * node -> local + 1 for the uses recorded (a binding's name, or a
     * field or element of one); inside a guard, which never moves. */
    Vec(MoveFrame) mframes;
    U32Map bind_frame;
    U32Map mpath;
    uint32_t mguard;
    /* The `for` being bound consumes its operand (6.5): its names own
     * their elements. */
    bool for_owned;
    Vec(uint32_t) local_uses;   /* by local */
    Vec(NodeId) local_init;     /* by local: a `const`'s initializer */
    uint32_t depth;             /* recursion guard */
    bool too_deep;
    /* While checking the right operand of a constant operation whose left
     * operand failed: constant-too-large is not reported again (2.7). */
    uint32_t quiet_too_large;
    bool typed_acc;             /* eval_node: an operand read so far is typed (5.9) */

    /* The expression of an `assert` (14.2). */
    uint8_t contract;           /* ContractCtx of the expression being checked */
    uint32_t contract_loops;    /* loops.len where that expression began */
    bool pure;                  /* hermetic code: the body of a `pure fn` or
                                   `hermetic fn`, or a literal checked so
                                   (14.1, 5.11) */
    NodeId select_op;           /* the operand of the `select` arm being
                                   checked: the one place an `Op[T]` may be
                                   made (11.5, op-outside-select) */
    bool impure_seen;           /* the code checked did something hermetic
                                   code cannot: for a `once let` initializer
                                   (4.6) */
    /* `try` (9.3): the depth of `try` operands being checked (0 outside,
     * and in blocks and function literals inside one), the unwraps made so
     * far, whether they convert errors into the function's error type
     * (the `try` is valid there), and the one-shot instructions to
     * check_expr for the next node it checks: it keeps its union (the
     * left of `catch`, a `match` operand, a place), or it is the operand
     * of `try` itself, unwrapped whatever its expected type. */
    uint32_t try_depth;
    uint32_t try_unwraps;
    /* The `try`s met inside the operand of another, and the
     * `error-type-mismatch` reports of the unwraps of the outermost `try`
     * being checked, held until its operand is checked: a `try` with a
     * `try` in its operand has no type and reports nothing (9.3). */
    uint32_t try_nested;
    Vec(struct TryHeld { NodeId at; const char *msg; }) try_held;
    bool try_converts;
    bool keep_union;
    bool force_unwrap;
    bool in_parallel;           /* inside a `parallel` statement body (11.6) */
    uint32_t self_local;        /* `self` as a parameter of a decorated method's
                                   forwarding body (decorate.c): its local plus
                                   one */
    /* The function literals being checked, innermost last: indexes into
     * body->closures (note_capture). */
    Vec(uint32_t) lits;

    /* Generics (8.2, 8.4). `generic`: the generic function whose
     * parameters are in scope, or 0. Checking its declaration (generic
     * mode, subst NULL), its parameters are TY_PARAM types; checking an
     * instantiation (instance mode), `subst` holds their arguments. */
    DeclId generic;
    const TypeId *subst;
    Vec(GenericUse) uses;
    /* Owned values moved by the body (8.4: a value of a type parameter not
     * constrained by `Plain`): checked at the end (check_moves). */
    Vec(NodeId) moves;
    /* In generic mode, every use of a local (node and local per entry,
     * UINT32_MAX for a field or element), and how its context uses it
     * (NodeId -> MU_*):
     * check_moves finds the moves of move-only values among them. */
    Vec(uint32_t) local_refs;
    U32Map use_kind;
    Vec(uint32_t) local_lits;   /* by local: lits.len where it was declared */
    /* The placeholders of literal format strings with an argument, whose
     * specification must apply to the argument's final type and whose
     * optional argument is warned about (std.md 5.2), checked at the end
     * (check_format_specs): format node, argument node, the offset and
     * length (0: none) of the specification in the string, and the call
     * node, per entry. */
    Vec(uint32_t) fmt_checks;
    Vec(uint32_t) local_loops;  /* by local: loops.len where it was declared */
    /* The `scope` statements being checked, innermost last (11.2;
     * check_task.c). */
    Vec(struct TaskFrame) task_frames;
    /* Kernel specializations (12.2; DESIGN.md 7.11). `inst_args`: every
     * argument of the instance being checked, its type arguments then,
     * for a specialization, its closures (`closargs`, one per closure
     * parameter). `kspecs`: calls of kernel functions with closure
     * parameters (call, callee node, function per entry), whose closures
     * kernel_spec_finish names; `spec_args`: callee node -> the TY_TARGS
     * of the closures, for a generic callee (generic_finish). */
    const TypeId *inst_args;
    uint32_t ninst_args;
    const TypeId *closargs;
    uint32_t nclosargs;
    Vec(uint32_t) kspecs;
    U32Map spec_args;
    /* For finite instantiation (8.4): the indexing nodes of a type with
     * `at` whose place something asked to be mutable (1) or assigns (2),
     * which decides `at` or `at_mut` (DF_INDEX_AT). */
    U32Map index_use;
    bool index_quiet;           /* place_status asked without a use */
    /* With --dump-types (check_dump.c): the nodes whose type was an
     * untyped constant's variable that defaulted to `i64` or `f64`. */
    Vec(NodeId) dflt;
} Checker;

#define CHECK_MAX_DEPTH 100000

/* The operand of `try` reaches neither into blocks nor into function
 * literals (9.3): their checks suspend it. */
typedef struct TrySave {
    uint32_t depth, unwraps;
    bool converts;
} TrySave;
static inline TrySave try_suspend(Checker *k)
{
    TrySave s = { k->try_depth, k->try_unwraps, k->try_converts };
    k->try_depth = 0;
    return s;
}
static inline void try_resume(Checker *k, TrySave s)
{
    k->try_depth = s.depth;
    k->try_unwraps = s.unwraps;
    k->try_converts = s.converts;
}

/* ---- check_kernel.c --------------------------------------------------------------- */

/* Whether d is a kernel function (12.1). */
bool decl_is_kernel(Compiler *c, DeclId d);
/* The kernel code of a checked body (12.2, 11.6), from checker_finish. */
void check_kernel_body(Checker *k);
/* Recursion, and the depth and number of specializations, over
 * Program.kernel_edges, once every body is checked (12.2). */
void kernel_graph_check(Compiler *c);
/* Whether d is a kernel function with a closure parameter, specialized
 * for the closures each call passes (12.2). */
bool kernel_specializes(Compiler *c, DeclId d);
/* Names the closures of the calls in k->kspecs: a call of a non-generic
 * function gets the instance of its closures, a generic one's are kept
 * for generic_finish. */
void kernel_spec_finish(Checker *k);

/* ---- check.c ------------------------------------------------------------------ */

FileTables *file_tables(Compiler *c, uint32_t file);
void checker_init(Checker *k, Compiler *c, uint32_t file, DeclId fn);
/* Defaults the variables, resolves every type, runs the deferred checks,
 * evaluates the constants and analyzes the matches. */
void checker_finish(Checker *k);
/* Evaluates the constant nodes consts[from..] now (array lengths, local
 * `const`s), defaulting their variables. */
void default_var_of(Checker *k, TypeId t, int depth);
void eval_consts_from(Checker *k, uint32_t from);

void kerr(Checker *k, NodeId node, const char *slug, const char *fmt, ...) BHOPC_PRINTF(4, 5);
/* A module-level binding of a second-class type t (3.6): `fn-escapes` when
 * t holds a `fn` closure (3.7), else `second-class-storage`. */
void storage_error(Compiler *c, const Ast *ast, NodeId node, Sym name, TypeId t);
bool enter(Checker *k, NodeId node);
static inline void leave(Checker *k) { k->depth--; }

/* Types and inference. */
TypeId new_var(Checker *k, uint8_t cls);
/* A variable for any type (VC_ANY), reported at `at` if never bound. */
TypeId new_type_var(Checker *k, NodeId at);
/* The representative of a variable, or the bound type; other types as is. */
TypeId find_type(Checker *k, TypeId t);
bool unify(Checker *k, TypeId a, TypeId b);
TypeId zonk(Checker *k, TypeId t, int depth);
void tmemo_enter(Checker *k, WalkMemo *m);
void tmemo_leave(WalkMemo *m);
bool tmemo_get(const WalkMemo *m, uint32_t key, uint32_t *val);
void tmemo_put(Checker *k, WalkMemo *m, uint32_t key, uint32_t val);
const char *tname(Checker *k, TypeId t);
/* t resolved for a message, its integer and float constants at their
 * default types; the inference variables are left as they were. */
TypeId zonk_for_message(Checker *k, TypeId t);
bool is_var(Checker *k, TypeId t);
/* Whether a decision of 8.2 (decisions on known types) can be made on the
 * type t of e: t is not a variable still open there (one of an untyped
 * constant is known to be a number). An open one is `cannot-infer-type`
 * at e, and becomes an error type, which neither its later uses nor the
 * end of the body report again. */
bool type_decidable(Checker *k, NodeId e, TypeId t);
uint8_t var_class(Checker *k, TypeId t);
/* Records the node's type (and that it must be resolved at the end). */
TypeId set_type(Checker *k, NodeId n, TypeId t);

/* Constants. */
void mark_const(Checker *k, NodeId n);
void require_const_value(Checker *k, NodeId e, uint32_t errs);
ConstValue coerced_const(Checker *k, NodeId n);
void mark_untyped(Checker *k, NodeId n, Exact v);
void consume(Checker *k, NodeId child);
ConstValue cv_int(bool neg, unsigned __int128 mag);
/* The ConstValue of exact `v` in type `t` (integer or float or a distinct
 * type of one), or false if it does not fit. */
bool exact_to_cv(Checker *k, Exact v, TypeId t, ConstValue *out);
bool eval_untyped_cast(Checker *k, NodeId n, Exact v, TypeId to, ConstValue *out);
bool cv_to_exact(Compiler *c, ConstValue v, Exact *out);

/* The value of an integer literal's spelling (any size). */
bool int_literal_exact(Compiler *c, Sym spelling, bool byte, Exact *out);
uint32_t decode_char_literal(Compiler *c, Sym spelling);

/* A module-level const, let or var used as a value at node `use`: sets the
 * node's type and constant flags. */
TypeId decl_value(Checker *k, DeclId d, NodeId use);
/* Computes the values of a C-style enum's variants (Variant.value). */
void enum_values(Compiler *c, DeclId d);
/* The default of field fi (an index into Program.fields), if it has one. */
bool field_default_value(Compiler *c, uint32_t fi, ConstValue *out);

/* The environment in which the checker resolves the types it meets. */
void resolve_env(Checker *k, ResolveEnv *env);
/* Types written in the body, with local constants as array lengths. */
TypeId resolve_local_type(Checker *k, NodeId type_node);
/* The same for the type argument of `int_to_ptr` or `ptr_cast`, a
 * pointer's target, which may be `c_void` (13.1). */
TypeId resolve_local_target(Checker *k, NodeId type_node);
/* The value of an array length expression (a usize constant). */
/* `slug`: NULL for an array length (type-mismatch, non-constant-initializer);
 * otherwise the slug reported when e is not a usize constant. */
bool eval_length(Checker *k, NodeId e, const char *slug, uint64_t *len);

/* ---- check_expr.c --------------------------------------------------------------- */

/* What a NAME or a MEMBER chain denotes, before it is checked as a value. */
typedef enum PathKind { P_ERROR, P_VALUE, P_LOCAL, P_DECL, P_MODULE, P_TYPE, P_BUILTIN,
                        P_VARIANT, P_BUILTIN_NS, P_CONST_PARAM, P_PARAM_FN,
                        P_PRED_METHOD, P_INT_LIMIT } PathKind;
typedef struct Path {
    uint8_t kind;
    /* local, DeclId, ModuleId, Builtin, variant index; P_CONST_PARAM: the
     * parameter's index in Checker.generic; P_PARAM_FN, P_PRED_METHOD:
     * the function's name */
    uint32_t id;
    /* P_TYPE: the type; P_VARIANT: the enum; P_DECL: the type a method or
     * associated function is reached through, or 0; P_CONST_PARAM: its
     * integer type; P_PARAM_FN: the type parameter (`T.unit`, 8.1);
     * P_PRED_METHOD: the type whose built-in `clone`, `eq` or `cmp` it
     * names (`Square.clone(r)`, 8.5); P_INT_LIMIT: the integer type or
     * type parameter whose `MIN` (id 0) or `MAX` (id 1) it names (3.2) */
    TypeId type;
} Path;
/* Resolves a path, reporting undefined and private names (P_ERROR). */
Path resolve_path(Checker *k, NodeId e);

TypeId check_expr(Checker *k, NodeId e, TypeId expected);
/* Checks e and converts it to `want` (unification or an implicit
 * conversion of 3.10), reporting type-mismatch. */
TypeId check_expect(Checker *k, NodeId e, TypeId want);
/* `fail e` (9.2), a statement or a `never` expression. */
void check_for_result(Checker *k, NodeId s, TypeId ret);
void check_fail(Checker *k, NodeId s);
bool coerce_to(Checker *k, NodeId e, TypeId got, TypeId want);
/* A `&T` or `&mut T` operand e of type t used as its target, as field
 * access, method calls, indexing, operators and iteration use it (7.3):
 * records the dereference as e's conversion and returns T. Any other type
 * is returned unchanged. */
TypeId auto_deref(Checker *k, NodeId e, TypeId t);
TypeId deref_reference(Checker *k, NodeId e, TypeId t);
const char *deref_hint(Checker *k, TypeId t);
/* Reports that e's type got is not want (slug, or float-constant-to-integer). */
void report_mismatch(Checker *k, NodeId e, TypeId got, TypeId want, const char *slug);
/* Whether e's recorded conversion dereferences it (auto_deref, or a
 * conversion of its target such as `&List[T]` to `[]T`): NFL_DEREF. */
bool is_auto_deref(Checker *k, NodeId e);
/* Formatting a value of type t (std.md 5) calls the `format` methods of
 * the nominal types in it: checks their instantiations. */
void need_format(Checker *k, NodeId at, TypeId t, int depth);
void check_condition(Checker *k, NodeId e);
/* The type of an if or match expression from its branches br (5.12):
 * each converts to `expected` when there is one; otherwise they must
 * agree (`branch-type-mismatch`). */
TypeId join_branches(Checker *k, const NodeId *br, uint32_t nb, TypeId expected, NodeId at);
TypeId join_lent_branches(Checker *k, const NodeId *br, uint32_t nb, TypeId expected, NodeId at, bool lend);
/* Runs a check deferred until types are final. */
void run_deferred(Checker *k, const Deferred *d);
/* Vectors, matrices and complex numbers (check_simd.c). */
bool is_simd(Checker *k, TypeId t);
/* Whether t has the operators of a vector, matrix or complex type: not a
 * distinct type over a distinct type (3.3). */
bool is_simd_operand(Checker *k, TypeId t);
bool simd_generic(Checker *k, TypeId t);
TypeId simd_binary(Checker *k, NodeId e, BinaryOp op, NodeId an, NodeId bn, TypeId lt, TypeId rt);
TypeId simd_unary(Checker *k, NodeId e, UnaryOp op, TypeId t);
bool simd_cast_valid(Checker *k, TypeId from, TypeId to,
                     bool (*scalar_valid)(Checker *, TypeId, TypeId));
TypeId simd_literal(Checker *k, NodeId e, TypeId t, ListId inits);
TypeId simd_broadcast(Checker *k, NodeId e, TypeId t);
TypeId simd_vec_ctor(Checker *k, NodeId e, Builtin b, TypeId t);
TypeId simd_member(Checker *k, NodeId e, TypeId bt);
bool swizzle_is_place(Res r);
TypeId simd_index_type(Checker *k, TypeId bt);
TypeId simd_builtin(Checker *k, NodeId e, Builtin b);
bool kprint_simple(Checker *k, TypeId t, int depth);

/* Checks the specifications of literal format string `fmt` (checked
 * already) against the types of the nargs arguments `args` (std.md 5.2,
 * check_format.c). Returns the number of placeholders, or UINT32_MAX when
 * fmt is not a literal or has an unmatched brace
 * (reported). */
void check_format_specs(Checker *k);
uint32_t check_format_args(Checker *k, NodeId call, NodeId fmt, const uint32_t *args, uint32_t nargs);

/* Places (6.2). */
typedef enum PlaceStatus {
    PS_MUTABLE,
    PS_IMMUTABLE,
    PS_CALL_RESULT,             /* a field or element of a call result */
    PS_NOT_PLACE,
} PlaceStatus;
PlaceStatus place_status(Checker *k, NodeId e, NodeId *module_var);
/* Alignment bound imposed by packed fields on the place spine (4.7). */
uint64_t expr_packed_align(Checker *k, NodeId e);
/* e is assigned, so each indexing of a type with `at_mut` on the way to
 * it is through `at_mut` only (8.4). */
void index_assigned(Checker *k, NodeId e);
const char *immutable_slug(Checker *k, NodeId e, const char *slug);
const CheckedBody *generic_body(Compiler *c, DeclId fn);
bool chain_target(Checker *k, NodeId e, NodeId at);
bool scrutinee_borrowed(Checker *k, NodeId e);
/* Whether parameter local l is borrowed: not `move`. */
bool borrowed_param(Checker *k, uint32_t l);
void pure_capture_write(Checker *k, NodeId e, NodeId at);
/* Reports `unsafe-required` for an access to a module-level var. */
void check_var_access(Checker *k, NodeId use, DeclId d);

/* An index of `a[i]` or of a view: of type usize. */
void check_index_expr(Checker *k, NodeId i);

/* ---- check_view.c ---------------------------------------------------------- */

/* The depth of nested arrays in t, at most 4, and the element under them. */
uint32_t nested_array_rank(Compiler *c, TypeId t, TypeId *elem);
/* `reshape`, `reshape_col_major` and `strided` of a slice, array or List
 * bt; 0 if callee names none of them or bt has no elements to view. */
TypeId check_view_maker(Checker *k, NodeId e, NodeId callee, TypeId bt, TypeId expected, NodeId targs_at);
/* `v[i, j]`, a block or a row of view type bt (5.7). */
TypeId check_view_index(Checker *k, NodeId e, TypeId bt);
/* Whether CALL node `call` (checked) creates a view by reshape or strided. */
bool is_view_maker(Checker *k, NodeId call);
/* The source of view expression e, or 0 (3.6); whether it can be changed. */
NodeId view_expr_source(Checker *k, NodeId e);
PlaceStatus view_source_status(Checker *k, NodeId src, NodeId *module_var);

/* ---- check_stmt.c ------------------------------------------------------------- */

void check_block(Checker *k, NodeId block, bool new_scope);
/* The body of a block (5.15) of block type bt: a block argument (owner
 * its BLOCK_ARG node, pnodes its parameters) or the body of a `for` over
 * a declared type (owner the FOR node, pnodes the loop's names). Returns
 * its index in body->closures, or UINT32_MAX. */
uint32_t check_block_body(Checker *k, NodeId owner, NodeId body, TypeId bt, const uint32_t *pnodes, uint32_t np,
                          bool is_for);
TypeId check_value_block(Checker *k, NodeId block, TypeId expected, BranchLoans *arm);
void check_stmt(Checker *k, NodeId s);
/* Checks the body of fn: its declaration (args NULL; a generic function's
 * against its constraints), or an instantiation with type arguments
 * `args` (targs: their TY_TARGS type). */
CheckedBody *check_body(Compiler *c, DeclId fn, const TypeId *args, TypeId targs);
void check_once_let(Compiler *c, DeclId d);
/* New side tables for file `file`, for an instantiation of a generic
 * function checked again with its type arguments. */
FileTables *new_file_tables(Compiler *c, uint32_t file);
/* The side tables for checking an instance of generic function fn, and
 * after it, the copy of its nodes' entries that its body keeps. */
FileTables *instance_tables(Compiler *c, DeclId fn);
void instance_tables_done(Checker *k, CheckedBody *b);
/* Records that instantiation fn[args] is used at node `at` of the body k
 * checks, to be checked and lowered. */
void enqueue_instance(Checker *k, NodeId at, DeclId fn, const TypeId *args, uint32_t n);
/* The same for an instantiation that the build cache replays, used at
 * node `at` of `file` (incr_unit.c). */
void check_enqueue_use(Compiler *c, DeclId fn, const TypeId *args, uint32_t n, uint32_t file, NodeId at);
/* Locals and scopes. */
TypeId check_lexical_loan(Checker *k, NodeId e);
bool lexical_base(Checker *k, NodeId site, NodeId e);
bool lexical_input(Checker *k, NodeId e, bool forwarding);
void lexical_access(Checker *k, NodeId e, bool writing);
void lexical_reserve(Checker *k, NodeId e, bool writing, bool forwarding);
NodeId scoped_source(Checker *k, NodeId e);
void lexical_collect(Checker *k, BranchLoans *arms, NodeId e, uint32_t mark);
void lexical_join(Checker *k, const BranchLoans *arms);
void lexical_forward(Checker *k, NodeId e, TypeId t, bool writing);
void scope_open(Checker *k);
void scope_close(Checker *k);
void assume_condition(Checker *k, NodeId id, bool truth, uint32_t depth);
IntegerInterval known_bounds(Checker *k, uint32_t local, IntegerInterval declared);
IntegerInterval known_length(Checker *k, uint32_t local, IntegerInterval declared);
uint32_t add_local(Checker *k, Sym name, TypeId type, NodeId node, uint8_t kind, bool mutable_);
void declare(Checker *k, Sym name, uint32_t local, NodeId at);
bool lookup_local(Checker *k, Sym name, uint32_t *local);
/* match statements and expressions. */
TypeId check_match(Checker *k, NodeId m, TypeId expected, bool is_expr);
TypeId check_variant_test(Checker *k, NodeId e);
/* A range expression of the static form: RANGE, or PAREN, `.rev()` and
 * `.step(n)` of one. Returns its element type, TY_ERROR (reported), or 0
 * if e has another form. expected_element supplies a direct Range[T]
 * expectation's T, never one from a receiver method's result. */
TypeId check_range_iter(Checker *k, NodeId e, int depth, TypeId expected_element);
/* The pattern and value of an `if let` arm: checks them and opens a scope
 * holding the bindings, which if_let_close reports unused and closes. */
struct ArmBinds *if_let_open(Checker *k, NodeId arm, NodeId else_kw, bool allow_scoped_init);
void if_let_close(Checker *k, struct ArmBinds *ab);

/* ---- check_generic.c ------------------------------------------------------ */

/* Records a generic use (GenericUse). */
void use_generic(Checker *k, NodeId at, NodeId res, DeclId d, TypeId *args);
/* Whether the parameter type t (TY_PARAM) provides predeclared interface
 * pi through its constraints. */
bool param_provides_pred(Checker *k, TypeId t, PredIface pi);
/* The method `name` that the constraints of parameter type t provide. */
/* Whether type parameter t provides binary operator op (8.4, 8.5). */
bool param_supports(Checker *k, BinaryOp op, TypeId t);
bool param_method(Checker *k, TypeId t, Sym name, IfaceMethod *out);
/* Whether `name` is a parameter of the generic in scope: its index. */
bool checker_tparam(Checker *k, Sym name, uint32_t *index);
/* Whether a variable of class VC_INT (is_float false) or VC_FLOAT may
 * stand for parameter type t (8.4: under Number, Integer or Float). */
bool param_admits_constant(Checker *k, TypeId t, bool is_float);
/* The value of an untyped constant of parameter type t: it must fit every
 * type t's constraints admit (8.4). */
bool param_constant_fits(Checker *k, Exact v, TypeId t, ConstValue *out);
/* At the end of a body, types final: constraints of the uses, the
 * arguments recorded for lowering, and the instantiations to check. */
void generic_finish(Checker *k);

/* ---- check_dump.c: `bhopc check --dump-types=json` (DESIGN.md 4.19) ---- */

/* The records of body k->body, once checker_finish has run. */
void type_dump_body(Checker *k);
/* The value of node e is moved (bound, returned, assigned, passed to a
 * `move` parameter): checked at the end (8.4). `final`: by a `return`,
 * after which the body uses nothing. */
void note_move(Checker *k, NodeId e, bool final);
/* How the context of expression e uses its value, when e is a local's
 * name (in parentheses or not): MU_BORROW (an operand, a borrowed or
 * `mut` argument or receiver, a `dyn` conversion, a scrutinee: not a
 * move) or MU_MOVE (a `move self` receiver). Any other use of a
 * move-only value may move it (check_moves). */
enum { MU_NONE, MU_BORROW, MU_MOVE, MU_FINAL, MU_REPORTED };
void note_value_use(Checker *k, NodeId e, uint32_t how);
/* Moving matches (6.4 to 6.6): a frame opens before the patterns are
 * bound, which move_frame_bind registers; the uses of its bindings are
 * noted as they are checked; at its close it is moving (NFL_MOVING on
 * node) when one of them moves, and its operand can be moved. A
 * borrowing loop's frame never moves: a move of one of its names out is
 * `move-out-of-place` (6.5). for_move_hint: the hint for such a move of
 * a name of the loop for_node, whose operand can be moved (lent_by). */
void move_frame_open(Checker *k, NodeId node, NodeId operand);
void move_frame_bind(Checker *k, uint32_t local);
void move_note_name(Checker *k, NodeId e, uint32_t local);
void move_note_part(Checker *k, NodeId e, NodeId base);
bool move_frame_close(Checker *k);
bool loop_operand_movable(Checker *k, NodeId e);
void check_moves(Checker *k);
/* The file whose visibility conformance is checked from: k->file, or in
 * an instantiation FILE_ANY, since the conformance of its type arguments
 * was checked where it is used (8.3). */
static inline uint32_t vis_file(const Checker *k)
{
    return k->subst ? FILE_ANY : k->file;
}
/* Whether t contains an inference variable not yet bound. */
bool type_has_var(Checker *k, TypeId t);
TypeId finish_call_type(Checker *k, TypeId t);
/* Through a variable's binding, for a walk over a type that follows
 * bindings: when *t is a bound variable, *t becomes its binding and the
 * variable is marked busy until var_leave(k, *mark); an unbound one
 * becomes its representative. False when the variable is already busy:
 * the walk has met a cycle, which check_acyclic reports at the end of
 * the body, so a walk never runs around one. */
bool var_enter(Checker *k, TypeId *t, uint32_t *mark);
void var_leave(Checker *k, uint32_t mark);
/* The first n type arguments of nominal type `owner`, an instantiation of
 * a generic type or its own type: a method's receiver prefix (4.3). */
bool owner_args(Checker *k, TypeId owner, uint32_t n, TypeId *out);
/* The signature of function d used at `at`: for a generic one, with fresh
 * variables for its own parameters and the arguments of `owner` (the
 * type a method is reached through) for its receiver prefix, which
 * *args_out then holds; NULL for a function that is not generic. */
TypeId generic_sig(Checker *k, DeclId d, TypeId owner, NodeId at, TypeId **args_out);

/* ---- check_contract.c ---------------------------------------------------- */

/* The expression of an `assert` (14.2): `enter_contract` starts checking
 * one (cc CC_ASSERT), `leave_contract` ends it. */
typedef struct ContractSave {
    uint8_t contract;
    uint32_t loops;
} ContractSave;
void enter_contract(Checker *k, uint8_t cc, ContractSave *save);
void leave_contract(Checker *k, const ContractSave *save);
/* Checks the expression of an `assert`: of type bool, reporting
 * `contract-not-bool`. */
void check_contract_expr(Checker *k, NodeId e);
/* A call at `at` of a function with node flags `flags` (NF_PURE,
 * NF_HERMETIC ...), or of an impure builtin (flags 0): reports
 * `impure-call` in an `assert`, which calls only pure functions, or in
 * hermetic code, which calls pure and hermetic ones. */
void purity_call(Checker *k, NodeId at, uint32_t flags);

/* ---- check_match.c ---------------------------------------------------------- */

/* Exhaustiveness and reachability of one match, with final types. */
void analyze_match(Checker *k, NodeId m);
/* The checks of analyze_match that apply to one pattern: empty ranges. */
void analyze_if_let(Checker *k, NodeId arm, NodeId else_kw);

/* ---- check_task.c ----------------------------------------------------------------- */

/* `scope`, `select` (statements) and `spawn` (an expression), 11.2-11.5. */
void check_scope(Checker *k, NodeId s);
void check_select(Checker *k, NodeId s);
bool check_op_use(Checker *k, NodeId e, TypeId t);
const char *method_value_slug(Checker *k, TypeId t, Sym name);
TypeId check_spawn(Checker *k, NodeId e);
void note_capture(Checker *k, uint32_t l, NodeId at);
/* A `spawn` statement that drops a handle it need not keep: of a `void`
 * task (11.2). */
bool spawn_result_droppable(Checker *k, NodeId e);
void run_spawn_deferred(Checker *k, const Deferred *d);

/* ---- check_builtin.c -------------------------------------------------------------- */

typedef struct CallTo {
    DeclId d;
    Sym name;
    uint8_t purity;             /* Purity, when d is 0 */
    TypeId sig;
    NodeId recv;
    TypeId *targs;
    bool written;               /* targs were written: `f[T](...)` */
    bool infer;                 /* infer the remaining targs from the call arguments */
    bool dyn;                   /* through a `dyn` receiver: its type decides `mut self` */
    bool pack;                  /* the last parameter is a pack, though d is 0 */
    bool fmt;                   /* its pack takes a format string, checked as a std one's (5.2) */
    bool constraint;            /* an interface method through a type parameter's constraint */
} CallTo;

/* Shared helpers in check_expr.c used by check_builtin.c */
TypeId bad_call(Checker *k, NodeId e);
void check_arg(Checker *k, NodeId a, TypeId pt, ParamMode mode, bool strict, TypeId declared);
TypeId check_call_to(Checker *k, NodeId e, const CallTo *ct);
void const_done(Checker *k, NodeId e, ConstValue v);
DeclId method_n(Checker *k, TypeId t, const char *name, uint32_t np, NodeId at, NodeId res, TypeId *sig);
void defer(Checker *k, uint8_t kind, NodeId node, NodeId operand);
bool is_spread(Checker *k, NodeId a);
bool mut_arg_coerce(Checker *k, NodeId e, TypeId got, TypeId want);
void need_clone(Checker *k, NodeId at, TypeId t, int depth, U32Map *seen);
DeclId need_method(Checker *k, NodeId at, TypeId t, Sym name);
void no_method(Checker *k, NodeId at, TypeId t, Sym name);

/* Builtin calls, intrinsics, builtin methods, and GPU tile builtins in check_builtin.c */
bool builtin_format(Checker *k, TypeId t);
TypeId builtin_pred_method(Checker *k, NodeId e, NodeId callee, TypeId bt, NodeId targs_at);
TypeId check_builtin_call(Checker *k, NodeId e, Builtin b, TypeId expected);
TypeId check_builtin_format(Checker *k, NodeId e, NodeId callee, TypeId bt, NodeId targs_at);
TypeId check_formatter_method(Checker *k, NodeId e, NodeId callee, NodeId targs_at, TypeId expected);
TypeId check_pred_path_call(Checker *k, NodeId e, TypeId t, Sym name);
TypeId check_ptr_builtin(Checker *k, NodeId e, Builtin b, TypeId targ);
TypeId check_ptr_method(Checker *k, NodeId e, NodeId callee, TypeId bt, NodeId targs_at);
TypeId check_raw_ref_builtin(Checker *k, NodeId e, Builtin b, TypeId targ);
TypeId check_reference_method(Checker *k, NodeId e, NodeId callee, TypeId raw, NodeId targs_at);
TypeId check_tile_ctor(Checker *k, NodeId e, Builtin b, TypeId t);
TypeId check_tile_method(Checker *k, NodeId e, NodeId callee, TypeId bt, Sym mname, NodeId targs_at);
TypeId check_to_array(Checker *k, NodeId e, NodeId callee, TypeId bt, NodeId targs_at, TypeId expected);
TypeId closure_field(Checker *k, TypeId bt, Sym name);

#endif
