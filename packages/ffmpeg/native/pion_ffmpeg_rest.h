// The first packet of sound from a recording. Part of pion_ffmpeg.c, shared with the frame reader.

// A seek in these files can land in a frame of sound. Only for MP2 and AC-3 do we check the size of a frame:
// a bad packet of some other codec can be the whole of what is left even if its duration says otherwise.
static int may_split_sound(const reader_t *r, enum AVCodecID id) {
    const AVInputFormat *f = r->fmt->iformat;
    return (id == AV_CODEC_ID_MP2 || id == AV_CODEC_ID_AC3) && f != NULL && f->name != NULL &&
           av_match_name(f->name, "mpeg,mpegts,mpegtsraw,avi");
}

static int mp2_frame_size(const uint8_t *h, int rate) {
    static const int rates[] = {44100, 48000, 32000, 0};
    static const int mpeg1[16] = {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0};
    static const int mpeg2[16] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};
    int version = (h[1] >> 3) & 3, br = h[2] >> 4;
    if ((AV_RB16(h) & 0xffe6) != 0xffe4 || version == 1 || br == 0 || br == 15) {
        return 0;
    }
    int sr = rates[(h[2] >> 2) & 3] >> (version == 3 ? 0 : version == 2 ? 1 : 2);
    if (sr != rate || rate <= 0) {
        return 0;
    }
    return (144000 * (version == 3 ? mpeg1[br] : mpeg2[br])) / rate + ((h[2] >> 1) & 1);
}

// At most three whole frames may follow the piece. Check the frame sizes through to the end of the packet,
// and refuse packets that already begin with a whole frame header.
static int has_header_inside(const AVPacket *pkt, int rate, int lo, int hi, int ac3, int split_end) {
    const uint8_t *p = pkt->data;
    int len = pkt->size;
    if (len >= 4 * hi) {
        return 0;
    }
    if (ac3) {
        uint8_t id;
        uint16_t size;
        if (av_ac3_parse_header(p, len, &id, &size) == 0 && id <= 10 && size >= lo && size <= hi) {
            return 0;
        }
        for (int i = 1; i < hi && i + lo <= len; i++) {
            int j = i;
            while (j + 7 <= len && AV_RB16(p + j) == 0x0b77 &&
                   av_ac3_parse_header(p + j, len - j, &id, &size) == 0 && id <= 10 && size >= lo && size <= hi) {
                j += size;
            }
            if (j == len) {
                return 1;
            }
        }
    } else {
        int size = len >= 3 ? mp2_frame_size(p, rate) : 0;
        if (size >= lo && size <= hi) {
            return 0;
        }
        // In a program stream a false sync after a seek can cut both ends of a packet.
        // Before the wanted sound, allow a short last frame too. Keep whole packets,
        // even ones with a bad header, and check every intervening frame boundary.
        split_end = split_end && size == 0 && (len < 2 * lo || len > 2 * hi) && (len < 3 * lo || len > 3 * hi);
        for (int i = 1; i < hi && i + (split_end ? 3 : lo) <= len; i++) {
            int j = i;
            while (j + 3 <= len) {
                size = mp2_frame_size(p + j, rate);
                if (size < lo || size > hi) {
                    break;
                }
                if (split_end && j + size > len) {
                    return 1;
                }
                j += size;
            }
            if (j == len) {
                return 1;
            }
        }
    }
    return 0;
}

// A short packet alone is no reason to throw it away. Both sample rate and channels can change.
static int begins_in_frame(const reader_t *r, const AVCodecContext *ctx, const AVPacket *pkt, int rate, int before, int *false_header) {
    AVStream *st = r->fmt->streams[pkt->stream_index];
    enum AVCodecID id = ctx->codec_id;
    if (!may_split_sound(r, id) || (r->went != WENT_ELSEWHERE && !program_stream(r))) {
        return 0;
    }
    AVCodecParameters *par = st->codecpar;
    int ac3 = id == AV_CODEC_ID_AC3, unit = ac3 ? 2 : 1;
    // The parser may have overwritten codecpar (including codec_id on FFmpeg 5.1) from a false header.
    // Go by the decoder's codec and the rate/bitrate from before the seek.
    int samples = ac3 ? 1536 : av_get_audio_frame_duration2(par, pkt->size);
    int64_t bit_rate = ctx->bit_rate > 0 ? ctx->bit_rate : par->bit_rate;
    if (samples <= 0 || bit_rate <= 0 || rate <= 0) {
        return 0;
    }
    // MP2 has up to 1728 bytes (384 kbit/s at 32 kHz), AC-3 up to 3840. Padding at 44.1 kHz
    // can add a byte to MP2, a word to AC-3. Pass on whole frames even if they have a bad header.
    int64_t divisor = (int64_t)rate * 8 * unit;
    int64_t lo = av_rescale_rnd(bit_rate, samples, divisor, AV_ROUND_DOWN);
    int64_t hi = av_rescale_rnd(bit_rate, samples, divisor, AV_ROUND_UP);
    if (lo < 4 || hi < lo || hi > (ac3 ? 1920 : 1729)) {
        return 0;
    }
    int split_end = !ac3 && before && r->went == WENT_ELSEWHERE && program_stream(r);
    if (pkt->size >= lo * unit &&
        (pkt->size <= hi * unit || !has_header_inside(pkt, rate, (int)lo * unit, (int)hi * unit, ac3, split_end))) {
        return 0;
    }
    // A few bytes in the middle of an AC-3 frame can look like a change of channels to the
    // decoder. A frame of the new sound would fill the packet, even at a different bit rate.
    if (ac3 && pkt->size >= 4) {
        uint8_t id;
        uint16_t n;
        *false_header = pkt->size < 7 || av_ac3_parse_header(pkt->data, pkt->size, &id, &n) < 0 || id > 10 || n != pkt->size;
    }
    return 1;
}

#define RESTS_MOST 64

// In a VOB the time of the first whole AC-3 frame goes to the piece before it. FFmpeg advances
// by a frame even for that piece. Undo this just for the times it infers up to the next PES header.
static void shift_piece(AVPacket *pkt, sound_rest_t *rest) {
    if (rest->shift > 0) {
        if (pkt->pos < 0 && pkt->pts == pkt->dts && pkt->pts > INT64_MIN + rest->shift) {
            pkt->pts -= rest->shift;
            pkt->dts = pkt->pts;
        } else {
            rest->shift = 0;
        }
    }
}

// MPEG-PS can itself start inside a sound frame. A seek can land there in TS or AVI too. FFmpeg can see
// several false headers in that first piece. Return 1 for a rejected piece. Remember the error if a whole
// frame is still due. A jump past the end may find only the last piece. Callers shift VOB times first (`shift_piece`).
static int send_piece(const reader_t *r, AVCodecContext *ctx, AVPacket *pkt, sound_rest_t *rest, int64_t from_us) {
    if (rest->count < 0) {
        return avcodec_send_packet(ctx, pkt);
    }
    if (rest->rate == 0) {
        rest->rate = ctx->sample_rate;
    }
    const AVStream *st = r->fmt->streams[pkt->stream_index];
    int before = r->went != WENT_NOWHERE && from_us != PION_FFMPEG_UNKNOWN && pkt->pts != AV_NOPTS_VALUE &&
                 pkt->duration > 0 && near_us(pkt->pts, st->time_base) + near_us(pkt->duration, st->time_base) <= r->start_us + from_us;
    int false_header = 0;
    int piece = rest->count < RESTS_MOST && begins_in_frame(r, ctx, pkt, rest->rate, before, &false_header);
    int rc = false_header ? AVERROR_INVALIDDATA : avcodec_send_packet(ctx, pkt);
    if (!piece || (rc != AVERROR_INVALIDDATA && rc != 0)) {
        rest->count = -1;
        return rc;
    }
    rest->count++;
    if (rc == 0) {
        // A few bytes in the piece may pass as a smaller frame. Before the requested time let that
        // one through (the rate can really change), but check the rest of the piece too.
        if (!before) {
            rest->count = -1;
        }
        return 0;
    }
    if (ctx->codec_id == AV_CODEC_ID_AC3 && program_stream(r) && pkt->duration > 0 && pkt->pts != AV_NOPTS_VALUE) {
        if (rest->count == 1 && pkt->pos >= 0) {
            rest->shift = pkt->duration;
        } else if (rest->shift > 0 && pkt->pos < 0 && rest->shift <= INT64_MAX - pkt->duration) {
            rest->shift += pkt->duration;
        } else {
            rest->shift = 0;
        }
    } else {
        rest->shift = 0;
    }
    rest->needed |= !before;
    return 1;
}
