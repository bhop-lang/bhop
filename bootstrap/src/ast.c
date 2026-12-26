#include "ast.h"

static const char *const kind_names[] = {
#define X(name) #name,
    NODE_KINDS(X)
#undef X
};

const char *node_kind_name(NodeKind k)
{
    return k < N_COUNT ? kind_names[k] : "?";
}

void ast_init(Ast *ast, Compiler *c, uint32_t file)
{
    memset(ast, 0, sizeof *ast);
    ast->compiler = c;
    ast->file = file;
    ast_add(ast, N_NONE, 0, 0, 0, 0, 0, (Span){ .file = file });
    vec_push(&c->arena, &ast->extra, 0);   /* ListId 0: the empty list */
}

NodeId ast_add(Ast *ast, NodeKind kind, uint16_t op, uint32_t flags,
               uint32_t a, uint32_t b, uint32_t c, Span span)
{
    if (ast->nodes.len == UINT32_MAX)
        fatal("too many syntax nodes");
    Node n = { .kind = (uint16_t)kind, .op = op, .flags = flags, .a = a, .b = b, .c = c };
    vec_push(&ast->compiler->arena, &ast->nodes, n);
    vec_push(&ast->compiler->arena, &ast->spans, span);
    return ast->nodes.len - 1;
}

ListId ast_add_list(Ast *ast, const uint32_t *items, uint32_t n)
{
    if (n == 0)
        return 0;
    ListId id = ast->extra.len;
    vec_push(&ast->compiler->arena, &ast->extra, n);
    for (uint32_t i = 0; i < n; i++)
        vec_push(&ast->compiler->arena, &ast->extra, items[i]);
    return id;
}

uint32_t ast_add_record(Ast *ast, const uint32_t *words, uint32_t n)
{
    uint32_t id = ast->extra.len;
    for (uint32_t i = 0; i < n; i++)
        vec_push(&ast->compiler->arena, &ast->extra, words[i]);
    return id;
}

FnRecord ast_fn_record(const Ast *ast, NodeId fn)
{
    const uint32_t *w = &ast->extra.items[ast_node(ast, fn)->c];
    return (FnRecord){ w[0], w[1], w[2], w[3], w[4], w[5] };
}

TypeRecord ast_type_record(const Ast *ast, NodeId decl)
{
    const uint32_t *w = &ast->extra.items[ast_node(ast, decl)->c];
    return (TypeRecord){ w[0], w[1] };
}

LoopRecord ast_loop_record(const Ast *ast, NodeId loop)
{
    const uint32_t *w = &ast->extra.items[ast_node(ast, loop)->c];
    return (LoopRecord){ w[0], w[1], w[2] };
}

/* ---- Traversal -------------------------------------------------------- */

typedef void (*Visit)(void *ctx, NodeId child);

static void node(NodeId id, Visit fn, void *ctx)
{
    if (id)
        fn(ctx, id);
}

static void list(const Ast *ast, ListId l, Visit fn, void *ctx)
{
    uint32_t n = ast_list_len(ast, l);
    const uint32_t *items = ast_list(ast, l);
    for (uint32_t i = 0; i < n; i++)
        fn(ctx, items[i]);
}

void ast_children(const Ast *ast, NodeId id, Visit fn, void *ctx)
{
    const Node *n = ast_node(ast, id);
    switch ((NodeKind)n->kind) {
    case N_EMBED: list(ast, n->b, fn, ctx); break;
    /* No children. */
    case N_NONE: case N_BIND_NAME: case N_SELF_TYPE: case N_INT_LIT: case N_FLOAT_LIT:
    case N_CHAR_LIT: case N_STRING_LIT: case N_BOOL_LIT: case N_NULL_LIT: case N_NAME:
    case N_SELF_VALUE: case N_DOT_NAME: case N_FOR_VAR: case N_BREAK: case N_CONTINUE:
    case N_PAT_NULL: case N_ELSE: case N_COUNT:
        break;

    /* A list in `a`. */
    case N_BIND_TUPLE: case N_DOT_LIT: case N_TUPLE: case N_FOR_TUPLE: case N_SELECT:
    case N_PAT_TUPLE: case N_TYPE_BLOCK:
        list(ast, n->a, fn, ctx);
        break;

    /* A node in `a`. */
    case N_IMPORT:
        list(ast, n->c, fn, ctx);
        node(n->a, fn, ctx);
        break;
    case N_TYPE_OPTIONAL: case N_TYPE_PTR_CONST: case N_TYPE_LEXICAL:
    case N_TYPE_SHARED: case N_TYPE_DYN: case N_PAREN:
    case N_UNSAFE_EXPR: case N_UNARY: case N_TRY: case N_UNWRAP: case N_CHAIN: case N_MUT_ARG:
    case N_UNSAFE_STMT:
    case N_EXPR_STMT: case N_RETURN: case N_FAIL: case N_DEFER: case N_ASSERT: case N_STATIC_ASSERT: case N_ASM: case N_ASM_OP:
    case N_PAT_LIT: case N_MEMBER: case N_TUPLE_INDEX:
        node(n->a, fn, ctx);
        break;

    /* A node in `b`. */
    case N_PARAM: case N_FN_PARAM: case N_NAMED_INIT: case N_OPTION: case N_PAR_BIND:
    case N_PAT_PATH: case N_PAT_DOT:
        node(n->b, fn, ctx);
        break;

    /* Nodes in `a` and `b`. */
    case N_TYPE_ARRAY: case N_TYPE_VIEW: case N_TYPE_ERROR_UNION: case N_BINARY: case N_IS: case N_RANGE:
    case N_COALESCE: case N_CAST: case N_ASSIGN: case N_PAT_RANGE:
        node(n->a, fn, ctx);
        node(n->b, fn, ctx);
        break;

    /* Two lists, or a list then a node. */
    case N_MODULE: case N_ATTRIBUTE:
        if (n->kind == N_MODULE)
            list(ast, n->a, fn, ctx);
        list(ast, n->b, fn, ctx);
        break;
    case N_ITEM: case N_SPAWN: case N_SCOPE: case N_PARALLEL: case N_TYPE_FN: case N_BLOCK_ARG:
        list(ast, n->a, fn, ctx);
        node(n->b, fn, ctx);
        break;
    case N_GENERIC_PARAM: case N_UNION_DECL: case N_VARIANT:
        list(ast, n->b, fn, ctx);
        node(n->c, fn, ctx);
        break;
    case N_CALL: case N_INDEX: case N_COMPOSITE: case N_MATCH_EXPR: case N_MATCH_STMT:
        node(n->a, fn, ctx);
        list(ast, n->b, fn, ctx);
        if (n->kind == N_CALL)
            node(n->c, fn, ctx);
        break;

    case N_FN_DECL: {
        FnRecord r = ast_fn_record(ast, id);
        list(ast, r.receiver_generics, fn, ctx);
        list(ast, r.generics, fn, ctx);
        node(r.specialization, fn, ctx);
        list(ast, r.params, fn, ctx);
        node(r.return_type, fn, ctx);
        node(n->b, fn, ctx);
        break;
    }
    case N_STRUCT_DECL: case N_ENUM_DECL: case N_INTERFACE_DECL: case N_TYPE_DECL: {
        TypeRecord r = ast_type_record(ast, id);
        list(ast, r.generics, fn, ctx);
        if (n->kind == N_TYPE_DECL) {
            node(n->b, fn, ctx);
            node(r.conformance, fn, ctx);
        } else {
            list(ast, r.conformance, fn, ctx);
            list(ast, n->b, fn, ctx);
        }
        break;
    }
    case N_FIELD:
        node(n->b, fn, ctx);
        node(n->c, fn, ctx);
        break;
    case N_BINDING:
        node(n->a, fn, ctx);
        node(n->b, fn, ctx);
        node(n->c, fn, ctx);
        break;
    case N_CATCH:
        node(n->a, fn, ctx);
        node(n->b, fn, ctx);
        node(n->c, fn, ctx);
        break;
    case N_ERRDEFER:
        node(n->a, fn, ctx);
        node(n->b, fn, ctx);
        break;
    case N_ARRAY_LIT: case N_FN_LIT:
        if (n->kind == N_ARRAY_LIT)
            node(n->a, fn, ctx);
        else
            list(ast, n->a, fn, ctx);
        node(n->b, fn, ctx);
        if (n->kind == N_ARRAY_LIT)
            list(ast, n->c, fn, ctx);
        else
            node(n->c, fn, ctx);
        break;
    case N_MATCH_ARM:
        list(ast, n->a, fn, ctx);
        node(n->b, fn, ctx);
        node(n->c, fn, ctx);
        break;
    case N_SELECT_ARM:
        node(n->b, fn, ctx);
        node(n->c, fn, ctx);
        break;
    case N_BLOCK:
        list(ast, n->a, fn, ctx);
        node(n->b, fn, ctx);
        break;
    case N_IF_STMT: case N_IF_EXPR:
        list(ast, n->a, fn, ctx);
        node(n->b, fn, ctx);
        break;
    case N_IF_ARM:
        if (n->flags & NF_LET) {
            list(ast, n->a, fn, ctx);
            node(n->c, fn, ctx);
        } else {
            node(n->a, fn, ctx);
        }
        node(n->b, fn, ctx);
        break;
    case N_WHILE: case N_FOR: {
        LoopRecord r = ast_loop_record(ast, id);
        list(ast, r.vars, fn, ctx);
        node(n->a, fn, ctx);
        node(n->b, fn, ctx);
        break;
    }
    }
}

/* ---- Dump ------------------------------------------------------------- */

/* The dump walks with an explicit stack: left-nested operator chains make
 * trees as deep as they are long. */
typedef struct DumpItem {
    NodeId id;
    uint32_t depth;
    bool close;     /* print the closing parenthesis of `id` */
} DumpItem;

typedef struct DumpCtx {
    const Ast *ast;
    FILE *out;
    Vec(DumpItem) stack;
    Vec(NodeId) children;
} DumpCtx;

static void dump_sym(DumpCtx *d, const char *label, Sym s)
{
    if (s)
        fprintf(d->out, " %s=%.*s", label, (int)sym_len(&d->ast->compiler->names, s),
                sym_text(&d->ast->compiler->names, s));
}

static void dump_open(DumpCtx *d, NodeId id, uint32_t depth)
{
    const Ast *ast = d->ast;
    const Node *n = ast_node(ast, id);
    Span sp = ast_span(ast, id);
    fprintf(d->out, "%*s(%s", (int)depth * 2, "", node_kind_name(n->kind));
    if (n->op)
        fprintf(d->out, " op=%u", n->op);
    if (n->flags)
        fprintf(d->out, " flags=%#x", n->flags);
    switch ((NodeKind)n->kind) {
    case N_IMPORT: case N_FN_DECL: case N_PARAM: case N_GENERIC_PARAM: case N_STRUCT_DECL:
    case N_UNION_DECL: case N_ENUM_DECL: case N_INTERFACE_DECL: case N_TYPE_DECL:
    case N_FIELD: case N_VARIANT: case N_BIND_NAME: case N_FN_PARAM: case N_INT_LIT:
    case N_FLOAT_LIT: case N_CHAR_LIT: case N_STRING_LIT: case N_NAME: case N_DOT_NAME:
    case N_NAMED_INIT: case N_OPTION: case N_PAR_BIND: case N_FOR_VAR: case N_BREAK:
    case N_CONTINUE: case N_PAT_DOT: case N_SELECT_ARM:
        dump_sym(d, "name", n->kind == N_IMPORT ? n->b : n->a);
        break;
    case N_MEMBER: case N_TUPLE_INDEX:
        dump_sym(d, "name", n->b);
        break;
    case N_PAT_PATH: case N_ATTRIBUTE: {
        uint32_t len = ast_list_len(ast, n->a);
        for (uint32_t i = 0; i < len; i++)
            dump_sym(d, "seg", ast_list(ast, n->a)[i]);
        break;
    }
    case N_WHILE: case N_FOR:
        dump_sym(d, "label", ast_loop_record(ast, id).label);
        break;
    case N_ITEM:
        if (n->c) {
            const char *t = sym_text(&ast->compiler->names, n->c);
            uint32_t len = sym_len(&ast->compiler->names, n->c);
            fputs(" doc=\"", d->out);
            for (uint32_t i = 0; i < len; i++) {
                if (t[i] == '\n')
                    fputs("\\n", d->out);
                else
                    fputc(t[i], d->out);
            }
            fputc('"', d->out);
        }
        break;
    default:
        break;
    }
    fprintf(d->out, " @%u:%u\n", sp.line, sp.col);
}

static void collect_child(void *ctx, NodeId child)
{
    DumpCtx *d = ctx;
    vec_push(&d->ast->compiler->arena, &d->children, child);
}

void ast_dump(const Ast *ast, NodeId id, FILE *out)
{
    DumpCtx d = { .ast = ast, .out = out };
    Arena *arena = &ast->compiler->arena;
    vec_push(arena, &d.stack, ((DumpItem){ id, 0, false }));
    while (d.stack.len) {
        DumpItem it = d.stack.items[--d.stack.len];
        if (it.close) {
            fprintf(out, "%*s)\n", (int)it.depth * 2, "");
            continue;
        }
        dump_open(&d, it.id, it.depth);
        vec_push(arena, &d.stack, ((DumpItem){ it.id, it.depth, true }));
        d.children.len = 0;
        ast_children(ast, it.id, collect_child, &d);
        for (uint32_t i = d.children.len; i-- > 0;)
            vec_push(arena, &d.stack, ((DumpItem){ d.children.items[i], it.depth + 1, false }));
    }
}
