// Times of devices: a part of pion_ffmpeg.c, included once. Numbers only, no FFmpeg call and no clock of its own, so
// that a test can run ten minutes in no time.
//
// Every device has a clock of its own. `clock_map` puts what it says on the one clock that nobody sets (`now_us`);
// `pace_t` then keeps the sound on that clock. The times of single packets are off by milliseconds, so what counts is a
// line through many of them, whose slope is by how much the device's clock is wrong (`pace_hear`). The sound is
// stretched by that, and what is still left is made good slowly (`pace_ratio`), or nobody could bear to listen.
#ifndef PION_FFMPEG_CLOCK_H
#define PION_FFMPEG_CLOCK_H

#include <math.h>
#include <stdint.h>

enum {
    CLOCK_MONO = 0, // that of `now_us`
    CLOCK_REAL = 1, // the time of day, which somebody may set
    CLOCK_HOST = 2, // Apple's host time, which stands still while the machine sleeps
    CLOCK_OWN = 3,  // any other: known only by when its packets came
};

#define CLOCK_WINDOWS 4 // of CLOCK_WINDOW_US each: the least delay among them counts
#define CLOCK_WINDOW_US INT64_C(1250000)
#define CLOCK_JUMP_US INT64_C(50000)
#define CLOCK_SURE_US INT64_C(1000000) // so long times have to agree ..
#define CLOCK_AGREE_US INT64_C(50000)  // .. to within this, before the delay between them and the packets is known
#define CLOCK_TAU 800                  // packets that the delay is averaged over

typedef struct clock_map {
    int kind;
    int started;
    int64_t offset; // of the other clock to ours, as last seen

    // Of `CLOCK_OWN`.
    int64_t least[CLOCK_WINDOWS]; // by how much packets came after their time, at least, in each window
    int64_t window;               // the number of the current one

    // Of one whose times are averaged.
    int by_arrival; // the clock was set, and from then on only when a packet came counts
    int known;      // how long a packet is on its way, `delay_us`
    double delay_us;
    int64_t since, low, high; // before it is known: from when on the times agree, and the delays seen
    int64_t n;
} clock_map_t;

static int64_t clock_least(clock_map_t *m, int64_t late, int64_t now) {
    int64_t w = now / CLOCK_WINDOW_US;
    if (!m->started || w - m->window >= CLOCK_WINDOWS) {
        for (int i = 0; i < CLOCK_WINDOWS; i++) {
            m->least[i] = INT64_MAX;
        }
    } else {
        for (int64_t i = m->window + 1; i <= w; i++) {
            m->least[i % CLOCK_WINDOWS] = INT64_MAX;
        }
    }
    m->window = w;
    if (late < m->least[w % CLOCK_WINDOWS]) {
        m->least[w % CLOCK_WINDOWS] = late;
    }
    int64_t least = INT64_MAX;
    for (int i = 0; i < CLOCK_WINDOWS; i++) {
        least = m->least[i] < least ? m->least[i] : least;
    }
    return least;
}

// Learns how long packets are on their way, from one that came `late` after its time. Averaged times are wrong at
// first and after somebody set the clock, by up to hours, but never by the same for a second.
static void clock_learn(clock_map_t *m, int64_t late, int64_t now) {
    if (m->known) {
        double off = (double)late - m->delay_us;
        off = off > CLOCK_AGREE_US ? CLOCK_AGREE_US : off < -CLOCK_AGREE_US ? -CLOCK_AGREE_US : off;
        m->n += m->n < CLOCK_TAU;
        m->delay_us += off / (double)m->n;
        return;
    }
    m->low = m->n > 0 && m->low < late ? m->low : late;
    m->high = m->n > 0 && m->high > late ? m->high : late;
    if (m->n == 0 || m->high - m->low > CLOCK_AGREE_US) {
        m->n = 0;
        m->since = now;
        m->low = m->high = late;
        m->delay_us = 0;
    }
    m->delay_us += ((double)late - m->delay_us) / (double)++m->n;
    m->known = now - m->since >= CLOCK_SURE_US;
}

// When something happened, by our clock. `said` is the device's word, `now` ours when the packet came, and `other`
// what the clock of the device's kind showed at that moment. FFmpeg averages the time of day for some devices, so
// after somebody set it, or the machine slept, their word is worth nothing for seconds: `averaged` says that this is
// such a one. Then what counts is when the packet came, less the delay known by then. Was it not known yet, it is
// learned from what the device says once that agrees with itself again, and is taken for nothing until then.
static int64_t clock_to_mono(clock_map_t *m, int64_t said, int64_t now, int64_t other, int averaged) {
    int64_t t = said;
    if (m->kind == CLOCK_REAL || m->kind == CLOCK_HOST) {
        int64_t offset = other - now, was = m->offset;
        int jumped = m->started && (offset - was > CLOCK_JUMP_US || offset - was < -CLOCK_JUMP_US);
        m->offset = offset;
        t = said - offset;
        if (averaged) {
            if (jumped) {
                m->by_arrival = 1;
                m->n = m->known ? m->n : 0;
            }
            if (!m->by_arrival || !m->known) {
                clock_learn(m, now - t, now);
            }
            if (m->by_arrival) {
                t = now - (m->known ? (int64_t)m->delay_us : 0);
            }
        } else if (jumped && llabs(now - (said - was)) < llabs(now - t)) {
            t = said - was; // it was on its way while the clock was set
        }
    } else if (m->kind == CLOCK_OWN) {
        t = said + clock_least(m, now - said, now);
    }
    m->started = 1;
    return t;
}

#define PACE_LEARN_US 40e6 // how long it takes to learn how wrong a clock is
#define PACE_MEND_US 10e6  // how long making good a difference takes
#define PACE_MOST 0.0007   // the most by which sound is stretched or squeezed for that
#define PACE_DRIFT 0.002   // more than any clock is wrong
#define PACE_HARD_US 100e3 // a hole or too much, not a clock that is a little off, if PACE_SURE packets say so ..
#define PACE_SURE 3
#define PACE_FIRM_US 25e3 // .. and from here on if all do, for PACE_FIRM_FOR_US
#define PACE_FIRM_FOR_US 500e3

typedef struct pace {
    int started;
    double came_us;  // where the sound that came would end if the device's clock were right
    double ahead_us; // by how much its time is later than that, averaged
    double drift;    // by how much that grows, as a share
    double seen_us;
    double late_us; // by how much the sound given lies before (+) or behind (-) its time, averaged
    // Packets in a row that were far off to the same side: how many, what they said or the sum of it, how long.
    int odd;
    double odd_us[PACE_SURE];
    int firm;
    double firm_us, firm_for_us;
} pace_t;

static double pace_within(double x, double most) { return x > most ? most : x < -most ? -most : x; }

// A packet of `dur_us` came whose first sample belongs to `at_us`, and would lie at `given_us` by the samples given so
// far. `lost_us` of sound before it did come, but was let go. Returns how much is missing (+) or too much (-), to be
// made good at once with silence or a cut; mostly 0.
static double pace_hear(pace_t *p, double at_us, double given_us, double dur_us, double lost_us) {
    double off = at_us - given_us, by = 0;
    if (!p->started) {
        *p = (pace_t){.started = 1, .came_us = at_us};
        lost_us = 0;
    }
    p->came_us += lost_us;
    int side = off > 0 ? 1 : -1;
    if (off * side < PACE_HARD_US) {
        p->odd = 0;
    } else {
        p->odd = p->odd * side > 0 ? p->odd + side : side;
        double *o = p->odd_us;
        o[abs(p->odd) - 1] = off;
        // The one in the middle, whatever a single one says.
        by = abs(p->odd) == PACE_SURE ? fmax(fmin(o[0], o[1]), fmin(fmax(o[0], o[1]), o[2])) : 0;
    }
    if (off * side < PACE_FIRM_US) {
        p->firm = 0;
    } else {
        int more = p->firm * side > 0;
        p->firm = more ? p->firm + side : side;
        p->firm_us = more ? p->firm_us + off : off;
        p->firm_for_us = more ? p->firm_for_us + dur_us : dur_us;
        if (by == 0 && abs(p->firm) >= PACE_SURE && p->firm_for_us >= PACE_FIRM_FOR_US) {
            by = p->firm_us / abs(p->firm);
        }
    }
    p->seen_us += lost_us + dur_us;
    if (by != 0) {
        p->ahead_us = given_us + by - p->came_us;
        p->odd = p->firm = 0;
    } else {
        // At first the mean of all, then a filter of the second order. One packet that is far off says little.
        double wrong = pace_within(at_us - p->came_us - p->ahead_us, PACE_FIRM_US);
        double share = dur_us / PACE_LEARN_US, first = dur_us / p->seen_us;
        p->ahead_us += wrong * fmin(fmax(2 * share, first), 1);
        p->drift = pace_within(p->drift + wrong * share / PACE_LEARN_US, PACE_DRIFT);
    }
    p->late_us = p->came_us + p->ahead_us - given_us - by;
    p->came_us += dur_us;
    p->ahead_us += p->drift * dur_us;
    return by;
}

// How much longer (+) or shorter (-) the next sound is to be made, as a share of its length.
static double pace_ratio(const pace_t *p) { return p->drift + pace_within(p->late_us / PACE_MEND_US, PACE_MOST); }

#endif
