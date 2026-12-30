// Standalone C11 unit, guard, and concurrency tests for packages/ocr (with pion_ocr_fake.c).
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "pion_ocr.h"
#include "pion_ocr_fake.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
typedef HANDLE th_t;
static int th_start(th_t *t, void *(*fn)(void *), void *arg) {
    *t = CreateThread(NULL, 0, (LPTHREAD_START_ROUTINE)fn, arg, 0, NULL);
    return *t != NULL;
}
static void th_join(th_t t) {
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
}
static void th_yield(void) { SwitchToThread(); }
#else
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
typedef pthread_t th_t;
static int th_start(th_t *t, void *(*fn)(void *), void *arg) { return pthread_create(t, NULL, fn, arg) == 0; }
static void th_join(th_t t) { pthread_join(t, NULL); }
static void th_yield(void) { sched_yield(); }
#endif

static int g_failed = 0;

#define CHECK(cond, msg)                                                              \
    do {                                                                              \
        if (!(cond)) {                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, (msg));           \
            g_failed++;                                                               \
        }                                                                             \
    } while (0)

// Stub for pion_alloc used by pion_ocr_own.
static void (*g_last_drop)(void *) = NULL;
void *pion_alloc(uint32_t size, uint16_t tag, void (*drop)(void *)) {
    (void)tag;
    g_last_drop = drop;
    return malloc(size);
}

static void write_u64_le(uint8_t p[8], uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)((v >> (i * 8)) & 0xFFu);
    }
}

static int make_temp_pack(char *path_out, size_t cap, int corrupt_size) {
#if defined(_WIN32)
    char dir[MAX_PATH];
    GetTempPathA(sizeof(dir), dir);
    snprintf(path_out, cap, "%spion_ocr_test_%lu_%d.pocr", dir, (unsigned long)GetCurrentProcessId(), corrupt_size);
#else
    snprintf(path_out, cap, "/tmp/pion_ocr_test_%ld_%d.pocr", (long)getpid(), corrupt_size);
#endif
    FILE *f = fopen(path_out, "wb");
    if (f == NULL) return 0;
    uint8_t hdr[48];
    memcpy(hdr, "POCR0001", 8);
    const char *s1 = "det_param";
    const char *s2 = "det_bin_data";
    const char *s3 = "rec_param";
    const char *s4 = "rec_bin_data";
    const char *s5 = "a\nb\nc\n";
    write_u64_le(hdr + 8, strlen(s1));
    write_u64_le(hdr + 16, strlen(s2));
    write_u64_le(hdr + 24, strlen(s3));
    write_u64_le(hdr + 32, strlen(s4));
    write_u64_le(hdr + 40, strlen(s5) + (corrupt_size ? 5u : 0u));
    fwrite(hdr, 1, 48, f);
    fwrite(s1, 1, strlen(s1), f);
    fwrite(s2, 1, strlen(s2), f);
    fwrite(s3, 1, strlen(s3), f);
    fwrite(s4, 1, strlen(s4), f);
    fwrite(s5, 1, strlen(s5), f);
    fclose(f);
    return 1;
}

static void test_sha256(void) {
    char hex[65];
    pion_ocr_test_sha256("", 0, hex);
    CHECK(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0,
          "sha256 empty vector");
    pion_ocr_test_sha256("abc", 3, hex);
    CHECK(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0,
          "sha256 abc vector");
}

static void test_pack_validation_and_open(void) {
    pion_ocr_fake_reset();
    char good[256], bad[256];
    CHECK(make_temp_pack(good, sizeof(good), 0), "create good pack");
    CHECK(make_temp_pack(bad, sizeof(bad), 1), "create bad pack");

    FILE *f = fopen(good, "rb");
    CHECK(f != NULL, "reopen good pack");
    uint8_t buf[512];
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    char hex[65];
    pion_ocr_test_sha256(buf, (int64_t)n, hex);

    CHECK(pion_ocr_check_pack(good, (int64_t)strlen(good), hex, 64, (int64_t)n) == 0, "check good pack");
    CHECK(pion_ocr_check_pack(good, (int64_t)strlen(good), hex, 64, (int64_t)n + 1) == PION_OCR_E_DAMAGED,
          "check pack wrong bytes");
    char wrong_hex[65];
    memcpy(wrong_hex, hex, 65);
    wrong_hex[0] = (wrong_hex[0] == 'a') ? 'b' : 'a';
    CHECK(pion_ocr_check_pack(good, (int64_t)strlen(good), wrong_hex, 64, (int64_t)n) == PION_OCR_E_DAMAGED,
          "check pack wrong sha");
    CHECK(pion_ocr_check_pack(bad, (int64_t)strlen(bad), NULL, 0, 0) == PION_OCR_E_DAMAGED,
          "check truncated pack");
    CHECK(pion_ocr_check_file_sha256(good, (int64_t)strlen(good), hex, 64, (int64_t)n) == 0,
          "check file sha256 ok");
    CHECK(pion_ocr_check_file_sha256(good, (int64_t)strlen(good), wrong_hex, 64, (int64_t)n) == PION_OCR_E_DAMAGED,
          "check file sha256 mismatch");

    // Reject legacy POE_ABI == 1 and unknown ABI versions.
    pion_ocr_fake_set_abi(1);
    CHECK(pion_ocr_open_pack(good, (int64_t)strlen(good), 0) == PION_OCR_E_UNSUPPORTED, "legacy abi=1 rejected");
    pion_ocr_fake_set_abi(999);
    CHECK(pion_ocr_open_pack(good, (int64_t)strlen(good), 0) == PION_OCR_E_UNSUPPORTED, "future abi mismatch");
    pion_ocr_fake_set_abi(POE_ABI);

    int64_t h = pion_ocr_open_pack(good, (int64_t)strlen(good), 2);
    CHECK(h > 0, "open good pack");
    CHECK(pion_ocr_test_live() == 1, "live == 1");
    CHECK(pion_ocr_fake_live_engines() == 1, "fake live == 1");

    void *owned = NULL;
    pion_ocr_own(h, &owned);
    CHECK(owned != NULL && g_last_drop != NULL, "own allocated");
    g_last_drop(owned);
    free(owned);
    CHECK(pion_ocr_test_live() == 0, "live == 0 after drop");
    CHECK(pion_ocr_fake_live_engines() == 0, "fake live == 0 after drop");
    CHECK(pion_ocr_close(h) == PION_OCR_E_BAD_HANDLE, "double close after drop returns BAD_HANDLE");

    remove(good);
    remove(bad);
}

static void test_image_guards_and_strict_reading_order(void) {
    pion_ocr_fake_reset();
    char pack[256];
    CHECK(make_temp_pack(pack, sizeof(pack), 0), "make pack");
    int64_t h = pion_ocr_open_pack(pack, (int64_t)strlen(pack), 1);
    CHECK(h > 0, "open pack");

    // 64 MP bomb guard: 8193 * 8193 > 64 MP.
    uint8_t dummy[16] = {0};
    pion_ocr_box_t *boxes = NULL;
    int32_t count = 0;
    CHECK(pion_ocr_run_det(h, dummy, (int64_t)sizeof(dummy), 8193, 8193, 4, 960, NULL, NULL, &boxes, &count) ==
              PION_OCR_E_IMAGE_TOO_LARGE,
          "64MP bomb guard on det");

    char *text = NULL;
    int64_t tlen = 0;
    float score = 0.0f;
    CHECK(pion_ocr_run_rec_argmax(h, dummy, (int64_t)sizeof(dummy), 9000, 9000, 4, 0, 0, 10, 10,
                                  PION_OCR_ORIENT_AUTO, NULL, NULL, &text, &tlen, &score) ==
              PION_OCR_E_IMAGE_TOO_LARGE,
          "64MP bomb guard on rec");
    CHECK(pion_ocr_run_det(h, dummy, 15, 2, 2, 4, 960, NULL, NULL, &boxes, &count) == PION_OCR_E_INVALID_ARG,
          "reject undersized compact buffer");

    // Strict weak ordering regression: 3 boxes that formed a cycle under naive tolerance comparator:
    // A(80,0,100,20), B(40,8,60,28), C(0,16,20,36). All 3! = 6 permutations MUST produce identical output.
    const poe_box_t base[3] = {
        {80, 0, 100, 20, 0.90f},
        {40, 8, 60, 28, 0.91f},
        {0, 16, 20, 36, 0.92f},
    };
    const int perms[6][3] = {
        {0, 1, 2}, {0, 2, 1}, {1, 0, 2},
        {1, 2, 0}, {2, 0, 1}, {2, 1, 0},
    };
    uint8_t *img = (uint8_t *)calloc(256 * 128 * 3, 1);
    pion_ocr_box_t ref[3];
    for (int p = 0; p < 6; p++) {
        poe_box_t perm_boxes[3] = {base[perms[p][0]], base[perms[p][1]], base[perms[p][2]]};
        pion_ocr_fake_set_boxes(perm_boxes, 3);
        CHECK(pion_ocr_run_det(h, img, 256 * 128 * 3, 256, 128, 3, 960, NULL, NULL, &boxes, &count) == 0,
              "run_det permutation ok");
        CHECK(count == 3, "count == 3");
        if (p == 0) {
            memcpy(ref, boxes, sizeof(ref));
            // Assert exact deterministic order: B(40,8), A(80,0), C(0,16).
            CHECK(ref[0].x0 == 40 && ref[0].y0 == 8, "first box is B(40,8)");
            CHECK(ref[1].x0 == 80 && ref[1].y0 == 0, "second box is A(80,0)");
            CHECK(ref[2].x0 == 0 && ref[2].y0 == 16, "third box is C(0,16)");
        } else {
            for (int k = 0; k < 3; k++) {
                CHECK(boxes[k].x0 == ref[k].x0 && boxes[k].y0 == ref[k].y0 &&
                          boxes[k].x1 == ref[k].x1 && boxes[k].y1 == ref[k].y1,
                      "all 6 permutations produce identical reading order");
            }
        }
        pion_ocr_free(boxes);
    }

    // Vertical boxes (h / w >= 1.5) sorted right-to-left.
    poe_box_t vboxes[2] = {
        {20, 10, 40, 90, 0.91f},
        {100, 10, 120, 90, 0.92f},
    };
    pion_ocr_fake_set_boxes(vboxes, 2);
    CHECK(pion_ocr_run_det(h, img, 256 * 128 * 3, 256, 128, 3, 960, NULL, NULL, &boxes, &count) == 0,
          "run_det vertical");
    CHECK(count == 2 && boxes[0].is_vertical == 1 && boxes[1].is_vertical == 1, "vertical flag set");
    CHECK(boxes[0].x0 == 100 && boxes[1].x0 == 20, "vertical right-to-left order");
    pion_ocr_free(boxes);

    free(img);
    CHECK(pion_ocr_close(h) == 0, "close handle");
    remove(pack);
}

static void test_vertical_rotation_slicing_and_seam_ownership(void) {
    pion_ocr_fake_reset();
    char pack[256];
    CHECK(make_temp_pack(pack, sizeof(pack), 0), "make pack");
    int64_t h = pion_ocr_open_pack(pack, (int64_t)strlen(pack), 1);
    CHECK(h > 0, "open pack");

    // 1. Vertical crop (10x30) CCW 90 deg rotation moves top-right to top-left.
    const int32_t W = 20, H = 40;
    uint8_t *img = (uint8_t *)calloc((size_t)W * (size_t)H * 3, 1);
    const int32_t x0 = 4, y0 = 5, cw = 10, ch = 30;
    uint8_t *top_right = img + ((size_t)y0 * (size_t)W + (size_t)(x0 + cw - 1)) * 3;
    top_right[0] = 11;
    top_right[1] = 22;
    top_right[2] = 33;

    char *text = NULL;
    int64_t tlen = 0;
    float score = 0.0f;
    CHECK(pion_ocr_run_rec_argmax(h, img, (int64_t)W * H * 3, W, H, 3, x0, y0, x0 + cw, y0 + ch,
                                  PION_OCR_ORIENT_AUTO, NULL, NULL, &text, &tlen, &score) == 0,
          "vertical rec ok");
    CHECK(pion_ocr_fake_last_rec_width() == 30 && pion_ocr_fake_last_rec_height() == 10,
          "rotated dimensions swapped to 30x10");
    CHECK(strcmp(text, "w=30,h=10,p0=11,22,33") == 0, "CCW 90 deg top-right moved to top-left");
    pion_ocr_free(text);
    free(img);

    // 2. 1601 px horizontal line seam ownership:
    //    Slice 0 = [0, 1600) keeps [0, 1584); Slice 1 = [1568, 1601) keeps [16, 33) -> global [1584, 1601).
    //    Place tokens:
    //      - "中" at x=1572 (inside overlap [1568,1600), left of seam 1584 -> owned by slice 0 only)
    //      - "人" at x=1580, blank at 1581, "人" at x=1586 (true repeated chars across seam -> BOTH kept!)
    //      - "文" at x=1592 (inside overlap, right of seam 1584 -> owned by slice 1 only)
    //    Expected output: "中人人文" (no duplication, no dropped repeated char!).
    pion_ocr_fake_reset();
    const char *toks[3] = {"中", "人", "文"};
    pion_ocr_fake_set_rec_pixel_tokens(toks, 3, 0.95f);
    const int32_t W1601 = 1601, H1601 = 32;
    uint8_t *line1601 = (uint8_t *)calloc((size_t)W1601 * (size_t)H1601 * 3, 1);
    line1601[1572 * 3] = 1; // 中
    line1601[1580 * 3] = 2; // 人 (left of seam 1584)
    line1601[1586 * 3] = 2; // 人 (right of seam 1584)
    line1601[1592 * 3] = 3; // 文
    CHECK(pion_ocr_run_rec_argmax(h, line1601, (int64_t)W1601 * H1601 * 3, W1601, H1601, 3,
                                  0, 0, W1601, H1601, PION_OCR_ORIENT_HORIZONTAL,
                                  NULL, NULL, &text, &tlen, &score) == 0,
          "1601px seam rec ok");
    CHECK(pion_ocr_fake_rec_calls() == 2, "1601px split into 2 slices");
    CHECK(pion_ocr_fake_max_rec_width() <= PION_OCR_MAX_LINE_WIDTH, "max slice width <= 1600");
    CHECK(strcmp(text, "中人人文") == 0, "1601px seam preserves repeated chars without duplication");
    pion_ocr_free(text);
    free(line1601);

    // 3. Long vertical line (w=32, h=1700 -> rotated line_w=1700 > 1600):
    //    Top-right column (x = cw - 1 = 31) becomes row 0 after CCW 90 deg rotation.
    pion_ocr_fake_reset();
    pion_ocr_fake_set_rec_pixel_tokens(toks, 3, 0.93f);
    const int32_t VW = 32, VH = 1700;
    uint8_t *vline = (uint8_t *)calloc((size_t)VW * (size_t)VH * 3, 1);
    vline[((size_t)10 * VW + (VW - 1)) * 3] = 1;   // 中 at logical x=10
    vline[((size_t)1580 * VW + (VW - 1)) * 3] = 2; // 人 at logical x=1580
    vline[((size_t)1588 * VW + (VW - 1)) * 3] = 2; // 人 at logical x=1588
    vline[((size_t)1650 * VW + (VW - 1)) * 3] = 3; // 文 at logical x=1650
    CHECK(pion_ocr_run_rec_argmax(h, vline, (int64_t)VW * VH * 3, VW, VH, 3,
                                  0, 0, VW, VH, PION_OCR_ORIENT_AUTO,
                                  NULL, NULL, &text, &tlen, &score) == 0,
          "long vertical line rec ok");
    CHECK(pion_ocr_fake_rec_calls() == 2, "1700px vertical line split into 2 slices");
    CHECK(pion_ocr_fake_max_rec_width() <= PION_OCR_MAX_LINE_WIDTH, "vertical max slice width <= 1600");
    CHECK(strcmp(text, "中人人文") == 0, "long vertical seam preserves exact text");
    pion_ocr_free(text);
    free(vline);

    // 4. UTF-8 safe truncation in pion_ocr_fake_set_rec_text (never splits multi-byte Chinese char).
    pion_ocr_fake_reset();
    char long_zh[600];
    size_t pos = 0;
    while (pos + 3 < sizeof(long_zh)) {
        memcpy(long_zh + pos, "汉", 3);
        pos += 3;
    }
    long_zh[pos] = '\0';
    pion_ocr_fake_set_rec_text(long_zh, 0.99f);
    uint8_t small_img[16 * 16 * 3] = {0};
    CHECK(pion_ocr_run_rec_argmax(h, small_img, (int64_t)sizeof(small_img), 16, 16, 3,
                                  0, 0, 16, 16, PION_OCR_ORIENT_HORIZONTAL,
                                  NULL, NULL, &text, &tlen, &score) == 0,
          "utf8 truncated fake rec ok");
    CHECK(tlen > 0 && (tlen % 3) == 0, "truncated UTF-8 length is whole 3-byte Chinese chars");
    pion_ocr_free(text);

    CHECK(pion_ocr_close(h) == 0, "close handle");
    remove(pack);
}

static void join_seam_tokens(const pion_ocr_seam_tok_t *toks, int32_t n, char *out, size_t cap) {
    size_t pos = 0;
    for (int32_t i = 0; i < n; i++) {
        if (pos + (size_t)toks[i].byte_len < cap) {
            memcpy(out + pos, toks[i].utf8, (size_t)toks[i].byte_len);
            pos += (size_t)toks[i].byte_len;
        }
    }
    out[pos] = '\0';
}

static void test_production_seam_merge(void) {
    char buf[128];
    pion_ocr_seam_tok_t *merged = NULL;
    int32_t mn = 0;

    // 1. Double-emit offset counterexample: same char "文" predicted at 1580 (left) and 1588 (right).
    const pion_ocr_seam_tok_t l_dup[2] = {
        {"中", 3, 1550.0f, 0.95f},
        {"文", 3, 1580.0f, 0.92f},
    };
    const pion_ocr_seam_tok_t r_dup[2] = {
        {"文", 3, 1588.0f, 0.94f},
        {"字", 3, 1620.0f, 0.96f},
    };
    CHECK(pion_ocr_merge_seam(l_dup, 2, r_dup, 2, 1568.0f, 1600.0f, 16.0f, &merged, &mn) == 0,
          "seam merge double-emit ok");
    join_seam_tokens(merged, mn, buf, sizeof(buf));
    CHECK(mn == 3 && strcmp(buf, "中文字") == 0, "double-emit offset 1580/1588 merged to single char");
    pion_ocr_free(merged);

    // 2. Double-drop offset counterexample: same char "文" predicted at 1588 (left) and 1580 (right).
    const pion_ocr_seam_tok_t l_drop[2] = {
        {"中", 3, 1550.0f, 0.95f},
        {"文", 3, 1588.0f, 0.91f},
    };
    const pion_ocr_seam_tok_t r_drop[2] = {
        {"文", 3, 1580.0f, 0.93f},
        {"字", 3, 1620.0f, 0.96f},
    };
    CHECK(pion_ocr_merge_seam(l_drop, 2, r_drop, 2, 1568.0f, 1600.0f, 16.0f, &merged, &mn) == 0,
          "seam merge double-drop ok");
    join_seam_tokens(merged, mn, buf, sizeof(buf));
    CHECK(mn == 3 && strcmp(buf, "中文字") == 0, "double-drop offset 1588/1580 preserved as single char");
    pion_ocr_free(merged);

    // 3. True repeated characters "人人" across seam (1570 and 1596, distance 26 > tol 16): BOTH kept!
    const pion_ocr_seam_tok_t l_rep[2] = {
        {"中", 3, 1540.0f, 0.95f},
        {"人", 3, 1570.0f, 0.94f},
    };
    const pion_ocr_seam_tok_t r_rep[2] = {
        {"人", 3, 1596.0f, 0.94f},
        {"文", 3, 1620.0f, 0.95f},
    };
    CHECK(pion_ocr_merge_seam(l_rep, 2, r_rep, 2, 1568.0f, 1600.0f, 16.0f, &merged, &mn) == 0,
          "seam merge repeated chars ok");
    join_seam_tokens(merged, mn, buf, sizeof(buf));
    CHECK(mn == 4 && strcmp(buf, "中人人文") == 0, "true repeated chars 1570/1596 preserved");
    pion_ocr_free(merged);

    // 4. True repeated characters "人人" both visible inside overlap on both slices -> 1-to-1 paired to 2 chars!
    const pion_ocr_seam_tok_t l_rep2[2] = {
        {"人", 3, 1572.0f, 0.94f},
        {"人", 3, 1592.0f, 0.92f},
    };
    const pion_ocr_seam_tok_t r_rep2[2] = {
        {"人", 3, 1574.0f, 0.93f},
        {"人", 3, 1594.0f, 0.95f},
    };
    CHECK(pion_ocr_merge_seam(l_rep2, 2, r_rep2, 2, 1568.0f, 1600.0f, 16.0f, &merged, &mn) == 0,
          "seam merge dual repeated chars ok");
    join_seam_tokens(merged, mn, buf, sizeof(buf));
    CHECK(mn == 2 && strcmp(buf, "人人") == 0, "dual repeated chars 1-to-1 aligned without collapse");
    pion_ocr_free(merged);

    // 5. 2-to-1 repeated char in overlap: left has two runs (1572, 1588), right has one (1572) -> keep both!
    const pion_ocr_seam_tok_t l_2to1[2] = {
        {"人", 3, 1572.0f, 0.94f},
        {"人", 3, 1588.0f, 0.93f},
    };
    const pion_ocr_seam_tok_t r_2to1[1] = {
        {"人", 3, 1572.0f, 0.95f},
    };
    CHECK(pion_ocr_merge_seam(l_2to1, 2, r_2to1, 1, 1568.0f, 1600.0f, 16.0f, &merged, &mn) == 0,
          "seam merge 2-to-1 ok");
    join_seam_tokens(merged, mn, buf, sizeof(buf));
    CHECK(mn == 2 && strcmp(buf, "人人") == 0, "2-to-1 repeated char preserved");
    pion_ocr_free(merged);

    // 6. 1-to-2 repeated char in overlap: left has one run (1588), right has two (1572, 1588) -> keep both!
    const pion_ocr_seam_tok_t l_1to2[1] = {
        {"人", 3, 1588.0f, 0.94f},
    };
    const pion_ocr_seam_tok_t r_1to2[2] = {
        {"人", 3, 1572.0f, 0.93f},
        {"人", 3, 1588.0f, 0.95f},
    };
    CHECK(pion_ocr_merge_seam(l_1to2, 1, r_1to2, 2, 1568.0f, 1600.0f, 16.0f, &merged, &mn) == 0,
          "seam merge 1-to-2 ok");
    join_seam_tokens(merged, mn, buf, sizeof(buf));
    CHECK(mn == 2 && strcmp(buf, "人人") == 0, "1-to-2 repeated char preserved");
    pion_ocr_free(merged);
}

static int32_t always_stop(void *ctx) {
    int *called = (int *)ctx;
    (*called)++;
    return 1;
}

typedef struct {
    int64_t h;
    const uint8_t *img;
    int32_t w, hh;
    atomic_int *calls;
    atomic_int *unexpected_rc;
} worker_arg_t;

static int is_expected_concurrent_rc(int32_t rc) {
    return rc == 0 || rc == PION_OCR_E_CANCELLED || rc == PION_OCR_E_CLOSED || rc == PION_OCR_E_BAD_HANDLE;
}

static void *concurrent_worker(void *p) {
    worker_arg_t *a = (worker_arg_t *)p;
    for (int i = 0; i < 20; i++) {
        pion_ocr_box_t *boxes = NULL;
        int32_t count = 0;
        int32_t rc = pion_ocr_run_det(a->h, a->img, (int64_t)a->w * a->hh * 3, a->w, a->hh, 3, 960,
                                      NULL, NULL, &boxes, &count);
        atomic_fetch_add(a->calls, 1);
        if (!is_expected_concurrent_rc(rc)) {
            atomic_fetch_add(a->unexpected_rc, 1);
        }
        if (rc == 0) {
            pion_ocr_free(boxes);
        }
        char *text = NULL;
        int64_t len = 0;
        float score = 0.0f;
        rc = pion_ocr_run_rec_argmax(a->h, a->img, (int64_t)a->w * a->hh * 3, a->w, a->hh, 3,
                                     0, 0, a->w, a->hh, PION_OCR_ORIENT_HORIZONTAL,
                                     NULL, NULL, &text, &len, &score);
        atomic_fetch_add(a->calls, 1);
        if (!is_expected_concurrent_rc(rc)) {
            atomic_fetch_add(a->unexpected_rc, 1);
        }
        if (rc == 0) {
            pion_ocr_free(text);
        }
    }
    return NULL;
}

typedef struct {
    int64_t h;
    atomic_int *close_rc;
} close_arg_t;

static void *closer_thread(void *p) {
    close_arg_t *c = (close_arg_t *)p;
    atomic_store(c->close_rc, pion_ocr_close(c->h));
    return NULL;
}

static void test_cancel_and_concurrency(void) {
    pion_ocr_fake_reset();
    char pack[256];
    CHECK(make_temp_pack(pack, sizeof(pack), 0), "make pack");
    int64_t h = pion_ocr_open_pack(pack, (int64_t)strlen(pack), 2);
    CHECK(h > 0, "open pack");

    uint8_t *img = (uint8_t *)calloc(64 * 32 * 3, 1);
    int stop_hits = 0;
    pion_ocr_box_t *boxes = NULL;
    int32_t count = 0;
    CHECK(pion_ocr_run_det(h, img, 64 * 32 * 3, 64, 32, 3, 960, always_stop, &stop_hits, &boxes, &count) ==
              PION_OCR_E_CANCELLED,
          "callback stop cancels det");
    CHECK(stop_hits > 0, "stop callback invoked");

    CHECK(pion_ocr_cancel(h) == 0, "cancel handle");
    CHECK(pion_ocr_run_det(h, img, 64 * 32 * 3, 64, 32, 3, 960, NULL, NULL, &boxes, &count) ==
              PION_OCR_E_CANCELLED,
          "handle cancel flag cancels det");
    CHECK(pion_ocr_reset_cancel(h) == 0, "reset cancel");
    CHECK(pion_ocr_run_det(h, img, 64 * 32 * 3, 64, 32, 3, 960, NULL, NULL, &boxes, &count) == 0,
          "det works after reset_cancel");
    pion_ocr_free(boxes);

    // Deterministic in-flight drain test: gate poe_run_det so worker is guaranteed inside the
    // engine when close() starts, verify handle enters closing state, then release the gate.
    atomic_int gate_entered = 0, gate_release = 0, calls = 0, unexpected_rc = 0, close_rc = -999;
    pion_ocr_fake_set_det_gate(&gate_entered, &gate_release);
    worker_arg_t arg = {
        .h = h, .img = img, .w = 64, .hh = 32,
        .calls = &calls, .unexpected_rc = &unexpected_rc,
    };
    close_arg_t carg = {.h = h, .close_rc = &close_rc};
    th_t t1, t2, tc;
    int s1 = th_start(&t1, concurrent_worker, &arg);
    int s2 = th_start(&t2, concurrent_worker, &arg);
    CHECK(s1 && s2, "start both workers");
    if (s1 && s2) {
        while (atomic_load(&gate_entered) < 1) {
            th_yield();
        }
        int sc = th_start(&tc, closer_thread, &carg);
        CHECK(sc, "start closer thread");
        if (sc) {
            // Wait until close() has marked the slot closing (observable via E_CLOSED on cancel).
            int32_t cancel_rc = 0;
            while ((cancel_rc = pion_ocr_cancel(h)) == 0) {
                th_yield();
            }
            CHECK(cancel_rc == PION_OCR_E_CLOSED, "concurrent cancel sees E_CLOSED while draining");
            CHECK(atomic_load(&close_rc) == -999, "closer blocked waiting for in-flight drain");
            CHECK(pion_ocr_test_live() == 1 && pion_ocr_fake_live_engines() == 1,
                  "engine stays live until in-flight drain completes");
            atomic_store(&gate_release, 1);
            th_join(tc);
            CHECK(atomic_load(&close_rc) == 0, "closer returned 0 after draining in-flight");
        } else {
            atomic_store(&gate_release, 1);
            CHECK(pion_ocr_close(h) == 0, "fallback close");
        }
        th_join(t1);
        th_join(t2);
        CHECK(atomic_load(&calls) == 80, "all 80 worker calls completed");
        CHECK(atomic_load(&unexpected_rc) == 0, "no unexpected status codes under concurrent close");
    } else {
        atomic_store(&gate_release, 1);
        if (s1) th_join(t1);
        if (s2) th_join(t2);
        (void)pion_ocr_close(h);
    }
    pion_ocr_fake_set_det_gate(NULL, NULL);
    CHECK(pion_ocr_test_live() == 0, "live == 0 after concurrent close");
    CHECK(pion_ocr_fake_live_engines() == 0, "fake live == 0 after concurrent close");

    free(img);
    remove(pack);
}

int main(void) {
    CHECK(pion_ocr_default_threads() >= 1 && pion_ocr_default_threads() <= 4, "default_threads in 1..4");
    test_sha256();
    test_pack_validation_and_open();
    test_image_guards_and_strict_reading_order();
    test_vertical_rotation_slicing_and_seam_ownership();
    test_production_seam_merge();
    test_cancel_and_concurrency();
    printf("ocr: %d failed\n", g_failed);
    return g_failed != 0 ? 1 : 0;
}
