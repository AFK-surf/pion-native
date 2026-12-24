// Test-only helper for unique temporary files. Linked only under `[link.test]` during `pionc test`.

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

// Makes a fresh directory; its path goes to `out` (`cap` bytes, NUL-terminated). 0, or -1.
int32_t pion_ffmpeg_test_tmp_dir(char *out, int64_t cap) {
#if defined(_WIN32)
    char tmp[180];
    DWORD n = GetTempPathA((DWORD)sizeof(tmp), tmp);
    if (n == 0 || n >= sizeof(tmp)) {
        strcpy(tmp, ".\\");
    }
    static volatile LONG seq = 0;
    LONG id = InterlockedIncrement(&seq);
    snprintf(out, (size_t)cap, "%spion_ffmpeg_%lu_%ld", tmp, (unsigned long)GetCurrentProcessId(), (long)id);
    return _mkdir(out) == 0 ? 0 : -1;
#else
    snprintf(out, (size_t)cap, "%s", "/tmp/pion_ffmpeg_XXXXXX");
    return mkdtemp(out) != NULL ? 0 : -1;
#endif
}

// Removes one file, or one empty directory.
void pion_ffmpeg_test_remove(const char *path) {
    if (remove(path) != 0) {
#if defined(_WIN32)
        _rmdir(path);
#endif
    }
}
