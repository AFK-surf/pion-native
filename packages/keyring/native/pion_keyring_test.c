// Standalone C11 test for the keyring bridge (POSIX hosts): argument validation, file-backend
// round trips (empty / binary / 64 KiB secrets, update, delete, exists), names that look like
// path traversal, symbolic-link / FIFO / foreign-mode attacks on the root and on entries,
// policies the file backend cannot enforce (never silently downgraded), corrupt records,
// zeroing of deleted and replaced records, and a multi-threaded set / get / delete race whose
// readers must only ever see a whole secret or nothing.
//
// Set PION_KEYRING_SYSTEM_PROBE=1 to also exercise the platform store (macOS / iOS Keychain,
// Linux default file root) with a random, immediately deleted service name. It is off by
// default so CI never touches a host keychain.
//
//   cc -std=c11 -O2 -Wall -Wextra -Werror pion_keyring.c pion_keyring_test.c -lpthread
//   (macOS: add -framework Security -framework CoreFoundation)

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "pion_keyring.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define FILE_BE PION_KEYRING_BACKEND_FILE
#define SYS_BE  PION_KEYRING_BACKEND_SYSTEM

static int g_checks = 0;
static int g_failed = 0;

#define CHECK(cond)                                                                                     \
    do {                                                                                                \
        g_checks++;                                                                                     \
        if (!(cond)) {                                                                                  \
            g_failed++;                                                                                 \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);                   \
        }                                                                                               \
    } while (0)

#define CHECK_EQ(a, b)                                                                                  \
    do {                                                                                                \
        long long va_ = (long long)(a), vb_ = (long long)(b);                                           \
        g_checks++;                                                                                     \
        if (va_ != vb_) {                                                                               \
            g_failed++;                                                                                 \
            fprintf(stderr, "%s:%d: CHECK_EQ failed: %s = %lld, %s = %lld\n", __FILE__, __LINE__, #a, va_, \
                    #b, vb_);                                                                           \
        }                                                                                               \
    } while (0)

static char g_base[1024];
static char g_root[1100];

static int32_t kset(const char *root, const char *svc, const char *acct, const void *sec, size_t n, int32_t policy) {
    return pion_keyring_set(FILE_BE, root, (int64_t)strlen(root), svc, (int64_t)strlen(svc), acct,
                            (int64_t)strlen(acct), (const uint8_t *)sec, (int64_t)n, policy, "", 0);
}

// Returns the status; on success copies the secret into `out` (cap bytes) and its length.
static int32_t kget(const char *root, const char *svc, const char *acct, uint8_t *out, size_t cap, size_t *len) {
    int64_t n = -1;
    int32_t st = 99;
    void *p = pion_keyring_get(FILE_BE, root, (int64_t)strlen(root), svc, (int64_t)strlen(svc), acct,
                               (int64_t)strlen(acct), "", 0, &n, &st);
    if (p == NULL) {
        return st;
    }
    if (st != 0 || n < 0 || (size_t)n > cap) {
        pion_keyring_free(p, n);
        return -999;
    }
    if (n > 0) {
        memcpy(out, p, (size_t)n);
    }
    *len = (size_t)n;
    pion_keyring_free(p, n);
    return 0;
}

static int32_t kdel(const char *root, const char *svc, const char *acct) {
    return pion_keyring_delete(FILE_BE, root, (int64_t)strlen(root), svc, (int64_t)strlen(svc), acct,
                               (int64_t)strlen(acct));
}

static int32_t kexists(const char *root, const char *svc, const char *acct) {
    return pion_keyring_exists(FILE_BE, root, (int64_t)strlen(root), svc, (int64_t)strlen(svc), acct,
                               (int64_t)strlen(acct));
}

static void entry_path(const char *root, const char *svc, const char *acct, char *out, size_t cap) {
    char name[65];
    CHECK_EQ(pion_keyring_entry_name(svc, (int64_t)strlen(svc), acct, (int64_t)strlen(acct), name), 0);
    snprintf(out, cap, "%s/%s", root, name);
}

static int count_entries(const char *dir) {
    DIR *d = opendir(dir);
    if (d == NULL) {
        return -1;
    }
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
            n++;
        }
    }
    closedir(d);
    return n;
}

// Removes a directory tree made only of files, links, FIFOs and directories this test created.
static void rm_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) {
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
                rm_tree(sub);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static void write_file(const char *path, const void *data, size_t n, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    CHECK(fd >= 0);
    if (fd >= 0) {
        CHECK_EQ(write(fd, data, n), (long long)n);
        fchmod(fd, mode);
        close(fd);
    }
}

static int all_zero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (p[i] != 0) {
            return 0;
        }
    }
    return 1;
}

// ---------------------------------------------------------------------------------------------

static void test_static(void) {
    CHECK(strcmp(pion_keyring_backend_name(FILE_BE), "file") == 0
#if defined(_WIN32)
          || strcmp(pion_keyring_backend_name(FILE_BE), "file-dpapi") == 0
#endif
    );
    CHECK(strlen(pion_keyring_backend_name(SYS_BE)) > 0);
    CHECK(strcmp(pion_keyring_backend_name(7), "") == 0);
    int32_t caps = pion_keyring_capabilities(FILE_BE);
    CHECK((caps & PION_KEYRING_CAP_AVAILABLE) != 0);
    CHECK((caps & PION_KEYRING_CAP_PERSISTENT) != 0);
    CHECK((caps & PION_KEYRING_CAP_BIOMETRY) == 0);
    CHECK(pion_keyring_capabilities(9) < 0);

    CHECK_EQ(pion_keyring_policy_status(FILE_BE, PION_KEYRING_POLICY_DEFAULT), 0);
    for (int32_t p = 1; p <= 4; p++) {
        CHECK_EQ(pion_keyring_policy_status(FILE_BE, p), PION_KEYRING_E_UNSUPPORTED_POLICY);
    }
    CHECK_EQ(pion_keyring_policy_status(FILE_BE, 5), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(pion_keyring_policy_status(FILE_BE, -1), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(pion_keyring_policy_status(3, 0), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(pion_keyring_policy_status(SYS_BE, PION_KEYRING_POLICY_DEFAULT), 0);
#if !defined(__APPLE__)
    // Only Apple platforms wire the biometric policies in v0.1.
    CHECK_EQ(pion_keyring_policy_status(SYS_BE, PION_KEYRING_POLICY_BIOMETRY_ANY), PION_KEYRING_E_UNSUPPORTED_POLICY);
    CHECK_EQ(pion_keyring_policy_status(SYS_BE, PION_KEYRING_POLICY_USER_PRESENCE), PION_KEYRING_E_UNSUPPORTED_POLICY);
#else
    CHECK_EQ(pion_keyring_policy_status(SYS_BE, PION_KEYRING_POLICY_BIOMETRY_ANY), 0);
    CHECK((pion_keyring_capabilities(SYS_BE) & PION_KEYRING_CAP_BIOMETRY) != 0);
#endif
    CHECK_EQ(pion_keyring_android_register_vm(NULL), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(pion_keyring_android_set_data_dir("/x", 2), PION_KEYRING_E_INVALID_ARG);

    // Entry names: deterministic, length-prefixed (no concatenation ambiguity), hex.
    char a[65], b[65], c[65];
    CHECK_EQ(pion_keyring_entry_name("a", 1, "bc", 2, a), 0);
    CHECK_EQ(pion_keyring_entry_name("ab", 2, "c", 1, b), 0);
    CHECK_EQ(pion_keyring_entry_name("a", 1, "bc", 2, c), 0);
    CHECK(strcmp(a, b) != 0);
    CHECK(strcmp(a, c) == 0);
    CHECK_EQ(strlen(a), 64);
    CHECK(strspn(a, "0123456789abcdef") == 64);

    // Secure zero.
    uint8_t buf[300];
    memset(buf, 0xA5, sizeof(buf));
    pion_keyring_secure_zero(buf + 7, 250);
    CHECK(buf[6] == 0xA5 && buf[257] == 0xA5);
    CHECK(all_zero(buf + 7, 250));
    pion_keyring_secure_zero(NULL, 10); // tolerated
    pion_keyring_secure_zero(buf, -1);  // tolerated
    pion_keyring_free(NULL, 0);
    uint8_t *heap = (uint8_t *)malloc(64);
    memset(heap, 0x5A, 64);
    pion_keyring_free(heap, 64);
}

static void test_validation(void) {
    const char *r = g_root;
    int64_t rl = (int64_t)strlen(r);
    char long_name[300];
    memset(long_name, 'x', sizeof(long_name));
    long_name[256] = 0; // 256 bytes: one too many
    uint8_t s[4] = {1, 2, 3, 4};

    CHECK_EQ(kset(r, "", "acct", s, 4, 0), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(kset(r, "svc", "", s, 4, 0), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(kset(r, long_name, "acct", s, 4, 0), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(kset(r, "svc", long_name, s, 4, 0), PION_KEYRING_E_INVALID_ARG);
    long_name[255] = 0; // exactly 255: fine
    CHECK_EQ(kset(r, long_name, long_name, s, 4, 0), 0);
    CHECK_EQ(kdel(r, long_name, long_name), 1);
    // Embedded NUL.
    CHECK_EQ(pion_keyring_set(FILE_BE, r, rl, "sv\0c", 4, "acct", 4, s, 4, 0, "", 0), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(pion_keyring_set(FILE_BE, r, rl, "svc", 3, "ac\0t", 4, s, 4, 0, "", 0), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(pion_keyring_exists(FILE_BE, r, rl, "svc", 3, "ac\0t", 4), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(pion_keyring_delete(FILE_BE, r, rl, "s\0", 2, "a", 1), PION_KEYRING_E_INVALID_ARG);
    // Invalid UTF-8 (lone continuation, overlong, surrogate, truncated).
    CHECK_EQ(pion_keyring_set(FILE_BE, r, rl, "\x80", 1, "a", 1, s, 4, 0, "", 0), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(pion_keyring_set(FILE_BE, r, rl, "\xC0\xAF", 2, "a", 1, s, 4, 0, "", 0), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(pion_keyring_set(FILE_BE, r, rl, "\xED\xA0\x80", 3, "a", 1, s, 4, 0, "", 0), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(pion_keyring_set(FILE_BE, r, rl, "a", 1, "\xE2\x82", 2, s, 4, 0, "", 0), PION_KEYRING_E_INVALID_ARG);
    // Valid multi-byte UTF-8 is fine.
    CHECK_EQ(kset(r, "\xE6\x9C\x8D\xE5\x8A\xA1", "\xF0\x9F\x94\x91", s, 4, 0), 0);
    CHECK_EQ(kdel(r, "\xE6\x9C\x8D\xE5\x8A\xA1", "\xF0\x9F\x94\x91"), 1);
    // NULL with a length, negative lengths.
    CHECK_EQ(pion_keyring_set(FILE_BE, r, rl, NULL, 3, "a", 1, s, 4, 0, "", 0), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(pion_keyring_set(FILE_BE, r, rl, "a", 1, "a", 1, NULL, 4, 0, "", 0), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(pion_keyring_set(FILE_BE, r, rl, "a", 1, "a", 1, s, -1, 0, "", 0), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(pion_keyring_set(FILE_BE, r, rl, "a", -1, "a", 1, s, 4, 0, "", 0), PION_KEYRING_E_INVALID_ARG);
    // Policy / backend / prompt.
    CHECK_EQ(pion_keyring_set(FILE_BE, r, rl, "a", 1, "a", 1, s, 4, 9, "", 0), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(pion_keyring_set(5, r, rl, "a", 1, "a", 1, s, 4, 0, "", 0), PION_KEYRING_E_INVALID_ARG);
    char *big_prompt = (char *)malloc(PION_KEYRING_MAX_PROMPT + 2);
    memset(big_prompt, 'p', PION_KEYRING_MAX_PROMPT + 1);
    big_prompt[PION_KEYRING_MAX_PROMPT + 1] = 0;
    CHECK_EQ(pion_keyring_set(FILE_BE, r, rl, "a", 1, "a", 1, s, 4, 0, big_prompt, PION_KEYRING_MAX_PROMPT + 1),
             PION_KEYRING_E_INVALID_ARG);
    int64_t n = 0;
    int32_t st = 0;
    CHECK(pion_keyring_get(FILE_BE, r, rl, "a", 1, "a", 1, big_prompt, PION_KEYRING_MAX_PROMPT + 1, &n, &st) == NULL);
    CHECK_EQ(st, PION_KEYRING_E_INVALID_ARG);
    free(big_prompt);
    // Oversized secret.
    uint8_t *huge = (uint8_t *)calloc(1, PION_KEYRING_MAX_SECRET + 1);
    CHECK_EQ(kset(r, "a", "a", huge, PION_KEYRING_MAX_SECRET + 1, 0), PION_KEYRING_E_QUOTA_EXCEEDED);
    free(huge);
    // File backend needs a root; the root may not contain NUL.
    CHECK_EQ(pion_keyring_set(FILE_BE, NULL, 0, "a", 1, "a", 1, s, 4, 0, "", 0), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(pion_keyring_set(FILE_BE, "", 0, "a", 1, "a", 1, s, 4, 0, "", 0), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(pion_keyring_set(FILE_BE, "/tm\0p", 5, "a", 1, "a", 1, s, 4, 0, "", 0), PION_KEYRING_E_INVALID_ARG);
    // Null out-parameters.
    CHECK(pion_keyring_get(FILE_BE, r, rl, "a", 1, "a", 1, "", 0, NULL, &st) == NULL);
    CHECK(pion_keyring_get(FILE_BE, r, rl, "a", 1, "a", 1, "", 0, &n, NULL) == NULL);
    // Nothing was written by any rejected call.
    CHECK_EQ(count_entries(r), 0);
}

static void test_roundtrip(void) {
    const char *r = g_root;
    uint8_t out[PION_KEYRING_MAX_SECRET];
    size_t len = 0;

    CHECK_EQ(kexists(r, "svc", "alice"), 0);
    CHECK_EQ(kget(r, "svc", "alice", out, sizeof(out), &len), PION_KEYRING_E_NOT_FOUND);
    CHECK_EQ(kdel(r, "svc", "alice"), 0);

    CHECK_EQ(kset(r, "svc", "alice", "hunter2", 7, 0), 0);
    CHECK_EQ(kexists(r, "svc", "alice"), 1);
    CHECK_EQ(kget(r, "svc", "alice", out, sizeof(out), &len), 0);
    CHECK(len == 7 && memcmp(out, "hunter2", 7) == 0);
    CHECK_EQ(kexists(r, "svc", "bob"), 0);
    CHECK_EQ(kexists(r, "svc2", "alice"), 0);

    // Update replaces, the entry stays one file with mode 0600.
    CHECK_EQ(kset(r, "svc", "alice", "correct horse battery staple", 28, 0), 0);
    CHECK_EQ(kget(r, "svc", "alice", out, sizeof(out), &len), 0);
    CHECK(len == 28 && memcmp(out, "correct horse battery staple", 28) == 0);
    CHECK_EQ(count_entries(r), 1);
    char path[2048];
    entry_path(r, "svc", "alice", path, sizeof(path));
    struct stat st;
    CHECK_EQ(lstat(path, &st), 0);
    CHECK(S_ISREG(st.st_mode));
    CHECK_EQ(st.st_mode & 0777, 0600);
    CHECK_EQ(lstat(r, &st), 0);
    CHECK_EQ(st.st_mode & 0777, 0700);

    // Empty secret.
    CHECK_EQ(kset(r, "svc", "empty", "", 0, 0), 0);
    len = 99;
    CHECK_EQ(kget(r, "svc", "empty", out, sizeof(out), &len), 0);
    CHECK_EQ(len, 0);
    CHECK_EQ(kexists(r, "svc", "empty"), 1);

    // Binary with NULs, every byte value.
    uint8_t bin[512];
    for (int i = 0; i < 512; i++) {
        bin[i] = (uint8_t)(i * 7);
    }
    bin[0] = 0;
    bin[100] = 0;
    CHECK_EQ(kset(r, "svc", "bin", bin, sizeof(bin), 0), 0);
    CHECK_EQ(kget(r, "svc", "bin", out, sizeof(out), &len), 0);
    CHECK(len == sizeof(bin) && memcmp(out, bin, sizeof(bin)) == 0);

    // Largest secret.
    uint8_t *big = (uint8_t *)malloc(PION_KEYRING_MAX_SECRET);
    for (int i = 0; i < PION_KEYRING_MAX_SECRET; i++) {
        big[i] = (uint8_t)((i * 131) ^ (i >> 8));
    }
    CHECK_EQ(kset(r, "svc", "big", big, PION_KEYRING_MAX_SECRET, 0), 0);
    CHECK_EQ(kget(r, "svc", "big", out, sizeof(out), &len), 0);
    CHECK(len == PION_KEYRING_MAX_SECRET && memcmp(out, big, PION_KEYRING_MAX_SECRET) == 0);
    free(big);

    // Delete each.
    CHECK_EQ(kdel(r, "svc", "alice"), 1);
    CHECK_EQ(kdel(r, "svc", "alice"), 0);
    CHECK_EQ(kexists(r, "svc", "alice"), 0);
    CHECK_EQ(kget(r, "svc", "alice", out, sizeof(out), &len), PION_KEYRING_E_NOT_FOUND);
    CHECK_EQ(kdel(r, "svc", "empty"), 1);
    CHECK_EQ(kdel(r, "svc", "bin"), 1);
    CHECK_EQ(kdel(r, "svc", "big"), 1);
    CHECK_EQ(count_entries(r), 0);

    // A missing root: absent for reads and deletes, created (0700) by the first set.
    char fresh[1200];
    snprintf(fresh, sizeof(fresh), "%s/fresh", g_base);
    CHECK_EQ(kexists(fresh, "s", "a"), 0);
    CHECK_EQ(kget(fresh, "s", "a", out, sizeof(out), &len), PION_KEYRING_E_NOT_FOUND);
    CHECK_EQ(kdel(fresh, "s", "a"), 0);
    CHECK_EQ(access(fresh, F_OK), -1);
    char fresh_slash[1210];
    snprintf(fresh_slash, sizeof(fresh_slash), "%s//", fresh);
    CHECK_EQ(kset(fresh_slash, "s", "a", "v", 1, 0), 0); // trailing separators are dropped
    CHECK_EQ(lstat(fresh, &st), 0);
    CHECK(S_ISDIR(st.st_mode) && (st.st_mode & 0777) == 0700);
    CHECK_EQ(kget(fresh, "s", "a", out, sizeof(out), &len), 0);
    CHECK_EQ(kdel(fresh, "s", "a"), 1);
    CHECK_EQ(rmdir(fresh), 0);
    // A root under a missing parent is not created recursively.
    char deep[1300];
    snprintf(deep, sizeof(deep), "%s/missing/deeper", g_base);
    CHECK_EQ(kset(deep, "s", "a", "v", 1, 0), PION_KEYRING_E_NOT_FOUND);
}

static void test_traversal(void) {
    // Names that look like paths are just names: the entry is a hashed file inside the root.
    char sub[1200];
    snprintf(sub, sizeof(sub), "%s/trav", g_base);
    const char *names[] = {"..", "../..", "../../../../etc/passwd", "/etc/passwd", "a/b", "..\\..\\x", ".", "~"};
    int n = (int)(sizeof(names) / sizeof(names[0]));
    for (int i = 0; i < n; i++) {
        CHECK_EQ(kset(sub, names[i], names[(i + 3) % n], "v", 1, 0), 0);
    }
    CHECK_EQ(count_entries(sub), n);
    CHECK_EQ(count_entries(g_base), 2); // root, trav: nothing escaped
    DIR *d = opendir(sub);
    struct dirent *e;
    while (d != NULL && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') {
            continue;
        }
        CHECK_EQ(strlen(e->d_name), 64);
        CHECK(strspn(e->d_name, "0123456789abcdef") == 64);
    }
    if (d != NULL) {
        closedir(d);
    }
    for (int i = 0; i < n; i++) {
        uint8_t out[8];
        size_t len = 0;
        CHECK_EQ(kget(sub, names[i], names[(i + 3) % n], out, sizeof(out), &len), 0);
        CHECK_EQ(kdel(sub, names[i], names[(i + 3) % n]), 1);
    }
    CHECK_EQ(count_entries(sub), 0);
    rm_tree(sub);
}

static void test_attacks(void) {
    char victim[1200], path[2048], root2[1200];
    uint8_t out[64];
    size_t len = 0;
    snprintf(victim, sizeof(victim), "%s/victim.txt", g_base);
    write_file(victim, "do not touch", 12, 0600);

    // 1. An entry replaced by a symbolic link to a file outside the root.
    entry_path(g_root, "svc", "link", path, sizeof(path));
    CHECK_EQ(symlink(victim, path), 0);
    CHECK_EQ(kget(g_root, "svc", "link", out, sizeof(out), &len), PION_KEYRING_E_ACCESS_DENIED);
    CHECK_EQ(kexists(g_root, "svc", "link"), PION_KEYRING_E_ACCESS_DENIED);
    CHECK_EQ(kdel(g_root, "svc", "link"), PION_KEYRING_E_ACCESS_DENIED);
    // `set` replaces the link itself (rename never follows it); the target is untouched.
    CHECK_EQ(kset(g_root, "svc", "link", "fresh", 5, 0), 0);
    struct stat st;
    CHECK_EQ(lstat(path, &st), 0);
    CHECK(S_ISREG(st.st_mode));
    CHECK_EQ(kget(g_root, "svc", "link", out, sizeof(out), &len), 0);
    CHECK(len == 5 && memcmp(out, "fresh", 5) == 0);
    CHECK_EQ(kdel(g_root, "svc", "link"), 1);
    {
        char buf[32] = {0};
        int fd = open(victim, O_RDONLY);
        CHECK(fd >= 0);
        CHECK_EQ(read(fd, buf, sizeof(buf)), 12);
        close(fd);
        CHECK(memcmp(buf, "do not touch", 12) == 0);
    }

    // 1b. A hard link to a private file of ours outside the root: refused, never zeroed.
    entry_path(g_root, "svc", "hard", path, sizeof(path));
    CHECK_EQ(link(victim, path), 0);
    CHECK_EQ(kget(g_root, "svc", "hard", out, sizeof(out), &len), PION_KEYRING_E_ACCESS_DENIED);
    CHECK_EQ(kexists(g_root, "svc", "hard"), PION_KEYRING_E_ACCESS_DENIED);
    CHECK_EQ(kdel(g_root, "svc", "hard"), PION_KEYRING_E_ACCESS_DENIED);
    // `set` swaps the name to a fresh record and leaves the other file's bytes alone.
    CHECK_EQ(kset(g_root, "svc", "hard", "fresh", 5, 0), 0);
    CHECK_EQ(kget(g_root, "svc", "hard", out, sizeof(out), &len), 0);
    CHECK(len == 5 && memcmp(out, "fresh", 5) == 0);
    CHECK_EQ(kdel(g_root, "svc", "hard"), 1);
    {
        char buf[32] = {0};
        int fd = open(victim, O_RDONLY);
        CHECK_EQ(read(fd, buf, sizeof(buf)), 12);
        close(fd);
        CHECK(memcmp(buf, "do not touch", 12) == 0);
        struct stat vs;
        CHECK_EQ(stat(victim, &vs), 0);
        CHECK_EQ(vs.st_nlink, 1);
    }

    // 2. A dangling link: still refused, never created through.
    char ghost[1200];
    snprintf(ghost, sizeof(ghost), "%s/ghost", g_base);
    entry_path(g_root, "svc", "dangle", path, sizeof(path));
    CHECK_EQ(symlink(ghost, path), 0);
    CHECK_EQ(kget(g_root, "svc", "dangle", out, sizeof(out), &len), PION_KEYRING_E_ACCESS_DENIED);
    CHECK_EQ(kexists(g_root, "svc", "dangle"), PION_KEYRING_E_ACCESS_DENIED);
    CHECK_EQ(access(ghost, F_OK), -1);
    unlink(path);

    // 3. A FIFO in place of an entry never blocks.
    entry_path(g_root, "svc", "fifo", path, sizeof(path));
    CHECK_EQ(mkfifo(path, 0600), 0);
    CHECK_EQ(kget(g_root, "svc", "fifo", out, sizeof(out), &len), PION_KEYRING_E_ACCESS_DENIED);
    CHECK_EQ(kexists(g_root, "svc", "fifo"), PION_KEYRING_E_ACCESS_DENIED);
    CHECK_EQ(kdel(g_root, "svc", "fifo"), PION_KEYRING_E_ACCESS_DENIED);
    unlink(path);

    // 4. A directory in place of an entry.
    entry_path(g_root, "svc", "dir", path, sizeof(path));
    CHECK_EQ(mkdir(path, 0700), 0);
    CHECK_EQ(kget(g_root, "svc", "dir", out, sizeof(out), &len), PION_KEYRING_E_ACCESS_DENIED);
    CHECK_EQ(kexists(g_root, "svc", "dir"), PION_KEYRING_E_ACCESS_DENIED);
    rmdir(path);

    // 5. An entry readable by group / others is refused.
    CHECK_EQ(kset(g_root, "svc", "lax", "v", 1, 0), 0);
    entry_path(g_root, "svc", "lax", path, sizeof(path));
    CHECK_EQ(chmod(path, 0644), 0);
    CHECK_EQ(kget(g_root, "svc", "lax", out, sizeof(out), &len), PION_KEYRING_E_ACCESS_DENIED);
    CHECK_EQ(kexists(g_root, "svc", "lax"), PION_KEYRING_E_ACCESS_DENIED);
    CHECK_EQ(chmod(path, 0600), 0);
    CHECK_EQ(kdel(g_root, "svc", "lax"), 1);

    // 6. The root itself as a symbolic link, with lax permissions, or a regular file.
    snprintf(root2, sizeof(root2), "%s/rootlink", g_base);
    CHECK_EQ(symlink(g_root, root2), 0);
    CHECK_EQ(kset(root2, "svc", "a", "v", 1, 0), PION_KEYRING_E_ACCESS_DENIED);
    CHECK_EQ(kget(root2, "svc", "a", out, sizeof(out), &len), PION_KEYRING_E_ACCESS_DENIED);
    CHECK_EQ(kexists(root2, "svc", "a"), PION_KEYRING_E_ACCESS_DENIED);
    CHECK_EQ(kdel(root2, "svc", "a"), PION_KEYRING_E_ACCESS_DENIED);
    char root2_slash[1210];
    snprintf(root2_slash, sizeof(root2_slash), "%s/", root2); // "link/" would resolve the link
    CHECK_EQ(kset(root2_slash, "svc", "a", "v", 1, 0), PION_KEYRING_E_ACCESS_DENIED);
    unlink(root2);
    snprintf(root2, sizeof(root2), "%s/lax", g_base);
    CHECK_EQ(mkdir(root2, 0755), 0);
    CHECK_EQ(chmod(root2, 0755), 0);
    CHECK_EQ(kset(root2, "svc", "a", "v", 1, 0), PION_KEYRING_E_ACCESS_DENIED);
    CHECK_EQ(kexists(root2, "svc", "a"), PION_KEYRING_E_ACCESS_DENIED);
    CHECK_EQ(count_entries(root2), 0);
    rmdir(root2);
    CHECK_EQ(kset(victim, "svc", "a", "v", 1, 0), PION_KEYRING_E_ACCESS_DENIED);
    CHECK_EQ(count_entries(g_root), 0);
    unlink(victim);
}

static void test_corrupt(void) {
    char pa[2048], pb[2048];
    uint8_t out[64];
    size_t len = 0;
    // A record copied under another entry's name: the embedded names do not match.
    CHECK_EQ(kset(g_root, "svc", "a", "secret-a", 8, 0), 0);
    entry_path(g_root, "svc", "a", pa, sizeof(pa));
    entry_path(g_root, "svc", "b", pb, sizeof(pb));
    {
        uint8_t rec[256];
        int fd = open(pa, O_RDONLY);
        ssize_t n = read(fd, rec, sizeof(rec));
        close(fd);
        CHECK(n > 16);
        write_file(pb, rec, (size_t)n, 0600);
        // A truncated record.
        char pc[2048];
        entry_path(g_root, "svc", "c", pc, sizeof(pc));
        write_file(pc, rec, (size_t)n - 1, 0600);
        CHECK_EQ(kget(g_root, "svc", "c", out, sizeof(out), &len), PION_KEYRING_E_INTERNAL);
        // Garbage.
        memset(rec, 'z', sizeof(rec));
        write_file(pc, rec, 40, 0600);
        CHECK_EQ(kget(g_root, "svc", "c", out, sizeof(out), &len), PION_KEYRING_E_INTERNAL);
        // Empty.
        write_file(pc, rec, 0, 0600);
        CHECK_EQ(kget(g_root, "svc", "c", out, sizeof(out), &len), PION_KEYRING_E_INTERNAL);
        CHECK_EQ(kdel(g_root, "svc", "c"), 1); // still removable
    }
    CHECK_EQ(kget(g_root, "svc", "b", out, sizeof(out), &len), PION_KEYRING_E_INTERNAL);
    CHECK_EQ(kexists(g_root, "svc", "b"), 1); // metadata only
    CHECK_EQ(kset(g_root, "svc", "b", "secret-b", 8, 0), 0); // overwrite heals it
    CHECK_EQ(kget(g_root, "svc", "b", out, sizeof(out), &len), 0);
    CHECK(len == 8 && memcmp(out, "secret-b", 8) == 0);
    CHECK_EQ(kdel(g_root, "svc", "a"), 1);
    CHECK_EQ(kdel(g_root, "svc", "b"), 1);
    CHECK_EQ(count_entries(g_root), 0);
}

static void test_policies(void) {
    // The file backend can only enforce DEFAULT: everything else is refused, nothing written.
    for (int32_t p = 1; p <= 4; p++) {
        CHECK_EQ(kset(g_root, "svc", "bio", "v", 1, p), PION_KEYRING_E_UNSUPPORTED_POLICY);
    }
    CHECK_EQ(kexists(g_root, "svc", "bio"), 0);
    CHECK_EQ(count_entries(g_root), 0);
    // An existing DEFAULT entry is not replaced by a refused stronger-policy set.
    CHECK_EQ(kset(g_root, "svc", "bio", "keep", 4, 0), 0);
    CHECK_EQ(kset(g_root, "svc", "bio", "new!", 4, PION_KEYRING_POLICY_BIOMETRY_CURRENT_SET),
             PION_KEYRING_E_UNSUPPORTED_POLICY);
    uint8_t out[8];
    size_t len = 0;
    CHECK_EQ(kget(g_root, "svc", "bio", out, sizeof(out), &len), 0);
    CHECK(len == 4 && memcmp(out, "keep", 4) == 0);
    CHECK_EQ(kdel(g_root, "svc", "bio"), 1);
}

static void test_zeroing(void) {
    char path[2048];
    uint8_t buf[256];
    const char *s1 = "first-secret-value-0123456789";
    const char *s2 = "second-secret";
    // An overwritten record is zeroed after the replacement is published.
    CHECK_EQ(kset(g_root, "svc", "z", s1, strlen(s1), 0), 0);
    entry_path(g_root, "svc", "z", path, sizeof(path));
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    struct stat st;
    fstat(fd, &st);
    size_t old_size = (size_t)st.st_size;
    CHECK(old_size > strlen(s1));
    CHECK_EQ(kset(g_root, "svc", "z", s2, strlen(s2), 0), 0);
    memset(buf, 0xFF, sizeof(buf));
    CHECK_EQ(pread(fd, buf, old_size, 0), (long long)old_size);
    CHECK(all_zero(buf, old_size));
    fstat(fd, &st);
    CHECK_EQ(st.st_nlink, 0);
    close(fd);

    // A deleted record is zeroed after it is unlinked.
    fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    fstat(fd, &st);
    size_t sz = (size_t)st.st_size;
    CHECK_EQ(kdel(g_root, "svc", "z"), 1);
    memset(buf, 0xFF, sizeof(buf));
    CHECK_EQ(pread(fd, buf, sz, 0), (long long)sz);
    CHECK(all_zero(buf, sz));
    close(fd);
    CHECK_EQ(count_entries(g_root), 0); // no temporaries left behind
}

// ---------------------------------------------------------------------------------------------
// Concurrency: shared keys hammered by writers, deleters and readers. Every secret carries its
// own checksum, so a reader can tell a whole secret from a torn or zeroed one.
// ---------------------------------------------------------------------------------------------

#define THREADS 8
#define ITERS 150
#define KEYS 3

static volatile int g_torn = 0;
static volatile int g_errors = 0;
static volatile int g_hits = 0;
static volatile int g_first_err_op = -1;  // which operation failed first, and how
static volatile int g_first_err_rc = 0;
static volatile long long g_first_err_os = 0;

static void race_error(int op, int32_t rc) {
    int expected = -1;
    if (__atomic_compare_exchange_n(&g_first_err_op, &expected, op, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_first_err_rc, rc, __ATOMIC_RELEASE);
        __atomic_store_n(&g_first_err_os, (long long)pion_keyring_last_os_error(), __ATOMIC_RELEASE);
    }
    __atomic_fetch_add(&g_errors, 1, __ATOMIC_RELAXED);
}

static size_t make_secret(uint8_t *out, unsigned tid, unsigned it) {
    size_t n = 16 + (size_t)((tid * 37 + it * 11) % 200);
    uint32_t sum = 0;
    for (size_t i = 4; i < n; i++) {
        out[i] = (uint8_t)(tid * 13 + it * 7 + i);
        sum = sum * 31u + out[i];
    }
    memcpy(out, &sum, 4);
    return n;
}

static int secret_ok(const uint8_t *p, size_t n) {
    if (n < 16) {
        return 0;
    }
    uint32_t sum = 0, want;
    for (size_t i = 4; i < n; i++) {
        sum = sum * 31u + p[i];
    }
    memcpy(&want, p, 4);
    return sum == want;
}

static void *race_worker(void *arg) {
    unsigned tid = (unsigned)(uintptr_t)arg;
    uint8_t sec[256], out[256];
    char acct[16], own[32];
    snprintf(own, sizeof(own), "own-%u", tid);
    for (unsigned it = 0; it < ITERS; it++) {
        snprintf(acct, sizeof(acct), "k%u", (tid + it) % KEYS);
        unsigned op = (tid * 7 + it) % 5;
        size_t len = 0;
        int32_t rc;
        if (op == 0 || op == 1) {
            size_t n = make_secret(sec, tid, it);
            rc = kset(g_root, "race", acct, sec, n, 0);
            if (rc != 0) {
                race_error(0, rc);
            }
        } else if (op == 2) {
            rc = kdel(g_root, "race", acct);
            if (rc < 0) {
                race_error(2, rc);
            }
        } else if (op == 3) {
            rc = kexists(g_root, "race", acct);
            if (rc < 0) {
                race_error(3, rc);
            }
        } else {
            rc = kget(g_root, "race", acct, out, sizeof(out), &len);
            if (rc == 0) {
                __atomic_fetch_add(&g_hits, 1, __ATOMIC_RELAXED);
                if (!secret_ok(out, len)) {
                    __atomic_fetch_add(&g_torn, 1, __ATOMIC_RELAXED);
                }
            } else if (rc != PION_KEYRING_E_NOT_FOUND) {
                race_error(4, rc);
            }
        }
        // Private key: exact round trip.
        size_t n = make_secret(sec, tid, it + 1000);
        rc = kset(g_root, "race", own, sec, n, 0);
        if (rc != 0) {
            race_error(5, rc);
        } else {
            rc = kget(g_root, "race", own, out, sizeof(out), &len);
            if (rc != 0 || len != n || memcmp(out, sec, n) != 0) {
                race_error(6, rc);
            }
        }
    }
    int32_t drc = kdel(g_root, "race", own);
    if (drc != 1) {
        race_error(7, drc);
    }
    return NULL;
}

// Linux / other POSIX: the system store is the file backend under $XDG_DATA_HOME (absolute)
// or $HOME/.local/share; missing ancestors are created 0700. Run against a temporary
// XDG_DATA_HOME only, so the host's own store is never touched.
static void test_default_root(void) {
#if !defined(__APPLE__) && !defined(__ANDROID__) && !defined(_WIN32)
    char xdg[1200], leaf[1300];
    snprintf(xdg, sizeof(xdg), "%s/xdg/data", g_base);
    snprintf(leaf, sizeof(leaf), "%s/pion-keyring", xdg);
    const char *old_xdg = getenv("XDG_DATA_HOME");
    char *saved = old_xdg != NULL ? strdup(old_xdg) : NULL;
    CHECK_EQ(setenv("XDG_DATA_HOME", xdg, 1), 0);
    CHECK_EQ(pion_keyring_exists(SYS_BE, NULL, 0, "s", 1, "a", 1), 0); // missing: absent, nothing made
    CHECK_EQ(access(xdg, F_OK), -1);
    CHECK_EQ(pion_keyring_set(SYS_BE, NULL, 0, "s", 1, "a", 1, (const uint8_t *)"v", 1, 0, "", 0), 0);
    struct stat st;
    CHECK_EQ(stat(xdg, &st), 0);
    CHECK_EQ(st.st_mode & 0777, 0700);
    CHECK_EQ(stat(leaf, &st), 0);
    CHECK_EQ(st.st_mode & 0777, 0700);
    CHECK_EQ(pion_keyring_exists(SYS_BE, NULL, 0, "s", 1, "a", 1), 1);
    CHECK_EQ(pion_keyring_delete(SYS_BE, NULL, 0, "s", 1, "a", 1), 1);
    CHECK_EQ(count_entries(leaf), 0);
    if (saved != NULL) {
        setenv("XDG_DATA_HOME", saved, 1);
        free(saved);
    } else {
        unsetenv("XDG_DATA_HOME");
    }
    char top[1200];
    snprintf(top, sizeof(top), "%s/xdg", g_base);
    rm_tree(top);
#endif
}

static void test_threads(void) {
    pthread_t th[THREADS];
    for (uintptr_t i = 0; i < THREADS; i++) {
        CHECK_EQ(pthread_create(&th[i], NULL, race_worker, (void *)i), 0);
    }
    for (int i = 0; i < THREADS; i++) {
        pthread_join(th[i], NULL);
    }
    CHECK_EQ(g_torn, 0);
    CHECK_EQ(g_errors, 0);
    for (unsigned k = 0; k < KEYS; k++) {
        char acct[16];
        snprintf(acct, sizeof(acct), "k%u", k);
        CHECK(kdel(g_root, "race", acct) >= 0);
    }
    CHECK_EQ(count_entries(g_root), 0);
    printf("threads: %d workers x %d iterations, reader hits=%d torn=%d errors=%d\n", THREADS, ITERS, g_hits,
           g_torn, g_errors);
    if (g_errors != 0) {
        // op: 0 set, 2 delete, 3 exists, 4 get (shared keys); 5 set, 6 get, 7 delete (private key)
        printf("threads: first error op=%d status=%d os=%lld\n", g_first_err_op, g_first_err_rc,
               g_first_err_os);
    }
}

// ---------------------------------------------------------------------------------------------
// Optional system-store probe.
// ---------------------------------------------------------------------------------------------

static const char *status_name(int32_t st) {
    switch (st) {
    case 0: return "ok";
    case PION_KEYRING_E_NOT_FOUND: return "NotFound";
    case PION_KEYRING_E_INVALID_ARG: return "InvalidArg";
    case PION_KEYRING_E_ACCESS_DENIED: return "AccessDenied";
    case PION_KEYRING_E_AUTH_CANCELED: return "AuthCanceled";
    case PION_KEYRING_E_AUTH_FAILED: return "AuthFailed";
    case PION_KEYRING_E_UNSUPPORTED_POLICY: return "UnsupportedPolicy";
    case PION_KEYRING_E_BACKEND_UNAVAILABLE: return "BackendUnavailable";
    case PION_KEYRING_E_QUOTA_EXCEEDED: return "QuotaExceeded";
    case PION_KEYRING_E_NOMEM: return "NoMemory";
    case PION_KEYRING_E_IO: return "IoError";
    case PION_KEYRING_E_INTERNAL: return "Internal";
    default: return "?";
    }
}

static void probe_system(void) {
    char svc[64];
    unsigned long long r = ((unsigned long long)time(NULL) << 20) ^ (unsigned long long)getpid() ^
                           ((unsigned long long)(uintptr_t)&svc << 7);
    snprintf(svc, sizeof(svc), "pion-keyring-probe.%llx", r);
    const char *acct = "probe";
    int64_t sl = (int64_t)strlen(svc), al = 5;
    const uint8_t secret[] = {'p', 0, 'r', 0xFF, 'o', 'b', 'e'};
    printf("system probe: backend=%s caps=%d service=%s\n", pion_keyring_backend_name(SYS_BE),
           pion_keyring_capabilities(SYS_BE), svc);
    int32_t st = pion_keyring_set(SYS_BE, NULL, 0, svc, sl, acct, al, secret, sizeof(secret), 0, "", 0);
    printf("  set(Default) = %s (%d, os=%lld)\n", status_name(st), st, (long long)pion_keyring_last_os_error());
    if (st != 0) {
        CHECK(st == PION_KEYRING_E_ACCESS_DENIED || st == PION_KEYRING_E_BACKEND_UNAVAILABLE);
        return;
    }
    CHECK_EQ(pion_keyring_exists(SYS_BE, NULL, 0, svc, sl, acct, al), 1);
    int64_t n = 0;
    void *p = pion_keyring_get(SYS_BE, NULL, 0, svc, sl, acct, al, "", 0, &n, &st);
    CHECK(p != NULL && st == 0 && n == (int64_t)sizeof(secret) && memcmp(p, secret, sizeof(secret)) == 0);
    pion_keyring_free(p, n);
    // Update in place.
    st = pion_keyring_set(SYS_BE, NULL, 0, svc, sl, acct, al, (const uint8_t *)"v2", 2, 0, "", 0);
    CHECK_EQ(st, 0);
    p = pion_keyring_get(SYS_BE, NULL, 0, svc, sl, acct, al, "", 0, &n, &st);
    CHECK(p != NULL && n == 2 && memcmp(p, "v2", 2) == 0);
    pion_keyring_free(p, n);
    // Empty secret.
    CHECK_EQ(pion_keyring_set(SYS_BE, NULL, 0, svc, sl, acct, al, (const uint8_t *)"", 0, 0, "", 0), 0);
    p = pion_keyring_get(SYS_BE, NULL, 0, svc, sl, acct, al, "", 0, &n, &st);
    CHECK(p != NULL && n == 0);
    pion_keyring_free(p, n);
    // Stronger policies: real enforcement or an explicit refusal, never a silent downgrade.
    for (int32_t pol = 1; pol <= 4; pol++) {
        st = pion_keyring_set(SYS_BE, NULL, 0, svc, sl, "policy", 6, (const uint8_t *)"x", 1, pol, "", 0);
        printf("  set(policy %d) = %s (%d, os=%lld)\n", pol, status_name(st), st,
               (long long)pion_keyring_last_os_error());
        CHECK(st == 0 || st == PION_KEYRING_E_BACKEND_UNAVAILABLE || st == PION_KEYRING_E_UNSUPPORTED_POLICY ||
              st == PION_KEYRING_E_ACCESS_DENIED || st == PION_KEYRING_E_AUTH_FAILED);
        if (st == 0) {
            int32_t ex = pion_keyring_exists(SYS_BE, NULL, 0, svc, sl, "policy", 6);
            printf("  exists(policy %d) = %d\n", pol, ex);
            CHECK(ex == 1);
        } else {
            CHECK_EQ(pion_keyring_exists(SYS_BE, NULL, 0, svc, sl, "policy", 6), 0);
        }
        CHECK(pion_keyring_delete(SYS_BE, NULL, 0, svc, sl, "policy", 6) >= 0);
    }
    CHECK_EQ(pion_keyring_delete(SYS_BE, NULL, 0, svc, sl, acct, al), 1);
    CHECK_EQ(pion_keyring_delete(SYS_BE, NULL, 0, svc, sl, acct, al), 0);
    CHECK_EQ(pion_keyring_exists(SYS_BE, NULL, 0, svc, sl, acct, al), 0);
    p = pion_keyring_get(SYS_BE, NULL, 0, svc, sl, acct, al, "", 0, &n, &st);
    CHECK(p == NULL && st == PION_KEYRING_E_NOT_FOUND);
    printf("  system round trip ok, entry removed\n");
}

// ---- v0.2.0: legacy sources and migration ----------------------------------------------------------

typedef struct {
    uint8_t b[4096];
    size_t n;
} loc_t;

static void loc_put(loc_t *l, const char *k, const void *v, size_t vl) {
    size_t kl = strlen(k);
    uint32_t a = (uint32_t)kl, c = (uint32_t)vl;
    memcpy(l->b + l->n, &a, 4); // little-endian hosts only (every CI host)
    memcpy(l->b + l->n + 4, k, kl);
    memcpy(l->b + l->n + 4 + kl, &c, 4);
    memcpy(l->b + l->n + 8 + kl, v, vl);
    l->n += 8 + kl + vl;
}

static void loc_str(loc_t *l, const char *k, const char *v) { loc_put(l, k, v, strlen(v)); }

static loc_t kr_loc(const char *root, const char *svc, const char *acct) {
    loc_t l;
    l.n = 0;
    loc_str(&l, "backend", "1");
    loc_str(&l, "root", root);
    loc_str(&l, "service", svc);
    loc_str(&l, "account", acct);
    return l;
}

static int32_t migrate(const loc_t *l, const char *root, const char *svc, const char *acct, int32_t policy,
                       int32_t flags) {
    return pion_keyring_migrate(PION_KEYRING_LEGACY_KEYRING, l->b, (int64_t)l->n, FILE_BE, root,
                                (int64_t)strlen(root), svc, (int64_t)strlen(svc), acct, (int64_t)strlen(acct), policy,
                                flags);
}

// The raw bytes of an entry's record file (to prove a source is byte-for-byte untouched).
static size_t raw_record(const char *root, const char *svc, const char *acct, uint8_t *out, size_t cap) {
    char p[2048];
    entry_path(root, svc, acct, p, sizeof p);
    int fd = open(p, O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    ssize_t n = read(fd, out, cap);
    close(fd);
    return n > 0 ? (size_t)n : 0;
}

static int has_secret(const char *root, const char *svc, const char *acct, const char *want) {
    uint8_t got[256];
    size_t n = 0;
    return kget(root, svc, acct, got, sizeof got, &n) == 0 && n == strlen(want) && memcmp(got, want, n) == 0;
}

typedef struct {
    loc_t loc;
    const char *root;
    int32_t rc;
} mig_race_t;

static const char *g_hook_root;

// Release hook: a "concurrent writer" replaces the source right before the migration removes it.
static void rewrite_source(void *arg) {
    (void)arg;
    CHECK_EQ(kset(g_hook_root, "chg", "a", "NEW", 3, PION_KEYRING_POLICY_DEFAULT), 0);
}

static void *mig_racer(void *arg) {
    mig_race_t *m = (mig_race_t *)arg;
    m->rc = migrate(&m->loc, m->root, "new-svc", "race", PION_KEYRING_POLICY_DEFAULT,
                    PION_KEYRING_MIGRATE_DELETE_SOURCE);
    return NULL;
}

static void test_migration(void) {
    char old_root[1200], new_root[1200], old_slash[1300];
    snprintf(old_root, sizeof old_root, "%s/legacy", g_base);
    snprintf(new_root, sizeof new_root, "%s/current", g_base);
    snprintf(old_slash, sizeof old_slash, "%s/legacy//", g_base);
    static const char secret[] = "s3cr\xe9t\x00\x01-legacy"; // binary: a NUL and a non-UTF-8 byte
    size_t sn = sizeof secret - 1;
    CHECK_EQ(kset(old_root, "old-svc", "old-acct", secret, sn, PION_KEYRING_POLICY_DEFAULT), 0);
    loc_t l = kr_loc(old_root, "old-svc", "old-acct");
    uint8_t before[2048], after[2048];
    size_t bn = raw_record(old_root, "old-svc", "old-acct", before, sizeof before);
    CHECK(bn > 0);
    CHECK_EQ(pion_keyring_legacy_available(PION_KEYRING_LEGACY_KEYRING), 0);

    // Reading a legacy item never changes it.
    int64_t rn = 0;
    int32_t st = 1;
    void *p = pion_keyring_legacy_read(PION_KEYRING_LEGACY_KEYRING, l.b, (int64_t)l.n, &rn, &st);
    CHECK(p != NULL && st == 0 && rn == (int64_t)sn && memcmp(p, secret, sn) == 0);
    pion_keyring_free(p, rn);

    // A failure at every step before the removal: the source byte-for-byte intact, the
    // destination never left behind.
    for (int32_t step = 1; step <= 4; step++) {
        pion_keyring_test_inject_fault(step);
        int32_t rc = migrate(&l, new_root, "new-svc", "acct", PION_KEYRING_POLICY_DEFAULT,
                             PION_KEYRING_MIGRATE_DELETE_SOURCE);
        CHECK(rc < 0);
        CHECK_EQ(rc, step == 1 || step == 3 ? PION_KEYRING_E_IO
                     : step == 2            ? PION_KEYRING_E_INTERNAL
                                            : PION_KEYRING_E_VERIFY_FAILED);
        CHECK_EQ(raw_record(old_root, "old-svc", "old-acct", after, sizeof after), bn);
        CHECK(memcmp(before, after, bn) == 0);
        CHECK(has_secret(old_root, "old-svc", "old-acct", "") == 0); // (non-empty secret)
        uint8_t got[64];
        size_t gn = 0;
        CHECK_EQ(kget(old_root, "old-svc", "old-acct", got, sizeof got, &gn), 0);
        CHECK(gn == sn && memcmp(got, secret, sn) == 0);
        CHECK_EQ(kexists(new_root, "new-svc", "acct"), 0);
    }
    pion_keyring_test_inject_fault(0);

    // The same failures against an existing destination (OVERWRITE): it keeps its old value.
    CHECK_EQ(kset(new_root, "new-svc", "acct", "previous", 8, PION_KEYRING_POLICY_DEFAULT), 0);
    CHECK_EQ(migrate(&l, new_root, "new-svc", "acct", PION_KEYRING_POLICY_DEFAULT, PION_KEYRING_MIGRATE_DELETE_SOURCE),
             PION_KEYRING_E_ALREADY_EXISTS);
    for (int32_t step = 3; step <= 4; step++) {
        pion_keyring_test_inject_fault(step);
        CHECK(migrate(&l, new_root, "new-svc", "acct", PION_KEYRING_POLICY_DEFAULT,
                      PION_KEYRING_MIGRATE_DELETE_SOURCE | PION_KEYRING_MIGRATE_OVERWRITE) < 0);
        CHECK(has_secret(new_root, "new-svc", "acct", "previous"));
        CHECK_EQ(raw_record(old_root, "old-svc", "old-acct", after, sizeof after), bn);
        CHECK(memcmp(before, after, bn) == 0);
    }
    pion_keyring_test_inject_fault(0);

    // Copy without removing, then again (identical destination: nothing rewritten), then a
    // failed removal of the source (both copies stay), then the real move.
    CHECK_EQ(kdel(new_root, "new-svc", "acct"), 1);
    CHECK_EQ(migrate(&l, new_root, "new-svc", "acct", PION_KEYRING_POLICY_DEFAULT, 0), PION_KEYRING_MIGRATED);
    uint8_t dest1[2048];
    size_t d1 = raw_record(new_root, "new-svc", "acct", dest1, sizeof dest1);
    CHECK_EQ(migrate(&l, new_root, "new-svc", "acct", PION_KEYRING_POLICY_DEFAULT, 0), PION_KEYRING_MIGRATED);
    CHECK_EQ(raw_record(new_root, "new-svc", "acct", after, sizeof after), d1);
    CHECK(memcmp(dest1, after, d1) == 0);
    pion_keyring_test_inject_fault(5);
    CHECK_EQ(migrate(&l, new_root, "new-svc", "acct", PION_KEYRING_POLICY_DEFAULT, PION_KEYRING_MIGRATE_DELETE_SOURCE),
             PION_KEYRING_MIGRATED_SOURCE_NOT_REMOVED);
    CHECK_EQ(raw_record(old_root, "old-svc", "old-acct", after, sizeof after), bn);
    CHECK_EQ(migrate(&l, new_root, "new-svc", "acct", PION_KEYRING_POLICY_DEFAULT, PION_KEYRING_MIGRATE_DELETE_SOURCE),
             PION_KEYRING_MIGRATED_SOURCE_REMOVED);
    CHECK_EQ(kexists(old_root, "old-svc", "old-acct"), 0);
    uint8_t got[64];
    size_t gn = 0;
    CHECK_EQ(kget(new_root, "new-svc", "acct", got, sizeof got, &gn), 0);
    CHECK(gn == sn && memcmp(got, secret, sn) == 0);
    // Source gone: NOT_FOUND, and the destination stays.
    CHECK_EQ(migrate(&l, new_root, "new-svc", "acct", PION_KEYRING_POLICY_DEFAULT, PION_KEYRING_MIGRATE_DELETE_SOURCE),
             PION_KEYRING_E_NOT_FOUND);
    CHECK_EQ(kexists(new_root, "new-svc", "acct"), 1);

    // OVERWRITE replaces a different destination.
    CHECK_EQ(kset(old_root, "o2", "a2", "fresh", 5, PION_KEYRING_POLICY_DEFAULT), 0);
    loc_t l2 = kr_loc(old_root, "o2", "a2");
    CHECK_EQ(migrate(&l2, new_root, "new-svc", "acct", PION_KEYRING_POLICY_DEFAULT, 0), PION_KEYRING_E_ALREADY_EXISTS);
    CHECK_EQ(migrate(&l2, new_root, "new-svc", "acct", PION_KEYRING_POLICY_DEFAULT, PION_KEYRING_MIGRATE_OVERWRITE),
             PION_KEYRING_MIGRATED);
    CHECK(has_secret(new_root, "new-svc", "acct", "fresh"));

    // Source == destination: refused outright. The same entry under another spelling of its
    // root is recognized by the directory's identity before anything is removed: the one copy
    // is never deleted (not even "deleted, then written back"), byte-for-byte.
    CHECK_EQ(migrate(&l2, old_root, "o2", "a2", PION_KEYRING_POLICY_DEFAULT, PION_KEYRING_MIGRATE_DELETE_SOURCE),
             PION_KEYRING_E_INVALID_ARG);
    uint8_t alias_before[2048];
    size_t ab = raw_record(old_root, "o2", "a2", alias_before, sizeof alias_before);
    struct stat alias_st0, alias_st1;
    char alias_path[2048];
    entry_path(old_root, "o2", "a2", alias_path, sizeof alias_path);
    CHECK_EQ(stat(alias_path, &alias_st0), 0);
    CHECK_EQ(migrate(&l2, old_slash, "o2", "a2", PION_KEYRING_POLICY_DEFAULT, PION_KEYRING_MIGRATE_DELETE_SOURCE),
             PION_KEYRING_MIGRATED_SOURCE_KEPT);
    CHECK_EQ(stat(alias_path, &alias_st1), 0);
    CHECK(alias_st0.st_ino == alias_st1.st_ino); // the same file: never removed nor rewritten
    CHECK_EQ(raw_record(old_root, "o2", "a2", after, sizeof after), ab);
    CHECK(memcmp(alias_before, after, ab) == 0);
    CHECK(has_secret(old_root, "o2", "a2", "fresh"));
    // The other way round too (destination spelled plainly, source with the extra separators).
    loc_t l2s = kr_loc(old_slash, "o2", "a2");
    CHECK_EQ(migrate(&l2s, old_root, "o2", "a2", PION_KEYRING_POLICY_DEFAULT, PION_KEYRING_MIGRATE_DELETE_SOURCE),
             PION_KEYRING_MIGRATED_SOURCE_KEPT);
    CHECK(has_secret(old_root, "o2", "a2", "fresh"));

    // A source rewritten between the copy and its removal keeps its newer secret: it is
    // compared under the source's writer lock and left in place.
    CHECK_EQ(kset(old_root, "chg", "a", "orig", 4, PION_KEYRING_POLICY_DEFAULT), 0);
    loc_t lc = kr_loc(old_root, "chg", "a");
    g_hook_root = old_root;
    pion_keyring_test_set_release_hook(rewrite_source, NULL);
    CHECK_EQ(migrate(&lc, new_root, "chg-new", "a", PION_KEYRING_POLICY_DEFAULT, PION_KEYRING_MIGRATE_DELETE_SOURCE),
             PION_KEYRING_MIGRATED_SOURCE_KEPT);
    CHECK(has_secret(old_root, "chg", "a", "NEW"));     // the concurrent update survives
    CHECK(has_secret(new_root, "chg-new", "a", "orig")); // the verified copy of what was read
    // Run again: the newer secret now differs from the destination: nothing replaced, nothing lost.
    CHECK_EQ(migrate(&lc, new_root, "chg-new", "a", PION_KEYRING_POLICY_DEFAULT, PION_KEYRING_MIGRATE_DELETE_SOURCE),
             PION_KEYRING_E_ALREADY_EXISTS);
    CHECK(has_secret(old_root, "chg", "a", "NEW"));
    CHECK_EQ(migrate(&lc, new_root, "chg-new", "a", PION_KEYRING_POLICY_DEFAULT,
                     PION_KEYRING_MIGRATE_DELETE_SOURCE | PION_KEYRING_MIGRATE_OVERWRITE),
             PION_KEYRING_MIGRATED_SOURCE_REMOVED);
    CHECK(has_secret(new_root, "chg-new", "a", "NEW"));
    CHECK_EQ(kexists(old_root, "chg", "a"), 0);

    // A failed rollback is never swallowed: verify fails on an overwrite and the restore of the
    // previous value fails too -> ROLLBACK_FAILED (the source is still intact).
    CHECK_EQ(kset(old_root, "rb", "a", "src", 3, PION_KEYRING_POLICY_DEFAULT), 0);
    CHECK_EQ(kset(new_root, "rb", "a", "old-dest", 8, PION_KEYRING_POLICY_DEFAULT), 0);
    loc_t lr = kr_loc(old_root, "rb", "a");
    pion_keyring_test_inject_fault(4);
    pion_keyring_test_inject_fault(6);
    CHECK_EQ(migrate(&lr, new_root, "rb", "a", PION_KEYRING_POLICY_DEFAULT,
                     PION_KEYRING_MIGRATE_DELETE_SOURCE | PION_KEYRING_MIGRATE_OVERWRITE),
             PION_KEYRING_E_ROLLBACK_FAILED);
    pion_keyring_test_inject_fault(0);
    CHECK_EQ(pion_keyring_test_restore_attempts(), 3); // every restore attempt was made, and failed
    CHECK(has_secret(old_root, "rb", "a", "src"));
    CHECK(has_secret(new_root, "rb", "a", "src")); // the copy the failed restore left in place
    // ... and a new entry whose removal fails is reported the same way.
    pion_keyring_test_inject_fault(4);
    pion_keyring_test_inject_fault(6);
    CHECK_EQ(migrate(&lr, new_root, "rb-fresh", "a", PION_KEYRING_POLICY_DEFAULT, PION_KEYRING_MIGRATE_DELETE_SOURCE),
             PION_KEYRING_E_ROLLBACK_FAILED);
    pion_keyring_test_inject_fault(0);
    CHECK_EQ(pion_keyring_test_restore_attempts(), 3);
    CHECK(has_secret(old_root, "rb", "a", "src"));
    CHECK(has_secret(new_root, "rb-fresh", "a", "src")); // the new entry the failed removal left
    CHECK_EQ(kdel(new_root, "rb-fresh", "a"), 1);
    // Without the restore fault the previous value comes back.
    CHECK_EQ(kset(new_root, "rb", "a", "old-dest", 8, PION_KEYRING_POLICY_DEFAULT), 0);
    pion_keyring_test_inject_fault(4);
    CHECK_EQ(migrate(&lr, new_root, "rb", "a", PION_KEYRING_POLICY_DEFAULT,
                     PION_KEYRING_MIGRATE_DELETE_SOURCE | PION_KEYRING_MIGRATE_OVERWRITE),
             PION_KEYRING_E_VERIFY_FAILED);
    CHECK_EQ(pion_keyring_test_restore_attempts(), 1); // the first attempt put it back
    CHECK(has_secret(new_root, "rb", "a", "old-dest"));
    CHECK(has_secret(old_root, "rb", "a", "src"));

    // Policies that need a person for every read cannot be verified: refused, nothing written.
    CHECK_EQ(migrate(&l2, new_root, "bio", "acct", PION_KEYRING_POLICY_BIOMETRY_ANY, 0),
             PION_KEYRING_E_UNSUPPORTED_POLICY);
    CHECK_EQ(migrate(&l2, new_root, "bio", "acct", PION_KEYRING_POLICY_WHEN_UNLOCKED_THIS_DEVICE_ONLY, 0),
             PION_KEYRING_E_UNSUPPORTED_POLICY); // the file backend enforces DEFAULT only
    CHECK_EQ(kexists(new_root, "bio", "acct"), 0);
    CHECK_EQ(migrate(&l2, new_root, "x", "y", PION_KEYRING_POLICY_DEFAULT, 4), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(migrate(&l2, new_root, "x", "y", 9, 0), PION_KEYRING_E_INVALID_ARG);

    // Malformed locators.
    loc_t bad;
    bad.n = 0;
    CHECK_EQ(migrate(&bad, new_root, "x", "y", PION_KEYRING_POLICY_DEFAULT, 0), PION_KEYRING_E_INVALID_ARG);
    bad = kr_loc(old_root, "o2", "a2");
    bad.n -= 1; // truncated
    CHECK_EQ(migrate(&bad, new_root, "x", "y", PION_KEYRING_POLICY_DEFAULT, 0), PION_KEYRING_E_INVALID_ARG);
    bad = kr_loc(old_root, "o2", "a2");
    loc_str(&bad, "service", "again"); // a key twice
    CHECK_EQ(migrate(&bad, new_root, "x", "y", PION_KEYRING_POLICY_DEFAULT, 0), PION_KEYRING_E_INVALID_ARG);
    bad.n = 0;
    loc_str(&bad, "backend", "3");
    loc_str(&bad, "service", "s");
    loc_str(&bad, "account", "a");
    CHECK_EQ(migrate(&bad, new_root, "x", "y", PION_KEYRING_POLICY_DEFAULT, 0), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(pion_keyring_legacy_delete(PION_KEYRING_LEGACY_KEYRING, bad.b, (int64_t)bad.n), PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(pion_keyring_migrate(9, l2.b, (int64_t)l2.n, FILE_BE, new_root, (int64_t)strlen(new_root), "x", 1, "y", 1,
                                  0, 0),
             PION_KEYRING_E_INVALID_ARG);
    CHECK_EQ(kexists(new_root, "x", "y"), 0);
    CHECK(has_secret(old_root, "o2", "a2", "fresh"));

    // Sources this platform does not have: BACKEND_UNAVAILABLE, nothing written.
    loc_t foreign;
    foreign.n = 0;
    loc_str(&foreign, "path", "C:\\legacy.bin");
    loc_str(&foreign, "alias", "legacy");
    loc_str(&foreign, "service", "s");
    loc_str(&foreign, "account", "a");
    int32_t unavailable[] = {PION_KEYRING_LEGACY_DPAPI_FILE, PION_KEYRING_LEGACY_ANDROID_KEYSTORE,
#if !defined(__APPLE__)
                             PION_KEYRING_LEGACY_MACOS_LOGIN_KEYCHAIN,
#endif
    };
    for (size_t i = 0; i < sizeof unavailable / sizeof unavailable[0]; i++) {
        CHECK_EQ(pion_keyring_legacy_available(unavailable[i]), PION_KEYRING_E_BACKEND_UNAVAILABLE);
        CHECK_EQ(pion_keyring_migrate(unavailable[i], foreign.b, (int64_t)foreign.n, FILE_BE, new_root,
                                      (int64_t)strlen(new_root), "x", 1, "y", 1, 0, PION_KEYRING_MIGRATE_DELETE_SOURCE),
                 PION_KEYRING_E_BACKEND_UNAVAILABLE);
        CHECK_EQ(pion_keyring_legacy_delete(unavailable[i], foreign.b, (int64_t)foreign.n),
                 PION_KEYRING_E_BACKEND_UNAVAILABLE);
    }
    CHECK_EQ(kexists(new_root, "x", "y"), 0);
    CHECK_EQ(pion_keyring_legacy_available(42), PION_KEYRING_E_INVALID_ARG);
#if defined(__linux__)
    // libsecret: the locator is checked first (one `attr.*` at least); the lookup itself only
    // runs against a real Secret Service with PION_KEYRING_SYSTEM_PROBE=1.
    loc_t ls;
    ls.n = 0;
    loc_str(&ls, "schema", "org.example.Legacy");
    CHECK_EQ(pion_keyring_migrate(PION_KEYRING_LEGACY_LIBSECRET, ls.b, (int64_t)ls.n, FILE_BE, new_root,
                                  (int64_t)strlen(new_root), "x", 1, "y", 1, 0, 0),
             PION_KEYRING_E_INVALID_ARG);
    int32_t la = pion_keyring_legacy_available(PION_KEYRING_LEGACY_LIBSECRET);
    CHECK(la == 0 || la == PION_KEYRING_E_BACKEND_UNAVAILABLE);
    printf("libsecret: %s\n", la == 0 ? "loadable" : "not installed (BACKEND_UNAVAILABLE)");
#endif

    // Concurrent moves of one source: every caller succeeds or finds it gone; the destination
    // ends up holding the secret and the source is gone.
    CHECK_EQ(kset(old_root, "race-svc", "race", "racing", 6, PION_KEYRING_POLICY_DEFAULT), 0);
    mig_race_t r[4];
    pthread_t th[4];
    for (int i = 0; i < 4; i++) {
        r[i].loc = kr_loc(old_root, "race-svc", "race");
        r[i].root = new_root;
        r[i].rc = 0;
        CHECK_EQ(pthread_create(&th[i], NULL, mig_racer, &r[i]), 0);
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
        CHECK(r[i].rc == PION_KEYRING_MIGRATED_SOURCE_REMOVED || r[i].rc == PION_KEYRING_E_NOT_FOUND);
    }
    CHECK(has_secret(new_root, "new-svc", "race", "racing"));
    CHECK_EQ(kexists(old_root, "race-svc", "race"), 0);
}

static void probe_libsecret(void) {
#if defined(__linux__)
    // Opt-in (PION_KEYRING_SYSTEM_PROBE=1): looks up an item that does not exist.
    loc_t ls;
    ls.n = 0;
    loc_str(&ls, "attr.pion-keyring-probe", "does-not-exist");
    int64_t n = 0;
    int32_t st = 0;
    void *p = pion_keyring_legacy_read(PION_KEYRING_LEGACY_LIBSECRET, ls.b, (int64_t)ls.n, &n, &st);
    printf("libsecret probe: status %d\n", (int)st);
    CHECK(p == NULL && (st == PION_KEYRING_E_NOT_FOUND || st == PION_KEYRING_E_BACKEND_UNAVAILABLE));
#endif
}

// The two macOS keychains (data-protection, login) a migration must keep apart, through the
// test double (the same code paths as the real SecItem primitives; every platform).
static int fkc_has(int dp, const char *svc, const char *acct, const char *want) {
    uint8_t got[64];
    int64_t n = 0;
    int32_t rc = pion_keyring_test_fake_keychain_get(dp, svc, (int64_t)strlen(svc), acct, (int64_t)strlen(acct), got,
                                                     sizeof got, &n);
    if (want == NULL) {
        return rc == 0;
    }
    return rc == 1 && n == (int64_t)strlen(want) && memcmp(got, want, (size_t)n) == 0;
}

static void fkc_put(int dp, const char *svc, const char *acct, const char *v) {
    CHECK_EQ(pion_keyring_test_fake_keychain_put(dp, svc, (int64_t)strlen(svc), acct, (int64_t)strlen(acct),
                                                 (const uint8_t *)v, (int64_t)strlen(v)),
             0);
}

static void check_dp_unavailable(void) {
    const int32_t dp = PION_KEYRING_BACKEND_APPLE_DATA_PROTECTION;
    const int32_t unavailable = PION_KEYRING_E_BACKEND_UNAVAILABLE;
    int64_t len = -1;
    int32_t st = 0;
    void *p = pion_keyring_get(dp, NULL, 0, "s", 1, "a", 1, "", 0, &len, &st);
    CHECK(p == NULL);
    pion_keyring_free(p, len);
    CHECK_EQ(len, 0);
    CHECK_EQ(st, unavailable);
    CHECK_EQ(pion_keyring_set(dp, NULL, 0, "s", 1, "a", 1, (const uint8_t *)"v", 1, 0, "", 0), unavailable);
    CHECK_EQ(pion_keyring_exists(dp, NULL, 0, "s", 1, "a", 1), unavailable);
    CHECK_EQ(pion_keyring_delete(dp, NULL, 0, "s", 1, "a", 1), unavailable);
}

static void test_apple_data_protection(void) {
    const int32_t dp = PION_KEYRING_BACKEND_APPLE_DATA_PROTECTION;
    CHECK(strcmp(pion_keyring_backend_name(dp), "apple-data-protection") == 0);
#if !defined(__APPLE__)
    CHECK_EQ(pion_keyring_capabilities(dp), 0);
    CHECK_EQ(pion_keyring_policy_status(dp, PION_KEYRING_POLICY_DEFAULT), PION_KEYRING_E_BACKEND_UNAVAILABLE);
    check_dp_unavailable();
#endif
    CHECK_EQ(pion_keyring_test_fake_keychain(1), 0);
    CHECK((pion_keyring_capabilities(dp) & PION_KEYRING_CAP_AVAILABLE) != 0);
    fkc_put(0, "s", "a", "login");
    CHECK_EQ(pion_keyring_exists(dp, NULL, 0, "s", 1, "a", 1), 0);
    CHECK_EQ(pion_keyring_delete(dp, NULL, 0, "s", 1, "a", 1), 0);

    CHECK_EQ(pion_keyring_set(dp, NULL, 0, "s", 1, "a", 1, (const uint8_t *)"old", 3, 0, "", 0), 0);
    pion_keyring_test_inject_fault(10);
    CHECK_EQ(pion_keyring_set(dp, NULL, 0, "s", 1, "a", 1, (const uint8_t *)"new", 3, 0, "", 0), PION_KEYRING_E_IO);
    CHECK_EQ(pion_keyring_set_with_flags(dp, NULL, 0, "s", 1, "a", 1, (const uint8_t *)"new", 3,
                                        0, "", 0, PION_KEYRING_SET_MIRROR_LEGACY), PION_KEYRING_E_BACKEND_UNAVAILABLE);
    int64_t len = 0;
    int32_t st = 0;
    void *p = pion_keyring_get(dp, NULL, 0, "s", 1, "a", 1, "Read secret", 11, &len, &st);
    CHECK_EQ(st, 0);
    CHECK(p != NULL && len == 3 && memcmp(p, "old", 3) == 0);
    pion_keyring_free(p, len);
    CHECK_EQ(pion_keyring_exists(dp, NULL, 0, "s", 1, "a", 1), 1);
    CHECK_EQ(pion_keyring_delete(dp, NULL, 0, "s", 1, "a", 1), 1);
    CHECK(fkc_has(0, "s", "a", "login"));

    CHECK_EQ(pion_keyring_test_fake_keychain(2), 0);
    fkc_put(0, "s", "a", "login");
    check_dp_unavailable();
    CHECK(fkc_has(0, "s", "a", "login"));
    CHECK_EQ(pion_keyring_test_fake_keychain(0), 0);
}

static int32_t migrate_login(const char *src_svc, const char *dst_svc, const char *acct, int32_t flags) {
    loc_t l;
    l.n = 0;
    loc_str(&l, "service", src_svc);
    loc_str(&l, "account", acct);
    return pion_keyring_migrate(PION_KEYRING_LEGACY_MACOS_LOGIN_KEYCHAIN, l.b, (int64_t)l.n, SYS_BE, NULL, 0, dst_svc,
                                (int64_t)strlen(dst_svc), acct, (int64_t)strlen(acct), PION_KEYRING_POLICY_DEFAULT, flags);
}

static void test_macos_keychains_double(void) {
    // 1. Only the login keychain holds the item, same names, DELETE_SOURCE: the destination
    //    is the data-protection keychain alone, so it is written there and verified there (no
    //    login fallback mistaking the source for an "already migrated" copy); only then the
    //    login item goes.
    CHECK_EQ(pion_keyring_test_fake_keychain(1), 0);
    CHECK_EQ(pion_keyring_legacy_available(PION_KEYRING_LEGACY_MACOS_LOGIN_KEYCHAIN), 0);
    fkc_put(0, "svc", "acct", "login-secret");
    CHECK_EQ(migrate_login("svc", "svc", "acct", PION_KEYRING_MIGRATE_DELETE_SOURCE), PION_KEYRING_MIGRATED_SOURCE_REMOVED);
    CHECK(fkc_has(1, "svc", "acct", "login-secret"));
    CHECK(fkc_has(0, "svc", "acct", NULL));

    // 2. The data-protection keychain holds an older value, OVERWRITE without DELETE_SOURCE:
    //    the login item is left alone (no "drop the stale login copy" side effect).
    CHECK_EQ(pion_keyring_test_fake_keychain(1), 0);
    fkc_put(1, "svc", "acct", "dp-old");
    fkc_put(0, "svc", "acct", "login-secret");
    CHECK_EQ(migrate_login("svc", "svc", "acct", 0), PION_KEYRING_E_ALREADY_EXISTS);
    CHECK_EQ(migrate_login("svc", "svc", "acct", PION_KEYRING_MIGRATE_OVERWRITE), PION_KEYRING_MIGRATED);
    CHECK(fkc_has(1, "svc", "acct", "login-secret"));
    CHECK(fkc_has(0, "svc", "acct", "login-secret"));
    // ... and a failed verification puts the data-protection value back, login untouched.
    fkc_put(1, "svc", "acct", "dp-old");
    pion_keyring_test_inject_fault(4);
    CHECK_EQ(migrate_login("svc", "svc", "acct", PION_KEYRING_MIGRATE_OVERWRITE | PION_KEYRING_MIGRATE_DELETE_SOURCE),
             PION_KEYRING_E_VERIFY_FAILED);
    CHECK(fkc_has(1, "svc", "acct", "dp-old"));
    CHECK(fkc_has(0, "svc", "acct", "login-secret"));

    // 2b. The keychain is fixed once, by the destination snapshot: when the rollback's
    //     data-protection removal reports "no data-protection keychain", it is an error, never a
    //     switch to the login keychain (which holds the source).
    CHECK_EQ(pion_keyring_test_fake_keychain(1), 0);
    fkc_put(0, "svc", "acct", "login-secret");
    pion_keyring_test_inject_fault(4);
    pion_keyring_test_inject_fault(8);
    CHECK_EQ(migrate_login("svc", "svc", "acct", 0), PION_KEYRING_E_ROLLBACK_FAILED);
    pion_keyring_test_inject_fault(0);
    CHECK_EQ(pion_keyring_test_restore_attempts(), 3);
    CHECK(fkc_has(0, "svc", "acct", "login-secret"));  // the source, untouched
    CHECK(fkc_has(1, "svc", "acct", "login-secret"));  // the copy the failed rollback left

    // 3. No data-protection keychain (unentitled process): the destination is the login
    //    keychain itself, so the same names are one item: never rewritten, never removed.
    CHECK_EQ(pion_keyring_test_fake_keychain(2), 0);
    fkc_put(0, "svc", "acct", "only-copy");
    CHECK_EQ(migrate_login("svc", "svc", "acct", PION_KEYRING_MIGRATE_DELETE_SOURCE), PION_KEYRING_MIGRATED_SOURCE_KEPT);
    CHECK(fkc_has(0, "svc", "acct", "only-copy"));
    //    Other names there are a real move inside the login keychain.
    CHECK_EQ(migrate_login("svc", "svc2", "acct", PION_KEYRING_MIGRATE_DELETE_SOURCE),
             PION_KEYRING_MIGRATED_SOURCE_REMOVED);
    CHECK(fkc_has(0, "svc2", "acct", "only-copy"));
    CHECK(fkc_has(0, "svc", "acct", NULL));

    CHECK_EQ(pion_keyring_test_fake_keychain(0), 0);
#if !defined(__APPLE__)
    CHECK_EQ(pion_keyring_legacy_available(PION_KEYRING_LEGACY_MACOS_LOGIN_KEYCHAIN), PION_KEYRING_E_BACKEND_UNAVAILABLE);
#endif
}

static void test_legacy_write_modes(void) {
    const char *svc = "write", *acct = "a";
    const uint8_t *value = (const uint8_t *)"new";
    CHECK_EQ(pion_keyring_test_fake_keychain(1), 0);
    fkc_put(0, svc, acct, "old");
    CHECK_EQ(pion_keyring_set_with_flags(SYS_BE, NULL, 0, svc, 5, acct, 1, value, 3,
                                         PION_KEYRING_POLICY_DEFAULT, NULL, 0, PION_KEYRING_SET_KEEP_LEGACY), 0);
    CHECK(fkc_has(1, svc, acct, "new"));
    CHECK(fkc_has(0, svc, acct, "old"));

    for (int32_t policy = PION_KEYRING_POLICY_WHEN_UNLOCKED_THIS_DEVICE_ONLY;
         policy <= PION_KEYRING_POLICY_USER_PRESENCE; ++policy) {
        CHECK_EQ(pion_keyring_set_with_flags(SYS_BE, NULL, 0, svc, 5, acct, 1, NULL, 0, policy, NULL, 0,
                                             PION_KEYRING_SET_MIRROR_LEGACY), PION_KEYRING_E_UNSUPPORTED_POLICY);
    }
    CHECK_EQ(pion_keyring_set_with_flags(SYS_BE, NULL, 0, svc, 5, acct, 1, NULL, 0,
                                         PION_KEYRING_POLICY_DEFAULT, NULL, 0,
                                         PION_KEYRING_SET_KEEP_LEGACY | PION_KEYRING_SET_MIRROR_LEGACY),
             PION_KEYRING_E_INVALID_ARG);
    CHECK(fkc_has(1, svc, acct, "new"));
    CHECK(fkc_has(0, svc, acct, "old"));

    pion_keyring_test_inject_fault(9);
    CHECK_EQ(pion_keyring_set_with_flags(SYS_BE, NULL, 0, svc, 5, acct, 1, NULL, 0,
                                         PION_KEYRING_POLICY_DEFAULT, NULL, 0, PION_KEYRING_SET_MIRROR_LEGACY),
             PION_KEYRING_E_IO);
    CHECK(fkc_has(1, svc, acct, ""));
    CHECK(fkc_has(0, svc, acct, "old"));
    CHECK_EQ(pion_keyring_set_with_flags(SYS_BE, NULL, 0, svc, 5, acct, 1, value, 3,
                                         PION_KEYRING_POLICY_DEFAULT, NULL, 0, PION_KEYRING_SET_MIRROR_LEGACY), 0);
    CHECK(fkc_has(1, svc, acct, "new"));
    CHECK(fkc_has(0, svc, acct, "new"));

    CHECK_EQ(pion_keyring_set(SYS_BE, NULL, 0, svc, 5, acct, 1, NULL, 0,
                              PION_KEYRING_POLICY_DEFAULT, NULL, 0), 0);
    CHECK(fkc_has(1, svc, acct, ""));
    CHECK(fkc_has(0, svc, acct, NULL));
    CHECK_EQ(pion_keyring_test_fake_keychain(2), 0);
    fkc_put(0, svc, acct, "old");
    CHECK_EQ(pion_keyring_set_with_flags(SYS_BE, NULL, 0, svc, 5, acct, 1, value, 3,
                                         PION_KEYRING_POLICY_DEFAULT, NULL, 0, PION_KEYRING_SET_MIRROR_LEGACY),
             PION_KEYRING_E_BACKEND_UNAVAILABLE);
    CHECK(fkc_has(0, svc, acct, "old"));
    CHECK_EQ(pion_keyring_set_with_flags(SYS_BE, NULL, 0, svc, 5, acct, 1, value, 3,
                                         PION_KEYRING_POLICY_DEFAULT, NULL, 0, PION_KEYRING_SET_KEEP_LEGACY), 0);
    CHECK(fkc_has(0, svc, acct, "new"));
    CHECK_EQ(pion_keyring_test_fake_keychain(0), 0);

    CHECK_EQ(pion_keyring_set_with_flags(FILE_BE, g_root, (int64_t)strlen(g_root), svc, 5, acct, 1, value, 3,
                                         PION_KEYRING_POLICY_DEFAULT, NULL, 0, PION_KEYRING_SET_KEEP_LEGACY), 0);
    CHECK_EQ(pion_keyring_set_with_flags(FILE_BE, g_root, (int64_t)strlen(g_root), svc, 5, acct, 1, NULL, 0,
                                         PION_KEYRING_POLICY_DEFAULT, NULL, 0, PION_KEYRING_SET_MIRROR_LEGACY),
             PION_KEYRING_E_BACKEND_UNAVAILABLE);
}

static void check_credman_locator(const loc_t *l, int32_t want) {
    int64_t n = -1;
    int32_t st = 0;
    const int32_t source = PION_KEYRING_LEGACY_WINDOWS_CREDENTIAL;
    CHECK(pion_keyring_legacy_read(source, l->b, (int64_t)l->n, &n, &st) == NULL);
    CHECK_EQ(st, want);
    CHECK_EQ(n, 0);
    CHECK_EQ(pion_keyring_legacy_delete(source, l->b, (int64_t)l->n), want);
    CHECK_EQ(pion_keyring_migrate(source, l->b, (int64_t)l->n, SYS_BE, NULL, 0, "s", 1, "a", 1,
                                  PION_KEYRING_POLICY_DEFAULT, 0), want);
}

static void test_credman_locators(void) {
    CHECK_EQ(pion_keyring_legacy_available(PION_KEYRING_LEGACY_WINDOWS_CREDENTIAL),
             PION_KEYRING_E_BACKEND_UNAVAILABLE);
    loc_t loc = { .n = 0 };
    check_credman_locator(&loc, PION_KEYRING_E_INVALID_ARG);
    loc_str(&loc, "target", "");
    check_credman_locator(&loc, PION_KEYRING_E_INVALID_ARG);
    loc.n = 0;
    loc_put(&loc, "target", "a\0b", 3);
    check_credman_locator(&loc, PION_KEYRING_E_INVALID_ARG);
    loc.n = 0;
    loc_str(&loc, "target", "\xc0\xaf");
    check_credman_locator(&loc, PION_KEYRING_E_INVALID_ARG);
    loc.n = 0;
    loc_str(&loc, "target", "raw/目标");
    check_credman_locator(&loc, PION_KEYRING_E_BACKEND_UNAVAILABLE);
    loc_str(&loc, "extra", "field");
    check_credman_locator(&loc, PION_KEYRING_E_INVALID_ARG);
    uint8_t target[PION_KEYRING_MAX_LEGACY_TARGET + 1];
    memset(target, 'x', sizeof target);
    loc.n = 0;
    loc_put(&loc, "target", target, sizeof target - 1);
    check_credman_locator(&loc, PION_KEYRING_E_BACKEND_UNAVAILABLE);
    loc.n = 0;
    loc_put(&loc, "target", target, sizeof target);
    check_credman_locator(&loc, PION_KEYRING_E_INVALID_ARG);
}

int main(void) {
    const char *tmp = getenv("TMPDIR");
    if (tmp == NULL || tmp[0] == 0) {
        tmp = "/tmp";
    }
    snprintf(g_base, sizeof(g_base), "%s/pion_keyring_test.XXXXXX", tmp);
    if (mkdtemp(g_base) == NULL) {
        perror("mkdtemp");
        return 1;
    }
    snprintf(g_root, sizeof(g_root), "%s/root", g_base);
    if (mkdir(g_root, 0700) != 0) {
        perror("mkdir");
        return 1;
    }

    test_static();
    test_validation();
    test_roundtrip();
    test_traversal();
    test_attacks();
    test_corrupt();
    test_policies();
    test_zeroing();
    test_default_root();
    test_threads();
    test_migration();
    test_apple_data_protection();
    test_macos_keychains_double();
    test_legacy_write_modes();
    test_credman_locators();
    const char *probe = getenv("PION_KEYRING_SYSTEM_PROBE");
    if (probe != NULL && strcmp(probe, "1") == 0) {
        probe_system();
        probe_libsecret();
    }

    rm_tree(g_base);
    if (g_failed != 0) {
        printf("keyring C tests: %d of %d checks FAILED\n", g_failed, g_checks);
        return 1;
    }
    printf("keyring C tests: %d checks passed\n", g_checks);
    return 0;
}
