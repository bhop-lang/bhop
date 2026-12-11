#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE /* mkdtemp on Darwin */
#include "platform.h"
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#ifdef _WIN32
struct PlatformDir {
    HANDLE search;
    WIN32_FIND_DATAW data;
    bool first;
    char name[4 * MAX_PATH]; /* UTF-8 for WIN32_FIND_DATAW.cFileName */
};

static wchar_t *wide_path(const char *path, size_t extra)
{
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (!count) {
        errno = EINVAL;
        return NULL;
    }
    wchar_t *wide = malloc(((size_t)count + extra) * sizeof *wide);
    if (wide && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, count)) {
        free(wide);
        return NULL;
    }
    return wide;
}

wchar_t *platform_windows_wide_path(const char *path)
{
    return wide_path(path, 0);
}

bool platform_windows_env_path(const wchar_t *name, char *out, size_t capacity)
{
    wchar_t value[32768];
    DWORD n = GetEnvironmentVariableW(name, value, sizeof value / sizeof *value);
    if (!n || n >= sizeof value / sizeof *value)
        return false;
    int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, -1, NULL, 0, NULL, NULL);
    return bytes > 0 && (size_t)bytes <= capacity &&
           WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, -1, out, bytes, NULL, NULL);
}

bool platform_windows_cache_dir(char *out, size_t capacity)
{
    size_t suffix = strlen("/bhopc");
    if (capacity <= suffix ||
        !(platform_windows_env_path(L"XDG_CACHE_HOME", out, capacity - suffix) ||
          platform_windows_env_path(L"LOCALAPPDATA", out, capacity - suffix)))
        return false;
    memcpy(out + strlen(out), "/bhopc", suffix + 1);
    return true;
}

PlatformDir *platform_dir_open(const char *path)
{
    if (!*path)
        return NULL;
    wchar_t *pattern = wide_path(path, 2);
    if (!pattern)
        return NULL;
    DWORD attrs = GetFileAttributesW(pattern);
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        free(pattern);
        return NULL;
    }
    PlatformDir *dir = malloc(sizeof *dir);
    if (!dir) {
        free(pattern);
        return NULL;
    }
    size_t n = wcslen(pattern);
    if (pattern[n - 1] != L'/' && pattern[n - 1] != L'\\' && pattern[n - 1] != L':')
        pattern[n++] = L'\\';
    pattern[n++] = L'*';
    pattern[n] = 0;
    dir->search = FindFirstFileW(pattern, &dir->data);
    DWORD error = GetLastError();
    free(pattern);
    dir->first = dir->search != INVALID_HANDLE_VALUE;
    if (!dir->first && error != ERROR_FILE_NOT_FOUND) {
        free(dir);
        return NULL;
    }
    return dir;
}

const char *platform_dir_read(PlatformDir *dir)
{
    if (dir->search == INVALID_HANDLE_VALUE)
        return NULL;
    while (dir->first || FindNextFileW(dir->search, &dir->data)) {
        dir->first = false;
        if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, dir->data.cFileName, -1,
                                dir->name, sizeof dir->name, NULL, NULL))
            return dir->name;
    }
    return NULL;
}

void platform_dir_close(PlatformDir *dir)
{
    if (dir->search != INVALID_HANDLE_VALUE)
        FindClose(dir->search);
    free(dir);
}
#else
PlatformDir *platform_dir_open(const char *path)
{
    return opendir(path);
}

const char *platform_dir_read(PlatformDir *dir)
{
    struct dirent *entry = readdir(dir);
    return entry ? entry->d_name : NULL;
}

void platform_dir_close(PlatformDir *dir)
{
    closedir(dir);
}
#endif

#ifdef _WIN32
static char *final_path(const wchar_t *name)
{
    wchar_t module[32768];
    HANDLE file = CreateFileW(name, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return NULL;
    DWORD n = GetFinalPathNameByHandleW(file, module, sizeof module / sizeof *module, VOLUME_NAME_DOS);
    CloseHandle(file);
    if (!n || n >= sizeof module / sizeof *module)
        return NULL;

    /* Use the drive or UNC spelling that the compiler can join with '/'. */
    wchar_t *resolved = module;
    if (wcsncmp(module, L"\\\\?\\UNC\\", 8) == 0) {
        resolved = module + 6;
        *resolved = L'\\';
    } else if (wcsncmp(module, L"\\\\?\\", 4) == 0 && n > 6 && module[5] == L':') {
        resolved = module + 4;
    } else {
        return NULL;
    }
    int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, resolved, -1, NULL, 0, NULL, NULL);
    if (!bytes)
        return NULL;
    char *path = malloc((size_t)bytes);
    if (!path)
        return NULL;
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, resolved, -1, path, bytes, NULL, NULL)) {
        free(path);
        return NULL;
    }
    for (int i = 0; i < bytes; i++)
        if (path[i] == '\\')
            path[i] = '/';
    return path;
}

PlatformFileKind platform_file_kind(const char *path)
{
    wchar_t *wide = wide_path(path, 0);
    if (!wide)
        return PLATFORM_MISSING;
    DWORD attrs = GetFileAttributesW(wide);
    free(wide);
    if (attrs == INVALID_FILE_ATTRIBUTES)
        return PLATFORM_MISSING;
    if (attrs & FILE_ATTRIBUTE_DIRECTORY)
        return PLATFORM_DIRECTORY;
    return attrs & FILE_ATTRIBUTE_DEVICE ? PLATFORM_OTHER : PLATFORM_FILE;
}

FILE *platform_open_read(const char *path)
{
    wchar_t *wide = wide_path(path, 0);
    if (!wide)
        return NULL;
    FILE *f = NULL;
    _wfopen_s(&f, wide, L"rb");
    free(wide);
    return f;
}

FILE *platform_open_regular(const char *path, uint64_t *size)
{
    wchar_t *wide = wide_path(path, 0);
    if (!wide)
        return NULL;
    HANDLE file = CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD error = GetLastError();
    free(wide);
    if (file == INVALID_HANDLE_VALUE) {
        errno = error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? ENOENT :
                error == ERROR_DIRECTORY ? ENOTDIR : EIO;
        return NULL;
    }
    LARGE_INTEGER bytes;
    if (GetFileType(file) != FILE_TYPE_DISK || !GetFileSizeEx(file, &bytes) || bytes.QuadPart < 0) {
        CloseHandle(file);
        errno = EIO;
        return NULL;
    }
    int fd = _open_osfhandle((intptr_t)file, _O_BINARY | _O_RDONLY);
    if (fd < 0) {
        CloseHandle(file);
        return NULL;
    }
    FILE *stream = _fdopen(fd, "rb");
    if (!stream)
        _close(fd);
    *size = (uint64_t)bytes.QuadPart;
    return stream;
}

char *platform_real_path_alloc(const char *path)
{
    wchar_t *wide = wide_path(path, 0);
    if (!wide)
        return NULL;
    char *resolved = final_path(wide);
    free(wide);
    return resolved;
}
#else
PlatformFileKind platform_file_kind(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0)
        return PLATFORM_MISSING;
    if (S_ISDIR(st.st_mode))
        return PLATFORM_DIRECTORY;
    return S_ISREG(st.st_mode) ? PLATFORM_FILE : PLATFORM_OTHER;
}

FILE *platform_open_read(const char *path)
{
    return fopen(path, "rb");
}

FILE *platform_open_regular(const char *path, uint64_t *size)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0)
        return NULL;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0) {
        close(fd);
        errno = EIO;
        return NULL;
    }
    FILE *stream = fdopen(fd, "rb");
    if (!stream)
        close(fd);
    *size = (uint64_t)st.st_size;
    return stream;
}

char *platform_real_path_alloc(const char *path)
{
    return realpath(path, NULL);
}
#endif

static bool copy_path(char *resolved, char *out, size_t capacity)
{
    if (!resolved)
        return false;
    size_t n = strlen(resolved);
    if (n < capacity)
        memcpy(out, resolved, n + 1);
    free(resolved);
    return n < capacity;
}

bool platform_real_path(const char *path, char *out, size_t capacity)
{
    return copy_path(platform_real_path_alloc(path), out, capacity);
}

bool platform_executable_path(char *path, size_t capacity)
{
#ifdef _WIN32
    wchar_t module[32768];
    DWORD n = GetModuleFileNameW(NULL, module, sizeof module / sizeof *module);
    return n && n < sizeof module / sizeof *module && copy_path(final_path(module), path, capacity);
#elif defined(__APPLE__)
    char executable[PATH_MAX], resolved[PATH_MAX];
    uint32_t size = sizeof executable;
    if (_NSGetExecutablePath(executable, &size) != 0 || !realpath(executable, resolved))
        return false;
    size_t n = strlen(resolved);
    if (n >= capacity)
        return false;
    memcpy(path, resolved, n + 1);
    return true;
#else
    if (capacity < 2)
        return false;
    ssize_t n = readlink("/proc/self/exe", path, capacity);
    if (n <= 0 || (size_t)n >= capacity)
        return false;
    path[n] = 0;
    return true;
#endif
}

#ifndef _WIN32
/* Creates every missing directory of `path` (the whole path). */
bool platform_make_dirs(const char *path)
{
    size_t n = strlen(path);
    char *tmp = malloc(n + 1);
    if (!tmp)
        return false;
    memcpy(tmp, path, n + 1);
    for (size_t i = 1; i <= n; i++) {
        if (tmp[i] != '/' && tmp[i] != 0)
            continue;
        char saved = tmp[i];
        tmp[i] = 0;
        if (mkdir(tmp, 0777) != 0 && errno != EEXIST) {
            free(tmp);
            return false;
        }
        struct stat st;
        if (stat(tmp, &st) != 0 || !S_ISDIR(st.st_mode)) {
            free(tmp);
            return false;
        }
        tmp[i] = saved;
    }
    free(tmp);
    return true;
}

bool platform_writable_dir(const char *path)
{
    return access(path, R_OK | W_OK | X_OK) == 0;
}

FILE *platform_open_write(const char *path)
{
    return fopen(path, "wb");
}

FILE *platform_capture_open(char **text, size_t *len)
{
    return open_memstream(text, len);
}

bool platform_capture_finish(FILE *stream, char **text, size_t *len)
{
    (void)text;
    (void)len;
    bool ok = !ferror(stream);
    return fclose(stream) == 0 && ok;
}

static bool write_bytes(int fd, const uint8_t *p, size_t n)
{
    while (n) {
        ssize_t wrote = write(fd, p, n);
        if (wrote < 0 && errno == EINTR)
            continue;
        if (wrote <= 0)
            return false;
        p += wrote;
        n -= (size_t)wrote;
    }
    return true;
}

bool platform_write_atomic(const char *path, const void *data, size_t len,
                           const void *suffix, size_t suffix_len, PlatformWriteMode mode)
{
    mode_t permissions = mode == PLATFORM_WRITE_EXECUTABLE ? 0755 : 0644;
    if (mode == PLATFORM_REPLACE_SOURCE) {
        struct stat st;
        if (stat(path, &st) != 0)
            return false;
        permissions = st.st_mode & 0777;
    }
    size_t n = strlen(path) + sizeof ".tmpXXXXXX";
    char *tmp = malloc(n);
    if (!tmp)
        return false;
    snprintf(tmp, n, "%s.tmpXXXXXX", path);
    int fd = mkstemp(tmp);
    bool ok = fd >= 0;
    if (ok) {
        ok = fchmod(fd, permissions) == 0 &&
             write_bytes(fd, data, len) && write_bytes(fd, suffix, suffix_len);
        if (close(fd) != 0)
            ok = false;
        if (ok)
            ok = rename(tmp, path) == 0;
        if (!ok)
            unlink(tmp);
    }
    free(tmp);
    return ok;
}
#else

/* Walk back to the deepest existing directory before creating its children.
 * This also leaves drive roots and UNC share roots to the file system. */
bool platform_make_dirs(const char *path)
{
    if (!*path)
        return false;
    wchar_t *wide = wide_path(path, 0);
    if (!wide)
        return false;
    wchar_t *full = _wfullpath(NULL, wide, 0);
    free(wide);
    if (!full)
        return false;
    size_t end = wcslen(full);
    size_t pos = end;
    bool ok = false;
    while (pos) {
        wchar_t saved = full[pos];
        full[pos] = 0;
        DWORD attrs = GetFileAttributesW(full);
        full[pos] = saved;
        if (attrs != INVALID_FILE_ATTRIBUTES) {
            ok = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
            break;
        }
        while (pos && full[pos - 1] == L'\\')
            pos--;
        while (pos && full[pos - 1] != L'\\')
            pos--;
    }
    while (ok && pos < end) {
        while (pos < end && full[pos] == L'\\')
            pos++;
        if (pos == end)
            break;
        while (pos < end && full[pos] != L'\\')
            pos++;
        wchar_t saved = full[pos];
        full[pos] = 0;
        if (!CreateDirectoryW(full, NULL)) {
            DWORD error = GetLastError();
            DWORD attrs = GetFileAttributesW(full);
            ok = error == ERROR_ALREADY_EXISTS && attrs != INVALID_FILE_ATTRIBUTES &&
                 (attrs & FILE_ATTRIBUTE_DIRECTORY);
        }
        full[pos] = saved;
    }
    free(full);
    return ok;
}

bool platform_writable_dir(const char *path)
{
    wchar_t *wide = wide_path(path, 0);
    if (!wide)
        return false;
    HANDLE dir = CreateFileW(wide, FILE_LIST_DIRECTORY | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                             OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(wide);
    if (dir == INVALID_HANDLE_VALUE)
        return false;
    CloseHandle(dir);
    return true;
}

FILE *platform_open_write(const char *path)
{
    wchar_t *wide = wide_path(path, 0);
    if (!wide)
        return NULL;
    FILE *stream = NULL;
    _wfopen_s(&stream, wide, L"wb");
    free(wide);
    return stream;
}

static bool write_bytes(HANDLE file, const uint8_t *p, size_t n)
{
    while (n) {
        DWORD wrote;
        DWORD chunk = n > MAXDWORD ? MAXDWORD : (DWORD)n;
        if (!WriteFile(file, p, chunk, &wrote, NULL) || !wrote)
            return false;
        p += wrote;
        n -= wrote;
    }
    return true;
}

/* name has room for 32 wide characters after the prefix. */
static HANDLE create_unique_file(wchar_t *name, size_t prefix, DWORD access, DWORD sharing, DWORD attributes)
{
    static volatile LONG sequence;
    HANDLE file;
    do {
        swprintf(name + prefix, 32, L".tmp-%08lx-%08lx", GetCurrentProcessId(),
                 (unsigned long)InterlockedIncrement(&sequence));
        file = CreateFileW(name, access, sharing, NULL, CREATE_NEW, attributes, NULL);
    } while (file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_EXISTS);
    return file;
}

FILE *platform_windows_temp_file(void)
{
    wchar_t name[32768];
    DWORD prefix = GetTempPathW(32768 - 32, name);
    if (!prefix || prefix >= 32768 - 32)
        return NULL;
    HANDLE file = create_unique_file(name, prefix, GENERIC_READ | GENERIC_WRITE | DELETE, 0,
                                     FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE);
    if (file == INVALID_HANDLE_VALUE)
        return NULL;
    int fd = _open_osfhandle((intptr_t)file, _O_RDWR | _O_BINARY);
    if (fd < 0) {
        CloseHandle(file);
        return NULL;
    }
    FILE *stream = _fdopen(fd, "w+b");
    if (!stream)
        _close(fd);
    return stream;
}

FILE *platform_capture_open(char **text, size_t *len)
{
    *text = NULL;
    *len = 0;
    return platform_windows_temp_file();
}

bool platform_capture_finish(FILE *stream, char **text, size_t *len)
{
    bool ok = !ferror(stream) && fflush(stream) == 0;
    __int64 size = ok ? _filelengthi64(_fileno(stream)) : -1;
    ok = size >= 0 && (uint64_t)size < SIZE_MAX && _fseeki64(stream, 0, SEEK_SET) == 0;
    char *bytes = ok ? malloc((size_t)size + 1) : NULL;
    ok = bytes && fread(bytes, 1, (size_t)size, stream) == (size_t)size;
    if (fclose(stream) != 0 || !ok) {
        free(bytes);
        return false;
    }
    bytes[size] = 0;
    *text = bytes;
    *len = (size_t)size;
    return true;
}

static bool publish_file(HANDLE file, const wchar_t *dest)
{
    size_t bytes = wcslen(dest) * sizeof *dest;
    DWORD size = (DWORD)(sizeof(FILE_RENAME_INFO) + bytes);
    FILE_RENAME_INFO *info = calloc(1, size);
    if (!info)
        return false;
    info->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
    info->FileNameLength = (DWORD)bytes;
    memcpy(info->FileName, dest, bytes);
    bool ok = SetFileInformationByHandle(file, FileRenameInfoEx, info, size) != 0;
    free(info);
    return ok;
}

bool platform_write_atomic(const char *path, const void *data, size_t len,
                           const void *suffix, size_t suffix_len, PlatformWriteMode mode)
{
    wchar_t *wide = wide_path(path, 0);
    if (!wide)
        return false;
    wchar_t *dest = _wfullpath(NULL, wide, 0);
    free(wide);
    if (!dest)
        return false;
    size_t n = wcslen(dest);
    wchar_t *tmp = malloc((n + 32) * sizeof *tmp);
    if (!tmp) {
        free(dest);
        return false;
    }
    memcpy(tmp, dest, n * sizeof *tmp);
    HANDLE file = create_unique_file(tmp, n, GENERIC_WRITE | DELETE,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                     FILE_ATTRIBUTE_NORMAL);
    bool ok = file != INVALID_HANDLE_VALUE;
    if (ok) {
        ok = write_bytes(file, data, len) && write_bytes(file, suffix, suffix_len);
        if (ok && mode != PLATFORM_REPLACE_SOURCE)
            ok = publish_file(file, dest);
        if (!CloseHandle(file))
            ok = false;
        if (ok && mode == PLATFORM_REPLACE_SOURCE)
            ok = ReplaceFileW(dest, tmp, NULL, 0, NULL, NULL) != 0;
        if (!ok)
            DeleteFileW(tmp);
    }
    free(tmp);
    free(dest);
    return ok;
}
#endif

const char *platform_last_separator(const char *path)
{
    const char *slash = strrchr(path, '/');
#ifdef _WIN32
    const char *back = strrchr(path, '\\');
    if (back && (!slash || back > slash))
        return back;
#endif
    return slash;
}

bool platform_path_rooted(const char *p)
{
#ifdef _WIN32
    if (*p == '\\' || (((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z')) &&
                       p[1] == ':' && (p[2] == '/' || p[2] == '\\')))
        return true;
#endif
    return *p == '/';
}

#ifdef _WIN32
PlatformFileKind platform_entry_kind(const char *path)
{
    wchar_t *wide = wide_path(path, 0);
    DWORD a = wide ? GetFileAttributesW(wide) : INVALID_FILE_ATTRIBUTES;
    free(wide);
    if (a == INVALID_FILE_ATTRIBUTES)
        return PLATFORM_MISSING;
    if (a & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE))
        return PLATFORM_OTHER;
    return a & FILE_ATTRIBUTE_DIRECTORY ? PLATFORM_DIRECTORY : PLATFORM_FILE;
}

bool platform_remove_entry(const char *path)
{
    wchar_t *wide = wide_path(path, 0);
    if (!wide)
        return false;
    DWORD a = GetFileAttributesW(wide);
    bool ok = false;
    if (a != INVALID_FILE_ATTRIBUTES) {
        if ((a & FILE_ATTRIBUTE_READONLY) && !(a & FILE_ATTRIBUTE_REPARSE_POINT))
            SetFileAttributesW(wide, a & ~FILE_ATTRIBUTE_READONLY);
        ok = a & FILE_ATTRIBUTE_DIRECTORY ? RemoveDirectoryW(wide) : DeleteFileW(wide);
    }
    free(wide);
    return ok;
}

bool platform_make_dir(const char *path)
{
    wchar_t *wide = wide_path(path, 0);
    bool ok = wide && CreateDirectoryW(wide, NULL);
    if (!ok && wide)
        errno = GetLastError() == ERROR_ALREADY_EXISTS ? EEXIST : EACCES;
    free(wide);
    return ok;
}

bool platform_move_dir(const char *from, const char *to)
{
    wchar_t *src = wide_path(from, 0), *dst = wide_path(to, 0);
    bool ok = src && dst && MoveFileW(src, dst);
    free(src);
    free(dst);
    return ok;
}

unsigned long platform_process_id(void)
{
    return GetCurrentProcessId();
}
#else
PlatformFileKind platform_entry_kind(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0)
        return PLATFORM_MISSING;
    if (S_ISDIR(st.st_mode))
        return PLATFORM_DIRECTORY;
    return S_ISREG(st.st_mode) ? PLATFORM_FILE : PLATFORM_OTHER;
}

bool platform_remove_entry(const char *path) { return remove(path) == 0; }
bool platform_make_dir(const char *path) { return mkdir(path, 0755) == 0; }
bool platform_move_dir(const char *from, const char *to) { return rename(from, to) == 0; }
unsigned long platform_process_id(void) { return (unsigned long)getpid(); }
#endif

#ifdef _WIN32
static bool unique_temp_dir(char *out, size_t prefix, size_t capacity)
{
    static LONG seq;
    for (;;) {
        int len = snprintf(out + prefix, capacity - prefix, "bhopc-%lu-%lu",
                           platform_process_id(), (unsigned long)InterlockedIncrement(&seq));
        if (len <= 0 || (size_t)len >= capacity - prefix)
            return false;
        if (platform_make_dir(out))
            return true;
        if (errno != EEXIST)
            return false;
    }
}
#endif

bool platform_build_temp_dir(const char *output, char *out, size_t capacity)
{
#ifdef _WIN32
    if (output) {
        const char *slash = platform_last_separator(output);
        bool drive_relative = !slash && output[0] && output[1] == ':';
        size_t n = slash ? (size_t)(slash + 1 - output) : drive_relative ? 2 : 0;
        if (n + 2 >= capacity)
            return false;
        memcpy(out, output, n);
        if (!slash)
            out[n++] = '.';
        out[n] = 0;
        if (!platform_real_path(out, out, capacity))
            return false;
        n = strlen(out);
        if (n + 2 >= capacity)
            return false;
        if (out[n - 1] != '/')
            out[n++] = '/';
        out[n++] = '.';
        return unique_temp_dir(out, n, capacity);
    }
#else
    (void)output;
#endif
    return platform_temp_dir(out, capacity);
}

bool platform_temp_dir(char *out, size_t capacity)
{
#ifdef _WIN32
    wchar_t root[32768];
    DWORD n = GetTempPathW(sizeof root / sizeof *root, root);
    if (!n || n >= sizeof root / sizeof *root)
        return false;
    int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, root, -1, NULL, 0, NULL, NULL);
    if (bytes <= 0 || (size_t)bytes >= capacity ||
        !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, root, -1, out, bytes, NULL, NULL))
        return false;
    return unique_temp_dir(out, bytes - 1, capacity);
#else
    const char *tmp = getenv("TMPDIR");
    int n = snprintf(out, capacity, "%s/bhopc-XXXXXX", tmp && *tmp ? tmp : "/tmp");
    return n > 0 && (size_t)n < capacity && mkdtemp(out) != NULL;
#endif
}

bool platform_unlink_file(const char *path)
{
#ifdef _WIN32
    wchar_t *wide = wide_path(path, 0);
    bool ok = wide && DeleteFileW(wide);
    free(wide);
    return ok;
#else
    return unlink(path) == 0;
#endif
}
