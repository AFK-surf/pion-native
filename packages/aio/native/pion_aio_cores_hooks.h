/* What the tests see and set of several cores. Part of `pion_aio_cores.h`, for the tests alone. */
/* Of the Io in which this thread took its last seat (`what` + 16: of the one before): how many threads have nothing to do,
 * whether one looks, whether that one sleeps until its next look, (8) how many looked in vain so often that they do not any
 * more, (12) how many of those with nothing to do sleep by now, and (10) how many tasks lie there that have not begun; and of
 * this thread: what lies in the hand and in the ring, what is known of the running task's pace, whether turns take long here,
 * whether its tasks talk to each other, (9) whether one that would begin here lacks a stack, and (11) how many tasks of its own
 * others took and still have. (13) How long tasks of that Io last, as measured, in ns. (14) How many it had hired before this one.
 * (15) How much of its time (of 1024) this one used when it told that last (`lap`), or -1. */
int32_t pion_aio_test_here(int32_t what);
int32_t pion_aio_test_checking(void); /* tasks of this Io that called pion_aio_check and have not waited since */
int32_t pion_aio_test_checking(void) {
  CALL(WAITS);
  const sched *s = t_sched;
  if (!s || !s->seats) return -1;
  io_t *io = s->seats->io;
  int32_t sum = 0;
  mu_lock(&io->lock);
  for (const seat *v = io->seats; v; v = v->next) sum += atomic_load(&v->checking);
  mu_unlock(&io->lock);
  return sum;
}
int32_t pion_aio_test_here(int32_t what) {
  CALL(WAITS);
  const sched *s = t_sched;
  io_t *io = (what < 16 ? s->seats : s->seats->beside)->io;
  int32_t n = 0;
  switch (what & 15) {
  case 0: return atomic_load(&io->nidle) - (atomic_load(&io->cores) - 1 - atomic_load(&io->nhired));
  case 1: return atomic_load(&io->watched);
  case 2: return atomic_load(&io->dozes);
  case 3: return soon_of(s) != NULL;
  case 4: return woken_here(s);
  case 5: return s->cur->pace;
  case 6: return s->slow;
  case 7: return s->talks;
  case 9: return s->starved != NULL;
  case 10: return atomic_load(&io->nfresh);
  case 11: return atomic_load(&s->seats->taken);
  case 13: return (int32_t)atomic_load(&io->lasts);
  case 14: while (atomic_load(&io->hired[n]) != (what < 16 ? s->seats : s->seats->beside)) n++; return n;
  case 15: return atomic_load(&s->lap.told) ? atomic_load(&s->lap.used) : -1;
  default:
    mu_lock(&io->lock);
    for (const seat *v = io->seats; v; v = v->next)
      n += atomic_load(&v->idle) && ((what & 15) == 12 ? atomic_load_explicit(&v->on->asleep, memory_order_relaxed) : atomic_load_explicit(&v->vain, memory_order_relaxed) >= STAYS_FOR);
    mu_unlock(&io->lock);
    return n;
  }
}
/* What is still counted for the tasks of this Io: at the threads it hired, as tasks they have, and for those that wait for some elsewhere. With no task left, 0. */
int32_t pion_aio_test_still_counted(void);
int32_t pion_aio_test_still_counted(void) {
  CALL(WAITS);
  io_t *io = t_sched->seats->io;
  int32_t n = 0;
  mu_lock(&io->lock);
  for (const seat *v = io->seats; v; v = v->next) n += (v->hired ? abs(atomic_load(&v->on->busy)) : 0) + abs(atomic_load(&v->away)) + abs(atomic_load(&v->nfresh));
  mu_unlock(&io->lock);
  return n;
}
/* How often this thread got on with what lies at its seat: for each that it started, began or gave to another one. */
int32_t pion_aio_test_moves(void);
int32_t pion_aio_test_moves(void) {
  CALL(NO_WAIT);
  return (int32_t)atomic_load(&t_sched->seats->moves);
}
/* So many lie at this thread's seat and have not begun. */
int32_t pion_aio_test_lie(void);
int32_t pion_aio_test_lie(void) {
  CALL(NO_WAIT);
  return atomic_load(&t_sched->seats->nfresh);
}
/* Whether it was `stall_watch` that hired this thread. */
int32_t pion_aio_test_by_watch(void);
int32_t pion_aio_test_by_watch(void) {
  CALL(NO_WAIT);
  return t_sched->seats->by_watch;
}
/* For who has no tasks: whether all that run some of this Io sleep by now, and nobody looks. */
int32_t pion_aio_test_all_asleep(int64_t h);
int32_t pion_aio_test_all_asleep(int64_t h) {
  io_t *io = slot_at(h)->p;
  int32_t yes = 1;
  mu_lock(&io->lock);
  for (const seat *v = io->seats; v; v = v->next) yes &= atomic_load(&v->idle) == 1 && atomic_load_explicit(&v->on->asleep, memory_order_relaxed);
  mu_unlock(&io->lock);
  return yes;
}
/* Turns are short here from now on (2: they take long), and the running task showed by now that it is quick, or (0) that it goes on for long, or (3) that it is steady; below 0
 * that stays as it is. On a machine where all takes long it might never come to that by itself. */
void pion_aio_test_quick(int32_t yes);
void pion_aio_test_quick(int32_t yes) {
  CALL(WAITS);
  sched *s = t_sched;
  s->slow = yes == 2;
  if (yes < 0) return;
  s->since = 0;
  s->cur->pace = yes == 3 ? STEADY_ONE : yes ? QUICK_ONE : LONG_ONE;
  s->cur->due = s->cur->step = yes ? PACE_MOST : 0;
}
/* It was just measured that turns are short here: so the thread does not look again before 64 more are over, see `turns_over`. */
void pion_aio_test_measured(void);
void pion_aio_test_measured(void) {
  CALL(WAITS);
  sched *s = t_sched;
  s->slow = 0;
  s->slept = 0;
  s->turns_at = s->switches;
  s->turns_from = turns_now();
  SHARE_AT(s, s->switches + 64);
}
/* A task wakes somebody, goes on behind `calls` more calls with `each` between one and the next, and then for `last` until it stops, in 1/1000 of `QUICK_NS`. 1: that is
 * quick, 2: steady, 3: it goes on for long. The clock goes on besides, so it may seem to take longer than that, but never shorter. */
int32_t pion_aio_test_pace(int32_t calls, int64_t each, int64_t last);
int32_t pion_aio_test_pace(int32_t calls, int64_t each, int64_t last) {
  model m = model_new(1);
  io_t io = {0};
  static seat at;
  memset(&at, 0, sizeof at);
  at.io = &io;
  at.on = m.s;
  m.s->seats = &at;
  pace_from(m.s, m.f);
  for (int32_t i = 0; i < calls && m.s->since; i++) {
    m.s->since -= each * QUICK_NS / 1000;
    if (i % 2) pace_from(m.s, m.f); /* it wakes one more */
    else soon_on(m.s);
  }
  if (m.s->since) {
    m.s->since -= last * QUICK_NS / 1000;
    pace_of(m.s);
  }
  const int32_t pace = m.s->cur->pace;
  model_over(m);
  return pace;
}
/* One task in line and two pairs that wake each other, one pair at each seat. In how many turns does the one in line
 * go on? There is always one in each ring again when the next turn of the rings comes. */
int32_t pion_aio_test_two_rings(void);
int32_t pion_aio_test_two_rings(void) {
  model m = model_new(5);
  io_t io[2] = {0};
  static seat at[2]; /* on the stack GCC 11 does not align it for AddressSanitizer */
  memset(at, 0, sizeof at);
  m.s->seats = at;
  at[0].beside = &at[1];
  fiber_ready(&m.f[4]);
  for (int i = 0; i < 2; i++) {
    at[i].io = &io[i];
    at[i].on = m.s;
    if (!woken_put(&at[i], &m.f[2 * i])) abort();
  }
  m.s->odd = 1; /* the rings go first */
  int32_t turn;
  for (turn = 1; turn <= 10; turn++) {
    fiber *f = sched_next(m.s, 0);
    if (!f) f = ready_take(m.s, 1);
    if (f == &m.f[4]) break;
    int i = (int)(f - m.f);
    if (!woken_put(&at[i / 2], &m.f[i ^ 1])) abort();
  }
  model_over(m);
  return turn;
}
/* One in line, and 40 that lie in the ring again behind each turn of theirs, where they took long if `slow`. So many of these go on between the tenth turn of the one in
 * line and its next one since their place has come, and `front` of them before that. */
int32_t pion_aio_test_ring_rows(int32_t are_long, int32_t slow, int32_t fewer, int32_t *front);
int32_t pion_aio_test_ring_rows(int32_t are_long, int32_t slow, int32_t fewer, int32_t *front) {
  model m = model_new(41);
  io_t io = {0};
  static seat at;
  memset(&at, 0, sizeof at);
  at.io = &io;
  at.on = m.s;
  m.s->seats = &at;
  m.s->fewer = m.s->nled = fewer;
  for (int i = 0; i < 40; i++) {
    m.f[i].is_long = slow != 0;
    if (!woken_put(&at, &m.f[i])) abort();
  }
  fiber_ready(&m.f[40]);
  int32_t between = 0;
  for (int32_t row = 0; row < 11;) {
    fiber *f = sched_next(m.s, are_long);
    if (!f) f = ready_take(m.s, 1);
    if (f == &m.f[40]) {
      if (++row <= 10) between = *front = 0;
      fiber_ready(f);
    } else {
      if (f->led) ++*front;
      else between++;
      f->is_long = slow != 0;
      if (!woken_put(&at, f)) abort();
    }
  }
  model_over(m);
  return between;
}
/* One that takes long each time and two that wake each other, all through the ring. So many turns these two have for each of its. */
int32_t pion_aio_test_gives_way(int32_t are_long, int32_t fewer);
int32_t pion_aio_test_gives_way(int32_t are_long, int32_t fewer) {
  model m = model_new(3);
  io_t io = {0};
  static seat at;
  memset(&at, 0, sizeof at);
  at.io = &io;
  at.on = m.s;
  m.s->seats = &at;
  m.s->fewer = m.s->nled = fewer;
  int32_t between = 0;
  for (int32_t i = 0, had = 0; had < 11;) { /* 2: the one that takes long */
    if (i == 2) m.f[2].is_long = 1;
    if (!woken_put(&at, &m.f[i == 2 ? 2 : i ^ 1]) || (!had && !i && !woken_put(&at, &m.f[2]))) abort();
    fiber *f = sched_next(m.s, are_long);
    if (!f) abort();
    i = (int32_t)(f - m.f);
    if (i < 2) between++;
    else if (++had < 11) between = 0;
  }
  model_over(m);
  return between;
}
static fiber *line_leave(sched *s, int32_t n);
/* All that lies in a ring has its place behind those in front of the line and none beyond the end of the line, and whoever was laid there later has none before anybody else there. */
static int places_right(const sched *s) {
  uint32_t first;
  line_unled(s, &first);
  for (const seat *v = s->seats; v; v = v->beside)
    for (int k = 0; k < 2; k++) {
      uint32_t least = first;
      for (uint32_t h = atomic_load(&v->head[k]), t = atomic_load(&v->tail[k]); h != t; h++) {
        const uint32_t place = v->stood[k][h % WOKEN].place;
        if ((int32_t)(place - least) < 0 || (int32_t)(s->place + (uint32_t)s->nready - place) < 0) return 0;
        least = place;
      }
    }
  return 1;
}
/* `steps` at random of a thread with a line and with seats in two Ios. Tasks come into the line or in front of it, into the hand or
 * into a ring, some because others wait for them (`fiber_soon`), and some took long the last time. Others go to another thread, out of
 * the line or out of a ring, or the running task gives its turn. In between somebody has a turn, and that has to be whoever is due by
 * when each of them came: 0, or the line of what was wrong. */
int32_t pion_aio_test_ring_places(uint64_t seed, int32_t steps);
int32_t pion_aio_test_ring_places(uint64_t seed, int32_t steps) {
  enum { ALL = 1000, GONE = 0, HAND, LINE, FRONT, RING }; /* more than a ring has room for */
  typedef struct { int32_t in, slow; int64_t came; } place_of;
  model m = model_new(ALL);
  sched *s = m.s;
  fiber *f = m.f;
  place_of *at = calloc(ALL, sizeof *at);
  io_t io[2] = {0};
  static seat v[2];
  group g = {.root = &v[0]};
  task t[2] = {{.io = &io[0], .in = &g}, {.io = &io[1], .in = &g}};
  int64_t came = 0;
  int32_t bad = 0, are_long = 0, busy = 8, often = 0, gives = 0, begun[2] = {0};
  if (!at) abort();
  memset(v, 0, sizeof v);
  s->seats = v;
  v[0].beside = &v[1];
  s->lap.io = &io[0];
  s->lap.to = &v[0];
  for (int k = 0; k < 2; k++) { v[k].io = &io[k]; v[k].on = s; }
  for (int32_t i = 0; i < ALL; i++) { f[i].of = &t[i & 1]; f[i].as = 1; f[i].roams = i % 3 != 0; }
  const uint32_t from = (uint32_t)(-steps / 64); /* all that is counted goes past the last number soon, and is 0 again */
  s->place = s->laid = from;
  for (int k = 0; k < 4; k++) { atomic_store(&v[k / 2].head[k & 1], from); atomic_store(&v[k / 2].tail[k & 1], from); }
#define HOLDS(what) do { if (!(what)) { bad = __LINE__; goto out; } } while (0)
#define NEXT(k) ((int32_t)(((seed = seed * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407)) >> 33) % (uint64_t)(k)))
  for (int32_t step = 0; step < steps; step++) {
    HOLDS(places_right(s));
    int32_t what = NEXT(16), i = NEXT(ALL), how = NEXT(9);
    if (NEXT(500) == 0) { busy = 2 + NEXT(12); often = NEXT(4) == 0; }
    if (NEXT(40) == 0) are_long = NEXT(2);
    if (NEXT(20) == 0) s->fewer = (int32_t[]){0, 0, 20, IN_A_ROW - 1, IN_A_ROW}[NEXT(5)];
    if (NEXT(10) == 0) s->owes = NEXT(3) == 0;
    if (NEXT(20) == 0) s->slow = NEXT(3) == 0;
    if (NEXT(20) == 0) s->doubts = NEXT(4);
    if (often && NEXT(50) == 0) gives = 1; /* nobody comes until nobody stands in line, then some into the rings or the hand, and the running task gives its turn */
    if (gives && !s->ready && NEXT(4) != 0) { what = busy; how = 4 + how % 4; }
    else if (gives) what = s->ready ? -1 : -2;
    if (what >= busy) { /* one more can go on */
      for (int32_t k = 0; at[i].in != GONE && k < ALL; k++) i = i + 1 < ALL ? i + 1 : 0;
      if (at[i].in != GONE) continue;
      at[i] = (place_of){.in = HAND, .slow = NEXT(3) == 0, .came = came += 2};
      f[i].is_long = (int8_t)at[i].slow;
      f[i].awaited = how == 8;
      if (how == 8) {
        int front = !s->ready || s->nled < IN_A_ROW || !(s->cur->led || s->ready->led); /* behind this very turn, if that is one of the line's and nobody goes there yet */
        fiber_soon(s, &f[i]);
        HOLDS((s->ready == &f[i]) == front);
      } else if (how == 0) fiber_first(s, &f[i]);
      else if (how < 3) fiber_ready(&f[i]);
      else if (how < 5 && !soon_of(s)) { atomic_store(&s->soon, &f[i]); continue; }
      else seats_told(woken_lay(s, &f[i], 0));
      at[i].in = !f[i].queued ? RING : f[i].led ? FRONT : LINE;
      continue;
    }
    if (what == 0 && NEXT(4) == 0) { /* another thread takes half of a ring, of those that take long if there are any */
      fiber *half[WOKEN];
      int32_t n = woken_half(&v[i & 1], half), slow = n && at[half[0] - f].slow;
      while (n-- > 0) { HOLDS(at[half[n] - f].in == RING && !at[half[n] - f].slow == !slow); at[half[n] - f].in = GONE; }
      for (int32_t k = i & 1; k < ALL; k += 2) HOLDS(slow || at[k].in != RING || !at[k].slow);
      continue;
    }
    if (what == 1 && NEXT(4) == 0) { /* some of the line go to another thread */
      for (fiber *x = line_leave(s, 1 + NEXT(5)); x; x = x->next) { HOLDS(at[x - f].in == LINE || at[x - f].in == FRONT); at[x - f].in = GONE; }
      continue;
    }
    if (what == -2 || (what == 2 && NEXT(4) == 0)) { /* with nobody in line all in the rings come behind the running task, but for the first one if nobody lies in the hand */
      gives = 0;
      for (int32_t k = 0; at[i].in != GONE && k < ALL; k++) i = i + 1 < ALL ? i + 1 : 0;
      if (at[i].in != GONE) continue;
      place_of *first = NULL;
      for (int32_t k = 0; k < ALL; k++) if (at[k].in == RING && (!first || at[k].came < first->came)) first = &at[k];
      if (s->ready || s->slow || are_long || s->fewer >= IN_A_ROW || (first && first->slow)) first = NULL;
      const fiber *had = s->ready, *held = soon_of(s);
      UNASK(s, are_long ? LONG_TURNS : 0);
      line_begins(s);
      HOLDS(s->ready == (first && !held ? &f[first - at] : had) && soon_of(s) == held && (!first || held || s->odd));
      at[i] = (place_of){.in = LINE, .came = first ? first->came + (held ? -1 : 1) : (came += 2)};
      f[i].is_long = f[i].awaited = 0;
      if (first) begun[held != NULL]++;
      if (first && !held) first->in = LINE;
      fiber_ready(&f[i]);
      continue;
    }
    if (how == 0 && s->ready && !soon_of(s)) { /* the first one in line has it at once, as behind a sleep */
      ready_await(s);
      fiber *x = ready_take(s, 1);
      at[x - f].in = GONE;
      s->cur->led = x->led;
      continue;
    }
    /* Somebody has a turn. */
    int32_t nled = s->nled, odd = s->odd, doubts = s->doubts, known = NEXT(3) == 0; /* the turn before was measured, and so when this one begins */
    int64_t owes = s->owes;
    UNASK(s, 0);
    SWITCHED(s);
    if (known) { s->turn_at = s->switches + 1; s->turn_from = 1; }
    const fiber *called = s->ready && s->ready->led && s->ready->awaited && !(are_long && owes) ? s->ready : NULL;
    fiber *held = soon_of(s), *x = sched_next(s, are_long);
    HOLDS(!called || s->ready == called); /* others wait for that one and nothing is owed: so it goes on now, also if it took long before it began to wait */
    if (held) { at[held - f].in = held->queued ? LINE : RING; at[held - f].came = came += 2; }
    int32_t before = 0;
    for (const fiber *y = s->ready; y; y = y->next) {
      HOLDS(!y->awaited || before < 2); /* one of the line at most comes before whoever others wait for */
      before += !y->led;
      if (at[y - f].in == FRONT && !y->led) { at[y - f].in = LINE; at[y - f].came = came += 2; } /* who had a place in front may stand at the end by now */
    }
    int64_t line = INT64_MAX;
    const fiber *first = NULL, *quick = NULL; /* of those in the rings */
    for (int32_t k = 0; k < ALL; k++) {
      if (at[k].in == LINE && at[k].came < line) line = at[k].came;
      if (at[k].in == RING && (!first || at[k].came < at[first - f].came)) first = &f[k];
      if (at[k].in == RING && !at[k].slow && (!quick || at[k].came < at[quick - f].came)) quick = &f[k];
    }
    int may = nled < IN_A_ROW && !(are_long && owes), front = are_long ? may : s->fewer < IN_A_ROW && s->ready && odd;
    int due = first && at[first - f].came < line, goes = quick && (front || (due && may));
    HOLDS(x == (s->ready && s->ready->led ? NULL : goes ? quick : due ? first : NULL));
    if (x) {
      HOLDS(x->led == (goes && (x != first || !due)) && s->nled == (x->led ? nled + 1 : s->fewer));
      int doubted = x->led && !x->is_long && doubts, measured = x->is_long || doubted;
      HOLDS(x->is_long == at[x - f].slow && s->doubts == doubts - doubted);
      HOLDS((s->turn_at == s->switches + 1) == (known || measured) && UNASKED(s) == (x->is_long ? LONG_TURNS + TURN - 1 : doubted ? TURN - 1 : 0)); /* only one that took long makes this a thread with long turns */
      if (measured) HOLDS(known ? s->turn_from == 1 && s->owes == owes : s->turn_from == turns_now() && !s->owes && s->due == s->ncalled);
    } else if (s->ready) {
      x = ready_take(s, 1);
      HOLDS(at[x - f].in == FRONT || at[x - f].came == line);
    } else HOLDS(!first);
    if (x) { at[x - f].in = GONE; s->cur->led = x->led; }
  }
  if (getenv("SHOW")) fprintf(stderr, "places: %d turns were given with nobody in line, %d more with one in the hand\n", begun[0], begun[1]);
  HOLDS(s->place < from && s->laid < from);
  for (int k = 0; k < 4; k++) HOLDS(atomic_load(&v[k / 2].head[k & 1]) < from);
out:
#undef NEXT
#undef HOLDS
  free(at);
  model_over(m);
  return bad;
}
/* The same for a thread whose tasks are far apart, so that it has crews, by the clock of the tests: `steps` turns of `n` tasks with a crew of `crew`, when nobody should stand in the long line for longer
 * than `round`. Each waits for the system or for another one. Whoever can go on again comes into a line, into the hand or into the ring. Some are new, and now and then another thread takes some of the line
 * or half of the ring, or some come from there, with what they had counted at that one. Everybody is at one place at a time, each place has its number, and all have their turn: 0, or the line of what was wrong.
 * `crewed`: so many of the turns were a crew's thread's. `most`: so long one waited for its turn at most, ns. */
static fiber *news_leave(sched *s, int32_t n);
static int may_leave(const sched *s, const fiber *f, const io_t *io);
static int one_may_go(const sched *s, const io_t *io, const seat *to);
int32_t pion_aio_test_ring_crews(uint64_t seed, int32_t n, int32_t crew, int64_t round, int32_t steps, int32_t *crewed, int64_t *most);
int32_t pion_aio_test_ring_crews(uint64_t seed, int32_t n, int32_t crew, int64_t round, int32_t steps, int32_t *crewed, int64_t *most) {
  enum { GONE, WAITS, LINE, RING, HAND, TURN_MOST = 8000 };
  typedef struct { int32_t in, seen; int64_t from; } place_of;
  model m = model_new(n);
  sched *s = m.s;
  fiber *f = m.f;
  place_of *at = calloc((size_t)n, sizeof *at);
  static seat v;
  static task new_one;
  io_t io = {0};
  group g = {.root = &v};
  task t = {.io = &io, .in = &g};
  int32_t bad = 0, lines = 0, asked = 0, turns = 0, back = 50, news = 50, wakes = 50, comes = 0, leaves = 0, tells = 1, gives = 0, turn = 2000, passed = 0;
  const int32_t was_crew = atomic_load(&g_crew), was_far = atomic_load(&g_far);
  const int64_t was_round = atomic_load(&g_round), was_stay = atomic_load(&g_stay);
  if (!at) abort();
  memset(&v, 0, sizeof v);
  v.io = &io;
  v.on = s;
  s->seats = &v;
  s->lap.to = &v;
  s->lap.io = &io;
  pthread_mutex_init(&s->mu, NULL);
  atomic_store(&g_crew, crew);
  atomic_store(&g_far, 1);
  atomic_store(&g_round, round);
  atomic_store(&g_stay, round / 2);
  s->place = s->laid = (uint32_t)(-steps / 64); /* all that is counted goes past the last number soon, and is 0 again */
#define HOLDS(what) do { if (!(what)) { bad = __LINE__; goto out; } } while (0)
#define NEXT(k) ((int32_t)(((seed = seed * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407)) >> 33) % (uint64_t)(k)))
  /* Where `i` came to, and since when it can go on. */
#define CAN_GO(i) do { at[i].in = f[i].queued ? LINE : soon_of(s) == &f[i] ? HAND : RING; at[i].from = t_clock; } while (0)
  for (int32_t i = 0; i < n; i++) { f[i].of = &t; f[i].as = 1; f[i].roams = 2; at[i].in = WAITS; }
  for (int32_t step = 1; step <= steps; step++) {
    if (NEXT(1000) == 0) { /* another kind of program */
      static const int32_t of[] = {0, 3, 50, 97, 100};
      back = 1 + NEXT(100);
      news = of[NEXT(5)];
      wakes = of[NEXT(5)];
      comes = NEXT(3) ? 0 : NEXT(20);
      leaves = NEXT(3) ? 0 : NEXT(20);
      gives = of[NEXT(5)];
      tells = NEXT(4) != 0;
      turn = 200 + NEXT(TURN_MOST - 200);
      for (int32_t i = 0, doors = NEXT(3) ? 0 : NEXT(4); i < n; i++) f[i].door = i < doors;
      const int32_t far = NEXT(4);
      atomic_store(&g_far, far == 0 ? 1 : far == 1 ? n / 8 + 1 : far == 2 ? n / 4 + 1 : 1 << 30);
    }
    if (++asked >= TURN || !can_go(s)) { /* the system is asked, or this thread sleeps until there is something */
      asked = 0;
      if (!can_go(s)) { t_clock += NEXT(300000); s->turn_at = 0; }
      s->now = t_clock;
      for (int32_t k = 0, i = NEXT(n); k < n; k++, i = i + 1 < n ? i + 1 : 0)
        if (at[i].in == WAITS && NEXT(100) < back) { fiber_ready(&f[i]); CAN_GO(i); HOLDS(at[i].in == LINE); }
      const int had = s->crewed;
      crews_fed(s, tells);
      if (!had && s->crewed) { /* those that have not begun are no reason for it */
        int32_t begun = 0;
        for (const fiber *x = s->news.first; x; x = x->next) begun += !x->run;
        HOLDS(begun >= crew);
      }
    }
    for (int32_t k = NEXT(100) < comes ? 1 + NEXT(crew) : 0, i = NEXT(n), first = 1; k; k--, i = i + 1 < n ? i + 1 : 0) /* another thread gave some to this one, or this one took them */
      if (at[i].in == GONE) {
        f[i].able = t_clock - NEXT(1000); /* so it was there */
        f[i].until = t_clock + round;
        f[i].more = AGAIN;
        f[i].turn = s->switches;
        f[i].seen = (uint32_t)NEXT(1 << 30);
        f[i].over_at = NEXT(2) ? t_clock - NEXT(round / 6) : 0;
        fiber_arrived(s, &f[i]);
        if (first || !woken_put(&v, &f[i])) fiber_ready(&f[i]);
        first = 0;
        CAN_GO(i);
        HOLDS(!s->crewed || at[i].in != LINE || (!is_hot(s, &f[i]) && !f[i].seen && ((f[i].asked == QUESTION ? s->news : s->back).last == &f[i] || s->doors.last == &f[i])));
      }
    if (NEXT(100) < leaves) { /* and some go there, out of the line or out of the ring */
      fiber *half[WOKEN], *go;
      int32_t k = 0;
      const int had = s->crewed;
      if (NEXT(2)) k = woken_half(&v, half);
      else for (go = had ? news_leave(s, 1 + NEXT(2 * crew)) : line_leave(s, 1 + NEXT(crew)); go; go = go->next) { HOLDS(k < WOKEN && (!had || go->over_at)); half[k++] = go; }
      while (k--) {
        const int32_t i = (int32_t)(half[k] - f);
        HOLDS(at[i].in == LINE || at[i].in == RING);
        here_drop(s, &f[i]);
        at[i].in = GONE;
      }
    }
    if (s->switches >= SHARED_AT(s)) turns_over(s, t_clock);
    int32_t many = 0; /* each of them is at one place */
    if (n < 100 || step % 64 == 0) {
      const line ready = {s->ready, s->ready_last, s->nready}, *of[] = {s->crewed ? &s->news : &ready, &s->crew, &s->back, &s->doors};
      for (int32_t k = 0; k < (s->crewed ? 4 : 1); k++) {
        int32_t had = many;
        for (const fiber *x = of[k]->first, *last = of[k]->last; had + of[k]->n > many; x = x->next) {
          HOLDS(x >= f && x < f + n && at[x - f].in == LINE && at[x - f].seen != step && x->queued);
          at[x - f].seen = step;
          HOLDS(++many < had + of[k]->n || x == last);
        }
      }
      HOLDS(many == s->nready && (!s->crewed || !s->ready));
      for (int k = 0; k < 2; k++)
        for (uint32_t h = atomic_load(&v.head[k]), end = atomic_load(&v.tail[k]); h != end; h++, many++) {
          const fiber *x = atomic_load(&v.woken[k][h % WOKEN]);
          HOLDS(x >= f && x < f + n && at[x - f].in == RING && at[x - f].seen != step && !x->queued);
          at[x - f].seen = step;
        }
      if (soon_of(s)) { HOLDS(at[soon_of(s) - f].in == HAND); many++; }
      for (int32_t i = 0; i < n; i++) many -= at[i].in >= LINE;
      HOLDS(!many && places_right(s));
      for (int k = 0; k < MARKS && s->crewed; k++) HOLDS(s->marks[k].at <= s->gone + s->news.n);
      int may = 0;
      for (const fiber *x = s->crewed ? s->news.first : s->ready; x && !may; x = x->next) may = may_leave(s, x, &io);
      HOLDS(one_may_go(s, &io, NULL) == may);
    }
    if (!can_go(s)) continue;
    /* Somebody has a turn, as in `fiber_some`. */
    const int quick = woken_first(s, 1).v && s->nready && s->fewer < IN_A_ROW;
    fiber *x = s->nled < IN_A_ROW ? soon_take(s) : NULL;
    if (x) s->nled++;
    else {
      fiber *held = soon_of(s);
      x = sched_next(s, 0);
      if (held && held != x) CAN_GO(held - f);
      passed = s->crewed && quick && !x ? passed + 1 : 0;
      HOLDS(passed < 2); /* each other time one that was quick goes in front of the others */
      if (!x) {
        if (!s->ready) ready_await(s);
        x = ready_take(s, 1);
        HOLDS(x->led || s->nled == s->fewer);
      }
      lap_turn(s, x);
    }
    const int32_t i = (int32_t)(x - f);
    HOLDS(i >= 0 && i < n && at[i].in >= LINE && !x->queued);
    if (t_clock - at[i].from > *most) *most = t_clock - at[i].from;
    lines += s->crewed;
    at[i].in = WAITS;
    if (x->run) { s->nnew -= x->brought; x->run = NULL; x->as = 1; x->roams = 2; }
    x->awaited = 0;
    s->cur = x;
    SWITCHED(s);
    turns++;
    t_clock += turn / 2 + NEXT(turn / 2);
    for (int32_t k = NEXT(100) >= wakes ? 0 : NEXT(20) ? 1 : NEXT(2 * crew), j = NEXT(2) && (i ^ 1) < n ? i ^ 1 : NEXT(n); k; k--, j = j + 1 < n ? j + 1 : 0)
      if (at[j].in == WAITS && j != i) { /* two that wake each other, or anybody */
        fiber *held = NULL;
        switch (NEXT(4)) {
        case 0: fiber_first(s, &f[j]); break;
        case 1: f[j].awaited = 1; fiber_soon(s, &f[j]); break;
        case 2: held = soon_of(s); seats_told(soon_put(s, &f[j])); break;
        default: seats_told(woken_lay(s, &f[j], 0));
        }
        CAN_GO(j);
        if (held) at[held - f].in = held->queued ? LINE : RING;
      }
    x->asked = NEXT(100) < news ? QUESTION : NEXT(3) ? 0 : ANSWER;
    for (int32_t k = NEXT(30) ? 0 : NEXT(2 * crew), j = NEXT(n); k; k--, j = j + 1 < n ? j + 1 : 0) /* it has started some, which lie here now */
      if (at[j].in == WAITS && j != i) {
        fiber_give(&f[j], &new_one);
        f[j].of = &t;
        f[j].run = begins_none;
        f[j].brought = 1;
        s->nnew++;
        fiber_ready(&f[j]);
        CAN_GO(j);
      }
    if (NEXT(100) < gives) { /* it goes on by itself, behind the others */
      const int32_t lay = woken_here(s), had = s->crewed;
      line_begins(s);
      HOLDS(!had || woken_here(s) == lay);
      for (int32_t j = 0; j < n; j++) if (at[j].in == RING && f[j].queued) at[j].in = LINE;
      fiber_ready(x);
      CAN_GO(i);
    }
  }
  *crewed = lines;
  HOLDS(turns > steps / 4);
out:
#undef CAN_GO
#undef NEXT
#undef HOLDS
  atomic_store(&g_crew, was_crew);
  atomic_store(&g_far, was_far);
  atomic_store(&g_round, was_round);
  atomic_store(&g_stay, was_stay);
  pthread_mutex_destroy(&s->mu);
  free(at);
  model_over(m);
  return bad;
}
/* One that has not begun stands in line from now on, and the next turn here is the line's: so it comes before whoever is woken from now on. */
void pion_aio_test_ready_next(void);
void pion_aio_test_ready_next(void) {
  CALL(WAITS);
  sched *s = t_sched;
  fresh_begin(s);
  s->odd = 0;
}
/* From here on the one that looks sleeps for so long until its next look (0: as usual). Whoever has nothing to do looks now. */
void pion_aio_test_doze(int64_t ns);
void pion_aio_test_doze(int64_t ns) {
  CALL(WAITS);
  io_t *io = t_sched->seats->io;
  atomic_store(&g_doze, ns);
  mu_lock(&io->lock);
  for (const seat *v = io->seats; v; v = v->next)
    if (atomic_load(&v->idle)) { atomic_store(&v->on->find, 1); sched_poke(v->on); }
  mu_unlock(&io->lock);
}
#ifdef __linux__
/* With seats on io_uring, `takes_at_once` holds and `ring_ask` places `f->turn <= before` before `f->turn > before` within each
 * drained batch of at most `TURN` CQEs, keeping timers, `ring_ops`, and 32-bit head/tail wraparound intact. Returns 0, or the
 * line that failed. */
int32_t pion_aio_test_cores_ring_ask(void);
int32_t pion_aio_test_cores_ring_ask(void) {
  enum { N = 2 * TURN + 2 };
  struct io_uring_cqe events[128];
  int32_t bad = 0;
  for (int kind = 0; kind < 3; kind++) {
    seat at;
    memset(&at, 0, sizeof at);
    model m = model_new(N);
    sched *s = m.s;
    at.on = s;
    s->seats = &at;
    s->armed = 1;
    s->switches = 160;
    s->asked = 95;
    unsigned head = ~0u - 2, tail = head, shown = 0;
    ring *r = &s->r;
    r->fd = 0;
    r->cq_head = &head;
    r->cq_tail = &tail;
    r->cq_mask = 127;
    r->cqes = events;
    r->shown = &shown;
    r->few = 1;
    int count = kind == 0 ? 4 : kind == 1 ? TURN + 1 : N;
    const unsigned start = head;
    for (int i = 0; i < count; i++) {
      fiber *f = &m.f[i];
      f->in_ring = 1;
      f->turn = kind == 0 ? (i & 1 ? 96 - i : 96 + i) : (i == count - 1 ? 95 : 96 + i);
      timer_on(s, f, INT64_C(1000100000) + i);
      s->ring_ops++;
      events[tail++ & 127] = (struct io_uring_cqe){.user_data = (uintptr_t)f, .res = i + 1};
    }
#define HOLDS(what) do { if (!(what)) { bad = __LINE__; goto done; } } while (0)
    HOLDS(takes_at_once(s, m.f) == 1);
    HOLDS(ring_waited(r, 0, (unsigned)count, 95) == (unsigned)(kind == 0 ? 2 : 1));
    int batches = 0;
    while (ring_ready(r)) {
      unsigned old = head;
      ring_ask(s, 0);
      unsigned took = head - old;
      unsigned want = kind == 0 ? 4u : (batches == 0 || (kind == 2 && batches == 1)) ? (unsigned)TURN : (unsigned)(count - batches * TURN);
      HOLDS(took == want && took <= (unsigned)TURN);
      HOLDS((int)(tail - head) == s->ring_ops && s->nready == (int)(head - start));
      batches++;
    }
    HOLDS(batches == (kind == 0 ? 1 : kind == 1 ? 2 : 3));
    HOLDS(s->ring_ops == 0 && !s->timers && s->enters == 0);
    static const int expect[4] = {1, 3, 0, 2};
    int seen = 0, oldest_pos = -1;
    for (fiber *f = s->ready; f; f = f->next) {
      int id = (int)(f - m.f);
      HOLDS(seen < count && id >= 0 && id < count && f->in_ring == 0 && f->queued && f->res == id + 1 && !f->lim.until);
      if (kind == 0) HOLDS(id == expect[seen]);
      if (id == count - 1) oldest_pos = seen;
      seen++;
    }
    HOLDS(seen == count);
    if (kind > 0) HOLDS(oldest_pos == count - 1);
#undef HOLDS
  done:
    model_over(m);
    if (bad) return bad;
  }
  /* Multi-round `r->few = 1` case: hot fibers turn for two full batches advancing `s->asked`, then a long-waiting quiet fiber
   * (`turn = 10 <= before`) arrives behind 20 fresh hot completions in round 3 and is promoted to the head of that batch. */
  {
    enum { M = 3 * TURN + 1 };
    seat at;
    memset(&at, 0, sizeof at);
    model m = model_new(M);
    sched *s = m.s;
    at.on = s;
    s->seats = &at;
    s->armed = 1;
    s->asked = 95;
    unsigned head = ~0u - 5, tail = head, shown = 0;
    ring *r = &s->r;
    r->fd = 0;
    r->cq_head = &head;
    r->cq_tail = &tail;
    r->cq_mask = 127;
    r->cqes = events;
    r->shown = &shown;
    r->few = 1;
    fiber *quiet = &m.f[M - 1];
    quiet->in_ring = 1;
    quiet->turn = 10;
    timer_on(s, quiet, INT64_C(1000100999));
    s->ring_ops++;
#define HOLDS(what) do { if (!(what)) { bad = __LINE__; goto done2; } } while (0)
    for (int rnd = 0; rnd < 2; rnd++) {
      s->switches = 160 + rnd * 60;
      for (int i = 0; i < TURN; i++) {
        int id = rnd * TURN + i;
        fiber *f = &m.f[id];
        f->in_ring = 1;
        f->turn = (rnd == 0 ? 120 : 161) + i;
        timer_on(s, f, INT64_C(1000100000) + id);
        s->ring_ops++;
        events[tail++ & 127] = (struct io_uring_cqe){.user_data = (uintptr_t)f, .res = id + 1};
      }
      ring_ask(s, 0);
      HOLDS(s->nready == (rnd + 1) * TURN && s->ring_ops == 1);
    }
    s->switches = 280;
    for (int i = 0; i < 20; i++) {
      int id = 2 * TURN + i;
      fiber *f = &m.f[id];
      f->in_ring = 1;
      f->turn = 240 + i;
      timer_on(s, f, INT64_C(1000100000) + id);
      s->ring_ops++;
      events[tail++ & 127] = (struct io_uring_cqe){.user_data = (uintptr_t)f, .res = id + 1};
    }
    events[tail++ & 127] = (struct io_uring_cqe){.user_data = (uintptr_t)quiet, .res = M};
    for (int i = 20; i < TURN - 1; i++) {
      int id = 2 * TURN + i;
      fiber *f = &m.f[id];
      f->in_ring = 1;
      f->turn = 240 + i;
      timer_on(s, f, INT64_C(1000100000) + id);
      s->ring_ops++;
      events[tail++ & 127] = (struct io_uring_cqe){.user_data = (uintptr_t)f, .res = id + 1};
    }
    HOLDS(ring_waited(r, 0, (unsigned)TURN, 220) == 1);
    ring_ask(s, 0);
    HOLDS(s->ring_ops == 0 && !s->timers && s->enters == 0 && s->nready == 3 * TURN);
    int idx = 0;
    for (fiber *f = s->ready; f; f = f->next, idx++) {
      int id = (int)(f - m.f);
      HOLDS(f->in_ring == 0 && f->queued && f->res == id + 1 && !f->lim.until);
      if (idx == 2 * TURN) HOLDS(f == quiet);
      else if (idx > 2 * TURN) HOLDS(id == 2 * TURN + (idx - 2 * TURN - 1));
    }
    HOLDS(idx == 3 * TURN);
#undef HOLDS
  done2:
    model_over(m);
  }
  return bad;
}
#endif
