/* Private native TLS ABI. A successful open transfers the readiness fd to
 * BunnyHopper; close releases the backend, not that fd. Step never retains
 * caller buffers. Retry with the same operation and length after readiness.
 * Results: byte count (handshake: 0), -errno, or a readiness request.
 * After an error or an abandoned wait the only valid operation is close. */
#ifndef BHOP_HTTP_TLS_H
#define BHOP_HTTP_TLS_H
#include <stddef.h>
#include <stdint.h>
enum { BHOP_TLS_HANDSHAKE, BHOP_TLS_READ, BHOP_TLS_WRITE };
enum { BHOP_TLS_WANT_READ = -4096, BHOP_TLS_WANT_WRITE = -4097, BHOP_TLS_CHUNK = 8192 };
struct native_addr;
int bhop_http_tls_resolve_first(void);
void *bhop_http_tls_open(const uint8_t *host, size_t len, uint16_t port,
                        const struct native_addr *addr, int *ready);
int bhop_http_tls_step(void *handle, int op, uint8_t *dst, const uint8_t *src, size_t len);
void bhop_http_tls_close(void *handle);
#endif
