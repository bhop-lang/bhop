/* Projected lexical loans (7.10). A child reserves a place in its parent;
 * the parent's own edge stays live until the enclosing scope closes. */
#include "check_internal.h"

#include <string.h>

/* The projection spine excludes index expressions. Ignore parentheses and
 * explicit dereferences when aligning paths: p.f and (*p).f select the same
 * field. As in 7.3, indices do not establish disjointness. */
static NodeId parent(Checker *k, NodeId e)
{
    const Node *n = ast_node(k->ast, e);
    switch (n->kind) {
    case N_MEMBER: case N_TUPLE_INDEX: case N_INDEX: case N_UNWRAP: case N_PAREN:
        return n->a;
    case N_UNARY:
        return n->op == UOP_DEREF ? n->a : 0;
    default:
        return 0;
    }
}

bool lexical_base(Checker *k, NodeId site, NodeId e)
{
    if (!site)
        return false;
    NodeId p = parent(k, site);
    /* check_member walks consecutive member nodes in one pass. */
    if (ast_node(k->ast, site)->kind == N_MEMBER)
        while (p && p != e && ast_node(k->ast, p)->kind == N_MEMBER)
            p = parent(k, p);
    return p == e;
}

static NodeId step(Checker *k, NodeId e)
{
    while (e) {
        const Node *n = ast_node(k->ast, e);
        if (n->kind != N_PAREN && n->kind != N_UNARY)
            break;
        e = parent(k, e);
    }
    return e;
}

static LexicalPlace resolve(Checker *k, NodeId e)
{
    LexicalPlace p = { .leaf = step(k, e) };
    NodeId base = p.leaf;
    while (base && parent(k, base)) {
        p.depth++;
        base = step(k, parent(k, base));
    }
    /* Prelude buffer views are backed by their first operand. */
    if (base && ast_node(k->ast, base)->kind == N_CALL && file_in_std(k->c, k->file)) {
        const Node *call = ast_node(k->ast, base);
        const Node *cn = ast_node(k->ast, call->a);
        if (cn->kind == N_MEMBER && ast_list_len(k->ast, call->b)) {
            const char *name = sym_text(&k->c->names, cn->b);
            if (!strcmp(name, "buf_slice") || !strcmp(name, "buf_slice_mut"))
                return resolve(k, ast_list(k->ast, call->b)[0]);
        }
    }
    if (base && k->t->res[base].kind == RES_LOCAL)
        p.root = k->t->res[base].id + 1;
    return p;
}

static bool overlap(Checker *k, LexicalPlace a, LexicalPlace b)
{
    if (a.root != b.root)
        return false;
    while (a.depth > b.depth) {
        a.leaf = step(k, parent(k, a.leaf));
        a.depth--;
    }
    while (b.depth > a.depth) {
        b.leaf = step(k, parent(k, b.leaf));
        b.depth--;
    }
    for (uint32_t i = 0; i < a.depth; i++) {
        const Node *x = ast_node(k->ast, a.leaf), *y = ast_node(k->ast, b.leaf);
        if (x->kind != y->kind)
            return true; /* unknown projection: cannot prove disjointness */
        if ((x->kind == N_MEMBER || x->kind == N_TUPLE_INDEX)
            && k->t->res[a.leaf].kind != RES_SWIZZLE && k->t->res[b.leaf].kind != RES_SWIZZLE
            && k->t->res[a.leaf].id != k->t->res[b.leaf].id)
            return false;
        a.leaf = step(k, x->a);
        b.leaf = step(k, y->a);
    }
    return true;
}

static bool check_access(Checker *k, NodeId e, LexicalPlace p, bool writing)
{
    if (!p.root)
        return true;
    uint32_t ignored;
    if (u32map_get(&k->loan_errors, e, &ignored))
        return false;
    for (uint32_t i = 0; i < k->lexical_loans.len; i++) {
        LexicalLoan loan = k->lexical_loans.items[i];
        if (!overlap(k, p, loan.place))
            continue;
        if (!writing && !loan.is_mut) {
            /* Even if this is the last syntactic read, a reference may
             * still need the original owner's storage. */
            k->t->flags[e] |= NODE_KEEP_OWNER;
            k->t->flags[p.leaf] |= NODE_KEEP_OWNER;
            continue;
        }
        if (k->call_floor && i >= k->call_floor - 1)
            kerr(k, e, "overlapping-arguments", "call operands borrow overlapping places");
        else
            kerr(k, e, "lexical-borrow-conflict", "the source is already borrowed in this scope");
        u32map_put(&k->c->arena, &k->loan_errors, e, 1);
        return false;
    }
    return true;
}

void lexical_access(Checker *k, NodeId e, bool writing)
{
    if (k->lexical_loans.len)
        check_access(k, e, resolve(k, e), writing);
}

/* Forwarding a scoped local or dereferencing one can preserve input
 * provenance. Borrowing the local wrapper's own storage never does. */
bool lexical_input(Checker *k, NodeId e, bool forwarding)
{
    LexicalPlace p = resolve(k, e);
    if (!p.root) {
        Res r = k->t->res[ast_unparen(k->ast, e)];
        if (r.kind != RES_DECL)
            return false;
        DeclKind kind = decl_get(k->c, r.id)->kind;
        return kind == DK_LET || kind == DK_CONST || kind == DK_ONCE_LET;
    }
    const LocalInfo *l = &k->body->locals.items[p.root - 1];
    if (!l->loan_input)
        return false;
    /* Only a borrowed receiver lends its own storage. A scoped parameter
     * lends its referents, not the slot holding the parameter. */
    if (l->is_param && p.root == k->self_local)
        return true;
    for (; e; e = parent(k, e)) {
        /* Explicit reference dereferences are rewritten as parentheses
         * with NODE_DEREF on the operand, just like implicit field access. */
        if (is_auto_deref(k, e) && type_kind(k->c, find_type(k, k->t->type[e])) == TY_BORROW)
            return true;
    }
    return forwarding;
}

void lexical_reserve(Checker *k, NodeId e, bool writing, bool forwarding)
{
    LexicalPlace p = resolve(k, e);
    if (!p.root) {
        kerr(k, e, "lexical-reference-use", "a reference requires a named place, not a temporary");
        return;
    }
    /* A match result may borrow unrelated places, but the pattern still
     * holds its owned scrutinee while the result is evaluated. */
    for (uint32_t i = 0; i < k->mframes.len; i++) {
        MoveFrame *frame = &k->mframes.items[i];
        if (!frame->match_result)
            continue;
        TypeId st = find_type(k, k->t->type[frame->operand]);
        if (st != TY_ERROR && type_class(k->c, st) == TC_OWNED
            && overlap(k, p, resolve(k, frame->operand))) {
            kerr(k, e, "lexical-reference-use", "cannot borrow a place held by a pattern");
            return;
        }
    }
    if (!check_access(k, e, p, writing))
        return;
    LexicalLoan loan = { .place = p, .depth = k->scope_ids.len, .is_mut = writing,
                         .from_input = lexical_input(k, e, forwarding) };
    vec_push(&k->c->arena, &k->lexical_loans, loan);
}

/* Explicit addresses, literals and nested scoped calls already installed
 * their edges while being checked. Only a forwarded place needs a new one. */
void lexical_forward(Checker *k, NodeId e, TypeId t, bool writing)
{
    NodeId place = ast_unparen(k->ast, e);
    const Node *n = ast_node(k->ast, place);
    if (n->kind == N_NAME || n->kind == N_SELF_VALUE || parent(k, place)) {
        lexical_reserve(k, e, writing || type_has_exclusive_ref(k->c, t), true);
        if (type_kind(k->c, t) == TY_BORROW) {
            k->t->flags[e] |= NODE_KEEP_OWNER;
            k->t->flags[place] |= NODE_KEEP_OWNER;
        }
    }
}

NodeId scoped_source(Checker *k, NodeId e)
{
    NodeId src = ast_unparen(k->ast, e);
    const Node *value = ast_node(k->ast, src);
    return value->kind == N_UNARY && value->op == UOP_MOVE ? ast_unparen(k->ast, value->a) : src;
}

/* Collect each result in isolation, including places forwarded through a
 * nested conditional. An arm cannot lend its own bindings to the result. */
void lexical_collect(Checker *k, BranchLoans *arms, NodeId e, uint32_t mark)
{
    TypeId t = find_type(k, k->t->type[e]);
    if (t && t != TY_ERROR && t != TY_NEVER && type_is_scoped(k->c, t)) {
        lexical_forward(k, scoped_source(k, e), t, false);
        for (uint32_t i = mark; i < k->lexical_loans.len; i++) {
            LexicalLoan loan = k->lexical_loans.items[i];
            /* Roots are one-based; locals are zero-based. */
            if (loan.place.root > arms->first_local)
                kerr(k, loan.place.leaf, "lexical-reference-use", "a reference cannot outlive its source binding");
            else
                vec_push(&k->c->arena, &arms->results, loan);
        }
    }
    k->lexical_loans.len = mark;
}

/* Publish only after all arms have closed, at the result's depth. */
void lexical_join(Checker *k, const BranchLoans *arms)
{
    for (uint32_t i = 0; i < arms->results.len; i++) {
        LexicalLoan loan = arms->results.items[i];
        loan.depth = k->scope_ids.len;
        vec_push(&k->c->arena, &k->lexical_loans, loan);
    }
}
