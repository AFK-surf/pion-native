// What the engine library (libocr_engine, built by engine/build.sh from ncnn) offers the bridge.
// A change to anything here needs another POE_ABI: the bridge refuses a library of another one.
#ifndef PION_OCR_ENGINE_H
#define PION_OCR_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#if defined(POE_BUILD) && defined(_WIN32)
#define POE_API __declspec(dllexport)
#elif defined(POE_BUILD)
#define POE_API __attribute__((visibility("default")))
#else
#define POE_API
#endif

// Bumped to 2: poe_run_rec_argmax now returns per-token CTC run midpoints for seam alignment.
#define POE_ABI 2

#define POE_OK 0
#define POE_FAILED (-1)
#define POE_STOPPED (-2)
#define POE_NOMEM (-3)
#define POE_INVALID (-4)

#ifdef __cplusplus
extern "C" {
#endif

typedef struct poe_engine poe_engine;

typedef int32_t (*poe_stop_fn)(void *ctx);

typedef struct poe_box {
    int32_t x0;
    int32_t y0;
    int32_t x1;
    int32_t y1;
    float score;
} poe_box_t;

typedef struct poe_token {
    int32_t byte_off; // UTF-8 byte offset inside *out_text
    int32_t byte_len; // UTF-8 byte length of this decoded token
    float center_x;   // CTC run midpoint in slice pixels: (t_start + t_end) * 0.5f * slice_w / steps
    float score;      // mean confidence over the CTC run
} poe_token_t;

POE_API int32_t poe_abi(void);

// Loads PP-OCRv5 Mobile det + rec ncnn FP16 models and UTF-8 character dictionary from memory buffers.
// Returns NULL on failure.
POE_API poe_engine *poe_open_memory(const uint8_t *det_param, size_t det_param_len,
                                    const uint8_t *det_bin, size_t det_bin_len,
                                    const uint8_t *rec_param, size_t rec_param_len,
                                    const uint8_t *rec_bin, size_t rec_bin_len,
                                    const uint8_t *dict, size_t dict_len,
                                    int32_t threads);

POE_API void poe_close(poe_engine *e);

// Runs text detection (DBNet) on a compact RGB (channels == 3) or RGBA (channels == 4) buffer.
// Allocates *out_boxes with poe_free-compatible allocator.
POE_API int32_t poe_run_det(poe_engine *e, const uint8_t *pixels, int32_t width, int32_t height,
                            int32_t stride, int32_t channels, int32_t max_side_len,
                            poe_stop_fn should_stop, void *stop_ctx,
                            poe_box_t **out_boxes, int32_t *out_count);

// Runs text recognition (CRNN/SVTR) on a single horizontal text line slice (width <= 1600 px).
// Performs argmax + CTC deduplication + dictionary lookup inside C/C++ so raw logits never cross FFI.
// Allocates NUL-terminated UTF-8 *out_text (no embedded NUL) and optional *out_tokens with poe_free.
POE_API int32_t poe_run_rec_argmax(poe_engine *e, const uint8_t *pixels, int32_t width, int32_t height,
                                   int32_t stride, int32_t channels,
                                   poe_stop_fn should_stop, void *stop_ctx,
                                   char **out_text, int64_t *out_len, float *out_score,
                                   poe_token_t **out_tokens, int32_t *out_token_count);

POE_API void poe_free(void *p);

#ifdef __cplusplus
}
#endif
#endif
