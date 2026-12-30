// Minimal smoke test for the real static libocr_engine.a (without or with a real .pocr model pack).
// Usage:
//   smoke --abi-only
//   smoke <model.pocr> <image.ppm> [threads] [--expect <substring>]
#include "pion_ocr.h"
#include "pion_ocr_engine.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void *pion_alloc(uint32_t size, uint16_t tag, void (*drop)(void *)) {
    (void)tag;
    (void)drop;
    return malloc(size);
}

static uint8_t *load_ppm(const char *path, int32_t *out_w, int32_t *out_h) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) return NULL;
    char magic[3] = {0};
    int w = 0, h = 0, maxv = 0;
    if (fscanf(f, "%2s %d %d %d", magic, &w, &h, &maxv) != 4 || strcmp(magic, "P6") != 0 ||
        w <= 0 || h <= 0 || maxv != 255) {
        fclose(f);
        return NULL;
    }
    (void)fgetc(f);
    size_t n = (size_t)w * (size_t)h * 3;
    uint8_t *buf = (uint8_t *)malloc(n);
    if (buf == NULL || fread(buf, 1, n, f) != n) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *out_w = w;
    *out_h = h;
    return buf;
}

int main(int argc, char **argv) {
    const int32_t abi = poe_abi();
    printf("poe_abi=%d default_threads=%d\n", abi, pion_ocr_default_threads());
    if (abi != POE_ABI) {
        fprintf(stderr, "ABI mismatch: got %d, want %d\n", abi, POE_ABI);
        return 1;
    }
    if (argc == 2 && strcmp(argv[1], "--abi-only") == 0) {
        return 0;
    }
    if (argc < 3) {
        fprintf(stderr, "usage: %s --abi-only | %s <model.pocr> <image.ppm> [threads] [--expect <substr>]\n",
                argv[0], argv[0]);
        return 2;
    }
    const char *pack = argv[1];
    const char *ppm = argv[2];
    int32_t threads = pion_ocr_default_threads();
    const char *expect_substr = NULL;

    for (int i = 3; i < argc; i++) {
        if (strcmp(argv[i], "--expect") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "--expect requires a substring argument\n");
                return 2;
            }
            expect_substr = argv[++i];
        } else if (i == 3) {
            threads = atoi(argv[i]);
        } else {
            fprintf(stderr, "unknown argument: %s\n", argv[i]);
            return 2;
        }
    }

    int32_t w = 0, h = 0;
    uint8_t *rgb = load_ppm(ppm, &w, &h);
    if (rgb == NULL) {
        fprintf(stderr, "failed to load binary PPM (P6): %s\n", ppm);
        return 3;
    }

    int64_t eng = pion_ocr_open_pack(pack, (int64_t)strlen(pack), threads);
    if (eng < 0) {
        fprintf(stderr, "pion_ocr_open_pack failed: %lld\n", (long long)eng);
        free(rgb);
        return 4;
    }

    pion_ocr_box_t *boxes = NULL;
    int32_t count = 0;
    int32_t rc = pion_ocr_run_det(eng, rgb, (int64_t)w * h * 3, w, h, 3, 960, NULL, NULL, &boxes, &count);
    if (rc != 0) {
        fprintf(stderr, "pion_ocr_run_det failed: %d\n", rc);
        pion_ocr_close(eng);
        free(rgb);
        return 5;
    }
    printf("detected %d boxes\n", count);
    if (count <= 0) {
        fprintf(stderr, "smoke failed: 0 text boxes detected\n");
        pion_ocr_free(boxes);
        pion_ocr_close(eng);
        free(rgb);
        return 6;
    }

    char *joined = NULL;
    size_t joined_len = 0, joined_cap = 0;
    int exit_code = 0;

    for (int32_t i = 0; i < count; i++) {
        char *text = NULL;
        int64_t tlen = 0;
        float score = 0.0f;
        rc = pion_ocr_run_rec_argmax(eng, rgb, (int64_t)w * h * 3, w, h, 3,
                                     boxes[i].x0, boxes[i].y0, boxes[i].x1, boxes[i].y1,
                                     boxes[i].is_vertical, NULL, NULL, &text, &tlen, &score);
        if (rc != 0) {
            fprintf(stderr, "pion_ocr_run_rec_argmax failed on box %d: %d\n", i, rc);
            exit_code = 7;
            break;
        }
        printf("  [%d] (%d,%d)-(%d,%d) vert=%d det=%.3f rec=%.3f text=%s\n",
               i, boxes[i].x0, boxes[i].y0, boxes[i].x1, boxes[i].y1,
               boxes[i].is_vertical, boxes[i].score, score, text);
        if (expect_substr != NULL && tlen > 0) {
            const size_t need = joined_len + (size_t)tlen + 2;
            if (need > joined_cap) {
                size_t ncap = joined_cap == 0 ? 256 : joined_cap * 2;
                while (ncap < need) ncap *= 2;
                char *nb = (char *)realloc(joined, ncap);
                if (nb == NULL) {
                    pion_ocr_free(text);
                    exit_code = 7;
                    break;
                }
                joined = nb;
                joined_cap = ncap;
            }
            if (joined_len > 0) {
                joined[joined_len++] = '\n';
            }
            memcpy(joined + joined_len, text, (size_t)tlen);
            joined_len += (size_t)tlen;
            joined[joined_len] = '\0';
        }
        pion_ocr_free(text);
    }

    if (exit_code == 0 && expect_substr != NULL) {
        if (joined == NULL || strstr(joined, expect_substr) == NULL) {
            fprintf(stderr, "smoke failed: expected substring \"%s\" not found in recognized text\n",
                    expect_substr);
            exit_code = 8;
        }
    }

    free(joined);
    pion_ocr_free(boxes);
    pion_ocr_close(eng);
    free(rgb);
    return exit_code;
}
