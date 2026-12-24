// The Opus layer of the vendored libopus (`vendor/src`, unmodified upstream files) as one
// translation unit. Link modes: see `pion_opus_celt.c`.

#if !defined(PION_OPUS_EXTERNAL)
#include "pion_opus_config.h"

#include "vendor/src/analysis.c"
#include "vendor/src/extensions.c"
#include "vendor/src/mlp.c"
#include "vendor/src/mlp_data.c"
#include "vendor/src/opus.c"
#include "vendor/src/opus_decoder.c"
#include "vendor/src/opus_encoder.c"
#include "vendor/src/repacketizer.c"
#else
// ISO C requires at least one declaration in a translation unit.
typedef int pion_opus_external_stub_opus;
#endif
