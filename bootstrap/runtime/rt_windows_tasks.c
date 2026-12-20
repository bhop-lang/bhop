/* Native Windows scoped tasks. A handle and its running thread each own
 * one reference. The scope owns a live count until the worker has finished
 * all user cleanup, including destruction of an unclaimed result. */
typedef struct WinWorker WinWorker;

typedef struct WinScope {
    struct WinScope *parent;
    CONDITION_VARIABLE empty;
    size_t live, worker_count, worker_limit;
    WinWorker *workers, *idle;
    bool joining, stop_workers;
    bool cancelled, fail_fast, has_error;
    bhop_error first_error;
    uint32_t first_trace;
    const bhop_tstate *owner;
    uint32_t cleanup_depth;
    int64_t deadline;
} WinScope;

typedef struct {
    WinScope *scope;
    bhop_thunk thunk;
    void *args, *result;
    size_t res_size;
    void (*res_drop)(void *);
    CONDITION_VARIABLE completed;
    _Atomic unsigned refs;
    bool done, handle_gone, pinned;
    unsigned select_waiters;
} WinTask;

/* An idle worker accepts one task directly. A spawn with no idle worker
 * can always start a thread, including when every pooled task is blocked. */
struct WinWorker {
    WinWorker *next, *next_idle;
    WinScope *scope;
    WinTask *task;
    HANDLE handle;
    CONDITION_VARIABLE assigned;
};

static SRWLOCK tasks_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE task_events = CONDITION_VARIABLE_INIT;

/* The main task always occupies one admission slot (spec 11.2). */
static uint64_t pinned_count = 1, pinned_limit = 256;

void bhop_set_pinned_limit(uint64_t n)
{
    AcquireSRWLockExclusive(&tasks_lock);
    pinned_limit = n;
    ReleaseSRWLockExclusive(&tasks_lock);
}

/* A reader in a scope opened by the initializer can be joined by that
 * initializer. Readers spawned in its older scopes may wait normally. */
static bool win_once_cycle(const bhop_once *o)
{
    if (o->owner == bhop_ts())
        return true;
    for (WinScope *s = thread_task.scope; s; s = s->parent) {
        if (s->owner != o->owner)
            continue;
        for (WinScope *before = o->scope; before; before = before->parent)
            if (s == before)
                return false;
        return true;
    }
    return false;
}

static CONDITION_VARIABLE once_completed = CONDITION_VARIABLE_INIT;

bool bhop_once_begin(bhop_once *o, const char *file, uint32_t line, uint32_t col)
{
    AcquireSRWLockExclusive(&tasks_lock);
    while (__atomic_load_n(&o->state, __ATOMIC_RELAXED) == BHOP_ONCE_RUNNING) {
        if (win_once_cycle(o))
            bhop_panic("once-cycle", "a `once let` is read while its initializer is running", file, line, col);
        if (!SleepConditionVariableSRW(&once_completed, &tasks_lock, INFINITE, 0))
            bhop_panic("invalid-argument", "once initializer wait failed", file, line, col);
    }
    bool start = !bhop_once_done(o);
    if (start) {
        o->owner = bhop_ts();
        o->scope = thread_task.scope;
        __atomic_store_n(&o->state, BHOP_ONCE_RUNNING, __ATOMIC_RELAXED);
    }
    ReleaseSRWLockExclusive(&tasks_lock);
    return start;
}

void bhop_once_end(bhop_once *o)
{
    AcquireSRWLockExclusive(&tasks_lock);
    o->owner = NULL;
    o->scope = NULL;
    __atomic_store_n(&o->state, BHOP_ONCE_DONE, __ATOMIC_RELEASE);
    WakeAllConditionVariable(&once_completed);
    ReleaseSRWLockExclusive(&tasks_lock);
}

size_t bhop_available_parallelism(void)
{
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwNumberOfProcessors;
}

typedef struct {
    _Atomic size_t next;
    size_t count;
    bhop_par_fn fn;
    void *ctx;
} WinParallel;

static void win_run_chunks(WinParallel *p)
{
    size_t index;
    while ((index = atomic_fetch_add_explicit(&p->next, 1, memory_order_relaxed)) < p->count)
        p->fn(p->ctx, index);
}

static void CALLBACK win_parallel_worker(PTP_CALLBACK_INSTANCE instance, void *ctx, PTP_WORK work)
{
    (void)instance;
    (void)work;
    int attached = bhop_export_enter();
    win_run_chunks(ctx);
    bhop_export_leave(attached);
}

void bhop_par_for(size_t count, bhop_par_fn fn, void *ctx)
{
    /* Nested calls and simultaneous dispatches run on the caller, so pool
     * threads never wait for work queued by another pool thread. */
    static SRWLOCK dispatch = SRWLOCK_INIT;
    if (count < 2 || !TryAcquireSRWLockExclusive(&dispatch)) {
        for (size_t i = 0; i < count; i++)
            fn(ctx, i);
        return;
    }
    WinParallel p = { .count = count, .fn = fn, .ctx = ctx };
    size_t participants = bhop_available_parallelism();
    if (participants > count)
        participants = count;
    PTP_WORK work = participants > 1 ? CreateThreadpoolWork(win_parallel_worker, &p, NULL) : NULL;
    if (work)
        for (size_t i = 1; i < participants; i++)
            SubmitThreadpoolWork(work);
    win_run_chunks(&p);
    if (work) {
        WaitForThreadpoolWorkCallbacks(work, FALSE);
        CloseThreadpoolWork(work);
    }
    ReleaseSRWLockExclusive(&dispatch);
}

static int64_t win_now_ns(void)
{
    int64_t now;
    bhop_clock_ns(&now);
    return now;
}

static int64_t win_after(int64_t now, int64_t ns)
{
    if (ns <= 0)
        return now;
    return ns > INT64_MAX - now ? INT64_MAX : now + ns;
}

static void task_free(WinTask *t)
{
    rt_object_free(t->args);
    rt_object_free(t->result);
    free(t);
}

static void task_release(WinTask *t)
{
    if (atomic_fetch_sub_explicit(&t->refs, 1, memory_order_acq_rel) == 1)
        task_free(t);
}

static void win_task_run(WinTask *t)
{
    int attached = bhop_export_enter();
    thread_task.scope = t->scope;
    t->thunk(t->args, t->result, NULL);

    AcquireSRWLockExclusive(&tasks_lock);
    if (t->handle_gone && t->res_drop) {
        ReleaseSRWLockExclusive(&tasks_lock);
        t->res_drop(t->result);
        AcquireSRWLockExclusive(&tasks_lock);
    }
    if (t->pinned)
        pinned_count--;
    t->done = true;
    WakeConditionVariable(&t->completed);
    if (t->select_waiters)
        WakeAllConditionVariable(&task_events);
    ReleaseSRWLockExclusive(&tasks_lock);

    bhop_export_leave(attached);
    task_release(t);
}

static unsigned __stdcall win_task_main(void *arg)
{
    WinTask *t = arg;
    WinScope *s = t->scope;
    win_task_run(t);
    AcquireSRWLockExclusive(&tasks_lock);
    if (--s->live == 0)
        WakeConditionVariable(&s->empty);
    ReleaseSRWLockExclusive(&tasks_lock);
    return 0;
}

static unsigned __stdcall win_worker_main(void *arg)
{
    WinWorker *w = arg;
    WinScope *s = w->scope;
    AcquireSRWLockExclusive(&tasks_lock);
    for (;;) {
        WinTask *task = w->task;
        w->task = NULL;
        ReleaseSRWLockExclusive(&tasks_lock);
        win_task_run(task);
        AcquireSRWLockExclusive(&tasks_lock);
        if (--s->live == 0)
            WakeConditionVariable(&s->empty);
        w->next_idle = s->idle;
        s->idle = w;
        while (!w->task && !s->stop_workers)
            SleepConditionVariableSRW(&w->assigned, &tasks_lock, INFINITE, 0);
        if (s->stop_workers)
            break;
    }
    ReleaseSRWLockExclusive(&tasks_lock);
    return 0;
}

/* Called with tasks_lock held. Single-spawn scopes take the ordinary path
 * and keep no idle workers. Pinned tasks and explicit stack reservations
 * always receive their own thread. */
static bool win_assign_worker(WinScope *s, WinTask *t, unsigned reserve)
{
    WinWorker *w = s->idle;
    if (w) {
        s->idle = w->next_idle;
        w->task = t;
        WakeConditionVariable(&w->assigned);
        return true;
    }
    if (!s->worker_limit) {
        s->worker_limit = bhop_available_parallelism();
        return false;
    }
    if (s->joining || s->worker_count >= s->worker_limit)
        return false;
    w = calloc(1, sizeof *w);
    if (!w)
        return false;
    w->scope = s;
    w->task = t;
    InitializeConditionVariable(&w->assigned);
    w->handle = (HANDLE)_beginthreadex(NULL, reserve, win_worker_main, w,
                                      STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!w->handle) {
        free(w);
        return false;
    }
    w->next = s->workers;
    s->workers = w;
    s->worker_count++;
    return true;
}

uintptr_t bhop_task_spawn(bhop_thunk thunk, const void *args, size_t args_size, size_t args_align,
                         size_t res_size, size_t res_align, void (*res_drop)(void *),
                         void (*res_free)(void *), uint64_t stack, uintptr_t scope, uint32_t flags,
                         const char *file, uint32_t line, uint32_t col)
{
    (void)res_free;
    WinTask *t = calloc(1, sizeof *t);
    if (!t)
        out_of_memory("starting a task");
    t->scope = (WinScope *)scope;
    t->thunk = thunk;
    t->args = rt_object_alloc(args_size ? args_size : 1, args_align);
    t->result = rt_object_alloc(res_size ? res_size : 1, res_align);
    if (!t->args || !t->result)
        out_of_memory("allocating task arguments and result");
    if (args_size)
        memcpy(t->args, args, args_size);
    t->res_size = res_size;
    t->res_drop = res_drop;
    t->pinned = (flags & BHOP_SPAWN_PINNED) != 0;
    atomic_init(&t->refs, 2);
    InitializeConditionVariable(&t->completed);
    AcquireSRWLockExclusive(&tasks_lock);
    uintptr_t refused = BHOP_SPAWN_PINNED_LIMIT;
    if (t->pinned && pinned_count >= pinned_limit) {
        ReleaseSRWLockExclusive(&tasks_lock);
        goto reject;
    }
    if (t->pinned)
        pinned_count++;
    t->scope->live++;
    const unsigned default_stack = 64u * 1024u * 1024u;
    bool assigned = !t->pinned && !stack && win_assign_worker(t->scope, t, default_stack);
    ReleaseSRWLockExclusive(&tasks_lock);
    if (assigned)
        return (uintptr_t)t;

    /* _beginthreadex takes a 32-bit reserve. Windows rounds it up to its
     * allocation granularity and commits pages as the stack grows. */
    uint64_t reserve = stack ? stack : default_stack;
    if (reserve < 64 * 1024)
        reserve = 64 * 1024;
    if (!t->pinned && reserve > UINT_MAX)
        bhop_panic("invalid-argument", "task stack exceeds the Windows thread reserve limit", file, line, col);
    uintptr_t h = 0;
    if (reserve <= UINT_MAX)
        h = _beginthreadex(NULL, (unsigned)reserve, win_task_main, t,
                           STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!h) {
        if (!t->pinned)
            out_of_memory("starting a task's thread");
        AcquireSRWLockExclusive(&tasks_lock);
        pinned_count--;
        if (--t->scope->live == 0)
            WakeConditionVariable(&t->scope->empty);
        ReleaseSRWLockExclusive(&tasks_lock);
        refused = BHOP_SPAWN_NO_THREAD;
        goto reject;
    }
    CloseHandle((HANDLE)h);
    return (uintptr_t)t;

reject:
    thunk(t->args, NULL, BHOP_THUNK_DESTROY);
    task_free(t);
    return refused;
}

void bhop_task_join_site(const char *file, uint32_t line, uint32_t col)
{
    thread_task.join_file = file;
    thread_task.join_line = line;
    thread_task.join_col = col;
}

void bhop_task_join(uintptr_t task, void *out)
{
    WinTask *t = (WinTask *)task;
    AcquireSRWLockExclusive(&tasks_lock);
    while (!t->done) {
        if (!SleepConditionVariableSRW(&t->completed, &tasks_lock, INFINITE, 0))
            bhop_panic("invalid-argument", "task join wait failed", thread_task.join_file,
                      thread_task.join_line, thread_task.join_col);
    }
    ReleaseSRWLockExclusive(&tasks_lock);
    if (out && t->res_size)
        memcpy(out, t->result, t->res_size);
    task_release(t);
}

void bhop_task_drop(uintptr_t task)
{
    WinTask *t = (WinTask *)task;
    if (!t)
        return;
    AcquireSRWLockExclusive(&tasks_lock);
    bool done = t->done;
    t->handle_gone = true;
    ReleaseSRWLockExclusive(&tasks_lock);
    if (done && t->res_drop)
        t->res_drop(t->result);
    task_release(t);
}

/* Windows has no task-abandonment mode. The normal cleanup releases the
 * handle. A foreign unwind crossing the worker call is process-fatal. */
void bhop_task_reap(uintptr_t task)
{
    bhop_task_drop(task);
}

void bhop_thunk_copies(void)
{
    abort();
}

void bhop_task_scope_begin(uintptr_t *h, uint32_t flags, int64_t timeout, int64_t deadline)
{
    WinScope *s = calloc(1, sizeof *s);
    if (!s)
        out_of_memory("entering a scope");
    InitializeConditionVariable(&s->empty);
    s->fail_fast = (flags & 1) != 0;
    s->parent = thread_task.scope;
    s->cleanup_depth = bhop_cleanup_depth;
    s->owner = bhop_ts();
    s->deadline = (flags & 2) ? win_after(win_now_ns(), timeout) : INT64_MAX;
    if (flags & 4)
        s->deadline = deadline;
    thread_task.scope = s;
    *h = (uintptr_t)s;
}

void bhop_task_scope_cancel(uintptr_t h)
{
    WinScope *s = (WinScope *)h;
    AcquireSRWLockExclusive(&tasks_lock);
    s->cancelled = true;
    WakeAllConditionVariable(&task_events);
    ReleaseSRWLockExclusive(&tasks_lock);
}

bool bhop_task_wants_error(void *task)
{
    WinScope *s = task ? ((WinTask *)task)->scope : thread_task.scope;
    return s && s->fail_fast;
}

void bhop_task_fail(void *task, bhop_error *e, uint32_t trace)
{
    WinScope *s = task ? ((WinTask *)task)->scope : thread_task.scope;
    bool keep = false;
    AcquireSRWLockExclusive(&tasks_lock);
    if (s && s->fail_fast && !s->has_error) {
        s->first_error = *e;
        s->first_trace = trace;
        s->has_error = true;
        s->cancelled = true;
        keep = true;
        WakeAllConditionVariable(&task_events);
    }
    ReleaseSRWLockExclusive(&tasks_lock);
    if (!keep)
        bhop_error_drop(e);
}

bool bhop_task_scope_first_error(uintptr_t h, bhop_error *out)
{
    WinScope *s = (WinScope *)h;
    AcquireSRWLockShared(&tasks_lock);
    bool found = s->has_error;
    if (found)
        *out = bhop_error_clone(&s->first_error);
    ReleaseSRWLockShared(&tasks_lock);
    return found;
}

void bhop_task_scope_end(uintptr_t h, bool early, bhop_error *e, uint32_t *trace, const char *file,
                        uint32_t line, uint32_t col)
{
    WinScope *s = (WinScope *)h;
    if (early)
        bhop_task_scope_cancel(h);
    AcquireSRWLockExclusive(&tasks_lock);
    s->joining = true;
    while (s->live) {
        if (!SleepConditionVariableSRW(&s->empty, &tasks_lock, INFINITE, 0))
            bhop_panic("invalid-argument", "scope wait failed", file, line, col);
    }
    s->stop_workers = true;
    for (WinWorker *w = s->workers; w; w = w->next)
        WakeConditionVariable(&w->assigned);
    ReleaseSRWLockExclusive(&tasks_lock);
    while (s->workers) {
        WinWorker *w = s->workers;
        s->workers = w->next;
        WaitForSingleObject(w->handle, INFINITE);
        CloseHandle(w->handle);
        free(w);
    }
    thread_task.scope = s->parent;
    if (s->has_error) {
        if (e && e->cancel) {
            bhop_error_drop(e);
            *e = s->first_error;
            *trace = bhop_trace_push(file, line, col, s->first_trace);
        } else {
            bhop_error_drop(&s->first_error);
        }
    }
    free(s);
}

/* Read under tasks_lock so sleep observes cancellation and starts waiting
 * atomically. Cleanup code only observes cancellation of its own scopes. */
static bool scope_cancelled(WinScope *s, int64_t now, int64_t *until, bool blocking)
{
    for (; s; s = s->parent) {
        if (blocking && (s->owner == bhop_ts() ? s->cleanup_depth < bhop_cleanup_depth : bhop_cleanup_depth != 0))
            break;
        if (s->cancelled || now >= s->deadline)
            return true;
        if (s->deadline < *until)
            *until = s->deadline;
        if (s->cleanup_depth)
            break;
    }
    return false;
}

bool bhop_task_scope_is_cancelled(uintptr_t h)
{
    int64_t until = INT64_MAX;
    AcquireSRWLockShared(&tasks_lock);
    bool cancelled = scope_cancelled((WinScope *)h, win_now_ns(), &until, false);
    ReleaseSRWLockShared(&tasks_lock);
    return cancelled;
}

bool bhop_task_is_cancelled(void)
{
    return bhop_task_scope_is_cancelled((uintptr_t)thread_task.scope);
}

void bhop_yield(void)
{
    SwitchToThread();
}

/* Caller holds tasks_lock across the readiness check and wait. */
static void win_wait_event(int64_t now, int64_t until)
{
    uint64_t ms = ((uint64_t)(until - now) + 999999) / 1000000;
    DWORD wait = until == INT64_MAX ? INFINITE : ms >= INFINITE ? INFINITE - 1 : (DWORD)ms;
    if (!SleepConditionVariableSRW(&task_events, &tasks_lock, wait, 0) &&
        GetLastError() != ERROR_TIMEOUT)
        bhop_panic("invalid-argument", "task wait failed", "<runtime>", 0, 0);
}

bool bhop_sleep_ns(int64_t ns)
{
    int64_t end = win_after(win_now_ns(), ns);
    AcquireSRWLockExclusive(&tasks_lock);
    bool cancelled;
    for (;;) {
        int64_t now = win_now_ns(), until = end;
        cancelled = scope_cancelled(thread_task.scope, now, &until, true);
        if (cancelled || now >= end)
            break;
        win_wait_event(now, until);
    }
    ReleaseSRWLockExclusive(&tasks_lock);
    return cancelled;
}

static void win_notify_waiters(void)
{
    AcquireSRWLockExclusive(&tasks_lock);
    WakeAllConditionVariable(&task_events);
    ReleaseSRWLockExclusive(&tasks_lock);
}

#include "rt_spsc.c"

static int64_t win_spsc_wait(uintptr_t raw, bool send)
{
    bhop_spsc *s = (bhop_spsc *)raw;
    AcquireSRWLockExclusive(&tasks_lock);
    __atomic_fetch_add(&s->waiters_active, 1, __ATOMIC_SEQ_CST);
    int64_t result;
    while ((result = send ? bhop_spsc_begin_send(raw) : bhop_spsc_begin_recv(raw)) == -1) {
        int64_t now = win_now_ns(), until = INT64_MAX;
        if (scope_cancelled(thread_task.scope, now, &until, true)) {
            result = -3;
            break;
        }
        win_wait_event(now, until);
    }
    __atomic_fetch_sub(&s->waiters_active, 1, __ATOMIC_RELEASE);
    ReleaseSRWLockExclusive(&tasks_lock);
    return result;
}

int64_t bhop_spsc_wait_send(uintptr_t raw) { return win_spsc_wait(raw, true); }
int64_t bhop_spsc_wait_recv(uintptr_t raw) { return win_spsc_wait(raw, false); }

void bhop_task_select(bhop_op **ops, uint32_t n, uint32_t flags, uint32_t *idx,
                     const char *file, uint32_t line, uint32_t col)
{
    int64_t start = win_now_ns();
    AcquireSRWLockExclusive(&tasks_lock);
    for (uint32_t i = 0; i < n; i++)
        if (ops[i]->kind == OP_SPSC_RECV)
            __atomic_fetch_add(&((bhop_spsc *)ops[i]->obj)->waiters_active, 1, __ATOMIC_SEQ_CST);
        else if (ops[i]->kind == OP_JOIN)
            ((WinTask *)ops[i]->obj)->select_waiters++;
    for (;;) {
        int64_t now = win_now_ns(), until = INT64_MAX;
        if (scope_cancelled(thread_task.scope, now, &until, true)) {
            *idx = n + 1;
            break;
        }
        uint32_t count = 0, pick = n;
        for (uint32_t i = 0; i < n; i++) {
            bhop_op *o = ops[i];
            bool ready = false;
            switch (o->kind) {
            case OP_JOIN: ready = ((WinTask *)o->obj)->done; break;
            case OP_AFTER: {
                int64_t end = win_after(start, o->arg);
                ready = now >= end;
                if (end < until)
                    until = end;
                break;
            }
            case OP_SPSC_RECV: ready = bhop_spsc_begin_recv(o->obj) != -1; break;
            default: bhop_panic("unsupported", "unknown select operation", file, line, col);
            }
            if (ready) {
                count++;
                if (sel_next(start) % count == 0)
                    pick = i;
            }
        }
        if (pick < n) {
            bhop_op *o = ops[pick];
            if (o->kind == OP_SPSC_RECV) {
                int64_t slot = bhop_spsc_begin_recv(o->obj);
                o->status = slot < 0 ? 2 : 0;
                o->val = slot < 0 ? 0 : (uintptr_t)slot;
            } else if (o->kind == OP_JOIN) {
                o->val = (uintptr_t)((WinTask *)o->obj)->result;
                o->status = 0;
            } else {
                o->status = 1;
            }
            *idx = pick;
            break;
        }
        if (flags & 1) {
            *idx = n;
            break;
        }
        win_wait_event(now, until);
    }
    for (uint32_t i = 0; i < n; i++)
        if (ops[i]->kind == OP_SPSC_RECV)
            __atomic_fetch_sub(&((bhop_spsc *)ops[i]->obj)->waiters_active, 1, __ATOMIC_RELEASE);
        else if (ops[i]->kind == OP_JOIN)
            ((WinTask *)ops[i]->obj)->select_waiters--;
    ReleaseSRWLockExclusive(&tasks_lock);
}

void bhop_op_finish(bhop_op *o)
{
    if (o->kind == OP_JOIN)
        task_release((WinTask *)o->obj);
}
