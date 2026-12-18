/* Windows runtime for BunnyHopper programs and foreign-thread callbacks. */
#define WIN32_LEAN_AND_MEAN
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <malloc.h>
#include <process.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
/* Native and generated C callers can reference the UCRT stdio entry points
 * directly, without the inline wrappers from its headers. */
#pragma comment(lib, "legacy_stdio_definitions.lib")
#include <stdlib.h>

#include "bhop_rt.h"

#include "rt_object_state.h"

int bhop_argc;
char **bhop_argv;

/* A managed thread keeps its task across nested calls through C. A foreign
 * thread owns this state only for the duration of its outermost export. */
static _Thread_local struct {
    bool attached;
    bhop_tstate pub;
    RtDeferredDrops drops;
    RtDropFrames frames;
    struct box_frame *boxes;
    size_t nboxes, capboxes;
    struct native_task_locals *locals;
    struct WinScope *scope;
    const char *join_file;
    uint32_t join_line, join_col;
} thread_task;

bhop_tstate *bhop_ts(void) { return thread_task.attached ? &thread_task.pub : NULL; }
static void rt_count_alloc(void) { thread_task.pub.allocs++; }
uint64_t bhop_allocations(void) { return thread_task.pub.allocs; }

#include "rt_format.c"
#include "rt_scalar.c"
#include "rt_native_ops.c"
#include "rt_native_wide.c"
static void rt_free_buffer_storage(void *p) { _aligned_free(p); }
#include "rt_string_owner.c"
#define rt_boxes (thread_task.boxes)
#define rt_nboxes (thread_task.nboxes)
#define rt_capboxes (thread_task.capboxes)
#include "rt_boxes.c"
#include "rt_error_value.c"
#include "rt_native_locals.c"
#define bhop_drops (thread_task.drops)
#define bhop_frames (thread_task.frames)
static uint64_t rt_nobjects;
#include "rt_refs.c"
#include "rt_object_walk.c"

void bhop_once_reach(void *value, void (*trace)(void *, bhop_visitor *))
{
    mark_once_value(value, trace);
}
#include "rt_io_kind.c"

#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")

/* POSIX getentropy contract used by std/encoding. A caller can supply
 * its own provider, as in the entropy-failure conformance test. */
__attribute__((weak)) int getentropy(void *bytes, size_t n)
{
    if (n > 256 || BCryptGenRandom(NULL, bytes, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
        errno = EIO;
        return -1;
    }
    return 0;
}
#pragma comment(lib, "ws2_32.lib")

#include "rt_native_scalar.c"

int64_t bhop_wall_ns(void)
{
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t ticks = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    __int128 ns = ((__int128)ticks - INT64_C(116444736000000000)) * 100;
    return ns < INT64_MIN ? INT64_MIN : ns > INT64_MAX ? INT64_MAX : (int64_t)ns;
}

/* Keep whole messages ordered against the process-ending panic report. */
static SRWLOCK output_lock = SRWLOCK_INIT;

int bhop_export_enter(void)
{
    if (thread_task.attached)
        return 0;
    thread_task.attached = true;
    return 1;
}

void bhop_export_leave(int attached)
{
    if (attached) {
        native_locals_free(&thread_task.locals);
        free(thread_task.boxes);
        free(thread_task.frames.items);
        free(thread_task.drops.items);
        memset(&thread_task, 0, sizeof thread_task);
    }
}

void *bhop_native_task_locals(const void *image, size_t size, size_t align)
{
    return native_locals_get(&thread_task.locals, image, size, align);
}

void bhop_str_release_buf(bhop_strbuf *b)
{
    if (atomic_fetch_sub_explicit(&b->count, 1, memory_order_acq_rel) == 1) {
        _aligned_free(b->allocation);
        free(b);
    }
}

void *bhop_buf_resize(void *p, uint64_t old, uint64_t count, uint64_t size, uint64_t align)
{
    if (!count) {
        _aligned_free(p);
        return NULL;
    }
    if (!size)
        size = 1;
    if (count > SIZE_MAX / size)
        bhop_buf_overflow();
    if (count > old || !p)
        rt_count_alloc();
    void *result = _aligned_realloc(p, count * size, align < sizeof(void *) ? sizeof(void *) : align);
    if (!result)
        out_of_memory("growing a buffer");
    return result;
}

void bhop_buf_free(void *p) { _aligned_free(p); }

void bhop_buf_overflow(void)
{
    bhop_panic("invalid-argument", "capacity overflow: more than 2^47 bytes", "<runtime>", 0, 0);
}

void bhop_clock_ns(int64_t *out)
{
    LARGE_INTEGER ticks, frequency;
    QueryPerformanceCounter(&ticks);
    QueryPerformanceFrequency(&frequency);
    *out = (int64_t)((bhop_i128)ticks.QuadPart * 1000000000 / frequency.QuadPart);
}

/* Use the NT broken-pipe status for the terminating print APIs. This
 * preserves the cause for a BunnyHopper parent inspecting the child's status. */
#define WIN_STATUS_PIPE_BROKEN ((DWORD)0xc000014b)
static void win_check_print_error(void)
{
    unsigned long error = 0;
    _get_doserrno(&error);
    if (errno == EPIPE || error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA ||
        error == ERROR_PIPE_NOT_CONNECTED)
        _Exit((int)WIN_STATUS_PIPE_BROKEN);
}

static void win_print_flush(FILE *stream)
{
    if (fflush(stream) != 0)
        win_check_print_error();
}

void bhop_io_print(bhop_str fmt, const bhop_dyn *args, uint64_t nargs)
{
    bhop_kbuf b;
    bhop_kbuf_init(&b);
    bhop_fmt f = { &b, { .fill = ' ', .prec = -1 } };
    bhop_fmt_print(&f, fmt, args, nargs);
    AcquireSRWLockExclusive(&output_lock);
    if (fwrite(b.data, 1, b.len, stdout) != b.len)
        win_check_print_error();
    ReleaseSRWLockExclusive(&output_lock);
    kbuf_free(&b);
}

void bhop_io_eprint(bhop_str fmt, const bhop_dyn *args, uint64_t nargs)
{
    bhop_kprint_fmt(fmt, args, nargs);
}

void bhop_io_flush(void)
{
    AcquireSRWLockExclusive(&output_lock);
    win_print_flush(stdout);
    ReleaseSRWLockExclusive(&output_lock);
}

void bhop_kbuf_flush(bhop_kbuf *b)
{
    AcquireSRWLockExclusive(&output_lock);
    win_print_flush(stdout);
    if (fwrite(b->data, 1, b->len, stderr) != b->len)
        win_check_print_error();
    win_print_flush(stderr);
    ReleaseSRWLockExclusive(&output_lock);
    kbuf_free(b);
    bhop_kbuf_init(b);
}

#include "rt_error_report.c"

_Noreturn void bhop_panic_str(const char *kind, bhop_str msg, const char *file, uint32_t line, uint32_t col)
{
    AcquireSRWLockExclusive(&output_lock);
    fflush(stdout);
    fprintf(stderr, "panic[%s]: ", kind);
    fwrite(msg.ptr, 1, msg.len, stderr);
    fprintf(stderr, "\n  at %s:%u:%u\n", file, line, col);
    fflush(stderr);
    _Exit(101);
}

_Noreturn void bhop_panic(const char *kind, const char *msg, const char *file, uint32_t line, uint32_t col)
{
    bhop_panic_str(kind, (bhop_str){(const uint8_t *)msg, strlen(msg), NULL}, file, line, col);
}

#include "rt_views.c"
#include "rt_frame.c"
#include "rt_windows_tasks.c"
#include "rt_windows_io.c"
#include "rt_windows_process.c"

#ifndef BHOP_RT_NO_MAIN
/* Windows supplies UTF-16 code units. A lone surrogate has a lossless
 * three-byte encoding for args_bytes(), which args() rejects as invalid UTF-8. */
static char *win_argument_bytes(const wchar_t *wide)
{
    size_t len = wcslen(wide);
    char *bytes = malloc(3 * len + 1);
    if (!bytes)
        out_of_memory("reading process arguments");
    size_t used = 0;
    for (size_t i = 0; i < len; ++i) {
        uint32_t c = wide[i];
        if (c >= 0xd800 && c <= 0xdbff && wide[i+1] >= 0xdc00 && wide[i+1] <= 0xdfff)
            c = 0x10000 + ((c - 0xd800) << 10) + (wide[++i] - 0xdc00);
        used += encode_code_point(bytes + used, c);
    }
    bytes[used] = 0;
    return bytes;
}

int wmain(int argc, wchar_t **argv)
{
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
    bhop_argc = argc;
    bhop_argv = calloc((size_t)argc + 1, sizeof *bhop_argv);
    if (!bhop_argv)
        out_of_memory("reading process arguments");
    for (int i = 0; i < argc; i++)
        bhop_argv[i] = win_argument_bytes(argv[i]);
    int attached = bhop_export_enter();
    int result = bhop_main();
    bhop_io_flush();
    bhop_export_leave(attached);
    /* The UTF-8 argument vector has process lifetime, including callbacks
     * on other threads and C exit handlers after wmain returns. */
    return result;
}
#endif

uint8_t bhop_cpu_has_sha256(void) { return 0; }
uint8_t bhop_cpu_has_sha512(void) { return 0; }
uint8_t bhop_cpu_has_x86_sha(void) { return 0; }
uint64_t bhop_cpu_features(void) {
#if defined(_M_ARM64) || defined(__aarch64__)
    return (1ULL << 16); /* Neon */
#else
    return 0;
#endif
}
uint8_t bhop_cpu_has_feature(uint8_t feature) {
    if (feature >= 64) return 0;
    return (uint8_t)((bhop_cpu_features() >> feature) & 1ULL);
}
