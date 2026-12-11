#include <stddef.h>

static int attempted;

int getentropy(void *bytes, size_t len)
{
    (void)bytes;
    (void)len;
    ++attempted;
    return -1;
}

int test_entropy_attempts(void)
{
    return attempted;
}
