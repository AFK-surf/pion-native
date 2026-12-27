// Tests of `pion_ffmpeg_crew.h`. A part of `pion_ffmpeg_test.c`, included once, behind its helpers and before the tests of
// `pion_ffmpeg_rgba.h`, which includes the crew too. The crew here is one of its own, beside that of the readers.

#include "pion_ffmpeg_threads.h"
#undef near // an empty word in windows.h, and a function of these tests
#undef far // one too, and a variable of some

// Whether `what` is `least` or more within `ms`.
static int comes_to(atomic_int *what, int least, int ms) {
    for (int64_t end = now_us() + (int64_t)ms * 1000; atomic_load(what) < least; sleep_us(50)) {
        if (now_us() > end) {
            return 0;
        }
    }
    return 1;
}
#define IN_TIME(what, least) CHECK(comes_to(what, least, 30000)) // a busy machine takes its time

// The system as this crew sees it: it gives no more than `g_crew_most` helpers, which are counted, and none of them ends
// before it may.
static atomic_int g_crew_most = 1 << 30, g_crew_there, g_crew_ending, g_crew_may_end = 1;
static int crew_start(pion_ffmpeg_thread_t *at, pion_ffmpeg_thread_main_t run, void *arg) {
    if (atomic_load(&g_crew_there) >= atomic_load(&g_crew_most)) {
        return 0;
    }
    atomic_fetch_add(&g_crew_there, 1);
    CHECK(pion_ffmpeg_thread_start(at, run, arg));
    return 1;
}
static void crew_end(pion_ffmpeg_thread_t t) {
    atomic_fetch_add(&g_crew_ending, 1);
    IN_TIME(&g_crew_may_end, 1);
    pion_ffmpeg_thread_join(t);
    atomic_fetch_sub(&g_crew_there, 1);
}
#define pion_ffmpeg_thread_start crew_start
#define pion_ffmpeg_thread_join crew_end
#include "pion_ffmpeg_crew.h"
#undef pion_ffmpeg_thread_start
#undef pion_ffmpeg_thread_join

// A share of `n` pieces, the first `want` of which wait for each other, so that as many threads have to be at it at once, and
// then for something else. The others look whether there is one thread too many.
typedef struct {
    int want, n;
    atomic_int threads; // that it got
    atomic_int *also; // or NULL
    int least;        // of `also`
    atomic_int came, inside, most;
    atomic_int done[32], by[CREW_MOST], busy[CREW_MOST];
} meeting_t;

static int plan_meeting(void *of, int threads) {
    meeting_t *m = of;
    atomic_store(&m->threads, threads);
    return m->n;
}

static void meet(void *of, int i, int who) {
    meeting_t *m = of;
    CHECK(who >= 0 && who < atomic_load(&m->threads));
    CHECK(atomic_fetch_add(&m->busy[who], 1) == 0); // the only one with this number
    const int inside = atomic_fetch_add(&m->inside, 1) + 1;
    for (int most = atomic_load(&m->most); inside > most && !atomic_compare_exchange_weak(&m->most, &most, inside);) {
    }
    atomic_fetch_add(&m->came, 1);
    if (i >= m->want) {
        comes_to(&m->inside, m->want + 1, 5);
    } else {
        IN_TIME(&m->came, m->want);
        if (m->also != NULL) {
            IN_TIME(m->also, m->least);
        }
    }
    atomic_fetch_add(&m->done[i], 1);
    atomic_fetch_add(&m->by[who], 1);
    atomic_fetch_sub(&m->inside, 1);
    atomic_fetch_sub(&m->busy[who], 1);
}

// Shares `n` pieces, each of which is done once when it comes back, and by as many threads at a time as meet there.
static void share_out(crew_t *c, int threads, int n, meeting_t *m) {
    m->n = n;
    crew_share(c, threads, plan_meeting, meet, m);
    EQ(atomic_load(&m->inside), 0);
    EQ(atomic_load(&m->most), m->want);
    for (int i = 0; i < 32; i++) {
        EQ(atomic_load(&m->done[i]), i < n);
    }
    for (int who = threads; who < CREW_MOST; who++) {
        EQ(atomic_load(&m->by[who]), 0);
    }
}

typedef struct {
    crew_t *c;
    int threads, n;
    meeting_t *m;
} sharing_t;

static void *share_main(void *arg) {
    sharing_t *s = arg;
    share_out(s->c, s->threads, s->n, s->m);
    return NULL;
}

// As many at one thing as were asked for, never more. One crew for all, there as long as somebody has joined it.
static void test_crew(void) {
    crew_t *c = crew_join(2), *all = crew_join(CREW_MOST + 5), *few = crew_join(2);
    CHECK(c != NULL && all == c && few == c && crew_join(1) == NULL && crew_join(0) == NULL);
    EQ(atomic_load(&g_crew_there), CREW_MOST - 1);
    crew_leave(&few);
    CHECK(few == NULL);
    crew_leave(&few); // of nobody
    static const int pieces[] = {1, 2, 3, 4, 5, 9};
    for (int threads = 1; threads <= CREW_MOST + 1; threads++) {
        for (size_t k = 0; k < FF_ARRAY_ELEMS(pieces); k++) {
            const int n = pieces[k];
            meeting_t m = {.want = FFMIN3(threads, n, CREW_MOST)}, alone = {.want = 1};
            share_out(c, threads, n, &m);
            EQ(atomic_load(&m.threads), FFMIN(threads, CREW_MOST));
            share_out(NULL, threads, n, &alone);
            EQ(atomic_load(&alone.threads), 1);
            EQ(atomic_load(&alone.by[0]), n);
        }
    }
    // Two shares of two threads: the helpers go past the one that has enough.
    meeting_t one = {.want = 2}, other = {.want = 2};
    one.also = &other.came;
    one.least = 2;
    sharing_t s = {c, 2, 2, &one};
    pthread_t t;
    CHECK(pthread_create(&t, NULL, share_main, &s) == 0);
    IN_TIME(&one.came, 2);
    share_out(all, 4, 2, &other); // half of the four
    CHECK(pthread_join(t, NULL) == 0);
    crew_leave(&c);
    EQ(atomic_load(&g_crew_there), CREW_MOST - 1); // there is still `all`
    crew_leave(&all);
    EQ(atomic_load(&g_crew_there), 0);
    CHECK(g_crew == NULL);
    printf("ok crew\n");
}

// Nobody waits for helpers that do not come: they are all in the middle of something else, or the system gives none, or
// not as many as were asked for.
static void test_crew_alone(void) {
    crew_t *c = crew_join(CREW_MOST);
    atomic_int over = 0;
    meeting_t busy = {.want = CREW_MOST, .also = &over, .least = 1}, own = {.want = 1};
    sharing_t s = {c, CREW_MOST, CREW_MOST, &busy};
    pthread_t t;
    CHECK(c != NULL && pthread_create(&t, NULL, share_main, &s) == 0);
    IN_TIME(&busy.came, CREW_MOST);
    share_out(c, CREW_MOST, 6, &own);
    EQ(atomic_load(&own.by[0]), 6);
    atomic_store(&over, 1);
    CHECK(pthread_join(t, NULL) == 0);
    crew_leave(&c);
    for (int most = 0; most < CREW_MOST; most++) {
        atomic_store(&g_crew_most, most);
        c = crew_join(CREW_MOST);
        CHECK(c != NULL);
        EQ(atomic_load(&g_crew_there), most);
        meeting_t some = {.want = most + 1}, all = {.want = CREW_MOST};
        share_out(c, CREW_MOST, 8, &some);
        atomic_store(&g_crew_most, 1 << 30);
        crew_t *later = crew_join(CREW_MOST); // brings those that were missing, for the first one too
        CHECK(later == c);
        EQ(atomic_load(&g_crew_there), CREW_MOST - 1);
        share_out(c, CREW_MOST, 8, &all);
        crew_leave(&c);
        crew_leave(&later);
        EQ(atomic_load(&g_crew_there), 0);
    }
    printf("ok crew alone\n");
}

// Those that share something at the same time have a part of the threads each, and so has who comes soon after them.
static void test_crew_parts(void) {
    enum { MANY = CREW_MOST + 2 };
    for (int many = 2; many <= MANY; many++) {
        crew_t *c = crew_join(CREW_MOST);
        CHECK(c != NULL);
        atomic_int over = 0;
        meeting_t m[MANY];
        sharing_t s[MANY];
        pthread_t t[MANY];
        for (int i = 0; i < many; i++) { // the first one has all threads, the others nothing that could be shared
            m[i] = (meeting_t){.want = i == 0 ? CREW_MOST : 1, .also = &over, .least = 1};
            s[i] = (sharing_t){c, CREW_MOST, i == 0 ? 8 : 1, &m[i]};
            CHECK(pthread_create(&t[i], NULL, share_main, &s[i]) == 0);
            IN_TIME(&m[i].came, m[i].want);
            EQ(atomic_load(&m[i].threads), FFMAX(CREW_MOST / (i + 1), 1));
        }
        atomic_store(&over, 1);
        for (int i = 0; i < many; i++) {
            CHECK(pthread_join(t[i], NULL) == 0);
        }
        for (int i = many; i <= 2 * CREW_LATELY; i++) { // one after the other now, which is known only in the end
            meeting_t one = {.want = i < 2 * CREW_LATELY ? FFMAX(CREW_MOST / many, 1) : CREW_MOST};
            share_out(c, CREW_MOST, 8, &one);
            EQ(atomic_load(&one.threads), one.want);
        }
        crew_leave(&c);
        EQ(atomic_load(&g_crew_there), 0);
    }
    printf("ok crew parts\n");
}

static void *crew_left(void *arg) {
    crew_leave(arg);
    return NULL;
}

// The last one leaves while somebody else joins, who neither waits for that end nor gets one of those that end.
static void test_crew_ends(void) {
    crew_t *old = crew_join(CREW_MOST);
    atomic_store(&g_crew_ending, 0);
    atomic_store(&g_crew_may_end, 0);
    pthread_t t;
    CHECK(old != NULL && pthread_create(&t, NULL, crew_left, &old) == 0);
    IN_TIME(&g_crew_ending, 1);
    crew_t *c = crew_join(CREW_MOST);
    CHECK(c != NULL);
    EQ(atomic_load(&g_crew_there), 2 * (CREW_MOST - 1));
    meeting_t m = {.want = CREW_MOST}, after = {.want = CREW_MOST};
    share_out(c, CREW_MOST, 8, &m);
    atomic_store(&g_crew_may_end, 1);
    CHECK(pthread_join(t, NULL) == 0 && old == NULL);
    EQ(atomic_load(&g_crew_there), CREW_MOST - 1);
    share_out(c, CREW_MOST, 8, &after);
#if !defined(_WIN32) // nobody shares anything: they sleep
    struct rusage a, b;
    CHECK(getrusage(RUSAGE_SELF, &a) == 0);
    sleep_ms(100);
    CHECK(getrusage(RUSAGE_SELF, &b) == 0);
    CHECK((b.ru_utime.tv_sec - a.ru_utime.tv_sec) * 1000000LL + b.ru_utime.tv_usec - a.ru_utime.tv_usec < 50000);
#endif
    crew_leave(&c);
    EQ(atomic_load(&g_crew_there), 0);
    printf("ok crew ends\n");
}

typedef struct {
    int n, done[12], by[CREW_MOST];
} noted_t; // written without locks, so that ThreadSanitizer sees who may read it

static int plan_note(void *of, int threads) {
    CHECK(threads >= 1 && threads <= CREW_MOST);
    return ((noted_t *)of)->n;
}

static void note(void *of, int i, int who) {
    noted_t *n = of;
    n->done[i]++;
    n->by[who]++;
}

static void *come_and_go(void *arg) {
    unsigned dice = *(unsigned *)arg;
    for (int round = 0; round < (WITH_TSAN ? 100 : 400); round++) {
        dice = dice * 1664525u + 1013904223u;
        const int threads = 1 + (int)(dice >> 8) % CREW_MOST, n = (int)(dice >> 16) % 13;
        crew_t *c = crew_join(threads);
        for (int k = 0; k < 3; k++) {
            noted_t seen = {.n = n};
            int all = 0;
            crew_share(c, threads, plan_note, note, &seen);
            for (int i = 0; i < 12; i++) {
                EQ(seen.done[i], i < n);
            }
            for (int who = 0; who < CREW_MOST; who++) {
                all += seen.by[who];
            }
            EQ(all, n);
        }
        crew_leave(&c);
    }
    return NULL;
}

// Several that come, share and go at once.
static void test_crew_races(void) {
    enum { MANY = 6 };
    pthread_t t[MANY];
    unsigned dice[MANY];
    for (int i = 0; i < MANY; i++) {
        dice[i] = (unsigned)i * 7919u;
        CHECK(pthread_create(&t[i], NULL, come_and_go, &dice[i]) == 0);
    }
    for (int i = 0; i < MANY; i++) {
        CHECK(pthread_join(t[i], NULL) == 0);
    }
    EQ(atomic_load(&g_crew_there), 0);
    CHECK(g_crew == NULL);
    printf("ok crew races\n");
}
