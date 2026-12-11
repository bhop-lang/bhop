/* Error return traces and reporting for the process entry point. */
void bhop_kbuf_arg(bhop_kbuf *b, const bhop_karg *a)
{
    switch (a->kind) {
    case BHOP_KA_I64: bhop_kbuf_i64(b, a->v.i64); return;
    case BHOP_KA_U64: bhop_kbuf_u64(b, a->v.u64); return;
    case BHOP_KA_I128: bhop_kbuf_i128(b, a->v.i128); return;
    case BHOP_KA_U128: bhop_kbuf_u128(b, a->v.u128); return;
    case BHOP_KA_BOOL: bhop_kbuf_bool(b, a->v.b); return;
    case BHOP_KA_CHAR: bhop_kbuf_char(b, a->v.c); return;
    case BHOP_KA_STR: bhop_kbuf_str(b, a->v.s); return;
    case BHOP_KA_F16: bhop_kbuf_f16(b, a->v.h); return;
    case BHOP_KA_BF16: bhop_kbuf_bf16(b, a->v.bh); return;
    case BHOP_KA_F32: bhop_kbuf_f32(b, a->v.f32); return;
    case BHOP_KA_F64: bhop_kbuf_f64(b, a->v.f64); return;
    case BHOP_KA_DYN: {
        bhop_fmt f = { b, { .fill = ' ', .prec = -1 } };
        a->v.dyn.fn(a->v.dyn.data, &f);
        return;
    }
    }
}

void bhop_kprint(const char *fmt, size_t fmt_len, const bhop_karg *args, size_t nargs)
{
    bhop_kbuf b;
    bhop_kbuf_init(&b);
    size_t next = 0, lit = 0, i = 0;
    while (i < fmt_len) {
        char ch = fmt[i], after = i + 1 < fmt_len ? fmt[i + 1] : 0;
        /* `{{` is read before `{}`, so `{{}}` is two escaped braces. */
        bool escape = (ch == '{' && after == '{') || (ch == '}' && after == '}');
        bool placeholder = ch == '{' && after == '}';
        if (!escape && !placeholder) {
            i++;
            continue;
        }
        bhop_kbuf_bytes(&b, fmt + lit, i - lit);
        if (escape)
            bhop_kbuf_bytes(&b, &ch, 1);
        else if (next < nargs)
            bhop_kbuf_arg(&b, &args[next++]);
        else
            bhop_kbuf_bytes(&b, "{!missing}", 10);
        i += 2;
        lit = i;
    }
    bhop_kbuf_bytes(&b, fmt + lit, fmt_len - lit);
    for (; next < nargs; next++) {
        bhop_kbuf_bytes(&b, "{!extra}", 8);
        bhop_kbuf_arg(&b, &args[next]);
    }
    bhop_kbuf_flush(&b);
}

typedef struct bhop_trace_entry {
    const char *file;
    uint32_t line, col;
    uint32_t id;                    /* 0: unused; else the id it was pushed as */
    uint32_t prev;                  /* the id of the location before it, or 0 */
} bhop_trace_entry;

/* The ring, shared by the tasks under its lock. */
static struct {
    bhop_trace_entry entries[BHOP_TRACE_RING];
    uint32_t last;                  /* the id of the newest entry */
} bhop_trace;

#ifdef _WIN32
static SRWLOCK trace_lock = SRWLOCK_INIT;
static void trace_enter(void) { AcquireSRWLockExclusive(&trace_lock); }
static void trace_leave(void) { ReleaseSRWLockExclusive(&trace_lock); }
#else
static pthread_mutex_t trace_lock = PTHREAD_MUTEX_INITIALIZER;
static void trace_enter(void) { pthread_mutex_lock(&trace_lock); }
static void trace_leave(void) { pthread_mutex_unlock(&trace_lock); }
#endif

uint32_t bhop_trace_push(const char *file, uint32_t line, uint32_t col, uint32_t prev)
{
    trace_enter();
    uint32_t id = ++bhop_trace.last;
    if (id == 0)
        id = ++bhop_trace.last;
    bhop_trace.entries[id % BHOP_TRACE_RING] = (bhop_trace_entry){ file, line, col, id, prev };
    trace_leave();
    return id;
}

/* The entry of location id, copied to *out; false when the ring has
 * reused its slot. */
static bool bhop_trace_get(uint32_t id, bhop_trace_entry *out)
{
    trace_enter();
    const bhop_trace_entry *t = &bhop_trace.entries[id % BHOP_TRACE_RING];
    bool ok = id && t->id == id;
    if (ok)
        *out = *t;
    trace_leave();
    return ok;
}

bool bhop_error_trace_step(uint32_t id, bhop_str *file, uint32_t *line, uint32_t *col, uint32_t *prev)
{
    bhop_trace_entry t;
    if (!bhop_trace_get(id, &t))
        return false;
    *file = bhop_str_from_bytes((const uint8_t *)t.file, strlen(t.file));
    *line = t.line;
    *col = t.col;
    *prev = t.prev < t.id ? t.prev : 0;   /* ids only grow along a trace */
    return true;
}

_Noreturn void bhop_main_error(const bhop_error *e, uint32_t trace)
{
    /* The trace is linked newest first; ids only grow along it, so it
     * cannot loop, and it is at most BHOP_TRACE_RING long. */
    bhop_trace_entry *chain = malloc(BHOP_TRACE_RING * sizeof *chain);
    uint32_t n = 0;
    bhop_trace_entry t;
    for (uint32_t id = trace; chain && n < BHOP_TRACE_RING && bhop_trace_get(id, &t); id = t.prev) {
        chain[n++] = t;
        if (t.prev >= t.id)
            break;
    }
    bhop_kbuf b;
    bhop_kbuf_init(&b);
    bhop_kbuf_bytes(&b, "error: ", 7);
    bhop_kbuf_arg(&b, e);
    bhop_kbuf_bytes(&b, "\n", 1);
    for (uint32_t i = 0; i < n && i < BHOP_TRACE_MAX; i++) {
        const bhop_trace_entry *t = &chain[n - 1 - i];
        bhop_kbuf_bytes(&b, "  at ", 5);
        bhop_kbuf_bytes(&b, t->file, strlen(t->file));
        bhop_kbuf_bytes(&b, ":", 1);
        bhop_kbuf_u64(&b, t->line);
        bhop_kbuf_bytes(&b, ":", 1);
        bhop_kbuf_u64(&b, t->col);
        bhop_kbuf_bytes(&b, "\n", 1);
    }
    free(chain);
    bhop_kbuf_flush(&b);
#ifdef _WIN32
    exit(1);
#else
    rt_report_leaks();
    bhop_exit(1);
#endif
}

_Noreturn void bhop_main_error_fmt(void *value, bhop_fmt_fn fn, uint32_t trace)
{
    bhop_error e = { .kind = BHOP_KA_DYN };
    e.v.dyn.data = value;
    e.v.dyn.fn = (void (*)(void *, void *))fn;
    bhop_main_error(&e, trace);
}
