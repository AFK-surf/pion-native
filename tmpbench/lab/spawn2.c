/* spawn2.c NAME MS ROUNDS CORES: zio's `spawn` (MS 0) and `sleep` with the library as programs have it, without the hooks of its tests; time and the thread's CPU */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include <stdatomic.h>
#include "pion_aio.h"
static int64_t io, ms; static _Atomic int64_t n;
static void run(void *p) { (void)p; if (ms) pion_aio_sleep(io, ms); atomic_fetch_add_explicit(&n, 1, memory_order_relaxed); pion_aio_task_end(); }
static int64_t now(int c) { struct timespec t; clock_gettime(c, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }
int main(int argc, char **argv) {
  if (argc != 5) return 9;
  ms = atoi(argv[2]);
  if ((io = pion_aio_open(PION_AIO_FIBERS, 32000, atoi(argv[4]))) <= 0) return 1;
  for (int r = 0; r < atoi(argv[3]); r++) {
    int64_t t = now(CLOCK_MONOTONIC), c = now(CLOCK_PROCESS_CPUTIME_ID);
    if (pion_aio_group_enter(io)) return 2;
    for (int i = 0; i < 10000; i++) { void *cell = (void *)&n; if (pion_aio_task_start(io, (void *)(uintptr_t)run, &cell, 0, 0) <= 0) return 3; }
    int64_t c1 = now(CLOCK_PROCESS_CPUTIME_ID), t1 = now(CLOCK_MONOTONIC);
    pion_aio_group_exit();
    printf("SPAWN2 %-5s ms %lld cores %s round %d: %.3f cpu %.3f ms; until the last was started %.3f cpu %.3f\n", argv[1], (long long)ms, argv[4], r, (now(CLOCK_MONOTONIC) - t) / 1e6, (now(CLOCK_PROCESS_CPUTIME_ID) - c) / 1e6, (t1 - t) / 1e6, (c1 - c) / 1e6);
  }
  pion_aio_shutdown(io);
  return 0;
}
