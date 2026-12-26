// N threads asleep in recv on one channel; a burst of N jobs of X us each. How long until all are done, and until the last began?
#define _GNU_SOURCE
#include "pion_rt.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <time.h>
#include <sched.h>
extern void pion_enter_mt(void);
static int64_t ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000LL + t.tv_nsec; }
static void *jobs, *done;
static _Atomic int64_t last;
static int64_t work_ns;
static void *worker(void *p) {
  (void)p;
  int64_t v;
  while (pion_chan_recv(jobs, &v) && v >= 0) {
    int64_t t = ns(), l = atomic_load(&last);
    while (t > l && !atomic_compare_exchange_weak(&last, &l, t)) {}
    while (ns() - t < work_ns) {}
    pion_chan_send(done, 1);
  }
  return NULL;
}
static int cmp(const void *a, const void *b) { int64_t x = *(int64_t *)a, y = *(int64_t *)b; return x < y ? -1 : x > y; }
int main(int argc, char **argv) {
  int n = atoi(argv[1]), rounds = atoi(argv[3]);
  work_ns = atoll(argv[2]) * 1000;
  pion_enter_mt();
  jobs = pion_chan_new(0, 0); done = pion_chan_new(0, 0);
  pthread_t t[256];
  for (int i = 0; i < n; i++) pthread_create(&t[i], NULL, worker, NULL);
  int64_t *all = malloc(sizeof *all * rounds), *beg = malloc(sizeof *beg * rounds), v;
  for (int r = -20; r < rounds; r++) {
    nanosleep(&(struct timespec){0, 400000}, NULL);
    atomic_store(&last, 0);
    int64_t from = ns();
    for (int i = 0; i < n; i++) pion_chan_send(jobs, i);
    for (int i = 0; i < n; i++) pion_chan_recv(done, &v);
    if (r >= 0) { all[r] = ns() - from; beg[r] = atomic_load(&last) - from; }
  }
  for (int i = 0; i < n; i++) pion_chan_send(jobs, -1);
  for (int i = 0; i < n; i++) pthread_join(t[i], NULL);
  qsort(all, rounds, 8, cmp); qsort(beg, rounds, 8, cmp);
  printf("n=%d work=%s us: all done %.1f us (median; 90%% %.1f), last one began after %.1f us (90%% %.1f)\n", n, argv[2], all[rounds / 2] / 1e3, all[rounds * 9 / 10] / 1e3, beg[rounds / 2] / 1e3, beg[rounds * 9 / 10] / 1e3);
}
