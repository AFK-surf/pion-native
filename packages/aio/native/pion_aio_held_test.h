/* A task that keeps its thread for itself: it computes, or it goes round until something is so, and calls nothing. With threads the
 * system gives everybody a turn all the same, so whatever ends there has to end with `Fibers` too, and nobody else may be late for
 * long. A part of `pion_aio_test.c`.
 * The library sees such a thread at the second look, 20 ms each, and another one takes over what waits there. So 40 ms, and some for the
 * rest: that much a good round has, on a machine that has time. On a slow one only that is told apart from a wait to the end. */
#ifdef PION_AIO_SLOW
enum { HELD_FOR = 800000, HELD_LATE = 400000 }; /* us */
#else
enum { HELD_FOR = 200000, HELD_LATE = 50000 };
#endif
static struct { _Atomic int set, over, begun; int64_t opener; } g_alone;
/* As `Auto` has it by default on Linux and macOS, or as PION_AIO_TASKS=fibers on Windows, or with a thread for each task. */
static int64_t held_open(int32_t cores) {
  int32_t had = g_cores;
  g_cores = cores;
#ifdef _WIN32
  say_tasks(g_mode == PION_AIO_FIBERS ? "fibers" : NULL);
#else
  say_tasks(NULL);
#endif
  int64_t io = pion_aio_open(g_mode == PION_AIO_FIBERS ? PION_AIO_AUTO : g_mode, 1000);
#ifdef _WIN32
  say_tasks(NULL);
#endif
  g_cores = had;
  CHECK(io > 0);
  IS(pion_aio_backend(io), g_mode);
  g_alone.opener = this_thread();
  atomic_store(&g_alone.set, 0);
  atomic_store(&g_alone.over, 0);
  return io;
}
/* Until this one has its thread for itself. */
static void until_alone(void) {
  UNTIL(g_mode != PION_AIO_FIBERS || pion_aio_test_alone());
}
/* A task has the thread for so long, in a call that the library knows nothing of. It goes by the clock, so to it that is as if the task computed, and all the
 * others have the processor meanwhile. */
static void has_thread(int64_t us) { if (us) usleep((uint32_t)us); }
/* ---- One that goes round until another one has done something ---- */
static void keeps_round(fjob *j) {
  if (j->a) IS(pion_aio_sleep(j->io, j->a), 0); /* so that the other one waits already */
  if (!j->nth) while (!atomic_load(&g_alone.set)) {}
  UNTIL(atomic_load(&g_alone.set));
}
/* What the other one waits for before it does that. Behind `FREELY` it may go on only at the thread where it is by then: it said so, it
 * has a `Mutex`, or a `Batch`. `OPENER`: that is who opened the group, before it comes to its end. */
enum { NOT_BEGUN, ASLEEP, AT_A_SOCKET, AT_A_CHANNEL, FREELY, SAID_SO, HAS_A_MUTEX, HAS_A_BATCH, OPENER };
static void sets_it(fjob *j) {
  char b;
  int64_t v, at = 0;
  if (j->nth == SAID_SO) pion_aio_stay(1);
  if (j->nth == HAS_A_MUTEX) __wrap_pion_mutex_lock(j->m);
  if (j->nth == HAS_A_BATCH) CHECK((at = pion_aio_batch_open(j->io, 4, 64)) > 0);
  int64_t me = this_thread(); /* only now: should the system hold this thread up before that, the task goes on at another one */
  switch (j->nth) {
    case ASLEEP: case SAID_SO: case HAS_A_MUTEX: case HAS_A_BATCH: IS(pion_aio_sleep(j->io, 30), 0); break;
    case AT_A_SOCKET: IS(pion_aio_recv(j->io, j->a, &b, 1, -1), 1); break;
    case AT_A_CHANNEL: case OPENER: IS(__wrap_pion_chan_recv(j->in, &v), 1); break;
    default: break;
  }
  if (j->nth > FREELY) CHECK(me == this_thread());
  if (j->nth == SAID_SO) pion_aio_stay(-1);
  if (j->nth == HAS_A_MUTEX) __wrap_pion_mutex_unlock(j->m);
  if (at) pion_aio_batch_close(at);
  atomic_store(&g_alone.set, 1);
  IS(pion_aio_sleep(j->io, 1), 0); /* and goes on as ever */
#ifdef _WIN32
  IS(GetThreadPriority(GetCurrentThread()), THREAD_PRIORITY_NORMAL); /* whoever came for it went before all others until then */
#endif
}
/* What the one waits for that the others go round for comes from outside, from a thread that has no tasks. */
static void *comes_from_outside(void *p) {
  fjob *j = p;
  usleep(60000);
  if (j->nth == AT_A_SOCKET) CHECK(put((int)j->a, "x", 1) == 1);
  if (j->in) IS(__wrap_pion_chan_send(j->in, 1), 1);
  return NULL;
}
static void test_held_round(int32_t cores, int n, int way) {
  int64_t io = held_open(cores), l = 0, c = 0;
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
  fjob j[9], sets = {.f = sets_it, .io = io, .nth = way, .m = &m}, out = {.nth = way};
  pthread_t t;
  int fd = -1;
  if (way == AT_A_SOCKET) { l = pion_aio_listen(io, "127.0.0.1", 9, 0); sets.a = c = pair(io, l, &fd); out.a = fd; }
  if (way == AT_A_CHANNEL || way == OPENER) sets.in = out.in = CHAN(1);
  IS(pion_aio_group_enter(io), 0);
  if (way != NOT_BEGUN && way != OPENER) fgo(&sets);
  for (int i = 0; i < n; i++) { j[i] = (fjob){.f = keeps_round, .io = io, .a = way != NOT_BEGUN && way != OPENER, .nth = i}; fgo(&j[i]); }
  if (way == NOT_BEGUN) fgo(&sets);
  CHECK(!pthread_create(&t, NULL, comes_from_outside, &out));
  if (way == OPENER) sets_it(&sets);
  pion_aio_group_exit();
  CHECK(!pthread_join(t, NULL));
  if (l) { pion_aio_close(io, c); pion_aio_close(io, l); hang_up(fd); }
  if (sets.in) pion_rc_dec(sets.in);
  IS(pion_aio_shutdown(io), 0);
}
/* ---- One that computes for long among many that sleep shortly again and again ---- */
static void sleeps_short(fjob *j) {
  while (!atomic_load(&g_alone.over)) {
    int64_t from = now_us();
    IS(pion_aio_sleep(j->io, j->a), 0);
    int64_t late = now_us() - from - j->a * 1000;
    if (late > j->got) j->got = late;
  }
}
static void keeps_it_long(fjob *j) {
  IS(pion_aio_sleep(j->io, 20), 0);
  if (TIMES(1, 0)) works(HELD_FOR);
  else usleep(HELD_FOR); /* four times as long: that would be much of what the machine has for all the others */
  IS(pion_aio_sleep(j->io, 20), 0);
  atomic_store(&g_alone.over, 1);
}
static void test_held_late(int32_t cores) {
  static fjob j[100];
  /* Without `Fibers` each of them is a thread of the system. A hundred of those that wake up every millisecond keep several processors busy, and on a machine
   * that has no time they make each other late, round after round. */
  const int threads = g_mode == PION_AIO_THREADS, n = threads ? 20 : 100;
  int64_t io = held_open(cores);
  for (int round = 0, good = 0; !good; round++) { /* no machine is so quick that all go well */
    fjob one = {.f = keeps_it_long, .io = io};
    int64_t worst = 0;
    int many = 0;
    atomic_store(&g_alone.over, 0);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < n; i++) { j[i] = (fjob){.f = sleeps_short, .io = io, .a = threads ? 5 : TIMES(1, 5)}; fgo(&j[i]); }
    fgo(&one);
    pion_aio_group_exit();
    for (int i = 0; i < n; i++) { many += j[i].got > HELD_LATE; if (j[i].got > worst) worst = j[i].got; }
    good = !many;
    if (getenv("SHOW")) fprintf(stderr, "%d cores: %d of %d were more than %d ms late, the worst %lld ms\n",
                                cores, many, n, HELD_LATE / 1000, (long long)(worst / 1000));
    SAY_WHY(round == 10, "%d of %d were more than %d ms late, the worst %lld ms\n", many, n, HELD_LATE / 1000, (long long)(worst / 1000));
  }
  IS(pion_aio_shutdown(io), 0);
}
/* ---- What a thread does until the system has stopped it ---- */
/* Whoever has the others stopped (`all_halt`) has said before what it is about, and looks behind that for what they did meanwhile. A processor seldom
 * keeps that back for so long. So here one that there is not does it at that very moment (`gap(31)`), and it goes wrong each time that nobody is
 * stopped, or too early, or that somebody looked before. */
static struct { _Atomic int64_t by; int does, was, halts; } g_halt;
static void as_it_halts(int32_t at) {
  if (at != 31 || this_thread() != atomic_load(&g_halt.by)) return; /* the thread that looks after the others stops them, too */
  if (g_halt.halts++) return;
  g_halt.was = pion_aio_test_gate_is();
  if (g_halt.does >= 0) pion_aio_test_gate_set(g_halt.does);
}
static void test_held_gate(void) {
  enum { OUTSIDE, INSIDE, LATE /* it has found out, and is about to wait for the lock */, SHUT = 8, NOTHING = -1 };
  static const struct { int8_t words, is, does, yes, then, halts; } t[] = {
      {1, OUTSIDE, NOTHING, 1, SHUT, 1},
      {1, OUTSIDE, INSIDE, 0, INSIDE, 1},   /* it came in without having seen that, and wrote over it, */
      {1, OUTSIDE, OUTSIDE, 0, OUTSIDE, 1}, /* and may be outside again by now */
      {1, OUTSIDE, SHUT + LATE, 1, SHUT + LATE, 1},
      {1, INSIDE, NOTHING, 0, INSIDE, 0},
      {1, SHUT, NOTHING, 1, SHUT, 0}, /* since an earlier look */
      {1, SHUT + LATE, NOTHING, 1, SHUT + LATE, 0},
      {2, OUTSIDE, NOTHING, 1, SHUT, 2},
      {2, OUTSIDE, SHUT + INSIDE, 0, SHUT + INSIDE, 1},
      {2, OUTSIDE, SHUT + LATE, 1, SHUT + LATE, 2},
      {2, INSIDE, NOTHING, 0, SHUT + INSIDE, 1}, /* it finds out when it comes the next time */
      {2, INSIDE, SHUT, 1, SHUT, 2},
      {2, SHUT, NOTHING, 1, SHUT, 1},
      {2, SHUT + LATE, NOTHING, 1, SHUT + LATE, 1},
      {2, SHUT + INSIDE, NOTHING, 0, SHUT + INSIDE, 0},
      {0, OUTSIDE, NOTHING, 1, SHUT, 0},
      {0, INSIDE, NOTHING, 0, INSIDE, 0},
      {0, SHUT, NOTHING, 1, SHUT, 0},
      {0, SHUT + LATE, NOTHING, 1, SHUT + LATE, 0},
  };
  int words = pion_aio_test_gate_words();
  if (words && !pion_aio_test_halts()) return; /* nobody takes over there */
  atomic_store(&g_halt.by, this_thread());
  pion_aio_test_gap(as_it_halts);
  for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
    if (t[i].words != words) continue;
    pion_aio_test_gate_set(t[i].is);
    g_halt.does = t[i].does;
    g_halt.halts = 0;
    g_halt.was = SHUT;
    IS(pion_aio_test_gate_shut(), t[i].yes);
    IS(pion_aio_test_gate_is(), t[i].then);
    IS(g_halt.halts, t[i].halts);
    CHECK(g_halt.was & SHUT);
  }
  pion_aio_test_gap(NULL);
}
/* One is about to take what another thread has in its hand, and that one goes on with it itself. Behind that it looks whether somebody wants it, so that has to stand there. */
static void takes_it_itself(int32_t at) {
  if (at == 31 && this_thread() == atomic_load(&g_halt.by)) CHECK(pion_aio_test_hand(1));
}
static void test_held_hand(void) {
  if (!pion_aio_test_halts()) return;
  IS(pion_aio_test_hand(0), 1 + 2);
  atomic_store(&g_halt.by, this_thread());
  pion_aio_test_gap(takes_it_itself);
  IS(pion_aio_test_hand(0), 0);
  pion_aio_test_gap(NULL);
}
/* ---- A crowd: each waits in C until all of them have begun ---- */
/* So a thread has to come for each, one after the other. Looked for as seldom as one alone is, that would take 40 ms each. */
enum { HELD_CROWD = 60 };
#define CROWD_LATE 2000000 /* us; where these looks never come sooner no round took less than 2.4 s, and on a busy machine many take more than one */
static void waits_for_crowd(fjob *j) {
  (void)j;
  atomic_fetch_add(&g_alone.begun, 1);
  while (atomic_load(&g_alone.begun) < HELD_CROWD) usleep(1000);
}
static void test_held_crowd(int32_t cores) {
  int64_t io = held_open(cores);
  for (int round = 0, good = 0; !good; round++) {
    fjob j[HELD_CROWD];
    atomic_store(&g_alone.begun, 0);
    int64_t from = now_us();
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < HELD_CROWD; i++) { j[i] = (fjob){.f = waits_for_crowd, .io = io}; fgo(&j[i]); }
    pion_aio_group_exit();
    int64_t took = now_us() - from;
#ifdef PION_AIO_SLOW /* how long it takes for real says something of a quick build alone */
    good = 1;
#else
    good = took < CROWD_LATE;
#endif
    if (getenv("SHOW")) fprintf(stderr, "%d cores: %d that wait for each other took %lld ms\n", cores, HELD_CROWD, (long long)(took / 1000));
    SAY_WHY(round == 10, "%d that wait for each other took %lld ms\n", HELD_CROWD, (long long)(took / 1000));
  }
  IS(pion_aio_shutdown(io), 0);
}
/* ---- One that is canceled ---- */
/* While it is held: then its next wait says so. Or while it is bound to its thread and waits: at once, whatever it waits for. */
enum { WHILE_HELD, IN_SLEEP, AT_ITS_SOCKET, AT_ITS_CHANNEL, FOR_ITS_GROUP, CANCELS };
static void sleeps_an_hour(fjob *j) { j->got = pion_aio_sleep(j->io, 3600000); }
static void is_canceled(fjob *j) {
  char b;
  int64_t v;
  if (j->nth != WHILE_HELD) pion_aio_stay(1);
  int64_t me = this_thread();
  switch (j->nth) {
    case WHILE_HELD:
      UNTIL(atomic_load(&g_alone.set));
      IS(pion_aio_sleep(j->io, 3600000), PION_AIO_E_CANCELED);
      break;
    case IN_SLEEP: IS(pion_aio_sleep(j->io, 3600000), PION_AIO_E_CANCELED); break;
    case AT_ITS_SOCKET: IS(pion_aio_recv(j->io, j->a, &b, 1, -1), PION_AIO_E_CANCELED); break;
    case AT_ITS_CHANNEL: IS(soft(j->io, j->in, 0, &v), PION_AIO_E_CANCELED); break;
    case FOR_ITS_GROUP: {
      fjob k = {.f = sleeps_an_hour, .io = j->io};
      IS(pion_aio_group_enter(j->io), 0);
      fgo(&k);
      pion_aio_group_exit();
      IS(k.got, PION_AIO_E_CANCELED);
      break;
    }
    default: break;
  }
  if (j->nth == WHILE_HELD) return;
  CHECK(me == this_thread());
  pion_aio_stay(-1);
}
static void cancels_another(fjob *j) {
  IS(pion_aio_sleep(j->io, 10), 0);
  pion_aio_task_cancel(j->a);
  atomic_store(&g_alone.set, 1);
}
static void test_held_canceled(int32_t cores) {
  int64_t io = held_open(cores), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int fd;
  int64_t c = pair(io, l, &fd);
  chan *none = CHAN(1);
  for (int way = 0; way < CANCELS; way++) {
    fjob one = {.f = is_canceled, .io = io, .nth = way, .a = c, .in = none}, other = {.f = cancels_another, .io = io};
    atomic_store(&g_alone.set, 0);
    IS(pion_aio_group_enter(io), 0);
    fgo(&one);
    other.a = one.id;
    fgo(&other);
    pion_aio_group_exit();
  }
  pion_rc_dec(none);
  pion_aio_close(io, c);
  pion_aio_close(io, l);
  hang_up(fd);
  IS(pion_aio_shutdown(io), 0);
}
/* ---- One that is held starts others, and ends ---- */
static void counts_one(fjob *j) {
  IS(pion_aio_sleep(j->io, j->a), 0);
  atomic_fetch_add(&g_alone.begun, 1);
  if (j->a) until_alone(); /* and it is over at that thread */
}
static void has_a_group(fjob *j) {
  fjob k[4];
  until_alone();
  IS(pion_aio_group_enter(j->io), 0);
  for (int i = 0; i < 4; i++) {
    until_alone();
    k[i] = (fjob){.f = counts_one, .io = j->io, .a = i & 1};
    fgo(&k[i]);
  }
  until_alone();
  pion_aio_group_exit();
  atomic_fetch_add(&g_alone.begun, 1);
  until_alone();
}
static void test_held_groups(int32_t cores) {
  int64_t io = held_open(cores);
  fjob j[3];
  atomic_store(&g_alone.begun, 0);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 3; i++) { j[i] = (fjob){.f = has_a_group, .io = io}; fgo(&j[i]); }
  pion_aio_group_exit();
  IS(g_alone.begun, 15);
  IS(pion_aio_shutdown(io), 0);
}
/* ---- What is left of a task ---- */
/* Once its group has heard that a task is gone nobody waits for it any more: the group ends, and maybe its Io. So by then what is left of it has its place, also that of one that
 * kept its thread. All others of its group are through before that one, or the group would be there for them. */
static struct { _Atomic int64_t there; _Atomic int over, early, others; } g_went;
static void looks_who_went(int32_t at) {
  if (at != 37) return;
  if (atomic_load(&g_went.there) != this_thread()) { atomic_store(&g_went.others, 1); return; }
  for (int i = 0; i < 20 && !atomic_load(&g_went.over); i++) usleep(1000);
  atomic_fetch_add(&g_went.early, atomic_load(&g_went.over));
}
static void goes_last(fjob *j) {
  if (j->a) {
    until_alone();
    atomic_store(&g_alone.set, 1);
    UNTIL(atomic_load(&g_went.others));
  }
  atomic_store(&g_went.there, this_thread());
}
static void test_held_left(int alone) {
  int64_t io = held_open(2);
  fjob j[2] = {{.f = goes_last, .io = io, .a = alone}, {.f = waits_until, .io = io, .a = (int64_t)(uintptr_t)&g_alone.set}};
  atomic_store(&g_went.there, 0);
  atomic_store(&g_went.over, 0);
  atomic_store(&g_went.early, 0);
  atomic_store(&g_went.others, 0);
  pion_aio_test_gap(looks_who_went);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i <= alone; i++) fgo(&j[i]);
  pion_aio_group_exit();
  atomic_store(&g_went.over, 1);
  IS(pion_aio_shutdown(io), 0);
  pion_aio_test_gap(NULL);
  IS(atomic_load(&g_went.early), 0);
}
/* ---- Who opens a group ---- */
/* That thread may be one that is known to somebody, so no task ever runs there, and while it computes they go on. */
static void is_elsewhere(fjob *j) {
  for (int i = 0; i < 4; i++) {
    CHECK(g_alone.opener != this_thread());
    IS(pion_aio_sleep(j->io, j->a & i), 0);
  }
  atomic_fetch_add(&g_alone.set, 1);
}
static void test_held_opener(int32_t cores) {
  int64_t io = held_open(cores);
  fjob j[40];
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 40; i++) { j[i] = (fjob){.f = is_elsewhere, .io = io, .a = i}; fgo(&j[i]); }
  UNTIL(atomic_load(&g_alone.set) >= 40);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
}
/* So what it starts lies at the thread that was hired first. That one may sleep, with nothing to do, while all others have more: then it has to be given
 * these. As long as it was left out, whoever looked took one each 5 ms, and a thousand tasks waited for five seconds. In every other round that thread counts as
 * one that gets on with its own, as it does when it was quick until just now.
 * And with nothing to do at any thread that one has to be called, since it goes on with all that lies there. As long as another one was, that took a single
 * task and called the next, and so on for as long as the first one slept: ten thousand that were over at once took up to 230 ms instead of 10. */
enum { OUTSIDE = 3 };
static void meets_outside_start(fjob *j) {
  int64_t v;
  atomic_fetch_add(&g_alone.begun, 1);
  UNTIL(atomic_load(&g_alone.begun) >= OUTSIDE);
  j->got = 1 << HERE(NTH);
  if (j->got > 1) IS(__wrap_pion_chan_recv(j->in, &v), 1);
}
static void begins_where(fjob *j) { j->got = 1 << HERE(NTH); }
static void test_held_started_outside(int beside) { /* 0: the others have nothing to do either */
  int64_t io = held_open(OUTSIDE), at = 0;
  while (at != (1 << OUTSIDE) - 1) { /* each at a thread of its own; if one is held up another one goes on with what lies there */
    fjob j[OUTSIDE], one;
    chan *c = CHAN(OUTSIDE);
    atomic_store(&g_alone.begun, at = 0);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < OUTSIDE; i++) { j[i] = (fjob){.f = meets_outside_start, .io = io, .in = c}; fgo(&j[i]); }
    for (int i = 0; i < OUTSIDE; i++) { UNTIL(j[i].got); at |= j[i].got; }
    if (!beside) for (int i = 0; i < OUTSIDE; i++) if (j[i].got > 1) IS(__wrap_pion_chan_send(c, 1), 1);
    for (int round = 0, there = 0; there < 20 && at == (1 << OUTSIDE) - 1; round++) {
      SAY_WHY(round == 1000, "beside %d: only %d of %d began at the thread that was hired first and had nothing to do\n", beside, there, round);
      UNTIL(pion_aio_test_all_asleep(io));
      pion_aio_test_get_on(round & 1 ? 2 : 0);
      one = (fjob){.f = begins_where, .io = io};
      fgo(&one);
      UNTIL(one.got);
      there += one.got == 1;
    }
    pion_aio_test_get_on(0);
    if (beside) for (int i = 0; i < OUTSIDE; i++) if (j[i].got > 1) IS(__wrap_pion_chan_send(c, 1), 1);
    pion_aio_group_exit();
    pion_rc_dec(c);
  }
  IS(pion_aio_shutdown(io), 0);
}
/* Thousands that are started like that all lie at the thread that was hired first, and it gives each of the others a share of them, not
 * one at a time. So does any other thread with what its tasks start, that one among the others. */
enum { SENDS_MANY = 400 };
static void lets_them_lie(fjob *j) {
  is_at_it(j);
  begins_there(j);
}
static void sends_from_there(fjob *j) {
  j->got = HERE(NTH);
  atomic_store(&((brought *)(uintptr_t)j->a)->at_it, 0);
  if (j->got) shares(j->io, OUTSIDE, 1, MANY_LIE);
}
static void test_held_shares(void) {
  int64_t io = held_open(OUTSIDE);
  all_there(io, OUTSIDE);
  for (int round = 0, good = 0; good < 3; round++) {
    brought w = {0};
    fjob j[SENDS_MANY];
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < SENDS_MANY; i++) {
      j[i] = (fjob){.f = i ? begins_there : lets_them_lie, .io = io, .a = (int64_t)(uintptr_t)&w, .limit = SENDS_MANY};
      fgo(&j[i]);
      if (i) continue;
      UNTIL(atomic_load(&w.at_it));
      pion_aio_test_get_on(1);
    }
    int32_t given = pion_aio_test_given(), gives = pion_aio_test_sends();
    pion_aio_test_share();
    pion_aio_test_get_on(2);
    atomic_store(&w.at_it, 0);
    pion_aio_group_exit();
    good += are_shared(j, SENDS_MANY, OUTSIDE, pion_aio_test_given() - given, pion_aio_test_sends() - gives, round);
  }
  as_usual();
  /* Here nobody takes over. When the system holds that thread up for long between two starts, another one would have all others, and what it starts from then on does not count (`own` in `fresh_add`). */
  pion_aio_test_takes(0);
  for (int64_t nth = 0; !nth;) {
    brought w = {0};
    fjob first = {.f = is_at_it, .io = io, .a = (int64_t)(uintptr_t)&w}, j = first;
    j.f = sends_from_there;
    IS(pion_aio_group_enter(io), 0);
    fgo(&first);
    UNTIL(atomic_load(&w.at_it));
    fgo(&j); /* begins elsewhere, since that one computes */
    pion_aio_group_exit();
    nth = j.got;
  }
  pion_aio_test_takes(1);
  IS(pion_aio_shutdown(io), 0);
}
/* ---- Another thread shuts the Io down, and is through with that before the one with the group leaves it: the threads that ran its
 * tasks are gone by then, and what they had is let go of. */
static void waits_for_the_end(fjob *j) { IS(pion_aio_sleep(j->io, 100000), PION_AIO_E_CANCELED); }
static void test_held_outlived(int32_t cores) {
  int64_t io = held_open(cores);
  fjob j = {.f = waits_for_the_end, .io = io}, late = j;
  pthread_t t;
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  CHECK(!pthread_create(&t, NULL, shuts_soon, &io));
  CHECK(!pthread_join(t, NULL));
  fbegin(io, &late, fjob_run);
  IS(late.id, PION_AIO_E_CLOSED);
  pion_aio_group_exit();
}
/* ---- Whatever tasks do, and at any moment that one is outside another thread takes over ---- */
enum { ANY = 40, TOKENS = 5 };
static struct { int64_t other; chan *tokens; lock m[2]; _Atomic int64_t locked; } g_whatever;
static void takes_a_token(fjob *j, unsigned *x) {
  int64_t v;
  int soft = any(x, 2);
  if (soft) IS(pion_aio_chan_recv(j->io, g_whatever.tokens, &v), 0);
  else if (any(x, 2)) IS(__wrap_pion_chan_recv(g_whatever.tokens, &v), 1);
  else IS(__wrap_pion_chan_recv_timeout(g_whatever.tokens, 3600000, &v), 1);
  works((int)any(x, 50));
  if (any(x, 2)) IS(pion_aio_sleep(j->io, 0), 0);
  if (!soft) IS(__wrap_pion_chan_send(g_whatever.tokens, v), 1);
  else IS(pion_aio_chan_send(j->io, g_whatever.tokens, v), 0);
}
static void anything(fjob *j) {
  unsigned x = (unsigned)j->a * 2654435761u | 1;
  for (int i = 0; i < j->limit; i++) {
    int64_t v;
    char b;
    int64_t me;
    switch (any(&x, 13)) {
      case 0: works((int)any(&x, 300)); break;
      case 1: IS(pion_aio_sleep(j->io, any(&x, 2)), 0); break;
      case 2: case 3: takes_a_token(j, &x); break;
      case 4: { /* whoever locks it has to unlock it */
        lock *m = &g_whatever.m[any(&x, 2)];
        v = __wrap_pion_mutex_lock(m);
        me = this_thread();
        works((int)any(&x, 50));
        if (any(&x, 2)) IS(pion_aio_sleep(j->io, any(&x, 2)), 0);
        if (any(&x, 2)) takes_a_token(j, &x);
        CHECK(me == this_thread());
        __wrap_pion_mutex_set_and_unlock(m, v + 1);
        atomic_fetch_add(&g_whatever.locked, 1);
        break;
      }
      case 5:
        pion_aio_stay(1);
        me = this_thread();
        if (any(&x, 2)) takes_a_token(j, &x);
        works((int)any(&x, 100));
        IS(pion_aio_sleep(j->io, any(&x, 2)), 0);
        CHECK(me == this_thread());
        pion_aio_stay(-1);
        break;
      case 6:
        CHECK((v = pion_aio_batch_open(j->io, 4, 64)) > 0);
        me = this_thread();
        IS(pion_aio_sleep(j->io, any(&x, 2)), 0);
        CHECK(me == this_thread());
        pion_aio_batch_close(v);
        break;
      case 7: { /* tasks of its own, now and then of another Io, for which its thread is a guest */
        fjob k[2];
        int64_t io = any(&x, 3) ? j->io : g_whatever.other;
        if (j->nth) break;
        IS(pion_aio_group_enter(io), 0);
        for (int n = 0; n < 2; n++) {
          k[n] = (fjob){.f = anything, .io = io, .a = any(&x, 1 << 20), .limit = 5, .nth = 1};
          fgo(&k[n]);
          works((int)any(&x, 100));
        }
        pion_aio_group_exit();
        break;
      }
      case 8:
        if (j->nth) break; /* it has no connection */
        v = any(&x, 2);
        if (v) pion_aio_stay(1);
        me = this_thread();
        if (any(&x, 2)) { CHECK(put(j->waits, "x", 1) == 1); IS(pion_aio_recv(j->io, (int64_t)(uintptr_t)j->in, &b, 1, -1), 1); }
        else IS(pion_aio_recv(j->io, (int64_t)(uintptr_t)j->in, &b, 1, 1), PION_AIO_E_TIMED_OUT);
        CHECK(!v || me == this_thread());
        if (v) pion_aio_stay(-1);
        break;
      case 9: case 10: { /* what it has for itself, also in what another thread does for it */
        if (g_mode != PION_AIO_FIBERS) break;
        uint64_t tid = this_tid();
        seen s = {.io = j->io, .v = {OWN_OF(0, own_plain), OWN_OF(1, own_plain), OWN_OF(2, own_counted)}};
        works((int)any(&x, 100));
        if (any(&x, 2)) go_outside(sees_own, &s);
        CHECK(this_tid() == tid && same_own(&s));
        break;
      }
#ifdef __linux__
      case 11: IS(kind_at(j->io, any(&x, 2) ? "/" : "/proc", 1), 1); break; /* the first one it knows from memory */
#endif
      default: IS(pion_aio_check(j->io), 0);
    }
  }
}
static void brings_tokens(fjob *j) { for (int i = 0; i < TOKENS; i++) IS(__wrap_pion_chan_send(j->in, i), 1); }
static void test_held_by_chance(int32_t cores) {
  static fjob j[ANY], sleeps_on[4], brings;
  int64_t io = held_open(cores), l = pion_aio_listen(io, "127.0.0.1", 9, 0), was[3];
  int fd[ANY];
  unsigned x = by_chance();
  CHECK((g_whatever.other = (pion_aio_open)(g_mode, 1000, 2)) > 0);
  int32_t from = pion_aio_test_its_from(1);
  for (int i = 0; i < 2; i++) g_whatever.m[i] = (lock){.mu = PTHREAD_MUTEX_INITIALIZER};
  atomic_store(&g_whatever.locked, 0);
  for (int i = 0; i < ANY; i++) j[i].in = (chan *)(uintptr_t)pair(io, l, &fd[i]);
  for (int i = 0; i < 3; i++) was[i] = pion_aio_test_took(i);
  pion_aio_test_takes(2);
  for (int more = 1; more;) {
    brings = (fjob){.f = brings_tokens, .io = io, .in = g_whatever.tokens = CHAN(TOKENS)}; /* so with one core the thread has it for itself, until one of another Io comes */
    IS(pion_aio_group_enter(io), 0);
    fgo(&brings);
    for (int i = 0; i < 4; i++) { sleeps_on[i] = (fjob){.f = sleeps_an_hour, .io = io}; fgo(&sleeps_on[i]); }
    for (int i = 0; i < ANY; i++) {
      j[i] = (fjob){.f = anything, .io = io, .a = any(&x, 1 << 20), .limit = 20, .in = j[i].in, .waits = fd[i]};
      fgo(&j[i]);
    }
    for (int i = 0; i < 4; i++) { works((int)any(&x, 2000)); pion_aio_task_cancel(sleeps_on[i].id); }
    pion_aio_group_exit();
    for (int i = 0; i < 4; i++) IS(sleeps_on[i].got, PION_AIO_E_CANCELED);
    IS(chan_holds(g_whatever.tokens), TOKENS);
    pion_rc_dec(g_whatever.tokens);
    more = 0;
    for (int i = 0; i < 3 && g_mode == PION_AIO_FIBERS; i++) more |= pion_aio_test_took(i) - was[i] < 100;
  }
  pion_aio_test_takes(1);
  pion_aio_test_its_from(from);
  IS(g_whatever.m[0].v + g_whatever.m[1].v, g_whatever.locked);
  for (int i = 0; i < ANY; i++) { pion_aio_close(io, (int64_t)(uintptr_t)j[i].in); hang_up(fd[i]); }
  pion_aio_close(io, l);
  IS(pion_aio_shutdown(g_whatever.other), 0);
  IS(pion_aio_shutdown(io), 0);
}
/* The same with what other tests do, which look at more. */
static void test_held_at_any_moment(int32_t cores) {
  int64_t io = held_open(cores);
  int32_t from = pion_aio_test_its_from(1); /* with one core a channel is the thread's own at once */
  pion_aio_test_takes(2);
  test_fiber_channels(io);
  test_fiber_cancels(io);
  test_chan_by_chance(io, 1);
  test_lock_by_chance(io);
  pion_aio_test_takes(1);
  pion_aio_test_its_from(from);
  IS(pion_aio_shutdown(io), 0);
}
/* ---- What only `Fibers` have ---- */
/* A task that has one lock and has to wait for another one gives the others of its thread away, and waits as a thread does. But it stands in the same line: one of these others comes behind it,
 * and so does the thread that has just had that lock. */
static lock g_outer;
static void has_both(fjob *j) {
  __wrap_pion_mutex_lock(&g_outer);
  __wrap_pion_mutex_lock(&g_line.m);
  has_line(j->nth);
  UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 2); /* else that thread may come along so late that it is not even in line */
  __wrap_pion_mutex_unlock(&g_line.m);
  __wrap_pion_mutex_unlock(&g_outer);
}
static void has_it_then(fjob *j) { /* once another one waits for it */
  while (!pion_aio_test_lock_line(&g_line.m, NULL, NULL)) IS(pion_aio_sleep(j->io, 1), 0);
  has_it_once(j->nth);
}
static void test_held_lock_line(void) {
  int64_t io = held_open(1), gave = pion_aio_test_took(2);
  fjob more = {.f = has_it_then, .io = io, .nth = 1}, j = {.f = has_both, .io = io, .a = (int64_t)(uintptr_t)&more};
  pthread_t t;
  g_outer = (lock){.mu = PTHREAD_MUTEX_INITIALIZER};
  line_from(0);
  pion_aio_test_lock_times(AN_HOUR, AN_HOUR, -1, AN_HOUR); /* however late one of them comes, nobody else has it meanwhile */
  __wrap_pion_mutex_lock(&g_line.m);
  CHECK(!pthread_create(&t, NULL, task_has_it, &j));
  UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 2);
  IS(pion_aio_test_took(2) - gave, 1);
  __wrap_pion_mutex_unlock(&g_line.m);
  has_it_once(2);
  CHECK(!pthread_join(t, NULL));
  line_was("012");
  IS(pion_aio_shutdown(io), 0);
}
/* Where the system has no thread for those others just then they stay, and it waits among them. It is called, but one of them computes, and the lock is gone again. So it tries once more to give them away
 * before it goes on to wait. */
static void has_both_later(fjob *j) {
  __wrap_pion_mutex_lock(&g_outer);
  pion_aio_test_no_thread();
  has_it_again(j);
  IS(pion_aio_test_alone(), 1);
  __wrap_pion_mutex_unlock(&g_outer);
}
static void busy_there(fjob *j) {
  (void)j;
  sema_post(&g_beyond.begun);
  sema_wait(&g_beyond.goes);
}
static void test_held_lock_later(void) {
  int64_t io = held_open(1), gave = pion_aio_test_took(2);
  fjob more = {.f = busy_there, .io = io}, j = {.f = has_both_later, .io = io, .limit = 1, .a = (int64_t)(uintptr_t)&more};
  pthread_t t;
  g_outer = (lock){.mu = PTHREAD_MUTEX_INITIALIZER};
  line_from(0);
  pion_aio_test_takes(0); /* nobody takes over from the one that computes */
  __wrap_pion_mutex_lock(&g_line.m);
  CHECK(!pthread_create(&t, NULL, task_has_it, &j));
  sema_wait(&g_beyond.begun);
  IS(pion_aio_test_lock_line(&g_line.m, NULL, NULL), 1);
  __wrap_pion_mutex_unlock(&g_line.m);
  __wrap_pion_mutex_lock(&g_line.m);
  IS(pion_aio_test_took(2) - gave, 0);
  sema_post(&g_beyond.goes);
  UNTIL(pion_aio_test_took(2) - gave == 1);
  __wrap_pion_mutex_unlock(&g_line.m);
  CHECK(!pthread_join(t, NULL));
  pion_aio_test_takes(1);
  line_was("0");
  IS(pion_aio_shutdown(io), 0);
}
/* Whoever has a `Mutex` and sets what that guards waits for nothing, and gives nobody away for it. */
static void sets_what_it_has(fjob *j) {
  int64_t gave = pion_aio_test_took(2);
  IS(__wrap_pion_mutex_lock(j->m), 1);
  __wrap_pion_mutex_set(j->m, 2);
  IS(pion_aio_test_took(2), gave);
  CHECK(!pion_aio_test_alone());
  __wrap_pion_mutex_unlock(j->m);
}
static void test_held_sets(void) {
  int64_t io = held_open(1);
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER, .v = 1};
  fjob j[2] = {{.f = sets_what_it_has, .io = io, .m = &m}, {.f = sets_it, .io = io}};
  pion_aio_test_takes(0);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) fgo(&j[i]);
  pion_aio_group_exit();
  IS(m.v, 2);
  pion_aio_test_takes(1);
  IS(pion_aio_shutdown(io), 0);
}
/* The system has no thread once: a later look tries again. And whoever is bound and wants to give the others away keeps them. So does the
 * next one of that kind, which finds the first one among them. */
static void gives_none(fjob *j) {
  int64_t me = this_thread();
  int64_t gave = pion_aio_test_took(2);
  pion_aio_stay(1);
  if (!j->nth) pion_aio_test_no_thread();
  IS(pion_aio_sleep(j->io, j->nth ? 1 : 20), 0);
  IS(pion_aio_test_took(2), gave);
  CHECK(!pion_aio_test_alone() && me == this_thread());
  pion_aio_stay(-1);
}
static void test_held_no_thread(void) {
  int64_t io = held_open(1);
  fjob none[2], round = {.f = keeps_round, .io = io}, sets = {.f = sets_it, .io = io};
  pion_aio_test_takes(0); /* these are only given away: nobody comes for them when the system holds their thread up */
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) { none[i] = (fjob){.f = gives_none, .io = io, .nth = i}; fgo(&none[i]); }
  pion_aio_group_exit();
  pion_aio_test_takes(1);
  pion_aio_test_no_thread();
  IS(pion_aio_group_enter(io), 0);
  fgo(&round);
  fgo(&sets);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
}
/* Of two threads one gives its tasks away, since what runs there is bound and has to wait, and the other one is held up. A thread was called
 * for one of the two and has not come yet, and then the system has none for the other. Whoever comes has to take what it was called for:
 * else nobody goes on with that. `giver`: which of the two that began gives, `last`: the one for whom there is none. */
static struct { _Atomic int came, go; int64_t took, giver, last; } g_called;
static void comes_late_for(int32_t at) {
  if (at == 17) {
    atomic_fetch_add(&g_called.came, 1);
    while (!atomic_load(&g_called.go)) usleep(100);
  } else if (at == 18) {
    atomic_store(&g_called.go, 1);
    while (pion_aio_test_took(0) == g_called.took) usleep(100);
  }
}
static void is_called_for(fjob *j) {
  int64_t v;
  int64_t me = this_thread();
  int last = j->nth == g_called.last;
  atomic_fetch_add(&g_alone.begun, 1);
  UNTIL(atomic_load(&g_alone.begun) >= 2); /* so they are at two threads */
  if (j->nth != g_called.giver) {
    UNTIL(!last || atomic_load(&g_called.came));
    if (last) pion_aio_test_no_thread();
    pion_aio_test_takes(1);
    until_alone();
    IS(__wrap_pion_chan_send(j->in, 1), 1);
    return;
  }
  while (last && !atomic_load(&g_called.came)) IS(pion_aio_sleep(j->io, 1), 0);
  me = this_thread();
  pion_aio_stay(1);
  if (last) pion_aio_test_no_thread();
  IS(__wrap_pion_chan_recv(j->in, &v), 1);
  CHECK(me == this_thread());
  pion_aio_stay(-1);
  IS(pion_aio_sleep(j->io, 1), 0); /* where its others are */
}
static void test_held_called(void) {
  int32_t made;
  chan *c = CHAN(1);
  for (int way = 0; way < 8; way++) {
    int64_t io = held_open(2);
    fjob j[2];
    pion_aio_test_hands(0, &made); /* nobody rests, so that the system is asked for each */
    atomic_store(&g_called.came, 0);
    atomic_store(&g_called.go, 0);
    atomic_store(&g_alone.begun, 0);
    g_called.took = pion_aio_test_took(0);
    g_called.giver = way & 1;
    g_called.last = way >> 1 & 1;
    pion_aio_test_takes(0);
    pion_aio_test_gap(comes_late_for);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = is_called_for, .io = io, .in = c, .nth = i}; fgo(&j[i]); }
    pion_aio_group_exit();
    pion_aio_test_gap(NULL);
    IS(pion_aio_shutdown(io), 0);
  }
  pion_aio_test_hands(-1, &made);
  pion_rc_dec(c);
}
/* Whoever was called for a thread that was held up comes only once that one gave its tasks away and found no thread for them. The bound task that
 * goes on there then gives them away, too, and finds none either, and only now the first one looks what became of its own: that is for the second one
 * to take back, whose they were last. */
static _Atomic int g_failed;
static void fails_twice(int32_t at) {
  if (at == 17) comes_late_for(at);
  if (at != 18) return;
  int first = !atomic_fetch_add(&g_failed, 1);
  atomic_store(&g_called.go, 1);
  if (first) while (atomic_load(&g_failed) < 2) usleep(100);
  else while (!atomic_load(&g_alone.set)) usleep(100);
}
static void gives_too(fjob *j) {
  int first = !atomic_fetch_add(&g_alone.begun, 1);
  int64_t me = this_thread();
  pion_aio_stay(1);
  UNTIL(atomic_load(&g_called.came));
  pion_aio_test_takes(0); /* nobody else comes */
  pion_aio_test_no_thread();
  IS(pion_aio_sleep(j->io, 1), 0);
  CHECK(me == this_thread() && pion_aio_test_alone() == first);
  if (first) atomic_store(&g_alone.set, 1);
  pion_aio_stay(-1);
  IS(pion_aio_sleep(j->io, 1), 0);
  CHECK(!pion_aio_test_alone());
}
static void test_held_called_twice(void) {
  int32_t made;
  int64_t io = held_open(1);
  fjob j[2];
  atomic_store(&g_called.came, 0);
  atomic_store(&g_called.go, 0);
  atomic_store(&g_alone.begun, 0);
  atomic_store(&g_failed, 0);
  pion_aio_test_hands(0, &made);
  pion_aio_test_gap(fails_twice);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = gives_too, .io = io}; fgo(&j[i]); }
  pion_aio_group_exit();
  pion_aio_test_gap(NULL);
  pion_aio_test_takes(1);
  pion_aio_test_hands(-1, &made);
  IS(pion_aio_shutdown(io), 0);
}
/* The task that was held up is over, and all else, before the system is asked for the thread. Whoever shuts the Io down waits for that one all the same. */
static void is_called_late(int32_t at) {
  if (at != 19) return;
  atomic_store(&g_called.came, 1);
  for (int i = 0; i < 200 && !atomic_load(&g_called.go); i++) usleep(100); /* so long the others have to forget it */
  atomic_store(&g_called.came, 2);
}
static void ends_as_called(fjob *j) {
  (void)j;
  UNTIL(atomic_load(&g_called.came));
}
static void test_held_called_late(void) {
  int64_t io = held_open(1);
  fjob j = {.f = ends_as_called, .io = io};
  atomic_store(&g_called.came, 0);
  atomic_store(&g_called.go, 0);
  pion_aio_test_gap(is_called_late);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
  IS(atomic_load(&g_called.came), 2);
  atomic_store(&g_called.go, 1);
  pion_aio_test_gap(NULL);
}
/* What blocks finds no thread, so it runs where its task is. Meanwhile somebody is called for the others there, and when that one comes this
 * task is in the library again: so nobody takes them. */
static void until_called(void *v) {
  (void)v;
  UNTIL(atomic_load(&g_called.came));
}
static void blocks_here(fjob *j) {
  int64_t v = 0;
  void *cell = &v;
  pion_aio_test_no_thread();
  pion_aio_blocking((void *)(uintptr_t)until_called, &cell);
  IS(pion_aio_check(j->io), 0);
  atomic_store(&g_called.go, 1);
  for (int i = 0; i < 20; i++) IS(pion_aio_sleep(j->io, 1), 0);
}
static void test_held_blocking(void) {
  int32_t made;
  int64_t io = held_open(1);
  fjob j = {.f = blocks_here, .io = io};
  atomic_store(&g_called.came, 0);
  atomic_store(&g_called.go, 0);
  g_called.took = -1;
  pion_aio_test_hands(0, &made);
  pion_aio_test_gap(comes_late_for);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_group_exit();
  pion_aio_test_gap(NULL);
  pion_aio_test_hands(-1, &made);
  IS(pion_aio_shutdown(io), 0);
}
/* The system takes its time to close a file, and this task does that by itself, as one does that just lets go of it: that is as with anything else that the library knows nothing of. */
static void is_closed_slowly(int32_t at) { if (at == 38) UNTIL(atomic_load(&g_alone.set)); }
static void lets_go_of_file(fjob *j) {
  for (int way = 0; way < 2; way++) {
    int64_t f = pion_aio_open_file(j->io, g_path, (int32_t)strlen(g_path), 0, 0);
    CHECK(f > 0);
    atomic_store(&g_alone.set, 0);
    if (way) pion_aio_close_file(j->io, f);
    else pion_aio_close(j->io, f);
    CHECK(atomic_load(&g_alone.set));
  }
  atomic_store(&g_alone.over, 1);
}
static void sets_it_again(fjob *j) {
  while (!atomic_load(&g_alone.over)) {
    atomic_store(&g_alone.set, 1);
    IS(pion_aio_sleep(j->io, 1), 0);
  }
}
static void test_held_closes(void) {
  int64_t io = held_open(1);
  fjob j[2] = {{.f = lets_go_of_file, .io = io}, {.f = sets_it_again, .io = io}};
  pion_aio_test_gap(is_closed_slowly);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) fgo(&j[i]);
  pion_aio_group_exit();
  pion_aio_test_gap(NULL);
  IS(pion_aio_shutdown(io), 0);
}
/* The tasks of an Io with one core that a program asks for by name count for their thread. When one of `held_open` opens such a group nothing
 * can leave that thread any more, whether one of them computes or waits while it is bound. The other thread is held up all the while,
 * and those there go on elsewhere: so this one was looked at as often. */
static void keeps_all_here(int64_t io) {
  int64_t me = this_thread();
  int had = atomic_load(&g_alone.over);
  UNTIL(atomic_load(&g_alone.over) >= had + 3);
  CHECK(!pion_aio_test_alone());
  pion_aio_stay(1);
  IS(pion_aio_sleep(io, 1), 0);
  CHECK(!pion_aio_test_alone() && me == this_thread());
  pion_aio_stay(-1);
}
static void counts_for_it(fjob *j) { keeps_all_here(j->io); }
static void stays_beside(fjob *j) {
  int64_t me = this_thread();
  IS(pion_aio_sleep(j->io, 1), 0);
  CHECK(me == this_thread());
}
static void at_two_threads(void) {
  atomic_fetch_add(&g_alone.begun, 1);
  UNTIL(atomic_load(&g_alone.begun) >= 2);
}
static void is_held_again(fjob *j) {
  at_two_threads();
  while (!atomic_load(&g_alone.set)) {
    until_alone();
    atomic_fetch_add(&g_alone.over, 1);
    IS(pion_aio_sleep(j->io, 1), 0);
  }
}
static void opens_by_name(fjob *j) {
  at_two_threads();
  pion_aio_test_takes(1);
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 1);
  CHECK(io > 0);
  fjob k[2] = {{.f = stays_beside, .io = io}, {.f = counts_for_it, .io = io}};
  IS(pion_aio_group_enter(io), 0); /* until here somebody may take over, and then it goes there */
  int64_t me = this_thread();
  fgo(&k[0]);
  keeps_all_here(j->io);
  fgo(&k[1]);
  pion_aio_group_exit();
  CHECK(me == this_thread());
  IS(pion_aio_shutdown(io), 0);
  atomic_store(&g_alone.set, 1);
}
static void test_held_counts(void) {
  int64_t io = held_open(2);
  fjob j = {.f = is_held_again, .io = io}, by = {.f = opens_by_name, .io = io};
  atomic_store(&g_alone.begun, 0);
  pion_aio_test_takes(0);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  fgo(&by);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
}
/* Nor can one that is bound give the others away while such tasks are among them. */
static void gives_none_away(fjob *j) {
  while (!atomic_load(&g_alone.begun)) IS(pion_aio_sleep(j->io, 1), 0);
  int64_t me = this_thread();
  pion_aio_stay(1);
  IS(pion_aio_sleep(j->io, 1), 0);
  CHECK(!pion_aio_test_alone() && me == this_thread());
  pion_aio_stay(-1);
  atomic_store(&g_alone.over, 1);
}
static void is_there_meanwhile(fjob *j) {
  atomic_store(&g_alone.begun, 1);
  while (!atomic_load(&g_alone.over)) stays_beside(j);
}
static void has_them_there(fjob *j) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 1);
  CHECK(io > 0);
  fjob k = {.f = is_there_meanwhile, .io = io};
  (void)j;
  IS(pion_aio_group_enter(io), 0);
  fgo(&k);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
}
static void test_held_beside(void) {
  int64_t io = held_open(1);
  fjob j[2] = {{.f = has_them_there, .io = io}, {.f = gives_none_away, .io = io}};
  atomic_store(&g_alone.begun, 0);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) fgo(&j[i]);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
}
/* ---- What a task has for itself goes on with it ---- */
/* Alone at its thread it has the same tid and the same values as before. A lock that nobody has it takes right there, and from then on it is bound
 * to that thread. Only once it has given it back does it go where the others are. */
static void has_its_own(fjob *j) {
  int64_t me = this_thread();
  uint64_t tid = this_tid(), had = OWN_OF(0, own_plain), more;
  pion_aio_test_takes(1);
  until_alone();
  CHECK(this_tid() == tid && OWN_OF(0, own_plain) == had);
  more = OWN_OF(1, own_plain); /* made there */
  __wrap_pion_mutex_lock(j->m);
  CHECK(pion_aio_test_alone());
  IS(pion_aio_sleep(j->io, 1), 0);
  CHECK(pion_aio_test_alone() && me == this_thread());
  fjob k = {.f = counts_one, .io = j->io, .a = 1};
  IS(pion_aio_group_enter(j->io), 0); /* at a thread that has no tasks */
  fgo(&k);
  CHECK(this_tid() == tid && OWN_OF(1, own_plain) == more);
  pion_aio_group_exit();
  CHECK(pion_aio_test_alone() && me == this_thread() && this_tid() == tid);
  pion_aio_test_takes(0); /* from here on it stays where it goes */
  __wrap_pion_mutex_unlock(j->m);
  CHECK(pion_aio_test_alone());
  IS(pion_aio_sleep(j->io, 1), 0);
  CHECK(!pion_aio_test_alone() && this_tid() == tid && OWN_OF(0, own_plain) == had && OWN_OF(1, own_plain) == more);
}
/* It is over, and what its closure held holds up the thread as it goes. */
static void goes_alone(void *p) {
  leaving *o = p;
  int64_t me = this_thread();
  uint64_t tid = this_tid(), had = OWN_OF(0, own_plain);
  until_alone();
  __wrap_pion_mutex_lock(o->m);
  CHECK(pion_aio_test_alone() && me == this_thread() && this_tid() == tid && OWN_OF(0, own_plain) == had);
  IS(__wrap_pion_chan_send(o->in, 1), 1); /* there is room */
  __wrap_pion_mutex_unlock(o->m);
  __wrap_pion_sleep_ms(NULL, 1);
  CHECK(pion_aio_test_alone() && me == this_thread()); /* and does not go where the others are before that is through */
}
static void test_held_own(int32_t cores) {
  int64_t io = held_open(cores);
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
  fjob j = {.f = has_its_own, .io = io, .m = &m};
  chan *c = CHAN(1);
  _Atomic int last = 0;
  for (int i = 0; i < 3; i++) {
    IS(pion_aio_group_enter(io), 0);
    fgo(&j);
    pion_aio_group_exit();
  }
  pion_aio_test_takes(1);
  leaving *o = pion_alloc(sizeof *o, 8, goes_alone);
  *o = (leaving){.in = c, .m = &m, .last = &last};
  IS(pion_aio_group_enter(io), 0);
  CHECK(pion_aio_task_start(io, (void *)(uintptr_t)ends_as_last, o, NULL, 0) > 0);
  pion_rc_dec(o);
  atomic_store(&last, 1);
  pion_aio_group_exit();
  IS(chan_holds(c), 1);
  pion_rc_dec(c);
  IS(pion_aio_shutdown(io), 0);
}
/* ---- What is called in the middle of a release (`pion_aio_release_test.h`) ---- */
/* It holds up its thread for as long as it waits, and maybe before that. So another thread goes on with the others, as with those of any thread that is held up:
 * they get on while it waits. But this one stays, whatever it calls. Behind it the next call that may wait goes to them. */
static void left_alone(void) {
  pion_aio_test_takes(2);
  until_alone();
  pion_aio_test_takes(0);
}
static int is_alone_there(void) { return pion_aio_test_alone(); }
static void keeps_them_all(void) { /* another thread comes for the others of this one, which is inside just now */
  int64_t seen[SOON], took = pion_aio_test_took(0);
  pion_aio_test_takes(2);
  pion_aio_test_soon(NULL);
  UNTIL((pion_aio_test_soon(seen), seen[NAPS]) > 4); /* so often somebody looked whether it is outside */
  IS(pion_aio_test_took(0), took);
}
static void test_held_released(int64_t io, int does, int who, int left) { release_there(io, does, who, left); }
static void test_held_releases(int32_t cores) {
  static const int8_t gives[] = {FINDS_IT_FULL, FINDS_NOTHING, IS_TOLD_THE_END};
  int64_t io = held_open(cores);
  pion_aio_test_takes(0);
  ALWAYS(test_releases(io));
  for (int who = 0; who < LETS_GO; who++) {
    if (who == OPENS_IT) continue; /* that thread has no tasks here */
    for (int does = 0; does < DOES_THERE; does++) {
      if (cores == 1 && does > SLEEPS_THERE && does < JOINS_A_THREAD) RUN(test_held_released(io, does, who, KEPT_BEHIND));
      if (cores == 1 && does < WAITS_THERE) RUN(test_held_released(io, does, who, LEFT_AS_IT_WAITS)); /* with more of them the others go on elsewhere anyway */
      RUN(test_held_released(io, does, who, LEFT_BEFORE));
    }
  }
  for (int i = 0; i < 3; i++) RUN(test_held_released(io, gives[i], AMID, BOUND_THERE)); /* where nobody comes for them by itself */
  pion_aio_test_takes(1);
  ALWAYS(test_lets_go_of_old(io));
  IS(pion_aio_shutdown(io), 0);
}
/* It calls the library before the thread that was called for its others has them. Elsewhere they would go first then. Here nobody can, so it gives them away: whoever
 * only tries something, again and again, would else keep them for as long. Not so where a program asks for `Fibers` by name: there none gives them away. */
static void tries_in_time(void *o) {
  int64_t me = this_thread(), v;
  pion_aio_test_takes(1);
  UNTIL(atomic_load(&g_called.came));
  pion_aio_test_takes(0);
  IS(__wrap_pion_chan_recv_timeout(*(chan **)o, 0, &v), -1);
  CHECK(pion_aio_test_alone() == !atomic_load(&g_alone.over) && me == this_thread());
  atomic_store(&g_called.go, 1);
}
static void lets_go_in_time(fjob *j) {
  IS(pion_aio_sleep(j->io, 1), 0);
  if (g_alone.opener == this_thread() || atomic_exchange(&g_alone.set, 1)) return;
  chan **o = pion_alloc(sizeof *o, 8, tries_in_time);
  *o = j->in;
  pion_rc_dec(o);
  IS(pion_aio_sleep(j->io, 1), 0);
  CHECK(!pion_aio_test_alone());
}
static void test_held_released_in_time(int by_name) {
  int64_t io = by_name ? (pion_aio_open)(PION_AIO_FIBERS, 1000, 2) : held_open(1);
  chan *c = CHAN(1);
  CHECK(io > 0);
  g_alone.opener = this_thread();
  atomic_store(&g_alone.set, 0);
  atomic_store(&g_alone.over, by_name);
  atomic_store(&g_called.came, 0);
  atomic_store(&g_called.go, 0);
  g_called.took = -1;
  pion_aio_test_takes(0);
  pion_aio_test_gap(comes_late_for);
  while (!atomic_load(&g_alone.set)) { /* until one of them is at a thread that was hired */
    fjob j[4];
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 4; i++) { j[i] = (fjob){.f = lets_go_in_time, .io = io, .in = c}; fgo(&j[i]); }
    pion_aio_group_exit();
  }
  pion_aio_test_gap(NULL);
  pion_aio_test_takes(1);
  pion_rc_dec(c);
  IS(pion_aio_shutdown(io), 0);
}
/* A task of a thread that may lose its tasks leaves such a wait another way than one of a thread that never does (`chan_woken_out`). */
static void test_held_between(int quick) {
  int64_t io = held_open(1), by = quick ? held_open(1) : 0;
  test_chan_between_again(io, by);
  if (quick) IS(pion_aio_shutdown(by), 0);
  IS(pion_aio_shutdown(io), 0);
}
#ifndef __APPLE__
/* ---- The channel that one core of `Auto` has for itself ---- */
/* As with `Fibers` on one core it needs no lock there, but only in a call: as long as the thread is at it nobody takes the others from there,
 * however long the system keeps it just then. Whoever takes them over has the channel, too. The one that was left alone finds it theirs once it
 * is back among them. If it is bound to its thread it comes as any other one does, and from then on they all need the lock. */
enum { HAS_ALL = 1000 };
static struct { _Atomic int64_t by; _Atomic int kept, rounds; } g_in_it;
static void kept_in_it(int32_t at) {
  if (at != 8 || this_thread() != atomic_load(&g_in_it.by)) return;
  atomic_store(&g_in_it.by, 0);
  keeps_them_all();
  atomic_store(&g_in_it.kept, 1);
}
static void has_it_here(fjob *j) {
  int64_t n = 0;
  IS(__wrap_pion_chan_send(j->in, ++n), 1);
  IS(pion_aio_test_inside(j->in, -1), 1);
  atomic_store(&g_in_it.by, this_thread());
  pion_aio_test_gap(kept_in_it);
  IS(__wrap_pion_chan_send(j->in, ++n), 1);
  pion_aio_test_gap(NULL);
  CHECK(atomic_load(&g_in_it.kept));
  until_alone();
  pion_aio_test_takes(0);
  if (j->m) __wrap_pion_mutex_lock(j->m); /* that binds it, and it takes it right there */
  atomic_store(&g_in_it.rounds, 0);
  UNTIL(atomic_load(&g_in_it.rounds) > 3);
  IS(pion_aio_test_inside(j->in, -1), 1);
  while (n < HAS_ALL) IS(__wrap_pion_chan_send(j->in, ++n), 1);
  IS(pion_aio_test_inside(j->in, -1), !j->m);
  if (j->m) __wrap_pion_mutex_unlock(j->m);
}
static void has_it_there(fjob *j) {
  for (int64_t n = 0, v; n < HAS_ALL;) {
    IS(__wrap_pion_chan_send(j->in, 0), 1);
    for (;;) {
      IS(__wrap_pion_chan_recv(j->in, &v), 1);
      if (!v) break;
      IS(v, ++n);
    }
    atomic_fetch_add(&g_in_it.rounds, 1);
    IS(pion_aio_check(j->io), 0);
  }
}
static void test_held_channel(int bound) {
  int64_t io = held_open(1);
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
  fjob one = {.f = has_it_here, .io = io, .in = CHAN(0), .m = bound ? &m : NULL}, other = {.f = has_it_there, .io = io, .in = one.in};
  atomic_store(&g_in_it.kept, 0);
  pion_aio_test_takes(0);
  IS(pion_aio_group_enter(io), 0);
  fgo(&one);
  fgo(&other);
  pion_aio_group_exit();
  pion_aio_test_takes(1);
  pion_rc_dec(one.in);
  IS(pion_aio_shutdown(io), 0);
}
/* And when a thread without tasks comes, which it would seldom do just then. With more cores no thread has a channel for itself (`a`): it would hardly
 * keep it, and each time that costs the others as much as some hundred messages. */
static void may_have_it(fjob *j) {
  int64_t v;
  IS(__wrap_pion_chan_send(j->in, 1), 1);
  IS(__wrap_pion_chan_recv(j->in, &v), 1);
  IS(pion_aio_test_inside(j->in, -1), j->a);
  IS(pion_aio_test_owner_left(j->in), 0);
}
static void has_it_closed(fjob *j) {
  int64_t v;
  may_have_it(j);
  IS(__wrap_pion_chan_send(j->in, 2), 1);
  __wrap_pion_chan_close(j->in);
  IS(__wrap_pion_chan_recv(j->in, &v), 1);
  IS(__wrap_pion_chan_send(j->in, 3), 0);
  IS(__wrap_pion_chan_recv(j->in, &v), 0);
}
static void *in_a_group(void *p) {
  fjob *j = p;
  IS(pion_aio_group_enter(j->io), 0);
  fgo(j);
  pion_aio_group_exit();
  return NULL;
}
/* Nor does a thread with tasks of its own take it for its own, with a call that does not wait. */
static fjob g_tries;
static void tries_it(fjob *j) {
  int64_t v;
  IS(__wrap_pion_chan_try_send(j->in, 2), 1);
  IS(pion_aio_test_inside(j->in, -1), 0);
  IS(__wrap_pion_chan_recv_timeout(j->in, 0, &v), 1);
  IS(v, 2);
}
static void has_it_tried(fjob *j) {
  pthread_t t;
  may_have_it(j);
  CHECK(!pthread_create(&t, NULL, in_a_group, &g_tries));
  CHECK(!pthread_join(t, NULL));
}
static void test_held_channel_others(void) {
  int64_t io = held_open(1);
  test_chan_owned(io);
  test_chan_breaks(io);
  fjob j = {.f = has_it_closed, .io = io, .in = CHAN(1), .a = 1};
  in_a_group(&j);
  pion_rc_dec(j.in);
  j = (fjob){.f = has_it_tried, .io = io, .in = CHAN(1), .a = 1};
  g_tries = (fjob){.f = tries_it, .io = held_open(1), .in = j.in};
  in_a_group(&j);
  pion_rc_dec(j.in);
  IS(pion_aio_shutdown(g_tries.io), 0);
  IS(pion_aio_shutdown(io), 0);
  j = (fjob){.f = may_have_it, .io = io = held_open(2), .in = CHAN(1)};
  in_a_group(&j);
  pion_rc_dec(j.in);
  IS(pion_aio_shutdown(io), 0);
}
/* Two of its tasks wait for each other there in turn, one for a value and one for room. So the short way has to see that somebody waits, and each way has to
 * end outside of the library. */
static void by_turns_there(fjob *j) {
  for (int64_t i = 1, v; i <= 50; i++) {
    if (j->nth) { IS(__wrap_pion_chan_send(j->in, i), 1); continue; }
    IS(__wrap_pion_chan_recv(j->in, &v), 1);
    IS(v, i);
  }
  IS(pion_aio_test_inside(j->in, -1), 1);
}
static void test_held_channel_waits(void) {
  int64_t io = held_open(1);
  for (int sends = 0; sends < 2; sends++) { /* which of the two begins */
    fjob j[2];
    chan *c = CHAN(1);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = by_turns_there, .io = io, .in = c, .nth = i == sends}; fgo(&j[i]); }
    pion_aio_group_exit();
    pion_rc_dec(c);
  }
  IS(pion_aio_shutdown(io), 0);
}
static void test_held_channel_straight(void) {
  int64_t io = held_open(1);
  pion_aio_test_takes(0); /* or the system holds this thread up just when it is asked what lies in its hand */
  test_woken_straight(io, 0);
  pion_aio_test_takes(1);
  IS(pion_aio_shutdown(io), 0);
}
/* It has one only once its tasks took so much out of it (`OFTEN` here with the first value that went in, and in the tests above from the first time on). A
 * channel for a single answer may be made for each task, and whoever opened the group waits for that: to take it away there each time has the system stop all
 * threads (31), which takes as long as the rest. Once another thread was at it, it is everybody's for good. */
enum { OFTEN = 8, THEIRS_AT = 2 * OFTEN - 2 };
static struct { _Atomic int64_t by; _Atomic int n; } g_stops;
static void counts_stops(int32_t at) {
  if (at == 31 && this_thread() == atomic_load(&g_stops.by)) atomic_fetch_add(&g_stops.n, 1);
}
static void uses_it(fjob *j) { /* `a` times, and it is this thread's from the `nth` time on, or never (0). `limit`: by the calls that need not wait */
  int64_t v;
  for (int32_t i = 1; i <= j->a; i++) {
    if (j->limit) IS(i & 1 ? __wrap_pion_chan_try_send(j->in, i) : __wrap_pion_chan_recv_timeout(j->in, 0, &v), 1);
    else IS(i & 1 ? __wrap_pion_chan_send(j->in, i) : __wrap_pion_chan_recv(j->in, &v), 1);
    IS(pion_aio_test_inside(j->in, -1), j->nth && i >= j->nth);
  }
}
static struct { _Atomic int64_t by; _Atomic int stands, goes; } g_so_far;
static void stands_there(int32_t at) {
  if (at != 32 || this_thread() != atomic_load(&g_so_far.by)) return;
  atomic_store(&g_so_far.stands, 1);
  UNTIL(atomic_load(&g_so_far.goes));
}
static void sends_late(fjob *j) {
  atomic_store(&g_so_far.by, this_thread());
  IS(__wrap_pion_chan_send(j->in, 5), 1);
  atomic_store(&g_so_far.by, 0);
}
static void test_held_channel_soon(void) {
  int64_t io = held_open(1), other = held_open(1), v;
  int32_t from = pion_aio_test_its_from(OFTEN);
  CHECK(from >= 64);
  for (int k = 0; k < 4; k++) {
    int uses = k & 1 ? THEIRS_AT : THEIRS_AT - 2;
    fjob j = {.f = uses_it, .io = io, .in = CHAN(1), .a = uses, .nth = THEIRS_AT, .limit = k & 2};
    in_a_group(&j);
    atomic_store(&g_stops.n, 0);
    atomic_store(&g_stops.by, this_thread());
    pion_aio_test_gap(counts_stops);
    IS(__wrap_pion_chan_send(j.in, 1), 1);
    IS(__wrap_pion_chan_recv(j.in, &v), 1);
    pion_aio_test_gap(NULL);
    IS(atomic_load(&g_stops.n), uses == THEIRS_AT);
    j.a = 4 * OFTEN;
    j.nth = 0;
    in_a_group(&j);
    pion_rc_dec(j.in);
  }
  fjob j = {.f = uses_it, .io = io, .in = CHAN(1), .a = OFTEN, .nth = THEIRS_AT};
  in_a_group(&j);
  j = (fjob){.f = uses_it, .io = other, .in = j.in, .a = 2}; /* another one has tasks, too, but was not the first. So nobody's uses count any more */
  in_a_group(&j);
  j.io = io;
  j.a = 4 * OFTEN;
  in_a_group(&j);
  pion_rc_dec(j.in);
  /* A task of the other one sends while each still takes the lock, and before it has that the first ones have the channel for themselves (32). */
  j = (fjob){.f = uses_it, .io = io, .in = CHAN(1), .a = OFTEN, .nth = THEIRS_AT};
  in_a_group(&j);
  fjob late = {.f = sends_late, .io = other, .in = j.in};
  pthread_t t;
  atomic_store(&g_so_far.stands, 0);
  atomic_store(&g_so_far.goes, 0);
  pion_aio_test_gap(stands_there);
  CHECK(!pthread_create(&t, NULL, in_a_group, &late));
  UNTIL(atomic_load(&g_so_far.stands));
  j.a = OFTEN;
  j.nth = THEIRS_AT - OFTEN;
  in_a_group(&j);
  atomic_store(&g_so_far.goes, 1);
  CHECK(!pthread_join(t, NULL));
  pion_aio_test_gap(NULL);
  IS(pion_aio_test_inside(j.in, -1), 0);
  IS(__wrap_pion_chan_recv(j.in, &v), 1);
  IS(v, 5);
  pion_rc_dec(j.in);
  pion_aio_test_its_from(from);
  IS(pion_aio_shutdown(other), 0);
  IS(pion_aio_shutdown(io), 0);
}
/* Some wait there to send by the time it would be theirs. When these are of another thread it stays everybody's: whoever has a channel for itself looks for none that
 * wait to send, since its own come once it has nothing else to do. The other thread may compute for long, and what its tasks brought comes all the same. `bare`: that one
 * has no bit, so one of its tasks is in the ring, and once that is on its way the others only stand behind it. `here`: they are of the same thread, which changes nothing. */
static void takes_all_of(fjob *j) {
  int64_t v;
  while (g_waits < SENDERS) IS(pion_aio_check(j->io), 0);
  for (int i = 0; i <= SENDERS; i++) {
    IS(__wrap_pion_chan_recv(j->in, &v), 1);
    IS(v, i ? i : j->a);
  }
  IS(pion_aio_test_inside(j->in, -1), j->nth);
}
static void test_held_channel_behind(int bare, int here) {
  int64_t io = held_open(1), other = (pion_aio_open)(PION_AIO_FIBERS, SENDERS + 1, 1);
  int32_t from = pion_aio_test_its_from(OFTEN);
  uint64_t all = bare ? pion_aio_test_parties(0) : 0;
  pion_aio_test_takes(0); /* or what is of one thread could become two */
  for (int uses = 1; uses < THEIRS_AT; uses += 2) { /* so many before they come. The last one is a value that stays there */
    fjob j[SENDERS], to = {.f = uses_it, .io = io, .in = CHAN(1), .a = uses, .nth = THEIRS_AT}, of = {.io = other, .in = to.in, .a = SENDERS};
    pthread_t t;
    in_a_group(&to);
    to.f = takes_all_of;
    to.nth = here;
    g_second = g_computes = 0;
    watch_waits();
    if (here) {
      IS(pion_aio_group_enter(io), 0);
      for (int i = 0; i < SENDERS; i++) { j[i] = (fjob){.f = sends_its, .io = io, .in = to.in, .nth = i + 1}; fgo(&j[i]); }
      fgo(&to);
      pion_aio_group_exit();
    } else {
      CHECK(!pthread_create(&t, NULL, all_send, &of));
      UNTIL(g_computes);
      in_a_group(&to);
      g_second = 1; /* so long the other one computes */
      CHECK(!pthread_join(t, NULL));
      IS(of.got, SENDERS);
    }
    pion_aio_test_gap(NULL);
    pion_rc_dec(to.in);
  }
  pion_aio_test_takes(1);
  IS(!bare || pion_aio_test_parties(all) == 0, 1);
  pion_aio_test_its_from(from);
  IS(pion_aio_shutdown(other), 0);
  IS(pion_aio_shutdown(io), 0);
}
/* `Fibers` by name with one core has it outside of its calls, too, and it knows such a thread by where that has its things. These go to the next one that
 * opens a group, and the channel with them, but never to one that may lose its tasks. */
static void test_held_channel_left(void) {
  int64_t io[2] = {(pion_aio_open)(PION_AIO_FIBERS, 10, 1), held_open(1)};
  chan *c = CHAN(1);
  for (int i = 0; i < 3; i++) {
    fjob j = {.f = may_have_it, .io = io[i / 2], .in = c, .a = i < 2};
    pthread_t t;
    CHECK(!pthread_create(&t, NULL, in_a_group, &j));
    CHECK(!pthread_join(t, NULL));
    IS(pion_aio_test_owner_left(c), i < 2);
  }
  pion_rc_dec(c);
  for (int i = 0; i < 2; i++) IS(pion_aio_shutdown(io[i]), 0);
}
#endif
/* Its floating-point controls, too. Another one with the same goes on at the next thread, right after its turn there, and has them there as well. The thread
 * that they leave has its own again, as what ends with it sees. */
#ifdef _WIN32 /* a thread there is told by what it has for its only fiber. By then nothing leads to its `helm`, which was on the stack of what is over */
#define pthread_key_t DWORD
#define pthread_key_create(key, f) ((*(key) = FlsAlloc(f)) == FLS_OUT_OF_INDEXES)
#define pthread_setspecific(key, v) (!FlsSetValue(key, v))
#define pthread_key_delete(key) (!FlsFree(key))
#else
#define WINAPI
#endif
static pthread_key_t g_at_its_end;
static _Atomic int g_ended_as;
static void WINAPI ends_there(void *v) {
  (void)v;
  int as_ever = rounds_as(FE_TONEAREST);
#ifdef _WIN32
  as_ever &= !pion_aio_test_helm();
#endif
  atomic_store(&g_ended_as, as_ever ? 1 : -1);
}
static void rounds_down(fjob *j) {
  if (j->nth) {
    IS(pthread_setspecific(g_at_its_end, j), 0);
    while (!atomic_load(&g_alone.begun)) IS(pion_aio_check(j->io), 0);
    until_alone();
    IS(pion_aio_sleep(j->io, 1), 0);
    CHECK(rounds_as(FE_DOWNWARD));
    return;
  }
  int64_t me = this_thread();
  atomic_store(&g_alone.begun, 1);
  do {
    CHECK(rounds_as(FE_DOWNWARD));
    IS(pion_aio_check(j->io), 0);
  } while (me == this_thread());
  CHECK(rounds_as(FE_DOWNWARD));
}
static void test_held_rounding(void) {
  int64_t io = held_open(1);
  fjob j[2], first = {.f = counts_one, .io = io};
  CHECK(!pthread_key_create(&g_at_its_end, ends_there));
  IS(pion_aio_group_enter(io), 0);
  fgo(&first);
  pion_aio_group_exit(); /* the thread is there by now, with controls as they are here */
  atomic_store(&g_alone.begun, 0);
  atomic_store(&g_ended_as, 0);
  IS(fesetround(FE_DOWNWARD), 0);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = rounds_down, .io = io, .nth = i}; fgo(&j[i]); }
  pion_aio_group_exit();
  IS(fesetround(FE_TONEAREST), 0);
  IS(pion_aio_shutdown(io), 0);
  IS(atomic_load(&g_ended_as), 1);
  CHECK(!pthread_key_delete(g_at_its_end));
}
#ifndef _WIN32
/* The next thread was begun by one that blocks all signals, but it blocks only those that the one before did. So does the thread of what blocks, also
 * right after somebody was called in vain. */
static void sees_signals(void *p) {
  sigset_t now;
  IS(pthread_sigmask(SIG_SETMASK, NULL, &now), 0);
  ((seen *)p)->at = sigismember(&now, SIGUSR2) && !sigismember(&now, SIGUSR1) && !sigismember(&now, SIGSEGV) && !sigismember(&now, SIGBUS);
}
static void blocks_the_same(fjob *j) {
  seen s[2] = {{.at = 0}};
  if (j->nth) {
    IS(pion_aio_sleep(j->io, 1), 0);
    until_alone();
    return;
  }
  for (int64_t me = this_thread(); me == this_thread();) IS(pion_aio_sleep(j->io, 1), 0);
  sees_signals(&s[0]);
  atomic_store(&g_called.go, 0);
  UNTIL(atomic_load(&g_called.came) >= 2);
  IS(pion_aio_check(j->io), 0); /* it is there in time, */
  atomic_store(&g_called.go, 1);
  for (int i = 0; i < 20; i++) IS(pion_aio_sleep(j->io, 1), 0); /* and whoever came finds nothing to do */
  go_outside(sees_signals, &s[1]);
  for (int i = 0; i < 2; i++) IS(s[i].at, 1);
}
static void test_held_signals(void) {
  sigset_t one, had;
  sigemptyset(&one);
  sigaddset(&one, SIGUSR2);
  IS(pthread_sigmask(SIG_BLOCK, &one, &had), 0);
  int64_t io = held_open(1);
  fjob j[2];
  atomic_store(&g_called.came, 0);
  atomic_store(&g_called.go, 1);
  g_called.took = -1;
  pion_aio_test_gap(comes_late_for);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = blocks_the_same, .io = io, .nth = i}; fgo(&j[i]); }
  pion_aio_group_exit();
  pion_aio_test_gap(NULL);
  IS(pion_aio_shutdown(io), 0);
  IS(pthread_sigmask(SIG_SETMASK, &had, NULL), 0);
}
#endif
/* A thread that was left behind rests, and is next given something that blocks: whatever that calls there goes as at any thread. */
static void calls_there(void *p) {
  seen *s = p;
  s->at = this_thread();
  IS(pion_aio_sleep(s->io, 1), 0);
}
static void goes_there_again(fjob *j) {
  seen s = {.io = j->io};
  int64_t left;
  int32_t made;
  int round = 0;
  until_alone();
  IS(pion_aio_sleep(j->io, 1), 0); /* the first one was hired, and ends */
  do { /* once it is back here, its thread may be held up and left behind too, and is the next one then */
    SAY_WHY(++round == 100, "it was called at another thread than the one that it left behind\n");
    until_alone();
    left = this_thread();
    IS(pion_aio_sleep(j->io, 1), 0);
    UNTIL(pion_aio_test_hands(-1, &made) > 0 || pion_aio_test_alone());
    go_outside(calls_there, &s);
  } while (s.at != left);
}
static void test_held_left_behind(void) {
  int64_t io = held_open(1);
  fjob j = {.f = goes_there_again, .io = io};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
}
/* One that another thread took from the one where it was started comes to its end alone. From then on nobody has anything of that first one any more. */
static void ends_alone(fjob *j) {
  (void)j;
  atomic_store(&g_alone.begun, 1);
  pion_aio_test_takes(1);
  until_alone();
}
static void has_one_taken(fjob *j) {
  fjob k = {.f = ends_alone, .io = j->io};
  IS(pion_aio_group_enter(j->io), 0);
  fgo(&k);
  UNTIL(atomic_load(&g_alone.begun));
  pion_aio_group_exit();
  IS(HERE(TAKEN), 0);
}
static void test_held_taken(void) {
  int64_t io = held_open(2);
  fjob j = {.f = has_one_taken, .io = io};
  atomic_store(&g_alone.begun, 0);
  pion_aio_test_takes(0);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
}
/* While its thread is a guest of another Io, whose group it has open, one that is bound and alone could not give up that seat. So it goes back before
 * it takes a lock, and as long as it has that, nobody takes over there. The other thread is held up again and again meanwhile. */
static void locks_there(void *o) { /* in the middle of a release it cannot go back, and need not: it gives the lock back before the task comes to the end of its group */
  int64_t me = this_thread();
  __wrap_pion_mutex_lock(*(lock **)o);
  CHECK(pion_aio_test_alone() && me == this_thread());
  __wrap_pion_mutex_unlock(*(lock **)o);
}
static void locks_as_a_guest(fjob *j) {
  at_two_threads();
  pion_aio_test_takes(1);
  IS(pion_aio_group_enter(j->a), 0);
  for (int i = 0; i < 3; i++) {
    until_alone();
    if (j->nth) {
      lock **o = pion_alloc(sizeof *o, 8, locks_there);
      *o = j->m;
      pion_rc_dec(o);
      CHECK(pion_aio_test_alone());
    }
    __wrap_pion_mutex_lock(j->m);
    int64_t me = this_thread();
    int had = atomic_load(&g_alone.over);
    UNTIL(atomic_load(&g_alone.over) >= had + 3);
    CHECK(!pion_aio_test_alone() && me == this_thread());
    __wrap_pion_mutex_unlock(j->m);
  }
  until_alone();
  pion_aio_group_exit();
  pion_aio_stay(1); /* and no longer: now it may be bound and alone */
  until_alone();
  pion_aio_stay(-1);
  atomic_store(&g_alone.set, 1);
}
static void test_held_guest(int lets_go) {
  int64_t io = held_open(2), other = (pion_aio_open)(PION_AIO_FIBERS, 10, 2);
  CHECK(other > 0);
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
  fjob j = {.f = is_held_again, .io = io}, by = {.f = locks_as_a_guest, .io = io, .a = other, .m = &m, .nth = lets_go};
  atomic_store(&g_alone.begun, 0);
  pion_aio_test_takes(0);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  fgo(&by);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(other), 0);
  IS(pion_aio_shutdown(io), 0);
}
/* One that is bound goes round with a call that never waits, until another one has done something. Nobody takes over from it here, so it has to
 * see to that by itself: the other one gets another thread or, where it cannot leave or there is none, its turn right there. */
enum { AT_ITS_THREAD, NO_THREAD, IN_ITS_GROUP, BEHIND_A_GROUP }; /* where that one is; the last two with an Io of the task's own, asked for by name,
                                                                   * the last one with one core or two */
enum { BY_STAY, BY_BATCH, BY_MUTEX };
/* What keeps a task at its thread, by `nth`. */
typedef struct { lock m; int64_t v, b; } bond;
static void binds(const fjob *j, bond *b) {
  b->m = (lock){.mu = PTHREAD_MUTEX_INITIALIZER};
  if (j->nth == BY_STAY) pion_aio_stay(1);
  else if (j->nth == BY_BATCH) CHECK((b->b = pion_aio_batch_open(j->io, 4, 64)) > 0);
  else b->v = __wrap_pion_mutex_lock(&b->m);
}
static void unbinds(const fjob *j, bond *b) {
  if (j->nth == BY_STAY) pion_aio_stay(-1);
  else if (j->nth == BY_BATCH) pion_aio_batch_close(b->b);
  else __wrap_pion_mutex_set_and_unlock(&b->m, b->v);
}
/* `n` tasks at the one thread of `io`. `stay`: in a group that a task there has open, so that none of them can leave it. */
static void has_them(fjob *j) {
  fjob *k = (fjob *)(uintptr_t)j->a;
  IS(pion_aio_group_enter(k->io), 0);
  for (int i = 0; i < j->nth; i++) fgo(&k[i]);
  pion_aio_group_exit();
}
static void at_one_thread(int64_t io, fjob *j, int n, int stay) {
  fjob all = {.f = has_them, .io = io, .a = (int64_t)(uintptr_t)j, .nth = n};
  IS(pion_aio_group_enter(io), 0);
  if (stay) fgo(&all);
  for (int i = 0; i < n && !stay; i++) fgo(&j[i]);
  pion_aio_group_exit();
}
static void file_has(const char *p, size_t n) {
  FILE *f = fopen(g_path, "wb");
  CHECK(f && fwrite(p, 1, n, f) == n && !fflush(f));
#ifndef _WIN32
  IS(fsync(fileno(f)), 0); /* else a direct read has to wait for that, and is not begun at once */
#endif
  IS(fclose(f), 0);
}
enum { CHECKS, TRIES_TO_TAKE, TRIES_TO_SEND, DRAINS, TAKES_ON, LOOKS_AT_THE_DOOR, READS_ON, TRIES_A_PART, ASKS_A_NAME, OPENS_ON };
#ifdef __linux__
#define SPINS (OPENS_ON + 1)
#else
#define SPINS ASKS_A_NAME /* there it waits for each name */
#endif
static struct { int64_t inner, at; chan *none, *full, *one; } g_spins; /* `at`: a listener, a file or a connection */
static void spins_bound(fjob *j) {
  int64_t got = 0, gave = pion_aio_test_took(2);
  int calls = 0;
  char x;
  bond b;
  parray into = {.stride = 8};
  if (j->a == BEHIND_A_GROUP) IS(pion_aio_group_enter(g_spins.inner), 0);
  binds(j, &b);
  if (j->a == NO_THREAD) pion_aio_test_no_thread();
  for (; !atomic_load(&g_alone.set); calls++) {
    if (j->limit == CHECKS) IS(pion_aio_check(j->io), 0);
    else if (j->limit == TRIES_TO_TAKE) CHECK(__wrap_pion_chan_recv_timeout(g_spins.none, 0, &got) != 1);
    else if (j->limit == TRIES_TO_SEND) CHECK(__wrap_pion_chan_try_send(g_spins.full, 1) != 1);
    else if (j->limit == DRAINS) IS(__wrap_pion_chan_try_drain(g_spins.none, &into, 1), 0);
    else if (j->limit == LOOKS_AT_THE_DOOR) IS(pion_aio_accept(j->io, g_spins.at, 0), PION_AIO_E_TIMED_OUT);
    else if (j->limit == READS_ON) IS(pion_aio_read_at(j->io, g_spins.at, 0, &x, 1), 1);
    else if (j->limit == TRIES_A_PART) CHECK(pion_aio_try_send(j->io, g_spins.at, "12345678", 8) >= 0); /* nobody reads, so soon there is no room */
    else if (j->limit == ASKS_A_NAME) {
      IS(kind_at(j->io, "/", 1), 1);
      IS(pion_aio_test_alone(), j->a == AT_ITS_THREAD); /* from the first call on, or the others would wait until the system once does not know that name */
    } else if (j->limit == OPENS_ON) {
      int64_t f = pion_aio_open_file(j->io, g_path, (int32_t)strlen(g_path), 0, 0);
      CHECK(f > 0);
      pion_aio_close(j->io, f);
    } else { /* there is always something */
      IS(pion_aio_chan_recv(j->io, g_spins.one, &got), 0);
      IS(pion_aio_chan_send(j->io, g_spins.one, got), 0);
    }
  }
  /* That one cannot leave, so it goes first at once (`STRAIGHT`: 2 * 64, and 3 before it read the clock for the first time, `LOOKS_WITH`: in the 66th at the latest). There a lock binds
   * nobody, and who is not bound looks for `AHEAD` clients. */
  if (j->a == IN_ITS_GROUP) CHECK(calls <= (j->limit == TAKES_ON ? 66 : j->limit == LOOKS_AT_THE_DOOR && j->nth == BY_MUTEX ? 65 : 1));
  IS(pion_aio_test_alone(), j->a == AT_ITS_THREAD);
  IS(pion_aio_test_took(2) - gave, j->a == AT_ITS_THREAD);
  unbinds(j, &b);
  if (j->a == BEHIND_A_GROUP) pion_aio_group_exit();
}
static void test_held_spins(int where) {
  g_spins.none = CHAN(1);
  g_spins.full = CHAN(1);
  g_spins.one = CHAN(2);
  IS(__wrap_pion_chan_send(g_spins.full, 1), 1);
  IS(__wrap_pion_chan_send(g_spins.one, 1), 1);
  file_has("x", 1);
  pion_aio_test_takes(0);
  for (int how = BY_STAY; how <= BY_MUTEX; how++)
    for (int call = 0; call < SPINS; call++) {
      int64_t io = held_open(1); /* anew: at its end the threads go that rest, or one of these would be there for it */
      CHECK((g_spins.inner = (pion_aio_open)(PION_AIO_FIBERS, 10, where == BEHIND_A_GROUP ? 1 + (call & 1) : 1)) > 0);
      int64_t of = where == IN_ITS_GROUP ? g_spins.inner : io;
      if (call == LOOKS_AT_THE_DOOR) CHECK((g_spins.at = pion_aio_listen(of, "127.0.0.1", 9, 0)) > 0);
      if (call == READS_ON) CHECK((g_spins.at = pion_aio_open_file(of, g_path, (int32_t)strlen(g_path), 0, 0)) > 0);
      int64_t l = call == TRIES_A_PART ? pion_aio_listen(of, "127.0.0.1", 9, 0) : 0;
      int raw = -1;
      if (l) g_spins.at = pair(of, l, &raw);
      fjob j[2] = {{.f = spins_bound, .io = of, .a = where, .nth = how, .limit = call}, {.f = sets_it, .io = of}};
      at_one_thread(io, j, 2, where == IN_ITS_GROUP);
      if (l) hang_up(raw);
      IS(pion_aio_shutdown(g_spins.inner), 0);
      IS(pion_aio_shutdown(io), 0);
    }
  pion_aio_test_takes(1);
  pion_rc_dec(g_spins.none);
  pion_rc_dec(g_spins.full);
  pion_rc_dec(g_spins.one);
}
/* One that is bound finds its answer at each call and goes on, and no turn of its thread ends meanwhile. So it has to look by itself whether another one
 * can go on that waits for the kernel or a time, and goes by the clock for that. At each call would cost every one of them a call of the system. Once in so
 * many calls is late where it computes in front of each. And it calls a thread for the other one only once that has lasted, not at its first call, however
 * long the system holds it up in there.
 * Behind its last call nobody looks any more, and the other one waits for all that it computes there. That is known only once it is over. So each stretch is timed, from one such call
 * to the next one or to the end of the turn, and for each 0.2 ms one of its next turns begins without the others, 32 at most (`KEPT_FOR`): so nobody waits for the same one time
 * and again. The clock for that stands here, but for the last part, and goes on only when a test says so. */
int32_t pion_aio_test_gives_first(int32_t n), pion_aio_test_gives(int32_t n);
void pion_aio_test_stretch(int64_t ns);
static struct { int64_t io, door, file; chan *go, *here; _Atomic int over; } g_beside;
static void comes_behind_it(int32_t at) { if (at == 17) UNTIL(g_beside.over); }
static void looks_in_vain(int64_t io) { IS(pion_aio_accept(io, g_beside.door, 0), PION_AIO_E_TIMED_OUT); }
static void clock_goes(int64_t us) { pion_aio_test_stretch(us * 1000); }
static void held_up_there(int32_t at) { if (at == 34) clock_goes(100); }
static _Atomic int64_t g_waiter; /* the thread whose next wait takes long. No `_Thread_local`: Clang keeps the address of one while its task goes elsewhere */
static void waits_for_long(int32_t at) {
  int64_t me = this_thread();
  if (at == 3 && atomic_compare_exchange_strong(&g_waiter, &me, 0)) clock_goes(7000);
}
static void held_up_giving(int32_t at) { if (at == 35) clock_goes(1000); } /* whoever is called has this one's processor first */
/* So many turns that begin without the others are left to this task, and to all that are bound at its thread. */
static void counts_from(int own, int all) {
  pion_aio_test_gives(own);
  pion_aio_test_gives_first(all);
}
#define COUNTS_ARE(own, all) \
  do { \
    IS(pion_aio_test_gives(-1), own); \
    IS(pion_aio_test_gives_first(-1), all); \
  } while (0)
enum { SAYS_SO = 1, SAYS_SO_AGAIN, HAS_A_SHORT_TURN, WAS_TAKEN_ALONG, GOES_FOR_GOOD };
static int beside_does(int what) { /* behind this the other one waits for the next, or does what it has to behind its answer */
  int64_t v;
  IS(__wrap_pion_chan_send(g_beside.go, what), 1);
  IS(__wrap_pion_chan_recv(g_beside.here, &v), 1);
  return (int)v;
}
static int one_call(fjob *j, int64_t us) { /* and `us` behind it. 1: from that call on without the others */
  bond b;
  binds(j, &b);
  looks_in_vain(j->io);
  int alone = pion_aio_test_alone();
  clock_goes(us);
  unbinds(j, &b);
  return alone;
}
static int one_turn(fjob *j, int64_t us) {
  int alone = one_call(j, us);
  beside_does(SAYS_SO);
  return alone;
}
static void finds_no_thread(fjob *j) { /* the first of all, or one would be there from before */
  int64_t v;
  bond b;
  COUNTS_ARE(0, 1); /* nobody knows yet how long turns take here: so the first one lets them go */
  binds(j, &b);
  IS(__wrap_pion_chan_send(g_beside.go, SAYS_SO), 1);
  pion_aio_test_no_thread();
  looks_in_vain(j->io);
  IS(pion_aio_test_alone(), 0);
  clock_goes(1000);
  IS(__wrap_pion_chan_recv_timeout(g_beside.here, 0, &v), 1); /* so that one had its turn right in there */
  unbinds(j, &b);
  beside_does(SAYS_SO);
  COUNTS_ARE(5, 5); /* what this one does behind that is its own */
}
static void looks_by_the_clock(fjob *j) {
  int64_t v;
  int32_t shown;
  bond b;
  for (int us = 0; us <= 10; us += 10) { /* nobody can go on, so nobody gets its thread */
    int32_t asks = -pion_aio_test_asks(&shown);
    binds(j, &b);
    for (int i = 0; i < 1000; i++) { looks_in_vain(j->io); clock_goes(us); }
    IS(pion_aio_test_alone(), 0); /* a thread without tasks looks for nobody */
    unbinds(j, &b);
    asks += pion_aio_test_asks(&shown);
    CHECK(asks <= 1000 / 32 + 1000 * us / 50 + 2); /* once in 32 calls, and each 50 us */
  }
  pion_aio_test_gap(held_up_giving);
  /* Only the kernel knows that the other one can go on, and only the clock has this one ask. For that its turns go by a clock of their own, or `stall_watch` has it
   * ask at each wherever the machine holds up its thread. */
  pion_aio_test_tick(1);
  beside_does(SAYS_SO);
  beside_does(SAYS_SO_AGAIN);
  pion_aio_test_now(now_us() * 1000 + 2000000 - pion_aio_test_now(0)); /* it sleeps for 1 ms, by the system's clock */
  binds(j, &b);
  for (int calls = 1; calls <= 3; calls++) {
    looks_in_vain(j->io);
    IS(pion_aio_test_alone(), calls == 3);
    clock_goes(calls == 1 ? 49 : 1);
  }
  pion_aio_test_tick(0); /* that of this thread, which it leaves with its next wait */
  unbinds(j, &b);
  IS(__wrap_pion_chan_recv(g_beside.here, &v), 1);
  pion_aio_test_gap(held_up_there);
  IS(__wrap_pion_chan_send(g_beside.go, SAYS_SO), 1); /* that one can go on right now */
  IS(one_call(j, 0), 0);
  pion_aio_test_gap(NULL);
  IS(__wrap_pion_chan_recv(g_beside.here, &v), 1);
  COUNTS_ARE(0, 0); /* nothing of that was long */
}
static void looks_behind_itself(fjob *j) {
  int64_t v;
  bond b;
  IS(one_turn(j, 199), 0);
  COUNTS_ARE(0, 0);
  IS(one_turn(j, 1000), 0); /* nobody knew of that */
  COUNTS_ARE(5, 5);
  for (int i = 0; i < 40; i++) IS(one_turn(j, 200 * (5 - i % 5)), 1); /* from then on it is known, */
  COUNTS_ARE(5, 5);
  for (int i = 0; i < 7; i++) IS(one_turn(j, 0), i < 5); /* and forgotten once it had as many short ones */
  COUNTS_ARE(0, 0);
  for (int i = 0; i < 40; i++) {
    IS(one_turn(j, 7000), i > 0);
    IS(beside_does(HAS_A_SHORT_TURN), i < 32); /* that one may be the same, but it does not pay for good for what this one does */
  }
  COUNTS_ARE(32, 0);
  /* Between two calls, among the others and without them. */
  counts_from(0, 0);
  binds(j, &b);
  looks_in_vain(j->io);
  clock_goes(1000);
  looks_in_vain(j->io); /* so nobody has to be ready for it to give them away */
  IS(pion_aio_test_alone(), 1);
  unbinds(j, &b);
  beside_does(SAYS_SO);
  COUNTS_ARE(5, 5);
  for (int is_long = 0; is_long < 2; is_long++) {
    counts_from(2, 0);
    pion_aio_test_gap(is_long ? NULL : held_up_giving);
    binds(j, &b);
    for (int i = 0; i < 40; i++) {
      looks_in_vain(j->io);
      IS(pion_aio_test_alone(), 1);
      clock_goes(is_long && i == 20 ? 1000 : 150);
    }
    unbinds(j, &b);
    beside_does(SAYS_SO);
    COUNTS_ARE(is_long ? 5 : 1, 0); /* each by itself, not all together */
  }
  /* What it waits is none of its own time, and tells nothing of it: for the system, for another task, for a time, with the library or with what Pion itself has. */
  for (int i = 0; i < 8; i++) {
    const int own = i & 1 ? 3 : 0;
    counts_from(own, 0);
    binds(j, &b);
    looks_in_vain(j->io);
    IS(pion_aio_test_alone(), own > 0);
    if (i < 2) IS(pion_aio_accept(j->io, g_beside.door, 1), PION_AIO_E_TIMED_OUT);
    else if (i < 4) IS(__wrap_pion_chan_recv_timeout(g_beside.here, 1, &v), -1);
    else if (i < 6) IS(pion_aio_sleep(j->io, 1), 0);
    else __wrap_pion_sleep_ms(NULL, 1);
    IS(pion_aio_test_alone(), 1);
    clock_goes(7000);
    looks_in_vain(j->io);
    unbinds(j, &b);
    beside_does(SAYS_SO);
    COUNTS_ARE(own, 0);
  }
  for (int i = 0; i < 4;) { /* and for a value, without a limit and in a call that a cancel ends */
    const int own = i & 1 ? 3 : 0;
    counts_from(own, 0);
    binds(j, &b);
    looks_in_vain(j->io);
    IS(__wrap_pion_chan_send(g_beside.go, SAYS_SO), 1);
    atomic_store(&g_waiter, this_thread());
    pion_aio_test_gap(waits_for_long);
    if (i < 2) IS(__wrap_pion_chan_recv(g_beside.here, &v), 1);
    else IS(pion_aio_chan_recv(j->io, g_beside.here, &v), 0);
    pion_aio_test_gap(NULL);
    const int waited = !atomic_exchange(&g_waiter, 0);
    IS(pion_aio_test_alone(), 1);
    looks_in_vain(j->io);
    unbinds(j, &b);
    beside_does(SAYS_SO);
    if (!waited) continue; /* it was there already */
    COUNTS_ARE(own, 0);
    i++;
  }
  /* But what it computed before that is. */
  for (int i = 0; i < 2; i++) {
    counts_from(0, 0);
    binds(j, &b);
    looks_in_vain(j->io);
    clock_goes(1000);
    if (i) IS(pion_aio_sleep(j->io, 1), 0);
    else IS(__wrap_pion_chan_recv_timeout(g_beside.here, 1, &v), -1);
    IS(pion_aio_test_alone(), 1);
    unbinds(j, &b);
    beside_does(SAYS_SO);
    COUNTS_ARE(5, 5);
  }
  /* One whose gate is shut, but it is back before the thread that was called for the others: so it gives them away with this call, the first of its turn. */
  counts_from(0, 0);
  g_beside.over = 0;
  pion_aio_test_gap(comes_behind_it);
  binds(j, &b);
  int64_t called = pion_aio_test_took(4);
  pion_aio_test_takes(1);
  UNTIL(pion_aio_test_took(4) > called);
  looks_in_vain(j->io);
  IS(pion_aio_test_alone(), 1);
  pion_aio_test_takes(0);
  g_beside.over = 1;
  clock_goes(1000);
  unbinds(j, &b);
  beside_does(SAYS_SO);
  COUNTS_ARE(5, 5);
  /* The same behind such a stretch, with a call that has nothing to ask the system for. */
  counts_from(0, 0);
  g_beside.over = 0;
  binds(j, &b);
  looks_in_vain(j->io);
  clock_goes(1000);
  called = pion_aio_test_took(4);
  pion_aio_test_takes(1);
  UNTIL(pion_aio_test_took(4) > called);
  IS(pion_aio_check(j->io), 0);
  IS(pion_aio_test_alone(), 1);
  pion_aio_test_takes(0);
  g_beside.over = 1;
  unbinds(j, &b);
  beside_does(SAYS_SO);
  COUNTS_ARE(5, 5);
  pion_aio_test_gap(NULL);
  /* Whoever comes for the others need not wait for the end of it to know that it is long. */
  counts_from(0, 0);
  IS(__wrap_pion_chan_send(g_beside.go, WAS_TAKEN_ALONG), 1);
  binds(j, &b);
  looks_in_vain(j->io);
  IS(pion_aio_test_alone(), 0);
  pion_aio_test_takes(1);
  UNTIL(atomic_load(&g_alone.set));
  pion_aio_test_takes(0);
  unbinds(j, &b);
  IS(__wrap_pion_chan_recv(g_beside.here, &v), 1);
  IS(v, 32);
}
static void counts_nothing_yet(fjob *j) { (void)j; IS(pion_aio_test_gives(-1), 0); }
static void looks_beside(fjob *j) {
  clock_goes(0);
  beside_does(SAYS_SO); /* it has begun by now */
  finds_no_thread(j);
  counts_from(0, 0);
  looks_by_the_clock(j);
  looks_behind_itself(j);
  counts_from(0, 0);
  beside_does(GOES_FOR_GOOD);
  COUNTS_ARE(0, 5);
  fjob next = {.f = counts_nothing_yet, .io = j->io}; /* where that one was */
  IS(pion_aio_group_enter(j->io), 0);
  fgo(&next);
  pion_aio_group_exit();
  clock_goes(-1); /* and as the system has it: that much at least */
  for (int i = 0; i < 4; i++) {
    int us = i & 1 ? 1000 : 7000;
    bond b;
    counts_from(0, 0);
    binds(j, &b);
    looks_in_vain(j->io);
    computes_for(us + 1);
    if (i & 2) looks_in_vain(j->io);
    unbinds(j, &b);
    fjob last = {.f = counts_nothing_yet, .io = j->io};
    IS(pion_aio_group_enter(j->io), 0);
    fgo(&last);
    pion_aio_group_exit();
    int all = pion_aio_test_gives_first(-1);
    CHECK(all >= (us > 1000 ? 32 : 5) && pion_aio_test_gives(-1) >= all);
  }
  __wrap_pion_chan_close(g_beside.go);
}
static void sleeps_beside(fjob *j) {
  for (int64_t v, n = 0; __wrap_pion_chan_recv(g_beside.go, &v) == 1;) {
    if (v == HAS_A_SHORT_TURN) n = one_call(j, 0);
    if (v == WAS_TAKEN_ALONG) { n = pion_aio_test_gives_first(-1); atomic_store(&g_alone.set, 1); }
    IS(__wrap_pion_chan_send(g_beside.here, n), 1);
    if (v == SAYS_SO_AGAIN) { IS(pion_aio_sleep(j->io, 1), 0); IS(__wrap_pion_chan_send(g_beside.here, n), 1); }
    if (v == GOES_FOR_GOOD) { one_call(j, 1000); return; }
  }
}
#ifdef _WIN32
static int32_t pion_aio_test_alts(void) { return 0; } /* no thread has one there */
#else
int32_t pion_aio_test_alts(void); /* so many stacks for signals are out */
#endif
static void test_held_looks(int how) {
  int32_t alts = pion_aio_test_alts();
  int64_t io = held_open(1); /* anew, see `test_held_spins` */
  g_beside.go = CHAN(1);
  g_beside.here = CHAN(2);
  CHECK((g_beside.door = pion_aio_listen(io, "127.0.0.1", 9, 0)) > 0);
  pion_aio_test_takes(0);
  at_one_thread(io, (fjob[]){{.f = looks_beside, .io = io, .nth = how}, {.f = sleeps_beside, .io = io, .nth = how}}, 2, 0);
  pion_aio_test_takes(1);
  IS(pion_aio_shutdown(io), 0);
  UNTIL(pion_aio_test_alts() <= alts); /* the one that kept its tasks for want of a thread kept its stack for signals, too */
  pion_rc_dec(g_beside.go);
  pion_rc_dec(g_beside.here);
}
/* ---- What asks the system first ----
 * Most calls find their answer at once, and a thread woken for the others takes as long as twenty of them. So one that is bound comes in with those and
 * gives them away right before it waits, once: what it waits for here one of them brings. */
enum { DOES_RECV, DOES_RECEIVE_FROM, DOES_ACCEPT, DOES_SEND, DOES_SEND_TO, DOES_READ, DOES_WRITE, DOES_OPEN, DOES_CLOSE, DOES_RECV_FAKE, DOES };
enum { IS_THERE, HAS_NO_TIME, IS_BROUGHT, BY_ONE_THAT_STAYS, WITH_NO_THREAD, IS_LATE, IS_CANCELED, IS_CLOSED, ENDINGS };
enum { PIECE = 4096, AT_A_TIME = 1 << 16 };
static struct {
  int64_t io, h, at[4], came; /* what is asked, of which `Io`, its address, and who came in */
  int raw;
  _Atomic int begun, over;
  _Atomic int64_t sent; /* so many bytes have to come */
  chan *here, *go;
  char *p, *much; /* room for a piece, and what is sent and written: behind LARGE it begins anew */
} g_call;
static int can_end(int call, int how) {
  if (call == DOES_RECV_FAKE) return how == IS_CLOSED; /* nothing else ends its wait, and it knows no task of another `Io` */
  if (call == DOES_READ || call == DOES_WRITE) return how != HAS_NO_TIME && how < IS_LATE;
  if (call == DOES_OPEN) return how >= IS_BROUGHT && how < IS_LATE; /* to write; and to read `OPENS_ON` */
  if (call == DOES_CLOSE) return how != HAS_NO_TIME && how < IS_LATE;
#ifdef _WIN32
  if (call == DOES_SEND_TO) return how == IS_THERE; /* there is always room */
#endif
  return 1;
}
static int32_t calls_it(int call, int how, int64_t ms) {
  from_t who;
  switch (call) {
    case DOES_RECEIVE_FROM: return pion_aio_receive_from(g_call.io, g_call.h, g_call.p, 1, &who, ms);
    case DOES_ACCEPT: g_call.came = pion_aio_accept(g_call.io, g_call.h, ms); return g_call.came > 0 ? 1 : (int32_t)g_call.came;
    case DOES_SEND: return pion_aio_send(g_call.io, g_call.h, g_call.much, how == IS_THERE ? 1 : how == HAS_NO_TIME ? PIECE : LARGE, ms);
    case DOES_SEND_TO: return pion_aio_send_to(g_call.io, g_call.h, "x", 1, g_call.at, ms);
    case DOES_READ: return pion_aio_read_at(g_call.io, g_call.h, 0, g_call.p, how == IS_THERE ? 1 : PIECE);
    case DOES_WRITE: return pion_aio_write_at(g_call.io, g_call.h, 0, g_call.much, how == IS_THERE ? 1 : AT_A_TIME + 1);
    case DOES_OPEN: g_call.came = pion_aio_open_file(g_call.io, g_path, (int32_t)strlen(g_path), 0, 1); return g_call.came > 0 ? 1 : (int32_t)g_call.came;
    case DOES_CLOSE: pion_aio_close_file(g_call.io, g_call.h); return 1;
    default: return pion_aio_recv(g_call.io, g_call.h, g_call.p, 1, ms);
  }
}
static int32_t right_answer(int call, int how) {
  switch (how) {
    case HAS_NO_TIME: case IS_LATE: return PION_AIO_E_TIMED_OUT;
    case IS_CANCELED: return PION_AIO_E_CANCELED;
    case IS_CLOSED: return PION_AIO_E_CLOSED;
    default: return call == DOES_SEND || call == DOES_SEND_TO || call == DOES_WRITE ? 0 : call == DOES_READ && how != IS_THERE ? PIECE : 1;
  }
}
static void first_asks(fjob *j) {
  int call = j->limit, how = (int)j->a, waits = how >= IS_BROUGHT, more = call == DOES_SEND && how != IS_THERE;
  int64_t v;
  int32_t r;
  bond b;
  counts_from(0, 0);
  IS(__wrap_pion_chan_recv(g_call.here, &v), 1); /* the other one is at this thread, and waits */
  binds(j, &b);
  int64_t me = this_thread(), gave = pion_aio_test_took(2);
  if (waits) IS(__wrap_pion_chan_send(g_call.go, 1), 1); /* and from here on it goes on as soon as it has a thread */
  if (how == WITH_NO_THREAD) pion_aio_test_no_thread();
  do { /* nobody reads before the other one goes on, so one of several has to wait */
    r = calls_it(call, how, how == HAS_NO_TIME ? 0 : how == IS_LATE ? 5 : -1);
    if (!r) atomic_fetch_add(&g_call.sent, LARGE);
  } while (more && !r && (how >= IS_LATE || !atomic_load(&g_call.begun)));
  atomic_store(&g_call.over, 1);
  IS(r, right_answer(call, how));
  gave = pion_aio_test_took(2) - gave;
  if (how == WITH_NO_THREAD) CHECK(gave <= 1); /* there was none once, and may be one for its next wait */
  else IS(gave, waits && how != BY_ONE_THAT_STAYS);
  IS(pion_aio_test_alone(), gave);
  CHECK(me == this_thread());
  if (call == DOES_READ) CHECK(!memcmp(g_call.p, g_call.much, (size_t)r));
  if (more && waits && how < IS_LATE) IS(pion_aio_shutdown_send(g_call.io, g_call.h), 0);
  unbinds(j, &b);
  if (!waits) IS(__wrap_pion_chan_send(g_call.go, 1), 1);
}
/* All of it came, once, and in order. */
static void takes_all_in(fjob *j) {
  static char x[AT_A_TIME];
  int64_t came = 0;
  no_wait(g_call.raw);
  for (int n; (n = get(g_call.raw, x, sizeof x)) != 0;) {
    if (n < 0) { CHECK(would_block()); IS(pion_aio_sleep(j->io, 1), 0); continue; }
    CHECK(!memcmp(x, g_call.much + came % LARGE, (size_t)n));
    came += n;
  }
  IS(came, atomic_load(&g_call.sent));
}
static void brings_it(fjob *j) {
  int64_t v;
  int how = (int)j->a;
  IS(__wrap_pion_chan_send(g_call.here, 1), 1);
  IS(__wrap_pion_chan_recv(g_call.go, &v), 1);
  atomic_store(&g_call.begun, 1);
  if (how == IS_CANCELED) pion_aio_task_cancel(j[-1].id);
  if (how == IS_CLOSED) pion_aio_close(g_call.io, g_call.h);
  if (how < IS_BROUGHT || how >= IS_LATE) return;
  switch (j->limit) {
    case DOES_RECV: CHECK(put(g_call.raw, "x", 1) == 1); break;
    case DOES_RECEIVE_FROM: /* a busy system may drop one even here */
      while (!atomic_load(&g_call.over)) {
        IS(pion_aio_send_to(g_call.io, g_call.h, "x", 1, g_call.at, -1), 0);
        IS(pion_aio_sleep(j->io, 1), 0);
      }
      break;
    case DOES_ACCEPT: g_call.raw = raw_to(pion_aio_port(g_call.io, g_call.h)); break;
    case DOES_SEND: takes_all_in(j); break;
    default: break; /* that comes by itself */
  }
}
static void one_asks(int call, int how, int by) {
  int64_t io = held_open(1), of = io, l; /* anew, see `test_held_spins` */
  int stay = how == BY_ONE_THAT_STAYS, late;
  if (stay) of = (pion_aio_open)(PION_AIO_FIBERS, 10, 1);
  if (call == DOES_RECV_FAKE) of = pion_aio_fake_open(NULL, 0, 1);
  CHECK((g_call.io = of) > 0);
  g_call.came = g_call.begun = g_call.over = g_call.sent = 0;
  g_call.raw = -1;
  g_call.here = CHAN(1);
  g_call.go = CHAN(1);
  if (call == DOES_READ) file_has(g_call.much, PIECE);
  switch (call) {
    case DOES_RECEIVE_FROM: case DOES_SEND_TO: g_call.h = udp_at(of, "127.0.0.1", g_call.at); break;
    case DOES_READ: case DOES_WRITE: case DOES_OPEN: g_call.h = pion_aio_open_file(of, g_path, (int32_t)strlen(g_path), call == DOES_READ && how != IS_THERE, call == DOES_WRITE); break;
    case DOES_CLOSE: g_call.h = to_close(of, of, how == IS_THERE ? TO_READ : LARGE_GONE, &late); break;
    case DOES_RECV_FAKE: g_call.h = pion_aio_fake_conn(of, -1); IS(pion_aio_fake_feed(of, g_call.h, 2, NULL, 0, 0), 0); break;
    default:
      CHECK((l = pion_aio_listen(of, "127.0.0.1", 9, 0)) > 0);
      g_call.h = call == DOES_ACCEPT ? l : pair_with(of, l, &g_call.raw, call == DOES_SEND && how != IS_THERE ? AT_A_TIME : 0);
  }
  if (call == DOES_SEND && how != IS_THERE) little_room(g_call.h);
#ifndef _WIN32
  if (call == DOES_SEND_TO && how != IS_THERE) pion_aio_test_no_memory(how >= IS_LATE ? -1 : 1);
#endif
  if (how == IS_THERE && call == DOES_RECV) put_there(&g_call.raw, &g_call.h, 1, "x", 1);
  if (how == IS_THERE && call == DOES_ACCEPT) crowd_at(pion_aio_port(of, g_call.h), &g_call.raw, 1);
  if (how == IS_THERE && call == DOES_RECEIVE_FROM) {
    struct pollfd p = {.fd = pion_aio_test_fd(g_call.h), .events = POLLIN};
    do IS(pion_aio_send_to(of, g_call.h, "x", 1, g_call.at, -1), 0); while (poll(&p, 1, 200) != 1);
  }
  fjob j[2] = {{.f = first_asks, .io = stay ? of : io, .a = how, .nth = by, .limit = call}, {.f = brings_it, .io = stay ? of : io, .a = how, .limit = call}};
  if (g_call.h > 0) at_one_thread(io, j, 2, stay);
  else CHECK(call == DOES_READ); /* a file system without `O_DIRECT` */
#ifndef _WIN32
  pion_aio_test_no_memory(0);
#endif
  if (g_call.came > 0) pion_aio_close(of, g_call.came);
  if (g_call.raw >= 0) hang_up(g_call.raw);
  if (of != io) IS(pion_aio_shutdown(of), 0);
  IS(pion_aio_shutdown(io), 0);
  pion_rc_dec(g_call.here);
  pion_rc_dec(g_call.go);
}
/* Another one sends on that connection already, and waits for room. So the one that is bound stands behind it, at another thread than the others, and never
 * goes past. Without any time it does neither. */
static void sends_first(fjob *j) {
  IS(__wrap_pion_chan_send(g_call.here, 1), 1);
  IS(pion_aio_send(j->io, g_call.h, g_call.much, LARGE, -1), 0); /* the line is its own before anybody else has a turn */
}
static void sends_in_line(fjob *j) {
  int64_t v;
  bond b;
  counts_from(0, 0);
  IS(__wrap_pion_chan_recv(g_call.here, &v), 1);
  binds(j, &b);
  int64_t gave = pion_aio_test_took(2);
  IS(pion_aio_send(j->io, g_call.h, g_call.much, PIECE, 0), PION_AIO_E_TIMED_OUT);
  IS(pion_aio_test_took(2), gave);
  IS(__wrap_pion_chan_send(g_call.go, 1), 1); /* only now somebody reads */
  IS(pion_aio_send(j->io, g_call.h, g_call.much, PIECE, -1), 0);
  IS(pion_aio_test_took(2) - gave, !j->a);
  IS(pion_aio_test_alone(), !j->a);
  IS(pion_aio_shutdown_send(j->io, g_call.h), 0);
  unbinds(j, &b);
}
static void reads_both(fjob *j) {
  int64_t v;
  IS(__wrap_pion_chan_recv(g_call.go, &v), 1);
  takes_all_in(j);
}
static void one_behind(int by, int stay) {
  int64_t io = held_open(1), of = stay ? (pion_aio_open)(PION_AIO_FIBERS, 10, 1) : io, l;
  CHECK(of > 0 && (l = pion_aio_listen(of, "127.0.0.1", 9, 0)) > 0);
  g_call.sent = LARGE + PIECE;
  g_call.here = CHAN(1);
  g_call.go = CHAN(1);
  little_room(g_call.h = pair_with(of, l, &g_call.raw, AT_A_TIME));
  fjob j[3] = {{.f = sends_first, .io = of}, {.f = sends_in_line, .io = of, .a = stay, .nth = by}, {.f = reads_both, .io = of}};
  at_one_thread(io, j, 3, stay);
  hang_up(g_call.raw);
  if (stay) IS(pion_aio_shutdown(of), 0);
  IS(pion_aio_shutdown(io), 0);
  pion_rc_dec(g_call.here);
  pion_rc_dec(g_call.go);
}
static void test_held_asks_first(int behind) {
  g_call.p = aligned(PIECE);
  g_call.much = aligned(LARGE + AT_A_TIME);
  CHECK(g_call.p && g_call.much);
  for (uint32_t i = 0; i < LARGE + AT_A_TIME; i++) g_call.much[i] = (char)(i % LARGE * 2654435761u >> 24);
  pion_aio_test_takes(0);
  clock_goes(0); /* or one that the system holds up between two calls has computed for long, and gives them away for that */
  for (int by = BY_STAY; by <= BY_MUTEX; by++) {
    if (behind) for (int stay = 0; stay < 2; stay++) one_behind(by, stay);
    for (int call = 0; call < DOES && !behind; call++)
      for (int how = 0; how < ENDINGS; how++) if (can_end(call, how) && TIMES(1, by == (call + how) % 3)) one_asks(call, how, by);
  }
  clock_goes(-1);
  pion_aio_test_takes(1);
  aligned_free(g_call.p);
  aligned_free(g_call.much);
}
/* Another one waits for a client already, so the one that is bound has to stand in line at the door (`turn_wait`). It gives the others away for that, before
 * anybody comes. `none`: the system has no thread just then. So it stands there among them until it is its turn to ask for clients, and gives them away
 * then: its thread's tasks, whom it told as it came (`door_open`), are not there any more when it leaves. But what it says of itself it has to take back even so,
 * or it stands at the door for good once it is back among them (`held_back` looks). */
static struct { int64_t l, gave; int raw[2]; } g_for_two;
static void stands_at_the_door(fjob *j) {
  counts_from(0, 0);
  if (j->nth) pion_aio_stay(1);
  if (j->a) {
    pion_aio_test_no_thread();
    pion_aio_test_ready(); /* it gives them away for this call already, and is refused */
  }
  CHECK(pion_aio_accept(j->io, g_for_two.l, -1) > 0);
  IS(pion_aio_test_alone(), j->nth);
  if (!j->nth) return;
  pion_aio_stay(-1);
  IS(pion_aio_sleep(j->io, 1), 0);
  CHECK(!pion_aio_test_alone());
}
static void two_come(fjob *j) {
  int port = pion_aio_port(j->io, g_for_two.l);
  for (int i = 0; i < 2; i++) {
    while ((i || !j->a) && pion_aio_test_took(2) == g_for_two.gave) IS(pion_aio_sleep(j->io, 1), 0);
    g_for_two.raw[i] = raw_to(port);
  }
}
static void test_held_door(int none) {
  int64_t io = held_open(1);
  fjob j[3] = {{.f = stands_at_the_door, .io = io}, {.f = stands_at_the_door, .io = io, .a = none, .nth = 1}, {.f = two_come, .io = io, .a = none}};
  g_for_two.l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  g_for_two.gave = pion_aio_test_took(2);
  pion_aio_test_takes(0);
  at_one_thread(io, j, 3, 0);
  pion_aio_test_takes(1);
  for (int i = 0; i < 2; i++) hang_up(g_for_two.raw[i]);
  IS(pion_aio_shutdown(io), 0);
}
/* The line of those that send on one connection, where each of them has a lock, or every second one: it stands there like any other, in its place. */
static void test_held_line(int of) {
  int64_t io = held_open(1);
  g_sends_bound = of;
  test_sends(io, FIBER);
  g_sends_bound = 0;
  IS(pion_aio_shutdown(io), 0);
}
/* One that computes for a moment and calls the library, again and again, and there is something for it each time: it never waits. At each look it is
 * at its thread, and each time it is back before the thread that was called for the others: here that waits for two more of its calls. So with the
 * first call that finds the gate shut the others go first (or leave, where it is bound), or nobody would ever go on with them. Meanwhile it stands in
 * that call, and `io.tasks()` tells in which. */
enum { TAKES_AND_PUTS, TRIES_BOTH, WITH_A_LIMIT, NEVER_WAITS };
static struct { _Atomic int calls, turn; chan *c; } g_never_waits;
static void called_in_vain(int32_t at) {
  if (at != 17) return;
  for (int had = atomic_load(&g_never_waits.calls); atomic_load(&g_never_waits.calls) < had + 2 && !atomic_load(&g_alone.set);) usleep(10);
}
OF_PION pion_pkg_test_fn_goes_round(fjob *j) {
  chan *c = g_never_waits.c;
  int64_t v;
  j->got = j->nth == TAKES_AND_PUTS ? __wrap_pion_chan_recv(c, &v) : __wrap_pion_chan_recv_timeout(c, j->nth == TRIES_BOTH ? 0 : 1000, &v);
  j->got += j->nth == TRIES_BOTH ? __wrap_pion_chan_try_send(c, v) : __wrap_pion_chan_send(c, v);
  atomic_fetch_add(&g_never_waits.calls, 1);
}
static void never_waits(fjob *j) {
  if (j->a) pion_aio_stay(1);
  int32_t lates = pion_aio_test_lates();
  for (int first = 1; first || !atomic_load(&g_alone.set);) {
    pion_pkg_test_fn_goes_round(j);
    IS(j->got, 2);
    if (!first || pion_aio_test_lates() == lates) continue;
    first = 0;
    if (j->a) CHECK(pion_aio_test_alone());
    else IS(atomic_load(&g_never_waits.turn), 1);
  }
  if (j->a) pion_aio_stay(-1);
}
static void has_its_turn(fjob *j) {
  static const char by[] = "\n       test::goes_round\n";
  atomic_store(&g_never_waits.turn, 1);
  char *text = j->a ? NULL : told(), *at = text ? strstr(text, "\n    1  Channel::") : NULL;
  if (text && (!at || strncmp(strchr(at + 1, '\n'), by, strlen(by)))) is_text(text, "in which call it stands", __LINE__);
  free(text);
  atomic_store(&g_alone.set, 1);
}
static void test_held_in_time(void) {
  g_never_waits.c = CHAN(2);
  IS(__wrap_pion_chan_send(g_never_waits.c, 1), 1);
  pion_aio_test_gap(called_in_vain);
  for (int way = 0; way < 2 * NEVER_WAITS; way++) {
    int64_t io = held_open(1);
    fjob j[2] = {{.f = never_waits, .io = io, .a = way & 1, .nth = way >> 1}, {.f = has_its_turn, .io = io, .a = way & 1}};
    atomic_store(&g_never_waits.turn, 0);
    IS(pion_aio_group_enter(io), 0);
    pion_aio_test_takes(0); /* or the system may hold up this thread in between, and the first one finds its gate shut while nobody else is there */
    for (int i = 0; i < 2; i++) fgo(&j[i]);
    pion_aio_test_takes(1);
    pion_aio_group_exit();
    IS(pion_aio_shutdown(io), 0);
  }
  pion_aio_test_gap(NULL);
  pion_rc_dec(g_never_waits.c);
}
/* A program that asks for them by name: whoever opens a group runs tasks, too, and is not taken over from. All others are. */
static void is_held_if_hired(fjob *j) {
  IS(pion_aio_sleep(j->io, 1), 0);
  if (g_alone.opener == this_thread()) return;
  until_alone();
  atomic_fetch_add(&g_alone.set, 1);
}
/* There one that is bound waits among the others, and counts for that thread, until it is alone. Once nothing binds it any more and it has been back, it can
 * be held up again. */
static void is_held_bound(fjob *j) {
  IS(pion_aio_sleep(j->io, 1), 0);
  if (g_alone.opener == this_thread() || atomic_exchange(&g_alone.begun, 1)) return;
  pion_aio_stay(1);
  IS(pion_aio_sleep(j->io, 1), 0);
  until_alone();
  pion_aio_stay(-1);
  is_held_if_hired(j);
}
static void test_held_by_name(int bound) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 1000, bound ? 2 : 3);
  CHECK(io > 0);
  g_alone.opener = this_thread();
  atomic_store(&g_alone.set, 0);
  while (g_alone.set < (bound ? 1 : 5)) {
    fjob j[12];
    atomic_store(&g_alone.begun, 0);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 12; i++) { j[i] = (fjob){.f = bound ? is_held_bound : is_held_if_hired, .io = io}; fgo(&j[i]); }
    pion_aio_group_exit();
  }
  IS(pion_aio_shutdown(io), 0);
}
/* ---- Alone at its thread, it opens a group ---- */
/* By name it is a guest of its Io there, as a thread without tasks is. What it starts lies at that very thread, and has to begin right there: all others are at something that
 * never waits, and is over only once that has begun. (What starts in an Io that `Auto` opened lies at a thread that it hired, see `group_home`.) */
static struct { _Atomic int alone, there, begun; } g_by_itself;
static void only_gives_way(fjob *j) {
  atomic_fetch_add(&g_by_itself.there, 1);
  UNTIL(atomic_load(&g_by_itself.there) == 2); /* so each of the two has a thread */
  while (!atomic_load(&g_by_itself.begun)) IS(pion_aio_sleep(j->io, 0), 0);
}
static void is_begun(fjob *j) { (void)j; atomic_store(&g_by_itself.begun, 1); }
static void opens_alone(fjob *j) {
  fjob k = {.f = is_begun, .io = j->io};
  pion_aio_stay(1);
  UNTIL(pion_aio_test_alone());
  atomic_store(&g_by_itself.alone, 1);
  UNTIL(atomic_load(&g_by_itself.there) == 2);
  IS(pion_aio_group_enter(j->io), 0);
  fgo(&k);
  pion_aio_group_exit();
  CHECK(pion_aio_test_alone());
  pion_aio_stay(-1);
}
static void test_held_opens(void) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 1000, 2);
  fjob j[3] = {{.f = opens_alone, .io = io}, {.f = only_gives_way, .io = io}, {.f = only_gives_way, .io = io}};
  CHECK(io > 0);
  atomic_store(&g_by_itself.alone, 0);
  atomic_store(&g_by_itself.there, 0);
  atomic_store(&g_by_itself.begun, 0);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j[0]);
  UNTIL(atomic_load(&g_by_itself.alone)); /* this thread begins none until then, so that one is at the one that the Io hired */
  pion_aio_test_takes(0);            /* and the other two keep theirs */
  fgo(&j[1]);
  fgo(&j[2]);
  pion_aio_group_exit();
  pion_aio_test_takes(1);
  IS(pion_aio_shutdown(io), 0);
}
#ifndef _WIN32
/* In the child there are no others, so it goes on by itself, and may do whatever a thread does. */
static void child_of_held(void) {
  CHECK(pion_aio_test_alone());
  needs_all(IN_CHILD(1));
}
static void forks_held(fjob *j) {
  until_alone();
  child_does(forks(), child_of_held);
  pion_aio_test_takes(0); /* or the system may hold up this one just behind the wait, and it is alone again */
  IS(pion_aio_sleep(j->io, 1), 0);
  CHECK(!pion_aio_test_alone());
  pion_aio_test_takes(1);
}
static void test_held_fork(void) {
  int64_t io = held_open(1);
  fjob j = {.f = forks_held, .io = io}, other = {.f = counts_one, .io = io};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  fgo(&other);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
}
/* So may one that is bound, as often as it likes. It has nobody there whom it would have to give away before it waits, not even one that could always go on in the parent (`beside`): no thread is called. */
static void calls_in_child(void) {
  int64_t gave = pion_aio_test_took(2);
  for (int i = 0; i < 1000; i++) {
    looks_in_vain(g_beside.io);
    IS(pion_aio_write_at(g_beside.io, g_beside.file, 0, "x", 1), 0);
    IS(pion_aio_check(g_beside.io), 0);
  }
  IS(pion_aio_sleep(g_beside.io, 1), 0);
  files_there(g_beside.io, 0);
  IS(pion_aio_test_took(2), gave);
}
static void forks_bound(fjob *j) {
  bond b;
  binds(j, &b);
  child_does(forks(), calls_in_child);
  g_beside.over = 1;
  unbinds(j, &b);
}
static void goes_beside(fjob *j) { while (!g_beside.over) IS(pion_aio_check(j->io), 0); }
static void test_held_fork_bound(int how, int beside) {
  int64_t io = g_beside.io = held_open(1);
  g_beside.over = 0;
  file_has("x", 1);
  CHECK((g_beside.door = pion_aio_listen(io, "127.0.0.1", 9, 0)) > 0);
  CHECK((g_beside.file = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 0, 1)) > 0);
  pion_aio_test_takes(0);
  at_one_thread(io, (fjob[]){{.f = forks_bound, .io = io, .nth = how}, {.f = goes_beside, .io = io}}, 1 + beside, 0);
  pion_aio_test_takes(1);
  IS(pion_aio_shutdown(io), 0);
}
#endif
/* The next thread, too, can tell of a task that has no stack left, and so can the one before, which has no other task by then. */
#if !defined(__SANITIZE_THREAD__) && !defined(__SANITIZE_ADDRESS__)
#define NO_STACK_LEFT "a task needs more stack than the 8 MiB it has"
#ifdef _WIN32
static void needs_more(fjob *j) { j->got = goes_deep(3999); }
#endif
static void needs_more_there(fjob *j) {
  if (j->nth) {
    IS(pion_aio_sleep(j->io, 1), 0);
    until_alone();
    if (j->a) needs_more(j);
    return;
  }
  for (int64_t me = this_thread(); me == this_thread();) IS(pion_aio_sleep(j->io, 1), 0);
  if (!j->a) needs_more(j);
}
static void told_of_it(int alone) {
  int64_t io = held_open(1);
  fjob j[2];
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = needs_more_there, .io = io, .nth = i, .a = alone}; fgo(&j[i]); }
  pion_aio_group_exit();
}
#ifdef _WIN32
/* There is no `fork`, so another process does it: this program once more, with that as its only word. */
#define TOLD_OF_IT "--told-of-it-"
static void test_held_stack(int alone) {
  char self[500], line[600], said[2000] = "";
  SECURITY_ATTRIBUTES passes_on = {.nLength = sizeof passes_on, .bInheritHandle = TRUE};
  STARTUPINFOA as = {.cb = sizeof as, .dwFlags = STARTF_USESTDHANDLES};
  PROCESS_INFORMATION other;
  HANDLE out;
  DWORD n = GetModuleFileNameA(NULL, self, sizeof self), how, all = 0;
  CHECK(n && n < sizeof self);
  snprintf(line, sizeof line, "\"%s\" " TOLD_OF_IT "%d", self, alone);
  CHECK(CreatePipe(&out, &as.hStdError, &passes_on, 0));
  CHECK(CreateProcessA(NULL, line, NULL, NULL, TRUE, 0, NULL, NULL, &as, &other));
  CloseHandle(as.hStdError);
  while (all < sizeof said - 1 && ReadFile(out, said + all, sizeof said - 1 - all, &n, NULL)) all += n; /* until it is over */
  IS(WaitForSingleObject(other.hProcess, 20000), WAIT_OBJECT_0);
  CHECK(GetExitCodeProcess(other.hProcess, &how));
  if (!strstr(said, NO_STACK_LEFT) || strstr(said, "hardly room")) { fprintf(stderr, "it said: %s\n", said); test_failed(); } /* room for that belongs to a thread, see `stack_begins` */
  IS(how, EXCEPTION_STACK_OVERFLOW);
  CloseHandle(out);
  CloseHandle(other.hThread);
  CloseHandle(other.hProcess);
}
#else
static void told_of_it_there(void) { told_of_it(0); }
static void told_of_it_alone(void) { told_of_it(1); }
static void test_held_stack(int alone) { ends_behind(NULL, alone ? told_of_it_alone : told_of_it_there, GUARD_HIT, NO_STACK_LEFT); }
#endif
#endif
/* ---- What `io.tasks()` says meanwhile ---- */
static void until_says(const char *what) {
  for (int i = 0;; i++) {
    char *text = told();
    int is = strstr(text, what) != NULL;
    SAY_WHY(i == 5000, "it says\n%s\nand nowhere\n%s\n", text, what);
    free(text);
    if (is) break;
    usleep(50);
  }
}
/* Somebody asks, and at one piece of that something becomes of the task that keeps the thread: another thread takes over from it; or it is alone already,
 * and goes to wait among the others; or it is bound, and gives them away to wait alone, or keeps them since the system has no thread. It stopped in `stood`
 * before that, for the one beside it, and is never told to wait there now. */
enum { IS_TAKEN, GOES_BACK, GIVES, KEEPS, STRAYS };
static struct { int way, piece; int64_t took; _Atomic int stood, go; } g_strays;
OF_PION pion_pkg_test_fn_stood(fjob *j) { int64_t v; j->got = 1 + __wrap_pion_chan_recv(j->out, &v); }
static void lets_go_on(fjob *j) {
  IS(__wrap_pion_chan_send(j->out, 1), 1);
  pion_pkg_test_fn_naps(j);
}
static void strays(fjob *j) {
  int binds = g_strays.way >= GIVES;
  pion_pkg_test_fn_stood(j);
  pion_aio_stay(binds);
  if (g_strays.way == GOES_BACK) { pion_aio_test_takes(2); until_alone(); pion_aio_test_takes(0); }
  int64_t me = this_thread();
  atomic_store(&g_strays.stood, 1);
  if (g_strays.way == IS_TAKEN) { until_alone(); pion_aio_test_takes(0); atomic_store(&g_strays.stood, 2); }
  UNTIL(atomic_load(&g_strays.go));
  if (g_strays.way == KEEPS) pion_aio_test_no_thread();
  pion_pkg_test_fn_takes(j);
  if (binds) CHECK(me == this_thread() && pion_aio_test_alone() == (g_strays.way == GIVES));
  pion_aio_stay(-binds);
}
#define AT_TAKES "\n    1  Channel::recv\n       test::takes\n"
static void strays_now(void) {
  if (g_strays.way == IS_TAKEN) {
    pion_aio_test_takes(2);
    UNTIL(atomic_load(&g_strays.stood) == 2);
    return;
  }
  atomic_store(&g_strays.go, 1);
  if (g_strays.way != GIVES) { until_says(AT_TAKES); return; }
  UNTIL(pion_aio_test_took(0) > g_strays.took);
}
static void strays_at(const void *from, size_t n) {
  (void)from, (void)n;
  if (g_strays.piece-- > 0) return;
  pion_aio_test_on_piece(NULL, 0);
  strays_now();
}
/* On Windows each round of these two takes longer than elsewhere, and all are gone through twice, for GCC and for MSVC: as few as with a sanitizer */
#ifdef _WIN32
#define TOLD_TIMES(all, some) (some)
#else
#define TOLD_TIMES TIMES
#endif
static void test_held_told(void) {
#define AT_NAPS(n) "\n    " n "  aio::Io::sleep\n       test::naps\n"
  int32_t made;
  int64_t io = held_open(1);
  chan *c = CHAN(1), *goes = CHAN(1);
  pion_aio_test_hands(0, &made); /* nobody rests, so that the system is asked for each */
  for (int i = 0; i < STRAYS; i++)
    for (int at = TOLD_TIMES(0, i), more = 1; more; at += TOLD_TIMES(1, TSAN ? 2 * STRAYS : STRAYS)) { /* there each fourth or eighth piece, and others for each of these */
      fjob beside = {.f = lets_go_on, .io = io, .out = goes}, last = {.f = pion_pkg_test_fn_naps, .io = io}, j = {.f = strays, .io = io, .in = c, .out = goes};
      pion_aio_test_takes(0);
      g_strays.way = i;
      g_strays.piece = at;
      atomic_store(&g_strays.stood, 0);
      atomic_store(&g_strays.go, 0);
      IS(pion_aio_group_enter(io), 0);
      fgo(&j);
      fgo(&beside);
      UNTIL(atomic_load(&g_strays.stood) == 1);
      g_strays.took = pion_aio_test_took(0);
      pion_aio_test_on_piece(strays_at, 0);
      char *text = told();
      more = g_strays.piece < 0;
      if (strstr(text, "test::stood") || strstr(text, "waiting, it cannot")) is_text(text, "where it is", __LINE__);
      free(text);
      if (!more) { pion_aio_test_on_piece(NULL, 0); strays_now(); }
      atomic_store(&g_strays.go, 1);
      if (i != GIVES) until_says(AT_TAKES); /* it is among the others again, */
      fgo(&last);
      until_says(AT_NAPS("2"));
      if (i != GIVES) until_says(AT_TAKES); /* also once its thread goes on with one of these */
      IS(__wrap_pion_chan_send(c, 1), 1);
      pion_aio_task_cancel(beside.id);
      pion_aio_task_cancel(last.id);
      pion_aio_group_exit();
    }
  pion_aio_test_takes(1);
  pion_aio_test_hands(-1, &made);
  pion_rc_dec(c);
  pion_rc_dec(goes);
  IS(pion_aio_shutdown(io), 0);
}
/* At the thread that has taken over one task stops in the middle of a switch, so nobody knows where it waits. Which one runs there that thread says, not
 * the one before. And whoever is held may ask itself, and is told where. */
static void asks_alone(fjob *j) {
  until_alone();
  UNTIL(g_where == 1);
  pion_pkg_test_fn_asks(j);
  CHECK(pion_aio_test_alone());
}
static void test_held_told_between(void) {
  int64_t io = held_open(1);
  fjob j[] = {{.f = asks_alone, .io = io}, {.f = pion_pkg_test_fn_stops, .io = io, .in = CHAN(1)}};
  g_where = 0;
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) fgo(&j[i]);
  UNTIL(j[0].got);
  char *text = (char *)(uintptr_t)j[0].a;
  if (!strstr(text, "\n    1  running\n       aio::Io::tasks\n       test::asks\n") || !strstr(text, "waiting, but the system holds up its thread") ||
      strstr(text, "test::takes")) is_text(text, "both", __LINE__);
  free(text);
  g_where = 2;
  until_says("\n    1  Channel::recv\n       test::takes\n       test::stops\n");
  __wrap_pion_chan_close(j[1].in);
  UNTIL(g_where == 3);
  g_where = 4;
  pion_aio_group_exit();
  pion_rc_dec(j[1].in);
  IS(pion_aio_shutdown(io), 0);
}
/* Each goes down to where it waits by the three bits of a number, and then by the same three again. So a place that is made of two waits shows two
 * numbers. Threads lose their tasks all the while. */
enum { PATHS = 24 };
static __attribute__((noinline)) void wipes(int us) { /* what lay there on the stack */
  volatile char deep[3000];
  for (size_t i = 0; i < sizeof deep; i += 8) deep[i] = 1;
  works(us);
}
/* `stay` and `send` come from a function of Pion, too, as in each program: a call that is late lets the others go first, so one may stand there as
 * well, and `io.tasks()` tells a place by such functions alone. */
OF_PION pion_pkg_test_fn_stays(fjob *j, int32_t by) { pion_aio_stay(by); j->got = by; }
static void goes_down(fjob *j) {
  unsigned x = (unsigned)j->nth * 2654435761u | 1;
  while (!atomic_load(&g_alone.set)) {
    unsigned n = any(&x, 8), binds = !any(&x, 8);
    pion_pkg_test_fn_stays(j, (int32_t)binds);
    j->a = 64 | n << 3 | n;
    pion_pkg_test_fn_left(j);
    pion_pkg_test_fn_stays(j, -(int32_t)binds);
    wipes((int)any(&x, 50));
    pion_pkg_test_fn_sends(j);
    IS(j->got, 2);
  }
}
static int paths_told(const char *text) {
  static const char wait[] = "  Channel::recv\n", line[] = "       test::";
  int n = 0;
  for (const char *p = text; (p = strstr(p, wait)); n++) {
    char is[9] = {0};
    p += strlen(wait);
    for (int i = 0; i < 8; i++) {
      CHECK(!strncmp(p, line, strlen(line)));
      is[i] = p[strlen(line)];
      p = strchr(p, '\n') + 1;
    }
    if (is[0] != 't' || strncmp(is + 1, is + 4, 3) || is[7] != 'l' || !strncmp(p, line, strlen(line))) is_text(text, "one number each", __LINE__);
  }
  if (strstr(text, "waiting, it cannot be told where")) is_text(text, "where it waits", __LINE__);
  return n;
}
static void test_held_told_by_chance(int32_t cores) {
  int64_t io = held_open(cores), was[3];
  chan *c = CHAN(TOKENS);
  fjob j[PATHS];
  int all = 0;
  unsigned x = by_chance();
  for (int i = 0; i < TOKENS; i++) IS(__wrap_pion_chan_send(c, 1), 1);
  for (int i = 0; i < 3; i++) was[i] = pion_aio_test_took(i);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < PATHS; i++) { j[i] = (fjob){.f = goes_down, .io = io, .in = c, .out = c, .nth = (int32_t)any(&x, 1 << 20)}; fgo(&j[i]); }
  pion_aio_test_takes(2);
  for (int more = 1; more;) {
    char *text = told();
    all += paths_told(text);
    free(text);
    more = all < TOLD_TIMES(200, 40);
    for (int i = 0; i < 3; i++) more |= pion_aio_test_took(i) - was[i] < TOLD_TIMES(20, 10);
  }
  pion_aio_test_takes(1);
  atomic_store(&g_alone.set, 1);
  pion_aio_group_exit();
  pion_rc_dec(c);
  IS(pion_aio_shutdown(io), 0);
}
/* ---- The first call of one that was left alone waits ---- */
/* It goes to the others for that, and waits there as one of them. Nobody takes over then, so they go on only if it does not hold up that thread, too. What a call
 * looks at behind `CALL` has to be that thread's: with `-fPIC` GCC 16 asked where the data of a thread lies before `comes_in`, and only once. A `Batch` is not
 * among these: whoever has one waits with its thread, and gives the others away for that. */
static const struct { void (*f)(fjob *); const char *says; } g_first[] = {
  {pion_pkg_test_fn_takes, AT_TAKES},
  {pion_pkg_test_fn_takes_soon, "\n    1  Channel::recv_timeout\n       test::takes_soon\n"},
  {pion_pkg_test_fn_sends, "\n    1  Channel::send\n       test::sends\n"},
  {pion_pkg_test_fn_locks, "\n    1  Mutex::lock\n       test::locks\n"},
  {pion_pkg_test_fn_naps, AT_NAPS("1")},
  {pion_pkg_test_fn_reads, "\n    1  aio::Io::recv\n       test::reads\n"},
  {pion_pkg_test_fn_gathers, "\n    1  aio::Io::group\n       test::gathers\n"}};
enum { FIRSTS = sizeof g_first / sizeof *g_first };
static void waits_there_first(fjob *j) {
  int64_t me = this_thread();
  left_alone();
  g_first[j->nth].f(j);
  CHECK(me != this_thread());
}
static void turns_meanwhile(fjob *j) {
  for (; !atomic_load(&g_alone.over); atomic_fetch_add(&g_alone.begun, 1)) IS(pion_aio_sleep(j->io, 1), 0);
}
static void test_held_waits_first(void) {
  int64_t io = held_open(1), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  for (int i = 0; i < FIRSTS; i++) {
    int raw;
    lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
    fjob j = {.f = waits_there_first, .io = io, .a = pair(io, l, &raw), .in = CHAN(1), .out = CHAN(1), .m = &m, .nth = i}, beside = {.f = turns_meanwhile, .io = io};
    IS(__wrap_pion_chan_send(j.out, 1), 1);
    atomic_store(&g_alone.over, 0);
    IS(pion_aio_group_enter(io), 0);
    __wrap_pion_mutex_lock(&m);
    fgo(&j);
    fgo(&beside);
    until_says(g_first[i].says);
    int went = atomic_load(&g_alone.begun);
    UNTIL(atomic_load(&g_alone.begun) > went + 3);
    if (g_first[i].f == pion_pkg_test_fn_naps) pion_aio_task_cancel(j.id);
    __wrap_pion_mutex_unlock(&m);
    hang_up(raw);
    __wrap_pion_chan_close(j.in);
    __wrap_pion_chan_close(j.out);
    atomic_store(&g_alone.over, 1);
    pion_aio_group_exit();
    IS(j.got, g_first[i].f == pion_pkg_test_fn_naps ? PION_AIO_E_CANCELED : 1);
    pion_aio_close(io, j.a);
    pion_rc_dec(j.in);
    pion_rc_dec(j.out);
  }
  pion_aio_test_takes(1);
  pion_aio_close(io, l);
  IS(pion_aio_shutdown(io), 0);
}
typedef struct { _Atomic int held, release; } checked_st;
static void held_checked_spin(fjob *j) {
  checked_st *st = (checked_st *)(uintptr_t)j->a;
  IS(pion_aio_check(j->io), 0);
  until_alone();
  atomic_store(&st->held, 1);
  while (!atomic_load(&st->release)) usleep(100);
}
static void held_checked_obs(fjob *j) {
  checked_st *st = (checked_st *)(uintptr_t)j->a;
  while (!atomic_load(&st->held)) IS(pion_aio_sleep(j->io, 1), 0);
  IS(pion_aio_test_checking(), 0);
  atomic_store(&st->release, 1);
}
static void test_held_checked(void) {
  checked_st st = {0};
  int64_t io = held_open(2);
  fjob spin = {.f = held_checked_spin, .io = io, .a = (int64_t)(uintptr_t)&st};
  fjob obs = {.f = held_checked_obs, .io = io, .a = (int64_t)(uintptr_t)&st};
  pion_aio_test_takes(1);
  IS(pion_aio_group_enter(io), 0);
  fgo(&spin);
  fgo(&obs);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
}

/* ---- Direct I/O and tasks sentinel under takeover ---- */
static void direct_io_worker(fjob *j) {
  int64_t f = j->a;
  char *w = aligned(4096), *r = aligned(4096);
  for (int i = 0; i < 4096; i++) w[i] = (char)(i * 13 + 7);
  for (int round = 0; round < 8; round++) {
    w[0] = (char)round;
    int32_t e = pion_aio_write_at(j->io, f, 0, w, 4096);
    if (e == -EINVAL) break; /* disk sector > 4096 */
    IS(e, 0);
    memset(r, 0, 4096);
    IS(pion_aio_read_at(j->io, f, 0, r, 4096), 4096);
    CHECK(!memcmp(w, r, 4096));
    j->got++;
  }
  aligned_free(w);
  aligned_free(r);
  atomic_store(&g_alone.set, 1);
}
static void test_held_direct_io(void) {
  int64_t io = held_open(1);
  int64_t f = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 1, 3);
  if (f < 0) { IS(pion_aio_shutdown(io), 0); return; } /* file system lacks O_DIRECT */
  int64_t took0 = pion_aio_test_took(0);
  fjob spin = {.f = keeps_round, .io = io}, work = {.f = direct_io_worker, .io = io, .a = f};
  IS(pion_aio_group_enter(io), 0);
  fgo(&spin);
  fgo(&work);
  pion_aio_group_exit();
  CHECK(pion_aio_test_took(0) > took0);
  pion_aio_close(io, f);
  IS(pion_aio_shutdown(io), 0);
}
static void spins_for_sentinel(fjob *j) {
  (void)j;
  until_alone();
  atomic_store(&g_alone.begun, 1);
  UNTIL(atomic_load(&g_alone.set));
}
/* Runtime check that at most 1 task reports `running` while a thread is held (the exact `nth == NUMBERS` vs `nth == 0`
 * distinction for newly-moved tasks is covered exhaustively by `pion_aio_tasks_model.py` and `tools/test_aio_tasks.py`). */
static void test_held_tasks_sentinel(void) {
  int64_t io = held_open(1);
  fjob spin = {.f = spins_for_sentinel, .io = io}, naps[4];
  atomic_store(&g_alone.begun, 0);
  atomic_store(&g_alone.set, 0);
  IS(pion_aio_group_enter(io), 0);
  fgo(&spin);
  for (int i = 0; i < 4; i++) { naps[i] = (fjob){.f = pion_pkg_test_fn_naps, .io = io}; fgo(&naps[i]); }
  UNTIL(atomic_load(&g_alone.begun));
  usleep(10000);
  char *text = told();
  int running = 0;
  for (const char *p = text; (p = strstr(p, "  running\n")); p += 10) {
    const char *q = p;
    while (q > text && q[-1] >= '0' && q[-1] <= '9') q--;
    running += atoi(q);
  }
  if (running > 1) is_text(text, "at most 1 running", __LINE__);
  free(text);
  atomic_store(&g_alone.set, 1);
  for (int i = 0; i < 4; i++) pion_aio_task_cancel(naps[i].id);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
}

/* Echo peer + workers that keep transferring until BOTH >= 128 KiB transferred AND `g_held_data_need` takeovers happened:
 * verifies socket data integrity and pending registrations (epoll / kqueue / io_uring) across relentless takeovers. */
enum { RING_DATA_BYTES = 128 << 10, RING_DATA_TAKEN = 100 };
static _Atomic int64_t g_ring_data_took0, g_ring_data_need;
static void *ring_echo_peer(void *p) {
  int fd = *(int *)p;
  uint8_t buf[2048];
  for (;;) {
    int n = get(fd, (char *)buf, sizeof buf);
    if (n <= 0) break;
    if (put(fd, (char *)buf, (size_t)n) != n) break;
  }
  return NULL;
}
static void ring_io_task(fjob *j) {
  uint8_t wbuf[2048], rbuf[2048];
  int total = 0;
  int64_t need = atomic_load(&g_ring_data_took0) + atomic_load(&g_ring_data_need);
  while (total < RING_DATA_BYTES || pion_aio_test_took(0) < need) {
    int n = (int)sizeof wbuf;
    for (int i = 0; i < n; i++) wbuf[i] = (uint8_t)(j->nth * 37 + (total + i) * 13 + 7);
    IS(pion_aio_send(j->io, j->a, wbuf, n, 20000), 0);
    int got = 0;
    while (got < n) {
      int32_t r = pion_aio_recv(j->io, j->a, rbuf + got, n - got, 20000);
      CHECK(r > 0);
      got += r;
    }
    CHECK(!memcmp(wbuf, rbuf, (size_t)n));
    total += n;
  }
  if (atomic_fetch_add(&g_alone.begun, 1) + 1 == 4) atomic_store(&g_alone.set, 1);
}
static void ring_data_spin(fjob *j) {
  while (!atomic_load(&g_alone.set)) {
    if (this_thread() != g_alone.opener) works(2000);
    IS(pion_aio_sleep(j->io, 0), 0);
  }
}
static void ring_data_body(int64_t io, void *arg) {
  int64_t need = arg ? *(int64_t *)arg : RING_DATA_TAKEN;
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), c[4];
  int raw[4];
  pthread_t th[4];
  fjob ioj[4], sp[2];
  for (int i = 0; i < 4; i++) {
    c[i] = pair(io, l, &raw[i]);
    CHECK(!pthread_create(&th[i], NULL, ring_echo_peer, &raw[i]));
  }
  atomic_store(&g_ring_data_took0, pion_aio_test_took(0));
  atomic_store(&g_ring_data_need, need);
  atomic_store(&g_alone.begun, 0);
  atomic_store(&g_alone.set, 0);
  pion_aio_test_takes(2);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 4; i++) { ioj[i] = (fjob){.f = ring_io_task, .io = io, .a = c[i], .nth = i}; fgo(&ioj[i]); }
  for (int i = 0; i < 2; i++) { sp[i] = (fjob){.f = ring_data_spin, .io = io}; fgo(&sp[i]); }
  pion_aio_group_exit();
  pion_aio_test_takes(1);
  for (int i = 0; i < 4; i++) {
    pion_aio_close(io, c[i]);
    shutdown(raw[i], SHUT_RDWR);
    CHECK(!pthread_join(th[i], NULL));
    hang_up(raw[i]);
  }
  pion_aio_close(io, l);
}
static void test_held_data(void) {
  int64_t io = held_open(2), need = TIMES(50, 20);
  ring_data_body(io, &need);
  IS(pion_aio_shutdown(io), 0);
}

/* The kernel is asked once in `TURN` turns, as long as there is something else to do. While they take long that would be late for whoever waits for it, so then it
 * is asked at each (`sched_turn`), as `stall_watch` tells the thread. Beside two that wake each other and have the thread for 5 ms before each wake another one sleeps
 * twelve times in a row for 1 ms, or gets twelve bytes that are there already, with a call for each. One more is always in line, or `Auto` would have nothing else to
 * do now and then. Or one only stands in line, where the two went in front 32 times as long as they were quick, until all of a sudden they are not: then they go
 * behind it (`line_first`). `by_name`: with one core and nobody who could take over (`fiber_alone`). */
enum { SLEEPS, HEARS, STANDS_IN_LINE };
static struct { _Atomic int us, turns, over; int64_t c; } g_long;
static void long_beside(fjob *j) {
  int64_t v;
  for (int i = 0, over = 0; !over; i++) {
    if (i || j->nth) IS(__wrap_pion_chan_recv(j->in, &v), 1);
    over = atomic_load(&g_long.over);
    if (!over) has_thread(atomic_load(&g_long.us));
    atomic_fetch_add(&g_long.turns, 1);
    IS(__wrap_pion_chan_send(j->out, 1), 1);
  }
}
static void always_beside(fjob *j) {
  chan *none = CHAN(1);
  (void)j;
  while (!atomic_load(&g_long.over)) gives_way(none);
  pion_rc_dec(none);
}
static void one_beside(fjob *j) {
  chan *none = CHAN(1);
  char b;
  if (j->a == STANDS_IN_LINE) { /* they are quick at first, and nobody else has more than one turn for 32 of theirs */
    for (int i = 0; i < 200; i++) gives_way(none);
    atomic_store(&g_long.us, 5000);
  }
  int had = atomic_load(&g_long.turns);
  for (int i = 0; i < (j->a == STANDS_IN_LINE ? 1 : 12); i++) {
    if (j->a == SLEEPS) IS(pion_aio_sleep(j->io, 1), 0);
    else if (j->a == HEARS) IS(pion_aio_recv(j->io, g_long.c, &b, 1, 20000), 1);
    else gives_way(none);
  }
  j->got = atomic_load(&g_long.turns) - had;
  atomic_store(&g_long.over, 1);
  pion_rc_dec(none);
}
static void test_held_asked(int way, int by_name) {
  int64_t io = by_name ? (pion_aio_open)(PION_AIO_FIBERS, 1000, 1) : held_open(1), l = pion_aio_listen(io, "127.0.0.1", 9, 0), turns = INT64_MAX;
  int raw;
  CHECK(io > 0 && l > 0);
  g_long.c = pair(io, l, &raw);
  for (int round = 0; turns > (way == STANDS_IN_LINE ? 16 : 48); round++) { /* the system may hold up `stall_watch` */
    SAY_WHY(round == 20, "it went on behind %lld turns of the two\n", (long long)turns);
    chan *c[2] = {CHAN(2), CHAN(2)};
    fjob j[4] = {[2] = {.f = one_beside, .io = io, .a = way}, {.f = always_beside, .io = io}};
    atomic_store(&g_long.us, way == STANDS_IN_LINE ? 0 : 5000);
    atomic_store(&g_long.turns, 0);
    atomic_store(&g_long.over, 0);
    if (way == HEARS) IS(put(raw, "abcdefghijkl", 12), 12);
    for (int i = 0; i < 2; i++) j[i] = (fjob){.f = long_beside, .io = io, .in = c[i], .out = c[i ^ 1], .nth = i};
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 3 + (way != STANDS_IN_LINE); i++) fgo(&j[i]);
    pion_aio_group_exit();
    turns = j[2].got;
    if (getenv("SHOW")) fprintf(stderr, "way %d%s: it went on behind %lld turns of the two\n", way, by_name ? ", by name" : "", (long long)turns);
    for (int i = 0; i < 2; i++) pion_rc_dec(c[i]);
  }
  pion_aio_close(io, g_long.c);
  hang_up(raw);
  pion_aio_close(io, l);
  IS(pion_aio_shutdown(io), 0);
}
/* Few turns between two looks of `stall_watch` say nothing about how long each took where the thread had nothing to do meanwhile (`paused`). It is not told then that
 * they take long, or one with little to do would ask the kernel at each. Here each look finds it busy, and in between it slept for a moment. */
int32_t pion_aio_test_look_told(void);
static void rests_between(fjob *j) {
  int64_t v;
  for (int i = 0, is; i < 6; i++) {
    IS(pion_aio_sleep(j->io, 1), 0);
    pion_aio_test_took_long(j->out, 0); /* or the next look is told so by its own turn */
    IS(__wrap_pion_chan_send(j->out, 1), 1); /* so that it has had some turns since the last look */
    IS(__wrap_pion_chan_recv(j->in, &v), 1);
    UNTIL((is = pion_aio_test_look_told()) != 0);
    j->got += is == 2;
  }
  IS(__wrap_pion_chan_send(j->out, 0), 1);
}
static void answers_there(fjob *j) {
  for (int64_t v;;) {
    IS(__wrap_pion_chan_recv(j->in, &v), 1);
    if (!v) return;
    pion_aio_test_took_long(j->out, 0);
    IS(__wrap_pion_chan_send(j->out, 1), 1);
  }
}
static void test_held_rested(int by_name) {
  int64_t io = by_name ? (pion_aio_open)(PION_AIO_FIBERS, 1000, 1) : held_open(1), told = 1;
  CHECK(io > 0);
  for (int round = 0; told; round++) { /* the system may hold it up for two looks, and then it is told rightly */
    SAY_WHY(round == 40, "one that slept between two looks was told %lld of 6 times that its turns take long\n", (long long)told);
    chan *c[2] = {CHAN(1), CHAN(1)};
    fjob j[2];
    for (int i = 0; i < 2; i++) j[i] = (fjob){.f = i ? answers_there : rests_between, .io = io, .in = c[i], .out = c[i ^ 1]};
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 2; i++) fgo(&j[i]);
    pion_aio_group_exit();
    told = j[0].got;
    if (getenv("SHOW")) fprintf(stderr, "rested%s: told %lld of 6 times\n", by_name ? ", by name" : "", (long long)told);
    for (int i = 0; i < 2; i++) pion_rc_dec(c[i]);
  }
  IS(pion_aio_shutdown(io), 0);
}
/* `stall_watch` goes off once no thread has anything to do, so whoever goes on calls it. With one core by name (`tasks_go_on`) that is a thread that gets its first
 * task, and one with tasks that has slept. Each round here begins when it has gone off. One task has the thread for 10 ms by turns: at once; behind a nap, and then the
 * thread has made no switch since that, as it would without one (`paused`); or behind a byte that comes only once `stall_watch` has gone off again, while all sleep. Beside it
 * another one, or with FROM_THE_START whoever opened the group, sleeps for 25 ms and gets a byte: behind a few of these turns, not behind 32. */
enum { FROM_THE_START, BEHIND_A_NAP, ONCE_OFF };
static struct { _Atomic int begun, turns, over; int64_t c[2]; int raw[2]; } g_off;
static void long_from_rest(fjob *j) {
  char b;
  atomic_fetch_add(&g_off.begun, 1);
  if (j->a == BEHIND_A_NAP) IS(pion_aio_sleep(j->io, 2), 0);
  if (j->a == ONCE_OFF) IS(pion_aio_recv(j->io, g_off.c[0], &b, 1, 20000), 1);
  IS(put(g_off.raw[1], "!", 1), 1);
  while (!atomic_load(&g_off.over)) {
    has_thread(10000);
    atomic_fetch_add(&g_off.turns, 1);
    IS(pion_aio_check(j->io), 0);
  }
}
static void waits_from_rest(fjob *j) {
  char b;
  atomic_fetch_add(&g_off.begun, 1);
  if (j->a != ONCE_OFF) IS(pion_aio_sleep(j->io, 25), 0);
  IS(pion_aio_recv(j->io, g_off.c[1], &b, 1, 20000), 1);
  atomic_store(&g_off.over, 1);
}
static void *sends_once_off(void *v) {
  UNTIL(atomic_load(&g_off.begun) == 2);
  UNTIL(!pion_aio_test_brisk());
  IS(put(g_off.raw[0], "!", 1), 1);
  return v;
}
static void test_held_from_rest(int from, int by_name) {
  int64_t io = by_name ? (pion_aio_open)(PION_AIO_FIBERS, 1000, 1) : held_open(1), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  CHECK(io > 0 && l > 0);
  for (int i = 0; i < 2; i++) g_off.c[i] = pair(io, l, &g_off.raw[i]);
  for (int round = 0, turns = INT32_MAX; turns > 16; round++) { /* the system may hold up `stall_watch` */
    SAY_WHY(round == 10, "it went on behind %d turns of the other one\n", turns);
    fjob j[2] = {{.f = waits_from_rest, .io = io, .a = from}, {.f = long_from_rest, .io = io, .a = from}};
    pthread_t t;
    atomic_store(&g_off.begun, 0);
    atomic_store(&g_off.turns, 0);
    atomic_store(&g_off.over, 0);
    UNTIL(!pion_aio_test_brisk());
    if (from == ONCE_OFF) CHECK(!pthread_create(&t, NULL, sends_once_off, NULL));
    IS(pion_aio_group_enter(io), 0);
    if (from != FROM_THE_START) fgo(&j[0]);
    else { /* one without tasks does not call it */
      IS(pion_aio_sleep(io, 1), 0);
      IS(pion_aio_test_brisk(), 0);
    }
    fgo(&j[1]);
    if (from == FROM_THE_START) waits_from_rest(&j[0]);
    pion_aio_group_exit();
    if (from == ONCE_OFF) CHECK(!pthread_join(t, NULL));
    turns = atomic_load(&g_off.turns);
    if (getenv("SHOW")) fprintf(stderr, "from rest %d%s: it went on behind %d turns of the other one\n", from, by_name ? ", by name" : "", turns);
  }
  for (int i = 0; i < 2; i++) { pion_aio_close(io, g_off.c[i]); hang_up(g_off.raw[i]); }
  pion_aio_close(io, l);
  IS(pion_aio_shutdown(io), 0);
}

#ifdef __linux__
/* ---- Linux io_uring takeover tests ---- */
int64_t pion_aio_test_direct_aio(void);
/* So many operations of the ring of this thread wait, by what the kernel lists, `of` so many that it was handed and has not told of; -1: that cannot be read.
 * And so many by what comes from this descriptor. */
int32_t pion_aio_test_ring_waits(uint32_t *of), pion_aio_test_waits_listed(int32_t fd);
int32_t pion_aio_test_ring_told(void); /* the kernel tells it what came, and nobody takes that: so much lies there now */
void pion_aio_test_rings_back(void);
int32_t pion_aio_test_rings_asked(void); /* so many times the kernel was asked for a ring */
int64_t pion_aio_test_held_wait(void);

/* Run `body(io, arg)` inside a hired worker thread of an explicit `Backend::Fibers` `Io` using io_uring.
 * Tasks that land on the opener stay pinned there with normal `pion_aio_sleep` (never blocking the opener's loop) so the opener stays
 * responsive if any task is shared onto it, while `body` runs on a hired thread whose `io_uring` supports takeover. */
typedef struct {
  int64_t io, opener;
  void (*body)(int64_t io, void *arg);
  void *arg;
  _Atomic int ran, done;
} hired_ring_ctx;
static _Atomic int64_t g_hired_opener;
static void hired_ring_entry(fjob *j) {
  hired_ring_ctx *ctx = (hired_ring_ctx *)(uintptr_t)j->a;
  if (this_thread() == ctx->opener) {
    pion_aio_stay(1);
    while (!atomic_load(&ctx->done)) IS(pion_aio_sleep(ctx->io, 2), 0);
    pion_aio_stay(-1);
    return;
  }
  if (!atomic_exchange(&ctx->ran, 1)) {
    ctx->body(ctx->io, ctx->arg);
    atomic_store(&ctx->done, 1);
  }
}
static void run_on_hired_io(int64_t io, void (*body)(int64_t io, void *arg), void *arg) {
  int64_t opener = this_thread();
  atomic_store(&g_hired_opener, opener);
  g_alone.opener = opener;
  hired_ring_ctx ctx = {.io = io, .opener = opener, .body = body, .arg = arg};
  fjob j[16];
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 16; i++) { j[i] = (fjob){.f = hired_ring_entry, .io = io, .a = (int64_t)(uintptr_t)&ctx}; fgo(&j[i]); }
  pion_aio_group_exit();
  atomic_store(&g_hired_opener, 0);
  IS(atomic_load(&ctx.done), 1);
}
static void run_on_hired_ring(int32_t hired_cores, void (*body)(int64_t io, void *arg), void *arg) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 1000, hired_cores + 1);
  CHECK(io > 0);
  char why[100] = {0};
  pion_aio_reason(io, why, sizeof why);
  IS(why[0], 0);
  run_on_hired_io(io, body, arg);
  IS(pion_aio_shutdown(io), 0);
}

static void test_held_ring_data(void) { run_on_hired_ring(2, ring_data_body, NULL); }

static void waits_close_recv(fjob *j) {
  char b;
  j->got = pion_aio_recv(j->io, j->a, &b, 1, 10000);
}
static void holds_for_fin(fjob *j) {
  IS(pion_aio_sleep(j->io, 10), 0);
  if (this_thread() == atomic_load(&g_hired_opener)) { atomic_store(&g_alone.begun, -1); return; }
  until_alone();
  atomic_store(&g_alone.begun, 1);
  UNTIL(atomic_load(&g_alone.set));
}
typedef struct { int64_t io, c; int raw; fjob *waiter; } close_fin_ctx;
static void cancels_for_fin(fjob *j) {
  close_fin_ctx *cf = (close_fin_ctx *)(uintptr_t)j->a;
  while (!atomic_load(&g_alone.begun)) IS(pion_aio_sleep(cf->io, 1), 0);
  if (atomic_load(&g_alone.begun) < 0) {
    pion_aio_task_cancel(cf->waiter->id);
    return;
  }
  /* Cancel waiter so its pin on `c` drops to 1 while Thread A still holds `old_ring` with the un-canceled RECV. */
  pion_aio_task_cancel(cf->waiter->id);
  while (atomic_load(&cf->waiter->got) != PION_AIO_E_CANCELED) IS(pion_aio_sleep(cf->io, 1), 0);
  pion_aio_close(cf->io, cf->c); /* must send shutdown(SHUT_RDWR) because `c` had an op in `old_ring` */
  struct pollfd pfd = {.fd = cf->raw, .events = POLLIN};
  IS(poll(&pfd, 1, 2000), 1);
  char b;
  IS(recv(cf->raw, &b, 1, 0), 0);
  atomic_store(&g_alone.set, 1);
}
static void ring_close_fin_body(int64_t io, void *arg) {
  (void)arg;
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  for (;;) {
    int raw;
    int64_t c = pair(io, l, &raw);
    fjob j[3];
    close_fin_ctx cf = {.io = io, .c = c, .raw = raw, .waiter = &j[0]};
    j[0] = (fjob){.f = waits_close_recv, .io = io, .a = c};
    j[1] = (fjob){.f = holds_for_fin, .io = io};
    j[2] = (fjob){.f = cancels_for_fin, .io = io, .a = (int64_t)(uintptr_t)&cf};
    atomic_store(&g_alone.begun, 0);
    atomic_store(&g_alone.set, 0);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 3; i++) fgo(&j[i]);
    pion_aio_group_exit();
    if (atomic_load(&g_alone.begun) > 0) {
      IS(j[0].got, PION_AIO_E_CANCELED);
      hang_up(raw);
      break;
    }
    pion_aio_close(io, c);
    hang_up(raw);
  }
  pion_aio_close(io, l);
}
static void test_held_ring_close_fin(void) { run_on_hired_ring(1, ring_close_fin_body, NULL); }

/* Closing a connection that had NO op in an abandoned ring must NOT call shutdown() (a forked child still sends on it),
 * and a child forked while another thread holds an abandoned `old_ring` must inherit 0 open io_uring fds. */
#if !defined(__SANITIZE_THREAD__) && !defined(__SANITIZE_ADDRESS__)
static int open_uring_fds(void) {
  int n = 0;
  DIR *d = opendir("/proc/self/fd");
  for (struct dirent *e; d && (e = readdir(d));) {
    char path[300], to[64] = {0};
    snprintf(path, sizeof path, "/proc/self/fd/%s", e->d_name);
    if (readlink(path, to, sizeof to - 1) > 0 && strstr(to, "io_uring")) n++;
  }
  if (d) closedir(d);
  return n;
}
static void shared_fork_close(fjob *j) {
  while (!atomic_load(&g_alone.begun)) IS(pion_aio_sleep(j->io, 1), 0);
  pid_t k = fork();
  CHECK(k >= 0);
  if (k == 0) _exit(open_uring_fds() == 0 ? 0 : 1);
  int st = 0;
  while (waitpid(k, &st, 0) < 0 && errno == EINTR) {}
  CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
  pion_aio_close(j->io, j->a);
  atomic_store(&g_alone.set, 1);
}
static void shared_fork_body(int64_t io, void *arg) {
  int64_t c = *(int64_t *)arg;
  fjob cl = {.f = shared_fork_close, .io = io, .a = c};
  atomic_store(&g_alone.begun, 0);
  atomic_store(&g_alone.set, 0);
  IS(pion_aio_group_enter(io), 0);
  fgo(&cl);
  /* This one computes, not a task of its own: the thread that opened the first group may take such a one, and nobody takes that thread over. */
  until_alone();
  atomic_store(&g_alone.begun, 1);
  UNTIL(atomic_load(&g_alone.set));
  pion_aio_group_exit();
}
static void test_held_ring_shared_fork(void) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 1000, 2);
  CHECK(io > 0);
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int raw;
  int64_t c = pair(io, l, &raw);
  pid_t child = fork();
  CHECK(child >= 0);
  if (child == 0) {
    close(raw);
    usleep(200000);
    int32_t e = pion_aio_send(io, c, "hello", 5, 2000);
    _exit(e == 0 ? 0 : 1);
  }
  run_on_hired_io(io, shared_fork_body, &c);
  int st = 0;
  while (waitpid(child, &st, 0) < 0 && errno == EINTR) {}
  CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
  char buf[16] = {0};
  IS(get(raw, buf, 5), 5);
  CHECK(!memcmp(buf, "hello", 5));
  hang_up(raw);
  pion_aio_close(io, l);
  IS(pion_aio_shutdown(io), 0);
}
#endif

static void overflow_recv(fjob *j) {
  char b = 0;
  int32_t n = pion_aio_recv(j->io, j->a, &b, 1, 10000);
  j->got = n == 1 ? (unsigned char)b : n;
}
typedef struct { int64_t io; int *raw; fjob *j; int data, n; } overflow_ctx;
static void overflow_driver(fjob *j) {
  overflow_ctx *oc = (overflow_ctx *)(uintptr_t)j->a;
  IS(pion_aio_sleep(oc->io, 15), 0);
  /* Overflow CQ with 18 completions while canceling 6 ops via wake_fd (UD_BELL -> op_cancel -> fiber_sqe). */
  for (int i = 0; i < oc->data; i++) { char ch = (char)('A' + i); CHECK(put(oc->raw[i], &ch, 1) == 1); }
  for (int i = oc->data; i < oc->n; i++) pion_aio_task_cancel(oc->j[i].id);
  are_through(oc->raw, oc->data);
  pion_aio_test_takes(2);
  works(60000);
}
static void ring_overflow_body(int64_t io, void *arg) {
  (void)arg;
  enum { N = 24, DATA = 18 };
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), c[N];
  int raw[N];
  fjob j[N];
  overflow_ctx oc = {.io = io, .raw = raw, .j = j, .data = DATA, .n = N};
  fjob drv = {.f = overflow_driver, .io = io, .a = (int64_t)(uintptr_t)&oc};
  for (int i = 0; i < N; i++) c[i] = pair(io, l, &raw[i]);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < N; i++) { j[i] = (fjob){.f = overflow_recv, .io = io, .a = c[i]}; fgo(&j[i]); }
  fgo(&drv);
  pion_aio_group_exit();
  pion_aio_test_takes(1);
  for (int i = 0; i < DATA; i++) IS(j[i].got, 'A' + i);
  for (int i = DATA; i < N; i++) IS(j[i].got, PION_AIO_E_CANCELED);
  for (int i = 0; i < N; i++) { pion_aio_close(io, c[i]); hang_up(raw[i]); }
  pion_aio_close(io, l);
}
static void test_held_ring_overflow(void) {
  pion_aio_test_small_ring(8);
  run_on_hired_ring(1, ring_overflow_body, NULL);
  pion_aio_test_small_ring(0);
}

static void reuse_once(fjob *j) {
  until_alone();
  IS(pion_aio_sleep(j->io, 0), 0);
}
static void ring_reuse_body(int64_t io, void *arg) {
  (void)arg;
  int64_t before = pion_aio_test_took(0);
  pion_aio_test_takes(2);
  IS(pion_aio_group_enter(io), 0); /* with a group open it goes to no other thread by itself, so each time it is at a hired one */
  for (int i = 0; i < 25; i++) {
    until_alone();
    IS(pion_aio_sleep(io, 0), 0);
  }
  pion_aio_group_exit();
  pion_aio_test_takes(1);
  CHECK(pion_aio_test_took(0) - before >= 25);
  CHECK(pion_aio_test_rings_kept() <= 64);
}
static void test_held_ring_reuse(void) {
  pion_aio_test_rings_back();
  run_on_hired_ring(1, ring_reuse_body, NULL);
  pion_aio_test_rings_back();
  IS(pion_aio_test_rings_kept(), 0);
}

/* The held one itself may fork, while its ring lies there until it comes back. In the child that is closed with the others, and so there is none to be cleaned. */
static void ring_fork_body(int64_t io, void *arg) {
  (void)arg;
  IS(pion_aio_group_enter(io), 0);
  IS(pion_aio_sleep(io, 1), 0);
  until_alone();
  child_does(forks(), child_of_held);
  pion_aio_group_exit();
}
static void test_held_ring_fork(void) { run_on_hired_ring(1, ring_fork_body, NULL); }

/* With no descriptor left whoever is called gets no ring, and the tasks stay where they are. That is tried again and again, but no more often than where the
 * system has no thread, and the kernel is not asked for a ring: it would make all of it for nothing. With one again they go on elsewhere. This one computes itself,
 * as in `ring_reuse_body`: a task that it starts may go to the thread that opened the first group, and nobody takes that one over. */
static void ring_no_fd_body(int64_t io, void *arg) {
  (void)arg;
  struct rlimit had;
  int64_t wait = 0;
  int32_t asked = 0, alone = 1;
  CHECK(!getrlimit(RLIMIT_NOFILE, &had));
  IS(pion_aio_group_enter(io), 0);
  for (int i = 1; alone; i++) { /* again where the one that was called had a ring of its own: it may have been on its way since before that */
    SAY_WHY(i == 100, "somebody took over in each of %d rounds, though there was no descriptor for a ring\n", i);
    pion_aio_test_takes(0);
    IS(pion_aio_sleep(io, 1), 0);
    pion_aio_test_rings_back();
    CHECK(!setrlimit(RLIMIT_NOFILE, &(struct rlimit){0, had.rlim_max}));
    asked = pion_aio_test_rings_asked();
    int64_t called = pion_aio_test_took(4);
    pion_aio_test_held_wait();
    pion_aio_test_takes(1);
    UNTIL((alone = pion_aio_test_alone()) || pion_aio_test_took(4) >= called + 3);
    wait = pion_aio_test_held_wait();
    asked = pion_aio_test_rings_asked() - asked;
    CHECK(!setrlimit(RLIMIT_NOFILE, &had));
  }
  IS(asked, 0);
  CHECK(wait >= 10000000); /* half of the longest: each one that is held makes it half as long, so without that it is 5 ms by now */
  until_alone();
  IS(pion_aio_sleep(io, 0), 0);
  pion_aio_group_exit();
}
static void test_held_ring_no_fd(void) { run_on_hired_ring(1, ring_no_fd_body, NULL); }

/* Before Linux 6.1 (no DEFER_TASKRUN), `Auto` falls back to epoll for `Fibers` so takeover works; batches still use io_uring. `unlisted`: and before 6.1.7, where the kernel has it but does not say who
 * waits in a ring. */
static void test_held_auto_epoll(int unlisted) {
  say_tasks(NULL);
  pion_aio_test_rings_back();
  int old = since_linux(6, 1);
  if (old && unlisted) pion_aio_test_refuse_uring(13);
  else if (old) pion_aio_test_old_ring(1);
  int64_t io = (pion_aio_open)(PION_AIO_AUTO, 1000, 1);
  CHECK(io > 0);
  IS(pion_aio_backend(io), PION_AIO_FIBERS);
  char why[200] = {0};
  pion_aio_reason(io, why, sizeof why);
  CHECK(strstr(why, "io_uring cannot hand its ring over") != NULL);
  CHECK(!has_any("io_uring"));
  int64_t b = pion_aio_batch_open(io, 4, 64);
  CHECK(b > 0 && has_any("io_uring"));
  pion_aio_batch_close(b);
  int64_t before = pion_aio_test_took(0);
  fjob j = {.f = reuse_once, .io = io};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_group_exit();
  CHECK(pion_aio_test_took(0) > before);
  IS(pion_aio_shutdown(io), 0);
  if (old && unlisted) pion_aio_test_refuse_uring(0);
  else if (old) pion_aio_test_old_ring(0);
}
/* With hundreds of them in a second none is tried any more, and what the last one said holds (`uring_tried`): also which of the two its tasks wait with. */
static void test_held_auto_many(int unlisted) {
  say_tasks(NULL);
  pion_aio_test_refuse_uring(unlisted ? 13 : 0);
  for (int i = 0; i < 400; i++) {
    int64_t io = (pion_aio_open)(PION_AIO_AUTO, 4, 1);
    char why[200] = {0};
    CHECK(io > 0);
    pion_aio_reason(io, why, sizeof why);
    IS(strcmp(why, unlisted ? "epoll, since io_uring cannot hand its ring over" : ""), 0);
    IS(pion_aio_shutdown(io), 0);
  }
  pion_aio_test_refuse_uring(0);
}

/* On Linux 6.1.7+ (with `/proc`), `Auto` starts with io_uring for `Fibers`, and on a thread's first `helm_give` switches that thread once
 * to epoll so subsequent bound handoffs move a single epoll descriptor in O(1) without re-submitting waiting io_uring operations. */
typedef struct {
  int64_t io, c, f;
  int raw;
  _Atomic int ready, done;
  int mode; /* 0: first helm_give switches ring->epoll (+ O_DIRECT across switch), 1: second helm_give stays on epoll (0 rings asked),
             * 2: no_thread rollback stays cleanly on epoll + cancels old recv, 3: epoll_open_fd EMFILE keeps io_uring then recovers */
} auto_give_ctx;

static void auto_give_direct(fjob *j) {
  auto_give_ctx *x = (auto_give_ctx *)(uintptr_t)j->a;
  char *w = aligned(4096), *r = aligned(4096);
  for (int i = 0; i < 4096; i++) w[i] = (char)(i * 7 + 3);
  int32_t e = pion_aio_write_at(x->io, x->f, 0, w, 4096);
  if (e == 0) {
    for (int round = 0; round < 6; round++) {
      w[0] = (char)round;
      IS(pion_aio_write_at(x->io, x->f, 0, w, 4096), 0);
      memset(r, 0, 4096);
      IS(pion_aio_read_at(x->io, x->f, 0, r, 4096), 4096);
      CHECK(!memcmp(w, r, 4096));
    }
  } else CHECK(e == -EINVAL);
  aligned_free(w);
  aligned_free(r);
}

static void auto_give_peer(fjob *j) {
  auto_give_ctx *x = (auto_give_ctx *)(uintptr_t)j->a;
  atomic_store(&x->ready, 1);
  if (x->mode == 3) {
    while (!atomic_load(&x->done)) IS(pion_aio_sleep(x->io, 1), 0);
    return;
  }
  char b1 = 0, b2 = 0;
  IS(pion_aio_recv(x->io, x->c, &b1, 1, 5000), 1);
  IS(b1, 'y');
  IS(pion_aio_recv(x->io, x->c, &b2, 1, 5000), 1);
  IS(b2, 'z');
  atomic_store(&x->done, 1);
}

static void auto_give_bound(fjob *j) {
  auto_give_ctx *x = (auto_give_ctx *)(uintptr_t)j->a;
  int32_t shown = -1;
  if (x->mode == 3) {
    while (!atomic_load(&x->ready)) IS(pion_aio_sleep(x->io, 1), 0);
    pion_aio_test_asks(&shown);
    IS(shown, 1);
    struct rlimit had;
    CHECK(!getrlimit(RLIMIT_NOFILE, &had) && !setrlimit(RLIMIT_NOFILE, &(struct rlimit){0, had.rlim_max}));
    int64_t me = this_thread(), g0 = pion_aio_test_took(2);
    pion_aio_stay(1);
    IS(pion_aio_sleep(x->io, 5), 0);
    CHECK(this_thread() == me && pion_aio_test_took(2) == g0);
    pion_aio_stay(-1);
    CHECK(!setrlimit(RLIMIT_NOFILE, &had));
    IS(pion_aio_sleep(x->io, 2), 0); /* let peer advance `switches` so `stuck` clears */
    pion_aio_test_asks(&shown);
    IS(shown, 1);
    pion_aio_stay(1);
    IS(pion_aio_sleep(x->io, 5), 0);
    CHECK(this_thread() == me && pion_aio_test_took(2) > g0);
    pion_aio_stay(-1);
    IS(pion_aio_sleep(x->io, 1), 0);
    pion_aio_test_asks(&shown);
    IS(shown, 0);
    atomic_store(&x->done, 1);
    return;
  }
  while (!atomic_load(&x->ready)) IS(pion_aio_sleep(x->io, 1), 0);
  IS(pion_aio_sleep(x->io, 2), 0); /* ensure peer's recv is armed */
  pion_aio_test_asks(&shown);
  IS(shown, x->mode == 1 ? 0 : 1);
  if (x->mode == 2) pion_aio_test_no_thread();
  int32_t asked0 = pion_aio_test_rings_asked();
  int64_t me = this_thread(), g0 = pion_aio_test_took(2);
  pion_aio_stay(1);
  IS(pion_aio_sleep(x->io, 10), 0);
  CHECK(this_thread() == me);
  if (x->mode == 2) IS(pion_aio_test_took(2), g0);
  else CHECK(pion_aio_test_took(2) > g0);
  pion_aio_stay(-1);
  IS(pion_aio_sleep(x->io, 1), 0); /* return to the sched thread */
  pion_aio_test_asks(&shown);
  IS(shown, 0);
  if (x->mode == 1) IS(pion_aio_test_rings_asked(), asked0);
  CHECK(put(x->raw, "y", 1) == 1);
  IS(pion_aio_sleep(x->io, 1), 0);
  CHECK(put(x->raw, "z", 1) == 1);
  while (!atomic_load(&x->done)) IS(pion_aio_sleep(x->io, 1), 0);
}

static void auto_takes_once(fjob *j) {
  int32_t shown = -1;
  pion_aio_test_asks(&shown);
  IS(shown, 1);
  until_alone();
  IS(pion_aio_sleep(j->io, 0), 0); /* returns to the sched thread, now on epoll */
  pion_aio_test_asks(&shown);
  IS(shown, 0);
  int32_t asked0 = pion_aio_test_rings_asked();
  int64_t took0 = pion_aio_test_took(0);
  until_alone();
  IS(pion_aio_sleep(j->io, 0), 0);
  CHECK(pion_aio_test_took(0) > took0);
  pion_aio_test_asks(&shown);
  IS(shown, 0);
  IS(pion_aio_test_rings_asked(), asked0); /* second takeover stays on epoll, no new ring */
}

static void test_held_auto_uring(void) {
  say_tasks(NULL);
  pion_aio_test_rings_back();
  int64_t io = (pion_aio_open)(PION_AIO_AUTO, 1000, 1);
  CHECK(io > 0);
  IS(pion_aio_backend(io), PION_AIO_FIBERS);
  char why[200] = {0};
  pion_aio_reason(io, why, sizeof why);
  IS(why[0], 0);
  /* First stall takeover switches the thread once from io_uring to epoll; later takeovers stay on epoll with 0 new rings. */
  int64_t before = pion_aio_test_took(0);
  fjob j = {.f = auto_takes_once, .io = io};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_group_exit();
  CHECK(pion_aio_test_took(0) >= before + 2);
  pion_aio_test_takes(0);
  for (int mode = 0; mode <= 3; mode++) {
    int32_t made = 0;
    if (mode != 1) {
      IS(pion_aio_shutdown(io), 0);
      if (mode == 2) pion_aio_test_hands(0, &made);
      io = (pion_aio_open)(PION_AIO_AUTO, 1000, 1);
      CHECK(io > 0);
    }
    int64_t l = -1, c = -1, df = -1;
    int raw = -1;
    if (mode < 3) {
      l = pion_aio_listen(io, "127.0.0.1", 9, 0);
      CHECK(l > 0);
      c = pair(io, l, &raw);
    }
    if (mode == 0) df = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 1, 3);
    auto_give_ctx ctx = {.io = io, .c = c, .f = df, .raw = raw, .mode = mode};
    fjob peer = {.f = auto_give_peer, .io = io, .a = (int64_t)(uintptr_t)&ctx};
    fjob bound = {.f = auto_give_bound, .io = io, .a = (int64_t)(uintptr_t)&ctx};
    fjob dio = {.f = auto_give_direct, .io = io, .a = (int64_t)(uintptr_t)&ctx};
    IS(pion_aio_group_enter(io), 0);
    if (df > 0) fgo(&dio);
    fgo(&peer);
    fgo(&bound);
    pion_aio_group_exit();
    IS(atomic_load(&ctx.done), 1);
    if (mode == 2) pion_aio_test_hands(-1, &made);
    if (df > 0) pion_aio_close(io, df);
    if (mode < 3) {
      pion_aio_close(io, c);
      pion_aio_close(io, l);
      hang_up(raw);
    }
  }
  pion_aio_test_takes(1);
  IS(pion_aio_shutdown(io), 0);
}

/* The kernel gives a receive that was woken 128 times for nothing to a thread of its own (`ring_iowq_body`). What comes then lies with the task before the ring was
 * told, so one that is bound keeps the others meanwhile, and waits among them: its thread stays with the ring. */
static void auto_keeps_hears(fjob *j) {
  auto_give_ctx *x = (auto_give_ctx *)(uintptr_t)j->a;
  char b[3] = {0};
  for (int i = 0; i < 3; i++) IS(pion_aio_recv(x->io, x->c, &b[i], 1, 3600000), 1);
  IS(memcmp(b, "abc", 3), 0);
  atomic_store(&x->done, 1);
}
static void auto_keeps_bound(fjob *j) {
  auto_give_ctx *x = (auto_give_ctx *)(uintptr_t)j->a;
  uint32_t of;
  int32_t shown = -1;
  char b;
  for (int n = 1, gone = 0; gone < 2; n++) {
    SAY_WHY(n == 1000, "it was woken for nothing %d times and still waits in the ring\n", n);
    if (!gone && n > 2) {
      put_there(&x->raw, &x->c, 1, "x", 1);
      IS(recv(pion_aio_test_fd(x->c), &b, 1, MSG_DONTWAIT), 1);
    }
    IS(pion_aio_sleep(x->io, 1), 0);
    int32_t waits = pion_aio_test_ring_waits(&of);
    gone = waits >= 0 && of > 1 && (uint32_t)waits + 1 == of ? gone + 1 : 0;
  }
  int64_t gave = pion_aio_test_took(2), left = pion_aio_test_took(3);
  pion_aio_stay(1);
  IS(pion_aio_sleep(x->io, 2), 0);
  IS(pion_aio_test_took(2), gave);
  CHECK(pion_aio_test_took(3) > left && !pion_aio_test_alone());
  pion_aio_stay(-1);
  pion_aio_test_asks(&shown);
  IS(shown, 1);
  for (int i = 0; i < 3; i++) { IS(put(x->raw, &"abc"[i], 1), 1); IS(pion_aio_sleep(x->io, 1), 0); }
}
static void test_held_auto_keeps(void) {
  say_tasks(NULL);
  int64_t io = (pion_aio_open)(PION_AIO_AUTO, 1000, 1);
  CHECK(io > 0);
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  auto_give_ctx x = {.io = io};
  x.c = pair(io, l, &x.raw);
  fjob j[2] = {{.f = auto_keeps_hears, .io = io, .a = (int64_t)(uintptr_t)&x}, {.f = auto_keeps_bound, .io = io, .a = (int64_t)(uintptr_t)&x}};
  pion_aio_test_takes(0);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) fgo(&j[i]);
  pion_aio_group_exit();
  pion_aio_test_takes(1);
  IS(atomic_load(&x.done), 1);
  pion_aio_close(io, x.c);
  pion_aio_close(io, l);
  hang_up(x.raw);
  IS(pion_aio_shutdown(io), 0);
}

/* `O_DIRECT` reads (`io_submit`) go on across a takeover: the thread that comes watches for their answers with its own ring (guards `s->aio.armed = 0`).
 * One page at a time: btrfs begins no longer one without waiting, and what is not begun so goes to the threads. */
enum { RING_DIRECT_N = 4, RING_DIRECT_SZ = 4096, RING_DIRECT_AFTER = 8 };
static _Atomic int64_t g_ring_direct_took;
static void ring_direct_worker(fjob *j) {
  char *r = aligned(RING_DIRECT_SZ);
  char want = (char)(j->nth * 17 + 5);
  for (int after = 0; after < RING_DIRECT_AFTER; after += pion_aio_test_took(0) > atomic_load(&g_ring_direct_took)) {
    r[0] = r[RING_DIRECT_SZ - 1] = 0;
    IS(pion_aio_read_at(j->io, j->a, (int64_t)j->nth * RING_DIRECT_SZ, r, RING_DIRECT_SZ), RING_DIRECT_SZ);
    CHECK(r[0] == want && r[RING_DIRECT_SZ - 1] == want);
  }
  aligned_free(r);
}
/* A file with a page for each of them, or -1: nothing begins a read of it without waiting. By a task. */
static int64_t ring_direct_file(int64_t io) {
  int wfd = open(g_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  CHECK(wfd >= 0);
  char *buf = aligned(RING_DIRECT_SZ);
  for (int i = 0; i < RING_DIRECT_N; i++) {
    memset(buf, i * 17 + 5, RING_DIRECT_SZ);
    IS((int)write(wfd, buf, RING_DIRECT_SZ), RING_DIRECT_SZ);
  }
  IS(fsync(wfd), 0);
  IS(close(wfd), 0);
  int64_t direct0 = pion_aio_test_direct_aio(), f = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 1, 0);
  for (int i = 0; f >= 0 && i < 100 && pion_aio_test_direct_aio() == direct0; i++)
    if (pion_aio_read_at(io, f, 0, buf, RING_DIRECT_SZ) != RING_DIRECT_SZ) break;
  aligned_free(buf);
  if (pion_aio_test_direct_aio() != direct0) return f;
  if (f >= 0) pion_aio_close(io, f); /* a file system without `O_DIRECT`, or that begins none without waiting (`tmpfs`) */
  return -1;
}
static void ring_direct_body(int64_t io, void *arg) {
  (void)arg;
  int64_t f = ring_direct_file(io);
  if (f < 0) return;
  for (int round = 0; round < 4; round++) {
    fjob w[RING_DIRECT_N];
    int64_t took0 = pion_aio_test_took(0);
    atomic_store(&g_ring_direct_took, took0);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < RING_DIRECT_N; i++) { w[i] = (fjob){.f = ring_direct_worker, .io = io, .a = f, .nth = i}; fgo(&w[i]); }
    /* With the group open this task goes to no other thread by itself. While it sleeps the thread waits in its ring, which so watches for the reads. */
    IS(pion_aio_sleep(io, 1), 0);
    CHECK(this_thread() != atomic_load(&g_hired_opener));
    until_alone();
    pion_aio_group_exit();
    CHECK(pion_aio_test_took(0) > took0);
  }
  pion_aio_close(io, f);
}
static void test_held_ring_direct_io(void) { run_on_hired_ring(1, ring_direct_body, NULL); }
/* And so they do when one that is bound gives the others away, and their thread goes on with an epoll set (`epoll_open_fd`): what was begun before is told there, and what is begun after that. */
static struct { _Atomic int64_t f, done; _Atomic int over; } g_gives_direct;
static void gives_direct_reads(fjob *j) {
  int64_t f;
  while (!(f = atomic_load(&g_gives_direct.f))) IS(pion_aio_sleep(j->io, 1), 0);
  if (f < 0) return;
  char *r = aligned(RING_DIRECT_SZ), want = (char)(j->nth * 17 + 5);
  while (!atomic_load(&g_gives_direct.over)) {
    r[0] = r[RING_DIRECT_SZ - 1] = 0;
    IS(pion_aio_read_at(j->io, f, (int64_t)j->nth * RING_DIRECT_SZ, r, RING_DIRECT_SZ), RING_DIRECT_SZ);
    CHECK(r[0] == want && r[RING_DIRECT_SZ - 1] == want);
    atomic_fetch_add(&g_gives_direct.done, 1);
  }
  aligned_free(r);
}
static void gives_direct_more(int64_t io) { /* they read on */
  const int64_t had = atomic_load(&g_gives_direct.done);
  for (int i = 0; atomic_load(&g_gives_direct.done) < had + 4 * RING_DIRECT_N; i++) {
    CHECK(i < 20000);
    IS(pion_aio_sleep(io, 1), 0);
  }
}
static void gives_direct(fjob *j) {
  int64_t gave = pion_aio_test_took(2), f = ring_direct_file(j->io);
  int32_t shown = -1;
  atomic_store(&g_gives_direct.f, f);
  if (f < 0) return;
  gives_direct_more(j->io);
  pion_aio_test_asks(&shown);
  IS(shown, 1);
  for (int i = 0; i < 3; i++) {
    pion_aio_stay(1);
    IS(pion_aio_sleep(j->io, 1), 0);
    pion_aio_stay(-1);
    gives_direct_more(j->io);
  }
  CHECK(pion_aio_test_took(2) > gave);
  pion_aio_test_asks(&shown);
  IS(shown, 0);
  atomic_store(&g_gives_direct.over, 1);
}
static void test_held_auto_direct_io(void) {
  say_tasks(NULL);
  pion_aio_test_takes(0); /* or the thread has changed over before that, since the system held it up */
  for (int round = 0; round < 10; round++) { /* a thread changes over once */
    int64_t io = (pion_aio_open)(PION_AIO_AUTO, 1000, 1);
    CHECK(io > 0);
    atomic_store(&g_gives_direct.f, 0);
    atomic_store(&g_gives_direct.done, 0);
    atomic_store(&g_gives_direct.over, 0);
    fjob j[1 + RING_DIRECT_N];
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i <= RING_DIRECT_N; i++) { j[i] = (fjob){.f = i ? gives_direct_reads : gives_direct, .io = io, .nth = i - 1}; fgo(&j[i]); }
    pion_aio_group_exit();
    if (atomic_load(&g_gives_direct.f) > 0) pion_aio_close(io, atomic_load(&g_gives_direct.f));
    IS(pion_aio_shutdown(io), 0);
  }
  pion_aio_test_takes(1);
}

/* What the kernel says of a ring, as the library reads it: in pieces of `k` bytes, of which each `read` gives one, or for 0 from a file. */
static int32_t waits_by(const char *text, int n, int k) {
  int fd[2];
  if (!k) {
    CHECK((fd[0] = memfd_create("fdinfo", MFD_CLOEXEC)) >= 0);
    IS(write(fd[0], text, (size_t)n), n);
    IS(lseek(fd[0], 0, SEEK_SET), 0);
  } else {
    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fd));
    for (int at = 0, is; at < n; at += is) {
      is = n - at < k ? n - at : k;
      IS(write(fd[1], text + at, (size_t)is), is);
    }
    close(fd[1]);
  }
  int32_t waits = pion_aio_test_waits_listed(fd[0]);
  close(fd[0]);
  return waits;
}
static void test_held_ring_listed(void) {
  static const struct { int32_t waits; const char *text; } all[] = {
      {0, ""},
      {0, "UserBufs:\t0\nPollList:\nCqOverflowList:\n"},
      {2, "UserBufs:\t0\nPollList:\n  op=22, task_works=0\n  op=6, task_works=1\nCqOverflowList:\n  op=22\n"},
      {1, "  op=22, task_works=0\nPollList:\n  op=27, task_works=0\n  user_data=1, res=0\n  op=27\n"},
      {0, "PollList: 1\n  op=22, task_works=0\nPoll\n  op=22\n\n  op=22\n"},
      {1, "PollList:\n  op=22, task_works=0\n  op=22, task_wor"}, /* a line without its end is none */
  };
  for (int i = 0; i < (int)(sizeof all / sizeof *all); i++)
    for (int k = 0, n = (int)strlen(all[i].text); k <= n; k++) IS(waits_by(all[i].text, n, k), all[i].waits);
  static char more[9000]; /* than is read at once: each place of these lines comes to lie at the end of that */
  for (int i = 0; i < 40; i++) {
    int n = 4070 + i;
    memset(more, 'x', (size_t)n);
    n += sprintf(more + n, "\nPollList:\n");
    for (int line = 0; line < 200; line++) n += sprintf(more + n, "  op=22, task_works=0\n");
    IS(waits_by(more, n, 0), 200);
  }
  /* If it cannot be read to its end nobody knows how many there are, whatever came before. */
  int fd[2], n = (int)strlen(all[2].text), dir = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  CHECK(dir >= 0 && !pipe2(fd, O_CLOEXEC | O_NONBLOCK));
  IS(write(fd[1], all[2].text, (size_t)n), n);
  IS(pion_aio_test_waits_listed(fd[0]), -1);
  IS(pion_aio_test_waits_listed(dir), -1);
  for (int i = 0; i < 2; i++) close(fd[i]);
  close(dir);
}

typedef struct {
  int64_t c;
  volatile char b; /* written by the kernel */
  char all[4];
  _Atomic int n;
} ring_hears;
static void ring_recv(fjob *j) {
  ring_hears *h = (ring_hears *)(uintptr_t)j->a;
  int64_t me = this_thread();
  atomic_store(&j->got, me);
  if (me != j->nth) return;
  for (; pion_aio_recv(j->io, h->c, (char *)&h->b, 1, 3600000) == 1; atomic_fetch_add(&h->n, 1)) h->all[atomic_load(&h->n) & 3] = h->b;
}
/* Has so many receive at the thread of whoever calls, who has a group open and so goes to no other one by itself. The thread that opened the first group begins some of them,
 * too, and nobody takes that one over: so each is started again until it is here. */
static void receive_here(int64_t io, fjob *j, ring_hears *h, int n) {
  for (int i = 0; i < n; i++) j[i] = (fjob){.f = ring_recv, .io = io, .a = (int64_t)(uintptr_t)&h[i], .got = -1, .nth = (int32_t)this_thread()};
  for (int here = 0; here < n;) {
    here = 0;
    for (int i = 0; i < n; i++) {
      int64_t at = atomic_load(&j[i].got);
      here += at == j[i].nth;
      if (!at || at == j[i].nth) continue;
      if (at > 0) pion_aio_task_wait(j[i].id);
      atomic_store(&j[i].got, 0);
      fgo(&j[i]);
    }
    IS(pion_aio_sleep(io, 1), 0);
  }
}
/* Until so many wait in the ring of this thread, beside what tells it of others, and the kernel lists each. */
static void all_listed(int64_t io, int many) {
  uint32_t of;
  int32_t waits;
  for (int i = 1; (waits = pion_aio_test_ring_waits(&of)) != (int32_t)of || waits != many + 1; i++) {
    SAY_WHY(i == 1000, "of %u that the ring was handed the kernel lists %d, and there should be %d\n", of, waits, many + 1);
    IS(pion_aio_sleep(io, 1), 0);
  }
}
/* What the kernel has told a ring of may still lie there when another thread goes on with its tasks: the one that is held had its turn first. All of that
 * goes along (`ring_drain_taken`), or bytes would be lost that are in a task's buffer already. Whoever still waits asks anew at the other ring. */
static void ring_pending_cqes_body(int64_t io, void *arg) {
  (void)arg;
  enum { MANY = 24, TOLD = 16 }; /* Linux 7.0 tells of 20 at a time */
  int raw[MANY];
  int64_t c[MANY];
  ring_hears h[MANY] = {0};
  fjob j[MANY];
  pion_aio_test_takes(0);
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  for (int i = 0; i < MANY; i++) h[i].c = c[i] = pair(io, l, &raw[i]);
  IS(pion_aio_group_enter(io), 0);
  receive_here(io, j, h, MANY);
  all_listed(io, MANY);
  for (int i = 0; i < TOLD; i++) IS(put(raw[i], "a", 1), 1);
  are_through(raw, TOLD);
  CHECK(pion_aio_test_ring_told() >= TOLD);
  pion_aio_test_takes(1);
  until_alone();
  for (int i = TOLD; i < MANY; i++) IS(put(raw[i], "a", 1), 1);
  for (int i = 0; i < MANY; i++) UNTIL(atomic_load(&h[i].n) == 1); /* while this one still keeps its thread */
  for (int i = 0; i < MANY; i++) IS(put(raw[i], "b", 1), 1);
  for (int i = 0; i < MANY; i++) while (atomic_load(&h[i].n) < 2) IS(pion_aio_sleep(io, 1), 0);
  for (int i = 0; i < MANY; i++) IS(memcmp(h[i].all, "ab", 3), 0);
  for (int i = 0; i < MANY; i++) hang_up(raw[i]);
  pion_aio_group_exit();
  for (int i = 0; i < MANY; i++) pion_aio_close(io, c[i]);
  pion_aio_close(io, l);
}
static void test_held_ring_pending_cqes(void) { run_on_hired_ring(1, ring_pending_cqes_body, NULL); }
/* Three times somebody looks whether another thread can go on with what this one has, and nobody is called for it. */
static void nobody_comes(void) {
  int64_t called = pion_aio_test_took(4), left = pion_aio_test_took(3);
  pion_aio_test_takes(2);
  UNTIL(pion_aio_test_took(3) >= left + 3 || pion_aio_test_took(4) != called);
  pion_aio_test_takes(0);
  IS(pion_aio_test_took(4), called);
}
/* The kernel gives a receive that was woken 128 times for nothing to a thread of its own: here somebody takes each byte right before the ring is
 * asked. What comes then lies with the task before the ring was told, so nobody may go on with it, or it receives over that. And that
 * thread stays once it has nothing to do any more: then somebody has to go on again. All the while `others` wait in the same ring, so many that their list is
 * longer than what is read of it at once. Nobody comes but where one is looked for, since the system may hold this thread up at any moment. */
static void ring_iowq_body(int64_t io, void *arg) {
  int others = *(int *)arg, raw[2];
  char b;
  uint32_t of;
  struct rlimit had;
  pion_aio_test_takes(0);
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), c[2];
  for (int i = 0; i < 2; i++) c[i] = pair(io, l, &raw[i]);
  ring_hears *h = calloc((size_t)others + 1, sizeof *h);
  fjob *j = calloc((size_t)others + 1, sizeof *j);
  CHECK(h && j);
  for (int i = 0; i <= others; i++) h[i].c = c[i > 0];
  IS(pion_aio_group_enter(io), 0);
  receive_here(io, j, h, others + 1);
  all_listed(io, others + 1);
  /* Whoever cannot read the list knows nothing of them. */
  CHECK(!getrlimit(RLIMIT_NOFILE, &had) && !setrlimit(RLIMIT_NOFILE, &(struct rlimit){0, had.rlim_max}));
  nobody_comes();
  CHECK(!setrlimit(RLIMIT_NOFILE, &had));
  for (int n = 1, gone = 0; gone < 2; n++) { /* twice, with a look at the ring in between: else it may just have been told of something */
    SAY_WHY(n == 1000, "it was woken for nothing %d times and still waits in the ring\n", n);
    if (!gone) {
      put_there(&raw[0], &c[0], 1, "x", 1);
      IS(recv(pion_aio_test_fd(c[0]), &b, 1, MSG_DONTWAIT), 1);
    }
    IS(pion_aio_sleep(io, 1), 0);
    int32_t waits = pion_aio_test_ring_waits(&of);
    gone = waits >= 0 && (uint32_t)waits + 1 == of ? gone + 1 : 0;
  }
  IS(put(raw[0], "a", 1), 1);
  UNTIL(h->b == 'a');
  IS(atomic_load(&h->n), 0);
  if (since_linux(6, 2)) nobody_comes(); /* before, that thread tells the ring itself, and then somebody may go on */
  IS(put(raw[0], "b", 1), 1);
  while (atomic_load(&h->n) < 2) IS(pion_aio_sleep(io, 1), 0);
  all_listed(io, others + 1);
  pion_aio_test_takes(1);
  until_alone();
  IS(put(raw[0], "c", 1), 1);
  UNTIL(atomic_load(&h->n) == 3); /* while this one still keeps its thread */
  IS(memcmp(h->all, "abc", 3), 0);
  for (int i = 0; i < 2; i++) hang_up(raw[i]);
  pion_aio_group_exit();
  for (int i = 0; i < 2; i++) pion_aio_close(io, c[i]);
  pion_aio_close(io, l);
  free(h);
  free(j);
}
static void test_held_ring_iowq(int others) { run_on_hired_ring(1, ring_iowq_body, &others); }

/* A task may be held up in the middle of `fflush(NULL)`. It has the lock of the list of all streams then, which `fopen` wants, too, and here it waits for a task of
 * the same thread: so whoever looks at its ring has to do without. */
typedef struct { ring_hears h; int raw; } flushes;
static ssize_t flushed_late(void *of, const char *p, size_t n) {
  flushes *w = of;
  (void)p;
  int64_t took = pion_aio_test_took(0);
  pion_aio_test_takes(1);
  IS(put(w->raw, "a", 1), 1);
  UNTIL(atomic_load(&w->h.n) == 1);
  CHECK(pion_aio_test_took(0) > took);
  return (ssize_t)n;
}
static void ring_fflush_body(int64_t io, void *arg) {
  (void)arg;
  fjob j;
  flushes w = {0};
  pion_aio_test_takes(0);
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  w.h.c = pair(io, l, &w.raw);
  FILE *f = fopencookie(&w, "w", (cookie_io_functions_t){.write = flushed_late});
  CHECK(f && fputc('x', f) == 'x');
  IS(pion_aio_group_enter(io), 0);
  receive_here(io, &j, &w.h, 1);
  all_listed(io, 1);
  IS(fflush(NULL), 0);
  hang_up(w.raw);
  pion_aio_group_exit();
  IS(fclose(f), 0);
  pion_aio_close(io, w.h.c);
  pion_aio_close(io, l);
}
static void test_held_ring_fflush(void) { run_on_hired_ring(1, ring_fflush_body, NULL); }

static void test_held_ring(void) {
  pion_aio_test_rings_back();
  if (!since_linux(6, 1)) { RUN(test_held_auto_epoll(0)); return; } /* there nobody takes over from a thread that has a ring (`ring_all_wait`) */
  RUN(test_held_by_name(0));
  RUN(test_held_by_name(1));
  RUN(test_held_opens());
  RUN(test_held_ring_data());
  RUN(test_held_ring_close_fin());
#if !defined(__SANITIZE_THREAD__) && !defined(__SANITIZE_ADDRESS__)
  RUN(test_held_ring_shared_fork());
#endif
  RUN(test_held_ring_overflow());
  RUN(test_held_ring_pending_cqes());
  RUN(test_held_ring_reuse());
  RUN(test_held_ring_fork());
  RUN(test_held_ring_no_fd());
  RUN(test_held_ring_direct_io());
  RUN(test_held_auto_epoll(0));
  RUN(test_held_auto_epoll(1));
  RUN(test_held_auto_many(0));
  RUN(test_held_auto_many(1));
  RUN(test_held_auto_uring());
  RUN(test_held_auto_keeps());
  RUN(test_held_auto_direct_io());
  RUN(test_held_released_in_time(1));
  RUN(test_held_asked(SLEEPS, 1));
  RUN(test_held_asked(HEARS, 1));
  RUN(test_held_asked(STANDS_IN_LINE, 1));
  for (int from = FROM_THE_START; from <= ONCE_OFF; from++) RUN(test_held_from_rest(from, 1));
  RUN(test_held_ring_listed());
  RUN(test_held_ring_iowq(0));
  RUN(test_held_ring_iowq(TIMES(300, 20)));
  RUN(test_held_ring_fflush());
}
#endif

#if (defined(__linux__) || defined(_WIN32)) && defined(__x86_64__) && !TSAN
static void test_held_translated(void) {
  static const struct { const char *hypervisor, *cpu; int32_t yes; } all[] = {
      {"", "AMD EPYC 7763 64-Core Processor", 0}, {"KVMKVMKVM", "Intel(R) Xeon(R) Platinum 8481C CPU @ 2.70GHz", 0},
      {"Microsoft Hv", "", 0}, {"VMwareVMware", "", 0}, {"XenVMMXenVMM", "", 0},
      {"TCGTCGTCGTCG", "QEMU Virtual CPU version 2.5+", 1}, {"FEXIFEXIEMU", "", 1}, {"", "VirtualApple @ 2.50GHz processor", 1}, {"", "Box64 v0.3.8 on Cortex-A76", 1},
  };
  for (int i = 0; i < (int)(sizeof all / sizeof *all); i++) IS(pion_aio_test_translator(all[i].hypervisor, all[i].cpu), all[i].yes);
}
#endif
/* `Auto` with `cores=1` (`strict=1`, sole hired thread) takes the direct `s->ready` fast path (`f->ahead`), atomic `g->local`
 * batching, and `g->waiting` guarded `cv_all`: nested groups above `AHEAD`, `waits=1`, group cancel, and mid-group takeover. */
static void sc_bump(fjob *j) { atomic_fetch_add((_Atomic int32_t *)(uintptr_t)j->a, 1); }
static void sc_hold(fjob *j) {
  until_alone();
  atomic_fetch_add((_Atomic int32_t *)(uintptr_t)j->a, 1);
}
static void sc_root(fjob *j) {
  static const int sizes[] = {1, 10, 200};
  _Atomic int32_t done = 0;
  fjob kids[200];
  for (int s = 0; s < 3; s++) {
    int n = sizes[s];
    atomic_store(&done, 0);
    IS(pion_aio_group_enter(j->io), 0);
    for (int i = 0; i < n; i++) {
      kids[i] = (fjob){.f = sc_bump, .io = j->io, .a = (int64_t)(uintptr_t)&done, .waits = (i == n - 1)};
      fgo(&kids[i]);
    }
    pion_aio_group_exit();
    IS(atomic_load(&done), n);
  }
  /* Cancel mid-batch with tasks ahead on `s->ready`. */
  IS(pion_aio_group_enter(j->io), 0);
  for (int i = 0; i < 80; i++) {
    kids[i] = (fjob){.f = sc_bump, .io = j->io, .a = (int64_t)(uintptr_t)&done};
    fgo(&kids[i]);
  }
  IS(pion_aio_group_cancel(j->io), 0);
  pion_aio_group_exit();
  /* Takeover mid-group: one task holds the hired thread while siblings queued via `f->ahead` run on the relief thread. */
  atomic_store(&done, 0);
  IS(pion_aio_group_enter(j->io), 0);
  kids[0] = (fjob){.f = sc_hold, .io = j->io, .a = (int64_t)(uintptr_t)&done};
  fgo(&kids[0]);
  for (int i = 1; i < 100; i++) {
    kids[i] = (fjob){.f = sc_bump, .io = j->io, .a = (int64_t)(uintptr_t)&done};
    fgo(&kids[i]);
  }
  pion_aio_group_exit();
  IS(atomic_load(&done), 100);
}
static void test_held_single_core_spawn(void) {
  int64_t io = held_open(1);
  fjob r = {.f = sc_root, .io = io};
  IS(pion_aio_group_enter(io), 0);
  fgo(&r);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
}

/* Turns take long all of a sudden, or another thread has just taken over. A thread measures how long they take only once 64 of them
 * are over, and behind a take-over it has to begin anew. `stall_watch` has it do that as soon as it sees that they take long: at its second look, 20 ms
 * behind the first. So the thread knows it after a few turns, and without that not within these 48. It looks at the thread that opened the group as well,
 * where that runs tasks (`AT_OPENER`), though nobody ever takes over from that one. Nobody does from the two either: where the system held them up a few times
 * the looks come every 1 or 2 ms (`held_wait`), so each of these turns would seem to hold its thread, and one that is always new to them never knows. */
enum { ALL_AT_ONCE, TAKEN_OVER, AT_OPENER };
void pion_aio_test_measured(void);
static struct { chan *none; _Atomic int here, begins, turns, known, left; } g_sudden;
static void sudden_turns(fjob *j) {
  int64_t v;
  atomic_fetch_add(&g_sudden.here, 1);
  while (!j->nth && !atomic_load(&g_sudden.begins)) gives_way(g_sudden.none);
  for (int i = 0; i < 24; i++) {
    if (i || j->nth) IS(__wrap_pion_chan_recv(j->in, &v), 1);
    has_thread(5000);
    if (HERE(SLOW) && (j->a != AT_OPENER || this_thread() == g_alone.opener)) atomic_store(&g_sudden.known, 1);
    if (!atomic_load(&g_sudden.known)) atomic_fetch_add(&g_sudden.turns, 1);
    IS(__wrap_pion_chan_send(j->out, 1), 1);
  }
  atomic_fetch_sub(&g_sudden.left, 1);
}
static void sudden_begins(fjob *j) {
  while (atomic_load(&g_sudden.here) < 2) gives_way(g_sudden.none);
  pion_aio_test_measured();
  atomic_store(&g_sudden.begins, 1);
  if (j->a == TAKEN_OVER) until_alone();
  pion_aio_test_takes(0);
}
static void sudden_beside(fjob *j) { /* so the other thread always has something to do, and takes neither of the two */
  (void)j;
  atomic_store(&g_sudden.left, 2);
  while (atomic_load(&g_sudden.left)) gives_way(g_sudden.none);
}
static void test_held_turns_seen(int way) {
  int64_t io = way == AT_OPENER ? (pion_aio_open)(PION_AIO_FIBERS, 1000, 2) : held_open(1);
  CHECK(io > 0);
  g_alone.opener = this_thread();
  for (int round = 0, turns = 48; turns > 24; round++) { /* the system may hold up `stall_watch` */
    SAY_WHY(round == 40, "way %d: the thread did not know for %d turns that they take long\n", way, turns);
    chan *c[2] = {CHAN(2), CHAN(2)};
    fjob j[3], beside = {.f = sudden_beside, .io = io};
    g_sudden.none = CHAN(1);
    atomic_store(&g_sudden.here, 0);
    atomic_store(&g_sudden.begins, 0);
    atomic_store(&g_sudden.turns, 0);
    atomic_store(&g_sudden.known, 0);
    atomic_store(&g_sudden.left, 0);
    for (int i = 0; i < 3; i++) j[i] = (fjob){.f = i < 2 ? sudden_turns : sudden_begins, .io = io, .a = way, .nth = i, .in = c[i & 1], .out = c[~i & 1]};
    IS(pion_aio_group_enter(io), 0);
    if (way == AT_OPENER) {
      fgo(&beside);
      UNTIL(atomic_load(&g_sudden.left)); /* this thread runs none so far, so it is at the other one */
      pion_aio_test_get_on(1); /* what begins from here on does so at this thread */
    }
    for (int i = 0; i < 3; i++) fgo(&j[i]);
    pion_aio_group_exit();
    pion_aio_test_get_on(0);
    pion_aio_test_takes(1);
    turns = atomic_load(&g_sudden.turns);
    if (getenv("SHOW")) fprintf(stderr, "way %d: the thread did not know for %d turns that they take long\n", way, turns);
    for (int i = 0; i < 2; i++) pion_rc_dec(c[i]);
    pion_rc_dec(g_sudden.none);
  }
  IS(pion_aio_shutdown(io), 0);
}
/* With one core `Auto` has a thread that shares its tasks with nobody. Who goes on next goes there by the same rules as at one of several. */
static void goes_as_of_several(fjob *j) {
  RUN(test_fiber_late(j->io));
  RUN(test_woken_marks(j->io));
  RUN(test_woken_between(j->io, ALL_LONG, 0));
  RUN(test_woken_between(j->io, 4, 1));
  test_locks_in_line(j->io);
  RUN(test_lock_gives_way(j->io));
  RUN(test_woken_first_time(j->io));
  int32_t from = pion_aio_test_its_from(1); /* at once, since who waits next in turn is settled with the first few */
  for (int sends = 0; sends < 2; sends++) RUN(test_woken_tokens(j->io, sends, pion_aio_test_halts()));
  pion_aio_test_its_from(from);
  test_soft_turns(j->io);
}
static void held_alone(void (*f)(fjob *), int nth) { /* one thread has all that `f` does */
  int64_t io = held_open(1);
  fjob j = {.f = f, .io = io, .nth = nth};
  pion_aio_test_takes(0); /* the clock of the test is that thread's */
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_group_exit();
  pion_aio_test_takes(1);
  IS(pion_aio_shutdown(io), 0);
}
static void test_held_alone(void) { held_alone(goes_as_of_several, 0); }
#ifdef __linux__
static int g_otherwise;
static void goes_on_late(fjob *j) { g_otherwise += late_otherwise(j->io, j->nth / 2, j->nth % 2, 1); }
static void test_held_how_late(void) { /* each at a thread of its own, since what was there before counts for a while */
  g_otherwise = 0;
  for (int k = 0; k < 2 * PROGRAMS; k++) if (g_programs[k / 2].most[1][0]) held_alone(goes_on_late, k);
  IS(g_otherwise, 0);
}
#endif
/* One that keeps its thread to itself opens a group of another `Io` there, and is a stranger to its tasks (`pion_aio_abroad_test.h`). */
static void test_held_abroad(int32_t cores) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 100, cores);
  CHECK(io > 0);
  for (int what = FOR_TIME; what < FOR_ALL; what++) test_abroad(io, PION_AIO_AUTO, what);
  IS(pion_aio_shutdown(io), 0);
}
/* Split into balanced parts so parallel `is_mine` workers share `held` instead of one running all of it alone. */
static void test_held_1(void) {
  int fds = count_fds(), handles = pion_aio_test_open_handles();
#if (defined(__linux__) || defined(_WIN32)) && defined(__x86_64__) && !TSAN
  RUN(test_held_translated());
#endif
/* One core, and one goes round for another; then more of them than cores. */
#define HELD_ROUNDS(way) do { RUN(test_held_round(1, 1, way)); RUN(test_held_round(4, 8, way)); } while (0)
  HELD_ROUNDS(NOT_BEGUN);
  HELD_ROUNDS(ASLEEP);
  HELD_ROUNDS(AT_A_SOCKET);
  HELD_ROUNDS(AT_A_CHANNEL);
  HELD_ROUNDS(SAID_SO);
  HELD_ROUNDS(HAS_A_MUTEX);
  HELD_ROUNDS(HAS_A_BATCH);
  HELD_ROUNDS(OPENER);
#undef HELD_ROUNDS
  RUN(test_held_late(1));
  RUN(test_held_late(4));
  RUN(test_held_crowd(1));
  RUN(test_held_crowd(4));
  RUN(test_held_canceled(1));
  RUN(test_held_canceled(3));
  RUN(test_held_groups(1));
  RUN(test_held_groups(4));
  RUN(test_held_opener(1));
  RUN(test_held_opener(4));
  RUN(test_held_outlived(1));
  RUN(test_held_outlived(4));
  RUN(test_held_by_chance(1));
  RUN(test_held_by_chance(4));
  no_stacks();
  left_nothing(handles, fds);
}
static void test_held_2(void) {
  int fds = count_fds(), handles = pion_aio_test_open_handles();
  RUN(test_held_left(0));
  RUN(test_held_left(1));
  RUN(test_held_gate());
  RUN(test_held_hand());
  RUN(test_held_started_outside(1));
  RUN(test_held_started_outside(0));
  RUN(test_held_shares());
  RUN(test_held_checked());
  RUN(test_held_at_any_moment(1));
  RUN(test_held_at_any_moment(3));
  no_stacks();
  left_nothing(handles, fds);
}
static void test_held_3(void) {
  int fds = count_fds(), handles = pion_aio_test_open_handles();
  RUN(test_held_sets());
  RUN(test_held_no_thread());
  RUN(test_held_lock_line());
  RUN(test_held_lock_later());
  RUN(test_held_called());
  RUN(test_held_called_twice());
  RUN(test_held_called_late());
  RUN(test_held_blocking());
  RUN(test_held_closes());
  RUN(test_held_counts());
  RUN(test_held_beside());
  RUN(test_held_own(1));
  RUN(test_held_own(3));
  RUN(test_held_abroad(1));
  RUN(test_held_abroad(3));
  ALWAYS(test_held_releases(1));
  ALWAYS(test_held_releases(3));
  RUN(test_held_between(0));
  RUN(test_held_between(1));
  RUN(test_held_released_in_time(0));
  RUN(test_held_released_in_time(1));
  no_stacks();
  left_nothing(handles, fds);
}
static void test_held_4(void) {
  int fds = count_fds(), handles = pion_aio_test_open_handles();
#ifndef __APPLE__
  if (pion_aio_test_halts()) {
    int32_t from = pion_aio_test_its_from(1);
    RUN(test_held_channel(0));
    RUN(test_held_channel(1));
    RUN(test_held_channel_others());
    RUN(test_held_channel_left());
    RUN(test_held_channel_waits());
    RUN(test_held_channel_straight());
    pion_aio_test_its_from(from);
    RUN(test_held_channel_soon());
    RUN(test_held_channel_behind(0, 0));
    RUN(test_held_channel_behind(1, 0));
    RUN(test_held_channel_behind(0, 1));
  }
#endif
  RUN(test_held_rounding());
#ifndef _WIN32
  RUN(test_held_signals());
#endif
  RUN(test_held_left_behind());
  RUN(test_held_taken());
  RUN(test_held_guest(0));
  RUN(test_held_guest(1));
  RUN(test_held_spins(AT_ITS_THREAD));
  RUN(test_held_spins(NO_THREAD));
  RUN(test_held_spins(IN_ITS_GROUP));
  RUN(test_held_spins(BEHIND_A_GROUP));
  RUN(test_held_looks(BY_STAY));
  RUN(test_held_looks(BY_MUTEX));
  RUN(test_held_asks_first(0));
  RUN(test_held_asks_first(1));
  RUN(test_held_door(0));
  RUN(test_held_door(1));
  no_stacks();
  left_nothing(handles, fds);
}
static void test_held_5(void) {
  int fds = count_fds(), handles = pion_aio_test_open_handles();
  if (!LINUX_HAS_IT) {
    ALWAYS(test_held_line(1));
    ALWAYS(test_held_line(2));
  }
  RUN(test_held_in_time());
  RUN(test_held_by_name(0));
  RUN(test_held_by_name(1));
  RUN(test_held_opens());
  RUN(test_held_told());
  RUN(test_held_told_between());
  RUN(test_held_waits_first());
#ifndef _WIN32
  RUN(test_held_fork());
  RUN(test_held_fork_bound(BY_MUTEX, 0));
  if (!TSAN) RUN(test_held_fork_bound(BY_STAY, 1)); /* which cannot follow a child from one task to another */
#endif
  RUN(test_held_data());
  RUN(test_held_direct_io());
  RUN(test_held_tasks_sentinel());
  RUN(test_held_single_core_spawn());
  no_stacks();
  left_nothing(handles, fds);
}
#ifdef _WIN32
/* ---- As where the libraries of a program have taken all words of a thread's own block ---- */
int pion_aio_test_far_words(int on);
static void test_held_far(void) {
  CHECK(pion_aio_test_far_words(1));
  test_held_round(4, 8, AT_A_CHANNEL);
  test_held_channel_soon(); /* there it takes the lock for what it has for itself, too, and keeps it */
  CHECK(pion_aio_test_far_words(0));
}
#endif
static void test_held_6(void) {
  int fds = count_fds(), handles = pion_aio_test_open_handles();
  if (!LINUX_HAS_IT) { /* the rest computes for real, and tells whose turn it is, and when */
    RUN(test_records_few(held_open(1), 1, 1));
    RUN(test_records_few(held_open(4), 4, 1));
    RUN(test_held_told_by_chance(1));
    RUN(test_held_told_by_chance(3));
    RUN(test_held_turns_seen(ALL_AT_ONCE));
    RUN(test_held_turns_seen(TAKEN_OVER));
    RUN(test_held_turns_seen(AT_OPENER));
  }
  no_stacks();
  left_nothing(handles, fds);
}
static void test_held_7(void) {
#if defined(_WIN32) && !defined(__SANITIZE_ADDRESS__)
  RUN(test_held_stack(0)); /* before the handles are counted: Windows itself keeps some from the first program on that this one starts */
#endif
  int fds = count_fds(), handles = pion_aio_test_open_handles();
  if (!LINUX_HAS_IT) {
    RUN(test_held_asked(SLEEPS, 0));
    RUN(test_held_asked(SLEEPS, 1));
    RUN(test_held_asked(HEARS, 1));
    RUN(test_held_asked(STANDS_IN_LINE, 1));
    RUN(test_held_rested(0));
    RUN(test_held_rested(1));
    RUN(test_held_from_rest(BEHIND_A_NAP, 0));
    if (!TSAN) RUN(test_held_alone());
#ifdef __linux__
    if (!TSAN) RUN(test_held_how_late());
#endif
    for (int from = FROM_THE_START; from <= ONCE_OFF; from++) RUN(test_held_from_rest(from, 1));
#if !defined(__SANITIZE_THREAD__) && !defined(__SANITIZE_ADDRESS__)
#ifndef _WIN32
    RUN(test_held_stack(0));
#endif
    RUN(test_held_stack(1));
#endif
  }
#ifdef _WIN32
  RUN(test_held_far());
#endif
  no_stacks();
  left_nothing(handles, fds);
}
