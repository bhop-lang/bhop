#include <stddef.h>
#include <stdint.h>

typedef union Num {
    uint32_t u;
    float f;
    unsigned char b[4];
} Num;

typedef struct Tagged {
    char kind;
    Num n;
} Tagged;

Num num_from_float(float f) {
    Num n;
    n.f = f;
    return n;
}

uint32_t num_bits(Num n) { return n.u; }
uint32_t tagged_bits(const Tagged *t) { return t->n.u; }
size_t num_size(void) { return sizeof(Num); }
size_t tagged_size(void) { return sizeof(Tagged); }
