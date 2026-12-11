#include <stddef.h>

typedef struct Rec {
    char tag;
    double val;
    short s;
    int arr[3];
} Rec;

typedef struct __attribute__((packed)) Pk {
    char a;
    int b;
    short c;
} Pk;

typedef struct __attribute__((aligned(16))) Al {
    char c;
} Al;

typedef struct Link {
    int v;
    struct Link *next;
    int (*cb)(int);
    const char *name;
} Link;

size_t rec_size(void) { return sizeof(Rec); }
size_t rec_align(void) { return _Alignof(Rec); }
size_t rec_off_val(void) { return offsetof(Rec, val); }
size_t rec_off_s(void) { return offsetof(Rec, s); }
size_t rec_off_arr(void) { return offsetof(Rec, arr); }
size_t pk_size(void) { return sizeof(Pk); }
size_t pk_align(void) { return _Alignof(Pk); }
size_t al_size(void) { return sizeof(Al); }
size_t al_align(void) { return _Alignof(Al); }
size_t link_size(void) { return sizeof(Link); }
size_t link_off_cb(void) { return offsetof(Link, cb); }
size_t link_off_name(void) { return offsetof(Link, name); }
