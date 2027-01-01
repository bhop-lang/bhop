/* The build cache directory, entry encoding and the build log (cache.h). */
#define _POSIX_C_SOURCE 200809L

#include "cache.h"
#include "platform.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

/* ---- Entry encoding ---------------------------------------------------------- */

static void buf_reserve(Buf *b, size_t n)
{
    if (b->len + n <= b->cap)
        return;
    size_t cap = b->cap ? b->cap * 2 : 256;
    while (cap < b->len + n)
        cap *= 2;
    uint8_t *p = realloc(b->p, cap);
    if (!p)
        fatal("out of memory");
    b->p = p;
    b->cap = cap;
}

void buf_bytes(Buf *b, const void *data, size_t n)
{
    if (!n)
        return;
    buf_reserve(b, n);
    memcpy(b->p + b->len, data, n);
    b->len += n;
}

void buf_u8(Buf *b, uint8_t v)
{
    buf_bytes(b, &v, 1);
}

void buf_u64(Buf *b, uint64_t v)
{
    uint8_t tmp[10];
    int n = 0;
    do {
        uint8_t byte = v & 0x7F;
        v >>= 7;
        tmp[n++] = byte | (v ? 0x80 : 0);
    } while (v);
    buf_bytes(b, tmp, (size_t)n);
}

void buf_u32(Buf *b, uint32_t v)
{
    buf_u64(b, v);
}

void buf_str(Buf *b, const char *s, size_t n)
{
    buf_u64(b, n);
    buf_bytes(b, s, n);
}

void buf_hash(Buf *b, Hash h)
{
    buf_bytes(b, &h.lo, 8);
    buf_bytes(b, &h.hi, 8);
}

void buf_free(Buf *b)
{
    free(b->p);
    *b = (Buf){ 0 };
}

uint8_t rd_u8(Rd *r)
{
    if (r->bad || r->pos >= r->len) {
        r->bad = true;
        return 0;
    }
    return r->p[r->pos++];
}

uint64_t rd_u64(Rd *r)
{
    uint64_t v = 0;
    for (int shift = 0; shift < 70; shift += 7) {
        uint8_t byte = rd_u8(r);
        if (r->bad)
            return 0;
        v |= (uint64_t)(byte & 0x7F) << shift;
        if (!(byte & 0x80))
            return v;
    }
    r->bad = true;
    return 0;
}

uint32_t rd_u32(Rd *r)
{
    uint64_t v = rd_u64(r);
    if (v > UINT32_MAX) {
        r->bad = true;
        return 0;
    }
    return (uint32_t)v;
}

const void *rd_bytes(Rd *r, size_t n)
{
    if (r->bad || n > r->len - r->pos) {
        r->bad = true;
        return NULL;
    }
    const void *p = r->p + r->pos;
    r->pos += n;
    return p;
}

const char *rd_str(Rd *r, uint32_t *len)
{
    uint32_t n = rd_u32(r);
    const char *p = rd_bytes(r, n);
    *len = p ? n : 0;
    return p ? p : "";
}

char *rd_strdup(Rd *r, Arena *a)
{
    uint32_t n;
    const char *s = rd_str(r, &n);
    return arena_strndup(a, s, n);
}

Hash rd_hash(Rd *r)
{
    const uint8_t *p = rd_bytes(r, 16);
    Hash h = { 0, 0 };
    if (p) {
        memcpy(&h.lo, p, 8);
        memcpy(&h.hi, p + 8, 8);
    }
    return h;
}

/* ---- The directory --------------------------------------------------------------- */

bool cache_open(Cache *k, const char *dir)
{
    size_t n = strlen(dir);
    k->dir = malloc(n + 1);
    if (!k->dir)
        fatal("out of memory");
    memcpy(k->dir, dir, n);
    k->dir[n] = 0;
    const char *ro = getenv("BHOPC_READONLY_CACHE");
    if (ro && ro[0]) {
        size_t rn = strlen(ro);
        k->readonly_dir = malloc(rn + 1);
        if (!k->readonly_dir)
            fatal("out of memory");
        memcpy(k->readonly_dir, ro, rn + 1);
    } else {
        k->readonly_dir = NULL;
    }
    k->error = false;
    if (!platform_make_dirs(k->dir) || !platform_writable_dir(k->dir)) {
        k->error = true;
        return false;
    }
    return true;
}

static char *entry_path_in(const char *base, const char *kind, Hash key, bool dir_only)
{
    char hex[33];
    hash_hex(key, hex);
    size_t dir_len = strlen(base);
    char last = dir_len ? base[dir_len - 1] : 0;
    bool separated = last == '/';
#ifdef _WIN32
    separated |= last == '\\' || last == ':';
#endif
    const char *separator = separated ? "" : "/";
    size_t n = dir_len + strlen(kind) + 40;
    char *p = malloc(n);
    if (!p)
        fatal("out of memory");
    if (dir_only)
        snprintf(p, n, "%s%s%s/%.2s", base, separator, kind, hex);
    else
        snprintf(p, n, "%s%s%s/%.2s/%s", base, separator, kind, hex, hex);
    return p;
}

static char *entry_path(Cache *k, const char *kind, Hash key, bool dir_only)
{
    return entry_path_in(k->dir, kind, key, dir_only);
}

bool cache_present(Cache *k, const char *kind, Hash key)
{
    char *path = entry_path(k, kind, key, false);
    uint64_t size;
    FILE *f = platform_open_regular(path, &size);
    free(path);
    if (f) {
        fclose(f);
        return true;
    }
    if (k->readonly_dir) {
        path = entry_path_in(k->readonly_dir, kind, key, false);
        f = platform_open_regular(path, &size);
        free(path);
        if (f) {
            fclose(f);
            return true;
        }
    }
    return false;
}

/* The check that ends every entry: a hash of its kind, key and bytes,
 * so that an entry damaged on disk or moved to another name is never
 * read as valid. */
static Hash entry_check(const char *kind, Hash key, const void *data, size_t len)
{
    Hasher h;
    hasher_init(&h, 0x636865636b);
    hasher_str(&h, kind, strlen(kind));
    hasher_hash(&h, key);
    hasher_bytes(&h, data, len);
    return hasher_done(&h);
}

static uint8_t *cache_read_from(Cache *k, const char *base, const char *kind, Hash key, size_t *len)
{
    char *path = entry_path_in(base, kind, key, false);
    uint64_t bytes;
    FILE *f = platform_open_regular(path, &bytes);
    int error = errno;
    free(path);
    if (!f) {
        if (error != ENOENT && error != ENOTDIR)
            k->error = true;
        return NULL;
    }
    if (bytes >= SIZE_MAX) {
        fclose(f);
        k->error = true;
        return NULL;
    }
    size_t size = (size_t)bytes;
    uint8_t *data = malloc(size + 1);
    if (!data)
        fatal("out of memory");
    size_t got = 0;
    while (got < size) {
        got += fread(data + got, 1, size - got, f);
        if (ferror(f) && errno == EINTR) {
            clearerr(f);
            continue;
        }
        if (ferror(f) || (got < size && feof(f))) {
            fclose(f);
            free(data);
            k->error = true;
            return NULL;
        }
    }
    fclose(f);
    /* An entry that does not end with its check is damaged (a disk
     * error, an edit, a truncation): it is treated as missing. */
    Hash want;
    if (size < 16 || (memcpy(&want.lo, data + size - 16, 8), memcpy(&want.hi, data + size - 8, 8),
                      !hash_eq(entry_check(kind, key, data, size - 16), want))) {
        free(data);
        return NULL;
    }
    size -= 16;
    data[size] = 0;
    *len = size;
    return data;
}

uint8_t *cache_read(Cache *k, const char *kind, Hash key, size_t *len)
{
    uint8_t *data = cache_read_from(k, k->dir, kind, key, len);
    if (data || k->error || !k->readonly_dir)
        return data;
    return cache_read_from(k, k->readonly_dir, kind, key, len);
}

bool cache_has(Cache *k, const char *kind, Hash key)
{
    size_t len;
    uint8_t *data = cache_read(k, kind, key, &len);
    if (!data)
        return false;
    free(data);
    return true;
}

bool cache_write(Cache *k, const char *kind, Hash key, const void *data, size_t len)
{
    char *dir = entry_path(k, kind, key, true);
    char *path = entry_path(k, kind, key, false);
    Hash check = entry_check(kind, key, data, len);
    uint8_t trailer[16];
    memcpy(trailer, &check.lo, 8);
    memcpy(trailer + 8, &check.hi, 8);
    bool ok = platform_make_dirs(dir) && platform_write_atomic(path, data, len, trailer, sizeof trailer, PLATFORM_WRITE_DATA);
    free(dir);
    free(path);
    if (!ok)
        k->error = true;
    return ok;
}

/* ---- The build log ----------------------------------------------------------------- */

void buf_json_string(Buf *b, const char *s, size_t n)
{
    const unsigned char *p = (const unsigned char *)s, *end = p + n;
    buf_u8(b, '"');
    while (p < end) {
        unsigned char ch = *p;
        if (ch == '"' || ch == '\\') {
            buf_u8(b, '\\');
            buf_u8(b, ch);
            p++;
        } else if (ch < 0x20 || ch == 0x7f) {
            char esc[8];
            snprintf(esc, sizeof esc, "\\u%04x", ch);
            buf_bytes(b, esc, 6);
            p++;
        } else if (ch < 0x80) {
            buf_u8(b, ch);
            p++;
        } else {
            int len = ch >= 0xf0 && ch <= 0xf4 ? 4 : ch >= 0xe0 ? 3 : ch >= 0xc2 && ch < 0xe0 ? 2 : 0;
            bool ok = len > 0 && end - p >= len;
            for (int i = 1; ok && i < len; i++)
                ok = (p[i] & 0xc0) == 0x80;
            if (ok) {
                buf_bytes(b, p, (size_t)len);
                p += len;
            } else {
                buf_bytes(b, "\\ufffd", 6);
                p++;
            }
        }
    }
    buf_u8(b, '"');
}

bool buildlog_open(BuildLog *l, const char *path)
{
    *l = (BuildLog){ 0 };
    l->path = path;
    if (!path)
        return true;
    FILE *f = platform_open_write(path);
    if (!f || fclose(f) != 0) {
        l->error = true;
        return false;
    }
    return true;
}

void buildlog_event(BuildLog *l, const char *event, const char *const *fields, uint32_t nfields,
                    const char *const *args, uint32_t nargs, bool with_args)
{
    if (!l->path)
        return;
    Buf *b = &l->text;
    buf_bytes(b, "{\"event\": ", 10);
    buf_json_string(b, event, strlen(event));
    for (uint32_t i = 0; i < nfields; i++) {
        buf_bytes(b, ", ", 2);
        buf_json_string(b, fields[2 * i], strlen(fields[2 * i]));
        buf_bytes(b, ": ", 2);
        buf_json_string(b, fields[2 * i + 1], strlen(fields[2 * i + 1]));
    }
    if (with_args) {
        buf_bytes(b, ", \"args\": [", 11);
        for (uint32_t i = 0; i < nargs; i++) {
            if (i)
                buf_bytes(b, ", ", 2);
            buf_json_string(b, args[i], strlen(args[i]));
        }
        buf_u8(b, ']');
    }
    buf_bytes(b, "}\n", 2);
}

bool buildlog_close(BuildLog *l)
{
    if (!l->path)
        return !l->error;
    FILE *f = platform_open_write(l->path);
    bool ok = f != NULL;
    if (ok && l->text.len && fwrite(l->text.p, 1, l->text.len, f) != l->text.len)
        ok = false;
    if (f && fclose(f) != 0)
        ok = false;
    buf_free(&l->text);
    if (!ok)
        l->error = true;
    return !l->error;
}
