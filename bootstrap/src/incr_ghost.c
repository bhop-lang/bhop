/* Modules a run does not check (incr.h; DESIGN.md 9.7).
 *
 * A module whose files and dependencies are those of an earlier run that
 * checked it without diagnostics needs no work of its own: its *summary*
 * (kind "msum", keyed by its name and files) holds what other modules
 * read of it. Before any file is parsed, the run lists and hashes the
 * files of every module, starting from the root and following the
 * imports that summaries name (incr_discover). A module without a summary
 * for its files is *dirty*, and loaded from its source: parsed, its
 * interface computed, its declarations checked or replayed. So are the
 * modules of the standard library. A module that a loaded one imports is
 * loaded from its *stubs*: its files as they were, with the bodies of its
 * non-generic functions blanked, so that every position stays, and the
 * imports nothing left names blanked too. They are parsed for the names
 * and types the modules that import it resolve, and logged as `x-stub`.
 * Its check interfaces are its summary's, and none of its declarations is
 * checked. Any other module is not loaded at all: its summary stands in
 * for it.
 *
 * A summary has variants, one per set of dependencies it was made with:
 * each declaration of another module that the module's interfaces or
 * units read, with its interface for other modules. Whether a variant
 * holds is known once the loaded modules' interfaces are (incr_plan).
 * When none does, the run starts again with that module loaded from its
 * source (main.c), at most twice before every module is. */
#define _POSIX_C_SOURCE 200809L

#include "incr_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include "platform.h"

#include "ast.h"
#include "check_internal.h"
#include "types.h"

/* The attempt from which every module is loaded from its source. */
#define FULL_ATTEMPT 2

/* Seed kinds of a summary. */
enum { SK_FN, SK_TYPE };

static char *xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (!p)
        fatal("out of memory");
    memcpy(p, s, n);
    return p;
}

static Hash name_hash(const char *s, size_t n)
{
    return incr_id_hash("module", 6, s, n);
}

static bool is_std(const char *name)
{
    return !strncmp(name, "std/", 4);
}

static GMod *gm_findn(struct Incr *in, const char *name, size_t n)
{
    uint32_t i = incr_hmap_get(&in->gm_by_name, name_hash(name, n));
    return i && i != HMAP_AMBIGUOUS ? &in->gm[i - 1] : NULL;
}

GMod *incr_gm_find(struct Incr *in, const char *name)
{
    return gm_findn(in, name, strlen(name));
}

/* The module of that name, added when new: its index. */
static uint32_t gm_add(struct Incr *in, const char *name, size_t n)
{
    GMod *g = gm_findn(in, name, n);
    if (g)
        return (uint32_t)(g - in->gm);
    if (in->ngm == in->gm_cap) {
        in->gm_cap = in->gm_cap ? in->gm_cap * 2 : 64;
        GMod *ng = realloc(in->gm, in->gm_cap * sizeof *ng);
        if (!ng)
            fatal("out of memory");
        in->gm = ng;
    }
    g = &in->gm[in->ngm++];
    memset(g, 0, sizeof *g);
    g->name = heap_strndup(name, n);
    incr_hmap_put(&in->gm_by_name, name_hash(name, n), in->ngm);
    return in->ngm - 1;
}

/* ---- Summaries ------------------------------------------------------------------------- */

/* Variant i of a summary entry, through *out positioned after its
 * signature. */
static bool variant_at(const GMod *g, uint32_t i, Rd *out, Hash *sig, size_t *vpos, size_t *vlen)
{
    if (!g->entry)
        return false;
    Rd r = rd_init(g->entry, g->elen);
    if (rd_u32(&r) != CACHE_FORMAT)
        return false;
    uint32_t nv = rd_u32(&r);
    for (uint32_t k = 0; k < nv && !r.bad; k++) {
        uint32_t vl;
        const char *v = rd_str(&r, &vl);
        if (r.bad)
            return false;
        if (k == i) {
            *out = rd_init(v, vl);
            *sig = rd_hash(out);
            *vpos = (size_t)((const uint8_t *)v - g->entry);
            *vlen = vl;
            return !out->bad;
        }
    }
    return false;
}

/* The selected variant of g, positioned after its signature. */
static Rd selected(const GMod *g)
{
    Rd r = rd_init(g->entry + g->vpos, g->vlen);
    rd_hash(&r);
    return r;
}

static void skip_deps(Rd *r)
{
    uint32_t n = rd_u32(r);
    for (uint32_t i = 0; i < n && !r->bad; i++) {
        uint32_t l;
        rd_str(r, &l);
        rd_str(r, &l);
        rd_hash(r);
    }
}

static void skip_imports(Rd *r)
{
    uint32_t n = rd_u32(r);
    for (uint32_t i = 0; i < n && !r->bad; i++) {
        uint32_t l;
        rd_str(r, &l);
    }
}

/* Positions r, after a variant's signature, at its declarations. */
static void to_decls(Rd *r)
{
    skip_deps(r);
    skip_imports(r);
}

static void skip_decls(Rd *r)
{
    uint32_t n = rd_u32(r);
    for (uint32_t i = 0; i < n && !r->bad; i++) {
        uint32_t l;
        rd_str(r, &l);
        rd_hash(r);
        rd_hash(r);
        rd_u32(r);
    }
}

static void skip_units(Rd *r)
{
    uint32_t n = rd_u32(r);
    for (uint32_t i = 0; i < n && !r->bad; i++) {
        uint32_t l;
        rd_str(r, &l);
        rd_hash(r);
    }
}

/* ---- Finding the modules ----------------------------------------------------------- */

/* The bytes of a file, from malloc, or NULL. */
static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = platform_open_read(path);
    if (!f)
        return NULL;
    Buf b = { 0 };
    char chunk[65536];
    size_t n;
    while ((n = fread(chunk, 1, sizeof chunk, f)) > 0)
        buf_bytes(&b, chunk, n);
    bool bad = ferror(f);
    fclose(f);
    if (bad) {
        buf_free(&b);
        return NULL;
    }
    buf_u8(&b, 0);
    *len = b.len - 1;
    return b.p;
}

static const char *base_name(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static Hash stub_key(const char *path, Hash content)
{
    Hasher h;
    hasher_init(&h, 0x57ab);
    hasher_u32(&h, CACHE_FORMAT);
    incr_hash_cstr(&h, path);
    hasher_hash(&h, content);
    return hasher_done(&h);
}

static void discover_files(Compiler *c, uint32_t gi);

/* Lists and hashes module gi's files, and reads its summary entry. The
 * search outlives an attempt, so a module found after the first search
 * (a summary's import, a module loaded) adds its files to the world the
 * next attempt starts from too: else a run memo would hold while one of
 * its files changed. */
static void discover(Compiler *c, uint32_t gi)
{
    struct Incr *in = c->incr;
    size_t at = in->world.len;
    bool ok = in->world_ok;
    in->world_ok = true;
    discover_files(c, gi);
    if (in->world0_set) {
        buf_bytes(&in->world0, in->world.p + at, in->world.len - at);
        in->world_ok0 &= in->world_ok;
    }
    in->world_ok &= ok;
}

static void discover_files(Compiler *c, uint32_t gi)
{
    struct Incr *in = c->incr;
    GMod *g = &in->gm[gi];
    const char *const *files;
    uint32_t nf;
    const char *dir = program_import_dir(c, in->root_dir, in->std_dir, g->name, &files, &nf);
    if (!dir || !nf) {
        g->state = GM_MISSING;
        return;
    }
    g->dir = xstrdup(dir);
    g->files = incr_xcalloc(nf, sizeof *g->files);
    g->fhash = incr_xcalloc(nf, sizeof *g->fhash);
    g->nfiles = nf;
    g->state = GM_DIRTY;
    bool resources = false;
    Hasher fh;
    hasher_init(&fh, 0x6d66);
    incr_hash_cstr(&fh, g->name);
    /* Identical local and bundled sources still have different source paths;
     * never restore the other location's stubs and diagnostic positions. */
    incr_hash_cstr(&fh, g->dir);
    hasher_u32(&fh, nf);
    for (uint32_t i = 0; i < nf; i++) {
        g->files[i] = xstrdup(files[i]);
        size_t len = 0;
        uint8_t *text = slurp(files[i], &len);
        if (!text) {
            /* Unreadable: program_load reports it. */
            in->world_ok = false;
            return;
        }
        /* Resource declarations must be parsed before accepting interfaces.
         * A conservative source scan may also disable summaries for comments. */
        for (size_t j = 0; j + 6 <= len; j++)
            if (!memcmp(text + j, "embed_", 6)) resources = true;
        g->fhash[i] = hash_of(text, len);
        incr_world_file(c, files[i], text, (uint32_t)len);
        free(text);
        incr_hash_cstr(&fh, base_name(files[i]));
        hasher_hash(&fh, g->fhash[i]);
    }
    Hasher h;
    hasher_init(&h, 0x6d73);
    hasher_u32(&h, CACHE_FORMAT);
    hasher_hash(&h, in->self);
    hasher_hash(&h, in->prelude_files);
    hasher_u32(&h, in->is_program);
    hasher_hash(&h, hasher_done(&fh));
    g->mk = hasher_done(&h);
    if (is_std(g->name) || resources)
        return;
    size_t len;
    uint8_t *e = cache_read(&in->cache, "msum", g->mk, &len);
    if (!e)
        return;
    g->entry = e;
    g->elen = len;
    Rd r;
    Hash sig;
    size_t vp, vl;
    if (variant_at(g, 0, &r, &sig, &vp, &vl))
        g->state = GM_CAND;
}

/* Finds the modules candidate gi's summary imports (the same in every
 * variant, as its files are). */
static void expand(Compiler *c, uint32_t gi)
{
    struct Incr *in = c->incr;
    GMod *g = &in->gm[gi];
    if (g->expanded || g->state != GM_CAND)
        return;
    g->expanded = true;
    Rd r;
    Hash sig;
    size_t vp, vl;
    if (!variant_at(g, 0, &r, &sig, &vp, &vl)) {
        g->state = GM_DIRTY;
        return;
    }
    skip_deps(&r);
    uint32_t ni = rd_u32(&r);
    for (uint32_t k = 0; k < ni && !r.bad; k++) {
        uint32_t l;
        const char *s = rd_str(&r, &l);
        if (r.bad)
            break;
        uint32_t ti = gm_add(in, s, l);
        if (in->gm[ti].state == GM_NEW)
            discover(c, ti);
        /* A module that imports one that is gone reports it. */
        if (in->gm[ti].state == GM_MISSING)
            in->gm[gi].promoted = true;
    }
    if (r.bad)
        in->gm[gi].state = GM_DIRTY;
}

void incr_discover(Compiler *c, const char *path, bool as_program)
{
    struct Incr *in = c->incr;
    /* A restarted attempt keeps what the first one found. */
    if (in->attempt)
        return;
    in->ghosts = false;
    if (!in->has_cache || !in->o.memo_ok)
        return;
    const char *std = program_std_dir(c);
    if (!std || platform_file_kind(path) != PLATFORM_DIRECTORY)
        return;
    in->std_dir = xstrdup(std);
    /* program_load joins the root with import paths as given. */
    in->root_dir = xstrdup(path);
    const char *const *files;
    uint32_t nf;
    in->is_program = as_program;
    if (program_module_dir(c, path, &files, &nf))
        for (uint32_t i = 0; i < nf; i++)
            in->is_program |= !strcmp(base_name(files[i]), "main.bhop");
    /* std/prelude first: its declarations are in every unit's
     * environment, so its files are in every summary's key. */
    uint32_t pi = gm_add(in, "std/prelude", 11);
    discover(c, pi);
    GMod *pre = &in->gm[pi];
    if (pre->state == GM_MISSING)
        return;
    Hasher ph;
    hasher_init(&ph, 0x7072);
    for (uint32_t i = 0; i < pre->nfiles; i++)
        hasher_hash(&ph, pre->fhash[i]);
    in->prelude_files = hasher_done(&ph);
    gm_add(in, ".", 1);
    gm_add(in, "std/fmt", 7);
    in->ghosts = true;
    for (uint32_t i = 0; i < in->ngm; i++) {
        if (in->gm[i].state == GM_NEW)
            discover(c, i);
        expand(c, i);
    }
    in->world_ok0 = in->world_ok;
    in->world0.len = 0;
    buf_bytes(&in->world0, in->world.p, in->world.len);
    in->world0_set = true;
}

/* ---- Loading -------------------------------------------------------------------------- */

static bool has_stubs(struct Incr *in, const GMod *g)
{
    for (uint32_t i = 0; i < g->nfiles; i++) {
        /* A stub that then fails to read loads the module from its
         * source (incr_load_failed). */
        if (!cache_present(&in->cache, "stub", stub_key(g->files[i], g->fhash[i])))
            return false;
    }
    return true;
}

uint8_t incr_load_mode(Compiler *c, const char *name)
{
    struct Incr *in = c->incr;
    if (!in || !in->ghosts)
        return GL_FULL;
    GMod *g = incr_gm_find(in, name);
    if (!g) {
        uint32_t gi = gm_add(in, name, strlen(name));
        discover(c, gi);
        expand(c, gi);
        g = &in->gm[gi];
        if (!in->ghosts)
            return GL_FULL;
    }
    if (g->decided)
        return g->loaded;
    g->decided = true;
    bool root = !strcmp(name, ".");
    if (g->state != GM_CAND || g->promoted || is_std(name))
        g->loaded = GL_FULL;
    else if (root && !g->stub_extra)
        g->loaded = GL_NONE;
    else
        g->loaded = has_stubs(in, g) ? GL_STUB : GL_FULL;
    return g->loaded;
}

void incr_load_failed(Compiler *c, const char *name)
{
    GMod *g = c->incr ? incr_gm_find(c->incr, name) : NULL;
    if (g) {
        g->loaded = GL_FULL;
        g->promoted = true;
    }
}

bool incr_is_program(Compiler *c)
{
    return c->incr->is_program;
}

uint32_t incr_pending_loads(Compiler *c, const char ***out)
{
    struct Incr *in = c->incr;
    *out = NULL;
    if (!in || !in->ghosts)
        return 0;
    for (uint32_t i = 0; i < in->ngm; i++) {
        if (in->gm[i].state == GM_NEW)
            discover(c, i);
        expand(c, i);
    }
    if (!in->ghosts)
        return 0;
    uint32_t n = 0;
    const char **names = NULL;
    for (uint32_t i = 0; i < in->ngm; i++) {
        GMod *g = &in->gm[i];
        if (g->decided || g->state == GM_MISSING || !strcmp(g->name, "."))
            continue;
        /* Every module is loaded, from its stubs at least: the kernel
         * call graph is of the whole program, and the edges of a module
         * that is not checked are read with its units' records (12.2;
         * incr_unit.c). */
        if (g->state == GM_DIRTY || g->state == GM_CAND || g->promoted || g->stub_extra || is_std(g->name)) {
            if (!names)
                names = arena_alloc(&c->arena, (in->ngm + 1) * sizeof *names);
            names[n++] = arena_strndup(&c->arena, g->name, strlen(g->name));
        }
    }
    *out = names;
    return n;
}

uint32_t incr_stub_files(Compiler *c, const char *name)
{
    GMod *g = incr_gm_find(c->incr, name);
    return g ? g->nfiles : 0;
}

bool incr_stub_file(Compiler *c, const char *name, uint32_t i, const char **path, char **text, uint32_t *len)
{
    struct Incr *in = c->incr;
    GMod *g = incr_gm_find(in, name);
    if (!g || i >= g->nfiles)
        return false;
    size_t l;
    uint8_t *e = cache_read(&in->cache, "stub", stub_key(g->files[i], g->fhash[i]), &l);
    if (!e)
        return false;
    if (l > UINT32_MAX / 2) {
        free(e);
        return false;
    }
    char *t = arena_alloc(&c->arena, l + 1);
    memcpy(t, e, l);
    t[l] = 0;
    free(e);
    *path = arena_strndup(&c->arena, g->files[i], strlen(g->files[i]));
    *text = t;
    *len = (uint32_t)l;
    return true;
}

/* ---- Attempts ---------------------------------------------------------------------------- */

bool incr_restarting(Compiler *c)
{
    return c->incr && c->incr->restart;
}

void incr_restart_full(Compiler *c)
{
    struct Incr *in = c->incr;
    in->restart = true;
    in->restart_full = true;
}

void incr_restart_text(Compiler *c)
{
    c->incr->restart = true;
    c->incr->need_text = true;
}

uint32_t incr_attempts(Compiler *c)
{
    return c->incr->attempt + 1;
}

void incr_promote(Compiler *c, const char *name)
{
    struct Incr *in = c->incr;
    GMod *g = incr_gm_find(in, name);
    if (g && g->state == GM_CAND)
        g->promoted = true;
    else
        in->restart_full = true;
    in->restart = true;
}

void incr_next_attempt(Compiler *c, Compiler *old)
{
    struct Incr *in = old->incr;
    incr_units_finish(old, false);
    old->incr = NULL;
    c->incr = in;
    in->attempt++;
    in->restart = false;
    if (in->restart_full || in->attempt >= FULL_ATTEMPT)
        in->ghosts = false;
    in->world.len = 0;
    buf_bytes(&in->world, in->world0.p, in->world0.len);
    in->world_ok = in->world_ok0;
    /* The tokens are in the old compiler's arena. */
    free(in->toks);
    in->toks = NULL;
    in->ntoks = 0;
    hasher_init(&in->tokens, 7);
    in->tokens_ok = true;
    in->diag_text.len = 0;
    in->memo_hit = false;
    in->ghost_seeded = false;
    for (uint32_t i = 0; i < in->ngm; i++) {
        GMod *g = &in->gm[i];
        g->decided = g->valid = g->bad = g->wait = false;
        g->loaded = GL_NONE;
        g->mark = 0;
    }
}

/* ---- Planning ---------------------------------------------------------------------------- */

bool incr_ghost_begin(Compiler *c, UnitState *s)
{
    struct Incr *in = c->incr;
    Program *p = c->prog;
    uint32_t n = s->ndecl;
    s->dstub = incr_xcalloc(n + 1, 1);
    for (DeclId d = 1; d < n; d++)
        s->dstub[d] = module_get(c, p->decls.items[d].module)->stub;
    bool any = false;
    for (uint32_t i = 0; i < in->ngm; i++) {
        GMod *g = &in->gm[i];
        if (!in->ghosts) {
            /* Turned off while loading, after a module was loaded from
             * its stubs or left out. */
            if (g->decided && g->loaded != GL_FULL) {
                incr_restart_full(c);
                return false;
            }
            continue;
        }
        any |= gm_ghost(g);
    }
    return any;
}

/* The interface for other modules of declaration (m, k): computed for a
 * loaded one, its selected summary's for one of a module not loaded.
 * *unknown when that module has no summary selected yet. */
static bool value_of(struct Incr *in, UnitState *s, const char *m, uint32_t ml, const char *k, uint32_t kl,
                     Hash *out, bool *unknown)
{
    Hash id = incr_id_hash(m, ml, k, kl);
    uint32_t d = incr_hmap_get(&s->ids, id);
    if (d && d != HMAP_AMBIGUOUS) {
        *out = s->deep_ext[d];
        return true;
    }
    uint32_t g = incr_hmap_get(&s->gids, id);
    if (g && g != HMAP_AMBIGUOUS) {
        *out = s->gdecls[g - 1].deep_ext;
        return true;
    }
    GMod *gm = gm_findn(in, m, ml);
    *unknown = gm && gm_ghost(gm) && !gm->valid;
    return false;
}

/* Whether the dependencies at r hold; consumes them. When they do not
 * only because a module they name has no summary selected, *unknown. */
static bool deps_ok(struct Incr *in, UnitState *s, Rd *r, bool *unknown)
{
    uint32_t n = rd_u32(r);
    bool ok = true, unk = false, definite = false;
    for (uint32_t i = 0; i < n && !r->bad; i++) {
        uint32_t ml, kl;
        const char *m = rd_str(r, &ml), *k = rd_str(r, &kl);
        Hash want = rd_hash(r), now;
        if (r->bad)
            break;
        bool u = false;
        if (!value_of(in, s, m, ml, k, kl, &now, &u)) {
            ok = false;
            unk |= u;
            definite |= !u;
        } else if (!hash_eq(now, want)) {
            ok = false;
            definite = true;
        }
    }
    if (r->bad)
        return false;
    *unknown = !ok && unk && !definite;
    return ok;
}

static void gdecl_add(UnitState *s, Hash id, GDecl g)
{
    if (s->ngdecls == s->gdecl_cap) {
        s->gdecl_cap = s->gdecl_cap ? s->gdecl_cap * 2 : 256;
        GDecl *n = realloc(s->gdecls, s->gdecl_cap * sizeof *n);
        if (!n)
            fatal("out of memory");
        s->gdecls = n;
    }
    s->gdecls[s->ngdecls++] = g;
    incr_hmap_put(&s->gids, id, s->ngdecls);
}

static void gunit_add(UnitState *s, GUnit u)
{
    if (s->ngunits == s->gunit_cap) {
        s->gunit_cap = s->gunit_cap ? s->gunit_cap * 2 : 256;
        GUnit *n = realloc(s->gunits, s->gunit_cap * sizeof *n);
        if (!n)
            fatal("out of memory");
        s->gunits = n;
    }
    s->gunits[s->ngunits++] = u;
}

/* Whether the declarations at r (a variant's) are those of module g
 * loaded from its stubs, with the interfaces computed in this run. */
static bool decls_match(UnitState *s, const GMod *g, Rd r, bool stub)
{
    uint32_t n = rd_u32(&r);
    uint32_t ml = (uint32_t)strlen(g->name);
    for (uint32_t i = 0; i < n && !r.bad; i++) {
        uint32_t kl;
        const char *k = rd_str(&r, &kl);
        Hash deep = rd_hash(&r), deep_ext = rd_hash(&r);
        rd_u32(&r);
        if (r.bad)
            return false;
        uint32_t d = incr_hmap_get(&s->ids, incr_id_hash(g->name, ml, k, kl));
        if (!d || d == HMAP_AMBIGUOUS || s->dstub[d] != stub || !hash_eq(s->deep[d], deep)
            || !hash_eq(s->deep_ext[d], deep_ext))
            return false;
    }
    if (r.bad)
        return false;
    /* And no declaration of the stubs with an identity is new. */
    uint32_t want = 0;
    for (DeclId d = 1; d < s->ndecl; d++)
        want += s->dstub[d] == stub && s->dclass[d] == DC_USER && !strcmp(s->dmod[d], g->name);
    return want == n;
}

/* A module the summaries know whose files are those of a summary: its
 * interface is computed, but logged only when it is not one a summary
 * holds, since none of its inputs changed otherwise (7.3 rule 2). The
 * computing is logged as `x-interface`. */
static bool iface_known(struct Incr *in, const char *name, GMod **out)
{
    if (!in || !in->ghosts)
        return false;
    GMod *g = incr_gm_find(in, name);
    *out = g;
    return g && g->state == GM_CAND && g->decided;
}

bool incr_iface_deferred(Compiler *c, const char *name)
{
    GMod *g;
    return iface_known(c->incr, name, &g);
}

void incr_log_ifaces(Compiler *c, UnitState *s)
{
    struct Incr *in = c->incr;
    for (ModuleId m = 0; m < c->prog->modules.len; m++) {
        Module *mod = module_get(c, m);
        GMod *g;
        const char *name = incr_module_name(c, m);
        if (!mod->files.len || !iface_known(in, name, &g))
            continue;
        bool same = false;
        for (uint32_t v = 0; !same; v++) {
            Rd r;
            Hash sig;
            size_t vp, vl;
            if (!variant_at(g, v, &r, &sig, &vp, &vl))
                break;
            to_decls(&r);
            same = !r.bad && decls_match(s, g, r, mod->stub);
        }
        incr_log_unit(c, same ? "x-interface" : "interface", name, NULL, NULL, NULL, 0, false);
    }
}

/* Takes the declarations and units of g's selected variant, g not
 * loaded. */
static bool take_decls(Compiler *c, UnitState *s, uint32_t gi)
{
    GMod *g = &c->incr->gm[gi];
    Rd r = selected(g);
    to_decls(&r);
    Rd dr = r;
    skip_decls(&r);
    uint32_t nu = rd_u32(&r);
    uint32_t base = s->ngunits;
    for (uint32_t i = 0; i < nu && !r.bad; i++) {
        uint32_t l;
        const char *name = rd_str(&r, &l);
        Hash key = rd_hash(&r);
        if (!r.bad)
            gunit_add(s, (GUnit){ arena_strndup(&c->arena, name, l), key, gi });
    }
    if (r.bad)
        return false;
    uint32_t n = rd_u32(&dr);
    uint32_t ml = (uint32_t)strlen(g->name);
    for (uint32_t i = 0; i < n && !dr.bad; i++) {
        uint32_t kl;
        const char *k = rd_str(&dr, &kl);
        Hash deep = rd_hash(&dr), deep_ext = rd_hash(&dr);
        uint32_t unit = rd_u32(&dr);
        if (dr.bad || unit > nu)
            return false;
        gdecl_add(s, incr_id_hash(g->name, ml, k, kl), (GDecl){ deep, deep_ext, unit ? base + unit : 0, gi });
    }
    return !dr.bad;
}

/* Selects the first variant of gi whose dependencies hold. */
static void select_one(Compiler *c, UnitState *s, uint32_t gi)
{
    struct Incr *in = c->incr;
    GMod *g = &in->gm[gi];
    g->valid = false;
    bool waiting = false;
    for (uint32_t v = 0;; v++) {
        Rd r;
        Hash sig;
        size_t vp, vl;
        if (!variant_at(g, v, &r, &sig, &vp, &vl))
            break;
        bool unknown = false;
        if (!deps_ok(in, s, &r, &unknown)) {
            waiting |= unknown;
            continue;
        }
        if (g->loaded == GL_STUB) {
            skip_imports(&r);
            if (!decls_match(s, g, r, true))
                continue;
        }
        g->valid = true;
        g->vpos = vp;
        g->vlen = vl;
        g->sig = sig;
        break;
    }
    if (g->valid && g->loaded != GL_STUB && !take_decls(c, s, gi))
        g->valid = false;
    /* A module whose summary only waits for another's is checked once
     * that one is, if still needed. */
    g->bad = !g->valid && !waiting;
    g->wait = !g->valid && waiting;
}

static void select_all(Compiler *c, UnitState *s)
{
    struct Incr *in = c->incr;
    incr_hmap_free(&s->gids);
    s->ngdecls = 0;
    s->ngunits = 0;
    for (uint32_t i = 0; i < in->ngm; i++) {
        in->gm[i].mark = 0;
        in->gm[i].valid = false;
    }
    /* Depth first over the imports: each module after those it imports,
     * whose interfaces its variants name. Each frame keeps its reader
     * at the next import and the number left, so a module's imports are
     * read once: O(modules + imports). */
    uint32_t *stack = incr_xcalloc(in->ngm + 1, sizeof *stack);
    uint32_t *left = incr_xcalloc(in->ngm + 1, sizeof *left);
    Rd *rds = incr_xcalloc(in->ngm + 1, sizeof *rds);
    for (uint32_t root = 0; root < in->ngm; root++) {
        if (!gm_ghost(&in->gm[root]) || in->gm[root].mark)
            continue;
        uint32_t sp = 0;
        in->gm[root].mark = 1;
        stack[sp++] = root;
        bool fresh = true;
        while (sp) {
            uint32_t gi = stack[sp - 1];
            GMod *g = &in->gm[gi];
            Rd *r = &rds[sp - 1];
            if (fresh) {
                Hash sig;
                size_t vp, vl;
                left[sp - 1] = 0;
                if (variant_at(g, 0, r, &sig, &vp, &vl)) {
                    skip_deps(r);
                    left[sp - 1] = rd_u32(r);
                }
                fresh = false;
            }
            bool pushed = false;
            while (left[sp - 1] && !r->bad) {
                left[sp - 1]--;
                uint32_t l;
                const char *nm = rd_str(r, &l);
                if (r->bad)
                    break;
                GMod *t = gm_findn(in, nm, l);
                if (!t || t->mark || !gm_ghost(t))
                    continue;
                t->mark = 1;
                stack[sp++] = (uint32_t)(t - in->gm);
                fresh = true;
                pushed = true;
                break;
            }
            if (pushed)
                continue;
            g->mark = 2;
            select_one(c, s, gi);
            sp--;
        }
    }
    free(stack);
    free(left);
    free(rds);
}

bool incr_ghost_choose(Compiler *c, UnitState *s)
{
    struct Incr *in = c->incr;
    /* A dependency of a summary on a module not loaded that is selected
     * after it is checked again once all are. */
    for (int round = 0; round < 2; round++) {
        select_all(c, s);
        bool ok = true;
        for (uint32_t i = 0; i < in->ngm; i++) {
            GMod *g = &in->gm[i];
            if (!gm_ghost(g))
                continue;
            if (g->valid) {
                Rd r = selected(g);
                bool unknown = false;
                g->bad = !deps_ok(in, s, &r, &unknown) && !unknown;
                g->wait = !g->bad && unknown;
            }
            ok &= g->valid && !g->bad && !g->wait;
        }
        if (ok)
            return true;
    }
    return false;
}

void incr_ghost_promote_bad(Compiler *c)
{
    struct Incr *in = c->incr;
    bool any = false;
    for (uint32_t i = 0; i < in->ngm; i++) {
        GMod *g = &in->gm[i];
        if (gm_ghost(g) && g->bad) {
            g->promoted = true;
            any = true;
        }
    }
    for (uint32_t i = 0; i < in->ngm && !any; i++) {
        GMod *g = &in->gm[i];
        if (gm_ghost(g) && g->wait)
            g->promoted = true;
    }
    in->restart = true;
}

bool incr_ghost_units(Compiler *c, UnitState *s)
{
    struct Incr *in = c->incr;
    for (uint32_t i = 0; i < s->nunits; i++) {
        Unit *u = &s->units[i];
        if (!u->members.len || !s->dstub[u->members.items[0]])
            continue;
        u->ghost = true;
        GMod *g = incr_gm_find(in, u->module);
        if (!g || !g->valid) {
            incr_restart_full(c);
            return false;
        }
        Rd r = selected(g);
        to_decls(&r);
        skip_decls(&r);
        uint32_t nu = rd_u32(&r);
        bool found = false;
        size_t want = strlen(u->name);
        for (uint32_t k = 0; k < nu && !r.bad && !found; k++) {
            uint32_t l;
            const char *name = rd_str(&r, &l);
            Hash key = rd_hash(&r);
            if (!r.bad && l == want && !memcmp(name, u->name, l)) {
                u->key = key;
                found = true;
            }
        }
        if (!found) {
            incr_promote(c, u->module);
            return false;
        }
    }
    return true;
}

bool incr_unit_key_of(Compiler *c, const char *m, uint32_t ml, const char *k, uint32_t kl, Hash *key)
{
    UnitState *s = c->incr->us;
    Hash id = incr_id_hash(m, ml, k, kl);
    uint32_t d = incr_hmap_get(&s->ids, id);
    if (d && d != HMAP_AMBIGUOUS) {
        if (!s->unit_of[d])
            return false;
        *key = s->units[s->unit_of[d] - 1].key;
        return true;
    }
    uint32_t g = incr_hmap_get(&s->gids, id);
    if (!g || g == HMAP_AMBIGUOUS || !s->gdecls[g - 1].unit)
        return false;
    *key = s->gunits[s->gdecls[g - 1].unit - 1].key;
    return true;
}

/* ---- Instances the unchecked modules use ------------------------------------------- */

static bool unit_fresh(UnitState *s, DeclId d)
{
    return d && d < s->ndecl && s->unit_of[d] && s->units[s->unit_of[d] - 1].fresh;
}

/* Asks for module m to be loaded, from its stubs at least, next time. */
static void need_loaded(Compiler *c, const char *m, uint32_t ml)
{
    struct Incr *in = c->incr;
    GMod *g = gm_findn(in, m, ml);
    if (g && g->state == GM_CAND)
        g->stub_extra = true;
    else
        in->restart_full = true;
    in->restart = true;
}

/* The seed at r (put_seed): its instance is checked again when `force`,
 * or when its generic or a declaration its arguments name is checked in
 * this run, since its key is then new; a declaration that is not loaded
 * was not, and is asked for. False when r is bad or every module must be
 * loaded from source. */
static bool seed_entry(Compiler *c, UnitState *s, Rd *r, bool force)
{
    struct Incr *in = c->incr;
    uint8_t kind = rd_u8(r);
    uint32_t gml, gkl;
    const char *gm = rd_str(r, &gml), *gk = rd_str(r, &gkl);
    uint32_t nd = rd_u32(r);
    bool fresh = force, loaded = true;
    DeclId gd = incr_find_decl(s, gm, gml, gk, gkl);
    fresh |= unit_fresh(s, gd);
    loaded &= gd != 0;
    Rd names = *r;
    for (uint32_t k = 0; k < nd && !r->bad; k++) {
        uint32_t ml, kl;
        const char *m = rd_str(r, &ml), *kk = rd_str(r, &kl);
        DeclId d = incr_find_decl(s, m, ml, kk, kl);
        fresh |= unit_fresh(s, d);
        loaded &= d != 0;
    }
    uint32_t tl = rd_u32(r);
    const uint8_t *tab = rd_bytes(r, tl);
    uint32_t n = rd_u32(r);
    if (r->bad || n > 4096)
        return false;
    uint32_t *refs = arena_alloc(&c->arena, (n + 1) * sizeof *refs);
    for (uint32_t k = 0; k < n; k++)
        refs[k] = rd_u32(r);
    if (r->bad)
        return false;
    if (!fresh)
        return true;
    if (!loaded) {
        if (!gd)
            need_loaded(c, gm, gml);
        for (uint32_t k = 0; k < nd && !names.bad; k++) {
            uint32_t ml, kl;
            const char *m = rd_str(&names, &ml), *kk = rd_str(&names, &kl);
            if (!incr_find_decl(s, m, ml, kk, kl))
                need_loaded(c, m, ml);
        }
        return true;
    }
    if (in->restart)
        return true;
    Rd tr = rd_init(tab, tl);
    Dec dec = { .c = c, .s = s };
    if (!incr_dec_types(&dec, &tr))
        return false;
    TypeId *args = arena_alloc(&c->arena, (n + 1) * sizeof *args);
    for (uint32_t k = 0; k < n; k++)
        args[k] = incr_dec_ref(&dec, refs[k]);
    const Decl *gp = decl_get(c, gd);
    if (dec.bad || n != gp->ntparams)
        return false;
    in->ghost_seeded = true;
    if (kind == SK_FN)
        check_enqueue_use(c, gd, args, n, gp->file, gp->node);
    else
        instantiate_type(c, gd, args);
    return true;
}

void incr_ghost_seeds(Compiler *c, UnitState *s)
{
    struct Incr *in = c->incr;
    /* Every module a seed needs loaded is asked for in this attempt, so
     * that the next one loads them all, whatever their number. */
    for (uint32_t gi = 0; gi < in->ngm && in->ghosts && !in->restart_full; gi++) {
        GMod *g = &in->gm[gi];
        if (!gm_ghost(g) || !g->valid)
            continue;
        Rd r = selected(g);
        to_decls(&r);
        skip_decls(&r);
        skip_units(&r);
        uint32_t ns = rd_u32(&r);
        for (uint32_t i = 0; i < ns && !r.bad && !in->restart_full; i++)
            if (!seed_entry(c, s, &r, false)) {
                incr_restart_full(c);
                return;
            }
        if (r.bad)
            incr_restart_full(c);
    }
    /* The units an earlier attempt's code needed and did not have
     * (incr_demanded). */
    Rd r = rd_init(in->dseeds.p, in->dseeds.len);
    for (uint32_t i = 0; i < in->ndseeds && !in->restart; i++)
        if (!seed_entry(c, s, &r, true)) {
            incr_restart_full(c);
            return;
        }
}

static bool demanded_seed(Compiler *c, Hash owner, const uint8_t *desc, size_t len, uint8_t kind)
{
    struct Incr *in = c->incr;
    if (!len || !incr_hs_add(&in->dseen, owner))
        return true;
    buf_u8(&in->dseeds, kind);
    buf_bytes(&in->dseeds, desc + 1, len - 1);
    in->ndseeds++;
    /* The modules of its generic and of what its arguments name, when
     * this attempt did not load them. */
    Rd r = rd_init(desc, len);
    (void)rd_u8(&r);
    uint32_t gml, gkl;
    const char *gm = rd_str(&r, &gml), *gk = rd_str(&r, &gkl);
    if (!r.bad && !incr_find_decl(in->us, gm, gml, gk, gkl))
        need_loaded(c, gm, gml);
    uint32_t nd = rd_u32(&r);
    for (uint32_t k = 0; k < nd && !r.bad; k++) {
        uint32_t ml, kl;
        const char *m = rd_str(&r, &ml), *kk = rd_str(&r, &kl);
        if (!r.bad && !incr_find_decl(in->us, m, ml, kk, kl))
            need_loaded(c, m, ml);
    }
    return !r.bad;
}

bool incr_demanded(Compiler *c, Hash owner, const uint8_t *desc, size_t len, bool fn)
{
    return demanded_seed(c, owner, desc, len, fn ? SK_FN : SK_TYPE);
}

/* ---- Dependencies of modules ------------------------------------------------------- */

typedef struct DepEnt {
    Hash id;
    const char *m, *k;
    uint32_t ml, kl;
    Hash h;
} DepEnt;

static int cmp_dep(const void *a, const void *b)
{
    const DepEnt *x = a, *y = b;
    if (x->id.hi != y->id.hi)
        return x->id.hi < y->id.hi ? -1 : 1;
    if (x->id.lo != y->id.lo)
        return x->id.lo < y->id.lo ? -1 : 1;
    return 0;
}

typedef Vec(DepEnt) DepVec;

static void compute_mdeps(Compiler *c, UnitState *s)
{
    Program *p = c->prog;
    uint32_t nm = p->modules.len;
    s->mdeps_done = true;
    s->mdeps = incr_xcalloc(nm + 1, sizeof *s->mdeps);
    s->mndeps = incr_xcalloc(nm + 1, sizeof *s->mndeps);
    s->msig = incr_xcalloc(nm + 1, sizeof *s->msig);
    s->mok = incr_xcalloc(nm + 1, 1);
    DepVec *per = incr_xcalloc(nm + 1, sizeof *per);
    for (uint32_t m = 0; m < nm; m++)
        s->mok[m] = 1;
    /* The edges of the interfaces: to another module's interface for
     * other modules. */
    for (uint32_t e = 0; e < s->efrom.len; e++) {
        DeclId f = s->efrom.items[e], t = s->eto.items[e];
        if (f >= s->ndecl || t >= s->ndecl || !s->dmod[f] || !s->dmod[t] || !strcmp(s->dmod[f], s->dmod[t]))
            continue;
        ModuleId fm = p->decls.items[f].module;
        if (s->dclass[t] == DC_PRELUDE)
            continue;
        if (!s->dkey[t] || s->dclass[t] != DC_USER) {
            s->mok[fm] = 0;
            continue;
        }
        vec_push(&c->arena, &per[fm],
                 ((DepEnt){ s->idh[t], s->dmod[t], s->dkey[t], (uint32_t)strlen(s->dmod[t]),
                            (uint32_t)strlen(s->dkey[t]), s->deep_ext[t] }));
    }
    /* What the units read. */
    for (uint32_t i = 0; i < s->nunits; i++) {
        Unit *u = &s->units[i];
        if (u->ghost || !u->members.len)
            continue;
        ModuleId um = p->decls.items[u->members.items[0]].module;
        Buf b = { 0 };
        uint32_t n = 0;
        if (!incr_unit_deps(c, i, &b, &n)) {
            s->mok[um] = 0;
            buf_free(&b);
            continue;
        }
        Rd r = rd_init(b.p, b.len);
        size_t uml = strlen(u->module);
        for (uint32_t k = 0; k < n && !r.bad; k++) {
            uint32_t ml, kl;
            const char *m = rd_str(&r, &ml), *kk = rd_str(&r, &kl);
            Hash h = rd_hash(&r);
            if (r.bad)
                break;
            if (ml == uml && !memcmp(m, u->module, ml))
                continue;
            char *mc = arena_strndup(&c->arena, m, ml), *kc = arena_strndup(&c->arena, kk, kl);
            vec_push(&c->arena, &per[um], ((DepEnt){ incr_id_hash(m, ml, kk, kl), mc, kc, ml, kl, h }));
        }
        if (r.bad)
            s->mok[um] = 0;
        buf_free(&b);
    }
    for (uint32_t m = 0; m < nm; m++) {
        DepVec *v = &per[m];
        if (v->len > 1)
            qsort(v->items, v->len, sizeof *v->items, cmp_dep);
        Buf b = { 0 };
        uint32_t n = 0;
        for (uint32_t i = 0; i < v->len; i++) {
            const DepEnt *x = &v->items[i];
            if (i && hash_eq(x->id, v->items[i - 1].id)) {
                if (!hash_eq(x->h, v->items[i - 1].h))
                    s->mok[m] = 0;
                continue;
            }
            buf_str(&b, x->m, x->ml);
            buf_str(&b, x->k, x->kl);
            buf_hash(&b, x->h);
            n++;
        }
        s->mdeps[m] = b;
        s->mndeps[m] = n;
        Hasher h;
        hasher_init(&h, 0x6d64);
        hasher_u32(&h, n);
        hasher_bytes(&h, b.p, b.len);
        s->msig[m] = hasher_done(&h);
    }
    free(per);
}

bool incr_module_deps(Compiler *c, ModuleId m, Hash *sig)
{
    UnitState *s = c->incr->us;
    if (!s)
        return false;
    if (!s->mdeps_done)
        compute_mdeps(c, s);
    if (m >= c->prog->modules.len)
        return false;
    *sig = s->msig[m];
    return s->mok[m];
}

Hash incr_cdecl_key(const GMod *g, Hash sig, Hash env)
{
    Hasher h;
    hasher_init(&h, 0xcdec);
    hasher_u32(&h, CACHE_FORMAT);
    hasher_hash(&h, g->mk);
    hasher_hash(&h, sig);
    hasher_hash(&h, env);
    return hasher_done(&h);
}

/* ---- Storing summaries and stubs ------------------------------------------------------ */

/* The stub of file f: function bodies blanked but those of generic and
 * kernel functions, and the imports nothing left names. */
static void write_stub(Compiler *c, UnitState *s, uint32_t f, Hash key)
{
    struct Incr *in = c->incr;
    Program *p = c->prog;
    const SourceFile *sf = c->files.items[f];
    const Ast *ast = file_ast(c, f);
    if (!ast || f >= in->ntoks || !in->toks)
        return;
    uint8_t *text = malloc((size_t)sf->len + 1);
    uint8_t *blank = calloc((size_t)sf->len + 1, 1);
    if (!text || !blank)
        fatal("out of memory");
    memcpy(text, sf->text, sf->len);
    for (DeclId d = 1; d < s->ndecl; d++) {
        const Decl *dp = &p->decls.items[d];
        if (dp->file != f || dp->kind != DK_FN || !dp->node || dp->ntparams)
            continue;
        if (dp->owner && p->decls.items[dp->owner].ntparams)
            continue;
        const Node *fn = ast_node(ast, dp->node);
        if (!(fn->flags & NF_HAS_BODY) || (fn->flags & NF_KERNEL) || !fn->b)
            continue;
        Span bs = ast_span(ast, fn->b);
        for (uint32_t i = bs.start + 1; i + 1 < bs.end && i < sf->len; i++)
            blank[i] = 1;
    }
    /* The names the text still holds, outside the imports. */
    const FileInfo *fi = &p->files.items[f];
    uint8_t *inimp = calloc((size_t)sf->len + 1, 1);
    if (!inimp)
        fatal("out of memory");
    for (uint32_t i = 0; i < fi->imports.len; i++) {
        Span sp = ast_span(ast, fi->imports.items[i].node);
        for (uint32_t k = sp.start; k < sp.end && k < sf->len; k++)
            inimp[k] = 1;
    }
    HashSet names = { 0 };
    const TokenList *tl = &in->toks[f];
    for (uint32_t i = 0; i < tl->len; i++) {
        const Token *t = &tl->items[i];
        if (t->kind == T_IDENT && t->start < sf->len && !blank[t->start] && !inimp[t->start])
            incr_hs_add(&names, hash_of(sf->text + t->start, t->len));
    }
    for (uint32_t i = 0; i < fi->imports.len; i++) {
        const Import *im = &fi->imports.items[i];
        const char *nm = sym_text(&c->names, im->name);
        if (!incr_hs_add(&names, hash_of(nm, strlen(nm))))
            continue;   /* still named */
        Span sp = ast_span(ast, im->node);
        for (uint32_t k = sp.start; k < sp.end && k < sf->len; k++)
            blank[k] = 1;
    }
    free(inimp);
    for (uint32_t i = 0; i < sf->len; i++)
        if (blank[i] && text[i] != '\n' && text[i] != '\r')
            text[i] = ' ';
    cache_write(&in->cache, "stub", key, text, sf->len);
    free(names.slots);
    free(text);
    free(blank);
}

/* A seed of a summary: its kind, generic and arguments, with the
 * declarations they name, and a type table of its own. */
static bool put_seed(Compiler *c, UnitState *s, Buf *b, uint8_t kind, DeclId g, const TypeId *args, uint32_t n)
{
    /* A generic of the prelude too: its instances for the types of
     * other modules are made again when those change. */
    if (!g || g >= s->ndecl || !s->dkey[g] || (s->dclass[g] != DC_USER && s->dclass[g] != DC_PRELUDE))
        return false;
    buf_u8(b, kind);
    buf_cstr(b, s->dmod[g]);
    buf_cstr(b, s->dkey[g]);
    U32Map seen = { 0 };
    DeclList ds = { 0 };
    for (uint32_t i = 0; i < n; i++)
        incr_type_decls(c, args[i], &seen, &ds, 0);
    uint32_t nd = 0;
    for (uint32_t i = 0; i < ds.len; i++) {
        DeclId d = ds.items[i];
        if (d >= s->ndecl || (s->dclass[d] != DC_USER && s->dclass[d] != DC_PRELUDE))
            return false;
        nd += s->dclass[d] != DC_PRELUDE;
    }
    buf_u32(b, nd);
    for (uint32_t i = 0; i < ds.len; i++) {
        DeclId d = ds.items[i];
        if (s->dclass[d] == DC_PRELUDE)
            continue;
        buf_cstr(b, s->dmod[d]);
        buf_cstr(b, s->dkey[d]);
    }
    Enc e = { .c = c, .s = s };
    uint32_t *refs = arena_alloc(&c->arena, (n + 1) * sizeof *refs);
    for (uint32_t i = 0; i < n; i++)
        refs[i] = incr_enc_type(&e, args[i]);
    Buf tab = { 0 };
    buf_u32(&tab, e.n);
    buf_bytes(&tab, e.b.p, e.b.len);
    buf_u32(b, (uint32_t)tab.len);
    buf_bytes(b, tab.p, tab.len);
    buf_u32(b, n);
    for (uint32_t i = 0; i < n; i++)
        buf_u32(b, refs[i]);
    buf_free(&tab);
    buf_free(&e.b);
    return !e.bad;
}

static int cmp_cstr(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

void incr_ghost_store(Compiler *c, UnitState *s, const uint32_t *dg, const uint32_t *dstart)
{
    struct Incr *in = c->incr;
    Program *p = c->prog;
    (void)dg;
    if (!in->gm || !in->std_dir || !in->has_cache || in->memo_hit)
        return;
    uint32_t nm = p->modules.len;
    /* Which modules can have a summary. */
    uint8_t *ok = incr_xcalloc(nm + 1, 1);
    for (ModuleId m = 0; m < nm; m++) {
        Module *mod = module_get(c, m);
        const char *name = incr_module_name(c, m);
        GMod *g = name ? incr_gm_find(in, name) : NULL;
        ok[m] = !mod->stub && !is_std(name) && g && g->state != GM_MISSING && !hash_zero(g->mk)
                && mod->files.len == g->nfiles;
    }
    for (uint32_t i = 0; i < c->diags.len; i++) {
        uint32_t f = c->diags.items[i].file;
        if (f < p->files.len)
            ok[p->files.items[f].module] = 0;
    }
    /* The units of each module, all clean. */
    uint32_t *uhead = incr_xcalloc(nm + 1, sizeof *uhead);
    uint32_t *unext = incr_xcalloc(s->nunits + 1, sizeof *unext);
    uint32_t *uix = incr_xcalloc(s->nunits + 1, sizeof *uix);
    for (uint32_t i = s->nunits; i-- > 0;) {
        Unit *u = &s->units[i];
        if (!u->members.len)
            continue;
        ModuleId m = p->decls.items[u->members.items[0]].module;
        unext[i] = uhead[m];
        uhead[m] = i + 1;
        bool clean = !u->uncacheable && !u->ghost && !u->failed.len && !u->rfailed.len;
        if (u->fresh)
            clean = clean && s->stored && s->stored[i] && dstart[i + 2] == dstart[i + 1];
        else
            clean = clean && u->entry && !u->r_errors && !u->rdiags.len;
        /* A module whose bodies specialize kernel functions keeps no
         * summary, so it is never a ghost: the depth of specializations
         * (12.2) is computed over the whole program's edges each run,
         * and its edges may be where it is reported. */
        for (uint32_t k = 0; k < u->kedges.len && clean; k++)
            clean = !(u->kedges.items[k].flags & KE_SPEC);
        for (uint32_t k = 0; k < u->rkedges.len && clean; k++)
            clean = !(u->rkedges.items[k].flags & KE_SPEC);
        if (!clean)
            ok[m] = 0;
    }
    for (ModuleId m = 0; m < nm; m++) {
        if (!ok[m])
            continue;
        Hash sig;
        if (!incr_module_deps(c, m, &sig))
            continue;
        const char *name = incr_module_name(c, m);
        GMod *g = incr_gm_find(in, name);
        Module *mod = module_get(c, m);
        Buf v = { 0 };
        buf_hash(&v, sig);
        buf_u32(&v, s->mndeps[m]);
        buf_bytes(&v, s->mdeps[m].p, s->mdeps[m].len);
        /* Imports. */
        Vec(const char *) imps = { 0 };
        for (uint32_t i = 0; i < mod->files.len; i++) {
            const FileInfo *fi = &p->files.items[mod->files.items[i]];
            for (uint32_t k = 0; k < fi->imports.len; k++)
                if (fi->imports.items[k].valid)
                    vec_push(&c->arena, &imps, incr_module_name(c, fi->imports.items[k].target));
        }
        if (imps.len > 1)
            qsort(imps.items, imps.len, sizeof *imps.items, cmp_cstr);
        uint32_t ni = 0;
        for (uint32_t i = 0; i < imps.len; i++)
            ni += !i || strcmp(imps.items[i], imps.items[i - 1]);
        buf_u32(&v, ni);
        for (uint32_t i = 0; i < imps.len; i++)
            if (!i || strcmp(imps.items[i], imps.items[i - 1]))
                buf_cstr(&v, imps.items[i]);
        /* Units, numbered within the module. */
        uint32_t nu = 0;
        for (uint32_t i = uhead[m]; i; i = unext[i - 1])
            uix[i - 1] = ++nu;
        uint32_t nd = 0;
        for (DeclId d = 1; d < s->ndecl; d++)
            nd += p->decls.items[d].module == m && s->dclass[d] == DC_USER;
        buf_u32(&v, nd);
        for (DeclId d = 1; d < s->ndecl; d++) {
            if (p->decls.items[d].module != m || s->dclass[d] != DC_USER)
                continue;
            buf_cstr(&v, s->dkey[d]);
            buf_hash(&v, s->deep[d]);
            buf_hash(&v, s->deep_ext[d]);
            buf_u32(&v, s->unit_of[d] ? uix[s->unit_of[d] - 1] : 0);
        }
        buf_u32(&v, nu);
        for (uint32_t i = uhead[m]; i; i = unext[i - 1]) {
            buf_cstr(&v, s->units[i - 1].name);
            buf_hash(&v, s->units[i - 1].key);
        }
        /* Seeds. */
        Buf sb = { 0 };
        uint32_t ns = 0;
        bool good = true;
        for (uint32_t i = uhead[m]; i && good; i = unext[i - 1]) {
            Unit *u = &s->units[i - 1];
            const Seed *sd = u->fresh ? u->seeds.items : u->rseeds.items;
            uint32_t n = u->fresh ? u->seeds.len : u->rseeds.len;
            for (uint32_t k = 0; k < n && good; k++, ns++)
                good = put_seed(c, s, &sb, SK_FN, sd[k].fn, sd[k].args, sd[k].n);
            const TInst *ti = u->fresh ? u->tinsts.items : u->rtinsts.items;
            n = u->fresh ? u->tinsts.len : u->rtinsts.len;
            for (uint32_t k = 0; k < n && good; k++) {
                /* As in a unit's record (encode_record). */
                bool open = false;
                for (uint32_t a = 0; a < ti[k].n && !open; a++)
                    open = type_mentions_var(c, ti[k].args[a]);
                if (open)
                    continue;
                good = put_seed(c, s, &sb, SK_TYPE, ti[k].g, ti[k].args, ti[k].n);
                ns++;
            }
        }
        buf_u32(&v, ns);
        buf_bytes(&v, sb.p, sb.len);
        buf_free(&sb);
        if (good) {
            incr_store_variant(c, "msum", g->mk, &v);
            for (uint32_t i = 0; i < mod->files.len; i++) {
                uint32_t f = mod->files.items[i];
                uint32_t gf = 0;
                while (gf < g->nfiles && strcmp(g->files[gf], c->files.items[f]->path))
                    gf++;
                if (gf == g->nfiles)
                    continue;
                Hash key = stub_key(g->files[gf], g->fhash[gf]);
                if (!cache_has(&in->cache, "stub", key))
                    write_stub(c, s, f, key);
            }
        }
        buf_free(&v);
    }
    free(ok);
    free(uhead);
    free(unext);
    free(uix);
}

void incr_ghost_free(struct Incr *in)
{
    for (uint32_t i = 0; i < in->ngm; i++) {
        GMod *g = &in->gm[i];
        free(g->name);
        free(g->dir);
        for (uint32_t k = 0; k < g->nfiles; k++)
            free(g->files[k]);
        free(g->files);
        free(g->fhash);
        free(g->entry);
    }
    free(in->gm);
    incr_hmap_free(&in->gm_by_name);
    buf_free(&in->world0);
    buf_free(&in->dseeds);
    free(in->dseen.slots);
    free(in->std_dir);
    free(in->root_dir);
}

bool incr_errors_restart(Compiler *c)
{
    struct Incr *in = c->incr;
    if (!in || in->attempt >= FULL_ATTEMPT || in->restart_full || !in->gm)
        return false;
    bool again = in->ghost_seeded && (c->error_count || c->unimplemented);
    /* A diagnostic in a stub, or in an instance checked for a module
     * left unchecked, is reported as a run that checks every module
     * reports it. */
    for (uint32_t i = 0; i < c->diags.len && !again; i++) {
        uint32_t f = c->diags.items[i].file;
        again = f < c->files.len && c->files.items[f]->stub;
    }
    if (again)
        incr_restart_full(c);
    return again;
}
