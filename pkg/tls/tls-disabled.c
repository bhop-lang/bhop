/* Explicit plaintext-only build. Never substitute a TCP connection for TLS. */
#include "tls.h"
#include <errno.h>
int bhop_tls_resolve_first(void) { return 0; }

void *bhop_tls_open(const uint8_t *host, size_t len, uint16_t port,
                        const struct native_addr *addr, const uint8_t *alpn, size_t alpn_len,
                        int required, const uint8_t *root, size_t root_len,
                        const uint8_t *hello, size_t hello_len, uint8_t accept, int *ready)
{
    (void)hello; (void)hello_len; (void)accept;
    (void)addr; (void)alpn; (void)alpn_len; (void)required; (void)root; (void)root_len;
    (void)host; (void)len; (void)port;
    *ready = -ENOSYS;
    return NULL;
}
int bhop_tls_step(void *h, int op, uint8_t *dst, const uint8_t *src, size_t len)
{
    (void)h; (void)op; (void)dst; (void)src; (void)len;
    return -ENOSYS;
}
void bhop_tls_close(void *h) { (void)h; }
