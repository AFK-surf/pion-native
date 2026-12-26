/* Who goes on next where many tasks can. A part of `pion_aio_fiber.h`.
 *
 * While only a few tasks can go on they do so in the order in which they could. With `CROWD` of them, what a task needs (its
 * stack, its socket) is no longer in the processor's cache when its turn comes, and to fetch it again takes a third of the
 * time. So then a crew of `CREW` goes on again and again for a while, and only after that the next ones do. Until the time of
 * a task is over (`until`) it is hot: what it receives it takes at once if it is there (see `fiber_op`). When nobody of the
 * crew can go on, since all wait for their clients, the next ones join it, with a time of their own. So the crew becomes as
 * large as it takes to have work all the time, and with clients that take their time nobody loses.
 *
 * Crews begin when the kernel tells of something and that makes so many (`crews_fed`). They are over when fewer than `STILL` can
 * go on, or when it has told of nothing for a `ROUND`. Tasks that only wake each other or compute never have them: they need
 * little from memory, and to write down whose turn it is takes as long as a tenth of a message. Without crews nothing of this is
 * written.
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
 * The time is as old as the last question to the ring, some 32 turns. Whoever stood in line when the crews began has waited
 * since then (`since_of`): it is not known what was before, a round without crews at most. Who waited for a time has waited
 * since that was over (`over_at`), however late the thread saw it. It may then stand behind others who came later: its whole
 * wait is longer than `ROUND` by as much as it was seen late at most, everybody else's is not. A task that computes for a second
 * makes everybody late: then the crews are as short as they can be, longest waiter first, until the line has passed once. */
#define CREW 64
#define CROWD 112 /* of those that have begun: the others need nothing yet, and whoever starts tasks has 64 of them (`AHEAD`). 100
                   * connections have no crews: to change them would cost more there than the cache gives */
#define STILL (CROWD * 6 / 7) /* 96: with `CROWD` for both, 128 connections would begin and end them again and again, and get 1 to
                                * 9% more answers instead of 5 to 13% */
#define DOOR 8 /* so of a flood about as many come in as without crews, while those that are in still get more done */
#define AGAIN 16
#define EARLY (CREW + TURN) /* turns: until the ring is asked, and with a crew in front */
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
/* How many turns a crew had, on average, since it was asked last; 0: there was none. */
int64_t pion_aio_test_stay(void) {
  int64_t n = atomic_exchange(&g_crews, 0), t = atomic_exchange(&g_turns, 0);
  return n ? t / n : t;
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
static void line_join(line *l, line *behind) {
  if (behind->n) {
    if (l->n) l->last->next = behind->first;
    else l->first = behind->first;
    l->last = behind->last;
    l->n += behind->n;
  }
  *behind = (line){0};
}
/* `n` are so many that crews begin, or go on. */
static int is_many(const sched *s, int32_t n) { return n >= (s->crewed ? STILL : CROWD) && !s->seats; }
static int is_crowd(const sched *s) { return is_many(s, s->nready - s->nahead); }
/* So many that it may come to that: then the ring is asked for all that can go on, since whoever is still there has no place in
 * the line, and its time does not count. */
static int has_many(const sched *s) { return is_many(s, atomic_load_explicit(&s->busy, memory_order_relaxed)); }
static int is_hot(const sched *s, const fiber *f) { return s->crewed && s->now < f->until; }
static int64_t since_of(const sched *s, const fiber *f) { return f->able > s->began ? f->able : s->began; }

/* The last one in the long line may have come just now, and tells nothing of a thousand before it that came long ago. So every
 * so often it is noted how many stand there, and since when the last of them does. Those that come soon after count as if they
 * had come with it: so nobody is left out, and nobody waits longer for it. */
static void marks_none(sched *s) {
  s->gone = s->mark = 0;
  memset(s->marks, 0, sizeof s->marks);
}
static void marks_add(sched *s, int64_t able, int64_t at) {
  if (able - s->marks[s->mark].able >= ROUND / MARKS) {
    s->mark = (s->mark + 1) % MARKS;
    s->marks[s->mark].able = able;
  }
  s->marks[s->mark].at = at;
}
/* The kernel was asked and has told of something, or not (`fed`): with a crowd there are crews from now on, or soon none. */
static void crews_fed(sched *s, int fed) {
  if (!s->crewed) {
    if (!fed || !is_crowd(s)) return;
    s->crewed = 1;
    s->news = (line){s->ready, s->ready_last, s->nready};
    s->ready = NULL;
    s->began = s->now = turns_now();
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
    s->gone++;
    f->able = s->now; /* so these two count when it comes back, see `crew_ready` */
    f->until = s->until;
    f->more = AGAIN;
    line_add(&s->crew, f);
  }
  COUNTS(crews);
}
/* Nobody of the crew can go on: the next ones join it. 0: so few can go on, or the kernel tells of so little, that all stand in
 * one line again. */
static int crew_next(sched *s) {
  s->now = turns_now();
  if (!s->unfed && (is_crowd(s) || s->now < s->until)) crew_join(s);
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
  f->able = since_of(s, f);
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
  } else if (f->asked) {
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
  const fiber *n = f->next;
  if (n) { /* what the next one needs first comes from memory meanwhile, and where the one behind it lies */
    if (!n->run) { /* it has begun, so it has a stack */
      const char *stack = n->at.sp;
      for (int i = 0; i < 4; i++) __builtin_prefetch(stack + 64 * i);
    }
    __builtin_prefetch(n);
    if (n->next) __builtin_prefetch(n->next);
  }
  f->next = NULL;
}
/* Who goes on next. There is one. */
static fiber *ready_take(sched *s) {
#ifdef PION_AIO_TESTING
  t_clock += t_tick;
#endif
  fiber *f = s->ready;
  s->ready = f->next;
  f->asked = f->early = f->queued = 0;
  s->nready--;
  if (!f->led && !s->crewed) s->nled = 0; /* a turn from the line, and that counts once, however many this one wakes. With crews see `crew_first` */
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
  return ready_take(m.s);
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
  model m = model_new(n);
  sched *s = m.s;
  for (int32_t i = 0; i < n; i++) m.f[i].asked = 1;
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
/* `n` can go on at once, each has one turn and then waits, and the time of every crew is over with it: how many turns until they
 * stand in one line again. */
int32_t pion_aio_test_many(int32_t n) {
  model m = model_new(n);
  for (int32_t i = 0; i < n; i++) m.f[i].asked = 1;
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
    from[i] = t_clock;
    m.f[i].asked = i % each > 1;
    if (i % each || !talk) fiber_ready(&m.f[i]);
  }
  for (int32_t asked = TURN; t_clock < 2000000000; asked = asked < TURN ? asked + 1 : 1) {
    if (asked == TURN) model_told(m, 0, 0);
    fiber *g = s->cur = model_next(m);
    s->switches++;
    int32_t i = (int32_t)(g - m.f), news = i % each > 1;
    if (t_clock - from[i] > most) most = t_clock - from[i];
    t_clock += news ? 5000 : us * 1000;
    turns[news]++;
    if (!news && talk) i ^= 1; /* it waits for the same then */
    from[i] = t_clock;
    if (!news && talk) fiber_first(s, &m.f[i]);
    else { g->asked = news; fiber_ready(g); }
  }
  free(from);
  model_over(m);
  return most / 1000;
}
/* All of the above over a random order, `steps` turns with up to `n` tasks and a crew of `crew`, when nobody should stand in the
 * long line for longer than `round`: 0, or the line where something did not hold. Every task goes on, waits for something new or
 * not, comes back, maybe for a time that was over long before, wakes others, takes clients, starts some, ends; now and then all
 * of them wait and come back at once, for the same kind of thing, or the kernel has told of none of it, so that there are no
 * crews. `most`: the longest that one stood in the long line, ns. */
int32_t pion_aio_test_order(uint64_t seed, int32_t n, int32_t crew, int64_t round, int32_t steps, int64_t *most);
static void begins_none(void *p) { (void)p; }
#define HOLDS(what) do { if (!(what)) { bad = __LINE__; goto out; } } while (0)
int32_t pion_aio_test_order(uint64_t seed, int32_t n, int32_t crew, int64_t round, int32_t steps, int64_t *most) {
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
  } place_of;
  model m = model_new(n);
  sched *s = m.s;
  fiber *f = m.f;
  place_of *at = calloc((size_t)n, sizeof *at);
  line ready = {0}; /* the long one */
  int64_t given = 0, called = 0, joined = t_clock, fed = 0; /* the numbers in there; when the last crew began; when the kernel told of something */
  int32_t bad = 0, nready = 0, asked = 0, row = 0, ahead = 0, unfed = 0, turns = 0;
  int32_t was_crew = atomic_load(&g_crew), was_crowd = atomic_load(&g_crowd);
  int64_t was_round = atomic_load(&g_round), was_stay = atomic_load(&g_stay);
  if (!at) abort();
  atomic_store(&g_crew, crew);
  atomic_store(&g_crowd, 2 * crew);
  atomic_store(&g_round, round);
  atomic_store(&g_stay, round / 2);
#define NEXT(k) ((int32_t)(((seed = seed * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407)) >> 33) % (uint64_t)(k)))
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
    else if (g->asked) l = is_hot(s, g) && p->own <= AGAIN / 2 ? &s->crew : &ready; \
    else if (p->own < AGAIN) { \
      p->own++; \
      p->early = s->switches - p->turn + s->crew.n - (s->crew.n && s->crew.last == g) < EARLY; \
      l = p->early ? &s->crew : &s->back; \
    } \
    HOLDS(l->n && (g->led ? l->first : l->last) == g && (!g->led || !s->crewed || is_hot(s, s->cur))); \
    p->is = READY; \
    p->in = g->led ? NULL : l; \
    p->before = l->n - 1; \
    p->since = turns; \
    p->from = s->crewed ? g->able : s->now; \
    p->ticket = l != &ready ? 0 : g->led ? -1 : ++given; \
    if (ready.n == 1) joined = t_clock; \
    nready++; \
  } while (0)
  int32_t news = 50, back = 50, turn = 2000, together = 0, late = 0, wakes = 0, doors = 0, tells = 1;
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
      HOLDS(s->crewed == (crewed || (many && tells)));
      if (!crewed && s->crewed) { /* all stand in the long line, since now at the latest, and nothing counts that was before */
        HOLDS(s->news.n == nready && !s->ready && s->began == t_clock);
        joined = t_clock;
        for (int32_t i = 0; i < n; i++) {
          at[i].from = t_clock;
          at[i].turn = at[i].until = at[i].own = 0;
        }
      }
    }
    if (s->nready) {
      int64_t gone = s->gone;
      int32_t crewed = s->crewed, many = is_crowd(s);
      fiber *g = model_next(m);
      int32_t i = (int32_t)(g - f);
      place_of *p = &at[i];
      HOLDS(i >= 0 && i < n && p->is == READY && !g->queued && !g->asked);
      s->nahead -= g->run != NULL;
      p->is = WAITS;
      nready--;
      HOLDS(s->nready == nready && (crewed || !s->crewed));
      HOLDS((unfed = s->crewed && t_clock - fed > round + round / 2 ? unfed + 1 : 0) <= (AGAIN + 2) * n + 6 * (CREW + TURN)); /* over when nothing came */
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
        for (const fiber *x = s->ready; x; x = x->next)
          if (!at[x - f].ticket) { at[x - f].ticket = -1; at[x - f].in = &ready; }
      if (!s->crewed) p->own = 0;
      p->turn = p->early ? 0 : s->switches;
      p->until = g->until;
      HOLDS(s->crewed == crewed || !many || t_clock - fed >= round); /* they are not over before */
      turns++;
      /* The door has one turn after each crew of others, and the short line every other `TURN`, but for those that are `early`,
       * one for each other turn at most. */
      if (p->in == &s->doors) HOLDS(turns - p->since <= (p->before + 1) * (crew + 1));
      if (p->in == &s->back) HOLDS(turns - p->since <= (p->before / TURN + 2) * 4 * TURN * (crew + 1) / crew);
      if (!s->crewed || !s->news.n) joined = t_clock;
      /* No crew keeps the others out: once its time is over each that is there has a turn, and the short line as many. */
      HOLDS(t_clock - joined <= round / 2 + (2 * (int64_t)n + 6 * (CREW + TURN)) * TURN_MOST);
      HOLDS((row = g->led && s->crewed + crewed == 0 ? row + 1 : 0) <= 2 * TURN); /* those that stood in front when the crews were over may still do so */
      HOLDS((ahead = p->ahead ? ahead + 1 : g->led ? ahead : 0) <= crew / 2);
      if (t_clock - p->from > *most) *most = t_clock - p->from;
      HOLDS(t_clock - p->from <= round + round / 6 + (5 * (int64_t)n + 12 * (CREW + TURN)) * TURN_MOST);
      g->run = NULL;
      int64_t took = turn / 2 + NEXT(turn / 2);
      t_clock += took;
      p->is = NEXT(100) ? WAITS : GONE;
      s->cur = g;
      s->switches++;
      for (int32_t k = NEXT(100) >= wakes ? 0 : NEXT(20) ? 1 : NEXT(2 * crew), t = NEXT(2) && (i ^ 1) < n ? i ^ 1 : NEXT(n); k; k--, t = t + 1 < n ? t + 1 : 0)
        if (at[t].is == WAITS && t != i) { /* two that wake each other, or anybody */
          int32_t there = s->nready, may = !s->crewed || is_hot(s, g);
          fiber_first(s, &f[t]);
          HOLDS(f[t].led ? may : !there || !may || s->nled >= (s->crewed ? crew / 2 : TURN));
          NOW_READY(t);
        }
      g->asked = p->is == WAITS && NEXT(100) < news;
      for (int32_t k = NEXT(30) ? 0 : NEXT(65), t = NEXT(n); k; k--, t = t + 1 < n ? t + 1 : 0) /* it starts some, up to `AHEAD` */
        if (at[t].is == GONE && t != i) {
          f[t].run = begins_none;
          s->nahead++;
          fiber_ready(&f[t]);
          NOW_READY(t);
        }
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
