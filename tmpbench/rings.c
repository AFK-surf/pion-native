/* rings HOW ENTRIES COMPLETIONS THREADS SECONDS: io_uring rings opened and closed over and over, and what the machine lost by it.
 * HOW: none, nothing was ever asked of it; left, it still polls an eventfd when it is closed; undone, that poll was canceled
 * and heard of first; poked, the eventfd was written to and that was heard of. A `c` behind it: COOP_TASKRUN instead of
 * SINGLE_ISSUER | DEFER_TASKRUN. A `t`: each in a thread of its own. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#ifndef MOST_MB
#define MOST_MB 3000
#endif
#define F_COOP (1U << 8)
#define F_ONE (1U << 12)
#define F_DEFER (1U << 13)
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e9 + t.tv_nsec; }
static _Atomic int g_over;
static _Atomic long g_did, g_failed;
static const char *g_how;
static unsigned g_sq, g_cq;
static int is(char c) { return strchr(g_how, ':') && strchr(strchr(g_how, ':'), c); }
static void once(void) {
  struct io_uring_params p = {.flags = (is('c') ? F_COOP : F_ONE | F_DEFER) | IORING_SETUP_CLAMP | IORING_SETUP_CQSIZE, .cq_entries = g_cq};
  int fd = (int)syscall(__NR_io_uring_setup, g_sq, &p);
  if (fd < 0) { atomic_fetch_add(&g_failed, 1); if (errno != ENOMEM) { perror("setup"); exit(3); } usleep(1000); return; }
  size_t len = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe), l2 = p.sq_off.array + p.sq_entries * 4, sl = p.sq_entries * sizeof(struct io_uring_sqe);
  if (l2 > len) len = l2;
  char *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQ_RING);
  struct io_uring_sqe *q = mmap(NULL, sl, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQES);
  if (m == MAP_FAILED || q == MAP_FAILED) { perror("mmap"); exit(3); }
  unsigned *tail = (unsigned *)(void *)(m + p.sq_off.tail), *a = (unsigned *)(void *)(m + p.sq_off.array);
  unsigned *ch = (unsigned *)(void *)(m + p.cq_off.head), *ct = (unsigned *)(void *)(m + p.cq_off.tail);
  int e = -1;
  if (*g_how != 'n') {
    e = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    a[0] = 0; a[1] = 1;
    memset(q, 0, 2 * sizeof *q);
    q[0].opcode = IORING_OP_POLL_ADD; q[0].fd = e; q[0].poll32_events = POLLIN; q[0].user_data = 7;
    atomic_store_explicit((_Atomic unsigned *)tail, 1, memory_order_release);
    if (syscall(__NR_io_uring_enter, fd, 1, 0, IORING_ENTER_GETEVENTS, NULL, 0) != 1) { perror("enter"); exit(3); }
    if (*g_how == 'u') {
      q[1].opcode = IORING_OP_ASYNC_CANCEL; q[1].addr = 7; q[1].user_data = 8;
      atomic_store_explicit((_Atomic unsigned *)tail, 2, memory_order_release);
      if (syscall(__NR_io_uring_enter, fd, 1, 2, IORING_ENTER_GETEVENTS, NULL, 0) != 1) { perror("enter 2"); exit(3); }
      if (*ct - *ch != 2) { fprintf(stderr, "%u told\n", *ct - *ch); exit(3); }
    } else if (*g_how == 'p') {
      uint64_t one = 1;
      if (write(e, &one, 8) != 8) exit(3);
      if (syscall(__NR_io_uring_enter, fd, 0, 1, IORING_ENTER_GETEVENTS, NULL, 0) < 0) { perror("enter 3"); exit(3); }
      if (*ct - *ch != 1) { fprintf(stderr, "%u told\n", *ct - *ch); exit(3); }
    }
  }
  munmap(q, sl);
  munmap(m, len);
  close(fd);
  if (e >= 0) close(e);
  atomic_fetch_add_explicit(&g_did, 1, memory_order_relaxed);
}
static void *once_t(void *p) { once(); return p; }
static void *again(void *p) {
  while (!atomic_load_explicit(&g_over, memory_order_relaxed)) {
    if (is('t')) { pthread_t t; if (pthread_create(&t, NULL, once_t, NULL)) exit(5); pthread_join(t, NULL); }
    else once();
  }
  return p;
}
static long free_mb(void) {
  char b[4096];
  int f = open("/proc/meminfo", O_RDONLY), n = (int)read(f, b, sizeof b - 1);
  close(f);
  b[n > 0 ? n : 0] = 0;
  char *a = strstr(b, "MemAvailable:");
  return a ? atol(a + 13) / 1024 : 0;
}
int main(int argc, char **argv) {
  if (argc < 6) return 9;
  g_how = argv[1]; g_sq = (unsigned)atoi(argv[2]); g_cq = (unsigned)atoi(argv[3]);
  int n = atoi(argv[4]);
  double sec = atof(argv[5]);
  pthread_t t[256];
  long before = free_mb(), least = before, stopped = 0;
  double a = now();
  for (int i = 0; i < n; i++) if (pthread_create(&t[i], NULL, again, NULL)) return 2;
  while (now() - a < sec * 1e9) {
    long x = free_mb();
    if (x < least) least = x;
    if (before - x > MOST_MB) { stopped = (long)((now() - a) / 1e6); break; }
    usleep(2000);
  }
  atomic_store(&g_over, 1);
  for (int i = 0; i < n; i++) pthread_join(t[i], NULL);
  double s = (now() - a) / 1e9, e = now();
  while (before - free_mb() > 60 && now() - e < 12e9) usleep(5000);
  printf("%-10s %5u/%-5u x%-3d %8.0f/s %6.1f us each, the machine lost %5ld MB%s", g_how, g_sq, g_cq, n, atomic_load(&g_did) / s, s * 1e6 * n / atomic_load(&g_did), before - least, stopped ? " STOPPED" : "");
  if (stopped) printf(" after %ld ms", stopped);
  printf(", back after %.0f ms", (now() - e) / 1e6);
  if (atomic_load(&g_failed)) printf(", %ld without memory", atomic_load(&g_failed));
  printf("\n");
}
