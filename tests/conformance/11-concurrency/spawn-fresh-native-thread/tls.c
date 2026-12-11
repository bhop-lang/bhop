#include <stdint.h>

int32_t increment_tls(void)
{
    static _Thread_local int32_t calls;
    return ++calls;
}
