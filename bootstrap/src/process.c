#define _POSIX_C_SOURCE 200809L
#include "platform.h"

#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>

#include "../../runtime/bhop_win_argv.h"

static int run_process(char *const argv[], char *out, size_t capacity, FILE *log, const char *cwd)
{
    wchar_t *line = win_command_line(argv);
    if (!line)
        return -1;
    wchar_t *directory = cwd ? platform_windows_wide_path(cwd) : NULL;
    if (cwd && !directory) {
        free(line);
        return -1;
    }
    STARTUPINFOEXW si = {0};
    PROCESS_INFORMATION process = {0};
    HANDLE handles[3] = {0};
    FILE *capture = NULL;
    DWORD flags = 0;
    int result = -1;
    si.StartupInfo.cb = sizeof(STARTUPINFOW);
    if (out && capacity) {
        capture = platform_windows_temp_file();
        if (!capture)
            goto done;
    }
    FILE *stream = log ? log : capture;
    HANDLE stdout_handle = stream ? (HANDLE)_get_osfhandle(_fileno(stream)) : GetStdHandle(STD_OUTPUT_HANDLE);
    si.StartupInfo.hStdOutput = win_child_handle(stdout_handle);
    if (stream && !si.StartupInfo.hStdOutput)
        goto done;
    si.StartupInfo.hStdInput = win_child_handle(GetStdHandle(STD_INPUT_HANDLE));
    si.StartupInfo.hStdError = win_child_handle(log ? stdout_handle : GetStdHandle(STD_ERROR_HANDLE));
    size_t n = 0;
    if (si.StartupInfo.hStdInput)
        handles[n++] = si.StartupInfo.hStdInput;
    if (si.StartupInfo.hStdOutput)
        handles[n++] = si.StartupInfo.hStdOutput;
    if (si.StartupInfo.hStdError)
        handles[n++] = si.StartupInfo.hStdError;
    if (n) {
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(NULL, 1, 0, &bytes);
        void *list = malloc(bytes);
        if (!list || !InitializeProcThreadAttributeList(list, 1, 0, &bytes)) {
            free(list);
            goto done;
        }
        si.lpAttributeList = list;
        if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       handles, n * sizeof *handles, NULL, NULL))
            goto done;
        si.StartupInfo.cb = sizeof si;
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        flags = EXTENDED_STARTUPINFO_PRESENT;
    }
    if (CreateProcessW(NULL, line, NULL, NULL, n != 0, flags, NULL, directory,
                       &si.StartupInfo, &process)) {
        DWORD code;
        if (WaitForSingleObject(process.hProcess, INFINITE) == WAIT_OBJECT_0 &&
            GetExitCodeProcess(process.hProcess, &code))
            result = (int)code;
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    } else if (log) {
        DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
            fprintf(log, "cannot find '%s'; check its path or add its directory to PATH\n", argv[0]);
        else
            fprintf(log, "cannot start '%s' (Windows error %lu)\n", argv[0], (unsigned long)error);
    }
done:
    for (size_t i = 0; i < 3; i++)
        if (handles[i])
            CloseHandle(handles[i]);
    if (si.lpAttributeList) {
        DeleteProcThreadAttributeList(si.lpAttributeList);
        free(si.lpAttributeList);
    }
    if (capture) {
        if (_fseeki64(capture, 0, SEEK_SET) == 0) {
            size_t len = fread(out, 1, capacity - 1, capture);
            out[len] = 0;
            if (fgetc(capture) != EOF || ferror(capture))
                result = -1;
        } else {
            result = -1;
        }
        if (fclose(capture) != 0)
            result = -1;
    }
    free(directory);
    free(line);
    return result;
}

int platform_run_wait(char *const argv[], char *out, size_t capacity)
{
    return run_process(argv, out, capacity, NULL, NULL);
}

int platform_run_capture_stderr(char *const argv[], char *out, size_t capacity)
{
    FILE *capture = platform_windows_temp_file();
    if (!capture)
        return -1;
    int status = run_process(argv, NULL, 0, capture, NULL);
    if (out && capacity) {
        out[0] = 0;
        if (_fseeki64(capture, 0, SEEK_SET) == 0) {
            size_t len = fread(out, 1, capacity - 1, capture);
            out[len] = 0;
        }
    }
    fclose(capture);
    return status;
}

int platform_windows_run_logged(char *const argv[], const char *path, const char *cwd)
{
    FILE *log = platform_open_write(path);
    if (!log)
        return -1;
    int status = run_process(argv, NULL, 0, log, cwd);
    return fclose(log) == 0 ? status : -1;
}
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

int platform_run_wait(char *const argv[], char *out, size_t capacity)
{
    int fd[2] = {-1, -1};
    if (out && capacity && pipe(fd) != 0)
        return -1;
    pid_t pid = fork();
    if (pid == 0) {
        if (fd[1] >= 0) {
            close(fd[0]);
            if (fd[1] != STDOUT_FILENO) {
                if (dup2(fd[1], STDOUT_FILENO) < 0)
                    _exit(127);
                close(fd[1]);
            }
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    bool ok = pid > 0;
    if (fd[1] >= 0) {
        close(fd[1]);
        size_t pos = 0;
        char buf[4096];
        ssize_t n;
        while ((n = read(fd[0], buf, sizeof buf)) != 0) {
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                ok = false;
                break;
            }
            if ((size_t)n >= capacity - pos)
                ok = false;
            else if (ok) {
                memcpy(out + pos, buf, (size_t)n);
                pos += (size_t)n;
            }
        }
        out[pos] = 0;
        close(fd[0]);
    }
    if (pid < 0)
        return -1;
    int status;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    return ok && waited == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int platform_run_capture_stderr(char *const argv[], char *out, size_t capacity)
{
    int fd[2] = {-1, -1};
    if (out && capacity && pipe(fd) != 0)
        return -1;
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            if (devnull > STDERR_FILENO)
                close(devnull);
        }
        if (fd[1] >= 0) {
            close(fd[0]);
            if (fd[1] != STDERR_FILENO) {
                if (dup2(fd[1], STDERR_FILENO) < 0)
                    _exit(127);
                close(fd[1]);
            }
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    if (fd[1] >= 0) {
        close(fd[1]);
        size_t pos = 0;
        char buf[4096];
        ssize_t n;
        while ((n = read(fd[0], buf, sizeof buf)) != 0) {
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
            if (pos + 1 < capacity) {
                size_t room = capacity - 1 - pos;
                size_t take = (size_t)n < room ? (size_t)n : room;
                memcpy(out + pos, buf, take);
                pos += take;
            }
        }
        out[pos] = 0;
        close(fd[0]);
    }
    if (pid < 0)
        return -1;
    int status;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    return waited == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
#endif
