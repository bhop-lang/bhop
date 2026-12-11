/* Signal a single read descriptor via its peer. POSIX uses socket pairs
 * for the socket scale test. Windows mixes Winsock sockets and CRT pipes. */
#include <stdint.h>
#include <stdlib.h>
#ifdef _WIN32
#include <winsock2.h>
#include <fcntl.h>
#include <io.h>
#include <stdio.h>
#pragma comment(lib, "ws2_32.lib")
extern int32_t bhop_win_socket_adopt(uintptr_t socket);
static SOCKET sender;
static struct sockaddr_in *addresses;
#else
#include <sys/socket.h>
#include <unistd.h>
#endif
static int *peers;
int32_t batch_count(void) {
    int n = getenv("BHOP_TEST_50K_SOCKETS") ? 50000 : 256;
#ifdef _WIN32
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data)) abort();
    sender = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    addresses = calloc(n, sizeof *addresses);
    if (sender == INVALID_SOCKET || !addresses) abort();
    /* Both ends and the short-lived read-watch duplicates are CRT fds. */
    if (_setmaxstdio(2048) < 2048) abort();
#endif
    peers = calloc(n, sizeof *peers);
    if (!peers) abort();
    return n;
}
int32_t batch_socket(int32_t id) {
    int pair[2];
#ifdef _WIN32
    if ((id & 1) == 0) {
        struct sockaddr_in *addr = &addresses[id];
        addr->sin_family = AF_INET;
        addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int size = sizeof *addr;
        SOCKET receiver = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (receiver == INVALID_SOCKET || bind(receiver, (struct sockaddr *)addr, size) ||
            getsockname(receiver, (struct sockaddr *)addr, &size)) abort();
        int fd = bhop_win_socket_adopt(receiver);
        if (fd < 0) abort();
        peers[id] = -1;
        return fd;
    }
    if (_pipe(pair, 4096, _O_BINARY | _O_NOINHERIT)) abort();
#else
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) abort();
#endif
    peers[id] = pair[1];
    return pair[0];
}
void batch_signal(int32_t id) {
#ifdef _WIN32
    if (peers[id] < 0) {
        if (sendto(sender, "x", 1, 0, (struct sockaddr *)&addresses[id], sizeof addresses[id]) != 1) abort();
        return;
    }
#endif
    if (write(peers[id], "x", 1) != 1) abort();
}
void batch_end(int32_t n) {
    for (int i = 0; i < n; i++) if (peers[i] >= 0) close(peers[i]);
#ifdef _WIN32
    closesocket(sender);
    free(addresses);
    WSACleanup();
#endif
    free(peers);
}
