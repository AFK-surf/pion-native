// Single-file model pack (.pocr) format validator for packages/ocr.
//
// Layout (little-endian, 48-byte fixed header + 5 contiguous payloads):
//   [0..8)   magic: "POCR0001"
//   [8..16)  uint64 det_param_len
//   [16..24) uint64 det_bin_len
//   [24..32) uint64 rec_param_len
//   [32..40) uint64 rec_bin_len
//   [40..48) uint64 dict_len
//   [48..)   det.param || det.bin || rec.param || rec.bin || dict.txt
#ifndef PION_OCR_PACK_H
#define PION_OCR_PACK_H

#include <stdint.h>
#include <string.h>

#define PION_OCR_PACK_HEADER_SIZE 48u
#define PION_OCR_PACK_MAX_PARAM_BYTES (16u * 1024u * 1024u)
#define PION_OCR_PACK_MAX_BIN_BYTES (256u * 1024u * 1024u)
#define PION_OCR_PACK_MAX_DICT_BYTES (16u * 1024u * 1024u)
#define PION_OCR_PACK_MAX_TOTAL_BYTES (300u * 1024u * 1024u)

typedef struct {
    uint64_t det_param_len;
    uint64_t det_bin_len;
    uint64_t rec_param_len;
    uint64_t rec_bin_len;
    uint64_t dict_len;
} po_pack_header_t;

static inline uint64_t po_read_u64_le(const uint8_t p[8]) {
    return (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) | ((uint64_t)p[3] << 24) |
           ((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40) | ((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
}

// Parses and validates header against total file size.
// Returns 0 on success, PION_OCR_E_NOT_A_MODEL for bad magic, PION_OCR_E_DAMAGED for bad lengths.
static int32_t po_pack_parse_header(const uint8_t hdr[PION_OCR_PACK_HEADER_SIZE],
                                    uint64_t file_size, po_pack_header_t *out) {
    static const uint8_t magic[8] = {'P', 'O', 'C', 'R', '0', '0', '0', '1'};
    if (file_size < PION_OCR_PACK_HEADER_SIZE || memcmp(hdr, magic, 8) != 0) {
        return PION_OCR_E_NOT_A_MODEL;
    }
    po_pack_header_t h;
    h.det_param_len = po_read_u64_le(hdr + 8);
    h.det_bin_len = po_read_u64_le(hdr + 16);
    h.rec_param_len = po_read_u64_le(hdr + 24);
    h.rec_bin_len = po_read_u64_le(hdr + 32);
    h.dict_len = po_read_u64_le(hdr + 40);

    if (h.det_param_len == 0 || h.det_bin_len == 0 || h.rec_param_len == 0 || h.rec_bin_len == 0 || h.dict_len == 0) {
        return PION_OCR_E_DAMAGED;
    }
    if (h.det_param_len > PION_OCR_PACK_MAX_PARAM_BYTES || h.rec_param_len > PION_OCR_PACK_MAX_PARAM_BYTES ||
        h.det_bin_len > PION_OCR_PACK_MAX_BIN_BYTES || h.rec_bin_len > PION_OCR_PACK_MAX_BIN_BYTES ||
        h.dict_len > PION_OCR_PACK_MAX_DICT_BYTES) {
        return PION_OCR_E_DAMAGED;
    }
    const uint64_t total = (uint64_t)PION_OCR_PACK_HEADER_SIZE + h.det_param_len + h.det_bin_len +
                           h.rec_param_len + h.rec_bin_len + h.dict_len;
    if (total > PION_OCR_PACK_MAX_TOTAL_BYTES || total != file_size) {
        return PION_OCR_E_DAMAGED;
    }
    *out = h;
    return 0;
}

#endif
