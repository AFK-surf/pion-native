/* Counting, for one experiment. Not for shipping. Times are in ticks of the TSC, turned into ns at the end. */
#include <x86intrin.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
typedef struct cnt {
  struct cnt *next;
  uint64_t first, last, sl0, sl1;
  uint64_t locks, slow, slow_t, fwait, fwake, fwake_t, hold_t, held;
  uint64_t near, far, up, pulled;
  uint64_t bells, bell_t;
  uint64_t looks, vain, look_t;
  uint64_t asks, ask_t, sleeps, sleep_t;
  uint64_t reads, read_t;
  uint64_t puts, takes, parks;
  uint64_t works, work_t, wh[64], q0[4], q0_t[4], q1[4];
  int64_t cpu0, rq0, cpu, rq, slices;
  uint64_t alone, together; /* wakes found in one go on the list from other threads: such goes, and wakes in them */
} cnt;
static cnt *_Atomic g_cnt;
static _Thread_local cnt *t_cnt;
static __attribute__((noinline)) cnt *cnt_new(void) {
  cnt *c = aligned_alloc(256, (sizeof *c + 255) / 256 * 256);
  *c = (cnt){.next = atomic_load(&g_cnt)};
  while (!atomic_compare_exchange_weak(&g_cnt, &c->next, c)) {}
  return t_cnt = c;
}
#define CNT (__builtin_expect(t_cnt != NULL, 1) ? t_cnt : cnt_new())
static uint64_t g_tsc0; static int64_t g_ns0;
static __attribute__((noinline)) void cnt_sched(int begin) { /* on a processor, and waiting for one, in ns */
  long long a = 0, b = 0, n = 0; FILE *f = fopen("/proc/thread-self/schedstat", "re");
  if (!f) return;
  if (fscanf(f, "%lld %lld %lld", &a, &b, &n) != 3) a = b = n = 0;
  fclose(f);
  cnt *c = CNT;
  if (begin) { c->cpu0 = a; c->rq0 = b; } else { c->cpu = a; c->rq = b; c->slices = n; }
}
static int64_t cnt_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }
static __attribute__((constructor)) void cnt_begin(void) { g_tsc0 = __rdtsc(); g_ns0 = cnt_ns(); }
static __attribute__((destructor)) void cnt_end(void) {
  double per = (double)(cnt_ns() - g_ns0) / (double)(__rdtsc() - g_tsc0);
  uint64_t a = UINT64_MAX, z = 0;
  int n = 0;
  for (cnt *c = atomic_load(&g_cnt); c; c = c->next) if (c->first) { if (c->first < a) a = c->first; if (c->last > z) z = c->last; }
  if (z <= a) return;
  fprintf(stderr, "@@C {\"window\": %.0f, \"threads\": [", (double)(z - a) * per);
  for (cnt *c = atomic_load(&g_cnt); c; c = c->next) {
    if (!c->first) continue;
    if (c->sl1 > z) c->sleep_t -= c->sl1 - (c->sl0 > z ? c->sl0 : z); /* it slept on when all was over */
#define N(x) fprintf(stderr, "\"" #x "\": %llu, ", (unsigned long long)c->x);
#define T(x) fprintf(stderr, "\"" #x "\": %.0f, ", (double)c->x * per);
    fprintf(stderr, "%s{", n++ ? ", " : "");
    N(locks) N(slow) T(slow_t) N(fwait) N(fwake) T(fwake_t) T(hold_t) N(held) N(near) N(far) N(up) N(pulled) N(bells) T(bell_t) N(looks) N(vain) T(look_t)
    N(asks) T(ask_t) N(sleeps) T(sleep_t) N(reads) T(read_t) N(puts) N(takes) N(parks) N(alone) N(together) N(works) T(work_t) N(cpu) N(cpu0) N(rq) N(rq0) N(slices)
#define L(x, n, t) fprintf(stderr, "\"" #x "\": ["); for (int i = 0; i < n; i++) fprintf(stderr, "%s%.0f", i ? ", " : "", (double)c->x[i] * (t ? per : 1)); fprintf(stderr, "], ");
    L(wh, 64, 0) L(q0, 4, 0) L(q0_t, 4, 1) L(q1, 4, 0)
    fprintf(stderr, "\"bucket\": %.1f, ", 1024 * per);
    fprintf(stderr, "\"late\": %.0f, \"early\": %.0f}", (double)(c->first - a) * per, (double)(z - c->last) * per);
  }
  fprintf(stderr, "]}\n");
}
#define CNT_OP(x) do { cnt *c_ = CNT; c_->x++; c_->last = __rdtsc(); if (!c_->first) { c_->first = c_->last; cnt_sched(1); } } while (0)
