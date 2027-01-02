/* The program: its modules, their files and imports, and the module-level
 * declarations (spec chapter 10, 4.4). See bootstrap/DESIGN.md sections 2
 * and 3.
 *
 * Loading (`program_load`) finds the root module, parses its files, follows
 * imports to other modules, and reports import cycles. Declaration
 * collection (`program_collect`) creates a Decl for every module-level
 * declaration and method, and reports duplicates. Signature resolution
 * (`program_resolve`) turns the type expressions of signatures, fields and
 * declared types into TypeIds, and checks `main` and struct recursion.
 * None of these look inside a function body: bodies, constant initializers,
 * field defaults and enum values are the checker's (check.h). */
#ifndef BHOPC_PROGRAM_H
#define BHOPC_PROGRAM_H

#include "ast.h"
#include "hash.h"
#include "types.h"
#include "refinement.h"

/* The purity a function declaration or function type node's flags declare
 * (14.1). */
static inline Purity nf_purity(uint32_t flags)
{
    return flags & NF_PURE ? PUR_PURE : flags & NF_HERMETIC ? PUR_HERMETIC : PUR_NONE;
}

/* The node flag that declares purity p. */
static inline uint32_t purity_nf(Purity p)
{
    return p == PUR_PURE ? NF_PURE : p == PUR_HERMETIC ? NF_HERMETIC : 0;
}

typedef uint32_t ModuleId;
typedef uint32_t DeclId;            /* 0 = none */

/* ---- Modules and files -------------------------------------------------- */

typedef struct Module {
    ModuleId id;
    Sym path;                       /* import path: "geom", "std/io"; 0 for the root */
    const char *dir;                /* directory, as reported in diagnostics */
    Vec(uint32_t) files;            /* SourceFile ids, in path order (10.1) */
    U32Map names;                   /* Sym -> DeclId of module-level declarations */
    bool is_root;
    /* Loaded from its files' stubs (incr_ghost.c): its declarations are
     * not checked in this run. */
    bool stub;
} Module;

typedef struct Import {
    Sym name;                       /* the name it binds (10.2) */
    ModuleId target;
    NodeId node;                    /* the IMPORT node */
    bool valid;                     /* false if the module could not be found */
} Import;

/* Per SourceFile, indexed by its id. */
typedef struct FileInfo {
    ModuleId module;
    Vec(Import) imports;            /* the imports of this file only (10.2) */
} FileInfo;

/* ---- Declarations ------------------------------------------------------- */

typedef enum DeclKind {
    DK_NONE,
    DK_FN,                          /* function, method or associated function */
    DK_STRUCT,
    DK_ENUM,
    DK_UNION,
    DK_INTERFACE,
    DK_ALIAS,                       /* type A = T; */
    DK_DISTINCT,                    /* type A = distinct T; */
    DK_CONST,
    DK_LET,                         /* module-level let */
    DK_VAR,                         /* module-level var */
    DK_ONCE_LET,
    DK_TASK_LOCAL,
} DeclKind;

typedef enum DeclState { DS_NEW, DS_RESOLVING, DS_RESOLVED } DeclState;

/* Attributes of 4.7 that change what the compiler does (Decl.attrs). */
enum {
    DA_DEPRECATED = 1u << 0,        /* `@deprecated`: uses warn (note_use) */
    DA_PACKED = 1u << 1,            /* `@packed` struct: no padding, alignment 1 */
    DA_EXTENSIBLE = 1u << 2,        /* `@extensible` enum: matches outside its module need `_` */
    DA_EXTERN = 1u << 3,            /* an `extern fn` (13.4): called by its name, its C
                                       symbol, in `unsafe` code; NF_VARIADIC on its node */
    DA_EXPORT = 1u << 7,            /* `@export("sym")` function: C linkage under the
                                       symbol in Program.export_names (13.5) */
    DA_EXPOSED = 1u << 8,           /* `@exposed` struct or enum: may be given to C with
                                       `ref_into_raw`; borrows into it are marked (13.6) */
    DA_INLINE = 1u << 9,            /* `@inline` function: its body is copied into the code
                                       of the modules that call it (DESIGN.md 9.9) */
    DA_NOINLINE = 1u << 10,         /* `@noinline` function: never inlined */
    DA_TRACK_CALLER = 1u << 11,     /* `@track_caller` function: each direct call
                                       records its site, where `builtin.caller_panic`
                                       reports a panic (std.md "reported at the call") */
    DA_KERNEL_WG = 1u << 13,
    DA_KERNEL_SG = 1u << 14,
    DA_INLINE_ALWAYS = 1u << 12,    /* `@inline(always)` function */
};

typedef struct Field {
    Sym name;
    TypeId type;
    bool pub;
    NodeId item;                    /* the ITEM wrapping the FIELD */
    NodeId node;                    /* the FIELD node */
    NodeId default_value;           /* 0 if none; checked by the checker */
    uint32_t align;                 /* `@align(n)`: n, or 0 (set by program_resolve) */
    NodeId align_expr;              /* the argument of `@align`, or 0 */
    uint32_t origin;                /* in an instantiation: the generic's field's
                                       index in Program.fields, plus one */
    bool deprecated;                /* `@deprecated` (note_member_use) */
    bool indirect;                  /* an enum's payload field (or a value variant's
                                       value) whose type contains the enum by value
                                       (4.4): stored on the heap, a pointer in the
                                       layout (set by mark_cycles) */
} Field;

typedef struct Variant {
    Sym name;
    NodeId item, node;              /* ITEM and VARIANT */
    bool payload;                   /* declared with `{ ... }`, or a value variant */
    bool valued;                    /* a value variant `V(T);` (3.3): its payload is
                                       one field, named `0`, holding the value */
    uint32_t first_field, field_count;  /* payload fields, in Program.fields */
    NodeId value_expr;              /* C-style `= value`, 0 if none */
    __int128 value;                 /* C-style value, set by the checker */
    bool deprecated;                /* `@deprecated` (note_member_use) */
} Variant;

typedef struct Param {
    Sym name;                       /* 0 for `self` */
    TypeId type;                    /* for `self`: the receiver type */
    ParamMode mode;
    bool is_self;
    bool pack;                      /* an argument pack `..dyn I` (4.2): type is []dyn I */
    NodeId node;                    /* the PARAM node */
} Param;

/* A type or constant parameter of a generic declaration (8.2). Inside the
 * declaration it is the type type_param(decl, index). */
typedef struct TParam {
    Sym name;
    NodeId node;                    /* GENERIC_PARAM */
    TypeId const_type;              /* a constant parameter: its integer type; else 0 */
    const TypeId *bounds;           /* its constraints: TY_IFACE types */
    uint32_t nbounds;
    bool scoped;                    /* `scoped` type parameter (7.10, 8.2) */
} TParam;

/* The predeclared interfaces of 8.5, in the order of their names in
 * program.c, and bhopc's own Storable, Iterator, Index, IndexMut,
 * SplitAt and SplitAtMut, which no name names. */
typedef enum PredIface {
    PI_EQ, PI_ORD, PI_HASH, PI_CLONE, PI_FORMAT, PI_ENCODE, PI_DECODE,
    PI_STORABLE, PI_PLAIN, PI_SEND, PI_NUMBER, PI_INTEGER, PI_FLOAT,
    PI_ITERATOR, PI_INDEX, PI_INDEX_MUT, PI_CANCEL,
    PI_LEN, PI_CONTAINS, PI_SPLIT_AT, PI_SPLIT_AT_MUT, PI_COUNT
} PredIface;
const char *predeclared_interface_name(uint32_t pi);

typedef struct Decl {
    uint8_t kind;                   /* DeclKind */
    uint8_t state;                  /* DeclState of signature resolution */
    uint16_t attrs;                 /* DA_*, set by program_collect */
    bool pub;
    bool lexical_sig;                /* returns a scoped type (7.10) */
    bool recursive;                 /* contains itself by value (reported) */
    bool beyond;                    /* an instance beyond a limit of 8.4, without fields */
    bool shallow;                   /* an instance whose fields are not made yet (instantiate) */
    Sym name;
    ModuleId module;
    uint32_t file;                  /* SourceFile id */
    NodeId item;                    /* the ITEM node (attributes, `pub`, docs) */
    NodeId node;                    /* FN_DECL, STRUCT_DECL, ..., BINDING */
    /* FN: its FN type. STRUCT/ENUM/UNION/DISTINCT: its nominal type.
     * ALIAS: the aliased type. CONST/LET/VAR/...: the declared type
     * (TY_UNTYPED_INT or TY_UNTYPED_FLOAT for an untyped const, whose
     * kind the checker settles from the initializer; TY_ERROR when a
     * required type is missing). */
    TypeId type;
    /* DISTINCT: the underlying type. ENUM: the declared integer type of a
     * C-style enum, else 0. FN: the result type. */
    TypeId base;
    /* STRUCT/UNION: fields; ENUM: variants; FN: parameters (self first). */
    uint32_t first, count;
    U32Map members;                 /* STRUCT/UNION/ENUM: Sym -> index + 1 */
    U32Map methods;                 /* type decls: Sym -> DeclId */
    DeclId owner;                   /* FN declared as `fn T.name`: T's decl */
    DeclId same_name_next;          /* next concrete declaration in a function family */
    DeclId specialization_of;       /* primary, for a concrete declaration */
    Sym specialization_name;       /* internal symbol for this concrete body */
    TypeId specialization_key;      /* interned tuple of the primary's type arguments */
    U32Map specializations;         /* on the primary: specialization_key -> body declaration */
    uint32_t align;                 /* STRUCT, UNION: `@align(n)`: n, or 0 (set by
                                       program_resolve) */
    NodeId align_expr;              /* the argument of a valid-looking `@align` */
    uint32_t wg_max_threads;        /* kernel FN: `@workgroup_size(n [, m])`: n, or 0 */
    uint32_t wg_min_blocks;         /* kernel FN: `@workgroup_size(n, m)`: m, or 0 */
    uint64_t target_features;       /* FN: `@target_feature(...)` bitmask */
    bool inline_always_recursive;   /* FN: `@inline(always)` calls itself recursively */
    /* A name of a module-level tuple `let` (4.6): `whole` is the hidden,
     * unnamed LET of the whole tuple, and this name is its element at
     * path[0], then path[1], ... Otherwise whole is 0. */
    DeclId whole;
    const uint32_t *path;
    uint32_t path_len;
    /* Generics (8.2). A generic declaration's parameters: for a method of
     * a generic type, the `nprefix` parameters of its receiver prefix
     * (`fn Pair[A, B].m`) come first, then its own. An interface's Self
     * is type_param(interface, ntparams). Inside the declaration, its own
     * type (`type`) is the instantiation with its own parameters. */
    TParam *tparams;
    uint32_t ntparams, nprefix;
    /* An instantiation of a generic type (instantiate_type): a declaration
     * of its own whose fields or variants have the arguments substituted,
     * sharing the generic's members and methods. 0 otherwise. */
    DeclId generic;
    const TypeId *targs;            /* generic's ntparams arguments */
    /* INTERFACE: the interfaces it includes (8.1), TY_IFACE types. */
    const TypeId *includes;
    uint32_t nincludes;
    /* STRUCT/ENUM: its valid `drop` method (7.4), set by
     * check_drop_methods; an instantiation reads its generic's. */
    DeclId drop;
    /* Refinement types (`where (...)`). */
    IntegerInterval refinement;
    RecordRules record_rules;
    bool is_refinement;
    bool transparent_refinement;
} Decl;

/* ---- The program -------------------------------------------------------- */

/* An error type of `T ! E` whose class is checked after the containment
 * cycles are known (Program.cycles_checked). */
typedef struct PendingErrType {
    uint32_t file;
    NodeId node;
    TypeId type;
    bool extern_decl;               /* pending_c_types: in an `extern fn` declaration */
} PendingErrType;

/* A constraint on a type written in a signature, checked once every
 * signature is resolved (require_constraint in program.c). */
typedef struct PendingConstraint {
    uint32_t file;
    NodeId node;
    TypeId type, iface;
    const char *slug;               /* constraint-not-satisfied or does-not-conform */
    uint8_t listing;                /* LISTING_*: a `pub` type's listing (8.3) */
} PendingConstraint;

/* A written application of a user interface. A recursive declaration may
 * not have finished resolving its parameter bounds when this is recorded. */
typedef struct {
    uint32_t file;
    NodeId node;
    DeclId decl;
    TypeId *args;
} InterfaceUse;

/* The listing of a `pub` or predeclared interface by a `pub` type holds
 * also where only `pub` methods are visible (8.3): LISTING_PUB checks
 * that beside conformance. */
enum { LISTING_NONE, LISTING_PUB };

/* What a call passes to a closure parameter of a kernel function (12.2):
 * the kernel function `v` by name (KA_FN), closure parameter `v` of the
 * kernel function the call is in (KA_PAR, counting its closure
 * parameters), the function literal numbered `v` in that function
 * (KA_LIT, fn_lit_number; `dep` when its body names a closure parameter
 * of the function or a `let` local bound to a literal, so that it is a
 * different closure in each specialization), or something else
 * (KA_UNK). */
enum { KA_UNK, KA_FN, KA_PAR, KA_LIT };
typedef struct KernelCArg {
    uint8_t kind;
    uint8_t dep;
    uint32_t v;
} KernelCArg;

/* An edge of the kernel call graph (12.2; check_kernel.c): in the body
 * of `from`, at node `at` of `file`, a call of kernel function `to` from
 * kernel code (KE_CALL), a use of it as a closure (KE_PASS), or a call
 * that passes closures to its closure parameters (KE_SPEC), what it
 * passes to each being Program.kernel_cargs[args .. args + nargs). */
enum { KE_CALL = 1, KE_PASS = 2, KE_SPEC = 4 };
typedef struct KernelEdge {
    DeclId from, to;
    uint32_t file;
    NodeId at;
    uint8_t flags;
    uint32_t args, nargs;
} KernelEdge;

typedef struct FileNode {
    uint32_t file;
    NodeId node;
} FileNode;

/* A count computed from constant parameters (8.2, count.c), such as the
 * length of `[(N * 2)]u8`, while it is built: a polynomial over atoms
 * (constant parameters, inference variables for them, and terms of other
 * operations, TY_CEXPR CX_OP) with integer coefficients, kept exactly.
 * cx_type gives its normal form, a type. `bad` once a coefficient or the
 * number of terms is out of bounds. */
typedef struct CxTerm {
    __int128 coef;
    uint32_t first, len;            /* its atoms: atoms[first .. first + len) */
} CxTerm;

typedef struct CxPoly {
    __int128 konst;
    Vec(CxTerm) terms;
    Vec(TypeId) atoms;
    bool bad;
} CxPoly;

/* The errors of instances, reported at the uses that lead to them (8.4):
 * the limits, which end the walk at the instance beyond them, and the lane
 * counts and computed counts of constant parameters, which do not. */
enum {
    IB_TOO_LARGE = 1,           /* type arguments deeper than 32 */
    IB_DEEP = 2,                /* a type deeper than 64 */
    IB_COMPLEX = 4,             /* a type larger than 4,096 */
    IB_MANY = 8,                /* beyond the compiler's number of instances */
    IB_LIMITS = 15,
    IB_LANES = 16,              /* a lane count outside 2 to 64 */
    IB_COUNT = 32,              /* a computed count that overflows */
};

typedef struct InstRoot {
    uint32_t file;
    NodeId at;
    uint32_t node;
} InstRoot;

typedef struct InstGraph {
    U32Map node_of;                 /* (inst + 1) * 2 or decl * 2 + 1 -> node */
    Vec(uint8_t) bits;              /* per node */
    Vec(uint64_t) edges;            /* from << 32 | to */
    uint64_t *eset;                 /* the edges, hashed, + 1 */
    uint32_t eslots;
    Vec(DeclId) node_decl;          /* per node: the instance of a generic type, or 0 */
    Vec(InstRoot) roots;
    uint64_t *rset;                 /* the roots, hashed, + 1 */
    uint32_t rslots;
    uint32_t cur;                   /* the node whose instances are made, + 1 */
    uint32_t ntypes;                /* closed instances of generic types made */
    bool pending_busy;              /* instantiate_pending is running */
    bool many;                      /* an instance was beyond the number supported (IB_MANY) */
    Vec(DeclId) filling;            /* the generic types whose instances' fields are being made */
} InstGraph;

typedef Vec(U32Map) U32MapVec;

typedef struct Program {
    /* False for --stop-after=parse: syntax checking must not select or read inputs. */
    bool semantic_inputs;
    const char *root_dir;           /* imports resolve against this */
    const char *std_dir;            /* lib/std, or NULL if not found */
    bool is_program;                /* has (or must have) `main` */
    uint32_t root_main_file;        /* main.bhop, or the single file */
    Vec(Module *) modules;          /* [0] is the root module */
    U32Map module_by_path;          /* Sym (import path) -> ModuleId + 1 */
    U32Map module_by_dir;           /* Sym (selected package directory) -> ModuleId + 1 */
    Vec(FileInfo) files;            /* indexed by SourceFile id */
    Vec(Decl) decls;                /* [0] is a placeholder */
    Vec(Field) fields;
    Vec(Variant) variants;
    Vec(Param) params;
    DeclId main;                    /* the root module's `main`, if any */
    U32Map universe;                /* Sym -> NameRef packed as kind << 24 | id */
    Sym s_builtin;                  /* `builtin`, interned on first use */
    U32Map deprecated_files;        /* file + 1 -> index in deprecated_uses + 1 */
    Vec(U32Map) deprecated_uses;    /* per file: offset + 1 of each use warned about */
    uint32_t alias_depth;           /* nesting of alias resolution in progress */
    DeclId alias_stack[104];        /* the aliases being resolved, outermost first */
    /* Until check_recursive_types has marked the recursive declarations,
     * type_class may not be asked about a nominal type (it would recurse
     * through a containment cycle without end). The error types of `T ! E`
     * met before then are checked once it has run. */
    bool cycles_checked;
    DeclId cycles_done;             /* the declarations mark_cycles has seen */
    uint32_t inst_depth;            /* nesting of instantiate_type */
    /* The targets of written `ref` and `shared` types, checked to be
     * first-class then (3.6). */
    Vec(PendingConstraint) pending_constraints;
    Vec(InterfaceUse) interface_uses;
    /* `type-too-large` (5.9): the written array, tuple and generic
     * instance types met before the containment cycles are known, whose
     * sizes are checked then; the types reported, each once; and whether
     * any was, which silences the later checks at values and uses. */
    Vec(PendingErrType) pending_sizes;
    /* The types written in `@export` signatures and `extern fn` types,
     * checked to be C-compatible (13.2) then. */
    Vec(PendingErrType) pending_c_types;
    U32Map export_names;            /* DeclId of an `@export` function -> its symbol's Sym */
    U32Map too_large_reported;
    bool too_large_any;
    /* Instantiations of generic types (instantiate_type): the TY_TARGS
     * type of (the generic's own type, the arguments...) -> DeclId. */
    U32Map instances;
    /* satisfies' memo (generics.c): the TY_TARGS type of (module, open
     * owner, type, interface) -> SAT_* state; the stack of questions being
     * decided, and, before cycles_checked, the answers to forget. */
    /* Finite instantiation (8.4): the instances found, and what made
     * them (InstGraph, generics.c); the instances of generic types made
     * while their generic's fields were being resolved (instantiate). */
    InstGraph igraph;
    Vec(DeclId) inst_pending;
    Vec(KernelEdge) kernel_edges;   /* the kernel call graph (check_kernel.c) */
    Vec(KernelCArg) kernel_cargs;   /* the closure arguments of its KE_SPEC edges */
    TypeId count_type;              /* the integer type of the count being computed, or 0 for usize */
    bool count_arg;                 /* the count being computed is a constant argument, not a size */
    U32Map cexpr_folds;             /* a TY_CEXPR -> its normal form (cexpr_fold) */
    U32Map cexpr_keys;              /* an atom of a count -> index + 1 in cexpr_keyv */
    Vec(uint64_t) cexpr_keyv;       /* the atoms' sort keys (count.c) */
    U32Map sat_memo;
    Vec(TypeId) sat_stack, sat_log;
    uint32_t sat_low;               /* the lowest position on sat_stack assumed */
    DeclId ordering;                /* the predeclared enum `Ordering` (8.5) */
    DeclId utf8_error;              /* the predeclared `Utf8Error` (std.md 3) */
    DeclId alloc_error;             /* the predeclared `AllocError` (7.8, std.md 3) */
    DeclId parse_error;             /* the predeclared `ParseError` (std.md 3) */
    uint32_t std_fmt;               /* std/fmt, loaded into every program: its
                                       ModuleId + 1, or 0 (DESIGN.md 4.11) */
    uint32_t prelude;               /* the module of the predeclared declarations
                                       written in BunnyHopper, plus one; 0 if none */
    /* std/prelude, loaded into every program (ModuleId + 1, or 0), and its
     * containers, which the universe holds (DESIGN.md 5.6). */
    uint32_t std_prelude;
    DeclId list_decl, map_decl, sb_decl;
    DeclId set_decl, deque_decl, box_decl;       /* the milestone 10 containers */
    /* The type arguments of each generic decorator's call, which decorate.c
     * matches from the decorated function's signature (4.8). */
    Vec(struct DecoTargs { uint32_t file; NodeId call; TypeId *args; }) deco_targs;
    DeclId array_loop_decl;                      /* the prelude's private ArrayLoop (consuming
                                                    loops over arrays, 6.5) */
    DeclId parse_int_decl, parse_float_decl;     /* std.md 3, Strings */
    DeclId cstring_decl;                         /* std.md 3, C strings */
    /* Task/scope runtime identities and the private select operation carrier. */
    DeclId task_decl, scope_decl, spawn_error, op_decl;
    /* program_field_find's index of wide field ranges: first + 1 ->
     * index + 1 into field_maps, each a map Sym -> field index + 1, and
     * field_map_count, the range's length when it was built. */
    U32Map field_ix;
    U32MapVec field_maps;
    Vec(uint32_t) field_map_count;
    U32Map spawn_copied;       /* lower_spawn_copied's memo: TypeId -> 1 + copied into a task (11.2) */
    U32Map kernel_types;       /* kernel_type's memo: TypeId -> 1 + kernel-compatible (12.2) */
    /* fn_lit_number's memo: DeclId -> index + 1 into lit_tables, each a
     * sorted array of (node << 32 | number) for the declaration's
     * function literals. */
    U32Map lit_memo;
    Vec(uint64_t *) lit_tables;
    Vec(uint32_t) lit_counts;
    DeclId duration_decl, instant_decl;     /* std/time's, when it is loaded */
    /* std/prelude's aliases `Str` (of `str`), `Bytes` (of `[]u8`) and
     * `Err` (of `Error`), which own the methods of those built-in types
     * (builtin_owner). */
    DeclId str_owner, bytes_owner, error_owner, cstr_owner;
    /* std/hash, when it is loaded: its `Hasher`, and its aliases of
     * built-in types, which own their `hash` methods (builtin_method_owner;
     * hash_owners: TypeId -> alias, filled on first use). */
    ModuleId hash_mod;
    DeclId hasher_decl;
    U32Map hash_owners;
    bool hash_owners_done;
    /* std/prelude's aliases of the integer and float types, which own
     * their byte conversions, `to_le_bytes` and the others (spec 3.2;
     * bytes_owners: TypeId -> alias, filled on first use). */
    U32Map bytes_owners;
    /* Refinement type storage (refinement.h). */
    Vec(RecordRule) record_rules;
    Vec(ScalarPair) scalar_pairs;
    bool has_refinements;
    bool bytes_owners_done;
    /* std/encoding's model interfaces and error types (8.8), and the
     * aliases that own built-in encode/decode methods. Generated source
     * names this module `bhop_encoding` (lookup_file_name, derive.c). */
    ModuleId encoding_mod, math_mod; /* module ids plus one */
    DeclId encoder_decl, encode_error_decl;
    DeclId decoder_decl, decode_error_decl;
    DeclId encode_contract_decl, decode_contract_decl; /* source-owned generic requirements */
    U32Map encode_owners, decode_owners;
    bool encode_owners_done, decode_owners_done;
    /* Interfaces (generics.c, iface_info): TY_IFACE type -> index + 1 into
     * iface_infos, each its direct includes and, made on first use, its
     * transitive include set, own methods and method index. */
    U32Map iface_memo;
    Vec(struct IfaceInfo *) iface_infos;
    /* While derive.c checks the fields of a generic type: the type, whose
     * own parameters then satisfy every interface (satisfies). */
    DeclId open_owner;
    /* builtin.c's names: Sym -> entry + 1, filled on first use. */
    U32Map builtin_names;
    bool builtin_names_done;
} Program;

/* While a unit of the build cache is checked (c->cur_unit), every
 * declaration read is a dependency of its result (incr.h). */
void incr_touch(Compiler *c, DeclId d);
static inline Decl *decl_get(Compiler *c, DeclId d)
{
    if (__builtin_expect(c->cur_unit != 0, 0))
        incr_touch(c, d);
    return &c->prog->decls.items[d];
}
static inline Module *module_get(Compiler *c, ModuleId m) { return c->prog->modules.items[m]; }
static inline const Ast *file_ast(Compiler *c, uint32_t file) { return c->asts.items[file]; }

/* Loads the program at `path` (a directory or a single .bhop file, as on the
 * command line) and every module it imports, parsing each file. Reports
 * lexical, syntax and A.7 errors, missing modules and import cycles.
 * `as_program`: whether the root must declare `main` (test contract 1).
 * `follow_imports`: false loads the root module only (`--stop-after=parse`
 * checks files on their own). Returns false only for errors outside the
 * language, such as an unreadable path, after printing them. */
bool program_load(Compiler *c, const char *path, bool as_program, bool follow_imports,
                  bool dump_ast);

/* Whether `dir` is a directory that lists as a module now (1) or not (0),
 * and its included `.bhop` files in name order, as program_load would find
 * them: the build cache's run memo compares them (incr.c). */
uint32_t program_module_dir(Compiler *c, const char *dir, const char *const **files, uint32_t *n);
/* Selects a whole import module: std from std_dir, ordinary imports from
 * root_dir, pkg imports locally first then std_dir/../../pkg. Lists and records
 * both lookup candidates for incremental validation; "." is the cache's root.
 * Returns the selected directory (NULL for std without std_dir), with n == 0
 * when no module exists. Paths and file lists live in the compiler arena. */
const char *program_import_dir(Compiler *c, const char *root_dir, const char *std_dir,
                               const char *path, const char *const **files, uint32_t *n);
/* The index in fields[first .. first + count) (a struct's, a union's or
 * a variant's) of the field named name, or UINT32_MAX: the first such
 * field. O(1) amortized: a range wider than a few fields is indexed by
 * name on its first lookup (CL27). */
uint32_t program_field_find(Compiler *c, uint32_t first, uint32_t count, Sym name);
/* lib/std of the repository: $BHOPC_STD, else found by walking up from the
 * executable's directory; NULL if not found. */
const char *program_std_dir(Compiler *c);

/* Creates the Decls of every module and reports duplicate declarations. */
void program_collect(Compiler *c);

/* Resolves the types in every signature, field and declared type; checks
 * `main` (10.6) and recursive structs (4.4). */
void program_resolve(Compiler *c);
/* Resolves one declaration's signature now, if it is not resolved yet:
 * the constant evaluator needs a `const`'s declared type when an array
 * length refers to it before program_resolve has reached it. */
void program_resolve_decl(Compiler *c, DeclId d);
/* program_resolve_decl, or in a type alias only the parameters of a
 * generic struct or enum not yet resolved. */
void program_resolve_generic(Compiler *c, DeclId d);
/* Marks the indirect enum fields and the recursive declarations among the
 * instantiations made since the last time (4.4). */
void program_mark_instances(Compiler *c);

/* ---- Name lookup ---------------------------------------------------------- */

typedef enum NameKind {
    NK_NONE,
    NK_DECL,                        /* id: DeclId */
    NK_MODULE,                      /* id: ModuleId (an import) */
    NK_TYPE,                        /* id: TypeId (a primitive type name) */
    NK_BUILTIN,                     /* id: Builtin */
    NK_LOCAL,                       /* id: the checker's local number */
    NK_BUILTIN_NS,                  /* `builtin`, whose members are the universe (4.1) */
} NameKind;

/* Predeclared functions and generic types (universe scope). */
typedef enum Builtin {
    BI_NONE, BI_KPRINT, BI_SIZEOF, BI_ALIGNOF, BI_OFFSETOF, BI_PANIC,
    BI_ALL, BI_ANY, BI_BITMASK, BI_BLEND,       /* on vector masks (3.3) */
    BI_VEC, BI_MAT, BI_TILE, BI_COMPLEX, BI_RANGE, /* type constructors: `vec[T, N]`, `tile[T, M, N]` */
    BI_IO_PRINT,                                /* `builtin.io_print(fmt, args)`: only in
                                                   std (DESIGN.md 7) */
    BI_IO_EPRINT,                               /* `builtin.io_eprint(fmt, args)`: the same
                                                   for standard error */
    BI_FMT_SPEC_PART,                           /* `builtin.fmt_spec_part(f, i)`: only in
                                                   std (DESIGN.md 4.11) */
    BI_TAKE, BI_REPLACE,                        /* `take(mut p)`, `replace(mut p, v)` (7.2) */
    BI_SHARE,                                   /* `share(v)` (7.7) */
    BI_SWAP,                                    /* `swap(mut a, mut b)` (5.10) */
    BI_UNSHARE,                                 /* `unshare(s)` (7.7) */
    BI_PTR_OF, BI_PTR_TO_INT, BI_INT_TO_PTR,    /* raw pointers (13.1): `ptr_of(&x)`, */
    BI_PTR_CAST, BI_BITCAST,                    /* `ptr_to_int(p)`, `int_to_ptr[T](n)`,
                                                   `ptr_cast[U](p)`, `bitcast[T](x)` */
    BI_VOLATILE_LOAD, BI_VOLATILE_STORE,        /* `volatile_load(p)`, `volatile_store(p, v)` */
    BI_DISPATCH,                                /* `dispatch(mut enc, kern, groups, wg, ...)` */
    BI_REFINE_CHECK,                            /* `T.check(v)` -> `?T` */
    BI_REFINE_EDIT,                             /* `edit(mut x) do (mut d) { ... }` */
    BI_REFINE_TRY_EDIT,                         /* `try_edit(mut x) do (mut d) { ... }` */
    BI_SHARED_INTO_RAW,                         /* shared objects given to C (13.6): */
    BI_SHARED_FROM_RAW, BI_SHARED_PEEK_RAW,     /* `shared_into_raw[T](s)`, ...,
                                                   `shared_from_raw[T](p)` */
    BI_CSTR_FROM_PTR,                           /* `cstr.from_ptr(p)` (13.1): resolve_path */
    BI_VEC_FROM_ARRAY,                          /* `vec[T, N].from_array(a)` (3.3) */
    BI_VEC_LOAD,                                /* `vec[T, N].load(s, at)` (3.3) */
    BI_VEC_STORE,                               /* `vec[T, N].store(mut s, at, v)` (3.3) */
    BI_VEC_ZIP_LO,                              /* `vec[T, N].zip_lo(a, b)` (3.3) */
    BI_SUBGROUP, BI_WORKGROUP,                  /* kernel collective & geometry namespaces (12.5) */
    BI_WORKGROUP_BARRIER,
    BI_WORKGROUP_SUM, BI_WORKGROUP_MAX, BI_WORKGROUP_MIN,
    BI_WORKGROUP_ID_X, BI_WORKGROUP_ID_Y, BI_WORKGROUP_ID_Z,
    BI_WORKGROUP_LOCAL_ID_X, BI_WORKGROUP_LOCAL_ID_Y, BI_WORKGROUP_LOCAL_ID_Z,
    BI_WORKGROUP_LOCAL_INDEX,
    BI_WORKGROUP_SIZE_X, BI_WORKGROUP_SIZE_Y, BI_WORKGROUP_SIZE_Z,
    BI_SUBGROUP_SUM, BI_SUBGROUP_MAX, BI_SUBGROUP_MIN,
    BI_SUBGROUP_BROADCAST, BI_SUBGROUP_COUNT, BI_SUBGROUP_PREFIX_COUNT,
    BI_SUBGROUP_BARRIER,
    BI_SUBGROUP_LANE, BI_SUBGROUP_INDEX, BI_SUBGROUP_SIZE, BI_WORKGROUP_SUBGROUP_COUNT,
    BI_SUBGROUP_MMA,
    BI_TILE_ZERO, BI_TILE_FILL, BI_TILE_LOAD, BI_TILE_LOAD_T, BI_TILE_LOAD_OR, BI_TILE_LOAD_T_OR,
    BI_TILE_LOAD_PACKED, BI_TILE_LOAD_T_PACKED,
    BI_VEC_ZIP_HI,                              /* `vec[T, N].zip_hi(a, b)` (3.3) */
    BI_VEC_SQRT,                                /* `vec[T, N].sqrt(a)` (3.3) */
    BI_VEC_ABS,                                 /* `vec[T, N].abs(a)` (3.3) */
    BI_VEC_FLOOR,                               /* `vec[T, N].floor(a)` (3.3) */
    BI_VEC_MIN,                                 /* `vec[T, N].min(a, b)` (3.3) */
    BI_VEC_MAX,                                 /* `vec[T, N].max(a, b)` (3.3) */
    BI_RAW_SLICE, BI_RAW_SLICE_MUT,             /* `raw_slice(owner, p, n)`, `raw_slice_mut(mut owner,
                                                   p, n)`: C's memory as a slice borrowing owner (13.1) */
    BI_FROM_UTF8_UNCHECKED,                    /* public UTF-8 copy; requires unsafe */
    /* Only in std, as `builtin.<name>` (std_builtin; DESIGN.md 5.6). */
    BI_BUF,                                     /* the type `builtin.Buf[T]` */
    BI_BUF_NULL, BI_BUF_REALLOC, BI_BUF_FREE, BI_BUF_READ, BI_BUF_WRITE, BI_BUF_MOVE, BI_BUF_DROP,
    BI_BUF_NEEDS_DROP, BI_BUF_IS_NULL, BI_BUF_ADDR,
    BI_BUF_WRITE_ARRAY, BI_BUF_CLONE_FROM, BI_BUF_SLICE, BI_BUF_SLICE_MUT, BI_STR_BYTES,
    BI_FMT_STR, BI_FMT_APPEND, BI_STR_TAKE_BYTES, /* unsafe adoption of a List[u8] */
    BI_CASE_MAP,
    BI_CALLER_PANIC,                            /* `builtin.caller_panic("kind", msg)`: a panic
                                                   reported at the call of the enclosing
                                                   `@track_caller` function */                                /* `builtin.case_map(c, upper)`: c's Unicode
                                                   case mapping, up to three chars of 21
                                                   bits in a u64, first lowest (std.md 3) */
    /* The task runtime's entry points (DESIGN.md 7.2), only in std. */
    BI_PENDING,                                 /* `builtin.pending()`: `never`; a body the
                                                   task runtime of milestone 8 part 2
                                                   provides: code generation of it is not
                                                   implemented yet */
    BI_ATOMIC_LOAD, BI_ATOMIC_STORE, BI_ATOMIC_SWAP, BI_ATOMIC_FETCH_ADD,
    BI_ATOMIC_CAS, BI_ATOMIC_FENCE,             /* unsafe std/atomic primitives */
    BI_EXPECT_BOOL_RAW,                         /* `builtin.expect_bool_raw(c, exp)` (std/hint) */
    BI_SELECT_UNPREDICTABLE_RAW,                /* `builtin.select_unpredictable_raw(c, t, f)` (std/hint) */
    BI_CLOCK_NS,                                /* `builtin.clock_ns()`: the monotonic clock,
                                                   in nanoseconds (i64; std/time) */
    BI_SLEEP_NS,                                /* `builtin.sleep_ns(ns)`: waits (std/time) */
    BI_IS_CANCELLED,                            /* `builtin.is_cancelled()`: whether the
                                                   current code is cancelled (std/runtime) */
    BI_YIELD,                                   /* `builtin.yield_now()` (std/runtime) */
    BI_SET_PINNED_LIMIT,                        /* `builtin.set_pinned_limit(n)` (std/runtime) */
    BI_ARRAY_FROM_OPTIONAL,                    /* generated decode only: a fully filled
                                                  [N]?T moved into [N]T in a loop */
} Builtin;

/* The builtin that `builtin.<name>` names inside std only, or BI_NONE. */
Builtin std_builtin(Compiler *c, uint32_t file, Sym name);
TypeId std_seq_elem(Compiler *c, TypeId t, bool *sb);
/* The T of an instance `Box[T]` (3.4), or 0. */
TypeId box_target(Compiler *c, TypeId t);
/* For `Box[dyn I]`, the `shared dyn I` it is represented as: a uniquely
 * counted object and I's table (bootstrap/DESIGN.md 5.5); else 0. */
TypeId box_dyn_repr(Compiler *c, TypeId t);
/* The generic std container (one of Program's *_decl) that t instantiates,
 * or 0. */
DeclId std_container(Compiler *c, TypeId t);
/* The generic std collection a consuming loop takes apart (6.5): List,
 * which has a private `loop_take(move self)` giving a take iterator.
 * Other declared types use ordinary `each_move` methods. */
DeclId std_consumable(Compiler *c, TypeId t);

typedef struct NameRef {
    uint8_t kind;                   /* NameKind */
    uint32_t id;
} NameRef;

/* Looks a name up at module level from inside `file`: the file's imports,
 * then the module's declarations, then the universe (primitive types and
 * builtins). Locals are the checker's business and come first. */
NameRef lookup_file_name(Compiler *c, uint32_t file, Sym name);
DeclId refinement_type_decl(Compiler *c, uint32_t file, NodeId ty_node);
/* The predeclared name `name` (a member of `builtin`, 4.1), whatever the
 * module declares: NK_TYPE, NK_BUILTIN, or NK_NONE (id 0) if none. */
NameRef lookup_universe(Compiler *c, Sym name);
/* Whether `name` is `builtin`, which nothing may declare or import (4.1). */
bool is_builtin_name(Compiler *c, Sym name);
/* Whether node n of `ast`, in file `file`, names the predeclared interface
 * `name` (as in a type's list of interfaces): the bare name where the file
 * and its module do not hide it, or `builtin.name` (4.1). */
bool names_predeclared(Compiler *c, uint32_t file, const Ast *ast, NodeId n, const char *name);
/* Records that `node` of `ast` names declaration d: warns `deprecated`
 * when d is `@deprecated` and the use is outside d's own declaration
 * (4.7). Each use node warns once, however often it is resolved. */
void note_use(Compiler *c, const Ast *ast, NodeId node, DeclId d);
/* The same for a use of a field or variant (4.7): `item` is its ITEM in
 * file `file`; nothing when it is not `@deprecated`. */
void note_member_use(Compiler *c, const Ast *ast, NodeId node, bool deprecated, uint32_t file, NodeId item,
                     Sym name);
/* Whether `name` is bound by an import of `file` (for `shadows-import`). */
bool file_imports_name(Compiler *c, uint32_t file, Sym name);
/* Looks up `name` in module `m` as seen from `from_file`: reports
 * `not-public` at `span` if it is private and `from_file` is in another
 * module, and `undefined-name` if it does not exist. Returns 0 then. */
DeclId lookup_module_member(Compiler *c, ModuleId m, Sym name, uint32_t from_file, Span span);
/* The method or associated function `name` of a type decl, or 0. */
DeclId lookup_method(Compiler *c, DeclId type_decl, Sym name);
/* The declaration that owns the methods of built-in type t, written in
 * std/prelude: `str` and the byte slices `[]u8` and `[]mut u8` (std.md
 * 3); 0 for other types. */
DeclId builtin_owner(Compiler *c, TypeId t);
/* C's scalar types and `c_void` (13.2) with their types on the target:
 * predeclared (universe) and re-exported by every C import. */
typedef struct CScalarName { const char *name; TypeId type; } CScalarName;
const CScalarName *c_scalar_names(uint32_t *n);
/* The declaration owning method `name` of built-in type t: builtin_owner's
 * alias, or std/hash's alias for `hash`; 0 if none. */
DeclId builtin_method_owner(Compiler *c, TypeId t, Sym name);
/* Index of a field (STRUCT/UNION) or variant (ENUM) by name, or -1. */
int32_t decl_member_index(Compiler *c, DeclId d, Sym name);
static inline Field *decl_field(Compiler *c, DeclId d, uint32_t i)
{
    return &c->prog->fields.items[decl_get(c, d)->first + i];
}
static inline Variant *decl_variant(Compiler *c, DeclId d, uint32_t i)
{
    return &c->prog->variants.items[decl_get(c, d)->first + i];
}
static inline Param *decl_param(Compiler *c, DeclId d, uint32_t i)
{
    return &c->prog->params.items[decl_get(c, d)->first + i];
}
/* Whether code in `file` may see the private members of declarations of
 * module `m` (4.5, 10.2): it is in that module. */
/* A file from which every declaration is visible: the conformance of a
 * type argument was checked where the instantiation is used (8.3). */
#define FILE_ANY UINT32_MAX
/* A file in no module, from which only `pub` members are visible: where
 * a `pub` type's listing must hold (8.3). */
#define FILE_NONE (UINT32_MAX - 1)
bool file_in_module(Compiler *c, uint32_t file, ModuleId m);
/* Whether the file is in a module of the standard library ("std/..."). */
bool file_in_std(Compiler *c, uint32_t file);
/* Whether a method of module m that is not `pub` is visible in the file:
 * in m's own files, and those of the prelude and of every std module in
 * every std file (DESIGN.md 7.14). */
bool private_method_visible(Compiler *c, uint32_t file, ModuleId m);

/* ---- Resolving type expressions ------------------------------------------ */

/* Where a type expression is resolved. Signatures use only `file`; the
 * checker adds its local scope (local `const`s used as array lengths) and
 * its constant evaluator. */
bool type_is_lexical_struct(Compiler *c, TypeId t);

typedef struct ResolveEnv {
    NodeId lexical_result;           /* only this type application may bind the result loan */
    Sym lexical_lifetime;
    uint32_t file;
    /* Optional: a name declared locally, or NK_NONE. */
    NameRef (*lookup_local)(void *ctx, Sym name);
    /* Evaluates the length of `[N]T`: a constant expression of type
     * `usize` (3.3). Reports its own errors and returns false on error.
     * When NULL, check_array_length (check.h) is used. */
    /* `slug`: see check_array_length. */
    bool (*eval_length)(void *ctx, NodeId expr, const char *slug, uint64_t *len);
    /* Evaluates the argument of a constant parameter of integer type
     * `want` (8.2): its value's low 64 bits. When NULL,
     * check_const_argument (check.h) is used. */
    bool (*eval_const)(void *ctx, NodeId expr, TypeId want, uint64_t *bits);
    /* Optional: the count `expr` that uses constant parameters of
     * `generic` (8.2), as check_param_count gives it, in the scope of
     * the body's locals; and the initializer of a local `const` named
     * `name`, or 0. */
    TypeId (*eval_count)(void *ctx, NodeId expr);
    NodeId (*local_const)(void *ctx, Sym name);
    void *ctx;
    /* The generic declaration whose parameters are in scope, or 0; with
     * `subst`, its parameters stand for these arguments (an instantiation
     * being checked). `self_type`: what `Self` names, or 0. */
    DeclId generic;
    const TypeId *subst;
    TypeId self_type;
    /* The type is a pointer's target, which may be `c_void` (13.1:
     * the type argument of `int_to_ptr` and `ptr_cast`). */
    bool target;
    NodeId writer_call_args; /* type arguments of this direct call only */
    NodeId writer_type_arg;  /* the whole operand, never a nested type */
} ResolveEnv;

/* Resolves the type expression `node` of the env's file. Reports
 * undefined or private names and forms that are not types, and returns
 * TY_ERROR after an error. */
TypeId resolve_type(Compiler *c, const ResolveEnv *env, NodeId node);
/* Bare array length parameter, TY_NONE for ordinary expressions. */
TypeId array_length_param(Compiler *c, const ResolveEnv *env, NodeId node);
/* Reports `type-too-large` for t at node (5.9), once per type; sets
 * too_large_any. */
void report_too_large(Compiler *c, const Ast *ast, NodeId node, TypeId t);
/* `parameter-only-type` (3.6) for type t, written or inferred at node,
 * in position pos ("the type of a local", ...); po_check checks t there
 * first: param for the whole type of a parameter. */
bool po_report(Compiler *c, const Ast *ast, NodeId node, TypeId t, const char *pos);
bool po_check(Compiler *c, const Ast *ast, NodeId node, TypeId t, bool param, const char *pos);
/* Each misplaced parameter-only type in the type t written at node, at
 * its own part (3.6); t itself only where not allowed. */
bool po_walk(Compiler *c, const Ast *ast, NodeId node, TypeId t, bool allowed, const char *pos, int depth);
/* A parameter of parameter-only type t with a mode other than read, except
 * `mut dyn I` (3.6, 4.2). */
bool po_param_mode(Compiler *c, const Ast *ast, NodeId node, TypeId t, ParamMode mode);

/* Counts (count.c). cx_const and cx_of start a polynomial: the constant
 * v, and the count type t (a CONSTARG, a parameter, a variable or a
 * TY_CEXPR). cx_add adds sign times b to a, cx_mul sets out to a * b. */
void cx_const(CxPoly *p, __int128 v);
void cx_of(Compiler *c, CxPoly *p, TypeId t);
void cx_add(Compiler *c, CxPoly *a, const CxPoly *b, int sign);
void cx_mul(Compiler *c, CxPoly *out, const CxPoly *a, const CxPoly *b);
/* The normal form of p, a count of integer type ty: a CONSTARG when it
 * has no atom, the atom when it is one atom, else a TY_CEXPR CX_MONO or
 * CX_SUM. A constant outside ty, or a bad p, is TY_ERROR after counting
 * it in c->count_errors, which the use reports (8.4). */
TypeId cx_type(Compiler *c, CxPoly *p, TypeId ty);
/* The count `a op b` of integer type ty, for an operation other than
 * `+`, `-` and `*` (op as in a TY_CEXPR CX_OP; b 0 for a unary one or a
 * cast): its value when its operands are constants, else a CX_OP term.
 * TY_ERROR as cx_type. */
TypeId cx_op(Compiler *c, TypeId ty, uint64_t op, TypeId a, TypeId b);
/* The normal form of a TY_CEXPR whose parts substitution or inference
 * changed: a CONSTARG once it is closed, or TY_ERROR as cx_type. Any
 * other type unchanged. */
TypeId cexpr_fold(Compiler *c, TypeId t);

/* ---- Generics (8.2, 8.3) ---------------------------------------------------- */

/* The arguments of generic declaration g written at INDEX node `node` of
 * the env's file, one per parameter from `from` on (the parameters before
 * it, a method's receiver prefix, are already in out), into out; checks
 * their number and the constraints. False after an error (reported). */
bool resolve_type_args(Compiler *c, const ResolveEnv *env, NodeId node, DeclId g, uint32_t from,
                       TypeId *out);
/* The argument `expr` of the env's file for a constant parameter of type
 * ct of a built-in generic method (`to_array`'s N, 5.7): a TY_CONSTARG,
 * the constant parameter of env->generic it names, or a TY_CEXPR
 * computed from those. TY_ERROR after an error (reported). */
TypeId resolve_const_targ(Compiler *c, const ResolveEnv *env, NodeId expr, TypeId ct);
/* What a constraint names: a TY_IFACE, another type, or TY_ERROR. */
TypeId resolve_bound(Compiler *c, const ResolveEnv *env, NodeId node);

/* The type of generic type declaration g with these arguments (one per
 * parameter): g's own type when they are its own parameters, else the
 * type of an instantiation, made on first use. */
TypeId instantiate_type(Compiler *c, DeclId g, const TypeId *args);
/* t with type_param(owner, i) replaced by args[i]. */
TypeId type_subst(Compiler *c, TypeId t, DeclId owner, const TypeId *args, uint32_t n);
DeclId specialized_body(Compiler *c, DeclId fn, const TypeId *args, uint32_t n);
/* The type of `self` and `Self` in method or associated function md of
 * `owner`: for a generic type, the instantiation with md's prefix
 * parameters. */
TypeId owner_self_type(Compiler *c, DeclId md, DeclId owner);
/* Whether t contains a TY_PARAM or TY_VAR. */
bool type_is_open(Compiler *c, TypeId t);

/* Whether type t satisfies the constraint `iface` (a TY_IFACE), seen from
 * `file` (8.3: only visible methods count). A TY_PARAM satisfies what its
 * own constraints provide (8.4). */
bool satisfies(Compiler *c, uint32_t file, TypeId t, TypeId iface);
bool type_hidden_kind(Compiler *c, uint32_t file, TypeId t);
/* Whether t is, or holds as an element of a tuple, an array or an
 * optional, a struct, enum, union or distinct type with a `clone`
 * method: a declared `clone` replaces the copy of a plain type
 * everywhere (8.5), so such a value is cloned part by part. */
bool type_clone_declared(Compiler *c, TypeId t);

/* Finite instantiation (8.4; generics.c). The instances found are the
 * nodes of a graph: an instance of a generic function (a CheckState
 * instance, inst_fn_node) or of a generic type (its Decl, inst_type_node).
 * An edge says that one instance made another, in its body, signature,
 * fields, or by a call the language makes (its `drop`); Program.igraph.cur
 * is the node whose instances are being made, plus one, or 0 outside every
 * instance. A root is a use outside every generic body, or one in a
 * generic body that names no type parameter, and the instance it makes.
 * A node beyond a limit has bits (IB_*); inst_graph_report reports each
 * bit that a root reaches, once per root and slug, not through a node
 * beyond a limit, which ends the walk on its path (check.c). */
uint32_t inst_fn_node(Compiler *c, uint32_t inst);
uint32_t inst_type_node(Compiler *c, DeclId d);
void inst_edge(Compiler *c, uint32_t from, uint32_t to);
void inst_root(Compiler *c, uint32_t file, NodeId at, uint32_t node);
/* Roots for every closed instance of a generic type that t holds, at
 * `at` of `file`. */
void inst_root_type(Compiler *c, uint32_t file, NodeId at, TypeId t);
void inst_mark(Compiler *c, uint32_t node, uint8_t bits);
/* The limit bits of type arguments (8.4): deeper than 32
 * (instantiation-too-large), deeper than 64 or larger than 4,096. */
uint8_t inst_limit_bits(Compiler *c, const TypeId *args, uint32_t n);
/* Expands the instances of generic types made while their generic's
 * fields were being resolved, now that they are (generics.c). */
void instantiate_pending(Compiler *c);
/* 8.1: functions of one name that an interface declares or includes, or
 * that the constraints of one type parameter name, with signatures that
 * differ: `duplicate-declaration` at the interface or the parameter. */
void check_same_name_functions(Compiler *c);
/* Whether interface `have` is `want` or includes it (8.1). Each
 * interface's include set is computed once (generics.c, IfaceInfo). */
bool iface_includes(Compiler *c, TypeId have, TypeId want);
/* The include set of iface: iface itself first, then every interface it
 * includes, directly or not, each once, in depth-first preorder; and with
 * *post, the same members' indexes in postorder (includes first). */
uint32_t iface_members(Compiler *c, TypeId iface, const TypeId **out);
uint32_t iface_members_post(Compiler *c, TypeId iface, const TypeId **members, const uint32_t **post);
/* A method an interface declares or includes (8.1), as it applies to
 * `self`: the signature with `Self` and the interface's arguments
 * substituted, its receiver first when it has one. */
typedef struct IfaceMethod {
    TypeId type;                    /* TY_FN */
    bool has_self;
    uint8_t purity;                 /* Purity (14.1) */
    DeclId decl;                    /* the interface's FN decl, or 0 (predeclared) */
    const TypeId *prefix;           /* interface arguments and Self for decl's prefix */
    uint8_t pred;                   /* decl 0: 1 + the PredIface that declares it */
} IfaceMethod;
bool iface_method(Compiler *c, TypeId iface, TypeId self, Sym name, IfaceMethod *out);
/* Align method-owned binders rigidly by position; optionally compare bound sets. */
bool method_align(Compiler *c, TypeId self, const IfaceMethod *want,
                  const IfaceMethod *have, bool bounds, TypeId *signature);

/* Dynamic dispatch (8.6). The method table of `dyn I` for a type holds
 * the tables of the interfaces I includes directly, in the order listed,
 * then a function per method of I's own, in declaration order
 * (iface_own_methods). */
uint32_t iface_direct_includes(Compiler *c, TypeId iface, const TypeId **out);
uint32_t iface_own_methods(Compiler *c, TypeId iface, const Sym **names);
/* The last step of the path from `from`'s table to the table of `to`,
 * which `from` includes: the interface *via that includes `to` directly,
 * as its include *idx. Paths follow one depth-first tree of `from`'s
 * include set. False when from == to or from does not include to. */
bool dyn_upcast_step(Compiler *c, TypeId from, TypeId to, TypeId *via, uint32_t *idx);
/* The first step of a dispatch of method `name` from iface's table: 1
 * when iface's own table holds it, at *slot; 0 when it is reached through
 * include *idx, the interface *next; -1 when no table holds it. */
int dyn_call_step(Compiler *c, TypeId iface, Sym name, TypeId *next, uint32_t *idx, uint32_t *slot);
/* Why interface iface cannot be used as `dyn I`, or NULL if it can. */
const char *dyn_incompatible(Compiler *c, TypeId iface);
/* The signature of declared nominal method d at receiver type t, with its
 * prefix substituted and its bounds checked from file. TY_ERROR if invalid.
 * Does not check visibility: direct calls report it separately (4.5). */
TypeId method_signature(Compiler *c, uint32_t file, TypeId t, DeclId d);
/* The method `name` of nominal type t that is visible from `file` (or one
 * that std/prelude or std/hash declares for built-in type t, std 3), with
 * the type's arguments substituted for a generic type's prefix whose
 * constraints they satisfy; its signature in *sig. 0 if none. With
 * `extra`, a generic method's own parameters stay open: their types are
 * type_param(method, nprefix + i). */
DeclId find_method(Compiler *c, uint32_t file, TypeId t, Sym name, TypeId *sig);
/* A method of built-in type t (8.3, DESIGN.md 4.9): one std declares for
 * it (find_method), one of builtin.c's table, or `eq`, `cmp`, `clone`,
 * `hash` or `format` of a type that is not nominal and conforms to the
 * predeclared interface providing it (8.5). For a List, only `split_at`;
 * for a distinct type, a method it has through a predeclared interface of
 * the type it is over (3.3, distinct_pred_iface).
 * Its signature, with `self` of type t, in *out. */
bool builtin_method_sig(Compiler *c, uint32_t file, TypeId t, Sym name, IfaceMethod *out);

/* How a type is indexed, sliced, measured and looped over (5.7, 6.5, 8.5,
 * 3.3; DESIGN.md 4.9): one answer for the built-in sequences, user types
 * with `at`, `at_mut` and `len`, type parameters under Index[T],
 * IndexMut[T] and Len, and distinct types over any of these. It is internal: no `at` method is given to a type that has none. */
typedef enum {
    SQ_NONE,        /* not indexed */
    SQ_ARRAY,       /* by the compiler (5.7) */
    SQ_SLICE,
    SQ_STR,         /* Unicode scalars; not an Index place */
    SQ_LIST,        /* a List, as its slice */
    SQ_BUILDER,     /* a StringBuilder's bytes, read-only; not Index[u8] */
    SQ_AT,          /* through `at`, and `at_mut` for a mutable place */
    SQ_PARAM,       /* through a type parameter's constraints */
} SeqIndex;

typedef enum {
    SL_NONE,        /* not-iterable, also with a `mut` name */
    SL_RANGE,       /* rule 1: a copy of the range */
    SL_ELEMS,       /* rule 2: each element in place (arrays, slices, List) */
    SL_PROTOCOL,    /* rule 3: `iter()` or `next` (for_protocol) */
} SeqLoop;

typedef struct SeqCaps {
    TypeId as;          /* the type whose operations these are: t, the
                         * built-in sequence or range a distinct t is over,
                         * or the type that declares `at` (method_holder) */
    TypeId elem;        /* the element of `a[i]`; 0 when SQ_NONE */
    DeclId at, at_mut;  /* SQ_AT: the methods of `as`, at_mut 0 unless
                         * index_mut; their signatures below */
    TypeId at_sig, at_mut_sig;
    uint8_t index;      /* SeqIndex */
    uint8_t loop;       /* SeqLoop of `for (x in e)` */
    bool index_mut;     /* IndexMut[elem]: `a[i]` of a mutable `a` is a
                         * mutable place (a slice's: of any `a`) */
    bool len;           /* Len */
    bool slices;        /* `a[i..j]` gives `[]elem` (a `str` for SQ_STR) */
    bool loop_mut;      /* `for (mut x in e)`: rule 2 with mutable elements,
                         * or rule 4 (IndexMut[T] and Len) */
} SeqCaps;

/* The SeqCaps of t, as seen from `file`. t is resolved: not a variable of
 * inference, not a reference to auto-dereference. Cheap for the built-in
 * sequences; a nominal type or parameter costs a method lookup and the
 * memoized conformance questions. */
void seq_caps(Compiler *c, uint32_t file, TypeId t, SeqCaps *out);
/* The generic function that a `dyn` table holds an instance of for the
 * built-in method `name` of type t (8.6), with its type arguments in
 * *targs (*nt of them): std/prelude's dyn_builtin_eq, dyn_builtin_cmp and
 * dyn_builtin_clone, std/hash's dyn_builtin_hash, or the wrapper that
 * builtin.c generates for a method of its table, whose arguments are t,
 * then the method's argument and result types (sig, from
 * builtin_method_sig). 0 for other names (`format` and `next` have slots
 * of their own, a declared method its own instance). */
DeclId builtin_method_fn(Compiler *c, TypeId t, Sym name, TypeId sig, const TypeId **targs, uint32_t *nt);

/* ---- Built-in methods without a declaration (builtin.c) ---------------------- */

/* A method of builtin.c's table for a receiver of type t: its signature
 * (TY_FN, the receiver first, in its mode), its BuiltinMethod, whether it
 * is `pure`, and the element type that must have `==` for it to exist
 * (`contains` of an array or slice, 5.7), or 0. */
typedef struct BuiltinSig {
    TypeId sig;
    uint8_t bm;
    bool pure;
    TypeId needs_eq;
} BuiltinSig;
bool builtin_call_sig(Compiler *c, TypeId t, Sym name, BuiltinSig *out);
/* As builtin_call_sig, with `integer` for a type parameter that `Integer`
 * constrains, which has the bit methods of 3.2. */
bool builtin_call_sig_of(Compiler *c, TypeId t, Sym name, bool integer, BuiltinSig *out);
/* The name of the wrapper of `name` that builtin_wrappers_text declares,
 * in buf; NULL when it has none. */
const char *builtin_wrapper_name(Compiler *c, Sym name, char *buf, size_t n);
/* The text of the wrappers, a file of std/prelude. */
const char *builtin_wrappers_text(Compiler *c);

/* ---- Errors (9.5) ---------------------------------------------------------- */

/* Whether a value of type t converts to `Error`: it is sendable and
 * conforms to `Format`. */
bool error_converts(Compiler *c, TypeId t);

/* Whether an ATTRIBUTE node names an attribute of 4.7 (on a function,
 * anything else is a decorator). */
bool is_attribute(Compiler *c, const Ast *ast, NodeId attr);
/* Rewrites each decorated function's body into its decorator calls (4.8;
 * decorate.c). Runs after program_resolve, before the bodies are checked. */
void program_decorate(Compiler *c);
/* The type arguments decorate.c fixed for the decorator call `call` of
 * file `file`, or NULL. */
TypeId *decorator_targs(Compiler *c, uint32_t file, NodeId call);
/* The number of function literal `lit` among the literals of declaration
 * d (test-contract 7.2): from 1 in the order they start in the source,
 * nested ones included; 0 for the body of a decorated function passed to
 * its innermost decorator; past the source literals for the wrappers of
 * further decorators. UINT32_MAX when lit is not in d. */
uint32_t fn_lit_number(Compiler *c, DeclId d, NodeId lit);

/* ---- Small utilities shared by the passes --------------------------------- */

/* Reports a diagnostic at a node's first byte, about its range
 * (node_range_end). */
void diag_at(Compiler *c, const Ast *ast, NodeId node, const char *slug, const char *fmt, ...)
    BHOPC_PRINTF(5, 6);
/* The end of the source range a diagnostic at a node is about (DESIGN.md
 * 1, "Diagnostics"): the name of a declaration (`fn T.name`), the head of
 * a statement or expression with a body (`for (x in xs)`, `match (e)`,
 * `let x: T`), the whole span of any other node. */
uint32_t node_range_end(Compiler *c, const Ast *ast, NodeId node);
/* Reports that a construct the bootstrap compiler does not implement yet
 * was used: the tool failure `not-implemented`, not a diagnostic, and the
 * driver then exits 2 (test contract 1: an internal limitation, never a
 * verdict on the program). */
void not_implemented(Compiler *c, const Ast *ast, NodeId node, const char *what);

#endif
