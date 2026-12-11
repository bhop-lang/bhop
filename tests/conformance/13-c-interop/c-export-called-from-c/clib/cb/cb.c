int bhop_scale(int x, int k);

int c_sum_scaled(int n, int k) {
    int s = 0;
    for (int i = 1; i <= n; i++) {
        s += bhop_scale(i, k);
    }
    return s;
}
