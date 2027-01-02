/* C emission (cgen.h). See bootstrap/DESIGN.md section 6. */
#define _POSIX_C_SOURCE 200809L
#include "cgen_internal.h"

#include <ctype.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>

#include "cname.h"
#include "dbgmap.h"
#include "lower.h"

CgShared *cg_shared_new(Compiler *c)
{
    CgShared *sh = arena_alloc(&c->arena, sizeof *sh);
    memset(sh, 0, sizeof *sh);
    return sh;
}

/* Indexes the bodies and instances made since the last record. */
static void sh_sync(Compiler *c, CgShared *sh, const KirProgram *kp)
{
    uint32_t ni = kp->instances.len + 1;
    if (ni > sh->ninst) {
        uint32_t n = sh->ninst ? sh->ninst : 256;
        while (n < ni)
            n *= 2;
        const KirBody **bi = arena_alloc(&c->arena, n * sizeof *bi);
        Hash *ih = arena_alloc(&c->arena, n * sizeof *ih);
        uint8_t *ok = arena_alloc(&c->arena, n);
        const char **is = arena_alloc(&c->arena, n * sizeof *is), **ic = arena_alloc(&c->arena, n * sizeof *ic);
        memset(bi, 0, n * sizeof *bi);
        memset(ok, 0, n);
        memset(is, 0, n * sizeof *is);
        memset(ic, 0, n * sizeof *ic);
        if (sh->ninst) {
            memcpy(bi, sh->by_inst, sh->ninst * sizeof *bi);
            memcpy(ih, sh->inst_h, sh->ninst * sizeof *ih);
            memcpy(ok, sh->inst_ok, sh->ninst);
            memcpy(is, sh->inst_s, sh->ninst * sizeof *is);
            memcpy(ic, sh->inst_c, sh->ninst * sizeof *ic);
        }
        sh->inst_s = is;
        sh->inst_c = ic;
        sh->by_inst = bi;
        sh->inst_h = ih;
        sh->inst_ok = ok;
        sh->ninst = n;
    }
    for (uint32_t i = sh->nbodies; i < kp->bodies.len; i++)
        sh->by_inst[kp->bodies.items[i]->inst] = kp->bodies.items[i];
    sh->nbodies = kp->bodies.len;
}

void emit(Cgen *g, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g->out, fmt, ap);
    va_end(ap);
}

void unsupported(Cgen *g, const char *what)
{
    if (!g->failed)
        tool_fail("not-implemented", "code generation not implemented yet: %s", what);
    g->failed = true;
    g->c->unimplemented++;
}

/* ---- Pieces (cgen.h) ------------------------------------------------------------ */

char *hexname(Cgen *g, const char *prefix, Hash h)
{
    char hex[17];
    cn_hex(h, hex);
    size_t n = strlen(prefix) + 17;
    char *s = arena_alloc(&g->c->arena, n);
    snprintf(s, n, "%s%s", prefix, hex);
    return s;
}

static Hash hash2(uint64_t seed, Hash a, uint64_t b)
{
    Hasher h;
    hasher_init(&h, seed);
    hasher_hash(&h, a);
    hasher_u64(&h, b);
    return hasher_done(&h);
}

uint32_t find_piece(Cgen *g, const char *name)
{
    if (!g->nslots)
        return 0;
    uint32_t mask = g->nslots - 1;
    for (uint32_t i = hash_bytes(name, strlen(name)) & mask;; i = (i + 1) & mask) {
        uint32_t v = g->slots[i];
        if (!v)
            return 0;
        if (!strcmp(g->rec->pieces.items[v - 1].name, name))
            return v;
    }
}

static void slot_put(Cgen *g, uint32_t idx)
{
    uint32_t mask = g->nslots - 1;
    const char *name = g->rec->pieces.items[idx].name;
    uint32_t i = hash_bytes(name, strlen(name)) & mask;
    while (g->slots[i])
        i = (i + 1) & mask;
    g->slots[i] = idx + 1;
}

/* Whether code owned by unit `owner` is defined in this record. */
static bool here(Cgen *g, Hash owner)
{
    return !g->o.split || hash_eq(owner, g->o.self);
}

/* A new piece. Its sections are written later (cg_end), its code when
 * `define`. */
uint32_t add_piece(Cgen *g, const char *name, CgKind kind, uint32_t id, uint32_t aux, bool owned,
                          Hash owner)
{
    Compiler *c = g->c;
    CgRecord *r = g->rec;
    if ((r->pieces.len + 1) * 2 > g->nslots) {
        uint32_t n = g->nslots ? g->nslots * 2 : 256;
        g->slots = arena_alloc(&c->arena, n * sizeof *g->slots);
        memset(g->slots, 0, n * sizeof *g->slots);
        g->nslots = n;
        for (uint32_t i = 0; i < r->pieces.len; i++)
            slot_put(g, i);
    }
    bool ext = owned && !here(g, owner);
    CgPiece p = { .name = name, .kind = (uint8_t)kind, .ext = ext, .owner = owned ? owner : (Hash){ 0, 0 } };
    vec_push(&c->arena, &r->pieces, p);
    vec_push(&c->arena, &g->pid, id);
    vec_push(&c->arena, &g->paux, aux);
    vec_push(&c->arena, &g->stamp, 0);
    vec_push(&c->arena, &g->define, (uint8_t)!ext);
    uint32_t idx = r->pieces.len - 1;
    slot_put(g, idx);
    vec_push(&c->arena, &g->todo, idx);
    return idx;
}

/* Records that the current piece needs piece idx. */
void need(Cgen *g, uint32_t idx, bool byval)
{
    if (g->cur == UINT32_MAX || g->cur == idx)
        return;
    uint32_t base = (g->cur + 1) * 2;
    uint32_t st = g->stamp.items[idx];
    if (st == base + 1 || (st == base && !byval))
        return;
    g->stamp.items[idx] = base + (byval ? 1 : 0);
    CgNeed *n = g->rec->pieces.items[g->cur].needs.items;
    uint32_t nn = g->rec->pieces.items[g->cur].needs.len;
    if (byval && st == base) {
        /* Needed before, but not by value: now it is. */
        for (uint32_t i = nn; i-- > 0;)
            if (n[i].piece == idx) {
                n[i].byval = true;
                return;
            }
    }
    vec_push(&g->c->arena, &g->rec->pieces.items[g->cur].needs, ((CgNeed){ idx, byval }));
}

/* The piece named `name`, made by `make` when it is new, needed by the
 * current one. */
uint32_t need_named(Cgen *g, const char *name, CgKind kind, uint32_t id, uint32_t aux, bool owned,
                           Hash owner)
{
    uint32_t idx = find_piece(g, name);
    if (idx)
        idx--;
    else
        idx = add_piece(g, name, kind, id, aux, owned, owner);
    need(g, idx, false);
    return idx;
}

bool sec_open(Cgen *g, SecSave *s, uint32_t piece)
{
    s->out = g->out;
    s->cur = g->cur;
    s->byval = g->byval;
    s->line_file = g->line_file;
    s->line = g->line;
    s->col = g->col;
    s->buf = NULL;
    s->len = 0;
    FILE *f = platform_capture_open(&s->buf, &s->len);
    if (!f) {
        unsupported(g, "a piece of code (out of memory)");
        return false;
    }
    g->out = f;
    g->cur = piece;
    g->byval = false;
    g->line_file = UINT32_MAX;
    return true;
}

void sec_close(Cgen *g, SecSave *s, uint32_t sec)
{
    cg_finish_capture(g->out, &s->buf, &s->len);
    CgPiece *p = &g->rec->pieces.items[g->cur];
    if (s->len)
        p->sec[sec] = arena_strndup(&g->c->arena, s->buf, s->len);
    free(s->buf);
    g->out = s->out;
    g->cur = s->cur;
    g->byval = s->byval;
    g->line_file = s->line_file;
    g->line = s->line;
    g->col = s->col;
}

/* The storage class of a piece's declaration and definition: `static`
 * for one each user copies, else the macros that cg_write_tu defines. */
const char *sc_decl(bool owned)
{
    return owned ? "BHOP_DECL " : "static ";
}

const char *sc_def(bool owned)
{
    return owned ? "BHOP_DEF " : "static ";
}

/* A BunnyHopper name as part of a C identifier: itself when it is ASCII,
 * else the hex of its hash. */
const char *cid(Cgen *g, Sym s)
{
    const char *t = sym_text(&g->c->names, s);
    for (const char *p = t; *p; p++)
        if ((unsigned char)*p >= 0x80)
            return hexname(g, "x", hash_of(t, strlen(t)));
    return t;
}

/* ---- Types ------------------------------------------------------------------- */

const char *uint_wide(TypeId t)
{
    uint32_t bits = type_bits(t);
    return bits <= 32 ? "uint32_t" : bits <= 64 ? "uint64_t" : "bhop_u128";
}

/* A C expression of type `t` for the integer -mag (neg) or mag. */
static void emit_int(Cgen *g, TypeId t, bool neg, unsigned __int128 mag)
{
    if (mag >> 64) {
        emit(g, "((");
        emit_ctype(g, t);
        emit(g, ")%s(((bhop_u128)UINT64_C(%" PRIu64 ") << 64) | UINT64_C(%" PRIu64 ")))",
             neg ? "-" : "", (uint64_t)(mag >> 64), (uint64_t)mag);
        return;
    }
    emit(g, "((");
    emit_ctype(g, t);
    if (neg && mag)
        emit(g, ")(-(bhop_i128)UINT64_C(%" PRIu64 ")))", (uint64_t)mag);
    else
        emit(g, ")UINT64_C(%" PRIu64 "))", (uint64_t)mag);
}

void emit_min(Cgen *g, TypeId t)
{
    uint32_t bits = type_bits(t);
    if (!type_is_signed(t))
        emit_int(g, t, false, 0);
    else
        emit_int(g, t, true, (unsigned __int128)1 << (bits - 1));
}

static void emit_max(Cgen *g, TypeId t)
{
    uint32_t bits = type_bits(t);
    unsigned __int128 m = bits == 128 ? ~(unsigned __int128)0 : ((unsigned __int128)1 << bits) - 1;
    if (type_is_signed(t))
        m >>= 1;
    emit_int(g, t, false, m);
}

/* ---- Places and operands ---------------------------------------------------- */

/* The type of the part projection pj selects of a value of type t. */
static TypeId proj_type(Cgen *g, TypeId t, const KirProj *pj)
{
    Compiler *c = g->c;
    t = repr(g, t);
    switch (pj->kind) {
    case KP_FIELD:
        if (type_kind(c, t) == TY_RANGE)
            return pj->a < 2 || pj->a == 5 || pj->a == 6 ? type_elem(c, t) : pj->a == 2 ? TY_U128 : TY_BOOL;
        if (type_kind(c, t) == TY_PAYLOAD) {
            Variant *v = decl_variant(c, type_get(c, t)->a, (uint32_t)type_get(c, t)->n);
            return c->prog->fields.items[v->first_field + pj->a].type;
        }
        return decl_field(c, type_decl(c, t), pj->a)->type;
    case KP_PAYLOAD:
        return type_payload(c, type_decl(c, t), pj->a);
    case KP_TUPLE:
        return type_list(c, t)[pj->a];
    case KP_INDEX:
        return type_kind(c, t) == TY_MATRIX ? type_vector(c, type_elem(c, t), (uint32_t)(type_get(c, t)->n & 0xFF))
                                            : type_elem(c, t);
    case KP_LANE: case KP_DEREF:
        return type_elem(c, t);
    case KP_VARIANT_FIELD: {
        Variant *v = decl_variant(c, type_decl(c, t), pj->a);
        return c->prog->fields.items[v->first_field + pj->b].type;
    }
    case KP_OPT_VALUE:
        if (type_kind(c, t) != TY_OPTIONAL)
            return t;                   /* niche optional is already its inner type */
        return type_elem(c, t);
    case KP_ERR_VALUE:
        return type_elem(c, t);
    case KP_ERR_ERROR:
        return type_err(c, t);
    }
    return t;
}


/* ---- Places and operands, continued ---------------------------------------------- */

static const char *cfn_ref(Cgen *g, DeclId d);
static void emit_c_call(Cgen *g, const KirStmt *st, bool void_dest);

/* `kg_<h>`: module-level variable d, a piece of its unit (cn_unit_decl). */
static const char *global_ref(Cgen *g, DeclId d)
{
    const char *name = hexname(g, "kg_", cn_decl(g->c, d));
    need_named(g, name, CK_GLOBAL, d, 0, true, cn_unit_decl(g->c, d));
    return name;
}

/* Whether projection pj of a value of type t reaches an indirect field
 * (4.4), held as a pointer to its box. */
static bool proj_indirect(Cgen *g, TypeId t, const KirProj *pj)
{
    Compiler *c = g->c;
    t = repr(g, t);
    if (pj->kind == KP_FIELD && type_kind(c, t) == TY_PAYLOAD) {
        Variant *v = decl_variant(c, (DeclId)type_get(c, t)->a, (uint32_t)type_get(c, t)->n);
        return pj->a < v->field_count && c->prog->fields.items[v->first_field + pj->a].indirect;
    }
    if (pj->kind == KP_VARIANT_FIELD && type_kind(c, t) == TY_ENUM) {
        Variant *v = decl_variant(c, type_decl(c, t), pj->a);
        return pj->b < v->field_count && c->prog->fields.items[v->first_field + pj->b].indirect;
    }
    return false;
}

/* The type of place p before its last projection. */
static TypeId place_parent_type(Cgen *g, const KirPlace *p)
{
    TypeId t = p->base_kind == KB_LOCAL ? g->b->locals.items[p->base].type : decl_get(g->c, p->base)->type;
    for (uint32_t i = 0; i + 1 < p->nproj; i++)
        t = proj_type(g, t, &g->b->projs.items[p->first_proj + i]);
    return t;
}

/* Whether place p ends in an indirect field. */
static bool place_boxed(Cgen *g, const KirPlace *p)
{
    if (!p->nproj)
        return false;
    return proj_indirect(g, place_parent_type(g, p), &g->b->projs.items[p->first_proj + p->nproj - 1]);
}

/* Whether an error union of type t holds its error out of line, as a
 * pointer to a counted block (types.c, type_error_boxed; DESIGN.md 5.6). */
bool err_boxed(Cgen *g, TypeId t)
{
    t = repr(g, t);
    return type_kind(g->c, t) == TY_ERRUNION && type_error_boxed(g->c, type_err(g->c, t));
}

/* Whether projection pj of a value of type t reaches an error held out of
 * line, through its pointer. */
static bool proj_errbox(Cgen *g, TypeId t, const KirProj *pj)
{
    return pj->kind == KP_ERR_ERROR && err_boxed(g, t);
}

/* Whether place p is an error held out of line: its box pointer is then
 * emit_box_slot. */
static bool place_errbox(Cgen *g, const KirPlace *p)
{
    if (!p->nproj)
        return false;
    return proj_errbox(g, place_parent_type(g, p), &g->b->projs.items[p->first_proj + p->nproj - 1]);
}

static void emit_place_upto(Cgen *g, const KirPlace *p, uint32_t n, bool slot);

/* `, sizeof(T), _Alignof(T)` of the C type of t. */
void emit_size_align(Cgen *g, TypeId t)
{
    emit(g, ", sizeof(");
    emit_held_ctype(g, t);
    emit(g, "), _Alignof(");
    emit_held_ctype(g, t);
    emit(g, ")");
}

/* The place p with only its first n projections. */
static void emit_place_n(Cgen *g, const KirPlace *p, uint32_t n)
{
    emit_place_upto(g, p, n, false);
}

/* The C lvalue of the box pointer of place p, which ends in an indirect
 * field (place_boxed). */
static void emit_box_slot(Cgen *g, const KirPlace *p)
{
    emit_place_upto(g, p, p->nproj, true);
}

/* The place p with only its first n projections: when `slot`, the last
 * of them an indirect field, as its box pointer. A destination of a
 * statement (Cgen.ensure) ending in an indirect field makes its box if
 * the value moved out. */
static void emit_place_upto(Cgen *g, const KirPlace *p, uint32_t n, bool slot)
{
    const KirBody *b = g->b;
    bool ensure = !slot && g->ensure == p && n == p->nproj && place_boxed(g, p);
    /* A place written or mutably borrowed copies a shared error held out
     * of line on its path first (bhop_errbox_unique). */
    bool cow = g->ensure == p || g->cow == p;
    TypeId bt = 0;
    if (ensure) {
        bt = repr(g, p->type);
        emit(g, "(*(");
        emit_held_ctype(g, bt);
        emit(g, " *)bhop_box_ensure((void **)&");
    }
    {
        /* The derefs' prefixes, the last projection's outermost. */
        TypeId t0 = p->base_kind == KB_LOCAL ? b->locals.items[p->base].type : decl_get(g->c, p->base)->type;
        g->proj_t.len = 0;
        for (uint32_t i = 0; i < n; i++) {
            vec_push(&g->c->arena, &g->proj_t, t0);
            t0 = proj_type(g, t0, &b->projs.items[p->first_proj + i]);
        }
        for (uint32_t i = n; i-- > 0;) {
            const KirProj *pj = &b->projs.items[p->first_proj + i];
            bool last = i + 1 == n;
            t0 = g->proj_t.items[i];
            if ((pj->kind == KP_TUPLE || pj->kind == KP_OPT_VALUE) && repr(g, proj_type(g, t0, pj)) == TY_VOID) {
                /* No C member: a borrow still points at the element's layout offset. */
                emit(g, "(*(bhop_void *)((unsigned char *)&");
            } else if (pj->kind == KP_DEREF || (!((slot || ensure) && last) && proj_indirect(g, t0, pj))) {
                emit(g, "(*");
            } else if (!(slot && last) && proj_errbox(g, t0, pj)) {
                if (cow) {
                    emit(g, "(*(");
                    emit_held_ctype(g, proj_type(g, t0, pj));
                    emit(g, " *)bhop_errbox_unique((void **)&");
                } else {
                    emit(g, "(*");
                }
            }
        }
    }
    TypeId t;
    if (p->base_kind == KB_LOCAL) {
        emit(g, "_%u", p->base);
        t = b->locals.items[p->base].type;
    } else if (decl_get(g->c, p->base)->kind == DK_TASK_LOCAL) {
        /* The running task's instance (BHOP_TL). */
        emit(g, "BHOP_TL(%s)", global_ref(g, p->base));
        t = decl_get(g->c, p->base)->type;
    } else {
        emit(g, "%s", global_ref(g, p->base));
        t = decl_get(g->c, p->base)->type;
    }
    Compiler *c = g->c;
    for (uint32_t i = 0; i < n; i++) {
        const KirProj *pj = &b->projs.items[p->first_proj + i];
        TypeId rt = repr(g, t);
        switch (pj->kind) {
        case KP_FIELD:
            if (type_kind(c, rt) == TY_RANGE)
                emit(g, ".f%u", pj->a);
            else if (type_kind(c, rt) == TY_PAYLOAD)
                emit(g, ".f_%s", pfield_name(g, (DeclId)type_get(c, rt)->a, (uint32_t)type_get(c, rt)->n, pj->a));
            else
                emit(g, ".f_%s", field_name(g, type_decl(c, rt), pj->a));
            break;
        case KP_PAYLOAD:
            emit(g, ".u.v_%s", variant_name(g, type_decl(c, rt), pj->a));
            break;
        case KP_TUPLE:
            if (repr(g, type_list(c, rt)[pj->a]) == TY_VOID) {
                uint64_t offset = 0;
                if (!type_tuple_elem_offset(c, rt, pj->a, &offset, NULL))
                    unsupported(g, "a tuple element without a layout");
                emit(g, " + %" PRIu64 "))", offset);
            } else {
                emit(g, ".e%u", pj->a);
            }
            break;
        case KP_INDEX:
            emit(g, type_kind(c, rt) == TY_SLICE || type_kind(c, rt) == TY_VIEW ? ".ptr[_%u]"
                    : type_kind(c, rt) == TY_BUF ? "[_%u]" : ".a[_%u]", pj->a);
            break;
        case KP_LANE:
            emit(g, ".a[%u]", pj->a);
            break;
        case KP_DEREF:
            emit(g, ")");
            break;
        case KP_VARIANT_FIELD:
            emit(g, ".u.v_%s.f_%s", variant_name(g, type_decl(c, rt), pj->a),
                 pfield_name(g, type_decl(c, rt), pj->a, pj->b));
            break;
        case KP_OPT_VALUE: case KP_ERR_VALUE:
            if (pj->kind == KP_OPT_VALUE && type_kind(c, rt) == TY_OPTIONAL && repr(g, type_elem(c, rt)) == TY_VOID)
                emit(g, " + 1))"); /* unit follows the presence byte */
            else if (!type_opt_niche(c, type_underlying(c, t)))     /* null is the zero reference */
                emit(g, ".value");
            break;
        case KP_ERR_ERROR:
            emit(g, ".error");
            if (!(slot && i + 1 == n) && proj_errbox(g, t, pj))
                emit(g, cow ? "))" : ")");
            break;
        }
        if ((pj->kind == KP_FIELD || pj->kind == KP_VARIANT_FIELD) && !((slot || ensure) && i + 1 == n)
            && proj_indirect(g, t, pj))
            emit(g, ")");
        t = proj_type(g, t, pj);
    }
    if (ensure)
    {
        emit_size_align(g, bt);
        emit(g, "))");
    }
}

void emit_place(Cgen *g, const KirPlace *p)
{
    const KirBody *b = g->b;
    if (g->helper) {
        const KirStmt *st = g->helper;
        if (p == &st->place) {
            emit(g, "(*bhop_hd)");
            return;
        }
        for (uint32_t i = 0; i < st->rv.nops; i++)
            if (p == &b->operands.items[st->rv.first_op + i].place) {
                emit(g, "(*bhop_ha%u)", i);
                return;
            }
    }
    emit_place_n(g, p, p->nproj);
}

/* `bhop_file_<h>`: the path of source file f, as panics report it. */
static const char *file_ref(Cgen *g, uint32_t f)
{
    const char *path = g->c->files.items[f]->path;
    const char *name = hexname(g, "bhop_file_", hash_of(path, strlen(path)));
    need_named(g, name, CK_FILE, f, 0, false, (Hash){ 0, 0 });
    return name;
}

/* `file, line, col` of span s, as runtime calls take a location. */
void emit_loc(Cgen *g, Span s)
{
    if (g->helper) {
        emit(g, "bhop_hf, bhop_hl, bhop_hc");
        return;
    }
    if (g->neutral) {
        emit(g, "\"\", 0, 0");
        return;
    }
    if (g->track) {
        /* At the call of the `@track_caller` function, when its caller
         * set the site (4.7). */
        const char *f = file_ref(g, s.file);
        emit(g, "bhop_tc.file ? bhop_tc.file : %s, bhop_tc.file ? bhop_tc.line : %u, bhop_tc.file ? bhop_tc.col : %u",
             f, s.line, s.col);
        return;
    }
    emit(g, "%s, %u, %u", file_ref(g, s.file), s.line, s.col);
}

/* The caller location is part of the internal direct-call ABI. Paths
 * without a language call site keep their existing definition-site fallback. */
void emit_track_arg(Cgen *g, bool preceding, const Span *site)
{
    if (preceding)
        emit(g, ", ");
    if (!site) {
        emit(g, "(bhop_callsite){0}");
    } else if (g->track) {
        emit(g, "bhop_tc");
    } else {
        emit(g, "(bhop_callsite){");
        emit_loc(g, *site);
        emit(g, "}");
    }
}

/* What the body being emitted made for itself (Cgen.body). */
static void cg_body_release(Cgen *g)
{
    g->cold = NULL;
    g->dead_drops = NULL;
    arena_release(&g->body);
}

static const uint8_t *call_modes(Cgen *g, const KirOperand *f);
static void emit_byptr_arg(Cgen *g, const KirOperand *o);
static bool ret_big(Cgen *g, TypeId rt);
static void emit_out_open(Cgen *g, const KirStmt *st, TypeId rt, bool void_dest, bool *tmp);
static void emit_out_arg(Cgen *g, const KirStmt *st, bool tmp);
static void emit_out_close(Cgen *g, const KirStmt *st, bool void_dest, bool tmp);


void emit_c_string(Cgen *g, const char *s, size_t n)
{
    emit(g, "\"");
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch == '"' || ch == '\\')
            emit(g, "\\%c", ch);
        else if (ch >= 0x20 && ch < 0x7F && ch != '?')
            emit(g, "%c", ch);
        else
            emit(g, "\\%03o", ch);
    }
    emit(g, "\"");
}

/* A _Static_assert message: an unevaluated string, where Clang rejects
 * numeric escapes, so `?` is written `\?` and other bytes as they are. */
void emit_message_string(Cgen *g, const char *s)
{
    emit(g, "\"");
    for (; *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\' || ch == '?')
            emit(g, "\\%c", ch);
        else if (ch >= 0x20 && ch != 0x7F)
            emit(g, "%c", ch);
    }
    emit(g, "\"");
}

/* The bits of v, a value of the f16 or bf16 type t (the checker rounded
 * it), with the quiet NaN for a NaN. */
static unsigned half_bits(TypeId t, double v)
{
    int mbits = t == TY_F16 ? 10 : 7, ebits = t == TY_F16 ? 5 : 8;
    int bias = (1 << (ebits - 1)) - 1;
    unsigned sign = signbit(v) ? 0x8000u : 0, expmask = ((1u << ebits) - 1) << mbits;
    if (v != v)
        return expmask | (1u << (mbits - 1));
    if (isinf(v))
        return sign | expmask;
    v = fabs(v);
    if (v == 0)
        return sign;
    int e;
    double f = frexp(v, &e);    /* v = f * 2^e, 0.5 <= f < 1 */
    int ue = e - 1;
    if (ue < 1 - bias)
        return sign | (unsigned)ldexp(v, bias - 1 + mbits);
    if (ue > bias)
        return sign | expmask;
    return sign | (unsigned)(ue + bias) << mbits | (unsigned)ldexp(f * 2 - 1, mbits);
}

static void emit_float(Cgen *g, TypeId t, double v)
{
    if (is_half(repr(g, t))) {
        emit(g, "((bhop_%s){ 0x%04X })", half_name(repr(g, t)), half_bits(repr(g, t), v));
        return;
    }
    bool f32 = repr(g, t) == TY_F32;
    if (v != v)
        emit(g, f32 ? "__builtin_nanf(\"\")" : "__builtin_nan(\"\")");
    else if (v == __builtin_inf() || v == -__builtin_inf())
        emit(g, "%s%s", v < 0 ? "-" : "", f32 ? "__builtin_inff()" : "__builtin_inf()");
    else
        emit(g, f32 ? "((float)%a)" : "(%a)", v);
}

/* A constant. In `braced` mode (inside an initializer list) aggregates and
 * strings are written as plain brace lists, which are also valid static
 * initializers; otherwise they are compound literals. Recursion follows the
 * type's structure, which the type depth guard bounds. */
static void emit_const(Cgen *g, TypeId t, const ConstValue *v);
static void emit_const_in(Cgen *g, TypeId t, const ConstValue *v, bool braced);

static void emit_const_aggregate(Cgen *g, TypeId t, const ConstValue *v)
{
    Compiler *c = g->c;
    t = repr(g, t);
    emit(g, "{ ");
    switch (type_kind(c, t)) {
    case TY_ARRAY:
        emit(g, "{ ");
        if (!v->nelems)
            emit(g, "0");
        for (uint32_t i = 0; i < v->nelems; i++) {
            if (i)
                emit(g, ", ");
            emit_const_in(g, type_elem(c, t), &v->elems[i], true);
        }
        emit(g, " }");
        break;
    case TY_VECTOR: case TY_MATRIX: case TY_COMPLEX: {
        TypeId et = type_kind(c, t) == TY_MATRIX
                    ? type_vector(c, type_elem(c, t), (uint32_t)(type_get(c, t)->n & 0xFF))
                    : type_elem(c, t);
        emit(g, ".a = { ");
        if (!v->nelems)
            emit(g, "0");
        for (uint32_t i = 0; i < v->nelems; i++) {
            if (i)
                emit(g, ", ");
            emit_const_in(g, et, &v->elems[i], true);
        }
        emit(g, " }");
        break;
    }
    case TY_TUPLE:
        if (!v->nelems)
            emit(g, "0");
        for (uint32_t i = 0; i < v->nelems; i++) {
            TypeId elem = type_list(c, t)[i];
            if (repr(g, elem) != TY_VOID) {
                emit(g, ".e%u = ", i);
                emit_const_in(g, elem, &v->elems[i], true);
                emit(g, ", ");
            }
        }
        break;
    case TY_OPTIONAL:
        /* Absent: no members; present: the value (check.c, coerced_const). */
        if (!v->nelems) {
            emit(g, "0");
        } else {
            emit(g, "true");
            if (repr(g, type_elem(c, t)) != TY_VOID) {
                emit(g, ", ");
                emit_const_in(g, type_elem(c, t), &v->elems[0], true);
            }
        }
        break;
    case TY_STRUCT:
        if (!v->nelems)
            emit(g, "0");
        for (uint32_t i = 0; i < v->nelems; i++) {
            if (i)
                emit(g, ", ");
            emit(g, ".f_%s = ", field_name(g, type_decl(c, t), i));
            emit_const_in(g, decl_field(c, type_decl(c, t), i)->type, &v->elems[i], true);
        }
        break;
    case TY_UNION:
        if (!v->nelems)
            emit(g, "0");
        for (uint32_t i = 0; i < v->nelems; i++) {
            if (i)
                emit(g, ", ");
            emit_const_in(g, decl_field(c, type_decl(c, t), i)->type, &v->elems[i], true);
        }
        break;
    case TY_PAYLOAD: {      /* a variant's fields alone (3.3) */
        DeclId d = (DeclId)type_get(c, t)->a;
        uint32_t vi = (uint32_t)type_get(c, t)->n;
        Variant *var = decl_variant(c, d, vi);
        if (!v->nelems)
            emit(g, "0");
        for (uint32_t i = 0; i < v->nelems; i++) {
            if (i)
                emit(g, ", ");
            emit(g, ".f_%s = ", pfield_name(g, d, vi, i));
            emit_const_in(g, c->prog->fields.items[var->first_field + i].type, &v->elems[i], true);
        }
        break;
    }
    case TY_ENUM: {
        uint32_t vi = (uint32_t)v->mag;
        emit(g, ".tag = %u", vi);
        if (v->nelems) {
            Variant *var = decl_variant(c, type_decl(c, t), vi);
            emit(g, ", .u.v_%s = { ", variant_name(g, type_decl(c, t), vi));
            for (uint32_t i = 0; i < v->nelems; i++) {
                if (i)
                    emit(g, ", ");
                emit(g, ".f_%s = ", pfield_name(g, type_decl(c, t), vi, i));
                emit_const_in(g, c->prog->fields.items[var->first_field + i].type, &v->elems[i],
                              true);
            }
            emit(g, " }");
        }
        break;
    }
    default:
        emit(g, "0");
        break;
    }
    emit(g, " }");
}

static void emit_const_in(Cgen *g, TypeId t, const ConstValue *v, bool braced)
{
    if (v->kind == CV_AGGREGATE && type_opt_niche(g->c, type_underlying(g->c, t))) {
        /* `null` of an optional reference: the zero reference. */
        TypeId r = repr(g, t);
        if (!type_shared_indirect(g->c, r))
            emit(g, "0");
        else if (braced)
            emit(g, "{ 0 }");
        else
            emit(g, type_kind(g->c, type_elem(g->c, r)) == TY_DYN ? "((bhop_dyn){ 0 })" : "((bhop_fn){ 0 })");
        return;
    }
    if (v->kind == CV_AGGREGATE && type_kind(g->c, repr(g, t)) == TY_VOID) {
        emit(g, braced ? "{}" : "((bhop_void){})");     /* `void`'s one value (3.2) */
        return;
    }
    if (v->kind == CV_AGGREGATE) {
        if (!braced) {
            emit(g, "((");
            emit_ctype(g, t);
            emit(g, ")");
        }
        emit_const_aggregate(g, t, v);
        if (!braced)
            emit(g, ")");
        return;
    }
    if (braced && is_half(repr(g, t)) && (v->kind == CV_FLOAT || v->kind == CV_INT)) {
        double d = v->kind == CV_FLOAT ? v->f : v->neg ? -(double)v->mag : (double)v->mag;
        emit(g, "{ 0x%04X }", half_bits(repr(g, t), d));
        return;
    }
    if (v->kind == CV_STR && braced && repr(g, t) != TY_CSTR) {
        const char *s = sym_text(&g->c->names, v->str);
        uint32_t n = sym_len(&g->c->names, v->str);
        emit(g, "{ (const uint8_t *)");
        emit_c_string(g, s, n);
        /* The null buffer spelled out: gcc -O1 folds a load of it from
         * a copy only then (a literal's retain and release vanish). */
        emit(g, ", %u, 0 }", n);
        return;
    }
    emit_const(g, t, v);
}

static void emit_const(Cgen *g, TypeId t, const ConstValue *v)
{
    switch (v->kind) {
    case CV_AGGREGATE:
        emit_const_in(g, t, v, false);
        break;
    case CV_INT:
        if (type_kind(g->c, repr(g, t)) == TY_BUF) {
            emit(g, "0");               /* the null pointer */
        } else if (type_is_float(repr(g, t))) {
            double d = (double)v->mag;
            emit_float(g, t, v->neg ? -d : d);
        } else {
            emit_int(g, t, v->neg, v->mag);
        }
        break;
    case CV_CFN: emit(g, "(void *)&%s", cfn_ref(g, (DeclId)v->mag)); break;
    case CV_FLOAT: emit_float(g, t, v->f); break;
    case CV_BOOL: emit(g, v->mag ? "true" : "false"); break;
    case CV_CHAR: emit(g, "UINT32_C(%u)", (unsigned)v->mag); break;
    case CV_STR: {
        const char *s = sym_text(&g->c->names, v->str);
        uint32_t n = sym_len(&g->c->names, v->str);
        if (repr(g, t) == TY_CSTR) {
            emit_c_string(g, s, n);     /* `c"..."`: C adds the NUL (3.8) */
            break;
        }
        emit(g, "((bhop_str){ (const uint8_t *)");
        emit_c_string(g, s, n);
        emit(g, ", %u, 0 })", n);
        break;
    }
    default:
        unsupported(g, "constant without a value");
        emit(g, "0");
        break;
    }
}

/* Whether constant operand o has an aggregate C type, which an
 * expression could only spell as a compound literal. In a function body
 * it is a static object of its own instead: gcc gives each compound
 * literal passed to a function a stack object of its own, and the cost
 * of allocating them grows with their number squared (DESIGN.md 6). */
static bool hoisted_const(Cgen *g, const KirOperand *o)
{
    if (o->kind != KO_CONST || type_kind(g->c, repr(g, o->type)) == TY_VOID)
        return false;
    const ConstValue *v = &g->b->consts.items[o->konst];
    return (v->kind == CV_STR && repr(g, o->type) != TY_CSTR) || v->kind == CV_AGGREGATE
           || (is_half(repr(g, o->type)) && (v->kind == CV_FLOAT || v->kind == CV_INT));
}

static const char *cfn_ref(Cgen *g, DeclId d);
static DeclId exported(Cgen *g, InstId inst);
static const char *export_sym(Cgen *g, DeclId d);

void emit_operand(Cgen *g, const KirOperand *o)
{
    /* A void place supplies the unit value without reading its address.
     * In a tuple that address can also be the end of the enclosing object. */
    if ((o->kind == KO_COPY || o->kind == KO_MOVE) && repr(g, o->type) == TY_VOID) {
        emit(g, "((bhop_void){})");
        return;
    }
    switch (o->kind) {
    case KO_COPY: case KO_MOVE: emit_place(g, &o->place); break;
    case KO_CONST:
        if (g->helper && hoisted_const(g, o))
            emit(g, "(*bhop_ha%u)", (unsigned)(o - g->b->operands.items) - g->helper->rv.first_op);
        else if (g->hoist && hoisted_const(g, o))
            emit(g, "bhop_c%u", (unsigned)(o - g->b->operands.items));
        else
            emit_const(g, o->type, &g->b->consts.items[o->konst]);
        break;
    case KO_FN:
        /* An `extern fn` is called by the name gen_cfn declares. */
        if (decl_get(g->c, o->decl)->attrs & DA_EXTERN)
            emit(g, "%s", cfn_ref(g, o->decl));
        else
            emit(g, "%s", fn_ref(g, o->inst));
        return;
    }
    if (g->lane && lanewise(g, o->type))
        emit(g, "%s", g->lane);
}

const KirOperand *op_at(Cgen *g, uint32_t first, uint32_t i)
{
    return &g->b->operands.items[first + i];
}

/* ---- Statements ------------------------------------------------------------- */

/* The `.bhop` place of declaration d (of its generic, for an
 * instantiation): false for one that has none in a source file. */
static bool decl_place(Cgen *g, DeclId d, uint32_t *file, uint32_t *line)
{
    Compiler *c = g->c;
    for (int i = 0; i < 64 && d && decl_get(c, d)->generic; i++)
        d = decl_get(c, d)->generic;
    if (!d)
        return false;
    const Decl *dp = decl_get(c, d);
    if (!dp->node || dp->file >= c->asts.len || !c->asts.items[dp->file]
        || c->files.items[dp->file]->generated)
        return false;
    Span sp = ast_span(c->asts.items[dp->file], dp->node);
    *file = dp->file;
    *line = sp.line;
    return sp.line != 0;
}

/* Where body b's code is attributed (test-contract 1, "Lines"): code
 * the compiler generated for a declaration, such as a derived method or
 * a codec, to the line of that declaration (the type), through
 * g->anchor_*; and the function's entry, before its first statement, to
 * the line of the function or literal, through *file and *line. */
static bool body_place(Cgen *g, const KirBody *b, uint32_t *file, uint32_t *line)
{
    Compiler *c = g->c;
    g->anchor_file = UINT32_MAX;
    const KirInstance *in = &g->kp->instances.items[b->inst];
    if ((in->kind != KI_FN && in->kind != KI_CLOSURE) || !b->fn)
        return false;
    const Decl *dp = decl_get(c, b->fn);
    if (c->files.items[dp->file]->generated) {
        DeclId anchor = dp->owner;
        if (!anchor && dp->type && type_kind(c, dp->type) == TY_FN) {
            const char *n = dp->name ? sym_text(&c->names, dp->name) : "";
            if (n[0] == '\1')
                n++;
            TypeId t = 0;
            if (!strncmp(n, "bhop_decode_", 12))
                t = type_elem(c, type_fn_ret(c, dp->type));
            else if (!strncmp(n, "bhop_encode_", 12) && type_fn_param_count(c, dp->type))
                t = type_fn_param(c, dp->type, 0);
            TypeKind k = t ? type_kind(c, t) : TY_VOID;
            if (k == TY_STRUCT || k == TY_ENUM || k == TY_UNION || k == TY_DISTINCT)
                anchor = type_get(c, t)->a;
        }
        if (anchor && decl_place(g, anchor, &g->anchor_file, &g->anchor_line)) {
            *file = g->anchor_file;
            *line = g->anchor_line;
            return true;
        }
        return false;
    }
    if (in->kind == KI_CLOSURE && in->lit && dp->file < c->asts.len && c->asts.items[dp->file]) {
        Span sp = ast_span(c->asts.items[dp->file], in->lit);
        *file = dp->file;
        *line = sp.line;
        return sp.line != 0;
    }
    return decl_place(g, b->fn, file, line);
}

static void emit_line_at(Cgen *g, uint32_t file, uint32_t line)
{
    emit(g, "#line %u \"", line);
    const char *p = g->c->files.items[file]->path;
    for (; *p; p++)
        emit(g, *p == '"' || *p == '\\' ? "\\%c" : "%c", *p);
    emit(g, "\"\n");
}

static void emit_line(Cgen *g, Span s)
{
    if (s.line == 0 || g->helper || g->neutral)
        return;
    if (g->b && g->anchor_file != UINT32_MAX && s.file < g->c->files.len && g->c->files.items[s.file]->generated) {
        s.file = g->anchor_file;
        s.line = g->anchor_line;
        s.col = 0;              /* the span's column is of another line */
    }
    bool moved = s.file != g->line_file || s.line != g->line;
    if (moved) {
        emit(g, "#line %u \"", s.line);
        const char *p = g->c->files.items[s.file]->path;
        for (; *p; p++)
            emit(g, *p == '"' || *p == '\\' ? "\\%c" : "%c", *p);
        emit(g, "\"\n");
        g->line_file = s.file;
        g->line = s.line;
        g->col = 0;
    }
    if (s.col != g->col) {
        /* The column, for the line table (dbgmap.h); with --emit-c, the
         * span's end too, for its comments. */
        emit(g, "#col %u", s.col);
        if (g->c->emit_spans && s.col && s.end > s.start && s.file < g->c->files.len) {
            uint32_t el = 0, ec = 0;
            source_line_col(g->c, s.file, s.end, &el, &ec);
            if (el)
                emit(g, " %u %u", el, ec);
        }
        emit(g, "\n");
        g->col = s.col;
    }
}

/* A function's C, copied to g->out so that all of it is at the `.bhop`
 * line of the `#line` before it: a `#line` names the next line, and the
 * C lines after it would count up from there, so a statement written as
 * several C lines, a label or a scope's closing brace (where its cleanups
 * run) would reach the lines below it. So the C lines after a `#line`
 * are joined into one, up to the next directive, which needs a line of
 * its own; after a directive other than `#line`, the line is named again
 * (`#line N`, without the file, which stays). Joining, not naming every
 * line, because each `#line` costs gcc a line map (a quarter more memory
 * on tests/scale kernel_closures). A `#line` naming the file of the one
 * before it in the function is written without the file, which keeps the
 * C small: the file is often a long absolute path. The lines are joined
 * with DM_JOIN, not a space, and each `#col` becomes a DM_MARK in the
 * text, which dm_convert turns into C (dbgmap.h). */
typedef struct LinePin {
    uint32_t line;          /* of the last `#line`; 0 for none */
    bool moved;             /* a directive line written since */
    bool open;              /* a line written without its newline */
    char *file;             /* the quoted file of the last `#line`, owned */
    /* A `#col` read and not yet written (as DM_MARK, before the next
     * text), its bytes and length. */
    char mark[40];
    uint32_t nmark;
} LinePin;

/* Writes the `#line` directive `s` (`body` bytes, then a newline), without
 * its file when that is lp->file. */
static void put_line_directive(Cgen *g, LinePin *lp, const char *s, size_t body)
{
    const char *q = memchr(s, '"', body);
    if (!q) {
        fwrite(s, 1, body, g->out);
        fputc('\n', g->out);
        return;
    }
    size_t fl = body - (size_t)(q - s);
    if (lp->file && strlen(lp->file) == fl && !memcmp(lp->file, q, fl)) {
        fwrite(s, 1, (size_t)(q - s), g->out);
        fputc('\n', g->out);
        return;
    }
    fwrite(s, 1, body, g->out);
    fputc('\n', g->out);
    free(lp->file);
    lp->file = heap_strndup(q, fl);
}

static void pin_flush(Cgen *g, LinePin *lp)
{
    if (lp->open)
        fputc('\n', g->out);
    lp->open = false;
}

/* Writes lp's pending column mark, if any. */
static void pin_mark(Cgen *g, LinePin *lp)
{
    if (lp->nmark)
        fwrite(lp->mark, 1, lp->nmark, g->out);
    lp->nmark = 0;
}

static void put_pinned(Cgen *g, LinePin *lp, const char *s, size_t n)
{
    while (n) {
        const char *nl = memchr(s, '\n', n);
        size_t k = nl ? (size_t)(nl - s) + 1 : n;
        size_t body = nl ? k - 1 : k;
        size_t ind = 0;
        while (ind < body && (s[ind] == ' ' || s[ind] == '\t'))
            ind++;
        if (body > 5 && !memcmp(s, "#col ", 5) && body - 5 < sizeof lp->mark - 2) {
            /* A column: a mark in the text, not a line (dbgmap.h). */
            lp->mark[0] = DM_MARK;
            memcpy(lp->mark + 1, s + 5, body - 5);
            lp->mark[body - 4] = DM_MARK_END;
            lp->nmark = (uint32_t)(body - 3);
            s += k;
            n -= k;
            continue;
        }
        if (ind < body && s[ind] == '#') {
            pin_flush(g, lp);
            if (body > 6 && !memcmp(s, "#line ", 6)) {
                lp->line = (uint32_t)strtoul(s + 6, NULL, 10);
                lp->moved = false;
                lp->nmark = 0;
                put_line_directive(g, lp, s, body);
                s += k;
                n -= k;
                continue;
            }
            lp->moved = true;
            fwrite(s, 1, k, g->out);
            /* A directive continued on the next line stays one. */
            while (body && s[body - 1] == '\\' && k < n) {
                s += k, n -= k;
                nl = memchr(s, '\n', n);
                k = nl ? (size_t)(nl - s) + 1 : n;
                body = nl ? k - 1 : k;
                fwrite(s, 1, k, g->out);
            }
        } else if (!lp->line) {
            pin_flush(g, lp);
            if (ind < body)
                pin_mark(g, lp);
            fwrite(s, 1, k, g->out);
        } else if (ind < body) {
            if (lp->open) {
                fputc(DM_JOIN, g->out);
            } else if (lp->moved) {
                fprintf(g->out, "#line %u\n", lp->line);
                lp->moved = false;
            }
            pin_mark(g, lp);
            fwrite(lp->open ? s + ind : s, 1, lp->open ? body - ind : body, g->out);
            lp->open = true;
        }
        s += k;
        n -= k;
    }
}

/* `bhop_panic(kind, msg, file, line, col);` for the span's location. */
static void emit_panic(Cgen *g, const char *kind, const char *msg, Span s)
{
    emit(g, "bhop_panic(\"%s\", \"%s\", ", kind, msg);
    emit_loc(g, s);
    emit(g, ");");
}

void emit_check(Cgen *g, Span s, const char *kind, const char *msg)
{
    if (g->try_cast) {
        emit(g, ") {\n        bhop_ok = false;\n        goto bhop_try%u;\n    }\n", g->try_cast);
        return;
    }
    emit(g, ") ");
    emit_panic(g, kind, msg, s);
    emit(g, "\n");
}

/* ---- Lanes ------------------------------------------------------------------ */

/* Opens the loop over the lanes of t (a vector, matrix or complex type):
 * operands of lane-wise types then read, and destinations write, one lane
 * (g->lane). Scalar operands are broadcast. */
static void lanes_open(Cgen *g, TypeId t)
{
    Compiler *c = g->c;
    t = repr(g, t);
    switch (type_kind(c, t)) {
    case TY_MATRIX:
        emit(g, "    { uint32_t bhop_j, bhop_i;\n    for (bhop_j = 0; bhop_j < %u; bhop_j++)\n",
             (unsigned)(type_get(c, t)->n >> 8));
        emit(g, "    for (bhop_i = 0; bhop_i < %u; bhop_i++) {\n",
             (unsigned)(type_get(c, t)->n & 0xFF));
        g->lane = ".a[bhop_j].a[bhop_i]";
        break;
    case TY_COMPLEX:
        emit(g, "    { uint32_t bhop_i;\n    for (bhop_i = 0; bhop_i < 2; bhop_i++) {\n");
        g->lane = ".a[bhop_i]";
        break;
    default:
        emit(g, "    { uint32_t bhop_i;\n    for (bhop_i = 0; bhop_i < %u; bhop_i++) {\n", (unsigned)type_get(c, t)->n);
        g->lane = ".a[bhop_i]";
        break;
    }
}

static void lanes_close(Cgen *g)
{
    emit(g, "    }}\n");
    g->lane = NULL;
}

/* The destination of st, at the current lane. */
/* Whether a pointer to place p (of type t) could be misaligned: p lies
 * inside a `@packed` struct below t's alignment (kir_place_align). */
static bool cg_misaligned(Cgen *g, const KirPlace *p, TypeId t)
{
    if (!p->nproj)
        return false;
    uint64_t a = kir_type_align(g->c, t);
    return a > 1 && kir_place_align(g->c, g->b, *p) < a;
}

static void emit_dest(Cgen *g, const KirPlace *p)
{
    if (g->try_cast) {
        emit(g, "bhop_tv");
        return;
    }
    emit_place(g, p);
    if (g->lane && lanewise(g, p->type))
        emit(g, "%s", g->lane);
}

/* An operand (at the current lane) as a C number: f16 and bf16 become
 * double. */
static void emit_num(Cgen *g, const KirOperand *o)
{
    TypeId t = lane_type(g, o->type);
    if (is_half(t)) {
        emit(g, "bhop_%s_to_f64(", half_name(t));
        emit_operand(g, o);
        emit(g, ")");
        return;
    }
    emit_operand(g, o);
}

/* `    dest = ` and, for a half-precision lane type, the rounding of the
 * double value that follows; store_close ends the statement. */
static void store_open(Cgen *g, const KirPlace *p, TypeId lt)
{
    emit(g, "    ");
    emit_dest(g, p);
    emit(g, " = ");
    if (is_half(lt))
        emit(g, "bhop_f64_to_%s(", half_name(lt));
}

static void store_close(Cgen *g, TypeId lt)
{
    emit(g, is_half(lt) ? ");\n" : ";\n");
}

/* The C name of float type t for the runtime's bhop_rnd_ functions. */
static const char *float_name(TypeId t)
{
    return t == TY_F16 ? "f16" : t == TY_BF16 ? "bf16" : t == TY_F32 ? "f32" : "f64";
}

/* Converts the double expression in bhop_v to t and stores it. */
static void emit_store_double(Cgen *g, const char *dest_suffix, const KirPlace *p, TypeId t,
                              const char *val)
{
    emit(g, "    ");
    emit_place(g, p);
    emit(g, "%s = ", dest_suffix);
    if (is_half(t))
        emit(g, "bhop_f64_to_%s(%s);\n", half_name(t), val);
    else if (t == TY_F32)
        emit(g, "(float)%s;\n", val);
    else
        emit(g, "%s;\n", val);
}

/* ---- Operators ---------------------------------------------------------------- */

static bool is_cmp_op(BinaryOp op)
{
    return op >= BOP_EQ && op <= BOP_GE;
}

static const char *const binary_sym[] = {
    [BOP_OR] = "||", [BOP_AND] = "&&", [BOP_EQ] = "==", [BOP_NE] = "!=", [BOP_LT] = "<",
    [BOP_LE] = "<=", [BOP_GT] = ">", [BOP_GE] = ">=", [BOP_BIT_OR] = "|",
    [BOP_BIT_XOR] = "^", [BOP_BIT_AND] = "&", [BOP_SHL] = "<<", [BOP_SHR] = ">>",
    [BOP_ADD] = "+", [BOP_SUB] = "-", [BOP_ADD_WRAP] = "+", [BOP_SUB_WRAP] = "-",
    [BOP_MUL] = "*", [BOP_DIV] = "/", [BOP_REM] = "%", [BOP_MUL_WRAP] = "*",
};

/* A binary operator on scalars, or on one lane. */
static void emit_binary_lane(Cgen *g, const KirStmt *st)
{
    const KirRvalue *rv = &st->rv;
    const KirOperand *a = op_at(g, rv->first_op, 0), *b = op_at(g, rv->first_op, 1);
    TypeId t = lane_type(g, a->type);
    bool is_int = type_is_integer(t), is_float = type_is_float(t);
    BinaryOp op = (BinaryOp)rv->op;
    const char *const *sym = binary_sym;
    if (rv->flags & KRF_TOTAL) {
        /* `cmp` and `eq` of floats: the IEEE 754 total order (8.5). */
        emit(g, "    ");
        emit_dest(g, &st->place);
        emit(g, " = bhop_total_cmp_%s((", is_half(t) ? "half" : t == TY_F32 ? "f32" : "f64");
        emit_operand(g, a);
        emit(g, is_half(t) ? ").bits, (" : "), (");
        emit_operand(g, b);
        emit(g, ")%s) %s 0;\n", is_half(t) ? ".bits" : "", sym[op]);
        return;
    }
    if (is_half(t)) {
        /* In double, rounded once to the type (5.3). */
        if (is_cmp_op(op)) {
            emit(g, "    ");
            emit_dest(g, &st->place);
            emit(g, " = ");
            emit_num(g, a);
            emit(g, " %s ", sym[op]);
            emit_num(g, b);
            emit(g, ";\n");
            return;
        }
        store_open(g, &st->place, t);
        if (op == BOP_REM) {
            emit(g, "fmod(");
            emit_num(g, a);
            emit(g, ", ");
            emit_num(g, b);
            emit(g, ")");
        } else {
            emit_num(g, a);
            emit(g, " %s ", sym[op]);
            emit_num(g, b);
        }
        store_close(g, t);
        return;
    }
    switch (op) {
    case BOP_EQ: case BOP_NE: case BOP_LT: case BOP_LE: case BOP_GT: case BOP_GE:
        if (t == TY_STR) {
            emit(g, "    ");
            emit_dest(g, &st->place);
            emit(g, " = bhop_str_cmp(");
            emit_operand(g, a);
            emit(g, ", ");
            emit_operand(g, b);
            emit(g, ") %s 0;\n", sym[op]);
            return;
        }
        if (type_kind(g->c, t) == TY_ENUM) {
            emit(g, "    ");
            emit_dest(g, &st->place);
            emit(g, " = (");
            emit_operand(g, a);
            emit(g, ").tag %s (", sym[op]);
            emit_operand(g, b);
            emit(g, ").tag;\n");
            return;
        }
        if (is_aggregate(g, t)) {
            unsupported(g, "comparison of composite values");
            return;
        }
        break;
    case BOP_ADD: case BOP_SUB: case BOP_MUL:
        if (is_int) {
            /* The builtin stores through a pointer: a destination inside
             * a `@packed` struct goes through an aligned temporary. */
            bool via = !g->helper && cg_misaligned(g, &st->place, st->place.type);
            if (via) {
                emit(g, "    {\n    ");
                emit_ctype(g, st->place.type);
                emit(g, " bhop_ov;\n");
            }
            emit(g, "    if (__builtin_%s_overflow(",
                 op == BOP_ADD ? "add" : op == BOP_SUB ? "sub" : "mul");
            emit_operand(g, a);
            emit(g, ", ");
            emit_operand(g, b);
            emit(g, ", &");
            if (via)
                emit(g, "bhop_ov");
            else
                emit_dest(g, &st->place);
            emit(g, ")");
            emit_check(g, st->span, "integer-overflow", "arithmetic overflow");
            if (via) {
                emit(g, "    ");
                emit_place(g, &st->place);
                emit(g, " = bhop_ov;\n    }\n");
            }
            return;
        }
        break;
    case BOP_ADD_WRAP: case BOP_SUB_WRAP: case BOP_MUL_WRAP: case BOP_BIT_AND: case BOP_BIT_OR:
    case BOP_BIT_XOR: {
        const char *u = uint_wide(t);
        emit(g, "    ");
        emit_dest(g, &st->place);
        emit(g, " = (");
        emit_ctype(g, t);
        emit(g, ")((%s)", u);
        emit_operand(g, a);
        emit(g, " %s (%s)", sym[op], u);
        emit_operand(g, b);
        emit(g, ");\n");
        return;
    }
    case BOP_DIV: case BOP_REM:
        if (is_int) {
            emit(g, "    if (");
            emit_operand(g, b);
            emit(g, " == 0");
            emit_check(g, st->span, "division-by-zero", "division by zero");
            if (type_is_signed(t)) {
                emit(g, "    if (");
                emit_operand(g, a);
                emit(g, " == ");
                emit_min(g, t);
                emit(g, " && ");
                emit_operand(g, b);
                emit(g, " == -1");
                emit_check(g, st->span, "integer-overflow", "arithmetic overflow");
            }
            break;
        }
        if (is_float && op == BOP_REM) {
            emit(g, "    ");
            emit_dest(g, &st->place);
            emit(g, " = %s(", t == TY_F32 ? "fmodf" : "fmod");
            emit_operand(g, a);
            emit(g, ", ");
            emit_operand(g, b);
            emit(g, ");\n");
            return;
        }
        break;
    case BOP_ROTATE_LEFT: case BOP_ROTATE_RIGHT: {
        /* By n % B (3.2): (u << r) | (u >> (B - r) % B) on the bits as
         * unsigned, so a rotation by 0 shifts by 0 both ways. */
        uint32_t bits = type_bits(t);
        const char *u = bits == 8 ? "uint8_t" : bits == 16 ? "uint16_t" : bits == 32 ? "uint32_t"
                      : bits == 64 ? "uint64_t" : "bhop_u128";
        bool left = op == BOP_ROTATE_LEFT;
        emit(g, "    { uint32_t bhop_r = (uint32_t)");
        emit_operand(g, b);
        emit(g, " & %u; %s bhop_u = (%s)", bits - 1, u, u);
        emit_operand(g, a);
        emit(g, "; ");
        emit_dest(g, &st->place);
        emit(g, " = (");
        emit_ctype(g, t);
        emit(g, ")(%s)((bhop_u %s bhop_r) | (bhop_u %s ((%u - bhop_r) & %u))); }\n", u, left ? "<<" : ">>",
             left ? ">>" : "<<", bits, bits - 1);
        return;
    }
    case BOP_SHL: case BOP_SHR: {
        TypeId bt = lane_type(g, b->type);
        emit(g, "    if (");
        if (type_is_signed(bt)) {
            emit_operand(g, b);
            emit(g, " < 0 || ");
        }
        emit(g, "(bhop_u128)");
        emit_operand(g, b);
        emit(g, " >= %u", type_bits(t));
        emit_check(g, st->span, "shift-out-of-range", "shift amount out of range");
        emit(g, "    ");
        emit_dest(g, &st->place);
        emit(g, " = (");
        emit_ctype(g, t);
        if (op == BOP_SHL || !type_is_signed(t))
            emit(g, ")(((%s)", uint_wide(t));
        else
            emit(g, ")((");
        emit_operand(g, a);
        emit(g, " %s ", sym[op]);
        emit_operand(g, b);
        emit(g, "));\n");
        return;
    }
    default:
        break;
    }
    emit(g, "    ");
    emit_dest(g, &st->place);
    emit(g, " = ");
    emit_operand(g, a);
    emit(g, " %s ", sym[op]);
    emit_operand(g, b);
    emit(g, ";\n");
}

/* `a * b` of matrices, or `m * v` (3.3): each element the sum over k of
 * a[k][i] * b[j][k], accumulated from k = 0 with each operation rounded in
 * the element type (5.3). */
static void emit_matrix_product(Cgen *g, const KirStmt *st)
{
    Compiler *c = g->c;
    const KirRvalue *rv = &st->rv;
    const KirOperand *a = op_at(g, rv->first_op, 0), *b = op_at(g, rv->first_op, 1);
    TypeId at = repr(g, a->type), bt = repr(g, b->type), rt = repr(g, rv->type);
    TypeId e = lane_type(g, at);
    unsigned rows = (unsigned)(type_get(c, at)->n & 0xFF), inner = (unsigned)(type_get(c, at)->n >> 8);
    bool vec = type_kind(c, bt) == TY_VECTOR;
    unsigned cols = vec ? 1 : (unsigned)(type_get(c, bt)->n >> 8);
    const char *fn = float_name(e);
    emit(g, "    {\n    ");
    emit_ctype(g, rt);
    emit(g, " bhop_r = { 0 };\n    uint32_t bhop_j, bhop_i, bhop_k;\n");
    emit(g, "    for (bhop_j = 0; bhop_j < %u; bhop_j++)\n", cols);
    emit(g, "    for (bhop_i = 0; bhop_i < %u; bhop_i++) {\n", rows);
    for (int first = 1; first >= 0; first--) {
        if (first) {
            emit(g, "    double bhop_acc = bhop_rnd_%s((double)", fn);
            g->lane = ".a[0].a[bhop_i]";
        } else {
            emit(g, "    for (bhop_k = 1; bhop_k < %u; bhop_k++)\n", inner);
            emit(g, "        bhop_acc = bhop_rnd_%s(bhop_acc + bhop_rnd_%s((double)", fn, fn);
            g->lane = ".a[bhop_k].a[bhop_i]";
        }
        emit_num(g, a);
        emit(g, " * (double)");
        g->lane = vec ? (first ? ".a[0]" : ".a[bhop_k]") : (first ? ".a[bhop_j].a[0]" : ".a[bhop_j].a[bhop_k]");
        emit_num(g, b);
        g->lane = NULL;
        emit(g, first ? ");\n" : "));\n");
    }
    emit(g, "    bhop_r%s = ", vec ? ".a[bhop_i]" : ".a[bhop_j].a[bhop_i]");
    if (is_half(e))
        emit(g, "bhop_f64_to_%s(bhop_acc);\n", half_name(e));
    else
        emit(g, "(%s)bhop_acc;\n", e == TY_F32 ? "float" : "double");
    emit(g, "    }\n    ");
    emit_place(g, &st->place);
    emit(g, " = bhop_r;\n    }\n");
}

/* Complex `*` and `/` (3.3), each operation rounded in the part type. */
static void emit_complex_muldiv(Cgen *g, const KirStmt *st)
{
    const KirRvalue *rv = &st->rv;
    const KirOperand *a = op_at(g, rv->first_op, 0), *b = op_at(g, rv->first_op, 1);
    TypeId e = lane_type(g, a->type);
    const char *f = float_name(e);
    static const char *const part[] = { ".a[0]", ".a[1]" };
    static const char *const name[] = { "bhop_a", "bhop_b", "bhop_c", "bhop_d" };
    emit(g, "    {\n");
    for (int i = 0; i < 4; i++) {
        emit(g, "    double %s = (double)", name[i]);
        g->lane = part[i & 1];
        emit_num(g, i < 2 ? a : b);
        g->lane = NULL;
        emit(g, ";\n");
    }
    if (rv->op == BOP_MUL) {
        emit(g, "    double bhop_re = bhop_rnd_%s(bhop_rnd_%s(bhop_a * bhop_c) - bhop_rnd_%s(bhop_b * bhop_d));\n",
             f, f, f);
        emit(g, "    double bhop_im = bhop_rnd_%s(bhop_rnd_%s(bhop_a * bhop_d) + bhop_rnd_%s(bhop_b * bhop_c));\n",
             f, f, f);
    } else {
        /* Smith's algorithm, as 3.3 states it. */
        emit(g, "    double bhop_re, bhop_im;\n");
        emit(g, "    if (__builtin_fabs(bhop_c) >= __builtin_fabs(bhop_d)) {\n");
        emit(g, "        double bhop_rr = bhop_rnd_%s(bhop_d / bhop_c);\n", f);
        emit(g, "        double bhop_t = bhop_rnd_%s(bhop_c + bhop_rnd_%s(bhop_d * bhop_rr));\n", f, f);
        emit(g, "        bhop_re = bhop_rnd_%s(bhop_rnd_%s(bhop_a + bhop_rnd_%s(bhop_b * bhop_rr)) / bhop_t);\n",
             f, f, f);
        emit(g, "        bhop_im = bhop_rnd_%s(bhop_rnd_%s(bhop_b - bhop_rnd_%s(bhop_a * bhop_rr)) / bhop_t);\n",
             f, f, f);
        emit(g, "    } else {\n");
        emit(g, "        double bhop_rr = bhop_rnd_%s(bhop_c / bhop_d);\n", f);
        emit(g, "        double bhop_t = bhop_rnd_%s(bhop_rnd_%s(bhop_c * bhop_rr) + bhop_d);\n", f, f);
        emit(g, "        bhop_re = bhop_rnd_%s(bhop_rnd_%s(bhop_rnd_%s(bhop_a * bhop_rr) + bhop_b) / bhop_t);\n",
             f, f, f);
        emit(g, "        bhop_im = bhop_rnd_%s(bhop_rnd_%s(bhop_rnd_%s(bhop_b * bhop_rr) - bhop_a) / bhop_t);\n",
             f, f, f);
        emit(g, "    }\n");
    }
    emit_store_double(g, ".a[0]", &st->place, e, "bhop_re");
    emit_store_double(g, ".a[1]", &st->place, e, "bhop_im");
    emit(g, "    }\n");
}

static void emit_binary(Cgen *g, const KirStmt *st)
{
    Compiler *c = g->c;
    const KirRvalue *rv = &st->rv;
    const KirOperand *a = op_at(g, rv->first_op, 0), *b = op_at(g, rv->first_op, 1);
    if (!lanewise(g, a->type) && !lanewise(g, b->type)) {
        emit_binary_lane(g, st);
        return;
    }
    TypeKind ka = type_kind(c, repr(g, a->type)), kb = type_kind(c, repr(g, b->type));
    BinaryOp op = (BinaryOp)rv->op;
    if (op == BOP_MUL && ka == TY_MATRIX && (kb == TY_MATRIX || kb == TY_VECTOR)) {
        emit_matrix_product(g, st);
        return;
    }
    if ((op == BOP_MUL || op == BOP_DIV) && ka == TY_COMPLEX && kb == TY_COMPLEX) {
        emit_complex_muldiv(g, st);
        return;
    }
    if ((op == BOP_EQ || op == BOP_NE) && !lanewise(g, rv->type)) {
        /* Matrices and complex numbers: whether every element is equal. */
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = true;\n");
        lanes_open(g, a->type);
        emit(g, "    if (!(");
        emit_num(g, a);
        emit(g, " == ");
        emit_num(g, b);
        emit(g, ")) ");
        emit_place(g, &st->place);
        emit(g, " = false;\n");
        lanes_close(g);
        if (op == BOP_NE) {
            emit(g, "    ");
            emit_place(g, &st->place);
            emit(g, " = !");
            emit_place(g, &st->place);
            emit(g, ";\n");
        }
        return;
    }
    lanes_open(g, lanewise(g, rv->type) ? rv->type : lanewise(g, a->type) ? a->type : b->type);
    emit_binary_lane(g, st);
    lanes_close(g);
}

static void emit_unary(Cgen *g, const KirStmt *st)
{
    const KirRvalue *rv = &st->rv;
    const KirOperand *a = op_at(g, rv->first_op, 0);
    bool lw = lanewise(g, a->type);
    if (lw)
        lanes_open(g, a->type);
    TypeId t = lane_type(g, a->type);
    if (rv->op >= UOP_COUNT_ONES) {
        /* The bit methods (3.2), on the bits as unsigned (bhop_rt.h). */
        uint32_t bits = type_bits(t);
        const char *u = bits == 8 ? "uint8_t" : bits == 16 ? "uint16_t" : bits == 32 ? "uint32_t"
                      : bits == 64 ? "uint64_t" : "bhop_u128";
        emit(g, "    ");
        emit_dest(g, &st->place);
        if (rv->op == UOP_SWAP_BYTES) {
            emit(g, " = (");
            emit_ctype(g, t);
            emit(g, ")");
            if (bits == 8)
                emit(g, "(");
            else if (bits == 128)
                emit(g, "bhop_bswap128(");
            else
                emit(g, "__builtin_bswap%u(", bits);
            emit(g, "(%s)", u);
            emit_operand(g, a);
            emit(g, ");\n");
        } else {
            const char *f = rv->op == UOP_COUNT_ONES ? "ones" : rv->op == UOP_LEADING_ZEROS ? "clz" : "ctz";
            emit(g, " = bhop_%s%s((%s)", f, bits == 128 ? "128" : "64", u);
            emit_operand(g, a);
            if (bits == 128 || rv->op == UOP_COUNT_ONES)
                emit(g, ");\n");
            else
                emit(g, ", %u);\n", bits);
        }
    } else if (rv->op == UOP_NEG && is_half(t)) {
        /* The sign bit: IEEE negation, signs of zero and NaN included. */
        emit(g, "    ");
        emit_dest(g, &st->place);
        emit(g, " = (bhop_%s){ (uint16_t)(", half_name(t));
        emit_operand(g, a);
        emit(g, ".bits ^ 0x8000u) };\n");
    } else {
        if (rv->op == UOP_NEG && type_is_integer(t)) {
            if (rv->flags & KRF_CHECKED) {
                emit(g, "    if (");
                emit_operand(g, a);
                emit(g, " == ");
                emit_min(g, t);
                emit_check(g, st->span, "integer-overflow", "arithmetic overflow");
            } else {
                const char *u = uint_wide(t);
                emit(g, "    ");
                emit_dest(g, &st->place);
                emit(g, " = (");
                emit_ctype(g, t);
                emit(g, ")(-(%s)", u);
                emit_operand(g, a);
                emit(g, ");\n");
                return;
            }
        }
        emit(g, "    ");
        emit_dest(g, &st->place);
        emit(g, " = (");
        emit_ctype(g, t);
        if (rv->op == UOP_BITNOT)
            emit(g, ")~(%s)", uint_wide(t));
        else
            emit(g, ")%s", rv->op == UOP_NOT ? "!" : "-");
        emit_operand(g, a);
        emit(g, ";\n");
    }
    if (lw)
        lanes_close(g);
}

/* `x as T` (5.6), on scalars or on one lane. */
static void emit_cast_lane(Cgen *g, const KirStmt *st, TypeId from, TypeId to, TypeId to_enum)
{
    Compiler *c = g->c;
    const KirRvalue *rv = &st->rv;
    const KirOperand *a = op_at(g, rv->first_op, 0);
    bool from_int = type_is_integer(from) || from == TY_CHAR || from == TY_BOOL;
    if (from == TY_CHAR)
        from = TY_U32;
    if (from_int && (type_is_integer(to) || to == TY_CHAR)) {
        TypeId tt = to == TY_CHAR ? TY_U32 : to;
        bool fs = type_is_signed(from), ts = type_is_signed(tt);
        uint32_t fb = from == TY_BOOL ? 1 : type_bits(from), tb = type_bits(tt);
        bool exact = from == TY_BOOL || (fs == ts ? tb >= fb : !fs && tb > fb);
        if (!exact) {
            emit(g, "    if (");
            if (fs && !ts) {
                emit_operand(g, a);
                emit(g, " < 0 || (%s)", uint_wide(from));
                emit_operand(g, a);
                emit(g, " > ");
                emit_max(g, tt);
            } else if (!fs && ts) {
                emit_operand(g, a);
                emit(g, " > (%s)", uint_wide(from));
                emit_max(g, tt);
            } else {
                emit_operand(g, a);
                emit(g, " < ");
                emit_min(g, tt);
                emit(g, " || ");
                emit_operand(g, a);
                emit(g, " > ");
                emit_max(g, tt);
            }
            emit_check(g, st->span, "conversion-out-of-range", "value out of range for the type");
        }
        if (to == TY_CHAR) {
            emit(g, "    if ((%s)", uint_wide(from));
            emit_operand(g, a);
            emit(g, " > 0x10FFFF || ((%s)", uint_wide(from));
            emit_operand(g, a);
            emit(g, " >= 0xD800 && (%s)", uint_wide(from));
            emit_operand(g, a);
            emit(g, " <= 0xDFFF)");
            emit_check(g, st->span, "conversion-out-of-range", "not a Unicode scalar value");
        }
        if (to_enum) {
            Decl *d = decl_get(c, type_decl(c, to_enum));
            emit(g, "    if (1");
            for (uint32_t v = 0; v < d->count; v++) {
                __int128 val = decl_variant(c, type_decl(c, to_enum), v)->value;
                emit(g, " && ");
                emit_operand(g, a);
                emit(g, " != ");
                emit_int(g, from, val < 0, val < 0 ? (unsigned __int128)0 - (unsigned __int128)val
                                                   : (unsigned __int128)val);
            }
            emit_check(g, st->span, "conversion-out-of-range", "no variant has this value");
        }
    } else if (type_is_float(from) && type_is_integer(to)) {
        bool ts = type_is_signed(to);
        uint32_t tb = type_bits(to);
        emit(g, "    if (__builtin_isnan(");
        emit_num(g, a);
        emit(g, ")");
        emit_check(g, st->span, "conversion-out-of-range", "NaN converted to an integer");
        /* Truncate, then compare in double against exact powers of two. */
        emit(g, "    if (!(__builtin_trunc((double)");
        emit_num(g, a);
        if (ts)
            emit(g, ") >= -0x1p%u && __builtin_trunc((double)", tb - 1);
        else
            emit(g, ") >= 0.0 && __builtin_trunc((double)");    /* -0.0 passes */
        emit_num(g, a);
        emit(g, ") < 0x1p%u)", ts ? tb - 1 : tb);
        emit_check(g, st->span, "conversion-out-of-range", "value out of range for the type");
    } else if (!((type_is_integer(from) || type_is_float(from) || from == TY_BOOL)
                 && (type_is_integer(to) || type_is_float(to)))) {
        if (from != to) {
            unsupported(g, "this conversion");
            return;
        }
    }
    if (is_half(to)) {
        /* One rounding: from a double holding the value exactly, or for
         * bf16 from an integer through the runtime's rounding to odd. */
        emit(g, "    ");
        emit_dest(g, &st->place);
        if (to == TY_BF16 && type_is_integer(from)) {
            bool s = type_is_signed(from);
            emit(g, " = bhop_%c%s_to_bf16(", s ? 'i' : 'u', type_bits(from) > 64 ? "128" : "64");
            emit_operand(g, a);
            emit(g, ");\n");
        } else {
            emit(g, " = bhop_f64_to_%s((double)", half_name(to));
            emit_num(g, a);
            emit(g, ");\n");
        }
        return;
    }
    emit(g, "    ");
    emit_dest(g, &st->place);
    emit(g, " = (");
    emit_ctype(g, to);
    emit(g, ")");
    if (type_is_float(from) && type_is_integer(to)) {
        emit(g, "__builtin_trunc((double)");
        emit_num(g, a);
        emit(g, ");\n");
        return;
    }
    emit_num(g, a);
    emit(g, ";\n");
}

/* Whether t (repr'd) is held as a C pointer: a raw pointer, a borrow,
 * a `cstr` or an `extern fn`. */
static bool c_pointer(Cgen *g, TypeId t)
{
    TypeKind k = type_kind(g->c, t);
    return k == TY_PTR || k == TY_BORROW || k == TY_CSTR || k == TY_EXTFN || k == TY_SLICE;
}

static void emit_cast(Cgen *g, const KirStmt *st)
{
    Compiler *c = g->c;
    const KirRvalue *rv = &st->rv;
    const KirOperand *a = op_at(g, rv->first_op, 0);
    TypeId from = repr(g, a->type), to = repr(g, rv->type);
    TypeId to_enum = type_c_enum_int(c, type_underlying(c, rv->type)) ? type_underlying(c, rv->type) : 0;
    if (to_enum == type_underlying(c, a->type))
        to_enum = 0;    /* already one of its variants */
    if (from == to && !to_enum && rv->op != KC_TRY) {
        /* One C representation, as a distinct type and its underlying type
         * have (3.3): a copy, of a scalar or of an aggregate alike. */
        emit(g, "    ");
        emit_dest(g, &st->place);
        emit(g, " = ");
        emit_operand(g, a);
        emit(g, ";\n");
        return;
    }
    if (c_pointer(g, from) || c_pointer(g, to)) {
        /* An address, as another pointer or an integer (13.1). */
        emit(g, "    ");
        emit_dest(g, &st->place);
        emit(g, " = (");
        emit_ctype(g, to);
        emit(g, ")(uintptr_t)");
        emit_operand(g, a);
        emit(g, type_kind(c, from) == TY_SLICE ? ".ptr;\n" : ";\n");    /* `xs.ptr()` */
        return;
    }
    if (rv->op == KC_BITS) {
        /* `bitcast` of plain values of one size, through a variable: a
         * compound literal `(T){ x }` of a struct type T (an array, a
         * struct) would initialize T's first member from x. */
        emit(g, "    { ");
        emit_ctype(g, from);
        emit(g, " bhop_bc = ");
        emit_operand(g, a);
        emit(g, "; __builtin_memcpy(&");
        emit_dest(g, &st->place);
        emit(g, ", &bhop_bc, sizeof(");
        emit_ctype(g, to);
        emit(g, ")); }\n");
        return;
    }
    if (rv->op == KC_TRY) {
        /* `try_as` (std.md 13.3): the checks of `as`, each jumping to the
         * end with bhop_ok false instead of panicking. */
        TypeId ot = type_underlying(c, rv->type), tt = type_elem(c, ot);
        if (type_opt_niche(c, ot)) {
            unsupported(g, "`try_as` into this type");
            return;
        }
        TypeId te = type_c_enum_int(c, type_underlying(c, tt)) ? type_underlying(c, tt) : 0;
        uint32_t n = ++g->try_count;
        emit(g, "    {\n    ");
        emit_ctype(g, repr(g, tt));
        emit(g, " bhop_tv;\n    bool bhop_ok = true;\n    __builtin_memset(&bhop_tv, 0, sizeof bhop_tv);\n");
        g->try_cast = n;
        emit_cast_lane(g, st, repr(g, a->type), repr(g, tt), te);
        g->try_cast = 0;
        emit(g, "    bhop_try%u:\n    ", n);
        emit_place(g, &st->place);
        emit(g, " = (");
        emit_ctype(g, repr(g, rv->type));
        emit(g, "){ bhop_ok, bhop_tv };\n    }\n");
        return;
    }
    if (lanewise(g, rv->type)) {
        lanes_open(g, rv->type);
        emit_cast_lane(g, st, lane_type(g, a->type), lane_type(g, rv->type), 0);
        lanes_close(g);
        return;
    }
    emit_cast_lane(g, st, from, to, to_enum);
}

static const KirOperand *box_passed(Cgen *g, const KirStmt *st);
static const char *vt_ref(Cgen *g, uint32_t id);
static const char *tramp_ref(Cgen *g, InstId inst);

/* The members of aggregate rv of type t, as designated initializers:
 * a struct's fields, an enum variant's payload fields, or the elements
 * of an array or a tuple. */
static void emit_aggregate_members(Cgen *g, const KirRvalue *rv, TypeId t)
{
    Compiler *c = g->c;
    bool is_enum = type_kind(c, t) == TY_ENUM, is_struct = type_kind(c, t) == TY_STRUCT;
    if (rv->nops == 0 && !is_enum)
        emit(g, "0");
    bool first = true;
    for (uint32_t i = 0; i < rv->nops; i++) {
        if (type_kind(c, t) == TY_TUPLE && repr(g, type_list(c, t)[i]) == TY_VOID)
            continue;
        if (!first)
            emit(g, ", ");
        first = false;
        /* Members by name: the struct's definition may be another
         * unit's (DESIGN.md 9.8). */
        if (is_struct)
            emit(g, ".f_%s = ", field_name(g, type_decl(c, t), i));
        else if (is_enum)
            emit(g, ".f_%s = ", pfield_name(g, type_decl(c, t), rv->op, i));
        const KirProj fp = is_enum ? (KirProj){ .kind = KP_VARIANT_FIELD, .a = rv->op, .b = i }
                                   : (KirProj){ .kind = KP_FIELD, .a = i };
        if ((is_enum || type_kind(c, t) == TY_PAYLOAD) && proj_indirect(g, t, &fp)) {
            /* An indirect field (4.4): the value, copied into a new box. */
            TypeId ft = repr(g, op_at(g, rv->first_op, i)->type);
            emit(g, "(");
            emit_held_ctype(g, ft);
            emit(g, " *)bhop_box_new((");
            emit_held_ctype(g, ft);
            emit(g, "[1]){ ");
            emit_operand(g, op_at(g, rv->first_op, i));
            emit(g, " }");
            emit_size_align(g, ft);
            emit(g, ")");
            continue;
        }
        emit_operand(g, op_at(g, rv->first_op, i));
    }
}

static void emit_aggregate(Cgen *g, const KirStmt *st)
{
    Compiler *c = g->c;
    const KirRvalue *rv = &st->rv;
    TypeId t = repr(g, rv->type);
    if (type_kind(c, t) == TY_UNION) {
        /* `{ 0 }` sets the leading byte array `z`, which spans the union. */
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = (");
        emit_ctype(g, t);
        emit(g, "){ 0 };\n    ");
        emit_place(g, &st->place);
        emit(g, ".f_%s = ", field_name(g, type_decl(c, t), rv->op));
        emit_operand(g, op_at(g, rv->first_op, 0));
        emit(g, ";\n");
        return;
    }
    bool is_enum = type_kind(c, t) == TY_ENUM;
    if (is_enum && !place_boxed(g, &st->place)) {
        /* An enum: the active payload, then the tag, and none of
         * the inactive storage, which an aggregate initializer would zero
         * fill (DESIGN.md, "Union construction"). The payload's compound
         * literal is evaluated whole before the store, so it may read the
         * destination. A boxed destination keeps its single store. */
        if (rv->nops) {
            emit(g, "    (");
            emit_place(g, &st->place);
            emit(g, ").u.v_%s = (", variant_name(g, type_decl(c, t), rv->op));
            emit_ctype(g, type_payload(c, type_decl(c, t), rv->op));
            emit(g, "){ ");
            emit_aggregate_members(g, rv, t);
            emit(g, " };\n");
        }
        emit(g, "    (");
        emit_place(g, &st->place);
        emit(g, ").tag = %u;\n", rv->op);
        return;
    }
    emit(g, "    ");
    emit_place(g, &st->place);
    emit(g, " = (");
    emit_ctype(g, t);
    emit(g, "){ ");
    bool array = type_kind(c, t) == TY_ARRAY || lanewise(g, t);
    if (is_enum) {
        emit(g, ".tag = %u", rv->op);
        if (rv->nops)
            emit(g, ", .u.v_%s = { ", variant_name(g, type_decl(c, t), rv->op));
    } else if (array) {
        emit(g, "{ ");
    }
    emit_aggregate_members(g, rv, t);
    if (is_enum && rv->nops)
        emit(g, " }");
    if (array)
        emit(g, " }");
    emit(g, " };\n");
}

/* The karg function that makes an `Error` of a value of type t, or NULL. */
const char *karg_fn(Cgen *g, TypeId t)
{
    switch (repr(g, t)) {
    case TY_I8: case TY_I16: case TY_I32: case TY_I64: case TY_ISIZE: return "i64";
    case TY_U8: case TY_U16: case TY_U32: case TY_U64: case TY_USIZE: return "u64";
    case TY_I128: return "i128";
    case TY_U128: return "u128";
    case TY_BOOL: return "bool";
    case TY_CHAR: return "char";
    case TY_F16: return "f16";
    case TY_BF16: return "bf16";
    case TY_F32: return "f32";
    case TY_F64: return "f64";
    case TY_STR: return "str";
    default: return NULL;
    }
}

/* Emits a value of type t converted to `Error` (9.5): operand a, or the C
 * expression `expr` when a is NULL. An `Error` is a bhop_karg holding a
 * printable value (bhop_rt.h). */

void emit_to_error(Cgen *g, TypeId t, const KirOperand *a, const char *expr)
{
    const char *fn = repr(g, t) == TY_ANYERROR ? "" : karg_fn(g, t);
    if (!fn) {
        unsupported(g, "an `Error` of this type");
        emit(g, "(bhop_error){ 0 }");
        return;
    }
    if (*fn)
        emit(g, "bhop_karg_%s(", fn);
    if (a)
        emit_operand(g, a);
    else
        emit(g, "%s", expr);
    if (*fn)
        emit(g, ")");
}

/* How a function value of type ft takes parameter i (DESIGN.md 6,
 * "Function values"): a `mut` one by pointer (SIG_MUT), a borrowed one by
 * pointer to the caller's place, which it lends (SIG_BYREF,
 * lower_fn_type_by_ref), or to a copy of it (SIG_BYPTR), whatever the
 * value's clauses, so that conversions between fn types need no adapter;
 * a `move` one, or a `void` one, by value (0). */
uint8_t fnv_mode(Cgen *g, TypeId ft, uint32_t i)
{
    Compiler *c = g->c;
    ParamMode m = type_fn_param_mode(c, ft, i);
    if (m == PM_MUT || m == PM_OUT)
        return SIG_MUT;
    if (m != PM_BORROW || type_kind(c, repr(g, type_fn_param(c, ft, i))) == TY_VOID)
        return 0;
    return lower_fn_type_by_ref(c, ft, i) ? SIG_BYREF : SIG_BYPTR;
}

/* Qualify the held value, not its pointee: borrowing a shared T (T *)
 * takes a T * const *, not a const T **. */
static void emit_byptr_ctype(Cgen *g, TypeId t)
{
    emit_held_ctype(g, t);
    emit(g, " const *");
}

/* `R (*)(void *, P...)`: the code pointer of a function value of type ft,
 * whose `mut` and borrowed parameters are pointers (fnv_mode). */
void emit_fn_ptr_type(Cgen *g, TypeId ft)
{
    Compiler *c = g->c;
    emit_ctype(g, type_fn_ret(c, ft));
    emit(g, " (*)(void *");
    for (uint32_t i = 0; i < type_fn_param_count(c, ft); i++) {
        uint8_t m = fnv_mode(g, ft, i);
        emit(g, ", ");
        TypeId pt = type_fn_param(c, ft, i);
        if (m == SIG_BYPTR) {
            emit_byptr_ctype(g, pt);
        } else {
            emit_held_ctype(g, pt);
            if (m)
                emit(g, " *");
        }
    }
    emit(g, ")");
}

/* The hash of KirVtNode n's path: of its links' hashes and its index.
 * A node refers only to nodes made before it, so they are hashed in
 * order, each once. */
static Hash vtp_hash(Cgen *g, uint32_t n)
{
    const KirProgram *kp = g->kp;
    if (n >= g->vtp_known) {
        Hash *h = arena_alloc(&g->c->arena, (kp->vtnodes.len + 1) * sizeof *h);
        if (g->vtp_known)
            memcpy(h, g->vtp_hash, g->vtp_known * sizeof *h);
        for (uint32_t i = g->vtp_known ? g->vtp_known : 1; i < kp->vtnodes.len; i++) {
            const KirVtNode *v = &kp->vtnodes.items[i];
            Hasher hh;
            hasher_init(&hh, 107);
            hasher_hash(&hh, v->first && v->first < i ? h[v->first] : (Hash){ 0, 0 });
            hasher_u64(&hh, v->idx);
            hasher_hash(&hh, v->rest && v->rest < i ? h[v->rest] : (Hash){ 0, 0 });
            h[i] = hasher_done(&hh);
        }
        g->vtp_hash = h;
        g->vtp_known = kp->vtnodes.len;
    }
    return g->vtp_hash[n];
}

/* `kvp_<h>`: the static function that follows KirVtNode n from a table
 * (kir.h), named after its path, so that equal paths are one function;
 * made with the functions of the nodes it calls, each of which it needs,
 * by an explicit stack. Needed by the current piece. */
static const char *vtp_ref(Cgen *g, uint32_t n)
{
    Compiler *c = g->c;
    const KirProgram *kp = g->kp;
    const char *top = hexname(g, "kvp_", vtp_hash(g, n));
    uint32_t idx = find_piece(g, top);
    if (idx) {
        need(g, idx - 1, false);
        return top;
    }
    Vec(uint32_t) stack = { 0 };
    vec_push(&c->arena, &stack, n);
    while (stack.len) {
        uint32_t m = stack.items[stack.len - 1];
        const KirVtNode *v = &kp->vtnodes.items[m];
        const char *name = hexname(g, "kvp_", vtp_hash(g, m));
        if (find_piece(g, name)) {
            stack.len--;
            continue;
        }
        const char *fname = NULL, *rname = NULL;
        bool wait = false;
        if (v->first && v->first < m) {
            fname = hexname(g, "kvp_", vtp_hash(g, v->first));
            if (!find_piece(g, fname)) {
                vec_push(&c->arena, &stack, v->first);
                wait = true;
            }
        }
        if (v->rest && v->rest < m) {
            rname = hexname(g, "kvp_", vtp_hash(g, v->rest));
            if (!find_piece(g, rname)) {
                vec_push(&c->arena, &stack, v->rest);
                wait = true;
            }
        }
        if (wait)
            continue;
        stack.len--;
        uint32_t p = add_piece(g, name, CK_HELPER, 0, 0, false, (Hash){ 0, 0 });
        g->define.items[p] = 0;         /* written here, not by gen_piece */
        size_t len = 3 * strlen(name) + 160;
        char *proto = arena_alloc(&c->arena, len), *code = arena_alloc(&c->arena, len);
        snprintf(proto, len, "static inline const bhop_slot *%s(const bhop_slot *v);\n", name);
        char inner[96];
        if (fname)
            snprintf(inner, sizeof inner, "%s(v)[%u].vt", fname, v->idx);
        else
            snprintf(inner, sizeof inner, "v[%u].vt", v->idx);
        if (rname)
            snprintf(code, len, "\nstatic inline const bhop_slot *%s(const bhop_slot *v)\n{\n    return %s(%s);\n}\n",
                     name, rname, inner);
        else
            snprintf(code, len, "\nstatic inline const bhop_slot *%s(const bhop_slot *v)\n{\n    return %s;\n}\n",
                     name, inner);
        CgPiece *pc = &g->rec->pieces.items[p];
        pc->sec[CG_PROTO] = proto;
        pc->sec[CG_CODE] = code;
        uint32_t saved = g->cur;
        g->cur = p;
        if (fname)
            need(g, find_piece(g, fname) - 1, false);
        if (rname)
            need(g, find_piece(g, rname) - 1, false);
        g->cur = saved;
    }
    need(g, find_piece(g, top) - 1, false);
    return top;
}

/* The table that KirVtNode n reaches from the table of the `dyn` operand
 * o: `(o).vt`, or `kvp_<h>((o).vt)`. */
static void emit_vt_of(Cgen *g, const KirOperand *o, uint32_t n)
{
    if (n && n < g->kp->vtnodes.len) {
        emit(g, "%s((", vtp_ref(g, n));
        emit_operand(g, o);
        emit(g, ").vt)");
        return;
    }
    emit(g, "(");
    emit_operand(g, o);
    emit(g, ").vt");
}

/* `(uint64_t[]){ ops[from], ops[from + step], ... }`, n of them. */
static void emit_u64_array(Cgen *g, const KirRvalue *rv, uint32_t from, uint32_t step, uint32_t n)
{
    emit(g, "(uint64_t[]){ ");
    for (uint32_t i = 0; i < n; i++) {
        if (i)
            emit(g, ", ");
        emit_operand(g, op_at(g, rv->first_op, from + i * step));
    }
    emit(g, " }");
}
/* KR_VIEW (DESIGN.md 5.7): the runtime computes extents, strides and
 * offsets, and traps; the pointer is kept here. */
static void emit_view(Cgen *g, const KirStmt *st)
{
    Compiler *c = g->c;
    const KirRvalue *rv = &st->rv;
    const KirOperand *v = op_at(g, rv->first_op, 0);
    TypeId rt = repr(g, rv->type);
    uint64_t rank = type_kind(c, rt) == TY_VIEW ? type_get(c, rt)->n : 0;
    uint64_t vrank = rv->nops && type_kind(c, repr(g, v->type)) == TY_VIEW
                     ? type_get(c, repr(g, v->type))->n : 0;
    switch ((KirViewOp)rv->op) {
    case KV_RESHAPE: case KV_RESHAPE_COL: case KV_STRIDED:
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, ".ptr = (");
        emit_operand(g, v);
        emit(g, ").ptr;\n    %s(", rv->op == KV_STRIDED ? "bhop_view_strided" : "bhop_view_reshape");
        emit_place(g, &st->place);
        emit(g, ".ext, ");
        emit_place(g, &st->place);
        emit(g, ".str, %" PRIu64 ", ", rank);
        emit_u64_array(g, rv, 1, 1, rank);
        emit(g, ", ");
        if (rv->op == KV_STRIDED) {
            emit_u64_array(g, rv, 1 + rank, 1, rank);
            emit(g, ", (");
            emit_operand(g, v);
            emit(g, ").len, %s, ", type_get(c, rv->type)->flags & TYF_MUT ? "true" : "false");
        } else {
            emit(g, "(");
            emit_operand(g, v);
            emit(g, ").len, %s, ", rv->op == KV_RESHAPE_COL ? "true" : "false");
        }
        emit_loc(g, st->span);
        emit(g, ");\n");
        return;
    case KV_OF_ARRAY: {
        /* Extents from the array lengths, outside in; row-major strides. */
        TypeId at = repr(g, rv->place.type);
        uint64_t *ext = arena_alloc(&c->arena, (size_t)rank * sizeof *ext);
        TypeId et = at;
        for (uint32_t d = 0; d < rank; d++) {
            ext[d] = type_get(c, et)->n;
            et = repr(g, type_elem(c, et));
        }
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, ".ptr = (");
        emit_ctype(g, type_elem(c, rt));
        emit(g, " *)(void *)&");
        emit_place(g, &rv->place);
        emit(g, ";\n");
        uint64_t stride = 1;
        for (uint32_t i = rank; i-- > 0;) {
            emit(g, "    ");
            emit_place(g, &st->place);
            emit(g, ".ext[%u] = UINT64_C(%" PRIu64 ");\n    ", i, ext[i]);
            emit_place(g, &st->place);
            emit(g, ".str[%u] = UINT64_C(%" PRIu64 ");\n", i, stride);
            stride *= ext[i];
        }
        return;
    }
    case KV_OFFSET:
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = bhop_view_offset((");
        emit_operand(g, v);
        emit(g, ").ext, (");
        emit_operand(g, v);
        emit(g, ").str, %" PRIu64 ", ", vrank);
        emit_u64_array(g, rv, 1, 1, vrank);
        emit(g, ", ");
        emit_loc(g, st->span);
        emit(g, ");\n");
        return;
    case KV_EXTENT: case KV_STRIDE:
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = bhop_view_dim((");
        emit_operand(g, v);
        emit(g, ").%s, %" PRIu64 ", ", rv->op == KV_EXTENT ? "ext" : "str", vrank);
        emit_operand(g, op_at(g, rv->first_op, 1));
        emit(g, ", ");
        emit_loc(g, st->span);
        emit(g, ");\n");
        return;
    case KV_IS_CONTIGUOUS:
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = bhop_view_contiguous((");
        emit_operand(g, v);
        emit(g, ").ext, (");
        emit_operand(g, v);
        emit(g, ").str, %" PRIu64 ");\n", vrank);
        return;
    case KV_TRANSPOSE: case KV_RECAST:
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = ");
        emit_operand(g, v);
        emit(g, ";\n");
        if (rv->op == KV_TRANSPOSE) {
            for (int f = 0; f < 2; f++) {
                const char *m = f ? "str" : "ext";
                emit(g, "    ");
                emit_place(g, &st->place);
                emit(g, ".%s[0] = (", m);
                emit_operand(g, v);
                emit(g, ").%s[1];\n    ", m);
                emit_place(g, &st->place);
                emit(g, ".%s[1] = (", m);
                emit_operand(g, v);
                emit(g, ").%s[0];\n", m);
            }
        }
        return;
    case KV_BLOCK:
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, ".ptr = (");
        emit_operand(g, v);
        emit(g, ").ptr + bhop_view_block(");
        emit_place(g, &st->place);
        emit(g, ".ext, ");
        emit_place(g, &st->place);
        emit(g, ".str, (");
        emit_operand(g, v);
        emit(g, ").ext, (");
        emit_operand(g, v);
        emit(g, ").str, %" PRIu64 ", ", vrank);
        emit_u64_array(g, rv, 1, 3, vrank);
        emit(g, ", ");
        emit_u64_array(g, rv, 2, 3, vrank);
        emit(g, ", ");
        emit_u64_array(g, rv, 3, 3, vrank);
        emit(g, ", ");
        emit_loc(g, st->span);
        emit(g, ");\n");
        return;
    case KV_LINE: {
        /* ops: V, then an index per dimension, the range's dimension
         * holding lo, and its hi last. */
        uint32_t dim = rv->aux;
        emit(g, "    {\n        uint64_t bhop_n;\n        uint64_t bhop_o = bhop_view_line((");
        emit_operand(g, v);
        emit(g, ").ext, (");
        emit_operand(g, v);
        emit(g, ").str, %" PRIu64 ", %u, ", vrank, dim);
        emit_u64_array(g, rv, 1, 1, vrank);
        emit(g, ", ");
        emit_operand(g, op_at(g, rv->first_op, 1 + vrank));
        emit(g, ", ");
        emit_operand(g, op_at(g, rv->first_op, 2 + vrank));
        emit(g, ", &bhop_n, ");
        emit_loc(g, st->span);
        emit(g, ");\n        ");
        emit_place(g, &st->place);
        emit(g, " = (");
        emit_ctype(g, repr(g, st->place.type));
        emit(g, "){ (");
        emit_operand(g, v);
        emit(g, ").ptr + bhop_o, bhop_n };\n    }\n");
        return;
    }
    }
}

/* Retains every reference in the value at place p of type t, just
 * copied (KRF_RETAIN): a reference directly, an aggregate through its
 * retain glue kret_N (emit_retain_glue). */
static void emit_retain(Cgen *g, const KirPlace *p, TypeId t)
{
    Compiler *c = g->c;
    TypeId r = repr(g, t);
    if (type_kind(c, r) == TY_SHARED) {
        emit(g, "    bhop_ref_retain(");
        emit_place(g, p);
        if (type_shared_indirect(c, r))
            emit(g, type_kind(c, type_elem(c, r)) == TY_DYN ? ".data" : ".env");
        emit(g, ");\n");
        return;
    }
    if (r == TY_STR || r == TY_ANYERROR) {
        emit(g, "    %s(&", r == TY_STR ? "bhop_str_retain" : "bhop_error_retain");
        emit_place(g, p);
        emit(g, ");\n");
        return;
    }
    uint32_t id = 0;
    if (!u32map_get(&g->kp->drop_by_type, t, &id) || !id) {
        unsupported(g, "copying this managed value");
        return;
    }
    emit(g, "    %s(&", glue_ref(g, CK_RET, id));
    emit_place(g, p);
    emit(g, ");\n");
}

/* KR_MANAGED (kir.h): counted objects (3.5, 7.7). */
static void emit_managed(Cgen *g, const KirStmt *st)
{
    Compiler *c = g->c;
    const KirRvalue *rv = &st->rv;
    const KirOperand *a = op_at(g, rv->first_op, 0);
    switch ((KirManagedOp)rv->op) {
    case KM_NEW: {
        /* The object's descriptor is at file scope (emit_type_infos): a
         * block scope per object made would make gcc's parser walk the
         * function's labels at the end of each (DESIGN.md 6). */
        TypeId vt = type_elem(c, repr(g, rv->type));
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = bhop_share_new(&%s);\n    *(", kti_ref(g, vt, rv->aux));
        emit_place(g, &st->place);
        emit(g, ") = ");
        emit_operand(g, a);
        emit(g, ";\n");
        return;
    }
    case KM_REF_DYN:
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = (bhop_dyn){ (void *)");
        emit_operand(g, a);
        emit(g, ", %s };\n", vt_ref(g, rv->aux));
        return;
    case KM_RETYPE:
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = ");
        emit_operand(g, a);
        emit(g, ";\n");
        return;
    case KM_RAW_PEEK:
        /* 13.6: a new handle; C keeps its own count. */
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = (");
        emit_ctype(g, rv->type);
        emit(g, ")(");
        emit_operand(g, a);
        emit(g, ");\n    bhop_ref_retain(");
        emit_place(g, &st->place);
        emit(g, ");\n");
        return;
    }
    unsupported(g, "this operation on a counted object");
}

static void emit_assign(Cgen *g, const KirStmt *st)
{
    Compiler *c = g->c;
    const KirRvalue *rv = &st->rv;
    TypeId pt = repr(g, st->place.type);
    bool void_dest = type_kind(c, pt) == TY_VOID || type_kind(c, pt) == TY_NEVER;
    switch (rv->kind) {
    case KR_USE:
        if (void_dest)
            return;
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = ");
        emit_operand(g, op_at(g, rv->first_op, 0));
        emit(g, ";\n");
        if (rv->flags & KRF_LASTUSE) {
            /* A last use (7.2): the reference moves, and the local
             * releases nothing at the end of its scope. */
            LocalId f = g->b->locals.items[op_at(g, rv->first_op, 0)->place.base].flag;
            if (f)
                emit(g, "    _%u = 0;\n", f);
        } else if (rv->flags & KRF_RETAIN)
            emit_retain(g, &st->place, st->place.type);
        return;
    case KR_MANAGED:
        emit_managed(g, st);
        return;
    case KR_ATOMIC: {
        static const char *const orders[] = { "__ATOMIC_RELAXED", "__ATOMIC_ACQUIRE", "__ATOMIC_RELEASE",
                                              "__ATOMIC_ACQ_REL", "__ATOMIC_SEQ_CST" };
        const char *order = orders[rv->aux & 255];
        const KirOperand *ops = op_at(g, rv->first_op, 0);
        if (rv->op == BI_ATOMIC_FENCE) {
            emit(g, "    if (");
            emit_operand(g, ops);
            emit(g, ") __atomic_thread_fence(%s); else __atomic_signal_fence(%s);\n", order, order);
            return;
        }
        emit(g, "    ");
        if (!void_dest) {
            emit_place(g, &st->place);
            emit(g, " = ");
        }
        if (rv->op == BI_ATOMIC_CAS) {
            /* C writes back the observed value on failure and leaves the
             * expected value alone on success. Both are the required result. */
            emit_operand(g, ops + 1);
            emit(g, ";\n    (void)__atomic_compare_exchange_n(");
            emit_operand(g, ops);
            emit(g, ", &");
            emit_place(g, &st->place);
            emit(g, ", ");
            emit_operand(g, ops + 2);
            emit(g, ", 0, %s, %s);\n", order, orders[rv->aux >> 8]);
            return;
        }
        const char *op = rv->op == BI_ATOMIC_LOAD ? "load_n" : rv->op == BI_ATOMIC_STORE ? "store_n"
                       : rv->op == BI_ATOMIC_SWAP ? "exchange_n" : "fetch_add";
        emit(g, "__atomic_%s(", op);
        for (uint32_t i = 0; i < rv->nops; i++) {
            emit_operand(g, ops + i);
            emit(g, ", ");
        }
        emit(g, "%s);\n", order);
        return;
    }
    case KR_GPU_OP: {
        const KirOperand *ops = &g->b->operands.items[rv->first_op];
        if (rv->op >= KG_TILE_ZERO && rv->op <= KG_TILE_CAST_F16) {
            Compiler *c = g->c;
            emit(g, "    {\n");
            switch ((KirGpuOp)rv->op) {
            case KG_TILE_ZERO:
                emit(g, "    memset(&"); emit_place(g, &st->place);
                emit(g, ", 0, sizeof("); emit_place(g, &st->place); emit(g, "));\n");
                break;
            case KG_TILE_FILL: {
                TypeId tt = repr(g, rv->type);
                uint32_t cnt = type_tile_rows(c, tt) * type_tile_cols(c, tt);
                emit(g, "    for (uint32_t bhop_ti = 0; bhop_ti < %u; bhop_ti++) ", cnt);
                emit_place(g, &st->place); emit(g, ".a[bhop_ti] = "); emit_operand(g, &ops[0]); emit(g, ";\n");
                break;
            }
            case KG_TILE_LOAD:
            case KG_TILE_LOAD_T:
            case KG_TILE_LOAD_PACKED:
            case KG_TILE_LOAD_T_PACKED: {
                TypeId tt = repr(g, rv->type);
                uint32_t m = type_tile_rows(c, tt), n = type_tile_cols(c, tt);
                bool trans = rv->op == KG_TILE_LOAD_T || rv->op == KG_TILE_LOAD_T_PACKED;
                bool packed = rv->op == KG_TILE_LOAD_PACKED || rv->op == KG_TILE_LOAD_T_PACKED;
                uint32_t mr = trans ? n : m, mc = (trans ? m : n) / (packed ? 4u : 1u);
                emit(g, "    {\n        size_t bhop_off = (size_t)("); emit_operand(g, &ops[1]);
                emit(g, "), bhop_str = (size_t)("); emit_operand(g, &ops[2]);
                emit(g, "), bhop_rspan = 0, bhop_loff = 0, bhop_lidx = 0;\n");
                emit(g, "        bool bhop_ovf = __builtin_mul_overflow((size_t)%u, bhop_str, &bhop_rspan)"
                        " || __builtin_add_overflow(bhop_rspan, (size_t)%u, &bhop_loff)"
                        " || __builtin_add_overflow(bhop_off, bhop_loff, &bhop_lidx);\n", mr - 1u, mc - 1u);
                emit(g, "        if (!(!bhop_ovf && bhop_lidx < ("); emit_operand(g, &ops[0]); emit(g, ").len)");
                emit_check(g, st->span, "index-out-of-bounds", "index out of bounds");
                emit(g, "        for (uint32_t bhop_tr = 0; bhop_tr < %u; bhop_tr++) for (uint32_t bhop_tc = 0; bhop_tc < %u; bhop_tc++) ", m, n);
                emit_place(g, &st->place); emit(g, ".a[bhop_tr * %u + bhop_tc] = ", n);
                if (packed) {
                    const char *sr = trans ? "bhop_tc" : "bhop_tr";
                    const char *sc = trans ? "bhop_tr" : "bhop_tc";
                    emit(g, "(int8_t)((("); emit_operand(g, &ops[0]);
                    emit(g, ").ptr[bhop_off + (size_t)%s * bhop_str + (size_t)(%s >> 2)] >> ((%s & 3u) * 8u)) & 0xffu);\n    }\n", sr, sc, sc);
                } else if (trans) {
                    emit(g, "("); emit_operand(g, &ops[0]);
                    emit(g, ").ptr[bhop_off + (size_t)bhop_tc * bhop_str + (size_t)bhop_tr];\n    }\n");
                } else {
                    emit(g, "("); emit_operand(g, &ops[0]);
                    emit(g, ").ptr[bhop_off + (size_t)bhop_tr * bhop_str + (size_t)bhop_tc];\n    }\n");
                }
                break;
            }
            case KG_TILE_LOAD_OR:
            case KG_TILE_LOAD_T_OR: {
                TypeId tt = repr(g, rv->type);
                uint32_t m = type_tile_rows(c, tt), n = type_tile_cols(c, tt);
                bool trans = rv->op == KG_TILE_LOAD_T_OR;
                uint32_t mr = trans ? n : m, mc = trans ? m : n;
                emit(g, "    {\n        size_t bhop_off = (size_t)("); emit_operand(g, &ops[1]);
                emit(g, "), bhop_str = (size_t)("); emit_operand(g, &ops[2]);
                emit(g, "), bhop_vr = (size_t)("); emit_operand(g, &ops[3]);
                emit(g, "), bhop_vc = (size_t)("); emit_operand(g, &ops[4]); emit(g, ");\n");
                emit(g, "        size_t bhop_ar = bhop_vr < (size_t)%u ? bhop_vr : (size_t)%u;\n", mr, mr);
                emit(g, "        size_t bhop_ac = bhop_vc < (size_t)%u ? bhop_vc : (size_t)%u;\n", mc, mc);
                emit(g, "        if (bhop_ar > 0 && bhop_ac > 0) {\n");
                emit(g, "            size_t bhop_rspan = 0, bhop_loff = 0, bhop_lidx = 0;\n");
                emit(g, "            bool bhop_ovf = __builtin_mul_overflow(bhop_ar - 1, bhop_str, &bhop_rspan)"
                        " || __builtin_add_overflow(bhop_rspan, bhop_ac - 1, &bhop_loff)"
                        " || __builtin_add_overflow(bhop_off, bhop_loff, &bhop_lidx);\n");
                emit(g, "            if (!(!bhop_ovf && bhop_lidx < ("); emit_operand(g, &ops[0]); emit(g, ").len)");
                emit_check(g, st->span, "index-out-of-bounds", "index out of bounds");
                emit(g, "        }\n");
                emit(g, "        for (uint32_t bhop_tr = 0; bhop_tr < %u; bhop_tr++) for (uint32_t bhop_tc = 0; bhop_tc < %u; bhop_tc++) {\n", m, n);
                if (trans) {
                    emit(g, "            if ((size_t)bhop_tc < bhop_vr && (size_t)bhop_tr < bhop_vc) ");
                    emit_place(g, &st->place); emit(g, ".a[bhop_tr * %u + bhop_tc] = (", n);
                    emit_operand(g, &ops[0]); emit(g, ").ptr[bhop_off + (size_t)bhop_tc * bhop_str + (size_t)bhop_tr];\n");
                } else {
                    emit(g, "            if ((size_t)bhop_tr < bhop_vr && (size_t)bhop_tc < bhop_vc) ");
                    emit_place(g, &st->place); emit(g, ".a[bhop_tr * %u + bhop_tc] = (", n);
                    emit_operand(g, &ops[0]); emit(g, ").ptr[bhop_off + (size_t)bhop_tr * bhop_str + (size_t)bhop_tc];\n");
                }
                emit(g, "            else "); emit_place(g, &st->place); emit(g, ".a[bhop_tr * %u + bhop_tc] = ", n);
                emit_operand(g, &ops[5]); emit(g, ";\n        }\n    }\n");
                break;
            }
            case KG_TILE_STORE: {
                TypeId tt = repr(g, ops[0].type);
                uint32_t m = type_tile_rows(c, tt), n = type_tile_cols(c, tt);
                emit(g, "    {\n        size_t bhop_off = (size_t)("); emit_operand(g, &ops[2]);
                emit(g, "), bhop_str = (size_t)("); emit_operand(g, &ops[3]);
                emit(g, "), bhop_rspan = 0, bhop_loff = 0, bhop_lidx = 0;\n");
                emit(g, "        bool bhop_ovf = __builtin_mul_overflow((size_t)%u, bhop_str, &bhop_rspan)"
                        " || __builtin_add_overflow(bhop_rspan, (size_t)%u, &bhop_loff)"
                        " || __builtin_add_overflow(bhop_off, bhop_loff, &bhop_lidx);\n", m - 1u, n - 1u);
                emit(g, "        if (!(!bhop_ovf && bhop_lidx < ("); emit_operand(g, &ops[1]); emit(g, ").len)");
                emit_check(g, st->span, "index-out-of-bounds", "index out of bounds");
                emit(g, "        for (uint32_t bhop_tr = 0; bhop_tr < %u; bhop_tr++) for (uint32_t bhop_tc = 0; bhop_tc < %u; bhop_tc++) (", m, n);
                emit_operand(g, &ops[1]); emit(g, ").ptr[bhop_off + (size_t)bhop_tr * bhop_str + (size_t)bhop_tc] = (");
                emit_operand(g, &ops[0]); emit(g, ").a[bhop_tr * %u + bhop_tc];\n    }\n", n);
                break;
            }
            case KG_TILE_STORE_BOUNDS: {
                TypeId tt = repr(g, ops[0].type);
                uint32_t m = type_tile_rows(c, tt), n = type_tile_cols(c, tt);
                emit(g, "    {\n        size_t bhop_off = (size_t)("); emit_operand(g, &ops[2]);
                emit(g, "), bhop_str = (size_t)("); emit_operand(g, &ops[3]);
                emit(g, "), bhop_vr = (size_t)("); emit_operand(g, &ops[4]);
                emit(g, "), bhop_vc = (size_t)("); emit_operand(g, &ops[5]); emit(g, ");\n");
                emit(g, "        size_t bhop_ar = bhop_vr < (size_t)%u ? bhop_vr : (size_t)%u;\n", m, m);
                emit(g, "        size_t bhop_ac = bhop_vc < (size_t)%u ? bhop_vc : (size_t)%u;\n", n, n);
                emit(g, "        if (bhop_ar > 0 && bhop_ac > 0) {\n");
                emit(g, "            size_t bhop_rspan = 0, bhop_loff = 0, bhop_lidx = 0;\n");
                emit(g, "            bool bhop_ovf = __builtin_mul_overflow(bhop_ar - 1, bhop_str, &bhop_rspan)"
                        " || __builtin_add_overflow(bhop_rspan, bhop_ac - 1, &bhop_loff)"
                        " || __builtin_add_overflow(bhop_off, bhop_loff, &bhop_lidx);\n");
                emit(g, "            if (!(!bhop_ovf && bhop_lidx < ("); emit_operand(g, &ops[1]); emit(g, ").len)");
                emit_check(g, st->span, "index-out-of-bounds", "index out of bounds");
                emit(g, "            for (uint32_t bhop_tr = 0; bhop_tr < (uint32_t)bhop_ar; bhop_tr++) for (uint32_t bhop_tc = 0; bhop_tc < (uint32_t)bhop_ac; bhop_tc++) (");
                emit_operand(g, &ops[1]); emit(g, ").ptr[bhop_off + (size_t)bhop_tr * bhop_str + (size_t)bhop_tc] = (");
                emit_operand(g, &ops[0]); emit(g, ").a[bhop_tr * %u + bhop_tc];\n        }\n    }\n", n);
                break;
            }
            case KG_TILE_MMA: {
                TypeId ta = repr(g, ops[0].type), tc = repr(g, rv->type);
                uint32_t m = type_tile_rows(c, tc), n = type_tile_cols(c, tc), k = type_tile_cols(c, ta);
                TypeId ea = type_elem(c, ta);
                if (ea == TY_I8) {
                    emit(g, "    {\n        int32_t bhop_mma_out[%u];\n", m * n);
                    emit(g, "        for (uint32_t bhop_tr = 0; bhop_tr < %u; bhop_tr++) for (uint32_t bhop_tc = 0; bhop_tc < %u; bhop_tc++) {\n", m, n);
                    emit(g, "            int32_t bhop_sum = ("); emit_operand(g, &ops[2]); emit(g, ").a[bhop_tr * %u + bhop_tc];\n", n);
                    emit(g, "            for (uint32_t bhop_tk = 0; bhop_tk < %u; bhop_tk++) {\n", k);
                    emit(g, "                int32_t bhop_va = (int32_t)(("); emit_operand(g, &ops[0]); emit(g, ").a[bhop_tr * %u + bhop_tk]);\n", k);
                    emit(g, "                int32_t bhop_vb = (int32_t)(("); emit_operand(g, &ops[1]); emit(g, ").a[bhop_tk * %u + bhop_tc]);\n", n);
                    emit(g, "                bhop_sum = (int32_t)((uint32_t)bhop_sum + (uint32_t)(bhop_va * bhop_vb));\n            }\n");
                    emit(g, "            bhop_mma_out[bhop_tr * %u + bhop_tc] = bhop_sum;\n        }\n", n);
                    emit(g, "        for (uint32_t bhop_ti = 0; bhop_ti < %u; bhop_ti++) ", m * n);
                    emit_place(g, &st->place); emit(g, ".a[bhop_ti] = bhop_mma_out[bhop_ti];\n    }\n");
                    break;
                }
                bool half = ea == TY_F16;
                emit(g, "    {\n        float bhop_mma_out[%u];\n", m * n);
                emit(g, "        for (uint32_t bhop_tr = 0; bhop_tr < %u; bhop_tr++) for (uint32_t bhop_tc = 0; bhop_tc < %u; bhop_tc++) {\n", m, n);
                emit(g, "            float bhop_sum = ("); emit_operand(g, &ops[2]); emit(g, ").a[bhop_tr * %u + bhop_tc];\n", n);
                emit(g, "            for (uint32_t bhop_tk = 0; bhop_tk < %u; bhop_tk++) {\n", k);
                if (half) {
                    emit(g, "                float bhop_va = (float)bhop_f16_to_f64(("); emit_operand(g, &ops[0]); emit(g, ").a[bhop_tr * %u + bhop_tk]);\n", k);
                    emit(g, "                float bhop_vb = (float)bhop_f16_to_f64(("); emit_operand(g, &ops[1]); emit(g, ").a[bhop_tk * %u + bhop_tc]);\n", n);
                } else {
                    emit(g, "                float bhop_va = ("); emit_operand(g, &ops[0]); emit(g, ").a[bhop_tr * %u + bhop_tk];\n", k);
                    emit(g, "                float bhop_vb = ("); emit_operand(g, &ops[1]); emit(g, ").a[bhop_tk * %u + bhop_tc];\n", n);
                }
                emit(g, "                bhop_sum += bhop_va * bhop_vb;\n            }\n");
                emit(g, "            bhop_mma_out[bhop_tr * %u + bhop_tc] = bhop_sum;\n        }\n", n);
                emit(g, "        for (uint32_t bhop_ti = 0; bhop_ti < %u; bhop_ti++) ", m * n);
                emit_place(g, &st->place); emit(g, ".a[bhop_ti] = bhop_mma_out[bhop_ti];\n    }\n");
                break;
            }
            case KG_TILE_ROW_MAX: {
                TypeId tt = repr(g, ops[0].type);
                uint32_t m = type_tile_rows(c, tt), n = type_tile_cols(c, tt);
                emit(g, "    for (uint32_t bhop_tr = 0; bhop_tr < %u; bhop_tr++) {\n", m);
                emit(g, "        float bhop_mx = ("); emit_operand(g, &ops[0]); emit(g, ").a[bhop_tr * %u];\n", n);
                emit(g, "        for (uint32_t bhop_tc = 1; bhop_tc < %u; bhop_tc++) { float bhop_v = (", n);
                emit_operand(g, &ops[0]); emit(g, ").a[bhop_tr * %u + bhop_tc]; if (bhop_v > bhop_mx) bhop_mx = bhop_v; }\n        ", n);
                emit_place(g, &st->place); emit(g, ".a[bhop_tr] = bhop_mx;\n    }\n");
                break;
            }
            case KG_TILE_ROW_SUM: {
                TypeId tt = repr(g, ops[0].type);
                uint32_t m = type_tile_rows(c, tt), n = type_tile_cols(c, tt);
                emit(g, "    for (uint32_t bhop_tr = 0; bhop_tr < %u; bhop_tr++) {\n", m);
                emit(g, "        float bhop_sm = 0.0f;\n");
                emit(g, "        for (uint32_t bhop_tc = 0; bhop_tc < %u; bhop_tc++) bhop_sm += (", n);
                emit_operand(g, &ops[0]); emit(g, ").a[bhop_tr * %u + bhop_tc];\n        ", n);
                emit_place(g, &st->place); emit(g, ".a[bhop_tr] = bhop_sm;\n    }\n");
                break;
            }
            case KG_TILE_SCALE: {
                TypeId tt = repr(g, rv->type);
                uint32_t cnt = type_tile_rows(c, tt) * type_tile_cols(c, tt);
                emit(g, "    for (uint32_t bhop_ti = 0; bhop_ti < %u; bhop_ti++) ", cnt);
                emit_place(g, &st->place); emit(g, ".a[bhop_ti] = ("); emit_operand(g, &ops[0]);
                emit(g, ").a[bhop_ti] * ("); emit_operand(g, &ops[1]); emit(g, ");\n");
                break;
            }
            case KG_TILE_SUB_ROWS:
            case KG_TILE_MUL_ROWS: {
                TypeId tt = repr(g, rv->type);
                uint32_t m = type_tile_rows(c, tt), n = type_tile_cols(c, tt);
                const char *op_s = rv->op == KG_TILE_SUB_ROWS ? "-" : "*";
                emit(g, "    for (uint32_t bhop_tr = 0; bhop_tr < %u; bhop_tr++) for (uint32_t bhop_tc = 0; bhop_tc < %u; bhop_tc++) ", m, n);
                emit_place(g, &st->place); emit(g, ".a[bhop_tr * %u + bhop_tc] = (", n);
                emit_operand(g, &ops[0]); emit(g, ").a[bhop_tr * %u + bhop_tc] %s (", n, op_s);
                emit_operand(g, &ops[1]); emit(g, ").a[bhop_tr];\n");
                break;
            }
            case KG_TILE_MUL_COLS: {
                TypeId tt = repr(g, rv->type);
                uint32_t m = type_tile_rows(c, tt), n = type_tile_cols(c, tt);
                emit(g, "    for (uint32_t bhop_tr = 0; bhop_tr < %u; bhop_tr++) for (uint32_t bhop_tc = 0; bhop_tc < %u; bhop_tc++) ", m, n);
                emit_place(g, &st->place); emit(g, ".a[bhop_tr * %u + bhop_tc] = (", n);
                emit_operand(g, &ops[0]); emit(g, ").a[bhop_tr * %u + bhop_tc] * (", n);
                emit_operand(g, &ops[1]); emit(g, ").a[bhop_tc];\n");
                break;
            }
            case KG_TILE_MUL_ROWS_SLICE:
            case KG_TILE_MUL_COLS_SLICE: {
                TypeId tt = repr(g, rv->type);
                uint32_t m = type_tile_rows(c, tt), n = type_tile_cols(c, tt);
                bool by_row = rv->op == KG_TILE_MUL_ROWS_SLICE;
                uint32_t need = by_row ? m : n;
                emit(g, "    {\n        size_t bhop_off = "); emit_operand(g, &ops[2]); emit(g, ";\n");
                emit(g, "        if (!(bhop_off <= ("); emit_operand(g, &ops[1]); emit(g, ").len && (");
                emit_operand(g, &ops[1]); emit(g, ").len - bhop_off >= %u))", need);
                emit_check(g, st->span, "index-out-of-bounds", "index out of bounds");
                emit(g, "        for (uint32_t bhop_tr = 0; bhop_tr < %u; bhop_tr++) for (uint32_t bhop_tc = 0; bhop_tc < %u; bhop_tc++) ", m, n);
                emit_place(g, &st->place); emit(g, ".a[bhop_tr * %u + bhop_tc] = (", n);
                emit_operand(g, &ops[0]); emit(g, ").a[bhop_tr * %u + bhop_tc] * (", n);
                emit_operand(g, &ops[1]); emit(g, ").ptr[bhop_off + %s];\n    }\n", by_row ? "bhop_tr" : "bhop_tc");
                break;
            }
            case KG_TILE_ADD: {
                TypeId tt = repr(g, rv->type);
                uint32_t cnt = type_tile_rows(c, tt) * type_tile_cols(c, tt);
                emit(g, "    for (uint32_t bhop_ti = 0; bhop_ti < %u; bhop_ti++) ", cnt);
                emit_place(g, &st->place); emit(g, ".a[bhop_ti] = (");
                emit_operand(g, &ops[0]); emit(g, ").a[bhop_ti] + (");
                emit_operand(g, &ops[1]); emit(g, ").a[bhop_ti];\n");
                break;
            }
            case KG_TILE_CAST_F32: {
                TypeId tt = repr(g, rv->type);
                uint32_t cnt = type_tile_rows(c, tt) * type_tile_cols(c, tt);
                emit(g, "    for (uint32_t bhop_ti = 0; bhop_ti < %u; bhop_ti++) ", cnt);
                emit_place(g, &st->place); emit(g, ".a[bhop_ti] = (float)((");
                emit_operand(g, &ops[0]); emit(g, ").a[bhop_ti]);\n");
                break;
            }
            case KG_TILE_EXP: {
                TypeId tt = repr(g, rv->type);
                uint32_t cnt = type_tile_rows(c, tt) * type_tile_cols(c, tt);
                emit(g, "    for (uint32_t bhop_ti = 0; bhop_ti < %u; bhop_ti++) ", cnt);
                emit_place(g, &st->place); emit(g, ".a[bhop_ti] = expf(("); emit_operand(g, &ops[0]); emit(g, ").a[bhop_ti]);\n");
                break;
            }
            case KG_TILE_MASK_CAUSAL: {
                TypeId tt = repr(g, rv->type);
                uint32_t m = type_tile_rows(c, tt), n = type_tile_cols(c, tt);
                emit(g, "    for (uint32_t bhop_tr = 0; bhop_tr < %u; bhop_tr++) for (uint32_t bhop_tc = 0; bhop_tc < %u; bhop_tc++) {\n", m, n);
                emit(g, "        size_t bhop_qr = ("); emit_operand(g, &ops[1]); emit(g, ") + bhop_tr;\n");
                emit(g, "        size_t bhop_kc = ("); emit_operand(g, &ops[2]); emit(g, ") + bhop_tc;\n");
                emit(g, "        if (bhop_kc > bhop_qr || bhop_tc >= ("); emit_operand(g, &ops[3]); emit(g, ")) ");
                emit_place(g, &st->place); emit(g, ".a[bhop_tr * %u + bhop_tc] = ", n); emit_operand(g, &ops[4]); emit(g, ";\n");
                emit(g, "        else "); emit_place(g, &st->place); emit(g, ".a[bhop_tr * %u + bhop_tc] = (", n);
                emit_operand(g, &ops[0]); emit(g, ").a[bhop_tr * %u + bhop_tc];\n    }\n", n);
                break;
            }
            case KG_TILE_CAST_F16: {
                TypeId tt = repr(g, rv->type);
                uint32_t cnt = type_tile_rows(c, tt) * type_tile_cols(c, tt);
                emit(g, "    for (uint32_t bhop_ti = 0; bhop_ti < %u; bhop_ti++) ", cnt);
                emit_place(g, &st->place); emit(g, ".a[bhop_ti] = bhop_f64_to_f16((double)(");
                emit_operand(g, &ops[0]); emit(g, ").a[bhop_ti]);\n");
                break;
            }
            default: break;
            }
            emit(g, "    }\n");
            return;
        }
        if (rv->op == KG_SUBGROUP_BARRIER)
            return;
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = ");
        if (rv->op == KG_SUBGROUP_PREFIX_COUNT || rv->op == KG_SG_LANE || rv->op == KG_SG_INDEX)
            emit(g, "0u");
        else if (rv->op == KG_SG_SIZE || rv->op == KG_WG_SUBGROUP_COUNT)
            emit(g, "1u");
        else if (rv->op == KG_WG_ID_X || rv->op == KG_WG_ID_Y || rv->op == KG_WG_ID_Z ||
                 rv->op == KG_WG_LOCAL_ID_X || rv->op == KG_WG_LOCAL_ID_Y || rv->op == KG_WG_LOCAL_ID_Z ||
                 rv->op == KG_WG_LOCAL_INDEX)
            emit(g, "(size_t)0");
        else if (rv->op == KG_WG_SIZE_X || rv->op == KG_WG_SIZE_Y || rv->op == KG_WG_SIZE_Z)
            emit(g, "(size_t)1");
        else if (rv->op == KG_SUBGROUP_COUNT) {
            emit(g, "(uint32_t)(");
            emit_operand(g, &ops[0]);
            emit(g, " != 0)");
        } else {
            emit_operand(g, &ops[0]);
        }
        emit(g, ";\n");
        return;
    }
    case KR_BINARY:
        emit_binary(g, st);
        return;
    case KR_UNARY:
        emit_unary(g, st);
        return;
    case KR_CAST:
        emit_cast(g, st);
        return;
    case KR_AGGREGATE:
        emit_aggregate(g, st);
        return;
    case KR_OPT_SOME:
        if (type_opt_niche(c, type_underlying(c, rv->type))) {
            emit(g, "    ");
            emit_place(g, &st->place);
            emit(g, " = ");
            emit_operand(g, op_at(g, rv->first_op, 0));
            emit(g, ";\n");
            return;
        }
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = (");
        emit_ctype(g, pt);
        emit(g, "){ true");
        if (repr(g, type_elem(c, repr(g, rv->type))) != TY_VOID) {
            emit(g, ", ");
            emit_operand(g, op_at(g, rv->first_op, 0));
        }
        emit(g, " };\n");
        return;
    case KR_OPT_NULL:
        if (!type_opt_niche(c, type_underlying(c, rv->type)) && !place_boxed(g, &st->place)) {
            /* Only the flag of an optional, as for a union
             * (DESIGN.md, "Union construction"): no zero fill of the
             * absent value. */
            emit(g, "    (");
            emit_place(g, &st->place);
            emit(g, ").has = false;\n");
            return;
        }
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = (");
        emit_ctype(g, pt);
        emit(g, "){ 0 };\n");
        return;
    case KR_OPT_IS_SOME: {
        const KirOperand *o = op_at(g, rv->first_op, 0);
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = (");
        emit_operand(g, o);
        if (type_opt_niche(c, type_underlying(c, o->type))) {
            TypeId r = repr(g, o->type);
            emit(g, type_shared_indirect(c, r) ? (type_kind(c, type_elem(c, r)) == TY_DYN ? ").data != 0;\n"
                                                                                         : ").fn != 0;\n")
                                             : ") != 0;\n");
            return;
        }
        emit(g, ").has;\n");
        return;
    }
    case KR_ERR_OK: case KR_ERR_FAIL: {
        /* A union is built member by member: the active member (unless
         * a void value), `err` and `trace`, and none of the inactive
         * member, which an aggregate initializer would zero fill
         * (DESIGN.md, "Union construction"; its bits are unspecified,
         * spec 13.1). The active
         * member is stored first, so its operand may still project the
         * destination's metadata. A boxed destination must retain its
         * single aggregate store: emitting that place again could
         * allocate another box. */
        bool fail = rv->kind == KR_ERR_FAIL;
        bool members = !place_boxed(g, &st->place);
        if (fail && err_boxed(g, pt)) {
            /* The error goes out of line (5.6): the block of the error
             * it was taken from, passed on whole, or a new one. */
            const KirOperand *a = op_at(g, rv->first_op, 0);
            bool pass = box_passed(g, st) == a;
            if (!pass) {
                emit(g, "    {\n        ");
                emit_held_ctype(g, a->type);
                emit(g, " bhop_e = ");
                emit_operand(g, a);
                emit(g, ";\n    ");
            }
            emit(g, "    ");
            if (members) {
                emit(g, "(");
                emit_place(g, &st->place);
                emit(g, ").error = ");
            } else {
                emit_place(g, &st->place);
                emit(g, " = (");
                emit_ctype(g, pt);
                emit(g, "){ .err = true, .error = ");
            }
            if (pass)
                emit_box_slot(g, &a->place);
            else
                emit_errbox_new(g, a->type, "&bhop_e");
            emit(g, members ? ";\n" : " };\n");
            if (!pass)
                emit(g, "    }\n");
            if (!members)
                return;
        } else if (members) {
            if (rv->nops) {
                emit(g, "    (");
                emit_place(g, &st->place);
                emit(g, fail ? ").error = " : ").value = ");
                emit_operand(g, op_at(g, rv->first_op, 0));
                emit(g, ";\n");
            }
        } else {
            emit(g, "    ");
            emit_place(g, &st->place);
            emit(g, " = (");
            emit_ctype(g, pt);
            emit(g, "){ .err = %s", fail ? "true" : "false");
            if (rv->nops) {
                emit(g, fail ? ", .error = " : ", .value = ");
                emit_operand(g, op_at(g, rv->first_op, 0));
            }
            emit(g, " };\n");
            return;
        }
        emit(g, "    (");
        emit_place(g, &st->place);
        emit(g, ").err = %s;\n    (", fail ? "true" : "false");
        emit_place(g, &st->place);
        emit(g, ").trace = 0;\n");
        return;
    }
    case KR_ERR_IS_ERR:
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = (");
        emit_operand(g, op_at(g, rv->first_op, 0));
        emit(g, ").err;\n");
        return;
    case KR_TO_ERROR: {
        const KirOperand *a = op_at(g, rv->first_op, 0);
        if (box_passed(g, st) == a) {
            /* An error held out of line, whose block becomes the
             * Error's heap copy (5.6). */
            emit(g, "    ");
            emit_place(g, &st->place);
            emit(g, " = bhop_errbox_error(");
            emit_box_slot(g, &a->place);
            emit(g, ", %s);\n", fmt_ref(g, rv->aux));
        } else if (rv->aux) {
            /* A heap copy of the value, printed by its formatter. */
            emit(g, "    {\n        ");
            emit_ctype(g, a->type);
            emit(g, " bhop_e = ");
            emit_operand(g, a);
            emit(g, ";\n        ");
            emit_place(g, &st->place);
            emit(g, " = bhop_error_new(&bhop_e, sizeof bhop_e, _Alignof(");
            emit_ctype(g, a->type);
            if (rv->op)
                emit(g, "), %s, %s, %s", fmt_ref(g, rv->aux), glue_ref(g, CK_DROPV, rv->op),
                     glue_ref(g, CK_FREEV, rv->op));
            else
                emit(g, "), %s, NULL, NULL", fmt_ref(g, rv->aux));
            emit(g, ", UINT64_C(%" PRIu64 "));\n    }\n", cn_error_tid(c, a->type));
        } else {
            emit(g, "    ");
            emit_place(g, &st->place);
            emit(g, " = ");
            emit_to_error(g, a->type, a, NULL);
            emit(g, ";\n");
        }
        if (rv->nops == 2) {
            /* Whether it is a cancellation error (lower.c, cancel_flag). */
            emit(g, "    (");
            emit_place(g, &st->place);
            emit(g, ").cancel = ");
            emit_operand(g, op_at(g, rv->first_op, 1));
            emit(g, ";\n");
        }
        return;
    }
    case KR_LEN: {
        const KirOperand *a = op_at(g, rv->first_op, 0);
        emit(g, "    ");
        emit_place(g, &st->place);
        if (type_kind(c, repr(g, a->type)) == TY_ARRAY) {
            emit(g, " = UINT64_C(%" PRIu64 ");\n", type_get(c, repr(g, a->type))->n);
        } else {
            emit(g, " = (");
            emit_operand(g, a);
            emit(g, ").len;\n");
        }
        return;
    }
    case KR_REF:
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = &");
        if (rv->flags & KRF_MUT)
            g->cow = &rv->place;
        emit_place(g, &rv->place);
        g->cow = NULL;
        emit(g, ";\n");
        return;
    case KR_DISCRIMINANT:
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = ");
        emit_place(g, &rv->place);
        emit(g, ".tag;\n");
        return;
    case KR_CALL: {
        if (rv->flags & KRF_SPAWN) {
            if (!(rv->op & SPF_LEND))
                emit_spawn(g, st);
            return;
        }
        const KirOperand *f = op_at(g, rv->first_op, 0);
        if (f->kind == KO_FN && (decl_get(c, f->decl)->attrs & DA_EXTERN)) {
            emit_c_call(g, st, void_dest);
            return;
        }
        bool direct = f->kind == KO_FN;
        if (!direct && type_is_block(c, repr(g, f->type))) {
            /* A block that gave `false` is stopped: its exit code, the
             * first field of its environment, is set (5.15). */
            emit(g, "    if (*(uint32_t *)");
            emit_operand(g, f);
            emit(g, ".env) ");
            emit_panic(g, "block-stopped", "a block was called again after it stopped", st->span);
            emit(g, "\n");
        }
        /* A large result comes through a pointer passed first (ret_byptr). */
        FnSig fs;
        bool have_sig = direct && fn_sig(g, f->inst, &fs);
        bool out = have_sig && fs.ret_ptr, tmp = false;
        if (out) {
            emit_out_open(g, st, fs.ret, void_dest, &tmp);
        } else {
            emit(g, "    ");
            if (!void_dest) {
                emit_place(g, &st->place);
                emit(g, " = ");
            }
        }
        if (!direct && type_kind(c, repr(g, f->type)) == TY_EXTFN) {
            /* A C function pointer (13.2), called with C's convention. */
            TypeId ft = repr(g, f->type);
            uint32_t np = type_fn_param_count(c, ft);
            emit(g, "((");
            emit_ctype(g, type_fn_ret(c, ft));
            emit(g, " (*)(");
            for (uint32_t i = 0; i < np; i++) {
                emit(g, i ? ", " : "");
                emit_ctype(g, type_fn_param(c, ft, i));
            }
            emit(g, "%s))", np ? "" : "void");
            emit_operand(g, f);
            emit(g, ")(");
            for (uint32_t i = 1; i < rv->nops; i++) {
                emit(g, i > 1 ? ", " : "");
                emit_operand(g, op_at(g, rv->first_op, i));
            }
            emit(g, ");\n");
            return;
        }
        if (direct) {
            emit_operand(g, f);
            emit(g, "(");
            if (out)
                emit_out_arg(g, st, tmp);
        } else if (rv->flags & KRF_BOUND) {
            /* Through a closure parameter of a kernel specialization: the
             * bound closure's code, called by name (DESIGN.md 7.11). */
            const KirInstance *bi = &g->kp->instances.items[rv->aux];
            emit(g, "%s(", bi->kind == KI_CLOSURE ? fn_ref(g, rv->aux) : tramp_ref(g, rv->aux));
            emit_operand(g, f);
            emit(g, ".env");
        } else {
            /* Through a function value: its code takes the environment
             * first. */
            emit(g, "((");
            emit_fn_ptr_type(g, f->type);
            emit(g, ")");
            emit_operand(g, f);
            emit(g, ".fn)(");
            emit_operand(g, f);
            emit(g, ".env");
        }
        const uint8_t *modes = direct ? call_modes(g, f) : NULL;
        for (uint32_t i = 1; i < rv->nops; i++) {
            if (i > 1 || !direct || out)
                emit(g, ", ");
            if (modes ? modes[i - 1] == SIG_BYPTR
                      : !direct && i - 1 < type_fn_param_count(c, f->type) && fnv_mode(g, f->type, i - 1) == SIG_BYPTR)
                emit_byptr_arg(g, op_at(g, rv->first_op, i));
            else
                emit_operand(g, op_at(g, rv->first_op, i));
        }
        if (have_sig && fs.track)
            emit_track_arg(g, rv->nops > 1 || out, &st->span);
        emit(g, ");");
        emit_out_close(g, st, void_dest, tmp);
        return;
    }
    case KR_FN_VALUE: {
        const KirOperand *f = op_at(g, rv->first_op, 0);
        emit(g, "    ");
        emit_place(g, &st->place);
        if (type_kind(c, repr(g, rv->type)) == TY_EXTFN) {
            /* An `@export` function as a C function pointer: its entry
             * point, which its piece declares (13.5). */
            fn_ref(g, f->inst);
            emit(g, " = (void *)&%s;\n", export_sym(g, exported(g, f->inst)));
            return;
        }
        if (rv->nops == 1) {
            /* A named function, or a literal that captures nothing: no
             * environment, so a `shared fn` of it is static
             * (5.11, CL5). */
            bool lit = g->kp->instances.items[f->inst].kind == KI_CLOSURE;
            if (lit)
                emit(g, " = (bhop_fn){ (void (*)(void))%s, 0 };\n", fn_ref(g, f->inst));
            else
                emit(g, " = (bhop_fn){ BHOP_TRAMP_ADDR(%s), 0 };\n", tramp_ref(g, f->inst));
        } else {
            emit(g, " = (bhop_fn){ (void (*)(void))%s, (void *)", fn_ref(g, f->inst));
            emit_operand(g, op_at(g, rv->first_op, 1));
            emit(g, " };\n");
        }
        return;
    }
    case KR_SLICE: {
        /* ops: low, high (both present). */
        const KirOperand *lo = op_at(g, rv->first_op, 0), *hi = op_at(g, rv->first_op, 1);
        TypeId bt = repr(g, rv->place.type);
        bool arr = type_kind(c, bt) == TY_ARRAY;
        emit(g, "    if ((uint64_t)(");
        emit_operand(g, lo);
        emit(g, ") > (uint64_t)(");
        emit_operand(g, hi);
        emit(g, ") || (uint64_t)(");
        emit_operand(g, hi);
        if (arr) {
            emit(g, ") > UINT64_C(%" PRIu64 ")", type_get(c, bt)->n);
        } else {
            emit(g, ") > (uint64_t)(");
            emit_place(g, &rv->place);
            emit(g, ".len)");
        }
        emit_check(g, st->span, "index-out-of-bounds", "slice bounds out of range");
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = (");
        emit_ctype(g, pt);
        emit(g, "){ ");
        emit_place(g, &rv->place);
        emit(g, arr ? ".a + " : ".ptr + ");
        emit_operand(g, lo);
        emit(g, ", ");
        emit_operand(g, hi);
        emit(g, " - ");
        emit_operand(g, lo);
        emit(g, " };\n");
        return;
    }
    case KR_RANGE:
        unsupported(g, "range values");
        return;
    case KR_VIEW:
        emit_view(g, st);
        return;
    case KR_BUF: {
        const KirOperand *o0 = op_at(g, rv->first_op, 0);
        if (rv->op == KB_TO_ARRAY) {
            /* One length compare, then a copy of the bytes (5.7). */
            uint64_t n = type_get(c, repr(g, type_elem(c, repr(g, rv->type))))->n;
            emit(g, "    if ((");
            emit_operand(g, o0);
            emit(g, ").len == %" PRIu64 "u) {\n        (", n);
            emit_place(g, &st->place);
            emit(g, ").has = true;\n");
            if (n) {
                emit(g, "        __builtin_memcpy(&(");
                emit_place(g, &st->place);
                emit(g, ").value, (");
                emit_operand(g, o0);
                emit(g, ").ptr, sizeof (");
                emit_place(g, &st->place);
                emit(g, ").value);\n");
            }
            emit(g, "    } else {\n        (");
            emit_place(g, &st->place);
            emit(g, ").has = false;\n    }\n");
            return;
        }
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = ");
        switch ((KirBufOp)rv->op) {
        case KB_REALLOC: {
            TypeId et = type_elem(c, repr(g, rv->type));
            emit(g, "(");
            emit_ctype(g, et);
            emit(g, " *)bhop_buf_realloc(");
            emit_operand(g, o0);
            emit(g, ", ");
            emit_operand(g, op_at(g, rv->first_op, 1));
            emit(g, ", ");
            emit_operand(g, op_at(g, rv->first_op, 2));
            emit(g, ", sizeof(");
            emit_ctype(g, et);
            emit(g, "), _Alignof(");
            emit_ctype(g, et);
            emit(g, "));\n");
            return;
        }
        case KB_SLICE:
            emit(g, "(");
            emit_ctype(g, pt);
            emit(g, "){ ");
            emit_operand(g, o0);
            emit(g, ", ");
            emit_operand(g, op_at(g, rv->first_op, 1));
            emit(g, " };\n");
            return;
        case KB_RAW_SLICE: {
            /* The pointer, unless it is null with a length, or length is negative (13.1). */
            const KirOperand *p = op_at(g, rv->first_op, 1), *n = op_at(g, rv->first_op, 2);
            emit(g, "(");
            emit_ctype(g, pt);
            emit(g, "){ (int64_t)(");
            emit_operand(g, n);
            emit(g, ") < 0 ? (bhop_panic(\"invalid-argument\", \"negative slice length\", ");
            emit_loc(g, st->span);
            emit(g, "), (void *)0) : ((");
            emit_operand(g, p);
            emit(g, ") || !(");
            emit_operand(g, n);
            emit(g, ") ? (void *)(");
            emit_operand(g, p);
            emit(g, ") : (bhop_panic(\"invalid-argument\", \"a null pointer with a nonzero length\", ");
            emit_loc(g, st->span);
            emit(g, "), (void *)0)), (uint64_t)(");
            emit_operand(g, n);
            emit(g, ") };\n");
            return;
        }
        case KB_ADDR:
            emit(g, "(uintptr_t)(");
            emit_operand(g, o0);
            emit(g, ");\n");
            return;
        case KB_STR_BYTES:
            emit(g, "(");
            emit_ctype(g, pt);
            emit(g, "){ (uint8_t *)(");
            emit_operand(g, o0);
            emit(g, ").ptr, (");
            emit_operand(g, o0);
            emit(g, ").len };\n");
            return;
        case KB_SCALAR_AT: case KB_SCALAR_OFFSET:
            emit(g, rv->op == KB_SCALAR_AT ? "bhop_scalar_at(" : "bhop_scalar_offset(");
            emit_operand(g, o0);
            emit(g, ", ");
            emit_operand(g, op_at(g, rv->first_op, 1));
            emit(g, ", ");
            emit_loc(g, st->span);
            emit(g, ");\n");
            return;
        case KB_STR_PART:
            emit(g, "bhop_str_part(");
            emit_operand(g, o0);
            emit(g, ", (");
            emit_operand(g, op_at(g, rv->first_op, 1));
            emit(g, ").ptr, (");
            emit_operand(g, op_at(g, rv->first_op, 1));
            emit(g, ").len, ");
            emit_loc(g, st->span);
            emit(g, ");\n");
            return;
        case KB_STR_TAKE_BYTES:
            emit(g, "bhop_str_take_bytes(");
            emit_operand(g, o0);
            emit(g, ", ");
            emit_operand(g, op_at(g, rv->first_op, 1));
            emit(g, ", ");
            emit_operand(g, op_at(g, rv->first_op, 2));
            emit(g, ");\n");
            return;
        case KB_STR_FROM_BYTES:
            emit(g, "bhop_str_from_bytes((");
            emit_operand(g, o0);
            emit(g, ").ptr, (");
            emit_operand(g, o0);
            emit(g, ").len);\n");
            return;
        case KB_STR_CONCAT:
            emit(g, "bhop_str_concat((const bhop_str[]){ ");
            for (uint32_t i = 0; i < rv->nops; i++) {
                if (i) emit(g, ", ");
                emit_operand(g, op_at(g, rv->first_op, i));
            }
            emit(g, " }, %uULL);\n", rv->nops);
            return;
        case KB_FMT_STR: {
            const KirOperand *o1 = op_at(g, rv->first_op, 1);
            emit(g, "bhop_format_str(");
            emit_operand(g, o0);
            emit(g, ", (");
            emit_operand(g, o1);
            emit(g, ").ptr, (");
            emit_operand(g, o1);
            emit(g, ").len);\n");
            return;
        }
        case KB_TO_ARRAY:
            return;             /* above */
        }
        return;
    }
    case KR_DYN:
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = (bhop_dyn){ (void *)&");
        emit_place(g, &rv->place);
        emit(g, ", %s };\n", vt_ref(g, rv->aux));
        return;
    case KR_DYN_UPCAST: {
        const KirOperand *o = op_at(g, rv->first_op, 0);
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = (bhop_dyn){ (");
        emit_operand(g, o);
        emit(g, ").data, ");
        emit_vt_of(g, o, rv->aux);
        emit(g, " };\n");
        return;
    }
    case KR_LANES: {
        if (rv->op == KL_VOLATILE_LOAD) {
            const KirOperand *ptr = op_at(g, rv->first_op, 0);
            emit(g, "    ");
            emit_place(g, &st->place);
            emit(g, " = *(volatile ");
            emit_ctype(g, rv->type);
            emit(g, " *)(");
            emit_operand(g, ptr);
            emit(g, ");\n");
            return;
        }
        if (rv->op == KL_VOLATILE_STORE) {
            const KirOperand *ptr = op_at(g, rv->first_op, 0);
            const KirOperand *val = op_at(g, rv->first_op, 1);
            emit(g, "    *(volatile ");
            emit_ctype(g, val->type);
            emit(g, " *)(");
            emit_operand(g, ptr);
            emit(g, ") = ");
            emit_operand(g, val);
            emit(g, ";\n");
            return;
        }
        if (rv->op == KL_LOAD) {
            const KirOperand *sl = op_at(g, rv->first_op, 0);
            const KirOperand *idx = op_at(g, rv->first_op, 1);
            TypeId vu = type_underlying(g->c, rv->type);
            TypeId lt = type_elem(g->c, vu);
            uint64_t nl = type_get(g->c, vu)->n;
            emit(g, "    memcpy(&");
            emit_place(g, &st->place);
            emit(g, ", (");
            emit_operand(g, sl);
            emit(g, ").ptr + (");
            emit_operand(g, idx);
            emit(g, "), %llu * sizeof(", (unsigned long long)nl);
            emit_ctype(g, lt);
            emit(g, "));\n");
            return;
        }
        if (rv->op == KL_STORE) {
            const KirOperand *sl = op_at(g, rv->first_op, 0);
            const KirOperand *idx = op_at(g, rv->first_op, 1);
            const KirOperand *val = op_at(g, rv->first_op, 2);
            TypeId vu = type_underlying(g->c, rv->type);
            TypeId lt = type_elem(g->c, vu);
            uint64_t nl = type_get(g->c, vu)->n;
            emit(g, "    memcpy((");
            emit_operand(g, sl);
            emit(g, ").ptr + (");
            emit_operand(g, idx);
            emit(g, "), &");
            emit_operand(g, val);
            emit(g, ", %llu * sizeof(", (unsigned long long)nl);
            emit_ctype(g, lt);
            emit(g, "));\n");
            return;
        }
        if (rv->op == KL_ZIP_LO || rv->op == KL_ZIP_HI) {
            const KirOperand *va = op_at(g, rv->first_op, 0);
            const KirOperand *vb = op_at(g, rv->first_op, 1);
            TypeId vu = type_underlying(g->c, rv->type);
            uint64_t nl = type_get(g->c, vu)->n;
            uint64_t half = nl / 2;
            uint64_t base = rv->op == KL_ZIP_HI ? half : 0;
            emit(g, "    ");
            emit_place(g, &st->place);
            emit(g, " = (");
            emit_ctype(g, rv->type);
            emit(g, "){ .a = { ");
            for (uint64_t li = 0; li < half; li++) {
                if (li) emit(g, ", ");
                emit(g, "(");
                emit_operand(g, va);
                emit(g, ").a[%llu], (", (unsigned long long)(base + li));
                emit_operand(g, vb);
                emit(g, ").a[%llu]", (unsigned long long)(base + li));
            }
            emit(g, " } };\n");
            return;
        }
        if (rv->op == KL_SQRT || rv->op == KL_ABS || rv->op == KL_FLOOR) {
            const KirOperand *va = op_at(g, rv->first_op, 0);
            TypeId vu = type_underlying(g->c, rv->type);
            TypeId lt = type_underlying(g->c, type_elem(g->c, vu));
            uint64_t nl = type_get(g->c, vu)->n;
            const char *fn = rv->op == KL_SQRT ? (lt == TY_F32 ? "sqrtf" : "sqrt")
                           : rv->op == KL_ABS  ? (lt == TY_F32 ? "fabsf" : "fabs")
                                               : (lt == TY_F32 ? "floorf" : "floor");
            emit(g, "    ");
            emit_place(g, &st->place);
            emit(g, " = (");
            emit_ctype(g, rv->type);
            emit(g, "){ .a = { ");
            for (uint64_t li = 0; li < nl; li++) {
                if (li) emit(g, ", ");
                emit(g, "%s((", fn);
                emit_operand(g, va);
                emit(g, ").a[%llu])", (unsigned long long)li);
            }
            emit(g, " } };\n");
            return;
        }
        if (rv->op == KL_MIN || rv->op == KL_MAX) {
            const KirOperand *va = op_at(g, rv->first_op, 0);
            const KirOperand *vb = op_at(g, rv->first_op, 1);
            TypeId vu = type_underlying(g->c, rv->type);
            TypeId lt = type_underlying(g->c, type_elem(g->c, vu));
            uint64_t nl = type_get(g->c, vu)->n;
            const char *fn = rv->op == KL_MIN ? (lt == TY_F32 ? "fminf" : "fmin")
                                              : (lt == TY_F32 ? "fmaxf" : "fmax");
            emit(g, "    ");
            emit_place(g, &st->place);
            emit(g, " = (");
            emit_ctype(g, rv->type);
            emit(g, "){ .a = { ");
            for (uint64_t li = 0; li < nl; li++) {
                if (li) emit(g, ", ");
                emit(g, "%s((", fn);
                emit_operand(g, va);
                emit(g, ").a[%llu], (", (unsigned long long)li);
                emit_operand(g, vb);
                emit(g, ").a[%llu])", (unsigned long long)li);
            }
            emit(g, " } };\n");
            return;
        }
        const KirOperand *m = op_at(g, rv->first_op, 0);
        if (rv->op == KL_BLEND) {
            lanes_open(g, rv->type);
            emit(g, "    ");
            emit_dest(g, &st->place);
            emit(g, " = ");
            emit_operand(g, m);
            emit(g, " ? ");
            emit_operand(g, op_at(g, rv->first_op, 1));
            emit(g, " : ");
            emit_operand(g, op_at(g, rv->first_op, 2));
            emit(g, ";\n");
            lanes_close(g);
            return;
        }
        uint64_t mlanes = type_get(g->c, type_underlying(g->c, m->type))->n;
        if (rv->op == KL_BITMASK) {
            emit(g, "    ");
            emit_place(g, &st->place);
            if (mlanes == 16) {
                emit(g, " = bhop_bitmask16((");
                emit_operand(g, m);
                emit(g, ").a);\n");
            } else if (mlanes == 32) {
                emit(g, " = bhop_bitmask32((");
                emit_operand(g, m);
                emit(g, ").a);\n");
            } else {
                emit(g, " = bhop_bitmask_n((");
                emit_operand(g, m);
                emit(g, ").a, %" PRIu64 ");\n", mlanes);
            }
            return;
        }
        bool all = rv->op == KL_ALL;
        if (mlanes == 16 || mlanes == 32) {
            emit(g, "    ");
            emit_place(g, &st->place);
            emit(g, " = bhop_%s%" PRIu64 "((", all ? "all" : "any", mlanes);
            emit_operand(g, m);
            emit(g, ").a);\n");
            return;
        }
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = %s;\n", all ? "true" : "false");
        lanes_open(g, m->type);
        emit(g, "    if (%s", all ? "!" : "");
        emit_operand(g, m);
        emit(g, ") ");
        emit_place(g, &st->place);
        emit(g, " = %s;\n", all ? "false" : "true");
        lanes_close(g);
        return;
    }
    case KR_DYN_SLICE: {
        const KirOperand *o = op_at(g, rv->first_op, 0);
        emit(g, "    {\n        bhop_dyn *bhop_d = __builtin_alloca(sizeof(bhop_dyn) * ((");
        emit_operand(g, o);
        emit(g, ").len + 1));\n        uint64_t bhop_k;\n        for (bhop_k = 0; bhop_k < (");
        emit_operand(g, o);
        emit(g, ").len; bhop_k++)\n            bhop_d[bhop_k] = (bhop_dyn){ (");
        emit_operand(g, o);
        emit(g, ").ptr[bhop_k].data, ");
        if (rv->aux && rv->aux < g->kp->vtnodes.len) {
            emit(g, "%s((", vtp_ref(g, rv->aux));
            emit_operand(g, o);
            emit(g, ").ptr[bhop_k].vt)");
        } else {
            emit(g, "(");
            emit_operand(g, o);
            emit(g, ").ptr[bhop_k].vt");
        }
        emit(g, " };\n        ");
        emit_place(g, &st->place);
        emit(g, " = (");
        emit_ctype(g, pt);
        emit(g, "){ bhop_d, (");
        emit_operand(g, o);
        emit(g, ").len };\n    }\n");
        return;
    }
    case KR_DYN_CALL: {
        /* The slot's function takes the value's pointer first (bhop_rt.h). */
        const KirOperand *o = op_at(g, rv->first_op, 0);
        const uint32_t *path = g->kp->paths.items + rv->aux;     /* [node, slot] */
        /* A large result comes through a pointer passed first (gen_thunk). */
        bool out = ret_big(g, rv->type), tmp = false;
        if (out) {
            emit_out_open(g, st, rv->type, void_dest, &tmp);
        } else {
            emit(g, "    ");
            if (!void_dest) {
                emit_place(g, &st->place);
                emit(g, " = ");
            }
        }
        emit(g, "((");
        if (out) {
            emit(g, "void (*)(");
            emit_ctype(g, rv->type);
            emit(g, " *, void *");
        } else {
            emit_ctype(g, rv->type);
            emit(g, " (*)(void *");
        }
        for (uint32_t i = 1; i < rv->nops; i++) {
            emit(g, ", ");
            emit_ctype(g, op_at(g, rv->first_op, i)->type);
        }
        emit(g, "))");
        emit_vt_of(g, o, path[0]);
        emit(g, "[%u].fn)(", path[1]);
        if (out) {
            emit_out_arg(g, st, tmp);
            emit(g, ", ");
        }
        emit(g, "(");
        emit_operand(g, o);
        emit(g, ").data");
        for (uint32_t i = 1; i < rv->nops; i++) {
            emit(g, ", ");
            emit_operand(g, op_at(g, rv->first_op, i));
        }
        emit(g, ");");
        emit_out_close(g, st, void_dest, tmp);
        return;
    }
    }
}

static const char *once_ref(Cgen *g, DeclId d);


static void emit_kprint_bytes(Cgen *g, const char *lit)
{
    emit(g, "        bhop_kbuf_bytes(&kb, \"%s\", %u);\n", lit, (unsigned)strlen(lit));
}

/* Appends the value of o + path, of type t, to the kprint buffer kb
 * (std.md 5): scalars through the runtime, and arrays, vectors (their N
 * lanes) and matrices (their columns) as `[a, b]`. Recursion follows the
 * type, bounded by the type depth guard; path holds at most 6 subscripts
 * (path has room for them); deeper ones are reported as not implemented. */
static void emit_kprint_value(Cgen *g, const KirOperand *o, TypeId t, char *path, int depth)
{
    Compiler *c = g->c;
    t = repr(g, t);
    const char *fn = NULL;
    switch (t) {
    case TY_I8: case TY_I16: case TY_I32: case TY_I64: case TY_ISIZE: fn = "i64"; break;
    case TY_U8: case TY_U16: case TY_U32: case TY_U64: case TY_USIZE: fn = "u64"; break;
    case TY_I128: fn = "i128"; break;
    case TY_U128: fn = "u128"; break;
    case TY_BOOL: fn = "bool"; break;
    case TY_CHAR: fn = "char"; break;
    case TY_F16: fn = "f16"; break;
    case TY_BF16: fn = "bf16"; break;
    case TY_F32: fn = "f32"; break;
    case TY_F64: fn = "f64"; break;
    case TY_STR: fn = "str"; break;
    default: break;
    }
    if (fn) {
        emit(g, "        bhop_kbuf_%s(&kb, ", fn);
        emit_operand(g, o);
        emit(g, "%s);\n", path);
        return;
    }
    if (t == TY_ANYERROR) {
        emit(g, "        bhop_kbuf_arg(&kb, &");
        emit_operand(g, o);
        emit(g, "%s);\n", path);
        return;
    }
    TypeKind k = type_kind(c, t);
    if (k == TY_COMPLEX) {
        TypeId e = repr(g, type_elem(c, t));
        emit(g, "        bhop_kbuf_complex(&kb, ");
        for (int part = 0; part < 2; part++) {
            if (part)
                emit(g, ", ");
            if (is_half(e))
                emit(g, "bhop_%s_to_f64(", half_name(e));
            emit_operand(g, o);
            emit(g, "%s.a[%d]%s", path, part, is_half(e) ? ")" : "");
        }
        emit(g, ", BHOP_%s);\n", e == TY_F16 ? "F16" : e == TY_BF16 ? "BF16" : e == TY_F32 ? "F32" : "F64");
        return;
    }
    if ((k != TY_ARRAY && k != TY_VECTOR && k != TY_MATRIX) || depth >= 6) {
        unsupported(g, "kprint of this type");
        return;
    }
    uint64_t n = k == TY_MATRIX ? type_get(c, t)->n >> 8 : type_get(c, t)->n;
    TypeId et = k == TY_MATRIX ? type_vector(c, type_elem(c, t), (uint32_t)(type_get(c, t)->n & 0xFF))
                               : type_elem(c, t);
    size_t len = strlen(path);
    emit_kprint_bytes(g, "[");
    if (n > 16 && k == TY_ARRAY) {
        /* A loop, for long arrays. */
        emit(g, "        { uint64_t bhop_p%d;\n        for (bhop_p%d = 0; bhop_p%d < %" PRIu64 "; bhop_p%d++) {\n",
             depth, depth, depth, n, depth);
        emit(g, "        if (bhop_p%d) bhop_kbuf_bytes(&kb, \", \", 2);\n", depth);
        snprintf(path + len, 128 - len, ".a[bhop_p%d]", depth);
        emit_kprint_value(g, o, et, path, depth + 1);
        emit(g, "        }}\n");
    } else {
        for (uint64_t i = 0; i < n; i++) {
            if (i)
                emit_kprint_bytes(g, ", ");
            snprintf(path + len, 128 - len, ".a[%u]", (unsigned)i);
            emit_kprint_value(g, o, et, path, depth + 1);
        }
    }
    path[len] = 0;
    emit_kprint_bytes(g, "]");
}

static void emit_kprint(Cgen *g, const KirStmt *st)
{
    Compiler *c = g->c;
    const char *f = sym_text(&c->names, st->format);
    uint32_t n = sym_len(&c->names, st->format);
    emit(g, "    {\n        bhop_kbuf kb;\n        bhop_kbuf_init(&kb);\n");
    uint32_t arg = 0, start = 0;
    Vec(char) lit = { 0 };
    for (uint32_t i = 0; i <= n; i++) {
        bool placeholder = i + 1 < n && f[i] == '{' && f[i + 1] == '}';
        if (i == n || placeholder) {
            if (lit.len) {
                emit(g, "        bhop_kbuf_bytes(&kb, ");
                emit_c_string(g, lit.items, lit.len);
                emit(g, ", %u);\n", lit.len);
                lit.len = 0;
            }
            if (i == n)
                break;
            if (arg < st->nops) {
                char path[128] = "";
                const KirOperand *o = op_at(g, st->first_op, arg++);
                emit_kprint_value(g, o, o->type, path, 0);
            }
            i++;
            start = i + 1;
            continue;
        }
        if ((f[i] == '{' || f[i] == '}') && i + 1 < n && f[i + 1] == f[i])
            i++;
        vec_push(&c->arena, &lit, f[i]);
    }
    (void)start;
    emit(g, "        bhop_kbuf_flush(&kb);\n    }\n");
}

/* Whether st is a lane-wise operation, which loops over lanes. */
static bool lane_stmt(Cgen *g, const KirStmt *st)
{
    const KirRvalue *rv = &st->rv;
    if (st->kind != KS_ASSIGN || !g->hoist)
        return false;
    if (rv->kind != KR_BINARY && rv->kind != KR_UNARY && rv->kind != KR_CAST && rv->kind != KR_LANES)
        return false;
    if (rv->kind == KR_LANES && (rv->op == KL_LOAD || rv->op == KL_STORE
                                 || rv->op == KL_VOLATILE_LOAD || rv->op == KL_VOLATILE_STORE))
        return false;
    TypeId pt = repr(g, st->place.type);
    if (pt == TY_VOID || pt == TY_NEVER)
        return false;
    if (lanewise(g, rv->type))
        return true;
    for (uint32_t i = 0; i < rv->nops; i++)
        if (lanewise(g, op_at(g, rv->first_op, i)->type))
            return true;
    return false;
}

/* Whether operand i of a lane helper's statement is a parameter of it:
 * a place, or a constant of an aggregate C type. Other constants are
 * written into the helper. */
static bool helper_param(Cgen *g, const KirOperand *o)
{
    return o->kind == KO_COPY || o->kind == KO_MOVE || hoisted_const(g, o);
}

/* The static helper function `<prefix><hash of text>`, whose text is its
 * parameter list and body: named after its text, so equal helpers are
 * one, and needed by the current piece. */
static const char *bop_word(uint8_t op);
static const char *inst_sym(Cgen *g, InstId inst);
static const char *helper_sym(Cgen *g, const char *role);

/* The helper's symbol is `<desc>#<hash>` (DESIGN.md 6.1): what it does
 * and to which types, made unique by the hash of its text. */
const char *helper_named(Cgen *g, const char *prefix, const char *text, size_t len, const char *desc,
                                const char *part)
{
    Compiler *c = g->c;
    Hasher hh;
    hasher_init(&hh, 89);
    hasher_str(&hh, text, len);
    Hash h = hasher_done(&hh);
    const char *name = readable_name(g, prefix, h, part);
    uint32_t idx = find_piece(g, name);
    if (!idx) {
        idx = add_piece(g, name, CK_HELPER, 0, 0, false, (Hash){ 0, 0 });
        g->define.items[idx] = 0;       /* written here, not by gen_piece */
        CgPiece *p = &g->rec->pieces.items[idx];
        const char *sym = sym_of_desc(g, desc, h);
        size_t n = 2 * strlen(name) + len + strlen(sym) + 48;
        char *proto = arena_alloc(&c->arena, n), *code = arena_alloc(&c->arena, n);
        const char *brace = strstr(text, "\n{\n");
        size_t sig = brace ? (size_t)(brace - text) : len;
        const char *qual = c->opt_debug ? "static void" : "static inline void";
        snprintf(proto, n, "%s %s%.*s%c=%s \"%s\"%c;\n", qual, name, (int)sig, text, DM_MARK, name, sym, DM_MARK_END);
        snprintf(code, n, "\n%s %s%s", qual, name, text);
        p->sec[CG_PROTO] = proto;
        p->sec[CG_CODE] = code;
    } else {
        idx--;
    }
    need(g, idx, false);
    return name;
}

/* A lane-wise operation, as a call of a helper function that loops over
 * the lanes, made once per distinct text: gcc's cost of finding the loops
 * of a function grows with their number squared (DESIGN.md 6). The
 * helper takes pointers to the destination and the operands, and the
 * location to report a trap at. */
static void emit_lane_call(Cgen *g, const KirStmt *st)
{
    const KirRvalue *rv = &st->rv;
    FILE *saved = g->out;
    char *text = NULL;
    size_t len = 0;
    g->out = platform_capture_open(&text, &len);
    if (!g->out) {
        g->out = saved;
        unsupported(g, "a lane-wise operation (out of memory)");
        return;
    }
    emit(g, "(");
    emit_ctype(g, st->place.type);
    emit(g, " *bhop_hd");
    for (uint32_t i = 0; i < rv->nops; i++) {
        const KirOperand *o = op_at(g, rv->first_op, i);
        if (!helper_param(g, o))
            continue;
        emit(g, ", const ");
        emit_ctype(g, o->type);
        emit(g, " *bhop_ha%u", i);
    }
    emit(g, ", const char *bhop_hf, uint32_t bhop_hl, uint32_t bhop_hc)\n{\n");
    g->helper = st;
    emit_assign(g, st);
    g->helper = NULL;
    emit(g, "}\n");
    cg_finish_capture(g->out, &text, &len);
    g->out = saved;
    char desc[64];
    const KirRvalue *lrv = &st->rv;
    snprintf(desc, sizeof desc, "%s", lrv->kind == KR_BINARY ? bop_word((uint8_t)lrv->op)
                                      : lrv->kind == KR_UNARY ? (lrv->op == UOP_NEG ? "neg" : lrv->op == UOP_NOT ? "not"
                                                              : lrv->op == UOP_BITNOT ? "bitnot" : "bits")
                                      : lrv->kind == KR_CAST ? "as" : "lanes");
    const char *name = helper_named(g, "kl_", text, len, type_role_desc(g, st->place.type, desc), desc);
    free(text);
    /* The helper reads and writes through pointers, so a place inside a
     * `@packed` struct that may be misaligned for its type is passed as
     * an aligned copy (DESIGN.md 6), and a destination there is written
     * back from one. */
    bool via_dest = cg_misaligned(g, &st->place, st->place.type), via = via_dest;
    for (uint32_t i = 0; i < rv->nops && !via; i++) {
        const KirOperand *o = op_at(g, rv->first_op, i);
        via = o->kind != KO_CONST && helper_param(g, o) && cg_misaligned(g, &o->place, o->type);
    }
    if (via) {
        emit(g, "    {\n");
        if (via_dest) {
            emit(g, "    ");
            emit_ctype(g, st->place.type);
            emit(g, " bhop_ud;\n");
        }
        for (uint32_t i = 0; i < rv->nops; i++) {
            const KirOperand *o = op_at(g, rv->first_op, i);
            if (o->kind == KO_CONST || !helper_param(g, o) || !cg_misaligned(g, &o->place, o->type))
                continue;
            emit(g, "    ");
            emit_ctype(g, o->type);
            emit(g, " bhop_u%u = ", i);
            emit_place(g, &o->place);
            emit(g, ";\n");
        }
    }
    emit(g, "    %s(&", name);
    if (via_dest)
        emit(g, "bhop_ud");
    else
        emit_place(g, &st->place);
    for (uint32_t i = 0; i < rv->nops; i++) {
        const KirOperand *o = op_at(g, rv->first_op, i);
        if (!helper_param(g, o))
            continue;
        emit(g, ", &");
        if (o->kind == KO_CONST)
            emit(g, "bhop_c%u", rv->first_op + i);
        else if (via && cg_misaligned(g, &o->place, o->type))
            emit(g, "bhop_u%u", i);
        else
            emit_place(g, &o->place);
    }
    emit(g, ", ");
    emit_loc(g, st->span);
    emit(g, ");\n");
    if (via_dest) {
        emit(g, "    ");
        emit_place(g, &st->place);
        emit(g, " = bhop_ud;\n");
    }
    if (via)
        emit(g, "    }\n");
}


/* With a frame record, the owners a statement moves out of as a whole
 * stop owning before it runs (kir_push clears their flags after it),
 * so that a stop inside a callee that took the value does not free it
 * twice. */
static void emit_preclear(Cgen *g, const KirStmt *st)
{
    if (!g->frame || st->kind == KS_DROP)
        return;
    const KirBody *b = g->b;
    uint32_t first = st->kind == KS_ASSIGN ? st->rv.first_op : st->first_op;
    uint32_t n = st->kind == KS_ASSIGN ? st->rv.nops : st->nops;
    if (st->kind == KS_ASSIGN && st->rv.kind == KR_USE)
        return;                 /* no call: nothing can stop in between */
    for (uint32_t i = 0; i < n; i++) {
        const KirOperand *o = &b->operands.items[first + i];
        if (o->kind == KO_MOVE && o->place.base_kind == KB_LOCAL && o->place.nproj == 0
            && b->locals.items[o->place.base].flag)
            emit(g, "    _%u = 0;\n", b->locals.items[o->place.base].flag);
    }
}

static void emit_stmt_inner(Cgen *g, const KirStmt *st);

/* The operand of statement st whose error, held out of line, it passes on
 * whole with its block: the failure of a union of the same error type, or
 * an `Error` made from the error (5.6). Its block is then not freed after
 * the move (emit_stmt). */
static const KirOperand *box_passed(Cgen *g, const KirStmt *st)
{
    const KirRvalue *rv = &st->rv;
    if (st->kind != KS_ASSIGN || (rv->kind != KR_ERR_FAIL && rv->kind != KR_TO_ERROR) || !rv->nops)
        return NULL;
    const KirOperand *o = op_at(g, rv->first_op, 0);
    if (o->kind != KO_MOVE || !place_errbox(g, &o->place))
        return NULL;
    if (rv->kind == KR_TO_ERROR)
        return rv->aux && repr(g, rv->type) == TY_ANYERROR ? o : NULL;
    return repr(g, type_err(g->c, repr(g, rv->type))) == repr(g, o->type) ? o : NULL;
}

/* A statement; then the boxes of the indirect fields (4.4) whose values it
 * moved out are freed, and left null, and so are the blocks of the errors
 * held out of line (5.6) that it moved out, unless it passed one on whole
 * (box_passed). */
static void emit_stmt(Cgen *g, const KirStmt *st)
{
    if (st->kind == KS_DROP && g->dead_drops) {
        const KirBlock *blk = &g->b->blocks.items[g->cur_bb];
        if (g->dead_drops[g->cur_bb][st - blk->stmts.items])
            return;
    }
    if (g->fwd && st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL && !st->place.nproj
        && g->fwd[st->place.base])
        return;
    emit_stmt_inner(g, st);
    if (st->kind == KS_DROP)
        return;
    const KirBody *b = g->b;
    uint32_t first = st->kind == KS_ASSIGN ? st->rv.first_op : st->first_op;
    uint32_t n = st->kind == KS_ASSIGN ? st->rv.nops : st->nops;
    const KirOperand *passed = box_passed(g, st);
    for (uint32_t i = 0; i < n; i++) {
        const KirOperand *o = &b->operands.items[first + i];
        if (o->kind != KO_MOVE || o == passed)
            continue;
        bool err = place_errbox(g, &o->place);
        if (err || place_boxed(g, &o->place)) {
            emit(g, err ? "    bhop_errbox_take((void **)&" : "    bhop_box_free((void **)&");
            emit_box_slot(g, &o->place);
            emit(g, ");\n");
        }
    }
}

static void emit_stmt_inner(Cgen *g, const KirStmt *st)
{
    emit_line(g, st->span);
    emit_preclear(g, st);
    switch (st->kind) {
    case KS_ONCE:
        emit(g, "    %s(", once_ref(g, st->aux));
        emit_loc(g, st->span);
        emit(g, ");\n");
        break;
    case KS_ASM: {
        const KirAsm *ka = &g->b->asms.items[st->aux];
        Compiler *c = g->c;
        /* Emit C inline assembly block using temporary register-pinned or general vars. */
        emit(g, "    {\n");
        for (uint32_t i = 0; i < ka->nops; i++) {
            const KirAsmOp *ko = &ka->ops[i];
            if (ko->kind == ASM_CLOBBER || ko->kind == ASM_CONST)
                continue;
            const char *rs = ko->reg ? sym_text(&c->names, ko->reg) : NULL;
            size_t rl = ko->reg ? sym_len(&c->names, ko->reg) : 0;
            if (rs && rl >= 2 && rs[0] == '"') { rs++; rl -= 2; }
            emit(g, "        ");
            if (rs && rl > 0) emit(g, "register ");
            emit_ctype(g, ko->type);
            emit(g, " _asm_%u", i);
            if (rs && rl > 0) emit(g, " __asm__(\"%.*s\")", (int)rl, rs);
            if (ko->kind == ASM_IN || ko->kind == ASM_INOUT) {
                emit(g, " = ");
                emit_operand(g, &ko->in_val);
            }
            emit(g, ";\n");
        }
        const char *ts = sym_text(&c->names, ka->tmpl);
        size_t tl = sym_len(&c->names, ka->tmpl);
        if (tl >= 2 && ts[0] == '"') { ts++; tl -= 2; }
        emit(g, "        __asm__ volatile (");
#if defined(__x86_64__) || defined(_M_X64)
        emit(g, "\".intel_syntax noprefix\\n\" ");
#endif
        emit(g, "\"");
        for (size_t pi = 0; pi < tl; pi++) {
            if (ts[pi] == '{') {
                if (pi + 1 < tl && ts[pi + 1] == '{') { emit(g, "{"); pi++; continue; }
                size_t st_i = pi + 1, en_i = st_i;
                while (en_i < tl && ts[en_i] != '}') en_i++;
                size_t nlen = en_i - st_i;
                for (uint32_t i = 0; i < ka->nops; i++) {
                    const KirAsmOp *ko = &ka->ops[i];
                    if (!ko->name) continue;
                    const char *ns = sym_text(&c->names, ko->name);
                    if (strlen(ns) == nlen && !strncmp(ns, ts + st_i, nlen)) {
                        if (ko->kind == ASM_CONST) {
                            emit(g, "%lld", (long long)ko->const_val);
                        } else if (ko->reg) {
                            const char *rs = sym_text(&c->names, ko->reg);
                            size_t rl = sym_len(&c->names, ko->reg);
                            if (rl >= 2 && rs[0] == '"') { rs++; rl -= 2; }
                            emit(g, "%.*s", (int)rl, rs);
                        } else {
                            uint64_t sz = 8, al = 8;
                            type_layout(c, ko->type, &sz, &al);
#if defined(__aarch64__) || defined(_M_ARM64)
                            if (ko->is_freg)
                                emit(g, sz <= 4 ? "%%s[op%u]" : "%%d[op%u]", i);
                            else
                                emit(g, sz <= 4 ? "%%w[op%u]" : "%%x[op%u]", i);
#else
                            emit(g, "%%[op%u]", i);
#endif
                        }
                        break;
                    }
                }
                pi = en_i;
            } else if (ts[pi] == '}' && pi + 1 < tl && ts[pi + 1] == '}') {
                emit(g, "}"); pi++;
            } else if (ts[pi] == '%') {
                emit(g, "%%%%");
            } else {
                fputc(ts[pi], g->out);
            }
        }
        emit(g, "\"");
#if defined(__x86_64__) || defined(_M_X64)
        emit(g, " \"\\n.att_syntax prefix\\n\"");
#endif
        /* Outputs */
        emit(g, " : ");
        bool first = true;
        for (uint32_t i = 0; i < ka->nops; i++) {
            const KirAsmOp *ko = &ka->ops[i];
            if (ko->kind != ASM_OUT && ko->kind != ASM_LATEOUT && ko->kind != ASM_INOUT) continue;
            if (!first) emit(g, ", ");
            first = false;
            const char *cls = ko->is_freg ?
#if defined(__aarch64__) || defined(_M_ARM64)
                "w"
#else
                "x"
#endif
                : "r";
            const char *pfx = ko->kind == ASM_INOUT ? "+" : ko->kind == ASM_OUT ? "=&" : "=";
            emit(g, "[op%u] \"%s%s\" (_asm_%u)", i, pfx, cls, i);
        }
        /* Inputs */
        emit(g, " : ");
        first = true;
        for (uint32_t i = 0; i < ka->nops; i++) {
            const KirAsmOp *ko = &ka->ops[i];
            if (ko->kind != ASM_IN) continue;
            if (!first) emit(g, ", ");
            first = false;
            const char *cls = ko->is_freg ?
#if defined(__aarch64__) || defined(_M_ARM64)
                "w"
#else
                "x"
#endif
                : "r";
            emit(g, "[op%u] \"%s\" (_asm_%u)", i, cls, i);
        }
        /* Clobbers */
        emit(g, " : ");
        first = true;
        for (uint32_t i = 0; i < ka->nops; i++) {
            const KirAsmOp *ko = &ka->ops[i];
            if (ko->kind != ASM_CLOBBER) continue;
            const char *cs = sym_text(&c->names, ko->reg);
            size_t cl = sym_len(&c->names, ko->reg);
            if (cl >= 2 && cs[0] == '"') { cs++; cl -= 2; }
            if (!first) emit(g, ", ");
            first = false;
            emit(g, "\"%.*s\"", (int)cl, cs);
        }
        emit(g, ");\n");
        for (uint32_t i = 0; i < ka->nops; i++) {
            const KirAsmOp *ko = &ka->ops[i];
            if (ko->kind != ASM_OUT && ko->kind != ASM_LATEOUT && ko->kind != ASM_INOUT) continue;
            emit(g, "        ");
            emit_place(g, &ko->out_place);
            emit(g, " = _asm_%u;\n", i);
        }
        emit(g, "    }\n");
        break;
    }
    case KS_BARRIER:
        break;
    case KS_ASSIGN:
        g->ensure = &st->place;
        if (lane_stmt(g, st))
            emit_lane_call(g, st);
        else
            emit_assign(g, st);
        g->ensure = NULL;
        if (g->r0 && st->place.base_kind == KB_LOCAL && st->place.base == 0 && st->place.nproj == 0) {
            emit(g, "    bhop_r0 = 1;\n");
            /* A value copied into _0 without a retain leaves its owner,
             * whose flag lowering may leave set (it is not destroyed). */
            const KirOperand *o = st->rv.kind == KR_USE ? op_at(g, st->rv.first_op, 0) : NULL;
            if (o && o->kind == KO_COPY && o->place.base_kind == KB_LOCAL && !o->place.nproj
                && !(st->rv.flags & KRF_RETAIN) && g->b->locals.items[o->place.base].flag)
                emit(g, "    _%u = 0;\n", g->b->locals.items[o->place.base].flag);
        }
        break;
    case KS_CHECK_BOUNDS:
        emit(g, "    if (!((uint64_t)(");
        emit_operand(g, op_at(g, st->first_op, 0));
        emit(g, ") < (uint64_t)(");
        emit_operand(g, op_at(g, st->first_op, 1));
        emit(g, "))");
        emit_check(g, st->span, "index-out-of-bounds", "index out of bounds");
        break;
    case KS_CHECK_SOME:
        emit(g, "    if (!(");
        emit_operand(g, op_at(g, st->first_op, 0));
        emit(g, ")");
        emit_check(g, st->span, "unwrap-null", "unwrapped a null optional with `!`");
        break;
    case KS_KPRINT:
        emit_kprint(g, st);
        break;
    case KS_PANIC:
        emit(g, "    bhop_panic_str(\"%s\", ",
             st->format ? sym_text(&g->c->names, st->format) : "explicit");
        emit_operand(g, op_at(g, st->first_op, 0));
        emit(g, ", ");
        emit_loc(g, st->span);
        emit(g, ");\n");
        break;
    case KS_STORAGE_DEAD:
        /* --opt=debug: where the binding's scope ends (debug_scopes). */
        if (g->c->opt_debug && st->local)
            emit(g, "    /*bhop_dead %u*/\n", st->local);
        break;
    case KS_DROP:
        /* No braces: gcc's cost of closing a block grows with the
         * function (DESIGN.md 6). */
        if (st->local)
            emit(g, "    if (_%u) _%u = 0,", st->local, st->local);
        if (st->rv.op == KDROP_BOX) {
            emit(g, "    bhop_box_free((void **)&");
            emit_box_slot(g, &st->place);
            emit(g, ");\n");
            break;
        }
        if (place_errbox(g, &st->place)) {
            /* An error held out of line: its block released (5.6). */
            emit(g, "    bhop_errbox_drop((void **)&");
            emit_box_slot(g, &st->place);
            emit(g, ");\n");
            break;
        }
        if (place_boxed(g, &st->place)) {
            /* An indirect field: its value and its box (4.4). */
            emit(g, "    bhop_box_drop((void **)&");
            emit_box_slot(g, &st->place);
            emit(g, ", %s);\n", glue_ref(g, CK_BSTEP, st->aux));
            break;
        }
        emit(g, "    %s(&", glue_ref(g, CK_DROP, st->aux));
        emit_place(g, &st->place);
        emit(g, ");\n");
        break;
    case KS_FORMAT:
        emit(g, "    %s(&", fmt_ref(g, st->aux));
        emit_place(g, &st->place);
        emit(g, ", ");
        emit_operand(g, op_at(g, st->first_op, 0));
        emit(g, ");\n");
        break;
    case KS_RUNTIME:
        if (emit_task_runtime(g, st))
            break;
        if (!strcmp(sym_text(&g->c->names, st->format), "bhop_par_for")) {
            emit(g, "    bhop_par_for(");
            emit_operand(g, op_at(g, st->first_op, 0));
            emit(g, ", (bhop_par_fn)(");
            emit_operand(g, op_at(g, st->first_op, 1));
            emit(g, ").fn, (");
            emit_operand(g, op_at(g, st->first_op, 1));
            emit(g, ").env);\n");
            break;
        }
        /* A slice passes its pointer and length (DESIGN.md 7). */
        emit(g, "    %s(", sym_text(&g->c->names, st->format));
        for (uint32_t i = 0; i < st->nops; i++) {
            const KirOperand *o = op_at(g, st->first_op, i);
            if (i)
                emit(g, ", ");
            if (type_kind(g->c, repr(g, o->type)) == TY_SLICE) {
                emit(g, "(");
                emit_operand(g, o);
                emit(g, ").ptr, (");
                emit_operand(g, o);
                emit(g, ").len");
            } else {
                emit_operand(g, o);
            }
        }
        emit(g, ");\n");
        break;
    case KS_TRACE:
        emit(g, "    (");
        emit_place(g, &st->place);
        emit(g, ").trace = bhop_trace_push(");
        emit_loc(g, st->span);
        emit(g, ", ");
        if (st->nops) {
            emit(g, "(");
            emit_operand(g, op_at(g, st->first_op, 0));
            emit(g, ").trace");
        } else {
            emit(g, "0");
        }
        emit(g, ");\n");
        if (type_kind(g->c, repr(g, st->place.type)) == TY_ERRUNION
            && repr(g, type_err(g->c, repr(g, st->place.type))) == TY_ANYERROR) {
            /* An `Error` carries its trace, for `e.trace()` (9.5). */
            emit(g, "    (");
            emit_place(g, &st->place);
            emit(g, ").error.trace = (");
            emit_place(g, &st->place);
            emit(g, ").trace;\n");
        }
        break;
    }
}

static void emit_term(Cgen *g, const KirTerm *t)
{
    emit_line(g, t->span);
    switch (t->kind) {
    case KT_GOTO:
        emit(g, "    goto bb%u;\n", t->target);
        break;
    case KT_BRANCH:
        emit(g, "    if (");
        emit_operand(g, op_at(g, t->first_op, 0));
        emit(g, ") goto bb%u; else goto bb%u;\n", t->target, t->other);
        break;
    case KT_SWITCH: {
        const KirOperand *o = op_at(g, t->first_op, 0);
        for (uint32_t i = 0; i < t->cases.len; i++) {
            emit(g, "    if (");
            emit_operand(g, o);
            emit(g, " == ");
            emit_const(g, o->type, &t->cases.items[i].value);
            emit(g, ") goto bb%u;\n", t->cases.items[i].target);
        }
        emit(g, "    goto bb%u;\n", t->other);
        break;
    }
    case KT_RETURN: {
        if (g->frame && !g->cells) {
            /* The record leaves the thread's chain: nothing of the
             * frame is to free once it returns. */
            emit(g, "    bhop_frecs = bhop_fr.h.next;\n");
        } else {
            if (g->r0)
                emit(g, "    bhop_r0 = 0;\n");
            /* A flag still set here (an optional left null, a value
             * copied into _0) is cleared: nothing of the frame is to
             * free once it returns. */
            if (g->rcs)
                g->rcs[g->cur_bb] = ftell(g->out);
            for (uint32_t i = 0; i < g->nfflag; i++)
                emit(g, "    _%u = 0;\n", g->fflag[i]);
            if (g->rcs)
                g->rce[g->cur_bb] = ftell(g->out);
        }
        TypeId rt = repr(g, g->b->locals.items[0].type);
        if (g->ret_ptr) {
            /* The result is in the caller's place already. */
            emit(g, "    return;\n");
        } else if (rt == TY_VOID || rt == TY_NEVER) {
            emit(g, "    return;\n");
        } else if (g->r0 && type_kind(g->c, rt) == TY_ERRUNION) {
            /* _0, in the frame record, was written a field at a time.
             * Loading it whole into the two return registers would stall
             * store forwarding, so a result that fits in them is read
             * field by field. The branch, kept from becoming a cmov,
             * reads only the member that was written. A larger result
             * is returned by value only from a closure; a function's is
             * written in the caller's place (ret_byptr). */
            TypeId vt = type_elem(g->c, rt);
            emit(g, "    if (sizeof _0 <= 16) { __typeof__(_0) bhop_rv; bhop_rv.err = _0.err; bhop_rv.trace = _0.trace;\n"
                    "    if (__builtin_expect(bhop_rv.err, 0)) { __asm__ volatile(\"\"); "
                    "__builtin_memcpy(&bhop_rv.error, &_0.error, sizeof bhop_rv.error); }");
            if (vt != TY_VOID && vt != TY_NEVER)
                emit(g, " else __builtin_memcpy(&bhop_rv.value, &_0.value, sizeof bhop_rv.value);");
            emit(g, "\n    return bhop_rv; }\n    return _0;\n");
        } else {
            emit(g, "    return _0;\n");
        }
        break;
    }
    case KT_UNREACHABLE:
        emit(g, "    __builtin_trap();\n");
        break;
    default:
        unsupported(g, "unterminated block");
        break;
    }
}


/* ---- Functions -------------------------------------------------------------- */

/* The hash naming instance inst (DESIGN.md 9.8): a function's
 * instance by its declaration and type arguments, a closure by its
 * parent and how many closures the parent made before it, compare glue
 * by its type and operator, a field default by its field, a `where`
 * check by its type. */
static Hash kir_inst_hash(Compiler *c, const KirProgram *kp, InstId inst)
{
    const KirInstance *in = &kp->instances.items[inst];
    Hash h = { 0, 0 };
    switch ((KirInstKind)in->kind) {
    case KI_FN:
        h = cn_inst(c, in->fn, in->targs, in->ntargs);
        if (in->aux) h = hash2(79, h, in->aux);
        break;
    case KI_CLOSURE:
        h = hash2(71, kir_inst_hash(c, kp, in->aux), in->ordinal);    /* bounded by literal nesting */
        break;
    case KI_COMPARE: {
        const KirCompareGlue *gl = &kp->compares.items[in->aux];
        h = hash2(73, cn_type(c, gl->type), (uint64_t)gl->op << 8 | gl->flags);
        break;
    }
    case KI_DEFAULT: {
        /* The field's place in its declaration: a struct's index, or an
         * enum's variant and index. */
        const Decl *dp = decl_get(c, in->fn);
        uint64_t at = UINT64_MAX;
        if (in->aux >= dp->first && in->aux < dp->first + dp->count && dp->kind != DK_ENUM)
            at = in->aux - dp->first;
        for (uint32_t v = 0; at == UINT64_MAX && dp->kind == DK_ENUM && v < dp->count; v++) {
            const Variant *var = decl_variant(c, in->fn, v);
            if (in->aux >= var->first_field && in->aux < var->first_field + var->field_count)
                at = (uint64_t)v << 32 | (in->aux - var->first_field);
        }
        h = hash2(79, cn_decl(c, in->fn), at);
        break;
    }
    }
    return h;
}

static Hash inst_hash(Cgen *g, InstId inst)
{
    if (g->sh->inst_ok[inst])
        return g->sh->inst_h[inst];
    Hash h = kir_inst_hash(g->c, g->kp, inst);
    g->sh->inst_h[inst] = h;
    g->sh->inst_ok[inst] = 1;
    return h;
}

/* The unit owning instance inst's code, through *owner; false for code
 * that every record using it copies (closures, compare glue). */
static bool inst_owner(Cgen *g, InstId inst, Hash *owner)
{
    Compiler *c = g->c;
    const KirInstance *in = &g->kp->instances.items[inst];
    *owner = (Hash){ 0, 0 };
    switch ((KirInstKind)in->kind) {
    case KI_FN:
        if (in->aux)
            return false;
        *owner = cn_unit_inst(c, in->fn, in->targs, in->ntargs);
        return true;
    case KI_DEFAULT:
        *owner = cn_unit_decl(c, in->fn);
        return true;
    case KI_CLOSURE:
        /* Its parent's unit, which lowers it with the parent: a kernel
         * specialization elsewhere calls it by name (DESIGN.md 7.11). */
        return inst_owner(g, in->aux, owner);
    default:
        return false;
    }
}

/* ---- Symbols (test-contract 1, "Debugging and profiling"; DESIGN.md 6.1) ---------
 *
 * Each function of the program gets a C identifier that holds its BunnyHopper
 * name after its stable hash (`kf_<h>_work`), and a symbol spelled as in
 * BunnyHopper, written as a symbol mark after its C declaration (emit_sym,
 * dbgmap.h): the driver renames the identifier to the symbol in the
 * assembly, or makes the mark an asm label when it compiles the C
 * directly. Calls name the C identifier, and the hash keeps it unique.
 * The symbol is unique too: a declaration's symbol is its module's name
 * (cn_module_sym, which no other module's name spells) and its key, an instance's adds every type
 * argument, and a spelling that may stand for more than one type ends in
 * `#` and the hash that names the C. */

typedef struct SymBuf {
    char *s;
    size_t len, cap;
} SymBuf;

static void sb_put(SymBuf *b, const char *t, size_t n)
{
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 128;
        while (cap < b->len + n + 1)
            cap *= 2;
        char *s = realloc(b->s, cap);
        if (!s)
            fatal("out of memory");
        b->s = s;
        b->cap = cap;
    }
    memcpy(b->s + b->len, t, n);
    b->len += n;
    b->s[b->len] = 0;
}

static void sb_str(SymBuf *b, const char *t)
{
    sb_put(b, t, strlen(t));
}

/* A declaration's name in a symbol: a hidden name's leading \1 as `#`. */
static void sb_name(SymBuf *b, const char *n)
{
    if (n[0] == '\1') {
        sb_str(b, "#");
        n++;
    }
    sb_str(b, n);
}

static void sb_type_c(Compiler *c, SymBuf *b, TypeId t, bool *amb)
{
    sb_str(b, cn_type_sym(c, t, amb));
}

static void sb_type(Cgen *g, SymBuf *b, TypeId t, bool *amb)
{
    sb_type_c(g->c, b, t, amb);
}

static void sb_targs_c(Compiler *c, SymBuf *b, const TypeId *targs, uint32_t n, bool *amb)
{
    if (!n)
        return;
    sb_str(b, "[");
    for (uint32_t i = 0; i < n; i++) {
        if (i)
            sb_str(b, ", ");
        sb_type_c(c, b, targs[i], amb);
    }
    sb_str(b, "]");
}

/* The finished symbol, in the arena: without spaces (`pair[i64,str]`); a
 * byte that would need escaping in the assembly (a quote, a backslash, a
 * control byte) as `%XX`; a name longer than SYM_MAX bytes cut to
 * SYM_CUT, then `#` and the hash of the whole name; one that may be
 * ambiguous followed by `#` and h. */
#define SYM_MAX 256
#define SYM_CUT 240
static const char *sym_finish_c(Compiler *c, SymBuf *b, bool amb, Hash h)
{
    char hex[17];
    if (amb) {
        cn_hex(h, hex);
        sb_str(b, "#");
        sb_str(b, hex);
    }
    SymBuf o = { 0 };
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < b->len; i++) {
        unsigned char ch = (unsigned char)b->s[i];
        if (ch == ' ')
            continue;               /* test-contract 1: no space in a symbol */
        if (ch < 0x20 || ch == 0x7f || ch == '"' || ch == '\\') {
            char e[3] = { '%', digits[ch >> 4], digits[ch & 15] };
            sb_put(&o, e, 3);
        } else {
            sb_put(&o, (const char *)&ch, 1);
        }
    }
    free(b->s);
    *b = (SymBuf){ 0 };
    if (o.len > SYM_MAX) {
        cn_hex(hash_of(o.s, o.len), hex);
        size_t cut = SYM_CUT;
        while (cut > 0 && ((unsigned char)o.s[cut] & 0xC0) == 0x80)
            cut--;                  /* not inside a UTF-8 sequence */
        o.len = cut;
        sb_str(&o, "#");
        sb_str(&o, hex);
    }
    char *r = arena_strndup(&c->arena, o.s ? o.s : "", o.len);
    free(o.s);
    return r;
}

static const char *sym_finish(Cgen *g, SymBuf *b, bool amb, Hash h)
{
    return sym_finish_c(g->c, b, amb, h);
}

/* `module.Name[args]` of a declared type, a global or a function with
 * no owner. */
static void sb_decl_c(Compiler *c, SymBuf *b, DeclId d, bool *amb)
{
    const Decl *dp = decl_get(c, d);
    DeclId base = dp->generic ? dp->generic : d;
    sb_str(b, cn_module_sym(c, decl_get(c, base)->module));
    sb_str(b, ".");
    const char *k = cn_decl_key(c, base);
    if (!k) {
        *amb = true;
        k = decl_get(c, base)->name ? sym_text(&c->names, decl_get(c, base)->name) : "#";
    }
    sb_name(b, k);
    if (dp->generic)
        sb_targs_c(c, b, dp->targs, decl_get(c, dp->generic)->ntparams, amb);
}

static void sb_decl(Cgen *g, SymBuf *b, DeclId d, bool *amb)
{
    sb_decl_c(g->c, b, d, amb);
}

static const char *bop_word(uint8_t op)
{
    static const char *const w[] = { "or", "and", "eq", "ne", "lt", "le", "gt", "ge", "bitor", "xor",
                                     "bitand", "shl", "shr", "add", "sub", "add_wrap", "sub_wrap",
                                     "mul", "div", "rem", "mul_wrap", "lane_eq", "lane_ne", "lane_lt",
                                     "lane_le", "lane_gt", "lane_ge", "rotate_left", "rotate_right" };
    return op < sizeof w / sizeof w[0] ? w[op] : "op";
}

static void inst_sym_into_c(Compiler *c, const KirProgram *kp, SymBuf *b, InstId inst, bool *amb);

/* A function instance: `module.[Owner[args].]name[args]`; a codec a
 * module made for a type `module.#decode[T]`. */
static void fn_sym_into_c(Compiler *c, SymBuf *b, const KirInstance *in, bool *amb)
{
    const Decl *dp = decl_get(c, in->fn);
    const TypeId *args = in->targs;
    uint32_t nargs = in->ntargs;
    /* A specialized body belongs to this source-level generic instance. */
    if (dp->specialization_name) {
        args = type_list(c, dp->specialization_key);
        nargs = type_list_len(c, dp->specialization_key);
        dp = decl_get(c, dp->specialization_of);
    }
    const char *name = dp->name ? sym_text(&c->names, dp->name) : NULL;
    sb_str(b, cn_module_sym(c, dp->module));
    sb_str(b, ".");
    if (!name) {
        *amb = true;
        sb_str(b, "#fn");
        return;
    }
    if (!dp->owner && c->files.items[dp->file]->generated && dp->type
        && type_kind(c, dp->type) == TY_FN) {
        const char *n = name[0] == '\1' ? name + 1 : name;
        if (!strncmp(n, "bhop_decode_", 12) || !strncmp(n, "bhop_encode_", 12)) {
            bool dec = n[4] == 'd';
            sb_str(b, dec ? "#decode[" : "#encode[");
            sb_type_c(c, b, dec ? type_elem(c, type_fn_ret(c, dp->type)) : type_fn_param(c, dp->type, 0), amb);
            sb_str(b, "]");
            return;
        }
    }
    uint32_t own_from = 0;
    if (dp->owner) {
        DeclId o = dp->owner;
        while (decl_get(c, o)->generic)
            o = decl_get(c, o)->generic;
        const Decl *op = decl_get(c, o);
        sb_name(b, op->name ? sym_text(&c->names, op->name) : "#");
        const Decl *od = decl_get(c, dp->owner);
        if (dp->nprefix && nargs >= dp->nprefix) {
            sb_targs_c(c, b, args, dp->nprefix, amb);
            own_from = dp->nprefix;
        } else if (od->generic) {
            sb_targs_c(c, b, od->targs, decl_get(c, od->generic)->ntparams, amb);
        }
        sb_str(b, ".");
    }
    sb_name(b, name);
    if (nargs > own_from)
        sb_targs_c(c, b, args + own_from, nargs - own_from, amb);
}

static void inst_sym_into_c(Compiler *c, const KirProgram *kp, SymBuf *b, InstId inst, bool *amb)
{
    const KirInstance *in = &kp->instances.items[inst];
    char num[48];
    switch ((KirInstKind)in->kind) {
    case KI_FN:
        fn_sym_into_c(c, b, in, amb);
        if (in->aux) /* kernel wrapping specialization of the same declaration */
            sb_str(b, "#wrap");
        break;
    case KI_CLOSURE:
        inst_sym_into_c(c, kp, b, in->aux, amb);   /* bounded by literal nesting */
        if (in->ordinal >= LIT_UNNUMBERED)
            snprintf(num, sizeof num, ".fn#~%u", in->ordinal - LIT_UNNUMBERED + 1);
        else
            snprintf(num, sizeof num, ".fn#%u", in->ordinal);
        sb_str(b, num);
        break;
    case KI_COMPARE: {
        const KirCompareGlue *gl = &kp->compares.items[in->aux];
        sb_type_c(c, b, gl->type, amb);
        sb_str(b, "#");
        sb_str(b, bop_word(gl->op));
        if (gl->flags) {
            snprintf(num, sizeof num, "#%u", gl->flags);
            sb_str(b, num);
        }
        break;
    }
    case KI_DEFAULT: {
        const Decl *dp = decl_get(c, in->fn);
        sb_decl_c(c, b, in->fn, amb);
        for (uint32_t v = 0; dp->kind == DK_ENUM && v < dp->count; v++) {
            const Variant *var = decl_variant(c, in->fn, v);
            if (in->aux >= var->first_field && in->aux < var->first_field + var->field_count) {
                sb_str(b, ".");
                sb_str(b, sym_text(&c->names, var->name));
            }
        }
        sb_str(b, ".");
        sb_str(b, sym_text(&c->names, c->prog->fields.items[in->aux].name));
        sb_str(b, "#default");
        break;
    }
    }
}

const char *kir_inst_sym(Compiler *c, const KirProgram *kp, InstId inst)
{
    SymBuf b = { 0 };
    bool amb = false;
    inst_sym_into_c(c, kp, &b, inst, &amb);
    return sym_finish_c(c, &b, amb, kir_inst_hash(c, kp, inst));
}

/* The symbol of instance inst, made once per program. */
static const char *inst_sym(Cgen *g, InstId inst)
{
    if (g->sh->inst_s[inst])
        return g->sh->inst_s[inst];
    SymBuf b = { 0 };
    bool amb = false;
    inst_sym_into_c(g->c, g->kp, &b, inst, &amb);
    const char *s = sym_finish(g, &b, amb, inst_hash(g, inst));
    g->sh->inst_s[inst] = s;
    return s;
}

/* The BunnyHopper part of instance inst's C identifier: its (owner's and)
 * name, a literal's `fn<n>` after its parent's. */
#define CID_PART 40
static void inst_cpart(Cgen *g, InstId inst, char *buf, size_t cap)
{
    Compiler *c = g->c;
    const KirInstance *in = &g->kp->instances.items[inst];
    switch ((KirInstKind)in->kind) {
    case KI_FN: {
        const Decl *dp = decl_get(c, in->fn);
        if (dp->owner) {
            DeclId o = dp->owner;
            while (decl_get(c, o)->generic)
                o = decl_get(c, o)->generic;
            if (decl_get(c, o)->name)
                cn_ident_part(sym_text(&c->names, decl_get(c, o)->name), CID_PART, buf, cap);
            cn_ident_part("_", 1, buf, cap);
        }
        if (dp->name) {
            const char *n = sym_text(&c->names, dp->name);
            cn_ident_part(n[0] == '\1' ? n + 1 : n, CID_PART, buf, cap);
        }
        break;
    }
    case KI_CLOSURE: {
        inst_cpart(g, in->aux, buf, cap);
        char num[24];
        snprintf(num, sizeof num, "_fn%u", in->ordinal & ~LIT_UNNUMBERED);
        cn_ident_part(num, sizeof num, buf, cap);
        break;
    }
    case KI_COMPARE: cn_ident_part("compare", 8, buf, cap); break;
    case KI_DEFAULT: cn_ident_part("default", 8, buf, cap); break;
    }
}

/* The symbol mark of a declaration (dbgmap.h): C identifier cname is
 * named sym in the object. */
void emit_sym(Cgen *g, const char *cname, const char *sym)
{
    emit(g, "%c=%s \"%s\"%c", DM_MARK, cname, sym, DM_MARK_END);
}

/* The symbol of a helper of the function being written (emit_body):
 * `<its symbol>.<role>` (`main.work.cleanup#3`). */
static const char *helper_sym(Cgen *g, const char *role)
{
    SymBuf b = { 0 };
    sb_str(&b, g->fn_sym ? g->fn_sym : "#fn");
    sb_str(&b, role);
    return sym_finish(g, &b, false, (Hash){ 0, 0 });
}

/* The symbol `<type>#<role>` of glue or a formatter of type t, unique by
 * h when the spelling may be ambiguous. */
const char *type_role_sym(Cgen *g, TypeId t, const char *role, Hash h)
{
    SymBuf b = { 0 };
    bool amb = false;
    sb_type(g, &b, t, &amb);
    sb_str(&b, role);
    return sym_finish(g, &b, amb, h);
}

/* `<type>.<role>`, the description of a helper (helper_named). */
const char *type_role_desc(Cgen *g, TypeId t, const char *role)
{
    SymBuf b = { 0 };
    bool amb = false;
    sb_type(g, &b, t, &amb);
    sb_str(&b, ".");
    sb_str(&b, role);
    char *r = arena_strndup(&g->c->arena, b.s, b.len);
    free(b.s);
    return r;
}

const char *sym_of_desc(Cgen *g, const char *desc, Hash h)
{
    SymBuf b = { 0 };
    sb_str(&b, desc);
    return sym_finish(g, &b, true, h);
}

/* A C identifier `<prefix><hex of h>_<part>`. */
char *readable_name(Cgen *g, const char *prefix, Hash h, const char *part)
{
    char hex[17];
    cn_hex(h, hex);
    size_t n = strlen(prefix) + 17 + strlen(part) + 2;
    char *s = arena_alloc(&g->c->arena, n);
    snprintf(s, n, part[0] ? "%s%s_%s" : "%s%s", prefix, hex, part);
    return s;
}

/* The C identifier of instance inst, made once per program. */
static const char *inst_cname(Cgen *g, InstId inst)
{
    if (g->sh->inst_c[inst])
        return g->sh->inst_c[inst];
    char part[CID_PART * 4 + 32] = "";
    inst_cpart(g, inst, part, CID_PART * 2 + 1);
    const char *s = readable_name(g, "kf_", inst_hash(g, inst), part);
    g->sh->inst_c[inst] = s;
    return s;
}

static uint32_t fn_piece(Cgen *g, InstId inst)
{
    const char *name = inst_cname(g, inst);
    uint32_t idx = find_piece(g, name);
    if (idx)
        return idx - 1;
    Hash owner;
    bool owned = inst_owner(g, inst, &owner);
    return add_piece(g, name, CK_FN, inst, 0, owned, owner);
}

/* `kf_<h>`: instance inst, needed by the current piece. */
const char *fn_ref(Cgen *g, InstId inst)
{
    uint32_t idx = fn_piece(g, inst);
    need(g, idx, false);
    return g->rec->pieces.items[idx].name;
}


/* Above this many bytes, a borrowed argument is passed by pointer
 * (param_byptr): C passes a larger struct in memory, which the caller
 * copies on top of the copy the argument already is. */
#define BYPTR_MIN 17

/* Whether parameter i, of type pt (with the instance's type arguments),
 * of function fn is passed by pointer to the caller's value although its
 * KIR local holds the value (DESIGN.md 6, "Large arguments"): a borrowed
 * parameter of a BunnyHopper function, not one passed by reference already
 * (lower_param_by_ref) nor a pack, of a type of at least BYPTR_MIN bytes.
 * Decided from the declaration alone, so that callers in other units
 * agree with the definition (9.8); function values, `dyn` tables, spawns
 * and exported entry points reach it through adapters that pass the
 * address of their own by-value copy. */
static bool param_byptr(Cgen *g, DeclId fn, uint32_t i, TypeId pt)
{
    Compiler *c = g->c;
    const Decl *dp = decl_get(c, fn);
    if (dp->kind != DK_FN || (dp->attrs & DA_EXTERN) || i >= dp->count)
        return false;
    const Param *p = decl_param(c, fn, i);
    if (p->mode != PM_BORROW || p->pack || lower_param_by_ref(c, fn, i))
        return false;
    uint64_t size = 0, align = 0;
    TypeId t = repr(g, pt);
    if (type_kind(c, t) == TY_PARAM || type_kind(c, t) == TY_VOID || !type_layout(c, t, &size, &align))
        return false;
    return size >= BYPTR_MIN;
}

/* Whether a result of type rt is written through a pointer the caller
 * passes, when the function's convention allows it (ret_byptr, and the
 * method slots of `dyn` tables): a type of at least BYPTR_MIN bytes,
 * which C would return in memory anyway. */
static bool ret_big(Cgen *g, TypeId rt)
{
    Compiler *c = g->c;
    uint64_t size = 0, align = 0;
    TypeId t = repr(g, rt);
    if (t == TY_VOID || t == TY_NEVER || type_kind(c, t) == TY_PARAM || !type_layout(c, t, &size, &align))
        return false;
    return size >= BYPTR_MIN;
}

/* Whether function fn, of result type rt (with the instance's type
 * arguments), writes its result through `bhop_out`, a pointer to the
 * caller's place passed first, instead of returning it (DESIGN.md 6,
 * "Large results"): a BunnyHopper function whose result is large (ret_big).
 * Decided from the declaration alone, like param_byptr; function values,
 * closures, spawns, exported entry points and `main`'s caller keep
 * returning by value, through adapters that pass a result of their own. */
static bool ret_byptr(Cgen *g, DeclId fn, TypeId rt)
{
    const Decl *dp = decl_get(g->c, fn);
    return dp->kind == DK_FN && !(dp->attrs & DA_EXTERN) && ret_big(g, rt);
}

static bool body_byptr(Cgen *g, const KirBody *b, LocalId l);

bool inst_tracks(Cgen *g, InstId inst)
{
    const KirInstance *in = &g->kp->instances.items[inst];
    if (in->kind != KI_FN || !in->fn)
        return false;
    const Decl *d = decl_get(g->c, in->fn);
    return d->kind == DK_FN && (d->attrs & DA_TRACK_CALLER) && !(d->attrs & DA_EXTERN);
}

bool fn_sig(Cgen *g, InstId inst, FnSig *s)
{
    Compiler *c = g->c;
    const KirInstance *in = &g->kp->instances.items[inst];
    memset(s, 0, sizeof *s);
    switch ((KirInstKind)in->kind) {
    case KI_FN: {
        const Decl *dp = decl_get(c, in->fn);
        if (dp->kind == DK_ONCE_LET) {
            s->ret = dp->type;
            return true;
        }
        uint32_t nt = in->ntargs;
        s->ret = nt ? type_subst(c, dp->base, in->fn, in->targs, nt) : dp->base;
        s->ret_ptr = ret_byptr(g, in->fn, s->ret);
        s->track = inst_tracks(g, inst);
        s->n = dp->count;
        s->p = arena_alloc(&c->arena, (s->n + 1) * sizeof *s->p);
        s->mode = arena_alloc(&c->arena, s->n + 1);
        for (uint32_t i = 0; i < s->n; i++) {
            const Param *p = decl_param(c, in->fn, i);
            TypeId pt = nt ? type_subst(c, p->type, in->fn, in->targs, nt) : p->type;
            bool mut = p->mode == PM_MUT || p->mode == PM_OUT;
            bool by_ref = !mut && lower_param_by_ref(c, in->fn, i);
            s->p[i] = mut || by_ref ? type_borrow(c, pt, mut) : pt;
            s->mode[i] = mut ? SIG_MUT : by_ref ? SIG_BYREF : param_byptr(g, in->fn, i, pt) ? SIG_BYPTR : 0;
        }
        return true;
    }
    case KI_DEFAULT:
        s->ret = c->prog->fields.items[in->aux].type;
        return true;
    default: {
        const KirBody *b = g->sh->by_inst[inst];
        if (!b && in->kind == KI_CLOSURE && in->fty) {
            /* A closure lowered in another unit: its `fn` type gives the
             * signature, the environment first. */
            uint32_t n = type_fn_param_count(c, in->fty);
            s->ret = type_fn_ret(c, in->fty);
            s->n = n + 1;
            s->env = true;
            s->p = arena_alloc(&c->arena, (s->n + 1) * sizeof *s->p);
            s->mode = arena_alloc(&c->arena, s->n + 1);
            s->p[0] = type_borrow(c, TY_VOID, false);
            s->mode[0] = 0;
            for (uint32_t i = 0; i < n; i++) {
                uint8_t m = fnv_mode(g, in->fty, i);
                TypeId pt = type_fn_param(c, in->fty, i);
                s->p[i + 1] = m == SIG_MUT || m == SIG_BYREF ? type_borrow(c, pt, m == SIG_MUT) : pt;
                s->mode[i + 1] = m;
            }
            return true;
        }
        if (!b)
            return false;
        s->ret = b->locals.items[0].type;
        s->n = b->nparams;
        s->env = b->closure;
        s->p = arena_alloc(&c->arena, (s->n + 1) * sizeof *s->p);
        s->mode = arena_alloc(&c->arena, s->n + 1);
        for (uint32_t i = 0; i < s->n; i++) {
            const KirLocal *l = &b->locals.items[i + 1];
            s->p[i] = l->type;
            s->mode[i] = l->by_ref ? SIG_BYREF : l->by_pointer ? SIG_MUT : body_byptr(g, b, i + 1) ? SIG_BYPTR : 0;
        }
        return true;
    }
    }
}

/* The type in which function values and `dyn` tables pass parameter i:
 * by value for one passed by pointer, whose adapter passes its address
 * on. */
static TypeId sig_value_type(Cgen *g, const FnSig *s, uint32_t i)
{
    return s->mode[i] == SIG_BYREF ? type_elem(g->c, s->p[i]) : s->p[i];
}

static bool sig_void(Cgen *g, const FnSig *s)
{
    TypeId rt = repr(g, s->ret);
    return rt == TY_VOID || rt == TY_NEVER;
}

/* `R name(P, ...)`, without parameter names; `void name(R *, P, ...)`
 * for a result written through bhop_out (ret_byptr). */
static void emit_proto(Cgen *g, const FnSig *s, const char *name)
{
    if (s->ret_ptr) {
        emit(g, "void %s(", name);
        emit_ctype(g, s->ret);
        emit(g, " *__restrict__");
    } else {
        emit_ctype(g, s->ret);
        emit(g, " %s(", name);
        if (s->n == 0 && !s->track)
            emit(g, "void");
    }
    for (uint32_t i = 0; i < s->n; i++) {
        if (i || s->ret_ptr)
            emit(g, ", ");
        if (i == 0 && s->env) {
            emit(g, "void *");
        } else if (s->mode[i] == SIG_BYPTR) {
            emit_byptr_ctype(g, s->p[i]);
        } else {
            emit_held_ctype(g, s->p[i]);
        }
    }
    if (s->track)
        emit(g, "%sbhop_callsite", s->n || s->ret_ptr ? ", " : "");
    emit(g, ")");
}

/* The modes of the parameters of the function that direct callee f
 * (a KO_FN) is, as fn_sig gives them, or NULL. */
static const uint8_t *call_modes(Cgen *g, const KirOperand *f)
{
    if (f->kind != KO_FN || (decl_get(g->c, f->decl)->attrs & DA_EXTERN))
        return NULL;
    FnSig s;
    if (!fn_sig(g, f->inst, &s))
        return NULL;
    return s.mode;
}

/* The argument o for a parameter passed by pointer (SIG_BYPTR): the
 * address of its place, or of the place a forwarded temporary copies
 * (plan_forwards), as BHOP_ARG: the callee keeps no pointer to it past
 * the call (the result of a function can point at a parameter only when
 * that one is passed by reference, lower_param_by_ref), so the address
 * leaves the variable's C block planning (plan_scopes) and frame cells
 * as they are. A constant is put in a compound literal, which lives
 * until the end of the enclosing C block, after the call. */
static void emit_byptr_arg(Cgen *g, const KirOperand *o)
{
    if (o->kind == KO_COPY || o->kind == KO_MOVE) {
        const KirPlace *p = &o->place;
        if (g->fwd && p->base_kind == KB_LOCAL && !p->nproj && g->fwd[p->base])
            p = g->fwd[p->base];
        emit(g, "BHOP_ARG(");
        emit_place(g, p);
        emit(g, ")");
        return;
    }
    emit(g, "&((struct { ");
    emit_held_ctype(g, o->type);
    emit(g, " v; }){ ");
    emit_operand(g, o);
    emit(g, " }).v");
}

/* Whether parameter local l (1 ..) of body b is passed by pointer
 * (param_byptr), or is a borrowed parameter of a literal that its caller
 * lends no place to (fnv_mode). */
static bool body_byptr(Cgen *g, const KirBody *b, LocalId l)
{
    const KirLocal *lo = &b->locals.items[l];
    if (b->closure) {
        const KirInstance *in = &g->kp->instances.items[b->inst];
        return in->kind == KI_CLOSURE && in->fty && l >= 2 && l - 2 < type_fn_param_count(g->c, in->fty)
            && !lo->by_pointer && fnv_mode(g, in->fty, l - 2);
    }
    if (!b->fn || g->kp->instances.items[b->inst].kind != KI_FN)
        return false;
    return !lo->by_pointer && param_byptr(g, b->fn, l - 1, lo->type);
}

/* Whether body b writes its result through bhop_out (ret_byptr). */
static bool body_retptr(Cgen *g, const KirBody *b)
{
    FnSig s;
    return !b->closure && b->fn && g->kp->instances.items[b->inst].kind == KI_FN && fn_sig(g, b->inst, &s)
        && s.ret_ptr;
}

/* The signature of body b's definition, from its parameters. */
static void emit_signature(Cgen *g, const KirBody *b, const char *name)
{
    bool out = body_retptr(g, b);
    if (out) {
        emit(g, "void %s(", name);
        emit_ctype(g, b->locals.items[0].type);
        emit(g, " *__restrict__ bhop_out");
    } else {
        emit_ctype(g, b->locals.items[0].type);
        emit(g, " %s(", name);
        if (b->nparams == 0 && !g->track)
            emit(g, "void");
    }
    for (uint32_t i = 1; i <= b->nparams; i++) {
        if (i > 1 || out)
            emit(g, ", ");
        /* A closure's environment arrives as the `void *` of a bhop_fn. */
        if (i == 1 && b->closure) {
            emit(g, "void *bhop_env");
            continue;
        }
        if (body_byptr(g, b, i)) {
            emit_byptr_ctype(g, b->locals.items[i].type);
            emit(g, "bhop_p%u", i);
            continue;
        }
        emit_held_ctype(g, b->locals.items[i].type);
        emit(g, " _%u", i);
    }
    if (g->track)
        emit(g, "%sbhop_callsite bhop_tc", b->nparams || out ? ", " : "");
    emit(g, ")");
}

/* The number of KIR statements and blocks above which a function is too
 * long to optimize: its translation unit is then compiled without
 * optimization (CgRecord.long_fn). */
#define LONG_FUNCTION 4000

/* The largest frame estimate of a leaf function left without a stack
 * check (emit_stack_check). */
#define LEAF_FRAME 1024

/* The largest frame estimate that the reserve under the stack limit
 * covers, whose check is of the frame address alone (emit_stack_check). */
#define SMALL_FRAME 4096

/* Whether the C text of a body may call anything but the C compiler's
 * builtins (other than alloca), which run in the C library or inline and
 * never call back into BunnyHopper, and the runtime's panics: some name, or
 * a parenthesized or subscripted expression, followed by `(` that is not
 * one of those, a keyword or a constant's macro. Casts followed by a
 * parenthesis count as calls, which only keeps a check. Linear in the
 * text, as frame_addressed. */
static bool text_calls(const char *text, size_t len)
{
    static const char *const known[] = {
        "if", "while", "for", "switch", "return", "sizeof", "_Alignof", "BHOP_ARG",
        "UINT64_C", "INT64_C", "UINT32_C",
        "bhop_panic", "bhop_panic_str", "bhop_panic_index", "bhop_panic_slice",
    };
    for (size_t i = 0; i < len; i++) {
        char ch = text[i];
        if (ch == '"' || ch == '\'') {
            for (i++; i < len && text[i] != ch; i++)
                if (text[i] == '\\')
                    i++;
            continue;
        }
        if (ch == '/' && i + 1 < len && text[i + 1] == '*') {
            const char *e = i + 2 < len ? strstr(text + i + 2, "*/") : NULL;
            if (!e)
                return true;
            i = (size_t)(e - text) + 1;
            continue;
        }
        if (ch != '(')
            continue;
        size_t k = i;
        while (k > 0 && (text[k - 1] == ' ' || text[k - 1] == '\t'))
            k--;
        if (k == 0)
            continue;
        if (text[k - 1] == ')' || text[k - 1] == ']')
            return true;
        size_t e = k;
        while (k > 0 && (isalnum((unsigned char)text[k - 1]) || text[k - 1] == '_'))
            k--;
        size_t n = e - k;
        if (!n || isdigit((unsigned char)text[k]))
            continue;
        if (n > 10 && !strncmp(text + k, "__builtin_", 10)) {
            if (n >= 16 && !strncmp(text + k + 10, "alloca", 6))
                return true;
            continue;
        }
        bool ok = false;
        for (size_t j = 0; j < sizeof known / sizeof *known && !ok; j++)
            ok = strlen(known[j]) == n && !strncmp(text + k, known[j], n);
        if (!ok)
            return true;
    }
    return false;
}

/* A task's stack is checked on entry to every function (11.1): the frame,
 * estimated from its variables, must stay above bhop_stack_limit, under
 * which the runtime keeps a reserve to report `stack-overflow` in. The
 * report is located at the function's first statement: the check's line
 * and column, which the runtime reads from the line table on x86-64,
 * where the check passes no location (BHOP_STACK_CHECK).
 *
 * The estimate of a frame of up to SMALL_FRAME is 0: the frame address
 * itself must be above the limit, and the frame lies in the reserve, as
 * a leaf's below does (DESIGN.md 7.2). So nearly all checks are the same
 * and merge with those of the functions inlined with them.
 *
 * A leaf, a function that calls nothing (text_calls) and has no frame
 * record, whose estimate is at most LEAF_FRAME, has no check, as Go's
 * small leaf functions have none: its frame lies just below a checked
 * one's, or below C code the reserve covers, and the reserve under the
 * limit, 64 KiB, covers it and a panic it makes many times over
 * (DESIGN.md 7.13). A chain of unchecked frames is one long, so no
 * recursion escapes the checks. Inlined into a caller, it adds no check
 * either. A leaf is no safe point (spec 11.1). */
static void emit_stack_check(Cgen *g, const KirBody *b, bool leaf)
{
    if (g->neutral || !b->blocks.len)
        return;
    uint64_t est = 256;
    for (LocalId l = 0; l < b->locals.len; l++) {
        uint64_t size = 0, align = 0;
        TypeId t = repr(g, b->locals.items[l].type);
        if (t != TY_VOID && t != TY_NEVER && type_layout(g->c, t, &size, &align))
            est += size < ((uint64_t)1 << 32) ? size : ((uint64_t)1 << 32);
    }
    est -= g->scope_saved < est ? g->scope_saved : 0;
    if (leaf && est <= LEAF_FRAME)
        return;
    /* A small frame's estimate is 0, a larger one's rounded up, so that
     * the checks of a function and its inlined callees are the same and
     * merge (BHOP_STACK_CHECK). */
    est = est <= SMALL_FRAME ? 0 : (est + SMALL_FRAME - 1) & ~(uint64_t)(SMALL_FRAME - 1);
    const KirBlock *b0 = &b->blocks.items[0];
    Span sp = b0->stmts.len ? b0->stmts.items[0].span : b0->term.span;
    if (!sp.line)
        return;
    /* The column of the line the check is at (put_pinned), for the
     * runtime's report, which reads it from the line table. */
    if (sp.col && sp.file < g->c->files.len && !g->c->files.items[sp.file]->generated)
        emit(g, "#col %u\n", sp.col);
    emit(g, "    BHOP_STACK_CHECK%s(UINT64_C(%" PRIu64 "), ", est > INT32_MAX ? "_LARGE" : "", est);
    emit_loc(g, sp);
    emit(g, ");\n");
}

/* ---- Frame records (DESIGN.md 7.6) -------------------------------------------
 *
 * A task stopped by a contained panic (9.10) is unwound by the runtime
 * (_Unwind_ForcedUnwind), which runs the `cleanup` of every frame on its
 * stack. A body whose frame holds values to free keeps a record of
 * pointers to them: its owners with drop flags (while the flag is set),
 * _0 once assigned as a whole (bhop_r0). The cleanup, inlined, reads them and passes their values to
 * a cold function that frees them with free glue, which runs no `drop`:
 * no address leaves the function, so the record folds away and the
 * owners stay in registers. On the normal path it costs a test of the
 * thread's bhop_reaping at exit; a flag may still be set there (an optional left null, a value
 * copied into _0), which only a stop would read. */

/* The most values a frame record frees from an inlined cleanup
 * (DESIGN.md 6). */
enum { FRAME_INLINE_MAX = 32 };

/* True when the body is an intrinsic, whose runtime code cleans up. */
static bool intrinsic_body(Cgen *g, const KirBody *b)
{
    for (BlockId bb = 0; bb < b->blocks.len; bb++) {
        const KirBlock *blk = &b->blocks.items[bb];
        for (uint32_t i = 0; i < blk->stmts.len; i++)
            if (blk->stmts.items[i].kind == KS_RUNTIME
                && !strncmp(sym_text(&g->c->names, blk->stmts.items[i].format), "bhop_x:", 7))
                return true;
    }
    return false;
}

/* The glue freeing local l, or 0 when the frame record leaves it out. */
static uint32_t frame_glue(Cgen *g, const KirBody *b, LocalId l)
{
    const KirLocal *lo = &b->locals.items[l];
    if (l == 0 ? false : !lo->flag || (g->cold && g->cold[l]))
        return 0;
    TypeId t = repr(g, lo->type);
    if (t == TY_VOID || t == TY_NEVER)
        return 0;
    return part_glue(g, t);
}

/* Whether statement st may leave its frame by unwinding: a call, which
 * may block and be stopped, or a check that may panic (a contained panic
 * unwinds the panicking task too). A comparison, bitwise or wrapping
 * operation on scalars checks nothing. */
static bool stmt_may_unwind(Cgen *g, const KirBody *b, const KirStmt *st)
{
    switch (st->kind) {
    case KS_STORAGE_DEAD: case KS_TRACE:
        return false;
    case KS_ASSIGN:
        switch (st->rv.kind) {
        case KR_USE: case KR_AGGREGATE: case KR_OPT_SOME: case KR_OPT_NULL: case KR_OPT_IS_SOME:
        case KR_ERR_OK: case KR_ERR_FAIL: case KR_ERR_IS_ERR: case KR_LEN: case KR_REF:
        case KR_DISCRIMINANT: case KR_FN_VALUE: case KR_RANGE: case KR_DYN: case KR_DYN_UPCAST:
            return false;
        case KR_UNARY: case KR_BINARY: {
            uint32_t op = st->rv.op;
            bool safe = st->rv.kind == KR_UNARY
                        ? op == UOP_NOT || op == UOP_BITNOT || op >= UOP_COUNT_ONES
                        : (op >= BOP_EQ && op <= BOP_BIT_XOR) || op == BOP_BIT_AND || op == BOP_ADD_WRAP
                          || op == BOP_SUB_WRAP || op == BOP_MUL_WRAP || op == BOP_ROTATE_LEFT
                          || op == BOP_ROTATE_RIGHT;
            for (uint32_t i = 0; safe && i < st->rv.nops; i++) {
                TypeId t = repr(g, b->operands.items[st->rv.first_op + i].type);
                safe = type_is_numeric(t) || t == TY_BOOL || t == TY_CHAR
                       || (type_kind(g->c, t) == TY_ENUM && type_class(g->c, t) == TC_PLAIN);
            }
            return !safe;
        }
        default:
            return true;
        }
    default:
        return true;
    }
}

/* Whether a frame record is needed: some statement that may unwind runs
 * while a flag may be set (or _0 hold a value, when r0). A forward pass
 * over the flags that may be true, slot[l] numbering the owners' flags
 * (and _0, slot 0); hot[k] is set for each slot set at such a statement,
 * and an owner whose slot is not hot needs no cleanup on an unwind. The
 * first nprotected slots are owners needing cleanup; the rest track drop
 * flags even when their owners need no frame glue. A known-false drop of
 * such a temporary cannot unwind either. Long bodies keep the record
 * without the analysis, every slot hot. */
static bool frame_needed(Cgen *g, const KirBody *b, const uint32_t *fslot, uint32_t nslots,
                         uint32_t nprotected, bool r0, uint8_t *hot)
{
    uint32_t nb = b->blocks.len;
    memset(hot, 1, nslots);
    if (nb > LONG_FUNCTION / 4 || (uint64_t)nb * nslots > ((uint64_t)1 << 22))
        return true;
    uint8_t *in = calloc((size_t)nb * nslots, 1), *cur = calloc(nslots, 1);
    bool *seen = calloc(nb, sizeof *seen);
    if (!in || !cur || !seen) {
        free(in), free(cur), free(seen);
        return true;
    }
    /* Keep the final pass's dead-drop facts for emission too: otherwise
     * text_calls would count a drop that cannot run and retain a leaf's
     * stack check. Facts from an unsettled analysis are never used. */
    uint8_t **dead = arena_alloc(&g->body, nb * sizeof *dead);
    for (BlockId bb = 0; bb < nb; bb++)
        dead[bb] = arena_alloc(&g->body, b->blocks.items[bb].stmts.len + 1);
    memset(hot, 0, nslots);
    bool need = false, changed = true;
    seen[0] = true;
    for (int pass = 0; changed && pass < 64; pass++) {
        changed = false;
        for (BlockId bb = 0; bb < nb; bb++) {
            if (!seen[bb])
                continue;
            memcpy(cur, in + (size_t)bb * nslots, nslots);
            const KirBlock *blk = &b->blocks.items[bb];
            for (uint32_t i = 0; i < blk->stmts.len; i++) {
                const KirStmt *st = &blk->stmts.items[i];
                if (st->kind == KS_DROP) {
                    /* Destroys only if its flag is set, clearing it. */
                    uint32_t k = st->local ? fslot[st->local] : 0;
                    dead[bb][i] = st->local && k && !cur[k - 1];
                    if (dead[bb][i])
                        continue;
                    if (k)
                        cur[k - 1] = 0;
                    for (uint32_t j = 0; j < nprotected; j++)
                        if (cur[j])
                            need = true, hot[j] = 1;
                    continue;
                }
                if (stmt_may_unwind(g, b, st)) {
                    /* emit_preclear: moved owners stop owning first. */
                    uint32_t first = st->kind == KS_ASSIGN ? st->rv.first_op : st->first_op;
                    uint32_t n = st->kind == KS_ASSIGN ? st->rv.nops : st->nops;
                    for (uint32_t j = 0; j < n; j++) {
                        const KirOperand *o = &b->operands.items[first + j];
                        if (o->kind == KO_MOVE && o->place.base_kind == KB_LOCAL && !o->place.nproj
                            && b->locals.items[o->place.base].flag && fslot[b->locals.items[o->place.base].flag])
                            cur[fslot[b->locals.items[o->place.base].flag] - 1] = 0;
                    }
                    for (uint32_t j = 0; j < nprotected; j++)
                        if (cur[j])
                            need = true, hot[j] = 1;
                }
                if (st->kind != KS_ASSIGN || st->place.base_kind != KB_LOCAL || st->place.nproj)
                    continue;
                LocalId d = st->place.base;
                const KirRvalue *rv = &st->rv;
                const KirOperand *o0 = rv->nops ? &b->operands.items[rv->first_op] : NULL;
                if (fslot[d]) {
                    /* A flag: kir_push's constants, else unknown. */
                    bool v = true;
                    if (rv->kind == KR_USE && o0 && o0->kind == KO_CONST)
                        v = b->consts.items[o0->konst].mag != 0;
                    cur[fslot[d] - 1] = v;
                } else if (d == 0 && r0) {
                    cur[0] = 1;
                }
                if (rv->kind == KR_USE && o0 && o0->kind == KO_COPY && o0->place.base_kind == KB_LOCAL
                    && !o0->place.nproj && b->locals.items[o0->place.base].flag
                    && ((rv->flags & KRF_LASTUSE) || (d == 0 && r0 && !(rv->flags & KRF_RETAIN)))) {
                    uint32_t k = fslot[b->locals.items[o0->place.base].flag];
                    if (k)
                        cur[k - 1] = 0;
                }
            }
            const KirTerm *t = &blk->term;
            BlockId succ[2];
            uint32_t ns = 0;
            if (t->kind == KT_GOTO)
                succ[ns++] = t->target;
            else if (t->kind == KT_BRANCH)
                succ[ns++] = t->target, succ[ns++] = t->other;
            for (uint32_t k = 0; k < ns + (t->kind == KT_SWITCH ? t->cases.len + 1 : 0); k++) {
                BlockId to = k < ns ? succ[k]
                                    : (k - ns < t->cases.len ? t->cases.items[k - ns].target : t->other);
                uint8_t *dst = in + (size_t)to * nslots;
                for (uint32_t j = 0; j < nslots; j++)
                    if (cur[j] && !dst[j])
                        dst[j] = 1, changed = true;
                if (!seen[to])
                    seen[to] = true, changed = true;
            }
        }
    }
    if (changed) {
        need = true;                /* did not settle: keep the record */
        memset(hot, 1, nslots);
    } else if (!need) {
        /* Bodies keeping cleanup cells still use the guarded drops'
         * addresses to choose the owners' storage (frame_addressed).
         * Preserve that plan; only frameless bodies need these facts
         * to expose their leaf status. */
        g->dead_drops = dead;
    }
    free(in), free(cur), free(seen);
    return need;
}


/* A frame record's table frees owners of a type in it as often as this
 * by the type's glue, the rest by calls (emit_frame_cleanup). */
#define FREC_TABLE_MIN 4

/* The runtime function that frees an owner of glue id's type from a
 * frame record by its address, without a wrapper: a handle or a string.
 * NULL for other types. */
static const char *frec_leaf(Cgen *g, uint32_t id)
{
    TypeId t = repr(g, g->kp->drops.items[id].type);
    if (g->kp->drops.items[id].inst)
        return NULL;
    switch (type_kind(g->c, t)) {
    case TY_SHARED:
        return type_shared_indirect(g->c, t) ? NULL : "bhop_frec_ref";
    case TY_STR:
        return "bhop_frec_str";
    default:
        return NULL;
    }
}
/* Emits the record's type and cleanup before the body of `name`, and
 * sets g->frame and g->r0. */
static void emit_frame_cleanup(Cgen *g, const KirBody *b, const char *name, bool long_fn)
{
    g->frame = g->r0 = false;
    g->cold = NULL;
    g->dead_drops = NULL;
    if (g->neutral || !b->blocks.len || intrinsic_body(g, b))
        return;
    bool r0 = frame_glue(g, b, 0) != 0;
    {
        /* Is any owner set where the frame may unwind? */
        uint32_t *fslot = calloc(b->locals.len, sizeof *fslot);
        uint32_t nslots = 1;        /* slot 0: _0 */
        if (!fslot)
            return;
        for (LocalId l = 1; l < b->locals.len; l++)
            if (frame_glue(g, b, l))
                fslot[b->locals.items[l].flag] = ++nslots;
        uint32_t nprotected = nslots;
        for (LocalId l = 1; l < b->locals.len; l++)
            if (b->locals.items[l].is_flag && !fslot[l])
                fslot[l] = ++nslots;
        uint8_t *hot = calloc(nslots + 1, 1);
        bool need = (nprotected > 1 || r0)
                    && (!hot || frame_needed(g, b, fslot, nslots, nprotected, r0, hot));
        if (need && hot) {
            /* The owners the analysis found never set where the frame
             * may unwind: plain locals, out of the cells and the record. */
            g->cold = arena_alloc(&g->body, b->locals.len + 1);
            for (LocalId l = 1; l < b->locals.len; l++) {
                uint32_t k = fslot[b->locals.items[l].flag];
                g->cold[l] = frame_glue(g, b, l) && k && !hot[k - 1];
            }
        }
        free(hot), free(fslot);
        if (!need)
            return;
    }
    g->frame = true;
    g->r0 = r0;
    uint32_t nowned = 0;
    for (LocalId l = 0; l < b->locals.len; l++)
        nowned += frame_glue(g, b, l) != 0;
    g->fflag = arena_alloc(&g->c->arena, (nowned + 1) * sizeof *g->fflag);
    g->nfflag = 0;
    for (LocalId l = 1; l < b->locals.len; l++)
        if (frame_glue(g, b, l))
            g->fflag[g->nfflag++] = b->locals.items[l].flag;
    /* With --opt=debug, always cells, which keep each owner a variable of
     * its own (debug_names); a record's field is not one. */
    if ((!long_fn && nowned <= FRAME_INLINE_MAX) || g->c->opt_debug) {
        g->cells = true;            /* emit_frame_cells, once the body is known */
        return;
    }
    /* Many owners, or a long body: the owners and their flags live in a
     * record, linked into the thread's chain (bhop_frecs) on entry and
     * unlinked at each return; a stop's unwind frees what it holds.
     * Inlined cleanups would keep every owner live to every exit, and
     * the C compiler's variable tracking is variables times blocks
     * (DESIGN.md 6); the owners then live in memory, which a long body,
     * not optimized, does anyway. `#define _N bhop_fr.oN` makes the body
     * use them. */
    emit(g, "\nstruct kfr_%s { bhop_frec h;", name);
    uint8_t *fseen = calloc(b->locals.len + 1, 1);
    for (LocalId l = 0; l < b->locals.len; l++) {
        if (!frame_glue(g, b, l))
            continue;
        emit(g, " ");
        emit_ctype(g, b->locals.items[l].type);
        /* A result written through bhop_out: a pointer to it. */
        emit(g, l == 0 && g->ret_ptr ? " *o%u;" : " o%u;", l);
        uint32_t f = l ? b->locals.items[l].flag : 0;
        if (!fseen || !fseen[f])
            emit(g, " bool f%u;", f);
        if (fseen)
            fseen[f] = 1;
    }
    free(fseen);
    /* What to free is mostly a table, not code: a long body's record
     * holds thousands of owners, and a call each made the C compiler's
     * register allocation of kfs_ cost as much as the body's. A table
     * names glue by pointer, a wrapper function per type, so a type of
     * few owners here is freed by a call; references and strings by the
     * runtime (frec_leaf). The order does not matter: free glue runs no
     * `drop`. */
    emit(g, " };\nstatic void kfs_%s(bhop_frec *h)", name);
    {
        char cn[256];
        snprintf(cn, sizeof cn, "kfs_%s", name);
        emit_sym(g, cn, helper_sym(g, ".cleanup"));
    }
    emit(g, ";\nstatic BHOP_UNOPT __attribute__((noinline, cold)) void kfs_%s(bhop_frec *h)\n{\n"
         "    struct kfr_%s *r = (struct kfr_%s *)h;\n"
         "    static const bhop_frdesc d[] = {\n", name, name, name);
    uint32_t ndrops = g->kp->drops.len;
    uint32_t *uses = calloc(ndrops + 1, sizeof *uses);
    for (LocalId l = 0; uses && l < b->locals.len; l++) {
        uint32_t id = frame_glue(g, b, l);
        if (id && id <= ndrops)
            uses[id]++;
    }
    uint32_t nd = 0;
    for (LocalId l = b->locals.len; l-- > 0;) {
        uint32_t id = frame_glue(g, b, l);
        const char *leaf = id ? frec_leaf(g, id) : NULL;
        if (!id || (l == 0 && g->ret_ptr) || (!leaf && (!uses || id > ndrops || uses[id] < FREC_TABLE_MIN)))
            continue;
        emit(g, "        { __builtin_offsetof(struct kfr_%s, o%u), __builtin_offsetof(struct kfr_%s, f%u), %s },\n",
             name, l, name, l ? b->locals.items[l].flag : 0, leaf ? leaf : glue_ref(g, CK_FREEV, id));
        nd++;
    }
    emit(g, "        { 0, 0, 0 }\n    };\n    bhop_frec_free(h, d, %u);\n", nd);
    for (LocalId l = b->locals.len; l-- > 0;) {
        uint32_t id = frame_glue(g, b, l);
        if (id && l == 0 && g->ret_ptr)
            emit(g, "    if (r->f0) %s(r->o0);\n", glue_ref(g, CK_FREE, id));
        else if (id && !frec_leaf(g, id) && uses && id <= ndrops && uses[id] < FREC_TABLE_MIN)
            emit(g, "    if (r->f%u) %s(&r->o%u);\n", l ? b->locals.items[l].flag : 0,
                 glue_ref(g, CK_FREE, id), l);
    }
    free(uses);
    emit(g, "}\n");
}

/* ---- Frame cells -------------------------------------------------------------
 *
 * A body with few owners to free keeps one cell per owner, each with its
 * own inlined cleanup, so that nothing escapes on the normal path: the C
 * compiler keeps an owner in registers only while no address of it
 * leaves the function, and folds a load through a pointer to a local only
 * sometimes (gcc -O1 does not, once the pointer was stored in a record).
 * An owner whose address the body takes anyway is in memory already: its
 * cell holds pointers to it and to its flag. Any other owner, and its
 * flag, live in the cell itself, a struct of the two, which the compiler
 * splits back into scalars: `#define _N bhop_vN.o` and `#define _F
 * bhop_vN.f` make the body use it. A cleanup copies the value before it
 * passes its address to the cold free, so that the cell's address stays
 * inside the function. */

/* Marks in addr the locals whose address the body text takes, other than
 * for a destruction (drop glue and string releases, which are inlined). */
static void frame_addressed(const char *text, size_t len, uint8_t *addr, uint32_t nlocals)
{
    for (size_t i = 0; i + 2 < len; i++) {
        if (text[i] != '&' || text[i + 1] != '_' || !isdigit((unsigned char)text[i + 2]))
            continue;
        size_t j = i + 2;
        uint64_t n = 0;
        while (j < len && isdigit((unsigned char)text[j]) && n < UINT32_MAX)
            n = n * 10 + (uint64_t)(text[j++] - '0');
        if (j < len && (isalnum((unsigned char)text[j]) || text[j] == '_'))
            continue;
        if (i > 0 && text[i - 1] == '(') {
            size_t k = i - 1;
            while (k > 0 && (isalnum((unsigned char)text[k - 1]) || text[k - 1] == '_'))
                k--;
            size_t idl = i - 1 - k;
            if ((idl > 6 && !strncmp(text + k, "kdrop_", 6))
                || (idl == 15 && !strncmp(text + k, "bhop_str_retain", 15))
                || (idl == 16 && !strncmp(text + k, "bhop_str_release", 16)))
                continue;
        }
        if (n < nlocals)
            addr[n] = 1;
    }
}

/* The cells' types and cleanups, before the body of `name`. An owner
 * sharing its flag with another one gets pointers too. */
static void emit_frame_cells(Cgen *g, const KirBody *b, const char *name, uint8_t *addr)
{
    uint8_t *seen = calloc(b->locals.len + 1, 1);
    for (LocalId l = 0; l < b->locals.len; l++) {
        uint32_t id = frame_glue(g, b, l);
        if (!id)
            continue;
        uint32_t f = l ? b->locals.items[l].flag : 0;
        if (l && (!seen || f >= b->locals.len || seen[f] || addr[f] || frame_glue(g, b, f)))
            addr[l] = 1;
        else if (l && seen)
            seen[f] = 1;
        char role[32];
        snprintf(role, sizeof role, ".cleanup#%u", l);
        for (int def = 0; def < 2; def++) {
            emit(g, "%sstatic __attribute__((noinline, cold)) void kfp_%s_%u(", def ? "" : "\n", name, l);
            emit_ctype(g, b->locals.items[l].type);
            if (!def) {
                emit(g, " *v)");
                char cn[256];
                snprintf(cn, sizeof cn, "kfp_%s_%u", name, l);
                emit_sym(g, cn, helper_sym(g, role));
                emit(g, ";\n");
            }
        }
        emit(g, " *v) { %s(v); }\n", glue_ref(g, CK_FREE, id));
        if (addr[l]) {
            emit(g, "struct kpp_%s_%u { ", name, l);
            emit_ctype(g, b->locals.items[l].type);
            emit(g, " *o; bool *f; };\nstatic inline __attribute__((always_inline)) void "
                 "kcp_%s_%u(struct kpp_%s_%u *r)\n{\n"
                 "    if (__builtin_expect(*r->f, 0) && bhop_reaping)\n        kfp_%s_%u(r->o);\n}\n",
                 name, l, name, l, name, l);
        } else {
            emit(g, "struct kfo_%s_%u { ", name, l);
            emit_ctype(g, b->locals.items[l].type);
            emit(g, " o; bool f; };\nstatic inline __attribute__((always_inline)) void "
                 "kco_%s_%u(struct kfo_%s_%u *r)\n{\n"
                 "    if (__builtin_expect(r->f, 0) && bhop_reaping) {\n        ", name, l, name, l);
            emit_ctype(g, b->locals.items[l].type);
            emit(g, " v = r->o;\n        kfp_%s_%u(&v);\n    }\n}\n", name, l);
        }
    }
    free(seen);
}

/* Whether local l lives in a value cell (emit_frame_cells): an owner
 * whose address is not taken, or such an owner's flag (cell_of). */
static LocalId cell_of(Cgen *g, const KirBody *b, const uint8_t *addr, LocalId l)
{
    if (g->frame && !g->cells)
        return frame_glue(g, b, l) ? l : UINT32_MAX;
    if (!g->cells || !addr)
        return UINT32_MAX;
    if (frame_glue(g, b, l) && !addr[l])
        return l;
    return UINT32_MAX;
}

/* The macros that make the body use the owners and flags of the cells
 * (addr) or of the record (the formats of its fields). */
static void frame_defines(Cgen *g, const KirBody *b, const uint8_t *addr, const char *ofmt, const char *ffmt)
{
    uint8_t *fseen = calloc(b->locals.len + 1, 1);
    for (LocalId l = 0; l < b->locals.len; l++) {
        if (!frame_glue(g, b, l) || (addr && addr[l]))
            continue;
        uint32_t f = l ? b->locals.items[l].flag : 0;
        bool dup = !fseen || fseen[f];
        if (fseen)
            fseen[f] = 1;
        if (l == 0 && g->ret_ptr) {
            /* _0 is `(*bhop_out)`; the record points at it. */
            emit(g, "#define bhop_r0 ");
            emit(g, ffmt ? ffmt : "bhop_v%u.f", 0);
            emit(g, "\n");
            continue;
        }
        emit(g, "#define _%u ", l);
        if (ofmt)
            emit(g, ofmt, l);
        else
            emit(g, "bhop_v%u.o", l);
        if (ffmt && dup)
            ;                       /* a flag shared by two owners, defined already */
        else if (l)
            emit(g, "\n#define _%u ", f);
        else
            emit(g, "\n#define bhop_r0 ");
        if (!(ffmt && dup)) {
            if (ffmt)
                emit(g, ffmt, f);
            else
                emit(g, "bhop_v%u.f", l);
        }
        emit(g, "\n");
    }
    free(fseen);
}

static void frame_undefs(Cgen *g, const KirBody *b, const uint8_t *addr)
{
    uint8_t *fseen = calloc(b->locals.len + 1, 1);
    for (LocalId l = 0; l < b->locals.len; l++) {
        if (!frame_glue(g, b, l) || (addr && addr[l]))
            continue;
        uint32_t f = l ? b->locals.items[l].flag : 0;
        if (l || !g->ret_ptr)
            emit(g, "#undef _%u\n", l);
        if (fseen && fseen[f])
            continue;
        if (fseen)
            fseen[f] = 1;
        if (l)
            emit(g, "#undef _%u\n", f);
        else
            emit(g, "#undef bhop_r0\n");
    }
    free(fseen);
}

/* Declares the record or the cells, after the locals. */
static void emit_frame_decl(Cgen *g, const KirBody *b, const char *name, const uint8_t *addr)
{
    if (!g->frame)
        return;
    if (!g->cells) {
        emit(g, "    struct kfr_%s bhop_fr;\n    bhop_fr.h.next = bhop_frecs;\n    bhop_fr.h.free = kfs_%s;\n"
             "    bhop_fr.h.frame = __builtin_frame_address(0);\n", name, name);
        uint8_t *fseen = calloc(b->locals.len + 1, 1);
        for (LocalId l = 0; l < b->locals.len; l++) {
            if (!frame_glue(g, b, l))
                continue;
            uint32_t f = l ? b->locals.items[l].flag : 0;
            if (!fseen || !fseen[f])
                emit(g, "    bhop_fr.f%u = 0;\n", f);
            if (fseen)
                fseen[f] = 1;
            if (l >= 1 && l <= b->nparams)
                emit(g, "    bhop_fr.o%u = _%u;\n", l, l);
            else if (l == 0 && g->ret_ptr)
                emit(g, "    bhop_fr.o0 = bhop_out;\n");
        }
        free(fseen);
        emit(g, "    bhop_frecs = &bhop_fr.h;\n");
        frame_defines(g, b, NULL, "bhop_fr.o%u", "bhop_fr.f%u");
        return;
    }
    if (g->r0 && addr[0])
        emit(g, "    bool bhop_r0 = 0;\n");
    for (LocalId l = 0; l < b->locals.len; l++) {
        if (!frame_glue(g, b, l))
            continue;
        if (g->scoped && g->scoped[l])
            continue;
        if (addr[l]) {
            emit(g, "    struct kpp_%s_%u bhop_p%u __attribute__((cleanup(kcp_%s_%u))) = { &_%u, ", name, l, l,
                 name, l, l);
            if (l)
                emit(g, "&_%u };\n", b->locals.items[l].flag);
            else
                emit(g, "&bhop_r0 };\n");
            continue;
        }
        emit(g, "    struct kfo_%s_%u bhop_v%u __attribute__((cleanup(kco_%s_%u)));\n    bhop_v%u.f = 0;\n", name,
             l, l, name, l, l);
        if (l >= 1 && l <= b->nparams)
            emit(g, "    bhop_v%u.o = _%u;\n", l, l);
    }
    frame_defines(g, b, addr, NULL, NULL);
}

static void emit_frame_undef(Cgen *g, const KirBody *b, const uint8_t *addr)
{
    if (!g->frame)
        return;
    frame_undefs(g, b, g->cells ? addr : NULL);
}

/* ---- Scopes of temporaries (DESIGN.md 6) --------------------------------------
 *
 * gcc gives every variable declared in a function's outermost block a
 * stack slot of its own: it shares slots only between variables of
 * disjoint C blocks. A body whose temporaries were all declared at the
 * top took the sum of them, so a `match` of many arms took the stack of
 * all its arms on every call. plan_scopes declares a temporary in a C
 * block around the blocks of KIR that name it, when that keeps its value:
 * the blocks from the first that names it to the last (in the order
 * emitted), when no path enters them with the value live, other than
 * through the first, and none enters the first so (a block's label is
 * before its brace, so a jump to it leaves the scope). A larger C block
 * around them keeps the value too. A value that may point into another
 * local (a second-class value: a borrow, slice, `dyn`, closure, view
 * struct) keeps what it may point into declared as long as itself: the
 * locals named in one statement with such a value are declared at least
 * as long as the values that may point, which all share one extent.
 * Owners take their flags along; a cell (emit_frame_cells), whose
 * cleanup a stop's unwind runs, goes only into a C block entered only at
 * its first label, where its flag is cleared. A body that makes raw
 * pointers, calls C or starts tasks keeps every variable at the top.
 * Bound: linear in the text, plus each value's extent in blocks, and
 * only below LONG_FUNCTION. */

typedef struct CgScope {
    BlockId lo, hi;
    uint32_t parent;            /* index + 1 of the enclosing one, 0: the function */
    uint32_t first, last;       /* its locals + 1, chained by CgScopes.next */
    uint64_t size;              /* bytes declared in it */
    int8_t single;              /* entered only at lo; -1: not known yet */
} CgScope;

typedef struct CgScopes {
    uint32_t *sc;               /* per local: its scope's index + 1, or 0 */
    uint32_t *next;
    uint8_t *kind;              /* per local: SK_* */
    CgScope *s;
    uint32_t n;
    uint64_t saved;             /* the frame estimate's reduction */
} CgScopes;

enum { SK_NONE, SK_TEMP, SK_OWNER, SK_CELL, SK_FLAG };

typedef struct CgMention {
    BlockId bb;
    LocalId l;
    bool ue, kill;              /* read before it is assigned; assigned as a whole */
} CgMention;

typedef struct CgUnit {
    LocalId l;
    BlockId lo, hi;
    uint64_t size;
} CgUnit;

static int unit_order(const void *a, const void *b)
{
    const CgUnit *x = a, *y = b;
    if (x->lo != y->lo)
        return x->lo < y->lo ? -1 : 1;
    if (x->hi != y->hi)
        return x->hi > y->hi ? -1 : 1;
    return x->l < y->l ? -1 : x->l > y->l;
}

static bool ident_char(char ch)
{
    return isalnum((unsigned char)ch) || ch == '_';
}

/* Appends to *m the locals that text[from, to) names (`_N`), each once
 * per mark, and sets taken[N] to mark for those whose address it takes. */
static bool scan_names(const char *t, long from, long to, uint32_t nlocals, uint32_t *stamp, uint32_t *taken,
                       uint32_t mark, uint32_t **m, uint32_t *n, uint32_t *cap)
{
    for (long i = from; i + 1 < to; i++) {
        if (t[i] != '_' || !isdigit((unsigned char)t[i + 1]) || (i > 0 && ident_char(t[i - 1])))
            continue;
        long at = i, j = i + 1;
        uint64_t v = 0;
        while (j < to && isdigit((unsigned char)t[j]) && v < UINT32_MAX)
            v = v * 10 + (uint64_t)(t[j++] - '0');
        i = j - 1;
        if ((j < to && ident_char(t[j])) || v >= nlocals)
            continue;
        if (at > 0 && t[at - 1] == '&')
            taken[v] = mark;
        if (stamp[v] == mark)
            continue;
        stamp[v] = mark;
        if (*n == *cap) {
            uint32_t nc = *cap ? *cap * 2 : 64;
            uint32_t *nm = realloc(*m, nc * sizeof *nm);
            if (!nm)
                return false;
            *m = nm, *cap = nc;
        }
        (*m)[(*n)++] = (uint32_t)v;
    }
    return true;
}

static bool place_names(const KirBody *b, const KirPlace *p, LocalId l)
{
    if (p->base_kind == KB_LOCAL && p->base == l)
        return true;
    for (uint32_t i = 0; i < p->nproj; i++) {
        const KirProj *pj = &b->projs.items[p->first_proj + i];
        if (pj->kind == KP_INDEX && pj->a == l)
            return true;
    }
    return false;
}

/* The local that st assigns as a whole without reading it, or
 * UINT32_MAX. */
static LocalId whole_def(const KirBody *b, const KirStmt *st)
{
    if (st->kind != KS_ASSIGN || st->place.base_kind != KB_LOCAL || st->place.nproj)
        return UINT32_MAX;
    LocalId d = st->place.base;
    if (place_names(b, &st->rv.place, d))
        return UINT32_MAX;
    for (uint32_t i = 0; i < st->rv.nops; i++) {
        const KirOperand *o = &b->operands.items[st->rv.first_op + i];
        if ((o->kind == KO_COPY || o->kind == KO_MOVE) && place_names(b, &o->place, d))
            return UINT32_MAX;
    }
    return d;
}

static bool ptr_type(Cgen *g, TypeId t)
{
    t = repr(g, t);
    TypeKind k = type_kind(g->c, t);
    if (k == TY_OPTIONAL)
        k = type_kind(g->c, repr(g, type_elem(g->c, t)));
    return k == TY_PTR || k == TY_CSTR || k == TY_EXTFN;
}

/* Whether the body keeps every variable at the top: it makes raw
 * pointers, whose targets nothing follows, calls C, or lends to tasks. */
static bool scopes_unsafe(Cgen *g, const KirBody *b)
{
    Compiler *c = g->c;
    for (LocalId l = 0; l < b->locals.len; l++)
        if (ptr_type(g, b->locals.items[l].type))
            return true;
    for (BlockId bb = 0; bb < b->blocks.len; bb++) {
        const KirBlock *blk = &b->blocks.items[bb];
        for (uint32_t i = 0; i < blk->stmts.len; i++) {
            const KirStmt *st = &blk->stmts.items[i];
            if (st->kind == KS_RUNTIME && !strncmp(sym_text(&c->names, st->format), "bhop_task_", 10))
                return true;
            if (st->kind != KS_ASSIGN)
                continue;
            const KirRvalue *rv = &st->rv;
            const KirOperand *o0 = rv->nops ? &b->operands.items[rv->first_op] : NULL;
            switch (rv->kind) {
            case KR_CAST:
                if (ptr_type(g, rv->type) || (o0 && ptr_type(g, o0->type)))
                    return true;
                break;
            case KR_BUF:
                if (rv->op == KB_RAW_SLICE)
                    return true;
                break;
            case KR_MANAGED:
                if (rv->op == KM_RAW_PEEK)
                    return true;
                break;
            case KR_CALL:
                if (rv->flags & KRF_SPAWN)
                    return true;
                if (o0 && o0->kind == KO_FN && o0->decl < c->prog->decls.len
                    && (decl_get(c, o0->decl)->attrs & DA_EXTERN))
                    return true;
                if (o0 && o0->kind != KO_FN && ptr_type(g, o0->type))
                    return true;
                break;
            default:
                break;
            }
        }
    }
    return false;
}

static uint32_t uf_find(uint32_t *p, uint32_t x)
{
    while (p[x] != x) {
        p[x] = p[p[x]];
        x = p[x];
    }
    return x;
}

/* Whether no block of s but its first has a predecessor outside it. */
static bool scope_single(const CgScope *s, const uint32_t *pfirst, const BlockId *preds)
{
    for (BlockId bb = s->lo + 1; bb <= s->hi; bb++)
        for (uint32_t i = pfirst[bb]; i < pfirst[bb + 1]; i++)
            if (preds[i] < s->lo || preds[i] > s->hi)
                return false;
    return true;
}

static bool grow(void **v, uint32_t *cap, uint32_t n, size_t size)
{
    if (n < *cap)
        return true;
    uint32_t nc = *cap ? *cap * 2 : 256;
    void *nv = realloc(*v, (size_t)nc * size);
    if (!nv)
        return false;
    *v = nv, *cap = nc;
    return true;
}

static uint32_t term_nsucc(const KirTerm *t)
{
    switch (t->kind) {
    case KT_GOTO:
        return 1;
    case KT_BRANCH:
        return 2;
    case KT_SWITCH:
        return t->cases.len + 1;
    default:
        return 0;
    }
}

static BlockId term_succ(const KirTerm *t, uint32_t i)
{
    if (t->kind == KT_SWITCH)
        return i < t->cases.len ? t->cases.items[i].target : t->other;
    return i ? t->other : t->target;
}

/* Reorders the first n blocks of order, a reverse postorder from the
 * entry (pos its inverse), into a preorder of their dominator tree, each
 * block's children in reverse postorder. Then the blocks a block
 * dominates follow it together, and an edge into them from elsewhere
 * goes to that block: with --opt=debug, the blocks of a binding's scope,
 * its early exits' cleanups included, are one stretch of the text, which
 * a C block can enclose (debug_scopes). Dominators by Cooper, Harvey and
 * Kennedy's iteration over the reverse postorder, which a CFG without
 * `goto` (reducible) settles in a few passes. */
static bool dom_order(const KirBody *b, BlockId *order, uint32_t *pos, uint32_t n)
{
    uint32_t nb = b->blocks.len;
    uint32_t *idom = malloc((n + 1) * sizeof *idom), *npred = calloc(n + 2, sizeof *npred);
    uint32_t *preds = NULL, *kids = NULL, *kbase = calloc(n + 2, sizeof *kbase), *st = NULL;
    BlockId *out = NULL;
    bool ok = false;
    if (!idom || !npred || !kbase)
        goto done;
    /* Predecessors by reverse-postorder index, in CSR form. */
    for (uint32_t i = 0; i < n; i++) {
        const KirTerm *t = &b->blocks.items[order[i]].term;
        for (uint32_t k = 0; k < term_nsucc(t); k++) {
            BlockId sb = term_succ(t, k);
            if (sb < nb && pos[sb] < n)
                npred[pos[sb] + 1]++;
        }
    }
    for (uint32_t i = 0; i < n; i++)
        npred[i + 1] += npred[i];
    preds = malloc((npred[n] + 1) * sizeof *preds);
    if (!preds)
        goto done;
    for (uint32_t i = 0; i < n; i++) {
        const KirTerm *t = &b->blocks.items[order[i]].term;
        for (uint32_t k = 0; k < term_nsucc(t); k++) {
            BlockId sb = term_succ(t, k);
            if (sb < nb && pos[sb] < n)
                preds[npred[pos[sb]] + kbase[pos[sb]]++] = i;
        }
    }
    for (uint32_t i = 0; i < n; i++)
        idom[i] = UINT32_MAX;
    idom[0] = 0;
    for (bool changed = true; changed;) {
        changed = false;
        for (uint32_t i = 1; i < n; i++) {
            uint32_t d = UINT32_MAX;
            for (uint32_t k = npred[i]; k < npred[i + 1]; k++) {
                uint32_t q = preds[k];
                if (idom[q] == UINT32_MAX)
                    continue;
                if (d == UINT32_MAX) {
                    d = q;
                    continue;
                }
                uint32_t x = q;
                while (x != d) {
                    while (x > d)
                        x = idom[x];
                    while (d > x)
                        d = idom[d];
                }
            }
            if (d != idom[i]) {
                idom[i] = d;
                changed = true;
            }
        }
    }
    /* Children in CSR form, in reverse postorder; then the preorder. */
    memset(kbase, 0, (n + 2) * sizeof *kbase);
    for (uint32_t i = 1; i < n; i++)
        kbase[idom[i] + 1]++;
    for (uint32_t i = 0; i < n; i++)
        kbase[i + 1] += kbase[i];
    kids = malloc((n + 1) * sizeof *kids);
    st = malloc((n + 1) * sizeof *st);
    out = malloc((n + 1) * sizeof *out);
    if (!kids || !st || !out)
        goto done;
    memset(npred, 0, (n + 2) * sizeof *npred);
    for (uint32_t i = 1; i < n; i++)
        kids[kbase[idom[i]] + npred[idom[i]]++] = i;
    uint32_t sp = 0, m = 0;
    st[sp++] = 0;
    while (sp) {
        uint32_t i = st[--sp];
        out[m++] = order[i];
        for (uint32_t k = kbase[i + 1]; k-- > kbase[i];)
            st[sp++] = kids[k];
    }
    if (m != n)
        goto done;
    memcpy(order, out, n * sizeof *order);
    for (uint32_t i = 0; i < n; i++)
        pos[order[i]] = i;
    ok = true;
done:
    free(idom), free(npred), free(preds), free(kids), free(kbase), free(st), free(out);
    return ok;
}

/* The order to write the blocks of b in: the reverse postorder of a
 * depth-first walk from the entry, which keeps the blocks of a branch
 * (a `match` arm, an `if`'s side) together, before where they join, or
 * with --opt=debug its dominator-tree order (dom_order); then the
 * *nreach blocks it reaches, the blocks it does not reach. pos is its
 * inverse. */
static bool block_order(const KirBody *b, BlockId *order, uint32_t *pos, uint32_t *nreach, bool dom)
{
    uint32_t nb = b->blocks.len, n = 0;
    BlockId *st = malloc((nb + 1) * sizeof *st);
    uint32_t *si = malloc((nb + 1) * sizeof *si);
    uint8_t *seen = calloc(nb + 1, 1);
    if (!st || !si || !seen) {
        free(st), free(si), free(seen);
        return false;
    }
    uint32_t sp = 0;
    st[sp] = 0, si[sp++] = 0, seen[0] = 1;
    while (sp) {
        BlockId bb = st[sp - 1];
        const KirTerm *t = &b->blocks.items[bb].term;
        if (si[sp - 1] < term_nsucc(t)) {
            BlockId s = term_succ(t, si[sp - 1]++);
            if (s < nb && !seen[s]) {
                seen[s] = 1;
                st[sp] = s, si[sp++] = 0;
            }
            continue;
        }
        order[n++] = bb;            /* postorder, reversed below */
        sp--;
    }
    for (uint32_t i = 0; i < n / 2; i++) {
        BlockId x = order[i];
        order[i] = order[n - 1 - i], order[n - 1 - i] = x;
    }
    *nreach = n;
    for (BlockId bb = 0; bb < nb; bb++)
        if (!seen[bb])
            order[n++] = bb;
    for (uint32_t i = 0; i < nb; i++)
        pos[order[i]] = i;
    free(st), free(si), free(seen);
    if (dom)
        (void)dom_order(b, order, pos, *nreach);
    return true;
}

/* Plans the C blocks of the variables of body b, whose blocks' text is
 * text, written in order (pos its inverse): block bb's statements start
 * at soff[sbase[bb] + i], its terminator at soff[sbase[bb] + n], and it
 * ends at bend[bb]. The scopes' lo and hi are positions in order. The
 * blocks after the first nreach are unreachable, and not written when
 * any variable is scoped. False when every variable stays at the top. */
/* Widens [*lo, *hi] to every position where drop flag f may be set: on
 * entry, or after a statement in the block sets it. A flag is cleared by
 * an assignment of false and by a drop it guards; any other assignment
 * may set it. */
static bool cell_extent(const KirBody *b, const BlockId *order, const uint32_t *pos, uint32_t nreach,
                        LocalId f, BlockId *lo, BlockId *hi)
{
    uint8_t *gen = malloc(nreach + 1), *in = calloc(nreach + 1, 1), *any = calloc(nreach + 1, 1);
    uint32_t *work = malloc((nreach + 1) * sizeof *work);
    bool ok = gen && in && any && work;
    if (ok) {
        uint32_t nw = 0;
        for (BlockId p = 0; p < nreach; p++) {
            const KirBlock *blk = &b->blocks.items[order[p]];
            uint8_t st = 2;     /* 0 clear, 1 set, 2 as on entry */
            for (uint32_t i = 0; i < blk->stmts.len; i++) {
                const KirStmt *s = &blk->stmts.items[i];
                if (s->kind == KS_DROP && s->local == f) {
                    st = 0;
                } else if (s->kind == KS_ASSIGN && s->place.base_kind == KB_LOCAL && s->place.base == f) {
                    const KirOperand *o = s->rv.kind == KR_USE && s->rv.nops == 1
                        ? &b->operands.items[s->rv.first_op] : NULL;
                    bool clear = o && o->kind == KO_CONST && !b->consts.items[o->konst].mag;
                    st = clear ? 0 : 1;
                    if (!clear)
                        any[p] = 1;
                }
            }
            gen[p] = st;
            if (st == 1)
                work[nw++] = p;
        }
        while (nw) {
            BlockId p = work[--nw];
            const KirTerm *t = &b->blocks.items[order[p]].term;
            for (uint32_t i = 0; i < term_nsucc(t); i++) {
                uint32_t q = pos[term_succ(t, i)];
                if (q >= nreach || in[q])
                    continue;
                in[q] = 1;
                if (gen[q] == 2)
                    work[nw++] = q;
            }
        }
        for (BlockId p = 0; p < nreach; p++)
            if (in[p] || any[p]) {
                *lo = *lo < p ? *lo : p;
                *hi = *hi > p ? *hi : p;
            }
    }
    free(gen), free(in), free(any), free(work);
    return ok;
}

static bool plan_scopes(Cgen *g, const KirBody *b, const char *text, const long *bend, const long *soff,
                        const uint32_t *sbase, const BlockId *order, const uint32_t *pos, uint32_t nreach,
                        const uint8_t *addr, CgScopes *out)
{
    Compiler *c = g->c;
    uint32_t nl = b->locals.len, nb = b->blocks.len;
    memset(out, 0, sizeof *out);
    if (g->neutral || !nb || !nl || scopes_unsafe(g, b))
        return false;
    bool ok = false;
    uint8_t *kind = calloc(nl, 1), *mp = calloc(nl, 1), *pass = calloc(nl, 1), *pin = calloc(nl, 1);
    uint32_t *nown = calloc(nl, sizeof(uint32_t)), *stamp = calloc(nl, sizeof(uint32_t));
    uint32_t *bstamp = calloc(nl, sizeof(uint32_t)), *bidx = calloc(nl, sizeof(uint32_t));
    uint32_t *taken = calloc(nl, sizeof(uint32_t));
    uint8_t *cpin = calloc(nl, 1), *assigned = calloc(nl, 1);
    uint32_t *uf = malloc(nl * sizeof(uint32_t)), *mfirst = calloc(nl + 1, sizeof(uint32_t));
    BlockId *ilo = malloc(nl * sizeof(BlockId)), *ihi = malloc(nl * sizeof(BlockId));
    BlockId *clo = malloc(nl * sizeof(BlockId)), *chi = malloc(nl * sizeof(BlockId));
    uint32_t *pfirst = calloc(nb + 2, sizeof(uint32_t)), *bvis = calloc(nb, sizeof(uint32_t));
    uint32_t *bkill = calloc(nb, sizeof(uint32_t)), *work = malloc((nb + 1) * sizeof(uint32_t));
    uint64_t *pathv = NULL;
    BlockId *preds = NULL;
    CgMention *ms = NULL, *sorted = NULL;
    uint32_t nms = 0, cms = 0;
    uint32_t *m = NULL, nm = 0, cm = 0;
    uint32_t (*links)[2] = NULL;
    uint32_t nlinks = 0, clinks = 0;
    CgUnit *units = NULL;
    uint32_t *stack = NULL;
    out->sc = calloc(nl, sizeof(uint32_t));
    out->next = calloc(nl, sizeof(uint32_t));
    out->kind = kind;
    if (!kind || !mp || !pass || !pin || !nown || !stamp || !taken || !cpin || !assigned || !bstamp || !bidx || !uf || !mfirst || !ilo || !ihi
        || !clo || !chi || !pfirst || !bvis || !bkill || !work || !out->sc || !out->next)
        goto done;

    /* What may be scoped: temporaries, and owners with flags of their own. */
    for (LocalId l = 1; l < nl; l++)
        if (b->locals.items[l].flag && b->locals.items[l].flag < nl)
            nown[b->locals.items[l].flag]++;
    for (LocalId l = 1; l < nl; l++) {
        const KirLocal *lo = &b->locals.items[l];
        TypeId t = repr(g, lo->type);
        mp[l] = type_class(c, lo->type) == TC_SECOND_CLASS;
        if (l <= b->nparams || lo->is_param || lo->is_flag || t == TY_VOID || t == TY_NEVER)
            continue;
        if (!lo->flag) {
            kind[l] = SK_TEMP;
            continue;
        }
        if (lo->flag >= nl || nown[lo->flag] != 1)
            continue;
        if (frame_glue(g, b, l) && g->frame) {
            if (!g->cells || !addr || addr[l] || cell_of(g, b, addr, l) != l)
                continue;
            kind[l] = SK_CELL;
        } else {
            kind[l] = SK_OWNER;
        }
        kind[lo->flag] = SK_FLAG;
    }

    /* The predecessors of each block. From here on, a block is its
     * position in the text (order). */
    for (BlockId p = 0; p < nreach; p++) {
        const KirTerm *t = &b->blocks.items[order[p]].term;
        for (uint32_t i = 0; i < term_nsucc(t); i++)
            pfirst[pos[term_succ(t, i)] + 1]++;
    }
    for (BlockId p = 0; p < nb; p++)
        pfirst[p + 1] += pfirst[p];
    preds = malloc((pfirst[nb] + 1) * sizeof *preds);
    if (!preds)
        goto done;
    memcpy(work, pfirst, nb * sizeof *work);
    for (BlockId p = 0; p < nreach; p++) {
        const KirTerm *t = &b->blocks.items[order[p]].term;
        for (uint32_t i = 0; i < term_nsucc(t); i++)
            preds[work[pos[term_succ(t, i)]]++] = p;
    }

    /* The names in each statement: in which blocks each local is named,
     * assigned, or read before it is assigned, and which values may point
     * into which locals. */
    for (LocalId l = 0; l < nl; l++)
        uf[l] = l;
    uint32_t mark = 0;
    for (BlockId p = 0; p < nreach; p++) {
        BlockId bb = order[p];
        const KirBlock *blk = &b->blocks.items[bb];
        for (uint32_t k = 0; k <= blk->stmts.len; k++) {
            long from = soff[sbase[bb] + k], to = k < blk->stmts.len ? soff[sbase[bb] + k + 1] : bend[bb];
            nm = 0;
            mark++;
            bool scanned;
            if (k == blk->stmts.len && g->rcs && g->rcs[bb] >= from && g->rce[bb] <= to)
                scanned = scan_names(text, from, g->rcs[bb], nl, stamp, taken, mark, &m, &nm, &cm)
                          && scan_names(text, g->rce[bb], to, nl, stamp, taken, mark, &m, &nm, &cm);
            else
                scanned = scan_names(text, from, to, nl, stamp, taken, mark, &m, &nm, &cm);
            if (!scanned)
                goto done;
            LocalId d = k < blk->stmts.len ? whole_def(b, &blk->stmts.items[k]) : UINT32_MAX;
            uint32_t rep = UINT32_MAX;
            for (uint32_t i = 0; i < nm; i++) {
                LocalId x = m[i];
                if (bstamp[x] != p + 1) {
                    if (!grow((void **)&ms, &cms, nms, sizeof *ms))
                        goto done;
                    bstamp[x] = p + 1;
                    bidx[x] = nms;
                    ms[nms++] = (CgMention){ p, x, x != d, x == d };
                } else if (x == d) {
                    ms[bidx[x]].kill = true;
                }
                if (!mp[x])
                    continue;
                if (rep == UINT32_MAX)
                    rep = x;
                else
                    uf[uf_find(uf, x)] = uf_find(uf, rep);
            }
            /* What a value that may point may point into: a local whose
             * address the statement takes, or the place it borrows. */
            const KirStmt *st = k < blk->stmts.len ? &blk->stmts.items[k] : NULL;
            LocalId borrowed = st && st->kind == KS_ASSIGN && st->rv.place.base_kind == KB_LOCAL
                               ? st->rv.place.base : UINT32_MAX;
            if (st && st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL)
                assigned[st->place.base] = 1;
            for (uint32_t i = 0; rep != UINT32_MAX && i < nm; i++) {
                if (taken[m[i]] != mark && m[i] != borrowed)
                    continue;
                if (!grow((void **)&links, &clinks, nlinks, sizeof *links))
                    goto done;
                links[nlinks][0] = m[i];
                links[nlinks++][1] = rep;
            }
        }
    }

    /* The mentions by local, in block order. */
    for (uint32_t i = 0; i < nms; i++)
        mfirst[ms[i].l + 1]++;
    for (LocalId l = 0; l < nl; l++)
        mfirst[l + 1] += mfirst[l];
    sorted = malloc((nms + 1) * sizeof *sorted);
    if (!sorted)
        goto done;
    memcpy(stamp, mfirst, nl * sizeof *stamp);
    for (uint32_t i = 0; i < nms; i++)
        sorted[stamp[ms[i].l]++] = ms[i];
    for (LocalId l = 0; l < nl; l++) {
        bool named = mfirst[l] < mfirst[l + 1];
        ilo[l] = named ? sorted[mfirst[l]].bb : UINT32_MAX;
        ihi[l] = named ? sorted[mfirst[l + 1] - 1].bb : 0;
    }

    /* Whether each value keeps in its own extent [lo, hi]: no block where
     * it is live on entry is lo or has a predecessor outside. A block
     * where it is read before it is assigned has it live; so has its
     * predecessor, unless that assigns it. */
    for (LocalId x = 1; x < nl; x++) {
        if ((kind[x] != SK_TEMP && kind[x] != SK_OWNER && kind[x] != SK_CELL && !mp[x]) || ilo[x] == UINT32_MAX)
            continue;
        if (x <= b->nparams || b->locals.items[x].is_param) {
            /* A parameter that is never assigned holds only what the
             * caller gave it. */
            pass[x] = !assigned[x];
            continue;
        }
        BlockId lo = ilo[x], hi = ihi[x];
        uint32_t nw = 0;
        bool good = true;
        for (uint32_t i = mfirst[x]; i < mfirst[x + 1]; i++)
            if (sorted[i].kill)
                bkill[sorted[i].bb] = x;
        for (uint32_t i = mfirst[x]; i < mfirst[x + 1]; i++)
            if (sorted[i].ue) {
                bvis[sorted[i].bb] = x;
                work[nw++] = sorted[i].bb;
            }
        while (nw && good) {
            BlockId bb = work[--nw];
            if (bb == lo) {
                good = false;
                break;
            }
            for (uint32_t i = pfirst[bb]; i < pfirst[bb + 1] && good; i++) {
                BlockId p = preds[i];
                if (p < lo || p > hi)
                    good = false;
                else if (bkill[p] != x && bvis[p] != x) {
                    bvis[p] = x;
                    work[nw++] = p;
                }
            }
        }
        if (!good)
            continue;
        pass[x] = 1;
        if (kind[x] == SK_OWNER || kind[x] == SK_CELL)
            pass[b->locals.items[x].flag] = 1;
    }

    /* What the values that may point may point into is declared over
     * all their extents: the union of a group's, unless one of them may
     * be live outside its own, which keeps the targets at the top. */
    for (LocalId l = 0; l < nl; l++)
        clo[l] = UINT32_MAX, chi[l] = 0;
    for (LocalId l = 0; l < nl; l++) {
        if (!mp[l] || ilo[l] == UINT32_MAX)
            continue;
        uint32_t r = uf_find(uf, l);
        clo[r] = clo[r] < ilo[l] ? clo[r] : ilo[l];
        chi[r] = chi[r] > ihi[l] ? chi[r] : ihi[l];
        cpin[r] |= !pass[l];
    }
    for (LocalId l = 0; l < nl; l++)
        pin[l] = !pass[l];
    for (uint32_t i = 0; i < nlinks; i++) {
        LocalId y = links[i][0];
        uint32_t r = uf_find(uf, links[i][1]);
        if (ilo[y] == UINT32_MAX || clo[r] == UINT32_MAX)
            continue;
        ilo[y] = ilo[y] < clo[r] ? ilo[y] : clo[r];
        ihi[y] = ihi[y] > chi[r] ? ihi[y] : chi[r];
        pin[y] |= cpin[r];
    }

    /* A cell is in scope wherever its flag may be set, mentioned there or
     * not: a stop's unwind frees what the cells in scope hold (a panic in
     * a block written after the owner's last mention). */
    for (LocalId x = 1; x < nl; x++) {
        if (kind[x] != SK_CELL || pin[x] || ilo[x] == UINT32_MAX)
            continue;
        LocalId f = b->locals.items[x].flag;
        if (!cell_extent(b, order, pos, nreach, f, &ilo[x], &ihi[x]))
            pin[x] = 1;
    }

    /* The units to scope, by extent: a value, with its flag. Scalars stay
     * at the top, in registers. */
    units = malloc(nl * sizeof *units);
    stack = malloc(nl * sizeof *stack);
    out->s = malloc(nl * sizeof *out->s);
    pathv = calloc(nl + 1, sizeof *pathv);
    if (!units || !stack || !out->s || !pathv)
        goto done;
    uint32_t nu = 0;
    for (LocalId x = 1; x < nl; x++) {
        if ((kind[x] != SK_TEMP && kind[x] != SK_OWNER && kind[x] != SK_CELL) || pin[x])
            continue;
        BlockId lo = ilo[x], hi = ihi[x];
        if (kind[x] != SK_TEMP) {
            LocalId f = b->locals.items[x].flag;
            if (pin[f])
                continue;
            if (ilo[f] != UINT32_MAX) {
                lo = lo < ilo[f] ? lo : ilo[f];
                hi = hi > ihi[f] ? hi : ihi[f];
            }
        }
        uint64_t size = 0, align = 0;
        if (!type_layout(c, repr(g, b->locals.items[x].type), &size, &align) || size < 16)
            continue;
        units[nu++] = (CgUnit){ x, lo, hi, size };
    }
    qsort(units, nu, sizeof *units, unit_order);
    /* Each unit in the C block of its extent, nested in those around it;
     * one whose extent overlaps another's in the innermost block that
     * holds it. */
    uint32_t sp = 0;
    uint64_t total = 0, deepest = 0;
    for (uint32_t i = 0; i < nu; i++) {
        const CgUnit *u = &units[i];
        while (sp && out->s[stack[sp - 1]].hi < u->lo)
            sp--;
        uint32_t t = sp ? stack[sp - 1] : UINT32_MAX;
        if (t != UINT32_MAX && out->s[t].lo == u->lo && out->s[t].hi == u->hi) {
            /* the same extent */
        } else if (t == UINT32_MAX || out->s[t].hi >= u->hi) {
            out->s[out->n] = (CgScope){ u->lo, u->hi, t + 1, 0, 0, 0, -1 };
            t = out->n++;
            stack[sp++] = t;
        } else {
            uint32_t j = sp;
            while (j && out->s[stack[j - 1]].hi < u->hi)
                j--;
            t = j ? stack[j - 1] : UINT32_MAX;
        }
        while (kind[u->l] == SK_CELL && t != UINT32_MAX) {
            CgScope *s = &out->s[t];
            if (s->single < 0)
                s->single = scope_single(s, pfirst, preds);
            if (s->single)
                break;
            t = s->parent - 1;
        }
        if (t == UINT32_MAX)
            continue;
        CgScope *s = &out->s[t];
        out->sc[u->l] = t + 1;
        if (kind[u->l] != SK_TEMP)
            out->sc[b->locals.items[u->l].flag] = t + 1;
        if (s->last)
            out->next[s->last - 1] = u->l + 1;
        else
            s->first = u->l + 1;
        s->last = u->l + 1;
        s->size += u->size;
        total += u->size;
        ok = true;
    }
    /* The frame estimate of the stack check: the deepest nest of blocks,
     * not their sum. */
    for (uint32_t i = 0; i < out->n; i++) {
        pathv[i] = out->s[i].size + (out->s[i].parent ? pathv[out->s[i].parent - 1] : 0);
        deepest = deepest > pathv[i] ? deepest : pathv[i];
    }
    out->saved = total - deepest;
done:
    free(mp), free(pass), free(pin), free(nown), free(stamp), free(taken), free(cpin), free(assigned), free(bstamp), free(bidx), free(uf), free(mfirst);
    free(ilo), free(ihi), free(clo), free(chi), free(pfirst), free(bvis), free(bkill), free(work), free(preds);
    free(ms), free(sorted), free(m), free(links), free(units), free(stack), free(pathv);
    if (!ok) {
        free(out->sc), free(out->next), free(out->kind), free(out->s);
        memset(out, 0, sizeof *out);
    }
    return ok;
}

static void scopes_free(CgScopes *s)
{
    free(s->sc), free(s->next), free(s->kind), free(s->s);
    memset(s, 0, sizeof *s);
}

/* Opens scope i: its declarations, then its cells' flags cleared. */
static void open_scope(Cgen *g, const KirBody *b, const CgScopes *S, uint32_t i, const char *name)
{
    Compiler *c = g->c;
    emit(g, "    {\n");
    for (uint32_t l1 = S->s[i].first; l1; l1 = S->next[l1 - 1]) {
        LocalId l = l1 - 1;
        if (S->kind[l] == SK_CELL) {
            emit(g, "    struct kfo_%s_%u bhop_v%u __attribute__((cleanup(kco_%s_%u)));\n", name, l, l, name, l);
            continue;
        }
        emit(g, "    ");
        emit_held_ctype(g, b->locals.items[l].type);
        emit(g, " _%u;", l);
        if (b->locals.items[l].name)
            emit(g, "  /* %s */", sym_text(&c->names, b->locals.items[l].name));
        emit(g, "\n");
        if (S->kind[l] == SK_OWNER) {
            LocalId f = b->locals.items[l].flag;
            emit(g, "    ");
            emit_held_ctype(g, b->locals.items[f].type);
            emit(g, " _%u = 0;\n", f);
        }
    }
    for (uint32_t l1 = S->s[i].first; l1; l1 = S->next[l1 - 1])
        if (S->kind[l1 - 1] == SK_CELL)
            emit(g, "    bhop_v%u.f = 0;\n", l1 - 1);
}

/* ---- Large arguments by pointer (DESIGN.md 6) -------------------------------
 *
 * A borrowed argument is a stable copy in a temporary (lower.c
 * borrow_arg), which a parameter passed by pointer (param_byptr) gets
 * the address of. When the copy cannot differ from its place at the
 * call, the call passes the place's address instead and the copy is not
 * written (spec 4.2: a place given to a read parameter is passed by
 * reference). The temporary is assigned once, by a plain copy of a local,
 * of a field path in one or of one element of an array or slice in it,
 * also through references, and read once, by that call in the same
 * block; no statement between them writes, moves or lends the local (or
 * passes it on, when it is a mutable reference or slice). The copy is
 * not one the overlap rule asks for (KRF_FIXED, spec 7.3): then no other
 * operand of the call can change the place, so nothing the call does
 * writes it, and the callee reads the value the copy would have held. */

/* Notes the reads of local places by the operands [first, first + n). */
static void fwd_reads(const KirBody *b, uint32_t first, uint32_t n, uint32_t *reads, const KirOperand **last)
{
    for (uint32_t i = 0; i < n; i++) {
        const KirOperand *o = &b->operands.items[first + i];
        if ((o->kind == KO_COPY || o->kind == KO_MOVE) && o->place.base_kind == KB_LOCAL
            && o->place.base < b->locals.len) {
            reads[o->place.base]++;
            last[o->place.base] = o;
        }
    }
}

/* Whether place p is one a forwarded copy may read (above). One element
 * of an array, or of a slice local, `s[i]`, is one too (spec 7.3, 7.9):
 * *idx is then set to the index local, which the caller checks as it
 * checks the root. *grants: the base local is a mutable reference or
 * slice, through which a callee it is passed on to could write. */
static bool fwd_source(Cgen *g, const KirBody *b, const KirPlace *p, bool first, LocalId *idx, bool *grants)
{
    Compiler *c = g->c;
    *idx = UINT32_MAX;
    *grants = false;
    if (p->base_kind != KB_LOCAL)
        return false;
    TypeId t = b->locals.items[p->base].type;
    bool lexical_field = false;
    for (uint32_t i = 0; i < p->nproj; i++) {
        const KirProj *pj = &b->projs.items[p->first_proj + i];
        switch (pj->kind) {
        case KP_FIELD: case KP_TUPLE: case KP_PAYLOAD: case KP_VARIANT_FIELD:
        case KP_OPT_VALUE: case KP_ERR_VALUE: case KP_ERR_ERROR:
            break;
        case KP_INDEX: {
            TypeId r = repr(g, t);
            bool slice = i == 0 && type_kind(g->c, r) == TY_SLICE;
            if ((!slice && type_kind(g->c, r) != TY_ARRAY) || *idx != UINT32_MAX || pj->a >= b->locals.len)
                return false;
            if (slice && (type_get(g->c, r)->flags & TYF_MUT))
                *grants = true;
            *idx = pj->a;
            break;
        }
        case KP_DEREF: {
            /* Through a reference: of a parameter passed by reference, or
             * a `mut` one, which only this body can pass on. */
            TypeId r = repr(g, t);
            /* (The object of a `shared` handle is never written, and
             * lives while the handle local does.) */
            TypeKind kind = type_kind(c, r);
            /* A writer's lexical field cannot be extracted or rebound.
             * Forward it only for the first operand: memcheck does not
             * track this projection, so an earlier operand could already
             * hold a reference that the scan between copy and call misses. */
            if (i != 0 && !(first && lexical_field && kind == TY_BORROW))
                return false;
            if (kind != TY_BORROW && kind != TY_SHARED)
                return false;
            if (kind == TY_BORROW && (type_get(c, r)->flags & TYF_MUT))
                *grants = true;
            break;
        }
        default:
            return false;
        }
        TypeId next = proj_type(g, t, pj);
        lexical_field = pj->kind == KP_FIELD && type_kind(c, repr(g, next)) == TY_BORROW;
        t = next;
    }
    return !cg_misaligned(g, p, p->type);
}

/* Whether statement st writes, moves, lends or ends local l. */
static bool fwd_touches(const KirBody *b, const KirStmt *st, LocalId l)
{
    if (st->kind == KS_STORAGE_DEAD)
        return st->local == l;
    if (st->kind == KS_ASSIGN || st->kind == KS_DROP || st->kind == KS_TRACE)
        if (st->place.base_kind == KB_LOCAL && st->place.base == l)
            return true;
    if (st->kind == KS_ASSIGN) {
        const KirRvalue *rv = &st->rv;
        if ((rv->kind == KR_REF || rv->kind == KR_SLICE || rv->kind == KR_VIEW || rv->kind == KR_DYN)
            && rv->place.base_kind == KB_LOCAL && rv->place.base == l)
            return true;
    }
    uint32_t first = st->kind == KS_ASSIGN ? st->rv.first_op : st->first_op;
    uint32_t n = st->kind == KS_ASSIGN ? st->rv.nops : st->nops;
    for (uint32_t i = 0; i < n; i++) {
        const KirOperand *o = &b->operands.items[first + i];
        if (o->kind == KO_MOVE && o->place.base_kind == KB_LOCAL && o->place.base == l)
            return true;
    }
    return false;
}

/* Whether statement st passes on local l whole: a mutable reference or
 * slice, through which what it reaches may then be written. */
static bool fwd_passes(const KirBody *b, const KirStmt *st, LocalId l)
{
    uint32_t first = st->kind == KS_ASSIGN ? st->rv.first_op : st->first_op;
    uint32_t n = st->kind == KS_ASSIGN ? st->rv.nops : st->nops;
    for (uint32_t i = 0; i < n; i++) {
        const KirOperand *o = &b->operands.items[first + i];
        if ((o->kind == KO_COPY || o->kind == KO_MOVE) && o->place.base_kind == KB_LOCAL && o->place.base == l
            && !o->place.nproj)
            return true;
    }
    return false;
}

/* Whether local l is a mutable reference, slice or view. */
static bool fwd_grants(Cgen *g, const KirBody *b, LocalId l)
{
    TypeId r = repr(g, b->locals.items[l].type);
    TypeKind k = type_kind(g->c, r);
    return (k == TY_BORROW || k == TY_SLICE || k == TY_VIEW) && (type_get(g->c, r)->flags & TYF_MUT);
}

/* Whether statement st copies an owned part of local l (a copy that a
 * `mut` operand is passed as and copied back from, 7.3), which may share
 * the buffers an element forwarded from l lives in. The slice of a List's
 * elements only reads it. */
static bool fwd_copies_owned(Cgen *g, const KirBody *b, const KirStmt *st, LocalId l)
{
    if (st->kind == KS_ASSIGN && st->rv.kind == KR_BUF && st->rv.op == KB_SLICE)
        return false;
    uint32_t first = st->kind == KS_ASSIGN ? st->rv.first_op : st->first_op;
    uint32_t n = st->kind == KS_ASSIGN ? st->rv.nops : st->nops;
    for (uint32_t i = 0; i < n; i++) {
        const KirOperand *o = &b->operands.items[first + i];
        if (o->kind == KO_COPY && o->place.base_kind == KB_LOCAL && o->place.base == l && o->type
            && type_class(g->c, o->type) == TC_OWNED)
            return true;
    }
    return false;
}

/* Sets g->fwd for body b (above). */
static void plan_forwards(Cgen *g, const KirBody *b)
{
    Compiler *c = g->c;
    g->fwd = NULL;
    uint32_t nl = b->locals.len;
    if (g->neutral || nl < 2)
        return;
    uint32_t *reads = calloc(nl, sizeof *reads), *defs = calloc(nl, sizeof *defs);
    uint8_t *lent = calloc(nl, 1);
    const KirOperand **last = calloc(nl, sizeof *last);
    const KirPlace **fwd = calloc(nl, sizeof *fwd);
    if (!reads || !defs || !lent || !last || !fwd) {
        free(reads), free(defs), free(lent), free(last), free(fwd);
        return;
    }
    /* mutlent: lent mutably (a `mut` reference, slice, view or `dyn`, or
     * captured); slice_of: for a slice temporary assigned a read-only
     * slice of a place, its root local + 1. */
    uint8_t *mutlent = calloc(nl, 1);
    uint32_t *slice_of = calloc(nl, sizeof *slice_of);
    if (!mutlent || !slice_of) {
        free(reads), free(defs), free(lent), free(last), free(fwd), free(mutlent), free(slice_of);
        return;
    }
    for (uint32_t i = 0; i < b->projs.len; i++)
        if (b->projs.items[i].kind == KP_INDEX && b->projs.items[i].a < nl)
            lent[b->projs.items[i].a] = 1;          /* an index: not a temporary to forward */
    for (BlockId bb = 0; bb < b->blocks.len; bb++) {
        const KirBlock *blk = &b->blocks.items[bb];
        for (uint32_t i = 0; i < blk->stmts.len; i++) {
            const KirStmt *st = &blk->stmts.items[i];
            bool dest = st->kind == KS_ASSIGN || st->kind == KS_DROP || st->kind == KS_TRACE;
            if (dest && st->place.base_kind == KB_LOCAL && st->place.base < nl)
                defs[st->place.base] += st->place.nproj ? 2 : 1;
            if (st->kind == KS_ASSIGN) {
                const KirRvalue *rv = &st->rv;
                if ((rv->kind == KR_REF || rv->kind == KR_SLICE || rv->kind == KR_VIEW || rv->kind == KR_DYN
                     || rv->kind == KR_DISCRIMINANT)
                    && rv->place.base_kind == KB_LOCAL && rv->place.base < nl) {
                    reads[rv->place.base] += 2;
                    if (rv->kind != KR_DISCRIMINANT
                        && (rv->kind != KR_REF || (rv->flags & (KRF_MUT | KRF_CAPTURE))))
                        lent[rv->place.base] = 1;
                    if (rv->kind != KR_DISCRIMINANT
                        && ((rv->flags & (KRF_MUT | KRF_CAPTURE)) || type_grants_mut(c, rv->type)))
                        mutlent[rv->place.base] = 1;
                    if (rv->kind == KR_SLICE && !type_grants_mut(c, rv->type) && st->place.base_kind == KB_LOCAL
                        && !st->place.nproj && st->place.base < nl)
                        slice_of[st->place.base] = rv->place.base + 1;
                }
                if (rv->kind == KR_BUF && rv->op == KB_SLICE && rv->nops == 2) {
                    /* The slice of a List's elements (lower.c seq_place). */
                    const KirOperand *o0 = &b->operands.items[rv->first_op];
                    if (o0->kind == KO_COPY && o0->place.base_kind == KB_LOCAL && o0->place.base < nl) {
                        if (type_grants_mut(c, rv->type) || (rv->flags & KRF_MUT))
                            mutlent[o0->place.base] = 1;
                        else if (st->place.base_kind == KB_LOCAL && !st->place.nproj && st->place.base < nl)
                            slice_of[st->place.base] = o0->place.base + 1;
                    }
                }
                fwd_reads(b, rv->first_op, rv->nops, reads, last);
            } else {
                if (!dest && st->kind != KS_STORAGE_DEAD && st->place.base_kind == KB_LOCAL && st->place.base < nl)
                    reads[st->place.base] += 2;
                if (st->kind == KS_DROP && st->local < nl)
                    reads[st->local] += 2;
                fwd_reads(b, st->first_op, st->nops, reads, last);
            }
        }
        fwd_reads(b, blk->term.first_op, blk->term.nops, reads, last);
    }
    for (BlockId bb = 0; bb < b->blocks.len; bb++) {
        const KirBlock *blk = &b->blocks.items[bb];
        for (uint32_t k = 0; k < blk->stmts.len; k++) {
            const KirStmt *call = &blk->stmts.items[k];
            if (call->kind != KS_ASSIGN || call->rv.kind != KR_CALL || (call->rv.flags & KRF_SPAWN))
                continue;
            const KirOperand *f = &b->operands.items[call->rv.first_op];
            const uint8_t *modes = call_modes(g, f);
            if (!modes)
                continue;
            for (uint32_t a = 1; a < call->rv.nops; a++) {
                const KirOperand *o = &b->operands.items[call->rv.first_op + a];
                if (modes[a - 1] != SIG_BYPTR || o->kind != KO_COPY || o->place.base_kind != KB_LOCAL
                    || o->place.nproj || o->place.base >= nl)
                    continue;
                LocalId t = o->place.base;
                const KirLocal *tl = &b->locals.items[t];
                if (t <= b->nparams || tl->name || tl->owner || tl->flag || tl->is_flag || lent[t]
                    || defs[t] != 1 || reads[t] != 1 || last[t] != o)
                    continue;
                /* Its copy, earlier in this block. */
                uint32_t d = k;
                while (d > 0) {
                    const KirStmt *st = &blk->stmts.items[d - 1];
                    if (st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL && st->place.base == t)
                        break;
                    d--;
                }
                if (!d)
                    continue;
                const KirStmt *def = &blk->stmts.items[d - 1];
                const KirRvalue *rv = &def->rv;
                if (def->place.nproj || rv->kind != KR_USE || rv->nops != 1
                    || (rv->flags & ~(KRF_ARG | KRF_RECV | KRF_BORROW)))
                    continue;
                const KirOperand *src = &b->operands.items[rv->first_op];
                LocalId idx;
                bool grants;
                if (src->kind != KO_COPY || !fwd_source(g, b, &src->place, a == 1, &idx, &grants) || src->place.base >= nl
                    || src->place.base == t || repr(g, src->type) != repr(g, tl->type))
                    continue;
                /* An element of a slice that is no parameter: a temporary
                 * slice, made once, of a local, which stands for that
                 * local (7.3). */
                LocalId root = UINT32_MAX;
                bool root_grants = false;
                if (src->place.base > b->nparams && type_kind(c, repr(g, b->locals.items[src->place.base].type)) == TY_SLICE
                    && src->place.nproj && b->projs.items[src->place.first_proj].kind == KP_INDEX) {
                    LocalId sl = src->place.base;
                    if (defs[sl] != 1 || !slice_of[sl])
                        continue;
                    root = slice_of[sl] - 1;
                    root_grants = fwd_grants(g, b, root);
                    grants = false;         /* the temporary is passed to nothing */
                }
                /* A result written through a mutable reference or slice
                 * may be written where the callee reads: then only what
                 * the body never lends mutably is forwarded. */
                if (call->place.base_kind == KB_LOCAL && call->place.nproj && call->place.base < nl
                    && fwd_grants(g, b, call->place.base)
                    && (grants || lent[src->place.base] || (root != UINT32_MAX && (root_grants || mutlent[root]))))
                    continue;
                bool ok = true;
                for (uint32_t m = d; m < k && ok; m++)
                    ok = !fwd_touches(b, &blk->stmts.items[m], src->place.base)
                         && (!grants || !fwd_passes(b, &blk->stmts.items[m], src->place.base))
                         && (idx == UINT32_MAX || !fwd_touches(b, &blk->stmts.items[m], idx))
                         && (root == UINT32_MAX || (!fwd_touches(b, &blk->stmts.items[m], root)
                                                    && !(root_grants && fwd_passes(b, &blk->stmts.items[m], root))
                                                    && !fwd_copies_owned(g, b, &blk->stmts.items[m], root)));
                if (ok && root != UINT32_MAX && call->place.base_kind == KB_LOCAL && call->place.base == root)
                    ok = false;
                if (ok && call->place.base_kind == KB_LOCAL && call->place.base == src->place.base)
                    ok = false;     /* the call's result goes to the place it reads */
                if (ok)
                    fwd[t] = &src->place;
            }
        }
    }
    free(reads), free(defs), free(lent), free(last), free(mutlent), free(slice_of);
    g->fwd = fwd;
}

/* ---- Large results through a pointer (DESIGN.md 6) --------------------------
 *
 * A call of a function that writes its result through bhop_out
 * (ret_byptr) passes the address of its destination when nothing the
 * callee reads can be that destination (out_direct), and else the
 * address of a temporary it copies from. The callee keeps no pointer to
 * it past the call, so the address is passed as BHOP_ARG, like a large
 * argument's. */

/* Sets g->addr_taken for body b: the locals that are the base of the
 * place of a reference, slice, view or `dyn`, which may reach the
 * callee of a later call. */
static bool takes_addr(const KirStmt *st, LocalId l)
{
    const KirRvalue *rv = &st->rv;
    return st->kind == KS_ASSIGN
        && (rv->kind == KR_REF || rv->kind == KR_SLICE || rv->kind == KR_VIEW || rv->kind == KR_DYN)
        && rv->place.base_kind == KB_LOCAL && rv->place.base == l;
}

/* The block order out_direct tests before it searches (ref_reaches): a
 * path that goes back in reverse postorder takes a retreating edge, so a
 * reference first taken after st in that order cannot reach st unless
 * st's block lies in the span of one. Linear in the body. */
static void plan_take_order(Cgen *g, const KirBody *b)
{
    uint32_t nl = b->locals.len, nb = b->blocks.len;
    KirCfg cfg;
    kir_cfg(b, &g->body, &cfg);
    g->rpo = arena_alloc(&g->body, (nb + 1) * sizeof *g->rpo);
    g->looped = arena_alloc(&g->body, nb + 1);
    g->take_at = arena_alloc(&g->body, (nl + 1) * sizeof *g->take_at);
    int32_t *span = arena_alloc(&g->body, (cfg.nr + 2) * sizeof *span);
    for (uint32_t i = 0; i < cfg.nr; i++)
        g->rpo[cfg.order[i]] = i + 1;
    for (BlockId u = 0; u < nb; u++)
        for (uint32_t k = cfg.soff[u]; g->rpo[u] && k < cfg.soff[u + 1]; k++) {
            BlockId h = cfg.succ[k];
            if (h < nb && g->rpo[h] && g->rpo[h] <= g->rpo[u])
                span[g->rpo[h]]++, span[g->rpo[u] + 1]--;
        }
    int32_t run = 0;
    for (uint32_t i = 0; i < cfg.nr; i++) {
        run += span[i + 1];
        g->looped[cfg.order[i]] = run > 0;
    }
    for (LocalId l = 0; l <= nl; l++)
        g->take_at[l] = UINT64_MAX;
    for (BlockId bb = 0; bb < nb; bb++) {
        const KirBlock *blk = &b->blocks.items[bb];
        for (uint32_t i = 0; g->rpo[bb] && i < blk->stmts.len; i++) {
            const KirRvalue *rv = &blk->stmts.items[i].rv;
            uint64_t at = (uint64_t)g->rpo[bb] << 32 | i;
            if (takes_addr(&blk->stmts.items[i], rv->place.base) && rv->place.base < nl && at < g->take_at[rv->place.base])
                g->take_at[rv->place.base] = at;
        }
    }
}

static void plan_addr_taken(Cgen *g, const KirBody *b)
{
    uint32_t nl = b->locals.len, nb = b->blocks.len;
    bool any = false;
    g->addr_taken = calloc(nl + 1, 1);
    if (!g->addr_taken)
        return;
    for (BlockId bb = 0; bb < nb; bb++) {
        const KirBlock *blk = &b->blocks.items[bb];
        for (uint32_t i = 0; i < blk->stmts.len; i++) {
            const KirRvalue *rv = &blk->stmts.items[i].rv;
            if (takes_addr(&blk->stmts.items[i], rv->place.base) && rv->place.base < nl)
                g->addr_taken[rv->place.base] = 1, any = true;
        }
    }
    if (!any)
        return;
    plan_take_order(g, b);
    g->pred_at = calloc(nb + 2, sizeof *g->pred_at);
    g->pstamp = calloc(nb + 1, sizeof *g->pstamp);
    g->pstamp_n = 0;
    uint32_t ne = 0;
    for (BlockId bb = 0; g->pred_at && bb < nb; bb++)
        for (uint32_t k = 0; k < term_nsucc(&b->blocks.items[bb].term); k++) {
            BlockId to = term_succ(&b->blocks.items[bb].term, k);
            if (to < nb)
                g->pred_at[to + 1]++, ne++;
        }
    g->preds = g->pred_at ? malloc((ne + 1) * sizeof *g->preds) : NULL;
    if (!g->pred_at || !g->pstamp || !g->preds) {
        free(g->pred_at), free(g->pstamp), free(g->preds);
        g->pred_at = g->pstamp = g->preds = NULL;
        return;
    }
    for (BlockId bb = 0; bb < nb; bb++)
        g->pred_at[bb + 1] += g->pred_at[bb];
    uint32_t *fill = calloc(nb + 1, sizeof *fill);
    if (!fill) {
        free(g->pred_at), free(g->pstamp), free(g->preds);
        g->pred_at = g->pstamp = g->preds = NULL;
        return;
    }
    for (BlockId bb = 0; bb < nb; bb++)
        for (uint32_t k = 0; k < term_nsucc(&b->blocks.items[bb].term); k++) {
            BlockId to = term_succ(&b->blocks.items[bb].term, k);
            if (to < nb)
                g->preds[g->pred_at[to] + fill[to]++] = bb;
        }
    free(fill);
}

static void addr_taken_free(Cgen *g)
{
    free(g->addr_taken), free(g->pred_at), free(g->preds), free(g->pstamp);
    g->addr_taken = NULL;
    g->pred_at = g->preds = g->pstamp = NULL;
    g->rpo = NULL, g->looped = NULL, g->take_at = NULL;
}

/* The most blocks ref_reaches searches; past them, it answers yes, so
 * that a body's searches stay linear in it. */
#define REF_SEARCH_MAX 64

/* Whether a reference to local l, taken before call st of the block
 * being emitted, may still be used by the call: some path to st from a
 * statement taking it does not end l's storage (KS_STORAGE_DEAD), after
 * which no reference to l is used (7.5). A search back from st. */
static bool ref_reaches(Cgen *g, const KirStmt *st, LocalId l)
{
    const KirBody *b = g->b;
    if (!g->pred_at || g->cur_bb >= b->blocks.len)
        return true;
    if (++g->pstamp_n == 0) {
        memset(g->pstamp, 0, (b->blocks.len + 1) * sizeof *g->pstamp);
        g->pstamp_n = 1;
    }
    BlockId work[REF_SEARCH_MAX];
    uint32_t nw = 0, seen = 0;
    const KirBlock *blk = &b->blocks.items[g->cur_bb];
    if (st < blk->stmts.items || st >= blk->stmts.items + blk->stmts.len)
        return true;
    uint32_t from = (uint32_t)(st - blk->stmts.items);
    BlockId bb = g->cur_bb;
    for (;;) {
        bool clean = false;
        for (uint32_t i = from; i-- > 0;) {
            const KirStmt *s2 = &blk->stmts.items[i];
            if (s2->kind == KS_STORAGE_DEAD && s2->local == l) {
                clean = true;
                break;
            }
            if (takes_addr(s2, l))
                return true;
        }
        if (!clean) {
            for (uint32_t k = g->pred_at[bb]; k < g->pred_at[bb + 1]; k++) {
                BlockId p = g->preds[k];
                if (g->pstamp[p] == g->pstamp_n)
                    continue;
                if (seen++ == REF_SEARCH_MAX)
                    return true;
                g->pstamp[p] = g->pstamp_n;
                work[nw++] = p;
            }
        }
        if (!nw)
            return false;
        bb = work[--nw];
        blk = &b->blocks.items[bb];
        from = blk->stmts.len;
    }
}

/* Whether call st, of a function whose result comes through a pointer,
 * may pass the address of its destination: a whole local of the body,
 * or its inline success payload, not a parameter the caller reaches (one
 * passed by pointer, or a closure's environment), which no operand of the
 * call reads, even through a forwarded copy (plan_forwards), and to which no reference
 * the call may use reaches (ref_reaches). The callee may then write it
 * before it reads its arguments: nothing it reads is the destination.
 * The caller's own _0, when that is `(*bhop_out)` too, was passed so by
 * its caller. */
static bool out_direct(Cgen *g, const KirStmt *st)
{
    const KirBody *b = g->b;
    const KirPlace *d = &st->place;
    if (!g->addr_taken || d->base_kind != KB_LOCAL || d->base >= b->locals.len)
        return false;
    /* A success payload is inline storage in the local, with the same
     * alias restrictions as the whole local. Other projections may go
     * through pointers or boxes, so their base alone cannot prove this. */
    if (d->nproj && (d->nproj != 1 || b->projs.items[d->first_proj].kind != KP_ERR_VALUE
                     || cg_misaligned(g, d, d->type)))
        return false;
    LocalId l = d->base;
    const KirLocal *lo = &b->locals.items[l];
    if (l && l <= b->nparams && (lo->by_pointer || lo->by_ref || body_byptr(g, b, l) || (l == 1 && b->closure)))
        return false;
    const KirRvalue *rv = &st->rv;
    for (uint32_t i = 0; i < rv->nops; i++) {
        const KirOperand *o = &b->operands.items[rv->first_op + i];
        if (o->kind != KO_COPY && o->kind != KO_MOVE)
            continue;
        const KirPlace *p = &o->place;
        if (p->base_kind == KB_LOCAL && p->base == l)
            return false;
        if (g->fwd && p->base_kind == KB_LOCAL && !p->nproj && g->fwd[p->base]) {
            p = g->fwd[p->base];
            if (p->base_kind == KB_LOCAL && p->base == l)
                return false;
        }
    }
    if (!g->addr_taken[l])
        return true;
    const KirBlock *blk = g->cur_bb < b->blocks.len ? &b->blocks.items[g->cur_bb] : NULL;
    if (g->rpo && blk && g->rpo[g->cur_bb] && !g->looped[g->cur_bb]
        && st >= blk->stmts.items && st < blk->stmts.items + blk->stmts.len
        && g->take_at[l] > ((uint64_t)g->rpo[g->cur_bb] << 32 | (uint32_t)(st - blk->stmts.items)))
        return true;
    return !ref_reaches(g, st, l);
}

/* Opens call st of a function whose result comes through a pointer:
 * with *tmp set, a C block declaring bhop_o, the temporary the call
 * writes instead of the destination (out_direct). */
static void emit_out_open(Cgen *g, const KirStmt *st, TypeId rt, bool void_dest, bool *tmp)
{
    *tmp = void_dest || !out_direct(g, st);
    emit(g, "    ");
    if (*tmp) {
        emit(g, "{ ");
        emit_ctype(g, rt);
        emit(g, " bhop_o; ");
    }
}

/* The out pointer, which the call's arguments follow. */
static void emit_out_arg(Cgen *g, const KirStmt *st, bool tmp)
{
    if (tmp) {
        emit(g, "&bhop_o");
        return;
    }
    emit(g, "BHOP_ARG(");
    emit_place(g, &st->place);
    emit(g, ")");
}

/* After the call `...);`: the temporary copied to the destination. */
static void emit_out_close(Cgen *g, const KirStmt *st, bool void_dest, bool tmp)
{
    if (tmp) {
        if (!void_dest) {
            emit(g, " ");
            emit_place(g, &st->place);
            emit(g, " = bhop_o;");
        }
        emit(g, " }");
    }
    emit(g, "\n");
}

/* The parameters passed by pointer (body_byptr): one the body only reads
 * is the caller's value, `#define _N (*bhop_pN)`; one it writes, moves or
 * owns is copied into its local first. */
static bool byptr_copied(Cgen *g, const KirBody *b, LocalId l)
{
    const KirLocal *lo = &b->locals.items[l];
    if (lo->owner || lo->move_param || lo->flag || frame_glue(g, b, l))
        return true;
    for (BlockId bb = 0; bb < b->blocks.len; bb++) {
        const KirBlock *blk = &b->blocks.items[bb];
        for (uint32_t i = 0; i < blk->stmts.len; i++) {
            const KirStmt *st = &blk->stmts.items[i];
            if (st->kind == KS_STORAGE_DEAD || !fwd_touches(b, st, l))
                continue;
            /* A shared reference, or a read-only slice or view, only reads. */
            if (st->kind == KS_ASSIGN && !(st->place.base_kind == KB_LOCAL && st->place.base == l)
                && (st->rv.kind == KR_REF || st->rv.kind == KR_SLICE || st->rv.kind == KR_VIEW)
                && !(st->rv.flags & KRF_MUT) && !(type_get(g->c, repr(g, st->rv.type))->flags & TYF_MUT))
                continue;
            return true;
        }
    }
    return false;
}

/* Whether instance inst is a kernel function's (12.2), or a literal in
 * one. A kernel function that takes closures has a copy per call chain
 * of closures, each inlining the chain below it, and copies for function
 * values that nothing may call: keeping every copy's code, for its
 * symbol, cost gcc four times the time of the program (tests/scale
 * kernel_closures). */
bool decl_is_kernel(Compiler *c, DeclId d);     /* check_kernel.c */

static bool kernel_inst(Cgen *g, InstId inst)
{
    for (uint32_t depth = 0; depth < 64; depth++) {
        const KirInstance *in = &g->kp->instances.items[inst];
        if (in->fn && decl_is_kernel(g->c, in->fn))
            return true;
        if (in->kind != KI_CLOSURE || in->aux == inst)
            return false;
        inst = in->aux;
    }
    return false;
}

/* ---- Variables under their names (--opt=debug) ----------------------------
 *
 * With --opt=debug (test-contract 1), each parameter and binding is a C
 * variable named as in BunnyHopper, for the debugger. The body is written
 * with its locals as `_N`, as always, and the whole function's text is
 * renamed afterwards: each `_N` of a named local becomes its name, and a
 * parameter passed by pointer that the body only reads, `bhop_pN`. A name
 * that the function's text uses for anything else, or that C or the
 * runtime reserves, or that an earlier local took, gets `_2`, `_3`, ... A
 * macro of the name is set aside around the function (push_macro), so a
 * C header's macro does not turn the variable into something else. */

static const char *const c_reserved[] = {
    "alignas", "alignof", "asm", "auto", "bool", "break", "case", "char", "const", "constexpr",
    "continue", "default", "do", "double", "else", "enum", "extern", "false", "float", "for",
    "goto", "if", "inline", "int", "long", "nullptr", "register", "restrict", "return", "short",
    "signed", "sizeof", "static", "static_assert", "struct", "switch", "thread_local", "true",
    "typedef", "typeof", "typeof_unqual", "union", "unsigned", "void", "volatile", "while",
    "NULL", "offsetof", "errno", "int8_t", "int16_t", "int32_t", "int64_t", "uint8_t",
    "uint16_t", "uint32_t", "uint64_t", "intptr_t", "uintptr_t", "size_t", "ptrdiff_t",
    "main", "fortran",
};

typedef struct NameSet {
    const char **slot;
    uint32_t cap, n;
} NameSet;

static uint64_t ns_hash(const char *s, size_t n)
{
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++)
        h = (h ^ (unsigned char)s[i]) * 1099511628211ull;
    return h;
}

/* Whether s[0..n) is in the set; adds a copy of it when add is set. */
static bool ns_has(NameSet *S, const char *s, size_t n, bool add)
{
    if (add && (S->n + 1) * 2 > S->cap) {
        uint32_t cap = S->cap ? S->cap * 2 : 64;
        const char **slot = calloc(cap, sizeof *slot);
        if (!slot)
            return true;
        for (uint32_t i = 0; i < S->cap; i++)
            if (S->slot[i]) {
                uint32_t j = (uint32_t)ns_hash(S->slot[i], strlen(S->slot[i])) & (cap - 1);
                while (slot[j])
                    j = (j + 1) & (cap - 1);
                slot[j] = S->slot[i];
            }
        free(S->slot);
        S->slot = slot;
        S->cap = cap;
    }
    if (!S->cap)
        return false;
    uint32_t j = (uint32_t)ns_hash(s, n) & (S->cap - 1);
    for (; S->slot[j]; j = (j + 1) & (S->cap - 1))
        if (!strncmp(S->slot[j], s, n) && !S->slot[j][n])
            return true;
    if (add) {
        char *k = malloc(n + 1);
        if (!k)
            return true;
        memcpy(k, s, n);
        k[n] = 0;
        S->slot[j] = k;
        S->n++;
    }
    return false;
}

static void ns_free(NameSet *S)
{
    for (uint32_t i = 0; i < S->cap; i++)
        free((char *)S->slot[i]);
    free(S->slot);
}

/* The next token of C text t[i..len): sets *tok and *tn for an identifier
 * and returns the index past what was read (a literal, a comment, a
 * number, any other byte). */
static size_t c_token(const char *t, size_t i, size_t len, size_t *tok, size_t *tn)
{
    *tn = 0;
    unsigned char ch = (unsigned char)t[i];
    if (ch == '"' || ch == '\'') {
        size_t j = i + 1;
        while (j < len && t[j] != (char)ch && t[j] != '\n')
            j += t[j] == '\\' && j + 1 < len ? 2 : 1;
        return j < len ? j + 1 : len;
    }
    if (ch == '/' && i + 1 < len && t[i + 1] == '*') {
        const char *e = i + 2 < len ? strstr(t + i + 2, "*/") : NULL;
        return e && (size_t)(e - t) + 2 <= len ? (size_t)(e - t) + 2 : len;
    }
    if (isdigit(ch)) {
        size_t j = i + 1;
        while (j < len && (isalnum((unsigned char)t[j]) || t[j] == '_' || t[j] == '.'))
            j++;
        return j;
    }
    if (isalpha(ch) || ch == '_') {
        size_t j = i + 1;
        while (j < len && (isalnum((unsigned char)t[j]) || t[j] == '_'))
            j++;
        *tok = i;
        *tn = j - i;
        return j;
    }
    return i + 1;
}

/* The local that identifier t[0..n) stands for: `_N` (*byptr clear) or
 * `bhop_pN` (*byptr set); UINT32_MAX for neither. */
static uint32_t c_local_ref(const char *t, size_t n, bool *byptr)
{
    size_t p = 0;
    if (n > 1 && t[0] == '_')
        p = 1, *byptr = false;
    else if (n > 6 && !memcmp(t, "bhop_p", 6))
        p = 6, *byptr = true;
    else
        return UINT32_MAX;
    uint64_t v = 0;
    for (size_t i = p; i < n; i++) {
        if (!isdigit((unsigned char)t[i]) || v > UINT32_MAX / 10)
            return UINT32_MAX;
        v = v * 10 + (uint64_t)(t[i] - '0');
    }
    if (t[p] == '0' && n - p > 1)
        return UINT32_MAX;
    return (uint32_t)v;
}

/* Local l's name as a C identifier into buf, or false for a local not
 * named so: a temporary, a flag, a closure's environment, a name C or
 * the generated code reserves the spelling of. */
static bool debug_base(Cgen *g, const KirBody *b, LocalId l, char *buf, size_t cap)
{
    const KirLocal *lo = &b->locals.items[l];
    buf[0] = 0;
    if (!l || !lo->name || lo->is_flag || (l == 1 && b->closure))
        return false;
    cn_ident_part(sym_text(&g->c->names, lo->name), 64, buf, cap);
    return buf[0] && strcmp(buf, "_") && !(buf[0] == '_' && (buf[1] == '_' || isdigit((unsigned char)buf[1])))
        && strncmp(buf, "bhop", 4) && strncmp(buf, "BHOP", 4);
}

/* ---- Scopes of bindings (--opt=debug) ----------------------------------------
 *
 * A debugger finds a name in the innermost lexical block around the pc.
 * C blocks are the only way to give it one, so a binding whose name
 * another local of the function has too (shadowing, or the same name in
 * two arms) is declared in a C block of its own, around the text from
 * its first use to its last, or to the end of its scope (KS_STORAGE_DEAD
 * leaves `bhop_dead` there): at those statement boundaries the text is
 * at brace depth 0, and a goto into or out of a block is valid C. The
 * blocks are made to nest by widening, and a binding keeps its block and
 * its own name only when no other local of that name is used inside the
 * block but one in a block nested in it; else it is named apart. An
 * owner's cell, which has a cleanup, goes in its block, which widens to
 * take no goto from outside (C has no jump into the scope of a cleanup);
 * an owner whose block one still enters is named apart at function
 * scope. The blocks are laid out in dominator-tree order (dom_order),
 * so a binding's text is one stretch, and the unreachable ones, whose
 * cleanups would stretch it to the end, are left out. */

typedef struct DbgScope {
    long s, e;              /* text offsets: the block opens at s, closes at e */
    LocalId l;
} DbgScope;

static int dbg_scope_cmp(const void *x, const void *y)
{
    const DbgScope *a = x, *b2 = y;
    if (a->s != b2->s)
        return a->s < b2->s ? -1 : 1;
    if (a->e != b2->e)
        return a->e > b2->e ? -1 : 1;
    return a->l < b2->l ? -1 : a->l > b2->l;
}

static int long_cmp(const void *x, const void *y)
{
    long a = *(const long *)x, b2 = *(const long *)y;
    return a < b2 ? -1 : a > b2;
}

typedef struct DbgName {
    const char *base;
    LocalId l;
} DbgName;

static int dbg_name_cmp(const void *x, const void *y)
{
    const DbgName *a = x, *b2 = y;
    int r = strcmp(a->base, b2->base);
    return r ? r : (a->l < b2->l ? -1 : a->l > b2->l);
}

static int jump_cmp(const void *x, const void *y)
{
    const DbgScope *a = x, *b2 = y;
    if (a->e != b2->e)
        return a->e < b2->e ? -1 : 1;
    return a->s < b2->s ? -1 : a->s > b2->s;
}

/* Whether a sorted list of offsets has one in [s, e). */
static bool refs_in(const long *r, uint32_t n, long s, long e)
{
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (r[mid] < s)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < n && r[lo] < e;
}

/* The blocks of body b's text (above): sets scoped[l] for each binding
 * that gets one and returns them sorted, outer first, in *out. bounds
 * are the offsets of the statements' and blocks' starts and ends. */
static uint32_t debug_scopes(Cgen *g, const KirBody *b, const char *t, size_t len, long *bounds,
                             uint32_t nbounds, uint32_t *scoped, DbgScope **out)
{
    uint32_t nl = b->locals.len, nn = 0, nsc = 0;
    *out = NULL;
    DbgName *names = calloc(nl + 1, sizeof *names);
    char (*bases)[96] = calloc(nl + 1, sizeof *bases);
    uint8_t *dup = calloc(nl + 1, 1), *cand = calloc(nl + 1, 1);
    uint32_t *nref = calloc(nl + 1, sizeof *nref), *rbase = calloc(nl + 2, sizeof *rbase);
    long *dead = calloc(nl + 1, sizeof *dead);
    long *refs = NULL, *lab = NULL;
    DbgScope *sc = NULL, *jump = NULL;   /* jump: {offset, target's offset, label} */
    uint32_t nlab = 0, njump = 0, cjump = 0;
    if (!names || !bases || !dup || !cand || !nref || !rbase || !dead)
        goto done;
    for (LocalId l = 1; l < nl; l++)
        if (debug_base(g, b, l, bases[l], sizeof bases[l]))
            names[nn++] = (DbgName){ bases[l], l };
    qsort(names, nn, sizeof *names, dbg_name_cmp);
    for (uint32_t i = 0; i + 1 < nn; i++)
        if (!strcmp(names[i].base, names[i + 1].base))
            dup[names[i].l] = dup[names[i + 1].l] = 1;
    uint32_t ncand = 0;
    for (LocalId l = 1; l < nl; l++) {
        const KirLocal *lo = &b->locals.items[l];
        TypeId ty = repr(g, lo->type);
        if (dup[l] && !lo->is_param && ty != TY_VOID && ty != TY_NEVER)
            cand[l] = g->frame && g->cells && frame_glue(g, b, l) ? 2 : 1, ncand++;
    }
    if (!ncand)
        goto done;
    /* The uses of every local of a shared name, in text order; and where
     * each candidate's scope ends, the first `bhop_dead` after its first use. */
    size_t tok, tn;
    bool bp;
    for (int pass = 0; pass < 2; pass++) {
        if (pass) {
            uint32_t sum = 0;
            for (LocalId l = 0; l < nl; l++)
                rbase[l] = sum, sum += nref[l], nref[l] = 0;
            rbase[nl] = sum;
            refs = malloc((sum + 1) * sizeof *refs);
            if (!refs)
                goto done;
        }
        for (size_t i = 0; i < len;) {
            if (t[i] == '/' && i + 12 < len && !memcmp(t + i, "/*bhop_dead ", 12)) {
                LocalId d = (LocalId)strtoul(t + i + 12, NULL, 10);
                if (pass && d < nl && cand[d] && nref[d] && !dead[d])
                    dead[d] = (long)i;
            }
            i = c_token(t, i, len, &tok, &tn);
            if (!tn)
                continue;
            /* The jumps: `goto bbN` and the labels `bbN:`. */
            if (pass && tn > 2 && t[tok] == 'b' && t[tok + 1] == 'b' && isdigit((unsigned char)t[tok + 2])) {
                uint32_t n = (uint32_t)strtoul(t + tok + 2, NULL, 10);
                bool label = i < len && t[i] == ':';
                if (n >= nlab) {
                    uint32_t m = n * 2 + 16;
                    long *nl2 = realloc(lab, m * sizeof *lab);
                    if (!nl2)
                        goto done;
                    for (uint32_t k = nlab; k < m; k++)
                        nl2[k] = -1;
                    lab = nl2, nlab = m;
                }
                if (label) {
                    lab[n] = (long)tok;
                } else if (tok >= 5 && !memcmp(t + tok - 5, "goto ", 5)) {
                    if (njump == cjump) {
                        cjump = cjump * 2 + 16;
                        DbgScope *nj = realloc(jump, cjump * sizeof *jump);
                        if (!nj)
                            goto done;
                        jump = nj;
                    }
                    jump[njump++] = (DbgScope){ (long)tok, 0, n };
                }
                continue;
            }
            /* `bhop_pN` too: a parameter passed by pointer is named so. */
            LocalId l = c_local_ref(t + tok, tn, &bp);
            if (l >= nl || !dup[l])
                continue;
            if (pass)
                refs[rbase[l] + nref[l]] = (long)tok;
            nref[l]++;
        }
    }
    qsort(bounds, nbounds, sizeof *bounds, long_cmp);
    sc = malloc(ncand * sizeof *sc);
    if (!sc)
        goto done;
    for (LocalId l = 1; l < nl; l++) {
        if (!cand[l] || !nref[l])
            continue;
        long first = refs[rbase[l]], last = refs[rbase[l] + nref[l] - 1];
        if (dead[l] > last)
            last = dead[l];
        /* The statement boundaries around [first, last]. */
        uint32_t lo = 0, hi = nbounds;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (bounds[mid] <= first)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (!lo)
            continue;
        long s = bounds[lo - 1];
        while (lo < nbounds && bounds[lo] <= last)
            lo++;
        if (lo >= nbounds)
            continue;
        sc[nsc++] = (DbgScope){ s, bounds[lo], l };
    }
    /* An owner's cell has a cleanup, and C has no jump into the scope of
     * one: an owner's block widens to the gotos that enter it from
     * outside, which leaves it in scope, flag clear, before its value.
     * Until nothing changes. */
    for (uint32_t i = 0; i < njump; i++)
        jump[i].e = jump[i].l < nlab ? lab[jump[i].l] : -1;
    if (njump)
        qsort(jump, njump, sizeof *jump, jump_cmp);
    for (uint32_t i = 0; i < nsc; i++) {
        if (cand[sc[i].l] != 2)
            continue;
        for (bool wide = true; wide;) {
            wide = false;
            uint32_t lo = 0, hi = njump;
            while (lo < hi) {
                uint32_t mid = lo + (hi - lo) / 2;
                if (jump[mid].e < sc[i].s)
                    lo = mid + 1;
                else
                    hi = mid;
            }
            for (; lo < njump && jump[lo].e < sc[i].e; lo++) {
                long js = jump[lo].s;
                if (js >= sc[i].s && js < sc[i].e)
                    continue;
                /* The statement boundaries around the goto. */
                uint32_t a = 0, z = nbounds;
                while (a < z) {
                    uint32_t mid = a + (z - a) / 2;
                    if (bounds[mid] <= js)
                        a = mid + 1;
                    else
                        z = mid;
                }
                if (!a || a >= nbounds)
                    break;
                if (bounds[a - 1] < sc[i].s)
                    sc[i].s = bounds[a - 1], wide = true;
                if (bounds[a] > sc[i].e)
                    sc[i].e = bounds[a], wide = true;
                break;
            }
        }
    }
    qsort(sc, nsc, sizeof *sc, dbg_scope_cmp);
    /* Nested: a block that starts inside another and ends after it
     * widens that one, and the ones around it, to its end. */
    uint32_t *stack = malloc((nsc + 1) * sizeof *stack), ns = 0;
    if (!stack) {
        nsc = 0;
        goto done;
    }
    for (uint32_t i = 0; i < nsc; i++) {
        while (ns && sc[stack[ns - 1]].e <= sc[i].s)
            ns--;
        for (uint32_t k = 0; k < ns; k++)
            if (sc[stack[k]].e < sc[i].e)
                sc[stack[k]].e = sc[i].e;
        stack[ns++] = i;
    }
    free(stack);
    /* Nesting widens blocks too: an owner whose block a goto still
     * enters from outside stays out. */
    for (uint32_t i = 0; i < nsc; i++) {
        scoped[sc[i].l] = 1;
        if (cand[sc[i].l] != 2)
            continue;
        uint32_t lo = 0, hi = njump;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (jump[mid].e < sc[i].s)
                lo = mid + 1;
            else
                hi = mid;
        }
        for (; lo < njump && jump[lo].e < sc[i].e; lo++)
            if (jump[lo].s < sc[i].s || jump[lo].s >= sc[i].e) {
                scoped[sc[i].l] = 0;
                break;
            }
    }
    /* Named apart: a block with a use of another local of its name that
     * is not in a block of that name nested in it. Until nothing changes. */
    long *rs = calloc(nl + 1, sizeof *rs), *re = calloc(nl + 1, sizeof *re);
    uint32_t *ri = calloc(nl + 1, sizeof *ri);   /* blocks of one extent: later is inner */
    for (uint32_t i = 0; rs && re && ri && i < nsc; i++)
        rs[sc[i].l] = sc[i].s, re[sc[i].l] = sc[i].e, ri[sc[i].l] = i;
    for (bool changed = rs && re && ri; changed;) {
        changed = false;
        for (uint32_t i = 0; i < nsc; i++) {
            LocalId l = sc[i].l;
            if (!scoped[l])
                continue;
            /* The locals of l's name: a run of names[]. */
            uint32_t a = 0, z = nn;
            while (a < z) {
                uint32_t mid = a + (z - a) / 2;
                if (strcmp(names[mid].base, bases[l]) < 0)
                    a = mid + 1;
                else
                    z = mid;
            }
            for (uint32_t j = a; j < nn && !strcmp(names[j].base, bases[l]); j++) {
                LocalId m = names[j].l;
                if (m == l || (scoped[m] && ri[m] > i && rs[m] >= sc[i].s && re[m] <= sc[i].e))
                    continue;
                if (refs_in(refs + rbase[m], nref[m], sc[i].s, sc[i].e)) {
                    scoped[l] = 0;
                    changed = true;
                    break;
                }
            }
        }
    }
    if (!rs || !re || !ri)
        memset(scoped, 0, nl * sizeof *scoped);
    free(rs), free(re), free(ri);
    uint32_t k = 0;
    for (uint32_t i = 0; i < nsc; i++)
        if (scoped[sc[i].l])
            sc[k++] = sc[i];
    nsc = k;
done:
    free(names), free(bases), free(dup), free(cand), free(nref), free(rbase), free(dead), free(refs);
    free(lab), free(jump);
    if (!nsc) {
        free(sc);
        sc = NULL;
    }
    *out = sc;
    return nsc;
}

/* Writes the function's text t[0..len) to g->out with its named locals
 * renamed (above). */
static void debug_names(Cgen *g, const KirBody *b, const char *t, size_t len, const uint32_t *scoped)
{
    /* used: what C, the text and the function-scope locals have taken;
     * resv: what C and the text have. */
    NameSet used = { 0 }, resv = { 0 };
    for (size_t i = 0; i < sizeof c_reserved / sizeof *c_reserved; i++) {
        ns_has(&used, c_reserved[i], strlen(c_reserved[i]), true);
        ns_has(&resv, c_reserved[i], strlen(c_reserved[i]), true);
    }
    size_t tok, tn;
    bool bp;
    /* Every identifier of the text, but a directive's name and an
     * attribute's (at depth 2 of `__attribute__((...))`), which are not
     * looked up as names, and a member's, which C keeps apart from
     * ordinary names: after `.` or `->`, or declared in the body of a
     * `struct` or `union` (a compound literal's), before `;`, `,`, `[`
     * or `:`. */
    int adepth = -1;
    uint32_t depth = 0, sbody[16], nsb = 0;
    bool agg = false;
    for (size_t i = 0; i < len;) {
        if (adepth >= 0 && (t[i] == '(' || t[i] == ')')) {
            adepth += t[i] == '(' ? 1 : -1;
            if (adepth == 0)
                adepth = -1;
            i++;
            continue;
        }
        if (t[i] == '{') {
            if (agg && nsb < 16)
                sbody[nsb++] = depth;
            agg = false;
            depth++;
        } else if (t[i] == '}') {
            depth--;
            if (nsb && sbody[nsb - 1] == depth)
                nsb--;
        } else if (t[i] == ';' || t[i] == '(' || t[i] == ')' || t[i] == '=') {
            agg = false;
        }
        i = c_token(t, i, len, &tok, &tn);
        if (!tn)
            continue;
        if (tn == 13 && !memcmp(t + tok, "__attribute__", 13)) {
            adepth = 0;
            continue;
        }
        if ((tn == 6 && !memcmp(t + tok, "struct", 6)) || (tn == 5 && !memcmp(t + tok, "union", 5)))
            agg = true;
        size_t k = tok;
        while (k > 0 && (t[k - 1] == ' ' || t[k - 1] == '\t'))
            k--;
        if (adepth == 2 || (k > 0 && (t[k - 1] == '#' || t[k - 1] == '.' || (k > 1 && t[k - 1] == '>' && t[k - 2] == '-'))))
            continue;
        if (nsb && sbody[nsb - 1] + 1 == depth) {
            size_t j = i;
            while (j < len && (t[j] == ' ' || t[j] == '\t'))
                j++;
            if (j < len && (t[j] == ';' || t[j] == ',' || t[j] == '[' || t[j] == ':'))
                continue;
        }
        if (c_local_ref(t + tok, tn, &bp) == UINT32_MAX) {
            ns_has(&used, t + tok, tn, true);
            ns_has(&resv, t + tok, tn, true);
        }
    }
    uint32_t nl = b->locals.len;
    char **nm = calloc(nl + 1, sizeof *nm);
    uint8_t *byp = calloc(nl + 1, 1);
    if (!nm || !byp) {
        fwrite(t, 1, len, g->out);
        free(nm), free(byp), ns_free(&used), ns_free(&resv);
        return;
    }
    /* The names a suffix must not make: a scoped binding's
     * (debug_scopes), which may be the same as a function-scope one's
     * only when that is its own name. */
    NameSet sbase = { 0 };
    char base[96];
    for (LocalId l = 1; l < nl; l++)
        if (scoped && scoped[l] && debug_base(g, b, l, base, sizeof base))
            ns_has(&sbase, base, strlen(base), true);
    /* The program's bindings and parameters first, then the compiler's
     * named locals (a contract's `result`), which take a suffix; then the
     * scoped bindings, each in its own C block, under their own names
     * unless C or the text reserves them. */
    for (LocalId x = 0; x < 3 * nl; x++) {
        LocalId l = x % nl;
        uint32_t pass = x / nl;
        const KirLocal *lo = &b->locals.items[l];
        bool sc = scoped && scoped[l];
        uint32_t want = sc ? 2 : lo->user || lo->is_param ? 0 : 1;
        if (!l || nm[l] || pass != want || !debug_base(g, b, l, base, sizeof base))
            continue;
        char cand[112];
        snprintf(cand, sizeof cand, "%s", base);
        if (sc && !ns_has(&resv, cand, strlen(cand), false)) {
            nm[l] = heap_strndup(cand, strlen(cand));
            continue;
        }
        for (uint32_t k = 2; ns_has(&used, cand, strlen(cand), false)
                             || (k > 2 && ns_has(&sbase, cand, strlen(cand), false)); k++)
            snprintf(cand, sizeof cand, "%s_%u", base, k);
        ns_has(&used, cand, strlen(cand), true);
        nm[l] = heap_strndup(cand, strlen(cand));
        byp[l] = l <= b->nparams && body_byptr(g, b, l) && !byptr_copied(g, b, l);
    }
    ns_free(&sbase);
    for (LocalId l = 1; l < nl; l++)
        /* `defined` is a valid local but cannot be a macro or #undef operand. */
        if (nm[l] && strcmp(nm[l], "defined"))
            emit(g, "#pragma push_macro(\"%s\")\n#undef %s\n", nm[l], nm[l]);
    size_t from = 0;
    for (size_t i = 0; i < len;) {
        i = c_token(t, i, len, &tok, &tn);
        if (!tn)
            continue;
        uint32_t l = c_local_ref(t + tok, tn, &bp);
        if (l >= nl || !nm[l] || bp != (bool)byp[l])
            continue;
        if (tok > 0 && (t[tok - 1] == '.' || (tok > 1 && t[tok - 1] == '>' && t[tok - 2] == '-')))
            continue;
        fwrite(t + from, 1, tok - from, g->out);
        fputs(nm[l], g->out);
        from = tok + tn;
    }
    fwrite(t + from, 1, len - from, g->out);
    for (LocalId l = 1; l < nl; l++)
        if (nm[l] && strcmp(nm[l], "defined"))
            emit(g, "#pragma pop_macro(\"%s\")\n", nm[l]);
    for (LocalId l = 0; l <= nl; l++)
        free(nm[l]);
    free(nm), free(byp);
    ns_free(&used);
    ns_free(&resv);
}

static bool inline_inst(Cgen *g, InstId inst);

static void emit_body(Cgen *g, const KirBody *b, const char *name, bool owned)
{
    Compiler *c = g->c;
    g->b = b;
    g->fn_sym = inst_sym(g, b->inst);
    g->line_file = UINT32_MAX;
    uint32_t entry_file = 0, entry_line = 0;
    bool entry = body_place(g, b, &entry_file, &entry_line);
    g->neutral = g->kp->instances.items[b->inst].kind == KI_COMPARE;
    /* Literals and blocks have their own function and location. */
    g->track = !b->closure && inst_tracks(g, b->inst);
    size_t size = b->blocks.len;
    for (BlockId bb = 0; bb < b->blocks.len; bb++)
        size += b->blocks.items[bb].stmts.len;
    bool long_fn = size > LONG_FUNCTION;
    g->rec->long_fn |= long_fn;
    g->cells = false;
    g->fflag = NULL;
    g->nfflag = 0;
    g->ret_ptr = body_retptr(g, b);
    emit_frame_cleanup(g, b, name, long_fn);
    plan_forwards(g, b);
    plan_addr_taken(g, b);
    /* The statements first, into a buffer: the cells depend on which
     * addresses they take. */
    FILE *saved = g->out;
    char *text = NULL;
    size_t len = 0;
    g->out = platform_capture_open(&text, &len);
    if (!g->out) {
        g->out = saved;
        unsupported(g, "a function (out of memory)");
        cg_body_release(g);
        free(g->fwd);
        g->fwd = NULL;
        addr_taken_free(g);
        g->b = NULL;
        g->neutral = false;
        g->track = false;
        g->frame = g->r0 = g->cells = g->ret_ptr = false;
        return;
    }
    g->hoist = true;
    /* Where each block, statement and return's flag clears begin in the
     * text, for plan_scopes. */
    uint32_t nb = b->blocks.len;
    uint32_t *sbase = long_fn ? NULL : malloc((nb + 1) * sizeof *sbase);
    long *soff = long_fn ? NULL : malloc((size + 1) * sizeof *soff);
    long *bstart = long_fn ? NULL : malloc((nb + 1) * sizeof *bstart);
    long *bend = long_fn ? NULL : malloc((nb + 1) * sizeof *bend);
    g->rcs = long_fn ? NULL : malloc((nb + 1) * sizeof *g->rcs);
    g->rce = long_fn ? NULL : malloc((nb + 1) * sizeof *g->rce);
    bool offsets = sbase && soff && bstart && bend && g->rcs && g->rce;
    if (!offsets) {
        free(g->rcs), free(g->rce);
        g->rcs = g->rce = NULL;
    }
    BlockId *order = offsets ? malloc((nb + 1) * sizeof *order) : NULL;
    uint32_t *pos = offsets ? malloc((nb + 1) * sizeof *pos) : NULL, nreach = nb;
    if (offsets && (!order || !pos || !block_order(b, order, pos, &nreach, c->opt_debug))) {
        free(order), free(pos);
        order = NULL, pos = NULL;
    }
    uint32_t ns = 0;
    for (BlockId p = 0; p < b->blocks.len; p++) {
        BlockId bb = order ? order[p] : p;
        g->cur_bb = bb;
        if (offsets) {
            bstart[bb] = ftell(g->out);
            g->rcs[bb] = g->rce[bb] = -1;
            sbase[bb] = ns;
        }
        emit(g, "bb%u:;\n", bb);
        const KirBlock *blk = &b->blocks.items[bb];
        for (uint32_t i = 0; i < blk->stmts.len; i++) {
            if (offsets)
                soff[ns++] = ftell(g->out);
            emit_stmt(g, &blk->stmts.items[i]);
        }
        if (offsets)
            soff[ns++] = ftell(g->out);
        emit_term(g, &blk->term);
        if (offsets)
            bend[bb] = ftell(g->out);
    }
    cg_finish_capture(g->out, &text, &len);
    g->out = saved;
    uint8_t *addr = NULL;
    if (g->cells) {
        addr = calloc(b->locals.len + 1, 1);
        if (!addr) {
            unsupported(g, "a function (out of memory)");
        } else {
            frame_addressed(text, len, addr, b->locals.len);
            /* With --opt=debug, every owner stays a variable, its cell
             * pointing at it. */
            if (c->opt_debug)
                memset(addr + 1, 1, b->locals.len ? b->locals.len - 1 : 0);
            /* A result written through bhop_out is the caller's memory:
             * its cell points at it. */
            if (g->ret_ptr)
                addr[0] = 1;
            emit_frame_cells(g, b, name, addr);
        }
    }
    CgScopes S;
    memset(&S, 0, sizeof S);
    /* With --opt=debug, no scopes for the C compiler's sake, but the
     * bindings' own (debug_scopes). */
    if (offsets && !c->opt_debug && (!g->cells || addr) && order
        && plan_scopes(g, b, text, bend, soff, sbase, order, pos, nreach, addr, &S)) {
        g->scoped = S.sc;
        g->scope_saved = S.saved;
    }
    uint32_t *dscoped = NULL;
    DbgScope *dsc = NULL;
    uint32_t ndsc = 0;
    /* The text of the blocks the entry reaches: the bindings' blocks
     * leave out the rest, which may use a binding outside its block. */
    size_t rlen = order && nreach < nb ? (size_t)bstart[order[nreach]] : len;
    if (c->opt_debug && offsets && !g->neutral && (dscoped = calloc(b->locals.len + 1, sizeof *dscoped))) {
        long *bounds = malloc((ns + 2 * (size_t)nb + 1) * sizeof *bounds);
        if (bounds) {
            uint32_t n = 0;
            for (uint32_t i = 0; i < ns; i++)
                bounds[n++] = soff[i];
            for (BlockId bb = 0; bb < nb; bb++)
                bounds[n++] = bstart[bb], bounds[n++] = bend[bb];
            ndsc = debug_scopes(g, b, text, rlen, bounds, n, dscoped, &dsc);
            free(bounds);
            g->scoped = dscoped;
        }
    }
    /* BHOP_UNOPT: gcc compiles a long function without optimization and
     * the rest of its file with; with another compiler, the driver
     * compiles the whole file at -O0 (DESIGN.md 6). A function with a
     * frame record is not inlined: the unwind frees a record when it
     * reaches the frame the record is in, before that frame's cleanups,
     * which must not be a caller's. */
    /* A function of the program keeps its own code, and so its symbol
     * (test-contract 1), where every call of it is inlined too. Not a
     * kernel function (kernel_inst), whose code is made to be inlined,
     * nor a std function that is not an instance: std's are all written
     * whether the program calls them or not, and keeping them all made
     * gcc compile each one, about 0.4 s on every build. */
    uint8_t ik = g->kp->instances.items[b->inst].kind;
    const Decl *fd = g->kp->instances.items[b->inst].fn ? decl_get(c, g->kp->instances.items[b->inst].fn) : NULL;
    bool keep = (ik == KI_FN || ik == KI_CLOSURE) && !kernel_inst(g, b->inst)
                && (ik == KI_CLOSURE || g->kp->instances.items[b->inst].ntargs || !fd || !file_in_std(c, fd->file));
    /* --opt=debug: the function's text, to rename its locals (debug_names). */
    FILE *fn_out = g->out;
    char *fn_text = NULL;
    size_t fn_len = 0;
    if (c->opt_debug && !g->neutral) {
        g->out = platform_capture_open(&fn_text, &fn_len);
        if (!g->out)
            g->out = fn_out;
    }
    emit(g, "\n/* %s */\n", g->fn_sym);
    /* The function's entry, its variables and the stack check are at the
     * line of its declaration, not at the last line written before it. */
    if (entry)
        emit_line_at(g, entry_file, entry_line);
    /* `@noinline` and `@inline` (spec 4.7): an `@inline` function is
     * `inline` in its own translation unit too, where gcc -O1 inlines
     * only what is declared so. */
    bool noinline = (g->frame && !g->cells) || (ik == KI_FN && fd && (fd->attrs & DA_NOINLINE));
    bool small_closure = false;
    if (!c->opt_debug && ik == KI_CLOSURE && b->blocks.len <= 2) {
        uint32_t stmts = 0;
        for (uint32_t bi = 0; bi < b->blocks.len; bi++)
            stmts += b->blocks.items[bi].stmts.len;
        small_closure = stmts <= 16;
    }
    bool inl = !noinline && !long_fn && (inline_inst(g, b->inst) || small_closure);
    emit(g, "%s%s%s%s%s", sc_def(owned), long_fn ? "BHOP_UNOPT " : "", noinline ? "__attribute__((noinline)) " : "",
         keep ? "__attribute__((used)) " : "", inl ? "inline " : "");
    emit_signature(g, b, name);
    /* The brace on the signature's line: the entry is at the brace's. */
    emit(g, " {\n");
    /* The variables and the stack check, then the statements, through
     * put_pinned. The entry is at the function's line and the stack check
     * at the first statement's, so that a debugger stopping at the
     * function, past its prologue, stops at the first statement. */
    LinePin lp = { entry ? entry_line : 0, true, false, NULL, { 0 }, 0 };
    for (const char *t = text; t && t < text + len;) {
        const char *nl = memchr(t, '\n', (size_t)(text + len - t));
        if (!nl)
            break;
        if (nl - t > 6 && !memcmp(t, "#line ", 6)) {
            put_line_directive(g, &lp, t, (size_t)(nl - t));
            lp.line = (uint32_t)strtoul(t + 6, NULL, 10);
            lp.moved = false;
            break;
        }
        t = nl + 1;
    }
    FILE *body_out = g->out;
    char *pro = NULL;
    size_t plen = 0;
    g->out = platform_capture_open(&pro, &plen);
    if (!g->out)
        g->out = body_out;
    if (g->ret_ptr)
        emit(g, "#define _0 (*bhop_out)\n");
    for (LocalId l = 1; l <= b->nparams && l < b->locals.len; l++) {
        if (!body_byptr(g, b, l))
            continue;
        if (byptr_copied(g, b, l)) {
            emit(g, "    ");
            emit_held_ctype(g, b->locals.items[l].type);
            emit(g, " _%u = *bhop_p%u;\n", l, l);
        } else {
            emit(g, "#define _%u (*bhop_p%u)\n", l, l);
        }
    }
    if (b->closure) {
        emit(g, "    ");
        emit_ctype(g, b->locals.items[1].type);
        emit(g, " _1 = bhop_env;\n");
    }
    for (LocalId l = 0; l < b->locals.len; l++) {
        if (l >= 1 && l <= b->nparams)
            continue;
        TypeId t = repr(g, b->locals.items[l].type);
        /* A `void` local is held (3.2), but not the result of a
         * function that returns nothing. */
        if (t == TY_NEVER || (t == TY_VOID && l == 0) || (l == 0 && g->ret_ptr))
            continue;
        if (cell_of(g, b, addr, l) != UINT32_MAX || (S.sc && S.sc[l]) || (dscoped && dscoped[l]))
            continue;
        if (b->locals.items[l].is_flag && ((addr && g->cells) || (g->frame && !g->cells))) {
            bool celled = false;
            for (LocalId o = 1; o < b->locals.len && !celled; o++)
                celled = b->locals.items[o].flag == l && cell_of(g, b, addr, o) != UINT32_MAX;
            if (celled)
                continue;
        }
        emit(g, "    ");
        emit_held_ctype(g, t);
        emit(g, b->locals.items[l].is_flag ? " _%u = 0;" : " _%u;", l);
        if (b->locals.items[l].name)
            emit(g, "  /* %s */", sym_text(&c->names, b->locals.items[l].name));
        emit(g, "\n");
    }
    for (uint32_t i = 0; i < b->operands.len; i++) {
        const KirOperand *o = &b->operands.items[i];
        if (!hoisted_const(g, o))
            continue;
        /* Qualify the constant itself, not the pointee of a pointer. */
        emit(g, "    static ");
        emit_ctype(g, o->type);
        emit(g, " const bhop_c%u = ", i);
        emit_const_in(g, o->type, &b->consts.items[o->konst], true);
        emit(g, ";\n");
    }
    /* The stack check precedes frame ownership setup; its short guard
     * scope covers already-moved arguments in sanitizer builds. Only
     * reachable text can prevent the small-leaf exemption. */
    emit_stack_check(g, b, !long_fn && !g->frame && !g->cells && !text_calls(text, rlen));
    emit_frame_decl(g, b, name, addr);
    /* In a long function, every variable is kept in memory: gcc's
     * liveness of the variables it keeps in registers costs the number
     * of variables times the number of blocks, even without optimization.
     * Taking the address is enough to keep it in memory at -O0. */
    if (long_fn)
        for (LocalId l = 1; l < b->locals.len; l++) {
            TypeId t = repr(g, b->locals.items[l].type);
            if (t != TY_VOID && t != TY_NEVER && cell_of(g, b, addr, l) == UINT32_MAX)
                emit(g, "    (void)&_%u;\n", l);
        }
    if (g->out != body_out) {
        cg_finish_capture(g->out, &pro, &plen);
        g->out = body_out;
        put_pinned(g, &lp, pro, plen);
    }
    free(pro);
    if (ndsc) {
        /* The bindings' blocks (debug_scopes): at each offset the blocks
         * closing, inner first, then the ones opening, outer first. */
        long at = 0;
        uint32_t *open = malloc(ndsc * sizeof *open), nopen = 0, next = 0;
        while (open && (next < ndsc || nopen)) {
            bool closing = nopen && (next >= ndsc || dsc[open[nopen - 1]].e <= dsc[next].s);
            long to = closing ? dsc[open[nopen - 1]].e : dsc[next].s;
            put_pinned(g, &lp, text + at, (size_t)(to - at));
            at = to;
            if (closing) {
                put_pinned(g, &lp, "    }\n", 6);
                nopen--;
                continue;
            }
            char *d = NULL;
            size_t dl = 0;
            FILE *so = g->out;
            g->out = platform_capture_open(&d, &dl);
            if (!g->out) {
                g->out = so;
                break;
            }
            LocalId l = dsc[next].l;
            emit(g, "    { ");
            emit_held_ctype(g, repr(g, b->locals.items[l].type));
            emit(g, " _%u;", l);
            /* An owner's cell (emit_frame_decl) is in its block too. */
            if (g->frame && g->cells && frame_glue(g, b, l))
                emit(g, " struct kpp_%s_%u bhop_p%u __attribute__((cleanup(kcp_%s_%u))) = { &_%u, &_%u };", name,
                     l, l, name, l, l, b->locals.items[l].flag);
            emit(g, "\n");
            cg_finish_capture(g->out, &d, &dl);
            g->out = so;
            put_pinned(g, &lp, d, dl);
            free(d);
            open[nopen++] = next++;
        }
        free(open);
        if ((size_t)at < rlen)
            put_pinned(g, &lp, text + at, rlen - (size_t)at);
    } else if (!S.n) {
        if (len)
            put_pinned(g, &lp, text, len);
    } else {
        /* Each block, in the C blocks of the scopes it is in: a scope
         * opens after the label of its first block and closes after its
         * last block. */
        uint32_t *open = malloc(S.n * sizeof *open), nopen = 0, next = 0;
        for (BlockId p = 0; p < nreach; p++) {
            BlockId bb = order[p];
            long lend = soff[sbase[bb]];
            put_pinned(g, &lp, text + bstart[bb], (size_t)(lend - bstart[bb]));
            for (; next < S.n && S.s[next].lo == p; next++) {
                if (open)
                    open[nopen++] = next;
                char *st = NULL;
                size_t sl = 0;
                FILE *so = g->out;
                g->out = platform_capture_open(&st, &sl);
                if (!g->out) {
                    g->out = so;
                    pin_flush(g, &lp);
                    open_scope(g, b, &S, next, name);
                    lp.moved = true;
                    continue;
                }
                open_scope(g, b, &S, next, name);
                cg_finish_capture(g->out, &st, &sl);
                g->out = so;
                put_pinned(g, &lp, st, sl);
                free(st);
            }
            if (g->rcs[bb] >= 0) {
                put_pinned(g, &lp, text + lend, (size_t)(g->rcs[bb] - lend));
                for (uint32_t i = 0; i < g->nfflag; i++) {
                    uint32_t f = g->fflag[i], s1 = S.sc[f];
                    if (s1 && (S.s[s1 - 1].lo > p || S.s[s1 - 1].hi < p))
                        continue;
                    char clr[32];
                    int cn = snprintf(clr, sizeof clr, "    _%u = 0;\n", f);
                    put_pinned(g, &lp, clr, (size_t)cn);
                }
                put_pinned(g, &lp, text + g->rce[bb], (size_t)(bend[bb] - g->rce[bb]));
            } else {
                put_pinned(g, &lp, text + lend, (size_t)(bend[bb] - lend));
            }
            while (nopen && S.s[open[nopen - 1]].hi == p) {
                put_pinned(g, &lp, "    }\n", 6);
                nopen--;
            }
        }
        free(open);
    }
    free(text);
    put_pinned(g, &lp, "}\n", 2);
    pin_flush(g, &lp);
    free(lp.file);
    for (LocalId l = 1; l <= b->nparams && l < b->locals.len; l++)
        if (body_byptr(g, b, l) && !byptr_copied(g, b, l))
            emit(g, "#undef _%u\n", l);
    if (g->ret_ptr)
        emit(g, "#undef _0\n");
    free(g->fwd);
    g->fwd = NULL;
    addr_taken_free(g);
    emit_frame_undef(g, b, addr);
    if (g->out != fn_out) {
        cg_finish_capture(g->out, &fn_text, &fn_len);
        g->out = fn_out;
        debug_names(g, b, fn_text, fn_len, dscoped);
    }
    free(fn_text);
    free(dscoped), free(dsc);
    free(addr);
    scopes_free(&S);
    free(sbase), free(soff), free(bstart), free(bend), free(order), free(pos), free(g->rcs), free(g->rce);
    g->rcs = g->rce = NULL;
    g->scoped = NULL;
    g->scope_saved = 0;
    cg_body_release(g);
    g->b = NULL;
    g->fn_sym = NULL;
    g->anchor_file = UINT32_MAX;
    g->hoist = false;
    g->neutral = false;
    g->track = false;
    g->frame = g->r0 = g->cells = g->ret_ptr = false;
    g->fflag = NULL;
    g->nfflag = 0;
}

/* ---- Exported functions (13.5) ------------------------------------------------ */

/* The `@export` function that instance inst is, or 0. */
static DeclId exported(Cgen *g, InstId inst)
{
    const KirInstance *in = &g->kp->instances.items[inst];
    if (in->kind != KI_FN || in->ntargs || (decl_get(g->c, in->fn)->attrs & DA_EXPORT) == 0)
        return 0;
    return in->fn;
}

/* The C symbol of `@export` function d. */
static const char *export_sym(Cgen *g, DeclId d)
{
    uint32_t sym = 0;
    u32map_get(&g->c->prog->export_names, d, &sym);
    return sym_text(&g->c->names, sym);
}

/* `R sym(P, ...)`, the C entry point of an exported function of
 * signature s. A definition names its parameters bhop_a<i> and needs
 * their types complete. */
static void emit_export_head(Cgen *g, const FnSig *s, const char *sym, bool def)
{
    if (sig_void(g, s))
        emit(g, "void");
    else
        emit_ctype_v(g, s->ret, def);
    emit(g, " %s(", sym);
    if (s->n == 0)
        emit(g, "void");
    for (uint32_t i = 0; i < s->n; i++) {
        if (i)
            emit(g, ", ");
        emit_ctype_v(g, sig_value_type(g, s, i), def);
        if (def)
            emit(g, " bhop_a%u", i);
    }
    emit(g, ")");
}

/* The entry point of exported instance inst, whose code is name: it
 * calls the function as BunnyHopper does, between bhop_export_enter and
 * bhop_export_leave, which attach and detach a foreign thread (13.5). */
static void emit_export_def(Cgen *g, const FnSig *s, InstId inst, const char *name)
{
    emit(g, "\n");
    emit_export_head(g, s, export_sym(g, exported(g, inst)), true);
    emit(g, "\n{\n    int bhop_x = bhop_export_enter();\n    ");
    bool v = sig_void(g, s);
    if (!v) {
        emit_ctype_v(g, s->ret, true);
        emit(g, s->ret_ptr ? " bhop_r;\n    " : " bhop_r = ");
    }
    emit(g, "%s(%s", name, s->ret_ptr ? "&bhop_r" : "");
    for (uint32_t i = 0; i < s->n; i++)
        emit(g, "%s%sbhop_a%u", i || s->ret_ptr ? ", " : "", s->mode[i] == SIG_BYREF || s->mode[i] == SIG_BYPTR ? "&" : "", i);
    if (s->track)
        emit_track_arg(g, s->n || s->ret_ptr, NULL);
    emit(g, ");\n    bhop_export_leave(bhop_x);\n%s}\n", v ? "" : "    return bhop_r;\n");
}

/* Whether instance inst is of an `@inline` function, whose code another
 * module's translation unit copies (cg_write_tu): not with --opt=debug,
 * not an `@export` one, whose code defines its C symbol too, nor a
 * kernel function's, whose code is made to be inlined already. */
static bool inline_inst(Cgen *g, InstId inst)
{
    const KirInstance *in = &g->kp->instances.items[inst];
    if (g->c->opt_debug || in->kind != KI_FN || !in->fn)
        return false;
    uint16_t a = decl_get(g->c, in->fn)->attrs;
    return (a & DA_INLINE) && !(a & (DA_NOINLINE | DA_EXPORT)) && !kernel_inst(g, inst);
}

/* An enum hook has its cleanup boundary in the definition, so callers
 * and cached type glue need no information about the hook's body. */
bool enum_drop_hook(Cgen *g, InstId inst)
{
    const KirInstance *in = &g->kp->instances.items[inst];
    if (in->kind != KI_FN || !in->fn)
        return false;
    const Decl *d = decl_get(g->c, in->fn);
    if (!d->owner || (d->attrs & (DA_EXPORT | DA_EXTERN)))
        return false;
    const Decl *owner = decl_get(g->c, d->owner);
    return owner->kind == DK_ENUM && owner->drop == in->fn;
}

/* Small drop dispatches can fold into a caller that already tested the
 * tag. Bound both the switch and its payload work to limit code growth. */
bool inline_enum_drop(Cgen *g, TypeId t)
{
    Compiler *c = g->c;
    if (c->opt_debug || type_kind(c, t) != TY_ENUM)
        return false;
    DeclId dd = type_decl(c, t);
    uint32_t count = decl_get(c, dd)->count;
    if (count > 8)
        return false;
    uint32_t fields = 0;
    for (uint32_t i = 0; i < count; i++)
        fields += decl_variant(c, dd, i)->field_count;
    return fields <= 8;
}

enum { DROP_GUARD_LIMIT = 64 };

static bool drop_guard_operand(const KirBody *b, const KirOperand *o, uint64_t known,
                               const uint32_t *locals, uint32_t *out)
{
    if (o->type != TY_BOOL && o->type != TY_U32)
        return false;
    if (o->kind == KO_CONST) {
        const ConstValue *v = &b->consts.items[o->konst];
        if ((v->kind != CV_INT && v->kind != CV_BOOL) || v->neg || v->mag > UINT32_MAX)
            return false;
        *out = (uint32_t)v->mag;
        return true;
    }
    const KirPlace *p = &o->place;
    if (o->kind != KO_COPY || p->base_kind != KB_LOCAL || p->nproj ||
        p->base >= DROP_GUARD_LIMIT || !(known & (UINT64_C(1) << p->base)))
        return false;
    *out = locals[p->base];
    return true;
}

/* Follow a short, effect-free prefix for one tag. Anything beyond tag
 * tests, scalar temporaries and branches requires the ordinary hook. */
static bool drop_guard_returns(const KirBody *b, uint32_t tag)
{
    uint32_t locals[DROP_GUARD_LIMIT];
    uint64_t known = 0;
    BlockId bb = 0;
    for (unsigned step = 0; step < DROP_GUARD_LIMIT; step++) {
        const KirBlock *block = &b->blocks.items[bb];
        for (uint32_t i = 0; i < block->stmts.len; i++) {
            const KirStmt *st = &block->stmts.items[i];
            if (st->kind == KS_STORAGE_DEAD) {
                if (st->local < DROP_GUARD_LIMIT)
                    known &= ~(UINT64_C(1) << st->local);
                continue;
            }
            const KirPlace *dst = &st->place;
            const KirRvalue *rv = &st->rv;
            if (st->kind != KS_ASSIGN || dst->base_kind != KB_LOCAL || dst->nproj ||
                dst->base < 2 || dst->base >= DROP_GUARD_LIMIT || rv->flags ||
                (dst->type != TY_BOOL && dst->type != TY_U32))
                return false;
            uint32_t value;
            const KirOperand *ops = rv->nops ? b->operands.items + rv->first_op : NULL;
            if (rv->kind == KR_DISCRIMINANT) {
                const KirPlace *p = &rv->place;
                if (p->base_kind != KB_LOCAL || p->base != 1 || p->nproj != 1 ||
                    b->projs.items[p->first_proj].kind != KP_DEREF)
                    return false;
                value = tag;
            } else if (rv->kind == KR_USE && rv->nops == 1) {
                if (!drop_guard_operand(b, ops, known, locals, &value))
                    return false;
            } else if (rv->kind == KR_BINARY && rv->nops == 2 && (rv->op == BOP_EQ || rv->op == BOP_NE)) {
                uint32_t left, right;
                if (!drop_guard_operand(b, ops, known, locals, &left) ||
                    !drop_guard_operand(b, ops + 1, known, locals, &right))
                    return false;
                value = rv->op == BOP_EQ ? left == right : left != right;
            } else {
                return false;
            }
            locals[dst->base] = value;
            known |= UINT64_C(1) << dst->base;
        }
        const KirTerm *term = &block->term;
        if (term->kind == KT_RETURN)
            return true;
        if (term->kind == KT_GOTO) {
            bb = term->target;
        } else if (term->kind == KT_BRANCH) {
            uint32_t value;
            if (!drop_guard_operand(b, b->operands.items + term->first_op, known, locals, &value))
                return false;
            bb = value ? term->target : term->other;
        } else {
            return false;
        }
    }
    return false;
}


static void emit_enum_drop(Cgen *g, const KirBody *b, const FnSig *s, const char *name, bool owned)
{
    const char *impl = cat(g, name, "_body", "", "");
    emit_body(g, b, impl, false);
    g->track = s->track;
    TypeId t = repr(g, type_elem(g->c, s->p[0]));
    emit(g, "\n%s%s", sc_def(owned), inline_enum_drop(g, t) ? "inline __attribute__((always_inline)) " : "");
    emit_signature(g, b, name);
    emit(g, " {\n");
    uint32_t variants = decl_get(g->c, type_decl(g->c, t))->count;
    if (!g->c->opt_debug && variants <= DROP_GUARD_LIMIT) {
        bool guard = false;
        for (uint32_t tag = 0; tag < variants; tag++) {
            if (!drop_guard_returns(b, tag))
                continue;
            if (!guard) {
                emit(g, "    switch (_1->tag) {\n");
                guard = true;
            }
            emit(g, "    case %u: return;\n", tag);
        }
        if (guard)
            emit(g, "    }\n");
    }
    emit(g, "    bhop_cleanup_depth += BHOP_DROPPING;\n    %s(_1%s);\n    bhop_cleanup_depth -= BHOP_DROPPING;\n}\n",
         impl, s->track ? ", bhop_tc" : "");
    g->track = false;
}

static void gen_fn(Cgen *g, uint32_t idx)
{
    InstId inst = g->pid.items[idx];
    const CgPiece *p = &g->rec->pieces.items[idx];
    bool owned = !hash_zero(p->owner);
    const char *name = p->name;
    FnSig s;
    SecSave sv;
    if (!fn_sig(g, inst, &s)) {
        unsupported(g, "a function without a body");
        return;
    }
    bool enum_drop = enum_drop_hook(g, inst);
    g->rec->pieces.items[idx].inl = !enum_drop && inline_inst(g, inst);
    if (!sec_open(g, &sv, idx))
        return;
    emit(g, "%s", sc_decl(owned));
    emit_proto(g, &s, name);
    emit_sym(g, name, inst_sym(g, inst));
    emit(g, ";\n");
    bool exp = exported(g, inst) != 0;
    if (exp) {
        emit_export_head(g, &s, export_sym(g, exported(g, inst)), false);
        emit(g, ";\n");
    }
    sec_close(g, &sv, CG_PROTO);
    const KirBody *b = g->sh->by_inst[inst];
    if (!g->define.items[idx] || !b)
        return;
    if (!sec_open(g, &sv, idx))
        return;
    if (enum_drop)
        emit_enum_drop(g, b, &s, name, owned);
    else
        emit_body(g, b, name, owned);
    if (exp) {
        emit_export_def(g, &s, inst, name);
        g->rec->root = true;
        g->rec->c_exports = true;
    }
    sec_close(g, &sv, CG_CODE);
}
/* ---- `extern fn` declarations (13.4) ------------------------------------------- */

/* `bhop_x_<name>`: C function d, which gen_cfn declares in the unit under
 * its symbol: a name of its own, so that the declaration cannot conflict
 * with one of the same symbol that a header the runtime includes makes
 * with other types. */
static const char *cfn_ref(Cgen *g, DeclId d)
{
    const char *sym = sym_text(&g->c->names, decl_get(g->c, d)->name);
    size_t n = strlen(sym) + sizeof "bhop_x_";
    char *buf = arena_alloc(&g->c->arena, n);
    snprintf(buf, n, "bhop_x_%s", sym);
    uint32_t idx = find_piece(g, buf);
    if (idx) {
        need(g, idx - 1, false);
        return g->rec->pieces.items[idx - 1].name;
    }
    need_named(g, buf, CK_CFN, d, 0, false, (Hash){ 0, 0 });
    return buf;
}

/* `extern R bhop_x_<name>(P...) BHOP_SYM("name");`, with `...` after the
 * parameters of a variadic one. */
static void gen_cfn(Cgen *g, uint32_t idx)
{
    Compiler *c = g->c;
    DeclId d = g->pid.items[idx];
    const Decl *dp = decl_get(c, d);
    bool variadic = (ast_node(file_ast(c, dp->file), dp->node)->flags & NF_VARIADIC) != 0;
    if (variadic && !dp->count) {
        unsupported(g, "a variadic `extern fn` without parameters before `..`");
        return;
    }
    SecSave sv;
    if (!sec_open(g, &sv, idx))
        return;
    emit(g, "extern ");
    emit_ctype(g, dp->base);
    emit(g, " %s(", g->rec->pieces.items[idx].name);
    for (uint32_t i = 0; i < dp->count; i++) {
        if (i)
            emit(g, ", ");
        emit_ctype(g, decl_param(c, d, i)->type);
    }
    emit(g, "%s) BHOP_SYM(\"%s\");\n", variadic ? ", ..." : dp->count ? "" : "void",
         sym_text(&c->names, dp->name));
    sec_close(g, &sv, CG_PROTO);
}

/* A call of `extern fn` d: marked as one into C (bhop_c_enter, bhop_rt.h;
 * DESIGN.md 7.2). Variadic arguments are passed as their types are,
 * which C's argument promotions leave alone (13.4). */
static void emit_c_call(Cgen *g, const KirStmt *st, bool void_dest)
{
    const KirRvalue *rv = &st->rv;
    DeclId d = op_at(g, rv->first_op, 0)->decl;
    emit(g, "    ");
    if (!void_dest) {
        emit_place(g, &st->place);
        emit(g, " = ");
    }
    emit(g, "%s(", cfn_ref(g, d));
    for (uint32_t i = 1; i < rv->nops; i++) {
        if (i > 1)
            emit(g, ", ");
        emit_operand(g, op_at(g, rv->first_op, i));
    }
    emit(g, ");\n");
}
/* ---- Method tables and formatters (DESIGN.md 5.5, 6) --------------------------- */

/* `*(T *)self`, or `(T *)self` when the instance takes its receiver by
 * pointer. */
static void emit_self_arg(Cgen *g, const FnSig *s, TypeId t)
{
    emit(g, s->mode[0] ? "(" : "*(");
    emit_ctype(g, t);
    emit(g, " *)self");
}

/* The C name of field i, without its `f_`: of struct d when d is set,
 * else program field i (a payload's). */
const char *step_field_name(Cgen *g, DeclId d, uint32_t i)
{
    return d ? field_name(g, d, i) : cid(g, g->c->prog->fields.items[i].name);
}

static const char *float_kind(TypeId t)
{
    return t == TY_F16 ? "BHOP_F16" : t == TY_BF16 ? "BHOP_BF16" : t == TY_F32 ? "BHOP_F32" : "BHOP_F64";
}

/* A float lane `v` as a double. */
static void emit_as_double(Cgen *g, TypeId t, const char *v)
{
    if (is_half(t))
        emit(g, "bhop_%s_to_f64(%s)", half_name(t), v);
    else
        emit(g, "(double)%s", v);
}

/* `kfmt_<h>(void *self, bhop_fmt *f)`: formats the value at self (std.md
 * 5.1), by its type's `format` or from its elements' formatters. */
void emit_formatter(Cgen *g, uint32_t id, const char *name)
{
    Compiler *c = g->c;
    const KirProgram *kp = g->kp;
    const KirFormatter *fm = &kp->formatters.items[id];
    TypeId t = repr(g, fm->type);
    emit(g, "\n/* %s */\nstatic void %s(void *self, bhop_fmt *f)\n{\n", type_name(c, fm->type), name);
    if (fm->inst) {
        FnSig sg;
        if (!fn_sig(g, fm->inst, &sg) || sg.n < 1) {
            unsupported(g, "a `format` method without a body");
        } else {
            emit(g, "    %s(", fn_ref(g, fm->inst));
            emit_self_arg(g, &sg, fm->type);
            emit(g, ", f");
            if (sg.track)
                emit_track_arg(g, true, NULL);
            emit(g, ");\n");
        }
        emit(g, "}\n");
        return;
    }
    const uint32_t *el = kp->paths.items + fm->first_elem;
    if (type_kind(c, type_underlying(c, fm->type)) == TY_OPTIONAL) {
        /* The value, or `null` aligned as a value is (std.md 5.2). */
        TypeId u = type_underlying(c, fm->type);
        while (type_kind(c, u) == TY_OPTIONAL)
            u = type_underlying(c, type_elem(c, u));
        bool number = type_is_numeric(u) || type_kind(c, u) == TY_COMPLEX;
        if (type_opt_niche(c, type_underlying(c, fm->type))) {
            emit(g, "    if (*(void **)self)\n        %s(self, f);\n", fmt_ref(g, el[0]));
        } else {
            emit(g, "    ");
            emit_ctype(g, t);
            emit(g, " *p = self;\n    if (p->has)\n        %s(%s, f);\n", fmt_ref(g, el[0]),
                 repr(g, type_elem(c, t)) == TY_VOID ? "(void *)(p + 1)" : "&p->value");
        }
        emit(g, "    else\n        bhop_fmt_null(f, %s);\n}\n", number ? "true" : "false");
        return;
    }
    if (type_is_integer(t)) {
        bool sig = t == TY_I8 || t == TY_I16 || t == TY_I32 || t == TY_I64 || t == TY_ISIZE || t == TY_I128;
        emit(g, "    bhop_fmt_%s(f, (bhop_%s)*(", sig ? "i128" : "u128", sig ? "i128" : "u128");
        emit_ctype(g, t);
        emit(g, " *)self);\n");
    } else if (type_is_float(t)) {
        emit(g, "    bhop_fmt_float(f, ");
        char v[64];
        snprintf(v, sizeof v, "*(%s *)self",
                 t == TY_F16 ? "bhop_f16" : t == TY_BF16 ? "bhop_bf16" : t == TY_F32 ? "float" : "double");
        emit_as_double(g, t, v);
        emit(g, ", %s);\n", float_kind(t));
    } else if (t == TY_BOOL) {
        emit(g, "    bhop_fmt_bool(f, *(bool *)self);\n");
    } else if (t == TY_CHAR) {
        emit(g, "    bhop_fmt_char(f, *(uint32_t *)self);\n");
    } else if (t == TY_STR) {
        emit(g, "    bhop_fmt_str(f, *(bhop_str *)self);\n");
    } else if (t == TY_ANYERROR) {
        emit(g, "    bhop_fmt_error(f, (const bhop_error *)self);\n");
    } else {
        switch (type_kind(c, t)) {
        case TY_COMPLEX: {
            TypeId e = repr(g, type_elem(c, t));
            emit(g, "    ");
            emit_ctype(g, t);
            emit(g, " *p = self;\n    bhop_fmt_complex(f, ");
            emit_as_double(g, e, "p->a[0]");
            emit(g, ", ");
            emit_as_double(g, e, "p->a[1]");
            emit(g, ", %s);\n", float_kind(e));
            break;
        }
        case TY_ARRAY: case TY_VECTOR: case TY_MATRIX: {
            uint64_t n = type_kind(c, t) == TY_MATRIX ? type_get(c, t)->n >> 8 : type_get(c, t)->n;
            emit(g, "    ");
            emit_ctype(g, t);
            emit(g, " *p = self;\n    bhop_fmt_bytes(f, \"[\", 1);\n");
            emit(g, "    uint64_t i;\n    for (i = 0; i < UINT64_C(%" PRIu64 "); i++) {\n", n);
            emit(g, "        if (i)\n            bhop_fmt_bytes(f, \", \", 2);\n");
            emit(g, "        %s(&p->a[i], f);\n    }\n    bhop_fmt_bytes(f, \"]\", 1);\n", fmt_ref(g, el[0]));
            break;
        }
        case TY_SHARED: case TY_BORROW:
            /* The object (8.3), or the target of a borrow (7.3). */
            emit(g, "    %s(*(void **)self, f);\n", fmt_ref(g, el[0]));
            break;
        case TY_TUPLE:
            emit(g, "    ");
            emit_ctype(g, t);
            emit(g, " *p = self;\n    bhop_fmt_bytes(f, \"(\", 1);\n");
            for (uint32_t i = 0; i < fm->nelems; i++) {
                if (i)
                    emit(g, "    bhop_fmt_bytes(f, \", \", 2);\n");
                if (repr(g, type_list(c, t)[i]) == TY_VOID)
                    emit(g, "    %s(&(bhop_void){}, f);\n", fmt_ref(g, el[i]));
                else
                    emit(g, "    %s(&p->e%u, f);\n", fmt_ref(g, el[i]), i);
            }
            emit(g, "    bhop_fmt_bytes(f, \")\", 1);\n");
            break;
        case TY_ENUM: {
            /* `Ordering`: the name of its variant. */
            DeclId d = type_decl(c, t);
            emit(g, "    switch (((");
            emit_ctype(g, t);
            emit(g, " *)self)->tag) {\n");
            for (uint32_t v = 0; v < decl_get(c, d)->count; v++) {
                Sym name = decl_variant(c, d, v)->name;
                emit(g, "    case %u: bhop_fmt_bytes(f, \"%s\", %u); break;\n", v, sym_text(&c->names, name),
                     sym_len(&c->names, name));
            }
            emit(g, "    }\n");
            break;
        }
        default:
            unsupported(g, "formatting this type");
            break;
        }
    }
    emit(g, "}\n");
}

/* ---- Destruction (7.4, DESIGN.md 6) ---------------------------------------------- */

/* The glue of a part of type t that needs destruction, or 0. */
uint32_t part_glue(Cgen *g, TypeId t)
{
    uint32_t id = 0;
    u32map_get(&g->kp->drop_by_type, t, &id);
    return id;
}

static uint32_t table_len(const KirVtable *v)
{
    return v->nslots ? v->nslots : 1;
}

/* `kd_<h>`: the code of a method slot, which takes the value's pointer
 * first and calls method instance inst of `type` with the value
 * (bhop_rt.h). */
static const char *thunk_ref(Cgen *g, InstId inst, TypeId type)
{
    Hasher h;
    hasher_init(&h, 101);
    hasher_hash(&h, inst_hash(g, inst));
    hasher_hash(&h, cn_type(g->c, type));
    const char *name = hexname(g, "kd_", hasher_done(&h));
    need_named(g, name, CK_THUNK, inst, type, false, (Hash){ 0, 0 });
    return name;
}

static void gen_thunk(Cgen *g, uint32_t idx)
{
    const char *name = g->rec->pieces.items[idx].name;
    InstId inst = g->pid.items[idx];
    FnSig s;
    if (!fn_sig(g, inst, &s) || s.n < 1) {
        unsupported(g, "a method in a `dyn` table without a body");
        return;
    }
    SecSave sv;
    if (!sec_open(g, &sv, idx))
        return;
    /* A large result comes through a pointer passed first, as the call
     * through the table passes it (KR_DYN_CALL), and goes on to the
     * method, or is stored there by the thunk. */
    bool out = ret_big(g, s.ret);
    for (int def = 0; def < 2; def++) {
        if (def) {
            if (!g->define.items[idx] || !sec_open(g, &sv, idx))
                return;
            emit(g, "\n");
        }
        emit(g, "static ");
        if (out) {
            emit(g, "void %s(", name);
            emit_ctype(g, s.ret);
            emit(g, " *bhop_out, void *self");
        } else {
            emit_ctype(g, s.ret);
            emit(g, " %s(void *self", name);
        }
        for (uint32_t i = 1; i < s.n; i++) {
            emit(g, ", ");
            emit_ctype(g, sig_value_type(g, &s, i));
            emit(g, " _%u", i + 1);
        }
        emit(g, ")");
        if (!def) {
            SymBuf sb = { 0 };
            sb_str(&sb, inst_sym(g, inst));
            sb_str(&sb, "#dyn");
            emit_sym(g, name, sym_finish(g, &sb, true, hash_of(name, strlen(name))));
            emit(g, ";\n");
            sec_close(g, &sv, CG_PROTO);
        }
    }
    if (s.ret_ptr)
        emit(g, "\n{\n    %s(bhop_out, ", fn_ref(g, inst));
    else
        emit(g, "\n{\n    %s%s(", out ? "*bhop_out = " : sig_void(g, &s) ? "" : "return ", fn_ref(g, inst));
    emit_self_arg(g, &s, g->paux.items[idx]);
    for (uint32_t i = 1; i < s.n; i++) {
        bool r = s.mode[i] == SIG_BYREF || s.mode[i] == SIG_BYPTR;
        emit(g, ", %s_%u", r ? "&" : "", i + 1);
    }
    if (s.track)
        emit_track_arg(g, true, NULL);
    emit(g, ");\n}\n");
    sec_close(g, &sv, CG_CODE);
}

/* `kn_<h>`: `next` of range type rt in a `dyn Iterator[T]` table (5.13):
 * the range's first value, and the range advanced past it (lower.c's
 * range_next_at; the last value is always reached exactly). Written
 * when made, like the lane helpers. */
static const char *range_next_ref(Cgen *g, TypeId rt)
{
    Compiler *c = g->c;
    TypeId et = type_elem(c, rt), ot = type_optional(c, et);
    FILE *saved = g->out;
    char *text = NULL;
    size_t len = 0;
    g->out = platform_capture_open(&text, &len);
    if (!g->out) {
        g->out = saved;
        unsupported(g, "a range's `next` (out of memory)");
        return "0";
    }
    const char *w = type_is_signed(type_underlying(c, et)) ? "bhop_i128" : "bhop_u128";
    /* A large result comes through a pointer passed first (KR_DYN_CALL). */
    bool out = ret_big(g, ot);
    const char *ret = out ? "{ *bhop_out = res; return; }" : "return res;";
    if (out) {
        emit(g, "(");
        emit_ctype(g, ot);
        emit(g, " *bhop_out, void *self)\n{\n    ");
    } else {
        emit(g, "(void *self)\n{\n    ");
    }
    emit_ctype(g, rt);
    emit(g, " *r = self;\n    ");
    emit_ctype(g, ot);
    emit(g, " res;\n    memset(&res, 0, sizeof res);\n    if (r->f4)\n        %s\n"
         "    res.has = true;\n    res.value = r->f0;\n    if (r->f0 == r->f1)\n        r->f4 = true;\n"
         "    else if (r->f3)\n        r->f0 = (", ret);
    emit_ctype(g, et);
    emit(g, ")((%s)r->f0 - (%s)r->f2);\n    else\n        r->f0 = (", w, w);
    emit_ctype(g, et);
    emit(g, ")((%s)r->f0 + (%s)r->f2);\n    %s\n}\n", w, w, ret);
    cg_finish_capture(g->out, &text, &len);
    g->out = saved;
    Hasher hh;
    hasher_init(&hh, 103);
    hasher_str(&hh, text, len);
    Hash hh_h = hasher_done(&hh);
    const char *name = readable_name(g, "kn_", hh_h, "next");
    uint32_t idx = find_piece(g, name);
    if (!idx) {
        idx = add_piece(g, name, CK_HELPER, 0, 0, false, (Hash){ 0, 0 });
        g->define.items[idx] = 0;
        CgPiece *p = &g->rec->pieces.items[idx];
        /* The prototype names the result type by its text before the
         * definition's body. */
        FILE *pf = NULL;
        char *ptext = NULL;
        size_t plen = 0;
        pf = platform_capture_open(&ptext, &plen);
        if (!pf) {
            free(text);
            unsupported(g, "a range's `next` (out of memory)");
            return "0";
        }
        g->out = pf;
        emit_ctype(g, ot);
        cg_finish_capture(pf, &ptext, &plen);
        g->out = saved;
        size_t n = strlen(name) + len + 2 * plen + 64;
        char *proto = arena_alloc(&c->arena, n), *code = arena_alloc(&c->arena, n);
        const char *sym = sym_of_desc(g, type_role_desc(g, rt, "next"), hh_h);
        n += strlen(name) + strlen(sym) + 16;
        proto = arena_alloc(&c->arena, n);
        if (out) {
            snprintf(proto, n, "static void %s(%.*s *bhop_out, void *self)%c=%s \"%s\"%c;\n", name, (int)plen, ptext,
                     DM_MARK, name, sym, DM_MARK_END);
            snprintf(code, n, "\nstatic void %s%s", name, text);
        } else {
            snprintf(proto, n, "static %.*s %s(void *self)%c=%s \"%s\"%c;\n", (int)plen, ptext, name, DM_MARK, name,
                     sym, DM_MARK_END);
            snprintf(code, n, "\nstatic %.*s %s%s", (int)plen, ptext, name, text);
        }
        free(ptext);
        p->sec[CG_PROTO] = proto;
        p->sec[CG_CODE] = code;
    } else {
        idx--;
    }
    need(g, idx, false);
    free(text);
    return name;
}

/* `kt_<h>`: named function instance inst as a value (3.7). It takes the
 * environment of a function value first, and ignores it. */
static const char *tramp_ref(Cgen *g, InstId inst)
{
    const char *name = hexname(g, "kt_", inst_hash(g, inst));
    need_named(g, name, CK_TRAMP, inst, 0, false, (Hash){ 0, 0 });
    return name;
}

/* Each translation unit may need this wrapper for a direct kernel call.
 * When taking its address as a function value, all units must agree.
 * ELF and Mach-O coalesce weak functions. COFF weak externals are aliases
 * with distinct fallbacks, so select one pointer to a local wrapper there. */
static void gen_tramp(Cgen *g, uint32_t idx)
{
    const char *name = g->rec->pieces.items[idx].name;
    InstId inst = g->pid.items[idx];
    FnSig s;
    if (!fn_sig(g, inst, &s)) {
        unsupported(g, "a function value without a body");
        return;
    }
    SecSave sv;
    if (!sec_open(g, &sv, idx))
        return;
    /* The function value's convention (fnv_mode): a borrowed parameter
     * the function takes by value comes by pointer, and is read. */
    const Decl *dp = decl_get(g->c, g->kp->instances.items[inst].fn);
    uint8_t *vm = arena_alloc(&g->c->arena, s.n + 1);
    for (uint32_t i = 0; i < s.n; i++)
        vm[i] = s.mode[i] ? s.mode[i]
              : dp->kind == DK_FN && i < dp->count && decl_param(g->c, g->kp->instances.items[inst].fn, i)->mode == PM_BORROW
                        && type_kind(g->c, repr(g, s.p[i])) != TY_VOID
                    ? SIG_BYPTR : 0;
    for (int def = 0; def < 2; def++) {
        if (def) {
            if (!g->define.items[idx] || !sec_open(g, &sv, idx))
                return;
            emit(g, "\n");
        }
        emit(g, "BHOP_TRAMP ");
        emit_ctype(g, s.ret);
        emit(g, " %s(void *env", name);
        for (uint32_t i = 0; i < s.n; i++) {
            emit(g, ", ");
            if (vm[i] == SIG_BYPTR) {
                emit_byptr_ctype(g, s.p[i]);
            } else {
                emit_ctype(g, s.p[i]);
            }
            emit(g, " _%u", i + 1);
        }
        emit(g, ")");
        if (!def) {
            SymBuf sb = { 0 };
            sb_str(&sb, inst_sym(g, inst));
            sb_str(&sb, "#value");
            emit_sym(g, name, sym_finish(g, &sb, false, (Hash){ 0, 0 }));
            emit(g, ";\nBHOP_TRAMP_SLOT(%s)\n", name);
            sec_close(g, &sv, CG_PROTO);
        }
    }
    emit(g, "\n{\n    (void)env;\n    ");
    if (s.ret_ptr) {
        /* By value, from a result of its own (ret_byptr). */
        emit_ctype(g, s.ret);
        emit(g, " bhop_r;\n    %s(&bhop_r%s", fn_ref(g, inst), s.n ? ", " : "");
    } else {
        emit(g, "%s%s(", sig_void(g, &s) ? "" : "return ", fn_ref(g, inst));
    }
    for (uint32_t i = 0; i < s.n; i++)
        emit(g, "%s%s_%u", i ? ", " : "", vm[i] == SIG_BYPTR && !s.mode[i] ? "*" : "", i + 1);
    if (s.track)
        emit_track_arg(g, s.n || s.ret_ptr, NULL);
    emit(g, s.ret_ptr ? ");\n    return bhop_r;\n}\n" : ");\n}\n");
    sec_close(g, &sv, CG_CODE);
}

/* `kv_<h>`: the method table of a type for an interface (5.5), named
 * after both. */
static const char *vt_ref(Cgen *g, uint32_t id)
{
    const KirVtable *v = &g->kp->vtables.items[id];
    Hasher h;
    hasher_init(&h, 103);
    hasher_hash(&h, cn_type(g->c, v->type));
    hasher_hash(&h, cn_type(g->c, v->iface));
    const char *name = hexname(g, "kv_", hasher_done(&h));
    need_named(g, name, CK_VT, id, 0, false, (Hash){ 0, 0 });
    return name;
}

static void gen_vt(Cgen *g, uint32_t idx)
{
    const KirProgram *kp = g->kp;
    const char *name = g->rec->pieces.items[idx].name;
    const KirVtable *v = &kp->vtables.items[g->pid.items[idx]];
    SecSave sv;
    if (!sec_open(g, &sv, idx))
        return;
    emit(g, "static const bhop_slot %s[%u];\n", name, table_len(v));
    sec_close(g, &sv, CG_PROTO);
    if (!g->define.items[idx] || !sec_open(g, &sv, idx))
        return;
    emit(g, "\n/* %s for %s */\nstatic const bhop_slot %s[%u] = {", type_name(g->c, v->type),
         type_name(g->c, v->iface), name, table_len(v));
    if (!v->nslots)
        emit(g, " { 0 }");
    for (uint32_t s = v->first_slot; s < v->first_slot + v->nslots; s++) {
        const KirSlot *sl = &kp->slots.items[s];
        emit(g, "%s\n    ", s > v->first_slot ? "," : "");
        if (sl->kind == KSL_TABLE)
            emit(g, "{ .vt = %s }", vt_ref(g, sl->id));
        else if (sl->kind == KSL_METHOD)
            emit(g, "{ .fn = (void (*)(void))%s }", thunk_ref(g, sl->id, v->type));
        else if (sl->kind == KSL_RANGE_NEXT)
            emit(g, "{ .fn = (void (*)(void))%s }", range_next_ref(g, sl->id));
        else
            emit(g, "{ .fn = (void (*)(void))%s }", fmt_ref(g, sl->id));
    }
    emit(g, "\n};\n");
    sec_close(g, &sv, CG_CODE);
}

/* ---- Module-level variables, files, main ----------------------------------------- */

/* `kgo_<h>`: the accessor of `once let` d, before its reads (KS_ONCE): its
 * initializer, a body of its own, runs at the first; a read from inside
 * it panics with `once-cycle` (4.6). */
static const char *once_ref(Cgen *g, DeclId d)
{
    const char *name = hexname(g, "kgo_", cn_decl(g->c, d));
    need_named(g, name, CK_ONCE, d, 0, true, cn_unit_decl(g->c, d));
    return name;
}

static void gen_once(Cgen *g, uint32_t idx)
{
    const CgPiece pc = g->rec->pieces.items[idx];
    DeclId d = g->pid.items[idx];
    SecSave sv;
    if (!sec_open(g, &sv, idx))
        return;
    emit(g, "%svoid %s(const char *file, uint32_t line, uint32_t col)", sc_decl(true), pc.name);
    {
        SymBuf sb = { 0 };
        bool amb = false;
        sb_decl(g, &sb, d, &amb);
        sb_str(&sb, "#once");
        emit_sym(g, pc.name, sym_finish(g, &sb, amb, cn_decl(g->c, d)));
    }
    emit(g, ";\n");
    sec_close(g, &sv, CG_PROTO);
    if (!g->define.items[idx])
        return;
    uint32_t inst;
    if (!u32map_get(&g->kp->plain_inst, d, &inst)) {
        unsupported(g, "a `once let` without an initializer");
        return;
    }
    if (!sec_open(g, &sv, idx))
        return;
    const char *kg = global_ref(g, d);
    const char *ko = hexname(g, "ko_", cn_decl(g->c, d));
    emit(g, "\n%svoid %s(const char *file, uint32_t line, uint32_t col)\n{\n"
            "    if (__builtin_expect(bhop_once_done(&%s), 1))\n        return;\n"
            "    if (bhop_once_begin(&%s, file, line, col)) {\n        %s = %s();\n"
            "        bhop_once_end(&%s);\n",
         sc_def(true), pc.name, ko, ko, kg, fn_ref(g, inst), ko);
    /* A value holding `shared` handles is a root of the leak report (test
     * contract 2.5). */
    uint32_t sh = kind_glue(g, CK_SHTR, decl_get(g->c, d)->type);
    if (sh)
        emit(g, "        bhop_once_reach(&%s, (void (*)(void *, bhop_visitor *))%s);\n", kg, glue_ref(g, CK_SHTR, sh));
    emit(g, "    }\n}\n");
    sec_close(g, &sv, CG_CODE);
}

static void gen_global(Cgen *g, uint32_t idx)
{
    Compiler *c = g->c;
    const CgPiece pc = g->rec->pieces.items[idx];
    DeclId d = g->pid.items[idx];
    const Decl *dp = decl_get(c, d);
    bool once = dp->kind == DK_ONCE_LET;
    const char *ko = hexname(g, "ko_", cn_decl(c, d));
    SecSave sv;
    if (!sec_open(g, &sv, idx))
        return;
    /* A `task_local var` is defined as the image of its instances, one per
     * task, which the runtime copies from its section (BHOP_TLSEC). */
    const char *tls = dp->kind == DK_TASK_LOCAL ? "BHOP_TLSEC " : "";
    emit(g, "%s%s", sc_decl(true), tls);
    emit_ctype(g, dp->type);
    emit(g, " %s;\n", pc.name);
    if (once)
        emit(g, "%sbhop_once %s;\n", sc_decl(true), ko);
    sec_close(g, &sv, CG_PROTO);
    uint32_t at = 0;
    if (!g->define.items[idx] || (!once && !u32map_get(&g->global_init, d, &at)))
        return;
    if (!sec_open(g, &sv, idx))
        return;
    emit(g, "%s%s", sc_def(true), tls);
    emit_ctype(g, dp->type);
    if (once) {
        /* Computed on first read; its state is a bhop_once. */
        emit(g, " %s;\n%sbhop_once %s;\n", pc.name, sc_def(true), ko);
    } else {
        emit(g, " %s = ", pc.name);
        emit_const_in(g, dp->type, g->inits.items[at - 1], true);
        emit(g, ";\n");
    }
    sec_close(g, &sv, CG_CODE);
}

static void gen_file(Cgen *g, uint32_t idx)
{
    const char *path = g->c->files.items[g->pid.items[idx]]->path;
    SecSave sv;
    if (!sec_open(g, &sv, idx))
        return;
    emit(g, "static const char %s[] = ", g->rec->pieces.items[idx].name);
    emit_c_string(g, path, strlen(path));
    emit(g, ";\n");
    sec_close(g, &sv, CG_PROTO);
}

/* `bhop_main`, which the runtime's C `main` calls and exits with its
 * result. */
static void gen_main(Cgen *g, uint32_t idx)
{
    Compiler *c = g->c;
    const KirProgram *kp = g->kp;
    FnSig s;
    if (!fn_sig(g, kp->main, &s)) {
        unsupported(g, "`main` without a body");
        return;
    }
    TypeId rt = s.ret;
    SecSave sv;
    if (!sec_open(g, &sv, idx))
        return;
    emit(g, "int32_t bhop_main(void);\n");
    sec_close(g, &sv, CG_PROTO);
    if (!sec_open(g, &sv, idx))
        return;
    const char *fn = fn_ref(g, kp->main);
    const char *site = s.track ? "(bhop_callsite){0}" : "";
    g->rec->root = true;
    emit(g, "\nint32_t bhop_main(void)\n{\n");
    if (type_kind(c, rt) == TY_ERRUNION) {
        /* An error from main is printed with its trace (9.11). */
        emit(g, "    ");
        emit_ctype(g, rt);
        if (s.ret_ptr)
            emit(g, " r;\n    %s(&r%s%s);\n", fn, s.track ? ", " : "", site);
        else
            emit(g, " r = %s(%s);\n", fn, site);
        if (kp->main_error_fmt) {
            emit(g, "    if (r.err)\n        bhop_main_error_fmt(%sr.error, %s, r.trace);\n",
                 err_boxed(g, rt) ? "" : "&", fmt_ref(g, kp->main_error_fmt));
        } else {
            emit(g, "    if (r.err) {\n        bhop_error e = ");
            emit_to_error(g, type_err(c, rt), NULL, err_boxed(g, rt) ? "(*r.error)" : "r.error");
            emit(g, ";\n        bhop_main_error(&e, r.trace);\n    }\n");
        }
        emit(g, repr(g, type_elem(c, rt)) == TY_I32 ? "    return r.value;\n" : "    return 0;\n");
    } else if (repr(g, rt) == TY_I32) {
        emit(g, "    int32_t r = %s(%s);\n", fn, site);
        emit(g, "    return r;\n");
    } else {
        emit(g, "    %s(%s);\n", fn, site);
        emit(g, "    return 0;\n");
    }
    emit(g, "}\n");
    sec_close(g, &sv, CG_CODE);
}

static void gen_piece(Cgen *g, uint32_t idx)
{
    switch ((CgKind)g->rec->pieces.items[idx].kind) {
    case CK_TYPE: gen_type(g, idx); break;
    case CK_FN: gen_fn(g, idx); break;
    case CK_DROP: case CK_RET: case CK_OWN: case CK_PARTS: case CK_STEP: case CK_DROPV:
    case CK_FREE: case CK_FREEV: case CK_SHTR: case CK_BSTEP:
        gen_glue(g, idx);
        break;
    case CK_KTI: gen_kti(g, idx); break;
    case CK_FMT: gen_fmt(g, idx); break;
    case CK_VT: gen_vt(g, idx); break;
    case CK_THUNK: gen_thunk(g, idx); break;
    case CK_TRAMP: gen_tramp(g, idx); break;
    case CK_GLOBAL: gen_global(g, idx); break;
    case CK_ONCE: gen_once(g, idx); break;
    case CK_FILE: gen_file(g, idx); break;
    case CK_MAIN: gen_main(g, idx); break;
    case CK_CFN: gen_cfn(g, idx); break;
    default: break;     /* CK_HELPER, written when made */
    }
}

/* ---- Records (cgen.h) ------------------------------------------------------------ */

Cgen *cg_begin(Compiler *c, const KirProgram *kp, CgOpts opts)
{
    Cgen *g = arena_alloc(&c->arena, sizeof *g);
    memset(g, 0, sizeof *g);
    g->c = c;
    g->kp = kp;
    g->o = opts;
    g->anchor_file = UINT32_MAX;
    g->cur = UINT32_MAX;
    g->rec = arena_alloc(&c->arena, sizeof *g->rec);
    memset(g->rec, 0, sizeof *g->rec);
    g->sh = opts.sh ? opts.sh : cg_shared_new(c);
    sh_sync(c, g->sh, kp);
    return g;
}

/* Makes the pieces of record r defined here. */
static void define_here(Cgen *g, uint32_t idx)
{
    g->rec->pieces.items[idx].ext = false;
    g->define.items[idx] = 1;
}

void cg_add_body(Cgen *g, const KirBody *b)
{
    define_here(g, fn_piece(g, b->inst));
}

/* The value module-level variable d starts with, for its definition. */
static void note_global(Cgen *g, DeclId d, const ConstValue *init)
{
    Compiler *c = g->c;
    if (init) {
        vec_push(&c->arena, &g->inits, init);
        u32map_put(&c->arena, &g->global_init, d, g->inits.len);
    }
}

void cg_add_global(Cgen *g, DeclId d, const ConstValue *init)
{
    Compiler *c = g->c;
    note_global(g, d, init);
    global_ref(g, d);
    define_here(g, find_piece(g, hexname(g, "kg_", cn_decl(c, d))) - 1);
    if (decl_get(c, d)->kind == DK_ONCE_LET)
        define_here(g, find_piece(g, once_ref(g, d)) - 1);
}

void cg_add_main(Cgen *g)
{
    if (!find_piece(g, "bhop_main"))
        add_piece(g, "bhop_main", CK_MAIN, 0, 0, false, (Hash){ 0, 0 });
}

void cg_add_type_code(Cgen *g, TypeId t, uint32_t drop)
{
    t = repr(g, t);
    if (!is_aggregate(g, t))
        return;
    define_here(g, need_type(g, t, false));
    define_here(g, find_piece(g, kti_ref(g, t, drop)) - 1);
    if (!drop)
        return;
    /* The glue other records name; the descriptor names the rest. */
    define_here(g, find_piece(g, glue_ref(g, CK_DROP, drop)) - 1);
    define_here(g, find_piece(g, glue_ref(g, CK_RET, drop)) - 1);
}

CgRecord *cg_end(Cgen *g)
{
    /* Writing a piece may add more, which join the list. */
    for (uint32_t i = 0; i < g->todo.len && !g->failed; i++)
        gen_piece(g, g->todo.items[i]);
    return g->failed ? NULL : g->rec;
}

/* ---- Translation units ---------------------------------------------------------- */

/* How a piece's code is written in a translation unit (TuEnt.how). */
enum {
    TU_AS_IS,                   /* its sections as they are */
    TU_DECL,                    /* a piece another module defines, from a record copied
                                   from there: its declaration only */
    TU_COPY,                    /* an `@inline` function of another module: a copy of
                                   its code, `static inline` (BHOP_INL) */
};

/* A piece in a translation unit: the record holding it, and for a type
 * whether its definition is written (full) or only its declaration. */
typedef struct TuEnt {
    const CgRecord *r;
    uint32_t p;
    bool full;
    uint8_t state;              /* definitions: 0 not yet, 1 being written, 2 written */
    uint8_t how;                /* TU_* */
} TuEnt;

/* An index of a record's pieces by name. */
typedef struct NameIx {
    uint32_t *slots;            /* piece + 1 */
    uint32_t n;
} NameIx;

/* A record another unit owns, which holds definitions of its types. */
typedef struct Owner {
    Hash owner;
    const CgRecord *r;
    NameIx ix;
} Owner;

typedef struct Tu {
    Compiler *c;
    Vec(TuEnt) e;
    uint32_t *slots;            /* entry + 1 by name */
    uint32_t nslots;
    Vec(uint32_t) todo;         /* types whose definitions' needs are to add */
    Owner *own;                 /* open addressing by owner */
    uint32_t nown, cown;
    CgResolve resolve;
    CgResolve inl;
    void *ctx;
    bool ok;
} Tu;

static const char *ent_name(const TuEnt *e)
{
    return e->r->pieces.items[e->p].name;
}

static const CgPiece *ent_piece(const TuEnt *e)
{
    return &e->r->pieces.items[e->p];
}

static uint32_t tu_find(Tu *tu, const char *name)
{
    if (!tu->nslots)
        return 0;
    uint32_t mask = tu->nslots - 1;
    for (uint32_t i = hash_bytes(name, strlen(name)) & mask;; i = (i + 1) & mask) {
        uint32_t v = tu->slots[i];
        if (!v || !strcmp(ent_name(&tu->e.items[v - 1]), name))
            return v;
    }
}

static void tu_slot(Tu *tu, uint32_t ei)
{
    uint32_t mask = tu->nslots - 1;
    const char *name = ent_name(&tu->e.items[ei]);
    uint32_t i = hash_bytes(name, strlen(name)) & mask;
    while (tu->slots[i])
        i = (i + 1) & mask;
    tu->slots[i] = ei + 1;
}

/* Adds piece p of r, or prefers it to an entry of the same name that
 * another unit defines; a type wanted in full stays so. Returns the
 * entry. */
static uint32_t tu_add(Tu *tu, const CgRecord *r, uint32_t p, bool full)
{
    Compiler *c = tu->c;
    const char *name = r->pieces.items[p].name;
    uint32_t v = tu_find(tu, name);
    if (v) {
        TuEnt *e = &tu->e.items[v - 1];
        if (ent_piece(e)->ext && !r->pieces.items[p].ext) {
            e->r = r;
            e->p = p;
        }
        if (full && !e->full) {
            e->full = true;
            vec_push(&c->arena, &tu->todo, v - 1);
        }
        return v - 1;
    }
    if ((tu->e.len + 1) * 2 > tu->nslots) {
        uint32_t n = tu->nslots ? tu->nslots * 2 : 1024;
        tu->slots = arena_alloc(&c->arena, n * sizeof *tu->slots);
        memset(tu->slots, 0, n * sizeof *tu->slots);
        tu->nslots = n;
        for (uint32_t i = 0; i < tu->e.len; i++)
            tu_slot(tu, i);
    }
    vec_push(&c->arena, &tu->e, ((TuEnt){ r, p, full, 0, TU_AS_IS }));
    uint32_t ei = tu->e.len - 1;
    tu_slot(tu, ei);
    if (full && r->pieces.items[p].kind == CK_TYPE)
        vec_push(&c->arena, &tu->todo, ei);
    return ei;
}

static void ix_build(Arena *a, NameIx *ix, const CgRecord *r)
{
    uint32_t n = 16;
    while (n < r->pieces.len * 2 + 2)
        n *= 2;
    ix->slots = arena_alloc(a, n * sizeof *ix->slots);
    memset(ix->slots, 0, n * sizeof *ix->slots);
    ix->n = n;
    for (uint32_t p = 0; p < r->pieces.len; p++) {
        const char *name = r->pieces.items[p].name;
        uint32_t i = hash_bytes(name, strlen(name)) & (n - 1);
        while (ix->slots[i])
            i = (i + 1) & (n - 1);
        ix->slots[i] = p + 1;
    }
}

static uint32_t ix_find(const NameIx *ix, const CgRecord *r, const char *name)
{
    for (uint32_t i = hash_bytes(name, strlen(name)) & (ix->n - 1);; i = (i + 1) & (ix->n - 1)) {
        uint32_t v = ix->slots[i];
        if (!v || !strcmp(r->pieces.items[v - 1].name, name))
            return v;
    }
}

/* The record of unit `owner`, indexed (NULL: none). */
static Owner *tu_owner(Tu *tu, Hash owner)
{
    Compiler *c = tu->c;
    if ((tu->nown + 1) * 2 > tu->cown) {
        uint32_t n = tu->cown ? tu->cown * 2 : 64;
        Owner *o = arena_alloc(&c->arena, n * sizeof *o);
        memset(o, 0, n * sizeof *o);
        for (uint32_t i = 0; i < tu->cown; i++) {
            if (!tu->own[i].r)
                continue;
            uint32_t j = (uint32_t)tu->own[i].owner.lo & (n - 1);
            while (o[j].r)
                j = (j + 1) & (n - 1);
            o[j] = tu->own[i];
        }
        tu->own = o;
        tu->cown = n;
    }
    uint32_t j = (uint32_t)owner.lo & (tu->cown - 1);
    for (; tu->own[j].r; j = (j + 1) & (tu->cown - 1))
        if (hash_eq(tu->own[j].owner, owner))
            return &tu->own[j];
    const CgRecord *r = tu->resolve ? tu->resolve(tu->ctx, owner) : NULL;
    if (!r)
        return NULL;
    tu->own[j].owner = owner;
    tu->own[j].r = r;
    ix_build(&c->arena, &tu->own[j].ix, r);
    tu->nown++;
    return &tu->own[j];
}

/* Adds piece p of record r, which another module's translation unit
 * defines and this one copies an `@inline` function from: its types in
 * full, as the records of the unit's own; what has a symbol (functions,
 * variables) declared, since that module's object defines it; the rest,
 * which each translation unit that uses it defines, as it is. */
static void tu_add_copied(Tu *tu, const CgRecord *r, uint32_t p)
{
    const CgPiece *pc = &r->pieces.items[p];
    if (pc->kind == CK_TYPE || pc->ext || hash_zero(pc->owner)) {
        tu_add(tu, r, p, pc->kind == CK_TYPE);
        return;
    }
    if (tu_find(tu, pc->name))
        return;
    uint32_t ei = tu_add(tu, r, p, false);
    tu->e.items[ei].how = TU_DECL;
}

/* Inline code as cgen writes it: `BHOP_DEF`, then
 * `__attribute__((used))` or nothing, `inline`, then the signature. A function
 * too long to optimize (BHOP_UNOPT) or with a frame record (noinline) is
 * not copied. Returns where the signature starts, or NULL. */
static const char *inline_code(const CgPiece *pc)
{
    const char *code = pc->sec[CG_CODE];
    if (!code || !pc->sec[CG_PROTO] || strncmp(pc->sec[CG_PROTO], "BHOP_DECL ", 10))
        return NULL;
    const char *d = strstr(code, "BHOP_DEF ");
    if (!d)
        return NULL;
    d += 9;
    if (!strncmp(d, "__attribute__((used)) ", 22))
        d += 22;
    if (strncmp(d, "inline ", 7))
        return NULL;
    return d + 7;
}

/* Copies inline functions and drop dispatches from other modules, along
 * with their dependencies (DESIGN.md 9.9). Each piece is copied once.
 * tu->inl gives the record to copy from, or NULL for pieces local to the
 * translation unit or builds with --opt=debug. */
static void tu_copy_inline(Tu *tu)
{
    for (uint32_t i = 0; i < tu->e.len; i++) {
        TuEnt *e = &tu->e.items[i];
        const CgPiece *pc = ent_piece(e);
        if (!pc->inl || e->how == TU_COPY || (!pc->ext && e->how != TU_DECL))
            continue;
        const char *name = pc->name;
        const CgRecord *r = tu->inl(tu->ctx, pc->owner);
        uint32_t p = 0;
        while (r && p < r->pieces.len && strcmp(r->pieces.items[p].name, name))
            p++;
        if (!r || p == r->pieces.len || r->pieces.items[p].ext || !inline_code(&r->pieces.items[p]))
            continue;
        e = &tu->e.items[i];
        e->r = r;
        e->p = p;
        e->how = TU_COPY;
        for (uint32_t q = 0; q < r->pieces.len; q++)
            if (q != p)
                tu_add_copied(tu, r, q);
    }
}

/* Adds what the definitions of the types wanted in full need: the
 * definition of each type they hold by value, the declaration of each
 * other. A type another unit defines is taken from its record. */
static void tu_close(Tu *tu)
{
    for (uint32_t k = 0; k < tu->todo.len && tu->ok; k++) {
        uint32_t ei = tu->todo.items[k];
        TuEnt *e = &tu->e.items[ei];
        if (ent_piece(e)->kind != CK_TYPE)
            continue;
        if (ent_piece(e)->ext) {
            const char *name = ent_name(e);
            Owner *o = tu_owner(tu, ent_piece(e)->owner);
            uint32_t p = o ? ix_find(&o->ix, o->r, name) : 0;
            if (!p || o->r->pieces.items[p - 1].ext) {
                tool_fail("internal-error", "internal error: no definition of type %s", name);
                tu->ok = false;
                return;
            }
            e = &tu->e.items[ei];
            e->r = o->r;
            e->p = p - 1;
        }
        const CgRecord *r = e->r;
        const CgPiece *pc = &r->pieces.items[e->p];
        for (uint32_t i = 0; i < pc->needs.len; i++) {
            CgNeed nd = pc->needs.items[i];
            if (r->pieces.items[nd.piece].kind == CK_TYPE)
                tu_add(tu, r, nd.piece, nd.byval);
        }
    }
}

typedef struct NamedEnt {
    const char *name;
    uint32_t e;
} NamedEnt;

static int cmp_named(const void *a, const void *b)
{
    return strcmp(((const NamedEnt *)a)->name, ((const NamedEnt *)b)->name);
}

/* Writes type definitions, each after those it holds by value. Depth is
 * bounded by the nesting of types by value, which is finite. */
static void tu_define(Tu *tu, uint32_t ei, FILE *out)
{
    TuEnt *e = &tu->e.items[ei];
    if (e->state)
        return;
    e->state = 1;
    const CgRecord *r = e->r;
    const CgPiece *pc = &r->pieces.items[e->p];
    for (uint32_t i = 0; i < pc->needs.len; i++) {
        CgNeed nd = pc->needs.items[i];
        if (!nd.byval || r->pieces.items[nd.piece].kind != CK_TYPE)
            continue;
        uint32_t v = tu_find(tu, r->pieces.items[nd.piece].name);
        if (v)
            tu_define(tu, v - 1, out);
    }
    if (pc->sec[CG_TDEF])
        fputs(pc->sec[CG_TDEF], out);
    tu->e.items[ei].state = 2;
}

static void cg_write_tu_header(Tu *tu, const NamedEnt *ord, bool split, FILE *out)
{
    /* gcc's jump threading copies blocks along paths through the drop
     * flags, which grows a function's code faster than linearly in its
     * nesting (DESIGN.md 6); clang ignores the pragma. */
    fputs("/* Generated by bhopc. */\n"
          "#if defined(__clang__)\n"
          "#define BHOP_UNOPT __attribute__((optnone))\n"
          "#elif defined(__GNUC__)\n"
          "#pragma GCC optimize (\"no-thread-jumps\")\n"
          "#define BHOP_UNOPT __attribute__((optimize(\"O0\")))\n"
          "#else\n"
          "#define BHOP_UNOPT\n"
          "#endif\n"
          /* GCC appends clone and cold-part suffixes outside the quotes
           * of an asm label in the direct C path, including LTO builds. */
          "#if defined(__GNUC__) && !defined(__clang__)\n"
          "#define BHOP_QUOTED_LABEL __attribute__((noclone, optimize(\"no-reorder-blocks-and-partition\")))\n"
          "#else\n#define BHOP_QUOTED_LABEL\n#endif\n"
          "#ifdef __APPLE__\n#ifdef __clang__\n#define BHOP_SYMQ(s) __asm__(\"_\" s)\n"
          "#else\n#define BHOP_SYMQ(s) __asm__(\"\\\"_\" s \"\\\"\") BHOP_QUOTED_LABEL\n"
          "#endif\n#define BHOP_SYM(s) __asm__(\"_\" s)\n"
          "#else\n#ifdef __clang__\n#define BHOP_SYMQ(s) __asm__(s)\n"
          "#else\n#define BHOP_SYMQ(s) __asm__(\"\\\"\" s \"\\\"\") BHOP_QUOTED_LABEL\n"
          "#endif\n#define BHOP_SYM(s) __asm__(s)\n#endif\n"
          "#include \"bhop_rt.h\"\n#include <math.h>\n\n", out);
    /* Hidden: a call of a quoted symbol (dbgmap.h) is then direct, not
     * through the PLT, whose `"name"@PLT` gas rejects; and the program's
     * functions are no one else's to bind. */
    fputs(split ? "#define BHOP_DECL extern __attribute__((visibility(\"hidden\")))\n"
                  "#define BHOP_DEF __attribute__((visibility(\"hidden\")))\n"
                  "#ifdef _WIN32\n"
                  "#define BHOP_TRAMP static\n"
                  "#define BHOP_TRAMP_SLOT(f) __declspec(selectany) void (*const volatile f##_addr)(void) = (void (*)(void))f;\n"
                  "#define BHOP_TRAMP_ADDR(f) f##_addr\n"
                  "#else\n#define BHOP_TRAMP __attribute__((weak, visibility(\"hidden\")))\n#endif\n"
                : "#define BHOP_DECL static\n#define BHOP_DEF static\n#define BHOP_TRAMP static\n",
          out);
    fputs("#ifndef BHOP_TRAMP_SLOT\n#define BHOP_TRAMP_SLOT(f)\n"
          "#define BHOP_TRAMP_ADDR(f) ((void (*)(void))f)\n#endif\n", out);
    for (uint32_t i = 0; i < tu->e.len; i++)
        if (tu->e.items[i].how == TU_COPY) {
            fputs("#define BHOP_INL static inline\n", out);
            break;
        }
    fputs("\n", out);
    for (uint32_t i = 0; i < tu->e.len; i++) {
        const CgPiece *pc = ent_piece(&tu->e.items[ord[i].e]);
        if (pc->kind == CK_TYPE && pc->sec[CG_TDECL])
            fputs(pc->sec[CG_TDECL], out);
    }
    fputs("\n", out);
    for (uint32_t i = 0; i < tu->e.len; i++) {
        const TuEnt *e = &tu->e.items[ord[i].e];
        if (ent_piece(e)->kind == CK_TYPE && e->full)
            tu_define(tu, ord[i].e, out);
    }
    fputs("\n", out);
    for (uint32_t i = 0; i < tu->e.len; i++) {
        const TuEnt *e = &tu->e.items[ord[i].e];
        const CgPiece *pc = ent_piece(e);
        if (pc->kind == CK_TYPE || !pc->sec[CG_PROTO])
            continue;
        if (e->how == TU_COPY) {
            fputs("BHOP_INL ", out);
            fputs(pc->sec[CG_PROTO] + 9, out);      /* after `BHOP_DECL ` (inline_code) */
        } else {
            fputs(pc->sec[CG_PROTO], out);
        }
    }
}

bool cg_write_tu(Compiler *c, const CgRecord *const *recs, uint32_t n, bool split, CgResolve resolve,
                 CgResolve inl, void *ctx, FILE *out)
{
    Tu tu = { .c = c, .resolve = resolve, .inl = inl, .ctx = ctx, .ok = true };
    for (uint32_t i = 0; i < n; i++) {
        for (uint32_t p = 0; p < recs[i]->pieces.len; p++)
            tu_add(&tu, recs[i], p, recs[i]->pieces.items[p].kind == CK_TYPE);
    }
    if (inl)
        tu_copy_inline(&tu);
    tu_close(&tu);
    if (!tu.ok)
        return false;
    NamedEnt *ord = arena_alloc(&c->arena, (tu.e.len + 1) * sizeof *ord);
    for (uint32_t i = 0; i < tu.e.len; i++)
        ord[i] = (NamedEnt){ ent_name(&tu.e.items[i]), i };
    qsort(ord, tu.e.len, sizeof *ord, cmp_named);
    cg_write_tu_header(&tu, ord, split, out);
    /* Code without a `.bhop` line of its own (glue, tables, helpers) is
     * not attributed to the last line of the function before it. */
    bool lined = false;
    for (uint32_t i = 0; i < tu.e.len; i++) {
        const TuEnt *e = &tu.e.items[ord[i].e];
        const CgPiece *pc = ent_piece(e);
        if (pc->kind != CK_TYPE && !pc->ext && e->how != TU_DECL && pc->sec[CG_CODE]) {
            if (lined)
                fputs("#line 1 \"<generated>\"\n", out);
            if (e->how == TU_COPY) {
                /* BHOP_INL for `BHOP_DEF` and the `used` after it: a copy
                 * every call inlines leaves no code. */
                const char *code = pc->sec[CG_CODE], *sig = inline_code(pc);
                fwrite(code, 1, (size_t)(strstr(code, "BHOP_DEF ") - code), out);
                fputs("BHOP_INL ", out);
                fputs(sig, out);
            } else {
                fputs(pc->sec[CG_CODE], out);
            }
            lined = strstr(pc->sec[CG_CODE], "#line ") != NULL;
        }
    }
    return !ferror(out);
}

typedef struct ShardItem {
    uint32_t ord_idx;
    size_t size;
} ShardItem;

static int cmp_shard_item(const void *a, const void *b)
{
    const ShardItem *x = a, *y = b;
    if (x->size != y->size)
        return x->size < y->size ? 1 : -1;
    return x->ord_idx < y->ord_idx ? -1 : x->ord_idx > y->ord_idx ? 1 : 0;
}

static bool piece_is_inline_copy(const CgPiece *pc)
{
    if (!pc->inl || !inline_code(pc))
        return false;
    /* Exported functions append a second prototype line and C wrapper. */
    const char *nl = strchr(pc->sec[CG_PROTO], '\n');
    return nl && nl[1] == '\0';
}

static bool piece_is_shardable(const CgPiece *pc)
{
    if (pc->kind == CK_MAIN)
        return true;
    return pc->sec[CG_PROTO] && strncmp(pc->sec[CG_PROTO], "BHOP_DECL ", 10) == 0 && !piece_is_inline_copy(pc);
}

bool cg_write_program_shards(Compiler *c, const CgRecord *rec, FILE *const *outs, uint32_t nshards)
{
    Tu tu = { .c = c, .ok = true };
    for (uint32_t p = 0; p < rec->pieces.len; p++)
        tu_add(&tu, rec, p, rec->pieces.items[p].kind == CK_TYPE);
    tu_close(&tu);
    if (!tu.ok)
        return false;
    for (uint32_t i = 0; i < tu.e.len; i++) {
        TuEnt *e = &tu.e.items[i];
        const CgPiece *pc = ent_piece(e);
        if (pc->kind != CK_TYPE && !pc->ext && e->how != TU_DECL && piece_is_inline_copy(pc))
            e->how = TU_COPY;
    }
    NamedEnt *ord = arena_alloc(&c->arena, (tu.e.len + 1) * sizeof *ord);
    for (uint32_t i = 0; i < tu.e.len; i++)
        ord[i] = (NamedEnt){ ent_name(&tu.e.items[i]), i };
    qsort(ord, tu.e.len, sizeof *ord, cmp_named);

    /* Capture the shared split header once and write it to every shard. */
    char *hdr = NULL;
    size_t hdr_len = 0;
    FILE *hf = platform_capture_open(&hdr, &hdr_len);
    if (!hf)
        return false;
    cg_write_tu_header(&tu, ord, true, hf);
    cg_finish_capture(hf, &hdr, &hdr_len);
    for (uint32_t s = 0; s < nshards; s++) {
        if (hdr_len && fwrite(hdr, 1, hdr_len, outs[s]) != hdr_len) {
            free(hdr);
            return false;
        }
    }
    free(hdr);

    /* Greedy LPT assignment of shardable pieces by CG_CODE byte size. */
    uint32_t *owner = arena_alloc(&c->arena, (tu.e.len + 1) * sizeof *owner);
    ShardItem *items = arena_alloc(&c->arena, (tu.e.len + 1) * sizeof *items);
    uint32_t nitems = 0;
    for (uint32_t i = 0; i < tu.e.len; i++) {
        owner[i] = UINT32_MAX;
        const TuEnt *e = &tu.e.items[ord[i].e];
        const CgPiece *pc = ent_piece(e);
        if (pc->kind != CK_TYPE && !pc->ext && e->how != TU_DECL && pc->sec[CG_CODE] && piece_is_shardable(pc))
            items[nitems++] = (ShardItem){ i, strlen(pc->sec[CG_CODE]) };
    }
    qsort(items, nitems, sizeof *items, cmp_shard_item);
    size_t *load = arena_alloc(&c->arena, nshards * sizeof *load);
    memset(load, 0, nshards * sizeof *load);
    for (uint32_t k = 0; k < nitems; k++) {
        uint32_t best = 0;
        for (uint32_t s = 1; s < nshards; s++)
            if (load[s] < load[best])
                best = s;
        owner[items[k].ord_idx] = best;
        load[best] += items[k].size;
    }

    bool *lined = arena_alloc(&c->arena, nshards * sizeof *lined);
    memset(lined, 0, nshards * sizeof *lined);
    for (uint32_t i = 0; i < tu.e.len; i++) {
        const TuEnt *e = &tu.e.items[ord[i].e];
        const CgPiece *pc = ent_piece(e);
        if (pc->kind == CK_TYPE || pc->ext || e->how == TU_DECL || !pc->sec[CG_CODE])
            continue;
        const char *code = pc->sec[CG_CODE];
        bool has_line = strstr(code, "#line ") != NULL;
        if (owner[i] != UINT32_MAX) {
            uint32_t s = owner[i];
            if (lined[s])
                fputs("#line 1 \"<generated>\"\n", outs[s]);
            fputs(code, outs[s]);
            lined[s] = has_line;
        } else if (e->how == TU_COPY) {
            /* Inline helper copied into every shard as static inline. */
            const char *sig = inline_code(pc);
            size_t pre = (size_t)(strstr(code, "BHOP_DEF ") - code);
            for (uint32_t s = 0; s < nshards; s++) {
                if (lined[s])
                    fputs("#line 1 \"<generated>\"\n", outs[s]);
                fwrite(code, 1, pre, outs[s]);
                fputs("BHOP_INL ", outs[s]);
                fputs(sig, outs[s]);
                lined[s] = has_line;
            }
        } else {
            /* TU-local (static / weak trampoline) pieces go to every shard. */
            for (uint32_t s = 0; s < nshards; s++) {
                if (lined[s])
                    fputs("#line 1 \"<generated>\"\n", outs[s]);
                fputs(code, outs[s]);
                lined[s] = has_line;
            }
        }
    }
    for (uint32_t s = 0; s < nshards; s++)
        if (ferror(outs[s]))
            return false;
    return true;
}

/* ---- Records in the cache ---------------------------------------------------------- */

void cg_encode(const CgRecord *r, Buf *b)
{
    buf_u32(b, r->pieces.len);
    for (uint32_t i = 0; i < r->pieces.len; i++) {
        const CgPiece *p = &r->pieces.items[i];
        buf_cstr(b, p->name);
        buf_u8(b, p->kind);
        buf_u8(b, (uint8_t)(p->ext | p->inl << 1));
        buf_hash(b, p->owner);
        for (uint32_t s = 0; s < CG_NSEC; s++) {
            buf_u8(b, p->sec[s] != NULL);
            if (p->sec[s])
                buf_cstr(b, p->sec[s]);
        }
        buf_u32(b, p->needs.len);
        for (uint32_t k = 0; k < p->needs.len; k++)
            buf_u32(b, p->needs.items[k].piece << 1 | p->needs.items[k].byval);
    }
    buf_u8(b, r->long_fn);
    buf_u8(b, r->root);
    buf_u8(b, r->c_exports);
}

CgRecord *cg_decode(Arena *a, Rd *rd)
{
    CgRecord *r = arena_alloc(a, sizeof *r);
    memset(r, 0, sizeof *r);
    uint32_t n = rd_u32(rd);
    for (uint32_t i = 0; i < n && !rd->bad; i++) {
        CgPiece p = { 0 };
        p.name = rd_strdup(rd, a);
        p.kind = rd_u8(rd);
        uint8_t fl = rd_u8(rd);
        p.ext = (fl & 1) != 0;
        p.inl = (fl & 2) != 0;
        p.owner = rd_hash(rd);
        for (uint32_t s = 0; s < CG_NSEC; s++)
            if (rd_u8(rd))
                p.sec[s] = rd_strdup(rd, a);
        uint32_t nn = rd_u32(rd);
        for (uint32_t k = 0; k < nn && !rd->bad; k++) {
            uint32_t v = rd_u32(rd);
            if ((v >> 1) >= n)
                rd->bad = true;
            vec_push(a, &p.needs, ((CgNeed){ v >> 1, (v & 1) != 0 }));
        }
        if (p.kind >= CK_COUNT || !p.name)
            rd->bad = true;
        vec_push(a, &r->pieces, p);
    }
    r->long_fn = rd_u8(rd) != 0;
    r->root = rd_u8(rd) != 0;
    r->c_exports = rd_u8(rd) != 0;
    return rd->bad ? NULL : r;
}

/* ---- The whole program --------------------------------------------------------------- */

CgRecord *cgen_program_record(Compiler *c, const KirProgram *kp)
{
    Cgen *g = cg_begin(c, kp, (CgOpts){ 0 });
    /* Only what the program reaches (DESIGN.md 6.2): `bhop_main` and the
     * `@export` functions are the roots, and each piece is made when the
     * code of another names it. A module-level variable is defined when
     * code names it, with the value noted here. */
    for (uint32_t i = 0; i < kp->globals.len; i++)
        note_global(g, kp->globals.items[i], &kp->global_init.items[i]);
    for (uint32_t i = 0; i < kp->bodies.len; i++)
        if (exported(g, kp->bodies.items[i]->inst))
            cg_add_body(g, kp->bodies.items[i]);
    if (kp->main)
        cg_add_main(g);
    return cg_end(g);
}

const CgRecord *cgen_program(Compiler *c, const KirProgram *kp, FILE *out)
{
    CgRecord *r = cgen_program_record(c, kp);
    if (!r)
        return NULL;
    const CgRecord *one = r;
    if (!cg_write_tu(c, &one, 1, false, NULL, NULL, NULL, out))
        return NULL;
    return r;
}
