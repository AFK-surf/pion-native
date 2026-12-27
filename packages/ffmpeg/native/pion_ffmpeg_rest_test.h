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
}

enum { SPLIT_SOUND = -1, SMALLER_FRAME = -2, OTHER_RATE = -3, MONO_FRAME = -4 };
enum { BREAK_TAIL = INT_MAX, BREAK_MP3 = INT_MAX - 1, BREAK_PRE_START = INT_MAX - 2, BREAK_BAD_BR = INT_MAX - 3 };

// Cut the sound into pieces, each beginning inside a frame, as in old AVI and some broadcasts. Or leave the frames whole, with
// damage to one frame or to the rest of the film. The pieces are of MP2 at a constant bit rate.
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
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    int n = 0, index = -1;
    enum { TAIL = 500 };
    uint8_t tail[TAIL] = {0};
    while (av_read_frame(in, p) >= 0) {
        AVStream *st = out->streams[p->stream_index];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            CHECK(av_packet_make_writable(p) >= 0 && (damage >= 0 || p->size > TAIL));
            if (damage < 0) {
                uint8_t next[TAIL];
                if (damage != SPLIT_SOUND) {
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
    refused_frame(0, "torn.mkv", "aac", NAMES("\0\0mpeg2video\0\0g=12\0" AAC));
    refused_frame(0, "torn.avi", "aac", NAMES("\0\0mpeg2video\0\0g=12\0" AAC));
    refused_frame(1, "torn.avi", "ac3", NAMES("\0\0mpeg2video\0\0g=12\0ac3\0"));
    refused_frame(1, "torn.ts", "ac3", NAMES("\0\0mpeg2video\0\0g=12\0ac3\0"));
    refused_frame(1, "torn.vob", "ac3", NAMES("\0\0mpeg2video\0\0g=12\0ac3\0"));
    refused_frame(0, "torn.ts", "aac", NAMES("\0\0mpeg2video\0\0g=12\0" AAC));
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
    EQ(tc_one(path, 3000, 4000, (tc_out_t){.path = at(to, "piece.mkv"), .video = "mpeg4", .audio = "aac", .audio_options = "aac_coder=fast"}), 0);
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
