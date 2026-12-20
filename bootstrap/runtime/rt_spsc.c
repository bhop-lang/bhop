/* ---- Bounded wait-free SPSC ring (std/sync) ---------------------------------------- */

typedef struct bhop_spsc {
    uint32_t refs;
    uint8_t closed;
    size_t cap;
    size_t mask;
    _Alignas(64) size_t head;
    _Alignas(64) size_t tail;
    _Alignas(64) uint32_t waiters_active;
#ifndef _WIN32
    rt_lk lk;
    bhop_wlist sendq;
    bhop_wlist recvq;
#endif
} bhop_spsc;

BHOP_RT_WEAK uintptr_t bhop_spsc_new(size_t cap)
{
    bhop_spsc *s = rt_object_alloc(sizeof *s, _Alignof(bhop_spsc));
    if (!s)
        out_of_memory("creating an SPSC pipe");
    memset(s, 0, sizeof *s);
    s->refs = 2;
    s->cap = cap ? cap : 1;
    s->mask = s->cap - 1;
    return (uintptr_t)s;
}

BHOP_RT_WEAK int64_t bhop_spsc_begin_send(uintptr_t raw)
{
    bhop_spsc *s = (bhop_spsc *)raw;
    if (__atomic_load_n(&s->closed, __ATOMIC_ACQUIRE))
        return -2;
    size_t t = __atomic_load_n(&s->tail, __ATOMIC_RELAXED);
    size_t h = __atomic_load_n(&s->head, __ATOMIC_ACQUIRE);
    if (t - h >= s->cap)
        return -1;
    return (int64_t)(t & s->mask);
}

BHOP_RT_WEAK void bhop_spsc_commit_send(uintptr_t raw)
{
    bhop_spsc *s = (bhop_spsc *)raw;
    size_t t = __atomic_load_n(&s->tail, __ATOMIC_RELAXED);
    __atomic_store_n(&s->tail, t + 1, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s->waiters_active, __ATOMIC_RELAXED) != 0) {
#ifdef _WIN32
        win_notify_waiters();
#else
        lk_lock(&s->lk);
        wl_wake(&s->recvq);
        lk_unlock(&s->lk);
#endif
    }
}

BHOP_RT_WEAK int64_t bhop_spsc_begin_recv(uintptr_t raw)
{
    bhop_spsc *s = (bhop_spsc *)raw;
    size_t h = __atomic_load_n(&s->head, __ATOMIC_RELAXED);
    size_t t = __atomic_load_n(&s->tail, __ATOMIC_ACQUIRE);
    if (h == t) {
        if (__atomic_load_n(&s->closed, __ATOMIC_ACQUIRE)) {
            t = __atomic_load_n(&s->tail, __ATOMIC_ACQUIRE);
            if (h == t)
                return -2;
        } else {
            return -1;
        }
    }
    return (int64_t)(h & s->mask);
}

BHOP_RT_WEAK void bhop_spsc_commit_recv(uintptr_t raw)
{
    bhop_spsc *s = (bhop_spsc *)raw;
    size_t h = __atomic_load_n(&s->head, __ATOMIC_RELAXED);
    __atomic_store_n(&s->head, h + 1, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s->waiters_active, __ATOMIC_RELAXED) != 0) {
#ifdef _WIN32
        win_notify_waiters();
#else
        lk_lock(&s->lk);
        wl_wake(&s->sendq);
        lk_unlock(&s->lk);
#endif
    }
}

BHOP_RT_WEAK void bhop_spsc_close(uintptr_t raw)
{
    bhop_spsc *s = (bhop_spsc *)raw;
    __atomic_store_n(&s->closed, 1, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s->waiters_active, __ATOMIC_RELAXED) != 0) {
#ifdef _WIN32
        win_notify_waiters();
#else
        lk_lock(&s->lk);
        wl_wake(&s->sendq);
        wl_wake(&s->recvq);
        lk_unlock(&s->lk);
#endif
    }
}

BHOP_RT_WEAK bool bhop_spsc_release(uintptr_t raw)
{
    bhop_spsc *s = (bhop_spsc *)raw;
    bhop_spsc_close(raw);
    return __atomic_fetch_sub(&s->refs, 1, __ATOMIC_ACQ_REL) == 1;
}

BHOP_RT_WEAK size_t bhop_spsc_head(uintptr_t raw)
{
    return __atomic_load_n(&((bhop_spsc *)raw)->head, __ATOMIC_RELAXED);
}

BHOP_RT_WEAK size_t bhop_spsc_tail(uintptr_t raw)
{
    return __atomic_load_n(&((bhop_spsc *)raw)->tail, __ATOMIC_RELAXED);
}

BHOP_RT_WEAK void bhop_spsc_free(uintptr_t raw)
{
    rt_object_free((bhop_spsc *)raw);
}

enum { OP_RECV = 1, OP_SEND = 2, OP_JOIN = 3, OP_AFTER = 4, OP_SPSC_RECV = 5 };

/* Per thread, not per task: a task that moved would only draw from
 * another thread's sequence, and nothing between the read and the write
 * of it lets the task move. sel_next is never inlined, so that a select
 * that parks does not keep sel_rng's address (RT_CM_FN). */
static _Thread_local uint64_t sel_rng;

static __attribute__((noinline)) uint64_t sel_next(int64_t start)
{
    if (!sel_rng)
        sel_rng = (uint64_t)start ^ (uint64_t)(uintptr_t)&sel_rng;
    uint64_t z = (sel_rng += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

BHOP_RT_WEAK void bhop_op_init(bhop_op *o, uint32_t kind, uintptr_t obj, int64_t arg)
{
    memset(o, 0, sizeof *o);
    o->kind = kind;
    o->obj = obj;
    o->arg = arg;
}


/* The native compiler supplies the layout of Op[T]'s result. A join
 * stores a result pointer, while a receive stores a ring slot index. */
BHOP_RT_WEAK void bhop_op_take(bhop_op *o, void *dst, size_t size, size_t stride, size_t payload)
{
    if (o->kind == OP_JOIN) {
        memcpy(dst, (const void *)o->val, size);
    } else if (o->kind == OP_SPSC_RECV) {
        memset(dst, 0, size);
        if (o->status == 0) {
            if (payload)
                *(bool *)dst = true;
            if (stride)
                memcpy((char *)dst + payload, (const char *)o->slot + o->val * stride, stride);
            bhop_spsc_commit_recv(o->obj);
        }
    }
}
