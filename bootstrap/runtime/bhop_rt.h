/* The runtime of programs built by bhopc (README.md here, and
 * bootstrap/DESIGN.md section 7), shared later by the self-hosted compiler
 * (bootstrap plan 2.4, 2.6).
 *
 * Generated C includes this header, and bhopc compiles bhop_rt.c together
 * with every program. It holds what generated code calls rather than
 * inlines: the process entry, panics (test contract 2), kprint formatting
 * (spec 12.7, std.md 5) and f16/bf16 conversions. It depends on the C
 * library only (C11 plus GCC/Clang builtins). */
#ifndef BHOP_RT_H
#define BHOP_RT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

#include "bhop_spec.h"         /* bhop_spec, bhop_spec_parse */

/* A function that never leaves by an exception or a stop's unwind
 * (DESIGN.md 7.6): a call of it needs no landing pad, so the values of
 * the caller's frame cleanups may stay in registers across it. */
#define BHOP_NOTHROW __attribute__((nothrow))
#ifdef _WIN32
#define BHOP_RT_WEAK
#else
#define BHOP_RT_WEAK __attribute__((weak))
#endif

typedef __int128 bhop_i128;
typedef unsigned __int128 bhop_u128;

/* The bit methods of an integer of b bits (spec 3.2), on its bits as an
 * unsigned value: none traps, and a 0 has b leading and trailing zeros. */
static inline uint32_t bhop_ones64(uint64_t x) { return (uint32_t)__builtin_popcountll(x); }
static inline uint32_t bhop_ones128(bhop_u128 x) { return bhop_ones64((uint64_t)x) + bhop_ones64((uint64_t)(x >> 64)); }
static inline uint32_t bhop_clz64(uint64_t x, uint32_t b) { return x ? (uint32_t)__builtin_clzll(x) - (64 - b) : b; }
static inline uint32_t bhop_clz128(bhop_u128 x)
{
    uint64_t h = (uint64_t)(x >> 64);
    return h ? (uint32_t)__builtin_clzll(h) : 64 + bhop_clz64((uint64_t)x, 64);
}
static inline uint32_t bhop_ctz64(uint64_t x, uint32_t b) { return x ? (uint32_t)__builtin_ctzll(x) : b; }
static inline uint32_t bhop_ctz128(bhop_u128 x)
{
    uint64_t l = (uint64_t)x;
    return l ? (uint32_t)__builtin_ctzll(l) : 64 + bhop_ctz64((uint64_t)(x >> 64), 64);
}
static inline bhop_u128 bhop_bswap128(bhop_u128 x)
{
    return ((bhop_u128)__builtin_bswap64((uint64_t)x) << 64) | __builtin_bswap64((uint64_t)(x >> 64));
}

/* Vector mask reductions (spec 3.3): NEON / SSE2 fast paths for 16 and 32 lanes. */
static inline bool bhop_any16(const bool *a)
{
#if defined(__aarch64__)
    return vmaxvq_u8(vld1q_u8((const uint8_t *)a)) != 0;
#elif defined(__SSE2__)
    __m128i v = _mm_loadu_si128((const __m128i *)a);
    return _mm_movemask_epi8(_mm_cmpgt_epi8(v, _mm_setzero_si128())) != 0;
#else
    for (uint32_t i = 0; i < 16; i++) if (a[i]) return true;
    return false;
#endif
}

static inline bool bhop_all16(const bool *a)
{
#if defined(__aarch64__)
    return vminvq_u8(vld1q_u8((const uint8_t *)a)) != 0;
#elif defined(__SSE2__)
    __m128i v = _mm_loadu_si128((const __m128i *)a);
    return _mm_movemask_epi8(_mm_cmpgt_epi8(v, _mm_setzero_si128())) == 0xFFFF;
#else
    for (uint32_t i = 0; i < 16; i++) if (!a[i]) return false;
    return true;
#endif
}

static inline bool bhop_any32(const bool *a)
{
#if defined(__aarch64__)
    uint8x16_t v0 = vld1q_u8((const uint8_t *)a);
    uint8x16_t v1 = vld1q_u8((const uint8_t *)(a + 16));
    return vmaxvq_u8(vorrq_u8(v0, v1)) != 0;
#elif defined(__SSE2__)
    __m128i v0 = _mm_loadu_si128((const __m128i *)a);
    __m128i v1 = _mm_loadu_si128((const __m128i *)(a + 16));
    return _mm_movemask_epi8(_mm_cmpgt_epi8(_mm_or_si128(v0, v1), _mm_setzero_si128())) != 0;
#else
    for (uint32_t i = 0; i < 32; i++) if (a[i]) return true;
    return false;
#endif
}

static inline bool bhop_all32(const bool *a)
{
#if defined(__aarch64__)
    uint8x16_t v0 = vld1q_u8((const uint8_t *)a);
    uint8x16_t v1 = vld1q_u8((const uint8_t *)(a + 16));
    return vminvq_u8(vandq_u8(v0, v1)) != 0;
#elif defined(__SSE2__)
    __m128i v0 = _mm_loadu_si128((const __m128i *)a);
    __m128i v1 = _mm_loadu_si128((const __m128i *)(a + 16));
    return _mm_movemask_epi8(_mm_cmpgt_epi8(_mm_and_si128(v0, v1), _mm_setzero_si128())) == 0xFFFF;
#else
    for (uint32_t i = 0; i < 32; i++) if (!a[i]) return false;
    return true;
#endif
}

static inline uint64_t bhop_bitmask16(const bool *a)
{
#if defined(__aarch64__)
    static const uint8_t bits[16] = { 1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128 };
    uint8x16_t v = vtstq_u8(vld1q_u8((const uint8_t *)a), vdupq_n_u8(0xFF));
    uint8x16_t m = vandq_u8(v, vld1q_u8(bits));
    return (uint64_t)vaddv_u8(vget_low_u8(m)) | ((uint64_t)vaddv_u8(vget_high_u8(m)) << 8);
#elif defined(__SSE2__)
    __m128i v = _mm_loadu_si128((const __m128i *)a);
    return (uint64_t)(uint32_t)_mm_movemask_epi8(_mm_cmpgt_epi8(v, _mm_setzero_si128()));
#else
    uint64_t r = 0;
    for (uint32_t i = 0; i < 16; i++) if (a[i]) r |= (uint64_t)1 << i;
    return r;
#endif
}

static inline uint64_t bhop_bitmask32(const bool *a)
{
    return bhop_bitmask16(a) | (bhop_bitmask16(a + 16) << 16);
}

static inline uint64_t bhop_bitmask_n(const bool *a, uint32_t n)
{
    uint64_t r = 0;
    for (uint32_t i = 0; i < n; i++) if (a[i]) r |= (uint64_t)1 << i;
    return r;
}

/* The one value of `void` (spec 3.2) where it is held: a local, a
 * parameter, or a member of an aggregate. An empty struct, size 0 in
 * GNU C, as the layout of `void` in types.c. A function that returns
 * nothing still returns C's `void`. */
typedef struct bhop_void { } bhop_void;

/* `str`: immutable UTF-8 bytes (spec 3.5). A string made at run time
 * holds a count on its buffer (`buf`, atomic, 7.8), which its slices
 * share; a literal's `buf` is null. */
typedef struct bhop_strbuf bhop_strbuf;
typedef struct bhop_str {
    const uint8_t *ptr;
    uint64_t len;
    bhop_strbuf *buf;
} bhop_str;

void bhop_str_retain_buf(bhop_strbuf *b) BHOP_NOTHROW;
void bhop_str_release_buf(bhop_strbuf *b) BHOP_NOTHROW;
static inline void bhop_str_retain(const bhop_str *s) { if (s->buf) bhop_str_retain_buf(s->buf); }
static inline void bhop_str_release(const bhop_str *s) { if (s->buf) bhop_str_release_buf(s->buf); }
/* The part p[0..n] of s's bytes as a `str` sharing s's buffer (std.md 3):
 * `not-char-boundary` unless both ends are at character boundaries. */
uint64_t bhop_scalar_offset(bhop_str s, uint64_t i, const char *file, uint32_t line, uint32_t col);
uint32_t bhop_scalar_at(bhop_str s, uint64_t i, const char *file, uint32_t line, uint32_t col);
bhop_str bhop_str_part(bhop_str s, const uint8_t *p, uint64_t n, const char *file, uint32_t line, uint32_t col);
/* `builtin.case_map(c, upper)` (std/prelude): c's Unicode case mapping,
 * up to three chars of 21 bits in *out, the first in the lowest bits. */
void bhop_case_map(uint32_t c, bool upper, uint64_t *out);

/* A function value `fn(...) R` (3.7): code and an environment. The code
 * takes the environment first, then the parameters (a `mut` parameter as
 * a pointer). A named function's environment is unused (a trampoline
 * drops it); a closure's points to its captures, borrowed (5.11). */
typedef struct bhop_fn {
    void (*fn)(void);
    void *env;
} bhop_fn;

/* `f16` (IEEE binary16) and `bf16` (bfloat16) are stored as their bits.
 * They are structs so that C arithmetic on them does not compile: generated
 * code converts to double, computes, and rounds back with the functions
 * below, which is exact for + - * / and sqrt (double has more than
 * 2p+2 bits). */
typedef struct bhop_f16 { uint16_t bits; } bhop_f16;
typedef struct bhop_bf16 { uint16_t bits; } bhop_bf16;

/* The float types, for formatting. */
typedef enum bhop_float_kind { BHOP_F16, BHOP_BF16, BHOP_F32, BHOP_F64 } bhop_float_kind;

/* ---- Process entry -----------------------------------------------------------
 * The runtime defines the C `main`. It records the command line and calls
 * `bhop_main`, which the generated code defines: it calls the BunnyHopper `main`
 * and returns its `i32` result, or 0 for a `void` main. `main` then exits
 * with that status through bhop_exit. (Define BHOP_RT_NO_MAIN when compiling
 * bhop_rt.c into something that has its own `main`, such as a test.) */
int32_t bhop_main(void);

/* Flushes standard output and standard error and exits with `status`. */
_Noreturn void bhop_exit(int status);

/* ---- Panics ------------------------------------------------------------------
 * Each reports a panic and ends the process with status 101 (test contract
 * 2): it flushes standard output, then writes, in one write,
 *     panic[<kind>]: <msg>
 *       at <file>:<line>:<col>
 * to standard error. `kind` is a slug of the panic table in
 * docs/diagnostics.md. No handlers run and nothing is unwound (spec 9.10). */
_Noreturn __attribute__((cold)) void bhop_panic(const char *kind, const char *msg,
                                               const char *file, uint32_t line,
                                               uint32_t col);

/* Native code keeps 128-bit integers in memory. The arithmetic op is its
 * ASCII operator, with 'w' for wrapping multiplication. */
void bhop_native_wide_arith(void *out, const void *left, const void *right,
                           uint32_t op, bool is_signed, const char *file,
                           uint32_t line, uint32_t col);

/* Checked float-to-128-bit-integer and 128-bit-integer-to-float conversions. */
void bhop_native_wide_from_f64(void *out, double x, bool is_signed,
                              const char *file, uint32_t line, uint32_t col);
double bhop_native_wide_to_f64(const void *src, bool is_signed);
float bhop_native_wide_to_f32(const void *src, bool is_signed);

/* Swaps two in-bounds elements without copying or dropping their ownership. */
void bhop_native_slice_swap(void *data, size_t i, size_t j, size_t elem_size);

/* bhop_panic with a `str` message, for `panic(msg)` (kind `explicit`). */
_Noreturn __attribute__((cold)) void bhop_panic_str(const char *kind, bhop_str msg,
                                                   const char *file, uint32_t line,
                                                   uint32_t col);

/* The source location passed to a `@track_caller` function. A null
 * file uses the callee's own location. */
typedef struct bhop_callsite {
    const char *file;
    uint32_t line, col;
} bhop_callsite;

/* `index-out-of-bounds` for an index: "index 7 is out of bounds for length 3". */
_Noreturn __attribute__((cold)) void bhop_panic_index(uint64_t index, uint64_t len,
                                                     const char *file, uint32_t line,
                                                     uint32_t col);

/* `index-out-of-bounds` for a slice `start..end` (end exclusive) of a
 * sequence of length `len`: "slice start 4 is after its end 2" or
 * "slice end 9 is out of bounds for length 3". */
_Noreturn __attribute__((cold)) void bhop_panic_slice(uint64_t start, uint64_t end,
                                                     uint64_t len, const char *file,
                                                     uint32_t line, uint32_t col);

/* ---- N-dimensional views (spec 3.6, 5.7) -------------------------------------
 * A view of rank r (at least 2) is a pointer, then its extents ext[r] and its
 * strides str[r], counted in elements. Generated code keeps the pointer;
 * these functions compute the extents, strides and offsets, and trap as
 * the spec says, reporting the location they are given. */

/* The extents and strides of a view of all `len` elements of a slice, in
 * row-major order (the last stride is 1), or column-major (the first is
 * 1). Traps `invalid-argument` unless the exact product of the extents is
 * len. */
void bhop_view_reshape(uint64_t *ext, uint64_t *str, uint64_t rank, const uint64_t *extents,
                      uint64_t len, bool col_major, const char *file, uint32_t line, uint32_t col);

/* A view with the given extents and strides of a slice of `len` elements:
 * traps `index-out-of-bounds` if an element would lie past the end, then,
 * for a mutable view (`mut`), `invalid-argument` if two indices reach one
 * element. */
void bhop_view_strided(uint64_t *ext, uint64_t *str, uint64_t rank, const uint64_t *extents,
                      const uint64_t *strides, uint64_t len, bool mut, const char *file,
                      uint32_t line, uint32_t col);

/* The offset of element idx[0..rank) from the view's pointer; traps
 * `index-out-of-bounds` unless each index is below its extent. */
uint64_t bhop_view_offset(const uint64_t *ext, const uint64_t *str, uint64_t rank, const uint64_t *idx,
                         const char *file, uint32_t line, uint32_t col);

/* dims[d], an extent or a stride; traps `index-out-of-bounds` unless d is
 * below the rank. */
uint64_t bhop_view_dim(const uint64_t *dims, uint64_t rank, uint64_t d, const char *file, uint32_t line,
                      uint32_t col);

/* Whether the elements are adjacent in row-major order. */
bool bhop_view_contiguous(const uint64_t *ext, const uint64_t *str, uint64_t rank);

/* The block lo[d]..hi[d] in each dimension d (hi[d] the extent when
 * hi_omitted[d] is nonzero): its extents and strides, and the offset of its
 * first element. Traps `index-out-of-bounds` as slicing does. */
uint64_t bhop_view_block(uint64_t *ext_out, uint64_t *str_out, const uint64_t *ext, const uint64_t *str,
                        uint64_t rank, const uint64_t *lo, const uint64_t *hi, const uint64_t *hi_omitted,
                        const char *file, uint32_t line, uint32_t col);

/* The line along dimension `dim` from lo[dim] to hi (the extent when
 * hi_omitted), at index lo[d] in every other dimension d: the offset of
 * its first element, and its length in *len. Traps `index-out-of-bounds`
 * for a bad index or range, then `non-contiguous-view` unless the stride
 * of dimension dim is 1. */
uint64_t bhop_view_line(const uint64_t *ext, const uint64_t *str, uint64_t rank, uint64_t dim,
                       const uint64_t *lo, uint64_t hi, bool hi_omitted, uint64_t *len,
                       const char *file, uint32_t line, uint32_t col);

/* ---- Strings -------------------------------------------------------------- */

/* Byte-wise comparison of strings: negative, zero or positive.
 * Expose the body so the backend can share work across comparisons of
 * the same pair, such as the lower and upper tests of an Ord method. */
static inline int bhop_str_cmp(bhop_str a, bhop_str b)
{
    uint64_t n = a.len < b.len ? a.len : b.len;
    int r = n ? memcmp(a.ptr, b.ptr, n) : 0;
    if (r)
        return r;
    return a.len < b.len ? -1 : a.len > b.len;
}

/* ---- kprint ------------------------------------------------------------------
 * Two interfaces. Both write each call's whole output to standard error with
 * one write, so the output of concurrent tasks does not interleave within a
 * call, and both flush standard output first, so output appears in the
 * order the program wrote it.
 *
 * 1. Piecewise: the call site formats into a bhop_kbuf, then flushes it. The
 *    compiler has already split the format string, turning `{{` and `}}`
 *    into single braces. */
typedef struct bhop_kbuf {
    char *data;
    size_t len, cap;
    char small[256];
} bhop_kbuf;

void bhop_kbuf_init(bhop_kbuf *b);
void bhop_kbuf_bytes(bhop_kbuf *b, const char *s, size_t n);
void bhop_kbuf_i64(bhop_kbuf *b, int64_t v);   /* every signed width up to 64 */
void bhop_kbuf_u64(bhop_kbuf *b, uint64_t v);  /* every unsigned width up to 64 */
void bhop_kbuf_i128(bhop_kbuf *b, bhop_i128 v);
void bhop_kbuf_u128(bhop_kbuf *b, bhop_u128 v);
void bhop_kbuf_bool(bhop_kbuf *b, bool v);
void bhop_kbuf_char(bhop_kbuf *b, uint32_t scalar);   /* as UTF-8 */
void bhop_kbuf_str(bhop_kbuf *b, bhop_str s);
void bhop_kbuf_f16(bhop_kbuf *b, bhop_f16 v);
void bhop_kbuf_bf16(bhop_kbuf *b, bhop_bf16 v);
void bhop_kbuf_f32(bhop_kbuf *b, float v);
void bhop_kbuf_f64(bhop_kbuf *b, double v);
/* Writes the buffer to standard error and releases it. */
void bhop_kbuf_flush(bhop_kbuf *b);

/* 2. Whole call: the format string as written in the source (after escape
 *    decoding of the string literal) and the arguments. Each `{}` takes the
 *    next argument, `{{` and `}}` print one brace, and any other brace
 *    prints as itself. The checker makes placeholders and arguments agree;
 *    if they did not, a placeholder with no argument prints `{!missing}` and
 *    each argument left over prints as `{!extra}` and its value (std.md 5).
 *    Output is immediate on the current task. */
typedef enum bhop_karg_kind {
    BHOP_KA_I64, BHOP_KA_U64, BHOP_KA_I128, BHOP_KA_U128, BHOP_KA_BOOL, BHOP_KA_CHAR,
    BHOP_KA_STR, BHOP_KA_F16, BHOP_KA_BF16, BHOP_KA_F32, BHOP_KA_F64, BHOP_KA_DYN,
} bhop_karg_kind;

typedef struct bhop_karg {
    bhop_karg_kind kind;
    /* An `Error` made from its type's cancellation error (spec 11.3), which
     * a `fail_fast` scope replaces with the error it recorded. */
    bool cancel;
    /* An `Error`'s return trace (spec 9.8): the id of its last location,
     * which an error union's trace gives it (DESIGN.md 7). */
    uint32_t trace;
    union {
        int64_t i64;
        uint64_t u64;
        bhop_i128 i128;
        bhop_u128 u128;
        bool b;
        uint32_t c;
        bhop_str s;
        bhop_f16 h;
        bhop_bf16 bh;
        float f32;
        double f64;
        struct { void *data; void (*fn)(void *, void *); } dyn;   /* BHOP_KA_DYN */
    } v;
} bhop_karg;
typedef bhop_karg bhop_error;   /* the predeclared `Error`: see Errors below */

static inline bhop_karg bhop_karg_i64(int64_t v) { return (bhop_karg){ .kind = BHOP_KA_I64, .v.i64 = v }; }
static inline bhop_karg bhop_karg_u64(uint64_t v) { return (bhop_karg){ .kind = BHOP_KA_U64, .v.u64 = v }; }
static inline bhop_karg bhop_karg_i128(bhop_i128 v) { return (bhop_karg){ .kind = BHOP_KA_I128, .v.i128 = v }; }
static inline bhop_karg bhop_karg_u128(bhop_u128 v) { return (bhop_karg){ .kind = BHOP_KA_U128, .v.u128 = v }; }
static inline bhop_karg bhop_karg_bool(bool v) { return (bhop_karg){ .kind = BHOP_KA_BOOL, .v.b = v }; }
static inline bhop_karg bhop_karg_char(uint32_t v) { return (bhop_karg){ .kind = BHOP_KA_CHAR, .v.c = v }; }
static inline bhop_karg bhop_karg_str(bhop_str v) { return (bhop_karg){ .kind = BHOP_KA_STR, .v.s = v }; }
static inline bhop_karg bhop_karg_f16(bhop_f16 v) { return (bhop_karg){ .kind = BHOP_KA_F16, .v.h = v }; }
static inline bhop_karg bhop_karg_bf16(bhop_bf16 v) { return (bhop_karg){ .kind = BHOP_KA_BF16, .v.bh = v }; }
static inline bhop_karg bhop_karg_f32(float v) { return (bhop_karg){ .kind = BHOP_KA_F32, .v.f32 = v }; }
static inline bhop_karg bhop_karg_f64(double v) { return (bhop_karg){ .kind = BHOP_KA_F64, .v.f64 = v }; }

void bhop_kprint(const char *fmt, size_t fmt_len, const bhop_karg *args, size_t nargs);

/* Appends the {} form of one argument (std.md 5) to a buffer. */
void bhop_kbuf_arg(bhop_kbuf *b, const bhop_karg *a);

/* ---- Interface values (spec 8.6) ------------------------------------------------
 * A `dyn I` is a data pointer and a method table. A table holds the tables
 * of the interfaces I includes directly, in the order I lists them, then
 * one function per method of I's own, in declaration order; each function
 * takes the data pointer first, then the method's parameters (a `mut`
 * parameter as a pointer). The compiler generates the tables. */
typedef union bhop_slot {
    const union bhop_slot *vt;
    void (*fn)(void);
} bhop_slot;

typedef struct bhop_dyn {
    void *data;
    const bhop_slot *vt;
} bhop_dyn;

/* ---- Formatting (std.md 5) -------------------------------------------------------
 * A `Formatter` is a bhop_fmt: the buffer being written and the
 * specification of the placeholder being formatted. A `dyn Format`'s table
 * has one function, bhop_fmt_fn. */

typedef struct bhop_fmt {
    bhop_kbuf *out;
    bhop_spec spec;
} bhop_fmt;

typedef void (*bhop_fmt_fn)(void *self, bhop_fmt *f);

/* Part `part` of f's specification, for std/fmt's `f.spec()`: 0 the fill,
 * 1 the alignment (0 none, 1 '<', 2 '^', 3 '>'), 2 to 4 the flags `+`,
 * `#` and `0`, 5 and 6 the width and the precision plus one (0 none), 7
 * the type character (0 none). */
void bhop_fmt_spec_part(bhop_fmt *f, uint32_t part, uint32_t *out);

/* `f.write(s)`: s as it is. */
void bhop_fmt_write(bhop_fmt *f, bhop_str s);
void bhop_fmt_bytes(bhop_fmt *f, const char *s, size_t n);
/* `f.print(fmt, ..args)`: the arguments formatted into fmt; the
 * placeholder's own specification is restored afterwards. */
void bhop_fmt_print(bhop_fmt *f, bhop_str fmt, const bhop_dyn *args, uint64_t nargs);
/* The leaves, each applying f->spec (std.md 5.2). */
void bhop_fmt_i128(bhop_fmt *f, bhop_i128 v);
void bhop_fmt_u128(bhop_fmt *f, bhop_u128 v);
void bhop_fmt_float(bhop_fmt *f, double v, bhop_float_kind kind);
void bhop_fmt_bool(bhop_fmt *f, bool v);
void bhop_fmt_char(bhop_fmt *f, uint32_t v);
void bhop_fmt_str(bhop_fmt *f, bhop_str s);
void bhop_fmt_complex(bhop_fmt *f, double re, double im, bhop_float_kind kind);
/* The `null` of an optional (std.md 5.2): padded with the fill and
 * alignment, by default right when the payload is a number. */
void bhop_fmt_null(bhop_fmt *f, bool number);

/* `io.print(fmt, ..args)`: formats and writes to standard output with one
 * write. */
void bhop_io_print(bhop_str fmt, const bhop_dyn *args, uint64_t nargs);
/* `io.eprint(fmt, ..args)`: the same for standard error, after flushing
 * standard output. */
void bhop_io_eprint(bhop_str fmt, const bhop_dyn *args, uint64_t nargs);
/* The value of the n bytes at p, a decimal or `inf`, `infinity` or `nan`
 * that the prelude's parse_float has checked, as a double: rounded to
 * nearest, or with odd, rounded to odd (toward zero, with the lowest bit
 * set when inexact), so that converting it to a narrower float rounds
 * once (std.md 3). */
double bhop_parse_decimal(const uint8_t *p, uint64_t n, bool odd);
/* `kprint` of user types and format specifications: formats and writes
 * to standard error with one write, after flushing standard output. */
void bhop_kprint_fmt(bhop_str fmt, const bhop_dyn *args, uint64_t nargs);

/* ---- Counted objects (spec 3.5, 7.4, 7.7, 7.8; DESIGN.md 5.9) --------------------
 * A `shared T` is a pointer to the object's value. A header of 32 bytes
 * (bhop_ref_hdr) lies just before it, with the object's count, which is
 * atomic: handles cross tasks (7.7). Nothing reached through a handle is
 * written, but for the contents of a Mutex, Atomic or Channel. */
typedef struct bhop_visitor bhop_visitor;
typedef struct bhop_type {
    uint64_t size, align;
    void (*drop)(void *value);      /* the type's own `drop` method, or null */
    void (*parts)(void *value);     /* destroys the value's parts, or null */
    /* Destroys the value's parts from step `state` on, like `parts`, but
     * returns at a field holding a handle whose release left the object
     * to destroy: that object in *child, and the step to resume at. It
     * returns BHOP_STEP_DONE when every part is destroyed. Null when no
     * field is a handle, and then `parts` is used (7.8). */
    uint32_t (*step)(void *value, uint32_t state, void **child);
    /* Calls bhop_trace_ref for each `shared` handle the value holds, for
     * the leak report (test contract 2.5), or null when there is none. */
    void (*shtrace)(void *value, bhop_visitor *v);
} bhop_type;

#define BHOP_STEP_DONE 0xFFFFFFFFu

struct bhop_visitor {
    void (*strong)(bhop_visitor *v, void *obj);
    bool fixed;                 /* skip what a Channel or Mutex holds, which can change */
};

static inline void bhop_trace_ref(bhop_visitor *v, void *p)
{
    if (p)
        v->strong(v, p);
}

typedef struct bhop_ref_hdr {
    uint64_t count;                 /* handles (atomic) */
    const bhop_type *ti;
    uint32_t flags;                 /* BHOP_RF_* (atomic) */
    uint32_t pad;
    uint64_t pad2;
} bhop_ref_hdr;

#define BHOP_REF_HDR(p) ((bhop_ref_hdr *)((char *)(p) - sizeof(bhop_ref_hdr)))

enum {
    /* Reached from a `once let`, so alive until the process exits: its
     * count is no longer kept (bhop_once_reach). Set once, never cleared. */
    BHOP_RF_IMMORTAL = 1u,
    BHOP_RF_SEEN = 2u,               /* the leak report's walk reached it */
};

/* `share(v)`: a new object of type ti with one handle; the caller stores
 * the value. */
void *bhop_share_new(const bhop_type *ti);
/* One more handle (p may be null). */
void bhop_ref_retain(void *p);
/* `unshare` (7.7): whether p is the last handle; freeing it without
 * destroying the value, moved out. */
void bhop_unshare_last(void *p, bool *last);
void bhop_unshare_free(void *p);
/* One fewer; at zero, destroys the value, depth-first (7.8) and without
 * deep C recursion: through the `step` glue on a stack of frames on the
 * heap, and, for releases from other glue past 256 nested destructions,
 * objects wait on a per-thread stack, destroyed last first when the
 * outermost finishes. */
void bhop_ref_release(void *p);
/* Releases p, but returns it instead of destroying it when it is to be
 * destroyed, else null; for the `step` glue. */
void *bhop_ref_release_take(void *p);

/* An exported function called from C (13.5): its entry point calls it
 * between these. On a thread the runtime did not start, enter attaches
 * the thread as a new task in the root scope and returns 1; leave, given
 * that, detaches the thread. */
int bhop_export_enter(void);
void bhop_export_leave(int attached);

/* std/time (std.md 7): the monotonic clock in nanoseconds, and a wait of
 * ns nanoseconds, which returns true, without waiting, when the code is
 * cancelled (spec 11.3), also when it is cancelled during the wait. */
void bhop_clock_ns(int64_t *out) BHOP_NOTHROW;
int64_t bhop_wall_ns(void) BHOP_NOTHROW;
/* Opaque process identities; exhaustion never wraps into a reused identity. */
uint64_t bhop_unique_id(void);
bool bhop_sleep_ns(int64_t ns);

/* Waiting for descriptors (DESIGN.md 7.2). bhop_wait_fd suspends the task
 * until fd is ready for `events`, `until` (monotonic ns; INT64_MAX: no
 * limit) passes, or its code is cancelled (spec 11.3), which it is at
 * once in cancelled code: 0, -ETIMEDOUT, -ECANCELED or -errno. A
 * descriptor with no readiness (a regular file) is ready. bhop_wait_fds
 * waits for the first of n descriptors (at most 4, those negative
 * ignored) and returns the mask of those ready, or the same errors.
 * BHOP_FD_PROC (kqueue only) waits for the end of the process whose pid is
 * given as fd. */
enum { BHOP_FD_READ = 1, BHOP_FD_WRITE = 2, BHOP_FD_PROC = 4 };
#ifdef _WIN32
/* Adapter for Windows socket providers. On success the runtime owns the
 * SOCKET and returns an entry for OwnedFd. Borrow only while that entry is
 * live. Keep Winsock initialized until all owners and watches are dropped. */
int32_t bhop_win_socket_adopt(uintptr_t socket);
uintptr_t bhop_win_socket_borrow(int32_t fd);
#endif
int32_t bhop_watch_dup(int32_t fd);
void bhop_watch_close(int32_t fd);
void bhop_poll_close(intptr_t q);
intptr_t bhop_poll_open(void);
int32_t bhop_poll_add(intptr_t q, int32_t fd, uintptr_t token);
int32_t bhop_poll_arm(intptr_t q, int32_t fd, uint32_t events, uintptr_t token);
int32_t bhop_poll_del(intptr_t q, int32_t fd);
int32_t bhop_poll_fetch(intptr_t q, uintptr_t *tokens, int32_t *errors, uint32_t cap);
int32_t bhop_poll_park(intptr_t q, int64_t until);
int32_t bhop_poll_wait(intptr_t q, uintptr_t *tokens, int32_t *errors, uint32_t cap, int64_t until);
int bhop_wait_fd(int32_t fd, uint32_t events, int64_t until);
int bhop_wait_fds(const int32_t *fds, uint32_t n, uint32_t events, int64_t until);
/* One read or write of a descriptor the runtime has made non-blocking (a
 * pipe of std/os), a blocking operation: the number of bytes (a write may
 * be short), -ECANCELED when the code is cancelled, at once or while it
 * waits for the descriptor, or -errno. std/os declares these. */
int64_t bhop_fd_read(int32_t fd, void *p, uint64_t n);
int64_t bhop_fd_write(int32_t fd, const void *p, uint64_t n);
/* std/io's standard streams (std.md 4.4), the bodies of its intrinsics:
 * a read of fd 0, a write of fd 1 or 2 after what io.print buffered,
 * and a flush of the C stream io.print uses, under the same lock, so
 * that output keeps its order and each write is atomic. Each returns the number of bytes,
 * or -errno; a read or write, a blocking operation (std.md 4.3), returns
 * -ECANCELED when the code is cancelled. bhop_io_kind gives the ordinal of
 * std/io's IoKind for an errno value, for std/io, std/fs and std/os;
 * ECANCELED is Cancelled. */
int64_t bhop_stream_read(int32_t fd, uint8_t *p, uint64_t n);
int64_t bhop_stream_write(int32_t fd, const uint8_t *p, uint64_t n);
int64_t bhop_stream_flush(int32_t fd);
int bhop_io_kind(int code);
/* std/io's os_message (std.md 4.3) and flush (4.4). */
bhop_str bhop_os_message(int32_t code);
void bhop_io_flush(void);
/* std/os (std.md 6): the command line, kept by main; the end of the
 * process at once, after flushing the standard streams; and the children
 * of os.Command. bhop_child_watch returns the record for a spawned child, or
 * null with *err set when it cannot watch it (Linux: no pidfd_open before
 * 5.3), after killing and reaping it; bhop_child_wait waits for it as a
 * blocking operation, setting *code to the exit status, or -1 and *sig to
 * the signal that ended it, and returns 0, or 1 when the code is
 * cancelled (it kills the child then, and reaps nothing); bhop_child_kill
 * sends SIGKILL unless the child has been reaped (0, or errno);
 * bhop_child_end kills the child unless it has been reaped, then reaps
 * it, not as a blocking operation (a cancelled Command.output);
 * bhop_child_release frees the record, and a child still running is
 * reaped when it ends. std/os declares these in its own header. */
extern int bhop_argc;
extern char **bhop_argv;
_Noreturn void bhop_os_exit(int code);
void *bhop_child_watch(intptr_t process, int *err);
int bhop_child_wait(void *child, int *code, int *sig);
int bhop_child_kill(void *child);
void bhop_child_end(void *child);
void bhop_child_release(void *child);
/* Reports a body of the runtime not implemented, reached at run time,
 * and exits with status 2, as bhopc does for what it does not implement. */
_Noreturn void bhop_not_implemented(void);

/* A `once let` (4.6): computed at its first read, at most once. Generated
 * code tests bhop_once_done, and otherwise calls bhop_once_begin, which
 * returns true when the caller is to compute the value, then calls
 * bhop_once_end; false when another task computed it meanwhile (the
 * caller waits for it). A read by the task computing it, or by a task
 * nested in it through scopes the initializer entered, panics with
 * `once-cycle`. All zero is a new one. */
struct bhop_wait;
typedef struct bhop_wlist {
    struct bhop_wait *head, *tail;
} bhop_wlist;
typedef struct bhop_once {
    int state;                  /* BHOP_ONCE_*, read and written atomically */
    uint32_t lk;                /* the runtime's lock of it (rt_lk) */
    void *owner;                /* the task computing it */
    void *scope;                /* the owner's innermost scope when it began */
    struct bhop_once *next;      /* the owner's other onces being computed */
    bhop_wlist waiters;          /* the readers waiting for it, under lk */
} bhop_once;
enum { BHOP_ONCE_NEW, BHOP_ONCE_RUNNING, BHOP_ONCE_DONE, BHOP_ONCE_POISONED };
static inline bool bhop_once_done(bhop_once *o)
{
    return __atomic_load_n(&o->state, __ATOMIC_ACQUIRE) == BHOP_ONCE_DONE;
}
bool bhop_once_begin(bhop_once *o, const char *file, uint32_t line, uint32_t col);
void bhop_once_end(bhop_once *o);
/* Before a call that may lock a Mutex (lock, lock_poisoned,
 * Condvar.wait, or a call through a function value whose first parameter
 * is a Mutex, Channel or Condvar): the site at which a lock the task
 * already holds is reported (11.9, mutex-reentered). */
void bhop_lend_site(const char *file, uint32_t line, uint32_t col);
/* Visit the initialized elements of an array or list. */
void bhop_trace_elements(void *base, uint64_t count, uint64_t stride,
                        void (*trace)(void *, bhop_visitor *), bhop_visitor *visitor);
/* The value of an initialized `once let`, at value, holds `shared`
 * handles, which trace visits: the objects it reaches, other than through
 * what a Channel or Mutex holds, are never released (they become
 * immortal), and are not leaks (test contract 2.5). */
void bhop_once_reach(void *value, void (*trace)(void *value, bhop_visitor *v));

/* ---- Tasks (spec 11; DESIGN.md 7.2-7.9) -------------------------------------------
 * Each spawned task owns one operating-system thread. Generated code calls these through the intrinsic
 * bodies of std's Task, Scope, Channel and Mutex and through `scope`,
 * `spawn` and `select`; handles hold the records as `usize` fields. */

/* The running task's state lives in a block of the runtime's
 * (DESIGN.md 7.2): the task's record holds it. It is reached
 * through one pointer, the thread's slot bhop_cur. The block starts with
 * what generated code reaches. */
typedef struct bhop_frec bhop_frec;
typedef struct bhop_tstate {
    uintptr_t stack_limit;      /* bhop_stack_limit; zero during overflow reporting */
    uint32_t cleanup_depth;     /* bhop_cleanup_depth */
    int reaping;                /* bhop_reaping */
    bhop_frec *frecs;            /* bhop_frecs */
    uintptr_t tl_bias;          /* its `task_local var` block less their images' start (BHOP_TL) */
    uint64_t allocs;            /* the heap allocations the task made (testing.allocations) */
} bhop_tstate;
/* Access the current thread's task block through bhop_ts(). The ELF asm
 * names bhop_slot_epoch so loads can merge within an inlined body but
 * are not kept across calls that may change the current task binding. */
extern __thread bhop_tstate *bhop_cur;
extern char bhop_slot_epoch;
/* A separate thread-local slot lets the stack check read the limit
 * without first loading the task block. The runtime updates both
 * copies when setting or clearing a limit (rt_limit_set). */
extern __thread uintptr_t bhop_slimit;
#if defined(__x86_64__) && defined(__ELF__) && (!defined(__PIC__) || defined(__PIE__))
/* Local-exec: the program is an executable. */
#define BHOP_TS_LOAD "movq %%fs:bhop_cur@tpoff, %0"
#define BHOP_SL_LOAD "movq %%fs:bhop_slimit@tpoff, %0"
#elif defined(__aarch64__) && defined(__ELF__) && (!defined(__PIC__) || defined(__PIE__))
/* Untested. The thread pointer and the load are one statement, so the
 * thread's address is never kept apart from the load. */
#define BHOP_TS_LOAD "mrs %0, tpidr_el0\n\tadd %0, %0, #:tprel_hi12:bhop_cur, lsl #12\n\t" \
                    "ldr %0, [%0, #:tprel_lo12_nc:bhop_cur]"
#define BHOP_SL_LOAD "mrs %0, tpidr_el0\n\tadd %0, %0, #:tprel_hi12:bhop_slimit, lsl #12\n\t" \
                    "ldr %0, [%0, #:tprel_lo12_nc:bhop_slimit]"
#endif
#ifdef BHOP_TS_LOAD
/* Macros, not inline functions: the line records of a function inlined
 * at every function's entry left gdb no statement of the body to break
 * at (tests/driver, debug-lines). */
#define bhop_ts()                                                                  \
    __extension__({                                                               \
        bhop_tstate *bhop_s_;                                                       \
        __asm__ __inline__(BHOP_TS_LOAD : "=r"(bhop_s_) : "m"(bhop_slot_epoch));     \
        bhop_s_;                                                                   \
    })
/* The stack limit, in one asm statement, which the C compiler counts as
 * one instruction when it weighs inlining: the task pointer's load and
 * the limit's as two statements made small functions such as
 * StringBuilder.push too large to inline at -O1, which cost json_bench's
 * encoding up to 60% (DESIGN.md 7.13). */
#define bhop_ts_limit()                                                            \
    __extension__({                                                               \
        uintptr_t bhop_v_;                                                         \
        __asm__ __inline__(BHOP_SL_LOAD : "=r"(bhop_v_) : "m"(bhop_slot_epoch));     \
        bhop_v_;                                                                   \
    })
#elif defined(__APPLE__)
/* Tasks stay on their native threads. The compiler may therefore reuse
 * a TLS address across calls, while still seeing stores to the slot.
 * Direct access lets it share address lookups within a generated body. */
#define bhop_ts() (bhop_cur)
#define bhop_ts_limit() (bhop_slimit)
#else
/* Out-of-line access on targets without a specialized load. */
bhop_tstate *bhop_ts(void);
uintptr_t bhop_ts_limit(void);
#endif

/* bhop_ts_limit: the lowest address the running task's frames may reach
 * plus a reserve for the runtime's own calls (0: unchecked), its block's
 * stack_limit (bhop_stack_limit in the runtime). Every function compares its
 * frame against it on entry (BHOP_STACK_CHECK) and goes to the runtime's
 * slow path when it is below, which panics with `stack-overflow` at the
 * function. Before a panic it clears the limit, so that the stop of its
 * panic leaves the stack without unwinding it (DESIGN.md 7.6): no frame
 * cleanup runs.
 *
 * The estimate est of a check is 0 for a frame of up to 4 KiB, which the
 * reserve under the limit covers (DESIGN.md 7.2): the frame address
 * itself must be above the limit. A larger frame's estimate, rounded up to
 * 4 KiB, must fit above it. */

/* The slow path of a check that passes its location: need is the frame
 * less the estimate. On Darwin the caller enters it only for a nonzero
 * limit, and the same native thread owns that limit. */
#ifdef __APPLE__
_Noreturn
#endif
__attribute__((cold)) void bhop_stack_slow(uintptr_t need, const char *file, uint32_t line, uint32_t col) BHOP_NOTHROW;
#if defined(_WIN32) || (defined(BHOP_NATIVE_STACK) && ((defined(__APPLE__) && defined(__aarch64__)) || \
    (defined(__linux__) && defined(__GLIBC__) && (defined(__x86_64__) || defined(__aarch64__)))))
/* The C backend probes large frames. The OS protects the main stack and
 * the threads allocated by the runtime have explicit guard pages. */
#define BHOP_NATIVE_STACK_GUARDS 1
#define BHOP_STACK_CHECK(...) ((void)0)
#define BHOP_STACK_CHECK_LARGE(...) ((void)0)
#elif defined(__x86_64__) && defined(__ELF__) && (!defined(__PIC__) || defined(__PIE__)) && !defined(__AVX__) && \
    (defined(__clang__) ? __clang_major__ >= 15 : __GNUC__ >= 14)
/* The whole check is one asm statement that the C compiler does not see
 * call anything, with the same text wherever the estimate is the same:
 * the location stays out of it, so that gcc and clang merge the checks
 * of the functions inlined into one, as they merge any two equal pure
 * computations, and drop the checks that an earlier one of the same
 * frame implies. Two checks of one frame with one estimate are one, even
 * with a call between them: the frame has not moved. The statement
 * reads the frame address as an operand, so that the C compiler places
 * it after the frame is set up; its result goes to an empty volatile
 * statement, without which it would be dropped as unused.
 *
 * The slow path is out of line, in a section of its own that the default
 * linker scripts place with the cold code (not in .text.unlikely, where
 * gcc's exception tables take a function's cold part to start at a label
 * that the stubs would move): a call of
 * bhop_stack_tramp, which keeps every register a call may change (the
 * vector registers too, which code without AVX uses only in their low
 * halves) and calls bhop_stack_pc with the address of the check; then a
 * jump back to the check, which a request to yield has failed and which
 * passes once the slow path has restored the limit. The address of the
 * check follows the call, relative to itself, behind a two-byte jump
 * (the return address is not moved, for shadow stacks). On an overflow
 * the runtime finds the location of the check in the line table of the
 * executable (DESIGN.md 7.2). The red zone is stepped over. It needs no
 * memory clobber: a yield there is not observable (spec 11.1), as a
 * thread's preemption by the operating system is not, and per-task state
 * is reached by asm loads whose values are the task's on any thread.
 * Older compilers than those the form was measured with, AVX code and
 * other targets keep the check in C. */
#define BHOP_STACK_TRAMP 1
#define BHOP_STACK_PC 1
#define BHOP_STACK_CHECK(est, file, line, col)                                                    \
    do {                                                                                          \
        uintptr_t bhop_sd_;                                                                        \
        __asm__ __inline__("1:\tmovq %1, %0\n\tsubq %%fs:bhop_slimit@tpoff, %0\n\t"                \
                           ".if %c2\n\tcmpq %2, %0\n\t.endif\n\tjl 2f\n"                          \
                           ".pushsection .text.bhop_unlikely,\"ax\",@progbits\n"                   \
                           "2:\tlea -128(%%rsp), %%rsp\n\tcall bhop_stack_tramp\n\t"               \
                           ".byte 0xeb, 4\n\t.long 1b - .\n\tlea 128(%%rsp), %%rsp\n\tjmp 1b\n"   \
                           ".popsection"                                                          \
                           : "=&r"(bhop_sd_) : "r"(__builtin_frame_address(0)), "e"(est) : "cc"); \
        __asm__ __inline__ volatile("" :: "r"(bhop_sd_));                                          \
    } while (0)
#define BHOP_STACK_SLOW(est, file, line, col)                                                     \
    bhop_stack_slow((uintptr_t)__builtin_frame_address(0) - (est), file, line, col)
#elif defined(__aarch64__) && (defined(__ELF__) || defined(__APPLE__))
/* Untested. A call of bhop_stack_slow that the C compiler does not see as
 * one: a call through bhop_stack_tramp, which keeps every register a call
 * may change, inside an asm statement that claims only x30, which a
 * function with a frame record saves anyway, and the flags; macOS's
 * 128-byte red zone is stepped over. The operands are on the stack. */
#define BHOP_STACK_TRAMP 1
#ifdef __APPLE__
#define BHOP_TRAMP_CALL "bl _bhop_stack_tramp"
#else
#define BHOP_TRAMP_CALL "bl bhop_stack_tramp"
#endif
#define BHOP_STACK_SLOW(est, file, line, col)                                                     \
    __asm__ __inline__ volatile("sub sp, sp, #160\n\tstp %0, %1, [sp]\n\tstp %2, %3, [sp, #16]\n\t"   \
                                BHOP_TRAMP_CALL "\n\tadd sp, sp, #160"                                \
                                :: "r"((uintptr_t)__builtin_frame_address(0) - (est)), "r"(file),   \
                                "r"((uint64_t)(line)), "r"((uint64_t)(col)) : "x30", "cc")
#else
#define BHOP_STACK_SLOW(est, file, line, col)                                                     \
    bhop_stack_slow((uintptr_t)__builtin_frame_address(0) - (est), file, line, col)
#endif
#ifndef BHOP_NATIVE_STACK_GUARDS
/* Elsewhere, and for an estimate past 2 GiB (BHOP_STACK_CHECK_LARGE),
 * which an x86-64 instruction cannot hold, the check is C: the signed
 * distance from the frame to the limit, so that gcc drops the check of
 * a function inlined into a caller whose own check is the same or
 * larger, the frame address being the caller's, as long as the slow path
 * does not return. */
#ifdef __APPLE__
/* An overflow cannot resume on Darwin. Expose that even when the cold
 * call is hidden from the C compiler by the register-preserving trampoline.
 * A zero limit still disables checking during overflow reporting. */
#define BHOP_STACK_CHECK_LARGE(est, file, line, col)                                                \
    do {                                                                                          \
        uintptr_t bhop_limit_ = bhop_ts_limit();                                                     \
        if (__builtin_expect((intptr_t)((uintptr_t)__builtin_frame_address(0) - bhop_limit_)         \
                < (intptr_t)(est), 0) && bhop_limit_) {                                             \
            BHOP_STACK_SLOW(est, file, line, col);                                                   \
            __builtin_unreachable();                                                              \
        }                                                                                         \
    } while (0)
#else
#define BHOP_STACK_CHECK_LARGE(est, file, line, col)                                                \
    do {                                                                                          \
        if (__builtin_expect((intptr_t)((uintptr_t)__builtin_frame_address(0) - bhop_ts_limit()) \
                < (intptr_t)(est), 0))                                                            \
            BHOP_STACK_SLOW(est, file, line, col);                                                 \
    } while (0)
#endif
#ifndef BHOP_STACK_PC
#define BHOP_STACK_CHECK BHOP_STACK_CHECK_LARGE
#endif
#endif

/* The address of a large borrowed argument, for a parameter passed by
 * pointer (DESIGN.md 6, "Large arguments"): the callee keeps no pointer
 * to it past the call, which bhopc's scan of the text for taken
 * addresses (`&_N`) is not to see. */
#define BHOP_ARG(x) (&(x))

/* Cleanup code (`defer`, `errdefer`, `drop`) is never cancelled (11.3):
 * generated code raises the depth while it runs. */
#define bhop_cleanup_depth (bhop_ts()->cleanup_depth)
/* Drop glue adds BHOP_DROPPING to bhop_cleanup_depth while a type's own
 * `drop` runs, so that a stop inside it is known to interrupt a
 * destruction (DESIGN.md 7.6). */
#define BHOP_DROPPING 0x10000u
/* Abandonment of a stopped task (internal ownership bookkeeping):
 * while bhop_reaping is set, generated free/reap glue records retained
 * heap roots without user drops, count releases, frees or payload writes.
 * Normal drop glue can serve pure types because its runtime primitives
 * switch to this read-only retention mode. */
#define bhop_reaping (bhop_ts()->reaping)
void bhop_ref_reap(void *p);
/* An active destruction may have already released some fields. Its
 * bytes remain valid, but following those fields is unsafe. Sanitized
 * builds retain a conservative byte snapshot on containment instead. */
typedef struct bhop_abandon_guard {
    struct bhop_abandon_guard *next;
    const void *value;
    size_t size;
} bhop_abandon_guard;
void bhop_abandon_enter(bhop_abandon_guard *g, const void *value, size_t size);
void bhop_abandon_leave(bhop_abandon_guard *g);
#if defined(__SANITIZE_ADDRESS__)
#define BHOP_ABANDON_GUARD 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define BHOP_ABANDON_GUARD 1
#endif
#endif
#ifdef BHOP_ABANDON_GUARD
#define BHOP_VALUE_GUARD(name, p) \
    bhop_abandon_guard name __attribute__((cleanup(bhop_abandon_leave))); \
    bhop_abandon_enter(&(name), (p), sizeof *(p))
#define BHOP_DROP_GUARD(p) BHOP_VALUE_GUARD(bhop_ag, p)
#else
#define BHOP_VALUE_GUARD(name, p) ((void)0)
#define BHOP_DROP_GUARD(p) ((void)0)
#endif
/* A frame record (DESIGN.md 7.6): a function with many owners, or a long
 * body, links one into its thread's chain on entry and unlinks it at
 * each return. The unwind of a stop calls `free` on each record when it
 * reaches the record's frame, `frame` (__builtin_frame_address(0), which
 * lies below the frame's CFA and above its callees'), before that
 * frame's cleanups. The record's own address does not tell: under
 * AddressSanitizer locals may live on a separate fake stack. */
struct bhop_frec {
    bhop_frec *next;
    void (*free)(bhop_frec *);
    void *frame;
};
#define bhop_frecs (bhop_ts()->frecs)
/* What a frame record frees, one entry per owner, last first: the offsets
 * of the owner and of its flag in the record, and its free glue. */
typedef struct bhop_frdesc {
    uint32_t o, f;
    void (*free)(void *);
} bhop_frdesc;
void bhop_frec_free(bhop_frec *r, const bhop_frdesc *d, uint32_t n);
void bhop_frec_push(bhop_frec *r) BHOP_NOTHROW;
void bhop_frec_pop(bhop_frec *r) BHOP_NOTHROW;
void bhop_cleanup_enter_fn(void) BHOP_NOTHROW;
void bhop_cleanup_leave_fn(void) BHOP_NOTHROW;
/* The free glue of a reference and of a string, by address, for tables. */
void bhop_frec_ref(void *p);
void bhop_frec_str(void *p);

/* A panic contained by a contained task (9.10): what its `Panic` holds,
 * and the contained task whose result it becomes. */
typedef struct bhop_panic_info {
    const char *kind;
    const char *msg;
    size_t msg_len;
    const char *file;
    uint32_t line, col;
    void *task;
} bhop_panic_info;

/* A spawned call's entry: with p null, runs the call on the argument
 * block and stores its result; otherwise stores the `Panic` p describes
 * as the (contained) task's result. */
typedef void (*bhop_thunk)(void *args, void *result, const bhop_panic_info *p);
enum { BHOP_SPAWN_PINNED = 8u };
/* What a pinned spawn returns instead of a task when it fails (spec 11.2):
 * SpawnError's tag plus one. Its arguments are destroyed (BHOP_THUNK_DESTROY). */
enum { BHOP_SPAWN_PINNED_LIMIT = 1u, BHOP_SPAWN_NO_THREAD = 2u };
/* With p BHOP_THUNK_REAP, the thunk frees what the argument block owns,
 * without running any `drop`: a spawn stopped before its task started. */
#define BHOP_THUNK_REAP ((const bhop_panic_info *)1)
/* With p BHOP_THUNK_DESTROY, it destroys what the argument block owns,
 * running the `drop`s: a pinned spawn that failed (spec 11.2). */
#define BHOP_THUNK_DESTROY ((const bhop_panic_info *)3)
/* With p BHOP_THUNK_COPIES, it frees the copies it owns while the call
 * runs (copied arguments of parameters that do not take them, and the
 * function value): its task was stopped inside the call. */
#define BHOP_THUNK_COPIES ((const bhop_panic_info *)2)
/* The cleanup of the thunk's flag `held`, set while the call runs. */
void bhop_thunk_copies(void);
static inline void bhop_thunk_unhold(int *held)
{
    if (__builtin_expect(*held, 0))
        bhop_thunk_copies();
}
uintptr_t bhop_task_spawn(bhop_thunk thunk, const void *args, size_t args_size, size_t args_align,
                         size_t res_size, size_t res_align, void (*res_drop)(void *),
                         void (*res_free)(void *), uint64_t stack,
                         uintptr_t scope, uint32_t flags, const char *file, uint32_t line, uint32_t col);
/* Waits for the task and moves its result to out (null for `void`). A
 * task stopped by a contained panic has no result: joining it panics
 * with `task-stopped` (9.10), at the location bhop_task_join_site gave
 * last on this thread (generated code calls it just before a `join`). */
void bhop_task_join(uintptr_t task, void *out);
void bhop_task_join_site(const char *file, uint32_t line, uint32_t col);
/* A handle dropped without `join`: the result is destroyed now, or by the
 * task as it finishes. */
void bhop_task_drop(uintptr_t task);
void bhop_task_reap(uintptr_t task);
/* In a spawned call's entry: whether the task's scope is `fail_fast`, and
 * the task failing with error e (moved) and its trace; task is the
 * contained task a panic fails (null: the running one). */
bool bhop_task_wants_error(void *task);
void bhop_task_fail(void *task, bhop_error *e, uint32_t trace);

/* `scope` (11.2): flags 1 fail_fast, 2 timeout, 4 deadline; the record
 * goes to *h. bhop_task_scope_end waits for the scope's tasks, after
 * cancelling the scope when `early` (an exit other than the block's end);
 * when e is not null (an error exit of a function returning `Error`) and
 * holds a cancellation error, a `fail_fast` scope's recorded error
 * replaces it and *trace continues its trace at the scope. */
void bhop_task_scope_begin(uintptr_t *h, uint32_t flags, int64_t timeout, int64_t deadline);
void bhop_task_scope_end(uintptr_t h, bool early, bhop_error *e, uint32_t *trace, const char *file,
                        uint32_t line, uint32_t col);
void bhop_task_scope_cancel(uintptr_t h);
bool bhop_task_scope_is_cancelled(uintptr_t h);
/* The recorded error of a `fail_fast` scope, cloned into *out; false when
 * none. */
bool bhop_task_scope_first_error(uintptr_t h, bhop_error *out);
/* `runtime.is_cancelled()`. */
bool bhop_task_is_cancelled(void);
/* runtime.set_pinned_limit and runtime.yield (std.md 3). */
void bhop_set_pinned_limit(uint64_t n);
void bhop_yield(void);
/* The one way a task waits (DESIGN.md 7.2): bhop_park suspends the running
 * task until bhop_unpark(task) or until `until` (monotonic ns; INT64_MAX:
 * no limit) passes. It may return early, so a caller loops on its
 * condition. bhop_unpark may be called from any thread, one the runtime
 * did not start included (a device's completion callback), and a wake
 * that comes before the park is not lost. */
void bhop_park(int64_t until);
void bhop_unpark(void *task);

/* An `Error` holding a cancellation (`Cancelled`), for a `select` that
 * fails its function returning `Error`. */
bhop_error bhop_error_cancelled(void);
void bhop_task_cancel_error(bhop_error *out);
void bhop_task_record_error(const void *value, bhop_fmt_fn fmt, size_t size, size_t align,
                           bool snapshot, uint64_t tid, uint32_t trace);
/* A copy of e sharing its held value. */
bhop_error bhop_error_clone(const bhop_error *e);
/* One more reference to what e holds, as copying an `Error` (9.5) takes. */
void bhop_error_retain(const bhop_error *e);
/* An `Error` holding the text that fn prints for v. */
bhop_error bhop_error_formatted(const void *v, bhop_fmt_fn fn);
/* Out-parameter forms for generated code: `builtin.sleep_ns` and
 * `builtin.is_cancelled`, and the cleanup code that is never cancelled
 * (defer, errdefer and drop, spec 11.3). */
static inline void bhop_sleep_into(int64_t ns, bool *out) { *out = bhop_sleep_ns(ns); }
static inline void bhop_is_cancelled_into(bool *out) { *out = bhop_task_is_cancelled(); }
static inline void bhop_cleanup_enter(void) { bhop_cleanup_depth++; }
static inline void bhop_cleanup_leave(void) { bhop_cleanup_depth--; }
/* A memory ordering of std/sync's `Order` (Relaxed, Acquire, Release,
 * AcqRel, SeqCst) as GCC's, and the ordering of a failed compare-exchange
 * (AcqRel reads with Acquire, Release with Relaxed, spec 11.11); a
 * `LoadOrder` (Relaxed, Acquire, SeqCst) and a `StoreOrder` (Relaxed,
 * Release, SeqCst) as GCC's. */
static inline int bhop_mo(uint32_t o) { return o == 0 ? __ATOMIC_RELAXED : o == 1 ? __ATOMIC_ACQUIRE : o == 2 ? __ATOMIC_RELEASE : o == 3 ? __ATOMIC_ACQ_REL : __ATOMIC_SEQ_CST; }
static inline int bhop_mo_load(uint32_t o) { return o == 0 ? __ATOMIC_RELAXED : o == 1 ? __ATOMIC_ACQUIRE : __ATOMIC_SEQ_CST; }
static inline int bhop_mo_store(uint32_t o) { return o == 0 ? __ATOMIC_RELAXED : o == 1 ? __ATOMIC_RELEASE : __ATOMIC_SEQ_CST; }
static inline int bhop_mo_fail(uint32_t o) { return o == 0 || o == 2 ? __ATOMIC_RELAXED : o == 1 || o == 3 ? __ATOMIC_ACQUIRE : __ATOMIC_SEQ_CST; }

/* Channel[T] (11.4): values of `size` bytes, destroyed by dropv (null:
 * nothing to do); cap UINT64_MAX is unbounded. Status of send and recv: 0
 * done, 1 closed, 2 cancelled. A send that fails leaves its value at v. */
uintptr_t bhop_chan_new(uint64_t size, uint64_t align, void (*dropv)(void *), void (*freev)(void *),
                       uint64_t cap);
uint32_t bhop_chan_send(uintptr_t ch, void *v);
uint32_t bhop_chan_recv(uintptr_t ch, void *out);
void bhop_chan_close(uintptr_t ch);
void bhop_chan_free(uintptr_t ch);
void bhop_chan_reap(uintptr_t ch);
/* The leak report's walk (test contract 2.5) of the values queued, with
 * sh, the glue visiting a value's `shared` references. */
void bhop_chan_shtrace(uintptr_t ch, bhop_visitor *v, void (*sh)(void *, bhop_visitor *));

/* Mutex[T] (11.9): the value at v is moved in. bhop_mutex_lock returns 0
 * with the lock held and the value's address in *p, 1 when cancelled, 2
 * when poisoned (unless poisoned_ok). */
uintptr_t bhop_mutex_new(const void *v, uint64_t size, uint64_t align, void (*dropv)(void *),
                        void (*freev)(void *));
uint32_t bhop_mutex_lock(uintptr_t m, bool poisoned_ok, void **p);
void bhop_mutex_unlock(uintptr_t m);
bool bhop_mutex_is_poisoned(uintptr_t m);
void bhop_mutex_clear_poison(uintptr_t m);
void bhop_mutex_free(uintptr_t m);
void bhop_mutex_take(uintptr_t m, void *out, uint64_t size);
void bhop_mutex_reap(uintptr_t m);
/* The leak report's walk of the value held, as bhop_chan_shtrace. */
void bhop_mutex_shtrace(uintptr_t m, bhop_visitor *v, void (*sh)(void *, bhop_visitor *));

/* std/sync's Condvar (std.md 3). bhop_condvar_wait is called holding the
 * mutex m: it releases m and waits for a notification in one step, then
 * locks m again. It returns 0 with m held, 1 when cancelled and 2 when m
 * is poisoned, both without m held. */
uintptr_t bhop_condvar_new(void);
uint32_t bhop_condvar_wait(uintptr_t cv, uintptr_t m);
void bhop_condvar_notify(uintptr_t cv, bool all);
void bhop_condvar_free(uintptr_t cv);
/* std/sync's Semaphore (std.md 3). bhop_sem_acquire returns 0 with a
 * permit taken, 1 when cancelled. */
uintptr_t bhop_sem_new(uint64_t permits);
uint32_t bhop_sem_acquire(uintptr_t s);
bool bhop_sem_try_acquire(uintptr_t s);
void bhop_sem_release(uintptr_t s);
uint64_t bhop_sem_available(uintptr_t s);
void bhop_sem_free(uintptr_t s);

/* `select` (11.5) over std/sync's `Op[T]`, whose fields are those of
 * bhop_op. kind: 1 recv (obj the channel), 2 send (obj the channel, slot
 * the `?T` slot, niche: the slot is the value, null when empty; else
 * `has` at offset 0 and the value at offset arg), 3 join (obj the task),
 * 4 after (arg nanoseconds). bhop_task_select sets *idx to the chosen
 * operation, n for the default arm (flags & 1) and n + 1 for
 * cancellation, and leaves the chosen operation's result in its status
 * (0 a whole value at val, 1 done, 2 closed) and val. Choosing the join
 * of a task stopped by a contained panic panics with `task-stopped`. bhop_op_finish
 * releases what the result held, once the arm has taken it. */
typedef struct bhop_op {
    uint32_t kind, niche;
    int64_t arg;
    uintptr_t obj, slot, val;
    uint32_t status, pad;
} bhop_op;
void bhop_op_init(bhop_op *o, uint32_t kind, uintptr_t obj, int64_t arg);
void bhop_task_select(bhop_op **ops, uint32_t n, uint32_t flags, uint32_t *idx, const char *file,
                     uint32_t line, uint32_t col);
void bhop_op_finish(bhop_op *o);
void bhop_op_take(bhop_op *o, void *dst, size_t size, size_t stride, size_t payload);

/* Bounded wait-free SPSC ring control block for std/sync's Sender[T] / Receiver[T].
 * Fast path (begin/commit) is lock-free C11 acquire/release; slow path (wait/select)
 * parks with cancellation support. Slots are owned and dropped in BunnyHopper via builtin.Buf[T]. */
uintptr_t bhop_spsc_new(size_t cap);
int64_t bhop_spsc_begin_send(uintptr_t raw);
void bhop_spsc_commit_send(uintptr_t raw);
int64_t bhop_spsc_wait_send(uintptr_t raw);
int64_t bhop_spsc_begin_recv(uintptr_t raw);
void bhop_spsc_commit_recv(uintptr_t raw);
int64_t bhop_spsc_wait_recv(uintptr_t raw);
void bhop_spsc_close(uintptr_t raw);
bool bhop_spsc_release(uintptr_t raw);
size_t bhop_spsc_head(uintptr_t raw);
size_t bhop_spsc_tail(uintptr_t raw);
void bhop_spsc_free(uintptr_t raw);

/* `task_local var` (spec 11.1, DESIGN.md 7.9): generated code defines each
 * one, with its initial value, in a section of its own (BHOP_TLSEC), whose
 * contents the runtime copies into a block for each task; x's instance in
 * the running task lies at the offset of x's image in the section. */
#if defined(__APPLE__) && defined(__clang__)
/* These globals are immutable initialization images, not the task-local
 * instances. Darwin ASan otherwise inserts poisoned redzones into the
 * section that rt_tl_init copies as a byte image. Actual instances live
 * in separately allocated, sanitizer-checked blocks. */
#define BHOP_TLSEC __attribute__((section("__DATA,__bhop_tlocal"), no_sanitize("address")))
#elif defined(__APPLE__)
#define BHOP_TLSEC __attribute__((section("__DATA,__bhop_tlocal")))
#else
#define BHOP_TLSEC __attribute__((section("bhop_tlocal")))
#endif
#ifdef _WIN32
/* Each COFF initializer is a distinct image, shared by every caller that
 * refers to the same global across translation units. */
#define BHOP_TL(x) (*(__typeof__(x) *)bhop_native_task_locals(&(x), sizeof(x), __alignof__(x)))
#else
#define BHOP_TL(x) (*(__typeof__(x) *)(bhop_ts()->tl_bias + (uintptr_t)&(x)))
#endif

/* The native backend lays out its task-local images in one data block. */
void *bhop_native_task_locals(const void *image, size_t size, size_t align);

/* ---- Buffers and strings for std's containers (DESIGN.md 5.6) ---------------------
 * `builtin.Buf[T]` is a `T *`. bhop_buf_realloc resizes the buffer at p from
 * `old` to `new` elements of `size` bytes aligned to `align` (p may be
 * null, `new` 0 frees it and returns null), moving the elements bitwise;
 * a byte size past 2^47 panics with `invalid-argument`. */
void *bhop_buf_resize(void *p, uint64_t old, uint64_t new_, uint64_t size, uint64_t align) BHOP_NOTHROW;
_Noreturn __attribute__((cold)) void bhop_buf_overflow(void);
static inline void *bhop_buf_realloc(void *p, uint64_t old, uint64_t new_, uint64_t size, uint64_t align)
{
    if (__builtin_expect(new_ > (UINT64_C(1) << 47) / (size ? size : 1), 0))
        bhop_buf_overflow();
    return bhop_buf_resize(p, old, new_, size, align);
}
void bhop_buf_free(void *p) BHOP_NOTHROW;
/* The heap allocations the running task has made (std/testing). */
uint64_t bhop_allocations(void) BHOP_NOTHROW;

/* ---- Indirect enum fields (spec 4.4, DESIGN.md 5.7) -------------------------------
 * An indirect field holds a pointer to its value on the heap, a box: made
 * when the field is built (bhop_box_new copies the value in), freed without
 * destroying the value when the value moves out (bhop_box_free), and
 * destroyed with the value by bhop_box_drop. A null box is a field whose
 * value moved out. bhop_box_drop runs `step` glue (kbstep_<h>): it
 * destroys the parts of the value at vp from step s on, the last first,
 * and returns at a box it meets, with the box in *child, the box's own
 * step glue in *cstep (a bhop_bstep) and the step to resume at; BHOP_STEP_DONE when every
 * part is destroyed. Boxes nested to any depth are so destroyed in order
 * with a heap stack, not C recursion. */
typedef uint32_t (*bhop_bstep)(void *vp, uint32_t s, void **child, void **cstep);
void *bhop_box_new(const void *v, uint64_t size, uint64_t align) BHOP_NOTHROW;
/* The box at *slot, made (uninitialized) if it is null, for a store. */
void *bhop_box_ensure(void **slot, uint64_t size, uint64_t align) BHOP_NOTHROW;
void bhop_box_free(void **slot) BHOP_NOTHROW;
void bhop_box_drop(void **slot, bhop_bstep step);
/* Moves n elements of `size` bytes from index `from` to index `to`. */
void bhop_buf_move(void *p, uint64_t from, uint64_t to, uint64_t n, uint64_t size) BHOP_NOTHROW;
/* Copies the n elements of `size` bytes at src to index `at`, which they
 * do not overlap. */
void bhop_buf_copy(void *p, uint64_t at, const void *src, uint64_t n, uint64_t size) BHOP_NOTHROW;
static inline void bhop_buf_copy_inline(void *p, uint64_t at, const void *src, uint64_t n, uint64_t size)
{
    if (n && size)
        memcpy((char *)p + at * size, src, (size_t)(n * size));
}
#define bhop_buf_copy(p, at, src, n, size) bhop_buf_copy_inline((p), (at), (src), (n), (size))
/* A new `str` holding a copy of the bytes (assumed UTF-8), with a count
 * of one. */
bhop_str bhop_str_from_bytes(const uint8_t *p, uint64_t n);
bhop_str bhop_str_concat(const bhop_str *parts, uint64_t count);
/* Adopt validated UTF-8 from an exclusively owned List[u8], clearing its
 * fields. No payload copy; nonempty input allocates one shared owner. */
bhop_str bhop_str_take_bytes(uint8_t **bytes, uint64_t *len, uint64_t *cap);
/* `fmt` with its placeholders replaced by the arguments: as a new `str`,
 * or appended to the bytes of a List[u8] given by its fields `buf`,
 * `size` and `cap`, which grow as List.grow grows them. */
bhop_str bhop_format_str(bhop_str fmt, const bhop_dyn *args, uint64_t nargs);
void bhop_format_append(uint8_t **buf, uint64_t *size, uint64_t *cap, bhop_str fmt, const bhop_dyn *args,
                       uint64_t nargs);

/* ---- Errors -------------------------------------------------------------------
 * The predeclared `Error` (spec 9.5) holds any error whose type is Format:
 * a bhop_karg, whose kind BHOP_KA_DYN holds a heap copy of a value of another
 * type and its format function (bhop_karg_dyn). */
typedef bhop_karg bhop_error;

/* An `Error` holding the `size` bytes at `value`, moved into a block aligned
 * to `align`, printed by `fn` and destroyed by `drop` (null: nothing to do).
 * The block is counted, so that bhop_error_clone can share it. */
bhop_error bhop_karg_dyn(const void *value, size_t size, size_t align, bhop_fmt_fn fn, void (*drop)(void *),
                       void (*freev)(void *));
/* The same, for a value of the type whose identity is tid (cgen's hash of
 * the type, never 0 or 1), which `is` and `downcast` compare. */
bhop_error bhop_error_new(const void *value, size_t size, size_t align, bhop_fmt_fn fn, void (*drop)(void *),
                        void (*freev)(void *), uint64_t tid);
/* `e.context(msg)` (spec 9.5): a new Error holding msg and a copy of e,
 * whose `{}` form is `msg: e`, with e's trace. */
bhop_error bhop_error_context(const bhop_error *e, bhop_str msg);
/* `e.cause()`: true, with a copy of the wrapped error in *out, for an
 * Error made by bhop_error_context. */
bool bhop_error_cause(const bhop_error *e, bhop_error *out);
/* `e.is[E]()` and `e.downcast[E]()`: the original error under every
 * context layer, when its type's identity is tid; else false and null. */
bool bhop_error_is(const bhop_error *e, uint64_t tid);
void *bhop_error_downcast(const bhop_error *e, uint64_t tid);
/* One location of a return trace, for `e.trace()`: false when the ring
 * has reused id's slot; else its file (a new `str`), line and column, and
 * the id of the location before it in *prev (0: none). */
bool bhop_error_trace_step(uint32_t id, bhop_str *file, uint32_t *line, uint32_t *col, uint32_t *prev);
/* Destroys an Error: the copy bhop_karg_dyn made, after its drop glue. */
void bhop_error_from_box(bhop_error *out, void *box, bhop_fmt_fn fmt, bool cancelled);
void bhop_error_context_into(bhop_error *out, const bhop_error *e, const bhop_str *msg);
void bhop_error_drop(bhop_error *e);
void bhop_error_reap(bhop_error *e);

/* An error union's error held out of line (DESIGN.md 5.6): a pointer to
 * the value in a block laid out as an Error's heap copy, counted
 * atomically and immutable while shared. bhop_errbox_new moves the `size`
 * bytes at `value` into a new block, with the value's drop, free and
 * retain glue (retain null for an owned value, never shared) and its
 * type's identity. bhop_errbox_drop releases and clears *slot. During
 * containment bhop_errbox_reap retains the block and leaves *slot intact,
 * as bhop_error_reap does; outside containment it drops normally. Both
 * accept null. bhop_errbox_take frees the block after its value moved
 * out, which is then retained when the block is shared. bhop_errbox_unique
 * makes the block at *slot its holder's own before a write (copy on
 * write) and returns it. bhop_errbox_error is an `Error` that takes over
 * the block. A value that is not sendable has a block of its own:
 * bhop_errbox_clone gives the copy at *slot a new block with the value
 * retained. During containment bhop_errbox_free visits the payload with
 * read-only abandonment glue and retains the block without clearing
 * *slot; otherwise it releases the block through its free glue. */
void *bhop_errbox_new(const void *value, size_t size, size_t align, void (*drop)(void *), void (*freev)(void *),
                     void (*retain)(void *), uint64_t tid);
void bhop_errbox_retain(void *p) BHOP_NOTHROW;
void bhop_errbox_drop(void **slot);
void bhop_errbox_reap(void **slot);
void bhop_errbox_take(void **slot);
void bhop_errbox_clone(void **slot);
void bhop_errbox_free(void **slot);
void *bhop_errbox_unique(void **slot);
bhop_error bhop_errbox_error(void *p, bhop_fmt_fn fn) BHOP_NOTHROW;

/* `e.format(f)` (spec 9.5): the held value formatted with f's
 * specification, by its leaf or its own format function. */
void bhop_fmt_error(bhop_fmt *f, const bhop_error *e);

/* `main` returned an error of a type printed by `fn` (spec 9.11): as
 * bhop_main_error. */
_Noreturn __attribute__((cold)) void bhop_main_error_fmt(void *value, bhop_fmt_fn fn, uint32_t trace);

/* Error return traces (spec 9.8). Every error union carries the id of the
 * last location of its error's trace (0: none). The locations live in a
 * fixed ring of BHOP_TRACE_RING entries shared by all tasks (a task's error
 * reaches the task that joins it with its trace), each linked to the one
 * before it in its trace, so an error that is stored while others are
 * raised and handled keeps its own trace. `fail` starts a trace (prev 0);
 * an unwrap of `try` passing an error on continues the trace of the error union it took
 * the error from (prev). Returns the new location's id. Recording never
 * allocates; a trace whose oldest locations the ring has reused since
 * loses them. */
#define BHOP_TRACE_RING 16384
#define BHOP_TRACE_MAX 64
uint32_t bhop_trace_push(const char *file, uint32_t line, uint32_t col, uint32_t prev) BHOP_NOTHROW;

/* `main` returned error e, whose trace ends at location `trace` (spec
 * 9.11, test contract 2): flushes standard output, writes
 *     error: <e's {} form>
 *       at <file>:<line>:<col>      (one line per trace entry, oldest first)
 * to standard error in one write, and exits with status 1. At most the
 * first BHOP_TRACE_MAX locations are written. */
_Noreturn __attribute__((cold)) void bhop_main_error(const bhop_error *e, uint32_t trace);

/* ---- Float total order -----------------------------------------------------
 * `cmp` and `eq` of floats (spec 8.5) follow the IEEE 754 total order:
 * -NaN < -inf < ... < -0.0 < +0.0 < ... < +inf < NaN. On the bits of a value,
 * flipping every bit but the sign of a negative value gives a signed integer
 * key in that order. Each returns -1, 0 or 1. */
static inline int bhop_total_cmp_f64(double a, double b)
{
    int64_t x, y;
    memcpy(&x, &a, sizeof x);
    memcpy(&y, &b, sizeof y);
    x ^= (int64_t)((uint64_t)(x >> 63) >> 1);
    y ^= (int64_t)((uint64_t)(y >> 63) >> 1);
    return (x > y) - (x < y);
}

static inline int bhop_total_cmp_f32(float a, float b)
{
    int32_t x, y;
    memcpy(&x, &a, sizeof x);
    memcpy(&y, &b, sizeof y);
    x ^= (int32_t)((uint32_t)(x >> 31) >> 1);
    y ^= (int32_t)((uint32_t)(y >> 31) >> 1);
    return (x > y) - (x < y);
}

/* f16 and bf16, by their bits. */
static inline int bhop_total_cmp_half(uint16_t a, uint16_t b)
{
    int32_t x = (a & 0x8000u) ? -(int32_t)(a & 0x7fffu) - 1 : (int32_t)a;
    int32_t y = (b & 0x8000u) ? -(int32_t)(b & 0x7fffu) - 1 : (int32_t)b;
    return (x > y) - (x < y);
}

/* ---- Float formatting ----------------------------------------------------------
 * The default form of a float (std.md 5): the shortest decimal that reads
 * back as the same value of its type, the nearest to the value when several
 * have that length (ties: even last digit), laid out as Python's repr: fixed
 * notation with at least one digit after the point when the decimal exponent
 * is in [-4, 16), otherwise d.ddde±XX with at least two exponent digits;
 * `inf`, `-inf`, `nan` for every NaN, `0.0` and `-0.0`. Writes at most 31
 * bytes plus a NUL to `out` and returns the length. `v` holds the value
 * exactly (every f16, bf16 and f32 is a double). */
int bhop_format_float(char *out, double v, bhop_float_kind kind);

/* A complex number for kprint (std.md 5): `re+imi` or `re-imi`, each part in
 * the float form of `kind`, with `-` when the imaginary part has its sign
 * bit set (negative zero included) and `+nan` for a NaN imaginary part. */
void bhop_kbuf_complex(bhop_kbuf *b, double re, double im, bhop_float_kind kind);

/* ---- f16 and bf16 ------------------------------------------------------------
 * Conversions to double are exact. Conversions to f16 and bf16 round once,
 * to nearest with ties to even, overflowing to infinity; a NaN stays a NaN
 * with its sign. Converting from an integer type: f16's range is so small
 * that (double)x is exact or overflows anyway, so bhop_f64_to_f16((double)x)
 * is correct for every integer; for bf16 use bhop_u64_to_bf16 and friends,
 * because rounding a 64- or 128-bit integer to double first could round
 * twice. Comparisons: compare the doubles. */
static inline uint64_t bhop__f64_bits(double d)
{
    uint64_t u;
    memcpy(&u, &d, sizeof u);
    return u;
}

static inline double bhop__bits_f64(uint64_t u)
{
    double d;
    memcpy(&d, &u, sizeof d);
    return d;
}

/* Rounds a double to a binary format with `mbits` stored significand bits and
 * `ebits` exponent bits, returning its encoding (at most 32 bits wide). */
static inline uint32_t bhop__f64_to_small(double d, int mbits, int ebits)
{
    uint64_t u = bhop__f64_bits(d);
    uint32_t sign = (uint32_t)(u >> 63) << (mbits + ebits);
    uint32_t emax_field = (1u << ebits) - 1;
    int e64 = (int)((u >> 52) & 0x7FF);
    uint64_t m64 = u & ((UINT64_C(1) << 52) - 1);
    if (e64 == 0x7FF) {
        if (m64)   /* NaN: quiet, keep the top payload bits */
            return sign | emax_field << mbits | 1u << (mbits - 1) |
                   (uint32_t)(m64 >> (52 - mbits));
        return sign | emax_field << mbits;
    }
    if (e64 == 0)  /* zero or a double subnormal: far below half the smallest subnormal */
        return sign;
    int bias = (1 << (ebits - 1)) - 1;
    int emin = 1 - bias;
    int e = e64 - 1023;            /* d = 1.m64 * 2^e */
    if (e > bias)
        return sign | emax_field << mbits;
    uint64_t m = m64 | UINT64_C(1) << 52;
    int q = (e < emin ? emin : e) - mbits;   /* exponent of the target's quantum */
    int shift = q - (e - 52);                /* >= 52 - mbits > 0 */
    if (shift >= 54)
        return sign;               /* below half the smallest subnormal */
    uint64_t r = m >> shift;
    uint64_t rem = m & ((UINT64_C(1) << shift) - 1);
    uint64_t half = UINT64_C(1) << (shift - 1);
    if (rem > half || (rem == half && (r & 1)))
        r++;
    uint32_t bits;
    if (e < emin)
        bits = (uint32_t)r;        /* a subnormal; r == 2^mbits encodes the smallest normal */
    else
        bits = ((uint32_t)(e + bias) << mbits) + (uint32_t)r - (1u << mbits);
    if (bits >= emax_field << mbits)
        bits = emax_field << mbits;
    return sign | bits;
}

static inline double bhop__small_to_f64(uint32_t bits, int mbits, int ebits)
{
    uint64_t sign = (uint64_t)(bits >> (mbits + ebits)) << 63;
    uint32_t ef = (bits >> mbits) & ((1u << ebits) - 1);
    uint64_t m = bits & ((1u << mbits) - 1);
    int bias = (1 << (ebits - 1)) - 1;
    if (ef == (1u << ebits) - 1)
        return bhop__bits_f64(sign | UINT64_C(0x7FF) << 52 | m << (52 - mbits) |
                             (m ? UINT64_C(1) << 51 : 0));
    if (ef == 0) {
        /* m * 2^(1 - bias - mbits), exact in a double */
        double v = (double)m;
        int i;
        for (i = 0; i < bias - 1 + mbits; i++)
            v *= 0.5;
        return sign ? -v : v;
    }
    return bhop__bits_f64(sign | (uint64_t)((int)ef - bias + 1023) << 52 | m << (52 - mbits));
}

static inline bhop_f16 bhop_f64_to_f16(double d) { return (bhop_f16){ (uint16_t)bhop__f64_to_small(d, 10, 5) }; }
static inline bhop_bf16 bhop_f64_to_bf16(double d) { return (bhop_bf16){ (uint16_t)bhop__f64_to_small(d, 7, 8) }; }
static inline double bhop_f16_to_f64(bhop_f16 h) { return bhop__small_to_f64(h.bits, 10, 5); }
static inline double bhop_bf16_to_f64(bhop_bf16 h) { return bhop__small_to_f64(h.bits, 7, 8); }
static inline float bhop_f16_to_f32(bhop_f16 h) { return (float)bhop_f16_to_f64(h); }
static inline float bhop_bf16_to_f32(bhop_bf16 h) { return (float)bhop_bf16_to_f64(h); }

/* x rounded to a float type and back to double: the rounding of one
 * operation of that type computed in double, which for + - * / of values of
 * the type is the correctly rounded result (53 >= 2p + 2). Used for
 * complex products and quotients and matrix products. */
static inline double bhop_rnd_f16(double x) { return bhop_f16_to_f64(bhop_f64_to_f16(x)); }
static inline double bhop_rnd_bf16(double x) { return bhop_bf16_to_f64(bhop_f64_to_bf16(x)); }
static inline double bhop_rnd_f32(double x) { return (double)(float)x; }
static inline double bhop_rnd_f64(double x) { return x; }

/* a * b + c of f16 or bf16 values (exact in double) rounded to odd: the
 * product is exact, TwoSum gives the sum's rounding error e, and a
 * nonzero e makes the result the value truncated toward zero with its
 * last bit set. Rounding that to the narrow type is then the one
 * rounding of std/math's fma (std.md 13.1). */
static inline double bhop_fma_odd(double a, double b, double c)
{
    double p = a * b, r = p + c;
    double bv = r - p, e = (p - (r - bv)) + (c - bv);
    if (e == 0 || r != r || r - r != 0)
        return r;
    uint64_t bits;
    __builtin_memcpy(&bits, &r, sizeof bits);
    if ((e < 0) != (r < 0))
        bits -= 1;
    bits |= 1;
    __builtin_memcpy(&r, &bits, sizeof r);
    return r;
}

/* An unsigned 128-bit integer as a double rounded to odd: exact when it fits
 * in 53 bits, else the 53 leading bits with the last one set when any bit
 * below was. Rounding that to bf16 (8 bits) is then correct. */
static inline double bhop__u128_to_f64_odd(bhop_u128 v)
{
    if (v < (bhop_u128)1 << 53)
        return (double)(uint64_t)v;
    int n = 128 - (v >> 64 ? __builtin_clzll((uint64_t)(v >> 64))
                           : 64 + __builtin_clzll((uint64_t)v));
    int s = n - 53;
    uint64_t m = (uint64_t)(v >> s);
    if (v & (((bhop_u128)1 << s) - 1))
        m |= 1;
    double d = (double)m;   /* exact: m < 2^53 */
    int i;
    for (i = 0; i < s; i++)
        d *= 2.0;
    return d;
}

static inline bhop_bf16 bhop_u128_to_bf16(bhop_u128 v) { return bhop_f64_to_bf16(bhop__u128_to_f64_odd(v)); }
static inline bhop_bf16 bhop_i128_to_bf16(bhop_i128 v)
{
    if (v < 0)
        return bhop_f64_to_bf16(-bhop__u128_to_f64_odd((bhop_u128)0 - (bhop_u128)v));
    return bhop_u128_to_bf16((bhop_u128)v);
}
static inline bhop_bf16 bhop_u64_to_bf16(uint64_t v) { return bhop_u128_to_bf16(v); }
static inline bhop_bf16 bhop_i64_to_bf16(int64_t v) { return bhop_i128_to_bf16(v); }

/* Structured disjoint-chunk parallel dispatch (11.6). */
typedef void (*bhop_par_fn)(void *ctx, size_t chunk_idx);
void bhop_par_for(size_t count, bhop_par_fn fn, void *ctx);
size_t bhop_available_parallelism(void);

#endif
