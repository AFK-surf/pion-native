// Tests of `pion_ffmpeg_tag.h`: stream codec tags (-tag / -vtag / -atag / -stag) on Writer, Remuxer, and
// Transcoder (encode + copy), plus reading back codec_tag on Reader and Inspector. Included once in pion_ffmpeg_test.c.

#ifndef PION_FFMPEG_TAG_TEST_H
#define PION_FFMPEG_TAG_TEST_H

static void read_codec_tag(const char *path, int32_t stream, char *out, size_t cap) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {0};
    int64_t h = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    CHECK(h > 0);
    uint8_t *raw = NULL;
    int64_t n = pion_ffmpeg_reader_codec_tag(h, stream, &raw);
    CHECK(n >= 0);
    if (n == 0 || raw == NULL) {
        out[0] = '\0';
    } else {
        size_t copy = (size_t)n < cap - 1 ? (size_t)n : cap - 1;
        memcpy(out, raw, copy);
        out[copy] = '\0';
        pion_ffmpeg_free(raw);
    }
    EQ(pion_ffmpeg_reader_close(h), 0);
}

static void write_video_with_tag(const char *path, const char *names, int64_t nlen, const char *spec, const char *tag) {
    void *x = pion_ffmpeg_extras_new();
    CHECK(x != NULL);
    if (tag != NULL) {
        EQ(pion_ffmpeg_extras_tag(x, spec, (int64_t)strlen(spec), tag, (int64_t)strlen(tag)), 0);
    }
    int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 0, 1, 0, 0, 0};
    static const int64_t cells[PION_FFMPEG_MCFG_CELLS];
    static uint8_t rgba[W * H * 4];
    int64_t w = pion_ffmpeg_writer_open_with(x, path, (int64_t)strlen(path), NULL, 0, 0, 0, names, nlen, cfg, NULL, 0, cells, NULL, 0);
    CHECK(w > 0);
    for (int i = 0; i < 4; i++) {
        paint(rgba, i);
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
}

static void test_codec_tags(void) {
    char p1[512], p2[512], p3[512], p4[512], p_bad[512], got[64];
    at(p1, "tag_writer_xvid.avi");
    at(p2, "tag_writer_hex.avi");
    at(p3, "tag_remux_divx.avi");
    at(p4, "tag_writer_mp4.mp4");
    at(p_bad, "tag_refused.mp4");

    // 1) Writer: FourCC string ("XVID") and numeric hex ("0x58564944" = "DIVX" little-endian).
    write_video_with_tag(p1, NAMES("avi\0\0mpeg4\0\0"), "v", "XVID");
    read_codec_tag(p1, 0, got, sizeof(got));
    EQ(strcmp(got, "XVID"), 0);

    // "DIVX" in little-endian: 'D'=0x44, 'I'=0x49, 'V'=0x56, 'X'=0x58 -> 0x58564944
    write_video_with_tag(p2, NAMES("avi\0\0mpeg4\0\0"), "v:0", "0x58564944");
    read_codec_tag(p2, 0, got, sizeof(got));
    EQ(strcmp(got, "DIVX"), 0);

    // 2) Inspector reads the same codec_tag as Reader.
    int64_t ins = pion_ffmpeg_inspect_open(p1, (int64_t)strlen(p1), NULL, 0, 0, -1, 0, PION_FFMPEG_UNKNOWN, 1);
    CHECK(ins > 0);
    uint8_t *ins_raw = NULL;
    int64_t ins_n = pion_ffmpeg_inspect_codec_tag(ins, 0, &ins_raw);
    CHECK(ins_n > 0 && ins_raw != NULL);
    EQ(strcmp((const char *)ins_raw, "XVID"), 0);
    pion_ffmpeg_free(ins_raw);
    EQ(pion_ffmpeg_inspect_close(ins), 0);

    // 3) Remuxer: copy XVID AVI -> DIVX AVI (last matching rule wins: v=XVID overridden by v:0=DIVX).
    int64_t rm = remuxer(p3, PION_FFMPEG_COPY_ALL);
    CHECK(rm > 0);
    int64_t actual = 0;
    EQ(add(rm, p1, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    void *rx = pion_ffmpeg_extras_new();
    CHECK(rx != NULL);
    EQ(pion_ffmpeg_extras_tag(rx, "v", 1, "XVID", 4), 0);
    EQ(pion_ffmpeg_extras_tag(rx, "v:0", 3, "DIVX", 4), 0);
    EQ(pion_ffmpeg_remux_extras(rm, rx), 0);
    EQ(run(rm), 0);
    EQ(pion_ffmpeg_remux_close(rm), 0);
    read_codec_tag(p3, 0, got, sizeof(got));
    EQ(strcmp(got, "DIVX"), 0);

    // 4) Validation errors on pion_ffmpeg_extras_tag.
    void *ex = pion_ffmpeg_extras_new();
    CHECK(ex != NULL);
    EQ(pion_ffmpeg_extras_tag(ex, "v", 1, "", 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_extras_tag(ex, "v", 1, "ABCDE", 5), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_extras_tag(ex, "v", 1, "5000000000", 10), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_extras_tag(ex, "z:0", 3, "XVID", 4), PION_FFMPEG_E_BAD_ARG);
    pion_ffmpeg_extras_free(ex);

    // 5) Container-incompatible tag and unmatched stream spec refused BEFORE creating/truncating output file.
    {
        int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 0, 1, 0, 0, 0};
        static const int64_t cells[PION_FFMPEG_MCFG_CELLS];
        put_old(p_bad);
        void *bx = pion_ffmpeg_extras_new();
        CHECK(bx != NULL);
        EQ(pion_ffmpeg_extras_tag(bx, "v", 1, "BOGU", 4), 0);
        EQ(pion_ffmpeg_writer_open_with(bx, p_bad, (int64_t)strlen(p_bad), NULL, 0, 0, 0, NAMES("mp4\0\0mpeg4\0\0"), cfg, NULL, 0, cells, NULL, 0),
           PION_FFMPEG_E_CONTAINER);
        EQ(bytes_of_file(p_bad), 3);

        void *sx = pion_ffmpeg_extras_new();
        CHECK(sx != NULL);
        EQ(pion_ffmpeg_extras_tag(sx, "s:0", 3, "tx3g", 4), 0);
        EQ(pion_ffmpeg_writer_open_with(sx, p_bad, (int64_t)strlen(p_bad), NULL, 0, 0, 0, NAMES("mp4\0\0mpeg4\0\0"), cfg, NULL, 0, cells, NULL, 0),
           PION_FFMPEG_E_NO_STREAM);
        EQ(bytes_of_file(p_bad), 3);
        unlink(p_bad);
    }

    // 6) Writer MP4 with explicit "mp4v".
    write_video_with_tag(p4, NAMES("mp4\0\0mpeg4\0\0"), "v", "mp4v");
    read_codec_tag(p4, 0, got, sizeof(got));
    EQ(strcmp(got, "mp4v"), 0);

    unlink(p1);
    unlink(p2);
    unlink(p3);
    unlink(p4);
    printf("ok codec tags\n");
}

#endif
