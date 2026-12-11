#include <stddef.h>

long sum_weighted(const int *xs, size_t n) {
    long s = 0;
    for (size_t i = 0; i < n; i++) {
        s += xs[i] * (long)(i + 1);
    }
    return s;
}

void fill_squares(int *xs, size_t n) {
    for (size_t i = 0; i < n; i++) {
        xs[i] = (int)(i * i);
    }
}

int *find_int(int *xs, size_t n, int v) {
    for (size_t i = 0; i < n; i++) {
        if (xs[i] == v) {
            return &xs[i];
        }
    }
    return NULL;
}
