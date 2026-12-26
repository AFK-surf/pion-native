/* The ring of a thread with tasks of its own is io_uring. A part of `pion_aio_fiber.h`. A thread without one (RINGLESS) turns
 * off to `pion_aio_fiber_epoll.h` in each function that every task comes through. */
static void epoll_ask(sched *s, int64_t wait);
static AWAY int32_t epoll_poll(int fd, short events, const slot *of, int64_t deadline);
static int32_t epoll_file(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at);
static void epoll_part(on_fd *x);
/* The kernel may still write to the buffers of its tasks, so nobody can be told to go on. */
static _Noreturn void ring_lost(const ring *r) {
  fprintf(stderr, "aio: io_uring failed: %s\n", strerror(-r->broken));
  abort();
}
static struct io_uring_sqe *fiber_sqe(ring *r) {
  struct io_uring_sqe *q = ring_sqe(r);
  if (!q) ring_lost(r);
  return q;
}
static void fiber_got(fiber *f, int32_t res) {
  timer_off(f->on, f);
  f->res = res;
  f->in_ring = 0;
  fiber_ready(f);
}
static void op_cancel(fiber *f) {
  if (f->in_ring != 1) {
    if (f->in_ring == IN_SET) epoll_part(f->wait);
    fiber_got(f, -ECANCELED);
    return;
  }
  struct io_uring_sqe *q = fiber_sqe(&f->on->r);
  q->opcode = IORING_OP_ASYNC_CANCEL;
  q->addr = (uint64_t)(uintptr_t)f;
}

/* See `sched_ask`. */
static void ring_ask(sched *s, int64_t wait) {
  if (RINGLESS(s)) { epoll_ask(s, wait); return; }
  ring *r = &s->r;
  s->unasked = 0;
  if (!s->armed) {
    struct io_uring_sqe *q = fiber_sqe(r);
    q->opcode = IORING_OP_POLL_ADD;
    q->fd = s->wake_fd;
    q->poll32_events = POLLIN;
    q->user_data = UD_BELL;
    s->armed = 1;
  }
  unsigned told = ring_ready(r);
  int later = has_enough(s); /* then the kernel only takes what is new */
  if (!told) wait = timer_wait(s, wait);
  int32_t sleeps = !told && wait;
  int quiet = ring_quiet(r) && !s->batches; /* what comes for a batch waits until this thread enters the kernel, and shows nowhere */
  if (!r->broken && (sleeps || r->tail != r->sent || !(later || quiet))) {
    if (sleeps) atomic_store_explicit(&s->asleep, 1, memory_order_relaxed);
    r->broken = ring_enter(r, sleeps, wait == FOREVER ? -1 : wait, later ? 0 : IORING_ENTER_GETEVENTS);
    if (sleeps) atomic_store_explicit(&s->asleep, 0, memory_order_relaxed);
    s->enters++;
    told = ring_ready(r);
    if (!later) {
      s->owed = 2 * (int32_t)(told > TURN ? told : TURN);
      s->far = !r->few && told > 2 * TURN; /* see `uring_step` */
    }
  }
  if (r->broken) ring_lost(r);
  for (unsigned n = told < TURN ? told : TURN; n > 0; n--) {
    struct io_uring_cqe c = r->cqes[*r->cq_head & r->cq_mask];
    atomic_store_explicit((_Atomic unsigned *)r->cq_head, *r->cq_head + 1, memory_order_release);
    if (c.user_data == UD_BELL) {
      s->armed = 0;
      drain(s->wake_fd);
      sched_heard(s);
    } else if (c.user_data) {
      fiber_got((fiber *)(uintptr_t)c.user_data, c.res);
    }
  }
  if (!s->timers) return;
  int64_t now = now_ns();
  fiber *f;
  for (int left = timer_turn((int32_t)told); (f = timer_over(s, now, left)); left--) {
    timer_off(s, f); /* the kernel takes it back with the next question, and only then the task goes on */
    op_cancel(f);
  }
}

/* One operation of the kernel: what it answered. `deadline`: it is canceled then. The kernel is not told of that: a second
 * entry for a limit that hardly ever passes would cost two thirds of the wait. Nothing here asks the ring, so what others
 * tell this thread meanwhile is heard once the task has stopped. */
static AWAY int32_t fiber_op(int32_t opcode, int fd, uint64_t addr, uint32_t len, uint64_t off, uint32_t flags, int64_t deadline) {
  sched *s = t_sched;
  ring *r = &s->r;
  fiber *me = s->cur;
  struct io_uring_sqe *q = fiber_sqe(r);
  q->opcode = (uint8_t)opcode;
  q->fd = fd;
  q->addr = addr;
  q->len = len;
  q->off = off;
  q->msg_flags = flags;
  /* Never at once, though something may lie there: that would let it go in front of all who wait. Not known before 5.19. */
  if (opcode == IORING_OP_RECV && r->tells) q->ioprio = IORING_RECVSEND_POLL_FIRST;
  q->user_data = (uint64_t)(uintptr_t)me;
  timer_on(s, me, deadline);
  me->in_ring = 1;
  fiber_park(s);
  return me->res;
}

static AWAY int32_t fiber_sleep(int64_t deadline) {
  sched *s = t_sched;
  fiber *me = s->cur;
  timer_on(s, me, deadline);
  me->in_ring = ONLY_TIME;
  fiber_park(s);
  return me->res;
}
static int32_t fiber_poll(int fd, short events, slot *of, int64_t deadline) {
  if (RINGLESS(t_sched)) return epoll_poll(fd, events, of, deadline);
  int32_t r = fiber_op(IORING_OP_POLL_ADD, fd, 0, 0, 0, (uint32_t)events, deadline);
  return r > 0 ? 0 : r;
}
static AWAY int32_t fiber_why(int32_t res, slot *s, io_t *io, task *t, int64_t deadline);
static int32_t fiber_send(slot *s, task *t, const uint8_t *p, int32_t len, int64_t deadline) {
  fiber *me = t_sched->cur;
  if (take_cancel(t)) return CANCELED; /* behind a wait `fiber_why` asks for that */
  for (int32_t done = 0; done < len;) {
    me->roams = 1;
    int32_t n = fiber_op(IORING_OP_SEND, s->fd, (uint64_t)(uintptr_t)(p + done), (uint32_t)(len - done), 0, MSG_NOSIGNAL, deadline);
    me->roams = 0;
    if (n > 0 && (done += n) == len) break;
    if ((n = fiber_why(n < 0 ? n : 0, s, NULL, t, deadline))) return n;
  }
  return 0;
}

/* What goes through the page cache is done at once: the ring gives a write to one of the kernel's threads, some ten times
 * the work of a small one. A read that would wait for the disk says so. For a write ext4 has no such answer and btrfs gives
 * it always, yet one may wait, behind too much that is not on the disk yet. After one that took longer than `WRITE_LONG` the
 * next ones are watched, and once one of those really slept (on a busy machine the thread may just not have had its turn),
 * the ring gets them for a hundred times as long: the thread stands still for some hundredth of the time. */
#define READ_TOGETHER 8 /* with so many others ready their reads go to the ring in one call, which is cheaper than a call each */
/* How often this thread gave up its turn by itself. */
static int64_t naps(void) {
  struct rusage u;
  return getrusage(RUSAGE_THREAD, &u) ? 0 : u.ru_nvcsw;
}
/* Whether it was done, `n` as `fiber_file` answers. `most`: ns, longer than that is long. */
static int file_watched(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at, int64_t most, int32_t *n) {
  sched *w = t_sched;
  int64_t t = now_ns();
  if (len > WRITE_SMALL || t < w->write_rest) return 0;
  int64_t slept = t < w->write_watch ? naps() : -1;
  *n = file_now(kind, s, p, len, at);
  if (SLOW_WRITE() > 0) usleep((useconds_t)SLOW_WRITE() * 1000);
  while (SLOW_WRITE() < 0 && now_ns() - t < 2 * WRITE_LONG) {}
  int64_t now = now_ns(), took = now - t;
  if (took > most) {
    if (slept >= 0 && naps() > slept) w->write_rest = now + 100 * took;
    w->write_watch = now + 200 * took;
  }
  return 1; /* also if it failed: then it is known why */
}
static int read_at_once(slot *s, uint8_t *p, int32_t len, int64_t at, int32_t *n) {
  *n = (int32_t)preadv2(s->fd, &(struct iovec){p, (size_t)len}, 1, at, RWF_NOWAIT);
  return *n >= 0;
}
static int file_at_once(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at, int32_t *n) {
  if (s->direct || kind == PION_AIO_SYNC) return 0;
  if (kind == PION_AIO_READ) return t_sched->nready < READ_TOGETHER && read_at_once(s, p, len, at, n);
  return file_watched(kind, s, p, len, at, WRITE_LONG, n);
}
/* As `pread`, `pwrite` and `fsync` answer, or -errno. A cancel does not end it, as it does not end those. */
static int32_t fiber_file(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at) {
  if (RINGLESS(t_sched)) return epoll_file(kind, s, p, len, at);
  fiber *me = t_sched->cur;
  int32_t n;
  if (file_at_once(kind, s, p, len, at, &n)) {
    AT_ONCE();
    fiber_turn();
    return n;
  }
  me->firm = 1;
  n = fiber_op(kind == PION_AIO_READ ? IORING_OP_READ : kind == PION_AIO_WRITE ? IORING_OP_WRITE : IORING_OP_FSYNC, s->fd, (uint64_t)(uintptr_t)p, (uint32_t)len, (uint64_t)at, 0, FOREVER);
  me->firm = 0;
  return n == -EAGAIN ? file_now(kind, s, p, len, at) : n; /* a file system that cannot start it without waiting */
}
