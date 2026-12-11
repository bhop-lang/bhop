#include <stddef.h>

typedef struct Node {
    int v;
    struct Node *next;
} Node;

int list_sum(const Node *n) {
    int s = 0;
    while (n) {
        s += n->v;
        n = n->next;
    }
    return s;
}

int *pick(int *p, int which) { return which ? p : NULL; }

const char *name_of(int k) {
    return k == 1 ? "one" : k == 2 ? "two" : NULL;
}
