/* BunnyHopper runtime subsystem: strings, formatting, buffers, and errors.
 * Included by bhop_rt.c. */

/* ---- Strings ---------------------------------------------------------------------- */

/* ---- kprint buffer ------------------------------------------------------------------ */

/* One heap allocation of the running task (testing.allocations). */
static void rt_count_alloc(void)
{
    bhop_tstate *t = bhop_ts();
    if (t)
        t->allocs++;
}

void bhop_rt_count_alloc(void)
{
    rt_count_alloc();
}

BHOP_RT_WEAK uint64_t bhop_allocations(void)
{
    bhop_tstate *t = bhop_ts();
    return t ? t->allocs : 0;
}

#include "rt_format.c"
static void rt_free_buffer_storage(void *p) { free(p); }
#include "rt_string_owner.c"
/* The boxes being destroyed by this task, innermost last: each with its
 * step glue and the step to resume at. A nested bhop_box_drop (from glue
 * that is not step glue, such as a List's) works above its caller's. */
#define rt_boxes (rt_ts()->boxes)
#define rt_nboxes (rt_ts()->nboxes)
#define rt_capboxes (rt_ts()->capboxes)

#include "rt_boxes.c"

BHOP_RT_WEAK void bhop_kbuf_flush(bhop_kbuf *b)
{
    rt_safe_point();
    pthread_mutex_lock(&out_lock);
    rt_out_flush(stdout);
    rt_out_write(stderr, b->data, b->len);
    rt_out_flush(stderr);
    pthread_mutex_unlock(&out_lock);
    if (b->data != b->small)
        free(b->data);
    bhop_kbuf_init(b);
}

/* ---- Errors ----------------------------------------------------------------------- */

#include "rt_error_report.c"

BHOP_RT_WEAK void bhop_io_print(bhop_str fmt, const bhop_dyn *args, uint64_t nargs)
{
    bhop_kbuf b;
    bhop_kbuf_init(&b);
    bhop_fmt f = { &b, { .fill = ' ', .prec = -1 } };
    bhop_fmt_print(&f, fmt, args, nargs);
    rt_safe_point();

    pthread_mutex_lock(&out_lock);
    rt_out_write(stdout, b.data, b.len);
    pthread_mutex_unlock(&out_lock);

    kbuf_free(&b);
}

/* io.flush (std.md 4.4): writes what io.print buffered. */
BHOP_RT_WEAK void bhop_io_flush(void)
{

    pthread_mutex_lock(&out_lock);
    rt_out_flush(stdout);
    pthread_mutex_unlock(&out_lock);

}

BHOP_RT_WEAK void bhop_io_eprint(bhop_str fmt, const bhop_dyn *args, uint64_t nargs)
{
    bhop_kbuf b;
    bhop_kbuf_init(&b);
    bhop_fmt f = { &b, { .fill = ' ', .prec = -1 } };
    bhop_fmt_print(&f, fmt, args, nargs);
    rt_safe_point();

    pthread_mutex_lock(&out_lock);
    rt_out_flush(stdout);
    rt_out_write(stderr, b.data, b.len);
    rt_out_flush(stderr);
    pthread_mutex_unlock(&out_lock);

    kbuf_free(&b);
}

/* ---- Buffers and strings for std's containers -------------------------------------- */

BHOP_RT_WEAK void bhop_buf_overflow(void)
{
    bhop_panic("invalid-argument", "capacity overflow: more than 2^47 bytes", "<runtime>", 0, 0);
}

/* bhop_buf_realloc, once the size is checked. */

BHOP_RT_WEAK void *bhop_buf_resize(void *p, uint64_t old, uint64_t new_, uint64_t size, uint64_t align)
{
    if (new_ == 0) {
        free(p);
        return NULL;
    }
    if (size == 0)
        size = 1;                       /* elements of size 0 still get distinct slots */
    if (new_ > old || !p)
        rt_count_alloc();
    size_t bytes = (size_t)(new_ * size);
    if (align <= _Alignof(max_align_t)) {
        void *q = rt_buf_realloc(p, (size_t)((old < new_ ? old : new_) * size), bytes);
        if (!q)
            out_of_memory("growing a buffer");
        return q;
    }
    void *q = aligned_alloc((size_t)align, (bytes + align - 1) / align * align);
    if (!q)
        out_of_memory("growing a buffer");
    if (p) {
        memcpy(q, p, (size_t)((old < new_ ? old : new_) * size));
        free(p);
    }
    return q;
}

BHOP_RT_WEAK void bhop_buf_free(void *p)
{
    if (__builtin_expect(bhop_reaping, 0))
        rt_abandon(p);
    else
        free(p);
}

BHOP_RT_WEAK void bhop_str_release_buf(bhop_strbuf *b)
{
    if (__builtin_expect(bhop_reaping, 0)) {
        rt_abandon(b);
        return;
    }
    if (atomic_fetch_sub_explicit(&b->count, 1, memory_order_release) == 1) {
        atomic_thread_fence(memory_order_acquire);
        free(b->allocation);
        free(b);
    }
}

#include "rt_error_value.c"
