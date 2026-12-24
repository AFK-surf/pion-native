// Test-only helpers for `fs_ops_test.pion`: a unique per-run temporary directory, FIFOs, the
// effective uid and the platform. Linked only under `[link.test]` during `pionc test`.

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

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <direct.h>
#else
#include <pthread.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#endif

extern int32_t pion_fs_ops_watch_wake(int64_t handle);

void *pion_fs_ops_test_tmp_dir(int64_t *out_len) {
    char buf[600];
#if defined(_WIN32)
    char tmp[400];
    DWORD n = GetTempPathA((DWORD)sizeof(tmp), tmp);
    if (n == 0 || n >= sizeof(tmp)) {
        strcpy(tmp, ".\\");
    }
    static volatile LONG seq = 0;
    LONG id = InterlockedIncrement(&seq);
    snprintf(buf, sizeof(buf), "%spion_fs_%lu_%ld", tmp, (unsigned long)GetCurrentProcessId(), (long)id);
    if (_mkdir(buf) != 0) {
        if (out_len) *out_len = 0;
        return NULL;
    }
#else
    const char *t = getenv("TMPDIR");
    if (t == NULL || t[0] == 0 || strlen(t) > 400) {
        t = "/tmp";
    }
    size_t tl = strlen(t);
    while (tl > 1 && t[tl - 1] == '/') {
        tl--;
    }
    snprintf(buf, sizeof(buf), "%.*s/pion_fs_ops_XXXXXX", (int)tl, t);
    if (mkdtemp(buf) == NULL) {
        if (out_len) *out_len = 0;
        return NULL;
    }
#endif
    size_t len = strlen(buf);
    char *out = (char *)malloc(len);
    if (out == NULL) {
        if (out_len) *out_len = 0;
        return NULL;
    }
    memcpy(out, buf, len);
    if (out_len) *out_len = (int64_t)len;
    return out;
}

void pion_fs_ops_test_free(void *p) { free(p); }

// 0 on success, -1 where FIFOs do not exist (Windows) or mkfifo failed.
int32_t pion_fs_ops_test_mkfifo(const char *path) {
#if defined(_WIN32)
    (void)path;
    return -1;
#else
    return mkfifo(path, 0600) == 0 ? 0 : -1;
#endif
}

int32_t pion_fs_ops_test_geteuid(void) {
#if defined(_WIN32)
    return -1;
#else
    return (int32_t)geteuid();
#endif
}

// 0 macOS/iOS, 1 Linux/Android, 2 Windows, 3 other.
int32_t pion_fs_ops_test_platform(void) {
#if defined(__APPLE__)
    return 0;
#elif defined(__linux__)
    return 1;
#elif defined(_WIN32)
    return 2;
#else
    return 3;
#endif
}

// Sets the process umask, returning the previous one (-1 on Windows).
int32_t pion_fs_ops_test_umask(int32_t mask) {
#if defined(_WIN32)
    (void)mask;
    return -1;
#else
    return (int32_t)umask((mode_t)mask);
#endif
}

// The value of environment variable `name` (NUL-terminated) as malloc'd bytes, NULL when unset.
void *pion_fs_ops_test_getenv(const char *name, int64_t *out_len) {
    const char *v = getenv(name);
    if (out_len) *out_len = 0;
    if (v == NULL) {
        return NULL;
    }
    size_t n = strlen(v);
    char *out = (char *)malloc(n + 1);
    if (out == NULL) {
        return NULL;
    }
    memcpy(out, v, n + 1);
    if (out_len) *out_len = (int64_t)n;
    return out;
}

typedef struct wake_job {
    int64_t handle;
    int32_t delay_ms;
#if defined(_WIN32)
    HANDLE thr;
#else
    pthread_t thr;
#endif
} wake_job_t;

#if defined(_WIN32)
static DWORD WINAPI wake_job_run(LPVOID arg) {
    wake_job_t *j = (wake_job_t *)arg;
    if (j->delay_ms > 0) {
        Sleep((DWORD)j->delay_ms);
    }
    (void)pion_fs_ops_watch_wake(j->handle);
    return 0;
}
#else
static void *wake_job_run(void *arg) {
    wake_job_t *j = (wake_job_t *)arg;
    if (j->delay_ms > 0) {
        struct timespec ts;
        ts.tv_sec = j->delay_ms / 1000;
        ts.tv_nsec = (long)(j->delay_ms % 1000) * 1000000L;
        nanosleep(&ts, NULL);
    }
    (void)pion_fs_ops_watch_wake(j->handle);
    return NULL;
}
#endif

void *pion_fs_ops_test_spawn_wake(int64_t handle, int32_t delay_ms) {
    wake_job_t *j = (wake_job_t *)malloc(sizeof(*j));
    if (j == NULL) {
        return NULL;
    }
    j->handle = handle;
    j->delay_ms = delay_ms;
#if defined(_WIN32)
    j->thr = CreateThread(NULL, 0, wake_job_run, j, 0, NULL);
    if (j->thr == NULL) {
        free(j);
        return NULL;
    }
#else
    if (pthread_create(&j->thr, NULL, wake_job_run, j) != 0) {
        free(j);
        return NULL;
    }
#endif
    return j;
}

void pion_fs_ops_test_join_wake(void *job) {
    if (job == NULL) {
        return;
    }
    wake_job_t *j = (wake_job_t *)job;
#if defined(_WIN32)
    WaitForSingleObject(j->thr, INFINITE);
    CloseHandle(j->thr);
#else
    pthread_join(j->thr, NULL);
#endif
    free(j);
}
