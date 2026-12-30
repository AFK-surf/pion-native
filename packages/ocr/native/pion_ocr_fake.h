// Test-only hooks of pion_ocr_fake.c for deterministic CI and end-to-end pipeline tests.
#ifndef PION_OCR_FAKE_H
#define PION_OCR_FAKE_H

#include "pion_ocr_engine.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Resets all injected boxes, rec text, token table, and counters.
void pion_ocr_fake_reset(void);

// Injects fixed detection boxes returned by the next poe_run_det calls (copied internally).
void pion_ocr_fake_set_boxes(const poe_box_t *boxes, int32_t count);

// Injects fixed recognition UTF-8 text and score returned by poe_run_rec_argmax.
// Truncates on a valid UTF-8 codepoint boundary if text exceeds internal capacity.
// When text == NULL or empty, fake returns a deterministic descriptor of the received crop
// ("w=<w>,h=<h>,p0=<r>,<g>,<b>") so tests can verify rotation and <=1600px slicing directly.
void pion_ocr_fake_set_rec_text(const char *text, float score);

// Enables pixel-driven CTC timestep mode: row 0 pixel R channel holds token index 1..count
// (0 = CTC blank). Each column x has timestep center cx = x + 0.5f; CTC deduplication runs across
// the whole slice and only tokens with cx in [keep_x0, keep_x1) are emitted.
// Pass tokens == NULL or count <= 0 to disable.
void pion_ocr_fake_set_rec_pixel_tokens(const char *const *tokens, int32_t count, float score);

// Controls optional fault injection (POE_OK, POE_FAILED, POE_STOPPED, POE_NOMEM) and ABI override.
void pion_ocr_fake_set_error(int32_t det_rc, int32_t rec_rc);
void pion_ocr_fake_set_abi(int32_t abi);

// Optional entry/release gate inside poe_run_det for deterministic concurrency tests.
// When set, poe_run_det increments *entered (atomic int) and spins/yields until *release != 0.
void pion_ocr_fake_set_det_gate(void *entered_atomic_int, void *release_atomic_int);

// Observability counters for C and Pion tests.
int32_t pion_ocr_fake_live_engines(void);
int32_t pion_ocr_fake_det_calls(void);
int32_t pion_ocr_fake_rec_calls(void);
int32_t pion_ocr_fake_last_rec_width(void);
int32_t pion_ocr_fake_last_rec_height(void);
int32_t pion_ocr_fake_max_rec_width(void);

#ifdef __cplusplus
}
#endif
#endif
