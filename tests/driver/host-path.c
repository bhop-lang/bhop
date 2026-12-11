/* Run from a directory other than the executable's. */
#include "../../bootstrap/src/platform.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    char path[4096], exact[4096];
    assert(platform_executable_path(path, sizeof path));
    assert(!platform_executable_path(exact, strlen(path)));
    assert(platform_executable_path(exact, strlen(path) + 1));
    assert(strcmp(path, exact) == 0);
    assert(platform_file_kind(exact) == PLATFORM_FILE);
    FILE *f = platform_open_read(exact);
    assert(f && fgetc(f) != EOF);
    fclose(f);
    uint64_t size;
    assert(!platform_open_regular("empty", &size));
    assert(!platform_open_regular("missing", &size));
    f = platform_open_regular("resource.bin", &size);
    assert(f && size == 5);
    unsigned char bytes[5];
    assert(fread(bytes, 1, sizeof bytes, f) == sizeof bytes);
    assert(memcmp(bytes, "\r\n\x1a\0\xff", sizeof bytes) == 0);
    fclose(f);
    char resolved[4096];
    assert(platform_real_path(exact, resolved, sizeof resolved));
    assert(strcmp(exact, resolved) == 0);
    assert(!platform_real_path(exact, resolved, strlen(exact)));
    assert(platform_real_path("empty/", resolved, sizeof resolved));
    char *name = strrchr(path, '/');
    assert(name && name != path);
    *name++ = 0;
    assert(platform_file_kind(path) == PLATFORM_DIRECTORY);
    PlatformDir *dir = platform_dir_open(path);
    assert(dir);
    int found = 0;
    const char *entry;
    while ((entry = platform_dir_read(dir)))
        found += strcmp(entry, name) == 0;
    platform_dir_close(dir);
    assert(found == 1);
    assert(!platform_dir_open(exact)); /* regular file */
    assert(!platform_dir_open(""));
    assert(platform_file_kind("missing") == PLATFORM_MISSING);
    dir = platform_dir_open("empty");
    assert(dir);
    while ((entry = platform_dir_read(dir)))
        assert(strcmp(entry, ".") == 0 || strcmp(entry, "..") == 0);
    platform_dir_close(dir);
    puts(name);
    return 0;
}
