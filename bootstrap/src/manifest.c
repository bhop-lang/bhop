/* Project manifests (`bhop.manifest`), local dependency resolution, library
 * module discovery, and `bhopc init` project scaffolding. */
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700

#include "manifest.h"
#include "hash.h"
#include "kernel_target.h"
#include "lexer.h"
#include "target.h"

#include <ctype.h>
#include "platform.h"
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* Maximum manifest discovery/scan path in UTF-8 bytes. */
enum { MANIFEST_PATH_CAP = 4096 };

/* Must match OPT_DEBUG in main.c (0 = debug, 1..3 = O1..O3). */
#define MANIFEST_OPT_DEBUG 0

typedef struct ManifestBuf {
    char *data;
    size_t len, cap;
} ManifestBuf;

static void mb_printf(ManifestBuf *b, const char *fmt, ...)
{
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        return;
    }
    if (b->len + (size_t)n + 1 > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 256;
        while (ncap < b->len + (size_t)n + 1)
            ncap *= 2;
        char *nd = realloc(b->data, ncap);
        if (!nd)
            fatal("out of memory");
        b->data = nd;
        b->cap = ncap;
    }
    vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    b->len += (size_t)n;
}

static void mb_free(ManifestBuf *b)
{
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

/* ---- Small filesystem & string helpers ---------------------------------- */

static bool is_dir_path(const char *p)
{
    return platform_file_kind(p) == PLATFORM_DIRECTORY;
}

static bool is_file_path(const char *p)
{
    return platform_file_kind(p) == PLATFORM_FILE;
}

static bool is_skip_dir_name(const char *name)
{
    if (!name || name[0] == '.')
        return true;
    return strcmp(name, "build") == 0 || strcmp(name, "target") == 0 ||
           strcmp(name, "node_modules") == 0 || strcmp(name, "vendor") == 0;
}

static bool is_non_test_kee_name(const char *name)
{
    size_t n = strlen(name);
    if (n <= 5 || strcmp(name + n - 5, ".bhop") != 0)
        return false;
    if (n > 10 && strcmp(name + n - 10, "_test.bhop") == 0)
        return false;
    return true;
}

static char *arena_join(Arena *a, const char *dir, const char *rel)
{
    if (!rel || !*rel || strcmp(rel, ".") == 0)
        return arena_strndup(a, dir, strlen(dir));
    if (platform_path_rooted(rel))
        return arena_strndup(a, rel, strlen(rel));
    size_t dl = strlen(dir), rl = strlen(rel);
    while (dl > 1 && dir[dl - 1] == '/')
        dl--;
    char *out = arena_alloc(a, dl + 1 + rl + 1);
    memcpy(out, dir, dl);
    out[dl] = '/';
    memcpy(out + dl + 1, rel, rl + 1);
    return out;
}

static const char *resolve_real(Arena *a, const char *p)
{
    char buf[MANIFEST_PATH_CAP];
    if (platform_real_path(p, buf, sizeof buf))
        return arena_strndup(a, buf, strlen(buf));
    return arena_strndup(a, p, strlen(p));
}

static const char *dirname_of(Arena *a, const char *path)
{
    const char *slash = platform_last_separator(path);
    if (!slash)
        return arena_strndup(a, ".", 1);
    if (slash == path)
        return arena_strndup(a, "/", 1);
#ifdef _WIN32
    if (slash - path == 2 && path[1] == ':')
        return arena_strndup(a, path, 3);
#endif
    return arena_strndup(a, path, (size_t)(slash - path));
}

static int cmp_cstr(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

bool manifest_is_file_path(const char *path)
{
    if (!path)
        return false;
    const char *base = platform_last_separator(path);
    base = base ? base + 1 : path;
    return strcmp(base, "bhop.manifest") == 0;
}

bool manifest_dir_has_kee(const char *dir)
{
    PlatformDir *d = platform_dir_open(dir);
    if (!d)
        return false;
    bool found = false;
    const char *entry;
    while ((entry = platform_dir_read(d)) != NULL) {
        if (target_host_includes_source(entry, false)) {
            char full[MANIFEST_PATH_CAP];
            snprintf(full, sizeof full, "%s/%s", dir, entry);
            if (is_file_path(full)) {
                found = true;
                break;
            }
        }
    }
    platform_dir_close(d);
    return found;
}

char *manifest_host_line(char *line)
{
    char *s = line;
    while (*s == ' ' || *s == '\t')
        s++;
    if (*s == '#' || *s == '\n' || *s == '\r' || *s == '\0')
        return NULL;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' || s[len - 1] == ' ' || s[len - 1] == '\t'))
        s[--len] = '\0';
    static const char *const prefixes[] = { "macos:", "linux:", "windows:" };
#if defined(_WIN32)
    const char *host = "windows:";
#elif defined(__APPLE__)
    const char *host = "macos:";
#elif defined(__linux__)
    const char *host = "linux:";
#else
    const char *host = "";
#endif
    for (size_t i = 0; i < sizeof prefixes / sizeof *prefixes; i++) {
        size_t n = strlen(prefixes[i]);
        if (strncmp(s, prefixes[i], n) != 0)
            continue;
        if (strcmp(prefixes[i], host) != 0)
            return NULL;
        s += n;
        while (*s == ' ' || *s == '\t')
            s++;
        break;
    }
    return *s ? s : NULL;
}

/* Splits a cleaned manifest line into whitespace-separated tokens (in-place). */
static uint32_t split_tokens(char *s, char **toks, uint32_t max_toks)
{
    uint32_t n = 0;
    while (*s && n < max_toks) {
        while (*s == ' ' || *s == '\t')
            s++;
        if (!*s || *s == '#')
            break;
        toks[n++] = s;
        while (*s && *s != ' ' && *s != '\t' && *s != '#')
            s++;
        if (*s == '#') {
            *s = '\0';
            break;
        }
        if (*s)
            *s++ = '\0';
    }
    return n;
}

/* Returns true if `mpath` contains at least one project-level directive
 * (`package`, `target`, or `dep`). */
static bool manifest_has_project_directives(const char *mpath)
{
    FILE *f = platform_open_read(mpath);
    if (!f)
        return false;
    char line[1024];
    bool found = false;
    while (fgets(line, sizeof line, f)) {
        char *s = manifest_host_line(line);
        if (!s)
            continue;
        char *toks[4];
        uint32_t nt = split_tokens(s, toks, 4);
        if (nt >= 2 && (strcmp(toks[0], "package") == 0 ||
                        strcmp(toks[0], "target") == 0 ||
                        strcmp(toks[0], "dep") == 0)) {
            found = true;
            break;
        }
    }
    fclose(f);
    return found;
}

bool manifest_find_project(const char *start_dir, char *out_path, size_t out_sz)
{
    char cur[MANIFEST_PATH_CAP];
    if (!platform_real_path(start_dir && *start_dir ? start_dir : ".", cur, sizeof cur))
        return false;
    if (is_file_path(cur)) {
        char *slash = strrchr(cur, '/');
        if (slash)
            slash[1] = 0;
    }
    for (int up = 0; up < 16; up++) {
        char cand[MANIFEST_PATH_CAP + 32];
        snprintf(cand, sizeof cand, "%s/bhop.manifest", cur);
        if (is_file_path(cand) && manifest_has_project_directives(cand)) {
            if (strlen(cand) >= out_sz)
                return false;
            memcpy(out_path, cand, strlen(cand) + 1);
            return true;
        }
        char parent[sizeof cand], resolved[sizeof cur];
        snprintf(parent, sizeof parent, "%s/..", cur);
        if (!platform_real_path(parent, resolved, sizeof resolved) || !strcmp(cur, resolved))
            break;
        strcpy(cur, resolved);
    }
    return false;
}

/* ---- Manifest parsing & transitive path dependency resolution ----------- */

typedef Vec(const char *) PathStack;

static bool stack_contains(const PathStack *st, const char *p)
{
    for (uint32_t i = 0; i < st->len; i++)
        if (strcmp(st->items[i], p) == 0)
            return true;
    return false;
}

static bool parse_manifest_opt_tokens(Arena *a, char **toks, uint32_t start, uint32_t nt,
                                      ManifestTarget *mt, const char *mpath, uint32_t lineno,
                                      char *err, size_t err_sz)
{
    for (uint32_t i = start; i < nt; i++) {
        if (strncmp(toks[i], "opt=", 4) == 0) {
            const char *v = toks[i] + 4;
            if (strcmp(v, "debug") == 0)
                mt->opt = MANIFEST_OPT_DEBUG;
            else if (v[0] >= '1' && v[0] <= '3' && v[1] == '\0')
                mt->opt = v[0] - '0';
            else {
                snprintf(err, err_sz, "%s:%u: invalid opt value '%s' (expected 1, 2, 3, or debug)",
                         mpath, lineno, v);
                return false;
            }
        } else if (strncmp(toks[i], "kernel-target=", 14) == 0) {
            const char *p = toks[i] + 14;
            char kerr[256] = { 0 };
            if (!kernel_target_parse_spec(p, strlen(p), &mt->kernel_targets, kerr, sizeof kerr)) {
                snprintf(err, err_sz, "%s:%u: %s", mpath, lineno, kerr);
                return false;
            }
        } else if (strncmp(toks[i], "target-cpu=", 11) == 0) {
            const char *v = toks[i] + 11;
            if (!*v) {
                snprintf(err, err_sz, "%s:%u: empty target-cpu value", mpath, lineno);
                return false;
            }
            mt->target_cpu = arena_strndup(a, v, strlen(v));
        } else if (strncmp(toks[i], "dead-strip=", 11) == 0) {
            const char *v = toks[i] + 11;
            if (strcmp(v, "off") == 0)
                mt->dead_strip = 0;
            else if (strcmp(v, "on") == 0)
                mt->dead_strip = 1;
            else {
                snprintf(err, err_sz, "%s:%u: invalid dead-strip value '%s' (expected on or off)",
                         mpath, lineno, v);
                return false;
            }
        } else {
            snprintf(err, err_sz, "%s:%u: unknown target option '%s'", mpath, lineno, toks[i]);
            return false;
        }
    }
    return true;
}

/* ---- User-global git dependency cache & `bhop.sum` ---------------------- */

bool remove_temp_tree(const char *path)
{
    if (platform_entry_kind(path) == PLATFORM_DIRECTORY) {
        PlatformDir *d = platform_dir_open(path);
        if (!d)
            return false;
        Arena names = {0};
        const char *entry;
        bool ok = true;
        while (ok && (entry = platform_dir_read(d))) {
            if (strcmp(entry, ".") && strcmp(entry, ".."))
                ok = remove_temp_tree(arena_join(&names, path, entry));
        }
        platform_dir_close(d);
        arena_release(&names);
        if (!ok)
            return false;
    }
    return platform_remove_entry(path);
}

static bool hash_tree_rec(Hasher *h, const char *base_dir, const char *rel_prefix)
{
    PlatformDir *d = platform_dir_open(base_dir);
    if (!d)
        return false;
    bool ok = true;
    Arena tmp = { 0 };
    PathStack names = { 0 };
    const char *entry;
    while ((entry = platform_dir_read(d)) != NULL) {
        if (strcmp(entry, ".") == 0 || strcmp(entry, "..") == 0 || strcmp(entry, ".git") == 0)
            continue;
        vec_push(&tmp, &names, arena_strndup(&tmp, entry, strlen(entry)));
    }
    platform_dir_close(d);
    if (names.len > 1)
        qsort(names.items, names.len, sizeof(const char *), cmp_cstr);
    for (uint32_t i = 0; ok && i < names.len; i++) {
        const char *name = names.items[i];
        const char *rel = rel_prefix && *rel_prefix ? arena_join(&tmp, rel_prefix, name) : name;
        const char *full = arena_join(&tmp, base_dir, name);
        PlatformFileKind kind = platform_entry_kind(full);
        if (kind == PLATFORM_DIRECTORY) {
            hasher_str(h, "D:", 2);
            hasher_str(h, rel, strlen(rel));
            ok = hash_tree_rec(h, full, rel);
        } else if (kind == PLATFORM_FILE) {
            hasher_str(h, "F:", 2);
            hasher_str(h, rel, strlen(rel));
            FILE *f = platform_open_read(full);
            if (!f) {
                ok = false;
            } else {
                unsigned char buf[4096];
                size_t nr;
                while ((nr = fread(buf, 1, sizeof buf, f)) > 0)
                    hasher_bytes(h, buf, nr);
                ok = !ferror(f);
                fclose(f);
            }
        } else if (kind == PLATFORM_MISSING) {
            ok = false;
        }
    }
    arena_release(&tmp);
    return ok;
}

static bool hash_tree_hex(const char *dir, char out[33])
{
    Hasher h;
    hasher_init(&h, 0x42484f5044455053ULL);
    if (!hash_tree_rec(&h, dir, ""))
        return false;
    hash_hex(hasher_done(&h), out);
    return true;
}

static bool deps_cache_root(char *out, size_t out_sz)
{
#ifdef _WIN32
    if (platform_windows_env_path(L"BHOPC_DEPS_CACHE", out, out_sz))
        return platform_make_dirs(out);
    size_t suffix = strlen("/bhop/deps");
    if (out_sz > suffix &&
        (platform_windows_env_path(L"XDG_CACHE_HOME", out, out_sz - suffix) ||
         platform_windows_env_path(L"LOCALAPPDATA", out, out_sz - suffix))) {
        memcpy(out + strlen(out), "/bhop/deps", suffix + 1);
        return platform_make_dirs(out);
    }
    return false;
#else
    const char *env = getenv("BHOPC_DEPS_CACHE");
    if (env && *env) {
        int n = snprintf(out, out_sz, "%s", env);
        return n > 0 && (size_t)n < out_sz && platform_make_dirs(out);
    }
    const char *xdg = getenv("XDG_CACHE_HOME");
    if (xdg && *xdg) {
        int n = snprintf(out, out_sz, "%s/bhop/deps", xdg);
        return n > 0 && (size_t)n < out_sz && platform_make_dirs(out);
    }
    const char *home = getenv("HOME");
    if (home && *home) {
        int n = snprintf(out, out_sz, "%s/.cache/bhop/deps", home);
        return n > 0 && (size_t)n < out_sz && platform_make_dirs(out);
    }
    return false;
#endif
}

static bool sum_lookup(const char *sum_path, const char *url, const char *ref,
                       char sha_out[65], char hash_out[33])
{
    FILE *f = platform_open_read(sum_path);
    if (!f)
        return false;
    char line[2048];
    bool found = false;
    while (fgets(line, sizeof line, f)) {
        char *s = manifest_host_line(line);
        if (!s)
            continue;
        char *toks[8];
        uint32_t nt = split_tokens(s, toks, 8);
        if (nt == 5 && strcmp(toks[0], "git") == 0 &&
            strcmp(toks[1], url) == 0 && strcmp(toks[2], ref) == 0) {
            if (strlen(toks[3]) == 40 || strlen(toks[3]) == 64)
                memcpy(sha_out, toks[3], strlen(toks[3]) + 1);
            snprintf(hash_out, 33, "%s", toks[4]);
            found = true;
            break;
        }
    }
    fclose(f);
    return found;
}

static bool sum_record(const char *sum_path, const char *url, const char *ref,
                       const char *sha, const char *tree_hash)
{
    ManifestBuf buf = { 0 };
    bool updated = false;
    FILE *f = platform_open_read(sum_path);
    if (f) {
        char line[2048];
        while (fgets(line, sizeof line, f)) {
            char copy[2048];
            snprintf(copy, sizeof copy, "%s", line);
            char *s = manifest_host_line(copy);
            if (s) {
                char *toks[8];
                uint32_t nt = split_tokens(s, toks, 8);
                if (nt == 5 && strcmp(toks[0], "git") == 0 &&
                    strcmp(toks[1], url) == 0 && strcmp(toks[2], ref) == 0) {
                    mb_printf(&buf, "git %s %s %s %s\n", url, ref, sha, tree_hash);
                    updated = true;
                    continue;
                }
            }
            mb_printf(&buf, "%s", line);
        }
        fclose(f);
    } else {
        mb_printf(&buf, "# Generated by bhopc — content hashes for remote dependencies\n");
    }
    if (!updated)
        mb_printf(&buf, "git %s %s %s %s\n", url, ref, sha, tree_hash);

    bool ok = platform_write_atomic(sum_path, buf.data, buf.len, NULL, 0, PLATFORM_WRITE_DATA);
    mb_free(&buf);
    return ok;
}

static const char *resolve_git_dep(Arena *a, const char *root_project_dir, const char *alias,
                                   const char *url, const char *ref, char *err, size_t err_sz)
{
    char cache_root[MANIFEST_PATH_CAP];
    if (!deps_cache_root(cache_root, sizeof cache_root)) {
        snprintf(err, err_sz, "cannot determine user deps cache directory for git dep '%s'", alias);
        return NULL;
    }

    char url_hex[33];
    hash_hex(hash_of(url, strlen(url)), url_hex);
    const char *repo_bucket = arena_join(a, cache_root, url_hex);
    if (!platform_make_dirs(repo_bucket)) {
        snprintf(err, err_sz, "cannot create cache directory %s: %s", repo_bucket, strerror(errno));
        return NULL;
    }

    const char *sum_path = arena_join(a, root_project_dir, "bhop.sum");

    char pinned_sha[65] = { 0 };
    char pinned_hash[33] = { 0 };
    bool have_sum = sum_lookup(sum_path, url, ref, pinned_sha, pinned_hash);

    /* Fast offline path: exact pinned SHA already in user-global cache! */
    if (have_sum) {
        if (!pinned_sha[0] || strspn(pinned_sha, "0123456789abcdef") != strlen(pinned_sha)) {
            snprintf(err, err_sz, "invalid pinned commit for dependency '%s' in %s", alias, sum_path);
            return NULL;
        }
        const char *cached = arena_join(a, repo_bucket, pinned_sha);
        if (is_dir_path(cached)) {
            char actual_hash[33];
            if (!hash_tree_hex(cached, actual_hash)) {
                snprintf(err, err_sz, "cannot read cached dependency %s", cached);
                return NULL;
            }
            if (strcmp(actual_hash, pinned_hash) != 0) {
                snprintf(err, err_sz,
                         "bhop.sum checksum mismatch for git dep '%s' (%s): expected %s, got %s",
                         alias, cached, pinned_hash, actual_hash);
                return NULL;
            }
            return arena_strndup(a, cached, strlen(cached));
        }
    }

    /* Populate user-global cache atomically via temp dir + rename. */
    static unsigned tmp_seq = 0;
    char *tmp_dir;
    do {
        char name[64];
        snprintf(name, sizeof name, ".tmp-%lu-%u", platform_process_id(), tmp_seq++);
        tmp_dir = arena_join(a, repo_bucket, name);
        if (platform_make_dir(tmp_dir))
            break;
        if (errno != EEXIST) {
            snprintf(err, err_sz, "cannot create checkout directory for '%s'", alias);
            return NULL;
        }
    } while (true);

    char *clone_argv[] = { "git", "clone", "--quiet", "--no-hardlinks", "--no-checkout", "--", (char *)url, tmp_dir, NULL };
    if (platform_run_wait(clone_argv, NULL, 0) != 0) {
        remove_temp_tree(tmp_dir);
        snprintf(err, err_sz, "failed to clone git dependency '%s' from %s", alias, url);
        return NULL;
    }

    const char *checkout_target = have_sum ? pinned_sha : ref;
    char *co_argv[] = { "git", "-C", tmp_dir, "-c", "core.autocrlf=false", "checkout", "--quiet", (char *)checkout_target, NULL };
    if (platform_run_wait(co_argv, NULL, 0) != 0) {
        remove_temp_tree(tmp_dir);
        snprintf(err, err_sz, "failed to checkout '%s' for git dependency '%s'", checkout_target, alias);
        return NULL;
    }

    char resolved_sha[128] = { 0 };
    char *rev_argv[] = { "git", "-C", tmp_dir, "rev-parse", "HEAD", NULL };
    if (platform_run_wait(rev_argv, resolved_sha, sizeof resolved_sha) != 0) {
        remove_temp_tree(tmp_dir);
        snprintf(err, err_sz, "failed to resolve HEAD for git dependency '%s'", alias);
        return NULL;
    }
    size_t slen = strlen(resolved_sha);
    while (slen > 0 && (resolved_sha[slen - 1] == '\n' || resolved_sha[slen - 1] == '\r' || resolved_sha[slen - 1] == ' '))
        resolved_sha[--slen] = '\0';

    /* Strip .git so the cached directory is a clean immutable source snapshot. */
    if (!remove_temp_tree(arena_join(a, tmp_dir, ".git"))) {
        remove_temp_tree(tmp_dir);
        snprintf(err, err_sz, "cannot remove Git metadata for '%s'", alias);
        return NULL;
    }

    char actual_hash[33];
    if (!hash_tree_hex(tmp_dir, actual_hash)) {
        remove_temp_tree(tmp_dir);
        snprintf(err, err_sz, "cannot hash checkout for dependency %s", alias);
        return NULL;
    }
    if (have_sum && strcmp(actual_hash, pinned_hash) != 0) {
        remove_temp_tree(tmp_dir);
        snprintf(err, err_sz,
                 "bhop.sum checksum mismatch for git dep '%s': expected %s, got %s",
                 alias, pinned_hash, actual_hash);
        return NULL;
    }

    const char *final_dir = arena_join(a, repo_bucket, resolved_sha);
    if (!platform_move_dir(tmp_dir, final_dir)) {
        /* Another worktree may have populated the same immutable SHA concurrently. */
        remove_temp_tree(tmp_dir);
        if (!is_dir_path(final_dir)) {
            snprintf(err, err_sz, "cannot move cached git dep '%s' to %s: %s",
                     alias, final_dir, strerror(errno));
            return NULL;
        }
        char existing_hash[33] = "unreadable";
        if (!hash_tree_hex(final_dir, existing_hash) || strcmp(existing_hash, actual_hash) != 0) {
            snprintf(err, err_sz,
                     "bhop.sum checksum mismatch for git dep '%s' (%s): expected %s, got %s",
                     alias, final_dir, actual_hash, existing_hash);
            return NULL;
        }
        memcpy(actual_hash, existing_hash, sizeof actual_hash);
    }

    if (!have_sum && !sum_record(sum_path, url, ref, resolved_sha, actual_hash)) {
        snprintf(err, err_sz, "cannot record dependency in %s", sum_path);
        return NULL;
    }

    return arena_strndup(a, final_dir, strlen(final_dir));
}

static bool load_manifest_recursive(Arena *a, const char *manifest_path, ProjectManifest *root_pm,
                                    bool is_root, PathStack *visiting, PathStack *visited_dirs,
                                    const char **out_lib_root, char *err, size_t err_sz)
{
    const char *abs_mpath = resolve_real(a, manifest_path);
    const char *pkg_dir = dirname_of(a, abs_mpath);

    if (stack_contains(visiting, pkg_dir)) {
        snprintf(err, err_sz, "dependency cycle detected at %s", abs_mpath);
        return false;
    }

    if (is_root) {
        memset(root_pm, 0, sizeof *root_pm);
        root_pm->manifest_path = abs_mpath;
        root_pm->project_dir = pkg_dir;
    }

    if (!stack_contains(visited_dirs, pkg_dir)) {
        vec_push(a, visited_dirs, pkg_dir);
        vec_push(a, &root_pm->manifest_dirs, pkg_dir);
    }

    FILE *f = platform_open_read(abs_mpath);
    if (!f) {
        snprintf(err, err_sz, "cannot open %s: %s", abs_mpath, strerror(errno));
        return false;
    }

    vec_push(a, visiting, pkg_dir);

    typedef struct PendingDep {
        const char *alias;
        const char *raw_path;
        const char *abs_dir;
        uint32_t lineno;
    } PendingDep;
    Vec(PendingDep) pending = { 0 };

    const char *found_lib_root = NULL;
    char line[2048];
    uint32_t lineno = 0;

    while (fgets(line, sizeof line, f)) {
        lineno++;
        char *s = manifest_host_line(line);
        if (!s)
            continue;
        char *toks[32];
        uint32_t nt = split_tokens(s, toks, 32);
        if (nt == 0)
            continue;

        if (strcmp(toks[0], "package") == 0) {
            if (nt < 2 || nt > 3) {
                snprintf(err, err_sz, "%s:%u: `package` expects `<name> [version]`", abs_mpath, lineno);
                fclose(f);
                return false;
            }
            if (is_root) {
                root_pm->pkg_name = arena_strndup(a, toks[1], strlen(toks[1]));
                if (nt == 3)
                    root_pm->pkg_version = arena_strndup(a, toks[2], strlen(toks[2]));
            }
        } else if (strcmp(toks[0], "target") == 0) {
            if (nt < 3) {
                snprintf(err, err_sz, "%s:%u: `target` expects `lib <dir>` or `bin <name> <path>`",
                         abs_mpath, lineno);
                fclose(f);
                return false;
            }
            if (strcmp(toks[1], "lib") == 0) {
                ManifestTarget mt = { .kind = MT_LIB, .opt = -1, .dead_strip = -1 };
                uint32_t opt_start = 3;
                if (nt >= 4 && strchr(toks[2], '=') == NULL && strchr(toks[3], '=') == NULL) {
                    mt.name = arena_strndup(a, toks[2], strlen(toks[2]));
                    mt.root = arena_strndup(a, toks[3], strlen(toks[3]));
                    opt_start = 4;
                } else {
                    mt.name = "lib";
                    mt.root = arena_strndup(a, toks[2], strlen(toks[2]));
                    opt_start = 3;
                }
                mt.abs_root = resolve_real(a, arena_join(a, pkg_dir, mt.root));
                if (!parse_manifest_opt_tokens(a, toks, opt_start, nt, &mt, abs_mpath, lineno, err, err_sz)) {
                    fclose(f);
                    return false;
                }
                if (!found_lib_root)
                    found_lib_root = mt.abs_root;
                if (is_root)
                    vec_push(a, &root_pm->targets, mt);
            } else if (strcmp(toks[1], "bin") == 0) {
                if (nt < 4) {
                    snprintf(err, err_sz, "%s:%u: `target bin` expects `<name> <path>`", abs_mpath, lineno);
                    fclose(f);
                    return false;
                }
                ManifestTarget mt = {
                    .kind = MT_BIN,
                    .name = arena_strndup(a, toks[2], strlen(toks[2])),
                    .root = arena_strndup(a, toks[3], strlen(toks[3])),
                    .abs_root = resolve_real(a, arena_join(a, pkg_dir, toks[3])),
                    .opt = -1,
                    .dead_strip = -1,
                };
                if (!parse_manifest_opt_tokens(a, toks, 4, nt, &mt, abs_mpath, lineno, err, err_sz)) {
                    fclose(f);
                    return false;
                }
                if (is_root)
                    vec_push(a, &root_pm->targets, mt);
            } else {
                snprintf(err, err_sz, "%s:%u: unknown target kind '%s' (expected `lib` or `bin`)",
                         abs_mpath, lineno, toks[1]);
                fclose(f);
                return false;
            }
        } else if (strcmp(toks[0], "dep") == 0) {
            if (nt >= 4 && strcmp(toks[2], "path") == 0) {
                const char *alias = arena_strndup(a, toks[1], strlen(toks[1]));
                const char *raw_path = arena_strndup(a, toks[3], strlen(toks[3]));
                const char *joined = arena_join(a, pkg_dir, raw_path);
                if (!is_dir_path(joined)) {
                    snprintf(err, err_sz, "%s:%u: dependency '%s' directory not found: %s",
                             abs_mpath, lineno, alias, joined);
                    fclose(f);
                    return false;
                }
                PendingDep pd = {
                    .alias = alias,
                    .raw_path = raw_path,
                    .abs_dir = resolve_real(a, joined),
                    .lineno = lineno,
                };
                vec_push(a, &pending, pd);
            } else if (nt >= 5 && strcmp(toks[2], "git") == 0) {
                const char *alias = arena_strndup(a, toks[1], strlen(toks[1]));
                const char *url = arena_strndup(a, toks[3], strlen(toks[3]));
                const char *ref = arena_strndup(a, toks[4], strlen(toks[4]));
                const char *cached_dir = resolve_git_dep(a, root_pm->project_dir, alias, url, ref, err, err_sz);
                if (!cached_dir) {
                    fclose(f);
                    return false;
                }
                PendingDep pd = {
                    .alias = alias,
                    .raw_path = url,
                    .abs_dir = cached_dir,
                    .lineno = lineno,
                };
                vec_push(a, &pending, pd);
            } else {
                snprintf(err, err_sz, "%s:%u: `dep` expects `<alias> path <dir>` or `<alias> git <url> <ref>`",
                         abs_mpath, lineno);
                fclose(f);
                return false;
            }
        } else if (strcmp(toks[0], "dead-strip") == 0) {
            if (nt != 2 || (strcmp(toks[1], "off") != 0 && strcmp(toks[1], "on") != 0)) {
                snprintf(err, err_sz, "%s:%u: `dead-strip` expects `on` or `off`", abs_mpath, lineno);
                fclose(f);
                return false;
            }
            if (strcmp(toks[1], "off") == 0)
                root_pm->no_dead_strip = true;
            else if (is_root)
                root_pm->no_dead_strip = false;
        } else if (strcmp(toks[0], "keep-symbol") == 0) {
            if (nt < 2) {
                snprintf(err, err_sz, "%s:%u: `keep-symbol` expects `<symbol>...`", abs_mpath, lineno);
                fclose(f);
                return false;
            }
            for (uint32_t k = 1; k < nt; k++) {
                const char *sym = arena_strndup(a, toks[k], strlen(toks[k]));
                vec_push(a, &root_pm->keep_symbols, sym);
            }
        } else if (strcmp(toks[0], "target-cpu") == 0) {
            if (nt != 2) {
                snprintf(err, err_sz, "%s:%u: `target-cpu` expects `<cpu>`", abs_mpath, lineno);
                fclose(f);
                return false;
            }
            if (is_root)
                root_pm->target_cpu = arena_strndup(a, toks[1], strlen(toks[1]));
        } else if (strcmp(toks[0], "lib-whole") == 0) {
            if (nt != 2) {
                snprintf(err, err_sz, "%s:%u: `lib-whole` expects `<archive-path>`", abs_mpath, lineno);
                fclose(f);
                return false;
            }
            const char *joined = arena_join(a, pkg_dir, toks[1]);
            const char *resolved = resolve_real(a, joined);
            vec_push(a, &root_pm->whole_libs, resolved);
        }
        /* Existing directives (`flag`, `src`, `lib`, `framework`, `kernel-target`,
         * `kernel`, `info-root`) are handled by the build/info passes. */
    }
    fclose(f);

    /* Resolve dependencies after closing this file. */
    for (uint32_t i = 0; i < pending.len; i++) {
        PendingDep pd = pending.items[i];
        const char *dep_manifest = arena_join(a, pd.abs_dir, "bhop.manifest");
        const char *dep_lib_root = NULL;

        if (is_file_path(dep_manifest)) {
            if (!load_manifest_recursive(a, dep_manifest, root_pm, false, visiting, visited_dirs,
                                         &dep_lib_root, err, err_sz))
                return false;
        } else if (stack_contains(visiting, pd.abs_dir)) {
            snprintf(err, err_sz, "dependency cycle involving '%s' (%s)", pd.alias, pd.abs_dir);
            return false;
        }

        if (!dep_lib_root) {
            /* Default library root for a dependency without an explicit `target lib`:
             * `<dep>/src` if it exists and has `.bhop` files (or subdirs), else `<dep>`. */
            const char *src_dir = arena_join(a, pd.abs_dir, "src");
            if (!manifest_dir_has_kee(pd.abs_dir) && is_dir_path(src_dir))
                dep_lib_root = src_dir;
            else
                dep_lib_root = pd.abs_dir;
        }

        /* Check for conflicting duplicate alias with a different directory. */
        bool exists = false;
        for (uint32_t j = 0; j < root_pm->deps.len; j++) {
            if (strcmp(root_pm->deps.items[j].alias, pd.alias) == 0) {
                if (strcmp(root_pm->deps.items[j].lib_root, dep_lib_root) != 0) {
                    snprintf(err, err_sz,
                             "%s:%u: conflicting dependency alias '%s' (%s vs %s)",
                             abs_mpath, pd.lineno, pd.alias,
                             root_pm->deps.items[j].lib_root, dep_lib_root);
                    return false;
                }
                exists = true;
                break;
            }
        }
        if (!exists) {
            ManifestDep md = {
                .alias = pd.alias,
                .path = pd.raw_path,
                .abs_dir = pd.abs_dir,
                .lib_root = dep_lib_root,
            };
            vec_push(a, &root_pm->deps, md);
        }
    }

    visiting->len--;
    if (out_lib_root)
        *out_lib_root = found_lib_root;
    return true;
}

bool manifest_load(Arena *a, const char *manifest_path, ProjectManifest *out,
                   char *err, size_t err_sz)
{
    PathStack visiting = { 0 };
    PathStack visited = { 0 };
    return load_manifest_recursive(a, manifest_path, out, true, &visiting, &visited,
                                   NULL, err, err_sz);
}

void manifest_build_dep_roots(Arena *a, const ProjectManifest *pm,
                              const DepRoot **out_roots, uint32_t *out_count,
                              const char **out_lib_root)
{
    Vec(DepRoot) roots = { 0 };
    const char *lib_root = NULL;

    for (uint32_t i = 0; i < pm->targets.len; i++) {
        if (pm->targets.items[i].kind == MT_LIB) {
            lib_root = pm->targets.items[i].abs_root;
            break;
        }
    }

    if (pm->pkg_name && lib_root) {
        DepRoot self_root = { .alias = pm->pkg_name, .dir = lib_root };
        vec_push(a, &roots, self_root);
    }

    for (uint32_t i = 0; i < pm->deps.len; i++) {
        DepRoot dr = { .alias = pm->deps.items[i].alias, .dir = pm->deps.items[i].lib_root };
        vec_push(a, &roots, dr);
    }

    *out_roots = roots.items;
    *out_count = roots.len;
    if (out_lib_root)
        *out_lib_root = lib_root;
}

/* ---- Library submodule discovery ---------------------------------------- */

static bool is_manifest_bin_dir(const ProjectManifest *pm, const char *dir)
{
    if (!pm)
        return false;
    char norm[MANIFEST_PATH_CAP];
    const char *cmp = platform_real_path(dir, norm, sizeof norm) ? norm : dir;
    for (uint32_t i = 0; i < pm->targets.len; i++) {
        const ManifestTarget *mt = &pm->targets.items[i];
        if (mt->kind == MT_BIN && mt->abs_root && strcmp(cmp, mt->abs_root) == 0)
            return true;
    }
    return false;
}

static void collect_submods_rec(Arena *a, const char *base_dir, const char *rel_prefix,
                                const ProjectManifest *pm, PathStack *out, int depth)
{
    if (depth > 12)
        return;
    PlatformDir *d = platform_dir_open(base_dir);
    if (!d)
        return;
    PathStack subdirs = { 0 };
    const char *entry;
    while ((entry = platform_dir_read(d)) != NULL) {
        if (is_skip_dir_name(entry))
            continue;
        char full[MANIFEST_PATH_CAP];
        snprintf(full, sizeof full, "%s/%s", base_dir, entry);
        if (is_dir_path(full))
            vec_push(a, &subdirs, arena_strndup(a, entry, strlen(entry)));
    }
    platform_dir_close(d);

    if (subdirs.len > 1)
        qsort(subdirs.items, subdirs.len, sizeof(const char *), cmp_cstr);

    for (uint32_t i = 0; i < subdirs.len; i++) {
        const char *name = subdirs.items[i];
        const char *rel = rel_prefix && *rel_prefix
                              ? arena_join(a, rel_prefix, name)
                              : name;
        const char *full = arena_join(a, base_dir, name);
        if (is_manifest_bin_dir(pm, full))
            continue;
        if (manifest_dir_has_kee(full))
            vec_push(a, out, rel);
        collect_submods_rec(a, full, rel, pm, out, depth + 1);
    }
}

void manifest_collect_lib_submodules(Arena *a, const char *lib_root, const ProjectManifest *pm,
                                     const char *const **out_paths, uint32_t *out_count)
{
    PathStack mods = { 0 };
    collect_submods_rec(a, lib_root, "", pm, &mods, 0);
    *out_paths = mods.items;
    *out_count = mods.len;
}

/* ---- Test module discovery & synthetic harness (`bhopc test`) ----------- */

static bool is_test_kee_name(const char *name)
{
    size_t n = strlen(name);
    return n > 10 && strcmp(name + n - 10, "_test.bhop") == 0 && target_host_includes_source(name, true);
}

static void scan_test_file_fns(Arena *a, const char *full_path, const char *filter, PathStack *out)
{
    Compiler c;
    compiler_init(&c);
    SourceFile *sf = compiler_load_file(&c, full_path);
    if (!sf) {
        arena_release(&c.arena);
        return;
    }
    TokenList tl = lex_file(&c, sf);
    int brace_depth = 0;
    for (uint32_t i = 0; i < tl.len; i++) {
        Token t = tl.items[i];
        if (t.kind == T_LBRACE) {
            brace_depth++;
            continue;
        }
        if (t.kind == T_RBRACE) {
            if (brace_depth > 0)
                brace_depth--;
            continue;
        }
        if (brace_depth != 0)
            continue;
        /* Match top-level `pub fn test_<name>()` (or `fn test_<name>()`). */
        if (t.kind == T_FN && i + 3 < tl.len && tl.items[i + 1].kind == T_IDENT &&
            tl.items[i + 2].kind == T_LPAREN && tl.items[i + 3].kind == T_RPAREN) {
            Token nt = tl.items[i + 1];
            if (nt.len > 5 && memcmp(sf->text + nt.start, "test_", 5) == 0) {
                char *name = arena_strndup(a, (const char *)(sf->text + nt.start), nt.len);
                if (filter && *filter && !strstr(name, filter))
                    continue;
                bool dup = false;
                for (uint32_t j = 0; j < out->len; j++)
                    if (strcmp(out->items[j], name) == 0) { dup = true; break; }
                if (!dup)
                    vec_push(a, out, name);
            }
        }
    }
    arena_release(&c.arena);
}

typedef Vec(TestModule) TestModVec;

static void collect_tests_rec(Arena *a, const char *abs_dir, const char *rel_dir,
                              const char *filter, TestModVec *out, int depth)
{
    if (depth > 12)
        return;
    PlatformDir *d = platform_dir_open(abs_dir);
    if (!d)
        return;
    PathStack test_files = { 0 };
    PathStack subdirs = { 0 };
    const char *entry;
    while ((entry = platform_dir_read(d)) != NULL) {
        if (entry[0] == '.')
            continue;
        char full[MANIFEST_PATH_CAP];
        snprintf(full, sizeof full, "%s/%s", abs_dir, entry);
        if (is_dir_path(full)) {
            if (!is_skip_dir_name(entry))
                vec_push(a, &subdirs, arena_strndup(a, entry, strlen(entry)));
        } else if (is_file_path(full) && is_test_kee_name(entry)) {
            vec_push(a, &test_files, arena_strndup(a, full, strlen(full)));
        }
    }
    platform_dir_close(d);

    if (test_files.len > 1)
        qsort(test_files.items, test_files.len, sizeof(const char *), cmp_cstr);
    if (subdirs.len > 1)
        qsort(subdirs.items, subdirs.len, sizeof(const char *), cmp_cstr);

    if (test_files.len > 0) {
        PathStack fns = { 0 };
        for (uint32_t i = 0; i < test_files.len; i++)
            scan_test_file_fns(a, test_files.items[i], filter, &fns);
        if (fns.len > 0) {
            if (fns.len > 1)
                qsort(fns.items, fns.len, sizeof(const char *), cmp_cstr);
            TestModule tm = {
                .abs_dir = arena_strndup(a, abs_dir, strlen(abs_dir)),
                .rel_name = arena_strndup(a, rel_dir, strlen(rel_dir)),
                .tests = fns.items,
                .ntests = fns.len,
            };
            vec_push(a, out, tm);
        }
    }

    for (uint32_t i = 0; i < subdirs.len; i++) {
        const char *sub = subdirs.items[i];
        const char *child_rel = strcmp(rel_dir, ".") == 0 ? sub : arena_join(a, rel_dir, sub);
        const char *child_abs = arena_join(a, abs_dir, sub);
        collect_tests_rec(a, child_abs, child_rel, filter, out, depth + 1);
    }
}

void manifest_collect_test_modules(Arena *a, const char *root_dir, const char *filter,
                                   TestModule **out_mods, uint32_t *out_count)
{
    TestModVec mods = { 0 };
    const char *abs = resolve_real(a, root_dir);
    collect_tests_rec(a, abs, ".", filter, &mods, 0);
    *out_mods = mods.items;
    *out_count = mods.len;
}

const char *manifest_generate_test_harness(Arena *a, const TestModule *tm)
{
    ManifestBuf b = { 0 };
    mb_printf(&b,
        "import \"std/os\" as __bhop_test_os;\n\n"
        "pub fn main() i32 {\n"
        "    let __args = __bhop_test_os.args() catch { return 2; };\n"
        "    if (__args.len() < 2) {\n");
    for (uint32_t i = 0; i < tm->ntests; i++)
        mb_printf(&b, "        %s();\n", tm->tests[i]);
    mb_printf(&b,
        "        return 0;\n"
        "    }\n"
        "    let __sel = __args[1];\n");
    for (uint32_t i = 0; i < tm->ntests; i++) {
        mb_printf(&b,
            "    if (__sel == \"%s\") {\n"
            "        %s();\n"
            "        return 0;\n"
            "    }\n",
            tm->tests[i], tm->tests[i]);
    }
    mb_printf(&b, "    return 2;\n}\n");
    char *res = arena_strndup(a, b.data ? b.data : "", b.len);
    mb_free(&b);
    return res;
}

/* ---- `bhopc init` implementation ---------------------------------------- */

typedef struct ScannedDir {
    const char *rel_dir;    /* "." for root, else relative path like "cmd/app" */
    bool has_main;
    bool has_pub;
    uint32_t bhop_count;
} ScannedDir;

typedef struct InitScan {
    Arena *a;
    const char *root_dir;
    Vec(ScannedDir) dirs;
    Vec(const char *) c_files;
    Vec(const char *) imports;
} InitScan;

static void record_import(InitScan *sc, const char *imp)
{
    for (uint32_t i = 0; i < sc->imports.len; i++)
        if (strcmp(sc->imports.items[i], imp) == 0)
            return;
    vec_push(sc->a, &sc->imports, arena_strndup(sc->a, imp, strlen(imp)));
}

/* Uses BunnyHopper's lexer to inspect a `.bhop` file for top-level `fn main(`,
 * `pub` declarations, and `import "..."` paths. */
static void scan_kee_file(InitScan *sc, const char *full_path, ScannedDir *sd)
{
    Compiler c;
    compiler_init(&c);
    SourceFile *sf = compiler_load_file(&c, full_path);
    if (!sf) {
        arena_release(&c.arena);
        return;
    }
    TokenList tl = lex_file(&c, sf);
    int brace_depth = 0;
    for (uint32_t i = 0; i < tl.len; i++) {
        Token t = tl.items[i];
        if (t.kind == T_LBRACE) {
            brace_depth++;
            continue;
        }
        if (t.kind == T_RBRACE) {
            if (brace_depth > 0)
                brace_depth--;
            continue;
        }
        if (brace_depth != 0)
            continue;
        if (t.kind == T_PUB)
            sd->has_pub = true;
        if (t.kind == T_FN && i + 2 < tl.len && tl.items[i + 1].kind == T_IDENT &&
            tl.items[i + 2].kind == T_LPAREN) {
            Token nt = tl.items[i + 1];
            if (nt.len == 4 && memcmp(sf->text + nt.start, "main", 4) == 0)
                sd->has_main = true;
        }
        if (t.kind == T_IMPORT && i + 1 < tl.len && tl.items[i + 1].kind == T_STRING) {
            Token st = tl.items[i + 1];
            if (st.len >= 2 && sf->text[st.start] == '"') {
                char *imp = arena_strndup(sc->a, (const char *)(sf->text + st.start + 1), st.len - 2);
                record_import(sc, imp);
            }
        }
    }
    arena_release(&c.arena);
}

static void scan_tree_rec(InitScan *sc, const char *abs_dir, const char *rel_dir, int depth)
{
    if (depth > 12)
        return;
    PlatformDir *d = platform_dir_open(abs_dir);
    if (!d)
        return;

    Vec(const char *) files = { 0 };
    Vec(const char *) subdirs = { 0 };
    const char *entry;
    while ((entry = platform_dir_read(d)) != NULL) {
        if (entry[0] == '.')
            continue;
        char full[MANIFEST_PATH_CAP];
        snprintf(full, sizeof full, "%s/%s", abs_dir, entry);
        if (is_dir_path(full)) {
            if (!is_skip_dir_name(entry))
                vec_push(sc->a, &subdirs, arena_strndup(sc->a, entry, strlen(entry)));
        } else if (is_file_path(full)) {
            vec_push(sc->a, &files, arena_strndup(sc->a, entry, strlen(entry)));
        }
    }
    platform_dir_close(d);

    if (files.len > 1)
        qsort(files.items, files.len, sizeof(const char *), cmp_cstr);
    if (subdirs.len > 1)
        qsort(subdirs.items, subdirs.len, sizeof(const char *), cmp_cstr);

    ScannedDir sd = { .rel_dir = rel_dir };
    for (uint32_t i = 0; i < files.len; i++) {
        const char *fn = files.items[i];
        size_t fl = strlen(fn);
        const char *full = arena_join(sc->a, abs_dir, fn);
        if (is_non_test_kee_name(fn)) {
            sd.bhop_count++;
            scan_kee_file(sc, full, &sd);
        } else if ((fl > 2 && strcmp(fn + fl - 2, ".c") == 0) ||
                   (fl > 2 && strcmp(fn + fl - 2, ".m") == 0)) {
            const char *rel = strcmp(rel_dir, ".") == 0 ? fn : arena_join(sc->a, rel_dir, fn);
            vec_push(sc->a, &sc->c_files, rel);
        }
    }
    if (sd.bhop_count > 0)
        vec_push(sc->a, &sc->dirs, sd);

    for (uint32_t i = 0; i < subdirs.len; i++) {
        const char *sub = subdirs.items[i];
        const char *child_rel = strcmp(rel_dir, ".") == 0 ? sub : arena_join(sc->a, rel_dir, sub);
        const char *child_abs = arena_join(sc->a, abs_dir, sub);
        scan_tree_rec(sc, child_abs, child_rel, depth + 1);
    }
}

static void sanitize_pkg_name(const char *raw, char *out, size_t out_sz)
{
    size_t j = 0;
    for (size_t i = 0; raw[i] && j + 1 < out_sz; i++) {
        unsigned char ch = (unsigned char)raw[i];
        if (isalnum(ch) || ch == '_' || ch == '-')
            out[j++] = (char)tolower(ch);
        else if (j > 0 && out[j - 1] != '-')
            out[j++] = '-';
    }
    while (j > 0 && out[j - 1] == '-')
        j--;
    if (j == 0)
        snprintf(out, out_sz, "app");
    else
        out[j] = '\0';
}

static const char *dir_basename(const char *path)
{
    const char *slash = platform_last_separator(path);
    return slash && slash[1] ? slash + 1 : path;
}

static bool write_text_file(const char *path, const char *content)
{
    FILE *f = platform_open_write(path);
    if (!f)
        return false;
    bool ok = fputs(content, f) != EOF;
    if (fclose(f) != 0)
        ok = false;
    return ok;
}

int bhopc_init(int argc, char **argv)
{
    const char *target_dir = ".";
    bool want_lib = false;
    bool dry_run = false;
    bool force = false;
    bool got_dir = false;

    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--lib") == 0)
            want_lib = true;
        else if (strcmp(a, "--dry-run") == 0)
            dry_run = true;
        else if (strcmp(a, "--force") == 0)
            force = true;
        else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            printf("usage: bhopc init [dir] [--lib] [--dry-run] [--force]\n"
                   "  Inspects [dir] (default `.`) and generates `bhop.manifest`.\n"
                   "  If [dir] has no `.bhop` files, scaffolds a starter project.\n");
            return 0;
        } else if (a[0] == '-') {
            fprintf(stderr, "bhopc init: unknown option: %s\n", a);
            return 2;
        } else if (got_dir) {
            fprintf(stderr, "bhopc init: unexpected extra argument: %s\n", a);
            return 2;
        } else {
            target_dir = a;
            got_dir = true;
        }
    }

    if (!is_dir_path(target_dir)) {
        if (dry_run) {
            fprintf(stderr, "bhopc init: directory does not exist: %s\n", target_dir);
            return 2;
        }
        if (!platform_make_dir(target_dir)) {
            fprintf(stderr, "bhopc init: cannot create directory %s: %s\n", target_dir, strerror(errno));
            return 2;
        }
    }

    Arena arena = { 0 };
    const char *abs_dir = resolve_real(&arena, target_dir);
    const char *mpath = arena_join(&arena, abs_dir, "bhop.manifest");

    if (!dry_run && !force && is_file_path(mpath)) {
        fprintf(stderr, "bhopc init: %s already exists (use --force to overwrite or --dry-run to preview)\n",
                mpath);
        arena_release(&arena);
        return 2;
    }

    char pkg_name[128];
    sanitize_pkg_name(dir_basename(abs_dir), pkg_name, sizeof pkg_name);

    InitScan sc = { .a = &arena, .root_dir = abs_dir };
    scan_tree_rec(&sc, abs_dir, ".", 0);

    ManifestBuf out = { 0 };
    mb_printf(&out, "# Generated by `bhopc init`\n");
    mb_printf(&out, "package %s 0.1.0\n\n", pkg_name);

    bool scaffold_empty = (sc.dirs.len == 0);
    if (scaffold_empty) {
        if (want_lib) {
            mb_printf(&out, "target lib src\n");
            mb_printf(&out, "info-root src\n");
        } else {
            mb_printf(&out, "target bin %s src\n", pkg_name);
        }
    } else {
        /* Separate directories with `main()` from library module directories. */
        Vec(ScannedDir) bins = { 0 };
        Vec(ScannedDir) libs = { 0 };
        for (uint32_t i = 0; i < sc.dirs.len; i++) {
            if (sc.dirs.items[i].has_main)
                vec_push(&arena, &bins, sc.dirs.items[i]);
            else
                vec_push(&arena, &libs, sc.dirs.items[i]);
        }

        const char *inferred_lib_root = NULL;
        if (libs.len > 0 || want_lib) {
            /* Prefer `src` if all library dirs live under `src` (or `src` itself exists). */
            bool all_under_src = libs.len > 0;
            for (uint32_t i = 0; i < libs.len; i++) {
                const char *r = libs.items[i].rel_dir;
                if (strcmp(r, "src") != 0 && strncmp(r, "src/", 4) != 0) {
                    all_under_src = false;
                    break;
                }
            }
            if (all_under_src)
                inferred_lib_root = "src";
            else if (libs.len == 1)
                inferred_lib_root = libs.items[0].rel_dir;
            else
                inferred_lib_root = ".";
            mb_printf(&out, "target lib %s\n", inferred_lib_root);
        }

        for (uint32_t i = 0; i < bins.len; i++) {
            const char *r = bins.items[i].rel_dir;
            char bname[128];
            if (strcmp(r, ".") == 0 || strcmp(r, "src") == 0)
                snprintf(bname, sizeof bname, "%s", pkg_name);
            else
                sanitize_pkg_name(dir_basename(r), bname, sizeof bname);
            mb_printf(&out, "target bin %s %s\n", bname, r);
        }

        if (inferred_lib_root)
            mb_printf(&out, "\ninfo-root %s\n", inferred_lib_root);

        /* Suggest commented `dep` entries for unresolved external import prefixes. */
        Vec(const char *) unresolved = { 0 };
        for (uint32_t i = 0; i < sc.imports.len; i++) {
            const char *imp = sc.imports.items[i];
            if (strncmp(imp, "std/", 4) == 0 || strncmp(imp, "pkg/", 4) == 0)
                continue;
            /* Check if resolved locally under root or inferred lib root. */
            if (is_dir_path(arena_join(&arena, abs_dir, imp)))
                continue;
            if (inferred_lib_root &&
                is_dir_path(arena_join(&arena, arena_join(&arena, abs_dir, inferred_lib_root), imp)))
                continue;
            const char *slash = strchr(imp, '/');
            const char *prefix = slash ? arena_strndup(&arena, imp, (size_t)(slash - imp)) : imp;
            if (strcmp(prefix, pkg_name) == 0)
                continue;
            bool dup = false;
            for (uint32_t j = 0; j < unresolved.len; j++)
                if (strcmp(unresolved.items[j], prefix) == 0) { dup = true; break; }
            if (!dup)
                vec_push(&arena, &unresolved, prefix);
        }
        if (unresolved.len > 0) {
            mb_printf(&out, "\n# Unresolved imports (point to local dependency directories):\n");
            for (uint32_t i = 0; i < unresolved.len; i++)
                mb_printf(&out, "# dep %s path ../%s\n", unresolved.items[i], unresolved.items[i]);
        }

        if (sc.c_files.len > 0) {
            mb_printf(&out, "\n# Native C/ObjC sources found in tree:\n");
            for (uint32_t i = 0; i < sc.c_files.len; i++)
                mb_printf(&out, "# src %s\n", sc.c_files.items[i]);
        }
    }

    if (dry_run) {
        fputs(out.data ? out.data : "", stdout);
        mb_free(&out);
        arena_release(&arena);
        return 0;
    }

    if (!write_text_file(mpath, out.data ? out.data : "")) {
        fprintf(stderr, "bhopc init: cannot write %s: %s\n", mpath, strerror(errno));
        mb_free(&out);
        arena_release(&arena);
        return 2;
    }

    if (scaffold_empty) {
        const char *src_dir = arena_join(&arena, abs_dir, "src");
        if (!is_dir_path(src_dir) && !platform_make_dir(src_dir)) {
            fprintf(stderr, "bhopc init: cannot create %s: %s\n", src_dir, strerror(errno));
            mb_free(&out);
            arena_release(&arena);
            return 2;
        }
        if (want_lib) {
            const char *lib_file = arena_join(&arena, src_dir, "lib.bhop");
            if (!is_file_path(lib_file)) {
                write_text_file(lib_file,
                    "/// Adds two integers.\n"
                    "pub fn add(a: i64, b: i64) i64 {\n"
                    "    return a + b;\n"
                    "}\n");
            }
            printf("initialized library package `%s` in %s\n", pkg_name, abs_dir);
        } else {
            const char *main_file = arena_join(&arena, src_dir, "main.bhop");
            if (!is_file_path(main_file)) {
                ManifestBuf src = { 0 };
                mb_printf(&src,
                    "import \"std/io\";\n\n"
                    "pub fn main() {\n"
                    "    io.print(\"hello from %s\\n\");\n"
                    "}\n", pkg_name);
                write_text_file(main_file, src.data);
                mb_free(&src);
            }
            printf("initialized executable package `%s` in %s\n", pkg_name, abs_dir);
        }
    } else {
        printf("wrote %s\n", mpath);
    }

    mb_free(&out);
    arena_release(&arena);
    return 0;
}

int bhopc_fetch(int argc, char **argv)
{
    const char *mpath = NULL;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("usage: bhopc fetch [<bhop.manifest>]\n"
                   "  Fetches all git dependencies into the user-global cache and updates `bhop.sum`.\n");
            return 0;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "bhopc fetch: unknown option: %s\n", argv[i]);
            return 2;
        } else if (!mpath) {
            mpath = argv[i];
        } else {
            fprintf(stderr, "bhopc fetch: unexpected extra argument: %s\n", argv[i]);
            return 2;
        }
    }
    char discovered[MANIFEST_PATH_CAP];
    if (!mpath) {
        if (!manifest_find_project(".", discovered, sizeof discovered)) {
            fprintf(stderr, "bhopc fetch: no bhop.manifest found\n");
            return 2;
        }
        mpath = discovered;
    }
    Arena a = { 0 };
    ProjectManifest pm = { 0 };
    char err[1024];
    if (!manifest_load(&a, mpath, &pm, err, sizeof err)) {
        fprintf(stderr, "bhopc fetch: %s\n", err);
        arena_release(&a);
        return 2;
    }
    printf("bhopc fetch: resolved %u dependencies for %s\n",
           pm.deps.len, pm.pkg_name ? pm.pkg_name : pm.manifest_path);
    arena_release(&a);
    return 0;
}
