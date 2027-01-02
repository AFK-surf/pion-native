/* Who goes on next, tried with a scheduler that has no stacks and no ring. Part of `pion_aio_fiber_turns.h`, for the tests alone. */
/* What follows has a scheduler of its own, with no stacks and no ring, whose clock says what the test wants. */
typedef struct { sched *s, *was; fiber *f; } model;
static void fiber_ready(fiber *f);
static inline __attribute__((always_inline)) void fiber_first(sched *s, fiber *f);
static model model_new(int32_t n) {
  model m = {.s = calloc(1, sizeof(sched)), .was = t_sched, .f = calloc((size_t)n, sizeof(fiber))};
  if (!m.s || !m.f) abort();
#ifdef __linux__
  m.s->r.fd = -1;
#endif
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
  crews_clock(m.s);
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
  t_clock += STAY_MOST; /* so that first crew's time is over before the tested tasks arrive */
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
  int64_t r = (s->until - s->share) / 1000;
  model_over(m);
  return r;
}
int64_t pion_aio_test_side(int32_t n, int32_t crews, int64_t us, int32_t anew);
/* Of `n` in the long line one crew after the other joins, `us` apart, and each waits for its clients as soon as it is there: how long the last of these `crews` goes on, in us. `anew`: just before that one all
 * stood in one line again, and then there were crews as before. All of them have something to do from then on. */
int64_t pion_aio_test_side(int32_t n, int32_t crews, int64_t us, int32_t anew) {
  model m = model_new(n + CREW);
  sched *s = m.s;
  s->nfar = CREW;
  model_told(m, n, n + CREW); /* others for whom there are crews already, and whose time is over when these come */
  for (int32_t k = 0;; k++) {
    if (k == 1) {
      for (int32_t i = 0; i < n; i++) m.f[i].asked = QUESTION;
      model_told(m, 0, n);
    }
    if (k == crews && anew) {
      crews_over(s);
      crews_fed(s, 1);
    }
    model_next(m);
    if (k == crews) break;
    s->nready -= s->crew.n;
    s->crew = (line){0};
    t_clock += k ? us * 1000 : STAY_MOST;
  }
  int64_t from = t_clock;
  while (is_hot(s, &(fiber){.until = s->until})) { t_clock += 1000; crews_clock(s); }
  int64_t r = (t_clock - from) / 1000;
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
      t_clock += (BESIDE + 1) * STAY_MOST; /* so the time of all crews is over */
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
    else if (g->asked == QUESTION) { if (is_hot(s, g) && p->own <= AGAIN / 2) { p->own = 0; l = &s->crew; } else l = &ready; } \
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
      crews_clock(s);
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
      HOLDS((against = t_clock - spoke > round ? against + (p->in != &s->doors) : 0) <= (AGAIN + 2) * n + 6 * (CREW + TURN));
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
      HOLDS(t_clock - joined <= round + (2 * (int64_t)n + 6 * (CREW + TURN)) * TURN_MOST);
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
/* Deterministic check of the `worth` probe state machine: pays=1 (crews faster), pays=0 (one line faster, exits crews
 * and disables `drains_all`), exponential hold backoff up to the 32x cap and flip reset on re-probe, sleep invalidation
 * in `ONE_LINE` and `IN_CREWS` (including stale 4x samples before `crew_next` and multi-core `lap.idle` resets), early
 * growth re-probe when `!pays`, 1.25x depth-mismatch retry guard (`n0` vs `n1`), and shallow-queue multi-lap ringless
 * depth accounting (`N < CREW`). Returns 0 or the failing line number. */
int32_t pion_aio_test_worth(void);
int32_t pion_aio_test_worth(void) {
  int32_t bad = 0;
  const int32_t was_crew = atomic_exchange(&g_crew, 16);
  const int32_t was_far = atomic_exchange(&g_far, 32);
  const int32_t was_pct = atomic_exchange(&g_worth_pct, 104);
  const int32_t was_sample = atomic_exchange(&g_worth_sample, 24);
  const int64_t was_hold = atomic_exchange(&g_worth_hold, 500000000);
  const int64_t was_lns = atomic_exchange(&g_worth_line_ns, 2000);
  const int64_t was_cns = atomic_exchange(&g_worth_crews_ns, 1500);
  enum { N = 96 };
  model m = model_new(N);
  model m2 = {0};
  sched *s = m.s;
  s->nfar = CREW;
  for (int32_t i = 0; i < N; i++) {
    m.f[i].asked = QUESTION;
    m.f[i].seen = 1;
  }
  s->gone = 100;
  model_told(m, 0, N);
  /* 1. Sleep during ONE_LINE immediately discards prior samples, even if multi-core `lap_begin` zeroes `lap.idle`. */
  for (int step = 0; step < 240 && !(s->worth.step == ONE_LINE && s->worth.on && s->worth.n >= 5); step++) {
    fiber *g = s->cur = model_next(m);
    s->switches++;
    worth_got();
    g->asked = QUESTION;
    fiber_ready(g);
    if (step % 16 == 0) model_told(m, 0, 0);
  }
  HOLDS(s->worth.step == ONE_LINE && s->worth.on && s->worth.n >= 5);
  s->lap.idle++;
  worth_slept(s);
  s->lap.idle = 0;
  HOLDS(s->worth.step == ONE_LINE && !s->worth.on && s->worth.n == 0);
  {
    fiber *g = s->cur = model_next(m);
    s->switches++;
    worth_got();
    g->asked = QUESTION;
    fiber_ready(g);
  }
  HOLDS(s->worth.step == ONE_LINE && s->worth.on && s->worth.n == 0);
  /* 2. Sleep at 4x sample in IN_CREWS (before crew_next, with lap.idle zeroed) must not decide on the stale sample. */
  for (int step = 0; step < 600 && !(s->worth.step == IN_CREWS && s->worth.on); step++) {
    if (step % 8 == 0) { t_clock += 1000000; model_told(m, 0, 0); }
    fiber *g = s->cur = model_next(m);
    s->switches++;
    worth_got();
    g->asked = QUESTION;
    fiber_ready(g);
    if (s->crewed && s->crew.n == 0) t_clock += STAY_MOST;
  }
  HOLDS(s->worth.step == IN_CREWS && s->worth.on && s->worth.n == 0);
  for (int32_t k = 0; k < N; k++) {
    if (s->crewed && s->crew.n == 0) t_clock += STAY_MOST;
    fiber *g = s->cur = model_next(m);
    s->switches++;
    worth_got();
    g->asked = QUESTION;
  }
  HOLDS(s->worth.step == IN_CREWS && s->worth.on && s->worth.n == 4 * WORTH_SAMPLE && s->nready == 0);
  s->lap.idle++;
  worth_slept(s);
  s->lap.idle = 0;
  t_clock += 2 * ROUND;
  for (int32_t i = 0; i < N; i++) {
    m.f[i].asked = QUESTION;
    fiber_ready(&m.f[i]);
  }
  {
    fiber *g = s->cur = model_next(m);
    s->switches++;
    HOLDS(s->worth.step == IN_CREWS && !s->worth.on && s->worth.warm == 1 && s->worth.n == 0);
    g->asked = QUESTION;
    fiber_ready(g);
  }
  /* After re-warming post-sleep, IN_CREWS decides KNOWN, pays=1, drains_all=1. */
  for (int step = 0; step < 1200 && s->worth.step != KNOWN; step++) {
    if (step % 8 == 0) { t_clock += 1000000; model_told(m, 0, 0); }
    fiber *g = s->cur = model_next(m);
    s->switches++;
    worth_got();
    g->asked = QUESTION;
    fiber_ready(g);
    if (s->crewed && s->crew.n == 0) t_clock += STAY_MOST;
  }
  HOLDS(s->worth.step == KNOWN && s->worth.pays == 1);
  HOLDS(s->worth.hold == 500000000);
  HOLDS(s->crewed && drains_all(s));
  /* 3. Advance past `until` with crews slower/flat (line=1500ns, crews=1500ns -> 100% < 104%): pays=0, exits crews, drains_all=0. */
  atomic_store(&g_worth_line_ns, 1500);
  atomic_store(&g_worth_crews_ns, 1500);
  t_clock = s->worth.until + 1000;
  model_told(m, 0, 0);
  /* Advance one crew boundary so crew_next() calls crews_pay() and transitions KNOWN -> ONE_LINE. */
  for (int step = 0; step < 128 && s->worth.step == KNOWN; step++) {
    if (s->crewed && s->crew.n == 0) t_clock += STAY_MOST;
    fiber *g = s->cur = model_next(m);
    s->switches++;
    g->asked = QUESTION;
    fiber_ready(g);
    if (step % 8 == 0) model_told(m, 0, 0);
  }
  HOLDS(s->worth.step == ONE_LINE && !s->crewed);
  for (int step = 0; step < 1200 && s->worth.step != KNOWN; step++) {
    if (step % 8 == 0) { t_clock += 1000000; model_told(m, 0, 0); }
    fiber *g = s->cur = model_next(m);
    s->switches++;
    worth_got();
    g->asked = QUESTION;
    fiber_ready(g);
    if (s->crewed && s->crew.n == 0) t_clock += STAY_MOST;
  }
  HOLDS(s->worth.step == KNOWN && s->worth.pays == 0);
  HOLDS(s->worth.hold == 500000000);
  for (int step = 0; step < 64 && s->crewed; step++) {
    t_clock += STAY_MOST;
    model_told(m, 0, 0);
    fiber *g = s->cur = model_next(m);
    s->switches++;
    g->asked = QUESTION;
    fiber_ready(g);
  }
  HOLDS(!s->crewed && !drains_all(s));
  /* 4. Repeated agreement (pays=0) doubles hold all the way through the 32x cap (2x, 4x, 8x, 16x, 32x, 32x). */
  for (int round = 1; round <= 6; round++) {
    const int64_t expected = round < 5 ? (INT64_C(500000000) << round) : INT64_C(500000000) * 32;
    t_clock = s->worth.until + 1000;
    model_told(m, 0, 0);
    for (int step = 0; step < 1200 && s->worth.step != KNOWN; step++) {
      if (step % 8 == 0) { t_clock += 1000000; model_told(m, 0, 0); }
      fiber *g = s->cur = model_next(m);
      s->switches++;
      worth_got();
      g->asked = QUESTION;
      fiber_ready(g);
      if (s->crewed && s->crew.n == 0) t_clock += STAY_MOST;
    }
    HOLDS(s->worth.step == KNOWN && s->worth.pays == 0 && s->worth.hold == expected);
    for (int step = 0; step < 64 && s->crewed; step++) {
      t_clock += STAY_MOST;
      model_told(m, 0, 0);
      fiber *g = s->cur = model_next(m);
      s->switches++;
      g->asked = QUESTION;
      fiber_ready(g);
    }
    HOLDS(!s->crewed);
  }
  /* 5. Growth re-probe while KNOWN && !pays: >1.5x ready depth growth after ROUND re-probes before `until`. */
  s->worth.n0 = 40;
  t_clock = s->worth.until - s->worth.hold + ROUND + 1000;
  HOLDS(t_clock < s->worth.until);
  model_told(m, 0, 0);
  HOLDS(s->worth.step == ONE_LINE);
  /* 6. Depth mismatch (>1.25x drop, e.g. 98 -> 71 = 1.38x, between ONE_LINE and IN_CREWS): retries once (`tries == 1`). */
  atomic_store(&g_worth_line_ns, 2000);
  atomic_store(&g_worth_crews_ns, 1000);
  for (int step = 0; step < 600 && s->worth.step != IN_CREWS; step++) {
    if (step % 8 == 0) { t_clock += 1000000; model_told(m, 0, 0); }
    fiber *g = s->cur = model_next(m);
    s->switches++;
    worth_got();
    g->asked = QUESTION;
    fiber_ready(g);
  }
  HOLDS(s->worth.step == IN_CREWS && s->worth.n0 >= 64);
  /* Park 24 of 96 ready tasks before IN_CREWS completes so depth drops ~1.38x (98 -> 71), triggering the 1.25x retry guard. */
  for (int drop = 0; drop < 24; drop++) {
    fiber *g = s->cur = model_next(m);
    s->switches++;
    (void)g;
  }
  for (int step = 0; step < 600 && s->worth.tries == 0 && s->worth.step == IN_CREWS; step++) {
    if (step % 8 == 0) { t_clock += 1000000; model_told(m, 0, 0); }
    fiber *g = s->cur = model_next(m);
    s->switches++;
    worth_got();
    g->asked = QUESTION;
    fiber_ready(g);
    if (s->crewed && s->crew.n == 0) t_clock += STAY_MOST;
  }
  HOLDS(s->worth.tries == 1 && s->worth.step == ONE_LINE);
  /* Restore all tasks, exit crews into ONE_LINE, and let it commit flip to pays=1, resetting hold to 1x. */
  for (int32_t i = 0; i < N; i++)
    if (!m.f[i].queued) { m.f[i].asked = QUESTION; fiber_ready(&m.f[i]); }
  for (int step = 0; step < 64 && s->crewed; step++) {
    t_clock += STAY_MOST;
    model_told(m, 0, 0);
    fiber *g = s->cur = model_next(m);
    s->switches++;
    g->asked = QUESTION;
    fiber_ready(g);
  }
  for (int step = 0; step < 1200 && s->worth.step != KNOWN; step++) {
    if (step % 8 == 0) { t_clock += 1000000; model_told(m, 0, 0); }
    fiber *g = s->cur = model_next(m);
    s->switches++;
    worth_got();
    g->asked = QUESTION;
    fiber_ready(g);
    if (s->crewed && s->crew.n == 0) t_clock += STAY_MOST;
  }
  HOLDS(s->worth.step == KNOWN && s->worth.pays == 1 && s->worth.hold == 500000000 && s->worth.tries == 0);
  /* 7. Shallow ready queue (N2=8 < CREW=16, RINGLESS) across multiple laps: worth_crowd still admits ONE_LINE and n0 records last-lap depth, not cumulative n. */
  {
    enum { N2 = 8 };
    atomic_store(&g_far, 4);
    m2 = model_new(N2);
    sched *s2 = m2.s;
    s2->nfar = CREW;
    for (int32_t i = 0; i < N2; i++) {
      m2.f[i].asked = QUESTION;
      m2.f[i].seen = 1;
    }
    s2->gone = 100;
    model_told(m2, 0, N2);
    for (int step = 0; step < 240 && s2->worth.step != IN_CREWS; step++) {
      fiber *g = s2->cur = model_next(m2);
      s2->switches++;
      worth_got();
      g->asked = QUESTION;
      fiber_ready(g);
      if (step % 8 == 0) model_told(m2, 0, 0);
    }
    HOLDS(s2->worth.step == IN_CREWS && s2->worth.n0 > 0 && s2->worth.n0 <= N2 + CREW / 8 && s2->worth.n0 < 24);
  }
out:
  atomic_store(&g_crew, was_crew);
  atomic_store(&g_far, was_far);
  atomic_store(&g_worth_pct, was_pct);
  atomic_store(&g_worth_sample, was_sample);
  atomic_store(&g_worth_hold, was_hold);
  atomic_store(&g_worth_line_ns, was_lns);
  atomic_store(&g_worth_crews_ns, was_cns);
  if (m2.s) model_over(m2);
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
