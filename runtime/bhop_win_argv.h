#ifndef BHOP_WIN_ARGV_H
#define BHOP_WIN_ARGV_H

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

/* Encode each UTF-8 argument according to the Windows CRT argv rules.
 * Backslashes are doubled before a quote or the closing delimiter. */
static wchar_t *win_command_line(char *const argv[])
{
    size_t cap = 1;
    for (size_t i = 0; argv[i]; i++) {
        size_t n = strlen(argv[i]);
        if (n > 4 * 32767 || cap > SIZE_MAX - 2 * n - 3) {
            errno = E2BIG;
            return NULL;
        }
        cap += 2 * n + 3;
    }
    char *line = malloc(cap);
    if (!line)
        return NULL;
    char *p = line;
    for (size_t i = 0; argv[i]; i++) {
        if (i)
            *p++ = ' ';
        *p++ = '"';
        size_t slashes = 0;
        for (const char *s = argv[i]; ; s++) {
            if (*s == '\\') {
                slashes++;
                continue;
            }
            if (!*s || *s == '"')
                slashes *= 2;
            memset(p, '\\', slashes);
            p += slashes;
            slashes = 0;
            if (!*s)
                break;
            if (*s == '"')
                *p++ = '\\';
            *p++ = *s;
        }
        *p++ = '"';
    }
    *p = 0;
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, line, -1, NULL, 0);
    wchar_t *wide = NULL;
    if (!count)
        errno = EILSEQ;
    else if (count > 32767)
        errno = E2BIG;
    else
        wide = malloc((size_t)count * sizeof *wide);
    if (wide)
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, line, -1, wide, count);
    free(line);
    return wide;
}

static HANDLE win_child_handle(HANDLE original)
{
    HANDLE copy = NULL;
    if (original && original != INVALID_HANDLE_VALUE)
        DuplicateHandle(GetCurrentProcess(), original, GetCurrentProcess(), &copy,
                        0, TRUE, DUPLICATE_SAME_ACCESS);
    return copy;
}

#endif
