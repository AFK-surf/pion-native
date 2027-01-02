/* The ring of a thread with tasks of its own is io_uring. A part of `pion_aio_fiber.h`. A thread without one (RINGLESS) turns
 * off to `pion_aio_fiber_epoll.h` in each function that every task comes through. */
static void epoll_ask(sched *s, int64_t wait);
static AWAY int32_t epoll_poll(int fd, short events, slot *of, int64_t deadline);
static void epoll_part(on_fd *x);
static int32_t epoll_put(int set, int fd, uint32_t what, uint64_t h);
static void aio_drain(sched *s);
static void ring_drain_overflow(sched *s);
/* The kernel may still write to the buffers of its tasks, so nobody can be told to go on. */
static _Noreturn void ring_lost(const ring *r) { wait_failed("io_uring", -r->broken); }
static struct io_uring_sqe *fiber_sqe(sched *s) {
  ring *r = &s->r;
  if (r->tail - r->sent >= r->sq_size) {
    for (int tries = 0; !r->broken && r->tail - r->sent >= r->sq_size; tries++) {
      r->broken = ring_enter(r, 0, -1, IORING_ENTER_GETEVENTS);
      if (tries > 1000) r->broken = -EAGAIN;
      if (tries > 10) nanosleep(&(struct timespec){0, 100000}, NULL);
    }
    if (r->broken) ring_lost(r);
    if (r->shown && (atomic_load_explicit((_Atomic unsigned *)r->shown, memory_order_relaxed) & IORING_SQ_CQ_OVERFLOW))
      ring_drain_overflow(s);
  }
  struct io_uring_sqe *q = ring_sqe(r);
  if (!q) ring_lost(r);
  return q;
}
static void fiber_got(fiber *f, int32_t res) {
  sched *s = f->on;
  if (f->in_ring == 1) s->ring_ops--;
  timer_off(s, f);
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
  sched *s = f->on;
  /* All requests of a task have one name, so up to Linux 5.16 a cancel may stop at one that is over (`name_of`). That is rare here: a thread of
   * the kernel gets a request of a task only when there was no memory to wait with, or once it was woken for nothing, as a rule 128 times. A
   * name of its own for each would cost every wait something. So the kernel is asked again until this wait is over. */
  if (!s->r.tells) {
    timer_off(s, f);
    timer_on(s, f, now_ns() + ASKS_AGAIN);
  }
  struct io_uring_sqe *q = fiber_sqe(s);
  q->opcode = IORING_OP_ASYNC_CANCEL;
  q->addr = (uint64_t)(uintptr_t)f;
#ifdef PION_AIO_TESTING
  if (atomic_load(&g_refuse_uring) == 11 && !(atomic_fetch_add(&g_cancels, 1) & 1)) q->addr = 0; /* nothing waits by that name */
#endif
}

/* How many of those told of from `had` on had been waiting since before the ring was asked last, that is until turn `before`. */
static unsigned ring_waited(const ring *r, unsigned had, unsigned told, int64_t before) {
  unsigned n = 0;
  for (unsigned at = *r->cq_head + had, end = *r->cq_head + told; at != end; at++) {
    uint64_t of = r->cqes[at & r->cq_mask].user_data;
    n += IS_FIBER_UD(of) && ((const fiber *)(uintptr_t)of)->turn <= before;
  }
  return n;
}
/* Drain any CQ overflow into userspace before returning to user code, so an abandoned ring never leaves completions trapped in the kernel.
 * Always defers `sched_heard` / `aio_drain` to the caller so draining CQEs can never re-enter `fiber_sqe` -> `ring_drain_overflow`. */
static void ring_drain_overflow(sched *s) {
  ring *r = &s->r;
  while (!r->broken && r->shown && (atomic_load_explicit((_Atomic unsigned *)r->shown, memory_order_relaxed) & IORING_SQ_CQ_OVERFLOW)) {
    unsigned head = *r->cq_head, n = ring_ready(r);
    for (unsigned i = 0; i < n; i++) {
      struct io_uring_cqe c = r->cqes[(head + i) & r->cq_mask];
      if (c.user_data == UD_BELL) {
        s->armed = 0;
        drain(s->wake_fd);
        s->bell_missed = 1;
      } else if (c.user_data == UD_AIO) {
        s->aio.armed = 0;
        drain(s->aio.fd);
        s->aio_missed = 1;
      } else if (IS_FIBER_UD(c.user_data)) {
        fiber_got((fiber *)(uintptr_t)c.user_data, c.res);
      }
    }
    if (n) atomic_store_explicit((_Atomic unsigned *)r->cq_head, head + n, memory_order_release);
    r->broken = ring_enter(r, 0, -1, IORING_ENTER_GETEVENTS);
    s->enters++;
  }
  if (r->broken) ring_lost(r);
}
/* See `sched_ask`. */
static void ring_ask(sched *s, int64_t wait) {
  if (RINGLESS(s)) { epoll_ask(s, wait); return; }
  ring *r = &s->r;
  UNASK(s, 0);
  /* Drain any deferred notifications and arm UD_AIO if needed; UD_BELL is armed lazily right before sleeping. */
  while (s->bell_missed || s->aio_missed || (s->aio.inflight && !s->aio.armed)) {
    if (s->bell_missed) { s->bell_missed = 0; sched_heard(s); }
    if (s->aio_missed) { s->aio_missed = 0; aio_drain(s); }
    if (s->aio.inflight && !s->aio.armed) {
      struct io_uring_sqe *q = fiber_sqe(s);
      q->opcode = IORING_OP_POLL_ADD;
      q->fd = s->aio.fd;
      q->poll32_events = POLLIN;
      q->user_data = UD_AIO;
      s->aio.armed = 1;
    }
  }
  /* While UD_BELL is unarmed, pick up cross-thread wakes and cancels in userspace with zero syscalls. */
  if (!s->armed && (atomic_load_explicit(&s->posted, memory_order_relaxed) || atomic_load_explicit(&s->told, memory_order_relaxed)))
    sched_heard(s);
  if (wait && can_go(s)) wait = 0;
  unsigned told = ring_ready(r), had = told;
  int alone = !s->crewed, fed = 0, later = has_enough(s); /* `later`: the kernel only takes what is new */
  const int64_t before = s->asked;
  s->asked = s->switches;
  if (!told) wait = timer_wait(s, wait);
  int32_t sleeps = !told && wait;
  if (sleeps && !s->armed) {
    /* Arm UD_BELL lazily only right before sleeping. If wake_fd already holds an unconsumed count (from a busy-phase
     * wake, seat_call_by, soon_seen or stacks_lack), level-triggered POLL_ADD completes immediately in ring_enter,
     * which drains wake_fd and returns to sched_idle without blocking — avoiding a drain() syscall on every sleep. */
    sched_heard(s);
    if (can_go(s)) { wait = 0; sleeps = 0; }
    else {
      struct io_uring_sqe *q = fiber_sqe(s);
      q->opcode = IORING_OP_POLL_ADD;
      q->fd = s->wake_fd;
      q->poll32_events = POLLIN;
      q->user_data = UD_BELL;
      s->armed = 1;
      while (s->bell_missed || s->aio_missed) {
        if (s->bell_missed) { s->bell_missed = 0; sched_heard(s); }
        if (s->aio_missed) { s->aio_missed = 0; aio_drain(s); }
      }
      told = ring_ready(r);
      had = told;
      if (told || can_go(s) || (s->aio.inflight && !s->aio.armed)) { wait = 0; sleeps = 0; }
    }
  }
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
  unsigned head = *r->cq_head, n = s->crewed || told < (unsigned)turns_of(s) ? told : (unsigned)turns_of(s);
  for (unsigned i = 0; i < n; i++) {
    struct io_uring_cqe c = r->cqes[(head + i) & r->cq_mask];
    if (c.user_data == UD_BELL) {
      s->armed = 0;
      drain(s->wake_fd);
      s->bell_missed = 1;
    } else if (c.user_data == UD_AIO) {
      s->aio.armed = 0;
      drain(s->aio.fd);
      s->aio_missed = 1;
    } else if (IS_FIBER_UD(c.user_data)) {
      fiber *f = (fiber *)(uintptr_t)c.user_data;
      fed = 1;
      if (alone && f->turn > before) { /* it was done as soon as it was handed in: whoever had to wait goes first */
        if (f->in_ring == 1) s->ring_ops--;
        f->in_ring = 0;
        f->res = c.res;
        *end = f;
        end = &f->next;
      } else fiber_got(f, c.res);
    }
  }
  if (n) atomic_store_explicit((_Atomic unsigned *)r->cq_head, head + n, memory_order_release);
  *end = NULL;
  for (fiber *f = others, *next; f; f = next) {
    next = f->next;
    fiber_got(f, f->res);
  }
  if (r->shown && (atomic_load_explicit((_Atomic unsigned *)r->shown, memory_order_relaxed) & IORING_SQ_CQ_OVERFLOW))
    ring_drain_overflow(s);
  while (s->bell_missed || s->aio_missed) {
    if (s->bell_missed) { s->bell_missed = 0; sched_heard(s); }
    if (s->aio_missed) { s->aio_missed = 0; aio_drain(s); }
  }
  if (!s->seats) crews_fed(s, fed);
  fiber *f;
  for (int left = timer_turn((int32_t)told); (f = timer_due(s, left)); left--)
    op_cancel(f); /* the kernel takes it back with the next question, and only then the task goes on */
  if (s->crewed) s->owed = 0; /* it is asked each turn */
}

/* What lies there already is given to it at once, and does not only wake it up to fetch that when its turn has come. In one line
 * nobody in the same drained batch goes in front of a waiter by that (`ring_ask`, up to `turns_of(s)` entries), and those of a
 * crew have their time and no more. */
static int takes_at_once(const sched *s, const fiber *f) { return s->crewed ? s->now < f->until : 1; }
/* One operation of the kernel: what it answered. `deadline`: it is canceled then. The kernel is not told of that: a second
 * entry for a limit that hardly ever passes would cost two thirds of the wait. Nothing here asks the ring, so what others
 * tell this thread meanwhile is heard once the task has stopped. */
static AWAY int32_t fiber_op(int32_t opcode, int fd, uint64_t addr, uint32_t len, uint64_t off, uint32_t flags, slot *of, int64_t deadline) {
  sched *s = t_sched;
  ring *r = &s->r;
  fiber *me = s->cur;
  struct io_uring_sqe *q = fiber_sqe(s);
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
#ifdef HELD
  me->ring_slot = of;
#else
  (void)of;
#endif
  me->in_ring = 1;
  s->ring_ops++;
  gap(12);
  fiber_park(s);
#ifdef HELD
  me->ring_slot = NULL;
#endif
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
  int32_t r = fiber_op(IORING_OP_POLL_ADD, both < 0 ? fd : both, 0, 0, 0, both < 0 ? (uint32_t)events : POLLIN, of, deadline);
  if (both >= 0) close(both);
  return r > 0 ? 0 : r;
}

#ifdef HELD
/* With `g_watch_lock`: drain completions already in `old` (userspace only, no syscall) and wake all other fibers that waited in `old`
 * with `-EINTR` so they re-submit on the epoll set that replaced `old`. Returns how many fiber operations the kernel still holds. */
static int32_t ring_drain_taken(sched *s, ring *old) {
  unsigned n = ring_ready(old);
  for (; n > 0; n--) {
    struct io_uring_cqe c = old->cqes[*old->cq_head & old->cq_mask];
    atomic_store_explicit((_Atomic unsigned *)old->cq_head, *old->cq_head + 1, memory_order_release);
    if (IS_FIBER_UD(c.user_data)) {
      fiber *f = (fiber *)(uintptr_t)c.user_data;
      if (f->in_ring == 1) s->ring_ops--;
      timer_off(s, f);
      f->res = c.res;
      f->in_ring = 0;
      f->ring_slot = NULL;
      fiber_ready(f);
    }
  }
  int32_t under_way = s->ring_ops;
  for (unsigned at = old->sent; at != old->tail; at++) under_way -= IS_FIBER_UD(old->sqes[at & old->sq_mask].user_data); /* the kernel never hears of these */
  if (s->ring_ops) {
    if (s->seats) lock_soon(&s->mu);
    for (fiber *f = s->here; f; f = f->behind) {
      if (f->in_ring == 1) {
        s->ring_ops--;
        timer_off(s, f);
        if (f->ring_slot) atomic_store_explicit(&f->ring_slot->held_in_ring, 1, memory_order_release);
        f->ring_slot = NULL;
        f->res = -EINTR;
        f->in_ring = 0;
        fiber_ready(f);
      }
    }
    if (s->seats) pthread_mutex_unlock(&s->mu);
  }
#ifdef PION_AIO_TESTING
  if (s->ring_ops != 0) say_last("aio: a task waiting in an abandoned ring was missed\n");
#endif
  return under_way;
}
#endif
/* What goes through the page cache is done at once: the ring gives a write to one of the kernel's threads, some ten times
 * the work of a small one. A read that would wait for the disk says so. For a write ext4 has no such answer and btrfs gives
 * it always, yet one may wait, behind too much that is not on the disk yet. After one that took longer than `WRITE_LONG` the
 * next ones are watched, and once one of those really slept (on a busy machine the thread may just not have had its turn),
 * the ring gets them for a hundred times as long: the thread stands still for some hundredth of the time. */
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
  *n = (int32_t)read_cached(s->fd, p, (size_t)len, at);
  return *n >= 0;
}
#define READ_LONG 50000 /* ns: a small one from memory takes a tenth of that, one from the disk more */
#ifdef PION_AIO_TESTING
static _Atomic int64_t g_direct_aio;
int64_t pion_aio_test_direct_aio(void);
int64_t pion_aio_test_direct_aio(void) { return atomic_load(&g_direct_aio); }
#endif
/* Of those that are kept, see `pion_aio_rings.h`: 0, there is none; and whether it takes this one. */
static aio_context_t aio_kept(void);
static int aio_keep(aio_context_t ctx);
/* O_DIRECT files via Linux kernel AIO (`io_submit`), which is not tied to the submitting thread and completes even while that thread computes. */
static int aio_open(sched *s) {
  if (s->aio.ctx) return 0;
  if (s->aio.failed_at && now_ns() - s->aio.failed_at < INT64_C(5000000000)) return -EAGAIN;
  int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (fd < 0 && rings_give_way(errno)) fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (fd < 0) { s->aio.failed_at = now_ns(); return -errno; }
  aio_context_t ctx = aio_kept();
  enum { AIO_ROOM = 256 };
  long e = ctx ? 0 : syscall(__NR_io_setup, AIO_ROOM, &ctx);
  if (e < 0 && rings_give_way(errno)) e = syscall(__NR_io_setup, AIO_ROOM, &ctx);
  if (e < 0) { int err = errno; close(fd); s->aio.failed_at = now_ns(); return -err; }
  s->aio.ctx = ctx;
  s->aio.fd = fd;
  s->aio.room = AIO_ROOM;
  s->aio.armed = 0;
  s->aio.inflight = 0;
  s->aio.failed_at = 0;
  return 0;
}
static void aio_close(sched *s) {
  if (s->aio.ctx) {
    if (!aio_keep(s->aio.ctx)) syscall(__NR_io_destroy, s->aio.ctx);
    s->aio.ctx = 0;
  }
  if (s->aio.fd >= 0) {
    close(s->aio.fd);
    s->aio.fd = -1;
  }
  s->aio.armed = s->aio.inflight = s->aio.room = 0;
}
static void aio_drain(sched *s) {
  if (!s->aio.ctx || !s->aio.inflight) return;
  struct io_event ev[64];
  struct timespec zero = {0, 0};
  for (;;) {
    long n = syscall(__NR_io_getevents, s->aio.ctx, 0, 64, ev, &zero);
    if (n <= 0) break;
    for (long i = 0; i < n; i++) {
      s->aio.inflight--;
      fiber_got((fiber *)(uintptr_t)ev[i].data, (int32_t)ev[i].res);
    }
    if (n < 64) break;
  }
}
static AWAY int32_t aio_direct(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at) {
  sched *w = t_sched;
  if (aio_open(w) || w->aio.inflight >= w->aio.room) return file_elsewhere(kind, s, p, len, at);
  if (RINGLESS(w) && !w->aio.armed) {
    if (epoll_put(w->set.fd, w->aio.fd, EPOLLIN, UD_AIO)) return file_elsewhere(kind, s, p, len, at);
    w->aio.armed = 1;
  }
  fiber *me = w->cur;
  struct iocb cb = {
      .aio_data = (uint64_t)(uintptr_t)me,
      .aio_rw_flags = RWF_NOWAIT, /* or the call may wait and hold up every task here; what cannot be begun so (on btrfs a read of more than one page) goes to the threads */
      .aio_lio_opcode = (uint16_t)(kind == PION_AIO_READ ? IOCB_CMD_PREAD : IOCB_CMD_PWRITE),
      .aio_fildes = (uint32_t)s->fd,
      .aio_buf = (uint64_t)(uintptr_t)p,
      .aio_nbytes = (uint64_t)len,
      .aio_offset = at,
      .aio_flags = IOCB_FLAG_RESFD,
      .aio_resfd = (uint32_t)w->aio.fd,
  };
  struct iocb *cbp = &cb;
  if (syscall(__NR_io_submit, w->aio.ctx, 1, &cbp) != 1) return file_elsewhere(kind, s, p, len, at);
  w->aio.inflight++;
  me->firm = 1;
  me->in_ring = IN_AIO;
  fiber_park(w);
  me->firm = 0;
  if (me->res == -EAGAIN) return file_elsewhere(kind, s, p, len, at);
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_direct_aio, 1);
#endif
  return me->res;
}
/* As `pread`, `pwrite` and `fsync` answer, or -errno. A cancel does not end it, as it does not end those.
 * No file operation goes into the thread's io_uring, so the kernel never runs file I/O on `io-wq` while the thread is held. */
static int32_t fiber_file(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at) {
  int32_t n;
  int done = 0;
  if (kind == PION_AIO_SYNC) return file_elsewhere(kind, s, p, len, at);
  if (s->direct) return waits_among() ? aio_direct(kind, s, p, len, at) : file_now(kind, s, p, len, at);
  if (kind == PION_AIO_READ) done = read_at_once(s, p, len, at, &n);
  if (!done && (kind == PION_AIO_WRITE || errno == EOPNOTSUPP))
    done = file_watched(kind, s, p, len, at, kind == PION_AIO_READ ? READ_LONG : WRITE_LONG, &n);
  if (!done) return file_elsewhere(kind, s, p, len, at);
  AT_ONCE();
  fiber_turn_amid();
  return n;
}
