/* The build cache's content hash (hash.h). */
#include "hash.h"

#include <string.h>

static const uint64_t P1 = 0x9E3779B185EBCA87ull;
static const uint64_t P2 = 0xC2B2AE3D27D4EB4Full;
static const uint64_t P3 = 0x165667B19E3779F9ull;

static inline uint64_t rotl(uint64_t x, int r)
{
    return x << r | x >> (64 - r);
}

static inline uint64_t fmix(uint64_t k)
{
    k ^= k >> 33;
    k *= 0xFF51AFD7ED558CCDull;
    k ^= k >> 33;
    k *= 0xC4CEB9FE1A85EC53ull;
    k ^= k >> 33;
    return k;
}

static inline void word(Hasher *h, uint64_t w)
{
    h->a = rotl(h->a ^ (w * P1), 31) * P2;
    h->b = rotl(h->b + (w * P2), 27) * P1 + P3;
    h->b ^= h->a >> 29;
}

void hasher_init(Hasher *h, uint64_t seed)
{
    h->a = seed ^ P3;
    h->b = seed * P1 + P2;
    h->len = 0;
    h->nbuf = 0;
}

void hasher_bytes(Hasher *h, const void *data, size_t n)
{
    const uint8_t *p = data;
    h->len += n;
    while (n && h->nbuf) {
        h->buf[h->nbuf++] = *p++;
        n--;
        if (h->nbuf == 8) {
            uint64_t w;
            memcpy(&w, h->buf, 8);
            word(h, w);
            h->nbuf = 0;
        }
    }
    while (n >= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        word(h, w);
        p += 8;
        n -= 8;
    }
    while (n--)
        h->buf[h->nbuf++] = *p++;
}

void hasher_u32(Hasher *h, uint32_t v)
{
    hasher_bytes(h, &v, sizeof v);
}

void hasher_u64(Hasher *h, uint64_t v)
{
    hasher_bytes(h, &v, sizeof v);
}

void hasher_str(Hasher *h, const char *s, size_t n)
{
    hasher_u64(h, n);
    hasher_bytes(h, s, n);
}

void hasher_hash(Hasher *h, Hash v)
{
    hasher_u64(h, v.lo);
    hasher_u64(h, v.hi);
}

Hash hasher_done(const Hasher *src)
{
    Hasher h = *src;
    uint64_t tail = 0;
    memcpy(&tail, h.buf, h.nbuf);
    word(&h, tail ^ (uint64_t)h.nbuf << 56);
    word(&h, h.len);
    uint64_t a = fmix(h.a + h.b), b = fmix(h.b ^ rotl(h.a, 17));
    return (Hash){ a ^ fmix(b + P1), b };
}

Hash hash_of(const void *data, size_t n)
{
    Hasher h;
    hasher_init(&h, 0);
    hasher_bytes(&h, data, n);
    return hasher_done(&h);
}

void hash_hex(Hash h, char out[33])
{
    static const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        out[i] = digits[(h.hi >> (60 - 4 * i)) & 15];
        out[16 + i] = digits[(h.lo >> (60 - 4 * i)) & 15];
    }
    out[32] = 0;
}
