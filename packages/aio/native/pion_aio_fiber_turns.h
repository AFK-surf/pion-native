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
#define ROUND INT64_C(240000000) /* ns: with the last turns of a crew, 300 ms */
#define LONG_TURN INT64_C(300000) /* ns: a turn that long is a long one, see `turn_ends`; about where `soon_seen` finds them long */
#ifdef PION_AIO_TESTING
static _Thread_local int64_t t_clock, t_tick; /* the time there, in tests, and how long each turn takes */
static _Atomic int g_ticks; /* so many threads have such a clock */
#define turns_now() (t_clock ? t_clock : now_ns())
#define by_turns(ns) (t_clock ? t_clock : (ns)) /* what that clock says when the system's says `ns`, for a time in which no task runs: it stands still meanwhile */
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
/* The kernel was asked and has told of something, or not (`fed`): there are crews from now on, or soon none. */
static void crews_fed(sched *s, int fed) {
  if (!s->crewed) {
    row_look(s);
    if (!fed || !is_apart(s) || !is_crowd(s)) return;
    s->crewed = 1;
    s->news = (line){s->ready, s->ready_last, s->nready};
    s->ready = NULL;
    s->began = s->now = turns_now();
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
    f->able = s->now; /* so these two count when it comes back, see `crew_ready` */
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
static model model_new(int32_t n) {
  model m = {.s = calloc(1, sizeof(sched)), .was = t_sched, .f = calloc((size_t)n, sizeof(fiber))};
  if (!m.s || !m.f) abort();
  m.s->now = t_clock = 1000000000;
  m.s->cur = &m.s->none;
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
 * `told`: its thread knows by now that turns take long. Where nobody saw it begin nothing is owed to the line any more, and all that were called so far for a `Mutex` are due. */
int64_t pion_aio_test_lasted(int32_t seen, int32_t told);
int64_t pion_aio_test_lasted(int32_t seen, int32_t told) {
  model m = model_new(1);
  sched *s = m.s;
  s->switches = 7;
  s->turn_at = seen ? s->switches + seen - 1 : 3;
  s->turn_from = s->owes = 1;
  s->ncalled = 5;
  UNASK(s, told ? LONG_TURNS : 0);
  turn_lasted(s, 2);
  int64_t from = ARE_LONG(s) && s->owes == (seen != 0) && s->due == (seen ? 0 : s->ncalled) && s->turn_at == s->switches + (seen > 1) ? s->turn_from : -1;
  model_over(m);
  return from;
}
/* All of the above over a random order, `steps` turns with up to `n` tasks and a crew of `crew`, when nobody should stand in the
 * long line for longer than `round`: 0, or the line where something did not hold. Every task goes on, waits for something new or
 * not, comes back, maybe for a time that was over long before, wakes others, takes clients, starts some, ends; now and then all
 * of them wait and come back at once, for the same kind of thing, or the kernel has told of none of it, so that there are no
 * crews, or `soon_seen` finds that turns take long, or a task sees by itself that its own does. Some of those that are woken wait for a `Mutex`, and at times many others were called for one meanwhile. `most`: the longest that one
 * stood in the long line, ns. */
int32_t pion_aio_test_order(uint64_t seed, int32_t n, int32_t crew, int64_t round, int32_t steps, int64_t *most);
static void fiber_soon(sched *s, fiber *f);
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
    int64_t from, ticket;  /* since when it can go on; its number in the long line, 0: it is in another one, or -1: it got in at the front */
    int64_t turn, until;   /* its last one, unless that was `early`; so long it was hot then */
    int32_t ahead;         /* it was put in front of a crew */
    int64_t voted;         /* the number of its last turn from the long line for something that came to it, 0: none yet */
    int32_t asked;         /* what it waits for */
    int32_t slow;          /* the last of its turns that was measured took long */
    int64_t lock;          /* its number among those that were called for a `Mutex`, 0: it waits for something else */
  } place_of;
  model m = model_new(n);
  sched *s = m.s;
  fiber *f = m.f;
  place_of *at = calloc((size_t)n, sizeof *at);
  fiber **led = calloc((size_t)n, sizeof *led);
  line ready = {0}; /* the long one */
  int64_t given = 0, called = 0, joined = t_clock, fed = 0; /* the numbers in there; when the last crew began; when the kernel told of something */
  int64_t votes = 0, spoke = t_clock; /* so many such turns; until when nothing spoke against crews */
  int64_t began = -1, debt = 0; /* when the turn began that is to be measured; so long those in front took that the line has to have first, */
  int32_t stood = 0, stands[2] = {0}; /* and so many stood there then, less the turns since; so many do now, and did in the middle of this turn */
  int64_t locks = 0, due = 0;   /* so many were called for a `Mutex`, and had been when there was no debt last */
  int32_t told = 0; /* so many turns are measured from now on */
  int32_t bad = 0, nready = 0, asked = 0, row = 0, ahead = 0, against = 0, turns = 0, far = 0; /* `far`: so many votes for crews */
  int32_t was_crew = atomic_load(&g_crew), was_far = atomic_load(&g_far), apart = 1;
  int64_t was_round = atomic_load(&g_round), was_stay = atomic_load(&g_stay), was_long = atomic_load(&g_long_turn);
  if (!at || !led) abort();
  atomic_store(&g_crew, crew);
  atomic_store(&g_far, apart);
  atomic_store(&g_round, round);
  atomic_store(&g_stay, round / 2);
  atomic_store(&g_long_turn, TURN_MOST / 2);
#define NEXT(k) ((int32_t)(((seed = seed * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407)) >> 33) % (uint64_t)(k)))
  /* A new one where another one has been: what is known of that one says nothing about it. */
#define BEGINS(i) do { fiber_give(&f[i], &new_one); f[i].run = begins_none; at[i].voted = at[i].slow = at[i].lock = 0; } while (0)
  /* Whoever was called for a `Mutex` has no turn from the line. With crews nobody goes in front for long. */
#define STANDS(k) do { stands[k] = 0; for (int32_t t = 0; t < n && !s->crewed; t++) stands[k] += at[t].is == READY && !(f[t].led && at[t].lock); } while (0)
#define VOTES(i) do { \
    if (at[i].voted) far = votes - at[i].voted >= (s->crewed ? apart - apart / 8 : apart) ? far + (far < crew) : far - (far > 0); \
    at[i].voted = ++votes; \
  } while (0)
  /* `i` can go on, and stands where it has to: whoever is told something by one of the crew in front; who comes to a listener at
   * the door; a new one with the crew as long as that has its time; who has something new there too if it is one of them, until
   * half of `AGAIN` is used up; and who goes on with something it has begun every other time at most, else in the short line. */
#define NOW_READY(i) do { \
    place_of *p = &at[i]; \
    const fiber *g = &f[i]; \
    const line *l = &ready; \
    ready = s->crewed ? s->news : (line){s->ready, s->ready_last, s->nready}; \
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
    HOLDS(l->n && ((g->led ? l->first : l->last) == g || (g->led && p->lock && !s->crewed && s->nled >= TURN)) && (!g->led || !s->crewed || is_hot(s, s->cur))); \
    p->is = READY; \
    p->in = g->led ? NULL : l; \
    p->before = l->n - 1; \
    p->since = turns; \
    p->from = s->crewed ? g->able : s->now; \
    p->ticket = l != &ready ? 0 : g->led ? -1 : ++given; \
    if (ready.n == 1) joined = t_clock; \
    nready++; \
  } while (0)
  /* The running task sees that its turn lasts, and that it went on already a while ago. When it began nobody knows, unless the turn before was measured: then nothing is owed any more. */
#define SEES_ITSELF() do { \
    const int64_t from = t_clock - NEXT(took); \
    turn_lasted(s, from); \
    if (began < 0) { debt = 0; due = locks; began = from; took = t_clock - from; } \
    if (told <= 0) told = 1; \
  } while (0)
  int32_t news = 50, back = 50, turn = 2000, together = 0, late = 0, wakes = 0, doors = 0, tells = 1, wants = 0;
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
      wants = NEXT(3) * 20; /* so many of 100 that are woken wait for a `Mutex` */
      doors = NEXT(3) ? NEXT(4) : NEXT(n);
      for (int32_t i = 0; i < n; i++) f[i].door = i < doors;
      apart = (int32_t[]){1, n / 8 + 1, n / 4 + 1, n / 2 + 1, 1 << 30}[NEXT(5)];
      atomic_store(&g_far, apart);
    }
    if (NEXT(50) == 0) { const int32_t gone = NEXT(100000); locks += gone; s->ncalled += (uint32_t)gone; } /* so many were called for a `Mutex` since the last turn, and have had theirs */
    if (NEXT(200) == 0) { /* all of these numbers say the same once each is moved by as much: so they often go past the last one there is, or past half of these */
      const uint32_t to = NEXT(2) ? UINT32_C(1) << 31 : 0, by = to - (uint32_t)NEXT(9) - s->ncalled;
      s->ncalled += by;
      s->due += by;
      for (int32_t i = 0; i < n; i++) f[i].called += by;
    }
    int32_t looks = told > 0;
    if (++asked >= TURN || !s->nready || looks) { /* the ring is asked: who waits may go on, all at once or some; and new ones come */
      asked = 0;
      if (!s->nready) { /* it sleeps, and `soon_seen` does not tell it anything in its first turn behind that */
        t_clock += NEXT(300000);
        told = began = -1;
        s->turn_at = 0; /* as `sched_idle` does */
      }
      s->now = t_clock;
      if (!together || !s->nready)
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
      int32_t crewed = s->crewed, many = is_crowd(s);
      if (tells) fed = t_clock;
      crews_fed(s, tells);
      HOLDS(s->crewed == (crewed || (many && tells && far == crew)));
      if (!crewed && s->crewed) { /* all stand in the long line, since now at the latest, and nothing counts that was before */
        HOLDS(s->news.n == nready && !s->ready && s->began == t_clock && !is_hot(s, s->cur));
        joined = t_clock;
        for (int32_t i = 0; i < n; i++) {
          at[i].from = t_clock;
          at[i].turn = at[i].until = at[i].own = 0;
        }
      }
    }
    if (looks) { /* who was slow, or anybody while there is a debt, has no place in front of others: the line moves on, and nobody else goes from there */
      int32_t nled = 0;
      const fiber *next = NULL; /* but of those that were called for a `Mutex` before there was a debt the first one goes on */
      told -= told > 0;
      if (!told && debt && stood > 0) told = 1; /* somebody waits for a turn that is owed: so there is one more of them */
      if (!debt) due = locks;
      for (fiber *x = s->ready; x && x->led; x = x->next) {
        const int64_t nth = at[x - f].lock;
        led[nled++] = x;
        if (nth && nth <= due && (!next || nth < at[next - f].lock)) next = x;
      }
      int in_line = nled < s->nready;
      line_looked(s, !told);
      HOLDS(s->crewed || !next || s->ready == next);
      for (int32_t k = 0; k < nled; k++) {
        place_of *p = &at[led[k] - f];
        if (led[k]->led) continue;
        HOLDS(!s->crewed && !next && (p->lock ? debt && !in_line : p->slow || debt));
        in_line = 1;
        p->in = &ready;
        p->ticket = ++given;
      }
      HOLDS(next || !s->ready || !s->ready->next || !s->ready->led || !((at[s->ready - f].slow && !at[s->ready - f].lock) || debt));
      if (!told) { debt = 0; due = locks; } /* the last one of them: nobody sees what the line has from here on */
    }
    if (!told && NEXT(looks ? 4 : 100) == 0) told = TURN; /* one long turn right behind the last of them is enough for that */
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
      if (!s->crewed || ((some || far) && t_clock - fed <= round)) spoke = t_clock; /* `some`: a crew has its time also when the last vote for it goes as it joins */
      /* Then they are over. But while nobody can go on but those at the door they stay as they are, and keep nobody out. */
      HOLDS((against = t_clock - spoke > round / 2 ? against + (p->in != &s->doors) : 0) <= (AGAIN + 2) * n + 6 * (CREW + TURN));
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
      HOLDS((row = g->led && s->crewed + crewed == 0 ? row + !p->lock : 0) <= 2 * TURN); /* those that stood in front when the crews were over may still do so */
      HOLDS((ahead = p->ahead ? ahead + 1 : g->led ? ahead : 0) <= crew / 2);
      if (t_clock - p->from > *most) *most = t_clock - p->from;
      HOLDS(t_clock - p->from <= round + round / 6 + (5 * (int64_t)n + 12 * (CREW + TURN)) * TURN_MOST);
      g->run = NULL;
      g->awaited = 0;
      p->lock = 0;
      int64_t took = turn / 2 + NEXT(turn / 2), rest = told > 0 && NEXT(4) == 0 ? NEXT(took) : 0;
      t_clock += took - rest;
      p->is = NEXT(100) ? WAITS : GONE;
      s->cur = g;
      s->switches++;
      const int32_t led_amid = g->led; /* with crews that changes once it wakes somebody */
      if (rest) { /* `turn_for`: the thread looks in the middle of this turn, too */
        STANDS(1);
        turn_ends(s);
        if (began < 0) due = locks; /* nobody saw it begin, so nothing is owed here */
        t_clock += rest;
      }
      const int32_t sees = rest || NEXT(40) ? 0 : 1 + NEXT(2); /* before it wakes others, or behind that */
      if (sees == 1) SEES_ITSELF();
      for (int32_t k = NEXT(100) >= wakes ? 0 : NEXT(20) ? 1 : NEXT(2 * crew), t = NEXT(2) && (i ^ 1) < n ? i ^ 1 : NEXT(n); k; k--, t = t + 1 < n ? t + 1 : 0)
        if (at[t].is == WAITS && t != i) { /* two that wake each other, or anybody */
          int32_t there = s->nready, may = !s->crewed || is_hot(s, g);
          if ((f[t].awaited = NEXT(100) < wants)) { at[t].lock = ++locks; fiber_soon(s, &f[t]); }
          else fiber_first(s, &f[t]);
          HOLDS(f[t].led ? may : !there || !may || s->nled >= (s->crewed ? crew / 2 : TURN));
          NOW_READY(t);
        }
      if (sees == 2) SEES_ITSELF();
      p->asked = p->is != WAITS ? 0 : NEXT(100) < news ? QUESTION : NEXT(3) ? 0 : ANSWER;
      g->asked = (int8_t)p->asked;
      for (int32_t k = NEXT(30) ? 0 : NEXT(65), t = NEXT(n); k; k--, t = t + 1 < n ? t + 1 : 0) /* it starts some, up to `AHEAD` */
        if (at[t].is == GONE && t != i) {
          BEGINS(t);
          s->nahead++;
          fiber_ready(&f[t]);
          NOW_READY(t);
        }
      if (told > 0) { /* it stops: how long that took is known if the thread looked as it began */
        if (p->is == GONE) turn_remains(s);
        STANDS(0);
        turn_ends(s);
        for (int64_t part = took - rest, seen = began >= 0, more = 0;; part = rest, seen = more = 1) {
          const int lasts = part >= TURN_MOST / 2 || (more && p->slow), front = more || !rest ? g->led : led_amid;
          if (!seen) debt = 0;
          else if (front && lasts) { debt += part; stood = stands[!more && rest]; }
          else { debt = front ? debt : debt > part ? debt - part : 0; stood -= stood > 0 && !more; }
          if (seen) p->slow = lasts && (front || p->slow); /* only in front it shows that it takes long there, and in any turn that it no longer does */
          if (more || !rest) break;
        }
        HOLDS(began < 0 || t_clock - began == took);
        HOLDS(s->stood == stood);
      }
      began = told > 0 ? t_clock : -1;
      if (told < 0) told = 0;
      if (p->is == WAITS && !together && NEXT(4) == 0) { /* `fiber_turn`: it goes on by itself */
        fiber_ready(g);
        NOW_READY(i);
      }
    }
    if (n < 100 || step % 64 == 0) { /* each of them is in one line, once, and nobody else is; with no crew all are in one */
      ready = s->crewed ? s->news : (line){s->ready, s->ready_last, s->nready};
      const line *of[] = {&ready, &s->crew, &s->back, &s->doors};
      int32_t all = 0;
      for (int32_t k = 0; k < 4; k++) {
        const fiber *last = NULL;
        int32_t had = all;
        for (const fiber *x = of[k]->first; x && of[k]->n; last = x, x = x == of[k]->last ? NULL : x->next) {
          HOLDS(x >= f && x < f + n && at[x - f].is == READY && x->queued && at[x - f].seen != step);
          at[x - f].seen = step;
          all++;
        }
        HOLDS(all - had == of[k]->n && (!last || last == of[k]->last) && (!k || s->crewed || !of[k]->n));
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
  free(led);
  free(at);
  model_over(m);
  return bad;
}
#undef BEGINS
#undef STANDS
#undef VOTES
#undef NOW_READY
#undef SEES_ITSELF
#undef NEXT
#undef HOLDS
#endif
