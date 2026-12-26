// Speech to text for Pion over whisper.cpp. See README.md; the engine library is in engine/.
#ifndef PION_WHISPER_H
#define PION_WHISPER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PION_WHISPER_RATE 16000

#define PION_WHISPER_E_INVALID_ARG (-1)
#define PION_WHISPER_E_CLOSED (-2)
#define PION_WHISPER_E_BAD_HANDLE (-3)
#define PION_WHISPER_E_UNSUPPORTED (-4)
#define PION_WHISPER_E_NOMEM (-5)
#define PION_WHISPER_E_TABLE_FULL (-6)
#define PION_WHISPER_E_INTERNAL (-7)
#define PION_WHISPER_E_NO_FILE (-8)
#define PION_WHISPER_E_NOT_A_MODEL (-9)
#define PION_WHISPER_E_DAMAGED (-10)
#define PION_WHISPER_E_UNKNOWN_MODEL (-11)
#define PION_WHISPER_E_LANGUAGE (-12)
#define PION_WHISPER_E_ENGINE (-13)
#define PION_WHISPER_E_CANCELLED (-14)
#define PION_WHISPER_E_ENDED (-15)

// Flags of pion_whisper_model_open.
#define PION_WHISPER_OTHER 1  // also a model that is not in the list of known ones
#define PION_WHISPER_NO_GPU 2

// Flags of pion_whisper_job_open.
#define PION_WHISPER_TRANSLATE 1
#define PION_WHISPER_SIMPLIFIED 2

// What pion_whisper_job_next answers.
#define PION_WHISPER_NOTHING 0
#define PION_WHISPER_SENTENCE 1
#define PION_WHISPER_END 2

int32_t pion_whisper_default_threads(void);
// 0, or an error: is this file one that `model_open` takes? Reads all of it, loads nothing.
int32_t pion_whisper_model_check(const char *path, int64_t len, int32_t flags);
// 0, or an error: is this file the known model called `name`? Reads all of it.
int32_t pion_whisper_model_is(const char *path, int64_t len, const char *name, int64_t name_len);
// The length of a known model's file and its name (which may be NULL), by its place in their list from 0 on; 0 behind the last.
int64_t pion_whisper_known(int32_t at, const char **name);
// A handle (> 0), or an error.
int64_t pion_whisper_model_open(const char *path, int64_t len, int32_t flags);
// out[0]: 1 for all languages, 0 for English alone; out[1]: 1 on a graphics card. Answers the name of a known model.
int32_t pion_whisper_model_info(int64_t h, int64_t *out, const char **name);
int32_t pion_whisper_model_close(int64_t h);

int64_t pion_whisper_job_open(int64_t model, const char *language, int64_t language_len, const char *prompt,
                              int64_t prompt_len, int32_t threads, int32_t flags);
// Takes signed 16-bit samples; answers how many. Waits for room up to `timeout_ms` (-1: without a limit).
int64_t pion_whisper_job_send(int64_t h, const void *pcm, int64_t samples, int32_t timeout_ms);
int32_t pion_whisper_job_end(int64_t h);
// out[0..1]: start and end in microseconds, out[2]: bytes of *text, which pion_whisper_free gives back.
int32_t pion_whisper_job_next(int64_t h, int32_t timeout_ms, int64_t *out, char **text);
// out[0]: microseconds sent, out[1]: microseconds done; language: at least 16 bytes.
int32_t pion_whisper_job_progress(int64_t h, int64_t *out, char *language);
int32_t pion_whisper_job_cancel(int64_t h);
int32_t pion_whisper_job_close(int64_t h);
void pion_whisper_free(void *p);
// Puts an object of Pion's that owns the handle into the place at `out`.
void pion_whisper_own(int64_t h, void *out);

#if defined(PION_WHISPER_TESTING)
int64_t pion_whisper_test_live(void); // models and jobs whose memory is not free yet
void pion_whisper_test_sha256(const void *p, int64_t n, int32_t plain, char *hex65);
// Do the processor's SHA steps run with upper halves of AVX registers in use, where a caller left them so? -1: unknown.
int32_t pion_whisper_test_sha256_upper(void);
int64_t pion_whisper_test_simplify(const char *in, char *out, int64_t cap);
#endif

#ifdef __cplusplus
}
#endif
#endif
