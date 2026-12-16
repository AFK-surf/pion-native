#ifndef PION_NATIVE_ZSTD_H
#define PION_NATIVE_ZSTD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Cross-platform C11 bridge over the system `libzstd` (RFC 8878 Zstandard), stable API only
// (zstd >= 1.4.0).
//
// One-shot calls are stateless and thread-safe: each one borrows a compression or decompression
// context from a small lock-protected pool (or creates one) and returns it before returning
// (`pion_zstd_compress_leased` hands it back at `pion_zstd_lease_release`).
//
// Streaming decoders and encoders live in one table of 16-bit slot + 47-bit generation handles
// (never raw pointers). Each slot packs `generation << 17 | closing << 16 | inflight` into one
// atomic word, so an operation validates and pins its handle with a single compare-and-swap,
// then serializes on the slot's own `conn_lock` (a `ZSTD_CCtx` / `ZSTD_DCtx` is not
// thread-safe). `conn_lock` is never held while taking `g_table_lock`. `*_close` sets
// `closing` under `g_table_lock`, waits on the condition variable until `inflight` drains, and
// only then calls `ZSTD_freeCCtx` / `ZSTD_freeDCtx` outside every lock; every later use of the
// handle returns `PION_ZSTD_E_BAD_HANDLE`.
//
// Output buffers: every entry point that produces bytes of a size only libzstd knows returns a
// `malloc` buffer through `*out` (NULL when the length is 0); the caller copies it and releases
// it with `pion_zstd_free`. Nothing aborts on allocation failure (`PION_ZSTD_E_NOMEM`).
//
// Decompression bomb limits: no entry point ever allocates more than the caller's `max_output`
// for output, nor sizes a buffer from a frame header's claim beyond what the input could
// possibly decode to (at most 128 KiB per 4 input bytes); streaming decoders refuse frames whose
// window exceeds their `max_window_log`.

// Status codes (negative).
#define PION_ZSTD_E_BAD_ARG           (-1)  // NULL data with a length, negative length, bad level / window log
#define PION_ZSTD_E_NOMEM             (-2)  // allocation failed
#define PION_ZSTD_E_OUTPUT_LIMIT      (-3)  // decompressed data exceeds max_output
#define PION_ZSTD_E_CORRUPT           (-4)  // not a zstd frame, corrupted data, checksum mismatch
#define PION_ZSTD_E_TRUNCATED         (-5)  // input ends inside a frame (one-shot decompress)
#define PION_ZSTD_E_WINDOW_TOO_LARGE  (-6)  // frame window exceeds the decoder's max_window_log
#define PION_ZSTD_E_INTERNAL          (-7)  // any other libzstd error
#define PION_ZSTD_E_BAD_HANDLE        (-100)
#define PION_ZSTD_E_TABLE_FULL        (-101)
// Returned only by `pion_zstd_decompressed_size`: some frame does not record its size.
#define PION_ZSTD_SIZE_UNKNOWN        (-200)

// Streaming step flags (info[1]).
#define PION_ZSTD_STEP_FRAME_FINISHED 1 // the frame has ended
#define PION_ZSTD_STEP_HAS_MORE       2 // retry with remaining input and fresh output room

// Largest output buffer one decoder step allocates, whatever `max_output` asks for.
#define PION_ZSTD_STEP_MAX            ((int64_t)8 << 20)
// Largest input or output length accepted by any entry point (Pion `Bytes` lengths are `Int`).
#define PION_ZSTD_MAX_LEN             ((int64_t)0x7FFFFFF0)

// Version string of the linked libzstd (static storage, never freed).
const char *pion_zstd_version(void);
// Accepted compression levels (`level == 0` means libzstd's default, 3) and window logs.
int32_t pion_zstd_min_level(void);
int32_t pion_zstd_max_level(void);
int32_t pion_zstd_min_window_log(void);
int32_t pion_zstd_max_window_log(void);
// Worst-case compressed size of `len` input bytes, or `PION_ZSTD_E_BAD_ARG` when it would exceed
// `PION_ZSTD_MAX_LEN` (also the longest frame or encoder output ever returned: `OUTPUT_LIMIT`).
int64_t pion_zstd_compress_bound(int64_t len);
// Releases a buffer returned through `*out` (NULL is fine).
void pion_zstd_free(void *p);

// One-shot compression of `src[0, len)` into one frame (content size recorded). `window_log` 0
// keeps the level's own window. Returns the frame length (`*out` holds it) or a negative status.
int64_t pion_zstd_compress(const uint8_t *src, int64_t len, int32_t level, int32_t window_log, uint8_t **out);
// The same without a copy: the frame stays in a buffer leased from the context pool, `*data`
// pointing at it, until `pion_zstd_lease_release(*lease)` (call it exactly once, also after an
// error: a NULL lease is fine). The lease is owned by the calling thread until released.
int64_t pion_zstd_compress_leased(
    const uint8_t *src,
    int64_t len,
    int32_t level,
    int32_t window_log,
    void **lease,
    const uint8_t **data);
void pion_zstd_lease_release(void *lease);

// Total decompressed size of the frames in `src` when every frame records it (skippable frames
// count 0), `PION_ZSTD_SIZE_UNKNOWN` when one does not, or a negative status: `OUTPUT_LIMIT`
// past `max_output`, `CORRUPT` for a malformed frame or a claim no input of this length can
// decode to, `TRUNCATED` when `src` ends inside a frame. Reads headers only.
int64_t pion_zstd_decompressed_size(const uint8_t *src, int64_t len, int64_t max_output);
// One-shot decompression of every frame in `src` into `dst[0, cap)`: returns the bytes written
// (which never exceed `cap`), `OUTPUT_LIMIT` when they would.
int64_t pion_zstd_decompress_into(const uint8_t *src, int64_t len, uint8_t *dst, int64_t cap);
// One-shot decompression of every frame in `src`, at most `max_output` bytes, whether or not
// the frames record their size. Returns the length (`*out` holds the data) or a negative status.
int64_t pion_zstd_decompress(const uint8_t *src, int64_t len, int64_t max_output, uint8_t **out);

// Streaming decoder refusing frames whose window exceeds `1 << max_window_log` (10..=31 on
// 64-bit targets). Returns a handle (> 0) or a negative status.
int64_t pion_zstd_decoder_open(int32_t max_window_log);
int32_t pion_zstd_decoder_close(int64_t dec);
// Drops any partial frame; the next input must start a frame.
int32_t pion_zstd_decoder_reset(int64_t dec);
// Feeds `src[0, len)` and decodes up to `max_output` bytes (capped at `PION_ZSTD_STEP_MAX`),
// across frame boundaries. Returns the bytes produced (`*out` holds them); `info[0]` = input
// bytes consumed, `info[1]` = `PION_ZSTD_STEP_*` flags. Unconsumed input must be fed again.
int64_t pion_zstd_decoder_decompress(
    int64_t dec,
    const uint8_t *src,
    int64_t len,
    int64_t max_output,
    uint8_t **out,
    int64_t *info);

// The same step written straight into `dst[0, cap)` (the caller's buffer; no allocation, no
// `PION_ZSTD_STEP_MAX` cap). Returns the bytes written or a negative status.
int64_t pion_zstd_decoder_decompress_into(
    int64_t dec,
    const uint8_t *src,
    int64_t len,
    uint8_t *dst,
    int64_t cap,
    int64_t *info);

// Streaming encoder. `window_log` 0 keeps the level's window. Returns a handle or a status.
int64_t pion_zstd_encoder_open(int32_t level, int32_t window_log);
int32_t pion_zstd_encoder_close(int64_t enc);
// Drops any partial frame; the next input starts a new frame.
int32_t pion_zstd_encoder_reset(int64_t enc);
// `mode` 0 = continue (compress `src`), 1 = flush (end the current block), 2 = end the frame
// (the next input starts a new frame). Returns the compressed bytes produced (`*out` holds them).
int64_t pion_zstd_encoder_compress(int64_t enc, const uint8_t *src, int64_t len, int32_t mode, uint8_t **out);

// One step into disjoint caller storage. Returns bytes written, info = {consumed, flags}.
// Retry HAS_MORE with the same mode and remaining input. A zero cap leaves state
// untouched and reports HAS_MORE. FRAME_FINISHED signals a fully drained end.
int64_t pion_zstd_encoder_compress_into(int64_t enc, const uint8_t *src, int64_t len, int32_t mode,
                                        uint8_t *dst, int64_t cap, int64_t *info);

#ifdef __cplusplus
}
#endif

#endif
