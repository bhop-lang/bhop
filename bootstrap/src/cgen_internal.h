/* Internal shared types and declarations for C codegen
 * (`cgen.c`, `cgen_types.c`, `cgen_builtin.c`, `cgen_task.c`). */
#ifndef BHOP_CGEN_INTERNAL_H
#define BHOP_CGEN_INTERNAL_H

#include "cgen.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "cname.h"
#include "lower.h"
#include "platform.h"

static inline void cg_finish_capture(FILE *out, char **text, size_t *len)
{
    if (!platform_capture_finish(out, text, len))
        fatal("cannot finish generated C output");
}

struct Cgen {
    Compiler *c;
    /* While a statement's destination is emitted: that place, whose box
     * is made if it ends in an indirect field whose value moved out. */
    const KirPlace *ensure;
    /* While a place is emitted that is written or mutably borrowed: that
     * place, whose errors held out of line are made its own (5.6). */
    const KirPlace *cow;
    U32Map hb_memo;             /* holds_box: type -> 1 no, 2 yes */
    FILE *out;
    const KirBody *b;           /* the body being emitted */
    const char *fn_sym;         /* its symbol (inst_sym), for its helpers' */
    bool failed;
    uint32_t line_file, line;   /* the last #line emitted */
    uint32_t col;               /* the last `#col` emitted (emit_line) */
    /* The body being emitted was generated for a declaration (body_place):
     * the place its lines are attributed to; anchor_file UINT32_MAX else. */
    uint32_t anchor_file, anchor_line;
    /* Inside a lane loop (6.4): the C suffix selecting the current lane
     * of a vector, matrix or complex operand, such as ".a[bhop_i]". */
    const char *lane;
    /* While a KC_TRY conversion is emitted (emit_cast): its number, from
     * 1, whose label a failed check jumps to, leaving bhop_ok false, and
     * the destination is the local bhop_tv. */
    uint32_t try_cast;
    uint32_t try_count;
    const KirProgram *kp;
    CgShared *sh;               /* what records of one program share */
    /* Inside a function body, whose constants of aggregate C types are
     * static objects (hoisted_const). */
    bool hoist;
    /* Lane helpers (emit_lane_call): while one is emitted, the statement
     * it computes, whose destination and operands it reaches through its
     * parameters. */
    const KirStmt *helper;
    /* Per local of the body being emitted: for a temporary that only
     * copies a place into a large argument passed by pointer
     * (plan_forwards), that place, whose address the call passes instead;
     * its copy is not written. NULL for the others, or no array. */
    const KirPlace **fwd;
    /* vtp_ref's memo: per KirVtNode, the hash of its path, once known. */
    Hash *vtp_hash;
    uint32_t vtp_known;         /* nodes [1, vtp_known) hashed */
    /* Emitting compare glue, whose code every record that uses it copies
     * and which must not depend on the use it was lowered for: no #line,
     * and no location of its own (it cannot panic). */
    bool neutral;
    /* The body of a `@track_caller` function (4.7): its panics are
     * reported at the location in its hidden bhop_tc argument. */
    bool track;
    /* The body being emitted keeps a frame record (emit_frame): bhop_r0
     * tracks whether _0 holds a value needing destruction. */
    bool frame, r0;
    /* The body being emitted writes its result through bhop_out
     * (ret_byptr): _0 is `(*bhop_out)`, and the frame record holds a
     * pointer to it. */
    bool ret_ptr;
    /* Per local of the body being emitted: its address is taken (a
     * reference, slice, view or `dyn` of a place in it), so that a call
     * may write its result straight into it only where no reference to
     * it reaches (out_direct, ref_reaches). The blocks' predecessors
     * (pred_at[bb] .. pred_at[bb + 1] in preds) and a visit stamp per
     * block, for the search. */
    uint8_t *addr_taken;
    uint32_t *pred_at, *preds, *pstamp, pstamp_n;
    uint32_t *rpo;          /* a block's place in reverse postorder, from 1; 0 unreachable */
    bool *looped;           /* blocks a retreating edge's span covers */
    uint64_t *take_at;      /* a local's first reference: rpo << 32 | statement */
    /* The frame's cleanups are cells (emit_frame_cells), not a record
     * with a cleanup call; fflag lists the owners' flags, cleared at
     * each return. */
    bool cells;
    uint32_t *fflag, nfflag;
    uint8_t *cold;          /* owners whose flag no unwinding statement sees set (frame_needed) */
    uint8_t **dead_drops;   /* per block/statement: drop flag proven false (frame_needed) */
    /* While a body's blocks are emitted into a buffer (emit_body): per
     * block, the span of its return's flag clears in the buffer, or -1,
     * which plan_scopes leaves out and emit_body writes again for the
     * flags in scope there. */
    long *rcs, *rce;
    BlockId cur_bb;
    /* Per local, its C block's index + 1 (plan_scopes), or NULL; and the
     * bytes the deepest nest of those blocks saves on the stack check's
     * estimate of the frame. */
    const uint32_t *scoped;
    uint64_t scope_saved;
    uint8_t *fpure;             /* free_pure, by drop glue id: 0 unknown, 1 yes, 2 no, 3 asking */
    /* What is made for the body being emitted alone, released after it. */
    Arena body;
    /* emit_place_upto: the type each projection of the place applies to
     * (in the compiler's arena, reused). */
    Vec(TypeId) proj_t;
    KirTraceQuery trace_query;
    CgOpts o;
    CgRecord *rec;
    /* The piece being written, which needs what it names; UINT32_MAX
     * outside one. While a type definition is written, the types it
     * holds by value are needed by value (byval). */
    uint32_t cur;
    bool byval;
    Vec(uint32_t) pid;          /* per piece: what it is of (a TypeId, InstId, ...) */
    Vec(uint32_t) paux;         /* per piece: more of it (KTI: the drop glue; THUNK: the type) */
    Vec(uint32_t) stamp;        /* per piece: who last needed it (need) */
    Vec(uint32_t) todo;         /* pieces whose sections are still to write */
    Vec(uint8_t) define;        /* per piece: its code is to be written here */
    uint32_t *slots;            /* name -> piece index + 1, open addressing */
    uint32_t nslots;
    U32Map global_init;         /* DeclId -> index in inits + 1 (cg_add_global) */
    Vec(const ConstValue *) inits;
};

/* What the records of one program share, sized by the program, so that
 * making many small records costs no more than one large one. */
struct CgShared {
    const KirBody **by_inst;    /* per InstId: its body, or NULL */
    Hash *inst_h;               /* per InstId: the hash naming it (inst_hash) */
    const char **inst_s;        /* per InstId: its symbol (inst_sym), or NULL */
    const char **inst_c;        /* per InstId: its C identifier (inst_cname), or NULL */
    uint8_t *inst_ok;
    uint32_t ninst;             /* capacity of the three */
    uint32_t nbodies;           /* bodies of the program indexed */
    const char **tnames;        /* per TypeId: "T<h>" */
    uint32_t ntnames;
};

/* Writing a section: output goes to a buffer that becomes the section. */
typedef struct SecSave {
    FILE *out;
    char *buf;
    size_t len;
    uint32_t cur;
    bool byval;
    uint32_t line_file, line, col;
} SecSave;

/* The C signature of an instance: its result and parameters, with a
 * `mut` parameter and one passed by pointer (lower_param_by_ref) as a
 * borrow. */
typedef struct FnSig {
    TypeId ret;
    uint32_t n;
    TypeId *p;
    uint8_t *mode;              /* per parameter: 0, SIG_BYREF, SIG_MUT or SIG_BYPTR */
    bool env;                   /* a closure: the first parameter is its environment */
    bool ret_ptr;               /* the result is written through `bhop_out` (ret_byptr) */
    bool track;                 /* a trailing caller location */
} FnSig;

enum { SIG_BYREF = 1, SIG_MUT = 2, SIG_BYPTR = 3 };

/* Shared core helpers defined in cgen.c */
void emit(Cgen *g, const char *fmt, ...) BHOPC_PRINTF(2, 3);
void unsupported(Cgen *g, const char *what);
char *hexname(Cgen *g, const char *prefix, Hash h);
uint32_t find_piece(Cgen *g, const char *name);
uint32_t add_piece(Cgen *g, const char *name, CgKind kind, uint32_t id, uint32_t aux, bool owned,
                   Hash owner);
void need(Cgen *g, uint32_t idx, bool byval);
uint32_t need_named(Cgen *g, const char *name, CgKind kind, uint32_t id, uint32_t aux, bool owned,
                    Hash owner);
bool sec_open(Cgen *g, SecSave *s, uint32_t piece);
void sec_close(Cgen *g, SecSave *s, uint32_t sec);
const char *sc_decl(bool owned);
const char *sc_def(bool owned);
const char *cid(Cgen *g, Sym s);
const char *uint_wide(TypeId t);
void emit_min(Cgen *g, TypeId t);
void emit_c_string(Cgen *g, const char *s, size_t n);
void emit_message_string(Cgen *g, const char *s);
bool is_void(Cgen *g, TypeId t);
void emit_check(Cgen *g, Span s, const char *kind, const char *msg);
void emit_sym(Cgen *g, const char *cname, const char *sym);
const char *type_role_sym(Cgen *g, TypeId t, const char *role, Hash h);
bool inst_tracks(Cgen *g, InstId inst);
const char *fn_ref(Cgen *g, InstId inst);
bool enum_drop_hook(Cgen *g, InstId inst);
bool inline_enum_drop(Cgen *g, TypeId t);
void emit_formatter(Cgen *g, uint32_t id, const char *name);
uint32_t part_glue(Cgen *g, TypeId t);
const char *step_field_name(Cgen *g, DeclId d, uint32_t i);
bool err_boxed(Cgen *g, TypeId t);
void emit_size_align(Cgen *g, TypeId t);
void emit_place(Cgen *g, const KirPlace *p);
void emit_loc(Cgen *g, Span s);
void emit_track_arg(Cgen *g, bool preceding, const Span *site);
void emit_operand(Cgen *g, const KirOperand *o);
bool fn_sig(Cgen *g, InstId inst, FnSig *s);
const KirOperand *op_at(Cgen *g, uint32_t first, uint32_t i);
const char *karg_fn(Cgen *g, TypeId t);
void emit_to_error(Cgen *g, TypeId t, const KirOperand *a, const char *expr);
uint8_t fnv_mode(Cgen *g, TypeId ft, uint32_t i);
void emit_fn_ptr_type(Cgen *g, TypeId ft);
const char *sym_of_desc(Cgen *g, const char *desc, Hash h);
const char *type_role_desc(Cgen *g, TypeId t, const char *role);
char *readable_name(Cgen *g, const char *prefix, Hash h, const char *part);
const char *helper_named(Cgen *g, const char *prefix, const char *text, size_t len, const char *desc,
                         const char *part);

/* Type declarations, layout, and glue defined in cgen_types.c */
TypeId repr(Cgen *g, TypeId t);
bool is_aggregate(Cgen *g, TypeId t);
bool lanewise(Cgen *g, TypeId t);
TypeId lane_type(Cgen *g, TypeId t);
bool is_half(TypeId t);
const char *half_name(TypeId t);
uint32_t need_type(Cgen *g, TypeId t, bool byval);
void emit_ctype(Cgen *g, TypeId t);
void emit_held_ctype(Cgen *g, TypeId t);
void emit_ctype_v(Cgen *g, TypeId t, bool byval);
const char *field_name(Cgen *g, DeclId d, uint32_t i);
const char *pfield_name(Cgen *g, DeclId d, uint32_t v, uint32_t i);
const char *variant_name(Cgen *g, DeclId d, uint32_t v);
void gen_type(Cgen *g, uint32_t idx);
const char *cat(Cgen *g, const char *a, const char *b, const char *c, const char *d);
const char *glue_ref_exact(Cgen *g, CgKind kind, uint32_t id);
const char *glue_ref(Cgen *g, CgKind kind, uint32_t id);
uint32_t kind_glue(Cgen *g, CgKind kind, TypeId t);
void gen_glue(Cgen *g, uint32_t idx);
const char *kti_ref(Cgen *g, TypeId vt, uint32_t drop);
void gen_kti(Cgen *g, uint32_t idx);
const char *fmt_ref(Cgen *g, uint32_t id);
void gen_fmt(Cgen *g, uint32_t idx);

/* Builtin / std/math / prelude intrinsic emission defined in cgen_builtin.c */
void emit_intrinsic(Cgen *g, const KirStmt *st, const char *name);

/* Structured concurrency / spawn / select emission defined in cgen_task.c */
void emit_errbox_new(Cgen *g, TypeId e, const char *addr);
void emit_spawn(Cgen *g, const KirStmt *st);
bool emit_task_runtime(Cgen *g, const KirStmt *st);

#endif /* BHOP_CGEN_INTERNAL_H */
