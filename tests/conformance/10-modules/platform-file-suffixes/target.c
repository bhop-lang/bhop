#include <stdbool.h>

bool windows_host(void)
{
#ifdef _WIN32
    return true;
#else
    return false;
#endif
}
