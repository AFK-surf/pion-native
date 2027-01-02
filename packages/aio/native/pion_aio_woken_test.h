/* What becomes of a task that was woken, with several cores: `pion_aio_move.h`, and "What was woken" in `pion_aio_cores.h`. A part
 * of `pion_aio_fiber_test.h`. Each of these is red without the line that it is for. Where a time is measured it is the least of
 * several rounds: the system takes a thread its turn away now and then, but not each time. And how fast this machine is decides
 * about nothing: a test that needs a quick task says that it is one (`pion_aio_test_quick`), and one that needs whom it wakes in a
 * hand says of that one, too, that it did not take long (`pion_aio_test_took_long`). */
int32_t pion_aio_test_brisk(void), pion_aio_test_slow(int32_t were, int64_t turns, int64_t took);
int64_t pion_aio_test_unstuck(void), pion_aio_test_woken_looks(void), pion_aio_test_watch_calls(void), pion_aio_test_left(void);
int64_t pion_aio_test_guest_looks(void);
void pion_aio_test_doze(int64_t ns), pion_aio_test_rob(int32_t yes), pion_aio_test_quick(int32_t yes), pion_aio_test_get_on(int32_t yes);
void pion_aio_test_second(int64_t ns), pion_aio_test_soon(int64_t *out), pion_aio_test_ready_next(void);
int32_t pion_aio_test_took_long(void *chan, int32_t yes), pion_aio_test_all_asleep(int64_t io);
enum { IS_QUICK = 1, IS_STEADY, IS_LONG };
static void computes_for(int64_t us) { for (int64_t end = now_us() + us; now_us() < end;) {} }
static void gives_way(chan *none) { int64_t v; IS(__wrap_pion_chan_recv_timeout(none, 0, &v), -1); } /* the others go first */
/* Whoever is quick takes along whom it wakes: so one is called until it says that it is at this thread, and then goes on here to
 * wait for something else, which `waits` counts: as long as it lay in the hand the next wake would lay it where others get at it.
 * It has to wait already when it is called, so it gets ever more time for that. */
static int comes_here(chan *to, chan *back, _Atomic int *waits) {
  int64_t at = 0;
  int before = atomic_load(waits);
  for (int i = 0; i < 1000 && at != this_thread(); i++) {
    computes_for(i);
    pion_aio_test_quick(1);
    IS(__wrap_pion_chan_send(to, 1), 1);
    IS(__wrap_pion_chan_recv(back, &at), 1);
  }
  pion_aio_test_quick(1);
  IS(__wrap_pion_chan_send(to, 0), 1);
  while (atomic_load(waits) == before) gives_way(back);
  return at == this_thread();
}
static void is_called(chan *to, chan *back) {
  for (int64_t v;;) {
    IS(__wrap_pion_chan_recv(to, &v), 1);
    if (!v) return;
    IS(__wrap_pion_chan_send(back, this_thread()), 1);
  }
}

/* One that waited at the waker's own thread need not wait until the waker is done with what it computes, while another thread
 * has nothing to do, whatever the waker did (`GOES_ON` to `KEPT`): it goes on for long after each wake, so another thread is
 * called at once, and roused if it `dozes`; or for once, and then another one is called when it uses a channel again, or wakes
 * one more. The last one that it woke is taken out of its hand by whoever looks, and when nobody does, `stall_watch` calls the
 * others as it sees it there for the second time, 20 ms after the first (`KEPT`). What was in a lock is let go of behind the
 * unlock, before the waker calls the next one. Where that takes long `stall_watch` calls that one, and lays it at the thread
 * where it waited, which is the waker's; and as that one does not come it calls the one behind it, too, and so on, here to the
 * last one of the line, a thread without tasks, which is late as well. Then the waker finds that all were called, the last of
 * them elsewhere, and has to call the others to those that lie here (`BY_OLD`). No time is measured, since the system may keep
 * any thread from its turn, `stall_watch` too: what counts is how often that one looked and called. Now and then somebody else
 * does what a way should do itself, or it takes another call: so not each round has to go as it should, but one. */
enum { GOES_ON, BY_LOCK, BY_OLD, ROUSES, AGAIN, ONE_MORE, KEPT, WAYS };
enum { NOT_HERE, HELPED, ITS_WAY, WENT }; /* it did not begin with both of them here; it did not go as it should */
enum { SAW, FIRST, CALLS, NAP, NAPS, LATE, SOON }; /* of `pion_aio_test_soon` */
typedef struct { chan *to[2], *there, *back; lock m; int way, alone, went; int64_t at[2]; _Atomic int wait, ran, late; pthread_t last; } waker;
static waker *_Atomic g_waker;
static int has_lock(int way) { return way == BY_LOCK || way == BY_OLD; }
static void all_are_called(void *old) {
  waker *w = atomic_load(&g_waker);
  (void)old;
  for (int32_t n = 1, called = 0; called < n; usleep(100)) {
    pion_aio_test_look();
    n = pion_aio_test_lock_line(&w->m, &called, NULL);
  }
}
static void is_late(int32_t at) { if (at == 51) UNTIL(!atomic_load(&atomic_load(&g_waker)->late)); }
static void *stands_last(void *p) {
  waker *w = p;
  __wrap_pion_mutex_lock(&w->m);
  __wrap_pion_mutex_unlock(&w->m);
  return p;
}
static void line_gets(waker *w, int n) { UNTIL(pion_aio_test_lock_line(&w->m, NULL, NULL) == n); }
static void is_woken(fjob *j) {
  waker *w = (waker *)(uintptr_t)j->a;
  int64_t v;
  is_called(w->to[j->nth], w->back);
  w->at[j->nth] = this_thread();
  atomic_fetch_add(&w->wait, 1);
  if (has_lock(w->way)) { __wrap_pion_mutex_lock(&w->m); __wrap_pion_mutex_unlock(&w->m); }
  else IS(__wrap_pion_chan_recv(w->to[j->nth], &v), 1);
  j->got = this_thread();
  atomic_fetch_add(&w->ran, 1);
}
static void says_so(fjob *j) {
  int64_t v;
  while (__wrap_pion_chan_recv(j->in, &v) > 0) { j->got++; IS(__wrap_pion_chan_send(j->out, this_thread()), 1); }
}
/* The others have nothing to do: one of them looks and `dozes`, or none looks. With `KEPT` the only other one has given that up
 * too: one that has not looks by itself as soon as it is woken, whatever `stall_watch` told it (`find`). Of several, only one is
 * woken here, so not all of them get as far as that. */
static int are_away(const waker *w) {
  if (w->way == ROUSES) return HERE(IDLE) && HERE(DOZES);
  return HERE(ASLEEP) && !HERE(LOOKS) && (w->way != KEPT || w->alone || g_cores > 2 || HERE(GAVE_UP));
}
static void wakes_one(fjob *j) {
  waker *w = (waker *)(uintptr_t)j->a;
  int way = w->way, quick = way >= AGAIN, dozes = way == ROUSES;
  int64_t v;
  pion_aio_stay(1);
  if (has_lock(way)) __wrap_pion_mutex_lock(&w->m);
  j->got = this_thread();
  int here = comes_here(w->to[0], w->back, &w->wait) & comes_here(w->to[1], w->back, &w->wait);
  here = here && w->at[0] == this_thread() && w->at[1] == this_thread();
  if (way == BY_OLD) {
    line_gets(w, 2);
    CHECK(!pthread_create(&w->last, NULL, stands_last, w));
    line_gets(w, 3);
  }
  /* Nobody has anything to do, so `stall_watch` stops looking so often: this one that goes on has to call it. */
  for (int64_t calls = pion_aio_test_watch_calls(); j->nth && pion_aio_test_watch_calls() == calls;) IS(pion_aio_sleep(j->io, 50), 0);
  do {
    if (dozes) pion_aio_test_doze(100000000000);
    IS(__wrap_pion_chan_send(w->there, 0), 1);
    if (!quick) computes_for(LONG_ENOUGH);
    IS(__wrap_pion_chan_recv(w->back, &v), 1);
    for (int64_t end = now_us() + 2000; now_us() < end && !are_away(w);) {}
  } while (!are_away(w));
  pion_aio_test_quick(quick);
  int64_t robbed = pion_aio_test_unstuck(), seen[SOON], from = now_us(), most = !w->alone ? INT64_MAX : way == KEPT ? 50000 : 5000;
  pion_aio_test_soon(NULL);
  if (way == BY_LOCK) __wrap_pion_mutex_unlock(&w->m);
  else if (way == BY_OLD) __wrap_pion_mutex_set_and_unlock(&w->m, 0);
  else IS(__wrap_pion_chan_send(w->to[0], 1), 1);
  if (way == AGAIN) IS(__wrap_pion_chan_send(w->back, 1), 1);
  if (way == ONE_MORE) IS(__wrap_pion_chan_send(w->to[1], 1), 1);
  UNTIL(atomic_load(&w->ran) >= 1 + (way == ONE_MORE) || now_us() - from >= most);
  pion_aio_test_soon(seen);
  int own = way == KEPT ? seen[CALLS] == 1 : !seen[CALLS] && pion_aio_test_unstuck() <= robbed + (way == ONE_MORE);
  w->went = !here ? NOT_HERE : own ? ITS_WAY : HELPED;
  if (way == KEPT && seen[CALLS]) IS(seen[FIRST], 2);
  CHECK(seen[NAP] <= 20000000);
  if (dozes) pion_aio_test_doze(0);
  atomic_store(&w->late, 0);
  if (!has_lock(way) && way != ONE_MORE) IS(__wrap_pion_chan_send(w->to[1], 1), 1);
  if (way == AGAIN) IS(__wrap_pion_chan_recv(w->back, &v), 1);
  __wrap_pion_chan_close(w->there);
  pion_aio_stay(-1);
}
static int wakes_in(int64_t io, int way, int alone, int first) {
  waker w = {.to = {CHAN(1), CHAN(1)}, .there = CHAN(1), .back = CHAN(1), .m = {.mu = PTHREAD_MUTEX_INITIALIZER}, .way = way, .alone = alone};
  if (way == BY_OLD) {
    w.m.obj = 1, w.m.v = (int64_t)(uintptr_t)pion_alloc(8, 8, all_are_called), w.late = 1;
    atomic_store(&g_waker, &w);
    pion_aio_test_gap(is_late);
    pion_aio_test_lock_times(-1, 0, -1, INT64_C(3600) * 1000000000); /* the last one neither has the lock kept for it nor looks for itself */
  }
  fjob j[4];
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 4; i++) {
    j[i] = (fjob){.f = !i ? wakes_one : i < 3 ? is_woken : says_so, .io = io, .a = (int64_t)(uintptr_t)&w, .in = w.there, .out = w.back, .nth = i ? i - 1 : way == KEPT && first};
    fgo(&j[i]);
    UNTIL(alone || j[0].got); /* on a hired thread, and there it stays: so this one has to help it, too */
  }
  pion_aio_group_exit();
  if (way == BY_OLD) {
    CHECK(!pthread_join(w.last, NULL));
    pion_aio_test_gap(NULL);
    pion_aio_test_lock_times(-1, -1, -1, -1);
  }
  for (int i = 0; alone && i < 3; i++) IS(j[i].got, this_thread());
  for (int i = 0; i < 2; i++) pion_rc_dec(w.to[i]);
  pion_rc_dec(w.there);
  pion_rc_dec(w.back);
  return w.went;
}
static void test_woken_ways(int64_t io) {
  pion_aio_test_second(100000000000); /* `stall_watch` does not look by itself: whoever has something to do again has to call it */
  meet(&(fjob){.io = io}); /* so there are all threads */
  for (int way = 0; way < WAYS; way++) {
    int n[WENT] = {0};
    for (int round = 1; round <= 3 || !n[ITS_WAY]; round++) {
      n[wakes_in(io, way, 0, round == 1)]++;
      if (round == 100) fprintf(stderr, "way %d: of 100 rounds %d did not begin here, and %d did not go as they should\n", way, n[NOT_HERE], n[HELPED]);
    }
  }
  pion_aio_test_second(1000000000);
}
static void *sits_by(void *p) {
  fjob *of = p, j = {.f = gets_one, .io = of->io, .in = of->in};
  IS(pion_aio_group_enter(of->io), 0);
  fgo(&j);
  pion_aio_group_exit();
  return NULL;
}
/* What a guest's task woke is for that guest or a hired thread. The other guest has nothing to do and leaves it there. */
static void test_woken_guests(int64_t io) {
  fjob of = {.io = io, .in = CHAN(1)};
  pthread_t t;
  CHECK(!pthread_create(&t, NULL, sits_by, &of));
  for (int way = 0; way < WAYS; way++) if (way != ROUSES) wakes_in(io, way, 1, 0);
  IS(__wrap_pion_chan_send(of.in, 1), 1);
  CHECK(!pthread_join(t, NULL));
  pion_rc_dec(of.in);
}
/* Many that are woken at once go on at all threads, since each that has got some calls the next one, and none is lost though
 * there is not enough room for them. */
#define MANY_WOKEN 600
static void meets_woken(fjob *j) {
  int64_t v;
  atomic_fetch_add(&g_naps.held, 1);
  IS(__wrap_pion_chan_recv(j->in, &v), 0);
  meets(j);
}
static void test_woken_many(int64_t io) {
  static fjob j[MANY_WOKEN];
  meet(&(fjob){.io = io});
  for (int round = 0; round < TIMES(5, 2); round++) {
    _Atomic int n = 0;
    chan *c = CHAN(1);
    atomic_store(&g_naps.held, 0);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < MANY_WOKEN; i++) { j[i] = (fjob){.f = meets_woken, .io = io, .in = c, .a = (int64_t)(uintptr_t)&n, .limit = g_cores}; fgo(&j[i]); }
    while (atomic_load(&g_naps.held) < MANY_WOKEN) IS(pion_aio_sleep(io, 1), 0);
    __wrap_pion_chan_close(c);
    pion_aio_group_exit();
    IS(n, MANY_WOKEN);
    pion_rc_dec(c);
  }
}
/* The same where all of them waited at the thread that wakes them: twice as many as there are threads, which each have to get
 * one, though only the first one is called from here; and more than there is room for in the ring while the others compute. */
static void is_one_of(fjob *j) {
  int64_t v;
  is_called(j->in, j->out);
  atomic_fetch_add(&g_naps.held, 1);
  IS(__wrap_pion_chan_recv(g_naps.hold[0], &v), 0);
  meets(j);
}
static void has_a_core(fjob *j) {
  j->got = 1;
  UNTIL(atomic_load(&g_naps.over));
}
static void test_woken_here(int64_t io, int32_t many) {
  static fjob j[MANY_WOKEN], k[8];
  meet(&(fjob){.io = io});
  for (int round = 0; round < TIMES(5, 2); round++) {
    _Atomic int n = 0;
    chan *back = CHAN(1);
    g_naps.hold[0] = CHAN(1);
    atomic_store(&g_naps.held, 0);
    atomic_store(&g_naps.over, 0);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < many; i++) {
      j[i] = (fjob){.f = is_one_of, .io = io, .in = CHAN(1), .out = back, .a = (int64_t)(uintptr_t)&n, .limit = many == MANY_WOKEN ? 1 : g_cores};
      fgo(&j[i]);
      CHECK(comes_here(j[i].in, back, &g_naps.held));
    }
    for (int i = 1; many == MANY_WOKEN && i < g_cores; i++) { k[i] = (fjob){.f = has_a_core, .io = io}; fgo(&k[i]); UNTIL(k[i].got); }
    UNTIL(many == MANY_WOKEN || (HERE(ASLEEP) >= g_cores - 1 && !HERE(LOOKS)));
    __wrap_pion_chan_close(g_naps.hold[0]);
    atomic_store(&g_naps.over, 1);
    pion_aio_group_exit();
    IS(n, many);
    for (int i = 0; i < many; i++) pion_rc_dec(j[i].in);
    pion_rc_dec(back);
    pion_rc_dec(g_naps.hold[0]);
  }
}
/* One that wakes others in one turn at a thread where turns take long, each while it waits at a thread that has nothing to do. Each of these threads is called once, which takes a call of the system, and
 * whoever waits there behind that comes along. When all of them were left there one sender with a thousand receivers made such a call for each value, for as long as it never waited itself. */
static void gets_one_there(fjob *j) {
  j->a = (int64_t)(uintptr_t)pthread_self();
  atomic_fetch_add(&g_naps.held, 1);
  gets_one(j);
  j->got = 1;
}
static int is_first_there(const fjob *j, int i) {
  for (int k = 0; k < i; k++) if (j[k].a == j[i].a) return 0;
  return 1;
}
static void test_woken_by_one(int64_t io) {
  fjob j[8];
  const int others = g_cores - 1;
  meet(&(fjob){.io = io}); /* so there are all threads */
  for (int round = 0; round < 2; round++) { /* each turn counts by itself */
    int there = 0;
    atomic_store(&g_naps.held, 0);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i <= others; i++) { j[i] = (fjob){.f = gets_one_there, .io = io, .in = CHAN(1)}; fgo(&j[i]); }
    UNTIL(atomic_load(&g_naps.held) > others && HERE(ASLEEP) == others); /* so they are at other threads, and two of them at the same one */
    pion_aio_test_quick(2);
    const int64_t left = pion_aio_test_left();
    for (int i = 0; i <= others; i++) {
      if (!is_first_there(j, i)) continue;
      IS(__wrap_pion_chan_send(j[i].in, 1), 1);
      IS((int)(pion_aio_test_left() - left), ++there);
      UNTIL(j[i].got && HERE(ASLEEP) == others); /* what is left at a thread that has not come yet would stay there, too */
    }
    for (int i = 0; i <= others; i++) if (!is_first_there(j, i)) IS(__wrap_pion_chan_send(j[i].in, 1), 1);
    IS((int)(pion_aio_test_left() - left), there);
    pion_aio_group_exit();
    for (int i = 0; i <= others; i++) pion_rc_dec(j[i].in);
  }
}
/* They lie where others get at them until the very switch that has each go on, also where all that stand in line here take so long that nobody may go in front of them:
 * the only other thread is through with its own just as one of these begins to compute, and does all of them meanwhile. */
enum { THAT_WAIT = 16, THAT_COMPUTE = 6 };
static struct { _Atomic int woken, ran, began; } g_free;
static void waits_for_a_core(fjob *j) {
  int64_t v;
  is_called(j->in, j->out);
  atomic_fetch_add(&g_naps.held, 1);
  IS(__wrap_pion_chan_recv(g_naps.hold[0], &v), 0);
  atomic_fetch_add(&g_free.ran, 1);
}
static void computes_meanwhile(fjob *j) {
  while (!atomic_load(&g_free.woken)) IS(pion_aio_check(j->io), 0);
  if (atomic_exchange(&g_naps.over, 1)) return;
  atomic_store(&g_free.began, 1 + atomic_load(&g_free.ran));
  UNTIL(atomic_load(&g_free.ran) == THAT_WAIT);
}
static void test_woken_free(int64_t io, int are_long) {
  fjob j[THAT_WAIT], k[THAT_COMPUTE], other;
  meet(&(fjob){.io = io});
  for (int round = 1; round == 1 || atomic_load(&g_free.began) != 1; round++) { /* none had its turn before that one computed */
    SAY_WHY(round % 100 == 0, "%d of %d had their turn too early\n", atomic_load(&g_free.began) - 1, THAT_WAIT);
    chan *back = CHAN(1);
    g_naps.hold[0] = CHAN(1);
    atomic_store(&g_naps.held, 0);
    atomic_store(&g_naps.over, 0);
    memset(&g_free, 0, sizeof g_free);
    other = (fjob){.f = has_a_core, .io = io};
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < THAT_WAIT; i++) {
      j[i] = (fjob){.f = waits_for_a_core, .io = io, .in = CHAN(1), .out = back};
      fgo(&j[i]);
      CHECK(comes_here(j[i].in, back, &g_naps.held));
    }
    fgo(&other);
    UNTIL(other.got);
    pion_aio_test_get_on(1);   /* what begins from here on does so at this thread, */
    pion_aio_test_lap(1, NULL); /* which gives none away, */
    pion_aio_test_tick(13000000); /* and each turn takes 13 ms */
    for (int i = 0; i < THAT_COMPUTE; i++) { k[i] = (fjob){.f = computes_meanwhile, .io = io}; fgo(&k[i]); }
    for (int i = 0; pion_aio_test_counted() < 32; i++) { CHECK(i < 1000); IS(pion_aio_check(io), 0); }
    pion_aio_test_get_on(0);
    if (are_long) pion_aio_test_long(1);
    __wrap_pion_chan_close(g_naps.hold[0]);
    atomic_store(&g_free.woken, 1);
    pion_aio_group_exit();
    pion_aio_test_tick(0);
    IS(atomic_load(&g_free.ran), THAT_WAIT);
    for (int i = 0; i < THAT_WAIT; i++) pion_rc_dec(j[i].in);
    pion_rc_dec(back);
    pion_rc_dec(g_naps.hold[0]);
  }
}
/* Where its thread computes it does not stay (`rests`): whoever wakes it takes it along. Where that thread has nothing to do it
 * does, but of two woken there at once only one: they go on at the same moment (`both`). */
typedef struct { chan *to[2], *say; _Atomic int64_t at; _Atomic int set, ran; int both; } beside;
static void goes_on_beside(beside *b) { atomic_fetch_add(&b->ran, 1); UNTIL(!b->both || atomic_load(&b->ran) >= 2); }
static void waits_at_it(fjob *j) {
  beside *b = (beside *)(uintptr_t)j->a;
  for (int64_t again = 1; again;) {
    atomic_store(&b->at, this_thread());
    pion_aio_test_quick(1);
    IS(__wrap_pion_chan_send(b->say, 1), 1);
    IS(__wrap_pion_chan_recv(b->to[0], &again), 1);
  }
  goes_on_beside(b);
}
static void is_beside(fjob *j) {
  beside *b = (beside *)(uintptr_t)j->a;
  for (int64_t v, i = 0;; i++) {
    IS(__wrap_pion_chan_recv(b->say, &v), 1);
    if (atomic_load(&b->at) == this_thread()) break; /* the other one waits here, or this one would not go on */
    computes_for(i); /* as in `comes_here` */
    pion_aio_test_quick(1);
    IS(__wrap_pion_chan_send(b->to[0], 1), 1);
  }
  atomic_store(&b->set, 1);
  if (!b->both) { UNTIL(atomic_load(&b->ran)); }
  else {
    int64_t v;
    IS(__wrap_pion_chan_recv(b->to[1], &v), 1);
    goes_on_beside(b);
  }
}
static void test_woken_beside(int64_t io, int both) {
  meet(&(fjob){.io = io});
  for (int round = 0; round < 20; round++) {
    beside b = {.to = {CHAN(1), CHAN(1)}, .say = CHAN(1), .both = both};
    fjob j[2];
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = i ? is_beside : waits_at_it, .io = io, .a = (int64_t)(uintptr_t)&b}; fgo(&j[i]); }
    UNTIL(atomic_load(&b.set) && (!both || HERE(IDLE) >= g_cores - 1)); /* so they are at another thread */
    for (int i = 0; i <= both; i++) IS(__wrap_pion_chan_send(b.to[i], 0), 1);
    pion_aio_group_exit();
    for (int i = 0; i < 2; i++) pion_rc_dec(b.to[i]);
    pion_rc_dec(b.say);
  }
}
/* While somebody leaves one at a thread with nothing to do that thread does not go on (`sched_rests`): it would come to it only
 * after all that it does next. Here each goes on all the time, and to leave one there takes long. The one that is woken answers
 * while its waker computes, so at another thread, and waits there. */
static void naps_on(fjob *j) {
  atomic_fetch_add(&g_naps.held, 1);
  while (!atomic_load((_Atomic int *)(uintptr_t)j->a)) IS(pion_aio_sleep(j->io, 1), 0);
}
static void test_woken_left(int64_t io) {
  static fjob j[31];
  _Atomic int over = 0;
  chan *c = CHAN(1), *back = CHAN(1);
  int64_t v, left = pion_aio_test_left();
  atomic_store(&g_naps.held, 0);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 31; i++) { j[i] = (fjob){.f = i ? naps_on : says_so, .io = io, .in = c, .out = back, .a = (int64_t)(uintptr_t)&over}; fgo(&j[i]); }
  UNTIL(atomic_load(&g_naps.held) >= 30); /* so they are at other threads */
  pion_aio_test_post_gap(300);
  for (int i = 0; i < 20 || pion_aio_test_left() < left + 10; i++) {
    SAY_WHY(i == 2000, "only %lld were left at their threads\n", (long long)(pion_aio_test_left() - left));
    IS(__wrap_pion_chan_send(c, 1), 1);
    for (int64_t from = now_us(), past = 0; past < LONG_ENOUGH || (j[0].got <= i && past < 2000); past = now_us() - from) {}
    IS(__wrap_pion_chan_recv(back, &v), 1);
  }
  pion_aio_test_post_gap(0);
  atomic_store(&over, 1);
  __wrap_pion_chan_close(c);
  pion_aio_group_exit();
  if (getenv("SHOW")) fprintf(stderr, "left at their threads: %lld\n", (long long)(pion_aio_test_left() - left));
  pion_rc_dec(c);
  pion_rc_dec(back);
}
/* What another thread woke, and has to stay at its own, goes on with the next turn, not only once the ring is asked, which is
 * after 16 turns of these two. */
static struct { _Atomic int64_t turns, at, got; _Atomic int over; } g_hears;
static void gives_turns(fjob *j) {
  while (!atomic_load(&g_hears.over)) { gives_way(j->in); atomic_fetch_add(&g_hears.turns, 1); }
}
static void hears_it(fjob *j) {
  int64_t v;
  for (int i = 1; i <= j->limit; i++) {
    IS(__wrap_pion_chan_recv(j->in, &v), 1);
    atomic_store(&g_hears.at, atomic_load(&g_hears.turns));
    atomic_store(&g_hears.got, i);
  }
  atomic_store(&g_hears.over, 1);
}
static void *tells_it(void *p) {
  fjob *j = p;
  for (int i = 0; i < j->limit; i++) {
    int64_t at = atomic_load(&g_hears.turns);
    UNTIL(atomic_load(&g_hears.turns) > at + 2); /* it waits again, or the others would have no turn */
    IS(__wrap_pion_chan_send(j->in, 1), 1);
    at = atomic_load(&g_hears.turns);
    UNTIL(atomic_load(&g_hears.got) > i);
    j->a += atomic_load(&g_hears.at) - at <= 3;
  }
  return NULL;
}
static void test_woken_told(int64_t io) {
  fjob j[3];
  pthread_t t;
  chan *none = CHAN(1), *c = CHAN(1);
  memset(&g_hears, 0, sizeof g_hears);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 3; i++) { j[i] = (fjob){.f = i ? gives_turns : hears_it, .io = io, .in = i ? none : c, .limit = 50}; fgo(&j[i]); }
  CHECK(!pthread_create(&t, NULL, tells_it, &j[0]));
  pion_aio_group_exit();
  CHECK(!pthread_join(t, NULL));
  if (getenv("SHOW")) fprintf(stderr, "told: %lld of 50 soon\n", (long long)j[0].a);
  CHECK(j[0].a >= 30); /* a few may be late on a busy machine; else it would be one of five */
  pion_rc_dec(c);
  pion_rc_dec(none);
}
/* What lies in the ring, which never gets empty here, and what can go on already (`ready`) have their turns by turns. */
static struct { _Atomic int64_t rounds; _Atomic int over; } g_turns;
static void tells_two(fjob *j) {
  int64_t v;
  chan *to[2] = {CHAN(1), CHAN(1)}, *back = CHAN(2);
  fjob k[2];
  IS(pion_aio_group_enter(j->io), 0);
  for (int i = 0; i < 2; i++) { k[i] = (fjob){.f = says_so, .io = j->io, .in = to[i], .out = back}; fgo(&k[i]); }
  while (!atomic_load(&g_turns.over)) {
    CHECK(atomic_fetch_add(&g_turns.rounds, 1) < 100000); /* some 3000 will do */
    for (int i = 0; i < 2; i++) IS(__wrap_pion_chan_send(to[i], 1), 1);
    for (int i = 0; i < 2; i++) IS(__wrap_pion_chan_recv(back, &v), 1);
  }
  for (int i = 0; i < 2; i++) __wrap_pion_chan_close(to[i]);
  pion_aio_group_exit();
  for (int i = 0; i < 2; i++) pion_rc_dec(to[i]);
  pion_rc_dec(back);
}
static void has_turns(fjob *j) {
  for (int turns = 0; turns < 200 || atomic_load(&g_turns.rounds) < 200; turns++) gives_way(j->in);
  atomic_store(&g_turns.over, 1);
}
/* Where turns take long each that is woken had better have a thread for itself, so it is left at its own one. But that one is called once at most in a turn, and has what is left there behind that as well (L) until it
 * comes. Whoever is woken there then comes along with one that is quick, and nobody has to be called for each. That holds for each turn by itself, and one that wakes the same task again and again does not wake
 * many: that one keeps its thread. Its own tasks lie in the ring, as ever, and so does nothing in a hand with seats in two Ios.
 *
 * With a steady one they come along as well, but each lies in the ring, also where turns are short: in its hand they would wait for as long as it computes. The one that looks for such tasks is called for them once in a turn (C), if it sleeps until its
 * next look. One that goes on for long leaves each at its thread, and calls that one for each. And whoever looks
 * by itself had better sleep the next time if it would come along then (S; with a steady one, or a quick one whose turns take long, M, if it can: `test_woken_stays`). What belongs
 * to an Io in which the one that wakes it has no seat, or to another guest, never does. */
int32_t pion_aio_test_woken_apart(int32_t pace, int32_t slow, int32_t ios, int32_t there, int32_t kinds, int32_t late, int32_t n, char *out);
static void test_woken_apart(void) {
  enum { ELSEWHERE = 0, ANOTHERS = -1 }; /* of `ios` */
  static const struct { int pace, slow, ios, there, kinds, late; const char *is; } of[] = {
    {IS_QUICK, 0, 1, 3, 3, 0, "HHHHHHHH"}, {IS_QUICK, 1, 1, 3, 3, 0, "TTTHHHHH"}, {IS_QUICK, 1, 1, 3, 3, 1, "TTTLLLLL"}, {IS_QUICK, 0, 1, 3, 3, 2, "HHHHHHHH"},
    {IS_QUICK, 1, 1, 3, 3, 2, "LLLTTTHH"}, {IS_QUICK, 1, 1, 1, 8, 0, "THHHHHHH"}, {IS_QUICK, 1, 1, 1, 8, 1, "TLLLLLLL"}, {IS_QUICK, 1, 1, 1, 1, 0, "TTTTTTTT"},
    {IS_QUICK, 1, 1, 2, 1, 0, "TTHHHHHH"}, {IS_QUICK, 1, 2, 3, 3, 0, "TTTTTTTT"}, {IS_QUICK, 1, 2, 3, 3, 1, "TTTLLLLL"}, {IS_QUICK, 0, 1, 0, 8, 0, "HHHHHHHH"},
    {IS_QUICK, 1, 1, 0, 8, 0, "CCCCCCCC"}, {IS_QUICK, 1, 1, 0, 1, 0, "CCCCCCCC"},
    {IS_STEADY, 0, 1, 3, 3, 0, "CRRRRRRR"}, {IS_STEADY, 1, 1, 3, 3, 0, "TTTCRRRR"}, {IS_STEADY, 1, 1, 3, 3, 1, "TTTLLLLL"}, {IS_STEADY, 1, 2, 3, 3, 0, "TTTTTTTT"},
    {IS_STEADY, 0, 1, 0, 8, 0, "CRRRRRRR"}, {IS_STEADY, 1, 1, 0, 8, 0, "CRRRRRRR"},
    {IS_LONG, 0, 1, 3, 3, 0, "TTTTTTTT"}, {IS_LONG, 0, 1, 3, 3, 1, "TTTLLLLL"}, {IS_LONG, 1, 1, 3, 3, 0, "TTTTTTTT"}, {IS_LONG, 0, 1, 0, 8, 0, "CCCCCCCC"},
    {IS_QUICK, 0, 1, 3, 3, 3, "SSSSSSSS"}, {IS_QUICK, 1, 1, 3, 3, 3, "FFFFFFFF"}, {IS_STEADY, 0, 1, 3, 3, 3, "MMMMMMMM"}, {IS_STEADY, 1, 1, 3, 3, 3, "FFFFFFFF"}, {IS_LONG, 0, 1, 3, 3, 3, "FFFFFFFF"},
    {IS_QUICK, 0, 1, 3, 3, 4, "HHHSSSSS"}, {IS_QUICK, 1, 1, 3, 3, 4, "TTTMMMMM"}, {IS_STEADY, 1, 1, 3, 3, 4, "TTTMMMMM"}, {IS_LONG, 0, 1, 3, 3, 4, "TTTFFFFF"},
    {IS_STEADY, 0, ELSEWHERE, 3, 3, 0, "TTTTTTTT"}, {IS_STEADY, 0, ELSEWHERE, 3, 3, 3, "FFFFFFFF"}, {IS_STEADY, 0, ANOTHERS, 3, 3, 0, "TTTTTTTT"}, {IS_STEADY, 0, ANOTHERS, 3, 3, 3, "FFFFFFFF"},
  };
  for (int k = 0; k < (int)(sizeof of / sizeof *of); k++) {
    char is[9];
    const int32_t same = pion_aio_test_woken_apart(of[k].pace, of[k].slow, of[k].ios, of[k].there, of[k].kinds, of[k].late, 8, is);
    if (getenv("SHOW") || strcmp(is, of[k].is)) fprintf(stderr, "case %d: %s, to be %s\n", k, is, of[k].is);
    IS(strcmp(is, of[k].is), 0);
    IS(same, 1);
  }
}
/* Whom a steady task wakes had better sleep, since it comes along then. But a wait with a limit, one with a group open, one of a task that is bound (`pion_aio_stay`) or never leaves its thread, the
 * body of a group, and all of an Io in which the one that wakes them has no seat go on where they began. So these look on, or each value would take a call of the system. What the last wait was like does
 * not matter for that: here it stayed each time, or it would have come along at once. */
enum { MOVABLE, BY_LIMIT, BY_GROUP, BY_BOUND, BY_ONE }; /* what keeps it at its thread; `BY_ONE`: its Io has no other */
typedef struct { int64_t io, one; chan *c; int first, then, body, looked; _Atomic int64_t at; } waits_two;
static void waits_so(waits_two *w, int64_t io, int way) {
  int64_t v;
  int32_t looked = pion_aio_test_looked();
  if (way == BY_GROUP) IS(pion_aio_group_enter(io), 0);
  if (way == BY_BOUND) pion_aio_stay(1);
  IS(way == BY_LIMIT ? __wrap_pion_chan_recv_timeout(w->c, 60000, &v) : __wrap_pion_chan_recv(w->c, &v), 1);
  if (way == BY_BOUND) pion_aio_stay(-1);
  if (way == BY_GROUP) pion_aio_group_exit();
  w->looked = pion_aio_test_looked() - looked;
}
static void waits_after(fjob *j) { waits_so((waits_two *)(uintptr_t)j->a, j->io, MOVABLE); }
static void waits_twice(fjob *j) {
  waits_two *w = (waits_two *)(uintptr_t)j->a;
  waits_so(w, j->io, w->first);
  if (w->then != BY_ONE) { waits_so(w, j->io, w->then); return; }
  fjob k = {.f = waits_after, .io = w->one, .a = j->a}; /* another task, at the same thread */
  IS(pion_aio_group_enter(w->one), 0);
  fgo(&k);
  pion_aio_group_exit();
}
static void *stays_or_goes(void *p) { /* a new thread: it has not looked on in vain yet */
  waits_two *w = p;
  fjob j = {.f = waits_twice, .io = w->io, .a = (int64_t)(uintptr_t)w};
  IS(pion_aio_group_enter(w->io), 0);
  if (w->body) waits_twice(&j);
  else fgo(&j);
  pion_aio_group_exit();
  return NULL;
}
static void wakes_twice(fjob *j) { /* a steady one, at a thread that may run each task of its Io: so it is no guest's */
  waits_two *w = (waits_two *)(uintptr_t)j->a;
  atomic_store(&w->at, this_thread());
  for (int n = 1; n <= 2; n++) {
    until_waits(n);
    pion_aio_test_quick(3);
    IS(__wrap_pion_chan_send(w->c, n), 1);
  }
}
static void test_woken_stays(int64_t io) {
  static const struct { int first, then, body, other, looks; } of[] = {
    {BY_LIMIT, BY_LIMIT, 0, 0, 1}, {BY_LIMIT, MOVABLE, 0, 0, 0}, {BY_LIMIT, BY_GROUP, 0, 0, 1}, {BY_LIMIT, BY_BOUND, 0, 0, 1}, {BY_LIMIT, BY_ONE, 0, 0, 1},
    {BY_GROUP, BY_GROUP, 0, 0, 1}, {BY_GROUP, MOVABLE, 0, 0, 0}, {BY_BOUND, BY_BOUND, 0, 0, 1}, {BY_BOUND, MOVABLE, 0, 0, 0},
    {MOVABLE, MOVABLE, 1, 0, 1}, {MOVABLE, MOVABLE, 0, 1, 1},
  };
  int64_t other = pion_aio_open(PION_AIO_FIBERS, 10), one = (pion_aio_open)(PION_AIO_FIBERS, 10, 1);
  pion_aio_test_beside(2);
  for (int k = 0; k < (int)(sizeof of / sizeof *of); k++) {
    waits_two w = {.io = of[k].other ? other : io, .one = one, .c = CHAN(1), .first = of[k].first, .then = of[k].then, .body = of[k].body};
    fjob j = {.f = wakes_twice, .io = io, .a = (int64_t)(uintptr_t)&w};
    pthread_t t;
    watch_waits();
    IS(pion_aio_group_enter(io), 0);
    fgo(&j);
    UNTIL(atomic_load(&w.at)); /* at another thread, since this one computes */
    CHECK(atomic_load(&w.at) != this_thread());
    pion_aio_test_get_on(1); /* nobody takes the one that lies there */
    CHECK(!pthread_create(&t, NULL, stays_or_goes, &w));
    CHECK(!pthread_join(t, NULL));
    pion_aio_group_exit();
    pion_aio_test_get_on(0);
    pion_aio_test_gap(NULL);
    if (getenv("SHOW") || w.looked != of[k].looks) fprintf(stderr, "case %d: it looked on %d times, to be %d\n", k, w.looked, of[k].looks);
    IS(w.looked, of[k].looks);
    pion_rc_dec(w.c);
  }
  pion_aio_test_beside(0);
  IS(pion_aio_shutdown(other), 0);
  IS(pion_aio_shutdown(one), 0);
}
/* How long a task goes on behind a wake is measured over a few of its calls together. One is quick if all of these take less than the limit. One that wakes somebody again and again and computes for a little less than that before each is
 * steady, however many calls it takes until that is known, and one that computes for longer than that each time is neither. Nor is one that wakes two right after each other and then computes for 1 ms. */
int32_t pion_aio_test_pace(int32_t calls, int64_t each, int64_t last);
static void test_woken_pace(void) {
  static const struct { int pace, each, from, to; } of[] = {{IS_QUICK, 200, 0, 5}, {IS_QUICK, 750, 0, 0}, {IS_STEADY, 750, 1, 5}, {IS_LONG, 1250, 0, 5}};
  for (int k = 0; k < (int)(sizeof of / sizeof *of); k++) {
    for (int calls = of[k].from; calls <= of[k].to; calls++) {
      for (int round = 1, is = 0; is != of[k].pace; round++) { /* it may seem to take longer, never shorter */
        SAY_WHY(round == 100000, "one that makes %d calls with %d before each had pace %d\n", calls, of[k].each, is);
        is = pion_aio_test_pace(calls, of[k].each, of[k].each);
        CHECK(is >= of[k].pace);
      }
    }
  }
  IS(pion_aio_test_pace(1, 0, 200000), IS_LONG);
}
int32_t pion_aio_test_two_rings(void);
static void test_woken_two_rings(void) { IS(pion_aio_test_two_rings(), 2); }
/* One in line and 40 in a ring: each of these has a turn before the one in line has its next. Besides, one of them goes in front for each such turn, and while turns
 * take long as many as of those that wake each other on a thread without a ring. Whoever took long never does, nor anybody where all would wait too long for that. */
int32_t pion_aio_test_ring_rows(int32_t are_long, int32_t slow, int32_t fewer, int32_t *front);
static void test_woken_rows(void) {
  static const struct { int are_long, slow, fewer, front; } of[] = {
    {0, 0, 0, 1}, {1, 0, 0, 32}, {1, 0, 20, 12}, {0, 1, 0, 0}, {1, 1, 0, 0}, {0, 0, 32, 0}, {1, 0, 32, 0},
  };
  for (int k = 0; k < (int)(sizeof of / sizeof *of); k++) {
    int32_t front, row = pion_aio_test_ring_rows(of[k].are_long, of[k].slow, of[k].fewer, &front);
    if (getenv("SHOW")) fprintf(stderr, "ring %d: between two turns of the one in line %d go on, and %d in front\n", k, row, front);
    IS(row, 40);
    IS(front, of[k].front);
  }
}
/* Two that wake each other have so many turns for each of one that takes long, though that one was laid there first: more than one, whatever the turns take. */
int32_t pion_aio_test_gives_way(int32_t are_long, int32_t fewer);
static void test_woken_gives_way(void) {
  static const int32_t of[][3] = {{0, 0, 33}, {1, 0, 33}, {0, 20, 13}, {1, 20, 13}, {0, 32, 1}, {1, 32, 1}};
  for (int k = 0; k < (int)(sizeof of / sizeof *of); k++) IS(pion_aio_test_gives_way(of[k][0], of[k][1]), of[k][2]);
}
/* Whoever lies in a ring has its place among those in line, whatever becomes of these. */
int32_t pion_aio_test_ring_places(uint64_t seed, int32_t steps);
static void test_woken_places(void) {
  uint64_t seed = seed_or(1);
  for (int k = 0; k < TIMES(20, 4); k++, seed++) {
    int32_t line = pion_aio_test_ring_places(seed, 20000);
    if (line) fprintf(stderr, "places: seed %llu, line %d\n", (unsigned long long)seed, line);
    IS(line, 0);
  }
}
/* And where the tasks are far apart, so that there are crews: nobody is lost or left behind, whoever goes to another thread or comes from there. The steps are the same in each build. */
int32_t pion_aio_test_ring_crews(uint64_t seed, int32_t n, int32_t crew, int64_t round, int32_t steps, int32_t *crewed, int64_t *most);
static void test_woken_crews(void) {
  static const int32_t of[][4] = {{6, 2, 100000, 300}, {40, 4, 100000, 400}, {90, 8, 100000, 1000}, {300, 16, 100000, 3000}, {1000, 64, 60000, 20000}, {3000, 64, 60000, 60000}};
  int64_t all = 0, with = 0;
  for (int k = 0; k < 12; k++) {
    const int32_t *is = of[k % 6], steps = is[2] / TIMES(1, 5);
    const uint64_t seed = seed_or(1) + (uint64_t)k;
    int32_t crewed = 0;
    int64_t most = 0;
    const int32_t line = pion_aio_test_ring_crews(seed, is[0], is[1], is[3] * INT64_C(1000), steps, &crewed, &most);
    if (line || getenv("SHOW")) fprintf(stderr, "crews with seats: seed %llu, %d tasks, crews of %d: line %d, %d of %d turns with crews, longest wait %lld of %d us\n", (unsigned long long)seed, is[0], is[1], line, crewed, steps, (long long)most / 1000, is[3]);
    IS(line, 0);
    all += steps;
    with += crewed;
  }
  CHECK(with > all / 10); /* or little of this was there to see */
}
/* Whoever gives its turn while nobody stands in line has it again after three of those that lie in a ring, however many these are, and
 * each of them goes on when it is due or one turn later (`line_begins`). The one in the hand goes before all of these, and until it did all
 * of them lie where other threads get at them, since it may compute for long. Where turns take so long that another thread comes for them in
 * less, whoever gave its turn goes on behind all, and where they take still longer the one in the hand goes behind the others, too. */
static struct { int go, waits, ran, lay; } g_gives; /* all of it at one thread; `lay`: so many lay in a ring as the first one went on */
static void says_when(fjob *j) {
  int64_t v;
  while (!g_gives.go) IS(pion_aio_check(j->io), 0);
  g_gives.waits++;
  IS(__wrap_pion_chan_recv(j->in, &v), 1);
  if (!g_gives.ran) g_gives.lay = HERE(RING);
  j->got = g_gives.ran++;
}
static void test_woken_giver(int64_t io) {
  enum { ALL = 30, ARE_SHORT = 0, ARE_SLOW, TAKE_LONG }; /* no more than `pion_aio_test_long` lasts for */
  for (int way = ARE_SHORT; way <= TAKE_LONG; way++) {
    fjob j[ALL];
    int first = 0, most = 0, late = 0;
    memset(&g_gives, 0, sizeof g_gives);
    pion_aio_test_tick(way == ARE_SLOW ? 200000 : 500); /* a thread is slow from 2.5 us on, with a sanitizer from 100, and quick again only below a quarter of that */
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < ALL; i++) { j[i] = (fjob){.f = says_when, .io = io, .in = CHAN(1)}; fgo(&j[i]); }
    do IS(pion_aio_check(io), 0); while (HERE(SLOW) != (way == ARE_SLOW)); /* it is measured now and then */
    g_gives.go = 1;
    while (g_gives.waits < ALL) IS(pion_aio_check(io), 0);
    pion_aio_test_long(way == TAKE_LONG);
    if (way != ARE_SLOW) pion_aio_test_quick(1);
    for (int i = 1; i <= ALL; i++) IS(__wrap_pion_chan_send(j[i % ALL].in, 1), 1); /* number 0 lies in the hand, unless turns are slow */
    IS(HERE(HAND), way != ARE_SLOW);
    IS(HERE(RING), ALL - HERE(HAND));
    pion_aio_test_ready_next(); /* the next turn is the line's */
    IS(pion_aio_check(io), 0);
    first = g_gives.ran;
    for (int had; (had = g_gives.ran) < ALL;) {
      IS(pion_aio_check(io), 0);
      if (g_gives.ran - had > most) most = g_gives.ran - had;
    }
    pion_aio_group_exit();
    pion_aio_test_tick(0);
    for (int i = 0; i < ALL; i++) { late += llabs(j[i].got - i) > 1; pion_rc_dec(j[i].in); }
    if (getenv("SHOW")) fprintf(stderr, "gives its turn, way %d: %d others went on before it did again, then %d at most each time, and %d much sooner or later than due\n", way, first, most, late);
    IS(g_gives.lay, ALL - 1);
    IS(first, way == ARE_SHORT ? 1 : ALL);
    IS(most, way == ARE_SHORT ? 3 : 0);
    IS(late, way != ARE_SHORT);
  }
}
/* Whoever took long the last time does not go in front, also while most turns are short here, and each of its turns is measured, or nobody would hear that it is quick again:
 * two that wake each other take 10 ms each for 100 rounds of a hundred that stand in line, and then nothing. Beside them two that are quick all the time go in front in any case. */
static struct { int round, turns[2][2]; } g_marks; /* in the second half of the first 100 rounds, and in that of the next 100: turns of these two, and of the quick ones */
static void in_rounds(fjob *j) {
  while (g_marks.round < 200) {
    has_it_for(0);
    if (!j->nth) g_marks.round++;
    IS(pion_aio_check(j->io), 0);
  }
}
static void in_pairs(fjob *j) {
  int quick = j->nth / 2;
  int64_t v;
  for (int begins = j->nth % 2, over = 0; !over; begins = 0) {
    if (!begins) IS(__wrap_pion_chan_recv(j->in, &v), 1);
    over = g_marks.round >= 200;
    if (g_marks.round % 100 >= 50) g_marks.turns[g_marks.round / 100 % 2][quick]++;
    has_it_for(quick || g_marks.round >= 100 ? 0 : 10000);
    IS(__wrap_pion_chan_send(j->out, 1), 1);
  }
}
static void test_woken_marks(int64_t io) {
  enum { LINE = 100 };
  static fjob j[LINE + 4];
  chan *c[4] = {CHAN(1), CHAN(1), CHAN(1), CHAN(1)};
  memset(&g_marks, 0, sizeof g_marks);
  memset(&g_rows, 0, sizeof g_rows);
  pion_aio_test_tick(1000);
  IS(pion_aio_group_enter(io), 0);
  g_rows.looked = pion_aio_test_now(0);
  g_rows.had = pion_aio_test_switches();
  for (int i = 0; i < LINE + 4; i++) {
    j[i] = i < LINE ? (fjob){.f = in_rounds, .io = io, .nth = i} : (fjob){.f = in_pairs, .io = io, .in = c[i - LINE], .out = c[(i - LINE) ^ 1], .nth = i - LINE};
    fgo(&j[i]);
  }
  pion_aio_group_exit();
  pion_aio_test_tick(0);
  if (getenv("SHOW")) fprintf(stderr, "in 50 rounds: two that take long had %d turns, beside two that are quick with %d; once they are quick, %d and %d\n", g_marks.turns[0][0], g_marks.turns[0][1], g_marks.turns[1][0], g_marks.turns[1][1]);
  CHECK(g_marks.turns[0][0] <= 2 * 52); /* one each in a round, as whoever stands in line */
  CHECK(g_marks.turns[0][1] > 100 * 50);
  CHECK(g_marks.turns[1][0] > g_marks.turns[1][1] / 2);
  for (int i = 0; i < 4; i++) pion_rc_dec(c[i]);
}
/* The time for which nobody could go on is no part of the turn behind it, or one that took long once might count as slow for good. Where the last one that stopped has to stay, as with a
 * limit, its thread sleeps on that one's stack, and not even its `switches` say that it slept. So one like that goes on last each time, while the thread is told that turns take long; then two
 * more are woken in one go, so that both come out of the ring. By the clock of that thread, which goes by turns alone, 5 ms were over meanwhile. */
enum { RESTS = 4 };
static struct { chan *c[RESTS][2]; _Atomic int came; } g_rests;
static void slept_5ms(int32_t at) { if (at == 24) pion_aio_test_now(5000000); }
static void rests_often(fjob *j) {
  int64_t v;
  int last = j->nth == 2;
  for (int i = 0;; i++) {
    if (last) pion_aio_test_long(1);
    atomic_fetch_add(&g_rests.came, 1);
    if (i == RESTS) return;
    chan *c = g_rests.c[i][last];
    IS(last ? __wrap_pion_chan_recv_timeout(c, 60000, &v) : __wrap_pion_chan_recv(c, &v), 0);
  }
}
static void *ends_rests(void *io) {
  for (int i = 0; i < RESTS; i++)
    for (int last = 0; last < 2; last++) {
      UNTIL(atomic_load(&g_rests.came) == 3 * (i + 1) + 2 * last && pion_aio_test_all_asleep(*(const int64_t *)io));
      if (!last) IS(pion_aio_test_took_long(g_rests.c[i][0], 1), 0); /* none of the two is known to take long, until now */
      __wrap_pion_chan_close(g_rests.c[i][last]);
    }
  return NULL;
}
static void test_woken_rested(int64_t io) {
  fjob j[3];
  pthread_t t;
  atomic_store(&g_rests.came, 0);
  for (int i = 0; i < 2 * RESTS; i++) g_rests.c[i / 2][i & 1] = CHAN(1);
  pion_aio_test_tick(1000);
  pion_aio_test_gap(slept_5ms);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 3; i++) { j[i] = (fjob){.f = rests_often, .io = io, .nth = i}; fgo(&j[i]); }
  CHECK(!pthread_create(&t, NULL, ends_rests, &io));
  pion_aio_group_exit();
  CHECK(!pthread_join(t, NULL));
  pion_aio_test_gap(NULL);
  pion_aio_test_tick(0);
  for (int i = 0; i < 2 * RESTS; i++) pion_rc_dec(g_rests.c[i / 2][i & 1]);
}
/* A thread with nothing to do goes on with the first one that stands in line, though others came into its ring before that one. These come next from then on: whoever gives its turn has it again
 * behind three of them, not behind all (`ready_await`). Here all are woken in one go and seen from the last one on. The first has to stay, since it waits with a limit: so it stands in line, and
 * all others lie in the ring by then. */
enum { SLEPT = 30 };
static struct { chan *c; _Atomic int came; int lay, before, most, ran; } g_slept; /* so many lay there as it went on; had been there before it; and were there at most each time that it gave its turn */
static void slept_in_line(fjob *j) {
  int64_t v;
  atomic_fetch_add(&g_slept.came, 1);
  IS(__wrap_pion_chan_recv_timeout(g_slept.c, 60000, &v), 0);
  g_slept.lay = HERE(RING);
  g_slept.before = g_slept.ran;
  for (int had; (had = g_slept.ran) < SLEPT;) {
    IS(pion_aio_check(j->io), 0);
    if (g_slept.ran - had > g_slept.most) g_slept.most = g_slept.ran - had;
  }
}
static void slept_in_ring(fjob *j) {
  int64_t v;
  (void)j;
  while (!atomic_load(&g_slept.came)) IS(pion_aio_check(j->io), 0);
  atomic_fetch_add(&g_slept.came, 1);
  IS(__wrap_pion_chan_recv(g_slept.c, &v), 0);
  g_slept.ran++;
}
static void *ends_sleep(void *io) {
  UNTIL(atomic_load(&g_slept.came) == SLEPT + 1 && pion_aio_test_all_asleep(*(const int64_t *)io));
  __wrap_pion_chan_close(g_slept.c);
  return NULL;
}
static void test_woken_slept(int64_t io) {
  fjob j[SLEPT + 1];
  pthread_t t;
  memset(&g_slept, 0, sizeof g_slept);
  g_slept.c = CHAN(1);
  pion_aio_test_tick(500);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i <= SLEPT; i++) { j[i] = (fjob){.f = i ? slept_in_ring : slept_in_line, .io = io}; fgo(&j[i]); }
  CHECK(!pthread_create(&t, NULL, ends_sleep, &io));
  pion_aio_group_exit();
  CHECK(!pthread_join(t, NULL));
  pion_aio_test_tick(0);
  if (getenv("SHOW")) fprintf(stderr, "woken with %d in the ring: %d of them went on before the one in line, then %d at most each time that it gave its turn\n", g_slept.lay, g_slept.before, g_slept.most);
  IS(g_slept.lay, SLEPT);
  IS(g_slept.before, 0);
  IS(g_slept.most, 3);
  pion_rc_dec(g_slept.c);
}
/* One that lets the others go first while none can stays in the same turn. Each part of that counts by itself, since nobody would have waited for more than one: what took long
 * is not undone by the rest, and a few short ones are not long together. */
static const struct { int us[3], is_long; } g_parts[] = {{{2000, 0, 0}, 1}, {{0, 2000, 0}, 1}, {{0, 0, 2000}, 1}, {{200, 200, 200}, 0}};
enum { PARTED = sizeof g_parts / sizeof *g_parts };
static _Atomic int g_parted;
static void in_parts(fjob *j) {
  int64_t v;
  for (int i = 0; i < PARTED; i++) {
    pion_aio_test_long(1);
    for (int k = 0; k < 3; k++) {
      IS(pion_aio_check(j->io), 0); /* the first time that begins to measure */
      pion_aio_test_now((int64_t)g_parts[i].us[k] * 1000);
    }
    atomic_store(&g_parted, i + 1);
    IS(__wrap_pion_chan_recv(j->in, &v), 1);
  }
}
static void *sees_parts(void *of) {
  const fjob *j = of;
  for (int i = 0; i < PARTED; i++) {
    UNTIL(atomic_load(&g_parted) == i + 1 && pion_aio_test_all_asleep(j->io));
    IS(pion_aio_test_took_long(j->in, 0), g_parts[i].is_long);
    IS(__wrap_pion_chan_send(j->in, 1), 1);
  }
  return NULL;
}
static void test_woken_parts(int64_t io) {
  fjob j = {.f = in_parts, .io = io, .in = CHAN(1)};
  pthread_t t;
  atomic_store(&g_parted, 0);
  pion_aio_test_tick(1000);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  CHECK(!pthread_create(&t, NULL, sees_parts, &j));
  pion_aio_group_exit();
  CHECK(!pthread_join(t, NULL));
  pion_aio_test_tick(0);
  pion_rc_dec(j.in);
}
/* Where those who stand in line compute for so long that nobody goes in front any more one still does behind each of their turns: two quick ones that only talk to each other have as many turns
 * as the line has, not one each in a round of all. But that they have where each turn of the line is short and there are only so many (`ALL_SHORT`), also while the thread is told that turns
 * take long, as beside one whose do. Beside a few they have several for each turn of the line, also once somebody woke a hundred at the same time: these count only for as long as they last (`crowd`). */
enum { ALL_LONG = 40, ALL_SHORT = 250, A_CROWD = 100 };
static struct { int line, last, two, crowd; } g_amid; /* turns: of all in the line, up to the last one; of the two since half of these; how many of the crowd wait */
static void in_a_long_line(fjob *j) {
  while (g_amid.line < g_amid.last) {
    if (++g_amid.line == g_amid.last / 2) g_amid.two = 0;
    has_it_for((int)j->a);
    if (j->a < 300) pion_aio_test_long(1);
    IS(pion_aio_check(j->io), 0);
  }
}
static void is_of_many(fjob *j) {
  int64_t v;
  g_amid.crowd++;
  IS(__wrap_pion_chan_recv(j->in, &v), 0);
  has_it_for(1000);
}
static void wakes_many(fjob *j) {
  while (g_amid.crowd < A_CROWD) IS(pion_aio_check(j->io), 0);
  __wrap_pion_chan_close(j->in);
}
static void in_between(fjob *j) {
  int64_t v;
  for (int begins = !j->nth, over = 0; !over; begins = 0) {
    if (!begins) IS(__wrap_pion_chan_recv(j->in, &v), 1);
    over = g_amid.line >= g_amid.last;
    g_amid.two++;
    IS(__wrap_pion_chan_send(j->out, 1), 1);
  }
}
/* Tasks that share a few tokens: each takes one out of a `Channel`, computes for long, puts it back and wants the next one at once; or (`sends`) the other way round, where the `Channel`
 * has room for so few. All of them wait before there is the first. Whoever puts one back then stands behind all that wait, also while one of these is on its way already: so all have as many turns.
 * `its`: their thread has that `Channel` for itself. */
enum { WANT = 24, TO_SHARE = 5 };
static struct { int begun, all, had[WANT]; } g_tokens;
static void one_token(chan *c, int sends) {
  int64_t v;
  IS(sends ? __wrap_pion_chan_send(c, 1) : __wrap_pion_chan_recv(c, &v), 1);
}
static void wants_tokens(fjob *j) {
  for (g_tokens.begun++; g_tokens.all < 60 * WANT;) {
    one_token(j->in, (int)j->a);
    if (g_tokens.all++ >= 20 * WANT) g_tokens.had[j->nth]++;
    has_it_for(1000);
    one_token(j->in, !j->a);
  }
}
static void has_tokens(fjob *j) {
  while (g_tokens.begun < WANT) IS(pion_aio_check(j->io), 0);
  for (int i = 0; i < TO_SHARE; i++) one_token(j->in, !j->a);
}
/* These run by the clock of the test: `j` is so many of them. */
static void by_that_clock(int64_t io, fjob *j, int n) {
  memset(&g_rows, 0, sizeof g_rows);
  pion_aio_test_tick(1000);
  IS(pion_aio_group_enter(io), 0);
  g_rows.looked = pion_aio_test_now(0);
  g_rows.had = pion_aio_test_switches();
  for (int i = 0; i < n; i++) fgo(&j[i]);
  pion_aio_group_exit();
  pion_aio_test_tick(0);
}
static void test_locks_in_line(int64_t io); /* `pion_aio_lock_test.h` */
static void test_woken_between(int64_t io, int n, int crowd) { /* so many in line; and whether somebody wakes a crowd */
  static fjob j[ALL_SHORT + 2];
  chan *c[3] = {CHAN(1), CHAN(1), CHAN(1)};
  int all = n + 2;
  memset(&g_amid, 0, sizeof g_amid);
  g_amid.last = 800;
  for (int i = 0; i < n; i++) j[i] = (fjob){.f = in_a_long_line, .io = io, .a = n == ALL_SHORT ? 290 : 10000};
  for (int i = 0; i < 2; i++) j[n + i] = (fjob){.f = in_between, .io = io, .in = c[i], .out = c[i ^ 1], .nth = i};
  if (crowd)
    for (int i = 0; i <= A_CROWD; i++) j[all++] = (fjob){.f = i < A_CROWD ? is_of_many : wakes_many, .io = io, .in = c[2]};
  by_that_clock(io, j, all);
  if (getenv("SHOW")) fprintf(stderr, "beside %d turns of %d in line%s two that talk to each other had %d\n", g_amid.last / 2, n, crowd ? ", once somebody had woken a hundred," : "", g_amid.two);
  if (n == ALL_LONG) CHECK(g_amid.two >= g_amid.last / 2 * 9 / 10 && g_amid.two <= g_amid.last / 2 * 11 / 10);
  else if (n == ALL_SHORT) CHECK(g_amid.two <= 2 * (g_amid.last / 2 / n + 1));
  else CHECK(g_amid.two >= g_amid.last / 2 * 5);
  for (int i = 0; i < 3; i++) pion_rc_dec(c[i]);
}
static void test_woken_tokens(int64_t io, int sends, int its) {
  static fjob j[WANT + 1];
  chan *c = CHAN(TO_SHARE);
  memset(&g_tokens, 0, sizeof g_tokens);
  for (int i = 0; i < TO_SHARE && sends; i++) one_token(c, 1);
  for (int i = 0; i <= WANT; i++) j[i] = (fjob){.f = i < WANT ? wants_tokens : has_tokens, .io = io, .in = c, .a = sends, .nth = i};
  by_that_clock(io, j, WANT + 1);
  int most = 0, least = 1 << 30;
  for (int i = 0; i < WANT; i++) {
    if (g_tokens.had[i] > most) most = g_tokens.had[i];
    if (g_tokens.had[i] < least) least = g_tokens.had[i];
  }
  if (getenv("SHOW")) fprintf(stderr, "%s: of %d tasks each had %d to %d turns with one of %d tokens\n", sends ? "puts one in first" : "takes one out first", WANT, least, most, TO_SHARE);
  CHECK(most - least <= 2);
  IS(pion_aio_test_inside(c, -1), its);
  pion_rc_dec(c);
}
/* One that only asks for something each time that somebody wakes it, and computes for long once it has the answer, as with a connection of a pool. That it took long behind its wait for the system
 * says nothing about what it does when it is woken (`turn_ends`): so it goes in front of all that compute in line, and waits for its answer while they do. */
enum { ASKS = 20, IN_LINE = 5 };
static struct { int turns, told_at, late, waits, over; } g_asking; /* `turns`: so many had those in line; `late`: and the most of these that came between its wake and its turn */
static void asks_then_computes(fjob *j) {
  for (int i = 0; i < ASKS; i++) {
    g_asking.waits = 1;
    one_token(j->in, 0);
    if (i && g_asking.turns - g_asking.told_at > g_asking.late) g_asking.late = g_asking.turns - g_asking.told_at;
    IS(pion_aio_sleep(j->io, 1), 0);
    has_it_for(1000);
  }
  g_asking.over = 1;
}
static void computes_in_line(fjob *j) {
  while (!g_asking.over) {
    g_asking.turns++;
    has_it_for(1000);
    if (g_asking.waits) {
      g_asking.waits = 0;
      g_asking.told_at = g_asking.turns;
      one_token(j->in, 1);
    }
    IS(pion_aio_check(j->io), 0);
  }
}
static void test_woken_asks(int64_t io) {
  static fjob j[IN_LINE + 1];
  chan *c = CHAN(1);
  memset(&g_asking, 0, sizeof g_asking);
  for (int i = 0; i <= IN_LINE; i++) j[i] = (fjob){.f = i ? computes_in_line : asks_then_computes, .io = io, .in = c};
  by_that_clock(io, j, IN_LINE + 1);
  if (getenv("SHOW")) fprintf(stderr, "one that asks as soon as it is woken, and computes once it has the answer, let %d of %d in line go first\n", g_asking.late, IN_LINE);
  IS(g_asking.late, 0);
  pion_rc_dec(c);
}
/* Tasks that never have to wait: each takes the only value out of a `Channel`, computes and puts it back, as those do that all want the same `Lock` (`soft` 0), or with `io.put` (1).
 * Each has as many in a row as take `STRAIGHT_NS`, one at least, or as `STRAIGHT` calls make. The one behind which its turn ends has put the value back, or all others would find none
 * and from then on have a turn for each piece. That is so while each turn is measured (`told`), and beside `quick` ones, so many that `stall_watch` does not find any of them long. Of
 * a new one nobody knows how long its pieces take: it has a few more in a row (`first`) until it knows. And the kernel is asked behind each turn that lasted. */
int64_t pion_aio_test_clocked(void);
static struct { int who, row, least, most, first, all, last, soft, told, asked, rows[3]; } g_in_a_row;
static void has_a_row(fjob *j) {
  int64_t v;
  while (g_in_a_row.all < g_in_a_row.last) {
    if (g_in_a_row.told) pion_aio_test_long(1);
    IS(pion_aio_chan_recv(j->io, j->in, &v), 0);
    if (g_in_a_row.who != j->nth) {
      if (g_in_a_row.row && !g_in_a_row.rows[g_in_a_row.who]++) { if (g_in_a_row.row > g_in_a_row.first) g_in_a_row.first = g_in_a_row.row; }
      else if (g_in_a_row.all > g_in_a_row.last / 4 && g_in_a_row.all < g_in_a_row.last) {
        if (g_in_a_row.row < g_in_a_row.least) g_in_a_row.least = g_in_a_row.row;
        if (g_in_a_row.row > g_in_a_row.most) g_in_a_row.most = g_in_a_row.row;
      }
      g_in_a_row.who = j->nth;
      g_in_a_row.row = 0;
    }
    g_in_a_row.row++;
    g_in_a_row.all++;
    has_it_for((int)j->a);
    if (g_in_a_row.soft) IS(pion_aio_chan_send(j->io, j->in, v), 0);
    else IS(__wrap_pion_chan_send(j->in, v), 1);
  }
}
static void goes_by(fjob *j) {
  pion_aio_test_long(0);
  while (g_in_a_row.all < g_in_a_row.last) IS(pion_aio_check(j->io), 0);
  if (!g_in_a_row.asked) g_in_a_row.asked = pion_aio_test_long(0);
}
static void test_soft_rows(int64_t io) {
  static const struct { int us, soft, told, quick, row, first; } of[] = {
    {100, 0, 0, 0, 10, 12}, {100, 1, 0, 0, 10, 11}, {100, 0, 0, 100, 10, 12}, {100, 1, 0, 100, 10, 11}, {100, 0, 1, 0, 10, 10}, {1000, 0, 0, 0, 1, 3}, {1000, 1, 0, 0, 1, 2}, {1000, 0, 0, 100, 1, 3}, {5000, 0, 0, 0, 1, 3},
    {1, 0, 0, 0, 128, 130}, {1, 1, 0, 0, 64, 65}, {1, 0, 1, 0, 128, 128}, {1, 1, 1, 0, 64, 64},
  };
  for (int k = 0; k < (int)(sizeof of / sizeof *of); k++) {
    static fjob j[103];
    chan *c = CHAN(1);
    one_token(c, 1);
    memset(&g_in_a_row, 0, sizeof g_in_a_row);
    g_in_a_row.least = 1 << 30;
    g_in_a_row.last = 4000;
    g_in_a_row.soft = of[k].soft;
    g_in_a_row.told = of[k].told;
    for (int i = 0; i < 3 + of[k].quick; i++) j[i] = (fjob){.f = i < 3 ? has_a_row : goes_by, .io = io, .in = c, .a = of[k].us, .nth = i};
    by_that_clock(io, j, 3 + of[k].quick);
    if (getenv("SHOW")) fprintf(stderr, "one value for three that compute for %d us with it%s%s%s: %d to %d times in a row, %d in a first turn, asked %d times\n", of[k].us, of[k].soft ? ", put back by `io.put`" : "", of[k].told ? ", while turns are measured" : "", of[k].quick ? ", beside quick ones" : "", g_in_a_row.least, g_in_a_row.most, g_in_a_row.first, g_in_a_row.asked);
    IS(g_in_a_row.least, of[k].row);
    CHECK(g_in_a_row.most <= of[k].row + of[k].told); /* the first look there does not count as a call */
    CHECK(g_in_a_row.first <= of[k].first);
    if (of[k].quick) CHECK(g_in_a_row.asked >= g_in_a_row.last / of[k].row * 9 / 10 && g_in_a_row.asked <= g_in_a_row.last / of[k].row * 11 / 10);
    pion_rc_dec(c);
  }
}
/* One whose pieces took nothing so far has long ones all of a sudden. Behind 3000 of them it has made sure that they are quick, so it does not look as its turn begins, and has some more
 * turns like that. But once its thread knows that turns take long, 20 to 40 ms behind the first, it looks with each. And behind 4 of them it looks again before it had as many long ones. */
static struct { int over, turns; int64_t late; } g_gets_slow;
static void gets_slow(fjob *j) {
  int64_t v;
  for (int i = 0; i < 1000; i++) IS(pion_aio_check(j->io), 0); /* its thread forgets the long turns of a test before */
  for (int i = 0; i < j->a + 300; i++) {
    IS(pion_aio_chan_recv(j->io, j->in, &v), 0);
    has_it_for(i < j->a ? 0 : 1000);
    IS(__wrap_pion_chan_send(j->in, v), 1);
  }
  g_gets_slow.over = 1;
}
static void lets_it_by(fjob *j) {
  for (int64_t from; !g_gets_slow.over;) {
    from = pion_aio_test_now(0);
    IS(pion_aio_check(j->io), 0);
    from = pion_aio_test_now(0) - from;
    g_gets_slow.turns++;
    if (from > g_gets_slow.late) g_gets_slow.late = from;
  }
}
static void test_soft_sudden(int64_t io) {
  for (int quick = 4; quick; quick = quick == 4 ? 3000 : 0) {
    static fjob j[2];
    chan *c = CHAN(1);
    one_token(c, 1);
    memset(&g_gets_slow, 0, sizeof g_gets_slow);
    for (int i = 0; i < 2; i++) j[i] = (fjob){.f = i ? lets_it_by : gets_slow, .io = io, .in = c, .a = quick};
    by_that_clock(io, j, 2);
    if (getenv("SHOW")) fprintf(stderr, "one gets slow behind %d quick pieces: the other one waits for %d us at most\n", quick, (int)(g_gets_slow.late / 1000));
    CHECK(quick != 4 ? g_gets_slow.late > 20000000 && g_gets_slow.late <= 43000000 : g_gets_slow.late < 5000000);
    pion_rc_dec(c);
  }
}
/* To read the clock takes as long as four such calls. Those that are quick do it twice in some 1000 of them, and those that wait in between hardly ever, also behind pieces that
 * took so long that they did it with each. */
static void asks_softly(fjob *j) {
  int64_t v = 0;
  chan *own = CHAN(1);
  for (int i = 0; i < 20; i++) {
    IS(pion_aio_chan_send(j->io, own, v), 0);
    IS(pion_aio_chan_recv(j->io, own, &v), 0);
    has_it_for(1000);
  }
  pion_rc_dec(own);
  for (int i = j->nth; i < 10000; i++) {
    if (i % 2) IS(pion_aio_chan_recv(j->io, j->in, &v), 0);
    else IS(pion_aio_chan_send(j->io, j->out, v), 0);
  }
  if (j->nth) IS(pion_aio_chan_send(j->io, j->out, v), 0);
}
static void never_asks(fjob *j) {
  int64_t v;
  for (int i = 0; i < 20000; i++) {
    IS(pion_aio_chan_send(j->io, j->in, i), 0);
    IS(pion_aio_chan_recv(j->io, j->in, &v), 0);
  }
}
/* One that is alone goes on after each wait without any other in between. What it waited for is none of its own time. */
static void sleeps_alone(fjob *j) {
  int64_t v;
  pion_aio_test_long(0);
  for (int i = 0; i < 50; i++) {
    for (int k = 0; k < 4; k++) {
      IS(pion_aio_chan_send(j->io, j->in, k), 0);
      IS(pion_aio_chan_recv(j->io, j->in, &v), 0);
    }
    IS(pion_aio_sleep(j->io, 1), 0);
  }
  g_in_a_row.asked = pion_aio_test_long(0);
}
static void calls_and_ends(fjob *j) {
  int64_t v;
  for (int i = 0; i < j->a; i += 2) {
    IS(pion_aio_chan_send(j->io, j->in, 1), 0);
    IS(pion_aio_chan_recv(j->io, j->in, &v), 0);
  }
}
static void test_soft_clock(int64_t io) {
  static fjob j[100];
  chan *c[3] = {CHAN(1), CHAN(1), CHAN(1)};
  for (int i = 0; i < 2; i++) j[i] = (fjob){.f = asks_softly, .io = io, .in = c[i], .out = c[i ^ 1], .nth = i};
  pion_aio_test_clocked();
  by_that_clock(io, j, 2);
  int64_t two = pion_aio_test_clocked();
  for (int i = 0; i < 3; i++) j[i] = (fjob){.f = never_asks, .io = io, .in = c[i]};
  by_that_clock(io, j, 3);
  int64_t three = pion_aio_test_clocked();
  if (getenv("SHOW")) fprintf(stderr, "two that wait for each other 10,000 times read the clock %d times; three that never wait, with 120,000 calls, %d times\n", (int)two, (int)three);
  CHECK(two >= 40 && two <= 2 * (4 * 20 + 10));
  CHECK(three >= 3 && three <= 3 * 12 + 120000 / 1024 * 2 + 6);
  for (int few = 2; few; few = few == 2 ? 8 : 0) { /* and there are many that make two calls and are over, or a few: these look once each, and do not each find out by themselves that they are quick */
    for (int i = 0; i < 100; i++) j[i] = (fjob){.f = calls_and_ends, .io = io, .in = c[i % 3], .a = few};
    by_that_clock(io, j, 100);
    int64_t each = pion_aio_test_clocked();
    if (getenv("SHOW")) fprintf(stderr, "a hundred with %d calls each read the clock %d times\n", few, (int)each);
    CHECK(few == 2 ? !each : each <= 120);
  }
  j[0] = (fjob){.f = sleeps_alone, .io = io, .in = c[0]};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j[0]);
  pion_aio_group_exit();
  if (getenv("SHOW")) fprintf(stderr, "one alone that waits 50 times for 1 ms: asked %d times\n", g_in_a_row.asked);
  CHECK(g_in_a_row.asked < 25);
  for (int i = 0; i < 3; i++) pion_rc_dec(c[i]);
}
/* A new one looks with its third call. Where its thread has looked a moment before that, all three count as quick, and it looks again only with the sixth from there on. So where others had their turns in between those
 * three it has so many in a row, though each takes long. But it has that once: from then on each has a turn of its own, though there too another one has always looked a moment before. And where nobody has, it looks with
 * each call at once. */
enum { NEW_PIECES = 40, NEW_FOUND = 15 };
static struct { int begun, pieces, row, most[2]; } g_new;
static void new_and_slow(fjob *j) {
  int64_t v;
  while (g_new.begun < NEW_PIECES - 1) IS(pion_aio_check(j->io), 0); /* so all others have a turn wherever this one lets them go first */
  for (int i = 0; i < NEW_PIECES; i++) {
    IS(pion_aio_chan_recv(j->io, j->in, &v), 0);
    if (++g_new.row > g_new.most[i >= NEW_FOUND]) g_new.most[i >= NEW_FOUND] = g_new.row;
    has_it_for(1000);
    g_new.pieces++;
    IS(__wrap_pion_chan_send(j->in, v), 1);
    if (i < 2) IS(pion_aio_check(j->io), 0);
  }
}
static void looks_then(fjob *j) { /* with its third call, once so many of these pieces are through */
  g_new.begun++;
  while ((g_new.row = 0, g_new.pieces < j->nth)) IS(pion_aio_check(j->io), 0);
  calls_and_ends(j);
}
static void test_soft_new(int64_t io) {
  for (int look = 0; look < 2; look++) {
    fjob j[NEW_PIECES];
    chan *c[2] = {CHAN(1), CHAN(1)};
    one_token(c[0], 1);
    memset(&g_new, 0, sizeof g_new);
    for (int i = 0; i < NEW_PIECES; i++) j[i] = (fjob){.f = i ? looks_then : new_and_slow, .io = io, .in = c[i != 0], .a = look ? 4 : 0, .nth = i + 1};
    by_that_clock(io, j, NEW_PIECES);
    if (getenv("SHOW")) fprintf(stderr, "a new one that takes long, and others %s: it has %d in a row, and later %d\n", look ? "look" : "do not look", g_new.most[0], g_new.most[1]);
    IS(g_new.most[0], look ? 6 : 1);
    IS(g_new.most[1], 1);
    for (int i = 0; i < 2; i++) pion_rc_dec(c[i]);
  }
}
/* A call that fails counts as well: the channel is closed, and the task goes round all the same. */
static void puts_in_vain(fjob *j) {
  int64_t v;
  for (int i = 0; i < 10 * 128; i++) IS(j->a ? pion_aio_chan_recv(j->io, j->in, &v) : pion_aio_chan_send(j->io, j->in, 1), INT64_MAX);
  g_gets_slow.over = 1;
}
static void test_soft_vain(int64_t io) {
  for (int takes = 0; takes < 2; takes++) {
    static fjob j[2];
    chan *c = CHAN(1);
    __wrap_pion_chan_close(c);
    memset(&g_gets_slow, 0, sizeof g_gets_slow);
    for (int i = 0; i < 2; i++) j[i] = (fjob){.f = i ? lets_it_by : puts_in_vain, .io = io, .in = c, .a = takes};
    by_that_clock(io, j, 2);
    if (getenv("SHOW")) fprintf(stderr, "one %s in vain: the other one goes on %d times\n", takes ? "takes" : "puts", g_gets_slow.turns);
    CHECK(g_gets_slow.turns >= 9 && g_gets_slow.turns <= 12);
    pion_rc_dec(c);
  }
}
/* One that has let the others go first since its turn lasted is known to take long, though its thread has so many quick ones that `stall_watch` finds none: whoever wakes it puts it behind the line. */
static struct { int waits, turns, behind; } g_lasted; /* so many turns of the others until it goes on that was called: the fewest */
static void known_long(fjob *j) {
  int64_t v;
  for (int round = 0; round < 5; round++) {
    for (int i = 0; i < 3; i++) {
      IS(pion_aio_chan_recv(j->io, j->in, &v), 0);
      has_it_for(1000);
      IS(pion_aio_chan_send(j->io, j->in, v), 0);
    }
    has_it_for(1000);
    g_lasted.waits = 1;
    IS(__wrap_pion_chan_recv(j->out, &v), 1);
    if (round && g_lasted.turns < g_lasted.behind) g_lasted.behind = g_lasted.turns; /* in the first one not all have begun */
    for (int i = 0; i < 3; i++) IS(pion_aio_check(j->io), 0);
  }
  g_lasted.waits = -1;
}
static void calls_the_long(fjob *j) {
  for (; g_lasted.waits >= 0; g_lasted.turns++) {
    if (g_lasted.waits) {
      g_lasted.waits = 0;
      IS(__wrap_pion_chan_send(j->out, 1), 1);
      g_lasted.turns = 0;
    }
    IS(pion_aio_check(j->io), 0);
  }
}
static void test_soft_known(int64_t io) {
  static fjob j[101];
  chan *c = CHAN(1), *to = CHAN(1);
  one_token(c, 1);
  memset(&g_lasted, 0, sizeof g_lasted);
  g_lasted.behind = 1 << 30;
  for (int i = 0; i < 101; i++) j[i] = (fjob){.f = i ? calls_the_long : known_long, .io = io, .in = c, .out = to};
  by_that_clock(io, j, 101);
  if (getenv("SHOW")) fprintf(stderr, "one that is known to take long goes on %d turns behind the call\n", g_lasted.behind);
  CHECK(g_lasted.behind >= 90);
  pion_rc_dec(c);
  pion_rc_dec(to);
}
/* One that takes long each time somebody wakes it, beside a hundred that are quick. It does not find that out by itself: each time it makes too few calls for that, or it has pieces that make two turns, a long one and a
 * quick one. Nobody sees such a turn begin in front, and `stall_watch` finds it in the middle of one if at all. But once 64 turns went by that nobody looked at, and 64 that took long all together, the next ones in front are
 * measured (`doubts`). From then on each of the others goes on again before that one had three turns. */
int64_t pion_aio_test_lasted(int32_t seen, int32_t told);
static struct { int waits, round, over, late; } g_longs; /* `late`: the last round in which one of the others waited for longer */
static void long_again(fjob *j) {
  int64_t v;
  for (int i = 0; i < j->limit; i++) IS(pion_aio_check(j->io), 0);
  for (; g_longs.round < 200; g_longs.round++) {
    g_longs.waits = 1;
    IS(__wrap_pion_chan_recv(j->out, &v), 1);
    for (int i = 0; i < j->nth; i++) {
      IS(pion_aio_chan_recv(j->io, j->in, &v), 0);
      has_it_for((int)j->a);
      IS(__wrap_pion_chan_send(j->in, v), 1);
    }
  }
  g_longs.over = 1;
}
static void wakes_it_again(fjob *j) {
  for (int had; !g_longs.over;) {
    if (g_longs.waits) {
      g_longs.waits = 0;
      IS(__wrap_pion_chan_send(j->out, 1), 1);
    }
    had = g_longs.round;
    IS(pion_aio_check(j->io), 0);
    if (g_longs.round - had > 2) g_longs.late = g_longs.round;
  }
}
static void test_soft_again(int64_t io) {
  static const struct { int us, pieces, begins; } of[] = {{350, 1, 0}, {100, 3, 0}, {100, 5, 0}, {10, 50, 0}, {100, 12, 30}, {1500, 1, 30}, {100, 13, 1000}};
  for (int k = 0; k < (int)(sizeof of / sizeof *of); k++) {
    static fjob j[101];
    chan *c = CHAN(1), *to = CHAN(1);
    one_token(c, 1);
    memset(&g_longs, 0, sizeof g_longs);
    for (int i = 0; i < 101; i++) j[i] = (fjob){.f = i ? wakes_it_again : long_again, .io = io, .in = c, .out = to, .a = of[k].us, .nth = of[k].pieces, .limit = of[k].begins};
    by_that_clock(io, j, 101);
    if (getenv("SHOW")) fprintf(stderr, "one that has %d pieces of %d us each time it is woken: the others wait for more than two turns of it up to round %d\n", of[k].pieces, of[k].us, g_longs.late);
    CHECK(g_longs.late <= 64);
    pion_rc_dec(c);
    pion_rc_dec(to);
  }
  for (int seen = 0; seen < 3; seen++)
    for (int told = 0; told < 2; told++) IS(pion_aio_test_lasted(seen, told), seen ? 1 : 2);
}
/* To measure a turn takes two looks at the clock and one at the kernel, so that is done only where turns take long on average. Two that wake each other go in front of three in line, which are quick. While each turn of the two takes
 * 37 us nobody looks, since 64 of them take less than eight long ones, with 100 somebody does. And behind one of 3 ms, where all others are quick, 32 are measured at most. */
int32_t pion_aio_test_doubted(void);
static void in_front(fjob *j) {
  int64_t v;
  for (int i = 0; i < 1000; i++) {
    if (i || j->nth) IS(__wrap_pion_chan_recv(j->in, &v), 1);
    if (i == 500 && !j->nth) { pion_aio_test_doubted(); pion_aio_test_long(0); } /* what was left of a test before is over by then */
    has_it_for(i < 500 ? 0 : i == 500 && !j->nth ? j->limit : (int)j->a);
    if (i < 999 || !j->nth) IS(__wrap_pion_chan_send(j->out, 1), 1);
  }
  if (j->nth) { g_in_a_row.asked = pion_aio_test_doubted(); g_in_a_row.told = pion_aio_test_long(0); g_lasted.waits = -1; }
}
static void test_soft_doubts(int64_t io) {
  static const struct { int us, once, least, most; } of[] = {{37, 37, 0, 0}, {100, 100, 500, 1000}, {20, 3000, 1, 32}};
  for (int k = 0; k < (int)(sizeof of / sizeof *of); k++) {
    fjob j[5];
    chan *c[2] = {CHAN(1), CHAN(1)};
    memset(&g_lasted, 0, sizeof g_lasted);
    for (int i = 0; i < 5; i++) j[4 - i] = (fjob){.f = i < 2 ? in_front : calls_the_long, .io = io, .in = c[i & 1], .out = c[~i & 1], .a = of[k].us, .limit = of[k].once, .nth = i}; /* the three begin first */
    by_that_clock(io, j, 5);
    if (getenv("SHOW")) fprintf(stderr, "two that wake each other, with turns of %d us and one of %d: %d of 1000 are measured\n", of[k].us, of[k].once, g_in_a_row.asked);
    CHECK(g_in_a_row.asked >= of[k].least && g_in_a_row.asked <= of[k].most);
    IS(g_in_a_row.told, 0); /* none of these took long, and no look counts the time since one of them began if it was not the last one */
    for (int i = 0; i < 2; i++) pion_rc_dec(c[i]);
  }
}
/* And whoever was quick after all goes in front as ever: of two that wake each other one goes there each other time, however long they compute, and behind each of their turns the line has one. (With turns that count as long the
 * line would have one behind 32 of theirs, and a hundred in line waited more than twice as long for that.) Where one of them takes long `once`, all in line have a turn before its partner goes on, and again before it does. */
static struct { int others, once, begun, over, row, most, turns, told; } g_each_other;
static void each_other(fjob *j) {
  int64_t v;
  while (g_each_other.begun < g_each_other.others) IS(pion_aio_check(j->io), 0);
  for (int i = 0; i < 400; i++) {
    if (i || j->nth) IS(__wrap_pion_chan_recv(j->in, &v), 1);
    if (i == 100 && !j->nth) { pion_aio_test_long(0); g_each_other.most = g_each_other.turns = 0; }
    if (++g_each_other.row > g_each_other.most) g_each_other.most = g_each_other.row;
    has_it_for(i == 200 && !j->nth && g_each_other.once ? g_each_other.once : (int)j->a);
    if (i < 399 || !j->nth) IS(__wrap_pion_chan_send(j->out, 1), 1);
  }
  if (j->nth) { g_each_other.told = pion_aio_test_long(0); g_each_other.over = 1; }
}
static void in_line_beside(fjob *j) {
  for (g_each_other.begun++; !g_each_other.over; g_each_other.turns++, g_each_other.row = 0) IS(pion_aio_check(j->io), 0);
}
static void test_soft_two(int64_t io) {
  static const struct { int us, others, once; } of[] = {{80, 100, 0}, {100, 100, 0}, {200, 100, 0}, {290, 100, 0}, {100, 3, 0}, {100, 4, 350}};
  for (int k = 0; k < (int)(sizeof of / sizeof *of); k++) {
    static fjob j[102];
    chan *c[2] = {CHAN(1), CHAN(1)};
    memset(&g_each_other, 0, sizeof g_each_other);
    g_each_other.others = of[k].others;
    g_each_other.once = of[k].once;
    for (int i = 0; i < 2 + of[k].others; i++) j[i] = (fjob){.f = i < 2 ? each_other : in_line_beside, .io = io, .in = c[i & 1], .out = c[~i & 1], .a = of[k].us, .nth = i};
    by_that_clock(io, j, 2 + of[k].others);
    if (getenv("SHOW")) fprintf(stderr, "two that wake each other and compute for %d us (and %d once) beside %d: %d times in a row, and the others had %d turns beside 600 of theirs; %d counted as long\n", of[k].us, of[k].once, of[k].others, g_each_other.most, g_each_other.turns, g_each_other.told);
    IS(g_each_other.most, of[k].once ? 2 : 1); /* behind that next one its partner goes on at once, and each other time from there on (with a hundred in line it depends: once 64 of their turns are over in a row, the thread counts as quick) */
    IS(g_each_other.told, of[k].once ? 2 * of[k].others + 3 : 0); /* these, and the three that one of the two has meanwhile. With `seats` nobody counted who stands there, and the partner went on at once */
    CHECK(g_each_other.turns >= 595);
    for (int i = 0; i < 2; i++) pion_rc_dec(c[i]);
  }
}
static void test_soft_turns(int64_t io) {
  RUN(test_soft_again(io));
  RUN(test_soft_doubts(io));
  RUN(test_soft_two(io));
  RUN(test_soft_known(io));
  RUN(test_soft_rows(io));
  RUN(test_soft_vain(io));
  RUN(test_soft_sudden(io));
  RUN(test_soft_clock(io));
  RUN(test_soft_new(io));
}
/* The rows of `test_fiber_long`, but with rings. Nobody has measured yet how long one takes that takes long for the first time, and it goes in front as if it were quick. But then nobody else does
 * until the line had as much time, whether it was woken into the hand or into a ring: neither the next one of forty that each take long, nor the other one of two that are quick else. That
 * holds up to the last of the 32 looks behind which the thread forgets that turns take long, though by then the look is over that takes that back. */
static void test_woken_first_time(int64_t io) {
  g_way = (struct way){.odd = 10000, .from = 1000, .odds = 100000, .late = 200000};
  rows_of(io, 40, 0);
  for (int i = 0, had = 0; i < ROWS; had += g_rows.rows[i++]) CHECK(had < g_way.from || g_rows.rows[i] <= 2);
  static const int told[] = {1, 10, 27, 28, 29};
  g_way = (struct way){.odd = 100000, .from = 340, .odds = 1};
  for (int k = 0; k < (int)(sizeof told / sizeof *told); k++) {
    int i = 0, had = 0;
    rows_of(io, 2, told[k]);
    do had += g_rows.rows[i++]; while (had <= g_way.from); /* it was in this row, */
    IS(had, g_way.from + 1); /* the last one there, */
    IS(g_rows.rows[i], 1); /* and in the next one the other one had its place in line */
  }
}
/* A hundred tasks go on one after the other, and each is over before its turn is measured (`turn_remains`): it calls the next one and computes for long, or does so with the lock that all of them want. That counts as with one that
 * stays: the line has as much time before the next one goes in front. So nobody there waits for more than a few of them, nor until all are through. */
enum { IN_A_CHAIN = 100 };
static void goes_and_ends(fjob *j) {
  if (j->m) __wrap_pion_mutex_lock(j->m);
  else if (j->nth) one_token(j->in, 0);
  for (int i = 0; !j->nth && i < 50; i++) IS(pion_aio_check(j->io), 0); /* by then all others wait, and their thread knows that turns take long */
  if (j->out) one_token(j->out, 1);
  has_it_for((int)j->a);
  g_lates.over = ++g_lates.n == IN_A_CHAIN;
  if (j->m) __wrap_pion_mutex_unlock(j->m);
}
void pion_aio_test_fair(int64_t each, int32_t looks); /* `pion_aio_lock_test.h` */
static void test_woken_ends(int64_t io) {
  static fjob j[IN_A_CHAIN + 3];
  static lock m;
  pion_aio_test_fair(500000, 0); /* `stall_watch` goes by the system's clock: it would call one after the other for the lock as soon as this thread is held up */
  for (int us = 1000; us <= 10000; us *= 10)
    for (int has = 0; has < 2; has++) {
      chan *c[IN_A_CHAIN];
      m = (lock){.mu = PTHREAD_MUTEX_INITIALIZER};
      memset(&g_lates, 0, sizeof g_lates);
      for (int i = 0; i < IN_A_CHAIN; i++) c[i] = CHAN(1);
      for (int i = 0; i < IN_A_CHAIN; i++) j[i] = (fjob){.f = goes_and_ends, .io = io, .in = c[i], .out = has || i == IN_A_CHAIN - 1 ? NULL : c[i + 1], .m = has ? &m : NULL, .a = us, .nth = i};
      for (int i = 0; i < 3; i++) j[IN_A_CHAIN + i] = (fjob){.f = late_in_line, .io = io, .a = 1000};
      by_that_clock(io, j, IN_A_CHAIN + 3);
      if (getenv("SHOW")) fprintf(stderr, "%d that go on one after the other%s and are over, %d us each: three in line wait for up to %d us\n", IN_A_CHAIN, has ? " with a lock" : "", us, (int)(g_lates.in_line / 1000));
      CHECK(g_lates.in_line <= 4000 * (int64_t)(us + 1000));
      for (int i = 0; i < IN_A_CHAIN; i++) pion_rc_dec(c[i]);
    }
  pion_aio_test_fair(500000, 1);
}
/* A task finds nothing in a channel, and one of the same thread is on its way that may send something soon. While turns are short it waits for that one. But that one stands in line, and once
 * turns take long all in there go on before it: so then the task takes what the next one waits to send, and goes on at once. */
static void sends_number(fjob *j) { IS(__wrap_pion_chan_send(j->out, j->nth), 1); }
enum { ALL_SEND = 5 };
static void takes_theirs(fjob *j) {
  int64_t v, had = 0;
  for (int i = 0; i < ALL_SEND; i++) {
    if (i == 2) { pion_aio_test_long(1); had = pion_aio_test_switches(); } /* the first one that waited sent what came last. It is called, and nobody else is before it goes on */
    IS(__wrap_pion_chan_recv(j->in, &v), 1);
    if (i == 2) j->got = pion_aio_test_switches() - had;
  }
}
static void test_woken_nothing_there(int64_t io) {
  enum { ALL = ALL_SEND };
  fjob j[ALL + 1];
  chan *c = CHAN(1);
  pion_aio_test_tick(1000);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i <= ALL; i++) { j[i] = (fjob){.f = i < ALL ? sends_number : takes_theirs, .io = io, .in = c, .out = c, .nth = i}; fgo(&j[i]); }
  pion_aio_group_exit();
  pion_aio_test_tick(0);
  if (getenv("SHOW")) fprintf(stderr, "found nothing there, and had it after %lld switches\n", (long long)j[ALL].got);
  IS(j[ALL].got, 0);
  pion_rc_dec(c);
}
static void test_woken_by_turns(int64_t io) {
  fjob j[5];
  chan *none = CHAN(1);
  memset(&g_turns, 0, sizeof g_turns);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 5; i++) { j[i] = (fjob){.f = i ? tells_two : has_turns, .io = io, .in = none}; fgo(&j[i]); }
  pion_aio_group_exit();
  pion_rc_dec(none);
}
/* The same with two that can go on already and seven that pass three things on in a circle, each for long, so that whom they
 * wake always lies in the ring: neither side has all the turns. */
static void passes_on(fjob *j) {
  int64_t v;
  while (__wrap_pion_chan_recv(j->in, &v) > 0 && !atomic_load(&g_turns.over)) {
    CHECK(atomic_fetch_add(&g_turns.rounds, 1) < 10000);
    pion_aio_test_quick(0);
    IS(__wrap_pion_chan_send(j->out, v), 1);
  }
  __wrap_pion_chan_close(j->out);
}
static void has_1000(fjob *j) {
  for (int turns = 0; turns < 1000; turns++) gives_way(j->in);
  atomic_store(&g_turns.over, 1);
}
static void test_woken_circle(int64_t io) {
  fjob j[9];
  chan *c[9];
  memset(&g_turns, 0, sizeof g_turns);
  for (int i = 0; i < 9; i++) c[i] = CHAN(3);
  for (int i = 0; i < 3; i++) IS(__wrap_pion_chan_send(c[2 * i], 1), 1);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 9; i++) { j[i] = (fjob){.f = i < 7 ? passes_on : has_1000, .io = io, .in = c[i], .out = c[(i + 1) % 7]}; fgo(&j[i]); }
  pion_aio_group_exit();
  if (getenv("SHOW")) fprintf(stderr, "circle: %lld steps for 1000 turns of each\n", (long long)g_turns.rounds);
  CHECK(g_turns.rounds > 250);
  for (int i = 0; i < 9; i++) pion_rc_dec(c[i]);
}
/* One that waited for room in a channel that is nearly full still need not go on next (`calm`), and one that took long the last time must not: it lies in the ring at
 * once, and never in the hand, whether it waited at this thread or at another one. With hardly anything in the channel it does. */
static void keeps_full(fjob *j) { while (__wrap_pion_chan_send(j->out, 1) > 0) atomic_fetch_add(&j->got, 1); }
static void test_woken_calm(int64_t io, int far) {
  int64_t v, pulled = pion_aio_test_pulled();
  if (far) meet(&(fjob){.io = io});
  for (int way = 0; way < 3; way++) {
    int most = way == 1 ? 32 : 2;
    chan *c = CHAN(most), *none = CHAN(1);
    fjob j = {.f = keeps_full, .io = io, .out = c};
    int held = 0;
    IS(pion_aio_group_enter(io), 0);
    fgo(&j);
    for (int i = 0; i < 100; i++) {
      if (far) { UNTIL(j.got >= most + i && HERE(IDLE) >= g_cores - 1); } /* it waits, at another thread */
      else while (j.got < most + i) gives_way(none);
      pion_aio_test_took_long(c, way == 2);
      pion_aio_test_quick(1);
      IS(__wrap_pion_chan_recv(c, &v), 1);
      held += HERE(HAND);
    }
    __wrap_pion_chan_close(c);
    pion_aio_group_exit();
    if (getenv("SHOW")) fprintf(stderr, "calm: far %d, room for %d, took long %d: %d in the hand\n", far, most, way == 2, held);
    if (way) IS(held, 0);
    else CHECK(held);
    pion_rc_dec(c);
    pion_rc_dec(none);
  }
  if (far) CHECK(pion_aio_test_pulled() > pulled);
}
/* One that goes on for long after each wake is known for that soon, though it was quick until now, and for so long that it is
 * measured as rarely as can be: then whom it wakes has another thread. Also where its thread does so much else in between that
 * turns are short there (`among`). The answer may be there before it has computed, on a machine that has nothing else to do each
 * time: so that has to take long enough for one that goes on behind it (`LONG_BEHIND`). */
static void slows_down(fjob *j) {
  int64_t at = 0, v;
  pion_aio_stay(1);
  pion_aio_test_quick(1);
  for (j->got = 0; j->got < 200 && (at == this_thread() || HERE(PACE) != IS_LONG); j->got++) {
    IS(__wrap_pion_chan_send(j->out, 1), 1);
    computes_for(j->nth ? LONG_BEHIND : 1000);
    IS(__wrap_pion_chan_recv(j->in, &at), 1);
    for (int i = 0; i < j->nth; i++) { IS(__wrap_pion_chan_send(j->in, 1), 1); IS(__wrap_pion_chan_recv(j->in, &v), 1); }
  }
  __wrap_pion_chan_close(j->out);
  pion_aio_stay(-1);
}
static void test_woken_slower(int64_t io, int among) {
  int64_t least = INT64_MAX;
  meet(&(fjob){.io = io});
  for (int round = 0; least > 100; round++) { /* `PACE_MOST`, and some until the other thread is there */
    SAY_WHY(round == 30, "known after %lld at best, among %d\n", (long long)least, among);
    chan *c[2] = {CHAN(1), CHAN(1)};
    fjob j[2];
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = i ? says_so : slows_down, .io = io, .in = c[i], .out = c[i ^ 1], .nth = among}; fgo(&j[i]); }
    pion_aio_group_exit();
    if (j[0].got < least) least = j[0].got;
    for (int i = 0; i < 2; i++) pion_rc_dec(c[i]);
  }
  if (getenv("SHOW")) fprintf(stderr, "slower: known after %lld, among %d\n", (long long)least, among);
}
/* Where each computes before it wakes the other one, and stops right after that, the tasks are quick, but turns take long at
 * their thread: whom one wakes is for whoever comes first, not in the hand. And one that waits at another thread stays there
 * (`apart`). The limit is not the same in both directions. A thread that gets one of them for the first time, however late, does
 * not know yet how long turns take there. */
static void computes_first(fjob *j) {
  int64_t v;
  for (int i = 0; i < 300; i++) {
    if (i || !j->nth) IS(__wrap_pion_chan_recv(j->in, &v), 1);
    computes_for(LONG_ENOUGH);
    IS(__wrap_pion_chan_send(j->out, 1), 1);
    if (!HERE(SLOW) || HERE(PACE) != IS_QUICK) continue;
    IS(HERE(HAND), 0);
    if (!j->limit || !HERE(RING)) j->got++;
    else UNTIL(!HERE(RING)); /* somebody comes for it, and from then on each has a thread */
  }
}
static void test_woken_slow_turns(int64_t io, int apart) {
  for (int64_t seen = 0, round = 0; seen < 100; round++) {
    SAY_WHY(round == 10, "a quick one woke another where turns take long only %lld times\n", (long long)seen);
    chan *c[2] = {CHAN(2), CHAN(2)};
    fjob j[2];
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = computes_first, .io = io, .in = c[i], .out = c[i ^ 1], .nth = i, .limit = apart}; fgo(&j[i]); }
    pion_aio_group_exit();
    for (int i = 0; i < 2; i++) { seen += j[i].got; pion_rc_dec(c[i]); }
  }
  if (apart) return;
  IS(pion_aio_test_slow(0, 100, 499), 0);
  IS(pion_aio_test_slow(0, 100, 500), 1);
  IS(pion_aio_test_slow(1, 100, 125), 1);
  IS(pion_aio_test_slow(1, 100, 124), 0);
}
/* `stall_watch` looks often only while some thread goes on with its tasks. A group with one core is open meanwhile, and has none: once there
 * is nothing to look at that thread ends, and may leave it as it was. */
static void test_woken_watch(int64_t io) {
  int64_t one = (pion_aio_open)(PION_AIO_FIBERS, 100, 1);
  CHECK(one > 0);
  IS(pion_aio_group_enter(one), 0);
  UNTIL(!pion_aio_test_brisk());
  IS(pion_aio_group_enter(io), 0);
  UNTIL(pion_aio_test_brisk());
  pion_aio_group_exit();
  int32_t looks = 0; /* it stays so, too */
  for (int64_t since = now_us(), end = since + 60000000; looks++ < 1000 || now_us() < since + 5000;) {
    if (pion_aio_test_brisk()) { since = now_us(); looks = 0; }
    CHECK(since < end);
  }
  pion_aio_group_exit();
  IS(pion_aio_shutdown(one), 0);
}
/* And in between it does not sleep in what may end late on macOS (`poll_until`). */
static void test_woken_watch_in_time(int64_t io) {
  int64_t seen[SOON] = {0};
  IS(pion_aio_group_enter(io), 0);
  for (pion_aio_test_soon(NULL); seen[NAPS] < 3; nap(1)) pion_aio_test_soon(seen);
  IS(seen[LATE], 0);
  pion_aio_group_exit();
}
/* One task that only waits for the kernel, while no other thread has anything to do. Nobody looks for what was woken, its own
 * thread neither when it stops; `stall_watch` is not called each time that it goes on, which costs more than a small `send`; and
 * as long as no task here waited for another one its thread takes no lock for that, nor reads the clock (`sched_talks`). */
static void only_naps(fjob *j) {
  j->got = 1;
  UNTIL(HERE(GAVE_UP) && !HERE(LOOKS));
  IS(pion_aio_sleep(j->io, 1), 0); /* a thread that took this task looks on once for more of them (`lingers`) */
  int64_t looked = pion_aio_test_woken_looks(), calls = pion_aio_test_watch_calls(), from = now_us();
  for (int i = 0; i < 50; i++) IS(pion_aio_sleep(j->io, 1), 0);
  IS(pion_aio_test_woken_looks(), looked);
  CHECK(pion_aio_test_watch_calls() - calls <= 2 + (now_us() - from) / 20000);
  IS(HERE(TALKS), 0);
}
static void test_woken_alone(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 10);
  fjob j = {.f = only_naps, .io = io};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  UNTIL(j.got); /* so it has a thread of its own */
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
}
/* Those with nothing to do take out of each hand what they see there, at the very moment when its thread does so too: each task
 * goes on once for each time that it was woken, and at one thread. One that has to stay at its own is none of them (`limit`). Once the two are at different ones, and one core does all of this,
 * each word takes a turn of the system. So all of this ends when its time is over and one was taken. */
#define ROBBED TIMES(3000, 300)
typedef struct { int64_t had, end; _Atomic int64_t most; } talk; /* taken before this, until when, and so many words at most */
static void talks_on(fjob *j) {
  talk *of = (talk *)(uintptr_t)j->a;
  if (j->limit) pion_aio_stay(1);
  int64_t at = this_thread();
  if (!j->nth) IS(__wrap_pion_chan_send(j->out, 0), 1);
  for (int64_t i = j->nth ^ 1, v; i < atomic_load(&of->most); i += 2) {
    IS(__wrap_pion_chan_recv(j->in, &v), 1);
    IS(v, i);
    if (j->limit) IS(this_thread(), at);
    IS(__wrap_pion_chan_send(j->out, v + 1), 1);
    /* Not among the last words, when the other one may be over. */
    if (!j->nth && i % 16 < 2 && atomic_load(&of->most) == ROBBED && i + 9 < ROBBED && pion_aio_test_unstuck() > of->had && now_us() > of->end) atomic_store(&of->most, i + 9);
  }
  if (j->limit) pion_aio_stay(-1);
}
static void test_woken_robbed(void) {
  int64_t unstuck = pion_aio_test_unstuck(), end = now_us() + 250000;
  pion_aio_test_rob(1);
  for (int round = 0; (round < 20 && now_us() < end) || pion_aio_test_unstuck() == unstuck; round++) { /* others may have the cores */
    SAY_WHY(round == 400, "none was taken out of a hand\n");
    int64_t io = pion_aio_open(PION_AIO_FIBERS, 100);
    chan *c[4];
    fjob j[4];
    talk of[2] = {{unstuck, end, ROBBED}, {unstuck, end, ROBBED}};
    int n = round & 1 ? 4 : 2;
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < n; i++) c[i] = CHAN(2);
    for (int i = 0; i < n; i++) { j[i] = (fjob){.f = talks_on, .io = io, .in = c[i], .out = c[i ^ 1], .limit = i & round >> 1 & 1, .nth = i & 1, .a = (int64_t)(uintptr_t)&of[i / 2]}; fgo(&j[i]); }
    pion_aio_group_exit();
    for (int i = 0; i < n; i++) pion_rc_dec(c[i]);
    IS(pion_aio_shutdown(io), 0);
  }
  pion_aio_test_rob(0);
  if (getenv("SHOW")) fprintf(stderr, "robbed: %lld\n", (long long)(pion_aio_test_unstuck() - unstuck));
}
/* The first task in the ring of a thread has been seen by that thread, which comes to it, and by another one, which takes half, before one
 * of them took it. Whoever is first has it, and the other one sees that and gets the next one: each goes on once. The one that takes half stops there with
 * the lock of the Io, and the thread itself may want that before it looks into its ring (`even_in`): then the two do not meet, and that round is given up. */
enum { BY_ITS_OWN = 20, BY_ANOTHER };
static struct { chan *to[2], *back; int64_t at[2]; _Atomic int waits, armed, seen, went[2]; int late, here; } g_same;
static int one_went(void) { return atomic_load(&g_same.went[0]) || atomic_load(&g_same.went[1]); }
static void sees_it(int32_t at) {
  if ((at != BY_ITS_OWN && at != BY_ANOTHER) || !atomic_load(&g_same.armed) || one_went()) return;
  atomic_fetch_or(&g_same.seen, 1 << (at - BY_ITS_OWN));
  int64_t end = now_us() + 1000000;
  UNTIL(one_went() || (at != g_same.late && atomic_load(&g_same.seen) == 3) || !atomic_load(&g_same.armed) || now_us() > end);
  if (now_us() > end) atomic_store(&g_same.armed, 0);
}
static void goes_on_once(fjob *j) {
  int64_t v;
  is_called(g_same.to[j->nth], g_same.back);
  g_same.at[j->nth] = this_thread();
  atomic_fetch_add(&g_same.waits, 1);
  IS(__wrap_pion_chan_recv(g_same.to[j->nth], &v), 1);
  IS(atomic_fetch_add(&g_same.went[j->nth], 1), 0);
  UNTIL(atomic_load(&g_same.went[!j->nth])); /* so long its thread does nothing else, and the next one is for the other thread */
  IS(__wrap_pion_chan_send(g_same.back, 1), 1);
}
static void wakes_both(fjob *j) {
  int64_t v;
  (void)j;
  pion_aio_stay(1);
  int here = comes_here(g_same.to[0], g_same.back, &g_same.waits) & comes_here(g_same.to[1], g_same.back, &g_same.waits);
  g_same.here = here && g_same.at[0] == this_thread() && g_same.at[1] == this_thread();
  pion_aio_test_quick(0); /* so both lie where the others get at them */
  for (int i = 0; i < 2; i++) IS(__wrap_pion_chan_send(g_same.to[i], 1), 1);
  atomic_store(&g_same.armed, 1); /* not before: whoever stops there has the lock of the Io, which a send may need */
  for (int i = 0; i < 2; i++) IS(__wrap_pion_chan_recv(g_same.back, &v), 1);
  pion_aio_stay(-1);
}
static void test_woken_once(int64_t io) {
  pion_aio_test_gap(sees_it);
  for (int late = BY_ITS_OWN; late <= BY_ANOTHER; late++)
    for (int round = 0, good = 0; !good; round++) { /* the other one may come before both are ready, or one of the two be elsewhere */
      SAY_WHY(round == 1000, "the two threads did not meet at it\n");
      fjob j[3];
      for (int i = 0; i < 2; i++) { g_same.to[i] = CHAN(1); g_same.went[i] = 0; }
      g_same.back = CHAN(1);
      g_same.waits = g_same.seen = 0;
      g_same.late = late;
      IS(pion_aio_group_enter(io), 0);
      for (int i = 0; i < 3; i++) { j[i] = (fjob){.f = i < 2 ? goes_on_once : wakes_both, .io = io, .nth = i}; fgo(&j[i]); }
      pion_aio_group_exit();
      good = atomic_exchange(&g_same.armed, 0) && g_same.here && g_same.seen == 3;
      for (int i = 0; i < 2; i++) { IS(g_same.went[i], 1); pion_rc_dec(g_same.to[i]); }
      pion_rc_dec(g_same.back);
      if (good && getenv("SHOW")) fprintf(stderr, "met in round %d\n", round);
    }
  pion_aio_test_gap(NULL);
}
/* With two guests what was woken is for a hired thread alone. Once one of them leaves the other one may take it, and is told. */
typedef struct { chan *to, *spare; _Atomic int leave, ran; } guests;
static void is_left(fjob *j) {
  guests *g = (guests *)(uintptr_t)j->a;
  int64_t v;
  j->got = 1;
  IS(__wrap_pion_chan_recv(g->to, &v), 1);
  atomic_store(&g->ran, 1);
}
static void keeps_thread(fjob *j) {
  guests *g = (guests *)(uintptr_t)j->a;
  j->got = 1;
  IS(__wrap_pion_chan_send(g->to, 1), 1);
  IS(__wrap_pion_chan_send(g->spare, 1), 1);
  IS(HERE(RING), 1);
  UNTIL(HERE(IDLE));
  atomic_store(&g->leave, 1);
  UNTIL(atomic_load(&g->ran));
}
static void *leaves_first(void *p) {
  fjob *of = p;
  IS(pion_aio_group_enter(of->io), 0);
  of->got = 1;
  UNTIL(atomic_load(&((guests *)(uintptr_t)of->a)->leave));
  pion_aio_group_exit();
  return NULL;
}
static void test_woken_last_guest(int64_t io) {
  for (int round = 0; round < 20; round++) {
    guests g = {.to = CHAN(1), .spare = CHAN(1)};
    fjob j[2], of = {.io = io, .a = (int64_t)(uintptr_t)&g};
    pthread_t t;
    IS(pion_aio_group_enter(io), 0);
    CHECK(!pthread_create(&t, NULL, leaves_first, &of));
    UNTIL(of.got);
    for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = i ? keeps_thread : is_left, .io = io, .a = of.a}; fgo(&j[i]); UNTIL(j[i].got); } /* both at the hired one */
    pion_aio_group_exit();
    CHECK(!pthread_join(t, NULL));
    pion_rc_dec(g.to);
    pion_rc_dec(g.spare);
  }
}
/* Of two guests one only waits, and looks, since a task of its own lies at a hired thread that gets on. A task of the other one's
 * wakes one, has it in its hand and computes. The guest that looks may not take that one, so a hired thread with nothing to do has
 * to look instead. That task is started with all others busy and this guest asleep: so it is the one that is called to look. */
typedef struct { chan *to; _Atomic int held, free, begun, lies, waits, ran, over; } two_guests;
static void lies_there(fjob *j) { j->got = 1; }
static void is_held(fjob *j) {
  two_guests *g = (two_guests *)(uintptr_t)j->a;
  atomic_fetch_add(&g->held, 1);
  UNTIL(atomic_load(&g->free));
}
static void has_one_there(fjob *j) {
  two_guests *g = (two_guests *)(uintptr_t)j->a;
  fjob k = {.f = lies_there, .io = j->io};
  atomic_store(&g->begun, 1);
  UNTIL(HERE(ASLEEP) == 1);
  IS(pion_aio_group_enter(j->io), 0);
  pion_aio_test_get_on(1);
  fgo(&k);
  atomic_store(&g->lies, 1);
  UNTIL(atomic_load(&g->over));
  pion_aio_group_exit();
  IS(k.got, 1);
}
static void *only_looks(void *p) {
  fjob *of = p, j = {.f = has_one_there, .io = of->io, .a = of->a};
  IS(pion_aio_group_enter(of->io), 0);
  fgo(&j);
  UNTIL(atomic_load(&((two_guests *)(uintptr_t)of->a)->begun)); /* at a hired thread */
  pion_aio_group_exit();
  return NULL;
}
static void lies_in_hand(fjob *j) {
  two_guests *g = (two_guests *)(uintptr_t)j->a;
  int64_t v;
  j->got = this_thread();
  atomic_store(&g->waits, 1);
  IS(__wrap_pion_chan_recv(g->to, &v), 1);
  CHECK(this_thread() != j->got);
  atomic_store(&g->ran, 1);
}
static void has_it_in_hand(fjob *j) {
  two_guests *g = (two_guests *)(uintptr_t)j->a;
  pion_aio_stay(1);
  while (!atomic_load(&g->waits)) IS(pion_aio_sleep(j->io, 0), 0);
  UNTIL(HERE(IDLE) == 1 && HERE(LOOKS));
  atomic_store(&g->free, 1);
  UNTIL(HERE(IDLE) == g_cores - 1);
  int64_t looks = pion_aio_test_guest_looks(), robbed = pion_aio_test_unstuck();
  pion_aio_test_quick(1);
  pion_aio_test_took_long(g->to, 0);
  IS(__wrap_pion_chan_send(g->to, 1), 1);
  UNTIL(atomic_load(&g->ran) || pion_aio_test_guest_looks() - looks > 300); /* no more than one, unless it keeps the watch */
  if (getenv("SHOW")) fprintf(stderr, "two guests: the one that waits looked on %d times\n", (int)(pion_aio_test_guest_looks() - looks));
  CHECK(atomic_load(&g->ran));
  IS(pion_aio_test_unstuck(), robbed + 1); /* it was in the hand */
  atomic_store(&g->over, 1);
  pion_aio_stay(-1);
}
static void with_two_guests(int64_t io, int n, void (*wakes)(fjob *)) { /* `n` hired ones have something to do */
  two_guests g = {.to = CHAN(1)};
  fjob j[8], of = {.io = io, .a = (int64_t)(uintptr_t)&g};
  pthread_t t;
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < n; i++) { j[i] = (fjob){.f = is_held, .io = io, .a = of.a}; fgo(&j[i]); }
  UNTIL(atomic_load(&g.held) == n);
  CHECK(!pthread_create(&t, NULL, only_looks, &of));
  UNTIL(atomic_load(&g.lies));
  for (int i = n; i < n + 2; i++) { j[i] = (fjob){.f = i == n ? wakes : lies_in_hand, .io = io, .a = of.a}; fgo(&j[i]); }
  pion_aio_group_exit();
  CHECK(!pthread_join(t, NULL));
  pion_aio_test_get_on(0);
  pion_rc_dec(g.to);
}
static void test_woken_two_guests(int64_t io) {
  meet(&(fjob){.io = io});
  with_two_guests(io, g_cores - 2, has_it_in_hand);
}
/* Here just one was hired, and is at something. So nobody sleeps who could look instead of that guest, but one more can be hired,
 * and it is that guest which has to do it: all others see that somebody looks. */
static void lays_it_there(fjob *j) {
  two_guests *g = (two_guests *)(uintptr_t)j->a;
  pion_aio_stay(1);
  while (!atomic_load(&g->waits)) IS(pion_aio_sleep(j->io, 0), 0);
  IS(HERE(IDLE), 1);
  IS(HERE(LOOKS), 1);
  pion_aio_test_quick(0);
  IS(__wrap_pion_chan_send(g->to, 1), 1);
  UNTIL(atomic_load(&g->ran));
  atomic_store(&g->over, 1);
  pion_aio_stay(-1);
}
static void test_woken_guest_hires(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 10);
  with_two_guests(io, 0, lays_it_there);
  IS(pion_aio_shutdown(io), 0);
}
/* A thread that could be hired counts as one that sleeps, for what was woken, too. At first there is one, which takes all of these
 * tasks, since each waits before the next one begins. Then the first of them wakes the others, and none ends before all are at it:
 * so each needs a thread of its own. */
typedef struct { chan *first, *rest; int hired, guest; _Atomic int wait, run; } several;
static void needs_a_core(fjob *j) {
  several *w = (several *)(uintptr_t)j->a;
  int64_t v;
  atomic_fetch_add(&w->wait, 1);
  IS(__wrap_pion_chan_recv(j->nth ? w->rest : w->first, &v), 1);
  for (int i = 1; !j->nth && i < g_cores; i++) IS(__wrap_pion_chan_send(w->rest, 1), 1);
  atomic_fetch_add(&w->run, 1);
  UNTIL(atomic_load(&w->run) >= g_cores);
}
static void test_woken_hires(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 10);
  several w = {.first = CHAN(1), .rest = CHAN(4)};
  fjob j[4];
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < g_cores; i++) {
    j[i] = (fjob){.f = needs_a_core, .io = io, .a = (int64_t)(uintptr_t)&w, .nth = i};
    fgo(&j[i]);
    UNTIL(atomic_load(&w.wait) > i && HERE(ASLEEP));
  }
  IS(__wrap_pion_chan_send(w.first, 1), 1);
  pion_aio_group_exit();
  pion_rc_dec(w.first);
  pion_rc_dec(w.rest);
  IS(pion_aio_shutdown(io), 0);
}
/* It wakes one and goes on for long. Where nobody knows that yet, and nobody sleeps, that one lies where a thread is hired for it at
 * once. But where all that it did before was quick (`nth`) it lies in its hand, and shows nowhere. */
static void goes_on_for_long(fjob *j) {
  several *w = (several *)(uintptr_t)j->a;
  pion_aio_test_quick(j->nth ? 1 : -1);
  IS(HERE(PACE), j->nth);
  UNTIL(HERE(IDLE) == w->guest);
  pion_aio_test_took_long(w->rest, 0);
  IS(__wrap_pion_chan_send(w->rest, 1), 1);
  IS(HERE(HAND), j->nth);
  UNTIL(atomic_load(&w->run));
}
static void is_run_there(fjob *j) {
  several *w = (several *)(uintptr_t)j->a;
  int64_t v;
  j->got = this_thread();
  atomic_fetch_add(&w->wait, 1);
  IS(__wrap_pion_chan_recv(w->rest, &v), 1);
  CHECK(this_thread() != j->got);
  IS(HERE(NTH), w->hired);
#ifndef _WIN32
  sigset_t now;
  IS(pthread_sigmask(SIG_SETMASK, NULL, &now), 0);
  CHECK(sigismember(&now, SIGUSR2) && !sigismember(&now, SIGUSR1) && !sigismember(&now, SIGSEGV));
#else
  IS(GetThreadPriority(GetCurrentThread()), THREAD_PRIORITY_NORMAL); /* until it was there it went before all others */
#endif
  atomic_store(&w->run, 1);
}
/* While `stall_watch` waits for the one that it hires, somebody else is refused a thread and relies on it: so it hires one more, and waits for that one in
 * the same way. The first one could take both tasks, or hire that one itself. So it stays where it begins until the other one is there. */
int32_t pion_aio_test_by_watch(void);
static struct { _Atomic int come, refused; } g_hires;
static void one_at_a_time(int32_t at) {
  if (at == 29 && !atomic_fetch_add(&g_hires.come, 1)) UNTIL(atomic_load(&g_hires.refused));
  if (at == 30) UNTIL(atomic_load(&g_hires.come) == 2);
}
static void needs_one_more(fjob *j) {
  several *w = (several *)(uintptr_t)j->a;
  pion_aio_test_quick(1);
  pion_aio_test_took_long(w->rest, 0);
  pion_aio_test_gap(one_at_a_time);
  IS(__wrap_pion_chan_send(w->rest, 1), 1);
  IS(HERE(HAND), 1);
  UNTIL(atomic_load(&g_hires.come));
  IS(pion_aio_group_enter(j->io), 0);
  fgo(j + 1);
  atomic_store(&g_hires.refused, 1);
  UNTIL(atomic_load(&w->run) == 2);
  pion_aio_group_exit();
}
static void is_one_of_two(fjob *j) {
  several *w = (several *)(uintptr_t)j->a;
  int64_t v;
  if (j->waits) {
    atomic_store(&w->wait, 1);
    IS(__wrap_pion_chan_recv(w->rest, &v), 1);
  }
  IS(pion_aio_test_by_watch(), 1);
#ifdef _WIN32
  IS(GetThreadPriority(GetCurrentThread()), THREAD_PRIORITY_NORMAL);
#endif
  atomic_fetch_add(&w->run, 1);
  UNTIL(atomic_load(&w->run) == 2);
}
static void test_woken_hires_two(void) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 3);
  several w = {.rest = CHAN(1)};
  fjob j[3];
  atomic_store(&g_hires.come, 0);
  atomic_store(&g_hires.refused, 0);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 3; i++) j[i] = (fjob){.f = i == 1 ? needs_one_more : is_one_of_two, .io = io, .a = (int64_t)(uintptr_t)&w, .waits = i < 2}; /* nobody is called for the first two: this thread runs them */
  fgo(&j[0]);
  while (!atomic_load(&w.wait)) IS(pion_aio_sleep(io, 1), 0);
  fgo(&j[1]);
  pion_aio_group_exit();
  pion_aio_test_gap(NULL);
  pion_rc_dec(w.rest);
  IS(pion_aio_shutdown(io), 0);
}
/* `stall_watch` hires one for what lies in a hand, also while another guest sleeps, which may not take it. That thread blocks what the
 * first one does, or as the first one of all (`hired` is 0) what the guest does, as if one of the program's had hired it: not all signals, as whoever began it. */
static void test_woken_hires_late(int quick, int hired, int guest) {
#ifndef _WIN32
  sigset_t one, had;
  sigemptyset(&one);
  sigaddset(&one, SIGUSR2);
  IS(pthread_sigmask(SIG_BLOCK, &one, &had), 0);
#endif
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, hired + 2); /* room for that one and no other: should the system hold it up, the next look would hire one more, which may come first */
  several w = {.rest = CHAN(1), .hired = hired, .guest = guest};
  fjob j[2], of = {.io = io, .in = CHAN(1)};
  pthread_t t;
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) j[i] = (fjob){.f = i ? goes_on_for_long : is_run_there, .io = io, .a = (int64_t)(uintptr_t)&w, .waits = !hired, .nth = quick};
  fgo(&j[0]);
  while (!hired && !atomic_load(&w.wait)) IS(pion_aio_sleep(io, 1), 0); /* nobody was called for it: this thread runs both */
  UNTIL(atomic_load(&w.wait) && HERE(ASLEEP) == hired);
  if (guest) CHECK(!pthread_create(&t, NULL, only_waits, &of));
  UNTIL(HERE(ASLEEP) == hired + guest);
  fgo(&j[1]);
  if (hired) UNTIL(atomic_load(&w.run)); /* this one does not take it */
  pion_aio_group_exit();
  if (guest) IS(__wrap_pion_chan_send(of.in, 1), 1);
  if (guest) CHECK(!pthread_join(t, NULL));
  pion_rc_dec(of.in);
  pion_rc_dec(w.rest);
  IS(pion_aio_shutdown(io), 0);
#ifndef _WIN32
  IS(pthread_sigmask(SIG_SETMASK, &had, NULL), 0);
#endif
}
/* Once its thread has a seat in one more Io nothing lies in its hand any more (`soon_none`), not even what it put there before
 * that: nobody could tell whose it is. After it left there it is as before. */
static void comes_to_other(fjob *j) {
  int64_t v;
  for (int round = 0; round < 3; round++) {
    for (int held = 0; !held;) {
      pion_aio_test_quick(1);
      IS(__wrap_pion_chan_send(j->out, 1), 1);
      if (!(held = HERE(HAND))) IS(__wrap_pion_chan_recv(j->in, &v), 1);
    }
    IS(pion_aio_group_enter(j->a), 0);
    IS(HERE(HAND), 0);
    IS(HERE(RING), 1);
    for (int i = 0; i < 200; i++) {
      IS(__wrap_pion_chan_recv(j->in, &v), 1);
      IS(__wrap_pion_chan_send(j->out, 1), 1);
      IS(HERE(HAND), 0);
    }
    pion_aio_group_exit();
    IS(__wrap_pion_chan_recv(j->in, &v), 1);
  }
  __wrap_pion_chan_close(j->out);
}
static void test_woken_second_seat(int64_t io) {
  int64_t other = pion_aio_open(PION_AIO_FIBERS, 10);
  chan *c[2] = {CHAN(1), CHAN(1)};
  fjob j[2];
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = i ? says_so : comes_to_other, .io = io, .a = other, .in = c[i], .out = c[i ^ 1]}; fgo(&j[i]); }
  pion_aio_group_exit();
  for (int i = 0; i < 2; i++) pion_rc_dec(c[i]);
  IS(pion_aio_shutdown(other), 0);
}
/* One call wakes tasks of two Ios, which no thread but its own may both run: each of the two is told (`seats_due`). */
typedef struct { chan *c; _Atomic int held, leave, waits, ran; } of_two;
static void holds_thread(fjob *j) {
  of_two *w = (of_two *)(uintptr_t)j->a;
  j->got = this_thread();
  atomic_fetch_add(&w->held, 1);
  UNTIL(atomic_load(&w->leave));
}
static void waits_closed(fjob *j) {
  of_two *w = (of_two *)(uintptr_t)j->a;
  int64_t v;
  atomic_fetch_add(&w->waits, 1);
  IS(__wrap_pion_chan_recv(w->c, &v), 0);
  j->got = this_thread();
  atomic_fetch_add(&w->ran, 1);
}
static void test_woken_of_two(void) {
  int64_t io[2] = {pion_aio_open(PION_AIO_FIBERS, 100), pion_aio_open(PION_AIO_FIBERS, 100)};
  for (int round = 0; round < 20; round++) {
    of_two w = {.c = CHAN(1)};
    fjob j[4];
    for (int i = 0; i < 2; i++) {
      IS(pion_aio_group_enter(io[i]), 0);
      j[i] = (fjob){.f = holds_thread, .io = io[i], .a = (int64_t)(uintptr_t)&w};
      fgo(&j[i]);
      UNTIL(atomic_load(&w.held) > i);
      j[i + 2] = (fjob){.f = waits_closed, .io = io[i], .a = (int64_t)(uintptr_t)&w};
      fgo(&j[i + 2]);
      while (atomic_load(&w.waits) <= i) IS(pion_aio_sleep(io[i], 1), 0); /* so it waits here */
    }
    atomic_store(&w.leave, 1);
    UNTIL(HERE(ASLEEP) && !HERE(LOOKS) && HERE(ASLEEP + 16) && !HERE(LOOKS + 16));
    __wrap_pion_chan_close(w.c);
    UNTIL(atomic_load(&w.ran) >= 2);
    pion_aio_group_exit();
    pion_aio_group_exit();
    for (int i = 0; i < 2; i++) IS(j[i + 2].got, j[i].got);
    pion_rc_dec(w.c);
  }
  for (int i = 0; i < 2; i++) IS(pion_aio_shutdown(io[i]), 0);
}

/* One thread, two stacks, three tasks. The second wakes the first and waits for its reply.
 * It is the third one's turn, but there is no stack for it until one of the first two ends. */
static void asks_once(fjob *j) {
  int64_t v;
  pion_aio_test_quick(0);
  pion_aio_test_tick(1000); /* turns are short here, however long the machine takes for them */
  pion_aio_test_ready_next(); /* else the woken one has its turn before the third */
  pion_aio_test_took_long(j->out, 0);
  IS(__wrap_pion_chan_send(j->out, 1), 1);
  IS(HERE(RING), 1);
  IS(HERE(LACKS), 0);
  IS(__wrap_pion_chan_recv(j->in, &v), 1);
  j->got = HERE(LACKS); /* 1: so the third one did have its turn while a woken one was here */
  pion_aio_test_tick(0);
  IS(v, this_thread());
  __wrap_pion_chan_close(j->out);
}
static void test_woken_no_stack(void) {
  pion_aio_test_threads_left(0);
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 10);
  CHECK(io > 0);
  /* A thread that the system held up asks its ring at each turn, and then the third one stands in line again. */
  for (int round = 1, lacked = 0; !lacked; round++) {
    SAY_WHY(round == 100, "the task without a stack had no turn while a woken one was here\n");
    no_stacks();
    chan *to = CHAN(1), *back = CHAN(1);
    _Atomic int ran = 0;
    fjob j[] = {{.f = says_so, .io = io, .in = to, .out = back},
                {.f = asks_once, .io = io, .in = back, .out = to},
                {.f = in_any_order, .io = io, .a = (int64_t)(uintptr_t)&ran}};
    IS(pion_aio_group_enter(io), 0);
    pion_aio_test_stacks_left(2);
    for (int i = 0; i < 3; i++) fgo(&j[i]);
    pion_aio_group_exit();
    pion_aio_test_stacks_left(-1);
    IS(j[0].got, 1);
    IS(atomic_load(&ran), 1);
    lacked = (int)j[1].got;
    pion_rc_dec(to);
    pion_rc_dec(back);
  }
  pion_aio_test_threads_left(-1);
  IS(pion_aio_shutdown(io), 0);
}

/* ---- What goes straight to the only one that waits ----
 * A value for one that waits at this thread does not go through the channel, and that one goes on next (`hands_over`). For all that an object has a count of its own for
 * whoever gets it, what lies there already comes first, and one that has to stay at its thread never lies where another one may take it. `io` has a single thread here. With
 * several cores the channel is everybody's, and with one core of `Auto` it is that thread's: each has such a way (`chan_send_shared`, `chan_send_own`). In the second case
 * one that has to stay there waits among the others, `Auto` has these leave first (`helm_give`): so not with that. */
static void gets_a_thing(fjob *j) {
  int64_t v;
  IS(__wrap_pion_chan_recv(j->in, &v), 1);
  let_go(v);
}
static void hands_a_thing(fjob *j) {
  int64_t v = thing();
  unsigned told = t_freezes;
  IS(g_waits, 1);
  pion_aio_test_quick(1);
  IS(__wrap_pion_chan_send(j->in, v), 1);
  IS(HERE(HAND), 1);
  CHECK(t_frozen == (void *)(uintptr_t)v && t_freezes == told + 1); /* another thread may take that task */
  let_go(v);
  IS(g_things, 1);
}
static void gets_it_there(fjob *j) {
  int64_t v;
  pion_aio_stay(1);
  IS(__wrap_pion_chan_recv(j->in, &v), 1);
  pion_aio_stay(-1);
}
static void hands_it_there(fjob *j) {
  IS(g_waits, 1);
  pion_aio_test_quick(1);
  IS(__wrap_pion_chan_send(j->in, 1), 1);
  IS(HERE(HAND) + HERE(RING), 0);
}
/* Three wait, and two values come. The first of them is on its way, and looks once it runs what else is there for the others. Before that the second one gives up, and sends
 * one more: the third one waits alone by then, but the value that comes next is not this one. */
static void waits_in_a_row(fjob *j) {
  int64_t v = 3;
  IS(pion_aio_chan_recv(j->io, j->in, &v), j->nth == 1 ? INT64_MAX : 0);
  if (j->nth == 1) {
    IS(j[-1].got, 0);
    pion_aio_test_quick(1);
    IS(__wrap_pion_chan_send(j->in, v), 1);
  }
  j->got = v;
}
static void sends_in_a_row(fjob *j) {
  IS(g_waits, 3);
  pion_aio_task_cancel(j[-2].id); /* so it stands in line, before the one that is woken now */
  pion_aio_test_quick(0);
  for (int i = 1; i <= 2; i++) IS(__wrap_pion_chan_send(j->in, i), 1);
  pion_aio_test_ready_next();
}
static void test_woken_straight(int64_t io, int stays) {
  static void (*const does[][2])(fjob *) = {{gets_a_thing, hands_a_thing}, {gets_it_there, hands_it_there}, {waits_in_a_row, sends_in_a_row}};
  pion_aio_test_tick(1000); /* turns are short here, however long the machine takes for them. Else one that took long does not come into the hand (`is_long`), and the second value goes to the second one (`long_way`) */
  for (int k = 0; k < 3; k++) {
    if (k == 1 && !stays) continue;
    int n = k == 2 ? 3 : 1;
    chan *c = __wrap_pion_chan_new(4, k == 0);
    fjob j[4];
    int64_t v;
    watch_waits();
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i <= n; i++) { j[i] = (fjob){.f = does[k][i == n], .io = io, .in = c, .nth = i}; fgo(&j[i]); }
    pion_aio_group_exit();
    pion_aio_test_gap(NULL);
    IS(g_things, 0);
    if (k == 2) { IS(j[0].got, 1); IS(j[2].got, 2); IS(__wrap_pion_chan_recv(c, &v), 1); IS(v, 3); }
    IS(__wrap_pion_chan_recv_timeout(c, 0, &v), -1);
    pion_rc_dec(c);
  }
  pion_aio_test_tick(0);
}
/* Who goes on next at a thread that has nobody to share with: the same steps in every build. */
static void test_woken_order(int64_t own) {
  RUN(test_woken_places());
  RUN(test_woken_crews());
  RUN(test_woken_rows());
  RUN(test_woken_gives_way());
  RUN(test_woken_apart());
  RUN(test_woken_pace());
  RUN(test_woken_giver(own));
  RUN(test_woken_marks(own));
  RUN(test_woken_rested(own));
  RUN(test_woken_slept(own));
  RUN(test_woken_parts(own));
  RUN(test_woken_between(own, ALL_LONG, 0));
  RUN(test_woken_between(own, ALL_SHORT, 0));
  RUN(test_woken_between(own, 4, 1));
  test_locks_in_line(own);
  RUN(test_woken_first_time(own));
  RUN(test_woken_ends(own));
  RUN(test_woken_nothing_there(own));
  for (int sends = 0; sends < 2; sends++) RUN(test_woken_tokens(own, sends, 0));
  test_soft_turns(own);
}
static void test_woken(int64_t io) {
  RUN(test_woken_ways(io));
  RUN(test_woken_many(io));
  RUN(test_woken_here(io, 2 * g_cores));
  RUN(test_woken_here(io, MANY_WOKEN));
  RUN(test_woken_beside(io, 0));
  RUN(test_woken_beside(io, 1));
  RUN(test_woken_left(io));
  if (!LINUX_HAS_IT) RUN(test_woken_by_one(io));
  RUN(test_woken_calm(io, 1));
  RUN(test_woken_stays(io));
  RUN(test_woken_slower(io, 0));
  RUN(test_woken_slower(io, 400));
  if (!LINUX_HAS_IT) RUN(test_woken_slow_turns(io, 1));
  RUN(test_woken_watch(io));
  RUN(test_woken_watch_in_time(io));
  RUN(test_woken_robbed());
  RUN(test_woken_once(io));
  if (g_cores > 2) RUN(test_woken_two_guests(io));
  if (g_cores > 2) RUN(test_woken_guest_hires());
  if (g_cores > 2) RUN(test_woken_hires());
  if (g_cores > 2) RUN(test_woken_hires_late(0, 1, 0));
  if (g_cores > 2) RUN(test_woken_hires_late(1, 1, 0));
  if (g_cores > 2) RUN(test_woken_hires_late(1, 1, 1));
  if (g_cores > 2) RUN(test_woken_hires_late(0, 0, 0));
  if (g_cores > 2) RUN(test_woken_hires_late(1, 0, 0));
  if (g_cores > 2) RUN(test_woken_hires_two());
  /* and where the system has no thread for a second core, so that everything stays here */
  int64_t own = pion_aio_open(PION_AIO_FIBERS, 300);
  int32_t cores = g_cores;
  pion_aio_test_threads_left(0);
  RUN(test_woken_guests(own));
  RUN(test_woken_told(own));
  RUN(test_woken_by_turns(own));
  RUN(test_woken_two_rings());
  if (!TSAN && !LINUX_HAS_IT) test_woken_order(own);
  RUN(test_woken_circle(own));
  RUN(test_woken_calm(own, 0));
  RUN(test_woken_straight(own, 1));
  if (!LINUX_HAS_IT) RUN(test_woken_slow_turns(own, 0));
  RUN(test_woken_second_seat(own));
  g_cores = 1; /* what this asks for it can rightly ask here, too */
  RUN(test_fiber_among_pairs(own, 2, 0));
  if (!TSAN && !LINUX_HAS_IT) RUN(test_fiber_late(own));
  g_cores = cores;
  pion_aio_test_threads_left(-1);
  IS(pion_aio_shutdown(own), 0);
}
