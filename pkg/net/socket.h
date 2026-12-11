/* Private socket ABI shared by native package backends. */
#ifndef BHOP_PKG_NET_SOCKET_H
#define BHOP_PKG_NET_SOCKET_H
#include <stdint.h>
/* Mirrors NativeAddr in net.bhop. Ports and scope IDs are host order. */
struct native_addr {
    uint8_t octets[16];
    uint32_t scope_id;
    uint16_t port;
    uint8_t family;
};
int bhop_pkg_net_socket(uint8_t family);
int bhop_pkg_net_connect(int fd, const struct native_addr *address);
int bhop_pkg_net_connect_result(int fd);
#endif
