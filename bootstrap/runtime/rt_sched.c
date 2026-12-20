/* BunnyHopper runtime subsystem: task scheduler, scopes, sync primitives, and time.
 * Included by bhop_rt.c. */

/* ---- Tasks (DESIGN.md 7.2-7.9) ------------------------------------------------------
 *
 * Each task runs on its own native thread. Every object
 * tasks share has a lock of its own (rt_lk): a scope, a task's record, a
 * channel, a mutex, a condvar, a semaphore, a `once let`, a child
 * process. A task waits only in bhop_park, which knows nothing of what is
 * waited for; every object a task may wait for keeps a list of the tasks
 * waiting for it, and whoever changes the object, a task or any other
 * thread, does so under its lock and wakes those of its waiters the
 * change concerns (bhop_unpark). A wait re-checks its condition, its
 * cancellation and its deadlines each time it wakes, and sleeps until the
 * earliest deadline: nothing spins or polls.
 *
 * Lock order (DESIGN.md 7.2): scopes, an enclosing one before one nested in it
 * (the scope tree below); then the objects: task records, channels,
 * mutexes, condvars, semaphores, `once let`s, children, of which only a
 * `select` holds more than one, in the order of their addresses; then the
 * wait locks (the poll lock before a task's pmx) and the small leaf locks (rt_exit_mx); out_lock
 * last. No lock is held across a park. */

/* A lock word: 0 free, 1 held, 2 held with threads sleeping on it. All
 * zero is free, so a `once let`, which generated code defines as zero,
 * holds one. A holder never parks: a lock is held only for a few steps,
 * so a contended one spins a little, then sleeps in the kernel (a futex
 * on Linux; elsewhere, untested, it yields the processor). */
typedef uint32_t rt_lk;

static void lk_lock_slow(rt_lk *l);

static inline void lk_lock(rt_lk *l)
{
    uint32_t z = 0;
    if (__builtin_expect(__atomic_compare_exchange_n(l, &z, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED), 1))
        return;
    lk_lock_slow(l);
}

static void lk_wake(rt_lk *l);

static inline void lk_unlock(rt_lk *l)
{
    if (__builtin_expect(__atomic_exchange_n(l, 0, __ATOMIC_RELEASE) == 2, 0))
        lk_wake(l);
}

void bhop_rt_lk_wake(rt_lk *l)
{
    lk_wake(l);
}

typedef struct bhop_scope bhop_scope;
typedef struct bhop_mtx bhop_mtx;

typedef struct bhop_wait bhop_wait;
typedef struct bhop_sel bhop_sel;

/* A task's registration on an object it waits for, on the waiting task's
 * stack. The object's list holds it under the object's lock (lk); a
 * waker may unlink it there (list null), as a condvar's notification
 * does and a mutex's or a semaphore's hand-over (grant). It is also
 * linked into the task's own list (tnext), which only the task touches,
 * so that a task stopped by a contained panic unlinks every registration
 * before its stack goes (rt_stop). A channel's queues hold registrations
 * with the operation they offer (sel, idx, buf, op). */
struct bhop_wait {
    struct bhop_wait *next, *prev;
    bhop_task *task;
    bhop_wlist *list;            /* the object's list, or null once unlinked */
    rt_lk *lk;                  /* the object's lock */
    struct bhop_wait *tnext, *tprev;
    bhop_sel *sel;               /* channel queues: the wait it belongs to */
    uint32_t idx;               /* channel queues: the operation's index in it */
    uint8_t kind;               /* RT_W_*: what a grant hands it */
    uint8_t grant;              /* RT_GRANT_*, set by the waker under lk */
    bool poisoned_ok;           /* a mutex's waiter that takes it poisoned */
    void *obj;                  /* a mutex's, semaphore's or condvar's waiter: the object */
    void *buf;                  /* a receiver's destination, a sender's value */
    bhop_op *op;                 /* select: the operation, else null */
};

enum { RT_W_PLAIN, RT_W_MUTEX, RT_W_SEM, RT_W_COND };
enum { RT_GRANT_NONE, RT_GRANT_GIVEN, RT_GRANT_REFUSED };

/* One blocking wait of a task on channels (a send, a receive or a
 * select). A counterpart completes one of its operations only by
 * claiming the wait first: done goes from 0 to that operation's index
 * plus one by compare-and-swap, once. A select registered on several
 * channels is claimed under one channel's lock while its other channels
 * may be locked by other counterparts; the swap decides which one
 * completes it. The waiting task itself decides (performs, is cancelled,
 * times out) only while it holds the locks of every object it waits
 * on, so no claim races with that. */
struct bhop_sel {
    uint32_t done;              /* atomic */
};

/* A `scope` block's record (the handle's `rt`). The scopes form a tree
 * (DESIGN.md 7.3): a scope's children are the next scope its owner
 * entered inside it (inner) and the outermost scope of each task spawned
 * into it (that task's top); the tasks spawned into it are on its list
 * (tasks). Cancellation, a contained panic and the end of a stop walk
 * only the subtree they concern. A scope's lock guards its list, live,
 * inner, its tasks' top, and its error; parent, owner, deadline, flags,
 * cdepth and root do not change. */
typedef struct rt_scope_worker rt_scope_worker;

struct rt_scope_worker {
    bhop_scope *scope;
    bhop_task *task;
    pthread_t th;
    pthread_cond_t cv;
    rt_scope_worker *next;
    rt_scope_worker *next_idle;
};

struct bhop_scope {
    rt_lk lk;
    bhop_scope *parent;          /* the owner's scope when it entered this one */
    bhop_task *owner;            /* the task that entered it */
    int64_t deadline;           /* monotonic ns; INT64_MAX: none */
    uint32_t flags;             /* 1 fail_fast */
    uint32_t live;              /* tasks spawned into it, not yet done */
    uint32_t cdepth;            /* the owner's bhop_cleanup_depth when it entered it */
    bool cancelled;             /* atomic */
    bool has_error;
    bool root;                  /* entered in cleanup code: the root of its own
                                   cancellation domain (11.3) */
    bhop_task *tasks;            /* the tasks spawned into it that have not left it */
    bhop_scope *inner;           /* the owner's next scope, entered inside this one */
    bhop_task *wpos;             /* a walk's place in tasks (scope_walk) */
    uint8_t wphase;             /* a walk's place: 0 tasks, 1 inner */
    bhop_error first_error;      /* fail_fast: the first error of a task */
    uint32_t first_trace;
    pthread_mutex_t wmx;
    bool wmx_init;
    bool stop_workers;
    size_t worker_limit;
    size_t worker_count;
    rt_scope_worker *workers;
    rt_scope_worker *idle;
};

/* A task's record (the handle's `rt`). It is freed when both the handle
 * (joined or dropped) and the thread are done with it (refs, atomic).
 * Its lock (lk) guards done, handle_gone, finishing, parked, stop_root,
 * stopping's waiters and waiters; what only the task's own thread
 * touches (cur, held, onces, regs, fdw) needs none. */
struct bhop_task {
    rt_tstate ts;               /* its state: its thread's block while it runs */
    rt_lk lk;
    pthread_cond_t cv;
    bhop_scope *cur;             /* the innermost scope its code is in */
    bhop_scope *home;            /* the scope it was spawned into (null: main) */
    bhop_task *snext, *sprev;    /* home's tasks */
    bhop_scope *top;             /* its outermost scope (home's lock; main's: its own) */
    bhop_thunk thunk;
    void *args, *result;
    size_t res_size;
    void (*res_drop)(void *);
    void (*res_free)(void *);   /* free glue of the result (DESIGN.md 7.6) */
    uint32_t refs;              /* atomic */
    bool done;                  /* atomic: its result is stored */
    bool handle_gone;           /* the handle was dropped first: the task destroys its result */
    bool handle_abandoned;      /* containment retained the handle: retain its eventual result */
    bool parked;                /* stopped for good (a contained panic) */
    bool returned;              /* its thunk returned: the result is stored */
    bool finishing;             /* returned with its handle gone, and destroying its
                                   result: not done, so a contained panic stops it */
    bool reaping;               /* stopped, and recording abandoned owners (rt_stop) */
    void *panic_res;            /* a contained task that failed: its `Panic`, which
                                   becomes its result once it is reclaimed */
    bhop_scope *reap_scopes;     /* the scopes it was in when it stopped, to free */
    bhop_scope *reap_home;       /* its home, kept for its completion */
    int killed;                 /* atomic: part of a contained panic, stops at its next safe point */
    bhop_wlist waiters;          /* `join`s and `select`s waiting for it */
    bhop_mtx *held;              /* the mutexes it holds, newest first */
    bhop_once *onces;            /* the `once let`s it is computing, newest first */
    bhop_wait *regs;             /* its registrations on objects (bhop_wait.tnext) */
    struct rt_fdwait *fdw;      /* its wait for descriptors (fd_wait), or null */
    size_t res_align;
    bhop_task *stop_root;        /* stopped: the contained task whose panic stopped it */
    uint32_t stopping;          /* atomic; a contained task that failed: tasks it stopped
                                   that have not reached a safe point yet, plus one while
                                   its panic's walk runs */
    bhop_wlist stopw;            /* a contained task that failed: the tasks it stopped,
                                   waiting for stopping to reach zero */
    jmp_buf *exit_jmp;          /* its exit (task_main), for a stop */
    uintptr_t exit_cfa;         /* task_main's frame: where the unwind of a stop ends */
    struct _Unwind_Exception unw;
    uint32_t exports;           /* atomic: calls of exported functions from C on its
                                   stack, whose C frames cannot be abandoned (13.5) */
    bool foreign;               /* a call from a thread the runtime did not start (13.6) */
    bool pinned;                /* counted in rt_pinned until it ends (11.2) */
    /* Running and parking (DESIGN.md 7.2). */
    int pstate;                 /* atomic: RT_RUNNING, RT_PARKED_THREAD or RT_NOTIFIED */
    pthread_mutex_t pmx;
};

/* The count of threads still running tasks, which the main task waits
 * to reach zero before the process ends (rt_wait_threads). */
static pthread_mutex_t rt_exit_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rt_threads_cv = PTHREAD_COND_INITIALIZER;
static pthread_once_t rt_once = PTHREAD_ONCE_INIT;
static bhop_task rt_main;
static uint32_t rt_running;     /* atomic: spawned threads neither finished nor parked */
static uint64_t rt_pinned = 1;  /* atomic: pinned tasks that have not ended, main's included */
static uint64_t rt_pinned_limit = 256;  /* atomic: runtime.set_pinned_limit (std.md 3) */

static void cpu_relax(void);



static void lk_lock_slow(rt_lk *l)
{
    for (int i = 0; i < 100; i++) {
        uint32_t z = 0;
        if (__atomic_load_n(l, __ATOMIC_RELAXED) == 0
            && __atomic_compare_exchange_n(l, &z, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return;
        cpu_relax();
    }
    /* Held: mark it contended and sleep until it is released. */
    while (__atomic_exchange_n(l, 2, __ATOMIC_ACQUIRE) != 0) {
#ifdef __linux__
        syscall(SYS_futex, l, FUTEX_WAIT_PRIVATE, 2, NULL, NULL, 0);
#else
        sched_yield();
#endif
    }
}

/* A released lock had sleepers: wakes one, which marks it contended
 * again. The word may be freed meanwhile (a scope whose last task left
 * it): a futex wake of it then wakes nothing, or a waiter that
 * re-checks. */
static void lk_wake(rt_lk *l)
{
#ifdef __linux__
    syscall(SYS_futex, l, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
#else
    (void)l;
#endif
}

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define BHOP_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define BHOP_SANITIZED 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__)
#define BHOP_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define BHOP_ASAN 1
#endif
#endif
#ifdef BHOP_ASAN
void __asan_handle_no_return(void);
/* A --sanitize build finds reads of a frame that has returned: locals
 * live in heap frames that stay poisoned after the return. The options
 * in ASAN_OPTIONS are applied after these (DESIGN.md 6). */
const char *__asan_default_options(void);
/* Each size class of a stack's heap frames holds 2^max_uar_stack_size_log
 * bytes; when one is full, every call of a function with such a frame
 * scans all of it, so a recursion deeper than it fits is quadratic. The
 * default of 2^20 fits about 8000 frames of 128 bytes, far less than a
 * 128 MiB main stack (11.1) holds; 2^23 fits a recursion 64000 deep. Its pages
 * are touched only as frames use them. */
const char *__asan_default_options(void)
{
    return "detect_stack_use_after_return=1:max_uar_stack_size_log=23";
}
#ifndef __APPLE__ /* Apple's ASan runtime does not include LeakSanitizer. */
/* @packed values can keep their only owning pointer at any byte offset.
 * Scan those graph edges too, not just machine-aligned pointer slots.
 * This broadens reachability scanning; it does not exempt allocations. */
const char *__lsan_default_options(void);
const char *__lsan_default_options(void)
{
    return "use_unaligned=1";
}
#endif
#endif
#ifdef BHOP_SANITIZED
enum { BHOP_STACK_RESERVE = 512 * 1024 };
#else
enum { BHOP_STACK_RESERVE = 64 * 1024 };
#endif
/* The maximum sizes of stacks (11.1, 11.10): a stack is one reservation
 * of its maximum, committed by the kernel page by page as it is touched.
 * A spawned task's default (BHOP_STACK_DEFAULT) and the main task's
 * (BHOP_STACK_MAIN) assume a 64-bit address space; smaller targets get
 * smaller ones. A worker thread's scheduler uses its own fixed stack
 * (BHOP_STACK_PAR); application code runs only on task stacks. */
#if UINTPTR_MAX > 0xFFFFFFFFu
enum { BHOP_STACK_DEFAULT = 64 * 1024 * 1024 };
#else
enum { BHOP_STACK_DEFAULT = 1024 * 1024 };
#endif
enum { BHOP_STACK_MIN = 64 * 1024, BHOP_STACK_PAR = 1024 * 1024 };

#if defined(__linux__) && defined(BHOP_NATIVE_STACK_GUARDS)
/* The handler runs on a separate stack. Local-exec TLS lets it classify
 * the fault using this thread's bounds without calling a TLS resolver. */
_Static_assert(ATOMIC_POINTER_LOCK_FREE == 2, "stack fault bounds must be lock-free");
static _Thread_local _Atomic uintptr_t native_guard_lo __attribute__((tls_model("local-exec")));
static _Thread_local _Atomic uintptr_t native_guard_hi __attribute__((tls_model("local-exec")));
static _Thread_local void *native_signal_stack;
static _Thread_local size_t native_signal_bytes;
static bool native_stack_handler;
/* glibc's minimum includes the space it needs for thread-local storage.
 * Resolve the symbol at runtime so executables do not depend on GLIBC_PRIVATE. */
static size_t (*native_min_stack)(const pthread_attr_t *);

static void native_stack_fault(int signo, siginfo_t *info, void *context)
{
    (void)context;
    uintptr_t addr = (uintptr_t)info->si_addr;
    if (info->si_code > 0 &&
        addr >= atomic_load_explicit(&native_guard_lo, memory_order_relaxed) &&
        addr < atomic_load_explicit(&native_guard_hi, memory_order_relaxed)) {
        static const char message[] = "fatal runtime error: stack overflow\n";
        (void)write(STDERR_FILENO, message, sizeof message - 1);
        abort();
    }
    /* Restore the default action and return to the faulting instruction,
     * so unrelated memory faults keep their original signal and address. */
    struct sigaction action = { .sa_handler = SIG_DFL };
    sigemptyset(&action.sa_mask);
    (void)sigaction(signo, &action, NULL);
}

static void install_native_stack_handler(void)
{
    struct sigaction action = { .sa_sigaction = native_stack_fault,
                               .sa_flags = SA_SIGINFO | SA_ONSTACK };
    sigemptyset(&action.sa_mask);
    const int signals[] = { SIGSEGV, SIGBUS };
    for (size_t i = 0; i < sizeof signals / sizeof signals[0]; i++) {
        struct sigaction previous;
        if (sigaction(signals[i], NULL, &previous) == 0 && previous.sa_handler == SIG_DFL &&
            sigaction(signals[i], &action, NULL) == 0)
            native_stack_handler = true;
    }
}

static bool native_altstack(size_t page)
{
    stack_t current;
    if (sigaltstack(NULL, &current) != 0)
        return false;
    if (!(current.ss_flags & SS_DISABLE))
        return true;

    size_t bytes = (size_t)SIGSTKSZ;
#ifdef AT_MINSIGSTKSZ
    size_t minimum = getauxval(AT_MINSIGSTKSZ);
    if (bytes < minimum)
        bytes = minimum;
#endif
    void *mapping = mmap(NULL, page + bytes, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (mapping == MAP_FAILED)
        return false;
    stack_t alternate = { .ss_sp = (char *)mapping + page, .ss_size = bytes };
    if (mprotect(mapping, page, PROT_NONE) != 0 || sigaltstack(&alternate, NULL) != 0) {
        munmap(mapping, page + bytes);
        return false;
    }
    native_signal_stack = mapping;
    native_signal_bytes = page + bytes;
    return true;
}

static void rt_native_stack_init(int os_main)
{
    if (os_main) {
        native_min_stack = (size_t (*)(const pthread_attr_t *))
            dlsym(RTLD_DEFAULT, "__pthread_get_minstack");
        install_native_stack_handler();
    }
    if (!native_stack_handler)
        return;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0)
        return;
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) != 0)
        return;
    void *lo;
    size_t stack_size, guard_size = 0;
    int e = pthread_attr_getstack(&attr, &lo, &stack_size);
    if (!e && !os_main)
        e = pthread_attr_getguardsize(&attr, &guard_size);
    pthread_attr_destroy(&attr);
    if (e || !stack_size || (!os_main && !guard_size))
        return;
    /* The kernel grows the main stack up to its resource limit. glibc
     * releases differ on whether a pthread guard is inside that stack's
     * reported bounds; accept the page immediately on either side. */
    uintptr_t base = (uintptr_t)lo;
    size_t remainder = base % (size_t)page;
    if (os_main && remainder)
        base += (size_t)page - remainder;
    size_t below = os_main ? (size_t)page : guard_size;
    if (base < below || !native_altstack((size_t)page))
        return;
    atomic_store_explicit(&native_guard_lo, base - below, memory_order_relaxed);
    atomic_store_explicit(&native_guard_hi, base + guard_size, memory_order_relaxed);
}

static void rt_native_stack_done(void)
{
    atomic_store_explicit(&native_guard_hi, 0, memory_order_relaxed);
    if (!native_signal_stack)
        return;
    stack_t active;
    stack_t disabled = { .ss_flags = SS_DISABLE };
    long page = sysconf(_SC_PAGESIZE);
    if (page > 0 && sigaltstack(NULL, &active) == 0 &&
        (active.ss_sp != (char *)native_signal_stack + page || sigaltstack(&disabled, NULL) == 0))
        munmap(native_signal_stack, native_signal_bytes);
}
#endif

#if !defined(__linux__) || !defined(BHOP_NATIVE_STACK_GUARDS)
/* The limit of this thread's stack, from its bounds (0: unknown), which
 * rt_stack_limit_init makes the thread's bhop_stack_limit: a task's
 * thread is made with the stack of the task's maximum. The main task
 * instead uses the operating system's main-thread stack, capped at
 * BHOP_STACK_OS_MAX since glibc reports an unlimited RLIMIT_STACK as the
 * whole gap below it. */
#define BHOP_STACK_OS_MAX BHOP_STACK_MAIN
static uintptr_t thread_stack_limit(int os_main)
{
    uintptr_t limit = 0;
#ifdef __APPLE__
    /* Darwin reports the high address rather than the low address. */
    size_t size = pthread_get_stacksize_np(pthread_self());
    uintptr_t top = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
    if (os_main && size > BHOP_STACK_OS_MAX)
        size = BHOP_STACK_OS_MAX;
    if (size > 2 * BHOP_STACK_RESERVE)
        limit = top - size + BHOP_STACK_RESERVE;
#else
    pthread_attr_t a;
    if (pthread_getattr_np(pthread_self(), &a) == 0) {
        void *lo;
        size_t size;
        if (pthread_attr_getstack(&a, &lo, &size) == 0 && size > 2 * BHOP_STACK_RESERVE) {
            uintptr_t base = (uintptr_t)lo;
            if (os_main && size > BHOP_STACK_OS_MAX)
                base += size - BHOP_STACK_OS_MAX;
            limit = base + BHOP_STACK_RESERVE;
        }
        pthread_attr_destroy(&a);
    }
#endif
    return limit;
}

#endif

static void rt_stack_limit_init(int os_main)
{
#ifdef __linux__
    if (os_main) {
        struct rlimit r;
        if (!getrlimit(RLIMIT_STACK, &r) &&
#ifdef BHOP_NATIVE_STACK_GUARDS
            r.rlim_cur != BHOP_STACK_MAIN
#else
            r.rlim_cur < BHOP_STACK_MAIN
#endif
        ) {
            r.rlim_cur = r.rlim_max < BHOP_STACK_MAIN ? r.rlim_max : BHOP_STACK_MAIN;
            (void)setrlimit(RLIMIT_STACK, &r);
        }
    }
#endif
#if defined(__linux__) && defined(BHOP_NATIVE_STACK_GUARDS)
    rt_native_stack_init(os_main);
#else
    uintptr_t limit = thread_stack_limit(os_main);
    if (limit)
        rt_limit_set(limit);
#endif
}

static void cv_init(pthread_cond_t *cv)
{
    pthread_condattr_t a;
    pthread_condattr_init(&a);
#ifndef __APPLE__
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
#endif
    pthread_cond_init(cv, &a);
    pthread_condattr_destroy(&a);
}

static void rt_init(void)
{
    cv_init(&rt_main.cv);
    pthread_mutex_init(&rt_main.pmx, NULL);
    __atomic_store_n(&rt_main.refs, 1, __ATOMIC_RELEASE);
}

/* The images of the program's `task_local var`s (BHOP_TLSEC): the linker
 * gathers them into one section, whose bounds it names. Weak: a program
 * without any has no section. On macOS (untested) ld64 names them. */
#ifdef __APPLE__
extern char bhop_tl_start[] __asm("section$start$__DATA$__bhop_tlocal");
extern char bhop_tl_end[] __asm("section$end$__DATA$__bhop_tlocal");
#else
extern char __start_bhop_tlocal[] __attribute__((weak));
extern char __stop_bhop_tlocal[] __attribute__((weak));
#define bhop_tl_start __start_bhop_tlocal
#define bhop_tl_end __stop_bhop_tlocal
#endif

/* Gives a task its `task_local var`s, a copy of their images, which hold
 * their initial values: at the images' offsets (BHOP_TL), in a block
 * aligned as the section, whose start is aligned at least as strictly. */
static void rt_tl_init(rt_tstate *ts)
{
    size_t n = (size_t)(bhop_tl_end - bhop_tl_start);
    if (!n)
        return;
    uintptr_t a = (uintptr_t)bhop_tl_start & -(uintptr_t)bhop_tl_start;
    if (a > 4096)
        a = 4096;
    if (a < sizeof(void *))
        a = sizeof(void *);
    void *b = aligned_alloc((size_t)a, (n + a - 1) / a * a);
    if (!b)
        out_of_memory("a task's `task_local var`s");
    memcpy(b, bhop_tl_start, n);
    ts->tlocal = b;
    ts->pub.tl_bias = (uintptr_t)b - (uintptr_t)bhop_tl_start;
}

/* Makes t the thread's task, and its block the thread's. */
static void rt_bind(bhop_task *t)
{
    t->ts.task = t;
    rt_tl_init(&t->ts);
    rt_ts_set(&t->ts);
}

/* The running task's record; the first caller is the main thread. */
static bhop_task *self_task(void)
{
    if (!bhop_ts()) {
        pthread_once(&rt_once, rt_init);
        rt_bind(&rt_main);
    }
    return rt_self;
}

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static int64_t add_sat(int64_t a, int64_t b)
{
    int64_t r;
    if (__builtin_add_overflow(a, b, &r))
        return b > 0 ? INT64_MAX : INT64_MIN;
    return r;
}

/* Waits on cv until `until` (monotonic ns); true when the time passed. */
static bool cv_wait_until(pthread_cond_t *cv, pthread_mutex_t *m, int64_t until)
{
    if (until < 0)
        until = 0;
#ifdef __APPLE__
    /* Darwin's absolute waits use realtime. Relative waits preserve
     * monotonic deadlines across wall-clock changes. */
    int64_t remaining = until - now_ns();
    if (remaining < 0)
        remaining = 0;
    struct timespec ts = { (time_t)(remaining / 1000000000), (long)(remaining % 1000000000) };
    return pthread_cond_timedwait_relative_np(cv, m, &ts) == ETIMEDOUT;
#else
    struct timespec ts = { (time_t)(until / 1000000000), (long)(until % 1000000000) };
    return pthread_cond_timedwait(cv, m, &ts) == ETIMEDOUT;
#endif
}

/* A wake that arrives before its park sets RT_NOTIFIED. Otherwise the
 * waiter blocks on its thread's condition variable until signalled or
 * its deadline expires. Each waiter rechecks the operation it waits for. */
static void cpu_relax(void)
{
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
}

/* How long a thread looks for work or a wake before it sleeps: it looks
 * again after each pause, for RT_SPIN_NS. A pause takes from a few
 * cycles to 160 (x86-64 since Skylake), so the bound is in time, read
 * every RT_SPIN_CLOCK looks; the first look reads no clock. */
enum { RT_SPIN_NS = 50000, RT_SPIN_CLOCK = 16 };
typedef struct {
    int64_t end;
    uint32_t n;
} rt_spin;

static bool spin_more(rt_spin *s)
{
    cpu_relax();
    if (++s->n % RT_SPIN_CLOCK)
        return true;
    int64_t now = now_ns();
    if (!s->end)
        s->end = now + RT_SPIN_NS;
    return now < s->end;
}

enum { RT_RUNNING, RT_NOTIFIED, RT_PARKED_THREAD };

static void task_main(bhop_task *t);

/* The size of a task's stack (11.1): the `stack` option (0: the default),
 * at least BHOP_STACK_MIN, rounded to pages. Software checks also need a
 * reserve for the overflow report below their limit. */
static size_t stack_bytes(uint64_t stack, size_t page, const pthread_attr_t *attr)
{
    uint64_t want = stack ? stack : BHOP_STACK_DEFAULT;
    if (want < BHOP_STACK_MIN)
        want = BHOP_STACK_MIN;
    if (want > ((uint64_t)1 << 40))
        want = (uint64_t)1 << 40;
#if defined(__linux__) && defined(BHOP_NATIVE_STACK_GUARDS)
    size_t minimum = native_min_stack ? native_min_stack(attr) : (size_t)PTHREAD_STACK_MIN;
    if (want < minimum)
        want = minimum;
#else
    (void)attr;
#ifndef BHOP_NATIVE_STACK_GUARDS
    want += BHOP_STACK_RESERVE;
#endif
#endif
    return (size_t)((want + page - 1) / page * page);
}

#ifdef __APPLE__
#define BHOP_ASM_FN(f) ".globl _" f "\n.private_extern _" f "\n_" f ":\n"
#define BHOP_ASM_END(f) ""
#elif defined(__x86_64__)
#define BHOP_ASM_FN(f) ".globl " f "\n.hidden " f "\n.type " f ", @function\n" f ":\n"
#define BHOP_ASM_END(f) ".size " f ", .-" f "\n"
#else
#define BHOP_ASM_FN(f) ".globl " f "\n.hidden " f "\n.type " f ", %function\n" f ":\n"
#define BHOP_ASM_END(f) ".size " f ", .-" f "\n"
#endif
#if defined(BHOP_STACK_TRAMP) && defined(__x86_64__)
/* The call of bhop_stack_pc from a function's stack check (bhop_rt.h):
 * the address of the check follows the return address, behind a
 * two-byte jump, relative to itself. It keeps the registers a call may
 * change, the low halves of the vector registers included, and aligns
 * the stack for the call. The stub that calls it lies outside the
 * function's unwind information, so for an unwind (a stop or a panic
 * from bhop_stack_pc) the frame names the check as its return address,
 * plus one since an unwinder looks up the byte before it, and the stack
 * pointer above the red zone the stub stepped over. */
void bhop_stack_pc(uintptr_t pc) BHOP_NOTHROW;
__asm__(".text\n"
        ".p2align 4\n"
        BHOP_ASM_FN("bhop_stack_tramp")
        ".cfi_startproc\n"
        ".cfi_def_cfa %rsp, 136\n"
        ".cfi_offset %rip, -136\n"
        "    pushq %rbp\n"
        ".cfi_def_cfa_offset 144\n"
        ".cfi_offset %rbp, -144\n"
        "    movq %rsp, %rbp\n"
        ".cfi_def_cfa_register %rbp\n"
        "    pushq %rax\n"
        "    pushq %rcx\n"
        "    pushq %rdx\n"
        "    pushq %rsi\n"
        "    pushq %rdi\n"
        "    pushq %r8\n"
        "    pushq %r9\n"
        "    pushq %r10\n"
        "    pushq %r11\n"
        "    movq 8(%rbp), %r8\n"
        "    movslq 2(%r8), %rdi\n"
        "    leaq 2(%r8,%rdi), %rdi\n"
        "    leaq 1(%rdi), %r8\n"
        "    pushq %r8\n"
        ".cfi_offset %rip, -224\n"
        "    subq $256, %rsp\n"
        "    andq $-16, %rsp\n"
        "    movaps %xmm0, 0(%rsp)\n"
        "    movaps %xmm1, 16(%rsp)\n"
        "    movaps %xmm2, 32(%rsp)\n"
        "    movaps %xmm3, 48(%rsp)\n"
        "    movaps %xmm4, 64(%rsp)\n"
        "    movaps %xmm5, 80(%rsp)\n"
        "    movaps %xmm6, 96(%rsp)\n"
        "    movaps %xmm7, 112(%rsp)\n"
        "    movaps %xmm8, 128(%rsp)\n"
        "    movaps %xmm9, 144(%rsp)\n"
        "    movaps %xmm10, 160(%rsp)\n"
        "    movaps %xmm11, 176(%rsp)\n"
        "    movaps %xmm12, 192(%rsp)\n"
        "    movaps %xmm13, 208(%rsp)\n"
        "    movaps %xmm14, 224(%rsp)\n"
        "    movaps %xmm15, 240(%rsp)\n"
        "    call bhop_stack_pc\n"
        "    movaps 0(%rsp), %xmm0\n"
        "    movaps 16(%rsp), %xmm1\n"
        "    movaps 32(%rsp), %xmm2\n"
        "    movaps 48(%rsp), %xmm3\n"
        "    movaps 64(%rsp), %xmm4\n"
        "    movaps 80(%rsp), %xmm5\n"
        "    movaps 96(%rsp), %xmm6\n"
        "    movaps 112(%rsp), %xmm7\n"
        "    movaps 128(%rsp), %xmm8\n"
        "    movaps 144(%rsp), %xmm9\n"
        "    movaps 160(%rsp), %xmm10\n"
        "    movaps 176(%rsp), %xmm11\n"
        "    movaps 192(%rsp), %xmm12\n"
        "    movaps 208(%rsp), %xmm13\n"
        "    movaps 224(%rsp), %xmm14\n"
        "    movaps 240(%rsp), %xmm15\n"
        "    leaq -72(%rbp), %rsp\n"
        ".cfi_offset %rip, -136\n"
        "    popq %r11\n"
        "    popq %r10\n"
        "    popq %r9\n"
        "    popq %r8\n"
        "    popq %rdi\n"
        "    popq %rsi\n"
        "    popq %rdx\n"
        "    popq %rcx\n"
        "    popq %rax\n"
        "    popq %rbp\n"
        ".cfi_restore %rbp\n"
        ".cfi_def_cfa %rsp, 136\n"
        "    ret\n"
        ".cfi_endproc\n"
        BHOP_ASM_END("bhop_stack_tramp"));
#elif defined(BHOP_STACK_TRAMP)
/* AArch64: untested. x18 is the platform's on macOS and is left alone. */
#ifdef __APPLE__
#define BHOP_TRAMP_X18 ""
#define BHOP_TRAMP_X18_LD ""
#define BHOP_TRAMP_SLOW "    bl _bhop_stack_slow\n"
#else
#define BHOP_TRAMP_X18 "    str x18, [sp, #144]\n"
#define BHOP_TRAMP_X18_LD "    ldr x18, [sp, #144]\n"
#define BHOP_TRAMP_SLOW "    bl bhop_stack_slow\n"
#endif
__asm__(".text\n"
        ".p2align 2\n"
        BHOP_ASM_FN("bhop_stack_tramp")
        ".cfi_startproc\n"
        "    stp x29, x30, [sp, #-16]!\n"
        ".cfi_def_cfa_offset 16\n"
        ".cfi_offset x29, -16\n"
        ".cfi_offset x30, -8\n"
        "    mov x29, sp\n"
        ".cfi_def_cfa_register x29\n"
        "    sub sp, sp, #672\n"
        "    stp x0, x1, [sp, #0]\n"
        "    stp x2, x3, [sp, #16]\n"
        "    stp x4, x5, [sp, #32]\n"
        "    stp x6, x7, [sp, #48]\n"
        "    stp x8, x9, [sp, #64]\n"
        "    stp x10, x11, [sp, #80]\n"
        "    stp x12, x13, [sp, #96]\n"
        "    stp x14, x15, [sp, #112]\n"
        "    stp x16, x17, [sp, #128]\n"
        BHOP_TRAMP_X18
        "    stp q0, q1, [sp, #160]\n"
        "    stp q2, q3, [sp, #192]\n"
        "    stp q4, q5, [sp, #224]\n"
        "    stp q6, q7, [sp, #256]\n"
        "    stp q8, q9, [sp, #288]\n"
        "    stp q10, q11, [sp, #320]\n"
        "    stp q12, q13, [sp, #352]\n"
        "    stp q14, q15, [sp, #384]\n"
        "    stp q16, q17, [sp, #416]\n"
        "    stp q18, q19, [sp, #448]\n"
        "    stp q20, q21, [sp, #480]\n"
        "    stp q22, q23, [sp, #512]\n"
        "    stp q24, q25, [sp, #544]\n"
        "    stp q26, q27, [sp, #576]\n"
        "    stp q28, q29, [sp, #608]\n"
        "    stp q30, q31, [sp, #640]\n"
        "    ldp x0, x1, [x29, #16]\n"
        "    ldp x2, x3, [x29, #32]\n"
        BHOP_TRAMP_SLOW
        "    ldp q0, q1, [sp, #160]\n"
        "    ldp q2, q3, [sp, #192]\n"
        "    ldp q4, q5, [sp, #224]\n"
        "    ldp q6, q7, [sp, #256]\n"
        "    ldp q8, q9, [sp, #288]\n"
        "    ldp q10, q11, [sp, #320]\n"
        "    ldp q12, q13, [sp, #352]\n"
        "    ldp q14, q15, [sp, #384]\n"
        "    ldp q16, q17, [sp, #416]\n"
        "    ldp q18, q19, [sp, #448]\n"
        "    ldp q20, q21, [sp, #480]\n"
        "    ldp q22, q23, [sp, #512]\n"
        "    ldp q24, q25, [sp, #544]\n"
        "    ldp q26, q27, [sp, #576]\n"
        "    ldp q28, q29, [sp, #608]\n"
        "    ldp q30, q31, [sp, #640]\n"
        "    ldp x0, x1, [sp, #0]\n"
        "    ldp x2, x3, [sp, #16]\n"
        "    ldp x4, x5, [sp, #32]\n"
        "    ldp x6, x7, [sp, #48]\n"
        "    ldp x8, x9, [sp, #64]\n"
        "    ldp x10, x11, [sp, #80]\n"
        "    ldp x12, x13, [sp, #96]\n"
        "    ldp x14, x15, [sp, #112]\n"
        "    ldp x16, x17, [sp, #128]\n"
        BHOP_TRAMP_X18_LD
        "    mov sp, x29\n"
        ".cfi_def_cfa_register sp\n"
        "    ldp x29, x30, [sp], #16\n"
        ".cfi_def_cfa_offset 0\n"
        ".cfi_restore x29\n"
        ".cfi_restore x30\n"
        "    ret\n"
        ".cfi_endproc\n"
        BHOP_ASM_END("bhop_stack_tramp"));
#endif

static struct {
    pthread_mutex_t mx;         /* the records and their free list */
    struct rt_prec **chunks;    /* the records, RT_PREC_CHUNK a chunk, never freed */
    uint32_t nchunks, len;
    uint32_t free;              /* the free list, through rt_prec.next: an index plus one */
    int fd;                     /* the epoll or kqueue descriptor */
    pthread_once_t once;
} rt_poll = { .mx = PTHREAD_MUTEX_INITIALIZER, .fd = -1, .once = PTHREAD_ONCE_INIT };
static void park_thread(bhop_task *t, int64_t until)
{
    /* A wake that comes soon, as a worker ending a short task sends,
     * spares the thread a sleep and its waker the system call. A wait for
     * a descriptor does not spin: its wake comes from outside, often from
     * a process the spin would keep off this processor. */
    rt_spin sp = { 0, 0 };
    while (!t->fdw && spin_more(&sp)) {
        int s = RT_NOTIFIED;
        if (__atomic_load_n(&t->pstate, __ATOMIC_RELAXED) == RT_NOTIFIED
            && __atomic_compare_exchange_n(&t->pstate, &s, RT_RUNNING, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return;
    }

    pthread_mutex_lock(&t->pmx);
    int s = RT_RUNNING;
    if (__atomic_compare_exchange_n(&t->pstate, &s, RT_PARKED_THREAD, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        /* bhop_unpark makes it RT_RUNNING under pmx. */
        while (__atomic_load_n(&t->pstate, __ATOMIC_ACQUIRE) == RT_PARKED_THREAD) {
            if (until == INT64_MAX) {
                pthread_cond_wait(&t->cv, &t->pmx);
            } else if (cv_wait_until(&t->cv, &t->pmx, until)) {
                __atomic_store_n(&t->pstate, RT_RUNNING, __ATOMIC_RELEASE);
                break;
            }
        }
    } else {
        __atomic_store_n(&t->pstate, RT_RUNNING, __ATOMIC_RELEASE);     /* notified */
    }
    pthread_mutex_unlock(&t->pmx);

}

BHOP_RT_WEAK void bhop_park(int64_t until)
{
    bhop_task *t = rt_self;
    if (!t)
        return;
    int s = RT_NOTIFIED;
    if (__atomic_compare_exchange_n(&t->pstate, &s, RT_RUNNING, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    if (until != INT64_MAX && until <= now_ns())
        return;
    park_thread(t, until);
}

BHOP_RT_WEAK void bhop_unpark(void *task)
{
    bhop_task *t = task;
    for (;;) {
        int s = __atomic_load_n(&t->pstate, __ATOMIC_ACQUIRE);
        if (s == RT_NOTIFIED)
            return;
        if (s != RT_PARKED_THREAD) {
            if (__atomic_compare_exchange_n(&t->pstate, &s, RT_NOTIFIED, false, __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE))
                return;
            continue;
        }
        if (s == RT_PARKED_THREAD) {
            /* The parked thread leaves only with pmx, after this. */
            pthread_mutex_lock(&t->pmx);
            bool woke = __atomic_compare_exchange_n(&t->pstate, &s, RT_RUNNING, false, __ATOMIC_ACQ_REL,
                                                    __ATOMIC_ACQUIRE);
            if (woke)
                pthread_cond_signal(&t->cv);
            pthread_mutex_unlock(&t->pmx);
            if (woke)
                return;
            continue;
        }
    }
}

/* Appends w for the running task t to l (a queue: first come, first
 * served), whose object's lock lk is held. */
static void wl_add(bhop_wlist *l, bhop_wait *w, bhop_task *t, rt_lk *lk)
{
    w->task = t;
    w->list = l;
    w->lk = lk;
    w->kind = RT_W_PLAIN;
    w->grant = RT_GRANT_NONE;
    w->next = NULL;
    w->prev = l->tail;
    if (l->tail)
        l->tail->next = w;
    else
        l->head = w;
    l->tail = w;
    w->tprev = NULL;
    w->tnext = t->regs;
    if (t->regs)
        t->regs->tprev = w;
    t->regs = w;
}

/* Takes w off its object's list; the object's lock held. The task's own
 * list keeps it until the task deletes it (wl_del). */
static void wl_unlink(bhop_wait *w)
{
    bhop_wlist *l = w->list;
    if (!l)
        return;
    if (w->prev)
        w->prev->next = w->next;
    else
        l->head = w->next;
    if (w->next)
        w->next->prev = w->prev;
    else
        l->tail = w->prev;
    w->list = NULL;
}

/* Deletes the running task's registration w; the object's lock held. */
static void wl_del(bhop_wait *w)
{
    wl_unlink(w);
    bhop_task *t = w->task;
    if (w->tprev)
        w->tprev->tnext = w->tnext;
    else
        t->regs = w->tnext;
    if (w->tnext)
        w->tnext->tprev = w->tprev;
}

/* Wakes every task waiting on l; its object's lock held, which keeps
 * the registrations, and their tasks, from going. */
static void wl_wake(bhop_wlist *l)
{
    for (bhop_wait *w = l->head; w; w = w->next)
        bhop_unpark(w->task);
}

static bool rt_killed(bhop_task *t)
{
    return __atomic_load_n(&t->killed, __ATOMIC_ACQUIRE) != 0;
}

static void release_held(bhop_task *x);
static void task_unref(bhop_task *t);

#include "rt_frame.c"

BHOP_RT_WEAK void bhop_frec_ref(void *p)
{
    bhop_ref_reap(*(void **)p);
}

/* Frees the frame records of frames below lim, the CFA of the frame the
 * unwind has reached: the records of that frame and of the frames it
 * called. The stack grows down and the chain is newest first. */
static void rt_free_frecs(uintptr_t lim)
{
    while (bhop_frecs && (uintptr_t)bhop_frecs->frame < lim) {
        bhop_frec *r = bhop_frecs;
        bhop_frecs = r->next;
        r->free(r);
    }
}

/* The stop function of a stopped task's unwind: every frame below
 * task_main has run its cleanups when the unwind reaches task_main's
 * frame, which leaves through the jmp_buf. */
static _Unwind_Reason_Code rt_unwind_stop(int version, _Unwind_Action actions,
                                          _Unwind_Exception_Class cls,
                                          struct _Unwind_Exception *e,
                                          struct _Unwind_Context *ctx, void *arg)
{
    (void)version;
    (void)cls;
    (void)e;
    bhop_task *t = arg;
    uintptr_t cfa = _Unwind_GetCFA(ctx);
    bool end = (actions & _UA_END_OF_STACK) || cfa >= t->exit_cfa;
    rt_free_frecs(end ? UINTPTR_MAX : cfa);
    if (end)
        longjmp(*t->exit_jmp, 1);
    return _URC_NO_REASON;
}

/* Leaves the stopped task's thread by unwinding its stack to task_main,
 * which runs the cleanup of every generated frame (DESIGN.md 7.6). */
static _Noreturn __attribute__((noinline)) void rt_unwind_exit(bhop_task *t)
{
    memset(&t->unw, 0, sizeof t->unw);
    t->unw.exception_class = 0x42484f5053544f50ull;     /* "BHOPSTOP" */
#ifdef BHOP_ASAN
    __asan_handle_no_return();
#endif
    _Unwind_ForcedUnwind(&t->unw, rt_unwind_stop, t);
    /* A frame without unwind information: leave without its cleanups,
     * but with what the records hold. */
    rt_free_frecs(UINTPTR_MAX);
    longjmp(*t->exit_jmp, 1);
}

/* Stops task t for good, at a safe point, holding no lock: it is part of
 * a contained panic. Nothing of it is unwound and no `drop` runs. It
 * releases the mutexes it holds, poisoned, poisons the `once let`s it is
 * computing, and unlinks its registrations; then it waits until every
 * task the same panic stopped has reached a safe point, since those may
 * still use its stack (a task nested in it borrows from it), and leaves
 * its thread through task_main's jmp_buf, which frees the stack. Its
 * record stays while its handle does; a join of it panics with
 * `task-stopped` (DESIGN.md 7.6). */
static void rt_root_complete(bhop_task *a);
static void rt_leave_home(bhop_task *t);
static void park_thread(bhop_task *t, int64_t until);
static void poison_onces(bhop_task *t);
static void reg_abandon(bhop_wait *w);

/* A thread that ran tasks is done with them (rt_wait_threads). */
static void running_dec(void)
{
    if (__atomic_sub_fetch(&rt_running, 1, __ATOMIC_ACQ_REL) == 0) {
        pthread_mutex_lock(&rt_exit_mx);
        pthread_cond_broadcast(&rt_threads_cv);
        pthread_mutex_unlock(&rt_exit_mx);
    }
}

/* Parks the task for good, counted out of rt_running. */
static _Noreturn void park_forever_task(bhop_task *t)
{
    if (t != &rt_main && !t->foreign)
        running_dec();
    for (;;) {
        bhop_park(INT64_MAX);
    }
}

/* One task the panic of the contained task a stopped has reached its
 * safe point; the last one wakes them all (a's stopw). */
static void stop_done(bhop_task *a)
{
    lk_lock(&a->lk);
    if (__atomic_sub_fetch(&a->stopping, 1, __ATOMIC_ACQ_REL) == 0)
        wl_wake(&a->stopw);
    lk_unlock(&a->lk);
}

struct rt_fdwait;
static void fdwait_end(struct rt_fdwait *fw);
void bhop_rt_fdwait_end(void *fw);
static _Noreturn void rt_stop(bhop_task *t)
{
    /* Stopped inside a call from C: the C frames below cannot be
     * abandoned, so the process ends (13.5, 9.10). The panic is reported. */
    if (__atomic_load_n(&t->exports, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&out_lock);
        fflush(stdout);
        _Exit(101);
    }
    release_held(t);
    poison_onces(t);
    while (t->regs) {
        bhop_wait *w = t->regs;
        rt_lk *lk = w->lk;
        lk_lock(lk);
        reg_abandon(w);
        wl_del(w);
        lk_unlock(lk);
    }
    if (t->fdw) {
        bhop_rt_fdwait_end(t->fdw);
        t->fdw = NULL;
    }
    lk_lock(&t->lk);
    bool first = !t->parked;
    t->parked = true;
    bhop_task *root = t->stop_root;
    lk_unlock(&t->lk);
    if (first && root)
        stop_done(root);
    if (t == &rt_main || !t->exit_jmp || !root || t->reaping)
        park_forever_task(t);
    lk_lock(&root->lk);
    if (__atomic_load_n(&root->stopping, __ATOMIC_ACQUIRE)) {
        bhop_wait w;
        wl_add(&root->stopw, &w, t, &root->lk);
        while (__atomic_load_n(&root->stopping, __ATOMIC_ACQUIRE)) {
            lk_unlock(&root->lk);
            bhop_park(INT64_MAX);
            lk_lock(&root->lk);
        }
        wl_del(&w);
    }
    lk_unlock(&root->lk);
    task_unref(root);               /* the reference the stop took */
    /* Every task in the failure has reached a safe point. Record the
     * abandoned owners while their frames are valid, without releasing
     * values or running user cleanup. No safe point stops this unwind
     * again; the detached scopes are reclaimed on the clean stack. */
    t->reaping = true;
    __atomic_store_n(&t->killed, 0, __ATOMIC_RELEASE);
    t->reap_home = t->home;
    t->reap_scopes = t->cur != t->home ? t->cur : NULL;
    t->cur = t->home = NULL;
    /* Destruction worklists may name partial values. Retain their known
     * allocations and active representations without following fields. */
    rt_abandon_active();
    bhop_reaping = 1;
    rt_unwind_exit(t);
}

static _Noreturn void park_forever(void)
{
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
    pthread_mutex_lock(&m);
    for (;;)
        pthread_cond_wait(&cv, &m);
}

static void rt_safe_point(void)
{
    bhop_task *t = rt_self;
    if (t && rt_killed(t))
        rt_stop(t);
}

/* A task on a worker goes to the end of its worker's queue; one that
 * owns its thread, or must keep it (C frames under it), gives up the CPU
 * to any ready thread. Then it checks for a stop (11.1). */
BHOP_RT_WEAK void bhop_yield(void)
{
    rt_safe_point();
    sched_yield();
    rt_safe_point();
}

BHOP_RT_WEAK void bhop_set_pinned_limit(uint64_t n)
{
    __atomic_store_n(&rt_pinned_limit, n, __ATOMIC_RELEASE);
}

static void rt_wait_threads(void)
{
    if (rt_self && rt_self != &rt_main)
        return;
    pthread_mutex_lock(&rt_exit_mx);
    while (__atomic_load_n(&rt_running, __ATOMIC_ACQUIRE))
        pthread_cond_wait(&rt_threads_cv, &rt_exit_mx);
    pthread_mutex_unlock(&rt_exit_mx);
}

/* Blocks the task until something wakes it or `until` (INT64_MAX: no
 * limit) passes. lk, the lock of the object it waits on (or null), is
 * held before and after and released meanwhile: a wake given under it
 * after the caller looked at its condition is not lost (bhop_park).
 * Callers loop on their condition. */
static void rt_wait(bhop_task *t, int64_t until, rt_lk *lk)
{
    if (lk)
        lk_unlock(lk);
    /* Stopped before it began to wait: the signal that stopped it has
     * already been given. */
    if (rt_killed(t))
        rt_stop(t);
    bhop_park(until);
    if (rt_killed(t))
        rt_stop(t);
    if (lk)
        lk_lock(lk);
}

/* Whether the code task t runs is cancelled (11.3): a scope from its
 * innermost up through the tasks that enclose it is cancelled or past its
 * deadline. A scope entered in cleanup code is the root of its own domain,
 * and the walk ends there. With blocking, for a blocking operation, cleanup
 * code is not cancelled by the scopes outside it: the walk stops at a
 * scope of t's that was entered at a lower cleanup depth, or at the
 * task's home while t runs cleanup code (11.3). Lowers *until to the
 * earliest deadline still to come. It takes no lock: the scopes on the
 * chain stay while t is in them, and what it reads of them does not
 * change, except the flag. */
static bool rt_cancelled_in(bhop_task *t, int64_t *until, bool blocking)
{
    uint32_t d = bhop_cleanup_depth;
    int64_t now = 0;
    bool have_now = false;
    for (bhop_scope *s = t->cur; s; s = s->parent) {
        if (blocking && (s->owner == t ? s->cdepth < d : d > 0))
            return false;
        if (__atomic_load_n(&s->cancelled, __ATOMIC_ACQUIRE))
            return true;
        if (s->deadline != INT64_MAX) {
            if (!have_now) {
                now = now_ns();
                have_now = true;
            }
            if (now >= s->deadline)
                return true;
            if (until && s->deadline < *until)
                *until = s->deadline;
        }
        if (s->root)
            break;
    }
    return false;
}

/* Whether a blocking operation of task t is cancelled. */
static bool rt_cancelled(bhop_task *t, int64_t *until)
{
    return rt_cancelled_in(t, until, true);
}

void *bhop_rt_self_task(void) { return self_task(); }
bool bhop_rt_cancelled(void *t, int64_t *until) { return rt_cancelled((bhop_task *)t, until); }
void bhop_rt_wait(void *t, int64_t until, rt_lk *lk) { rt_wait((bhop_task *)t, until, lk); }
void bhop_rt_task_set_fdw(void *t, void *fdw) { ((bhop_task *)t)->fdw = (struct rt_fdwait *)fdw; }

static void *aligned_copy(const void *p, size_t size, size_t align)
{
    if (align < sizeof(void *))
        align = sizeof(void *);
    size_t bytes = (size ? size : 1) + align - 1;
    void *q = aligned_alloc(align, bytes / align * align);
    if (!q)
        out_of_memory("starting a task");
    if (p && size)
        memcpy(q, p, size);
    return q;
}

/* Linked native objects can have distinct initializer images. Keep their
 * instances on the task so a suspended task can resume on another worker. */
BHOP_RT_WEAK void *bhop_native_task_locals(const void *image, size_t size, size_t align)
{
    rt_tstate *ts = rt_ts();
    if (!ts) {
        (void)self_task();
        ts = rt_ts();
    }
    return native_locals_get(&ts->native_locals, image, size, align);
}

/* Small arguments and results share the task record allocation. */
enum { RT_REC_INLINE = 128 };
#define RT_REC_BYTES ((sizeof(bhop_task) + RT_REC_INLINE + 63) & ~(size_t)63)
/* A record, zeroed; `what` names the cause of a failure. */
static bhop_task *task_alloc(const char *what)
{
    bhop_task *t = aligned_alloc(64, RT_REC_BYTES);
    if (!t)
        out_of_memory(what);
    memset(t, 0, sizeof *t);
    return t;
}

/* Room for `size` bytes aligned to `align` in t's inline space from *at,
 * or, when it has none left, a block of their own (aligned_copy); p's
 * bytes are copied there unless p is null. */
static void *task_part(bhop_task *t, size_t *at, const void *p, size_t size, size_t align)
{
    if (align < sizeof(void *))
        align = sizeof(void *);
    size_t o = (*at + align - 1) & ~(align - 1);
    if (align > 64 || o + (size ? size : 1) > RT_REC_BYTES)
        return aligned_copy(p, size, align);
    *at = o + size;
    void *q = (char *)t + o;
    if (p && size)
        memcpy(q, p, size);
    return q;
}

/* Whether p, a part of t, lies in t's inline space (task_part). */
static bool task_inline(const bhop_task *t, const void *p)
{
    return (const char *)p >= (const char *)t && (const char *)p < (const char *)t + RT_REC_BYTES;
}

/* Frees record t and its parts. */
static void task_free(bhop_task *t)
{
    pthread_cond_destroy(&t->cv);
    pthread_mutex_destroy(&t->pmx);
    if (!task_inline(t, t->args))
        free(t->args);
    if (!task_inline(t, t->result))
        free(t->result);
    free(t->panic_res);
    free(t);
}

/* One reference to the record fewer. */
static void task_unref(bhop_task *t)
{
    if (__atomic_sub_fetch(&t->refs, 1, __ATOMIC_ACQ_REL))
        return;
    task_free(t);
}

/* Task t leaves its home scope s: off its list, and one task fewer for
 * the scope's owner to wait for. The scope may be freed as soon as its
 * lock is released, so nothing of it is touched after this. */
static void rt_leave(bhop_scope *s, bhop_task *t)
{
    lk_lock(&s->lk);
    if (t->sprev)
        t->sprev->snext = t->snext;
    else
        s->tasks = t->snext;
    if (t->snext)
        t->snext->sprev = t->sprev;
    t->snext = t->sprev = NULL;
    if (--s->live == 0)
        bhop_unpark(s->owner);
    lk_unlock(&s->lk);
}

/* A pinned task that ends, completed or stopped, no longer counts toward
 * the limit (11.2). */
static void rt_unpin(bhop_task *t)
{
    if (t->pinned) {
        t->pinned = false;
        __atomic_sub_fetch(&rt_pinned, 1, __ATOMIC_ACQ_REL);
    }
}

/* The task's result is stored: destroys the result when the handle is
 * gone, then marks the task done and wakes its joiners in one hold of
 * its lock, then counts it out of its scope. Until then it is not done:
 * a contained panic stops it while it destroys its result (11.2, 9.10). */
static void task_complete(bhop_task *t)
{
    lk_lock(&t->lk);
    /* Looked at under the lock a contained panic marks it under: a task
     * it marked is not done, but reaches its stop. */
    if (rt_killed(t)) {
        lk_unlock(&t->lk);
        rt_stop(t);
    }
    if (t->handle_gone && t->res_drop) {
        t->finishing = true;
        lk_unlock(&t->lk);
        t->res_drop(t->result);
        lk_lock(&t->lk);
        /* Destroyed whole: a stop now leaves nothing half destroyed
         * and no result for rt_reap_finish to free. */
        t->finishing = false;
        t->res_free = NULL;
        if (rt_killed(t)) {
            lk_unlock(&t->lk);
            rt_stop(t);
        }
    }
    if (t->handle_abandoned && t->res_free) {
        /* No user code: publish the abandoned result's roots before done.
         * Walk without the task lock: nested Task values may lead back
         * here through aliased Error payloads. handle_abandoned is already
         * set, so another visit cannot start a second traversal. */
        lk_unlock(&t->lk);
        int saved = bhop_reaping;
        bhop_reaping = 1;
        t->res_free(t->result);
        bhop_reaping = saved;
        lk_lock(&t->lk);
        if (rt_killed(t)) {
            lk_unlock(&t->lk);
            rt_stop(t);
        }
    }
    __atomic_store_n(&t->done, true, __ATOMIC_RELEASE);
    wl_wake(&t->waiters);
    lk_unlock(&t->lk);
    rt_unpin(t);
    rt_leave(t->home, t);
}

/* A stopped task other than a contained task whose panic it was leaves
 * its home once its abandonment is recorded (rt_reap_finish); the
 * home's owner, stopped too, frees the home only after that. */
static void rt_leave_home(bhop_task *t)
{
    if (t->stop_root == t || !t->reap_home)
        return;
    bhop_scope *s = t->reap_home;
    t->reap_home = NULL;
    rt_leave(s, t);
}

/* Whether task t was stopped by a contained panic other than its own,
 * so that it never completes (9.10); t's lock held. The contained task
 * whose panic it was completes with the `Panic`. */
static bool task_stopped(const bhop_task *t)
{
    return !__atomic_load_n(&t->done, __ATOMIC_ACQUIRE) && t->stop_root && t->stop_root != t;
}

void bhop_thunk_copies(void)
{
    if (!bhop_reaping)
        bhop_reap_misuse();
    bhop_task *t = rt_self;
    t->thunk(t->args, NULL, BHOP_THUNK_COPIES);
}

/* The task's code, then its completion; a task stopped by a contained
 * panic unwinds its frames, running their cleanups, to task_main
 * (rt_stop), which finishes its reclamation (DESIGN.md 7.6). */
static __attribute__((noinline)) void task_run(bhop_task *t, void *res)
{
    t->thunk(t->args, res, NULL);
    t->returned = true;
    if (rt_killed(t))
        rt_stop(t);
    task_complete(t);
    /* Its buffers go with it too (they are kept between destructions
     * only to be reused). */
    rt_thread_free();
}

/* A contained task whose panic stopped it, once reclaimed: its result
 * becomes the `Panic` (rt_contained_panic), and it completes. */
static void rt_root_complete(bhop_task *a)
{
    if (a->stop_root != a || !a->panic_res)
        return;
    if (!task_inline(a, a->result))
        free(a->result);
    a->result = a->panic_res;
    a->panic_res = NULL;
    a->home = a->reap_home;
    task_complete(a);
    a->home = NULL;
}

static void scope_unlink(bhop_task *t, bhop_scope *s, bhop_scope *home);

/* Finish abandonment on task_main's clean stack. Language-owned payloads
 * are retained; only scopes, worklists and other runtime bookkeeping are
 * reclaimed. No deferred user destruction is permitted here. */
static void scope_stop_workers(bhop_scope *s);

static void rt_reap_finish(bhop_task *t)
{
    bhop_reaping = 1;
    rt_ts()->abandon_guards = NULL;
    bhop_frames.len = 0;
    bhop_drops.len = bhop_drops.depth = 0;
    rt_nboxes = 0;
    /* A result being destroyed when the task stopped (task_complete) is
     * half destroyed: what is left of it leaks. */
    if (t->returned && !t->finishing && t->res_free)
        t->res_free(t->result);
    /* The scopes it was in are freed once every task spawned into them
     * has left them: a task that has finished, or one stopped too, once
     * its own reclamation is over (rt_leave_home). */
    for (bhop_scope *s = t->reap_scopes, *next; s && s != t->reap_home; s = next) {
        next = s->parent;
        lk_lock(&s->lk);
        while (s->live) {
            lk_unlock(&s->lk);
            bhop_park(INT64_MAX);
            lk_lock(&s->lk);
        }
        lk_unlock(&s->lk);
        scope_unlink(t, s, t->reap_home);
        bool err = s->has_error;
        bhop_error e = s->first_error;
        scope_stop_workers(s);
        free(s);
        if (err)
            bhop_error_reap(&e);
    }
    t->reap_scopes = NULL;
    bhop_reaping = 0;
    rt_unpin(t);
    rt_root_complete(t);
    rt_leave_home(t);
    rt_thread_free();
    t->reaping = false;
}

/* A task's outermost frame, on its stack on a worker (rt_fiber_main) or
 * on its own thread (task_thread): the unwind of a stop ends here. It
 * returns once it has dropped the task's reference to its record, which
 * may then be gone. */
static __attribute__((noinline)) void task_main(bhop_task *t)
{
    jmp_buf jb;
    t->exit_jmp = &jb;
    t->exit_cfa = (uintptr_t)__builtin_frame_address(0);
    void *res = t->result;
    if (setjmp(jb) == 0) {
        task_run(t, res);
    } else {
        /* Stopped, and its frames unwound (rt_stop). */
        rt_reap_finish(t);
        t->exit_jmp = NULL;
    }
    task_unref(t);
    running_dec();
}

static void scope_stop_workers(bhop_scope *s);

/* A pinned or one-shot task's thread (11.1), which runs nothing else. */
static void *task_thread(void *p)
{
    bhop_task *t = p;
    rt_bind(t);
    rt_stack_limit_init(0);
    task_main(t);
    rt_ts_set(NULL);
#if defined(__linux__) && defined(BHOP_NATIVE_STACK_GUARDS)
    rt_native_stack_done();
#endif
    return NULL;
}

/* A scope-local reusable worker thread (11.1): runs one task to completion
 * (including full task-local and panic cleanup), then parks on its scope's
 * idle list until assigned another task or stopped at scope exit. */
static void *scope_worker_thread(void *p)
{
    rt_scope_worker *w = p;
    bhop_scope *s = w->scope;
#if defined(__linux__) && defined(BHOP_NATIVE_STACK_GUARDS)
    rt_native_stack_init(0);
#else
    uintptr_t slimit = thread_stack_limit(0);
#endif
    pthread_mutex_lock(&s->wmx);
    for (;;) {
        bhop_task *t = w->task;
        w->task = NULL;
        pthread_mutex_unlock(&s->wmx);
        rt_bind(t);
#if !(defined(__linux__) && defined(BHOP_NATIVE_STACK_GUARDS))
        if (slimit)
            rt_limit_set(slimit);
#endif
        task_main(t);
        rt_ts_set(NULL);
        pthread_mutex_lock(&s->wmx);
        if (s->stop_workers)
            break;
        w->next_idle = s->idle;
        s->idle = w;
        while (!w->task && !s->stop_workers)
            pthread_cond_wait(&w->cv, &s->wmx);
        if (s->stop_workers)
            break;
    }
    pthread_mutex_unlock(&s->wmx);
#if defined(__linux__) && defined(BHOP_NATIVE_STACK_GUARDS)
    rt_native_stack_done();
#endif
    return NULL;
}

static bool scope_assign_worker(bhop_scope *s, bhop_task *t, uint64_t stack, bool pinned)
{
    if (pinned || stack != 0)
        return false;
    if (!s->wmx_init) {
        if (!s->worker_limit) {
            s->worker_limit = bhop_available_parallelism();
            return false;
        }
        pthread_mutex_init(&s->wmx, NULL);
        s->wmx_init = true;
    }
    pthread_mutex_lock(&s->wmx);
    rt_scope_worker *w = s->idle;
    if (w) {
        s->idle = w->next_idle;
        w->next_idle = NULL;
        w->task = t;
        pthread_cond_signal(&w->cv);
        pthread_mutex_unlock(&s->wmx);
        return true;
    }
    if (s->stop_workers || s->worker_count >= s->worker_limit) {
        pthread_mutex_unlock(&s->wmx);
        return false;
    }
    w = calloc(1, sizeof *w);
    if (!w) {
        pthread_mutex_unlock(&s->wmx);
        return false;
    }
    w->scope = s;
    w->task = t;
    pthread_cond_init(&w->cv, NULL);
    pthread_attr_t a;
    pthread_attr_init(&a);
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    int e = 0;
#ifdef BHOP_NATIVE_STACK_GUARDS
    e = pthread_attr_setguardsize(&a, page);
#endif
    if (!e)
        e = pthread_attr_setstacksize(&a, stack_bytes(0, page, &a));
    if (e != 0 || pthread_create(&w->th, &a, scope_worker_thread, w) != 0) {
        pthread_attr_destroy(&a);
        pthread_cond_destroy(&w->cv);
        free(w);
        pthread_mutex_unlock(&s->wmx);
        return false;
    }
    pthread_attr_destroy(&a);
    w->next = s->workers;
    s->workers = w;
    s->worker_count++;
    pthread_mutex_unlock(&s->wmx);
    return true;
}

static void scope_stop_workers(bhop_scope *s)
{
    if (!s->wmx_init)
        return;
    pthread_mutex_lock(&s->wmx);
    s->stop_workers = true;
    for (rt_scope_worker *w = s->workers; w; w = w->next)
        pthread_cond_signal(&w->cv);
    rt_scope_worker *list = s->workers;
    s->workers = NULL;
    s->idle = NULL;
    pthread_mutex_unlock(&s->wmx);
    while (list) {
        rt_scope_worker *next = list->next;
        pthread_join(list->th, NULL);
        pthread_cond_destroy(&list->cv);
        free(list);
        list = next;
    }
    pthread_mutex_destroy(&s->wmx);
    s->wmx_init = false;
}

/* ---- Calls from C (13.5, 13.6) -------------------------------------------------------
 *
 * An exported function's C entry point, the symbol `@export` names, runs between
 * bhop_export_enter and bhop_export_leave. On a thread the runtime manages,
 * the call runs in its task, which counts it (bhop_task.exports): a panic
 * in the task, or in the contained task it is nested in, cannot abandon
 * the C frames below, and ends the process. On another thread, the call
 * attaches the thread as a new task in the root scope, and detaches it
 * on return. A call from C that a
 * task's BunnyHopper code called leaves the call into C for the callback's
 * time and enters it again on return (bhop_c_enter), so that the monitor
 * watches C only; enter returns 2 for that. */

BHOP_RT_WEAK int bhop_export_enter(void)
{
    bhop_task *t = rt_self;
    int attached = 0;
    if (!t) {
        pthread_once(&rt_once, rt_init);
        t = task_alloc("attaching a thread");
        cv_init(&t->cv);
        pthread_mutex_init(&t->pmx, NULL);
        __atomic_store_n(&t->refs, 1, __ATOMIC_RELEASE);
        t->foreign = true;
        rt_bind(t);
        rt_stack_limit_init(0);
        attached = 1;
    }
    __atomic_add_fetch(&t->exports, 1, __ATOMIC_ACQ_REL);
    return attached;
}

BHOP_RT_WEAK void bhop_export_leave(int attached)
{
    bhop_task *t = rt_self;
    if (attached == 1)
        rt_thread_free();
    __atomic_sub_fetch(&t->exports, 1, __ATOMIC_ACQ_REL);
    if (attached != 1)
        return;
    rt_ts_set(NULL);
    __atomic_store_n(&t->done, true, __ATOMIC_RELEASE);
    task_unref(t);
}

/* A pinned spawn that failed (11.2): its arguments are destroyed, and it
 * returns why, as BHOP_SPAWN_PINNED_LIMIT or BHOP_SPAWN_NO_THREAD. */
static uintptr_t spawn_refused(bhop_task *t, uintptr_t why)
{
    t->thunk(t->args, NULL, BHOP_THUNK_DESTROY);
    task_free(t);
    return why;
}

/* Counts a pinned task in, unless the limit is reached (11.2). */
static bool pin_take(void)
{
    uint64_t n = __atomic_load_n(&rt_pinned, __ATOMIC_ACQUIRE);
    do {
        if (n >= __atomic_load_n(&rt_pinned_limit, __ATOMIC_ACQUIRE))
            return false;
    } while (!__atomic_compare_exchange_n(&rt_pinned, &n, n + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return true;
}

BHOP_RT_WEAK uintptr_t bhop_task_spawn(bhop_thunk thunk, const void *args, size_t args_size, size_t args_align,
                         size_t res_size, size_t res_align, void (*res_drop)(void *),
                         void (*res_free)(void *), uint64_t stack, uintptr_t scope, uint32_t flags,
                         const char *file, uint32_t line, uint32_t col)
{
    bhop_task *self = self_task();
    bhop_scope *s = (bhop_scope *)scope;
    bhop_task *t = task_alloc("starting a task");
    (void)file; (void)line; (void)col;
    cv_init(&t->cv);
    pthread_mutex_init(&t->pmx, NULL);
    t->thunk = thunk;
    size_t at = sizeof *t;
    t->args = task_part(t, &at, args, args_size, args_align);
    t->result = task_part(t, &at, NULL, res_size, res_align);
    t->res_size = res_size;
    t->res_align = res_align;
    t->res_drop = res_drop;
    t->res_free = res_free;
    t->home = t->cur = s;
    t->refs = 2;
    bool pinned = (flags & BHOP_SPAWN_PINNED) != 0;
    if (pinned) {
        if (!pin_take())
            return spawn_refused(t, BHOP_SPAWN_PINNED_LIMIT);
        t->pinned = true;
    }
    __atomic_add_fetch(&rt_running, 1, __ATOMIC_ACQ_REL);
    /* The spawning task's stop is looked at under the scope's lock: a
     * contained panic's walk holds the locks of the scopes above the
     * tasks it marks, so either it finds the new task on the list or the
     * spawn finds the spawning task stopped (DESIGN.md 7.6). */
    lk_lock(&s->lk);
    if (rt_killed(self)) {
        /* Stopped: the block's values are freed with the caller's. */
        lk_unlock(&s->lk);
        rt_unpin(t);
        __atomic_sub_fetch(&rt_running, 1, __ATOMIC_ACQ_REL);
        int reaping = bhop_reaping;  /* free glue may be drop glue (DESIGN.md 7.6) */
        bhop_reaping = 1;
        thunk(t->args, NULL, BHOP_THUNK_REAP);
        bhop_reaping = reaping;
        task_free(t);
        rt_stop(self);
    }
    s->live++;
    t->snext = s->tasks;
    if (s->tasks)
        s->tasks->sprev = t;
    s->tasks = t;
    lk_unlock(&s->lk);
    if (scope_assign_worker(s, t, stack, pinned))
        return (uintptr_t)t;
    /* A thread of the task's own, with the stack of its maximum, which
     * the kernel commits as it is touched and glibc gives back when the
     * thread ends (11.10). */
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    int e = 0;
#ifdef BHOP_NATIVE_STACK_GUARDS
    e = pthread_attr_setguardsize(&a, page);
#endif
    if (!e)
        e = pthread_attr_setstacksize(&a, stack_bytes(stack, page, &a));
    pthread_t th;
    if (e != 0 || pthread_create(&th, &a, task_thread, t) != 0) {
        if (!pinned)
            out_of_memory("starting a task's thread");
        pthread_attr_destroy(&a);
        rt_unpin(t);
        running_dec();
        rt_leave(s, t);
        return spawn_refused(t, BHOP_SPAWN_NO_THREAD);
    }
    pthread_attr_destroy(&a);
    return (uintptr_t)t;
}

#define join_file (rt_ts()->join_file)
#define join_line (rt_ts()->join_line)
#define join_col (rt_ts()->join_col)

BHOP_RT_WEAK void bhop_task_join_site(const char *file, uint32_t line, uint32_t col)
{
    join_file = file;
    join_line = line;
    join_col = col;
}

static _Noreturn void task_stopped_panic(const char *file, uint32_t line, uint32_t col)
{
    bhop_panic("task-stopped", "the task was stopped by a contained panic, and has no result",
              file ? file : "<unknown>", line, col);
}

/* The handle a `join` consumed, freed if the joining task is stopped
 * while it waits (DESIGN.md 7.6). */
static void join_cleanup(bhop_task **held)
{
    if (*held && bhop_reaping)
        bhop_task_reap((uintptr_t)*held);
}

BHOP_RT_WEAK void bhop_task_join(uintptr_t task, void *out)
{
    bhop_task *self = self_task(), *t = (bhop_task *)task;
    bhop_task *held __attribute__((cleanup(join_cleanup))) = t;
    /* A task already done is joined without a lock. */
    if (!__atomic_load_n(&t->done, __ATOMIC_ACQUIRE)) {
        lk_lock(&t->lk);
        if (!__atomic_load_n(&t->done, __ATOMIC_ACQUIRE)) {
            bhop_wait w;
            wl_add(&t->waiters, &w, self, &t->lk);
            while (!__atomic_load_n(&t->done, __ATOMIC_ACQUIRE) && !task_stopped(t))
                rt_wait(self, INT64_MAX, &t->lk);
            wl_del(&w);
            if (!__atomic_load_n(&t->done, __ATOMIC_ACQUIRE)) {
                lk_unlock(&t->lk);
                /* The handle is consumed: the panic gives its reference back. */
                task_unref(t);
                held = NULL;
                task_stopped_panic(join_file, join_line, join_col);
            }
        }
        lk_unlock(&t->lk);
    }
    if (out && t->res_size)
        memcpy(out, t->result, t->res_size);
    task_unref(t);
    held = NULL;
}

/* Whether the handle's task is done; if not, the task destroys its
 * result itself (handle_gone). */
static bool task_let_go(bhop_task *t)
{
    if (__atomic_load_n(&t->done, __ATOMIC_ACQUIRE))
        return true;
    lk_lock(&t->lk);
    bool done = __atomic_load_n(&t->done, __ATOMIC_ACQUIRE);
    if (!done)
        t->handle_gone = true;
    lk_unlock(&t->lk);
    return done;
}

BHOP_RT_WEAK void bhop_task_drop(uintptr_t task)
{
    bhop_task *t = (bhop_task *)task;
    if (!t)
        return;
    if (task_let_go(t) && t->res_drop)
        t->res_drop(t->result);
    task_unref(t);
}

/* Task's free glue (DESIGN.md 7.6): the handle's reference. A result
 * already stored belongs to the stopped task that owns the handle and is
 * freed without its `drop`s; one not stored yet is the task's own, which
 * destroys it normally as it finishes (task_complete, 11.2). */
BHOP_RT_WEAK void bhop_task_reap(uintptr_t task)
{
    bhop_task *t = (bhop_task *)task;
    if (!t)
        return;
    if (!bhop_reaping) {
        bhop_task_drop(task);
        return;
    }
    /* Abandoning is not dropping. Arrange for a result still in flight
     * to enter the quarantine when published; never set handle_gone. */
    lk_lock(&t->lk);
    bool first = !t->handle_abandoned;
    t->handle_abandoned = true;
    bool done = __atomic_load_n(&t->done, __ATOMIC_ACQUIRE);
    lk_unlock(&t->lk);
    if (first && done && t->res_free)
        t->res_free(t->result);
    /* A Task embedded in an aliased Error can still be read through that
     * alias. Retain the handle reference as well as its eventual result. */
    if (first)
        rt_abandon(t);
}

BHOP_RT_WEAK bool bhop_task_wants_error(void *task)
{
    bhop_task *t = task ? task : self_task();
    return t->home && (t->home->flags & 1);
}

/* ---- The scope tree (DESIGN.md 7.3) ------------------------------------------------ */

/* Links scope s, which the running task t enters, into the tree: as the
 * inner scope of t's innermost scope of its own, or as t's top, under
 * its home's lock. The main task's top, and a foreign thread's, is in no
 * scope's subtree: no walk reads it. */
static void scope_link(bhop_task *t, bhop_scope *s)
{
    bhop_scope *p = t->cur;
    if (!p) {
        t->top = s;
        return;
    }
    lk_lock(&p->lk);
    if (p != t->home)
        p->inner = s;
    else
        t->top = s;
    lk_unlock(&p->lk);
}

/* Takes scope s of task t, whose home was `home`, out of the tree, once
 * no task is left in it. A walk inside s holds the lock of s's parent,
 * so none is once this returns, and s may be freed. */
static void scope_unlink(bhop_task *t, bhop_scope *s, bhop_scope *home)
{
    bhop_scope *p = s->parent;
    if (!p) {
        t->top = NULL;
        return;
    }
    lk_lock(&p->lk);
    if (p != home)
        p->inner = NULL;
    else
        t->top = NULL;
    lk_unlock(&p->lk);
}

/* Calls act on every task in the subtree of scope r: the tasks spawned
 * into it and into the scopes below it, depth first, each scope before
 * those below it. It holds the locks of the scopes from r down to the
 * one it is in, so no task is spawned into the part it has passed, and
 * no scope it is in leaves the tree. Its place in each scope is kept in
 * the scope, under its lock. r's own lock must not be held; the locks of
 * scopes above r may be. */
static void scope_walk(bhop_scope *r, void (*act)(bhop_task *x, void *arg), void *arg)
{
    lk_lock(&r->lk);
    bhop_scope *s = r;
    s->wpos = s->tasks;
    s->wphase = 0;
    for (;;) {
        bhop_scope *next = NULL;
        while (!next && s->wpos) {
            bhop_task *x = s->wpos;
            s->wpos = x->snext;
            act(x, arg);
            next = x->top;
        }
        if (!next && s->wphase == 0) {
            s->wphase = 1;
            next = s->inner;
        }
        if (next) {
            lk_lock(&next->lk);
            next->wpos = next->tasks;
            next->wphase = 0;
            s = next;
            continue;
        }
        bhop_scope *p = s == r ? NULL : s->parent;
        lk_unlock(&s->lk);
        if (!p)
            return;
        s = p;
    }
}

static void wake_task(bhop_task *x, void *arg)
{
    (void)arg;
    bhop_unpark(x);
}

/* Cancels scope s (11.3), once: sets its flag, then wakes every task
 * whose code runs inside it, its owner and the tasks of its subtree, to
 * look at its cancellation. A task that begins to wait after the walk
 * passed it sees the flag. */
static void scope_cancel(bhop_scope *s)
{
    bool was = false;
    if (!__atomic_compare_exchange_n(&s->cancelled, &was, true, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    if (s->owner != rt_self)
        bhop_unpark(s->owner);
    scope_walk(s, wake_task, NULL);
}

BHOP_RT_WEAK void bhop_task_fail(void *task, bhop_error *e, uint32_t trace)
{
    bhop_task *t = task ? task : self_task();
    bhop_scope *s = t->home;
    bool keep = false;
    if (s && (s->flags & 1)) {
        lk_lock(&s->lk);
        if (!s->has_error) {
            s->first_error = *e;
            s->first_trace = trace;
            s->has_error = true;
            keep = true;
        }
        lk_unlock(&s->lk);
        scope_cancel(s);
    }
    if (!keep)
        bhop_error_drop(e);
}

BHOP_RT_WEAK void bhop_task_scope_begin(uintptr_t *h, uint32_t flags, int64_t timeout, int64_t deadline)
{
    bhop_task *t = self_task();
    bhop_scope *s = calloc(1, sizeof *s);
    if (!s)
        out_of_memory("entering a scope");
    s->owner = t;
    s->flags = flags;
    s->cdepth = bhop_cleanup_depth;
    s->root = s->cdepth > 0;
    s->deadline = INT64_MAX;
    if (flags & 2)
        s->deadline = timeout <= 0 ? now_ns() : add_sat(now_ns(), timeout);
    if (flags & 4)
        s->deadline = deadline;
    if (rt_killed(t)) {
        free(s);
        rt_stop(t);
    }
    s->parent = t->cur;
    scope_link(t, s);
    t->cur = s;
    *h = (uintptr_t)s;
}

BHOP_RT_WEAK void bhop_task_scope_end(uintptr_t h, bool early, bhop_error *e, uint32_t *trace, const char *file,
                        uint32_t line, uint32_t col)
{
    bhop_task *t = self_task();
    bhop_scope *s = (bhop_scope *)h;
    if (early)
        scope_cancel(s);
    lk_lock(&s->lk);
    while (s->live)
        rt_wait(t, INT64_MAX, &s->lk);
    lk_unlock(&s->lk);
    scope_unlink(t, s, t->home);
    t->cur = s->parent;
    if (e && e->cancel && s->has_error) {
        bhop_error_drop(e);
        *e = s->first_error;
        *trace = bhop_trace_push(file, line, col, s->first_trace);
        s->has_error = false;
    }
    if (s->has_error)
        bhop_error_drop(&s->first_error);
    scope_stop_workers(s);
    free(s);
}

BHOP_RT_WEAK void bhop_task_scope_cancel(uintptr_t h)
{
    scope_cancel((bhop_scope *)h);
}

BHOP_RT_WEAK bool bhop_task_scope_is_cancelled(uintptr_t h)
{
    bhop_scope *s = (bhop_scope *)h;
    int64_t now = now_ns();
    bool r = false;
    self_task();
    rt_safe_point();
    for (; s && !r; s = s->parent) {
        r = __atomic_load_n(&s->cancelled, __ATOMIC_ACQUIRE) || now >= s->deadline;
        if (s->root)
            break;
    }
    return r;
}

BHOP_RT_WEAK bool bhop_task_scope_first_error(uintptr_t h, bhop_error *out)
{
    bhop_scope *s = (bhop_scope *)h;
    lk_lock(&s->lk);
    bool r = s->has_error;
    if (r)
        *out = bhop_error_clone(&s->first_error);
    lk_unlock(&s->lk);
    return r;
}

BHOP_RT_WEAK bool bhop_task_is_cancelled(void)
{
    bhop_task *t = self_task();
    rt_safe_point();
    return rt_cancelled_in(t, NULL, false);
}


/* ---- Mutex (11.9) ------------------------------------------------------------------ */

/* A mutex passes from its holder straight to its oldest waiter that
 * takes it (mutex_pass): it stays locked, and the waiter wakes holding
 * it, so a release wakes one task, and a task that comes meanwhile
 * queues behind the waiters. */
struct bhop_mtx {
    rt_lk lk;
    bool locked, poisoned;
    bhop_task *owner;
    bhop_mtx *next_held;         /* the owner's other held mutexes (the owner's own) */
    bhop_wlist waiters;
    void *value;
    size_t size;
    void (*dropv)(void *);
    void (*freev)(void *);
};

/* Passes m, locked and left by its holder, to its oldest waiter that
 * takes it, or unlocks it; m's lock held. A waiter that does not take a
 * poisoned mutex is refused and wakes to fail. */
static void mutex_pass(bhop_mtx *m)
{
    bhop_wait *w;
    while ((w = m->waiters.head)) {
        wl_unlink(w);
        if (m->poisoned && !w->poisoned_ok) {
            w->grant = RT_GRANT_REFUSED;
            bhop_unpark(w->task);
            continue;
        }
        w->grant = RT_GRANT_GIVEN;
        m->owner = w->task;
        bhop_unpark(w->task);
        return;
    }
    m->locked = false;
    m->owner = NULL;
}

/* m, locked for t, goes on t's list of held mutexes; m's lock held. */
static void mutex_held(bhop_task *t, bhop_mtx *m, void **p)
{
    m->next_held = t->held;
    t->held = m;
    *p = m->value;
}

/* m leaves its holder's list; m's lock held. */
static void mutex_unhold(bhop_mtx *m)
{
    bhop_task *t = m->owner;
    if (t) {
        for (bhop_mtx **q = &t->held; *q; q = &(*q)->next_held)
            if (*q == m) {
                *q = m->next_held;
                break;
            }
    }
}

/* Releases the mutexes of x, which is stopping, poisoned: until now its
 * code may have written their values (9.10). */
static void release_held(bhop_task *x)
{
    for (bhop_mtx *m = x->held, *next; m; m = next) {
        next = m->next_held;
        lk_lock(&m->lk);
        m->poisoned = true;
        mutex_pass(m);
        lk_unlock(&m->lk);
    }
    x->held = NULL;
}

/* Poisons the `once let`s x, which is stopping, is computing, and wakes
 * their readers: they never read a value its initializer did not finish. */
static void poison_onces(bhop_task *x)
{
    for (bhop_once *o = x->onces, *next; o; o = next) {
        next = o->next;
        lk_lock(&o->lk);
        o->next = NULL;
        o->scope = NULL;
        __atomic_store_n(&o->owner, NULL, __ATOMIC_RELAXED);
        __atomic_store_n(&o->state, BHOP_ONCE_POISONED, __ATOMIC_RELEASE);
        wl_wake(&o->waiters);
        lk_unlock(&o->lk);
    }
    x->onces = NULL;
}

typedef struct bhop_sem bhop_sem;
static void sem_pass(bhop_sem *s);
typedef struct bhop_condvar bhop_condvar;
static void cond_pass(bhop_condvar *cv);

/* A stopped task's registration w, which it leaves: what a hand-over
 * gave it that its code never had goes to the next waiter; the object's
 * lock held. */
static void reg_abandon(bhop_wait *w)
{
    if (w->grant != RT_GRANT_GIVEN)
        return;
    w->grant = RT_GRANT_NONE;
    if (w->kind == RT_W_MUTEX)
        mutex_pass(w->obj);
    else if (w->kind == RT_W_SEM)
        sem_pass(w->obj);
    else if (w->kind == RT_W_COND)
        cond_pass(w->obj);
}

BHOP_RT_WEAK uintptr_t bhop_mutex_new(const void *v, uint64_t size, uint64_t align, void (*dropv)(void *),
                        void (*freev)(void *))
{
    bhop_mtx *m = calloc(1, sizeof *m);
    if (!m)
        out_of_memory("making a mutex");
    m->value = aligned_copy(v, size, align);
    m->size = size;
    m->dropv = dropv;
    m->freev = freev;
    return (uintptr_t)m;
}

/* Waits for m and locks it for t, as bhop_mutex_lock does; m's lock held.
 * A hand-over that came is taken even in cancelled code: the operation
 * completed (11.3). */
static uint32_t mutex_acquire(bhop_task *t, bhop_mtx *m, bool poisoned_ok, void **p)
{
    bhop_wait w;
    bool waiting = false;
    uint32_t r;
    for (;;) {
        if (waiting && w.grant != RT_GRANT_NONE) {
            r = w.grant == RT_GRANT_GIVEN ? 0 : 2;
            if (r == 0)
                mutex_held(t, m, p);
            break;
        }
        int64_t until = INT64_MAX;
        if (rt_cancelled(t, &until)) {
            r = 1;
            break;
        }
        if (!m->locked) {
            if (m->poisoned && !poisoned_ok) {
                r = 2;
                break;
            }
            m->locked = true;
            m->owner = t;
            mutex_held(t, m, p);
            r = 0;
            break;
        }
        if (!waiting) {
            wl_add(&m->waiters, &w, t, &m->lk);
            w.kind = RT_W_MUTEX;
            w.obj = m;
            w.poisoned_ok = poisoned_ok;
            waiting = true;
        }
        rt_wait(t, until, &m->lk);
    }
    if (waiting)
        wl_del(&w);
    return r;
}

BHOP_RT_WEAK uint32_t bhop_mutex_lock(uintptr_t mp, bool poisoned_ok, void **p)
{
    bhop_task *t = self_task();
    bhop_mtx *m = (bhop_mtx *)mp;
    const char *file = lend_site.file ? lend_site.file : "<runtime>";
    uint32_t line = lend_site.file ? lend_site.line : 0, col = lend_site.file ? lend_site.col : 0;
    lend_site.file = NULL;
    rt_safe_point();
    lk_lock(&m->lk);
    if (m->locked && m->owner == t) {
        /* A Mutex is not re-entrant (11.9): waiting would never end. */
        lk_unlock(&m->lk);
        bhop_panic("mutex-reentered", "this task already holds the mutex it locks", file, line, col);
    }
    uint32_t r = mutex_acquire(t, m, poisoned_ok, p);
    lk_unlock(&m->lk);
    return r;
}

/* Unlocks m, passing it on. A stopped holder releases its mutexes as it
 * stops, poisoned. */
static void mutex_release(bhop_mtx *m)
{
    rt_safe_point();
    lk_lock(&m->lk);
    mutex_unhold(m);
    mutex_pass(m);
    lk_unlock(&m->lk);
}

BHOP_RT_WEAK void bhop_mutex_unlock(uintptr_t mp)
{
    self_task();
    mutex_release((bhop_mtx *)mp);
}

BHOP_RT_WEAK bool bhop_mutex_is_poisoned(uintptr_t mp)
{
    bhop_mtx *m = (bhop_mtx *)mp;
    lk_lock(&m->lk);
    bool r = m->poisoned;
    lk_unlock(&m->lk);
    return r;
}

BHOP_RT_WEAK void bhop_mutex_clear_poison(uintptr_t mp)
{
    bhop_mtx *m = (bhop_mtx *)mp;
    lk_lock(&m->lk);
    m->poisoned = false;
    lk_unlock(&m->lk);
}

BHOP_RT_WEAK void bhop_mutex_free(uintptr_t mp)
{
    bhop_mtx *m = (bhop_mtx *)mp;
    if (!m)
        return;
    if (m->dropv)
        m->dropv(m->value);
    free(m->value);
    free(m);
}

/* Mutex.into_inner: moves the contents to out and frees m without
 * dropping them. */
BHOP_RT_WEAK void bhop_mutex_take(uintptr_t mp, void *out, uint64_t size)
{
    bhop_mtx *m = (bhop_mtx *)mp;
    memcpy(out, m->value, size);
    free(m->value);
    free(m);
}

/* An unshared Mutex's free glue: nothing else can hold it. */
BHOP_RT_WEAK void bhop_mutex_reap(uintptr_t mp)
{
    bhop_mtx *m = (bhop_mtx *)mp;
    if (!m)
        return;
    if (m->freev)
        m->freev(m->value);
    rt_abandon(m->value);
    rt_abandon(m);
}

BHOP_RT_WEAK void bhop_mutex_shtrace(uintptr_t mp, bhop_visitor *v, void (*sh)(void *, bhop_visitor *))
{
    bhop_mtx *m = (bhop_mtx *)mp;
    if (m && !v->fixed)
        sh(m->value, v);
}

/* ---- Condvar and Semaphore (std/sync, std.md 3) ------------------------------------ */

/* A notification unlinks its waiter's registration and marks it given.
 * The waiter keeps the registration on its own list until it has locked
 * the mutex again: one that fails meanwhile (cancelled, stopped, or on a
 * poisoned mutex) never runs its `f`, so it passes the notification to
 * the next waiter (cond_pass), and a notify_one is not lost (11.3). */
struct bhop_condvar {
    rt_lk lk;
    bhop_wlist waiters;          /* oldest first; a notification unlinks */
};

/* A notification to the oldest waiter, if any; cv's lock held. */
static void cond_pass(bhop_condvar *cv)
{
    bhop_wait *w = cv->waiters.head;
    if (!w)
        return;
    wl_unlink(w);
    w->grant = RT_GRANT_GIVEN;
    bhop_unpark(w->task);
}

BHOP_RT_WEAK uintptr_t bhop_condvar_new(void)
{
    bhop_condvar *cv = calloc(1, sizeof *cv);
    if (!cv)
        out_of_memory("making a condvar");
    return (uintptr_t)cv;
}

BHOP_RT_WEAK uint32_t bhop_condvar_wait(uintptr_t cvp, uintptr_t mp)
{
    bhop_task *t = self_task();
    bhop_condvar *cv = (bhop_condvar *)cvp;
    bhop_mtx *m = (bhop_mtx *)mp;
    bhop_wait w;
    rt_safe_point();
    /* Registered before m is released, so a notification given after m
     * is next locked finds the task waiting. */
    lk_lock(&cv->lk);
    wl_add(&cv->waiters, &w, t, &cv->lk);
    w.kind = RT_W_COND;
    w.obj = cv;
    lk_unlock(&cv->lk);
    lk_lock(&m->lk);
    mutex_unhold(m);
    mutex_pass(m);
    lk_unlock(&m->lk);
    lk_lock(&cv->lk);
    while (w.list) {
        int64_t until = INT64_MAX;
        if (rt_cancelled(t, &until)) {
            wl_del(&w);
            lk_unlock(&cv->lk);
            return 1;
        }
        rt_wait(t, until, &cv->lk);
    }
    lk_unlock(&cv->lk);
    /* Notified: w stays on the task's list, so a stop meanwhile passes
     * the notification on (reg_abandon). */
    void *p;
    lk_lock(&m->lk);
    uint32_t r = mutex_acquire(t, m, false, &p);
    lk_unlock(&m->lk);
    lk_lock(&cv->lk);
    if (r != 0 && w.grant == RT_GRANT_GIVEN)
        cond_pass(cv);
    wl_del(&w);
    lk_unlock(&cv->lk);
    return r;
}

BHOP_RT_WEAK void bhop_condvar_notify(uintptr_t cvp, bool all)
{
    bhop_condvar *cv = (bhop_condvar *)cvp;
    lk_lock(&cv->lk);
    while (cv->waiters.head) {
        cond_pass(cv);
        if (!all)
            break;
    }
    lk_unlock(&cv->lk);
}

BHOP_RT_WEAK void bhop_condvar_free(uintptr_t cvp)
{
    if (bhop_reaping)
        rt_abandon((void *)cvp);
    else
        free((bhop_condvar *)cvp);
}

/* A permit released while tasks wait goes straight to the oldest
 * (sem_pass); the count holds only permits nobody waits for. */
struct bhop_sem {
    rt_lk lk;
    uint64_t count;
    bhop_wlist waiters;
};

BHOP_RT_WEAK uintptr_t bhop_sem_new(uint64_t permits)
{
    bhop_sem *s = calloc(1, sizeof *s);
    if (!s)
        out_of_memory("making a semaphore");
    s->count = permits;
    return (uintptr_t)s;
}

/* A free permit: to the oldest waiter, or counted; s's lock held. */
static void sem_pass(bhop_sem *s)
{
    bhop_wait *w = s->waiters.head;
    if (w) {
        wl_unlink(w);
        w->grant = RT_GRANT_GIVEN;
        bhop_unpark(w->task);
        return;
    }
    s->count++;
}

BHOP_RT_WEAK uint32_t bhop_sem_acquire(uintptr_t sp)
{
    bhop_task *t = self_task();
    bhop_sem *s = (bhop_sem *)sp;
    bhop_wait w;
    bool waiting = false;
    uint32_t r;
    rt_safe_point();
    lk_lock(&s->lk);
    for (;;) {
        /* A permit handed over is taken, even in cancelled code. */
        if (waiting && w.grant == RT_GRANT_GIVEN) {
            r = 0;
            break;
        }
        int64_t until = INT64_MAX;
        /* Cancelled code fails even when a permit is free (std.md 3). */
        if (rt_cancelled(t, &until)) {
            r = 1;
            break;
        }
        if (s->count) {
            s->count--;
            r = 0;
            break;
        }
        if (!waiting) {
            wl_add(&s->waiters, &w, t, &s->lk);
            w.kind = RT_W_SEM;
            w.obj = s;
            waiting = true;
        }
        rt_wait(t, until, &s->lk);
    }
    if (waiting)
        wl_del(&w);
    lk_unlock(&s->lk);
    return r;
}

BHOP_RT_WEAK bool bhop_sem_try_acquire(uintptr_t sp)
{
    bhop_sem *s = (bhop_sem *)sp;
    lk_lock(&s->lk);
    bool r = s->count != 0;
    if (r)
        s->count--;
    lk_unlock(&s->lk);
    return r;
}

BHOP_RT_WEAK void bhop_sem_release(uintptr_t sp)
{
    bhop_sem *s = (bhop_sem *)sp;
    lk_lock(&s->lk);
    if (!s->waiters.head && s->count == UINT64_MAX) {
        lk_unlock(&s->lk);
        bhop_panic("overflow", "a semaphore's count overflows", "<runtime>", 0, 0);
    }
    sem_pass(s);
    lk_unlock(&s->lk);
}

BHOP_RT_WEAK uint64_t bhop_sem_available(uintptr_t sp)
{
    bhop_sem *s = (bhop_sem *)sp;
    lk_lock(&s->lk);
    uint64_t r = s->count;
    lk_unlock(&s->lk);
    return r;
}

BHOP_RT_WEAK void bhop_sem_free(uintptr_t sp)
{
    if (bhop_reaping)
        rt_abandon((void *)sp);
    else
        free((bhop_sem *)sp);
}

/* ---- once let (4.10) ---------------------------------------------------------------- */

/* Whether task x is the task a, or is nested in a through a scope that a
 * entered after `begun`, its innermost scope when the initializer began:
 * only such a task can be waited for by the initializer. A task nested in
 * a through a scope entered before is outside the initializer, which never
 * waits for that scope's end, and its read waits. a's scopes entered later
 * are above `begun` on its scope stack while the initializer runs, so a
 * scope on the chain from `begun` down was entered before. */
static bool once_cycle(bhop_task *x, bhop_task *a, bhop_scope *begun)
{
    for (; x; x = x->home ? x->home->owner : NULL) {
        if (x == a)
            return true;
        if (x->home && x->home->owner == a) {
            for (bhop_scope *s = begun; s; s = s->parent)
                if (s == x->home)
                    return false;
            return true;
        }
    }
    return false;
}

/* Starts the initializer (true), or waits for the task computing it, on
 * the `once let`'s own list of readers. When the reader is that task or
 * nested in it through a scope the initializer entered, waiting would
 * never end: `once-cycle`. */
BHOP_RT_WEAK bool bhop_once_begin(bhop_once *o, const char *file, uint32_t line, uint32_t col)
{
    bhop_task *t = self_task();
    bhop_wait w;
    bool waiting = false;
    rt_safe_point();
    lk_lock(&o->lk);
    for (;;) {
        int st = __atomic_load_n(&o->state, __ATOMIC_ACQUIRE);
        if (st == BHOP_ONCE_DONE) {
            if (waiting)
                wl_del(&w);
            lk_unlock(&o->lk);
            return false;
        }
        if (st == BHOP_ONCE_POISONED) {
            if (waiting)
                wl_del(&w);
            lk_unlock(&o->lk);
            bhop_panic("once-poisoned", "a `once let` whose initializer panicked is read", file, line, col);
        }
        if (st == BHOP_ONCE_NEW) {
            if (waiting)
                wl_del(&w);
            __atomic_store_n(&o->owner, (void *)t, __ATOMIC_RELAXED);
            o->scope = t ? t->cur : NULL;
            __atomic_store_n(&o->state, BHOP_ONCE_RUNNING, __ATOMIC_RELEASE);
            o->next = t->onces;
            t->onces = o;
            lk_unlock(&o->lk);
            return true;
        }
        /* The initializer's task stays in the scopes it began in while
         * the state is RUNNING, which it leaves only under the lock. */
        bhop_task *owner = __atomic_load_n(&o->owner, __ATOMIC_RELAXED);
        if (once_cycle(t, owner, o->scope)) {
            if (waiting)
                wl_del(&w);
            lk_unlock(&o->lk);
            bhop_panic("once-cycle", "a `once let` is read while its initializer is running", file, line, col);
        }
        if (!waiting) {
            wl_add(&o->waiters, &w, t, &o->lk);
            waiting = true;
        }
        rt_wait(t, INT64_MAX, &o->lk);
    }
}

BHOP_RT_WEAK void bhop_once_end(bhop_once *o)
{
    bhop_task *t = self_task();
    /* A stopped initializer's `once let` stays poisoned (rt_stop). */
    rt_safe_point();
    for (bhop_once **q = &t->onces; *q; q = &(*q)->next)
        if (*q == o) {
            *q = o->next;
            break;
        }
    lk_lock(&o->lk);
    o->next = NULL;
    o->scope = NULL;
    __atomic_store_n(&o->owner, NULL, __ATOMIC_RELAXED);
    __atomic_store_n(&o->state, BHOP_ONCE_DONE, __ATOMIC_RELEASE);
    wl_wake(&o->waiters);
    lk_unlock(&o->lk);
}

/* ---- Time (std.md 7) ---------------------------------------------------------------- */

BHOP_RT_WEAK void bhop_clock_ns(int64_t *out)
{
    *out = now_ns();
}

BHOP_RT_WEAK int64_t bhop_wall_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

BHOP_RT_WEAK bool bhop_sleep_ns(int64_t ns)
{
    bhop_task *t = self_task();
    int64_t end = add_sat(now_ns(), ns < 0 ? 0 : ns);
    bool r = false;
    rt_safe_point();
    for (;;) {
        int64_t until = end;
        if (rt_cancelled(t, &until)) {
            r = true;
            break;
        }
        if (now_ns() >= end)
            break;
        rt_wait(t, until, NULL);
    }
    return r;
}

