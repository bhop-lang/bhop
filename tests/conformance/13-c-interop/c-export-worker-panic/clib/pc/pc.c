void bhop_check(int x);

int c_check_all(int n) {
    for (int i = 0; i < n; i++) {
        bhop_check(i);
    }
    return n;
}
