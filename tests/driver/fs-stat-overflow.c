/* docs/std.md 6: stat and fstat fail if mtime nanoseconds cannot fit i64.
 * Inject POSIX metadata at the syscall boundary so these tests do not depend
 * on the host filesystem's supported timestamp range. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static int64_t seconds;
static long nanoseconds;
static int syscall_error;

static int metadata(struct stat *out) {
    if (syscall_error) {
        errno = syscall_error;
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->st_size = 17;
    out->st_mode = S_IFREG | 0600;
#ifdef __APPLE__
    out->st_mtimespec.tv_sec = seconds;
    out->st_mtimespec.tv_nsec = nanoseconds;
#else
    out->st_mtim.tv_sec = seconds;
    out->st_mtim.tv_nsec = nanoseconds;
#endif
    return 0;
}

static int fixture_fstat(int fd, struct stat *out) {
    (void)fd;
    return metadata(out);
}

static int fixture_fstatat(int at, const char *path, struct stat *out, int flags) {
    (void)at;
    (void)path;
    (void)flags;
    return metadata(out);
}

#define fstat fixture_fstat
#define fstatat fixture_fstatat
#include "../../lib/std/fs/shim.c"
#undef fstat
#undef fstatat

static void expect(int64_t sec, long ns, int status, int64_t value) {
    seconds = sec;
    nanoseconds = ns;
    struct bhop_std_fs_stat out;
    for (int operation = 0; operation < 3; ++operation) {
        memset(&out, 0, sizeof(out));
        int result = operation == 0
            ? bhop_std_fs_fstat(3, &out)
            : bhop_std_fs_stat(3, "entry", operation == 1, &out);
        assert(result == status);
        if (status == 0) {
            assert(out.mtime_ns == value);
            assert(out.size == 17);
        }
    }
}

int main(void) {
    expect(0, 0, 0, 0);
    expect(-1, 999999999L, 0, -1);
    expect(9223372036LL, 854775807L, 0, INT64_MAX);
    expect(9223372036LL, 854775808L, -EOVERFLOW, 0);
    expect(9223372037LL, 0, -EOVERFLOW, 0);
    /* Multiplying this negative second count first would overflow, even
     * though adding its positive fractional second makes it representable. */
    expect(-9223372037LL, 145224192L, 0, INT64_MIN);
    expect(-9223372037LL, 145224193L, 0, INT64_MIN + 1);
    expect(-9223372037LL, 999999999L, 0, -9223372036000000001LL);
    expect(-9223372037LL, 145224191L, -EOVERFLOW, 0);
    expect(-9223372038LL, 999999999L, -EOVERFLOW, 0);
    expect(INT64_MAX, 999999999L, -EOVERFLOW, 0);
    expect(INT64_MIN, 0, -EOVERFLOW, 0);
    syscall_error = ENOENT;
    expect(0, 0, -ENOENT, 0);
    puts("filesystem timestamp boundaries ok");
    return 0;
}
