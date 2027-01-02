/* The type checker: function bodies, constant initializers, field defaults
 * and enum values (spec chapters 3-6 and 12 for milestone 2). See
 * bootstrap/DESIGN.md section 4.
 *
 * Input: a Program after program_collect and program_resolve, so every
 * signature, field and declared type is a TypeId. Output: for each function
 * body, a CheckedBody of side tables indexed by NodeId, which the lowering
 * pass (lower.h) reads together with the AST. The AST itself is never
 * modified.
 *
 * Contract with the lowering pass:
 *   - every expression node of a checked body has its final type in
 *     `node_type` (no TY_VAR, no untyped type: untyped constants have been
 *     given their type from context or defaulted to i64 / f64);
 *   - `node_coerce` is nonzero where the value must be converted implicitly
 *     to another type before use (T to ?T, [N]T to []T, &mut T to &T, ...);
 *   - names, members and calls are resolved in `node_res`;
 *   - every constant expression (5.9) has its value in `node_const`, and the
 *     lowering pass emits that value instead of the expression.
 * Lowering assumes a body without errors: it is never run on a program for
 * which the checker reported any. */
#ifndef BHOPC_CHECK_H
#define BHOPC_CHECK_H

#include "program.h"

/* What a NAME, MEMBER, CALL callee or pattern path refers to. */
typedef enum ResKind {
    RES_NONE,
    RES_LOCAL,              /* id: index into CheckedBody.locals */
    RES_DECL,               /* id: DeclId (function, const, module let/var) */
    RES_MODULE,             /* id: ModuleId; only as the base of a MEMBER */
    RES_TYPE,               /* id: TypeId; a type used as a value base: `E.A` */
    RES_BUILTIN,            /* id: Builtin */
    RES_FIELD,              /* MEMBER: id is the field index of the base's struct */
    RES_VARIANT,            /* id: variant index; MEMBER, DOT_NAME, pattern */
    RES_METHOD,             /* MEMBER as a callee: id is the method's DeclId */
    RES_TUPLE_FIELD,        /* TUPLE_INDEX: id is the element index */
    RES_BUILTIN_METHOD,     /* MEMBER as a callee: id is a BuiltinMethod */
    RES_CLOSURE,            /* FN_LIT: id indexes CheckedBody.closures */
    RES_SWIZZLE,            /* MEMBER of a vector: id letters (1 to 4), lane i in
                               bits 2i..2i+1 of aux; or of a complex number:
                               id 1, aux 0 (re) or 1 (im) */
    RES_CONSTRAINT_METHOD, /* static constraint call: id interface method, aux type arguments */
    RES_DYN_METHOD,         /* MEMBER as a callee: a method called through a
                               `dyn I` receiver (8.6), by name */
} ResKind;

/* The built-in methods of milestone 2 (5.7, 5.13). */
/* BM_EQ, BM_CMP, BM_CLONE: the methods of `Eq`, `Ord` and `Clone` on an
 * integer, `char` or `bool` (8.5). BM_FORMAT: `format` of a type whose
 * formatting is built in (std.md 5). BM_FMT_WRITE, BM_FMT_PRINT: the
 * methods of `Formatter` (std.md 5.3); BM_FMT_SPEC, `f.spec()`, calls
 * `formatter_spec` of std/fmt. */
typedef enum BuiltinMethod { BM_NONE, BM_LEN, BM_REV, BM_STEP, BM_CONTAINS, BM_EQ, BM_CMP, BM_CLONE,
                             BM_FORMAT, BM_FMT_WRITE, BM_FMT_PRINT, BM_FMT_SPEC, BM_SPLIT_AT, BM_STR_BYTES, BM_SLICE_BYTES,
                             /* N-dimensional views (3.6) */
                             BM_RESHAPE, BM_RESHAPE_COL, BM_STRIDED, BM_EXTENT, BM_STRIDE,
                             BM_IS_CONTIGUOUS, BM_ROWS, BM_COLS, BM_TRANSPOSE, BM_SPLIT_ROWS,
                             BM_SPLIT_COLS,
                             BM_RANGE_NEXT, /* `r.next()` of a range (5.13) */
                             BM_RANGE_START, BM_RANGE_END, BM_RANGE_INCLUSIVE, /* the range as written (5.13) */
                             BM_ERROR_IS, /* `e.holds[E]()` of an `Error` (9.5): the
                                            MEMBER's aux is E */
                             BM_HASH, /* `x.hash(mut h)` of an array or tuple (8.5) */
                             BM_PTR, /* `xs.ptr()`, `s.ptr()` (13.1): a raw pointer */
                             BM_TO_ARRAY, /* `s.to_array[N]()` of a slice or List (5.7) */
                             BM_VEC_STORE, /* `v.store(mut s, at)` of a vector (3.3) */
                             /* the bit methods of an integer (3.2) */
                             BM_COUNT_ONES, BM_LEADING_ZEROS, BM_TRAILING_ZEROS, BM_ROTATE_LEFT,
                             BM_ROTATE_RIGHT, BM_SWAP_BYTES,
                             /* cooperative matrix tile methods (12.5) */
                             BM_TILE_STORE, BM_TILE_STORE_BOUNDS,
                             BM_TILE_ROW_MAX, BM_TILE_ROW_SUM,
                             BM_TILE_SCALE, BM_TILE_SUB_ROWS, BM_TILE_MUL_ROWS,
                             BM_TILE_EXP, BM_TILE_MASK_CAUSAL, BM_TILE_CAST_F32, BM_TILE_MUL_COLS, BM_TILE_MUL_ROWS_SLICE, BM_TILE_MUL_COLS_SLICE, BM_TILE_ADD, BM_TILE_CAST_F16 } BuiltinMethod;

typedef struct Res {
    uint8_t kind;           /* ResKind */
    uint32_t id;
    /* Patterns (PAT_PATH, PAT_DOT): the local the pattern binds, plus
     * one; 0 when it binds nothing. */
    uint32_t aux;
} Res;

/* A SPAWN node's Res (11.2): RES_LOCAL of the local holding the target
 * scope's handle, with these flags in aux. A SCOPE node's Res is
 * RES_LOCAL of its handle; a SELECT_ARM's has aux SEL_* and id its
 * binding's local plus one, or 0. */
enum {
    SPF_FRAME = 1u << 0,        /* the target is a `scope` block of this body:
                                   locals after its handle are inside it */
    SPF_MOVED = 1u << 1,        /* every argument must be moved or copied:
                                   the target is a parameter scope */
    SPF_PINNED = 1u << 3,
    SPF_FAIL_FAST = 1u << 4,
    SPF_LIT = 1u << 5,          /* in a function literal, into a scope of an
                                   enclosing body: the literal copies the
                                   handle, and the body that declares the
                                   scope holds the loans (ClosureInfo.spawns) */
    SPF_LEND = 1u << 6,         /* not a spawn: the loans of a function literal's
                                   spawns (SPF_LIT), stored into the handle of a
                                   scope of this body when the literal is
                                   formed (lower.c, lend_literal_spawns); the
                                   rvalue's aux is the handle's local plus one */
};
enum { SEL_OP, SEL_DEFAULT, SEL_CANCELLED };

/* The value of a constant expression (5.9). Integers are exact up to the
 * u128 and i128 ranges, which hold every typed value; untyped
 * intermediates beyond them are the checker's business (it uses exact
 * arithmetic for them and stores only final, typed values here). */
typedef enum ConstKind { CV_NONE, CV_INT, CV_FLOAT, CV_BOOL, CV_CHAR, CV_STR,
                         CV_AGGREGATE, CV_CFN } ConstKind;

typedef struct ConstValue {
    uint8_t kind;           /* ConstKind */
    bool neg;               /* CV_INT: the value is -mag */
    unsigned __int128 mag;  /* CV_INT magnitude; CV_BOOL, CV_CHAR: the value;
                               CV_CFN: the imported DeclId; CV_AGGREGATE of an enum: the variant index */
    double f;               /* CV_FLOAT, already rounded to its type (f32 values
                               are exactly representable as double) */
    Sym str;                /* CV_STR: the decoded bytes, interned */
    /* CV_AGGREGATE: the members of an array, tuple, struct (in declaration
     * order) or enum variant payload. No members means the zero value. A
     * C-style enum constant is a CV_INT of its declared value. */
    const struct ConstValue *elems;
    uint32_t nelems;
} ConstValue;

/* How a local holds its value. */
typedef enum LocalKind {
    LK_VALUE,               /* an ordinary local or by-value parameter */
    LK_MUT_PARAM,           /* a `mut` parameter: a pointer to the caller's place */
    LK_ELEM_REF,            /* `for (mut x in e)`: a pointer to the element */
    LK_ELEM_VIEW,           /* `for (x in e)` over a sequence: a read-only
                               pointer to the element, which x is (6.5) */
    LK_PAYLOAD,             /* a pattern binding of a variant's payload: an alias
                               of the matched value, read through
                               KP_VARIANT_FIELD; its type is TY_PAYLOAD */
    LK_CONST,               /* a local `const`: every use is a constant */
} LocalKind;

typedef struct LocalInfo {
    Sym name;               /* 0 for a temporary the checker introduced */
    TypeId type;
    NodeId node;            /* BIND_NAME, PARAM, FOR_VAR or pattern node; for
                               a `catch` or `errdefer` binding, the CATCH or
                               ERRDEFER node */
    uint8_t kind;           /* LocalKind */
    bool mutable_;          /* `var`, a `mut` parameter, a `for (mut x ...)` */
    bool is_workgroup;      /* `@workgroup var` inside a `kernel fn` (12.5) */
    bool loan_input;        /* every retained edge originates in a borrowed input */
    bool lexical_ref;       /* explicit local handle, not a parameter borrow */
    bool is_param;
    bool is_out_param;      /* `out` placement parameter (7.2) */
    bool of_borrowed;       /* a pattern binding of a place that cannot be
                               moved from: a borrowed parameter, an object
                               reached through a reference, or such a
                               binding (7.2) */
    uint32_t param_index;   /* is_param: index among the fn's parameters */
    bool loop_lent;         /* a name of a borrowing loop that stands for its
                               element, or a part of it, in place (6.5) */
    NodeId lent_by;         /* loop_lent, and the loop's operand can be moved:
                               the FOR node, which move-out-of-place suggests
                               rewriting to consume (6.5) */
    NodeId type_node;       /* a binding of one name with a written type: that
                               type's node, whose loan clauses a call through
                               a `fn` value read from it takes (7.5), or 0 */
} LocalInfo;

/* Whether local li is a name of a borrowing loop that stands for its
 * element, or a part of it, in place (6.5): moving it out is
 * `move-out-of-place`, whatever its type. */
static inline bool loop_elem_local(const LocalInfo *li)
{
    return li->loop_lent;
}

/* The hint of move-out-of-place for a move out of a name of the
 * borrowing loop for_node (6.5), whose operand can be moved: the loop
 * written to consume it, as "; `for (x in move xs)` consumes `xs`" in an
 * arena string; "" when for_node is 0. */
const char *for_move_hint(Compiler *c, const Ast *ast, NodeId for_node);

/* A `fn` function literal (5.11) of a body. Its parameters are the locals
 * first_local .. first_local + nparams - 1, and every local it declares is
 * at least first_local. `captures` lists the enclosing body's locals it
 * uses (also through a nested literal), each borrowed by the closure:
 * lowering passes their places in the environment. The FN_LIT node's
 * node_res is RES_CLOSURE with this entry's index. */
typedef struct ClosureInfo {
    NodeId lit;
    uint32_t first_local;
    uint32_t nparams;
    Vec(uint32_t) captures;
    Vec(uint32_t) capture_at;   /* per capture: the node of its first use */
    U32Map captured;            /* local + 1 -> 1, for each capture */
    bool once;                 /* invocation consumes the captured environment */
    bool managed;               /* a `shared fn` literal (5.11): it copies or
                                   moves its captures into an object */
    bool block;                 /* a block (5.15): a block argument, `lit` its
                                   BLOCK_ARG node, or the body of a `for` over
                                   a declared type (6.5), `lit` the FOR node.
                                   Its jumps and `return` act in the enclosing
                                   function; its captures are its places */
    bool parallel;              /* a `parallel` statement body (11.6): `lit` is
                                   the PARALLEL node; captures are read-only
                                   and chunk bindings are disjoint `[]mut T` */
    Vec(NodeId) spawns;         /* the SPF_LIT spawns of a `scope` block outside
                                   the literal, in it or in literals nested in
                                   it (11.2: Spawning from a function literal) */
} ClosureInfo;

/* The result of checking one function body. Side tables have one entry per
 * node of the file's AST (they are indexed by NodeId). They are shared by
 * all bodies of a file, so entries for nodes outside the body belong to
 * other bodies (or to module-level constants) and must not be read. */
/* In CheckedBody.node_flags. */
/* A node of a constant expression (5.9). Its value is in node_const,
 * except where an enclosing constant holds it, and in a generic
 * declaration where each instantiation fixes it: `sizeof(T)`, a constant
 * parameter `N`, `T.MAX`, what is computed from them, and an untyped
 * operand that takes its type from one (`1` in `N - 1`). */
#define NODE_CONST (1u << 0)
/* FOR nodes: `for (mut x in e)` through `at_mut` and `len` (6.5 rule 4),
 * or `for (x in e)` through `at` and `len` over an Index[T] + Len type
 * with no `iter` that is not an iterator (rule 3, `iter.by_index`):
 * node_res of the loop is `at_mut` or `at`, of its body `len`. */
#define NODE_INDEX_LOOP (1u << 9)
/* FOR nodes: `for ((k, mut v) in m)` over a Map's entries in place (6.5
 * rule 5). */
#define NODE_MAP_LOOP (1u << 10)

/* Nodes inside the operand of `try` whose error union is unwrapped (9.3):
 * their node_type is the success type, the type their context sees, and
 * their record in CheckedBody.unwraps has the node's own type. Lowering
 * evaluates the node to that union, then returns on an error, converted
 * per layer, as `try` defines. */
#define NODE_UNWRAP (1u << 11)
/* Nodes of a `&T`, `&mut T` or `ref T` value that is used through the
 * reference (7.3, 3.5): node_coerce converts from its target, reached by
 * a dereference (two through a `&ref T` whose node_coerce is not a `ref`),
 * not from the reference itself. Set by the checker where it decides the
 * dereference (auto_deref, coerce_to); nothing infers it from types. */
#define NODE_DEREF (1u << 12)
/* MATCH_STMT, MATCH_EXPR, an IF_ARM of `if let`: a moving `match` (6.6),
 * which moves its operand and whose bindings own their parts, decided by
 * the checker in one pass (move_frame_close); FOR: a consuming loop that
 * takes its elements out of its operand, `move e` or a temporary (6.5). */
#define NODE_MOVING (1u << 13)
/* FOR nodes: a loop over a declared type, a call of `each`, `each_mut` or
 * `each_move` (node_res of the loop) with the body as a block (6.5 rule
 * 3): node_res of the body is RES_CLOSURE of its block. */
#define NODE_BLOCK_LOOP (1u << 14)
/* Preserve a counted owner across a read loan or a forwarded reference
 * handle across its temporary suspension. */
#define NODE_KEEP_OWNER (1u << 15)
#define UNWRAP_MAX_LAYERS 4

typedef struct Unwrap {
    TypeId raw;                 /* the node's own type: an error union */
    uint32_t layers;            /* nested unions taken apart, 1 to UNWRAP_MAX_LAYERS */
    /* Per layer, outermost first: RES_NONE; propagation preserves the
     * error type. Conversions are explicit expressions. */
    Res conv[UNWRAP_MAX_LAYERS];
} Unwrap;

typedef struct CheckedBody {
    DeclId fn;
    uint32_t file;
    TypeId *node_type;
    TypeId *node_coerce;
    Res *node_res;
    ConstValue *node_const;     /* kind CV_NONE where not a constant */
    uint16_t *node_flags;       /* NODE_INDEX_LOOP, NODE_MAP_LOOP, NODE_UNWRAP, NODE_DEREF */
    Vec(LocalInfo) locals;
    Vec(ClosureInfo) closures;
    /* An instantiation of a generic function (8.2): its type arguments
     * (targs, a TY_TARGS type; ntargs of them in `args`), and its parameter
     * and result types with them substituted (LocalInfo of the parameters,
     * `ret`). 0 for a function that is not generic. */
    TypeId targs;
    const TypeId *args;
    uint32_t ntargs;
    TypeId ret;
    /* The unwraps of `try` (NODE_UNWRAP): node -> index + 1 into unwraps. */
    Vec(Unwrap) unwraps;
    U32Map unwrap_at;
} CheckedBody;

/* The unwrap record of a NODE_UNWRAP node. */
const Unwrap *body_unwrap(const CheckedBody *b, NodeId e);
/* The body of generic function fn as checked on its definition, or NULL
 * (check.c). */
const CheckedBody *generic_body(Compiler *c, DeclId fn);

/* The checked bodies, indexed by DeclId (NULL for declarations that are
 * not functions with bodies, or after errors). Owned by the checker. */
typedef struct CheckResult {
    CheckedBody **bodies;
    uint32_t count;
    /* Module-level constants, `let`s and `var`s: their values, indexed by
     * DeclId (the zero value for a `var` without an initializer). */
    ConstValue *decl_const;
    /* Field defaults, indexed like Program.fields (CV_NONE: no default),
     * for the first nfields fields: those of an instantiation of a generic
     * type, made later, have their generic's (Field.origin). */
    ConstValue *field_default;
    /* Field defaults that are calls (4.4), indexed like field_default:
     * the default checked as a body of its own, called by each literal
     * that leaves the field out. NULL for other fields. */
    CheckedBody **field_call;
    uint32_t nfields;
    /* The instantiations of generic functions used by the program, each
     * checked with its type arguments (8.2). bodies[] holds NULL for a
     * generic function itself. */
    Vec(CheckedBody *) instances;
    /* The bodies of generic functions, checked with their own type
     * parameters: lower_program lowers each once more, for the KIR checks
     * the declaration owes (8.4), and emits nothing from it. */
    Vec(CheckedBody *) generics;
} CheckResult;

/* Whether field fi (an index in Program.fields) has a default that is a
 * call (4.4), evaluated each time a literal leaves the field out. */
bool field_default_is_call(Compiler *c, uint32_t fi);

/* Checks every body, constant, field default and enum value of the
 * program, reporting errors. Requires program_resolve to have run. */
CheckResult *check_program(Compiler *c);

/* Evaluates a constant expression of type usize at module level: the
 * length of an array type `[N]T` in a signature or declaration (3.3), with
 * `slug` NULL, or another usize argument (a `vec` lane count, an `@align`),
 * for which a value that is not a usize constant is reported with `slug`.
 * Reports its own errors. Used by resolve_type when its env has no
 * evaluator. */
bool check_array_length(Compiler *c, uint32_t file, NodeId expr, const char *slug, uint64_t *len);
/* A count `expr`, a constant expression of type usize over the constant
 * parameters of `generic` (8.2), outside a body: checked, and its normal
 * form (count.c) over the parameters, or with `subst` over these
 * arguments. Reports its own errors and returns TY_ERROR after one; a
 * computed count that overflows is TY_ERROR counted in c->count_errors. */
bool infer_specialization_key(Compiler *c, DeclId primary, TypeId signature, TypeId *args);
TypeId check_param_count(Compiler *c, uint32_t file, DeclId generic, const TypeId *subst, NodeId expr);

/* Evaluates the argument of a constant parameter at module level (8.2):
 * a constant expression of integer type `want`, whose value's low 64 bits
 * go to *bits. Reports `non-constant-argument` and its own errors. */
bool check_const_argument(Compiler *c, uint32_t file, NodeId expr, TypeId want, uint64_t *bits);

/* Parses the spelling of an integer literal (2.7): decimal, 0x, 0o, 0b,
 * with `_` separators, or a byte literal b'x'. Returns false if the value
 * does not fit in 128 bits. */
bool parse_int_literal(const char *s, size_t len, bool byte, unsigned __int128 *out);

/* The bytes a string literal denotes (2.7), from its spelling as the
 * lexer validated it: prefixes, raw delimiters and escapes are removed.
 * Returned interned, so it may contain NUL bytes (use sym_len). */
Sym decode_string_literal(Compiler *c, Sym spelling);

/* The zero value of type t (4.1), which has one: also what `take` leaves
 * (7.2). */
ConstValue zero_value(Compiler *c, TypeId t);
/* Whether type t has a zero value (4.1). */
bool has_zero_value(Compiler *c, TypeId t, int depth);

/* `bhopc check --dump-types=json` (check_dump.c; DESIGN.md 4.19):
 * type_dump_init turns the records on before anything is checked, and
 * type_dump_write writes them once the program checked without errors. */
void type_dump_init(Compiler *c);
void type_dump_write(Compiler *c, FILE *out);

bool decl_is_kernel(Compiler *c, DeclId d);

#endif
