// What was read of a film that plays before it is wanted; included once by pion_ffmpeg_web.c.
//
// The clock of what plays goes by its sound, so that has to be there before its pictures are. But files have it behind them: those of
// phones by up to a second, and in slow motion that is several. Whoever decodes his way to it holds dozens of pictures of several MB
// each, and in the meantime the sound runs out. So where only sound is wanted, the packets of the pictures on the way to it wait here,
// and where only pictures are, those of sound that comes behind a hole.

#define AHEAD_BYTES (INT64_C(64) << 20) // enough for pictures. Where the sound is still short, see read_for_job.

enum { AHEAD_PICTURES, AHEAD_SOUND };

typedef struct ahead {
    AVFifo *of[2];
    int64_t bytes;   // of the pictures
    int64_t seen_us; // when the last of the pictures that were read is decoded, by the file
    int before, until; // pictures that wait and begin before the start and the end of the part, respectively
    int through_key;  // how many wait up to and including the last key picture of use, or zero
    int end;         // how the reading ended, which is told once all of this is used up; 0: it goes on
} ahead_t;

// The first that waits, or NULL.
static AVPacket *ahead_next(const ahead_t *a, int which) {
    AVPacket *p = NULL;
    return a->of[which] != NULL && av_fifo_peek(a->of[which], &p, 1, 0) >= 0 ? p : NULL;
}

// Takes the first that waits into `to`, which is blank.
static void ahead_take(ahead_t *a, int which, AVPacket *to) {
    AVPacket *p = ahead_next(a, which);
    av_fifo_drain2(a->of[which], 1);
    a->bytes -= which == AHEAD_PICTURES ? p->size : 0;
    av_packet_move_ref(to, p);
    av_packet_free(&p);
}

// Has `from` wait, which is blank then.
static int ahead_put(ahead_t *a, int which, AVPacket *from) {
    if (a->of[which] == NULL && (a->of[which] = av_fifo_alloc2(32, sizeof(AVPacket *), AV_FIFO_FLAG_AUTO_GROW)) == NULL) {
        return AVERROR(ENOMEM);
    }
    AVPacket *p = av_packet_alloc();
    int rc = p == NULL ? AVERROR(ENOMEM) : av_fifo_write(a->of[which], &p, 1);
    if (rc < 0) {
        av_packet_free(&p);
        return rc;
    }
    av_packet_move_ref(p, from);
    a->bytes += which == AHEAD_PICTURES ? p->size : 0;
    return 0;
}

// Lets go of all: the file is read from another place on.
static void ahead_drop(ahead_t *a) {
    for (int which = 0; which < 2; which++) {
        AVPacket *p = NULL;
        while (a->of[which] != NULL && av_fifo_read(a->of[which], &p, 1) >= 0) {
            av_packet_free(&p);
        }
    }
    a->bytes = 0;
    a->seen_us = 0;
    a->before = a->until = a->through_key = 0;
    a->end = 0;
}

static void ahead_free(ahead_t *a) {
    ahead_drop(a);
    av_fifo_freep2(&a->of[0]);
    av_fifo_freep2(&a->of[1]);
}
