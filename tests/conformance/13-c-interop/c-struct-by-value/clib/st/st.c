#include <stddef.h>

typedef struct Inner {
    short a;
    short b;
} Inner;

typedef struct Rec {
    char tag;
    double val;
    Inner inner;
    int arr[3];
} Rec;

double rec_sum(Rec r) {
    return r.tag + r.val + r.inner.a * 10 + r.inner.b * 100
        + r.arr[0] + r.arr[1] * 2 + r.arr[2] * 3;
}

Rec rec_make(int k) {
    Rec r = { (char)k, k * 0.5, { (short)(k + 1), (short)(-k) }, { k, 2 * k, 3 * k } };
    return r;
}

void rec_bump(Rec *r) {
    r->tag += 1;
    r->val *= 2;
    r->inner.b -= 5;
    r->arr[2] = 99;
}

int rec_tag_or(const Rec *r, int dflt) {
    return r ? r->tag : dflt;
}
