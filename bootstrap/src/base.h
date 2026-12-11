/* Basic types, the arena allocator, arena-backed growable arrays and the
 * identifier interner. Everything the compiler allocates lives in an arena
 * and is released only when the process exits (bootstrap plan 2.2). */
#ifndef BHOPC_BASE_H
#define BHOPC_BASE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define BHOPC_NORETURN _Noreturn
#if defined(__GNUC__)
#define BHOPC_PRINTF(f, a) __attribute__((format(printf, f, a)))
#else
#define BHOPC_PRINTF(f, a)
#endif

#include <stdio.h>

/* Prints a message and exits with status 2 (an internal compiler error by
 * the contract in docs/test-contract.md 1): the tool failure
 * `internal-error`. */
BHOPC_NORETURN void fatal(const char *fmt, ...) BHOPC_PRINTF(1, 2);

/* ---- Tool failures ------------------------------------------------------ */

/* A run that ends with status 2 says why with a tool failure (test-contract
 * 1, docs/diagnostics.md "Tool failures"). With --diagnostics=json, which
 * the driver sets in `tool_json` before it parses anything else, each is
 * one JSON object of severity `fatal` on standard error; without, the
 * line `bhopc: [file:line:col: ]message`. */
extern bool tool_json;
/* The tool failures written so far in this process. */
extern uint32_t tool_failures;

/* A tool failure at a location: `file` (NULL for none), and when `line`
 * is not 0, its line and column, and when `end_line` is not 0, the
 * exclusive end of its range. */
void tool_fail_at(const char *slug, const char *file, uint32_t line, uint32_t col, uint32_t end_line,
                  uint32_t end_col, const char *fmt, ...) BHOPC_PRINTF(7, 8);
/* A tool failure without a location. */
void tool_fail(const char *slug, const char *fmt, ...) BHOPC_PRINTF(2, 3);
/* One that is silent without --diagnostics=json: a failure whose plain
 * form says nothing (test-contract 7.1). */
void tool_fail_json(const char *slug, const char *fmt, ...) BHOPC_PRINTF(2, 3);

/* Writes s as a JSON string. Bytes that are not valid UTF-8 can come from
 * file names and from source text quoted in messages; they are replaced
 * so that the output is always valid JSON. */
void json_string(FILE *out, const char *s);

/* ---- Arena ------------------------------------------------------------ */

typedef struct ArenaChunk ArenaChunk;
typedef struct Arena {
    ArenaChunk *head;
} Arena;

/* Returns zeroed memory aligned for any object. */
void *arena_alloc(Arena *a, size_t size);
/* Copy n bytes and append NUL. The caller frees the result. */
char *heap_strndup(const char *s, size_t n);
char *arena_strndup(Arena *a, const char *s, size_t n);
/* Releases everything at once, at the end of the process. */
void arena_release(Arena *a);

/* ---- Growable arrays -------------------------------------------------- */

/* An array that grows by copying into a larger arena block; the old block is
 * simply abandoned, which is cheap because arrays grow geometrically. */
#define Vec(T)          \
    struct {            \
        T *items;       \
        uint32_t len;   \
        uint32_t cap;   \
    }

/* Grows `*cap` to at least `need` (and at least double), copying the
 * first `len` elements into the new block. */
void *vec_grow_(Arena *a, void *items, uint32_t len, uint32_t *cap, uint32_t need, size_t elem);

#define vec_push(arena, v, x)                                                  \
    do {                                                                       \
        if ((v)->len == (v)->cap)                                              \
            (v)->items = vec_grow_((arena), (v)->items, (v)->len, &(v)->cap,   \
                                   (v)->len + 1, sizeof *(v)->items);          \
        (v)->items[(v)->len++] = (x);                                          \
    } while (0)

/* Makes room for `n` elements in all, so that pushes up to that size do
 * not reallocate. Reserving an estimate up front avoids abandoning a chain
 * of ever larger blocks in the arena. */
#define vec_reserve(arena, v, n)                                               \
    do {                                                                       \
        if ((v)->cap < (n))                                                    \
            (v)->items = vec_grow_((arena), (v)->items, (v)->len, &(v)->cap,   \
                                   (n), sizeof *(v)->items);                   \
    } while (0)

/* The same for an array in malloc'd memory, which grows in place where
 * the allocator can (realloc): for the few arrays that grow large and
 * die with one pass, where an arena would keep every block they
 * outgrew. vec_free_heap releases one. */
void *vec_grow_heap_(void *items, uint32_t *cap, uint32_t need, size_t elem);

#define vec_push_heap(v, x)                                                    \
    do {                                                                       \
        if ((v)->len == (v)->cap)                                              \
            (v)->items = vec_grow_heap_((v)->items, &(v)->cap, (v)->len + 1,   \
                                        sizeof *(v)->items);                   \
        (v)->items[(v)->len++] = (x);                                          \
    } while (0)

#define vec_free_heap(v)                                                       \
    do {                                                                       \
        free((v)->items);                                                      \
        (v)->items = NULL;                                                     \
        (v)->len = (v)->cap = 0;                                               \
    } while (0)

/* ---- Interned identifiers --------------------------------------------- */

/* An interned string. Equal strings have equal Syms, so names compare as
 * integers. Sym 0 means "no name". */
typedef uint32_t Sym;

typedef struct InternedString {
    const char *text;
    uint32_t len;
} InternedString;

typedef struct Interner {
    Arena *arena;
    Vec(InternedString) strings;
    uint32_t *slots;        /* open addressing: Sym or 0 */
    uint32_t slot_count;    /* a power of two */
} Interner;

void interner_init(Interner *in, Arena *arena);
Sym intern(Interner *in, const char *text, size_t len);
const char *sym_text(const Interner *in, Sym s);
uint32_t sym_len(const Interner *in, Sym s);

/* ---- Hash map from u32 keys to u32 values ------------------------------ */

/* Open addressing over arena memory. Key 0 is reserved (it marks an empty
 * slot), which suits Syms, NodeIds and the other ids, where 0 means "none".
 * Removal is not supported: scopes are rebuilt, not edited. */
typedef struct U32Map {
    uint32_t *keys;
    uint32_t *vals;
    uint32_t count;
    uint32_t cap;           /* 0 or a power of two */
} U32Map;

/* Returns true and sets *val if `key` is present. */
bool u32map_get(const U32Map *m, uint32_t key, uint32_t *val);
/* Inserts or replaces. Returns true if the key was new. */
bool u32map_put(Arena *a, U32Map *m, uint32_t key, uint32_t val);

/* Hash of a byte string (FNV-1a), for interning tables. */
uint32_t hash_bytes(const void *data, size_t n);

#endif
