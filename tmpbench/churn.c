/* spawn MODE CORES N TIMES: ns for each of N tasks (empty, turn), or for each of N groups (group, batch). */
#define _GNU_SOURCE
#include "pion_aio.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdatomic.h>
#include <stdint.h>
void pion_enter_mt(void) {}
void pion_rc_freeze(void *o) { (void)o; }
void pion_rc_inc(void *o) { atomic_fetch_add_explicit((_Atomic int64_t *)o, 1, memory_order_relaxed); }
void pion_rc_dec(void *o) { atomic_fetch_sub_explicit((_Atomic int64_t *)o, 1, memory_order_release); }
void pion_rc_inc_mask(void *o, uint64_t m) { (void)o; (void)m; }
void *pion_alloc_uninit(uint32_t n, uint16_t tag, void (*d)(void *)) { (void)tag; (void)d; return malloc(n); }
void *pion_alloc(uint32_t n, uint16_t tag, void (*d)(void *)) { (void)tag; (void)d; return calloc(1, n); }
void pion_arr_push_owned(void *a, int64_t v) { (void)a; (void)v; }
void *pion_arr_push_flat_grow(void *a) { return a; }
_Noreturn void pion_panic(const char *w, const char *f, int32_t l) { fprintf(stderr, "%s %s:%d\n", w, f, l); abort(); }
static _Atomic uint64_t g_t = 100;
uint64_t pion_rc_new_tid(void) { return atomic_fetch_add(&g_t, 1); }
void pion_rc_set_tid(uint64_t t) { (void)t; }
static _Atomic int64_t g_ran;
static int64_t g_io;
static void empty(void *c) { (void)c; atomic_fetch_add_explicit(&g_ran, 1, memory_order_relaxed); }
static void turn(void *c) { (void)c; atomic_fetch_add_explicit(&g_ran, 1, memory_order_relaxed); pion_aio_sleep(g_io, 1); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e9 + t.tv_nsec; }
static int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#ifndef MOST_MB
#define MOST_MB 5000 /* then it stops */
#endif
/* churn MODE THREADS SECONDS: that many threads do one thing over and over; how often they did.
 * group: a group without a task. thread: a new thread each time, which opens one group. io: an Io of its own, with one group.
 * batch: a batch of 8. tbatch: a new thread each time, which opens one batch. work: a group with 4 tasks that sleep 1 ms. */
static _Atomic int g_over;
static _Atomic int64_t g_did;
static const char *g_mode;
static void one(void) {
  if (pion_aio_group_enter(g_io)) { fprintf(stderr, "no group\n"); exit(3); }
  if (*g_mode == 'w') for (int i = 0; i < 4; i++) { static _Alignas(16) _Atomic int64_t c[8]; void *cell = c; if (pion_aio_task_start(g_io, (void *)(uintptr_t)turn, &cell, NULL, 0) < 0) exit(4); }
  pion_aio_group_exit();
}
static void *once(void *p) {
  if (*g_mode == 't' && g_mode[1] == 'b') { int64_t b = pion_aio_batch_open(g_io, 8, 4096); if (b <= 0) { fprintf(stderr, "batch %lld\n", (long long)b); exit(3); } pion_aio_batch_close(b); }
  else one();
  return p;
}
static int64_t free_mb(void) { /* what the machine has left */
  char b[4096];
  int f = open("/proc/meminfo", O_RDONLY), n = read(f, b, sizeof b - 1);
  close(f);
  b[n > 0 ? n : 0] = 0;
  char *a = strstr(b, "MemAvailable:");
  return a ? atoll(a + 13) / 1024 : 0;
}
static int64_t g_before, g_least, g_stopped;
static double g_from;
static void *watches(void *p) {
  while (!atomic_load(&g_over)) {
    int64_t x = free_mb();
    if (x < g_least) g_least = x;
    if (g_before - x > MOST_MB) { g_stopped = (int64_t)((now() - g_from) / 1e6); atomic_store(&g_over, 1); }
    usleep(5000);
  }
  return p;
}
static void *again(void *p) {
  int64_t n = 0;
  for (; !atomic_load_explicit(&g_over, memory_order_relaxed); n++) {
    if (*g_mode == 't') { pthread_t t; if (pthread_create(&t, NULL, once, NULL)) exit(5); pthread_join(t, NULL); }
    else if (*g_mode == 'i') {
      int64_t io = pion_aio_open(PION_AIO_FIBERS, 100, 1);
      if (io < 0 || pion_aio_group_enter(io)) { fprintf(stderr, "io %lld\n", (long long)io); exit(3); }
      pion_aio_group_exit();
      pion_aio_shutdown(io);
    } else if (*g_mode == 'b') { int64_t b = pion_aio_batch_open(g_io, 8, 4096); if (b <= 0) { fprintf(stderr, "batch %lld\n", (long long)b); exit(3); } pion_aio_batch_close(b); }
    else one();
  }
  atomic_fetch_add(&g_did, n);
  return p;
}
int main(int argc, char **argv) {
  if (argc < 4) return 9;
  g_mode = argv[1];
  int n = atoi(argv[2]);
  double sec = atof(argv[3]);
  pthread_t t[5000];
  g_io = pion_aio_open(PION_AIO_FIBERS, 32768, argc > 4 ? atoi(argv[4]) : 1);
  if (g_io < 0) { fprintf(stderr, "open %lld\n", (long long)g_io); return 1; }
  double a = g_from = now();
  g_before = g_least = free_mb();
  pthread_t w;
  pthread_create(&w, NULL, watches, NULL);
  for (int i = 0; i < n; i++) if (pthread_create(&t[i], NULL, again, NULL)) return 2;
  while (!atomic_load(&g_over) && now() - a < sec * 1e9) usleep(1000);
  atomic_store(&g_over, 1);
  for (int i = 0; i < n; i++) pthread_join(t[i], NULL);
  double s = (now() - a) / 1e9;
  pthread_join(w, NULL);
  int64_t at_end = g_before - free_mb();
  double e = now();
  while (g_before - free_mb() > 100 && now() - e < 10e9) usleep(5000);
  char x[40] = "";
  if (g_stopped) snprintf(x, sizeof x, ", STOPPED after %lld ms", (long long)g_stopped);
  printf("%-6s x%-3d %8.0f/s, the machine lost %5lld MB%s; at the end %lld, back after %.0f ms\n", g_mode, n, atomic_load(&g_did) / s, (long long)(g_before - g_least), x, (long long)at_end, (now() - e) / 1e6);
}
/* the runtime's own, never used here */
int64_t __real_pion_mutex_lock(void *m) { (void)m; return 0; }
void __real_pion_mutex_set(void *m, int64_t v) { (void)m; (void)v; }
void __real_pion_mutex_set_and_unlock(void *m, int64_t v) { (void)m; (void)v; }
void __real_pion_mutex_unlock(void *m) { (void)m; }
void __real_pion_scope_spawn(void *s, void (*f)(void *), void *e) { (void)s; (void)f; (void)e; }
void __real_pion_scope_end(void *s) { (void)s; }
uint64_t __real_pion_tl_get(uint32_t *i, uint64_t (*f)(void), int32_t o) { (void)i; (void)o; return f(); }
