/* Host facilities shared by the compiler driver and module loader. */
#ifndef BHOPC_PLATFORM_H
#define BHOPC_PLATFORM_H
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>

#ifdef _WIN32
typedef struct PlatformDir PlatformDir;
int platform_windows_run_logged(char *const argv[], const char *path, const char *cwd);
wchar_t *platform_windows_wide_path(const char *path);
FILE *platform_windows_temp_file(void);
bool platform_windows_env_path(const wchar_t *name, char *out, size_t capacity);
/* UTF-8 cache root under XDG_CACHE_HOME or LOCALAPPDATA. */
bool platform_windows_cache_dir(char *out, size_t capacity);
#else
#include <dirent.h>
typedef DIR PlatformDir;
#endif

/* Entry names remain valid until the next read or close on this directory.
 * Windows paths and names use UTF-8. A NULL read ends the iteration. */
PlatformDir *platform_dir_open(const char *path);
const char *platform_dir_read(PlatformDir *dir);
void platform_dir_close(PlatformDir *dir);

typedef enum PlatformFileKind {
    PLATFORM_MISSING, PLATFORM_FILE, PLATFORM_DIRECTORY, PLATFORM_OTHER
} PlatformFileKind;

PlatformFileKind platform_file_kind(const char *path);
PlatformFileKind platform_entry_kind(const char *path); /* Never follow links. */
bool platform_unlink_file(const char *path);
bool platform_remove_entry(const char *path);
bool platform_make_dir(const char *path); /* Exclusive, single directory. */
bool platform_move_dir(const char *from, const char *to);
unsigned long platform_process_id(void);
bool platform_path_rooted(const char *path);
const char *platform_last_separator(const char *path);
/* Run argv without a shell. Optionally capture stdout (including a trailing
 * NUL); fail for oversized output. Return the exit status or -1 on error. */
int platform_run_wait(char *const argv[], char *out, size_t capacity);
/* Like platform_run_wait, but captures stderr into `out` and discards stdout. */
int platform_run_capture_stderr(char *const argv[], char *out, size_t capacity);
FILE *platform_open_read(const char *path);
FILE *platform_open_write(const char *path);
/* Finish closes the stream and returns its malloc-owned, NUL-terminated bytes. */
FILE *platform_capture_open(char **text, size_t *len);
bool platform_capture_finish(FILE *stream, char **text, size_t *len);
/* On Windows the linker writes ../<basename> from a private directory beside -o. */
bool platform_build_temp_dir(const char *output, char *out, size_t capacity);
bool platform_temp_dir(char *out, size_t capacity);
bool platform_make_dirs(const char *path);
bool platform_writable_dir(const char *path);
typedef enum PlatformWriteMode {
    PLATFORM_WRITE_DATA, PLATFORM_WRITE_EXECUTABLE, PLATFORM_REPLACE_SOURCE
} PlatformWriteMode;
/* Publish both byte ranges together by replacing a file in its own directory. */
bool platform_write_atomic(const char *path, const void *data, size_t len,
                           const void *suffix, size_t suffix_len, PlatformWriteMode mode);
/* Open in binary mode and measure the same regular file. */
FILE *platform_open_regular(const char *path, uint64_t *size);
/* Caller frees the canonical UTF-8 path. */
char *platform_real_path_alloc(const char *path);
bool platform_real_path(const char *path, char *out, size_t capacity);

/* Absolute, canonical path of the running compiler; false if unavailable
 * or the caller's buffer is too small. Does not depend on argv[0] or cwd. */
bool platform_executable_path(char *path, size_t capacity);
#endif
