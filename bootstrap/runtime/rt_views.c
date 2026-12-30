BHOP_RT_WEAK _Noreturn void bhop_panic_index(uint64_t index, uint64_t len, const char *file,
                               uint32_t line, uint32_t col)
{
    char msg[96];
    snprintf(msg, sizeof msg, "index %lld is out of bounds for length %lld",
                     (long long)(int64_t)index, (long long)(int64_t)len);
    bhop_panic("index-out-of-bounds", msg, file, line, col);
}

BHOP_RT_WEAK _Noreturn void bhop_panic_slice(uint64_t start, uint64_t end, uint64_t len,
                               const char *file, uint32_t line, uint32_t col)
{
    char msg[96];
    int64_t s = (int64_t)start, e = (int64_t)end, l = (int64_t)len;
    if (s < 0)
        snprintf(msg, sizeof msg, "slice start %lld is out of bounds for length %lld",
                     (long long)s, (long long)l);
    else if (s > e)
        snprintf(msg, sizeof msg, "slice start %lld is after its end %lld",
                     (long long)s, (long long)e);
    else
        snprintf(msg, sizeof msg, "slice end %lld is out of bounds for length %lld",
                     (long long)e, (long long)l);
    bhop_panic("index-out-of-bounds", msg, file, line, col);
}

/* ---- N-dimensional views ------------------------------------------------------ */

/* a * b, or UINT64_MAX when it does not fit. */
static uint64_t mul_sat(uint64_t a, uint64_t b)
{
    uint64_t r;
    return __builtin_mul_overflow(a, b, &r) ? UINT64_MAX : r;
}

_Noreturn static void view_panic(const char *kind, const char *msg, const char *file, uint32_t line,
                                 uint32_t col)
{
    bhop_panic(kind, msg, file, line, col);
}

BHOP_RT_WEAK void bhop_view_reshape(uint64_t *ext, uint64_t *str, uint64_t rank, const uint64_t *extents,
                      uint64_t len, bool col_major, const char *file, uint32_t line, uint32_t col)
{
    /* The exact product: once it passes len (or overflows), it cannot
     * come back unless an extent is 0. */
    bool zero = false, over = false;
    uint64_t prod = 1;
    for (uint64_t d = 0; d < rank; d++) {
        if ((int64_t)extents[d] < 0)
            view_panic("invalid-argument", "view extent cannot be negative", file, line, col);
        if (extents[d] == 0)
            zero = true;
        else if (__builtin_mul_overflow(prod, extents[d], &prod))
            over = true;
    }
    uint64_t exact = zero ? 0 : prod;
    if ((!zero && over) || exact != len) {
        char msg[128];
        if (!zero && over)
            snprintf(msg, sizeof msg, "the extents of the view overflow, and the slice has length %llu",
                     (unsigned long long)len);
        else
            snprintf(msg, sizeof msg, "the extents of the view hold %llu elements, but the slice has %llu",
                     (unsigned long long)exact, (unsigned long long)len);
        view_panic("invalid-argument", msg, file, line, col);
    }
    uint64_t s = 1;
    for (uint64_t i = 0; i < rank; i++) {
        uint64_t d = col_major ? i : rank - 1 - i;
        ext[d] = extents[d];
        str[d] = s;
        s *= extents[d];        /* wraps only when an extent is 0 */
    }
}

BHOP_RT_WEAK void bhop_view_strided(uint64_t *ext, uint64_t *str, uint64_t rank, const uint64_t *extents,
                      const uint64_t *strides, uint64_t len, bool mut, const char *file,
                      uint32_t line, uint32_t col)
{
    bool empty = false;
    for (uint64_t d = 0; d < rank; d++) {
        if ((int64_t)extents[d] < 0 || (int64_t)strides[d] < 0)
            view_panic("invalid-argument", "view extent or stride cannot be negative", file, line, col);
        ext[d] = extents[d];
        str[d] = strides[d];
        empty |= extents[d] == 0;
    }
    if (empty)
        return;
    /* The last element's position: detect overflow while summing products
     * below 2^128, for any rank. */
    unsigned __int128 last = 0;
    bool past = false;
    for (uint64_t d = 0; d < rank; d++) {
        unsigned __int128 p = (unsigned __int128)(extents[d] - 1) * strides[d];
        if (last + p < last)
            past = true;
        last += p;
    }
    if (past || last >= len) {
        char msg[128];
        if (past || last >> 64)
            snprintf(msg, sizeof msg, "the view reaches past the end of a slice of length %llu",
                     (unsigned long long)len);
        else
            snprintf(msg, sizeof msg, "the view reaches element %llu of a slice of length %llu",
                     (unsigned long long)last, (unsigned long long)len);
        view_panic("index-out-of-bounds", msg, file, line, col);
    }
    if (!mut)
        return;
    /* Each nontrivial dimension must step over every dimension with a
     * smaller stride. Equal strides overlap. This is the sorted-stride
     * rule without a rank-limited scratch array or a heap allocation. */
    for (uint64_t d = 0; d < rank; d++) {
        if (extents[d] <= 1)
            continue;
        uint64_t need = 1;
        for (uint64_t j = 0; j < rank; j++) {
            if (j == d || extents[j] <= 1 || strides[j] > strides[d])
                continue;
            uint64_t previous = mul_sat(strides[j], extents[j]);
            if (strides[j] == strides[d] || previous > need)
                need = previous;
            if (strides[j] == strides[d])
                view_panic("invalid-argument", "a mutable view reaches one element by two indices", file, line, col);
        }
        if (strides[d] < need)
            view_panic("invalid-argument", "a mutable view reaches one element by two indices", file, line, col);
    }
}

BHOP_RT_WEAK uint64_t bhop_view_offset(const uint64_t *ext, const uint64_t *str, uint64_t rank, const uint64_t *idx,
                         const char *file, uint32_t line, uint32_t col)
{
    uint64_t off = 0;
    for (uint64_t d = 0; d < rank; d++) {
        if (idx[d] >= ext[d])
            bhop_panic_index(idx[d], ext[d], file, line, col);
        off += idx[d] * str[d];
    }
    return off;
}

BHOP_RT_WEAK uint64_t bhop_view_dim(const uint64_t *dims, uint64_t rank, uint64_t d, const char *file, uint32_t line,
                      uint32_t col)
{
    if (d >= rank)
        bhop_panic_index(d, rank, file, line, col);
    return dims[d];
}

BHOP_RT_WEAK bool bhop_view_contiguous(const uint64_t *ext, const uint64_t *str, uint64_t rank)
{
    uint64_t need = 1;
    for (uint64_t i = rank; i-- > 0;) {
        if (ext[i] > 1 && str[i] != need)
            return false;
        need = mul_sat(need, ext[i]);
    }
    return true;
}

BHOP_RT_WEAK uint64_t bhop_view_block(uint64_t *ext_out, uint64_t *str_out, const uint64_t *ext, const uint64_t *str,
                        uint64_t rank, const uint64_t *lo, const uint64_t *hi, const uint64_t *hi_omitted,
                        const char *file, uint32_t line, uint32_t col)
{
    uint64_t off = 0;
    bool empty = false;
    for (uint64_t d = 0; d < rank; d++) {
        uint64_t h = hi_omitted[d] ? ext[d] : hi[d];
        if (lo[d] > h || h > ext[d])
            bhop_panic_slice(lo[d], h, ext[d], file, line, col);
        off += lo[d] * str[d];
        ext_out[d] = h - lo[d];
        str_out[d] = str[d];
        empty |= ext_out[d] == 0;
    }
    /* An empty block's pointer is the view's own: its offset may lie far
     * outside the object, which C does not allow a pointer to reach. */
    return empty ? 0 : off;
}

BHOP_RT_WEAK uint64_t bhop_view_line(const uint64_t *ext, const uint64_t *str, uint64_t rank, uint64_t dim,
                       const uint64_t *lo, uint64_t hi, bool hi_omitted, uint64_t *len,
                       const char *file, uint32_t line, uint32_t col)
{
    uint64_t off = 0;
    for (uint64_t d = 0; d < rank; d++) {
        if (d == dim) {
            uint64_t h = hi_omitted ? ext[d] : hi;
            if (lo[d] > h || h > ext[d])
                bhop_panic_slice(lo[d], h, ext[d], file, line, col);
            *len = h - lo[d];
        } else if (lo[d] >= ext[d]) {
            bhop_panic_index(lo[d], ext[d], file, line, col);
        }
        off += lo[d] * str[d];
    }
    if (str[dim] != 1)
        view_panic("non-contiguous-view", "the elements of this line of the view are not adjacent", file,
                   line, col);
    return *len ? off : 0;      /* an empty line: see bhop_view_block */
}
