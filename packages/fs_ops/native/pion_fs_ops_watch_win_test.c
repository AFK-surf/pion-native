// Standalone Windows C11 test for pion_fs_ops: FsWatch (ReadDirectoryChangesW backend), paths past
// MAX_PATH, files in use elsewhere, exact times, and the operations under a root.
// Built and executed on Windows CI with -std=c11 -O2 -Wall -Wextra -Werror.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "pion_fs_ops.h"

static int g_checks = 0;
static int g_failures = 0;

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

// Mode (0) and nanoseconds (1) out of the record, at any address.
static int64_t meta_at(const uint8_t *raw, int i) {
    int64_t v;
    memcpy(&v, raw + 8 * i, 8);
    return v;
}

static int frame_has_path(const uint8_t *buf, int64_t len, const char *want, int *out_ov) {
    if (buf == NULL || len < PION_FS_OPS_WATCH_FRAME_HEADER) {
        return 0;
    }
    uint32_t flags = 0, tok_len = 0, count = 0;
    memcpy(&flags, buf + 0, 4);
    memcpy(&tok_len, buf + 4, 4);
    memcpy(&count, buf + 8, 4);
    if (out_ov && (flags & PION_FS_OPS_WATCH_FLAG_OVERFLOW) != 0) {
        *out_ov = 1;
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
        if (want != NULL && strlen(want) == (size_t)plen && memcmp(buf + off, want, (size_t)plen) == 0) {
            return 1;
        }
        off += (size_t)plen + 1;
    }
    return 0;
}

typedef struct wake_arg {
    int64_t handle;
    DWORD delay_ms;
} wake_arg_t;

static DWORD WINAPI wake_thread(LPVOID p) {
    wake_arg_t *a = (wake_arg_t *)p;
    Sleep(a->delay_ms);
    (void)pion_fs_ops_watch_wake(a->handle);
    return 0;
}

static DWORD WINAPI block_poll_thread(LPVOID p) {
    int64_t h = *(int64_t *)p;
    int64_t n = 0;
    int32_t st = 0;
    void *fb = pion_fs_ops_watch_poll(h, 5000, &n, &st);
    if (fb != NULL) {
        pion_fs_ops_free(fb);
    }
    return 0;
}

static char *cat(char *out, size_t cap, const char *a, const char *b) {
    int n = snprintf(out, cap, "%s%s", a, b);
    CHECK(n > 0 && (size_t)n < cap);
    return out;
}

static int file_is(const char *path, const char *want) {
    int64_t n = 0;
    int32_t st = 0;
    char *b = (char *)pion_fs_ops_read_file(L(path), 1 << 20, &n, &st);
    int same = b != NULL && st == 0 && n == (int64_t)strlen(want) && memcmp(b, want, (size_t)n) == 0;
    pion_fs_ops_free(b);
    return same;
}

// A directory tree deeper than MAX_PATH, by full path and under a root, with either separator.
static void test_long_paths(const char *root) {
    static char deep[2048], file[2100], other[2100], rel[2048];
    cat(deep, sizeof(deep), root, "");
    rel[0] = 0;
    for (int i = 0; i < 8; i++) {
        size_t at = strlen(deep), rat = strlen(rel);
        snprintf(deep + at, sizeof(deep) - at, "%clevel-%d-%s", i % 2 ? '/' : '\\', i, "0123456789012345678901234567890123456789");
        snprintf(rel + rat, sizeof(rel) - rat, "%slevel-%d-%s", i ? "/" : "", i, "0123456789012345678901234567890123456789");
    }
    CHECK(strlen(deep) > 2 * MAX_PATH - 100);
    CHECK_EQ(pion_fs_ops_mkdir(L(deep), 0, 1), 0);
    CHECK_EQ(pion_fs_ops_mkdir(L(deep), 0, 1), 0);
    cat(file, sizeof(file), deep, "/a.txt");
    cat(other, sizeof(other), deep, "\\.\\x\\..\\b.txt"); // resolved before the prefix goes on
    CHECK_EQ(pion_fs_ops_write_file_atomic(L(file), (const uint8_t *)"deep", 4, -1, 1), 0);
    CHECK(file_is(file, "deep"));
    CHECK_EQ(pion_fs_ops_rename(L(file), L(other), 1), 0);
    cat(other, sizeof(other), deep, "\\b.txt");
    CHECK(file_is(other, "deep"));
    CHECK_EQ(pion_fs_ops_same_volume(L(root), L(root)), 1);
    CHECK_EQ(pion_fs_ops_same_volume(L(other), L(root)), 1);

    char leaf[2100], leaf2[2100];
    cat(leaf, sizeof(leaf), rel, "/b.txt");
    cat(leaf2, sizeof(leaf2), rel, "/sub/c.txt");
    CHECK_EQ(pion_fs_ops_publish_noreplace_under(L(root), L(leaf), L(leaf2), 1), 0);
    CHECK_EQ(pion_fs_ops_write_atomic_under(L(root), L(leaf), (const uint8_t *)"again", 5, 0, 1), 0);
    CHECK(file_is(other, "again"));
    CHECK_EQ(pion_fs_ops_publish_noreplace_under(L(root), L(leaf), L(leaf2), 1), PION_FS_OPS_E_ALREADY_EXISTS);
    CHECK_EQ(pion_fs_ops_publish_replace_under(L(root), L(leaf), L(leaf2), 1), 0);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(root), L("stage-dir/sub"), 0700, 1, 0), 0);
    CHECK_EQ(pion_fs_ops_write_atomic_under(L(root), L("stage-dir/sub/file"), (const uint8_t *)"dir", 3, 0, 0), 0);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(root), L("empty-dir"), 0700, 1, 0), 0);
    CHECK_EQ(pion_fs_ops_publish_dir_noreplace_under(L(root), L("stage-dir"), L(leaf2)), PION_FS_OPS_E_ALREADY_EXISTS);
    CHECK_EQ(pion_fs_ops_publish_dir_noreplace_under(L(root), L("stage-dir"), L("empty-dir")), PION_FS_OPS_E_ALREADY_EXISTS);
    CHECK_EQ(pion_fs_ops_publish_dir_noreplace_under(L(root), L("stage-dir"), L(rel)), PION_FS_OPS_E_ALREADY_EXISTS);
    CHECK_EQ(pion_fs_ops_publish_dir_noreplace_under(L(root), L("stage-dir"), L("published-dir")), 0);
    CHECK_EQ(pion_fs_ops_rmdir_under(L(root), L("stage-dir")), PION_FS_OPS_E_NOT_FOUND);
    char published[2100];
    cat(published, sizeof(published), root, "/published-dir/sub/file");
    CHECK(file_is(published, "dir"));
    // The deep directory as a root of its own, and one with the prefix already there.
    CHECK_EQ(pion_fs_ops_write_atomic_under(L(deep), L("sub/d.txt"), (const uint8_t *)"d", 1, 0, 0), 0);
    char prefixed[2100];
    cat(prefixed, sizeof(prefixed), "\\\\?\\", other);
    for (char *c = prefixed; *c != 0; c++) {
        *c = *c == '/' ? '\\' : *c;
    }
    CHECK_EQ(pion_fs_ops_write_file_atomic(L(prefixed), (const uint8_t *)"p", 1, -1, 0), 0);
    CHECK(file_is(other, "p"));
    int64_t wh = pion_fs_ops_watch_open(L(deep), NULL, 0);
    CHECK(wh > 0);
    CHECK_EQ(pion_fs_ops_watch_close(wh), 0);
}

// A file that someone holds without sharing it is Busy, not a missing permission.
static void test_in_use(const char *root) {
    char path[700];
    cat(path, sizeof(path), root, "\\held.txt");
    CHECK_EQ(pion_fs_ops_write_file_atomic(L(path), (const uint8_t *)"x", 1, -1, 0), 0);
    HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(h != INVALID_HANDLE_VALUE);
    int64_t n = 0;
    int32_t st = 0;
    CHECK(pion_fs_ops_read_file(L(path), 100, &n, &st) == NULL);
    CHECK_EQ(st, PION_FS_OPS_E_BUSY);
    CHECK_EQ(pion_fs_ops_open_ro_under(L(root), L("held.txt"), &n), PION_FS_OPS_E_BUSY);
    CHECK_EQ(pion_fs_ops_unlink_under(L(root), L("held.txt")), PION_FS_OPS_E_BUSY);
    CHECK_EQ(pion_fs_ops_publish_noreplace_under(L(root), L("held.txt"), L("moved.txt"), 1), PION_FS_OPS_E_BUSY);
    CloseHandle(h);
    CHECK_EQ(pion_fs_ops_publish_noreplace_under(L(root), L("held.txt"), L("moved.txt"), 1), 0);
}

static void test_under_root(const char *root) {
    CHECK_EQ(pion_fs_ops_mkdir_under(L(root), L("m/n"), 0, 0, 1), PION_FS_OPS_E_NOT_FOUND);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(root), L("m/n"), 0, 1, 1), 0);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(root), L("m/n"), 0, 1, 1), 0);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(root), L("m/n"), 0, 0, 1), PION_FS_OPS_E_ALREADY_EXISTS);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(root), L("../n"), 0, 1, 1), PION_FS_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(root), L("C:/n"), 0, 1, 1), PION_FS_OPS_E_INVALID_INPUT);

    // Times to 100 ns, the write bit, and what is read back is what is there.
    CHECK_EQ(pion_fs_ops_write_atomic_under(L(root), L("m/f"), (const uint8_t *)"x", 1, 0, 1), 0);
    uint8_t raw[17] = {0}; // written at an odd address
    CHECK_EQ(pion_fs_ops_set_meta_under(L(root), L("m/f"), 0444, 1798208146463016789LL, raw + 1), 0);
    CHECK_EQ(meta_at(raw + 1, 1), 1798208146463016700LL);
    CHECK_EQ(meta_at(raw + 1, 0) & 0222, 0);
    CHECK_EQ(pion_fs_ops_set_meta_under(L(root), L("m/f"), -1, 5000000000LL, raw + 1), 0);
    CHECK_EQ(meta_at(raw + 1, 1), 5000000000LL);
    CHECK_EQ(meta_at(raw + 1, 0) & 0222, 0);
    CHECK_EQ(pion_fs_ops_set_meta_under(L(root), L("m/f"), 0644, -1500000000LL, raw + 1), 0);
    CHECK_EQ(meta_at(raw + 1, 1), -1500000000LL);
    CHECK((meta_at(raw + 1, 0) & 0200) != 0);
    CHECK_EQ(pion_fs_ops_set_meta_under(L(root), L("m"), -1, 7000000000LL, raw + 1), 0);
    CHECK_EQ(meta_at(raw + 1, 1), 7000000000LL);

    // Flushes: directories through a handle that may write, a file through a writable one only.
    CHECK_EQ(pion_fs_ops_sync_dir_under(L(root), L("m"), 0), 0);
    CHECK_EQ(pion_fs_ops_sync_dir_under(L(root), L(""), 1), 0);
    CHECK_EQ(pion_fs_ops_sync_dir_under(L(root), L("none"), 0), PION_FS_OPS_E_NOT_FOUND);
    int64_t f = pion_fs_ops_create_excl_open_under(L(root), L("m/rw"), 0);
    CHECK(f > 0);
    CHECK_EQ(pion_fs_ops_file_full_fsync(f), 0);
    CHECK_EQ(pion_fs_ops_file_close(f), 0);
    CHECK_EQ(pion_fs_ops_file_full_fsync(f), PION_FS_OPS_E_BAD_HANDLE);

    // Links need a privilege or the developer mode: without either only the refusal is checked.
    int32_t rc = pion_fs_ops_symlink_under(L(root), L("../m"), L("links/way"), 1, 1);
    if (rc != 0) {
        CHECK_EQ(rc, PION_FS_OPS_E_PERMISSION);
        printf("symbolic links: skipped, not permitted here\n");
        return;
    }
    int64_t n = 0;
    int32_t st = 0;
    char *t = (char *)pion_fs_ops_readlink_under(L(root), L("links/way"), &n, &st);
    CHECK(t != NULL && st == 0 && n == 4 && memcmp(t, "..\\m", 4) == 0);
    pion_fs_ops_free(t);
    CHECK_EQ(pion_fs_ops_symlink_under(L(root), L("x"), L("links/way"), 0, 1), PION_FS_OPS_E_ALREADY_EXISTS);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(root), L("links/way/n"), 0, 1, 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_mkdir_under(L(root), L("links/way"), 0, 1, 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_symlink_under(L(root), L("x"), L("links/way/n"), 0, 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_set_meta_under(L(root), L("links/way"), -1, 0, raw + 1), PION_FS_OPS_E_SYMLINK_LOOP);
    CHECK_EQ(pion_fs_ops_sync_dir_under(L(root), L("links/way"), 0), PION_FS_OPS_E_SYMLINK_LOOP);
}

static void test_link_or_copy_win(const char *root) {
    char dir[600], src[800], dst[800];
    snprintf(dir, sizeof dir, "%s\\loc", root);
    CHECK_EQ(pion_fs_ops_mkdir(L(dir), 0700, 0), 0);
    snprintf(src, sizeof src, "%s\\src.txt", dir);
    snprintf(dst, sizeof dst, "%s\\dst.txt", dir);
    const uint8_t payload[] = "win-link-or-copy";
    CHECK_EQ(pion_fs_ops_write_file_atomic(L(src), payload, 16, -1, 0), 0);

    // Same-volume hard link succeeds (proves staged hard-link rename works cleanly on NTFS) and
    // leaves no staging temporary behind.
    CHECK_EQ(pion_fs_ops_link_or_copy(L(src), L(dst)), PION_FS_OPS_LINK_HARD);
    CHECK_EQ(pion_fs_ops_link_or_copy(L(src), L(dst)), PION_FS_OPS_E_ALREADY_EXISTS);
    int64_t rn = 0;
    int32_t rst = 0;
    uint8_t *got = (uint8_t *)pion_fs_ops_read_file(L(dst), 64, &rn, &rst);
    CHECK(got != NULL && rst == 0 && rn == 16 && memcmp(got, payload, 16) == 0);
    pion_fs_ops_free(got);

    // Verify only src.txt and dst.txt exist in dir (zero leftover .pion-fs-link.* temporaries).
    int64_t dn = 0;
    int32_t dst_st = 0;
    uint8_t *ents = (uint8_t *)pion_fs_ops_read_dir(L(dir), 1, &dn, &dst_st);
    CHECK(ents != NULL && dst_st == 0);
    int count = 0;
    if (ents != NULL) {
        int64_t at = 0;
        while (at + PION_FS_OPS_DIRENT_HEADER < dn) {
            int32_t nl = 0;
            memcpy(&nl, ents + at, sizeof nl);
            int64_t next = at + PION_FS_OPS_DIRENT_HEADER + nl + 1;
            if (nl < 0 || next > dn) {
                break;
            }
            const char *name = (const char *)(ents + at + PION_FS_OPS_DIRENT_HEADER);
            CHECK(strncmp(name, ".pion-fs-link.", 14) != 0);
            count++;
            at = next;
        }
        pion_fs_ops_free(ents);
    }
    CHECK_EQ(count, 2);

    // Cross-device classification on Windows: ERROR_NOT_SAME_DEVICE (17) is true, 18 is false.
    CHECK_EQ(pion_fs_ops_is_cross_device_status(PION_FS_OPS_E_OS_BASE - 17), 1);
    CHECK_EQ(pion_fs_ops_is_cross_device_status(PION_FS_OPS_E_OS_BASE - 18), 0);
}

int main(void) {
    char tmp[MAX_PATH];
    DWORD tn = GetTempPathA((DWORD)sizeof(tmp), tmp);
    CHECK(tn > 0 && tn < sizeof(tmp));

    char root[512];
    snprintf(root, sizeof(root), "%spion_fs_watch_win_%lu", tmp, (unsigned long)GetCurrentProcessId());
    (void)pion_fs_ops_remove(L(root), 1);
    CHECK_EQ(pion_fs_ops_mkdir(L(root), 0, 1), 0);

    // Validation
    char missing[600];
    snprintf(missing, sizeof(missing), "%s\\missing_dir", root);
    CHECK_EQ(pion_fs_ops_watch_open(L(missing), NULL, 0), PION_FS_OPS_E_NOT_FOUND);
    CHECK_EQ(pion_fs_ops_watch_open(L(""), NULL, 0), PION_FS_OPS_E_INVALID_INPUT);

    char file_p[600];
    snprintf(file_p, sizeof(file_p), "%s\\not_a_dir.txt", root);
    CHECK_EQ(pion_fs_ops_write_file_atomic(L(file_p), (const uint8_t *)"x", 1, -1, 0), 0);
    CHECK_EQ(pion_fs_ops_watch_open(L(file_p), NULL, 0), PION_FS_OPS_E_NOT_DIR);
    CHECK_EQ(pion_fs_ops_remove(L(file_p), 0), 0);

    // Non-empty since_token -> overflow
    const uint8_t bogus[4] = { 1, 2, 3, 4 };
    int64_t wh_tok = pion_fs_ops_watch_open(L(root), bogus, 4);
    CHECK(wh_tok > 0);
    int64_t n = 0;
    int32_t st = 0;
    uint8_t *fb = (uint8_t *)pion_fs_ops_watch_poll(wh_tok, 200, &n, &st);
    CHECK(fb != NULL && st == 0);
    int ov = 0;
    (void)frame_has_path(fb, n, NULL, &ov);
    CHECK(ov == 1);
    pion_fs_ops_free(fb);
    CHECK_EQ(pion_fs_ops_watch_close(wh_tok), 0);

    // Open live watcher and test recursive file create/write with `/` rel_path.
    int64_t wh = pion_fs_ops_watch_open(L(root), NULL, 0);
    CHECK(wh > 0);

    char sub[600], nested[650];
    snprintf(sub, sizeof(sub), "%s\\sub", root);
    snprintf(nested, sizeof(nested), "%s\\sub\\nested.txt", root);
    CHECK_EQ(pion_fs_ops_mkdir(L(sub), 0, 1), 0);
    CHECK_EQ(pion_fs_ops_write_file_atomic(L(nested), (const uint8_t *)"hello", 5, -1, 0), 0);

    int found = 0;
    int64_t deadline = pion_fs_ops_monotonic_ns() + 3000LL * 1000000LL;
    while (!found && pion_fs_ops_monotonic_ns() < deadline) {
        fb = (uint8_t *)pion_fs_ops_watch_poll(wh, 200, &n, &st);
        CHECK(fb != NULL && st == 0);
        if (fb != NULL) {
            if (frame_has_path(fb, n, "sub/nested.txt", NULL)) {
                found = 1;
            }
            pion_fs_ops_free(fb);
        }
    }
    CHECK(found);

    // Cross-thread wake interrupts blocking poll.
    wake_arg_t wa = { wh, 60 };
    HANDLE thr = CreateThread(NULL, 0, wake_thread, &wa, 0, NULL);
    CHECK(thr != NULL);
    int64_t t0 = pion_fs_ops_monotonic_ns();
    fb = (uint8_t *)pion_fs_ops_watch_poll(wh, 5000, &n, &st);
    int64_t elapsed_ms = (pion_fs_ops_monotonic_ns() - t0) / 1000000LL;
    CHECK(fb != NULL && st == 0);
    pion_fs_ops_free(fb);
    WaitForSingleObject(thr, INFINITE);
    CloseHandle(thr);
    CHECK(elapsed_ms < 2000);

    // Concurrent poll timeout contract: poll(0) must return immediately while another thread blocks in poll(5000).
    HANDLE bthr = CreateThread(NULL, 0, block_poll_thread, &wh, 0, NULL);
    CHECK(bthr != NULL);
    Sleep(40);
    int64_t tp0 = pion_fs_ops_monotonic_ns();
    fb = (uint8_t *)pion_fs_ops_watch_poll(wh, 0, &n, &st);
    int64_t dp0_ms = (pion_fs_ops_monotonic_ns() - tp0) / 1000000LL;
    CHECK(fb != NULL && st == 0 && dp0_ms < 500);
    pion_fs_ops_free(fb);
    CHECK_EQ(pion_fs_ops_watch_wake(wh), 0);
    WaitForSingleObject(bthr, INFINITE);
    CloseHandle(bthr);

    // Idempotent close + post-close BAD_HANDLE.
    CHECK_EQ(pion_fs_ops_watch_close(wh), 0);
    CHECK_EQ(pion_fs_ops_watch_close(wh), 0);
    CHECK(pion_fs_ops_watch_poll(wh, 0, &n, &st) == NULL && st == PION_FS_OPS_E_BAD_HANDLE);

    test_long_paths(root);
    test_in_use(root);
    test_under_root(root);
    test_link_or_copy_win(root);
    CHECK_EQ(pion_fs_ops_remove(L(root), 1), 0);

    // Wall clock: nanoseconds from the Unix epoch, agreeing with time() to the second.
    int64_t before = (int64_t)time(NULL);
    int64_t wall = pion_fs_ops_unix_time_ns();
    int64_t after = (int64_t)time(NULL);
    CHECK(wall / 1000000000LL >= before - 1 && wall / 1000000000LL <= after + 1);
    if (g_failures != 0) {
        fprintf(stderr, "%d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("pion_fs_ops_watch_win_test: %d checks passed\n", g_checks);
    return 0;
}
