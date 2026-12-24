// The CELT layer of the vendored libopus (`vendor/celt`, unmodified upstream files) as one
// translation unit of the package. `pion_opus_silk.c` and `pion_opus_opus.c` hold the rest.
//
// Link modes (v0.2.0):
// - embedded (default on every target): these three units provide every `opus_*` symbol.
// - external (`-DPION_OPUS_EXTERNAL`): the units are empty and define no symbol at all; the
//   process (a host binary that already links its own libopus) provides `opus_*`, and
//   `pion_opus.c` still compiles against `vendor/include/opus.h` (`PION_OPUS_BUNDLED`).
// Two copies in one link are a duplicate-symbol error.

#if !defined(PION_OPUS_EXTERNAL)
#include "pion_opus_config.h"

// Each upstream file names itself with one of these before its includes. In one unit the shared
// headers are read once, so all three are set first: `CELT_C` makes `arch.h` define `celt_fatal`,
// the other two make `opus_custom.h` declare the static `opus_custom_*` functions.
#define CELT_C
#define CELT_DECODER_C
#define CELT_ENCODER_C

#include "vendor/celt/bands.c"
#include "vendor/celt/celt.c"
#include "vendor/celt/celt_decoder.c"
#undef qext_bytes // a macro here, a variable in celt_encoder.c
#include "vendor/celt/celt_encoder.c"
#include "vendor/celt/celt_lpc.c"
#include "vendor/celt/cwrs.c"
#include "vendor/celt/entcode.c"
#include "vendor/celt/entdec.c"
#include "vendor/celt/entenc.c"
#include "vendor/celt/kiss_fft.c"
#include "vendor/celt/laplace.c"
#include "vendor/celt/mathops.c"
#include "vendor/celt/mdct.c"
#include "vendor/celt/modes.c"
#include "vendor/celt/pitch.c"
#include "vendor/celt/quant_bands.c"
#include "vendor/celt/rate.c"
#include "vendor/celt/vq.c"
#else
// ISO C requires at least one declaration in a translation unit.
typedef int pion_opus_external_stub_celt;
#endif
