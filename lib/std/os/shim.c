/* The C side of std/os (spec 13.4): the command line and environment that
 * the runtime's `main` keeps, and the start of a child with posix_spawnp,
 * which is safe in a process of many threads (no code of this process runs
 * in the child). Functions report errors explicitly rather than through
 * thread-local errno. The runtime's own functions for exit and children
 * (runtime/bhop_rt.c) are declared in os.bhop with extern fn. */
#define _GNU_SOURCE                 /* pipe2, posix_spawn_file_actions_addchdir_np */
#include <stddef.h>

#ifdef _WIN32
#define BHOP_SHIM_WEAK
#else
#define BHOP_SHIM_WEAK __attribute__((weak))
#endif

#ifndef BHOP_SELF_HOSTED_RT
/* The command line, which the C seed runtime's `main` keeps. */
extern int bhop_argc;
extern char **bhop_argv;

BHOP_SHIM_WEAK int bhop_std_os_argc(void) { return bhop_argc; }
BHOP_SHIM_WEAK const char *bhop_std_os_arg(int i) { return i >= 0 && i < bhop_argc ? bhop_argv[i] : NULL; }
#endif

#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern char **environ;

BHOP_SHIM_WEAK const char *bhop_std_os_default_temp_dir(void) { return "/tmp"; }

/* The environment as given at startup, entry i, or NULL past the end. */
BHOP_SHIM_WEAK const char *bhop_std_os_environ_at(size_t i) { return environ[i]; }

/* Close once: retrying could close a descriptor another thread has reused.
 * Return negative errno, like the runtime's descriptor operations. */
BHOP_SHIM_WEAK int bhop_std_os_close_fd(int fd)
{
    return close(fd) == 0 ? 0 : -errno;
}

/* The errno values std/os tests for, by their position here. */
BHOP_SHIM_WEAK int bhop_std_os_errno(int which)
{
    switch (which) {
    case 0: return ENOSYS;
    case 1: return EINVAL;
    default: return EINVAL;
    }
}

/* The stream modes of bhop_std_os_spawn, as std/os declares them. */
enum { MODE_INHERIT = 1, MODE_PIPE = 2, MODE_NULL = 3, MODE_FILE = 4 };

/* Darwin has no pipe2; POSIX_SPAWN_CLOEXEC_DEFAULT below also closes a
 * descriptor caught between pipe and fcntl by another task's spawn. */
static int pipe_cloexec(int fds[2])
{
#ifdef __APPLE__
    if (pipe(fds) != 0)
        return errno;
    if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) == -1 || fcntl(fds[1], F_SETFD, FD_CLOEXEC) == -1) {
        int e = errno;
        close(fds[0]);
        close(fds[1]);
        return e;
    }
    return 0;
#else
    return pipe2(fds, O_CLOEXEC) == 0 ? 0 : errno;
#endif
}

/* The `n` NUL-terminated strings of `blob`, and a NULL, as an array that
 * points into it; NULL when out of memory. `extra` more slots are left
 * before the NULL. */
static char **split(const uint8_t *blob, size_t len, size_t extra, size_t *count)
{
    size_t n = 0;
    for (size_t i = 0; i < len; i++)
        n += blob[i] == 0;
    char **v = calloc(n + extra + 1, sizeof *v);
    if (v == NULL)
        return NULL;
    size_t k = 0, start = 0;
    for (size_t i = 0; i < len; i++) {
        if (blob[i] == 0) {
            v[k++] = (char *)blob + start;
            start = i + 1;
        }
    }
    *count = k;
    return v;
}

/* Whether the entry `e` ("NAME=value") sets the name of `c`, also an
 * entry. */
static int same_name(const char *e, const char *c)
{
    const char *eq = strchr(c, '=');
    size_t n = eq ? (size_t)(eq - c) : strlen(c);
    return strncmp(e, c, n) == 0 && e[n] == '=';
}

/* Starts `prog` (looked up in PATH unless it holds '/') with the
 * arguments in `args` (each NUL-terminated, argv[0] first), this process's
 * environment with the entries of `env` ("NAME=value", one per name)
 * replacing or adding to it, in the directory `dir` (NULL: this one), and
 * the streams of `modes` (MODE_FILE: the descriptor in `fds`). It gives
 * the child's pid and, for each MODE_PIPE stream, this process's end of
 * the pipe in `mine` (-1 for the others), made non-blocking: the runtime
 * waits for it to be ready. 0, or an errno value. */
BHOP_SHIM_WEAK int bhop_std_os_spawn(const char *prog, const uint8_t *args, size_t args_len,
                     const uint8_t *env, size_t env_len, const char *dir,
                     const int32_t *modes, const int32_t *fds,
                     intptr_t *pid, int32_t *mine)
{
    int err = 0;
    size_t argc = 0, nchanges = 0, nenv = 0;
    char **argv = NULL, **changes = NULL, **envp = NULL;
    char *path = NULL;
    int theirs[3] = {-1, -1, -1};
    mine[0] = mine[1] = mine[2] = -1;

    /* A relative path holding '/' is relative to this process's
     * directory, also when the child gets another one (std.md 6). */
    if (dir != NULL && strchr(prog, '/') != NULL && prog[0] != '/') {
        char *cwd = getcwd(NULL, 0);
        if (cwd == NULL)
            return errno;
        size_t a = strlen(cwd), b = strlen(prog);
        path = malloc(a + b + 2);
        if (path == NULL) {
            free(cwd);
            return ENOMEM;
        }
        memcpy(path, cwd, a);
        path[a] = '/';
        memcpy(path + a + 1, prog, b + 1);
        free(cwd);
        prog = path;
    }

    argv = split(args, args_len, 0, &argc);
    changes = split(env, env_len, 0, &nchanges);
    size_t total = 0;
    while (environ[total] != NULL)
        total++;
    envp = calloc(total + nchanges + 1, sizeof *envp);
    if (argv == NULL || changes == NULL || envp == NULL) {
        err = ENOMEM;
        goto out;
    }
    for (size_t i = 0; i < total; i++) {
        int changed = 0;
        for (size_t j = 0; j < nchanges && !changed; j++)
            changed = same_name(environ[i], changes[j]);
        if (!changed)
            envp[nenv++] = environ[i];
    }
    for (size_t j = 0; j < nchanges; j++)
        envp[nenv++] = changes[j];

    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    posix_spawn_file_actions_init(&fa);
    posix_spawnattr_init(&at);

    for (int k = 0; k < 3 && err == 0; k++) {
        switch (modes[k]) {
        case MODE_NULL:
            err = posix_spawn_file_actions_addopen(&fa, k, "/dev/null",
                                                   k == 0 ? O_RDONLY : O_WRONLY, 0);
            break;
        case MODE_FILE:
            err = posix_spawn_file_actions_adddup2(&fa, fds[k], k);
            break;
        case MODE_PIPE: {
            int p[2];
            err = pipe_cloexec(p);
            if (err != 0)
                break;
            /* The child reads stdin's pipe and writes the others. */
            theirs[k] = k == 0 ? p[0] : p[1];
            mine[k] = k == 0 ? p[1] : p[0];
            int fl = fcntl(mine[k], F_GETFL);
            if (fl < 0 || fcntl(mine[k], F_SETFL, fl | O_NONBLOCK) < 0)
                err = errno;
            else
                err = posix_spawn_file_actions_adddup2(&fa, theirs[k], k);
            break;
        }
        default:
#ifdef __APPLE__
            /* Darwin closes inherited standard streams too unless a file
             * action names them. */
            err = posix_spawn_file_actions_addinherit_np(&fa, k);
#endif
            break;
        }
    }
    if (err == 0 && dir != NULL)
        err = posix_spawn_file_actions_addchdir_np(&fa, dir);

    if (err == 0) {
        /* No signal blocked and every signal at its default disposition:
         * the runtime ignores SIGPIPE (std.md 4.3). */
        sigset_t set;
        short flags = POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
#ifdef __APPLE__
        flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
        sigemptyset(&set);
        posix_spawnattr_setsigmask(&at, &set);
        sigfillset(&set);
        posix_spawnattr_setsigdefault(&at, &set);
        posix_spawnattr_setflags(&at, flags);
        pid_t p = 0;
        err = posix_spawnp(&p, prog, &fa, &at, argv, envp);
        *pid = (int32_t)p;
    }
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);

out:
    for (int k = 0; k < 3; k++) {
        if (theirs[k] >= 0)
            close(theirs[k]);
        if (err != 0 && mine[k] >= 0) {
            close(mine[k]);
            mine[k] = -1;
        }
    }
    free(argv);
    free(changes);
    free(envp);
    free(path);
    return err;
}

#endif /* !_WIN32 */
