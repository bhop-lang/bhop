/* BunnyHopper runtime subsystem: channels, SPSC ring, and select.
 * Included by bhop_rt.c. */

/* ---- Channel (11.4) ----------------------------------------------------------------- */

/* A channel's buffer holds at most cap values (0: none, a rendezvous);
 * beyond that a value passes only from a waiting sender straight to a
 * waiting receiver, never through the buffer, so a send returns only once
 * its value is in the buffer or with a receiver (DESIGN.md 7.11). */
typedef struct bhop_chan {
    rt_lk lk;
    size_t size, stride, align;
    uint64_t cap;               /* UINT64_MAX: unbounded */
    void (*dropv)(void *);
    void (*freev)(void *);
    char *slots;                /* a ring of nslots values */
    size_t nslots, head, len;
    bool closed;
    bhop_wlist recvq, sendq;     /* waiting receivers and senders, oldest first */
} bhop_chan;

BHOP_RT_WEAK uintptr_t bhop_chan_new(uint64_t size, uint64_t align, void (*dropv)(void *), void (*freev)(void *),
                       uint64_t cap)
{
    bhop_chan *c = calloc(1, sizeof *c);
    if (!c)
        out_of_memory("making a channel");
    if (align < 16)
        align = 16;
    c->size = size;
    c->align = align;
    c->stride = size ? (size + align - 1) / align * align : 0;
    c->cap = cap;
    c->dropv = dropv;
    c->freev = freev;
    return (uintptr_t)c;
}

static bool chan_has_room(const bhop_chan *c)
{
    return c->cap == UINT64_MAX || c->len < c->cap;
}

static void chan_push(bhop_chan *c, const void *v)
{
    if (c->len == c->nslots) {
        size_t n = c->nslots ? c->nslots * 2 : 4;
        char *s = aligned_alloc(c->align, (c->stride ? c->stride : 1) * n);
        if (!s)
            out_of_memory("growing a channel");
        for (size_t i = 0; i < c->len; i++)
            memcpy(s + i * c->stride, c->slots + (c->head + i) % c->nslots * c->stride, c->size);
        free(c->slots);
        c->slots = s;
        c->nslots = n;
        c->head = 0;
    }
    memcpy(c->slots + (c->head + c->len) % c->nslots * c->stride, v, c->size);
    c->len++;
}

static void chan_pop(bhop_chan *c, void *out)
{
    memcpy(out, c->slots + c->head * c->stride, c->size);
    c->head = (c->head + 1) % c->nslots;
    c->len--;
}

/* The oldest registration in q that another task's wait still offers:
 * not completed, and not the caller's own (a select may offer both a send
 * and a receive on one channel); the channel's lock held. With claim, the
 * wait is claimed for the caller, who then completes the operation
 * (bhop_sel), and one that a counterpart on another of its channels
 * claimed first is passed over. Completed ones leave the queue when their
 * tasks wake, so a scan passes over at most those. */
static bhop_wait *chan_peer(bhop_wlist *q, bhop_task *self, bool claim)
{
    /* A task that a contained panic stopped is passed over: a value given
     * to it would be freed with it. */
    for (bhop_wait *w = q->head; w; w = w->next) {
        if (w->task == self || rt_killed(w->task))
            continue;
        uint32_t d = 0;
        if (claim ? __atomic_compare_exchange_n(&w->sel->done, &d, w->idx + 1, false, __ATOMIC_ACQ_REL,
                                                __ATOMIC_ACQUIRE)
                  : !__atomic_load_n(&w->sel->done, __ATOMIC_ACQUIRE))
            return w;
    }
    return NULL;
}

/* The claimed wait w is completed: its task wakes to find it so. */
static void chan_commit(bhop_wait *w)
{
    bhop_unpark(w->task);
}

/* Moves the value the waiting sender w offers to dst. */
static void chan_take_from(bhop_chan *c, bhop_wait *w, void *dst)
{
    memcpy(dst, w->buf, c->size);
    bhop_op *o = w->op;
    if (o) {
        if (o->niche)
            memset((void *)o->slot, 0, c->size);
        else
            *(bool *)o->slot = false;
        o->status = 1;
    }
    chan_commit(w);
}

/* Moves src to the waiting receiver w. */
static void chan_give_to(bhop_chan *c, bhop_wait *w, const void *src)
{
    memcpy(w->buf, src, c->size);
    if (w->op) {
        w->op->val = (uintptr_t)w->buf;
        w->op->status = 0;
    }
    chan_commit(w);
}

/* A send without waiting: 0 sent, 1 closed, 3 not possible now. */
static uint32_t chan_try_send(bhop_chan *c, bhop_task *t, const void *v)
{
    if (c->closed)
        return 1;
    bhop_wait *r = chan_peer(&c->recvq, t, true);
    if (r) {
        chan_give_to(c, r, v);
        return 0;
    }
    if (chan_has_room(c)) {
        chan_push(c, v);
        return 0;
    }
    return 3;
}

/* A receive without waiting: 0 received, 1 closed, 3 not possible now.
 * A value taken from the buffer makes room for the oldest waiting
 * sender's. Once the channel is closed, only the buffered values are
 * received: a sender still waiting fails with `Closed` (11.4), so the
 * send queue is never read. */
static uint32_t chan_try_recv(bhop_chan *c, bhop_task *t, void *out)
{
    if (c->len) {
        chan_pop(c, out);
        bhop_wait *s = c->closed ? NULL : chan_peer(&c->sendq, t, true);
        if (s) {
            void *tmp = c->slots + (c->head + c->len) % c->nslots * c->stride;
            chan_take_from(c, s, tmp);
            c->len++;
        }
        return 0;
    }
    if (c->closed)
        return 1;
    bhop_wait *s = chan_peer(&c->sendq, t, true);
    if (s) {
        chan_take_from(c, s, out);
        return 0;
    }
    return 3;
}

/* A value a send or receive holds when its task is stopped (DESIGN.md
 * 7.6): a send's value that no receiver took, or a receive's value that
 * a sender gave. */
typedef struct chan_hold {
    bhop_chan *c;
    void *v;
    bhop_sel *sel;
    bool recv;
} chan_hold;

static void chan_hold_cleanup(chan_hold *h)
{
    if (bhop_reaping && h->c->freev && (__atomic_load_n(&h->sel->done, __ATOMIC_ACQUIRE) != 0) == h->recv)
        h->c->freev(h->v);
}

BHOP_RT_WEAK uint32_t bhop_chan_send(uintptr_t ch, void *v)
{
    bhop_task *t = self_task();
    bhop_chan *c = (bhop_chan *)ch;
    bhop_wait w;
    bhop_sel sel = { 0 };
    chan_hold hold __attribute__((cleanup(chan_hold_cleanup))) = { c, v, &sel, false };
    (void)hold;
    bool waiting = false;
    uint32_t r;
    rt_safe_point();
    lk_lock(&c->lk);
    for (;;) {
        /* A receiver took the value: the send happened, whatever else
         * came since (11.3). */
        if (__atomic_load_n(&sel.done, __ATOMIC_ACQUIRE)) {
            r = 0;
            break;
        }
        int64_t until = INT64_MAX;
        if (rt_cancelled(t, &until)) {
            r = 2;
            break;
        }
        r = chan_try_send(c, t, v);
        if (r != 3)
            break;
        if (!waiting) {
            w.sel = &sel;
            w.idx = 0;
            w.buf = v;
            w.op = NULL;
            wl_add(&c->sendq, &w, t, &c->lk);
            waiting = true;
        }
        rt_wait(t, until, &c->lk);
    }
    if (waiting)
        wl_del(&w);
    lk_unlock(&c->lk);
    return r;
}

BHOP_RT_WEAK uint32_t bhop_chan_recv(uintptr_t ch, void *out)
{
    bhop_task *t = self_task();
    bhop_chan *c = (bhop_chan *)ch;
    bhop_wait w;
    bhop_sel sel = { 0 };
    chan_hold hold __attribute__((cleanup(chan_hold_cleanup))) = { c, out, &sel, true };
    (void)hold;
    bool waiting = false;
    uint32_t r;
    rt_safe_point();
    lk_lock(&c->lk);
    for (;;) {
        /* A sender gave its value: the receive happened (11.3). */
        if (__atomic_load_n(&sel.done, __ATOMIC_ACQUIRE)) {
            r = 0;
            break;
        }
        int64_t until = INT64_MAX;
        if (rt_cancelled(t, &until)) {
            r = 2;
            break;
        }
        r = chan_try_recv(c, t, out);
        if (r != 3)
            break;
        if (!waiting) {
            w.sel = &sel;
            w.idx = 0;
            w.buf = out;
            w.op = NULL;
            wl_add(&c->recvq, &w, t, &c->lk);
            waiting = true;
        }
        rt_wait(t, until, &c->lk);
    }
    if (waiting)
        wl_del(&w);
    lk_unlock(&c->lk);
    return r;
}

BHOP_RT_WEAK void bhop_chan_close(uintptr_t ch)
{
    bhop_chan *c = (bhop_chan *)ch;
    lk_lock(&c->lk);
    c->closed = true;
    wl_wake(&c->recvq);
    wl_wake(&c->sendq);
    lk_unlock(&c->lk);
}

BHOP_RT_WEAK void bhop_chan_free(uintptr_t ch)
{
    bhop_chan *c = (bhop_chan *)ch;
    if (!c)
        return;
    for (size_t i = 0; i < c->len; i++)
        if (c->dropv)
            c->dropv(c->slots + (c->head + i) % c->nslots * c->stride);
    free(c->slots);
    free(c);
}

BHOP_RT_WEAK void bhop_chan_shtrace(uintptr_t ch, bhop_visitor *v, void (*sh)(void *, bhop_visitor *))
{
    bhop_chan *c = (bhop_chan *)ch;
    if (!c || v->fixed)
        return;
    for (size_t i = 0; i < c->len; i++)
        sh(c->slots + (c->head + i) % c->nslots * c->stride, v);
}

/* An unshared Channel's free glue: nothing else can hold it, and no task
 * waits on it. */
BHOP_RT_WEAK void bhop_chan_reap(uintptr_t ch)
{
    bhop_chan *c = (bhop_chan *)ch;
    if (!c)
        return;
    for (size_t i = 0; i < c->len; i++)
        if (c->freev)
            c->freev(c->slots + (c->head + i) % c->nslots * c->stride);
    rt_abandon(c->slots);
    rt_abandon(c);
}

#include "rt_spsc.c"

BHOP_RT_WEAK int64_t bhop_spsc_wait_send(uintptr_t raw)
{
    int64_t r = bhop_spsc_begin_send(raw);
    if (r != -1)
        return r;
    bhop_spsc *s = (bhop_spsc *)raw;
    bhop_task *t = self_task();
    rt_safe_point();
    for (;;) {
        lk_lock(&s->lk);
        __atomic_fetch_add(&s->waiters_active, 1, __ATOMIC_SEQ_CST);
        r = bhop_spsc_begin_send(raw);
        if (r != -1) {
            __atomic_fetch_sub(&s->waiters_active, 1, __ATOMIC_RELEASE);
            lk_unlock(&s->lk);
            return r;
        }
        int64_t until = INT64_MAX;
        if (rt_cancelled(t, &until)) {
            __atomic_fetch_sub(&s->waiters_active, 1, __ATOMIC_RELEASE);
            lk_unlock(&s->lk);
            return -3;
        }
        bhop_wait w = { 0 };
        wl_add(&s->sendq, &w, t, &s->lk);
        lk_unlock(&s->lk);
        if (rt_killed(t))
            rt_stop(t);
        bhop_park(until);
        if (rt_killed(t))
            rt_stop(t);
        lk_lock(&s->lk);
        wl_del(&w);
        __atomic_fetch_sub(&s->waiters_active, 1, __ATOMIC_RELEASE);
        lk_unlock(&s->lk);
    }
}

BHOP_RT_WEAK int64_t bhop_spsc_wait_recv(uintptr_t raw)
{
    int64_t r = bhop_spsc_begin_recv(raw);
    if (r != -1)
        return r;
    bhop_spsc *s = (bhop_spsc *)raw;
    bhop_task *t = self_task();
    rt_safe_point();
    for (;;) {
        lk_lock(&s->lk);
        __atomic_fetch_add(&s->waiters_active, 1, __ATOMIC_SEQ_CST);
        r = bhop_spsc_begin_recv(raw);
        if (r != -1) {
            __atomic_fetch_sub(&s->waiters_active, 1, __ATOMIC_RELEASE);
            lk_unlock(&s->lk);
            return r;
        }
        int64_t until = INT64_MAX;
        if (rt_cancelled(t, &until)) {
            __atomic_fetch_sub(&s->waiters_active, 1, __ATOMIC_RELEASE);
            lk_unlock(&s->lk);
            return -3;
        }
        bhop_wait w = { 0 };
        wl_add(&s->recvq, &w, t, &s->lk);
        lk_unlock(&s->lk);
        if (rt_killed(t))
            rt_stop(t);
        bhop_park(until);
        if (rt_killed(t))
            rt_stop(t);
        lk_lock(&s->lk);
        wl_del(&w);
        __atomic_fetch_sub(&s->waiters_active, 1, __ATOMIC_RELEASE);
        lk_unlock(&s->lk);
    }
}

/* ---- select (11.5) ------------------------------------------------------------------ */

/* Whether a send operation's slot holds a value. */
static bool op_slot_full(const bhop_op *o)
{
    if (!o->slot)
        return false;
    if (o->niche) {
        uintptr_t v;
        memcpy(&v, (const void *)o->slot, sizeof v);
        return v != 0;
    }
    return *(const bool *)o->slot;
}

static void *op_send_value(const bhop_op *o)
{
    return (char *)o->slot + (o->niche ? 0 : o->arg);
}

/* Whether operation o can complete now; the select's locks held. */
static bool op_ready(const bhop_op *o, bhop_task *t, int64_t start, int64_t *until)
{
    switch (o->kind) {
    case OP_RECV: {
        bhop_chan *c = (bhop_chan *)o->obj;
        return c->len || c->closed || chan_peer(&c->sendq, t, false);
    }
    case OP_SEND: {
        bhop_chan *c = (bhop_chan *)o->obj;
        return op_slot_full(o) && (c->closed || chan_has_room(c) || chan_peer(&c->recvq, t, false));
    }
    case OP_JOIN:
        return __atomic_load_n(&((bhop_task *)o->obj)->done, __ATOMIC_ACQUIRE) || task_stopped((bhop_task *)o->obj);
    case OP_AFTER: {
        int64_t end = add_sat(start, o->arg < 0 ? 0 : o->arg);
        if (now_ns() >= end)
            return true;
        if (end < *until)
            *until = end;
        return false;
    }
    case OP_SPSC_RECV:
        return bhop_spsc_begin_recv(o->obj) != -1;
    }
    return false;
}

/* Performs the ready operation o; the select's locks held. False when it
 * could not: the counterpart it saw was claimed meanwhile by another
 * task, through another of its channels. */
static bool op_perform(bhop_op *o, bhop_task *t)
{
    switch (o->kind) {
    case OP_RECV: {
        bhop_chan *c = (bhop_chan *)o->obj;
        void *v = aligned_copy(NULL, c->size, c->align);
        uint32_t r = chan_try_recv(c, t, v);
        if (r == 0) {
            o->val = (uintptr_t)v;
            o->status = 0;
            return true;
        }
        free(v);
        if (r == 3)
            return false;
        o->status = 2;
        return true;
    }
    case OP_SEND: {
        bhop_chan *c = (bhop_chan *)o->obj;
        uint32_t r = chan_try_send(c, t, op_send_value(o));
        if (r == 3)
            return false;
        if (r != 0) {
            o->status = 2;
            return true;
        }
        if (o->niche)
            memset((void *)o->slot, 0, c->size);
        else
            *(bool *)o->slot = false;
        o->status = 1;
        return true;
    }
    case OP_JOIN:
        /* 3: stopped, which bhop_task_select reports as a panic. */
        o->status = __atomic_load_n(&((bhop_task *)o->obj)->done, __ATOMIC_ACQUIRE) ? 0 : 3;
        o->val = (uintptr_t)((bhop_task *)o->obj)->result;
        return true;
    case OP_AFTER:
        o->status = 1;
        return true;
    case OP_SPSC_RECV: {
        int64_t r = bhop_spsc_begin_recv(o->obj);
        if (r >= 0) {
            o->status = 0;
            o->val = (uintptr_t)r;
            return true;
        }
        if (r == -2) {
            o->status = 2;
            return true;
        }
        return false;
    }
    }
    return true;
}

/* The lock of the object operation o waits on, or null. */
static rt_lk *op_lock(const bhop_op *o)
{
    switch (o->kind) {
    case OP_RECV:
    case OP_SEND:
        return &((bhop_chan *)o->obj)->lk;
    case OP_JOIN:
        return &((bhop_task *)o->obj)->lk;
    case OP_SPSC_RECV:
        return &((bhop_spsc *)o->obj)->lk;
    }
    return NULL;
}

static int lk_addr_cmp(const void *a, const void *b)
{
    uintptr_t x = (uintptr_t)*(rt_lk *const *)a, y = (uintptr_t)*(rt_lk *const *)b;
    return x < y ? -1 : x > y;
}

/* The locks of a select's objects, each once, in the order of their
 * addresses (the lock order); their count. A few are sorted by
 * insertion, more by qsort (n log n). */
static uint32_t sel_locks(bhop_op **ops, uint32_t n, rt_lk **l)
{
    uint32_t k = 0;
    if (n <= 8) {
        for (uint32_t i = 0; i < n; i++) {
            rt_lk *x = op_lock(ops[i]);
            if (!x)
                continue;
            uint32_t j = k;
            while (j > 0 && (uintptr_t)l[j - 1] > (uintptr_t)x)
                j--;
            if (j > 0 && l[j - 1] == x)
                continue;
            memmove(&l[j + 1], &l[j], (k - j) * sizeof *l);
            l[j] = x;
            k++;
        }
        return k;
    }
    for (uint32_t i = 0; i < n; i++) {
        rt_lk *x = op_lock(ops[i]);
        if (x)
            l[k++] = x;
    }
    qsort(l, k, sizeof *l, lk_addr_cmp);
    uint32_t u = 0;
    for (uint32_t i = 0; i < k; i++)
        if (u == 0 || l[u - 1] != l[i])
            l[u++] = l[i];
    return u;
}

static void locks_lock(rt_lk **l, uint32_t k)
{
    for (uint32_t i = 0; i < k; i++)
        lk_lock(l[i]);
}

static void locks_unlock(rt_lk **l, uint32_t k)
{
    for (uint32_t i = k; i > 0; i--)
        lk_unlock(l[i - 1]);
}

/* Registers the select's operations where a counterpart finds them: a
 * receive with a buffer for the value, a send with its value, a join on
 * the task; the select's locks held. One not registered has no task. */
static void sel_register(bhop_op **ops, uint32_t n, bhop_wait *w, bhop_sel *sel, bhop_task *t)
{
    for (uint32_t i = 0; i < n; i++) {
        bhop_op *o = ops[i];
        w[i].task = NULL;
        w[i].list = NULL;
        w[i].sel = sel;
        w[i].idx = i;
        w[i].op = o;
        w[i].buf = NULL;
        if (o->kind == OP_RECV) {
            bhop_chan *c = (bhop_chan *)o->obj;
            w[i].buf = aligned_copy(NULL, c->size, c->align);
            wl_add(&c->recvq, &w[i], t, &c->lk);
        } else if (o->kind == OP_SEND && op_slot_full(o)) {
            bhop_chan *c = (bhop_chan *)o->obj;
            w[i].buf = op_send_value(o);
            wl_add(&c->sendq, &w[i], t, &c->lk);
        } else if (o->kind == OP_JOIN) {
            bhop_task *x = (bhop_task *)o->obj;
            wl_add(&x->waiters, &w[i], t, &x->lk);
        } else if (o->kind == OP_SPSC_RECV) {
            bhop_spsc *s = (bhop_spsc *)o->obj;
            __atomic_fetch_add(&s->waiters_active, 1, __ATOMIC_SEQ_CST);
            wl_add(&s->recvq, &w[i], t, &s->lk);
        }
    }
}

/* Takes the registrations out again; a receive's buffer goes unless a
 * sender filled it (then its op holds it). The select's locks held. */
static void sel_unregister(bhop_op **ops, uint32_t n, bhop_wait *w, const bhop_sel *sel)
{
    uint32_t done = __atomic_load_n(&sel->done, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n; i++) {
        if (w[i].task)
            wl_del(&w[i]);
        if (ops[i]->kind == OP_RECV && done != i + 1)
            free(w[i].buf);
        if (ops[i]->kind == OP_SPSC_RECV) {
            bhop_spsc *s = (bhop_spsc *)ops[i]->obj;
            __atomic_fetch_sub(&s->waiters_active, 1, __ATOMIC_RELEASE);
        }
    }
}

/* What a select holds when its task is stopped while it waits (DESIGN.md
 * 7.6): its registrations' receive buffers, one of them maybe filled by a
 * sender, and the registrations themselves when they did not fit on the
 * stack. rt_stop has unlinked the registrations. */
typedef struct sel_hold {
    bhop_op **ops;
    uint32_t n;
    bhop_wait *w, *stack_w;
    bhop_sel *sel;
    bool *registered;
} sel_hold;

static void sel_hold_cleanup(sel_hold *h)
{
    if (!bhop_reaping)
        return;
    if (*h->registered)
        for (uint32_t i = 0; i < h->n; i++) {
            if (h->ops[i]->kind == OP_SPSC_RECV) {
                bhop_spsc *s = (bhop_spsc *)h->ops[i]->obj;
                __atomic_fetch_sub(&s->waiters_active, 1, __ATOMIC_RELEASE);
                continue;
            }
            if (h->ops[i]->kind != OP_RECV)
                continue;
            bhop_chan *c = (bhop_chan *)h->ops[i]->obj;
            if (__atomic_load_n(&h->sel->done, __ATOMIC_ACQUIRE) == i + 1 && c->freev)
                c->freev(h->w[i].buf);
            free(h->w[i].buf);
        }
    if (h->w != h->stack_w)
        free(h->w);
}

BHOP_RT_WEAK void bhop_task_select(bhop_op **ops, uint32_t n, uint32_t flags, uint32_t *idx, const char *file,
                     uint32_t line, uint32_t col)
{
    bhop_task *t = self_task();
    int64_t start = now_ns();
    bhop_wait stack_w[8];
    rt_lk *stack_l[8];
    /* The registrations, and after them the locks, in one block. */
    bhop_wait *w = n <= 8 ? stack_w : malloc(n * (sizeof *w + sizeof(rt_lk *)));
    if (!w)
        out_of_memory("waiting in a select");
    rt_lk **l = n <= 8 ? stack_l : (rt_lk **)(void *)(w + n);
    bhop_sel sel = { 0 };
    bool registered = false;
    sel_hold hold __attribute__((cleanup(sel_hold_cleanup))) = { ops, n, w, stack_w, &sel, &registered };
    rt_safe_point();
    uint32_t nl = sel_locks(ops, n, l);
    /* It decides only while it holds the lock of every object it waits
     * on: a counterpart claims it under one of them (bhop_sel). */
    locks_lock(l, nl);
    for (;;) {
        /* A counterpart completed one of the registered operations. */
        uint32_t done = __atomic_load_n(&sel.done, __ATOMIC_ACQUIRE);
        if (done) {
            *idx = done - 1;
            break;
        }
        int64_t until = INT64_MAX;
        if (rt_cancelled(t, &until)) {
            *idx = n + 1;
            break;
        }
        uint32_t ready = 0, pick = n;
        for (uint32_t i = 0; i < n; i++)
            if (op_ready(ops[i], t, start, &until)) {
                /* Reservoir sampling: each ready one equally likely. */
                ready++;
                if (sel_next(start) % ready == 0)
                    pick = i;
            }
        if (ready) {
            if (op_perform(ops[pick], t)) {
                *idx = pick;
                break;
            }
            continue;
        }
        if (flags & 1) {
            *idx = n;
            break;
        }
        if (!registered) {
            sel_register(ops, n, w, &sel, t);
            registered = true;
            /* Re-check readiness after publishing waiters_active (Dekker fence). */
            continue;
        }
        locks_unlock(l, nl);
        if (rt_killed(t))
            rt_stop(t);
        bhop_park(until);
        if (rt_killed(t))
            rt_stop(t);
        locks_lock(l, nl);
    }
    if (registered)
        sel_unregister(ops, n, w, &sel);
    registered = false;
    locks_unlock(l, nl);
    if (w != stack_w)
        free(w);
    hold.w = stack_w;
    if (*idx < n && ops[*idx]->kind == OP_JOIN && ops[*idx]->status == 3)
        task_stopped_panic(file, line, col);
}

BHOP_RT_WEAK void bhop_op_finish(bhop_op *o)
{
    if (o->kind == OP_RECV && o->val) {
        free((void *)o->val);
        o->val = 0;
    } else if (o->kind == OP_JOIN) {
        task_unref((bhop_task *)o->obj);
    }
}
