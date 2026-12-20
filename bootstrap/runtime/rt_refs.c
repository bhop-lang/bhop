/* The offset of the value from the start of its block: room for the
 * header, rounded up to the value's alignment. */
static size_t ref_offset(const bhop_type *ti)
{
    return ti->align > sizeof(bhop_ref_hdr) ? (size_t)ti->align : sizeof(bhop_ref_hdr);
}

BHOP_RT_WEAK void *bhop_share_new(const bhop_type *ti)
{
    size_t off = ref_offset(ti);
    size_t bytes = off + (size_t)(ti->size ? ti->size : 1);
    rt_count_alloc();
    void *base = rt_object_alloc(bytes, (size_t)ti->align);
    if (!base)
        out_of_memory("allocating an object");
    char *v = (char *)base + off;
    bhop_ref_hdr *h = BHOP_REF_HDR(v);
    memset(h, 0, sizeof *h);
    h->count = 1;
    h->ti = ti;
    __atomic_fetch_add(&rt_nobjects, 1, __ATOMIC_RELAXED);
    return v;
}

static void ref_free(void *p)
{
    __atomic_fetch_sub(&rt_nobjects, 1, __ATOMIC_RELAXED);
    rt_object_free((char *)p - ref_offset(BHOP_REF_HDR(p)->ti));
}

/* `unshare(p)` (7.7): whether p is the object's last handle, so that its
 * value may be moved out. An immortal object never is. */
BHOP_RT_WEAK void bhop_unshare_last(void *p, bool *last)
{
    bhop_ref_hdr *h = BHOP_REF_HDR(p);
    *last = !(__atomic_load_n(&h->flags, __ATOMIC_RELAXED) & BHOP_RF_IMMORTAL)
            && __atomic_load_n(&h->count, __ATOMIC_ACQUIRE) == 1;
}

/* Frees the object of the last handle p, whose value was moved out. */
BHOP_RT_WEAK void bhop_unshare_free(void *p)
{
    ref_free(p);
}

static bool ref_immortal(const bhop_ref_hdr *h)
{
    return (__atomic_load_n(&h->flags, __ATOMIC_RELAXED) & BHOP_RF_IMMORTAL) != 0;
}

BHOP_RT_WEAK void bhop_ref_retain(void *p)
{
    if (!p)
        return;
    bhop_ref_hdr *h = BHOP_REF_HDR(p);
    if (!ref_immortal(h))
        __atomic_fetch_add(&h->count, 1, __ATOMIC_RELAXED);
}

/* Objects whose destruction waits for an outer one to finish (7.8):
 * those released deeper than BHOP_DROP_DEPTH nested C calls into
 * bhop_ref_release, through parts that have no `step` glue. */
enum { BHOP_DROP_DEPTH = 256 };

#define BHOP_STEP_START UINT32_C(0xfffffffe)

static void frame_push(void *p)
{
    if (bhop_frames.len == bhop_frames.cap) {
        size_t cap = bhop_frames.cap ? bhop_frames.cap * 2 : 64;
        bhop_drop_frame *q = realloc(bhop_frames.items, cap * sizeof *q);
        if (!q)
            out_of_memory("destroying objects");
        bhop_frames.items = q;
        bhop_frames.cap = cap;
    }
    bhop_frames.items[bhop_frames.len++] = (bhop_drop_frame){ p, BHOP_STEP_START };
}

/* Destroys one object whose count reached zero: its own `drop`, then its
 * parts (7.8). A `drop` that copies a handle to the object does not bring
 * it back. A field holding the last handle to another object destroys
 * that object completely before the next field, through the frames
 * rather than the C stack, when the type has `step` glue. A `drop` or a
 * part's glue may release objects itself, which nest above this
 * destruction's frames and finish before it continues. */
static void ref_destroy(void *p)
{
    size_t base = bhop_frames.len;
    frame_push(p);
    while (bhop_frames.len > base) {
        bhop_drop_frame f = bhop_frames.items[bhop_frames.len - 1];
        bhop_ref_hdr *h = BHOP_REF_HDR(f.obj);
        if (f.state == BHOP_STEP_START) {
            if (h->ti->drop)
                h->ti->drop(f.obj);
            if (!h->ti->step) {
                if (h->ti->parts)
                    h->ti->parts(f.obj);
                ref_free(f.obj);
                bhop_frames.len--;
                continue;
            }
            f.state = 0;
        }
        void *child = NULL;
        uint32_t s = h->ti->step(f.obj, f.state, &child);
        if (s == BHOP_STEP_DONE) {
            ref_free(f.obj);
            bhop_frames.len--;
            continue;
        }
        bhop_frames.items[bhop_frames.len - 1].state = s;
        if (child)
            frame_push(child);
    }
    if (base == 0 && bhop_frames.cap > 4096) {
        free(bhop_frames.items);
        bhop_frames.items = NULL;
        bhop_frames.cap = 0;
    }
}

/* The release of bhop_ref_release: true when the object at p is now to be
 * destroyed. The last release sees every write of the value made before
 * the others (acquire and release). */
static bool release_last(void *p)
{
    bhop_ref_hdr *h = BHOP_REF_HDR(p);
    if (ref_immortal(h))
        return false;
    return __atomic_fetch_sub(&h->count, 1, __ATOMIC_ACQ_REL) == 1;
}

BHOP_RT_WEAK void *bhop_ref_release_take(void *p)
{
    return p && release_last(p) ? p : NULL;
}

BHOP_RT_WEAK void bhop_ref_release(void *p)
{
#ifndef _WIN32
    /* Pure drop glue may also serve as read-only abandonment glue. */
    if (__builtin_expect(bhop_reaping, 0)) {
        bhop_ref_reap(p);
        return;
    }
#endif
    if (!p || !release_last(p))
        return;
    if (bhop_drops.depth >= BHOP_DROP_DEPTH) {
        if (bhop_drops.len == bhop_drops.cap) {
            size_t cap = bhop_drops.cap ? bhop_drops.cap * 2 : 256;
            void **q = realloc(bhop_drops.items, cap * sizeof *q);
            if (!q)
                out_of_memory("destroying objects");
            bhop_drops.items = q;
            bhop_drops.cap = cap;
        }
        bhop_drops.items[bhop_drops.len++] = p;
        return;
    }
    bhop_drops.depth++;
    ref_destroy(p);
    if (bhop_drops.depth == 1) {
        while (bhop_drops.len)
            ref_destroy(bhop_drops.items[--bhop_drops.len]);
        free(bhop_drops.items);
        bhop_drops.items = NULL;
        bhop_drops.cap = 0;
    }
    bhop_drops.depth--;
}
