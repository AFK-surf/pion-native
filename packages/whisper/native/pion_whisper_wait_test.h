// The tests of `pion_whisper_wait.h`, a part of `pion_whisper_test.c`: threads that take steps together as those of ggml
// do.

static void wait_point(int at);
#define PW_POINT wait_point
#include "pion_whisper_wait.h"

// Whoever is not woken waits for ever, and with it the whole test. So another thread sees whether it goes on.
static atomic_int g_wait_moves, g_wait_over;
static TH_RET wait_watch(void *p) {
    (void)p;
    for (int still = 0, last = 0; !atomic_load(&g_wait_over); still++) {
        const int moves = atomic_load(&g_wait_moves);
        if (moves != last) {
            last = moves;
            still = 0;
        } else if (still == 200) {
            fprintf(stderr, "FAIL: threads have waited for each other for 10 s\n");
            fflush(NULL);
            _Exit(1);
        }
        sleep_ms(50);
    }
    return 0;
}
static void wait_moves(void) { atomic_fetch_add_explicit(&g_wait_moves, 1, memory_order_relaxed); }

static int64_t cpu_ms(void) { // what the program used of the processors
#if defined(_WIN32)
    FILETIME t[4];
    GetProcessTimes(GetCurrentProcess(), &t[0], &t[1], &t[2], &t[3]);
    return (int64_t)((((uint64_t)t[2].dwHighDateTime + t[3].dwHighDateTime) << 32) + t[2].dwLowDateTime + t[3].dwLowDateTime) / 10000;
#else
    struct timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
#endif
}

// Who waits for long takes no time from the others.
static TH_RET wait_long(void *p) {
    for (int i = 0; i < 10; i++) {
        pw_gate_pass(p, 4);
    }
    return 0;
}
static void test_wait_sleeps(void) {
    static pw_gate g;
    th_t t[3];
    pw_gate_init(&g);
    const int64_t before = cpu_ms();
    for (int i = 0; i < 3; i++) {
        t[i] = th_start(wait_long, &g);
    }
    for (int i = 0; i < 10; i++) {
        sleep_ms(30);
        pw_gate_pass(&g, 4);
    }
    for (int i = 0; i < 3; i++) {
        th_join(t[i]);
    }
    pw_gate_drop(&g);
    const int64_t used = cpu_ms() - before; // 900 when they turn
    if (used > 200) {
        fprintf(stderr, "%d ms\n", (int)used);
    }
    CHECK(used <= 200);
}

// Two threads, and every order at the points where they may get into each other's way: one is held at a point until the
// other has come to its own, for 50 ms at most, since not every order is possible.
#define THROUGH 7 // who comes last has passed the gate
static struct {
    pw_gate gate;
    int until[THROUGH + 1]; // the point the other one has to come to first, 0: nobody is held here
    atomic_int on, seen[THROUGH + 1];
} g_order;

static void order_point(int at) {
    const int until = g_order.until[at];
    atomic_store(&g_order.seen[at], 1);
    if (until != 0) {
        for (const int64_t end = pw_now_us() + 50000; !atomic_load(&g_order.seen[until]) && pw_now_us() < end;) {
            sleep_ms(0);
        }
    }
}
static TH_RET order_first(void *p) {
    (void)p;
    pw_gate_pass(&g_order.gate, 2);
    pw_gate_pass(&g_order.gate, 2); // the gate is as good as new
    return 0;
}
// The first one goes on from `held` once the last one is at `comes`, which goes on once the first one is at `waits`.
static void order_run(int held, int comes, int waits) {
    memset(&g_order, 0, sizeof g_order);
    pw_gate_init(&g_order.gate);
    g_order.until[held] = comes;
    g_order.until[comes] = waits;
    atomic_store(&g_order.on, 1);
    const th_t first = th_start(order_first, NULL);
    while (!atomic_load(&g_order.seen[held])) {
        sleep_ms(0);
    }
    pw_gate_pass(&g_order.gate, 2);
    order_point(THROUGH);
    pw_gate_pass(&g_order.gate, 2);
    th_join(first);
    pw_gate_drop(&g_order.gate);
    atomic_store(&g_order.on, 0);
    wait_moves();
}
static void test_wait_orders(void) {
    for (int waits = 1; waits <= 3; waits++) {
        for (int comes = 4; comes <= THROUGH; comes++) {
            order_run(waits, comes, 0);
        }
        order_run(1, 4, waits);
        order_run(1, 5, waits);
    }
}

// Pools of threads, more than there are processors, another number of them each time, and every third pool called off. The
// first thread is the caller, as in ggml, where a pool lives for one piece of work.
#define CROWD 64
typedef struct {
    pw_gate gate;
    int threads, steps, stop_at; // stop_at: after that step the first one calls it off
    int stop, done[CROWD];       // no atomics: the gate alone puts these in order, and TSan sees if it does not
    atomic_int wrong;
} crowd_t;
typedef struct {
    crowd_t *crowd;
    int at;
    uint32_t seed;
} member_t;

static uint32_t crowd_rnd(uint32_t *s) {
    *s ^= *s << 13;
    *s ^= *s >> 17;
    *s ^= *s << 5;
    return *s;
}
static void turn_for(uint32_t us) {
    for (const int64_t until = pw_now_us() + us; pw_now_us() < until;) {
        pw_relax();
    }
}
static void wait_point(int at) {
    static _Thread_local uint32_t seed;
    if (atomic_load_explicit(&g_order.on, memory_order_relaxed)) {
        order_point(at);
        return;
    }
    if (seed == 0) {
        seed = (uint32_t)(uintptr_t)&seed | 1;
    }
    if (crowd_rnd(&seed) % 8 == 0) {
        turn_for(crowd_rnd(&seed) % 64);
    }
}

static void crowd_work(member_t *m) {
    crowd_t *c = m->crowd;
    int stop = 0;
    for (int step = 1; step <= c->steps && !stop; step++) {
        turn_for(crowd_rnd(&m->seed) % (2 * PW_TURN_US)); // so that the last one often comes when others go to sleep
        c->done[m->at] = step;
        if (m->at == 0) {
            wait_moves();
            if (step == c->stop_at) {
                c->stop = 1;
            }
        }
        pw_gate_pass(&c->gate, c->threads);
        for (int i = 0; i < c->threads; i++) {
            if (c->done[i] != step) {
                atomic_fetch_add(&c->wrong, 1);
            }
        }
        stop = c->stop;
        pw_gate_pass(&c->gate, c->threads);
    }
}
static TH_RET crowd_main(void *p) {
    crowd_work(p);
    return 0;
}
static int crowd_run(int threads, int steps, int stop_at, uint32_t seed) {
    static crowd_t c;
    member_t m[CROWD];
    th_t t[CROWD];
    memset(&c, 0, sizeof c);
    pw_gate_init(&c.gate);
    c.threads = threads, c.steps = steps, c.stop_at = stop_at;
    for (int i = 0; i < threads; i++) {
        m[i] = (member_t){&c, i, seed + (uint32_t)i * 7919 + 1};
        if (i > 0) {
            t[i] = th_start(crowd_main, &m[i]);
        }
    }
    crowd_work(&m[0]);
    for (int i = 1; i < threads; i++) {
        th_join(t[i]);
    }
    pw_gate_drop(&c.gate);
    return atomic_load(&c.wrong) + (c.done[threads - 1] != (stop_at > 0 ? stop_at : steps));
}
static int processors(void) {
#if defined(_WIN32)
    SYSTEM_INFO i;
    GetSystemInfo(&i);
    return (int)i.dwNumberOfProcessors;
#else
    return (int)sysconf(_SC_NPROCESSORS_ONLN);
#endif
}
static void test_wait_crowd(void) {
    const int n = processors() * 2, most = n < 8 ? 8 : n > CROWD ? CROWD : n;
    uint32_t seed = 20261226;
    for (int i = 0; i < 300; i++) {
        const int threads = 2 + (int)(crowd_rnd(&seed) % (uint32_t)(most - 1)), steps = 1 + (int)(crowd_rnd(&seed) % 8);
        EQ(crowd_run(threads, steps, i % 3 == 0 ? 1 + (int)(crowd_rnd(&seed) % (uint32_t)steps) : 0, seed), 0);
    }
}

static void test_wait(void) {
    const th_t watch = th_start(wait_watch, NULL);
    test_wait_sleeps();
    test_wait_orders();
    test_wait_crowd();
    atomic_store(&g_wait_over, 1);
    th_join(watch);
}
