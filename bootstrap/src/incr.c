/* The build cache and the build log of a run (incr.h; DESIGN.md 9). */
#define _XOPEN_SOURCE 700
#define _POSIX_C_SOURCE 200809L

#include "incr_internal.h"

#include "platform.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef __APPLE__
#include <sys/stat.h>
#endif

#include "kir.h"
#include "lexer.h"
#include "types.h"

/* How many earlier worlds of one command the run memo tries (9.4). */
#define MEMO_CANDIDATES 32

enum { W_FILE = 0, W_DIR = 1, W_RESOURCE = 2 };

/* ---- Small helpers ------------------------------------------------------------- */

static void hs_grow(HashSet *s)
{
    uint32_t cap = s->cap ? s->cap * 2 : 256;
    Hash *slots = calloc(cap, sizeof *slots);
    if (!slots)
        fatal("out of memory");
    for (uint32_t i = 0; i < s->cap; i++) {
        Hash h = s->slots[i];
        if (hash_zero(h))
            continue;
        uint32_t j = (uint32_t)h.lo & (cap - 1);
        while (!hash_zero(slots[j]))
            j = (j + 1) & (cap - 1);
        slots[j] = h;
    }
    free(s->slots);
    s->slots = slots;
    s->cap = cap;
}

/* Adds h; false if it was there. */
bool incr_hs_add(HashSet *s, Hash h)
{
    if (hash_zero(h))
        h.lo = 1;
    if ((s->len + 1) * 2 > s->cap)
        hs_grow(s);
    uint32_t j = (uint32_t)h.lo & (s->cap - 1);
    while (!hash_zero(s->slots[j])) {
        if (hash_eq(s->slots[j], h))
            return false;
        j = (j + 1) & (s->cap - 1);
    }
    s->slots[j] = h;
    s->len++;
    return true;
}

/* The whole file, from malloc, or NULL. */
static uint8_t *read_whole(const char *path, size_t *len)
{
    uint64_t size;
    FILE *file = platform_open_regular(path, &size);
    if (!file)
        return NULL;
    if (size >= SIZE_MAX) {
        fclose(file);
        return NULL;
    }
    size_t cap = (size_t)size + 1, got = 0;
    uint8_t *data = malloc(cap);
    if (!data)
        fatal("out of memory");
    for (;;) {
        if (got == cap) {
            cap *= 2;
            uint8_t *p = realloc(data, cap);
            if (!p)
                fatal("out of memory");
            data = p;
        }
        size_t n = fread(data + got, 1, cap - got, file);
        got += n;
        if (ferror(file)) {
            if (errno == EINTR) {
                clearerr(file);
                continue;
            }
            fclose(file);
            free(data);
            return NULL;
        }
        if (feof(file))
            break;
    }
    fclose(file);
    *len = got;
    return data;
}

static bool file_hash(const char *path, Hash *out)
{
    size_t n;
    uint8_t *data = read_whole(path, &n);
    if (!data)
        return false;
    *out = hash_of(data, n);
    free(data);
    return true;
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* The runtime's sources (*.c, *.h of the directory), names and bytes. */
static void hash_runtime(Hasher *h, const char *dir)
{
    PlatformDir *d = dir ? platform_dir_open(dir) : NULL;
    if (!d) {
        hasher_u32(h, 0);
        return;
    }
    char **names = NULL;
    size_t n = 0, cap = 0;
    const char *entry;
    while ((entry = platform_dir_read(d))) {
        size_t len = strlen(entry);
        if (len < 3 || entry[len - 2] != '.' || (entry[len - 1] != 'c' && entry[len - 1] != 'h'))
            continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 16;
            names = realloc(names, cap * sizeof *names);
            if (!names)
                fatal("out of memory");
        }
        char *copy = malloc(len + 1);
        if (!copy)
            fatal("out of memory");
        names[n++] = memcpy(copy, entry, len + 1);
    }
    platform_dir_close(d);
    if (n)
        qsort(names, n, sizeof *names, cmp_str);
    hasher_u32(h, (uint32_t)n);
    for (size_t i = 0; i < n; i++) {
        size_t plen = strlen(dir) + strlen(names[i]) + 2;
        char *path = malloc(plen);
        if (!path)
            fatal("out of memory");
        snprintf(path, plen, "%s/%s", dir, names[i]);
        Hash fh = { 0, 0 };
        file_hash(path, &fh);
        hasher_str(h, names[i], strlen(names[i]));
        hasher_hash(h, fh);
        free(path);
        free(names[i]);
    }
    free(names);
}

void incr_hash_cstr(Hasher *h, const char *s)
{
    if (!s)
        s = "";
    hasher_str(h, s, strlen(s));
}

/* The key of a run's environment (DESIGN.md 9.2): the compiler itself,
 * the command and its options, and for a build what else shapes the
 * executable. */
static Hash env_key(Compiler *c, const IncrOptions *o, bool build, Hash self)
{
    Hasher h;
    hasher_init(&h, CACHE_FORMAT);
    hasher_hash(&h, self);
    hasher_u32(&h, c->empty_record_size);
    incr_hash_cstr(&h, build ? "build" : "check");
    hasher_u32(&h, o->json);
    incr_hash_cstr(&h, o->path);
    incr_hash_cstr(&h, program_std_dir(c));
    /* The c-options change only what a build compiles and links; a check
     * ignores them (test-contract 1). A C source is keyed by its bytes. */
    if (build) {
#ifdef _WIN32
        if (o->output) {
            const char *base = platform_last_separator(o->output);
            incr_hash_cstr(&h, base ? base + 1 : o->output);
        }
#endif
        hasher_u32(&h, o->native_backend);
        hasher_u32(&h, o->ncsrcs);
        for (uint32_t i = 0; i < o->ncsrcs; i++) {
            Hash fh = { 0, 0 };
            file_hash(o->csrcs[i], &fh);
            incr_hash_cstr(&h, o->csrcs[i]);
            hasher_hash(&h, fh);
        }
        hasher_u32(&h, o->nlibs);
        for (uint32_t i = 0; i < o->nlibs; i++)
            incr_hash_cstr(&h, o->libs[i]);
        hasher_u32(&h, o->sanitize);
        hasher_u32(&h, o->opt);
        hasher_u32(&h, o->lto);
        incr_hash_cstr(&h, getenv("CC"));
        incr_hash_cstr(&h, o->runtime);
        hash_runtime(&h, o->runtime);
    }
    return hasher_done(&h);
}

/* ---- Opening ----------------------------------------------------------------------- */

/* Hash the running compiler so changing it invalidates cached runs. */
static bool self_hash(Hash *out)
{
#ifdef __linux__
    return file_hash("/proc/self/exe", out);
#else
    char buf[4096];
    return platform_executable_path(buf, sizeof buf) && file_hash(buf, out);
#endif
}

bool incr_open(Compiler *c, const IncrOptions *o)
{
    struct Incr *in = calloc(1, sizeof *in);
    if (!in)
        fatal("out of memory");
    in->o = *o;
    c->incr = in;
    /* The failures here and in incr_finish are errors of the installation,
     * silent but for the tool failures of --diagnostics=json (test
     * contract 7.1). */
    if (!buildlog_open(&in->log, o->log_path)) {
        tool_fail_json("cannot-write", "cannot write the build log %s", o->log_path);
        return false;
    }
    if (o->cache_dir) {
        in->has_cache = true;
        if (!cache_open(&in->cache, o->cache_dir)) {
            tool_fail_json("cannot-write", "cannot use the cache directory %s", o->cache_dir);
            return false;
        }
        /* Without bhopc's own identity a rebuilt compiler would read an
         * older one's entries (9.2): that is a failure of the cache. */
        if (!self_hash(&in->self)) {
            in->cache.error = true;
            tool_fail_json("cannot-read", "cannot read bhopc's own executable, which keys the cache");
            return false;
        }
        in->key = env_key(c, o, o->build, in->self);
        in->key_check = o->build ? env_key(c, o, false, in->self) : in->key;
    }
    in->world_ok = true;
    in->tokens_ok = true;
    hasher_init(&in->tokens, 7);
    return true;
}

/* ---- The log --------------------------------------------------------------------- */

const char *incr_module_name(Compiler *c, ModuleId m)
{
    Program *p = c->prog;
    Module *mod = module_get(c, m);
    if (m + 1 == p->prelude)
        return "std/builtin";
    if (mod->is_root)
        return ".";
    return sym_text(&c->names, mod->path);
}

const char *incr_canon_type(Compiler *c, TypeId t)
{
    return type_canon_name(c, t);
}

void incr_log_unit(Compiler *c, const char *event, const char *module, const char *decl,
                     const char *file, const char *const *args, uint32_t nargs, bool with_args)
{
    struct Incr *in = c->incr;
    if (!in->log.path)
        return;
    Hasher h;
    hasher_init(&h, 3);
    incr_hash_cstr(&h, event);
    incr_hash_cstr(&h, module);
    incr_hash_cstr(&h, decl);
    incr_hash_cstr(&h, file);
    hasher_u32(&h, nargs);
    for (uint32_t i = 0; i < nargs; i++)
        incr_hash_cstr(&h, args[i]);
    if (!incr_hs_add(&in->logged, hasher_done(&h)))
        return;
    const char *fields[6];
    uint32_t nf = 0;
    if (module) {
        fields[2 * nf] = "module";
        fields[2 * nf + 1] = module;
        nf++;
    }
    if (file) {
        fields[2 * nf] = "file";
        fields[2 * nf + 1] = file;
        nf++;
    }
    if (decl) {
        fields[2 * nf] = "decl";
        fields[2 * nf + 1] = decl;
        nf++;
    }
    buildlog_event(&in->log, event, fields, nf, args, nargs, with_args);
}

const char *incr_decl_log_name(Compiler *c, DeclId d, ModuleId *module, DeclId *named)
{
    Decl *dp = decl_get(c, d);
    if (dp->generic)
        return incr_decl_log_name(c, dp->generic, module, named);
    *module = dp->module;
    Sym name = dp->specialization_name ? dp->specialization_name : dp->name;
    if (dp->kind == DK_FN && dp->owner) {
        DeclId o = dp->owner;
        if (decl_get(c, o)->generic)
            o = decl_get(c, o)->generic;
        if (c->files.items[dp->file]->generated) {
            *named = o;
            return sym_text(&c->names, decl_get(c, o)->name);
        }
        *named = d;
        const char *tn = sym_text(&c->names, decl_get(c, o)->name);
        const char *mn = sym_text(&c->names, name);
        size_t n = strlen(tn) + strlen(mn) + 2;
        char *s = arena_alloc(&c->arena, n);
        snprintf(s, n, "%s.%s", tn, mn);
        return s;
    }
    if (!name)
        return NULL;
    *named = d;
    return sym_text(&c->names, name);
}

void incr_world_file(Compiler *c, const char *path, const unsigned char *text, uint32_t len)
{
    struct Incr *in = c->incr;
    buf_u8(&in->world, W_FILE);
    buf_cstr(&in->world, path);
    buf_hash(&in->world, hash_of(text, len));
}

/* Resource validity depends on both the selected target and the declaring
 * directory boundary. Either symlink can change without changing the bytes. */
void incr_world_resource(Compiler *c, const char *path, const char *resolved,
                         const char *dir, const char *boundary,
                         const unsigned char *text, uint32_t len)
{
    struct Incr *in = c->incr;
    in->tokens_ok = false;
    buf_u8(&in->world, W_RESOURCE);
    buf_cstr(&in->world, path);
    buf_cstr(&in->world, resolved);
    buf_cstr(&in->world, dir);
    buf_cstr(&in->world, boundary);
    buf_hash(&in->world, hash_of(text, len));
}
void incr_resource_failed(Compiler *c)
{
    if (c->incr) {
        c->incr->world_ok = false;
        c->incr->tokens_ok = false;
    }
}

static Hash listing_hash(const char *const *files, uint32_t n)
{
    Hasher h;
    hasher_init(&h, 11);
    hasher_u32(&h, n);
    for (uint32_t i = 0; i < n; i++)
        incr_hash_cstr(&h, files[i]);
    return hasher_done(&h);
}

void incr_world_dir(Compiler *c, const char *path, uint32_t kind, const char *const *files, uint32_t n)
{
    struct Incr *in = c->incr;
    buf_u8(&in->world, W_DIR);
    buf_cstr(&in->world, path);
    buf_u8(&in->world, (uint8_t)kind);
    buf_hash(&in->world, listing_hash(files, kind ? n : 0));
}

/* Keeps the tokens of a file (they live in the arena), for the sources of
 * its declarations (incr_unit.c). */
static void keep_tokens(Compiler *c, const SourceFile *f, const TokenList *toks)
{
    struct Incr *in = c->incr;
    if (f->id >= in->ntoks) {
        uint32_t n = in->ntoks ? in->ntoks : 64;
        while (n <= f->id)
            n *= 2;
        TokenList *t = realloc(in->toks, n * sizeof *t);
        if (!t)
            fatal("out of memory");
        memset(t + in->ntoks, 0, (n - in->ntoks) * sizeof *t);
        in->toks = t;
        in->ntoks = n;
    }
    in->toks[f->id] = *toks;
}

void incr_note_parse(Compiler *c, const SourceFile *f, const struct TokenList *toks)
{
    struct Incr *in = c->incr;
    keep_tokens(c, f, toks);
    ModuleId m = c->prog->files.len > f->id ? c->prog->files.items[f->id].module : 0;
    if (f->stub) {
        /* A module left unchecked (incr_ghost.c): its source is in its
         * summary's key, and the token memo is off. */
        incr_log_unit(c, "x-stub", incr_module_name(c, m), NULL, f->path, NULL, 0, false);
        return;
    }
    incr_log_unit(c, "parse", incr_module_name(c, m), NULL, f->path, NULL, 0, false);
    /* A declaration's source is its tokens, its file and its position
     * (test-contract 7.3), so the token memo hashes each token's kind,
     * flags, bytes, line and column, and the doc comments. */
    Hasher *h = &in->tokens;
    incr_hash_cstr(h, f->path);
    hasher_u32(h, toks->len);
    for (uint32_t i = 0; i < toks->len; i++) {
        const Token *t = &toks->items[i];
        uint32_t head[4] = { t->kind | (uint32_t)t->flags << 8, t->line, t->col, t->len };
        hasher_bytes(h, head, sizeof head);
        hasher_bytes(h, f->text + t->start, t->len);
    }
    hasher_u32(h, toks->ndocs);
    for (uint32_t i = 0; i < toks->ndocs; i++) {
        const DocLine *d = &toks->docs[i];
        uint32_t head[3] = { d->line, d->next_tok, d->len };
        hasher_bytes(h, head, sizeof head);
        hasher_bytes(h, f->text + d->start, d->len);
    }
    if (toks->lex_errors)
        in->tokens_ok = false;
}

void incr_note_generated(Compiler *c, const SourceFile *f, const struct TokenList *toks)
{
    keep_tokens(c, f, toks);
    ModuleId m = c->prog->files.len > f->id ? c->prog->files.items[f->id].module : 0;
    incr_log_unit(c, "x-derive", incr_module_name(c, m), NULL, f->path, NULL, 0, false);
}

void incr_note_interfaces(Compiler *c)
{
    for (ModuleId m = 0; m < c->prog->modules.len; m++)
        if (!module_get(c, m)->stub && !incr_iface_deferred(c, incr_module_name(c, m)))
            incr_log_unit(c, "interface", incr_module_name(c, m), NULL, NULL, NULL, 0, false);
}

void incr_note_checked(Compiler *c, DeclId d)
{
    Decl *dp = decl_get(c, d);
    if (dp->kind == DK_NONE || dp->generic || (dp->attrs & DA_EXTERN))
        return;
    ModuleId m;
    DeclId named;
    const char *name = incr_decl_log_name(c, d, &m, &named);
    if (name)
        incr_log_unit(c, "check", incr_module_name(c, m), name, NULL, NULL, 0, false);
}

/* Logs the codegen of a declaration with its type arguments. */
void incr_log_codegen(Compiler *c, DeclId d, const TypeId *targs, uint32_t ntargs)
{
    ModuleId m;
    DeclId named;
    const char *name = incr_decl_log_name(c, d, &m, &named);
    if (!name)
        return;
    const char **args = NULL;
    if (ntargs) {
        args = arena_alloc(&c->arena, ntargs * sizeof *args);
        for (uint32_t i = 0; i < ntargs; i++)
            args[i] = type_canon_name(c, targs[i]);
    }
    incr_log_unit(c, "codegen", incr_module_name(c, m), name, NULL, args, ntargs, ntargs > 0);
}

/* The code of a type: logged under its declaration, with the arguments
 * of an instantiation. */
static void log_type_code(Compiler *c, TypeId t)
{
    TypeKind k = type_kind(c, t);
    if (k != TY_STRUCT && k != TY_ENUM && k != TY_UNION && k != TY_DISTINCT)
        return;
    DeclId d = type_decl(c, t);
    Decl *dp = decl_get(c, d);
    if (dp->generic)
        incr_log_codegen(c, dp->generic, dp->targs, decl_get(c, dp->generic)->ntparams);
    else
        incr_log_codegen(c, d, NULL, 0);
}

void incr_note_codegen(Compiler *c, const struct KirProgram *kp, const TypeId *types, uint32_t ntypes)
{
    if (!c->incr || !c->incr->log.path)
        return;
    for (uint32_t i = 0; i < kp->bodies.len; i++) {
        const KirBody *b = kp->bodies.items[i];
        const KirInstance *inst = &kp->instances.items[b->inst];
        DeclId fn = inst->fn ? inst->fn : b->fn;
        if (!fn) {
            incr_log_unit(c, "x-structural", NULL, NULL, NULL, NULL, 0, false);
            continue;
        }
        Decl *dp = decl_get(c, fn);
        if (dp->attrs & DA_EXTERN)
            continue;
        incr_log_codegen(c, fn, inst->targs, inst->ntargs);
    }
    for (uint32_t i = 0; i < kp->globals.len; i++)
        incr_log_codegen(c, kp->globals.items[i], NULL, 0);
    for (uint32_t i = 1; i < kp->drops.len; i++)
        log_type_code(c, kp->drops.items[i].type);
    for (uint32_t i = 1; i < kp->formatters.len; i++)
        log_type_code(c, kp->formatters.items[i].type);
    for (uint32_t i = 1; i < kp->vtables.len; i++)
        log_type_code(c, kp->vtables.items[i].type);
    for (uint32_t i = 0; i < ntypes; i++)
        log_type_code(c, types[i]);
}

void incr_note_link(Compiler *c)
{
    if (c->incr)
        incr_log_unit(c, "link", NULL, NULL, NULL, NULL, 0, false);
}

void incr_note_compile(Compiler *c, const char *module)
{
    if (c->incr)
        incr_log_unit(c, "x-compile", module, NULL, NULL, NULL, 0, false);
}

/* ---- Diagnostics --------------------------------------------------------------- */

void incr_print_diags(Compiler *c)
{
    struct Incr *in = c->incr;
    if (!in) {
        diags_print(c);
        return;
    }
    char *text = NULL;
    size_t len = 0;
    FILE *m = platform_capture_open(&text, &len);
    if (!m)
        fatal("out of memory");
    diags_write(c, m);
    if (!platform_capture_finish(m, &text, &len))
        fatal("cannot capture diagnostics");
    fwrite(text, 1, len, stderr);
    fflush(stderr);
    buf_bytes(&in->diag_text, text, len);
    free(text);
}

/* ---- The memos (DESIGN.md 9.4) ------------------------------------------------------ */

/* Whether the world recorded in r is the world now: every file has the
 * bytes it had, every directory lists as it did. Consumes the entries. */
static bool world_holds(Compiler *c, Rd *r)
{
    uint32_t n = rd_u32(r);
    for (uint32_t i = 0; i < n && !r->bad; i++) {
        uint8_t kind = rd_u8(r);
        char *path = rd_strdup(r, &c->arena);
        if (kind == W_RESOURCE) {
            char *selected = rd_strdup(r, &c->arena);
            char *dir = rd_strdup(r, &c->arena);
            char *boundary = rd_strdup(r, &c->arena);
            Hash want = rd_hash(r), now;
            char *resolved = platform_real_path_alloc(path);
            bool same = resolved && !strcmp(resolved, selected);
            free(resolved);
            char *base = platform_real_path_alloc(dir);
            same = same && base && !strcmp(base, boundary);
            free(base);
            if (r->bad || !same || !file_hash(path, &now) || !hash_eq(now, want))
                return false;
        } else if (kind == W_FILE) {
            Hash want = rd_hash(r), now;
            if (r->bad || !file_hash(path, &now) || !hash_eq(now, want))
                return false;
        } else if (kind == W_DIR) {
            uint8_t listed = rd_u8(r);
            Hash want = rd_hash(r);
            const char *const *files;
            uint32_t nf;
            uint32_t now = program_module_dir(c, path, &files, &nf);
            if (r->bad || now != listed || !hash_eq(listing_hash(files, now ? nf : 0), want))
                return false;
        } else {
            return false;
        }
    }
    return !r->bad;
}

/* Copies the cached file (kind, h), whose bytes hash to `want` when it is
 * set, to path. False if the cache does not hold it; an error writing
 * path is an error of the installation. */
static bool put_file(Compiler *c, const char *kind, Hash h, const Hash *want, const char *path)
{
    struct Incr *in = c->incr;
    size_t len;
    uint8_t *data = cache_read(&in->cache, kind, h, &len);
    if (!data)
        return false;
    if (want && !hash_eq(hash_of(data, len), *want)) {
        free(data);
        return false;
    }
    if (!platform_write_atomic(path, data, len, NULL, 0, PLATFORM_WRITE_EXECUTABLE))
        in->cache.error = true;
    free(data);
    return true;
}

#ifdef __APPLE__
/* A Darwin executable's companion bundle has one DWARF file, named after
 * -o, and a plist. Cache the contents independently of the output path. */
static char *dsym_path(Compiler *c, bool plist, bool create_dirs)
{
    const char *output = c->incr->o.output;
    const char *base = strrchr(output, '/');
    base = base ? base + 1 : output;
    size_t n = strlen(output) + strlen(base) + 64;
    char *path = arena_alloc(&c->arena, n);
    static const char *const dirs[] = { ".dSYM", ".dSYM/Contents",
        ".dSYM/Contents/Resources", ".dSYM/Contents/Resources/DWARF" };
    if (create_dirs) {
        for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
            snprintf(path, n, "%s%s", output, dirs[i]);
            if (mkdir(path, 0755) != 0 && errno != EEXIST)
                return NULL;
        }
    }
    if (plist)
        snprintf(path, n, "%s.dSYM/Contents/Info.plist", output);
    else
        snprintf(path, n, "%s.dSYM/Contents/Resources/DWARF/%s", output, base);
    return path;
}
#endif

#ifdef _WIN32
static char *pdb_path(Compiler *c)
{
    const char *output = c->incr->o.output;
    const char *slash = platform_last_separator(output);
    const char *dot = strrchr(slash ? slash + 1 : output, '.');
    size_t n = dot ? (size_t)(dot - output) : strlen(output);
    char *path = arena_alloc(&c->arena, n + sizeof ".pdb");
    memcpy(path, output, n);
    memcpy(path + n, ".pdb", sizeof ".pdb");
    return path;
}
#endif

/* Copies the cached executable `h` to -o. False if the cache does not
 * hold it. */
static bool put_exe(Compiler *c, Hash h)
{
    if (!put_file(c, "exe", h, &h, c->incr->o.output))
        return false;
#ifdef _WIN32
    if (!c->incr->o.native_backend &&
        !put_file(c, "pdb", h, NULL, pdb_path(c)))
        return false;
#endif
#ifdef __APPLE__
    char *dwarf = dsym_path(c, false, true), *plist = dsym_path(c, true, false);
    if (!dwarf || !put_file(c, "dsym", h, NULL, dwarf)
        || !put_file(c, "dsym-plist", h, NULL, plist))
        return false;
#endif
    return true;
}

bool incr_file_get(Compiler *c, const char *kind, Hash key, const char *path)
{
    struct Incr *in = c->incr;
    return in && in->has_cache && put_file(c, kind, key, NULL, path);
}

void incr_file_put(Compiler *c, const char *kind, Hash key, const char *path)
{
    struct Incr *in = c->incr;
    if (!in || !in->has_cache)
        return;
    size_t len;
    uint8_t *data = read_whole(path, &len);
    if (!data)
        return;
    cache_write(&in->cache, kind, key, data, len);
    free(data);
}

/* The link of a build (test-contract 7.3 rule 5): an executable linked
 * from the same objects with the same command, by its bytes' hash. */
bool incr_link_get(Compiler *c, Hash key)
{
    struct Incr *in = c->incr;
    if (!in || !in->has_cache)
        return false;
    size_t len;
    uint8_t *data = cache_read(&in->cache, "link", key, &len);
    if (!data)
        return false;
    bool ok = false;
    if (len == 16) {
        Rd r = rd_init(data, len);
        ok = put_exe(c, rd_hash(&r));
    }
    free(data);
    return ok;
}

static bool store_exe(Compiler *c, Hash *out);

void incr_link_put(Compiler *c, Hash key)
{
    struct Incr *in = c->incr;
    Hash exe;
    if (!in || !in->has_cache || !store_exe(c, &exe))
        return;
    Buf b = { 0 };
    buf_hash(&b, exe);
    cache_write(&in->cache, "link", key, b.p, b.len);
    buf_free(&b);
}

/* Replays a memo's result: its status, standard error and executable.
 * -1 when the result cannot be replayed (its executable is gone). */
static int replay(Compiler *c, Rd *r)
{
    struct Incr *in = c->incr;
    uint8_t status = rd_u8(r);
    uint32_t len;
    const char *text = rd_str(r, &len);
    uint8_t has_exe = rd_u8(r);
    Hash exe = rd_hash(r);
    if (r->bad || status > 1 || (in->o.build && status == 0 && !has_exe))
        return -1;
    if (in->o.build && has_exe && !put_exe(c, exe))
        return -1;
    fwrite(text, 1, len, stderr);
    fflush(stderr);
    buf_bytes(&in->diag_text, text, len);
    in->memo_hit = true;
    return status;
}

static Hash pair_key(Hash a, Hash b)
{
    Hasher h;
    hasher_init(&h, 5);
    hasher_hash(&h, a);
    hasher_hash(&h, b);
    return hasher_done(&h);
}

int incr_run_memo(Compiler *c)
{
    struct Incr *in = c->incr;
    if (!in->has_cache || !in->o.memo_ok)
        return -1;
    size_t len;
    uint8_t *idx = cache_read(&in->cache, "memoidx", in->key, &len);
    if (!idx)
        return -1;
    Rd ir = rd_init(idx, len);
    uint32_t n = rd_u32(&ir);
    int result = -1;
    for (uint32_t i = 0; i < n && i < MEMO_CANDIDATES && !ir.bad && result < 0; i++) {
        Hash wh = rd_hash(&ir);
        size_t elen;
        uint8_t *e = cache_read(&in->cache, "memo", pair_key(in->key, wh), &elen);
        if (!e)
            continue;
        Rd r = rd_init(e, elen);
        if (rd_u32(&r) == CACHE_FORMAT && world_holds(c, &r))
            result = replay(c, &r);
        free(e);
    }
    free(idx);
    return result;
}

static Hash token_key(struct Incr *in, Hash env)
{
    Hasher h = in->tokens;
    hasher_hash(&h, env);
    return hasher_done(&h);
}

/* Whether this run's result may be keyed by its tokens: nothing it read
 * is outside its parsed files. */
static bool tokens_usable(Compiler *c)
{
    struct Incr *in = c->incr;
    if (!in->tokens_ok || !in->world_ok || !in->o.memo_ok)
        return false;
    /* Files of modules left unchecked are not all parsed. */
    if (in->gm && (in->ghosts || in->attempt))
        return false;
    return true;
}

int incr_token_memo(Compiler *c)
{
    struct Incr *in = c->incr;
    if (!in->has_cache || !tokens_usable(c))
        return -1;
    size_t len;
    uint8_t *e = cache_read(&in->cache, "tokmemo", token_key(in, in->key), &len);
    if (!e)
        return -1;
    Rd r = rd_init(e, len);
    int result = rd_u32(&r) == CACHE_FORMAT ? replay(c, &r) : -1;
    free(e);
    if (result >= 0)
        in->memo_hit = false;   /* the world is new: remember it */
    return result;
}

/* The result part of a memo entry. */
static void put_result(Buf *b, int status, const Buf *text, bool has_exe, Hash exe)
{
    buf_u8(b, (uint8_t)status);
    buf_str(b, (const char *)text->p, text->len);
    buf_u8(b, has_exe);
    buf_hash(b, exe);
}

/* Stores the run memo of `key` for this world, and adds the world to the
 * key's index, newest first. */
static void store_run_memo(Compiler *c, Hash key, Hash wh, const Buf *entry)
{
    struct Incr *in = c->incr;
    cache_write(&in->cache, "memo", pair_key(key, wh), entry->p, entry->len);
    size_t len;
    uint8_t *old = cache_read(&in->cache, "memoidx", key, &len);
    Buf idx = { 0 };
    uint32_t n = 0;
    Hash keep[MEMO_CANDIDATES];
    if (old) {
        Rd r = rd_init(old, len);
        uint32_t m = rd_u32(&r);
        for (uint32_t i = 0; i < m && !r.bad && n < MEMO_CANDIDATES - 1; i++) {
            Hash h = rd_hash(&r);
            if (!r.bad && !hash_eq(h, wh))
                keep[n++] = h;
        }
        free(old);
    }
    buf_u32(&idx, n + 1);
    buf_hash(&idx, wh);
    for (uint32_t i = 0; i < n; i++)
        buf_hash(&idx, keep[i]);
    cache_write(&in->cache, "memoidx", key, idx.p, idx.len);
    buf_free(&idx);
}

/* Stores the result of this run under both memos, for `key`. */
static void store_memos(Compiler *c, Hash key, int status, bool has_exe, Hash exe)
{
    struct Incr *in = c->incr;
    Buf world = { 0 };
    buf_u32(&world, CACHE_FORMAT);
    /* The entries were written without their count. */
    uint32_t count = 0;
    {
        Rd r = rd_init(in->world.p, in->world.len);
        while (!rd_end(&r)) {
            uint8_t kind = rd_u8(&r);
            uint32_t l;
            rd_str(&r, &l);
            if (kind == W_RESOURCE) {
                (void)rd_str(&r, &l);  /* canonical resource */
                (void)rd_str(&r, &l);  /* lexical declaring directory */
                (void)rd_str(&r, &l);  /* canonical containment boundary */
            }
            if (kind == W_DIR)
                rd_u8(&r);
            rd_hash(&r);
            count++;
        }
    }
    buf_u32(&world, count);
    buf_bytes(&world, in->world.p, in->world.len);
    Hash wh = hash_of(world.p, world.len);
    put_result(&world, status, &in->diag_text, has_exe, exe);
    store_run_memo(c, key, wh, &world);
    buf_free(&world);
    if (c->prog && tokens_usable(c)) {
        Buf t = { 0 };
        buf_u32(&t, CACHE_FORMAT);
        put_result(&t, status, &in->diag_text, has_exe, exe);
        cache_write(&in->cache, "tokmemo", token_key(in, key), t.p, t.len);
        buf_free(&t);
    }
}

/* Stores the executable just linked, keyed by its bytes. */
static bool store_exe(Compiler *c, Hash *out)
{
    struct Incr *in = c->incr;
    size_t len;
    uint8_t *data = read_whole(in->o.output, &len);
    if (!data)
        return false;
    *out = hash_of(data, len);
    if (!cache_has(&in->cache, "exe", *out))
        cache_write(&in->cache, "exe", *out, data, len);
    free(data);
#ifdef _WIN32
    if (!in->o.native_backend && !cache_has(&in->cache, "pdb", *out)) {
        data = read_whole(pdb_path(c), &len);
        if (!data)
            return false;
        cache_write(&in->cache, "pdb", *out, data, len);
        free(data);
    }
#endif
#ifdef __APPLE__
    for (int plist = 0; plist < 2; plist++) {
        const char *kind = plist ? "dsym-plist" : "dsym";
        data = read_whole(dsym_path(c, plist != 0, false), &len);
        if (!data)
            return false;
        if (!cache_has(&in->cache, kind, *out))
            cache_write(&in->cache, kind, *out, data, len);
        free(data);
    }
#endif
    return true;
}

int incr_finish(Compiler *c, int status)
{
    struct Incr *in = c->incr;
    if (!in)
        return status;
    if (in->has_cache && !in->memo_hit && in->o.memo_ok && in->world_ok && !c->unimplemented
        && (status == 0 || status == 1) && (status == 1) == (c->error_count > 0) && c->prog) {
        bool has_exe = false;
        Hash exe = { 0, 0 };
        if (in->o.build && status == 0 && !in->o.nlibs && !in->o.ncsrcs)
            has_exe = store_exe(c, &exe);
        /* An executable linked with -l libraries depends on their files,
         * and one with C sources on the headers they include, which no
         * key covers: it is not kept (has_exe stays false). */
        if (!in->o.build || status == 1 || has_exe) {
            store_memos(c, in->key, status, has_exe, exe);
            /* A check of these files reports what this build did. */
            if (in->o.build && status == 0)
                store_memos(c, in->key_check, 0, false, exe);
        }
    }
    incr_units_finish(c, in->has_cache && !in->memo_hit && !c->unimplemented
                             && (status == 0 || status == 1) && (status == 1) == (c->error_count > 0));
    bool bad = in->has_cache && in->cache.error;
    if (bad)
        tool_fail_json("cannot-write", "cannot write the cache directory %s, or the executable from it",
                       in->o.cache_dir);
    if (!buildlog_close(&in->log)) {
        bad = true;
        tool_fail_json("cannot-write", "cannot write the build log %s", in->o.log_path);
    }
    buf_free(&in->world);
    incr_ghost_free(in);
    buf_free(&in->diag_text);
    free(in->toks);
    free(in->logged.slots);
    free(in->cache.dir);
    free(in);
    c->incr = NULL;
    return bad ? 2 : status;
}
