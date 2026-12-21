/* The runtime of programs built by bhopc (bhop_rt.h, README.md). */
#define _GNU_SOURCE /* clock_gettime, pthread_getattr_np */
#include "bhop_rt.h"
#include "bhop_stack.h"

#include <errno.h>
#include <fcntl.h>
#include <fenv.h>
#include <limits.h>
#ifdef __linux__
#include <malloc.h>
#endif
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#ifdef __linux__
#include <linux/futex.h>
#include <linux/membarrier.h>
#ifdef BHOP_NATIVE_STACK_GUARDS
#include <dlfcn.h>
#include <sys/auxv.h>
#endif
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#define BHOP_EPOLL 1
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
#include <sys/event.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
#define BHOP_KQUEUE 1
#endif
#if defined(__linux__) && defined(__aarch64__) && !defined(BHOP_NATIVE_STACK_GUARDS)
#include <sys/auxv.h>
#endif
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <unwind.h>
#ifdef BHOP_STACK_PC
#include <elf.h>
#include <link.h>
#endif
#if defined(__GLIBC__) || defined(__linux__)
#include <stdio_ext.h>
#define BHOP_HAVE_FPENDING 1
#endif

/* ---- Process entry ------------------------------------------------------------ */

/* The lock of the standard streams: every write of a whole message takes
 * it. The panic reporter holds it through process termination so its
 * report is the last output (test contract 2). */
static pthread_mutex_t out_lock = PTHREAD_MUTEX_INITIALIZER;
static void rt_safe_point(void);
static void rt_wait_threads(void);
static void rt_report_leaks(void);
static void rt_abandon(void *p);
static void rt_stack_limit_init(int os_main);
static struct bhop_task *self_task(void);

/* ---- Per-task state (DESIGN.md 7.2) ------------------------------------------------
 *
 * What belongs to the running task lives in one block, which the task's
 * record holds (bhop_task.ts). It is reached through the thread's slot
 * bhop_cur, by bhop_ts (bhop_rt.h). Native tasks stay on their threads.
 * The block starts with what generated code reaches (bhop_tstate). The
 * thread-local variables it replaced keep their names, as macros. */

typedef struct bhop_task bhop_task;

#include "rt_object_state.h"

typedef struct rt_tstate {
    bhop_tstate pub;                 /* what generated code reaches */
    bhop_task *task;                 /* the task owning this state */
    struct box_frame *boxes;        /* rt_boxes */
    size_t nboxes, capboxes;
    RtDeferredDrops drops;
    RtDropFrames frames;
    bhop_abandon_guard *abandon_guards; /* live values in normal destruction */
    struct {                        /* lend_site */
        const char *file;
        uint32_t line, col;
    } lend_site;
    const char *join_file;          /* join_file, join_line, join_col */
    uint32_t join_line, join_col;
    struct native_task_locals *native_locals;
    void *tlocal;                   /* the task's `task_local var`s (rt_tl_init), or null */
    struct rt_mthread *thread;      /* the worker thread running the task, null on a thread of its own */
} rt_tstate;

static inline rt_tstate *rt_ts(void)
{
    return (rt_tstate *)bhop_ts();
}

void *bhop_rt_cur_ts(void)
{
    return (void *)rt_ts();
}

void *bhop_rt_ensure_ts(void)
{
    rt_tstate *ts = rt_ts();
    if (!ts) {
        (void)self_task();
        ts = rt_ts();
    }
    return (void *)ts;
}

/* The limit is read from the block; rt_limit_set changes it there and in
 * the thread's slot bhop_slimit, which generated code reads. */
#define bhop_stack_limit (bhop_ts()->stack_limit)

/* The running task, null on a thread that has no block (one C started,
 * outside a call of an exported function). */
#define rt_self (rt_task_self())
static inline bhop_task *rt_task_self(void)
{
    rt_tstate *ts = rt_ts();
    return ts ? ts->task : NULL;
}

/* Generated stack checks can name these directly in assembly. */
__attribute__((used)) __thread bhop_tstate *bhop_cur;
__attribute__((used)) __thread uintptr_t bhop_slimit;
char bhop_slot_epoch;
/* Sets the thread's errno, its address taken anew: glibc declares
 * __errno_location const, so the C compiler may keep the address across
 * a switch, after which the task may be on another thread. */
static __attribute__((noinline, unused)) void rt_errno_set(int e)
{
    errno = e;
    __asm__ volatile("" ::: "memory");
}

#if !defined(BHOP_TS_LOAD) && !defined(__APPLE__)
__attribute__((noinline)) bhop_tstate *bhop_ts(void)
{
    __asm__ volatile("" ::: "memory");
    return bhop_cur;
}

__attribute__((noinline)) uintptr_t bhop_ts_limit(void)
{
    return __atomic_load_n(&bhop_slimit, __ATOMIC_RELAXED);
}
#endif

/* Binds or detaches the thread's task and its stack limit. */
static __attribute__((noinline)) void rt_ts_set(rt_tstate *ts)
{
    bhop_cur = ts ? &ts->pub : NULL;
    __atomic_store_n(&bhop_slimit, ts ? ts->pub.stack_limit : 0, __ATOMIC_RELAXED);
    /* Reads of the slot after this are not merged with those before. */
    __asm__ volatile("" : "=m"(bhop_slot_epoch));
}

/* Changes the running task's stack limit (0: unchecked). */
static __attribute__((noinline)) void rt_limit_set(uintptr_t limit)
{
    bhop_cur->stack_limit = limit;
    __atomic_store_n(&bhop_slimit, limit, __ATOMIC_RELAXED);
}

/* io.print and kprint have no error result: when the pipe or socket they
 * write to has lost its reader, the process ends as a C program does, by
 * SIGPIPE, at once and with no cleanup (std.md 4.4). main ignores SIGPIPE
 * for std/io's writers, so the default disposition is put back and the
 * signal unblocked in this thread before it is raised. The caller holds
 * out_lock, so nothing more is written. Other write errors are ignored. */
static void rt_out_failed(int e)
{
    if (e != EPIPE)
        return;
    signal(SIGPIPE, SIG_DFL);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGPIPE);
    pthread_sigmask(SIG_UNBLOCK, &set, NULL);
    raise(SIGPIPE);
    _exit(128 + SIGPIPE);
}

static void rt_out_flush(FILE *f)
{
    errno = 0;
    if (fflush(f) != 0)
        rt_out_failed(errno);
}

/* A write of a whole message by io.print or kprint, under out_lock. To a
 * fully buffered stream (std.md 4.4), a text that does not fit in what
 * is left of the buffer first writes the buffer, so that C's stdio does
 * not split it across two writes; one larger than the buffer then goes
 * out on its own, as stdio writes it. A line-buffered stream (a
 * terminal) is written by stdio after each line feed. */
static void rt_out_write(FILE *f, const void *p, size_t n)
{
#ifdef BHOP_HAVE_FPENDING
    if (!__flbf(f) && __fpending(f) > 0 && __fpending(f) + n > __fbufsize(f))
        rt_out_flush(f);
#endif
    errno = 0;
    if (fwrite(p, 1, n, f) < n)
        rt_out_failed(errno);
}

void bhop_rt_out_lock(void) { pthread_mutex_lock(&out_lock); }
void bhop_rt_out_unlock(void) { pthread_mutex_unlock(&out_lock); }
void *bhop_rt_stdfile(int fd) { return fd == 2 ? stderr : stdout; }
void bhop_rt_safe_point(void) { rt_safe_point(); }
void bhop_rt_wait_threads(void) { rt_wait_threads(); }

static void rt_prof_flush(void);

BHOP_RT_WEAK _Noreturn void bhop_exit(int status)
{
    rt_wait_threads();
    rt_prof_flush();
    pthread_mutex_lock(&out_lock);
    fflush(stdout);
    fflush(stderr);
    exit(status);
}

/* The command line, for os.args() (std.md 6). */
int bhop_argc;
char **bhop_argv;

#ifdef __linux__
extern char **environ;
BHOP_RT_WEAK char **bhop_rt_environ(void) { return environ; }
#endif

#ifndef BHOP_RT_NO_MAIN
int main(int argc, char **argv)
{
    bhop_argc = argc;
    bhop_argv = argv;
    /* A write to a pipe or socket whose reader is gone fails with EPIPE,
     * std/io's BrokenPipe, instead of ending the process (std.md 4.3).
     * std/os gives children the default dispositions back. */
    signal(SIGPIPE, SIG_IGN);
    /* The main task's record, so that a call from C on another thread is
     * known as one from a foreign thread (bhop_export_enter). */
    (void)self_task();
    rt_stack_limit_init(1);
    int status = bhop_main();
    rt_report_leaks();
    bhop_exit(status);
}
#endif

/* ---- Panics ---------------------------------------------------------------------- */

static _Noreturn void park_forever(void);
static int rt_panicking;
/* Writes the whole report with one call, after everything the program wrote
 * to standard output, and exits with status 101. The first panic report is
 * the last output of the process. */
static _Noreturn void panic_report(const char *kind, const char *msg, size_t msg_len,
                                   const char *file, uint32_t line, uint32_t col)
{
    if (__atomic_exchange_n(&rt_panicking, 1, __ATOMIC_SEQ_CST))
        park_forever();
    bhop_kbuf b;
    bhop_kbuf_init(&b);
    bhop_kbuf_bytes(&b, "panic[", 6);
    bhop_kbuf_bytes(&b, kind, strlen(kind));
    bhop_kbuf_bytes(&b, "]: ", 3);
    bhop_kbuf_bytes(&b, msg, msg_len);
    bhop_kbuf_bytes(&b, "\n  at ", 6);
    bhop_kbuf_bytes(&b, file, strlen(file));
    bhop_kbuf_bytes(&b, ":", 1);
    bhop_kbuf_u64(&b, line);
    bhop_kbuf_bytes(&b, ":", 1);
    bhop_kbuf_u64(&b, col);
    bhop_kbuf_bytes(&b, "\n", 1);
    pthread_mutex_lock(&out_lock);
    fflush(stdout);
    fwrite(b.data, 1, b.len, stderr);
    fflush(stderr);
    _Exit(101);
}


BHOP_RT_WEAK _Noreturn void bhop_panic(const char *kind, const char *msg, const char *file,
                         uint32_t line, uint32_t col)
{
    panic_report(kind, msg, strlen(msg), file, line, col);
}

#include "rt_scalar.c"
#include "rt_native_ops.c"
#include "rt_native_wide.c"

BHOP_RT_WEAK _Noreturn void bhop_panic_str(const char *kind, bhop_str msg, const char *file,
                             uint32_t line, uint32_t col)
{
    panic_report(kind, (const char *)msg.ptr, (size_t)msg.len, file, line, col);
}

#include "rt_views.c"

#include "rt_str.c"
#include "rt_native_locals.c"

/* ---- Counted objects (7.7, 7.8) ------------------------------------------------- */

_Static_assert(sizeof(bhop_ref_hdr) == 32, "object header");

/* The objects alive, for the leak report (test contract 2.5). */
static uint64_t rt_nobjects;
uint64_t *bhop_rt_nobjects_ptr(void) { return &rt_nobjects; }

#include "rt_object_walk.c"

#define bhop_frames (rt_ts()->frames)
#define bhop_drops (rt_ts()->drops)
#include "rt_refs.c"

/* ---- Abandonment of stopped-task values (spec 9.10) ---------------------------
 *
 * A failed task does not release its language values. Retain their heap
 * roots explicitly, rather than relying on a dead stack or suppressing
 * LeakSanitizer. Only ownership abandoned by containment enters this
 * quarantine; ordinary dropped values and lost allocations do not. */
static bhop_ptrs rt_abandoned;
static pthread_mutex_t rt_abandoned_lock = PTHREAD_MUTEX_INITIALIZER;

static void rt_abandon(void *p)
{
    if (!p)
        return;
    pthread_mutex_lock(&rt_abandoned_lock);
    ptrs_push(&rt_abandoned, p);
    pthread_mutex_unlock(&rt_abandoned_lock);
}

/* Bridge hooks for self-hosted lib/runtime/ until rt_sched.c is ported. */
int bhop_rt_is_reaping(void)
{
    return bhop_reaping;
}

void bhop_rt_abandon(void *p)
{
    rt_abandon(p);
}

void bhop_rt_report_leaks(void)
{
    rt_report_leaks();
}

/* Snapshot representations, not a stack or a partial value's graph.
 * Word windows at every byte offset also expose packed pointer fields
 * as aligned roots to LSan. Dangling pointer bits are never followed by
 * this code; LSan's normal conservative heap scan filters them. */
static void rt_abandon_bytes(const void *value, size_t size)
{
    if (size < sizeof(void *))
        return;
    size_t n = size - sizeof(void *) + 1;
    if (n > SIZE_MAX / sizeof(void *))
        out_of_memory("retaining an abandoned value");
    void **roots = malloc(n * sizeof *roots);
    if (!roots)
        out_of_memory("retaining an abandoned value");
    for (size_t i = 0; i < n; i++)
        memcpy(&roots[i], (const char *)value + i, sizeof *roots);
    rt_abandon(roots);
}

BHOP_RT_WEAK void bhop_abandon_enter(bhop_abandon_guard *g, const void *value, size_t size)
{
    g->value = value;
    g->size = size;
    g->next = rt_ts()->abandon_guards;
    rt_ts()->abandon_guards = g;
}

BHOP_RT_WEAK void bhop_abandon_leave(bhop_abandon_guard *g)
{
    rt_ts()->abandon_guards = g->next;
}

/* Before unwinding invalidates guard addresses, snapshot only values
 * actually in destruction. A guard can name a partially released value,
 * so it must never call ordinary or abandonment glue on that value. */
static void rt_abandon_active(void)
{
    for (bhop_abandon_guard *g = rt_ts()->abandon_guards; g; g = g->next)
        rt_abandon_bytes(g->value, g->size);
    for (size_t i = 0; i < bhop_frames.len; i++)
        rt_abandon(bhop_frames.items[i].obj);
    for (size_t i = 0; i < bhop_drops.len; i++)
        rt_abandon(bhop_drops.items[i]);
    for (size_t i = 0; i < rt_nboxes; i++)
        rt_abandon(rt_boxes[i].box);
}

/* Neither the count nor the object changes: another task may still use
 * it, and its last normal release must not destroy an abandoned handle. */
BHOP_RT_WEAK void bhop_ref_reap(void *p)
{
    rt_abandon(p);
}

/* Frees the task's buffers kept between destructions, when it is over. */
static void rt_thread_free(void)
{
    free(bhop_frames.items);
    bhop_frames.items = NULL;
    bhop_frames.len = bhop_frames.cap = 0;
    free(bhop_drops.items);
    bhop_drops.items = NULL;
    bhop_drops.len = bhop_drops.cap = 0;
    free(rt_boxes);
    rt_boxes = NULL;
    rt_nboxes = rt_capboxes = 0;
    native_locals_free(&rt_ts()->native_locals);
    free(rt_ts()->tlocal);
    rt_ts()->tlocal = NULL;
    rt_ts()->pub.tl_bias = 0;
}

/* A thunk's cleanup found its call left other than by a stop: a bug. */
static _Noreturn void bhop_reap_misuse(void)
{
    pthread_mutex_lock(&out_lock);
    fflush(stdout);
    fputs("bhop runtime: internal error: a task's call left its thunk without being stopped\n", stderr);
    fflush(stderr);
    abort();
}

/* The site bhop_lend_site gave, for bhop_mutex_lock's report. */
#define lend_site (rt_ts()->lend_site)

BHOP_RT_WEAK void bhop_lend_site(const char *file, uint32_t line, uint32_t col)
{
    lend_site.file = file;
    lend_site.line = line;
    lend_site.col = col;
}

#include "rt_native_scalar.c"
#include "rt_sched.c"

#include "rt_io.c"

#ifdef BHOP_STACK_PC
/* ---- The location of a stack check (DESIGN.md 7.13) ---------------------------
 *
 * A check on x86-64 passes no location (bhop_rt.h), only its address,
 * which the line table of the executable maps to the `.bhop` line and
 * column that bhopc wrote there (DESIGN.md 6.1): the first statement of
 * the function whose check it is, an inlined one's too. The table is
 * read only for a `stack-overflow` panic, from the file, in one pass
 * over the line programs (DWARF 2 to 5): linear in its size, and nothing
 * stays mapped. Little-endian, as x86-64 is. */
typedef struct {
    const uint8_t *p, *end;
    bool bad;
} dw_cur;

static uint64_t dw_u(dw_cur *c, size_t n)
{
    if ((size_t)(c->end - c->p) < n) {
        c->bad = true;
        c->p = c->end;
        return 0;
    }
    uint64_t v = 0;
    for (size_t i = 0; i < n && i < 8; i++)
        v |= (uint64_t)c->p[i] << (8 * i);
    c->p += n;
    return v;
}

static uint64_t dw_uleb(dw_cur *c)
{
    uint64_t v = 0;
    for (unsigned shift = 0; c->p < c->end; shift += 7) {
        uint8_t b = *c->p++;
        if (shift < 64)
            v |= (uint64_t)(b & 0x7f) << shift;
        if (!(b & 0x80))
            return v;
    }
    c->bad = true;
    return 0;
}

static int64_t dw_sleb(dw_cur *c)
{
    uint64_t v = 0;
    unsigned shift = 0;
    while (c->p < c->end) {
        uint8_t b = *c->p++;
        if (shift < 64)
            v |= (uint64_t)(b & 0x7f) << shift;
        shift += 7;
        if (!(b & 0x80)) {
            if (shift < 64 && (b & 0x40))
                v |= ~(uint64_t)0 << shift;
            return (int64_t)v;
        }
    }
    c->bad = true;
    return 0;
}

static const char *dw_str(dw_cur *c)
{
    const uint8_t *z = memchr(c->p, 0, (size_t)(c->end - c->p));
    if (!z) {
        c->bad = true;
        c->p = c->end;
        return NULL;
    }
    const char *s = (const char *)c->p;
    c->p = z + 1;
    return s;
}

/* The sections the line tables need. */
typedef struct {
    const uint8_t *line, *line_str, *str;
    size_t nline, nline_str, nstr;
} dw_secs;

/* The string at offset off of a string section, or NULL. */
static const char *dw_sec_str(const uint8_t *sec, size_t n, uint64_t off)
{
    if (!sec || off >= n || !memchr(sec + off, 0, n - off))
        return NULL;
    return (const char *)sec + off;
}

/* One value of form `form` in a DWARF 5 entry: a string in *s, a number
 * in *u. False for a form a line table does not use. */
static bool dw_form(dw_cur *c, uint64_t form, size_t osize, const dw_secs *d, const char **s, uint64_t *u)
{
    *s = NULL;
    *u = 0;
    switch (form) {
    case 0x08: *s = dw_str(c); break;                                           /* string */
    case 0x0e: *s = dw_sec_str(d->str, d->nstr, dw_u(c, osize)); break;         /* strp */
    case 0x1f: *s = dw_sec_str(d->line_str, d->nline_str, dw_u(c, osize)); break; /* line_strp */
    case 0x0b: *u = dw_u(c, 1); break;                                          /* data1 */
    case 0x05: *u = dw_u(c, 2); break;                                          /* data2 */
    case 0x06: *u = dw_u(c, 4); break;                                          /* data4 */
    case 0x07: *u = dw_u(c, 8); break;                                          /* data8 */
    case 0x1e: dw_u(c, 16); break;                                              /* data16 */
    case 0x0f: *u = dw_uleb(c); break;                                          /* udata */
    case 0x0d: *u = (uint64_t)dw_sleb(c); break;                                /* sdata */
    case 0x09: dw_u(c, dw_uleb(c)); break;                                      /* block */
    default: return false;
    }
    return !c->bad;
}

/* A line program's header. */
typedef struct {
    const uint8_t *end;             /* of the unit */
    const uint8_t *prog;            /* the program */
    const uint8_t *dirs;            /* the directories (DWARF 5: their formats) */
    const uint8_t *oplen;           /* the standard opcodes' operand counts */
    unsigned version, osize, min_inst, line_range, opcode_base;
    int line_base;
} dw_lhdr;

/* Reads the header of the unit at c->p into h and leaves c at the unit's
 * end. False when it cannot be read; *next is then the unit's end, or
 * NULL when the units can no longer be followed. */
static bool dw_header(dw_cur *c, dw_lhdr *h, const uint8_t **next)
{
    *next = NULL;
    uint64_t len = dw_u(c, 4);
    h->osize = 4;
    if (len == 0xffffffffu) {
        len = dw_u(c, 8);
        h->osize = 8;
    }
    if (c->bad || len > (uint64_t)(c->end - c->p))
        return false;
    h->end = c->p + len;
    *next = h->end;
    dw_cur u = { c->p, h->end, false };
    c->p = h->end;
    h->version = (unsigned)dw_u(&u, 2);
    if (h->version < 2 || h->version > 5)
        return false;
    if (h->version >= 5 && (dw_u(&u, 1) != 8 || dw_u(&u, 1) != 0))
        return false;           /* address and segment selector sizes */
    uint64_t hlen = dw_u(&u, h->osize);
    if (u.bad || hlen > (uint64_t)(u.end - u.p))
        return false;
    h->prog = u.p + hlen;
    h->min_inst = (unsigned)dw_u(&u, 1);
    if (h->version >= 4 && dw_u(&u, 1) != 1)
        return false;           /* VLIW operations */
    dw_u(&u, 1);                /* default_is_stmt */
    h->line_base = (int8_t)dw_u(&u, 1);
    h->line_range = (unsigned)dw_u(&u, 1);
    h->opcode_base = (unsigned)dw_u(&u, 1);
    h->oplen = u.p;
    if (!h->line_range || !h->opcode_base)
        return false;
    dw_u(&u, h->opcode_base - 1);
    h->dirs = u.p;
    return !u.bad && u.p <= h->prog;
}

/* The k-th name of a DWARF 5 directory or file list at c (its formats,
 * count and entries), with its directory index; c is left after the list. */
static bool dw_entry5(dw_cur *c, const dw_lhdr *h, const dw_secs *d, uint64_t k, const char **name,
                      uint64_t *dir)
{
    uint64_t nfmt = dw_u(c, 1);
    const uint8_t *fmt = c->p;
    for (uint64_t i = 0; i < nfmt; i++) {
        dw_uleb(c);
        dw_uleb(c);
    }
    uint64_t n = dw_uleb(c);
    for (uint64_t e = 0; e < n && !c->bad; e++) {
        dw_cur f = { fmt, c->p, false };
        for (uint64_t i = 0; i < nfmt; i++) {
            uint64_t type = dw_uleb(&f), form = dw_uleb(&f), u;
            const char *s;
            if (f.bad || !dw_form(c, form, h->osize, d, &s, &u))
                return false;
            if (e == k && type == 1)        /* DW_LNCT_path */
                *name = s;
            if (e == k && type == 2)        /* DW_LNCT_directory_index */
                *dir = u;
        }
    }
    return !c->bad;
}

/* The path of file `file` of the unit h, in a new string: its directory,
 * unless it is the compilation's, then its name, as bhopc's `#line` named
 * it (relative to the working directory of the build, which bhopc maps
 * to `.`). NULL when it cannot be read. */
static char *dw_path(const dw_lhdr *h, const dw_secs *d, uint64_t file)
{
    dw_cur c = { h->dirs, h->prog, false };
    const char *name = NULL, *dirname = NULL;
    uint64_t dir = 0;
    if (h->version >= 5) {
        dw_cur dirs = c, files = c;
        uint64_t u;
        if (!dw_entry5(&files, h, d, UINT64_MAX, &name, &u) || !dw_entry5(&files, h, d, file, &name, &dir)
            || !name)
            return NULL;
        if (dir && !dw_entry5(&dirs, h, d, dir, &dirname, &u))
            return NULL;
    } else {
        /* The directories and files count from 1; directory 0 is the
         * compilation's. */
        uint64_t ndir = 0;
        const uint8_t *dir0 = c.p;
        for (const char *s; (s = dw_str(&c)) && *s;)
            ndir++;
        for (uint64_t i = 1; !name; i++) {
            const char *s = dw_str(&c);
            uint64_t di = dw_uleb(&c);
            dw_uleb(&c);
            dw_uleb(&c);
            if (c.bad || !s || !*s)
                return NULL;
            if (i == file) {
                name = s;
                dir = di;
            }
        }
        if (dir && dir <= ndir) {
            dw_cur dc = { dir0, h->prog, false };
            for (uint64_t i = 1; i <= dir; i++)
                dirname = dw_str(&dc);
        }
    }
    if (name[0] == '/' || !dirname || !*dirname || !strcmp(dirname, "."))
        dirname = NULL;
    else if (dirname[0] == '.' && dirname[1] == '/')
        dirname += 2;
    size_t nd = dirname ? strlen(dirname) : 0, nn = strlen(name);
    char *path = malloc(nd + nn + 2);
    if (!path)
        return NULL;
    if (nd) {
        memcpy(path, dirname, nd);
        path[nd++] = '/';
    }
    memcpy(path + nd, name, nn + 1);
    return path;
}

/* Finds address pc in the line programs: its file (a new string), line
 * and column, from the last row at or before it in its sequence. */
static bool dw_find(const dw_secs *d, uint64_t pc, char **file, uint32_t *line, uint32_t *col)
{
    dw_cur all = { d->line, d->line + d->nline, false };
    while (all.p < all.end) {
        dw_lhdr h;
        const uint8_t *next;
        if (!dw_header(&all, &h, &next)) {
            if (!next)
                return false;
            all.p = next;
            all.bad = false;
            continue;
        }
        dw_cur c = { h.prog, h.end, false };
        uint64_t addr = 0, fileno = 1, ln = 1, cl = 0;
        uint64_t paddr = 0, pfile = 0, pline = 0, pcol = 0;
        bool prev = false;
        while (c.p < c.end && !c.bad) {
            unsigned op = *c.p++;
            bool row = false, end = false;
            if (op >= h.opcode_base) {
                unsigned adj = op - h.opcode_base;
                addr += (uint64_t)(adj / h.line_range) * h.min_inst;
                ln += (uint64_t)(int64_t)(h.line_base + (int)(adj % h.line_range));
                row = true;
            } else if (op == 0) {
                uint64_t len = dw_uleb(&c);
                if (c.bad || !len || len > (uint64_t)(c.end - c.p))
                    break;
                dw_cur e = { c.p, c.p + len, false };
                c.p += len;
                switch (dw_u(&e, 1)) {
                case 1: row = end = true; break;                        /* end_sequence */
                case 2: addr = dw_u(&e, len - 1); break;                /* set_address */
                default: break;
                }
            } else {
                switch (op) {
                case 1: row = true; break;                              /* copy */
                case 2: addr += dw_uleb(&c) * h.min_inst; break;        /* advance_pc */
                case 3: ln += (uint64_t)dw_sleb(&c); break;             /* advance_line */
                case 4: fileno = dw_uleb(&c); break;                    /* set_file */
                case 5: cl = dw_uleb(&c); break;                        /* set_column */
                case 8:                                                 /* const_add_pc */
                    addr += (uint64_t)((255 - h.opcode_base) / h.line_range) * h.min_inst;
                    break;
                case 9: addr += dw_u(&c, 2); break;                     /* fixed_advance_pc */
                default:
                    for (unsigned i = 0; i < h.oplen[op - 1]; i++)
                        dw_uleb(&c);
                    break;
                }
            }
            if (!row)
                continue;
            if (prev && paddr <= pc && pc < addr) {
                *file = dw_path(&h, d, pfile);
                *line = (uint32_t)pline;
                *col = (uint32_t)pcol;
                return *file != NULL;
            }
            paddr = addr;
            pfile = fileno;
            pline = ln;
            pcol = cl;
            prev = !end;
            if (end) {
                addr = 0;
                fileno = 1;
                ln = 1;
                cl = 0;
            }
        }
    }
    return false;
}

/* The executable's load bias and file, from the object that holds pc. */
typedef struct {
    uintptr_t pc, bias;
    const char *name;
    bool found;
} dw_obj;

static int dw_phdr(struct dl_phdr_info *info, size_t size, void *arg)
{
    (void)size;
    dw_obj *o = arg;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        uintptr_t lo = info->dlpi_addr + ph->p_vaddr;
        if (ph->p_type == PT_LOAD && o->pc >= lo && o->pc - lo < ph->p_memsz) {
            o->bias = info->dlpi_addr;
            o->name = info->dlpi_name && *info->dlpi_name ? info->dlpi_name : "/proc/self/exe";
            o->found = true;
            return 1;
        }
    }
    return 0;
}

/* The location of the code at pc from the line table of the file that
 * holds it; false without one (a stripped executable). */
static bool rt_pc_location(uintptr_t pc, char **file, uint32_t *line, uint32_t *col)
{
    dw_obj o = { pc, 0, NULL, false };
    dl_iterate_phdr(dw_phdr, &o);
    if (!o.found)
        return false;
    int fd = open(o.name, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    struct stat st;
    void *map = MAP_FAILED;
    if (fstat(fd, &st) == 0 && st.st_size > (off_t)sizeof(ElfW(Ehdr)))
        map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED)
        return false;
    size_t n = (size_t)st.st_size;
    const uint8_t *img = map;
    const ElfW(Ehdr) *eh = map;
    bool found = false;
    dw_secs d = { 0 };
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) || eh->e_ident[EI_CLASS] != ELFCLASS64
        || eh->e_shentsize != sizeof(ElfW(Shdr)) || eh->e_shoff >= n)
        goto out;
    const ElfW(Shdr) *sh = (const ElfW(Shdr) *)(img + eh->e_shoff);
    size_t nsh = eh->e_shnum, stri = eh->e_shstrndx;
    if (nsh == 0 && n - eh->e_shoff >= sizeof *sh)
        nsh = sh[0].sh_size;
    if (stri == SHN_XINDEX && n - eh->e_shoff >= sizeof *sh)
        stri = sh[0].sh_link;
    if (nsh > (n - eh->e_shoff) / sizeof *sh || stri >= nsh || sh[stri].sh_offset > n
        || sh[stri].sh_size > n - sh[stri].sh_offset)
        goto out;
    const uint8_t *names = img + sh[stri].sh_offset;
    size_t nnames = sh[stri].sh_size;
    for (size_t i = 0; i < nsh; i++) {
        const char *nm = dw_sec_str(names, nnames, sh[i].sh_name);
        if (!nm || sh[i].sh_type == SHT_NOBITS || (sh[i].sh_flags & SHF_COMPRESSED)
            || sh[i].sh_offset > n || sh[i].sh_size > n - sh[i].sh_offset)
            continue;
        const uint8_t *p = img + sh[i].sh_offset;
        if (!strcmp(nm, ".debug_line")) {
            d.line = p;
            d.nline = sh[i].sh_size;
        } else if (!strcmp(nm, ".debug_line_str")) {
            d.line_str = p;
            d.nline_str = sh[i].sh_size;
        } else if (!strcmp(nm, ".debug_str")) {
            d.str = p;
            d.nstr = sh[i].sh_size;
        }
    }
    if (d.line)
        found = dw_find(&d, pc - o.bias, file, line, col);
out:
    munmap(map, n);
    return found;
}

/* Reports an x86-64 stack overflow at the address of the check. */
__attribute__((cold, used)) void bhop_stack_pc(uintptr_t pc)
{
    /* Below the limit: the panic runs in the reserve under it, the
     * search for its location too. */
    rt_limit_set(0);
    char *file = NULL;
    uint32_t line = 0, col = 0;
    if (!rt_pc_location(pc, &file, &line, &col))
        file = NULL;
    bhop_panic("stack-overflow", "the task's stack is exhausted", file ? file : "<unknown>", line, col);
}
#endif

BHOP_RT_WEAK _Noreturn void bhop_not_implemented(void)
{
    pthread_mutex_lock(&out_lock);
    fflush(stdout);
    fputs("bhop runtime: not implemented yet\n", stderr);
    fflush(stderr);
    _Exit(2);
}

#include "rt_chan.c"
#include "rt_prof.c"

/* ---- Leak report (test contract 2.5) ------------------------------------------- */

/* The values of initialized `once let`s that hold `shared` handles,
 * registered only while the report is on. */
typedef struct once_root {
    struct once_root *next;
    void *value;
    void (*trace)(void *value, bhop_visitor *v);
} once_root;

static once_root *rt_once_roots;
static pthread_mutex_t once_roots_lock = PTHREAD_MUTEX_INITIALIZER;

/* BHOP_REPORT_LEAKS: 0 not read yet, 1 off, 2 on. */
static int rt_leaks_on;

static bool leaks_on(void)
{
    int on = __atomic_load_n(&rt_leaks_on, __ATOMIC_RELAXED);
    if (!on) {
        const char *e = getenv("BHOP_REPORT_LEAKS");
        on = e && strcmp(e, "1") == 0 ? 2 : 1;
        __atomic_store_n(&rt_leaks_on, on, __ATOMIC_RELAXED);
    }
    return on == 2;
}

/* The value of a `once let` is never released, so neither is an object
 * it reaches, directly or through other objects, other than through what
 * a Channel or Mutex holds, which can change: each is made immortal, and
 * retaining and releasing it then touch no shared count. An object is
 * walked once, the first time a `once let` reaches it. A count changed
 * before the mark is left as it is: the object is never destroyed either
 * way. */
BHOP_RT_WEAK void bhop_once_reach(void *value, void (*trace)(void *value, bhop_visitor *v))
{
    mark_once_value(value, trace);
    if (!leaks_on())
        return;
    once_root *r = malloc(sizeof *r);
    if (!r)
        out_of_memory("registering a `once let`");
    r->value = value;
    r->trace = trace;
    pthread_mutex_lock(&once_roots_lock);
    r->next = rt_once_roots;
    rt_once_roots = r;
    pthread_mutex_unlock(&once_roots_lock);
}

/* After main's task has finished: the objects alive, less those the
 * `once let`s reach, each walked once; the process is about to exit, so
 * no other task changes them. */
static void rt_report_leaks(void)
{
    if (!leaks_on())
        return;
    rt_wait_threads();
    uint64_t n = __atomic_load_n(&rt_nobjects, __ATOMIC_ACQUIRE);
    obj_walk w = { { walk_strong, false }, BHOP_RF_SEEN, { 0 }, 0 };
    for (once_root *r = rt_once_roots; r; r = r->next)
        walk_from(&w, r->value, r->trace);
    ptrs_free(&w.stack);
    n = n > w.reached ? n - w.reached : 0;
    if (!n)
        return;
    bhop_kbuf b;
    bhop_kbuf_init(&b);
    bhop_kbuf_bytes(&b, "leak: ", 6);
    bhop_kbuf_u64(&b, n);
    bhop_kbuf_bytes(&b, " counted objects alive at exit\n", 31);
    bhop_kbuf_flush(&b);
}

/* =========================================================================
 * Persistent work-stealing thread pool for `parallel` statements (11.6)
 * ========================================================================= */

#define BHOP_PAR_MAX_WORKERS 63

static pthread_once_t par_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t par_dispatch_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t par_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t par_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t par_done_cv = PTHREAD_COND_INITIALIZER;

static size_t par_ncpu = 1;
static size_t par_nworkers = 0;

static bhop_par_fn par_cur_fn = NULL;
static void *par_cur_ctx = NULL;
static size_t par_cur_count = 0;
static size_t par_cur_expected = 0;
static uint64_t par_gen = 0;
static size_t par_next = 0;
static size_t par_done = 0;
static uint32_t par_sleeping = 0;

static _Thread_local int par_in_worker = 0;

BHOP_RT_WEAK size_t bhop_available_parallelism(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 1 ? (size_t)n : 1;
}

static void *par_worker_main(void *arg)
{
    size_t wid = (size_t)(uintptr_t)arg;
    (void)bhop_export_enter();
    uint64_t seen = 0;
    for (;;) {
        uint64_t g = __atomic_load_n(&par_gen, __ATOMIC_ACQUIRE);
        if (g == seen) {
            /* Brief spin so back-to-back parallel stages wake with <1us latency. */
            for (int spin = 0; spin < 2000; spin++) {
                g = __atomic_load_n(&par_gen, __ATOMIC_ACQUIRE);
                if (g != seen)
                    break;
                cpu_relax();
            }
        }
        if (g == seen) {
            pthread_mutex_lock(&par_mu);
            __atomic_add_fetch(&par_sleeping, 1, __ATOMIC_SEQ_CST);
            while ((g = __atomic_load_n(&par_gen, __ATOMIC_SEQ_CST)) == seen)
                pthread_cond_wait(&par_cv, &par_mu);
            __atomic_sub_fetch(&par_sleeping, 1, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&par_mu);
        }
        seen = g;
        size_t expected = par_cur_expected;
        if (wid < expected) {
            bhop_par_fn fn = par_cur_fn;
            void *ctx = par_cur_ctx;
            size_t count = par_cur_count;
            par_in_worker = 1;
            for (;;) {
                size_t k = __atomic_fetch_add(&par_next, 1, __ATOMIC_RELAXED);
                if (k >= count)
                    break;
                fn(ctx, k);
            }
            par_in_worker = 0;
            if (__atomic_add_fetch(&par_done, 1, __ATOMIC_ACQ_REL) == expected) {
                pthread_mutex_lock(&par_mu);
                pthread_cond_signal(&par_done_cv);
                pthread_mutex_unlock(&par_mu);
            }
        }
    }
    return NULL;
}

static void par_pool_init(void)
{
    par_ncpu = bhop_available_parallelism();
    size_t nw = par_ncpu > 1 ? par_ncpu - 1 : 0;
    if (nw > BHOP_PAR_MAX_WORKERS)
        nw = BHOP_PAR_MAX_WORKERS;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    size_t st = 8u * 1024u * 1024u;
    if (st < page * 16)
        st = page * 16;
    pthread_attr_setstacksize(&a, st);
    size_t started = 0;
    for (size_t i = 0; i < nw; i++) {
        pthread_t th;
        if (pthread_create(&th, &a, par_worker_main, (void *)(uintptr_t)i) != 0)
            break;
        started++;
    }
    pthread_attr_destroy(&a);
    par_nworkers = started;
}

BHOP_RT_WEAK void bhop_par_for(size_t count, bhop_par_fn fn, void *ctx)
{
    if (count == 0)
        return;
    if (count == 1 || par_in_worker) {
        for (size_t k = 0; k < count; k++)
            fn(ctx, k);
        return;
    }
    pthread_once(&par_once, par_pool_init);
    if (par_nworkers == 0 || pthread_mutex_trylock(&par_dispatch_mu) != 0) {
        for (size_t k = 0; k < count; k++)
            fn(ctx, k);
        return;
    }
    size_t nw = (count - 1 < par_nworkers) ? (count - 1) : par_nworkers;
    par_cur_fn = fn;
    par_cur_ctx = ctx;
    par_cur_count = count;
    par_cur_expected = nw;
    __atomic_store_n(&par_next, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&par_done, 0, __ATOMIC_RELAXED);
    __atomic_add_fetch(&par_gen, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&par_sleeping, __ATOMIC_SEQ_CST) > 0) {
        pthread_mutex_lock(&par_mu);
        pthread_cond_broadcast(&par_cv);
        pthread_mutex_unlock(&par_mu);
    }
    /* Caller thread also steals chunks. */
    par_in_worker = 1;
    for (;;) {
        size_t k = __atomic_fetch_add(&par_next, 1, __ATOMIC_RELAXED);
        if (k >= count)
            break;
        fn(ctx, k);
    }
    par_in_worker = 0;
    /* Wait for active workers to finish. */
    while (__atomic_load_n(&par_done, __ATOMIC_ACQUIRE) < nw) {
        for (int spin = 0; spin < 2000; spin++) {
            if (__atomic_load_n(&par_done, __ATOMIC_ACQUIRE) >= nw)
                break;
            cpu_relax();
        }
        if (__atomic_load_n(&par_done, __ATOMIC_ACQUIRE) < nw) {
            pthread_mutex_lock(&par_mu);
            while (__atomic_load_n(&par_done, __ATOMIC_ACQUIRE) < nw)
                pthread_cond_wait(&par_done_cv, &par_mu);
            pthread_mutex_unlock(&par_mu);
        }
    }
    pthread_mutex_unlock(&par_dispatch_mu);
}

/* ---- Runtime CPU crypto feature detection (std/target.has_sha256 / has_sha512) ---- */

BHOP_RT_WEAK uint64_t bhop_cpu_has_sha256(void)
{
    static int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (v >= 0) return (uint64_t)v;
    int res = 0;
#if defined(__APPLE__) && defined(__aarch64__)
    int val = 0;
    size_t sz = sizeof val;
    if (sysctlbyname("hw.optional.arm.FEAT_SHA256", &val, &sz, NULL, 0) == 0 && val)
        res = 1;
#elif defined(__linux__) && defined(__aarch64__)
    unsigned long hwcap = getauxval(AT_HWCAP);
    if (hwcap & (1UL << 6)) /* HWCAP_SHA2 */
        res = 1;
#endif
    __atomic_store_n(&cached, res, __ATOMIC_RELAXED);
    return (uint64_t)res;
}

BHOP_RT_WEAK uint64_t bhop_cpu_has_sha512(void)
{
    static int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (v >= 0) return (uint64_t)v;
    int res = 0;
#if defined(__APPLE__) && defined(__aarch64__)
    int val = 0;
    size_t sz = sizeof val;
    if (sysctlbyname("hw.optional.arm.FEAT_SHA512", &val, &sz, NULL, 0) == 0 && val)
        res = 1;
#elif defined(__linux__) && defined(__aarch64__)
    unsigned long hwcap = getauxval(AT_HWCAP);
    if (hwcap & (1UL << 21)) /* HWCAP_SHA512 */
        res = 1;
#endif
    __atomic_store_n(&cached, res, __ATOMIC_RELAXED);
    return (uint64_t)res;
}

BHOP_RT_WEAK uint64_t bhop_cpu_has_x86_sha(void)
{
    static int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (v >= 0) return (uint64_t)v;
    int res = 0;
#if defined(__x86_64__)
    unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
    __asm__ __volatile__("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0u), "c"(0u));
    if (eax >= 7u) {
        unsigned int eax1 = 0, ebx1 = 0, ecx1 = 0, edx1 = 0;
        __asm__ __volatile__("cpuid" : "=a"(eax1), "=b"(ebx1), "=c"(ecx1), "=d"(edx1) : "a"(1u), "c"(0u));
        unsigned int eax7 = 0, ebx7 = 0, ecx7 = 0, edx7 = 0;
        __asm__ __volatile__("cpuid" : "=a"(eax7), "=b"(ebx7), "=c"(ecx7), "=d"(edx7) : "a"(7u), "c"(0u));
        /* Require SSSE3 (leaf 1 ECX bit 9) and SHA-NI (leaf 7 EBX bit 29). */
        if ((ecx1 & (1u << 9)) && (ebx7 & (1u << 29)))
            res = 1;
    }
#endif
    __atomic_store_n(&cached, res, __ATOMIC_RELAXED);
    return (uint64_t)res;
}

/* ---- Unified runtime CPU feature bitmask (std/target.has) ---- */

BHOP_RT_WEAK uint64_t bhop_cpu_features(void)
{
    static int cached_init = 0;
    static uint64_t cached_mask = 0;
    if (__atomic_load_n(&cached_init, __ATOMIC_ACQUIRE))
        return cached_mask;
    uint64_t mask = 0;
#if defined(__x86_64__)
    unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
    __asm__ __volatile__("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0u), "c"(0u));
    unsigned int max_leaf = eax;
    if (max_leaf >= 1u) {
        unsigned int eax1 = 0, ebx1 = 0, ecx1 = 0, edx1 = 0;
        __asm__ __volatile__("cpuid" : "=a"(eax1), "=b"(ebx1), "=c"(ecx1), "=d"(edx1) : "a"(1u), "c"(0u));
        if (ecx1 & (1u << 20)) mask |= (1ULL << 0); /* Sse42 */
        if (ecx1 & (1u << 25)) mask |= (1ULL << 6); /* Aes */
        int os_avx = 0;
        int os_avx512 = 0;
        if (ecx1 & (1u << 27)) { /* OSXSAVE */
            unsigned int xcr0_lo = 0, xcr0_hi = 0;
            __asm__ __volatile__("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0u));
            os_avx = (xcr0_lo & 0x6u) == 0x6u;
            os_avx512 = (xcr0_lo & 0xE6u) == 0xE6u;
        }
        if (os_avx && (ecx1 & (1u << 28))) {
            mask |= (1ULL << 1); /* Avx */
            if (ecx1 & (1u << 12)) mask |= (1ULL << 3); /* Fma */
        }
        if (max_leaf >= 7u) {
            unsigned int eax7 = 0, ebx7 = 0, ecx7 = 0, edx7 = 0;
            __asm__ __volatile__("cpuid" : "=a"(eax7), "=b"(ebx7), "=c"(ecx7), "=d"(edx7) : "a"(7u), "c"(0u));
            if (ebx7 & (1u << 3)) mask |= (1ULL << 4); /* Bmi1 */
            if (os_avx && (ecx1 & (1u << 28)) && (ebx7 & (1u << 5))) mask |= (1ULL << 2); /* Avx2 */
            if (ebx7 & (1u << 8)) mask |= (1ULL << 5); /* Bmi2 */
            if ((ecx1 & (1u << 9)) && (ebx7 & (1u << 29))) mask |= (1ULL << 7); /* X86Sha */
            if (os_avx512 && (ebx7 & (1u << 16))) mask |= (1ULL << 8); /* Avx512f */
        }
    }
#elif defined(__APPLE__) && defined(__aarch64__)
    mask |= (1ULL << 16); /* Neon (AArch64 baseline) */
    int val = 0;
    size_t sz = sizeof val;
    if (sysctlbyname("hw.optional.arm.FEAT_AES", &val, &sz, NULL, 0) == 0 && val) mask |= (1ULL << 17);
    val = 0; sz = sizeof val;
    if (sysctlbyname("hw.optional.arm.FEAT_SHA256", &val, &sz, NULL, 0) == 0 && val) mask |= (1ULL << 18);
    val = 0; sz = sizeof val;
    if (sysctlbyname("hw.optional.arm.FEAT_SHA512", &val, &sz, NULL, 0) == 0 && val) mask |= (1ULL << 19);
    val = 0; sz = sizeof val;
    if (sysctlbyname("hw.optional.arm.FEAT_SHA3", &val, &sz, NULL, 0) == 0 && val) mask |= (1ULL << 20);
    val = 0; sz = sizeof val;
    if (sysctlbyname("hw.optional.armv8_crc32", &val, &sz, NULL, 0) == 0 && val) mask |= (1ULL << 21);
    val = 0; sz = sizeof val;
    if (sysctlbyname("hw.optional.arm.FEAT_DotProd", &val, &sz, NULL, 0) == 0 && val) mask |= (1ULL << 22);
    val = 0; sz = sizeof val;
    if (sysctlbyname("hw.optional.arm.FEAT_I8MM", &val, &sz, NULL, 0) == 0 && val) mask |= (1ULL << 23);
#elif defined(__linux__) && defined(__aarch64__)
    mask |= (1ULL << 16); /* Neon (AArch64 baseline) */
    unsigned long hwcap = getauxval(AT_HWCAP);
    if (hwcap & (1UL << 3))  mask |= (1ULL << 17); /* ArmAes */
    if (hwcap & (1UL << 6))  mask |= (1ULL << 18); /* ArmSha256 */
    if (hwcap & (1UL << 21)) mask |= (1ULL << 19); /* ArmSha512 */
    if (hwcap & (1UL << 17)) mask |= (1ULL << 20); /* ArmSha3 */
    if (hwcap & (1UL << 7))  mask |= (1ULL << 21); /* ArmCrc32 */
    if (hwcap & (1UL << 20)) mask |= (1ULL << 22); /* ArmDotProd */
    if (hwcap & (1UL << 22)) mask |= (1ULL << 24); /* ArmSve */
#ifdef AT_HWCAP2
    unsigned long hwcap2 = getauxval(AT_HWCAP2);
    if (hwcap2 & (1UL << 13)) mask |= (1ULL << 23); /* ArmI8mm */
#endif
#endif
    cached_mask = mask;
    __atomic_store_n(&cached_init, 1, __ATOMIC_RELEASE);
    return mask;
}

BHOP_RT_WEAK uint64_t bhop_cpu_has_feature(uint64_t feature)
{
    if (feature >= 64) return 0;
    return (bhop_cpu_features() >> feature) & 1ULL;
}
