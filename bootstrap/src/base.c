#include "base.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <execinfo.h>
#endif

bool tool_json;
uint32_t tool_failures;

static void tool_write(const char *slug, const char *file, uint32_t line, uint32_t col, uint32_t end_line,
                       uint32_t end_col, const char *msg)
{
    tool_failures++;
    if (!tool_json) {
        if (file && line)
            fprintf(stderr, "bhopc: %s:%u:%u: %s\n", file, line, col, msg);
        else
            fprintf(stderr, "bhopc: %s\n", msg);
        fflush(stderr);
        return;
    }
    fprintf(stderr, "{\"severity\": \"fatal\", \"slug\": \"%s\"", slug);
    if (file) {
        fputs(", \"file\": ", stderr);
        json_string(stderr, file);
        if (line) {
            fprintf(stderr, ", \"line\": %u, \"col\": %u", line, col);
            if (end_line)
                fprintf(stderr, ", \"end_line\": %u, \"end_col\": %u", end_line, end_col);
        }
    }
    fputs(", \"message\": ", stderr);
    json_string(stderr, msg);
    fputs("}\n", stderr);
    fflush(stderr);
}

/* The message of a tool failure, formatted; malloc'd rather than in an
 * arena, since the failure may be that memory ran out. NULL then. */
static char *tool_message(const char *fmt, va_list ap)
{
    va_list aq;
    va_copy(aq, ap);
    int n = vsnprintf(NULL, 0, fmt, aq);
    va_end(aq);
    char *msg = n >= 0 ? malloc((size_t)n + 1) : NULL;
    if (msg)
        vsnprintf(msg, (size_t)n + 1, fmt, ap);
    return msg;
}

void tool_fail_at(const char *slug, const char *file, uint32_t line, uint32_t col, uint32_t end_line,
                  uint32_t end_col, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char *msg = tool_message(fmt, ap);
    va_end(ap);
    tool_write(slug, file, line, col, end_line, end_col, msg ? msg : "out of memory");
    free(msg);
}

void tool_fail(const char *slug, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char *msg = tool_message(fmt, ap);
    va_end(ap);
    tool_write(slug, NULL, 0, 0, 0, 0, msg ? msg : "out of memory");
    free(msg);
}

void tool_fail_json(const char *slug, const char *fmt, ...)
{
    if (!tool_json)
        return;
    va_list ap;
    va_start(ap, fmt);
    char *msg = tool_message(fmt, ap);
    va_end(ap);
    tool_write(slug, NULL, 0, 0, 0, 0, msg ? msg : "out of memory");
    free(msg);
}

void fatal(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char *msg = tool_message(fmt, ap);
    va_end(ap);
    tool_fail("internal-error", "internal error: %s", msg ? msg : "out of memory");
    free(msg);
    /* BHOPC_BACKTRACE=1: where, for debugging bhopc. */
    if (getenv("BHOPC_BACKTRACE")) {
        void *frames[64];
#ifdef _WIN32
        USHORT count = CaptureStackBackTrace(0, 64, frames, NULL);
        for (USHORT i = 0; i < count; i++)
            fprintf(stderr, "%p\n", frames[i]);
#else
        backtrace_symbols_fd(frames, backtrace(frames, 64), 2);
#endif
    }
    exit(2);
}

void json_string(FILE *out, const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    fputc('"', out);
    while (*p) {
        unsigned char ch = *p;
        if (ch == '"' || ch == '\\') {
            fputc('\\', out);
            fputc(ch, out);
            p++;
        } else if (ch == '\n') {
            fputs("\\n", out);
            p++;
        } else if (ch < 0x20 || ch == 0x7f) {
            fprintf(out, "\\u%04x", ch);
            p++;
        } else if (ch < 0x80) {
            fputc(ch, out);
            p++;
        } else {
            int n = ch >= 0xf0 && ch <= 0xf4 ? 4 : ch >= 0xe0 ? 3 : ch >= 0xc2 && ch < 0xe0 ? 2 : 0;
            bool ok = n > 0;
            for (int i = 1; ok && i < n; i++)
                ok = (p[i] & 0xc0) == 0x80;
            if (ok) {
                fwrite(p, 1, n, out);
                p += n;
            } else {
                fputs("\\ufffd", out);
                p++;
            }
        }
    }
    fputc('"', out);
}

/* ---- Arena ------------------------------------------------------------ */

/* Darwin arm64 max_align_t is only 8-aligned, while our extended
 * __int128 constants require 16. Include both in the arena contract. */
typedef union ArenaAlign { max_align_t standard; __int128 wide; } ArenaAlign;

struct ArenaChunk {
    ArenaChunk *next;
    size_t used, size;
    ArenaAlign data[];
};

enum { CHUNK_SIZE = 1 << 20 };

void *arena_alloc(Arena *a, size_t size)
{
    size_t align = _Alignof(ArenaAlign);
    size = (size + align - 1) & ~(align - 1);
    ArenaChunk *c = a->head;
    if (!c || c->size - c->used < size) {
        size_t cap = size > CHUNK_SIZE ? size : CHUNK_SIZE;
        c = malloc(sizeof *c + cap);
        if (!c)
            fatal("out of memory");
        c->next = a->head;
        c->used = 0;
        c->size = cap;
        a->head = c;
    }
    void *p = (char *)c->data + c->used;
    c->used += size;
    memset(p, 0, size);
    return p;
}

void arena_release(Arena *a)
{
    while (a->head) {
        ArenaChunk *next = a->head->next;
        free(a->head);
        a->head = next;
    }
}

char *heap_strndup(const char *s, size_t n)
{
    char *p = malloc(n + 1);
    if (!p)
        fatal("out of memory");
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}

char *arena_strndup(Arena *a, const char *s, size_t n)
{
    char *p = arena_alloc(a, n + 1);
    if (n) /* s may be null when n is 0 */
        memcpy(p, s, n);
    return p;
}

void *vec_grow_(Arena *a, void *items, uint32_t len, uint32_t *cap, uint32_t need, size_t elem)
{
    if (*cap > UINT32_MAX / 2)
        fatal("array too large");
    /* A first block of about 128 bytes: most arrays (the statements of
     * a basic block, the arms of a match) stay small. */
    uint32_t n = *cap ? *cap * 2 : (uint32_t)((128 + elem - 1) / elem);
    if (n < need)
        n = need;
    /* The array allocated last grows in place while its chunk has room:
     * the arrays built one at a time (a block's statements while it is
     * lowered) then leave nothing behind. */
    size_t align = _Alignof(ArenaAlign);
    size_t olds = ((size_t)*cap * elem + align - 1) & ~(align - 1);
    size_t news = ((size_t)n * elem + align - 1) & ~(align - 1);
    ArenaChunk *c = a->head;
    if (items && *cap && c && (char *)items + olds == (char *)c->data + c->used
        && c->size - c->used >= news - olds) {
        memset((char *)c->data + c->used, 0, news - olds);
        c->used += news - olds;
        *cap = n;
        return items;
    }
    void *p = arena_alloc(a, (size_t)n * elem);
    if (len)
        memcpy(p, items, (size_t)len * elem);
    *cap = n;
    return p;
}

void *vec_grow_heap_(void *items, uint32_t *cap, uint32_t need, size_t elem)
{
    if (*cap > UINT32_MAX / 2)
        fatal("array too large");
    uint32_t n = *cap ? *cap * 2 : (uint32_t)((128 + elem - 1) / elem);
    if (n < need)
        n = need;
    void *p = realloc(items, (size_t)n * elem);
    if (!p)
        fatal("out of memory");
    *cap = n;
    return p;
}

/* ---- Interner --------------------------------------------------------- */

uint32_t hash_bytes(const void *data, size_t n)
{
    const unsigned char *s = data;
    uint32_t h = 2166136261u;   /* FNV-1a */
    for (size_t i = 0; i < n; i++)
        h = (h ^ s[i]) * 16777619u;
    return h;
}

void interner_init(Interner *in, Arena *arena)
{
    memset(in, 0, sizeof *in);
    in->arena = arena;
    in->slot_count = 1024;
    in->slots = arena_alloc(arena, in->slot_count * sizeof *in->slots);
    /* Sym 0 is the empty name. */
    vec_push(arena, &in->strings, ((InternedString){ "", 0 }));
}

static void rehash(Interner *in)
{
    uint32_t n = in->slot_count * 2;
    uint32_t *slots = arena_alloc(in->arena, n * sizeof *slots);
    for (uint32_t s = 1; s < in->strings.len; s++) {
        uint32_t i = hash_bytes(in->strings.items[s].text, in->strings.items[s].len) & (n - 1);
        while (slots[i])
            i = (i + 1) & (n - 1);
        slots[i] = s;
    }
    in->slots = slots;
    in->slot_count = n;
}

Sym intern(Interner *in, const char *text, size_t len)
{
    if (len == 0)
        return 0;
    if (len > UINT32_MAX)
        fatal("identifier too long");
    if ((in->strings.len + 1) * 2 > in->slot_count)
        rehash(in);
    uint32_t mask = in->slot_count - 1;
    uint32_t i = hash_bytes(text, len) & mask;
    while (in->slots[i]) {
        Sym s = in->slots[i];
        if (in->strings.items[s].len == len && memcmp(in->strings.items[s].text, text, len) == 0)
            return s;
        i = (i + 1) & mask;
    }
    Sym s = in->strings.len;
    const char *copy = arena_strndup(in->arena, text, len);
    vec_push(in->arena, &in->strings, ((InternedString){ copy, (uint32_t)len }));
    in->slots[i] = s;
    return s;
}

const char *sym_text(const Interner *in, Sym s)
{
    return in->strings.items[s].text;
}

uint32_t sym_len(const Interner *in, Sym s)
{
    return in->strings.items[s].len;
}

/* ---- U32Map ------------------------------------------------------------ */

static uint32_t mix32(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

bool u32map_get(const U32Map *m, uint32_t key, uint32_t *val)
{
    if (m->cap == 0 || key == 0)
        return false;
    uint32_t mask = m->cap - 1;
    for (uint32_t i = mix32(key) & mask;; i = (i + 1) & mask) {
        if (m->keys[i] == key) {
            if (val)
                *val = m->vals[i];
            return true;
        }
        if (m->keys[i] == 0)
            return false;
    }
}

static void u32map_insert(U32Map *m, uint32_t key, uint32_t val)
{
    uint32_t mask = m->cap - 1;
    uint32_t i = mix32(key) & mask;
    while (m->keys[i] != 0 && m->keys[i] != key)
        i = (i + 1) & mask;
    if (m->keys[i] == 0)
        m->count++;
    m->keys[i] = key;
    m->vals[i] = val;
}

bool u32map_put(Arena *a, U32Map *m, uint32_t key, uint32_t val)
{
    if (key == 0)
        fatal("u32map: key 0 is reserved");
    if ((m->count + 1) * 2 > m->cap) {
        U32Map old = *m;
        m->cap = old.cap ? old.cap * 2 : 16;
        m->count = 0;
        m->keys = arena_alloc(a, m->cap * sizeof *m->keys);
        m->vals = arena_alloc(a, m->cap * sizeof *m->vals);
        for (uint32_t i = 0; i < old.cap; i++)
            if (old.keys[i])
                u32map_insert(m, old.keys[i], old.vals[i]);
    }
    uint32_t before = m->count;
    u32map_insert(m, key, val);
    return m->count != before;
}
