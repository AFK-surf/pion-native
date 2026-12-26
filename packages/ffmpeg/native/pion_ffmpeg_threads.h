// What `pion_ffmpeg.c` and its parts ask of the system: locks, conditions, threads, a clock and atomic words.

#ifndef PION_FFMPEG_THREADS_H
#define PION_FFMPEG_THREADS_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

typedef SRWLOCK pion_ffmpeg_lock_t;
typedef CONDITION_VARIABLE pion_ffmpeg_cond_t;
#define PION_FFMPEG_LOCK_INIT SRWLOCK_INIT
#define PION_FFMPEG_COND_INIT CONDITION_VARIABLE_INIT
static inline int pion_ffmpeg_lock_init(pion_ffmpeg_lock_t *l) {
    InitializeSRWLock(l);
    return 1;
}
static inline void pion_ffmpeg_lock(pion_ffmpeg_lock_t *l) { AcquireSRWLockExclusive(l); }
static inline void pion_ffmpeg_unlock(pion_ffmpeg_lock_t *l) { ReleaseSRWLockExclusive(l); }
static inline void pion_ffmpeg_cond_wait(pion_ffmpeg_cond_t *c, pion_ffmpeg_lock_t *l) {
    SleepConditionVariableSRW(c, l, INFINITE, 0);
}
static inline void pion_ffmpeg_cond_broadcast(pion_ffmpeg_cond_t *c) { WakeAllConditionVariable(c); }
static inline int pion_ffmpeg_cond_init(pion_ffmpeg_cond_t *c) {
    InitializeConditionVariable(c);
    return 1;
}
static inline void pion_ffmpeg_cond_free(pion_ffmpeg_cond_t *c) { (void)c; }
static inline void pion_ffmpeg_lock_free(pion_ffmpeg_lock_t *l) { (void)l; }
// Waits at most `ms`; may return early.
static inline void pion_ffmpeg_cond_wait_for(pion_ffmpeg_cond_t *c, pion_ffmpeg_lock_t *l, int32_t ms) {
    SleepConditionVariableSRW(c, l, (DWORD)ms, 0);
}
// Microseconds by the clock that nobody sets. av_gettime_relative() is the time of day where FFmpeg was built without
// clock_gettime, as for Windows: a limit then ends early or never when somebody sets it, and it moves in steps of 16 ms.
static inline int64_t now_us(void) {
    LARGE_INTEGER n, f;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&n);
    return n.QuadPart / f.QuadPart * 1000000 + n.QuadPart % f.QuadPart * 1000000 / f.QuadPart;
}

// The first function of a thread: `static PION_FFMPEG_THREAD(name) { .. arg .. return 0; }`.
#define PION_FFMPEG_THREAD(name) DWORD WINAPI name(LPVOID arg)
typedef LPTHREAD_START_ROUTINE pion_ffmpeg_thread_main_t;
typedef HANDLE pion_ffmpeg_thread_t;
// `at` NULL: nobody waits for its end. 0: the system gives none.
static inline int pion_ffmpeg_thread_start(pion_ffmpeg_thread_t *at, pion_ffmpeg_thread_main_t run, void *arg) {
    HANDLE h = CreateThread(NULL, 0, run, arg, 0, NULL);
    if (at != NULL) {
        *at = h;
    } else if (h != NULL) {
        CloseHandle(h);
    }
    return h != NULL;
}
static inline void pion_ffmpeg_thread_join(pion_ffmpeg_thread_t t) {
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
}
#else
#include <pthread.h>
#include <time.h>

static inline int64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

typedef pthread_mutex_t pion_ffmpeg_lock_t;
typedef pthread_cond_t pion_ffmpeg_cond_t;
#define PION_FFMPEG_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define PION_FFMPEG_COND_INIT PTHREAD_COND_INITIALIZER
static inline int pion_ffmpeg_lock_init(pion_ffmpeg_lock_t *l) { return pthread_mutex_init(l, NULL) == 0; }
static inline void pion_ffmpeg_lock(pion_ffmpeg_lock_t *l) { pthread_mutex_lock(l); }
static inline void pion_ffmpeg_unlock(pion_ffmpeg_lock_t *l) { pthread_mutex_unlock(l); }
static inline void pion_ffmpeg_cond_wait(pion_ffmpeg_cond_t *c, pion_ffmpeg_lock_t *l) { pthread_cond_wait(c, l); }
static inline void pion_ffmpeg_cond_broadcast(pion_ffmpeg_cond_t *c) { pthread_cond_broadcast(c); }
#if !defined(__EMSCRIPTEN__) // where nothing can wait
static inline void pion_ffmpeg_cond_free(pion_ffmpeg_cond_t *c) { pthread_cond_destroy(c); }
static inline void pion_ffmpeg_lock_free(pion_ffmpeg_lock_t *l) { pthread_mutex_destroy(l); }
#if defined(__APPLE__)
static inline int pion_ffmpeg_cond_init(pion_ffmpeg_cond_t *c) { return pthread_cond_init(c, NULL) == 0; }
static inline void pion_ffmpeg_cond_wait_for(pion_ffmpeg_cond_t *c, pion_ffmpeg_lock_t *l, int32_t ms) {
    struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000};
    pthread_cond_timedwait_relative_np(c, l, &t);
}
#else
// By the clock that nobody sets.
static inline int pion_ffmpeg_cond_init(pion_ffmpeg_cond_t *c) {
    pthread_condattr_t a;
    if (pthread_condattr_init(&a) != 0) {
        return 0;
    }
    int ok = pthread_condattr_setclock(&a, CLOCK_MONOTONIC) == 0 && pthread_cond_init(c, &a) == 0;
    pthread_condattr_destroy(&a);
    return ok;
}
static inline void pion_ffmpeg_cond_wait_for(pion_ffmpeg_cond_t *c, pion_ffmpeg_lock_t *l, int32_t ms) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_sec += ms / 1000;
    t.tv_nsec += (long)(ms % 1000) * 1000000;
    if (t.tv_nsec >= 1000000000) {
        t.tv_sec++;
        t.tv_nsec -= 1000000000;
    }
    pthread_cond_timedwait(c, l, &t);
}
#endif

#define PION_FFMPEG_THREAD(name) void *name(void *arg)
typedef void *(*pion_ffmpeg_thread_main_t)(void *);
typedef pthread_t pion_ffmpeg_thread_t;
static inline int pion_ffmpeg_thread_start(pion_ffmpeg_thread_t *at, pion_ffmpeg_thread_main_t run, void *arg) {
    pthread_attr_t a;
    pthread_t own;
    if (pthread_attr_init(&a) != 0) {
        return 0;
    }
    int ok = pthread_attr_setstacksize(&a, 2 << 20) == 0 && // some systems give 128 KiB
             (at != NULL || pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED) == 0) &&
             pthread_create(at != NULL ? at : &own, &a, run, arg) == 0;
    pthread_attr_destroy(&a);
    return ok;
}
static inline void pion_ffmpeg_thread_join(pion_ffmpeg_thread_t t) { pthread_join(t, NULL); }
#endif
#endif

#if defined(_MSC_VER) && !defined(__clang__)
static inline uint64_t a_load64(volatile uint64_t *p) {
    return (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)p, 0, 0);
}
static inline void a_store64(volatile uint64_t *p, uint64_t v) {
    InterlockedExchange64((volatile LONG64 *)p, (LONG64)v);
}
static inline int a_cas64(volatile uint64_t *p, uint64_t *expected, uint64_t desired) {
    LONG64 prev = InterlockedCompareExchange64((volatile LONG64 *)p, (LONG64)desired, (LONG64)*expected);
    if ((uint64_t)prev == *expected) {
        return 1;
    }
    *expected = (uint64_t)prev;
    return 0;
}
static inline uint64_t a_fetch_sub64(volatile uint64_t *p, uint64_t v) {
    return (uint64_t)InterlockedExchangeAdd64((volatile LONG64 *)p, -(LONG64)v);
}
#else
static inline uint64_t a_load64(volatile uint64_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void a_store64(volatile uint64_t *p, uint64_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static inline int a_cas64(volatile uint64_t *p, uint64_t *expected, uint64_t desired) {
    return __atomic_compare_exchange_n(p, expected, desired, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static inline uint64_t a_fetch_sub64(volatile uint64_t *p, uint64_t v) {
    return __atomic_fetch_sub(p, v, __ATOMIC_ACQ_REL);
}
#endif

#endif
