BHOP_RT_WEAK void bhop_error_retain(const bhop_error *e)
{
    if (e->kind == BHOP_KA_STR)
        bhop_str_retain(&e->v.s);
    else if (e->kind == BHOP_KA_DYN && e->v.dyn.data)
        __atomic_add_fetch(&((error_header *)((unsigned char *)e->v.dyn.data - sizeof(error_header)))->refs, 1,
                           __ATOMIC_RELAXED);
}

BHOP_RT_WEAK bhop_error bhop_error_clone(const bhop_error *e)
{
    bhop_error_retain(e);
    return *e;
}

void bhop_rt_fmt_i128_ptr(bhop_fmt *f, const bhop_i128 *v) { bhop_fmt_i128(f, *v); }
void bhop_rt_fmt_u128_ptr(bhop_fmt *f, const bhop_u128 *v) { bhop_fmt_u128(f, *v); }

BHOP_RT_WEAK void bhop_fmt_error(bhop_fmt *f, const bhop_error *e)
{
    switch (e->kind) {
    case BHOP_KA_I64: bhop_fmt_i128(f, e->v.i64); return;
    case BHOP_KA_U64: bhop_fmt_u128(f, e->v.u64); return;
    case BHOP_KA_I128: bhop_fmt_i128(f, e->v.i128); return;
    case BHOP_KA_U128: bhop_fmt_u128(f, e->v.u128); return;
    case BHOP_KA_BOOL: bhop_fmt_bool(f, e->v.b); return;
    case BHOP_KA_CHAR: bhop_fmt_char(f, e->v.c); return;
    case BHOP_KA_STR: bhop_fmt_str(f, e->v.s); return;
    case BHOP_KA_F16: bhop_fmt_float(f, bhop_f16_to_f64(e->v.h), BHOP_F16); return;
    case BHOP_KA_BF16: bhop_fmt_float(f, bhop_bf16_to_f64(e->v.bh), BHOP_BF16); return;
    case BHOP_KA_F32: bhop_fmt_float(f, e->v.f32, BHOP_F32); return;
    case BHOP_KA_F64: bhop_fmt_float(f, e->v.f64, BHOP_F64); return;
    case BHOP_KA_DYN: ((bhop_fmt_fn)e->v.dyn.fn)(e->v.dyn.data, f); return;
    }
}

static error_header *error_hdr(const bhop_error *e)
{
    return e->kind == BHOP_KA_DYN && e->v.dyn.data
               ? (error_header *)((unsigned char *)e->v.dyn.data - sizeof(error_header))
               : NULL;
}

/* A context layer's value: the message, then the error it wraps. */
typedef struct error_context {
    bhop_str msg;
    bhop_error inner;
} error_context;

static void fmt_context(void *self, bhop_fmt *f)
{
    error_context *x = self;
    bhop_fmt_write(f, x->msg);
    bhop_fmt_bytes(f, ": ", 2);
    bhop_fmt_error(f, &x->inner);
}

static void drop_context(void *self)
{
    error_context *x = self;
    bhop_error_drop(&x->inner);
    bhop_str_release(&x->msg);
}

static void free_context(void *self)
{
    error_context *x = self;
#ifdef _WIN32
    bhop_error_drop(&x->inner);
#else
    bhop_error_reap(&x->inner);
#endif
    bhop_str_release(&x->msg);
}

BHOP_RT_WEAK bhop_error bhop_error_context(const bhop_error *e, bhop_str msg)
{
    error_context x = { msg, bhop_error_clone(e) };
    bhop_str_retain(&x.msg);
    bhop_error r = bhop_error_new(&x, sizeof x, _Alignof(error_context), fmt_context, drop_context, free_context,
                                BHOP_TID_CONTEXT);
    r.trace = e->trace;
    return r;
}

/* The original error under e's context layers. Each layer holds the one
 * below it, made before it, so the walk ends. */
static const bhop_error *error_original(const bhop_error *e)
{
    for (error_header *h; (h = error_hdr(e)) && h->tid == BHOP_TID_CONTEXT;)
        e = &((error_context *)e->v.dyn.data)->inner;
    return e;
}

BHOP_RT_WEAK bool bhop_error_cause(const bhop_error *e, bhop_error *out)
{
    error_header *h = error_hdr(e);
    if (!h || h->tid != BHOP_TID_CONTEXT)
        return false;
    *out = bhop_error_clone(&((error_context *)e->v.dyn.data)->inner);
    return true;
}

BHOP_RT_WEAK bool bhop_error_is(const bhop_error *e, uint64_t tid)
{
    error_header *h = error_hdr(error_original(e));
    return h && h->tid == tid;
}

BHOP_RT_WEAK void *bhop_error_downcast(const bhop_error *e, uint64_t tid)
{
    e = error_original(e);
    error_header *h = error_hdr(e);
    return h && h->tid == tid ? e->v.dyn.data : NULL;
}

/* Native code passes addresses for these aggregate arguments and results. */
BHOP_RT_WEAK void bhop_error_from_box(bhop_error *out, void *box, bhop_fmt_fn fmt, bool cancelled)
{
    *out = (bhop_error){ .kind = BHOP_KA_DYN, .cancel = cancelled };
    out->v.dyn.data = box;
    out->v.dyn.fn = (void (*)(void *, void *))fmt;
}

BHOP_RT_WEAK void bhop_error_context_into(bhop_error *out, const bhop_error *e, const bhop_str *msg)
{
    *out = bhop_error_context(e, *msg);
}

static void fmt_cancelled(void *self, bhop_fmt *f)
{
    (void)self;
    bhop_fmt_str(f, (bhop_str){ (const uint8_t *)"Cancelled", 9, NULL });
}

BHOP_RT_WEAK bhop_error bhop_error_cancelled(void)
{
    bhop_error e = bhop_karg_dyn(NULL, 0, 1, fmt_cancelled, NULL, NULL);
    e.cancel = true;
    return e;
}

/* An `Error` holding the text v prints as: a fail_fast scope's record of
 * an error that the task's result keeps too, of a type with destruction
 * (DESIGN.md 7.4). */
BHOP_RT_WEAK bhop_error bhop_error_formatted(const void *v, bhop_fmt_fn fn)
{
    bhop_kbuf b;
    bhop_kbuf_init(&b);
    bhop_fmt f = { &b, { .fill = ' ', .prec = -1 } };
    fn((void *)v, &f);
    bhop_str s = bhop_str_from_bytes((const uint8_t *)b.data, b.len);
    if (b.data != b.small)
        free(b.data);
    return bhop_karg_str(s);
}


BHOP_RT_WEAK void bhop_task_cancel_error(bhop_error *out)
{
    *out = bhop_error_cancelled();
}

/* The child still owns its result. Snapshot a value with destruction before
 * publishing the error; a universal Error already has shared ownership. */
BHOP_RT_WEAK void bhop_task_record_error(const void *value, bhop_fmt_fn fmt, size_t size, size_t align,
                           bool snapshot, uint64_t tid, uint32_t trace)
{
    if (!bhop_task_wants_error(NULL))
        return;
    bhop_error e;
    if (!fmt)
        e = bhop_error_clone(value);
    else if (snapshot)
        e = bhop_error_formatted(value, fmt);
    else
        e = bhop_error_new(value, size, align, fmt, NULL, NULL, tid);
    bhop_task_fail(NULL, &e, trace);
}
