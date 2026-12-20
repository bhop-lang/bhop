/* std/os child process support. The spawn token is the owned kernel handle,
 * which remains valid even when a short-lived child's PID is reused. */
#include "bhop_win_argv.h"

static int win_process_errno(DWORD e)
{
    switch (e) {
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: return ENOENT;
    case ERROR_DIRECTORY: return ENOTDIR;
    case ERROR_ACCESS_DENIED: case ERROR_PRIVILEGE_NOT_HELD: return EACCES;
    case ERROR_BAD_EXE_FORMAT: return ENOEXEC;
    case ERROR_INVALID_HANDLE: return EBADF;
    case ERROR_NOT_ENOUGH_MEMORY: case ERROR_OUTOFMEMORY: return ENOMEM;
    case ERROR_FILENAME_EXCED_RANGE: return ENAMETOOLONG;
    case ERROR_INVALID_PARAMETER: case ERROR_INVALID_NAME: return EINVAL;
    default: return EIO;
    }
}

static wchar_t *win_wide(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    if (!n)
        return NULL;
    wchar_t *w = malloc((size_t)n * sizeof *w);
    if (w) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n);
    return w;
}

static INIT_ONCE temp_once = INIT_ONCE_STATIC_INIT;
static char *temp_utf8;

static BOOL CALLBACK win_save_temp_dir(PINIT_ONCE once, void *arg, void **context)
{
    (void)once;
    (void)arg;
    (void)context;
    wchar_t path[MAX_PATH + 1];
    DWORD len = GetTempPathW(MAX_PATH + 1, path);
    if (!len || len > MAX_PATH)
        return TRUE;
    int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, NULL, 0, NULL, NULL);
    if (bytes) {
        temp_utf8 = malloc((size_t)bytes);
        if (!temp_utf8)
            out_of_memory("reading the temporary directory");
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, temp_utf8, bytes, NULL, NULL);
    }
    return TRUE;
}

const char *bhop_std_os_default_temp_dir(void)
{
    InitOnceExecuteOnce(&temp_once, win_save_temp_dir, NULL, NULL);
    return temp_utf8 ? temp_utf8 : ".";
}

static INIT_ONCE env_once = INIT_ONCE_STATIC_INIT;
static char **env_utf8;
static size_t env_count;

static BOOL CALLBACK win_save_env(PINIT_ONCE once, void *arg, void **context)
{
    (void)once;
    (void)arg;
    (void)context;
    wchar_t *block = GetEnvironmentStringsW();
    if (!block)
        out_of_memory("reading the process environment");
    size_t count = 0;
    for (wchar_t *p = block; *p; p += wcslen(p) + 1) count++;
    env_utf8 = calloc(count + 1, sizeof *env_utf8);
    if (!env_utf8)
        out_of_memory("reading the process environment");
    for (wchar_t *p = block; *p; p += wcslen(p) + 1) {
        int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, p, -1, NULL, 0, NULL, NULL);
        if (!n)
            continue;
        char *entry = malloc((size_t)n);
        if (!entry)
            out_of_memory("reading the process environment");
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, p, -1, entry, n, NULL, NULL);
        env_utf8[env_count++] = entry;
    }
    FreeEnvironmentStringsW(block);
    return TRUE;
}

const char *bhop_std_os_environ_at(size_t i)
{
    InitOnceExecuteOnce(&env_once, win_save_env, NULL, NULL);
    return i < env_count ? env_utf8[i] : NULL;
}

int bhop_std_os_close_fd(int fd) { return win_close_fd(fd); }
int bhop_std_os_errno(int which) { return which == 0 ? ENOSYS : EINVAL; }

static int win_env_cmp(const void *pa, const void *pb)
{
    const wchar_t *a = *(const wchar_t *const *)pa, *b = *(const wchar_t *const *)pb;
    /* Hidden per-drive entries begin with '=' and have a second separator. */
    const wchar_t *ae = wcschr(a + (*a == L'='), L'=');
    const wchar_t *be = wcschr(b + (*b == L'='), L'=');
    return CompareStringOrdinal(a, ae ? (int)(ae - a) : -1, b, be ? (int)(be - b) : -1, TRUE) - CSTR_EQUAL;
}

/* Merge overrides without ever changing the parent's environment. */
static wchar_t *win_child_env(const uint8_t *changes, size_t bytes)
{
    wchar_t *base = GetEnvironmentStringsW(), *extra = NULL, *result = NULL;
    wchar_t **entries = NULL;
    if (!base || bytes > INT_MAX)
        goto done;
    int nw = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)changes, (int)bytes, NULL, 0);
    if (!nw)
        goto done;
    extra = malloc((size_t)nw * sizeof *extra);
    if (!extra)
        goto done;
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)changes, (int)bytes, extra, nw);
    size_t n = 0;
    for (wchar_t *p = base; *p; p += wcslen(p) + 1) n++;
    if (extra[nw - 1] != 0)
        goto done;
    for (int i = 0; i < nw; i++)
        if (extra[i] == 0) n++;
    entries = malloc(n * sizeof *entries);
    if (!entries)
        goto done;
    n = 0;
    for (wchar_t *p = base; *p; p += wcslen(p) + 1) entries[n++] = p;
    for (wchar_t *p = extra; p < extra + nw; p += wcslen(p) + 1) {
        size_t i = 0;
        while (i < n && win_env_cmp(&entries[i], &p) != 0)
            i++;
        entries[i] = p;
        if (i == n)
            n++;
    }
    qsort(entries, n, sizeof *entries, win_env_cmp);
    size_t chars = 1;
    for (size_t i = 0; i < n; i++) chars += wcslen(entries[i]) + 1;
    result = malloc(chars * sizeof *result);
    if (result) {
        wchar_t *out = result;
        for (size_t i = 0; i < n; i++) {
            size_t len = wcslen(entries[i]) + 1;
            memcpy(out, entries[i], len * sizeof *out);
            out += len;
        }
        *out = 0;
    }
done:
    free(entries);
    free(extra);
    if (base)
        FreeEnvironmentStringsW(base);
    return result;
}

static int win_child_stream(int k, int mode, int fd, HANDLE *child, int32_t *mine)
{
    enum { INHERIT = 1, PIPE, DEV_NULL, FILE_FD };
    DWORD access = k == 0 ? GENERIC_READ : GENERIC_WRITE;
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    if (mode == PIPE) {
        HANDLE rd, wr;
        if (!CreatePipe(&rd, &wr, NULL, 0))
            return win_process_errno(GetLastError());
        HANDLE parent = k == 0 ? wr : rd, remote = k == 0 ? rd : wr;
        *child = win_child_handle(remote);
        DWORD err = GetLastError();
        CloseHandle(remote);
        if (!*child) {
            CloseHandle(parent);
            return win_process_errno(err);
        }
        /* Set the runtime-owned end nonblocking before any bytes can arrive. */
        DWORD state = PIPE_NOWAIT;
        if (!SetNamedPipeHandleState(parent, &state, NULL, NULL)) {
            int e = win_pipe_error(GetLastError());
            CloseHandle(parent);
            return e;
        }
        *mine = _open_osfhandle((intptr_t)parent, _O_BINARY | _O_NOINHERIT | (k == 0 ? _O_WRONLY : _O_RDONLY));
        if (*mine < 0) {
            int e = errno;
            CloseHandle(parent);
            return e;
        }
        return 0;
    }
    if (mode == INHERIT || mode == FILE_FD) {
        HANDLE h = mode == FILE_FD ? win_fd_handle(fd) :
            GetStdHandle(k == 0 ? STD_INPUT_HANDLE : k == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
        if (h && h != INVALID_HANDLE_VALUE) {
            *child = win_child_handle(h);
            return *child ? 0 : win_process_errno(GetLastError());
        }
        if (mode == FILE_FD)
            return EBADF;
        /* An inherited stream can be absent, for example in a GUI process. */
        return 0;
    }
    if (mode != DEV_NULL)
        return EINVAL;
    *child = CreateFileW(L"NUL", access, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    return *child == INVALID_HANDLE_VALUE ? win_process_errno(GetLastError()) : 0;
}

/* Search only the parent's PATH for bare names. Resolve explicit relative
 * paths in the parent, even when the child has a different working directory. */
static wchar_t *win_program_path(const wchar_t *prog, int *err)
{
    bool bare = !wcspbrk(prog, L"/\\:");
    wchar_t *path = NULL, *resolved = NULL;
    if (bare) {
        DWORD n = GetEnvironmentVariableW(L"PATH", NULL, 0);
        if (!n) { *err = ENOENT; return NULL; }
        path = malloc((size_t)n * sizeof *path);
        if (!path) { *err = ENOMEM; return NULL; }
        DWORD used = GetEnvironmentVariableW(L"PATH", path, n);
        if (!used || used >= n) { *err = EAGAIN; goto done; }
    }
    DWORD n = SearchPathW(path, prog, L".exe", 0, NULL, NULL);
    if (!n) { *err = win_process_errno(GetLastError()); goto done; }
    resolved = malloc((size_t)n * sizeof *resolved);
    if (!resolved) { *err = ENOMEM; goto done; }
    DWORD used = SearchPathW(path, prog, L".exe", n, resolved, NULL);
    if (!used || used >= n) {
        *err = used ? EAGAIN : win_process_errno(GetLastError());
        free(resolved);
        resolved = NULL;
    }
done:
    free(path);
    return resolved;
}

int bhop_std_os_spawn(const char *prog, const uint8_t *args, size_t args_len,
                     const uint8_t *env, size_t env_len, const char *dir,
                     const int32_t *modes, const int32_t *fds, intptr_t *token, int32_t *mine)
{
    int err = ENOMEM;
    STARTUPINFOEXW si = {0};
    PROCESS_INFORMATION process = {0};
    HANDLE streams[3] = {0}, inherit[3];
    size_t nhandles = 0, argc = 0;
    bool attr_init = false;
    wchar_t *program = win_wide(prog), *resolved = NULL, *cwd = dir ? win_wide(dir) : NULL;
    wchar_t *block = env_len ? win_child_env(env, env_len) : NULL, *line = NULL;
    char **argv = NULL;
    mine[0] = mine[1] = mine[2] = -1;
    if (!program || (dir && !cwd) || (env_len && !block))
        goto done;
    resolved = win_program_path(program, &err);
    if (!resolved)
        goto done;
    for (size_t i = 0; i < args_len; i++) argc += args[i] == 0;
    argv = calloc(argc + 1, sizeof *argv);
    if (!argv)
        goto done;
    for (size_t i = 0, n = 0; i < args_len; i += strlen((const char *)args + i) + 1)
        argv[n++] = (char *)args + i;
    line = win_command_line(argv);
    if (!line) { err = errno; goto done; }
    for (int k = 0; k < 3; k++) {
        err = win_child_stream(k, modes[k], fds[k], &streams[k], &mine[k]);
        if (err)
            goto done;
        if (streams[k])
            inherit[nhandles++] = streams[k];
    }
    si.StartupInfo.cb = sizeof(STARTUPINFOW);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = streams[0];
    si.StartupInfo.hStdOutput = streams[1];
    si.StartupInfo.hStdError = streams[2];
    DWORD flags = CREATE_UNICODE_ENVIRONMENT;
    if (nhandles) {
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(NULL, 1, 0, &bytes);
        si.lpAttributeList = malloc(bytes);
        if (!si.lpAttributeList) { err = ENOMEM; goto done; }
        if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes)) {
            err = win_process_errno(GetLastError()); goto done;
        }
        attr_init = true;
        if (!UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       inherit, nhandles * sizeof *inherit, NULL, NULL)) {
            err = win_process_errno(GetLastError()); goto done;
        }
        flags |= EXTENDED_STARTUPINFO_PRESENT;
        si.StartupInfo.cb = sizeof si;
    }
    if (!CreateProcessW(resolved, line, NULL, NULL, nhandles != 0, flags, block, cwd, &si.StartupInfo, &process)) {
        err = win_process_errno(GetLastError()); goto done;
    }
    CloseHandle(process.hThread);
    *token = (intptr_t)process.hProcess;
    err = 0;
done:
    if (attr_init)
        DeleteProcThreadAttributeList(si.lpAttributeList);
    free(si.lpAttributeList);
    for (int i = 0; i < 3; i++) {
        if (streams[i] && streams[i] != INVALID_HANDLE_VALUE)
            CloseHandle(streams[i]);
        if (err && mine[i] >= 0) { _close(mine[i]); mine[i] = -1; }
    }
    free(argv);
    free(line);
    free(resolved);
    free(program);
    free(cwd);
    free(block);
    return err;
}

typedef struct {
    HANDLE process;
    bool killed;
} WinChild;

void *bhop_child_watch(intptr_t token, int *err)
{
    WinChild *ch = calloc(1, sizeof *ch);
    if (!ch) {
        HANDLE h = (HANDLE)token;
        TerminateProcess(h, 1);
        WaitForSingleObject(h, INFINITE);
        CloseHandle(h);
        *err = ENOMEM;
        return NULL;
    }
    ch->process = (HANDLE)token;
    *err = 0;
    return ch;
}

int bhop_child_kill(void *child)
{
    WinChild *ch = child;
    if (WaitForSingleObject(ch->process, 0) == WAIT_OBJECT_0)
        return 0;
    if (TerminateProcess(ch->process, 1)) {
        ch->killed = true;
        return 0;
    }
    DWORD err = GetLastError();
    return WaitForSingleObject(ch->process, 0) == WAIT_OBJECT_0 ? 0 : win_process_errno(err);
}

int bhop_child_wait(void *child, int *code, int *sig)
{
    WinChild *ch = child;
    for (;;) {
        if (win_io_pause(INT64_MAX, false)) {
            bhop_child_kill(ch);
            return 1;
        }
        DWORD ready = WaitForSingleObject(ch->process, 0);
        if (ready == WAIT_FAILED)
            bhop_panic("invalid-argument", "could not wait for child process", "<runtime>", 0, 0);
        if (ready == WAIT_OBJECT_0) {
            DWORD status;
            if (!GetExitCodeProcess(ch->process, &status))
                bhop_panic("invalid-argument", "could not read child exit status", "<runtime>", 0, 0);
            *sig = ch->killed ? 9 : status == WIN_STATUS_PIPE_BROKEN ? 13 : 0;
            *code = *sig ? -1 : (int32_t)status;
            return 0;
        }
        if (win_io_pause(INT64_MAX, true)) {
            bhop_child_kill(ch);
            return 1;
        }
    }
}

void bhop_child_end(void *child)
{
    WinChild *ch = child;
    bhop_child_kill(ch);
    WaitForSingleObject(ch->process, INFINITE);
}

void bhop_child_release(void *child)
{
    WinChild *ch = child;
    CloseHandle(ch->process);
    free(ch);
}

_Noreturn void bhop_os_exit(int code)
{
    AcquireSRWLockExclusive(&output_lock);
    win_print_flush(stdout);
    win_print_flush(stderr);
    _Exit(code);
}

bhop_str bhop_os_message(int32_t code)
{
    char message[256];
    if (strerror_s(message, sizeof message, code) != 0)
        snprintf(message, sizeof message, "error %d", code);
    if (message[0] >= 'A' && message[0] <= 'Z' && message[1] >= 'a' && message[1] <= 'z')
        message[0] += 'a' - 'A';
    return bhop_str_from_bytes((const uint8_t *)message, strlen(message));
}
