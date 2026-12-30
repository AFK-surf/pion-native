/* Who goes on next where many tasks can. A part of `pion_aio_fiber.h`.
 *
 * All stand in one line and go on in the order in which they could. But once `FAR_APART` others had a turn since a task had its last one,
 * what it needs (its stack, its socket) is no longer in the processor's cache, and to fetch it again takes a third of the time. So
 * then a crew of `CREW` goes on again and again for a while, and only after that the next ones do. Until the time of a task is over
 * (`until`) it is hot: what it receives it takes at once if it is there (`takes_at_once`). When nobody of the crew can go on, since
 * all wait for their clients, the next ones join it, with a time of their own. So the crew becomes as large as it takes to have work
 * all the time, and with clients that take their time nobody loses.
 *
 * Whether they are that far apart they say by one count, the same with crews and without (`fiber_votes`). Crews begin when the
 * kernel tells of something and most say yes (`crews_fed`). They are over when most say no, when fewer than a crew can go on, or
 * when the kernel has told of nothing for a `ROUND` (`crew_next`). Tasks that only wake each other or compute never have them: they
 * need little from memory, and to write down whose turn it is takes as long as a tenth of a message.
 *
 * Nothing is handed over when they begin or end. Whoever can go on stands in line, before and after in the order in which it could,
 * and what the others wait for the kernel tells this thread, whichever way it was asked: so nothing is lost, and nobody is left out.
 *
 * Only a thread that has its tasks for itself does this. With several cores (`seats`) all stand in one line as ever: what makes
 * the threads even goes by how long it takes until everybody has had a turn (`sched_share`).
 *
 * With crews there are four lines, in each of which nobody goes past anybody else:
 * `news`, the long one. Here stands whoever has something new to do (`asked`), a question of a client above all. Only from
 *   here others join the crew.
 * `crew`: those of the crew that can go on.
 * `back`, the short one: who comes back to what it has begun, from a sleep, a file, a message. In the long line an answer that
 *   takes three waits would take three rounds. But so it may go on `AGAIN` times only and then stands in the long line
 *   once, with a new question already when half of that is used up: those that never have anything new would else have half of
 *   the time for themselves. This line and the others go on by turns, `TURN` at a time, so that the answers sent and the
 *   questions received stay together: a client that is told of each answer alone wakes up for each, and that is our time.
 *   Who comes back within `EARLY` turns goes on with the crew instead, since what it needs is still there, but never twice in
 *   a row: a few that wait for nothing long would else be all that goes on.
 * `doors`: whoever comes to a listener waits where nobody sees it, behind all who came before, and one task takes them all. As
 *   one of many in line it would have a turn in each round, and the thousandth client wait for minutes. So after each `CREW`
 *   turns of everybody else one of these has a turn, in which it takes `DOOR` clients (`door_open`). That is so many for all of
 *   them together, however many listeners there are. Who came in is answered as soon: what a task waits for first counts as
 *   something that it has begun (`fiber_asked`).
 *
 * The time of a crew is `STAY` for each one in the long line, `STAY_LEAST` to `STAY_MOST`: the more there are, the farther away
 * lies what the next ones need (with 500 connections it takes 0.02 ms until that is there, with 5000 it takes 0.4 ms), and the
 * fewer there are, the sooner everybody's turn may come. When there are too many for that, it is worked out from one thing,
 * that nobody waits for longer than `ROUND`: what somebody in the long line has left of it is shared out evenly among the crews
 * up to its own (`crew_join`). Each of a crew has one turn at least, or most of the work would be to change crews.
 *
 * Whom the running task wakes with a message goes in front of all the others (`crew_first`), if that task is hot: it does the
 * work of that crew too, in what is left of its time. Once that is over nobody goes in front any more: those that do nothing
 * but wake each other would else make every crew as long as they like, and be in all of them (`test_fiber_mix`).
 *
 * The time is as old as the last question to the ring, some 32 turns. Whoever stood in line when the crews began may have waited
 * for half a `ROUND` by then (`row_look`), and counts as if it had (`since_of`). Who waited for a time has waited
 * since that was over (`over_at`), however late the thread saw it. It may then stand behind others who came later: its whole
 * wait is longer than `ROUND` by as much as it was seen late at most, everybody else's is not. A task that computes for a second
 * makes everybody late: then the crews are as short as they can be, longest waiter first, until the line has passed once. */
#define CREW 64
/* Where one line and crews are equally fast: by how many % an HTTP server on one core answers more a second in one line, with so
 * many connections that are all busy (GitHub's machines, 16 layouts, the middle one of the machines of a kind):
 *                io_uring                                           epoll
 *                 500   512   640   700   850  1000  1400  2000      128   256   512   700  1000  2000
 * Xeon 6973P       +6     0    -9    -2          -6   -12   -13       +4    -3    -7         -12   -22
 * Xeon 8573C             +5    +5    +4    +1    -3          -1
 * Xeon 8370C                                                          +7    +2    +3         -20   -24
 * EPYC 7763        +7    +7    +7    +8    +4    -3    +1    -8       +4          +6    +1    -9
 * EPYC 9V45                         +11          +5                   -1     0     0         -14   -26
 * EPYC 9V74        +4    +6    +4    +1    -3    -2    -1   -26        0    +4     0    -5    -4   -11
 * mean             +5    +4    +1    +3    +2    -3    -3   -12       +3    +1    +1    -2   -11   -21
 * So they tie at some 900 connections with io_uring, and at some 600 with epoll, where a turn needs more of the cache. (On macOS,
 * whose clients shared the processor, one line was not behind with 850 either.) One number for all of them, in between. */
#define FAR_APART 700
#define DOOR 8 /* so of a flood about as many come in as without crews, while those that are in still get more done */
#define AGAIN 16
#define EARLY (CREW + TURN) /* turns: until the ring is asked, and with a crew in front */
#define STAY 2000 /* ns; with half of it 2000 connections get a twentieth less done */
#define STAY_LEAST 1000000
#define STAY_MOST 4000000 /* some six answers for each of the crew: more of them make hardly any difference */
#define ROUND 240000000 /* ns: with the last turns of a crew, 300 ms */
#define LONG_TURN 300000 /* ns: a turn that long is a long one, see `turn_ends`; about where `soon_seen` finds them long */
#ifndef IN_A_ROW
#define IN_A_ROW TURN /* so many go in front of all others one after the other, see `fiber_first` */
#endif
#ifdef PION_AIO_TESTING
static _Thread_local int64_t t_clock, t_tick; /* the time there, in tests, and how long each turn takes */
static _Atomic int g_ticks; /* so many threads have such a clock */
#define turns_now() (t_clock ? t_clock : now_ns())
#define TICKS() atomic_load(&g_ticks)
void pion_aio_test_tick(int64_t ns);
int64_t pion_aio_test_now(int64_t more);
/* From now on this thread's time goes by its turns, `ns` for each, so that a test finds the same on every machine; with 0 it is
 * the system's again. Nobody may wait for a time meanwhile, which would never come if all did. What was measured until then says
 * nothing: the clock may go back by that. And `stall_watch`, which goes by the system's, says to nobody that turns take long. */
static pthread_mutex_t g_watch_lock;
void pion_aio_test_tick(int64_t ns) {
  sched *s = t_sched;
  pthread_mutex_lock(&g_watch_lock); /* `soon_seen` has it for as long as it looks: so what it saw before that comes no later than this */
  atomic_fetch_add(&g_ticks, (ns != 0) - (t_tick != 0));
  pthread_mutex_unlock(&g_watch_lock);
  t_tick = ns;
  t_clock = ns ? now_ns() : 0;
  if (!s) return;
  s->row_from = s->turns_from = s->turn_at = s->lap.since = s->looked_at = s->fewer = s->crowd = s->doubts = s->timed = s->quick = 0;
  s->owes = 0;
  if (!s->crewed) s->now = 0;
  if (!s->crewed && !s->seats) s->picks = 1;
  UNASK(s, 0);
}
/* The time there, after `more` ns. */
int64_t pion_aio_test_now(int64_t more) {
  if (t_clock) t_clock += more;
  return turns_now();
}
static _Atomic int32_t g_crew = CREW, g_far = FAR_APART;
static _Atomic int64_t g_round = ROUND, g_stay, g_long_turn = LONG_TURN; /* `g_stay`: so long whoever is there, unless 0 */
static _Atomic int64_t g_crews, g_turns, g_overdue, g_clocked;
void pion_aio_test_turns(int32_t crew, int32_t far, int64_t round);
/* So many in a crew, so many others in between that a task is far apart, and so long that nobody waits longer; 0: as it is by itself. */
void pion_aio_test_turns(int32_t crew, int32_t far, int64_t round) {
  atomic_store(&g_crew, crew ? crew : CREW);
  atomic_store(&g_far, far ? far : FAR_APART);
  atomic_store(&g_round, round ? round : ROUND);
  atomic_store(&g_stay, round); /* one bound at a time */
}
int64_t pion_aio_test_stay(void), pion_aio_test_overdue(void);
/* How many turns a crew had, on average, since it was asked last; 0: there was none. */
int64_t pion_aio_test_stay(void) {
  int64_t n = atomic_exchange(&g_crews, 0), t = atomic_exchange(&g_turns, 0);
  return n ? t / n : t;
}
/* So often tasks read the clock for `io.take` and `io.put` since this was asked last (`soft_turn`). */
int64_t pion_aio_test_clocked(void);
int64_t pion_aio_test_clocked(void) { return atomic_exchange(&g_clocked, 0); }
/* The longest that one whose time was over had waited before its thread saw that, in ns, since it was asked last. */
int64_t pion_aio_test_overdue(void) { return atomic_exchange(&g_overdue, 0); }
/* What this thread has counted so far of how far apart its tasks are, and of how long their turns take. */
int32_t pion_aio_test_counted(void);
int32_t pion_aio_test_counted(void) {
  CALL(WAITS);
  return t_sched->nfar + t_sched->fewer;
}
#undef CREW
#undef FAR_APART
#undef ROUND
#undef LONG_TURN
#define CREW atomic_load_explicit(&g_crew, memory_order_relaxed)
#define FAR_APART atomic_load_explicit(&g_far, memory_order_relaxed)
#define ROUND atomic_load_explicit(&g_round, memory_order_relaxed)
#define LONG_TURN atomic_load_explicit(&g_long_turn, memory_order_relaxed)
#define COUNTS(what) atomic_fetch_add_explicit(&g_##what, 1, memory_order_relaxed)
#else
#define turns_now now_ns
#define TICKS() 0
#define COUNTS(what) ((void)0)
#endif

static void line_add(line *l, fiber *f) {
  f->next = NULL;
  if (l->first) l->last->next = f;
  else l->first = f;
  l->last = f;
  l->n++;
}
static void line_front(line *l, fiber *f) {
  f->next = l->first;
  if (!l->first) l->last = f;
  l->first = f;
  l->n++;
}
static fiber *line_take(line *l) {
  fiber *f = l->first;
  l->first = f->next;
  l->n--;
  return f;
}
static void line_join(line *l, line *behind) {
  if (behind->n) {
    if (l->n) l->last->next = behind->first;
    else l->first = behind->first;
    l->last = behind->last;
    l->n += behind->n;
  }
  *behind = (line){0};
}
/* So many can go on that there is a next crew. Those that have not begun need nothing yet, and whoever starts tasks has 64 of
 * them (`AHEAD`). */
static int is_crowd(const sched *s) { return s->nready - s->nahead >= CREW; }
/* Most say that they are far apart (`fiber_votes`), or it is so already. Then the kernel is asked for all that can go on: whoever is
 * still there has no place in the line, and its time does not count. */
static int is_apart(const sched *s) { return s->crewed || s->nfar >= CREW; }
static int is_hot(const sched *s, const fiber *f) { return s->crewed && s->now < f->until; }
/* `f` has a turn from the line, with crews from the long one, for something that came to it (`fiber.asked`). If `FAR_APART` others had one
 * since its last, that is a vote for crews, else one against them. The votes are counted up to `CREW`: so they change only when most
 * say so, and neither a few that ask all the time do that nor some that come once in a while. Only what came over a socket has a vote:
 * where a request sends and reads a file besides, each of its three turns would seem near.
 * - Whoever comes for the first time has no vote yet.
 * - Nor has whoever came from another thread (`fiber_arrived`): that one counted its own turns.
 * - Whoever comes after a long time votes for crews, once. When many of these come together they are far apart indeed. */
static void fiber_votes(sched *s, fiber *f) {
  int32_t far = s->crewed ? FAR_APART - FAR_APART / 8 : FAR_APART; /* or, where just about so many go on, crews would begin and end again and again */
  if (f->seen && (uint32_t)s->gone - f->seen >= (uint32_t)far) s->nfar += s->nfar < CREW;
  else if (f->seen) s->nfar -= s->nfar > 0;
  f->seen = (uint32_t)++s->gone;
}
static int64_t since_of(const sched *s, const fiber *f) { return f->able >= s->began ? f->able : s->began - ROUND / 2; }

/* The last one in the long line may have come just now, and tells nothing of a thousand before it that came long ago. So every
 * so often it is noted how many stand there, and since when the last of them does. Those that come soon after count as if they
 * had come with it: so nobody is left out, and nobody waits longer for it. */
static void marks_none(sched *s) {
  s->mark = 0;
  memset(s->marks, 0, sizeof s->marks);
}
static void marks_add(sched *s, int64_t able, int64_t at) {
  if (able - s->marks[s->mark].able >= ROUND / MARKS) {
    s->mark = (s->mark + 1) % MARKS;
    s->marks[s->mark].able = able;
  }
  s->marks[s->mark].at = at;
}
/* ---- One line ----
 * Who goes on next at a thread that has its tasks for itself, while there are no crews: whoever has waited longest. So nobody who can go on waits for longer than 0.3 s while others compute,
 * as long as one turn of each task takes no more than half of that together. But some may go in front of that one:
 *
 * - who was woken by a message (`fiber_first`): what it is told of is still at hand. One whose last turn took long gains nothing by that, and all others would wait for it. So it goes there only if it comes
 *   once in a while, that is if somebody woke it last 16 times as long ago as that turn took (`is_rare`);
 * - who was called for a `Mutex` (`fiber_soon`): all others who want that lock wait for it, too. These go on in the order in which they were called;
 * - behind a long turn of such a one the first of the line, if its last turn did not take long. A lock that is handed on and on with long turns would else leave next to nothing to it.
 *
 * Those of the first two kinds go by turns. Whoever is not next stays where it is, and nothing changes since when it waits. Each of these two has a line of its own (`led`, `due`), so there are three with
 * what stands in `ready`, and in each of them the first has waited longest.
 *
 * Going in front costs. No more than `IN_A_ROW` do that one after the other, and fewer where turns take long (`row_look`). That is a number, and says nothing of how long these take. So once
 * turns are not known to be short each is measured, and what one in front took is owed to those who waited meanwhile (`owes`): nobody goes there until the others had as much time, or each of these its turn.
 * Who was woken by a message and is quick owes nothing. But once the one that has waited longest has done so for `LATE_ON`, whoever goes in front of it owes `COSTS` times what it takes from there on, short
 * or not. So nobody waits for longer than that, one turn of each task, and a quarter of these turns more. (And a lock that is known to be kept for longer than `SPARE` waits its turn then: that much may
 * come on top.)
 *
 * What the others had beyond that is a credit: as much as one turn of theirs took, but no more than `SPARE`. Without one a lock that is handed on and on with short turns came by once for each turn of tasks
 * that compute for 20 ms beside it.
 *
 * While turns are short (`quick`) nobody reads the clock but `row_look`, and those that messages woke stand in front of `ready` as with `seats`, the newest first. As long as nobody was called either, there is
 * nothing to choose then (`picks`). A turn that takes long all of a sudden `soon_seen` finds. What nobody has measured only pays what is owed, and is no credit. And where nobody saw a turn begin,
 * that and what went before it took `UNSEEN_LONG` at least before it counts as a long one. */
#define IS_LINE(s) (!(s)->seats && !(s)->crewed)
#define LATE_ON (ROUND / 3)
#define COSTS 4
#define SPARE (ROUND / 12)
#define UNSEEN_LONG (ROUND / 48)
enum { LONGER = 7, SHORTEST = 2 }; /* `fiber.is_long`: 1 from `LONG_TURN` on, one more for each time that it was twice as long, so LONGER or more from about `SPARE` on; `quick`: than 1 us on average */
static int32_t can_go(const sched *s);
static void row_look(sched *s), turn_ends(sched *s), turn_noted(sched *s);
/* `now` is 0 from when the thread has slept until somebody reads the clock, and below that while nobody was told of anything either. What passed in between nobody waited. */
static int64_t turns_read(sched *s) {
  const int64_t now = turns_now();
  if (s->now <= 0) s->began = s->turn_from = now;
  return s->now = now;
}
/* Somebody can go on, and nobody has read the clock since the thread slept. The first one that it is told of goes on at once, and then nobody needs to know the time: so a
 * thread whose tasks only wait for the kernel, one by one, never reads it. With the next one somebody waits, and what the turn that runs meanwhile takes from here on counts. */
static __attribute__((noinline)) void line_wakes(sched *s) {
  if (s->seats) { s->now = 1; return; } /* there nobody goes by it */
  if (s->now && !s->nready) return;
  s->turn_at = s->switches + (s->now < 0); /* nobody runs yet */
  s->row_from = turns_read(s);
  s->row_at = s->switches;
  if (!s->quick) s->picks = s->timed = 1;
}
static void line_sleeps(sched *s) { /* nobody can go on */
  if (IS_LINE(s)) {
    if (!s->quick && s->row_from && turns_now() - s->row_from < LONG_TURN) s->quick = 1; /* no turn since then took long */
    s->now = -1;
    s->picks = s->timed = 0;
    s->owes = 0;
  }
  s->row_from = 0;
  if (!s->seats) s->turn_at = -1;
}
/* While nobody had to choose those that messages woke stood in front of the line, the newest first. From here on they wait as all do. */
static void line_sorts(sched *s) {
  line l = {0};
  for (fiber *f; (f = s->ready) && f->led; line_front(&l, f)) { s->ready = f->next; f->led = 0; }
  if (!l.n) return;
  line_join(&s->led, &l);
  s->picks = 1;
}
static line line_whole(sched *s) { /* they all stand in one line from here on, and whoever was to go in front does so there */
  line_sorts(s);
  line l = {0}, ready = {s->ready, s->ready_last, s->nready - s->led.n - s->due.n};
  line_join(&l, &s->led);
  line_join(&l, &s->due);
  line_join(&l, &ready);
  s->picks = s->timed = 0;
  return l;
}
static void line_shared(sched *s) { /* it gets its first seat: from here on `sched_next` says who goes on */
  line all = line_whole(s);
  s->ready = all.first;
  s->ready_last = all.last;
  if (s->owes < 0) s->owes = 0;
  if (s->now <= 0) s->now = 1;
}
static void line_alone(sched *s) { /* its last seat is gone: what is written down there says nothing here */
  s->now = s->owes = 0;
  s->turn_at = -1;
  s->picks = 1;
}
#define NEVER ((int64_t)1 << 60)
static int64_t line_since(const sched *s, const fiber *f) { return !f ? NEVER : f->able > s->began ? f->able : s->began; }
static int64_t line_late(const sched *s, const fiber *f) { return s->now - LATE_ON - line_since(s, f); } /* for so long it is late, or below 0 */
static fiber *line_oldest(sched *s) { /* who has waited longest */
  line_sorts(s);
  fiber *f = s->ready;
  if (line_since(s, s->due.first) < line_since(s, f)) f = s->due.first;
  if (line_since(s, s->led.first) < line_since(s, f)) f = s->led.first;
  return f;
}
static void line_pays(sched *s, int64_t took, int64_t credit) {
  if (s->owes - took > -credit) s->owes -= took;
  else if (s->owes > -credit) s->owes = -credit;
}
/* What the running turn took is known, or what a part of it did (`turn_for`). For the thread that has crews only whether it was long. */
static void line_ends(sched *s) {
  fiber *me = s->cur;
  if (s->turn_at > s->switches) return;
  const int seen = s->turn_at == s->switches, called = s->call_at == s->switches;
  const int64_t now = s->crewed ? turns_now() : turns_read(s), took = now - s->turn_from;
  const int is_long = took >= (seen ? LONG_TURN : UNSEEN_LONG);
  if (s->crewed) s->owes = 0;
  else if (me->led && (seen || is_long)) {
    int64_t late = line_late(s, line_oldest(s));
    late = late < 0 ? 0 : late < took ? late : took;
    late = COSTS * late + (is_long || called ? took - late : 0);
    if (late) s->owes_to = now;
    s->owes += late;
  } else line_pays(s, took, !seen ? 0 : took < SPARE ? took : SPARE);
  if (seen || !s->crewed) {
    me->is_long = (int8_t)is_long;
    while (me->is_long && took >= LONG_TURN << me->is_long) me->is_long++;
    if (is_long) s->quick = 0;
  }
  if (!s->crewed && !s->quick) s->picks = 1;
  s->turn_at = s->switches + 1;
  s->turn_from = now;
}
static void line_looks(sched *s) { /* behind each look, whether the kernel was asked or not */
  if (!s->crewed) row_look(s);
  if (s->turn_at > s->switches && !can_go(s)) s->turn_at = s->switches; /* so this turn goes on, and here its next part begins */
}
static __attribute__((noinline)) void line_leaves(sched *s) { /* the running task is about to stand in line itself. What its turn took is known before that */
  if (s->turn_at == s->switches) line_ends(s);
}
static void line_goes_on(sched *s) { /* the running task has the next turn, too, and that has the same number */
  if (s->turn_at > s->switches) s->turn_at = s->switches;
  s->call_at = s->call_at > s->switches ? s->switches : -1;
}
/* Behind a turn: who goes on next is the first of `ready` from here on. */
static __attribute__((noinline)) void line_turns(sched *s) {
  if (!s->nready) return;
  fiber *const o = line_oldest(s), *const l = s->ready, *const m = s->led.first, *const c = s->due.first, *f = o;
  if (!s->quick || s->timed || s->owes > 0 || line_late(s, o) >= 0) turn_noted(s);
  const int is_late = line_late(s, o) >= 0;
  if (s->owes > 0 && line_since(s, o) >= s->owes_to) s->owes = 0;
  if (s->nready > 1 && s->owes <= 0) {
    const int may = c && s->nled <= IN_A_ROW && !(is_late && c->is_long >= LONGER);
    if (m && !(may && s->cur->led && s->call_at != s->switches)) f = m; /* one of each, by turns */
    else if (o == c && l && !l->is_long && s->call_at == s->switches && s->cur->is_long) f = l;
    else if (may) f = c;
  }
  f->led = f != o;
  if (f == c) {
    s->nled += f->led;
    s->call_at = s->switches + 1;
    line_take(&s->due);
  } else if (f == m) line_take(&s->led);
  if (f != l) {
    f->next = l;
    s->ready = f;
    if (!l) s->ready_last = f;
  }
  s->timed = !s->quick || is_late || s->owes > 0;
  s->picks = s->timed || s->led.first || s->due.first;
}
/* In one line `IN_A_ROW` of those that wake each other go in front for each turn that somebody has from it (`fiber_first`). Where
 * turns take long, all who stand there would wait too long for that. So as many fewer do that everybody has a turn within half a
 * `ROUND`, and none at all once the line alone takes that time: what is in the cache hardly matters then. The clock is read after
 * `TURN` turns, and after `TURNS` where they are short, since that takes as long as half of one that only wakes another task. With
 * two of those nobody stands in line, and it is not read.
 *
 * With `seats` those whom somebody woke lie in a ring and count as well. When that were many at once ever fewer are left of them, and the last
 * have waited since then. If only those counted who can go on now, more and more others went in front of these, and the last of a hundred waited
 * three times as long as all of them take. So it goes by the most who could go on (`crowd`), until twice as many turns are over, half a `ROUND` at
 * least (`test_fiber_late`). */
static int32_t can_go(const sched *s);
static void row_look(sched *s) {
  int32_t n = can_go(s);
  if ((n < 2 && !s->fewer && (s->seats || s->quick)) || s->switches - s->row_at < (s->quick == SHORTEST && s->row_from ? TURNS : TURN)) return;
  if (!s->seats) turn_noted(s);
  int64_t now = s->seats ? turns_now() : s->now, took = s->row_from ? now - s->row_from : 0, turns = s->switches - s->row_at, each = took / turns;
  if (s->seats) {
    int64_t lap = 2 * each * s->crowd;
    if (n >= s->crowd || now - s->crowd_at >= (lap > ROUND / 2 ? lap : ROUND / 2)) { s->crowd = n; s->crowd_at = now; }
    n = s->crowd;
  }
  int64_t lap = each * n, may = lap ? ROUND / 2 / lap - 1 : TURN;
  s->fewer = may >= TURN ? 0 : may > 0 ? TURN - (int32_t)may : TURN;
  s->quick = !took ? s->quick != 0 : took < turns * 1000 ? SHORTEST : each < LONG_TURN / IN_A_ROW;
  if (!s->seats && !s->quick) s->picks = 1;
  s->row_from = now;
  s->row_at = s->switches;
}
/* That sees after `TURN` turns how long they took on average. While they take long (`LONG_TURNS`) each is measured by itself besides, as it ends:
 * - Whoever took `LONG_TURN` the last time gains nothing in front, and all who stand in line would wait for it. So when somebody wakes it, it goes to the end
 *   of the line (`line_first`). One that others wait for, too (`awaited`), goes behind the next one there.
 * - Whoever was quick goes in front as ever, `IN_A_ROW` times, also beside one that computes for long. To go by the average here, as was tried first, kept
 *   two that only talk to each other in line for as long as such a one was there: every other turn was its own then, and so the average stayed as it was.
 * - Nobody knows yet how long one takes that has its first turn, and a quick one may take long all of a sudden. A chain of these would keep the line waiting
 *   for `IN_A_ROW` long turns. So once one in front took long nobody else goes there until the line had as much time (`owes`).
 * - Where all wait so long that nobody goes in front any more (`fewer`), one still does behind each turn of the line that took long, on a thread with `seats`.
 *   Next to that turn it costs the line nothing, and two quick ones that only talk to each other get on as fast as the line does. Else each of them would have one
 *   turn in a round of all (`test_woken_between`). */
static void turn_ends(sched *s) {
  if (!s->seats) { line_ends(s); return; }
  fiber *me = s->cur;
  int64_t now = turns_now(), took = now - s->turn_from;
  if (s->switches > s->turn_at) s->owes = 0; /* nobody saw it begin */
  else {
    /* One that lets the others go first goes on in the same turn if none can (`turn_for`). Each part of such a turn counts by itself, since nobody
     * would have waited for more than one, and what took long is not undone by the rest. */
    int is_long = took >= LONG_TURN || (me->is_long && s->switches < s->turn_at);
    if (me->led) s->owes += is_long ? took : 0;
    else {
      s->owes = s->owes > took ? s->owes - took : 0;
      if (s->seats && is_long && s->nled == TURN) s->nled--;
    }
    me->is_long = is_long && !me->awaited;
  }
  s->turn_at = s->switches + 1;
  s->turn_from = now;
}
/* The running task is over, but its turn is not: what its thread does until the next one goes on counts as well, and that is measured once the task is gone. So `none` keeps what `turn_ends` goes by. When it did not, each one that
 * somebody had woken, that took long and ended counted as a turn of the line, and the next one went in front at once: where each of them called the next one nobody in line had a turn any more (`test_woken_ends`). */
static inline __attribute__((always_inline)) void turn_remains(sched *s) {
  const fiber *me = s->cur;
  s->none.led = me->led;
  s->none.is_long = me->is_long;
  s->cur = &s->none;
}
static void turn_noted(sched *s) { /* when the one that begins now did */
  if (!s->seats && s->turn_at == s->switches) line_ends(s);
  if (s->turn_at == s->switches + 1) return;
  const int64_t now = s->seats ? turns_now() : turns_read(s);
  if (s->seats) s->owes = 0;
  else line_pays(s, now - s->turn_from, 0);
  s->turn_at = s->switches + 1;
  s->turn_from = now;
}
/* The turn that begins now is measured in any case, though most may be short here: it is that of one which took long the last time. */
static void turn_begins(sched *s) {
  turn_noted(s);
  if (!ARE_LONG(s)) UNASK(s, LONG_TURNS + TURN - 1); /* so only the next look does it, see `sched_turn` */
}
/* The same for one of which nobody knows that it takes long (`doubts`). Unless it does, all goes on as while turns are short: else two that wake each other and compute for 0.1 ms would go in front of the line
 * `IN_A_ROW` times, not each other time. So the next look only asks whether it did. */
static void turn_doubted(sched *s) {
  turn_noted(s);
  if (UNASKED(s) < TURN - 1) UNASK(s, TURN - 1);
#ifdef PION_AIO_TESTING
  s->doubted++;
#endif
}
static int turn_lasts(const sched *s) { return s->turn_at == s->switches && turns_now() - s->turn_from >= LONG_TURN; }
/* The running task lets the others go first since its turn took long, as it saw by itself, and that began at `from` at the latest. So it is measured, and the kernel is asked, as
 * where `soon_seen` finds that. But that one looks at all turns, and beside many quick ones it finds nothing, or tells in the middle of this very turn, which nobody saw begin. */
static AWAY void turn_lasted(sched *s, int64_t from) {
  if (s->switches > s->turn_at) { /* else it is known when it began */
    if (!IS_LINE(s)) s->owes = 0;
    else if (s->now > 0) line_pays(s, from - s->turn_from, 0);
    else s->now = s->began = from;
    s->turn_at = s->switches;
    s->turn_from = from;
  }
  if (!ARE_LONG(s)) UNASK(s, LONG_TURNS + TURN - 1);
}
static fiber *line_unled(const sched *s, uint32_t *place) { /* the first one that did not go in front, and its place */
  fiber *f = s->ready;
  for (*place = s->place; f && f->led; f = f->next) ++*place;
  return f;
}
static void woken_shift(const sched *s, uint32_t place, int32_t by);
static void line_behind(sched *s, fiber *to, uint32_t place, fiber *f) { /* `f`, which is in no line, goes on behind `to`, which has that place */
  f->led = 1;
  f->next = to->next;
  to->next = f;
  if (s->ready_last == to) s->ready_last = f;
  if (s->seats) woken_shift(s, place, 1);
}
static void line_first(sched *s) { /* with crews there is one at most */
  uint32_t place;
  for (fiber *f, *to; (f = s->ready) && f->next && f->led && (f->is_long || s->owes);) {
    to = f->awaited ? line_unled(s, &place) : NULL;
    s->ready = f->next;
    s->place++;
    if (to) { line_behind(s, to, place, f); continue; }
    s->ready_last = s->ready_last->next = f;
    f->next = NULL;
    f->led = 0;
  }
}
/* The kernel was asked and has told of something, or not (`fed`): there are crews from now on, or soon none. */
static void crews_fed(sched *s, int fed) {
  if (!s->crewed) {
    row_look(s);
    if (!fed || !is_apart(s) || !is_crowd(s)) return;
    s->crewed = 1;
    s->news = line_whole(s);
    s->ready = NULL;
    s->now = turns_now();
    s->began = s->now + 1; /* so all that was written down in one line was before that */
    s->cur->until = 0; /* whoever runs just now is in no crew, and what is left there is from others before */
    marks_none(s);
  }
  if (fed) s->fed = s->now;
  s->unfed = s->now - s->fed >= ROUND;
}
/* All stand in one line again. */
static void crews_over(sched *s) {
  if (!s->crewed) return;
  line_join(&s->crew, &s->back);
  line_join(&s->crew, &s->doors);
  line_join(&s->crew, &s->news);
  s->ready = s->crew.first;
  s->ready_last = s->crew.last;
  s->crew = (line){0};
  s->crewed = s->backs = s->beside = 0;
  s->until = 0;
  for (fiber *f = s->ready; f && f->led; f = f->next) f->led = 0; /* they stand there first */
  s->turn_from = s->now;
  s->began = s->owes = 0;
}
/* How long a crew goes on at most, when `n` stand in line. */
static int64_t stay_of(int32_t n) {
#ifdef PION_AIO_TESTING
  int64_t set = atomic_load_explicit(&g_stay, memory_order_relaxed);
  if (set) return set;
#endif
  int64_t stay = (int64_t)n * STAY;
  return stay < STAY_LEAST ? STAY_LEAST : stay < STAY_MOST ? stay : STAY_MOST;
}
/* The first `CREW` of the long line are the next crew, or as many as there are, for as long as everybody behind them can wait. */
static void crew_join(sched *s) {
  int32_t n = s->news.n;
  int64_t last = since_of(s, s->news.last), each = (last + ROUND - s->now) / n; /* so much time there is for each of them */
  marks_add(s, last, s->gone + n);
  for (int i = 0; i < MARKS; i++) {
    int64_t before = s->marks[i].at - s->gone, left = s->marks[i].able + ROUND - s->now;
    if (before > CREW && left / before < each) each = left / before;
  }
  int64_t stay = stay_of(n);
  if (each * CREW < stay) stay = each * CREW;
  const fiber *behind = s->news.first;
  for (int32_t i = 0; i < CREW && behind; i++) behind = behind->next;
  if (behind && since_of(s, behind) + ROUND - s->now < stay) stay = since_of(s, behind) + ROUND - s->now;
  s->until = s->now + (stay > 0 ? stay : 0);
  while (s->news.first != behind) {
    fiber *f = line_take(&s->news);
    fiber_votes(s, f);
    f->able = s->now > s->began ? s->now : s->began; /* so these two count when it comes back, see `crew_ready` */
    f->until = s->until;
    f->more = AGAIN;
    line_add(&s->crew, f);
  }
  COUNTS(crews);
}
/* Nobody of the crew can go on: the next ones join it. 0: they are not that far apart, so few can go on, or the kernel tells of so
 * little, that all stand in one line again. */
static int crew_next(sched *s) {
  s->now = turns_now();
  if (!s->unfed && s->nfar && (is_crowd(s) || s->now < s->until)) crew_join(s);
  else crews_over(s);
  return s->crewed;
}

/* With a crew: `f` has its place. It can go on from now on, or could already when its time was over. */
static __attribute__((noinline)) void crew_ready(sched *s, fiber *f) {
  if (f->run || f->able < s->began) { /* what is left there was another task's, or is from before there were crews */
    f->more = AGAIN;
    f->until = f->turn = 0;
  }
  if (f->run) f->asked = 0;
  f->able = f->over_at ? f->over_at : s->now;
  if (f->able < s->began) f->able = s->began;
  f->over_at = 0;
  f->queued = 1;
#ifdef PION_AIO_TESTING
  if (s->now - f->able > atomic_load_explicit(&g_overdue, memory_order_relaxed)) atomic_store(&g_overdue, s->now - f->able);
#endif
  if (f->led == FIRST) {
    f->led = 1;
    if (s->cur->until > f->until) f->until = s->cur->until; /* it does the work of that crew */
    line_front(&s->crew, f);
    return;
  }
  f->led = 0;
  if (f->door && s->doors.n < CREW) { line_add(&s->doors, f); return; } /* more of them wait as everybody does */
  line *l = NULL;
  if (f->run) { /* a new one goes on with the crew that is there */
    f->until = s->until;
    l = is_hot(s, f) ? &s->crew : &s->back;
  } else if (f->asked == QUESTION) {
    if (is_hot(s, f) && f->more >= AGAIN / 2) l = &s->crew;
  } else if (f->more > 0) {
    f->more--;
    f->early = s->switches - f->turn + s->crew.n < EARLY;
    l = f->early ? &s->crew : &s->back;
  }
  line_add(l ? l : &s->news, f);
}
static void fiber_resume(fiber *f);
/* `fiber_first` with a crew. Those that wake each other would keep the others out like that, so at most half as many as there are
 * in a crew go in front for each turn that somebody has from a line, and only while the time of whoever wakes them lasts. */
static void crew_first(sched *s, fiber *f) {
  fiber *me = s->cur;
  if (is_hot(s, me)) {
    if (!me->led) { /* it had its turn from a line, and that counts once, however many it wakes */
      me->led = 1;
      s->nled = 0;
    }
    if (s->nready && s->nled < CREW / 2) {
      s->nled++;
      f->led = FIRST;
    }
  }
  fiber_resume(f);
}

/* Whether the next turn is the short line's: `TURN` for it and `TURN` for the crew, as long as there are both. It comes before
 * others join the crew: those that just left it go on with their own. */
static int back_next(sched *s) {
  if (!s->back.n) s->backs = 0;
  else if (s->backs <= 0 && (s->beside >= TURN || (!s->crew.n && (s->beside || !s->news.n)))) {
    s->backs = TURN;
    s->beside = 0;
  }
  if (s->backs > 0) { s->backs--; return 1; }
  return 0;
}
/* What `n` needs first, whose turn is the next one, comes from memory meanwhile, and where the one behind it lies. */
static inline __attribute__((always_inline)) void fetch_ahead(const fiber *n) {
  if (!n) return;
  if (!n->run) { /* it has begun, so it has a stack; 0: the thread itself, which stops for the first time, and that does no harm */
    uintptr_t stack = (uintptr_t)n->at.sp;
    for (uintptr_t i = 0; i < 4; i++) __builtin_prefetch((const void *)(stack + 64 * i));
  }
  __builtin_prefetch(n);
  if (n->next) __builtin_prefetch(n->next);
}
/* With crews: whoever goes on next is `ready` then, if anybody can. */
static __attribute__((noinline)) void crew_take(sched *s) {
  if (!s->crewed || !s->nready) return;
  line *from;
  if (s->doors.n && (++s->outside >= CREW || s->doors.n == s->nready)) {
    s->outside = 0;
    from = &s->doors;
  } else if (back_next(s)) {
    from = &s->back;
  } else if (s->crew.n || crew_next(s)) {
    from = &s->crew;
  } else {
    return; /* they are over, and all are */
  }
  fiber *f = s->ready = line_take(from);
  if (from == &s->crew) {
    if (!f->early) s->beside++;
  } else {
    f->until = s->until; /* what it needs is here now, so it may go on for a while */
    f->led = 1;          /* and begins no new count: some may be in front of the crew already */
  }
  f->turn = f->early ? 0 : s->switches; /* so the next one is not `early` again */
  COUNTS(turns);
  fetch_ahead(f->next);
  f->next = NULL;
}
/* `f` has its turn, and that is for something that came over a socket. It lies apart from `ready_take`, where those who only wake
 * each other come through with every message: they would feel it. */
static __attribute__((noinline)) void line_turn(sched *s, fiber *f) {
  if (f->led || f->run || s->crewed) return;
  fiber_votes(s, f);
  fetch_ahead(s->ready);
}
/* Who goes on next. There is one. */
static inline __attribute__((always_inline)) fiber *ready_take(sched *s, const int cores) {
#ifdef PION_AIO_TESTING
  t_clock += t_tick;
#endif
  fiber *f = s->ready;
#ifdef PION_AIO_TESTING
  if (t_clock) f->stood = t_clock - f->since;
  if (!cores && (s->led.first || s->due.first) && !s->picks) { fprintf(stderr, "aio: one that goes in front is not looked for\n"); abort(); }
#endif
  s->ready = f->next;
  if (__builtin_expect(!cores && f->asked, 0)) line_turn(s, f);
  f->asked = f->early = f->queued = 0;
  s->nready--;
  if (cores) s->place++; /* the next one has that */
  if (!f->led && !s->crewed) s->nled = s->fewer; /* a turn from the line, and that counts once, however many this one wakes. With crews see `crew_first` */
  return f;
}
#ifdef PION_AIO_TESTING
/* What follows has a scheduler of its own, with no stacks and no ring, whose clock says what the test wants. */
typedef struct { sched *s, *was; fiber *f; } model;
static void fiber_ready(fiber *f);
static inline __attribute__((always_inline)) void fiber_first(sched *s, fiber *f);
static void fiber_soon(sched *s, fiber *f);
static model model_new(int32_t n) {
  model m = {.s = calloc(1, sizeof(sched)), .was = t_sched, .f = calloc((size_t)n, sizeof(fiber))};
  if (!m.s || !m.f) abort();
  m.s->now = t_clock = 1000000000;
  m.s->cur = &m.s->none;
  m.s->turn_at = m.s->call_at = -1;
  for (int32_t i = 0; i < n; i++) {
    m.f[i].on = m.s;
    m.f[i].at.sp = (void *)&m.f[i];
  }
  t_sched = m.s;
  return m;
}
/* The kernel is asked: these can go on. */
static void model_told(model m, int32_t from, int32_t to) {
  m.s->now = t_clock;
  for (int32_t i = from; i < to; i++) fiber_ready(&m.f[i]);
  crews_fed(m.s, 1);
}
static fiber *model_next(model m) {
  if (m.s->picks) line_turns(m.s);
  if (!m.s->ready) crew_take(m.s);
  return ready_take(m.s, 0);
}
static void model_over(model m) {
  t_clock = 0;
  t_sched = m.was;
  free(m.s);
  free(m.f);
}
int64_t pion_aio_test_crew(int32_t n, int32_t before, int32_t early, int64_t us);
/* Of `n` in line the first `before` came 1 ms before the next `early`, and these have waited for `us` when the others come: how
 * long the next crew goes on then, in us. */
int64_t pion_aio_test_crew(int32_t n, int32_t before, int32_t early, int64_t us) {
  model m = model_new(n + CREW);
  sched *s = m.s;
  s->nfar = CREW; /* most have said that they are far apart */
  model_told(m, n, n + CREW); /* others for whom there are crews already, and who wait again */
  model_next(m);
  s->nready -= s->crew.n;
  s->crew = (line){0};
  for (int32_t i = 0; i < n; i++) m.f[i].asked = QUESTION;
  for (int32_t k = 0, i = 0; k < 3; k++) {
    int32_t to = k == 0 ? before : k == 1 ? before + early : n;
    model_told(m, i, to);
    i = to;
    if (k < 2 && i > CREW) { /* the first of them have joined, and wait for somebody */
      model_next(m);
      s->nready -= s->crew.n;
      s->crew = (line){0};
    }
    if (k < 2) t_clock += k ? us * 1000 : 1000000;
  }
  model_next(m);
  int64_t r = (s->until - s->now) / 1000;
  model_over(m);
  return r;
}
int32_t pion_aio_test_many(int32_t n);
/* `n` that are far apart can go on at once, each has one turn and then waits, and the time of every crew is over with it: how many
 * turns until they stand in one line again. */
int32_t pion_aio_test_many(int32_t n) {
  model m = model_new(n);
  m.s->nfar = CREW;
  for (int32_t i = 0; i < n; i++) m.f[i].asked = QUESTION;
  model_told(m, 0, n);
  int32_t r = 0;
  while (r < n && m.s->crewed) {
    model_next(m);
    if (!m.s->crewed) break;
    r++;
    t_clock += STAY_MOST;
  }
  model_over(m);
  return r;
}
int32_t pion_aio_test_votes(int32_t n, const int32_t (*of)[4], int32_t steps);
static void fiber_arrived(sched *s, fiber *f);
static void fiber_give(fiber *f, task *t);
/* In each step of `of` something new comes for the tasks from the first number to the second, at the same time for all of them, and
 * all have their turn; that so many times. With the fourth they came from another thread just before (1), or are new ones where
 * others have been (2). How many votes for crews there are in the end, or -1 if there are crews. */
int32_t pion_aio_test_votes(int32_t n, const int32_t (*of)[4], int32_t steps) {
  static task new_one;
  model m = model_new(n);
  for (int32_t k = 0; k < steps; k++)
    for (int32_t times = of[k][2]; times > 0; times--) {
      for (int32_t i = of[k][0]; i < of[k][1]; i++) {
        if (of[k][3] == 1) fiber_arrived(m.s, &m.f[i]);
        else if (of[k][3]) fiber_give(&m.f[i], &new_one);
        m.f[i].asked = QUESTION;
      }
      model_told(m, of[k][0], of[k][1]);
      while (m.s->nready) model_next(m);
      t_clock += STAY_MOST;
    }
  int32_t r = m.s->crewed ? -1 : m.s->nfar;
  model_over(m);
  return r;
}
int64_t pion_aio_test_mix(int32_t n, int32_t each, int32_t talk, int64_t us, int64_t turns[2]);
/* Of each `each` of `n` tasks two never have anything new, `us` for each turn: they do nothing but wake each other (`talk`), or
 * go on with what they have begun. The others always have something new, for 5 us each. The longest that anybody waits within a
 * second, in us, and how many turns those two (0) and the others (1) had in all. */
int64_t pion_aio_test_mix(int32_t n, int32_t each, int32_t talk, int64_t us, int64_t turns[2]) {
  model m = model_new(n);
  sched *s = m.s;
  int64_t *from = calloc((size_t)n, sizeof *from), most = 0;
  if (!from) abort();
  for (int32_t i = 0; i < n; i++) {
    if (talk && !(i % each)) continue;
    from[i] = t_clock;
    m.f[i].asked = i % each > 1;
    fiber_ready(&m.f[i]);
  }
  for (int32_t asked = TURN; t_clock < 2000000000; asked = asked < TURN ? asked + 1 : 1) {
    if (asked == TURN) model_told(m, 0, 0);
    fiber *g = s->cur = model_next(m);
    s->switches++;
    int32_t i = (int32_t)(g - m.f), news = i % each > 1;
    if (t_clock - from[i] > most) most = t_clock - from[i];
    t_clock += news ? 5000 : us * 1000;
    turns[news]++;
    if (!news && talk) {
      from[i] = 0; /* it waits for the other one of this pair */
      i += i % each ? -1 : 1;
    }
    from[i] = t_clock;
    if (!news && talk) fiber_first(s, &m.f[i]);
    else { g->asked = news; fiber_ready(g); }
  }
  /* Who never got a turn is still waiting. */
  for (int32_t i = 0; i < n; i++) if (from[i] && t_clock - from[i] > most) most = t_clock - from[i];
  free(from);
  model_over(m);
  return most / 1000;
}
/* From when on the turn of a task is measured that lasted, as it saw by itself, and that it saw go on since 2: `seen` 0 nobody saw it begin, else that was at 1, and at 2 it has let the others go first since then while none could.
 * `told`: its thread knows by now that turns take long. */
int64_t pion_aio_test_lasted(int32_t seen, int32_t told);
int64_t pion_aio_test_lasted(int32_t seen, int32_t told) {
  model m = model_new(1);
  sched *s = m.s;
  s->switches = 7;
  s->turn_at = seen ? s->switches + seen - 1 : 3;
  s->turn_from = s->owes = 1;
  UNASK(s, told ? LONG_TURNS : 0);
  turn_lasted(s, 2);
  int64_t from = ARE_LONG(s) && s->owes == (seen != 0) && s->turn_at == s->switches + (seen > 1) ? s->turn_from : -1;
  model_over(m);
  return from;
}
/* All of the above over a random order, `steps` turns with up to `n` tasks and a crew of `crew`, when nobody should stand in the
 * long line for longer than `round`: 0, or the line where something did not hold. Every task goes on, waits for something new or
 * not, comes back, maybe for a time that was over long before, wakes others, by a message or for a lock, takes clients, starts some, ends; now and then all
 * of them wait and come back at once, for the same kind of thing, or the kernel has told of none of it, so that there are no
 * crews, or `soon_seen` finds that turns take long. `most`: the longest that one stood in the long line, ns.
 * Without crews nothing of the rule is repeated here (`line_turns`), only what it is for: nobody waits for longer than 5/4 of `round` as long as one turn of
 * each takes no more than half of that together, and whoever is called for a lock goes on in the order of the calls. */
int32_t pion_aio_test_order(uint64_t seed, int32_t n, int32_t crew, int64_t round, int32_t steps, int64_t *most);
static void begins_none(void *p) { (void)p; }
#define HOLDS(what) do { if (!(what)) { bad = __LINE__; goto out; } } while (0)
int32_t pion_aio_test_order(uint64_t seed, int32_t n, int32_t crew, int64_t round, int32_t steps, int64_t *most) {
  static task new_one;
  enum { GONE, WAITS, READY };
  enum { TURN_MOST = 8000 }; /* ns */
  typedef struct {
    int32_t is, seen, own; /* `own`: it went on with something that is not new so often since it left the long line */
    int32_t early;         /* and does so with the crew now */
    const line *in;        /* where it stands: in line, or NULL in front */
    int32_t before, since; /* so many stood before it; `turns` then, by which it had to have its turn */
    int32_t all;           /* without crews: so many could go on then */
    int64_t from, ticket;  /* since when it can go on; its number in the long line, 0: it is in another one, or -1: it got in at the front */
    int64_t turn, until;   /* its last one, unless that was `early`; so long it was hot then */
    int32_t ahead;         /* it was put in front of a crew */
    int64_t voted;         /* the number of its last turn from the long line for something that came to it, 0: none yet */
    int32_t asked;         /* what it waits for */
    int32_t call;          /* its number among those that are called for a lock, 0: it is none of them */
  } place_of;
  model m = model_new(n);
  sched *s = m.s;
  fiber *f = m.f;
  place_of *at = calloc((size_t)n, sizeof *at);
  line ready = {0}; /* the long one */
  int64_t given = 0, called = 0, joined = t_clock, fed = 0; /* the numbers in there; when the last crew began; when the kernel told of something */
  int64_t votes = 0, spoke = t_clock; /* so many such turns; until when nothing spoke against crews */
  int64_t alone = t_clock, calm = t_clock; /* since when there are no crews; since when turns are short enough */
  int64_t seen = t_clock, switches = 0; /* when `soon_seen` looked last, and what it saw */
  int32_t told = 0, calls = 0, call = 0; /* so many turns are measured from now on; so many were called for a lock, and that one was the last to go on */
  int32_t bad = 0, nready = 0, asked = 0, ahead = 0, against = 0, turns = 0, far = 0; /* `far`: so many votes for crews */
  int32_t was_crew = atomic_load(&g_crew), was_far = atomic_load(&g_far), apart = 1;
  int64_t was_round = atomic_load(&g_round), was_stay = atomic_load(&g_stay), was_long = atomic_load(&g_long_turn);
  if (!at) abort();
  atomic_store(&g_crew, crew);
  atomic_store(&g_far, apart);
  atomic_store(&g_round, round);
  atomic_store(&g_stay, round / 2);
  atomic_store(&g_long_turn, TURN_MOST / 2);
#define NEXT(k) ((int32_t)(((seed = seed * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407)) >> 33) % (uint64_t)(k)))
  /* A new one where another one has been: what is known of that one says nothing about it. */
#define BEGINS(i) do { fiber_give(&f[i], &new_one); f[i].run = begins_none; at[i].voted = 0; } while (0)
#define VOTES(i) do { \
    if (at[i].voted) far = votes - at[i].voted >= (s->crewed ? apart - apart / 8 : apart) ? far + (far < crew) : far - (far > 0); \
    at[i].voted = ++votes; \
  } while (0)
  /* `i` can go on, and stands where it has to: whoever is told something by one of the crew in front; who comes to a listener at
   * the door; a new one with the crew as long as that has its time; who has something new there too if it is one of them, until
   * half of `AGAIN` is used up; and who goes on with something it has begun every other time at most, else in the short line. */
#define ENDS(l, f) ((l).n && (l).last == (f)) /* it stands there last */
#define NOW_READY(i) do { \
    place_of *p = &at[i]; \
    const fiber *g = &f[i]; \
    const line *l = s->crewed ? &ready : ENDS(s->led, g) ? &s->led : ENDS(s->due, g) ? &s->due : &ready; \
    ready = s->crewed ? s->news : (line){s->ready, s->ready_last, s->nready - s->led.n - s->due.n}; \
    HOLDS(g->queued && (!s->crewed || !(g->over_at || s->ready))); \
    if (g->run) { p->own = 0; HOLDS(!s->crewed || !g->turn); } \
    else HOLDS(!s->crewed || g->led || g->until == p->until); \
    p->early = 0; \
    p->ahead = g->led && s->crewed; \
    if (!s->crewed) {} \
    else if (g->led) l = &s->crew; \
    else if (g->door && (s->doors.n < CREW || s->doors.last == g)) l = &s->doors; \
    else if (g->run) l = is_hot(s, g) ? &s->crew : &s->back; \
    else if (g->asked == QUESTION) l = is_hot(s, g) && p->own <= AGAIN / 2 ? &s->crew : &ready; \
    else if (p->own < AGAIN) { \
      p->own++; \
      p->early = s->switches - p->turn + s->crew.n - (s->crew.n && s->crew.last == g) < EARLY; \
      l = p->early ? &s->crew : &s->back; \
    } \
    HOLDS(l->n && (g->led ? l->first : l->last) == g && (!g->led || !s->crewed || is_hot(s, s->cur))); \
    p->is = READY; \
    p->in = g->led ? NULL : l; \
    p->before = l->n - 1; \
    p->all = s->crewed ? 0 : s->nready - 1; \
    p->since = turns; \
    p->from = s->crewed ? g->able : t_clock; \
    p->ticket = l != &ready ? s->crewed - 1 : g->led ? -1 : ++given; \
    p->call = l == &s->due ? ++calls : 0; \
    if (ready.n == 1) joined = t_clock; \
    nready++; \
  } while (0)
  int32_t news = 50, back = 50, turn = 2000, together = 0, late = 0, wakes = 0, doors = 0, tells = 1, locks = 0;
  for (int32_t step = 1; step <= steps; step++) {
    if (NEXT(2000) == 0) { /* another kind of program */
      static const int32_t of[] = {0, 3, 50, 97, 100};
      news = of[NEXT(5)];
      back = NEXT(4) ? 1 + NEXT(100) : 100;
      turn = 200 + NEXT(TURN_MOST - 200);
      together = NEXT(3) == 0;
      late = of[NEXT(5)];
      tells = NEXT(4);
      wakes = of[NEXT(5)];
      locks = of[NEXT(5)];
      doors = NEXT(3) ? NEXT(4) : NEXT(n);
      for (int32_t i = 0; i < n; i++) f[i].door = i < doors;
      apart = (int32_t[]){1, n / 8 + 1, n / 4 + 1, n / 2 + 1, 1 << 30}[NEXT(5)];
      atomic_store(&g_far, apart);
      atomic_store(&g_long_turn, NEXT(2) ? TURN_MOST / 2 : round / 800);
      calm = (int64_t)n * turn > round / 8 * 5 ? INT64_MAX : calm == INT64_MAX ? t_clock : calm;
    }
    if (t_clock - seen >= round / 12) { /* `soon_seen`, and now and then it was wrong */
      if (s->switches - switches < 64) told = TURN;
      seen = t_clock;
      switches = s->switches;
    } else if (NEXT(200) == 0) told = TURN;
    const int32_t sleeps = !s->nready, looks = told > 0 || ++asked >= TURN;
    if (looks && (told > 0 || s->turn_at == s->switches)) turn_ends(s);
    if (looks || sleeps) { /* the ring is asked: who waits may go on, all at once or some; and new ones come */
      asked = 0;
      told -= told > 0;
      if (sleeps) {
        line_sleeps(s);
        t_clock += NEXT(300000);
        seen = t_clock;
        switches = s->switches;
      }
      if (s->crewed || NEXT(2)) turns_read(s);
      if (!together || sleeps)
        for (int32_t k = 0, i = NEXT(n); k < n; k++, i = i + 1 < n ? i + 1 : 0)
          if (at[i].is != READY && ((together && at[i].is == WAITS) || NEXT(100) < (at[i].is == WAITS ? back : 5))) {
            if (at[i].is == GONE) BEGINS(i);
            int64_t due = s->crewed && at[i].is == WAITS && NEXT(100) < late ? t_clock - NEXT(round / 6) : 0;
            f[i].over_at = due;
            s->nahead += f[i].run != NULL;
            fiber_ready(&f[i]);
            HOLDS(!s->crewed || f[i].able == (!due ? s->now : due > s->began ? due : s->began)); /* the next wait is another one */
            NOW_READY(i);
          }
      if (s->now < 0) s->now = 0;
      int32_t crewed = s->crewed, many = is_crowd(s);
      if (tells) fed = t_clock;
      crews_fed(s, tells);
      HOLDS(s->crewed == (crewed || (many && tells && far == crew)));
      if (!crewed && s->crewed) { /* all stand in the long line, since now at the latest, and nothing counts that was before */
        HOLDS(s->news.n == nready && !s->ready && !s->led.n && !s->due.n && s->began == t_clock + 1 && !is_hot(s, s->cur));
        joined = t_clock;
        for (int32_t i = 0; i < n; i++) {
          at[i].from = t_clock;
          at[i].turn = at[i].until = at[i].own = at[i].call = 0;
        }
      }
    }
    if (looks && !sleeps) line_looks(s);
    if (s->nready) {
      int64_t gone = s->gone;
      int32_t crewed = s->crewed, many = is_crowd(s), some = far;
      fiber *g = model_next(m);
      int32_t i = (int32_t)(g - f);
      place_of *p = &at[i];
      HOLDS(i >= 0 && i < n && p->is == READY && !g->queued && !g->asked);
      s->nahead -= g->run != NULL;
      p->is = WAITS;
      nready--;
      HOLDS(s->nready == nready && (crewed || !s->crewed));
      if (s->crewed && s->gone != gone) { /* others joined: the first ones of the long line, in their order */
        int32_t k = 0;
        for (fiber *x = g; x; x = k++ ? x->next : s->crew.first)
          if (at[x - f].ticket) {
            HOLDS((at[x - f].ticket < 0 || at[x - f].ticket > called) && x->until == s->until && x->more == AGAIN);
            if (at[x - f].ticket > 0) called = at[x - f].ticket;
            at[x - f].ticket = 0;
            at[x - f].own = 0;
            VOTES(x - f);
            gone++;
          }
        HOLDS(gone == s->gone);
        joined = t_clock;
      } else if (!s->crewed && p->ticket > 0) {
        HOLDS(p->ticket > called);
        called = p->ticket;
      }
      if (crewed && !s->crewed) /* the others stand in front of the long line now */
        for (const fiber *x = s->ready; x; x = x->next)
          if (!at[x - f].ticket) { at[x - f].ticket = -1; at[x - f].in = &ready; }
      if (!s->crewed) p->own = 0;
      if (!s->crewed && !g->led && !g->run && p->asked) VOTES(i);
      HOLDS(s->nfar == far);
      if (!s->crewed || (far && t_clock - fed <= round)) spoke = t_clock;
      HOLDS((against = t_clock - spoke > round / 2 ? against + 1 : 0) <= (AGAIN + 2) * n + 6 * (CREW + TURN)); /* then they are over */
      p->turn = p->early ? 0 : s->switches;
      p->until = g->until;
      HOLDS(s->crewed == crewed || !many || !some || t_clock - fed >= round); /* they are not over before */
      turns++;
      /* The door has one turn after each crew of others, and the short line every other `TURN`, but for those that are `early`,
       * one for each other turn at most. */
      if (p->in == &s->doors) HOLDS(turns - p->since <= (p->before + 1) * (crew + 1));
      if (p->in == &s->back) HOLDS(turns - p->since <= (p->before / TURN + 2) * 4 * TURN * (crew + 1) / crew);
      if (!s->crewed || !s->news.n) joined = t_clock;
      /* No crew keeps the others out: once its time is over each that is there has a turn, and the short line as many. */
      HOLDS(t_clock - joined <= round / 2 + (2 * (int64_t)n + 6 * (CREW + TURN)) * TURN_MOST);
      if (!crewed && p->from > alone) HOLDS(turns - p->since <= (p->all + 1) * (TURN + 2)); /* for each of them that many may have gone in front */
      HOLDS((ahead = p->ahead ? ahead + 1 : g->led ? ahead : 0) <= crew / 2);
      if (t_clock - p->from > *most) *most = t_clock - p->from;
      HOLDS(t_clock - p->from <= round + round / 6 + (5 * (int64_t)n + 12 * (CREW + TURN)) * TURN_MOST);
      if (crewed) alone = t_clock;
      else if (p->from > alone && p->from >= calm) HOLDS(t_clock - p->from <= round / 4 * 5);
      if (p->call) { HOLDS(p->call > call || crewed); call = p->call; }
      g->run = NULL;
      int64_t took = turn / 2 + NEXT(turn / 2), rest = !nready && NEXT(4) == 0 ? NEXT(took) : 0;
      t_clock += took - rest;
      p->is = NEXT(100) ? WAITS : GONE;
      s->cur = g;
      s->switches++;
      if (rest) { /* `turn_for`: it lets the others go first, and none can */
        if (told > 0 || s->turn_at == s->switches) turn_ends(s);
        line_looks(s);
        t_clock += rest;
      }
      for (int32_t k = NEXT(100) >= wakes ? 0 : NEXT(20) ? 1 : NEXT(2 * crew), t = NEXT(2) && (i ^ 1) < n ? i ^ 1 : NEXT(n); k; k--, t = t + 1 < n ? t + 1 : 0)
        if (at[t].is == WAITS && t != i) { /* two that wake each other, or anybody */
          int32_t there = s->nready, may = !s->crewed || is_hot(s, g), slow = !s->crewed && f[t].is_long;
          if (!s->crewed && NEXT(100) < locks) fiber_soon(s, &f[t]);
          else {
            fiber_first(s, &f[t]);
            HOLDS(f[t].led || ENDS(s->led, &f[t]) ? may : !there || !may || slow || s->nled >= (s->crewed ? crew / 2 : TURN));
          }
          NOW_READY(t);
        }
      p->asked = p->is != WAITS ? 0 : NEXT(100) < news ? QUESTION : NEXT(3) ? 0 : ANSWER;
      g->asked = (int8_t)p->asked;
      for (int32_t k = NEXT(30) ? 0 : NEXT(65), t = NEXT(n); k; k--, t = t + 1 < n ? t + 1 : 0) /* it starts some, up to `AHEAD` */
        if (at[t].is == GONE && t != i) {
          BEGINS(t);
          s->nahead++;
          fiber_ready(&f[t]);
          NOW_READY(t);
        }
      if (p->is == GONE) turn_remains(s);
      else if (!together && s->nready && NEXT(4) == 0) { /* `others_first`: it goes on by itself */
        if (s->timed || asked + 1 >= TURN) line_leaves(s);
        fiber_ready(g);
        NOW_READY(i);
      }
    }
    if (n < 100 || step % 64 == 0) { /* each of them is in one line, once, and nobody else is */
      ready = s->crewed ? s->news : (line){s->ready, s->ready_last, s->nready - s->led.n - s->due.n};
      const line *of[] = {&ready, &s->led, &s->due, &s->crew, &s->back, &s->doors};
      int32_t all = 0;
      for (int32_t k = 0; k < 6; k++) {
        const fiber *last = NULL;
        int32_t had = all;
        for (const fiber *x = of[k]->first; x && of[k]->n; last = x, x = x == of[k]->last ? NULL : x->next) {
          HOLDS(x >= f && x < f + n && at[x - f].is == READY && x->queued && at[x - f].seen != step);
          at[x - f].seen = step;
          all++;
        }
        HOLDS(all - had == of[k]->n && (!last || last == of[k]->last) && (!k || (k > 2) == s->crewed || !of[k]->n));
      }
      HOLDS(all == nready && s->nahead >= 0);
    }
  }
out:
  atomic_store(&g_crew, was_crew);
  atomic_store(&g_far, was_far);
  atomic_store(&g_round, was_round);
  atomic_store(&g_stay, was_stay);
  atomic_store(&g_long_turn, was_long);
  free(at);
  model_over(m);
  return bad;
}
#undef BEGINS
#undef VOTES
#undef NOW_READY
#undef ENDS
#undef NEXT
#undef HOLDS
#endif
