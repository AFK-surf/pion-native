/* The threads of an `Io` that do what lies in its pool: who of them is called for it, and who looks on for a while before it sleeps. A part of
 * `pion_aio_test.c`, included once. */
enum { CALLED, LOOKED, LOOKING, THREADS, IDLE, LATE_BY, HELD_UP, MINDS, SEEN, MINDERS, LOOKS_NOW, LIES, CALLED_LATE };
int64_t pion_aio_test_pool(int64_t io, int32_t what);
void pion_aio_test_pool_clock(int64_t ns), pion_aio_test_pool_lost(void), pion_aio_test_pool_held(int64_t ns, int32_t most);
#ifdef FIBERS
enum { SEES_CORES = 1 };
void pion_aio_test_pool_look(int64_t ns, int32_t in_turn), pion_aio_test_beside(int32_t cores);
int32_t pion_aio_test_in_pool(int64_t io, int32_t asleep);
#else
enum { SEES_CORES = 0 }; /* and nobody looks on */
#define pion_aio_test_beside(cores) ((void)(cores))
#endif
/* So many receives are over, each with the last word of the other end, and all threads but so many have nothing to do any more. */
static void are_over(int64_t io, int64_t b, int n, int but) {
  while (n-- > 0) {
    pion_aio_done d = one(b);
    IS(d.res, 0);
    pion_aio_batch_free(b, d.buf);
  }
  UNTIL(pion_aio_test_pool(io, IDLE) == pion_aio_test_pool(io, THREADS) - but);
}

/* Three of them sleep when something comes for each. Whoever brings that calls one, which is then on its way for all of it, and so has to call the
 * others, before it begins with its own: here none is through before the one behind it is. */
static void test_pool_passed_on(void) {
  enum { N = 3 };
  int raw[N], good = 0;
  pion_aio_test_beside(1); /* so none looks on */
  int64_t io = io_open(N), l = pion_aio_listen(io, "127.0.0.1", 9, 0), b = pion_aio_batch_open(io, N, 16), c[N];
  for (int i = 0; i < N; i++) c[i] = pair(io, l, &raw[i]);
  for (int round = 0; !good; round++) {
    int64_t called = pion_aio_test_pool(io, CALLED);
    for (int i = 0; i < N; i++) sub(b, PION_AIO_RECV, c[i], i);
    called = pion_aio_test_pool(io, CALLED) - called;
    for (int i = N; i-- > 0;) {
      CHECK(put(raw[i], "x", 1) == 1);
      pion_aio_done d = one(b);
      IS(d.tag, i);
      pion_aio_batch_free(b, d.buf);
    }
    IS(pion_aio_test_pool(io, THREADS), N);
    are_over(io, b, 0, 0);
    good = round && called == 1;
    SAY_WHY(round && round % 1000 == 0, "whoever brought it called %d of %d\n", (int)called, N);
  }
  pion_aio_batch_close(b);
  for (int i = 0; i < N; i++) hang_up(raw[i]);
  IS(pion_aio_shutdown(io), 0);
  pion_aio_test_beside(0);
}

/* Brings something that is over at once, since it comes behind the last word of the other end, and does so at this time. So many were called by then. */
static int64_t called_for(int64_t io, int64_t b, int64_t c, int64_t at) {
  int64_t called = pion_aio_test_pool(io, CALLED);
  pion_aio_test_pool_clock(at);
  sub(b, PION_AIO_RECV, c, 0);
  return pion_aio_test_pool(io, CALLED) - called;
}
/* The one that is called does not come. Once it is late, whoever brings something calls another one, and that has all of it done. */
static void test_pool_calls_another(void) {
  enum { N = 8, T = 1000000 };
  int raw[N];
  pion_aio_test_beside(1); /* so none looks on */
  int64_t io = io_open(N), l = pion_aio_listen(io, "127.0.0.1", 9, 0), b = pion_aio_batch_open(io, N, 16), c[N];
  int64_t late = pion_aio_test_pool(io, LATE_BY), called;
  for (int i = 0; i < N; i++) sub(b, PION_AIO_RECV, c[i] = pair(io, l, &raw[i]), 0);
  UNTIL(pion_aio_test_pool(io, THREADS) == N && !pion_aio_test_pool(io, IDLE));
  for (int i = 1; i < N; i++) hang_up(raw[i]);
  are_over(io, b, N - 1, 1);
  UNTIL(!pion_aio_test_pool(io, LOOKING));

  pion_aio_test_beside(4);
  pion_aio_test_pool_lost();
  IS(called_for(io, b, c[1], T), 1);
  IS(called_for(io, b, c[2], T), 0); /* from now on it is waited for */
  /* The one that still is at something is through with that, and takes what lies there. It does not call anybody, and as long as it does so nobody is late. */
  pion_aio_test_pool_clock(T + late);
  called = pion_aio_test_pool(io, CALLED);
  hang_up(raw[0]);
  are_over(io, b, 3, 0);
  IS(pion_aio_test_pool(io, CALLED), called);
  IS(called_for(io, b, c[1], T + late), 0);
  IS(called_for(io, b, c[2], T + late), 0);
  /* Now nobody takes anything any more. But with one core another one would have to wait for that as well. */
  IS(called_for(io, b, c[3], T + 2 * late - 1), 0);
  pion_aio_test_beside(1);
  IS(called_for(io, b, c[4], T + 2 * late - !SEES_CORES), 0);
  pion_aio_test_beside(4);
  pion_aio_test_pool_lost();
  IS(called_for(io, b, c[5], T + 2 * late), 1);
  /* That one is not late either before it was waited for that long. */
  IS(called_for(io, b, c[6], T + 3 * late), 0);
  CHECK(called_for(io, b, c[7], T + 4 * late) > 0);
  are_over(io, b, N - 1, 0);
  IS(pion_aio_test_pool(io, THREADS), N);
  pion_aio_batch_close(b);
  IS(pion_aio_shutdown(io), 0);
  pion_aio_test_pool_clock(0);
  pion_aio_test_beside(0);
}

#ifdef FIBERS
typedef struct { int64_t io, l, b, c; } looked_at;
static looked_at looked_at_with(int cores, int most) {
  int raw;
  pion_aio_test_beside(cores);
  looked_at a = {.io = io_open(most)};
  a.l = pion_aio_listen(a.io, "127.0.0.1", 9, 0);
  a.b = pion_aio_batch_open(a.io, most, 16);
  a.c = pair(a.io, a.l, &raw);
  hang_up(raw);
  return a;
}
/* Something to do that is over at once: what comes behind that last word. */
static void does(const looked_at *a) {
  sub(a->b, PION_AIO_RECV, a->c, 0);
  are_over(a->io, a->b, 1, 0);
}
/* Whoever has nothing left to do looks on for the next thing before it sleeps, and then nobody is called for that. */
static void test_pool_looks_on(void) {
  /* Not with one core, since whoever brings something needs that one. */
  looked_at a = looked_at_with(1, 2);
  int64_t looked = pion_aio_test_pool(a.io, LOOKED), called;
  for (int i = 0; i < 3; i++) does(&a);
  UNTIL(!pion_aio_test_pool(a.io, LOOKING));
  IS(pion_aio_test_pool(a.io, LOOKED), looked);
  pion_aio_batch_close(a.b);
  IS(pion_aio_shutdown(a.io), 0);

  /* Who did so in vain lets twice as many pass before the next, up to 64. */
  a = looked_at_with(4, 2);
  pion_aio_test_pool_look(1, 1);
  int nth = 1, next = 1;
  for (; nth <= 150; nth++) {
    does(&a);
    UNTIL(!pion_aio_test_pool(a.io, LOOKING));
    looked += nth == next;
    IS(pion_aio_test_pool(a.io, LOOKED), looked);
    if (nth == next) next += next < 64 ? next : 64;
  }
  /* The one for whom something came goes on with it each time, without a call or another thread. */
  pion_aio_test_pool_look(INT64_MAX / 2, 1);
  for (; nth <= next + 10; nth++) {
    called = pion_aio_test_pool(a.io, CALLED);
    does(&a);
    IS(pion_aio_test_pool(a.io, LOOKING), nth >= next);
    IS(pion_aio_test_pool(a.io, CALLED) - called, nth <= next);
  }
  IS(pion_aio_test_pool(a.io, THREADS), 1);
  /* And of two only one does so. Each has something to do before that, which is over only once both began. */
  int raw[2];
  for (int i = 0; i < 2; i++) sub(a.b, PION_AIO_RECV, pair(a.io, a.l, &raw[i]), 0);
  UNTIL(!pion_aio_test_pool(a.io, IDLE));
  IS(pion_aio_test_pool(a.io, THREADS), 2);
  for (int i = 0; i < 2; i++) hang_up(raw[i]);
  are_over(a.io, a.b, 2, 0);
  IS(pion_aio_test_pool(a.io, LOOKING), 1);
  pion_aio_test_pool_look(1, 1);
  does(&a);
  UNTIL(!pion_aio_test_pool(a.io, LOOKING));
  pion_aio_test_pool_look(0, 0);
  pion_aio_batch_close(a.b);
  IS(pion_aio_shutdown(a.io), 0);
  pion_aio_test_beside(0);
}
/* A task has one of that pool's threads do nothing, so many times, and each time only once all but so many (`nth`) have nothing to do any more.
 * `asleep`: that takes until the task's own thread sleeps. */
static void asks_pool(fjob *j, int32_t asleep) {
  for (int i = 0; i < j->limit; i++) {
    are_over(j->a, 0, 0, j->nth);
    IS(pion_aio_test_in_pool(j->a, asleep), 0);
  }
  atomic_store(&j->got, 1);
}
static void asks_asleep(fjob *j) { asks_pool(j, 1); }
static void asks_awake(fjob *j) { asks_pool(j, 0); }
/* Beside one that asks: its thread has something to do for so long. And what all threads of that pool wait for is over once it did. */
static void stays_awake(fjob *j) { while (!atomic_load(&j[-1].got)) IS(pion_aio_check(j->io), 0); }
static void hangs_up(fjob *j) { hang_up(j->nth); }
/* Whether one of them looks on behind the last answer. */
static int64_t looks_behind(int64_t pool, int32_t times, void (*f)(fjob *), int32_t but) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 2);
  fjob j[] = {{.f = f, .io = io, .a = pool, .limit = times, .nth = but}, {.f = stays_awake, .io = io}};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j[0]);
  if (f == asks_awake) fgo(&j[1]);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
  are_over(pool, 0, 0, but);
  return pion_aio_test_pool(pool, LOOKING);
}
/* The same behind one that lay there, since the only thread was at a receive. */
static int64_t looks_behind_one_that_lay(const looked_at *a) {
  int raw;
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 2);
  sub(a->b, PION_AIO_RECV, pair(a->io, a->l, &raw), 0);
  UNTIL(!pion_aio_test_pool(a->io, IDLE));
  fjob j[] = {{.f = asks_asleep, .io = io, .a = a->io, .limit = 1, .nth = 1}, {.f = hangs_up, .io = io, .nth = raw}};
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) fgo(&j[i]);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
  are_over(a->io, a->b, 1, 0);
  return pion_aio_test_pool(a->io, LOOKING);
}
static void closes(const looked_at *a) {
  pion_aio_test_pool_look(1, 1); /* or one looks on for ever */
  does(a);
  UNTIL(!pion_aio_test_pool(a->io, LOOKING));
  pion_aio_test_pool_look(0, 0);
  pion_aio_batch_close(a->b);
  IS(pion_aio_shutdown(a->io), 0);
  pion_aio_test_beside(0);
}
/* On a Mac nobody does so behind an answer that had to wake its thread, if nearly all of the last came alone, whoever asked: two threads that only
 * wake each other are quicker there. Each that came alone counts one, up to 64, and each other one takes eight off. From 32 on nobody looks. */
static void test_pool_sleeps_in_turn(void) {
#ifdef __APPLE__
  enum { SLEEPS = 1 };
#else
  enum { SLEEPS = 0 };
#endif
  looked_at a = looked_at_with(4, 2);
  int raw[2];
  pion_aio_test_pool_look(INT64_MAX / 2, 0);
  for (int i = 0; i < 2; i++) sub(a.b, PION_AIO_RECV, pair(a.io, a.l, &raw[i]), 0);
  UNTIL(pion_aio_test_pool(a.io, THREADS) == 2 && !pion_aio_test_pool(a.io, IDLE));
  for (int i = 0; i < 2; i++) hang_up(raw[i]);
  are_over(a.io, a.b, 2, 0); /* these lay there when their threads began */
  IS(looks_behind(a.io, 31, asks_asleep, 0), 1);
  IS(looks_behind(a.io, 1, asks_asleep, 0), 0);
  /* 33 with this one, and 25 with the next, since that thread is at something. */
  sub(a.b, PION_AIO_RECV, pair(a.io, a.l, &raw[0]), 0);
  are_over(a.io, a.b, 0, 1);
  IS(looks_behind(a.io, 1, asks_asleep, 1), 1);
  hang_up(raw[0]);
  are_over(a.io, a.b, 1, 0);
  IS(looks_behind(a.io, 6, asks_asleep, 0), 1);
  IS(looks_behind(a.io, 1, asks_asleep, 0), 0);
  closes(&a);

  /* Another pool begins anew. */
  a = looked_at_with(4, 1);
  pion_aio_test_pool_look(INT64_MAX / 2, 0);
  does(&a);
  IS(looks_behind(a.io, 31, asks_asleep, 0), 1);
  IS(looks_behind(a.io, 80, asks_asleep, 0), 0); /* 64 */
  /* Behind what it did for a batch it looks on, and while that task's thread is awake, since its next question comes soon then. */
  does(&a);
  IS(pion_aio_test_pool(a.io, LOOKING), 1);
  IS(looks_behind(a.io, 1, asks_asleep, 0), 0);
  IS(looks_behind(a.io, 1, asks_awake, 0), 1);
  IS(looks_behind(a.io, 1, asks_asleep, 0), 0);
  for (int i = 0; i < 4; i++) IS(looks_behind_one_that_lay(&a), 0); /* 56, and with the receives 49, 42, 35 */
  IS(looks_behind_one_that_lay(&a), 1); /* 28 */
  IS(looks_behind(a.io, 3, asks_asleep, 0), 1);
  IS(looks_behind(a.io, 1, asks_asleep, 0), 0);
  for (int i = 0; i < 6; i++) IS(looks_behind_one_that_lay(&a), 1); /* 25, 18, 11, 4, 0, 0 */
  IS(looks_behind(a.io, 31, asks_asleep, 0), 1);
  IS(looks_behind(a.io, 1, asks_asleep, 0), 0);
  pion_aio_test_pool_look(0, 0);
  int64_t looked = pion_aio_test_pool(a.io, LOOKED);
  looks_behind(a.io, 100, asks_asleep, 0);
  IS(pion_aio_test_pool(a.io, LOOKED) == looked, SLEEPS);
  closes(&a);
  no_stacks(); /* or on Windows the next section would count the handle of the thread that watches the tasks of these `Io` */
}
#endif

/* So many of those that take something stand still with it, as if a server did not answer, until they are told to go on. */
static _Atomic int32_t g_to_stand, g_stand, g_go_on;
static _Atomic int32_t g_looks_late, g_come_when_told; /* the one that looks who is held up does not begin before it is told to; nor do the others */
static _Atomic int64_t g_come_late;  /* the threads of this pool come late: whoever looks has done so a few times by then */
static void stands(int32_t at) {
  int64_t io = atomic_load(&g_come_late);
  while (at == 46 && atomic_load(&g_looks_late)) nap(1);
  while (at == 45 && atomic_load(&g_come_when_told)) nap(1);
  if (at == 45 && io) {
    int64_t seen = pion_aio_test_pool(io, SEEN);
    UNTIL(pion_aio_test_pool(io, SEEN) >= seen + 3 || pion_aio_test_pool(io, MINDS) != 2);
  }
  if (at != 44 || atomic_fetch_sub(&g_to_stand, 1) <= 0) return;
  atomic_fetch_add(&g_stand, 1);
  for (int ms = 1; !atomic_load(&g_go_on); ms += ms < 32 ? ms : 0) nap(ms); /* less and less often: `forks` waits until all the others sleep */
  atomic_fetch_sub(&g_stand, 1);
}
static void to_stand(int n) { atomic_store(&g_go_on, 0); atomic_store(&g_to_stand, n); }
enum { IN_POOL = 32, AND_MORE = IN_POOL + 9 }; /* so many threads a pool has for what does not stand still. And so many do, if it is to have more */
#define FOR_LONG 3600000000000 /* an hour */
typedef struct { int64_t io, b, f; int n; } held_by;
static held_by held_with(int32_t mode) {
  held_by a = {.io = pion_aio_open(mode, 1000)};
  a.b = pion_aio_batch_open(a.io, 4 * IN_POOL, 16);
  a.f = pion_aio_open_file(a.io, g_path, (int32_t)strlen(g_path), 0, 1);
  CHECK(a.io > 0 && a.b > 0 && a.f > 0);
  pion_aio_test_gap(stands);
  return a;
}
static int64_t bring(held_by *a, int n) { /* so many that go to the pool, whatever the system: what lies behind the end of a file is in no memory. The last one of them */
  int64_t r = 0;
  for (a->n += n; n-- > 0;) {
#ifdef _WIN32
    r = pion_aio_batch_submit(a->b, PION_AIO_SYNC, a->f, -1, 0, 0, 0, 0);
#else
    r = pion_aio_batch_submit(a->b, PION_AIO_READ, a->f, buf_of(a->b), 0, 1, INT64_C(1) << 40, 0);
#endif
    CHECK(r > 0);
  }
  return r;
}
static void is_done(held_by *a, int n) {
  for (a->n -= n; n-- > 0;) {
    pion_aio_done d = one(a->b);
    CHECK(d.res >= 0);
    if (d.buf >= 0) pion_aio_batch_free(a->b, d.buf);
  }
}
/* All that stood still go on and are through. Then as many threads are left as there ever are, and none of them is thought to be held up. */
static void go_on(held_by *a) {
  atomic_store(&g_go_on, 1);
  is_done(a, a->n);
  UNTIL(pion_aio_test_pool(a->io, THREADS) == IN_POOL && pion_aio_test_pool(a->io, IDLE) == IN_POOL);
  IS(pion_aio_test_pool(a->io, HELD_UP), 0);
}
static void held_close(const held_by *a) { /* the one that looks ends with the `Io`, in the middle of its wait as well */
  pion_aio_batch_close(a->b);
  IS(pion_aio_shutdown(a->io), 0);
  UNTIL(!pion_aio_test_pool(a->io, MINDERS));
  pion_aio_test_gap(NULL);
  pion_aio_test_pool_held(0, 0);
}
/* All of them stand still. The one that looks does so once, and then not for a long time. Two looks later at once as many begin as things lie there. */
static void all_held_up(held_by *a) {
  pion_aio_test_pool_held(FOR_LONG, 0);
  int64_t seen = pion_aio_test_pool(a->io, SEEN);
  to_stand(AND_MORE);
  bring(a, AND_MORE + 1);
  UNTIL(atomic_load(&g_stand) == IN_POOL && pion_aio_test_pool(a->io, SEEN) == seen + 1);
  for (int looks = 0; looks < 2; looks++) pion_aio_test_pool(a->io, LOOKS_NOW);
  IS(pion_aio_test_pool(a->io, HELD_UP), IN_POOL);
  IS(pion_aio_test_pool(a->io, THREADS), AND_MORE + 1);
  is_done(a, 1);
}
static void test_pool_held_up(int32_t mode) {
  enum { MOST = IN_POOL + 16, TICK = 1000000 };
  held_by a = held_with(mode);
  pion_aio_test_pool_held(TICK, 0);
  /* The first one stands still, and there is no thread for the second. Then somebody looks, and that is tried again. */
  to_stand(1);
  bring(&a, 1);
  UNTIL(atomic_load(&g_stand) == 1);
  pion_aio_test_no_thread();
  bring(&a, 1);
  is_done(&a, 1);
  IS(atomic_load(&g_stand), 1);
  atomic_store(&g_go_on, 1);
  is_done(&a, 1);
  for (int round = 0; round < 4; round++) {
    /* More stand still than there are threads for all. Yet what comes behind them gets done, by one that began for it. */
    to_stand(AND_MORE);
    if (round == 1) pion_aio_test_no_thread();
    if (round == 2) atomic_store(&g_come_late, a.io);
    bring(&a, AND_MORE + 1);
    is_done(&a, 1);
    UNTIL(atomic_load(&g_stand) == AND_MORE);
    IS(pion_aio_test_pool(a.io, THREADS), AND_MORE + 1);
    /* And that one does all that comes from now on. */
    for (int i = 0; i < 20; i++) { bring(&a, 1); is_done(&a, 1); }
    IS(pion_aio_test_pool(a.io, THREADS), AND_MORE + 1);
    go_on(&a);
    atomic_store(&g_come_late, 0);
    UNTIL(pion_aio_test_pool(a.io, MINDS) == 1); /* nobody looks while nothing lies there */
  }
  /* There is an end to it. */
  pion_aio_test_pool_held(TICK, MOST);
  to_stand(4 * IN_POOL);
  bring(&a, 3 * IN_POOL);
  UNTIL(atomic_load(&g_stand) == MOST);
  int64_t seen = pion_aio_test_pool(a.io, SEEN);
  UNTIL(pion_aio_test_pool(a.io, SEEN) >= seen + 5);
  IS(pion_aio_test_pool(a.io, THREADS), MOST);
  atomic_store(&g_to_stand, 0);
  go_on(&a);
  UNTIL(pion_aio_test_pool(a.io, MINDS) == 1);
  /* It is called, and what it was called for is taken before it comes. It looks all the same, and stays for a round. */
  seen = pion_aio_test_pool(a.io, SEEN);
  pion_aio_test_pool(a.io, CALLED_LATE);
  UNTIL(pion_aio_test_pool(a.io, MINDS) == 1);
  IS(pion_aio_test_pool(a.io, SEEN), seen + 1);
  /* Half of the threads have only just begun with something, and the others have nothing to do. Who looks now finds nobody held up, however often one looked
   * before. By the next look those that are still at it are. */
  to_stand(IN_POOL / 2);
  bring(&a, IN_POOL / 2);
  UNTIL(atomic_load(&g_stand) == IN_POOL / 2);
  for (int looks = 0; looks < 2; looks++) {
    pion_aio_test_pool(a.io, LOOKS_NOW);
    IS(pion_aio_test_pool(a.io, HELD_UP), looks * IN_POOL / 2);
    IS(pion_aio_test_pool(a.io, THREADS), IN_POOL);
  }
  go_on(&a);
  all_held_up(&a);
  go_on(&a);
  held_close(&a);

  /* There is no thread to look, either: whoever brings the next thing tries again. */
  a = held_with(mode);
  pion_aio_test_pool_held(FOR_LONG, 0);
  to_stand(IN_POOL);
  bring(&a, IN_POOL);
  UNTIL(atomic_load(&g_stand) == IN_POOL);
  pion_aio_test_no_thread();
  bring(&a, 1);
  IS(pion_aio_test_pool(a.io, MINDS), 0);
  atomic_store(&g_looks_late, 1);
  bring(&a, 1);
  IS(pion_aio_test_pool(a.io, MINDS), 2);
  go_on(&a);
  /* When it comes nothing lies there any more. It stays for a round all the same, or it would be called for each thing that comes as the last one goes. */
  atomic_store(&g_looks_late, 0);
  UNTIL(pion_aio_test_pool(a.io, SEEN) == 1);
  IS(pion_aio_test_pool(a.io, MINDS), 2);
  held_close(&a);
}
/* The one that looks ends with the `Io` and not with its next look, which here is an hour away. So it does where that closes before this one has begun, or while something still lies there: a thread takes that by and
 * by, or somebody cancels it. */
enum { NOT_BEGUN_YET, TAKEN_LATER, CANCELED_LATER, WAYS_TO_CLOSE };
static void test_pool_closes(int32_t mode) {
  for (int way = 0; way < WAYS_TO_CLOSE; way++) {
    held_by a = held_with(mode);
    pion_aio_test_pool_held(FOR_LONG, way == CANCELED_LATER ? IN_POOL : 0); /* there none begins in the place of those that stand still, so nobody takes it */
    atomic_store(&g_looks_late, way == NOT_BEGUN_YET);
    to_stand(IN_POOL);
    bring(&a, IN_POOL);
    UNTIL(atomic_load(&g_stand) == IN_POOL);
    int64_t lies = bring(&a, 1);
    if (way == NOT_BEGUN_YET) { atomic_store(&g_go_on, 1); is_done(&a, a.n); }
    else UNTIL(pion_aio_test_pool(a.io, SEEN) == 1);
    IS(pion_aio_shutdown(a.io), 0); /* who waits for its next look is called by that, and looks once more */
    atomic_store(&g_looks_late, 0);
    if (way == CANCELED_LATER) { nap(10); pion_aio_batch_cancel(a.b, lies); } /* by then it waits again */
    UNTIL(!pion_aio_test_pool(a.io, MINDERS));
    IS(pion_aio_test_pool(a.b, LIES), 0); /* it did not leave before */
    atomic_store(&g_go_on, 1);
    pion_aio_batch_close(a.b);
    pion_aio_test_gap(NULL);
    pion_aio_test_pool_held(0, 0);
  }
}
/* And so it does where it sleeps, since all had a thread, and what lies there as the `Io` closes has one too, which is not there yet. */
static void test_pool_closes_asleep(int32_t mode) {
  held_by a = held_with(mode);
  pion_aio_test_pool_held(1000000, 0);
  to_stand(1);
  bring(&a, 1);
  UNTIL(atomic_load(&g_stand) == 1);
  pion_aio_test_no_thread(); /* for the next thing, so somebody has to look for one */
  bring(&a, 1);
  is_done(&a, 1);
  UNTIL(pion_aio_test_pool(a.io, MINDS) == 1 && pion_aio_test_pool(a.io, IDLE) == 1);
  pion_aio_test_pool_held(FOR_LONG, 0);
  to_stand(1);
  bring(&a, 1);
  UNTIL(atomic_load(&g_stand) == 2);
  atomic_store(&g_come_when_told, 1);
  bring(&a, 1);
  IS(pion_aio_test_pool(a.io, THREADS), 3);
  IS(pion_aio_test_pool(a.io, MINDS), 1);
  int64_t seen = pion_aio_test_pool(a.io, SEEN);
  IS(pion_aio_shutdown(a.io), 0);
  UNTIL(pion_aio_test_pool(a.b, SEEN) == seen + 1);
  atomic_store(&g_come_when_told, 0);
  UNTIL(!pion_aio_test_pool(a.io, MINDERS));
  atomic_store(&g_go_on, 1);
  pion_aio_batch_close(a.b);
  pion_aio_test_gap(NULL);
  pion_aio_test_pool_held(0, 0);
}
#if !defined(_WIN32) && defined(FIBERS)
/* In the child of a `fork` none of these threads is there, nor the one that looks. There all of it begins anew, with the same `Io`. */
static held_by g_held_there;
static void held_up_in_child(void) {
  held_by a = {.io = g_held_there.io, .b = pion_aio_batch_open(g_held_there.io, 4 * IN_POOL, 16), .f = g_held_there.f};
  CHECK(a.b > 0);
  for (int what = THREADS; what <= SEEN; what++)
    if (what != LATE_BY) IS(pion_aio_test_pool(a.io, what), 0);
  atomic_store(&g_stand, 0);
  all_held_up(&a);
  go_on(&a);
  pion_aio_batch_close(a.b);
}
static void test_pool_held_up_at_a_fork(int32_t mode) {
  held_by a = held_with(mode);
  all_held_up(&a);
  UNTIL(atomic_load(&g_stand) == AND_MORE);
  g_held_there = a;
  child_does(forks(), held_up_in_child);
  go_on(&a);
  held_close(&a);
}
#endif
#ifdef FIBERS
/* The same with tasks that ask for a name each. */
static _Atomic int32_t g_named;
static void names_one(fjob *j) { /* which is not there */
  const char *none = (const char *)(uintptr_t)j->a;
  IS(pion_aio_path(j->io, PION_AIO_DELETE_FILE, none, (int32_t)strlen(none), NULL, 0, 0, NULL), -ENOENT);
  atomic_fetch_add(&g_named, 1);
}
static void sees_one_named(fjob *j) { /* one is through while all others stand still */
  while (!atomic_load(&g_named) || atomic_load(&g_stand) != j->limit) IS(pion_aio_sleep(j->io, 1), 0);
  IS(atomic_load(&g_named), 1);
  atomic_store(&g_go_on, 1);
}
static void test_pool_held_up_by_tasks(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 1000);
  static fjob j[AND_MORE + 2];
  char none[sizeof g_path + 8];
  snprintf(none, sizeof none, "%s.none", g_path);
  pion_aio_test_gap(stands);
  pion_aio_test_pool_held(1000000, 0);
  for (int round = 0; round < 3; round++) {
    to_stand(AND_MORE);
    atomic_store(&g_named, 0);
    for (int i = 0; i < AND_MORE + 2; i++) j[i] = (fjob){.f = i <= AND_MORE ? names_one : sees_one_named, .io = io, .a = (int64_t)(uintptr_t)none, .limit = AND_MORE};
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < AND_MORE + 2; i++) fgo(&j[i]);
    pion_aio_group_exit();
    IS(atomic_load(&g_named), AND_MORE + 1);
    UNTIL(pion_aio_test_pool(io, THREADS) == IN_POOL && pion_aio_test_pool(io, IDLE) == IN_POOL);
    IS(pion_aio_test_pool(io, HELD_UP), 0);
  }
  pion_aio_test_gap(NULL);
  pion_aio_test_pool_held(0, 0);
  IS(pion_aio_shutdown(io), 0);
  UNTIL(!pion_aio_test_pool(io, MINDERS));
  no_stacks();
}
#endif
static void test_pool(void) {
  RUN(test_pool_passed_on());
  RUN(test_pool_calls_another());
#ifdef __linux__
  RUN(test_pool_held_up(PION_AIO_EPOLL));
  RUN(test_pool_closes(PION_AIO_EPOLL));
  RUN(test_pool_closes_asleep(PION_AIO_EPOLL));
#ifdef FIBERS
  if (!TSAN) RUN(test_pool_held_up_at_a_fork(PION_AIO_EPOLL)); /* it allows the child no threads */
#endif
#elif defined(__APPLE__)
  RUN(test_pool_held_up(PION_AIO_KQUEUE));
  RUN(test_pool_closes(PION_AIO_KQUEUE));
  RUN(test_pool_closes_asleep(PION_AIO_KQUEUE));
#ifdef FIBERS
  if (!TSAN) RUN(test_pool_held_up_at_a_fork(PION_AIO_KQUEUE));
#endif
#elif defined(_WIN32)
  RUN(test_pool_held_up(PION_AIO_IOCP));
  RUN(test_pool_closes(PION_AIO_IOCP));
  RUN(test_pool_closes_asleep(PION_AIO_IOCP));
#endif
#ifdef FIBERS
  RUN(test_pool_held_up_by_tasks());
  RUN(test_pool_looks_on());
  RUN(test_pool_sleeps_in_turn());
#endif
}
