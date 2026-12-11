#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "bundle.h"
#include "compiler.h"
#include "platform.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>

static bool mkdir_p(const char *path)
{
    char buf[4096];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof buf)
        return false;
    memcpy(buf, path, len + 1);
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(buf, 0755) != 0 && errno != EEXIST)
                return false;
            *p = '/';
        }
    }
    return mkdir(buf, 0755) == 0 || errno == EEXIST;
}

static bool cache_base_dir(char *out, size_t cap)
{
    const char *xdg = getenv("XDG_CACHE_HOME");
    if (xdg && *xdg) {
        int n = snprintf(out, cap, "%s/bhopc", xdg);
        if (n > 0 && (size_t)n < cap && mkdir_p(out))
            return true;
    }
    const char *home = getenv("HOME");
    if (home && *home) {
        int n = snprintf(out, cap, "%s/.cache/bhopc", home);
        if (n > 0 && (size_t)n < cap && mkdir_p(out))
            return true;
    }
    const char *tmp = getenv("TMPDIR");
    const char *base = (tmp && *tmp) ? tmp : "/tmp";
    int n = snprintf(out, cap, "%s/bhopc-%lu", base, (unsigned long)getuid());
    return n > 0 && (size_t)n < cap && mkdir_p(out);
}

#else
#define mkdir_p platform_make_dirs

static bool cache_base_dir(char *out, size_t cap)
{
    return platform_windows_cache_dir(out, cap) && platform_make_dirs(out);
}
#endif

static char cached_bundle_root[4096];

static const char *ensure_bundle_root(Compiler *c)
{
    if (bhop_bundle_entry_count == 0)
        return NULL;
    if (cached_bundle_root[0])
        return arena_strndup(&c->arena, cached_bundle_root, strlen(cached_bundle_root));

    char base[3800];
    if (!cache_base_dir(base, sizeof base))
        return NULL;

    char root[4000], ready[4096];
    int rn = snprintf(root, sizeof root, "%s/bundle-%s", base, bhop_bundle_id);
    if (rn <= 0 || (size_t)rn >= sizeof root)
        return NULL;
    snprintf(ready, sizeof ready, "%s/.ready", root);
    if (platform_file_kind(ready) == PLATFORM_FILE)
        goto published;

    /* The hash names immutable contents. Concurrent extractors may publish
     * the same entry. Publish the ready marker only after every entry. */
    for (size_t i = 0; i < bhop_bundle_entry_count; i++) {
        const BhopBundleEntry *e = &bhop_bundle_entries[i];
        char dst[4200];
        int dn = snprintf(dst, sizeof dst, "%s/%s", root, e->path);
        if (dn <= 0 || (size_t)dn >= sizeof dst)
            return NULL;
        char *slash = strrchr(dst, '/');
        if (slash) {
            *slash = '\0';
            if (!mkdir_p(dst))
                return NULL;
            *slash = '/';
        }
        if (!platform_write_atomic(dst, e->data, e->len, NULL, 0, PLATFORM_WRITE_DATA)) {
            /* Another extractor may already have published the bundle and
             * a consumer may now hold this file open on Windows. */
            if (platform_file_kind(ready) == PLATFORM_FILE)
                goto published;
            return NULL;
        }
    }

    if (!platform_write_atomic(ready, "ok\n", 3, NULL, 0, PLATFORM_WRITE_DATA) &&
        platform_file_kind(ready) != PLATFORM_FILE)
        return NULL;

published:
    memcpy(cached_bundle_root, root, (size_t)rn + 1);
    return arena_strndup(&c->arena, cached_bundle_root, (size_t)rn);
}

static const char *bundle_sub(Compiler *c, const char *sub)
{
    const char *root = ensure_bundle_root(c);
    if (!root)
        return NULL;
    char buf[4200];
    int n = snprintf(buf, sizeof buf, "%s/%s", root, sub);
    if (n <= 0 || (size_t)n >= sizeof buf)
        return NULL;
    return arena_strndup(&c->arena, buf, (size_t)n);
}

const char *bundle_std_dir(Compiler *c)
{
    return bundle_sub(c, "std");
}

const char *bundle_runtime_dir(Compiler *c)
{
    return bundle_sub(c, "runtime");
}

const char *bundle_pkg_dir(Compiler *c)
{
    return bundle_sub(c, "pkg");
}

const char *bundle_rt_archive(Compiler *c)
{
    const char *p = bundle_sub(c, "runtime/libbhop_rt.a");
    if (!p || platform_file_kind(p) != PLATFORM_FILE)
        return NULL;
    return p;
}

const char *bundle_default_cache_dir(Compiler *c)
{
    char base[3800];
    if (!cache_base_dir(base, sizeof base))
        return NULL;
    char dir[4000];
    int n = snprintf(dir, sizeof dir, "%s/build", base);
    if (n <= 0 || (size_t)n >= sizeof dir || !mkdir_p(dir))
        return NULL;
    return arena_strndup(&c->arena, dir, (size_t)n);
}
