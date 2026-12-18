/* C emission: KIR to C11, plus one wrapper file per imported C header.
 * See bootstrap/DESIGN.md sections 2.1 and 6.
 *
 * The output includes runtime/bhop_rt.h and is compiled together with
 * runtime/bhop_rt.c by the driver. It uses GCC/Clang builtins
 * (__builtin_*_overflow, __int128) and relies on two's complement
 * conversions of out-of-range values to signed types, which both compilers
 * define. Every runtime check is explicit in the emitted code, so the
 * meaning of a program does not depend on the C compiler's optimization
 * level or on undefined behavior; the driver also passes
 * -fno-strict-aliasing and -ffp-contract=off.
 *
 * Code is made in *records* (DESIGN.md 9.8): a record holds the *pieces*
 * of one unit of code generation, each a C entity with a stable name
 * (cname.h): a type, a function, glue, a table, a global. A piece has up
 * to four sections, written to a translation unit in this order: type
 * declarations, type definitions, declarations, code. A record also holds
 * copies of the pieces of other units that its code refers to: their
 * declarations, which it writes itself, and for a type of another unit
 * only its name and owner, whose record holds the definition. A
 * translation unit is written from the records of the code it defines
 * (cg_write_tu), so the C of each declaration does not depend on which
 * other declarations the program has, and the build cache can keep
 * records and compile each module's code on its own (DESIGN.md 9.9). */
#ifndef BHOPC_CGEN_H
#define BHOPC_CGEN_H

#include <stdio.h>

#include "cache.h"
#include "kir.h"

enum { CG_TDECL, CG_TDEF, CG_PROTO, CG_CODE, CG_NSEC };

/* What a piece is. */
typedef enum CgKind {
    CK_TYPE,                    /* T<h>: an aggregate's typedef and definition */
    CK_FN,                      /* kf_<h>: a function instance */
    CK_DROP, CK_RET, CK_OWN, CK_PARTS, CK_STEP,     /* glue of a type */
    CK_DROPV,                   /* kdropv_<h>: drop glue taking void * */
    CK_KTI,                     /* kti_<h>: an object type's descriptor */
    CK_FMT,                     /* kfmt_<h>: a formatter */
    CK_VT,                      /* kv_<h>: a method table */
    CK_THUNK,                   /* kd_<h>: a method slot's code */
    CK_TRAMP,                   /* kt_<h>: a named function as a value */
    CK_GLOBAL,                  /* kg_<h>, ko_<h>: a module-level variable */
    CK_ONCE,                    /* kgo_<h>: a `once let`'s accessor */
    CK_FILE,                    /* bhop_file_<h>: a source path */
    CK_HELPER,                  /* kl_<h>: a lane helper */
    CK_MAIN,                    /* bhop_main */
    CK_CFN,                     /* bhop_x_<name>: an `extern fn`'s declaration */
    CK_FREE,                    /* kfree_<h>: free glue of a type (DESIGN.md 7.6) */
    CK_FREEV,                   /* kfreev_<h>: free glue taking void * */
    CK_SHTR,                    /* ksh_<h>: the `shared` handles a value holds,
                                   for the leak report (test contract 2.5) */
    CK_BSTEP,                   /* kbstep_<h>: step glue of a box's value (bhop_rt.h) */
    CK_COUNT
} CgKind;

typedef struct CgNeed {
    uint32_t piece;             /* index in the record */
    bool byval;                 /* a type a definition holds by value */
} CgNeed;

typedef struct CgPiece {
    const char *name;
    uint8_t kind;               /* CgKind */
    /* Defined by another unit's record (owner): this record holds only
     * its declarations, and for a type not even its definition. */
    bool ext;
    /* An `@inline` function or small enum drop whose code is copied into
     * translation units that call it (cg_write_tu). */
    bool inl;
    Hash owner;
    const char *sec[CG_NSEC];   /* NUL-terminated, or NULL */
    Vec(CgNeed) needs;
} CgPiece;

typedef struct CgRecord {
    Vec(CgPiece) pieces;
    bool long_fn;               /* some function is too long to optimize */
    /* It defines code that runs without a call in the program: `bhop_main`,
     * which the runtime calls, or an `@export` function's entry, which C
     * may call. Code generation keeps what these reach (DESIGN.md 6.2). */
    bool root;
    bool c_exports;             /* defines a C entry point */
    /* Nominal types whose definitions it holds, for the build log. */
    Vec(TypeId) types;
} CgRecord;

/* How a run makes records. In split mode, each piece another unit owns
 * (cname.h, cn_unit_*) is declared, not defined; without it, one record
 * holds the whole program. */
typedef struct CgShared CgShared;
typedef struct CgOpts {
    bool split;
    Hash self;                  /* split: the unit whose record this is */
    /* Tables of the program that its records share (cg_shared_new), or
     * NULL for tables of this record's own. */
    CgShared *sh;
} CgOpts;

CgShared *cg_shared_new(Compiler *c);

typedef struct Cgen Cgen;

Cgen *cg_begin(Compiler *c, const KirProgram *kp, CgOpts opts);
/* The code of a body: its function, and the closures, compare glue and
 * other pieces it uses. */
void cg_add_body(Cgen *g, const KirBody *b);
/* The code of nominal type t in its own unit's record: its definition,
 * its descriptor and the glue other records name, with drop glue `drop`
 * (0: none) as lower_type_glue gives it. */
void cg_add_type_code(Cgen *g, TypeId t, uint32_t drop);
/* A module-level variable with its initial value. */
void cg_add_global(Cgen *g, DeclId d, const ConstValue *init);
/* `bhop_main`, which the runtime calls. */
void cg_add_main(Cgen *g);
/* Finishes the record. Returns NULL, after a message on standard error
 * and counting it in c->unimplemented, when the KIR uses a construct the
 * emitter does not support yet. */
CgRecord *cg_end(Cgen *g);

/* The record of another unit, for a type definition (NULL: none). */
typedef const CgRecord *(*CgResolve)(void *ctx, Hash owner);

/* Writes a translation unit holding the records' code to `out`. In split
 * mode, the functions and variables of the records are extern, the rest
 * static; otherwise everything is static. `inl`, when not NULL, gives the
 * record to copy inline code from (CgPiece.inl),
 * or NULL when it is not copied: the unit then holds a `static inline`
 * copy of each such function its code calls, under the function's own
 * name (DESIGN.md 9.9). Returns false when a type's definition cannot be
 * found. */
bool cg_write_tu(Compiler *c, const CgRecord *const *recs, uint32_t n, bool split, CgResolve resolve,
                 CgResolve inl, void *ctx, FILE *out);

/* Records in the build cache. */
void cg_encode(const CgRecord *r, Buf *b);
CgRecord *cg_decode(Arena *a, Rd *rd);

/* Builds the whole-program record without writing a translation unit. */
CgRecord *cgen_program_record(Compiler *c, const KirProgram *kp);

/* Writes a whole-program record as `nshards` split translation units so
 * the C compiler can compile them in parallel. Returns false on I/O error. */
bool cg_write_program_shards(Compiler *c, const CgRecord *rec, FILE *const *outs, uint32_t nshards);

/* Writes the program as C to `out`: one record, one translation unit,
 * holding only the code that `bhop_main` and the `@export` functions reach
 * (DESIGN.md 6.2). Returns the record (whose long_fn says that the file
 * holds a function so long that it must be compiled without
 * optimization, DESIGN.md 6, and whose types are the nominal types whose
 * definitions the file holds, for the build log), or NULL when cg_end
 * fails. */
const CgRecord *cgen_program(Compiler *c, const KirProgram *kp, FILE *out);

/* Canonical BunnyHopper debug symbol name for a KIR function/closure/glue instance. */
const char *kir_inst_sym(Compiler *c, const KirProgram *kp, InstId inst);

#endif
