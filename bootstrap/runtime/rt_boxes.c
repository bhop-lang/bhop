/* Allocation and ownership of indirect enum fields and boxed errors. */
static void *rt_object_alloc(size_t bytes, size_t align)
{
#ifdef _WIN32
    return _aligned_malloc(bytes, align < sizeof(void *) ? sizeof(void *) : align);
#else
    if (align <= _Alignof(max_align_t))
        return malloc(bytes);
    return aligned_alloc(align, (bytes + align - 1) / align * align);
#endif
}

static void rt_object_free(void *p)
{
#ifdef _WIN32
    _aligned_free(p);
#else
    free(p);
#endif
}

/* ---- Indirect enum fields (bhop_rt.h) ---- */

static void *box_alloc(uint64_t size, uint64_t align)
{
    rt_count_alloc();
    if (!size)
        size = 1;
    void *q = rt_object_alloc((size_t)size, (size_t)align);
    if (!q)
        out_of_memory("making an enum field");
    return q;
}

BHOP_RT_WEAK void *bhop_box_new(const void *v, uint64_t size, uint64_t align)
{
    void *q = box_alloc(size, align);
    memcpy(q, v, (size_t)size);
    return q;
}

BHOP_RT_WEAK void *bhop_box_ensure(void **slot, uint64_t size, uint64_t align)
{
    if (!*slot)
        *slot = box_alloc(size, align);
    return *slot;
}

BHOP_RT_WEAK void bhop_box_free(void **slot)
{
#ifndef _WIN32
    if (__builtin_expect(bhop_reaping, 0)) {
        rt_abandon(*slot);
        return;
    }
#endif
    rt_object_free(*slot);
    *slot = NULL;
}

static void box_push(void *box, bhop_bstep step)
{
    if (rt_nboxes == rt_capboxes) {
        size_t cap = rt_capboxes ? rt_capboxes * 2 : 64;
        struct box_frame *f = realloc(rt_boxes, cap * sizeof *f);
        if (!f)
            out_of_memory("destroying an enum");
        rt_boxes = f;
        rt_capboxes = cap;
    }
    rt_boxes[rt_nboxes++] = (struct box_frame){ box, step, 0 };
}

BHOP_RT_WEAK void bhop_box_drop(void **slot, bhop_bstep step)
{
    void *box = *slot;
    if (!box)
        return;
    *slot = NULL;
    size_t base = rt_nboxes;
    box_push(box, step);
    while (rt_nboxes > base) {
        struct box_frame f = rt_boxes[rt_nboxes - 1];
        void *child = NULL, *cstep = NULL;
        uint32_t next = f.step(f.box, f.s, &child, &cstep);
        if (next == BHOP_STEP_DONE) {
            rt_object_free(f.box);
            rt_nboxes--;
            continue;
        }
        rt_boxes[rt_nboxes - 1].s = next;
        box_push(child, (bhop_bstep)cstep);
    }
}


/* The heap copy an Error holds (spec 9.5): `pad` bytes, a multiple of the
 * value's alignment, that end with a header holding the value's drop glue
 * (null when it needs none) and `pad`, then the value. Spec 5.10 makes allocation failure a
 * panic, but no panic slug for it is registered, so the runtime reports it
 * and aborts. */
typedef struct error_header {
    void (*drop)(void *);
    void (*freev)(void *);          /* free glue of the value (DESIGN.md 7.6) */
    void (*retain)(void *);         /* a boxed error's retain glue (bhop_errbox_new) */
    uint64_t tid;                   /* the value's type (bhop_error_new); 0 unknown, 1 a context */
    size_t size;                    /* the value's */
    size_t pad;
    uint32_t refs;                  /* the Errors and error unions sharing the copy (atomic) */
} error_header;

/* The identity of a context layer (bhop_error_context). */
#define BHOP_TID_CONTEXT 1

BHOP_RT_WEAK bhop_error bhop_karg_dyn(const void *value, size_t size, size_t align, bhop_fmt_fn fn, void (*drop)(void *),
                       void (*freev)(void *))
{
    return bhop_error_new(value, size, align, fn, drop, freev, 0);
}

/* The block of an Error's heap copy, or of an error union's error held out
 * of line: the value's address in it. */
static void *error_block(const void *value, size_t size, size_t align, void (*drop)(void *),
                         void (*freev)(void *), void (*retain)(void *), uint64_t tid)
{
    size_t pad = _Alignof(max_align_t);
    if (align > pad)
        pad = align;
    while (pad < sizeof(error_header))
        pad *= 2;
    size_t total = (pad + (size ? size : 1) + pad - 1) / pad * pad;
    unsigned char *block = rt_object_alloc(total, pad);
    if (!block)
        out_of_memory("converting a value to Error");
    void *copy = block + pad;
    error_header *h = (error_header *)(block + pad - sizeof(error_header));
    h->drop = drop;
    h->freev = freev;
    h->retain = retain;
    h->tid = tid;
    h->size = size;
    h->pad = pad;
    h->refs = 1;
    if (size)
        memcpy(copy, value, size);
    return copy;
}

BHOP_RT_WEAK bhop_error bhop_error_new(const void *value, size_t size, size_t align, bhop_fmt_fn fn, void (*drop)(void *),
                        void (*freev)(void *), uint64_t tid)
{
    bhop_error e = { .kind = BHOP_KA_DYN };
    e.v.dyn.data = error_block(value, size, align, drop, freev, NULL, tid);
    e.v.dyn.fn = (void (*)(void *, void *))fn;
    return e;
}

/* ---- Errors held out of line (DESIGN.md 5.6) ----
 * An error union's error, when its type is large (types.c,
 * type_error_boxed), is a pointer to the value in a block laid out as an
 * Error's heap copy: immutable while shared, counted atomically like an
 * Error's, so that it crosses tasks as one does (spec 7.7, 11.2), and
 * taken over whole by a conversion to `Error`. */

static error_header *errbox_hdr(void *p)
{
    return (error_header *)((unsigned char *)p - sizeof(error_header));
}

BHOP_RT_WEAK void *bhop_errbox_new(const void *value, size_t size, size_t align, void (*drop)(void *), void (*freev)(void *),
                     void (*retain)(void *), uint64_t tid)
{
    return error_block(value, size, align, drop, freev, retain, tid);
}

BHOP_RT_WEAK void bhop_errbox_retain(void *p)
{
    if (p)
        __atomic_add_fetch(&errbox_hdr(p)->refs, 1, __ATOMIC_RELAXED);
}

BHOP_RT_WEAK void bhop_errbox_drop(void **slot)
{
    bhop_error e = { .kind = BHOP_KA_DYN };
    e.v.dyn.data = *slot;
    *slot = NULL;
    bhop_error_drop(&e);
}

BHOP_RT_WEAK void bhop_error_drop(bhop_error *e)
{
    if (e->kind == BHOP_KA_STR) {
        bhop_str_release(&e->v.s);
        e->v.s.buf = NULL;
        return;
    }
    if (e->kind != BHOP_KA_DYN || !e->v.dyn.data)
        return;
    unsigned char *copy = e->v.dyn.data;
    error_header *h = (error_header *)(copy - sizeof(error_header));
    e->v.dyn.data = NULL;
    if (__atomic_sub_fetch(&h->refs, 1, __ATOMIC_ACQ_REL) != 0)
        return;
    void *block = copy - h->pad;
    if (h->drop)
        h->drop(copy);
    rt_object_free(block);
}

BHOP_RT_WEAK void bhop_errbox_clone(void **slot)
{
    void *p = *slot;
    if (!p)
        return;
    error_header *h = errbox_hdr(p);
    void *q = error_block(p, h->size, h->pad, h->drop, h->freev, h->retain, h->tid);
    if (h->retain)
        h->retain(q);
    *slot = q;
}

BHOP_RT_WEAK void bhop_errbox_reap(void **slot)
{
    bhop_error e = { .kind = BHOP_KA_DYN };
    e.v.dyn.data = *slot;
    if (!bhop_reaping)
        *slot = NULL;
    bhop_error_reap(&e);
}

BHOP_RT_WEAK void bhop_errbox_take(void **slot)
{
    void *p = *slot;
    if (!p)
        return;
    *slot = NULL;
    error_header *h = errbox_hdr(p);
    if (__atomic_load_n(&h->refs, __ATOMIC_ACQUIRE) == 1) {
        rt_object_free((unsigned char *)p - h->pad);
        return;
    }
    /* Shared: the value moved out is a copy of its own. */
    h->retain(p);
    bhop_error e = { .kind = BHOP_KA_DYN };
    e.v.dyn.data = p;
    bhop_error_drop(&e);
}

BHOP_RT_WEAK void *bhop_errbox_unique(void **slot)
{
    void *p = *slot;
    error_header *h = errbox_hdr(p);
    if (__atomic_load_n(&h->refs, __ATOMIC_ACQUIRE) == 1)
        return p;
    void *q = error_block(p, h->size, h->pad, h->drop, h->freev, h->retain, h->tid);
    h->retain(q);
    bhop_error e = { .kind = BHOP_KA_DYN };
    e.v.dyn.data = p;
    bhop_error_drop(&e);
    *slot = q;
    return q;
}

BHOP_RT_WEAK void bhop_errbox_free(void **slot)
{
#ifndef _WIN32
    if (bhop_reaping) {
        if (*slot && errbox_hdr(*slot)->freev)
            errbox_hdr(*slot)->freev(*slot);
        rt_abandon(*slot);
        return;
    }
#endif
    void *p = *slot;
    if (!p)
        return;
    *slot = NULL;
    error_header *h = errbox_hdr(p);
    if (__atomic_sub_fetch(&h->refs, 1, __ATOMIC_ACQ_REL) != 0)
        return;
    if (h->freev)
        h->freev(p);
    rt_object_free((unsigned char *)p - h->pad);
}

BHOP_RT_WEAK bhop_error bhop_errbox_error(void *p, bhop_fmt_fn fn)
{
    bhop_error e = { .kind = BHOP_KA_DYN };
    e.v.dyn.data = p;
    e.v.dyn.fn = (void (*)(void *, void *))fn;
    return e;
}

/* bhop_error_drop without the value's `drop`s (DESIGN.md 7.6). Outside a
 * reclamation it is bhop_error_drop. */
BHOP_RT_WEAK void bhop_error_reap(bhop_error *e)
{
#ifdef _WIN32
    bhop_error_drop(e);
#else
    if (!bhop_reaping) {
        bhop_error_drop(e);
        return;
    }
    if (e->kind == BHOP_KA_STR)
        rt_abandon(e->v.s.buf);
    else if (e->kind == BHOP_KA_DYN && e->v.dyn.data) {
        error_header *h = errbox_hdr(e->v.dyn.data);
        if (h->freev)
            h->freev(e->v.dyn.data);
        rt_abandon(e->v.dyn.data);
    }
#endif
}
