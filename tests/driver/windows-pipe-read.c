#include "bhop_rt.h"
#include <errno.h>
#include <stdio.h>
#include <fcntl.h>
#include <io.h>
#include <windows.h>

struct empty {};
struct with_empty { unsigned char a; struct empty e; unsigned char b; };

bool layout_matches(size_t a, size_t b)
{
    return a == sizeof(struct empty) && b == sizeof(struct with_empty);
}

enum { DATA, EOF_ONLY, CANCEL_WAIT, CANCEL_READ, SELECT_DATA, DATA_THEN_EOF, WRITE_DEADLINE };

static int ends[2];
static HANDLE started;

/* A full pipe must stop advertising writable readiness. Draining bytes
 * rearms it, and closing the read end makes the next write fail. */
bool pipe_write_test(void)
{
    int fd[2];
    if (_pipe(fd, 4096, _O_BINARY) != 0) return false;
    intptr_t q = bhop_poll_open();
    uintptr_t token;
    int32_t err;
    unsigned char bytes[4096] = {0};
    bool ok = q > 0 && bhop_poll_arm(q, fd[1], BHOP_FD_WRITE, 3) == 0
        && bhop_poll_fetch(q, &token, &err, 1) == 1 && token == 3 && !err
        && bhop_fd_write(fd[1], bytes, 2048) == 2048
        && bhop_fd_write(fd[1], bytes + 2048, 2048) == 2048
        && bhop_poll_arm(q, fd[1], BHOP_FD_WRITE, 4) == 0
        && bhop_poll_fetch(q, &token, &err, 1) == 0
        && _read(fd[0], bytes, sizeof bytes) == sizeof bytes
        && bhop_poll_fetch(q, &token, &err, 1) == 1 && token == 4 && !err
        && bhop_poll_fetch(q, &token, &err, 1) == 0;
    _close(fd[0]);
    ok = ok && bhop_fd_write(fd[1], bytes, 1) == -EPIPE;
    _close(fd[1]);
    if (q > 0) bhop_poll_close(q);
    return ok;
}

bool pipe_start(void)
{
    started = CreateEventW(NULL, TRUE, FALSE, NULL);
    return started && _pipe(ends, 4096, _O_BINARY) == 0;
}

int pipe_read_end(void) { return ends[0]; }
void pipe_signal(void) { SetEvent(started); }

int pipe_reader(int mode)
{
    unsigned char byte = 0;
    uintptr_t token;
    int32_t error;
    if (mode == WRITE_DEADLINE) {
        unsigned char full[4096] = {0};
        if (_write(ends[1], full, sizeof full) != sizeof full)
            return 1;
        int64_t n = bhop_fd_write(ends[1], &byte, 1);
        if (n != -ECANCELED) fprintf(stderr, "blocked write returned %lld, expected %d\n", (long long)n, -ECANCELED);
        return n != -ECANCELED;
    }
    if (mode == CANCEL_READ) {
        SetEvent(started);
        return bhop_fd_read(ends[0], &byte, 1) != -ECANCELED;
    }
    intptr_t q = bhop_poll_open();
    if (q < 0 || bhop_poll_add(q, ends[0], 91) != 0)
        return 1;
    SetEvent(started);
    int n = bhop_poll_wait(q, &token, &error, 1, INT64_MAX);
    bhop_poll_close(q);
    if (mode == CANCEL_WAIT)
        return n != -ECANCELED;
    if (n != 1 || error || token != 91)
        return 1;
    n = (int)bhop_fd_read(ends[0], &byte, 1);
    if (mode == DATA_THEN_EOF)
        return n != 1 || byte != 42 || bhop_fd_read(ends[0], &byte, 1) != 0;
    return mode == DATA ? n != 1 || byte != 42 : n != 0;
}

bool pipe_proceed(int mode)
{
    if (WaitForSingleObject(started, 3000) != WAIT_OBJECT_0)
        return false;
    if (mode == DATA || mode == SELECT_DATA) {
        unsigned char byte = 42;
        return _write(ends[1], &byte, 1) == 1;
    }
    if (mode == DATA_THEN_EOF) {
        unsigned char byte = 42;
        if (_write(ends[1], &byte, 1) != 1)
            return false;
    }
    if (mode == EOF_ONLY || mode == DATA_THEN_EOF) {
        _close(ends[1]);
        ends[1] = -1;
    }
    return true;
}

void pipe_finish(void)
{
    _close(ends[0]);
    if (ends[1] >= 0)
        _close(ends[1]);
    CloseHandle(started);
}
