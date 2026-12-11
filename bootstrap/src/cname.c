/* Stable names (cname.h). */
#include "cname.h"

#include <ctype.h>
#include <stdio.h>

#include "incr.h"
#include "types.h"

typedef struct CName {
    Hash *dh;               /* by DeclId */
    uint8_t *dok;
    uint32_t dcap;
    Hash *th;               /* by TypeId */
    uint8_t *tok;
    uint32_t tcap;
    /* The first name of each hidden whole of a tuple `let`, by DeclId of
     * the whole, made on first use. */
    Sym *whole_name;
    uint32_t nwhole;
    /* cn_module_sym, by ModuleId. */
    const char **msym;
    uint32_t nmsym;
} CName;

int type_a_mode(uint8_t kind)
{
    switch ((TypeKind)kind) {
    case TY_TUPLE: case TY_TARGS: case TY_EXTFN: case TY_VAR: case TY_CEXPR:
        return CNF_RAW;
    case TY_STRUCT: case TY_ENUM: case TY_UNION: case TY_DISTINCT: case TY_PAYLOAD: case TY_PARAM:
    case TY_IFACE: case TY_CLOSARG:
        return CNF_DECL;
    default:
        return CNF_TYPE;
    }
}

int type_n_mode(uint8_t kind, uint8_t flags)
{
    if (kind == TY_ERRUNION)
        return CNF_TYPE;
    if ((kind == TY_ARRAY || kind == TY_VECTOR || kind == TY_MATRIX) && (flags & TYF_PLEN))
        return CNF_TYPE;
    return CNF_RAW;
}

bool type_list_is_type(uint8_t kind, uint32_t i)
{
    return (kind != TY_FN && kind != TY_EXTFN) || i == 0 || (i & 1);
}

static CName *state(Compiler *c)
{
    if (!c->cname) {
        c->cname = arena_alloc(&c->arena, sizeof *c->cname);
        memset(c->cname, 0, sizeof *c->cname);
    }
    CName *s = c->cname;
    uint32_t nd = c->prog->decls.len + 1, nt = c->types->types.len + 1;
    if (nd > s->dcap) {
        uint32_t cap = s->dcap ? s->dcap : 1024;
        while (cap < nd)
            cap *= 2;
        Hash *dh = arena_alloc(&c->arena, cap * sizeof *dh);
        uint8_t *ok = arena_alloc(&c->arena, cap);
        memset(ok, 0, cap);
        if (s->dcap) {
            memcpy(dh, s->dh, s->dcap * sizeof *dh);
            memcpy(ok, s->dok, s->dcap);
        }
        s->dh = dh;
        s->dok = ok;
        s->dcap = cap;
    }
    if (nt > s->tcap) {
        uint32_t cap = s->tcap ? s->tcap : 4096;
        while (cap < nt)
            cap *= 2;
        Hash *th = arena_alloc(&c->arena, cap * sizeof *th);
        uint8_t *ok = arena_alloc(&c->arena, cap);
        memset(ok, 0, cap);
        if (s->tcap) {
            memcpy(th, s->th, s->tcap * sizeof *th);
            memcpy(ok, s->tok, s->tcap);
        }
        s->th = th;
        s->tok = ok;
        s->tcap = cap;
    }
    return s;
}

const char *cn_decl_key(Compiler *c, DeclId d)
{
    Decl *dp = &c->prog->decls.items[d];
    if (dp->generic || dp->kind == DK_NONE)
        return NULL;
    Sym name = dp->specialization_name ? dp->specialization_name : dp->name;
    if (dp->kind == DK_FN && dp->owner) {
        DeclId o = dp->owner;
        while (c->prog->decls.items[o].generic)
            o = c->prog->decls.items[o].generic;
        const Decl *op = &c->prog->decls.items[o];
        if (!op->name || !name)
            return NULL;
        const char *on = sym_text(&c->names, op->name), *mn = sym_text(&c->names, name);
        size_t n = strlen(on) + strlen(mn) + 2;
        char *k = arena_alloc(&c->arena, n);
        snprintf(k, n, "%s%c%s", on, c->files.items[dp->file]->generated ? '#' : '.', mn);
        return k;
    }
    if (name)
        return sym_text(&c->names, name);
    CName *s = state(c);
    if (!s->whole_name) {
        s->nwhole = c->prog->decls.len;
        s->whole_name = arena_alloc(&c->arena, (s->nwhole + 1) * sizeof *s->whole_name);
        memset(s->whole_name, 0, (s->nwhole + 1) * sizeof *s->whole_name);
        for (DeclId e = 1; e < s->nwhole; e++) {
            const Decl *ep = &c->prog->decls.items[e];
            if (ep->whole && ep->name && ep->whole < s->nwhole && !s->whole_name[ep->whole])
                s->whole_name[ep->whole] = ep->name;
        }
    }
    if (d >= s->nwhole || !s->whole_name[d])
        return NULL;
    const char *nm = sym_text(&c->names, s->whole_name[d]);
    size_t len = strlen(nm) + 3;
    char *k = arena_alloc(&c->arena, len);
    snprintf(k, len, "(%s)", nm);
    return k;
}

Hash cn_decl(Compiler *c, DeclId d)
{
    CName *s = state(c);
    if (s->dok[d])
        return s->dh[d];
    Decl *dp = &c->prog->decls.items[d];
    Hasher h;
    if (dp->generic) {
        hasher_init(&h, 47);
        hasher_hash(&h, cn_decl(c, dp->generic));
        uint32_t n = c->prog->decls.items[dp->generic].ntparams;
        for (uint32_t i = 0; i < n; i++)
            hasher_hash(&h, cn_type(c, dp->targs[i]));
    } else {
        hasher_init(&h, 41);
        const char *m = incr_module_name(c, dp->module);
        const char *k = cn_decl_key(c, d);
        hasher_str(&h, m, strlen(m));
        if (k) {
            hasher_str(&h, k, strlen(k));
        } else {
            /* No key: never named by code of another run. */
            hasher_u32(&h, 0x51de);
            hasher_u32(&h, d);
        }
    }
    Hash r = hasher_done(&h);
    s = state(c);
    s->dh[d] = r;
    s->dok[d] = 1;
    return r;
}

Hash cn_type(Compiler *c, TypeId t)
{
    CName *s = state(c);
    if (s->tok[t])
        return s->th[t];
    Hasher h;
    hasher_init(&h, 43);
    const Type ty = *type_get(c, t);
    hasher_u32(&h, ty.kind);
    if (ty.kind >= TY_FIRST_CONSTRUCTED) {
        hasher_u32(&h, ty.flags);
        switch (type_a_mode(ty.kind)) {
        case CNF_TYPE: hasher_hash(&h, cn_type(c, ty.a)); break;
        case CNF_DECL: hasher_hash(&h, ty.a ? cn_decl(c, ty.a) : (Hash){ 0, 0 }); break;
        default: hasher_u32(&h, ty.a); break;
        }
        if (type_n_mode(ty.kind, ty.flags) == CNF_TYPE)
            hasher_hash(&h, cn_type(c, (TypeId)ty.n));
        else
            hasher_u64(&h, ty.n);
        uint32_t len = type_list_len(c, t);
        hasher_u32(&h, len);
        for (uint32_t i = 0; i < len; i++) {
            uint32_t x = type_list(c, t)[i];
            if (type_list_is_type(ty.kind, i))
                hasher_hash(&h, cn_type(c, x));
            else
                hasher_u32(&h, x);
        }
    }
    Hash r = hasher_done(&h);
    s = state(c);
    s->th[t] = r;
    s->tok[t] = 1;
    return r;
}

Hash cn_inst(Compiler *c, DeclId fn, const TypeId *targs, uint32_t n)
{
    Hasher h;
    hasher_init(&h, 53);
    hasher_hash(&h, cn_decl(c, fn));
    hasher_u32(&h, n);
    for (uint32_t i = 0; i < n; i++)
        hasher_hash(&h, cn_type(c, targs[i]));
    return hasher_done(&h);
}

void cn_hex(Hash h, char out[17])
{
    static const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++)
        out[i] = digits[(h.lo >> (60 - 4 * i)) & 15];
    out[16] = 0;
}

/* ---- Units of code (cname.h) ------------------------------------------------------- */

static Hash seeded(uint64_t seed, Hash h)
{
    Hasher x;
    hasher_init(&x, seed);
    hasher_hash(&x, h);
    return hasher_done(&x);
}

Hash cn_unit_decl(Compiler *c, DeclId d)
{
    const Decl *dp = &c->prog->decls.items[d];
    if (dp->generic)
        return seeded(61, cn_decl(c, d));
    if (dp->kind == DK_FN && dp->owner && c->files.items[dp->file]->generated)
        return cn_unit_decl(c, dp->owner);
    return cn_decl(c, d);
}

Hash cn_unit_inst(Compiler *c, DeclId fn, const TypeId *targs, uint32_t n)
{
    if (!n)
        return cn_unit_decl(c, fn);
    return seeded(67, cn_inst(c, fn, targs, n));
}

/* ---- Symbols (cname.h) -------------------------------------------------------------- */

static bool sym_punct(unsigned char ch)
{
    return ch < 0x21 || ch == 0x7f || ch == '.' || ch == '[' || ch == ']' || ch == ',' || ch == '#'
        || ch == '%' || ch == '"' || ch == '\'' || ch == '\\' || ch == '(' || ch == ')';
}

const char *cn_module_sym(Compiler *c, ModuleId m)
{
    CName *s = state(c);
    if (m >= s->nmsym) {
        uint32_t n = c->prog->modules.len + 16;
        const char **ms = arena_alloc(&c->arena, n * sizeof *ms);
        memset(ms, 0, n * sizeof *ms);
        if (s->nmsym)
            memcpy(ms, s->msym, s->nmsym * sizeof *ms);
        s->msym = ms;
        s->nmsym = n;
    }
    if (s->msym[m])
        return s->msym[m];
    const Module *mod = module_get(c, m);
    const char *raw;
    if (m + 1 == c->prog->prelude)
        raw = "std/builtin";
    else if (mod->is_root)
        raw = c->root_sym ? c->root_sym : "main";
    else
        raw = mod->path ? sym_text(&c->names, mod->path) : "main";
    /* The root's `#root` (main.c, root_symbol) is kept as it is: no import
     * path spells it, since a path's `#` is escaped. */
    size_t len = strlen(raw), keep = len;
    if (mod->is_root && len > 5 && !strcmp(raw + len - 5, "#root"))
        keep = len - 5;
    static const char hex[] = "0123456789abcdef";
    char *out = arena_alloc(&c->arena, len * 3 + 1), *o = out;
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)raw[i];
        if (i < keep && (sym_punct(ch) || (ch == '/' && mod->is_root))) {
            *o++ = '%';
            *o++ = hex[ch >> 4];
            *o++ = hex[ch & 15];
        } else {
            *o++ = (char)ch;
        }
    }
    *o = 0;
    s->msym[m] = out;
    return out;
}

const char *cn_type_sym(Compiler *c, TypeId t, bool *ambiguous)
{
    return type_sym_name(c, t, ambiguous);
}

void cn_ident_part(const char *name, size_t max, char *buf, size_t cap)
{
    size_t n = strlen(buf);
    for (size_t i = 0; name[i] && i < max && n + 1 < cap; i++) {
        unsigned char ch = (unsigned char)name[i];
        buf[n++] = (char)(ch < 0x80 && isalnum(ch) ? ch : '_');
    }
    buf[n] = 0;
}

Hash cn_unit_type(Compiler *c, TypeId t)
{
    const Type *ty = type_get(c, t);
    switch ((TypeKind)ty->kind) {
    case TY_STRUCT: case TY_ENUM: case TY_UNION: case TY_PAYLOAD:
        return cn_unit_decl(c, ty->a);
    default:
        return (Hash){ 0, 0 };
    }
}
