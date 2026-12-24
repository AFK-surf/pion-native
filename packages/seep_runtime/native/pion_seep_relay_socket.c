#include <stdint.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#endif

int32_t pion_seep_relay_socket_family(int32_t fd) {
    struct sockaddr_storage local;
#ifdef _WIN32
    int size = sizeof(local);
    if (getsockname((SOCKET)(uintptr_t)(uint32_t)fd, (struct sockaddr *)&local, &size) != 0)
#else
    socklen_t size = sizeof(local);
    if (getsockname(fd, (struct sockaddr *)&local, &size) != 0)
#endif
        return 0;
    if (local.ss_family == AF_INET) return 4;
    if (local.ss_family == AF_INET6) return 6;
    return 0;
}
