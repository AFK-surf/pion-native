// Test-only helpers for `keyring_test.pion`: a private per-run temporary directory, tree
// removal, symbolic links, FIFOs, modes, directory listing counts and the platform. Linked only
// under `[link.test]` during `pionc test`. POSIX only (Windows returns failures and the tests
// that need these helpers skip themselves).

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if !defined(_WIN32)
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

// 1 Linux, 2 macOS, 3 Windows, 4 Android, 5 iOS, 0 other.
int32_t pion_keyring_test_platform(void) {
#if defined(__ANDROID__)
    return 4;
#elif defined(__linux__)
    return 1;
#elif defined(__APPLE__)
#if TARGET_OS_OSX
    return 2;
#else
    return 5;
#endif
#elif defined(_WIN32)
    return 3;
#else
    return 0;
#endif
}

// A fresh 0700 directory; malloc'd NUL-terminated path (free with pion_keyring_test_free).
char *pion_keyring_test_tmp_dir(void) {
#if defined(_WIN32)
    return NULL;
#else
    const char *t = getenv("TMPDIR");
    if (t == NULL || t[0] == 0 || strlen(t) > 400) {
        t = "/tmp";
    }
    size_t tl = strlen(t);
    while (tl > 1 && t[tl - 1] == '/') {
        tl--;
    }
    char buf[600];
    snprintf(buf, sizeof(buf), "%.*s/pion_keyring_XXXXXX", (int)tl, t);
    if (mkdtemp(buf) == NULL) {
        return NULL;
    }
    return strdup(buf);
#endif
}

void pion_keyring_test_free(void *p) { free(p); }

#if !defined(_WIN32)
static void rm_tree(const char *path, int depth) {
    struct stat st;
    if (depth > 8 || lstat(path, &st) != 0) {
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        chmod(path, 0700);
        DIR *d = opendir(path);
        if (d != NULL) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL) {
                if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
                    continue;
                }
                char sub[2048];
                snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
                rm_tree(sub, depth + 1);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}
#endif

int32_t pion_keyring_test_rm_tree(const char *path) {
#if defined(_WIN32)
    (void)path;
    return -1;
#else
    rm_tree(path, 0);
    return 0;
#endif
}

int32_t pion_keyring_test_symlink(const char *target, const char *link) {
#if defined(_WIN32)
    (void)target;
    (void)link;
    return -1;
#else
    return symlink(target, link);
#endif
}

int32_t pion_keyring_test_mkfifo(const char *path) {
#if defined(_WIN32)
    (void)path;
    return -1;
#else
    return mkfifo(path, 0600);
#endif
}

int32_t pion_keyring_test_mkdir(const char *path, int32_t mode) {
#if defined(_WIN32)
    (void)path;
    (void)mode;
    return -1;
#else
    if (mkdir(path, (mode_t)mode) != 0) {
        return -1;
    }
    return chmod(path, (mode_t)mode);
#endif
}

int32_t pion_keyring_test_chmod(const char *path, int32_t mode) {
#if defined(_WIN32)
    (void)path;
    (void)mode;
    return -1;
#else
    return chmod(path, (mode_t)mode);
#endif
}

// st_mode & 07777 (lstat), or -1.
int32_t pion_keyring_test_mode(const char *path) {
#if defined(_WIN32)
    (void)path;
    return -1;
#else
    struct stat st;
    if (lstat(path, &st) != 0) {
        return -1;
    }
    return (int32_t)(st.st_mode & 07777);
#endif
}

// Number of directory entries other than "." and "..", or -1.
int32_t pion_keyring_test_count(const char *path) {
#if defined(_WIN32)
    (void)path;
    return -1;
#else
    DIR *d = opendir(path);
    if (d == NULL) {
        return -1;
    }
    int32_t n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
            n++;
        }
    }
    closedir(d);
    return n;
#endif
}

// Writes `len` bytes to a new / truncated file with `mode`; 0 or -1.
int32_t pion_keyring_test_write(const char *path, const uint8_t *data, int64_t len, int32_t mode) {
#if defined(_WIN32)
    (void)path;
    (void)data;
    (void)len;
    (void)mode;
    return -1;
#else
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, (mode_t)mode);
    if (fd < 0) {
        return -1;
    }
    int32_t rc = 0;
    if (len > 0 && write(fd, data, (size_t)len) != (ssize_t)len) {
        rc = -1;
    }
    if (fchmod(fd, (mode_t)mode) != 0) {
        rc = -1;
    }
    close(fd);
    return rc;
#endif
}
