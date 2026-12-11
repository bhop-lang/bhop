/* The conformance fixture uses ASCII paths and creates a file link. */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
int test_symlink(const char *target, const char *path)
{
    return CreateSymbolicLinkA(path, target, SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE) ? 0 : -1;
}
#else
#define _POSIX_C_SOURCE 200809L
#include <unistd.h>
int test_symlink(const char *target, const char *path) { return symlink(target, path); }
#endif
