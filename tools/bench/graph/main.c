#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { N = 49152 };
typedef struct { unsigned *ids; size_t len, cap; } Links;
typedef struct { uint64_t value; Links outgoing, incoming; } Node;

static int contains(const Links *links, unsigned id) {
    for (size_t i = 0; i < links->len; ++i)
        if (links->ids[i] == id) return 1;
    return 0;
}

static void append(Links *links, unsigned id) {
    if (links->len == links->cap) {
        size_t cap = links->cap ? links->cap * 2 : 4;
        unsigned *ids = realloc(links->ids, cap * sizeof *ids);
        if (!ids) abort();
        links->ids = ids;
        links->cap = cap;
    }
    links->ids[links->len++] = id;
}

static void erase(Links *links, unsigned id) {
    for (size_t i = 0; i < links->len; ++i) {
        if (links->ids[i] == id) {
            links->ids[i] = links->ids[--links->len];
            return;
        }
    }
}

static void connect(Node *nodes, unsigned a, unsigned b) {
    Links *out = &nodes[a].outgoing, *in = &nodes[b].incoming;
    if (out->len <= in->len ? contains(out, b) : contains(in, a)) return;
    append(out, b);
    append(in, a);
}

static void remove_node(Node *nodes, unsigned id) {
    Node *node = &nodes[id];
    for (size_t i = 0; i < node->outgoing.len; ++i) {
        unsigned b = node->outgoing.ids[i];
        if (b != id) erase(&nodes[b].incoming, id);
    }
    for (size_t i = 0; i < node->incoming.len; ++i) {
        unsigned a = node->incoming.ids[i];
        if (a != id) erase(&nodes[a].outgoing, id);
    }
    free(node->outgoing.ids);
    free(node->incoming.ids);
    *node = (Node){0};
}

static uint64_t checksum(const Node *nodes, unsigned count) {
    uint64_t sum = 0;
    for (unsigned i = 0; i < count; ++i) {
        sum += nodes[i].value;
        for (size_t k = 0; k < nodes[i].outgoing.len; ++k)
            sum += nodes[i].value * nodes[nodes[i].outgoing.ids[k]].value;
    }
    return sum;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "hub") == 0) {
        enum { LEAVES = 8192 };
        Node *nodes = calloc(LEAVES + 1, sizeof *nodes);
        if (!nodes) return 1;
        for (unsigned i = 0; i <= LEAVES; ++i) nodes[i].value = i + 1;
        for (unsigned i = 1; i <= LEAVES; ++i) connect(nodes, 0, i);
        uint64_t built = checksum(nodes, LEAVES + 1);
        for (unsigned i = 0; i < LEAVES; ++i) remove_node(nodes, 1 + (i * 4051) % LEAVES);
        printf("%" PRIu64 " %" PRIu64 "\n", built, checksum(nodes, LEAVES + 1));
        free(nodes[0].outgoing.ids);
        free(nodes);
        return 0;
    }
    Node *nodes = calloc(N, sizeof *nodes);
    if (!nodes) return 1;
    const unsigned steps[] = {1, 17, 257};
    for (unsigned i = 0; i < N; ++i) nodes[i].value = i + 1;
    for (unsigned i = 0; i < N; ++i)
        for (unsigned s = 0; s < 3; ++s) connect(nodes, i, (i + steps[s]) % N);
    for (unsigned i = 0; i < N; i += 3) remove_node(nodes, i);
    uint64_t partial = checksum(nodes, N);
    for (unsigned i = 0; i < N; i += 3) nodes[i].value = N + i + 1;
    for (unsigned i = 0; i < N; ++i) {
        for (unsigned s = 0; s < 3; ++s) {
            unsigned j = (i + steps[s]) % N;
            if (i % 3 == 0 || j % 3 == 0) connect(nodes, i, j);
        }
    }
    printf("%" PRIu64 " %" PRIu64 "\n", partial, checksum(nodes, N));
    for (unsigned i = 0; i < N; ++i) {
        free(nodes[i].outgoing.ids);
        free(nodes[i].incoming.ids);
    }
    free(nodes);
    return 0;
}
