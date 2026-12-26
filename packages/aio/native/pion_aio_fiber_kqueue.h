/* The ring of a thread with tasks of its own is a kqueue, which only says that something can be read or written now. A part
 * of `pion_aio_fiber.h`.
 *
 * So a task waits here and then does it itself, when its turn has come. What it waits for goes to the kernel with the next
 * question (`changes`), once for all who wait for the same (`fds`), and is over by being told (EV_ONESHOT). Nobody takes back
 * what a task has left early: it is told of once, and then there is nobody. The kqueue is also what other threads wake
 * this one with (`poke`), and the times are the thread's own (`timers`). Files, which have nothing to wait for, go to the threads
 * of the `Io` that do the same for its batches. */
#define MOST_CHANGES (int32_t)(sizeof((ring *)0)->changes / sizeof(struct kevent))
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
  timer_off(f->on, f);
  f->res = res;
  f->in_ring = 0;
  fiber_ready(f);
  gap(13);
}
static void op_cancel(fiber *f) { fiber_got(f, -ECANCELED); }
static void fd_told(ring *r, const struct kevent *e, int32_t err) {
  int side = e->filter == EVFILT_WRITE;
  while (e->ident < (uintptr_t)r->nfds && r->fds[e->ident][side]) fiber_got(r->fds[e->ident][side]->next->f, err);
}

/* The kernel takes what is new and says what is there. `wait`: so long until something came, at most, in ns; 0 not at all. */
static void ring_ask(sched *s, int64_t wait) {
  ring *r = &s->r;
  struct kevent ev[TURN];
  s->unasked = 0;
  if (has_enough(s) && r->nchanges + 2 <= MOST_CHANGES) return;
  wait = timer_wait(s, wait);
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
  if (s->crewed || s->timers) s->now = turns_now(); /* nobody else needs it */
  int32_t told = 0, fed = 0;
  while (n > 0) {
    for (int i = 0; i < n; i++) {
      if (ev[i].filter == EVFILT_USER) sched_heard(s);
      else fd_told(r, &ev[i], ev[i].flags & EV_ERROR ? -linux_error((int)ev[i].data) : 0);
      fed |= ev[i].filter != EVFILT_USER;
    }
    told += n;
    n = n == TURN && has_many(s) ? kevent(r->fd, NULL, 0, ev, TURN, &(struct timespec){0}) : 0;
  }
  if (s->crewed || has_many(s)) crews_fed(s, fed);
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
static AWAY int32_t fiber_poll(int fd, short events, int bell, int64_t deadline) {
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

#include "pion_aio_fiber_files.h"
