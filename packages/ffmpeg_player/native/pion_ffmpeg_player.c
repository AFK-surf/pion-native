#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "pion_ffmpeg_player.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#endif

extern void pion_enter_mt(void);
extern void pion_rc_freeze(void *p);
extern void pion_rc_inc(void *p);
extern void pion_rc_dec(void *p);

static atomic_int_fast64_t g_live_workers = 0;

int64_t pion_ffmpeg_player_mono_us(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq = {0};
    if (freq.QuadPart == 0) {
        QueryPerformanceFrequency(&freq);
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    int64_t sec = now.QuadPart / freq.QuadPart;
    int64_t rem = now.QuadPart % freq.QuadPart;
    return sec * 1000000LL + (rem * 1000000LL) / freq.QuadPart;
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)(ts.tv_nsec / 1000L);
#endif
}

void pion_ffmpeg_player_sleep_ms(int32_t ms) {
    if (ms <= 0) {
        return;
    }
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
    }
#endif
}

typedef struct {
    void (*run)(void *);
    void *closure;
} player_worker_t;

static void worker_run(player_worker_t *w) {
    void (*fn)(void *) = w->run;
    void *cl = w->closure;
    free(w);
    fn(cl);
    pion_rc_dec(cl);
    atomic_fetch_sub_explicit(&g_live_workers, 1, memory_order_release);
}

#ifdef _WIN32
static unsigned __stdcall worker_main(void *arg) {
    worker_run((player_worker_t *)arg);
    return 0;
}
#else
static void *worker_main(void *arg) {
    worker_run((player_worker_t *)arg);
    return NULL;
}
#endif

#define PLAYER_WORKER_STACK (8u << 20)

int32_t pion_ffmpeg_player_spawn(void *run, const void *cell) {
    if (run == NULL || cell == NULL) {
        return -EINVAL;
    }
    player_worker_t *w = (player_worker_t *)calloc(1, sizeof(*w));
    if (w == NULL) {
        return -ENOMEM;
    }
    w->run = (void (*)(void *))(uintptr_t)run;
    w->closure = *(void *const *)cell;
    pion_enter_mt();
    pion_rc_freeze(w->closure);
    pion_rc_inc(w->closure);
    atomic_fetch_add_explicit(&g_live_workers, 1, memory_order_acq_rel);

#ifdef _WIN32
    uintptr_t h = _beginthreadex(NULL, PLAYER_WORKER_STACK, worker_main, w,
                                 STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (h == 0) {
        atomic_fetch_sub_explicit(&g_live_workers, 1, memory_order_release);
        pion_rc_dec(w->closure);
        free(w);
        return -EAGAIN;
    }
    CloseHandle((HANDLE)h);
    return 0;
#else
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (rc == 0) {
        rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (rc == 0) {
            rc = pthread_attr_setstacksize(&attr, PLAYER_WORKER_STACK);
        }
        if (rc == 0) {
            pthread_t th;
            rc = pthread_create(&th, &attr, worker_main, w);
        }
        pthread_attr_destroy(&attr);
    }
    if (rc != 0) {
        atomic_fetch_sub_explicit(&g_live_workers, 1, memory_order_release);
        pion_rc_dec(w->closure);
        free(w);
        return -rc;
    }
    return 0;
#endif
}

int64_t pion_ffmpeg_player_live_workers(void) {
    return (int64_t)atomic_load_explicit(&g_live_workers, memory_order_acquire);
}
