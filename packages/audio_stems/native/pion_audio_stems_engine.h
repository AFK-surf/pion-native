// What the engine library (libaudio_stems_engine, built by engine/build.sh) offers the bridge.
// A change to anything here needs another PASE_ABI: the bridge refuses a library of another one.
#ifndef PION_AUDIO_STEMS_ENGINE_H
#define PION_AUDIO_STEMS_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#if defined(PASE_BUILD)
#define PASE_API __attribute__((visibility("default")))
#else
#define PASE_API
#endif

#define PASE_ABI 1

// Kinds of models: which network it is, with its sizes, its transforms and the rate it was trained for.
#define PASE_LEAP 1        // BS-RoFormer as Leap Xe has it: 44.1 kHz, one stem, the voice
#define PASE_SUBROFORMER 2 // SubRoformer as Perceptual has it: 48 kHz, four stems: voice, bass, drums, other

#define PASE_OK 0
#define PASE_FAILED (-1)    // the graphics processor gave up
#define PASE_STOPPED (-2)   // `stop` said so
#define PASE_NO_GPU (-3)    // there is none that can do it
#define PASE_NO_MEMORY (-4)
#define PASE_BAD_MODEL (-5) // a tensor is missing or has another size
#define PASE_UNREADABLE (-6) // `read` said so
#define PASE_BROKEN (-7)    // the model gives numbers that are none

// Flags of pase_model_open.
#define PASE_PLAIN 1 // without the matrix units of newer graphics processors, as on older ones: for tests. The first
                     // model that a process opens decides it for all.

#ifdef __cplusplus
extern "C" {
#endif

typedef struct pase_model pase_model;

// 32-bit floats of the model's file: `size` bytes from the byte `at` on.
typedef struct pase_tensor {
    const char *name;
    int64_t at, size;
} pase_tensor;

// Reads exactly `n` bytes from the byte `at` on. 0 when it cannot, and then no more is read. The engine takes what it gets as it
// is: all numbers have to be finite, and the centres of SubRoformer's filters (`sb_filter.f_center`), of which it makes indices,
// between 0 and 24000.
typedef int (*pase_read_fn)(void *ctx, int64_t at, void *to, size_t n);

PASE_API int32_t pase_abi(void);
// NULL when it cannot be opened: why is in `*status`. Reads what it needs at once.
PASE_API pase_model *pase_model_open(int32_t kind, const pase_tensor *tensors, int32_t count, pase_read_fn read, void *ctx,
                                     int32_t flags, int32_t *status);
PASE_API void pase_model_close(pase_model *m);
PASE_API int32_t pase_model_frames(const pase_model *m); // of the one length that a model hears at a time
PASE_API int32_t pase_model_stems(const pase_model *m);
// in [2][frames], out [stems][2][frames]. One at a time on a model. `stop` is asked several times a second as a rule.
PASE_API int32_t pase_model_run(pase_model *m, const float *in, float *out, int (*stop)(void *ctx), void *ctx);

#ifdef __cplusplus
}
#endif
#endif
