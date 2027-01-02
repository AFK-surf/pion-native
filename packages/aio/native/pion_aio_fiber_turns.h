/* Who goes on next where many tasks can. A part of `pion_aio_fiber.h`.
 *
 * All stand in one line and go on in the order in which they could. But once `FAR_APART` others had a turn since a task had its last one,
 * what it needs (its stack, its socket) is no longer in the processor's cache, and to fetch it again takes a third of the time. So
 * then a crew of `CREW` goes on again and again for a while, and only after that the next ones do. Until the time of a task is over
 * (`until`) it is hot: what it receives it takes at once if it is there (`takes_at_once`). When nobody of the crew can go on, since
 * all wait for their clients, the next ones join it, with a time of their own. So the crew becomes as large as it takes to have work
 * all the time, and with clients that take their time nobody loses. With several crews side by side each has only a part of the turns,
 * and the time of each passes as many times slower (`crews_clock`).
 *
 * Whether they are that far apart they say by one count, the same with crews and without (`fiber_votes`). Crews begin when the
 * kernel tells of something and most say yes (`crews_fed`). They are over when most say no, when fewer than a crew can go on, or
 * when the kernel has told of nothing for a `ROUND` (`crew_next`). Tasks that only wake each other or compute never have them: they
 * need little from memory, and to write down whose turn it is takes as long as a tenth of a message.
 *
 * Nothing is handed over when they begin or end. Whoever can go on stands in line, before and after in the order in which it could,
 * and what the others wait for the kernel tells this thread, whichever way it was asked: so nothing is lost, and nobody is left out.
 *
 * A thread that has seats does all of this, too. What makes the threads even goes by how long it takes until everybody has had a turn
 * (`sched_share`), and with crews that is as many turns as there stand in line (`lap_tasks`), since only some of them had any. Whoever
 * goes to another thread then leaves the end of the long line (`news_leave`): it has hardly waited, and nothing that it needs is at
 * hand. It takes along since when it waits. What it has counted so far were turns of the other thread, so it begins anew (`moves_in`).
 * Those that lie in a ring are in no line. They have their turns in between, as without crews (`sched_next`).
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
#define STAY_LEAST 1000000
#define STAY_SHORT INT64_C(38000000) /* ns: stay below 40 ms delayed ACK when n <= 1000, and clear TCP_QUICKACK (0) past it */
#define STAY_MOST INT64_C(12000000)  /* ns: cap crew stay so a few connections still rotate cleanly */
#define ROUND INT64_C(240000000) /* ns: with the last turns of a crew, 300 ms */
#define LONG_TURN INT64_C(300000) /* ns: a turn that long is a long one, see `turn_ends`; about where `soon_seen` finds them long */
#define WORTH_PCT 104 /* crews must deliver >=4% more QUESTIONs per CPU second (line / each >= 1.04, ~3.85% lower CPU/q) */
#define WORTH_SAMPLE 1024 /* minimum completed QUESTION receives in each worth window */
#define WORTH_HOLD INT64_C(8000000000) /* ns: initial hold after a worth decision; doubles up to 32x on agreement */
#ifdef PION_AIO_TESTING
static _Thread_local int64_t t_clock, t_tick; /* the time there, in tests, and how long each turn takes */
static _Atomic int g_ticks; /* so many threads have such a clock */
/* What that clock says when the system's says `ns`, for a time in which no task runs: it stands still meanwhile. `AWAY`, since whoever asks may be at another thread than before its wait. */
static AWAY int64_t by_turns(int64_t ns) { return t_clock ? t_clock : ns; }
#define turns_now() by_turns(now_ns())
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
  s->since = s->row_from = s->turns_from = s->turn_at = s->lap.since = s->looked_at = s->fewer = s->crowd = s->doubts = 0;
  UNASK(s, 0);
}
/* The time there, after `more` ns. */
int64_t pion_aio_test_now(int64_t more) {
  if (t_clock) t_clock += more;
  return turns_now();
}
static _Atomic int32_t g_crew = CREW, g_far = FAR_APART;
static _Atomic int64_t g_round = ROUND, g_stay, g_long_turn = LONG_TURN; /* `g_stay`: so long whoever is there, unless 0 */
static _Atomic int32_t g_worth_pct = -1, g_worth_sample = WORTH_SAMPLE;
static _Atomic int64_t g_worth_hold = WORTH_HOLD, g_worth_line_ns, g_worth_crews_ns;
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
AS_WIDE(CREW, g_crew);
AS_WIDE(FAR_APART, g_far);
AS_WIDE(ROUND, g_round);
AS_WIDE(LONG_TURN, g_long_turn);
AS_WIDE(WORTH_PCT, g_worth_pct);
AS_WIDE(WORTH_SAMPLE, g_worth_sample);
AS_WIDE(WORTH_HOLD, g_worth_hold);
#undef CREW
#undef FAR_APART
#undef ROUND
#undef LONG_TURN
#undef WORTH_PCT
#undef WORTH_SAMPLE
#undef WORTH_HOLD
#define CREW atomic_load_explicit(&g_crew, memory_order_relaxed)
#define FAR_APART atomic_load_explicit(&g_far, memory_order_relaxed)
#define ROUND atomic_load_explicit(&g_round, memory_order_relaxed)
#define LONG_TURN atomic_load_explicit(&g_long_turn, memory_order_relaxed)
#define WORTH_PCT atomic_load_explicit(&g_worth_pct, memory_order_relaxed)
#define WORTH_SAMPLE atomic_load_explicit(&g_worth_sample, memory_order_relaxed)
#define WORTH_HOLD atomic_load_explicit(&g_worth_hold, memory_order_relaxed)
#define COUNTS(what) atomic_fetch_add_explicit(&g_##what, 1, memory_order_relaxed)
#else
#define turns_now now_ns
#define by_turns(ns) (ns)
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
static int is_crowd(const sched *s) { return s->nready - s->nahead - s->nnew >= CREW; }
/* Most say that they are far apart (`fiber_votes`), or it is so already. Then the kernel is asked for all that can go on: whoever is
 * still there has no place in the line, and its time does not count. */
static int is_apart(const sched *s) { return s->crewed || s->nfar >= CREW; }
static int is_hot(const sched *s, const fiber *f) { return s->crewed && s->share < f->until; }
/* `f` has a turn from the line, with crews from the long one, for something that came to it (`fiber.asked`). If `FAR_APART` others had one
 * since its last, that is a vote for crews, else one against them. The votes are counted up to `CREW`: so they change only when most
 * say so, and neither a few that ask all the time do that nor some that come once in a while. Only what came over a socket has a vote:
 * where a request sends and reads a file besides, each of its three turns would seem near.
 * - Whoever comes for the first time has no vote yet.
 * - Nor has whoever came from another thread (`fiber_arrived`): that one counted its own turns.
 * - Whoever comes after a long time votes for crews, once. When many of these come together they are far apart indeed. */
enum { ONE_LINE, IN_CREWS, KNOWN };
static void fiber_votes(sched *s, fiber *f) {
  int32_t far = s->crewed ? FAR_APART - FAR_APART / 8 : FAR_APART; /* or, where just about so many go on, crews would begin and end again and again */
  if (!s->crewed && s->worth.step == ONE_LINE && (s->worth.on || s->worth.warm) && f->seen && (int32_t)(f->seen - s->worth.lap) >= 0)
    s->worth.seen++;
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
  if ((n < 2 && !s->fewer) || s->switches - s->row_at < (s->quick && s->row_from ? TURNS : TURN)) return;
  int64_t now = turns_now(), took = s->row_from ? now - s->row_from : 0, turns = s->switches - s->row_at, each = took / turns;
  if (s->seats) {
    int64_t lap = 2 * each * s->crowd;
    if (n >= s->crowd || now - s->crowd_at >= (lap > ROUND / 2 ? lap : ROUND / 2)) { s->crowd = n; s->crowd_at = now; }
    n = s->crowd;
  }
  int64_t lap = each * n, may = lap ? ROUND / 2 / lap - 1 : TURN;
  s->fewer = may >= TURN ? 0 : may > 0 ? TURN - (int32_t)may : TURN;
  s->quick = took && took < turns * 1000;
  s->row_from = now;
  s->row_at = s->switches;
}
/* So many have their turn from the line while something is owed to it: all that can go on, wherever they lie (`can_go`), but those that were called for a `Mutex` and stand in front, or behind the next one there
 * (`line_behind`). Whoever something else woke stands in front, too, but goes to the end of the line then (`line_first`). With crews nobody goes in front for long. */
static int32_t line_stands(const sched *s) {
  int32_t n = s->crewed ? 0 : can_go(s);
  const fiber *f = s->ready;
  for (int behind = 0; n && f && (f->led || !behind++); f = f->next) n -= f->led && f->awaited;
  return n;
}
/* From here on the line is owed nothing. So all that were called for a `Mutex` so far are due, not only those that had been when somebody looked last (`line_called`): while turns are short nobody
 * does, and that may be for long. */
static void owes_none(sched *s) {
  s->owes = 0;
  s->due = s->ncalled;
}
/* That sees after `TURN` turns how long they took on average. While they take long (`LONG_TURNS`) each is measured by itself besides, as it ends:
 * - Whoever took `LONG_TURN` the last time gains nothing in front, and all who stand in line would wait for it. So when somebody wakes it, it goes to the end
 *   of the line (`line_first`). But one that others wait for, too (`awaited`), counts as quick, also if it took long before it began to wait: it goes behind the
 *   next one there only while something is owed, and not even then if it had been called before that (`line_called`). When that old turn counted as well it went
 *   there at each look, and never had its turn (`test_how_late`).
 *   On a thread without `seats` only a turn in front says so of one that was quick so far. What it did when its turn came from the line, as behind a wait
 *   for the system, tells nothing of what it does once somebody wakes it: whoever gets a connection of a pool only asks with it then, and computes once it
 *   has the answer. When that counted as well it stood behind all that compute, and asked only once these were through. So all of them waited for their
 *   answers at the same time, and the core had nothing to do (`test_woken_asks`).
 * - Whoever was quick goes in front as ever, `IN_A_ROW` times, also beside one that computes for long. To go by the average here, as was tried first, kept
 *   two that only talk to each other in line for as long as such a one was there: every other turn was its own then, and so the average stayed as it was.
 * - Nobody knows yet how long one takes that has its first turn, and a quick one may take long all of a sudden. A chain of these would keep the line waiting
 *   for `IN_A_ROW` long turns. So once one in front took long nobody else goes there until the line had as much time (`owes`).
 * - Where all wait so long that nobody goes in front any more (`fewer`), one still does behind each turn of the line that took long, on a thread with `seats`.
 *   Next to that turn it costs the line nothing, and two quick ones that only talk to each other get on as fast as the line does. Else each of them would have one
 *   turn in a round of all (`test_woken_between`). */
static void turn_ends(sched *s) {
  fiber *me = s->cur;
  int64_t now = turns_now(), took = now - s->turn_from;
  if (s->switches > s->turn_at) owes_none(s); /* nobody saw it begin */
  else {
    /* One that lets the others go first goes on in the same turn if none can (`turn_for`). Each part of such a turn counts by itself, since nobody
     * would have waited for more than one, and what took long is not undone by the rest. */
    int is_long = took >= LONG_TURN || (me->is_long && s->switches < s->turn_at);
    if (me->led && is_long) {
      s->owes += took;
      s->stood = line_stands(s);
    } else s->stood -= s->stood && s->switches == s->turn_at; /* a turn counts once, however many parts it has */
    if (!me->led) {
      s->owes = s->owes > took ? s->owes - took : 0;
      if (s->seats && is_long && s->nled == TURN) s->nled--;
    }
    me->is_long = is_long && !me->awaited && (s->seats || me->led || me->is_long);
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
  if (s->turn_at == s->switches + 1) return;
  s->turn_at = s->switches + 1;
  s->turn_from = turns_now();
  owes_none(s);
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
    owes_none(s);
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
/* Of those in front that were called for a `Mutex` the one that was called first goes on next (1), though something may be owed to the line. That is so for all that had been called when nothing was owed last
 * (`due`), one after the other. What these take is owed together, and whoever is called meanwhile lets the line have that first. So who was called waits at most for one turn of each of the others, until the
 * line had as much time, and for one more of each (`test_fiber_order`, `test_how_late`). No program is known that needs this at a thread with `seats`, so there it is not asked.
 * - When the one that was called last went first, like others that go in front, one of the four that hand on two locks never had its turn.
 * - When the line had its time behind each of these that took long, the last one waited for as many turns of the line: with four locks beside a task that computes for 140 ms that was 0.56 s.
 * - When `due` was only set in here, it was from long ago once turns had been short. With 16 bits for each number whoever was called after 32,768 others passed for one of those before the debt then: so two that hand
 *   on a lock for 20 ms at a time went on in front as if nothing were owed, and somebody in line waited for 0.36 s. */
static int line_called(sched *s) {
  fiber *first = NULL, *before = NULL, *was = NULL;
  for (fiber *f = s->ready; f && f->led; was = f, f = f->next)
    if (f->awaited && (!first || (int32_t)(f->called - first->called) < 0)) { first = f; before = was; }
  if (!s->owes) s->due = s->ncalled;
  if (!first || (int32_t)(first->called - s->due) >= 0) return 0;
  if (before) {
    before->next = first->next;
    if (s->ready_last == first) s->ready_last = before;
    first->next = s->ready;
    s->ready = first;
  }
  return 1;
}
static void line_first(sched *s) { /* with crews there is one at most */
  uint32_t place;
  if (!s->seats && line_called(s)) return;
  for (fiber *f, *to; (f = s->ready) && f->next && f->led && (s->owes || (f->is_long && !f->awaited));) {
    to = f->awaited ? line_unled(s, &place) : NULL;
    s->ready = f->next;
    s->place++;
    if (to) { line_behind(s, to, place, f); continue; }
    s->ready_last = s->ready_last->next = f;
    f->next = NULL;
    f->led = 0;
  }
}
/* A thread without `seats` looks while turns take long. `last`: it does not look behind the next ones, so nobody would see what the line has then, and what is owed ends here. When it was kept, each one in front that took
 * long while the others had short turns came on top of it, for as long as that went on. Once turns took long again whoever was next for a `Mutex` stood in line until all of it was paid: for 12 s, though nobody had
 * that lock (`test_fiber_order`, `test_how_late`). */
static void line_looked(sched *s, int last) {
  line_first(s);
  if (last) owes_none(s);
}
/* Reads the clock, and goes on with that of the crews. When all of one wait for their clients the next one joins, and then both have something to do. So where clients need as long for an answer as the
 * server there are always two or three, and each has only its part of the turns. While the time of each passed as if it were there alone, a connection had two or three answers for each time that it was in a
 * crew. Six or more are worth it: its memory has to come from far away once, and the last answer before it has to wait costs its client a packet of its own. So the time of the crews (`share`) passes as
 * many times slower as there are crews that have time left. Each then has as much for itself as if it were there alone, and all together need as long as one after the other would: `crew_join` counts on that. */
static void crews_clock(sched *s) {
  s->now = turns_now();
  if (!s->crewed) return;
  for (int64_t left = s->now - s->shared; left > 0;) {
    int64_t next = INT64_MAX;
    int n = 0;
    for (int i = 0; i < BESIDE; i++)
      if (s->ends[i] > s->share) { n++; if (s->ends[i] < next) next = s->ends[i]; }
    if (n < 2) { s->share += left; break; }
    if (left < n * (next - s->share)) {
      s->share += left / n;
      s->shared = s->now - left % n;
      return;
    }
    left -= n * (next - s->share);
    s->share = next; /* there is one less from here on */
  }
  s->shared = s->now;
}
/* Whether crews are worth it on this thread, measured in thread CPU time per completed QUESTION receive across a full lap of one
 * line vs settled crews. Where grouping does not beat the CPU threshold over one line, probing automatically stays in one line and
 * re-checks with exponential backoff (`WORTH_HOLD` .. `32 * WORTH_HOLD`). */
static int64_t worth_busy(const sched *s) {
#ifdef PION_AIO_TESTING
  if (atomic_load_explicit(&g_worth_line_ns, memory_order_relaxed) > 0 ||
      atomic_load_explicit(&g_worth_crews_ns, memory_order_relaxed) > 0)
    return s->worth.fake_ns;
#endif
  (void)s;
  return busy_time();
}
static void worth_step(sched *s, int step, int warm) {
  s->worth.step = (int8_t)step;
  s->worth.on = 0;
  s->worth.warm = (int8_t)warm;
  s->worth.n = 0;
  s->worth.seen = 0;
  s->worth.lap_n = 0;
  s->worth.lap = (uint32_t)s->gone + 1;
}
static void worth_slept(sched *s) {
  if (s->worth.step == ONE_LINE) worth_step(s, ONE_LINE, s->worth.warm);
  else if (s->worth.step == IN_CREWS) worth_step(s, IN_CREWS, 1);
}
static int worth_crowd(const sched *s) {
#ifdef __linux__
  if (!RINGLESS(s)) return s->nready - s->nahead - s->nnew + (int32_t)ring_ready(&s->r) >= CREW;
#endif
  return is_apart(s) && s->nready > 0;
}
static int32_t worth_depth(const sched *s) {
  int32_t n = s->nready;
#ifdef __linux__
  if (!RINGLESS(s)) n += (int32_t)ring_ready(&s->r);
#endif
  return n;
}
static void worth_begin_crews(sched *s) {
  s->worth.warm = 0;
  s->worth.on = 1;
  s->worth.n = 0;
  s->worth.at = worth_busy(s);
}
static void worth_decide(sched *s, int64_t now, int64_t took) {
  if (took <= 0 || s->worth.n <= 0) { worth_step(s, IN_CREWS, 1); return; }
  const int32_t n1 = worth_depth(s), n0 = s->worth.n0;
  if (s->worth.tries < 2 && n0 > 0 && (n1 * 4 > n0 * 5 || n0 * 4 > n1 * 5)) {
    s->worth.tries++;
    worth_step(s, ONE_LINE, 1);
    return;
  }
  s->worth.tries = 0;
  const int64_t each = took / s->worth.n, hold = WORTH_HOLD;
  const int pays = s->worth.line * 100 >= each * WORTH_PCT;
  s->worth.hold = !s->worth.hold || pays != s->worth.pays ? hold : s->worth.hold < 32 * hold ? 2 * s->worth.hold : s->worth.hold;
  s->worth.pays = (int8_t)pays;
  s->worth.until = now + s->worth.hold;
  s->worth.n0 = n1;
  worth_step(s, KNOWN, 0);
}
static __attribute__((noinline)) void worth_turn(sched *s) {
  const int32_t sample = WORTH_SAMPLE;
  if (!s->worth.began) { s->worth.began = turns_now(); s->worth.warm = 1; s->worth.lap = (uint32_t)s->gone + 1; s->worth.lap_n = 0; s->worth.seen = 0; s->worth.n = 0; }
  if (s->worth.step == ONE_LINE) {
    if (s->crewed) { s->worth.on = 0; return; }
    if (s->worth.warm) {
      if (!worth_crowd(s)) return;
      s->worth.n++;
      if (s->worth.seen >= CREW || s->worth.n >= 6 * sample) {
        s->worth.warm = 0;
        s->worth.on = 1;
        s->worth.n = 0;
        s->worth.lap_n = 0;
        s->worth.seen = 0;
        s->worth.lap = (uint32_t)s->gone + 1;
        s->worth.at = worth_busy(s);
      }
      return;
    }
    if (!s->worth.on) {
      if (!worth_crowd(s)) return;
      s->worth.at = worth_busy(s);
      s->worth.lap = (uint32_t)s->gone + 1;
      s->worth.lap_n = 0;
      s->worth.n = 0;
      s->worth.seen = 0;
      s->worth.on = 1;
      return;
    }
    s->worth.n++;
#ifdef PION_AIO_TESTING
    { int64_t ns = atomic_load_explicit(&g_worth_line_ns, memory_order_relaxed); if (ns > 0) s->worth.fake_ns += ns; }
#endif
    const int32_t lap_done = s->worth.seen >= (CREW >= 8 ? CREW / 8 : 1);
    if (lap_done) {
      if (s->worth.n < sample) {
        s->worth.lap = (uint32_t)s->gone + 1;
        s->worth.lap_n = s->worth.n;
        s->worth.seen = 0;
        return;
      }
    } else if (s->worth.n < 6 * sample) {
      return;
    }
    const int64_t took = worth_busy(s) - s->worth.at;
    if (took <= 0) { s->worth.on = 0; return; }
    s->worth.line = took / s->worth.n;
#ifdef __linux__
    if (!RINGLESS(s)) s->worth.n0 = worth_depth(s);
    else
#endif
      s->worth.n0 = lap_done ? s->worth.n - s->worth.lap_n : 0;
    worth_step(s, IN_CREWS, 1);
    return;
  }
  if (s->worth.step == IN_CREWS) {
    if (!s->crewed) return;
    if (s->worth.warm) {
      if (++s->worth.n >= 3 * sample) worth_begin_crews(s);
      return;
    }
    if (!s->worth.on) return;
#ifdef PION_AIO_TESTING
    { int64_t ns = atomic_load_explicit(&g_worth_crews_ns, memory_order_relaxed); if (ns > 0) s->worth.fake_ns += ns; }
#endif
    if (++s->worth.n >= 6 * sample) worth_decide(s, turns_now(), worth_busy(s) - s->worth.at);
  }
}
static AWAY void worth_got(void) {
  sched *s = t_sched;
  if (s && WORTH_PCT >= 0 && s->worth.step != KNOWN && is_apart(s)) worth_turn(s);
}
static int crews_wants(const sched *s) {
  if (WORTH_PCT < 0) return 1;
  return s->worth.step == KNOWN ? s->worth.pays : s->worth.step == IN_CREWS;
}
static int drains_all(const sched *s) { return s->crewed || (s->nfar >= CREW && crews_wants(s)); }
static int crews_pay(sched *s, int64_t now) {
  if (WORTH_PCT < 0) return 1;
  if (s->worth.step == KNOWN) {
    if (now >= s->worth.until) {
      s->worth.tries = 0;
      worth_step(s, ONE_LINE, s->worth.pays ? 1 : 0);
    } else if (!s->worth.pays && s->worth.n0 > 0 && now - (s->worth.until - s->worth.hold) >= ROUND &&
               worth_depth(s) * 2 > s->worth.n0 * 3) {
      s->worth.tries = 0;
      worth_step(s, ONE_LINE, 0);
    }
  }
  return crews_wants(s);
}
/* The kernel was asked and has told of something, or not (`fed`): there are crews from now on, or soon none. */
static void crews_fed(sched *s, int fed) {
  if (!s->crewed) {
    if (!s->seats) row_look(s); /* else `turns_over` does */
    if (!fed || !is_apart(s) || !crews_pay(s, turns_now()) || !is_crowd(s)) return;
    s->crewed = 1;
    s->news = (line){s->ready, s->ready_last, s->nready};
    s->ready = NULL;
    s->began = s->shared = s->now = turns_now();
    s->cur->until = 0; /* whoever runs just now is in no crew, and what is left there is from others before */
    marks_none(s);
    memset(s->ends, 0, sizeof s->ends);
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
  if (s->worth.step == IN_CREWS) worth_step(s, IN_CREWS, 1);
}
/* How long a crew goes on at most, when `n` stand in line. */
static int64_t stay_of(int32_t n) {
#ifdef PION_AIO_TESTING
  int64_t set = atomic_load_explicit(&g_stay, memory_order_relaxed);
  if (set) return set;
#endif
  int64_t each = (n <= 1000 ? STAY_SHORT : ROUND) * CREW / n;
  return each < STAY_LEAST ? STAY_LEAST : each < STAY_MOST ? each : STAY_MOST;
}
/* The first `CREW` of the long line are the next crew, or as many as there are, for as long as everybody behind them can wait. */
static void crew_join(sched *s) {
  int32_t n = s->news.n;
  int64_t has = s->now; /* when those that are there have had theirs */
  for (int i = 0; i < BESIDE; i++) if (s->ends[i] > s->share) has += s->ends[i] - s->share;
  int64_t last = since_of(s, s->news.last), each = (last + ROUND - has) / n; /* so much time there is for each of them */
  marks_add(s, last, s->gone + n);
  for (int i = 0; i < MARKS; i++) {
    int64_t before = s->marks[i].at - s->gone, left = s->marks[i].able + ROUND - has;
    if (before > CREW && left / before < each) each = left / before;
  }
  int64_t stay = stay_of(n);
  if (each * CREW < stay) stay = each * CREW;
  const fiber *behind = s->news.first;
  for (int32_t i = 0; i < CREW && behind; i++) behind = behind->next;
  if (behind && since_of(s, behind) + ROUND - has < stay) stay = since_of(s, behind) + ROUND - has;
  s->until = s->share + (stay > 0 ? stay : 0);
  s->ends[s->nends++ % BESIDE] = s->until;
  while (s->news.first != behind) {
    fiber *f = line_take(&s->news);
    fiber_votes(s, f);
    const int64_t since = since_of(s, f);
    f->able = s->now; /* so these two count when it comes back, see `crew_ready` */
    f->until = s->until;
    f->more = AGAIN;
    f->late = s->now - since > STAY_SHORT;
    line_add(&s->crew, f);
  }
  if (WORTH_PCT >= 0 && s->worth.step == IN_CREWS && s->worth.warm && s->worth.n >= 2 * WORTH_SAMPLE)
    worth_begin_crews(s);
  COUNTS(crews);
}
/* Nobody of the crew can go on: the next ones join it. 0: they are not that far apart, so few can go on, or the kernel tells of so
 * little, that all stand in one line again. */
static int crew_next(sched *s) {
  crews_clock(s);
  if (WORTH_PCT >= 0 && s->worth.step == IN_CREWS && s->worth.on && s->worth.n >= 4 * WORTH_SAMPLE)
    worth_decide(s, turns_now(), worth_busy(s) - s->worth.at);
  if (!s->unfed && s->nfar && (is_crowd(s) || s->share < s->until) && crews_pay(s, turns_now())) crew_join(s);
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
    if (is_hot(s, f) && f->more >= AGAIN / 2) {
      f->more = AGAIN;
      l = &s->crew;
    }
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
#ifdef PION_AIO_TESTING
static void line_goes(const sched *s);
#endif
/* Who goes on next. There is one. */
static inline __attribute__((always_inline)) fiber *ready_take(sched *s, const int cores) {
#ifdef PION_AIO_TESTING
  t_clock += t_tick;
  if (cores) line_goes(s);
#endif
  fiber *f = s->ready;
  s->ready = f->next;
  if (__builtin_expect(f->asked, 0)) line_turn(s, f);
  f->asked = f->early = f->queued = 0;
  s->nready--;
  if (cores) s->place++; /* the next one has that */
  if (!f->led && (cores || !s->crewed)) s->nled = s->fewer; /* a turn from the line, and that counts once, however many this one wakes. With crews see `crew_first` */
  return f;
}
#ifdef PION_AIO_TESTING
#include "pion_aio_turns_hooks.h"
#endif
