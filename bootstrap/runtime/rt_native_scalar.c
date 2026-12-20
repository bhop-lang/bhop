/* Out-of-line scalar operations called by native code on all targets. */
BHOP_RT_WEAK int32_t bhop_str_cmp_fn(const bhop_str *a, const bhop_str *b) { return bhop_str_cmp(*a, *b); }

BHOP_RT_WEAK uint32_t bhop_popcnt64_fn(uint64_t x) { return bhop_ones64(x); }
BHOP_RT_WEAK uint32_t bhop_clz64_fn(uint64_t x, uint32_t b) { return bhop_clz64(x, b); }
BHOP_RT_WEAK uint32_t bhop_ctz64_fn(uint64_t x, uint32_t b) { return bhop_ctz64(x, b); }
BHOP_RT_WEAK uint64_t bhop_bswap_fn(uint64_t x, uint32_t b)
{
    if (b == 16) return __builtin_bswap16((uint16_t)x);
    if (b == 32) return __builtin_bswap32((uint32_t)x);
    if (b == 64) return __builtin_bswap64(x);
    return x;
}
