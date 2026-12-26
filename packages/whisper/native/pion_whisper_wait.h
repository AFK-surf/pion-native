// How the engine's threads wait for each other.
//
// whisper.cpp shares each step of its work out among its threads, and at the end of a step, 75,000 times in a minute of
// sound, all wait for the last one. ggml lets them turn in place until it is there. When there are more threads than
// processors, it may be the very one that has none, since the others turn on them: four recordings at once with four
// threads each took 270 s on 8 cores. Here a thread turns for a moment, then it sleeps, and the last one wakes those
// who do: 10 s.
//
// `engine/wait.patch` puts this in the place of ggml's own. The tests are in `pion_whisper_wait_test.h`.

#ifndef PION_WHISPER_WAIT_H
#define PION_WHISPER_WAIT_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#if defined(_WIN32)
#include <windows.h>
typedef SRWLOCK pw_lock;
typedef CONDITION_VARIABLE pw_cond;
#define pw_lock_init(l) InitializeSRWLock(l)
#define pw_lock_drop(l) ((void)(l))
#define pw_lock_take(l) AcquireSRWLockExclusive(l)
#define pw_lock_give(l) ReleaseSRWLockExclusive(l)
#define pw_cond_init(c) InitializeConditionVariable(c)
#define pw_cond_drop(c) ((void)(c))
#define pw_cond_wait(c, l) SleepConditionVariableSRW(c, l, INFINITE, 0)
#define pw_cond_wake(c) WakeAllConditionVariable(c)
static inline int64_t pw_now_us(void) {
    LARGE_INTEGER t, second;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&second);
    return t.QuadPart / second.QuadPart * 1000000 + t.QuadPart % second.QuadPart * 1000000 / second.QuadPart;
}
#else
#include <pthread.h>
#include <time.h>
typedef pthread_mutex_t pw_lock;
typedef pthread_cond_t pw_cond;
#define pw_lock_init(l) pthread_mutex_init(l, NULL)
#define pw_lock_drop(l) pthread_mutex_destroy(l)
#define pw_lock_take(l) pthread_mutex_lock(l)
#define pw_lock_give(l) pthread_mutex_unlock(l)
#define pw_cond_init(c) pthread_cond_init(c, NULL)
#define pw_cond_drop(c) pthread_cond_destroy(c)
#define pw_cond_wait(c, l) pthread_cond_wait(c, l)
#define pw_cond_wake(c) pthread_cond_broadcast(c)
static inline int64_t pw_now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}
#endif

// Where two threads may get into each other's way, 1 to 3 who waits, 4 to 6 who comes last. The tests hold them there.
#if !defined(PW_POINT)
#define PW_POINT(at) ((void)0)
#endif

static inline void pw_relax(void) {
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#endif
}

// How long a thread turns before it sleeps, in microseconds: with 5, one job on an idle machine was 1.7 % slower than
// when its threads turned for ever; with 20, eight jobs of four threads each on eight cores took 1.33 times the
// processor time of the work itself.
#define PW_TURN_US 10

typedef struct {
    int turns;
    int64_t until; // 0: it did not look at the clock yet
} pw_wait;

// Turns once. False when it is time to sleep.
static inline bool pw_turn(pw_wait *w) {
    pw_relax();
    if (++w->turns % 32 != 0) { // to look at the clock takes longer than to turn
        return true;
    }
    const int64_t now = pw_now_us();
    if (w->until == 0) {
        w->until = now + PW_TURN_US;
    }
    return now < w->until;
}

// Where the threads of one pool end a step together.
typedef struct {
    _Alignas(64) atomic_int here;  // how many have come
    _Alignas(64) atomic_int steps; // how many steps are over
    atomic_int asleep;
    pw_lock lock;
    pw_cond over;
} pw_gate;

static inline void pw_gate_init(pw_gate *g) {
    atomic_init(&g->here, 0);
    atomic_init(&g->steps, 0);
    atomic_init(&g->asleep, 0);
    pw_lock_init(&g->lock);
    pw_cond_init(&g->over);
}

static inline void pw_gate_drop(pw_gate *g) {
    pw_lock_drop(&g->lock);
    pw_cond_drop(&g->over);
}

// Comes back once all `threads` have called it. What each wrote before that, all can read after it.
static inline void pw_gate_pass(pw_gate *g, int threads) {
    const int step = atomic_load_explicit(&g->steps, memory_order_relaxed);
    if (atomic_fetch_add_explicit(&g->here, 1, memory_order_seq_cst) == threads - 1) {
        atomic_store_explicit(&g->here, 0, memory_order_relaxed);
        PW_POINT(4);
        atomic_fetch_add_explicit(&g->steps, 1, memory_order_seq_cst);
        PW_POINT(5);
        // Either this sees who sleeps, or who is about to sleep sees that the step is over: each writes first and then
        // reads. Whoever counted itself in `asleep` holds the lock until it sleeps.
        if (atomic_load_explicit(&g->asleep, memory_order_seq_cst) != 0) {
            PW_POINT(6);
            pw_lock_take(&g->lock);
            pw_cond_wake(&g->over);
            pw_lock_give(&g->lock);
        }
        return;
    }
    pw_wait w = {0};
    while (atomic_load_explicit(&g->steps, memory_order_acquire) == step) {
        if (pw_turn(&w)) {
            continue;
        }
        PW_POINT(1);
        pw_lock_take(&g->lock);
        atomic_fetch_add_explicit(&g->asleep, 1, memory_order_seq_cst);
        PW_POINT(2);
        while (atomic_load_explicit(&g->steps, memory_order_seq_cst) == step) {
            PW_POINT(3);
            pw_cond_wait(&g->over, &g->lock);
        }
        atomic_fetch_sub_explicit(&g->asleep, 1, memory_order_relaxed);
        pw_lock_give(&g->lock);
        return;
    }
}

#endif
