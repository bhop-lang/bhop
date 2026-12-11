/* A 128-bit content hash for the build cache (DESIGN.md 9.1).
 *
 * Not cryptographic: it tells inputs apart that differ by accident, not
 * inputs built to collide. Two 64-bit lanes take every 8-byte word through
 * different multiply-and-rotate steps, and the result is mixed with the
 * length and through a final avalanche, so that a change of any bit
 * changes about half of the output bits. */
#ifndef BHOPC_HASH_H
#define BHOPC_HASH_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

typedef struct Hash {
    uint64_t lo, hi;
} Hash;

typedef struct Hasher {
    uint64_t a, b;
    uint64_t len;
    uint8_t buf[8];
    uint32_t nbuf;
} Hasher;

void hasher_init(Hasher *h, uint64_t seed);
void hasher_bytes(Hasher *h, const void *data, size_t n);
void hasher_u32(Hasher *h, uint32_t v);
void hasher_u64(Hasher *h, uint64_t v);
/* A length-prefixed string, so that ("ab", "c") and ("a", "bc") differ. */
void hasher_str(Hasher *h, const char *s, size_t n);
void hasher_hash(Hasher *h, Hash v);
Hash hasher_done(const Hasher *h);

Hash hash_of(const void *data, size_t n);
static inline bool hash_eq(Hash a, Hash b) { return a.lo == b.lo && a.hi == b.hi; }
static inline bool hash_zero(Hash a) { return !a.lo && !a.hi; }
/* 32 lowercase hex digits and a NUL. */
void hash_hex(Hash h, char out[33]);

#endif
