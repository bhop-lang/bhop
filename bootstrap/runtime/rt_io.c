/* BunnyHopper runtime subsystem: I/O readiness, standard streams, and processes.
 * Included by bhop_rt.c. */

/* ---- I/O readiness (DESIGN.md 7.2, docs/scheduler-plan.md 2) ------------------------
 *
 * fd_wait suspends a task until one of its descriptors is ready, over
 * epoll on Linux and kqueue on macOS (untested). Each wait registers its
 * descriptors one-shot and removes them when it ends, whether an event
 * came, its limit passed or its code was cancelled. A registration names
 * a record (rt_prec) by its index and a generation, which the end of the
 * wait advances under rt_poll.mx: records are never freed, so an event
 * that comes after the wait ended finds another generation and wakes no
 * one. The poller marks a record ready and unparks its task under that
 * lock, and the task advances the generation under it before it leaves,
 * so the task it wakes is still waiting; a wake that comes after the
 * task woke for another reason makes its next park return early, which
 * every park's caller loops for.
 *
 * A native poll thread signals tasks waiting on descriptors. Deadlines
 * use timed condition waits on the native task thread. */
enum { RT_PREC_CHUNK = 1024, RT_POLL_EVENTS = 64, RT_FDW_MAX = 4 };

typedef struct rt_prec {
    uint32_t gen;               /* rt_poll.mx: advanced when its wait ends */
    uint32_t next;              /* rt_poll.mx: in the free list, an index plus one */
    int ready;                  /* atomic: its event came */
    bhop_task *task;             /* rt_poll.mx: the task to wake, or null */
    void (*fn)(struct rt_prec *);   /* or a call the poller makes, after rt_poll.mx */
    void *arg;
    int fd;                     /* fn: the descriptor registered */
    uint32_t events;
    uint32_t idx;               /* its own index */
} rt_prec;

/* A task's wait for up to RT_FDW_MAX descriptors, on its stack. */
typedef struct rt_fdwait {
    uint32_t n;
    uint32_t events;
    struct {
        int fd;                 /* the descriptor registered */
        bool dup;               /* a duplicate this wait made, closed at its end */
        uint32_t idx;
    } w[RT_FDW_MAX];
} rt_fdwait;

static rt_prec *prec_at(uint32_t idx)
{
    return &rt_poll.chunks[idx / RT_PREC_CHUNK][idx % RT_PREC_CHUNK];
}

/* A record for task t or call fn; rt_poll.mx held. */
static uint32_t prec_new(bhop_task *t, void (*fn)(rt_prec *), void *arg)
{
    uint32_t idx;
    if (rt_poll.free) {
        idx = rt_poll.free - 1;
        rt_poll.free = prec_at(idx)->next;
    } else {
        if (rt_poll.len == rt_poll.nchunks * RT_PREC_CHUNK) {
            rt_prec **c = realloc(rt_poll.chunks, (rt_poll.nchunks + 1) * sizeof *c);
            if (!c || !(c[rt_poll.nchunks] = calloc(RT_PREC_CHUNK, sizeof(rt_prec))))
                out_of_memory("a wait for a descriptor");
            rt_poll.chunks = c;
            rt_poll.nchunks++;
        }
        idx = rt_poll.len++;
        prec_at(idx)->idx = idx;
    }
    rt_prec *r = prec_at(idx);
    r->task = t;
    r->fn = fn;
    r->arg = arg;
    __atomic_store_n(&r->ready, 0, __ATOMIC_RELAXED);
    return idx;
}

/* Ends record idx's wait: an event still to come wakes no one; rt_poll.mx held. */
static void prec_free(uint32_t idx)
{
    rt_prec *r = prec_at(idx);
    r->gen++;
    r->task = NULL;
    r->fn = NULL;
    r->next = rt_poll.free;
    rt_poll.free = idx + 1;
}

static uint64_t prec_key(uint32_t idx)
{
    return (uint64_t)prec_at(idx)->gen << 32 | idx;
}

/* Wakes the poller from its wait, once until it looks. */
static int poll_add(int fd, uint32_t events, uint64_t key)
{
#if defined(BHOP_EPOLL)
    struct epoll_event ev = { .events = EPOLLONESHOT, .data.u64 = key };
    if (events & BHOP_FD_READ)
        ev.events |= EPOLLIN | EPOLLRDHUP;
    if (events & BHOP_FD_WRITE)
        ev.events |= EPOLLOUT;
    return epoll_ctl(rt_poll.fd, EPOLL_CTL_ADD, fd, &ev) == 0 ? 0 : errno;
#elif defined(BHOP_KQUEUE)
    struct kevent k[2];
    int n = 0;
    void *u = (void *)(uintptr_t)key;
    if (events & BHOP_FD_PROC)
        EV_SET(&k[n++], (uintptr_t)fd, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, u);
    if (events & BHOP_FD_READ)
        EV_SET(&k[n++], (uintptr_t)fd, EVFILT_READ, EV_ADD | EV_ONESHOT, 0, 0, u);
    if ((events & BHOP_FD_WRITE) && n < 2)
        EV_SET(&k[n++], (uintptr_t)fd, EVFILT_WRITE, EV_ADD | EV_ONESHOT, 0, 0, u);
    return kevent(rt_poll.fd, k, n, NULL, 0, NULL) == 0 ? 0 : errno;
#else
    (void)fd, (void)events, (void)key;
    return EPERM;
#endif
}

/* Arms fd's registration again, one-shot (epoll), or registers it again. */
static int poll_rearm(int fd, uint32_t events, uint64_t key)
{
#if defined(BHOP_EPOLL)
    struct epoll_event ev = { .events = EPOLLONESHOT, .data.u64 = key };
    if (events & BHOP_FD_READ)
        ev.events |= EPOLLIN | EPOLLRDHUP;
    if (events & BHOP_FD_WRITE)
        ev.events |= EPOLLOUT;
    return epoll_ctl(rt_poll.fd, EPOLL_CTL_MOD, fd, &ev) == 0 ? 0 : errno;
#else
    return poll_add(fd, events, key);
#endif
}

/* Removes fd's registration, before fd is closed or waited for again.
 * kqueue removes a one-shot event when it fires, and every event of a
 * descriptor when it is closed. */
static void poll_del(int fd, uint32_t events)
{
#if defined(BHOP_EPOLL)
    (void)events;
    struct epoll_event ev = { 0 };
    epoll_ctl(rt_poll.fd, EPOLL_CTL_DEL, fd, &ev);
#elif defined(BHOP_KQUEUE)
    struct kevent k[2];
    int n = 0;
    if (events & BHOP_FD_PROC)
        EV_SET(&k[n++], (uintptr_t)fd, EVFILT_PROC, EV_DELETE, 0, 0, NULL);
    if (events & BHOP_FD_READ)
        EV_SET(&k[n++], (uintptr_t)fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
    if ((events & BHOP_FD_WRITE) && n < 2)
        EV_SET(&k[n++], (uintptr_t)fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
    /* ENOENT for an event that has fired: nothing to remove. */
    for (int i = 0; i < n; i++)
        kevent(rt_poll.fd, &k[i], 1, NULL, 0, NULL);
#else
    (void)fd, (void)events;
#endif
}

/* One look at the poll, waiting (the poller) or not: marks the waits whose
 * events came ready and wakes their tasks, then makes the calls of the
 * records that have one. A worker queues the tasks it wakes on its own
 * queue, waking another worker only when it woke more than one. */
static void poll_run(void)
{
#if defined(BHOP_EPOLL) || defined(BHOP_KQUEUE)
#if defined(BHOP_EPOLL)
    struct epoll_event ev[RT_POLL_EVENTS];
    int n = epoll_wait(rt_poll.fd, ev, RT_POLL_EVENTS, -1);
#define EV_KEY(i) (ev[i].data.u64)
#else
    struct kevent ev[RT_POLL_EVENTS];
    int n = kevent(rt_poll.fd, NULL, 0, ev, RT_POLL_EVENTS, NULL);
#define EV_KEY(i) ((uint64_t)(uintptr_t)ev[i].udata)
#endif

    if (n <= 0)
        return;
    rt_prec *calls[RT_POLL_EVENTS];
    int ncalls = 0;

    pthread_mutex_lock(&rt_poll.mx);
    for (int i = 0; i < n; i++) {
        uint64_t key = EV_KEY(i);
        uint32_t idx = (uint32_t)key;
        if (idx >= rt_poll.len)
            continue;
        rt_prec *r = prec_at(idx);
        if (r->gen != (uint32_t)(key >> 32))
            continue;
        if (r->fn) {
            calls[ncalls++] = r;
        } else if (r->task && !__atomic_load_n(&r->ready, __ATOMIC_RELAXED)) {
            __atomic_store_n(&r->ready, 1, __ATOMIC_RELEASE);
            bhop_unpark(r->task);
        }
    }
    pthread_mutex_unlock(&rt_poll.mx);

#undef EV_KEY
    /* Only the poller that took a call's one-shot event makes it. */
    for (int i = 0; i < ncalls; i++)
        calls[i]->fn(calls[i]);
#endif
}

/* A native helper waits for descriptor readiness. */
static void *poll_thread_main(void *arg)
{
    (void)arg;
    for (;;)
        poll_run();
    return NULL;
}

static void poll_init(void)
{
#if defined(BHOP_EPOLL)
    rt_poll.fd = epoll_create1(EPOLL_CLOEXEC);
    if (rt_poll.fd < 0)
        out_of_memory("making the poll for descriptors (epoll)");
#elif defined(BHOP_KQUEUE)
    rt_poll.fd = kqueue();
    if (rt_poll.fd < 0 || fcntl(rt_poll.fd, F_SETFD, FD_CLOEXEC) != 0)
        out_of_memory("making the poll for descriptors (kqueue)");
#endif
#if defined(BHOP_EPOLL) || defined(BHOP_KQUEUE)
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&a, (size_t)BHOP_STACK_RESERVE + 65536);
    pthread_t th;
    int e = pthread_create(&th, &a, poll_thread_main, NULL);
    pthread_attr_destroy(&a);
    if (e != 0)
        out_of_memory("starting the poll thread");
#endif
}

/* One more registration: makes sure some worker polls. */
static void fdwait_end(rt_fdwait *fw)
{
    if (!fw->n)
        return;
    for (uint32_t i = 0; i < fw->n; i++) {
        /* epoll keeps a registration while the file is open, whichever
         * of its descriptors is closed. */
        poll_del(fw->w[i].fd, fw->events);
        if (fw->w[i].dup)
            close(fw->w[i].fd);
    }
    pthread_mutex_lock(&rt_poll.mx);
    for (uint32_t i = 0; i < fw->n; i++)
        prec_free(fw->w[i].idx);
    pthread_mutex_unlock(&rt_poll.mx);
    fw->n = 0;
}

/* Waits until one of the n descriptors fds (those not negative) is ready
 * for `events` (BHOP_FD_*), `until` (monotonic ns; INT64_MAX: no limit)
 * passes, or the wait is cancelled (11.3), which it is at once in
 * cancelled code: the mask of those ready, -ETIMEDOUT, -ECANCELED, or
 * -errno. A descriptor that has no readiness counts as ready. */
static int fd_wait(const int32_t *fds, uint32_t n, uint32_t events, int64_t until)
{
    bhop_task *t = self_task();
    rt_safe_point();
    if (rt_cancelled(t, NULL))
        return -ECANCELED;
    if (n > RT_FDW_MAX)
        return -EINVAL;
    pthread_once(&rt_poll.once, poll_init);
    rt_fdwait fw = { .events = events };
    int mask = 0, r = 0;
    for (uint32_t i = 0; i < n && !r; i++) {
        if (fds[i] < 0)
            continue;
        int fd = fds[i];
        bool dup = false;
#if defined(BHOP_KQUEUE)
        /* kqueue keeps one event per descriptor and filter, so a wait
         * registers a duplicate of its own, which closing removes. */
        if (!(events & BHOP_FD_PROC)) {
            fd = fcntl(fds[i], F_DUPFD_CLOEXEC, 0);
            if (fd < 0) {
                r = -errno;
                break;
            }
            dup = true;
        }
#endif
        pthread_mutex_lock(&rt_poll.mx);
        uint32_t idx = prec_new(t, NULL, NULL);
        uint64_t key = prec_key(idx);
        pthread_mutex_unlock(&rt_poll.mx);
        int e = poll_add(fd, events, key);
        if (e == EEXIST && !dup) {
            /* Another wait has registered fd: a duplicate is another
             * registration of the same file. */
            fd = fcntl(fds[i], F_DUPFD_CLOEXEC, 0);
            e = fd < 0 ? errno : poll_add(fd, events, key);
            dup = fd >= 0;
        }
        if (e && dup)
            close(fd);
        if (e) {
            pthread_mutex_lock(&rt_poll.mx);
            prec_free(idx);
            pthread_mutex_unlock(&rt_poll.mx);
            if (e == EPERM || (e == ESRCH && (events & BHOP_FD_PROC)))
                mask |= 1 << i;        /* no readiness, or the process has ended */
            else
                r = -e;
            continue;
        }
        fw.w[fw.n].fd = fd;
        fw.w[fw.n].dup = dup;
        fw.w[fw.n].idx = idx;
        fw.n++;
    }
    if (mask || r || !fw.n) {
        fdwait_end(&fw);
        return r ? r : mask;
    }
    t->fdw = &fw;
    for (;;) {
        for (uint32_t i = 0, k = 0; i < n; i++)
            if (fds[i] >= 0 && k < fw.n && __atomic_load_n(&prec_at(fw.w[k++].idx)->ready, __ATOMIC_ACQUIRE))
                mask |= 1 << i;
        if (mask)
            break;
        int64_t lim = until;
        if (rt_cancelled(t, &lim)) {
            r = -ECANCELED;
            break;
        }
        if (until != INT64_MAX && now_ns() >= until) {
            r = -ETIMEDOUT;
            break;
        }
        rt_wait(t, lim, NULL);
    }
    t->fdw = NULL;
    fdwait_end(&fw);
    return r ? r : mask;
}

BHOP_RT_WEAK void bhop_rt_fdwait_end(void *fw)
{
    fdwait_end((rt_fdwait *)fw);
}

BHOP_RT_WEAK int bhop_wait_fd(int32_t fd, uint32_t events, int64_t until)
{

    int r = fd_wait(&fd, 1, events, until);

    return r < 0 ? r : 0;
}

BHOP_RT_WEAK int bhop_wait_fds(const int32_t *fds, uint32_t n, uint32_t events, int64_t until)
{

    int r = fd_wait(fds, n, events, until);

    return r;
}

/* A kernel queue carries caller-chosen integer tokens. The runtime never
 * stores registrations, queues winners, or follows a token as a pointer. */
BHOP_RT_WEAK void bhop_poll_close(intptr_t q) { close((int)q); }
BHOP_RT_WEAK intptr_t bhop_poll_open(void)
{
#if defined(BHOP_EPOLL)
    int fd = epoll_create1(EPOLL_CLOEXEC);
#elif defined(BHOP_KQUEUE)
    int fd = kqueue();
    if (fd >= 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        int err = errno;
        close(fd);
        return -err;
    }
#else
    int fd = -1;
    errno = ENOTSUP;
#endif
    return fd < 0 ? -errno : fd;
}

/* 0 armed, 1 immediately ready, otherwise negative errno. */
BHOP_RT_WEAK int32_t bhop_poll_arm(intptr_t q, int32_t fd, uint32_t events, uintptr_t token)
{
#if defined(BHOP_EPOLL)
    uint32_t ev = EPOLLONESHOT;
    if (events & BHOP_FD_READ) ev |= EPOLLIN | EPOLLRDHUP;
    if (events & BHOP_FD_WRITE) ev |= EPOLLOUT;
    struct epoll_event e = { .events = ev, .data.u64 = token };
    if (epoll_ctl(q, EPOLL_CTL_ADD, fd, &e) == 0) return 0;
    if (errno == EEXIST && epoll_ctl(q, EPOLL_CTL_MOD, fd, &e) == 0) return 0;
    return errno == EPERM ? 1 : -errno;
#elif defined(BHOP_KQUEUE)
    struct kevent e[2];
    int n = 0;
    if (events & BHOP_FD_READ)
        EV_SET(&e[n++], fd, EVFILT_READ, EV_ADD | EV_ONESHOT, 0, 0, (void *)token);
    if (events & BHOP_FD_WRITE)
        EV_SET(&e[n++], fd, EVFILT_WRITE, EV_ADD | EV_ONESHOT, 0, 0, (void *)token);
    if (n == 0) return 0;
    return kevent(q, e, n, NULL, 0, NULL) == 0 ? 0 : -errno;
#else
    (void)q; (void)fd; (void)events; (void)token;
    return -ENOTSUP;
#endif
}

/* 0 armed, 1 immediately readable, otherwise negative errno. */
BHOP_RT_WEAK int32_t bhop_poll_add(intptr_t q, int32_t fd, uintptr_t token)
{
    return bhop_poll_arm(q, fd, BHOP_FD_READ, token);
}

BHOP_RT_WEAK int32_t bhop_poll_del(intptr_t q, int32_t fd)
{
#if defined(BHOP_EPOLL)
    int n = epoll_ctl(q, EPOLL_CTL_DEL, fd, NULL);
    return n == 0 || errno == ENOENT ? 0 : -errno;
#elif defined(BHOP_KQUEUE)
    struct kevent e;
    int err = 0;
    EV_SET(&e, fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
    if (kevent(q, &e, 1, NULL, 0, NULL) != 0 && errno != ENOENT) err = -errno;
    EV_SET(&e, fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
    if (kevent(q, &e, 1, NULL, 0, NULL) != 0 && errno != ENOENT && err == 0) err = -errno;
    return err;
#else
    (void)q; (void)fd;
    return -ENOTSUP;
#endif
}

BHOP_RT_WEAK int32_t bhop_poll_fetch(intptr_t q, uintptr_t *tokens, int32_t *errors, uint32_t cap)
{
    if (cap > RT_POLL_EVENTS) cap = RT_POLL_EVENTS;
    int n;
#if defined(BHOP_EPOLL)
    struct epoll_event ev[RT_POLL_EVENTS];
    do { n = epoll_wait(q, ev, cap, 0); } while (n < 0 && errno == EINTR);
    for (int i = 0; i < n; i++) { tokens[i] = ev[i].data.u64; errors[i] = 0; }
#elif defined(BHOP_KQUEUE)
    struct kevent ev[RT_POLL_EVENTS];
    const struct timespec poll = {0};
    do { n = kevent(q, NULL, 0, ev, cap, &poll); } while (n < 0 && errno == EINTR);
    for (int i = 0; i < n; i++) {
        tokens[i] = (uintptr_t)ev[i].udata;
        errors[i] = ev[i].flags & EV_ERROR ? (int)ev[i].data : 0;
    }
#else
    n = -1;
    errno = ENOTSUP;
#endif
    return n < 0 ? -errno : n;
}

/* Polling a queue fd is level-triggered: a delivery between fetch and park
 * still wakes the caller. fd_wait arbitrates task cancellation and deadline. */
BHOP_RT_WEAK int32_t bhop_poll_park(intptr_t q, int64_t until)
{
    int r = bhop_wait_fd(q, BHOP_FD_READ, until);
    return r == -ECANCELED ? 2 : r == -ETIMEDOUT ? 1 : r;
}

/* Combined wait + fetch: blocks directly in kevent/epoll_wait for up to 1ms
 * (single syscall on active event loops), then falls back to cancellation-
 * aware bhop_wait_fd when idle. Returns >0 event count, 0 on timeout,
 * -ECANCELED on cancellation, or negative errno. */
BHOP_RT_WEAK int32_t bhop_poll_wait(intptr_t q, uintptr_t *tokens, int32_t *errors, uint32_t cap, int64_t until)
{
    if (cap > RT_POLL_EVENTS) cap = RT_POLL_EVENTS;
    bhop_task *t = self_task();
    rt_safe_point();
    int64_t lim = until;
    if (rt_cancelled(t, &lim))
        return -ECANCELED;

    /* Compute short direct wait duration (at most 1ms so cancellation stays responsive). */
    int64_t now = now_ns();
    int64_t rem = (lim == INT64_MAX) ? 1000000LL : (lim > now ? lim - now : 0);
    int64_t direct_ns = rem < 1000000LL ? rem : 1000000LL;

    int n;
#if defined(BHOP_EPOLL)
    struct epoll_event ev[RT_POLL_EVENTS];
    int ms = direct_ns == 0 ? 0 : (int)((direct_ns + 999999LL) / 1000000LL);
    do { n = epoll_wait(q, ev, cap, ms); } while (n < 0 && errno == EINTR);
    for (int i = 0; i < n; i++) { tokens[i] = ev[i].data.u64; errors[i] = 0; }
#elif defined(BHOP_KQUEUE)
    struct kevent ev[RT_POLL_EVENTS];
    struct timespec ts = { .tv_sec = 0, .tv_nsec = (long)direct_ns };
    do { n = kevent(q, NULL, 0, ev, cap, &ts); } while (n < 0 && errno == EINTR);
    for (int i = 0; i < n; i++) {
        tokens[i] = (uintptr_t)ev[i].udata;
        errors[i] = ev[i].flags & EV_ERROR ? (int)ev[i].data : 0;
    }
#else
    (void)q; (void)tokens; (void)errors; (void)cap; (void)direct_ns;
    return -ENOTSUP;
#endif
    if (n != 0)
        return n < 0 ? -errno : n;

    /* Idle path: check cancellation/deadline, then park via rt_poll. */
    if (rt_cancelled(t, &lim))
        return -ECANCELED;
    if (lim != INT64_MAX && now_ns() >= lim)
        return 0;
    int r = bhop_wait_fd(q, BHOP_FD_READ, lim);
    if (r == -ECANCELED)
        return -ECANCELED;
    if (r == -ETIMEDOUT)
        return 0;
    if (r < 0)
        return r;
    return bhop_poll_fetch(q, tokens, errors, cap);
}

BHOP_RT_WEAK int32_t bhop_watch_dup(int32_t fd)
{
    int r = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    return r < 0 ? -errno : r;
}

BHOP_RT_WEAK void bhop_watch_close(int32_t fd) { close(fd); }

/* Whether a blocking operation called now is cancelled (11.3). */
static bool rt_blocking_cancelled(void)
{
    bhop_task *t = self_task();
    rt_safe_point();
    return rt_cancelled(t, NULL);
}

bool bhop_rt_blocking_cancelled(void)
{
    return rt_blocking_cancelled();
}

/* Waits until fd, which keeps the mode its other holders gave it, looks
 * ready for `events` (BHOP_FD_*): poll(2) first, which says so at once for
 * a regular file and for data already there. 0, or -ECANCELED or -errno. */
static int inherited_ready(int fd, uint32_t events)
{
    struct pollfd pf = { .fd = fd, .events = (short)((events & BHOP_FD_READ ? POLLIN : 0)
                                                     | (events & BHOP_FD_WRITE ? POLLOUT : 0)) };
    for (;;) {
        int r = poll(&pf, 1, 0);
        if (r > 0)
            return 0;
        if (r == 0)
            break;
        if (errno != EINTR)
            return 0;           /* the call itself reports what is wrong */
    }
    int r = bhop_wait_fd(fd, events, INT64_MAX);
    return r == -ECANCELED ? r : 0;
}

/* One read or write of fd for std: the bytes it moved (a write may be
 * short), or -errno, -ECANCELED when its code is cancelled, at once
 * included (std.md 4.3). A descriptor the runtime made non-blocking
 * (`owned`) is tried, and waited for when it would block. One that keeps
 * its mode, as the standard streams do, is waited for until it looks
 * ready, then called as it is: if another process took the data
 * meanwhile, the call blocks, as a C call that the monitor hands off. */
static int64_t fd_rw(int fd, void *p, uint64_t n, bool write_, bool owned)
{
    uint32_t ev = write_ ? BHOP_FD_WRITE : BHOP_FD_READ;
    for (;;) {
        if (!owned) {
            int w = inherited_ready(fd, ev);
            if (w < 0)
                return w;

        }
        ssize_t r = write_ ? write(fd, p, n) : read(fd, p, n);
        int e = errno;
        if (r >= 0)
            return r;
        if (e == EINTR)
            continue;
        if (e != EAGAIN && e != EWOULDBLOCK)
            return -e;
        if (owned) {
            int w = bhop_wait_fd(fd, ev, INT64_MAX);
            if (w == -ECANCELED)
                return w;
            /* No registration (the poll is full): look again soon. */
            if (w < 0 && bhop_sleep_ns(1000000))
                return -ECANCELED;
        }
    }
}

BHOP_RT_WEAK int64_t bhop_fd_read(int32_t fd, void *p, uint64_t n)
{

    rt_safe_point();
    int64_t r = rt_blocking_cancelled() ? -ECANCELED : fd_rw(fd, p, n, false, true);

    return r;
}

BHOP_RT_WEAK int64_t bhop_fd_write(int32_t fd, const void *p, uint64_t n)
{

    rt_safe_point();
    int64_t r = rt_blocking_cancelled() ? -ECANCELED : fd_rw(fd, (void *)p, n, true, true);

    return r;
}

/* ---- Standard streams and processes (std.md 4.4, 6) ---------------------------------- */

/* Reads and writes of the standard streams are blocking operations
 * (std.md 4.3): cancelled at once in cancelled code, and while they wait
 * for the stream to be ready. The streams keep their mode, which they
 * share with other processes (fd_rw). */
BHOP_RT_WEAK int64_t bhop_stream_read(int32_t fd, uint8_t *p, uint64_t n)
{
    rt_safe_point();
    if (rt_blocking_cancelled())
        return -ECANCELED;
    /* What print buffered is written first, so a prompt shows (4.4). */
    if (fd == 0) {

        pthread_mutex_lock(&out_lock);
        fflush(stdout);
        pthread_mutex_unlock(&out_lock);

    }
    return fd_rw(fd, p, n, false, false);
}

/* How a write of standard output or error (index fd - 1) waits for the
 * stream, found once from what the stream is (stream_way). */
enum { WAY_UNKNOWN, WAY_PLAIN, WAY_NOWAIT, WAY_PIECES };
static int stream_ways[2];

/* A regular file, a block device and a character device other than a
 * terminal (/dev/null) have no readiness: they are written as they are,
 * as a C call. A pipe, a socket or a terminal can be full: on Linux it is
 * written with RWF_NOWAIT, which writes what fits, as a non-blocking
 * descriptor does, without changing the mode other processes share; where
 * that is not supported, it is waited for until it looks ready and then
 * given at most PIPE_BUF bytes, which a pipe that polls writable takes
 * without blocking. */
static int stream_way(int fd)
{
    int way = __atomic_load_n(&stream_ways[fd - 1], __ATOMIC_RELAXED);
    if (way != WAY_UNKNOWN)
        return way;
    struct stat st;
    if (fstat(fd, &st) != 0 || S_ISREG(st.st_mode) || S_ISBLK(st.st_mode)
        || (S_ISCHR(st.st_mode) && !isatty(fd)))
        way = WAY_PLAIN;
    else {
#ifdef RWF_NOWAIT
        way = WAY_NOWAIT;
#else
        way = WAY_PIECES;
#endif
    }
    __atomic_store_n(&stream_ways[fd - 1], way, __ATOMIC_RELAXED);
    return way;
}

/* A drain of standard output or error: one write of the stream, under
 * out_lock after what print buffered, so that it keeps its order with
 * print's and is atomic (std.md 4.4). It writes what fits, waiting, as a
 * blocking operation, only until something can be written; to a stream
 * that may be full it never writes more than fits (stream_way), so it
 * does not block once it has begun, unless another process fills the
 * stream meanwhile, as a C call the monitor hands off. */
BHOP_RT_WEAK int64_t bhop_stream_write(int32_t fd, const uint8_t *p, uint64_t n)
{
    rt_safe_point();
    if (rt_blocking_cancelled())
        return -ECANCELED;
    for (;;) {
        int way = stream_way(fd);
        uint64_t m = n;
        if (way == WAY_PIECES) {
            int ready = inherited_ready(fd, BHOP_FD_WRITE);
            if (ready < 0)
                return ready;
            if (m > PIPE_BUF)
                m = PIPE_BUF;
        }

        pthread_mutex_lock(&out_lock);
        fflush(stdout);
        ssize_t w;
#ifdef RWF_NOWAIT
        if (way == WAY_NOWAIT) {
            struct iovec v = { (void *)p, m };
            w = pwritev2(fd, &v, 1, -1, RWF_NOWAIT);
        } else
#endif
            w = write(fd, p, m);
        int e = errno;
        pthread_mutex_unlock(&out_lock);

        if (w >= 0)
            return (int64_t)w;
        if (e == EINTR)
            continue;
        if (way == WAY_NOWAIT && (e == EOPNOTSUPP || e == EINVAL || e == ENOSYS)) {
            /* An older kernel, or a stream that does not support it. */
            __atomic_store_n(&stream_ways[fd - 1], WAY_PIECES, __ATOMIC_RELAXED);
            continue;
        }
        if (e != EAGAIN && e != EWOULDBLOCK)
            return -e;
        /* Full (RWF_NOWAIT), or made non-blocking by another holder. */
        int r = bhop_wait_fd(fd, BHOP_FD_WRITE, INT64_MAX);
        if (r == -ECANCELED)
            return r;
        if (r < 0 && bhop_sleep_ns(1000000))
            return -ECANCELED;
    }
}

BHOP_RT_WEAK int64_t bhop_stream_flush(int32_t fd)
{
    FILE *f = fd == 2 ? stderr : stdout;

    pthread_mutex_lock(&out_lock);
    errno = 0;
    int r = fflush(f);
    int e = errno;
    pthread_mutex_unlock(&out_lock);

    return r == 0 ? 0 : -(e ? e : EIO);
}

/* The ordinal in std/io's IoKind (std.md 4.3), whose order this follows. */
#include "rt_io_kind.c"

/* The system's message for an errno value, its first letter lowercased
 * when it is an ASCII capital before a lowercase letter (std.md 4.3). */
BHOP_RT_WEAK bhop_str bhop_os_message(int32_t code)
{
    char buf[256];
    const char *m = buf;
#if defined(__GLIBC__) && defined(_GNU_SOURCE)
    m = strerror_r(code, buf, sizeof buf);
#else
    if (strerror_r(code, buf, sizeof buf) != 0)
        snprintf(buf, sizeof buf, "error %d", (int)code);
#endif
    size_t n = strlen(m);
    char low[256];
    if (n >= sizeof low)
        n = sizeof low - 1;
    memcpy(low, m, n);
    if (n >= 2 && low[0] >= 'A' && low[0] <= 'Z' && low[1] >= 'a' && low[1] <= 'z')
        low[0] = (char)(low[0] - 'A' + 'a');
    return bhop_str_from_bytes((const uint8_t *)low, n);
}

BHOP_RT_WEAK _Noreturn void bhop_os_exit(int code)
{
    /* As a panic's report does, the streams' lock is kept: nothing
     * written after this point reaches them. */
    pthread_mutex_lock(&out_lock);
    fflush(stdout);
    fflush(stderr);
    _exit(code);
}

/* A child of os.Command. Its end is waited for through the poll: its
 * pidfd becomes readable (Linux 5.3), or kqueue's EVFILT_PROC reports it
 * (macOS, untested). It is reaped under its lock, without waiting, by the
 * task that waits for it, so that bhop_child_kill, which also holds
 * the lock, never signals a pid that has been reaped and may have been
 * reused. A child whose `Child` is dropped before it ends is reaped by
 * the poller when it ends (child_orphan). */
typedef struct bhop_child {
    rt_lk lk;
    pid_t pid;
    int pidfd;                  /* Linux: readable once it has ended; else -1 */
    bool done;                  /* lk: reaped, code and sig set */
    int code, sig;
} bhop_child;

#if defined(BHOP_EPOLL) && !defined(SYS_pidfd_open)
#define SYS_pidfd_open 434      /* the same on every Linux architecture */
#endif

/* Reaps ch if it has ended; its lock held. */
static void child_reap_locked(bhop_child *ch)
{
    int st = 0;
    pid_t r;
    while ((r = waitpid(ch->pid, &st, WNOHANG)) < 0 && errno == EINTR) {
    }
    if (r == 0)
        return;
    if (r < 0) {
        /* Reaped elsewhere (C code, or SIGCHLD ignored): no status. */
        ch->code = -1;
        ch->sig = -1;
    } else if (WIFEXITED(st)) {
        ch->code = WEXITSTATUS(st);
        ch->sig = 0;
    } else if (WIFSIGNALED(st)) {
        ch->code = -1;
        ch->sig = WTERMSIG(st);
    } else {
        return;
    }
    ch->done = true;
}

/* What the poll waits for, for ch's end. */
static int child_ident(const bhop_child *ch, uint32_t *events)
{
#if defined(BHOP_EPOLL)
    *events = BHOP_FD_READ;
    return ch->pidfd;
#else
    *events = BHOP_FD_PROC;
    return (int)ch->pid;
#endif
}

static void child_free(bhop_child *ch)
{
    if (ch->pidfd >= 0)
        close(ch->pidfd);
    free(ch);
}

/* A dropped child that the poll cannot wait for: a thread waits for its
 * end, then reaps it. */
static void *child_reap_thread(void *arg)
{
    bhop_child *ch = arg;
    siginfo_t si;
    while (waitid(P_PID, (id_t)ch->pid, &si, WEXITED | WNOWAIT) < 0 && errno == EINTR) {
    }
    lk_lock(&ch->lk);
    child_reap_locked(ch);
    lk_unlock(&ch->lk);
    child_free(ch);
    return NULL;
}

static void child_reap_later(bhop_child *ch)
{
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&a, (size_t)BHOP_STACK_RESERVE + 65536);
    pthread_t th;
    if (pthread_create(&th, &a, child_reap_thread, ch) != 0)
        free(ch);               /* left a zombie, as a C program that never waits */
    pthread_attr_destroy(&a);
}

/* The poller's call for a dropped child's end: it reaps the child and
 * frees its record, or arms the registration again if the child has not
 * ended (a spurious event). */
static void child_orphan(rt_prec *r)
{
    bhop_child *ch = r->arg;
    lk_lock(&ch->lk);
    child_reap_locked(ch);
    bool done = ch->done;
    lk_unlock(&ch->lk);
    pthread_mutex_lock(&rt_poll.mx);
    uint64_t key = prec_key(r->idx);
    pthread_mutex_unlock(&rt_poll.mx);
    if (!done && poll_rearm(r->fd, r->events, key) == 0)
        return;
    poll_del(r->fd, r->events);
    pthread_mutex_lock(&rt_poll.mx);
    prec_free(r->idx);
    pthread_mutex_unlock(&rt_poll.mx);
    if (done)
        child_free(ch);
    else
        child_reap_later(ch);
}

/* Registers a dropped child's end with the poll, for child_orphan. */
static void child_orphan_watch(bhop_child *ch)
{
    pthread_once(&rt_poll.once, poll_init);
    uint32_t ev;
    int id = child_ident(ch, &ev);
    pthread_mutex_lock(&rt_poll.mx);
    uint32_t idx = prec_new(NULL, child_orphan, ch);
    rt_prec *r = prec_at(idx);
    r->fd = id;
    r->events = ev;
    uint64_t key = prec_key(idx);
    pthread_mutex_unlock(&rt_poll.mx);
    int e = poll_add(id, ev, key);
    if (e == 0) {
        return;
    }
    pthread_mutex_lock(&rt_poll.mx);
    prec_free(idx);
    pthread_mutex_unlock(&rt_poll.mx);
    lk_lock(&ch->lk);
    child_reap_locked(ch);      /* ESRCH (kqueue): it has ended */
    bool done = ch->done;
    lk_unlock(&ch->lk);
    if (done)
        child_free(ch);
    else
        child_reap_later(ch);
}

BHOP_RT_WEAK void *bhop_child_watch(intptr_t pid, int *err)
{
    bhop_child *ch = calloc(1, sizeof *ch);
    if (!ch)
        out_of_memory("a child process's record");
    ch->pid = pid;
    ch->pidfd = -1;
#if defined(BHOP_EPOLL)
    int fd = (int)syscall(SYS_pidfd_open, pid, 0);
    if (fd < 0) {
        /* No way to wait for it as a blocking operation: it is ended. */
        *err = errno;
        kill(pid, SIGKILL);


        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
        }


        free(ch);
        return NULL;
    }
    ch->pidfd = fd;
#endif
    *err = 0;
    return ch;
}

static int child_wait(bhop_child *ch, int *code, int *sig);

BHOP_RT_WEAK int bhop_child_wait(void *child, int *code, int *sig)
{

    int r = child_wait(child, code, sig);

    return r;
}

static int child_wait(bhop_child *ch, int *code, int *sig)
{
    bhop_task *t = self_task();
    for (;;) {
        rt_safe_point();
        lk_lock(&ch->lk);
        if (rt_cancelled(t, NULL)) {
            /* A cancelled wait kills the child (std.md 6), and reaps
             * nothing, also in code cancelled before it began (4.3). */
            if (!ch->done)
                kill(ch->pid, SIGKILL);
            lk_unlock(&ch->lk);
            return 1;
        }
        if (!ch->done)
            child_reap_locked(ch);
        if (ch->done) {
            *code = ch->code;
            *sig = ch->sig;
            lk_unlock(&ch->lk);
            return 0;
        }
        lk_unlock(&ch->lk);
        uint32_t ev;
        int id = child_ident(ch, &ev);
        int r = bhop_wait_fd(id, ev, INT64_MAX);
        /* Cancelled: the loop's first check kills it. No registration:
         * the loop looks again in a while. */
        if (r < 0 && r != -ECANCELED && bhop_sleep_ns(1000000))
            continue;
    }
}

BHOP_RT_WEAK int bhop_child_kill(void *child)
{
    bhop_child *ch = child;
    int r = 0;
    lk_lock(&ch->lk);
    if (!ch->done && kill(ch->pid, SIGKILL) < 0)
        r = errno;
    lk_unlock(&ch->lk);
    return r;
}

/* Command.output cancelled (std.md 6): kills the child and reaps it,
 * which is not cancelled. A killed child ends soon, so the wait for it is
 * a C call, which the monitor hands off if it lasts. */
BHOP_RT_WEAK void bhop_child_end(void *child)
{
    bhop_child *ch = child;

    lk_lock(&ch->lk);
    if (!ch->done)
        kill(ch->pid, SIGKILL);
    bool done = ch->done;
    lk_unlock(&ch->lk);
    if (!done) {
        siginfo_t si;

        while (waitid(P_PID, (id_t)ch->pid, &si, WEXITED | WNOWAIT) < 0 && errno == EINTR) {
        }

        lk_lock(&ch->lk);
        child_reap_locked(ch);
        lk_unlock(&ch->lk);
    }

}

BHOP_RT_WEAK void bhop_child_release(void *child)
{
    bhop_child *ch = child;
    lk_lock(&ch->lk);
    if (!ch->done)
        child_reap_locked(ch);
    bool done = ch->done;
    lk_unlock(&ch->lk);
    if (done) {
        child_free(ch);
        return;
    }
    child_orphan_watch(ch);
}

#ifdef __APPLE__
_Noreturn
#endif
/* The assembly trampoline also calls this without a C reference. */
BHOP_RT_WEAK __attribute__((cold, used)) void bhop_stack_slow(uintptr_t need, const char *file, uint32_t line, uint32_t col)
{
#ifdef __APPLE__
    (void)need;
#else
    uintptr_t limit = bhop_stack_limit;
    if (!limit || (intptr_t)(need - limit) >= 0)
        return;
#endif
    /* Below the limit: the panic runs in the reserve under it. */
    rt_limit_set(0);
    bhop_panic("stack-overflow", "the task's stack is exhausted", file, line, col);
}
