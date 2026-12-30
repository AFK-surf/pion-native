// Offline OCR bridge for Pion over static ncnn CPU + PP-OCRv5 Mobile FP16.
// See README.md; the engine library is in engine/.
#ifndef PION_OCR_H
#define PION_OCR_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Hard safety guards (see architecture §4).
#define PION_OCR_MAX_PIXELS (64LL * 1024LL * 1024LL) // 64 MP image bomb guard
#define PION_OCR_MAX_DIM 65535
#define PION_OCR_MAX_LINE_WIDTH 1600 // Max width of a single rec crop slice (px)
#define PION_OCR_SLICE_OVERLAP 32    // Overlap between adjacent slices when width > 1600 px
#define PION_OCR_VERTICAL_NUM 3      // Vertical box threshold: h / w >= 1.5 (3/2)
#define PION_OCR_VERTICAL_DEN 2

// vertical_mode values for pion_ocr_run_rec_argmax.
#define PION_OCR_ORIENT_AUTO (-1)
#define PION_OCR_ORIENT_HORIZONTAL 0
#define PION_OCR_ORIENT_VERTICAL 1

// Error codes (negative).
#define PION_OCR_E_INVALID_ARG (-1)
#define PION_OCR_E_CLOSED (-2)
#define PION_OCR_E_BAD_HANDLE (-3)
#define PION_OCR_E_UNSUPPORTED (-4)
#define PION_OCR_E_NOMEM (-5)
#define PION_OCR_E_TABLE_FULL (-6)
#define PION_OCR_E_INTERNAL (-7)
#define PION_OCR_E_NO_FILE (-8)
#define PION_OCR_E_NOT_A_MODEL (-9)
#define PION_OCR_E_DAMAGED (-10)
#define PION_OCR_E_IMAGE_TOO_LARGE (-11)
#define PION_OCR_E_ENGINE (-12)
#define PION_OCR_E_CANCELLED (-13)

typedef int32_t (*pion_ocr_stop_fn)(void *ctx);

typedef struct pion_ocr_box {
    int32_t x0;
    int32_t y0;
    int32_t x1;
    int32_t y1;
    float score;
    int32_t is_vertical; // 1 if h / w >= 1.5, else 0
} pion_ocr_box_t;

typedef struct pion_ocr_seam_tok {
    const char *utf8; // borrowed pointer to token bytes (not required to be NUL-terminated)
    int32_t byte_len;
    float global_x;   // CTC run midpoint in full logical line coordinates
    float score;
} pion_ocr_seam_tok_t;

// Monotonic 1-to-1 position-aligned seam merge between adjacent overlapping line slices.
// Caller frees *out_merged with pion_ocr_free.
int32_t pion_ocr_merge_seam(const pion_ocr_seam_tok_t *left, int32_t left_n,
                            const pion_ocr_seam_tok_t *right, int32_t right_n,
                            float overlap_start, float overlap_end, float tol,
                            pion_ocr_seam_tok_t **out_merged, int32_t *out_count);

int32_t pion_ocr_default_threads(void);

// Checks a single .pocr model pack file: regular file, exact byte length (when expected_bytes > 0),
// valid POCR0001 header and segment bounds, and optional lowercase hex SHA-256 (when expected_sha256_len > 0).
int32_t pion_ocr_check_pack(const char *path, int64_t len,
                            const char *expected_sha256, int64_t expected_sha256_len,
                            int64_t expected_bytes);

// Checks any regular file against exact byte length (when expected_bytes > 0) and lowercase hex SHA-256.
int32_t pion_ocr_check_file_sha256(const char *path, int64_t len,
                                   const char *expected_sha256, int64_t expected_sha256_len,
                                   int64_t expected_bytes);

// Opens an OCR engine from a single .pocr pack file. Returns handle > 0 or negative error.
int64_t pion_ocr_open_pack(const char *path, int64_t len, int32_t threads);

// Opens an OCR engine from 5 separate files (det.param, det.bin, rec.param, rec.bin, dict.txt).
// Returns handle > 0 or negative error.
int64_t pion_ocr_open_files(const char *det_param, int64_t det_param_len,
                            const char *det_bin, int64_t det_bin_len,
                            const char *rec_param, int64_t rec_param_len,
                            const char *rec_bin, int64_t rec_bin_len,
                            const char *dict, int64_t dict_len,
                            int32_t threads);

// Sets or clears the per-engine cancellation flag (checked before det and between rec slices).
int32_t pion_ocr_cancel(int64_t h);
int32_t pion_ocr_reset_cancel(int64_t h);
int32_t pion_ocr_close(int64_t h);

// Runs text detection on a compact w * h * channels (3=RGB or 4=RGBA) pixel buffer.
// Returns boxes sorted in reading order; caller frees *out_boxes with pion_ocr_free.
int32_t pion_ocr_run_det(int64_t h, const uint8_t *pixels, int64_t pixels_len,
                         int32_t width, int32_t height, int32_t channels,
                         int32_t max_side_len,
                         pion_ocr_stop_fn should_stop, void *stop_ctx,
                         pion_ocr_box_t **out_boxes, int32_t *out_count);

// Crops [x0, y0, x1, y1) from the compact pixel buffer, rotates vertical boxes 90 deg CCW when
// vertical_mode == 1 or (vertical_mode == -1 && h / w >= 1.5), slices widths > 1600 px, and runs
// C-side argmax + CTC decoding. Caller frees *out_text with pion_ocr_free.
int32_t pion_ocr_run_rec_argmax(int64_t h, const uint8_t *pixels, int64_t pixels_len,
                                int32_t width, int32_t height, int32_t channels,
                                int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                                int32_t vertical_mode,
                                pion_ocr_stop_fn should_stop, void *stop_ctx,
                                char **out_text, int64_t *out_len, float *out_score);

void pion_ocr_free(void *p);

// Wraps handle `h` in a Pion-managed object with a finalizer that closes it when dropped.
void pion_ocr_own(int64_t h, void *out);

#if defined(PION_OCR_TESTING)
int64_t pion_ocr_test_live(void);
void pion_ocr_test_sha256(const void *p, int64_t n, char *hex65);
#endif

#ifdef __cplusplus
}
#endif
#endif
