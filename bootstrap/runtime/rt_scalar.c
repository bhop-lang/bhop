#include <fenv.h>

BHOP_RT_WEAK double bhop_parse_decimal(const uint8_t *p, uint64_t n, bool odd)
{
    char small[128];
    char *s = n < sizeof small ? small : malloc(n + 1);
    if (!s)
        abort();
    memcpy(s, p, n);
    s[n] = 0;
    double r;
    if (!odd) {
        r = strtod(s, NULL);
    } else {
        /* glibc's strtod rounds in the current direction: the value lies
         * in [lo, hi], and is exact when they agree. */
        int mode = fegetround();
        fesetround(FE_DOWNWARD);
        double lo = strtod(s, NULL);
        fesetround(FE_UPWARD);
        double hi = strtod(s, NULL);
        fesetround(mode);
        if (isnan(lo) || lo == hi) {
            r = lo;
        } else {
            r = fabs(lo) < fabs(hi) ? lo : hi;
            uint64_t bits;
            memcpy(&bits, &r, sizeof bits);
            bits |= 1;
            memcpy(&r, &bits, sizeof r);
        }
    }
    if (s != small)
        free(s);
    return r;
}

#include "bhop_case.h"

/* The Unicode case mapping of c (std.md 3), up to three chars of 21 bits,
 * the first in the lowest bits: the multi-character mappings first, then
 * the run that may hold c (binary search). */
BHOP_RT_WEAK void bhop_case_map(uint32_t c, bool upper, uint64_t *out)
{
    const bhop_case_multi *mt = upper ? bhop_upper_multi : bhop_lower_multi;
    size_t nm = upper ? sizeof bhop_upper_multi / sizeof *mt : sizeof bhop_lower_multi / sizeof *mt;
    size_t lo = 0, hi = nm;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (mt[mid].cp < c)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo < nm && mt[lo].cp == c) {
        *out = mt[lo].to[0] | (uint64_t)mt[lo].to[1] << 21 | (uint64_t)mt[lo].to[2] << 42;
        return;
    }
    const bhop_case_run *rs = upper ? bhop_upper_runs : bhop_lower_runs;
    size_t nr = upper ? sizeof bhop_upper_runs / sizeof *rs : sizeof bhop_lower_runs / sizeof *rs;
    lo = 0, hi = nr;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (rs[mid].first <= c)
            lo = mid + 1;
        else
            hi = mid;
    }
    *out = c;
    if (lo > 0) {
        const bhop_case_run *r = &rs[lo - 1];
        if (c <= r->last && (c - r->first) % r->stride == 0)
            *out = (uint32_t)((int32_t)c + r->delta);
    }
}

/* Identity allocation is runtime metadata, not mutable application storage.
 * Relaxed ordering suffices: uniqueness publishes no accompanying payload. */
static _Atomic uint64_t next_unique_id = 1;

BHOP_RT_WEAK uint64_t bhop_unique_id(void)
{
    uint64_t id = atomic_load_explicit(&next_unique_id, memory_order_relaxed);
    for (;;) {
        if (id == UINT64_MAX)
            bhop_panic("overflow", "process identity space exhausted", "std/runtime", 0, 0);
        if (atomic_compare_exchange_weak_explicit(&next_unique_id, &id, id + 1,
                                                  memory_order_relaxed, memory_order_relaxed))
            return id;
    }
}
