// OpenSSL drives TLS on the same nonblocking descriptor the runtime waits on.
#define _POSIX_C_SOURCE 200809L
#include "tls.h"
#include "../net/socket.h"
#include <arpa/inet.h>
#include <errno.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct wire {
    SSL *ssl;
    SSL_CTX *ctx;
    BIO_METHOD *method;
    int fd;
    bool connecting;
    bool connected;
    uint8_t hello[1024], accept;
    size_t hello_len, sent;
    bool required;
    unsigned char alpn[256];
};

// A custom socket BIO uses MSG_NOSIGNAL without changing process-wide signal
// handling. It borrows the fd, which is owned by BunnyHopper after successful open.
static int wire_read(BIO *bio, char *data, int len)
{
    struct wire *wire = BIO_get_data(bio);
    BIO_clear_retry_flags(bio);
    ssize_t n;
    do { n = recv(wire->fd, data, (size_t)len, 0); } while (n < 0 && errno == EINTR);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) BIO_set_retry_read(bio);
    return (int)n;
}

static int wire_write(BIO *bio, const char *data, int len)
{
    struct wire *wire = BIO_get_data(bio);
    BIO_clear_retry_flags(bio);
    ssize_t n;
    do { n = send(wire->fd, data, (size_t)len, MSG_NOSIGNAL); } while (n < 0 && errno == EINTR);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) BIO_set_retry_write(bio);
    return (int)n;
}

static long wire_ctrl(BIO *bio, int cmd, long value, void *ptr)
{
    (void)bio;
    (void)value;
    (void)ptr;
    return cmd == BIO_CTRL_FLUSH ? 1 : 0;
}

void bhop_tls_close(void *handle)
{
    struct wire *wire = handle;
    SSL_free(wire->ssl);
    BIO_meth_free(wire->method);
    SSL_CTX_free(wire->ctx);
    free(wire);
}

int bhop_tls_resolve_first(void) { return 1; }

void *bhop_tls_open(const uint8_t *host, size_t len, uint16_t port,
                        const struct native_addr *addr, const uint8_t *alpn, size_t alpn_len,
                        int required, const uint8_t *root, size_t root_len,
                        const uint8_t *hello, size_t hello_len, uint8_t accept, int *ready)
{
    (void)port;
    *ready = -EINVAL;
    if (!addr || !len || len > 253 || alpn_len > 255 || (required && !alpn_len)) return NULL;
    char name[254];
    memcpy(name, host, len);
    name[len] = 0;
    struct wire *wire = calloc(1, sizeof *wire);
    if (!wire) { *ready = -ENOMEM; return NULL; }
    if (hello_len > sizeof wire->hello) { free(wire); return NULL; }
    if (hello_len) memcpy(wire->hello, hello, hello_len);
    wire->hello_len = hello_len;
    wire->accept = accept;
    *ready = -EPROTO;
    wire->ctx = SSL_CTX_new(TLS_client_method());
    if (!wire->ctx || !SSL_CTX_set_min_proto_version(wire->ctx, TLS1_2_VERSION)) goto fail;
    if (root) {
        const unsigned char *cursor = root;
        X509 *cert = d2i_X509(NULL, &cursor, (long)root_len);
        bool ok = cert && cursor == root + root_len &&
            X509_STORE_add_cert(SSL_CTX_get_cert_store(wire->ctx), cert) == 1;
        X509_free(cert);
        if (!ok) goto fail;
    } else if (!SSL_CTX_set_default_verify_paths(wire->ctx)) goto fail;
    SSL_CTX_set_verify(wire->ctx, SSL_VERIFY_PEER, NULL);
    wire->ssl = SSL_new(wire->ctx);
    if (!wire->ssl) goto fail;
    wire->required = required != 0;
    if (alpn_len) {
        wire->alpn[0] = (unsigned char)alpn_len;
        memcpy(wire->alpn + 1, alpn, alpn_len);
        if (SSL_set_alpn_protos(wire->ssl, wire->alpn, (unsigned int)alpn_len + 1) != 0) goto fail;
    }
    struct in_addr v4;
    struct in6_addr v6;
    if (inet_pton(AF_INET, name, &v4) == 1 || inet_pton(AF_INET6, name, &v6) == 1) {
        if (!X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(wire->ssl), name)) goto fail;
    } else {
        SSL_set_hostflags(wire->ssl, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        if (!SSL_set1_host(wire->ssl, name) || !SSL_set_tlsext_host_name(wire->ssl, name)) goto fail;
    }
    wire->method = BIO_meth_new(BIO_TYPE_SOURCE_SINK, "BunnyHopper TLS socket");
    if (!wire->method || !BIO_meth_set_read(wire->method, wire_read) ||
        !BIO_meth_set_write(wire->method, wire_write) || !BIO_meth_set_ctrl(wire->method, wire_ctrl)) goto fail;
    BIO *bio = BIO_new(wire->method);
    if (!bio) goto fail;
    BIO_set_data(bio, wire);
    BIO_set_init(bio, 1);
    SSL_set_bio(wire->ssl, bio, bio);
    wire->fd = bhop_pkg_net_socket(addr->family);
    if (wire->fd < 0) { *ready = wire->fd; goto fail; }
    int connected = bhop_pkg_net_connect(wire->fd, addr);
    if (connected < 0) {
        *ready = connected;
        close(wire->fd);
        goto fail;
    }
    wire->connecting = connected == 1;
    *ready = wire->fd;
    return wire;
fail:
    bhop_tls_close(wire);
    return NULL;
}

// Only the application-selected public preamble may precede the handshake.
static int preamble(struct wire *wire)
{
    while (wire->sent < wire->hello_len) {
        ssize_t n = send(wire->fd, wire->hello + wire->sent, wire->hello_len - wire->sent, MSG_NOSIGNAL);
        if (n > 0) { wire->sent += (size_t)n; continue; }
        if (!n) return -EPIPE;
        if (errno == EINTR) continue;
        return errno == EAGAIN || errno == EWOULDBLOCK ? BHOP_TLS_WANT_WRITE : -errno;
    }
    uint8_t reply;
    ssize_t n;
    do { n = recv(wire->fd, &reply, 1, 0); } while (n < 0 && errno == EINTR);
    if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK ? BHOP_TLS_WANT_READ : -errno;
    if (!n || reply != wire->accept) return -EPROTO;
    wire->hello_len = 0;
    return 0;
}

int bhop_tls_step(void *handle, int op, uint8_t *dst, const uint8_t *src, size_t len)
{
    struct wire *wire = handle;
    if (wire->connecting) {
        // The first handshake step is called before the runtime has waited.
        // SO_ERROR alone cannot distinguish pending from connected then.
        wire->connecting = false;
        return BHOP_TLS_WANT_WRITE;
    }
    ERR_clear_error();
    errno = 0;
    int n;
    switch (op) {
    case BHOP_TLS_HANDSHAKE: {
        if (!wire->connected) {
            int result = bhop_pkg_net_connect_result(wire->fd);
            if (result < 0) return result;
            wire->connected = true;
        }
        if (wire->hello_len) {
            int result = preamble(wire);
            if (result) return result;
        }
        n = SSL_connect(wire->ssl);
        if (n == 1) {
            const unsigned char *selected = NULL;
            unsigned int size = 0;
            SSL_get0_alpn_selected(wire->ssl, &selected, &size);
            if (!size) return wire->required ? -EPROTO : 0;
            if (size != wire->alpn[0] || memcmp(selected, wire->alpn + 1, size)) return -EPROTO;
        }
        break;
    }
    case BHOP_TLS_READ: n = SSL_read(wire->ssl, dst, (int)len); break;
    case BHOP_TLS_WRITE: n = SSL_write(wire->ssl, src, (int)len); break;
    default: return -EINVAL;
    }
    if (n > 0) return op == BHOP_TLS_HANDSHAKE ? 0 : n;
    int saved = errno;
    switch (SSL_get_error(wire->ssl, n)) {
    case SSL_ERROR_WANT_READ: return BHOP_TLS_WANT_READ;
    case SSL_ERROR_WANT_WRITE: return BHOP_TLS_WANT_WRITE;
    case SSL_ERROR_ZERO_RETURN: return op == BHOP_TLS_READ ? 0 : -EPIPE;
    case SSL_ERROR_SYSCALL: return saved ? -saved : -EPROTO;
    default: return -EPROTO;
    }
}
