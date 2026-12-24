// Standalone Windows C11 test for pion_fs_ops FsWatch (ReadDirectoryChangesW backend).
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
