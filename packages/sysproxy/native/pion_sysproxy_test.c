#if defined(__linux__) && !defined(__ANDROID__)
#define _POSIX_C_SOURCE 200809L
#endif

#include "pion_sysproxy.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__) && !defined(__ANDROID__)
#include <sys/stat.h>
#include <unistd.h>

static int has_field(const void *data, int64_t n, uint8_t tag, const char *value) {
    const uint8_t *p = data;
    size_t len = strlen(value);
    for (int64_t i = 0; i < n;) {
        assert(n - i >= 5);
        uint32_t size = 0;
        for (unsigned k = 0; k < 4; k++) {
            size |= (uint32_t)p[i + 1 + k] << (8 * k);
        }
        assert(n - i - 5 >= size);
        if (p[i] == tag && size == len && memcmp(p + i + 5, value, len) == 0) {
            return 1;
        }
        i += 5 + size;
    }
    return 0;
}

static void write_config(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    assert(f != NULL);
    assert(fputs(text, f) >= 0);
    assert(fclose(f) == 0);
}

static void test_kde(void) {
    char dir[] = "/tmp/pion-sysproxy-XXXXXX";
    assert(mkdtemp(dir) == dir);
    char path[sizeof(dir) + sizeof("/kioslaverc")];
    snprintf(path, sizeof(path), "%s/kioslaverc", dir);
    assert(setenv("XDG_CONFIG_HOME", dir, 1) == 0);
    assert(setenv("XDG_CURRENT_DESKTOP", "KDE", 1) == 0);
    void *data;
    int64_t error;
    assert(pion_sysproxy_read(&data, &error) == 0 && data == NULL);

    write_config(path, "[Proxy Settings]\nProxyType=1\nhttpProxy=http://proxy.example:8080\n"
                       "httpsProxy=http://other.example:8443\nNoProxyFor=localhost, .example\n"
                       "ReversedException=true\n[Other]\nhttpProxy=ignored\n");
    int64_t n = pion_sysproxy_read(&data, &error);
    assert(n > 0 && data != NULL && error == 0);
    assert(has_field(data, n, PION_SYSPROXY_HTTP, "http://proxy.example:8080"));
    assert(has_field(data, n, PION_SYSPROXY_HTTPS, "http://other.example:8443"));
    assert(has_field(data, n, PION_SYSPROXY_BYPASS, "localhost"));
    assert(has_field(data, n, PION_SYSPROXY_BYPASS, ".example"));
    assert(has_field(data, n, PION_SYSPROXY_REVERSE_BYPASS, ""));
    pion_sysproxy_free(data);

    write_config(path, "[Proxy Settings]\nProxyType=2\nProxy Config Script=https://example.invalid/proxy.pac\n");
    n = pion_sysproxy_read(&data, &error);
    assert(n > 0 && has_field(data, n, PION_SYSPROXY_PAC, "https://example.invalid/proxy.pac"));
    pion_sysproxy_free(data);

    write_config(path, "[Proxy Settings]\nProxyType=0\nhttpProxy=stale\n");
    assert(pion_sysproxy_read(&data, &error) == 0 && data == NULL);
    assert(unlink(path) == 0);
    assert(mkdir(path, 0700) == 0);
    assert(pion_sysproxy_read(&data, &error) == PION_SYSPROXY_READ_ERROR && data == NULL);
    assert(rmdir(path) == 0);
    assert(rmdir(dir) == 0);
}
#endif

// Clang before 22 says it this way alone.
#if defined(__has_feature)
#if __has_feature(thread_sanitizer) && !defined(__SANITIZE_THREAD__)
#define __SANITIZE_THREAD__ 1
#endif
#endif

int main(void) {
#if defined(__linux__) && defined(__SANITIZE_THREAD__)
    // Where GNOME's settings are installed, dconf answers from threads of GLib, which TSan cannot see into: it reports
    // races between two of them. This asks the same functions without such threads; the other builds ask dconf.
    assert(setenv("GSETTINGS_BACKEND", "memory", 1) == 0);
#endif
    void *data = NULL;
    int64_t error = 0;
    int64_t n = pion_sysproxy_read(&data, &error);
    assert((n > 0) == (data != NULL));
    assert(n >= PION_SYSPROXY_READ_ERROR);
    pion_sysproxy_free(data);
#if defined(__linux__) && !defined(__ANDROID__)
    test_kde();
#endif
    puts("sysproxy tests passed");
    return 0;
}
