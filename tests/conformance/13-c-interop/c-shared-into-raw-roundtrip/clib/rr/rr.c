typedef void (*handler)(const unsigned char *ctx, int v);

void c_emit(handler h, const unsigned char *ctx, int n) {
    for (int i = 1; i <= n; i++) {
        h(ctx, i * i);
    }
}

const unsigned char *c_keep(const unsigned char *ctx) { return ctx; }
