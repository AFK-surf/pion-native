// Sound in pieces that begin in the middle of a frame. Part of pion_ffmpeg_test.c, behind pion_ffmpeg_ahead_test.h.

static int rest_film(char path[512], int ac3) {
    const char *name = ac3 ? "piece.vob" : "piece.mpg";
    if (!can_lay(name, "mpeg2video", ac3 ? "ac3" : "mp2")) {
        return 0;
    }
    if (ac3) {
        make_frames(at(path, name), NAMES("\0\0mpeg2video\0\0g=12\0ac3\0"), 1000000, AHEAD_FRAMES);
    } else {
        make_frames(at(path, name), NAMES("\0\0mpeg2video\0\0g=12\0mp2\0"), 1000000, AHEAD_FRAMES);
    }
    return 1;
}

#if !WITH_TSAN
// What comes behind a jump is the sound heard there when the film plays from its beginning. The first frame lacks what
// the decoder would have kept of the last one. Compare from the third on, allowing for rounding by the decoder.
static void rest_plays(const char *path) {
    static int16_t pcm[8 * RATE * 2];
    int64_t r = reader(path, 1, 1), n, info[16], bytes = 0;
    uint8_t *out = NULL;
    CHECK(r > 0);
    while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
        if (info[0] == PION_FFMPEG_KIND_AUDIO) {
            CHECK(bytes + n <= (int64_t)sizeof(pcm));
            memcpy((uint8_t *)pcm + bytes, out, (size_t)n);
            bytes += n;
        }
        pion_ffmpeg_free(out);
    }
    EQ(n, 0);
    CHECK(bytes >= 7 * RATE * 4);
    EQ(pion_ffmpeg_reader_close(r), 0);
    for (int pictures = 0; pictures < 2; pictures++) {
        r = reader(path, pictures, 1);
        CHECK(r > 0);
        static const int64_t jump[] = {3000000, 5400000, 1000000, 4010000, 0};
        for (size_t k = 0; k < sizeof(jump) / sizeof(jump[0]); k++) {
            EQ(pion_ffmpeg_reader_seek(r, jump[k]), 0);
            int sound = 0;
            while (sound < 5) {
                n = pion_ffmpeg_reader_next(r, &out, info);
                CHECK(n > 0);
                if (info[0] == PION_FFMPEG_KIND_AUDIO) {
                    if (sound == 0) {
                        CHECK(info[1] <= jump[k] && info[1] + info[2] > jump[k]);
                    } else if (sound >= 2) {
                        int64_t at = av_rescale(info[1], RATE, 1000000), difference = 0, level = 0;
                        CHECK(at >= 0 && at * 4 + n <= bytes);
                        for (int i = 0; i < n / 2; i++) {
                            level += abs(pcm[2 * at + i]);
                            difference += abs(((int16_t *)out)[i] - pcm[2 * at + i]);
                        }
                        CHECK(8 * difference < level); // AC-3 adds noise that depends on how much has been decoded before
                    }
                    sound++;
                }
                pion_ffmpeg_free(out);
            }
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
}

// The frame reader, which has its own decoders. It used to end at the first packet of sound.
static int rest_frames(const char *path, int64_t from) {
    int64_t h = pion_ffmpeg_inspect_open(path, (int64_t)strlen(path), NULL, 0, 1, -1, from, PION_FFMPEG_UNKNOWN, 1);
    CHECK(h > 0);
    int64_t info[11];
    char names[5 * PION_FFMPEG_NAME_CAP];
    int sounds = 0, pictures = 0, rc;
    while ((rc = pion_ffmpeg_inspect_next_frame(h, info, names)) == 1) {
        sounds += info[1] == PION_FFMPEG_KIND_AUDIO;
        pictures += info[1] == PION_FFMPEG_KIND_VIDEO;
    }
    EQ(pion_ffmpeg_inspect_close(h), 0);
    return rc < 0 ? rc : FFMIN(sounds, pictures);
}

typedef struct {
    int64_t feed, len, cut, tail;
    const uint8_t *data;
    int fail, opened; // fail: 0 pause at `cut`, 1 call `feed_fail` at `cut`
} vob_feed_t;

static void *vob_feed_serve(void *arg) {
    vob_feed_t *v = arg;
    int64_t range[2];
    int rc = 0;
    while ((rc = pion_ffmpeg_feed_next(v->feed, range)) == 1) {
        int64_t from = range[0], end = range[0] + range[1];
        if (from >= v->cut && from < v->tail) {
            if (!__atomic_load_n(&v->opened, __ATOMIC_ACQUIRE)) {
                sleep_ms(1);
                continue;
            }
            if (v->fail) {
                EQ(pion_ffmpeg_feed_fail(v->feed), 0);
            }
            return NULL;
        }
        int64_t cap = from < v->cut ? v->cut : v->len;
        if (end > cap) {
            end = cap;
        }
        for (int64_t at = from; at < end;) {
            int64_t n = end - at > 65536 ? 65536 : end - at;
            rc = pion_ffmpeg_feed_give(v->feed, at, v->data + at, n);
            if (rc != 1) {
                break;
            }
            at += n;
        }
    }
    return NULL;
}

static void test_rest_of_frame(void) {
    char path[512];
    for (int ac3 = 0; ac3 < 2; ac3++) {
        if (!rest_film(path, ac3)) {
            continue;
        }
        rest_plays(path);
        CHECK(rest_frames(path, 3000000) >= 90);
        // A recording can begin between two packs.
        int64_t len = 0, skip = 40 * 2048 + 77;
        uint8_t *all = slurp(path, &len);
        FILE *f = fopen(path, "wb");
        CHECK(f != NULL && len > skip);
        CHECK(fwrite(all + skip, 1, (size_t)(len - skip), f) == (size_t)(len - skip) && fclose(f) == 0);
        free(all);
        CHECK(rest_frames(path, PION_FFMPEG_UNKNOWN) >= 45);
        int64_t r = reader(path, 1, 1);
        CHECK(r > 0);
        heard_t heard = all_sound(r);
        CHECK(heard.shown >= 45 && heard.bytes > 2 * RATE * 4);
        EQ(pion_ffmpeg_reader_close(r), 0);
        EQ(remove(path), 0);
    }
    if (can_lay("piece.mpg", "mpeg2video", "mp2")) {
        // A seek into a pack can give the decoder the end of one MP2 frame and only
        // the beginning of the next. The packet can be larger than a whole frame.
        make_frames(at(path, "piece.mpg"), NAMES("\0\0mpeg2video\0\0g=12\0mp2\0b=384000\n"), 1000000, AHEAD_FRAMES);
        const int64_t to = 1947617;
        int64_t r = reader(path, 0, 1), info[16];
        CHECK(r > 0);
        EQ(pion_ffmpeg_reader_seek(r, to), 0);
        uint8_t *out = NULL;
        CHECK(pion_ffmpeg_reader_next(r, &out, info) > 0);
        EQ(info[0], PION_FFMPEG_KIND_AUDIO);
        CHECK(info[1] <= to && info[1] + info[2] > to);
        pion_ffmpeg_free(out);
        EQ(pion_ffmpeg_reader_close(r), 0);
        EQ(remove(path), 0);
    }
    if (can_lay("piece.vob", "mpeg2video", "ac3")) {
        // At this rate nine frames fit in a pack. The first sound after the jump used to be a frame
        // late until the next pack, giving two at 5.760 s. At 48 kHz a frame is exactly 32 ms.
        make_frames(at(path, "piece.vob"), NAMES("\0\0mpeg2video\0\0g=12\0ac3\0b=56000\n"), 1000000, AHEAD_FRAMES);
        int64_t r = reader(path, 1, 1), info[16];
        CHECK(r > 0);
        EQ(pion_ffmpeg_reader_seek(r, 5719000), 0);
        for (int j = 0; j < 6; j++) {
            uint8_t *out = NULL;
            EQ(pion_ffmpeg_reader_next_sound(r, 32 << 20, 0, &out, info), 1536 * 4);
            EQ(info[1], 5696000 + j * 32000);
            pion_ffmpeg_free(out);
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
        EQ(remove(path), 0);
    }
    if (can_lay("piece.vob", "mpeg2video", "ac3")) {
        // Unmodified VOB: FrameReader end_us inside the first PES pack must use the shifted timestamp,
        // and a tail piece split into >=2 rejected packets by a false 0x0b77 sync word must accumulate
        // the shift across all rejected pieces in that PES pack.
        make_frames(at(path, "piece2.vob"), NAMES("\0\0mpeg2video\0\0g=1\0ac3\0b=48000\n"), 1000000, 8 * FPS);
        int64_t patch_pos = -1, found_seek = -1, last_pes_us = -1;
        uint8_t tail_head[16] = {0};
        for (int64_t try_us = 1000000; try_us <= 6000000 && patch_pos < 0; try_us += 120000) {
            int64_t ph = pion_ffmpeg_inspect_open(path, (int64_t)strlen(path), NULL, 0, 0, -1, try_us, PION_FFMPEG_UNKNOWN, 0);
            CHECK(ph > 0);
            int64_t pinfo[8], pes_pos = -1, shift_us = 0, last_us = -1;
            uint8_t head[16] = {0};
            int in_pes = 0, prc;
            uint8_t *pdata = NULL, *pside = NULL;
            int64_t pside_n = 0;
            while ((prc = pion_ffmpeg_inspect_next_packet_data(ph, pinfo, &pdata, &pside, &pside_n)) == 1) {
                if (pinfo[1] == PION_FFMPEG_KIND_AUDIO) {
                    if (pes_pos < 0) {
                        if (pinfo[6] >= 0 && pinfo[5] >= 60 && pinfo[5] <= 160 && pinfo[4] > 0 &&
                            pinfo[2] != PION_FFMPEG_UNKNOWN && pdata != NULL) {
                            pes_pos = pinfo[6];
                            shift_us = pinfo[4];
                            memcpy(head, pdata, sizeof(head));
                            in_pes = 1;
                        } else {
                            pion_ffmpeg_free(pdata);
                            pion_ffmpeg_free(pside);
                            break;
                        }
                    } else if (pinfo[6] == PION_FFMPEG_UNKNOWN && pinfo[2] != PION_FFMPEG_UNKNOWN) {
                        last_us = pinfo[2] - shift_us;
                        in_pes++;
                    } else {
                        pion_ffmpeg_free(pdata);
                        pion_ffmpeg_free(pside);
                        break;
                    }
                }
                pion_ffmpeg_free(pdata);
                pion_ffmpeg_free(pside);
            }
            CHECK(prc >= 0);
            EQ(pion_ffmpeg_inspect_close(ph), 0);
            if (pes_pos >= 0 && in_pes >= 4 && last_us > try_us + 32000) {
                patch_pos = pes_pos;
                found_seek = try_us;
                last_pes_us = last_us;
                memcpy(tail_head, head, sizeof(tail_head));
            }
        }
        CHECK(patch_pos >= 0 && found_seek > 0 && last_pes_us > found_seek);
        int64_t win_end = last_pes_us + 16000;
        int64_t h = pion_ffmpeg_inspect_open(path, (int64_t)strlen(path), NULL, 0, 1, -1, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 1);
        CHECK(h > 0);
        int64_t info[11], lin[32] = {0}, win[32] = {0};
        char names[5 * PION_FFMPEG_NAME_CAP];
        int nl = 0, nw = 0, rc;
        while ((rc = pion_ffmpeg_inspect_next_frame(h, info, names)) == 1) {
            if (info[1] == PION_FFMPEG_KIND_AUDIO && info[3] >= found_seek && info[3] < win_end && nl < 32) {
                lin[nl++] = info[3];
            }
        }
        EQ(rc, 0);
        EQ(pion_ffmpeg_inspect_close(h), 0);
        CHECK(nl >= 2);
        h = pion_ffmpeg_inspect_open(path, (int64_t)strlen(path), NULL, 0, 1, -1, found_seek, win_end, 1);
        CHECK(h > 0);
        while ((rc = pion_ffmpeg_inspect_next_frame(h, info, names)) == 1) {
            if (info[1] == PION_FFMPEG_KIND_AUDIO && nw < 32) {
                win[nw++] = info[3];
            }
        }
        EQ(rc, 0);
        EQ(pion_ffmpeg_inspect_close(h), 0);
        EQ(nw, nl);
        for (int i = 0; i < nl; i++) {
            EQ(win[i], lin[i]);
        }
        // Locate the AC-3 tail payload behind the PES header and patch a 7-byte false E-AC-3 header at payload + 10.
        FILE *f = fopen(path, "r+b");
        uint8_t window[128] = {0};
        CHECK(f != NULL && fseek(f, (long)patch_pos, SEEK_SET) == 0 && fread(window, 1, sizeof(window), f) == sizeof(window));
        int payload_off = -1;
        for (int off = 0; off + (int)sizeof(tail_head) <= (int)sizeof(window); off++) {
            if (memcmp(window + off, tail_head, sizeof(tail_head)) == 0) {
                payload_off = off;
                break;
            }
        }
        CHECK(payload_off >= 0);
        static const uint8_t fake_eac3[7] = {0x0b, 0x77, 0x00, 0x08, 0x34, 0x80, 0x00};
        CHECK(fseek(f, (long)(patch_pos + payload_off + 10), SEEK_SET) == 0 && fwrite(fake_eac3, 1, 7, f) == 7 && fclose(f) == 0);
        // Confirm the patched tail splits into >=2 sub-frame packets in the same PES pack on seek.
        {
            int64_t ph = pion_ffmpeg_inspect_open(path, (int64_t)strlen(path), NULL, 0, 0, -1, found_seek, PION_FFMPEG_UNKNOWN, 0);
            CHECK(ph > 0);
            int64_t pinfo[8];
            int seen = 0, prc;
            while (seen < 2 && (prc = pion_ffmpeg_inspect_next_packet(ph, pinfo)) == 1) {
                if (pinfo[1] == PION_FFMPEG_KIND_AUDIO) {
                    if (seen == 0) {
                        EQ(pinfo[6], patch_pos);
                        CHECK(pinfo[5] > 0 && pinfo[5] < 192);
                    } else {
                        EQ(pinfo[6], PION_FFMPEG_UNKNOWN);
                        CHECK(pinfo[5] > 0 && pinfo[5] < 192);
                    }
                    seen++;
                }
            }
            EQ(seen, 2);
            EQ(pion_ffmpeg_inspect_close(ph), 0);
        }
        int64_t r = reader(path, 1, 1), rinfo[16];
        CHECK(r > 0);
        EQ(pion_ffmpeg_reader_seek(r, found_seek), 0);
        int64_t prev = PION_FFMPEG_UNKNOWN;
        for (int j = 0; j < 14;) {
            uint8_t *out = NULL;
            int64_t n = pion_ffmpeg_reader_next(r, &out, rinfo);
            CHECK(n > 0);
            if (rinfo[0] == PION_FFMPEG_KIND_AUDIO) {
                if (prev != PION_FFMPEG_UNKNOWN) {
                    EQ(rinfo[1] - prev, 32000);
                }
                prev = rinfo[1];
                j++;
            }
            pion_ffmpeg_free(out);
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
        h = pion_ffmpeg_inspect_open(path, (int64_t)strlen(path), NULL, 0, 1, -1, found_seek, last_pes_us + 400000, 1);
        CHECK(h > 0);
        prev = PION_FFMPEG_UNKNOWN;
        int got_f = 0;
        while ((rc = pion_ffmpeg_inspect_next_frame(h, info, names)) == 1) {
            if (info[1] == PION_FFMPEG_KIND_AUDIO) {
                if (prev != PION_FFMPEG_UNKNOWN) {
                    EQ(info[3] - prev, 32000);
                }
                prev = info[3];
                got_f++;
            }
        }
        EQ(rc, 0);
        CHECK(got_f >= 10);
        EQ(pion_ffmpeg_inspect_close(h), 0);
        EQ(remove(path), 0);
    }
    // In a VOB (MPEG-PS), when the 7-byte header of an AC-3 frame is split across two PES packs
    // (1-6 bytes at the end of the previous pack), raw `av_read_frame` stamps that frame with the
    // next pack's pos and PTS (same as the following frame, 32 ms late). `read_on` (`fix_vob_ac3`)
    // steps it back by one frame duration for Reader, FrameReader, and PacketReader alike.
    if (avcodec_find_encoder(AV_CODEC_ID_AC3) != NULL && av_guess_format("vob", NULL, NULL) != NULL &&
        av_guess_format("dvd", NULL, NULL) != NULL) {
        for (int with_video = 0; with_video < 2; with_video++) {
            char vob[512];
            at(vob, with_video ? "split_hdr_v.vob" : "split_hdr_a.vob");
            if (!with_video) {
                int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {
                    [6] = 1, [9] = 1, [PION_FFMPEG_WCFG_CELLS] = RATE, 2, 384000};
                int64_t w = writer(vob, NAMES("vob\0\0\0\0\0ac3\0"), cfg);
                CHECK(w > 0);
                int16_t pcm[1536 * 2];
                for (int i = 0; i < 125; i++) {
                    sound(pcm, i * 1536, 1536);
                    EQ(pion_ffmpeg_writer_audio(w, 0, (uint8_t *)pcm, 1536 * 4), 0);
                }
                EQ(pion_ffmpeg_writer_finish(w), 0);
                EQ(pion_ffmpeg_writer_close(w), 0);
            } else {
                int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {
                    [0] = 1, [1] = W, [2] = H, [3] = FPS, [4] = 1, [5] = 400000, [6] = 1, [9] = 1,
                    [PION_FFMPEG_WCFG_CELLS] = RATE, 2, 384000};
                int64_t w = writer(vob, NAMES("dvd\0\0mpeg2video\0\0g=12\0ac3\0"), cfg);
                CHECK(w > 0);
                uint8_t rgba[W * H * 4];
                int16_t pcm[1920 * 2];
                for (int i = 0; i < 9 * FPS; i++) {
                    memset(rgba, (i * 11) & 255, sizeof(rgba));
                    EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), PION_FFMPEG_UNKNOWN), 1);
                    sound(pcm, i * 1920, 1920);
                    EQ(pion_ffmpeg_writer_audio(w, 0, (uint8_t *)pcm, 1920 * 4), 0);
                }
                EQ(pion_ffmpeg_writer_finish(w), 0);
                EQ(pion_ffmpeg_writer_close(w), 0);
            }
            // Confirm raw av_read_frame hits a split-7-byte-header AC-3 frame and note its true time.
            int64_t split_us = PION_FFMPEG_UNKNOWN;
            {
                AVFormatContext *f = NULL;
                AVPacket *p = av_packet_alloc();
                CHECK(p != NULL && avformat_open_input(&f, vob, NULL, NULL) >= 0 && avformat_find_stream_info(f, NULL) >= 0);
                int aidx = av_find_best_stream(f, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
                CHECK(aidx >= 0);
                int64_t start = f->start_time != AV_NOPTS_VALUE ? f->start_time : 0;
                int64_t prev_pos = -2, prev_pts = AV_NOPTS_VALUE;
                while (av_read_frame(f, p) >= 0) {
                    if (p->stream_index == aidx) {
                        if (prev_pos >= 0 && p->pos == prev_pos && p->pts != AV_NOPTS_VALUE && p->pts == prev_pts) {
                            int64_t dur = p->duration > 0 ? p->duration : 2880;
                            split_us = av_rescale_q(p->pts - dur, f->streams[aidx]->time_base, (AVRational){1, 1000000}) - start;
                            av_packet_unref(p);
                            break;
                        }
                        prev_pos = p->pos;
                        prev_pts = p->pts;
                    }
                    av_packet_unref(p);
                }
                av_packet_free(&p);
                avformat_close_input(&f);
            }
            CHECK(split_us != PION_FFMPEG_UNKNOWN && split_us >= 300000);
            // Reader: linear timestamps monotonic (32 ms steps) + seek around split_us hits exact frame.
            int64_t r = reader(vob, with_video, 1), rinfo[16];
            CHECK(r > 0);
            int64_t prev = PION_FFMPEG_UNKNOWN;
            int64_t first_v[4] = {0}, first_a[4] = {0};
            int frames = 0, nv = 0, na = 0;
            for (;;) {
                uint8_t *out = NULL;
                int64_t n = pion_ffmpeg_reader_next(r, &out, rinfo);
                CHECK(n >= 0);
                if (n == 0) {
                    break;
                }
                if (rinfo[0] == PION_FFMPEG_KIND_VIDEO && nv < 4) {
                    first_v[nv++] = rinfo[1];
                } else if (rinfo[0] == PION_FFMPEG_KIND_AUDIO) {
                    if (na < 4) {
                        first_a[na++] = rinfo[1];
                    }
                    if (prev != PION_FFMPEG_UNKNOWN) {
                        EQ(rinfo[1] - prev, 32000);
                    }
                    prev = rinfo[1];
                    frames++;
                }
                pion_ffmpeg_free(out);
            }
            CHECK(frames >= 120);
            const int64_t offs[] = {0, 8000, 24000, 32000};
            for (size_t k = 0; k < sizeof(offs) / sizeof(offs[0]); k++) {
                int64_t t = split_us + offs[k];
                int64_t want = offs[k] < 32000 ? split_us : split_us + 32000;
                EQ(pion_ffmpeg_reader_seek(r, t), 0);
                int64_t got = PION_FFMPEG_UNKNOWN;
                for (;;) {
                    uint8_t *out = NULL;
                    int64_t n = pion_ffmpeg_reader_next(r, &out, rinfo);
                    CHECK(n > 0);
                    if (rinfo[0] == PION_FFMPEG_KIND_AUDIO && rinfo[1] + rinfo[2] > t) {
                        got = rinfo[1];
                        pion_ffmpeg_free(out);
                        break;
                    }
                    pion_ffmpeg_free(out);
                }
                EQ(got, want);
            }
            if (with_video) {
                CHECK(nv == 4 && na == 4);
                EQ(pion_ffmpeg_reader_seek_keyframe(r, 0), 1);
                int got_v = 0, got_a = 0;
                while (got_v < 4 || got_a < 4) {
                    uint8_t *out = NULL;
                    int64_t n = pion_ffmpeg_reader_next(r, &out, rinfo);
                    CHECK(n > 0);
                    if (rinfo[0] == PION_FFMPEG_KIND_VIDEO && got_v < 4) {
                        EQ(rinfo[1], first_v[got_v++]);
                    } else if (rinfo[0] == PION_FFMPEG_KIND_AUDIO && got_a < 4) {
                        EQ(rinfo[1], first_a[got_a++]);
                    }
                    pion_ffmpeg_free(out);
                }
            }
            EQ(pion_ffmpeg_reader_close(r), 0);
            // FrameReader: linear timestamps monotonic + range ending mid-frame keeps the split frame.
            int32_t rc;
            int64_t info[11];
            char names[5 * PION_FFMPEG_NAME_CAP];
            int64_t fh = pion_ffmpeg_inspect_open(vob, (int64_t)strlen(vob), NULL, 0, 1, -1,
                                                  PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 1);
            CHECK(fh > 0);
            prev = PION_FFMPEG_UNKNOWN;
            while ((rc = pion_ffmpeg_inspect_next_frame(fh, info, names)) == 1) {
                if (info[1] == PION_FFMPEG_KIND_AUDIO) {
                    if (prev != PION_FFMPEG_UNKNOWN) {
                        EQ(info[3] - prev, 32000);
                    }
                    prev = info[3];
                }
            }
            EQ(rc, 0);
            EQ(pion_ffmpeg_inspect_close(fh), 0);
            fh = pion_ffmpeg_inspect_open(vob, (int64_t)strlen(vob), NULL, 0, 1, -1,
                                          split_us - 200000, split_us + 16000, 1);
            CHECK(fh > 0);
            int64_t last_end = -1;
            while ((rc = pion_ffmpeg_inspect_next_frame(fh, info, names)) == 1) {
                if (info[1] == PION_FFMPEG_KIND_AUDIO) {
                    last_end = info[3] + info[4];
                }
            }
            EQ(rc, 0);
            CHECK(last_end >= split_us + 16000);
            EQ(pion_ffmpeg_inspect_close(fh), 0);
            // PacketReader: audio packet timestamps also strictly step by 32 ms with no duplicate PTS.
            int64_t ph = pion_ffmpeg_inspect_open(vob, (int64_t)strlen(vob), NULL, 0, 0, -1,
                                                  PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 1);
            CHECK(ph > 0);
            int64_t pinfo[8];
            prev = PION_FFMPEG_UNKNOWN;
            while ((rc = pion_ffmpeg_inspect_next_packet(ph, pinfo)) == 1) {
                if (pinfo[1] == PION_FFMPEG_KIND_AUDIO) {
                    if (prev != PION_FFMPEG_UNKNOWN) {
                        EQ(pinfo[2] - prev, 32000);
                    }
                    prev = pinfo[2];
                }
            }
            EQ(rc, 0);
            EQ(pion_ffmpeg_inspect_close(ph), 0);
            EQ(remove(vob), 0);
        }
        // VOB + AC-3 with B-frames where audio comes before the first keyframe and several video packets
        // sit between the first two AC-3 packets: `fix_vob_ac3` peeks those video packets into `seen` before
        // `find_key` puts the keyframe and its audio back. `seek_keyframe(0)` must keep exact frame order.
        {
            char vob50[512];
            at(vob50, "vob50_key.vob");
            int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {
                [0] = 1, [1] = 160, [2] = 120, [3] = 50, [4] = 1, [5] = 1500000, [6] = 1, [9] = 1,
                [PION_FFMPEG_WCFG_CELLS] = RATE, 2, 384000};
            int64_t w = writer(vob50, NAMES("vob\0\0mpeg2video\0\0g=12\nbf=2\0ac3\0"), cfg);
            CHECK(w > 0);
            uint8_t *rgba = malloc(160 * 120 * 4);
            CHECK(rgba != NULL);
            int16_t pcm[960 * 2];
            for (int i = 0; i < 60; i++) {
                sound(pcm, i * 960, 960);
                EQ(pion_ffmpeg_writer_audio(w, 0, (uint8_t *)pcm, 960 * 4), 0);
                for (int y = 0; y < 120; y++) {
                    for (int x = 0; x < 160; x++) {
                        uint8_t *p = rgba + (y * 160 + x) * 4;
                        p[0] = (uint8_t)((x * 3 + i * 17) & 255);
                        p[1] = (uint8_t)((y * 5 + i * 29) & 255);
                        p[2] = (uint8_t)(((x ^ y) * 7 + i * 43) & 255);
                        p[3] = 255;
                    }
                }
                EQ(pion_ffmpeg_writer_video(w, rgba, 160 * 120 * 4, PION_FFMPEG_UNKNOWN), 1);
            }
            free(rgba);
            EQ(pion_ffmpeg_writer_finish(w), 0);
            EQ(pion_ffmpeg_writer_close(w), 0);
            int64_t r = reader(vob50, 1, 1), rinfo[16];
            CHECK(r > 0);
            int64_t want_v[6] = {0}, want_a[6] = {0};
            int nv = 0, na = 0;
            while (nv < 6 || na < 6) {
                uint8_t *out = NULL;
                int64_t n = pion_ffmpeg_reader_next(r, &out, rinfo);
                CHECK(n > 0);
                if (rinfo[0] == PION_FFMPEG_KIND_VIDEO && nv < 6) {
                    want_v[nv++] = rinfo[1];
                } else if (rinfo[0] == PION_FFMPEG_KIND_AUDIO && na < 6) {
                    want_a[na++] = rinfo[1];
                }
                pion_ffmpeg_free(out);
            }
            EQ(pion_ffmpeg_reader_seek_keyframe(r, 0), 1);
            int got_v = 0, got_a = 0;
            while (got_v < 6 || got_a < 6) {
                uint8_t *out = NULL;
                int64_t n = pion_ffmpeg_reader_next(r, &out, rinfo);
                CHECK(n > 0);
                if (rinfo[0] == PION_FFMPEG_KIND_VIDEO && got_v < 6) {
                    EQ(rinfo[1], want_v[got_v++]);
                } else if (rinfo[0] == PION_FFMPEG_KIND_AUDIO && got_a < 6) {
                    EQ(rinfo[1], want_a[got_a++]);
                }
                pion_ffmpeg_free(out);
            }
            EQ(pion_ffmpeg_reader_close(r), 0);
            EQ(remove(vob50), 0);
        }
    }
}

// 640 kbps AC-3 VOB (2560 B/frame > 2048 B PES pack, so every frame triggers `fix_vob_ac3` peek)
// on a feed: (a) `reader_next_sound(..., wait=0)` must return LATER (`info[0] == -1`) without
// blocking until `timeout_ms`; (b) `feed_fail` must not drop already-decoded frames before
// reporting `E_FEED_FAILED`.
static void test_rest_of_frame_feed(void) {
    if (avcodec_find_encoder_by_name("ac3") == NULL || av_guess_format("vob", NULL, NULL) == NULL) {
        return;
    }
    char vob640[512];
    at(vob640, "vob640_feed.vob");
    int64_t wcfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {
        [6] = 1, [9] = 1, [PION_FFMPEG_WCFG_CELLS] = RATE, 2, 640000};
    int64_t w = writer(vob640, NAMES("vob\0\0\0\0\0ac3\0"), wcfg);
    CHECK(w > 0);
    int16_t pcm[1536 * 2];
    for (int i = 0; i < 480; i++) {
        sound(pcm, i * 1536, 1536);
        EQ(pion_ffmpeg_writer_audio(w, 0, (uint8_t *)pcm, 1536 * 4), 0);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    int64_t flen = 0;
    uint8_t *buf = slurp(vob640, &flen);
    CHECK(buf != NULL && flen > 1100000);
    int64_t cut = 65536 * 7;
    int64_t tail = flen - 327680;
    CHECK(tail > cut + 200000);
    int64_t rcfg[PION_FFMPEG_RCFG_CELLS] = {[1] = 1, [4] = RATE, [5] = 2, [6] = 1};
    int64_t sinfo[16];
    // Reference count of audio frames decodable from `[0, cut)`.
    int64_t rm = pion_ffmpeg_reader_open_bytes(buf, cut, rcfg);
    CHECK(rm > 0);
    int af_eof = 0;
    for (;;) {
        uint8_t *out = NULL;
        int64_t rn = pion_ffmpeg_reader_next(rm, &out, sinfo);
        CHECK(rn >= 0);
        if (rn == 0) {
            break;
        }
        if (sinfo[0] == PION_FFMPEG_KIND_AUDIO) {
            af_eof++;
        }
        pion_ffmpeg_free(out);
    }
    EQ(pion_ffmpeg_reader_close(rm), 0);
    CHECK(af_eof >= 150);
    // (a) Paused feed: `reader_next_sound(..., wait=0)` returns LATER, never E_FEED_TIMEOUT.
    {
        vob_feed_t v = {pion_ffmpeg_feed_new(flen, 500), flen, cut, tail, buf, 0, 0};
        CHECK(v.feed > 0);
        pthread_t t;
        CHECK(pthread_create(&t, NULL, vob_feed_serve, &v) == 0);
        int64_t rh = pion_ffmpeg_reader_open_feed(v.feed, rcfg);
        CHECK(rh > 0);
        __atomic_store_n(&v.opened, 1, __ATOMIC_RELEASE);
        int64_t prev_pts = PION_FFMPEG_UNKNOWN;
        int got_later = 0, n_before = 0;
        for (;;) {
            uint8_t *out = NULL;
            int64_t sn = pion_ffmpeg_reader_next_sound(rh, 1 << 20, 0, &out, sinfo);
            CHECK(sn >= 0); // must not block and fail with E_FEED_TIMEOUT
            if (sn == 0) {
                EQ(sinfo[0], -1);
                got_later = 1;
                break;
            }
            if (prev_pts != PION_FFMPEG_UNKNOWN) {
                EQ(sinfo[1] - prev_pts, 32000);
            }
            prev_pts = sinfo[1];
            n_before++;
            pion_ffmpeg_free(out);
        }
        CHECK(got_later && n_before >= 100);
        EQ(pion_ffmpeg_reader_close(rh), 0);
        EQ(pion_ffmpeg_feed_fail(v.feed), 0);
        pthread_join(t, NULL);
        EQ(pion_ffmpeg_feed_close(v.feed), 0);
    }
    // (b) Failing feed: `feed_fail` at `cut` delivers every frame decodable from `[0, cut)` before E_FEED_FAILED.
    {
        vob_feed_t v = {pion_ffmpeg_feed_new(flen, 5000), flen, cut, tail, buf, 1, 0};
        CHECK(v.feed > 0);
        pthread_t t;
        CHECK(pthread_create(&t, NULL, vob_feed_serve, &v) == 0);
        int64_t rh = pion_ffmpeg_reader_open_feed(v.feed, rcfg);
        CHECK(rh > 0);
        __atomic_store_n(&v.opened, 1, __ATOMIC_RELEASE);
        int af_fail = 0;
        int64_t last_rc = 0;
        for (;;) {
            uint8_t *out = NULL;
            int64_t rn = pion_ffmpeg_reader_next(rh, &out, sinfo);
            if (rn <= 0) {
                last_rc = rn;
                break;
            }
            if (sinfo[0] == PION_FFMPEG_KIND_AUDIO) {
                af_fail++;
            }
            pion_ffmpeg_free(out);
        }
        EQ(last_rc, PION_FFMPEG_E_FEED_FAILED);
        EQ(af_fail, af_eof);
        EQ(pion_ffmpeg_reader_close(rh), 0);
        pthread_join(t, NULL);
        EQ(pion_ffmpeg_feed_close(v.feed), 0);
    }
    free(buf);
    EQ(remove(vob640), 0);
}

enum { SPLIT_SOUND = -1, SMALLER_FRAME = -2, OTHER_RATE = -3, MONO_FRAME = -4, LATE_SOUND = -5 };
enum { BREAK_TAIL = INT_MAX, BREAK_MP3 = INT_MAX - 1, BREAK_PRE_START = INT_MAX - 2, BREAK_BAD_BR = INT_MAX - 3 };

// Says in an AVI when each of its three tracks starts, in ticks of its own. FFmpeg writes 0.
static void avi_starts(const char *path, const int *late) {
    int64_t size = 0;
    uint8_t *film = slurp(path, &size), *p = film;
    for (int t = 0; t < 3; t++, p += 48) {
        for (; memcmp(p, "strh", 4) != 0; p++) {
        }
        AV_WL32(p + 36, late[t]);
    }
    rewrite(path, film, (size_t)size);
    free(film);
}

// Cut the sound into pieces, each beginning inside a frame, as in old AVI and some broadcasts. Or leave the frames whole, with
// damage to one frame or to the rest of the film. The pieces are of MP2 at a constant bit rate. LATE_SOUND: an AVI with the first
// sound in pieces, pictures that begin 120 ms later and a second sound that begins 3 s later, in whole frames.
static void rest_pieces(const char *from, const char *path, int damage) {
    AVFormatContext *in = NULL, *out = NULL;
    AVPacket *p = av_packet_alloc();
    CHECK(p != NULL && avformat_open_input(&in, from, NULL, NULL) >= 0 && avformat_find_stream_info(in, NULL) >= 0 && in->nb_streams == 2);
    CHECK(avformat_alloc_output_context2(&out, NULL, NULL, path) >= 0);
    int avi = strcmp(out->oformat->name, "avi") == 0;
    for (int k = 0; k < 2; k++) {
        AVStream *st = avformat_new_stream(out, NULL);
        CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[k]->codecpar) >= 0);
        st->codecpar->codec_tag = 0;
        st->time_base = st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO ? (AVRational){1, FPS} : (AVRational){1, RATE};
        if (avi && st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && damage != BREAK_PRE_START && damage != BREAK_BAD_BR) {
            st->codecpar->frame_size = 0;
            st->codecpar->block_align = 1;
            if (damage == BREAK_MP3) {
                st->codecpar->codec_id = AV_CODEC_ID_MP3;
                st->codecpar->bit_rate = 128000;
            }
        }
    }
    if (damage == LATE_SOUND) {
        AVStream *st = avformat_new_stream(out, NULL);
        CHECK(avi && st != NULL && avcodec_parameters_copy(st->codecpar, out->streams[1]->codecpar) >= 0);
        st->time_base = out->streams[1]->time_base;
    }
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    int n = 0, index = -1;
    enum { TAIL = 500 };
    uint8_t tail[TAIL] = {0};
    while (av_read_frame(in, p) >= 0) {
        AVStream *st = out->streams[p->stream_index];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            if (damage == LATE_SOUND && n * 1152 >= 3 * RATE) {
                AVPacket *whole = av_packet_clone(p);
                CHECK(whole != NULL);
                whole->stream_index = 2;
                whole->pts = whole->dts = av_rescale_q(n * 1152, (AVRational){1, RATE}, out->streams[2]->time_base);
                whole->pos = -1;
                CHECK(av_interleaved_write_frame(out, whole) >= 0);
                av_packet_free(&whole);
            }
            CHECK(av_packet_make_writable(p) >= 0 && (damage >= 0 || p->size > TAIL));
            if (damage < 0) {
                uint8_t next[TAIL];
                if (damage != SPLIT_SOUND && damage != LATE_SOUND) {
                    // MP2 silence. The ancillary data behind the bit allocation table can look like
                    // a frame of a lower bit rate, one of another sample rate, or one in mono.
                    memset(p->data + 4, 0, (size_t)p->size - 4);
                    AV_WB32(p->data + p->size - TAIL, damage == SMALLER_FRAME ? 0xfffd8404 : damage == OTHER_RATE ? 0xfff48404 : 0xfffd84c4);
                }
                memcpy(next, p->data + p->size - TAIL, TAIL);
                if (n == 0) {
                    p->size -= TAIL;
                } else {
                    memmove(p->data + TAIL, p->data, (size_t)(p->size - TAIL));
                    memcpy(p->data, tail, TAIL);
                }
                memcpy(tail, next, TAIL);
            } else if (damage == BREAK_MP3) {
                // MPEG-1 Layer III at 128 kbit/s, 48 kHz, stereo. Silence for 24 frames, then not even a header.
                CHECK(p->size >= 384);
                av_shrink_packet(p, 384);
                memset(p->data, 0, (size_t)p->size);
                if (n < 24) {
                    AV_WB32(p->data, 0xfffb9400);
                }
            } else if (damage == BREAK_PRE_START) {
                // Frame 83 (before 2.016 s) is a valid shorter MP2 silence frame; frame 84 is a corrupt
                // 100-byte stub, and all later audio packets are dropped. Both Reader and FrameReader must fail.
                if (n > 84) {
                    n++;
                    av_packet_unref(p);
                    continue;
                }
                if (n == 83) {
                    CHECK(p->size >= 384);
                    av_shrink_packet(p, 384);
                    memset(p->data, 0, 384);
                    AV_WB32(p->data, 0xfffd8404);
                } else if (n == 84) {
                    CHECK(p->size >= 100);
                    av_shrink_packet(p, 100);
                    memset(p->data, 0, 100);
                }
            } else if (damage == BREAK_BAD_BR) {
                // Frame 72 (1.728 s) is >1 whole frame (600 B > 576 B) of 0x11 with an illegal bitrate index 15
                // (0xff 0xfc 0xf4) at offset 300; frames 73..74 are valid 384 B 128 kbit/s silence so the
                // parser merges 72+73 into a 984 B packet (< 2 * 576). Must not be swallowed as a half frame.
                if (n == 72) {
                    int si = p->stream_index;
                    av_packet_unref(p);
                    CHECK(av_new_packet(p, 600) >= 0);
                    p->stream_index = si;
                    memset(p->data, 0x11, 600);
                    p->data[300] = 0xff;
                    p->data[301] = 0xfc;
                    p->data[302] = 0xf4;
                    p->pts = av_rescale_q(n * 1152, (AVRational){1, RATE}, in->streams[si]->time_base);
                } else if (n == 73 || n == 74) {
                    CHECK(p->size >= 384);
                    av_shrink_packet(p, 384);
                    memset(p->data, 0, 384);
                    AV_WB32(p->data, 0xfffd8404);
                }
            } else if (n == damage || (damage == BREAK_TAIL && n >= 24)) {
                memset(p->data, 0, (size_t)p->size);
            }
            if (damage < 0) {
                p->pts = av_rescale_q(n * 1152, (AVRational){1, RATE}, st->time_base);
            } else {
                av_packet_rescale_ts(p, in->streams[st->index]->time_base, st->time_base);
            }
            n++;
            index = p->stream_index;
        } else {
            av_packet_rescale_ts(p, in->streams[st->index]->time_base, st->time_base);
        }
        p->dts = p->pts;
        p->pos = -1;
        CHECK(av_interleaved_write_frame(out, p) >= 0);
    }
    if (damage < 0) {
        CHECK(index >= 0 && av_new_packet(p, TAIL) >= 0);
        p->stream_index = index;
        memcpy(p->data, tail, TAIL);
        p->pts = p->dts = av_rescale_q(n * 1152, (AVRational){1, RATE}, out->streams[index]->time_base);
        CHECK(av_interleaved_write_frame(out, p) >= 0);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    av_packet_free(&p);
    if (damage == LATE_SOUND) {
        avi_starts(path, (int[]){3, 0, 3 * 48000}); // a tick of the sound is a byte
    }
}

static void try_pieces(const char *src, const char *path, int damage) {
    rest_pieces(src, path, damage);
    for (int pictures = 0; pictures < 2; pictures++) {
        int64_t r = reader(path, pictures, 1);
        CHECK(r > 0);
        for (int k = 1; k <= 4; k++) {
            int64_t to = k * INT64_C(1000000);
            EQ(pion_ffmpeg_reader_seek(r, to), 0);
            heard_t got = all_sound(r);
            CHECK(got.first >= to - 32000 && got.first <= to + 32000);
            CHECK(llabs(got.bytes - (7 - k) * RATE * 4) < RATE / 2);
            CHECK(pictures ? got.shown >= (7 - k) * FPS - 1 : got.shown == 0);
        }
        // The last piece, with no whole frame behind it, does not mean damage when the jump went past the end.
        EQ(pion_ffmpeg_reader_seek(r, 9000000), 0);
        heard_t end = all_sound(r);
        CHECK(end.shown == 0 && end.bytes == 0);
        int64_t info[16];
        uint8_t *out = NULL;
        EQ(pion_ffmpeg_reader_seek(r, 2000000), 0);
        CHECK(pion_ffmpeg_reader_next_sound(r, 32 << 20, 0, &out, info) > 0);
        EQ(info[0], PION_FFMPEG_KIND_AUDIO);
        CHECK(llabs(info[1] - 2000000) <= 32000);
        pion_ffmpeg_free(out);
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
    CHECK(rest_frames(path, 2000000) >= 120);
    EQ(rest_frames(path, 9000000), 0);
    EQ(remove(path), 0);
}

// A programme in mono, then one with two channels at a higher sample rate. The second one's
// whole frames are shorter. They must not pass for pieces of the first.
static void other_rate(void) {
    char first[512], next[512], later[512], path[512];
    at(first, "first.ts");
    at(next, "next.ts");
    for (int k = 0; k < 2; k++) {
        int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {
            [6] = 1, [9] = 1, [PION_FFMPEG_WCFG_CELLS] = k ? RATE : 32000, k + 1, 192000};
        int64_t w = writer(k ? next : first, NAMES("mpegts\0\0\0\0\0mp2\0"), cfg);
        CHECK(w > 0);
        int16_t pcm[1152 * 2];
        for (int i = 0; i < 100; i++) {
            sound(pcm, i * 1152, 1152);
            EQ(pion_ffmpeg_writer_audio(w, 0, (uint8_t *)pcm, 1152 * 2 * (k + 1)), 0);
        }
        EQ(pion_ffmpeg_writer_finish(w), 0);
        EQ(pion_ffmpeg_writer_close(w), 0);
    }
    shift(next, at(later, "later.ts"), "mpegts", 0, 324000); // 100 frames at 32 kHz take 3.6 s, in a clock of 90 kHz
    concat(first, later, at(path, "rates.ts"));
    int64_t r = reader(path, 0, 1), info[16];
    CHECK(r > 0);
    for (int i = 0; i < 3; i++) {
        int64_t to = i == 1 ? 1000000 : 4100000;
        EQ(pion_ffmpeg_reader_seek(r, to), 0);
        uint8_t *out = NULL;
        EQ(pion_ffmpeg_reader_next(r, &out, info), i == 1 ? 2304 : 4608);
        EQ(info[0], PION_FFMPEG_KIND_AUDIO);
        CHECK(llabs(info[1] - to) <= 36000);
        int64_t first_us = info[1];
        EQ(info[6], i == 1 ? 1 : 2);
        int peak = 0;
        for (int j = 0; j < 1152; j++) {
            int a = abs(((int16_t *)(void *)out)[j]);
            if (a > peak) {
                peak = a;
            }
        }
        CHECK(peak > 1000);
        pion_ffmpeg_free(out);
        // FFmpeg can give the first decoded frame the previous rate. Check the next one too.
        EQ(pion_ffmpeg_reader_next(r, &out, info), i == 1 ? 2304 : 4608);
        EQ(info[1] - first_us, i == 1 ? 36000 : 24000);
        EQ(info[5], i == 1 ? 32000 : RATE);
        EQ(info[6], i == 1 ? 1 : 2);
        pion_ffmpeg_free(out);
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
    EQ(remove(first), 0);
    EQ(remove(next), 0);
    EQ(remove(later), 0);
    EQ(remove(path), 0);
}

static void test_split_sound(void) {
    char src[512], path[512];
    static const char *const names[] = {"piece.ts", "piece.avi"};
    int made = 0;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (!can_lay(names[i], "mpeg2video", "mp2")) {
            continue;
        }
        if (!made) {
            make_frames(at(src, "whole.mkv"), NAMES("\0\0mpeg2video\0\0g=12\0mp2\0"), 1000000, AHEAD_FRAMES);
            made = 1;
        }
        try_pieces(src, at(path, names[i]), SPLIT_SOUND);
        if (i == 0) {
            other_rate();
            try_pieces(src, path, SMALLER_FRAME);
            if (has_all(PLAIN)) {
                try_pieces(src, path, OTHER_RATE);
                try_pieces(src, path, MONO_FRAME);
            }
        }
    }
    if (made) {
        EQ(remove(src), 0);
    }
}

// The bad packet here is a whole frame, even at the very beginning of the stream.
static void refused_frame(int first_only, const char *name, const char *codec, const char *codecs, int64_t len) {
    char src[512], path[512];
    if (!can_lay(name, "mpeg2video", codec)) {
        return;
    }
    make_frames(at(src, "whole.mkv"), codecs, len, 1000000, FRAMES);
    for (int k = 0; k <= !first_only; k++) {
        rest_pieces(src, at(path, name), k * 8);
        int64_t r = reader(path, 1, 1), info[16], n;
        uint8_t *out = NULL;
        CHECK(r > 0);
        while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
            pion_ffmpeg_free(out);
        }
        EQ(n, AVERROR_INVALIDDATA);
        EQ(pion_ffmpeg_reader_close(r), 0);
        EQ(rest_frames(path, PION_FFMPEG_UNKNOWN), AVERROR_INVALIDDATA);
        EQ(remove(path), 0);
    }
    EQ(remove(src), 0);
}

static void test_torn_sound(void) {
    refused_frame(0, "torn.mkv", "flac", NAMES("\0\0mpeg2video\0\0g=12\0flac\0"));
    refused_frame(0, "torn.mkv", "aac", NAMES("\0\0mpeg2video\0\0g=12\0" AAC_FULL));
    refused_frame(0, "torn.avi", "aac", NAMES("\0\0mpeg2video\0\0g=12\0" AAC_FULL));
    refused_frame(1, "torn.avi", "ac3", NAMES("\0\0mpeg2video\0\0g=12\0ac3\0"));
    refused_frame(1, "torn.ts", "ac3", NAMES("\0\0mpeg2video\0\0g=12\0ac3\0"));
    refused_frame(1, "torn.vob", "ac3", NAMES("\0\0mpeg2video\0\0g=12\0ac3\0"));
    refused_frame(0, "torn.ts", "aac", NAMES("\0\0mpeg2video\0\0g=12\0" AAC_FULL));
    if (!can_lay("torn.avi", "mpeg2video", "mp2")) {
        return;
    }
    for (int mp3 = 0; mp3 < 2; mp3++) {
        // Behind the jump there is no whole frame of sound. Even though the pictures play, all three reads must fail.
        char src[512], path[512];
        make_frames(at(src, "whole.mkv"), NAMES("\0\0mpeg2video\0\0g=12\0mp2\0"), 1000000, FRAMES);
        rest_pieces(src, at(path, "torn.avi"), mp3 ? BREAK_MP3 : BREAK_TAIL);
        int64_t r = reader(path, 1, 1), info[16], n;
        uint8_t *out = NULL;
        CHECK(r > 0);
        EQ(pion_ffmpeg_reader_next_sound(r, 32 << 20, 0, &out, info), 1152 * 4);
        pion_ffmpeg_free(out);
        EQ(pion_ffmpeg_reader_seek(r, 1800000), 0);
        while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
            EQ(info[0], PION_FFMPEG_KIND_VIDEO);
            pion_ffmpeg_free(out);
        }
        EQ(n, AVERROR_INVALIDDATA);
        EQ(pion_ffmpeg_reader_seek(r, 1800000), 0);
        EQ(pion_ffmpeg_reader_next_sound(r, 32 << 20, 0, &out, info), AVERROR_INVALIDDATA);
        EQ(pion_ffmpeg_reader_close(r), 0);
        EQ(rest_frames(path, 1800000), AVERROR_INVALIDDATA);
        EQ(remove(path), 0);
        EQ(remove(src), 0);
    }
    {
        // A valid short MP2 frame before start_us must not let FrameReader swallow a corrupt stub at start_us.
        char src[512], path[512];
        make_frames(at(src, "whole_pre.mkv"), NAMES("\0\0mpeg2video\0\0g=1\0mp2\0b=384000\n"), 1000000, 3 * FPS);
        rest_pieces(src, at(path, "pre_start.avi"), BREAK_PRE_START);
        int64_t r = reader(path, 1, 1), info[16], n;
        uint8_t *out = NULL;
        CHECK(r > 0);
        EQ(pion_ffmpeg_reader_seek(r, 2016000), 0);
        while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
            EQ(info[0], PION_FFMPEG_KIND_VIDEO);
            pion_ffmpeg_free(out);
        }
        EQ(n, AVERROR_INVALIDDATA);
        EQ(pion_ffmpeg_reader_close(r), 0);
        EQ(rest_frames(path, 2016000), AVERROR_INVALIDDATA);
        EQ(remove(path), 0);
        EQ(remove(src), 0);
    }
    {
        // An oversized corrupt MP2 packet with an illegal bitrate index 15 must be rejected, not skipped.
        char src[512], path[512];
        make_frames(at(src, "whole_br.mkv"), NAMES("\0\0mpeg2video\0\0g=1\0mp2\0b=192000\n"), 1000000, 5 * FPS);
        rest_pieces(src, at(path, "bad_br.avi"), BREAK_BAD_BR);
        int64_t r = reader(path, 0, 1), info[16], n;
        uint8_t *out = NULL;
        CHECK(r > 0);
        EQ(pion_ffmpeg_reader_seek(r, 1880000), 0);
        while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
            pion_ffmpeg_free(out);
        }
        EQ(n, AVERROR_INVALIDDATA);
        EQ(pion_ffmpeg_reader_close(r), 0);
        EQ(rest_frames(path, 1728000), AVERROR_INVALIDDATA);
        EQ(remove(path), 0);
        EQ(remove(src), 0);
    }
}
#endif // !WITH_TSAN

static void test_transcode_rest(void) {
    char path[512], to[512];
    if (!rest_film(path, 0)) {
        return;
    }
    EQ(tc_one(path, 3000, 4000, (tc_out_t){.path = at(to, "piece.mkv"), .video = "mpeg4", .audio = "aac", .audio_options = AAC_QUICK}), 0);
    rest_t got;
    read_whole_file(to, &got);
    CHECK(got.shown == FPS && got.sound >= 0 && got.sound <= 25000 && got.over >= 990000);
    int64_t actual = 0, h = remuxer(to, PION_FFMPEG_COPY_AUDIO);
    EQ(add(h, path, 3000000, 4000000, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    read_whole_file(to, &got);
    CHECK(got.shown == 0 && got.sound >= 0 && got.sound <= 25000 && got.over >= 990000);
    EQ(remove(path), 0);
}

#if defined(PION_FFMPEG_TESTING)
void pion_ffmpeg_test_drop_audio_ts(int n);

// Builds a synthetic MKV with MPEG-4 video (keyframes every 2 s) and lossless mono PCM audio where frame `m`
// (each 1024 samples at 48 kHz = 21.333 ms) carries constant sample value `100 + m * 40`.
static void make_tagged_pcm_mkv(const char *path, int video_frames) {
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {
        [0] = 1, [1] = W, [2] = H, [3] = FPS, [4] = 1, [5] = 200000, [6] = 1, [9] = 1,
        [PION_FFMPEG_WCFG_CELLS] = RATE, 1, 0};
    int64_t w = writer(path, NAMES("\0\0mpeg4\0\0g=50\0pcm_s16le\0"), cfg);
    CHECK(w > 0);
    uint8_t pic[W * H * 4];
    memset(pic, 0x40, sizeof(pic));
    int16_t pcm[1024];
    int64_t total_samples = (int64_t)video_frames * RATE / FPS;
    int64_t sent_samples = 0;
    int a_idx = 0;
    for (int f = 0; f < video_frames; f++) {
        int64_t v_us = (int64_t)f * 1000000 / FPS;
        EQ(pion_ffmpeg_writer_video(w, pic, (int64_t)sizeof(pic), v_us), 1);
        while (sent_samples < total_samples && (sent_samples * 1000000 / RATE) <= v_us + 40000) {
            int16_t val = (int16_t)(100 + a_idx * 40);
            for (int k = 0; k < 1024; k++) {
                pcm[k] = val;
            }
            EQ(pion_ffmpeg_writer_audio(w, 0, (const uint8_t *)pcm, (int64_t)sizeof(pcm)), 0);
            sent_samples += 1024;
            a_idx++;
        }
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
}

static void test_undated_audio(void) {
    if (!can_lay("undated.mkv", "mpeg4", "pcm_s16le")) {
        return;
    }
    char path[512], short_path[512], out_path[512];
    make_tagged_pcm_mkv(at(path, "undated.mkv"), 4 * FPS);        // 4.0 s (~188 audio frames), video keys at 0 s & 2 s
    make_tagged_pcm_mkv(at(short_path, "undated_s.mkv"), FPS / 4); // 0.24 s (~12 audio frames < UNDATED_MAX)

    int64_t rinfo[16];
    uint8_t *out = NULL;
    int64_t n = 0;

    // 1. Linear open with 10 initial undated frames: back-dated to 0, continuous timestamps, first frame value == 100.
    pion_ffmpeg_test_drop_audio_ts(10);
    int64_t r = reader(path, 1, 1);
    CHECK(r > 0);
    int64_t prev_end = -1;
    int a_count = 0;
    while ((n = pion_ffmpeg_reader_next(r, &out, rinfo)) > 0) {
        if (rinfo[0] == PION_FFMPEG_KIND_AUDIO) {
            if (a_count == 0) {
                CHECK(rinfo[1] >= -2000 && rinfo[1] <= 2000);
                EQ(((const int16_t *)out)[0], 100);
            } else {
                CHECK(llabs(rinfo[1] - prev_end) <= 2000);
            }
            prev_end = rinfo[1] + rinfo[2];
            a_count++;
        }
        pion_ffmpeg_free(out);
    }
    EQ(n, 0);
    CHECK(a_count >= 180);

    // 2. Reader::seek(3.0 s) lands at 2.0 s keyframe; first 12 decoded audio frames (~2.00..2.25 s) are undated
    // and must be back-dated before 3.0 s and skipped, not delivered at 3.0 s.
    pion_ffmpeg_test_drop_audio_ts(12);
    EQ(pion_ffmpeg_reader_seek(r, 3000000), 0);
    int got_audio = 0;
    while ((n = pion_ffmpeg_reader_next(r, &out, rinfo)) > 0) {
        if (rinfo[0] == PION_FFMPEG_KIND_AUDIO) {
            CHECK(rinfo[1] + rinfo[2] > 3000000 && rinfo[1] <= 3025000);
            int16_t sample = ((const int16_t *)out)[0];
            // Frame at 2.0 s is m~=93 (val~=3820); frame at 3.0 s is m~=140 (val~=5700).
            CHECK(sample >= 5500);
            got_audio = 1;
            pion_ffmpeg_free(out);
            break;
        }
        pion_ffmpeg_free(out);
    }
    EQ(got_audio, 1);

    // 3. Reader::seek(2.10 s) with 12 undated frames (2.00..2.25 s) straddling target: frames before 2.10 s are
    // skipped while the in-range undated frames (2.10..2.25 s) are delivered at their true timestamps & values.
    EQ(pion_ffmpeg_reader_seek(r, 2100000), 0);
    int64_t first_pts = -1;
    int16_t first_val = 0;
    prev_end = -1;
    a_count = 0;
    while ((n = pion_ffmpeg_reader_next(r, &out, rinfo)) > 0) {
        if (rinfo[0] == PION_FFMPEG_KIND_AUDIO) {
            if (a_count == 0) {
                first_pts = rinfo[1];
                first_val = ((const int16_t *)out)[0];
                CHECK(first_pts <= 2105000 && first_pts + rinfo[2] > 2100000);
                // Frame at 2.10 s is m~=98 (val~=4020), not m~=93 (val~=3820).
                CHECK(first_val >= 3940 && first_val <= 4140);
            } else {
                CHECK(llabs(rinfo[1] - prev_end) <= 2000);
            }
            prev_end = rinfo[1] + rinfo[2];
            a_count++;
            if (a_count >= 20) {
                pion_ffmpeg_free(out);
                break;
            }
        }
        pion_ffmpeg_free(out);
    }
    EQ(a_count, 20);
    EQ(pion_ffmpeg_reader_close(r), 0);

    // 4. FrameReader with a short range [2.05 s, 2.18 s] cutting inside the 12-frame undated burst (2.00..2.25 s):
    // must send one dated packet past end_us to anchor the burst and deliver the in-range audio frames.
    int32_t rc;
    int64_t finfo[11];
    char names[5 * PION_FFMPEG_NAME_CAP];
    int64_t fh = pion_ffmpeg_inspect_open(path, (int64_t)strlen(path), NULL, 0, 1, -1, 2050000, 2180000, 1);
    CHECK(fh > 0);
    int fr_audio = 0;
    int64_t fr_first = PION_FFMPEG_UNKNOWN, fr_last = PION_FFMPEG_UNKNOWN;
    while ((rc = pion_ffmpeg_inspect_next_frame(fh, finfo, names)) == 1) {
        if (finfo[1] == PION_FFMPEG_KIND_AUDIO) {
            CHECK(finfo[3] >= 2050000 && finfo[3] < 2180000);
            if (fr_first == PION_FFMPEG_UNKNOWN) {
                fr_first = finfo[3];
            }
            fr_last = finfo[3];
            fr_audio++;
        }
    }
    EQ(rc, 0);
    EQ(pion_ffmpeg_inspect_close(fh), 0);
    CHECK(fr_audio >= 5 && fr_first <= 2075000 && fr_last >= 2150000);

    // 5. Transcoder cut [3.0 s, 3.6 s] with 12 undated frames after seek: output must contain 3.0 s audio, not 2.0 s.
    EQ(tc_one(path, 3000, 3600,
              (tc_out_t){.path = at(out_path, "undated_cut.mkv"), .video = "mpeg4", .audio = "pcm_s16le"}),
       0);
    pion_ffmpeg_test_drop_audio_ts(0);
    int64_t r2 = reader(out_path, 0, 1);
    CHECK(r2 > 0);
    int checked_tc = 0;
    while ((n = pion_ffmpeg_reader_next(r2, &out, rinfo)) > 0) {
        if (rinfo[0] == PION_FFMPEG_KIND_AUDIO) {
            int16_t sample = ((const int16_t *)out)[0];
            CHECK(sample >= 5500); // 3.0 s audio (~5700), not 2.0 s audio (~3820)
            checked_tc = 1;
            pion_ffmpeg_free(out);
            break;
        }
        pion_ffmpeg_free(out);
    }
    EQ(checked_tc, 1);
    EQ(pion_ffmpeg_reader_close(r2), 0);

    // 6. EOF with all frames undated (< UNDATED_MAX) and cap exceeded (> UNDATED_MAX): flushes cleanly without hanging.
    pion_ffmpeg_test_drop_audio_ts(500);
    int64_t rs = reader(short_path, 0, 1);
    CHECK(rs > 0);
    int short_cnt = 0;
    while ((n = pion_ffmpeg_reader_next(rs, &out, rinfo)) > 0) {
        if (rinfo[0] == PION_FFMPEG_KIND_AUDIO) {
            short_cnt++;
        }
        pion_ffmpeg_free(out);
    }
    EQ(n, 0);
    CHECK(short_cnt >= 10);
    EQ(pion_ffmpeg_reader_close(rs), 0);

    int64_t rl = reader(path, 0, 1);
    CHECK(rl > 0);
    int long_cnt = 0;
    while ((n = pion_ffmpeg_reader_next(rl, &out, rinfo)) > 0) {
        if (rinfo[0] == PION_FFMPEG_KIND_AUDIO) {
            long_cnt++;
        }
        pion_ffmpeg_free(out);
    }
    EQ(n, 0);
    CHECK(long_cnt >= 180);
    EQ(pion_ffmpeg_reader_close(rl), 0);

    // 7. reader_next_sound(..., most=4096, wait=1) while undated frames are held must return -2 to let
    // the caller drain interleaved video instead of forging silence and permanently dropping real frames.
    pion_ffmpeg_test_drop_audio_ts(10);
    int64_t rsnd = reader(path, 1, 1);
    CHECK(rsnd > 0);
    int silent_cnt = 0, got_real = 0;
    int64_t first_real_pts = -1;
    int16_t first_real_val = 0;
    for (;;) {
        int64_t sn = pion_ffmpeg_reader_next_sound(rsnd, 4096, 1, &out, rinfo);
        CHECK(sn >= 0);
        if (sn == 0) {
            if (rinfo[0] == -2) {
                int64_t vn = pion_ffmpeg_reader_next(rsnd, &out, rinfo);
                CHECK(vn > 0);
                EQ(rinfo[0], PION_FFMPEG_KIND_VIDEO);
                pion_ffmpeg_free(out);
                continue;
            }
            break;
        }
        if (rinfo[3] != 0) {
            silent_cnt++;
        } else if (!got_real) {
            got_real = 1;
            first_real_pts = rinfo[1];
            first_real_val = ((const int16_t *)out)[0];
            pion_ffmpeg_free(out);
            break;
        }
        pion_ffmpeg_free(out);
    }
    EQ(silent_cnt, 0);
    EQ(got_real, 1);
    CHECK(first_real_pts >= -2000 && first_real_pts <= 2000);
    EQ(first_real_val, 100);
    EQ(pion_ffmpeg_reader_close(rsnd), 0);

    // 8. Cap enforcement: when more than UNDATED_MAX (128) initial frames are undated, the held burst
    // flushes at the 128-frame cap as undated (falling back to skip_us=500000 with frame 0 value 100)
    // rather than buffering unboundedly until frame 140 back-dates and drops frame 0.
    pion_ffmpeg_test_drop_audio_ts(140);
    int64_t rcap = reader(path, 1, 1);
    CHECK(rcap > 0);
    EQ(pion_ffmpeg_reader_seek(rcap, 500000), 0);
    int got_cap = 0;
    while ((n = pion_ffmpeg_reader_next(rcap, &out, rinfo)) > 0) {
        if (rinfo[0] == PION_FFMPEG_KIND_AUDIO) {
            EQ(((const int16_t *)out)[0], 100);
            got_cap = 1;
            pion_ffmpeg_free(out);
            break;
        }
        pion_ffmpeg_free(out);
    }
    EQ(got_cap, 1);
    EQ(pion_ffmpeg_reader_close(rcap), 0);

    pion_ffmpeg_test_drop_audio_ts(0);
    EQ(remove(out_path), 0);
    EQ(remove(short_path), 0);
    EQ(remove(path), 0);
}
#endif

// Builds a synthetic mono 32 kHz bit-reservoir WMAv2 ASF (`flags2 & 0x0002`, 64-byte silent packets)
// where packet `k` carries 4 x 2048-sample frames (256 ms) starting at `pts_ms[k]`.
static void make_wma_reservoir_asf(const char *path, const int64_t *pts_ms, int count) {
    AVFormatContext *oc = NULL;
    CHECK(avformat_alloc_output_context2(&oc, NULL, "asf", path) >= 0);
    AVStream *st = avformat_new_stream(oc, NULL);
    CHECK(st != NULL);
    st->time_base = (AVRational){1, 1000};
    st->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    st->codecpar->codec_id = AV_CODEC_ID_WMAV2;
    st->codecpar->sample_rate = 32000;
    av_channel_layout_default(&st->codecpar->ch_layout, 1);
    st->codecpar->bit_rate = 32000;
    st->codecpar->block_align = 64;
    st->codecpar->extradata = av_mallocz(10 + AV_INPUT_BUFFER_PADDING_SIZE);
    CHECK(st->codecpar->extradata != NULL);
    st->codecpar->extradata_size = 10;
    st->codecpar->extradata[4] = 2; // flags2 = 0x0002 (use_bit_reservoir)
    CHECK(avio_open(&oc->pb, path, AVIO_FLAG_WRITE) >= 0);
    CHECK(avformat_write_header(oc, NULL) >= 0);
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL);
    for (int k = 0; k < count; k++) {
        EQ(av_new_packet(pkt, 64), 0);
        memset(pkt->data, 0, 64);
        pkt->data[0] = (uint8_t)(((k & 0xf) << 4) | 4);
        pkt->stream_index = st->index;
        pkt->pts = pkt->dts = av_rescale_q(pts_ms[k], (AVRational){1, 1000}, st->time_base);
        pkt->duration = av_rescale_q(256, (AVRational){1, 1000}, st->time_base);
        pkt->flags = AV_PKT_FLAG_KEY;
        CHECK(av_interleaved_write_frame(oc, pkt) >= 0);
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    CHECK(av_write_trailer(oc) >= 0);
    avio_closep(&oc->pb);
    avformat_free_context(oc);
}

static void test_wma_reservoir_pts(void) {
    if (av_guess_format("asf", NULL, NULL) == NULL || avcodec_find_decoder(AV_CODEC_ID_WMAV2) == NULL) {
        printf("skipped: WMA reservoir pts, not in this build\n");
        return;
    }
    char path[512], gap_path[512], one_path[512];
    const int64_t cont[8] = {0, 256, 512, 768, 1024, 1280, 1536, 1792};
    const int64_t gapped[4] = {0, 2256, 2512, 2768};
    const int64_t single[1] = {0};
    make_wma_reservoir_asf(at(path, "wma_res.asf"), cont, 8);
    make_wma_reservoir_asf(at(gap_path, "wma_res_gap.asf"), gapped, 4);
    make_wma_reservoir_asf(at(one_path, "wma_res_one.asf"), single, 1);

    // 1. FrameReader linear open: f0 (2048 samples = 64 ms) is back-dated from f1 (256 ms) to 192 ms,
    //    eliminating the 64 ms gap that wmadec's fixed +2-block offset produces at 128 ms.
    int64_t h = pion_ffmpeg_inspect_open(path, (int64_t)strlen(path), NULL, 0, 1, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 1);
    CHECK(h > 0);
    int64_t info[11] = {0};
    char names[5 * PION_FFMPEG_NAME_CAP] = {0};
    EQ(pion_ffmpeg_inspect_next_frame(h, info, names), 1);
    int64_t p0 = info[2], n0 = info[7], sr = info[5];
    EQ(pion_ffmpeg_inspect_next_frame(h, info, names), 1);
    int64_t p1 = info[2];
    EQ(pion_ffmpeg_inspect_close(h), 0);
    EQ(sr, 32000);
    CHECK(n0 > 0);
    int64_t dur0 = av_rescale_q(n0, (AVRational){1, (int)sr}, AV_TIME_BASE_Q);
    CHECK(llabs((p0 + dur0) - p1) <= 2000);

    // 2. FrameReader short range ending inside f0 [0, 220 ms]: past_sent feeds packet 1 past end_us to
    //    anchor f0 at 192 ms (< 220 ms) while filtering out f1 (256 ms >= 220 ms).
    h = pion_ffmpeg_inspect_open(path, (int64_t)strlen(path), NULL, 0, 1, 0, 0, 220000, 1);
    CHECK(h > 0);
    EQ(pion_ffmpeg_inspect_next_frame(h, info, names), 1);
    CHECK(llabs(info[2] - p0) <= 2000);
    EQ(pion_ffmpeg_inspect_next_frame(h, info, names), 0);
    EQ(pion_ffmpeg_inspect_close(h), 0);

    // 3. Reader linear open and mid-stream seek: first two decoded frames remain contiguous (gap <= 2 ms).
    int64_t r = reader(path, 0, 1);
    CHECK(r > 0);
    int64_t rinfo[16], n;
    uint8_t *out = NULL;
    int64_t rp0 = -1, rdur0 = 0, rp1 = -1;
    while ((n = pion_ffmpeg_reader_next(r, &out, rinfo)) > 0) {
        if (rinfo[0] == PION_FFMPEG_KIND_AUDIO) {
            if (rp0 < 0) {
                rp0 = rinfo[1];
                rdur0 = rinfo[2];
            } else {
                rp1 = rinfo[1];
                pion_ffmpeg_free(out);
                break;
            }
        }
        pion_ffmpeg_free(out);
    }
    CHECK(rp0 >= 0 && rp1 > rp0);
    CHECK(llabs((rp0 + rdur0) - rp1) <= 2000);
    CHECK(llabs(rp0 - p0) <= 2000);

    EQ(pion_ffmpeg_reader_seek(r, 700000), 0);
    rp0 = -1;
    rdur0 = 0;
    rp1 = -1;
    while ((n = pion_ffmpeg_reader_next(r, &out, rinfo)) > 0) {
        if (rinfo[0] == PION_FFMPEG_KIND_AUDIO) {
            if (rp0 < 0) {
                rp0 = rinfo[1];
                rdur0 = rinfo[2];
            } else {
                rp1 = rinfo[1];
                pion_ffmpeg_free(out);
                break;
            }
        }
        pion_ffmpeg_free(out);
    }
    CHECK(rp0 >= 0 && rp1 > rp0);
    CHECK(llabs((rp0 + rdur0) - rp1) <= 2000);
    EQ(pion_ffmpeg_reader_close(r), 0);

    // 4. Real 2 s silence gap between packet 0 and packet 1 must NOT be collapsed into packet 1.
    h = pion_ffmpeg_inspect_open(gap_path, (int64_t)strlen(gap_path), NULL, 0, 1, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 1);
    CHECK(h > 0);
    EQ(pion_ffmpeg_inspect_next_frame(h, info, names), 1);
    int64_t gp0 = info[2];
    EQ(pion_ffmpeg_inspect_next_frame(h, info, names), 1);
    int64_t gp1 = info[2];
    EQ(pion_ffmpeg_inspect_close(h), 0);
    CHECK(gp0 < 500000);
    CHECK(gp1 > 2000000);

    // 5. Single-packet EOF: f0 flushes cleanly at its original timestamp without hanging or dropping.
    h = pion_ffmpeg_inspect_open(one_path, (int64_t)strlen(one_path), NULL, 0, 1, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 1);
    CHECK(h > 0);
    EQ(pion_ffmpeg_inspect_next_frame(h, info, names), 1);
    CHECK(info[2] >= 0 && info[2] < 500000);
    while (pion_ffmpeg_inspect_next_frame(h, info, names) == 1) {
    }
    EQ(pion_ffmpeg_inspect_close(h), 0);

    EQ(remove(one_path), 0);
    EQ(remove(gap_path), 0);
    EQ(remove(path), 0);
}
