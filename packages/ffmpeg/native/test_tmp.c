// Test-only helper for unique temporary files. Linked only under `[link.test]` during `pionc test`.

#if defined(__linux__)
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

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

// Writes a new file. 0, or -1.
int32_t pion_ffmpeg_test_write(const char *path, const char *data, int64_t len) {
    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        return -1;
    }
    size_t n = fwrite(data, 1, (size_t)len, f);
    return fclose(f) == 0 && n == (size_t)len ? 0 : -1;
}

// Makes a symbolic link at `path`. 0, or -1 (always on Windows, which wants a privilege for it).
int32_t pion_ffmpeg_test_link(const char *target, const char *path) {
#if defined(_WIN32)
    (void)target;
    (void)path;
    return -1;
#else
    return symlink(target, path);
#endif
}

// Size of what is at `path` (a directory counts), -1 when nothing is.
int64_t pion_ffmpeg_test_size(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 ? (int64_t)st.st_size : -1;
}

int32_t pion_ffmpeg_test_read(const char *path, uint8_t *out, int64_t len) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return -1;
    }
    size_t n = fread(out, 1, (size_t)len, f);
    fclose(f);
    return n == (size_t)len ? 0 : -1;
}
