/* The ring of a thread with tasks of its own is a kqueue, which only says that something can be read or written now. A part
 * of `pion_aio_fiber.h`.
 *
 * So a task waits here and then does it itself, when its turn has come. What it waits for goes to the kernel with the next
 * question (`changes`), once for all who wait for the same (`fds`), and is over by being told (EV_ONESHOT). Nobody takes back
 * what a task has left early: it is told of once, and then there is nobody. The kqueue is also what other threads wake
 * this one with (`poke`), and the times are kept here (`timers`). Files, which have nothing to wait for, go to the threads
 * of the `Io` that do the same for its batches. */
#define MOST_CHANGES (int32_t)(sizeof((ring *)0)->changes / sizeof(struct kevent))
static unsigned ring_ready(const ring *r) { (void)r; return 0; } /* whatever it told of can go on already */

/* ---- Times ---- A pairing heap: it needs no memory of its own, so a wait never fails for that. */
static fiber *timer_meld(fiber *a, fiber *b) {
  if (!a || !b) return a ? a : b;
  if (b->w.until < a->w.until) { fiber *x = a; a = b; b = x; }
  b->w.beside = a->w.child;
  if (b->w.beside) b->w.beside->w.over = b;
  b->w.over = a; /* of the first child its parent, of another one the one before it */
  a->w.child = b;
  return a;
}
static fiber *timer_all(fiber *f) { /* these and those beside them become one */
  fiber *pairs = NULL, *all = NULL;
  while (f) {
    fiber *a = f, *b = a->w.beside;
    f = b ? b->w.beside : NULL;
    a->w.beside = a->w.over = NULL;
    if (b) b->w.beside = b->w.over = NULL;
    a = timer_meld(a, b);
    a->w.beside = pairs;
    pairs = a;
  }
  while (pairs) {
    fiber *a = pairs;
    pairs = a->w.beside;
    a->w.beside = NULL;
    all = timer_meld(all, a);
  }
  return all;
}
static void timer_on(ring *r, fiber *f, int64_t until) {
  f->w.until = until;
  f->w.child = f->w.beside = f->w.over = NULL;
  if (until != FOREVER) r->timers = timer_meld(r->timers, f);
}
static void timer_off(ring *r, fiber *f) {
  if (f->w.until == FOREVER) return;
  fiber *below = timer_all(f->w.child), *before = f->w.over;
  if (!before) r->timers = below;
  else {
    if (before->w.child == f) before->w.child = f->w.beside;
    else before->w.beside = f->w.beside;
    if (f->w.beside) f->w.beside->w.over = before;
    r->timers = timer_meld(r->timers, below);
  }
  f->w.until = FOREVER;
}

/* ---- Descriptors ---- */
static int32_t fd_room(ring *r, int fd) {
  if (fd < r->nfds) return 0;
  int32_t n = r->nfds ? r->nfds : 64;
  while (n <= fd) n *= 2;
  void *more = realloc(r->fds, (size_t)n * sizeof *r->fds);
  if (!more) return -ENOMEM;
  r->fds = more;
  memset(r->fds + r->nfds, 0, (size_t)(n - r->nfds) * sizeof *r->fds);
  r->nfds = n;
  return 0;
}
static void fd_on(ring *r, fiber *f, on_fd *x, int fd, int side) { /* there is room for a change */
  on_fd **last = &r->fds[fd][side], *l = *last;
  *x = (on_fd){.f = f, .fd = fd, .side = side, .next = x, .prev = x};
  if (l) {
    x->next = l->next;
    x->prev = l;
    l->next->prev = x;
    l->next = x;
  } else EV_SET(&r->changes[r->nchanges++], (uintptr_t)fd, side ? EVFILT_WRITE : EVFILT_READ, EV_ADD | EV_ONESHOT, 0, 0, NULL);
  *last = x;
}
static void fd_off(ring *r, on_fd *x) {
  if (!x->next) return;
  on_fd **last = &r->fds[x->fd][x->side];
  if (x->next == x) *last = NULL;
  else {
    if (*last == x) *last = x->prev;
    x->next->prev = x->prev;
    x->prev->next = x->next;
  }
  x->next = NULL;
}
static void fiber_got(fiber *f, int32_t res) {
  ring *r = &f->on->r;
  fd_off(r, &f->w.fds[0]);
  fd_off(r, &f->w.fds[1]);
  timer_off(r, f);
  f->res = res;
  f->in_ring = 0;
  fiber_ready(f);
}
static void op_cancel(fiber *f) { fiber_got(f, -ECANCELED); }
static void fd_told(ring *r, const struct kevent *e, int32_t err) {
  int side = e->filter == EVFILT_WRITE;
  while (e->ident < (uintptr_t)r->nfds && r->fds[e->ident][side]) fiber_got(r->fds[e->ident][side]->next->f, err);
}

/* The kernel takes what is new and says what is there. `wait`: so long until something came, at most, in ns; 0 not at all. */
static void sched_ask(sched *s, int64_t wait) {
  ring *r = &s->r;
  struct kevent ev[TURN];
  s->unasked = 0;
  if (has_enough(s) && r->nchanges + 2 <= MOST_CHANGES) return;
  if (r->timers && wait) {
    int64_t left = r->timers->w.until - now_ns();
    wait = left < 0 ? 0 : left < wait ? left : wait;
  }
  if (wait != FOREVER && wait > INT64_C(3600000000000)) wait = INT64_C(3600000000000); /* it takes no year; who asked asks again */
  struct timespec ts = {.tv_sec = wait / 1000000000, .tv_nsec = wait % 1000000000};
  if (wait) atomic_store_explicit(&s->asleep, 1, memory_order_relaxed);
  int n = kevent(r->fd, r->changes, r->nchanges, ev, TURN, wait == FOREVER ? NULL : &ts), e = n < 0 ? errno : 0;
  if (wait) atomic_store_explicit(&s->asleep, 0, memory_order_relaxed);
  s->enters++;
  if (n >= 0) r->nchanges = 0;
  else if (e != EINTR) { /* one of the changes was refused: then the kernel went no further */
    if (!r->nchanges) {
      fprintf(stderr, "aio: kqueue failed: %s\n", strerror(OWN_ERRNO)); /* nobody could be told to go on */
      abort();
    }
    int32_t all = r->nchanges;
    r->nchanges = 0;
    for (int32_t i = 0; i < all; i++) {
      int k;
      while ((k = kevent(r->fd, &r->changes[i], 1, NULL, 0, NULL)) < 0 && errno == EINTR) {}
      if (k < 0) fd_told(r, &r->changes[i], -errno);
    }
  }
  s->owed = 2 * TURN;
  for (int i = 0; i < n; i++) {
    if (ev[i].filter == EVFILT_USER) sched_heard(s);
    else fd_told(r, &ev[i], ev[i].flags & EV_ERROR ? -linux_error((int)ev[i].data) : 0);
  }
  if (!r->timers) return;
  int64_t now = now_ns();
  while (r->timers && r->timers->w.until <= now) fiber_got(r->timers, -ECANCELED);
}

static int32_t fiber_stop(sched *s, int64_t deadline) {
  fiber *me = s->cur;
  timer_on(&s->r, me, deadline);
  me->in_ring = 1;
  fiber_park(s);
  return me->res;
}
static int32_t fiber_sleep(int64_t deadline) { return fiber_stop(t_sched, deadline); }
static int32_t fiber_poll(int fd, short events, int bell, int64_t deadline) {
  sched *s = t_sched;
  ring *r = &s->r;
  fiber *me = s->cur;
  int asked = 0;
  int32_t e = fd_room(r, fd > bell ? fd : bell);
  if (e) return e;
#ifdef PION_AIO_TESTING
  void (*full)(void) = deadline == FOREVER ? NULL : atomic_exchange(&g_on_full, NULL);
  if (full) { full(); sched_ask(s, 0); asked = 1; }
#endif
  for (; r->nchanges + 2 > MOST_CHANGES; asked = 1) sched_ask(s, 0);
  /* A cancel from another thread that was told of up there found nothing of this task under way. A wake cannot have come:
   * whoever waits for others stops in `fiber_stop` alone, and never asks before. */
  if (asked && !me->firm && me->of && (atomic_load(&me->of->cancel) == 1 || atomic_load(&me->of->io->closing))) return -ECANCELED;
  fd_on(r, me, &me->w.fds[0], fd, (events & POLLOUT) != 0);
  if (bell >= 0) fd_on(r, me, &me->w.fds[1], bell, 0);
  return fiber_stop(s, deadline);
}

/* ---- Files ----
 * What goes through the system's memory is done at once: a thread for each small read would be several times its work.
 * Nothing says beforehand whether one has to wait for the disk. So after one that took long the next ones are watched, and
 * once one of those waited, all go to the threads for a hundred times as long: this one stands still for some hundredth of
 * the time. To wait is to have used hardly any of that time: a call that worked for long and lost its turn meanwhile did not.
 * One that lost its turn just as it began looks the same as one that waited, since macOS does not count for a thread how
 * often it slept. That costs a busy machine some calls through the threads, and nothing else. */
#define READ_LONG 50000 /* ns: a small one from memory takes a tenth of that, one from the disk more */
static int64_t busy_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
  return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
static int file_at_once(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at, int32_t *n) {
  sched *w = t_sched;
  int64_t t = now_ns(), most = kind == PION_AIO_READ ? READ_LONG : WRITE_LONG;
  if (s->direct || kind == PION_AIO_SYNC || len > WRITE_SMALL || t < w->write_rest) return 0;
  int64_t busy = t < w->write_watch ? busy_ns() : -1;
  *n = file_now(kind, s, p, len, at);
  if (SLOW_WRITE() > 0) usleep((useconds_t)SLOW_WRITE() * 1000);
  if (SLOW_WRITE() < 0) for (int64_t b = busy_ns(); busy_ns() - b < 2 * WRITE_LONG;) {}
  int64_t now = now_ns(), took = now - t;
  if (took > most) {
    if (busy >= 0 && busy_ns() - busy < most / 2) w->write_rest = now + 100 * took;
    w->write_watch = now + 200 * took;
  }
  return 1;
}
static int32_t fiber_pool(int64_t io, int32_t (*f)(void *), void *with);
typedef struct { int32_t kind, len; slot *s; uint8_t *p; int64_t at; } file_job;
static int32_t file_run(void *v) {
  const file_job *j = v;
  return file_now(j->kind, j->s, j->p, j->len, j->at);
}
/* As `pread`, `pwrite` and `fsync` answer, or -errno. A cancel does not end it, as it does not end those. */
static int32_t fiber_file(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at) {
  int32_t n;
  if (!file_at_once(kind, s, p, len, at, &n))
    return fiber_pool(atomic_load(&s->owner), file_run, &(file_job){.kind = kind, .len = len, .s = s, .p = p, .at = at});
  AT_ONCE();
  fiber_turn();
  return n;
}
