/* Shared fallback for arithmetic sites without a source location. */
BHOP_RT_WEAK _Noreturn void bhop_aot_integer_overflow(void)
{
    bhop_panic("integer-overflow", "arithmetic overflow", "<aot>", 0, 0);
}

/* The AOT scalar ABI uses 64-bit registers. Narrow signed results are
   sign-extended, including after a wrapping operation. */
BHOP_RT_WEAK uint64_t bhop_aot_arithmetic(uint64_t a, uint64_t b, uint32_t mode,
                             const char *file, uint32_t line, uint32_t col)
{
    unsigned width = mode & 255;
    unsigned op = mode >> 16;
    bool is_signed = !(mode & 256);
    bool wrapping = (mode & 512) != 0;
    uint64_t mask = UINT64_MAX >> (64 - width);
    uint64_t sign = UINT64_C(1) << (width - 1);
    a &= mask;
    uint64_t bits;
    switch (op) {
    case '<': case '>':
        /* The count has its own type. Check its full register before masking. */
        if (b >= width)
            bhop_panic("shift-out-of-range", "shift amount out of range", file, line, col);
        if (op == '<') bits = a << b;
        else if (is_signed && (a & sign)) bits = ~((~a & mask) >> b);
        else bits = a >> b;
        break;
    case '&': bits = a & b; break;
    case '|': bits = a | b; break;
    case '^': bits = a ^ b; break;
    default: goto arithmetic;
    }
    bits &= mask;
    return is_signed ? (bits ^ sign) - sign : bits;

arithmetic:
    b &= mask;
    if ((op == '/' || op == '%') && !b)
        bhop_panic("division-by-zero", "division by zero", file, line, col);

    if (is_signed) {
        bhop_i128 x = (bhop_i128)(a ^ sign) - sign;
        bhop_i128 y = (bhop_i128)(b ^ sign) - sign;
        bhop_i128 result;
        switch (op) {
        case '+': result = x + y; break;
        case '-': result = x - y; break;
        case '*': result = x * y; break;
        case '/': case '%':
            if (a == sign && b == mask) goto overflow;
            result = op == '/' ? (int64_t)x / (int64_t)y : (int64_t)x % (int64_t)y;
            break;
        default: abort();
        }
        if (!wrapping && (result < -(bhop_i128)sign || result >= (bhop_i128)sign)) goto overflow;
        return (((uint64_t)result & mask) ^ sign) - sign;
    }
    bhop_u128 result;
    switch (op) {
    case '+': result = (bhop_u128)a + b; break;
    case '-': result = (bhop_u128)a - b; break;
    case '*': result = (bhop_u128)a * b; break;
    case '/': result = a / b; break;
    case '%': result = a % b; break;
    default: abort();
    }
    if (!wrapping && result > mask) goto overflow;
    return (uint64_t)result & mask;

overflow:
    bhop_panic("integer-overflow", "arithmetic overflow", file, line, col);
}

/* Scalar register conversions. Bits 0..7 carry width, bit 8 marks unsigned
   values, and bit 9 restricts the destination to Unicode scalar values. */
BHOP_RT_WEAK uint64_t bhop_aot_integer_cast(uint64_t bits, uint32_t src, uint32_t dst,
                              const char *file, uint32_t line, uint32_t col)
{
    unsigned sw = src & 255, dw = dst & 255;
    bhop_i128 value = bits & (UINT64_MAX >> (64 - sw));
    if (!(src & 256) && (bits & (UINT64_C(1) << (sw - 1))))
        value -= (bhop_i128)1 << sw;
    bhop_i128 limit = (bhop_i128)1 << (dw - !(dst & 256));
    bhop_i128 lower = (dst & 256) ? 0 : -limit;
    if (value < lower || value >= limit ||
        ((dst & 512) && (value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))))
        bhop_panic("conversion-out-of-range", "value out of range for the type", file, line, col);
    return (uint64_t)value;
}

BHOP_RT_WEAK uint64_t bhop_aot_enum_cast(uint64_t value, const uint8_t *tags, size_t count,
                           const char *file, uint32_t line, uint32_t col)
{
    for (size_t i = 0; i < count; i++) {
        uint64_t tag = 0;
        for (unsigned j = 0; j < 8; j++)
            tag |= (uint64_t)tags[8 * i + j] << (8 * j);
        if (value == tag) return value;
    }
    bhop_panic("conversion-out-of-range", "no variant has this value", file, line, col);
}

BHOP_RT_WEAK void bhop_native_slice_swap(void *data, size_t i, size_t j, size_t elem_size)
{
    if (i == j || elem_size == 0)
        return;
    uint8_t *a = (uint8_t *)data + i * elem_size;
    uint8_t *b = (uint8_t *)data + j * elem_size;
    uint8_t tmp[128];
    for (size_t offset = 0; offset < elem_size;) {
        size_t size = elem_size - offset;
        if (size > sizeof tmp) size = sizeof tmp;
        memcpy(tmp, a + offset, size);
        memcpy(a + offset, b + offset, size);
        memcpy(b + offset, tmp, size);
        offset += size;
    }
}

/* ---- Cooperative matrix tile CPU reference helpers (spec 12.5) ------------- */

BHOP_RT_WEAK void bhop_native_tile_fill(void *dst, uint32_t cnt, uint32_t esz, uint32_t bits)
{
    if (esz == 1u) {
        memset(dst, (int)(bits & 0xffu), cnt);
    } else if (esz == 2u) {
        uint16_t *p = (uint16_t *)dst;
        uint16_t v = (uint16_t)bits;
        for (uint32_t i = 0; i < cnt; i++)
            p[i] = v;
    } else {
        uint32_t *p = (uint32_t *)dst;
        for (uint32_t i = 0; i < cnt; i++)
            p[i] = bits;
    }
}

BHOP_RT_WEAK void bhop_native_tile_xfer(void *tile, void *ptr, uint64_t len, const uint64_t *params,
                          uint32_t mode_mn, const char *file, uint32_t line, uint32_t col)
{
    uint32_t rows = mode_mn & 0xffu;
    uint32_t cols = (mode_mn >> 8) & 0xffu;
    uint32_t esz = (mode_mn >> 16) & 7u; /* 1=i8, 2=f16, 4=f32/i32 */
    uint32_t kind = (mode_mn >> 19) & 7u; /* 0=load, 1=load_or, 2=load_t_or, 3=store, 4=store_bounds, 5=load_packed, 6=load_t_packed */
    uint64_t off = params[0], str = params[1], vr = params[2], vc = params[3];
    uint32_t pad = (uint32_t)params[4];
    bool packed = (kind == 5 || kind == 6);
    bool trans = (kind == 2 || kind == 6);
    uint64_t ar = (kind == 0 || kind == 3 || kind == 5) ? (uint64_t)rows
                : (kind == 6 ? (uint64_t)cols
                : (kind == 2 ? (cols < vr ? (uint64_t)cols : vr) : (rows < vr ? (uint64_t)rows : vr)));
    uint64_t ac_raw = (kind == 0 || kind == 3 || kind == 5) ? (uint64_t)cols
                    : (kind == 6 ? (uint64_t)rows
                    : (kind == 2 ? (rows < vc ? (uint64_t)rows : vc) : (cols < vc ? (uint64_t)cols : vc)));
    uint64_t ac = packed ? (ac_raw / 4u) : ac_raw;
    if (ar > 0 && ac > 0) {
        uint64_t rspan = 0, last_off = 0, last_idx = 0;
        bool ovf = __builtin_mul_overflow(ar - 1u, str, &rspan)
                || __builtin_add_overflow(rspan, ac - 1u, &last_off)
                || __builtin_add_overflow(off, last_off, &last_idx);
        if (ovf || last_idx >= len)
            bhop_panic("index-out-of-bounds", "index out of bounds", file, line, col);
    }
    for (uint32_t tr = 0; tr < rows; tr++) {
        for (uint32_t tc = 0; tc < cols; tc++) {
            uint32_t tidx = tr * cols + tc;
            if (packed) {
                uint64_t r_ax = trans ? (uint64_t)tc : (uint64_t)tr;
                uint64_t c_ax = trans ? (uint64_t)tr : (uint64_t)tc;
                uint32_t word = ((const uint32_t *)ptr)[off + r_ax * str + (c_ax >> 2)];
                ((uint8_t *)tile)[tidx] = (uint8_t)((word >> ((c_ax & 3u) * 8u)) & 0xffu);
            } else if (kind == 0 || kind == 1 || kind == 2) {
                bool inb = (kind == 0) || (kind == 2 ? (tc < vr && tr < vc) : (tr < vr && tc < vc));
                if (inb) {
                    uint64_t r_ax = kind == 2 ? (uint64_t)tc : (uint64_t)tr;
                    uint64_t c_ax = kind == 2 ? (uint64_t)tr : (uint64_t)tc;
                    uint64_t idx = off + r_ax * str + c_ax;
                    if (esz == 1u) ((uint8_t *)tile)[tidx] = ((const uint8_t *)ptr)[idx];
                    else if (esz == 2u) ((uint16_t *)tile)[tidx] = ((const uint16_t *)ptr)[idx];
                    else ((uint32_t *)tile)[tidx] = ((const uint32_t *)ptr)[idx];
                } else {
                    if (esz == 1u) ((uint8_t *)tile)[tidx] = (uint8_t)pad;
                    else if (esz == 2u) ((uint16_t *)tile)[tidx] = (uint16_t)pad;
                    else ((uint32_t *)tile)[tidx] = pad;
                }
            } else {
                bool inb = (kind == 3) || (tr < vr && tc < vc);
                if (inb) {
                    uint64_t idx = off + (uint64_t)tr * str + (uint64_t)tc;
                    if (esz == 1u) ((uint8_t *)ptr)[idx] = ((const uint8_t *)tile)[tidx];
                    else if (esz == 2u) ((uint16_t *)ptr)[idx] = ((const uint16_t *)tile)[tidx];
                    else ((uint32_t *)ptr)[idx] = ((const uint32_t *)tile)[tidx];
                }
            }
        }
    }
}

BHOP_RT_WEAK void bhop_native_tile_mma(void *dst, const void *a, const void *b, const void *acc, uint32_t mnk_half)
{
    uint32_t m = mnk_half & 0xffu;
    uint32_t n = (mnk_half >> 8) & 0xffu;
    uint32_t k = (mnk_half >> 16) & 0xffu;
    uint32_t ekind = (mnk_half >> 24) & 3u; /* 0=f32, 1=f16, 2=i8 */
    if (ekind == 2u) {
        int32_t *out = (int32_t *)dst;
        const int32_t *ac = (const int32_t *)acc;
        const int8_t *ia = (const int8_t *)a;
        const int8_t *ib = (const int8_t *)b;
        int32_t tmp[1024];
        for (uint32_t r = 0; r < m; r++) {
            for (uint32_t c = 0; c < n; c++) {
                uint32_t sum = (uint32_t)ac[r * n + c];
                for (uint32_t kk = 0; kk < k; kk++)
                    sum += (uint32_t)((int32_t)ia[r * k + kk] * (int32_t)ib[kk * n + c]);
                tmp[r * n + c] = (int32_t)sum;
            }
        }
        memcpy(out, tmp, (size_t)m * n * sizeof(int32_t));
        return;
    }
    float *out = (float *)dst;
    const float *ac = (const float *)acc;
    float tmp[1024];
    for (uint32_t r = 0; r < m; r++) {
        for (uint32_t c = 0; c < n; c++) {
            float sum = ac[r * n + c];
            for (uint32_t kk = 0; kk < k; kk++) {
                float va, vb;
                if (ekind == 1u) {
                    bhop_f16 ha = { ((const uint16_t *)a)[r * k + kk] };
                    bhop_f16 hb = { ((const uint16_t *)b)[kk * n + c] };
                    va = (float)bhop_f16_to_f64(ha);
                    vb = (float)bhop_f16_to_f64(hb);
                } else {
                    va = ((const float *)a)[r * k + kk];
                    vb = ((const float *)b)[kk * n + c];
                }
                sum += va * vb;
            }
            tmp[r * n + c] = sum;
        }
    }
    memcpy(out, tmp, (size_t)m * n * sizeof(float));
}

BHOP_RT_WEAK void bhop_native_tile_row_op(void *dst, const void *src, const void *vec, uint32_t op_mn)
{
    uint32_t rows = op_mn & 0xffu;
    uint32_t cols = (op_mn >> 8) & 0xffu;
    uint32_t kind = (op_mn >> 16) & 15u; /* 0=row_max, 1=row_sum, 2=sub_rows, 3=mul_rows, 4=exp, 5=cast_f16, 6=mul_cols, 7=add, 8=cast_f32 */
    const float *s = (const float *)src;
    if (kind == 0 || kind == 1) {
        float *o = (float *)dst;
        for (uint32_t r = 0; r < rows; r++) {
            float acc = kind == 0 ? s[r * cols] : 0.0f;
            for (uint32_t c = (kind == 0 ? 1u : 0u); c < cols; c++) {
                float v = s[r * cols + c];
                if (kind == 0) { if (v > acc) acc = v; }
                else acc += v;
            }
            o[r] = acc;
        }
    } else if (kind == 2 || kind == 3) {
        float *o = (float *)dst;
        const float *v = (const float *)vec;
        for (uint32_t r = 0; r < rows; r++)
            for (uint32_t c = 0; c < cols; c++)
                o[r * cols + c] = kind == 2 ? (s[r * cols + c] - v[r]) : (s[r * cols + c] * v[r]);
    } else if (kind == 4) {
        float *o = (float *)dst;
        for (uint32_t i = 0; i < rows * cols; i++)
            o[i] = expf(s[i]);
    } else if (kind == 5) {
        uint16_t *o = (uint16_t *)dst;
        for (uint32_t i = 0; i < rows * cols; i++)
            o[i] = bhop_f64_to_f16((double)s[i]).bits;
    } else if (kind == 6) {
        float *o = (float *)dst;
        const float *v = (const float *)vec;
        for (uint32_t r = 0; r < rows; r++)
            for (uint32_t c = 0; c < cols; c++)
                o[r * cols + c] = s[r * cols + c] * v[c];
    } else if (kind == 7) {
        float *o = (float *)dst;
        const float *v = (const float *)vec;
        for (uint32_t i = 0; i < rows * cols; i++)
            o[i] = s[i] + v[i];
    } else if (kind == 8) {
        float *o = (float *)dst;
        const int32_t *si = (const int32_t *)src;
        for (uint32_t i = 0; i < rows * cols; i++)
            o[i] = (float)si[i];
    }
}

BHOP_RT_WEAK void bhop_native_tile_scale_mask(void *dst, const void *src, uint64_t qr0, uint64_t kc0,
                                uint64_t vcols, float scalar, uint32_t op_mn)
{
    uint32_t rows = op_mn & 0xffu;
    uint32_t cols = (op_mn >> 8) & 0xffu;
    uint32_t is_mask = (op_mn >> 16) & 1u;
    const float *s = (const float *)src;
    float *o = (float *)dst;
    if (!is_mask) {
        for (uint32_t i = 0; i < rows * cols; i++)
            o[i] = s[i] * scalar;
    } else {
        for (uint32_t r = 0; r < rows; r++) {
            for (uint32_t c = 0; c < cols; c++) {
                if (kc0 + c > qr0 + r || c >= vcols)
                    o[r * cols + c] = scalar;
                else
                    o[r * cols + c] = s[r * cols + c];
            }
        }
    }
}

BHOP_RT_WEAK uint8_t bhop_checked_mul_i64(int64_t a, int64_t b, int64_t *out)
{
    return __builtin_mul_overflow(a, b, out) ? 1u : 0u;
}

BHOP_RT_WEAK uint8_t bhop_checked_mul_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    return __builtin_mul_overflow(a, b, out) ? 1u : 0u;
}
