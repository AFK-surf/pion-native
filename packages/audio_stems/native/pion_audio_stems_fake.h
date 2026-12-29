// See pion_audio_stems_fake.c.
#ifndef PION_AUDIO_STEMS_FAKE_H
#define PION_AUDIO_STEMS_FAKE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    FAKE_ABI,
    FAKE_OPEN,   // how the next models open: a status of the engine's
    FAKE_RUN,    // how the next blocks end
    FAKE_FRAMES, // of the next models
    FAKE_STEMS,
    FAKE_HOLD, // 1: blocks do not end before this is 0 again, or before they are told to stop
    // Only to look at:
    FAKE_MODELS, // open now
    FAKE_READ,   // numbers that all models read together
    FAKE_RUNS,   // blocks begun
    FAKE_INSIDE, // blocks under way
    FAKE_MOST,   // blocks under way at once, at most
    FAKE_COUNT
};

int64_t pion_audio_stems_fake_get(int32_t what);
void pion_audio_stems_fake_set(int32_t what, int64_t value);
void pion_audio_stems_fake_reset(void);
// Until `what` is `value`: 1, or 0 after ten seconds.
int32_t pion_audio_stems_fake_wait(int32_t what, int64_t value);

#ifdef __cplusplus
}
#endif
#endif
