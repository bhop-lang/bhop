/* The build cache directory and the build log (docs/test-contract.md 7.1,
 * 7.2; DESIGN.md 9).
 *
 * The cache is a directory of entries, each a file named by the hex of a
 * 128-bit key under a subdirectory per kind of entry:
 * `<dir>/<kind>/<first two hex digits>/<32 hex digits>`. An entry is
 * written to a temporary file in the same directory and renamed into
 * place, so a reader sees a whole entry or none, also when the writer is
 * killed. Entries are never removed by the compiler.
 *
 * Buf and Rd write and read the entries' bytes: unsigned integers as
 * LEB128 varints, strings and byte strings with their length first. A
 * reader that runs past the end, or meets a value out of range, marks
 * itself bad and returns zeros from then on, so a damaged entry is never
 * trusted: the caller drops it and does the work again. Every entry ends
 * with a 128-bit check of its kind, key and bytes, which cache_read
 * verifies and strips: an entry whose bytes were changed or cut reads as
 * missing. */
#ifndef BHOPC_CACHE_H
#define BHOPC_CACHE_H

#include "base.h"
#include "hash.h"

typedef struct Buf {
    uint8_t *p;
    size_t len, cap;
} Buf;

void buf_bytes(Buf *b, const void *data, size_t n);
void buf_u8(Buf *b, uint8_t v);
void buf_u32(Buf *b, uint32_t v);
void buf_u64(Buf *b, uint64_t v);
void buf_str(Buf *b, const char *s, size_t n);
static inline void buf_cstr(Buf *b, const char *s) { buf_str(b, s, strlen(s)); }
void buf_hash(Buf *b, Hash h);
void buf_free(Buf *b);

typedef struct Rd {
    const uint8_t *p;
    size_t len, pos;
    bool bad;
} Rd;

static inline Rd rd_init(const void *p, size_t len) { return (Rd){ p, len, 0, false }; }
uint8_t rd_u8(Rd *r);
uint32_t rd_u32(Rd *r);
uint64_t rd_u64(Rd *r);
/* A string written by buf_str: a pointer into the entry (not
 * NUL-terminated) and its length. */
const char *rd_str(Rd *r, uint32_t *len);
/* The same, copied into the arena with a NUL. */
char *rd_strdup(Rd *r, Arena *a);
Hash rd_hash(Rd *r);
const void *rd_bytes(Rd *r, size_t n);
static inline bool rd_end(const Rd *r) { return r->bad || r->pos == r->len; }

typedef struct Cache {
    char *dir;
    char *readonly_dir;     /* optional read-only fallback cache (BHOPC_READONLY_CACHE) */
    bool error;             /* an I/O failure: the run exits 2 (7.1) */
} Cache;

/* Opens (creating) the cache directory. False after an error. */
bool cache_open(Cache *k, const char *dir);
/* The entry of `kind` with `key`, in memory from malloc, or NULL if there
 * is none (or after an error, which sets k->error). */
uint8_t *cache_read(Cache *k, const char *kind, Hash key, size_t *len);
/* Whether the cache holds a valid entry of `kind` with `key` (it is
 * read and its check verified). */
bool cache_has(Cache *k, const char *kind, Hash key);
/* Whether an entry is there, unread: for a reader that falls back on
 * its own when the entry then fails to read. */
bool cache_present(Cache *k, const char *kind, Hash key);
/* Writes the entry, replacing any. False after an error. */
bool cache_write(Cache *k, const char *kind, Hash key, const void *data, size_t len);

/* The build log (7.2): events collected in memory and written when the
 * run ends, also after errors in the program. */
typedef struct BuildLog {
    const char *path;       /* NULL: no log */
    Buf text;
    bool error;
} BuildLog;

/* Creates or truncates the file now, so that a log that cannot be
 * written is known before any work. */
bool buildlog_open(BuildLog *l, const char *path);
/* One event: `fields` holds nfields key/value pairs, the values written
 * as JSON strings; with `with_args`, an "args" array of nargs strings
 * follows. */
void buildlog_event(BuildLog *l, const char *event, const char *const *fields, uint32_t nfields,
                    const char *const *args, uint32_t nargs, bool with_args);
bool buildlog_close(BuildLog *l);

/* Writes s as a JSON string (with quotes). */
void buf_json_string(Buf *b, const char *s, size_t n);

#endif
