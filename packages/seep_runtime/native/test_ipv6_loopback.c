#include <stdint.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

/* Test-only IPv6 listener. The compiler's pinned tcp_listen accepts IPv4 literals only. */
int32_t pion_seep_test_listen_ipv6(int32_t port) {
    struct sockaddr_in6 address;
    memset(&address, 0, sizeof(address));
    address.sin6_family = AF_INET6;
    address.sin6_port = htons((uint16_t)port);
    address.sin6_addr = in6addr_loopback;
#ifdef _WIN32
    SOCKET fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd == INVALID_SOCKET) return -1;
#else
    int fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd < 0) return -1;
#endif
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) == 0 && listen(fd, 8) == 0)
        return (int32_t)fd;
#ifdef _WIN32
    closesocket(fd);
#else
    close(fd);
#endif
    return -1;
}

int32_t pion_seep_test_ipv6_port(int32_t fd) {
    struct sockaddr_in6 address;
#ifdef _WIN32
    int size = sizeof(address);
    if (getsockname((SOCKET)(uintptr_t)(uint32_t)fd, (struct sockaddr *)&address, &size) != 0)
#else
    socklen_t size = sizeof(address);
    if (getsockname(fd, (struct sockaddr *)&address, &size) != 0)
#endif
        return -1;
    return ntohs(address.sin6_port);
}

/* Make the next close on this test peer reset its loopback connection. */
int32_t pion_seep_test_linger_reset(int32_t fd) {
    struct linger reset = {1, 0};
#ifdef _WIN32
    return setsockopt((SOCKET)(uintptr_t)(uint32_t)fd, SOL_SOCKET, SO_LINGER,
                      (const char *)&reset, sizeof(reset));
#else
    return setsockopt(fd, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset));
#endif
}
