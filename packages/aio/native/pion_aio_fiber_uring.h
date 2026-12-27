/* The ring of a thread with tasks of its own is io_uring. A part of `pion_aio_fiber.h`. A thread without one (RINGLESS) turns
 * off to `pion_aio_fiber_epoll.h` in each function that every task comes through. */
static void epoll_ask(sched *s, int64_t wait);
static AWAY int32_t epoll_poll(int fd, short events, slot *of, int64_t deadline);
static int32_t epoll_file(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at);
static void epoll_part(on_fd *x);
/* The kernel may still write to the buffers of its tasks, so nobody can be told to go on. */
static _Noreturn void ring_lost(const ring *r) { wait_failed("io_uring", -r->broken); }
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
  gap(13);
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

/* How many of those told of from `had` on had been waiting since before the ring was asked last, that is until turn `before`. */
static unsigned ring_waited(const ring *r, unsigned had, unsigned told, int64_t before) {
  unsigned n = 0;
  for (unsigned at = *r->cq_head + had, end = *r->cq_head + told; at != end; at++) {
    uint64_t of = r->cqes[at & r->cq_mask].user_data;
    n += of && of != UD_BELL && ((const fiber *)(uintptr_t)of)->turn <= before;
  }
  return n;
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
  unsigned told = ring_ready(r), had = told;
  int alone = !s->crewed && !s->seats, fed = 0, later = has_enough(s); /* `later`: the kernel only takes what is new */
  const int64_t before = s->asked;
  s->asked = s->switches;
  if (!told) wait = timer_wait(s, wait);
  int32_t sleeps = !told && wait;
  int quiet = ring_quiet(r) && !s->batches; /* what comes for a batch waits until this thread enters the kernel, and shows nowhere */
  if (!r->broken && (sleeps || r->tail != r->sent || !(later || quiet))) {
    if (sleeps) falls_asleep(s);
    r->broken = ring_enter(r, sleeps, wait == FOREVER ? -1 : wait, later ? 0 : IORING_ENTER_GETEVENTS);
    if (sleeps) wakes_up(s);
    s->enters++;
    told = ring_ready(r);
    if (!later) {
      s->owed = 2 * (int32_t)(told > TURN ? told : TURN);
      s->far = !r->few && told > 2 * TURN; /* see `uring_step` */
    }
    /* Linux 7.0 tells of some 20 at a time that had to wait, and does not say that there are more. For crews all need a place
     * in the line. Else this only matters where it is so, and counts those that waited: the others were done at once. */
    while (!later && !r->broken && (is_apart(s) ? told - had : alone && r->few ? ring_waited(r, had, told, before) : 0) >= 16) {
      had = told;
      r->broken = ring_enter(r, 0, 0, IORING_ENTER_GETEVENTS);
      s->enters++;
      told = ring_ready(r);
    }
  }
  if (r->broken) ring_lost(r);
  if (s->crewed || s->timers) s->now = turns_now(); /* nobody else needs it */
  fiber *others = NULL, **end = &others;
  for (unsigned n = s->crewed || told < (unsigned)turns_of(s) ? told : (unsigned)turns_of(s); n > 0; n--) {
    struct io_uring_cqe c = r->cqes[*r->cq_head & r->cq_mask];
    atomic_store_explicit((_Atomic unsigned *)r->cq_head, *r->cq_head + 1, memory_order_release);
    if (c.user_data == UD_BELL) {
      s->armed = 0;
      drain(s->wake_fd);
      sched_heard(s);
    } else if (c.user_data) {
      fiber *f = (fiber *)(uintptr_t)c.user_data;
      fed = 1;
      if (alone && f->turn > before) { /* it was done as soon as it was handed in: whoever had to wait goes first */
        f->res = c.res;
        *end = f;
        end = &f->next;
      } else fiber_got(f, c.res);
    }
  }
  *end = NULL;
  for (fiber *f = others, *next; f; f = next) {
    next = f->next;
    fiber_got(f, f->res);
  }
  if (!s->seats) crews_fed(s, fed);
  fiber *f;
  for (int left = timer_turn((int32_t)told); (f = timer_due(s, left)); left--)
    op_cancel(f); /* the kernel takes it back with the next question, and only then the task goes on */
  if (s->crewed) s->owed = 0; /* it is asked each turn */
}

/* What lies there already is given to it at once, and does not only wake it up to fetch that when its turn has come. In one line
 * nobody goes in front of anybody else by that (`ring_ask`), and those of a crew have their time and no more. */
static int takes_at_once(const sched *s, const fiber *f) { return s->crewed ? s->now < f->until : !s->seats; }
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
  /* What lies there already is not given to it at once where that would let it go in front of all who wait. Not known before
   * 5.19. */
  if (opcode == IORING_OP_RECV && !takes_at_once(s, me)) {
    WAITS_FIRST();
    if (r->tells) q->ioprio = IORING_RECVSEND_POLL_FIRST;
  }
  if (!s->crewed) me->turn = s->switches;
  q->user_data = (uint64_t)(uintptr_t)me;
  timer_on(s, me, deadline);
  me->in_ring = 1;
  gap(12);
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
static AWAY int32_t fiber_poll(int fd, short events, slot *of, int64_t deadline) { /* `fiber_recv` may come here from another thread than before */
  if (RINGLESS(t_sched)) return epoll_poll(fd, events, of, deadline);
  int both = -1;
  if (of->shared && (both = with_bell(of, (uint32_t)events)) < 0) return both;
  int32_t r = fiber_op(IORING_OP_POLL_ADD, both < 0 ? fd : both, 0, 0, 0, both < 0 ? (uint32_t)events : POLLIN, deadline);
  if (both >= 0) close(both);
  return r > 0 ? 0 : r;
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
  *n = SLOW_WRITE(kind) ? len : file_now(kind, s, p, len, at); /* none in a test, see `pion_aio_test_at_once` */
  if (SLOW_WRITE(kind) > 0) usleep((useconds_t)SLOW_WRITE(kind) * 1000);
  while (SLOW_WRITE(kind) < 0 && now_ns() - t < 2 * WRITE_LONG) {}
  int64_t now = now_ns(), took = now - t;
  if (took > most) {
    if (slept >= 0 && WAITED(naps() > slept)) w->write_rest = now + 100 * took;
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
    fiber_turn_amid();
    return n;
  }
  me->firm = 1;
  n = fiber_op(kind == PION_AIO_READ ? IORING_OP_READ : kind == PION_AIO_WRITE ? IORING_OP_WRITE : IORING_OP_FSYNC, s->fd, (uint64_t)(uintptr_t)p, (uint32_t)len, (uint64_t)at, 0, FOREVER);
  me->firm = 0;
  return n == -EAGAIN ? file_now(kind, s, p, len, at) : n; /* a file system that cannot start it without waiting */
}
