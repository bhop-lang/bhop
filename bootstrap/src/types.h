/* Types (spec chapter 3), interned in one store per compilation.
 *
 * A type is a 32-bit TypeId. Structurally equal types have equal ids, so
 * type identity (3.10) is integer comparison. Named types (structs, enums,
 * unions, distinct types) are nominal: one id per declaration (and, from
 * milestone 4, per list of type arguments). Aliases have no id of their own:
 * an alias resolves to the type it names.
 *
 * The primitive types have fixed ids equal to their kind, so `TY_I32` is
 * both a TypeKind and the TypeId of `i32`. Id 0 (TY_NONE) means "no type".
 * TY_ERROR is the type of an expression whose checking failed; every check
 * accepts it silently, so that one error is reported once.
 *
 * Inference variables (TY_VAR) are interned like other types, by number.
 * What a variable stands for is not stored here: the checker keeps a
 * substitution per function body and resolves every type through it before
 * the body is lowered, so no TY_VAR survives checking. */
#ifndef BHOPC_TYPES_H
#define BHOPC_TYPES_H

#include "compiler.h"

typedef uint32_t TypeId;

/* Leaf kinds come first: their TypeId equals the kind. The comment gives
 * the meaning of the fields of a Type of that kind. */
#define TYPE_KINDS(X)                                                        \
    X(NONE)             /* id 0: no type */                                  \
    X(ERROR)            /* the type of an expression that failed to check */ \
    X(VOID) X(NEVER) X(BOOL) X(CHAR)                                         \
    X(I8) X(I16) X(I32) X(I64) X(I128) X(ISIZE)                              \
    X(U8) X(U16) X(U32) X(U64) X(U128) X(USIZE)                              \
    X(F16) X(BF16) X(F32) X(F64)                                             \
    X(STR) X(CSTR)                                                           \
    X(FORMATTER)        /* the predeclared `Formatter` (std.md 5.3) */       \
    X(ANYERROR)         /* the predeclared `Error` (9.5) */                  \
    X(UNTYPED_INT)      /* an untyped integer constant (2.7), such as the   \
                           declared type of `const K = 1;` */               \
    X(UNTYPED_FLOAT)    /* an untyped floating-point constant */            \
    X(CVOID)            /* C's `void` as a pointer target, `c_void` (13.2): \
                           opaque, only ever the target of a raw pointer */ \
    /* ---- Constructed kinds (not leaves) ---- */                           \
    X(ARRAY)            /* [n]a */                                           \
    X(SLICE)            /* []a, []mut a (flags TYF_MUT) */                   \
    X(VIEW)             /* [rank N]a: n the rank, at least 2 (flags    \
                           TYF_MUT; 3.6) */                                 \
    X(BORROW)           /* &a, &mut a (flags TYF_MUT) */                     \
    X(OPTIONAL)         /* ?a */                                             \
    X(ERRUNION)         /* a ! n: a the value type, n the error type (9.1) */\
    X(TUPLE)            /* list: the element types (two or more) */          \
    X(BUF)              /* builtin.Buf[a]: a raw pointer to a's, only in std \
                           (DESIGN.md 5.6) */                               \
    X(RANGE)            /* Range[a] (5.13) */                                \
    X(VECTOR)           /* vec[a, n] (3.3) */                                \
    X(MATRIX)           /* mat[a, R, C]: n = R | C << 8 (3.3) */             \
    X(TILE)             /* tile[a, M, N]: n = M | N << 8 (12.5) */           \
    X(COMPLEX)          /* complex[a] (3.3) */                               \
    X(DYN)              /* dyn I, dyn mut I (flags TYF_MUT): a: the        \
                           interface, a TY_IFACE (8.6) */                    \
    X(FN)               /* fn(...) R; list: R, then (param type, ParamMode) \
                           pairs; flags TYF_PURE for `pure fn` */          \
    X(SHARED)           /* shared a (3.5, 7.7): a the target, a TY_DYN for \
                           `shared dyn I`, a TY_FN for `shared fn` */      \
    X(STRUCT)           /* a: DeclId; list: type arguments (milestone 4) */ \
    X(ENUM)             /* a: DeclId; list: type arguments */                \
    X(UNION)            /* a: DeclId */                                      \
    X(DISTINCT)         /* a: DeclId */                                      \
    X(PAYLOAD)          /* the payload struct of an enum variant, as bound  \
                           by a pattern `V(p)` (6.6): a: the enum's DeclId, \
                           n: the variant index */                           \
    X(PARAM)            /* a type or constant parameter (8.2): a: the       \
                           DeclId that declares it, n: its index there */   \
    X(IFACE)            /* an interface used as a constraint (8.1): a: the  \
                           interface's DeclId, or 0 with flags TYF_PRED and \
                           n a PredIface; list: its type arguments */       \
    X(CONSTARG)         /* the argument of a constant parameter: a: its     \
                           integer type, n: the value's two's complement */ \
    X(TARGS)            /* list: the type arguments of an instantiation */  \
    X(VAR)              /* a: inference variable number, per body */      \
    X(CLOSARG)          /* a closure argument of a kernel specialization   \
                           (12.2; DESIGN.md 7.11): a: the kernel function  \
                           named as a value (n CLOSARG_FN), or the         \
                           declaration a function literal is written in,   \
                           n its number there (0: the body of a decorated  \
                           function); list: the arguments of the instance  \
                           the literal is written in. Not a component. */\
    X(CEXPR)            /* a count computed from constant parameters    \
                           (8.2, count.c), in normal form: a: its form    \
                           (CX_*) | its integer type << 8. CX_SUM: n the  \
                           constant term, list the monomials; CX_MONO: n  \
                           the coefficient (both int64), list the atoms;  \
                           CX_OP: n the operation, list its operands. A   \
                           TYF_PLEN length; once closed it folds to a     \
                           CONSTARG (cexpr_fold). Not a component. */     \
    X(PTR)              /* *a, *const a (flags TYF_CONST): a raw pointer    \
                           (3.8), plain */                                  \
    X(EXTFN)            /* extern fn(...) R (3.7, 13.2): a C function       \
                           pointer, plain; list as for FN, every mode      \
                           PM_BORROW */                                      \
    X(ONCE_FN)          /* owned, consuming closure; a: function signature */

typedef enum TypeKind {
#define X(name) TY_##name,
    TYPE_KINDS(X)
#undef X
    TY_KIND_COUNT
} TypeKind;

#define TY_FIRST_CONSTRUCTED TY_ARRAY

enum {
    TYF_MUT = 1u << 0,      /* SLICE, BORROW, DYN */
    TYF_PLEN = 1u << 1,     /* ARRAY or VECTOR whose length is a constant
                               parameter (or an inference variable for one),
                               or a CEXPR computed from them: n is that
                               TypeId; MATRIX whose size is: n is the
                               TARGS of its rows and columns */
    TYF_PRED = 1u << 2,     /* IFACE: a predeclared interface */
    TYF_PURE = 1u << 3,     /* FN: a `pure fn` closure type (3.7, 14.1) */
    TYF_BLOCK = 1u << 4,    /* FN: a block type `do(...)` (3.7, 5.15): its
                               result is the `bool` of a call of it */
    TYF_CONST = 1u << 5,    /* PTR: `*const T` */
    TYF_HERMETIC = 1u << 6, /* FN: a `hermetic fn` closure type (3.7, 14.1) */
};

/* How a parameter is passed (4.2). */
typedef enum ParamMode { PM_BORROW, PM_MUT, PM_MOVE, PM_OUT } ParamMode;

typedef struct Type {
    uint8_t kind;
    uint8_t flags;
    uint16_t depth;         /* 3.10, saturating at 65535; 0 for TY_NONE and
                               TY_CONSTARG, which are not components */
    uint32_t a;             /* element or target type, DeclId, or var number */
    uint32_t list;          /* index into TypeStore.lists: a count, then that
                               many u32s; 0 = the empty list */
    bool has_var;           /* mentions an inference variable (TY_VAR) */
    uint16_t parts;         /* its size (3.10), saturating at 65535; 0 where
                               depth is 0 */
    uint64_t n;             /* ARRAY: the length */
} Type;

typedef struct LayoutMemo {
    uint64_t size, align;
    uint8_t state;              /* 0 not known, 1 laid out, 2 too large */
} LayoutMemo;

/* The walks over types memoized with type_memo: 0 not known, 1 false,
 * 2 true, 3 being decided (a cycle, answered conservatively). */
typedef enum TypeMemo {
    TM_ZERO,                                           /* has_zero_value (check.c) */
    TM_GRANTS_MUT,                                     /* type_grants_mut (types.c) */
    TM_C_COMPAT,                                       /* type_c_compatible (types.c) */
    TM_ERR_BOXED,                                      /* type_error_boxed (types.c) */
    TM_PO_BAD,                                         /* type_po_bad (types.c) */
    TM_SCOPED,                                         /* type_is_scoped (types.c) */
    TM_EXCLUSIVE_REF,
    TM_COUNT
} TypeMemo;

typedef struct TypeStore {
    Vec(Type) types;
    Vec(uint32_t) lists;
    uint32_t *slots;        /* intern table: TypeId or 0 */
    uint32_t slot_count;    /* a power of two */
    /* Coinductive kind/authority memo (types.c): keys 2*t and 2*t+1,
     * each with its state and position on the active graph stack. */
    uint8_t *cls_state;
    uint32_t *cls_pos;
    uint32_t cls_cap;
    Vec(TypeId) cls_stack, cls_log;
    Vec(uint8_t) cls_vals;          /* [i]: what cls_stack[i] found of its own */
    /* type_is_open's memo (generics.c): per TypeId, 0 not yet known, 1
     * closed, 2 open. */
    Vec(uint8_t) open_memo;
    /* type_needs_drop's memo (types.c), likewise. Lowering asks, once
     * every declaration is resolved. */
    Vec(uint8_t) drop_memo;
    /* Per-type memos of other walks over types (type_memo, TM_*): one
     * byte per TypeId each. */
    Vec(uint8_t) walk_memo[TM_COUNT];
    /* type_layout's memo (types.c): per TypeId, a layout found, or a size
     * past TYPE_MAX_SIZE. Other failures are not kept: a type may gain a
     * layout once its declaration is resolved. */
    Vec(struct LayoutMemo) layout_memo;
} TypeStore;

/* Creates the store and the primitive types. Called by compiler_init. */
void types_init(Compiler *c);

static inline const Type *type_get(const Compiler *c, TypeId t)
{
    return &c->types->types.items[t];
}
static inline TypeKind type_kind(const Compiler *c, TypeId t)
{
    return (TypeKind)c->types->types.items[t].kind;
}
uint32_t type_list_len(const Compiler *c, TypeId t);
const uint32_t *type_list(const Compiler *c, TypeId t);

/* ---- Constructors (all interned) ---------------------------------------- */

TypeId type_array(Compiler *c, TypeId elem, uint64_t len);
TypeId type_slice(Compiler *c, TypeId elem, bool mut);
TypeId type_slice_min(Compiler *c, TypeId elem, bool mut, uint64_t min_len);
/* An N-dimensional view of rank at least 2 (3.6). */
TypeId type_view(Compiler *c, TypeId elem, uint64_t rank, bool mut);
TypeId type_borrow(Compiler *c, TypeId target, bool mut);
TypeId type_optional(Compiler *c, TypeId elem);
TypeId type_errunion(Compiler *c, TypeId value, TypeId error);
TypeId type_range(Compiler *c, TypeId elem);
TypeId type_buf(Compiler *c, TypeId elem);
/* `*T` or `*const T` (3.8). */
TypeId type_ptr(Compiler *c, TypeId target, bool is_const);
TypeId type_vector(Compiler *c, TypeId elem, uint32_t lanes);
TypeId type_matrix(Compiler *c, TypeId elem, uint32_t rows, uint32_t cols);
TypeId type_tile(Compiler *c, TypeId elem, uint32_t rows, uint32_t cols);
static inline uint32_t type_tile_rows(const Compiler *c, TypeId t) { return (uint32_t)(type_get(c, t)->n & 0xffu); }
static inline uint32_t type_tile_cols(const Compiler *c, TypeId t) { return (uint32_t)((type_get(c, t)->n >> 8) & 0xffu); }
TypeId type_complex(Compiler *c, TypeId elem);
/* `dyn I` or `dyn mut I` of interface iface (a TY_IFACE). */
TypeId type_dyn(Compiler *c, TypeId iface, bool mut);
TypeId type_tuple(Compiler *c, const TypeId *elems, uint32_t n);
/* `shared T`, `shared dyn I`, `shared fn` (3.5): target a value type, a
 * TY_DYN or a TY_FN. */
TypeId type_shared(Compiler *c, TypeId target);
TypeId type_once_fn(Compiler *c, TypeId signature);
/* Whether t (a SHARED) is `shared dyn I` or `shared fn ...`: its target is
 * no value type, and is reached without dereferencing. */
bool type_shared_indirect(const Compiler *c, TypeId t);
/* Whether optional type t (?T) keeps T's size, its null the zero address:
 * T is a `shared` handle or a pointer (3.3). */
bool type_opt_niche(const Compiler *c, TypeId t);
TypeId type_fn(Compiler *c, TypeId ret, const TypeId *params, const uint8_t *modes,
               uint32_t n);
/* The block type `do(params)` (3.7, 5.15): a TY_FN with TYF_BLOCK
 * whose result is `bool`. */
TypeId type_block(Compiler *c, const TypeId *params, const uint8_t *modes, uint32_t n);
/* Whether t is a block type. */
bool type_is_block(const Compiler *c, TypeId t);
/* The purity levels of 14.1, each narrowing the one before: a function or
 * closure type that is neither, `hermetic` or `pure`. */
typedef enum Purity { PUR_NONE, PUR_HERMETIC, PUR_PURE } Purity;
/* fn type t with purity p. */
TypeId type_fn_with_purity(Compiler *c, TypeId t, Purity p);
/* The purity of fn type t. */
Purity type_fn_purity(const Compiler *c, TypeId t);
/* `extern fn(params) ret` (13.2). type_fn_ret and type_fn_param read it. */
TypeId type_extfn(Compiler *c, TypeId ret, const TypeId *params, uint32_t n);
/* STRUCT, ENUM, UNION or DISTINCT for a declaration. */
TypeId type_nominal(Compiler *c, TypeKind kind, uint32_t decl);
TypeId type_var(Compiler *c, uint32_t number);
TypeId type_param(Compiler *c, uint32_t owner, uint32_t index);
/* The type with exactly these fields: for the build cache, which
 * rebuilds types it wrote out field by field (incr_unit.c). */
TypeId type_make(Compiler *c, uint8_t kind, uint8_t flags, uint32_t a, uint64_t n, const uint32_t *list,
                 uint32_t len);
/* A type of t's kind and flags with these fields and list. */
TypeId type_rebuild(Compiler *c, TypeId t, TypeId a, uint64_t n, const TypeId *list, uint32_t len);
/* An interface constraint: a user interface (decl), or a predeclared one
 * (decl 0, PredIface pred), with its type arguments. */
TypeId type_iface(Compiler *c, uint32_t decl, uint32_t pred, const TypeId *args, uint32_t n);
TypeId type_constarg(Compiler *c, TypeId int_type, uint64_t bits);
/* A closure argument (TY_CLOSARG): kernel function `decl` with n
 * CLOSARG_FN, or literal n of declaration `decl` in the instance with
 * arguments args. */
#define CLOSARG_FN UINT64_MAX
TypeId type_closarg(Compiler *c, uint32_t decl, uint64_t n, const TypeId *args, uint32_t nargs);
/* The forms of a TY_CEXPR. A sum has two monomials or more, or one and a
 * constant term other than 0; a monomial has a coefficient other than 1,
 * or two atoms or more. The monomials of a sum and the atoms of a monomial are in
 * the order of count.c, and an atom is a parameter, a variable or a
 * CX_OP: the operation n (a BinaryOp, CX_UNARY | a UnaryOp, or CX_CAST |
 * the operand's type << 32) of its operands, which are counts. */
enum { CX_SUM = 1, CX_MONO, CX_OP };
#define CX_UNARY 0x100u
#define CX_CAST 0x200u
/* A TY_CEXPR as it is given, not normalized (cx_type does that). */
TypeId type_cexpr(Compiler *c, uint32_t form, TypeId ty, uint64_t n, const TypeId *list, uint32_t len);
TypeId type_targs(Compiler *c, const TypeId *args, uint32_t n);
/* [len]elem where len is a PARAM, VAR or CONSTARG type; a CONSTARG gives
 * the ordinary array type. */
TypeId type_array_plen(Compiler *c, TypeId elem, TypeId len);
/* `vec[T, N]` with N a constant parameter or a variable (TYF_PLEN); a
 * plain vector type once len is a constant. */
TypeId type_vector_plen(Compiler *c, TypeId elem, TypeId len);
/* `mat[T, R, C]` with R or C a count of constant parameters (TYF_PLEN);
 * a plain matrix type once both are constants, counting one outside 2
 * to 4 in c->lane_errors. */
TypeId type_matrix_plen(Compiler *c, TypeId elem, TypeId rows, TypeId cols);
/* Vector type t with lane type elem, keeping its lane count. */
TypeId type_vector_like(Compiler *c, TypeId t, TypeId elem);
TypeId type_payload(Compiler *c, uint32_t enum_decl, uint32_t variant);

/* ---- Element access ------------------------------------------------------ */

/* ARRAY, SLICE, VIEW, BORROW, OPTIONAL, RANGE, VECTOR, MATRIX, COMPLEX, DYN: the
 * element or target type. ERRUNION: the value type. */
static inline TypeId type_elem(const Compiler *c, TypeId t) { return type_get(c, t)->a; }
/* ERRUNION: the error type. */
static inline TypeId type_err(const Compiler *c, TypeId t) { return (TypeId)type_get(c, t)->n; }
static inline uint32_t type_decl(const Compiler *c, TypeId t) { return type_get(c, t)->a; }
TypeId type_fn_ret(const Compiler *c, TypeId fn);
uint32_t type_fn_param_count(const Compiler *c, TypeId fn);
TypeId type_fn_param(const Compiler *c, TypeId fn, uint32_t i);
ParamMode type_fn_param_mode(const Compiler *c, TypeId fn, uint32_t i);

/* ---- Classification ------------------------------------------------------ */

bool type_is_integer(TypeId t);         /* i8 .. usize (not char, not bool) */
bool type_is_signed(TypeId t);          /* signed integer */
bool type_is_float(TypeId t);           /* f16 bf16 f32 f64 */
static inline bool type_is_numeric(TypeId t) { return type_is_integer(t) || type_is_float(t); }
static inline bool type_is_untyped(TypeId t) { return t == TY_UNTYPED_INT || t == TY_UNTYPED_FLOAT; }
/* Bit width of an integer or float type (isize and usize are 64). */
uint32_t type_bits(TypeId t);
/* A distinct type's underlying type, through any number of levels; any
 * other type is returned unchanged. */
TypeId type_underlying(const Compiler *c, TypeId t);
/* The type whose operators t has (3.3): a distinct type over a type that
 * is not distinct has its underlying type's; a distinct type over another
 * distinct type has none, and is returned itself, as any other type is. */
TypeId type_op_underlying(const Compiler *c, TypeId t);
/* An enum that declares an integer type (3.3): its underlying integer
 * type; otherwise 0. */
TypeId type_c_enum_int(const Compiler *c, TypeId t);

/* The kinds of 3.1. Milestone 2 has plain and second-class types only. */
/* Ordered so that a compound type takes the maximum over its parts: an
 * owned part makes a managed type owned (7.1). */
typedef enum TypeClass { TC_PLAIN, TC_MANAGED, TC_OWNED, TC_SECOND_CLASS } TypeClass;
/* The `drop` method of a struct or enum type (7.4), or 0. */
uint32_t type_drop(const Compiler *c, TypeId t);
TypeClass type_class(const Compiler *c, TypeId t);
/* Whether t is sendable (3.1): it contains no `dyn I` or
 * closure, directly or behind a borrow. Plain and owned types are. */
bool type_sendable(const Compiler *c, TypeId t);
/* Whether a value of type t needs destruction: a `drop` method, or an
 * `Error`, somewhere in it (7.4), whatever its class. */
bool type_needs_drop(const Compiler *c, TypeId t);
/* The memo byte of walk w for type t (TypeStore.walk_memo); valid until
 * the next call. */
uint8_t *type_memo(const Compiler *c, TypeMemo w, TypeId t);
/* Whether the type is a reference `&T`/`&mut T`, or holds one at its top
 * level through optionals and tuples (`?&T`, `(&T, u8)`): what a
 * declared parameter type may not be (4.2, `reference-parameter`). */
bool type_top_ref(const Compiler *c, TypeId t);
/* A mutable view is `&mut T`, `[]mut T`, a mutable N-dimensional view or
 * `dyn mut I` (3.6). */
bool type_is_mut_view(const Compiler *c, TypeId t);
/* Whether t grants mutable access (3.6): it is a mutable view, or an
 * optional, error union or tuple with one at its top level, the only
 * places one may be. Decides where `mut e` is required. Not through a
 * read-only reference: a closure's environment `&(&mut T, ...)` grants
 * none. */
bool type_grants_mut(const Compiler *c, TypeId t);
bool type_c_compatible(const Compiler *c, TypeId t);
/* Parameter-only types (3.6): a slice, an N-dimensional view, `dyn I`,
 * a `fn` type and `Scope`. type_is_param_only: t is one
 * itself. type_po_bad(t, param): t places one where 3.6 allows none:
 * anywhere but as the whole type of a parameter (param), of a parameter of
 * a function type, or as the target of `shared` for `shared fn` and
 * `shared dyn I`. Memoized per type. */
bool type_is_param_only(const Compiler *c, TypeId t);
bool type_po_bad(const Compiler *c, TypeId t, bool param);
/* Scoped types (3.1, 7.10): lexical references `&T`/`&mut T`, `scoped` type
 * parameters, and any composite type that transitively contains one. */
bool type_is_scoped(const Compiler *c, TypeId t);
bool type_has_exclusive_ref(const Compiler *c, TypeId t);
bool type_is_scoped_param(const Compiler *c, TypeId t);
bool type_has_scoped_param(const Compiler *c, TypeId t);

/* The largest alignment of a vector type: 3.3 caps it at "a target
 * maximum", fixed here for every target (DESIGN.md 3.4). */
#define TYPE_MAX_VECTOR_ALIGN 64

/* ---- Layout (3.3) ----------------------------------------------------------
 * BunnyHopper's own layout, computed by the compiler: it decides `sizeof` and
 * `alignof`, which are constant expressions, so it cannot be left to the C
 * compiler. Generated C must agree with it (cgen.c asserts this with
 * _Static_assert). Returns false for a type with no layout (ERROR, VAR,
 * untyped, a struct that contains itself). */
bool type_layout(Compiler *c, TypeId t, uint64_t *size, uint64_t *align);

/* Concrete byte-offset layout queries matching `type_layout` and C ABI. */
bool type_struct_field_offset(Compiler *c, TypeId t, uint32_t field_idx,
                              uint64_t *offset, TypeId *field_type);
bool type_tuple_elem_offset(Compiler *c, TypeId t, uint32_t elem_idx,
                            uint64_t *offset, TypeId *elem_type);
enum { TYPE_RANGE_FIELDS = 8 };
bool type_range_field_offset(Compiler *c, TypeId t, uint32_t field_idx,
                             uint64_t *offset, TypeId *field_type);
bool type_enum_layout(Compiler *c, TypeId t, TypeId *tag_type, uint64_t *payload_offset);
bool type_variant_field_offset(Compiler *c, TypeId t, uint32_t var_idx, uint32_t field_idx,
                               uint64_t *offset, TypeId *field_type);
bool type_opt_layout(Compiler *c, TypeId t, uint64_t *val_offset);
bool type_err_layout(Compiler *c, TypeId t, uint64_t *payload_offset);

/* The largest size of a type, in bytes: 2^47, the user address space of
 * x86-64 and AArch64 Linux, bhopc's maximum object size. A larger type is
 * `type-too-large` (5.9). type_layout fails on it, and type_too_large
 * tells this failure from a type with no layout. */
#define TYPE_MAX_SIZE ((uint64_t)1 << 47)
bool type_too_large(Compiler *c, TypeId t);

/* Whether an error union holds an error of type e out of line (spec 9.1,
 * DESIGN.md 5.6): as a pointer to an immutable, counted block, so that
 * the size of e does not make the success path dearer. So it is when e is
 * sendable but not plain, is not `Error` (already a reference), and is
 * larger than a `str` (TYPE_ERR_INLINE_MAX bytes). Memoized once e has a
 * layout. */
#define TYPE_ERR_INLINE_MAX 24
bool type_error_boxed(Compiler *c, TypeId e);

/* ---- Printing ------------------------------------------------------------ */

/* Writes the type as the user would write it, for diagnostics. Returns
 * an arena string. */
/* The depth of a type (3.10); deeper than TYPE_MAX_DEPTH is `type-too-deep`. */
enum { TYPE_MAX_DEPTH = 64 };
static inline uint32_t type_depth(const Compiler *c, TypeId t) { return type_get(c, t)->depth; }
/* The size of a type (3.10), its parts; larger than TYPE_MAX_PARTS is
 * `type-too-complex`. */
enum { TYPE_MAX_PARTS = 4096 };
static inline uint32_t type_parts(const Compiler *c, TypeId t) { return type_get(c, t)->parts; }
/* Whether t mentions an inference variable, bound or not. */
static inline bool type_mentions_var(const Compiler *c, TypeId t) { return type_get(c, t)->has_var; }

const char *type_name(Compiler *c, TypeId t);
/* As type_name, for diagnostics: an inference variable inside the type,
 * which the user never wrote, prints as `_` (`[2]_`). */
const char *type_display_name(Compiler *c, TypeId t);
/* The canonical spelling of the build log's `args` (test-contract 7.2):
 * aliases replaced, `vec` and `mat` in the long form, a declared type
 * prefixed with its module and `:` unless it is the root module's or
 * predeclared. */
const char *type_canon_name(Compiler *c, TypeId t);
/* The spelling of t in symbols (cname.h, cn_type_sym). */
const char *type_sym_name(Compiler *c, TypeId t, bool *ambiguous);
/* The canonical form, with `? ?T` for a nested optional as in source and
 * an error union under a prefix in parentheses, `[3](i32 ! E)`: the types
 * of `--dump-types=json` (check_dump.c, DESIGN.md 4.19). */
const char *type_dump_name(Compiler *c, TypeId t);

#endif
