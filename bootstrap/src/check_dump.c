/* `bhopc check --dump-types=json` (DESIGN.md 4.19): the types and the
 * decisions the checker fixed in each function body, one JSON object per
 * line, for the annotation round trip of the formal track
 * (docs/formal-core.md T.5 a; tools/formal/roundtrip.py).
 *
 * Nothing here runs without the flag: Compiler.dump is NULL then. With
 * it, each body costs one walk over its nodes. */
#include "check_internal.h"
#include "cname.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

typedef Vec(char) DumpBuf;

struct TypeDump {
    DumpBuf out;
    uint32_t bodies;
};

void type_dump_init(Compiler *c)
{
    c->dump = arena_alloc(&c->arena, sizeof *c->dump);
}

static void put(Compiler *c, const char *s)
{
    while (*s)
        vec_push(&c->arena, &c->dump->out, *s++);
}

static void putf(Compiler *c, const char *fmt, ...) BHOPC_PRINTF(2, 3);
static void putf(Compiler *c, const char *fmt, ...)
{
    char buf[64];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    put(c, buf);
}

/* A JSON string. */
static void put_str(Compiler *c, const char *s)
{
    vec_push(&c->arena, &c->dump->out, '"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\') {
            vec_push(&c->arena, &c->dump->out, '\\');
            vec_push(&c->arena, &c->dump->out, (char)*p);
        } else if (*p < 0x20) {
            putf(c, "\\u%04x", *p);
        } else {
            vec_push(&c->arena, &c->dump->out, (char)*p);
        }
    }
    vec_push(&c->arena, &c->dump->out, '"');
}

static void put_type(Compiler *c, TypeId t)
{
    put_str(c, t ? type_dump_name(c, t) : "");
}

static void put_types(Compiler *c, const TypeId *ts, uint32_t n)
{
    put(c, "[");
    for (uint32_t i = 0; i < n; i++) {
        if (i)
            put(c, ",");
        put_type(c, ts[i]);
    }
    put(c, "]");
}

/* A declaration by name: `module:key`, the module part left out for the
 * root module; an instantiation by its generic's name. */
static void put_decl(Compiler *c, DeclId d)
{
    for (int i = 0; i < 64 && decl_get(c, d)->generic; i++)
        d = decl_get(c, d)->generic;
    const Decl *dp = decl_get(c, d);
    const char *key = cn_decl_key(c, d);
    const Module *m = module_get(c, dp->module);
    char buf[512];
    snprintf(buf, sizeof buf, "%s%s%s", m->path ? sym_text(&c->names, m->path) : "", m->path ? ":" : "",
             key ? key : "?");
    put_str(c, buf);
}

static void put_span(Compiler *c, const Ast *ast, NodeId n)
{
    Span sp = ast_span(ast, n);
    putf(c, "\"s\":%u,\"e\":%u", sp.start, sp.end);
}

/* What a node's Res names, by names and small indexes only: DeclIds of
 * instantiations, TypeIds and local numbers differ between runs. */
static void put_res(Checker *k, NodeId n, Res r)
{
    Compiler *c = k->c;
    const Node *nd = ast_node(k->ast, n);
    char buf[64];
    switch ((ResKind)r.kind) {
    case RES_NONE:
        return;
    case RES_LOCAL: {
        put(c, ",\"r\":");
        const LocalInfo *li = r.id < k->body->locals.len ? &k->body->locals.items[r.id] : NULL;
        if (li && li->name) {
            put(c, "\"local ");
            put(c, sym_text(&c->names, li->name));
            put(c, "\"");
        } else {
            putf(c, "\"local #%u\"", r.id);
        }
        return;
    }
    case RES_DECL: case RES_METHOD:
        put(c, r.kind == RES_DECL ? ",\"r\":\"decl\",\"rd\":" : ",\"r\":\"method\",\"rd\":");
        put_decl(c, r.id);
        /* The type arguments of a generic function (generic_finish). */
        if ((nd->kind == N_NAME || nd->kind == N_MEMBER || nd->kind == N_CALL || nd->kind == N_INDEX
             || nd->kind == N_BINARY)
            && r.aux && r.aux < c->types->types.len && type_kind(c, r.aux) == TY_TARGS) {
            put(c, ",\"ta\":");
            put_types(c, type_list(c, r.aux), type_list_len(c, r.aux));
        }
        return;
    case RES_TYPE:
        put(c, ",\"r\":\"type\",\"rt\":");
        put_type(c, r.id);
        return;
    case RES_MODULE: snprintf(buf, sizeof buf, "module"); break;
    case RES_BUILTIN: snprintf(buf, sizeof buf, "builtin %u", r.id); break;
    case RES_FIELD: snprintf(buf, sizeof buf, "field %u", r.id); break;
    case RES_VARIANT: snprintf(buf, sizeof buf, "variant %u", r.id); break;
    case RES_TUPLE_FIELD: snprintf(buf, sizeof buf, "tuple %u", r.id); break;
    case RES_BUILTIN_METHOD: snprintf(buf, sizeof buf, "builtin-method %u", r.id); break;
    case RES_CLOSURE: snprintf(buf, sizeof buf, "closure"); break;
    case RES_SWIZZLE: snprintf(buf, sizeof buf, "swizzle %u %u", r.id, r.aux); break;
    case RES_CONSTRAINT_METHOD: snprintf(buf, sizeof buf, "constraint-method %u", r.id); break;
    case RES_DYN_METHOD: snprintf(buf, sizeof buf, "dyn-method %u", r.id); break;
    default: snprintf(buf, sizeof buf, "res %u", r.kind); break;
    }
    put(c, ",\"r\":");
    put_str(c, buf);
}

static void put_conv(Compiler *c, Res r)
{
    if (r.kind == RES_NONE)
        put(c, "\"same\"");
    else if (r.kind == RES_TYPE)
        put(c, "\"Error\"");
    else
        putf(c, "\"res %u\"", r.kind);
}

typedef struct DumpWalk {
    Checker *k;
    U32Map dflt;                /* node -> 1: its type was a defaulted constant's */
    Vec(uint32_t) stack;        /* (node, parent) pairs */
} DumpWalk;

static void push_child(void *ctx, NodeId ch)
{
    DumpWalk *w = ctx;
    if (!ch)
        return;
    vec_push(&w->k->c->arena, &w->stack, ch);
    vec_push(&w->k->c->arena, &w->stack, 0);    /* its parent, set by the caller */
}

/* The record of an expression node: its final type, its conversion, its
 * resolution, its unwrap and the flags that record decisions. */
static void dump_node(DumpWalk *w, NodeId n, NodeId parent, uint32_t b)
{
    Checker *k = w->k;
    Compiler *c = k->c;
    const CheckedBody *body = k->body;
    TypeId t = body->node_type[n];
    if (!t && body->node_res[n].kind == RES_NONE)
        return;
    putf(c, "{\"b\":%u,\"node\":", b);
    put_str(c, node_kind_name((NodeKind)ast_node(k->ast, n)->kind));
    put(c, ",");
    put_span(c, k->ast, n);
    put(c, ",\"t\":");
    put_type(c, t);
    if (body->node_coerce[n]) {
        put(c, ",\"c\":");
        put_type(c, body->node_coerce[n]);
    }
    put_res(k, n, body->node_res[n]);
    uint16_t fl = body->node_flags[n];
    if (fl & (NODE_UNWRAP | NODE_DEREF | NODE_INDEX_LOOP | NODE_MAP_LOOP)) {
        put(c, ",\"f\":\"");
        if (fl & NODE_UNWRAP)
            put(c, "u");
        if (fl & NODE_DEREF)
            put(c, "d");
        if (fl & NODE_INDEX_LOOP)
            put(c, "i");
        if (fl & NODE_MAP_LOOP)
            put(c, "m");
        put(c, "\"");
    }
    const Unwrap *u = (fl & NODE_UNWRAP) ? body_unwrap(body, n) : NULL;
    if (u) {
        put(c, ",\"raw\":");
        put_type(c, u->raw);
        put(c, ",\"conv\":[");
        for (uint32_t i = 0; i < u->layers && i < UNWRAP_MAX_LAYERS; i++) {
            if (i)
                put(c, ",");
            put_conv(c, u->conv[i]);
        }
        put(c, "]");
    }
    uint32_t one;
    if (u32map_get(&w->dflt, n, &one)) {
        put(c, ",\"dflt\":true,\"p\":");
        put_str(c, parent ? node_kind_name((NodeKind)ast_node(k->ast, parent)->kind) : "");
    }
    put(c, "}\n");
}

/* A `let` or `var` binding: where its type is written or would be. */
static void dump_binding(DumpWalk *w, NodeId n, uint32_t b)
{
    Checker *k = w->k;
    Compiler *c = k->c;
    const Node *nd = ast_node(k->ast, n);
    if (!nd->a)
        return;
    const Node *pat = ast_node(k->ast, nd->a);
    TypeId t = 0;
    if (pat->kind == N_BIND_NAME) {
        Res r = k->body->node_res[nd->a];
        if (r.kind == RES_LOCAL && r.id < k->body->locals.len)
            t = k->body->locals.items[r.id].type;
    } else if (nd->c) {
        t = k->body->node_coerce[nd->c] ? k->body->node_coerce[nd->c] : k->body->node_type[nd->c];
    }
    putf(c, "{\"b\":%u,\"bind\":\"%s\",", b, nd->op == BK_CONST ? "const" : nd->op == BK_VAR ? "var" : "let");
    put_span(c, k->ast, nd->a);
    putf(c, ",\"typed\":%s,\"t\":", nd->b ? "true" : "false");
    put_type(c, t);
    if (nd->c) {
        Span sp = ast_span(k->ast, nd->c);
        putf(c, ",\"init\":[%u,%u]", sp.start, sp.end);
    }
    put(c, "}\n");
}

/* A function literal: its parameters, and whether its result type is
 * written; the literal's own type holds what inference found. */
static void dump_literal(DumpWalk *w, NodeId n, uint32_t b)
{
    Checker *k = w->k;
    Compiler *c = k->c;
    const Node *nd = ast_node(k->ast, n);
    TypeId t = k->body->node_type[n];
    if (t && type_kind(c, t) == TY_SHARED && type_kind(c, type_elem(c, t)) == TY_FN)
        t = type_elem(c, t);
    if (!t || type_kind(c, t) != TY_FN)
        return;
    putf(c, "{\"b\":%u,\"lit\":true,", b);
    put_span(c, k->ast, n);
    putf(c, ",\"arrow\":%s,\"ret_typed\":%s,\"t\":", (nd->flags & NF_ARROW) ? "true" : "false",
         nd->b ? "true" : "false");
    put_type(c, t);
    put(c, ",\"params\":[");
    uint32_t np = ast_list_len(k->ast, nd->a);
    for (uint32_t i = 0; i < np; i++) {
        NodeId p = ast_list(k->ast, nd->a)[i];
        Span sp = ast_span(k->ast, p);
        putf(c, "%s[%u,%u,%s]", i ? "," : "", sp.start, sp.end, ast_node(k->ast, p)->b ? "true" : "false");
    }
    put(c, "]");
    if (nd->c && !(nd->flags & NF_ARROW)) {
        Span sp = ast_span(k->ast, nd->c);
        putf(c, ",\"block\":%u", sp.start);
    }
    put(c, "}\n");
}

/* The generic uses of the body (8.2): where each is, and its arguments,
 * with whether they were written. */
static void dump_uses(Checker *k, uint32_t b)
{
    Compiler *c = k->c;
    for (uint32_t i = 0; i < k->uses.len; i++) {
        const GenericUse *u = &k->uses.items[i];
        const Decl *d = decl_get(c, u->d);
        putf(c, "{\"b\":%u,\"use\":", b);
        put_decl(c, u->d);
        putf(c, ",\"kind\":\"%s\",\"at\":", d->kind == DK_FN ? "fn" : "type");
        put_str(c, node_kind_name((NodeKind)ast_node(k->ast, u->at)->kind));
        put(c, ",");
        put_span(c, k->ast, u->at);
        if (u->res) {
            Span sp = ast_span(k->ast, u->res);
            putf(c, ",\"res\":[%u,%u],\"resk\":", sp.start, sp.end);
            put_str(c, node_kind_name((NodeKind)ast_node(k->ast, u->res)->kind));
        }
        putf(c, ",\"written\":%s,\"value\":%s,\"np\":%u,\"args\":", u->written ? "true" : "false",
             u->value ? "true" : "false", d->nprefix);
        put_types(c, u->args, d->ntparams);
        put(c, "}\n");
    }
}

void type_dump_body(Checker *k)
{
    Compiler *c = k->c;
    if (!k->body || !k->fn)
        return;
    const SourceFile *sf = c->files.items[k->file];
    if (sf->generated || sf->stub)
        return;
    const Decl *dp = decl_get(c, k->fn);
    const Module *m = module_get(c, dp->module);
    /* The standard library's bodies, its instances for the program's
     * types included, are left out: annotations never change them. */
    const char *mp = m->path ? sym_text(&c->names, m->path) : "";
    if (!strncmp(mp, "std/", 4) || !strcmp(mp, "std"))
        return;
    uint32_t b = c->dump->bodies++;
    putf(c, "{\"body\":%u,\"fn\":", b);
    put_decl(c, k->fn);
    put(c, ",\"file\":");
    put_str(c, sf->path);
    put(c, ",\"module\":");
    put_str(c, m->path ? sym_text(&c->names, m->path) : "");
    put(c, ",\"kind\":");
    put_str(c, k->subst ? "instance" : k->generic ? "generic" : "fn");
    if (k->subst) {
        put(c, ",\"args\":");
        put_types(c, k->inst_args, k->ninst_args);
    }
    put(c, "}\n");

    DumpWalk w = { .k = k };
    for (uint32_t i = 0; i < k->dflt.len; i++)
        u32map_put(&c->arena, &w.dflt, k->dflt.items[i], 1);
    /* Every node of the declaration, with its parent: an explicit stack
     * (DESIGN.md 1, bounded recursion). */
    vec_push(&c->arena, &w.stack, dp->node);
    vec_push(&c->arena, &w.stack, 0);
    while (w.stack.len) {
        NodeId parent = w.stack.items[--w.stack.len];
        NodeId n = w.stack.items[--w.stack.len];
        const Node *nd = ast_node(k->ast, n);
        if (nd->kind == N_BINDING)
            dump_binding(&w, n, b);
        else if (nd->kind == N_FN_LIT)
            dump_literal(&w, n, b);
        dump_node(&w, n, parent, b);
        uint32_t from = w.stack.len;
        ast_children(k->ast, n, push_child, &w);
        for (uint32_t i = from; i < w.stack.len; i += 2)
            w.stack.items[i + 1] = n;
    }
    dump_uses(k, b);
}

void type_dump_write(Compiler *c, FILE *out)
{
    fwrite(c->dump->out.items, 1, c->dump->out.len, out);
    fflush(out);
}
