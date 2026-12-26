// S threads send as fast as they can, R threads take: ns for each message. fast S R CAP
#define _GNU_SOURCE
#include "pion_rt.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>
extern void pion_enter_mt(void);
static int64_t ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000LL + t.tv_nsec; }
static void *c;
static int64_t each;
static void *sends(void *p) { (void)p; for (int64_t i = 1; i <= each; i++) pion_chan_send(c, i); return NULL; }
static void *takes(void *p) { int64_t v, s = 0; while (pion_chan_recv(c, &v)) s += v; *(int64_t *)p = s; return NULL; }
static int cmp(const void *a, const void *b) { int64_t x = *(int64_t *)a, y = *(int64_t *)b; return x < y ? -1 : x > y; }
int main(int argc, char **argv) {
  int S = atoi(argv[1]), R = atoi(argv[2]), rounds = 9;
  int64_t all[9];
  each = 200000 / S;
  pion_enter_mt();
  for (int r = 0; r < rounds; r++) {
    c = pion_chan_new(atoll(argv[3]), 0);
    pthread_t t[64], u[64];
    int64_t sum[64], total = 0, from = ns();
    for (int i = 0; i < R; i++) pthread_create(&u[i], NULL, takes, &sum[i]);
    for (int i = 0; i < S; i++) pthread_create(&t[i], NULL, sends, NULL);
    for (int i = 0; i < S; i++) pthread_join(t[i], NULL);
    pion_chan_close(c);
    for (int i = 0; i < R; i++) { pthread_join(u[i], NULL); total += sum[i]; }
    all[r] = ns() - from;
    if (total != S * each * (each + 1) / 2) { puts("wrong sum"); return 1; }
    pion_rc_dec(c);
  }
  (void)argc;
  qsort(all, rounds, 8, cmp);
  printf("fast %s to %s cap %s: %.1f ns\n", argv[1], argv[2], argv[3], (double)all[rounds / 2] / (double)(S * each));
}
