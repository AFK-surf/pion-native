// What the engine library (libwhisper_engine, built by engine/build.sh from whisper.cpp) offers the bridge.
// A change to anything here needs another PWE_ABI: the bridge refuses a library of another one.
#ifndef PION_WHISPER_ENGINE_H
#define PION_WHISPER_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#if defined(PWE_BUILD) && defined(_WIN32)
#define PWE_API __declspec(dllexport)
#elif defined(PWE_BUILD)
#define PWE_API __attribute__((visibility("default")))
#else
#define PWE_API
#endif

#define PWE_ABI 2

#define PWE_OK 0
#define PWE_FAILED (-1)   // the engine gave up; why is in its log alone
#define PWE_STOPPED (-2)  // `stop` said so
#define PWE_LANGUAGE (-3) // no such language, or not one of this model
#define PWE_BROKEN (-4)   // the model gives numbers that are none

#ifdef __cplusplus
extern "C" {
#endif

typedef struct pwe_model pwe_model;
typedef struct pwe_job pwe_job;

// Reads exactly `n` bytes of the model, or fills what is missing with 0 and remembers that itself.
typedef void (*pwe_read_fn)(void *ctx, void *to, size_t n);
typedef int (*pwe_end_fn)(void *ctx);

typedef struct pwe_run {
    const float *pcm; // 16 kHz, one channel
    int32_t samples;
    int32_t threads;
    int32_t processors;   // 0: always `threads`. Else they are the most, and jobs at work at once share so many processors
    int32_t translate;    // to English
    const char *language; // "" finds out
    const char *prompt;   // "" for none
    void *ctx;
    int (*stop)(void *ctx);                                                        // asked often, from several threads
    void (*heard)(void *ctx, int64_t start_ms, int64_t end_ms, const char *text); // one sentence, in order
    void (*progress)(void *ctx, int32_t percent);
    char found[16]; // out: the language, once it is known; before the first sentence
} pwe_run;

PWE_API int32_t pwe_abi(void);
// NULL when it cannot be loaded. The model has to have passed the bridge's check: the engine itself trusts it.
PWE_API pwe_model *pwe_model_open(pwe_read_fn read, pwe_end_fn end, void *ctx, int32_t gpu);
PWE_API void pwe_model_close(pwe_model *m);
PWE_API int32_t pwe_model_multilingual(const pwe_model *m);
PWE_API int32_t pwe_model_on_gpu(const pwe_model *m);
PWE_API int32_t pwe_language(const char *code); // 1 when there is one of that name
PWE_API const char *pwe_cpu(void);              // "plain" or "fast"
// What one stream needs beside the model. Several may run on one model at a time.
PWE_API pwe_job *pwe_job_open(pwe_model *m);
PWE_API void pwe_job_close(pwe_job *j);
PWE_API int32_t pwe_job_run(pwe_job *j, pwe_run *r);

#ifdef __cplusplus
}
#endif
#endif
