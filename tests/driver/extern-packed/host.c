#include <stdint.h>
typedef struct { const uint8_t *ptr; uint64_t len; } Bytes;
typedef struct { int32_t *ptr; uint64_t len; } Output;
void unpack_q4(Bytes src, Output dst, uint64_t i, int32_t zero) {
    if (i >= src.len || i >= dst.len / 2) return;
    uint8_t v = src.ptr[i];
    dst.ptr[2*i] = (v & 15) - zero;
    dst.ptr[2*i+1] = (v >> 4) - zero;
}
