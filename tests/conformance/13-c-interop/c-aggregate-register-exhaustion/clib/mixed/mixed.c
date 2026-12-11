#include <stdint.h>

typedef struct { double f; int64_t n; } Mixed;

Mixed mix_ints(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e,
               int64_t f, int64_t g, Mixed m, double extra) {
    return (Mixed){m.f + extra, m.n + a + b + c + d + e + f + g};
}

extern int64_t mix_seven(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, Mixed, int64_t);
int64_t call_seven(void) {
    return mix_seven(1, 2, 3, 4, 5, 6, 7, (Mixed){0.25, 50}, 6);
}

extern Mixed mix_floats(double, double, double, double, double, double,
                        double, double, Mixed, int64_t);

Mixed call_floats(void) {
    return mix_floats(1, 2, 3, 4, 5, 6, 7, 8, (Mixed){14.5, 17}, 43);
}

typedef struct { uint8_t bytes[3]; } Three;
typedef struct { _Alignas(32) Three value; } Wide;

extern Wide replace_bytes(Wide, Three);

Three pass_wide(Wide w, Three tail) {
    return replace_bytes(w, tail).value;
}
