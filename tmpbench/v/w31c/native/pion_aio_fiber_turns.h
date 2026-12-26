/* Who goes on next. A part of `pion_aio_fiber.h`.
 *
 * While only a few tasks can go on they do so in the order in which they could. With `CROWD` of them, what a task needs (its
 * stack, its socket) is no longer in the processor's cache when its turn comes, and to fetch it again takes a third of the
 * time. So then a crew of `CREW` tasks goes on again and again for a while, before the next `CREW` do. What it receives it
 * takes at once if it is there (`in_crew`, see `fiber_op`).
 *
 * That while is `STAY` for each one that can go on, `STAY_LEAST` to `STAY_MOST`: the more there are, the farther away lies
 * what the next crew needs (with 500 connections it takes 0.02 ms until that is there, with 5000 it takes 0.4 ms), and the
 * fewer there are, the sooner everybody's turn may come. When there are too many for it, it is worked out from one thing,
 * that nobody waits for longer than `ROUND`: whoever stands at the end of the line has waited since `since`, and what is left
 * to it is shared out evenly among the crews up to its own. And no crew goes on for longer than the first one in line can
 * wait: every crew takes a little too long, and the last one in line, who came just now, does not tell of that. But each crew
 * has `LEAST` turns, or with very many tasks most of the work would be to change crews: there a round takes up to one and a
 * half times as long as if all took turns one by one.
 *
 * When nobody in the crew can go on, since all wait for their clients, the next ones join it, with the time that is theirs.
 * So the crew becomes as large as it takes to have work all the time, and with clients that take their time nobody loses.
 *
 * `ready` is the line, `crew` those of the crew that can go on. Whoever was in an earlier crew goes to the end of the line,
 * and only a crew takes from its front. So nobody in there is ever passed by. A new task goes on among the crew that is there,
 * and the crew's time stays what it is: whoever starts many lets them go first (`AHEAD`), and would, were they in line, wait
 * for its whole crew before each one. Who has just answered when its crew ends would have to stand in line only to say that it waits
 * for the next question, which may be there already, and then for that one again: it still goes on among the next crew
 * (`amid`), as long as it waits for nothing new. So tasks that only read and write files are in two crews one after the other,
 * each then larger; its time stays what it is, and so does the bound. In the crew after that such a task has one turn at most.
 *
 * Whom the running task wakes with a message goes in front of all the others (`fiber_first`), with a crew only of those in it:
 * it does the work of that crew too, in what is left of its time. Once that is over nobody goes in front any more: those that
 * do nothing but wake each other would else make every crew as long as they like, and be in all of them (`test_fiber_talk`).
 *
 * `since` is as old as the last question to the ring, some 32 turns, and older with so few tasks that nobody reads the clock
 * for them (`ring_ask`): then the first crews of a crowd are short. Who waited for a time has waited since that was over
 * (`due`), however late the thread saw it. It may then stand behind others who came later: its whole wait is longer than
 * `ROUND` by as much as it was seen late at most, everybody else's is not. A task that computes for a second makes everybody
 * late: then the crews are as short as they can be, longest waiter first, until the line has passed once.
 *
 * Whoever comes to a listener waits where nobody sees it, behind all who came before, and one task takes them all: as one of
 * many in line it would have a turn in each round, and the thousandth client wait for minutes. So with a crowd those that take
 * clients have a line of their own, `door`, and after each `CREW` turns of the others one of them has a turn, in which it takes
 * `DOOR` clients (`door_turn`). That is so many for all of them together, however many listeners there are, and it is a part of
 * the crew's time. Who came in is answered as soon: what a task waits for first counts as its own work (`is_own`). */
#define CREW 64
#define CROWD 130
#define DOOR 4 /* of twice as many the others notice more than who comes does */
#define AGAIN 16 /* so often a question may have its task wait for something else and is still answered within one round */
#define STAY 2000 /* ns; with half of it 2000 connections get a twentieth less done */
#define STAY_LEAST 1000000
#define STAY_MOST 4000000 /* some six answers for each of the crew: more of them make hardly any difference */
#define ROUND 200000000 /* ns */
#ifdef PION_AIO_TESTING
static _Thread_local int64_t t_clock, t_tick; /* the time there, in tests, and how long each turn takes */
#define turns_now() (t_clock ? t_clock : now_ns())
void pion_aio_test_tick(int64_t ns);
int64_t pion_aio_test_now(int64_t more);
/* From now on this thread's time goes by its turns, `ns` for each, so that a test finds the same on every machine; with 0 it is
 * the system's again. Nobody may wait for a time meanwhile, which would never come if all did. */
void pion_aio_test_tick(int64_t ns) { t_tick = ns; t_clock = ns ? now_ns() : 0; }
/* The time there, after `more` ns. */
int64_t pion_aio_test_now(int64_t more) {
  if (t_clock) t_clock += more;
  return turns_now();
}
static _Atomic int32_t g_crew = CREW;
static _Atomic int64_t g_round = ROUND, g_stay; /* `g_stay`: so long whoever is there, unless 0 */
static _Atomic int32_t g_crowd = CROWD;
static _Atomic int64_t g_crews, g_turns, g_overdue;
void pion_aio_test_turns(int32_t crowd, int64_t round);
int64_t pion_aio_test_stay(void);
/* How many turns a crew had, on average, since it was asked last. */
int64_t pion_aio_test_stay(void) {
  int64_t n = atomic_exchange(&g_crews, 0), t = atomic_exchange(&g_turns, 0);
  return n ? t / n : 0;
}
int64_t pion_aio_test_late(void);
/* The longest that one whose time was over had waited before its thread saw that, in ns, since it was asked last. */
int64_t pion_aio_test_late(void) { return atomic_exchange(&g_overdue, 0); }
void pion_aio_test_turns(int32_t crowd, int64_t round) {
  atomic_store(&g_crowd, crowd ? crowd : CROWD);
  atomic_store(&g_round, round ? round : ROUND);
  atomic_store(&g_stay, round); /* one bound at a time */
}
#undef CREW
#undef CROWD
#undef ROUND
#define CREW atomic_load_explicit(&g_crew, memory_order_relaxed)
#define CROWD atomic_load_explicit(&g_crowd, memory_order_relaxed)
#define ROUND atomic_load_explicit(&g_round, memory_order_relaxed)
#else
#define turns_now now_ns
#endif
/* How long a crew goes on at most, when `n` can. */
static int64_t stay_of(int32_t n) {
#ifdef PION_AIO_TESTING
  int64_t set = atomic_load_explicit(&g_stay, memory_order_relaxed);
  if (set) return set;
#endif
  int64_t stay = (int64_t)n * STAY;
  return stay < STAY_LEAST ? STAY_LEAST : stay < STAY_MOST ? stay : STAY_MOST;
}

static int in_crew(const sched *s, const fiber *f) { return s->crewed && f->crew == s->nth; }
static void line_up(fiber **first, fiber **last, fiber *f, fiber *to) { /* `f` to `to`, behind the last one */
  if (*first) (*last)->next = f;
  else *first = f;
  *last = to;
}
/* Whether it goes on in the short line, and has a place there now. */
static int goes_back(sched *s, fiber *f) {
  if (f->asked || f->more <= 0) return 0;
  f->more--;
  s->nback++;
  line_up(&s->back, &s->back_last, f, f);
  return 1;
}
/* What the crew brought is used up, or the first one in line cannot wait any longer. */
static int time_over(const sched *s) { return s->now >= s->crew_until || s->now >= s->latest; }
/* One that joined from the line comes back, or another one goes on in its place, which it wakes or starts: from now on its part of
 * the time counts. */
static int crew_brings(sched *s, fiber *f) {
  if (!f->brings || !in_crew(s, f)) return 0;
  f->brings = 0;
  if (s->part <= 0) return 0;
  s->crew_until += s->part;
  return 1;
}
#include <stdio.h>
static _Thread_local struct { int64_t at, crews, turns, back, door, line, joins, in, over, wait, most, from; } K;
static void k_joined(sched *s, const fiber *f, const fiber *last) { /* these join: how long they stood in line */
  K.joins++;
  for (;; f = f->next) {
    int64_t w = s->now - f->since;
    K.in++, K.wait += w;
    if (w > K.most) K.most = w;
    if (f == last) break;
  }
}
static void k_crew(sched *s) { /* one is over */
  int64_t t = now_ns();
  K.crews++; K.line += s->nready;
  if (s->crew_until && t > s->crew_until) K.over += t - s->crew_until;
  if (t - K.at < 1000000000) return;
  double d = K.crews, in = K.in ? K.in : 1;
  if (K.at) fprintf(stderr, "K %.2f s, %d tasks: %lld crews of %.0f who joined, %.2f ms each, over their time by %.2f ms; turns of one who joined %.2f, and for each of them %.2f from the short line; in the long line %.0f, there for %.0f ms on average, at most %.0f\n",
    (t - K.at) / 1e9, atomic_load(&s->busy), (long long)K.crews, K.in / d, (t - K.at) / 1e6 / d, K.over / 1e6 / d, K.turns / in, K.back / in, K.line / d, K.wait / 1e6 / in, K.most / 1e6);
  memset(&K, 0, sizeof K); K.at = t;
}
/* The first `CREW` in line join the crew, or as many as there are. */
static void crew_join(sched *s) {
  int64_t share = (s->ready_last->since + ROUND - s->now) / s->nready, part = stay_of(s->nready) / CREW;
  s->part = share < part ? share : part;
  fiber *first = s->ready, *last = first;
  for (int32_t n = CREW; last->crew = s->nth, last->brings = 1, last->more = AGAIN, --n && last->next;) last = last->next;
  s->ready = last->next;
  last->next = NULL;
  k_joined(s, first, last);
  line_up(&s->crew, &s->crew_last, first, last);
  s->until = last;
  s->latest = (s->ready ? s->ready->since : s->now) + ROUND; /* with nobody there now: whoever comes next */
}
/* Whether one that the running task wakes goes in front of all others (`fiber_first`). Those that wake each other would keep the
 * others out like that, so at most `IN_A_ROW` do for each turn that somebody has from a line: of `n` that can go on each has its
 * own within `n * (IN_A_ROW + 1)` switches. And with a crew only while its time lasts, and not for one that goes on after that. */
#define IN_A_ROW (CREW / 2)
static int goes_first(sched *s) {
  fiber *me = s->cur;
  if (!me->led) { /* it had its turn from a line, and that counts once, however many it wakes */
    me->led = 1;
    s->nled = 0;
  }
  if (!s->nready || s->nled >= IN_A_ROW) return 0;
  if (s->crewed) {
    crew_brings(s, me);
    if (time_over(s) || !in_crew(s, me)) return 0;
  }
  s->nled++;
  return 1;
}
/* With a crew, or in front of the others: `f` has its place. */
static __attribute__((noinline)) void crew_ready(sched *s, fiber *f) {
  if (f->run) { /* it has not begun */
    if (s->crewed) f->crew = s->nth;
    crew_brings(s, s->cur);
  }
  if (f->door && s->crewed && !f->led && s->ndoor < CREW) { /* more of them wait as everybody does */
    s->ndoor++;
    f->brings = 0;
    line_up(&s->door, &s->door_last, f, f);
    return;
  }
  if (f->led) {
    fiber **first = s->crewed ? &s->crew : &s->ready;
    if (!*first) *(s->crewed ? &s->crew_last : &s->ready_last) = f;
    f->next = *first;
    *first = f;
    if (s->cur->crew > f->crew) f->crew = s->cur->crew; /* it does the work of that crew */
  } else if (in_crew(s, f)) line_up(&s->crew, &s->crew_last, f, f);
  else if (!goes_back(s, f)) line_up(&s->ready, &s->ready_last, f, f);
  if (crew_brings(s, f) && !f->led) s->until = f;
}
static void fiber_ready(fiber *f) {
  sched *s = f->on;
  if (f->queued) return;
  f->queued = 1;
  s->nready++;
  f->next = NULL;
  f->since = f->due ? f->due : s->now;
  f->due = 0;
#ifdef PION_AIO_TESTING
  if (s->now - f->since > atomic_load_explicit(&g_overdue, memory_order_relaxed)) atomic_store(&g_overdue, s->now - f->since);
#endif
  if (f->run) {
    f->crew = 0;
    f->brings = f->waited = f->asked = 0;
    f->more = AGAIN;
  }
  f->led = f->led == FIRST;
  if (s->crewed || f->led) crew_ready(s, f);
  else line_up(&s->ready, &s->ready_last, f, f);
}
/* So many that a crowd may stand in line: then the ring is asked for all of them, since whoever is still there has no place
 * in the line, and its time does not count. */
static int has_many(const sched *s) { return atomic_load_explicit(&s->busy, memory_order_relaxed) >= CROWD; }
static void lines_join(sched *s, fiber **first, fiber *last) {
  if (!*first) return;
  last->next = s->ready;
  if (!s->ready) s->ready_last = last;
  s->ready = *first;
  *first = NULL;
}
static void crew_next(sched *s) {
  if (s->crewed && (s->ready ? !s->crew || s->until || !time_over(s) : s->until && s->nready >= CROWD)) {
    if (!s->crew) { /* all of them wait: with a few more there is always one who can go on */
      s->now = turns_now();
      if (s->crew_until < s->now) s->crew_until = s->now;
      crew_join(s);
    }
    return;
  }
  fiber *rest = s->crew;
  s->crew = NULL;
  int crowd = s->nready >= CROWD;
  for (fiber *f = rest; f; f = rest) {
    rest = f->next;
    f->next = NULL;
    f->led = 0; /* its turn comes from a line now */
    if (!crowd || !goes_back(s, f)) line_up(&s->ready, &s->ready_last, f, f);
  }
  s->until = NULL;
  if (crowd) {
    k_crew(s);
    s->nth++;
#ifdef PION_AIO_TESTING
    atomic_fetch_add(&g_crews, 1);
#endif
    s->now = turns_now();
    s->crew_until = s->now;
    if (s->ready) crew_join(s);
  } else { /* so few stand in one line, those of the other two in front */
    lines_join(s, &s->back, s->back_last);
    lines_join(s, &s->door, s->door_last);
    s->nback = s->ndoor = 0;
  }
  s->crewed = crowd;
}
static __attribute__((noinline)) fiber *crew_take(sched *s, int room) {
  fiber **from = &s->door, *f = s->door;
  int32_t others = s->nready - s->nback - s->ndoor; /* the crew's and the line's */
  if (f && (++s->outside >= CREW || s->ndoor == s->nready)) {
    s->outside = 0;
    s->ndoor--;
    f->crew = s->nth; /* whom it wakes does the work of this one */
  } else {
    from = &s->back;
    if (others ? s->backs <= 0 : s->nready < CROWD) {
      crew_next(s);
      if (s->crew || s->ready) from = s->crew ? &s->crew : &s->ready;
      s->backs = s->nback < others ? s->nback > 0 : others ? s->nback / others : 0; /* so that both are through at once */
    }
    if (from != &s->ready && s->ready && (*from)->run && !room && !(*from)->waited) { /* the first one in line may be over then, and leaves its own */
      (*from)->waited = 1;
      from = &s->ready;
      s->ready->crew = s->nth;
      s->ready->brings = 1;
      s->ready->more = AGAIN;
    }
    f = *from;
    if (from == &s->back) {
      s->nback--;
      if (s->backs > 0) s->backs--;
      if (f->run) f->crew = s->nth;
    }
  }
  if (s->crewed) { if (from == &s->back) K.back++; else if (from == &s->door) K.door++; else K.turns++; }
  *from = f->next;
  f->queued = 0;
  f->asked = 0;
  if (f == s->until) s->until = NULL;
  s->nready--;
#ifdef PION_AIO_TESTING
  if (s->crewed) atomic_fetch_add(&g_turns, 1);
#endif
  if (s->crewed && f->next) { /* what the next one needs first comes from memory meanwhile, and where the one behind it lies */
    const fiber *n = f->next;
    if (!n->run) { /* it has begun, so it has a stack */
      const char *stack = n->at.sp;
      for (int i = 0; i < 4; i++) __builtin_prefetch(stack + 64 * i);
    }
    __builtin_prefetch(n);
    if (n->next) __builtin_prefetch(n->next);
  }
  return f;
}
/* There is one. `room`: and a stack for it, should it not have begun. */
static fiber *ready_take(sched *s, int room) {
#ifdef PION_AIO_TESTING
  t_clock += t_tick;
#endif
  if (s->crewed || s->nready >= CROWD) return crew_take(s, room);
  fiber *f = s->ready;
  s->ready = f->next;
  f->queued = f->asked = 0;
  s->nready--;
  return f;
}
#ifdef PION_AIO_TESTING
int64_t pion_aio_test_crew(int32_t n, int64_t first, int64_t last, int joins);
/* `n` stand in line, the first one behind the crew has waited for `first` us, the last one for `last`: how long the crew goes on
 * once each of it had a turn and came back, after all of it had to wait `joins` times and the next ones joined. No time passes
 * meanwhile. */
int64_t pion_aio_test_crew(int32_t n, int64_t first, int64_t last, int joins) {
  sched *s = calloc(1, sizeof *s);
  fiber *f = calloc((size_t)n, sizeof *f);
  if (!s || !f) abort();
  s->now = t_clock = 1000000000;
  s->cur = &s->none;
  for (int32_t i = 0; i < n; i++) {
    f[i].on = s;
    f[i].at.sp = (void *)&f[i];
    f[i].due = s->now - (i <= CREW ? first : last) * 1000; /* its time was over then */
    fiber_ready(&f[i]);
  }
  for (;; joins--) {
    fiber *had[256];
    for (int32_t i = 0; i < CREW; i++) had[i] = ready_take(s, 1);
    for (int32_t i = 0; i < CREW; i++) fiber_ready(had[i]);
    if (!joins) break;
    for (int32_t i = 0; i < CREW; i++) ready_take(s, 1);
    for (int32_t i = 0; i < CREW; i++) { had[i]->crew = 0; had[i]->asked = 1; fiber_ready(had[i]); } /* as if others came */
  }
  int64_t left = ((s->crew_until < s->latest ? s->crew_until : s->latest) - s->now) / 1000;
  t_clock = 0;
  free(f);
  free(s);
  return left;
}
static void fiber_first(fiber *f);
int64_t pion_aio_test_talk(int32_t n, int32_t each, int64_t us, int64_t *told);
/* Of each `each` of `n` tasks two do nothing but wake each other, `us` for each time, while the others always can go on, for
 * 5 us each: the longest that anybody waits within a second, in us, and how often one of the talking ones was `told`. */
int64_t pion_aio_test_talk(int32_t n, int32_t each, int64_t us, int64_t *told) {
  sched *s = calloc(1, sizeof *s), *was = t_sched;
  fiber *f = calloc((size_t)n, sizeof *f);
  int64_t *from = calloc((size_t)n, sizeof *from), most = 0;
  if (!s || !f || !from) abort();
  t_sched = s;
  s->now = t_clock = 1000000000;
  s->cur = &s->none;
  for (int32_t i = 0; i < n; i++) {
    f[i].on = s;
    f[i].at.sp = (void *)&f[i];
    from[i] = t_clock;
    f[i].asked = i % each > 1;
    if (i % each) fiber_ready(&f[i]);
  }
  for (int32_t asked = 1; t_clock < 2000000000; asked = asked < TURN ? asked + 1 : 1) {
    if (asked == TURN) s->now = t_clock;
    fiber *g = s->cur = ready_take(s, 1);
    int32_t i = (int32_t)(g - f), talks = i % each < 2;
    if (t_clock - from[i] > most) most = t_clock - from[i];
    t_clock += talks ? us * 1000 : 5000;
    *told += talks;
    if (talks) i ^= 1; /* it waits for the same then */
    from[i] = t_clock;
    if (talks) fiber_first(&f[i]);
    else { g->asked = 1; fiber_ready(g); }
  }
  t_clock = 0;
  t_sched = was;
  free(f);
  free(s);
  free(from);
  return most / 1000;
}
static void begins_none(void *p) { (void)p; }
int64_t pion_aio_test_program(int32_t kind, int32_t n, int32_t busy, int64_t us);
/* What becomes of a program on one core whose time goes by its turns, 5 us for each: `n` tasks of a `kind`, and `busy` others
 * that always can go on.
 * LEAVES: each has one turn more. How long the last one waits for it, us.
 * STARTS: one starts them all, each waits for `us` then and is over. How many stacks they need.
 * HELPED: each starts another one at every turn, and goes on once that is over. THINKS: each waits for `us` after every turn. Of
 * these: how many of a hundred turns, within a second, come so soon behind the one before that a task's things are still near. */
int64_t pion_aio_test_program(int32_t kind, int32_t n, int32_t busy, int64_t us) {
  enum { LEAVES, STARTS, HELPED, THINKS, AHEAD_OF = 64 };
  typedef struct { int64_t until, turn; int32_t begun; } state;
  int32_t all = (kind == HELPED ? 2 * n : n) + busy + 1, left = n, next = 0, made = 0, asked = TURN; /* the last one starts the others */
  sched *s = calloc(1, sizeof *s), *was = t_sched;
  fiber *f = calloc((size_t)all, sizeof *f), *first = NULL, *last = NULL; /* those that wait for a time, in its order */
  state *at = calloc((size_t)all, sizeof *at);
  int64_t turns = 0, near = 0, counted = 0, from = 1000000000;
  if (!s || !f || !at) abort();
  t_sched = s;
  s->now = t_clock = from;
  s->cur = &s->none;
  for (int32_t i = 0; i < all; i++) { f[i].on = s; f[i].at.sp = (void *)&f[i]; }
  for (int32_t i = all - 1 - busy; i < all - (kind != STARTS); i++) { f[i].asked = i < all - 1; fiber_ready(&f[i]); }
  for (int32_t i = 0; i < n && kind != STARTS; i++) fiber_ready(&f[i]);
  while (left && t_clock - from < (kind == HELPED || kind == THINKS ? 1000000000 : INT64_C(100000000000))) {
    if (++asked >= TURN || !s->nready) {
      asked = 0;
      if (!s->nready && first && at[first - f].until > t_clock) t_clock = at[first - f].until;
      s->now = t_clock;
      for (fiber *w = first; w && at[w - f].until <= t_clock; w = first) {
        first = w->posted;
        w->due = at[w - f].until;
        fiber_ready(w);
      }
    }
    fiber *g = s->cur = ready_take(s, s->nidle);
    int32_t i = (int32_t)(g - f), begins = g->run != NULL, waits = 0;
    t_clock += 5000;
    turns++;
    if (begins) {
      g->run = NULL;
      s->nahead--;
      if (s->nidle) s->nidle--;
      else made++;
    }
    if (kind == STARTS && i == all - 1) { /* it lets them go first, see `fiber_start` */
      for (; next < n; next++) {
        f[next].run = begins_none;
        fiber_ready(&f[next]);
        if (++s->nahead >= AHEAD_OF) { next++; break; }
      }
      if (next < n) fiber_ready(g);
    } else if (i >= all - 1 - busy) { g->asked = 1; fiber_ready(g); }
    else if (kind == LEAVES || (kind == STARTS && !begins)) left--, s->nidle++;
    else if (kind == HELPED && i >= n) {
      s->nidle++;
      fiber_ready(&f[i - n]);
    } else {
      if (at[i].turn) { counted++; near += turns - at[i].turn <= 4 * CREW + 2 * us / 5; }
      at[i].turn = turns;
      if (kind == HELPED) { f[n + i].run = begins_none; fiber_ready(&f[n + i]); s->nahead++; }
      else waits = 1;
    }
    if (waits) {
      at[i].until = t_clock + us * 1000;
      g->posted = NULL;
      if (first) last->posted = g;
      else first = g;
      last = g;
    }
  }
  int64_t took = (t_clock - from) / 1000;
  t_clock = 0;
  t_sched = was;
  free(f);
  free(s);
  free(at);
  return kind == LEAVES ? took : kind == STARTS ? made : 100 * near / counted;
}
/* All of the above over a random order, `steps` turns with up to `n` tasks and a crew of `crew`, when nobody should wait for
 * longer than `round`: 0, or the line where something did not hold. Every task goes on, waits (`amid` or not), comes back,
 * maybe for a time that was over long before, wakes others, ends; now and then all of them wait and come back at once, for the
 * same kind of thing, or two do nothing but wake each other. `most`: the longest wait, ns. */
int32_t pion_aio_test_order(uint64_t seed, int32_t n, int32_t crew, int64_t round, int32_t steps, int64_t *most);
#define HOLDS(what) do { if (!(what)) { bad = __LINE__; goto out; } } while (0)
int32_t pion_aio_test_order(uint64_t seed, int32_t n, int32_t crew, int64_t round, int32_t steps, int64_t *most) {
  enum { AWAY, WAITS, READY };
  typedef struct { int32_t is, seen; int64_t had; int32_t step, first; int64_t from, crews, alone, turns; } seat_of; /* `had`: a turn in that crew; behind it how all was when it could go on */
  sched *s = calloc(1, sizeof *s), *was = t_sched;
  fiber *f = calloc((size_t)n, sizeof *f);
  seat_of *at = calloc((size_t)n, sizeof *at);
  int64_t crews = 0, alone = 0, turns = 0; /* those that ended while others stood in line; the time while there was none, and the turns from the line then */
  int32_t bad = 0, nready = 0, asked = 0, row = 0;
  int32_t was_crew = atomic_load(&g_crew), was_crowd = atomic_load(&g_crowd);
  int64_t was_round = atomic_load(&g_round), was_stay = atomic_load(&g_stay);
  if (!s || !f || !at) abort();
  atomic_store(&g_crew, crew);
  atomic_store(&g_crowd, 2 * crew);
  atomic_store(&g_round, round);
  atomic_store(&g_stay, round / 2);
  t_clock = 1000000000;
  s->now = t_clock;
  s->cur = &s->none;
  t_sched = s;
#define NEXT(k) ((int32_t)(((seed = seed * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407)) >> 33) % (uint64_t)(k)))
#define NOW_READY(i) (at[i] = (seat_of){READY, at[i].seen, at[i].had, step, f[i].led, t_clock, crews, alone, turns}, nready++)
  for (int32_t i = 0; i < n; i++) { f[i].on = s; f[i].at.sp = (void *)&f[i]; }
  int32_t amid = 50, back = 50, turn = 2000, together = 0, late = 0, wakes = 0, room = 0;
  for (int32_t step = 1; step <= steps; step++) {
    if (NEXT(2000) == 0) { /* another kind of program */
      static const int32_t of[] = {0, 3, 50, 97, 100};
      amid = of[NEXT(5)];
      back = NEXT(4) ? 1 + NEXT(100) : 100;
      turn = 200 + NEXT(7800);
      together = NEXT(3) == 0;
      late = of[NEXT(5)];
      wakes = of[NEXT(5)];
      room = NEXT(2);
    }
    if (++asked >= TURN || !s->nready) { /* the ring is asked: who waits may go on, all at once or some; and new ones come */
      asked = 0;
      if (!s->nready) t_clock += NEXT(300000);
      s->now = t_clock;
      if (!together || !s->nready)
        for (int32_t k = 0, i = NEXT(n); k < n; k++, i = i + 1 < n ? i + 1 : 0)
          if (at[i].is != READY && ((together && at[i].is == WAITS) || NEXT(100) < (at[i].is == WAITS ? back : 5))) {
            f[i].run = at[i].is == AWAY ? begins_none : NULL;
            int64_t due = at[i].is == WAITS && NEXT(100) < late ? t_clock - NEXT(round / 6) : 0;
            f[i].due = due;
            fiber_ready(&f[i]);
            HOLDS(f[i].since == (due ? due : s->now) && !f[i].due); /* the next wait is another one */
            HOLDS(!f[i].run || !s->crewed || s->crew_last == &f[i]); /* a new one belongs to the crew that is there */
            NOW_READY(i);
          }
    }
    if (s->nready) {
      int64_t now = s->nth;
      int32_t crewed = s->crewed, lined = crewed && s->ready, stays = lined && !s->crew;
      fiber *g = ready_take(s, room);
      int32_t i = (int32_t)(g - f);
      HOLDS(i >= 0 && i < n && at[i].is == READY && !g->queued && !g->amid);
      HOLDS(!lined || !s->crewed || now != s->nth || !g->run || room || g->waited || g->brings || !s->ready); /* with no stack for it the first one in line goes first */
      g->run = NULL;
      HOLDS(!stays || now == s->nth); /* a crew that waits takes in the next ones, and goes on */
      crews += lined && now != s->nth;
      if (crewed && now != s->nth) for (int32_t k = 0; k < n; k++) HOLDS(!f[k].queued || !f[k].brings || f[k].crew != now); /* each that joined it had a turn */
      HOLDS((row = g->led ? row + 1 : 0) <= crew / 2);
      HOLDS(!at[i].first || alone != at[i].alone || step - at[i].step <= 5 * crew); /* one that was in front goes on soon, also when its crew ended */
      if (t_clock - at[i].from > *most) *most = t_clock - at[i].from;
      HOLDS(t_clock - at[i].from - (alone - at[i].alone) <= round + (5 * (int64_t)n + 4 * 3 * CREW) * 8000); /* one turn for each that joins a crew whose time is over */
      HOLDS(turns - at[i].turns <= 4 * crew);     /* with no crew it is among as many as make no crowd, */
      HOLDS(crews - at[i].crews <= n / crew + 3); /* else among one of the next ones, and has a turn in it, */
      HOLDS(!s->crewed || g->crew >= s->nth - 1 || at[i].had != s->nth); /* and with an older one's work only once */
      at[i].had = s->nth;
      nready--;
      int64_t took = turn / 2 + NEXT(turn / 2);
      t_clock += took;
      if (!s->crewed) { alone += took; turns += !g->led; }
      at[i].is = NEXT(100) ? WAITS : AWAY;
      s->cur = g;
      for (int32_t k = NEXT(100) >= wakes ? 0 : NEXT(20) ? 1 : NEXT(2 * crew), t = NEXT(2) && (i ^ 1) < n ? i ^ 1 : NEXT(n); k; k--, t = t + 1 < n ? t + 1 : 0)
        if (at[t].is == WAITS && t != i) { /* two that wake each other, or anybody */
          int64_t its = f[t].crew;
          int64_t until = s->crew_until + (g->brings && in_crew(s, g) && s->part > 0 ? s->part : 0);
          int32_t there = s->nready, over = s->now >= until || s->now >= s->latest;
          fiber_first(&f[t]);
          HOLDS(f[t].led || !there || s->nled == crew / 2 || (s->crewed && (over || g->crew < s->nth - 1)));
          HOLDS(!f[t].led || ((s->crewed ? s->crew : s->ready) == &f[t] && f[t].crew == (its > g->crew ? its : g->crew)));
          NOW_READY(t);
        }
      g->amid = at[i].is == WAITS && NEXT(100) < amid;
      for (int32_t k = NEXT(30) ? 0 : NEXT(65), t = NEXT(n); k; k--, t = t + 1 < n ? t + 1 : 0) /* it starts some, up to `AHEAD` */
        if (at[t].is == AWAY && t != i) {
          f[t].run = begins_none;
          fiber_ready(&f[t]);
          HOLDS(!s->crewed || s->crew_last == &f[t]);
          NOW_READY(t);
        }
      if (at[i].is == WAITS && !together && NEXT(4) == 0) { /* `fiber_turn`: it goes on by itself */
        fiber_ready(g);
        NOW_READY(i);
      }
    }
    HOLDS(s->nready == nready);
    if (n < 100 || step % 64 == 0) { /* each of them is in one line, once, and nobody else is */
      int32_t all = 0;
      for (int32_t k = 0; k < 2; k++) {
        fiber *last = NULL;
        for (fiber *x = k ? s->ready : s->crew; x; last = x, x = x->next) {
          HOLDS(x >= f && x < f + n && at[x - f].is == READY && x->queued && at[x - f].seen != step);
          at[x - f].seen = step;
          all++;
        }
        HOLDS(!last || last == (k ? s->ready_last : s->crew_last));
      }
      HOLDS(all == nready);
    }
  }
out:
  t_clock = 0;
  t_sched = was;
  atomic_store(&g_crew, was_crew);
  atomic_store(&g_crowd, was_crowd);
  atomic_store(&g_round, was_round);
  atomic_store(&g_stay, was_stay);
  free(f);
  free(s);
  free(at);
  return bad;
}
#undef NOW_READY
#undef NEXT
#undef HOLDS
#endif
