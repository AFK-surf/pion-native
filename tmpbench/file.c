// Reads or writes of one file. README.md lists the kinds and explains the line it prints.
// file <kind> <rand|seq|write> <reads at once> <O_DIRECT: 0|1> <bytes a read> <path> <seconds>
#include "sys.h"

#include "ctr.h"
#include "pion_aio.h"
#include <sys/stat.h>
static int fd, qd, bs, seq, wr;
static int64_t nblk, stop_at;
static atomic_llong next_, total;
static __thread uint64_t rs;
static int64_t off_next(void) {
  if (seq) return atomic_fetch_add(&next_, 1) % nblk * bs;
  rs ^= rs << 13;
  rs ^= rs >> 7;
  rs ^= rs << 17;
  return (int64_t)(rs % (uint64_t)nblk) * bs;
}
static uint8_t *pages(size_t n) {
  uint8_t *p = mmap(0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
  if (p == MAP_FAILED) DIE("mmap");
  return p;
}
static void bad(int r) {
  if (r != bs) {
    fprintf(stderr, "read %d\n", r);
    exit(1);
  }
}
static void *t_pread(void *v) {
  rs = 88172645463325252ull + (uint64_t)(uintptr_t)v * 7919;
  uint8_t *b = pages((size_t)bs);
  int64_t n = 0;
  do {
    for (int i = 0; i < 8; i++) {
      bad((int)(wr ? pwrite(fd, b, (size_t)bs, off_next()) : pread(fd, b, (size_t)bs, off_next())));
      n++;
    }
  } while (now_ns() < stop_at);
  atomic_fetch_add(&total, n);
  return 0;
}
static int64_t cpu(void) {
  struct timespec t;
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
  return t.tv_sec * 1000000000LL + t.tv_nsec;
}
int main(int c, char **v) {
  if (c < 8) return 2;
  qd = atoi(v[3]);
  bs = atoi(v[5]);
  seq = v[2][0] == 's';
  wr = v[2][0] == 'w';
  fd = open(v[6], (wr ? O_RDWR : O_RDONLY) | (atoi(v[4]) ? O_DIRECT : 0));
  if (fd < 0) DIE("open");
  struct stat st;
  fstat(fd, &st);
  nblk = st.st_size / bs;
  rs = 88172645463325252ull;
  ctr_open(0);
  double r0[3], r1[3];
  ctr_read(r0);
  int64_t w0 = now_ns(), c0 = cpu();
  stop_at = w0 + (int64_t)(atof(v[7]) * 1e9);
  int64_t n = 0;
  if (!strcmp(v[1], "pread")) {
    if (qd == 1)
      t_pread(0);
    else {
      pthread_t t[256];
      for (long i = 0; i < qd; i++) pthread_create(&t[i], 0, t_pread, (void *)i);
      for (int i = 0; i < qd; i++) pthread_join(t[i], 0);
    }
    n = total;
  } else if (!strcmp(v[1], "uring")) {
    ring r;
    if (ring_open(&r, 64)) DIE("ring");
    uint8_t *m = pages((size_t)bs * (size_t)qd);
    int fly = 0;
#define SUB(i)                                                                                                         \
  do {                                                                                                                 \
    struct io_uring_sqe *s = ring_sqe(&r);                                                                             \
    s->opcode = wr ? IORING_OP_WRITE : IORING_OP_READ;                                                                                        \
    s->fd = fd;                                                                                                        \
    s->addr = (uint64_t)(uintptr_t)(m + (size_t)(i) * (size_t)bs);                                                     \
    s->len = (uint32_t)bs;                                                                                             \
    s->off = (uint64_t)off_next();                                                                                     \
    s->user_data = (uint64_t)(i);                                                                                      \
    fly++;                                                                                                             \
  } while (0)
    for (int i = 0; i < qd; i++) SUB(i);
    int go = 1;
    while (fly) {
      int k;
      do k = ring_enter(&r, 1);
      while (k == -EINTR);
      unsigned q = ring_ready(&r);
      if (go) go = now_ns() < stop_at;
      for (unsigned j = 0; j < q; j++) {
        struct io_uring_cqe e = *ring_peek(&r, j);
        bad(e.res);
        n++;
        fly--;
        if (go) SUB(e.user_data);
      }
      ring_seen(&r, q);
    }
  } else if (!strcmp(v[1], "pkg-direct")) {
    int64_t io = pion_aio_open(PION_AIO_AUTO, 8, 1), f = pion_aio_open_file(io, v[6], (int)strlen(v[6]), atoi(v[4]), wr);
    uint8_t *b = pages((size_t)bs);
    if (f < 0) return 3;
    do
      for (int i = 0; i < 8; i++, n++) { if (wr) { if (pion_aio_write_at(io, f, off_next(), b, bs) < 0) return 3; } else bad(pion_aio_read_at(io, f, off_next(), b, bs)); }
    while (now_ns() < stop_at);
  } else {
    int be = !strcmp(v[1], "pkg-uring")    ? PION_AIO_URING
             : !strcmp(v[1], "pkg-epoll")  ? PION_AIO_EPOLL
             : !strcmp(v[1], "pkg-single") ? PION_AIO_SINGLE
                                           : PION_AIO_THREADS;
    int64_t io = pion_aio_open(be, 1024, 1), f = pion_aio_open_file(io, v[6], (int)strlen(v[6]), atoi(v[4]), wr),
            b = pion_aio_batch_open(io, qd, bs);
    static pion_aio_done d[256];
    int fly = 0, go = 1;
    if (io < 0 || f < 0 || b < 0 || pion_aio_backend(io) != be) DIE("pkg");
    for (int i = 0; i < qd; i++, fly++)
      if (pion_aio_batch_submit(b, wr ? PION_AIO_WRITE : PION_AIO_READ, f, pion_aio_batch_buf(b), 0, -1, off_next(), i) < 0) return 3;
    while (fly) {
      int k = pion_aio_batch_wait(b, d, 256, -1);
      if (k < 0) return 4;
      if (go) go = now_ns() < stop_at;
      for (int j = 0; j < k; j++) {
        if (!wr) bad(d[j].res); else if (d[j].res < 0) return 3;
        n++;
        fly--;
        if (go) {
          if (pion_aio_batch_submit(b, wr ? PION_AIO_WRITE : PION_AIO_READ, f, d[j].buf, 0, -1, off_next(), 0) < 0) return 3;
          fly++;
        }
      }
    }
  }
  double w = (now_ns() - w0) / 1e9;
  int64_t cp = cpu() - c0;
  ctr_read(r1);
  printf("%.1f\t%.0f\t%.0f", n * (double)bs / 1e6 / w, n / w, (double)cp / n);
  ctr_print(r0, r1, (double)n);
  putchar(10);
}
