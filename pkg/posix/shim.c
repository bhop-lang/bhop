/*
 * Portable POSIX C11 shim for pkg/posix (macOS & Linux).
 *
 * Normalizes OS ABI differences across macOS and Linux:
 * - signal numbers (e.g. SIGUSR1/SIGCONT/SIGTSTP)
 * - struct rlimit & RLIM_INFINITY
 * - openpty / forkpty (<util.h> on macOS vs <pty.h> on Linux)
 * - flock, pipe/CLOEXEC/NONBLOCK, poll-based timed reads, waitpid, uname
 */

#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif
#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE 1
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <util.h>
#else
#include <pty.h>
#endif

/* ---- Error formatting -------------------------------------------------- */

int32_t bhop_posix_strerror(int32_t errnum, uint8_t *buf, int32_t cap) {
    if (!buf || cap <= 1) return 0;
    const char *msg = strerror((int)errnum);
    if (!msg) msg = "unknown error";
    size_t n = strlen(msg);
    if (n >= (size_t)cap) n = (size_t)cap - 1;
    memcpy(buf, msg, n);
    buf[n] = 0;
    return (int32_t)n;
}

int bhop_posix_create_new(const char *path, uint32_t mode)
{
    int fd;
    do {
        fd = open(path, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, (mode_t)mode);
    } while (fd < 0 && errno == EINTR);
    return fd < 0 ? -errno : fd;
}

int bhop_posix_file_mode(const char *path)
{
    struct stat st;
    int r;
    do {
        r = stat(path, &st);
    } while (r < 0 && errno == EINTR);
    return r < 0 ? -errno : (int)(st.st_mode & 07777);
}

/* ---- Process & identity ------------------------------------------------ */

int32_t bhop_posix_getpid(void)  { return (int32_t)getpid(); }
int32_t bhop_posix_getppid(void) { return (int32_t)getppid(); }
uint32_t bhop_posix_getuid(void)  { return (uint32_t)getuid(); }
uint32_t bhop_posix_geteuid(void) { return (uint32_t)geteuid(); }
uint32_t bhop_posix_getgid(void)  { return (uint32_t)getgid(); }
uint32_t bhop_posix_getegid(void) { return (uint32_t)getegid(); }
int32_t bhop_posix_isatty(int32_t fd) { return isatty((int)fd) ? 1 : 0; }

uint32_t bhop_posix_umask(uint32_t mask) {
    return (uint32_t)umask((mode_t)mask);
}

int32_t bhop_posix_uname_field(int32_t field, uint8_t *buf, int32_t cap) {
    if (!buf || cap <= 1) return -EINVAL;
    struct utsname u;
    if (uname(&u) != 0) return -errno;
    const char *src = NULL;
    switch (field) {
        case 0: src = u.sysname; break;
        case 1: src = u.nodename; break;
        case 2: src = u.release; break;
        case 3: src = u.version; break;
        case 4: src = u.machine; break;
        default: return -EINVAL;
    }
    size_t n = strlen(src);
    if (n >= (size_t)cap) n = (size_t)cap - 1;
    memcpy(buf, src, n);
    buf[n] = 0;
    return (int32_t)n;
}

/* ---- Signals ----------------------------------------------------------- */

/* Maps portable pkg/posix.Signal ordinal to host OS signal number. */
int32_t bhop_posix_host_signo(int32_t sig_id) {
    switch (sig_id) {
        case 1:  return SIGHUP;
        case 2:  return SIGINT;
        case 3:  return SIGQUIT;
        case 4:  return SIGKILL;
        case 5:  return SIGUSR1;
        case 6:  return SIGUSR2;
        case 7:  return SIGPIPE;
        case 8:  return SIGALRM;
        case 9:  return SIGTERM;
        case 10: return SIGCHLD;
        case 11: return SIGCONT;
        case 12: return SIGSTOP;
        case 13: return SIGTSTP;
        case 14: return SIGWINCH;
        default: return -1;
    }
}

int32_t bhop_posix_kill(int32_t pid, int32_t sig_id) {
    int signo = bhop_posix_host_signo(sig_id);
    if (signo < 0) return -EINVAL;
    if (kill((pid_t)pid, signo) != 0) return -errno;
    return 0;
}

int32_t bhop_posix_raise(int32_t sig_id) {
    int signo = bhop_posix_host_signo(sig_id);
    if (signo < 0) return -EINVAL;
    if (raise(signo) != 0) return -errno;
    return 0;
}

/* ---- Pipes & file descriptors ------------------------------------------ */

static int set_fd_flags(int fd, int cloexec, int nonblock) {
    if (cloexec) {
        int fl = fcntl(fd, F_GETFD, 0);
        if (fl < 0 || fcntl(fd, F_SETFD, fl | FD_CLOEXEC) < 0) return -errno;
    }
    if (nonblock) {
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) return -errno;
    }
    return 0;
}

int32_t bhop_posix_pipe(int32_t *rfd, int32_t *wfd, int32_t cloexec, int32_t nonblock) {
    int fds[2];
    if (pipe(fds) != 0) return -errno;
    int rc = set_fd_flags(fds[0], cloexec, nonblock);
    if (rc == 0) rc = set_fd_flags(fds[1], cloexec, nonblock);
    if (rc != 0) {
        close(fds[0]);
        close(fds[1]);
        return rc;
    }
    if (rfd) *rfd = (int32_t)fds[0];
    if (wfd) *wfd = (int32_t)fds[1];
    return 0;
}

int32_t bhop_posix_set_nonblock(int32_t fd, int32_t enable) {
    int fl = fcntl((int)fd, F_GETFL, 0);
    if (fl < 0) return -errno;
    fl = enable ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
    if (fcntl((int)fd, F_SETFL, fl) < 0) return -errno;
    return 0;
}

int32_t bhop_posix_dup2(int32_t oldfd, int32_t newfd) {
    for (;;) {
        int r = dup2((int)oldfd, (int)newfd);
        if (r >= 0) return (int32_t)r;
        if (errno == EINTR) continue;
        return -errno;
    }
}

int32_t bhop_posix_close(int32_t fd) {
    if (fd < 0) return 0;
    if (close((int)fd) != 0) return -errno;
    return 0;
}

/*
 * Timed read using poll():
 *   > 0   : bytes read
 *   0     : EOF
 *   -1    : timeout (or EAGAIN when timeout_ms == 0)
 *   <= -10: OS error -(10 + errno)
 */
int32_t bhop_posix_read(int32_t fd, uint8_t *buf, int32_t cap, int32_t timeout_ms) {
    if (!buf || cap <= 0) return -(10 + EINVAL);
    for (;;) {
        struct pollfd pfd;
        pfd.fd = (int)fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, (int)timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -(10 + errno);
        }
        if (pr == 0) return -1;
        if (pfd.revents & POLLNVAL) return -(10 + EBADF);
        if (pfd.revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = read((int)fd, buf, (size_t)cap);
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return -1;
                if (errno == EIO) return 0; /* Linux PTY slave closed -> EIO means EOF */
                return -(10 + errno);
            }
            return (int32_t)n;
        }
    }
}

int32_t bhop_posix_write_all(int32_t fd, const uint8_t *buf, int32_t len) {
    if (len <= 0) return 0;
    if (!buf) return -EINVAL;
    int32_t off = 0;
    while (off < len) {
        ssize_t w = write((int)fd, buf + off, (size_t)(len - off));
        if (w < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        off += (int32_t)w;
    }
    return 0;
}

/* ---- File locking (flock) ---------------------------------------------- */

int32_t bhop_posix_open_lockfile(const uint8_t *path, int32_t path_len) {
    if (!path || path_len <= 0) return -EINVAL;
    char *cpath = (char *)malloc((size_t)path_len + 1);
    if (!cpath) return -ENOMEM;
    memcpy(cpath, path, (size_t)path_len);
    cpath[path_len] = 0;
    int fd = open(cpath, O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    int saved = errno;
    free(cpath);
    if (fd < 0) return -saved;
    return (int32_t)fd;
}

/* mode: 0 = shared, 1 = exclusive, 2 = unlock */
int32_t bhop_posix_flock(int32_t fd, int32_t mode, int32_t nonblock) {
    int op = 0;
    switch (mode) {
        case 0: op = LOCK_SH; break;
        case 1: op = LOCK_EX; break;
        case 2: op = LOCK_UN; break;
        default: return -EINVAL;
    }
    if (nonblock && mode != 2) op |= LOCK_NB;
    for (;;) {
        if (flock((int)fd, op) == 0) return 0;
        if (errno == EINTR) continue;
        return -errno;
    }
}

/* ---- Resource limits (rlimit) ------------------------------------------ */

static int map_rlimit_resource(int32_t res_id) {
    switch (res_id) {
        case 0: return RLIMIT_NOFILE;
        case 1: return RLIMIT_STACK;
        case 2: return RLIMIT_CORE;
        case 3: return RLIMIT_CPU;
        case 4: return RLIMIT_AS;
        case 5: return RLIMIT_FSIZE;
        default: return -1;
    }
}

int32_t bhop_posix_getrlimit(int32_t res_id, uint64_t *soft, uint64_t *hard) {
    int r = map_rlimit_resource(res_id);
    if (r < 0) return -EINVAL;
    struct rlimit rl;
    if (getrlimit(r, &rl) != 0) return -errno;
    if (soft) *soft = (rl.rlim_cur == RLIM_INFINITY) ? UINT64_MAX : (uint64_t)rl.rlim_cur;
    if (hard) *hard = (rl.rlim_max == RLIM_INFINITY) ? UINT64_MAX : (uint64_t)rl.rlim_max;
    return 0;
}

int32_t bhop_posix_setrlimit(int32_t res_id, uint64_t soft, uint64_t hard) {
    int r = map_rlimit_resource(res_id);
    if (r < 0) return -EINVAL;
    struct rlimit rl;
    rl.rlim_cur = (soft == UINT64_MAX) ? RLIM_INFINITY : (rlim_t)soft;
    rl.rlim_max = (hard == UINT64_MAX) ? RLIM_INFINITY : (rlim_t)hard;
    if (setrlimit(r, &rl) != 0) return -errno;
    return 0;
}

/* ---- Pseudo-terminals (openpty / forkpty / resize / waitpid) ----------- */

int32_t bhop_posix_openpty(int32_t *master_fd, int32_t *slave_fd, uint16_t cols, uint16_t rows) {
    int m = -1, s = -1;
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    ws.ws_col = cols ? cols : 80;
    ws.ws_row = rows ? rows : 24;
    if (openpty(&m, &s, NULL, NULL, &ws) != 0) {
        return -errno;
    }
    (void)set_fd_flags(m, 1, 0);
    (void)set_fd_flags(s, 1, 0);
    if (master_fd) *master_fd = (int32_t)m;
    if (slave_fd) *slave_fd = (int32_t)s;
    return 0;
}

/*
 * Spawns a child process attached to a new PTY using forkpty().
 * `packed_argv` contains `argc` NUL-terminated UTF-8 strings concatenated back-to-back.
 */
int32_t bhop_posix_pty_spawn(
    const uint8_t *packed_argv,
    int32_t packed_len,
    int32_t argc,
    uint16_t cols,
    uint16_t rows,
    int32_t *master_fd_out,
    int32_t *pid_out
) {
    if (!packed_argv || packed_len <= 0 || argc <= 0) return -EINVAL;

    char *buf = (char *)malloc((size_t)packed_len + 1);
    char **argv = (char **)malloc(((size_t)argc + 1) * sizeof(char *));
    if (!buf || !argv) {
        free(buf);
        free(argv);
        return -ENOMEM;
    }
    memcpy(buf, packed_argv, (size_t)packed_len);
    buf[packed_len] = 0;

    int32_t off = 0;
    for (int32_t i = 0; i < argc; i++) {
        if (off >= packed_len) {
            free(buf);
            free(argv);
            return -EINVAL;
        }
        argv[i] = buf + off;
        while (off < packed_len && buf[off] != 0) off++;
        off++; /* skip NUL */
    }
    argv[argc] = NULL;

    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    ws.ws_col = cols ? cols : 80;
    ws.ws_row = rows ? rows : 24;

    int master_fd = -1;
    pid_t pid = forkpty(&master_fd, NULL, NULL, &ws);
    if (pid < 0) {
        int saved = errno;
        free(buf);
        free(argv);
        return -saved;
    }
    if (pid == 0) {
        /* Child process */
        if (!getenv("TERM")) {
            setenv("TERM", "xterm-256color", 1);
        }
        /* Restore default SIGPIPE in child */
        signal(SIGPIPE, SIG_DFL);
        execvp(argv[0], argv);
        _exit(127);
    }

    /* Parent process */
    free(buf);
    free(argv);
    (void)set_fd_flags(master_fd, 1, 0);
    if (master_fd_out) *master_fd_out = (int32_t)master_fd;
    if (pid_out) *pid_out = (int32_t)pid;
    return 0;
}

int32_t bhop_posix_pty_resize(int32_t master_fd, uint16_t cols, uint16_t rows) {
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    ws.ws_col = cols ? cols : 80;
    ws.ws_row = rows ? rows : 24;
    if (ioctl((int)master_fd, TIOCSWINSZ, &ws) != 0) {
        return -errno;
    }
    return 0;
}

/*
 * Wraps waitpid(pid, &st, nohang ? WNOHANG : 0).
 * Returns:
 *   > 0 : reaped child pid (`kind_out`: 1 = exited, 2 = signaled; `val_out`: exit code or host signo)
 *   0   : child still running (only when nohang != 0)
 *   < 0 : -errno
 */
int32_t bhop_posix_waitpid(int32_t pid, int32_t nohang, int32_t *kind_out, int32_t *val_out) {
    int st = 0;
    int opts = nohang ? WNOHANG : 0;
    for (;;) {
        pid_t r = waitpid((pid_t)pid, &st, opts);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (r == 0) {
            if (kind_out) *kind_out = 0;
            if (val_out) *val_out = 0;
            return 0;
        }
        if (WIFEXITED(st)) {
            if (kind_out) *kind_out = 1;
            if (val_out) *val_out = (int32_t)WEXITSTATUS(st);
        } else if (WIFSIGNALED(st)) {
            if (kind_out) *kind_out = 2;
            if (val_out) *val_out = (int32_t)WTERMSIG(st);
        } else {
            if (kind_out) *kind_out = 0;
            if (val_out) *val_out = 0;
        }
        return (int32_t)r;
    }
}

/* ---- Async-signal-safe SignalWatcher (self-pipe) ----------------------- */

#define BHOP_POSIX_MAX_SIG_ID 15

static int g_sigwatch_pipe[2] = { -1, -1 };
static int g_sigwatch_refcount[BHOP_POSIX_MAX_SIG_ID];
static struct sigaction g_sigwatch_prev[BHOP_POSIX_MAX_SIG_ID];

static int32_t bhop_posix_sig_id_from_host(int host_signo) {
    for (int32_t id = 1; id < BHOP_POSIX_MAX_SIG_ID; id++) {
        if (bhop_posix_host_signo(id) == host_signo) {
            return id;
        }
    }
    return 0;
}

static void bhop_posix_sigwatch_handler(int host_signo) {
    int saved = errno;
    int32_t id = bhop_posix_sig_id_from_host(host_signo);
    if (id > 0 && g_sigwatch_pipe[1] >= 0) {
        unsigned char b = (unsigned char)id;
        ssize_t ignored = write(g_sigwatch_pipe[1], &b, 1);
        (void)ignored;
    }
    errno = saved;
}

static int bhop_posix_ensure_sigwatch_pipe(void) {
    if (g_sigwatch_pipe[0] >= 0 && g_sigwatch_pipe[1] >= 0) {
        return 0;
    }
    int fds[2];
    if (pipe(fds) != 0) return -errno;
    int rc = set_fd_flags(fds[0], 1, 1);
    if (rc == 0) rc = set_fd_flags(fds[1], 1, 1);
    if (rc != 0) {
        close(fds[0]);
        close(fds[1]);
        return rc;
    }
    g_sigwatch_pipe[0] = fds[0];
    g_sigwatch_pipe[1] = fds[1];
    return 0;
}

int32_t bhop_posix_sigwatch_add(int32_t sig_id) {
    if (sig_id <= 0 || sig_id >= BHOP_POSIX_MAX_SIG_ID) return -EINVAL;
    /* SIGKILL (4) and SIGSTOP (12) cannot be caught */
    if (sig_id == 4 || sig_id == 12) return -EINVAL;
    int signo = bhop_posix_host_signo(sig_id);
    if (signo < 0) return -EINVAL;

    int rc = bhop_posix_ensure_sigwatch_pipe();
    if (rc != 0) return rc;

    if (g_sigwatch_refcount[sig_id] == 0) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESTART;
        sa.sa_handler = bhop_posix_sigwatch_handler;
        if (sigaction(signo, &sa, &g_sigwatch_prev[sig_id]) != 0) {
            return -errno;
        }
    }
    g_sigwatch_refcount[sig_id]++;
    return 0;
}

int32_t bhop_posix_sigwatch_remove(int32_t sig_id) {
    if (sig_id <= 0 || sig_id >= BHOP_POSIX_MAX_SIG_ID) return -EINVAL;
    if (g_sigwatch_refcount[sig_id] <= 0) return 0;
    g_sigwatch_refcount[sig_id]--;
    if (g_sigwatch_refcount[sig_id] == 0) {
        int signo = bhop_posix_host_signo(sig_id);
        if (signo > 0) {
            (void)sigaction(signo, &g_sigwatch_prev[sig_id], NULL);
        }
    }
    return 0;
}

int32_t bhop_posix_sigwatch_fd(void) {
    return (int32_t)g_sigwatch_pipe[0];
}

/*
 * Waits up to `timeout_ms` (<0 infinite, 0 non-blocking, >0 ms) for a queued signal.
 * Returns:
 *   > 0 : portable sig_id (1..14)
 *   0   : timeout (no signal pending)
 *   < 0 : -errno
 */
int32_t bhop_posix_sigwatch_read(int32_t timeout_ms) {
    if (g_sigwatch_pipe[0] < 0) return 0;
    for (;;) {
        unsigned char b = 0;
        ssize_t n = read(g_sigwatch_pipe[0], &b, 1);
        if (n == 1) return (int32_t)b;
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            return -errno;
        }
        if (timeout_ms == 0) return 0;

        struct pollfd pfd;
        pfd.fd = g_sigwatch_pipe[0];
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, (int)timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (pr == 0) return 0;
    }
}
