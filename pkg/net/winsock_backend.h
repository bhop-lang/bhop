/* Included by shim.c after the shared address conversion routines. */
#include "bhop_rt.h"

static int socket_errno(int code)
{
    switch (code) {
    case 0: return 0;
    case WSAEACCES: return EACCES;
    case WSAEADDRINUSE: return EADDRINUSE;
    case WSAEADDRNOTAVAIL: return EADDRNOTAVAIL;
    case WSAEAFNOSUPPORT: return EAFNOSUPPORT;
    case WSAECONNABORTED: return ECONNABORTED;
    case WSAECONNREFUSED: return ECONNREFUSED;
    case WSAECONNRESET: return ECONNRESET;
    case WSAEHOSTUNREACH: return EHOSTUNREACH;
    case WSAEINTR: return EINTR;
    case WSAEINVAL: return EINVAL;
    case WSAEMFILE: return EMFILE;
    case WSAEMSGSIZE: return EMSGSIZE;
    case WSAENETDOWN: return ENETDOWN;
    case WSAENETUNREACH: return ENETUNREACH;
    case WSAENOBUFS: return ENOBUFS;
    case WSAENOTCONN: return ENOTCONN;
    case WSAENOTSOCK: return EBADF;
    case WSAESHUTDOWN: return EPIPE;
    case WSAETIMEDOUT: return ETIMEDOUT;
    case WSAEWOULDBLOCK: return EAGAIN;
    default: return EIO;
    }
}

static INIT_ONCE startup_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK start_winsock(INIT_ONCE *once, void *arg, void **context)
{
    (void)once; (void)arg; (void)context;
    WSADATA data;
    int err = WSAStartup(MAKEWORD(2, 2), &data);
    if (err)
        SetLastError(err);
    return err == 0;
}

/* The package holds its startup reference for the process lifetime, including
 * detached DNS jobs and watches that outlive the socket from which they came. */
static int winsock_init(void)
{
    return InitOnceExecuteOnce(&startup_once, start_winsock, NULL, NULL) ? 0 : socket_errno(GetLastError());
}

static int fail_socket(SOCKET sock, int error)
{
    closesocket(sock);
    return -error;
}

static int adopt_socket(SOCKET sock)
{
    u_long nonblocking = 1;
    if (ioctlsocket(sock, FIONBIO, &nonblocking) != 0)
        return fail_socket(sock, socket_errno(WSAGetLastError()));
    if (!SetHandleInformation((HANDLE)sock, HANDLE_FLAG_INHERIT, 0))
        return fail_socket(sock, EIO);
    int fd = bhop_win_socket_adopt(sock);
    if (fd < 0)
        closesocket(sock);
    return fd;
}

static int create_socket(uint8_t family, int type, const struct native_addr *address, uint16_t *port)
{
    int error = winsock_init();
    if (error)
        return -error;
    SOCKET sock = WSASocketW(family == 4 ? AF_INET : AF_INET6, type, 0, NULL, 0,
                             WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (sock == INVALID_SOCKET)
        return -socket_errno(WSAGetLastError());
    const int one = 1;
    if (family == 6 && setsockopt(sock, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&one, sizeof one))
        return fail_socket(sock, socket_errno(WSAGetLastError()));
    if (address) {
        union socket_addr addr;
        int len = pack_addr(address, &addr);
        if (setsockopt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&one, sizeof one) ||
            bind(sock, &addr.sa, len) || getsockname(sock, &addr.sa, &len) ||
            (type == SOCK_STREAM && listen(sock, SOMAXCONN)))
            return fail_socket(sock, socket_errno(WSAGetLastError()));
        *port = ntohs(family == 4 ? addr.v4.sin_port : addr.v6.sin6_port);
    }
    return adopt_socket(sock);
}

int bhop_pkg_net_socket(uint8_t family) { return create_socket(family, SOCK_STREAM, NULL, NULL); }

int bhop_pkg_net_listen(const struct native_addr *address, uint16_t *port)
{
    return create_socket(address->family, SOCK_STREAM, address, port);
}

int bhop_pkg_net_udp_bind(const struct native_addr *address, uint16_t *port)
{
    return create_socket(address->family, SOCK_DGRAM, address, port);
}

int bhop_pkg_net_connect(int fd, const struct native_addr *address)
{
    union socket_addr addr;
    int len = pack_addr(address, &addr);
    if (connect(bhop_win_socket_borrow(fd), &addr.sa, len) == 0)
        return 0;
    int error = WSAGetLastError();
    return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS ? 1 : -socket_errno(error);
}

int bhop_pkg_net_connect_result(int fd)
{
    int error = 0, len = sizeof error;
    if (getsockopt(bhop_win_socket_borrow(fd), SOL_SOCKET, SO_ERROR, (char *)&error, &len))
        return -socket_errno(WSAGetLastError());
    return -socket_errno(error);
}

static int socket_address(int fd, struct native_addr *out, int peer)
{
    SOCKET sock = bhop_win_socket_borrow(fd);
    union socket_addr addr;
    int len = sizeof addr;
    int r = peer ? getpeername(sock, &addr.sa, &len) : getsockname(sock, &addr.sa, &len);
    return r ? -socket_errno(WSAGetLastError()) : unpack_addr(&addr.sa, len, out);
}

int bhop_pkg_net_local_addr(int fd, struct native_addr *out) { return socket_address(fd, out, 0); }
int bhop_pkg_net_peer_addr(int fd, struct native_addr *out) { return socket_address(fd, out, 1); }

int bhop_pkg_net_shutdown(int fd, int how)
{
    int mode = how == 0 ? SD_RECEIVE : how == 1 ? SD_SEND : SD_BOTH;
    return shutdown(bhop_win_socket_borrow(fd), mode) ? -socket_errno(WSAGetLastError()) : 0;
}

int bhop_pkg_net_set_nodelay(int fd, int on)
{
    return setsockopt(bhop_win_socket_borrow(fd), IPPROTO_TCP, TCP_NODELAY, (const char *)&on, sizeof on)
        ? -socket_errno(WSAGetLastError()) : 0;
}

static int64_t transfer_error(int error)
{
    return error == WSAEWOULDBLOCK || error == WSAEINTR ? INT64_MIN : -socket_errno(error);
}

int64_t bhop_pkg_net_accept(int fd)
{
    SOCKET peer = accept(bhop_win_socket_borrow(fd), NULL, NULL);
    return peer == INVALID_SOCKET ? transfer_error(WSAGetLastError()) : adopt_socket(peer);
}

int64_t bhop_pkg_net_read(int fd, uint8_t *dst, size_t len)
{
    int n = recv(bhop_win_socket_borrow(fd), (char *)dst, len > INT_MAX ? INT_MAX : (int)len, 0);
    return n == SOCKET_ERROR ? transfer_error(WSAGetLastError()) : n;
}

int64_t bhop_pkg_net_write(int fd, const uint8_t *src, size_t len)
{
    int n = send(bhop_win_socket_borrow(fd), (const char *)src, len > INT_MAX ? INT_MAX : (int)len, 0);
    return n == SOCKET_ERROR ? transfer_error(WSAGetLastError()) : n;
}

int64_t bhop_pkg_net_udp_send(int fd, const struct native_addr *address, const uint8_t *src, size_t len)
{
    if (len > INT_MAX)
        return -EMSGSIZE;
    union socket_addr addr;
    int addr_len = pack_addr(address, &addr);
    int n = sendto(bhop_win_socket_borrow(fd), src ? (const char *)src : "", (int)len, 0, &addr.sa, addr_len);
    if (n == SOCKET_ERROR)
        return transfer_error(WSAGetLastError());
    return (size_t)n == len ? n : -EIO;
}

int64_t bhop_pkg_net_udp_recv(int fd, struct native_addr *address, uint8_t *dst, size_t len, uint8_t *truncated)
{
    union socket_addr addr;
    char empty;
    int addr_len = sizeof addr, cap = len > INT_MAX ? INT_MAX : (int)len;
    int n = recvfrom(bhop_win_socket_borrow(fd), dst ? (char *)dst : &empty, cap, 0, &addr.sa, &addr_len);
    *truncated = 0;
    if (n == SOCKET_ERROR) {
        int error = WSAGetLastError();
        if (error != WSAEMSGSIZE)
            return transfer_error(error);
        /* Winsock copies the prefix and discards the rest of this datagram. */
        n = cap;
        *truncated = 1;
    }
    int r = unpack_addr(&addr.sa, addr_len, address);
    return r < 0 ? r : n;
}
