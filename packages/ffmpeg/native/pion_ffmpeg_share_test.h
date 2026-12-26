// How the three builds of a test program share what it tries, and several processes of one build its tests.

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// GCC's names for the sanitizers: Clang before 22, and so Apple's, has none.
#if defined(__has_feature)
#if __has_feature(address_sanitizer) && !defined(__SANITIZE_ADDRESS__)
#define __SANITIZE_ADDRESS__ 1
#endif
#if __has_feature(thread_sanitizer) && !defined(__SANITIZE_THREAD__)
#define __SANITIZE_THREAD__ 1
#endif
#endif
#if defined(__SANITIZE_THREAD__)
#define WITH_TSAN 1
#else
#define WITH_TSAN 0
#endif
#if defined(__SANITIZE_ADDRESS__)
#define WITH_ASAN 1
#else
#define WITH_ASAN 0
#endif

// `scripts/c-suite.sh` runs three builds of a program side by side and says so with PION_FFMPEG_THREE_BUILDS: a plain
// one, one with AddressSanitizer and UBSan, one with ThreadSanitizer. A build by itself has nobody beside it.
enum { PLAIN, ASAN, TSAN, HERE = WITH_TSAN ? TSAN : WITH_ASAN ? ASAN : PLAIN };
#if defined(PION_FFMPEG_THREE_BUILDS)
enum { ALONE = 0 };
#else
enum { ALONE = 1 };
#endif

// Whether this build does what is left to `build`.
static const char *g_no_tsan; // the test that runs, when ThreadSanitizer leaves it out
static int is_here(int build) {
    if (build == TSAN && g_no_tsan != NULL) {
        fprintf(stderr, "%s: marked ONE_THREAD, but leaves a part to ThreadSanitizer, which has none of it\n", g_no_tsan);
        exit(1);
    }
    return ALONE || HERE == build;
}

// Whether this build has all of a long row, of which each of the others has a part. That is the one that sees what the
// row is about: ASAN for inputs that are damaged or break off, TSAN for what threads do to each other, PLAIN for what
// comes out of whole inputs.
static int has_all(int all) { return is_here(all); }

// Whether this build tries combination `i` of such a row. The two others have every `n`th, not the same ones. Let `n` have
// no factor in common with the lengths of the loops within, or some of what they go through never meets the rest.
static int takes(int all, int i, int n) {
    int other = (HERE - all + 3) % 3;
    return has_all(all) || i % n == (other - 1) * (n / 2);
}

// Whether this build makes try `i` of one thing that is tried again and again, since its threads do something else each
// time: each build has a third of them.
static int has_try(int i) { return is_here(i % 3); }

// Processes of one build that run side by side share its tests over an empty directory: whoever makes a test's file there
// runs it.
static int is_mine(const char *shared, int i) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%d", shared, i);
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (fd < 0 && errno == EEXIST) {
        return 0;
    }
    if (fd < 0 || close(fd) != 0) { // never left out without a word
        fprintf(stderr, "%s: %s\n", path, strerror(errno));
        exit(1);
    }
    return 1;
}
