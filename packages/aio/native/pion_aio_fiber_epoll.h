/* Where the kernel gives no io_uring (a container's rules, `kernel.io_uring_disabled`), a thread with tasks of its own asks an
 * epoll set. A part of `pion_aio_fiber.h`. Which of the two it is is settled when an `Io` is opened (`io_t.no_ring`), for each
 * thread that begins with it. One that has a group of another `Io` open already keeps what it has, so there may be both kinds in
 * an `Io`, and a task goes from one to the other: how it waits goes by the thread where it is (`RINGLESS`).
 *
 * As a kqueue, the set only says that something can be read or written now. But a descriptor stays in it, for both directions
 * (EPOLLET), so a wait costs no system call: the kernel tells once of each thing that is new, whoever waits. So a task
 * always tries first, and waits only when there was nothing (EAGAIN). From then until it is on the list its thread neither
 * asks the kernel nor goes on with another task, so what comes finds it there. What finds nobody is forgotten: whoever
 * comes next tries first.
 *
 * Each thread where a task ever waited for a descriptor has it in its own set. Nothing of that is shared, so there is no lock,
 * and a task that went on elsewhere is told there. The set it left still has the descriptor. Once `IN_VAIN` events in a row
 * found nobody, that thread takes it out.
 *
 * An event names the handle, never the number of the descriptor, which the system gives to somebody else at once. A closed
 * descriptor leaves all sets by itself, unless somebody still has another one for the same socket: a child process between its
 * `fork` and its `exec`, or a C library after a `dup`. Until that is closed too, each thing that comes there wakes the thread for
 * nobody, since without a number nothing can be taken out. */
#ifndef __NR_epoll_pwait2
#define __NR_epoll_pwait2 441
#endif
#define IN_VAIN 4 /* a power of two, or `in_set.of` has no room for it: handles have 62 bits */
#define REST 10000 /* ns: while others can go on the set is not asked again sooner */
#define READ_LONG 50000 /* ns: a small one from memory takes a tenth of that, one from the disk more */
#ifdef PION_AIO_TESTING
static _Atomic int64_t g_in_vain;
int64_t pion_aio_test_in_vain(void) { return atomic_load(&g_in_vain); }
static _Atomic int32_t g_no_pwait2;
void pion_aio_test_no_pwait2(int32_t yes) { atomic_store(&g_no_pwait2, yes); }
#define NO_PWAIT2() atomic_load(&g_no_pwait2)
#else
#define NO_PWAIT2() 0
#endif

static void epoll_close(epoll_set *e) {
  if (e->fd >= 0) close(e->fd); /* else this is the child of a `fork`, see `rings_forked` */
  for (int i = 0; i < CHUNKS; i++) if (e->places[i]) munmap(e->places[i], CHUNK * sizeof(in_set));
}
static int32_t epoll_open(sched *s) {
  s->far = 1; /* for good, see `fiber_recv` */
  s->set.fd = epoll_create1(EPOLL_CLOEXEC);
  if (s->set.fd < 0 && rings_give_way(errno)) s->set.fd = epoll_create1(EPOLL_CLOEXEC);
  if (s->set.fd < 0) return -errno;
  /* Nobody reads that one: each time that it is written is told of once. No handle is 0. */
  if (!epoll_ctl(s->set.fd, EPOLL_CTL_ADD, s->wake_fd, &(struct epoll_event){.events = EPOLLIN | EPOLLET})) return 0;
  int32_t e = -errno;
  epoll_close(&s->set);
  return e;
}
/* 1 MiB, of which only what is used takes memory. `calloc` would write to all of it, once it has given one back before. */
static in_set *places_new(void) {
  void *p = mmap(NULL, CHUNK * sizeof(in_set), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return p == MAP_FAILED ? NULL : p;
}
static in_set *set_place(epoll_set *e, uint64_t h, int make) {
  in_set **c = &e->places[(h & (SLOTS - 1)) / CHUNK];
  if (!*c && make && !(*c = places_new()) && rings_give_way(errno)) *c = places_new();
  return *c ? &(*c)[(h & (SLOTS - 1)) % CHUNK] : NULL;
}

#ifdef PION_AIO_TESTING
int32_t pion_aio_test_set_waits(int64_t h);
int32_t pion_aio_test_set_waits(int64_t h) { /* whether somebody waits for `h` on this thread */
  in_set *at = set_place(&t_sched->set, (uint64_t)h, 0);
  return at && at->last;
}
int32_t pion_aio_test_set_has(int64_t h);
int32_t pion_aio_test_set_has(int64_t h) { /* whether somebody waited for `h` on this thread, and its set still has it */
  in_set *at = set_place(&t_sched->set, (uint64_t)h, 0);
  return at && at->of / IN_VAIN == (uint64_t)h;
}
#endif

/* `x` waits no longer. */
static void epoll_part(on_fd *x) {
  fd_part(&x->at->last, x);
  x->f->on->set.waits--;
}
/* Something came for the descriptor of `h`. */
static void epoll_told(epoll_set *e, uint64_t h, uint32_t what) {
  in_set *at = set_place(e, h, 0);
  int is_in = at && at->of / IN_VAIN == h; /* else it was closed, or taken out */
  on_fd *last = is_in ? at->last : NULL;
  if (!last) {
#ifdef PION_AIO_TESTING
    atomic_fetch_add(&g_in_vain, 1);
#endif
    if (!is_in || ++at->of % IN_VAIN) return;
    at->of = 0;
    slot *s = pin((int64_t)h, 0);
    if (!s) return; /* it is being closed, and leaves by itself */
    epoll_ctl(e->fd, EPOLL_CTL_DEL, s->kind == K_BATCH ? batch_fd(s->p) : s->fd, NULL);
    unpin(s);
    return;
  }
  at->of = h * IN_VAIN;
  for (on_fd *x = last->next, *next;; x = next) {
    next = x->next;
    int over = x == last;
    if (x->what & what) {
      epoll_part(x);
      fiber_got(x->f, 0);
    }
    if (over) return;
  }
}
/* Fills `ev`: how many, or below 0. */
static int epoll_wait_ns(int fd, struct epoll_event *ev, int64_t wait) {
  if (wait > 0 && wait != FOREVER) {
    static _Atomic int32_t lacks; /* it came with Linux 5.11, and a container's rules may be older */
    struct timespec ts = {.tv_sec = wait / 1000000000, .tv_nsec = wait % 1000000000};
    if (!atomic_load_explicit(&lacks, memory_order_relaxed) && !NO_PWAIT2()) {
      int n = (int)syscall(__NR_epoll_pwait2, fd, ev, TURN, &ts, NULL, (size_t)0);
      if (n >= 0 || errno == EINTR) return n;
      atomic_store_explicit(&lacks, 1, memory_order_relaxed); /* rules may say no in any way: what else is wrong is told below */
    }
    if (ppoll(&(struct pollfd){.fd = fd, .events = POLLIN}, 1, &ts, NULL) < 0) return -1;
    wait = 0;
  }
  return epoll_wait(fd, ev, TURN, wait ? -1 : 0);
}
/* See `sched_ask`. A ring shows whether the kernel has something to tell (`ring_quiet`), a set does not. So while others can go
 * on it is asked only if somebody waits for a descriptor, and then once in `REST`, or two tasks that talk to each other
 * would pay for a system call each 32 switches. What comes for a descriptor may be seen that much later, but what another
 * thread tells this one is not.
 *
 * With many busy connections hardly anybody waits here: what a client sent lies there when the turn of its task comes. So for
 * the crews (`crews_fed`) one that tried is as good as something that the kernel told of. */
static void epoll_ask(sched *s, int64_t wait) {
  epoll_set *e = &s->set;
  struct epoll_event ev[TURN];
  int n = 0, many = has_many(s), fed = e->tried;
  int32_t told = 0, others = can_go(s); /* wherever they lie: with several cores the next one is in the thread's hand */
  int64_t now = 0;
  e->tried = 0;
  s->unasked = 0;
  wait = timer_wait(s, wait);
  int rests = !wait && others && (!e->waits || (others >= TURN && s->owed > 0) || ((uint64_t)((now = turns_now()) - e->asked) < REST && !MOVE_ALL()));
  if (rests && (atomic_load_explicit(&s->posted, memory_order_relaxed) || atomic_load_explicit(&s->told, memory_order_relaxed))) sched_heard(s);
  if (!rests) {
    if (wait) atomic_store_explicit(&s->asleep, 1, memory_order_relaxed);
    n = epoll_wait_ns(e->fd, ev, wait);
    if (wait) atomic_store_explicit(&s->asleep, 0, memory_order_relaxed);
    s->enters++;
    s->owed = 2 * TURN;
  }
  if (s->crewed || s->timers) s->now = turns_now(); /* nobody else needs it */
  while (n > 0) {
    for (int i = 0; i < n; i++) {
      if (ev[i].data.u64) epoll_told(e, ev[i].data.u64, ev[i].events);
      else sched_heard(s);
      fed |= ev[i].data.u64 != 0;
    }
    told += n;
    if (n < TURN || !many) break;
    n = epoll_wait_ns(e->fd, ev, 0);
    s->enters++;
  }
  if (n < 0 && errno != EINTR) wait_failed("epoll", errno);
  if (!rests) e->asked = n == TURN ? 0 : now; /* 0, and the next look asks: there may be more, or nobody has read the clock */
  if (many || s->crewed) crews_fed(s, fed);
  fiber *f;
  for (int left = timer_turn(told); (f = timer_due(s, left)); left--) op_cancel(f);
  if (s->crewed) s->owed = 0; /* it is asked each turn */
}

/* EEXIST: the ring of a batch that is over, which the thread kept for this one, or the bell of a listener that was taken out. */
static int32_t epoll_put(int set, int fd, uint32_t what, uint64_t h) {
  struct epoll_event ev = {.events = what | EPOLLET, .data.u64 = h};
  return epoll_ctl(set, EPOLL_CTL_ADD, fd, &ev) && (errno != EEXIST || epoll_ctl(set, EPOLL_CTL_MOD, fd, &ev)) ? -errno : 0;
}
/* Only for whoever has just tried and got EAGAIN, or has just made `fd`: see above. */
static AWAY int32_t epoll_poll(int fd, short events, const slot *of, int64_t deadline) {
  sched *s = t_sched;
  fiber *me = s->cur;
  uint64_t h = (uint64_t)handle_of(of, atomic_load(&of->state));
  in_set *at = set_place(&s->set, h, 1);
  if (!at) return -ENOMEM;
  if (at->of / IN_VAIN != h) { /* the kernel then tells of what is there already, too */
    int bell = atomic_load(&of->bell);
    int32_t e = epoll_put(s->set.fd, fd, EPOLLIN | EPOLLOUT | EPOLLRDHUP, h);
    if (!e && bell >= 0) e = epoll_put(s->set.fd, bell, EPOLLIN, h);
    if (e && s->set.fd < 0) wait_failed("epoll", -e);
    if (e) return e;
    at->of = h * IN_VAIN;
  }
  on_fd x = {.f = me, .at = at, .what = (uint32_t)events | EPOLLERR | EPOLLHUP | (events & POLLIN ? EPOLLRDHUP : 0)};
  fd_join(&at->last, &x);
  s->set.waits++;
  me->wait = &x;
  timer_on(s, me, deadline);
  me->in_ring = IN_SET;
  gap(12);
  fiber_park(s);
  return me->res;
}

/* What the system has in memory is read at once, and what it has not goes to the threads of the `Io`. Some file systems do not
 * say which it is (`tmpfs`, and what a container sees as its own disk): there small reads are watched, as writes are. */
static int32_t epoll_file(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at) {
  int32_t n;
  int done = 0;
  if (s->direct || kind == PION_AIO_SYNC) return file_elsewhere(kind, s, p, len, at);
  if (kind == PION_AIO_READ) done = read_at_once(s, p, len, at, &n);
  if (!done && (kind == PION_AIO_WRITE || errno == EOPNOTSUPP)) done = file_watched(kind, s, p, len, at, kind == PION_AIO_READ ? READ_LONG : WRITE_LONG, &n);
  if (!done) return file_elsewhere(kind, s, p, len, at);
  AT_ONCE();
  fiber_turn_amid();
  return n;
}
