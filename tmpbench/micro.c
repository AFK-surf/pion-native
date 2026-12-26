/* What a line of the cache costs that goes from core to core, and a lock taken by all. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
static int64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }
static void on(int c) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(c, &s); pthread_setaffinity_np(pthread_self(), sizeof s, &s); }
static _Alignas(256) _Atomic long g_word;
static _Alignas(256) _Atomic int g_go;
#define N 400000
static void *other(void *p) { on((int)(long)p); for (long i = 0; i < N; i++) { while (atomic_load_explicit(&g_word, memory_order_acquire) != 2 * i + 1) {} atomic_store_explicit(&g_word, 2 * i + 2, memory_order_release); } return NULL; }
static double pingpong(int a, int b) {
  pthread_t t; atomic_store(&g_word, 0); on(a); pthread_create(&t, NULL, other, (void *)(long)b);
  int64_t t0 = 0;
  for (long i = 0; i < N; i++) { if (i == N / 10) t0 = now(); atomic_store_explicit(&g_word, 2 * i + 1, memory_order_release); while (atomic_load_explicit(&g_word, memory_order_acquire) != 2 * i + 2) {} }
  double r = (double)(now() - t0) / (N - N / 10) / 2; pthread_join(t, NULL); return r;
}
static void *adder(void *p) { on((int)(long)p); while (!atomic_load(&g_go)) {} for (long i = 0; i < 1000000; i++) atomic_fetch_add(&g_word, 1); return NULL; }
int main(void) {
  cpu_set_t s; CPU_ZERO(&s); sched_getaffinity(0, sizeof s, &s);
  int c[8], n = 0; for (int i = 0; i < 1024 && n < 4; i++) if (CPU_ISSET(i, &s)) c[n++] = i;
  for (int i = 1; i < n; i++) { double best = 1e9; for (int k = 0; k < 5; k++) { double x = pingpong(c[0], c[i]); if (x < best) best = x; } printf("@@M {\"line\": [%d, %d], \"ns\": %.1f}\n", c[0], c[i], best); }
  for (int m = 1; m <= n; m *= 2) { pthread_t t[8]; atomic_store(&g_go, 0); for (int i = 0; i < m; i++) pthread_create(&t[i], NULL, adder, (void *)(long)c[i]); int64_t t0 = now(); atomic_store(&g_go, 1); for (int i = 0; i < m; i++) pthread_join(t[i], NULL); printf("@@M {\"adders\": %d, \"ns\": %.1f}\n", m, (double)(now() - t0) / 1000000 / m); }
  return 0;
}
