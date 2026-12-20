/* The C side of std/fs (spec 13.4): the system calls whose flags, struct
 * layouts and errno differ between Linux and macOS, behind functions that
 * take portable arguments. Each returns what it makes (a descriptor, a
 * count) or 0, and -errno on failure, so that std/fs never reads the
 * thread-local errno; each retries a call that EINTR interrupted, except
 * close, which Linux completes also when interrupted. A descriptor is
 * opened close-on-exec, so a child that std/os starts inherits none. */
#ifndef _WIN32
#define _GNU_SOURCE                 /* O_PATH */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#include <winioctl.h>
#include <stddef.h>
#include <string.h>
#pragma comment(lib, "ntdll.lib")
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <limits.h>
#include <share.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/stat.h>
#endif

/* The `how` bits of bhop_std_fs_open, as std/fs declares them. */
enum {
    BHOP_OPEN_READ = 1,
    BHOP_OPEN_WRITE = 2,
    BHOP_OPEN_APPEND = 4,
    BHOP_OPEN_CREATE = 8,
    BHOP_OPEN_CREATE_NEW = 16,
    BHOP_OPEN_TRUNCATE = 32,
    BHOP_OPEN_DIRECTORY = 64,
    BHOP_OPEN_NOFOLLOW = 128,
    BHOP_OPEN_SEARCH = 256,          /* only searched: O_PATH where there is one */
};

/* The kinds bhop_std_fs_readdir and std/fs's FileKind agree on. */
enum { BHOP_KIND_FILE = 1, BHOP_KIND_DIR = 2, BHOP_KIND_SYMLINK = 3, BHOP_KIND_OTHER = 4 };

/* What std/fs's `Stat` holds, field for field. */
struct bhop_std_fs_stat {
    uint64_t size;
    int64_t mtime_ns;
    uint32_t mode;
    uint32_t pad;
};

/* The errno values std/fs tests for, by their position here. */
#ifdef _WIN32
#define BHOP_FS_SHIM_WEAK
#else
#define BHOP_FS_SHIM_WEAK __attribute__((weak))
#endif

BHOP_FS_SHIM_WEAK int bhop_std_fs_errno(int which)
{
    switch (which) {
    case 0: return ENOENT;
    case 1: return EEXIST;
    case 2: return ELOOP;
    case 3: return ENOTDIR;
    case 4: return EMLINK;
    case 5: return EINVAL;
    case 6: return ENAMETOOLONG;
    default: return EINVAL;
    }
}

#ifndef _WIN32
/* -1 is the current directory, AT_FDCWD. */
static int at_of(int at) { return at == -1 ? AT_FDCWD : at; }

BHOP_FS_SHIM_WEAK int bhop_std_fs_open(int at, const char *path, int how)
{
    int flags = O_CLOEXEC;
    if (how & BHOP_OPEN_SEARCH) {
#if defined(O_PATH)
        flags |= O_PATH;
#elif defined(O_SEARCH)
        flags |= O_SEARCH;
#else
        flags |= O_RDONLY;
#endif
    } else if (how & (BHOP_OPEN_WRITE | BHOP_OPEN_APPEND)) {
        flags |= (how & BHOP_OPEN_READ) ? O_RDWR : O_WRONLY;
    } else {
        flags |= O_RDONLY;
    }
    if (how & BHOP_OPEN_APPEND)
        flags |= O_APPEND;
    if (how & BHOP_OPEN_CREATE_NEW) {
        flags |= O_CREAT | O_EXCL;
    } else {
        if (how & BHOP_OPEN_CREATE)
            flags |= O_CREAT;
        if (how & BHOP_OPEN_TRUNCATE)
            flags |= O_TRUNC;
    }
    if (how & BHOP_OPEN_DIRECTORY)
        flags |= O_DIRECTORY;
    if (how & BHOP_OPEN_NOFOLLOW)
        flags |= O_NOFOLLOW;
    for (;;) {
        int fd = openat(at_of(at), path, flags, 0666);
        if (fd >= 0)
            return fd;
        if (errno != EINTR)
            return -errno;
    }
}

BHOP_FS_SHIM_WEAK int bhop_std_fs_close(int fd)
{
    if (close(fd) != 0 && errno != EINTR)
        return -errno;
    return 0;
}

BHOP_FS_SHIM_WEAK ssize_t bhop_std_fs_read(int fd, uint8_t *p, size_t n)
{
    for (;;) {
        ssize_t r = read(fd, p, n);
        if (r >= 0)
            return r;
        if (errno != EINTR)
            return -errno;
    }
}

/* One writev of a prefix of `head`, then `data` repeated `splat` times
 * (std/io's Sink.drain). */
BHOP_FS_SHIM_WEAK ssize_t bhop_std_fs_writev(int fd, const uint8_t *head, size_t hn,
                          const uint8_t *data, size_t dn, size_t splat)
{
    struct iovec iov[16];
    int k = 0;
    if (hn > 0) {
        iov[k].iov_base = (void *)head;
        iov[k].iov_len = hn;
        k++;
    }
    if (dn > 0) {
        while (splat > 0 && k < 16) {
            iov[k].iov_base = (void *)data;
            iov[k].iov_len = dn;
            k++;
            splat--;
        }
    }
    if (k == 0)
        return 0;
    for (;;) {
        ssize_t r = k == 1 ? write(fd, iov[0].iov_base, iov[0].iov_len) : writev(fd, iov, k);
        if (r >= 0)
            return r;
        if (errno != EINTR)
            return -errno;
    }
}

BHOP_FS_SHIM_WEAK int bhop_std_fs_ftruncate(int fd, int64_t n)
{
    while (ftruncate(fd, (off_t)n) != 0) {
        if (errno != EINTR)
            return -errno;
    }
    return 0;
}

/* fsync, or on macOS F_FULLFSYNC, which reaches the device (std.md 6). */
BHOP_FS_SHIM_WEAK int bhop_std_fs_sync(int fd)
{
    for (;;) {
#ifdef F_FULLFSYNC
        int r = fcntl(fd, F_FULLFSYNC);
#else
        int r = fsync(fd);
#endif
        if (r == 0)
            return 0;
        if (errno != EINTR)
            return -errno;
    }
}

static int fill_stat(struct bhop_std_fs_stat *out, const struct stat *s)
{
    /* Widen before multiplying: at the negative limit the seconds alone
     * are outside i64, but adding the fractional part can bring it back. */
#ifdef __APPLE__
    __int128 ns = (__int128)s->st_mtimespec.tv_sec * 1000000000 + s->st_mtimespec.tv_nsec;
#else
    __int128 ns = (__int128)s->st_mtim.tv_sec * 1000000000 + s->st_mtim.tv_nsec;
#endif
    if (ns < INT64_MIN || ns > INT64_MAX)
        return -EOVERFLOW;
    out->size = (uint64_t)s->st_size;
    out->mode = (uint32_t)s->st_mode;
    out->pad = 0;
    out->mtime_ns = (int64_t)ns;
    return 0;
}

/* The metadata of `path` in the directory `at`, following a symbolic link
 * as the last component only when `follow` is set. */
BHOP_FS_SHIM_WEAK int bhop_std_fs_stat(int at, const char *path, int follow, struct bhop_std_fs_stat *out)
{
    struct stat s;
    if (fstatat(at_of(at), path, &s, follow ? 0 : AT_SYMLINK_NOFOLLOW) != 0)
        return -errno;
    return fill_stat(out, &s);
}

BHOP_FS_SHIM_WEAK int bhop_std_fs_fstat(int fd, struct bhop_std_fs_stat *out)
{
    struct stat s;
    if (fstat(fd, &s) != 0)
        return -errno;
    return fill_stat(out, &s);
}

BHOP_FS_SHIM_WEAK int bhop_std_fs_mkdir(int at, const char *path, unsigned mode)
{
    return mkdirat(at_of(at), path, (mode_t)mode) == 0 ? 0 : -errno;
}

BHOP_FS_SHIM_WEAK int bhop_std_fs_unlink(int at, const char *path, int dir)
{
    return unlinkat(at_of(at), path, dir ? AT_REMOVEDIR : 0) == 0 ? 0 : -errno;
}

/* POSIX remove(3): a file, a symbolic link or an empty directory. */
BHOP_FS_SHIM_WEAK int bhop_std_fs_remove(const char *path)
{
    return remove(path) == 0 ? 0 : -errno;
}

BHOP_FS_SHIM_WEAK int bhop_std_fs_rename(int at1, const char *from, int at2, const char *to)
{
    return renameat(at_of(at1), from, at_of(at2), to) == 0 ? 0 : -errno;
}

/* The canonical path of `path` into `buf`, without a NUL: its length. */
BHOP_FS_SHIM_WEAK ssize_t bhop_std_fs_realpath(const char *path, uint8_t *buf, size_t n)
{
    char *r = realpath(path, NULL);
    if (r == NULL)
        return -errno;
    size_t len = strlen(r);
    if (len > n) {
        free(r);
        return -ENAMETOOLONG;
    }
    memcpy(buf, r, len);
    free(r);
    return (ssize_t)len;
}

/* The target of the symbolic link `path` in `at` into `buf`: its length,
 * n when it may not fit, or -errno (-EINVAL when it is no link). */
BHOP_FS_SHIM_WEAK ssize_t bhop_std_fs_readlink(int at, const char *path, uint8_t *buf, size_t n)
{
    ssize_t r = readlinkat(at_of(at), path, (char *)buf, n);
    return r < 0 ? -errno : r;
}

/* The path of the file open as `fd` into `buf`, without a NUL: its
 * length. */
BHOP_FS_SHIM_WEAK ssize_t bhop_std_fs_fd_path(int fd, uint8_t *buf, size_t n)
{
#ifdef F_GETPATH
    char tmp[PATH_MAX];
    if (fcntl(fd, F_GETPATH, tmp) == -1)
        return -errno;
    size_t len = strlen(tmp);
    if (len > n)
        return -ENAMETOOLONG;
    memcpy(buf, tmp, len);
    return (ssize_t)len;
#else
    char link[64];
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    ssize_t r = readlink(link, (char *)buf, n);
    if (r < 0)
        return -errno;
    if ((size_t)r >= n)
        return -ENAMETOOLONG;
    return r;
#endif
}

/* The stream of the open directory `fd`, which it then owns; NULL with
 * *err set, after closing fd, on failure. */
BHOP_FS_SHIM_WEAK DIR *bhop_std_fs_opendir(int fd, int *err)
{
    DIR *d = fdopendir(fd);
    if (d == NULL) {
        *err = errno;
        close(fd);
    }
    return d;
}

BHOP_FS_SHIM_WEAK void bhop_std_fs_closedir(DIR *d) { closedir(d); }

BHOP_FS_SHIM_WEAK int bhop_std_fs_dirfd(DIR *d) { return dirfd(d); }

/* The next entry other than `.` and `..`: its name (valid until the next
 * call) and length, and its kind, the entry itself, read with fstatat when
 * the file system gives no d_type. 0 at the end. */
BHOP_FS_SHIM_WEAK int bhop_std_fs_readdir(DIR *d, const uint8_t **name, size_t *len)
{
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (e == NULL)
            return errno != 0 ? -errno : 0;
        const char *n = e->d_name;
        if (n[0] == '.' && (n[1] == 0 || (n[1] == '.' && n[2] == 0)))
            continue;
        *name = (const uint8_t *)n;
        *len = strlen(n);
        switch (e->d_type) {
        case DT_REG: return BHOP_KIND_FILE;
        case DT_DIR: return BHOP_KIND_DIR;
        case DT_LNK: return BHOP_KIND_SYMLINK;
        case DT_UNKNOWN: break;
        default: return BHOP_KIND_OTHER;
        }
        struct stat s;
        if (fstatat(dirfd(d), n, &s, AT_SYMLINK_NOFOLLOW) != 0)
            return -errno;
        if (S_ISREG(s.st_mode)) return BHOP_KIND_FILE;
        if (S_ISDIR(s.st_mode)) return BHOP_KIND_DIR;
        if (S_ISLNK(s.st_mode)) return BHOP_KIND_SYMLINK;
        return BHOP_KIND_OTHER;
    }
}

BHOP_FS_SHIM_WEAK int bhop_std_fs_mmap_ro(int fd, size_t len, const uint8_t **out_ptr)
{
    if (len == 0) {
        *out_ptr = NULL;
        return 0;
    }
    void *p = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED)
        return -errno;
    *out_ptr = (const uint8_t *)p;
    return 0;
}

BHOP_FS_SHIM_WEAK int bhop_std_fs_munmap(const uint8_t *ptr, size_t len)
{
    if (!ptr || len == 0)
        return 0;
    return munmap((void *)ptr, len) == 0 ? 0 : -errno;
}
#else

static int wide_path(const char *path, wchar_t **out)
{
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (!n)
        return -EILSEQ;
    wchar_t *wide = malloc((size_t)n * sizeof *wide);
    if (!wide)
        return -ENOMEM;
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, n)) {
        free(wide);
        return -EILSEQ;
    }
    *out = wide;
    return 0;
}

static int fs_error(DWORD error)
{
    switch (error) {
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: return -ENOENT;
    case ERROR_FILE_EXISTS: case ERROR_ALREADY_EXISTS: return -EEXIST;
    case ERROR_DIRECTORY: return -ENOTDIR;
    case ERROR_DIR_NOT_EMPTY: return -ENOTEMPTY;
    case ERROR_ACCESS_DENIED: case ERROR_SHARING_VIOLATION: return -EACCES;
    case ERROR_INVALID_HANDLE: return -EBADF;
    case ERROR_DISK_FULL: return -ENOSPC;
    case ERROR_NOT_ENOUGH_MEMORY: case ERROR_OUTOFMEMORY: return -ENOMEM;
    case ERROR_INVALID_PARAMETER: return -EINVAL;
    case ERROR_FILENAME_EXCED_RANGE: return -ENAMETOOLONG;
    default: return -EIO;
    }
}

#define FS_SHARING (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)

/* at is an already-open directory. Only the BunnyHopper resolver may interpret
 * separators and parent components. NT treats a colon as a stream selector. */
static int component(const wchar_t *path)
{
    size_t n = wcslen(path);
    if (!n || !wcscmp(path, L"..") || wcspbrk(path, L"/\\:"))
        return -EACCES;
    return n > USHRT_MAX / sizeof(wchar_t) ? -ENAMETOOLONG : 0;
}

static int open_at(int at, const char *path, DWORD access, DWORD disposition,
                   DWORD options, DWORD attrs, HANDLE *out)
{
    wchar_t *wide;
    int r = wide_path(path, &wide);
    if (r)
        return r;
    if (at == -1) {
        DWORD flags = FILE_FLAG_BACKUP_SEMANTICS | attrs;
        if (options & FILE_OPEN_REPARSE_POINT)
            flags |= FILE_FLAG_OPEN_REPARSE_POINT;
        *out = CreateFileW(wide, access, FS_SHARING, NULL, OPEN_EXISTING, flags, NULL);
        if (*out == INVALID_HANDLE_VALUE)
            r = fs_error(GetLastError());
    } else if (!(r = component(wide))) {
        HANDLE root = (HANDLE)_get_osfhandle(at);
        int self = !wcscmp(wide, L".");
        if (self && (disposition != FILE_OPEN || (access & DELETE)))
            r = -EACCES;
        else {
            /* An empty NT name reopens the root itself with a new file position. */
            if (self)
                wide[0] = 0;
            USHORT len = (USHORT)(wcslen(wide) * sizeof *wide);
            UNICODE_STRING name = { len, len, wide };
            OBJECT_ATTRIBUTES obj = { .Length = sizeof obj, .RootDirectory = root,
                                      .ObjectName = &name, .Attributes = OBJ_CASE_INSENSITIVE };
            IO_STATUS_BLOCK io;
            NTSTATUS status = NtCreateFile(out, access | SYNCHRONIZE, &obj, &io, NULL,
                attrs, FS_SHARING, disposition,
                options | FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
            if (status < 0)
                r = fs_error(RtlNtStatusToDosError(status));
        }
    }
    free(wide);
    return r;
}

static int open_resolved(int at, const char *path, int how)
{
    DWORD access = FILE_READ_ATTRIBUTES;
    if (how & BHOP_OPEN_DIRECTORY)
        access |= FILE_TRAVERSE | (how & BHOP_OPEN_READ ? FILE_LIST_DIRECTORY : 0);
    else {
        if (how & BHOP_OPEN_READ) access |= GENERIC_READ;
        if (how & (BHOP_OPEN_WRITE | BHOP_OPEN_APPEND)) access |= GENERIC_WRITE;
    }
    DWORD disp = how & BHOP_OPEN_CREATE_NEW ? FILE_CREATE :
                 how & BHOP_OPEN_CREATE ? FILE_OPEN_IF : FILE_OPEN;
    HANDLE h;
    int r = open_at(at, path, access, disp,
                    how & BHOP_OPEN_NOFOLLOW ? FILE_OPEN_REPARSE_POINT : 0, 0, &h);
    if (r)
        return r;
    FILE_ATTRIBUTE_TAG_INFO tag;
    if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof tag))
        r = fs_error(GetLastError());
    else if ((how & BHOP_OPEN_NOFOLLOW) && (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
        r = -ELOOP;
    else if ((how & BHOP_OPEN_DIRECTORY) && !(tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        r = -ENOTDIR;
    else if (!(how & (BHOP_OPEN_DIRECTORY | BHOP_OPEN_SEARCH)) &&
             (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        r = -EISDIR;
    else if ((how & BHOP_OPEN_TRUNCATE) && !SetEndOfFile(h))
        r = fs_error(GetLastError());
    if (!r) {
        int fd = _open_osfhandle((intptr_t)h, _O_BINARY | _O_NOINHERIT |
                                 (how & BHOP_OPEN_APPEND ? _O_APPEND : 0));
        if (fd >= 0)
            return fd;
        r = -errno;
    }
    CloseHandle(h);
    return r;
}

BHOP_FS_SHIM_WEAK int bhop_std_fs_open(int at, const char *path, int how)
{
    if (at != -1 || (how & (BHOP_OPEN_DIRECTORY | BHOP_OPEN_NOFOLLOW | BHOP_OPEN_SEARCH)))
        return open_resolved(at, path, how);
    int flags = _O_BINARY | _O_NOINHERIT;
    if (how & (BHOP_OPEN_WRITE | BHOP_OPEN_APPEND))
        flags |= (how & BHOP_OPEN_READ) ? _O_RDWR : _O_WRONLY;
    if (how & BHOP_OPEN_APPEND)
        flags |= _O_APPEND;
    if (how & BHOP_OPEN_CREATE_NEW)
        flags |= _O_CREAT | _O_EXCL;
    else if (how & BHOP_OPEN_CREATE)
        flags |= _O_CREAT;
    if (how & BHOP_OPEN_TRUNCATE)
        flags |= _O_TRUNC;
    wchar_t *wide;
    int err = wide_path(path, &wide);
    if (err)
        return err;
    int fd;
    err = _wsopen_s(&fd, wide, flags, _SH_DENYNO, _S_IREAD | _S_IWRITE);
    if (err == EACCES) {
        DWORD attrs = GetFileAttributesW(wide);
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY))
            err = EISDIR;
    }
    free(wide);
    return err ? -err : fd;
}

BHOP_FS_SHIM_WEAK int bhop_std_fs_close(int fd)
{
    return _close(fd) == 0 ? 0 : -errno;
}

intptr_t bhop_std_fs_read(int fd, uint8_t *p, size_t n)
{
    int bytes = _read(fd, p, n > INT_MAX ? INT_MAX : (unsigned)n);
    return bytes < 0 ? -errno : bytes;
}

static int disk_stat(HANDLE h, struct bhop_std_fs_stat *out)
{
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(h, &info))
        return fs_error(GetLastError());
    DWORD attrs = info.dwFileAttributes;
    unsigned mode = attrs & FILE_ATTRIBUTE_DIRECTORY ? _S_IFDIR : _S_IFREG;
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
        FILE_ATTRIBUTE_TAG_INFO tag;
        if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof tag))
            return fs_error(GetLastError());
        if (IsReparseTagNameSurrogate(tag.ReparseTag))
            mode = 0120000;
    }
    FILETIME ft = info.ftLastWriteTime;
    uint64_t ticks = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    __int128 ns = ((__int128)ticks - INT64_C(116444736000000000)) * 100;
    if (ns < INT64_MIN || ns > INT64_MAX)
        return -EOVERFLOW;
    uint64_t size = ((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow;
    *out = (struct bhop_std_fs_stat){ size, (int64_t)ns, mode, 0 };
    return 0;
}

BHOP_FS_SHIM_WEAK int bhop_std_fs_fstat(int fd, struct bhop_std_fs_stat *out)
{
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (GetFileType(h) == FILE_TYPE_DISK)
        return disk_stat(h, out);
    struct _stat64 st;
    if (_fstat64(fd, &st) != 0)
        return -errno;
    *out = (struct bhop_std_fs_stat){ (uint64_t)st.st_size, 0, st.st_mode, 0 };
    return 0;
}

BHOP_FS_SHIM_WEAK int bhop_std_fs_stat(int at, const char *path, int follow, struct bhop_std_fs_stat *out)
{
    HANDLE h;
    int r = open_at(at, path, FILE_READ_ATTRIBUTES, FILE_OPEN,
                    follow ? 0 : FILE_OPEN_REPARSE_POINT, 0, &h);
    if (r)
        return r;
    r = disk_stat(h, out);
    CloseHandle(h);
    return r;
}

BHOP_FS_SHIM_WEAK int bhop_std_fs_mkdir(int at, const char *path, unsigned mode)
{
    (void)mode;
    if (at != -1) {
        HANDLE h;
        int r = open_at(at, path, FILE_READ_ATTRIBUTES, FILE_CREATE, FILE_DIRECTORY_FILE, 0, &h);
        if (!r)
            CloseHandle(h);
        return r;
    }
    wchar_t *wide;
    int r = wide_path(path, &wide);
    if (r)
        return r;
    r = CreateDirectoryW(wide, NULL) ? 0 : fs_error(GetLastError());
    free(wide);
    return r;
}

/* Read the substitute name from the open reparse point. Only relative
 * symbolic links can be resolved within a Dir; junctions are absolute. */
intptr_t bhop_std_fs_readlink(int at, const char *path, uint8_t *buf, size_t n)
{
    HANDLE h;
    int r = open_at(at, path, FILE_READ_ATTRIBUTES, FILE_OPEN, FILE_OPEN_REPARSE_POINT, 0, &h);
    if (r)
        return r;
    struct FsLink {
        ULONG tag;
        USHORT length, reserved;
        USHORT sub_off, sub_len, print_off, print_len;
        ULONG flags;
        wchar_t names[MAXIMUM_REPARSE_DATA_BUFFER_SIZE / sizeof(wchar_t)];
    } link;
    DWORD got;
    if (!DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, NULL, 0, &link,
                         MAXIMUM_REPARSE_DATA_BUFFER_SIZE, &got, NULL)) {
        DWORD err = GetLastError();
        CloseHandle(h);
        return err == ERROR_NOT_A_REPARSE_POINT ? -EINVAL : fs_error(err);
    }
    CloseHandle(h);
    if (got < offsetof(struct FsLink, sub_off))
        return -EIO;
    if (link.tag != IO_REPARSE_TAG_SYMLINK)
        return -EACCES;
    size_t base = offsetof(struct FsLink, names);
    if (got < base)
        return -EIO;
    if (!(link.flags & 1))
        return -EACCES;
    if ((link.sub_off | link.sub_len) & 1 || base + link.sub_off + link.sub_len > got)
        return -EIO;
    wchar_t *target = link.names + link.sub_off / sizeof(wchar_t);
    int chars = link.sub_len / sizeof(wchar_t);
    for (int i = 0; i < chars; ++i) {
        if (target[i] == L'\\')
            target[i] = L'/';
        if (!target[i])
            return -EINVAL;
    }
    int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, target, chars, NULL, 0, NULL, NULL);
    if (!bytes)
        return -EILSEQ;
    char *dst = (size_t)bytes > n ? malloc(bytes) : (char *)buf;
    if (!dst)
        return -ENOMEM;
    int converted = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, target, chars,
                                        dst, bytes, NULL, NULL);
    if (dst != (char *)buf) {
        if (converted)
            memcpy(buf, dst, n);
        free(dst);
    }
    return converted ? (intptr_t)((size_t)bytes > n ? n : (size_t)bytes) : -EILSEQ;
}

BHOP_FS_SHIM_WEAK int bhop_std_fs_unlink(int at, const char *path, int dir)
{
    HANDLE h;
    int r = open_at(at, path, DELETE | FILE_READ_ATTRIBUTES, FILE_OPEN, FILE_OPEN_REPARSE_POINT, 0, &h);
    if (r)
        return r;
    struct bhop_std_fs_stat st;
    r = disk_stat(h, &st);
    if (!r && ((st.mode & _S_IFMT) == _S_IFDIR) != !!dir)
        r = dir ? -ENOTDIR : -EISDIR;
    FILE_DISPOSITION_INFO del = { TRUE };
    if (!r && !SetFileInformationByHandle(h, FileDispositionInfo, &del, sizeof del))
        r = fs_error(GetLastError());
    CloseHandle(h);
    return r;
}

typedef struct {
    int fd;
    size_t next;
    BOOL started;
    FILE_ID_BOTH_DIR_INFO entries[128];
    uint8_t name[4 * 255];
} WinDir;

WinDir *bhop_std_fs_opendir(int fd, int *err)
{
    WinDir *d = calloc(1, sizeof *d);
    if (d)
        d->fd = fd;
    else {
        *err = ENOMEM;
        _close(fd);
    }
    return d;
}

int bhop_std_fs_dirfd(WinDir *d) { return d->fd; }

void bhop_std_fs_closedir(WinDir *d)
{
    _close(d->fd);
    free(d);
}

int bhop_std_fs_readdir(WinDir *d, const uint8_t **name, size_t *len)
{
    for (;;) {
        if (!d->next) {
            FILE_INFO_BY_HANDLE_CLASS cls = d->started ? FileIdBothDirectoryInfo :
                                                         FileIdBothDirectoryRestartInfo;
            if (!GetFileInformationByHandleEx((HANDLE)_get_osfhandle(d->fd), cls,
                                              d->entries, sizeof d->entries)) {
                DWORD err = GetLastError();
                return err == ERROR_NO_MORE_FILES || err == ERROR_FILE_NOT_FOUND ? 0 : fs_error(err);
            }
            d->started = TRUE;
        }
        FILE_ID_BOTH_DIR_INFO *e = (void *)((char *)d->entries + d->next);
        d->next = e->NextEntryOffset ? d->next + e->NextEntryOffset : 0;
        int chars = (int)(e->FileNameLength / sizeof(wchar_t));
        if ((chars == 1 || chars == 2) && e->FileName[0] == L'.' &&
            (chars == 1 || e->FileName[1] == L'.'))
            continue;
        int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, e->FileName, chars,
                                        (char *)d->name, sizeof d->name - 1, NULL, NULL);
        if (!bytes)
            return -EILSEQ;
        *len = bytes;
        *name = d->name;
        if (e->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            struct bhop_std_fs_stat st;
            d->name[bytes] = 0;
            int r = bhop_std_fs_stat(d->fd, (char *)d->name, 0, &st);
            if (r)
                return r;
            if ((st.mode & _S_IFMT) == 0120000)
                return BHOP_KIND_SYMLINK;
        }
        return e->FileAttributes & FILE_ATTRIBUTE_DIRECTORY ? BHOP_KIND_DIR : BHOP_KIND_FILE;
    }
}

BHOP_FS_SHIM_WEAK int bhop_std_fs_remove(const char *path)
{
    wchar_t *wide;
    int r = wide_path(path, &wide);
    if (r)
        return r;
    DWORD attrs = GetFileAttributesW(wide);
    if (attrs == INVALID_FILE_ATTRIBUTES)
        r = fs_error(GetLastError());
    else if (!(attrs & FILE_ATTRIBUTE_DIRECTORY ? RemoveDirectoryW(wide) : DeleteFileW(wide)))
        r = fs_error(GetLastError());
    free(wide);
    return r;
}

BHOP_FS_SHIM_WEAK int bhop_std_fs_rename(int at1, const char *from, int at2, const char *to)
{
    if (at1 != -1 || at2 != -1) {
        if (at1 == -1 || at2 == -1)
            return -EINVAL;
        wchar_t *name;
        int r = wide_path(to, &name);
        if (r)
            return r;
        r = component(name);
        if (!r && !wcscmp(name, L"."))
            r = -EACCES;
        HANDLE h;
        if (!r)
            r = open_at(at1, from, DELETE, FILE_OPEN, FILE_OPEN_REPARSE_POINT, 0, &h);
        if (!r) {
            DWORD bytes = (DWORD)(wcslen(name) * sizeof *name);
            DWORD size = sizeof(FILE_RENAME_INFO) + bytes;
            FILE_RENAME_INFO *info = calloc(1, size);
            if (!info)
                r = -ENOMEM;
            else {
                info->ReplaceIfExists = TRUE;
                info->RootDirectory = (HANDLE)_get_osfhandle(at2);
                info->FileNameLength = bytes;
                memcpy(info->FileName, name, bytes);
                if (!SetFileInformationByHandle(h, FileRenameInfo, info, size))
                    r = fs_error(GetLastError());
                free(info);
            }
            CloseHandle(h);
        }
        free(name);
        return r;
    }
    wchar_t *src, *dst;
    int r = wide_path(from, &src);
    if (r)
        return r;
    r = wide_path(to, &dst);
    if (!r) {
        r = MoveFileExW(src, dst, MOVEFILE_REPLACE_EXISTING) ? 0 : fs_error(GetLastError());
        free(dst);
    }
    free(src);
    return r;
}

static intptr_t handle_path(HANDLE h, uint8_t *buf, size_t n)
{
    DWORD cap = GetFinalPathNameByHandleW(h, NULL, 0, 0);
    if (!cap)
        return fs_error(GetLastError());
    wchar_t *wide = malloc((size_t)cap * sizeof *wide);
    if (!wide)
        return -ENOMEM;
    DWORD len = GetFinalPathNameByHandleW(h, wide, cap, 0);
    int r;
    if (!len)
        r = fs_error(GetLastError());
    else if (len >= cap)
        r = -ENAMETOOLONG;
    else {
        /* Preserve the extended-length prefix for a round trip through CreateFileW. */
        int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, len, NULL, 0, NULL, NULL);
        if (!bytes)
            r = -EILSEQ;
        else if ((size_t)bytes > n)
            r = -ENAMETOOLONG;
        else
            r = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, len, (char *)buf,
                                    bytes, NULL, NULL) ? bytes : -EILSEQ;
    }
    free(wide);
    return r;
}

intptr_t bhop_std_fs_fd_path(int fd, uint8_t *buf, size_t n)
{
    return handle_path((HANDLE)_get_osfhandle(fd), buf, n);
}

intptr_t bhop_std_fs_realpath(const char *path, uint8_t *buf, size_t n)
{
    HANDLE h;
    int r = open_at(-1, path, FILE_READ_ATTRIBUTES, FILE_OPEN, 0, 0, &h);
    if (r)
        return r;
    intptr_t len = handle_path(h, buf, n);
    CloseHandle(h);
    return len;
}

/* Sink.drain accepts a partial prefix. A single binary CRT write preserves
 * descriptor append semantics and reports exactly how many bytes advanced. */
intptr_t bhop_std_fs_writev(int fd, const uint8_t *head, size_t hn,
                           const uint8_t *data, size_t dn, size_t splat)
{
    size_t n = hn ? hn : splat ? dn : 0;
    if (!n)
        return 0;
    int written = _write(fd, hn ? head : data, n > INT_MAX ? INT_MAX : (unsigned)n);
    return written < 0 ? -errno : written;
}

BHOP_FS_SHIM_WEAK int bhop_std_fs_ftruncate(int fd, int64_t n)
{
    FILE_END_OF_FILE_INFO eof = { .EndOfFile.QuadPart = n };
    return SetFileInformationByHandle((HANDLE)_get_osfhandle(fd), FileEndOfFileInfo,
                                      &eof, sizeof eof) ? 0 : fs_error(GetLastError());
}

BHOP_FS_SHIM_WEAK int bhop_std_fs_sync(int fd)
{
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (FlushFileBuffers(h))
        return 0;
    DWORD error = GetLastError();
    if (error != ERROR_ACCESS_DENIED)
        return fs_error(error);
    /* FlushFileBuffers needs write access even for a read-only File. */
    HANDLE w = ReOpenFile(h, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0);
    if (w == INVALID_HANDLE_VALUE)
        return fs_error(GetLastError());
    int r = FlushFileBuffers(w) ? 0 : fs_error(GetLastError());
    CloseHandle(w);
    return r;
}

BHOP_FS_SHIM_WEAK int bhop_std_fs_mmap_ro(int fd, size_t len, const uint8_t **out_ptr)
{
    *out_ptr = NULL;
    if (!len)
        return 0;
    HANDLE map = CreateFileMappingW((HANDLE)_get_osfhandle(fd), NULL, PAGE_READONLY, 0, 0, NULL);
    if (!map)
        return fs_error(GetLastError());
    const uint8_t *view = MapViewOfFile(map, FILE_MAP_READ, 0, 0, len);
    int r = view ? 0 : fs_error(GetLastError());
    CloseHandle(map);  /* The view keeps its own reference. */
    *out_ptr = view;
    return r;
}

BHOP_FS_SHIM_WEAK int bhop_std_fs_munmap(const uint8_t *ptr, size_t len)
{
    return !ptr || !len || UnmapViewOfFile(ptr) ? 0 : fs_error(GetLastError());
}
#endif
