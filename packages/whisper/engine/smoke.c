// The engine by itself, without the bridge: smoke <model.bin> <sound.wav, 16 kHz, one channel, 16 bits> [threads] [gpu] [language]
#include "pion_whisper_engine.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static void rd(void *f, void *to, size_t n) { if (fread(to, 1, n, (FILE *)f) != n) { /* the end */ } }
static int at_end(void *f) { return feof((FILE *)f) != 0; }
static int stop(void *c) { (void)c; return 0; }
static void progress(void *c, int32_t p) { (void)c; (void)p; }
static void heard(void *c, int64_t a, int64_t b, const char *t) { (void)c; printf("%lld-%lld %s\n", (long long)a, (long long)b, t); }
static double now(void) { struct timespec t; timespec_get(&t, TIME_UTC); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }

int main(int argc, char **argv) {
    FILE *m = argc > 2 ? fopen(argv[1], "rb") : NULL, *w = argc > 2 ? fopen(argv[2], "rb") : NULL;
    static short s[16000 * 60];
    static float f[16000 * 60];
    if (m == NULL || w == NULL || fseek(w, 44, SEEK_SET) != 0) return 2;
    int n = (int)fread(s, 2, sizeof s / 2, w);
    for (int i = 0; i < n; i++) f[i] = (float)s[i] / 32768;
    double a = now();
    pwe_model *x = pwe_model_open(rd, at_end, m, argc > 4 ? atoi(argv[4]) : 0);
    pwe_job *j = x != NULL ? pwe_job_open(x) : NULL;
    if (j == NULL) return 1;
    double b = now();
    pwe_run r = {f, n, argc > 3 ? atoi(argv[3]) : 2, 0, 0, argc > 5 ? argv[5] : "zh", "", NULL, stop, heard, progress, ""};
    int rc = pwe_job_run(j, &r);
    printf("abi %d cpu %s gpu %d rc %d language %s opened %.2f s ran %.2f s\n", pwe_abi(), pwe_cpu(), pwe_model_on_gpu(x), rc, r.found, b - a, now() - b);
    pwe_job_close(j);
    pwe_model_close(x);
    return rc != 0;
}
