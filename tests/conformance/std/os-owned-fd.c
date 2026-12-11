/* Native pipe descriptors for the ownership/readiness contract test. */
#include <errno.h>
#include <fcntl.h>
#ifdef _WIN32
#include <io.h>
#include <stdlib.h>
#include <wchar.h>
static void ignore_bad_fd(const wchar_t *expr, const wchar_t *fn, const wchar_t *file,
                          unsigned line, uintptr_t reserved)
{
    (void)expr; (void)fn; (void)file; (void)line; (void)reserved;
}
#else
#include <unistd.h>
#endif

int fd_test_pipe(int *fds)
{
#ifdef _WIN32
    return _pipe(fds, 4096, _O_BINARY | _O_NOINHERIT) == 0 ? 0 : errno;
#else
    return pipe(fds) == 0 ? 0 : errno;
#endif
}

int fd_test_write(int fd)
{
    const char byte = 'x';
#ifdef _WIN32
    return _write(fd, &byte, 1) == 1 ? 0 : errno;
#else
    return write(fd, &byte, 1) == 1 ? 0 : errno;
#endif
}

int fd_test_closed(int fd)
{
#ifdef _WIN32
    _invalid_parameter_handler old = _set_thread_local_invalid_parameter_handler(ignore_bad_fd);
    int closed = _get_osfhandle(fd) == -1 && errno == EBADF;
    _set_thread_local_invalid_parameter_handler(old);
    return closed;
#else
    return fcntl(fd, F_GETFD) < 0 && errno == EBADF;
#endif
}
