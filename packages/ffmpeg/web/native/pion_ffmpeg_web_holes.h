// Short holes in the sound of a film, told from times that only waver; included once by pion_ffmpeg_web.c.
//
// Recorders leave sound out, and nothing but the times of what follows says so. place_audio takes a tenth of a second for no hole yet,
// since the times in a file may lie that far beside its samples, now before and now behind them: silence at each of those would tear
// the sound to pieces. But sound that is late once and stays so has a hole ahead of it. Put right behind what was there before, all of
// it would be heard too early, to the end of the part. So the first that is late waits until what follows has said whether it is late alike.

#define HOLE_LEAST_US 10000    // nobody hears that sound is so much beside its picture
#define HOLE_MOST_US 110000    // place_audio sees to the longer ones, from HOLE_PLACED_US on
#define HOLE_PLACED_US 100000
#define HOLE_ALIKE_US 2000     // files round their times, many to whole milliseconds
#define HOLE_SURE_US 100000    // so much sound has to be late alike
#define HOLE_CALM_US 5000000   // and before it, for so long, none may have begun before the one ahead of it was over
#define HOLE_FRAMES 16         // that wait at most

typedef struct holes {
    int64_t until_us;                          // where the last of the part ended, by the file; AV_NOPTS_VALUE: there was none
    int64_t late_us;                           // how much later that is than the samples of the part are long
    int64_t hole_us;                           // how late those that wait are
    int64_t *calm_us;                          // of each input: for how long its times did not go back
    AVFrame *waits[HOLE_FRAMES];
    int64_t pts[HOLE_FRAMES], dur[HOLE_FRAMES]; // of those, in the file
    int n;
} holes_t;

static void holes_free(holes_t *h) {
    for (int i = 0; i < HOLE_FRAMES; i++) {
        av_frame_free(&h->waits[i]);
    }
    free(h->calm_us);
    *h = (holes_t){.n = 0};
}

// Takes note of the next sound of a part that begins at `start_us`. Returns whether it may be the first behind a hole.
static int holes_note(holes_t *h, int input, int64_t start_us, int64_t pts, int64_t dur) {
    if (h->n == 0 && llabs(h->late_us) > HOLE_PLACED_US) {
        h->late_us = 0; // place_audio has put that right
    }
    // How late the first is, place_audio says too.
    const int64_t step = h->until_us == AV_NOPTS_VALUE || pts < start_us ? 0 : pts - h->until_us;
    int64_t *calm = &h->calm_us[input];
    h->until_us = pts + dur;
    h->late_us += step;
    *calm = step < -HOLE_ALIKE_US ? 0 : FFMIN(*calm + dur, HOLE_CALM_US);
    return step > HOLE_LEAST_US && h->late_us > HOLE_LEAST_US && h->late_us <= HOLE_MOST_US && *calm == HOLE_CALM_US;
}

// Whether the last sound that was noted is as late as those that wait.
static int holes_alike(const holes_t *h) { return llabs(h->late_us - h->hole_us) <= HOLE_ALIKE_US; }

// Keeps `f`, which is blank then.
static int holes_keep(holes_t *h, AVFrame *f, int64_t pts, int64_t dur) {
    AVFrame **to = &h->waits[h->n];
    if (*to == NULL && (*to = av_frame_alloc()) == NULL) {
        return AVERROR(ENOMEM);
    }
    av_frame_move_ref(*to, f);
    h->pts[h->n] = pts;
    h->dur[h->n++] = dur;
    return 0;
}

// Whether as much waits as it takes to be sure.
static int holes_sure(const holes_t *h) {
    return h->n == HOLE_FRAMES || (h->n > 1 && h->pts[h->n - 1] + h->dur[h->n - 1] - h->pts[0] >= HOLE_SURE_US);
}

// Lets go of the first `n`, which are blank by now.
static void holes_drop(holes_t *h, int n) {
    for (int i = n; i < h->n; i++) {
        FFSWAP(AVFrame *, h->waits[i - n], h->waits[i]);
        h->pts[i - n] = h->pts[i];
        h->dur[i - n] = h->dur[i];
    }
    h->n -= n;
}
