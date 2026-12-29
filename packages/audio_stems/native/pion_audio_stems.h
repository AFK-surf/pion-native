// Separation of music into stems for Pion. See README.md; the engine library is in engine/.
#ifndef PION_AUDIO_STEMS_H
#define PION_AUDIO_STEMS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PION_AUDIO_STEMS_E_INVALID_ARG (-1)
#define PION_AUDIO_STEMS_E_CLOSED (-2)
#define PION_AUDIO_STEMS_E_BAD_HANDLE (-3)
#define PION_AUDIO_STEMS_E_UNSUPPORTED (-4) // no engine for this system, or one of another version
#define PION_AUDIO_STEMS_E_NOMEM (-5)
#define PION_AUDIO_STEMS_E_TABLE_FULL (-6)
#define PION_AUDIO_STEMS_E_NO_FILE (-7)
#define PION_AUDIO_STEMS_E_DAMAGED (-8) // the model's file: a part is missing, or not all are numbers
#define PION_AUDIO_STEMS_E_NO_GPU (-9)
#define PION_AUDIO_STEMS_E_ENGINE (-10)
#define PION_AUDIO_STEMS_E_CANCELLED (-11)
#define PION_AUDIO_STEMS_E_BUSY (-12)

// Handles are > 0, errors < 0. Every call can be made from any thread, at any time.

// A regular file, to be looked at by Pion first and by the engine then: both through this one, so that they see the same.
int64_t pion_audio_stems_file_open(const char *path, int64_t len, int64_t *size);
// Exactly `n` bytes from `at` on.
int32_t pion_audio_stems_file_read(int64_t file, int64_t at, void *to, int64_t n);

// `kind` and `flags` are those of pion_audio_stems_engine.h. `table` names the parts of the file that the engine may ask
// for, one behind the other: length of the name (4 bytes), the name, where it begins and how long it is (8 bytes each), all
// numbers with their lowest byte first. The file can be closed then.
int64_t pion_audio_stems_model_open(int64_t file, int32_t kind, const void *table, int64_t len, int32_t flags);
// out[0]: samples of a channel that it hears at a time, out[1]: stems.
int32_t pion_audio_stems_model_info(int64_t model, int64_t *out);

// A job separates one block of samples at a time, in a thread of its own.
int64_t pion_audio_stems_job_open(int64_t model);
// Begins with a block, [2][samples] floats, which it copies. BUSY while the one before is not taken.
int32_t pion_audio_stems_job_run(int64_t job, const void *in, int64_t bytes);
// 1: it is done, and `out` has all of [stems][2][samples]. 0: not yet, or nothing was begun.
int32_t pion_audio_stems_job_take(int64_t job, void *out, int64_t bytes);
// The count of what happened to the job, once it is another than `seen` or `timeout_ms` are over (-1: without a limit).
// Take it, look whether there is something to do, and wait with it: then nothing is missed.
int64_t pion_audio_stems_job_wait(int64_t job, int64_t seen, int32_t timeout_ms);
int32_t pion_audio_stems_job_poke(int64_t job); // something happened; an error when nothing goes on any more
int32_t pion_audio_stems_job_cancel(int64_t job);

// Of a file, a model or a job. A model stays in memory until its last job is closed. A job stops soon, and this waits for it.
int32_t pion_audio_stems_close(int64_t h);
// Puts an object of Pion's that owns the handle into the place at `out`.
void pion_audio_stems_own(int64_t h, void *out);

#if defined(PION_AUDIO_STEMS_TESTING)
int64_t pion_audio_stems_test_live(void); // files, models and jobs whose memory is not free yet
#endif

#ifdef __cplusplus
}
#endif
#endif
