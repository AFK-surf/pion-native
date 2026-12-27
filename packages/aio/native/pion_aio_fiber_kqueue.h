/* The ring of a thread with tasks of its own is a kqueue, which only says that something can be read or written now. A part
 * of `pion_aio_fiber.h`.
 *
 * So a task waits here and then does it itself, when its turn has come. What it waits for goes to the kernel with the next
 * question (`changes`), once for all who wait for the same (`fds`), and is over by being told (EV_ONESHOT). What a task has
 * left early the kernel may still tell of once, and then there is nobody; but it is not asked for that any more (`fd_unasked`).
 * The kqueue is also what other threads wake this one with (`poke`), and the times are the thread's own (`timers`). Files, which
 * have nothing to wait for, go to the threads of the `Io` that do the same for its batches. */
#define MOST_CHANGES (int32_t)(sizeof((ring *)0)->changes / sizeof(event))
static unsigned ring_ready(const ring *r) { (void)r; return 0; } /* whatever it told of can go on already */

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
  *x = (on_fd){.f = f, .fd = fd, .side = side};
  r->waits++;
  if (fd_join(&r->fds[fd][side], x)) EV_SET64(&r->changes[r->nchanges++], (uint64_t)fd, side ? EVFILT_WRITE : EVFILT_READ, EV_ADD | EV_ONESHOT, 0, 0, 0, 0, 0);
}
/* Whoever waits for a descriptor keeps it open. So once nobody does the kernel must not be asked for it: another thread may be
 * closing it, or what has its number by now. `close` first drops what kqueues hold of a descriptor and then waits for whoever
 * uses it, and what a kqueue is given in between counts as a use. On macOS it then comes back only once that is told of, which
 * for a listener may be never, and a program with a thread in there does not end even when it is killed. */
static void fd_unasked(ring *r, int fd, int side) {
  for (int32_t i = r->nchanges; i-- > 0;)
    if (r->changes[i].ident == (uint64_t)fd && (r->changes[i].filter == EVFILT_WRITE) == side) {
      r->changes[i] = r->changes[--r->nchanges];
      return;
    }
}
static void fd_off(ring *r, on_fd *x) {
  if (!x->next) return;
  r->waits--;
  if (fd_part(&r->fds[x->fd][x->side], x)) fd_unasked(r, x->fd, x->side);
}
static void fiber_got(fiber *f, int32_t res) {
  ring *r = &f->on->r;
  fd_off(r, &f->w.fds[0]);
  fd_off(r, &f->w.fds[1]);
  timer_off(f->on, f);
  f->res = res;
  f->in_ring = 0;
  fiber_ready(f);
  gap(13);
}
static void op_cancel(fiber *f) { fiber_got(f, -ECANCELED); }
static void fd_told(ring *r, const event *e, int32_t err) {
  int side = e->filter == EVFILT_WRITE;
  while (e->ident < (uint64_t)r->nfds && r->fds[e->ident][side]) fiber_got(r->fds[e->ident][side]->next->f, err);
}

/* The kernel takes what is new and says what is there. `wait`: so long until something came, at most, in ns; 0 not at all. */
static void ring_ask(sched *s, int64_t wait) {
  ring *r = &s->r;
  event ev[TURN];
  int n = 0, e = 0;
  int64_t now = 0;
  s->unasked = 0;
  if (has_enough(s) && r->nchanges + 2 <= MOST_CHANGES) return;
  wait = timer_wait(s, wait);
  int rests = r->nchanges + 2 <= MOST_CHANGES && ask_rests(s, wait, r->waits, r->asked, &now);
  if (rests && (atomic_load_explicit(&s->posted, memory_order_relaxed) || atomic_load_explicit(&s->told, memory_order_relaxed))) sched_heard(s);
  if (!rests) {
    if (wait) falls_asleep(s);
    n = kq_ask(r->fd, r->changes, r->nchanges, ev, TURN, wait);
    e = n < 0 ? errno : 0;
    if (wait) wakes_up(s);
    s->enters++;
    s->owed = 2 * TURN;
    r->asked = n == TURN ? 0 : now; /* 0, and the next look asks: there may be more, or nobody has read the clock */
    if (n >= 0) r->nchanges = 0;
  }
  if (e && e != EINTR) { /* one of the changes was refused: then the kernel went no further */
    if (!r->nchanges || r->fd < 0) wait_failed("kqueue", OWN_ERRNO);
    while (r->nchanges) { /* one by one, and whoever is told of one takes back its other one */
      event one = r->changes[--r->nchanges];
      int k;
      while ((k = kq_ask(r->fd, &one, 1, NULL, 0, 0)) < 0 && errno == EINTR) {}
      if (k < 0) fd_told(r, &one, -errno);
    }
  }
  if (s->crewed || s->timers) s->now = turns_now(); /* nobody else needs it */
  int32_t told = 0, fed = 0;
  while (n > 0) {
    for (int i = 0; i < n; i++) {
      if (ev[i].filter == EVFILT_USER) sched_heard(s);
      else fd_told(r, &ev[i], ev[i].flags & EV_ERROR ? -linux_error((int)ev[i].data) : 0);
      fed |= ev[i].filter != EVFILT_USER;
    }
    told += n;
    n = n == TURN && is_apart(s) ? kq_ask(r->fd, NULL, 0, ev, TURN, 0) : 0;
  }
  if (!s->seats) crews_fed(s, fed);
  fiber *f;
  for (int left = timer_turn(told); (f = timer_due(s, left)); left--) fiber_got(f, -ECANCELED);
  if (s->crewed) s->owed = 0; /* it is asked each turn */
}

static int32_t fiber_stop(sched *s, int64_t deadline) {
  fiber *me = s->cur;
  timer_on(s, me, deadline);
  me->in_ring = 1;
  fiber_park(s);
  return me->res;
}
static AWAY int32_t fiber_sleep(int64_t deadline) { return fiber_stop(t_sched, deadline); }
static AWAY int32_t fiber_poll_with(int bell, int fd, short events, int64_t deadline) {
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
  gap(12);
  return fiber_stop(s, deadline);
}
static AWAY int32_t fiber_poll(int fd, short events, slot *of, int64_t deadline) {
  int bell;
  int32_t held, r = bell_in(of, &bell, &held);
  if (r) return r;
  r = fiber_poll_with(bell, fd, events, deadline);
  bell_out(of, held);
  return r;
}
#ifdef PION_AIO_TESTING
/* Whether the kernel looks after `fd` for this thread, to read; then no longer. */
int32_t pion_aio_test_looks_after(int fd);
int32_t pion_aio_test_looks_after(int fd) {
  return !kq_change(t_sched->r.fd, (uint64_t)fd, EVFILT_READ, EV_DELETE, 0, 0);
}
#endif

#include "pion_aio_fiber_files.h"
