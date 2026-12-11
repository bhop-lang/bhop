/* IPv4/IPv6 socket syscalls for the ordinary package. These calls never wait
 * for readiness or retain caller memory. Buffer lengths are byte counts.
 * Errors are negative errno; INT64_MIN requests a readiness retry for
 * accept/read/write. Connect start reports 1 for an asynchronous connect. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <io.h>
#include <process.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "socket.h"

union socket_addr {
    struct sockaddr sa;
    struct sockaddr_in v4;
    struct sockaddr_in6 v6;
};

static socklen_t pack_addr(const struct native_addr *src, union socket_addr *addr)
{
    memset(addr, 0, sizeof *addr);
    if (src->family == 4) {
#ifdef __APPLE__
        addr->v4.sin_len = sizeof addr->v4;
#endif
        addr->v4.sin_family = AF_INET;
        addr->v4.sin_port = htons(src->port);
        memcpy(&addr->v4.sin_addr, src->octets, 4);
        return sizeof addr->v4;
    }
#ifdef __APPLE__
    addr->v6.sin6_len = sizeof addr->v6;
#endif
    addr->v6.sin6_family = AF_INET6;
    addr->v6.sin6_port = htons(src->port);
    addr->v6.sin6_scope_id = src->scope_id;
    memcpy(&addr->v6.sin6_addr, src->octets, 16);
    return sizeof addr->v6;
}

static int unpack_addr(const struct sockaddr *addr, size_t len, struct native_addr *out)
{
    memset(out, 0, sizeof *out);
    if (len >= sizeof(struct sockaddr_in) && addr->sa_family == AF_INET) {
        const struct sockaddr_in *v4 = (const struct sockaddr_in *)addr;
        memcpy(out->octets, &v4->sin_addr, 4);
        out->port = ntohs(v4->sin_port);
        out->family = 4;
        return 0;
    }
    if (len >= sizeof(struct sockaddr_in6) && addr->sa_family == AF_INET6) {
        const struct sockaddr_in6 *v6 = (const struct sockaddr_in6 *)addr;
        memcpy(out->octets, &v6->sin6_addr, 16);
        out->port = ntohs(v6->sin6_port);
        out->scope_id = v6->sin6_scope_id;
        out->family = 6;
        return 0;
    }
    return -EAFNOSUPPORT;
}

#ifdef _WIN32
#include "winsock_backend.h"
#else
static int close_error(int fd, int error)
{
    (void)close(fd);
    return -error;
}

/* Before publication, make each socket nonblocking, close-on-exec, and
 * suppress SIGPIPE on Darwin (Linux uses MSG_NOSIGNAL on each send). */
static int socket_flags(int fd)
{
    if (fd < 0)
        return -errno;
#ifndef __linux__
    if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0)
        return close_error(fd, errno);
#endif
#ifdef __APPLE__
    const int one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one) < 0)
        return close_error(fd, errno);
#endif
    return fd;
}

static int new_socket(uint8_t family, int type)
{
    int domain = family == 4 ? AF_INET : AF_INET6;
#ifdef __linux__
    type |= SOCK_NONBLOCK | SOCK_CLOEXEC;
#endif
    int fd = socket_flags(socket(domain, type, 0));
    if (fd >= 0 && domain == AF_INET6) {
        const int one = 1;
        if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one) < 0)
            return close_error(fd, errno);
    }
    return fd;
}

int bhop_pkg_net_socket(uint8_t family)
{
    return new_socket(family, SOCK_STREAM);
}

static int bind_socket(const struct native_addr *address, uint16_t *bound_port, int type)
{
    int fd = new_socket(address->family, type);
    if (fd < 0)
        return fd;
    if (type == SOCK_STREAM) {
        const int one = 1;
        if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) < 0)
            return close_error(fd, errno);
    }
    union socket_addr addr;
    socklen_t len = pack_addr(address, &addr);
    if (bind(fd, &addr.sa, len) < 0)
        return close_error(fd, errno);
    len = sizeof addr;
    if (getsockname(fd, &addr.sa, &len) < 0)
        return close_error(fd, errno);
    *bound_port = ntohs(address->family == 4 ? addr.v4.sin_port : addr.v6.sin6_port);
    return fd;
}

int bhop_pkg_net_listen(const struct native_addr *address, uint16_t *bound_port)
{
    int fd = bind_socket(address, bound_port, SOCK_STREAM);
    if (fd >= 0 && listen(fd, SOMAXCONN) < 0)
        return close_error(fd, errno);
    return fd;
}

int bhop_pkg_net_connect(int fd, const struct native_addr *address)
{
    union socket_addr addr;
    socklen_t len = pack_addr(address, &addr);
    if (connect(fd, &addr.sa, len) == 0)
        return 0;
    int error = errno;
    return error == EINPROGRESS || error == EINTR ? 1 : -error;
}

int bhop_pkg_net_connect_result(int fd)
{
    int error = 0;
    socklen_t len = sizeof error;
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) < 0)
        return -errno;
    return -error;
}

int bhop_pkg_net_local_addr(int fd, struct native_addr *out)
{
    union socket_addr addr;
    socklen_t len = sizeof addr;
    if (getsockname(fd, &addr.sa, &len) < 0)
        return -errno;
    return unpack_addr(&addr.sa, len, out);
}

int bhop_pkg_net_peer_addr(int fd, struct native_addr *out)
{
    union socket_addr addr;
    socklen_t len = sizeof addr;
    if (getpeername(fd, &addr.sa, &len) < 0)
        return -errno;
    return unpack_addr(&addr.sa, len, out);
}

int bhop_pkg_net_shutdown(int fd, int how)
{
    int mode = how == 0 ? SHUT_RD : (how == 1 ? SHUT_WR : SHUT_RDWR);
    return shutdown(fd, mode) < 0 ? -errno : 0;
}

int bhop_pkg_net_set_nodelay(int fd, int on)
{
    int val = on ? 1 : 0;
    return setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &val, sizeof val) < 0 ? -errno : 0;
}

static int64_t transfer_error(int error)
{
    return error == EAGAIN || error == EWOULDBLOCK || error == EINTR ? INT64_MIN : -error;
}

int64_t bhop_pkg_net_accept(int fd)
{
#ifdef __linux__
    int peer = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
    int peer = accept(fd, NULL, NULL);
#endif
    return peer < 0 ? transfer_error(errno) : socket_flags(peer);
}

int64_t bhop_pkg_net_read(int fd, uint8_t *dst, size_t len)
{
    ssize_t n = recv(fd, dst, len > SSIZE_MAX ? SSIZE_MAX : len, 0);
    return n < 0 ? transfer_error(errno) : n;
}

int64_t bhop_pkg_net_write(int fd, const uint8_t *src, size_t len)
{
#ifdef MSG_NOSIGNAL
    const int flags = MSG_NOSIGNAL;
#else
    const int flags = 0;
#endif
    ssize_t n = send(fd, src, len > SSIZE_MAX ? SSIZE_MAX : len, flags);
    return n < 0 ? transfer_error(errno) : n;
}

int bhop_pkg_net_udp_bind(const struct native_addr *address, uint16_t *bound_port)
{
    return bind_socket(address, bound_port, SOCK_DGRAM);
}

int64_t bhop_pkg_net_udp_send(int fd, const struct native_addr *address, const uint8_t *src, size_t len)
{
    if (len > SSIZE_MAX)
        return -EMSGSIZE;
    union socket_addr addr;
    socklen_t addr_len = pack_addr(address, &addr);
    ssize_t n = sendto(fd, src, len, 0, &addr.sa, addr_len);
    if (n < 0)
        return transfer_error(errno);
    return (size_t)n == len ? n : -EIO;
}

int64_t bhop_pkg_net_udp_recv(int fd, struct native_addr *address, uint8_t *dst, size_t len, uint8_t *truncated)
{
    union socket_addr addr;
    uint8_t scratch = 0;
    struct iovec iov = len ? (struct iovec){ dst, len > SSIZE_MAX ? SSIZE_MAX : len }
                           : (struct iovec){ &scratch, 1 };
    struct msghdr msg = { .msg_name = &addr, .msg_namelen = sizeof addr, .msg_iov = &iov, .msg_iovlen = 1 };
    ssize_t n = recvmsg(fd, &msg, 0);
    if (n < 0)
        return transfer_error(errno);
    int result = unpack_addr(&addr.sa, msg.msg_namelen, address);
    if (result < 0)
        return result;
    if (len == 0) {
        *truncated = n > 0 || (msg.msg_flags & MSG_TRUNC) != 0;
        return 0;
    }
    *truncated = (msg.msg_flags & MSG_TRUNC) != 0;
    return (size_t)n > iov.iov_len ? (int64_t)iov.iov_len : n;
}

#endif

/* Each lookup owns copied input, a result, and the write end of a pipe.
 * The worker publishes its result then closes that end. EOF wakes the
 * BunnyHopper task via OwnedFd, even if it has not registered its wait yet.
 * The worker and caller hold separate references; either may leave first.
 * There is no queue: at most four native lookups may be in flight. */
#ifdef _WIN32
#define dns_close _close
typedef ADDRINFOW dns_addrinfo;
#define dns_free FreeAddrInfoW
#else
#define dns_close close
typedef struct addrinfo dns_addrinfo;
#define dns_free freeaddrinfo
#endif

enum { DNS_LIMIT = 4, DNS_HOST_LIMIT = 1024 };
static atomic_uint dns_active;

struct dns_job {
    atomic_uint refs;
    atomic_bool done;
    int notify;
    int error;
    dns_addrinfo *result;
    dns_addrinfo *next;
    char host[];
};

static int dns_slot(void)
{
    unsigned count = atomic_load_explicit(&dns_active, memory_order_relaxed);
    while (count < DNS_LIMIT) {
        if (atomic_compare_exchange_weak_explicit(&dns_active, &count, count + 1,
                memory_order_relaxed, memory_order_relaxed))
            return 1;
    }
    return 0;
}

void bhop_pkg_net_resolve_release(void *ptr)
{
    struct dns_job *job = ptr;
    if (atomic_fetch_sub_explicit(&job->refs, 1, memory_order_acq_rel) == 1) {
        if (job->result)
            dns_free(job->result);
        free(job);
    }
}

static int dns_errno(int code)
{
    if (code == 0)
        return 0;
#ifdef EAI_SYSTEM
    if (code == EAI_SYSTEM)
        return errno ? errno : EIO;
#endif
    if (code == EAI_NONAME)
        return ENOENT;
#ifdef EAI_NODATA
    if (code == EAI_NODATA)
        return ENOENT;
#endif
    if (code == EAI_AGAIN)
        return EAGAIN;
    if (code == EAI_MEMORY)
        return ENOMEM;
    return EIO;
}

#ifdef _WIN32
static unsigned __stdcall dns_worker(void *ptr)
#else
static void *dns_worker(void *ptr)
#endif
{
    struct dns_job *job = ptr;
    dns_addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM };
#ifdef _WIN32
    wchar_t host[DNS_HOST_LIMIT + 1];
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, job->host, -1, host, DNS_HOST_LIMIT + 1))
        job->error = EILSEQ;
    else
        job->error = dns_errno(GetAddrInfoW(host, NULL, &hints, &job->result));
#else
    int code = getaddrinfo(job->host, NULL, &hints, &job->result);
    job->error = dns_errno(code);
#endif
    job->next = job->result;
    atomic_store_explicit(&job->done, 1, memory_order_release);
    dns_close(job->notify);
    bhop_pkg_net_resolve_release(job);
    atomic_fetch_sub_explicit(&dns_active, 1, memory_order_relaxed);
    return 0;
}

static int notification_pipe(int ends[2])
{
#ifdef _WIN32
    return _pipe(ends, 256, _O_BINARY | _O_NOINHERIT) == 0 ? 0 : errno;
#elif defined(__linux__)
    return pipe2(ends, O_CLOEXEC) == 0 ? 0 : errno;
#else
    if (pipe(ends) < 0)
        return errno;
    if (fcntl(ends[0], F_SETFD, FD_CLOEXEC) < 0 || fcntl(ends[1], F_SETFD, FD_CLOEXEC) < 0) {
        int error = errno;
        (void)close(ends[0]);
        (void)close(ends[1]);
        return error;
    }
    return 0;
#endif
}

static int dns_launch(struct dns_job *job)
{
#ifdef _WIN32
    uintptr_t thread = _beginthreadex(NULL, 0, dns_worker, job, 0, NULL);
    if (!thread)
        return errno;
    CloseHandle((HANDLE)thread);
    return 0;
#else
    pthread_attr_t attr;
    int err = pthread_attr_init(&attr);
    if (err)
        return err;
    err = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (!err) {
        pthread_t thread;
        err = pthread_create(&thread, &attr, dns_worker, job);
    }
    (void)pthread_attr_destroy(&attr);
    return err;
#endif
}

void *bhop_pkg_net_resolve_start(const uint8_t *host, size_t len, int *ready, int *err)
{
    if (len == 0 || len > DNS_HOST_LIMIT || memchr(host, 0, len)) {
        *err = EINVAL;
        return NULL;
    }
#ifdef _WIN32
    *err = winsock_init();
    if (*err)
        return NULL;
#endif
    if (!dns_slot()) {
        *err = EAGAIN;
        return NULL;
    }
    struct dns_job *job = calloc(1, sizeof *job + len + 1);
    if (!job) {
        *err = ENOMEM;
        goto fail_slot;
    }
    atomic_init(&job->refs, 2);
    atomic_init(&job->done, 0);
    memcpy(job->host, host, len);
    int ends[2];
    *err = notification_pipe(ends);
    if (*err)
        goto fail_job;
    job->notify = ends[1];
    *err = dns_launch(job);
    if (*err)
        goto fail_pipe;
    *ready = ends[0];
    return job;

fail_pipe:
    dns_close(ends[0]);
    dns_close(ends[1]);
fail_job:
    free(job);
fail_slot:
    atomic_fetch_sub_explicit(&dns_active, 1, memory_order_relaxed);
    return NULL;
}

int bhop_pkg_net_resolve_next(void *ptr, struct native_addr *address)
{
    struct dns_job *job = ptr;
    if (!atomic_load_explicit(&job->done, memory_order_acquire))
        return -EIO;
    if (job->error)
        return -job->error;
    while (job->next) {
        dns_addrinfo *entry = job->next;
        job->next = entry->ai_next;
        if (unpack_addr(entry->ai_addr, entry->ai_addrlen, address) == 0)
            return 1;
    }
    return 0;
}
