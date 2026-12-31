// What FFmpeg's reader of AVI comes by only once: a part of pion_ffmpeg.c, included by it once.
//
// Subtitles as text lie in one chunk (`GAB2`, with a whole SRT or ASS in it), and by the index that is the first of its stream. FFmpeg
// reads nearly every such film by the index. But where it meets the text it goes on behind it in the file, and takes the chunk that lies
// there for the next one of its stream. That one is lost, and the other comes twice: the pictures were wrong up to the next keyframe,
// and a sound or a picture subtitle had a gap. This happens where the text is met, and that is once. So it is met here before anybody
// wants to have anything, and then all begins anew (`avi_meet_text`).
//
// The colours of pictures with up to 8 bits for a pixel are in the header, and in a chunk of their own where they change. FFmpeg gives
// them with one packet, the next one that it reads. Whoever jumps never gets that, and then all pictures were of one colour. So behind a
// jump each packet has them (`avi_colour`). Of a change that was jumped over nobody knows: the index has it, but FFmpeg does not say.

// Whether `st` has subtitles as text which FFmpeg did not meet yet: it does not know of which kind they are.
static int avi_is_unmet(const AVStream *st) {
    return st->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE && st->codecpar->codec_id == AV_CODEC_ID_NONE;
}

// FFmpeg may come by a text once more: behind a jump back, in the order of the file, or behind another text that it meets. Before 5.1.7,
// 6.1.3, 7.0.3, 7.1.2 and 8.0 it read that anew: its subtitles came again from the first one on, and what it had made of them before was
// never freed. It takes a chunk for a text only as long as the stream has no tag, so here one gets a tag as soon as FFmpeg has met it.
// Nobody hears of that (`codec_tag_of_fmt`).
static const uint32_t AVI_MET = MKTAG('G', 'A', 'B', '2');

// Whether FFmpeg has met a subtitles-as-text stream in this AVI.
static int avi_has_met_text(const reader_t *r) {
    if (!is_avi(r)) {
        return 0;
    }
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        if (r->fmt->streams[i]->codecpar->codec_tag == AVI_MET) {
            return 1;
        }
    }
    return 0;
}

// How many texts have got their tag just now.
static int avi_keep_text(AVFormatContext *f) {
    int met = 0;
    for (unsigned i = 0; i < f->nb_streams; i++) {
        AVCodecParameters *par = f->streams[i]->codecpar;
        if (par->codec_type == AVMEDIA_TYPE_SUBTITLE && par->codec_id != AV_CODEC_ID_NONE && par->codec_tag == 0) {
            par->codec_tag = AVI_MET;
            met++;
        }
    }
    return met;
}

// Has FFmpeg go to the text of `st` and meet it. By the index another stream may still give one packet later than `begins` behind empty
// chunks or a finer clock; a second from the same stream means FFmpeg goes in the order of the file, where nothing is lost, and may meet
// it whenever it comes there. Where it met another text on the way that says nothing: what it gives behind that may be later too, and
// behind the last chunk of the file it gives no more. So it goes once more.
static void avi_meet(reader_t *r, AVStream *st) {
    AVFormatContext *f = r->fmt;
    const int64_t begins = avi_begins_us(st);
    uint8_t stack[64];
    uint8_t *late = f->nb_streams <= sizeof(stack) ? stack : av_malloc(f->nb_streams);
    if (late == NULL) {
        return;
    }
    int others;
    do {
        int on = avformat_seek_file(f, st->index, 0, 0, INT64_MAX, AVSEEK_FLAG_ANY) >= 0;
        memset(late, 0, f->nb_streams);
        others = 0;
        while (on && avi_is_unmet(st)) {
            COUNT_READ();
            on = av_read_frame(f, r->pkt) >= 0;
            if (on) {
                const unsigned idx = (unsigned)r->pkt->stream_index;
                const AVStream *got = f->streams[idx];
                // An already-met text stream has its own cue clock and may return a later cue before `st` is reached; ignore its time here.
                if (got->codecpar->codec_tag != AVI_MET && near_us(r->pkt->dts, got->time_base) > begins) {
                    on = ++late[idx] < 2;
                }
            }
            av_packet_unref(r->pkt);
            others += avi_keep_text(f);
        }
    } while (others > 0 && avi_is_unmet(st));
    if (late != stack) {
        av_free(late);
    }
}

// Has FFmpeg meet the texts of an AVI that it has just opened, and go back to the beginning. Of what it reads for that it learns nothing,
// so that all is as if nobody had read: neither when a stream begins, nor from its parsers, which make many packets of one chunk. 0, or
// why there is no way back.
static int avi_meet_text(reader_t *r) {
    AVFormatContext *f = r->fmt;
    AVStream *lead = NULL;
    int unmet = 0;
    if (!is_avi(r)) {
        return 0;
    }
    for (unsigned i = 0; i < f->nb_streams; i++) {
        AVStream *st = f->streams[i];
        const AVIndexEntry *first = avformat_index_get_entry(st, 0);
        const int text = avi_is_unmet(st);
        if (first == NULL && st->nb_frames > 0) {
            return 0; // no way back to its first packets, or, where nothing can go back, to any
        }
        if (first == NULL) {
            continue; // the file says that it has none
        }
        unmet += text;
        // The way back goes by the stream that begins first. A text gets another clock when it is met, on which only 0 is the same.
        if ((!text || first->timestamp == 0) && (lead == NULL || avi_begins_us(st) < avi_begins_us(lead))) {
            lead = st;
        }
    }
    if (unmet == 0 || lead == NULL) {
        return 0;
    }
    // At the first subtitle of a text FFmpeg looks for its codec once more, and hands out nothing until it has read `probesize` bytes ahead
    // or as many packets of that stream as this says. One will do, wherever in the film that subtitle lies. The streams get the number with
    // the next jump, and an AVI has no others that FFmpeg looks at like that.
    f->max_probe_packets = 1;
    const int flags = f->flags;
    f->flags |= AVFMT_FLAG_NOFILLIN | AVFMT_FLAG_NOPARSE;
    for (unsigned i = 0; i < f->nb_streams; i++) {
        if (avi_is_unmet(f->streams[i]) && avformat_index_get_entry(f->streams[i], 0) != NULL) {
            avi_meet(r, f->streams[i]);
        }
    }
    f->flags = flags;
    forget_end(r);
    return avformat_seek_file(f, lead->index, 0, 0, INT64_MAX, AVSEEK_FLAG_ANY);
}

// Whether `pkt` is the chunk with the text once more, as it comes in the order of the file. What is in it FFmpeg gives one by one.
static int avi_is_text(const reader_t *r, const AVPacket *pkt) {
    const AVCodecParameters *par = r->fmt->streams[pkt->stream_index]->codecpar;
    return par->codec_type == AVMEDIA_TYPE_SUBTITLE && par->codec_id != AV_CODEC_ID_NONE && pkt->size >= 7 && is_avi(r) &&
           memcmp(pkt->data, "GAB2\0\2", 7) == 0;
}

// The colours of the pictures of a stream.
typedef struct avi_colours {
    uint8_t first[AVPALETTE_SIZE], last[AVPALETTE_SIZE]; // those of the header, and those that came last, ...
    int64_t pos;                                         // ... with the packet that lies there in the file
} avi_colours_t;

// Those of the header. Some have one or more `BottomUp` words behind them (possibly RIFF-padded), of which FFmpeg itself passes over one.
static void avi_colours_of(const AVCodecParameters *par, uint8_t *colours) {
    const int most = 4 << par->bits_per_coded_sample, word = 9;
    int end = par->extradata_size;
    while (end >= word) {
        if (memcmp(par->extradata + end - word, "BottomUp", (size_t)word) == 0) {
            end -= word;
        } else if (end > word && par->extradata[end - 1] == 0 &&
                   memcmp(par->extradata + end - 1 - word, "BottomUp", (size_t)word) == 0) {
            end -= word + 1;
        } else {
            break;
        }
    }
    const int size = FFMIN(most, end);
    for (int i = 0; i + 4 <= size; i += 4) {
        AV_WN32(colours + i, 0xFFU << 24 | AV_RL32(par->extradata + end - size + i));
    }
}

// Gives `pkt` the colours of its pictures, where the reader is behind a jump and FFmpeg gave none: those that came last, or, where it
// lies before them in the file, those of the header. 0, or no memory.
static int avi_colour(reader_t *r, AVPacket *pkt) {
    const AVCodecParameters *par = r->fmt->streams[pkt->stream_index]->codecpar;
    const int bits = par->bits_per_coded_sample, stream = pkt->stream_index;
    if (bits < 1 || bits > 8 || par->codec_type != AVMEDIA_TYPE_VIDEO || stream >= 64 || !is_avi(r)) {
        return 0;
    }
    size_t n = 0;
    const uint8_t *given = av_packet_get_side_data(pkt, AV_PKT_DATA_PALETTE, &n);
    avi_colours_t *c = r->avi_colours[stream];
    if (c == NULL && (given != NULL || (r->avi_jumped && par->extradata_size >= 4))) {
        c = r->avi_colours[stream] = av_mallocz(sizeof(*c));
        if (c == NULL) {
            return AVERROR(ENOMEM);
        }
        avi_colours_of(par, c->first);
        memcpy(c->last, c->first, sizeof(c->last));
    }
    if (given != NULL) {
        memcpy(c->last, given, FFMIN(n, sizeof(c->last)));
        c->pos = pkt->pos;
    } else if (c != NULL && r->avi_jumped) {
        uint8_t *colours = av_packet_new_side_data(pkt, AV_PKT_DATA_PALETTE, AVPALETTE_SIZE);
        if (colours == NULL) {
            return AVERROR(ENOMEM);
        }
        memcpy(colours, pkt->pos < c->pos ? c->first : c->last, AVPALETTE_SIZE);
    }
    return 0;
}
