/* Windows CRT pipe descriptors. Queue registrations are one-shot and belong
 * to the controller. A readiness probe never consumes bytes from the pipe. */
#include <winternl.h>

typedef struct {
    ULONG type, configuration, instances, current_instances, inbound_quota;
    ULONG read_available, outbound_quota, write_available, state, end;
} WinPipeLocalInfo;

typedef NTSTATUS (NTAPI *WinQueryFile)(HANDLE, PIO_STATUS_BLOCK, void *, ULONG, FILE_INFORMATION_CLASS);
static INIT_ONCE query_once = INIT_ONCE_STATIC_INIT;
static WinQueryFile query_file;

static BOOL CALLBACK win_load_query(PINIT_ONCE once, void *arg, void **context)
{
    (void)once;
    (void)arg;
    (void)context;
    query_file = (WinQueryFile)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationFile");
    return TRUE;
}

static int win_pipe_error(DWORD error)
{
    switch (error) {
    case ERROR_NO_DATA: case ERROR_BROKEN_PIPE: case ERROR_PIPE_NOT_CONNECTED: return EPIPE;
    case ERROR_INVALID_HANDLE: return EBADF;
    case ERROR_ACCESS_DENIED: return EACCES;
    case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: return ENOSPC;
    case ERROR_INVALID_PARAMETER: return EINVAL;
    case ERROR_NOT_ENOUGH_MEMORY: return ENOMEM;
    default: return EIO;
    }
}

/* See MS-FSCC FilePipeLocalInformation. The quotas and byte counts describe
 * the caller's end. Configuration describes the direction at the server. */
enum {
    WIN_PIPE_LOCAL_INFORMATION = 24,
    WIN_PIPE_INBOUND = 0, WIN_PIPE_OUTBOUND = 1, WIN_PIPE_DUPLEX = 2,
    WIN_PIPE_CONNECTED = 3, WIN_PIPE_SERVER_END = 1
};

static void win_invalid_fd(const wchar_t *expr, const wchar_t *function,
                           const wchar_t *file, unsigned line, uintptr_t reserved)
{
    (void)expr;
    (void)function;
    (void)file;
    (void)line;
    (void)reserved;
}

static HANDLE win_fd_handle(int fd)
{
    /* The UCRT invalid-parameter handler otherwise terminates the process
     * for an out-of-range descriptor supplied by FFI. */
    _invalid_parameter_handler old = _set_thread_local_invalid_parameter_handler(win_invalid_fd);
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    _set_thread_local_invalid_parameter_handler(old);
    return (intptr_t)h == -2 ? INVALID_HANDLE_VALUE : h;
}

/* Winsock SOCKETs are pointer-sized and closed by closesocket. Keep them
 * out of the CRT descriptor range. A ReadWatch gets its own entry so that
 * one-shot registrations have distinct tokens and survive the owner's close. */
enum { WIN_SOCKET_BASE = 0x40000000 };
typedef struct {
    SOCKET socket;
    unsigned refs;
} WinSocket;
static SRWLOCK socket_lock = SRWLOCK_INIT;
typedef struct {
    WinSocket *socket;
    size_t next_free;
} WinSocketSlot;
static WinSocketSlot *socket_slots;
static size_t socket_capacity, socket_count;
static size_t free_socket_slot = SIZE_MAX;

static int win_socket_slot(WinSocket *s)
{
    size_t i = free_socket_slot;
    if (i != SIZE_MAX) {
        free_socket_slot = socket_slots[i].next_free;
    } else {
        if (socket_count == socket_capacity) {
            size_t cap = socket_capacity ? socket_capacity * 2 : 16;
            if (cap > WIN_SOCKET_BASE)
                return -EMFILE;
            WinSocketSlot *slots = realloc(socket_slots, cap * sizeof *slots);
            if (!slots)
                return -ENOMEM;
            socket_slots = slots;
            socket_capacity = cap;
        }
        i = socket_count++;
    }
    socket_slots[i].socket = s;
    s->refs++;
    return WIN_SOCKET_BASE + (int)i;
}

int32_t bhop_win_socket_adopt(uintptr_t socket)
{
    if (socket == INVALID_SOCKET)
        return -EBADF;
    WinSocket *s = malloc(sizeof *s);
    if (!s)
        return -ENOMEM;
    *s = (WinSocket){ .socket = socket };
    AcquireSRWLockExclusive(&socket_lock);
    int fd = win_socket_slot(s);
    ReleaseSRWLockExclusive(&socket_lock);
    if (fd < 0)
        free(s);
    return fd;
}

static WinSocket *win_socket_lookup(int fd)
{
    size_t slot = (unsigned)fd - (unsigned)WIN_SOCKET_BASE;
    return slot < socket_count ? socket_slots[slot].socket : NULL;
}

uintptr_t bhop_win_socket_borrow(int32_t fd)
{
    AcquireSRWLockShared(&socket_lock);
    WinSocket *s = win_socket_lookup(fd);
    SOCKET socket = s ? s->socket : INVALID_SOCKET;
    ReleaseSRWLockShared(&socket_lock);
    return socket;
}

static int win_socket_errno(void)
{
    switch (WSAGetLastError()) {
    case WSAENOTSOCK: return EBADF;
    case WSAEINTR: return EINTR;
    case WSAENOBUFS: return ENOMEM;
    case WSAEINVAL: return EINVAL;
    case WSAEWOULDBLOCK: return EAGAIN;
    default: return EIO;
    }
}

static int win_close_fd(int fd)
{
    if (fd < WIN_SOCKET_BASE)
        return _close(fd) == 0 ? 0 : -errno;
    AcquireSRWLockExclusive(&socket_lock);
    WinSocket *s = win_socket_lookup(fd);
    if (s) {
        size_t i = (size_t)(fd - WIN_SOCKET_BASE);
        socket_slots[i].socket = NULL;
        socket_slots[i].next_free = free_socket_slot;
        free_socket_slot = i;
        if (--s->refs)
            s = NULL;
    } else {
        ReleaseSRWLockExclusive(&socket_lock);
        return -EBADF;
    }
    ReleaseSRWLockExclusive(&socket_lock);
    if (!s)
        return 0;
    int r = closesocket(s->socket) ? -win_socket_errno() : 0;
    free(s);
    return r;
}

static int win_console_ready(HANDLE h, uint32_t events)
{
    DWORD mode, count;
    if (!GetConsoleMode(h, &mode))
        return -ENOTSUP;
    if (!GetNumberOfConsoleInputEvents(h, &count))
        return events & BHOP_FD_WRITE ? 1 : -EACCES; /* output screen buffer */
    if (!(events & BHOP_FD_READ))
        return -EACCES;
    if (!count)
        return 0;
    INPUT_RECORD local[32];
    INPUT_RECORD *records = count <= 32 ? local : malloc((size_t)count * sizeof *records);
    if (!records)
        return -ENOMEM;
    int r = 0;
    if (!PeekConsoleInputW(h, records, count, &count))
        r = -win_pipe_error(GetLastError());
    else {
        for (DWORD i = 0; i < count; ++i) {
            if (records[i].EventType != KEY_EVENT)
                continue;
            KEY_EVENT_RECORD key = records[i].Event.KeyEvent;
            if (!key.bKeyDown || !key.uChar.UnicodeChar)
                continue;
            if (!(mode & ENABLE_LINE_INPUT) || key.uChar.UnicodeChar == L'\r' || key.uChar.UnicodeChar == L'\n') {
                r = 1;
                break;
            }
        }
    }
    if (records != local)
        free(records);
    return r;
}

static WSAPOLLFD win_socket_pollfd(int fd, uint32_t events)
{
    WSAPOLLFD poll = { .fd = bhop_win_socket_borrow(fd) };
    if (events & BHOP_FD_READ) poll.events |= POLLRDNORM;
    if (events & BHOP_FD_WRITE) poll.events |= POLLWRNORM;
    return poll;
}

static int win_probe(int fd, uint32_t events)
{
    if (!events || (events & ~(BHOP_FD_READ | BHOP_FD_WRITE)))
        return -EINVAL;
    if (fd >= WIN_SOCKET_BASE) {
        WSAPOLLFD poll = win_socket_pollfd(fd, events);
        if (poll.fd == INVALID_SOCKET)
            return -EBADF;
        if (WSAPoll(&poll, 1, 0) < 0)
            return -win_socket_errno();
        if (poll.revents & POLLNVAL)
            return -EBADF;
        return !!poll.revents;
    }
    HANDLE h = win_fd_handle(fd);
    if (h == INVALID_HANDLE_VALUE)
        return -EBADF;
    DWORD type = GetFileType(h);
    if (type == FILE_TYPE_DISK)
        return 1;
    if (type == FILE_TYPE_CHAR)
        return win_console_ready(h, events);
    if (type != FILE_TYPE_PIPE)
        return -ENOTSUP;

    InitOnceExecuteOnce(&query_once, win_load_query, NULL, NULL);
    if (!query_file)
        return -ENOTSUP;
    WinPipeLocalInfo info;
    IO_STATUS_BLOCK status = { .Status = (NTSTATUS)0x103L };
    NTSTATUS rc = query_file(h, &status, &info, sizeof info, (FILE_INFORMATION_CLASS)WIN_PIPE_LOCAL_INFORMATION);
    if (rc == (NTSTATUS)0x103L) { /* STATUS_PENDING on an asynchronous handle */
        do {
            WaitForSingleObject(h, INFINITE);
        } while (status.Status == (NTSTATUS)0x103L);
        rc = status.Status;
    }
    if (rc < 0) {
        /* STATUS_PIPE_DISCONNECTED, STATUS_PIPE_CLOSING, STATUS_PIPE_BROKEN. */
        if (rc == (NTSTATUS)0xc00000b0L || rc == (NTSTATUS)0xc00000b1L || rc == (NTSTATUS)0xc000014bL)
            return 1;
        return -EIO;
    }
    bool server = info.end == WIN_PIPE_SERVER_END;
    bool readable = info.configuration == WIN_PIPE_DUPLEX ||
                    info.configuration == (server ? WIN_PIPE_INBOUND : WIN_PIPE_OUTBOUND);
    bool writable = info.configuration == WIN_PIPE_DUPLEX ||
                    info.configuration == (server ? WIN_PIPE_OUTBOUND : WIN_PIPE_INBOUND);
    if (!((events & BHOP_FD_READ) && readable) && !((events & BHOP_FD_WRITE) && writable))
        return -EACCES;
    if (info.state != WIN_PIPE_CONNECTED)
        return 1;
    return ((events & BHOP_FD_READ) && readable && info.read_available) ||
           ((events & BHOP_FD_WRITE) && writable && info.write_available);
}

/* External writers can use WriteFile without entering the runtime. Resample
 * their pipes at most every 5 ms, waking immediately on scope cancellation. */
static int win_io_pause(int64_t deadline, bool wait)
{
    AcquireSRWLockExclusive(&tasks_lock);
    int64_t now = win_now_ns(), until = deadline;
    int result = 0;
    if (scope_cancelled(thread_task.scope, now, &until, true))
        result = -ECANCELED;
    else if (wait && now >= deadline)
        result = -ETIMEDOUT;
    else if (wait) {
        int64_t next = win_after(now, 5000000);
        win_wait_event(now, until < next ? until : next);
    }
    ReleaseSRWLockExclusive(&tasks_lock);
    return result;
}

int bhop_wait_fds(const int32_t *fds, uint32_t n, uint32_t events, int64_t until)
{
    if (n > 4)
        return -EINVAL;
    for (;;) {
        int r = win_io_pause(until, false), mask = 0;
        if (r)
            return r;
        for (uint32_t i = 0; i < n; i++) {
            if (fds[i] < 0)
                continue;
            r = win_probe(fds[i], events);
            if (r < 0)
                return r;
            if (r)
                mask |= 1 << i;
        }
        if (mask)
            return mask;
        r = win_io_pause(until, true);
        if (r)
            return r;
    }
}

int bhop_wait_fd(int32_t fd, uint32_t events, int64_t until)
{
    if (fd < 0)
        return -EBADF;
    int n = bhop_wait_fds(&fd, 1, events, until);
    return n < 0 ? n : 0;
}

int32_t bhop_watch_dup(int32_t fd)
{
    if (fd >= WIN_SOCKET_BASE) {
        AcquireSRWLockExclusive(&socket_lock);
        WinSocket *s = win_socket_lookup(fd);
        int dupfd = s ? win_socket_slot(s) : -EBADF;
        ReleaseSRWLockExclusive(&socket_lock);
        return dupfd;
    }
    HANDLE h = win_fd_handle(fd), copy;
    if (h == INVALID_HANDLE_VALUE)
        return -EBADF;
    if (!DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS))
        return -win_pipe_error(GetLastError());
    int dupfd = _open_osfhandle((intptr_t)copy, _O_BINARY | _O_NOINHERIT);
    if (dupfd < 0) {
        int err = errno;
        CloseHandle(copy);
        return -err;
    }
    return dupfd;
}

void bhop_watch_close(int32_t fd) { win_close_fd(fd); }

typedef struct {
    int fd;
    uint32_t events;
    uintptr_t token;
    size_t next;
} WinWatch;

typedef struct {
    WinWatch *items;
    size_t *buckets; /* links are dense item indices plus one */
    size_t count, capacity;
} WinPoll;

static size_t *win_watch_link(WinPoll *q, int fd)
{
    size_t *link = &q->buckets[(unsigned)fd & (q->capacity - 1)];
    while (*link && q->items[*link - 1].fd != fd)
        link = &q->items[*link - 1].next;
    return link;
}

static void win_watch_remove(WinPoll *q, size_t i)
{
    *win_watch_link(q, q->items[i].fd) = q->items[i].next;
    size_t last = --q->count;
    if (i != last) {
        *win_watch_link(q, q->items[last].fd) = i + 1;
        q->items[i] = q->items[last];
    }
}

intptr_t bhop_poll_open(void)
{
    WinPoll *q = calloc(1, sizeof *q);
    return q ? (intptr_t)q : -ENOMEM;
}

void bhop_poll_close(intptr_t handle)
{
    WinPoll *q = (WinPoll *)handle;
    free(q->buckets);
    free(q->items);
    free(q);
}

int32_t bhop_poll_del(intptr_t handle, int32_t fd)
{
    WinPoll *q = (WinPoll *)handle;
    size_t entry = q->count ? *win_watch_link(q, fd) : 0;
    if (entry)
        win_watch_remove(q, entry - 1);
    return 0;
}

int32_t bhop_poll_arm(intptr_t handle, int32_t fd, uint32_t events, uintptr_t token)
{
    WinPoll *q = (WinPoll *)handle;
    if (fd >= WIN_SOCKET_BASE) {
        /* Registration only records interest. Fetch or park checks readiness. */
        if (!events || (events & ~(BHOP_FD_READ | BHOP_FD_WRITE)))
            return -EINVAL;
        if (bhop_win_socket_borrow(fd) == INVALID_SOCKET)
            return -EBADF;
    } else {
        int r = win_probe(fd, events);
        if (r < 0)
            return r;
        if (GetFileType(win_fd_handle(fd)) == FILE_TYPE_DISK)
            return 1;
    }
    size_t entry = q->count ? *win_watch_link(q, fd) : 0;
    if (entry) {
        q->items[entry - 1].events = events;
        q->items[entry - 1].token = token;
        return 0;
    }
    if (q->count == q->capacity) {
        if (q->capacity > SIZE_MAX / 2 / sizeof *q->items)
            return -ENOMEM;
        size_t capacity = q->capacity ? 2 * q->capacity : 8;
        size_t *buckets = calloc(capacity, sizeof *buckets);
        if (!buckets)
            return -ENOMEM;
        WinWatch *items = realloc(q->items, capacity * sizeof *items);
        if (!items) {
            free(buckets);
            return -ENOMEM;
        }
        free(q->buckets);
        q->buckets = buckets;
        q->items = items;
        for (size_t i = 0; i < q->count; i++) {
            size_t bucket = (unsigned)items[i].fd & (capacity - 1);
            items[i].next = buckets[bucket];
            buckets[bucket] = i + 1;
        }
        q->capacity = capacity;
    }
    size_t bucket = (unsigned)fd & (q->capacity - 1);
    q->items[q->count] = (WinWatch){fd, events, token, q->buckets[bucket]};
    q->buckets[bucket] = ++q->count;
    return 0;
}

int32_t bhop_poll_add(intptr_t q, int32_t fd, uintptr_t token)
{
    return bhop_poll_arm(q, fd, BHOP_FD_READ, token);
}

static int win_poll_ready(WinPoll *q, uintptr_t *tokens, int32_t *errors, uint32_t cap, bool consume)
{
    uint32_t n = 0;
    /* Walk backwards so removing a one-shot registration only moves an
     * already inspected item. Batch socket probes without allocating in
     * the readiness path. A batch error is diagnosed per registration. */
    for (size_t end = q->count; end && n < cap;) {
        WSAPOLLFD sockets[64];
        int ready[64];
        unsigned index[64], nsockets = 0;
        size_t count = end < 64 ? end : 64;
        size_t begin = end - count;
        for (size_t j = 0; j < count; ++j) {
            WinWatch *w = &q->items[begin + j];
            if (w->fd < WIN_SOCKET_BASE) {
                ready[j] = win_probe(w->fd, w->events);
                continue;
            }
            WSAPOLLFD poll = win_socket_pollfd(w->fd, w->events);
            if (poll.fd == INVALID_SOCKET) {
                ready[j] = -EBADF;
                continue;
            }
            index[nsockets] = (unsigned)j;
            sockets[nsockets++] = poll;
        }
        if (nsockets) {
            int result = WSAPoll(sockets, nsockets, 0);
            for (unsigned k = 0; k < nsockets; ++k) {
                unsigned j = index[k];
                WinWatch *w = &q->items[begin + j];
                short flags = sockets[k].revents;
                ready[j] = result < 0 ? win_probe(w->fd, w->events)
                         : (flags & POLLNVAL) ? -EBADF : !!flags;
            }
        }
        for (size_t j = count; j && n < cap; --j) {
            int r = ready[j - 1];
            if (!r)
                continue;
            if (!consume)
                return 1;
            WinWatch *w = &q->items[begin + j - 1];
            tokens[n] = w->token;
            errors[n++] = r < 0 ? -r : 0;
            win_watch_remove(q, begin + j - 1);
        }
        end = begin;
    }
    return (int)n;
}

int32_t bhop_poll_fetch(intptr_t q, uintptr_t *tokens, int32_t *errors, uint32_t cap)
{
    return win_poll_ready((WinPoll *)q, tokens, errors, cap > 64 ? 64 : cap, true);
}

/* Winsock can wake the thread as soon as a socket becomes ready. A wait on
 * task_events alone sleeps through socket arrivals. Keep the wait bounded
 * so a scope cancellation is observed even if the sockets stay idle. */
static int win_poll_pause(WinPoll *q, int64_t deadline)
{
    WSAPOLLFD sockets[64];
    if (!q->count || q->count > sizeof sockets / sizeof sockets[0])
        return win_io_pause(deadline, true);
    for (size_t i = 0; i < q->count; i++) {
        WinWatch *w = &q->items[i];
        if (w->fd < WIN_SOCKET_BASE)
            return win_io_pause(deadline, true);
        sockets[i] = win_socket_pollfd(w->fd, w->events);
        if (sockets[i].fd == INVALID_SOCKET)
            return 0; /* let the next fetch report the watch error */
    }

    AcquireSRWLockExclusive(&tasks_lock);
    int64_t now = win_now_ns(), until = deadline;
    bool cancelled = scope_cancelled(thread_task.scope, now, &until, true);
    ReleaseSRWLockExclusive(&tasks_lock);
    if (cancelled)
        return -ECANCELED;
    if (now >= deadline)
        return -ETIMEDOUT;
    int64_t end = win_after(now, 5000000);
    if (until < end)
        end = until;
    int ms = end > now ? (int)((end - now + 999999) / 1000000) : 0;
    if (WSAPoll(sockets, (ULONG)q->count, ms) < 0)
        return win_io_pause(deadline, true);
    return 0;
}

int32_t bhop_poll_park(intptr_t q, int64_t until)
{
    for (;;) {
        if (win_io_pause(until, false))
            return 2;
        if (win_poll_ready((WinPoll *)q, NULL, NULL, 1, false))
            return 0;
        int r = win_poll_pause((WinPoll *)q, until);
        if (r)
            return r == -ECANCELED ? 2 : 1;
    }
}

int32_t bhop_poll_wait(intptr_t q, uintptr_t *tokens, int32_t *errors, uint32_t cap, int64_t until)
{
    if (!cap)
        return 0;
    for (;;) {
        int r = win_io_pause(until, false);
        if (r)
            return r;
        r = bhop_poll_fetch(q, tokens, errors, cap);
        if (r)
            return r;
        r = win_poll_pause((WinPoll *)q, until);
        if (r)
            return r == -ETIMEDOUT ? 0 : r;
    }
}

/* std/os owns these pipe ends. Nonblocking mode keeps a competing reader
 * or writer from trapping a task in the kernel after a readiness check. */
static int64_t win_pipe_transfer(int fd, void *buf, uint64_t len, bool write)
{
    int r = win_io_pause(INT64_MAX, false);
    if (r || !len)
        return r;
    HANDLE h = win_fd_handle(fd);
    if (h == INVALID_HANDLE_VALUE)
        return -EBADF;
    DWORD mode = PIPE_NOWAIT;
    DWORD current;
    while ((!GetNamedPipeHandleStateW(h, &current, NULL, NULL, NULL, NULL, 0) || !(current & PIPE_NOWAIT))
           && !SetNamedPipeHandleState(h, &mode, NULL, NULL)) {
        DWORD error = GetLastError();
        if (error != ERROR_PIPE_BUSY) {
            int err = win_pipe_error(error);
            return !write && err == EPIPE ? 0 : -err;
        }
        /* The kernel can defer a mode change until buffered writes drain. */
        r = win_io_pause(INT64_MAX, true);
        if (r)
            return r;
    }
    DWORD count = len > MAXDWORD ? MAXDWORD : (DWORD)len;
    for (;;) {
        /* A pending reader can consume the pipe's entire write quota.
         * A nonblocking write can still satisfy that reader directly. */
        if (!write) {
            r = bhop_wait_fd(fd, BHOP_FD_READ, INT64_MAX);
            if (r < 0)
                return r;
        }
        DWORD done = 0;
        BOOL ok = write ? WriteFile(h, buf, count, &done, NULL) : ReadFile(h, buf, count, &done, NULL);
        if (ok && (!write || done))
            return done;
        /* A nonblocking write that exceeds the pipe quota can succeed with
         * zero bytes. Try a smaller prefix before parking so callers see
         * progress made before cancellation or a broken pipe. */
        if (ok && write && count > 1) {
            count /= 2;
            continue;
        }
        if (!ok) {
            DWORD err = GetLastError();
            if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED || (write && err == ERROR_NO_DATA))
                return write ? -EPIPE : 0;
            if (err != ERROR_NO_DATA)
                return -win_pipe_error(err);
        }
        r = win_io_pause(INT64_MAX, true);
        if (r)
            return r;
    }
}

int64_t bhop_fd_read(int32_t fd, void *p, uint64_t n) { return win_pipe_transfer(fd, p, n, false); }
int64_t bhop_fd_write(int32_t fd, const void *p, uint64_t n) { return win_pipe_transfer(fd, (void *)p, n, true); }

/* Inherited handles can be synchronous and shared with another process.
 * Leave their pipe mode alone. Only the helper's pending I/O is cancelled. */
typedef struct {
    HANDLE handle;
    void *buf;
    DWORD count;
    bool write;
    atomic_bool cancelled;
    int64_t result;
} WinStreamTransfer;

static int64_t win_stream_once(WinStreamTransfer *op)
{
    DWORD done = 0;
    BOOL ok = op->write ? WriteFile(op->handle, op->buf, op->count, &done, NULL)
                        : ReadFile(op->handle, op->buf, op->count, &done, NULL);
    if (done || ok)
        return op->write && !done ? -EAGAIN : (int64_t)done;
    DWORD err = GetLastError();
    if (err == ERROR_OPERATION_ABORTED)
        return -ECANCELED;
    if (!op->write) {
        if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED || err == ERROR_HANDLE_EOF)
            return 0;
        if (err == ERROR_NO_DATA)
            return -EAGAIN; /* Empty nonblocking pipe inherited from another process. */
    }
    return -win_pipe_error(err);
}

static unsigned __stdcall win_stream_transfer(void *arg)
{
    WinStreamTransfer *op = arg;
    for (;;) {
        while (!TryAcquireSRWLockExclusive(&output_lock)) {
            if (atomic_load(&op->cancelled))
                return 0;
            Sleep(1);
        }
        /* Flush the prompt before input, or queued print output before a
         * write. A blocked input read must leave other tasks free to print. */
        int flush_error = 0;
        if (!atomic_load(&op->cancelled) && fflush(stdout) != 0)
            flush_error = errno ? errno : EIO;
        if (!op->write)
            ReleaseSRWLockExclusive(&output_lock);
        if (atomic_load(&op->cancelled))
            op->result = -ECANCELED;
        else if (op->write && flush_error)
            op->result = -flush_error;
        else
            op->result = win_stream_once(op);
        if (op->write)
            ReleaseSRWLockExclusive(&output_lock);
        if (op->result != -EAGAIN)
            return 0;
        op->result = -ECANCELED;
        Sleep(1);
    }
}

static int64_t win_standard_io(int fd, void *p, uint64_t n, bool write)
{
    int r = win_io_pause(INT64_MAX, false);
    if (r || !n)
        return r;
    HANDLE h = win_fd_handle(fd);
    if (h == INVALID_HANDLE_VALUE)
        return -EBADF;
    DWORD count = n > MAXDWORD ? MAXDWORD : (DWORD)n;
    /* A synchronous write can wait for the full request. Return a prefix
     * to Writer before a later write fills the pipe and is cancelled. */
    if (thread_task.scope && write && GetFileType(h) == FILE_TYPE_PIPE && count > 4096)
        count = 4096;
    WinStreamTransfer op = { .handle = h, .buf = p, .count = count,
                             .write = write, .result = -ECANCELED };
    if (!thread_task.scope) {
        win_stream_transfer(&op);
        return op.result;
    }
    HANDLE thread = (HANDLE)_beginthreadex(NULL, 0, win_stream_transfer, &op, 0, NULL);
    if (!thread)
        return -errno;
    while (WaitForSingleObject(thread, 5) == WAIT_TIMEOUT) {
        if (win_io_pause(INT64_MAX, false)) {
            atomic_store(&op.cancelled, true);
            /* Cancellation can precede entry into ReadFile/WriteFile. Retry
             * until the thread has finished using the caller's buffer. */
            CancelSynchronousIo(thread);
        }
    }
    CloseHandle(thread);
    return op.result;
}

int64_t bhop_stream_read(int32_t fd, uint8_t *p, uint64_t n)
{
    return win_standard_io(fd, p, n, false);
}

int64_t bhop_stream_write(int32_t fd, const uint8_t *p, uint64_t n)
{
    return win_standard_io(fd, (void *)p, n, true);
}

int64_t bhop_stream_flush(int32_t fd)
{
    AcquireSRWLockExclusive(&output_lock);
    int r = fflush(fd == 2 ? stderr : stdout) == 0 ? 0 : -errno;
    ReleaseSRWLockExclusive(&output_lock);
    return r;
}
