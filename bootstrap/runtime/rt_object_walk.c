/* A growable array of object pointers, for the walks of the leak report
 * and the reclamation's deferred objects. */
typedef struct bhop_ptrs {
    void **items;
    size_t len, cap;
} bhop_ptrs;

static void ptrs_push(bhop_ptrs *v, void *p)
{
    if (v->len == v->cap) {
        size_t cap = v->cap ? v->cap * 2 : 64;
        void **q = realloc(v->items, cap * sizeof *q);
        if (!q)
            out_of_memory("tracing objects");
        v->items = q;
        v->cap = cap;
    }
    v->items[v->len++] = p;
}

static void ptrs_free(bhop_ptrs *v)
{
    free(v->items);
    v->items = NULL;
    v->len = v->cap = 0;
}

/* A walk of objects through their `shared` handles (shtrace), each
 * object once: `flag` marks those reached, and `stack` holds those whose
 * handles are not walked yet. */
typedef struct obj_walk {
    bhop_visitor v;
    uint32_t flag;
    bhop_ptrs stack;
    uint64_t reached;
} obj_walk;

static void walk_strong(bhop_visitor *v, void *obj)
{
    obj_walk *w = (obj_walk *)v;
    bhop_ref_hdr *h = BHOP_REF_HDR(obj);
    if (__atomic_fetch_or(&h->flags, w->flag, __ATOMIC_RELAXED) & w->flag)
        return;
    w->reached++;
    ptrs_push(&w->stack, obj);
}

static void walk_from(obj_walk *w, void *value, void (*trace)(void *value, bhop_visitor *v))
{
    trace(value, &w->v);
    while (w->stack.len) {
        void *o = w->stack.items[--w->stack.len];
        if (BHOP_REF_HDR(o)->ti->shtrace)
            BHOP_REF_HDR(o)->ti->shtrace(o, &w->v);
    }
}

BHOP_RT_WEAK void bhop_trace_elements(void *base, uint64_t count, uint64_t stride,
                        void (*trace)(void *, bhop_visitor *), bhop_visitor *visitor)
{
    uint8_t *p = base;
    for (uint64_t i = 0; i < count; i++)
        trace(p + i * stride, visitor);
}

static void mark_once_value(void *value, void (*trace)(void *, bhop_visitor *))
{
    obj_walk w = { { walk_strong, true }, BHOP_RF_IMMORTAL, { 0 }, 0 };
    walk_from(&w, value, trace);
    ptrs_free(&w.stack);
}
