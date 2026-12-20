/* Shared native backend helpers for 128-bit arithmetic and conversions. */
BHOP_RT_WEAK void bhop_native_wide_arith(void *out, const void *left, const void *right,
                           uint32_t op, bool is_signed, const char *file,
                           uint32_t line, uint32_t col)
{
    bhop_u128 a, b, result;
    /* Inputs and output can be packed fields or overlap. */
    memcpy(&a, left, sizeof a);
    memcpy(&b, right, sizeof b);
    bool overflow = false;
    if (op == 'w') {
        result = a * b;
    } else if (op == '/' || op == '%') {
        if (b == 0)
            bhop_panic("division-by-zero", "division by zero", file, line, col);
        if (is_signed) {
            if (a == ((bhop_u128)1 << 127) && b == ~(bhop_u128)0)
                bhop_panic("integer-overflow", "arithmetic overflow", file, line, col);
            result = (bhop_u128)(op == '/' ? (bhop_i128)a / (bhop_i128)b : (bhop_i128)a % (bhop_i128)b);
        } else {
            result = op == '/' ? a / b : a % b;
        }
    } else if (is_signed) {
        bhop_i128 signed_result;
        switch (op) {
        case '+': overflow = __builtin_add_overflow((bhop_i128)a, (bhop_i128)b, &signed_result); break;
        case '-': overflow = __builtin_sub_overflow((bhop_i128)a, (bhop_i128)b, &signed_result); break;
        case '*': overflow = __builtin_mul_overflow((bhop_i128)a, (bhop_i128)b, &signed_result); break;
        default: abort();
        }
        result = (bhop_u128)signed_result;
    } else {
        switch (op) {
        case '+': overflow = __builtin_add_overflow(a, b, &result); break;
        case '-': overflow = __builtin_sub_overflow(a, b, &result); break;
        case '*': overflow = __builtin_mul_overflow(a, b, &result); break;
        default: abort();
        }
    }
    if (overflow)
        bhop_panic("integer-overflow", "arithmetic overflow", file, line, col);
    memcpy(out, &result, sizeof result);
}

BHOP_RT_WEAK void bhop_native_wide_from_f64(void *out, double x, bool is_signed,
                              const char *file, uint32_t line, uint32_t col)
{
    if (__builtin_isnan(x))
        bhop_panic("conversion-out-of-range", "NaN converted to an integer", file, line, col);
    double t = __builtin_trunc(x);
    bool in_range = is_signed ? (t >= -0x1p127 && t < 0x1p127)
                              : (t >= 0.0 && t < 0x1p128);
    if (!in_range)
        bhop_panic("conversion-out-of-range", "value out of range for the type", file, line, col);
    bhop_u128 result = is_signed ? (bhop_u128)(bhop_i128)t : (bhop_u128)t;
    memcpy(out, &result, sizeof result);
}

BHOP_RT_WEAK double bhop_native_wide_to_f64(const void *src, bool is_signed)
{
    bhop_u128 a;
    memcpy(&a, src, sizeof a);
    return is_signed ? (double)(bhop_i128)a : (double)a;
}

BHOP_RT_WEAK float bhop_native_wide_to_f32(const void *src, bool is_signed)
{
    bhop_u128 a;
    memcpy(&a, src, sizeof a);
    return is_signed ? (float)(bhop_i128)a : (float)a;
}

BHOP_RT_WEAK uint8_t bhop_checked_add_i128(const void *a, const void *b, void *out)
{
    bhop_i128 va, vb, vr;
    memcpy(&va, a, sizeof va);
    memcpy(&vb, b, sizeof vb);
    uint8_t ovf = __builtin_add_overflow(va, vb, &vr) ? 1u : 0u;
    memcpy(out, &vr, sizeof vr);
    return ovf;
}

BHOP_RT_WEAK uint8_t bhop_checked_add_u128(const void *a, const void *b, void *out)
{
    bhop_u128 va, vb, vr;
    memcpy(&va, a, sizeof va);
    memcpy(&vb, b, sizeof vb);
    uint8_t ovf = __builtin_add_overflow(va, vb, &vr) ? 1u : 0u;
    memcpy(out, &vr, sizeof vr);
    return ovf;
}

BHOP_RT_WEAK uint8_t bhop_checked_sub_i128(const void *a, const void *b, void *out)
{
    bhop_i128 va, vb, vr;
    memcpy(&va, a, sizeof va);
    memcpy(&vb, b, sizeof vb);
    uint8_t ovf = __builtin_sub_overflow(va, vb, &vr) ? 1u : 0u;
    memcpy(out, &vr, sizeof vr);
    return ovf;
}

BHOP_RT_WEAK uint8_t bhop_checked_sub_u128(const void *a, const void *b, void *out)
{
    bhop_u128 va, vb, vr;
    memcpy(&va, a, sizeof va);
    memcpy(&vb, b, sizeof vb);
    uint8_t ovf = __builtin_sub_overflow(va, vb, &vr) ? 1u : 0u;
    memcpy(out, &vr, sizeof vr);
    return ovf;
}

BHOP_RT_WEAK uint8_t bhop_checked_mul_i128(const void *a, const void *b, void *out)
{
    bhop_i128 va, vb, vr;
    memcpy(&va, a, sizeof va);
    memcpy(&vb, b, sizeof vb);
    uint8_t ovf = __builtin_mul_overflow(va, vb, &vr) ? 1u : 0u;
    memcpy(out, &vr, sizeof vr);
    return ovf;
}

BHOP_RT_WEAK uint8_t bhop_checked_mul_u128(const void *a, const void *b, void *out)
{
    bhop_u128 va, vb, vr;
    memcpy(&va, a, sizeof va);
    memcpy(&vb, b, sizeof vb);
    uint8_t ovf = __builtin_mul_overflow(va, vb, &vr) ? 1u : 0u;
    memcpy(out, &vr, sizeof vr);
    return ovf;
}
