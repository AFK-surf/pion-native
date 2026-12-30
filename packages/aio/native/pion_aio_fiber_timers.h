/* The times until which the tasks of a thread wait, for both kinds of ring. A part of `pion_aio_fiber.h`.
 *
 * A pairing heap: it needs no memory of its own, so a wait never fails for that. The thread's own, without a lock, so a task
 * leaves it before it is `fiber_ready`: from then on it may be anywhere. */
static fiber *timer_meld(fiber *a, fiber *b) {
  if (!a || !b) return a ? a : b;
  if (b->lim.until < a->lim.until) { fiber *x = a; a = b; b = x; }
  b->lim.beside = a->lim.child;
  if (b->lim.beside) b->lim.beside->lim.over = b;
  b->lim.over = a; /* of the first child its parent, of another one the one before it */
  a->lim.child = b;
  return a;
}
static fiber *timer_all(fiber *f) { /* these and those beside them become one */
  fiber *pairs = NULL, *all = NULL;
  while (f) {
    fiber *a = f, *b = a->lim.beside;
    f = b ? b->lim.beside : NULL;
    a->lim.beside = a->lim.over = NULL;
    if (b) b->lim.beside = b->lim.over = NULL;
    a = timer_meld(a, b);
    a->lim.beside = pairs;
    pairs = a;
  }
  while (pairs) {
    fiber *a = pairs;
    pairs = a->lim.beside;
    a->lim.beside = NULL;
    all = timer_meld(all, a);
  }
  return all;
}
static void timer_on(sched *s, fiber *f, int64_t until) {
  if (until == FOREVER) return;
  f->lim = (limit){.until = until > 0 ? until : 1};
  s->timers = timer_meld(s->timers, f);
}
static void timer_off(sched *s, fiber *f) {
  if (!f->lim.until) return;
  fiber *below = timer_all(f->lim.child), *before = f->lim.over;
  if (!before) s->timers = below;
  else {
    if (before->lim.child == f) before->lim.child = f->lim.beside;
    else before->lim.beside = f->lim.beside;
    if (f->lim.beside) f->lim.beside->lim.over = before;
    s->timers = timer_meld(s->timers, below);
  }
  f->lim.until = 0;
}
/* So many of those whose time is over go on now, when the kernel told of `told`: what that left of the turn, at least half a one.
 * All at once they would stay in step from then on, and what is new would wait each time until the last of them has stopped.
 * With fewer they would not keep up, since the ring tells twice of most requests, of the question and of the answer: thousands
 * would then wait here, whose question was read long ago, and not in the kernel (see `room_for`). */
static int timer_turn(int32_t told) { return told < TURN / 2 ? TURN - told : TURN / 2; }
/* The next of them, while `left` more may. Whoever is later than `LATE` may in any case: with enough others that can always go
 * on, a thousand switches lie between two questions, and thousands that slept until the same moment would need a second. */
#define LATE INT64_C(50000000) /* ns */
#ifdef PION_AIO_TESTING
static _Atomic int64_t g_late = LATE;
AS_WIDE(LATE, g_late);
void pion_aio_test_late(int64_t ns) { atomic_store(&g_late, ns ? ns : LATE); }
#define TOO_LATE() atomic_load(&g_late)
#else
#define TOO_LATE() LATE
#endif
/* With crews all of them may: they go on in the short line, and the others have their turns in between. Whoever comes from here is
 * no longer in there, and has waited since its time was over. */
static fiber *timer_due(sched *s, int left) {
  fiber *f = s->timers;
  if (!f || f->lim.until > (left > 0 || s->crewed ? s->now : s->now - TOO_LATE())) return NULL;
  if (s->crewed) f->over_at = f->lim.until;
  timer_off(s, f);
  return f;
}
/* How long the thread may sleep, which wants to for `wait` at most: never a year at once, since the kernel adds that to the
 * time it is and gets below 0; who asked asks again. */
static int64_t timer_wait(const sched *s, int64_t wait) {
  if (s->timers && wait) {
    int64_t left = s->timers->lim.until - now_ns();
    wait = left < 0 ? 0 : left < wait ? left : wait;
  }
  return wait != FOREVER && wait > INT64_C(3600000000000) ? INT64_C(3600000000000) : wait;
}
