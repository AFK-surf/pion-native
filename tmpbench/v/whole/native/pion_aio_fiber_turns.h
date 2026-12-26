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
 * late: then the crews are as short as they can be, longest waiter first, until the line has passed once. */
#define CREW 64
#define LEAST (3 * CREW)
#define CROWD 128
#define STAY 2000 /* ns; with half of it 2000 connections get a twentieth less done */
#define STAY_LEAST 1000000
#define STAY_MOST 4000000 /* some six answers for each of the crew: more of them make hardly any difference */
#define ROUND 290000000 /* ns: with the last turns of a crew, 300 ms */
#ifdef PION_AIO_TESTING
static _Thread_local int64_t t_clock; /* the time there, in `pion_aio_test_order` */
#define turns_now() (t_clock ? t_clock : now_ns())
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
int64_t pion_aio_test_overdue(void);
/* The longest that one whose time was over had waited before its thread saw that, in ns, since it was asked last. */
int64_t pion_aio_test_overdue(void) { return atomic_exchange(&g_overdue, 0); }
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
/* It has something left to do from its crew's time, which was the last one before this. Who was in none is nobody's. */
static int is_amid(const sched *s, const fiber *f) { return s->crewed && f->amid && f->crew && f->crew == s->nth - 1; }
/* Whether one that the running task wakes goes in front of all others (`fiber_first`). Those that wake each other would keep the
 * others out like that, so at most `IN_A_ROW` do for each turn that somebody has from a line: of `n` that can go on each has its
 * own within `n * (IN_A_ROW + 1)` switches. And with a crew only while its time lasts, and not for one that goes on after that. */
#ifndef IN_A_ROW
#define IN_A_ROW (CREW / 2)
#endif
static int goes_first(sched *s) {
  fiber *me = s->cur;
  if (!me->led) { /* it had its turn from a line, and that counts once, however many it wakes */
    me->led = 1;
    s->nled = 0;
  }
  if (!s->nready || s->nled >= IN_A_ROW || (s->crewed && (s->now >= s->crew_until || me->crew < s->nth - 1))) return 0;
  s->nled++;
  return 1;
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
  if (f->run) { /* it has not begun */
    f->crew = s->crewed ? s->nth : 0;
    f->amid = 0;
  }
  f->led = f->led == FIRST;
  if (f->led) {
    fiber **first = s->crewed ? &s->crew : &s->ready;
    if (!*first) *(s->crewed ? &s->crew_last : &s->ready_last) = f;
    f->next = *first;
    *first = f;
    if (s->cur->crew > f->crew) f->crew = s->cur->crew; /* it does the work of that crew, */
    f->amid = 1;                                       /* and has its turn also when that ends now */
  } else if (in_crew(s, f) || is_amid(s, f)) line_up(&s->crew, &s->crew_last, f, f);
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
  int64_t share = (s->ready_last->since + ROUND - s->now) * CREW / s->nready, stay = stay_of(s->nready);
  s->crew_until += share < stay ? share : stay;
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
    f->led = 0; /* its turn comes from a line now */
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
    if (!n->run) { /* it has begun, so it has a stack */
      const char *stack = n->at.sp;
      for (int i = 0; i < 4; i++) __builtin_prefetch(stack + 64 * i);
    }
    __builtin_prefetch(n);
    if (n->next) __builtin_prefetch(n->next);
  }
  return f;
}
#ifdef PION_AIO_TESTING
int64_t pion_aio_test_crew(int32_t n, int64_t first, int64_t last, int joins);
/* `n` stand in line, the first one behind the crew has waited for `first` us, the last one for `last`: how many the crew has,
 * after all of it had to wait `joins` times and the next ones joined. No time passes meanwhile. */
int64_t pion_aio_test_crew(int32_t n, int64_t first, int64_t last, int joins) {
  sched *s = calloc(1, sizeof *s);
  fiber *f = calloc((size_t)n, sizeof *f);
  if (!s || !f) abort();
  s->now = t_clock = 1000000000;
  for (int32_t i = 0; i < n; i++) {
    f[i].on = s;
    f[i].at.sp = (void *)&f[i];
    f[i].due = s->now - (i <= CREW ? first : last) * 1000; /* its time was over then */
    fiber_ready(&f[i]);
  }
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
  t_clock = 0;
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
  for (int32_t i = 0; i < n; i++) {
    f[i].on = s;
    f[i].at.sp = (void *)&f[i];
    from[i] = t_clock;
    if (i % each) fiber_ready(&f[i]);
  }
  for (int32_t asked = 1; t_clock < 2000000000; asked = asked < TURN ? asked + 1 : 1) {
    if (asked == TURN) s->now = t_clock;
    fiber *g = s->cur = ready_take(s);
    int32_t i = (int32_t)(g - f), talks = i % each < 2;
    if (t_clock - from[i] > most) most = t_clock - from[i];
    t_clock += talks ? us * 1000 : 5000;
    *told += talks;
    if (talks) i ^= 1; /* it waits for the same then */
    from[i] = t_clock;
    if (talks) fiber_first(&f[i]);
    else fiber_ready(g);
  }
  t_clock = 0;
  t_sched = was;
  free(f);
  free(s);
  free(from);
  return most / 1000;
}
/* All of the above over a random order, `steps` turns with up to `n` tasks and a crew of `crew`, when nobody should wait for
 * longer than `round`: 0, or the line where something did not hold. Every task goes on, waits (`amid` or not), comes back,
 * maybe for a time that was over long before, wakes others, ends; now and then all of them wait and come back at once, for the
 * same kind of thing, or two do nothing but wake each other. `most`: the longest wait, ns. */
int32_t pion_aio_test_order(uint64_t seed, int32_t n, int32_t crew, int64_t round, int32_t steps, int64_t *most);
static void begins_none(void *p) { (void)p; }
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
  t_sched = s;
#define NEXT(k) ((int32_t)(((seed = seed * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407)) >> 33) % (uint64_t)(k)))
#define NOW_READY(i) (at[i] = (seat_of){READY, at[i].seen, at[i].had, step, f[i].led, t_clock, crews, alone, turns}, nready++)
  for (int32_t i = 0; i < n; i++) { f[i].on = s; f[i].at.sp = (void *)&f[i]; }
  int32_t amid = 50, back = 50, turn = 2000, together = 0, late = 0, wakes = 0;
  for (int32_t step = 1; step <= steps; step++) {
    if (NEXT(2000) == 0) { /* another kind of program */
      static const int32_t of[] = {0, 3, 50, 97, 100};
      amid = of[NEXT(5)];
      back = NEXT(4) ? 1 + NEXT(100) : 100;
      turn = 200 + NEXT(7800);
      together = NEXT(3) == 0;
      late = of[NEXT(5)];
      wakes = of[NEXT(5)];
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
      int32_t lined = s->crewed && s->ready, stays = lined && !s->crew && s->now < s->crew_until;
      fiber *g = ready_take(s);
      int32_t i = (int32_t)(g - f);
      HOLDS(i >= 0 && i < n && at[i].is == READY && !g->queued && !g->amid);
      g->run = NULL;
      HOLDS(!stays || now == s->nth); /* a crew that waits takes in the next ones, and goes on */
      crews += lined && now != s->nth;
      HOLDS((row = g->led ? row + 1 : 0) <= crew / 2);
      HOLDS(!at[i].first || alone != at[i].alone || step - at[i].step <= 5 * crew); /* one that was in front goes on soon, also when its crew ended */
      if (t_clock - at[i].from > *most) *most = t_clock - at[i].from;
      HOLDS(t_clock - at[i].from - (alone - at[i].alone) <= round + (5 * (int64_t)n + 4 * LEAST) * 8000); /* the turns of crews whose time is over, `LEAST` each */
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
          int32_t there = s->nready;
          fiber_first(&f[t]);
          HOLDS(f[t].led || !there || s->nled == crew / 2 || (s->crewed && (s->now >= s->crew_until || g->crew < s->nth - 1)));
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
