/* KIR, the BunnyHopper intermediate representation: one control-flow graph per
 * function body, in the style of Rust's MIR. See bootstrap/DESIGN.md
 * section 5.
 *
 * A body has numbered locals (_0 is the return value, then the parameters
 * in order, then user variables and temporaries) and basic blocks. A block
 * is a list of statements and one terminator. Statements only assign an
 * rvalue to a place, check something, or print; all control flow is in the
 * terminators. Every operand is a copy or move of a place, or a constant;
 * nested expressions have been flattened into temporaries in evaluation
 * order (5.1), so the C emitter never reorders anything.
 *
 * Runtime checks are explicit where their order matters: a bounds check is
 * its own statement (KS_CHECK_BOUNDS), emitted before the right-hand side
 * of an assignment to an indexed place. Overflow, division and shift checks
 * are flags on the arithmetic rvalue itself, which is evaluated exactly
 * once, at its statement. Every statement and terminator carries the source
 * span its panic reports (test contract 2).
 *
 * Analyses that the spec defines on control flow run on KIR, not on the
 * AST: definite assignment (4.1, `use-before-assign`) and missing returns
 * (4.2, `missing-return`). See kir_check_body. */
#ifndef BHOPC_KIR_H
#define BHOPC_KIR_H

#include <stdio.h>

#include "check.h"

typedef uint32_t LocalId;
typedef uint32_t BlockId;

typedef struct KirLocal {
    TypeId type;
    Sym name;                   /* 0 for temporaries */
    Span span;                  /* the declaration, for diagnostics */
    bool is_param;
    bool user;                  /* a user variable, subject to definite assignment */
    bool is_workgroup;          /* `@workgroup var`: workgroup-shared storage (12.5) */
    /* A `mut` parameter is passed by pointer: the local holds `&mut T`
     * and every use goes through a KP_DEREF projection. */
    bool by_pointer;
    /* A borrowed parameter that is a source of a second-class result
     * (7.5) is passed by pointer too, read-only: the local holds `&T`.
     * Function values and `dyn` tables pass it by value; their thunks
     * take its address (cgen.c). */
    bool by_ref;
    /* Ownership (7.2, 7.4; DESIGN.md 5.6). An owner holds a value it may
     * move out as a whole: a user variable, a `move` parameter or a
     * temporary holding a fresh value. An owner of a type that needs
     * destruction has a drop flag, a bool local that is true while it
     * holds a value: kir_push keeps it up to date, setting it on a whole
     * assignment and clearing it on a move. */
    bool owner;
    /* A `fn` closure that modifies a capture grants mutable access, so it
     * is moved, not copied (3.1): set on the temporary a literal makes and
     * on the locals it is copied into as a whole. */
    bool mut_closure;
    bool is_flag;               /* a drop flag: starts false */
    /* A temporary holding a constant for a parameter passed by
     * reference: a borrow of it is not a borrow of a temporary (5.1),
     * since the constant's value never ends. */
    bool const_copy;
    /* A `move` parameter: the callee's own value, like a local, so a
     * store into it (not through a reference it holds) is not a store
     * into the caller's place (7.5). */
    bool move_param;
    bool is_out_param;
    LocalId flag;               /* its drop flag, or 0 */
} KirLocal;

typedef enum KirProjKind {
    KP_FIELD,                   /* a: field index of a struct, union or payload */
    KP_PAYLOAD,                 /* a: variant index: the payload struct of an enum
                                   known to hold that variant */
    KP_TUPLE,                   /* a: element index */
    KP_INDEX,                   /* a: LocalId holding a usize index, already
                                   bounds-checked; of a view, the element's
                                   offset from its pointer (KV_OFFSET) */
    KP_DEREF,                   /* through a &T / &mut T */
    KP_VARIANT_FIELD,           /* a: variant index, b: field index */
    KP_OPT_VALUE,               /* the T of a ?T known to be non-null */
    KP_ERR_VALUE,               /* the T of a T ! E known to hold a value */
    KP_ERR_ERROR,               /* the E of a T ! E known to hold an error */
    KP_LANE,                    /* a: a constant lane of a vector, or part of a
                                   complex number (0 re, 1 im) */
} KirProjKind;

typedef struct KirProj {
    uint8_t kind;
    uint32_t a, b;
} KirProj;

typedef enum KirPlaceBase { KB_LOCAL, KB_GLOBAL } KirPlaceBase;

enum { KDROP_BOX = 1 };         /* KS_DROP's rv.op */

/* A memory location: a local or module-level variable with projections. */
typedef struct KirPlace {
    uint8_t base_kind;          /* KirPlaceBase */
    uint32_t base;              /* LocalId, or DeclId for KB_GLOBAL */
    uint32_t first_proj, nproj; /* in KirBody.projs */
    TypeId type;                /* type of the whole place */
} KirPlace;

typedef enum KirOperandKind {
    KO_COPY,
    KO_MOVE,
    KO_CONST,                   /* konst: index into KirBody.consts */
    KO_FN,                      /* a function as a value: inst (and its decl) */
} KirOperandKind;

/* A function instance (DESIGN.md 5.4): a function with the type arguments
 * of one instantiation. Bodies, KO_FN operands and C names (`kf_<inst>`)
 * refer to instances, so monomorphization (milestone 4) adds instances
 * without changing them. A function without type parameters has one
 * instance, without type arguments. */
typedef uint32_t InstId;
/* What an instance is, which decides its C name (cgen.c, inst_hash). */
typedef enum KirInstKind {
    KI_FN,                      /* a function with its type arguments */
    KI_CLOSURE,                 /* a function literal: aux is the instance whose body holds it */
    KI_COMPARE,                 /* compare glue: aux is the KirCompareGlue */
    KI_DEFAULT,                 /* a field default that is a call: aux is the field (4.4) */
} KirInstKind;
typedef struct KirInstance {
    DeclId fn;
    const TypeId *targs;
    uint32_t ntargs;
    NodeId lit;                 /* a closure: its FN_LIT node in fn's file, else 0 */
    uint8_t kind;               /* KirInstKind */
    uint32_t aux;
    /* A closure: its number among the literals of its declaration
     * (fn_lit_number), which names it (cgen.c) independently of node
     * numbers; its parent (aux) is the instance of that declaration, also
     * for a literal nested in another. */
    uint32_t ordinal;
    TypeId fty;                 /* a closure: its `fn` type, or 0 */
} KirInstance;

typedef struct KirOperand {
    uint8_t kind;
    TypeId type;
    KirPlace place;             /* COPY, MOVE */
    uint32_t konst;             /* CONST */
    InstId inst;                /* FN: the instance called */
    DeclId decl;                /* FN: its function, for the dump */
} KirOperand;

enum { KC_BITS = 1, KC_TRY };  /* KR_CAST op */

typedef enum KirRvalueKind {
    KR_USE,                     /* ops[0] */
    KR_BINARY,                  /* op: BinaryOp; ops[0], ops[1]; flags KRF_* */
    KR_UNARY,                   /* op: UnaryOp (NEG, NOT, BITNOT); ops[0] */
    KR_CAST,                    /* `as` (5.8) from ops[0].type to the rvalue type;
                                   flags KRF_CHECKED for range-checked conversions.
                                   A raw pointer, a borrow, a `cstr` or an `extern
                                   fn` converts to another, or to or from an
                                   integer, keeping the address (13.1); op KC_BITS:
                                   `bitcast`, the same bits as another type; op
                                   KC_TRY: the rvalue type is ?T, null where the
                                   checked `as` into T would trap (std/math's
                                   `try_as`), a `where` predicate left out */
    KR_AGGREGATE,               /* the rvalue type's struct, tuple, array or enum
                                   variant (op: variant index); ops: the members
                                   in declaration order. A union: ops[0] is
                                   field op, every other byte is zero */
    KR_OPT_SOME,                /* ?T from ops[0] */
    KR_OPT_NULL,                /* null of the rvalue's ?T type */
    KR_OPT_IS_SOME,             /* bool: whether ops[0] (a ?T) is non-null */
    KR_ERR_OK,                  /* T ! E holding the value ops[0] (no operand for
                                   `void ! E`) */
    KR_ERR_FAIL,                /* T ! E holding the error ops[0]; op: E's drop
                                   glue when E is held out of line (DESIGN.md
                                   5.6), which a move out of another union's
                                   error passes on whole */
    KR_ERR_IS_ERR,              /* bool: whether ops[0] (a T ! E) holds an error */
    KR_TO_ERROR,                /* `Error` holding ops[0] (9.5) */
    KR_LEN,                     /* usize length of ops[0] (array, slice, str) */
    KR_REF,                     /* &place or &mut place (flags KRF_MUT) */
    KR_SLICE,                   /* []T of place[ops[0]..ops[1]], bounds checked;
                                   lowering supplies omitted bounds (0, len) */
    KR_DISCRIMINANT,            /* the variant index of the enum in `place` */
    KR_CALL,                    /* ops[0]: callee: KO_FN, called directly, or a
                                   function value (TY_FN); ops[1..]: arguments */
    KR_FN_VALUE,                /* a function value (TY_FN, 3.7): ops[0] the KO_FN
                                   of a function, called through a trampoline
                                   that ignores the environment; or, with ops[1],
                                   a closure (KirBody.closure) and its
                                   environment, a pointer to the captures */
    KR_RANGE,                   /* Range[T]: ops[0] first, ops[1] last, flags
                                   KRF_INCLUSIVE (5.13) */
    KR_BUF,                     /* op: KirBufOp, a std-only builtin (DESIGN.md 5.6) */
    /* Dynamic dispatch (8.6, DESIGN.md 5.5). A `dyn I` value is a pointer
     * to the value and its table for I. */
    KR_DYN,                     /* `dyn I` of `place`, whose type has table aux
                                   (KirProgram.vtables) */
    KR_DYN_UPCAST,              /* the `dyn J` ops[0] as a `dyn I` of an interface
                                   J includes: aux is the KirVtNode that reaches
                                   I's table from J's */
    KR_DYN_CALL,                /* the method of `dyn I` ops[0] (KirProgram.paths
                                   at aux: [node, slot], the KirVtNode that
                                   reaches the table that holds it, and its
                                   slot), called with ops[1..] */
    KR_DYN_SLICE,               /* the `[]dyn J` ops[0] as a `[]dyn I` (a spread
                                   of a pack, 4.2): a copy of each element,
                                   upcast by the node at aux as for UPCAST */
    /* N-dimensional views (3.6, 5.7; DESIGN.md 5.7). A view is a pointer,
     * then the extents and the strides of its rank R dimensions. */
    KR_VIEW,                    /* op: KirViewOp */
    KR_LANES,                   /* op: KirLaneOp, a lane-wise builtin (3.3),
                                   compiled to one loop over the lanes */
    /* Counted objects (3.5, 7.7, 7.8). A `shared T` is a pointer to the
     * object's value, with its header before it; a `shared dyn I` a
     * `dyn I` and a `shared fn` a `fn` whose data or environment is such
     * a pointer (or null for a named function). A copy of a handle
     * retains it (KRF_RETAIN). */
    KR_MANAGED,                 /* op: KirManagedOp */
    KR_ATOMIC,                  /* op: BI_ATOMIC_*, aux: success and failure orders (one byte each) */
    KR_GPU_OP,                  /* op: KirGpuOp, kernel subgroup/workgroup collective (12.5) */
} KirRvalueKind;

/* KR_GPU_OP's operations (12.5). */
typedef enum KirGpuOp {
    KG_SUBGROUP_SUM,
    KG_SUBGROUP_MAX,
    KG_SUBGROUP_MIN,
    KG_SUBGROUP_BROADCAST,
    KG_SUBGROUP_COUNT,
    KG_SUBGROUP_PREFIX_COUNT,
    KG_SUBGROUP_BARRIER,
    KG_WORKGROUP_SUM,
    KG_WORKGROUP_MAX,
    KG_WORKGROUP_MIN,
    KG_WG_ID_X,
    KG_WG_ID_Y,
    KG_WG_ID_Z,
    KG_WG_LOCAL_ID_X,
    KG_WG_LOCAL_ID_Y,
    KG_WG_LOCAL_ID_Z,
    KG_WG_LOCAL_INDEX,
    KG_WG_SIZE_X,
    KG_WG_SIZE_Y,
    KG_WG_SIZE_Z,
    KG_SG_LANE,
    KG_SG_INDEX,
    KG_SG_SIZE,
    KG_WG_SUBGROUP_COUNT,
    KG_TILE_ZERO,
    KG_TILE_FILL,
    KG_TILE_LOAD,
    KG_TILE_LOAD_T,
    KG_TILE_LOAD_OR,
    KG_TILE_LOAD_T_OR,
    KG_TILE_LOAD_PACKED,
    KG_TILE_LOAD_T_PACKED,
    KG_TILE_STORE,
    KG_TILE_STORE_BOUNDS,
    KG_TILE_MMA,
    KG_TILE_ROW_MAX,
    KG_TILE_ROW_SUM,
    KG_TILE_SCALE,
    KG_TILE_SUB_ROWS,
    KG_TILE_MUL_ROWS,
    KG_TILE_MUL_COLS,
    KG_TILE_MUL_ROWS_SLICE,
    KG_TILE_MUL_COLS_SLICE,
    KG_TILE_ADD,
    KG_TILE_EXP,
    KG_TILE_MASK_CAUSAL,
    KG_TILE_CAST_F32,
    KG_TILE_CAST_F16,
} KirGpuOp;

/* KR_MANAGED's operations. */
typedef enum KirManagedOp {
    KM_NEW,                     /* ops: v (moved in) -> `shared T`, a new object
                                   of v's type, whose drop glue is aux (0:
                                   none) */
    KM_REF_DYN,                 /* ops: a `shared T` (moved in) -> `shared dyn
                                   I` of the same object, with T's table aux */
    KM_RETYPE,                  /* ops: a `shared dyn I` or `shared fn` -> the
                                   `dyn I` or `fn` of the same representation
                                   (a borrow: no count changes) */
    KM_RAW_PEEK,                /* ops: a *const T -> a new `shared T` to the
                                   object, retained (13.6) */
} KirManagedOp;

/* KR_LANES's operations. */
typedef enum KirLaneOp {
    KL_BLEND,                   /* ops: mask, a, b -> each lane of a where the
                                   mask's is true, else of b */
    KL_ALL,                     /* ops: mask -> bool: every lane is true */
    KL_ANY,                     /* ops: mask -> bool: some lane is true */
    KL_BITMASK,                 /* ops: mask -> u64: bit i is lane i */
    KL_LOAD,                    /* ops: slice, index -> vec[T, N] (bounds checked) */
    KL_STORE,                   /* ops: mut slice, index, vec[T, N] -> void (bounds checked) */
    KL_VOLATILE_LOAD,           /* ops: ptr -> T (volatile scalar load) */
    KL_VOLATILE_STORE,          /* ops: ptr, val -> void (volatile scalar store) */
    KL_ZIP_LO,                  /* ops: vec[T, N], vec[T, N] -> interleave low halves */
    KL_ZIP_HI,                  /* ops: vec[T, N], vec[T, N] -> interleave high halves */
    KL_SQRT,                    /* ops: vec[T, N] -> lane-wise sqrt */
    KL_ABS,                     /* ops: vec[T, N] -> lane-wise fabs */
    KL_FLOOR,                   /* ops: vec[T, N] -> lane-wise floor */
    KL_MIN,                     /* ops: vec[T, N], vec[T, N] -> lane-wise fmin */
    KL_MAX,                     /* ops: vec[T, N], vec[T, N] -> lane-wise fmax */
} KirLaneOp;

/* KR_VIEW's operations. V is a view operand, R its rank. Each traps as
 * the spec says, at the statement's span. */
typedef enum KirViewOp {
    KV_RESHAPE,                 /* ops: slice, R extents -> view, row-major */
    KV_RESHAPE_COL,             /* ops: slice, R extents -> view, column-major */
    KV_STRIDED,                 /* ops: slice, R extents, R strides -> view */
    KV_OF_ARRAY,                /* `place`, a nested array -> view of all of it */
    KV_OFFSET,                  /* ops: V, R indices -> usize: the element's
                                   offset, every index checked */
    KV_EXTENT,                  /* ops: V, d -> usize */
    KV_STRIDE,                  /* ops: V, d -> usize */
    KV_IS_CONTIGUOUS,           /* ops: V -> bool */
    KV_TRANSPOSE,               /* ops: V -> view */
    KV_BLOCK,                   /* ops: V, then lo, hi, hi_omitted per dimension -> view */
    KV_LINE,                    /* ops: V, then per dimension index/lo, then hi and
                                   hi_omitted; aux is the range dimension -> slice */
    KV_RECAST,                  /* ops: V -> the same view, read-only */
} KirViewOp;

enum {
    KRF_CHECKED = 1u << 0,      /* trap on overflow / out-of-range */
    KRF_MUT = 1u << 1,          /* KR_REF: a `&mut`; KR_DYN_CALL: of a `mut self`
                                   method, which stores into the receiver */
    KRF_INCLUSIVE = 1u << 2,    /* KR_RANGE */
    KRF_LEND = 1u << 2,         /* KR_REF without KRF_ENV: an argument lent by
                                   reference to a parameter passed so
                                   (lower_param_by_ref) */
    KRF_TOTAL = 1u << 3,        /* a float comparison by the IEEE 754 total
                                   order of `cmp` and `eq` (8.5) */
    KRF_CAPTURE = 1u << 3,      /* KR_REF: a `fn` literal's reference to a
                                   place it captures, for its environment: a
                                   borrow of the enclosing frame (7.5) */
    KRF_BORROW = 1u << 4,       /* KR_USE: the destination borrows the copied
                                   place, read-only (a shallow copy of an
                                   owned value for a borrowed parameter, a
                                   pattern binding): for the borrow checker */
    KRF_NAME = 1u << 4,         /* KR_REF: a name of the payload a `!` or a
                                   chain link reaches in place (5.5): the
                                   temporary is assigned once and every use
                                   dereferences it, so a place through it is
                                   the place it names (kp_object). Its loan
                                   keeps the payload in place, and only it
                                   (borrow.c, LF_KEEP) */
    KRF_ENV = 1u << 5,          /* KR_REF of a closure's environment: it borrows
                                   what the captures' references borrow, and
                                   nothing of its own */
    KRF_PART = 1u << 6,         /* KR_SLICE, KR_VIEW: one of the two disjoint
                                   parts of a split (`split_at`, `split_rows`,
                                   `split_cols`), which do not conflict */
    KRF_ALIAS = 1u << 7,        /* KR_USE: a copy that does not lend again
                                   what it refers to: the value of `old(e)`
                                   (14.2), which contracts read on return */
    KRF_RETAIN = 1u << 8,       /* KR_USE: a copy of a managed value (7.1) that
                                   retains each reference in it */
    KRF_RESERVE = 1u << 10,     /* KR_CALL of `at_mut` for a mutable index
                                   place (5.7): the two-phase loans of the
                                   receiver, which the call begins, are
                                   reserved again in the result until its
                                   first use, as an assignment's place is
                                   while the right side runs (5.1, borrow.c) */
    KRF_RECV = 1u << 11,        /* KR_USE with KRF_ARG: the copy is a receiver's,
                                   a borrow of the whole value (7.6) */
    KRF_ARG = 1u << 12,         /* KR_USE: a copy of a plain value for a
                                   borrowed parameter, which borrows what the
                                   place it was read through borrows, also its
                                   marks (7.6), until the call returns */
    KRF_OUT = 1u << 13,         /* KR_REF: `out` placement argument */
    KRF_SPAWN = 1u << 13,       /* KR_CALL: made by a new task (11.2): the last two
                                   operands are the `stack` option and the scope's
                                   handle (a `&mut Scope`, or a copy into a
                                   parameter scope); op
                                   holds the SPF_* flags; the result is the
                                   Task[R] (DESIGN.md 7.3) */
    KRF_BOUND = 1u << 14,       /* KR_CALL of a function value that is a closure
                                   parameter of a kernel specialization (12.2):
                                   aux is the instance it was given, a closure
                                   or a named function, called directly with
                                   the value's environment (DESIGN.md 7.11) */
    KRF_ELIDE = 1u << 13,       /* KR_USE with KRF_RETAIN: while the borrow
                                   checker runs, a candidate copy that may
                                   borrow its place instead (borrow.c, Elide) */
    KRF_FIXED = 1u << 14,       /* KR_USE with KRF_ARG: the copy is one the overlap
                                   rule makes (7.3, MC_COPY): another operand of
                                   the call may change the place, so the
                                   argument is never the place itself
                                   (cgen plan_forwards) */
    KRF_LASTUSE = 1u << 9,      /* KR_USE with KRF_RETAIN of a whole local at
                                   its last use (7.2): while analysing, a
                                   candidate to become a move (kir_last_uses) */
};

/* KR_BUF's operations. */
typedef enum KirBufOp {
    KB_REALLOC,                 /* ops: buf, old, new -> builtin.Buf[T] */
    KB_ADDR,                    /* ops: buf -> usize */
    KB_SLICE,                   /* ops: buf, len -> []T or []mut T */
    KB_STR_BYTES,               /* ops: str -> []u8 */
    KB_STR_FROM_BYTES,          /* ops: []u8 -> str (a copy) */
    KB_STR_CONCAT,              /* ops: str... -> str (concatenation) */
    KB_STR_TAKE_BYTES,          /* ops: &mut buf, &mut len, &mut cap -> str (adopt) */
    KB_STR_PART,                /* ops: str, []u8 slice of its bytes -> that part
                                   as a `str` sharing the buffer (retained);
                                   panics `not-char-boundary` unless both ends
                                   are at character boundaries */
    KB_FMT_STR,                 /* ops: format, []dyn Format -> a new str of
                                   the formatted text */
    KB_RAW_SLICE,               /* ops: &owner or &mut owner, pointer (maybe
                                   optional), n -> []T or []mut T of the n
                                   values at the pointer (13.1); panics
                                   `invalid-argument` for null with n > 0. The
                                   slice holds the reference's loan of owner */
    KB_TO_ARRAY,                /* ops: []T -> ?[N]T (the rvalue type): a copy
                                   of the elements when the length is N, else
                                   null (`to_array`, 5.7) */
    KB_SCALAR_OFFSET, KB_SCALAR_AT, /* str, scalar position -> byte offset or char */
} KirBufOp;

typedef struct KirRvalue {
    uint8_t kind;               /* KirRvalueKind */
    uint16_t flags;
    uint16_t op;
    TypeId type;                /* the result type */
    KirPlace place;             /* REF, SLICE, DISCRIMINANT, DYN, VIEW (OF_ARRAY) */
    uint32_t first_op, nops;    /* in KirBody.operands */
    uint32_t aux;               /* DYN, DYN_UPCAST, DYN_CALL, DYN_SLICE; TO_ERROR:
                                   the formatter of a type that the runtime does
                                   not print itself, else 0; its `op` is then
                                   the type's drop glue, or 0 */
} KirRvalue;

typedef enum KirStmtKind {
    KS_ASSIGN,                  /* place = rvalue */
    KS_CHECK_BOUNDS,            /* panic index-out-of-bounds unless ops[0] < ops[1] */
    KS_CHECK_SOME,              /* panic unwrap-null unless ops[0], an optional's
                                   tag (`a!`, 5.5) */
    KS_KPRINT,                  /* kprint(format, ops...): format is the decoded
                                   format string (Sym); placeholders already
                                   counted by the checker */
    KS_PANIC,                   /* panic("..."): ops[0] the message str, of
                                   kind `format` (0: `explicit`) */
    KS_STORAGE_DEAD,            /* end of a local's scope; no code in milestone 2 */
    KS_TRACE,                   /* records the span in the error return trace (9.8)
                                   of the T ! E at `place`, which holds an error:
                                   a `fail` starts a new trace (no operand), an
                                   unwrap of `try` continues the trace of ops[0], the T ! E it
                                   passes on */
    KS_FORMAT,                  /* formats `place` with formatter aux into the
                                   Formatter that ops[0] (a `&mut Formatter`)
                                   points to: `x.format(mut f)` built in */
    KS_RUNTIME,                 /* calls the runtime function named `format`
                                   with ops; a slice is passed as its pointer
                                   and length (DESIGN.md 7) */
    KS_DROP,                    /* destroys the value at `place` (7.4) with drop
                                   glue aux (KirProgram.drops): when `local` is
                                   a drop flag, only if it is set, clearing it;
                                   with rv.op KDROP_BOX, `place` an indirect
                                   enum field (4.4) whose value's parts were
                                   destroyed one by one, only frees its box */
    KS_ONCE,                    /* computes `once let` aux (a DeclId), unless it
                                   has been, into its global (4.6) */
    KS_BARRIER,                 /* `workgroup.barrier()`: workgroup memory & execution fence (12.5) */
    KS_ASM,                     /* inline assembly statement (13.7): aux = index into b->asms */
} KirStmtKind;

typedef enum AsmOpKind {
    ASM_IN = 0, ASM_OUT = 1, ASM_LATEOUT = 2, ASM_INOUT = 3, ASM_CONST = 4, ASM_CLOBBER = 5
} AsmOpKind;

typedef struct KirAsmOp {
    uint8_t kind;
    bool is_freg;
    Sym name;
    Sym reg;
    KirOperand in_val;
    KirPlace out_place;
    int64_t const_val;
    TypeId type;
} KirAsmOp;

typedef struct KirAsm {
    Sym tmpl;
    bool is_volatile;
    KirAsmOp *ops;
    uint32_t nops;
} KirAsm;

typedef struct KirStmt {
    uint8_t kind;
    KirPlace place;             /* ASSIGN, TRACE */
    KirRvalue rv;               /* ASSIGN */
    Sym format;                 /* KPRINT; PANIC: the panic kind, 0 for `explicit`;
                                   RUNTIME: the function */
    uint32_t first_op, nops;    /* CHECK_BOUNDS, CHECK_SOME, KPRINT, PANIC, TRACE, FORMAT, RUNTIME */
    uint32_t aux;               /* FORMAT: the formatter; DROP: the drop glue */
    LocalId local;              /* STORAGE_DEAD; DROP: the drop flag, or 0 */
    Span span;
} KirStmt;

typedef enum KirTermKind {
    KT_NONE,                    /* not yet terminated (only while building) */
    KT_GOTO,                    /* target */
    KT_BRANCH,                  /* if ops[0] (bool) then target else other */
    KT_SWITCH,                  /* on ops[0] (an integer or discriminant): the
                                   case values and targets in `cases`, else
                                   `other` */
    KT_RETURN,                  /* returns _0 */
    KT_UNREACHABLE,             /* after a call to a `never` function, a panic,
                                   or a `while (true)` with no exit; with
                                   `implicit`, the end of a `catch` handler
                                   block, which must be unreachable (9.4) */
} KirTermKind;

typedef struct KirCase {
    ConstValue value;
    BlockId target;
} KirCase;

typedef struct KirTerm {
    uint8_t kind;
    /* KT_RETURN: the end of the body was reached without `return`. For a
     * function with a result, kir_check_body reports `missing-return` when
     * such a block is reachable. KT_UNREACHABLE: the end of a `catch`
     * handler block, reported as `catch-handler-completes` when reachable. */
    bool implicit;
    bool is_err_ret;
    BlockId target, other;
    uint32_t first_op, nops;
    Vec(KirCase) cases;
    Span span;
} KirTerm;

typedef struct KirBlock {
    Vec(KirStmt) stmts;
    KirTerm term;
    bool sg_uniform;
    uint16_t unroll_hint;   /* 0 = auto, 1 = no unroll, 2..64 = factor, 0xFFFF = full */
} KirBlock;

/* A part of an owner local moved out on its own (7.2): a field or tuple
 * element at any depth, the projections first_proj .. first_proj + nproj
 * (KP_FIELD and KP_TUPLE only) of local `owner`. Definite assignment
 * follows each part of a user local as a variable of its own. A part
 * whose type needs destruction has a drop flag, true while the part holds
 * a value; lowering keeps it (lower.c finish_parts) and destroys the
 * owner field by field, each moved part by its flag (7.4). */
typedef struct KirPart {
    LocalId owner;
    uint32_t first_proj, nproj;
    TypeId type;
    LocalId flag;
    uint32_t next;              /* the owner's next part, index + 1, or 0 */
} KirPart;

typedef struct KirBody {
    InstId inst;                /* the instance this body implements */
    DeclId fn;                  /* its function */
    uint32_t nparams;           /* locals 1 .. nparams are the parameters */
    Vec(KirLocal) locals;       /* [0] is the return value */
    Vec(KirBlock) blocks;       /* [0] is the entry */
    Vec(KirProj) projs;
    Vec(KirOperand) operands;
    Vec(ConstValue) consts;
    Span closing_brace;         /* where `missing-return` is reported */
    /* The body of a function literal (5.11): local 1 is its environment, a
     * `&` to the tuple of `&mut` references to the captured places, passed
     * as `void *`; the literal's parameters follow. */
    bool closure;
    /* The block literal has no reachable write to its hidden stop code. */
    bool block_always_continues;
    /* A function literal in the body reported an error: the body is not
     * borrow-checked, since what a call through the literal's value
     * borrows (7.5) presumes a valid literal (kir_check_borrows). */
    bool lit_failed;
    /* A `shared fn` literal: its result and its stores never
     * come from its captures (5.11). Used by the borrow checker only. */
    bool managed_lit;
    /* True when this kernel body (directly or via any reachable kernel helper)
     * uses explicit execution geometry (`workgroup.*`, `subgroup.*` geometry,
     * or `tile[T, M, N]`), so trailing scalar parameters are host-supplied
     * values rather than an implicit grid coordinate (12.5). Computed once in
     * `kir_check_uniformity` and consumed identically by the checker, Metal,
     * and PTX emitters. */
    bool explicit_geometry;
    Span lit_span;
    /* A `fn` literal: per capture, whether it is captured mutably (it
     * modifies it, or it is a mutable view), so no source of the result
     * or of a store (5.11, 7.5). Used by the borrow checker only. */
    const bool *mut_cap;
    uint32_t ncap;
    /* The literal that is the body of a function decorated in form 1
     * (4.8, NF_DECORATED): per capture, the index + 1 of the function's
     * parameter it is, else 0. Its stores into those parameters follow
     * the function's own rules (7.5), not the rule that a closure stores
     * no borrow into a capture. Used by the borrow checker only. */
    const uint32_t *deco_cap;
    Vec(KirPart) parts;         /* parts moved out on their own (KirPart) */
    Vec(KirAsm) asms;           /* inline assembly payloads (KS_ASM) */
} KirBody;

/* Whether the path of place p, a place of part->owner, and the part's
 * overlap: one is a prefix of the other. *covers: p's path is a prefix of
 * the part's (p contains the part, or is it). */
bool kir_part_overlaps(const KirBody *b, const KirPart *part, const KirPlace *p, bool *covers);

/* Method tables of `dyn I` values (8.6) and formatters (std.md 5), made
 * as lowering needs them (DESIGN.md 5.5). A table of type T for
 * interface I holds a slot per interface I includes, in the order it
 * lists them (the table of T for that interface), then a slot per method
 * of I's own, in declaration order: T's method, or for `Format`, T's
 * formatter. */
typedef enum KirSlotKind { KSL_TABLE, KSL_METHOD, KSL_FORMAT,
                           KSL_RANGE_NEXT /* `next` of the range type in id (5.13) */ } KirSlotKind;
typedef struct KirSlot {
    uint8_t kind;
    uint32_t id;                /* TABLE: a table; METHOD: an InstId; FORMAT: a formatter */
} KirSlot;
typedef struct KirVtable {
    TypeId type, iface;
    uint32_t first_slot, nslots;    /* in KirProgram.slots */
} KirVtable;
/* A path through method tables (DESIGN.md 5.5): from a table, node n
 * reaches rest(first(t)[idx].vt), node 0 being t itself. An upcast's
 * path is a chain of `first` links (each shares the path to its
 * includer); a dispatch's a chain of `rest` links (each shares the path
 * from the include on), so that n sites at include depth n cost n nodes,
 * not n * n. Nodes refer only to nodes made before them. */
typedef struct KirVtNode {
    uint32_t first, idx, rest;
} KirVtNode;
/* Formats a value of `type` (std.md 5.1): its own `format` method inst,
 * or built in from its elements' formatters (paths[first_elem ..
 * first_elem + nelems): an array, vector or matrix's element or column,
 * a tuple's elements, a complex number's nothing). */
typedef struct KirFormatter {
    TypeId type;
    InstId inst;
    uint32_t first_elem, nelems;
} KirFormatter;

/* Destroys a value of `type` (7.4): its own `drop` method (inst, or 0),
 * then its parts in reverse order, each by its own glue. */
typedef struct KirDropGlue {
    TypeId type;
    InstId inst;
} KirDropGlue;

/* The whole program in KIR: one body per function that has one, plus the
 * module-level variables with their initial values. */
/* The function comparing two tuples or arrays of one type with one
 * operator (DESIGN.md 5.2): its body is an instance whose fn is 0, taking
 * `&` the two values and returning the bool. */
typedef struct KirCompareGlue {
    TypeId type;
    uint8_t op;                 /* BinaryOp */
    uint8_t flags;              /* 1: floats by the total order; 2: in
                                   generated code (lower.c compare) */
    InstId inst;
    uint32_t next;              /* the previous glue with the same hash */
} KirCompareGlue;

typedef struct KirProgram {
    Vec(KirBody *) bodies;
    Vec(DeclId) globals;        /* module-level let/var, in declaration order */
    Vec(ConstValue) global_init;
    Vec(KirInstance) instances; /* [0] unused */
    U32Map plain_inst;          /* DeclId -> its instance without type
                                   arguments */
    U32Map inst_by_hash;        /* hash of (fn, targs) -> the latest instance
                                   with that hash */
    Vec(InstId) inst_next;      /* per instance: the previous one with the
                                   same hash, or 0 */
    InstId main;                /* 0 when the program has no main */
    uint32_t main_error_fmt;    /* the formatter of main's error type, when the
                                   runtime does not print that type itself */
    Vec(KirVtable) vtables;     /* [0] unused */
    Vec(KirSlot) slots;
    Vec(KirFormatter) formatters;   /* [0] unused */
    Vec(uint32_t) paths;        /* upcast and dispatch paths, formatter elements */
    U32Map vtable_by_key;       /* type_targs((type, iface)) -> table */
    Vec(KirVtNode) vtnodes;     /* [0]: the empty path */
    U32Map vtnode_up;           /* type_targs((from, to)) -> upcast node */
    U32Map vtnode_call;         /* type_targs((iface, name)) -> dispatch node */
    U32Map formatter_by_type;   /* type -> formatter */
    Vec(KirDropGlue) drops;     /* [0] unused */
    U32Map drop_by_type;        /* type -> drop glue */
    U32Map default_by_field;    /* field index + 1 -> the instance computing its
                                   default, a call (4.4; lower.c default_instance) */
    Vec(KirCompareGlue) compares;   /* [0] unused */
    U32Map compare_by_hash;     /* hash of (type, op, flags) -> the latest */
    U32Map ieee_eq, ieee_ord;   /* struct or enum type -> 1 + whether its `==`
                                   (or `<`) is structural (lower.c ieee_nominal) */
    U32Map closures_made;       /* parent InstId -> closures made in it without
                                   a number (lower.c) */
    U32Map closure_by_key;      /* TY_TARGS of (parent, number) -> the closure */
} KirProgram;

/* The instance of fn with these type arguments, made on first use. */
InstId kir_instance(Compiler *c, KirProgram *kp, DeclId fn, const TypeId *targs, uint32_t ntargs);
InstId kir_kernel_wrap_instance(Compiler *c, KirProgram *kp, DeclId fn, const TypeId *targs, uint32_t ntargs);

/* A new instance of another kind than KI_FN: a function literal in fn
 * (KirBody.closure), compare glue, a field default or a `where` check. */
InstId kir_closure_instance(Compiler *c, KirProgram *kp, KirInstKind kind, DeclId fn, NodeId lit, uint32_t aux);

/* The closure that is literal `number` of the declaration of instance
 * parent, made on first use: by lowering its literal (lit), or by a
 * specialization calling it (lit 0, its type fty). */
/* The numbers of closures whose literal has none in its declaration
 * (fn_lit_number), counted per parent from here. */
#define LIT_UNNUMBERED 0x80000000u
InstId kir_closure_ref(Compiler *c, KirProgram *kp, DeclId fn, NodeId lit, InstId parent, uint32_t number,
                       TypeId fty);

/* Whether rvalue rv reads its `place`. */
bool kir_rvalue_has_place(const KirRvalue *rv);

/* The alignment of type t in bytes (1 when it has no layout). */
uint64_t kir_type_align(Compiler *c, TypeId t);

/* The alignment that the address of place p in body b is known to have:
 * that of its type, unless a field of a `@packed` struct on its path
 * places it lower. Lowering refuses references to such places and C
 * emission copies them before passing them by pointer (DESIGN.md 6). */
uint64_t kir_place_align(Compiler *c, const KirBody *b, KirPlace p);

/* ---- Building ------------------------------------------------------------ */

KirBody *kir_body_new(Compiler *c, InstId inst, DeclId fn, TypeId ret);
/* The arena the vectors of KIR bodies grow in (Compiler.kir_arena). */
#define KIR_AR(c) ((c)->kir_arena ? (c)->kir_arena : &(c)->arena)
/* Copies the vectors of b into `to` at their final sizes, so that the
 * arena they were built in can be released (DESIGN.md 4.18). */
void kir_body_compact(KirBody *b, Arena *to);
LocalId kir_local(Compiler *c, KirBody *b, TypeId type, Sym name, Span span, bool user);
BlockId kir_block(Compiler *c, KirBody *b);
KirPlace kir_place_local(const KirBody *b, LocalId l);
/* A place with one more projection (copies the projection list). */
KirPlace kir_place_project(Compiler *c, KirBody *b, KirPlace base, KirProj p, TypeId type);
KirOperand kir_copy(KirPlace p);
KirOperand kir_move(KirPlace p);
KirOperand kir_const(Compiler *c, KirBody *b, TypeId type, ConstValue v);
/* Appends operands to the body's operand array; returns the first index. */
uint32_t kir_operands(Compiler *c, KirBody *b, const KirOperand *ops, uint32_t n);
void kir_push(Compiler *c, KirBody *b, BlockId bb, KirStmt s);
void kir_terminate(KirBody *b, BlockId bb, KirTerm t);

/* ---- Analyses (DESIGN.md 5.3) --------------------------------------------- */

/* Definite assignment of user locals (4.1), missing return (4.2) and
 * `catch` handlers that complete (9.4): reports `use-before-assign`,
 * `missing-return` and `catch-handler-completes`. Run on every body before
 * code generation. */
void kir_check_body(Compiler *c, KirBody *b);

/* Assigns a value straight to the place a temporary holding it is moved
 * to, removing the move (kir.c); on checked code, before code generation. */
void kir_forward_moves(Compiler *c, KirBody *b, Arena *scratch);

/* The control-flow graph of a body, in arena a: the successors of block bb
 * are succ[soff[bb] .. soff[bb + 1]], its predecessors pred[poff[bb] ..
 * poff[bb + 1]] (an edge per successor, so repeated targets repeat), and
 * order[0 .. nr] are the blocks reachable from the entry, in reverse
 * postorder. */
typedef struct KirCfg {
    uint32_t *soff, *succ;
    uint32_t *poff, *pred;
    BlockId *order;
    uint32_t nr;
    bool *reach;
} KirCfg;

void kir_cfg(const KirBody *b, Arena *a, KirCfg *g);

/* ---- Debugging -------------------------------------------------------------- */

/* Writes the body in a readable MIR-like form (`bhopc check --dump-kir`).
 * Not part of any contract. */
void kir_dump(Compiler *c, const KirBody *b, FILE *out);

/* Shared-reference tracing for once roots and counted object descriptors. */
typedef enum { KTRACE_VALUE, KTRACE_LIST, KTRACE_TASK, KTRACE_MAP } KirTraceContainer;
typedef struct {
    Compiler *c;
    const KirProgram *kp;
    uint8_t *state;
    bool recursive;
} KirTraceQuery;
KirTraceContainer kir_trace_container(Compiler *c, TypeId t);
bool kir_trace_needed(KirTraceQuery *query, uint32_t drop_id);

/* Verifies workgroup uniformity (12.5) on kernel KIR bodies using CFG
 * post-dominators and inter-procedural dataflow summaries. */
void kir_check_uniformity(Compiler *c, KirProgram *kp);

#endif
