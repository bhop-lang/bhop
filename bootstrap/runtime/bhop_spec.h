/* Format specifications (std.md 5.2): the one parser of the text after
 * `:` in a placeholder. The runtime (bhop_rt.c) formats with it, and
 * bhopc's checker (bootstrap/src/check_format.c) includes this header to
 * check literal format strings, so that the two cannot disagree. It
 * depends on the C library only. */
#ifndef BHOP_SPEC_H
#define BHOP_SPEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct bhop_spec {
    uint32_t fill;          /* a Unicode scalar; ' ' by default */
    char align;             /* 0 (the type's default), '<', '^' or '>' */
    bool plus, alt, zero;
    bool has_width;         /* a width was written (it may be 0) */
    uint32_t width;
    int32_t prec;           /* -1: none */
    char type;              /* 0, 'x', 'X', 'o', 'b', 'e' or '?' */
} bhop_spec;

static inline bool bhop_spec_is_align(uint32_t ch)
{
    return ch == '<' || ch == '^' || ch == '>';
}

/* Whether ch is one of the types x X o b e ?. */
static inline bool bhop_spec_is_type(char ch)
{
    return ch == 'x' || ch == 'X' || ch == 'o' || ch == 'b' || ch == 'e' || ch == '?';
}

/* Parses `[[fill]align][sign][#][0][width][.precision][type]`, the n bytes
 * at s (valid UTF-8). False if they are not a specification, also for `#`
 * without x X o b, `0` without a nonzero width, and a width or precision
 * above 65535 (std.md 5.2). */
static inline bool bhop_spec_parse(const char *s, size_t n, bhop_spec *out)
{
    bhop_spec sp = { .fill = ' ', .prec = -1 };
    size_t i = 0;
    if (n) {
        /* The first scalar, which is the fill when an alignment follows. */
        unsigned char c0 = (unsigned char)s[0];
        size_t len = c0 < 0x80 ? 1 : c0 < 0xE0 ? 2 : c0 < 0xF0 ? 3 : 4;
        uint32_t first = len == 1 ? c0 : len == 2 ? c0 & 0x1Fu : len == 3 ? c0 & 0x0Fu : c0 & 0x07u;
        size_t j = 1;
        for (; j < len && j < n; j++)
            first = first << 6 | ((unsigned char)s[j] & 0x3Fu);
        if (j < n && bhop_spec_is_align((unsigned char)s[j])) {
            if (first == '{' || first == '}')
                return false;
            sp.fill = first;
            sp.align = s[j];
            i = j + 1;
        } else if (bhop_spec_is_align(first)) {
            sp.align = (char)first;
            i = j;
        }
    }
    if (i < n && s[i] == '+')
        sp.plus = true, i++;
    if (i < n && s[i] == '#')
        sp.alt = true, i++;
    if (i < n && s[i] == '0')
        sp.zero = true, i++;
    while (i < n && s[i] >= '0' && s[i] <= '9') {
        sp.has_width = true;
        sp.width = sp.width * 10 + (uint32_t)(s[i++] - '0');
        if (sp.width > 65535)       /* the largest width (std.md 5.2) */
            return false;
    }
    if (i < n && s[i] == '.') {
        i++;
        if (i >= n || s[i] < '0' || s[i] > '9')
            return false;
        sp.prec = 0;
        while (i < n && s[i] >= '0' && s[i] <= '9') {
            sp.prec = sp.prec * 10 + (s[i++] - '0');
            if (sp.prec > 65535)    /* the largest precision (std.md 5.2) */
                return false;
        }
    }
    if (i < n && bhop_spec_is_type(s[i]))
        sp.type = s[i++];
    if (i != n)
        return false;
    /* `#` only with a radix type, `0` only with a width (std.md 5.2). */
    if (sp.alt && !(sp.type == 'x' || sp.type == 'X' || sp.type == 'o' || sp.type == 'b'))
        return false;
    if (sp.zero && sp.width == 0)
        return false;
    *out = sp;
    return true;
}

#endif
