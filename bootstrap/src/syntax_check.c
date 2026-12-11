#include "syntax_check.h"
#include "program.h"

/* Context inherited from the enclosing nodes. */
enum {
    CTX_SLICE = 2,  /* directly inside slice brackets: open ranges allowed */
    CTX_INTERFACE = 4, /* directly inside an interface: bodies may be omitted */
    CTX_ARGUMENT = 8,  /* an argument of a call: `..e` is a spread (A.8 rule 13) */
};

typedef struct Item {
    NodeId node;
    uint32_t ctx;
} Item;

typedef struct Checker {
    Compiler *c;
    const Ast *ast;
    Sym blank;
    /* Explicit stack: left-nested chains such as `a + b + ... + z` make
     * trees as deep as they are long, too deep for C recursion. */
    Vec(Item) stack;
    uint32_t child_ctx;
} Checker;

static void error(Checker *K, NodeId at, const char *slug, const char *msg)
{
    Span s = ast_span(K->ast, at);
    diag_report(K->c, SEV_ERROR, slug, s.file, s.start, node_range_end(K->c, K->ast, at), s.line, s.col, "%s",
                msg);
}

static void push_child(void *ctx, NodeId child)
{
    Checker *K = ctx;
    vec_push(&K->c->arena, &K->stack, ((Item){ child, K->child_ctx }));
}

static void check_initializers(Checker *K, ListId inits)
{
    uint32_t n = ast_list_len(K->ast, inits);
    const uint32_t *items = ast_list(K->ast, inits);
    for (uint32_t i = 1; i < n; i++) {
        bool first_named = ast_node(K->ast, items[0])->kind == N_NAMED_INIT;
        bool named = ast_node(K->ast, items[i])->kind == N_NAMED_INIT;
        if (named != first_named) {
            error(K, items[i], "mixed-initializers",
                  "a composite literal uses either named or positional initializers, not both");
            return;
        }
    }
}

/* 6.9: a call, an optional chain whose last operation is a call, a
 * `spawn`, any expression after `try`, or an expression followed by
 * `catch` or `??` with a handler. */
static bool is_statement_expression(const Ast *ast, NodeId e)
{
    switch (ast_node(ast, e)->kind) {
    case N_CALL: case N_SPAWN: case N_TRY: case N_CATCH: case N_COALESCE:
        return true;
    case N_CHAIN:
        return ast_node(ast, ast_node(ast, e)->a)->kind == N_CALL;
    default:
        return false;
    }
}

static void check_node(Checker *K, NodeId id, uint32_t ctx)
{
    const Ast *ast = K->ast;
    const Node *n = ast_node(ast, id);
    switch ((NodeKind)n->kind) {
    case N_BINDING:
        if (n->op != BK_VAR && !n->c)
            error(K, id, "missing-initializer", "only a `var` may omit its initializer");
        if ((n->flags & NF_ONCE) && n->op == BK_CONST)
            error(K, id, "once-const", "`once` applies to `let` only");
        break;
    case N_COMPOSITE:
        check_initializers(K, n->b);
        break;
    case N_DOT_LIT:
        check_initializers(K, n->a);
        break;
    case N_ARRAY_LIT:
        check_initializers(K, n->c);
        break;
    case N_EXPR_STMT:
        if (!is_statement_expression(ast, n->a))
            error(K, id, "invalid-expression-statement",
                  "this expression is not a statement; only calls, optional chains ending in a "
                  "call, `spawn`, expressions after `try`, and expressions followed by `catch` or "
                  "`??` are");
        break;
    case N_FN_DECL:
        if (!(n->flags & (NF_HAS_BODY | NF_EXTERN)) && !(ctx & CTX_INTERFACE))
            error(K, id, "missing-function-body",
                  "only a method of an interface may omit its body");
        break;
    case N_RANGE:
        /* One error per range: a missing upper bound of `..=` is the more
         * specific fault, wherever the range stands. */
        if ((n->flags & NF_INCLUSIVE) && !n->b)
            error(K, id, "inclusive-range-without-end",
                  "an inclusive range `..=` needs its upper bound");
        else if ((ctx & CTX_ARGUMENT) && !n->a && n->b && !(n->flags & NF_INCLUSIVE))
            break;                      /* a spread; the checker checks where it may stand */
        else if ((!n->a || !n->b) && !(ctx & CTX_SLICE))
            error(K, id, "open-range-outside-slice",
                  "a range with an omitted bound is valid only directly inside slice brackets");
        break;
    case N_TYPE_FN: case N_TYPE_BLOCK: {
        uint32_t len = ast_list_len(ast, n->a);
        for (uint32_t i = 0; i < len; i++) {
            NodeId p = ast_list(ast, n->a)[i];
            if (ast_node(ast, p)->a) {
                /* Once per type, at its first named parameter. */
                error(K, p, "named-function-type-parameter",
                      n->kind == N_TYPE_FN ? "the parameters of a function type are not named (3.7)"
                                           : "the parameters of a block type are not named (3.7)");
                break;
            }
        }
        break;
    }
    case N_FN_LIT: case N_BLOCK_ARG: {
        uint32_t len = ast_list_len(ast, n->a);
        for (uint32_t i = 0; i < len; i++) {
            NodeId p = ast_list(ast, n->a)[i];
            const Node *pn = ast_node(ast, p);
            /* Without a name, the parameter is valid only as a bare name,
             * which parsed as a type. */
            bool named = !pn->a && ast_node(ast, pn->b)->kind == N_NAME;
            bool bare = named && !(pn->flags & (NF_MUT | NF_MOVE));
            /* A block's parameter is a name with an optional mode, which
             * the checker matches against the block type's (A.7, 5.15). */
            bool ok = n->kind == N_BLOCK_ARG ? named : pn->a || bare;
            if (!ok)
                error(K, p, "invalid-function-literal-parameter",
                      n->kind == N_FN_LIT ? "a function literal parameter is `name: type` or a name alone"
                                          : "a block parameter is a name with its block type's mode, `x`, `mut x` "
                                            "or `move x`: its type is the block type's (5.15)");
        }
        break;
    }
    case N_VARIANT: {
        /* 4.5: payload fields are visible wherever the enum is. */
        if (!(n->flags & NF_PAYLOAD))
            break;
        uint32_t len = ast_list_len(ast, n->b);
        for (uint32_t i = 0; i < len; i++) {
            const Node *item = ast_node(ast, ast_list(ast, n->b)[i]);
            if (item->flags & NF_PUB)
                error(K, item->b, "pub-on-payload-field",
                      "a payload field takes no `pub`; it is visible wherever its enum is");
        }
        break;
    }
    case N_SELECT_ARM:
        if (n->a && ast_node(ast, n->b)->kind == N_NAME && ast_node(ast, n->b)->a == K->blank)
            error(K, id, "invalid-select-arm", "the default arm `_` takes no binding");
        break;
    default:
        break;
    }
}

static uint32_t context_for_children(const Ast *ast, NodeId id, uint32_t ctx)
{
    const Node *n = ast_node(ast, id);
    ctx &= ~(uint32_t)(CTX_SLICE | CTX_INTERFACE | CTX_ARGUMENT);
    return n->kind == N_INTERFACE_DECL ? ctx | CTX_INTERFACE : ctx;
}

void check_syntax(Compiler *c, const Ast *ast)
{
    Checker K = { .c = c, .ast = ast, .blank = intern(&c->names, "_", 1) };
    vec_push(&c->arena, &K.stack, ((Item){ ast->root, 0 }));
    while (K.stack.len) {
        Item it = K.stack.items[--K.stack.len];
        check_node(&K, it.node, it.ctx);
        K.child_ctx = context_for_children(ast, it.node, it.ctx);
        const Node *n = ast_node(ast, it.node);
        if (n->kind == N_INDEX) {
            push_child(&K, n->a);
            K.child_ctx |= CTX_SLICE;
            uint32_t len = ast_list_len(ast, n->b);
            for (uint32_t i = 0; i < len; i++)
                push_child(&K, ast_list(ast, n->b)[i]);
        } else if (n->kind == N_CALL) {
            push_child(&K, n->a);
            K.child_ctx |= CTX_ARGUMENT;
            uint32_t len = ast_list_len(ast, n->b);
            for (uint32_t i = 0; i < len; i++)
                push_child(&K, ast_list(ast, n->b)[i]);
            if (n->c) {
                K.child_ctx &= ~(uint32_t)CTX_ARGUMENT;
                push_child(&K, n->c);
            }
        } else {
            ast_children(ast, it.node, push_child, &K);
        }
    }
}
