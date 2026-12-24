#ifndef PION_NATIVE_OPUS_CONFIG_H
#define PION_NATIVE_OPUS_CONFIG_H

// Build configuration of the vendored libopus 1.6.1: what its `configure` would write to
// `config.h`. Included first by the three units that compile it (`pion_opus_{celt,silk,opus}.c`)
// and by nothing else, so none of it reaches `pion_opus.c`.
//
// Never defined here: `ENABLE_DRED`, `ENABLE_OSCE`, `ENABLE_DEEP_PLC` (their neural network weights
// are not vendored), `FLOAT_APPROX`, any SIMD level above the target's baseline, and
// `NONTHREADSAFE_PSEUDOSTACK` (one scratch stack shared by every thread).

#define OPUS_BUILD 1
#define FLOATING_POINT 1
#define PACKAGE_VERSION "1.6.1"
// Upstream's default: cheap checks of the decoder state on malformed input.
#define ENABLE_HARDENING 1
#define HAVE_LRINT 1
#define HAVE_LRINTF 1

// Scratch arrays live on the calling thread's stack. MSVC has no C99 variable-length arrays.
#if defined(_WIN32)
#define USE_ALLOCA 1
#include <malloc.h>
#else
#define VAR_ARRAYS 1
#endif

#endif
