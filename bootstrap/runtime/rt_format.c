/* Shared formatting for the host runtimes. */
/* Resizes an ordinarily aligned buffer, preserving its first old bytes.
 * On Darwin, large in-place realloc growth can leave freed buffers of
 * the new size resident in malloc's large cache without reusing them.
 * Allocate that size directly so repeated growth reuses those buffers.
 * The 1 MiB boundary keeps small-buffer growth on realloc's fast path. */
static void *rt_buf_realloc(void *p, size_t old, size_t bytes)
{
    if (!p)
        return malloc(bytes);
#ifdef __APPLE__
    if (bytes >= 1024 * 1024 && bytes > old) {
        void *q = malloc(bytes);
        if (q && p) {
            memcpy(q, p, old);
            free(p);
        }
        return q;
    }
#else
    (void)old;
#endif
    return realloc(p, bytes);
}

BHOP_RT_WEAK void bhop_kbuf_init(bhop_kbuf *b)
{
    b->data = b->small;
    b->len = 0;
    b->cap = sizeof b->small;
}

BHOP_RT_WEAK void bhop_kbuf_bytes(bhop_kbuf *b, const char *s, size_t n)
{
    if (n > b->cap - b->len) {
        size_t cap = b->cap * 2;
        while (cap - b->len < n)
            cap *= 2;
        char *d = b->data == b->small ? malloc(cap) : rt_buf_realloc(b->data, b->len, cap);
        if (!d) {
            /* Formatting must not fail: write what there is and go on. */
            fwrite(b->data, 1, b->len, stderr);
            fwrite(s, 1, n, stderr);
            b->len = 0;
            return;
        }
        if (b->data == b->small)
            memcpy(d, b->small, b->len);
        b->data = d;
        b->cap = cap;
    }
    if (n)
        memcpy(b->data + b->len, s, n);
    b->len += n;
}

void bhop_kbuf_u128(bhop_kbuf *b, bhop_u128 v)
{
    char buf[40];
    size_t n = sizeof buf;
    do {
        buf[--n] = (char)('0' + (int)(v % 10));
        v /= 10;
    } while (v);
    bhop_kbuf_bytes(b, buf + n, sizeof buf - n);
}

void bhop_kbuf_i128(bhop_kbuf *b, bhop_i128 v)
{
    if (v < 0) {
        bhop_kbuf_bytes(b, "-", 1);
        bhop_kbuf_u128(b, (bhop_u128)0 - (bhop_u128)v);
    } else {
        bhop_kbuf_u128(b, (bhop_u128)v);
    }
}

BHOP_RT_WEAK void bhop_kbuf_u64(bhop_kbuf *b, uint64_t v)
{
    char buf[24];
    size_t n = sizeof buf;
    do {
        buf[--n] = (char)('0' + (int)(v % 10));
        v /= 10;
    } while (v);
    bhop_kbuf_bytes(b, buf + n, sizeof buf - n);
}

BHOP_RT_WEAK void bhop_kbuf_i64(bhop_kbuf *b, int64_t v)
{
    if (v < 0) {
        bhop_kbuf_bytes(b, "-", 1);
        bhop_kbuf_u64(b, (uint64_t)0 - (uint64_t)v);
    } else {
        bhop_kbuf_u64(b, (uint64_t)v);
    }
}

BHOP_RT_WEAK void bhop_kbuf_bool(bhop_kbuf *b, bool v)
{
    if (v)
        bhop_kbuf_bytes(b, "true", 4);
    else
        bhop_kbuf_bytes(b, "false", 5);
}

static size_t encode_code_point(char *u, uint32_t v)
{
    size_t n;
    if (v < 0x80) {
        u[0] = (char)v;
        n = 1;
    } else if (v < 0x800) {
        u[0] = (char)(0xC0 | v >> 6);
        u[1] = (char)(0x80 | (v & 0x3F));
        n = 2;
    } else if (v < 0x10000) {
        u[0] = (char)(0xE0 | v >> 12);
        u[1] = (char)(0x80 | ((v >> 6) & 0x3F));
        u[2] = (char)(0x80 | (v & 0x3F));
        n = 3;
    } else {
        u[0] = (char)(0xF0 | v >> 18);
        u[1] = (char)(0x80 | ((v >> 12) & 0x3F));
        u[2] = (char)(0x80 | ((v >> 6) & 0x3F));
        u[3] = (char)(0x80 | (v & 0x3F));
        n = 4;
    }
    return n;
}

BHOP_RT_WEAK void bhop_kbuf_char(bhop_kbuf *b, uint32_t v)
{
    char u[4];
    size_t n = encode_code_point(u, v);
    bhop_kbuf_bytes(b, u, n);
}

BHOP_RT_WEAK void bhop_kbuf_str(bhop_kbuf *b, bhop_str s) { bhop_kbuf_bytes(b, (const char *)s.ptr, (size_t)s.len); }

static void kbuf_float(bhop_kbuf *b, double v, bhop_float_kind kind)
{
    char buf[40];
    int n = bhop_format_float(buf, v, kind);
    bhop_kbuf_bytes(b, buf, (size_t)n);
}

BHOP_RT_WEAK void bhop_kbuf_f16(bhop_kbuf *b, bhop_f16 v) { kbuf_float(b, bhop_f16_to_f64(v), BHOP_F16); }
BHOP_RT_WEAK void bhop_kbuf_bf16(bhop_kbuf *b, bhop_bf16 v) { kbuf_float(b, bhop_bf16_to_f64(v), BHOP_BF16); }
BHOP_RT_WEAK double bhop_rt_f16_to_f64(uint16_t bits) { return bhop_f16_to_f64((bhop_f16){ bits }); }
BHOP_RT_WEAK double bhop_rt_bf16_to_f64(uint16_t bits) { return bhop_bf16_to_f64((bhop_bf16){ bits }); }
BHOP_RT_WEAK uint16_t bhop_rt_f64_to_f16(double d) { return bhop_f64_to_f16(d).bits; }
BHOP_RT_WEAK uint16_t bhop_rt_f64_to_bf16(double d) { return bhop_f64_to_bf16(d).bits; }
BHOP_RT_WEAK double bhop_rt_fma_odd(double a, double b, double c) { return bhop_fma_odd(a, b, c); }
BHOP_RT_WEAK void bhop_kbuf_f32(bhop_kbuf *b, float v) { kbuf_float(b, v, BHOP_F32); }
BHOP_RT_WEAK void bhop_kbuf_f64(bhop_kbuf *b, double v) { kbuf_float(b, v, BHOP_F64); }

BHOP_RT_WEAK void bhop_kbuf_complex(bhop_kbuf *b, double re, double im, bhop_float_kind kind)
{
    kbuf_float(b, re, kind);
    if (isnan(im)) {
        bhop_kbuf_bytes(b, "+nani", 5);
        return;
    }
    if (!signbit(im))
        bhop_kbuf_bytes(b, "+", 1);
    kbuf_float(b, im, kind);
    bhop_kbuf_bytes(b, "i", 1);
}

/* ---- Shortest round-trip float formatting ---------------------------------------
 *
 * For p = 1, 2, ... significant digits, the candidate is the p-digit decimal
 * nearest the value (printf's %.*e rounds the exact binary value correctly),
 * or, when that one does not read back, its neighbour on the other side of
 * the value (at a power of two the interval that reads back is lopsided).
 * The first p with a candidate that reads back gives the shortest form, and
 * the candidate is the nearest one of that length. */

/* A positive decimal as its significant digits (no leading zero) and the
 * decimal exponent of the first one. */
typedef struct Dec {
    char d[128];
    int n, exp;
} Dec;

/* Parses printf's "d.ddde±X". */
static void dec_parse(const char *s, Dec *out)
{
    int n = 0;
    for (; *s && *s != 'e'; s++)
        if (*s >= '0' && *s <= '9' && n < (int)sizeof out->d)
            out->d[n++] = *s;
    while (n > 1 && out->d[n - 1] == '0')
        n--;
    out->n = n;
    out->exp = atoi(s + 1);
}

static void dec_print(char *out, size_t size, const Dec *x)
{
    int k = 0;
    out[k++] = x->d[0];
    if (x->n > 1) {
        out[k++] = '.';
        memcpy(out + k, x->d + 1, (size_t)x->n - 1);
        k += x->n - 1;
    }
    snprintf(out + k, size - (size_t)k, "e%d", x->exp);
}

static int dec_cmp(const Dec *a, const Dec *b)
{
    if (a->exp != b->exp)
        return a->exp < b->exp ? -1 : 1;
    int n = a->n > b->n ? a->n : b->n;
    for (int i = 0; i < n; i++) {
        char x = i < a->n ? a->d[i] : '0', y = i < b->n ? b->d[i] : '0';
        if (x != y)
            return x < y ? -1 : 1;
    }
    return 0;
}

/* Compares the decimal `s` (printf %e form) with the double `b` exactly:
 * strtod rounds monotonically and `b` is a double, so only equality after
 * rounding needs the exact digits of `b`. */
static int cmp_dec_double(const char *s, const Dec *ds, double b)
{
    double d = strtod(s, NULL);
    if (d != b)
        return d < b ? -1 : 1;
    char buf[160];
    Dec db;
    snprintf(buf, sizeof buf, "%.120e", b);   /* exact for f32/f16/bf16 midpoints */
    dec_parse(buf, &db);
    return dec_cmp(ds, &db);
}

/* The format's encoding of the positive finite double `a`, which is a value of
 * the format, and the neighbours' values. */
static void small_neighbours(double a, bhop_float_kind kind, uint32_t *bits, double *below,
                             double *above)
{
    int mb = kind == BHOP_F16 ? 10 : kind == BHOP_BF16 ? 7 : 23;
    int eb = kind == BHOP_F16 ? 5 : 8;
    *bits = bhop__f64_to_small(a, mb, eb);
    *below = bhop__small_to_f64(*bits - 1, mb, eb);
    uint32_t inf = ((1u << eb) - 1) << mb;
    if (*bits + 1 == inf)   /* the largest finite value: its ulp above equals that below */
        *above = a + (a - *below);
    else
        *above = bhop__small_to_f64(*bits + 1, mb, eb);
}

static bool reads_back(const char *s, double a, bhop_float_kind kind)
{
    switch (kind) {
    case BHOP_F64:
        return strtod(s, NULL) == a;
    case BHOP_F32:
        return strtof(s, NULL) == (float)a;
    case BHOP_F16:
    case BHOP_BF16:
        break;
    }
    /* No strtof for these: compare with the rounding interval directly.
     * The midpoints are doubles, and a midpoint itself reads back only when
     * the value's last significand bit is 0 (ties to even). */
    uint32_t bits;
    double below, above;
    small_neighbours(a, kind, &bits, &below, &above);
    double lo = below + (a - below) / 2, hi = a + (above - a) / 2;
    Dec ds;
    dec_parse(s, &ds);
    int cl = cmp_dec_double(s, &ds, lo), ch = cmp_dec_double(s, &ds, hi);
    bool even = (bits & 1) == 0;
    return (cl > 0 || (cl == 0 && even)) && (ch < 0 || (ch == 0 && even));
}

/* Adds `delta` (+1 or -1) to the digits as an integer. Returns false when the
 * digit count would change: that candidate has another exponent, and a
 * shorter precision covers it. */
static bool bump(char *d, int n, int delta)
{
    for (int i = n - 1; i >= 0; i--) {
        if (delta > 0) {
            if (d[i] < '9') {
                d[i]++;
                return true;
            }
            d[i] = '0';
        } else {
            if (d[i] > '0') {
                d[i]--;
                return d[0] != '0';
            }
            d[i] = '9';
        }
    }
    return false;
}

/* The shortest digits of the positive finite `a` that read back (std.md
 * 5.1), without trailing zeros. */
static void shortest(double a, bhop_float_kind kind, Dec *out)
{
    char buf[64], cand[64];
    Dec x = { .n = 0 };
    for (int p = 1; p <= 17; p++) {
        snprintf(buf, sizeof buf, "%.*e", p - 1, a);
        Dec near;
        int len = 0;
        const char *s = buf;
        for (; *s != 'e'; s++)
            if (*s >= '0' && *s <= '9')
                near.d[len++] = *s;
        near.n = len;
        near.exp = atoi(s + 1);
        if (reads_back(buf, a, kind)) {
            x = near;
            break;
        }
        bool found = false;
        for (int delta = -1; delta <= 1 && !found; delta += 2) {
            Dec c = near;
            if (!bump(c.d, c.n, delta))
                continue;
            dec_print(cand, sizeof cand, &c);
            if (reads_back(cand, a, kind)) {
                x = c;
                found = true;
            }
        }
        if (found)
            break;
    }
    while (x.n > 1 && x.d[x.n - 1] == '0')
        x.n--;
    *out = x;
}

BHOP_RT_WEAK int bhop_format_float(char *out, double v, bhop_float_kind kind)
{
    if (isnan(v) || isinf(v) || v == 0) {
        const char *text = isnan(v) ? "nan" : isinf(v) ? (v > 0 ? "inf" : "-inf")
                                                      : (signbit(v) ? "-0.0" : "0.0");
        size_t n = strlen(text);
        memcpy(out, text, n + 1);
        return (int)n;
    }
    bool neg = v < 0;
    double a = fabs(v);
    Dec x;
    shortest(a, kind, &x);
    int nd = x.n, decpt = x.exp + 1;
    const char *digits = x.d;
    int k = 0;
    if (neg)
        out[k++] = '-';
    if (decpt > -4 && decpt <= 16) {
        if (decpt <= 0) {
            out[k++] = '0';
            out[k++] = '.';
            for (int i = 0; i < -decpt; i++)
                out[k++] = '0';
            memcpy(out + k, digits, (size_t)nd);
            k += nd;
        } else if (decpt >= nd) {
            memcpy(out + k, digits, (size_t)nd);
            k += nd;
            for (int i = nd; i < decpt; i++)
                out[k++] = '0';
            out[k++] = '.';
            out[k++] = '0';
        } else {
            memcpy(out + k, digits, (size_t)decpt);
            k += decpt;
            out[k++] = '.';
            memcpy(out + k, digits + decpt, (size_t)(nd - decpt));
            k += nd - decpt;
        }
        out[k] = 0;
        return k;
    }
    out[k++] = digits[0];
    if (nd > 1) {
        out[k++] = '.';
        memcpy(out + k, digits + 1, (size_t)nd - 1);
        k += nd - 1;
    }
    char exponent[16];
    int n = snprintf(exponent, sizeof exponent, "e%c%02d", x.exp < 0 ? '-' : '+', x.exp < 0 ? -x.exp : x.exp);
    memcpy(out + k, exponent, (size_t)n + 1);
    k += n;
    return k;
}

/* ---- Formatting (std.md 5) -------------------------------------------------------- */

static void kbuf_free(bhop_kbuf *b)
{
    if (b->data != b->small)
        free(b->data);
}

/* Decodes the scalar at s[*i] (UTF-8, assumed valid), advancing *i. */
static uint32_t utf8_next(const char *s, size_t n, size_t *i)
{
    unsigned char c0 = (unsigned char)s[*i];
    int len = c0 < 0x80 ? 1 : c0 < 0xE0 ? 2 : c0 < 0xF0 ? 3 : 4;
    uint32_t v = len == 1 ? c0 : len == 2 ? c0 & 0x1Fu : len == 3 ? c0 & 0x0Fu : c0 & 0x07u;
    size_t k = 1;
    for (; k < (size_t)len && *i + k < n; k++)
        v = v << 6 | ((unsigned char)s[*i + k] & 0x3Fu);
    *i += k;
    return v;
}

static size_t utf8_count(const char *s, size_t n)
{
    size_t count = 0;
    for (size_t i = 0; i < n; i++)
        count += ((unsigned char)s[i] & 0xC0) != 0x80;
    return count;
}

BHOP_RT_WEAK void bhop_fmt_spec_part(bhop_fmt *f, uint32_t part, uint32_t *out)
{
    const bhop_spec *sp = &f->spec;
    switch (part) {
    case 0: *out = sp->fill; break;
    case 1: *out = sp->align == '<' ? 1 : sp->align == '^' ? 2 : sp->align == '>' ? 3 : 0; break;
    case 2: *out = sp->plus; break;
    case 3: *out = sp->alt; break;
    case 4: *out = sp->zero; break;
    case 5: *out = sp->has_width ? sp->width + 1 : 0; break;
    case 6: *out = sp->prec >= 0 ? (uint32_t)sp->prec + 1 : 0; break;
    default: *out = (unsigned char)sp->type; break;
    }
}

BHOP_RT_WEAK void bhop_fmt_bytes(bhop_fmt *f, const char *s, size_t n)
{
    bhop_kbuf_bytes(f->out, s, n);
}

BHOP_RT_WEAK void bhop_fmt_write(bhop_fmt *f, bhop_str s)
{
    bhop_kbuf_bytes(f->out, (const char *)s.ptr, (size_t)s.len);
}

static void put_fill(bhop_fmt *f, uint32_t fill, size_t count)
{
    if (!count)
        return;
    bhop_kbuf one;
    bhop_kbuf_init(&one);
    bhop_kbuf_char(&one, fill);
    for (size_t i = 0; i < count; i++)
        bhop_kbuf_bytes(f->out, one.data, one.len);
    kbuf_free(&one);
}

/* Writes `sign` and `prefix`, then `body`, padded to the width of the spec:
 * with zeros between them for `0` (numbers that are finite), else with the
 * fill, aligned right for numbers and left for other values by default. */
static void pad_out(bhop_fmt *f, const char *sign, const char *prefix, const char *body, size_t len,
                    bool number, bool zero_ok)
{
    const bhop_spec *sp = &f->spec;
    size_t sl = strlen(sign), pl = strlen(prefix);
    if (!sp->width) {                   /* no padding: the common case */
        if (sl)
            bhop_kbuf_bytes(f->out, sign, sl);
        if (pl)
            bhop_kbuf_bytes(f->out, prefix, pl);
        bhop_kbuf_bytes(f->out, body, len);
        return;
    }
    size_t chars = sl + pl + utf8_count(body, len);
    size_t pad = sp->width > chars ? sp->width - chars : 0;
    if (sp->zero && number && zero_ok) {
        bhop_kbuf_bytes(f->out, sign, sl);
        bhop_kbuf_bytes(f->out, prefix, pl);
        for (size_t i = 0; i < pad; i++)
            bhop_kbuf_bytes(f->out, "0", 1);
        bhop_kbuf_bytes(f->out, body, len);
        return;
    }
    char align = sp->align ? sp->align : number ? '>' : '<';
    size_t before = align == '>' ? pad : align == '^' ? pad / 2 : 0;
    put_fill(f, sp->fill, before);
    bhop_kbuf_bytes(f->out, sign, sl);
    bhop_kbuf_bytes(f->out, prefix, pl);
    bhop_kbuf_bytes(f->out, body, len);
    put_fill(f, sp->fill, pad - before);
}

static void fmt_int(bhop_fmt *f, bool neg, bhop_u128 mag)
{
    const bhop_spec *sp = &f->spec;
    unsigned base = 10;
    const char *digits = "0123456789abcdef", *prefix = "";
    switch (sp->type) {
    case 'x': base = 16; prefix = "0x"; break;
    case 'X': base = 16; prefix = "0x"; digits = "0123456789ABCDEF"; break;
    case 'o': base = 8; prefix = "0o"; break;
    case 'b': base = 2; prefix = "0b"; break;
    default: break;
    }
    if (!sp->alt || base == 10)
        prefix = "";
    char buf[130];
    size_t n = sizeof buf;
    /* In 64 bits while the value fits, which avoids a call per digit
     * to the 128-bit division routines. */
    while (mag > UINT64_MAX) {
        buf[--n] = digits[(unsigned)(mag % base)];
        mag /= base;
    }
    uint64_t m = (uint64_t)mag;
    do {
        buf[--n] = digits[m % base];
        m /= base;
    } while (m);
    pad_out(f, neg ? "-" : sp->plus ? "+" : "", prefix, buf + n, sizeof buf - n, true, true);
}

BHOP_RT_WEAK void bhop_fmt_i128(bhop_fmt *f, bhop_i128 v)
{
    fmt_int(f, v < 0, v < 0 ? (bhop_u128)0 - (bhop_u128)v : (bhop_u128)v);
}

BHOP_RT_WEAK void bhop_fmt_u128(bhop_fmt *f, bhop_u128 v)
{
    fmt_int(f, false, v);
}

BHOP_RT_WEAK void bhop_fmt_float(bhop_fmt *f, double v, bhop_float_kind kind)
{
    const bhop_spec *sp = &f->spec;
    if (isnan(v)) {
        pad_out(f, "", "", "nan", 3, true, false);
        return;
    }
    bool neg = signbit(v) != 0;
    const char *sign = neg ? "-" : sp->plus ? "+" : "";
    double a = fabs(v);
    if (isinf(v)) {
        pad_out(f, sign, "", "inf", 3, true, false);
        return;
    }
    bhop_kbuf body;
    bhop_kbuf_init(&body);
    if (sp->prec >= 0) {
        const char *cf = sp->type == 'e' ? "%.*e" : "%.*f";
        int len = snprintf(NULL, 0, cf, (int)sp->prec, a);
        char *tmp = malloc((size_t)len + 1);
        if (tmp) {
            snprintf(tmp, (size_t)len + 1, cf, (int)sp->prec, a);
            bhop_kbuf_bytes(&body, tmp, (size_t)len);
            free(tmp);
        }
    } else if (sp->type == 'e') {
        /* The shortest digits, in scientific notation: 1.2345e+03, 0e+00. */
        char tmp[64];
        int k = 0, exp = 0;
        if (a == 0) {
            tmp[k++] = '0';
        } else {
            Dec x;
            shortest(a, kind, &x);
            tmp[k++] = x.d[0];
            if (x.n > 1) {
                tmp[k++] = '.';
                memcpy(tmp + k, x.d + 1, (size_t)x.n - 1);
                k += x.n - 1;
            }
            exp = x.exp;
        }
        k += snprintf(tmp + k, sizeof tmp - (size_t)k, "e%c%02d", exp < 0 ? '-' : '+', exp < 0 ? -exp : exp);
        bhop_kbuf_bytes(&body, tmp, (size_t)k);
    } else {
        char tmp[40];
        int k = bhop_format_float(tmp, a, kind);
        bhop_kbuf_bytes(&body, tmp, (size_t)k);
    }
    pad_out(f, sign, "", body.data, body.len, true, true);
    kbuf_free(&body);
}

BHOP_RT_WEAK void bhop_fmt_bool(bhop_fmt *f, bool v)
{
    pad_out(f, "", "", v ? "true" : "false", v ? 4 : 5, false, false);
}

/* The debug form of one scalar inside quotes `q` (std.md 5.2). */
static void quote_char(bhop_kbuf *b, uint32_t v, char q)
{
    char esc[16];
    switch (v) {
    case '\\': bhop_kbuf_bytes(b, "\\\\", 2); return;
    case '\n': bhop_kbuf_bytes(b, "\\n", 2); return;
    case '\r': bhop_kbuf_bytes(b, "\\r", 2); return;
    case '\t': bhop_kbuf_bytes(b, "\\t", 2); return;
    case 0: bhop_kbuf_bytes(b, "\\0", 2); return;
    default: break;
    }
    if (v == (uint32_t)q) {
        esc[0] = '\\';
        esc[1] = q;
        bhop_kbuf_bytes(b, esc, 2);
        return;
    }
    if (v < 0x20 || v == 0x7F || (v >= 0x80 && v < 0xA0)) {
        int n = snprintf(esc, sizeof esc, "\\u{%x}", (unsigned)v);
        bhop_kbuf_bytes(b, esc, (size_t)n);
        return;
    }
    bhop_kbuf_char(b, v);
}

BHOP_RT_WEAK void bhop_fmt_char(bhop_fmt *f, uint32_t v)
{
    bhop_kbuf body;
    bhop_kbuf_init(&body);
    if (f->spec.type == '?') {
        bhop_kbuf_bytes(&body, "'", 1);
        quote_char(&body, v, '\'');
        bhop_kbuf_bytes(&body, "'", 1);
    } else {
        bhop_kbuf_char(&body, v);
    }
    pad_out(f, "", "", body.data, body.len, false, false);
    kbuf_free(&body);
}

BHOP_RT_WEAK void bhop_fmt_str(bhop_fmt *f, bhop_str s)
{
    const char *p = (const char *)s.ptr;
    size_t n = (size_t)s.len;
    if (f->spec.type != '?') {
        if (f->spec.width == 0) {
            bhop_kbuf_bytes(f->out, p, n);
            return;
        }
        pad_out(f, "", "", p, n, false, false);
        return;
    }
    bhop_kbuf body;
    bhop_kbuf_init(&body);
    bhop_kbuf_bytes(&body, "\"", 1);
    for (size_t i = 0; i < n;)
        quote_char(&body, utf8_next(p, n, &i), '"');
    bhop_kbuf_bytes(&body, "\"", 1);
    pad_out(f, "", "", body.data, body.len, false, false);
    kbuf_free(&body);
}

/* Precision and `e` apply to each part, `+` to the real part only, and
 * width, fill, alignment and `0` to the whole value, the zeros going after
 * the real part's sign (std.md 5.2). */
BHOP_RT_WEAK void bhop_fmt_complex(bhop_fmt *f, double re, double im, bhop_float_kind kind)
{
    bhop_kbuf body;
    bhop_kbuf_init(&body);
    bhop_fmt part = { &body, f->spec };
    part.spec.width = 0;
    part.spec.zero = false;
    part.spec.align = 0;
    bhop_fmt_float(&part, re, kind);
    part.spec.plus = true;
    if (isnan(im))
        bhop_kbuf_bytes(&body, "+", 1);
    bhop_fmt_float(&part, im, kind);
    bhop_kbuf_bytes(&body, "i", 1);
    char sign[2] = { 0, 0 };
    size_t skip = 0;
    if (body.len && (body.data[0] == '-' || body.data[0] == '+')) {
        sign[0] = body.data[0];
        skip = 1;
    }
    pad_out(f, sign, "", body.data + skip, body.len - skip, true, isfinite(re) && isfinite(im));
    kbuf_free(&body);
}

BHOP_RT_WEAK void bhop_fmt_null(bhop_fmt *f, bool number)
{
    pad_out(f, "", "", "null", 4, number, false);
}

static void fmt_arg(bhop_fmt *f, const bhop_dyn *args, const bhop_karg *kargs, size_t index)
{
    if (kargs) {
        bhop_fmt_error(f, &kargs[index]);
        return;
    }
    const bhop_dyn *a = &args[index];
    ((bhop_fmt_fn)a->vt[0].fn)(a->data, f);
}

static void fmt_print_args(bhop_fmt *f, const char *s, size_t n, const bhop_dyn *args,
                           const bhop_karg *kargs, uint64_t nargs)
{
    size_t lit = 0, i = 0;
    uint64_t next = 0;
    bhop_spec saved = f->spec;
    if (n == 2 && s[0] == '{' && s[1] == '}' && nargs == 1) {
        /* "{}", the most common format: its argument alone. */
        f->spec = (bhop_spec){ .fill = ' ', .prec = -1 };
        fmt_arg(f, args, kargs, 0);
        f->spec = saved;
        return;
    }
    while (i < n) {
        char ch = s[i], after = i + 1 < n ? s[i + 1] : 0;
        bool escape = (ch == '{' && after == '{') || (ch == '}' && after == '}');
        if (!escape && ch != '{') {
            i++;
            continue;
        }
        size_t close = i + 1;
        if (!escape) {
            while (close < n && s[close] != '}' && s[close] != '{')
                close++;
            if (close >= n || s[close] != '}') {
                i++;            /* a lone `{` prints as itself */
                continue;
            }
        }
        bhop_kbuf_bytes(f->out, s + lit, i - lit);
        if (escape) {
            bhop_kbuf_bytes(f->out, &ch, 1);
            i += 2;
            lit = i;
            continue;
        }
        bhop_spec sp = { .fill = ' ', .prec = -1 };
        bool valid = close == i + 1 || (s[i + 1] == ':' && bhop_spec_parse(s + i + 2, close - i - 2, &sp));
        if (!valid) {
            bhop_kbuf_bytes(f->out, "{!invalid}", 10);
            if (next < nargs)
                next++;
        } else if (next < nargs) {
            f->spec = sp;
            fmt_arg(f, args, kargs, next++);
        } else {
            bhop_kbuf_bytes(f->out, "{!missing}", 10);
        }
        i = close + 1;
        lit = i;
    }
    bhop_kbuf_bytes(f->out, s + lit, n - lit);
    for (; next < nargs; next++) {
        bhop_kbuf_bytes(f->out, "{!extra}", 8);
        f->spec = (bhop_spec){ .fill = ' ', .prec = -1 };
        fmt_arg(f, args, kargs, next);
    }
    f->spec = saved;
}

BHOP_RT_WEAK void bhop_fmt_print(bhop_fmt *f, bhop_str fmt, const bhop_dyn *args, uint64_t nargs)
{
    fmt_print_args(f, (const char *)fmt.ptr, fmt.len, args, NULL, nargs);
}

BHOP_RT_WEAK void bhop_kprint(const char *fmt, size_t fmt_len, const bhop_karg *args, size_t nargs)
{
    bhop_kbuf b;
    bhop_kbuf_init(&b);
    bhop_fmt f = { &b, { .fill = ' ', .prec = -1 } };
    fmt_print_args(&f, fmt, fmt_len, NULL, args, nargs);
    bhop_kbuf_flush(&b);
}

BHOP_RT_WEAK void bhop_kprint_fmt(bhop_str fmt, const bhop_dyn *args, uint64_t nargs)
{
    bhop_kbuf b;
    bhop_kbuf_init(&b);
    bhop_fmt f = { &b, { .fill = ' ', .prec = -1 } };
    bhop_fmt_print(&f, fmt, args, nargs);
    bhop_kbuf_flush(&b);
}

BHOP_RT_WEAK bhop_str bhop_format_str(bhop_str fmt, const bhop_dyn *args, uint64_t nargs)
{
    bhop_kbuf b;
    bhop_kbuf_init(&b);
    bhop_fmt f = { &b, { .fill = ' ', .prec = -1 } };
    bhop_fmt_print(&f, fmt, args, nargs);
    bhop_str s = bhop_str_from_bytes((const uint8_t *)b.data, b.len);
    kbuf_free(&b);
    return s;
}

BHOP_RT_WEAK void bhop_format_append(uint8_t **buf, uint64_t *size, uint64_t *cap, bhop_str fmt, const bhop_dyn *args,
                       uint64_t nargs)
{
    /* The text is complete before the list changes: a `format` method
     * that runs meanwhile sees the list as it was. */
    bhop_kbuf b;
    bhop_kbuf_init(&b);
    bhop_fmt f = { &b, { .fill = ' ', .prec = -1 } };
    bhop_fmt_print(&f, fmt, args, nargs);
    uint64_t need = *size + b.len;
    if (need > *cap) {
        /* As List.grow: at least double, and at least 4. */
        uint64_t n = *cap * 2;
        if (n < need)
            n = need;
        if (n < 4)
            n = 4;
        *buf = bhop_buf_realloc(*buf, *cap, n, 1, 1);
        *cap = n;
    }
    if (b.len)
        memcpy(*buf + *size, b.data, b.len);
    *size = need;
    kbuf_free(&b);
}
