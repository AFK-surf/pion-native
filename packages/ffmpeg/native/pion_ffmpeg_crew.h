// Threads that help with one thing that falls into pieces, such as a large picture. A part of `pion_ffmpeg.c`.
//
// There is one crew in the program, of `CREW_MOST` - 1 threads at most, however many films it reads. It is there as long as
// somebody has joined it, and asleep while nobody shares anything. Those that share things at the same time get a part of
// the threads each, and with as many of them as threads, nobody has help: every processor has enough to do then, and what
// helps with one film is only missing at another.
//
// Nobody depends on it. Whoever shares a thing does the pieces too, from the first one on, and at the end waits only for
// helpers that are in the middle of one. So it is never done later than without them, be they busy with somebody else's
// things, or not there at all since the system gives no thread.

#ifndef PION_FFMPEG_CREW_H
#define PION_FFMPEG_CREW_H

#include "pion_ffmpeg_threads.h"

#if defined(__EMSCRIPTEN__) // no threads
#define CREW_MOST 1
#else
#define CREW_MOST 4 // threads at one thing, the one that shares it among them
#endif
#define CREW_LATELY 16 // shares: how many there were at a time is known from the last ones, so many or up to twice as many

// Says into how many pieces it falls when so many threads do it. It must not wait for anything.
typedef int (*crew_plan_t)(void *of, int threads);
// Does the piece `i`. No two threads have the same `who`, which is less than the number of threads in the plan.
typedef void (*crew_piece_t)(void *of, int i, int who);

typedef struct crew_share {
    crew_piece_t piece;
    void *of;
    int n;      // pieces
    int next;   // the one that comes next, or `n` and more; atomic
    int room;   // so many more may help
    int helped; // so many did
    int inside; // so many are at it
    struct crew_share *behind;
} crew_share_t;

static void crew_work(crew_share_t *s, int who) {
    for (int i; (i = __atomic_fetch_add(&s->next, 1, __ATOMIC_RELAXED)) < s->n;) {
        s->piece(s->of, i, who);
    }
}

#if defined(__EMSCRIPTEN__)
typedef struct crew crew_t; // there is never one
static inline crew_t *crew_join(int threads) {
    (void)threads;
    return NULL;
}
static inline void crew_leave(crew_t **at) { *at = NULL; }
static inline void crew_share(crew_t *c, int threads, crew_plan_t plan, crew_piece_t piece, void *of) {
    (void)c;
    (void)threads;
    crew_share_t s = {.piece = piece, .of = of, .n = plan(of, 1)};
    crew_work(&s, 0);
}
#else
typedef struct crew {
    pion_ffmpeg_lock_t lock; // a leaf
    pion_ffmpeg_cond_t come; // there is something to do, or it is over
    pion_ffmpeg_cond_t gone; // nobody is inside a share any more
    crew_share_t *first;
    int over;
    int sharing;      // so many do so now
    int shares;       // the last ones, up to `CREW_LATELY`
    int most, before; // at a time, in these and in the `CREW_LATELY` before them
    int users, n;     // under `g_crew_lock`
    pion_ffmpeg_thread_t at[CREW_MOST - 1];
} crew_t;

static pion_ffmpeg_lock_t g_crew_lock = PION_FFMPEG_LOCK_INIT;
static crew_t *g_crew;

static PION_FFMPEG_THREAD(crew_main) {
    crew_t *c = arg;
    pion_ffmpeg_lock(&c->lock);
    for (;;) {
        crew_share_t *s = c->first;
        while (s != NULL && (s->room <= 0 || __atomic_load_n(&s->next, __ATOMIC_RELAXED) >= s->n)) {
            s = s->behind;
        }
        if (s != NULL) {
            int who = ++s->helped;
            s->room--;
            s->inside++;
            pion_ffmpeg_unlock(&c->lock);
            crew_work(s, who);
            pion_ffmpeg_lock(&c->lock);
            if (--s->inside == 0) {
                pion_ffmpeg_cond_broadcast(&c->gone);
            }
        } else if (c->over) {
            break;
        } else {
            pion_ffmpeg_cond_wait(&c->come, &c->lock);
        }
    }
    pion_ffmpeg_unlock(&c->lock);
    return 0;
}

// The crew, with helpers for `threads` at one thing, as far as the system gives them; to be left with `crew_leave`. NULL:
// nobody is to help, or there is no memory.
static crew_t *crew_join(int threads) {
    if (threads < 2) {
        return NULL;
    }
    pion_ffmpeg_lock(&g_crew_lock);
    crew_t *c = g_crew;
    if (c == NULL && (c = calloc(1, sizeof(*c))) != NULL) {
        int lock = pion_ffmpeg_lock_init(&c->lock), come = pion_ffmpeg_cond_init(&c->come);
        if (lock && come && pion_ffmpeg_cond_init(&c->gone)) {
            g_crew = c;
        } else {
            if (come) {
                pion_ffmpeg_cond_free(&c->come);
            }
            if (lock) {
                pion_ffmpeg_lock_free(&c->lock);
            }
            free(c);
            c = NULL;
        }
    }
    if (c != NULL) {
        c->users++;
        while (c->n < FFMIN(threads, CREW_MOST) - 1 && pion_ffmpeg_thread_start(&c->at[c->n], crew_main, c)) {
            c->n++;
        }
    }
    pion_ffmpeg_unlock(&g_crew_lock);
    return c;
}

// The last one that leaves ends its threads. Whoever joins meanwhile gets another crew.
static void crew_leave(crew_t **at) {
    crew_t *c = *at;
    *at = NULL;
    if (c == NULL) {
        return;
    }
    pion_ffmpeg_lock(&g_crew_lock);
    int last = --c->users == 0;
    if (last) {
        g_crew = NULL;
    }
    pion_ffmpeg_unlock(&g_crew_lock);
    if (!last) {
        return;
    }
    pion_ffmpeg_lock(&c->lock);
    c->over = 1;
    pion_ffmpeg_cond_broadcast(&c->come);
    pion_ffmpeg_unlock(&c->lock);
    for (int i = 0; i < c->n; i++) {
        pion_ffmpeg_thread_join(c->at[i]);
    }
    pion_ffmpeg_cond_free(&c->gone);
    pion_ffmpeg_cond_free(&c->come);
    pion_ffmpeg_lock_free(&c->lock);
    free(c);
}

// How many of `threads` one of those has that share something now, itself among them. Under `lock`.
static int crew_part(crew_t *c, int threads) {
    if (c->shares++ == CREW_LATELY) {
        c->before = c->most;
        c->most = 0;
        c->shares = 1;
    }
    c->most = FFMAX(c->most, c->sharing);
    return FFMAX(threads / FFMAX(c->most, c->before), 1);
}

// Has `piece` do every piece of a thing, by at most `threads` threads at a time, this one among them, or by fewer when others
// share something too. All is done when it comes back.
static void crew_share(crew_t *c, int threads, crew_plan_t plan, crew_piece_t piece, void *of) {
    crew_share_t s = {.piece = piece, .of = of};
    if (c == NULL || threads < 2) {
        s.n = plan(of, 1);
        crew_work(&s, 0);
        return;
    }
    crew_share_t **at = &c->first;
    pion_ffmpeg_lock(&c->lock);
    c->sharing++;
    threads = crew_part(c, FFMIN(threads, CREW_MOST));
    s.n = plan(of, threads);
    s.room = FFMIN(threads, s.n) - 1;
    while (*at != NULL) {
        at = &(*at)->behind;
    }
    *at = &s;
    if (s.room > 0) {
        pion_ffmpeg_cond_broadcast(&c->come);
    }
    pion_ffmpeg_unlock(&c->lock);
    crew_work(&s, 0);
    pion_ffmpeg_lock(&c->lock);
    c->sharing--;
    for (at = &c->first; *at != &s;) {
        at = &(*at)->behind;
    }
    *at = s.behind;
    while (s.inside > 0) {
        pion_ffmpeg_cond_wait(&c->gone, &c->lock);
    }
    pion_ffmpeg_unlock(&c->lock);
}
#endif

#endif
