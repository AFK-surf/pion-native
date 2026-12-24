// Test-only TCP server for `tcp_test.pion`, linked only under `[link.test]` during `pionc test`: plain
// blocking loopback sockets, named by their descriptor.

#include <stdint.h>
#include <string.h>
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#define close_sock closesocket
#else
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#define close_sock close
#endif

// A listener on 127.0.0.1, or -1.
int64_t pion_tcpio_test_server_open(void) {
    struct sockaddr_in in;
    memset(&in, 0, sizeof(in));
    in.sin_family = AF_INET;
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int64_t fd = (int64_t)socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0 && (bind(fd, (struct sockaddr *)&in, sizeof(in)) != 0 || listen(fd, 8) != 0)) {
        close_sock(fd);
        return -1;
    }
    return fd;
}

int32_t pion_tcpio_test_server_port(int64_t fd) {
    struct sockaddr_in in;
    socklen_t len = sizeof(in);
    return getsockname(fd, (struct sockaddr *)&in, &len) == 0 ? ntohs(in.sin_port) : -1;
}

// The next connection, or -1 after 5 s.
int64_t pion_tcpio_test_server_accept(int64_t fd) {
    fd_set in;
    FD_ZERO(&in);
    FD_SET(fd, &in);
    struct timeval tv = {5, 0};
    return select((int)fd + 1, &in, NULL, NULL, &tv) == 1 ? (int64_t)accept(fd, NULL, NULL) : -1;
}

// Sends back `len` (at most 256) bytes once they came. Returns whether it did.
int32_t pion_tcpio_test_server_echo(int64_t fd, int32_t len) {
    char buf[256];
    int have = 0;
    while (have < len && len <= 256) {
        int n = (int)recv(fd, buf + have, (size_t)(len - have), 0);
        if (n <= 0) {
            return 0;
        }
        have += n;
    }
    return have == len && send(fd, buf, (size_t)len, 0) == len;
}

void pion_tcpio_test_server_close(int64_t fd) { close_sock(fd); }
