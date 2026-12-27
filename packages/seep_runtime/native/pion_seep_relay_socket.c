#include <stdint.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#endif

int32_t pion_seep_relay_socket_family(int32_t fd) {
    struct sockaddr_storage local;
#ifdef _WIN32
    int size = (int)sizeof(local);
    if (getsockname((SOCKET)(uintptr_t)(uint32_t)fd, (struct sockaddr *)&local, &size) != 0)
#else
    socklen_t size = (socklen_t)sizeof(local);
    if (getsockname(fd, (struct sockaddr *)&local, &size) != 0)
#endif
        return 0;
    if (local.ss_family == AF_INET) return 4;
    if (local.ss_family == AF_INET6) return 6;
    return 0;
}

int32_t pion_seep_relay_peer_ip(int32_t fd, uint8_t *out16) {
    if (fd < 0 || out16 == NULL) return 0;
    struct sockaddr_storage peer;
    memset(&peer, 0, sizeof(peer));
#ifdef _WIN32
    int size = (int)sizeof(peer);
    if (getpeername((SOCKET)(uintptr_t)(uint32_t)fd, (struct sockaddr *)&peer, &size) != 0)
        return 0;
    int peer_len = size;
#else
    socklen_t size = (socklen_t)sizeof(peer);
    if (getpeername(fd, (struct sockaddr *)&peer, &size) != 0)
        return 0;
    int peer_len = (int)size;
#endif
    if (peer.ss_family == AF_INET) {
        if (peer_len < (int)sizeof(struct sockaddr_in)) return 0;
        const struct sockaddr_in *v4 = (const struct sockaddr_in *)&peer;
        memcpy(out16, &v4->sin_addr, 4);
        return 4;
    }
    if (peer.ss_family == AF_INET6) {
        if (peer_len < (int)sizeof(struct sockaddr_in6)) return 0;
        const struct sockaddr_in6 *v6 = (const struct sockaddr_in6 *)&peer;
        const uint8_t *b = (const uint8_t *)&v6->sin6_addr;
        static const uint8_t v4_mapped_prefix[12] = {
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff
        };
        if (memcmp(b, v4_mapped_prefix, 12) == 0) {
            memcpy(out16, b + 12, 4);
            return 4;
        }
        memcpy(out16, b, 16);
        return 16;
    }
    return 0;
}
