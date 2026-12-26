// Minimal standalone Wasm entry points for xiph/rnnoise v0.1.1 (BSD-3-Clause).
// Compiled into dist/rnnoise.wasm with -sSTANDALONE_WASM=1 --no-entry.
#include <stdlib.h>
#include "rnnoise.h"

DenoiseState *rn_create(void) {
    return rnnoise_create(NULL);
}

void rn_destroy(DenoiseState *st) {
    rnnoise_destroy(st);
}

/* Process n_frames (each 480 floats) in-place, scaling [-1, 1] <-> [-32768, 32767]. */
void rn_process_buf(DenoiseState *st, float *buf, int n_frames) {
    for (int i = 0; i < n_frames; i++) {
        float *f = buf + i * 480;
        for (int j = 0; j < 480; j++) f[j] *= 32768.0f;
        rnnoise_process_frame(st, f, f);
        for (int j = 0; j < 480; j++) f[j] *= (1.0f / 32768.0f);
    }
}
