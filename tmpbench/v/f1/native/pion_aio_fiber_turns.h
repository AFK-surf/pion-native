/* Who goes on next. A part of `pion_aio_fiber.h`.
 *
 * While only a few tasks can go on they do so in the order in which they could. With `CROWD` of them, what a task needs (its
 * stack, its socket) is no longer in the processor's cache when its turn comes, and to fetch it again takes a third of the
 * time. So then a crew of `CREW` goes on again and again for a while, and only after that the next ones do. Until the time of
 * a task is over (`until`) it is hot: what it receives it takes at once if it is there (see `fiber_op`). When nobody of the
 * crew can go on, since all wait for their clients, the next ones join it, with a time of their own. So the crew becomes as
 * large as it takes to have work all the time, and with clients that take their time nobody loses.
 *
 * With a crew there are four lines, in each of which nobody goes past anybody else:
 * `ready`, the long one. Here stands whoever has something new to do (`asked`), a question of a client above all. Only from
 *   here others join the crew.
 * `crew`: those of the crew that can go on.
 * `back`, the short one: who comes back to what it has begun, from a sleep, a file, a message. In the long line an answer that
 *   takes three waits would take three rounds. But so it may go on `AGAIN` times only and then stands in the long line
 *   once, with a new question already when half of that is used up: those that never have anything new would else have half of
 *   the time for themselves. This line and the others go on by turns, `TURN` at a time, so that the answers sent and the
 *   questions received stay together: a client that is told of each answer alone wakes up for each, and that is our time.
 * `door`: whoever comes to a listener waits where nobody sees it, behind all who came before, and one task takes them all. As
 *   one of many in line it would have a turn in each round, and the thousandth client wait for minutes. So after each `CREW`
 *   turns of everybody else one of these has a turn, in which it takes `DOOR` clients (`door_open`). That is so many for all of
 *   them together, however many listeners there are. Who came in is answered as soon: what a task waits for first counts as
 *   something that it has begun (`fiber_asked`).
 *
 * The time of a crew is `STAY` for each one that can go on, `STAY_LEAST` to `STAY_MOST`: the more there are, the farther away
 * lies what the next ones need (with 500 connections it takes 0.02 ms until that is there, with 5000 it takes 0.4 ms), and the
 * fewer there are, the sooner everybody's turn may come. When there are too many for that, it is worked out from one thing,
 * that nobody waits for longer than `ROUND`: what somebody in the long line has left of it is shared out evenly among the crews
 * up to its own (`crew_join`). Each of a crew has one turn at least, or most of the work would be to change crews.
 *
 * Whom the running task wakes with a message goes in front of all the others (`fiber_first`), with a crew only for a hot one:
 * it does the work of that crew too, in what is left of its time. Once that is over nobody goes in front any more: those that
 * do nothing but wake each other would else make every crew as long as they like, and be in all of them (`test_fiber_talk`).
 *
 * The time is as old as the last question to the ring, some 32 turns, and older with so few tasks that nobody reads the clock
 * for them (`ring_ask`): then the first crews of a crowd are short. Who waited for a time has waited since that was over
 * (`due`), however late the thread saw it. It may then stand behind others who came later: its whole wait is longer than
 * `ROUND` by as much as it was seen late at most, everybody else's is not. A task that computes for a second makes everybody
 * late: then the crews are as short as they can be, longest waiter first, until the line has passed once. */
#define CREW 64
#define CROWD 130
#define DOOR 4 /* of twice as many the others notice more than who comes does */
#ifndef AGAIN
#define AGAIN 16
#endif
#define STAY 2000 /* ns; with half of it 2000 connections get a twentieth less done */
#define STAY_LEAST 1000000
#define STAY_MOST 4000000 /* some six answers for each of the crew: more of them make hardly any difference */
#define ROUND 240000000 /* ns: with the last turns of a crew, 300 ms */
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
static _Atomic int32_t g_crew = CREW, g_crowd = CROWD;
static _Atomic int64_t g_round = ROUND, g_stay; /* `g_stay`: so long whoever is there, unless 0 */
static _Atomic int64_t g_crews, g_turns, g_overdue;
void pion_aio_test_turns(int32_t crowd, int64_t round);
void pion_aio_test_turns(int32_t crowd, int64_t round) {
  atomic_store(&g_crowd, crowd ? crowd : CROWD);
  atomic_store(&g_round, round ? round : ROUND);
  atomic_store(&g_stay, round); /* one bound at a time */
}
int64_t pion_aio_test_stay(void), pion_aio_test_overdue(void);
/* How many turns a crew had, on average, since it was asked last. */
int64_t pion_aio_test_stay(void) {
  int64_t n = atomic_exchange(&g_crews, 0), t = atomic_exchange(&g_turns, 0);
  return n ? t / n : 0;
}
/* The longest that one whose time was over had waited before its thread saw that, in ns, since it was asked last. */
int64_t pion_aio_test_overdue(void) { return atomic_exchange(&g_overdue, 0); }
#undef CREW
#undef CROWD
#undef ROUND
#define CREW atomic_load_explicit(&g_crew, memory_order_relaxed)
#define CROWD atomic_load_explicit(&g_crowd, memory_order_relaxed)
#define ROUND atomic_load_explicit(&g_round, memory_order_relaxed)
#define COUNTS(what) atomic_fetch_add_explicit(&g_##what, 1, memory_order_relaxed)
#else
#define turns_now now_ns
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
static void line_join(line *l, line *front) { /* all of `front` go in front */
  if (!front->n) return;
  front->last->next = l->first;
  if (!l->first) l->last = front->last;
  l->first = front->first;
  l->n += front->n;
  *front = (line){0};
}
static int is_hot(const sched *s, const fiber *f) { return s->crewed && s->now < f->until; }

/* The last one in the long line may have come just now, and tells nothing of a thousand before it that came long ago. So every
 * so often it is noted how many stand there, and since when the last of them does. */
static void marks_none(sched *s) {
  s->gone = s->mark = 0;
  memset(s->marks, 0, sizeof s->marks);
}
static void marks_add(sched *s, int64_t able, int64_t at) {
  if (able - s->marks[s->mark].able < ROUND / MARKS) return;
  s->mark = (s->mark + 1) % MARKS;
  s->marks[s->mark].able = able;
  s->marks[s->mark].at = at;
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
  int32_t n = s->ready.n;
  int64_t last = s->ready.last->able, each = (last + ROUND - s->now) / n; /* so much time there is for each of them */
  marks_add(s, last, s->gone + n);
  for (int i = 0; i < MARKS; i++) {
    int64_t before = s->marks[i].at - s->gone, left = s->marks[i].able + ROUND - s->now;
    if (before > CREW && left / before < each) each = left / before;
  }
  int64_t stay = stay_of(n);
  if (each * CREW < stay) stay = each * CREW;
  const fiber *behind = s->ready.first;
  for (int32_t i = 0; i < CREW && behind; i++) behind = behind->next;
  if (behind && behind->able + ROUND - s->now < stay) stay = behind->able + ROUND - s->now;
  s->until = s->now + (stay > 0 ? stay : 0);
  while (s->ready.first != behind) {
    fiber *f = line_take(&s->ready);
    s->gone++;
    f->until = s->until;
    f->more = AGAIN;
    line_add(&s->crew, f);
  }
  COUNTS(crews);
}
/* Nobody of the crew can go on, or its time is long over, since there are always new ones that go on with it: the next ones
 * join it. 0: so few can go on that all stand in one line again. */
static int crew_next(sched *s) {
  s->now = turns_now();
  int many = s->nready >= CROWD;
  if (s->ready.n && (many || (s->crewed && s->now < s->until))) {
    if (!s->crewed) marks_none(s);
    s->crewed = 1;
    crew_join(s);
  } else if (!many) {
    line_join(&s->ready, &s->door);
    line_join(&s->ready, &s->back);
    line_join(&s->ready, &s->crew);
    s->crewed = s->backs = s->beside = 0;
  }
  return s->crewed;
}

/* Whether one that the running task wakes goes in front of all others (`fiber_first`). Those that wake each other would keep the
 * others out like that, so at most `IN_A_ROW` do for each turn that somebody has from a line: of `n` that can go on each has its
 * own within `n * (IN_A_ROW + 1)` switches. And with a crew only while its time lasts. */
#define IN_A_ROW (CREW / 2)
static int goes_first(sched *s) {
  fiber *me = s->cur;
  if (s->crewed && !is_hot(s, me)) return 0;
  if (!me->led) { /* it had its turn from a line, and that counts once, however many it wakes */
    me->led = 1;
    s->nled = 0;
  }
  if (!s->nready || s->nled >= IN_A_ROW) return 0;
  s->nled++;
  return 1;
}
/* With a crew, or in front of the others: `f` has its place. */
static __attribute__((noinline)) void crew_ready(sched *s, fiber *f) {
  if (f->led) {
    if (s->cur->until > f->until) f->until = s->cur->until; /* it does the work of that crew */
    line_front(s->crewed ? &s->crew : &s->ready, f);
    return;
  }
  if (f->run) f->until = s->until; /* a new one goes on with the crew that is there */
  line *l = &s->ready;
  if (f->door && s->door.n < CREW) l = &s->door; /* more of them wait as everybody does */
  else if (is_hot(s, f) && f->more >= (f->asked ? AGAIN / 2 : 1)) l = &s->crew;
  else if (!f->asked && f->more > 0) l = &s->back;
  if (!f->asked && (l == &s->crew || l == &s->back)) f->more--;
  line_add(l, f);
}
static void fiber_ready(fiber *f) {
  sched *s = f->on;
  if (f->queued) return;
  f->queued = 1;
  s->nready++;
  f->able = f->due ? f->due : s->now;
  f->due = 0;
#ifdef PION_AIO_TESTING
  if (s->now - f->able > atomic_load_explicit(&g_overdue, memory_order_relaxed)) atomic_store(&g_overdue, s->now - f->able);
#endif
  if (f->run) { /* it has not begun */
    f->asked = 0;
    f->more = AGAIN;
  }
  f->led = f->led == FIRST;
  if (s->crewed || f->led) crew_ready(s, f);
  else line_add(&s->ready, f);
}
/* So many that a crowd may stand in line: then the ring is asked for all of them, since whoever is still there has no place
 * in the line, and its time does not count. */
static int has_many(const sched *s) { return atomic_load_explicit(&s->busy, memory_order_relaxed) >= CROWD; }

/* Whether the next turn is the short line's: `TURN` for it and `TURN` for the others, as long as there are both. It comes before
 * others join the crew: those that just left it go on with their own. */
static int back_next(sched *s) {
  if (!s->back.n) s->backs = 0;
  else if (s->backs <= 0 && (s->beside >= TURN || (!s->crew.n && (s->beside || !s->ready.n)))) {
    s->backs = TURN;
    s->beside = 0;
  }
  if (s->backs > 0) { s->backs--; return 1; }
  s->beside++;
  return 0;
}
static __attribute__((noinline)) fiber *crew_take(sched *s) {
  line *from;
  if (s->door.n && (++s->outside >= CREW || s->door.n == s->nready)) {
    s->outside = 0;
    from = &s->door;
  } else if (back_next(s)) from = &s->back;
  else from = (s->crew.n && s->now - s->until <= STAY_LEAST) || crew_next(s) ? &s->crew : &s->ready;
  fiber *f = line_take(from);
  if (from == &s->door || from == &s->back) {
    f->until = s->until; /* what it needs is here now, so it may go on for a while */
    f->led = 1;          /* and begins no new count: some may be in front of the crew already */
  }
  if (s->crewed) COUNTS(turns);
  const fiber *n = f->next;
  if (s->crewed && n) { /* what the next one needs first comes from memory meanwhile, and where the one behind it lies */
    if (!n->run) { /* it has begun, so it has a stack */
      const char *stack = n->at.sp;
      for (int i = 0; i < 4; i++) __builtin_prefetch(stack + 64 * i);
    }
    __builtin_prefetch(n);
    if (n->next) __builtin_prefetch(n->next);
  }
  return f;
}
/* There is one. */
static fiber *ready_take(sched *s) {
#ifdef PION_AIO_TESTING
  t_clock += t_tick;
#endif
  fiber *f = s->crewed || s->nready >= CROWD ? crew_take(s) : line_take(&s->ready);
  if (!s->crewed) f->more = AGAIN; /* it has stood in line with all others */
  f->queued = f->asked = 0;
  s->nready--;
  return f;
}
#ifdef PION_AIO_TESTING
/* What follows has a scheduler of its own, with no stacks and no ring, whose clock says what the test wants. */
typedef struct { sched *s, *was; fiber *f; } model;
static model model_new(int32_t n) {
  model m = {.s = calloc(1, sizeof(sched)), .was = t_sched, .f = calloc((size_t)n, sizeof(fiber))};
  if (!m.s || !m.f) abort();
  m.s->now = t_clock = 1000000000;
  m.s->cur = &m.s->none;
  for (int32_t i = 0; i < n; i++) {
    m.f[i].on = m.s;
    m.f[i].at.sp = (void *)&m.f[i];
    m.f[i].more = AGAIN;
  }
  t_sched = m.s;
  return m;
}
static void model_over(model m) {
  t_clock = 0;
  t_sched = m.was;
  free(m.s);
  free(m.f);
}
int64_t pion_aio_test_crew(int32_t n, int32_t early, int64_t us);
/* Of `n` in line the first `early` have waited for `us` when the others come: how long the next crew goes on then, in us. */
int64_t pion_aio_test_crew(int32_t n, int32_t early, int64_t us) {
  model m = model_new(n);
  sched *s = m.s;
  for (int32_t i = 0; i < n; i++) m.f[i].asked = 1;
  for (int32_t i = 0; i < early; i++) fiber_ready(&m.f[i]);
  if (early > CREW) { /* the first of them have joined, and wait for somebody */
    ready_take(s);
    s->nready -= s->crew.n;
    s->crew = (line){0};
  }
  t_clock += us * 1000;
  s->now = t_clock;
  for (int32_t i = early; i < n; i++) fiber_ready(&m.f[i]);
  ready_take(s);
  int64_t r = (s->until - s->now) / 1000;
  model_over(m);
  return r;
}
static void fiber_first(fiber *f);
int64_t pion_aio_test_talk(int32_t n, int32_t each, int64_t us, int64_t *told);
/* Of each `each` of `n` tasks two do nothing but wake each other, `us` for each time, while the others always can go on, for
 * 5 us each: the longest that anybody waits within a second, in us, and how often one of the talking ones was `told`. */
int64_t pion_aio_test_talk(int32_t n, int32_t each, int64_t us, int64_t *told) {
  model m = model_new(n);
  sched *s = m.s;
  int64_t *from = calloc((size_t)n, sizeof *from), most = 0;
  if (!from) abort();
  for (int32_t i = 0; i < n; i++) {
    from[i] = t_clock;
    m.f[i].asked = i % each > 1;
    if (i % each) fiber_ready(&m.f[i]);
  }
  for (int32_t asked = 1; t_clock < 2000000000; asked = asked < TURN ? asked + 1 : 1) {
    if (asked == TURN) s->now = t_clock;
    fiber *g = s->cur = ready_take(s);
    int32_t i = (int32_t)(g - m.f), talks = i % each < 2;
    if (t_clock - from[i] > most) most = t_clock - from[i];
    t_clock += talks ? us * 1000 : 5000;
    *told += talks;
    if (talks) i ^= 1; /* it waits for the same then */
    from[i] = t_clock;
    if (talks) fiber_first(&m.f[i]);
    else { g->asked = 1; fiber_ready(g); }
  }
  free(from);
  model_over(m);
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
  model m = model_new(all);
  sched *s = m.s;
  fiber *f = m.f, *first = NULL, *last = NULL; /* those that wait for a time, in its order */
  state *at = calloc((size_t)all, sizeof *at);
  int64_t turns = 0, near = 0, counted = 0, from = t_clock;
  if (!at) abort();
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
    fiber *g = s->cur = ready_take(s);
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
  free(at);
  model_over(m);
  return kind == LEAVES ? took : kind == STARTS ? made : 100 * near / counted;
}
/* All of the above over a random order, `steps` turns with up to `n` tasks and a crew of `crew`, when nobody should stand in the
 * long line for longer than `round`: 0, or the line where something did not hold. Every task goes on, waits for something new or
 * not, comes back, maybe for a time that was over long before, wakes others, takes clients, starts some, ends; now and then all
 * of them wait and come back at once, for the same kind of thing. `most`: the longest that one stood in the long line, ns. */
int32_t pion_aio_test_order(uint64_t seed, int32_t n, int32_t crew, int64_t round, int32_t steps, int64_t *most);
#define HOLDS(what) do { if (!(what)) { bad = __LINE__; goto out; } } while (0)
int32_t pion_aio_test_order(uint64_t seed, int32_t n, int32_t crew, int64_t round, int32_t steps, int64_t *most) {
  enum { GONE, WAITS, READY, NOBODY = -1 };
  enum { TURN_MOST = 8000 }; /* ns */
  typedef struct {
    int32_t is, seen, own;  /* `own`: so many turns for something that is not new since it left the long line */
    int32_t step, before;   /* its place: the turn when it came, and how many went before it in a short line */
    int64_t from, ticket;   /* since when it can go on; its number in the long line, 0: it is in another one, or -1: it got in at the front */
  } place_of;
  model m = model_new(n);
  sched *s = m.s;
  fiber *f = m.f;
  place_of *at = calloc((size_t)n, sizeof *at);
  int64_t given = 0, called = 0, joined = t_clock, alone = 0; /* the numbers in the long line; when the last crew began */
  int32_t bad = 0, nready = 0, asked = 0, row = 0;
  int32_t was_crew = atomic_load(&g_crew), was_crowd = atomic_load(&g_crowd);
  int64_t was_round = atomic_load(&g_round), was_stay = atomic_load(&g_stay);
  if (!at) abort();
  atomic_store(&g_crew, crew);
  atomic_store(&g_crowd, 2 * crew);
  atomic_store(&g_round, round);
  atomic_store(&g_stay, round / 2);
#define NEXT(k) ((int32_t)(((seed = seed * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407)) >> 33) % (uint64_t)(k)))
  /* Where `i` stands now that it can go on, after `fiber_ready`. */
#define NOW_READY(i) do { \
    place_of *p = &at[i]; \
    const fiber *g = &f[i]; \
    HOLDS(g->queued && !g->due); \
    p->is = READY; \
    p->step = step; \
    p->from = g->able; \
    p->ticket = 0; \
    nready++; \
    if (g->run) p->own = 0; \
    if (!s->crewed) { \
      HOLDS(g->led ? s->ready.first == g : s->ready.last == g); \
      p->ticket = g->led ? -1 : ++given; \
    } \
    else if (g->led) HOLDS(s->crew.first == g && is_hot(s, s->cur)); \
    else if (s->door.last == g && s->door.n) { HOLDS(g->door); p->before = s->door.n - 1; } \
    else if (s->back.last == g && s->back.n) { HOLDS(!g->asked && ++p->own <= AGAIN); p->before = s->back.n - 1; } \
    else if (s->crew.last == g && s->crew.n) HOLDS(is_hot(s, g) && (g->asked || ++p->own <= AGAIN)); \
    else { \
      HOLDS(s->ready.last == g && s->ready.n && (g->asked || p->own >= AGAIN || !p->own)); \
      p->ticket = ++given; \
    } \
  } while (0)
  int32_t news = 50, back = 50, turn = 2000, together = 0, late = 0, wakes = 0, doors = 0;
  for (int32_t step = 1; step <= steps; step++) {
    if (NEXT(2000) == 0) { /* another kind of program */
      static const int32_t of[] = {0, 3, 50, 97, 100};
      news = of[NEXT(5)];
      back = NEXT(4) ? 1 + NEXT(100) : 100;
      turn = 200 + NEXT(TURN_MOST - 200);
      together = NEXT(3) == 0;
      late = of[NEXT(5)];
      wakes = of[NEXT(5)];
      doors = NEXT(3) ? NEXT(4) : NEXT(n);
      for (int32_t i = 0; i < n; i++) f[i].door = i < doors;
    }
    if (++asked >= TURN || !s->nready) { /* the ring is asked: who waits may go on, all at once or some; and new ones come */
      asked = 0;
      if (!s->nready) t_clock += NEXT(300000);
      s->now = t_clock;
      if (!together || !s->nready)
        for (int32_t k = 0, i = NEXT(n); k < n; k++, i = i + 1 < n ? i + 1 : 0)
          if (at[i].is != READY && ((together && at[i].is == WAITS) || NEXT(100) < (at[i].is == WAITS ? back : 5))) {
            f[i].run = at[i].is == GONE ? begins_none : NULL;
            int64_t due = at[i].is == WAITS && NEXT(100) < late ? t_clock - NEXT(round / 6) : 0;
            f[i].due = due;
            fiber_ready(&f[i]);
            HOLDS(f[i].able == (due ? due : s->now)); /* the next wait is another one */
            NOW_READY(i);
          }
    }
    if (s->nready) {
      int64_t gone = s->gone;
      int32_t crewed = s->crewed;
      fiber *g = ready_take(s);
      int32_t i = (int32_t)(g - f);
      place_of *p = &at[i];
      HOLDS(i >= 0 && i < n && p->is == READY && !g->queued && !g->asked);
      p->is = WAITS;
      nready--;
      HOLDS(s->nready == nready);
      if (!crewed && s->crewed) gone = 0;
      if (s->crewed && s->gone != gone) { /* others joined: the first ones of the long line, in their order */
        int32_t k = 0;
        for (fiber *x = g; x; x = k++ ? x->next : s->crew.first)
          if (at[x - f].ticket) {
            HOLDS((at[x - f].ticket < 0 || at[x - f].ticket > called) && x->until == s->until && x->more == AGAIN);
            if (at[x - f].ticket > 0) called = at[x - f].ticket;
            at[x - f].ticket = 0;
            at[x - f].own = 0;
            gone++;
          }
        HOLDS(gone == s->gone);
        joined = t_clock;
      } else if (!s->crewed && p->ticket > 0) {
        HOLDS(p->ticket > called);
        called = p->ticket;
      }
      if (crewed && !s->crewed) /* the others stand in front of the long line now */
        for (const fiber *x = s->ready.first; x; x = x->next) if (!at[x - f].ticket) at[x - f].ticket = -1;
      if (!s->crewed) p->own = 0;
      if (!s->crewed || !s->ready.n) joined = t_clock;
      HOLDS(t_clock - joined <= round / 2 + STAY_LEAST + 6 * (CREW + TURN) * TURN_MOST); /* no crew keeps the others out */
      HOLDS((row = g->led && s->crewed + crewed == 0 ? row + 1 : 0) <= crew / 2);
      if (t_clock - p->from > *most) *most = t_clock - p->from;
      HOLDS(t_clock - p->from - alone <= round + round / 6 + (5 * (int64_t)n + 12 * (CREW + TURN)) * TURN_MOST);
      g->run = NULL;
      int64_t took = turn / 2 + NEXT(turn / 2);
      t_clock += took;
      p->is = NEXT(100) ? WAITS : GONE;
      s->cur = g;
      for (int32_t k = NEXT(100) >= wakes ? 0 : NEXT(20) ? 1 : NEXT(2 * crew), t = NEXT(2) && (i ^ 1) < n ? i ^ 1 : NEXT(n); k; k--, t = t + 1 < n ? t + 1 : 0)
        if (at[t].is == WAITS && t != i) { /* two that wake each other, or anybody */
          int32_t there = s->nready, may = !s->crewed || is_hot(s, g);
          fiber_first(&f[t]);
          HOLDS(f[t].led ? may : !there || s->nled == crew / 2 || !may);
          NOW_READY(t);
        }
      g->asked = p->is == WAITS && NEXT(100) < news;
      for (int32_t k = NEXT(30) ? 0 : NEXT(65), t = NEXT(n); k; k--, t = t + 1 < n ? t + 1 : 0) /* it starts some, up to `AHEAD` */
        if (at[t].is == GONE && t != i) {
          f[t].run = begins_none;
          fiber_ready(&f[t]);
          NOW_READY(t);
        }
      if (p->is == WAITS && !together && NEXT(4) == 0) { /* `fiber_turn`: it goes on by itself */
        fiber_ready(g);
        NOW_READY(i);
      }
    }
    if (n < 100 || step % 64 == 0) { /* each of them is in one line, once, and nobody else is; with no crew all are in one */
      const line *of[] = {&s->ready, &s->crew, &s->back, &s->door};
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
      HOLDS(all == nready);
    }
  }
out:
  atomic_store(&g_crew, was_crew);
  atomic_store(&g_crowd, was_crowd);
  atomic_store(&g_round, was_round);
  atomic_store(&g_stay, was_stay);
  free(at);
  model_over(m);
  return bad;
}
#undef NOW_READY
#undef NEXT
#undef HOLDS
#endif
