/* A task that waited goes on at another thread. A part of `pion_aio.c`, behind `pion_aio_cores.h`; with one
 * core nothing of it is there.
 *
 * What a task has is its own, not the thread's: what it made belongs to a `tid` of its own in Pion's runtime
 * (`pion_rc_new_tid`), and it has its own `#thread_local` values, as if it were a thread (`own_get`). So nobody has to know
 * that it moved. An older runtime has no such tids, and then no task moves.
 *
 * Only one that waits goes, and only where the wait says so (`roams`). 1: in `fiber_recv`, `fiber_send` or `fiber_nap`, since
 * nothing but the kernel can end those. 2: in `fiber_wait`, for a `Channel`, a lock or the line of a `send`, which another task
 * ends. It is given away only once the wait is over: then no other thread knows of it, and it is in no list but that of those
 * that can go on. With 2 whoever wakes it may take it along at once (`fiber_fetch`). Never one that has a group open, whose
 * tasks are at this thread, nor one that `stays`: it has a Pion `Mutex`, which the thread has to unlock that locked it, or a
 * batch, whose ring is the thread's, or it asked for it (`pion_aio_stay`). What a compiler may keep of a thread across a call
 * (where its own things are, that of `errno` too) must not be kept across those waits. So a function that waits like that, and
 * each one that calls it, uses such a thing behind the wait only through one that is `AWAY`; what is inline (`QUICK`) becomes a
 * part of its caller and will not do. The same holds for `call`, behind them.
 *
 * Who gives how many to whom: one round is how long a thread takes to come back to the same task (`lap`), and that is what a
 * client waits for. Each thread that never has nothing to do measures its own: the time that passed, divided by how often
 * each of its tasks ran. It gives to one whose round is shorter, or that has time left, as many as make both the same. Only
 * so many are ready at once, so that takes some looks, and then both measure anew. Only one half as long again is too
 * long, and only when it was so twice: moving costs, too. By the time in use alone, a thread with thirty busy clients would
 * look as full as one with three thousand. A thread with a seat in several `Io`s tries them in turns. */
#define LAP_LEAST 20000000  /* ns: no shorter than that is measured */
#define LAP_MOST 100000000  /* and no longer */
#define LAP_OLD (LAP_MOST + LAP_MOST / 2) /* so old a round says nothing any more */

#ifdef PION_AIO_TESTING
/* `g_move_all`: the ring is asked in each turn, and each time one goes to anybody. */
static _Atomic int64_t g_moved, g_pulled;
int64_t pion_aio_test_pulled(void);
int64_t pion_aio_test_pulled(void) { return atomic_load(&g_pulled); }
void pion_aio_test_move_all(int32_t yes);
void pion_aio_test_move_all(int32_t yes) { atomic_store(&g_move_all, yes); }
int64_t pion_aio_test_moved(void);
int64_t pion_aio_test_moved(void) { return atomic_load(&g_moved); }
static _Atomic int64_t g_left; /* so many that another thread woke were left at their own, which had nothing to do */
int64_t pion_aio_test_left(void);
int64_t pion_aio_test_left(void) { return atomic_load(&g_left); }
static void still_rests(const sched *s) { /* with its `mu` */
  POST_GAP();
  atomic_fetch_add(&g_left, 1);
  if (atomic_load(&s->rests)) return;
  fprintf(stderr, "aio: a thread went on while somebody left a task there\n");
  abort();
}
#else
#define still_rests(s) ((void)0)
#endif

#ifdef _WIN32
#define busy_time() thread_ns()
#else
static int64_t busy_time(void) {
  struct timespec t;
  return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) ? 0 : (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
#endif
static void lap_begin(sched *s, int64_t now) {
  s->lap.since = now;
  s->lap.busy = busy_time();
  s->lap.from = s->switches;
  s->lap.idle = 0;
  s->lap.tasks = 0;
  s->lap.nth++;
  s->lap.give = 0;
}
/* It came with `fiber_post`. */
static void fiber_arrived(sched *s, fiber *f) {
  f->moves = 0;
  f->nth = 0;
  f->seen = 0;
  here_add(s, f);
  s->lap.since = 0; /* with more to do than what it measured so far */
}
/* `f` waits at another thread, and a task of this one wakes it: if that one is quick, `f` goes on here, next. So two that talk
 * to each other are at one thread from then on, and none has to be told of anything, which takes several times as long as all
 * that such two do in between. Where that would be too many for one thread those with nothing to do take some again
 * (`woken_look`). If the one that wakes it goes on for long after that, or did not show yet that it does not, both are better
 * off with a core for each: then `f` goes on at its own thread, if that has nothing to do (`rests`), and else it lies in the
 * ring here, for whoever comes first.
 *
 * Whoever wakes one has taken it out of what it waited in, so nobody else does. It has no time in its thread's heap and
 * nothing in its ring (`roams`), and with `loose` it is off its stack. So all that its thread still knows of it is `here`. */
static int left_there(sched *from, fiber *f) { /* with the `mu` of that thread, which `rests` */
  int how = fiber_list(from, f) ? TO_TELL : IS_TOLD;
  still_rests(from);
  return how;
}
static __attribute__((noinline)) int fiber_fetch(sched *s, fiber *f, io_t **call, int calm) {
  sched *from = f->on;
  int quick = is_quick(s) || MOVE_ALL(), how = NOT_ALONG;
  pace_from(s);
  if (!atomic_load_explicit(&f->loose, memory_order_acquire)) return NOT_ALONG; /* it may still run, or it has to stay */
  seat *v = seat_in(s, f->of->io);
  if (!v || !may_run(v, f)) return NOT_ALONG;
  if (!woken_room(v)) return NOT_ALONG; /* it need not wait behind so many */
  POST_GAP();
  pthread_mutex_lock(&from->mu);
  if (!atomic_load_explicit(&f->loose, memory_order_relaxed)) {} /* a cancel was first, and it goes on there */
  else if (!quick && !calm && atomic_load(&from->rests)) how = left_there(from, f);
  else {
    here_left(from, f);
    atomic_store_explicit(&f->loose, 0, memory_order_relaxed);
    f->in_ring = 0;
    atomic_store(&f->on, s); /* before it looks whether it was canceled, see `fiber_tell` */
    how = ALONG;
  }
  pthread_mutex_unlock(&from->mu);
  if (how != ALONG) return how;
  atomic_fetch_sub_explicit(&from->busy, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&s->busy, 1, memory_order_relaxed);
  f->nth = 0;
  here_add(s, f);
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_pulled, 1);
#endif
  *call = quick && !calm ? soon_put(s, f) : woken_lay(s, f, !calm);
  return ALONG;
}
/* The running task wakes `f`, which waits for another task (`roams`), here or at another thread. 1: it goes on here, and
 * `call` is for `seats_told`, without any lock. */
QUICK int fiber_along(fiber *f, io_t **call, int calm) {
  sched *s = t_sched;
  if (f->on != s) return s && s->seats ? fiber_fetch(s, f, call, calm) : NOT_ALONG;
  if (!atomic_load_explicit(&f->loose, memory_order_relaxed)) return NOT_ALONG; /* it has to stay, or there is one thread */
  atomic_store_explicit(&f->loose, 0, memory_order_relaxed);
  f->in_ring = 0;
  *call = soon_over(s, f, calm);
  return ALONG;
}
/* `f` is not to come along if its own thread has nothing to do, even with a quick one: then it goes on there. NOT_ALONG: that
 * thread does have something to do, or `f` cannot move. */
static int fiber_leave(fiber *f) {
  sched *from = f->on;
  int how = NOT_ALONG;
  if (!atomic_load_explicit(&f->loose, memory_order_acquire) || !atomic_load(&from->rests)) return how;
  pthread_mutex_lock(&from->mu);
  if (atomic_load(&from->rests)) how = left_there(from, f);
  pthread_mutex_unlock(&from->mu);
  return how;
}
/* The running one can go on already, but its stack is in use still.
 * The thread it goes to may be over by now, and its Io too: but not while a task of that Io is here which may go there. */
static int may_move(const sched *s, const fiber *f) {
  if (f == s->cur || !f->roams || f->stays || !f->as || !f->of || f->g || f->of->io != s->lap.io) return 0;
  if (!s->lap.hired) return f->of->in->root == s->lap.to;
  int32_t n = atomic_load(&f->of->io->nhired);
  while (n-- > 0) if (atomic_load(&f->of->io->hired[n]) == s->lap.to) return 1;
  return 0;
}
/* Every other one of those that can go on, up to `n`. */
static void sched_give(sched *s, int32_t n) {
  fiber *kept = NULL, *last = NULL, *go = NULL;
  int odd = 0;
  for (fiber *f = s->ready, *next; f; f = next) {
    next = f->next;
    if (n > 0 && may_move(s, f) && (odd ^= 1)) {
      n--;
      s->lap.give--;
      s->nready--;
      f->queued = 0;
      f->next = go;
      go = f;
      continue;
    }
    f->next = NULL;
    if (last) last->next = f;
    else kept = f;
    last = f;
  }
  s->ready = kept;
  s->ready_last = last;
  for (fiber *f = go, *next; f; f = next) {
    next = f->next;
    here_drop(s, f);
    sched *to = s->lap.to->on;
    atomic_fetch_sub_explicit(&s->busy, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&to->busy, 1, memory_order_relaxed);
    f->moves = 1;
    atomic_store(&f->on, to); /* before it looks whether it was canceled, see `fiber_tell` */
    fiber_post(to, f);
#ifdef PION_AIO_TESTING
    atomic_fetch_add(&g_moved, 1);
#endif
  }
}
/* Whether tasks of `io` should go from here to another thread, and then how many of the `s->lap.tasks`, and to whom. `lap`:
 * this thread's own round. */
static int even_in(sched *s, io_t *io, int64_t now, int64_t lap, int32_t *uneven) {
  const seat *best = NULL;
  int64_t least = 0, had = 0, n = 0;
  int32_t load = 0;
  if (!atomic_load(&io->nhired)) return 0;
  mu_lock(&io->lock);
  /* While it closes, a thread it had hired may be over though its seat is there. */
  for (const seat *x = atomic_load(&io->closing) ? NULL : io->seats; x; x = x->next) {
    if (x->on == s || !x->on) continue;
    int64_t at = atomic_load(&x->on->lap.told), given = atomic_load(&x->on->lap.given), one = atomic_load(&x->on->lap.ns);
    int32_t used = atomic_load(&x->on->lap.used);
    if (MOVE_ALL()) one = (now >> 4) % 7;
    else if (now - given < LAP_OLD && at <= given) continue; /* it does not know yet what the last ones changed */
    else if (now - at > LAP_OLD) {
      if (!atomic_load(&x->on->asleep)) continue; /* one task computes there */
      one = used = 0;
    }
    if (best && (one > least || (one == least && used >= load))) continue;
    best = x;
    least = one;
    load = used;
    had = given;
  }
  if (!best) n = 0;
  else if (MOVE_ALL()) n = 1;
  else if (!least) n = load < 640 ? (int64_t)s->lap.tasks * (1024 - load) / (2048 - load) : 0;
  else if (lap > least + least / 2) n = s->lap.tasks * (lap - least) / (2 * lap);
  if (n > 0 && !MOVE_ALL() && !s->lap.uneven) { /* once may be an accident of the system's */
    *uneven = 1;
    n = 0;
  }
  if (n > 0 && atomic_compare_exchange_strong(&best->on->lap.given, &had, now)) { /* these belong together */
    s->lap.io = io;
    s->lap.to = best;
    s->lap.hired = best->hired;
    s->lap.give = (int32_t)n;
  } else n = 0; /* or somebody else gives it some */
  mu_unlock(&io->lock);
  return n > 0;
}
/* A thread may have a seat in several Ios, and what goes to a thread of one has to be a task of that one. So they have their
 * turns, or one whose threads have nothing to do would be chosen each time though none of its tasks is here. */
static const seat *seat_behind(const sched *s, const seat *v) { return v->beside ? v->beside : s->seats; }
static void sched_even(sched *s, int64_t now, int64_t lap) {
  const seat *first = s->seats;
  int32_t uneven = 0;
  while (first->beside && first->io != s->lap.io) first = first->beside;
  const seat *v = first = seat_behind(s, first);
  do if (even_in(s, v->io, now, lap, &uneven)) break;
  while ((v = seat_behind(s, v)) != first);
  s->lap.uneven = uneven;
}
/* From time to time, between two tasks. */
static void sched_share(sched *s) {
  int64_t now = now_ns();
  if (s->switches >= s->share_at) turns_over(s, now);
  if (s->lap.give > 0) {
    if (now < s->lap.until && !MOVE_ALL()) {
      if (s->nready >= 2) sched_give(s, s->lap.give);
      if (s->lap.give > 0) return;
    }
    lap_begin(s, now);
    return;
  }
  if (!s->lap.since) lap_begin(s, now);
  int64_t took = now - s->lap.since, ran = s->switches - s->lap.from;
  if (!MOVE_ALL() && (took < LAP_LEAST || (ran < 3 * (int64_t)s->lap.tasks && took < LAP_MOST))) return;
  int64_t used = took > 0 ? (busy_time() - s->lap.busy) * 1024 / took : 1024;
  int full = !s->lap.idle || used >= 922; /* nine tenths: with few clients there is nothing to do for a moment now and then */
  int64_t lap = full && ran > 0 ? took * s->lap.tasks / ran : 0;
  atomic_store(&s->lap.ns, lap);
  atomic_store(&s->lap.used, full ? 1024 : used < 0 ? 0 : (int32_t)used);
  atomic_store(&s->lap.told, now);
  if (lap || (MOVE_ALL() && s->nready >= 2)) sched_even(s, now, lap);
  else s->lap.uneven = 0;
  if (s->lap.give > 0) {
    s->lap.until = now + (3 * lap < LAP_LEAST ? LAP_LEAST : 3 * lap < LAP_MOST ? 3 * lap : LAP_MOST);
    sched_give(s, s->lap.give);
    if (s->lap.give > 0) return;
  }
  lap_begin(s, now);
}

/* ---- What a task has as if it were a thread ---- */
static uint32_t *g_tids; /* of stacks that are gone, under `g_watch_lock`: there are only 2^31 */
static int32_t g_ntids, g_room_tids;
static uint32_t tid_new(void) {
  uint32_t r = 0;
  pthread_mutex_lock(&g_watch_lock);
  if (g_ntids) r = g_tids[--g_ntids];
  pthread_mutex_unlock(&g_watch_lock);
  return r ? r : (uint32_t)pion_rc_new_tid();
}
static void tid_add(uint32_t tid) { /* with `g_watch_lock` */
  if (g_ntids == g_room_tids) {
    int32_t n = g_room_tids ? 2 * g_room_tids : 64;
    uint32_t *more = realloc(g_tids, (size_t)n * sizeof *more);
    if (!more) return;
    g_tids = more;
    g_room_tids = n;
  }
  g_tids[g_ntids++] = tid;
}
static void tid_back(uint32_t tid) {
  pthread_mutex_lock(&g_watch_lock);
  tid_add(tid);
  pthread_mutex_unlock(&g_watch_lock);
}
struct own { const void *of; uint64_t v; int32_t state; }; /* 1: it is being made; 2: there; 3: there, and counted */
static struct own *own_at(fiber *f, const void *of) { /* its place, or the empty one where it belongs */
  uint32_t mask = (uint32_t)f->room_own - 1, i = (uint32_t)(((uintptr_t)of >> 2) * 0x9E3779B97F4A7C15u >> 32) & mask;
  while (f->own[i].of && f->own[i].of != of) i = (i + 1) & mask;
  return &f->own[i];
}
static __attribute__((noinline)) uint64_t own_get(fiber *f, uint32_t *of, uint64_t (*init)(void), int32_t obj) {
  if (f->room_own < 0) return __real_pion_tl_get(of, init, obj); /* its values are going: the real one says so, and ends the program */
  if (f->room_own) {
    const struct own *o = own_at(f, of);
    if (o->state >= 2) return o->v;
    if (o->state) return __real_pion_tl_get(of, init, obj); /* it needs itself: the same */
  }
  if (2 * (f->nown + 1) > f->room_own) {
    struct own *had = f->own;
    int32_t n = f->room_own;
    f->room_own = n ? 2 * n : 8;
    if (!(f->own = calloc((size_t)f->room_own, sizeof *had))) { fprintf(stderr, "aio: out of memory\n"); abort(); }
    for (int32_t i = 0; i < n; i++)
      if (had[i].of) *own_at(f, had[i].of) = had[i];
    free(had);
  }
  *own_at(f, of) = (struct own){.of = of, .state = 1};
  f->nown++;
  uint64_t v = init(); /* it may make others, or wait */
  *own_at(f, of) = (struct own){.of = of, .v = v, .state = obj ? 3 : 2};
  return v;
}
static void own_drop(fiber *f) {
  struct own *all = f->own;
  int32_t n = f->room_own;
  f->own = NULL;
  f->nown = 0;
  f->room_own = -1;
  for (int32_t i = 0; i < n; i++)
    if (all[i].state == 3) pion_rc_dec((void *)(uintptr_t)all[i].v);
  free(all);
  f->room_own = 0;
}
