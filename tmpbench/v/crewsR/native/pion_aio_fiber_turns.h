/* Who goes on next. A part of `pion_aio_fiber.h`.
 *
 * While only a few tasks can go on they do so in the order in which they could. With `CROWD` of them, what a task needs (its
 * stack, its socket) is no longer in the processor's cache when its turn comes, and to fetch it again takes a third of the
 * time. So then a crew of `CREW` tasks goes on again and again for a while, before the next `CREW` do. What it receives it
 * takes at once if it is there (`in_crew`, see `fiber_op`).
 *
 * That while is `STAY`. When there are too many for it, it is worked out from one thing, that nobody waits for longer than
 * `ROUND`: whoever stands at the end of the line has waited since `since`, and what is left to it is shared out evenly among
 * the crews up to its own. And no crew goes on for longer than the first one in line can wait: every crew takes a little too
 * long, and the last one in line, who came just now, does not tell of that. But each crew has `LEAST` turns, or with very
 * many tasks most of the work would be to change crews: there a round takes up to one and a half times as long as if all took
 * turns one by one.
 *
 * When nobody in the crew can go on, since all wait for their clients, the next ones join it, with the time that is theirs.
 * So the crew becomes as large as it takes to have work all the time, and with clients that take their time nobody loses.
 *
 * `ready` is the line, `crew` those of the crew that can go on. Whoever is new, or was in an earlier crew, goes to the end
 * of the line, and only a crew takes from its front. So nobody is ever passed by. Who has just answered when its crew
 * ends would have to stand in line only to say that it waits for the next question, which may be there already, and then
 * for that one again: it still goes on among the next crew (`amid`), as long as it waits for nothing new. So tasks that only
 * read and write files are in two crews one after the other, each then larger; its time stays what it is, and so does the
 * bound. In the crew after that such a task has one turn at most.
 *
 * `since` is as old as the last question to the ring, some 32 turns, or the last wake (`fiber_resume`). A task that computes
 * for a second makes everybody late: then the crews are as short as they can be, longest waiter first, until the line has
 * passed once. */
#define CREW 64
#define LEAST (3 * CREW)
#define CROWD 128
#define STAY 4000000 /* ns: some six answers for each of them, more of them make hardly any difference */
#define ROUND 290000000 /* ns: with the last turns of a crew, 300 ms */
#ifdef PION_AIO_TESTING
static _Thread_local int64_t t_clock; /* the time there, in `pion_aio_test_order` */
#define turns_now() (t_clock ? t_clock : now_ns())
static _Atomic int32_t g_crew = CREW;
static _Atomic int64_t g_jumped; /* tasks that began in front of the line */
int64_t pion_aio_test_jumped(void);
int64_t pion_aio_test_jumped(void) { return atomic_exchange(&g_jumped, 0); }
static _Atomic int64_t g_round = ROUND, g_stay = STAY;
static _Atomic int32_t g_crowd = CROWD;
static _Atomic int64_t g_crews, g_turns;
void pion_aio_test_turns(int32_t crowd, int64_t round);
int64_t pion_aio_test_stay(void);
/* How many turns a crew had, on average, since it was asked last. */
int64_t pion_aio_test_stay(void) {
  int64_t n = atomic_exchange(&g_crews, 0), t = atomic_exchange(&g_turns, 0);
  return n ? t / n : 0;
}
void pion_aio_test_turns(int32_t crowd, int64_t round) {
  atomic_store(&g_crowd, crowd ? crowd : CROWD);
  atomic_store(&g_round, round ? round : ROUND);
  atomic_store(&g_stay, round ? round : STAY); /* one bound at a time */
}
#undef CREW
#undef CROWD
#undef ROUND
#undef STAY
#define CREW atomic_load_explicit(&g_crew, memory_order_relaxed)
#define CROWD atomic_load_explicit(&g_crowd, memory_order_relaxed)
#define ROUND atomic_load_explicit(&g_round, memory_order_relaxed)
#define STAY atomic_load_explicit(&g_stay, memory_order_relaxed)
#else
#define turns_now now_ns
#endif

static int in_crew(const sched *s, const fiber *f) { return s->crewed && f->crew == s->nth; }
static void line_up(fiber **first, fiber **last, fiber *f, fiber *to) { /* `f` to `to`, behind the last one */
  if (*first) (*last)->next = f;
  else *first = f;
  *last = to;
}
/* It has something left to do from its crew's time, which was the last one before this. Who was in none is nobody's. */
static int is_amid(const sched *s, const fiber *f) { return s->crewed && f->amid && f->crew && f->crew == s->nth - 1; }
static void fiber_ready(fiber *f) {
  sched *s = f->on;
  if (f->queued) return;
  f->queued = 1;
  s->nready++;
  f->next = NULL;
  f->since = s->now;
#ifdef PION_AIO_TESTING
  if (f->fresh && in_crew(s, f)) atomic_fetch_add(&g_jumped, 1);
#endif
  if (in_crew(s, f) || is_amid(s, f)) line_up(&s->crew, &s->crew_last, f, f);
  else line_up(&s->ready, &s->ready_last, f, f);
}
/* So many that a crowd may stand in line: then the ring is asked for all of them, since whoever is still there has no place
 * in the line, and its time does not count. */
static int has_many(const sched *s) { return atomic_load_explicit(&s->busy, memory_order_relaxed) >= CROWD; }
/* The next ones in the line join the crew, and with them the time that is theirs. By its end nobody in line has waited for
 * longer than `ROUND`. A crew that grew may end before all of them had a turn: they have waited, so it is due to them
 * (`amid`, until `ready_take`). */
static void crew_grow(sched *s) {
  s->now = turns_now();
  if (!s->crewed) s->crew_until = s->now;
  int64_t share = (s->ready_last->since + ROUND - s->now) * CREW / s->nready;
  s->crew_until += share < STAY ? share : STAY;
  s->turns = 0;
  fiber *last = s->ready;
  for (int32_t n = 1; last->crew = s->nth, last->amid = 1, n < CREW && last->next; n++) last = last->next;
  fiber *line = last->next;
  last->next = NULL;
  line_up(&s->crew, &s->crew_last, s->ready, last);
  s->ready = line;
  int64_t latest = (line ? line->since : s->now) + ROUND; /* with nobody there now: whoever comes next */
  if (s->crew_until > latest) s->crew_until = latest;
}
static void crew_next(sched *s) {
  /* With nobody left in line the crew still has its `LEAST` turns: who joined it last stands behind all others, and would else
   * come to the end of the line again without a turn. */
  if (s->crewed && (s->ready ? s->turns < LEAST || s->now < s->crew_until : s->turns < LEAST && s->nready >= CROWD)) {
    if (!s->crew) crew_grow(s); /* all of them wait: with a few more there is always one who can go on */
    return;
  }
  fiber *rest = s->crew;
  s->crew = NULL;
  int crowd = s->nready >= CROWD;
  for (fiber *f = rest; f; f = rest) {
    rest = f->next;
    f->next = NULL;
    if (crowd && f->amid) line_up(&s->crew, &s->crew_last, f, f);
    else line_up(&s->ready, &s->ready_last, f, f);
  }
  if (!s->ready) { /* all of them have something left to do: then nobody is in front, and they are the line */
    s->ready = s->crew;
    s->ready_last = s->crew_last;
    s->crew = NULL;
  }
  if (crowd) {
    s->nth++;
#ifdef PION_AIO_TESTING
    atomic_fetch_add(&g_crews, 1);
#endif
    s->crewed = 0;
    crew_grow(s);
  }
  s->crewed = crowd;
}
/* There is one. */
static fiber *ready_take(sched *s) {
  crew_next(s);
  fiber **from = s->crew ? &s->crew : &s->ready, *f = *from;
  *from = f->next;
  f->queued = 0;
  f->amid = 0;
  s->nready--;
  s->turns++;
#ifdef PION_AIO_TESTING
  if (s->crewed) atomic_fetch_add(&g_turns, 1);
#endif
  if (s->crewed && f->next) { /* what the next one needs first comes from memory meanwhile, and where the one behind it lies */
    const fiber *n = f->next;
    const char *stack = n->at.sp;
    for (int i = 0; i < 4; i++) __builtin_prefetch(stack + 64 * i);
    __builtin_prefetch(n);
    if (n->next) __builtin_prefetch(n->next);
  }
  return f;
}
#ifdef PION_AIO_TESTING
int64_t pion_aio_test_crew(int32_t n, int64_t first, int64_t last, int joins);
/* `n` stand in line, the first one behind the crew has waited for `first` us, the last one for `last`: how many the crew has,
 * after all of it had to wait `joins` times and the next ones joined. */
int64_t pion_aio_test_crew(int32_t n, int64_t first, int64_t last, int joins) {
  sched *s = calloc(1, sizeof *s);
  fiber *f = calloc((size_t)n, sizeof *f);
  if (!s || !f) abort();
  for (int32_t i = 0; i < n; i++) { f[i].on = s; f[i].at.sp = (void *)&f[i]; fiber_ready(&f[i]); }
  s->now = now_ns();
  for (int32_t i = 0; i < n; i++) f[i].since = s->now - (i <= CREW ? first : last) * 1000;
  crew_next(s);
  while (joins--) {
    fiber *waits = s->crew;
    s->crew = NULL;
    s->nready -= CREW;
    crew_next(s);
    for (fiber *w = waits; w; w = waits) {
      waits = w->next;
      w->crew = 0;
      w->queued = 0;
      fiber_ready(w);
    }
  }
  int64_t left = (s->crew_until - s->now) / 1000;
  free(f);
  free(s);
  return left;
}
int32_t pion_aio_test_due(void);
/* A crew ends when only one of it had its turn: how many of the others go on among the next one. */
int32_t pion_aio_test_due(void) {
  sched *s = calloc(1, sizeof *s);
  fiber *f = calloc(1000, sizeof *f);
  if (!s || !f) abort();
  for (int32_t i = 0; i < 1000; i++) { f[i].on = s; f[i].at.sp = (void *)&f[i]; fiber_ready(&f[i]); }
  ready_take(s);
  s->turns = LEAST;
  s->crew_until = 0;
  int32_t due = 0;
  crew_next(s);
  for (fiber *c = s->crew; c; c = c->next) due += c > f && c < f + CREW;
  free(f);
  free(s);
  return due;
}
/* All of the above over a random order, `steps` turns with up to `n` tasks and a crew of `crew`, when nobody should wait for
 * longer than `round`: 0, or the line where something did not hold. Every task goes on, waits (`amid` or not), comes back,
 * ends; now and then all of them wait and come back at once, for the same kind of thing. `most`: the longest wait, ns. */
int32_t pion_aio_test_order(uint64_t seed, int32_t n, int32_t crew, int64_t round, int32_t steps, int64_t *most);
#define HOLDS(what) do { if (!(what)) { bad = __LINE__; goto out; } } while (0)
int32_t pion_aio_test_order(uint64_t seed, int32_t n, int32_t crew, int64_t round, int32_t steps, int64_t *most) {
  enum { AWAY, WAITS, READY };
  sched *s = calloc(1, sizeof *s);
  fiber *f = calloc((size_t)n, sizeof *f);
  int32_t *is = calloc((size_t)n, sizeof *is), *seen = calloc((size_t)n, sizeof *seen), bad = 0, nready = 0, asked = 0;
  int64_t *from = calloc((size_t)n, sizeof *from), *nth = calloc((size_t)n, sizeof *nth);
  int32_t was_crew = atomic_load(&g_crew), was_crowd = atomic_load(&g_crowd);
  int64_t was_round = atomic_load(&g_round), was_stay = atomic_load(&g_stay);
  if (!s || !f || !is || !seen || !from || !nth) abort();
  atomic_store(&g_crew, crew);
  atomic_store(&g_crowd, 2 * crew);
  atomic_store(&g_round, round);
  atomic_store(&g_stay, round / 2);
  t_clock = 1000000000;
  s->now = t_clock;
#define NEXT(k) ((int32_t)(((seed = seed * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407)) >> 33) % (uint64_t)(k)))
  for (int32_t i = 0; i < n; i++) { f[i].on = s; f[i].at.sp = (void *)&f[i]; }
  int32_t amid = 50, back = 50, turn = 2000, together = 0;
  for (int32_t step = 1; step <= steps; step++) {
    if (NEXT(2000) == 0) { /* another kind of program */
      static const int32_t of[] = {0, 3, 50, 97, 100};
      amid = of[NEXT(5)];
      back = NEXT(4) ? 1 + NEXT(100) : 100;
      turn = 200 + NEXT(7800);
      together = NEXT(3) == 0;
    }
    if (++asked >= TURN || !s->nready) { /* the ring is asked: who waits may go on, all at once or some; and new ones come */
      asked = 0;
      if (!s->nready) t_clock += NEXT(300000);
      s->now = t_clock;
      if (!together || !s->nready)
        for (int32_t k = 0, i = NEXT(n); k < n; k++, i = i + 1 < n ? i + 1 : 0)
          if (is[i] != READY && ((together && is[i] == WAITS) || NEXT(100) < (is[i] == WAITS ? back : 5))) {
            if (is[i] == AWAY) f[i].crew = 0, f[i].amid = 0;
            fiber_ready(&f[i]);
            HOLDS(f[i].crew || !s->crew || s->crew_last != &f[i]); /* who was in no crew comes from the line */
            is[i] = READY;
            from[i] = t_clock;
            nth[i] = s->nth;
            nready++;
          }
    }
    if (s->nready) {
      int64_t now = s->nth;
      int32_t stays = s->crewed && s->ready && !s->crew && s->now < s->crew_until;
      fiber *g = ready_take(s);
      int32_t i = (int32_t)(g - f);
      HOLDS(i >= 0 && i < n && is[i] == READY && !g->queued && !g->amid);
      HOLDS(!stays || now == s->nth); /* a crew that waits takes in the next ones, and goes on */
      if (t_clock - from[i] > *most) *most = t_clock - from[i];
      HOLDS(t_clock - from[i] <= round + (5 * (int64_t)n + 4 * LEAST) * 8000); /* the turns of crews whose time is over, `LEAST` each */
      HOLDS(s->nth - nth[i] <= n / crew + 3); /* it is among one of the next crews, and has a turn in it */
      nready--;
      t_clock += turn / 2 + NEXT(turn / 2);
      is[i] = NEXT(100) ? WAITS : AWAY;
      g->amid = is[i] == WAITS && NEXT(100) < amid;
      if (is[i] == WAITS && !together && NEXT(4) == 0) { /* `fiber_turn`: it goes on by itself */
        fiber_ready(g);
        is[i] = READY;
        from[i] = t_clock;
        nth[i] = s->nth;
        nready++;
      }
    }
    HOLDS(s->nready == nready);
    if (n < 100 || step % 64 == 0) { /* each of them is in one line, once, and nobody else is */
      int32_t all = 0;
      for (int32_t k = 0; k < 2; k++) {
        fiber *last = NULL;
        for (fiber *x = k ? s->ready : s->crew; x; last = x, x = x->next) {
          HOLDS(x >= f && x < f + n && is[x - f] == READY && x->queued && seen[x - f] != step);
          seen[x - f] = step;
          all++;
        }
        HOLDS(!last || last == (k ? s->ready_last : s->crew_last));
      }
      HOLDS(all == nready);
    }
  }
out:
  t_clock = 0;
  atomic_store(&g_crew, was_crew);
  atomic_store(&g_crowd, was_crowd);
  atomic_store(&g_round, was_round);
  atomic_store(&g_stay, was_stay);
  free(f);
  free(s);
  free(is);
  free(seen);
  free(from);
  free(nth);
  return bad;
}
#undef NEXT
#undef HOLDS
#endif
