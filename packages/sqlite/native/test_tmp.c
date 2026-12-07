// Test-only helper for unique per-run temporary SQLite database paths and cleanup.
// Linked only under `[link.test]` during `pionc test`.

#if defined(__linux__)
#define _POSIX_C_SOURCE 200809L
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
#include <unistd.h>
#endif

void *pion_sqlite_test_tmp_dir(int64_t *out_len) {
    char buf[256];
#if defined(_WIN32)
    char tmp[180];
    DWORD n = GetTempPathA((DWORD)sizeof(tmp), tmp);
    if (n == 0 || n >= sizeof(tmp)) {
        strcpy(tmp, ".");
    }
    static volatile LONG seq = 0;
    LONG id = InterlockedIncrement(&seq);
    snprintf(buf, sizeof(buf), "%spion_sqlite_%lu_%ld",
             tmp, (unsigned long)GetCurrentProcessId(), (long)id);
    if (_mkdir(buf) != 0) {
        if (out_len) *out_len = 0;
        return NULL;
    }
#else
    strcpy(buf, "/tmp/pion_sqlite_XXXXXX");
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

void pion_sqlite_test_cleanup_db(const char *dir, const char *db_path) {
    if (db_path != NULL) {
        size_t len = strlen(db_path);
        char *aux = (char *)malloc(len + 8);
        if (aux != NULL) {
            memcpy(aux, db_path, len);
            strcpy(aux + len, "-wal");
            remove(aux);
            strcpy(aux + len, "-shm");
            remove(aux);
            free(aux);
        }
        remove(db_path);
    }
    if (dir != NULL) {
#if defined(_WIN32)
        _rmdir(dir);
#else
        rmdir(dir);
#endif
    }
}
