/* The library as a program has it, without `PION_AIO_TESTING`: what a test may set is a constant there, and nobody else sees what the library makes of that. The programs of `pion_aio_late_test.h` run
 * with AddressSanitizer and UBSan, and all have to come to their end. The clock is the system's. Whoever is to compute for long sleeps in what the library does not know, which is the same to it: so
 * this takes little processor time, and a second core is there even where the machine has none to spare. How late anybody went on is this machine's affair, so that is only told (`SHOW`).
 *
 * pion_aio_plain_test <auto|fibers> <cores> */
#define _GNU_SOURCE
#include "pion_aio.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define IS(what, is) do { if ((int64_t)(what) != (int64_t)(is)) { fprintf(stderr, "%s:%d: %s is not %s\n", __FILE__, __LINE__, #what, #is); _exit(1); } } while (0)
typedef void chan;
typedef struct { pthread_mutex_t mu; } lock;
typedef struct fjob { void (*f)(struct fjob *); int64_t io; int nth; } fjob;
#define CHAN(most) __wrap_pion_chan_new(most, 0)
void *__wrap_pion_chan_new(int64_t most, int32_t objects);
int32_t __wrap_pion_chan_send(void *c, int64_t v), __wrap_pion_chan_recv(void *c, int64_t *v), __wrap_pion_chan_recv_timeout(void *c, int64_t ms, int64_t *v);
int64_t __wrap_pion_mutex_lock(void *m);
void __wrap_pion_chan_close(void *c), __wrap_pion_mutex_unlock(void *m), pion_rc_dec(void *o);
static int64_t late_now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * INT64_C(1000000000) + t.tv_nsec;
}
static void has_it_for(int us) {
  if (us >= 300) { usleep((useconds_t)us); return; }
  for (const int64_t until = late_now() + us * INT64_C(1000); late_now() < until;) {} /* some machines sleep for 1 ms at least, and that would be a long turn (`LONG_TURN`) */
}
static void late_sleep(int64_t io) { IS(pion_aio_sleep(io, 1), 0); }
static void fjob_run(void *p) { fjob *j = p; j->f(j); pion_aio_task_end(); }
static void fgo(fjob *j) { IS(pion_aio_task_start(j->io, (void *)(uintptr_t)fjob_run, j, NULL, 0) > 0, 1); }
static void by_that_clock(int64_t io, fjob *j, int n) {
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < n; i++) fgo(&j[i]);
  pion_aio_group_exit();
}
#define LATE_FOR INT64_C(300000000)
#include "pion_aio_late_test.h"
int main(int argc, char **argv) {
  IS(argc, 3);
  alarm(120);
#if defined(PION_AIO_NO_FIBERS) || !(defined(__x86_64__) || defined(__aarch64__))
  IS(pion_aio_open(PION_AIO_FIBERS, 100, 1), PION_AIO_E_UNSUPPORTED);
  return 0; /* what follows is of tasks that are no threads */
#endif
  const int64_t io = pion_aio_open(strcmp(argv[1], "auto") ? PION_AIO_FIBERS : PION_AIO_AUTO, LATE_TASKS, atoi(argv[2]));
  IS(pion_aio_backend(io), PION_AIO_FIBERS);
  for (int k = 0; k < 2 * PROGRAMS; k++) {
    const int64_t late = how_late(io, g_programs[k / 2].of, k % 2);
    if (getenv("SHOW")) printf("%s %s: program %d%s: %.1f ms\n", argv[1], argv[2], k / 2, k % 2 ? " and a timer" : "", (double)late / 1e6);
  }
  IS(pion_aio_shutdown(io), 0);
  return 0;
}
