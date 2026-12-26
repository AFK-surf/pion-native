// loop.c THREADS: the work of the benchmark, 10000 steps a time, as Pion compiles it (two branches a step) and as Go and LLVM do (one)
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
static int64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }
static __attribute__((noinline)) uint64_t two(uint64_t x, int n) {
  uint64_t acc, a = 0x5851f42d4c957f2dull, b = 0x14057b7ef767814full, t; int i;
  __asm__ volatile("xor %%eax,%%eax\n xor %%ecx,%%ecx\n .p2align 4\n 1: imul %3,%0\n add %4,%0\n mov %0,%5\n shr $0x1d,%5\n xor %5,%%rax\n add $1,%%ecx\n cmp %6,%%ecx\n jge 2f\n jmp 1b\n 2:"
    : "+r"(x), "=&a"(acc), "=&c"(i) : "r"(a), "r"(b), "r"(t = 0), "r"(n) : "cc");
  return acc;
}
static __attribute__((noinline)) uint64_t one(uint64_t x, int n) {
  uint64_t acc, a = 0x5851f42d4c957f2dull, b = 0x14057b7ef767814full, t; int i;
  __asm__ volatile("xor %%eax,%%eax\n xor %%ecx,%%ecx\n .p2align 4\n 1: imul %3,%0\n add %4,%0\n mov %0,%5\n shr $0x1d,%5\n xor %5,%%rax\n add $1,%%ecx\n cmp %6,%%ecx\n jl 1b\n"
    : "+r"(x), "=&a"(acc), "=&c"(i) : "r"(a), "r"(b), "r"(t = 0), "r"(n) : "cc");
  return acc;
}
static int hist[4][64];
static pthread_barrier_t bar; static int form, idx, items = 2500; static volatile uint64_t sink;
static void *run(void *p) {
  int64_t *r = p; pthread_barrier_wait(&bar); int64_t t = now(); uint64_t s = 0;
  int64_t a = now();
  for (int i = 0; i < items; i++) { s ^= form ? one(i + 1, 10000) : two(i + 1, 10000); int64_t b = now(); int k = (b - a) / 1000; a = b; __atomic_fetch_add(&hist[idx][k > 63 ? 63 : k], 1, __ATOMIC_RELAXED); }
  sink = s; *r = now() - t; return NULL;
}
int main(int argc, char **argv) {
  int counts[] = {1, 2, 4};
  for (int round = 0; round < 3; round++) for (form = 0; form < 2; form++) for (int c = 0; c < 3; c++) {
    int n = counts[c]; idx = form; __builtin_memset(hist, 0, sizeof hist); pthread_t t[8]; int64_t r[8]; pthread_barrier_init(&bar, NULL, n);
    for (int i = 0; i < n; i++) { pthread_create(&t[i], NULL, run, &r[i]); }
    double sum = 0; for (int i = 0; i < n; i++) { pthread_join(t[i], NULL); sum += r[i]; }
    printf("LOOP %s threads=%d us_per_item=%.2f |", form ? "one-branch " : "two-branches", n, sum / n / items / 1000); for (int k = 0; k < 64; k++) if (hist[idx][k] > n * items / 200) printf(" %dus:%.1f%%", k, 100.0 * hist[idx][k] / n / items); puts("");
  }
}
