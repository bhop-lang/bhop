/* Blocking fixture helpers for calls from BunnyHopper into C. */
#ifdef _WIN32
#include <windows.h>
#include <fcntl.h>
#include <io.h>

int c_pipe(int *fds) { return _pipe(fds, 4096, _O_BINARY | _O_NOINHERIT); }
int c_close(int fd) { return _close(fd); }
int c_write_byte(int fd) { return _write(fd, "x", 1); }

int c_wait_readable(int fd, int ms) {
    HANDLE pipe = (HANDLE)_get_osfhandle(fd);
    ULONGLONG start = GetTickCount64();
    for (;;) {
        DWORD available;
        if (!PeekNamedPipe(pipe, NULL, 0, NULL, &available, NULL)) return -1;
        if (available) return 1;
        if (GetTickCount64() - start >= (DWORD)ms) return 0;
        Sleep(1);
    }
}
#else
#include <poll.h>
#include <unistd.h>

/* Makes a pipe; returns 0 and sets fds[0] (read end) and fds[1] (write end). */
int c_pipe(int *fds) {
    return pipe(fds);
}

/* Blocks the calling thread in poll until fd is readable or ms milliseconds
   pass: 1 when it became readable, 0 when the time ran out, -1 on error. */
int c_wait_readable(int fd, int ms) {
    struct pollfd p;
    p.fd = fd;
    p.events = POLLIN;
    p.revents = 0;
    int r = poll(&p, 1, ms);
    if (r < 0) {
        return -1;
    }
    return r > 0 && (p.revents & POLLIN) ? 1 : 0;
}

int c_write_byte(int fd) {
    unsigned char b = 1;
    return (int)write(fd, &b, 1);
}

int c_close(int fd) { return close(fd); }
#endif
