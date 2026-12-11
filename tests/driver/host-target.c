/* Compile with bootstrap/src/target.c. Runs before the full Windows driver builds. */
#include "../../bootstrap/src/target.h"

#include <assert.h>
#include <string.h>

int main(void)
{
    const TargetSpec *host = target_host();
    assert(target_find("host") == host);
    assert(target_find(host->name) == host);
    assert(target_host_includes_source("module.bhop", false));
    assert(!target_host_includes_source("module.c", true));
    assert(!target_host_includes_source("module_test.bhop", false));
    assert(target_host_includes_source("module_test.bhop", true));

#ifdef _WIN32
    assert(strcmp(target_os_name(host->os), "windows") == 0);
    assert(host->obj_fmt == TARGET_OBJ_COFF);
    assert(target_host_includes_source("os_windows.bhop", false));
    assert(!target_host_includes_source("os_unix.bhop", false));
    assert(!target_host_includes_source("os_linux.bhop", false));
#if defined(__aarch64__)
    assert(strcmp(host->name, "aarch64-windows") == 0);
    assert(host->abi == TARGET_ABI_WINDOWS_ARM64);
    assert(!target_is_host(target_find("aarch64-linux")));
    assert(target_host_includes_source("os_windows_aarch64_test.bhop", true));
    assert(!target_host_includes_source("os_windows_x86_64.bhop", true));
#elif defined(__x86_64__)
    assert(strcmp(host->name, "x86_64-windows") == 0);
    assert(host->abi == TARGET_ABI_WINDOWS_X64);
    assert(!target_is_host(target_find("x86_64-linux")));
    assert(target_host_includes_source("os_windows_x86_64_test.bhop", true));
    assert(!target_host_includes_source("os_windows_aarch64.bhop", true));
#endif
#elif defined(__linux__) || defined(__APPLE__)
    assert(target_host_includes_source("os_unix.bhop", false));
    assert(!target_host_includes_source("os_windows.bhop", false));
#endif
    return 0;
}
