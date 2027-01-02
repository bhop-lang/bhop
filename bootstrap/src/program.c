/* Module loading, declaration collection, signature resolution and name
 * lookup (program.h). See bootstrap/DESIGN.md sections 2 and 3. */
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700

#include "program.h"
#include "bundle.h"
#include "platform.h"
#include "target.h"

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "check.h"
#include "incr.h"
#include "lexer.h"
#include "parser.h"
#include "inputs.h"
#include "syntax_check.h"

typedef Vec(char *) PathList;
typedef Vec(uint32_t) U32Vec;

/* ---- Small utilities ------------------------------------------------------ */

static bool ident_byte(unsigned char ch)
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_'
           || ch >= 0x80;
}

/* The end of the first whole-word `name` on the first line of span s, or
 * 0: the head of a declaration, `pub fn Type.name`. */
static uint32_t name_end(Compiler *c, Span s, Sym name)
{
    const SourceFile *f = c->files.items[s.file];
    const char *n = sym_text(&c->names, name);
    uint32_t nl = sym_len(&c->names, name), lim = s.end < f->len ? s.end : f->len;
    if (!nl)
        return 0;
    for (uint32_t i = s.start; i + nl <= lim && f->text[i] != '\n'; i++)
        if ((i == s.start || !ident_byte(f->text[i - 1])) && !memcmp(f->text + i, n, nl)
            && (i + nl == lim || !ident_byte(f->text[i + nl])))
            return i + nl;
    return 0;
}

/* The start of `body` when it lies inside s after its start: the end of
 * the head before it; else 0. */
static uint32_t before(const Ast *ast, Span s, NodeId body)
{
    if (!body)
        return 0;
    Span b = ast_span(ast, body);
    return b.file == s.file && b.start > s.start && b.start <= s.end ? b.start : 0;
}

uint32_t node_range_end(Compiler *c, const Ast *ast, NodeId node)
{
    Span s = ast_span(ast, node);
    if (s.file >= c->files.len || s.end <= s.start)
        return s.start;
    const Node *n = ast_node(ast, node);
    uint32_t e = 0;
    switch (n->kind) {
    case N_FN_DECL: case N_STRUCT_DECL: case N_UNION_DECL: case N_ENUM_DECL: case N_INTERFACE_DECL:
    case N_TYPE_DECL: case N_VARIANT:
        e = name_end(c, s, n->a);
        break;
    case N_ITEM:
        if (n->b && ast_span(ast, n->b).file == s.file) {
            e = node_range_end(c, ast, n->b);
            if (e <= s.start || e > s.end)
                e = 0;
        }
        break;
    case N_BINDING: {
        /* `let x: T` */
        NodeId last = n->b ? n->b : n->a;
        if (last) {
            Span l = ast_span(ast, last);
            if (l.file == s.file && l.end > s.start && l.end <= s.end)
                e = l.end;
        }
        break;
    }
    case N_IF_STMT: case N_IF_EXPR:
        if (ast_list_len(ast, n->a))
            e = before(ast, s, ast_node(ast, ast_list(ast, n->a)[0])->b);
        break;
    case N_IF_ARM: case N_WHILE: case N_FOR: case N_SCOPE: case N_PARALLEL: case N_ERRDEFER:
        e = before(ast, s, n->b);
        break;
    case N_UNSAFE_STMT: case N_UNSAFE_EXPR: case N_DEFER:
        e = before(ast, s, n->a);
        break;
    case N_MATCH_ARM: case N_SELECT_ARM:
        e = before(ast, s, n->c);
        break;
    case N_CATCH: case N_FN_LIT:
        if (n->c && ast_node(ast, n->c)->kind == N_BLOCK)
            e = before(ast, s, n->c);
        else
            e = s.end;
        break;
    case N_MATCH_STMT: case N_MATCH_EXPR:
        /* `match (x)` */
        if (n->a) {
            Span a = ast_span(ast, n->a);
            const SourceFile *f = c->files.items[s.file];
            if (a.file == s.file && a.end > s.start && a.end < s.end) {
                uint32_t i = a.end;
                while (i < s.end && (f->text[i] == ' ' || f->text[i] == '\t'))
                    i++;
                e = i < s.end && f->text[i] == ')' ? i + 1 : a.end;
            }
        }
        break;
    case N_BLOCK: case N_SELECT: case N_MODULE:
        break;
    default:
        return s.end;
    }
    return e > s.start ? e : span_head_end(c, s.file, s.start, s.end);
}

void diag_at(Compiler *c, const Ast *ast, NodeId node, const char *slug, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    Span s = ast_span(ast, node);
    diag_report(c, SEV_ERROR, slug, s.file, s.start, node_range_end(c, ast, node), s.line, s.col, "%s", buf);
}

const char *for_move_hint(Compiler *c, const Ast *ast, NodeId for_node)
{
    if (!for_node)
        return "";
    LoopRecord lr = ast_loop_record(ast, for_node);
    uint32_t nv = ast_list_len(ast, lr.vars);
    NodeId op = ast_node(ast, for_node)->a;
    if (!nv || !op)
        return "";
    Span v0 = ast_span(ast, ast_list(ast, lr.vars)[0]), v1 = ast_span(ast, ast_list(ast, lr.vars)[nv - 1]);
    Span o = ast_span(ast, op);
    const SourceFile *f = c->files.items[o.file];
    const char *generic = "; `move` before the loop's operand consumes it";
    if (v0.file != o.file || v1.end < v0.start || o.end < o.start || o.end > f->len || v1.end > f->len
        || v1.end - v0.start > 40 || o.end - o.start > 40)
        return generic;
    const char *vt = (const char *)f->text + v0.start, *ot = (const char *)f->text + o.start;
    int vn = (int)(v1.end - v0.start), on = (int)(o.end - o.start);
    if (memchr(vt, '\n', (size_t)vn) || memchr(ot, '\n', (size_t)on))
        return generic;
    char *buf = arena_alloc(&c->arena, 160);
    snprintf(buf, 160, "; `for (%.*s in move %.*s)` consumes `%.*s`", vn, vt, on, ot, on, ot);
    return buf;
}

void not_implemented(Compiler *c, const Ast *ast, NodeId node, const char *what)
{
    if (!ast) {
        /* Glue made with no source (lower.c's spawn glue) has no location. */
        c->unimplemented++;
        if (!c->quiet_unimplemented)
            tool_fail("not-implemented", "not implemented yet: %s", what);
        return;
    }
    Span s = ast_span(ast, node);
    compiler_unimplemented(c, "not-implemented", s.file, s.start, node_range_end(c, ast, node), s.line, s.col,
                           "not implemented yet: %s", what);
}

static char *path_join(Compiler *c, const char *dir, const char *name)
{
    size_t dl = strlen(dir), nl = strlen(name);
    while (dl > 1 && dir[dl - 1] == '/')
        dl--;
    bool dot = dl == 1 && dir[0] == '.';
    char *p = arena_alloc(&c->arena, dl + nl + 2);
    if (dot) {
        memcpy(p, name, nl + 1);
        return p;
    }
    memcpy(p, dir, dl);
    p[dl] = '/';
    memcpy(p + dl + 1, name, nl + 1);
    return p;
}

static bool is_dir(const char *path)
{
    return platform_file_kind(path) == PLATFORM_DIRECTORY;
}

static int compare_names(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* The included .bhop files of a module directory, in name order so that
 * output does not depend on the file system (10.1). Subdirectories are
 * other modules. */
static bool list_module_files(Compiler *c, const char *dir, PathList *out, bool include_tests)
{
    PlatformDir *d = platform_dir_open(dir);
    if (!d)
        return false;
    const char *entry;
    while ((entry = platform_dir_read(d)) != NULL) {
        if (!target_host_includes_source(entry, include_tests))
            continue;
        char *path = path_join(c, dir, entry);
        if (platform_file_kind(path) == PLATFORM_FILE)
            vec_push(&c->arena, out, path);
    }
    platform_dir_close(d);
    if (out->len > 1) /* an empty Vec has a null pointer, which qsort rejects */
        qsort(out->items, out->len, sizeof *out->items, compare_names);
    return true;
}

enum { FIELD_SCAN_MAX = 8 };

uint32_t program_field_find(Compiler *c, uint32_t first, uint32_t count, Sym name)
{
    Program *p = c->prog;
    if (count <= FIELD_SCAN_MAX || !name) {
        for (uint32_t i = 0; i < count; i++)
            if (p->fields.items[first + i].name == name)
                return i;
        return UINT32_MAX;
    }
    uint32_t ix;
    if (!u32map_get(&p->field_ix, first + 1, &ix) || p->field_map_count.items[ix - 1] != count) {
        vec_push(&c->arena, &p->field_maps, ((U32Map){ 0 }));
        vec_push(&c->arena, &p->field_map_count, count);
        ix = p->field_maps.len;
        U32Map *m = &p->field_maps.items[ix - 1];
        for (uint32_t i = count; i-- > 0;)
            if (p->fields.items[first + i].name)
                u32map_put(&c->arena, m, p->fields.items[first + i].name, i + 1);
        u32map_put(&c->arena, &p->field_ix, first + 1, ix);
    }
    uint32_t v;
    return u32map_get(&p->field_maps.items[ix - 1], name, &v) ? v - 1 : UINT32_MAX;
}

uint32_t program_module_dir(Compiler *c, const char *dir, const char *const **files, uint32_t *n)
{
    PathList list = { 0 };
    bool listed = is_dir(dir) && list_module_files(c, dir, &list, false);
    *files = (const char *const *)list.items;
    *n = list.len;
    return listed;
}

/* Choose one complete module before consulting cached stubs. An unsuccessful
 * local pkg lookup is part of the world too: adding an override must invalidate
 * a run memo, including one discovered only through ghost imports. */
const char *program_import_dir(Compiler *c, const char *root_dir, const char *std_dir,
                               const char *path, const char *const **files, uint32_t *n)
{
    const char *dir;
    *files = NULL;
    *n = 0;
    if (!strcmp(path, ".")) {
        dir = root_dir;
    } else if (!strncmp(path, "std/", 4)) {
        if (!std_dir)
            return NULL;
        dir = path_join(c, std_dir, path + 4);
    } else {
        /* Check manifest dependency roots (`dep <alias> path <dir>` or self package). */
        const char *dep_dir = NULL;
        for (uint32_t i = 0; i < c->ndep_roots; i++) {
            const char *al = c->dep_roots[i].alias;
            size_t alen = strlen(al);
            if (strcmp(path, al) == 0) {
                dep_dir = c->dep_roots[i].dir;
                break;
            }
            if (strncmp(path, al, alen) == 0 && path[alen] == '/') {
                dep_dir = path_join(c, c->dep_roots[i].dir, path + alen + 1);
                break;
            }
        }
        dir = dep_dir ? dep_dir : path_join(c, root_dir, path);
    }
    uint32_t listed = program_module_dir(c, dir, files, n);
    if (c->incr)
        incr_world_dir(c, dir, listed, *files, *n);
    if (!*n && c->lib_root && strcmp(path, ".") != 0 && strncmp(path, "std/", 4) != 0) {
        dir = path_join(c, c->lib_root, path);
        listed = program_module_dir(c, dir, files, n);
        if (c->incr)
            incr_world_dir(c, dir, listed, *files, *n);
    }
    if (!*n && !strncmp(path, "pkg/", 4)) {
        char resolved[4096];
        if (platform_real_path(root_dir, resolved, sizeof resolved)) {
            for (int up = 0; up < 6 && !*n; up++) {
                char *slash = strrchr(resolved, '/');
                if (!slash || slash == resolved)
                    break;
                *slash = 0;
                dir = path_join(c, resolved, path);
                listed = program_module_dir(c, dir, files, n);
                if (c->incr)
                    incr_world_dir(c, dir, listed, *files, *n);
            }
        }
    }
    if (!*n && std_dir && !strncmp(path, "pkg/", 4)) {
        dir = path_join(c, path_join(c, std_dir, "../../pkg"), path + 4);
        listed = program_module_dir(c, dir, files, n);
        if (c->incr)
            incr_world_dir(c, dir, listed, *files, *n);
    }
    if (!*n && !strncmp(path, "pkg/", 4)) {
        const char *bpkg = bundle_pkg_dir(c);
        if (bpkg) {
            dir = path_join(c, bpkg, path + 4);
            listed = program_module_dir(c, dir, files, n);
            if (c->incr)
                incr_world_dir(c, dir, listed, *files, *n);
        }
    }
    return dir;
}

/* lib/std of the repository: $BHOPC_STD, else found by walking up from the
 * executable's directory, else the compiler's embedded bundle. */
const char *program_std_dir(Compiler *c)
{
    const char *env = getenv("BHOPC_STD");
    if (env && *env)
        return env;
    char exe[4096];
    if (platform_executable_path(exe, sizeof exe)) {
        for (int up = 0; up < 6; up++) {
            char *slash = strrchr(exe, '/');
            if (!slash || slash == exe)
                break;
            *slash = 0;
            char *cand = path_join(c, exe, "lib/std");
            if (is_dir(cand))
                return cand;
        }
    }
    return bundle_std_dir(c);
}

/* ---- Iterative strongly connected components ------------------------------- */

/* Tarjan's algorithm with an explicit stack, over a graph in compressed
 * form: the successors of v are edges[start[v] .. start[v + 1]). Sets
 * comp[v] to a component number and returns the number of components. */
static uint32_t scc(Compiler *c, uint32_t n, const uint32_t *start, const uint32_t *edges,
                    uint32_t *comp)
{
    uint32_t *index = arena_alloc(&c->arena, (n + 1) * sizeof *index);
    uint32_t *low = arena_alloc(&c->arena, (n + 1) * sizeof *low);
    bool *on = arena_alloc(&c->arena, n + 1);
    uint32_t *stack = arena_alloc(&c->arena, (n + 1) * sizeof *stack);
    uint32_t *call_v = arena_alloc(&c->arena, (n + 1) * sizeof *call_v);
    uint32_t *call_e = arena_alloc(&c->arena, (n + 1) * sizeof *call_e);
    uint32_t sp = 0, next = 1, ncomp = 0;
    for (uint32_t root = 0; root < n; root++) {
        if (index[root])
            continue;
        uint32_t depth = 0;
        call_v[0] = root;
        call_e[0] = start[root];
        index[root] = low[root] = next++;
        stack[sp++] = root;
        on[root] = true;
        while (true) {
            uint32_t v = call_v[depth];
            if (call_e[depth] < start[v + 1]) {
                uint32_t w = edges[call_e[depth]++];
                if (!index[w]) {
                    index[w] = low[w] = next++;
                    stack[sp++] = w;
                    on[w] = true;
                    depth++;
                    call_v[depth] = w;
                    call_e[depth] = start[w];
                } else if (on[w] && index[w] < low[v]) {
                    low[v] = index[w];
                }
                continue;
            }
            if (low[v] == index[v]) {
                uint32_t w;
                do {
                    w = stack[--sp];
                    on[w] = false;
                    comp[w] = ncomp;
                } while (w != v);
                ncomp++;
            }
            if (depth == 0)
                break;
            depth--;
            uint32_t u = call_v[depth];
            if (low[v] < low[u])
                low[u] = low[v];
        }
    }
    return ncomp;
}

/* Whether v is on a cycle: its component has another member, or v has an
 * edge to itself. */
static bool on_cycle(uint32_t v, const uint32_t *start, const uint32_t *edges,
                     const uint32_t *comp, const uint32_t *comp_size)
{
    if (comp_size[comp[v]] > 1)
        return true;
    for (uint32_t e = start[v]; e < start[v + 1]; e++)
        if (edges[e] == v)
            return true;
    return false;
}

/* ---- Loading ------------------------------------------------------------------- */

/* Lexes, parses and syntax-checks one file. Leaves its tree NULL after a
 * lexical or syntax error. */
static void parse_one(Compiler *c, SourceFile *f, bool dump_ast)
{
    TokenList toks = lex_file(c, f);
    if (c->incr) {
        if (f->generated)
            incr_note_generated(c, f, &toks);
        else
            incr_note_parse(c, f, &toks);
    }
    /* After a lexical error the token stream is unreliable (an unterminated
     * string swallows the rest of its line), so syntax errors found in it
     * would be consequences of the lexical one; only the tokens before it
     * are parsed, for a syntax error there. */
    if (toks.lex_errors) {
        parse_before_lex_error(c, f, &toks);
        return;
    }
    Ast *ast = arena_alloc(&c->arena, sizeof *ast);
    if (!parse_file(c, f, &toks, ast))
        return;
    c->asts.items[f->id] = ast;
    if (dump_ast)
        ast_dump(ast, ast->root, stdout);
    check_syntax(c, ast);
    if (c->prog->semantic_inputs)
        compiler_inputs(c, ast);
}

static Module *new_module(Compiler *c, Sym path, const char *dir)
{
    Program *p = c->prog;
    Module *m = arena_alloc(&c->arena, sizeof *m);
    m->id = p->modules.len;
    m->path = path;
    m->dir = dir;
    vec_push(&c->arena, &p->modules, m);
    if (path)
        u32map_put(&c->arena, &p->module_by_path, path, m->id + 1);
    return m;
}

static bool add_file(Compiler *c, Module *m, const char *path, bool dump_ast)
{
    SourceFile *f = compiler_load_file(c, path);
    if (!f) {
        tool_fail_at("cannot-read", path, 0, 0, 0, 0, "cannot read %s", path);
        return false;
    }
    if (c->incr)
        incr_world_file(c, f->path, f->text, f->len);
    while (c->prog->files.len <= f->id)
        vec_push(&c->arena, &c->prog->files, ((FileInfo){ 0 }));
    c->prog->files.items[f->id].module = m->id;
    vec_push(&c->arena, &m->files, f->id);
    parse_one(c, f, dump_ast);
    return true;
}

/* The text of an import path literal: the spelling without its quotes.
 * Returns NULL for a path with escapes or one that is not a module path. */
static const char *import_path(Compiler *c, const Ast *ast, NodeId lit, size_t *len)
{
    const Node *n = ast_node(ast, lit);
    const char *s = sym_text(&c->names, n->a);
    size_t l = sym_len(&c->names, n->a);
    if (n->flags & NF_RAW || l < 2 || s[0] != '"' || s[l - 1] != '"')
        return NULL;
    s++;
    l -= 2;
    if (l == 0 || s[0] == '/' || s[l - 1] == '/')
        return NULL;
    for (size_t i = 0; i < l; i++) {
        if (s[i] == '\\')
            return NULL;
        if (s[i] == '.' && (i == 0 || s[i - 1] == '/'))
            return NULL;             /* no "." or ".." components */
    }
    *len = l;
    return s;
}

/* The stubs of a module the build cache loads from them (incr.h). */
typedef struct {
    uint32_t n;
    const char **paths;
    char **texts;
    uint32_t *lens;
} Stubs;

static bool read_stubs(Compiler *c, const char *name, Stubs *st)
{
    uint32_t n = incr_stub_files(c, name);
    st->n = n;
    st->paths = arena_alloc(&c->arena, (n + 1) * sizeof *st->paths);
    st->texts = arena_alloc(&c->arena, (n + 1) * sizeof *st->texts);
    st->lens = arena_alloc(&c->arena, (n + 1) * sizeof *st->lens);
    bool ok = n > 0;
    for (uint32_t i = 0; i < n && ok; i++)
        ok = incr_stub_file(c, name, i, &st->paths[i], &st->texts[i], &st->lens[i]);
    return ok;
}

static void add_stubs(Compiler *c, Module *m, const Stubs *st, bool dump_ast)
{
    m->stub = true;
    for (uint32_t i = 0; i < st->n; i++) {
        SourceFile *f = compiler_add_bytes(c, st->paths[i], st->texts[i], st->lens[i]);
        f->stub = true;
        while (c->prog->files.len <= f->id)
            vec_push(&c->arena, &c->prog->files, ((FileInfo){ 0 }));
        c->prog->files.items[f->id].module = m->id;
        vec_push(&c->arena, &m->files, f->id);
        parse_one(c, f, dump_ast);
    }
}

/* Finds or loads the module for `path`; returns its id + 1, or 0 if it
 * does not exist. */
static uint32_t import_module(Compiler *c, const char *path, size_t len, bool dump_ast,
                              bool *io_error)
{
    Program *p = c->prog;
    Sym key = intern(&c->names, path, len);
    uint32_t id;
    if (u32map_get(&p->module_by_path, key, &id))
        return id;
    const char *text = sym_text(&c->names, key);
    const char *const *files;
    uint32_t nfiles;
    const char *dir = program_import_dir(c, p->root_dir, p->std_dir, text, &files, &nfiles);
    if (!dir || !nfiles)
        return 0;
    /* A short and a package-qualified import can select the same library
     * directory. Bind the second spelling before loading any files or stubs. */
    Sym dir_key = 0;
    if (c->lib_root && strncmp(text, "std/", 4)) {
        dir_key = intern(&c->names, dir, strlen(dir));
        if (u32map_get(&p->module_by_dir, dir_key, &id)) {
            u32map_put(&c->arena, &p->module_by_path, key, id);
            return id;
        }
    }
    Module *m = new_module(c, key, dir);
    if (dir_key)
        u32map_put(&c->arena, &p->module_by_dir, dir_key, m->id + 1);
    /* The build cache may load a module from its stubs (incr.h). */
    if (c->incr && incr_load_mode(c, text) == INCR_LOAD_STUB) {
        Stubs st;
        if (read_stubs(c, text, &st)) {
            add_stubs(c, m, &st, dump_ast);
            return m->id + 1;
        }
        incr_load_failed(c, text);
    }
    for (uint32_t i = 0; i < nfiles; i++)
        if (!add_file(c, m, files[i], dump_ast))
            *io_error = true;
    return m->id + 1;
}

/* Binds `name` in file `fid` to module target - 1 (0: a module that could
 * not be loaded, already reported; its uses then check silently). */
static void bind_import(Compiler *c, uint32_t fid, NodeId imp, Sym name, uint32_t target)
{
    FileInfo *fi = &c->prog->files.items[fid];
    if (is_builtin_name(c, name)) {
        diag_at(c, file_ast(c, fid), imp, "duplicate-declaration",
                "an import cannot bind the name `builtin` (4.1)");
        return;
    }
    for (uint32_t j = 0; j < fi->imports.len; j++) {
        if (fi->imports.items[j].name == name) {
            diag_at(c, file_ast(c, fid), imp, "duplicate-declaration",
                    "`%s` is already imported in this file", sym_text(&c->names, name));
            break;
        }
    }
    Import im = { name, target ? target - 1 : 0, imp, target != 0 };
    vec_push(&c->arena, &fi->imports, im);
}

/* Binds the imports of every file of module `m`, loading the modules they
 * name. */
static void load_imports(Compiler *c, Module *m, bool dump_ast, bool *io_error)
{
    for (uint32_t i = 0; i < m->files.len; i++) {
        uint32_t fid = m->files.items[i];
        const Ast *ast = file_ast(c, fid);
        if (!ast)
            continue;
        const Node *root = ast_node(ast, ast->root);
        for (uint32_t k = 0; k < ast_list_len(ast, root->a); k++) {
            NodeId imp = ast_list(ast, root->a)[k];
            const Node *n = ast_node(ast, imp);
            size_t len;
            const char *path = import_path(c, ast, n->a, &len);
            if (!path) {
                /* A path that cannot name a module names none (10.2). */
                diag_at(c, ast, imp, "unknown-module", "not a module path");
                continue;
            }
            Sym name = n->b;
            if (!name) {
                const char *last = path + len;
                while (last > path && last[-1] != '/')
                    last--;
                name = intern(&c->names, last, (size_t)(path + len - last));
            }
            uint32_t target = import_module(c, path, len, dump_ast, io_error);
            if (!target && len >= 4 && !memcmp(path, "std/", 4)) {
                /* The standard library is written as the milestones that
                 * need it arrive (std.md); a missing module is not yet
                 * there, not unknown. */
                not_implemented(c, ast, imp, "this standard library module");
            } else if (!target) {
                diag_at(c, ast, imp, "unknown-module", "no module \"%.*s\" was found",
                        (int)len, path);
            }
            bind_import(c, fid, imp, name, target);
        }
    }
}

/* Reports `import-cycle` on every import whose two modules are in one
 * strongly connected component of the import graph (10.2). */
static void check_import_cycles(Compiler *c)
{
    Program *p = c->prog;
    uint32_t n = p->modules.len;
    uint32_t *start = arena_alloc(&c->arena, (n + 1) * sizeof *start);
    U32Vec edges = { 0 };
    for (uint32_t m = 0; m < n; m++) {
        start[m] = edges.len;
        Module *mod = p->modules.items[m];
        for (uint32_t i = 0; i < mod->files.len; i++) {
            FileInfo *fi = &p->files.items[mod->files.items[i]];
            for (uint32_t j = 0; j < fi->imports.len; j++)
                if (fi->imports.items[j].valid)
                    vec_push(&c->arena, &edges, fi->imports.items[j].target);
        }
    }
    start[n] = edges.len;
    uint32_t *comp = arena_alloc(&c->arena, (n + 1) * sizeof *comp);
    uint32_t ncomp = scc(c, n, start, edges.items, comp);
    uint32_t *size = arena_alloc(&c->arena, (ncomp + 1) * sizeof *size);
    for (uint32_t m = 0; m < n; m++)
        size[comp[m]]++;
    for (uint32_t m = 0; m < n; m++) {
        Module *mod = p->modules.items[m];
        for (uint32_t i = 0; i < mod->files.len; i++) {
            uint32_t fid = mod->files.items[i];
            FileInfo *fi = &p->files.items[fid];
            for (uint32_t j = 0; j < fi->imports.len; j++) {
                Import *im = &fi->imports.items[j];
                if (im->valid && comp[im->target] == comp[m]
                    && (size[comp[m]] > 1 || im->target == m))
                    diag_at(c, file_ast(c, fid), im->node, "import-cycle",
                            "this import is part of an import cycle");
            }
        }
    }
}

/* The predeclared types that are ordinary declarations (8.5). */
static const char prelude_text[] =
    "pub enum Ordering { Less; Equal; Greater; }\n"
    "pub struct Utf8Error: Eq, Format { pub valid_up_to: i64; }\n"
    "pub pure fn Utf8Error.eq(self, o: Utf8Error) bool { return self.valid_up_to == o.valid_up_to; }\n"
    "pub fn Utf8Error.format(self, f: mut Formatter) {\n"
    "    f.write(\"Utf8Error{ valid_up_to = \");\n"
    "    f.print(\"{}\", self.valid_up_to);\n"
    "    f.write(\" }\");\n"
    "}\n"
    "pub struct AllocError: Eq, Format {}\n"
    "pub pure fn AllocError.eq(self, o: AllocError) bool { return true; }\n"
    "pub fn AllocError.format(self, f: mut Formatter) { f.write(\"AllocError{}\"); }\n"
    "pub enum ParseError: Eq, Format { Empty; Invalid { at: i64; } Overflow; }\n"
    "pub pure fn ParseError.eq(self, o: ParseError) bool {\n"
    "    match (self) {\n"
    "        Empty => return o is .Empty,\n"
    "        Overflow => return o is .Overflow,\n"
    "        Invalid(p) => {\n"
    "            if let (Invalid(q) = o) { return p.at == q.at; }\n"
    "            return false;\n"
    "        },\n"
    "    }\n"
    "}\n"
    "pub fn ParseError.format(self, f: mut Formatter) {\n"
    "    match (self) {\n"
    "        Empty => f.write(\"Empty\"),\n"
    "        Overflow => f.write(\"Overflow\"),\n"
    "        Invalid(p) => {\n"
    "            f.write(\"Invalid{ at = \");\n"
    "            f.print(\"{}\", p.at);\n"
    "            f.write(\" }\");\n"
    "        },\n"
    "    }\n"
    "}\n";

bool program_load(Compiler *c, const char *path, bool as_program, bool follow_imports,
                  bool dump_ast)
{
#ifdef _WIN32
    if (strchr(path, '\\')) {
        char *normalized = arena_strndup(&c->arena, path, strlen(path));
        for (char *p = normalized; *p; p++)
            if (*p == '\\')
                *p = '/';
        path = normalized;
    }
#endif
    Program *p = arena_alloc(&c->arena, sizeof *p);
    c->prog = p;
    p->semantic_inputs = follow_imports;
    vec_push(&c->arena, &p->decls, ((Decl){ 0 }));
    p->std_dir = program_std_dir(c);

    PlatformFileKind kind = platform_file_kind(path);
    if (kind == PLATFORM_MISSING) {
        tool_fail_at("cannot-read", path, 0, 0, 0, 0, "cannot find %s", path);
        return false;
    }
    bool io_error = false;
    Module *root;
    if (kind == PLATFORM_DIRECTORY) {
        PathList files = { 0 };
        if (!list_module_files(c, path, &files, c->test_mode)) {
            tool_fail_at("cannot-read", path, 0, 0, 0, 0, "cannot read directory %s", path);
            return false;
        }
        if (c->incr)
            incr_world_dir(c, path, 1, (const char *const *)files.items, files.len);
        p->root_dir = path;
        root = new_module(c, 0, path);
        root->is_root = true;
        p->root_main_file = UINT32_MAX;
        /* The build cache may leave the root unloaded (incr.h): a module
         * without files then stands in for it. It may also load the root
         * from its stubs, to make an instance of a type it declares. */
        uint8_t mode = c->incr && follow_imports ? incr_load_mode(c, ".") : INCR_LOAD_FULL;
        bool skip = mode == INCR_LOAD_NONE;
        if (mode == INCR_LOAD_STUB) {
            Stubs st;
            if (read_stubs(c, ".", &st)) {
                add_stubs(c, root, &st, dump_ast);
                skip = true;
            } else {
                incr_load_failed(c, ".");
            }
        }
        if (skip) {
            as_program = incr_is_program(c);
            root->stub = true;
        }
        for (uint32_t i = 0; i < files.len && !skip; i++) {
            uint32_t id = c->files.len;
            if (!add_file(c, root, files.items[i], dump_ast))
                return false;
            const char *base = strrchr(files.items[i], '/');
            if (strcmp(base ? base + 1 : files.items[i], "main.bhop") == 0)
                p->root_main_file = id;
        }
        p->is_program = !c->lib_mode && (as_program || p->root_main_file != UINT32_MAX);
        if (p->root_main_file == UINT32_MAX)
            p->root_main_file = root->files.len ? root->files.items[0] : UINT32_MAX;
    } else {
        const char *slash = strrchr(path, '/');
        p->root_dir = slash ? arena_strndup(&c->arena, path, (size_t)(slash - path) + 1) : ".";
        root = new_module(c, 0, p->root_dir);
        root->is_root = true;
        p->root_main_file = c->files.len;
        if (!add_file(c, root, path, dump_ast))
            return false;
        p->is_program = !c->lib_mode && as_program;
    }

    if (c->test_harness) {
        SourceFile *tf = compiler_add_text(c, "<test_harness>", c->test_harness);
        tf->generated = true;
        while (p->files.len <= tf->id)
            vec_push(&c->arena, &p->files, ((FileInfo){ 0 }));
        p->files.items[tf->id].module = root->id;
        vec_push(&c->arena, &root->files, tf->id);
        parse_one(c, tf, dump_ast);
        p->is_program = true;
    }

    if (!follow_imports)
        return true;
    /* std/fmt is part of every program, so that `f.spec()` has its type
     * without the import (std.md 5.3); its names stay unbound until
     * imported. */
    p->std_fmt = import_module(c, "std/fmt", 7, dump_ast, &io_error);
    /* std/prelude holds the prelude's containers, `List`, `Map` and
     * `StringBuilder` (std.md 3), written in BunnyHopper: the universe holds
     * their names (program_collect). */
    p->std_prelude = import_module(c, "std/prelude", 11, dump_ast, &io_error);
    /* std/encoding is part of every program: `Encoder`, `Decoder`,
     * `EncodeError` and `DecodeError` are predeclared with `Encode` and
     * `Decode` (8.5), and the universe holds their names. */
    import_module(c, "std/encoding", 12, dump_ast, &io_error);
    for (uint32_t i = 0; i < c->nextra_modules; i++)
        import_module(c, c->extra_modules[i], strlen(c->extra_modules[i]), dump_ast, &io_error);
    /* Breadth first: modules are appended as they are first imported.
     * The build cache may load modules no loaded module imports, whose
     * declarations it checks (incr.h). */
    for (uint32_t m = 0;;) {
        for (; m < p->modules.len; m++)
            load_imports(c, p->modules.items[m], dump_ast, &io_error);
        const char **more = NULL;
        uint32_t nmore = c->incr ? incr_pending_loads(c, &more) : 0;
        if (!nmore)
            break;
        for (uint32_t i = 0; i < nmore; i++)
            import_module(c, more[i], strlen(more[i]), dump_ast, &io_error);
    }
    if (io_error)
        return false;
    check_import_cycles(c);
    /* The predeclared declarations written in BunnyHopper (8.5): a module of
     * their own, whose names the universe holds (program_collect). */
    Module *pre = new_module(c, 0, "<builtin>");
    p->prelude = pre->id + 1;
    SourceFile *f = compiler_add_text(c, "<builtin>", prelude_text);
    while (p->files.len <= f->id)
        vec_push(&c->arena, &p->files, ((FileInfo){ 0 }));
    p->files.items[f->id].module = pre->id;
    vec_push(&c->arena, &pre->files, f->id);
    parse_one(c, f, false);
    return true;
}

/* ---- Collecting declarations ----------------------------------------------- */

static DeclId new_decl(Compiler *c, DeclKind kind, Sym name, ModuleId m, uint32_t file,
                       NodeId item, NodeId node)
{
    const Ast *ast = file_ast(c, file);
    Decl d = { 0 };
    d.kind = kind;
    d.name = name;
    d.module = m;
    d.file = file;
    d.item = item;
    d.node = node;
    d.pub = (ast_node(ast, item)->flags & NF_PUB) != 0;
    vec_push(&c->arena, &c->prog->decls, d);
    return c->prog->decls.len - 1;
}

/* ---- Attributes (4.7) ---------------------------------------------------------- */

/* The declarations an attribute applies to. */
typedef enum AttrTarget {
    AT_FN, AT_STRUCT, AT_UNION, AT_ENUM, AT_INTERFACE, AT_TYPE, AT_BINDING, AT_FIELD,
    AT_PAYLOAD_FIELD, AT_VARIANT,
} AttrTarget;

#define ATB(t) (1u << (t))
#define AT_ANY 0xFFFFu

static const struct { const char *name; uint32_t targets; } attr_table[] = {
    { "export", ATB(AT_FN) },
    { "exposed", ATB(AT_STRUCT) | ATB(AT_ENUM) },
    { "packed", ATB(AT_STRUCT) },
    { "align", ATB(AT_STRUCT) | ATB(AT_FIELD) | ATB(AT_PAYLOAD_FIELD) | ATB(AT_BINDING) },
    { "inline", ATB(AT_FN) },
    { "noinline", ATB(AT_FN) },
    { "optimize", ATB(AT_FN) },
    { "expect_codegen", ATB(AT_FN) },
    { "deprecated", AT_ANY },
    { "suggest_for", AT_ANY },
    { "extensible", ATB(AT_ENUM) },
    { "key", ATB(AT_FIELD) | ATB(AT_PAYLOAD_FIELD) | ATB(AT_VARIANT) },
    { "alias", ATB(AT_FIELD) | ATB(AT_PAYLOAD_FIELD) | ATB(AT_VARIANT) },
    { "positional", ATB(AT_FIELD) | ATB(AT_PAYLOAD_FIELD) },
    { "skip", ATB(AT_FIELD) | ATB(AT_PAYLOAD_FIELD) },
    { "tag", ATB(AT_ENUM) },
    { "bytes", ATB(AT_FIELD) | ATB(AT_PAYLOAD_FIELD) },
    { "proof", ATB(AT_FN) },
    { "track_caller", ATB(AT_FN) },
    { "workgroup", ATB(AT_FN) },
    { "subgroup", ATB(AT_FN) },
    { "workgroup_size", ATB(AT_FN) },
    { "target_feature", ATB(AT_FN) },
    { "device", ATB(AT_FN) },
};

static int cpu_feature_bit(const char *name)
{
    if (!strcmp(name, "Sse42")) return 0;
    if (!strcmp(name, "Avx")) return 1;
    if (!strcmp(name, "Avx2")) return 2;
    if (!strcmp(name, "Fma")) return 3;
    if (!strcmp(name, "Bmi1")) return 4;
    if (!strcmp(name, "Bmi2")) return 5;
    if (!strcmp(name, "Aes")) return 6;
    if (!strcmp(name, "X86Sha")) return 7;
    if (!strcmp(name, "Avx512f")) return 8;
    if (!strcmp(name, "Neon")) return 16;
    if (!strcmp(name, "ArmAes")) return 17;
    if (!strcmp(name, "ArmSha256")) return 18;
    if (!strcmp(name, "ArmSha512")) return 19;
    if (!strcmp(name, "ArmSha3")) return 20;
    if (!strcmp(name, "ArmCrc32")) return 21;
    if (!strcmp(name, "ArmDotProd")) return 22;
    if (!strcmp(name, "ArmI8mm")) return 23;
    if (!strcmp(name, "ArmSve")) return 24;
    return -1;
}

/* The index of a single-name attribute in attr_table, or -1. */
static int attr_index(Compiler *c, const Ast *ast, NodeId attr)
{
    const Node *a = ast_node(ast, attr);
    if (ast_list_len(ast, a->a) != 1)
        return -1;
    const char *name = sym_text(&c->names, ast_list(ast, a->a)[0]);
    for (size_t i = 0; i < sizeof attr_table / sizeof attr_table[0]; i++)
        if (strcmp(attr_table[i].name, name) == 0)
            return (int)i;
    return -1;
}

bool is_attribute(Compiler *c, const Ast *ast, NodeId attr)
{
    return attr_index(c, ast, attr) >= 0;
}

/* Whether `lit`, the argument of `@export`, is a plain string literal
 * whose text is a C identifier (13.5); if so and sym is not NULL, *sym
 * is that text. */
static bool export_symbol_text(Compiler *c, const Ast *ast, NodeId lit, Sym *sym)
{
    const Node *n = ast_node(ast, lit);
    if (n->kind != N_STRING_LIT || n->op != SK_PLAIN || (n->flags & NF_RAW))
        return false;
    const char *s = sym_text(&c->names, n->a);
    size_t l = sym_len(&c->names, n->a);
    if (l < 3 || s[0] != '"' || s[l - 1] != '"' || (s[1] >= '0' && s[1] <= '9'))
        return false;
    for (size_t i = 1; i + 1 < l; i++)
        if (!(s[i] == '_' || (s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z')
              || (s[i] >= '0' && s[i] <= '9')))
            return false;
    if (sym)
        *sym = intern(&c->names, s + 1, l - 2);
    return true;
}

/* Records the symbol of `@export` function d (Program.export_names). */
static void note_export(Compiler *c, const Ast *ast, DeclId d)
{
    const Node *it = ast_node(ast, decl_get(c, d)->item);
    for (uint32_t i = 0; i < ast_list_len(ast, it->a); i++) {
        NodeId an = ast_list(ast, it->a)[i];
        const Node *a = ast_node(ast, an);
        Sym sym;
        if (attr_index(c, ast, an) >= 0 && strcmp(sym_text(&c->names, ast_list(ast, a->a)[0]), "export") == 0
            && (a->flags & NF_HAS_ARGS) && ast_list_len(ast, a->b) == 1
            && export_symbol_text(c, ast, ast_list(ast, a->b)[0], &sym)) {
            u32map_put(&c->arena, &c->prog->export_names, d, sym);
            return;
        }
    }
}

/* Checks the attributes of `item`, a declaration of kind `target`:
 * unknown, misplaced and duplicate attributes, and the arguments of
 * `@deprecated` and `@align` except the value of `@align`'s, which
 * program_resolve evaluates (its argument is returned in *align_expr).
 * Returns the DA_* flags. */
static uint16_t check_attributes_ex(Compiler *c, const Ast *ast, NodeId item, AttrTarget target,
                                    NodeId *align_expr, uint64_t *target_features_out)
{
    const Node *it = ast_node(ast, item);
    uint32_t na = ast_list_len(ast, it->a);
    const uint32_t *attrs = ast_list(ast, it->a);
    uint16_t flags = 0;
    uint32_t seen = 0;
    if (align_expr)
        *align_expr = 0;
    if (target_features_out)
        *target_features_out = 0;
    for (uint32_t i = 0; i < na; i++) {
        NodeId an = attrs[i];
        const Node *a = ast_node(ast, an);
        int idx = attr_index(c, ast, an);
        const char *name = sym_text(&c->names, ast_list(ast, a->a)[0]);
        if (idx < 0) {
            /* On a function, a decorator (4.8; program_decorate). */
            if (target != AT_FN)
                diag_at(c, ast, an, "unknown-attribute", "`@%s` is not an attribute", name);
            continue;
        }
        if (seen & (1u << idx)) {
            diag_at(c, ast, an, "duplicate-attribute", "`@%s` appears twice", name);
            continue;
        }
        seen |= 1u << idx;
        bool pub = (it->flags & NF_PUB) != 0;
        if (!(attr_table[idx].targets & ATB(target)) || (strcmp(name, "extensible") == 0 && !pub)) {
            diag_at(c, ast, an, "misplaced-attribute", "`@%s` does not apply to this declaration%s", name,
                    strcmp(name, "extensible") == 0 && target == AT_ENUM ? " (the enum is not `pub`)" : "");
            continue;
        }
        uint32_t nargs = (a->flags & NF_HAS_ARGS) ? ast_list_len(ast, a->b) : 0;
        const uint32_t *args = ast_list(ast, a->b);
        if (strcmp(name, "deprecated") == 0) {
            bool ok = nargs == 0 || (nargs == 1 && ast_node(ast, args[0])->kind == N_STRING_LIT
                                     && ast_node(ast, args[0])->op == SK_PLAIN);
            if (!ok)
                diag_at(c, ast, an, "invalid-attribute-argument",
                        "`@deprecated` takes no argument or one string literal");
            flags |= DA_DEPRECATED;
        } else if (strcmp(name, "suggest_for") == 0) {
            if (nargs == 0) {
                diag_at(c, ast, an, "invalid-attribute-argument",
                        "`@suggest_for` requires at least one non-empty string literal");
            } else {
                for (uint32_t j = 0; j < nargs; j++) {
                    const Node *arg = ast_node(ast, args[j]);
                    if (arg->kind != N_STRING_LIT || arg->op != SK_PLAIN) {
                        diag_at(c, ast, args[j], "invalid-attribute-argument",
                                "`@suggest_for` arguments must be non-empty string literals");
                    }
                }
            }
        } else if (strcmp(name, "align") == 0) {
            if (nargs != 1 || ast_node(ast, args[0])->kind == N_MUT_ARG) {
                diag_at(c, ast, an, "invalid-attribute-argument", "`@align` takes one argument");
                continue;
            }
            if (align_expr)
                *align_expr = args[0];
        } else if (strcmp(name, "export") == 0) {
            if (nargs != 1 || !export_symbol_text(c, ast, args[0], NULL)) {
                diag_at(c, ast, an, "invalid-attribute-argument",
                        "`@export` takes one string literal, the symbol: a C identifier");
                continue;
            }
            flags |= DA_EXPORT;
        } else if (strcmp(name, "exposed") == 0) {
            if (nargs)
                diag_at(c, ast, an, "invalid-attribute-argument", "`@exposed` takes no arguments");
            flags |= DA_EXPOSED;
        } else if (strcmp(name, "packed") == 0) {
            flags |= DA_PACKED;
        } else if (strcmp(name, "inline") == 0) {
            if (nargs > 1 || (nargs == 1 && (ast_node(ast, args[0])->kind != N_NAME
                    || strcmp(sym_text(&c->names, ast_node(ast, args[0])->a), "always") != 0)))
                diag_at(c, ast, an, "invalid-attribute-argument", "`@inline` accepts no arguments or `(always)`");
            else if (nargs == 1)
                flags |= DA_INLINE_ALWAYS;
            flags |= DA_INLINE;
        } else if (!strcmp(name, "optimize") || !strcmp(name, "expect_codegen")) {
            /* Stage 0 validates the syntax; native codegen policy is stage 1+. */
            static const char *const steer[] = { "prefer_branches", "prefer_selects", "no_unroll", "no_vectorize", "specialize", NULL };
            static const char *const expect[] = { "strict", "no_spills", "no_calls", "no_bounds_checks",
                                                  "no_branches", "has_select", NULL };
            bool opt = !strcmp(name, "optimize");
            const char *const *options = opt ? steer : expect;
            uint32_t mask = 0;
            for (uint32_t j = 0; j < nargs; ++j) {
                const Node *arg = ast_node(ast, args[j]);
                unsigned k = 0;
                bool valid = false;
                if (arg->kind == N_NAMED_INIT) {
                    const char *key = sym_text(&c->names, arg->a);
                    const Node *value = ast_node(ast, arg->b);
                    if (value->kind == N_INT_LIT && !(value->flags & NF_BYTE)) {
                        const char *text = sym_text(&c->names, value->a);
                        unsigned __int128 n;
                        if (parse_int_literal(text, strlen(text), false, &n) && n <= UINT32_MAX) {
                            /* Share mask positions with no_unroll, no_spills and no_bounds_checks. */
                            if (opt && !strcmp(key, "unroll") && (n == 2 || n == 4 || n == 8)) k = 2;
                            if (!opt && !strcmp(key, "max_spills")) k = 1;
                            if (!opt && !strcmp(key, "max_bounds_checks")) k = 3;
                            if (!opt && !strcmp(key, "max_stack")) k = 6;
                            if (!opt && !strcmp(key, "max_code_size")) k = 7;
                            valid = k != 0;
                        }
                    }
                } else if (arg->kind == N_NAME) {
                    const char *word = sym_text(&c->names, arg->a);
                    while (options[k] && strcmp(options[k], word)) ++k;
                    valid = options[k] != NULL;
                }
                if (!valid || (mask & (1u << k)))
                    diag_at(c, ast, args[j], "invalid-attribute-argument", "invalid or duplicate option for @%s", name);
                if (valid) mask |= 1u << k;
            }
            if (!nargs || (opt ? (mask & 3) == 3 : (nargs == 1 && mask == 1)))
                diag_at(c, ast, an, "invalid-attribute-argument", "missing or conflicting options for @%s", name);
        } else if (strcmp(name, "noinline") == 0) {
            flags |= DA_NOINLINE;
        } else if (strcmp(name, "track_caller") == 0) {
            /* A panic in the body is reported at the call (4.7). */
            flags |= DA_TRACK_CALLER;
        } else if (!strcmp(name, "workgroup") || !strcmp(name, "subgroup")) {
            if ((ast_node(ast, it->b)->flags & (NF_KERNEL | NF_EXTERN)) != (NF_KERNEL | NF_EXTERN))
                diag_at(c, ast, an, "misplaced-attribute", "collective participation requires an extern kernel fn");
            else if (nargs || (flags & (DA_KERNEL_WG | DA_KERNEL_SG)))
                diag_at(c, ast, an, "invalid-attribute-argument", "use one argument-free participation attribute");
            else
                flags |= !strcmp(name, "workgroup") ? DA_KERNEL_WG : DA_KERNEL_SG;
        } else if (strcmp(name, "workgroup_size") == 0) {
            if ((ast_node(ast, it->b)->flags & NF_KERNEL) == 0) {
                diag_at(c, ast, an, "misplaced-attribute",
                        "`@workgroup_size` applies only to `kernel fn` declarations");
                continue;
            }
            if ((nargs != 1 && nargs != 2) || ast_node(ast, args[0])->kind == N_MUT_ARG
                || (nargs == 2 && ast_node(ast, args[1])->kind == N_MUT_ARG)) {
                diag_at(c, ast, an, "invalid-attribute-argument",
                        "`@workgroup_size` takes 1 or 2 integer constant arguments: `(max_threads)` or `(max_threads, min_blocks)`");
                continue;
            }
        } else if (strcmp(name, "extensible") == 0) {
            flags |= DA_EXTENSIBLE;
        } else if (strcmp(name, "target_feature") == 0) {
            if (nargs == 0) {
                diag_at(c, ast, an, "invalid-attribute-argument",
                        "`@target_feature` requires at least one CpuFeature variant");
            } else {
                uint64_t mask = 0;
                for (uint32_t j = 0; j < nargs; j++) {
                    const Node *arg = ast_node(ast, args[j]);
                    if (arg->kind != N_DOT_NAME) {
                        diag_at(c, ast, args[j], "invalid-attribute-argument",
                                "`@target_feature` arguments must be CpuFeature variants (e.g. `.Avx2`)");
                        continue;
                    }
                    int bit = cpu_feature_bit(sym_text(&c->names, arg->a));
                    if (bit < 0)
                        diag_at(c, ast, args[j], "invalid-attribute-argument",
                                "unknown CPU feature in `@target_feature`");
                    else
                        mask |= (uint64_t)1 << (uint64_t)bit;
                }
                if (target_features_out)
                    *target_features_out |= mask;
            }
        } else if (strcmp(name, "device") == 0) {
            const Node *fn = ast_node(ast, it->b);
            FnRecord fr = ast_fn_record(ast, it->b);
            bool ok_k = (fn->flags & NF_KERNEL) != 0 && (fn->flags & (NF_KERNEL_POLY | NF_EXTERN)) == 0
                        && ast_list_len(ast, fr.generics) == 0 && ast_list_len(ast, fr.receiver_generics) == 0;
            if (!ok_k) {
                diag_at(c, ast, an, "misplaced-attribute",
                        "`@device` applies only to non-generic `kernel fn` declarations");
                continue;
            }
            for (uint32_t j = 0; j < nargs; j++) {
                const Node *arg = ast_node(ast, args[j]);
                const char *tn = arg->kind == N_NAME ? sym_text(&c->names, arg->a) : "";
                if (strcmp(tn, "metal") != 0 && strcmp(tn, "ptx") != 0
                    && strcmp(tn, "d3d12") != 0 && strcmp(tn, "ane") != 0 && strcmp(tn, "vulkan") != 0) {
                    diag_at(c, ast, args[j], "invalid-attribute-argument",
                            "unknown device target in `@device` (expected `metal`, `ptx`, `d3d12`, `ane`, or `vulkan`)");
                }
            }
        }
    }
    if ((flags & DA_INLINE_ALWAYS) && (flags & (DA_NOINLINE | DA_TRACK_CALLER))) {
        diag_at(c, ast, item, "invalid-attribute-argument",
                "`@inline(always)` cannot be combined with `@noinline` or `@track_caller`");
    }
    return flags;
}

static uint16_t check_attributes(Compiler *c, const Ast *ast, NodeId item, AttrTarget target,
                                 NodeId *align_expr)
{
    return check_attributes_ex(c, ast, item, target, align_expr, NULL);
}

/* The value of an `@align` argument: a usize constant that is a power of
 * two (4.7). 0 after an error. */
static uint32_t eval_align(Compiler *c, uint32_t file, NodeId expr)
{
    if (!expr)
        return 0;
    uint64_t v;
    if (!check_array_length(c, file, expr, "invalid-attribute-argument", &v))
        return 0;
    const Ast *ast = file_ast(c, file);
    if (v == 0 || (v & (v - 1)) != 0) {
        diag_at(c, ast, expr, "invalid-attribute-argument",
                "the alignment %llu is not a power of two", (unsigned long long)v);
        return 0;
    }
    if (v > ((uint64_t)1 << 28)) {
        /* GCC and Clang accept at most 2^28 (DESIGN.md 3.4). */
        not_implemented(c, ast, expr, "an alignment above 2^28");
        return 0;
    }
    return (uint32_t)v;
}

static void warn_deprecated(Compiler *c, Span s, uint32_t file, NodeId item_node, Sym name);

void note_use(Compiler *c, const Ast *ast, NodeId node, DeclId d)
{
    Decl *dp = decl_get(c, d);
    if (!(dp->attrs & DA_DEPRECATED))
        return;
    Span s = ast_span(ast, node);
    Span own = ast_span(file_ast(c, dp->file), dp->item);
    if (s.file == own.file && s.start >= own.start && s.start < own.end)
        return;
    /* A method `fn T.m` is part of T's declaration (4.7). */
    for (uint32_t i = 0; i < dp->methods.cap; i++) {
        if (!dp->methods.keys[i])
            continue;
        Decl *mp = decl_get(c, dp->methods.vals[i]);
        Span ms = ast_span(file_ast(c, mp->file), mp->item);
        if (s.file == ms.file && s.start >= ms.start && s.start < ms.end)
            return;
    }
    warn_deprecated(c, s, dp->file, dp->item, dp->name);
}

/* Warns `deprecated` at use s of the declaration whose ITEM is `item` in
 * file `file`, once per use node (a use is resolved again in each
 * instance of a generic body). */
static void warn_deprecated(Compiler *c, Span s, uint32_t file, NodeId item_node, Sym name)
{
    Program *p = c->prog;
    uint32_t fi;
    if (!u32map_get(&p->deprecated_files, s.file + 1, &fi)) {
        vec_push(&c->arena, &p->deprecated_uses, ((U32Map){ 0 }));
        fi = p->deprecated_uses.len;
        u32map_put(&c->arena, &p->deprecated_files, s.file + 1, fi);
    }
    if (!u32map_put(&c->arena, &p->deprecated_uses.items[fi - 1], s.start + 1, 1))
        return;
    const Ast *dast = file_ast(c, file);
    const Node *item = ast_node(dast, item_node);
    const char *msg = "";
    for (uint32_t i = 0; i < ast_list_len(dast, item->a); i++) {
        NodeId an = ast_list(dast, item->a)[i];
        const Node *a = ast_node(dast, an);
        if (attr_index(c, dast, an) >= 0
            && strcmp(sym_text(&c->names, ast_list(dast, a->a)[0]), "deprecated") == 0
            && (a->flags & NF_HAS_ARGS) && ast_list_len(dast, a->b) == 1
            && ast_node(dast, ast_list(dast, a->b)[0])->kind == N_STRING_LIT) {
            Sym t = decode_string_literal(c, ast_node(dast, ast_list(dast, a->b)[0])->a);
            msg = sym_text(&c->names, t);
        }
    }
    diag_report(c, SEV_WARNING, "deprecated", s.file, s.start,
                span_head_end(c, s.file, s.start, s.end), s.line, s.col, "`%s` is deprecated%s%s",
                sym_text(&c->names, name), *msg ? ": " : "", msg);
}

void note_member_use(Compiler *c, const Ast *ast, NodeId node, bool deprecated, uint32_t file, NodeId item,
                     Sym name)
{
    if (!deprecated)
        return;
    Span s = ast_span(ast, node);
    Span own = ast_span(file_ast(c, file), item);
    if (s.file == own.file && s.start >= own.start && s.start < own.end)
        return;
    warn_deprecated(c, s, file, item, name);
}

/* Fields of a struct, union or enum payload, appended to Program.fields. */
static void collect_fields(Compiler *c, const Ast *ast, ListId items, U32Map *members,
                           uint32_t *first, uint32_t *count, AttrTarget target)
{
    Program *p = c->prog;
    *first = p->fields.len;
    *count = 0;
    for (uint32_t i = 0; i < ast_list_len(ast, items); i++) {
        NodeId item = ast_list(ast, items)[i];
        const Node *it = ast_node(ast, item);
        NodeId fnode = it->b;
        const Node *f = ast_node(ast, fnode);
        /* Payload fields take no `pub`: they are visible wherever their
         * enum is (4.5). */
        bool pub = target == AT_PAYLOAD_FIELD || (it->flags & NF_PUB) != 0;
        Field fl = { f->a, TY_NONE, pub, item, fnode, f->c, 0, 0, 0, false, false };
        fl.deprecated = (check_attributes(c, ast, item, target, &fl.align_expr) & DA_DEPRECATED) != 0;
        if (members) {
            uint32_t prev;
            if (u32map_get(members, f->a, &prev))
                diag_at(c, ast, fnode, "duplicate-declaration", "field `%s` is declared twice",
                        sym_text(&c->names, f->a));
            else
                u32map_put(&c->arena, members, f->a, *count + 1);
        }
        vec_push(&c->arena, &p->fields, fl);
        (*count)++;
    }
}

static bool reserved_name(Compiler *c, const Ast *ast, NodeId node, Sym name);

/* Declares the names of BIND_TUPLE `pat`, at element path[0..depth) of the
 * hidden decl `whole`. */
static void collect_tuple_names(Compiler *c, Module *m, uint32_t file, NodeId item, NodeId pat,
                                DeclId whole, uint16_t attrs, uint32_t *path, uint32_t depth)
{
    const Ast *ast = file_ast(c, file);
    const Node *n = ast_node(ast, pat);
    if (depth > 64) {
        diag_at(c, ast, pat, "nesting-too-deep", "the tuple binding is nested too deeply");
        return;
    }
    for (uint32_t i = 0; i < ast_list_len(ast, n->a); i++) {
        NodeId e = ast_list(ast, n->a)[i];
        const Node *en = ast_node(ast, e);
        path[depth] = i;
        if (en->kind == N_BIND_TUPLE) {
            collect_tuple_names(c, m, file, item, e, whole, attrs, path, depth + 1);
            continue;
        }
        Sym name = en->a;
        if (sym_len(&c->names, name) == 1 && sym_text(&c->names, name)[0] == '_')
            continue;
        uint32_t prev;
        if (u32map_get(&m->names, name, &prev)) {
            diag_at(c, ast, e, "duplicate-declaration", "`%s` is already declared in this module",
                    sym_text(&c->names, name));
            continue;
        }
        if (reserved_name(c, ast, e, name))
            continue;
        DeclId d = new_decl(c, DK_LET, name, m->id, file, item, ast_node(ast, item)->b);
        u32map_put(&c->arena, &m->names, name, d);
        uint32_t *pc = arena_alloc(&c->arena, (depth + 1) * sizeof *pc);
        memcpy(pc, path, (depth + 1) * sizeof *pc);
        Decl *dp = decl_get(c, d);
        dp->attrs = attrs;
        dp->whole = whole;
        dp->path = pc;
        dp->path_len = depth + 1;
    }
}

/* `let (a, (b, _)): T = init;` at module level: one hidden, unnamed LET of
 * the whole tuple, and a LET per name that projects it. */
static void collect_tuple_let(Compiler *c, Module *m, uint32_t file, NodeId item)
{
    const Ast *ast = file_ast(c, file);
    NodeId node = ast_node(ast, item)->b;
    NodeId align_expr;
    uint16_t attrs = check_attributes(c, ast, item, AT_BINDING, &align_expr);
    DeclId whole = new_decl(c, DK_LET, 0, m->id, file, item, node);
    uint32_t path[66];
    collect_tuple_names(c, m, file, item, ast_node(ast, node)->a, whole, attrs, path, 0);
}

static void universe_init(Compiler *c);
static NameRef unpack(uint32_t v);

/* Whether `name` is a built-in type name, which no declaration may take
 * (4.1): a primitive type, `str`, `cstr`, `vec`, `mat`, `complex`, or a
 * vector, matrix or complex alias. The predeclared `Error` and `Formatter` may be hidden. */
/* The C scalar types and `c_void` of 13.2 for the target, which is the
 * host: predeclared, and re-exported by every C import. */
const CScalarName *c_scalar_names(uint32_t *n)
{
    _Static_assert(sizeof(short) == 2 && sizeof(int) == 4 && sizeof(long long) == 8,
                   "C types: bhopc assumes 16-bit short, 32-bit int and 64-bit long long");
    _Static_assert(sizeof(long) == 4 || sizeof(long) == 8, "C types: unexpected long");
    static const CScalarName names[] = {
        { "c_schar", TY_I8 }, { "c_uchar", TY_U8 }, { "c_short", TY_I16 },
        { "c_ushort", TY_U16 }, { "c_int", TY_I32 }, { "c_uint", TY_U32 },
        { "c_longlong", TY_I64 }, { "c_ulonglong", TY_U64 }, { "c_size_t", TY_USIZE },
        { "c_ssize_t", TY_ISIZE }, { "c_float", TY_F32 }, { "c_double", TY_F64 },
        { "c_char", CHAR_MIN < 0 ? TY_I8 : TY_U8 }, { "c_void", TY_CVOID },
        { "c_long", sizeof(long) == 8 ? TY_I64 : TY_I32 }, { "c_ulong", sizeof(long) == 8 ? TY_U64 : TY_U32 },
    };
    *n = sizeof names / sizeof names[0];
    return names;
}

/* Whether name is one of c_scalar_names: a predeclared type a module may
 * hide (4.1), unlike the built-in types. */
static bool is_c_scalar_name(Compiler *c, Sym name)
{
    const char *t = sym_text(&c->names, name);
    if (strncmp(t, "c_", 2) != 0)
        return false;
    uint32_t n;
    const CScalarName *cs = c_scalar_names(&n);
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(cs[i].name, t))
            return true;
    return false;
}

static bool builtin_type_name(Compiler *c, Sym name)
{
    if (!c->prog->universe.cap)
        universe_init(c);
    uint32_t v;
    if (!u32map_get(&c->prog->universe, name, &v))
        return false;
    NameRef r = unpack(v);
    if (r.kind == NK_TYPE)
        return r.id != TY_ANYERROR && r.id != TY_FORMATTER && !is_c_scalar_name(c, name);
    return r.kind == NK_BUILTIN && (r.id == BI_VEC || r.id == BI_MAT || r.id == BI_TILE || r.id == BI_COMPLEX);
}

/* Reports a module-level declaration that takes the name of a built-in
 * type or `builtin` (4.1). */
static bool reserved_name(Compiler *c, const Ast *ast, NodeId node, Sym name)
{
    if (is_builtin_name(c, name)) {
        diag_at(c, ast, node, "duplicate-declaration", "nothing can be declared with the name `builtin` (4.1)");
        return true;
    }
    if (builtin_type_name(c, name)) {
        diag_at(c, ast, node, "duplicate-declaration", "`%s` is the name of a built-in type",
                sym_text(&c->names, name));
        return true;
    }
    return false;
}

static bool declares_primary(Compiler *c, DeclId d)
{
    const Decl *dp = decl_get(c, d);
    const Ast *ast = file_ast(c, dp->file);
    FnRecord r = ast_fn_record(ast, dp->node);
    return !r.specialization && (r.generics || r.receiver_generics);
}

static void bind_function(Compiler *c, U32Map *names, Sym name, DeclId d, DeclId prev)
{
    if (!prev || (declares_primary(c, d) && !declares_primary(c, prev))) {
        decl_get(c, d)->same_name_next = prev;
        for (DeclId e = prev; e; e = decl_get(c, e)->same_name_next)
            decl_get(c, e)->specialization_of = d;
        u32map_put(&c->arena, names, name, d);
    } else {
        decl_get(c, d)->specialization_of = prev;
        decl_get(c, d)->same_name_next = decl_get(c, prev)->same_name_next;
        decl_get(c, prev)->same_name_next = d;
    }
}

static void collect_item(Compiler *c, Module *m, uint32_t file, NodeId item, bool methods)
{
    Program *p = c->prog;
    const Ast *ast = file_ast(c, file);
    NodeId node = ast_node(ast, item)->b;
    const Node *n = ast_node(ast, node);
    DeclKind kind = DK_NONE;
    Sym name = 0;
    switch (n->kind) {
    case N_FN_DECL:
        kind = DK_FN;
        name = n->a;
        break;
    case N_STRUCT_DECL: kind = DK_STRUCT; name = n->a; break;
    case N_UNION_DECL: kind = DK_UNION; name = n->a; break;
    case N_ENUM_DECL: kind = DK_ENUM; name = n->a; break;
    case N_INTERFACE_DECL: kind = DK_INTERFACE; name = n->a; break;
    case N_TYPE_DECL:
        kind = n->flags & NF_DISTINCT ? DK_DISTINCT : DK_ALIAS;
        name = n->a;
        break;
    case N_BINDING: {
        const Node *b = ast_node(ast, n->a);
        if (b->kind != N_BIND_NAME) {
            if (methods)
                return;
            if (n->op != BK_LET || (n->flags & NF_ONCE))
                not_implemented(c, ast, node, "module-level tuple bindings other than `let`");
            else
                collect_tuple_let(c, m, file, item);
            return;
        }
        name = b->a;
        if (n->op == BK_CONST)
            kind = DK_CONST;
        else if (n->op == BK_LET)
            kind = n->flags & NF_ONCE ? DK_ONCE_LET : DK_LET;
        else
            kind = n->flags & NF_TASK_LOCAL ? DK_TASK_LOCAL : DK_VAR;
        break;
    }
    default:
        return;
    }
    bool is_method = kind == DK_FN && ast_fn_record(ast, node).receiver != 0;
    if (is_method != methods)
        return;
    static const AttrTarget targets[] = {
        [DK_FN] = AT_FN, [DK_STRUCT] = AT_STRUCT, [DK_UNION] = AT_UNION, [DK_ENUM] = AT_ENUM,
        [DK_INTERFACE] = AT_INTERFACE, [DK_ALIAS] = AT_TYPE, [DK_DISTINCT] = AT_TYPE,
        [DK_CONST] = AT_BINDING, [DK_LET] = AT_BINDING, [DK_VAR] = AT_BINDING,
        [DK_ONCE_LET] = AT_BINDING, [DK_TASK_LOCAL] = AT_BINDING,
    };
    NodeId align_expr;
    uint64_t target_features = 0;
    uint16_t attrs = check_attributes_ex(c, ast, item, targets[kind], &align_expr, &target_features);
    if ((kind == DK_FN || kind == DK_VAR || kind == DK_CONST) && (n->flags & NF_EXTERN))
        attrs |= DA_EXTERN;

    if (is_method) {
        Sym recv = ast_fn_record(ast, node).receiver;
        uint32_t owner;
        if (!u32map_get(&m->names, recv, &owner)) {
            /* A built-in type belongs to no module (4.3). */
            if (!p->universe.cap)
                universe_init(c);
            uint32_t v;
            if (u32map_get(&p->universe, recv, &v) && unpack(v).kind == NK_TYPE)
                diag_at(c, ast, node, "foreign-method", "`%s` is a built-in type: it cannot have methods",
                        sym_text(&c->names, recv));
            else
                diag_at(c, ast, node, "undefined-name", "no type `%s` in this module",
                        sym_text(&c->names, recv));
            return;
        }
        Decl *od = decl_get(c, owner);
        if (od->kind == DK_ALIAS && !file_in_std(c, file)) {
            /* A method names its type by its declaration, never through
             * an alias (4.3). std/prelude's `Str` and `Bytes` own the
             * methods of built-in types (builtin_owner). */
            diag_at(c, ast, node, "foreign-method",
                    "`%s` is an alias: declare the method on the type it names, in that type's module",
                    sym_text(&c->names, recv));
            return;
        }
        if (od->kind != DK_STRUCT && od->kind != DK_ENUM && od->kind != DK_UNION
            && od->kind != DK_DISTINCT && od->kind != DK_ALIAS) {
            bool is_type = od->kind == DK_INTERFACE;
            diag_at(c, ast, node, is_type ? "type-mismatch" : "not-a-type",
                    is_type ? "`%s` is not a type that can have methods" : "`%s` is not a type",
                    sym_text(&c->names, recv));
            return;
        }
        uint32_t prev;
        if ((od->kind == DK_STRUCT || od->kind == DK_UNION) && u32map_get(&od->members, name, &prev)) {
            diag_at(c, ast, node, "duplicate-declaration", "`%s` already has a field `%s`",
                    sym_text(&c->names, recv), sym_text(&c->names, name));
            return;
        }
        if (od->kind == DK_ENUM && u32map_get(&od->members, name, &prev)) {
            /* So that `E.V(x)` and `.V(x)` name one thing (4.3). */
            diag_at(c, ast, node, "duplicate-declaration", "`%s` already has a variant `%s`",
                    sym_text(&c->names, recv), sym_text(&c->names, name));
            return;
        }
        prev = 0;
        u32map_get(&od->methods, name, &prev);
        DeclId d = new_decl(c, DK_FN, name, m->id, file, item, node);
        decl_get(c, d)->owner = owner;
        decl_get(c, d)->attrs = attrs;
        decl_get(c, d)->target_features = target_features;
        if (attrs & DA_EXPORT)
            note_export(c, ast, d);
        bind_function(c, &decl_get(c, owner)->methods, name, d, prev);
        return;
    }

    if (c->test_mode && m->is_root && kind == DK_FN && !c->files.items[file]->generated &&
        strcmp(sym_text(&c->names, name), "main") == 0)
        name = intern(&c->names, "__bhop_user_main", 16);

    uint32_t prev = 0;
    if (u32map_get(&m->names, name, &prev) && (kind != DK_FN || decl_get(c, prev)->kind != DK_FN)) {
        diag_at(c, ast, node, "duplicate-declaration", "`%s` is already declared in this module",
                sym_text(&c->names, name));
        return;
    }
    /* std/fmt's `str` function takes a built-in type's name (std.md 5). */
    bool std_fn = kind == DK_FN && file_in_std(c, file) && !is_builtin_name(c, name);
    if (!std_fn && reserved_name(c, ast, node, name))
        return;
    DeclId d = new_decl(c, kind, name, m->id, file, item, node);
    if (kind == DK_FN)
        bind_function(c, &m->names, name, d, prev);
    else
        u32map_put(&c->arena, &m->names, name, d);
    if (attrs & DA_EXPORT)
        note_export(c, ast, d);
    Decl *dp = decl_get(c, d);
    dp->attrs = attrs;
    dp->align_expr = align_expr;
    dp->target_features = target_features;
    switch (kind) {
    case DK_STRUCT: case DK_UNION: {
        uint32_t first, count;
        collect_fields(c, ast, n->b, &dp->members, &first, &count, AT_FIELD);
        dp = decl_get(c, d);
        dp->first = first;
        dp->count = count;
        dp->type = type_nominal(c, kind == DK_STRUCT ? TY_STRUCT : TY_UNION, d);
        break;
    }
    case DK_ENUM: {
        dp->type = type_nominal(c, TY_ENUM, d);
        uint32_t first = p->variants.len, count = 0;
        U32Map members = { 0 };
        for (uint32_t i = 0; i < ast_list_len(ast, n->b); i++) {
            NodeId vitem = ast_list(ast, n->b)[i];
            NodeId vnode = ast_node(ast, vitem)->b;
            const Node *v = ast_node(ast, vnode);
            if (!u32map_put(&c->arena, &members, v->a, count + 1)) {
                diag_at(c, ast, vnode, "duplicate-declaration", "variant `%s` is declared twice",
                        sym_text(&c->names, v->a));
                continue;
            }
            Variant var = { 0 };
            var.name = v->a;
            var.item = vitem;
            var.node = vnode;
            var.payload = (v->flags & NF_PAYLOAD) != 0;
            var.valued = (v->flags & NF_VALUE) != 0;
            var.value_expr = v->c;
            uint16_t vattrs = check_attributes(c, ast, vitem, AT_VARIANT, NULL);
            var.deprecated = (vattrs & DA_DEPRECATED) != 0;
            collect_fields(c, ast, v->b, NULL, &var.first_field, &var.field_count, AT_PAYLOAD_FIELD);
            vec_push(&c->arena, &p->variants, var);
            count++;
        }
        dp = decl_get(c, d);
        dp->first = first;
        dp->count = count;
        dp->members = members;
        break;
    }
    case DK_DISTINCT:
        dp->type = type_nominal(c, TY_DISTINCT, d);
        break;
    case DK_INTERFACE:
        /* Its methods (8.1): declarations owned by the interface. */
        for (uint32_t i = 0; i < ast_list_len(ast, n->b); i++) {
            NodeId fnode = ast_list(ast, n->b)[i];
            const Node *fn = ast_node(ast, fnode);
            if (fn->kind != N_FN_DECL)
                continue;
            if (fn->flags & NF_HAS_BODY)
                diag_at(c, ast, fnode, "interface-method-body", "an interface method has no body");
            uint32_t prev;
            if (u32map_get(&decl_get(c, d)->methods, fn->a, &prev)) {
                diag_at(c, ast, fnode, "duplicate-declaration", "`%s.%s` is declared twice",
                        sym_text(&c->names, name), sym_text(&c->names, fn->a));
                continue;
            }
            DeclId md = new_decl(c, DK_FN, fn->a, m->id, file, fnode, fnode);
            decl_get(c, md)->owner = d;
            decl_get(c, md)->pub = true;
            u32map_put(&c->arena, &decl_get(c, d)->methods, fn->a, md);
        }
        break;
    default:
        break;
    }
}

void program_collect(Compiler *c)
{
    Program *p = c->prog;
    /* Methods attach to types, which may be declared later or in another
     * file of the module, so they are collected in a second pass. */
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t mi = 0; mi < p->modules.len; mi++) {
            Module *m = p->modules.items[mi];
            for (uint32_t i = 0; i < m->files.len; i++) {
                uint32_t fid = m->files.items[i];
                const Ast *ast = file_ast(c, fid);
                if (!ast)
                    continue;
                const Node *root = ast_node(ast, ast->root);
                for (uint32_t k = 0; k < ast_list_len(ast, root->b); k++)
                    collect_item(c, m, fid, ast_list(ast, root->b)[k], pass == 1);
            }
        }
    }
    /* An import may not bind the name of a module-level declaration of its
     * own module, in any of its files (10.2). */
    for (uint32_t mi = 0; mi < p->modules.len; mi++) {
        Module *m = p->modules.items[mi];
        for (uint32_t i = 0; i < m->files.len; i++) {
            uint32_t fid = m->files.items[i];
            FileInfo *fi = &p->files.items[fid];
            for (uint32_t j = 0; j < fi->imports.len; j++) {
                uint32_t d;
                const Import *im = &fi->imports.items[j];
                if (u32map_get(&m->names, im->name, &d))
                    diag_at(c, file_ast(c, fid), im->node, "duplicate-declaration",
                            "`%s` is declared in this module, so an import cannot bind it (10.2)",
                            sym_text(&c->names, im->name));
            }
        }
    }
    if (p->prelude) {
        static const char *const pre_names[] = { "Ordering", "Utf8Error", "AllocError", "ParseError" };
        DeclId *pre_slots[] = { &p->ordering, &p->utf8_error, &p->alloc_error, &p->parse_error };
        for (uint32_t i = 0; i < 4; i++) {
            uint32_t d;
            Sym s = intern(&c->names, pre_names[i], strlen(pre_names[i]));
            if (u32map_get(&p->modules.items[p->prelude - 1]->names, s, &d)) {
                *pre_slots[i] = d;
                if (!p->universe.cap)
                    universe_init(c);
                u32map_put(&c->arena, &p->universe, decl_get(c, d)->name, NK_DECL << 24 | d);
            }
        }
    }
    if (p->std_prelude) {
        static const char *const owners[] = { "Str", "Bytes", "Err", "CStr" };
        DeclId *oslots[] = { &p->str_owner, &p->bytes_owner, &p->error_owner, &p->cstr_owner };
        for (uint32_t i = 0; i < 4; i++) {
            uint32_t d;
            Sym s = intern(&c->names, owners[i], strlen(owners[i]));
            if (u32map_get(&p->modules.items[p->std_prelude - 1]->names, s, &d)
                && decl_get(c, d)->kind == DK_ALIAS)
                *oslots[i] = d;
        }
        static const char *const names[] = { "List", "Map", "StringBuilder", "Task", "Scope",
                                             "Set", "Deque", "Box",
                                             "parse_int", "parse_float", "CString", "SpawnError" };
        DeclId *slots[] = { &p->list_decl, &p->map_decl, &p->sb_decl, &p->task_decl, &p->scope_decl,
                            &p->set_decl, &p->deque_decl, &p->box_decl,
                            &p->parse_int_decl, &p->parse_float_decl, &p->cstring_decl, &p->spawn_error };
        if (!p->universe.cap)
            universe_init(c);
        for (uint32_t i = 0; i < sizeof names / sizeof names[0]; i++) {
            uint32_t d;
            Sym s = intern(&c->names, names[i], strlen(names[i]));
            if (u32map_get(&p->modules.items[p->std_prelude - 1]->names, s, &d)) {
                *slots[i] = d;
                u32map_put(&c->arena, &p->universe, s, NK_DECL << 24 | d);
            }
        }
        /* The safe predeclared UTF-8 constructor is the existing validating
         * associated function, not an independent implementation. */
        Sym from_utf8 = intern(&c->names, "from_utf8", 9);
        DeclId utf8_copy = p->str_owner ? lookup_method(c, p->str_owner, from_utf8) : 0;
        if (utf8_copy)
            u32map_put(&c->arena, &p->universe, from_utf8, NK_DECL << 24 | utf8_copy);
        uint32_t al;
        if (u32map_get(&p->modules.items[p->std_prelude - 1]->names, intern(&c->names, "ArrayLoop", 9), &al))
            p->array_loop_decl = al;
    }
    for (uint32_t mi = 0; mi < p->modules.len; mi++) {
        Module *m = p->modules.items[mi];
        uint32_t d;
        if (m->path && !strcmp(sym_text(&c->names, m->path), "std/sync")) {
            if (u32map_get(&m->names, intern(&c->names, "Op", 2), &d))
                p->op_decl = d;
        }
        if (m->path && !strcmp(sym_text(&c->names, m->path), "std/hash")) {
            p->hash_mod = mi + 1;
            if (u32map_get(&m->names, intern(&c->names, "Hasher", 6), &d))
                p->hasher_decl = d;
        }
        if (m->path && !strcmp(sym_text(&c->names, m->path), "std/math"))
            p->math_mod = mi + 1;
        if (m->path && !strcmp(sym_text(&c->names, m->path), "std/encoding")) {
            p->encoding_mod = mi + 1;
            if (u32map_get(&m->names, intern(&c->names, "Encoder", 7), &d))
                p->encoder_decl = d;
            if (u32map_get(&m->names, intern(&c->names, "EncodeError", 11), &d))
                p->encode_error_decl = d;
            if (u32map_get(&m->names, intern(&c->names, "Decoder", 7), &d))
                p->decoder_decl = d;
            if (u32map_get(&m->names, intern(&c->names, "DecodeError", 11), &d))
                p->decode_error_decl = d;
            if (u32map_get(&m->names, intern(&c->names, "EncodeContract", 14), &d))
                p->encode_contract_decl = d;
            if (u32map_get(&m->names, intern(&c->names, "DecodeContract", 14), &d))
                p->decode_contract_decl = d;
            DeclId pre[] = { p->encoder_decl, p->encode_error_decl, p->decoder_decl, p->decode_error_decl };
            if (!p->universe.cap)
                universe_init(c);
            for (uint32_t i = 0; i < 4; i++)
                if (pre[i])
                    u32map_put(&c->arena, &p->universe, decl_get(c, pre[i])->name, NK_DECL << 24 | pre[i]);
        }
        if (m->path && !strcmp(sym_text(&c->names, m->path), "std/time")) {
            if (u32map_get(&m->names, intern(&c->names, "Duration", 8), &d))
                p->duration_decl = d;
            if (u32map_get(&m->names, intern(&c->names, "Instant", 7), &d))
                p->instant_decl = d;
        }
    }
    uint32_t main_id;
    Module *root = p->modules.items[0];
    if (u32map_get(&root->names, intern(&c->names, "main", 4), &main_id))
        p->main = main_id;
}

/* ---- Name lookup ------------------------------------------------------------- */

static NameRef unpack(uint32_t v)
{
    return (NameRef){ (uint8_t)(v >> 24), v & 0xFFFFFF };
}

static void universe_init(Compiler *c)
{
    static const struct { const char *name; uint32_t kind, id; } entries[] = {
        { "void", NK_TYPE, TY_VOID }, { "never", NK_TYPE, TY_NEVER },
        { "bool", NK_TYPE, TY_BOOL }, { "char", NK_TYPE, TY_CHAR },
        { "i8", NK_TYPE, TY_I8 }, { "i16", NK_TYPE, TY_I16 }, { "i32", NK_TYPE, TY_I32 },
        { "i64", NK_TYPE, TY_I64 }, { "i128", NK_TYPE, TY_I128 }, { "isize", NK_TYPE, TY_ISIZE },
        { "u8", NK_TYPE, TY_U8 }, { "u16", NK_TYPE, TY_U16 }, { "u32", NK_TYPE, TY_U32 },
        { "u64", NK_TYPE, TY_U64 }, { "u128", NK_TYPE, TY_U128 }, { "usize", NK_TYPE, TY_USIZE },
        { "f16", NK_TYPE, TY_F16 }, { "bf16", NK_TYPE, TY_BF16 }, { "f32", NK_TYPE, TY_F32 },
        { "f64", NK_TYPE, TY_F64 }, { "str", NK_TYPE, TY_STR }, { "cstr", NK_TYPE, TY_CSTR },
        { "Error", NK_TYPE, TY_ANYERROR }, { "Formatter", NK_TYPE, TY_FORMATTER },
        { "kprint", NK_BUILTIN, BI_KPRINT }, { "sizeof", NK_BUILTIN, BI_SIZEOF },
        { "alignof", NK_BUILTIN, BI_ALIGNOF }, { "offsetof", NK_BUILTIN, BI_OFFSETOF }, { "panic", NK_BUILTIN, BI_PANIC },
        { "all", NK_BUILTIN, BI_ALL }, { "any", NK_BUILTIN, BI_ANY },
        { "bitmask", NK_BUILTIN, BI_BITMASK }, { "blend", NK_BUILTIN, BI_BLEND },
        { "vec", NK_BUILTIN, BI_VEC }, { "mat", NK_BUILTIN, BI_MAT }, { "tile", NK_BUILTIN, BI_TILE },
        { "complex", NK_BUILTIN, BI_COMPLEX }, { "Range", NK_BUILTIN, BI_RANGE },
        { "take", NK_BUILTIN, BI_TAKE }, { "replace", NK_BUILTIN, BI_REPLACE },
        { "share", NK_BUILTIN, BI_SHARE }, { "swap", NK_BUILTIN, BI_SWAP },
        { "unshare", NK_BUILTIN, BI_UNSHARE },
        { "ptr_of", NK_BUILTIN, BI_PTR_OF }, { "ptr_to_int", NK_BUILTIN, BI_PTR_TO_INT },
        { "int_to_ptr", NK_BUILTIN, BI_INT_TO_PTR }, { "ptr_cast", NK_BUILTIN, BI_PTR_CAST },
        { "bitcast", NK_BUILTIN, BI_BITCAST },
        { "volatile_load", NK_BUILTIN, BI_VOLATILE_LOAD }, { "volatile_store", NK_BUILTIN, BI_VOLATILE_STORE },
        { "dispatch", NK_BUILTIN, BI_DISPATCH },
        { "shared_into_raw", NK_BUILTIN, BI_SHARED_INTO_RAW }, { "shared_from_raw", NK_BUILTIN, BI_SHARED_FROM_RAW },
        { "shared_peek_raw", NK_BUILTIN, BI_SHARED_PEEK_RAW },
        { "from_utf8_unchecked", NK_BUILTIN, BI_FROM_UTF8_UNCHECKED },
        { "raw_slice", NK_BUILTIN, BI_RAW_SLICE }, { "raw_slice_mut", NK_BUILTIN, BI_RAW_SLICE_MUT },
        { "subgroup", NK_BUILTIN, BI_SUBGROUP }, { "workgroup", NK_BUILTIN, BI_WORKGROUP },
    };
    U32Map *u = &c->prog->universe;
    for (size_t i = 0; i < sizeof entries / sizeof entries[0]; i++) {
        Sym s = intern(&c->names, entries[i].name, strlen(entries[i].name));
        u32map_put(&c->arena, u, s, entries[i].kind << 24 | entries[i].id);
    }
    /* C's scalar types and c_void (13.2), predeclared since the target's
     * ABI defines them; a module may hide them (builtin_type_name). The
     * same table gives every C import its aliases (cimport.c). */
    uint32_t nc;
    const CScalarName *cs = c_scalar_names(&nc);
    for (uint32_t i = 0; i < nc; i++)
        u32map_put(&c->arena, u, intern(&c->names, cs[i].name, strlen(cs[i].name)), NK_TYPE << 24 | cs[i].type);
    /* The aliases of 3.3: f32x4 (vec[f32, 4]), f32x4x4 (mat[f32, 4, 4]),
     * c32 and c64. */
    static const TypeId lane_types[] = { TY_I8, TY_I16, TY_I32, TY_I64, TY_I128, TY_ISIZE,
                                         TY_U8, TY_U16, TY_U32, TY_U64, TY_U128, TY_USIZE,
                                         TY_F16, TY_BF16, TY_F32, TY_F64 };
    static const uint32_t lanes[] = { 2, 3, 4, 8, 16, 32, 64 };
    char name[32];
    for (size_t i = 0; i < sizeof lane_types / sizeof lane_types[0]; i++) {
        TypeId t = lane_types[i];
        const char *tn = type_name(c, t);
        for (size_t k = 0; k < sizeof lanes / sizeof lanes[0]; k++) {
            int n = snprintf(name, sizeof name, "%sx%u", tn, lanes[k]);
            u32map_put(&c->arena, u, intern(&c->names, name, (size_t)n),
                       NK_TYPE << 24 | type_vector(c, t, lanes[k]));
        }
        if (!type_is_float(t))
            continue;
        for (uint32_t r = 2; r <= 4; r++) {
            for (uint32_t col = 2; col <= 4; col++) {
                int n = snprintf(name, sizeof name, "%sx%ux%u", tn, r, col);
                u32map_put(&c->arena, u, intern(&c->names, name, (size_t)n),
                           NK_TYPE << 24 | type_matrix(c, t, r, col));
            }
        }
    }
    u32map_put(&c->arena, u, intern(&c->names, "c32", 3), NK_TYPE << 24 | type_complex(c, TY_F32));
    u32map_put(&c->arena, u, intern(&c->names, "c64", 3), NK_TYPE << 24 | type_complex(c, TY_F64));
}

bool is_builtin_name(Compiler *c, Sym name)
{
    if (!c->prog->s_builtin)
        c->prog->s_builtin = intern(&c->names, "builtin", 7);
    return name == c->prog->s_builtin;
}

NameRef lookup_universe(Compiler *c, Sym name)
{
    if (!c->prog->universe.cap)
        universe_init(c);
    uint32_t v;
    if (u32map_get(&c->prog->universe, name, &v))
        return unpack(v);
    return (NameRef){ NK_NONE, 0 };
}

/* The predeclared interfaces of 8.5. They are not in the universe: they
 * are only named in a type's list of interfaces here (and in constraints,
 * milestone 4). Indexed by PredIface. */
static const char *const predeclared_interfaces[] = {
    "Eq", "Ord", "Hash", "Clone", "Format", "Encode", "Decode",
    "Storable", "Plain", "Send", "Number", "Integer", "Float",
    "Iterator", "Index", "IndexMut", "Cancel",
    "Len", "Contains", "SplitAt", "SplitAtMut",
};

static int predeclared_interface(Compiler *c, Sym name)
{
    const char *t = sym_text(&c->names, name);
    for (int i = 0; i < (int)(sizeof predeclared_interfaces / sizeof predeclared_interfaces[0]); i++)
        if (strcmp(t, predeclared_interfaces[i]) == 0)
            /* Storable, Iterator, Index, IndexMut, SplitAt and
             * SplitAtMut are bhopc's own, not of 8.5: no name names them. */
            return i == PI_STORABLE || i == PI_ITERATOR || i == PI_INDEX || i == PI_INDEX_MUT
                           || i == PI_SPLIT_AT || i == PI_SPLIT_AT_MUT
                       ? -1
                       : i;
    return -1;
}

/* The predeclared interface that node n of file `file` names: a bare name
 * the file's imports and module do not hide, or `builtin.X` (4.1); -1 if
 * it names none. */
static int names_interface(Compiler *c, uint32_t file, const Ast *ast, NodeId n)
{
    const Node *nn = ast_node(ast, n);
    if (nn->kind == N_NAME) {
        NameRef r = lookup_file_name(c, file, nn->a);
        return r.kind == NK_NONE && r.id == 0 ? predeclared_interface(c, nn->a) : -1;
    }
    if (nn->kind == N_MEMBER && ast_node(ast, nn->a)->kind == N_NAME
        && lookup_file_name(c, file, ast_node(ast, nn->a)->a).kind == NK_BUILTIN_NS)
        return predeclared_interface(c, nn->b);
    return -1;
}

bool names_predeclared(Compiler *c, uint32_t file, const Ast *ast, NodeId n, const char *name)
{
    int i = names_interface(c, file, ast, n);
    return i >= 0 && strcmp(predeclared_interfaces[i], name) == 0;
}

static void require_constraint(Compiler *c, uint32_t file, NodeId node, TypeId t, TypeId iface,
                               const char *slug);
static void require_pc(Compiler *c, PendingConstraint pc);

/* The LISTING_* mode of type declaration d listing iface (8.3). */
static uint8_t listing_mode(Compiler *c, DeclId d, TypeId iface)
{
    const Type *it = type_get(c, iface);
    if (!decl_get(c, d)->pub || (!(it->flags & TYF_PRED) && !decl_get(c, it->a)->pub))
        return LISTING_NONE;
    return LISTING_PUB;
}

/* Checks the list of interfaces after `:` in the declaration of d (8.3).
 * A derivable predeclared interface is accepted (its methods are derived
 * where used: part 2 of milestone 4); an enum's leading integer type is
 * its base (3.3). Any other listed interface is a conformance check, made
 * once every signature is resolved (require_constraint). */
static void check_interface_list(Compiler *c, DeclId d)
{
    Decl *dp = decl_get(c, d);
    uint32_t file = dp->file;
    const Ast *ast = file_ast(c, file);
    if (!ast || ast_node(ast, dp->node)->kind == N_UNION_DECL)
        return;                                 /* a union lists none (A.2) */
    TypeRecord tr = ast_type_record(ast, dp->node);
    ResolveEnv env = { .file = file, .generic = dp->ntparams ? d : 0 };
    for (uint32_t i = 0; i < ast_list_len(ast, tr.conformance); i++) {
        NodeId e = ast_list(ast, tr.conformance)[i];
        if (i == 0 && dp->kind == DK_ENUM && decl_get(c, d)->base)
            continue;
        TypeId t = resolve_bound(c, &env, e);
        if (t == TY_ERROR)
            continue;
        if (type_kind(c, t) != TY_IFACE) {
            diag_at(c, ast, e, "not-an-interface", "`%s` is not an interface", type_name(c, t));
            continue;
        }
        /* `Plain` is checked against the fields; any other listing,
         * against the methods the type declares: it generates nothing
         * (8.3). */
        require_pc(c, (PendingConstraint){ file, e, decl_get(c, d)->type, t, "does-not-conform",
                                           listing_mode(c, d, t) });
    }
}

NameRef lookup_file_name(Compiler *c, uint32_t file, Sym name)
{
    Program *p = c->prog;
    if (is_builtin_name(c, name))
        return (NameRef){ NK_BUILTIN_NS, 0 };
    FileInfo *fi = &p->files.items[file];
    /* Generated identity aliases are private symbols, not a reserved
     * source prefix. Plain user names in copied defaults resolve normally. */
    if (c->files.items[file]->generated && sym_text(&c->names, name)[0] == 1) {
        const char *nm = sym_text(&c->names, name) + 1;
        if (!strcmp(nm, "bhop_array_from_optional"))
            return (NameRef){ NK_BUILTIN, BI_ARRAY_FROM_OPTIONAL };
        if (p->encoding_mod && !strcmp(nm, "bhop_encoding"))
            return (NameRef){ NK_MODULE, p->encoding_mod - 1 };
        if (p->math_mod && !strcmp(nm, "bhop_math"))
            return (NameRef){ NK_MODULE, p->math_mod - 1 };
        /* Generated source names a type or module by its compiler identity,
         * without depending on the source file's imports or local aliases. */
        bool ty = !strncmp(nm, "bhop_type_", 10);
        bool mod = !strncmp(nm, "bhop_module_", 12);
        if (ty || mod) {
            const char *digits = nm + (ty ? 10 : 12);
            uint32_t id = 0;
            bool valid = *digits != 0;
            for (const char *q = digits; *q && valid; q++) {
                if (*q < '0' || *q > '9' || id > (UINT32_MAX - (uint32_t)(*q - '0')) / 10)
                    valid = false;
                else
                    id = id * 10 + (uint32_t)(*q - '0');
            }
            if (valid && ty && id && id < c->types->types.len)
                return (NameRef){ NK_TYPE, id };
            if (valid && mod && id < p->modules.len)
                return (NameRef){ NK_MODULE, id };
        }
    }
    for (uint32_t i = 0; i < fi->imports.len; i++)
        if (fi->imports.items[i].name == name)
            return fi->imports.items[i].valid ? (NameRef){ NK_MODULE, fi->imports.items[i].target }
                                              : (NameRef){ NK_NONE, 1 };
    uint32_t d;
    if (u32map_get(&p->modules.items[fi->module]->names, name, &d))
        return (NameRef){ NK_DECL, d };
    if (!p->universe.cap)
        universe_init(c);
    uint32_t v;
    if (u32map_get(&p->universe, name, &v)) {
        /* A module may declare a predeclared name, which then hides it:
         * a dependency of the unit being checked (incr.h). */
        if (c->incr && c->cur_unit)
            incr_note_universe(c, name);
        return unpack(v);
    }
    return (NameRef){ NK_NONE, 0 };
}

bool file_imports_name(Compiler *c, uint32_t file, Sym name)
{
    FileInfo *fi = &c->prog->files.items[file];
    for (uint32_t i = 0; i < fi->imports.len; i++)
        if (fi->imports.items[i].name == name)
            return true;
    return false;
}

bool file_in_module(Compiler *c, uint32_t file, ModuleId m)
{
    if (file == FILE_ANY)
        return true;
    if (file == FILE_NONE)
        return false;
    return c->prog->files.items[file].module == m;
}

Builtin std_builtin(Compiler *c, uint32_t file, Sym name)
{
    static const struct { const char *name; Builtin b; } table[] = {
        { "io_print", BI_IO_PRINT }, { "io_eprint", BI_IO_EPRINT }, { "fmt_spec_part", BI_FMT_SPEC_PART },
        { "Buf", BI_BUF }, { "buf_null", BI_BUF_NULL }, { "buf_realloc", BI_BUF_REALLOC }, { "buf_free", BI_BUF_FREE },
        { "buf_read", BI_BUF_READ }, { "buf_write", BI_BUF_WRITE }, { "buf_move", BI_BUF_MOVE },
        { "buf_drop", BI_BUF_DROP }, { "buf_needs_drop", BI_BUF_NEEDS_DROP },
        { "buf_is_null", BI_BUF_IS_NULL }, { "buf_addr", BI_BUF_ADDR }, { "buf_write_array", BI_BUF_WRITE_ARRAY },
        { "buf_clone_from", BI_BUF_CLONE_FROM },
        { "caller_panic", BI_CALLER_PANIC }, { "buf_slice", BI_BUF_SLICE }, { "buf_slice_mut", BI_BUF_SLICE_MUT },
        { "str_bytes", BI_STR_BYTES }, { "str_take_bytes", BI_STR_TAKE_BYTES }, { "fmt_str", BI_FMT_STR },
        { "fmt_append", BI_FMT_APPEND }, { "case_map", BI_CASE_MAP },
        { "pending", BI_PENDING }, { "clock_ns", BI_CLOCK_NS },
        { "atomic_load_raw", BI_ATOMIC_LOAD }, { "atomic_store_raw", BI_ATOMIC_STORE },
        { "atomic_swap_raw", BI_ATOMIC_SWAP }, { "atomic_fetch_add_raw", BI_ATOMIC_FETCH_ADD },
        { "atomic_cas_raw", BI_ATOMIC_CAS }, { "atomic_fence_raw", BI_ATOMIC_FENCE },
        { "expect_bool_raw", BI_EXPECT_BOOL_RAW },
        { "select_unpredictable_raw", BI_SELECT_UNPREDICTABLE_RAW },
        { "sleep_ns", BI_SLEEP_NS }, { "is_cancelled", BI_IS_CANCELLED },
        { "yield_now", BI_YIELD },
        { "set_pinned_limit", BI_SET_PINNED_LIMIT },
    };
    if (!file_in_std(c, file))
        return BI_NONE;
    const char *s = sym_text(&c->names, name);
    for (size_t i = 0; i < sizeof table / sizeof table[0]; i++)
        if (strcmp(s, table[i].name) == 0)
            return table[i].b;
    return BI_NONE;
}

/* The element type of a std container that stores its elements
 * contiguously and so converts to, indexes and slices as a slice (3.10,
 * 5.7): T of `List[T]` (also the generic List itself, inside std), u8 of
 * `StringBuilder`. 0 for any other type. *sb is set for a StringBuilder. */
TypeId std_seq_elem(Compiler *c, TypeId t, bool *sb)
{
    Program *p = c->prog;
    if (sb)
        *sb = false;
    if (!t || type_kind(c, t) != TY_STRUCT)
        return 0;
    DeclId d = type_decl(c, t);
    const Decl *dp = decl_get(c, d);
    if (p->list_decl && d == p->list_decl)
        return type_param(c, d, 0);
    if (p->list_decl && dp->generic == p->list_decl)
        return dp->targs[0];
    if (p->sb_decl && d == p->sb_decl) {
        if (sb)
            *sb = true;
        return TY_U8;
    }
    return 0;
}

TypeId box_target(Compiler *c, TypeId t)
{
    if (!c->prog->box_decl || type_kind(c, t) != TY_STRUCT)
        return 0;
    const Decl *d = decl_get(c, type_decl(c, t));
    return d->generic == c->prog->box_decl && d->targs ? d->targs[0] : 0;
}

TypeId box_dyn_repr(Compiler *c, TypeId t)
{
    TypeId d = box_target(c, t);
    if (!d || type_kind(c, d) != TY_DYN)
        return 0;
    return type_shared(c, type_dyn(c, type_elem(c, d), false));
}

DeclId std_container(Compiler *c, TypeId t)
{
    if (!t || type_kind(c, t) != TY_STRUCT)
        return 0;
    DeclId d = type_decl(c, t);
    const Decl *dp = decl_get(c, d);
    DeclId g = dp->generic ? dp->generic : d;
    const Program *p = c->prog;
    if (g == p->list_decl || g == p->map_decl || g == p->set_decl || g == p->deque_decl || g == p->box_decl)
        return g;
    return 0;
}

DeclId std_consumable(Compiler *c, TypeId t)
{
    if (!t || type_kind(c, t) != TY_STRUCT)
        return 0;
    DeclId d = type_decl(c, t);
    const Decl *dp = decl_get(c, d);
    DeclId g = dp->generic ? dp->generic : d;
    const Program *p = c->prog;
    /* A consuming loop over any other declared type calls `each_move`
     * (6.5 rule 3). */
    if (g && g == p->list_decl)
        return g;
    return 0;
}

bool file_in_std(Compiler *c, uint32_t file)
{
    Sym path = c->prog->modules.items[c->prog->files.items[file].module]->path;
    return path && sym_len(&c->names, path) > 4 && memcmp(sym_text(&c->names, path), "std/", 4) == 0;
}

bool private_method_visible(Compiler *c, uint32_t file, ModuleId m)
{
    if (file_in_module(c, file, m))
        return true;
    if (file == FILE_NONE || !file_in_std(c, file))
        return false;
    if (c->prog->std_prelude && m == c->prog->std_prelude - 1)
        return true;
    Sym path = c->prog->modules.items[m]->path;
    return path && sym_len(&c->names, path) > 4 && memcmp(sym_text(&c->names, path), "std/", 4) == 0;
}

DeclId lookup_module_member(Compiler *c, ModuleId m, Sym name, uint32_t from_file, Span span)
{
    Module *mod = c->prog->modules.items[m];
    uint32_t d;
    const char *mname = mod->path ? sym_text(&c->names, mod->path) : "the root module";
    /* std/sync's `Op` carries an operation to the runtime; there is no
     * type of operations (11.5), so code outside std does not name it. */
    bool hidden = mod->path && !strcmp(mname, "std/sync") && !strcmp(sym_text(&c->names, name), "Op")
                  && !file_in_std(c, from_file);
    if (hidden || !u32map_get(&mod->names, name, &d)) {
        diag_report(c, SEV_ERROR, "undefined-name", span.file, span.start,
                        span_head_end(c, span.file, span.start, span.end), span.line, span.col,
                    "module `%s` has no declaration `%s`", mname, sym_text(&c->names, name));
        return 0;
    }
    if (!decl_get(c, d)->pub && !file_in_module(c, from_file, m)) {
        diag_report(c, SEV_ERROR, "not-public", span.file, span.start,
                        span_head_end(c, span.file, span.start, span.end), span.line, span.col,
                    "`%s` is not public in module `%s`", sym_text(&c->names, name), mname);
        return 0;
    }
    return d;
}

DeclId builtin_owner(Compiler *c, TypeId t)
{
    if (t == TY_STR)
        return c->prog->str_owner;
    if (type_kind(c, t) == TY_SLICE && type_elem(c, t) == TY_U8)
        return c->prog->bytes_owner;
    if (t == TY_ANYERROR)
        return c->prog->error_owner;
    if (t == TY_CSTR)
        return c->prog->cstr_owner;
    return 0;
}

static TypeId resolve_alias(Compiler *c, DeclId d);

DeclId builtin_method_owner(Compiler *c, TypeId t, Sym name)
{
    DeclId owner = builtin_owner(c, t);
    if (owner && lookup_method(c, owner, name))
        return owner;
    Program *p = c->prog;
    const char *nm = sym_text(&c->names, name);
    bool hash = !strcmp(nm, "hash");
    bool decode = !strcmp(nm, "decode");
    /* `to_le_bytes`, `from_be_bytes` and the others (spec 3.2). */
    static const char *const conv[] = { "to_le_bytes", "to_be_bytes", "to_ne_bytes",
                                        "from_le_bytes", "from_be_bytes", "from_ne_bytes" };
    bool bytes = false;
    for (size_t i = 0; i < sizeof conv / sizeof conv[0]; i++)
        bytes |= !strcmp(nm, conv[i]);
    if (!hash && !decode && !bytes && strcmp(nm, "encode"))
        return owner;
    ModuleId mod = hash ? p->hash_mod : bytes ? p->std_prelude : p->encoding_mod;
    bool *done = hash ? &p->hash_owners_done : bytes ? &p->bytes_owners_done
               : decode ? &p->decode_owners_done : &p->encode_owners_done;
    U32Map *owners = hash ? &p->hash_owners : bytes ? &p->bytes_owners
                   : decode ? &p->decode_owners : &p->encode_owners;
    if (!mod)
        return owner;
    if (!*done) {
        /* Once, after the signatures are resolved: the few aliases of
         * std/hash (std/encoding, std/prelude), by the type each names. */
        *done = true;
        Module *m = module_get(c, mod - 1);
        for (uint32_t i = 0; i < m->names.cap; i++) {
            uint32_t d = m->names.vals[i];
            if (!m->names.keys[i] || c->prog->decls.items[d].kind != DK_ALIAS)
                continue;
            TypeId at = resolve_alias(c, d);
            if ((type_is_integer(at) || at == TY_BOOL || at == TY_CHAR || at == TY_STR
                 || (!hash && type_is_float(at))) && lookup_method(c, d, name))
                u32map_put(&c->arena, owners, at, d);
        }
    }
    uint32_t d;
    if (u32map_get(owners, t, &d)) {
        (void)decl_get(c, d);           /* a dependency of the unit (incr.h) */
        return d;
    }
    return owner;
}

DeclId lookup_method(Compiler *c, DeclId type_decl, Sym name)
{
    uint32_t d;
    return u32map_get(&decl_get(c, type_decl)->methods, name, &d) ? d : 0;
}

int32_t decl_member_index(Compiler *c, DeclId d, Sym name)
{
    uint32_t i;
    return u32map_get(&decl_get(c, d)->members, name, &i) ? (int32_t)i - 1 : -1;
}

/* ---- Resolving type expressions ---------------------------------------------- */

static TypeId resolve_alias(Compiler *c, DeclId d);

/* The type a declaration names, or TY_NONE if it is not a type. */
static TypeId decl_as_type(Compiler *c, DeclId d)
{
    Decl *dp = decl_get(c, d);
    switch (dp->kind) {
    case DK_STRUCT: case DK_ENUM: case DK_UNION: case DK_DISTINCT:
        return dp->type;
    case DK_ALIAS:
        return resolve_alias(c, d);
    default:
        return TY_NONE;
    }
}

static TypeId named_type(Compiler *c, const Ast *ast, NodeId node, NameRef r, Sym name)
{
    switch (r.kind) {
    case NK_TYPE:
        return r.id;
    case NK_DECL: {
        Decl *dp = decl_get(c, r.id);
        if (dp->kind == DK_INTERFACE) {
            not_implemented(c, ast, node, "interface types");
            return TY_ERROR;
        }
        TypeId t = decl_as_type(c, r.id);
        if (t && decl_get(c, r.id)->kind == DK_ALIAS && decl_get(c, r.id)->ntparams) {
            diag_at(c, ast, node, "type-argument-count", "`%s` takes %u type argument%s",
                    sym_text(&c->names, name), decl_get(c, r.id)->ntparams,
                    decl_get(c, r.id)->ntparams == 1 ? "" : "s");
            return TY_ERROR;
        }
        if (t)
            return t;
        break;
    }
    case NK_NONE:
        if (r.id == 0)      /* r.id 1: an import of a missing module, already reported */
            diag_at(c, ast, node, "undefined-name", "`%s` is not declared",
                    sym_text(&c->names, name));
        return TY_ERROR;
    default:
        break;
    }
    diag_at(c, ast, node, "not-a-type", "`%s` is not a type", sym_text(&c->names, name));
    return TY_ERROR;
}

static TypeId resolve(Compiler *c, const ResolveEnv *env, const Ast *ast, NodeId node, int depth);

static bool const_arg(Compiler *c, const ResolveEnv *env, NodeId expr, const char *slug, uint64_t *v)
{
    return env->eval_length ? env->eval_length(env->ctx, expr, slug, v)
                            : check_array_length(c, env->file, expr, slug, v);
}

/* ---- Generic parameters (8.2) --------------------------------------------- */

/* Whether `name` is a parameter of the generic declaration in scope. */
static bool env_tparam(Compiler *c, const ResolveEnv *env, Sym name, uint32_t *i)
{
    if (!env->generic)
        return false;
    const Decl *g = decl_get(c, env->generic);
    for (uint32_t k = 0; k < g->ntparams; k++)
        if (g->tparams[k].name == name) {
            *i = k;
            return true;
        }
    return false;
}

/* Whether expression `node` is the bare name of a constant parameter. */
static bool const_tparam_named(Compiler *c, const ResolveEnv *env, const Ast *ast, NodeId node, uint32_t *i)
{
    const Node *n = ast_node(ast, node);
    while (n->kind == N_PAREN) {
        node = n->a;
        n = ast_node(ast, node);
    }
    if (n->kind != N_NAME || !env_tparam(c, env, n->a, i))
        return false;
    if (env->lookup_local && env->lookup_local(env->ctx, n->a).kind != NK_NONE)
        return false;
    return decl_get(c, env->generic)->tparams[*i].const_type != 0;
}

TypeId array_length_param(Compiler *c, const ResolveEnv *env, NodeId node)
{
    const Ast *ast = file_ast(c, env->file);
    uint32_t ti;
    if (!const_tparam_named(c, env, ast, node, &ti))
        return TY_NONE;
    if (decl_get(c, env->generic)->tparams[ti].const_type != TY_I64) {
        diag_at(c, ast, node, "type-mismatch", "an array length must have type `i64` (3.3)");
        return TY_ERROR;
    }
    return env->subst ? env->subst[ti] : type_param(c, env->generic, ti);
}

/* ---- Counts computed from constant parameters (8.2) ------------------------- */

/* The count `expr` of an array, vector or matrix type in generic
 * declaration env->generic, which uses its parameters: its normal form
 * (count.c), over the declaration's own parameters, or in an instance over
 * their arguments. TY_ERROR after an error. */
static TypeId param_count(Compiler *c, const ResolveEnv *env, NodeId expr)
{
    TypeId r = env->eval_count ? env->eval_count(env->ctx, expr)
                               : check_param_count(c, env->file, env->generic, env->subst, expr);
    /* A count or constant argument that mentions a constant parameter is
     * that parameter alone (8.2). */
    if (r != TY_ERROR && type_kind(c, r) == TY_CEXPR) {
        diag_at(c, file_ast(c, env->file), expr, "constant-parameter-arithmetic",
                "a size or constant argument that uses a constant parameter is that parameter alone, "
                "not a computation with it (8.2)");
        return TY_ERROR;
    }
    return r;
}

/* Whether a constant expression uses a parameter of the generic in scope
 * (beyond its bare name, which const_tparam_named takes), itself or
 * through the initializer of a local `const`. `seen`: the initializers
 * already looked at, which did not. */
static bool mentions_rec(Compiler *c, const ResolveEnv *env, const Ast *ast, NodeId node, U32Map *seen, int depth)
{
    if (!node || depth > 100)
        return false;
    const Node *n = ast_node(ast, node);
    uint32_t i;
    switch (n->kind) {
    case N_NAME:
        if (env->lookup_local && env->lookup_local(env->ctx, n->a).kind != NK_NONE) {
            NodeId init = env->local_const ? env->local_const(env->ctx, n->a) : 0;
            if (!init || u32map_get(seen, init, &i))
                return false;
            u32map_put(&c->arena, seen, init, 1);
            return mentions_rec(c, env, ast, init, seen, depth + 1);
        }
        return env_tparam(c, env, n->a, &i);
    case N_BINARY:
        return mentions_rec(c, env, ast, n->a, seen, depth + 1) || mentions_rec(c, env, ast, n->b, seen, depth + 1);
    case N_UNARY: case N_PAREN: case N_CAST:
        return mentions_rec(c, env, ast, n->a, seen, depth + 1);
    case N_CALL:
        for (uint32_t k = 0; k < ast_list_len(ast, n->b); k++)
            if (mentions_rec(c, env, ast, ast_list(ast, n->b)[k], seen, depth + 1))
                return true;
        return false;
    default:
        return false;
    }
}

static bool mentions_tparam(Compiler *c, const ResolveEnv *env, const Ast *ast, NodeId node, int depth)
{
    U32Map seen = { 0 };
    return env->generic && mentions_rec(c, env, ast, node, &seen, depth);
}

/* `vec[T, N]` in a generic declaration (8.5): a lane type T that is a
 * type parameter under `Integer` or `Float`, or a lane count N that is a
 * constant parameter of type `usize`. TY_NONE when neither is a
 * parameter, so the vector is an ordinary one. */
static TypeId generic_vector(Compiler *c, const ResolveEnv *env, const Ast *ast, NodeId node, TypeId elem,
                             NodeId count)
{
    uint32_t ti;
    bool plen = const_tparam_named(c, env, ast, count, &ti);
    TypeId computed = TY_NONE;
    if (!plen && mentions_tparam(c, env, ast, count, 0)) {
        computed = param_count(c, env, count);
        if (computed == TY_ERROR)
            return TY_ERROR;
        plen = true;
    }
    if (type_kind(c, elem) == TY_PARAM) {
        /* Every type T may be must be a lane type: an integer or a float. */
        const Decl *g = decl_get(c, (DeclId)type_get(c, elem)->a);
        const TParam *tp = &g->tparams[type_get(c, elem)->n];
        bool lanes = false;
        for (uint32_t b = 0; b < tp->nbounds; b++)
            lanes |= iface_includes(c, tp->bounds[b], type_iface(c, 0, PI_INTEGER, NULL, 0))
                     || iface_includes(c, tp->bounds[b], type_iface(c, 0, PI_FLOAT, NULL, 0));
        if (!lanes) {
            diag_at(c, ast, node, "invalid-builtin-type-argument",
                    "the lane type of a vector must be constrained by `Integer` or `Float`");
            return TY_ERROR;
        }
    }
    if (!plen && type_kind(c, elem) != TY_PARAM)
        return TY_NONE;
    if (!plen) {
        uint64_t n;
        if (!const_arg(c, env, count, "invalid-builtin-type-argument", &n))
            return TY_ERROR;
        if (n < 2 || n > 64) {
            diag_at(c, ast, count, "invalid-builtin-type-argument", "a vector has 2 to 64 lanes");
            return TY_ERROR;
        }
        return type_vector(c, elem, (uint32_t)n);
    }
    if (computed)
        return type_vector_plen(c, elem, computed);
    if (decl_get(c, env->generic)->tparams[ti].const_type != TY_I64) {
        not_implemented(c, ast, count, "a vector lane count of a constant parameter that is not `i64`");
        return TY_ERROR;
    }
    TypeId len = env->subst ? env->subst[ti] : type_param(c, env->generic, ti);
    if (type_kind(c, len) == TY_CONSTARG) {
        uint64_t n = type_get(c, len)->n;
        if (n < 2 || n > 64) {
            /* Reported at the instantiating use (resolve_type, check_expr). */
            c->lane_errors++;
            return TY_ERROR;
        }
    }
    return type_vector_plen(c, elem, len);
}

/* `mat[T, R, C]` in a generic declaration or instance whose R or C uses a
 * constant parameter (8.2): TY_NONE when neither does, so the matrix is an
 * ordinary one. */
static TypeId generic_matrix(Compiler *c, const ResolveEnv *env, const Ast *ast, NodeId node, TypeId elem,
                             const NodeId *dims)
{
    TypeId size[2] = { TY_NONE, TY_NONE };
    for (uint32_t i = 0; i < 2; i++) {
        uint32_t ti;
        if (const_tparam_named(c, env, ast, dims[i], &ti)) {
            if (decl_get(c, env->generic)->tparams[ti].const_type != TY_I64) {
                not_implemented(c, ast, dims[i], "a matrix size of a constant parameter that is not `i64`");
                return TY_ERROR;
            }
            size[i] = env->subst ? env->subst[ti] : type_param(c, env->generic, ti);
        } else if (mentions_tparam(c, env, ast, dims[i], 0)) {
            size[i] = param_count(c, env, dims[i]);
        }
    }
    if (!size[0] && !size[1])
        return TY_NONE;
    for (uint32_t i = 0; i < 2; i++) {
        uint64_t n;
        if (size[i])
            continue;
        if (!const_arg(c, env, dims[i], "invalid-builtin-type-argument", &n))
            return TY_ERROR;
        size[i] = type_constarg(c, TY_I64, n);
    }
    if (size[0] == TY_ERROR || size[1] == TY_ERROR)
        return TY_ERROR;
    if (!type_is_float(elem)) {
        diag_at(c, ast, node, "invalid-builtin-type-argument", "matrix elements must be floats");
        return TY_ERROR;
    }
    return type_matrix_plen(c, elem, size[0], size[1]);
}

/* A generic type named without its arguments, in a type (8.2). */
bool type_is_lexical_struct(Compiler *c, TypeId t)
{
    return type_kind(c, t) == TY_STRUCT && type_is_scoped(c, t);
}

static TypeId bare_type(Compiler *c, const Ast *ast, NodeId node, TypeId t, const ResolveEnv *env)
{
    (void)env;
    TypeKind k = type_kind(c, t);
    if ((k == TY_STRUCT || k == TY_ENUM || k == TY_UNION) && decl_get(c, type_decl(c, t))->ntparams
        && !decl_get(c, type_decl(c, t))->generic) {
        const Decl *d = decl_get(c, type_decl(c, t));
        diag_at(c, ast, node, "type-argument-count", "`%s` takes %u type argument%s", sym_text(&c->names, d->name),
                d->ntparams, d->ntparams == 1 ? "" : "s");
        return TY_ERROR;
    }
    return t;
}

static bool const_value_arg(Compiler *c, const ResolveEnv *env, NodeId expr, TypeId want, uint64_t *bits)
{
    return env->eval_const ? env->eval_const(env->ctx, expr, want, bits)
                           : check_const_argument(c, env->file, expr, want, bits);
}

/* Checks that t satisfies iface where `node` requires it, now or, while
 * signatures are being resolved, once they all are (program_resolve). */
static void check_constraint(Compiler *c, PendingConstraint pc);

/* Checks pc now or, while signatures are being resolved, once they all
 * are (program_resolve). */
static void require_pc(Compiler *c, PendingConstraint pc)
{
    if (!c->prog->cycles_checked) {
        vec_push(&c->arena, &c->prog->pending_constraints, pc);
        return;
    }
    check_constraint(c, pc);
}

/* Checks that t satisfies iface where `node` requires it. */
static void require_constraint(Compiler *c, uint32_t file, NodeId node, TypeId t, TypeId iface,
                               const char *slug)
{
    require_pc(c, (PendingConstraint){ file, node, t, iface, slug, LISTING_NONE });
}

static bool resolve_targs(Compiler *c, const ResolveEnv *env, NodeId node, DeclId g, uint32_t from, TypeId *out);

/* The arguments of generic declaration g written at `node` (an INDEX):
 * types, or constants for its constant parameters. False after an error. */
bool resolve_type_args(Compiler *c, const ResolveEnv *env, NodeId node, DeclId g, uint32_t from, TypeId *out)
{
    return resolve_targs(c, env, node, g, from, out);
}


static bool resolve_targs(Compiler *c, const ResolveEnv *env, NodeId node, DeclId g, uint32_t from, TypeId *out)
{
    const Ast *ast = file_ast(c, env->file);
    const Node *n = ast_node(ast, node);
    program_resolve_generic(c, g);
    const Decl *gp = decl_get(c, g);
    uint32_t na = ast_list_len(ast, n->b), want = gp->ntparams - from;
    if (na != want) {
        diag_at(c, ast, node, "type-argument-count", "`%s` takes %u type argument%s, but %u %s given",
                sym_text(&c->names, gp->name), want, want == 1 ? "" : "s", na, na == 1 ? "is" : "are");
        /* Each rule a written type breaks is reported, at its part
         * (diagnostics.md): the type arguments written in the positions
         * of type parameters are still types. */
        for (uint32_t i = 0; i < na && i < want && !env->subst && !c->prog->alias_depth; i++) {
            if (gp->tparams[from + i].const_type)
                continue;
            NodeId an = ast_list(ast, n->b)[i];
            TypeId t = resolve(c, env, ast, an, 1);
            if (t != TY_ERROR)
                po_walk(c, ast, an, t, false, "a type argument", 0);
        }
        return false;
    }
    bool ok = true;
    bool generic = env->generic && !env->subst;
    for (uint32_t i = 0; i < na; i++) {
        NodeId an = ast_list(ast, n->b)[i];
        TypeId ct = decl_get(c, g)->tparams[from + i].const_type;
        uint32_t ti;
        if (ct && const_tparam_named(c, env, ast, an, &ti)) {
            out[from + i] = env->subst ? env->subst[ti] : type_param(c, env->generic, ti);
        } else if (ct) {
            uint64_t bits;
            if (generic && mentions_tparam(c, env, ast, an, 0)) {
                if (type_is_integer(ct)) {
                    /* A count (count.c): its normal form over the
                     * declaration's parameters, which each instance
                     * folds to its value, of the parameter's type. */
                    c->prog->count_type = ct;
                    out[from + i] = param_count(c, env, an);
                    c->prog->count_type = 0;
                    ok &= out[from + i] != TY_ERROR;
                    continue;
                }
                not_implemented(c, ast, node, "arguments computed from constant parameters");
                return false;
            }
            if (!const_value_arg(c, env, an, ct, &bits))
                return false;
            out[from + i] = type_constarg(c, ct, bits);
        } else {
            out[from + i] = resolve(c, env, ast, an, 1);
            const TParam *tp = &decl_get(c, g)->tparams[from + i];
            if (!env->subst && !c->prog->alias_depth && !tp->scoped && type_is_scoped(c, out[from + i])) {
                diag_at(c, ast, an, "lexical-reference-signature",
                        "a scoped type can only instantiate a `scoped` type parameter");
                out[from + i] = TY_ERROR;
            } else if (!env->subst && !c->prog->alias_depth
                && po_walk(c, ast, an, out[from + i],
                           g == c->prog->box_decl && type_kind(c, out[from + i]) == TY_DYN, "a type argument", 0)) {
                out[from + i] = TY_ERROR;
            }
        }
        ok &= out[from + i] != TY_ERROR;
    }
    if (!ok)
        return false;
    /* The type arguments written for a generic function are uses of the
     * generic types they hold (8.4); those of a type are the type's, and
     * those of an alias only what it keeps (resolve_type). */
    if (!env->subst && !c->prog->alias_depth && gp->kind == DK_FN)
        for (uint32_t i = 0; i < na; i++)
            inst_root_type(c, env->file, node, out[from + i]);
    for (uint32_t i = 0; i < na; i++) {
        const TParam *tp = &decl_get(c, g)->tparams[from + i];
        for (uint32_t b = 0; b < tp->nbounds; b++) {
            TypeId bound = type_subst(c, tp->bounds[b], g, out, gp->ntparams);
            /* In an instantiation, the conformance of its type arguments
             * was checked where it is used (8.3): from any file. */
            if (env->subst && c->prog->cycles_checked && satisfies(c, FILE_ANY, out[from + i], bound))
                continue;
            require_constraint(c, env->file, ast_list(ast, n->b)[i], out[from + i], bound,
                               "constraint-not-satisfied");
        }
    }
    return true;
}

TypeId resolve_const_targ(Compiler *c, const ResolveEnv *env, NodeId expr, TypeId ct)
{
    const Ast *ast = file_ast(c, env->file);
    uint32_t ti;
    if (const_tparam_named(c, env, ast, expr, &ti))
        return env->subst ? env->subst[ti] : type_param(c, env->generic, ti);
    if (mentions_tparam(c, env, ast, expr, 0))
        return param_count(c, env, expr);
    uint64_t bits;
    if (!const_value_arg(c, env, expr, ct, &bits))
        return TY_ERROR;
    return type_constarg(c, ct, bits);
}

/* `G[args]` for a generic type declaration d. */
static TypeId resolve_generic_type(Compiler *c, const ResolveEnv *env, const Ast *ast, NodeId node, DeclId d,
                                   int depth)
{
    (void)depth;
    program_resolve_generic(c, d);
    Decl *dp = decl_get(c, d);
    if (dp->kind == DK_ALIAS && dp->ntparams) {
        /* A generic alias: the type it names, with the arguments. */
        TypeId *args = arena_alloc(&c->arena, (dp->ntparams + 1) * sizeof *args);
        TypeId t = resolve_alias(c, d);
        if (t == TY_ERROR || !resolve_type_args(c, env, node, d, 0, args))
            return TY_ERROR;
        return type_subst(c, t, d, args, decl_get(c, d)->ntparams);
    }
    if (dp->kind == DK_INTERFACE) {
        not_implemented(c, ast, node, "interface types");
        return TY_ERROR;
    }
    if (dp->kind != DK_STRUCT && dp->kind != DK_ENUM && dp->kind != DK_UNION && dp->kind != DK_DISTINCT) {
        diag_at(c, ast, node, dp->kind == DK_ALIAS ? "type-argument-count" : "not-a-type",
                "`%s` is not a generic type", sym_text(&c->names, dp->name));
        return TY_ERROR;
    }
    uint32_t n = dp->ntparams;
    if (!n) {
        /* Read as if the type arguments were absent (8.2). */
        diag_at(c, ast, node, "type-argument-count", "`%s` takes no type arguments", sym_text(&c->names, dp->name));
        return dp->type ? dp->type : TY_ERROR;
    }
    TypeId *args = arena_alloc(&c->arena, (n + 1) * sizeof *args);
    if (!resolve_type_args(c, env, node, d, 0, args))
        return TY_ERROR;
    return instantiate_type(c, d, args);
}

/* What constraint `node` names: a TY_IFACE, another type (an integer
 * type makes a constant parameter), or TY_ERROR after an error. */
/* Reports `not-dyn-compatible` at `node` unless interface iface can be
 * used as `dyn I` (8.6). */
static void report_dyn_compatible(Compiler *c, uint32_t file, NodeId node, TypeId iface)
{
    const char *why = dyn_incompatible(c, iface);
    if (why)
        diag_at(c, file_ast(c, file), node, "not-dyn-compatible", "`%s` cannot be used as `dyn %s`: %s",
                type_name(c, iface), type_name(c, iface), why);
}

/* The check of report_dyn_compatible, now if every signature is resolved,
 * else once they are. */
static void require_dyn_compatible(Compiler *c, uint32_t file, NodeId node, TypeId iface)
{
    if (c->prog->cycles_checked) {
        report_dyn_compatible(c, file, node, iface);
        return;
    }
    PendingConstraint pc = { file, node, 0, iface, "not-dyn-compatible", LISTING_NONE };
    vec_push(&c->arena, &c->prog->pending_constraints, pc);
}

static void check_interface_args(Compiler *c, InterfaceUse u, bool subst)
{
    const Ast *ast = file_ast(c, u.file);
    ListId written = ast_node(ast, u.node)->b;
    uint32_t n = ast_list_len(ast, written);
    for (uint32_t i = 0; i < n; i++) {
        const TParam *tp = &decl_get(c, u.decl)->tparams[i];
        for (uint32_t b = 0; b < tp->nbounds; b++) {
            TypeId bound = type_subst(c, tp->bounds[b], u.decl, u.args, n);
            if (subst && satisfies(c, FILE_ANY, u.args[i], bound))
                continue;
            require_constraint(c, u.file, ast_list(ast, written)[i], u.args[i], bound,
                               "constraint-not-satisfied");
        }
    }
}

TypeId resolve_bound(Compiler *c, const ResolveEnv *env, NodeId node)
{
    const Ast *ast = file_ast(c, env->file);
    const Node *n = ast_node(ast, node);
    NodeId base = n->kind == N_INDEX ? n->a : node;
    const Node *bn = ast_node(ast, base);
    uint32_t na = n->kind == N_INDEX ? ast_list_len(ast, n->b) : 0;
    int pi = names_interface(c, env->file, ast, base);
    uint32_t ti;
    if (bn->kind == N_NAME && env_tparam(c, env, bn->a, &ti))
        pi = -1;
    DeclId d = 0;
    if (pi < 0) {
        NameRef r = { NK_NONE, 0 };
        if (bn->kind == N_NAME && !env_tparam(c, env, bn->a, &ti)) {
            r = lookup_file_name(c, env->file, bn->a);
        } else if (bn->kind == N_MEMBER && ast_node(ast, bn->a)->kind == N_NAME) {
            NameRef m = lookup_file_name(c, env->file, ast_node(ast, bn->a)->a);
            if (m.kind == NK_MODULE) {
                DeclId md = lookup_module_member(c, m.id, bn->b, env->file, ast_span(ast, base));
                if (!md)
                    return TY_ERROR;
                r = (NameRef){ NK_DECL, md };
            }
        }
        if (r.kind == NK_DECL && decl_get(c, r.id)->kind == DK_INTERFACE) {
            d = r.id;
            note_use(c, ast, base, d);
        }
    }
    if (pi < 0 && !d)
        return resolve(c, env, ast, node, 0);
    uint32_t want = 0;
    if (d) {
        program_resolve_decl(c, d);
        want = decl_get(c, d)->ntparams;
    }
    else if (pi == PI_ITERATOR || pi == PI_INDEX || pi == PI_INDEX_MUT || pi == PI_CONTAINS
             || pi == PI_SPLIT_AT || pi == PI_SPLIT_AT_MUT)
        want = 1;
    if (na != want) {
        diag_at(c, ast, node, "type-argument-count", "`%s` takes %u type argument%s",
                d ? sym_text(&c->names, decl_get(c, d)->name) : predeclared_interface_name((uint32_t)pi), want,
                want == 1 ? "" : "s");
        return TY_ERROR;
    }
    TypeId *args = arena_alloc(&c->arena, (na + 1) * sizeof *args);
    for (uint32_t i = 0; i < na; i++) {
        args[i] = resolve(c, env, ast, ast_list(ast, n->b)[i], 1);
        if (args[i] == TY_ERROR)
            return TY_ERROR;
    }
    if (d && decl_get(c, d)->tparams)
        for (uint32_t i = 0; i < na; i++)
            if (decl_get(c, d)->tparams[i].const_type) {
                not_implemented(c, ast, node, "interfaces with constant parameters");
                return TY_ERROR;
            }
    if (d && na) {
        InterfaceUse use = { env->file, node, d, args };
        if (c->prog->cycles_checked)
            check_interface_args(c, use, env->subst != NULL);
        else
            vec_push(&c->arena, &c->prog->interface_uses, use);
    }
    return type_iface(c, d, d ? 0 : (uint32_t)pi, args, na);
}

/* The parameters of generic declaration d (8.2): the receiver prefix of a
 * method of a generic type, then its own. Names first, so that a
 * constraint may name any parameter; then the constraints. */
static void resolve_tparams(Compiler *c, DeclId d, ListId prefix, ListId own)
{
    if (decl_get(c, d)->tparams)
        return;                 /* resolved before its declaration (program_resolve_generic) */
    const Ast *ast = file_ast(c, decl_get(c, d)->file);
    DeclId owner = decl_get(c, d)->owner;
    bool in_iface = owner && decl_get(c, owner)->kind == DK_INTERFACE;
    uint32_t ni = in_iface ? decl_get(c, owner)->ntparams : 0;
    uint32_t np = in_iface ? ni + 1 : ast_list_len(ast, prefix), no = ast_list_len(ast, own);
    if (!np && !no)
        return;
    TParam *tps = arena_alloc(&c->arena, (np + no + 1) * sizeof *tps);
    memset(tps, 0, (np + no + 1) * sizeof *tps);
    for (uint32_t i = 0; i < np + no; i++) {
        if (in_iface && i < np) {
            if (i < ni)
                tps[i] = decl_get(c, owner)->tparams[i];
            continue;
        }
        NodeId gn = i < np ? ast_list(ast, prefix)[i] : ast_list(ast, own)[i - np];
        tps[i].node = gn;
        tps[i].name = ast_node(ast, gn)->a;
        tps[i].scoped = (ast_node(ast, gn)->flags & NF_SCOPED) != 0;
        if (tps[i].scoped && decl_get(c, d)->kind != DK_FN) {
            diag_at(c, ast, gn, "lexical-reference-signature",
                    "`scoped` type parameters are only allowed on functions and interface methods");
            tps[i].scoped = false;
        }
        for (uint32_t j = 0; j < i; j++)
            if (tps[j].name == tps[i].name) {
                diag_at(c, ast, gn, "duplicate-declaration", "the parameter `%s` is declared twice",
                        sym_text(&c->names, tps[i].name));
                break;
            }
    }
    Decl *dp = decl_get(c, d);
    dp->tparams = tps;
    dp->ntparams = np + no;
    dp->nprefix = np;
    if (np && owner && !in_iface) {
        program_resolve_decl(c, owner);
        const Decl *op = decl_get(c, owner);
        if (op->ntparams != np) {
            diag_at(c, ast, ast_list(ast, prefix)[0], "type-argument-count", "`%s` takes %u type argument%s",
                    sym_text(&c->names, op->name), op->ntparams, op->ntparams == 1 ? "" : "s");
            decl_get(c, d)->type = TY_ERROR;
            np = 0;
        }
    }
    ResolveEnv env = { .file = decl_get(c, d)->file, .generic = d,
                       .self_type = in_iface ? type_param(c, d, ni) : 0 };
    TypeId *ia = NULL;
    if (in_iface) {
        ia = arena_alloc(&c->arena, (np + 1) * sizeof *ia);
        for (uint32_t i = 0; i < np; i++) ia[i] = type_param(c, d, i);
        for (uint32_t i = 0; i < ni; i++) {
            TypeId *bs = arena_alloc(&c->arena, (tps[i].nbounds + 1) * sizeof *bs);
            for (uint32_t b = 0; b < tps[i].nbounds; b++)
                bs[b] = type_subst(c, tps[i].bounds[b], owner, ia, np);
            tps[i].bounds = bs;
        }
    }
    uint32_t constrained = 0;
    for (uint32_t i = in_iface ? np : 0; i < np + no; i++) {
        NodeId gn = tps[i].node;
        ListId bl = ast_node(ast, gn)->b;
        uint32_t nb = ast_list_len(ast, bl);
        Vec(TypeId) bounds = { 0 };
        if (i < np && owner) {
            /* A prefix parameter has the constraints of the type's
             * parameter and no others (4.3, 8.2). */
            const Decl *op = decl_get(c, owner);
            TypeId *self_args = arena_alloc(&c->arena, (np + 1) * sizeof *self_args);
            for (uint32_t k = 0; k < np; k++)
                self_args[k] = type_param(c, d, k);
            tps[i].const_type = op->tparams[i].const_type;
            for (uint32_t b = 0; b < op->tparams[i].nbounds; b++)
                vec_push(&c->arena, &bounds, type_subst(c, op->tparams[i].bounds[b], owner, self_args, np));
        }
        bool prefix = i < np && owner;
        if (prefix && tps[i].const_type && nb == 0)
            /* The prefix must repeat a constant parameter's type (4.3);
             * the parameter keeps the type's, so the body checks on. */
            diag_at(c, ast, gn, "type-mismatch", "`%s` is a constant parameter of type `%s` of `%s`",
                    sym_text(&c->names, tps[i].name), type_name(c, tps[i].const_type),
                    sym_text(&c->names, decl_get(c, owner)->name));
        for (uint32_t b = 0; b < nb; b++) {
            NodeId bnode = ast_list(ast, bl)[b];
            TypeId t = resolve_bound(c, &env, bnode);
            if (t == TY_ERROR)
                continue;
            if (prefix && tps[i].const_type && !(type_is_integer(t) && nb == 1 && t == tps[i].const_type)) {
                diag_at(c, ast, bnode, "type-mismatch", "`%s` is a constant parameter of type `%s` of `%s`",
                        sym_text(&c->names, tps[i].name), type_name(c, tps[i].const_type),
                        sym_text(&c->names, decl_get(c, owner)->name));
                break;
            } else if (prefix && !tps[i].const_type && type_is_integer(t) && nb == 1) {
                diag_at(c, ast, bnode, "type-mismatch", "`%s` is a type parameter of `%s`, not a constant one",
                        sym_text(&c->names, tps[i].name), sym_text(&c->names, decl_get(c, owner)->name));
            } else if (type_kind(c, t) == TY_IFACE && prefix) {
                if (!constrained++)
                    diag_at(c, ast, decl_get(c, d)->node, "constrained-method",
                            "a method has the constraints that `%s` declares on its parameters, and no others: "
                            "write the constraint on the type, or make this a generic free function (8.2)",
                            sym_text(&c->names, decl_get(c, owner)->name));
                /* The body is checked with the constraint it wrote. */
                vec_push(&c->arena, &bounds, t);
            } else if (type_kind(c, t) == TY_IFACE) {
                vec_push(&c->arena, &bounds, t);
            } else if (type_is_integer(t) && nb == 1 && !prefix) {
                tps[i].const_type = t;
            } else if (type_is_integer(t) && nb == 1 && t == tps[i].const_type) {
                /* the type's constant parameter, written again */
            } else if ((type_is_numeric(t) || t == TY_BOOL || t == TY_CHAR || t == TY_STR) && nb == 1 && !prefix) {
                diag_at(c, ast, bnode, "type-mismatch",
                        "a constant parameter has an integer type, not `%s` (8.2)", type_name(c, t));
            } else {
                diag_at(c, ast, bnode, "not-an-interface", "`%s` is not an interface", type_name(c, t));
            }
        }
        tps[i].bounds = bounds.items;
        tps[i].nbounds = bounds.len;
    }
}

/* The type of `self` in a method of `owner`: for a generic type, the
 * instantiation with the method's prefix parameters. */
TypeId owner_self_type(Compiler *c, DeclId md, DeclId owner)
{
    const Decl *op = decl_get(c, owner);
    const Decl *mp = decl_get(c, md);
    if (op->kind == DK_INTERFACE)
        return type_param(c, md, op->ntparams);
    if (op->kind == DK_ALIAS)
        return resolve_alias(c, owner);     /* `Str`, `Bytes` (builtin_owner) */
    if (!op->ntparams)
        return op->type;
    if (mp->specialization_key)
        return instantiate_type(c, owner, type_list(c, mp->specialization_key));
    if (mp->nprefix != op->ntparams)
        return TY_ERROR;
    TypeId *args = arena_alloc(&c->arena, (op->ntparams + 1) * sizeof *args);
    for (uint32_t i = 0; i < op->ntparams; i++)
        args[i] = type_param(c, md, i);
    return instantiate_type(c, owner, args);
}

/* `vec[T, N]`, `mat[T, R, C]`, `complex[T]`, `Range[T]` (3.3, 5.13), and
 * user generic types (resolve_generic_type). */
static TypeId resolve_applied(Compiler *c, const ResolveEnv *env, const Ast *ast, NodeId node,
                              int depth)
{
    const Node *n = ast_node(ast, node);
    const Node *base = ast_node(ast, n->a);
    uint32_t na = ast_list_len(ast, n->b);
    const uint32_t *args = ast_list(ast, n->b);
    NameRef r = { NK_NONE, 0 };
    Sym bname = 0;
    if (base->kind == N_NAME) {
        bname = base->a;
        if (env->lookup_local)
            r = env->lookup_local(env->ctx, base->a);
        if (r.kind == NK_NONE)
            r = lookup_file_name(c, env->file, base->a);
    } else if (base->kind == N_MEMBER && ast_node(ast, base->a)->kind == N_NAME
               && is_builtin_name(c, ast_node(ast, base->a)->a)) {
        bname = base->b;                /* `builtin.vec[f32, 4]` (4.1) */
        r = lookup_universe(c, bname);
        if (r.kind == NK_NONE && std_builtin(c, env->file, bname) == BI_BUF)
            r = (NameRef){ NK_BUILTIN, BI_BUF };
    }
    if (r.kind == NK_DECL)
        return resolve_generic_type(c, env, ast, node, r.id, depth);
    if (r.kind == NK_NONE && base->kind == N_MEMBER && ast_node(ast, base->a)->kind == N_NAME) {
        NameRef m = lookup_file_name(c, env->file, ast_node(ast, base->a)->a);
        if (m.kind == NK_MODULE) {
            DeclId d = lookup_module_member(c, m.id, base->b, env->file, ast_span(ast, n->a));
            if (!d)
                return TY_ERROR;
            note_use(c, ast, n->a, d);
            return resolve_generic_type(c, env, ast, node, d, depth);
        }
    }
    if (r.kind == NK_NONE && base->kind == N_NAME) {
        if (r.id == 0)
            diag_at(c, ast, n->a, "undefined-name", "`%s` is not declared", sym_text(&c->names, bname));
        return TY_ERROR;
    }
    if (r.kind == NK_TYPE) {
        /* `i32[u8]`: a primitive type is not generic (8.2). */
        diag_at(c, ast, node, "type-argument-count", "`%s` takes no type arguments", sym_text(&c->names, bname));
        return r.id ? (TypeId)r.id : TY_ERROR;     /* read as if they were absent (8.2) */
    }
    if (r.kind != NK_BUILTIN
        || !(r.id == BI_VEC || r.id == BI_MAT || r.id == BI_TILE || r.id == BI_COMPLEX || r.id == BI_RANGE || r.id == BI_BUF)) {
        not_implemented(c, ast, node, "this generic type");
        return TY_ERROR;
    }
    uint32_t want = r.id == BI_VEC ? 2 : (r.id == BI_MAT || r.id == BI_TILE) ? 3 : 1;
    const char *bad = r.id == BI_RANGE ? "type-mismatch" : "invalid-builtin-type-argument";
    if (na != want) {
        diag_at(c, ast, node, bad, "`%s` takes %u type argument%s",
                sym_text(&c->names, bname), want, want == 1 ? "" : "s");
        return TY_ERROR;
    }
    TypeId elem = resolve(c, env, ast, args[0], depth + 1);
    if (elem == TY_ERROR)
        return TY_ERROR;
    uint64_t dims[2] = { 0, 0 };
    if (r.id == BI_VEC) {
        TypeId v = generic_vector(c, env, ast, node, elem, args[1]);
        if (v != TY_NONE)
            return v;
    }
    if (r.id == BI_MAT) {
        TypeId m = generic_matrix(c, env, ast, node, elem, args + 1);
        if (m != TY_NONE)
            return m;
    }
    for (uint32_t i = 1; i < na; i++)
        if (!const_arg(c, env, args[i], "invalid-builtin-type-argument", &dims[i - 1]))
            return TY_ERROR;
    switch (r.id) {
    case BI_VEC:
        if (!(type_is_integer(elem) || type_is_float(elem) || elem == TY_BOOL)) {
            diag_at(c, ast, args[0], bad, "vector lanes must be integers, floats or bool");
            return TY_ERROR;
        }
        if (dims[0] < 2 || dims[0] > 64) {
            diag_at(c, ast, args[1], bad, "a vector has 2 to 64 lanes");
            return TY_ERROR;
        }
        return type_vector(c, elem, (uint32_t)dims[0]);
    case BI_MAT:
        if (!type_is_float(elem)) {
            diag_at(c, ast, args[0], bad, "matrix elements must be floats");
            return TY_ERROR;
        }
        if (dims[0] < 2 || dims[0] > 4 || dims[1] < 2 || dims[1] > 4) {
            diag_at(c, ast, node, bad, "a matrix has 2 to 4 rows and columns");
            return TY_ERROR;
        }
        return type_matrix(c, elem, (uint32_t)dims[0], (uint32_t)dims[1]);
    case BI_TILE:
        if (elem != TY_F16 && elem != TY_F32 && elem != TY_I8 && elem != TY_I32) {
            diag_at(c, ast, args[0], bad, "tile elements must be `f16`, `f32`, `i8`, or `i32`");
            return TY_ERROR;
        }
        if ((dims[0] != 8 && dims[0] != 16 && dims[0] != 32) || (dims[1] != 8 && dims[1] != 16 && dims[1] != 32)) {
            diag_at(c, ast, node, bad, "tile dimensions must be 8, 16, or 32");
            return TY_ERROR;
        }
        return type_tile(c, elem, (uint32_t)dims[0], (uint32_t)dims[1]);
    case BI_COMPLEX:
        if (!type_is_float(elem)) {
            diag_at(c, ast, args[0], bad, "complex parts must be floats");
            return TY_ERROR;
        }
        return type_complex(c, elem);
    case BI_BUF:
        return type_buf(c, elem);
    default:
        if (!type_is_integer(elem)) {
            diag_at(c, ast, args[0], "type-mismatch", "a range holds integers");
            return TY_ERROR;
        }
        return type_range(c, elem);
    }
}

void report_too_large(Compiler *c, const Ast *ast, NodeId node, TypeId t)
{
    Program *p = c->prog;
    p->too_large_any = true;
    if (!u32map_put(&c->arena, &p->too_large_reported, t, 1))
        return;
    diag_at(c, ast, node, "type-too-large", "`%s` is larger than the maximum object size, 2^47 bytes",
            type_name(c, t));
}

/* Whether a type that t contains by value, as an element, a field or a
 * type argument, is too large itself: then t's size is reported there,
 * not at t (5.9). One level: each part's layout is memoized. */
static bool part_too_large(Compiler *c, TypeId t)
{
    const Type *ty = type_get(c, t);
    switch ((TypeKind)ty->kind) {
    case TY_ARRAY:
        return type_too_large(c, ty->a);
    case TY_TUPLE:
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            if (type_too_large(c, type_list(c, t)[i]))
                return true;
        return false;
    case TY_STRUCT: case TY_ENUM: case TY_UNION: case TY_DISTINCT: {
        const Decl *dp = decl_get(c, type_decl(c, t));
        if (!dp->generic)
            return false;
        for (uint32_t i = 0; i < decl_get(c, dp->generic)->ntparams; i++)
            if (type_kind(c, dp->targs[i]) != TY_CEXPR && type_too_large(c, dp->targs[i]))
                return true;
        return false;
    }
    default:
        return false;
    }
}

/* A written array, tuple or generic instance type whose size passes the
 * limit while its parts' do not is `type-too-large` there (5.9). The
 * sizes of nominal types are known once their containment cycles are,
 * so a type met earlier is checked then (check_pending_sizes). A generic
 * declaration's own types and generated code are not checked: their
 * instances are, where written, or at their values (lower.c). */
static TypeId written_size(Compiler *c, const ResolveEnv *env, const Ast *ast, NodeId node, TypeId t)
{
    if (t == TY_ERROR || env->subst || c->files.items[env->file]->generated || type_is_open(c, t))
        return t;
    if (!c->prog->cycles_checked) {
        PendingErrType pe = { env->file, node, t, false };
        vec_push(&c->arena, &c->prog->pending_sizes, pe);
        return t;
    }
    if (type_too_large(c, t) && !part_too_large(c, t))
        report_too_large(c, ast, node, t);
    return t;
}

/* The pending written types (written_size), then the struct, enum and
 * union declarations that pass the limit although no field's type does
 * (5.9). */
static void check_pending_sizes(Compiler *c)
{
    Program *p = c->prog;
    for (uint32_t i = 0; i < p->pending_sizes.len; i++) {
        PendingErrType *pe = &p->pending_sizes.items[i];
        if (type_too_large(c, pe->type) && !part_too_large(c, pe->type))
            report_too_large(c, file_ast(c, pe->file), pe->node, pe->type);
    }
    p->pending_sizes.len = 0;
    for (DeclId d = 1; d < p->decls.len; d++) {
        const Decl *dp = decl_get(c, d);
        if ((dp->kind != DK_STRUCT && dp->kind != DK_ENUM && dp->kind != DK_UNION) || dp->generic
            || dp->ntparams || dp->recursive || dp->type == TY_ERROR || c->files.items[dp->file]->generated
            || !type_too_large(c, dp->type))
            continue;
        bool part = false;
        if (dp->kind == DK_ENUM) {
            for (uint32_t v = 0; v < dp->count && !part; v++) {
                const Variant *var = decl_variant(c, d, v);
                for (uint32_t f = 0; f < var->field_count && !part; f++)
                    part = type_too_large(c, p->fields.items[var->first_field + f].type);
            }
        } else {
            for (uint32_t f = 0; f < dp->count && !part; f++)
                part = type_too_large(c, decl_field(c, d, f)->type);
        }
        if (!part)
            report_too_large(c, file_ast(c, dp->file), dp->node, dp->type);
    }
}

static void c_type_report(Compiler *c, const Ast *ast, NodeId node, TypeId t, bool extern_decl)
{
    if (extern_decl)
        diag_at(c, ast, node, "not-c-compatible",
                "`%s` is not C-compatible (13.2), so it cannot appear in an `extern fn` declaration",
                type_name(c, t));
    else
        diag_at(c, ast, node, "not-c-compatible",
                "`%s` is not C-compatible (13.2), so it cannot appear in the signature of an `@export` function "
                "or of an `extern fn` type", type_name(c, t));
}

/* A type written in an `@export` signature, an `extern fn` declaration
 * (extern_decl) or an `extern fn` type, at node: C-compatible (13.2),
 * checked once every field is resolved. A result may also be `void`. */
static void require_c_compatible(Compiler *c, uint32_t file, const Ast *ast, NodeId node, TypeId t, bool result,
                                 bool extern_decl)
{
    if (t == TY_ERROR || (result && t == TY_VOID) || c->files.items[file]->generated)
        return;
    if (!c->prog->cycles_checked) {
        PendingErrType pe = { file, node, t, extern_decl };
        vec_push(&c->arena, &c->prog->pending_c_types, pe);
    } else if (!type_c_compatible(c, t)) {
        c_type_report(c, ast, node, t, extern_decl);
    }
}

/* The target t of a written `shared` type (3.5): `shared dyn mut I` is
 * `shared` of `dyn mut I`; a parameter-only target other than a `fn`
 * type or `dyn I` is found with the rest of the written type
 * (resolve_type). */
static bool ref_target_ok(Compiler *c, const ResolveEnv *env, const Ast *ast, NodeId node, TypeId t)
{
    (void)env;
    if (type_kind(c, t) == TY_DYN && (type_get(c, t)->flags & TYF_MUT)
        && po_report(c, ast, node, t, "the target of `shared`"))
        return false;
    return true;
}

/* Generated codec source may name an original open type by identity.
 * Rebind its parameters to the mirrored generated signature by name; a
 * count over them (TY_CEXPR) is rebound with them. */
static void generated_type_owners(Compiler *c, TypeId t, U32Map *seen, U32Vec *owners, int depth)
{
    uint32_t unused;
    if (depth > 200 || !type_is_open(c, t) || u32map_get(seen, t, &unused))
        return;
    u32map_put(&c->arena, seen, t, 1);
    const Type *ty = type_get(c, t);
    switch ((TypeKind)ty->kind) {
    case TY_PARAM:
        for (uint32_t i = 0; i < owners->len; i++)
            if (owners->items[i] == ty->a)
                return;
        vec_push(&c->arena, owners, ty->a);
        return;
    case TY_ARRAY: case TY_VECTOR: case TY_MATRIX:
        if (ty->flags & TYF_PLEN)
            generated_type_owners(c, (TypeId)ty->n, seen, owners, depth + 1);
        /* fall through */
    case TY_SLICE: case TY_VIEW: case TY_BORROW: case TY_OPTIONAL: case TY_RANGE: case TY_BUF: case TY_PTR:
    case TY_TILE: case TY_COMPLEX: case TY_DYN: case TY_ONCE_FN: case TY_SHARED:
        generated_type_owners(c, ty->a, seen, owners, depth + 1);
        return;
    case TY_ERRUNION:
        generated_type_owners(c, ty->a, seen, owners, depth + 1);
        generated_type_owners(c, (TypeId)ty->n, seen, owners, depth + 1);
        return;
    case TY_TUPLE: case TY_FN: case TY_EXTFN: case TY_TARGS: case TY_IFACE: case TY_CLOSARG: case TY_CEXPR:
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            if ((ty->kind != TY_FN && ty->kind != TY_EXTFN) || i == 0 || (i & 1))
                generated_type_owners(c, type_list(c, t)[i], seen, owners, depth + 1);
        return;
    case TY_STRUCT: case TY_ENUM: case TY_UNION: case TY_PAYLOAD: case TY_DISTINCT: {
        const Decl *dp = decl_get(c, ty->a);
        if (dp->generic) {
            for (uint32_t i = 0; i < decl_get(c, dp->generic)->ntparams; i++)
                generated_type_owners(c, dp->targs[i], seen, owners, depth + 1);
        } else {
            for (uint32_t i = 0; i < dp->ntparams; i++)
                generated_type_owners(c, type_param(c, ty->a, i), seen, owners, depth + 1);
        }
        return;
    }
    default:
        return;
    }
}

static TypeId generated_type_rebind(Compiler *c, const ResolveEnv *env, TypeId t)
{
    if (!env->generic || !type_is_open(c, t))
        return t;
    U32Map seen = { 0 };
    U32Vec owners = { 0 };
    generated_type_owners(c, t, &seen, &owners, 0);
    const Decl *target = decl_get(c, env->generic);
    for (uint32_t i = 0; i < owners.len; i++) {
        DeclId owner = owners.items[i];
        const Decl *source = decl_get(c, owner);
        TypeId *args = arena_alloc(&c->arena, (source->ntparams + 1) * sizeof *args);
        bool changed = false;
        for (uint32_t p = 0; p < source->ntparams; p++) {
            args[p] = type_param(c, owner, p);
            for (uint32_t q = 0; q < target->ntparams; q++) {
                if (source->tparams[p].name != target->tparams[q].name
                    || source->tparams[p].const_type != target->tparams[q].const_type)
                    continue;
                args[p] = env->subst ? env->subst[q] : type_param(c, env->generic, q);
                changed |= args[p] != type_param(c, owner, p);
                break;
            }
        }
        if (changed)
            t = type_subst(c, t, owner, args, source->ntparams);
    }
    return t;
}

/* Keep declared parameters and written fn/do signatures identical: a
 * `mut dyn I` parameter grants access to the interface's mut methods. */
static TypeId param_mode_type(Compiler *c, TypeId type, uint8_t mode)
{
    return mode == PM_MUT && type_kind(c, type) == TY_DYN
         ? type_dyn(c, type_elem(c, type), true) : type;
}

static TypeId resolve_node(Compiler *c, const ResolveEnv *env, const Ast *ast, NodeId node, int depth);

/* The type written at node. `c_void` is only ever the target of a
 * pointer (13.2), which resolves its target with resolve_node. */
static TypeId resolve(Compiler *c, const ResolveEnv *env, const Ast *ast, NodeId node, int depth)
{
    TypeId t = resolve_node(c, env, ast, node, depth);
    if (env->target && depth == 0)
        return t;
    if (t == TY_CVOID || (type_kind(c, t) == TY_DISTINCT && decl_get(c, type_get(c, t)->a)->base == TY_CVOID)) {
        diag_at(c, ast, node, "opaque-type-value", "`c_void` has no values: it is only the target of a pointer");
        return TY_ERROR;
    }
    return t;
}

static TypeId resolve_node(Compiler *c, const ResolveEnv *env, const Ast *ast, NodeId node, int depth)
{
    if (depth > 200) {
        diag_at(c, ast, node, "nesting-too-deep", "type is nested too deeply");
        return TY_ERROR;
    }
    const Node *n = ast_node(ast, node);
    switch (n->kind) {
    case N_NAME: {
        NameRef r = { NK_NONE, 0 };
        if (env->lookup_local)
            r = env->lookup_local(env->ctx, n->a);
        uint32_t ti;
        if (r.kind == NK_NONE && env_tparam(c, env, n->a, &ti)) {
            if (decl_get(c, env->generic)->tparams[ti].const_type) {
                diag_at(c, ast, node, "not-a-type", "`%s` is a constant parameter, not a type",
                        sym_text(&c->names, n->a));
                return TY_ERROR;
            }
            return env->subst ? env->subst[ti] : type_param(c, env->generic, ti);
        }
        if (r.kind == NK_NONE)
            r = lookup_file_name(c, env->file, n->a);
        if (r.kind == NK_DECL)
            note_use(c, ast, node, r.id);
        if (r.kind == NK_TYPE && c->files.items[env->file]->generated
            && !strncmp(sym_text(&c->names, n->a), "\001bhop_type_", 11))
            r.id = generated_type_rebind(c, env, r.id);
        return bare_type(c, ast, node, named_type(c, ast, node, r, n->a), env);
    }
    case N_MEMBER: {
        const Node *base = ast_node(ast, n->a);
        TypeId bt = TY_NONE;
        if (base->kind == N_NAME) {
            NameRef r = { NK_NONE, 0 };
            if (env->lookup_local)
                r = env->lookup_local(env->ctx, base->a);
            if (r.kind == NK_NONE)
                r = lookup_file_name(c, env->file, base->a);
            if (r.kind == NK_MODULE) {
                DeclId d = lookup_module_member(c, r.id, n->b, env->file, ast_span(ast, node));
                if (!d)
                    return TY_ERROR;
                note_use(c, ast, node, d);
                return bare_type(c, ast, node, named_type(c, ast, node, (NameRef){ NK_DECL, d }, n->b), env);
            }
            if (r.kind == NK_BUILTIN_NS) {
                NameRef u = lookup_universe(c, n->b);
                /* The generated `hash` methods (8.3) name std/hash's
                 * `Hasher` wherever the type is declared. */
                if (u.kind == NK_NONE && c->prog->hasher_decl && c->files.items[env->file]->generated
                    && !strcmp(sym_text(&c->names, n->b), "Hasher"))
                    u = (NameRef){ NK_DECL, c->prog->hasher_decl };
                if (u.kind == NK_NONE) {
                    diag_at(c, ast, node, "undefined-name", "`builtin` has no member `%s`",
                            sym_text(&c->names, n->b));
                    return TY_ERROR;
                }
                return named_type(c, ast, node, u, n->b);
            }
            if (r.kind == NK_NONE) {
                if (r.id == 0)
                    diag_at(c, ast, n->a, "undefined-name", "`%s` is not declared",
                            sym_text(&c->names, base->a));
                return TY_ERROR;
            }
            if (r.kind == NK_DECL)
                note_use(c, ast, n->a, r.id);
            bt = named_type(c, ast, n->a, r, base->a);
        } else if (base->kind == N_MEMBER) {
            bt = resolve(c, env, ast, n->a, depth + 1);
        }
        if (bt == TY_ERROR)
            return TY_ERROR;
        /* `E.Variant`: the payload struct of a payload variant (3.3). */
        if (bt && type_kind(c, bt) == TY_ENUM) {
            DeclId ed = type_decl(c, bt);
            int32_t v = decl_member_index(c, ed, n->b);
            if (v >= 0 && decl_variant(c, ed, (uint32_t)v)->payload && !decl_variant(c, ed, (uint32_t)v)->valued)
                return type_payload(c, ed, (uint32_t)v);
            if (v >= 0 && decl_variant(c, ed, (uint32_t)v)->valued) {
                diag_at(c, ast, node, "not-a-type", "`%s` is a value variant, not a type: its value has the type "
                        "in its parentheses (3.3)", sym_text(&c->names, n->b));
                return TY_ERROR;
            }
            if (v < 0) {
                diag_at(c, ast, node, "unknown-member", "`%s` has no variant `%s`", type_name(c, bt),
                        sym_text(&c->names, n->b));
                return TY_ERROR;
            }
        }
        /* A unit variant, or a member of a type that is not a variant, names
         * no type (3.3, 4.4). */
        diag_at(c, ast, node, "not-a-type", "`%s` is not a type", sym_text(&c->names, n->b));
        return TY_ERROR;
    }
    case N_PAREN:
        return resolve(c, env, ast, n->a, depth + 1);
    case N_TYPE_LEXICAL: {
        TypeId target = resolve(c, env, ast, n->a, depth + 1);
        if (target == TY_ERROR)
            return TY_ERROR;
        if (target == TY_VOID || target == TY_NEVER || type_po_bad(c, target, false)) {
            diag_at(c, ast, node, "lexical-reference-signature", "a scoped reference requires a storable referent");
            return TY_ERROR;
        }
        return type_borrow(c, target, (n->flags & NF_MUT) != 0);
    }
    case N_TYPE_OPTIONAL: {
        TypeId e = resolve(c, env, ast, n->a, depth + 1);
        return e == TY_ERROR ? TY_ERROR : type_optional(c, e);
    }
    case N_TYPE_ARRAY: {
        TypeId e = resolve(c, env, ast, n->b, depth + 1);
        if (!n->a)
            return e == TY_ERROR ? TY_ERROR : type_slice(c, e, (n->flags & NF_MUT) != 0);
        uint64_t len;
        const Node *ln = ast_node(ast, n->a);
        if (ln->kind == N_NAME && sym_len(&c->names, ln->a) == 1 && sym_text(&c->names, ln->a)[0] == '_') {
            /* `_` is a length only in an array literal (3.3, 5.8). */
            diag_at(c, ast, node, "cannot-infer-type",
                    "the length `_` is allowed only in an array literal; write the length");
            return TY_ERROR;
        }
        TypeId param = array_length_param(c, env, n->a);
        if (param != TY_NONE)
            return type_array_plen(c, e, param);
        if (mentions_tparam(c, env, ast, n->a, 0)) {
            TypeId count = param_count(c, env, n->a);
            if (!env->subst && type_kind(c, count) == TY_CONSTARG && e != TY_ERROR)    /* `[(N - N + 4)]u8` */
                return written_size(c, env, ast, node, type_array_plen(c, e, count));
            return type_array_plen(c, e, count);
        }
        bool ok = const_arg(c, env, n->a, NULL, &len);
        if (!ok || e == TY_ERROR)
            return TY_ERROR;
        return written_size(c, env, ast, node, type_array(c, e, len));
    }
    case N_TYPE_VIEW: {
        TypeId e = resolve(c, env, ast, n->a, depth + 1);
        uint64_t rank;
        if (!const_arg(c, env, n->b, NULL, &rank))
            return TY_ERROR;
        if (rank < 2) {
            diag_at(c, ast, node, "invalid-view-rank", "a view rank must be at least two");
            return TY_ERROR;
        }
        return e == TY_ERROR ? TY_ERROR : written_size(c, env, ast, node,
            type_view(c, e, rank, (n->flags & NF_MUT) != 0));
    }
    case N_UNARY:
        if (n->op == UOP_DEREF) {
            /* `*T` (3.8). */
            TypeId e = resolve_node(c, env, ast, n->a, depth + 1);
            return e == TY_ERROR ? TY_ERROR : type_ptr(c, e, false);
        }
        break;
    case N_TUPLE: {
        uint32_t len = ast_list_len(ast, n->a);
        if (len < 2)
            break;
        TypeId buf[64];
        TypeId *elems = len <= 64 ? buf : arena_alloc(&c->arena, len * sizeof *elems);
        bool err = false;
        for (uint32_t i = 0; i < len; i++) {
            elems[i] = resolve(c, env, ast, ast_list(ast, n->a)[i], depth + 1);
            err |= elems[i] == TY_ERROR;
        }
        return err ? TY_ERROR : written_size(c, env, ast, node, type_tuple(c, elems, len));
    }
    case N_TYPE_FN: {
        uint32_t len = ast_list_len(ast, n->a);
        TypeId *params = arena_alloc(&c->arena, (len + 1) * sizeof *params);
        uint8_t *modes = arena_alloc(&c->arena, len + 1);
        bool err = false;
        for (uint32_t i = 0; i < len; i++) {
            const Node *fp = ast_node(ast, ast_list(ast, n->a)[i]);
            params[i] = resolve(c, env, ast, fp->b, depth + 1);
            modes[i] = fp->flags & NF_MUT ? PM_MUT : fp->flags & NF_MOVE ? PM_MOVE : fp->flags & NF_OUT ? PM_OUT : PM_BORROW;
            params[i] = param_mode_type(c, params[i], modes[i]);
            err |= params[i] == TY_ERROR;
            /* A function type's parameters take modes, not reference
             * types, as declared parameters do (4.2). */
            if (params[i] != TY_ERROR && !env->subst && type_top_ref(c, params[i]))
                diag_at(c, ast, fp->b, "reference-parameter",
                        "a function type's parameter cannot have a type that holds a reference (`%s`)",
                        type_name(c, params[i]));
            /* A pure closure writes nothing it is given (3.7, 14.1). */
            if ((n->flags & NF_PURE) && !env->subst && params[i] != TY_ERROR
                && (modes[i] == PM_MUT || type_grants_mut(c, params[i])))
                diag_at(c, ast, ast_list(ast, n->a)[i], "impure-operation",
                        "a `pure fn` type has no `mut` parameter and no parameter that grants mutable access");
        }
        TypeId ret = n->b ? resolve(c, env, ast, n->b, depth + 1) : TY_VOID;
        if (err || ret == TY_ERROR)
            return TY_ERROR;
        if (n->flags & NF_EXTERN) {
            /* A C function pointer (13.2), of C-compatible types. */
            if (!env->subst) {
                for (uint32_t i = 0; i < len; i++)
                    require_c_compatible(c, env->file, ast, ast_node(ast, ast_list(ast, n->a)[i])->b, params[i],
                                         false, false);
                if (n->b)
                    require_c_compatible(c, env->file, ast, n->b, ret, true, false);
            }
            return type_extfn(c, ret, params, len);
        }
        TypeId ft = type_fn(c, ret, params, modes, len);
        if (n->flags & NF_ONCE) return type_once_fn(c, ft);
        return nf_purity(n->flags) ? type_fn_with_purity(c, ft, nf_purity(n->flags)) : ft;
    }
    case N_INDEX:
        return written_size(c, env, ast, node, resolve_applied(c, env, ast, node, depth));
    case N_TYPE_ERROR_UNION: {
        TypeId v = resolve(c, env, ast, n->a, depth + 1);
        TypeId e = resolve(c, env, ast, n->b, depth + 1);
        if (v == TY_ERROR || e == TY_ERROR)
            return TY_ERROR;
        if (type_kind(c, e) == TY_ERRUNION) {
            /* Only through an alias: `!` does not nest in the grammar (9.1). */
            diag_at(c, ast, n->b, "error-union-error-type",
                    "the error type of an error union cannot itself be an error union");
            return TY_ERROR;
        }
        if (e == TY_VOID || e == TY_NEVER) {
            /* These types have no error value to represent. */
            not_implemented(c, ast, n->b, "this error type");
            return TY_ERROR;
        }
        return type_errunion(c, v, e);
    }
    case N_TYPE_SHARED: {
        /* `shared T`, `shared dyn I`, `shared fn(A) R` (3.5, 3.7). */
        TypeId t = resolve(c, env, ast, n->a, depth + 1);
        if (t == TY_ERROR)
            return TY_ERROR;
        if (!ref_target_ok(c, env, ast, node, t))
            return TY_ERROR;
        return type_shared(c, t);
    }
    case N_TYPE_DYN: {
        TypeId it = resolve_bound(c, env, n->a);
        if (it == TY_ERROR)
            return TY_ERROR;
        if (type_kind(c, it) != TY_IFACE) {
            diag_at(c, ast, n->a, "not-an-interface", "`%s` is not an interface", type_name(c, it));
            return TY_ERROR;
        }
        require_dyn_compatible(c, env->file, n->a, it);
        return type_dyn(c, it, (n->flags & NF_MUT) != 0);
    }
    case N_TYPE_PTR_CONST: {
        TypeId e = resolve_node(c, env, ast, n->a, depth + 1);
        return e == TY_ERROR ? TY_ERROR : type_ptr(c, e, true);
    }
    case N_SELF_TYPE:
        /* The conforming type in an interface, the owner in a method or
         * associated function (4.3, 8.1). */
        if (env->self_type && env->subst && env->generic)
            return type_subst(c, env->self_type, env->generic, env->subst, decl_get(c, env->generic)->ntparams);
        if (env->self_type)
            return env->self_type;
        diag_at(c, ast, node, "self-outside-method", "`Self` names the type of a method, an associated "
                "function or an interface; here there is none");
        return TY_ERROR;
    case N_TYPE_BLOCK: {
        /* `do(A, mut B)` (3.7, 5.15): the parameters take modes as a
         * function type's do; a call of the block gives a `bool`. */
        uint32_t len = ast_list_len(ast, n->a);
        TypeId *params = arena_alloc(&c->arena, (len + 1) * sizeof *params);
        uint8_t *modes = arena_alloc(&c->arena, len + 1);
        bool err = false;
        for (uint32_t i = 0; i < len; i++) {
            const Node *fp = ast_node(ast, ast_list(ast, n->a)[i]);
            params[i] = resolve(c, env, ast, fp->b, depth + 1);
            modes[i] = fp->flags & NF_MUT ? PM_MUT : fp->flags & NF_MOVE ? PM_MOVE : fp->flags & NF_OUT ? PM_OUT : PM_BORROW;
            params[i] = param_mode_type(c, params[i], modes[i]);
            err |= params[i] == TY_ERROR;
        }
        if (err)
            return TY_ERROR;
        return type_block(c, params, modes, len);
    }
    default:
        break;
    }
    diag_at(c, ast, node, "type-mismatch", "this is not a type");
    return TY_ERROR;
}

/* The misplaced parameter-only types in written type t at node (3.6),
 * each reported at its own part, also one inside another: t itself where
 * it is not `allowed` (the whole type of a parameter), then its parts.
 * The written form is followed where it shows t's parts; where it does
 * not (an alias, a generic type's own fields), what t holds is reported
 * at node, where an alias is used (3.3). The type arguments of a written
 * generic type are walked where they are resolved (resolve_targs). True
 * if anything was reported. */
static bool po_parts(Compiler *c, const Ast *ast, NodeId node, TypeId t, int depth);

bool po_walk(Compiler *c, const Ast *ast, NodeId node, TypeId t, bool allowed, const char *pos, int depth)
{
    if (!t || t == TY_ERROR || !node || depth > 200)
        return false;
    while (ast_node(ast, node)->kind == N_PAREN)
        node = ast_node(ast, node)->a;
    bool bad = false;
    if (type_is_param_only(c, t)) {
        if (!allowed)
            bad = po_report(c, ast, node, t, pos);
        return po_parts(c, ast, node, t, depth) || bad;
    }
    const Node *n = ast_node(ast, node);
    const Type *ty = type_get(c, t);
    switch (ty->kind) {
    case TY_OPTIONAL:
        if (n->kind == N_TYPE_OPTIONAL)
            return po_walk(c, ast, n->a, ty->a, false, "an element of an optional", depth + 1);
        break;
    case TY_ARRAY:
        if (n->kind == N_TYPE_ARRAY && n->a)
            return po_walk(c, ast, n->b, ty->a, false, "an element of an array", depth + 1);
        break;
    case TY_PTR:
        if ((n->kind == N_UNARY && n->op == UOP_DEREF) || n->kind == N_TYPE_PTR_CONST)
            return po_walk(c, ast, n->a, ty->a, false, "the target of a pointer", depth + 1);
        break;
    case TY_ERRUNION:
        if (n->kind == N_TYPE_ERROR_UNION) {
            bad = po_walk(c, ast, n->a, ty->a, false, "part of an error union", depth + 1);
            return po_walk(c, ast, n->b, (TypeId)ty->n, false, "part of an error union", depth + 1) || bad;
        }
        break;
    case TY_TUPLE:
        if (n->kind == N_TUPLE && ast_list_len(ast, n->a) == type_list_len(c, t)) {
            for (uint32_t i = 0; i < type_list_len(c, t); i++)
                bad |= po_walk(c, ast, ast_list(ast, n->a)[i], type_list(c, t)[i], false, "an element of a tuple",
                               depth + 1);
            return bad;
        }
        break;
    case TY_ONCE_FN:
        return po_parts(c, ast, node, ty->a, depth + 1);
    case TY_SHARED:
        if (n->kind == N_TYPE_SHARED) {
            /* `shared fn(A) R` and `shared dyn I` hold one behind a
             * handle (3.7, 8.6). */
            TypeKind k = type_kind(c, ty->a);
            if (k == TY_FN || k == TY_DYN)
                return po_parts(c, ast, n->a, ty->a, depth + 1);
            return po_walk(c, ast, n->a, ty->a, false, "the target of `shared`", depth + 1);
        }
        break;
    default:
        break;
    }
    /* Not shown by the written form. */
    if (type_po_bad(c, t, true))
        return po_report(c, ast, node, t, pos);
    return false;
}

static bool po_parts(Compiler *c, const Ast *ast, NodeId node, TypeId t, int depth)
{
    while (ast_node(ast, node)->kind == N_PAREN)
        node = ast_node(ast, node)->a;
    const Node *n = ast_node(ast, node);
    const Type *ty = type_get(c, t);
    bool bad = false;
    switch (ty->kind) {
    case TY_SLICE:
        if (n->kind == N_TYPE_ARRAY && !n->a)
            return po_walk(c, ast, n->b, ty->a, false, "an element of a slice", depth + 1);
        break;
    case TY_VIEW:
        if (n->kind == N_TYPE_VIEW)
            return po_walk(c, ast, n->a, ty->a, false, "an element of a view", depth + 1);
        break;
    case TY_FN:
        if ((n->kind == N_TYPE_FN || n->kind == N_TYPE_BLOCK)
            && ast_list_len(ast, n->a) == type_fn_param_count(c, t)) {
            for (uint32_t i = 0; i < type_fn_param_count(c, t); i++) {
                NodeId pn = ast_node(ast, ast_list(ast, n->a)[i])->b;
                TypeId p = type_fn_param(c, t, i);
                ParamMode m = type_fn_param_mode(c, t, i);
                bad |= po_walk(c, ast, pn, p, true, "a parameter", depth + 1);
                /* Read-only, except `mut dyn I` (3.6, 4.2). */
                if (m != PM_BORROW && type_is_param_only(c, p) && !(m == PM_MUT && type_kind(c, p) == TY_DYN))
                    bad |= po_report(c, ast, pn, p, m == PM_MUT ? "a `mut` parameter" : "a `move` parameter");
            }
            if (n->kind == N_TYPE_FN && n->b)
                bad |= po_walk(c, ast, n->b, type_fn_ret(c, t), false, "a result", depth + 1);
            return bad;
        }
        break;
    default:
        break;
    }
    if (type_po_bad(c, t, true))
        return po_report(c, ast, node, t, "part of another type");
    return false;
}

TypeId resolve_type(Compiler *c, const ResolveEnv *env, NodeId node)
{
    uint32_t lanes = c->lane_errors, counts = c->count_errors;
    TypeId t = resolve(c, env, file_ast(c, env->file), node, 0);
    if (c->lane_errors != lanes && !env->subst) {
        /* A generic type instantiated with a lane count outside 2 to 64
         * (8.4), reported at the type that instantiates it. */
        c->lane_errors = lanes;
        c->count_errors = counts;
        diag_at(c, file_ast(c, env->file), node, "invalid-builtin-type-argument", "%s", LANE_ERROR_TEXT);
        return TY_ERROR;
    }
    if (c->count_errors != counts && !env->subst) {
        /* A count computed for an instantiation that overflows (8.4). */
        c->count_errors = counts;
        diag_at(c, file_ast(c, env->file), node, "constant-overflow", "%s", COUNT_ERROR_TEXT);
        return TY_ERROR;
    }
    if (type_depth(c, t) > TYPE_MAX_DEPTH && !env->subst) {
        diag_at(c, file_ast(c, env->file), node, "type-too-deep",
                "this type is deeper than %d (3.10)", TYPE_MAX_DEPTH);
        return TY_ERROR;
    }
    if (type_parts(c, t) > TYPE_MAX_PARTS && !env->subst) {
        diag_at(c, file_ast(c, env->file), node, "type-too-complex",
                "this type is larger than 4,096 parts (3.10)");
        return TY_ERROR;
    }
    /* A parameter-only type inside t (3.6); t itself may be one only as
     * a parameter, which its position checks (po_check). An alias is
     * checked where it is used, not in its declaration (3.3). */
    if (!env->subst && !c->prog->alias_depth && t != TY_ERROR && type_po_bad(c, t, true)
        && po_walk(c, file_ast(c, env->file), node, t, true, "part of another type", 0)
        && !type_is_param_only(c, t))
        return TY_ERROR;
    /* A use of the generic types it holds, outside every generic body or
     * naming no type parameter (8.4); an alias's are its uses' (3.3). */
    if (!env->subst && !c->prog->alias_depth)
        inst_root_type(c, env->file, node, t);
    return t;
}

bool po_report(Compiler *c, const Ast *ast, NodeId node, TypeId t, const char *pos)
{
    if (t)
        diag_at(c, ast, node, "parameter-only-type",
                "a slice, a view, `dyn I`, a `fn` type and `Scope` are the types of parameters "
                "only, so `%s` cannot be %s (3.6)", type_name(c, t), pos);
    else
        diag_at(c, ast, node, "parameter-only-type",
                "a slice, a view, `dyn I`, a `fn` type and `Scope` are the types of parameters "
                "only, so this cannot be %s (3.6)", pos);
    return true;
}

bool po_param_mode(Compiler *c, const Ast *ast, NodeId node, TypeId t, ParamMode mode)
{
    if (mode == PM_BORROW || !t || t == TY_ERROR || !type_is_param_only(c, t)
        || (mode == PM_MUT && type_kind(c, t) == TY_DYN))
        return false;
    return po_report(c, ast, node, t, mode == PM_MUT ? "a `mut` parameter" : "a `move` parameter");
}

bool po_check(Compiler *c, const Ast *ast, NodeId node, TypeId t, bool param, const char *pos)
{
    if (!t || t == TY_ERROR || !type_po_bad(c, t, param))
        return false;
    return po_report(c, ast, node, t, pos);
}

static TypeId resolve_in_file(Compiler *c, uint32_t file, NodeId node)
{
    ResolveEnv env = { .file = file };
    return resolve_type(c, &env, node);
}

/* Aliases resolve on first use, since one may name another declared later.
 * A cycle of aliases has no type: `recursive-struct` on every alias of the
 * cycle (3.3), which are the aliases on the resolution stack from the one
 * met again to the top. */
static TypeId resolve_refinement_decl(Compiler *c, DeclId d, TypeId t, NodeId pred, bool is_distinct)
{
    Decl *dp = decl_get(c, d);
    const Ast *ast = file_ast(c, dp->file);
    c->prog->has_refinements = true;
    if (t == TY_ERROR)
        return TY_ERROR;
    if (!is_distinct && type_kind(c, t) == TY_SLICE) {
        IntegerInterval bounds;
        IntegerInterval dom = ii_domain(c, TY_I64);
        dom.lo = 0;
        if (!predicate_bounds(c, ast, pred, dom, 0, 1, &bounds) || bounds.lo > bounds.hi || bounds.lo < 0) {
            diag_at(c, ast, pred, "invalid-refinement", "invalid slice length refinement predicate");
            return TY_ERROR;
        }
        /* Intersect with any existing minimum length on base slice. */
        if (type_get(c, t)->n > 0) {
            IntegerInterval base_iv = dom;
            base_iv.lo = (__int128)type_get(c, t)->n;
            bounds = ii_intersect(bounds, base_iv);
            if (bounds.lo > bounds.hi) {
                diag_at(c, ast, pred, "invalid-refinement", "unsatisfiable slice length refinement predicate");
                return TY_ERROR;
            }
        }
        dp = decl_get(c, d);
        dp->refinement = bounds;
        dp->is_refinement = true;
        return type_slice_min(c, type_elem(c, t), (type_get(c, t)->flags & TYF_MUT) != 0, (uint64_t)bounds.lo);
    }
    if (dp->ntparams) {
        diag_at(c, ast, pred, "invalid-refinement", "generic type cannot carry a refinement predicate");
        return TY_ERROR;
    }
    TypeId u = type_underlying(c, t);
    IntegerInterval dom = ii_domain(c, u);
    if (dom.base != TY_NONE) {
        IntegerInterval bounds;
        if (!predicate_bounds(c, ast, pred, dom, 0, 0, &bounds)) {
            diag_at(c, ast, pred, "invalid-refinement", "invalid integer refinement predicate");
            return TY_ERROR;
        }
        IntegerInterval parent = type_refinement(c, t);
        if (parent.base != TY_NONE && parent.base == dom.base)
            bounds = ii_intersect(parent, bounds);
        if (bounds.lo > bounds.hi) {
            diag_at(c, ast, pred, "invalid-refinement", "unsatisfiable integer refinement predicate");
            return TY_ERROR;
        }
        dp = decl_get(c, d);
        dp->kind = DK_DISTINCT;
        dp->base = t;
        dp->refinement = bounds;
        dp->is_refinement = true;
        dp->transparent_refinement = !is_distinct;
        if (!dp->type)
            dp->type = type_nominal(c, TY_DISTINCT, d);
        return dp->type;
    }
    if (u == TY_STR) {
        IntegerInterval bounds;
        IntegerInterval str_dom = ii_domain(c, TY_I64);
        str_dom.lo = 0;
        if (!predicate_bounds(c, ast, pred, str_dom, 0, 2, &bounds) || bounds.lo > bounds.hi) {
            diag_at(c, ast, pred, "invalid-refinement", "invalid `str` refinement predicate");
            return TY_ERROR;
        }
        bounds.base = TY_STR;
        dp = decl_get(c, d);
        dp->kind = DK_DISTINCT;
        dp->base = t;
        dp->refinement = bounds;
        dp->is_refinement = true;
        dp->transparent_refinement = !is_distinct;
        if (!dp->type)
            dp->type = type_nominal(c, TY_DISTINCT, d);
        return dp->type;
    }
    if (type_kind(c, u) == TY_STRUCT) {
        RecordRules rules = { 0 };
        if (!parse_record_rule(c, ast, pred, 0, &rules)) {
            diag_at(c, ast, pred, "invalid-refinement", "invalid record refinement predicate");
            return TY_ERROR;
        }
        dp = decl_get(c, d);
        dp->kind = DK_DISTINCT;
        dp->base = t;
        dp->record_rules = rules;
        dp->is_refinement = true;
        dp->transparent_refinement = false;
        if (!dp->type)
            dp->type = type_nominal(c, TY_DISTINCT, d);
        return dp->type;
    }
    diag_at(c, ast, pred, "invalid-refinement", "refinement predicates are only supported on integers, `str`, slices, and structs");
    return TY_ERROR;
}

static DeclId alias_target_decl(Compiler *c, uint32_t file, NodeId ty_node)
{
    const Ast *ast = file_ast(c, file);
    const Node *n = ast_node(ast, ast_unparen(ast, ty_node));
    if (n->kind == N_NAME) {
        NameRef r = lookup_file_name(c, file, n->a);
        if (r.kind == NK_DECL)
            return r.id;
    } else if (n->kind == N_MEMBER) {
        const Node *base = ast_node(ast, ast_unparen(ast, n->a));
        if (base->kind == N_NAME) {
            NameRef r = lookup_file_name(c, file, base->a);
            if (r.kind == NK_MODULE) {
                uint32_t d = 0;
                if (u32map_get(&module_get(c, r.id)->names, n->b, &d))
                    return d;
            }
        }
    }
    return 0;
}

DeclId refinement_type_decl(Compiler *c, uint32_t file, NodeId ty_node)
{
    if (!ty_node)
        return 0;
    DeclId d = alias_target_decl(c, file, ty_node);
    if (d && decl_get(c, d)->is_refinement)
        return d;
    return 0;
}

static TypeId resolve_alias(Compiler *c, DeclId d)
{
    Program *p = c->prog;
    Decl *dp = decl_get(c, d);
    if (dp->state == DS_RESOLVED)
        return dp->type;
    const Ast *ast = file_ast(c, dp->file);
    if (dp->state == DS_RESOLVING) {
        uint32_t from = p->alias_depth;
        while (from > 0 && p->alias_stack[from - 1] != d)
            from--;
        if (from > 0)
            from--;
        for (uint32_t i = from; i < p->alias_depth; i++) {
            Decl *ap = decl_get(c, p->alias_stack[i]);
            diag_at(c, file_ast(c, ap->file), ap->node, "recursive-struct",
                    "type alias `%s` is part of a cycle of aliases", sym_text(&c->names, ap->name));
            ap->type = TY_ERROR;
            ap->state = DS_RESOLVED;
        }
        return TY_ERROR;
    }
    if (p->alias_depth > 100) {
        diag_at(c, ast, dp->node, "nesting-too-deep", "type aliases are nested too deeply");
        return TY_ERROR;
    }
    dp->state = DS_RESOLVING;
    p->alias_stack[p->alias_depth++] = d;
    TypeRecord tr = ast_type_record(ast, dp->node);
    ListId gl = tr.generics;
    NodeId pred = tr.conformance;
    if (ast_list_len(ast, gl) && !dp->tparams)
        resolve_tparams(c, d, 0, gl);
    ResolveEnv env = { .file = decl_get(c, d)->file, .generic = decl_get(c, d)->ntparams ? d : 0 };
    TypeId t = resolve_type(c, &env, ast_node(ast, dp->node)->b);
    p->alias_depth--;
    dp = decl_get(c, d);
    if (dp->state == DS_RESOLVING) {
        if (pred) {
            t = resolve_refinement_decl(c, d, t, pred, false);
        } else if (type_kind(c, t) == TY_SLICE) {
            DeclId td = alias_target_decl(c, dp->file, ast_node(ast, dp->node)->b);
            if (td && decl_get(c, td)->kind == DK_ALIAS && decl_get(c, td)->refinement.base == TY_I64) {
                dp = decl_get(c, d);
                dp->refinement = decl_get(c, td)->refinement;
                dp->is_refinement = true;
            }
        }
        dp = decl_get(c, d);
        dp->type = t;
        dp->state = DS_RESOLVED;
    }
    if (c->prog->inst_pending.len)
        instantiate_pending(c);
    return decl_get(c, d)->type;
}

/* ---- Resolving signatures --------------------------------------------------- */

static void resolve_fields(Compiler *c, DeclId d, uint32_t first, uint32_t count)
{
    uint32_t file = decl_get(c, d)->file;
    ResolveEnv env = { .file = file, .generic = decl_get(c, d)->ntparams ? d : 0 };
    for (uint32_t i = 0; i < count; i++) {
        Field *f = &c->prog->fields.items[first + i];
        const Ast *ast = file_ast(c, file);
        NodeId at = ast_node(ast, f->node)->b;
        TypeId t = resolve_type(c, &env, at);
        if (t != TY_ERROR && type_is_scoped(c, t) && f->default_value) {
            diag_at(c, ast, at, "lexical-reference-signature", "a scoped field cannot have a default value");
            t = TY_ERROR;
        }
        c->prog->fields.items[first + i].type = t;
    }
}

/* The signature of `@export` function d (13.5), whose parameters are the
 * last ones in Program.params: C-compatible types, passed by value. Exporting a
 * method or generic function is not yet implemented. */
static void check_export_signature(Compiler *c, DeclId d, const Ast *ast, FnRecord r, TypeId ret)
{
    const Decl *dp = decl_get(c, d);
    uint32_t np = ast_list_len(ast, r.params);
    const Param *ps = c->prog->params.items + c->prog->params.len - np;
    bool invalid_mode = false;
    for (uint32_t i = 0; i < np; i++) {
        if (ps[i].mode != PM_BORROW) {
            diag_at(c, ast, ps[i].node, "invalid-extern", "C parameters are passed by value");
            invalid_mode = true;
        }
    }
    if (dp->owner || dp->ntparams) {
        if (!invalid_mode)
            not_implemented(c, ast, dp->node, dp->owner ? "exporting a method" : "exporting a generic function");
        return;
    }
    for (uint32_t i = 0; i < np; i++) {
        if (ps[i].mode != PM_BORROW) continue;
        const Node *pn = ast_node(ast, ps[i].node);
        require_c_compatible(c, dp->file, ast, pn->b, ps[i].type, false, false);
    }
    if (r.return_type)
        require_c_compatible(c, dp->file, ast, r.return_type, ret, true, false);
}

static bool kernel_extern_scalar(TypeId t)
{
    return t == TY_I8 || t == TY_U8 || t == TY_I16 || t == TY_U16 || t == TY_F16 || t == TY_BF16 ||
           t == TY_U32 || t == TY_I32 || t == TY_F32 || t == TY_U64 || t == TY_I64 || t == TY_F64 || t == TY_USIZE;
}

static bool kernel_extern_value(Compiler *c, TypeId t, bool parameter)
{
    TypeKind k = type_kind(c, t);
    if (k == TY_TILE) {
        TypeId e = type_elem(c, t);
        uint32_t m = type_tile_rows(c, t), n = type_tile_cols(c, t);
        if (e == TY_I8 && m == 16 && n == 32) return true;
        if (n != 8 && n != 16) return false;
        if (e == TY_I8) return m == 16 || m == 32;
        return m == 16 && (e == TY_F16 || e == TY_F32 || e == TY_I32);
    }
    if (parameter && k == TY_SLICE) {
        t = type_elem(c, t);
        k = type_kind(c, t);
    }
    return kernel_extern_scalar(t) || (k == TY_VECTOR && kernel_extern_scalar(type_elem(c, t)));
}

/* The signature of `extern fn` d (13.4), whose parameters are the last
 * ones in Program.params: no modes, C-compatible types. The parser
 * gives it no type parameters and no receiver. */
static void check_extern_signature(Compiler *c, DeclId d, const Ast *ast, FnRecord r, TypeId ret)
{
    const Decl *dp = decl_get(c, d);
    uint32_t np = ast_list_len(ast, r.params);
    const Param *ps = c->prog->params.items + c->prog->params.len - np;

    uint32_t flags = ast_node(ast, dp->node)->flags;
    if (flags & NF_KERNEL) {
        bool valid = !(flags & NF_VARIADIC) && (ret == TY_VOID || kernel_extern_value(c, ret, false));
        bool tile_sig = type_kind(c, ret) == TY_TILE;
        for (uint32_t i = 0; i < np; i++) {
            valid &= ps[i].mode == PM_BORROW && kernel_extern_value(c, ps[i].type, true);
            tile_sig |= type_kind(c, ps[i].type) == TY_TILE;
        }
        if (tile_sig && !(dp->attrs & DA_KERNEL_SG)) valid = false;
        if (!valid) diag_at(c, ast, dp->node, "invalid-extern", "expected fixed numeric or vector values, borrowed slice arguments or void result; tiles require @subgroup and a supported matrix fragment shape");
        return;
    }
    for (uint32_t i = 0; i < np; i++) {
        if (ps[i].mode != PM_BORROW) {
            diag_at(c, ast, ps[i].node, "invalid-extern",
                    "a parameter of an `extern fn` has no mode: C takes every argument by value");
            continue;
        }
        const Node *pn = ast_node(ast, ps[i].node);
        require_c_compatible(c, dp->file, ast, pn->b, ps[i].type, false, true);
    }
    if (r.return_type)
        require_c_compatible(c, dp->file, ast, r.return_type, ret, true, true);
}

static void eval_workgroup_size(Compiler *c, DeclId d)
{
    Decl *dp = decl_get(c, d);
    if (!dp->item)
        return;
    const Ast *ast = file_ast(c, dp->file);
    const Node *it = ast_node(ast, dp->item);
    if ((ast_node(ast, it->b)->flags & NF_KERNEL) == 0)
        return;
    for (uint32_t i = 0; i < ast_list_len(ast, it->a); i++) {
        NodeId an = ast_list(ast, it->a)[i];
        const Node *a = ast_node(ast, an);
        if (attr_index(c, ast, an) < 0 || strcmp(sym_text(&c->names, ast_list(ast, a->a)[0]), "workgroup_size") != 0)
            continue;
        uint32_t nargs = (a->flags & NF_HAS_ARGS) ? ast_list_len(ast, a->b) : 0;
        if (nargs != 1 && nargs != 2)
            return;
        const uint32_t *args = ast_list(ast, a->b);
        uint64_t v0 = 0, v1 = 0;
        if (!check_array_length(c, dp->file, args[0], "invalid-attribute-argument", &v0))
            return;
        if (v0 == 0 || v0 > 1024) {
            diag_at(c, ast, args[0], "invalid-attribute-argument",
                    "`@workgroup_size` max_threads %llu must be in 1..1024", (unsigned long long)v0);
            return;
        }
        if (nargs == 2) {
            if (!check_array_length(c, dp->file, args[1], "invalid-attribute-argument", &v1))
                return;
            if (v1 == 0 || v1 > 32) {
                diag_at(c, ast, args[1], "invalid-attribute-argument",
                        "`@workgroup_size` min_blocks %llu must be in 1..32", (unsigned long long)v1);
                return;
            }
        }
        dp = decl_get(c, d);
        dp->wg_max_threads = (uint32_t)v0;
        dp->wg_min_blocks = (uint32_t)v1;
        return;
    }
}

static void resolve_fn(Compiler *c, DeclId d)
{
    Decl *dp = decl_get(c, d);
    const Ast *ast = file_ast(c, dp->file);
    FnRecord r = ast_fn_record(ast, dp->node);
    DeclId owner = dp->owner;
    bool in_iface = owner && decl_get(c, owner)->kind == DK_INTERFACE;
    if (r.specialization) {
        DeclId primary = dp->specialization_of;
        if (!primary) {
            diag_at(c, ast, dp->node, "invalid-specialization", "a specialization needs a generic primary");
            dp->type = TY_ERROR;
            return;
        }
        program_resolve_decl(c, primary);
        uint32_t n = decl_get(c, primary)->ntparams;
        TypeId *args = arena_alloc(&c->arena, (n + 1) * sizeof *args);
        ResolveEnv key_env = { .file = dp->file };
        if (decl_get(c, primary)->type == TY_ERROR
            || !resolve_type_args(c, &key_env, r.specialization, primary, 0, args)) {
            decl_get(c, d)->type = TY_ERROR;
            return;
        }
        decl_get(c, d)->specialization_key = type_targs(c, args, n);
    }
    resolve_tparams(c, d, r.receiver_generics, r.generics);
    if (!in_iface) {
        if (decl_get(c, d)->type == TY_ERROR)
            return;
        if (owner && !ast_list_len(ast, r.receiver_generics) && decl_get(c, owner)->ntparams
            && !r.specialization) {
            if (dp->specialization_of) {
                diag_at(c, ast, dp->node, "invalid-specialization", "write the complete key after the method's name");
                dp->type = TY_ERROR;
                return;
            }
            const Decl *op = decl_get(c, owner);
            diag_at(c, ast, dp->node, "type-argument-count", "`%s` takes %u type argument%s: write `fn %s[...].%s`",
                    sym_text(&c->names, op->name), op->ntparams, op->ntparams == 1 ? "" : "s",
                    sym_text(&c->names, op->name), sym_text(&c->names, dp->name));
            decl_get(c, d)->type = TY_ERROR;
            return;
        }
    }
    dp = decl_get(c, d);
    ResolveEnv env = { .file = dp->file };
    if (in_iface) {
        env.generic = d;
        env.self_type = owner_self_type(c, d, owner);
    } else if (dp->ntparams) {
        env.generic = d;
    }
    if (owner && !in_iface)
        env.self_type = owner_self_type(c, d, owner);
    uint32_t np = ast_list_len(ast, r.params);
    Param *params = arena_alloc(&c->arena, (np + 1) * sizeof *params);
    TypeId *types = arena_alloc(&c->arena, (np + 1) * sizeof *types);
    uint8_t *modes = arena_alloc(&c->arena, np + 1);
    bool err = false;
    for (uint32_t i = 0; i < np; i++) {
        NodeId pn = ast_list(ast, r.params)[i];
        const Node *pnode = ast_node(ast, pn);
        Param prm = { 0 };
        prm.node = pn;
        prm.name = pnode->a;
        prm.mode = pnode->flags & NF_MUT ? PM_MUT : pnode->flags & NF_MOVE ? PM_MOVE : pnode->flags & NF_OUT ? PM_OUT : PM_BORROW;
        if (pnode->flags & NF_SELF) {
            prm.is_self = true;
            prm.type = owner ? owner_self_type(c, d, owner) : TY_ERROR;
            if (!owner)
                diag_at(c, ast, pn, "self-outside-method", "`self` outside a method");
        } else if (pnode->flags & NF_PACK) {
            /* `args: ..dyn I` (4.2): a `[]dyn I`, last. */
            prm.pack = true;
            if (i + 1 != np)
                diag_at(c, ast, pn, "argument-pack-not-last", "only the last parameter can be an argument pack");
            TypeId it = resolve_bound(c, &env, pnode->b);
            if (it != TY_ERROR && type_kind(c, it) != TY_IFACE) {
                diag_at(c, ast, pnode->b, "not-an-interface", "`%s` is not an interface", type_name(c, it));
                it = TY_ERROR;
            }
            if (it != TY_ERROR)
                require_dyn_compatible(c, decl_get(c, d)->file, pnode->b, it);
            prm.type = it == TY_ERROR ? TY_ERROR : type_slice(c, type_dyn(c, it, false), false);
        } else {
            prm.type = resolve_type(c, &env, pnode->b);
            /* A `&T` / `&mut T` parameter passes the reference pointer itself. */
            if (prm.type != TY_ERROR && type_kind(c, prm.type) == TY_BORROW && prm.mode == PM_BORROW)
                prm.mode = PM_MOVE;
            /* A `scoped` type parameter may appear only as a whole read or `mut` parameter (7.10, 8.4). */
            if (prm.type != TY_ERROR && type_has_scoped_param(c, prm.type)
                && (!type_is_scoped_param(c, prm.type) || prm.mode == PM_MOVE)) {
                diag_at(c, ast, pnode->b, "lexical-reference-signature",
                        "a `scoped` type parameter can only appear as a whole read or `mut` parameter");
                prm.type = TY_ERROR;
            }
            prm.type = param_mode_type(c, prm.type, prm.mode);
            /* A parameter-only type is read-only, except `mut dyn I`
             * (3.6, 4.2). */
            po_param_mode(c, ast, pnode->b, prm.type, prm.mode);
            /* A block parameter is the last one (4.2, 5.15). */
            if (type_is_block(c, prm.type) && i + 1 != np)
                diag_at(c, ast, pn, "block-parameter-not-last",
                        "a block parameter must be the function's last parameter");
        }
        /* A pure function writes nothing it is given, with a body or
         * without one, as an interface method (14.1). */
        if ((ast_node(ast, dp->node)->flags & NF_PURE) && prm.type != TY_ERROR
            && (prm.mode == PM_MUT || type_grants_mut(c, prm.type)))
            diag_at(c, ast, pn, "impure-operation", "a `pure fn` has no `mut` %s and no parameter that grants "
                    "mutable access; declare it `hermetic` to change its `mut` inputs",
                    prm.is_self ? "receiver" : "parameter");
        err |= prm.type == TY_ERROR;
        types[i] = prm.type;
        modes[i] = (uint8_t)prm.mode;
        params[i] = prm;
    }
    TypeId ret = r.return_type ? resolve_type(c, &env, r.return_type) : TY_VOID;
    if (ret != TY_ERROR && type_has_scoped_param(c, ret)) {
        diag_at(c, ast, r.return_type, "lexical-reference-signature",
                "a `scoped` type parameter cannot appear in a return type");
        ret = TY_ERROR;
    }
    if (owner && type_is_scoped(c, decl_get(c, owner)->type)
        && !strcmp(sym_text(&c->names, dp->name), "drop")) {
        diag_at(c, ast, dp->node, "drop-not-allowed", "a scoped type cannot define `drop`");
        ret = TY_ERROR;
    }
    if (r.return_type && po_check(c, ast, r.return_type, ret, false, "a result"))
        ret = TY_ERROR;
    /* Resolving a parameter/result may resolve another interface method.
     * Append this signature's parameters only after all nested work. */
    uint32_t first = c->prog->params.len;
    for (uint32_t i = 0; i < np; i++)
        vec_push(&c->arena, &c->prog->params, params[i]);
    /* Validate slice parameter `where` length contracts for unsatisfiable intersections. */
    {
        IntegerInterval *pbounds = np ? arena_alloc(&c->arena, np * sizeof *pbounds) : NULL;
        uint32_t *proot = np ? arena_alloc(&c->arena, np * sizeof *proot) : NULL;
        for (uint32_t i = 0; i < np; i++) {
            pbounds[i] = ii_domain(c, TY_I64);
            pbounds[i].lo = 0;
            proot[i] = i;
            if (type_kind(c, params[i].type) == TY_SLICE && type_get(c, params[i].type)->n > 0)
                pbounds[i].lo = (__int128)type_get(c, params[i].type)->n;
            if (!params[i].node) continue;
            const Node *pn = ast_node(ast, params[i].node);
            if (pn->kind != N_PARAM || !pn->c) continue;
            c->prog->has_refinements = true;
            if (type_kind(c, params[i].type) != TY_SLICE) continue;
            /* Collect bounds & equalities across conjunctions. */
            NodeId stack[32];
            uint32_t sp = 0;
            stack[sp++] = pn->c;
            IntegerInterval cur = pbounds[i];
            uint32_t eqs[16], neqs = 0;
            bool bad_pred = false;
            while (sp > 0) {
                NodeId cid = ast_unparen(ast, stack[--sp]);
                const Node *ce = ast_node(ast, cid);
                if (ce->kind == N_BINARY && ce->op == BOP_AND) {
                    if (sp + 2 <= 32) { stack[sp++] = ce->a; stack[sp++] = ce->b; }
                    continue;
                }
                IntegerInterval b;
                IntegerInterval sdom = ii_domain(c, TY_I64);
                sdom.lo = 0;
                if (predicate_bounds(c, ast, cid, sdom, 0, 1, &b)) {
                    cur = ii_intersect(cur, b);
                    continue;
                }
                if (ce->kind == N_BINARY && ce->op == BOP_EQ) {
                    Sym ls = contract_method_len(c, ast, ce->a, "len");
                    Sym rs = contract_method_len(c, ast, ce->b, "len");
                    Sym self_sym = intern(&c->names, "self", 4);
                    if (ls && rs && (ls == self_sym || rs == self_sym)) {
                        Sym other = (ls == self_sym) ? rs : ls;
                        bool found = false;
                        for (uint32_t j = 0; j < i; j++) {
                            if (params[j].name == other && type_kind(c, params[j].type) == TY_SLICE) {
                                uint32_t rj = proot[j];
                                if (neqs < 16) eqs[neqs++] = rj;
                                cur = ii_intersect(cur, pbounds[rj]);
                                found = true;
                                break;
                            }
                        }
                        if (found) continue;
                    }
                }
                bad_pred = true;
            }
            if (bad_pred || cur.lo > cur.hi) {
                diag_at(c, ast, pn->c, "invalid-refinement", "invalid or unsatisfiable slice length contract");
            } else {
                uint32_t root = i;
                for (uint32_t k = 0; k < neqs; k++)
                    if (eqs[k] < root) root = eqs[k];
                pbounds[root] = cur;
                proot[i] = root;
                for (uint32_t j = 0; j < i; j++)
                    for (uint32_t k = 0; k < neqs; k++)
                        if (proot[j] == eqs[k]) proot[j] = root;
            }
        }
    }
    if (decl_get(c, d)->attrs & DA_EXPORT)
        check_export_signature(c, d, ast, r, ret);
    if (decl_get(c, d)->attrs & DA_EXTERN)
        check_extern_signature(c, d, ast, r, ret);
    dp = decl_get(c, d);
    dp->first = first;
    dp->count = np;
    dp->lexical_sig = ret != TY_ERROR && type_is_scoped(c, ret);
    dp->base = ret;
    dp->type = err || ret == TY_ERROR ? TY_ERROR : type_fn(c, ret, types, modes, np);
}

/* Whether BIND_TUPLE `pat` fits type t (reported otherwise). */
static bool check_tuple_binding(Compiler *c, const Ast *ast, NodeId pat, TypeId t, int depth)
{
    const Node *n = ast_node(ast, pat);
    uint32_t ne = ast_list_len(ast, n->a);
    if (depth > 64)
        return false;
    if (type_kind(c, type_underlying(c, t)) != TY_TUPLE) {
        diag_at(c, ast, pat, "tuple-pattern-arity", "a tuple binding cannot bind `%s`", type_name(c, t));
        return false;
    }
    t = type_underlying(c, t);
    if (type_list_len(c, t) != ne) {
        diag_at(c, ast, pat, "tuple-pattern-arity", "a binding of %u elements cannot bind `%s`", ne,
                type_name(c, t));
        return false;
    }
    bool ok = true;
    for (uint32_t i = 0; i < ne; i++) {
        NodeId e = ast_list(ast, n->a)[i];
        if (ast_node(ast, e)->kind == N_BIND_TUPLE)
            ok &= check_tuple_binding(c, ast, e, type_list(c, t)[i], depth + 1);
    }
    return ok;
}

/* An interface (8.1): its parameters, the interfaces it includes, and the
 * signatures of its methods (collected by collect_item). */
static void resolve_interface(Compiler *c, DeclId d)
{
    Decl *dp = decl_get(c, d);
    const Ast *ast = file_ast(c, dp->file);
    TypeRecord tr = ast_type_record(ast, dp->node);
    resolve_tparams(c, d, 0, tr.generics);
    dp = decl_get(c, d);
    for (uint32_t i = 0; i < dp->ntparams; i++)
        if (dp->tparams[i].const_type) {
            not_implemented(c, ast, dp->tparams[i].node, "interfaces with constant parameters");
            return;
        }
    ResolveEnv env = { .file = dp->file, .generic = dp->ntparams ? d : 0,
                       .self_type = type_param(c, d, dp->ntparams) };
    Vec(TypeId) inc = { 0 };
    for (uint32_t i = 0; i < ast_list_len(ast, tr.conformance); i++) {
        NodeId e = ast_list(ast, tr.conformance)[i];
        TypeId t = resolve_bound(c, &env, e);
        if (t == TY_ERROR)
            continue;
        if (type_kind(c, t) != TY_IFACE) {
            diag_at(c, ast, e, "not-an-interface", "`%s` is not an interface", type_name(c, t));
            continue;
        }
        vec_push(&c->arena, &inc, t);
    }
    dp = decl_get(c, d);
    dp->includes = inc.items;
    dp->nincludes = inc.len;
    U32Map methods = dp->methods;
    for (uint32_t i = 0; i < methods.cap; i++)
        if (methods.keys[i])
            program_resolve_decl(c, methods.vals[i]);
}

static void resolve_decl(Compiler *c, DeclId d)
{
    Decl *dp = decl_get(c, d);
    const Ast *ast = file_ast(c, dp->file);
    const Node *n = ast_node(ast, dp->node);
    if (dp->kind != DK_ALIAS)
        dp->state = DS_RESOLVING;
    switch ((DeclKind)dp->kind) {
    case DK_FN:
        resolve_fn(c, d);
        eval_workgroup_size(c, d);
        break;
    case DK_STRUCT: case DK_UNION:
        if (n->kind == N_STRUCT_DECL)
            resolve_tparams(c, d, 0, ast_type_record(ast, dp->node).generics);
        dp = decl_get(c, d);
        resolve_fields(c, d, dp->first, dp->count);
        dp = decl_get(c, d);
        dp->align = eval_align(c, dp->file, dp->align_expr);
        for (uint32_t i = 0; i < dp->count; i++) {
            Field *f = decl_field(c, d, i);
            f->align = eval_align(c, dp->file, f->align_expr);
            /* 3.9: a union's fields have no defaults (plainness is checked
             * once every type is resolved: check_union_fields). */
            if (dp->kind == DK_UNION && f->default_value)
                diag_at(c, ast, f->default_value, "union-field-default",
                        "a field of a union cannot have a default value");
        }
        check_interface_list(c, d);
        break;
    case DK_ENUM: {
        TypeRecord tr = ast_type_record(ast, dp->node);
        resolve_tparams(c, d, 0, tr.generics);
        dp = decl_get(c, d);
        /* `enum E: u8 { ... }`: an integer type first among the listed
         * types makes a C-style enum (3.3). */
        if (ast_list_len(ast, tr.conformance)) {
            NodeId first = ast_list(ast, tr.conformance)[0];
            const Node *fn = ast_node(ast, first);
            NameRef r = { NK_NONE, 0 };
            if (fn->kind == N_NAME)
                r = lookup_file_name(c, dp->file, fn->a);
            else if (fn->kind == N_MEMBER && ast_node(ast, fn->a)->kind == N_NAME
                     && is_builtin_name(c, ast_node(ast, fn->a)->a))
                r = lookup_universe(c, fn->b);          /* `enum E: builtin.u8` */
            if (r.kind == NK_TYPE && type_is_integer(r.id))
                decl_get(c, d)->base = r.id;
        }
        for (uint32_t v = 0; v < decl_get(c, d)->count; v++) {
            Variant *var = decl_variant(c, d, v);
            resolve_fields(c, d, var->first_field, var->field_count);
            /* `@align` on payload fields, as on a struct's (4.7). */
            var = decl_variant(c, d, v);
            for (uint32_t f = 0; f < var->field_count; f++) {
                Field *fp = &c->prog->fields.items[var->first_field + f];
                fp->align = eval_align(c, decl_get(c, d)->file, fp->align_expr);
            }
        }
        check_interface_list(c, d);
        break;
    }
    case DK_ALIAS:
        resolve_alias(c, d);
        break;
    case DK_DISTINCT: {
        /* A generic one is instantiated as a generic struct is
         * (instantiate_type), its base substituted (3.3). */
        TypeRecord tr = ast_type_record(ast, dp->node);
        resolve_tparams(c, d, 0, tr.generics);
        ResolveEnv env = { .file = dp->file, .generic = decl_get(c, d)->ntparams ? d : 0 };
        /* `distinct c_void`: opaque in the same way (13.2). */
        TypeId base = resolve_node(c, &env, ast, n->b, 0) == TY_CVOID ? TY_CVOID : resolve_type(c, &env, n->b);
        /* A parameter-only type is not the target of `distinct` (3.6). */
        if (po_check(c, ast, n->b, base, false, "the target of `distinct`"))
            base = TY_ERROR;
        decl_get(c, d)->base = base;
        if (tr.conformance && base != TY_ERROR)
            resolve_refinement_decl(c, d, base, tr.conformance, true);
        break;
    }
    case DK_CONST: case DK_LET: case DK_VAR: case DK_ONCE_LET: case DK_TASK_LOCAL:
        if (dp->whole) {
            program_resolve_decl(c, dp->whole);
            TypeId t = decl_get(c, dp->whole)->type;
            for (uint32_t i = 0; i < dp->path_len && t != TY_ERROR; i++)
                t = type_kind(c, t = type_underlying(c, t)) == TY_TUPLE && dp->path[i] < type_list_len(c, t)
                    ? type_list(c, t)[dp->path[i]] : TY_ERROR;
            decl_get(c, d)->type = t;
            break;
        }
        if (n->b) {
            TypeId t = resolve_in_file(c, dp->file, n->b);
            decl_get(c, d)->type = t;
            if ((decl_get(c, d)->attrs & DA_EXTERN) && t != TY_ERROR)
                vec_push(&c->arena, &c->prog->pending_c_types, ((PendingErrType){ dp->file, n->b, t, true }));
            if (ast_node(ast, n->a)->kind == N_BIND_TUPLE && t != TY_ERROR
                && !check_tuple_binding(c, ast, n->a, t, 0))
                decl_get(c, d)->type = TY_ERROR;
        } else if (dp->kind == DK_CONST) {
            /* Untyped: the checker settles integer or float (2.7). */
            dp->type = TY_UNTYPED_INT;
        } else if (dp->kind == DK_LET || dp->kind == DK_ONCE_LET) {
            diag_at(c, ast, dp->node, "module-let-needs-type", dp->kind == DK_LET
                    ? "a module-level `let` needs an explicit type" : "a `once let` needs an explicit type");
            dp->type = TY_ERROR;
        } else {
            /* A `var` takes its initializer's type: the checker sets it. */
            dp->type = TY_NONE;
        }
        break;
    case DK_INTERFACE:
        resolve_interface(c, d);
        break;
    default:
        break;
    }
    decl_get(c, d)->state = DS_RESOLVED;
    /* The instances of generic types made while their fields were
     * being resolved (instantiate). */
    if (c->prog->inst_pending.len)
        instantiate_pending(c);
}

/* Adds an edge from `from` to every nominal type contained by value in t. */
static void containment_edges(Compiler *c, TypeId t, U32Vec *edges, int depth)
{
    if (depth > 300)
        return;
    const Type *ty = type_get(c, t);
    switch ((TypeKind)ty->kind) {
    case TY_ARRAY: case TY_OPTIONAL: case TY_RANGE:
        containment_edges(c, ty->a, edges, depth + 1);
        break;
    case TY_ERRUNION: {
        TypeId e = (TypeId)ty->n;
        containment_edges(c, ty->a, edges, depth + 1);
        containment_edges(c, e, edges, depth + 1);
        break;
    }
    case TY_TUPLE:
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            containment_edges(c, type_list(c, t)[i], edges, depth + 1);
        break;
    case TY_STRUCT: case TY_ENUM: case TY_UNION: case TY_DISTINCT:
    case TY_PAYLOAD:                /* its enum's fields */
        vec_push(&c->arena, edges, ty->a);
        break;
    default:
        break;
    }
}

/* The containment cycles among declarations [lo, decls.len) (4.4), in
 * one pass over the containment graph and its strongly connected
 * components: an enum's payload field (or a value variant's value) whose
 * type contains the enum, that is, reaches a declaration of the enum's
 * component, is indirect (Field.indirect); a cycle that no indirect field
 * breaks is `recursive-struct`, reported at every declaration on it when
 * `report`. Edges to declarations before lo are left out: a declaration
 * made later (an instantiation, instantiate_type) cannot be contained by
 * an earlier one, so no cycle passes through it. */
static void mark_cycles(Compiler *c, DeclId lo, bool report)
{
    Program *p = c->prog;
    uint32_t n = p->decls.len - lo;
    uint32_t *start = arena_alloc(&c->arena, (n + 1) * sizeof *start);
    U32Vec edges = { 0 }, efield = { 0 };       /* efield: the enum field of an edge + 1, or 0 */
    for (uint32_t v = 0; v < n; v++) {
        DeclId d = lo + v;
        start[v] = edges.len;
        Decl *dp = decl_get(c, d);
        uint32_t from = edges.len;
        switch (dp->kind) {
        case DK_STRUCT: case DK_UNION:
            for (uint32_t i = 0; i < dp->count; i++)
                containment_edges(c, decl_field(c, d, i)->type, &edges, 0);
            break;
        case DK_ENUM:
            for (uint32_t vi = 0; vi < dp->count; vi++) {
                Variant *var = decl_variant(c, d, vi);
                for (uint32_t f = 0; f < var->field_count; f++) {
                    p->fields.items[var->first_field + f].indirect = false;
                    containment_edges(c, p->fields.items[var->first_field + f].type, &edges, 0);
                    while (efield.len < edges.len)
                        vec_push(&c->arena, &efield, var->first_field + f + 1);
                }
            }
            break;
        case DK_DISTINCT:
            if (dp->base)
                containment_edges(c, dp->base, &edges, 0);
            break;
        default:
            break;
        }
        while (efield.len < edges.len)
            vec_push(&c->arena, &efield, 0);
        /* Local indexes, without the edges to earlier declarations. */
        uint32_t k = from;
        for (uint32_t e = from; e < edges.len; e++)
            if (edges.items[e] >= lo) {
                efield.items[k] = efield.items[e];
                edges.items[k++] = edges.items[e] - lo;
            }
        edges.len = efield.len = k;
    }
    start[n] = edges.len;
    uint32_t *comp = arena_alloc(&c->arena, (n + 1) * sizeof *comp);
    scc(c, n, start, edges.items, comp);
    /* The indirect fields, then the graph without their edges. */
    uint32_t *start2 = arena_alloc(&c->arena, (n + 1) * sizeof *start2);
    U32Vec edges2 = { 0 };
    for (uint32_t v = 0; v < n; v++) {
        start2[v] = edges2.len;
        for (uint32_t e = start[v]; e < start[v + 1]; e++) {
            uint32_t w = edges.items[e];
            if (efield.items[e] && comp[w] == comp[v])
                p->fields.items[efield.items[e] - 1].indirect = true;
        }
        for (uint32_t e = start[v]; e < start[v + 1]; e++)
            if (!efield.items[e] || !p->fields.items[efield.items[e] - 1].indirect)
                vec_push(&c->arena, &edges2, edges.items[e]);
    }
    start2[n] = edges2.len;
    uint32_t ncomp = scc(c, n, start2, edges2.items, comp);
    uint32_t *size = arena_alloc(&c->arena, (ncomp + 1) * sizeof *size);
    for (uint32_t v = 0; v < n; v++)
        size[comp[v]]++;
    for (uint32_t v = 0; v < n; v++) {
        DeclId d = lo + v;
        if (!d || !on_cycle(v, start2, edges2.items, comp, size))
            continue;
        Decl *dp = decl_get(c, d);
        if (report)
            diag_at(c, file_ast(c, dp->file), dp->node, "recursive-struct",
                    "`%s` contains itself by value", sym_text(&c->names, dp->name));
        dp->recursive = true;      /* type_layout fails on it */
    }
    p->cycles_done = p->decls.len;
}

/* The indirect fields and cycles of the instantiations made since the
 * last pass (mark_cycles): each declaration is in one pass. */
void program_mark_instances(Compiler *c)
{
    if (c->prog->cycles_checked && c->prog->cycles_done < c->prog->decls.len)
        mark_cycles(c, c->prog->cycles_done, false);
}

/* An interface that includes itself, directly or through others, has no
 * finite include set (8.1): `interface-include-cycle` at every interface on
 * the cycle, which then counts as including nothing (includes_of). */
static void check_include_cycles(Compiler *c)
{
    Program *p = c->prog;
    uint32_t n = p->decls.len;
    uint32_t *start = arena_alloc(&c->arena, (n + 1) * sizeof *start);
    U32Vec edges = { 0 };
    bool any = false;
    for (DeclId d = 0; d < n; d++) {
        start[d] = edges.len;
        Decl *dp = decl_get(c, d);
        if (dp->kind != DK_INTERFACE)
            continue;
        for (uint32_t i = 0; i < dp->nincludes; i++) {
            const Type *t = type_get(c, dp->includes[i]);
            if (!(t->flags & TYF_PRED)) {
                vec_push(&c->arena, &edges, t->a);
                any = true;
            }
        }
    }
    start[n] = edges.len;
    if (!any)
        return;
    uint32_t *comp = arena_alloc(&c->arena, (n + 1) * sizeof *comp);
    uint32_t ncomp = scc(c, n, start, edges.items, comp);
    uint32_t *size = arena_alloc(&c->arena, (ncomp + 1) * sizeof *size);
    for (uint32_t d = 0; d < n; d++)
        size[comp[d]]++;
    for (DeclId d = 1; d < n; d++) {
        if (start[d] == start[d + 1] || !on_cycle(d, start, edges.items, comp, size))
            continue;
        Decl *dp = decl_get(c, d);
        diag_at(c, file_ast(c, dp->file), dp->node, "interface-include-cycle",
                "interface `%s` includes itself", sym_text(&c->names, dp->name));
        dp->recursive = true;
    }
}

/* 3.9: every field of a union is plain. */
static void check_union_fields(Compiler *c)
{
    for (DeclId d = 1; d < c->prog->decls.len; d++) {
        Decl *dp = decl_get(c, d);
        if (dp->kind != DK_UNION || dp->recursive)
            continue;
        for (uint32_t i = 0; i < dp->count; i++) {
            Field *f = decl_field(c, d, i);
            if (f->type && f->type != TY_ERROR && type_class(c, f->type) != TC_PLAIN)
                diag_at(c, file_ast(c, dp->file), f->node, "non-plain-union-field",
                        "the field `%s` of a union has the type `%s`, which is not plain",
                        sym_text(&c->names, f->name), type_name(c, f->type));
        }
    }
}

bool error_converts(Compiler *c, TypeId t)
{
    if (t == TY_ERROR)
        return true;
    if (type_is_numeric(t) || t == TY_BOOL || t == TY_CHAR || t == TY_STR || t == TY_ANYERROR)
        return true;
    TypeKind tk = type_kind(c, t);
    bool nominal = tk == TY_STRUCT || tk == TY_ENUM || tk == TY_UNION || tk == TY_DISTINCT;
    uint32_t file = nominal ? decl_get(c, type_decl(c, t))->file : 0;
    if (type_class(c, t) == TC_SECOND_CLASS || !satisfies(c, file, t, type_iface(c, 0, PI_SEND, NULL, 0)))
        return false;
    return satisfies(c, file, t, type_iface(c, 0, PI_FORMAT, NULL, 0));
}

static void check_main(Compiler *c)
{
    Program *p = c->prog;
    if (!p->main) {
        if (p->is_program && p->root_main_file != UINT32_MAX) {
            uint32_t line, col;
            source_line_col(c, p->root_main_file, 0, &line, &col);
            diag_report(c, SEV_ERROR, "missing-main", p->root_main_file, 0, 0, line, col,
                        "a program needs a `main` function");
        }
        return;
    }
    Decl *d = decl_get(c, p->main);
    const Ast *ast = file_ast(c, d->file);
    if (d->kind != DK_FN) {
        diag_at(c, ast, d->node, "invalid-main", "`main` must be a function");
        return;
    }
    if (d->count > 0) {
        diag_at(c, ast, d->node, "invalid-main", "`main` takes no parameters");
        return;
    }
    TypeId r = d->base;
    if (type_kind(c, r) == TY_ERRUNION && (type_elem(c, r) == TY_VOID || type_elem(c, r) == TY_I32)) {
        /* 9.11: the error is printed, so it must convert to `Error`. */
        if (!error_converts(c, type_err(c, r)))
            diag_at(c, ast, d->node, "invalid-main",
                    "the error type of `main`, `%s`, does not convert to `Error`: it must conform to "
                    "`Format`", type_name(c, type_err(c, r)));
        return;
    }
    if (r != TY_VOID && r != TY_I32 && r != TY_ERROR && r != TY_NONE)
        diag_at(c, ast, d->node, "invalid-main",
                "`main` must return nothing, `i32`, `void ! E` or `i32 ! E`, not `%s`", type_name(c, r));
}

static void add_generated(Compiler *c, ModuleId mid, const char *text, const char *name)
{
    Program *p = c->prog;
    Module *m = module_get(c, mid);
    const char *dir = m->dir ? m->dir : ".";
    size_t n = strlen(dir);
    char buf[4096];
    snprintf(buf, sizeof buf, "%s%s%s", dir, n && dir[n - 1] == '/' ? "" : "/", name);
    const char *path = arena_strndup(&c->arena, buf, strlen(buf));
    SourceFile *f = compiler_add_text(c, path, text);
    f->generated = true;
    while (p->files.len <= f->id)
        vec_push(&c->arena, &p->files, ((FileInfo){ 0 }));
    p->files.items[f->id].module = mid;
    vec_push(&c->arena, &m->files, f->id);
    parse_one(c, f, false);
    const Ast *ast = file_ast(c, f->id);
    if (!ast)
        return;
    uint32_t first = p->decls.len;
    const Node *root = ast_node(ast, ast->root);
    for (int methods = 0; methods < 2; methods++)
        for (uint32_t k = 0; k < ast_list_len(ast, root->b); k++)
            collect_item(c, module_get(c, mid), f->id, ast_list(ast, root->b)[k], methods);
    for (DeclId d = first; d < p->decls.len; d++)
        if (decl_get(c, d)->state != DS_RESOLVED)
            resolve_decl(c, d);
}


static void finish_record_rules(Compiler *c)
{
    Program *p = c->prog;
    for (DeclId d = 1; d < p->decls.len; d++) {
        Decl *dp = decl_get(c, d);
        if (dp->record_rules.len == 0)
            continue;
        TypeId u = type_underlying(c, dp->base);
        if (type_kind(c, u) != TY_STRUCT)
            continue;
        DeclId owner_id = type_decl(c, u);
        Decl *owner = decl_get(c, owner_id);
        bool valid = !(owner->attrs & DA_PACKED) && owner->ntparams == 0
            && owner->drop == 0 && dp->drop == 0;
        bool zero = true;
        for (uint32_t j = 0; j < owner->count; j++) {
            const Field *f = decl_field(c, owner_id, j);
            if (type_class(c, f->type) == TC_OWNED)
                valid = false;
        }
        RecordRules rules = dp->record_rules;
        for (uint32_t k = 0; k < rules.len; k++) {
            RecordRule *r = &p->record_rules.items[rules.start + k];
            for (uint32_t j = 0; j < owner->count; j++) {
                const Field *f = decl_field(c, owner_id, j);
                if (f->name == r->left) {
                    if ((!f->pub && owner->module != dp->module) || f->default_value)
                        valid = false;
                    r->lhs = j;
                    r->field_ty = f->type;
                }
                if (r->right && f->name == r->right) {
                    if ((!f->pub && owner->module != dp->module) || f->default_value)
                        valid = false;
                    r->rhs = j;
                }
            }
            TypeId base_fty = r->field_ty ? type_underlying(c, r->field_ty) : TY_NONE;
            IntegerInterval dom = ii_domain(c, base_fty);
            if (!valid || r->lhs == UINT32_MAX || dom.base == TY_NONE) {
                valid = false;
                break;
            }
            if (r->len_kind == 1) {
                if (r->rhs == UINT32_MAX || base_fty != TY_I64) { valid = false; break; }
                TypeId st_ty = decl_field(c, owner_id, r->rhs)->type;
                if (type_kind(c, st_ty) != TY_ARRAY || (type_get(c, st_ty)->flags & TYF_PLEN)) {
                    valid = false; break;
                }
                r->constant = (__int128)type_get(c, st_ty)->n;
                r->rhs = UINT32_MAX;
            } else if (r->len_kind == 2) {
                if (r->rhs == UINT32_MAX || base_fty != TY_I64) { valid = false; break; }
                TypeId rty = decl_field(c, owner_id, r->rhs)->type;
                if (type_underlying(c, rty) != TY_STR) { valid = false; break; }
                r->constant = 0;
            } else if (!r->right) {
                valid = ii_contains(dom, r->constant);
            } else {
                valid = r->rhs != UINT32_MAX && decl_field(c, owner_id, r->rhs)->type == r->field_ty;
            }
            zero = zero && rule_accepts_zero(r->op, r->constant);
            if (!valid)
                break;
        }
        if (valid) {
            decl_get(c, d)->record_rules.zero = zero;
        } else {
            diag_at(c, file_ast(c, dp->file), dp->node, "invalid-refinement",
                    "expected same-type integer fields, `str.byte_len()`, array `.len()`, or a fitting literal on a non-owned struct");
        }
    }
}

void program_resolve_decl(Compiler *c, DeclId d)
{
    if (decl_get(c, d)->state == DS_NEW)
        resolve_decl(c, d);
}

void program_resolve_generic(Compiler *c, DeclId d)
{
    Decl *dp = decl_get(c, d);
    if (dp->state != DS_NEW)
        return;
    /* In a type alias, a generic struct or enum needs only its
     * parameters: its fields may name the alias, which is no cycle of
     * aliases (3.3), and its instances are made once it is resolved
     * (instantiate). */
    if (c->prog->alias_depth && (dp->kind == DK_STRUCT || dp->kind == DK_UNION || dp->kind == DK_ENUM)) {
        const Ast *ast = file_ast(c, dp->file);
        const Node *n = ast_node(ast, dp->node);
        if (n->kind == N_STRUCT_DECL || n->kind == N_ENUM_DECL) {
            resolve_tparams(c, d, 0, ast_type_record(ast, dp->node).generics);
            return;
        }
    }
    resolve_decl(c, d);
}

/* `drop` methods (7.4): only on a struct that is not a view struct or an
 * enum that is not C-style, and only as exactly `fn T.drop(mut self)`.
 * A valid one is recorded in its type's Decl.drop. */
static void check_drop_methods(Compiler *c)
{
    Program *p = c->prog;
    Sym drop = intern(&c->names, "drop", 4);
    for (DeclId d = 1; d < p->decls.len; d++) {
        const Decl *dp = decl_get(c, d);
        if (dp->kind != DK_FN || !dp->owner || dp->name != drop || dp->type == TY_ERROR)
            continue;
        const Decl *od = decl_get(c, dp->owner);
        const Ast *ast = file_ast(c, dp->file);
        if (od->kind == DK_INTERFACE)
            continue;
        if (od->kind != DK_STRUCT && (od->kind != DK_ENUM || od->base)) {
            diag_at(c, ast, dp->node, "drop-not-allowed",
                    "only a struct, or an enum that is not C-style, can declare `drop`");
            continue;
        }
        FnRecord r = ast_fn_record(ast, dp->node);
        const Param *ps = p->params.items + dp->first;
        if (dp->count != 1 || !ps[0].is_self || ps[0].mode != PM_MUT || r.return_type
            || dp->ntparams != dp->nprefix) {
            diag_at(c, ast, dp->node, "drop-not-allowed", "`drop` must be declared as `fn %s.drop(mut self)`",
                    sym_text(&c->names, od->name));
            continue;
        }
        decl_get(c, dp->owner)->drop = d;
    }
}

/* A type copied implicitly conforms to `Clone` whatever it declares, so
 * a `clone` it declares must be `pure fn clone(self) Self` (8.5),
 * reported at that method. A generic type is copied implicitly only for
 * some arguments, so its `clone` is checked when it lists `Clone`. */
static void check_clone_methods(Compiler *c)
{
    Program *p = c->prog;
    Sym clone = intern(&c->names, "clone", 5);
    for (DeclId d = 1; d < p->decls.len; d++) {
        const Decl *dp = decl_get(c, d);
        if (dp->kind != DK_FN || !dp->owner || dp->name != clone || dp->type == TY_ERROR)
            continue;
        const Decl *od = decl_get(c, dp->owner);
        if (od->kind != DK_STRUCT && od->kind != DK_ENUM && od->kind != DK_UNION && od->kind != DK_DISTINCT)
            continue;
        if (od->ntparams || od->type == TY_ERROR)
            continue;
        TypeClass tc = type_class(c, od->type);
        if (tc != TC_PLAIN && tc != TC_MANAGED)
            continue;
        const Ast *ast = file_ast(c, dp->file);
        TypeId sig = dp->type;
        bool ok = (ast_node(ast, dp->node)->flags & NF_PURE) && dp->count == 1 && decl_param(c, d, 0)->is_self
                  && decl_param(c, d, 0)->mode == PM_BORROW && dp->ntparams == dp->nprefix
                  && type_fn_param_count(c, sig) == 1 && type_fn_ret(c, sig) == od->type;
        if (!ok)
            diag_at(c, ast, dp->node, "does-not-conform",
                    "`%s` is copied implicitly, so it conforms to `Clone`, and its `clone` must be declared "
                    "`pure fn clone(self) Self` (8.5)", type_name(c, od->type));
    }
}

/* Second-class fields (3.6, 7.3): only a view struct may have a field
 * whose type is second-class or contains one, and no field a `fn` type. A generic declaration's
 * field of a type parameter is checked through its instances' types,
 * which are second-class when a type argument is (8.2). */
static void check_second_class_fields(Compiler *c)
{
    Program *p = c->prog;
    for (DeclId d = 1; d < p->decls.len; d++) {
        const Decl *dp = decl_get(c, d);
        if (dp->generic || dp->type == TY_ERROR)
            continue;
        if (dp->kind != DK_STRUCT && dp->kind != DK_UNION && (dp->kind != DK_ENUM || dp->base))
            continue;
        const Ast *ast = file_ast(c, dp->file);
        for (uint32_t v = 0; v < (dp->kind == DK_ENUM ? dp->count : 1); v++) {
            uint32_t first = dp->first, count = dp->count;
            if (dp->kind == DK_ENUM) {
                const Variant *var = decl_variant(c, d, v);
                first = var->first_field;
                count = var->field_count;
            }
            for (uint32_t i = 0; i < count; i++) {
                const Field *f = &p->fields.items[first + i];
                po_check(c, ast, f->node, f->type, false, "the type of a field");
            }
        }
    }
}

/* Every field of a `@packed` struct is plain (4.7): copying or destroying
 * a managed, owned or second-class value takes references to it, which a
 * packed place cannot give. A generic declaration is checked once, with
 * its type parameters: one not constrained by `Plain` is move-only, so
 * its instances need no check of their own. */
static void check_packed_fields(Compiler *c)
{
    Program *p = c->prog;
    for (DeclId d = 1; d < p->decls.len; d++) {
        const Decl *dp = decl_get(c, d);
        if (dp->kind != DK_STRUCT || !(dp->attrs & DA_PACKED) || dp->generic || dp->type == TY_ERROR)
            continue;
        const Ast *ast = file_ast(c, dp->file);
        for (uint32_t i = 0; i < dp->count; i++) {
            const Field *f = &p->fields.items[dp->first + i];
            if (!f->type || f->type == TY_ERROR || type_class(c, f->type) == TC_PLAIN)
                continue;
            diag_at(c, ast, f->node, "packed-field-type",
                    "the field `%s` of a @packed struct has the type `%s`, which is not plain: a packed "
                    "struct holds only plain data",
                    sym_text(&c->names, f->name), type_name(c, f->type));
        }
    }
}

/* Establish the primary before resolving signatures: a concrete method
 * may need its primary to resolve the receiver type from an explicit key. */
static void bind_specialization_families(Compiler *c)
{
    for (DeclId d = 1; d < c->prog->decls.len; d++) {
        Decl *dp = decl_get(c, d);
        if (dp->kind != DK_FN || dp->specialization_of || !dp->same_name_next)
            continue;
        bool generic = declares_primary(c, d);
        for (DeclId e = dp->same_name_next; e; e = decl_get(c, e)->same_name_next) {
            Decl *ep = decl_get(c, e);
            const Ast *ast = file_ast(c, ep->file);
            const Node *fn = ast_node(ast, ep->node);
            FnRecord r = ast_fn_record(ast, ep->node);
            if (generic && !r.generics && !r.receiver_generics && (fn->flags & NF_HAS_BODY)
                && !(ep->attrs & (DA_EXPORT | DA_EXTERN)))
                continue;
            if (!generic || declares_primary(c, e))
                diag_at(c, ast, ep->node, "duplicate-declaration", "`%s` is declared twice",
                        sym_text(&c->names, ep->name));
            else
                diag_at(c, ast, ep->node, "invalid-specialization",
                        "a specialization needs a concrete signature and a BunnyHopper body");
            ep->type = TY_ERROR;
            ep->state = DS_RESOLVED;
        }
    }
}

static void check_specializations(Compiler *c)
{
    const uint32_t effects = NF_UNSAFE | NF_PURE | NF_HERMETIC | NF_KERNEL;
    for (DeclId d = 1; d < c->prog->decls.len; d++) {
        const Decl *dp = decl_get(c, d);
        DeclId primary = dp->specialization_of;
        if (!primary || dp->type == TY_ERROR || decl_get(c, primary)->type == TY_ERROR)
            continue;
        const Ast *ast = file_ast(c, dp->file);
        NodeId at = dp->node;
        TypeId signature = dp->type;
        TypeId key = dp->specialization_key;
        uint32_t n = decl_get(c, primary)->ntparams;
        if (!key) {
            TypeId *args = arena_alloc(&c->arena, (n + 1) * sizeof *args);
            if (!infer_specialization_key(c, primary, signature, args)) {
                diag_at(c, ast, at, "invalid-specialization",
                        "the signature does not determine a complete key for the generic primary");
                continue;
            }
            key = type_targs(c, args, n);
        }
        const Decl *pp = decl_get(c, primary);
        uint32_t pflags = ast_node(file_ast(c, pp->file), pp->node)->flags;
        bool fits = !((pflags ^ ast_node(ast, at)->flags) & effects) && !(pflags & NF_KERNEL)
                    && !pp->lexical_sig && !decl_get(c, d)->lexical_sig;
        fits &= pp->count == decl_get(c, d)->count;
        for (uint32_t i = 0; fits && i < pp->count; i++) {
            const Param *p = decl_param(c, primary, i), *q = decl_param(c, d, i);
            fits = p->is_self == q->is_self && p->pack == q->pack;
        }
        fits &= type_subst(c, pp->type, primary, type_list(c, key), n) == signature;
        if (!fits) {
            diag_at(c, ast, at, "invalid-specialization", "the signature must match that of the generic primary");
            continue;
        }
        if (!decl_get(c, d)->specialization_key) {
            for (uint32_t i = 0; i < n; i++) {
                TypeId arg = type_list(c, key)[i];
                po_check(c, ast, at, arg, false, "a specialization argument");
                const TParam *tp = &decl_get(c, primary)->tparams[i];
                for (uint32_t b = 0; b < tp->nbounds; b++) {
                    TypeId bound = type_subst(c, tp->bounds[b], primary, type_list(c, key), n);
                    require_constraint(c, decl_get(c, d)->file, at, arg, bound, "constraint-not-satisfied");
                }
            }
        }
        U32Map *table = &decl_get(c, primary)->specializations;
        uint32_t prev;
        if (u32map_get(table, key, &prev)) {
            diag_at(c, ast, at, "duplicate-declaration", "this type argument tuple already has a specialization");
            continue;
        }
        /* An internal name keeps cache and linker identities distinct from
         * the family and from other concrete bodies. */
        const char *name = sym_text(&c->names, decl_get(c, d)->name);
        size_t len = strlen(name) + 16;
        char *unique = arena_alloc(&c->arena, len);
        int written = snprintf(unique, len, "%s#%u", name, table->count + 1);
        decl_get(c, d)->specialization_name = intern(&c->names, unique, (size_t)written);
        decl_get(c, d)->specialization_key = key;
        u32map_put(&c->arena, table, key, d);
    }
}

DeclId specialized_body(Compiler *c, DeclId fn, const TypeId *args, uint32_t n)
{
    const Decl *dp = decl_get(c, fn);
    uint32_t body;
    if (dp->specializations.count && n == dp->ntparams
        && u32map_get(&dp->specializations, type_targs(c, args, n), &body))
        return body;
    return 0;
}

void program_resolve(Compiler *c)
{
    Program *p = c->prog;
    /* The wrappers of the built-in methods for `dyn` tables (builtin.c). */
    if (p->std_prelude)
        add_generated(c, p->std_prelude - 1, builtin_wrappers_text(c), "<builtin>");
    bind_specialization_families(c);
    for (DeclId d = 1; d < p->decls.len; d++)
        if (decl_get(c, d)->state != DS_RESOLVED)
            resolve_decl(c, d);
    check_drop_methods(c);
    check_clone_methods(c);
    mark_cycles(c, 0, true);
    check_include_cycles(c);
    p->cycles_checked = true;
    finish_record_rules(c);
    check_same_name_functions(c);
    check_specializations(c);
    check_pending_sizes(c);
    for (uint32_t i = 0; i < p->pending_c_types.len; i++) {
        PendingErrType *pe = &p->pending_c_types.items[i];
        if (!type_c_compatible(c, pe->type))
            c_type_report(c, file_ast(c, pe->file), pe->node, pe->type, pe->extern_decl);
    }
    p->pending_c_types.len = 0;
    check_second_class_fields(c);
    check_packed_fields(c);
    for (uint32_t i = 0; i < p->pending_constraints.len; i++) {
        PendingConstraint pc = p->pending_constraints.items[i];
        if (!pc.type) {
            report_dyn_compatible(c, pc.file, pc.node, pc.iface);
            continue;
        }
        check_constraint(c, pc);
    }
    for (uint32_t i = 0; i < p->interface_uses.len; i++)
        check_interface_args(c, p->interface_uses.items[i], false);
    check_union_fields(c);
    check_main(c);
}

/* Checks a constraint or a listing (8.3, 8.4): a listing of a `pub` type
 * that holds in its module must hold also where only `pub` methods are
 * visible, so a private hand-written method it needs is reported. */
static void check_constraint(Compiler *c, PendingConstraint pc)
{
    TypeId t = pc.type;
    const Type *it = type_get(c, pc.iface);
    TypeKind tk = type_kind(c, t);
    if ((it->flags & TYF_PRED) && (it->n == PI_SEND || it->n == PI_PLAIN)
        && (tk == TY_STRUCT || tk == TY_ENUM || tk == TY_UNION)) {
        /* A generic type listing `Plain` or `Send` has the kind when
         * its type arguments do: its fields are checked with each
         * type parameter standing for `i64` (3.1). */
        DeclId d = type_decl(c, t);
        Decl *gp = decl_get(c, d);
        if (gp->ntparams && !gp->generic && t == gp->type) {
            TypeId *args = arena_alloc(&c->arena, (gp->ntparams + 1) * sizeof *args);
            for (uint32_t j = 0; j < gp->ntparams; j++)
                args[j] = gp->tparams[j].const_type ? type_constarg(c, gp->tparams[j].const_type, 1)
                                                    : TY_I64;
            t = instantiate_type(c, d, args);
        }
    }
    bool in = satisfies(c, pc.file, t, pc.iface);
    if (!in)
        diag_at(c, file_ast(c, pc.file), pc.node, pc.slug, "`%s` does not %s `%s`", type_name(c, pc.type),
                strcmp(pc.slug, "does-not-conform") == 0 ? "conform to" : "satisfy", type_name(c, pc.iface));
    else if (in && pc.listing && !satisfies(c, FILE_NONE, t, pc.iface))
        diag_at(c, file_ast(c, pc.file), pc.node, pc.slug,
                "`%s` conforms to `%s` only inside its module: a method the listing needs is not `pub`",
                type_name(c, pc.type), type_name(c, pc.iface));
}
