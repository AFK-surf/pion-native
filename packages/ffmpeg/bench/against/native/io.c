// What the standard library has no call for: a stream of bytes to stdout, and a piece of a file.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <unistd.h>

int32_t against_put(const void *data, int64_t len) {
    const char *p = data;
    while (len > 0) {
        ssize_t n = write(1, p, (size_t)len);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return -1;
        }
        p += n;
        len -= n;
    }
    return 0;
}

int32_t against_open(const char *path) {
    return open(path, O_RDONLY | O_CLOEXEC);
}

int64_t against_size(int32_t fd) {
    return lseek(fd, 0, SEEK_END);
}

// All of it, unless the file ends before.
int64_t against_pread(int32_t fd, void *to, int64_t len, int64_t at) {
    int64_t got = 0;
    while (got < len) {
        ssize_t n = pread(fd, (char *)to + got, (size_t)(len - got), at + got);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0) {
            return -1;
        }
        if (n == 0) {
            break;
        }
        got += n;
    }
    return got;
}
