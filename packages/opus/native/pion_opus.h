#ifndef PION_NATIVE_OPUS_H
#define PION_NATIVE_OPUS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Cross-platform C11 bridge over `libopus` (RFC 6716 decoder + encoder): the vendored copy
// of `vendor/`, or the host's own under `-DPION_OPUS_EXTERNAL`.
//
// Concurrency & lifetime safety:
// - Decoders and encoders live in one table of 16-bit slot + 47-bit generation handles (never
//   raw pointers). Each slot packs `generation << 17 | closing << 16 | inflight` into one atomic
//   word, so an operation validates and pins its handle with a single compare-and-swap, then
//   serializes on the slot's own `conn_lock` (libopus state objects are not thread-safe).
//   `conn_lock` is never held while taking `g_table_lock`.
// - `*_close` sets `closing` under `g_table_lock`, waits on the condition variable until
//   `inflight` drains, and only then calls `opus_decoder_destroy` / `opus_encoder_destroy`.
//   Every later use of the handle returns `PION_OPUS_E_BAD_HANDLE`.
// - Every length, frame size and buffer capacity is checked before libopus sees it. Output
//   buffers are interleaved native-endian (little-endian on every supported target) `int16_t`
//   or `float` samples.

// libopus status codes, passed through unchanged.
#define PION_OPUS_E_BAD_ARG          (-1)
#define PION_OPUS_E_BUFFER_TOO_SMALL (-2)
#define PION_OPUS_E_INTERNAL         (-3)
#define PION_OPUS_E_INVALID_PACKET   (-4)
#define PION_OPUS_E_UNIMPLEMENTED    (-5)
#define PION_OPUS_E_INVALID_STATE    (-6)
#define PION_OPUS_E_NOMEM            (-7)
// Bridge status codes.
#define PION_OPUS_E_BAD_HANDLE       (-100)
#define PION_OPUS_E_TABLE_FULL       (-101)
#define PION_OPUS_E_EMPTY_PACKET     (-102)

// Longest packet accepted by any entry point: 48 frames of the 1275-byte maximum.
#define PION_OPUS_MAX_PACKET (1275 * 48)

// Encoder applications (`pion_opus_encoder_new`).
#define PION_OPUS_APP_VOIP                0
#define PION_OPUS_APP_AUDIO               1
#define PION_OPUS_APP_RESTRICTED_LOWDELAY 2

// Encoder settings (`pion_opus_encoder_set`) and queries (`pion_opus_encoder_get`).
#define PION_OPUS_ENC_BITRATE          1 // bits/s, or -1000 (auto) / -1 (max)
#define PION_OPUS_ENC_COMPLEXITY       2 // 0..10
#define PION_OPUS_ENC_BANDWIDTH        3 // 1101..1105 or -1000 (auto)
#define PION_OPUS_ENC_MAX_BANDWIDTH    4 // 1101..1105
#define PION_OPUS_ENC_INBAND_FEC       5 // 0 / 1 / 2
#define PION_OPUS_ENC_PACKET_LOSS_PERC 6 // 0..100
#define PION_OPUS_ENC_SIGNAL           7 // 3001 voice / 3002 music / -1000 auto
#define PION_OPUS_ENC_VBR              8 // 0 / 1
#define PION_OPUS_ENC_DTX              9 // 0 / 1
#define PION_OPUS_ENC_LOOKAHEAD        10 // get only
#define PION_OPUS_ENC_FINAL_RANGE      11 // get only

// Version string of the linked libopus (static storage, never freed).
const char *pion_opus_version(void);

// Decoder. `sample_rate` is 8000/12000/16000/24000/48000, `channels` 1 or 2.
// Returns a handle (> 0) or a negative status.
int64_t pion_opus_decoder_new(int32_t sample_rate, int32_t channels);
int32_t pion_opus_decoder_close(int64_t dec);
int32_t pion_opus_decoder_reset(int64_t dec);
// Decodes one packet into `out` (`out_len` bytes). `frame_size` is the capacity in samples per
// channel (`frame_size * channels * 2` (pcm16) or `* 4` (float) bytes must fit in `out_len`; at
// most 120 ms) and must hold the packet's duration. `fec` = 1 instead decodes the packet's
// in-band FEC copy of the previous (lost) frame, as long as the packet itself (conceal any
// longer gap first with `pion_opus_decode_plc_*`). Returns samples per channel, or a negative
// status. An empty packet returns `PION_OPUS_E_EMPTY_PACKET`: loss concealment is the explicit
// `pion_opus_decode_plc_*`.
int32_t pion_opus_decode_pcm16(
    int64_t dec,
    const uint8_t *packet,
    int64_t packet_len,
    uint8_t *out,
    int64_t out_len,
    int32_t frame_size,
    int32_t fec);
int32_t pion_opus_decode_float(
    int64_t dec,
    const uint8_t *packet,
    int64_t packet_len,
    uint8_t *out,
    int64_t out_len,
    int32_t frame_size,
    int32_t fec);
// Packet loss concealment for `frame_size` samples per channel (a multiple of 2.5 ms).
int32_t pion_opus_decode_plc_pcm16(int64_t dec, uint8_t *out, int64_t out_len, int32_t frame_size);
int32_t pion_opus_decode_plc_float(int64_t dec, uint8_t *out, int64_t out_len, int32_t frame_size);
// Range coder state after the last decode (RFC 6716 conformance check), written to `*out`.
int32_t pion_opus_decoder_final_range(int64_t dec, int64_t *out);
// Duration (samples per channel) of the last decoded packet, written to `*out`.
int32_t pion_opus_decoder_last_packet_duration(int64_t dec, int64_t *out);

// Stateless packet inspection (negative status on malformed input).
int32_t pion_opus_packet_bandwidth(const uint8_t *packet, int64_t packet_len);
int32_t pion_opus_packet_nb_channels(const uint8_t *packet, int64_t packet_len);
int32_t pion_opus_packet_nb_frames(const uint8_t *packet, int64_t packet_len);
int32_t pion_opus_packet_nb_samples(const uint8_t *packet, int64_t packet_len, int32_t sample_rate);

// Encoder. `application` is one of `PION_OPUS_APP_*`.
int64_t pion_opus_encoder_new(int32_t sample_rate, int32_t channels, int32_t application);
int32_t pion_opus_encoder_close(int64_t enc);
int32_t pion_opus_encoder_reset(int64_t enc);
// Encodes `frame_size` samples per channel (2.5/5/10/20/40/60/80/100/120 ms) of interleaved
// pcm16 from `pcm` (`pcm_len` bytes, at least `frame_size * channels * 2`) into `out`.
// Returns the packet length in bytes, or a negative status.
int32_t pion_opus_encode_pcm16(
    int64_t enc,
    const uint8_t *pcm,
    int64_t pcm_len,
    int32_t frame_size,
    uint8_t *out,
    int64_t out_len);
int32_t pion_opus_encoder_set(int64_t enc, int32_t key, int32_t value);
int32_t pion_opus_encoder_get(int64_t enc, int32_t key, int64_t *out);

#ifdef __cplusplus
}
#endif

#endif
