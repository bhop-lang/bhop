/* Target selection and embedded resources are compiler inputs, not expressions.
 * Select complete parsed items before traversing selected initializers. */
#define _XOPEN_SOURCE 700
#include "inputs.h"
#include "program.h"
#include "check.h"
#include "incr.h"
#include "platform.h"
#include <stdlib.h>
#include <stdio.h>
#include <limits.h>

typedef enum FactType { F_BAD, F_BOOL, F_INT, F_OS, F_ARCH, F_ENDIAN, F_CASE } FactType;
typedef struct Fact { FactType type; uint64_t value; Sym name; } Fact;
static const char *const os_cases[] = { "Linux", "Macos", "Windows", "Freebsd", NULL };
static const char *const arch_cases[] = { "X86_64", "Aarch64", "Riscv64", "Wasm64", NULL };
static const char *const endian_cases[] = { "Little", "Big", NULL };
static bool named(Compiler *c, Sym name, const char *text)
{
    return !strcmp(sym_text(&c->names, name), text);
}
static Fact bad_condition(Compiler *c, Ast *ast, NodeId n)
{
    diag_at(c, ast, n, "invalid-attribute-argument", "invalid target selection condition");
    return (Fact){ F_BAD, 0, 0 };
}
static bool case_value(Compiler *c, FactType type, Sym name, uint64_t *out)
{
    const char *const *cases = type == F_OS ? os_cases : type == F_ARCH ? arch_cases :
        type == F_ENDIAN ? endian_cases : NULL;
    if (cases) for (uint32_t i = 0; cases[i]; i++)
        if (named(c, name, cases[i])) { *out = i; return true; }
    return false;
}
static Fact condition(Compiler *c, Ast *ast, NodeId id)
{
    if (stack_deep()) {
        if (!c->too_deep) diag_at(c, ast, id, "nesting-too-deep", "target condition is nested too deeply");
        c->too_deep = true;
        return (Fact){ F_BAD, 0, 0 };
    }
    const Node *n = ast_node(ast, id);
    if (n->kind == N_PAREN) return condition(c, ast, n->a);
    if (n->kind == N_BOOL_LIT) return (Fact){ F_BOOL, n->op, 0 };
    if (n->kind == N_DOT_NAME) return (Fact){ F_CASE, 0, n->a };
    if (n->kind == N_INT_LIT) {
        const char *text = sym_text(&c->names, n->a);
        uint64_t value = 0;
        unsigned base = 10;
        if (text[0] == '0' && text[1]) {
            if (text[1] == 'x') { base = 16; text += 2; }
            else if (text[1] == 'b') { base = 2; text += 2; }
            else if (text[1] == 'o') { base = 8; text += 2; }
        }
        for (const char *p = text; *p; p++) {
            if (*p == '_') continue;
            unsigned digit = *p >= '0' && *p <= '9' ? (unsigned)(*p - '0') :
                *p >= 'a' && *p <= 'f' ? (unsigned)(*p - 'a' + 10) :
                *p >= 'A' && *p <= 'F' ? (unsigned)(*p - 'A' + 10) : base;
            if (digit >= base || value > (UINT32_MAX - digit) / base)
                return bad_condition(c, ast, id);
            value = value * base + digit;
        }
        return (Fact){ F_INT, value, 0 };
    }
    if (n->kind == N_MEMBER && ast_node(ast, n->a)->kind == N_NAME &&
        named(c, ast_node(ast, n->a)->a, "target")) {
        if (named(c, n->b, "POINTER_BITS")) return (Fact){ F_INT, sizeof(void *) * CHAR_BIT, 0 };
        if (named(c, n->b, "ENDIAN")) {
            const unsigned int x = 1;
            return (Fact){ F_ENDIAN, *(const unsigned char *)&x ? 0 : 1, 0 };
        }
        if (named(c, n->b, "OS")) {
#if defined(__linux__)
            return (Fact){ F_OS, 0, 0 };
#elif defined(__APPLE__)
            return (Fact){ F_OS, 1, 0 };
#elif defined(_WIN32)
            return (Fact){ F_OS, 2, 0 };
#elif defined(__FreeBSD__)
            return (Fact){ F_OS, 3, 0 };
#endif
        }
        if (named(c, n->b, "ARCH")) {
#if defined(__x86_64__)
            return (Fact){ F_ARCH, 0, 0 };
#elif defined(__aarch64__)
            return (Fact){ F_ARCH, 1, 0 };
#elif defined(__riscv) && __riscv_xlen == 64
            return (Fact){ F_ARCH, 2, 0 };
#endif
        }
    }
    if (n->kind == N_UNARY && n->op == UOP_NOT) {
        Fact a = condition(c, ast, n->a);
        if (a.type == F_BOOL) return (Fact){ F_BOOL, !a.value, 0 };
        return bad_condition(c, ast, id);
    }
    if (n->kind == N_BINARY) {
        /* Deliberately evaluate both subtrees: invalid names are never hidden
         * by boolean short-circuiting. */
        Fact a = condition(c, ast, n->a), b = condition(c, ast, n->b);
        if (a.type == F_BAD || b.type == F_BAD) return (Fact){ F_BAD, 0, 0 };
        if (n->op == BOP_AND || n->op == BOP_OR) {
            if (a.type != F_BOOL || b.type != F_BOOL) return bad_condition(c, ast, id);
            return (Fact){ F_BOOL, n->op == BOP_AND ? a.value && b.value : a.value || b.value, 0 };
        }
        if (n->op == BOP_EQ || n->op == BOP_NE) {
            if (a.type == F_CASE && case_value(c, b.type, a.name, &a.value)) a.type = b.type;
            if (b.type == F_CASE && case_value(c, a.type, b.name, &b.value)) b.type = a.type;
            if (a.type != b.type || a.type == F_CASE) return bad_condition(c, ast, id);
            return (Fact){ F_BOOL, (a.value == b.value) == (n->op == BOP_EQ), 0 };
        }
    }
    return bad_condition(c, ast, id);
}
static bool select_item(Compiler *c, Ast *ast, NodeId id)
{
    Node n = *ast_node(ast, id);
    ListId attrs = n.kind == N_IMPORT ? n.c : n.a;
    uint32_t count = ast_list_len(ast, attrs), kept = 0;
    uint32_t *out = arena_alloc(&c->arena, (count + 1) * sizeof *out);
    bool selected = true, seen = false;
    for (uint32_t i = 0; i < count; i++) {
        NodeId attr = ast_list(ast, attrs)[i];
        Node a = *ast_node(ast, attr);
        if (ast_list_len(ast, a.a) != 1 || !named(c, ast_list(ast, a.a)[0], "when")) {
            out[kept++] = attr; continue;
        }
        if (seen) diag_at(c, ast, attr, "duplicate-attribute", "at most one @when may select a declaration");
        seen = true;
        if (ast_list_len(ast, a.b) != 1) { bad_condition(c, ast, attr); selected = false; continue; }
        Fact f = condition(c, ast, ast_list(ast, a.b)[0]);
        if (f.type != F_BOOL && f.type != F_BAD) bad_condition(c, ast, attr);
        selected = selected && f.type == F_BOOL && f.value;
    }
    ListId remaining = ast_add_list(ast, out, kept);
    if (n.kind == N_IMPORT) {
        ast->nodes.items[id].c = remaining;
        if (selected) for (uint32_t i = 0; i < kept; i++)
            diag_at(c, ast, out[i], "misplaced-attribute", "only @when may annotate an import");
    } else ast->nodes.items[id].a = remaining;
    return selected;
}
/* Returns the first malformed UTF-8 sequence's starting byte. */
static size_t utf8_error(const unsigned char *s, size_t n)
{
    for (size_t i = 0; i < n;) {
        size_t start = i;
        unsigned ch = s[i++], left, min, value;
        if (ch < 128) continue;
        if (ch >= 0xc2 && ch <= 0xdf) { left = 1; min = 0x80; value = ch & 31; }
        else if (ch >= 0xe0 && ch <= 0xef) { left = 2; min = 0x800; value = ch & 15; }
        else if (ch >= 0xf0 && ch <= 0xf4) { left = 3; min = 0x10000; value = ch & 7; }
        else return start;
        if (left > n - i) return start;
        while (left--) {
            ch = s[i++];
            if ((ch & 0xc0) != 0x80) return start;
            value = (value << 6) | (ch & 63);
        }
        if (value < min || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) return start;
    }
    return n;
}
static void load_embed(Compiler *c, Ast *ast, NodeId id)
{
    Node n = *ast_node(ast, id);
    bool bytes = named(c, n.a, "embed_bytes");
    if ((!bytes && !named(c, n.a, "embed_str")) || ast_list_len(ast, n.b) != 1) {
        diag_at(c, ast, id, "invalid-embed", "embedding requires one ordinary literal path"); return;
    }
    const Node *arg = ast_node(ast, ast_list(ast, n.b)[0]);
    if (arg->kind != N_STRING_LIT || arg->op != SK_PLAIN || arg->flags & NF_RAW) {
        diag_at(c, ast, id, "invalid-embed", "embedding requires one ordinary literal path"); return;
    }
    Sym path_sym = decode_string_literal(c, arg->a);
    const char *path = sym_text(&c->names, path_sym);
    size_t plen = sym_len(&c->names, path_sym);
    bool valid = plen && path[0] != '/' && !memchr(path, 0, plen);
#ifdef _WIN32
    valid = valid && path[0] != '\\' && !strchr(path, ':');
    const char *separators = "/\\";
#else
    const char *separators = "/";
#endif
    for (const char *p = path; *p;) {
        const char *end = strpbrk(p, separators);
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len == 2 && p[0] == '.' && p[1] == '.') valid = false;
        if (!end) break;
        p = end + 1;
    }
    if (!valid) { diag_at(c, ast, id, "invalid-embed", "resource paths must be relative and contain no parent traversal"); return; }
    const char *source = c->files.items[ast->file]->path;
    const char *slash = strrchr(source, '/');
    size_t dirlen = slash ? (size_t)(slash - source) + 1 : 1;
    const char *dir = slash ? arena_strndup(&c->arena, source, dirlen) : ".";
    char *base = platform_real_path_alloc(dir);
    size_t full_len = strlen(dir) + plen + 2;
    char *full = arena_alloc(&c->arena, full_len);
    snprintf(full, full_len, "%s%s%s", dir, slash ? "" : "/", path);
    char *resolved = platform_real_path_alloc(full);
    if (!base || !resolved) {
        free(base); free(resolved);
        diag_at(c, ast, id, "embed-read", "cannot resolve resource `%s`", path); return;
    }
    size_t blen = strlen(base);
    valid = !strncmp(base, resolved, blen) && (base[blen - 1] == '/' || resolved[blen] == '/');
    const char *boundary = arena_strndup(&c->arena, base, blen);
    free(base);
    if (!valid) { free(resolved); diag_at(c, ast, id, "invalid-embed", "resource resolves outside the declaring source directory"); return; }
    uint64_t size;
    FILE *f = platform_open_regular(resolved, &size);
    if (!f) {
        free(resolved); diag_at(c, ast, id, "embed-read", "resource is not a readable regular file"); return;
    }
    /* ConstValue stores one entry per byte. Bound that expansion explicitly. */
    if (size > 16u * 1024u * 1024u) {
        fclose(f); free(resolved); diag_at(c, ast, id, "invalid-embed", "resource exceeds the bootstrap 16 MiB limit"); return;
    }
    size_t len = (size_t)size;
    unsigned char *data = arena_alloc(&c->arena, len + 1);
    bool read_ok = fread(data, 1, len, f) == len && fgetc(f) == EOF && !ferror(f);
    if (fclose(f)) read_ok = false;
    if (!read_ok) { free(resolved); diag_at(c, ast, id, "embed-read", "cannot read a stable resource snapshot"); return; }
    if (c->incr) incr_world_resource(c, full, resolved, dir, boundary, data, (uint32_t)len);
    free(resolved);
    size_t bad = bytes ? len : utf8_error(data, len);
    if (bad != len) { diag_at(c, ast, id, "embed-utf8", "invalid UTF-8 at resource byte offset %zu", bad); return; }
    Sym contents = intern(&c->names, (const char *)data, len);
    ast->nodes.items[id] = (Node){ .kind = N_STRING_LIT, .op = bytes ? SK_BYTES : SK_PLAIN,
        .flags = NF_EMBEDDED, .a = contents };
}
typedef struct InputWalk { Compiler *c; Ast *ast; NodeId allowed; } InputWalk;
static void walk_inputs(void *ctx, NodeId id)
{
    InputWalk *w = ctx;
    if (stack_deep()) {
        if (!w->c->too_deep) diag_at(w->c, w->ast, id, "nesting-too-deep", "compiler input is nested too deeply");
        w->c->too_deep = true;
        return;
    }
    Node n = *ast_node(w->ast, id);
    if (n.kind == N_EMBED) {
        if (id == w->allowed) {
            load_embed(w->c, w->ast, id);
            if (ast_node(w->ast, id)->kind == N_EMBED) incr_resource_failed(w->c);
        }
        else diag_at(w->c, w->ast, id, "invalid-embed", "embedding is only a complete module const initializer");
        return;
    }
    if (n.kind == N_ATTRIBUTE && ast_list_len(w->ast, n.a) == 1 &&
        named(w->c, ast_list(w->ast, n.a)[0], "when"))
        diag_at(w->c, w->ast, id, "misplaced-attribute", "@when only selects module declarations or imports");
    ast_children(w->ast, id, walk_inputs, ctx);
}
void compiler_inputs(Compiler *c, Ast *ast)
{
    Node root = *ast_node(ast, ast->root);
    ListId lists[2] = { root.a, root.b };
    for (unsigned j = 0; j < 2; j++) {
        uint32_t count = ast_list_len(ast, lists[j]), kept = 0;
        uint32_t *items = arena_alloc(&c->arena, (count + 1) * sizeof *items);
        memcpy(items, ast_list(ast, lists[j]), count * sizeof *items);
        for (uint32_t i = 0; i < count; i++) {
            NodeId id = items[i];
            if (!select_item(c, ast, id)) continue;
            items[kept++] = id;
            Node n = *ast_node(ast, id);
            Node decl = n.kind == N_ITEM ? *ast_node(ast, n.b) : n;
            InputWalk walk = { c, ast, decl.kind == N_BINDING && decl.op == BK_CONST ? decl.c : 0 };
            walk_inputs(&walk, id);
        }
        ListId selected = ast_add_list(ast, items, kept);
        if (j) ast->nodes.items[ast->root].b = selected;
        else ast->nodes.items[ast->root].a = selected;
    }
}
