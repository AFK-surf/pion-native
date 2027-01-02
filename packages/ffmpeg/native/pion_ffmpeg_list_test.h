// Tests for pion_ffmpeg_list: demuxers, muxers, filters, pixel formats, sample formats, channel layouts, hwaccels.
// Included once in pion_ffmpeg_test.c.

#ifndef PION_FFMPEG_LIST_TEST_H
#define PION_FFMPEG_LIST_TEST_H

#include <libavfilter/avfilter.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/samplefmt.h>

static int list_has(const uint8_t *buf, int64_t len, const char *want) {
    int64_t at = 0;
    while (at < len) {
        const char *s = (const char *)(buf + at);
        if (strcmp(s, want) == 0) {
            return 1;
        }
        at += (int64_t)strlen(s) + 1;
    }
    return 0;
}

static size_t list_check_sorted_unique(const uint8_t *buf, int64_t len) {
    size_t count = 0;
    const char *prev = NULL;
    int64_t at = 0;
    while (at < len) {
        const char *s = (const char *)(buf + at);
        CHECK(s[0] != '\0');
        if (prev != NULL) {
            CHECK(strcmp(prev, s) < 0);
        }
        prev = s;
        at += (int64_t)strlen(s) + 1;
        count++;
    }
    CHECK(at == len);
    return count;
}

static void test_list_caps(void) {
    uint8_t *buf = NULL;
    CHECK(pion_ffmpeg_list(PION_FFMPEG_LIST_DEMUXERS, NULL) == PION_FFMPEG_E_BAD_ARG);
    CHECK(pion_ffmpeg_list(0, &buf) == PION_FFMPEG_E_BAD_ARG);
    CHECK(pion_ffmpeg_list(99, &buf) == PION_FFMPEG_E_BAD_ARG);

    // 1. Demuxers: every listed name resolves and passes input format checks; unlisted ones are refused.
    int64_t n = pion_ffmpeg_list(PION_FFMPEG_LIST_DEMUXERS, &buf);
    CHECK(n > 0 && buf != NULL);
    CHECK(list_check_sorted_unique(buf, n) > 10);
    CHECK(list_has(buf, n, "mp4"));
    CHECK(list_has(buf, n, "matroska"));
    CHECK(list_has(buf, n, "wav"));
    CHECK(!list_has(buf, n, "avisynth"));
    CHECK(!list_has(buf, n, "vapoursynth"));
    CHECK(!list_has(buf, n, "dvdvideo"));
    CHECK(!list_has(buf, n, "rtsp"));
    CHECK(!list_has(buf, n, "rtp"));
    CHECK(!list_has(buf, n, "sap"));
    CHECK(!list_has(buf, n, "sdp"));
    for (int64_t at = 0; at < n;) {
        const char *name = (const char *)(buf + at);
        CHECK(av_find_input_format(name) != NULL);
        int32_t rc = only_open("nowhere", name);
        CHECK(rc != PION_FFMPEG_E_INPUT_REFUSED && rc != PION_FFMPEG_E_INPUT_FORMAT);
        at += (int64_t)strlen(name) + 1;
    }
    void *it = NULL;
    for (const AVInputFormat *f; (f = av_demuxer_iterate(&it)) != NULL;) {
        if (f->name == NULL || f->name[0] == '\0') {
            continue;
        }
        const char *comma = strchr(f->name, ',');
        char first[64];
        size_t flen = comma != NULL ? (size_t)(comma - f->name) : strlen(f->name);
        if (flen >= sizeof(first)) {
            continue;
        }
        memcpy(first, f->name, flen);
        first[flen] = '\0';
        if (!list_has(buf, n, first)) {
            int32_t rc = only_open("nowhere", first);
            if (rc != PION_FFMPEG_E_INPUT_REFUSED) {
                // Only avisynth / pre-8.0 dash are kept out at reader_open rather than input_check_format.
                CHECK(strcmp(first, "avisynth") == 0 || strcmp(first, "dash") == 0);
            }
        }
    }
    pion_ffmpeg_free(buf);

    // 2. Muxers: every listed name resolves via av_guess_format; blocked ones (fifo, sap, whip) are absent.
    n = pion_ffmpeg_list(PION_FFMPEG_LIST_MUXERS, &buf);
    CHECK(n > 0 && buf != NULL);
    CHECK(list_check_sorted_unique(buf, n) > 10);
    CHECK(list_has(buf, n, "mp4"));
    CHECK(list_has(buf, n, "matroska"));
    CHECK(list_has(buf, n, "wav"));
    CHECK(list_has(buf, n, "null"));
    CHECK(!list_has(buf, n, "fifo"));
    CHECK(!list_has(buf, n, "sap"));
    CHECK(!list_has(buf, n, "whip"));
    for (int64_t at = 0; at < n;) {
        const char *name = (const char *)(buf + at);
        CHECK(av_guess_format(name, NULL, NULL) != NULL);
        at += (int64_t)strlen(name) + 1;
    }
    if (av_guess_format("fifo", NULL, NULL) != NULL) {
        char path[512];
        int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {0};
        cfg[PION_FFMPEG_WCFG_VIDEO] = 1;
        cfg[PION_FFMPEG_WCFG_WIDTH] = 64;
        cfg[PION_FFMPEG_WCFG_HEIGHT] = 64;
        cfg[PION_FFMPEG_WCFG_FPS_NUM] = 25;
        cfg[PION_FFMPEG_WCFG_FPS_DEN] = 1;
        cfg[PION_FFMPEG_WCFG_THREADS] = 1;
        int64_t ctrl = writer(at(path, "list_ctrl.mkv"), NAMES("matroska\0\0mpeg4\0\0"), cfg);
        CHECK(ctrl > 0);
        EQ(pion_ffmpeg_writer_close(ctrl), 0);
        remove(path);
        int64_t w = writer(at(path, "list_fifo.mp4"), NAMES("fifo\0\0mpeg4\0\0"), cfg);
        CHECK(w == PION_FFMPEG_E_BAD_ARG);
    }
    pion_ffmpeg_free(buf);

    // 3. Filters: every listed filter exists in FFmpeg; unlisted FFmpeg filters are refused by filter_open.
    n = pion_ffmpeg_list(PION_FFMPEG_LIST_FILTERS, &buf);
    CHECK(n > 0 && buf != NULL);
    CHECK(list_check_sorted_unique(buf, n) > 10);
    CHECK(list_has(buf, n, "scale"));
    CHECK(list_has(buf, n, "volume"));
    CHECK(!list_has(buf, n, "buffer"));
    CHECK(!list_has(buf, n, "buffersink"));
    for (int64_t at = 0; at < n;) {
        const char *name = (const char *)(buf + at);
        CHECK(avfilter_get_by_name(name) != NULL);
        at += (int64_t)strlen(name) + 1;
    }
    int checked_unlisted = 0;
    it = NULL;
    for (const AVFilter *f; (f = av_filter_iterate(&it)) != NULL;) {
        if (f->name == NULL || list_has(buf, n, f->name)) {
            continue;
        }
        int64_t fh = graph1(f->name);
        CHECK(fh == PION_FFMPEG_E_FILTER_REFUSED);
        checked_unlisted++;
    }
    CHECK(checked_unlisted > 0);
    pion_ffmpeg_free(buf);

    // 4. Pixel formats: every listed name resolves via av_get_pix_fmt and count matches av_pix_fmt_desc_next.
    n = pion_ffmpeg_list(PION_FFMPEG_LIST_PIXEL_FORMATS, &buf);
    CHECK(n > 0 && buf != NULL);
    size_t npix = list_check_sorted_unique(buf, n);
    CHECK(list_has(buf, n, "yuv420p"));
    CHECK(list_has(buf, n, "rgba"));
    size_t expected_pix = 0;
    for (const AVPixFmtDescriptor *d = NULL; (d = av_pix_fmt_desc_next(d)) != NULL;) {
        if (d->name != NULL && d->name[0] != '\0') {
            CHECK(list_has(buf, n, d->name));
            expected_pix++;
        }
    }
    CHECK(npix == expected_pix);
    for (int64_t at = 0; at < n;) {
        const char *name = (const char *)(buf + at);
        CHECK(av_get_pix_fmt(name) != AV_PIX_FMT_NONE);
        at += (int64_t)strlen(name) + 1;
    }
    pion_ffmpeg_free(buf);

    // 5. Sample formats: every listed name resolves via av_get_sample_fmt and count == AV_SAMPLE_FMT_NB.
    n = pion_ffmpeg_list(PION_FFMPEG_LIST_SAMPLE_FORMATS, &buf);
    CHECK(n > 0 && buf != NULL);
    CHECK(list_check_sorted_unique(buf, n) == (size_t)AV_SAMPLE_FMT_NB);
    CHECK(list_has(buf, n, "s16"));
    CHECK(list_has(buf, n, "flt"));
    CHECK(list_has(buf, n, "fltp"));
    for (int64_t at = 0; at < n;) {
        const char *name = (const char *)(buf + at);
        CHECK(av_get_sample_fmt(name) != AV_SAMPLE_FMT_NONE);
        at += (int64_t)strlen(name) + 1;
    }
    pion_ffmpeg_free(buf);

    // 6. Channel layouts: every listed name parses via av_channel_layout_from_string.
    n = pion_ffmpeg_list(PION_FFMPEG_LIST_CHANNEL_LAYOUTS, &buf);
    CHECK(n > 0 && buf != NULL);
    CHECK(list_check_sorted_unique(buf, n) >= 10);
    CHECK(list_has(buf, n, "mono"));
    CHECK(list_has(buf, n, "stereo"));
    CHECK(list_has(buf, n, "5.1"));
    for (int64_t at = 0; at < n;) {
        const char *name = (const char *)(buf + at);
        AVChannelLayout l = {0};
        CHECK(av_channel_layout_from_string(&l, name) == 0);
        av_channel_layout_uninit(&l);
        at += (int64_t)strlen(name) + 1;
    }
    pion_ffmpeg_free(buf);

    // 7. Hardware accelerators: every listed name resolves via av_hwdevice_find_type_by_name.
    n = pion_ffmpeg_list(PION_FFMPEG_LIST_HWACCELS, &buf);
    CHECK(n >= 0);
    size_t nhw = n > 0 ? list_check_sorted_unique(buf, n) : 0;
    size_t expected_hw = 0;
    for (enum AVHWDeviceType t = AV_HWDEVICE_TYPE_NONE;
         (t = av_hwdevice_iterate_types(t)) != AV_HWDEVICE_TYPE_NONE;) {
        const char *name = av_hwdevice_get_type_name(t);
        if (name != NULL && name[0] != '\0' && (!IS_OURS || t != AV_HWDEVICE_TYPE_CUDA || has_cuda())) {
            CHECK(n > 0 && list_has(buf, n, name));
            expected_hw++;
        }
    }
    CHECK(nhw == expected_hw);
    for (int64_t at = 0; at < n;) {
        const char *name = (const char *)(buf + at);
        CHECK(av_hwdevice_find_type_by_name(name) != AV_HWDEVICE_TYPE_NONE);
        at += (int64_t)strlen(name) + 1;
    }
    pion_ffmpeg_free(buf);

    // 8. Dispositions: every bit known to av_disposition_to_string, sorted and unique.
    n = pion_ffmpeg_list(PION_FFMPEG_LIST_DISPOSITIONS, &buf);
    CHECK(n > 0);
    size_t ndisp = list_check_sorted_unique(buf, n);
    size_t expected_disp = 0;
    for (int bit = 0; bit < 31; bit++) {
        const char *name = av_disposition_to_string(1 << bit);
        if (name != NULL && name[0] != '\0') {
            CHECK(list_has(buf, n, name));
            expected_disp++;
        }
    }
    CHECK(ndisp == expected_disp);
    CHECK(list_has(buf, n, "default"));
    CHECK(list_has(buf, n, "forced"));
    for (int64_t at = 0; at < n;) {
        const char *name = (const char *)(buf + at);
        CHECK(av_disposition_from_string(name) > 0);
        at += (int64_t)strlen(name) + 1;
    }
    pion_ffmpeg_free(buf);

    // 9. Named colours: matches av_get_known_color_name, sorted and unique.
    n = pion_ffmpeg_list(PION_FFMPEG_LIST_COLORS, &buf);
    CHECK(n > 0);
    size_t ncolors = list_check_sorted_unique(buf, n);
    size_t expected_colors = 0;
    for (int i = 0;; i++) {
        const char *name = av_get_known_color_name(i, NULL);
        if (name == NULL) {
            break;
        }
        CHECK(list_has(buf, n, name));
        expected_colors++;
    }
    CHECK(ncolors == expected_colors);
    CHECK(list_has(buf, n, "Black"));
    CHECK(list_has(buf, n, "White"));
    pion_ffmpeg_free(buf);

    // Out-of-range kind is still rejected.
    EQ(pion_ffmpeg_list(10, &buf), PION_FFMPEG_E_BAD_ARG);
    CHECK(buf == NULL);
}

#endif
