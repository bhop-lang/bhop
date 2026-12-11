/*
 * POSIX terminal shim for pkg/term.
 *
 * Provides raw mode (termios), terminal size queries (TIOCGWINSZ),
 * non-blocking/timed input polling combined with a self-pipe for SIGWINCH
 * and SIGCONT, and async-signal-safe emergency terminal restoration on
 * SIGTERM / SIGHUP.
 */

#ifndef _WIN32
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static struct termios g_saved_termios;
static struct termios g_raw_termios;
static volatile sig_atomic_t g_raw_active = 0;
static volatile sig_atomic_t g_alt_screen_active = 0;
static volatile sig_atomic_t g_mouse_active = 0;
static volatile sig_atomic_t g_paste_active = 0;
static volatile int g_raw_fd = -1;

static int g_sig_pipe[2] = { -1, -1 };
static int g_signals_installed = 0;

static struct sigaction g_prev_winch;
static struct sigaction g_prev_cont;
static struct sigaction g_prev_term;
static struct sigaction g_prev_hup;

static void bhop_term_write_all_raw(int fd, const char *s, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, s + off, n - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return;
        }
        off += (size_t)w;
    }
}

static void bhop_term_sig_notify(int signo) {
    int saved_errno = errno;
    if (signo == SIGCONT && g_raw_active && g_raw_fd >= 0) {
        (void)tcsetattr(g_raw_fd, TCSANOW, &g_raw_termios);
    }
    if (g_sig_pipe[1] >= 0) {
        unsigned char tag = (signo == SIGWINCH) ? (unsigned char)'W'
                          : (signo == SIGCONT)  ? (unsigned char)'C'
                                                : (unsigned char)'?';
        ssize_t ignored = write(g_sig_pipe[1], &tag, 1);
        (void)ignored;
    }
    errno = saved_errno;
}

static void bhop_term_sig_fatal(int signo) {
    int saved_errno = errno;
    if (g_raw_active && g_raw_fd >= 0) {
        (void)tcsetattr(g_raw_fd, TCSANOW, &g_saved_termios);
        g_raw_active = 0;
    }
    if (g_mouse_active) {
        static const char mouse_off[] = "\x1b[?1006l\x1b[?1002l\x1b[?1000l";
        bhop_term_write_all_raw(STDOUT_FILENO, mouse_off, sizeof(mouse_off) - 1);
        g_mouse_active = 0;
    }
    if (g_paste_active) {
        static const char paste_off[] = "\x1b[?2004l";
        bhop_term_write_all_raw(STDOUT_FILENO, paste_off, sizeof(paste_off) - 1);
        g_paste_active = 0;
    }
    if (g_alt_screen_active) {
        static const char leave_seq[] = "\x1b[?25h\x1b[?1049l";
        bhop_term_write_all_raw(STDOUT_FILENO, leave_seq, sizeof(leave_seq) - 1);
        g_alt_screen_active = 0;
    }
    struct sigaction dfl;
    memset(&dfl, 0, sizeof(dfl));
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    (void)sigaction(signo, &dfl, NULL);
    errno = saved_errno;
    raise(signo);
}

static void bhop_term_set_nonblock_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    int fdflags = fcntl(fd, F_GETFD, 0);
    if (fdflags >= 0) {
        (void)fcntl(fd, F_SETFD, fdflags | FD_CLOEXEC);
    }
}

static int bhop_term_ensure_sig_pipe(void) {
    if (g_sig_pipe[0] >= 0 && g_sig_pipe[1] >= 0) {
        return 0;
    }
    if (pipe(g_sig_pipe) != 0) {
        return -errno;
    }
    bhop_term_set_nonblock_cloexec(g_sig_pipe[0]);
    bhop_term_set_nonblock_cloexec(g_sig_pipe[1]);
    return 0;
}

static void bhop_term_install_signals(void) {
    if (g_signals_installed) return;
    if (bhop_term_ensure_sig_pipe() != 0) return;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sa.sa_handler = bhop_term_sig_notify;
    (void)sigaction(SIGWINCH, &sa, &g_prev_winch);
    (void)sigaction(SIGCONT, &sa, &g_prev_cont);

    struct sigaction fatal_sa;
    memset(&fatal_sa, 0, sizeof(fatal_sa));
    sigemptyset(&fatal_sa.sa_mask);
    fatal_sa.sa_flags = 0;
    fatal_sa.sa_handler = bhop_term_sig_fatal;
    (void)sigaction(SIGTERM, &fatal_sa, &g_prev_term);
    (void)sigaction(SIGHUP, &fatal_sa, &g_prev_hup);

    g_signals_installed = 1;
}

static void bhop_term_restore_signals(void) {
    if (!g_signals_installed) return;
    (void)sigaction(SIGWINCH, &g_prev_winch, NULL);
    (void)sigaction(SIGCONT, &g_prev_cont, NULL);
    (void)sigaction(SIGTERM, &g_prev_term, NULL);
    (void)sigaction(SIGHUP, &g_prev_hup, NULL);
    g_signals_installed = 0;
}

int32_t bhop_term_isatty(int32_t fd) {
    return isatty((int)fd) ? 1 : 0;
}

int32_t bhop_term_size(int32_t fd, uint16_t *cols, uint16_t *rows) {
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    if (ioctl((int)fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        if (cols) *cols = (uint16_t)ws.ws_col;
        if (rows) *rows = (uint16_t)ws.ws_row;
        return 0;
    }
    const char *env_cols = getenv("COLUMNS");
    const char *env_rows = getenv("LINES");
    if (env_cols && env_rows) {
        long c = strtol(env_cols, NULL, 10);
        long r = strtol(env_rows, NULL, 10);
        if (c > 0 && c <= 65535 && r > 0 && r <= 65535) {
            if (cols) *cols = (uint16_t)c;
            if (rows) *rows = (uint16_t)r;
            return 0;
        }
    }
    return errno ? -errno : -ENOTTY;
}

int32_t bhop_term_raw_enter(int32_t fd) {
    if (g_raw_active) {
        return 0;
    }
    if (!isatty((int)fd)) {
        return -ENOTTY;
    }
    struct termios orig;
    if (tcgetattr((int)fd, &orig) != 0) {
        return -errno;
    }
    struct termios raw = orig;
    /* Portable raw mode equivalent to cfmakeraw */
    raw.c_iflag &= ~(tcflag_t)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    raw.c_oflag &= ~(tcflag_t)(OPOST);
    raw.c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    raw.c_cflag &= ~(tcflag_t)(CSIZE | PARENB);
    raw.c_cflag |= (tcflag_t)(CS8);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;

    g_saved_termios = orig;
    g_raw_termios = raw;
    g_raw_fd = (int)fd;
    bhop_term_install_signals();

    if (tcsetattr((int)fd, TCSAFLUSH, &raw) != 0) {
        int err = errno;
        bhop_term_restore_signals();
        g_raw_fd = -1;
        return -err;
    }
    g_raw_active = 1;
    return 0;
}

int32_t bhop_term_raw_leave(void) {
    if (!g_raw_active) {
        return 0;
    }
    int fd = g_raw_fd;
    g_raw_active = 0;
    int rc = 0;
    if (fd >= 0) {
        if (tcsetattr(fd, TCSAFLUSH, &g_saved_termios) != 0) {
            rc = -errno;
        }
    }
    g_raw_fd = -1;
    bhop_term_restore_signals();
    return rc;
}

void bhop_term_set_alt_screen_flag(int32_t active) {
    g_alt_screen_active = active ? 1 : 0;
}

void bhop_term_set_mouse_flag(int32_t active) {
    g_mouse_active = active ? 1 : 0;
}

void bhop_term_set_paste_flag(int32_t active) {
    g_paste_active = active ? 1 : 0;
}

/*
 * Temporarily restores cooked mode and suspends the process with SIGTSTP.
 * When resumed (fg), the SIGCONT handler re-applies raw mode and notifies
 * the event loop via the self-pipe.
 */
int32_t bhop_term_suspend(void) {
    if (g_raw_active && g_raw_fd >= 0) {
        (void)tcsetattr(g_raw_fd, TCSAFLUSH, &g_saved_termios);
    }
    if (raise(SIGTSTP) != 0) {
        return -errno;
    }
    return 0;
}

/*
 * Polls `fd` (and the internal signal self-pipe) with `timeout_ms`:
 *   timeout_ms < 0  : wait indefinitely
 *   timeout_ms == 0 : non-blocking check
 *   timeout_ms > 0  : wait up to timeout_ms milliseconds
 *
 * Returns:
 *   > 0  : number of bytes read into `buf`
 *   0    : EOF on `fd`
 *   -1   : timeout elapsed
 *   -2   : SIGWINCH received (terminal resized)
 *   -3   : SIGCONT received (process resumed from suspend)
 *   <= -10 : OS error (-(10 + errno))
 */
int32_t bhop_term_read_input(int32_t fd, uint8_t *buf, int32_t cap, int32_t timeout_ms) {
    if (!buf || cap <= 0) {
        return -(10 + EINVAL);
    }

    for (;;) {
        struct pollfd fds[2];
        nfds_t nfds = 1;
        fds[0].fd = (int)fd;
        fds[0].events = POLLIN;
        fds[0].revents = 0;

        if (g_sig_pipe[0] >= 0) {
            fds[1].fd = g_sig_pipe[0];
            fds[1].events = POLLIN;
            fds[1].revents = 0;
            nfds = 2;
        }

        int pr = poll(fds, nfds, (int)timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -(10 + errno);
        }
        if (pr == 0) {
            return -1; /* timeout */
        }

        /* Drain signal pipe first so resize/resume events are delivered promptly. */
        if (nfds == 2 && (fds[1].revents & POLLIN)) {
            unsigned char tmp[64];
            int saw_winch = 0;
            int saw_cont = 0;
            for (;;) {
                ssize_t n = read(g_sig_pipe[0], tmp, sizeof(tmp));
                if (n <= 0) break;
                for (ssize_t i = 0; i < n; i++) {
                    if (tmp[i] == (unsigned char)'W') saw_winch = 1;
                    else if (tmp[i] == (unsigned char)'C') saw_cont = 1;
                }
            }
            if (saw_cont) return -3;
            if (saw_winch) return -2;
        }

        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = read((int)fd, buf, (size_t)cap);
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return -1;
                return -(10 + errno);
            }
            return (int32_t)n; /* 0 = EOF, >0 = bytes read */
        }
    }
}

int32_t bhop_term_write_all(int32_t fd, const uint8_t *buf, int32_t len) {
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
#endif
