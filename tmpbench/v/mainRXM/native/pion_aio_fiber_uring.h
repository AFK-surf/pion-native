/* The ring of a thread with tasks of its own is io_uring. A part of `pion_aio_fiber.h`. */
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
  if (f->in_ring == ONLY_TIME) { fiber_got(f, -ECANCELED); return; }
  struct io_uring_sqe *q = fiber_sqe(&f->on->r);
  q->opcode = IORING_OP_ASYNC_CANCEL;
  q->addr = (uint64_t)(uintptr_t)f;
}

typedef struct stand {
  fiber *who;                 /* waits for it */
  int32_t armed, over, left;  /* the kernel has it; nothing more comes (below 0: why); nobody wants it any more */
  int32_t first, last;        /* the pieces that came */
} stand;
static void piece_back(sched *w, int bid);
static void stand_came(sched *w, stand *x, int32_t res, uint32_t flags) {
  if (!(flags & IORING_CQE_F_MORE)) x->armed = 0;
  if (flags & IORING_CQE_F_BUFFER) {
    int b = (int)(flags >> IORING_CQE_BUFFER_SHIFT);
    if (res <= 0 || x->left) piece_back(w, b);
    else {
      w->from[b] = 0;
      w->much[b] = res;
      w->behind[b] = -1;
      if (x->first < 0) x->first = b;
      else w->behind[x->last] = (int16_t)b;
      x->last = b;
    }
  }
  if (!res) x->over = 1;
  else if (res < 0 && res != -ENOBUFS && res != -EINTR && res != -EAGAIN) x->over = res;
  if (x->left) { if (!x->armed) free(x); return; }
  fiber *f = x->who;
  x->who = NULL;
  if (f) fiber_got(f, 1);
}
/* `wait`: so long until something came, at most, in ns; 0 not at all. */
static void sched_ask(sched *s, int64_t wait) {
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
  if (!r->broken && (r->tail != r->sent || !told || !later)) {
    if (!told) wait = timer_wait(s, wait);
    int32_t sleeps = !told && wait;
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
    } else if (c.user_data & 2) {
      stand_came(s, (stand *)(uintptr_t)(c.user_data & ~(uint64_t)3), c.res, c.flags);
    } else if (c.user_data) {
      fiber_got((fiber *)(uintptr_t)c.user_data, c.res);
    }
  }
  if (!s->timers) return;
  int64_t now = now_ns();
  int left = told < TURN ? TURN - (int)told : 0; /* what is left of the turn, at least a quarter: many that go on at once stay in step from then on */
  if (left < TURN / 4) left = TURN / 4;
  for (fiber *f; left-- > 0 && (f = s->timers) && f->lim.until <= now;) {
    timer_off(s, f); /* the kernel takes it back with the next question, and only then the task goes on */
    op_cancel(f);
  }
}

/* One operation of the kernel: what it answered. `deadline`: it is canceled then. The kernel is not told of that: a second
 * entry for a limit that hardly ever passes would cost two thirds of the wait. Nothing here asks the ring, so what others
 * tell this thread meanwhile is heard once the task has stopped. */
static int32_t fiber_op(int32_t opcode, int fd, uint64_t addr, uint32_t len, uint64_t off, uint32_t flags, int64_t deadline) {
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

static int32_t fiber_sleep(int64_t deadline) {
  sched *s = t_sched;
  fiber *me = s->cur;
  timer_on(s, me, deadline);
  me->in_ring = ONLY_TIME;
  fiber_park(s);
  return me->res;
}
static int32_t fiber_poll(int fd, short events, int bell, int64_t deadline) {
  (void)bell; /* `shutdown` wakes everybody here */
  int32_t r = fiber_op(IORING_OP_POLL_ADD, fd, 0, 0, 0, (uint32_t)events, deadline);
  return r > 0 ? 0 : r;
}
static int32_t fiber_why(int32_t res, slot *s, io_t *io, task *t, int64_t deadline);
static int32_t fiber_send(slot *s, task *t, const uint8_t *p, int32_t len, int64_t deadline) {
  for (int32_t done = 0; done < len;) {
    if (take_cancel(t)) return CANCELED;
    int32_t n = fiber_op(IORING_OP_SEND, s->fd, (uint64_t)(uintptr_t)(p + done), (uint32_t)(len - done), 0, MSG_NOSIGNAL, deadline);
    if (n >= 0) done += n;
    else if ((n = fiber_why(n, s, NULL, t, deadline))) return n;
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
/* Whether it was done, `n` as `fiber_file` answers. */
static int file_at_once(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at, int32_t *n) {
  if (s->direct) return 0;
  if (kind == PION_AIO_READ) {
    if (t_sched->nready >= READ_TOGETHER) return 0;
    *n = (int32_t)preadv2(s->fd, &(struct iovec){p, (size_t)len}, 1, at, RWF_NOWAIT);
    return *n >= 0;
  }
  sched *w = t_sched;
  int64_t t = now_ns();
  if (kind != PION_AIO_WRITE || len > WRITE_SMALL || t < w->write_rest) return 0;
  int64_t slept = t < w->write_watch ? naps() : -1;
  *n = (int32_t)pwrite(s->fd, p, (size_t)len, at);
  if (*n < 0) *n = -errno;
  if (SLOW_WRITE() > 0) usleep((useconds_t)SLOW_WRITE() * 1000);
  while (SLOW_WRITE() < 0 && now_ns() - t < 2 * WRITE_LONG) {}
  int64_t now = now_ns(), took = now - t;
  if (took > WRITE_LONG) {
    if (slept >= 0 && naps() > slept) w->write_rest = now + 100 * took;
    w->write_watch = now + 200 * took;
  }
  return 1; /* also if it failed: then it is known why */
}
/* As `pread`, `pwrite` and `fsync` answer, or -errno. A cancel does not end it, as it does not end those. */
static int32_t fiber_file(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at) {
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
