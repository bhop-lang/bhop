/* Shared storage for owned UTF-8 strings. */
_Noreturn static void out_of_memory(const char *what)
{
    /* Spec 5.10 makes allocation failure a panic, but no panic slug for
     * it is registered yet, so the runtime reports it and aborts. */
    fflush(stdout);
    fprintf(stderr, "bhop runtime: out of memory %s\n", what);
    abort();
}

/* Runtime strings share an atomic owner (spec 7.8). Copied strings keep
 * their bytes inline after it; adopted byte buffers keep their allocation
 * separately. Literals have no owner and are never counted. */
struct bhop_strbuf {
    _Atomic uint64_t count;
    uint8_t *allocation;                /* null for inline bytes */
};

BHOP_RT_WEAK bhop_str bhop_str_from_bytes(const uint8_t *p, uint64_t n)
{
    if (n == 0)
        return (bhop_str){ (const uint8_t *)"", 0, 0 };
    rt_count_alloc();
    bhop_strbuf *buf = malloc(sizeof(bhop_strbuf) + (size_t)n);
    if (!buf)
        out_of_memory("making a string");
    atomic_init(&buf->count, 1);
    buf->allocation = NULL;
    uint8_t *copy = (uint8_t *)(buf + 1);
    memcpy(copy, p, (size_t)n);
    return (bhop_str){ copy, n, buf };
}

bhop_str bhop_str_concat(const bhop_str *parts, uint64_t count)
{
    uint64_t total = 0;
    uint64_t non_empty = 0;
    uint64_t single_idx = 0;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t len = parts[i].len;
        if (len == 0)
            continue;
        if (len > UINT64_MAX - total)
            out_of_memory("concatenating strings");
        total += len;
        non_empty++;
        single_idx = i;
    }
    if (total == 0)
        return (bhop_str){ (const uint8_t *)"", 0, 0 };
    if (non_empty == 1) {
        bhop_str r = parts[single_idx];
        bhop_str_retain(&r);
        return r;
    }
    if ((size_t)total > SIZE_MAX - sizeof(bhop_strbuf))
        out_of_memory("concatenating strings");
    rt_count_alloc();
    bhop_strbuf *buf = malloc(sizeof(bhop_strbuf) + (size_t)total);
    if (!buf)
        out_of_memory("concatenating strings");
    atomic_init(&buf->count, 1);
    buf->allocation = NULL;
    uint8_t *copy = (uint8_t *)(buf + 1);
    size_t off = 0;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t len = parts[i].len;
        if (len > 0) {
            memcpy(copy + off, parts[i].ptr, (size_t)len);
            off += (size_t)len;
        }
    }
    return (bhop_str){ copy, total, buf };
}

/* The caller owns the list and has established UTF-8 validity. Detach its
 * fields only after the string owner is ready, so the list's normal drop
 * remains correct. Empty lists release even reserved storage immediately. */
BHOP_RT_WEAK bhop_str bhop_str_take_bytes(uint8_t **bytes, uint64_t *len, uint64_t *cap)
{
    bhop_str result;
    if (*len == 0) {
        rt_free_buffer_storage(*bytes);
        result = (bhop_str){ (const uint8_t *)"", 0, NULL };
    } else {
        rt_count_alloc();
        bhop_strbuf *owner = malloc(sizeof(bhop_strbuf));
        if (!owner)
            out_of_memory("taking a byte buffer as a string");
        atomic_init(&owner->count, 1);
        owner->allocation = *bytes;
        result = (bhop_str){ *bytes, *len, owner };
    }
    *bytes = NULL;
    *len = 0;
    *cap = 0;
    return result;
}

BHOP_RT_WEAK void bhop_str_retain_buf(bhop_strbuf *b)
{
    atomic_fetch_add_explicit(&b->count, 1, memory_order_relaxed);
}

BHOP_RT_WEAK uint64_t bhop_scalar_offset(bhop_str s, uint64_t i, const char *file, uint32_t line, uint32_t col)
{
    if ((int64_t)i < 0)
        bhop_panic("index-out-of-bounds", "negative scalar offset", file, line, col);
    size_t off = 0;
    while (i && off < s.len) {
        utf8_next((const char *)s.ptr, s.len, &off);
        i--;
    }
    if (i) bhop_panic("index-out-of-bounds", "scalar offset past the end", file, line, col);
    return off;
}

BHOP_RT_WEAK uint32_t bhop_scalar_at(bhop_str s, uint64_t i, const char *file, uint32_t line, uint32_t col)
{
    size_t off = bhop_scalar_offset(s, i, file, line, col);
    if (off == s.len) bhop_panic("index-out-of-bounds", "scalar index at the end", file, line, col);
    return utf8_next((const char *)s.ptr, s.len, &off);
}

BHOP_RT_WEAK bhop_str bhop_str_part(bhop_str s, const uint8_t *p, uint64_t n, const char *file, uint32_t line, uint32_t col)
{
    uint64_t a = (uint64_t)(p - s.ptr), b = a + n;
    if ((a < s.len && (s.ptr[a] & 0xC0) == 0x80) || (b < s.len && (s.ptr[b] & 0xC0) == 0x80))
        bhop_panic("not-char-boundary", "a string is sliced inside a UTF-8 sequence", file, line, col);
    bhop_str r = { p, n, s.buf };
    bhop_str_retain(&r);
    return r;
}

BHOP_RT_WEAK void bhop_buf_move(void *p, uint64_t from, uint64_t to, uint64_t n, uint64_t size)
{
    if (n && size)
        memmove((char *)p + to * size, (char *)p + from * size, (size_t)(n * size));
}

#undef bhop_buf_copy
BHOP_RT_WEAK void bhop_buf_copy(void *p, uint64_t at, const void *src, uint64_t n, uint64_t size)
{
    if (n && size)
        memcpy((char *)p + at * size, src, (size_t)(n * size));
}
