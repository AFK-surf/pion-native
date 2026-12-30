// The bridge, network and device tests make thousands of checks. Keep the error buffer and the calls that
// report a failure out of the macros so even at -O0 the compiler and sanitizers see them only once.
#include "pion_ffmpeg.h"

#include <stdio.h>
#include <stdlib.h>

static _Noreturn void failed_check(const char *file, int line, const char *what) {
    fprintf(stderr, "%s:%d: %s\n", file, line, what);
    exit(1);
}

static _Noreturn void wrong_value(const char *file, int line, const char *what, long long got, long long want) {
    char why[256];
    pion_ffmpeg_strerror((int32_t)got, why, sizeof(why));
    fprintf(stderr, "%s:%d: %s = %lld (%s), want %lld\n", file, line, what, got, why, want);
    exit(1);
}

#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            failed_check(__FILE__, __LINE__, #c);                                                                      \
        }                                                                                                              \
    } while (0)
#define EQ(got, want)                                                                                                  \
    do {                                                                                                               \
        long long g_ = (long long)(got), w_ = (long long)(want);                                                       \
        if (g_ != w_) {                                                                                                \
            wrong_value(__FILE__, __LINE__, #got, g_, w_);                                                             \
        }                                                                                                              \
    } while (0)
