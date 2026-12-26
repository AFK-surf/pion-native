// Echo servers to measure: srv <kind> <port> <connections>. README.md lists the kinds and the settings.
#include "sys.h"

#include <sched.h>

#include "pion_aio.h"
enum { MSG = 4096 };
static int own, bufsz = 4096, two, nodelay, evs = 256, want, et;
static char *each;
static void came(void) {
  static int n;
  static int64_t first;
  struct timespec t;
  if (n > want) return;
  n++;
  if (n != 1 && n != want / 2 && n != want) return;
  clock_gettime(CLOCK_MONOTONIC, &t);
  int64_t now = t.tv_sec * 1000000000LL + t.tv_nsec;
  if (n == 1) first = now;
  fprintf(stderr, "T%d %.1f %.1f\n", n, now / 1e6, (now - first) / 1e6);
}
static void poller(int l) {
  int ep = epoll_create1(0);
  struct epoll_event e = {.events = EPOLLIN, .data.fd = l}, ev[256];
  epoll_ctl(ep, EPOLL_CTL_ADD, l, &e);
  fcntl(l, F_SETFL, O_NONBLOCK);
  static char b[MSG];
  for (;;) {
    int n = epoll_wait(ep, ev, evs, -1);
    if (two) {
      static char bb[256][64];
      static int len[256];
      for (int i = 0; i < n; i++)
        if (ev[i].data.fd != l) len[i] = (int)read(ev[i].data.fd, bb[i], 64);
      for (int i = 0; i < n; i++)
        if (ev[i].data.fd != l) {
          if (len[i] <= 0)
            close(ev[i].data.fd);
          else if (write(ev[i].data.fd, bb[i], (size_t)len[i]) != len[i])
            abort();
        }
    }
    for (int i = 0; i < n; i++) {
      int fd = ev[i].data.fd;
      if (two && fd != l) continue;
      if (fd == l) {
        int c;
        while ((c = accept4(l, 0, 0, SOCK_NONBLOCK)) >= 0) {
          came();
          if (nodelay) {
            int one = 1;
            setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
          }
          e.data.fd = c;
          e.events = et ? EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET : EPOLLIN;
          epoll_ctl(ep, EPOLL_CTL_ADD, c, &e);
        }
        continue;
      }
      char *q = own ? each + (size_t)fd * bufsz : b;
      ssize_t k = read(fd, q, own ? (size_t)bufsz : MSG);
      if (k < 0 && errno == EAGAIN) continue;
      if (k <= 0) {
        close(fd);
        continue;
      }
      if (write(fd, q, (size_t)k) != k) abort();
      if (et) {
        k = read(fd, q, MSG);
        if (k > 0 && write(fd, q, (size_t)k) != k) abort();
      }
    }
  }
}
#ifndef IORING_RECV_MULTISHOT
#define IORING_RECV_MULTISHOT (1U << 1)
struct io_uring_buf {
  uint64_t addr;
  uint32_t len;
  uint16_t bid, resv;
};
struct io_uring_buf_reg {
  uint64_t ring_addr;
  uint32_t ring_entries;
  uint16_t bgid, flags;
  uint64_t resv[3];
};
#define IORING_REGISTER_PBUF_RING 22
#endif
/* one standing receive for each connection, buffers shared by all */
static void uring_ms(int l) {
  enum { NB = 8192 };
  ring r;
  if (ring_open(&r, 4096)) DIE("ring");
  struct io_uring_buf *br = mmap(0, NB * sizeof *br, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
  char *mem = malloc((size_t)NB * MSG);
  struct io_uring_buf_reg reg = {.ring_addr = (uint64_t)(uintptr_t)br, .ring_entries = NB};
  if (syscall(__NR_io_uring_register, r.fd, IORING_REGISTER_PBUF_RING, &reg, 1)) DIE("pbuf");
  uint16_t tail = 0;
  _Atomic uint16_t *pt = (_Atomic uint16_t *)((char *)br + 14);
#define GIVE(b)                                                                                                        \
  do {                                                                                                                 \
    struct io_uring_buf *x = &br[tail++ & (NB - 1)];                                                                   \
    x->addr = (uint64_t)(uintptr_t)(mem + (size_t)(b) * MSG);                                                          \
    x->len = MSG;                                                                                                      \
    x->bid = (uint16_t)(b);                                                                                            \
  } while (0)
  for (int i = 0; i < NB; i++) GIVE(i);
  atomic_store_explicit(pt, tail, memory_order_release);
#define ARM(f)                                                                                                         \
  do {                                                                                                                 \
    struct io_uring_sqe *z = ring_sqe(&r);                                                                             \
    z->opcode = IORING_OP_RECV;                                                                                        \
    z->fd = (f);                                                                                                       \
    z->flags = IOSQE_BUFFER_SELECT;                                                                                    \
    z->ioprio = IORING_RECV_MULTISHOT;                                                                                 \
    z->user_data = (uint64_t)(f) << 24 | 1;                                                                            \
  } while (0)
  struct io_uring_sqe *s = ring_sqe(&r);
  s->opcode = IORING_OP_ACCEPT;
  s->fd = l;
  s->user_data = 0;
  for (;;) {
    int k;
    do k = ring_enter(&r, 1);
    while (k == -EINTR);
    unsigned c = ring_ready(&r);
    if (c > (unsigned)evs) c = (unsigned)evs;
    for (unsigned i = 0; i < c; i++) {
      struct io_uring_cqe q = *ring_peek(&r, i);
      int fd = (int)(q.user_data >> 24), op = (int)(q.user_data & 255);
      if (op == 0) {
        came();
        s = ring_sqe(&r);
        s->opcode = IORING_OP_ACCEPT;
        s->fd = l;
        s->user_data = 0;
        ARM(q.res);
        continue;
      }
      if (op == 2) {
        GIVE((q.user_data >> 8) & 0xffff);
        if (q.res < 0) DIE("send");
        continue;
      }
      if (q.res > 0) {
        unsigned b = q.flags >> 16;
        s = ring_sqe(&r);
        s->fd = fd;
        s->addr = (uint64_t)(uintptr_t)(mem + (size_t)b * MSG);
        s->opcode = IORING_OP_SEND;
        s->len = (uint32_t)q.res;
        s->msg_flags = MSG_NOSIGNAL;
        s->user_data = (uint64_t)fd << 24 | (uint64_t)b << 8 | 2;
      } else if (q.res != -ENOBUFS) {
        close(fd);
        continue;
      }
      if (!(q.flags & IORING_CQE_F_MORE)) ARM(fd);
    }
    atomic_store_explicit(pt, tail, memory_order_release);
    ring_seen(&r, c);
  }
}
static void uring(int l, int conns) {
  ring r;
  unsigned n = 1;
  while (n < (unsigned)conns + 1 && n < 4096) n *= 2;
  if (ring_open(&r, n)) DIE("ring");
  char *mem = malloc((size_t)(conns + 64) * MSG);
  struct io_uring_sqe *s = ring_sqe(&r);
  s->opcode = IORING_OP_ACCEPT;
  s->fd = l;
  s->user_data = 0;
  for (;;) {
    int k;
    do k = ring_enter(&r, 1);
    while (k == -EINTR);
    unsigned c = ring_ready(&r);
    for (unsigned i = 0; i < c; i++) {
      struct io_uring_cqe q = *ring_peek(&r, i);
      int fd = (int)(q.user_data >> 8), op = (int)(q.user_data & 255);
      if (op == 0) {
        s = ring_sqe(&r);
        s->opcode = IORING_OP_ACCEPT;
        s->fd = l;
        s->user_data = 0;
        fd = q.res;
        came();
      } else if (q.res <= 0) {
        close(fd);
        continue;
      }
      s = ring_sqe(&r);
      s->fd = fd;
      s->addr = (uint64_t)(uintptr_t)(mem + (size_t)fd * MSG);
      if (op == 1) {
        s->opcode = IORING_OP_SEND;
        s->len = (uint32_t)q.res;
        s->msg_flags = MSG_NOSIGNAL;
        s->user_data = (uint64_t)fd << 8 | 2;
      } else {
        s->opcode = IORING_OP_RECV;
        s->len = MSG;
        s->user_data = (uint64_t)fd << 8 | 1;
      }
    }
    ring_seen(&r, c);
  }
}
static void pkg(int be, int port, int conns) {
  int64_t io = pion_aio_open(be, conns * 2 + 64, 1), l = pion_aio_listen(io, "127.0.0.1", 9, port),
          b = pion_aio_batch_open(io, conns + 1024, bufsz);
  static pion_aio_done d[256];
  if (io < 0 || l < 0 || b < 0 || pion_aio_backend(io) != be) DIE("pkg");
  int na = getenv("ACC") ? atoi(getenv("ACC")) : 1;
  for (int i = 0; i < na; i++) pion_aio_batch_submit(b, PION_AIO_ACCEPT, l, 0, 0, 0, 0, 0);
  for (;;) {
    int n = pion_aio_batch_wait(b, d, evs, -1);
    if (n < 0) DIE("wait");
    for (int i = 0; i < n; i++) {
      pion_aio_done *x = &d[i];
      int64_t r = 1;
      if (x->kind == PION_AIO_ACCEPT) {
        if (x->res < 0) DIE("accept");
        came();
        r = pion_aio_batch_submit(b, PION_AIO_RECV, x->made, pion_aio_batch_buf(b), 0, -1, 0, 0);
        pion_aio_batch_submit(b, PION_AIO_ACCEPT, l, 0, 0, 0, 0, 0);
      } else if (x->res < (x->kind == PION_AIO_RECV || x->kind == PION_AIO_RECV_ALL)) {
        pion_aio_batch_free(b, x->buf);
        pion_aio_close(io, x->target);
      } else if (x->kind == PION_AIO_RECV || x->kind == PION_AIO_RECV_ALL)
        r = pion_aio_batch_submit(b, PION_AIO_SEND, x->target, x->buf, 0, x->res, 0, 0);
      else
        r = pion_aio_batch_submit(b, PION_AIO_RECV, x->target, x->buf, 0, -1, 0, 0);
      if (r < 0) {
        fprintf(stderr, "submit %lld\n", (long long)r);
        exit(1);
      }
    }
  }
}
static void pkgall(int be, int port, int conns) {
  int64_t io = pion_aio_open(be, conns * 2 + 64, 1), l = pion_aio_listen(io, "127.0.0.1", 9, port),
          b = pion_aio_batch_open(io, 2 * conns + 1024, bufsz);
  static pion_aio_done d[256];
  if (io < 0 || l < 0 || b < 0 || pion_aio_backend(io) != be) DIE("pkg");
  int na = getenv("ACC") ? atoi(getenv("ACC")) : 1;
  for (int i = 0; i < na; i++) pion_aio_batch_submit(b, PION_AIO_ACCEPT, l, 0, 0, 0, 0, 0);
  for (;;) {
    int n = pion_aio_batch_wait(b, d, evs, -1);
    if (n < 0) DIE("wait");
    for (int i = 0; i < n; i++) {
      pion_aio_done *x = &d[i];
      int64_t r = 1;
      if (x->kind == PION_AIO_ACCEPT) {
        if (x->res < 0) DIE("accept");
        came();
        r = pion_aio_batch_submit(b, PION_AIO_RECV_ALL, x->made, 0, 0, 0, 0, 0);
        pion_aio_batch_submit(b, PION_AIO_ACCEPT, l, 0, 0, 0, 0, 0);
      } else if (x->res < (x->kind == PION_AIO_RECV || x->kind == PION_AIO_RECV_ALL)) {
        pion_aio_batch_free(b, x->buf);
        pion_aio_close(io, x->target);
      } else if (x->kind == PION_AIO_RECV || x->kind == PION_AIO_RECV_ALL)
        r = pion_aio_batch_submit(b, PION_AIO_SEND, x->target, x->buf, 0, x->res, 0, 0);
      else
        pion_aio_batch_free(b, x->buf);
      if (r < 0) {
        fprintf(stderr, "submit %lld\n", (long long)r);
        exit(1);
      }
    }
  }
}
typedef struct {
  int64_t io, c;
} dj;
static void *dir_one(void *v) {
  dj j = *(dj *)v;
  free(v);
  char b[MSG];
  for (;;) {
    int n = pion_aio_recv(j.io, j.c, b, MSG, -1);
    if (n <= 0 || pion_aio_send(j.io, j.c, b, n, -1)) break;
  }
  pion_aio_close(j.io, j.c);
  return 0;
}
/* a thread for each connection, direct calls: what a task of the package does
 */
static void dir(int port) {
  int64_t io = pion_aio_open(PION_AIO_THREADS, 64, 1), l = pion_aio_listen(io, "127.0.0.1", 9, port);
  pthread_attr_t a;
  pthread_attr_init(&a);
  if (getenv("SMALL")) pthread_attr_setstacksize(&a, 65536);
  for (;;) {
    int64_t c = pion_aio_accept(io, l, -1);
    if (c < 0) DIE("accept");
    dj *j = malloc(sizeof *j);
    *j = (dj){io, c};
    pthread_t t;
    if (pthread_create(&t, &a, dir_one, j)) DIE("thread");
    pthread_detach(t);
  }
}
static int lst(int port) {
  int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;
  struct sockaddr_in in = {
      .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  if (bind(s, (void *)&in, sizeof in) || listen(s, 4096)) DIE("listen");
  return s;
}
// `poller` for more than one core: a thread and an epoll for each, and the first one hands out the clients in turn
static int eps[64], neps;
static void *poller_of(void *v) {
  int me = (int)(long)v, l = want;
  struct epoll_event ev[256];
  char b[MSG];
  cpu_set_t all, one;
  sched_getaffinity(0, sizeof all, &all);
  for (int i = 0, k = 0; i < CPU_SETSIZE; i++)
    if (CPU_ISSET(i, &all) && k++ == me) {
      CPU_ZERO(&one);
      CPU_SET(i, &one);
      sched_setaffinity(0, sizeof one, &one);
      break;
    }
  for (int next = 0;;) {
    int n = epoll_wait(eps[me], ev, 256, -1);
    for (int i = 0; i < n; i++) {
      int fd = ev[i].data.fd, c;
      if (fd == l) {
        while ((c = accept4(l, 0, 0, SOCK_NONBLOCK)) >= 0) {
          struct epoll_event e = {.events = EPOLLIN, .data.fd = c};
          epoll_ctl(eps[next++ % neps], EPOLL_CTL_ADD, c, &e);
        }
        continue;
      }
      ssize_t k = read(fd, b, MSG);
      if (k < 0 && errno == EAGAIN) continue;
      if (k <= 0) {
        close(fd);
        continue;
      }
      if (write(fd, b, (size_t)k) != k) abort();
    }
  }
}
static void pollers(int l) {
  cpu_set_t all;
  sched_getaffinity(0, sizeof all, &all);
  neps = CPU_COUNT(&all);
  want = l;
  fcntl(l, F_SETFL, O_NONBLOCK);
  for (int i = 0; i < neps; i++) eps[i] = epoll_create1(0);
  struct epoll_event e = {.events = EPOLLIN, .data.fd = l};
  epoll_ctl(eps[0], EPOLL_CTL_ADD, l, &e);
  pthread_t t;
  for (long i = 1; i < neps; i++) pthread_create(&t, 0, poller_of, (void *)i);
  poller_of(0);
}
int main(int c, char **v) {
  if (c < 4) return 2;
  int p = atoi(v[2]), n = atoi(v[3]);
  want = n;
  et = !!getenv("ET");
  if (getenv("TWO")) two = 1;
  if (getenv("NODELAY")) nodelay = 1;
  if (getenv("EV")) evs = atoi(getenv("EV"));
  if (getenv("BUF")) bufsz = atoi(getenv("BUF"));
  if (getenv("OWN")) {
    own = 1;
    each = mmap(0, (size_t)(n + 64) * bufsz, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (getenv("HUGE")) madvise(each, (size_t)(n + 64) * bufsz, 14);
  }
  if (!strcmp(v[1], "dir"))
    dir(p);
  else if (!strcmp(v[1], "poller"))
    poller(lst(p));
  else if (!strcmp(v[1], "pollers"))
    pollers(lst(p));
  else if (!strcmp(v[1], "uring"))
    uring(lst(p), n);
  else if (!strcmp(v[1], "uring-ms"))
    uring_ms(lst(p));
  else if (!strncmp(v[1], "all-", 4))
    pkgall(!strcmp(v[1], "all-uring") ? PION_AIO_URING : PION_AIO_EPOLL, p, n);
  else
    pkg(!strcmp(v[1], "pkg-uring")    ? PION_AIO_URING
        : !strcmp(v[1], "pkg-epoll")  ? PION_AIO_EPOLL
        : !strcmp(v[1], "pkg-single") ? PION_AIO_SINGLE
                                      : PION_AIO_THREADS,
        p, n);
}
