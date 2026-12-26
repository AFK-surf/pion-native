// What the measuring programs share: io_uring by hand through the kernel's own
// header, a clock, and a way out.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#ifndef IORING_SETUP_SINGLE_ISSUER
#define IORING_SETUP_SINGLE_ISSUER (1U << 12)
#endif
#ifndef IORING_SETUP_DEFER_TASKRUN
#define IORING_SETUP_DEFER_TASKRUN (1U << 13)
#endif
typedef struct {
  int fd;
  unsigned *sqh, *sqt, *sqa, sqm, sqn, *cqh, *cqt, cqm;
  struct io_uring_sqe *sqes;
  struct io_uring_cqe *cqes;
  unsigned tail, sent;
} ring;
static inline int ring_open(ring *r, unsigned n) {
  struct io_uring_params p;
  memset(&p, 0, sizeof p);
  p.flags = IORING_SETUP_CLAMP | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_CQSIZE;
  p.cq_entries = n * 2;
  r->fd = (int)syscall(__NR_io_uring_setup, n, &p);
  if (r->fd < 0) return -errno;
  size_t a = p.sq_off.array + p.sq_entries * 4, b = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe);
  char *m = mmap(0, a > b ? a : b, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, r->fd, IORING_OFF_SQ_RING);
  r->sqes = mmap(0, p.sq_entries * sizeof(struct io_uring_sqe), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
                 r->fd, IORING_OFF_SQES);
  if (m == MAP_FAILED || (void *)r->sqes == MAP_FAILED) return -errno;
  r->sqh = (unsigned *)(m + p.sq_off.head);
  r->sqt = (unsigned *)(m + p.sq_off.tail);
  r->sqm = p.sq_entries - 1;
  r->sqn = p.sq_entries;
  r->sqa = (unsigned *)(m + p.sq_off.array);
  r->cqh = (unsigned *)(m + p.cq_off.head);
  r->cqt = (unsigned *)(m + p.cq_off.tail);
  r->cqm = p.cq_entries - 1;
  r->cqes = (struct io_uring_cqe *)(m + p.cq_off.cqes);
  r->tail = r->sent = 0;
  for (unsigned i = 0; i < r->sqn; i++) r->sqa[i] = i;
  return 0;
}
static inline int ring_enter(ring *r, unsigned want) {
  atomic_store_explicit((_Atomic unsigned *)r->sqt, r->tail, memory_order_release);
  unsigned n = r->tail - r->sent;
  int k = (int)syscall(__NR_io_uring_enter, r->fd, n, want, IORING_ENTER_GETEVENTS, 0, 0);
  if (k < 0) return -errno;
  r->sent += (unsigned)k;
  return k;
}
static inline struct io_uring_sqe *ring_sqe(ring *r) {
  while (r->tail - r->sent >= r->sqn) {
    int k = ring_enter(r, 0);
    if (k < 0 && k != -EINTR) return 0;
  }
  struct io_uring_sqe *s = &r->sqes[r->tail++ & r->sqm];
  memset(s, 0, sizeof *s);
  return s;
}
static inline unsigned ring_ready(ring *r) {
  return atomic_load_explicit((_Atomic unsigned *)r->cqt, memory_order_acquire) - *r->cqh;
}
static inline struct io_uring_cqe *ring_peek(ring *r, unsigned i) { return &r->cqes[(*r->cqh + i) & r->cqm]; }
static inline void ring_seen(ring *r, unsigned n) {
  atomic_store_explicit((_Atomic unsigned *)r->cqh, *r->cqh + n, memory_order_release);
}
static inline int64_t now_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000000000LL + t.tv_nsec;
}
#define DIE(x)                                                                                                         \
  do {                                                                                                                 \
    perror(x);                                                                                                         \
    exit(1);                                                                                                           \
  } while (0)
