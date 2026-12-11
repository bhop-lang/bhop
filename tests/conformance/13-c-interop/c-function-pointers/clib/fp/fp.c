typedef int (*unop)(int);

int apply_twice(unop f, int x) { return f ? f(f(x)) : -1; }
int apply_nonnull(unop f, int x) { return f(x) + 1000; }
unop pick_op(int which, unop a, unop b) { return which ? a : b; }
