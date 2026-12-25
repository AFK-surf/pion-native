#ifndef PION_FFMPEG_PLAYER_H
#define PION_FFMPEG_PLAYER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Monotonic clock in microseconds (never steps backwards).
int64_t pion_ffmpeg_player_mono_us(void);

/// Sleep for `ms` milliseconds (clamped to >= 0).
void pion_ffmpeg_player_sleep_ms(int32_t ms);

/// Start a detached OS thread running `run(*cell)` with Pion MT reference counting.
/// Returns 0 on success, negative errno on failure.
int32_t pion_ffmpeg_player_spawn(void *run, const void *cell);

/// Number of currently live player worker threads (for leak verification).
int64_t pion_ffmpeg_player_live_workers(void);

#ifdef __cplusplus
}
#endif

#endif
