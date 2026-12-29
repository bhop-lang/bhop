inline void unpack_q4(device const uchar *src, ulong n, device int *dst, ulong m, ulong i, int zero) {
    if (i >= n || i >= m / 2) return;
    uchar v = src[i];
    dst[2*i] = (v & 15) - zero;
    dst[2*i+1] = (v >> 4) - zero;
}
