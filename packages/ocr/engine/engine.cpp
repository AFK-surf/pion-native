// Static ncnn CPU + PP-OCRv5 Mobile FP16 engine implementing pion_ocr_engine.h (poe_*).
// Built with NCNN_OPENMP=OFF, NCNN_SIMPLESTL=ON, -fno-exceptions, -fno-rtti.
// Uses only C standard headers + ncnn headers to stay 100% compatible with NCNN_SIMPLESTL=ON
// and avoid libstdc++/libc++ runtime dependencies across platforms.
#define POE_BUILD 1
#include "pion_ocr_engine.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "mat.h"
#include "net.h"

namespace {

// Holds an immutable copy of a model's .param (NUL-terminated) and .bin buffers
// because ncnn::Net::load_model(const unsigned char*) references the buffer in place.
struct MemModel {
    char *param;
    unsigned char *bin;
    ncnn::Net net;

    MemModel() : param(NULL), bin(NULL) {}
    ~MemModel() {
        net.clear();
        free(param);
        free(bin);
    }

    bool load(const uint8_t *p, size_t plen, const uint8_t *b, size_t blen, int32_t threads) {
        if (p == NULL || plen == 0 || b == NULL || blen == 0) {
            return false;
        }
        param = (char *)malloc(plen + 1);
        bin = (unsigned char *)malloc(blen);
        if (param == NULL || bin == NULL) {
            return false;
        }
        memcpy(param, p, plen);
        param[plen] = '\0';
        memcpy(bin, b, blen);

        net.opt.use_vulkan_compute = false;
        net.opt.use_fp16_packed = true;
        net.opt.use_fp16_storage = true;
        net.opt.use_fp16_arithmetic = false;
        net.opt.lightmode = true;
        net.opt.num_threads = threads > 0 ? threads : 1;

        if (net.load_param_mem(param) != 0) {
            return false;
        }
        if (net.load_model(bin) <= 0) {
            return false;
        }
        return !net.input_names().empty() && !net.output_names().empty();
    }
};

struct Dict {
    char *buf;
    const char **entries;
    size_t *lens;
    size_t count;

    Dict() : buf(NULL), entries(NULL), lens(NULL), count(0) {}
    ~Dict() {
        free(buf);
        free(entries);
        free(lens);
    }

    bool load(const uint8_t *data, size_t len) {
        if (data == NULL || len == 0) {
            return false;
        }
        buf = (char *)malloc(len + 1);
        if (buf == NULL) {
            return false;
        }
        memcpy(buf, data, len);
        buf[len] = '\0';

        // First pass: count lines.
        size_t lines = 0;
        for (size_t i = 0; i < len; i++) {
            if (buf[i] == '\n') {
                lines++;
            }
        }
        if (len > 0 && buf[len - 1] != '\n') {
            lines++;
        }
        if (lines == 0) {
            return false;
        }

        // Index 0 = CTC blank, 1..lines = dict tokens, lines+1 = space fallback.
        const size_t cap = lines + 2;
        entries = (const char **)calloc(cap, sizeof(const char *));
        lens = (size_t *)calloc(cap, sizeof(size_t));
        if (entries == NULL || lens == NULL) {
            return false;
        }
        entries[0] = "";
        lens[0] = 0;
        size_t idx = 1;
        size_t start = 0;
        for (size_t i = 0; i <= len; i++) {
            if (i == len || buf[i] == '\n') {
                size_t end = i;
                if (end > start && buf[end - 1] == '\r') {
                    end--;
                }
                if (end > start || i < len) {
                    buf[end] = '\0';
                    entries[idx] = buf + start;
                    lens[idx] = end - start;
                    idx++;
                }
                start = i + 1;
            }
        }
        entries[idx] = " ";
        lens[idx] = 1;
        count = idx + 1;
        return count > 2;
    }
};

static int32_t align32(int32_t v) {
    int32_t r = ((v + 16) / 32) * 32;
    return r < 32 ? 32 : r;
}

static ncnn::Mat make_resized_bgr(const uint8_t *pixels, int32_t w, int32_t h, int32_t stride,
                                  int32_t channels, int32_t target_w, int32_t target_h) {
    const int pixel_type = (channels == 4) ? ncnn::Mat::PIXEL_RGBA2BGR : ncnn::Mat::PIXEL_RGB2BGR;
    return ncnn::Mat::from_pixels_resize(pixels, pixel_type, w, h, stride, target_w, target_h);
}

// Pure C++ DBNet post-processing (connected components + unclip_ratio=1.5), zero OpenCV dependency.
static int32_t db_postprocess(const float *prob, int32_t map_w, int32_t map_h,
                              int32_t orig_w, int32_t orig_h,
                              poe_box_t **out_boxes, int32_t *out_count) {
    const float thresh = 0.3f;
    const float box_thresh = 0.6f;
    const float unclip_ratio = 1.5f;
    const int32_t max_candidates = 1000;

    const size_t npix = (size_t)map_w * (size_t)map_h;
    uint8_t *visited = (uint8_t *)calloc(npix, 1);
    int32_t *queue = (int32_t *)malloc(npix * sizeof(int32_t));
    if (visited == NULL || queue == NULL) {
        free(visited);
        free(queue);
        return POE_NOMEM;
    }

    poe_box_t *boxes = NULL;
    int32_t count = 0;
    int32_t cap = 0;

    const float scale_x = (float)orig_w / (float)map_w;
    const float scale_y = (float)orig_h / (float)map_h;

    for (int32_t y = 0; y < map_h && count < max_candidates; y++) {
        for (int32_t x = 0; x < map_w && count < max_candidates; x++) {
            const int32_t idx0 = y * map_w + x;
            if (visited[idx0] || prob[idx0] < thresh) {
                continue;
            }
            // BFS 4-connected component.
            int32_t qh = 0, qt = 0;
            queue[qt++] = idx0;
            visited[idx0] = 1;

            int32_t min_x = x, max_x = x, min_y = y, max_y = y;
            double prob_sum = 0.0;
            int32_t area = 0;

            while (qh < qt) {
                const int32_t cur = queue[qh++];
                const int32_t cx = cur % map_w;
                const int32_t cy = cur / map_w;
                if (cx < min_x) min_x = cx;
                if (cx > max_x) max_x = cx;
                if (cy < min_y) min_y = cy;
                if (cy > max_y) max_y = cy;
                prob_sum += (double)prob[cur];
                area++;

                const int32_t dx[4] = {-1, 1, 0, 0};
                const int32_t dy[4] = {0, 0, -1, 1};
                for (int d = 0; d < 4; d++) {
                    const int32_t nx = cx + dx[d];
                    const int32_t ny = cy + dy[d];
                    if (nx >= 0 && nx < map_w && ny >= 0 && ny < map_h) {
                        const int32_t nidx = ny * map_w + nx;
                        if (!visited[nidx] && prob[nidx] >= thresh) {
                            visited[nidx] = 1;
                            queue[qt++] = nidx;
                        }
                    }
                }
            }

            if (area < 4) {
                continue;
            }
            const float mean_score = (float)(prob_sum / (double)area);
            if (mean_score < box_thresh) {
                continue;
            }

            const float bw = (float)(max_x - min_x + 1);
            const float bh = (float)(max_y - min_y + 1);
            if (bw < 3.0f || bh < 3.0f) {
                continue;
            }
            // DBNet Vatti-style unclip approximation for axis-aligned boxes:
            // distance = area * unclip_ratio / perimeter
            const float perim = 2.0f * (bw + bh);
            const float dist = (bw * bh * unclip_ratio) / (perim > 1.0f ? perim : 1.0f);

            int32_t bx0 = (int32_t)floorf(((float)min_x - dist) * scale_x);
            int32_t by0 = (int32_t)floorf(((float)min_y - dist) * scale_y);
            int32_t bx1 = (int32_t)ceilf(((float)(max_x + 1) + dist) * scale_x);
            int32_t by1 = (int32_t)ceilf(((float)(max_y + 1) + dist) * scale_y);
            if (bx0 < 0) bx0 = 0;
            if (by0 < 0) by0 = 0;
            if (bx1 > orig_w) bx1 = orig_w;
            if (by1 > orig_h) by1 = orig_h;
            if (bx1 - bx0 < 4 || by1 - by0 < 4) {
                continue;
            }

            if (count == cap) {
                int32_t ncap = cap == 0 ? 32 : cap * 2;
                poe_box_t *nb = (poe_box_t *)realloc(boxes, (size_t)ncap * sizeof(poe_box_t));
                if (nb == NULL) {
                    free(boxes);
                    free(visited);
                    free(queue);
                    return POE_NOMEM;
                }
                boxes = nb;
                cap = ncap;
            }
            boxes[count].x0 = bx0;
            boxes[count].y0 = by0;
            boxes[count].x1 = bx1;
            boxes[count].y1 = by1;
            boxes[count].score = mean_score;
            count++;
        }
    }

    free(visited);
    free(queue);
    *out_boxes = boxes;
    *out_count = count;
    return POE_OK;
}

} // namespace

struct poe_engine {
    MemModel det;
    MemModel rec;
    Dict dict;
    int32_t threads;
};

int32_t poe_abi(void) { return POE_ABI; }

poe_engine *poe_open_memory(const uint8_t *det_param, size_t det_param_len,
                            const uint8_t *det_bin, size_t det_bin_len,
                            const uint8_t *rec_param, size_t rec_param_len,
                            const uint8_t *rec_bin, size_t rec_bin_len,
                            const uint8_t *dict, size_t dict_len,
                            int32_t threads) {
    poe_engine *e = new poe_engine();
    if (e == NULL) {
        return NULL;
    }
    e->threads = threads > 0 ? threads : 1;
    if (!e->det.load(det_param, det_param_len, det_bin, det_bin_len, e->threads) ||
        !e->rec.load(rec_param, rec_param_len, rec_bin, rec_bin_len, e->threads) ||
        !e->dict.load(dict, dict_len)) {
        delete e;
        return NULL;
    }
    return e;
}

void poe_close(poe_engine *e) { delete e; }

int32_t poe_run_det(poe_engine *e, const uint8_t *pixels, int32_t width, int32_t height,
                    int32_t stride, int32_t channels, int32_t max_side_len,
                    poe_stop_fn should_stop, void *stop_ctx,
                    poe_box_t **out_boxes, int32_t *out_count) {
    if (e == NULL || pixels == NULL || width <= 0 || height <= 0 ||
        (channels != 3 && channels != 4) || out_boxes == NULL || out_count == NULL) {
        return POE_INVALID;
    }
    if (should_stop != NULL && should_stop(stop_ctx) != 0) {
        return POE_STOPPED;
    }

    const int32_t limit = max_side_len > 0 ? max_side_len : 960;
    const int32_t max_dim = width > height ? width : height;
    float ratio = 1.0f;
    if (max_dim > limit) {
        ratio = (float)limit / (float)max_dim;
    }
    const int32_t rw = align32((int32_t)roundf((float)width * ratio));
    const int32_t rh = align32((int32_t)roundf((float)height * ratio));

    ncnn::Mat in = make_resized_bgr(pixels, width, height, stride, channels, rw, rh);
    if (in.empty()) {
        return POE_NOMEM;
    }
    // PP-OCRv5_mobile_det inference.yml: BGR, mean=[0.485,0.456,0.406]*255, std=[0.229,0.224,0.225]*255
    const float mean_vals[3] = {0.485f * 255.0f, 0.456f * 255.0f, 0.406f * 255.0f};
    const float norm_vals[3] = {1.0f / (0.229f * 255.0f), 1.0f / (0.224f * 255.0f), 1.0f / (0.225f * 255.0f)};
    in.substract_mean_normalize(mean_vals, norm_vals);

    if (should_stop != NULL && should_stop(stop_ctx) != 0) {
        return POE_STOPPED;
    }

    ncnn::Extractor ex = e->det.net.create_extractor();
    const char *in_name = e->det.net.input_names()[0];
    const char *out_name = e->det.net.output_names()[0];
    if (ex.input(in_name, in) != 0) {
        return POE_FAILED;
    }
    ncnn::Mat out;
    if (ex.extract(out_name, out) != 0 || out.empty()) {
        return POE_FAILED;
    }

    if (should_stop != NULL && should_stop(stop_ctx) != 0) {
        return POE_STOPPED;
    }

    return db_postprocess((const float *)out.data, out.w, out.h, width, height, out_boxes, out_count);
}

int32_t poe_run_rec_argmax(poe_engine *e, const uint8_t *pixels, int32_t width, int32_t height,
                           int32_t stride, int32_t channels,
                           poe_stop_fn should_stop, void *stop_ctx,
                           char **out_text, int64_t *out_len, float *out_score,
                           poe_token_t **out_tokens, int32_t *out_token_count) {
    if (e == NULL || pixels == NULL || width <= 0 || height <= 0 ||
        (channels != 3 && channels != 4) ||
        out_text == NULL || out_len == NULL || out_score == NULL) {
        return POE_INVALID;
    }
    if (out_tokens != NULL) *out_tokens = NULL;
    if (out_token_count != NULL) *out_token_count = 0;
    if (should_stop != NULL && should_stop(stop_ctx) != 0) {
        return POE_STOPPED;
    }

    // PP-OCRv5_mobile_rec target height = 48, preserve aspect ratio, clamp width to [8, 1600].
    const int32_t target_h = 48;
    int32_t target_w = (int32_t)ceilf((float)width * ((float)target_h / (float)height));
    if (target_w < 8) target_w = 8;
    if (target_w > 1600) target_w = 1600;

    ncnn::Mat in = make_resized_bgr(pixels, width, height, stride, channels, target_w, target_h);
    if (in.empty()) {
        return POE_NOMEM;
    }
    const float mean_vals[3] = {127.5f, 127.5f, 127.5f};
    const float norm_vals[3] = {1.0f / 127.5f, 1.0f / 127.5f, 1.0f / 127.5f};
    in.substract_mean_normalize(mean_vals, norm_vals);

    if (should_stop != NULL && should_stop(stop_ctx) != 0) {
        return POE_STOPPED;
    }

    ncnn::Extractor ex = e->rec.net.create_extractor();
    const char *in_name = e->rec.net.input_names()[0];
    const char *out_name = e->rec.net.output_names()[0];
    if (ex.input(in_name, in) != 0) {
        return POE_FAILED;
    }
    ncnn::Mat out;
    if (ex.extract(out_name, out) != 0 || out.empty()) {
        return POE_FAILED;
    }

    // Perform argmax + CTC deduplication + dictionary mapping directly in C++ (zero logit FFI copy).
    // Output shape is typically (w=V, h=T) for 2D ncnn::Mat.
    const int32_t vocab = out.w;
    const int32_t steps = out.h;
    // Dict holds: 0=blank, 1..N=dict lines, N+1=space fallback (count == N + 2).
    // PP-OCRv5 models output either N+2 (with space) or N+1 (without space) classes; reject mismatches.
    if (vocab <= 1 || steps <= 0 ||
        (size_t)vocab < e->dict.count - 1 || (size_t)vocab > e->dict.count) {
        return POE_FAILED;
    }

    char *acc = NULL;
    size_t acc_len = 0;
    size_t acc_cap = 0;
    poe_token_t *tarr = NULL;
    int32_t tn = 0;
    int32_t tcap = 0;
    double score_sum = 0.0;
    int32_t char_count = 0;

    // Decode CTC runs [run_start, run_end) and record each run's midpoint in slice pixels:
    // center_x = (run_start + run_end) * 0.5f * width / steps.
    int32_t run_idx = 0;
    int32_t run_start = 0;
    double run_score_sum = 0.0;
    int32_t run_len = 0;

    for (int32_t t = 0; t <= steps; t++) {
        int32_t best_idx = 0;
        float best_val = 0.0f;
        if (t < steps) {
            const float *row = out.row(t);
            best_val = row[0];
            for (int32_t v = 1; v < vocab; v++) {
                if (row[v] > best_val) {
                    best_val = row[v];
                    best_idx = v;
                }
            }
        }
        if (t < steps && best_idx == run_idx) {
            run_score_sum += (double)best_val;
            run_len++;
            continue;
        }
        // Flush previous non-blank CTC run [run_start, t).
        if (run_idx > 0 && run_len > 0 && (size_t)run_idx < e->dict.count) {
            const char *tok = e->dict.entries[run_idx];
            const size_t tlen = e->dict.lens[run_idx];
            const float mean_s = (float)(run_score_sum / (double)run_len);
            const int32_t off = (int32_t)acc_len;
            if (tlen > 0) {
                if (acc_len + tlen + 1 > acc_cap) {
                    size_t ncap = acc_cap == 0 ? 64 : acc_cap * 2;
                    while (ncap < acc_len + tlen + 1) ncap *= 2;
                    char *nb = (char *)realloc(acc, ncap);
                    if (nb == NULL) {
                        free(acc);
                        free(tarr);
                        return POE_NOMEM;
                    }
                    acc = nb;
                    acc_cap = ncap;
                }
                memcpy(acc + acc_len, tok, tlen);
                acc_len += tlen;
                acc[acc_len] = '\0';
            }
            if (out_tokens != NULL && out_token_count != NULL) {
                if (tn == tcap) {
                    int32_t ncap = tcap == 0 ? 32 : tcap * 2;
                    poe_token_t *nt = (poe_token_t *)realloc(tarr, (size_t)ncap * sizeof(poe_token_t));
                    if (nt == NULL) {
                        free(acc);
                        free(tarr);
                        return POE_NOMEM;
                    }
                    tarr = nt;
                    tcap = ncap;
                }
                tarr[tn].byte_off = off;
                tarr[tn].byte_len = (int32_t)tlen;
                tarr[tn].center_x = ((float)run_start + (float)t) * 0.5f * (float)width / (float)steps;
                tarr[tn].score = mean_s;
                tn++;
            }
            score_sum += (double)mean_s;
            char_count++;
        }
        run_idx = best_idx;
        run_start = t;
        run_score_sum = (double)best_val;
        run_len = (t < steps) ? 1 : 0;
    }

    if (acc == NULL) {
        acc = (char *)malloc(1);
        if (acc == NULL) {
            free(tarr);
            return POE_NOMEM;
        }
        acc[0] = '\0';
    }
    *out_text = acc;
    *out_len = (int64_t)acc_len;
    *out_score = char_count > 0 ? (float)(score_sum / (double)char_count) : 0.0f;
    if (out_tokens != NULL && out_token_count != NULL) {
        *out_tokens = tarr;
        *out_token_count = tn;
    } else {
        free(tarr);
    }
    return POE_OK;
}

void poe_free(void *p) { free(p); }
