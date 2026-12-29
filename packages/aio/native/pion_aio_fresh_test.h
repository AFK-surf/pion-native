/* What becomes of a task that has not begun, with several cores: who takes it and when, and what those do meanwhile who wait for
 * one, or have nothing to do. "Where a task begins" in `pion_aio_cores.h`. A part of `pion_aio_fiber_test.h`. Each of these is
 * red without the line that it is for, most of them since it never ends. None measures a time: a thread sleeps, or stays awake,
 * for far longer than a test may take, so what is done in time was done for the right reason. And how fast this machine is decides
 * about nothing: it is said how long tasks last (`pion_aio_test_lasts`). */
void pion_aio_test_lasts(int64_t ns), pion_aio_test_awake(int64_t ns), pion_aio_test_lies(int64_t ns);
int64_t pion_aio_test_lingered(void), pion_aio_test_bets(void), pion_aio_test_seat_looks(void);
int32_t pion_aio_test_far_asks(void);
void pion_aio_test_few(int32_t n);
enum { LASTS_LITTLE = 100, LASTS_WHILE = 10000, LASTS_LONG = 50000 }; /* ns: over at once; about what a call costs; far more */
#define A_WHILE 10000 /* ns, for tests where one stays awake: by itself nobody does on Apple's systems */
#define NEVER 100000000000 /* ns */
enum { FEW_LIE = 32 }; /* so many new ones in the whole Io go one by one, and wait for nobody: tests with fewer say that these are many */
static void as_usual(void) {
  pion_aio_test_few(-1);
  pion_aio_test_lasts(0);
  pion_aio_test_awake(0);
  pion_aio_test_lies(0);
  pion_aio_test_get_on(0);
  pion_aio_test_beside(0);
  pion_aio_test_post_gap(0);
}
/* From here on all threads of this Io are there: one is hired only once there is something for it. */
static void all_there(int64_t io, int32_t cores) {
  _Atomic int n = 0;
  fjob j[4];
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < cores; i++) { j[i] = (fjob){.f = meets, .io = io, .a = (int64_t)(uintptr_t)&n, .limit = cores}; fgo(&j[i]); }
  pion_aio_group_exit();
}
/* An Io of its own. None of its threads stayed awake in vain yet. */
static int64_t fresh_io(int32_t cores) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 100, cores);
  all_there(io, cores);
  return io;
}
static void two_more(int64_t io, fjob *j, _Atomic int *over) {
  for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = in_any_order, .io = io, .a = (int64_t)(uintptr_t)over}; fgo(&j[i]); }
}

/* A thread with nothing else to do brings along one, and the next ones stay where another one that is at something gets at them when
 * it is through: or one with a few longer ones to do had them all to itself, one more with each switch. But one that has more to do
 * brings one more with each switch (`AMONG`): they would lie there for a turn of all others, and with all threads busy each was
 * taken by one that had run dry for a moment, which had to be woken for it. That took a server 4% of its answers. Those that are
 * over at once all come along, and all of them where the others sleep. */
enum { COMES = 24, OLD_ONES = 8, LITTLE = 0, ALONE, BESIDE, AMONG };
typedef struct { _Atomic int begun, at_it; int most; } brought;
static void is_at_it(fjob *j) {
  brought *w = (brought *)(uintptr_t)j->a;
  atomic_store(&w->at_it, 1);
  UNTIL(!atomic_load(&w->at_it));
}
static void is_brought(fjob *j) { atomic_fetch_add(&((brought *)(uintptr_t)j->a)->begun, 1); }
static void lets_begin(fjob *j) {
  brought *w = (brought *)(uintptr_t)j->a;
  while (HERE(FRESH)) {
    int own = COMES - atomic_load(&w->begun) - HERE(FRESH);
    if (own > w->most) w->most = own;
    gives_way(j->in);
  }
  atomic_store(&w->at_it, 0);
}
static void test_fresh_stays(int64_t io) {
  chan *none = CHAN(1);
  all_there(io, g_cores);
  pion_aio_test_few(0);
  for (int how = LITTLE; how <= AMONG; how++) {
    int old = how == AMONG ? OLD_ONES : 1;
    brought w = {0};
    fjob j[OLD_ONES + COMES], other = {.f = is_at_it, .io = io, .a = (int64_t)(uintptr_t)&w};
    pion_aio_test_lasts(how == LITTLE ? LASTS_LITTLE : LASTS_WHILE);
    IS(pion_aio_group_enter(io), 0);
    if (how != ALONE) {
      fgo(&other);
      UNTIL(atomic_load(&w.at_it)); /* at another thread, since this one computes */
    }
    UNTIL(HERE(IDLE) == g_cores - 1 - (how != ALONE));
    pion_aio_test_get_on(1); /* nobody takes any from here on, nor gets one */
    for (int i = 0; i < old + COMES; i++) { j[i] = (fjob){.f = i < old ? lets_begin : is_brought, .io = io, .a = (int64_t)(uintptr_t)&w, .in = none}; fgo(&j[i]); }
    pion_aio_group_exit();
    pion_aio_test_get_on(0);
    CHECK(how == BESIDE ? w.most <= 1 : w.most > (how == AMONG ? OLD_ONES : OLD_ONES / 2));
  }
  as_usual();
  pion_rc_dec(none);
}

/* To tell another thread takes some us, as long as many a task lasts. So whoever gives one of many away sends more along with it, as
 * many as are the part of one thread, and at most 32. They count there from then on, or that one would be given the next ones as
 * well. But while no more than 32 have not begun each goes by itself. */
int32_t pion_aio_test_sends(void), pion_aio_test_share(void), pion_aio_test_still_counted(void), pion_aio_test_moves(void), pion_aio_test_lie(void);
enum { MANY_LIE = 60, MOST_SENT = 32 }; /* with a few more whoever starts them lets them go first */
static void begins_there(fjob *j) { /* one of `limit`, each of which waits until all have begun */
  brought *w = (brought *)(uintptr_t)j->a;
  here(j);
  atomic_fetch_add(&w->begun, 1);
  while (atomic_load(&w->begun) < j->limit) IS(pion_aio_sleep(j->io, 1), 0);
}
/* Whether those that lay at one thread went to all others as they should. A thread that does not get its turn gives none, and others
 * take what lies there: so on a busy machine they do not each time. The last 32 go one by one. Of the others most went along. */
static int are_shared(const fjob *j, int n, int cores, int32_t given, int32_t gives, int round) {
  int most, threads = on_threads(j, n, &most), part = n / cores < MOST_SENT ? n / cores : MOST_SENT;
  int32_t share = pion_aio_test_share();
  if (getenv("SHOW")) fprintf(stderr, "%d of %d tasks went to others, %d times one and at most %d more; %d threads had one, the busiest %d\n", given, n, gives, share, threads, most);
  SAY_WHY(round == 100, "%d of %d went to others, %d times one and at most %d more; %d threads had one, the busiest %d\n", given, n, gives, share, threads, most);
  CHECK(share <= part);
  return threads == cores && most <= n / cores + n / 10 && given - gives >= (n - FEW_LIE) / 2 && share >= part - 2;
}
static void shares(int64_t io, int cores, int32_t beside, int lie) { /* `beside`: so many other tasks are there */
  for (int round = 0, good = 0; good < 5; round++) {
    brought w = {0};
    fjob j[MANY_LIE];
    pion_aio_test_lasts(LASTS_LITTLE);
    IS(pion_aio_group_enter(io), 0);
    pion_aio_test_get_on(1); /* all of them lie here before the first one is given away */
    uint32_t moves = (uint32_t)pion_aio_test_moves();
    for (int i = 0; i < lie; i++) { j[i] = (fjob){.f = begins_there, .io = io, .a = (int64_t)(uintptr_t)&w, .limit = lie}; fgo(&j[i]); }
    int32_t given = pion_aio_test_given(), gives = pion_aio_test_sends();
    pion_aio_test_share();
    pion_aio_test_get_on(2);
    pion_aio_group_exit();
    given = pion_aio_test_given() - given;
    CHECK((uint32_t)pion_aio_test_moves() - moves >= (uint32_t)(lie + given)); /* each one that went along, too, or this thread would seem not to get on */
    if (lie == FEW_LIE) IS(pion_aio_test_share(), 0);
    good += lie == FEW_LIE ? given > 0 : are_shared(j, lie, cores, given, pion_aio_test_sends() - gives, round);
    UNTIL(pion_aio_test_still_counted() == beside);
  }
  as_usual();
}
static void test_fresh_sent(int64_t io) {
  all_there(io, g_cores);
  IS(pion_aio_group_enter(io), 0);
  shares(io, g_cores, 0, MANY_LIE);
  shares(io, g_cores, 0, FEW_LIE);
  pion_aio_group_exit();
}
/* What was sent along begins there or wherever there is nothing to do: at a third thread, or at the one from which it came. Here the
 * first one that others get computes until all have begun but those that were given themselves, which stand in line behind it. */
static void begins_anywhere(fjob *j) {
  brought *w = (brought *)(uintptr_t)j->a;
  IS(pion_aio_sleep(j->io, 1), 0); /* those that never wait are not given to others */
  if (atomic_fetch_add(&w->begun, 1) + 1 >= MANY_LIE - (pion_aio_test_sends() - w->most)) atomic_store(&w->at_it, 0);
}
static void test_fresh_sent_back(int64_t io) {
  all_there(io, g_cores);
  IS(pion_aio_group_enter(io), 0);
  for (int round = 0; round < 5; round++) {
    brought w = {0};
    fjob j[MANY_LIE], other = {.f = is_at_it, .io = io, .a = (int64_t)(uintptr_t)&w};
    IS(pion_aio_group_enter(io), 0);
    fgo(&other);
    UNTIL(atomic_load(&w.at_it)); /* at another thread, since this one computes */
    pion_aio_test_get_on(1);
    w.most = pion_aio_test_sends();
    for (int i = 0; i < MANY_LIE; i++) { j[i] = (fjob){.f = begins_anywhere, .io = io, .a = (int64_t)(uintptr_t)&w}; fgo(&j[i]); }
    pion_aio_test_get_on(0);
    pion_aio_group_exit();
    UNTIL(!pion_aio_test_still_counted());
  }
  pion_aio_group_exit();
}
/* What was sent along is not sent once more, though it may lie behind others that were started there: it counts at the thread where it
 * lies, and there it would do so for ever. Here that one computes until all the others have nothing to do any more. */
enum { OWN_ONES = 2 };
static void sleeps_once(fjob *j) { /* those that never wait are not given to others */
  brought *w = (brought *)(uintptr_t)j->a;
  atomic_fetch_add(&w->begun, 1);
  IS(pion_aio_sleep(j->io, 1), 0);
  atomic_fetch_sub(&w->begun, 1);
}
static void has_own_ones(fjob *j) {
  brought *w = (brought *)(uintptr_t)j->a;
  fjob k[OWN_ONES];
  atomic_store(&w->at_it, 1);
  UNTIL(atomic_load(&w->at_it) == 2);
  IS(pion_aio_group_enter(j->io), 0);
  for (int i = 0; i < OWN_ONES; i++) { k[i] = (fjob){.f = sleeps_once, .io = j->io, .a = j->a}; fgo(&k[i]); }
  atomic_store(&w->at_it, 3);
  UNTIL(atomic_load(&w->at_it) == 4 && HERE(FRESH) < MANY_LIE / 2 && !atomic_load(&w->begun));
  w->most = HERE(FRESH) - OWN_ONES;
  int32_t gives = pion_aio_test_sends();
  pion_aio_group_exit();
  if (pion_aio_test_sends() == gives) w->most = 0;
}
static void test_fresh_sent_once(int64_t io) {
  all_there(io, g_cores);
  pion_aio_test_few(0);
  IS(pion_aio_group_enter(io), 0);
  for (int round = 0, good = 0; good < 5; round++) {
    brought w = {0};
    fjob j[MANY_LIE], other = {.f = has_own_ones, .io = io, .a = (int64_t)(uintptr_t)&w};
    pion_aio_test_lasts(LASTS_LITTLE);
    IS(pion_aio_group_enter(io), 0);
    fgo(&other);
    UNTIL(atomic_load(&w.at_it) == 1); /* at another thread, since this one computes */
    pion_aio_test_get_on(1);
    atomic_store(&w.at_it, 2);
    UNTIL(atomic_load(&w.at_it) == 3);
    for (int i = 0; i < MANY_LIE; i++) { j[i] = (fjob){.f = sleeps_once, .io = io, .a = (int64_t)(uintptr_t)&w}; fgo(&j[i]); }
    pion_aio_test_get_on(2);
    atomic_store(&w.at_it, 4);
    pion_aio_group_exit();
    pion_aio_test_get_on(0);
    if (getenv("SHOW")) fprintf(stderr, "%d lay behind those that were started there\n", w.most);
    SAY_WHY(round == 100, "%d lay behind those that were started there\n", w.most);
    good += w.most >= 2 * g_cores - 1; /* so the first one that was started there would take the second one along, and one of these */
    UNTIL(!pion_aio_test_still_counted());
  }
  as_usual();
  pion_aio_group_exit();
}
/* Whoever takes one that was sent along to another thread has it as if it had been given that one itself: it is not one of those that
 * others took from there (`taken`), or whoever waits there for something stays awake for it each time, for as long as that task
 * lives. Here one computes and what was sent to it is taken by those who have nothing to do. All of them stay until it has looked. */
static void stays_until_seen(fjob *j) {
  brought *w = (brought *)(uintptr_t)j->a;
  while (atomic_load(&w->at_it)) IS(pion_aio_sleep(j->io, 1), 0);
}
static void sees_none_taken(fjob *j) {
  brought *w = (brought *)(uintptr_t)j->a;
  atomic_store(&w->at_it, 1);
  UNTIL(atomic_load(&w->at_it) == 2 && (pion_aio_test_lie() || !HERE(FRESH)));
  w->most = pion_aio_test_lie();
  pion_aio_test_lasts(LASTS_WHILE);
  pion_aio_test_get_on(0);
  UNTIL(!HERE(FRESH));
  IS(HERE(TAKEN), 0);
  atomic_store(&w->at_it, 0);
}
static void test_fresh_sent_taken(int64_t io) {
  all_there(io, g_cores);
  IS(pion_aio_group_enter(io), 0);
  for (int round = 0, good = 0; good < 5; round++) {
    brought w = {0};
    fjob j[MANY_LIE], other = {.f = sees_none_taken, .io = io, .a = (int64_t)(uintptr_t)&w};
    pion_aio_test_lasts(LASTS_LITTLE);
    IS(pion_aio_group_enter(io), 0);
    fgo(&other);
    UNTIL(atomic_load(&w.at_it)); /* at another thread, since this one computes */
    pion_aio_test_get_on(1);
    for (int i = 0; i < MANY_LIE; i++) { j[i] = (fjob){.f = stays_until_seen, .io = io, .a = (int64_t)(uintptr_t)&w}; fgo(&j[i]); }
    pion_aio_test_get_on(2);
    atomic_store(&w.at_it, 2);
    pion_aio_group_exit();
    if (getenv("SHOW")) fprintf(stderr, "%d lay at the thread that computes\n", w.most);
    SAY_WHY(round == 100, "%d lay at the thread that computes\n", w.most);
    good += w.most > 0;
    UNTIL(!pion_aio_test_still_counted());
  }
  as_usual();
  pion_aio_group_exit();
}
/* How long those last that a thread takes is what it needs until it has nothing more to do. If it was sent more meanwhile that says
 * nothing about one, and thirty that are over at once would pass for one that lasts. */
static void is_sent_more(fjob *j) {
  brought *w = (brought *)(uintptr_t)j->a;
  atomic_store(&w->at_it, 1);
  UNTIL(pion_aio_test_lie());
  pion_aio_test_get_on(1); /* so they begin here */
  computes_for(100);
}
static void test_fresh_lasts_alone(void) {
  int64_t io = fresh_io(2);
  _Atomic int over = 0;
  IS(pion_aio_group_enter(io), 0);
  for (int round = 0; round < 5; round++) {
    brought w = {0};
    fjob j[MANY_LIE], other = {.f = is_sent_more, .io = io, .a = (int64_t)(uintptr_t)&w};
    for (int i = 0, was = atomic_load(&over); i < 5; i++) {
      j[i] = (fjob){.f = in_any_order, .io = io, .a = (int64_t)(uintptr_t)&over};
      fgo(&j[i]);
      UNTIL(atomic_load(&over) == was + i + 1); /* at the other thread, since this one computes */
    }
    IS(pion_aio_group_enter(io), 0);
    fgo(&other);
    UNTIL(atomic_load(&w.at_it));
    int32_t lasts = HERE(LASTS);
    pion_aio_test_lasts(LASTS_LITTLE);
    pion_aio_test_get_on(1);
    for (int i = 0; i < MANY_LIE; i++) { j[i] = (fjob){.f = sleeps_once, .io = io, .a = (int64_t)(uintptr_t)&w}; fgo(&j[i]); }
    pion_aio_test_get_on(2);
    pion_aio_group_exit();
    if (getenv("SHOW")) fprintf(stderr, "one lasts %d ns, and then %d\n", lasts, HERE(LASTS));
    IS(HERE(LASTS), lasts);
    as_usual();
  }
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
}
/* A guest gets one at a time: what lies behind that one may be another guest's, and once it has left nobody would come for that. */
enum { OF_ONE = 10, OF_OTHER = 30 };
static void starts_some(fjob *j) {
  brought *w = (brought *)(uintptr_t)j->a;
  fjob k[OF_OTHER];
  int n = atomic_fetch_add(&w->begun, 1) ? OF_OTHER : OF_ONE;
  while (atomic_load(&w->begun) < 3) IS(pion_aio_sleep(j->io, 1), 0);
  IS(pion_aio_group_enter(j->io), 0);
  for (int i = 0; i < n; i++) { k[i] = (fjob){.f = waits_here, .io = j->io}; fgo(&k[i]); }
  if (atomic_fetch_add(&w->at_it, 1)) pion_aio_test_get_on(2); /* all of them lie here */
  pion_aio_group_exit();
}
static void *has_one_start_some(void *p) { /* a guest */
  fjob *of = p, j = *of;
  brought *w = (brought *)(uintptr_t)j.a;
  int before = atomic_load(&w->begun);
  IS(pion_aio_group_enter(j.io), 0);
  fgo(&j);
  UNTIL(atomic_load(&w->begun) > before); /* at the thread that was hired, since this one computes */
  if (before) {
    pion_aio_test_get_on(1);
    atomic_fetch_add(&w->begun, 1);
  }
  UNTIL(atomic_load(&w->at_it) == 2);
  pion_aio_group_exit();
  return NULL;
}
static void test_fresh_two_guests(void) {
  int64_t io = fresh_io(2);
  for (int round = 0, good = 0; good < 5; round++) {
    brought w = {0};
    fjob j = {.f = starts_some, .io = io, .a = (int64_t)(uintptr_t)&w};
    int32_t given = pion_aio_test_given();
    pthread_t t;
    pion_aio_test_lasts(LASTS_LITTLE);
    CHECK(!pthread_create(&t, NULL, has_one_start_some, &j));
    UNTIL(atomic_load(&w.begun));
    has_one_start_some(&j);
    CHECK(!pthread_join(t, NULL));
    pion_aio_test_get_on(0);
    given = pion_aio_test_given() - given;
    if (getenv("SHOW")) fprintf(stderr, "%d of %d went to two guests\n", given, OF_ONE + OF_OTHER);
    SAY_WHY(round == 100, "%d of %d went to two guests\n", given, OF_ONE + OF_OTHER);
    good += given > OF_ONE;
  }
  as_usual();
  IS(pion_aio_shutdown(io), 0);
}
/* Those that began go before new ones where they wait: with a new one for each turn an old one that can go on stood behind hundreds
 * of them, and each had a stack of its own by then. But not before all new ones: old ones that never rest keep none of them from
 * its turn for long. And not where turns take long, nor where the last one here would wait for half a `ROUND` like that. By the
 * clock of the test it has to for 180 turns: 108 ms with 0.6 for each, and with 1 us more than half of a `ROUND` of 204, but less
 * than a whole one. Nor while few have not begun, here or elsewhere. */
static void has_two_turns(fjob *j) {
  brought *w = (brought *)(uintptr_t)j->a;
  int now = atomic_fetch_add(&w->begun, 1) + 1;
  if (now > w->most) w->most = now;
  gives_way(j->in);
  atomic_fetch_sub(&w->begun, 1);
  atomic_fetch_add(&w->at_it, 1);
}
static void never_rests(fjob *j) {
  brought *w = (brought *)(uintptr_t)j->a;
  for (; atomic_load(&w->at_it) < MANY_LIE - OLD_ONES; j->limit++) gives_way(j->in);
}
enum { BY_THEMSELVES, BESIDE_OLD, TAKE_LONG, TOO_MANY, ONLY_FEW };
static void test_fresh_old_first(int64_t io) {
  chan *none = CHAN(1);
  all_there(io, g_cores);
  for (int how = BY_THEMSELVES; how <= ONLY_FEW; how++) {
    int old = how == BESIDE_OLD ? OLD_ONES : 0, lie = how == ONLY_FEW ? FEW_LIE : MANY_LIE;
    brought w = {0};
    fjob j[MANY_LIE];
    pion_aio_test_few(how == ONLY_FEW ? -1 : 0);
    pion_aio_test_lasts(LASTS_LITTLE);
    pion_aio_test_tick(how == TAKE_LONG ? 600000 : 1000);
    pion_aio_test_turns(0, 0, how == TOO_MANY ? 204000 : 0);
    IS(pion_aio_group_enter(io), 0);
    pion_aio_test_get_on(1); /* all of them begin here */
    for (int i = 0; i < lie; i++) { j[i] = (fjob){.f = i < old ? never_rests : has_two_turns, .io = io, .a = (int64_t)(uintptr_t)&w, .in = none}; fgo(&j[i]); }
    pion_aio_group_exit();
    pion_aio_test_tick(0);
    pion_aio_test_get_on(0);
    if (getenv("SHOW")) fprintf(stderr, "beside %d that never rest at most %d of %d at a time, in %d rounds\n", old, w.most, lie - old, old ? j[0].limit : 0);
    CHECK(how >= TAKE_LONG ? w.most > 4 : w.most <= old + 4);
    CHECK(!old || j[0].limit <= MANY_LIE);
  }
  pion_aio_test_turns(0, 0, 0);
  as_usual();
  pion_rc_dec(none);
}
/* And not while tasks that run here start others: these would start ever more than begin. With a new one for each turn their own
 * turns get rarer until the others keep up. */
enum { BRINGS = 25 };
typedef struct { chan *none, *end; int most; } stream;
static void waits_for_end_of_all(fjob *j) {
  int64_t v;
  IS(__wrap_pion_chan_recv(((stream *)(uintptr_t)j->a)->end, &v), 1);
}
static void brings_two(fjob *j) {
  stream *w = (stream *)(uintptr_t)j->a;
  fjob k[2 * BRINGS];
  IS(pion_aio_group_enter(j->io), 0);
  for (int i = 0; i < 2 * BRINGS; i++) {
    k[i] = (fjob){.f = waits_for_end_of_all, .io = j->io, .a = j->a};
    fgo(&k[i]);
    int lie = HERE(FRESH);
    if (lie > w->most) w->most = lie;
    if (i & 1) gives_way(w->none);
  }
  for (int i = 0; i < 2 * BRINGS; i++) IS(__wrap_pion_chan_send(w->end, 1), 1);
  pion_aio_group_exit();
}
static void test_fresh_stream(int64_t io) {
  stream w = {.none = CHAN(1), .end = CHAN(OLD_ONES * 2 * BRINGS)};
  fjob j[OLD_ONES];
  all_there(io, g_cores);
  pion_aio_test_few(0);
  pion_aio_test_lasts(LASTS_LITTLE);
  pion_aio_test_tick(1000);
  IS(pion_aio_group_enter(io), 0);
  pion_aio_test_get_on(1); /* all of them begin here */
  for (int i = 0; i < OLD_ONES; i++) { j[i] = (fjob){.f = brings_two, .io = io, .a = (int64_t)(uintptr_t)&w}; fgo(&j[i]); }
  pion_aio_group_exit();
  pion_aio_test_tick(0);
  as_usual();
  if (getenv("SHOW")) fprintf(stderr, "of %d that others here start at most %d lay here at a time\n", OLD_ONES * 2 * BRINGS, w.most);
  CHECK(w.most <= 4 * OLD_ONES);
  pion_rc_dec(w.none);
  pion_rc_dec(w.end);
}

/* Whoever waits for what others took from it stays awake for that where it does not last long: to sleep and to be called takes
 * both of them longer. A new thread each time, since one that did so in vain lets some pass, and once something came from
 * another thread that is a reason of its own. */
typedef struct { int64_t io; chan *c; int32_t looked; int long_one; _Atomic int begun; } awaited;
static void ends_as_seen(fjob *j) {
  awaited *w = (awaited *)(uintptr_t)j->a;
  UNTIL(HERE(ASLEEP) == g_cores - 2); /* all but the two that have a part in this */
  atomic_store(&w->begun, 1);
  UNTIL(w->long_one ? HERE(ASLEEP) == g_cores - 1 : pion_aio_test_looked() != w->looked); /* the other one sleeps by now, or looks on */
  IS(__wrap_pion_chan_send(w->c, 1), 1);
}
static void *waits_for_it(void *p) {
  awaited *w = p;
  fjob j = {.f = ends_as_seen, .io = w->io, .a = (int64_t)(uintptr_t)w};
  int64_t v;
  IS(pion_aio_group_enter(w->io), 0);
  w->looked = pion_aio_test_looked();
  fgo(&j);
  UNTIL(atomic_load(&w->begun)); /* at another thread, since this one computes */
  IS(__wrap_pion_chan_recv(w->c, &v), 1);
  IS(pion_aio_test_looked() - w->looked, !w->long_one);
  UNTIL(!HERE(TAKEN)); /* nobody has anything of this thread any more, and it would look on no longer */
  pion_aio_group_exit();
  return NULL;
}
static void test_fresh_awaited(int64_t io) {
  all_there(io, g_cores);
  pion_aio_test_beside(2);
  pion_aio_test_awake(A_WHILE);
  for (int i = 0; i < 2; i++) {
    awaited w = {.io = io, .c = CHAN(1), .long_one = i};
    pthread_t t;
    pion_aio_test_lasts(i ? LASTS_LONG : LASTS_WHILE);
    CHECK(!pthread_create(&t, NULL, waits_for_it, &w));
    CHECK(!pthread_join(t, NULL));
    pion_rc_dec(w.c);
  }
  as_usual();
}

/* But the waits of two tasks that talk to each other do not even ask for that: one of them can always go on. */
enum { SAYS = 100 };
static void talks(fjob *j) {
  brought *w = (brought *)(uintptr_t)j->a;
  int64_t v = 0;
  int32_t asked = 0;
  for (int i = 0; i < SAYS; i++) {
    if (i == 1) asked = pion_aio_test_far_asks(); /* both have begun */
    if (j->nth) IS(__wrap_pion_chan_recv(j->in, &v), 1);
    pion_aio_test_quick(1); /* else whom it wakes goes into the ring, not into the hand, and then each wait asks */
    IS(__wrap_pion_chan_send(j->out, v), 1);
    if (!j->nth) IS(__wrap_pion_chan_recv(j->in, &v), 1);
  }
  if (j->nth) return;
  w->most = pion_aio_test_far_asks() - asked;
  atomic_store(&w->at_it, 0);
}
static void test_fresh_talks(int64_t io) {
  chan *c[2] = {CHAN(1), CHAN(1)};
  brought w = {.most = 1};
  pion_aio_test_beside(2);
  pion_aio_test_lasts(LASTS_WHILE);
  for (int round = 1; w.most; round++) { /* when the thread loses its processor, what lies in its hand may be taken out */
    fjob j[2], other = {.f = is_at_it, .io = io, .a = (int64_t)(uintptr_t)&w};
    IS(pion_aio_group_enter(io), 0);
    fgo(&other);
    UNTIL(atomic_load(&w.at_it)); /* at the other thread, since this one computes */
    pion_aio_test_get_on(1);
    for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = talks, .io = io, .a = (int64_t)(uintptr_t)&w, .in = c[!i], .out = c[i], .nth = i}; fgo(&j[i]); }
    pion_aio_group_exit();
    pion_aio_test_get_on(0);
    SAY_WHY(round == 1000, "%d of %d waits asked\n", w.most, 2 * SAYS - 2);
  }
  as_usual();
  pion_rc_dec(c[0]);
  pion_rc_dec(c[1]);
}

/* Who took one that did not last long stays awake for the next ones: this thread computes and comes to none of them. A single
 * one it looks at once and leaves it to its thread, but not when that has something else to do for so long. */
static void test_fresh_lingers(void) {
  int64_t io = fresh_io(2), before = pion_aio_test_lingered();
  pion_aio_test_beside(2);
  pion_aio_test_lasts(LASTS_WHILE);
  pion_aio_test_get_on(2);
  pion_aio_test_awake(NEVER);
  while (pion_aio_test_lingered() - before < 5) {
    _Atomic int over = 0;
    fjob j[2], one = {.f = in_any_order, .io = io, .a = (int64_t)(uintptr_t)&over};
    IS(pion_aio_group_enter(io), 0);
    two_more(io, j, &over);
    UNTIL(atomic_load(&over) == 2 && HERE(LOOKS));
    pion_aio_test_lies(NEVER);
    int64_t left = pion_aio_test_got_on(0);
    fgo(&one);
    UNTIL(pion_aio_test_got_on(0) != left);
    computes_for(100);
    CHECK(pion_aio_test_got_on(0) - left <= 2); /* it is counted here before it is for the `Io`: in between that is one look more */
    IS(atomic_load(&over), 2);
    pion_aio_test_lies(0);
    UNTIL(atomic_load(&over) == 3);
    pion_aio_group_exit();
  }
  IS(pion_aio_shutdown(io), 0);
  as_usual();
}
/* It hears of one that was woken and lies there for everybody: that one could go on, and its thread computes. */
static void waits_once(fjob *j) {
  int64_t v;
  IS(__wrap_pion_chan_recv(j->in, &v), 1);
  in_any_order(j);
}
static void test_fresh_hears(void) {
  pion_aio_test_lasts(LASTS_LITTLE); /* no bet yet: once one is lost it lets the next pass, and goes to sleep */
  int64_t io = fresh_io(2);
  chan *c = CHAN(2), *none = CHAN(1);
  _Atomic int over = 0;
  fjob j[2], k[2];
  pion_aio_test_beside(2);
  IS(pion_aio_group_enter(io), 0);
  pion_aio_test_get_on(1);
  for (int i = 0; i < 2; i++) { k[i] = (fjob){.f = waits_once, .io = io, .a = (int64_t)(uintptr_t)&over, .in = c}; fgo(&k[i]); }
  while (HERE(FRESH)) gives_way(none);
  gives_way(none); /* both wait, and here */
  pion_aio_test_get_on(2);
  pion_aio_test_lasts(LASTS_WHILE);
  pion_aio_test_awake(NEVER);
  two_more(io, j, &over);
  UNTIL(atomic_load(&over) == 2 && HERE(LOOKS));
  for (int i = 0; i < 2; i++) IS(__wrap_pion_chan_send(c, i), 1); /* the first one lies in the ring then, the second one in the hand */
  UNTIL(atomic_load(&over) > 2);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
  as_usual();
  pion_rc_dec(c);
  pion_rc_dec(none);
}
/* And it does not look all the time, since each look takes the lock that all of them need; nor stay for what comes when its time
 * is over: it would never sleep where a thread always has something there for itself. A third thread is at something all the time,
 * so this one leaves its tasks there and brings one along each time that it gives way. */
static void test_fresh_sleeps(void) {
  int64_t io = fresh_io(3);
  chan *none = CHAN(1);
  _Atomic int over = 0;
  pion_aio_test_beside(2);
  pion_aio_test_lasts(LASTS_WHILE);
  for (int ends = 0; ends < 2; ends++) {
    brought w[2] = {{0}, {0}};
    fjob j[16], k[2];
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 2; i++) { k[i] = (fjob){.f = is_at_it, .io = io, .a = (int64_t)(uintptr_t)&w[i]}; fgo(&k[i]); }
    UNTIL(atomic_load(&w[0].at_it) && atomic_load(&w[1].at_it)); /* at the other two, since this one computes */
    pion_aio_test_get_on(1);
    pion_aio_test_awake(ends ? 1 : NEVER);
    pion_aio_test_lies(ends ? 10000000 : 1000000);
    for (int i = 0; i < 16; i++) { j[i] = (fjob){.f = in_any_order, .io = io, .a = (int64_t)(uintptr_t)&over}; if (i < 4) fgo(&j[i]); }
    int64_t from = now_us(), looks = pion_aio_test_seat_looks();
    atomic_store(&w[0].at_it, 0); /* that one is through, and stays awake */
    if (ends) {
      for (int next = 4; !HERE(ASLEEP); gives_way(none)) /* one of them begins, and another one comes, again and again */
        for (; HERE(FRESH) < 4; next = (next + 1) % 16) fgo(&j[next]);
    } else {
      UNTIL(pion_aio_test_seat_looks() - looks > 4);
      looks = pion_aio_test_seat_looks() - looks;
      CHECK(looks <= (now_us() - from) / 1000 + 2); /* two of them before it waits for the first time */
    }
    atomic_store(&w[1].at_it, 0);
    pion_aio_test_awake(0);
    pion_aio_test_lies(0);
    pion_aio_test_get_on(0);
    pion_aio_group_exit();
  }
  IS(pion_aio_shutdown(io), 0);
  as_usual();
  pion_rc_dec(none);
}
/* With nothing there that is a bet. Lost, the next one is made only after twice as many times without, however much there was to
 * take in between: here two each time, the second one while it stays awake, and none before it sleeps again. */
static void test_fresh_bets(void) {
  int64_t io = fresh_io(2), bets = pion_aio_test_bets();
  pion_aio_test_beside(2);
  pion_aio_test_awake(A_WHILE);
  pion_aio_test_lasts(LASTS_WHILE);
  IS(pion_aio_group_enter(io), 0);
  for (int round = 0; round < 64; round++) {
    _Atomic int over = 0;
    fjob j[2];
    IS(pion_aio_group_enter(io), 0);
    pion_aio_test_get_on(1); /* it takes none before both are there */
    two_more(io, j, &over);
    pion_aio_test_get_on(2);
    UNTIL(atomic_load(&over) == 2);
    UNTIL(HERE(ASLEEP)); /* it bet, or let that pass, and is done with it */
    pion_aio_group_exit();
  }
  bets = pion_aio_test_bets() - bets;
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
  if (getenv("SHOW")) printf("%d bets\n", (int)bets);
  CHECK(bets > 1 && bets < 16); /* every other time, if what lay there had it begin anew */
  as_usual();
}
/* So does who was called and came too late: nobody has to be called for the next ones. Who woke by itself just then, for something
 * that came before, was not called, and soon sleeps again: once more. */
static void test_fresh_late(void) {
  for (int good = 0, bad = 0; good < 10;) {
    int64_t io = fresh_io(2), bets = pion_aio_test_bets();
    _Atomic int over = 0;
    fjob j[2], one = {.f = in_any_order, .io = io, .a = (int64_t)(uintptr_t)&over};
    IS(pion_aio_group_enter(io), 0);
    UNTIL(HERE(ASLEEP) && !HERE(LOOKS));
    pion_aio_test_beside(2);
    pion_aio_test_lasts(LASTS_WHILE);
    pion_aio_test_get_on(2);
    pion_aio_test_lies(NEVER);
    pion_aio_test_awake(NEVER);
    fgo(&one);
    pion_aio_task_wait(one.id); /* here, since the other one leaves it alone, and most often before that one is there */
    UNTIL(pion_aio_test_bets() != bets || (HERE(ASLEEP) && !HERE(LOOKS)));
    int stays = pion_aio_test_bets() != bets;
    pion_aio_test_lies(0);
    if (stays) {
      computes_for(300); /* longer than anybody looks who does not stay awake */
      int32_t called = pion_aio_test_called();
      pion_aio_test_get_on(1); /* it takes none before both are there: through with the first one, it would be about to look for the second */
      two_more(io, j, &over);
      pion_aio_test_get_on(2);
      UNTIL(atomic_load(&over) == 3);
      IS(pion_aio_test_called(), called);
      good++;
    } else SAY_WHY(++bad == 15, "it was called, and sleeps again\n");
    pion_aio_group_exit();
    as_usual();
    IS(pion_aio_shutdown(io), 0);
  }
}

/* But not who was called for one that was woken: where tasks only send each other something no new ones come, and it would stay awake
 * each time. Here it looks late, and by then both have gone on where they waited. */
static void goes_on_where(fjob *j) {
  waits_once(j);
  here(j);
}
static void test_fresh_late_woken(void) {
  int64_t io = fresh_io(2), bets = pion_aio_test_bets();
  chan *c = CHAN(2), *none = CHAN(1);
  _Atomic int over = 0;
  IS(pion_aio_group_enter(io), 0);
  for (int round = 0, good = 0; good < 5; round++) {
    fjob k[2];
    SAY_WHY(round == 1000, "in only %d rounds somebody was called, and came too late\n", good);
    pion_aio_test_lasts(LASTS_LITTLE);
    pion_aio_test_get_on(1);
    for (int i = 0; i < 2; i++) { k[i] = (fjob){.f = goes_on_where, .io = io, .a = (int64_t)(uintptr_t)&over, .in = c}; fgo(&k[i]); }
    while (HERE(FRESH)) gives_way(none);
    gives_way(none); /* both wait, and here */
    UNTIL(HERE(ASLEEP) && !HERE(LOOKS));
    pion_aio_test_beside(2);
    pion_aio_test_lasts(LASTS_WHILE);
    pion_aio_test_awake(NEVER);
    pion_aio_test_post_gap(300);
    for (int i = 0; i < 2; i++) IS(__wrap_pion_chan_send(c, i), 1); /* the first one lies in the ring then, the second one in the hand */
    int called = HERE(LOOKS);
    for (int i = 0; i < 2; i++) pion_aio_task_wait(k[i].id);
    UNTIL(pion_aio_test_bets() != bets || (HERE(ASLEEP) && !HERE(LOOKS)));
    IS(pion_aio_test_bets(), bets);
    good += called && k[0].got == this_thread() && k[1].got == this_thread();
    as_usual();
  }
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
  pion_rc_dec(c);
  pion_rc_dec(none);
}

/* The one that was called may still be on its way. Who is through with one that it took, and is awake, looks itself: here before
 * the one that calls the other is even through with that. Not where they are over at once: with those their thread gets on, and to
 * look costs all that need the Io's lock. Nor who has only run out of its own, as one does whose task waited in between (`limit`):
 * with all threads busy that happens all the time, and what it took then somebody else had been called for. Whose thread loses its
 * processor meanwhile comes too late for any of it: again, with more time. */
enum { HAS_BEGUN = 1, NOW_CALLS, HAS_CALLED };
enum { TOOK_LITTLE, HAD_ITS_OWN, TOOK_ONE };
static void ends_when_called(fjob *j) {
  _Atomic int *at = (_Atomic int *)(uintptr_t)j->a;
  if (j->limit) IS(pion_aio_sleep(j->io, j->limit), 0);
  atomic_store(at, HAS_BEGUN);
  UNTIL(atomic_load(at) == HAS_CALLED || (atomic_load(at) == NOW_CALLS && HERE(LOOKS)));
  here(j);
}
static void test_fresh_first_there(void) {
  int64_t io = fresh_io(3);
  for (int how = TOOK_LITTLE; how <= TOOK_ONE; how++) {
    int64_t gap = 1000; /* us */
    pion_aio_test_lasts(how == TOOK_LITTLE ? LASTS_LITTLE : LASTS_WHILE);
    for (int good = 0, bad = 0; good < 5;) {
      _Atomic int at = 0;
      fjob j[2] = {{.f = ends_when_called, .io = io, .a = (int64_t)(uintptr_t)&at, .limit = how == HAD_ITS_OWN}, {.f = here, .io = io}};
      IS(pion_aio_group_enter(io), 0);
      UNTIL(HERE(IDLE) == 2);
      fgo(&j[0]);
      UNTIL(atomic_load(&at) == HAS_BEGUN && !HERE(LOOKS));
      computes_for(100); /* so long after the last look this thread would not seem to get on */
      pion_aio_test_post_gap(gap); /* so late it is called, and so late it looks then */
      atomic_store(&at, NOW_CALLS);
      fgo(&j[1]);
      int there = HERE(IDLE) == 2;
      atomic_store(&at, HAS_CALLED);
      pion_aio_test_post_gap(0);
      pion_aio_group_exit();
      int first = j[1].got == j[0].got;
      if (how != TOOK_ONE && there) CHECK(!first);
      if (how == TOOK_ONE ? first : there) { good++; continue; }
      if (gap < 1000000) gap *= 2;
      SAY_WHY(++bad == 15, how == TOOK_ONE ? "it never took what the other one was called for\n" : "it was never there in time\n");
    }
  }
  IS(pion_aio_shutdown(io), 0);
  as_usual();
}

/* Whoever is called for a new task is the one that it is given to: of those that sleep the one with the least to do, and of two that have
 * as little the one that was called. Else two of them wake for each. Here both have tasks that wait, and for all that is started one of
 * them sleeps on. */
enum { STARTS = 20, WAIT_THERE = 3 };
enum { FIRST_HAS_MORE, LAST_HAS_MORE, BOTH_AS_MANY }; /* the one that was hired first or last; what is started is taken by a thread, or given to one */
typedef struct { chan *none, *end[2]; _Atomic int there, moved; int how; int32_t asks[2]; } two_asleep;
static void sits_there(fjob *j) {
  int64_t v;
  atomic_fetch_add(&((two_asleep *)(uintptr_t)j->a)->there, 1);
  IS(__wrap_pion_chan_recv(j->in, &v), 1);
}
static void sits_with_them(fjob *j) {
  two_asleep *w = (two_asleep *)(uintptr_t)j->a;
  int64_t v, at = this_thread();
  int nth = HERE(NTH), more = nth == w->how ? WAIT_THERE : 0;
  fjob k[WAIT_THERE];
  atomic_fetch_add(&w->there, 1);
  UNTIL(atomic_load(&w->there) >= 2); /* the other one, at another thread since this one computes */
  UNTIL(atomic_load(&w->there) >= 100); /* from here on nobody takes a task from another thread */
  IS(pion_aio_group_enter(j->io), 0);
  for (int i = 0; i < more; i++) { k[i] = (fjob){.f = sits_there, .io = j->io, .a = j->a, .in = w->none}; fgo(&k[i]); }
  int32_t shown, asks = pion_aio_test_asks(&shown);
  atomic_fetch_add(&w->there, 1);
  IS(__wrap_pion_chan_recv(w->end[nth], &v), 1);
  w->asks[nth] = pion_aio_test_asks(&shown) - asks;
  if (this_thread() != at) atomic_store(&w->moved, 1); /* so that says nothing */
  for (int i = 0; i < more; i++) IS(__wrap_pion_chan_send(w->none, i), 1);
  pion_aio_group_exit();
}
static int64_t g_starter;
static void looks_late(int32_t at) { if (at == 24 && this_thread() != g_starter) usleep(200); }
static void ends_later(fjob *j) { /* one that never waits stays where it was started */
  IS(pion_aio_sleep(j->io, 1), 0);
  in_any_order(j);
}
static void test_fresh_called_right(void) {
  int64_t io = fresh_io(3);
  g_starter = this_thread();
  for (int how = FIRST_HAS_MORE, bad = 0; how <= BOTH_AS_MANY;) {
    two_asleep w = {.none = CHAN(2 * WAIT_THERE), .end = {CHAN(1), CHAN(1)}, .how = how};
    fjob j[2], k[WAIT_THERE];
    int wait = 2 + (how == BOTH_AS_MANY ? 0 : WAIT_THERE);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = sits_with_them, .io = io, .a = (int64_t)(uintptr_t)&w}; fgo(&j[i]); }
    UNTIL(atomic_load(&w.there) == 2);
    pion_aio_test_get_on(1);
    atomic_store(&w.there, 100);
    UNTIL(atomic_load(&w.there) == 100 + wait);
    if (how == BOTH_AS_MANY) { /* so this one gives away what it starts */
      for (int i = 0; i < WAIT_THERE; i++) { k[i] = (fjob){.f = sits_there, .io = io, .a = (int64_t)(uintptr_t)&w, .in = w.none}; fgo(&k[i]); }
      while (HERE(FRESH)) gives_way(w.end[0]);
      pion_aio_test_gap(looks_late); /* before whoever it called has seen what lies there */
    }
    pion_aio_test_get_on(0);
    for (int i = 0; i < STARTS; i++) {
      _Atomic int over = 0;
      fjob one = {.f = ends_later, .io = io, .a = (int64_t)(uintptr_t)&over};
      UNTIL(HERE(ASLEEP) == 2 && !HERE(LOOKS));
      computes_for(100); /* so long after the last look this thread does not seem to get on */
      fgo(&one);
      if (how != BOTH_AS_MANY) UNTIL(atomic_load(&over)); /* at another thread, since this one computes */
      pion_aio_task_wait(one.id);
    }
    UNTIL(HERE(ASLEEP) == 2 && !HERE(LOOKS));
    pion_aio_test_gap(NULL);
    for (int i = 0; i < 2; i++) IS(__wrap_pion_chan_send(w.end[i], i), 1);
    if (how == BOTH_AS_MANY) for (int i = 0; i < WAIT_THERE; i++) IS(__wrap_pion_chan_send(w.none, i), 1);
    pion_aio_group_exit();
    if (getenv("SHOW")) fprintf(stderr, "%d: the one that was hired first asked %d times, the other one %d\n", how, w.asks[0], w.asks[1]);
    int none = how == BOTH_AS_MANY ? w.asks[0] > w.asks[1] : how; /* that one was not to be called */
    if (!atomic_load(&w.moved) && w.asks[none] < STARTS / 2 && w.asks[!none] >= STARTS) { how++; bad = 0; }
    else SAY_WHY(++bad == 15, "%d: the one that was hired first asked %d times, the other one %d\n", how, w.asks[0], w.asks[1]);
    pion_rc_dec(w.none);
    for (int i = 0; i < 2; i++) pion_rc_dec(w.end[i]);
  }
  IS(pion_aio_shutdown(io), 0);
  as_usual();
}

/* One that has a thread to itself for long, or during which that loses its processor, does not hide how long the others last. */
static void lasts_long(fjob *j) {
  computes_for(1000);
  atomic_fetch_add((_Atomic int *)(uintptr_t)j->a, 1);
}
static void test_fresh_long_one(void) {
  int64_t io = fresh_io(2);
  _Atomic int over = 0;
  fjob j[5];
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 5; i++) {
    j[i] = (fjob){.f = lasts_long, .io = io, .a = (int64_t)(uintptr_t)&over};
    fgo(&j[i]);
    UNTIL(atomic_load(&over) == i + 1); /* at the other thread, since this one computes */
  }
  int32_t lasts = HERE(LASTS);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
  IS(lasts, 40000);
}

/* Several wait for the end of one task, at different threads: each of them is told, and without a lock (`has_none`). */
typedef struct { _Atomic int64_t of; _Atomic int wait, go; } awaited_end;
static void waits_for_end(fjob *j) {
  awaited_end *w = (awaited_end *)(uintptr_t)j->a;
  UNTIL(atomic_load(&w->of)) IS(pion_aio_sleep(j->io, 1), 0); /* one that waits may go to another thread */
  atomic_fetch_add(&w->wait, 1);
  pion_aio_task_wait(atomic_load(&w->of));
  CHECK(atomic_load(&w->go));
}
static void ends_for_all(fjob *j) { while (!atomic_load(&((awaited_end *)(uintptr_t)j->a)->go)) IS(pion_aio_sleep(j->io, 1), 0); }
static void test_fresh_all_told(int64_t io) {
  for (int round = 0; round < 10; round++) {
    awaited_end w = {0};
    fjob j[8], one = {.f = ends_for_all, .io = io, .a = (int64_t)(uintptr_t)&w};
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 8; i++) { j[i] = (fjob){.f = waits_for_end, .io = io, .a = (int64_t)(uintptr_t)&w}; fgo(&j[i]); }
    fgo(&one);
    atomic_store(&w.of, one.id);
    while (atomic_load(&w.wait) < 8) IS(pion_aio_sleep(io, 1), 0);
    IS(pion_aio_sleep(io, 1), 0);
    atomic_store(&w.go, 1);
    pion_aio_group_exit();
  }
}
static void test_fresh_of_two(int64_t io) {
  RUN(test_fresh_two_guests());
  RUN(test_fresh_talks(io));
  RUN(test_fresh_lingers());
  RUN(test_fresh_hears());
  RUN(test_fresh_bets());
  RUN(test_fresh_late());
  RUN(test_fresh_late_woken());
  RUN(test_fresh_long_one());
  RUN(test_fresh_lasts_alone());
}
static void test_fresh(int64_t io) {
  RUN(test_fresh_stays(io));
  RUN(test_fresh_sent(io));
  RUN(test_fresh_sent_back(io));
  if (g_cores > 2) RUN(test_fresh_sent_once(io));
  if (g_cores > 2) RUN(test_fresh_sent_taken(io));
  RUN(test_fresh_old_first(io));
  RUN(test_fresh_stream(io));
  RUN(test_fresh_awaited(io));
  RUN(test_fresh_all_told(io));
  if (g_cores > 2) RUN(test_fresh_sleeps());
  if (g_cores > 2) RUN(test_fresh_first_there());
  if (g_cores > 2) RUN(test_fresh_called_right());
}
