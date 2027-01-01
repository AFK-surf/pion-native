// Standalone C11 unit, adversarial and concurrency test for pion_fs_ops.c (POSIX). Builds with
// -Wall -Wextra -Werror under -O2, ASan+UBSan and TSan:
//
//   cc -std=c11 -O2 -Wall -Wextra -Werror pion_fs_ops.c pion_fs_ops_test.c -lpthread -o t && ./t

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "pion_fs_ops.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <pwd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/mount.h>
#endif

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        g_checks++;                                                                                                    \
        if (!(cond)) {                                                                                                 \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                            \
            g_failures++;                                                                                              \
        }                                                                                                              \
    } while (0)
#define CHECK_EQ(a, b)                                                                                                 \
    do {                                                                                                               \
        long long _a = (long long)(a), _b = (long long)(b);                                                            \
        g_checks++;                                                                                                    \
        if (_a != _b) {                                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s == %s (%lld != %lld)\n", __FILE__, __LINE__, #a, #b, _a, _b);              \
            g_failures++;                                                                                              \
        }                                                                                                              \
    } while (0)

#define L(s) (s), (int64_t)strlen(s)

static char g_base[512];
static int g_seq = 0;

// out = a + b + c, failing the run (never truncating) when it does not fit.
static void cat3(char *out, size_t cap, const char *a, const char *b, const char *c) {
    size_t la = strlen(a), lb = strlen(b), lc = strlen(c);
    if (la + lb + lc + 1 > cap) {
        fprintf(stderr, "test path too long: %s%s%s\n", a, b, c);
        exit(2);
    }
    memcpy(out, a, la);
    memcpy(out + la, b, lb);
    memcpy(out + la + lb, c, lc + 1);
}

static void join(char *out, size_t cap, const char *a, const char *b) { cat3(out, cap, a, "/", b); }

static void tmpdir(char *out, size_t cap) {
    char leaf[32];
    snprintf(leaf, sizeof leaf, "t%d", ++g_seq);
    join(out, cap, g_base, leaf);
    CHECK_EQ(pion_fs_ops_mkdir(L(out), 0700, 1), 0);
}

static int write_plain(const char *p, const void *data, size_t n, mode_t mode) {
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) {
        return -1;
    }
    int ok = write(fd, data, n) == (ssize_t)n;
    close(fd);
    (void)chmod(p, mode);
    return ok ? 0 : -1;
}

static int read_eq(const char *p, const char *want, size_t n) {
    int64_t len = 0;
    int32_t st = -1;
    char *b = (char *)pion_fs_ops_read_file(L(p), 1 << 30, &len, &st);
    int ok = b != NULL && st == 0 && (size_t)len == n && memcmp(b, want, n) == 0;
    pion_fs_ops_free(b);
    return ok;
}

static int exists(const char *p) {
    struct stat st;
    return lstat(p, &st) == 0;
}

static int32_t stat_kind(const char *p, int follow, int64_t *size, uint32_t *mode) {
    uint8_t rec[PION_FS_OPS_STAT_SIZE];
    int32_t rc = pion_fs_ops_stat(L(p), follow, rec);
    if (rc != 0) {
        return rc;
    }
    int32_t kind;
    memcpy(&kind, rec, 4);
    if (size) {
        memcpy(size, rec + 8, 8);
    }
    if (mode) {
        memcpy(mode, rec + 4, 4);
    }
    return kind;
}

// ---------------------------------------------------------------------------------------------

static void test_random_bytes(void) {
    uint8_t a[24], b[24];
    CHECK_EQ(pion_fs_ops_random_bytes(a, 24), 0);
    CHECK_EQ(pion_fs_ops_random_bytes(b, 24), 0);
    CHECK(memcmp(a, b, 24) != 0);
    CHECK_EQ(pion_fs_ops_random_bytes(NULL, 0), 0);
    CHECK_EQ(pion_fs_ops_random_bytes(NULL, 4), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_random_bytes(a, -1), PION_FS_OPS_E_INVALID_INPUT);
}

static void test_flock_and_nofollow(void) {
    char d[600], lf[700], miss[700], sym[700];
    tmpdir(d, sizeof d);
    join(lf, sizeof lf, d, "lock.file");
    join(miss, sizeof miss, d, "missing.lock");
    join(sym, sizeof sym, d, "sym.lock");
    int64_t h1 = pion_fs_ops_flock_try_exclusive(L(lf), 0, 1);
    CHECK(h1 > 0);
    CHECK_EQ(pion_fs_ops_flock_try_exclusive(L(lf), 0, 1), PION_FS_OPS_E_BUSY);
    CHECK_EQ(pion_fs_ops_flock_unlock(h1), 0);
    CHECK_EQ(pion_fs_ops_flock_unlock(h1), PION_FS_OPS_E_BAD_HANDLE);

    CHECK_EQ(pion_fs_ops_flock_try_exclusive(L(miss), 1, 0), PION_FS_OPS_E_NOT_FOUND);
    int64_t h2 = pion_fs_ops_flock_try_exclusive(L(miss), 1, 1);
    CHECK(h2 > 0);
    CHECK_EQ(pion_fs_ops_flock_try_exclusive(L(miss), 1, 0), PION_FS_OPS_E_BUSY);
    // A lock handle is not a file handle and vice versa.
    CHECK_EQ(pion_fs_ops_file_close(h2), PION_FS_OPS_E_BAD_HANDLE);
    uint8_t one[1];
    CHECK_EQ(pion_fs_ops_file_pread(h2, one, 1, 0), PION_FS_OPS_E_BAD_HANDLE);
    CHECK_EQ(pion_fs_ops_flock_unlock(h2), 0);

    CHECK_EQ(pion_fs_ops_symlink(L(lf), L(sym), 0), 0);
    CHECK_EQ(pion_fs_ops_flock_try_exclusive(L(sym), 1, 0), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_flock_try_exclusive(L(sym), 1, 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_flock_try_shared(L(sym)), PION_FS_OPS_E_SYMLINK_LOOP);
    // Without nofollow a link is followed.
    int64_t h3 = pion_fs_ops_flock_try_exclusive(L(sym), 0, 0);
    CHECK(h3 > 0);
    CHECK_EQ(pion_fs_ops_flock_try_exclusive(L(lf), 1, 0), PION_FS_OPS_E_BUSY);
    CHECK_EQ(pion_fs_ops_flock_unlock(h3), 0);
    // Directories are refused.
    CHECK_EQ(pion_fs_ops_flock_try_shared(L(d)), PION_FS_OPS_E_IS_DIR);
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
}

static void test_flock_shared_exclusive_interop(void) {
    char d[600], lp[700];
    tmpdir(d, sizeof d);
    join(lp, sizeof lp, d, "gen.lock");
    CHECK_EQ(pion_fs_ops_flock_try_shared(L(lp)), PION_FS_OPS_E_NOT_FOUND);
    CHECK_EQ(write_plain(lp, "", 0, 0600), 0);
    int64_t s1 = pion_fs_ops_flock_try_shared(L(lp));
    int64_t s2 = pion_fs_ops_flock_try_shared(L(lp));
    CHECK(s1 > 0 && s2 > 0 && s1 != s2);
    CHECK_EQ(pion_fs_ops_flock_try_exclusive(L(lp), 1, 0), PION_FS_OPS_E_BUSY);
    CHECK_EQ(pion_fs_ops_flock_unlock(s1), 0);
    CHECK_EQ(pion_fs_ops_flock_try_exclusive(L(lp), 1, 0), PION_FS_OPS_E_BUSY);
    CHECK_EQ(pion_fs_ops_flock_unlock(s2), 0);
    int64_t ex = pion_fs_ops_flock_try_exclusive(L(lp), 1, 0);
    CHECK(ex > 0);
    CHECK_EQ(pion_fs_ops_flock_try_shared(L(lp)), PION_FS_OPS_E_BUSY);
    CHECK_EQ(pion_fs_ops_flock_unlock(ex), 0);
    int64_t s3 = pion_fs_ops_flock_try_shared(L(lp));
    CHECK(s3 > 0);
    CHECK_EQ(pion_fs_ops_flock_unlock(s3), 0);

    // Cross-process: a child sees the parent's exclusive lock as busy.
    int64_t held = pion_fs_ops_flock_try_exclusive(L(lp), 1, 0);
    CHECK(held > 0);
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open(lp, O_RDONLY);
        int busy = fd >= 0 && flock(fd, LOCK_SH | LOCK_NB) != 0 && (errno == EWOULDBLOCK || errno == EAGAIN);
        _exit(busy ? 0 : 1);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK_EQ(pion_fs_ops_flock_unlock(held), 0);
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
}

static void test_basic_stat_realpath_read_dir(void) {
    char d[600], sub[700], file[800], link[700], dangle[700], excl[700];
    tmpdir(d, sizeof d);
    join(sub, sizeof sub, d, "a/b");
    join(file, sizeof file, sub, "data.log");
    CHECK_EQ(pion_fs_ops_mkdir(L(sub), 0, 1), 0);
    CHECK_EQ(pion_fs_ops_mkdir(L(sub), 0, 1), 0); // existing directory is fine for mkdir -p
    CHECK_EQ(pion_fs_ops_write_file_atomic(L(file), (const uint8_t *)"0123456789ABCDEF", 16, 0600, 0), 0);

    int64_t size = -1;
    uint32_t mode = 0;
    CHECK_EQ(stat_kind(file, 0, &size, &mode), PION_FS_OPS_KIND_FILE);
    CHECK_EQ(size, 16);
    CHECK_EQ(mode, 0600);
    CHECK_EQ(stat_kind(sub, 1, NULL, NULL), PION_FS_OPS_KIND_DIR);
    CHECK_EQ(pion_fs_ops_truncate(L(file), 0), 0);
    CHECK_EQ(stat_kind(file, 0, &size, NULL), PION_FS_OPS_KIND_FILE);
    CHECK_EQ(size, 0);

    int64_t n = 0;
    int32_t st = -1;
    uint8_t *ents = (uint8_t *)pion_fs_ops_read_dir(L(sub), 1, &n, &st);
    CHECK(ents != NULL && st == 0 && n == PION_FS_OPS_DIRENT_HEADER + 8 + 1);
    if (ents != NULL) {
        int32_t nl, k;
        memcpy(&nl, ents, 4);
        memcpy(&k, ents + 4, 4);
        CHECK_EQ(nl, 8);
        CHECK_EQ(k, PION_FS_OPS_KIND_FILE);
        CHECK(memcmp(ents + PION_FS_OPS_DIRENT_HEADER, "data.log", 8) == 0);
    }
    pion_fs_ops_free(ents);
    CHECK(pion_fs_ops_read_dir(L(file), 1, &n, &st) == NULL && st == PION_FS_OPS_E_NOT_DIR);

    join(excl, sizeof excl, d, "excl");
    CHECK_EQ(pion_fs_ops_mkdir(L(excl), 0700, 0), 0);
    CHECK_EQ(pion_fs_ops_mkdir(L(excl), 0700, 0), PION_FS_OPS_E_ALREADY_EXISTS);
    CHECK_EQ(pion_fs_ops_remove(L(excl), 0), 0);
    CHECK_EQ(pion_fs_ops_remove(L(excl), 0), 0); // nothing there is success

    const char *miss = "/nonexistent_pion_fs_xyz_9999";
    uint8_t rec[PION_FS_OPS_STAT_SIZE];
    CHECK_EQ(pion_fs_ops_stat(L(miss), 1, rec), PION_FS_OPS_E_NOT_FOUND);
    CHECK_EQ(pion_fs_ops_stat(L(miss), 0, rec), PION_FS_OPS_E_NOT_FOUND);
    CHECK(pion_fs_ops_realpath(L(miss), &n, &st) == NULL && st == PION_FS_OPS_E_NOT_FOUND);

    join(link, sizeof link, d, "sym");
    CHECK_EQ(pion_fs_ops_symlink(L(sub), L(link), 1), 0);
    CHECK_EQ(stat_kind(link, 0, NULL, NULL), PION_FS_OPS_KIND_LINK);
    CHECK_EQ(stat_kind(link, 1, NULL, NULL), PION_FS_OPS_KIND_DIR);
    char *t = (char *)pion_fs_ops_readlink(L(link), &n, &st);
    CHECK(t != NULL && st == 0 && n == (int64_t)strlen(sub) && memcmp(t, sub, (size_t)n) == 0);
    pion_fs_ops_free(t);
    CHECK(pion_fs_ops_readlink(L(file), &n, &st) == NULL && st == PION_FS_OPS_E_INVALID_INPUT);
    char *rp = (char *)pion_fs_ops_realpath(L(link), &n, &st);
    char *want = realpath(sub, NULL);
    // Node-style: names as given (macOS /var vs /private/var is resolved since /var is a link).
    CHECK(rp != NULL && want != NULL && strcmp(rp, want) == 0);
    pion_fs_ops_free(rp);
    free(want);

    join(dangle, sizeof dangle, d, "dangle");
    CHECK_EQ(pion_fs_ops_symlink(L("/nonexistent_pion_fs_target_xyz"), L(dangle), 0), 0);
    CHECK(pion_fs_ops_realpath(L(dangle), &n, &st) == NULL && st == PION_FS_OPS_E_NOT_FOUND);
    t = (char *)pion_fs_ops_readlink(L(dangle), &n, &st);
    CHECK(t != NULL && strcmp(t, "/nonexistent_pion_fs_target_xyz") == 0);
    pion_fs_ops_free(t);

    // A link loop is reported as one.
    char la[700], lb[700];
    join(la, sizeof la, d, "loop_a");
    join(lb, sizeof lb, d, "loop_b");
    CHECK_EQ(pion_fs_ops_symlink(L(la), L(lb), 0), 0);
    CHECK_EQ(pion_fs_ops_symlink(L(lb), L(la), 0), 0);
    CHECK(pion_fs_ops_realpath(L(la), &n, &st) == NULL && st == PION_FS_OPS_E_SYMLINK_LOOP);

    // Relative paths resolve against the working directory, `..` lexically.
    char rel[800];
    join(rel, sizeof rel, d, "a/b/../b/./data.log");
    rp = (char *)pion_fs_ops_realpath(L(rel), &n, &st);
    want = realpath(file, NULL);
    CHECK(rp != NULL && want != NULL && strcmp(rp, want) == 0);
    pion_fs_ops_free(rp);
    free(want);

    // Hard links: EEXIST is AlreadyExists.
    char hl[700];
    join(hl, sizeof hl, d, "hard");
    CHECK_EQ(pion_fs_ops_hard_link(L(file), L(hl)), 0);
    CHECK_EQ(pion_fs_ops_hard_link(L(file), L(hl)), PION_FS_OPS_E_ALREADY_EXISTS);
    uint8_t r2[PION_FS_OPS_STAT_SIZE];
    CHECK_EQ(pion_fs_ops_stat(L(file), 0, rec), 0);
    CHECK_EQ(pion_fs_ops_stat(L(hl), 0, r2), 0);
    CHECK(memcmp(rec + 16, r2 + 16, 16) == 0); // same dev + ino
    uint32_t nlink;
    memcpy(&nlink, r2 + 60, 4);
    CHECK_EQ(nlink, 2);
    CHECK_EQ(pion_fs_ops_chmod(L(hl), 0640), 0);
    CHECK_EQ(stat_kind(file, 0, NULL, &mode), PION_FS_OPS_KIND_FILE);
    CHECK_EQ(mode, 0640);
    CHECK_EQ(pion_fs_ops_chmod(L(hl), 070000), PION_FS_OPS_E_INVALID_INPUT);

    // Path validation: embedded NUL / missing terminator / empty.
    char bad[8] = {'a', 0, 'b', 0};
    CHECK_EQ(pion_fs_ops_stat(bad, 3, 1, rec), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_stat("abc", 2, 1, rec), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_stat("", 0, 1, rec), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_stat(NULL, 1, 1, rec), PION_FS_OPS_E_INVALID_INPUT);

    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
    CHECK(!exists(d));
}

static void test_stat_times_and_utimes(void) {
    char d[600], f[700], l[700];
    tmpdir(d, sizeof d);
    join(f, sizeof f, d, "t.txt");
    join(l, sizeof l, d, "t.lnk");
    CHECK_EQ(pion_fs_ops_write_file_atomic(L(f), (const uint8_t *)"utimes", 6, 0644, 0), 0);
    // Sub-millisecond precision and negative (pre-1970) times round-trip.
    CHECK_EQ(pion_fs_ops_utimes(L(f), -1500.25, 1700000000123.5, 0), 0);
    uint8_t rec[PION_FS_OPS_STAT_SIZE];
    CHECK_EQ(pion_fs_ops_stat(L(f), 1, rec), 0);
    double mt, at;
    memcpy(&mt, rec + 32, 8);
    memcpy(&at, rec + 48, 8);
    CHECK(mt == 1700000000123.5);
    CHECK(at == -1500.25);
    CHECK_EQ(pion_fs_ops_utimes(L(f), 0.0, 1.0 / 0.0, 0), PION_FS_OPS_E_INVALID_INPUT);
    // nofollow touches the link, not its target.
    CHECK_EQ(pion_fs_ops_utimes(L(f), 1e12, 1e12, 0), 0);
    CHECK_EQ(pion_fs_ops_symlink(L(f), L(l), 0), 0);
    CHECK_EQ(pion_fs_ops_utimes(L(l), 2e12, 2e12, 1), 0);
    CHECK_EQ(pion_fs_ops_stat(L(f), 0, rec), 0);
    memcpy(&mt, rec + 32, 8);
    CHECK(mt == 1e12);
    CHECK_EQ(pion_fs_ops_stat(L(l), 0, rec), 0);
    memcpy(&mt, rec + 32, 8);
    CHECK(mt == 2e12);
    // Without nofollow the target moves.
    CHECK_EQ(pion_fs_ops_utimes(L(l), 3e12, 3e12, 0), 0);
    CHECK_EQ(pion_fs_ops_stat(L(f), 0, rec), 0);
    memcpy(&mt, rec + 32, 8);
    CHECK(mt == 3e12);
    CHECK_EQ(pion_fs_ops_utimes(L("/nonexistent_pion_fs_u"), 0, 0, 0), PION_FS_OPS_E_NOT_FOUND);
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
}

static void test_atomic_write_strict_read(void) {
    char d[600], sec[700], miss[700];
    tmpdir(d, sizeof d);
    join(sec, sizeof sec, d, "secret.bin");
    join(miss, sizeof miss, d, "missing.bin");
    const uint8_t payload[4] = {0x00, 0xFF, 0x7F, 0x80};
    CHECK_EQ(pion_fs_ops_write_file_atomic(L(sec), payload, 4, 0600, 1), 0);
    CHECK(read_eq(sec, (const char *)payload, 4));
    uint32_t mode = 0;
    CHECK_EQ(stat_kind(sec, 0, NULL, &mode), PION_FS_OPS_KIND_FILE);
    CHECK_EQ(mode, 0600);
    // Explicit fchmod: the mode is exact whatever the umask.
    mode_t old = umask(0077);
    CHECK_EQ(pion_fs_ops_write_file_atomic(L(sec), payload, 4, 0644, 1), 0);
    umask(old);
    CHECK_EQ(stat_kind(sec, 0, NULL, &mode), PION_FS_OPS_KIND_FILE);
    CHECK_EQ(mode, 0644);

    int64_t n = 0;
    int32_t st = -1;
    uint8_t *b = (uint8_t *)pion_fs_ops_read_file(L(sec), 4, &n, &st);
    CHECK(b != NULL && n == 4 && st == 0);
    pion_fs_ops_free(b);
    CHECK(pion_fs_ops_read_file(L(sec), 3, &n, &st) == NULL && st == PION_FS_OPS_E_TOO_LARGE);
    CHECK(pion_fs_ops_read_file(L(miss), 100, &n, &st) == NULL && st == PION_FS_OPS_E_NOT_FOUND);
    CHECK(pion_fs_ops_read_file(L(d), 100, &n, &st) == NULL && st == PION_FS_OPS_E_IS_DIR);
    b = (uint8_t *)pion_fs_ops_read_file(L(sec), 0, &n, &st);
    CHECK(b == NULL && st == PION_FS_OPS_E_TOO_LARGE);
    pion_fs_ops_free(b);

    // NAME_MAX-long basenames (240 and 255 bytes) still get a temporary that fits.
    for (int blen = 240; blen <= 255; blen += 15) {
        char name[300], lp[900];
        memset(name, 'x', (size_t)blen - 4);
        memcpy(name + blen - 4, ".bin", 5);
        join(lp, sizeof lp, d, name);
        CHECK_EQ(pion_fs_ops_write_file_atomic(L(lp), payload, 4, -1, 0), 0);
        CHECK(read_eq(lp, (const char *)payload, 4));
        CHECK_EQ(pion_fs_ops_remove(L(lp), 0), 0);
    }
    // No temporary left behind.
    b = (uint8_t *)pion_fs_ops_read_dir(L(d), 1, &n, &st);
    CHECK(b != NULL && n == PION_FS_OPS_DIRENT_HEADER + 10 + 1);
    pion_fs_ops_free(b);
    // Writing through a missing directory fails cleanly.
    char deep[800];
    join(deep, sizeof deep, d, "no/such/dir/x");
    CHECK_EQ(pion_fs_ops_write_file_atomic(L(deep), payload, 4, 0600, 1), PION_FS_OPS_E_NOT_FOUND);
#if defined(__linux__)
    b = (uint8_t *)pion_fs_ops_read_file(L("/proc/cmdline"), 1 << 20, &n, &st);
    CHECK(b != NULL && st == 0 && n > 0);
    pion_fs_ops_free(b);
#endif
    // 32 concurrent-style strict reads of a small file all succeed (no fd / buffer leaks).
    void *ps[32];
    for (int i = 0; i < 32; i++) {
        ps[i] = pion_fs_ops_read_file(L(sec), 1 << 30, &n, &st);
        CHECK(ps[i] != NULL && n == 4 && st == 0);
    }
    for (int i = 0; i < 32; i++) {
        pion_fs_ops_free(ps[i]);
    }
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
}

static void test_ro_streaming_tear_free(void) {
    char d[600], fa[700], fb[700];
    tmpdir(d, sizeof d);
    join(fa, sizeof fa, d, "a.bin");
    join(fb, sizeof fb, d, "b.bin");
    size_t sz = 128 * 1024;
    uint8_t *ba = (uint8_t *)malloc(sz);
    uint8_t *bb = (uint8_t *)malloc(sz);
    memset(ba, 'A', sz);
    memset(bb, 'B', sz);
    CHECK_EQ(pion_fs_ops_write_file_atomic(L(fa), ba, (int64_t)sz, 0644, 0), 0);
    CHECK_EQ(pion_fs_ops_write_file_atomic(L(fb), bb, (int64_t)sz, 0644, 0), 0);
    int64_t fsz = 0;
    CHECK_EQ(pion_fs_ops_open_ro(L(d), 1, &fsz), PION_FS_OPS_E_IS_DIR);
    CHECK_EQ(pion_fs_ops_open_ro(L("/nonexistent_pion_fs_ro_xyz"), 1, &fsz), PION_FS_OPS_E_NOT_FOUND);
    int64_t h = pion_fs_ops_open_ro(L(fa), 1, &fsz);
    CHECK(h > 0 && fsz == (int64_t)sz);
    // The file is replaced under the open handle: every byte still reads as the old content.
    CHECK_EQ(pion_fs_ops_rename(L(fb), L(fa), 0), 0);
    uint8_t chunk[32 * 1024];
    int64_t off = 0;
    while (off < fsz) {
        int64_t got = pion_fs_ops_file_pread(h, chunk, sizeof chunk, off);
        CHECK(got > 0);
        if (got <= 0) {
            break;
        }
        int all_a = 1;
        for (int64_t i = 0; i < got; i++) {
            all_a &= chunk[i] == 'A';
        }
        CHECK(all_a);
        off += got;
    }
    CHECK_EQ(pion_fs_ops_file_pread(h, chunk, 16, fsz + 10), 0); // past the end: 0 bytes
    CHECK_EQ(pion_fs_ops_file_size(h), (int64_t)sz);
    CHECK_EQ(pion_fs_ops_file_pwrite(h, chunk, 1, 0), PION_FS_OPS_E_BAD_HANDLE); // read-only handle
    CHECK_EQ(pion_fs_ops_file_pread(h, chunk, -1, 0), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_file_pread(h, chunk, 10, INT64_MAX - 2), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_file_close(h), 0);
    CHECK_EQ(pion_fs_ops_file_close(h), PION_FS_OPS_E_BAD_HANDLE);
    CHECK_EQ(pion_fs_ops_file_pread(h, chunk, 1, 0), PION_FS_OPS_E_BAD_HANDLE);
    // Forged handles.
    CHECK_EQ(pion_fs_ops_file_pread(0, chunk, 1, 0), PION_FS_OPS_E_BAD_HANDLE);
    CHECK_EQ(pion_fs_ops_file_pread(-5, chunk, 1, 0), PION_FS_OPS_E_BAD_HANDLE);
    CHECK_EQ(pion_fs_ops_file_pread(((int64_t)1 << 16) | 0xFFFF, chunk, 1, 0), PION_FS_OPS_E_BAD_HANDLE);
    CHECK_EQ(pion_fs_ops_file_pread(h + ((int64_t)1 << 16), chunk, 1, 0), PION_FS_OPS_E_BAD_HANDLE);
    // A link is refused with nofollow, followed without.
    char lk[700];
    join(lk, sizeof lk, d, "a.lnk");
    CHECK_EQ(pion_fs_ops_symlink(L(fa), L(lk), 0), 0);
    CHECK_EQ(pion_fs_ops_open_ro(L(lk), 1, &fsz), PION_FS_OPS_E_SYMLINK_LOOP);
    int64_t h2 = pion_fs_ops_open_ro(L(lk), 0, &fsz);
    CHECK(h2 > 0);
    CHECK_EQ(pion_fs_ops_file_close(h2), 0);
    free(ba);
    free(bb);
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
}

// --- concurrency: readers race a closer; every pread either reads or reports BadHandle -------

typedef struct race_arg {
    int64_t h;
    int iters;
    int bad;
    int ok;
    int other;
} race_arg_t;

static void *race_reader(void *p) {
    race_arg_t *a = (race_arg_t *)p;
    uint8_t buf[64];
    for (int i = 0; i < a->iters; i++) {
        int64_t n = pion_fs_ops_file_pread(a->h, buf, sizeof buf, 0);
        if (n == 64) {
            a->ok++;
        } else if (n == PION_FS_OPS_E_BAD_HANDLE) {
            a->bad++;
        } else {
            a->other++;
        }
    }
    return NULL;
}

static void test_concurrent_close_races(void) {
    char d[600], f[700];
    tmpdir(d, sizeof d);
    join(f, sizeof f, d, "r.bin");
    uint8_t data[256];
    memset(data, 7, sizeof data);
    CHECK_EQ(pion_fs_ops_write_file_atomic(L(f), data, sizeof data, 0644, 0), 0);
    for (int round = 0; round < 16; round++) {
        int64_t sz = 0;
        int64_t h = pion_fs_ops_open_ro(L(f), 1, &sz);
        CHECK(h > 0);
        pthread_t th[4];
        race_arg_t args[4];
        for (int i = 0; i < 4; i++) {
            memset(&args[i], 0, sizeof args[i]);
            args[i].h = h;
            args[i].iters = 200;
            pthread_create(&th[i], NULL, race_reader, &args[i]);
        }
        CHECK_EQ(pion_fs_ops_file_close(h), 0);
        // Reopen right away: the slot may be reused, the stale handle must stay dead.
        int64_t h2 = pion_fs_ops_open_ro(L(f), 1, &sz);
        CHECK(h2 > 0 && h2 != h);
        for (int i = 0; i < 4; i++) {
            pthread_join(th[i], NULL);
            CHECK_EQ(args[i].other, 0);
            CHECK_EQ(args[i].ok + args[i].bad, 200);
        }
        CHECK_EQ(pion_fs_ops_file_pread(h, data, 1, 0), PION_FS_OPS_E_BAD_HANDLE);
        CHECK_EQ(pion_fs_ops_file_close(h2), 0);
    }
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
}

typedef struct lock_arg {
    const char *path;
    int iters;
    int got;
} lock_arg_t;

static void *lock_spinner(void *p) {
    lock_arg_t *a = (lock_arg_t *)p;
    for (int i = 0; i < a->iters; i++) {
        int64_t h = pion_fs_ops_flock_try_exclusive(a->path, (int64_t)strlen(a->path), 1, 1);
        if (h > 0) {
            a->got++;
            pion_fs_ops_flock_unlock(h);
        }
    }
    return NULL;
}

static void test_concurrent_locks(void) {
    char d[600], f[700];
    tmpdir(d, sizeof d);
    join(f, sizeof f, d, "spin.lock");
    pthread_t th[4];
    lock_arg_t args[4];
    for (int i = 0; i < 4; i++) {
        args[i].path = f;
        args[i].iters = 500;
        args[i].got = 0;
        pthread_create(&th[i], NULL, lock_spinner, &args[i]);
    }
    int total = 0;
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
        total += args[i].got;
    }
    CHECK(total > 0);
    int64_t h = pion_fs_ops_flock_try_exclusive(L(f), 1, 0);
    CHECK(h > 0);
    CHECK_EQ(pion_fs_ops_flock_unlock(h), 0);
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
}

// --- root-confined suite ---------------------------------------------------------------------

static void *rd_under(const char *root, const char *rel, int64_t off, int64_t max, int32_t flags, int64_t *n,
                      int64_t *size, int32_t *st) {
    return pion_fs_ops_read_under(L(root), L(rel), off, max, flags, n, size, st);
}

static void test_nofollow_under_root(void) {
    char d[600], out[600], symdir[700];
    tmpdir(d, sizeof d);
    tmpdir(out, sizeof out);
    join(symdir, sizeof symdir, d, "symdir");
    CHECK_EQ(pion_fs_ops_symlink(L(out), L(symdir), 1), 0);
    const uint8_t *hello = (const uint8_t *)"hello ";
    const uint8_t *world = (const uint8_t *)"world!";

    CHECK_EQ(pion_fs_ops_write_under(L(d), L("sub/a.txt"), hello, 6, 0, 0600, 0), 0);
    CHECK_EQ(pion_fs_ops_write_under(L(d), L("sub/a.txt"), world, 6, 99, 0600, 1), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_write_under(L(d), L("sub/a.txt"), world, 6, 6, 0600, 1), 0);
    int64_t n = 0, size = 0;
    int32_t st = -1;
    char *b = (char *)rd_under(d, "sub/a.txt", 0, 64, 0, &n, &size, &st);
    CHECK(b != NULL && st == 0 && size == 12 && n == 12 && memcmp(b, "hello world!", 12) == 0);
    pion_fs_ops_free(b);
    // Partial read: offset + max_bytes.
    b = (char *)rd_under(d, "sub/a.txt", 6, 3, 0, &n, &size, &st);
    CHECK(b != NULL && n == 3 && memcmp(b, "wor", 3) == 0 && size == 12);
    pion_fs_ops_free(b);
    CHECK(rd_under(d, "sub/a.txt", 13, 3, 0, &n, &size, &st) == NULL && st == PION_FS_OPS_E_INVALID_INPUT);
    CHECK(rd_under(d, "../etc/passwd", 0, 16, 0, &n, &size, &st) == NULL && st == PION_FS_OPS_E_INVALID_INPUT);
    CHECK(rd_under(d, "/etc/passwd", 0, 16, 0, &n, &size, &st) == NULL && st == PION_FS_OPS_E_INVALID_INPUT);
    CHECK(rd_under(d, "sub/./a.txt", 0, 16, 0, &n, &size, &st) == NULL && st == PION_FS_OPS_E_INVALID_INPUT);
    CHECK(rd_under(d, "", 0, 16, 0, &n, &size, &st) == NULL && st == PION_FS_OPS_E_INVALID_INPUT);
    CHECK(rd_under(d, "sub", 0, 16, 0, &n, &size, &st) == NULL && st == PION_FS_OPS_E_IS_DIR);
    CHECK(rd_under(d, "nope/x", 0, 16, 0, &n, &size, &st) == NULL && st == PION_FS_OPS_E_NOT_FOUND);
    // Backslash is a separator too (never a name character smuggling `..`).
    b = (char *)rd_under(d, "sub\\a.txt", 0, 64, 0, &n, &size, &st);
    CHECK(b != NULL && n == 12);
    pion_fs_ops_free(b);

    CHECK_EQ(pion_fs_ops_create_excl_under(L(d), L("sub/file.part"), 0600), 0);
    CHECK_EQ(pion_fs_ops_create_excl_under(L(d), L("sub/file.part"), 0600), PION_FS_OPS_E_ALREADY_EXISTS);
    CHECK_EQ(pion_fs_ops_create_excl_under(L(d), L("../escape.part"), 0600), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_write_at_under(L(d), L("sub/file.part"), hello, 6, 0, 0), 0);
    CHECK_EQ(pion_fs_ops_write_at_under(L(d), L("sub/file.part"), (const uint8_t *)"world", 5, 6, 1), 0);
    CHECK_EQ(pion_fs_ops_write_at_under(L(d), L("sub/none.part"), hello, 6, 0, 0), PION_FS_OPS_E_NOT_FOUND);

    CHECK_EQ(pion_fs_ops_publish_noreplace_under(L(d), L("sub/file.part"), L("sub/a.txt"), 1), PION_FS_OPS_E_ALREADY_EXISTS);
    CHECK(read_eq(strcat(strcpy((char[800]){0}, d), "/sub/a.txt"), "hello world!", 12));
    CHECK_EQ(pion_fs_ops_publish_noreplace_under(L(d), L("sub/file.part"), L("sub/final.txt"), 1), 0);
    CHECK_EQ(pion_fs_ops_unlink_under(L(d), L("sub/file.part")), PION_FS_OPS_E_NOT_FOUND);
    // Publishing creates the destination's parent directories.
    CHECK_EQ(pion_fs_ops_create_excl_under(L(d), L("sub/deep.part"), 0600), 0);
    CHECK_EQ(pion_fs_ops_publish_noreplace_under(L(d), L("sub/deep.part"), L("x/y/z.txt"), 1), 0);

    int64_t ro_sz = 0;
    int64_t roh = pion_fs_ops_open_ro_under(L(d), L("sub/final.txt"), &ro_sz);
    CHECK(roh > 0 && ro_sz == 11);
    char buf[16];
    CHECK_EQ(pion_fs_ops_file_pread(roh, (uint8_t *)buf, 11, 0), 11);
    CHECK(memcmp(buf, "hello world", 11) == 0);
    CHECK_EQ(pion_fs_ops_file_close(roh), 0);

    CHECK_EQ(pion_fs_ops_publish_replace_under(L(d), L("sub/final.txt"), L("sub/a.txt"), 1), 0);
    b = (char *)rd_under(d, "sub/a.txt", 0, 64, 0, &n, &size, &st);
    CHECK(b != NULL && n == 11 && memcmp(b, "hello world", 11) == 0);
    pion_fs_ops_free(b);
    CHECK_EQ(pion_fs_ops_write_atomic_under(L(d), L("nested/deep/file.md"), (const uint8_t *)"ATOMIC_NESTED_V1", 16, 0644, 1),
             0);
    char nested[800];
    join(nested, sizeof nested, d, "nested/deep/file.md");
    uint32_t mode = 0;
    CHECK_EQ(stat_kind(nested, 0, NULL, &mode), PION_FS_OPS_KIND_FILE);
    CHECK_EQ(mode, 0644);
    CHECK(read_eq(nested, "ATOMIC_NESTED_V1", 16));
    CHECK_EQ(pion_fs_ops_ensure_dir_mode_under(L(d), L("nested/empty"), 0700), 0);
    CHECK_EQ(pion_fs_ops_ensure_dir_mode_under(L(d), L("nested/empty"), 0750), 0);
    join(nested, sizeof nested, d, "nested/empty");
    CHECK_EQ(stat_kind(nested, 0, NULL, &mode), PION_FS_OPS_KIND_DIR);
    CHECK_EQ(mode, 0750);
    CHECK_EQ(pion_fs_ops_rmdir_under(L(d), L("nested")), PION_FS_OPS_E_NOT_EMPTY);
    CHECK_EQ(pion_fs_ops_rmdir_under(L(d), L("nested/deep/file.md")), PION_FS_OPS_E_NOT_DIR);
    CHECK_EQ(pion_fs_ops_rmdir_under(L(d), L("nested/empty")), 0);
    CHECK_EQ(pion_fs_ops_rmdir_under(L(d), L("nested/empty")), PION_FS_OPS_E_NOT_FOUND);
    CHECK_EQ(pion_fs_ops_unlink_under(L(d), L("nested")), PION_FS_OPS_E_IS_DIR);

    // Every operation refuses a linked directory on the way (the outside stays untouched).
    char outside_file[800];
    join(outside_file, sizeof outside_file, out, "keep_outside.txt");
    CHECK_EQ(write_plain(outside_file, "SAFE", 4, 0644), 0);
    CHECK_EQ(pion_fs_ops_create_excl_under(L(d), L("symdir/escape.part"), 0600), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_write_atomic_under(L(d), L("symdir/escape.md"), (const uint8_t *)"X", 1, 0644, 1),
             PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_open_ro_under(L(d), L("symdir/keep_outside.txt"), &ro_sz), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK(rd_under(d, "symdir/keep_outside.txt", 0, 16, 0, &n, &size, &st) == NULL && st == PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_unlink_under(L(d), L("symdir/keep_outside.txt")), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_write_under(L(d), L("symdir/keep_outside.txt"), hello, 6, 0, 0600, 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_write_at_under(L(d), L("symdir/keep_outside.txt"), hello, 6, 0, 0), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_ensure_dir_mode_under(L(d), L("symdir/x"), 0700), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_ensure_dir_mode_under(L(d), L("symdir"), 0700), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_rmdir_under(L(d), L("symdir")), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_create_excl_open_under(L(d), L("symdir/x.part"), 0600), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK(read_eq(outside_file, "SAFE", 4));
    // A leaf link is refused too (never written through, never published over).
    char leaf_link[800];
    join(leaf_link, sizeof leaf_link, d, "sub/dst_sym.txt");
    CHECK_EQ(pion_fs_ops_symlink(L(outside_file), L(leaf_link), 0), 0);
    CHECK(rd_under(d, "sub/dst_sym.txt", 0, 16, 0, &n, &size, &st) == NULL && st == PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_write_under(L(d), L("sub/dst_sym.txt"), hello, 6, 0, 0600, 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_write_at_under(L(d), L("sub/dst_sym.txt"), hello, 6, 0, 0), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_create_excl_under(L(d), L("sub/rep.part"), 0600), 0);
    CHECK_EQ(pion_fs_ops_publish_replace_under(L(d), L("sub/rep.part"), L("sub/dst_sym.txt"), 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_publish_replace_under(L(d), L("sub/rep.part"), L("symdir/escape.txt"), 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_publish_noreplace_under(L(d), L("sub/dst_sym.txt"), L("sub/moved.txt"), 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_write_atomic_under(L(d), L("sub/dst_sym.txt"), hello, 6, 0600, 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK(read_eq(outside_file, "SAFE", 4));
    // The link itself can be unlinked (not its target).
    CHECK_EQ(pion_fs_ops_unlink_under(L(d), L("sub/dst_sym.txt")), 0);
    CHECK(read_eq(outside_file, "SAFE", 4));
    // A root that is itself a link is refused.
    CHECK(rd_under(symdir, "keep_outside.txt", 0, 16, 0, &n, &size, &st) == NULL && st == PION_FS_OPS_E_SYMLINK_LOOP);

    // Owner-only refusal (flags bit 0).
    CHECK_EQ(pion_fs_ops_write_under(L(d), L("mine.md"), (const uint8_t *)"mine", 4, 0, 0600, 1), 0);
    CHECK_EQ(pion_fs_ops_write_under(L(d), L("shared.md"), (const uint8_t *)"shared", 6, 0, 0644, 1), 0);
    b = (char *)rd_under(d, "shared.md", 0, 64, 1, &n, &size, &st);
    CHECK(b != NULL && n == 6);
    pion_fs_ops_free(b);
    CHECK(rd_under(d, "mine.md", 0, 64, 1, &n, &size, &st) == NULL && st == PION_FS_OPS_E_PERMISSION);
    b = (char *)rd_under(d, "mine.md", 0, 64, 0, &n, &size, &st);
    CHECK(b != NULL && n == 4);
    pion_fs_ops_free(b);

    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
    CHECK_EQ(pion_fs_ops_remove(L(out), 1), 0);
}

static void test_read_dir_under(void) {
    char d[600], p[800];
    tmpdir(d, sizeof d);
    join(p, sizeof p, d, "skills/real");
    CHECK_EQ(pion_fs_ops_mkdir(L(p), 0, 1), 0);
    join(p, sizeof p, d, "skills/real/SKILL.md");
    CHECK_EQ(write_plain(p, "x", 1, 0644), 0);
    join(p, sizeof p, d, "skills/real/private.md");
    CHECK_EQ(write_plain(p, "x", 1, 0600), 0);
    join(p, sizeof p, d, "secret");
    CHECK_EQ(pion_fs_ops_mkdir(L(p), 0, 1), 0);
    join(p, sizeof p, d, "secret/hidden.md");
    CHECK_EQ(write_plain(p, "x", 1, 0644), 0);
    char t[800];
    join(t, sizeof t, d, "secret");
    join(p, sizeof p, d, "skills/linked");
    CHECK_EQ(pion_fs_ops_symlink(L(t), L(p), 1), 0);
    join(t, sizeof t, d, "secret/hidden.md");
    join(p, sizeof p, d, "skills/real/link.md");
    CHECK_EQ(pion_fs_ops_symlink(L(t), L(p), 0), 0);

    int64_t n = 0;
    int32_t st = -1;
    uint8_t *b = (uint8_t *)pion_fs_ops_read_dir_under(L(d), L("skills/real"), &n, &st);
    CHECK(b != NULL && st == 0);
    if (b != NULL) {
        // Sorted by name bytes: SKILL.md, link.md, private.md
        const char *names[3] = {"SKILL.md", "link.md", "private.md"};
        int32_t kinds[3] = {PION_FS_OPS_KIND_FILE, PION_FS_OPS_KIND_LINK, PION_FS_OPS_KIND_FILE};
        int64_t at = 0;
        for (int i = 0; i < 3; i++) {
            int32_t nl, k;
            uint32_t m;
            memcpy(&nl, b + at, 4);
            memcpy(&k, b + at + 4, 4);
            memcpy(&m, b + at + 8, 4);
            CHECK_EQ(nl, (int32_t)strlen(names[i]));
            CHECK(memcmp(b + at + PION_FS_OPS_DIRENT_HEADER, names[i], (size_t)nl) == 0);
            CHECK_EQ(k, kinds[i]);
            if (i == 0) {
                CHECK_EQ(m, 0644);
            }
            if (i == 2) {
                CHECK_EQ(m, 0600);
            }
            at += PION_FS_OPS_DIRENT_HEADER + nl + 1;
        }
        CHECK_EQ(at, n);
    }
    pion_fs_ops_free(b);
    CHECK(pion_fs_ops_read_dir_under(L(d), L("skills/linked"), &n, &st) == NULL && st == PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK(pion_fs_ops_read_dir_under(L(d), L("skills/linked/"), &n, &st) == NULL && st == PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK(pion_fs_ops_read_dir_under(L(d), L("../"), &n, &st) == NULL && st == PION_FS_OPS_E_INVALID_INPUT);
    b = (uint8_t *)pion_fs_ops_read_dir_under(L(d), L(""), &n, &st);
    CHECK(b != NULL && st == 0 && n == 2 * (PION_FS_OPS_DIRENT_HEADER + 1) + 6 + 6); // "secret", "skills"
    pion_fs_ops_free(b);
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
}

static int32_t stat_under_rec(const char *root, const char *rel, uint8_t rec[PION_FS_OPS_STAT_SIZE]) {
    memset(rec, 0xA5, PION_FS_OPS_STAT_SIZE);
    return pion_fs_ops_stat_under(L(root), L(rel), rec);
}

// 1 where listings must take the Darwin bulk path (APFS), 0 where none exists, -1 when unknown.
static int bulk_path_expected(const char *dir) {
#if defined(__APPLE__)
    struct statfs fs;
    return statfs(dir, &fs) == 0 && strcmp(fs.f_fstypename, "apfs") == 0 ? 1 : -1;
#else
    (void)dir;
    return 0;
#endif
}

// `bulk` of the `expected` entries are regular files the Darwin bulk path describes without a
// per-entry lookup; every record must still equal stat_ex(follow=0) byte for byte.
static void compare_listing(const char *root, const char *rel, int expected, int bulk) {
    char dir[800], path[1024];
    join(dir, sizeof dir, root, rel);
    int bulk_path = bulk_path_expected(dir);
    for (int sorted = 0; sorted <= 1; sorted++) {
        int64_t len = -1;
        int32_t rc = -1;
        int64_t hits = pion_fs_ops_test_bulk_records();
        uint8_t *data = sorted ? pion_fs_ops_read_dir_stat(L(dir), 1, &len, &rc)
                               : pion_fs_ops_read_dir_stat_under(L(root), L(rel), 0, &len, &rc);
        CHECK_EQ(rc, 0);
        CHECK(data != NULL);
        int count = 0;
        int64_t at = 0;
        const char *prev = NULL;
        while (data && at + PION_FS_OPS_DIRENT_STAT_HEADER < len) {
            int32_t n;
            memcpy(&n, data + at, 4);
            const char *name = (char *)data + at + PION_FS_OPS_DIRENT_STAT_HEADER;
            if (n <= 0 || at + PION_FS_OPS_DIRENT_STAT_HEADER + n >= len || name[n] != 0) {
                CHECK(0);
                break;
            }
            CHECK_EQ(strlen(name), n);
            CHECK(!sorted || !prev || strcmp(prev, name) < 0);
            prev = name;
            join(path, sizeof path, dir, name);
            uint8_t single[PION_FS_OPS_STAT_EX_SIZE];
            CHECK_EQ(pion_fs_ops_stat_ex(L(path), 0, single), 0);
            CHECK(memcmp(single, data + at + 4, sizeof single) == 0);
            at += PION_FS_OPS_DIRENT_STAT_HEADER + n + 1;
            count++;
        }
        CHECK_EQ(count, expected);
        CHECK_EQ(at, len);
        hits = pion_fs_ops_test_bulk_records() - hits;
        if (bulk_path >= 0) {
            CHECK_EQ(hits, bulk_path ? bulk : 0);
        }
        pion_fs_ops_free(data);
    }
}

static void test_blocks_512(void) {
    CHECK_EQ(pion_fs_ops_test_blocks_512(-1), 0);
    CHECK_EQ(pion_fs_ops_test_blocks_512(0), 0);
    CHECK_EQ(pion_fs_ops_test_blocks_512(1), 1);
    CHECK_EQ(pion_fs_ops_test_blocks_512(511), 1);
    CHECK_EQ(pion_fs_ops_test_blocks_512(512), 1);
    CHECK_EQ(pion_fs_ops_test_blocks_512(513), 2);
    CHECK_EQ(pion_fs_ops_test_blocks_512(1000), 2); // a 1000-byte allocation unit (smbfs, FUSE)
    CHECK_EQ(pion_fs_ops_test_blocks_512(4096), 8);
    CHECK_EQ(pion_fs_ops_test_blocks_512(4097), 9);
    CHECK_EQ(pion_fs_ops_test_blocks_512(INT64_MAX), INT64_MAX / 512 + 1);
}

// A disappearing name may be omitted or report its complete link metadata.
// Never fail the scan for ENOENT or synthesize an empty record.
static void *unlink_entries(void *arg) {
    char path[800], leaf[32];
    for (int i = 0; i < 128; i++) {
        snprintf(leaf, sizeof leaf, "link-%d", i);
        join(path, sizeof path, arg, leaf);
        if (unlink(path) != 0) {
            return arg;
        }
    }
    return NULL;
}

static void test_disappearing_entries(void) {
    char root[600], path[800], leaf[32];
    tmpdir(root, sizeof root);
    for (int i = 0; i < 128; i++) {
        snprintf(leaf, sizeof leaf, "link-%d", i);
        join(path, sizeof path, root, leaf);
        CHECK_EQ(symlink("missing", path), 0);
    }
    pthread_t worker;
    int started = pthread_create(&worker, NULL, unlink_entries, root);
    CHECK_EQ(started, 0);
    if (started != 0) {
        return;
    }
    int64_t len;
    int32_t rc;
    uint8_t *data = pion_fs_ops_read_dir_stat_under(L(root), L(""), 1, &len, &rc);
    void *result = NULL;
    CHECK_EQ(pthread_join(worker, &result), 0);
    CHECK(result == NULL);
    CHECK_EQ(rc, 0);
    CHECK(data != NULL);
    int64_t at = 0;
    while (data && at + PION_FS_OPS_DIRENT_STAT_HEADER < len) {
        int32_t n, kind;
        memcpy(&n, data + at, 4);
        memcpy(&kind, data + at + 4, 4);
        if (n <= 0 || kind != PION_FS_OPS_KIND_LINK) {
            CHECK(0);
            break;
        }
        at += PION_FS_OPS_DIRENT_STAT_HEADER + n + 1;
    }
    CHECK_EQ(at, len);
    pion_fs_ops_free(data);
    compare_listing(root, ".", 0, 0);
}

static void test_stat_ex(void) {
    char root[600], file[800], path[800], sub[800];
    tmpdir(root, sizeof root);
    compare_listing(root, ".", 0, 0);
    join(file, sizeof file, root, "normal");
    CHECK_EQ(write_plain(file, "abc", 3, 0640), 0);
    join(path, sizeof path, root, "hard");
    CHECK_EQ(link(file, path), 0);
    join(path, sizeof path, root, "empty");
    CHECK_EQ(write_plain(path, "", 0, 0600), 0);
    join(path, sizeof path, root, "sparse");
    CHECK_EQ(write_plain(path, "", 0, 0600), 0);
    CHECK_EQ(truncate(path, (1LL << 33) + 7), 0);
    join(path, sizeof path, root, "sym");
    CHECK_EQ(symlink("nested", path), 0);
    join(sub, sizeof sub, root, "nested");
    CHECK_EQ(mkdir(sub, 0700), 0);
    for (int i = 0; i < 300; i++) {
        char leaf[32];
        snprintf(leaf, sizeof leaf, "long-prefix-%d", i);
        join(path, sizeof path, sub, leaf);
        CHECK_EQ(write_plain(path, "x", 1, 0600), 0);
    }
    struct timespec times[2] = {{1700000000, 111111111}, {1700000001, 123456789}};
    CHECK_EQ(utimensat(AT_FDCWD, file, times, 0), 0);
    uint8_t rec[PION_FS_OPS_STAT_EX_SIZE], other[PION_FS_OPS_STAT_EX_SIZE];
    CHECK_EQ(pion_fs_ops_stat_ex(L(file), 0, rec), 0);
    CHECK_EQ(pion_fs_ops_stat_ex_under(L(root), L("hard"), other), 0);
    CHECK(memcmp(rec, other, sizeof rec) == 0);
    int64_t links, blocks, sec;
    int32_t ns;
    memcpy(&links, rec + 32, 8);
    memcpy(&blocks, rec + 40, 8);
    memcpy(&sec, rec + 48, 8);
    memcpy(&ns, rec + 72, 4);
    struct stat st;
    CHECK_EQ(lstat(file, &st), 0);
    CHECK_EQ(links, 2);
    CHECK_EQ(blocks, st.st_blocks);
    CHECK_EQ(sec, st.st_mtime);
#if defined(__APPLE__)
    CHECK_EQ(ns, st.st_mtimespec.tv_nsec);
#else
    CHECK_EQ(ns, st.st_mtim.tv_nsec);
#endif
    compare_listing(root, ".", 6, 4); // normal, hard, empty, sparse
    compare_listing(root, "nested", 300, 300);
    CHECK_EQ(pion_fs_ops_stat_ex_under(L(root), L("sym"), rec), 0);
    CHECK_EQ(rec[0], PION_FS_OPS_KIND_LINK);
    CHECK_EQ(pion_fs_ops_stat_ex_under(L(root), L("sym/child"), rec), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_stat_ex_under(L(root), L("missing"), rec), PION_FS_OPS_E_NOT_FOUND);
    CHECK_EQ(pion_fs_ops_stat_ex_under(L(root), L(""), rec), 0);
    CHECK_EQ(rec[0], PION_FS_OPS_KIND_DIR);
    int64_t len;
    int32_t rc;
    CHECK(!pion_fs_ops_read_dir_stat_under(L(root), L("sym"), 1, &len, &rc));
    CHECK_EQ(rc, PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK(!pion_fs_ops_read_dir_stat_under(L(root), L("../"), 1, &len, &rc));
    CHECK_EQ(rc, PION_FS_OPS_E_INVALID_INPUT);
}

static void test_stat_under(void) {
    char d[600], p[800], t[800];
    tmpdir(d, sizeof d);
    join(p, sizeof p, d, "outside");
    CHECK_EQ(pion_fs_ops_mkdir(L(p), 0, 1), 0);
    join(p, sizeof p, d, "outside/secret.txt");
    CHECK_EQ(write_plain(p, "0123456789", 10, 0600), 0);
    char root[800];
    join(root, sizeof root, d, "root");
    CHECK_EQ(pion_fs_ops_mkdir(L(root), 0, 1), 0);
    join(p, sizeof p, root, "a/b");
    CHECK_EQ(pion_fs_ops_mkdir(L(p), 0, 1), 0);
    join(p, sizeof p, root, "a/b/f.bin");
    CHECK_EQ(write_plain(p, "abc", 3, 0644), 0);
    join(t, sizeof t, d, "outside/secret.txt");
    join(p, sizeof p, root, "a/leaf_link");
    CHECK_EQ(pion_fs_ops_symlink(L(t), L(p), 0), 0);
    join(t, sizeof t, d, "outside");
    join(p, sizeof p, root, "symdir");
    CHECK_EQ(pion_fs_ops_symlink(L(t), L(p), 1), 0);

    uint8_t rec[PION_FS_OPS_STAT_SIZE], want[PION_FS_OPS_STAT_SIZE];
    // A regular file: byte-identical to lstat's record.
    CHECK_EQ(stat_under_rec(root, "a/b/f.bin", rec), 0);
    join(p, sizeof p, root, "a/b/f.bin");
    CHECK_EQ(pion_fs_ops_stat(L(p), 0, want), 0);
    CHECK(memcmp(rec, want, 40) == 0); // kind, mode, size, dev, ino, mtime (atime may move)
    CHECK(memcmp(rec + 56, want + 56, 8) == 0);
    CHECK_EQ(stat_kind(p, 0, NULL, NULL), PION_FS_OPS_KIND_FILE);
    int64_t size;
    uint32_t mode;
    int32_t kind;
    memcpy(&kind, rec, 4);
    memcpy(&mode, rec + 4, 4);
    memcpy(&size, rec + 8, 8);
    CHECK_EQ(kind, PION_FS_OPS_KIND_FILE);
    CHECK_EQ(mode, 0644);
    CHECK_EQ(size, 3);
    // Backslash separators work too.
    CHECK_EQ(stat_under_rec(root, "a\\b\\f.bin", rec), 0);
    CHECK(memcmp(rec, want, 32) == 0);
    // A directory, with or without one trailing separator; the root itself as "" and ".".
    CHECK_EQ(stat_under_rec(root, "a/b", rec), 0);
    memcpy(&kind, rec, 4);
    CHECK_EQ(kind, PION_FS_OPS_KIND_DIR);
    join(p, sizeof p, root, "a/b");
    CHECK_EQ(pion_fs_ops_stat(L(p), 0, want), 0);
    CHECK(memcmp(rec, want, 32) == 0);
    CHECK_EQ(stat_under_rec(root, "a/b/", rec), 0);
    CHECK(memcmp(rec, want, 32) == 0);
    CHECK_EQ(pion_fs_ops_stat(L(root), 0, want), 0);
    CHECK_EQ(stat_under_rec(root, "", rec), 0);
    CHECK(memcmp(rec, want, 32) == 0);
    CHECK_EQ(stat_under_rec(root, ".", rec), 0);
    CHECK(memcmp(rec, want, 32) == 0);
    char root_slash[808];
    cat3(root_slash, sizeof root_slash, root, "//", "");
    CHECK_EQ(stat_under_rec(root_slash, "a/b/f.bin", rec), 0);
    // A final link describes itself (lstat), its target is never looked at.
    CHECK_EQ(stat_under_rec(root, "a/leaf_link", rec), 0);
    memcpy(&kind, rec, 4);
    memcpy(&size, rec + 8, 8);
    CHECK_EQ(kind, PION_FS_OPS_KIND_LINK);
    join(t, sizeof t, d, "outside/secret.txt");
    CHECK_EQ(size, (int64_t)strlen(t)); // the link's own size, not the target's 10 bytes
    join(p, sizeof p, root, "a/leaf_link");
    CHECK_EQ(pion_fs_ops_stat(L(p), 0, want), 0);
    CHECK(memcmp(rec, want, 32) == 0);
    CHECK_EQ(stat_under_rec(root, "symdir", rec), 0);
    memcpy(&kind, rec, 4);
    CHECK_EQ(kind, PION_FS_OPS_KIND_LINK);
    // A link required to be a directory (trailing separator) or crossed as a parent is refused.
    CHECK_EQ(stat_under_rec(root, "symdir/", rec), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(stat_under_rec(root, "symdir/secret.txt", rec), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(stat_under_rec(root, "a/leaf_link/", rec), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(stat_under_rec(root, "a/b/f.bin/", rec), PION_FS_OPS_E_NOT_DIR);
    CHECK_EQ(stat_under_rec(root, "a/b/f.bin/x", rec), PION_FS_OPS_E_NOT_DIR);
    // A linked root is refused, with or without trailing separators.
    CHECK_EQ(stat_under_rec(p, "", rec), PION_FS_OPS_E_SYMLINK_LOOP);
    join(p, sizeof p, root, "symdir");
    CHECK_EQ(stat_under_rec(p, "secret.txt", rec), PION_FS_OPS_E_SYMLINK_LOOP);
    cat3(t, sizeof t, p, "/", "");
    CHECK_EQ(stat_under_rec(t, "secret.txt", rec), PION_FS_OPS_E_SYMLINK_LOOP);
    // Escapes and malformed paths.
    CHECK_EQ(stat_under_rec(root, "..", rec), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(stat_under_rec(root, "../outside/secret.txt", rec), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(stat_under_rec(root, "a/../../outside", rec), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(stat_under_rec(root, "a\\..\\..\\outside", rec), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(stat_under_rec(root, "/etc/passwd", rec), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(stat_under_rec(root, "\\etc", rec), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(stat_under_rec(root, "a//b", rec), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(stat_under_rec(root, "./a", rec), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(stat_under_rec(root, "a/b//", rec), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_stat_under(L(root), "a\0b", 3, rec), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_stat_under(L(root), "ab", 1, rec), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_stat_under(L(root), L("a"), NULL), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_stat_under("", 0, L("a"), rec), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_stat_under(root, -1, L("a"), rec), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_stat_under(L(root), "a", -1, rec), PION_FS_OPS_E_INVALID_INPUT);
    // Missing entries.
    CHECK_EQ(stat_under_rec(root, "missing", rec), PION_FS_OPS_E_NOT_FOUND);
    CHECK_EQ(stat_under_rec(root, "missing/deeper", rec), PION_FS_OPS_E_NOT_FOUND);
    CHECK_EQ(stat_under_rec(root, "a/b/missing/", rec), PION_FS_OPS_E_NOT_FOUND);
    join(p, sizeof p, d, "no_such_root");
    CHECK_EQ(stat_under_rec(p, "a", rec), PION_FS_OPS_E_NOT_FOUND);
    join(p, sizeof p, root, "a/b/f.bin");
    CHECK_EQ(stat_under_rec(p, "", rec), PION_FS_OPS_E_NOT_DIR);
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
}

static void test_clone(void) {
    char d[600], src[700], dst[700], sym[700], only[700];
    tmpdir(d, sizeof d);
    join(src, sizeof src, d, "src.bin");
    join(dst, sizeof dst, d, "dst.bin");
    join(sym, sizeof sym, d, "sym.bin");
    join(only, sizeof only, d, "only.bin");
    size_t n = 64 * 1024;
    uint8_t *payload = (uint8_t *)malloc(n);
    for (size_t i = 0; i < n; i++) {
        payload[i] = (uint8_t)((i * 31 + 7) & 0xFF);
    }
    CHECK_EQ(write_plain(src, payload, n, 0640), 0);
    int32_t first = pion_fs_ops_clone_file(L(src), L(dst), 1, 1);
    CHECK(first == PION_FS_OPS_CLONE_COW || first == PION_FS_OPS_CLONE_COPY);
    CHECK(read_eq(dst, (const char *)payload, n));
    uint32_t mode = 0;
    CHECK_EQ(stat_kind(dst, 0, NULL, &mode), PION_FS_OPS_KIND_FILE);
    CHECK_EQ(mode, 0640);
    CHECK_EQ(pion_fs_ops_clone_file(L(src), L(dst), 1, 1), PION_FS_OPS_E_ALREADY_EXISTS);
    CHECK_EQ(pion_fs_ops_clone_file(L(src), L(dst), 0, 1), first);
    CHECK(read_eq(dst, (const char *)payload, n));
    // CoW-only: either a clone or Unsupported, never a silent copy, and nothing left behind.
    int32_t cow = pion_fs_ops_clone_file(L(src), L(only), 1, 0);
    if (first == PION_FS_OPS_CLONE_COW) {
        CHECK_EQ(cow, PION_FS_OPS_CLONE_COW);
    } else {
        CHECK_EQ(cow, PION_FS_OPS_E_UNSUPPORTED);
        CHECK(!exists(only));
    }
    // The source is never followed.
    CHECK_EQ(pion_fs_ops_symlink(L(src), L(sym), 0), 0);
    CHECK_EQ(pion_fs_ops_clone_file(L(sym), L(only), 0, 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_clone_file(L(d), L(only), 0, 1), PION_FS_OPS_E_IS_DIR);
    CHECK_EQ(pion_fs_ops_clone_file(L(src), L(d), 0, 1), PION_FS_OPS_E_IS_DIR);
    char fifo[700];
    join(fifo, sizeof fifo, d, "pipe.fifo");
    CHECK_EQ(mkfifo(fifo, 0600), 0);
    CHECK_EQ(pion_fs_ops_clone_file(L(fifo), L(only), 0, 1), PION_FS_OPS_E_NOT_REGULAR);
    char miss[700];
    join(miss, sizeof miss, d, "missing");
    CHECK_EQ(pion_fs_ops_clone_file(L(miss), L(only), 0, 1), PION_FS_OPS_E_NOT_FOUND);
    // Only the files we made are there (no stray temporaries).
    int64_t ln = 0;
    int32_t st = -1;
    uint8_t *b = (uint8_t *)pion_fs_ops_read_dir(L(d), 1, &ln, &st);
    int count = 0;
    for (int64_t at = 0; b != NULL && at < ln; count++) {
        int32_t nl;
        memcpy(&nl, b + at, 4);
        at += PION_FS_OPS_DIRENT_HEADER + nl + 1;
    }
    CHECK_EQ(count, first == PION_FS_OPS_CLONE_COW ? 5 : 4);
    pion_fs_ops_free(b);
    free(payload);
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
}

static void test_fifo_nonblocking(void) {
    char d[600], fifo[700];
    tmpdir(d, sizeof d);
    join(fifo, sizeof fifo, d, "pipe.fifo");
    CHECK_EQ(mkfifo(fifo, 0600), 0);
    int64_t n = 0, sz = 0;
    int32_t st = -1;
    // None of these may block on a FIFO with no writer / reader.
    CHECK(pion_fs_ops_read_file(L(fifo), 100, &n, &st) == NULL && st == PION_FS_OPS_E_NOT_REGULAR);
    CHECK_EQ(pion_fs_ops_open_ro(L(fifo), 1, &sz), PION_FS_OPS_E_NOT_REGULAR);
    CHECK_EQ(pion_fs_ops_truncate(L(fifo), 0), PION_FS_OPS_E_NOT_REGULAR);
    CHECK(rd_under(d, "pipe.fifo", 0, 16, 0, &n, &sz, &st) == NULL && st == PION_FS_OPS_E_NOT_REGULAR);
    CHECK_EQ(pion_fs_ops_write_under(L(d), L("pipe.fifo"), (const uint8_t *)"x", 1, 0, 0600, 1), PION_FS_OPS_E_NOT_REGULAR);
    CHECK_EQ(pion_fs_ops_write_at_under(L(d), L("pipe.fifo"), (const uint8_t *)"x", 1, 0, 0), PION_FS_OPS_E_NOT_REGULAR);
    CHECK_EQ(pion_fs_ops_flock_try_shared(L(fifo)), PION_FS_OPS_E_NOT_REGULAR);
    CHECK_EQ(pion_fs_ops_flock_try_exclusive(L(fifo), 1, 0), PION_FS_OPS_E_NOT_REGULAR);
    CHECK_EQ(pion_fs_ops_open_ro_under(L(d), L("pipe.fifo"), &sz), PION_FS_OPS_E_NOT_REGULAR);
    CHECK_EQ(pion_fs_ops_rotate_in_place(L(fifo), 0, 0), PION_FS_OPS_E_NOT_REGULAR);
    CHECK_EQ(stat_kind(fifo, 0, NULL, NULL), PION_FS_OPS_KIND_OTHER);
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
}

static void test_sparse_over_4gib_and_eacces(void) {
    char d[600];
    tmpdir(d, sizeof d);
    int64_t h = pion_fs_ops_create_excl_open_under(L(d), L("sparse.bin"), 0600);
    CHECK(h > 0);
    CHECK_EQ(pion_fs_ops_file_pwrite(h, (const uint8_t *)"start", 5, 0), 0);
    int64_t big = ((int64_t)1 << 32) + 123;
    CHECK_EQ(pion_fs_ops_file_pwrite(h, (const uint8_t *)"OVER4G!", 7, big), 0);
    CHECK_EQ(pion_fs_ops_file_fsync(h), 0);
    CHECK_EQ(pion_fs_ops_file_size(h), big + 7);
    uint8_t buf[8];
    CHECK_EQ(pion_fs_ops_file_pread(h, buf, 7, big), 7);
    CHECK(memcmp(buf, "OVER4G!", 7) == 0);
    CHECK_EQ(pion_fs_ops_file_pread(h, buf, 5, 0), 5);
    CHECK(memcmp(buf, "start", 5) == 0);
    CHECK_EQ(pion_fs_ops_file_close(h), 0);
    int64_t n = 0, size = 0;
    int32_t st = -1;
    char *b = (char *)rd_under(d, "sparse.bin", big, 7, 0, &n, &size, &st);
    CHECK(b != NULL && n == 7 && size == big + 7 && memcmp(b, "OVER4G!", 7) == 0);
    pion_fs_ops_free(b);
    int64_t sz = 0;
    int64_t r = pion_fs_ops_open_ro_under(L(d), L("sparse.bin"), &sz);
    CHECK(r > 0 && sz == big + 7);
    pion_fs_ops_file_close(r);

    if (geteuid() != 0) {
        char locked[700], child[800];
        join(locked, sizeof locked, d, "locked");
        join(child, sizeof child, locked, "secret.txt");
        CHECK_EQ(pion_fs_ops_mkdir(L(locked), 0700, 0), 0);
        CHECK_EQ(write_plain(child, "s", 1, 0600), 0);
        CHECK_EQ(chmod(locked, 0), 0);
        uint8_t rec[PION_FS_OPS_STAT_SIZE];
        CHECK_EQ(pion_fs_ops_stat(L(child), 1, rec), PION_FS_OPS_E_PERMISSION);
        CHECK_EQ(pion_fs_ops_stat(L(child), 0, rec), PION_FS_OPS_E_PERMISSION);
        CHECK(pion_fs_ops_realpath(L(child), &n, &st) == NULL && st == PION_FS_OPS_E_PERMISSION);
        CHECK(pion_fs_ops_read_file(L(child), 10, &n, &st) == NULL && st == PION_FS_OPS_E_PERMISSION);
        CHECK(rd_under(d, "locked/secret.txt", 0, 1, 0, &n, &size, &st) == NULL && st == PION_FS_OPS_E_PERMISSION);
        CHECK_EQ(chmod(locked, 0700), 0);
    }
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
}

static void test_mkdir_p_mode_and_remove_tree(void) {
    char d[600], mp[700];
    tmpdir(d, sizeof d);
    join(mp, sizeof mp, d, "mp_a/mp_b");
    mode_t old = umask(0);
    CHECK_EQ(pion_fs_ops_mkdir(L(mp), 0, 1), 0);
    umask(old);
    uint32_t mode = 0;
    CHECK_EQ(stat_kind(mp, 0, NULL, &mode), PION_FS_OPS_KIND_DIR);
    CHECK_EQ(mode & 022, 0); // never group/other writable
    // mkdir -p through a regular file fails.
    char f[700], through[800];
    join(f, sizeof f, d, "plain");
    CHECK_EQ(write_plain(f, "x", 1, 0644), 0);
    join(through, sizeof through, f, "sub");
    CHECK(pion_fs_ops_mkdir(L(through), 0, 1) != 0);
    CHECK_EQ(pion_fs_ops_mkdir(L(f), 0, 1), PION_FS_OPS_E_NOT_DIR);
    // Recursive remove never follows a link out of the tree.
    char out[600], keep[700], lk[800];
    tmpdir(out, sizeof out);
    join(keep, sizeof keep, out, "keep.txt");
    CHECK_EQ(write_plain(keep, "KEEP", 4, 0644), 0);
    join(lk, sizeof lk, mp, "escape");
    CHECK_EQ(pion_fs_ops_symlink(L(out), L(lk), 1), 0);
    char ro[800];
    join(ro, sizeof ro, mp, "ro");
    CHECK_EQ(pion_fs_ops_mkdir(L(ro), 0555, 0), 0);
    CHECK_EQ(pion_fs_ops_remove(L(d), 0), PION_FS_OPS_E_NOT_EMPTY);
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
    CHECK(!exists(d));
    CHECK(read_eq(keep, "KEEP", 4));
    CHECK_EQ(pion_fs_ops_remove(L(out), 1), 0);
}

static void test_rotate_in_place(void) {
    char d[600], log[700], bak[700], tmp[700];
    tmpdir(d, sizeof d);
    join(log, sizeof log, d, "app.log");
    join(bak, sizeof bak, d, "app.log.1");
    join(tmp, sizeof tmp, d, "app.log.1.tmp");
    CHECK_EQ(pion_fs_ops_rotate_in_place(L(log), 10, 4), 0); // missing: nothing to do
    CHECK_EQ(write_plain(log, "0123456789ABCDEF", 16, 0644), 0);
    CHECK_EQ(pion_fs_ops_rotate_in_place(L(log), 16, 4), 0); // not over the cap
    // An appender keeps its descriptor across the rotation.
    int app = open(log, O_WRONLY | O_APPEND);
    CHECK(app >= 0);
    uint8_t before[PION_FS_OPS_STAT_SIZE], after[PION_FS_OPS_STAT_SIZE];
    CHECK_EQ(pion_fs_ops_stat(L(log), 0, before), 0);
    CHECK_EQ(pion_fs_ops_rotate_in_place(L(log), 10, 4), 1);
    CHECK_EQ(pion_fs_ops_stat(L(log), 0, after), 0);
    CHECK(memcmp(before + 16, after + 16, 16) == 0); // same inode
    int64_t size = -1;
    CHECK_EQ(stat_kind(log, 0, &size, NULL), PION_FS_OPS_KIND_FILE);
    CHECK_EQ(size, 0);
    CHECK(read_eq(bak, "CDEF", 4));
    uint32_t mode = 0;
    CHECK_EQ(stat_kind(bak, 0, NULL, &mode), PION_FS_OPS_KIND_FILE);
    CHECK_EQ(mode, 0600);
    CHECK(!exists(tmp));
    CHECK_EQ(write(app, "new", 3), 3);
    close(app);
    CHECK(read_eq(log, "new", 3));
    // keep > size keeps everything.
    CHECK_EQ(write_plain(log, "abcdef", 6, 0644), 0);
    CHECK_EQ(pion_fs_ops_rotate_in_place(L(log), 1, 100), 1);
    CHECK(read_eq(bak, "abcdef", 6));
    CHECK_EQ(pion_fs_ops_rotate_in_place(L(log), -1, 0), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
}

static void test_rw_handles_and_create_excl(void) {
    char d[600], out[600], symdir[700];
    tmpdir(d, sizeof d);
    tmpdir(out, sizeof out);
    join(symdir, sizeof symdir, d, "symdir");
    CHECK_EQ(pion_fs_ops_symlink(L(out), L(symdir), 1), 0);
    int64_t h = pion_fs_ops_create_excl_open_under(L(d), L("sub/stream.part"), 0600);
    CHECK(h > 0);
    CHECK_EQ(pion_fs_ops_create_excl_open_under(L(d), L("sub/stream.part"), 0600), PION_FS_OPS_E_ALREADY_EXISTS);
    CHECK_EQ(pion_fs_ops_create_excl_open_under(L(d), L("../escape.part"), 0600), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_create_excl_open_under(L(d), L("symdir/escape.part"), 0600), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_file_pwrite(h, (const uint8_t *)"hello ", 6, 0), 0);
    CHECK_EQ(pion_fs_ops_file_pwrite(h, (const uint8_t *)"world", 5, 6), 0);
    CHECK_EQ(pion_fs_ops_file_pwrite(h, NULL, 1, 0), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_file_fsync(h), 0);
    uint8_t buf[16];
    CHECK_EQ(pion_fs_ops_file_pread(h, buf, 16, 0), 11);
    CHECK(memcmp(buf, "hello world", 11) == 0);
    CHECK_EQ(pion_fs_ops_file_close(h), 0);
    CHECK_EQ(pion_fs_ops_file_pwrite(h, buf, 1, 0), PION_FS_OPS_E_BAD_HANDLE);
    CHECK_EQ(pion_fs_ops_publish_noreplace_under(L(d), L("sub/stream.part"), L("sub/final.txt"), 1), 0);
    int64_t n = 0, size = 0;
    int32_t st = -1;
    char *b = (char *)rd_under(d, "sub/final.txt", 0, 64, 0, &n, &size, &st);
    CHECK(b != NULL && n == 11 && memcmp(b, "hello world", 11) == 0);
    pion_fs_ops_free(b);
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
    CHECK_EQ(pion_fs_ops_remove(L(out), 1), 0);
}


static int ref_cmp(const void *a, const void *b) {
    const char *x = *(const char *const *)a, *y = *(const char *const *)b;
    size_t lx = strlen(x), ly = strlen(y), n = lx < ly ? lx : ly;
    int c = memcmp(x, y, n);
    return c != 0 ? c : (lx > ly) - (lx < ly);
}

// The sorted listing equals a reference byte-order sort, for names that tie on their first 8
// bytes, end within them, or are prefixes of each other.
static void test_read_dir_sort_order(void) {
    char d[600];
    tmpdir(d, sizeof d);
    static char names[700][40];
    char *ptrs[700];
    int n = 0;
    uint8_t rnd[4];
    CHECK_EQ(pion_fs_ops_random_bytes(rnd, sizeof rnd), 0);
    const char *stems[] = {"a", "ab", "abcdefgh", "abcdefg", "abcdefghi", "abcdefghij", "file-10000", "file-1000", "Z", "_"};
    for (int i = 0; i < 10; i++) {
        cat3(names[n], sizeof names[n], stems[i], "", "");
        n++;
    }
    uint32_t lcg = (uint32_t)rnd[0] | ((uint32_t)rnd[1] << 8) | ((uint32_t)rnd[2] << 16) | 1u;
    for (int iter = 0; n < 400 && iter < 20000; iter++) {
        lcg = lcg * 1664525u + 1013904223u;
        int len = 1 + (int)((lcg >> 24) % 12);
        int at = 0;
        if (lcg & 0x100u) {
            memcpy(names[n], "prefix12", 8); // shared 8-byte prefix: ties broken past the key
            at = 8;
        }
        for (int c = 0; c < len; c++) {
            lcg = lcg * 1664525u + 1013904223u;
            names[n][at++] = "abcdefgh_-~XYZ0189"[(lcg >> 27) % 18];
        }
        names[n][at] = 0;
        int dup = 0;
        for (int j = 0; j < n; j++) {
            dup |= strcmp(names[j], names[n]) == 0;
        }
        if (!dup) {
            n++;
        }
    }
    CHECK(n >= 300);
    for (int i = 0; i < n; i++) {
        char p[700];
        join(p, sizeof p, d, names[i]);
        CHECK_EQ(write_plain(p, "", 0, 0644), 0);
        ptrs[i] = names[i];
    }
    qsort(ptrs, (size_t)n, sizeof(char *), ref_cmp);
    int64_t len = 0;
    int32_t st = -1;
    uint8_t *b = (uint8_t *)pion_fs_ops_read_dir(L(d), 1, &len, &st);
    CHECK(b != NULL && st == 0);
    int64_t at = 0;
    int i = 0;
    for (; b != NULL && at < len && i < n; i++) {
        int32_t nl;
        memcpy(&nl, b + at, 4);
        int same = nl == (int32_t)strlen(ptrs[i]) && memcmp(b + at + PION_FS_OPS_DIRENT_HEADER, ptrs[i], (size_t)nl) == 0;
        CHECK(same);
        if (!same) {
            break;
        }
        at += PION_FS_OPS_DIRENT_HEADER + nl + 1;
    }
    CHECK_EQ(i, n);
    pion_fs_ops_free(b);
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
}

#if defined(__linux__)
static void test_non_utf8_paths(void) {
    char d[600], full[800];
    tmpdir(d, sizeof d);
    join(full, sizeof full, d, "bad_\xff\xfe.txt");
    CHECK_EQ(pion_fs_ops_write_file_atomic(L(full), (const uint8_t *)"rawbytes", 8, 0600, 0), 0);
    CHECK(read_eq(full, "rawbytes", 8));
    int64_t n = 0;
    int32_t st = -1;
    uint8_t *b = (uint8_t *)pion_fs_ops_read_dir(L(d), 1, &n, &st);
    CHECK(b != NULL && n == PION_FS_OPS_DIRENT_HEADER + 11 && memcmp(b + PION_FS_OPS_DIRENT_HEADER, "bad_\xff\xfe.txt", 10) == 0);
    pion_fs_ops_free(b);
    CHECK_EQ(pion_fs_ops_truncate(L(full), 3), 0);
    CHECK(read_eq(full, "raw", 3));
    CHECK_EQ(pion_fs_ops_remove(L(full), 0), 0);
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
}
#endif


// Regressions from the security review: trailing separators on the root and in `rel`, a link
// planted at a predictable rotation temporary, ghost files from writes past the end, rotation
// errors other than "missing", and the umask narrowing an atomic write's mode.
static void test_review_regressions(void) {
    char d[600], out[600], symdir[700], buf[800];
    tmpdir(d, sizeof d);
    tmpdir(out, sizeof out);
    join(symdir, sizeof symdir, d, "symdir");
    CHECK_EQ(pion_fs_ops_symlink(L(out), L(symdir), 1), 0);
    char secret[700];
    join(secret, sizeof secret, out, "secret.txt");
    CHECK_EQ(write_plain(secret, "SECRET", 6, 0644), 0);
    int64_t n = 0, size = 0;
    int32_t st = -1;

    // P0-1: "symdir/" as the root must not resolve the link before O_NOFOLLOW.
    const char *roots[] = {"/", "//", "///"};
    for (int i = 0; i < 3; i++) {
        cat3(buf, sizeof buf, symdir, roots[i], "");
        CHECK(pion_fs_ops_read_under(L(buf), L("secret.txt"), 0, 64, 0, &n, &size, &st) == NULL &&
              st == PION_FS_OPS_E_SYMLINK_LOOP);
        CHECK(pion_fs_ops_read_dir_under(L(buf), L(""), &n, &st) == NULL && st == PION_FS_OPS_E_SYMLINK_LOOP);
        CHECK_EQ(pion_fs_ops_write_under(L(buf), L("x.txt"), (const uint8_t *)"x", 1, 0, 0600, 0),
                 PION_FS_OPS_E_SYMLINK_LOOP);
        CHECK_EQ(pion_fs_ops_open_ro_under(L(buf), L("secret.txt"), &size), PION_FS_OPS_E_SYMLINK_LOOP);
    }
    CHECK(read_eq(secret, "SECRET", 6));
    // A real directory root with trailing separators still works.
    cat3(buf, sizeof buf, d, "//", "");
    CHECK_EQ(pion_fs_ops_write_under(L(buf), L("plain.txt"), (const uint8_t *)"ok", 2, 0, 0600, 0), 0);
    uint8_t *b = (uint8_t *)pion_fs_ops_read_under(L(buf), L("plain.txt"), 0, 64, 0, &n, &size, &st);
    CHECK(b != NULL && n == 2);
    pion_fs_ops_free(b);

    // P1-1: empty components and trailing separators on file operations are refused.
    CHECK(pion_fs_ops_read_under(L(d), L("plain.txt/"), 0, 64, 0, &n, &size, &st) == NULL &&
          st == PION_FS_OPS_E_INVALID_INPUT);
    CHECK(pion_fs_ops_read_under(L(d), L("a//b"), 0, 64, 0, &n, &size, &st) == NULL && st == PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_write_under(L(d), L("a//b"), (const uint8_t *)"x", 1, 0, 0600, 0), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_create_excl_under(L(d), L("new.txt/"), 0600), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_unlink_under(L(d), L("plain.txt/")), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_open_ro_under(L(d), L("plain.txt\\"), &size), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_publish_noreplace_under(L(d), L("plain.txt"), L("dst/"), 1), PION_FS_OPS_E_INVALID_INPUT);
    char ab[700];
    join(ab, sizeof ab, d, "a");
    CHECK(!exists(ab)); // nothing was created for "a//b"
    // Directory operations accept one trailing separator, not two.
    CHECK_EQ(pion_fs_ops_ensure_dir_mode_under(L(d), L("dir/"), 0700), 0);
    b = (uint8_t *)pion_fs_ops_read_dir_under(L(d), L("dir/"), &n, &st);
    CHECK(b != NULL && st == 0 && n == 0);
    pion_fs_ops_free(b);
    CHECK(pion_fs_ops_read_dir_under(L(d), L("dir//"), &n, &st) == NULL && st == PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_rmdir_under(L(d), L("dir/")), 0);

    // P1-6: a write past the end of a missing file creates nothing (no file, no parents).
    CHECK_EQ(pion_fs_ops_write_under(L(d), L("ghost/g.txt"), (const uint8_t *)"x", 1, 5, 0600, 0),
             PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_write_under(L(d), L("g.txt"), (const uint8_t *)"x", 1, 5, 0600, 0), PION_FS_OPS_E_INVALID_INPUT);
    join(buf, sizeof buf, d, "ghost");
    CHECK(!exists(buf));
    join(buf, sizeof buf, d, "g.txt");
    CHECK(!exists(buf));

    // P0-2: a link planted at the old fixed temporary name is never written through; the log is
    // truncated through the descriptor it was copied from.
    char log[700], planted[700], victim[700], bak[700];
    join(log, sizeof log, d, "app.log");
    join(planted, sizeof planted, d, "app.log.1.tmp");
    join(victim, sizeof victim, out, "victim.txt");
    join(bak, sizeof bak, d, "app.log.1");
    CHECK_EQ(write_plain(victim, "VICTIM", 6, 0644), 0);
    CHECK_EQ(pion_fs_ops_symlink(L(victim), L(planted), 0), 0);
    CHECK_EQ(write_plain(log, "0123456789ABCDEF", 16, 0644), 0);
    CHECK_EQ(pion_fs_ops_rotate_in_place(L(log), 10, 4), 1);
    CHECK(read_eq(victim, "VICTIM", 6));
    CHECK(read_eq(bak, "CDEF", 4));
    CHECK_EQ(stat_kind(planted, 0, NULL, NULL), PION_FS_OPS_KIND_LINK);
    // A link planted at `<path>.1` is replaced, not followed.
    CHECK_EQ(pion_fs_ops_remove(L(bak), 0), 0);
    CHECK_EQ(pion_fs_ops_symlink(L(victim), L(bak), 0), 0);
    CHECK_EQ(write_plain(log, "0123456789ABCDEF", 16, 0644), 0);
    CHECK_EQ(pion_fs_ops_rotate_in_place(L(log), 10, 4), 1);
    CHECK(read_eq(victim, "VICTIM", 6));
    CHECK_EQ(stat_kind(bak, 0, NULL, NULL), PION_FS_OPS_KIND_FILE);
    // Only "missing" means nothing to do: an unreadable log is an error.
    if (geteuid() != 0) {
        CHECK_EQ(write_plain(log, "0123456789ABCDEF", 16, 0644), 0);
        CHECK_EQ(chmod(log, 0), 0);
        CHECK_EQ(pion_fs_ops_rotate_in_place(L(log), 10, 4), PION_FS_OPS_E_PERMISSION);
        CHECK_EQ(chmod(log, 0644), 0);
    }
    join(buf, sizeof buf, d, "missing.log");
    CHECK_EQ(pion_fs_ops_rotate_in_place(L(buf), 10, 4), 0);

    // P1-6: the umask never narrows an explicit mode (atomic writes, both flavours).
    mode_t old = umask(0277);
    CHECK_EQ(pion_fs_ops_write_atomic_under(L(d), L("atomic.md"), (const uint8_t *)"x", 1, 0644, 1), 0);
    CHECK_EQ(pion_fs_ops_write_atomic_under(L(d), L("private.md"), (const uint8_t *)"x", 1, 0, 1), 0);
    join(buf, sizeof buf, d, "whole.bin");
    CHECK_EQ(pion_fs_ops_write_file_atomic(L(buf), (const uint8_t *)"x", 1, 0640, 0), 0);
    umask(old);
    uint32_t mode = 0;
    join(buf, sizeof buf, d, "atomic.md");
    CHECK_EQ(stat_kind(buf, 0, NULL, &mode), PION_FS_OPS_KIND_FILE);
    CHECK_EQ(mode, 0644);
    join(buf, sizeof buf, d, "private.md");
    CHECK_EQ(stat_kind(buf, 0, NULL, &mode), PION_FS_OPS_KIND_FILE);
    CHECK_EQ(mode, 0600);
    join(buf, sizeof buf, d, "whole.bin");
    CHECK_EQ(stat_kind(buf, 0, NULL, &mode), PION_FS_OPS_KIND_FILE);
    CHECK_EQ(mode, 0640);

    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
    CHECK_EQ(pion_fs_ops_remove(L(out), 1), 0);
}

static void test_messages_and_handles_table(void) {
    int64_t n = 0;
    char *m = (char *)pion_fs_ops_strerror(PION_FS_OPS_E_BAD_HANDLE, &n);
    CHECK(m != NULL && n > 0 && strstr(m, "handle") != NULL);
    pion_fs_ops_free(m);
    m = (char *)pion_fs_ops_strerror(PION_FS_OPS_E_OS_BASE - ENOSPC, &n);
    CHECK(m != NULL && strstr(m, "os error") != NULL);
    pion_fs_ops_free(m);
    CHECK(pion_fs_ops_monotonic_ns() > 0);
    // The wall clock counts nanoseconds from the Unix epoch: it agrees with time() to the second.
    int64_t before = (int64_t)time(NULL);
    int64_t wall = pion_fs_ops_unix_time_ns();
    int64_t after = (int64_t)time(NULL);
    CHECK(wall / 1000000000 >= before - 1 && wall / 1000000000 <= after + 1);
    CHECK_EQ(pion_fs_ops_test_unix_ns_of_clock(9999), 0); // no such clock
    static const struct { int64_t sec, nsec, want; } posix[] = {
        {0, 0, 0}, {0, 1, 1}, {0, 999999999, 999999999}, {1, 0, 1000000000}, {-1, 999999999, -1}, {-1, 0, -1000000000},
        {9223372036, 854775806, INT64_MAX - 1}, {9223372036, 854775807, INT64_MAX}, {9223372036, 854775808, INT64_MAX},
        {9223372037, 0, INT64_MAX}, {INT64_MAX, 999999999, INT64_MAX},
        {-9223372037, 145224193, INT64_MIN + 1}, {-9223372037, 145224192, INT64_MIN}, {-9223372037, 145224191, INT64_MIN},
        {-9223372038, 999999999, INT64_MIN}, {INT64_MIN, 0, INT64_MIN},
        {5, -1, 5000000000}, {5, 1000000000, 5999999999}, // not a valid tv_nsec: clamped
    };
    for (size_t i = 0; i < sizeof posix / sizeof posix[0]; i++) {
        CHECK_EQ(pion_fs_ops_test_unix_ns_from_timespec(posix[i].sec, posix[i].nsec), posix[i].want);
    }
    const uint64_t epoch = 116444736000000000u, most = 92233720368547758u; // ticks of 100 ns
    const struct { uint64_t ticks; int64_t want; } windows[] = {
        {epoch, 0}, {epoch + 1, 100}, {epoch - 1, -100}, {epoch + 17000000000000000u, 1700000000000000000},
        {epoch + most, INT64_MAX - 7}, {epoch + most + 1, INT64_MAX}, {UINT64_MAX, INT64_MAX},
        {epoch - most, INT64_MIN + 8}, {epoch - most - 1, INT64_MIN}, {0, INT64_MIN},
    };
    for (size_t i = 0; i < sizeof windows / sizeof windows[0]; i++) {
        CHECK_EQ(pion_fs_ops_test_unix_ns_from_filetime(windows[i].ticks), windows[i].want);
    }
    // Many handles open at once, all distinct, all closable.
    char d[600], f[700];
    tmpdir(d, sizeof d);
    join(f, sizeof f, d, "h.bin");
    CHECK_EQ(write_plain(f, "x", 1, 0644), 0);
    int64_t hs[200];
    int64_t sz = 0;
    for (int i = 0; i < 200; i++) {
        hs[i] = pion_fs_ops_open_ro(L(f), 1, &sz);
        CHECK(hs[i] > 0);
    }
    for (int i = 0; i < 200; i++) {
        CHECK_EQ(pion_fs_ops_file_close(hs[i]), 0);
    }
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
}

// ---- v0.2.0: user directories, environment expansion, writability probe ----------------------

// The result of a (ptr, out_len, out_status) call as a NUL-terminated string compared with `want`
// (NULL: expect failure with status `want_st`).
static int str_result_eq(char *p, int64_t n, int32_t st, const char *want, int32_t want_st) {
    int ok;
    if (want == NULL) {
        ok = p == NULL && st == want_st;
    } else {
        ok = p != NULL && st == 0 && (size_t)n == strlen(want) && memcmp(p, want, (size_t)n) == 0 && p[n] == 0;
    }
    if (!ok) {
        fprintf(stderr, "  got %s%.*s%s (status %d), want %s (status %d)\n", p ? "\"" : "", p ? (int)n : 4,
                p ? p : "NULL", p ? "\"" : "", (int)st, want ? want : "NULL", (int)want_st);
    }
    pion_fs_ops_free(p);
    return ok;
}

static int known_eq(int32_t which, const char *want, int32_t want_st) {
    int64_t n = -1;
    int32_t st = 1;
    char *p = (char *)pion_fs_ops_known_dir(which, &n, &st);
    return str_result_eq(p, n, st, want, want_st);
}

static int home_eq(const char *want) {
    int64_t n = -1;
    int32_t st = 1;
    char *p = (char *)pion_fs_ops_home_dir(&n, &st);
    return str_result_eq(p, n, st, want, 0);
}

static void save_env(const char *name, char **slot) {
    const char *v = getenv(name);
    *slot = v != NULL ? strdup(v) : NULL;
}

static void restore_env(const char *name, char *saved) {
    if (saved != NULL) {
        setenv(name, saved, 1);
        free(saved);
    } else {
        unsetenv(name);
    }
}

static int count_entries(const char *dir) {
    int64_t n = 0;
    int32_t st = -1;
    void *p = pion_fs_ops_read_dir(L(dir), 0, &n, &st);
    if (p == NULL || st != 0) {
        return -1;
    }
    int count = 0;
    for (int64_t at = 0; at + PION_FS_OPS_DIRENT_HEADER <= n;) {
        int32_t nl = 0;
        memcpy(&nl, (char *)p + at, 4);
        at += PION_FS_OPS_DIRENT_HEADER + nl + 1;
        count++;
    }
    pion_fs_ops_free(p);
    return count;
}

static void test_user_dirs(void) {
    static const char *names[] = {"HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_CONFIG_HOME", "TMPDIR"};
    char *saved[5];
    for (int i = 0; i < 5; i++) {
        save_env(names[i], &saved[i]);
    }
    char d[600], h[700], want[900], cfg[800], dirs[900];
    tmpdir(d, sizeof d);
    join(h, sizeof h, d, "home");

    // HOME: absolute, trailing separators dropped.
    cat3(want, sizeof want, h, "//", "");
    setenv("HOME", want, 1);
    CHECK(home_eq(h));
    setenv("HOME", "/", 1);
    CHECK(home_eq("/"));
    // A relative or empty HOME, or none at all, falls back to the passwd entry (getpwuid_r).
    struct passwd *pw = getpwuid(geteuid());
    if (pw != NULL && pw->pw_dir != NULL && pw->pw_dir[0] == '/') {
        char pwd_home[600];
        size_t pn = strlen(pw->pw_dir);
        while (pn > 1 && pw->pw_dir[pn - 1] == '/') {
            pn--;
        }
        if (pn < sizeof pwd_home) {
            memcpy(pwd_home, pw->pw_dir, pn);
            pwd_home[pn] = 0;
            setenv("HOME", "relative/home", 1);
            CHECK(home_eq(pwd_home));
            setenv("HOME", "", 1);
            CHECK(home_eq(pwd_home));
            unsetenv("HOME");
            CHECK(home_eq(pwd_home));
            CHECK(known_eq(PION_FS_OPS_DIR_HOME, pwd_home, 0));
        }
    }

    setenv("HOME", h, 1);
    unsetenv("XDG_DATA_HOME");
    unsetenv("XDG_CACHE_HOME");
    unsetenv("XDG_CONFIG_HOME");
    CHECK(known_eq(PION_FS_OPS_DIR_HOME, h, 0));
#if defined(__APPLE__)
    join(want, sizeof want, h, "Library/Application Support");
    CHECK(known_eq(PION_FS_OPS_DIR_DATA, want, 0));
    CHECK(known_eq(PION_FS_OPS_DIR_CONFIG, want, 0));
    join(want, sizeof want, h, "Library/Caches");
    CHECK(known_eq(PION_FS_OPS_DIR_CACHE, want, 0));
    join(want, sizeof want, h, "Downloads");
    CHECK(known_eq(PION_FS_OPS_DIR_DOWNLOADS, want, 0));
    (void)cfg;
    (void)dirs;
#else
    join(want, sizeof want, h, ".local/share");
    CHECK(known_eq(PION_FS_OPS_DIR_DATA, want, 0));
    join(want, sizeof want, h, ".cache");
    CHECK(known_eq(PION_FS_OPS_DIR_CACHE, want, 0));
    join(want, sizeof want, h, ".config");
    CHECK(known_eq(PION_FS_OPS_DIR_CONFIG, want, 0));
    join(want, sizeof want, h, "Downloads");
    CHECK(known_eq(PION_FS_OPS_DIR_DOWNLOADS, want, 0)); // no user-dirs.dirs

    // Absolute XDG values win (trailing separators dropped); relative ones are ignored.
    setenv("XDG_DATA_HOME", "/xdg/data/", 1);
    CHECK(known_eq(PION_FS_OPS_DIR_DATA, "/xdg/data", 0));
    setenv("XDG_CACHE_HOME", "rel/cache", 1);
    join(want, sizeof want, h, ".cache");
    CHECK(known_eq(PION_FS_OPS_DIR_CACHE, want, 0));
    setenv("XDG_CACHE_HOME", "/xdg/cache", 1);
    CHECK(known_eq(PION_FS_OPS_DIR_CACHE, "/xdg/cache", 0));

    // Downloads from user-dirs.dirs under the config directory.
    join(cfg, sizeof cfg, d, "cfg");
    CHECK_EQ(pion_fs_ops_mkdir(L(cfg), 0700, 1), 0);
    setenv("XDG_CONFIG_HOME", cfg, 1);
    CHECK(known_eq(PION_FS_OPS_DIR_CONFIG, cfg, 0));
    join(dirs, sizeof dirs, cfg, "user-dirs.dirs");
    const char *f1 = "# comment\nXDG_DESKTOP_DIR=\"$HOME/Desktop\"\n  XDG_DOWNLOAD_DIR=\"$HOME/My \\\"Dl\\\"/\"\n";
    CHECK_EQ(write_plain(dirs, f1, strlen(f1), 0600), 0);
    cat3(want, sizeof want, h, "/My \"Dl\"", "");
    CHECK(known_eq(PION_FS_OPS_DIR_DOWNLOADS, want, 0));
    const char *f2 = "XDG_DOWNLOAD_DIR=\"/srv/downloads\"\n";
    CHECK_EQ(write_plain(dirs, f2, strlen(f2), 0600), 0);
    CHECK(known_eq(PION_FS_OPS_DIR_DOWNLOADS, "/srv/downloads", 0));
    const char *f3 = "XDG_DOWNLOAD_DIR=\"$HOME\"\n"; // disabled: the default
    CHECK_EQ(write_plain(dirs, f3, strlen(f3), 0600), 0);
    join(want, sizeof want, h, "Downloads");
    CHECK(known_eq(PION_FS_OPS_DIR_DOWNLOADS, want, 0));
    const char *f4 = "XDG_DOWNLOAD_DIR=\"relative/dl\"\n"; // not a usable value: the default
    CHECK_EQ(write_plain(dirs, f4, strlen(f4), 0600), 0);
    CHECK(known_eq(PION_FS_OPS_DIR_DOWNLOADS, want, 0));
#endif

    // Temp: an absolute TMPDIR, else the platform default.
    setenv("TMPDIR", "/var/tmp/x//", 1);
    CHECK(known_eq(PION_FS_OPS_DIR_TEMP, "/var/tmp/x", 0));
    setenv("TMPDIR", "relative", 1);
#if defined(__APPLE__)
    {
        int64_t n = 0;
        int32_t st = -1;
        char *p = (char *)pion_fs_ops_known_dir(PION_FS_OPS_DIR_TEMP, &n, &st);
        CHECK(p != NULL && st == 0 && n > 0 && p[0] == '/');
        pion_fs_ops_free(p);
    }
#else
    CHECK(known_eq(PION_FS_OPS_DIR_TEMP, "/tmp", 0));
#endif
    CHECK(known_eq(-1, NULL, PION_FS_OPS_E_INVALID_INPUT));
    CHECK(known_eq(6, NULL, PION_FS_OPS_E_INVALID_INPUT));

    for (int i = 0; i < 5; i++) {
        restore_env(names[i], saved[i]);
    }
}

static void test_expand_env(void) {
    // POSIX: no expansion, byte-for-byte identity (including what would be Windows syntax).
    static const char *inputs[] = {"%USERPROFILE%\\AppData", "$HOME/x", "~/x", "plain"};
    for (size_t i = 0; i < sizeof inputs / sizeof inputs[0]; i++) {
        int64_t n = -1;
        int32_t st = 1;
        char *p = (char *)pion_fs_ops_expand_env(L(inputs[i]), &n, &st);
        CHECK(str_result_eq(p, n, st, inputs[i], 0));
    }
    int64_t n = -1;
    int32_t st = 1;
    char *p = (char *)pion_fs_ops_expand_env("", 0, &n, &st);
    CHECK(str_result_eq(p, n, st, "", 0));
    p = (char *)pion_fs_ops_expand_env("a\0b", 3, &n, &st);
    CHECK(str_result_eq(p, n, st, NULL, PION_FS_OPS_E_INVALID_INPUT));
    p = (char *)pion_fs_ops_expand_env(NULL, 0, &n, &st);
    CHECK(str_result_eq(p, n, st, NULL, PION_FS_OPS_E_INVALID_INPUT));
}

typedef struct probe_arg {
    const char *dir;
    int bad;
} probe_arg_t;

static void *probe_worker(void *p) {
    probe_arg_t *a = (probe_arg_t *)p;
    for (int i = 0; i < 64; i++) {
        if (pion_fs_ops_probe_writable(L(a->dir)) != 0) {
            a->bad++;
        }
    }
    return NULL;
}

static void test_probe_writable(void) {
    char d[600], sub[700], link[700], linkslash[700], file[700], ro[700], missing[700];
    tmpdir(d, sizeof d);
    join(sub, sizeof sub, d, "w");
    CHECK_EQ(pion_fs_ops_mkdir(L(sub), 0700, 0), 0);

    CHECK_EQ(pion_fs_ops_probe_writable(L(sub)), 0);
    CHECK_EQ(count_entries(sub), 0); // zero residue
    cat3(linkslash, sizeof linkslash, sub, "///", "");
    CHECK_EQ(pion_fs_ops_probe_writable(L(linkslash)), 0);
    CHECK_EQ(count_entries(sub), 0);

    // Concurrent probes never collide and leave nothing behind.
    pthread_t th[4];
    probe_arg_t args[4];
    for (int i = 0; i < 4; i++) {
        args[i].dir = sub;
        args[i].bad = 0;
        CHECK_EQ(pthread_create(&th[i], NULL, probe_worker, &args[i]), 0);
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
        CHECK_EQ(args[i].bad, 0);
    }
    CHECK_EQ(count_entries(sub), 0);

    // A link to a writable directory is refused (also with a trailing separator) and the target
    // stays untouched.
    join(link, sizeof link, d, "link");
    CHECK_EQ(symlink(sub, link), 0);
    CHECK_EQ(pion_fs_ops_probe_writable(L(link)), PION_FS_OPS_E_SYMLINK_LOOP);
    cat3(linkslash, sizeof linkslash, link, "/", "");
    CHECK_EQ(pion_fs_ops_probe_writable(L(linkslash)), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(count_entries(sub), 0);

    join(file, sizeof file, d, "file");
    CHECK_EQ(write_plain(file, "x", 1, 0600), 0);
    CHECK_EQ(pion_fs_ops_probe_writable(L(file)), PION_FS_OPS_E_NOT_DIR);
    join(missing, sizeof missing, d, "missing");
    CHECK_EQ(pion_fs_ops_probe_writable(L(missing)), PION_FS_OPS_E_NOT_FOUND);
    CHECK_EQ(pion_fs_ops_probe_writable("", 0), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_probe_writable("a\0b", 3), PION_FS_OPS_E_INVALID_INPUT);

    // A read-only directory: PERMISSION and nothing created (root bypasses mode bits).
    join(ro, sizeof ro, d, "ro");
    CHECK_EQ(pion_fs_ops_mkdir(L(ro), 0700, 0), 0);
    CHECK_EQ(chmod(ro, 0500), 0);
    if (geteuid() != 0) {
        CHECK_EQ(pion_fs_ops_probe_writable(L(ro)), PION_FS_OPS_E_PERMISSION);
    }
    CHECK_EQ(count_entries(ro), 0);
    CHECK_EQ(chmod(ro, 0700), 0);
    CHECK_EQ(count_entries(d), 4); // w, link, file, ro: no probe left anywhere
}

#if defined(PION_FS_OPS_NO_WATCH)
// The fallback of platforms without a watcher (this build has it): told apart from every error of
// a platform that has one, and nothing is left behind.
static void test_watch(void) {
    char d[600];
    tmpdir(d, sizeof d);
    const uint8_t token[4] = {1, 2, 3, 4};
    CHECK_EQ(pion_fs_ops_watch_open(L(d), NULL, 0), PION_FS_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_fs_ops_watch_open(L(d), token, 4), PION_FS_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_fs_ops_watch_open(L(""), NULL, 0), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_watch_open(L(d), NULL, 4), PION_FS_OPS_E_INVALID_INPUT);
    int64_t len = -1;
    int32_t st = 0;
    CHECK(pion_fs_ops_watch_poll(PION_FS_OPS_E_UNSUPPORTED, 0, &len, &st) == NULL);
    CHECK(st == PION_FS_OPS_E_BAD_HANDLE && len == 0);
    CHECK_EQ(pion_fs_ops_watch_wake(PION_FS_OPS_E_UNSUPPORTED), PION_FS_OPS_E_BAD_HANDLE);
    CHECK_EQ(pion_fs_ops_watch_close(PION_FS_OPS_E_UNSUPPORTED), PION_FS_OPS_E_BAD_HANDLE);
}
#else
typedef struct watch_race_arg {
    int64_t handle;
} watch_race_arg_t;

static void *watch_poll_worker(void *arg) {
    watch_race_arg_t *a = (watch_race_arg_t *)arg;
    for (int i = 0; i < 8; i++) {
        int64_t len = 0;
        int32_t st = 0;
        void *p = pion_fs_ops_watch_poll(a->handle, 200, &len, &st);
        if (p != NULL) {
            pion_fs_ops_free(p);
        } else if (st == PION_FS_OPS_E_BAD_HANDLE) {
            break;
        }
    }
    return NULL;
}

static void *watch_close_worker(void *arg) {
    watch_race_arg_t *a = (watch_race_arg_t *)arg;
    struct timespec ts = { 0, 20 * 1000000L };
    nanosleep(&ts, NULL);
    (void)pion_fs_ops_watch_close(a->handle);
    return NULL;
}

static int watch_frame_has_path(const uint8_t *buf, int64_t len, const char *want_rel, int *out_overflow) {
    if (buf == NULL || len < PION_FS_OPS_WATCH_FRAME_HEADER) {
        return 0;
    }
    uint32_t flags = 0, tok_len = 0, count = 0;
    memcpy(&flags, buf + 0, 4);
    memcpy(&tok_len, buf + 4, 4);
    memcpy(&count, buf + 8, 4);
    if (out_overflow && (flags & PION_FS_OPS_WATCH_FLAG_OVERFLOW) != 0) {
        *out_overflow = 1;
    }
    size_t off = (size_t)PION_FS_OPS_WATCH_FRAME_HEADER + (size_t)tok_len;
    for (uint32_t i = 0; i < count; i++) {
        if (off + 8 > (size_t)len) {
            break;
        }
        int32_t plen = 0;
        memcpy(&plen, buf + off + 4, 4);
        off += 8;
        if (plen < 0 || off + (size_t)plen + 1 > (size_t)len) {
            break;
        }
        if (want_rel != NULL && strlen(want_rel) == (size_t)plen && memcmp(buf + off, want_rel, (size_t)plen) == 0) {
            return 1;
        }
        off += (size_t)plen + 1;
    }
    return 0;
}

static void *watch_block_poll_worker(void *arg) {
    watch_race_arg_t *a = (watch_race_arg_t *)arg;
    int64_t len = 0;
    int32_t st = 0;
    void *p = pion_fs_ops_watch_poll(a->handle, 5000, &len, &st);
    if (p != NULL) {
        pion_fs_ops_free(p);
    }
    return NULL;
}

static void test_watch(void) {
    char d[600], real_dir[700], link_dir[700], file_p[700], sub_p[700], nested_p[700];
    tmpdir(d, sizeof d);
    join(real_dir, sizeof real_dir, d, "root");
    join(link_dir, sizeof link_dir, d, "link");
    join(file_p, sizeof file_p, d, "plain.txt");
    CHECK_EQ(pion_fs_ops_mkdir(L(real_dir), 0700, 0), 0);
    CHECK_EQ(write_plain(file_p, "x", 1, 0600), 0);
    CHECK_EQ(pion_fs_ops_symlink(L(real_dir), L(link_dir), 1), 0);

    // Validation & no-follow confinement.
    CHECK_EQ(pion_fs_ops_watch_open(L(link_dir), NULL, 0), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_watch_open(L(file_p), NULL, 0), PION_FS_OPS_E_NOT_DIR);
    CHECK_EQ(pion_fs_ops_watch_open(L(""), NULL, 0), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_watch_open(L(real_dir), NULL, 4), PION_FS_OPS_E_INVALID_INPUT);

    // Handle kind isolation: a File handle is rejected by watch_*, and a Watch handle by file_*.
    int64_t fsz = 0;
    int64_t fh = pion_fs_ops_open_ro(L(file_p), 1, &fsz);
    CHECK(fh > 0);
    int64_t wlen = 0;
    int32_t wst = 0;
    CHECK(pion_fs_ops_watch_poll(fh, 0, &wlen, &wst) == NULL && wst == PION_FS_OPS_E_BAD_HANDLE);
    CHECK_EQ(pion_fs_ops_watch_wake(fh), PION_FS_OPS_E_BAD_HANDLE);
    CHECK_EQ(pion_fs_ops_watch_close(fh), PION_FS_OPS_E_BAD_HANDLE);
    CHECK_EQ(pion_fs_ops_file_close(fh), 0);

    int64_t wh = pion_fs_ops_watch_open(L(real_dir), NULL, 0);
    CHECK(wh > 0);
    CHECK_EQ(pion_fs_ops_file_close(wh), PION_FS_OPS_E_BAD_HANDLE);
    CHECK_EQ(pion_fs_ops_flock_unlock(wh), PION_FS_OPS_E_BAD_HANDLE);

    // Recursive create + write.
    join(sub_p, sizeof sub_p, real_dir, "sub");
    CHECK_EQ(pion_fs_ops_mkdir(L(sub_p), 0700, 0), 0);
    join(nested_p, sizeof nested_p, sub_p, "item.txt");
    CHECK_EQ(write_plain(nested_p, "hello", 5, 0600), 0);

    int found = 0, ov = 0;
    int64_t deadline = pion_fs_ops_monotonic_ns() + 3000LL * 1000000LL;
    while (!found && pion_fs_ops_monotonic_ns() < deadline) {
        int64_t len = 0;
        int32_t st = 0;
        uint8_t *buf = (uint8_t *)pion_fs_ops_watch_poll(wh, 150, &len, &st);
        CHECK(buf != NULL && st == 0);
        if (buf != NULL) {
            if (watch_frame_has_path(buf, len, "sub/item.txt", &ov)) {
                found = 1;
            }
            pion_fs_ops_free(buf);
        }
    }
    CHECK(found);

    // Regression 1 (P2-2): concurrent poll() honors timeout_ms (poll(0) and poll(50) do not block
    // behind an in-flight poll(5000)).
    watch_race_arg_t block_arg = { wh };
    pthread_t blocker;
    CHECK_EQ(pthread_create(&blocker, NULL, watch_block_poll_worker, &block_arg), 0);
    struct timespec pause_ts = { 0, 40 * 1000000L };
    nanosleep(&pause_ts, NULL);
    int64_t t0 = pion_fs_ops_monotonic_ns();
    uint8_t *nb = (uint8_t *)pion_fs_ops_watch_poll(wh, 0, &wlen, &wst);
    int64_t dt0_ms = (pion_fs_ops_monotonic_ns() - t0) / 1000000LL;
    CHECK(nb != NULL && wst == 0 && dt0_ms < 500);
    pion_fs_ops_free(nb);

    int64_t t1 = pion_fs_ops_monotonic_ns();
    uint8_t *tb = (uint8_t *)pion_fs_ops_watch_poll(wh, 50, &wlen, &wst);
    int64_t dt1_ms = (pion_fs_ops_monotonic_ns() - t1) / 1000000LL;
    CHECK(tb != NULL && wst == 0 && dt1_ms < 800);
    pion_fs_ops_free(tb);

    CHECK_EQ(pion_fs_ops_watch_wake(wh), 0);
    pthread_join(blocker, NULL);

    // Regression 2 (P1-2): after an overflow + watch-tree rescan, writes in a nested subdir still
    // deliver events.
    char rdir[700], rdeep[720], rfile[760];
    join(rdir, sizeof rdir, real_dir, "rescan");
    join(rdeep, sizeof rdeep, rdir, "deep");
    CHECK_EQ(pion_fs_ops_mkdir(L(rdeep), 0700, 1), 0);
    CHECK_EQ(pion_fs_ops_test_watch_inject_overflow(wh), 0);
    int saw_ov = 0;
    int64_t ov_deadline = pion_fs_ops_monotonic_ns() + 2000LL * 1000000LL;
    while (!saw_ov && pion_fs_ops_monotonic_ns() < ov_deadline) {
        uint8_t *buf = (uint8_t *)pion_fs_ops_watch_poll(wh, 150, &wlen, &wst);
        CHECK(buf != NULL && wst == 0);
        if (buf != NULL) {
            (void)watch_frame_has_path(buf, wlen, NULL, &saw_ov);
            pion_fs_ops_free(buf);
        }
    }
    CHECK(saw_ov);
    join(rfile, sizeof rfile, rdeep, "after_ov.txt");
    CHECK_EQ(write_plain(rfile, "ok", 2, 0600), 0);
    int found_after_ov = 0;
    int64_t after_deadline = pion_fs_ops_monotonic_ns() + 3000LL * 1000000LL;
    while (!found_after_ov && pion_fs_ops_monotonic_ns() < after_deadline) {
        uint8_t *buf = (uint8_t *)pion_fs_ops_watch_poll(wh, 150, &wlen, &wst);
        CHECK(buf != NULL && wst == 0);
        if (buf != NULL) {
            if (watch_frame_has_path(buf, wlen, "rescan/deep/after_ov.txt", NULL)) {
                found_after_ov = 1;
            }
            pion_fs_ops_free(buf);
        }
    }
    CHECK(found_after_ov);

    // Concurrent poll + concurrent idempotent close race (TSan/ASan stress).
    watch_race_arg_t arg = { wh };
    pthread_t p1, p2, c1, c2;
    CHECK_EQ(pthread_create(&p1, NULL, watch_poll_worker, &arg), 0);
    CHECK_EQ(pthread_create(&p2, NULL, watch_poll_worker, &arg), 0);
    CHECK_EQ(pthread_create(&c1, NULL, watch_close_worker, &arg), 0);
    CHECK_EQ(pthread_create(&c2, NULL, watch_close_worker, &arg), 0);
    pthread_join(p1, NULL);
    pthread_join(p2, NULL);
    pthread_join(c1, NULL);
    pthread_join(c2, NULL);

    CHECK_EQ(pion_fs_ops_watch_close(wh), 0);
    CHECK(pion_fs_ops_watch_poll(wh, 0, &wlen, &wst) == NULL && wst == PION_FS_OPS_E_BAD_HANDLE);
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
}

#endif // PION_FS_OPS_NO_WATCH

// ---- durability, exact times, links and directories under a root (v0.5.0) --------------------

static int64_t dir_syncs_since(int64_t *mark) {
    int64_t now = pion_fs_ops_test_dir_syncs();
    int64_t n = now - *mark;
    *mark = now;
    return n;
}

static void test_exchange_under(void) {
    char d[600], p[700], q[700], link_path[700];
    tmpdir(d, sizeof d);
    const uint8_t *x = (const uint8_t *)"new", *y = (const uint8_t *)"older";
    CHECK_EQ(pion_fs_ops_write_atomic_under(L(d), L("a"), x, 3, 0600, 0), 0);
    CHECK_EQ(pion_fs_ops_write_atomic_under(L(d), L("in/b"), y, 5, 0600, 0), 0);
    join(p, sizeof p, d, "a");
    join(q, sizeof q, d, "in/b");
    int64_t mark = pion_fs_ops_test_dir_syncs();
    int32_t rc = pion_fs_ops_exchange_under(L(d), L("a"), L("in/b"), 1);
    if (rc == 0) {
        CHECK(read_eq(p, "older", 5) && read_eq(q, "new", 3));
        CHECK_EQ(dir_syncs_since(&mark), 2);
        CHECK_EQ(pion_fs_ops_exchange_under(L(d), L("a"), L("in/b"), 0), 0);
        CHECK_EQ(dir_syncs_since(&mark), 0);
    } else {
        CHECK_EQ(rc, PION_FS_OPS_E_UNSUPPORTED);
    }
    CHECK(read_eq(p, "new", 3) && read_eq(q, "older", 5));

    // Whatever says that there is no exchange here is told apart from a failure.
    const int none[] = {EINVAL, ENOSYS, ENOTSUP, EOPNOTSUPP};
    for (size_t i = 0; i < sizeof none / sizeof none[0]; i++) {
        pion_fs_ops_test_fail_next_exchange(none[i]);
        CHECK_EQ(pion_fs_ops_exchange_under(L(d), L("a"), L("in/b"), 1), PION_FS_OPS_E_UNSUPPORTED);
    }
    pion_fs_ops_test_fail_next_exchange(EIO);
    CHECK_EQ(pion_fs_ops_exchange_under(L(d), L("a"), L("in/b"), 1), PION_FS_OPS_E_OS_BASE - EIO);
    CHECK(read_eq(p, "new", 3) && read_eq(q, "older", 5));

    // Only two regular files below the root, and nothing is made on the way.
    CHECK_EQ(pion_fs_ops_exchange_under(L(d), L("a"), L("none"), 1), PION_FS_OPS_E_NOT_FOUND);
    CHECK_EQ(pion_fs_ops_exchange_under(L(d), L("none"), L("a"), 1), PION_FS_OPS_E_NOT_FOUND);
    CHECK_EQ(pion_fs_ops_exchange_under(L(d), L("a"), L("new/dir/b"), 1), PION_FS_OPS_E_NOT_FOUND);
    CHECK_EQ(pion_fs_ops_exchange_under(L(d), L("a"), L("in"), 1), PION_FS_OPS_E_IS_DIR);
    CHECK_EQ(pion_fs_ops_exchange_under(L(d), L("a"), L("../a"), 1), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_exchange_under(L(d), L("/a"), L("in/b"), 1), PION_FS_OPS_E_INVALID_INPUT);
    join(link_path, sizeof link_path, d, "link");
    CHECK_EQ(symlink("in/b", link_path), 0);
    CHECK_EQ(pion_fs_ops_exchange_under(L(d), L("a"), L("link"), 1), PION_FS_OPS_E_SYMLINK_LOOP);
    join(link_path, sizeof link_path, d, "way");
    CHECK_EQ(symlink("in", link_path), 0);
    CHECK_EQ(pion_fs_ops_exchange_under(L(d), L("a"), L("way/b"), 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK(read_eq(p, "new", 3) && read_eq(q, "older", 5));
}

static void test_dir_sync(void) {
    char d[600], p[700];
    tmpdir(d, sizeof d);
    const uint8_t *x = (const uint8_t *)"x";
    int64_t mark = pion_fs_ops_test_dir_syncs();

    // One directory changes: one fsync; without sync_dir none.
    CHECK_EQ(pion_fs_ops_write_atomic_under(L(d), L("a"), x, 1, 0600, 1), 0);
    CHECK_EQ(dir_syncs_since(&mark), 1);
    CHECK_EQ(pion_fs_ops_publish_noreplace_under(L(d), L("a"), L("b"), 1), 0);
    CHECK_EQ(dir_syncs_since(&mark), 1);
    CHECK_EQ(pion_fs_ops_publish_replace_under(L(d), L("b"), L("c"), 1), 0);
    CHECK_EQ(dir_syncs_since(&mark), 1);
    CHECK_EQ(pion_fs_ops_write_atomic_under(L(d), L("e/f/a"), x, 1, 0600, 0), 0);
    CHECK_EQ(pion_fs_ops_publish_noreplace_under(L(d), L("c"), L("g/c"), 0), 0);
    CHECK_EQ(pion_fs_ops_publish_replace_under(L(d), L("g/c"), L("c"), 0), 0);
    CHECK_EQ(dir_syncs_since(&mark), 0);

    // Both ends of a move, and the parent of every directory made on the way (not of one that was there).
    CHECK_EQ(pion_fs_ops_publish_noreplace_under(L(d), L("c"), L("g/c"), 1), 0);
    CHECK_EQ(dir_syncs_since(&mark), 2);
    CHECK_EQ(pion_fs_ops_publish_replace_under(L(d), L("g/c"), L("h/i/c"), 1), 0);
    CHECK_EQ(dir_syncs_since(&mark), 4);
    CHECK_EQ(pion_fs_ops_write_atomic_under(L(d), L("j/k/l"), x, 1, 0600, 1), 0);
    CHECK_EQ(dir_syncs_since(&mark), 3);

    // Nothing happened: nothing to flush.
    CHECK_EQ(pion_fs_ops_publish_noreplace_under(L(d), L("missing"), L("m"), 1), PION_FS_OPS_E_NOT_FOUND);
    CHECK_EQ(pion_fs_ops_publish_noreplace_under(L(d), L("j/k/l"), L("h/i/c"), 1), PION_FS_OPS_E_ALREADY_EXISTS);
    CHECK_EQ(dir_syncs_since(&mark), 0);

    // A storage error is told though the move happened; what the filesystem cannot do is ignored.
    pion_fs_ops_test_fail_next_sync(EIO, 0);
    CHECK_EQ(pion_fs_ops_publish_noreplace_under(L(d), L("j/k/l"), L("moved"), 1), PION_FS_OPS_E_OS_BASE - EIO);
    join(p, sizeof p, d, "moved");
    CHECK(read_eq(p, "x", 1));
    pion_fs_ops_test_fail_next_sync(EINVAL, 0);
    CHECK_EQ(pion_fs_ops_publish_replace_under(L(d), L("moved"), L("again"), 1), 0);
    pion_fs_ops_test_fail_next_sync(EIO, 0);
    CHECK_EQ(pion_fs_ops_write_atomic_under(L(d), L("again"), x, 1, 0600, 1), PION_FS_OPS_E_OS_BASE - EIO);
    pion_fs_ops_test_fail_next_sync(EIO, 0);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(d), L("n/o"), 0, 1, 1), PION_FS_OPS_E_OS_BASE - EIO);

    // The flush by itself: the root, a directory below it, and no silent success.
    mark = pion_fs_ops_test_dir_syncs();
    CHECK_EQ(pion_fs_ops_sync_dir_under(L(d), L(""), 0), 0);
    CHECK_EQ(pion_fs_ops_sync_dir_under(L(d), L("."), 0), 0);
    CHECK_EQ(pion_fs_ops_sync_dir_under(L(d), L("h/i"), 0), 0);
    CHECK_EQ(pion_fs_ops_sync_dir_under(L(d), L("h/i/"), 0), 0);
    CHECK_EQ(dir_syncs_since(&mark), 4);
    pion_fs_ops_test_fail_next_sync(EINVAL, 0);
    CHECK_EQ(pion_fs_ops_sync_dir_under(L(d), L("h"), 0), PION_FS_OPS_E_UNSUPPORTED);
    pion_fs_ops_test_fail_next_sync(EIO, 0);
    CHECK_EQ(pion_fs_ops_sync_dir_under(L(d), L("h"), 0), PION_FS_OPS_E_OS_BASE - EIO);
    CHECK_EQ(pion_fs_ops_sync_dir_under(L(d), L("again"), 0), PION_FS_OPS_E_NOT_DIR);
    CHECK_EQ(pion_fs_ops_sync_dir_under(L(d), L("missing"), 0), PION_FS_OPS_E_NOT_FOUND);
    CHECK_EQ(pion_fs_ops_sync_dir_under(L(d), L("../x"), 0), PION_FS_OPS_E_INVALID_INPUT);
    join(p, sizeof p, d, "link");
    CHECK_EQ(symlink("h", p), 0);
    CHECK_EQ(pion_fs_ops_sync_dir_under(L(d), L("link"), 0), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_sync_dir_under(L(d), L("link/i"), 0), PION_FS_OPS_E_SYMLINK_LOOP);
}

static void test_full_sync(void) {
    char d[600], p[700];
    tmpdir(d, sizeof d);
    join(p, sizeof p, d, "f");
    int64_t before = pion_fs_ops_test_full_syncs();
    int64_t h = pion_fs_ops_create_excl_open_under(L(d), L("f"), 0600);
    CHECK(h > 0);
    CHECK_EQ(pion_fs_ops_file_pwrite(h, (const uint8_t *)"data", 4, 0), 0);
    CHECK_EQ(pion_fs_ops_file_fsync(h), 0);
    CHECK_EQ(pion_fs_ops_test_full_syncs(), before); // a plain fsync is not one
#if defined(__APPLE__)
    // (a share or a memory disk under TMPDIR may refuse it: then as the system says)
    int fd = open(p, O_RDONLY);
    int32_t want = fcntl(fd, F_FULLFSYNC) != -1 ? 0 : PION_FS_OPS_E_UNSUPPORTED;
    close(fd);
#else
    int32_t want = 0;
#endif
    CHECK_EQ(pion_fs_ops_file_full_fsync(h), want);
    CHECK_EQ(pion_fs_ops_sync_dir_under(L(d), L(""), 1), want);
    int64_t ro = pion_fs_ops_open_ro(L(p), 1, NULL);
    CHECK_EQ(pion_fs_ops_file_full_fsync(ro), want);
    CHECK_EQ(pion_fs_ops_test_full_syncs(), want == 0 ? before + 3 : before);
    // Refused by the filesystem: said so, with nothing weaker in its place.
    const int none[] = {ENOTSUP, EINVAL, ENOTTY, ENOSYS};
    for (size_t i = 0; i < sizeof none / sizeof none[0]; i++) {
        pion_fs_ops_test_fail_next_sync(0, none[i]);
        CHECK_EQ(pion_fs_ops_file_full_fsync(h), PION_FS_OPS_E_UNSUPPORTED);
    }
    pion_fs_ops_test_fail_next_sync(0, EIO);
    CHECK_EQ(pion_fs_ops_file_full_fsync(h), PION_FS_OPS_E_OS_BASE - EIO);
    pion_fs_ops_test_fail_next_sync(0, ENOTSUP);
    CHECK_EQ(pion_fs_ops_sync_dir_under(L(d), L(""), 1), PION_FS_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_fs_ops_file_close(ro), 0);
    CHECK_EQ(pion_fs_ops_file_close(h), 0);
    CHECK_EQ(pion_fs_ops_file_full_fsync(h), PION_FS_OPS_E_BAD_HANDLE);
    CHECK_EQ(pion_fs_ops_file_full_fsync(0), PION_FS_OPS_E_BAD_HANDLE);
}

// The modification time of `p` itself in nanoseconds.
static int64_t mtime_ns_of(const char *p) {
    struct stat st;
    if (lstat(p, &st) != 0) {
        return INT64_MIN;
    }
#if defined(__APPLE__)
    return (int64_t)st.st_mtimespec.tv_sec * 1000000000LL + st.st_mtimespec.tv_nsec;
#else
    return (int64_t)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
#endif
}

// Mode (0) and nanoseconds (1) out of the record, at any address.
static int64_t meta_at(const uint8_t *raw, int i) {
    int64_t v;
    memcpy(&v, raw + 8 * i, 8);
    return v;
}

static char g_swap_name[700], g_swap_away[700], g_swap_with[700];
static int g_swap_link;

static void swap_name(void) {
    CHECK_EQ(rename(g_swap_name, g_swap_away), 0);
    CHECK_EQ(g_swap_link ? symlink(g_swap_with, g_swap_name) : link(g_swap_with, g_swap_name), 0);
}

// A file its owner may not open, whose name comes to mean another one halfway.
static void test_set_meta_swapped(void) {
    char d[600], victim[700];
    tmpdir(d, sizeof d);
    join(g_swap_name, sizeof g_swap_name, d, "f");
    join(g_swap_away, sizeof g_swap_away, d, "away");
    join(victim, sizeof victim, d, "victim");
    memcpy(g_swap_with, victim, sizeof victim);
    CHECK_EQ(write_plain(victim, "v", 1, 0640), 0);
    int64_t was = mtime_ns_of(victim);
    const int32_t modes[] = {0600, 0200, -1};
    uint8_t raw[17];
    struct stat st;
    for (int32_t flags = 1; flags <= 3; flags += 2) {
        for (size_t i = 0; i < 3; i++) {
            CHECK_EQ(write_plain(g_swap_name, "x", 1, 0600), 0);
            CHECK_EQ(chmod(g_swap_name, 0), 0);
            pion_fs_ops_test_set_meta(flags, NULL); // undisturbed, each way gives the same
            CHECK_EQ(pion_fs_ops_set_meta_under(L(d), L("f"), modes[i], 9000000001LL, raw + 1), 0);
            CHECK_EQ(meta_at(raw + 1, 0), modes[i] < 0 ? 0 : modes[i]);
            CHECK_EQ(meta_at(raw + 1, 1), 9000000001LL);
            CHECK_EQ(mtime_ns_of(g_swap_name), 9000000001LL);
            CHECK_EQ(chmod(g_swap_name, 0), 0);

            g_swap_link = 1;
            pion_fs_ops_test_set_meta(flags, swap_name);
            int32_t rc = pion_fs_ops_set_meta_under(L(d), L("f"), modes[i], 9000000002LL, raw + 1);
            pion_fs_ops_test_set_meta(0, NULL);
            CHECK_EQ(stat(victim, &st), 0);
            CHECK_EQ(st.st_mode & 07777, 0640); // never through the link
            CHECK_EQ(mtime_ns_of(victim), was);
#if defined(__linux__)
            if (flags == 1) { // the file looked at is the file changed
                CHECK_EQ(rc, 0);
                CHECK_EQ(meta_at(raw + 1, 1), 9000000002LL);
                CHECK_EQ(mtime_ns_of(g_swap_away), 9000000002LL);
            } else
#endif
            {
                CHECK_EQ(rc, PION_FS_OPS_E_SYMLINK_LOOP);
                CHECK_EQ(mtime_ns_of(g_swap_away), 9000000001LL);
            }
            CHECK_EQ(unlink(g_swap_name), 0);
            CHECK_EQ(rename(g_swap_away, g_swap_name), 0);
            CHECK_EQ(unlink(g_swap_name), 0);
        }
    }
    // By name another regular file is told apart as well.
    for (size_t i = 0; i < 3; i++) {
        CHECK_EQ(write_plain(g_swap_name, "x", 1, 0600), 0);
        g_swap_link = 0;
        pion_fs_ops_test_set_meta(3, swap_name);
        CHECK_EQ(pion_fs_ops_set_meta_under(L(d), L("f"), modes[i], 9000000003LL, raw + 1), PION_FS_OPS_E_SYMLINK_LOOP);
        pion_fs_ops_test_set_meta(0, NULL);
        CHECK_EQ(unlink(g_swap_name), 0);
        CHECK_EQ(unlink(g_swap_away), 0);
    }
    // What is no file or directory is refused on each way.
    char ln[700], fifo[700];
    join(ln, sizeof ln, d, "ln");
    join(fifo, sizeof fifo, d, "fifo");
    CHECK_EQ(symlink("victim", ln), 0);
    CHECK_EQ(mkfifo(fifo, 0600), 0);
    for (int32_t flags = 1; flags <= 3; flags += 2) {
        pion_fs_ops_test_set_meta(flags, NULL);
        CHECK_EQ(pion_fs_ops_set_meta_under(L(d), L("ln"), 0600, 1, raw + 1), PION_FS_OPS_E_SYMLINK_LOOP);
        CHECK_EQ(pion_fs_ops_set_meta_under(L(d), L("fifo"), 0600, 1, raw + 1), PION_FS_OPS_E_NOT_REGULAR);
        CHECK_EQ(pion_fs_ops_set_meta_under(L(d), L("none"), 0600, 1, raw + 1), PION_FS_OPS_E_NOT_FOUND);
    }
    pion_fs_ops_test_set_meta(0, NULL);
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
}

static void test_set_meta_under(void) {
    char d[600], f[700], sub[700], ln[700], out_f[700];
    tmpdir(d, sizeof d);
    join(f, sizeof f, d, "f");
    join(sub, sizeof sub, d, "sub");
    join(ln, sizeof ln, d, "ln");
    CHECK_EQ(write_plain(f, "x", 1, 0644), 0);
    CHECK_EQ(mkdir(sub, 0755), 0);
    CHECK_EQ(symlink("f", ln), 0);
    struct stat before;
    CHECK_EQ(stat(f, &before), 0);

    // Read back to the nanosecond where a double of milliseconds cannot follow (beyond 2^53 ns).
    const int64_t times[] = {1798208146463016789LL, 1700000000000000001LL, 999999999LL, 1LL, 0LL, -1LL, -1500000001LL};
    int exact = 1;
    for (size_t i = 0; i < sizeof times / sizeof times[0]; i++) {
        uint8_t raw[17];
        CHECK_EQ(pion_fs_ops_set_meta_under(L(d), L("f"), 0640, times[i], raw + 1), 0);
        CHECK_EQ(meta_at(raw + 1, 0), 0640);
        CHECK_EQ(meta_at(raw + 1, 1), mtime_ns_of(f)); // what it says is what is there
        exact = exact && meta_at(raw + 1, 1) == times[i];
    }
#if defined(__APPLE__) || defined(__linux__)
    CHECK(exact); // APFS, ext4, tmpfs, overlayfs, XFS, Btrfs
#endif
    struct stat after;
    CHECK_EQ(stat(f, &after), 0);
    CHECK_EQ(after.st_atime, before.st_atime);

    uint8_t raw[17];
    CHECK_EQ(pion_fs_ops_set_meta_under(L(d), L("f"), -1, 5000000000LL, raw + 1), 0); // the mode stays
    CHECK(meta_at(raw + 1, 0) == 0640 && meta_at(raw + 1, 1) == 5000000000LL);
    CHECK_EQ(pion_fs_ops_set_meta_under(L(d), L("sub"), 0700, 7000000000LL, raw + 1), 0);
    CHECK(meta_at(raw + 1, 0) == 0700 && meta_at(raw + 1, 1) == 7000000000LL && mtime_ns_of(sub) == 7000000000LL);
    // Its owner may not open it, but change it.
    CHECK_EQ(pion_fs_ops_set_meta_under(L(d), L("f"), 0, 8000000001LL, raw + 1), 0);
    CHECK(meta_at(raw + 1, 0) == 0 && meta_at(raw + 1, 1) == 8000000001LL);
    CHECK_EQ(pion_fs_ops_set_meta_under(L(d), L("f"), 0200, 8000000002LL, raw + 1), 0);
    CHECK(meta_at(raw + 1, 0) == 0200 && meta_at(raw + 1, 1) == 8000000002LL);
    CHECK_EQ(pion_fs_ops_set_meta_under(L(d), L("f"), 0600, 8000000003LL, raw + 1), 0);
    CHECK(meta_at(raw + 1, 0) == 0600 && meta_at(raw + 1, 1) == 8000000003LL && mtime_ns_of(f) == 8000000003LL);

    // Never through a link, and nothing outside.
    CHECK_EQ(pion_fs_ops_set_meta_under(L(d), L("ln"), 0777, 1, raw + 1), PION_FS_OPS_E_SYMLINK_LOOP);
    cat3(out_f, sizeof out_f, d, "_outside", "");
    CHECK_EQ(mkdir(out_f, 0755), 0);
    char way[700], victim[700];
    join(way, sizeof way, d, "way");
    CHECK_EQ(symlink(out_f, way), 0);
    join(victim, sizeof victim, out_f, "v");
    CHECK_EQ(write_plain(victim, "v", 1, 0600), 0);
    int64_t was = mtime_ns_of(victim);
    CHECK_EQ(pion_fs_ops_set_meta_under(L(d), L("way/v"), 0777, 1, raw + 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_set_meta_under(L(d), L("../v"), 0777, 1, raw + 1), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(mtime_ns_of(victim), was);
    CHECK_EQ(mtime_ns_of(f), 8000000003LL);
    char fifo[700];
    join(fifo, sizeof fifo, d, "fifo");
    CHECK_EQ(mkfifo(fifo, 0600), 0);
    CHECK_EQ(pion_fs_ops_set_meta_under(L(d), L("fifo"), 0600, 1, raw + 1), PION_FS_OPS_E_NOT_REGULAR);
    CHECK_EQ(pion_fs_ops_set_meta_under(L(d), L("none"), 0600, 1, raw + 1), PION_FS_OPS_E_NOT_FOUND);
    CHECK_EQ(pion_fs_ops_set_meta_under(L(d), L("f"), 010000, 1, raw + 1), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_set_meta_under(L(d), L("f"), -2, 1, raw + 1), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_set_meta_under(L(d), L("f"), 0600, 1, NULL), PION_FS_OPS_E_INVALID_INPUT);

    // By path: both times, a link followed or not.
    CHECK_EQ(pion_fs_ops_utimes_ns(L(ln), 1600000000123456789LL, 1600000000987654321LL, 0), 0);
    CHECK_EQ(mtime_ns_of(f), 1600000000987654321LL);
    CHECK_EQ(stat(f, &after), 0);
    CHECK_EQ(after.st_atime, 1600000000);
    CHECK_EQ(pion_fs_ops_utimes_ns(L(ln), 1, -999999999LL, 1), 0);
    CHECK_EQ(mtime_ns_of(ln), -999999999LL);
    CHECK_EQ(mtime_ns_of(f), 1600000000987654321LL);
    CHECK_EQ(pion_fs_ops_utimes_ns("a\0b", 3, 1, 1, 0), PION_FS_OPS_E_INVALID_INPUT);
}

static int link_is(const char *root, const char *rel, const char *want) {
    int64_t len = -1;
    int32_t st = -1;
    char *t = (char *)pion_fs_ops_readlink_under(L(root), L(rel), &len, &st);
    int ok = t != NULL && st == 0 && (size_t)len == strlen(want) && memcmp(t, want, (size_t)len) == 0;
    pion_fs_ops_free(t);
    return ok;
}
static int32_t link_error(const char *root, const char *rel) {
    int64_t len = -1;
    int32_t st = 0;
    void *t = pion_fs_ops_readlink_under(L(root), L(rel), &len, &st);
    CHECK(t == NULL && len == 0);
    pion_fs_ops_free(t);
    return st;
}

static void test_publish_dir_noreplace_under(void) {
    char root[600], path[800];
    tmpdir(root, sizeof root);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(root), L("stage/empty"), 0700, 1, 0), 0);
    CHECK_EQ(pion_fs_ops_publish_dir_noreplace_under(L(root), L("stage/empty"), L("out/empty")), 0);
    CHECK_EQ(pion_fs_ops_rmdir_under(L(root), L("stage/empty")), PION_FS_OPS_E_NOT_FOUND);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(root), L("stage/tree/sub"), 0700, 1, 0), 0);
    CHECK_EQ(pion_fs_ops_write_atomic_under(L(root), L("stage/tree/sub/a"), (const uint8_t *)"new", 3, 0600, 0), 0);
    CHECK_EQ(pion_fs_ops_write_atomic_under(L(root), L("out/file"), (const uint8_t *)"old", 3, 0600, 0), 0);
    CHECK_EQ(pion_fs_ops_write_atomic_under(L(root), L("out/full/keep"), (const uint8_t *)"old", 3, 0600, 0), 0);
    CHECK_EQ(pion_fs_ops_symlink_under(L(root), L("empty"), L("out/link"), 1, 0), 0);
    const char *occupied[] = {"out/file", "out/empty", "out/full", "out/link"};
    for (size_t i = 0; i < sizeof occupied / sizeof occupied[0]; ++i) {
        CHECK_EQ(pion_fs_ops_publish_dir_noreplace_under(L(root), L("stage/tree"), L(occupied[i])), PION_FS_OPS_E_ALREADY_EXISTS);
    }
    cat3(path, sizeof path, root, "/", "out/file");
    CHECK(read_eq(path, "old", 3));
    cat3(path, sizeof path, root, "/", "out/full/keep");
    CHECK(read_eq(path, "old", 3));
    CHECK_EQ(pion_fs_ops_rmdir_under(L(root), L("out/empty")), 0);
    CHECK_EQ(pion_fs_ops_publish_dir_noreplace_under(L(root), L("out/file"), L("out/new")), PION_FS_OPS_E_NOT_DIR);
    CHECK_EQ(pion_fs_ops_publish_dir_noreplace_under(L(root), L("out/link"), L("out/new")), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_publish_dir_noreplace_under(L(root), L("stage/tree"), L("out/link/new")), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_publish_dir_noreplace_under(L(root), L("stage/tree"), L("../escape")), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_publish_dir_noreplace_under(L(root), L("stage/tree"), L("out/tree")), 0);
    CHECK_EQ(pion_fs_ops_rmdir_under(L(root), L("stage/tree")), PION_FS_OPS_E_NOT_FOUND);
    cat3(path, sizeof path, root, "/", "out/tree/sub/a");
    CHECK(read_eq(path, "new", 3));
    CHECK_EQ(pion_fs_ops_remove(L(root), 1), 0);
}

static void test_links_and_dirs_under(void) {
    char d[600], outside[700], p[1500];
    tmpdir(d, sizeof d);
    cat3(outside, sizeof outside, d, "_outside", "");
    CHECK_EQ(mkdir(outside, 0755), 0);

    // Targets come back as given, whatever they name; missing parents are made.
    char longest[1000];
    memset(longest, 'a', sizeof longest - 1);
    longest[sizeof longest - 1] = 0;
    const char *targets[] = {"file", "../sibling", "/etc/passwd", "../../../../escape", "a//b/./c", longest};
    for (size_t i = 0; i < sizeof targets / sizeof targets[0]; i++) {
        char rel[32];
        snprintf(rel, sizeof rel, "l/m/%zu", i);
        CHECK_EQ(pion_fs_ops_symlink_under(L(d), L(targets[i]), L(rel), 0, 1), 0);
        CHECK(link_is(d, rel, targets[i]));
    }
    CHECK_EQ(pion_fs_ops_symlink_under(L(d), L("x"), L("l/m/0"), 0, 1), PION_FS_OPS_E_ALREADY_EXISTS);
    CHECK_EQ(pion_fs_ops_symlink_under(L(d), L(""), L("e"), 0, 1), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_symlink_under(L(d), "a\0b", 3, L("e"), 0, 1), PION_FS_OPS_E_INVALID_INPUT);

    // No way out: a link on the way, `..`, an absolute path, a linked root.
    CHECK_EQ(pion_fs_ops_symlink_under(L(d), L(outside), L("way"), 1, 1), 0);
    const char *bad[] = {"../n", "way2/../../n", "/n", "a//n", "./n", "n/.."};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        CHECK_EQ(pion_fs_ops_symlink_under(L(d), L("t"), L(bad[i]), 0, 1), PION_FS_OPS_E_INVALID_INPUT);
        CHECK_EQ(pion_fs_ops_mkdir_under(L(d), L(bad[i]), 0, 1, 1), PION_FS_OPS_E_INVALID_INPUT);
        CHECK_EQ(link_error(d, bad[i]), PION_FS_OPS_E_INVALID_INPUT);
    }
    CHECK_EQ(pion_fs_ops_symlink_under(L(d), L("t"), L("way/n"), 0, 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(d), L("way/n"), 0, 0, 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(d), L("way/n/o"), 0, 1, 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(d), L("way"), 0, 1, 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(d), L("way/"), 0, 1, 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(link_error(d, "way/n"), PION_FS_OPS_E_SYMLINK_LOOP);
    join(p, sizeof p, d, "way");
    CHECK_EQ(pion_fs_ops_mkdir_under(L(p), L("n"), 0, 1, 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_symlink_under(L(p), L("t"), L("n"), 0, 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(link_error(p, "n"), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(rmdir(outside), 0); // still empty

    // readlink of what is no link.
    CHECK_EQ(link_error(d, "l"), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(link_error(d, "none"), PION_FS_OPS_E_NOT_FOUND);

    // One directory: its parent must be there and it must not.
    mode_t mask = umask(022);
    struct stat st;
    CHECK_EQ(pion_fs_ops_mkdir_under(L(d), L("p/q"), 0, 0, 1), PION_FS_OPS_E_NOT_FOUND);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(d), L("p"), 0, 0, 1), 0);
    join(p, sizeof p, d, "p");
    CHECK(stat(p, &st) == 0 && (st.st_mode & 07777) == 0700);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(d), L("p"), 0, 0, 1), PION_FS_OPS_E_ALREADY_EXISTS);
    // With all its parents; there already is fine, unless it is something else.
    CHECK_EQ(pion_fs_ops_mkdir_under(L(d), L("p/q/r/"), 0750, 1, 1), 0);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(d), L("p/q/r"), 0700, 1, 1), 0);
    join(p, sizeof p, d, "p/q");
    CHECK(stat(p, &st) == 0 && (st.st_mode & 07777) == 0755);
    join(p, sizeof p, d, "p/q/r");
    CHECK(stat(p, &st) == 0 && (st.st_mode & 07777) == 0750);
    join(p, sizeof p, d, "file");
    CHECK_EQ(write_plain(p, "x", 1, 0644), 0);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(d), L("file"), 0, 1, 1), PION_FS_OPS_E_NOT_DIR);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(d), L("file/x"), 0, 1, 1), PION_FS_OPS_E_NOT_DIR);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(d), L("z"), 010000, 1, 1), PION_FS_OPS_E_INVALID_INPUT);
    (void)umask(mask);

    // One fsync for each directory that got a name.
    int64_t mark = pion_fs_ops_test_dir_syncs();
    CHECK_EQ(pion_fs_ops_mkdir_under(L(d), L("s/t/u"), 0, 1, 1), 0);
    CHECK_EQ(dir_syncs_since(&mark), 3);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(d), L("s/t/u"), 0, 1, 1), 0);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(d), L("s/v/w"), 0, 1, 0), 0);
    CHECK_EQ(pion_fs_ops_symlink_under(L(d), L("x"), L("s/x/y"), 0, 0), 0);
    CHECK_EQ(dir_syncs_since(&mark), 0);
    CHECK_EQ(pion_fs_ops_symlink_under(L(d), L("x"), L("s/x/z"), 0, 1), 0);
    CHECK_EQ(dir_syncs_since(&mark), 1);
}

// ---- what Windows builds do with paths and codes, checked everywhere -------------------------

static size_t units_of(const char *s, uint16_t *out) {
    size_t n = strlen(s);
    for (size_t i = 0; i < n; i++) {
        out[i] = (uint16_t)(unsigned char)s[i];
    }
    return n;
}

static void test_windows_paths(void) {
    static const struct {
        const char *in, *out;
        const char *root; // the volume part of `out`
    } cases[] = {
        {"C:\\a\\b", "\\\\?\\C:\\a\\b", "\\\\?\\C:\\"},
        {"c:/a/b", "\\\\?\\c:\\a\\b", "\\\\?\\c:\\"},
        {"C:\\", "\\\\?\\C:\\", "\\\\?\\C:\\"},
        {"\\\\server\\share\\x", "\\\\?\\UNC\\server\\share\\x", "\\\\?\\UNC\\server\\share\\"},
        {"//server/share", "\\\\?\\UNC\\server\\share", "\\\\?\\UNC\\server\\share"},
        // Left alone: prefixed already, a device, not absolute.
        {"\\\\?\\C:\\a", "\\\\?\\C:\\a", "\\\\?\\C:\\"},
        {"\\\\?\\UNC\\s\\h\\a", "\\\\?\\UNC\\s\\h\\a", "\\\\?\\UNC\\s\\h\\"},
        {"\\\\?\\Volume{1}\\a", "\\\\?\\Volume{1}\\a", "\\\\?\\Volume{1}\\"},
        {"\\\\.\\NUL", "\\\\.\\NUL", "\\\\.\\NUL"},
        {"C:a", "C:a", "C:"},
        {"\\a\\b", "\\a\\b", "\\"},
        {"a\\b", "a\\b", ""},
        {"", "", ""},
        {"\\\\", "\\\\", "\\\\"},
    };
    uint16_t in[64], out[64 + 6], want[64 + 6], root[64 + 6];
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        size_t n = units_of(cases[i].in, in);
        size_t wn = units_of(cases[i].out, want);
        size_t rn = units_of(cases[i].root, root);
        size_t got = pion_fs_ops_test_verbatim_path(in, n, out);
        CHECK(got <= n + 6);
        CHECK_EQ(got, wn);
        CHECK(got == wn && memcmp(out, want, wn * sizeof *want) == 0);
        CHECK_EQ(pion_fs_ops_test_root_units(want, wn), rn);
        CHECK(memcmp(want, root, rn * sizeof *root) == 0);
        // Once is enough.
        CHECK_EQ(pion_fs_ops_test_verbatim_path(want, wn, out), wn);
    }

    // Far beyond 260 units, and exactly the room promised (ASan watches the end).
    enum { LONG = 5000 };
    uint16_t *lp = (uint16_t *)malloc(LONG * sizeof *lp);
    uint16_t *lo = (uint16_t *)malloc((LONG + 6) * sizeof *lo);
    CHECK(lp != NULL && lo != NULL);
    for (int i = 0; i < LONG; i++) {
        lp[i] = i % 100 == 0 ? '/' : 0x4E2D; // beyond Latin-1 too
    }
    lp[0] = '/';
    lp[1] = '/';
    CHECK_EQ(pion_fs_ops_test_verbatim_path(lp, LONG, lo), LONG + 6);
    CHECK(lo[7] == '\\' && lo[8] == lp[2] && lo[LONG + 5] == lp[LONG - 1]);
    lp[0] = 'D';
    lp[1] = ':';
    lp[2] = '/';
    CHECK_EQ(pion_fs_ops_test_verbatim_path(lp, LONG, lo), LONG + 4);
    CHECK(lo[4] == 'D' && lo[6] == '\\' && lo[104] == '\\' && lo[LONG + 3] == lp[LONG - 1]);
    free(lp);
    free(lo);

    // Trailing separators go, the root's own stays.
    static const struct {
        const char *in;
        size_t n;
    } trims[] = {
        {"\\\\?\\C:\\", 7}, {"\\\\?\\C:\\a\\", 8}, {"\\\\?\\C:\\a\\\\/", 8}, {"\\\\?\\C:\\a", 8},
        {"\\\\?\\UNC\\s\\h\\", 12}, {"\\\\?\\UNC\\s\\h\\a\\", 13}, {"C:\\", 3}, {"C:\\\\", 3}, {"a\\", 1}, {"", 0}, {"\\", 1},
    };
    for (size_t i = 0; i < sizeof trims / sizeof trims[0]; i++) {
        CHECK_EQ(pion_fs_ops_test_trimmed_units(in, units_of(trims[i].in, in)), trims[i].n);
    }
}

static void test_windows_codes_and_times(void) {
    static const struct {
        uint32_t code;
        int32_t status;
    } codes[] = {
        {32, PION_FS_OPS_E_BUSY},          {33, PION_FS_OPS_E_BUSY},           {5, PION_FS_OPS_E_PERMISSION},
        {19, PION_FS_OPS_E_PERMISSION},    {1314, PION_FS_OPS_E_PERMISSION},   {2, PION_FS_OPS_E_NOT_FOUND},
        {3, PION_FS_OPS_E_NOT_FOUND},      {53, PION_FS_OPS_E_NOT_FOUND},      {123, PION_FS_OPS_E_NOT_FOUND},
        {267, PION_FS_OPS_E_NOT_DIR},      {681, PION_FS_OPS_E_SYMLINK_LOOP},  {1921, PION_FS_OPS_E_SYMLINK_LOOP},
        {80, PION_FS_OPS_E_ALREADY_EXISTS}, {183, PION_FS_OPS_E_ALREADY_EXISTS}, {145, PION_FS_OPS_E_NOT_EMPTY},
        {8, PION_FS_OPS_E_NOMEM},          {14, PION_FS_OPS_E_NOMEM},          {1, PION_FS_OPS_E_UNSUPPORTED},
        {50, PION_FS_OPS_E_UNSUPPORTED},   {112, PION_FS_OPS_E_OS_BASE - 112}, {0, PION_FS_OPS_E_OS_BASE - 1},
        {0x80070020u, PION_FS_OPS_E_OS_BASE - 1},
    };
    for (size_t i = 0; i < sizeof codes / sizeof codes[0]; i++) {
        CHECK_EQ(pion_fs_ops_test_status_of_win(codes[i].code), codes[i].status);
    }

    // Down to 100 ns below, never up, and back again; the ends of Int64 included.
    const int64_t ns[] = {0, 1, 99, 100, -1, -100, -101, 1798208146463016789LL, INT64_MAX, INT64_MIN};
    for (size_t i = 0; i < sizeof ns / sizeof ns[0]; i++) {
        uint64_t ticks = pion_fs_ops_test_filetime_from_unix_ns(ns[i]);
        int64_t back = pion_fs_ops_test_unix_ns_from_filetime(ticks);
        CHECK(back <= ns[i] && (uint64_t)ns[i] - (uint64_t)back < 100);
    }
    CHECK_EQ(pion_fs_ops_test_filetime_from_unix_ns(0), 116444736000000000LL);
    CHECK_EQ(pion_fs_ops_test_filetime_from_unix_ns(-1), 116444735999999999LL);
}

static char g_race_target[800];
static void plant_race_target(void) { (void)write_plain(g_race_target, "RACING", 6, 0644); }

static char g_swap_dir[600];
static char g_swapped_tmp[800];
static void swap_link_tmp(void) {
    g_swapped_tmp[0] = '\0';
    DIR *dp = opendir(g_swap_dir);
    if (dp == NULL) {
        return;
    }
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (strncmp(de->d_name, ".pion-fs-link.", 14) == 0) {
            join(g_swapped_tmp, sizeof g_swapped_tmp, g_swap_dir, de->d_name);
            (void)unlink(g_swapped_tmp);
            (void)write_plain(g_swapped_tmp, "SWAPPED", 7, 0644);
            break;
        }
    }
    closedir(dp);
}

static int count_link_tmps(const char *dir) {
    DIR *dp = opendir(dir);
    if (dp == NULL) {
        return -1;
    }
    int n = 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (strncmp(de->d_name, ".pion-fs-link.", 14) == 0) {
            n++;
        }
    }
    closedir(dp);
    return n;
}

static void test_cross_device_and_link_or_copy(void) {
    // Platform cross-device classification (including anti-collision check for POSIX EEXIST=17 vs
    // Windows ERROR_NOT_SAME_DEVICE=17).
    CHECK_EQ(pion_fs_ops_is_cross_device_status(PION_FS_OPS_E_OS_BASE - EXDEV), 1);
    CHECK_EQ(pion_fs_ops_is_cross_device_status(PION_FS_OPS_E_OS_BASE - EEXIST), 0);
    CHECK_EQ(pion_fs_ops_is_cross_device_status(PION_FS_OPS_E_OS_BASE - 17), 0);
    CHECK_EQ(pion_fs_ops_is_cross_device_status(PION_FS_OPS_E_OS_BASE - EIO), 0);
    CHECK_EQ(pion_fs_ops_is_cross_device_status(PION_FS_OPS_E_OS_BASE - ENOSPC), 0);
    CHECK_EQ(pion_fs_ops_is_cross_device_status(PION_FS_OPS_E_OS_BASE), 0);
    CHECK_EQ(pion_fs_ops_is_cross_device_status(PION_FS_OPS_E_ALREADY_EXISTS), 0);
    CHECK_EQ(pion_fs_ops_is_cross_device_status(PION_FS_OPS_E_NOT_FOUND), 0);
    CHECK_EQ(pion_fs_ops_is_cross_device_status(PION_FS_OPS_E_PERMISSION), 0);
    CHECK_EQ(pion_fs_ops_is_cross_device_status(PION_FS_OPS_E_UNSUPPORTED), 0);
    CHECK_EQ(pion_fs_ops_is_cross_device_status(0), 0);
    CHECK_EQ(pion_fs_ops_is_cross_device_status(INT32_MIN), 0);

    // Windows classification helpers compiled & verified on every platform.
    CHECK_EQ(pion_fs_ops_test_is_cross_device_win(17), 1);  // ERROR_NOT_SAME_DEVICE
    CHECK_EQ(pion_fs_ops_test_is_cross_device_win(18), 0);  // ERROR_NO_MORE_FILES (not POSIX EXDEV)
    CHECK_EQ(pion_fs_ops_test_is_cross_device_win(0), 0);
    CHECK_EQ(pion_fs_ops_test_is_cross_device_win(5), 0);
    CHECK_EQ(pion_fs_ops_test_is_cross_device_win(80), 0);
    CHECK_EQ(pion_fs_ops_test_is_cross_device_win(183), 0);
    CHECK_EQ(pion_fs_ops_test_link_fallback_win(17), 1);    // ERROR_NOT_SAME_DEVICE
    CHECK_EQ(pion_fs_ops_test_link_fallback_win(1), 1);     // ERROR_INVALID_FUNCTION
    CHECK_EQ(pion_fs_ops_test_link_fallback_win(50), 1);    // ERROR_NOT_SUPPORTED
    CHECK_EQ(pion_fs_ops_test_link_fallback_win(1142), 1);  // ERROR_TOO_MANY_LINKS
    CHECK_EQ(pion_fs_ops_test_link_fallback_win(2), 0);     // ERROR_FILE_NOT_FOUND
    CHECK_EQ(pion_fs_ops_test_link_fallback_win(3), 0);     // ERROR_PATH_NOT_FOUND
    CHECK_EQ(pion_fs_ops_test_link_fallback_win(5), 0);     // ERROR_ACCESS_DENIED
    CHECK_EQ(pion_fs_ops_test_link_fallback_win(19), 0);    // ERROR_WRITE_PROTECT
    CHECK_EQ(pion_fs_ops_test_link_fallback_win(32), 0);    // ERROR_SHARING_VIOLATION
    CHECK_EQ(pion_fs_ops_test_link_fallback_win(80), 0);    // ERROR_FILE_EXISTS
    CHECK_EQ(pion_fs_ops_test_link_fallback_win(112), 0);   // ERROR_DISK_FULL
    CHECK_EQ(pion_fs_ops_test_link_fallback_win(183), 0);   // ERROR_ALREADY_EXISTS
    CHECK_EQ(pion_fs_ops_test_link_fallback_win(0), 0);

    char d[600], src[800], big[800], dst[800], sym[800], sub[800], existing[800];
    tmpdir(d, sizeof d);
    join(src, sizeof src, d, "src.bin");
    join(big, sizeof big, d, "big.bin");
    join(dst, sizeof dst, d, "hard.bin");
    join(sym, sizeof sym, d, "sym.bin");
    join(sub, sizeof sub, d, "subdir");
    join(existing, sizeof existing, d, "existing.bin");

    CHECK_EQ(write_plain(src, "hello-link", 10, 0640), 0);
    CHECK_EQ(write_plain(existing, "KEEPME", 6, 0644), 0);
    CHECK_EQ(pion_fs_ops_mkdir(L(sub), 0700, 0), 0);
    CHECK_EQ(pion_fs_ops_symlink(L(src), L(sym), 0), 0);

    // Build a >256 KiB payload to exercise multi-chunk streaming copy.
    enum { BIG_LEN = 300 * 1024 + 17 };
    uint8_t *payload = (uint8_t *)malloc(BIG_LEN);
    CHECK(payload != NULL);
    for (int i = 0; i < BIG_LEN; i++) {
        payload[i] = (uint8_t)((i * 31 + 7) & 0xff);
    }
    CHECK_EQ(pion_fs_ops_write_file_atomic(L(big), payload, BIG_LEN, 0640, 0), 0);

    // 1. Hard link success on same filesystem.
    CHECK_EQ(pion_fs_ops_link_or_copy(L(src), L(dst)), PION_FS_OPS_LINK_HARD);
    struct stat st_src, st_dst;
    CHECK(lstat(src, &st_src) == 0 && lstat(dst, &st_dst) == 0);
    CHECK(st_src.st_dev == st_dst.st_dev && st_src.st_ino == st_dst.st_ino);
    CHECK_EQ((int64_t)st_src.st_nlink, 2);
    CHECK(read_eq(dst, "hello-link", 10));

    // 2. Existing destination is refused without overwriting.
    CHECK_EQ(pion_fs_ops_link_or_copy(L(src), L(existing)), PION_FS_OPS_E_ALREADY_EXISTS);
    CHECK(read_eq(existing, "KEEPME", 6));

    // 3. No-follow / non-regular / missing / invalid input refusals.
    char missing[800], out_no[800];
    join(missing, sizeof missing, d, "no_such_file");
    join(out_no, sizeof out_no, d, "should_not_exist");
    CHECK_EQ(pion_fs_ops_link_or_copy(L(missing), L(out_no)), PION_FS_OPS_E_NOT_FOUND);
    CHECK_EQ(pion_fs_ops_link_or_copy(L(sym), L(out_no)), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_link_or_copy(L(sub), L(out_no)), PION_FS_OPS_E_IS_DIR);
    CHECK_EQ(pion_fs_ops_link_or_copy("", 0, L(out_no)), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_link_or_copy("a\0b", 3, L(out_no)), PION_FS_OPS_E_INVALID_INPUT);
    CHECK(lstat(out_no, &st_dst) != 0 && errno == ENOENT);

    // 4. Every fallback errno falls back to streaming copy + atomic no-replace publish.
    const int fb_errs[] = {EXDEV, EOPNOTSUPP, ENOSYS, EMLINK};
    struct stat st_big;
    CHECK(lstat(big, &st_big) == 0);
    for (size_t i = 0; i < sizeof fb_errs / sizeof fb_errs[0]; i++) {
        char fb_dst[800];
        snprintf(fb_dst, sizeof fb_dst, "%s/fb_%zu.bin", d, i);
        pion_fs_ops_test_fail_next_link(fb_errs[i]);
        CHECK_EQ(pion_fs_ops_link_or_copy(L(big), L(fb_dst)), PION_FS_OPS_LINK_COPY);
        struct stat st_fb;
        CHECK(lstat(fb_dst, &st_fb) == 0);
        CHECK(st_fb.st_ino != st_big.st_ino);
        CHECK_EQ((int64_t)st_fb.st_size, BIG_LEN);
        CHECK_EQ((int)(st_fb.st_mode & 0777), 0640);
        int64_t rn = 0;
        int32_t rst = 0;
        uint8_t *got = (uint8_t *)pion_fs_ops_read_file(L(fb_dst), BIG_LEN, &rn, &rst);
        CHECK(got != NULL && rst == 0 && rn == BIG_LEN && memcmp(got, payload, BIG_LEN) == 0);
        pion_fs_ops_free(got);
        CHECK_EQ(count_link_tmps(d), 0);
    }

    // 5. Fallback refuses existing destination (fast path) and concurrent race right before publish.
    pion_fs_ops_test_fail_next_link(EXDEV);
    CHECK_EQ(pion_fs_ops_link_or_copy(L(src), L(existing)), PION_FS_OPS_E_ALREADY_EXISTS);
    CHECK(read_eq(existing, "KEEPME", 6));
    CHECK_EQ(count_link_tmps(d), 0);

    join(g_race_target, sizeof g_race_target, d, "raced.bin");
    pion_fs_ops_test_fail_next_link(EXDEV);
    pion_fs_ops_test_set_link_before_publish(plant_race_target);
    CHECK_EQ(pion_fs_ops_link_or_copy(L(src), L(g_race_target)), PION_FS_OPS_E_ALREADY_EXISTS);
    CHECK(read_eq(g_race_target, "RACING", 6));
    CHECK_EQ(count_link_tmps(d), 0);

    // 5b. Temp file replaced before publish: refused without publishing or deleting the replacement.
    char swap_dst[800];
    join(swap_dst, sizeof swap_dst, d, "swapped_dst.bin");
    snprintf(g_swap_dir, sizeof g_swap_dir, "%s", d);
    pion_fs_ops_test_fail_next_link(EXDEV);
    pion_fs_ops_test_set_link_before_publish(swap_link_tmp);
    CHECK_EQ(pion_fs_ops_link_or_copy(L(src), L(swap_dst)), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK(lstat(swap_dst, &st_dst) != 0 && errno == ENOENT);
    CHECK(g_swapped_tmp[0] != '\0' && read_eq(g_swapped_tmp, "SWAPPED", 7));
    CHECK_EQ(unlink(g_swapped_tmp), 0);
    CHECK_EQ(count_link_tmps(d), 0);

    // 5c. Fallback publish path (linkat + unlinkat) succeeds and refuses racing overwrite.
    char fbpub_dst[800], fbpub_race[800];
    join(fbpub_dst, sizeof fbpub_dst, d, "fbpub_ok.bin");
    pion_fs_ops_test_fail_next_link(EXDEV);
    pion_fs_ops_test_link_faults(1, 0, 0, 0);
    CHECK_EQ(pion_fs_ops_link_or_copy(L(src), L(fbpub_dst)), PION_FS_OPS_LINK_COPY);
    CHECK(read_eq(fbpub_dst, "hello-link", 10));
    CHECK_EQ(count_link_tmps(d), 0);

    join(fbpub_race, sizeof fbpub_race, d, "fbpub_race.bin");
    snprintf(g_race_target, sizeof g_race_target, "%s", fbpub_race);
    pion_fs_ops_test_fail_next_link(EXDEV);
    pion_fs_ops_test_link_faults(1, 0, 0, 0);
    pion_fs_ops_test_set_link_before_publish(plant_race_target);
    CHECK_EQ(pion_fs_ops_link_or_copy(L(src), L(fbpub_race)), PION_FS_OPS_E_ALREADY_EXISTS);
    CHECK(read_eq(fbpub_race, "RACING", 6));
    CHECK_EQ(count_link_tmps(d), 0);

    // 5c2. Fallback publish path: temp name replaced AFTER linkat commits and BEFORE unlinkat:
    // both the published target and the replacement file are preserved.
    char fbpub_post[800];
    join(fbpub_post, sizeof fbpub_post, d, "fbpub_post_swap.bin");
    snprintf(g_swap_dir, sizeof g_swap_dir, "%s", d);
    pion_fs_ops_test_fail_next_link(EXDEV);
    pion_fs_ops_test_link_faults(1, 0, 0, 0);
    pion_fs_ops_test_set_link_after_commit(swap_link_tmp);
    CHECK_EQ(pion_fs_ops_link_or_copy(L(src), L(fbpub_post)), PION_FS_OPS_LINK_COPY);
    CHECK(read_eq(fbpub_post, "hello-link", 10));
    CHECK(g_swapped_tmp[0] != '\0' && read_eq(g_swapped_tmp, "SWAPPED", 7));
    CHECK_EQ(unlink(g_swapped_tmp), 0);
    CHECK_EQ(count_link_tmps(d), 0);

    // 5d. Partial-write copy failure mid-flight (after first 256 KiB chunk written to temp) returns
    // the exact error, leaves no destination and no temp file.
    const int copy_errs[] = {ENOSPC, EIO};
    for (size_t i = 0; i < sizeof copy_errs / sizeof copy_errs[0]; i++) {
        char cf_dst[800];
        snprintf(cf_dst, sizeof cf_dst, "%s/copy_fail_%zu.bin", d, i);
        pion_fs_ops_test_fail_next_link(EXDEV);
        pion_fs_ops_test_link_faults(0, copy_errs[i], 0, 0);
        CHECK_EQ(pion_fs_ops_link_or_copy(L(big), L(cf_dst)), PION_FS_OPS_E_OS_BASE - copy_errs[i]);
        CHECK(lstat(cf_dst, &st_dst) != 0 && errno == ENOENT);
        CHECK_EQ(count_link_tmps(d), 0);
    }

    // 5e. Staged hard-link name replaced before verification: returns SYMLINK_LOOP, never exposes
    // destination, and never blindly deletes the replacement file.
    char stage_dst[800];
    join(stage_dst, sizeof stage_dst, d, "stage_swapped_dst.bin");
    snprintf(g_swap_dir, sizeof g_swap_dir, "%s", d);
    pion_fs_ops_test_link_faults(0, 0, 1, 0);
    pion_fs_ops_test_set_link_before_publish(swap_link_tmp);
    CHECK_EQ(pion_fs_ops_link_or_copy(L(src), L(stage_dst)), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK(lstat(stage_dst, &st_dst) != 0 && errno == ENOENT);
    CHECK(g_swapped_tmp[0] != '\0' && read_eq(g_swapped_tmp, "SWAPPED", 7));
    CHECK_EQ(unlink(g_swapped_tmp), 0);
    CHECK_EQ(count_link_tmps(d), 0);

    // 5f. Initial fstat(dfd) failure leaves ownership unverified: preserves the real OS error and
    // skips blind unlink-by-name.
    char fstat_dst[800];
    join(fstat_dst, sizeof fstat_dst, d, "fstat_fail_dst.bin");
    pion_fs_ops_test_fail_next_link(EXDEV);
    pion_fs_ops_test_link_faults(0, 0, 0, EIO);
    CHECK_EQ(pion_fs_ops_link_or_copy(L(src), L(fstat_dst)), PION_FS_OPS_E_OS_BASE - EIO);
    CHECK(lstat(fstat_dst, &st_dst) != 0 && errno == ENOENT);
    CHECK_EQ(count_link_tmps(d), 1);
    // Clean up the unverified temp file left by the fault injection.
    {
        DIR *dp = opendir(d);
        CHECK(dp != NULL);
        if (dp != NULL) {
            struct dirent *de;
            while ((de = readdir(dp)) != NULL) {
                if (strncmp(de->d_name, ".pion-fs-link.", 14) == 0) {
                    char tp[800];
                    join(tp, sizeof tp, d, de->d_name);
                    CHECK_EQ(unlink(tp), 0);
                }
            }
            closedir(dp);
        }
    }
    CHECK_EQ(count_link_tmps(d), 0);

    // 6. Non-fallback errors (including EPERM) are returned verbatim without copying or temp files.
    static const struct {
        int err;
        int32_t want;
    } no_fb[] = {
        {EACCES, PION_FS_OPS_E_PERMISSION},
        {EPERM, PION_FS_OPS_E_PERMISSION},
        {ENOSPC, PION_FS_OPS_E_OS_BASE - ENOSPC},
        {ENOENT, PION_FS_OPS_E_NOT_FOUND},
        {EEXIST, PION_FS_OPS_E_ALREADY_EXISTS},
        {EIO, PION_FS_OPS_E_OS_BASE - EIO},
    };
    for (size_t i = 0; i < sizeof no_fb / sizeof no_fb[0]; i++) {
        char nf_dst[800];
        snprintf(nf_dst, sizeof nf_dst, "%s/nofb_%zu.bin", d, i);
        pion_fs_ops_test_fail_next_link(no_fb[i].err);
        CHECK_EQ(pion_fs_ops_link_or_copy(L(src), L(nf_dst)), no_fb[i].want);
        CHECK(lstat(nf_dst, &st_dst) != 0 && errno == ENOENT);
        CHECK_EQ(count_link_tmps(d), 0);
    }

    free(payload);
    CHECK_EQ(pion_fs_ops_remove(L(d), 1), 0);
}

int main(int argc, char **argv) {
    const char *t = getenv("TMPDIR");
    char tmpl[sizeof g_base];
    cat3(tmpl, sizeof tmpl, (t != NULL && t[0] != 0 && strlen(t) < 400) ? t : "/tmp", "/", "pion_fs_ops_test_XXXXXX");
    // strip a trailing '/' doubled by TMPDIR
    char *dd = strstr(tmpl, "//");
    if (dd != NULL) {
        memmove(dd, dd + 1, strlen(dd));
    }
    if (mkdtemp(tmpl) == NULL) {
        perror("mkdtemp");
        return 2;
    }
    memcpy(g_base, tmpl, sizeof g_base);

    if (argc > 1 && strcmp(argv[1], "watch") == 0) {
        test_watch();
        CHECK_EQ(pion_fs_ops_remove(L(g_base), 1), 0);
        printf("pion_fs_ops_test watch: %d of %d checks failed\n", g_failures, g_checks);
        return g_failures != 0;
    }
    test_random_bytes();
    test_flock_and_nofollow();
    test_flock_shared_exclusive_interop();
    test_basic_stat_realpath_read_dir();
    test_stat_times_and_utimes();
    test_atomic_write_strict_read();
    test_ro_streaming_tear_free();
    test_concurrent_close_races();
    test_concurrent_locks();
    test_nofollow_under_root();
    test_review_regressions();
    test_read_dir_under();
    test_stat_under();
    test_blocks_512();
    test_stat_ex();
    test_disappearing_entries();
    test_read_dir_sort_order();
    test_clone();
    test_fifo_nonblocking();
    test_sparse_over_4gib_and_eacces();
    test_mkdir_p_mode_and_remove_tree();
    test_rotate_in_place();
    test_rw_handles_and_create_excl();
#if defined(__linux__)
    test_non_utf8_paths();
#endif
    test_messages_and_handles_table();
    test_user_dirs();
    test_expand_env();
    test_probe_writable();
    test_exchange_under();
    test_dir_sync();
    test_full_sync();
    test_set_meta_under();
    test_set_meta_swapped();
    test_publish_dir_noreplace_under();
    test_links_and_dirs_under();
    test_windows_paths();
    test_windows_codes_and_times();
    test_cross_device_and_link_or_copy();
    test_watch();

    CHECK_EQ(pion_fs_ops_remove(L(g_base), 1), 0);
    if (g_failures != 0) {
        fprintf(stderr, "%d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("pion_fs_ops_test: %d checks passed\n", g_checks);
    return 0;
}
