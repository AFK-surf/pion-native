// Muxers that write several files (hls, dash, segment, image2): every one of them counts. A part of `pion_ffmpeg.c`,
// included once, at its end: the writer calls it. These muxers open and close their files through the functions here, and do
// not look at every error themselves: on a full disk they say that all went well.

#ifndef PION_FFMPEG_PIECES_H
#define PION_FFMPEG_PIECES_H

#define PIECES_LATE 16 // that many without their names are not on their way any more

// A file that is written under another name, `<name>.tmp`, and renamed once it is whole. FFmpeg only logs when it cannot be,
// and tells nobody here that it tried, but then the file is still there.
struct renamed {
    AVIOContext *pb; // NULL: closed
    char *url;
};

static int piece_done(AVFormatContext *f, int rc) {
    writer_t *w = f->opaque;
    if (rc < 0 && w->lost == 0) {
        w->lost = rc;
    }
    return rc;
}

static int piece_expect(writer_t *w, AVIOContext *pb, const char *url) {
    int i = 0;
    while (i < w->n_pieces && strcmp(w->pieces[i].url, url) != 0) {
        i++;
    }
    if (i == w->n_pieces) {
        struct renamed *more = realloc(w->pieces, ((size_t)i + 1u) * sizeof(*more));
        char *copy = av_strdup(url);
        w->pieces = more != NULL ? more : w->pieces;
        if (more == NULL || copy == NULL) {
            av_free(copy);
            return AVERROR(ENOMEM);
        }
        more[w->n_pieces++].url = copy;
    }
    w->pieces[i].pb = pb;
    return 0;
}

static int open_piece(AVFormatContext *f, AVIOContext **pb, const char *url, int flags, AVDictionary **options) {
    writer_t *w = f->opaque;
    int rc = w->open_piece(f, pb, url, flags, options);
    if ((flags & AVIO_FLAG_WRITE) == 0) {
        return rc; // hls looks for an older list, which need not be there
    }
    size_t n = strlen(url);
    if (rc >= 0 && n > 4 && strcmp(url + n - 4, ".tmp") == 0 && piece_expect(w, *pb, url) < 0) {
        piece_done(f, AVERROR(ENOMEM));
    }
    return piece_done(f, rc);
}

static int close_piece(AVFormatContext *f, AVIOContext *pb) {
    writer_t *w = f->opaque;
    for (int i = 0; pb != NULL && i < w->n_pieces; i++) {
        w->pieces[i].pb = w->pieces[i].pb == pb ? NULL : w->pieces[i].pb;
    }
    return piece_done(f, avio_close(pb));
}

// How many are closed and still have the wrong name. A list that is written again gets another chance each time: on Windows
// somebody who reads it just then keeps it from being replaced.
static int pieces_left(writer_t *w) {
    int left = 0;
    for (int i = 0; i < w->n_pieces;) {
        struct renamed *p = &w->pieces[i];
        if (p->pb == NULL && avio_check(p->url, 0) < 0) {
            av_free(p->url);
            *p = w->pieces[--w->n_pieces];
            continue;
        }
        left += p->pb == NULL;
        i++;
    }
    return left;
}

static void pieces_forget(writer_t *w) {
    for (int i = 0; i < w->n_pieces; i++) {
        av_free(w->pieces[i].url);
    }
    free(w->pieces);
    w->pieces = NULL;
    w->n_pieces = 0;
}

// Not where the program says that errors do not matter: with the option for it, and `tee` and `fifo` have their own
// (`fifo` also writes on another thread).
static void watch_pieces(writer_t *w) {
    int64_t ignore = 0;
    if (strcmp(w->fmt->oformat->name, "tee") != 0 && strcmp(w->fmt->oformat->name, "fifo") != 0 &&
        (w->fmt->oformat->priv_class == NULL || av_opt_get_int(w->fmt->priv_data, "ignore_io_errors", 0, &ignore) < 0 || ignore == 0)) {
        w->open_piece = w->fmt->io_open;
        w->fmt->opaque = w;
        w->fmt->io_open = open_piece;
        w->fmt->io_close2 = close_piece;
    }
}

// What FFmpeg answered to a call that writes, or what went wrong with a file meanwhile. `last`: nothing comes after it.
static int or_lost(writer_t *w, int rc, int last) {
    if (rc >= 0 && w->lost == 0 && w->n_pieces > 0 && pieces_left(w) > (last ? 0 : PIECES_LATE)) {
        w->lost = AVERROR(EIO);
    }
    return rc >= 0 && w->lost < 0 ? w->lost : rc;
}

#endif
