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
 * each of its tasks had a turn. Only a turn from the queue is one (`lap_turn`), what passes while nobody waits for one is left
 * out (`lap_look`), and only who is still there counts (`busy_less`, `lap_tasks`, which with crews counts the whole line so
 * `sched_share` still measures a full round). With crews, tasks handed to another thread leave from the tail of `news`
 * (`news_leave`) carrying `since_of` in `over_at`, and clear `seen`/`able` on arrival (`moves_in`) so votes start fresh on the
 * new thread. It gives to one whose round is shorter, or
 * that has time left (`LAP_ROOM`), as many as make both the same. Only so many are ready at once, so that takes some looks, and
 * then both measure anew. Only one half as long again is too long, and only when it was so twice: moving costs, too. By the
 * time in use alone, a thread with thirty busy clients would look as full as one with three thousand. A thread with a seat in
 * several `Io`s tries them in turns.
 *
 * It measures over three turns of each task, and for `LAP_LEAST` at least. But where some stand in line (`LINE_LONG`), and a turn ended
 * though its task had something else to do (`lap.more`), it takes only `LAP_SOON`: there a thread may gather tasks as fast as that, while
 * the others sleep. One that sends on what others put into its `Channel` goes along with whoever puts something in while it waits. At a
 * thread with much to do something always is in it, so there it never waits again. Where each turn ends with a wait nobody is in such a
 * hurry: one that waits for another task goes along with the one that wakes it, so it leaves by itself, and once it was given away it is
 * back with the next answer, which costs more than it brings. Nor where a task lets the others go first in front of a call that may
 * wait, as before each receive where there is no ring: that is all it has left to do then. Nor where it only does so for what it has
 * begun, as whoever starts many does: most of these are over soon.
 *
 * One that could be hired and is not there yet has all of its time left. So it is hired for that where nobody else has.
 *
 * As a rule somebody has to be left who can go on here. Two that wait for each other over the kernel, as both ends of a
 * connection do, have a turn one after the other, and apart each would have to wake a thread for it. But where turns take long
 * (`APART_TURN`) that is little, and two that compute have a core for each. There the kernel is asked before some are given away,
 * since what it told of last is one that computed meanwhile. */
#define LAP_LEAST 20000000  /* ns: no shorter than that is measured, */
#define LAP_SOON 1000000    /* or than that where some have more to do than one turn, */
#define LINE_LONG 4         /* and so many stand in line */
#define LAP_MOST 100000000  /* and no longer */
#define LAP_OLD (LAP_MOST + LAP_MOST / 2) /* so old a round says nothing any more */
#define LAP_ROOM 640 /* of 1024: one that uses more of its time, but not all of it, takes no more tasks */
#define APART_TURN 100000 /* ns: where turns last longer than that, a thread that has to be woken for each loses a tenth at most */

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

static void lap_begin(sched *s, int64_t now) {
  s->lap.since = s->lap.at = now;
  s->lap.busy = busy_time();
  s->lap.ran = s->lap.took[0] = s->lap.took[1] = s->lap.turns[0] = s->lap.turns[1] = 0;
  s->lap.waits = 0;
  s->lap.idle = 0;
  s->lap.tasks = 0;
  s->lap.more = 0;
  s->lap.nth += NUMBERS;
  if (s->lap.nth == NUMBERS) s->lap.nth += NUMBERS; /* keep NUMBERS free as the held-task sentinel */
  s->lap.give = 0;
}
/* So many had a turn since then and are still here. One that another thread took along is not taken off `lap.tasks`, and counts
 * once more when it comes back from a turn there. */
static int32_t lap_tasks(const sched *s) {
  if (s->crewed) return s->nready + 1; /* only some had a turn: so a round is one turn for each who stands in line */
  int32_t here = atomic_load_explicit(&s->busy, memory_order_relaxed) + 1; /* what the thread did before has turns, too */
  return s->lap.tasks < here ? s->lap.tasks : here;
}
/* Every so often, with the time. While all others sleep, two that talk to each other have one turn after the other, thousands of
 * them, and each is over at once. With these a round would seem to be short, however long it takes as soon as the others are
 * back. So where nobody waited since the last look neither the time nor the turns count, unless nobody ever waits. */
static void lap_look(sched *s, int64_t now) {
  if (now <= s->lap.at) return;
  s->lap.took[s->lap.waits] += now - s->lap.at;
  s->lap.turns[s->lap.waits] += s->lap.ran;
  s->lap.at = now;
  s->lap.ran = s->lap.waits = 0;
}
/* What a round takes. That is never 0 where there was something to do, or nobody would give this thread any, however short its
 * round is (`even_in`): where all that had a turn are over, as at one that takes only short ones from the others, it is as if
 * one were there, and where nobody had a turn it is all of that time. */
static int64_t lap_ns(const sched *s, int32_t tasks) {
  int waited = s->lap.turns[1] > 0;
  int64_t turns = s->lap.turns[waited];
  return turns ? s->lap.took[waited] * (tasks > 0 ? tasks : 1) / turns : s->lap.took[0];
}
#ifdef PION_AIO_TESTING
/* `begin` 1: this thread counts anew, and until that is -1 it gives nothing away. 0: so many turns has it counted since then, of
 * so many `tasks`. */
int64_t pion_aio_test_lap(int32_t begin, int32_t *tasks);
int64_t pion_aio_test_lap(int32_t begin, int32_t *tasks) {
  CALL(WAITS);
  sched *s = t_sched;
  if (begin) {
    lap_begin(s, INT64_MAX / 2);
    s->lap.uneven = 0;
    if (begin < 0) s->lap.since = 0;
    return 0;
  }
  *tasks = lap_tasks(s);
  return s->lap.turns[0] + s->lap.turns[1] + s->lap.ran;
}
/* It looks, as if each turn since the last look had taken so many ns, and where nobody had one, all of the time: what a round
 * takes by all since it began. */
int64_t pion_aio_test_lap_look(int64_t each);
int64_t pion_aio_test_lap_look(int64_t each) {
  CALL(WAITS);
  sched *s = t_sched;
  lap_look(s, s->lap.at + each * (s->lap.ran ? s->lap.ran : 1));
  return lap_ns(s, lap_tasks(s));
}
static void takes_time(int64_t lap) { /* that of a thread which is never without something to do */
  if (lap > 0) return;
  fprintf(stderr, "aio: a thread at full load told that a round takes no time\n");
  abort();
}
#else
#define takes_time(lap) ((void)0)
#endif
/* It came with `fiber_post`. */
static void fiber_arrived(sched *s, fiber *f) {
  f->moves = 0;
  moves_in(s, f);
  if (!s->crewed) f->over_at = 0; /* here nobody asks since when it waits */
  s->lap.since = 0; /* with more to do than what it measured so far */
}
/* `f` waits at another thread, and a task of this one wakes it: if that one is quick, `f` goes on here, next, and if it is steady, `f`
 * lies in the ring here. So two that talk to each other are at one thread from then on, and none has to be told of anything, which
 * takes several times as long as all that such two do in between. Where that would be too many for one thread those with nothing to do take some again
 * (`woken_look`). If the one that wakes it goes on for long after that, or did not show yet that it does not, both are better
 * off with a core for each: then `f` goes on at its own thread, if that has nothing to do (`rests`), and else it lies in the
 * ring here, for whoever comes first. Where turns take long it is left there by a quick one, too, while that thread was called
 * and did not come yet: it finds `f` as it comes, and need not look for what lies here.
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
  const int pace = MOVE_ALL() ? QUICK_ONE : s->cur->pace, along = MOVE_ALL() || comes_along(s, f), slow = s->slow && !MOVE_ALL();
  int how = NOT_ALONG;
  pace_from(s, f);
  if (!atomic_load_explicit(&f->loose, memory_order_acquire)) return NOT_ALONG; /* it may still run, or it has to stay */
  seat *v = seat_in(s, f->of->io);
  if (!v || !may_run(v, f)) return NOT_ALONG;
  POST_GAP();
  lock_soon(&from->mu);
  if (!atomic_load_explicit(&f->loose, memory_order_relaxed)) {} /* a cancel was first, and it goes on there */
  else if (!calm && atomic_load(&from->rests) && (!along || (slow && atomic_load(&from->posted)))) {
    how = left_there(from, f);
    if (how == TO_TELL) atomic_store_explicit(&from->told_in, this_turn(s), memory_order_relaxed);
  }
  else if (woken_room(v, f->is_long)) { /* else it need not wait here behind so many */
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
  moves_in(s, f);
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_pulled, 1);
#endif
  *call = along && pace == QUICK_ONE && !calm && !f->is_long ? soon_put(s, f) : woken_ring(s, f, pace, calm);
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
  lock_soon(&from->mu);
  if (atomic_load(&from->rests)) how = left_there(from, f);
  pthread_mutex_unlock(&from->mu);
  return how;
}
/* The running one can go on already, but its stack is in use still. */
static int may_leave(const sched *s, const fiber *f, const io_t *io) {
  return f != s->cur && f->roams && !f->stays && f->as && f->of && !f->g && f->of->io == io;
}
/* Whether one of those that can go on here may go to `to`, or, if that is NULL, to a thread that is not there yet. Of several
 * guests each may run its own tasks alone. */
static int one_may_go(const sched *s, const io_t *io, const seat *to) {
  const fiber *f = s->crewed ? s->news.first : s->ready;
  while (f && !(may_leave(s, f, io) && (!to || to->hired || f->of->in->root == to))) f = f->next;
  return f != NULL;
}
/* The thread it goes to may be over by now, and its Io too: but not while a task of that Io is here which may go there. */
static int may_move(const sched *s, const fiber *f) {
  if (!may_leave(s, f, s->lap.io)) return 0;
  if (!s->lap.hired) return f->of->in->root == s->lap.to;
  int32_t n = atomic_load(&f->of->io->nhired);
  while (n-- > 0) if (atomic_load(&f->of->io->hired[n]) == s->lap.to) return 1;
  return 0;
}
/* Every other one of those that can go on, up to `n`, leaves the line. */
static fiber *line_leave(sched *s, int32_t n) {
  fiber *kept = NULL, *last = NULL, *go = NULL;
  int odd = 0;
  uint32_t place = s->place;
  for (fiber *f = s->ready, *next; f; f = next) {
    next = f->next;
    if (n > 0 && may_move(s, f) && (odd ^= 1)) {
      n--;
      s->lap.give--;
      s->nready--;
      woken_shift(s, place, -1);
      f->queued = 0;
      f->next = go;
      go = f;
      continue;
    }
    f->next = NULL;
    if (last) last->next = f;
    else kept = f;
    last = f;
    place++;
  }
  s->ready = kept;
  s->ready_last = last;
  woken_behind(s, 0);
  return go;
}
/* With crews those leave that came last, up to `n`: they have hardly waited here, and nothing that they need is at hand. When every other one went from the front, whoever had waited for the longest began
 * anew at the end of the other thread's line. */
static fiber *news_leave(sched *s, int32_t n) {
  fiber *go = NULL, *last = NULL, **at = &s->news.first;
  for (int32_t i = s->news.n - n; i > 0; i--) at = &(last = *at)->next;
  for (fiber *f; (f = *at);) {
    if (!may_move(s, f)) { at = &(last = f)->next; continue; }
    *at = f->next;
    s->nready--;
    s->news.n--;
    f->queued = 0;
    f->over_at = since_of(s, f); /* it waits since then, wherever it goes on */
    f->next = go;
    go = f;
  }
  s->news.last = last;
  for (int i = 0; i < MARKS; i++) if (s->marks[i].at > s->gone + s->news.n) s->marks[i].at = s->gone + s->news.n;
  woken_within(s);
  s->lap.give = 0; /* and only now: to look through thousands again would take longer than a few more of them are worth */
  return go;
}
static void sched_give(sched *s, int32_t n) {
  for (fiber *f = s->crewed ? news_leave(s, n) : line_leave(s, n), *next; f; f = next) {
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
  int again = 0;
  HANDS(io, 1); /* who is refused a thread meanwhile relies on this one */
  mu_lock(&io->lock);
  /* While it closes, a thread it had hired may be over though its seat is there. */
  for (const seat *x = atomic_load(&io->closing) ? NULL : io->seats; x; x = x->next) {
    if (x->on == s || !x->on || (!takes_woken(x) && !one_may_go(s, io, x))) continue;
    int64_t at = atomic_load(&x->on->lap.told), given = atomic_load(&x->on->lap.given), one = atomic_load(&x->on->lap.ns);
    int32_t used = atomic_load(&x->on->lap.used);
    if (MOVE_ALL()) one = (now >> 4) % 7;
    else if (now - given < LAP_OLD && at <= given) continue; /* it does not know yet what the last ones changed */
    else if (now - at > LAP_OLD) {
      if (!atomic_load(&x->on->asleep)) continue; /* one task computes there */
      one = used = 0;
    } else if (!one && used >= LAP_ROOM) continue; /* it gets none, so it must not stand in front of one that would get some */
    if (best && (one > least || (one == least && used >= load))) continue;
    best = x;
    least = one;
    load = used;
    had = given;
  }
  int hire = !atomic_load(&io->closing) && atomic_load(&io->nhired) < atomic_load(&io->cores) - 1 && (!best || least || load);
  if (hire) load = least = had = 0;
  if (!best && !hire) n = 0;
  else if (MOVE_ALL()) n = 1;
  else if (!least) n = (int64_t)s->lap.tasks * (1024 - load) / (2048 - load);
  else if (lap > least + least / 2) n = s->lap.tasks * (lap - least) / (2 * lap);
  if (n > 0 && !MOVE_ALL() && !s->lap.uneven) { /* once may be an accident of the system's */
    *uneven = 1;
    n = 0;
  }
  if (n > 0 && hire && (!one_may_go(s, io, NULL) || !(best = seat_hire(io, &again)))) { /* the system may have none, or one is on its way */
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
  if (again) seat_call(io);
  HANDS(io, -1);
  return n > 0;
}
#ifdef PION_AIO_TESTING
/* Of 100 tasks that each wait 10 ms for a turn so many would go from here, and to the how manieth (`to`) of the `n` other threads
 * of the Io in which this one took its last seat, or to one that is hired for them (`n`), if those had just told so (a round in us,
 * so much of their time in use), and (`again`) for the second time. -1: there are not so many. All of them sleep meanwhile, and
 * nothing does go. */
int32_t pion_aio_test_even(const int32_t (*told)[2], int32_t n, int32_t again, int32_t *to);
int32_t pion_aio_test_even(const int32_t (*told)[2], int32_t n, int32_t again, int32_t *to) {
  CALL(WAITS);
  sched *s = t_sched;
  io_t *io = s->seats->io;
  sched *all[8];
  int32_t there = 0, uneven = 0, goes = 0;
  int64_t now = now_ns();
  mu_lock(&io->lock);
  for (const seat *x = io->seats; x; x = x->next) if (x->on && x->on != s && there < 8) all[there++] = x->on;
  mu_unlock(&io->lock);
  if (there != n) return -1;
  for (int32_t i = 0; i < n; i++) {
    atomic_store(&all[i]->lap.ns, (int64_t)told[i][0] * 1000);
    atomic_store(&all[i]->lap.used, told[i][1]);
    atomic_store(&all[i]->lap.given, 0); /* or what an earlier test gave it would count */
    atomic_store(&all[i]->lap.told, now);
  }
  s->lap.tasks = 100;
  s->lap.uneven = again;
  if (!s->ready) sched_ask(s, 0); /* as `sched_share` does */
  if (even_in(s, io, now, 10000000, &uneven)) goes = s->lap.give;
  *to = goes ? n : -1;
  for (int32_t i = 0; i < n; i++) {
    if (goes && all[i] == s->lap.to->on) *to = i;
    atomic_store(&all[i]->lap.told, 0);
    atomic_store(&all[i]->lap.given, 0);
  }
  s->lap.uneven = 0;
  lap_begin(s, now);
  return goes;
}
#endif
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
/* So long it measures at least. */
static int64_t lap_least(const sched *s) { return s->crewed ? LAP_MOST : s->lap.more && s->nready >= LINE_LONG ? LAP_SOON : LAP_LEAST; }
#ifdef PION_AIO_TESTING
/* As if so many stood in line here. */
int64_t pion_aio_test_lap_least(int32_t in_line);
int64_t pion_aio_test_lap_least(int32_t in_line) {
  CALL(WAITS);
  sched *s = t_sched;
  const int32_t had = s->nready;
  s->nready = in_line;
  const int64_t least = lap_least(s);
  s->nready = had;
  return least;
}
/* So many are to go from here yet. */
int32_t pion_aio_test_lap_gives(void);
int32_t pion_aio_test_lap_gives(void) {
  CALL(WAITS);
  return t_sched->lap.give;
}
#endif
/* From time to time, between two tasks. */
static void sched_share(sched *s) {
  int64_t now = turns_now();
  if (s->switches >= SHARED_AT(s)) turns_over(s, now);
  if (is_alone(s)) { /* but how long turns take counts there, too: see `soon_over` */
    s->lap.give = 0; /* it may just have been another Io's guest */
    return;
  }
  if (s->lap.give > 0) {
    if (now < s->lap.until && !MOVE_ALL()) {
      if (s->nready >= (s->lap.apart ? 1 : 2)) sched_give(s, s->lap.give);
      if (s->lap.give > 0) return;
    }
    lap_begin(s, now);
    return;
  }
  if (!s->lap.since) lap_begin(s, now);
  lap_look(s, now);
  int64_t took = now - s->lap.since, ran = s->lap.turns[0] + s->lap.turns[1];
  int32_t tasks = lap_tasks(s);
  const int64_t least = lap_least(s);
  if (!MOVE_ALL() && (took < least || (ran < 3 * (int64_t)tasks && took < LAP_MOST))) return;
  s->lap.tasks = tasks;
  int64_t used = took > 0 ? (busy_time() - s->lap.busy) * 1024 / took : 1024;
  int full = !s->lap.idle || used >= 922; /* nine tenths: with few clients there is nothing to do for a moment now and then */
  int64_t lap = full ? lap_ns(s, tasks) : 0;
  if (full && took >= least) takes_time(lap); /* less only with `MOVE_ALL`, which may be over by now */
  atomic_store(&s->lap.ns, lap);
  atomic_store(&s->lap.used, full ? 1024 : used < 0 ? 0 : (int32_t)used);
  atomic_store(&s->lap.told, now);
  s->lap.apart = lap > (int64_t)tasks * APART_TURN;
  if (s->lap.apart && !s->nready) sched_ask(s, 0);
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
