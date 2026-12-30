/* Who gets a lock next (`pion_aio_waits.h`). A part of `pion_aio_fiber_test.h`: among the tasks of one thread, of several, and beside threads without any. */
void pion_aio_test_fair(int64_t each, int32_t looks);
void pion_aio_test_lock_times(int64_t comes, int64_t kept, int64_t stays, int64_t looks); /* ns, below 0: as they are without a test */
int32_t pion_aio_test_kept(void);
int64_t pion_aio_test_locks_seen(void);
int64_t pion_aio_test_lock_in_vain(void *m);
int64_t pion_aio_test_waited(void);
int32_t pion_aio_test_in_pool(int64_t io, int32_t asleep);
void pion_aio_test_with_shard(void *m, void (*f)(void)), pion_aio_test_finds_taken(void (*f)(int32_t sleeps));
void pion_aio_test_no_line(void);
#define AN_HOUR (INT64_C(3600) * 1000000000)
enum { LINE_MOST = 1 << 16 };
static struct { lock m; int32_t n; int8_t who[LINE_MOST]; } g_line; /* who had it, one after the other */
static void line_from(int64_t each) {
  pion_aio_test_fair(each, 0);
  g_line.m = (lock){.mu = PTHREAD_MUTEX_INITIALIZER};
  g_line.n = 0;
}
static void line_was(const char *who) { /* and it is over */
  pion_aio_test_fair(500000, 1);
  pion_aio_test_lock_times(-1, -1, -1, -1);
  IS(pion_aio_test_lock_line(&g_line.m, NULL, NULL), 0);
  IS(pion_aio_test_owned(), 0);
  IS(pion_aio_test_kept(), 0);
  IS(g_line.n, (int32_t)strlen(who));
  for (int32_t i = 0; i < g_line.n; i++) IS(g_line.who[i], who[i] - '0');
}
static void has_line(int who) { /* with the lock */
  if (g_line.n < LINE_MOST) g_line.who[g_line.n] = (int8_t)who;
  g_line.n++;
}
static void has_it_once(int who) {
  __wrap_pion_mutex_lock(&g_line.m);
  has_line(who);
  __wrap_pion_mutex_unlock(&g_line.m);
}
static void has_it_again(fjob *j) { for (int i = 0; i < j->limit; i++) has_it_once(j->nth); }

/* ---- One thread ---- */
/* Each wants it again as soon as it has let go of it. Kept for whoever waits first each time, it goes round. Else nobody has to stop: neither the one that has it first (5),
 * unless it is kept that one time, nor any other. `then`: from the first time on. If only that is soon, nothing is kept, but each of them gives way to the next one that was called by itself. */
static void test_lock_by_turns(int64_t io, int64_t each, int64_t then) {
  enum { OF = 5, EACH = 6 };
  fjob j[OF];
  line_from(each);
  IS(pion_aio_group_enter(io), 0);
  __wrap_pion_mutex_lock(&g_line.m);
  for (int i = 0; i < OF; i++) { j[i] = (fjob){.f = has_it_again, .io = io, .nth = i, .limit = EACH}; fgo(&j[i]); }
  IS(pion_aio_sleep(io, 1), 0);
  IS(pion_aio_test_lock_line(&g_line.m, NULL, NULL), OF);
  pion_aio_test_fair(then, 0);
  __wrap_pion_mutex_unlock(&g_line.m);
  has_it_once(OF);
  pion_aio_group_exit();
  line_was(!then ? "0123450123401234012340123401234" : each ? "5000000111111222222333333444444" : "0000001111112222223333334444445");
}
/* A task with a `tid` of its own asks another way, and gives way there, too. But not one that has let go of no lock in its turn (5): that one may have it although others of its thread were called. */
static void *has_it_first(void *p);
static struct { sema has, goes; int at, had; } g_front = {SEMA, SEMA, 0, 0};
static void test_lock_gives_way(int64_t io) {
  enum { OF = 5 };
  fjob j[OF];
  pthread_t t;
  line_from(AN_HOUR);
  CHECK(!pthread_create(&t, NULL, has_it_first, NULL));
  sema_wait(&g_front.has);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < OF; i++) { j[i] = (fjob){.f = has_it_again, .io = io, .nth = i, .limit = 3}; fgo(&j[i]); }
  while (pion_aio_test_lock_line(&g_line.m, NULL, NULL) < OF) IS(pion_aio_sleep(io, 1), 0);
  pion_aio_test_fair(0, 0);
  sema_post(&g_front.goes);
  sema_wait(&g_front.has);
  has_it_once(OF);
  pion_aio_group_exit();
  CHECK(!pthread_join(t, NULL));
  line_was("5012340123401234");
}
/* Beside tasks that compute for so long that nobody goes in front any more whoever is called for a lock still does, behind each of their turns: all who want the lock wait for it. So these
 * have as many turns together as the line, whether each keeps it for long or not, and not one in a round of all. The first one is called by a thread without tasks (`at`: then). */
enum { WANT_IT = 4 };
static void goes_soon(void) { if (!g_front.had++) CHECK(g_amid.line - g_front.at <= 1); }
static void wants_that(fjob *j) {
  while (g_amid.line < g_amid.last) {
    __wrap_pion_mutex_lock(&g_line.m);
    goes_soon();
    g_amid.two++;
    pion_aio_test_now(j->a * 1000);
    __wrap_pion_mutex_unlock(&g_line.m);
  }
}
/* But once it has it it is one like any other: two that only talk to each other from then on, and compute for as long as `a` each time, have one turn each in a round of all. */
static void wants_it_once(fjob *j) {
  __wrap_pion_mutex_lock(&g_line.m);
  goes_soon();
  __wrap_pion_mutex_unlock(&g_line.m);
  if (!j->nth) one_token(j->out, 1);
  while (g_amid.line < g_amid.last) {
    one_token(j->in, 0);
    g_amid.two++;
    has_it_for((int)j->a);
    one_token(j->out, 1);
  }
}
static void *has_it_first(void *p) {
  (void)p;
  __wrap_pion_mutex_lock(&g_line.m);
  sema_post(&g_front.has);
  sema_wait(&g_front.goes);
  __wrap_pion_mutex_unlock(&g_line.m);
  sema_post(&g_front.has);
  return NULL;
}
static void all_wait(fjob *j) { /* `limit` of them, or one would find it free each time, and never stop */
  while (pion_aio_test_lock_line(&g_line.m, NULL, NULL) < j->limit) IS(pion_aio_check(j->io), 0);
  g_front.at = g_amid.line;
  sema_post(&g_front.goes);
  sema_wait(&g_front.has);
}
static void test_lock_in_line(int64_t io, int us, int once) {
  static fjob j[1 + WANT_IT + ALL_LONG];
  int n = once ? 2 : WANT_IT, all = 1 + n + ALL_LONG, line = 400;
  chan *c[2] = {CHAN(1), CHAN(1)};
  pthread_t t;
  memset(&g_amid, 0, sizeof g_amid);
  g_amid.last = 2 * line;
  g_front.had = 0;
  line_from(0);
  CHECK(!pthread_create(&t, NULL, has_it_first, NULL));
  sema_wait(&g_front.has);
  j[0] = (fjob){.f = all_wait, .io = io, .limit = n};
  for (int i = 0; i < n; i++) j[1 + i] = (fjob){.f = once ? wants_it_once : wants_that, .io = io, .a = us, .nth = i, .in = c[i & 1], .out = c[~i & 1]};
  for (int i = 1 + n; i < all; i++) j[i] = (fjob){.f = in_a_long_line, .io = io, .a = 10000};
  by_that_clock(io, j, all);
  CHECK(!pthread_join(t, NULL));
  line_was("");
  if (getenv("SHOW")) fprintf(stderr, "beside %d turns of %d in line %d that want a lock%s for %d us had %d\n", line, ALL_LONG, n, once ? " once, and then talk to each other" : "", us, g_amid.two);
  if (once) CHECK(g_amid.two <= n * (line / ALL_LONG + 1));
  else CHECK(g_amid.two >= line * 9 / 10 && g_amid.two <= line * 11 / 10);
  for (int i = 0; i < 2; i++) pion_rc_dec(c[i]);
}
/* Several locks at one thread with one core, each of them shared by a few that want theirs again at once and compute for long with it. All get on alike: nobody waits for longer than those before it at
 * the same lock have it, each once in a round of all. And so do those beside them, one that computes and lets the others go first, and two that only talk to each other. When whoever was called last
 * went first two tasks with one lock had all turns, and the others none. The first time that somebody has it it lets the others go first, or it would never have to stop with it, and nobody would come to
 * wait for it. */
enum { LOCKS = 12, SHARERS = 24, COMPUTE = 4 };
static struct { lock m[LOCKS]; int of, us, had[SHARERS + COMPUTE]; int64_t late[2], first; } g_share;
static void shares_lock(fjob *j) {
  lock *its = &g_share.m[j->nth / g_share.of];
  while (g_amid.line < g_amid.last) {
    int64_t from = pion_aio_test_now(0);
    __wrap_pion_mutex_lock(its);
    later(g_amid.line >= g_amid.last / 10 ? &g_share.late[0] : &g_share.first, from);
    if (!g_share.had[j->nth]++) IS(pion_aio_check(j->io), 0);
    has_it_for(g_share.us);
    __wrap_pion_mutex_unlock(its);
    g_amid.line++;
  }
}
static void goes_round_beside(fjob *j) {
  while (g_amid.line < g_amid.last) {
    has_it_for((int)j->a);
    int64_t from = pion_aio_test_now(0);
    IS(pion_aio_check(j->io), 0);
    later(&g_share.late[1], from);
    g_share.had[j->nth]++;
    g_amid.line++;
  }
}
static void test_lock_shared(int64_t io) {
  static const struct { int tasks, of, us, beside, theirs, talk; } of[] = {{6, 2, 400, 0, 0, 0}, {6, 2, 2000, 1, 5000, 1}, {24, 2, 400, 0, 0, 0}, {24, 2, 2000, 4, 5000, 1}, {24, 6, 2000, 4, 400, 1}};
  for (int k = 0; k < (int)(sizeof of / sizeof *of); k++) {
    static fjob j[SHARERS + COMPUTE + 2];
    enum { ROUNDS = 100 };
    int locks = of[k].tasks / of[k].of, all = 0, least[2] = {1 << 30, 1 << 30}, most[2] = {0, 0};
    int64_t round = (int64_t)(locks * of[k].us + of[k].beside * of[k].theirs) * 1000;
    chan *c[2] = {CHAN(1), CHAN(1)};
    memset(&g_amid, 0, sizeof g_amid);
    memset(&g_share, 0, sizeof g_share);
    g_amid.last = ROUNDS * (locks + of[k].beside);
    g_share.of = of[k].of;
    g_share.us = of[k].us;
    pion_aio_test_fair(0, 0);
    for (int i = 0; i < locks; i++) g_share.m[i] = (lock){.mu = PTHREAD_MUTEX_INITIALIZER};
    for (; all < of[k].tasks + of[k].beside; all++) j[all] = (fjob){.f = all < of[k].tasks ? shares_lock : goes_round_beside, .io = io, .a = of[k].theirs, .nth = all};
    for (int i = 0; i < 2 * of[k].talk; i++) j[all++] = (fjob){.f = in_between, .io = io, .in = c[i], .out = c[i ^ 1], .nth = i};
    by_that_clock(io, j, all);
    pion_aio_test_fair(500000, 1);
    for (int i = 0; i < of[k].tasks + of[k].beside; i++) {
      int beside = i >= of[k].tasks, had = g_share.had[i];
      if (had < least[beside]) least[beside] = had;
      if (had > most[beside]) most[beside] = had;
    }
    if (getenv("SHOW")) fprintf(stderr, "%d locks, each with %d tasks that have it for %d us, beside %d that compute for %d, in %d rounds of %d us: each had it %d to %d times and waited for %d us at most (first %d), the others %d to %d and %d; two that talk %d\n",
      locks, of[k].of, of[k].us, of[k].beside, of[k].theirs, ROUNDS, (int)(round / 1000), least[0], most[0], (int)(g_share.late[0] / 1000), (int)(g_share.first / 1000), of[k].beside ? least[1] : 0, most[1], (int)(g_share.late[1] / 1000), g_amid.two);
    CHECK(g_share.late[0] <= (of[k].of + 1) * round);
    CHECK(most[0] - least[0] <= 1 + most[0] / 10);
    if (of[k].beside) CHECK(least[1] >= ROUNDS / 2);
    if (of[k].talk) CHECK(g_amid.two >= 2 * ROUNDS);
    for (int i = 0; i < locks; i++) IS(pion_aio_test_lock_line(&g_share.m[i], NULL, NULL), 0);
    for (int i = 0; i < 2; i++) pion_rc_dec(c[i]);
  }
}
/* Who is called for a lock stands in a line of its own (`due`), but not while its thread is a guest of an `Io` with two cores: then all stand in one. So whoever was called before that goes on there,
 * and nothing is left of it when the next one is called. */
static struct { lock m[2]; int had; } g_as_guest;
static void wants_one_lock(fjob *j) {
  __wrap_pion_mutex_lock(&g_as_guest.m[j->nth]);
  g_as_guest.had++;
  __wrap_pion_mutex_unlock(&g_as_guest.m[j->nth]);
}
static void stays_in_line(fjob *j) { while (g_as_guest.had < 2) IS(pion_aio_check(j->io), 0); }
static void goes_as_guest(fjob *j) {
  int64_t other = (pion_aio_open)(PION_AIO_FIBERS, 10, 2);
  for (int i = 0; i < 2; i++) __wrap_pion_mutex_lock(&g_as_guest.m[i]);
  for (int i = 0; i < 2; i++) while (!pion_aio_test_lock_line(&g_as_guest.m[i], NULL, NULL)) IS(pion_aio_check(j->io), 0);
  __wrap_pion_mutex_unlock(&g_as_guest.m[0]);
  IS(pion_aio_group_enter(other), 0);
  while (!g_as_guest.had) IS(pion_aio_check(j->io), 0);
  pion_aio_group_exit();
  __wrap_pion_mutex_unlock(&g_as_guest.m[1]);
  IS(pion_aio_shutdown(other), 0);
}
static void test_lock_visit(int64_t io) {
  static void (*const does[])(fjob *) = {wants_one_lock, wants_one_lock, stays_in_line, goes_as_guest};
  fjob j[4];
  g_as_guest.had = 0;
  for (int i = 0; i < 2; i++) g_as_guest.m[i] = (lock){.mu = PTHREAD_MUTEX_INITIALIZER};
  pion_aio_test_fair(0, 0);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 3; i >= 0; i--) { j[i] = (fjob){.f = does[i], .io = io, .nth = i}; fgo(&j[i]); }
  pion_aio_group_exit();
  pion_aio_test_fair(500000, 1);
  IS(g_as_guest.had, 2);
}
/* What passes while its thread sleeps is no part of a turn (`test_woken_rested`), nor did anybody wait for so long. As it wakes two are called for a lock each, and both go on before the one that stands in
 * line, one after the other. If the first took long that one would go before the second. By that clock 5 ms were over meanwhile. The one that had both locks lets go of them right then, as if it did so
 * before it stopped. */
static struct { lock m[2]; int slept; } g_slept;
static void lets_go_of_both(int32_t at) {
  if (at != 24 || g_slept.slept++) return;
  pion_aio_test_now(5000000);
  for (int i = 0; i < 2; i++) __wrap_pion_mutex_unlock(&g_slept.m[i]);
}
static void sleeps_with_both(fjob *j) {
  for (int i = 0; i < 2; i++) __wrap_pion_mutex_lock(&g_slept.m[i]);
  for (int i = 0; i < 2; i++) while (!pion_aio_test_lock_line(&g_slept.m[i], NULL, NULL)) IS(pion_aio_check(j->io), 0);
  pion_aio_test_quick(0);
  pion_aio_test_long(1);
  pion_aio_test_gap(lets_go_of_both);
  IS(pion_aio_test_in_pool(j->io, 1), 0);
  has_line(0);
}
static void is_called_then(fjob *j) {
  __wrap_pion_mutex_lock(&g_slept.m[j->nth - 1]);
  has_line(j->nth);
  __wrap_pion_mutex_unlock(&g_slept.m[j->nth - 1]);
}
static void test_lock_slept(int64_t io) {
  fjob j[3];
  line_from(0);
  g_slept.slept = 0;
  for (int i = 0; i < 2; i++) g_slept.m[i] = (lock){.mu = PTHREAD_MUTEX_INITIALIZER};
  for (int i = 0; i < 3; i++) j[i] = (fjob){.f = i ? is_called_then : sleeps_with_both, .io = io, .nth = i};
  by_that_clock(io, j, 3);
  pion_aio_test_gap(NULL);
  line_was("120");
}
/* Eight wait for a lock each, and somebody has all of these and lets go of one after the other: a task in a single turn, or a thread without tasks while a task holds up theirs, so that it hears of all the
 * calls at once (`elsewhere`). They go on in that order, whether others stand in line or nobody does. When each went to the front of the line the one that was called last went first. */
enum { EIGHT = 8 };
static struct { lock m[EIGHT]; sema goes, gone; } g_eight = {.goes = SEMA, .gone = SEMA};
static void has_all(void) { for (int i = 0; i < EIGHT; i++) __wrap_pion_mutex_lock(&g_eight.m[i]); }
static void lets_go_of_all(void) { for (int i = 0; i < EIGHT; i++) __wrap_pion_mutex_unlock(&g_eight.m[i]); }
static void *thread_has_all(void *p) {
  has_all();
  sema_post(&g_eight.gone);
  sema_wait(&g_eight.goes);
  lets_go_of_all();
  sema_post(&g_eight.gone);
  return p;
}
static void wants_one_of_all(fjob *j) {
  __wrap_pion_mutex_lock(&g_eight.m[j->nth]);
  has_line(j->nth);
  __wrap_pion_mutex_unlock(&g_eight.m[j->nth]);
}
static void has_them_called(fjob *j) { /* `limit`: elsewhere */
  if (!j->limit) has_all();
  for (int i = 0; i < EIGHT; i++) while (!pion_aio_test_lock_line(&g_eight.m[i], NULL, NULL)) IS(pion_aio_check(j->io), 0);
  if (!j->limit) { lets_go_of_all(); return; }
  sema_post(&g_eight.goes);
  sema_wait(&g_eight.gone);
}
static void goes_round_until_then(fjob *j) { while (g_line.n < EIGHT) IS(pion_aio_check(j->io), 0); }
static void test_lock_calls(int64_t io, int elsewhere, int beside) {
  fjob j[EIGHT + 3];
  pthread_t t;
  line_from(0);
  for (int i = 0; i < EIGHT; i++) g_eight.m[i] = (lock){.mu = PTHREAD_MUTEX_INITIALIZER};
  if (elsewhere) {
    CHECK(!pthread_create(&t, NULL, thread_has_all, NULL));
    sema_wait(&g_eight.gone);
  }
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 1 + EIGHT + beside; i++) {
    j[i] = (fjob){.f = !i ? has_them_called : i <= EIGHT ? wants_one_of_all : goes_round_until_then, .io = io, .nth = i - 1, .limit = elsewhere};
    fgo(&j[i]);
  }
  pion_aio_group_exit();
  if (elsewhere) CHECK(!pthread_join(t, NULL));
  line_was("01234567");
}
static void test_locks_in_line(int64_t io) {
  RUN(test_lock_in_line(io, 100, 0));
  RUN(test_lock_in_line(io, 1000, 0));
  RUN(test_lock_in_line(io, 1000, 1));
}
/* ---- Several, and threads without tasks ---- */
static void *thread_has_it(void *p) { has_it_again(p); return NULL; }
static void *thread_sets_it(void *p) { /* and then has it, so as to be seen */
  __wrap_pion_mutex_set(&g_line.m, 7);
  has_it_again(p);
  return NULL;
}
static void *task_has_it(void *p) { /* `more`: beside it */
  fjob *j = p, *more = (fjob *)(uintptr_t)j->a;
  IS(pion_aio_group_enter(j->io), 0);
  fgo(j);
  if (more) fgo(more);
  pion_aio_group_exit();
  return NULL;
}
/* One is called whose turn comes once another task there has computed. Meanwhile whoever comes from elsewhere has the lock (1), or it would be of no use for so long. But then it is there and
 * finds it taken. So now it is kept for it from everybody, however far off its turn is again (0), and who comes meanwhile stands behind it (2). */
static struct { sema begun, goes; _Atomic int tries; } g_beyond = {SEMA, SEMA, 0};
static void counts_tries(int32_t at) { atomic_fetch_add(&g_beyond.tries, !at); }
static void computes_there(fjob *j) {
  sema_post(&g_beyond.begun);
  sema_wait(&g_beyond.goes);
  while (atomic_load(&g_beyond.tries) < 2) IS(pion_aio_sleep(j->io, 0), 0);
  sema_post(&g_beyond.begun);
  sema_wait(&g_beyond.goes);
}
static void test_lock_far(void) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 1); /* by name, so nobody takes over from that thread */
  CHECK(io > 0);
  fjob more = {.f = computes_there, .io = io}, j[2] = {{.f = has_it_again, .io = io, .a = (int64_t)(uintptr_t)&more, .limit = 1}, {.nth = 2, .limit = 1}};
  pthread_t t[2];
  int32_t called, sure;
  line_from(0);
  pion_aio_test_lock_times(AN_HOUR, -1, -1, -1); /* for so long it is kept for one that came in vain once */
  atomic_store(&g_beyond.tries, 0);
  pion_aio_test_gap(counts_tries);
  __wrap_pion_mutex_lock(&g_line.m);
  CHECK(!pthread_create(&t[0], NULL, task_has_it, &j[0]));
  sema_wait(&g_beyond.begun);
  __wrap_pion_mutex_unlock(&g_line.m);
  IS(pion_aio_test_lock_line(&g_line.m, &called, &sure), 1);
  CHECK(called && sure == 1);
  __wrap_pion_mutex_lock(&g_line.m);
  has_line(1);
  sema_post(&g_beyond.goes);
  sema_wait(&g_beyond.begun);
  IS(pion_aio_test_lock_line(&g_line.m, &called, &sure), 1);
  CHECK(!called && sure == 2);
  __wrap_pion_mutex_unlock(&g_line.m);
  CHECK(!pthread_create(&t[1], NULL, thread_has_it, &j[1]));
  UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 2);
  IS(g_line.n, 1);
  sema_post(&g_beyond.goes);
  for (int i = 0; i < 2; i++) CHECK(!pthread_join(t[i], NULL));
  pion_aio_test_gap(NULL);
  line_was("102");
  IS(pion_aio_shutdown(io), 0);
}
/* The one that waits is called, and stops before it has the lock. Only as if there were one core (`pion_aio_test_beside`): else it may look on for the lock first, and find it free. */
static struct { sema came, goes; _Atomic int nth; } g_midway = {SEMA, SEMA, 0};
static void stops_as_called(int32_t at) {
  if (at || atomic_fetch_add(&g_midway.nth, 1) != 1) return;
  sema_post(&g_midway.came);
  sema_wait(&g_midway.goes);
}
/* Where its thread has nothing else to do it is there at once. So the lock is kept for it from everybody for a while: a thread without tasks stands behind it, and so does a task of another thread.
 * `stall_watch` gives it time as well. */
static void locks_are_seen(void) { /* from the beginning to the end */
  pion_aio_test_turns(0, 0, AN_HOUR);
  pion_aio_test_fair(0, 1);
  for (int64_t n = pion_aio_test_locks_seen(); pion_aio_test_locks_seen() < n + 2; usleep(100)) {}
  pion_aio_test_fair(0, 0);
  pion_aio_test_turns(0, 0, 0);
}
static void test_lock_near(int64_t io, void *(*other)(void *)) {
  int32_t called = 0, sure = 0;
  for (int round = 0; sure != 2; round++) { /* else its thread had not come to rest yet */
    fjob j[2] = {{.f = has_it_again, .io = io, .limit = 1}, {.f = has_it_again, .io = io, .nth = 1, .limit = 1}};
    pthread_t t[2];
    line_from(0);
    pion_aio_test_beside(1);
    pion_aio_test_lock_times(1, AN_HOUR, -1, -1);
    atomic_store(&g_midway.nth, 0);
    pion_aio_test_gap(stops_as_called);
    __wrap_pion_mutex_lock(&g_line.m);
    CHECK(!pthread_create(&t[0], NULL, task_has_it, &j[0]));
    UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 1);
    if (round) usleep(1000);
    __wrap_pion_mutex_unlock(&g_line.m);
    sema_wait(&g_midway.came);
    locks_are_seen();
    IS(pion_aio_test_lock_line(&g_line.m, &called, &sure), 1);
    CHECK(called && sure);
    pion_aio_test_beside(2); /* whoever comes now could look on for it, and is not to */
    CHECK(!pthread_create(&t[1], NULL, other, &j[1]));
    if (sure == 2) {
      UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 2 || g_line.n);
      locks_are_seen();
      IS(pion_aio_test_lock_line(&g_line.m, &called, &sure), 2);
      IS(called, 1);
      IS(g_line.n, 0);
      int64_t v = __real_pion_mutex_lock(&g_line.m); /* which nobody has, and nobody asks for just now */
      __real_pion_mutex_unlock(&g_line.m);
      IS(v, 0);
    }
    sema_post(&g_midway.goes);
    for (int i = 0; i < 2; i++) CHECK(!pthread_join(t[i], NULL));
    pion_aio_test_gap(NULL);
    line_was(g_line.who[0] ? "10" : "01");
    if (sure == 2) IS(g_line.who[0], 0);
  }
  pion_aio_test_beside(0);
}
/* It goes on at the thread of who lets go of the lock, if that one goes on for short. So whatever its own thread did it is not there before that one stops, and until then whoever comes from elsewhere
 * has the lock. */
static void has_it_behind(fjob *j) {
  sema_wait(&g_beyond.goes);
  has_it_once(j->nth);
}
static void has_it_and_computes(fjob *j) {
  int32_t called, sure;
  pion_aio_test_quick(1);
  __wrap_pion_mutex_lock(&g_line.m);
  sema_post(&g_beyond.goes);
  UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 1);
  works(j->limit); /* until its thread has nothing to do any more */
  int64_t pulled = pion_aio_test_pulled();
  __wrap_pion_mutex_unlock(&g_line.m);
  int32_t waits = pion_aio_test_lock_line(&g_line.m, &called, &sure);
  if (!waits || pion_aio_test_pulled() == pulled) return; /* another thread had it already, or it was not off its stack yet */
  j->got = 1;
  CHECK(called && sure == 1);
}
static void test_lock_along(int64_t io) {
  for (int round = 0, seen = 0; seen < 3; round++) {
    fjob j[2] = {{.f = has_it_behind, .io = io}, {.f = has_it_and_computes, .io = io, .limit = 100 + 100 * round}};
    SAY_WHY(round == 30, "%d of %d came along\n", seen, round);
    line_from(0);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 2; i++) fgo(&j[i]);
    pion_aio_group_exit();
    line_was("0");
    seen += j[1].got;
  }
}
/* What is kept for one that does not come nobody would have: its thread is at a task that waits for somebody who wants the lock, too, and where the program asked for one core by name nobody
 * takes over from that. So whoever stands behind it is called after a while (1). Nobody else lets go of the lock, so that is up to `stall_watch`. */
static struct { _Atomic int spins, set; } g_spun;
static void spins_for_it(fjob *j) {
  UNTIL(pion_aio_sleep(j->io, 0) || atomic_load(&g_spun.spins) == 1);
  atomic_store(&g_spun.spins, 2);
  while (!atomic_load(&g_spun.set)) {}
}
static _Atomic int g_had_it;
static void *thread_had_it(void *p) { has_it_again(p); atomic_store(&g_had_it, 1); return NULL; }
static void test_lock_not_taken(void) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 1);
  CHECK(io > 0);
  pion_aio_test_beside(1);
  for (int behind = 0; !behind;) { /* else that was over before the other one came */
    fjob more = {.f = spins_for_it, .io = io}, j[2] = {{.f = has_it_again, .io = io, .a = (int64_t)(uintptr_t)&more, .limit = 1}, {.nth = 1, .limit = 1}};
    pthread_t t[2];
    line_from(0);
    pion_aio_test_lock_times(50000000, -1, -1, AN_HOUR); /* so long is a while */
    atomic_store(&g_had_it, 0);
    atomic_store(&g_spun.spins, 0);
    atomic_store(&g_spun.set, 0);
    atomic_store(&g_midway.nth, 0);
    pion_aio_test_gap(stops_as_called);
    __wrap_pion_mutex_lock(&g_line.m);
    CHECK(!pthread_create(&t[0], NULL, task_has_it, &j[0]));
    UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 1);
    __wrap_pion_mutex_unlock(&g_line.m);
    sema_wait(&g_midway.came);
    __real_pion_mutex_lock(&g_line.m); /* as one that asked just before it was kept: so the other one comes in vain, and is called again */
    sema_post(&g_midway.goes);
    for (int32_t called = 1; called; usleep(50)) pion_aio_test_lock_line(&g_line.m, &called, NULL);
    atomic_store(&g_spun.spins, 1);
    UNTIL(atomic_load(&g_spun.spins) == 2);
    __wrap_pion_mutex_unlock(&g_line.m);
    CHECK(!pthread_create(&t[1], NULL, thread_had_it, &j[1]));
    while (!(behind = pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 2) && !atomic_load(&g_had_it)) usleep(20);
    pion_aio_test_fair(0, 1);
    CHECK(!pthread_join(t[1], NULL));
    atomic_store(&g_spun.set, 1);
    CHECK(!pthread_join(t[0], NULL));
    pion_aio_test_gap(NULL);
    line_was("10");
  }
  pion_aio_test_beside(0);
  IS(pion_aio_shutdown(io), 0);
}
/* The first one was called, and its thread is at something else for long. Whoever stands behind it (1) is not called as long as that one may be there soon (`LATE_NOT`), but then it is, and has the lock
 * first (`LATE_CALLED`). If nobody lets go of the lock again a thread without tasks looks for itself (`LATE_LOOKS`), and it stays kept for the first one. */
enum { LATE_NOT, LATE_CALLED, LATE_LOOKS };
static int32_t had_here(int32_t *called) { /* this thread has it for a moment. So many are in line behind that */
  __wrap_pion_mutex_lock(&g_line.m);
  __wrap_pion_mutex_unlock(&g_line.m);
  return pion_aio_test_lock_line(&g_line.m, called, NULL);
}
static void test_lock_late(int how) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 1); /* by name, so nobody takes over from that thread */
  CHECK(io > 0);
  fjob more = {.f = computes_there, .io = io}, j[2] = {{.f = has_it_again, .io = io, .a = (int64_t)(uintptr_t)&more, .limit = 1}, {.nth = 1, .limit = 1}};
  pthread_t t[2];
  int32_t called, sure;
  line_from(0);
  pion_aio_test_lock_times(how == LATE_CALLED ? 1 : AN_HOUR, -1, -1, how == LATE_LOOKS ? -1 : AN_HOUR);
  atomic_store(&g_beyond.tries, 2);
  __wrap_pion_mutex_lock(&g_line.m);
  CHECK(!pthread_create(&t[0], NULL, task_has_it, &j[0]));
  sema_wait(&g_beyond.begun);
  CHECK(!pthread_create(&t[1], NULL, thread_has_it, &j[1]));
  UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 2);
  pion_aio_test_fair(AN_HOUR, 0);
  __wrap_pion_mutex_unlock(&g_line.m);
  if (how == LATE_NOT) {
    IS(had_here(&called), 2);
    IS(called, 1);
  } else {
    if (how == LATE_CALLED) UNTIL(had_here(NULL) == 1);
    CHECK(!pthread_join(t[1], NULL));
    IS(pion_aio_test_lock_line(&g_line.m, &called, &sure), 1);
    CHECK(called && !!sure == (how == LATE_LOOKS)); /* whose turn it was has had it, or not */
  }
  for (int i = 0; i < 2; i++) sema_post(&g_beyond.goes);
  sema_wait(&g_beyond.begun);
  CHECK(!pthread_join(t[0], NULL));
  if (how == LATE_NOT) CHECK(!pthread_join(t[1], NULL));
  line_was(how == LATE_NOT ? "01" : "10");
  IS(pion_aio_shutdown(io), 0);
}
/* Two were called, each at a thread that is at something else for long, and a thread without tasks behind them (2) has the lock meanwhile. From then on it is the first one's turn again: a task of the
 * other thread gives way (3), also to the one that waits there. */
static struct { sema came, goes; } g_halts[2] = {{SEMA, SEMA}, {SEMA, SEMA}};
static void halts(int at) {
  sema_post(&g_halts[at].came);
  sema_wait(&g_halts[at].goes);
}
static void halts_and_has_it(fjob *j) {
  halts(j->nth);
  for (int i = 0; i < j->limit; i++) has_it_once(3);
}
static void two_are_late(int64_t io, fjob more[2], fjob j[3], pthread_t t[3]) { /* and have to wait, in that order. This thread has the lock */
  __wrap_pion_mutex_lock(&g_line.m);
  for (int i = 0; i < 3; i++) {
    j[i] = (fjob){.f = has_it_again, .io = io, .a = i < 2 ? (int64_t)(uintptr_t)&more[i] : 0, .nth = i, .limit = 1};
    CHECK(!pthread_create(&t[i], NULL, i < 2 ? task_has_it : thread_has_it, &j[i]));
    UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == i + 1);
  }
}
static void test_lock_late_first(void) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 1); /* by name, so nobody takes over from these threads */
  CHECK(io > 0);
  fjob more[2] = {{.f = halts_and_has_it, .io = io}, {.f = halts_and_has_it, .io = io, .nth = 1, .limit = 3}}, j[3];
  pthread_t t[3];
  int32_t called;
  line_from(0);
  pion_aio_test_lock_times(1, -1, -1, AN_HOUR);
  two_are_late(io, more, j, t);
  for (int i = 0; i < 2; i++) sema_wait(&g_halts[i].came);
  __wrap_pion_mutex_unlock(&g_line.m);
  while (had_here(NULL) == 3) {}
  CHECK(!pthread_join(t[2], NULL));
  IS(pion_aio_test_lock_line(&g_line.m, &called, NULL), 2);
  IS(called, 2);
  sema_post(&g_halts[1].goes);
  CHECK(!pthread_join(t[1], NULL));
  sema_post(&g_halts[0].goes);
  CHECK(!pthread_join(t[0], NULL));
  line_was("231330");
  IS(pion_aio_shutdown(io), 0);
}
/* The first one came in vain, so its turn is next again. The one behind it was called meanwhile, and is still on its way. So it is not called again when the first one is late once more, but whoever stands
 * behind both (2). */
static void halts_twice(fjob *j) {
  halts(j->nth);
  for (int32_t called = 2; called > 1; pion_aio_test_lock_line(&g_line.m, &called, NULL)) IS(pion_aio_sleep(j->io, 0), 0);
  halts(j->nth);
}
static void test_lock_late_again(void) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 1);
  CHECK(io > 0);
  fjob more[2] = {{.f = halts_twice, .io = io}, {.f = halts_and_has_it, .io = io, .nth = 1}}, j[3];
  pthread_t t[3];
  int32_t called;
  line_from(AN_HOUR);
  pion_aio_test_lock_times(1, -1, 1, AN_HOUR);
  two_are_late(io, more, j, t);
  for (int i = 0; i < 2; i++) sema_wait(&g_halts[i].came);
  __wrap_pion_mutex_unlock(&g_line.m);
  UNTIL(had_here(&called) == 3 && called == 2);
  __wrap_pion_mutex_lock(&g_line.m);
  sema_post(&g_halts[0].goes);
  sema_wait(&g_halts[0].came);
  IS(pion_aio_test_lock_line(&g_line.m, &called, NULL), 3);
  IS(called, 1);
  __wrap_pion_mutex_unlock(&g_line.m);
  usleep(10); /* for 2 ns it is kept for that one from everybody, and the clock of macOS goes by the microsecond */
  while (had_here(NULL) == 3) {}
  CHECK(!pthread_join(t[2], NULL));
  for (int i = 0; i < 2; i++) {
    sema_post(&g_halts[i].goes);
    CHECK(!pthread_join(t[i], NULL));
  }
  line_was("201");
  IS(pion_aio_shutdown(io), 0);
}
/* Two were called at a thread that is at something else for long, by somebody elsewhere, and it goes on with the last one first. What that one does behind the lock may take long again. So whoever stands
 * behind them (3) is not called before the first one was there as well, or it would go in front of it each time. */
static void has_it_and_stays(fjob *j) {
  has_it_once(j->nth);
  sema_post(&g_beyond.begun);
  sema_wait(&g_beyond.goes);
}
static void has_it_twice(fjob *j) {
  __wrap_pion_mutex_lock(&g_line.m);
  has_line(j->nth);
  while (pion_aio_test_lock_line(&g_line.m, NULL, NULL) < 2) IS(pion_aio_sleep(j->io, 0), 0);
  __wrap_pion_mutex_unlock(&g_line.m);
  sema_post(&g_beyond.begun);
  sema_wait(&g_beyond.goes);
  has_it_once(j->nth);
}
static void *three_have_it(void *p) {
  fjob *j = p;
  IS(pion_aio_group_enter(j->io), 0);
  for (int i = 0; i < 3; i++) fgo(&j[i]);
  pion_aio_group_exit();
  return NULL;
}
static void test_lock_waves(void) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 1);
  CHECK(io > 0);
  fjob j[3] = {{.f = has_it_twice, .io = io, .nth = 3}, {.f = has_it_and_stays, .io = io, .nth = 1}, {.f = has_it_and_stays, .io = io, .nth = 2}};
  pthread_t t;
  int32_t called;
  line_from(0);
  pion_aio_test_lock_times(1, -1, -1, -1);
  CHECK(!pthread_create(&t, NULL, three_have_it, j));
  sema_wait(&g_beyond.begun);
  UNTIL(had_here(&called) == 2 && called == 2);
  sema_post(&g_beyond.goes); /* now that one wants it again, and gives way to those that were called */
  sema_wait(&g_beyond.begun);
  IS(had_here(&called), 2);
  IS(called, 1);
  sema_post(&g_beyond.goes);
  sema_wait(&g_beyond.begun);
  sema_post(&g_beyond.goes);
  CHECK(!pthread_join(t, NULL));
  line_was(g_line.who[1] == 1 ? "3123" : "3213");
  IS(pion_aio_shutdown(io), 0);
}
/* The first one of those is there and finds the lock taken. It is not passed over for the others that are not there yet: it is called again at once, and counts with those no more. A third one of that thread
 * is passed over (3), but whoever stands behind it and comes from elsewhere is called as soon as before (2). And once the second one was there it is the third one's turn, though the first one is on its way
 * still. */
static void test_lock_waves_in_vain(void) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 1);
  CHECK(io > 0);
  fjob j[4] = {{.f = has_it_and_stays, .io = io}, {.f = has_it_and_stays, .io = io, .nth = 1}, {.f = halts_and_has_it, .io = io, .limit = 1}, {.nth = 2, .limit = 1}};
  pthread_t t[2];
  int32_t called, waits;
  pion_aio_test_beside(1);
  line_from(0);
  pion_aio_test_lock_times(1, -1, -1, AN_HOUR);
  __wrap_pion_mutex_lock(&g_line.m);
  CHECK(!pthread_create(&t[0], NULL, three_have_it, j));
  sema_wait(&g_halts[0].came);
  IS(pion_aio_test_lock_line(&g_line.m, NULL, NULL), 2);
  __wrap_pion_mutex_unlock(&g_line.m);
  UNTIL(had_here(&called) == 2 && called == 2);
  __wrap_pion_mutex_lock(&g_line.m);
  atomic_store(&g_midway.nth, -1);
  pion_aio_test_gap(stops_as_called); /* the second one, behind the third, which has not waited yet */
  sema_post(&g_halts[0].goes);
  sema_wait(&g_midway.came);
  CHECK(!pthread_create(&t[1], NULL, thread_has_it, &j[3]));
  UNTIL(pion_aio_test_lock_line(&g_line.m, &called, NULL) == 4);
  IS(called, 1);
  __wrap_pion_mutex_unlock(&g_line.m);
  IS(pion_aio_test_lock_line(&g_line.m, &called, NULL), 4);
  IS(called, 2);
  usleep(10); /* now it is late, by the clock of macOS as well, which goes by the microsecond */
  waits = had_here(&called);
  IS(waits - called, 1);
  CHECK(!pthread_join(t[1], NULL));
  sema_post(&g_midway.goes);
  sema_wait(&g_beyond.begun);
  IS(had_here(&called), 2);
  IS(called, 2);
  for (int i = 0; i < 2; i++) sema_post(&g_beyond.goes);
  sema_wait(&g_beyond.begun);
  CHECK(!pthread_join(t[0], NULL));
  pion_aio_test_gap(NULL);
  pion_aio_test_beside(0);
  line_was(g_line.who[1] ? g_line.who[2] == 3 ? "2130" : "2103" : g_line.who[2] == 3 ? "2031" : "2013");
  IS(pion_aio_shutdown(io), 0);
}
/* Whoever was called at this very thread is not late: it comes once this task stops, and before that nobody else would come from here either. So nobody else is called, however often this one has the lock
 * meanwhile. */
static void test_lock_here(void) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 1);
  CHECK(io > 0);
  fjob j[2];
  int32_t called;
  line_from(AN_HOUR);
  pion_aio_test_lock_times(1, -1, -1, -1);
  IS(pion_aio_group_enter(io), 0);
  __wrap_pion_mutex_lock(&g_line.m);
  for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = has_it_again, .io = io, .nth = i, .limit = 1}; fgo(&j[i]); }
  IS(pion_aio_sleep(io, 1), 0);
  IS(pion_aio_test_lock_line(&g_line.m, NULL, NULL), 2);
  __wrap_pion_mutex_unlock(&g_line.m);
  for (int i = 0; i < 3; i++) {
    usleep(10); /* so late would be anybody else */
    IS(had_here(&called), 2);
    IS(called, 1);
  }
  pion_aio_group_exit();
  line_was("01");
  IS(pion_aio_shutdown(io), 0);
}
/* As long as a thread is at the same thing nobody comes from there. So once one of its tasks is late whoever lets go of the lock goes past the others, too, to who stands behind them (2). They are not waited for
 * one after the other. And when it went on to something else that is over: whoever is called there then (3) is as little late as anybody else would be. */
static _Atomic int g_lock_round;
static void has_it_in_each(fjob *j) {
  for (int i = 0; i < 2; i++) {
    while (atomic_load(&g_lock_round) < i) IS(pion_aio_sleep(j->io, 0), 0);
    has_it_once(j->nth + 3 * i);
  }
}
static void halts_in_each(fjob *j) {
  for (int i = 0; i < 2; i++) {
    atomic_store(&g_lock_round, i);
    while (pion_aio_test_lock_line(&g_line.m, NULL, NULL) < 2) IS(pion_aio_sleep(j->io, 0), 0);
    halts(0);
    while (!i && pion_aio_test_lock_line(&g_line.m, NULL, NULL)) IS(pion_aio_sleep(j->io, 0), 0);
    if (!i) halts(1);
  }
}
static void test_lock_late_there(void) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 1);
  CHECK(io > 0);
  fjob j[3] = {{.f = has_it_in_each, .io = io}, {.f = has_it_in_each, .io = io, .nth = 1}, {.f = halts_in_each, .io = io}};
  pthread_t t[2];
  line_from(AN_HOUR);
  for (int32_t i = 0, called, waits; i < 2; i++) {
    fjob behind = {.nth = 2 + 3 * i, .limit = 1};
    pion_aio_test_lock_times(i ? AN_HOUR : 20000000, -1, -1, AN_HOUR);
    __wrap_pion_mutex_lock(&g_line.m);
    if (i) sema_post(&g_halts[1].goes);
    else CHECK(!pthread_create(&t[0], NULL, three_have_it, j));
    sema_wait(&g_halts[0].came);
    CHECK(!pthread_create(&t[1], NULL, thread_has_it, &behind));
    UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 3);
    __wrap_pion_mutex_unlock(&g_line.m);
    if (!i) usleep(25000);
    waits = had_here(&called);
    IS(called, i ? 1 : waits);
    if (!i) CHECK(!pthread_join(t[1], NULL)); /* else that one comes last, and only behind this */
    sema_post(&g_halts[0].goes);
    if (!i) sema_wait(&g_halts[1].came);
    else for (int k = 0; k < 2; k++) CHECK(!pthread_join(t[k], NULL));
  }
  line_was(g_line.who[1] ? "210345" : "201345");
  IS(pion_aio_shutdown(io), 0);
}
/* Two were called at a thread that is at something else for long. The first of them to come has the lock, and has it again in the same turn: the other one waits only since then for what this thread does with it.
 * If it counted from when they were called each of them would have to give way at once. */
static void test_lock_again(void) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 1);
  CHECK(io > 0);
  for (int round = 0, again = 0; !again; round++) { /* else the system held it up in between */
    fjob j[3] = {{.f = has_it_again, .io = io, .limit = 2}, {.f = has_it_again, .io = io, .nth = 1, .limit = 2}, {.f = halts_and_has_it, .io = io}};
    pthread_t t;
    int32_t called;
    SAY_WHY(round == 100, "each time whoever came first gave way to the other one\n");
    line_from(AN_HOUR);
    pion_aio_test_lock_times(1, -1, -1, -1);
    __wrap_pion_mutex_lock(&g_line.m);
    CHECK(!pthread_create(&t, NULL, three_have_it, j));
    sema_wait(&g_halts[0].came);
    IS(pion_aio_test_lock_line(&g_line.m, NULL, NULL), 2);
    __wrap_pion_mutex_unlock(&g_line.m);
    UNTIL(had_here(&called) == 2 && called == 2);
    pion_aio_test_fair(20000000, 0); /* nobody gives way any sooner */
    usleep(20000);
    sema_post(&g_halts[0].goes);
    CHECK(!pthread_join(t, NULL));
    IS(g_line.n, 4);
    again = g_line.who[0] == g_line.who[1];
    if (!again) g_line.n = 0;
    line_was(!again ? "" : g_line.who[0] ? "1100" : "0011");
  }
  IS(pion_aio_shutdown(io), 0);
}
/* The first one came in vain, so its turn is next. Then the one behind it comes, late, and looks on for the lock. That does not make it the next one: else whoever lets go of the lock would take it to be on
 * its way and call nobody, and it would find the lock kept for the first one. */
static struct { pthread_t t[2]; _Atomic int on[2]; } g_halting;
static void halts_there(int32_t at) {
  for (int i = 0; i < 2 && !at; i++) {
    if (!atomic_load(&g_halting.on[i]) || pthread_self() != g_halting.t[i]) continue;
    atomic_store(&g_halting.on[i], 0);
    halts(i);
  }
}
static void test_lock_stays(void) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 1);
  CHECK(io > 0);
  fjob more = {.f = computes_there, .io = io}, j[2] = {{.f = has_it_again, .io = io, .limit = 1}, {.f = has_it_again, .io = io, .a = (int64_t)(uintptr_t)&more, .nth = 1, .limit = 1}};
  int32_t called;
  line_from(0);
  pion_aio_test_lock_times(1, 1, 1, -1);
  atomic_store(&g_beyond.tries, 0);
  __wrap_pion_mutex_lock(&g_line.m);
  CHECK(!pthread_create(&g_halting.t[0], NULL, task_has_it, &j[0]));
  UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 1);
  CHECK(!pthread_create(&g_halting.t[1], NULL, task_has_it, &j[1]));
  sema_wait(&g_beyond.begun);
  pion_aio_test_gap(halts_there);
  atomic_store(&g_halting.on[0], 1);
  __wrap_pion_mutex_unlock(&g_line.m);
  sema_wait(&g_halts[0].came);
  UNTIL(had_here(&called) == 2 && called == 2);
  __wrap_pion_mutex_lock(&g_line.m);
  sema_post(&g_halts[0].goes);
  for (called = 2; called != 1; usleep(20)) IS(pion_aio_test_lock_line(&g_line.m, &called, NULL), 2);
  atomic_store(&g_halting.on[1], 1);
  sema_post(&g_beyond.goes);
  sema_wait(&g_halts[1].came); /* it has looked on */
  pion_aio_test_lock_times(AN_HOUR, -1, -1, -1);
  __wrap_pion_mutex_unlock(&g_line.m);
  CHECK(pion_aio_test_lock_line(&g_line.m, &called, NULL) < 2 || called == 2);
  sema_post(&g_halts[1].goes);
  atomic_store(&g_beyond.tries, 2);
  sema_wait(&g_beyond.begun);
  sema_post(&g_beyond.goes);
  for (int i = 0; i < 2; i++) CHECK(!pthread_join(g_halting.t[i], NULL));
  pion_aio_test_gap(NULL);
  line_was(g_line.who[0] ? "10" : "01");
  IS(pion_aio_shutdown(io), 0);
}
/* Whoever was called, comes late and finds the lock taken, at a thread that has more to do, would be as late the next time. So it looks on until it has the lock, which is kept for it from everybody meanwhile
 * (`LOOKS_ON`), and has it without anybody that calls. One that came in time (`CAME_SOON`), or whose thread has nothing else to do (`ALL_ALONE`), waits to be called again. */
enum { LOOKS_ON, CAME_SOON, ALL_ALONE };
static void goes_on_there(fjob *j) { while (!atomic_load(&g_spun.set)) IS(pion_aio_check(j->io), 0); }
static void test_lock_looks_on(int how) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 1);
  CHECK(io > 0);
  pion_aio_test_beside(2);
  for (int vain = 0; !vain;) { /* else it had the lock before this thread could have it again */
    fjob more = {.f = goes_on_there, .io = io}, j = {.f = has_it_again, .io = io, .a = how == ALL_ALONE ? 0 : (int64_t)(uintptr_t)&more, .limit = 1};
    pthread_t t;
    int32_t called = 1, sure = 0;
    line_from(AN_HOUR);
    pion_aio_test_lock_times(how == CAME_SOON ? AN_HOUR : 1, -1, AN_HOUR, -1);
    atomic_store(&g_spun.set, 0);
    __wrap_pion_mutex_lock(&g_line.m);
    CHECK(!pthread_create(&t, NULL, task_has_it, &j));
    UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 1);
    __wrap_pion_mutex_unlock(&g_line.m);
    __wrap_pion_mutex_lock(&g_line.m);
    vain = pion_aio_test_lock_line(&g_line.m, NULL, NULL);
    if (vain && how == LOOKS_ON) {
      UNTIL(pion_aio_test_lock_line(&g_line.m, &called, &sure) == 1 && sure == 2);
      IS(called, 1);
      __real_pion_mutex_unlock(&g_line.m);
      UNTIL(!pion_aio_test_lock_line(&g_line.m, NULL, NULL));
    } else {
      if (vain) UNTIL(pion_aio_test_lock_line(&g_line.m, &called, &sure) == 1 && !called);
      IS(sure, 0);
      __wrap_pion_mutex_unlock(&g_line.m);
    }
    atomic_store(&g_spun.set, 1);
    CHECK(!pthread_join(t, NULL));
    line_was("0");
  }
  pion_aio_test_beside(0);
  IS(pion_aio_shutdown(io), 0);
}
/* But one of the others of its thread may have the lock, which goes on only once this one stops. So then it does not look on. */
static struct { pthread_t of; _Atomic int has, came; } g_comes_by;
static void comes_beside(int32_t at) { if (!at && pthread_self() == g_comes_by.of) atomic_store(&g_comes_by.came, 1); }
static void has_it_beside(fjob *j) {
  if (j->limit) {
    while (!atomic_load(&g_comes_by.has)) IS(pion_aio_check(j->io), 0);
    has_it_again(j);
    return;
  }
  __wrap_pion_mutex_lock(&g_line.m);
  g_comes_by.of = pthread_self();
  atomic_store(&g_comes_by.has, 1);
  goes_on_there(j);
  __wrap_pion_mutex_unlock(&g_line.m);
}
static void test_lock_beside(int64_t io) {
  pion_aio_test_beside(2);
  atomic_store(&g_comes_by.came, 0);
  for (int round = 0; !atomic_load(&g_comes_by.came); round++) { /* else another thread took it along */
    fjob more = {.f = has_it_beside, .io = io, .limit = 1}, j = {.f = has_it_beside, .io = io, .a = (int64_t)(uintptr_t)&more};
    pthread_t t;
    SAY_WHY(round == 300, "each time it came at another thread\n");
    line_from(AN_HOUR);
    pion_aio_test_lock_times(1, -1, AN_HOUR, -1);
    atomic_store(&g_comes_by.has, 0);
    atomic_store(&g_spun.set, 0);
    CHECK(!pthread_create(&t, NULL, task_has_it, &j));
    UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 1);
    pion_aio_test_gap(comes_beside);
    CHECK(pion_aio_test_lock_in_vain(&g_line.m) > 0);
    pion_aio_test_gap(NULL);
    atomic_store(&g_spun.set, 1);
    CHECK(!pthread_join(t, NULL));
    line_was("0");
  }
  pion_aio_test_beside(0);
}
/* For one that came in vain the lock is kept for a time, an hour here, but only once in a while (`FAIR_EACH`), which is not over yet. Until then whoever finds it free has it: a thread without tasks that stands
 * behind that one, and looks for itself (1). */
static void test_lock_unsure(void) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 1);
  CHECK(io > 0);
  fjob j[2] = {{.f = has_it_again, .io = io, .limit = 1}, {.nth = 1, .limit = 1}};
  pthread_t t[2];
  line_from(AN_HOUR);
  pion_aio_test_lock_times(AN_HOUR, AN_HOUR, -1, -1);
  __wrap_pion_mutex_lock(&g_line.m);
  CHECK(!pthread_create(&t[0], NULL, task_has_it, &j[0]));
  UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 1);
  CHECK(pion_aio_test_lock_in_vain(&g_line.m) >= AN_HOUR);
  CHECK(!pthread_create(&t[1], NULL, thread_has_it, &j[1]));
  UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 2);
  __real_pion_mutex_unlock(&g_line.m); /* so nobody is called */
  for (int i = 0; i < 2; i++) CHECK(!pthread_join(t[i], NULL));
  line_was("10");
  IS(pion_aio_shutdown(io), 0);
}
/* Whoever lets go of the lock may not come to call the next one for long (`test_lets_go_of_old`). So `stall_watch` does, once nobody has the lock. But not in a program of one thread: all have the
 * same number there, so that one would find the lock taken by itself. */
static void looks_twice(void) { for (int64_t n = pion_aio_test_locks_seen(); pion_aio_test_locks_seen() < n + 2; usleep(100)) pion_aio_test_look(); }
static _Atomic int g_in_vain;
static void counts_in_vain(int32_t at) { if (!at) atomic_fetch_add(&g_in_vain, 1); } /* one goes back into the line */
static void test_lock_left(void) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 1);
  CHECK(io > 0);
  fjob j = {.f = has_it_again, .io = io, .limit = 1};
  pthread_t t;
  int32_t called;
  line_from(AN_HOUR);
  __wrap_pion_mutex_lock(&g_line.m);
  CHECK(!pthread_create(&t, NULL, task_has_it, &j));
  UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 1);
  atomic_store(&g_in_vain, 0);
  pion_aio_test_gap(counts_in_vain);
  pion_aio_test_fair(AN_HOUR, 1);
  for (int one = 0; one < 2; one++) { /* it is held; it is free, but there is one thread */
    if (one) atomic_store(&g_one_thread, 1);
    if (one) __real_pion_mutex_unlock(&g_line.m);
    looks_twice();
    IS(pion_aio_test_lock_line(&g_line.m, &called, NULL), 1);
    IS(called, 0);
    IS(atomic_load(&g_in_vain), 0);
  }
  pion_aio_test_gap(NULL);
  atomic_store(&g_one_thread, 0);
  CHECK(!pthread_join(t, NULL));
  line_was("0");
  IS(pion_aio_shutdown(io), 0);
}
/* One that came in vain was called again, and is late before the lock is kept for anybody. When the time for that comes it is not kept for this one, which would be for an hour here: whoever stands behind it is
 * called first (1). */
static void goes_on_and_halts(fjob *j) {
  goes_on_there(j);
  halts(0);
}
static void test_lock_late_unsure(void) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 1);
  CHECK(io > 0);
  int32_t called, waits, sure = 1;
  for (int64_t each = 5000000; sure; each *= 2) { /* else that time had come before */
    fjob more = {.f = goes_on_and_halts, .io = io}, j[2] = {{.f = has_it_again, .io = io, .a = (int64_t)(uintptr_t)&more, .limit = 1}, {.nth = 1, .limit = 1}};
    pthread_t t[2];
    line_from(each);
    pion_aio_test_lock_times(AN_HOUR, AN_HOUR, -1, AN_HOUR);
    atomic_store(&g_spun.set, 0);
    __wrap_pion_mutex_lock(&g_line.m);
    CHECK(!pthread_create(&t[0], NULL, task_has_it, &j[0]));
    UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 1);
    CHECK(pion_aio_test_lock_in_vain(&g_line.m) >= AN_HOUR);
    atomic_store(&g_spun.set, 1);
    sema_wait(&g_halts[0].came);
    CHECK(!pthread_create(&t[1], NULL, thread_has_it, &j[1]));
    UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 2);
    pion_aio_test_lock_times(1, -1, -1, AN_HOUR);
    __wrap_pion_mutex_unlock(&g_line.m);
    IS(pion_aio_test_lock_line(&g_line.m, &called, &sure), 2);
    IS(called, 1);
    if (!sure) {
      nap((int)(each / 1000000));
      waits = had_here(&called);
      IS(called, waits);
      CHECK(!pthread_join(t[1], NULL));
    }
    sema_post(&g_halts[0].goes);
    CHECK(!pthread_join(t[0], NULL));
    if (sure) CHECK(!pthread_join(t[1], NULL));
    line_was(sure ? "01" : "10");
  }
  IS(pion_aio_shutdown(io), 0);
}
/* Whoever is called and finds the lock taken again and again has it kept for ever longer: a thread without tasks, for which it was kept already, and a task whose thread has others to go on with, for which
 * it was not. */
static void test_lock_in_vain(int task) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 1);
  CHECK(io > 0);
  fjob more = {.f = goes_on_there, .io = io}, j = {.f = has_it_again, .io = io, .a = (int64_t)(uintptr_t)&more, .limit = 1};
  pthread_t t;
  line_from(AN_HOUR);
  pion_aio_test_lock_times(-1, -1, 0, AN_HOUR);
  atomic_store(&g_spun.set, 0);
  IS(pion_aio_group_enter(io), 0); /* before there are tasks a thread waits for its lock in no line */
  pion_aio_group_exit();
  __wrap_pion_mutex_lock(&g_line.m);
  CHECK(!pthread_create(&t, NULL, task ? task_has_it : thread_has_it, &j));
  UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 1);
  for (int64_t kept = task ? 50000 : 2000000, times = 0; times < 14; times++) {
    IS(pion_aio_test_lock_in_vain(&g_line.m), kept);
    if (kept < 128000000) kept *= 2;
  }
  atomic_store(&g_spun.set, 1);
  __wrap_pion_mutex_unlock(&g_line.m);
  CHECK(!pthread_join(t, NULL));
  line_was("0");
  IS(pion_aio_shutdown(io), 0);
}
/* In the middle of a release a task holds up its thread. So it does not stand in line for a lock: whoever that is kept for may be a task of this very thread, and goes on only behind the release (2). */
static void has_it_amid(void *o) {
  int32_t called, sure;
  (void)o;
  IS(pion_aio_test_lock_line(&g_line.m, &called, &sure), 1);
  CHECK(called && sure);
  has_it_once(1);
  IS(pion_aio_test_lock_line(&g_line.m, NULL, NULL), 1);
}
static void lets_go_behind_it(fjob *j) {
  __wrap_pion_mutex_lock(&g_line.m);
  while (!pion_aio_test_lock_line(&g_line.m, NULL, NULL)) IS(pion_aio_sleep(j->io, 0), 0);
  __wrap_pion_mutex_unlock(&g_line.m);
  pion_rc_dec(pion_alloc(8, 8, has_it_amid));
}
static void test_lock_released(int64_t io) {
  fjob j[2] = {{.f = lets_go_behind_it, .io = io}, {.f = has_it_again, .io = io, .nth = 2, .limit = 1}};
  line_from(0);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) fgo(&j[i]);
  pion_aio_group_exit();
  line_was("12");
}
/* The first of all to wait for a lock may be a thread without tasks. It stands in line, too, and whoever lets go of the lock from then on looks for it. */
static void test_lock_first(int64_t io) {
  fjob j = {.nth = 1, .limit = 1};
  pthread_t t;
  line_from(0);
  pion_aio_test_lock_times(-1, AN_HOUR, -1, -1); /* however late that one comes, it is kept for it */
  pion_aio_test_no_line();
  IS(pion_aio_group_enter(io), 0);
  __wrap_pion_mutex_lock(&g_line.m);
  CHECK(!pthread_create(&t, NULL, thread_has_it, &j));
  UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 1);
  __wrap_pion_mutex_unlock(&g_line.m);
  has_it_once(0);
  pion_aio_group_exit();
  CHECK(!pthread_join(t, NULL));
  line_was("10");
}
/* Two locks, one within the other now and then, for a moment or while others go on, by tasks and by threads. Nothing is lost, and everybody comes to an end. */
enum { LOCK_TASKS = 24, LOCK_THREADS = 3 };
static struct { lock m[2]; _Atomic int64_t had; } g_locks;
static void rests_by_chance(fjob *j, unsigned *x) {
  unsigned how = any(x, 16);
  if (how < 4) works((int)any(x, 40));
  else if (how == 4 && j->io) IS(pion_aio_sleep(j->io, 0), 0);
  else if (how == 5) { if (j->io) IS(pion_aio_sleep(j->io, 1), 0); else usleep(1000); }
}
static void locks_by_chance(fjob *j) {
  unsigned x = (unsigned)j->a;
  for (int i = 0; i < j->limit; i++) {
    int both = !any(&x, 4), at = both ? 0 : (int)any(&x, 2);
    lock *m = &g_locks.m[at];
    int64_t v = __wrap_pion_mutex_lock(m), w = both ? __wrap_pion_mutex_lock(&g_locks.m[1]) : 0;
    rests_by_chance(j, &x);
    if (!any(&x, 16)) __wrap_pion_mutex_set(m, v);
    if (both) __wrap_pion_mutex_set_and_unlock(&g_locks.m[1], w + 1);
    __wrap_pion_mutex_set_and_unlock(m, v + 1);
    atomic_fetch_add(&g_locks.had, 1 + both);
    rests_by_chance(j, &x);
  }
}
static void *locks_beside(void *p) { locks_by_chance(p); return NULL; }
static void test_lock_by_chance(int64_t io) {
  static const int64_t each[] = {0, 500000, AN_HOUR}, times[] = {1, 5000, -1}; /* where all are late at once nobody but who comes in vain has anything kept for it */
  static fjob j[LOCK_TASKS + LOCK_THREADS];
  unsigned x = by_chance();
  for (int round = 0; round < TIMES(12, 6); round++) {
    pthread_t t[LOCK_THREADS];
    int tasks = 2 + (int)any(&x, LOCK_TASKS - 1), threads = (int)any(&x, LOCK_THREADS + 1);
    for (int i = 0; i < 2; i++) g_locks.m[i] = (lock){.mu = PTHREAD_MUTEX_INITIALIZER};
    atomic_store(&g_locks.had, 0);
    pion_aio_test_fair(each[round % 3], 1);
    pion_aio_test_lock_times(times[any(&x, 3)], times[any(&x, 3)], times[any(&x, 3)], times[1 + any(&x, 2)]);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < tasks + threads; i++) {
      j[i] = (fjob){.f = locks_by_chance, .io = i < tasks ? io : 0, .a = any(&x, 1 << 20) + 1, .limit = TIMES(60, 30)};
      if (i < tasks) fgo(&j[i]);
      else CHECK(!pthread_create(&t[i - tasks], NULL, locks_beside, &j[i]));
    }
    pion_aio_group_exit();
    for (int i = 0; i < threads; i++) CHECK(!pthread_join(t[i], NULL));
    IS(g_locks.m[0].v + g_locks.m[1].v, g_locks.had);
    for (int i = 0; i < 2; i++) IS(pion_aio_test_lock_line(&g_locks.m[i], NULL, NULL), 0);
    IS(pion_aio_test_owned(), 0);
    IS(pion_aio_test_kept(), 0);
  }
  pion_aio_test_fair(500000, 1);
  pion_aio_test_lock_times(-1, -1, -1, -1);
}
/* Whoever finds one of the library's own locks taken, here what guards a line, tries it for a moment (`lock_soon`): so it has it as soon as the other one is through, and does not
 * go to sleep for that. When that one `stays` it does, and then waits until the lock is free. Windows does the same by itself, and tells nobody. */
static struct { _Atomic int in, goes, gone; int stays, tried, slept; } g_shut;
static _Thread_local int t_wants_it;
static void finds_it_shut(int32_t sleeps) {
  if (!t_wants_it) return;
  if (sleeps) g_shut.slept++;
  else g_shut.tried++;
  if (g_shut.stays && !sleeps) return;
  atomic_store(&g_shut.goes, 1);
  UNTIL(g_shut.stays || atomic_load(&g_shut.gone));
}
static void stays_in_there(void) {
  atomic_store(&g_shut.in, 1);
#ifdef _WIN32
  usleep(3000);
  atomic_store(&g_shut.goes, 1);
#endif
  UNTIL(atomic_load(&g_shut.goes));
}
static void *shuts_line(void *p) {
  pion_aio_test_with_shard(&g_line.m, stays_in_there);
  atomic_store(&g_shut.gone, 1);
  return p;
}
static void test_lock_shard(int stays) {
  pthread_t t;
  memset(&g_shut, 0, sizeof g_shut);
  g_shut.stays = stays;
  pion_aio_test_finds_taken(finds_it_shut);
  CHECK(!pthread_create(&t, NULL, shuts_line, NULL));
  UNTIL(atomic_load(&g_shut.in));
  t_wants_it = 1;
  IS(pion_aio_test_lock_line(&g_line.m, NULL, NULL), 0);
  t_wants_it = 0;
  CHECK(atomic_load(&g_shut.goes));
  CHECK(!pthread_join(t, NULL));
  pion_aio_test_finds_taken(NULL);
#ifndef _WIN32
  IS(g_shut.slept, stays);
  CHECK(stays ? g_shut.tried >= 4 : g_shut.tried == 1);
#endif
}
static void test_locks(int64_t io) {
  if (g_cores > 1) RUN(test_lock_along(io));
  if (g_cores > 1) RUN(test_lock_beside(io));
  RUN(test_lock_near(io, thread_has_it));
  RUN(test_lock_near(io, thread_sets_it));
  RUN(test_lock_near(io, task_has_it));
  RUN(test_lock_by_chance(io));
}
/* Nobody who can go on waits for longer than 0.3 s while others compute, as long as one turn of each of them takes no more than 0.15 s together: README says so, whatever tasks do. So these are
 * programs by chance, and the clock is that of the test. Up to 40 tasks compute, wait for a lock or for two, tell each other something, or do several of these, again and again. A turn takes
 * anything from 1 us to nearly all of those 0.15 s, and for some that is another time each time, or it changes all of a sudden. When the thread only counted how many had a turn in front of the
 * line, somebody waited for longer than that in 6 of 100 programs, for up to 1.4 s. When whoever was called for a lock went before everybody else it was so in 3 of 100.
 * Each task does what its letters say: `c` compute, `.` let the others go first, `L` and `U` take a lock and let go of it, `M` and `V` the same with another one, `q` ask somebody, `a` wait for the
 * answer, `h` hear what is asked, `r` answer that, `n` tell somebody else, `g` hear that; and what is behind `|` again and again. */
enum { OF_CHANCE = 40, ITS_LOCKS = 5, ITS_CHANS = 3, IN_ALL = 150000 /* us */ };
typedef struct { const char *does; int us, form, lock, other, chan; /* and what became of it: */ int turns; int64_t turn, began, longest, waited; } in_program;
static struct {
  in_program of[OF_CHANCE];
  lock m[ITS_LOCKS];
  int wants[ITS_LOCKS]; /* so many have it or wait for it */
  chan *c[ITS_CHANS][3];
  int lies[ITS_CHANS][3]; /* so much lies in it, or is on its way to somebody */
  int n, over;
  int64_t end;
  unsigned x;
} g_program;
static void has_turn(in_program *me) { /* behind each call: unless it went on at once this is another turn */
  const int64_t turn = pion_aio_test_switches();
  if (turn == me->turn) return;
  const int64_t waited = pion_aio_test_waited();
  if (waited > me->waited) me->waited = waited;
  me->turn = turn;
  me->turns++;
  me->began = pion_aio_test_now(0);
}
static void computes_by_chance(in_program *me) {
  static unsigned *const x = &g_program.x;
  has_it_for(me->form == 0 ? me->us : me->form == 1 ? 1 + (int)any(x, (unsigned)me->us) : me->form == 2 && any(x, 12) ? 1 + me->us / 200 : me->form == 3 && me->turns % 600 < 540 ? 1 : me->us);
  const int64_t took = pion_aio_test_now(0) - me->began;
  if (took > me->longest) me->longest = took;
}
static void leaves_lock(int l) {
  g_program.wants[l]--;
  __wrap_pion_mutex_unlock(&g_program.m[l]);
}
static void does_by_letters(fjob *j) {
  in_program *me = &g_program.of[j->nth];
  const char *const again = strchr(me->does, '|');
  int has[ITS_LOCKS] = {0};
  int64_t v;
  me->turn = -1;
  has_turn(me);
  if (!g_program.end) g_program.end = me->began + INT64_C(1500000000);
  for (const char *at = me->does; pion_aio_test_now(0) < g_program.end; at = at[1] ? at + 1 : again ? again + 1 : me->does) {
    const int takes = *at == 'L' || *at == 'M', l = *at == 'L' || *at == 'U' ? me->lock : me->other;
    const int hears = strchr("hag", *at) != NULL, k = strchr("qh", *at) ? 0 : strchr("ar", *at) ? 1 : 2;
    int *const lies = &g_program.lies[me->chan][k];
    if (pion_aio_test_now(0) > me->began && ((takes && !g_program.wants[l]) || (hears && *lies > 0))) { /* it would go on at once, and compute again in the same turn */
      IS(pion_aio_check(j->io), 0);
      has_turn(me);
    }
    switch (*at) {
    case '|': break;
    case 'c': computes_by_chance(me); break;
    case '.': IS(pion_aio_check(j->io), 0); break;
    case 'L': case 'M': g_program.wants[l]++; __wrap_pion_mutex_lock(&g_program.m[l]); has[l] = 1; break;
    case 'U': case 'V': has[l] = 0; leaves_lock(l); break;
    case 'h': case 'a': case 'g': IS(__wrap_pion_chan_recv(g_program.c[me->chan][k], &v), 1); --*lies; break;
    default: ++*lies; IS(__wrap_pion_chan_send(g_program.c[me->chan][k], 1), 1);
    }
    has_turn(me);
  }
  if (!g_program.over++) /* whoever waits for something need not do so any longer */
    for (int i = 0; i < 3 * ITS_CHANS; i++)
      for (int k = 0; k < g_program.n; k++) IS(__wrap_pion_chan_send(g_program.c[i / 3][i % 3], 1), 1);
  for (int l = 0; l < ITS_LOCKS; l++) if (has[l]) leaves_lock(l);
}
static const char *const g_letters[] = {"c.", "L.|cUL", "L.|cU.L", "L.cU", "L.|cU.c.L", "L.|cU.cL", "LM.cUV", "L.|cnUL", "L.|cUnL", "cn.", /* so far each goes on by itself */ "cqa", "hcr", "gc", "gc.", "hrc"};
enum { BY_ITSELF = 10, SORTS = (int)(sizeof g_letters / sizeof *g_letters) };
static in_program task_by_chance(unsigned *x, int kind, unsigned locks, unsigned chans) {
  const unsigned a = any(x, locks), b = any(x, locks), size = any(x, 3);
  return (in_program){.does = a == b && strchr(g_letters[kind], 'M') ? "L.cU" : g_letters[kind], .us = 1 + (int)any(x, size == 0 ? 90000 : size == 1 ? 2000 : 1u << any(x, 18)), .form = any(x, 3) ? 0 : (int)any(x, 4),
    .lock = (int)(a < b ? a : b), .other = (int)(a < b ? b : a) /* so nobody waits for one that waits for it */, .chan = (int)any(x, chans)};
}
static void program_fits(void) { /* one turn of each takes no more than `IN_ALL` together */
  int64_t all = 0;
  for (int i = 0; i < g_program.n; i++) all += g_program.of[i].us;
  for (int i = 0; i < g_program.n && all > IN_ALL; i++) g_program.of[i].us = 1 + (int)(g_program.of[i].us * (int64_t)(IN_ALL - 100) / all);
}
static void program_by_chance(unsigned x) {
  for (int i = 0; i < 5; i++) any(&x, 2);
  memset(&g_program, 0, sizeof g_program);
  const unsigned locks = 1 + any(&x, ITS_LOCKS), chans = 1 + any(&x, ITS_CHANS), kinds = (1 + any(&x, (1u << SORTS) - 1)) | 1u << any(&x, BY_ITSELF); /* only some of these */
  g_program.n = 3 + (int)any(&x, OF_CHANCE - 2);
  for (int i = 0; i < g_program.n; i++) {
    unsigned kind;
    do kind = any(&x, i ? SORTS : BY_ITSELF); while (!(kinds >> kind & 1));
    g_program.of[i] = task_by_chance(&x, (int)kind, locks, chans);
  }
  program_fits();
  g_program.x = x;
}
static void program_is(const char *of) { /* as `program_shown` writes it down. What is left out is 0 */
  static char does[OF_CHANCE][16];
  memset(&g_program, 0, sizeof g_program);
  g_program.x = 1;
  for (; of; of = strchr(of, ';') ? strchr(of, ';') + 1 : NULL) {
    in_program *p = &g_program.of[g_program.n];
    CHECK(sscanf(of, "%15s %d %d %d %d %d", does[g_program.n], &p->us, &p->form, &p->lock, &p->other, &p->chan) >= 2);
    p->does = does[g_program.n++];
  }
}
static void program_shown(int64_t all, int64_t waited) {
  fprintf(stderr, "one turn of each takes %.1f ms, somebody waited for %.1f:", (double)all / 1e6, (double)waited / 1e6);
  for (int i = 0; i < g_program.n; i++) fprintf(stderr, "%s %s %d %d %d %d %d", i ? ";" : "", g_program.of[i].does, g_program.of[i].us, g_program.of[i].form, g_program.of[i].lock, g_program.of[i].other, g_program.of[i].chan);
  fprintf(stderr, "\n");
}
/* It runs for 1.5 s. How long one turn of each took together; and `waited`: the longest that somebody could go on and did not. */
static int64_t program_runs(int64_t io, int64_t *waited) {
  static fjob j[OF_CHANCE];
  int64_t all = *waited = 0;
  for (int i = 0; i < g_program.n; i++) memset(&g_program.of[i].turns, 0, sizeof(in_program) - offsetof(in_program, turns)); /* what the last run left */
  memset(g_program.wants, 0, sizeof g_program.wants);
  memset(g_program.lies, 0, sizeof g_program.lies);
  g_program.end = g_program.over = 0;
  pion_aio_test_fair(0, 0);
  for (int i = 0; i < ITS_LOCKS; i++) g_program.m[i] = (lock){.mu = PTHREAD_MUTEX_INITIALIZER};
  for (int i = 0; i < 3 * ITS_CHANS; i++) g_program.c[i / 3][i % 3] = CHAN(0);
  for (int i = 0; i < g_program.n; i++) j[i] = (fjob){.f = does_by_letters, .io = io, .nth = i};
  by_that_clock(io, j, g_program.n);
  for (int i = 0; i < 3 * ITS_CHANS; i++) pion_rc_dec(g_program.c[i / 3][i % 3]);
  pion_aio_test_fair(500000, 1);
  for (int i = 0; i < g_program.n; i++) {
    all += g_program.of[i].longest;
    if (g_program.of[i].waited > *waited) *waited = g_program.of[i].waited;
  }
  return all;
}
static void test_waits_by_chance(int64_t io) {
  const int programs = TIMES(400, 80), first = getenv("SEED") ? atoi(getenv("SEED")) : 1;
  int counted = 0, late = 0;
  int64_t most = 0;
  for (int k = first; k < first + programs; k++) {
    int64_t waited;
    program_by_chance((unsigned)k * 2654435761u | 1);
    const int64_t all = program_runs(io, &waited);
    if (all > (int64_t)IN_ALL * 1000) continue; /* somebody never had to stop for a while */
    counted++;
    if (waited > most) most = waited;
    if (waited <= INT64_C(300000000)) continue;
    late++;
    fprintf(stderr, "program %d: ", k);
    program_shown(all, waited);
  }
  if (getenv("SHOW")) fprintf(stderr, "%d programs by chance, %d of them counted: nobody waited for longer than %d us\n", programs, counted, (int)(most / 1000));
  CHECK(counted > programs * 3 / 4);
  IS(late, 0);
}
/* Some that show what a part of the rule is for (`line_turns`): what is behind them is what comes of it without that. `ms`: nobody who can go on waits for longer; `its_ms`: nor does the first one, for that.
 * `turns`: the first one has so many at least. */
static void test_waits_known(int64_t io) {
  static const struct { int ms, its_ms, turns; const char *does; } of[] = {
    {10, 0, 0, "L.|cUL 500; L.|cUL 500; L.|cnUL 500; gc 500; c. 500; c. 500; c. 500; c. 500"}, /* whoever is called for a lock goes before everybody: 1,492 ms */
    {10, 0, 700, "L.|cUL 200; L.|cUL 200; cqa 200; hcr 200; c. 200"}, /* so does whom a message woke, before all that are called: 209 turns */
    {30, 0, 500, "c. 100; L.|cUL 2000; L.|cUL 2000; L.|cUL 2000 0 1; L.|cUL 2000 0 1; L.|cUL 2000 0 2; L.|cUL 2000 0 2; L.|cUL 2000 0 3; L.|cUL 2000 0 3; L.|cUL 2000 0 4; L.|cUL 2000 0 4"}, /* nobody of the
      line goes on behind a long turn of one that was called: 109 turns */
    {200, 0, 0, "c. 70; c. 1000; cqa 148000 0 0 0 1; hcr 1 0 0 0 1; cqa 200; hrc 200"}, /* nothing is owed any more once nobody saw a turn begin: 452 ms, and without a lock */
    {200, 0, 0, "L.|cUL 149811 3 2; L.|cUnL 10 0 2 0 2; gc 2 0 0 0 2; c. 60; cn. 1 0 0 0 2; gc 1 0 0 0 2; c. 1; L.|cU.cL 1 0 2; gc 2; c. 1"}, /* what nobody saw begin is no long turn: 301 ms */
    {250, 0, 0, "c. 8; c. 1; L.|cUL 300; c. 20000; c. 50000; c. 40000; L.|cUL 19000; c. 20000"}, /* `COSTS` is 1: 303 ms */
    {250, 0, 0, "L.|cU.cL 5 0 1; c. 33700; L.|cU.c.L 34000 0 1; L.|cU.c.L 31400 0 1; L.|cU.L 1 0 1; L.|cUL 543 0 1; L.|cUL 16300 0 1; c. 33500"}, /* only a long turn costs anything: 301 ms */
    {250, 0, 0, "L.|cUL 30 1 2; c. 23500; L.|cUL 3970 0 2; L.|cU.cL 500; L.|cUL 120000; c. 2"}, /* a lock that is kept for long goes in front of one that is late: 320 ms */
    {30, 1, 0, "gc 310; cn. 200; c. 5000; c. 5000; c. 5000; cqa 200; hcr 200"}, /* who takes long stands in line each time, though it comes once in a while (`is_rare`): 22 ms */
  };
  for (int k = 0; k < (int)(sizeof of / sizeof *of); k++) {
    int64_t waited;
    program_is(of[k].does);
    const int64_t all = program_runs(io, &waited);
    if (getenv("SHOW")) { fprintf(stderr, "known %d, the first has %d turns and waits for %.1f ms: ", k, g_program.of[0].turns, (double)g_program.of[0].waited / 1e6); program_shown(all, waited); }
    CHECK(all <= (int64_t)IN_ALL * 1000);
    CHECK(waited <= of[k].ms * INT64_C(1000000) && (!of[k].its_ms || g_program.of[0].waited <= of[k].its_ms * INT64_C(1000000)));
    CHECK(g_program.of[0].turns >= of[k].turns);
  }
}
static int64_t worst_runs(int64_t io) { /* how long somebody waited; with more than `IN_ALL` for one turn of each so much less counts */
  int64_t waited;
  g_program.x = 1;
  const int64_t all = program_runs(io, &waited), most = (int64_t)IN_ALL * 1000;
  return all > most ? (int64_t)((double)waited * (double)most / (double)all) : waited;
}
/* WORST="SEED TIMES": looks for the program in which somebody waits longest, since one by chance hardly ever is that. It begins with some tasks by chance and changes a few things of them, again and again: what is no
 * better than before stays, and after a thousand times in vain it begins anew. Run it before you change who goes on next: where 20,000 by chance had shown nothing it found one that broke the rule within
 * 20,000 times. What it prints may be run by itself, as PROGRAM="..", or go into the table above. */
static void test_waits_worst(int64_t io) {
  enum { SOME = 24 };
  static in_program of[OF_CHANCE], worst[OF_CHANCE];
  unsigned x = 1;
  int times = 0, n = 0, worst_n = 0, vain = 0;
  int64_t all, waited, longest = 0, most = 0;
  if (getenv("PROGRAM")) {
    program_is(getenv("PROGRAM"));
    all = program_runs(io, &waited);
    program_shown(all, waited);
  }
  if (!getenv("WORST")) return;
  CHECK(sscanf(getenv("WORST"), "%u %d", &x, &times) == 2 && x);
  for (int k = 0; k < times; k++) {
    if (!n || vain++ > 1000) {
      longest = vain = 0;
      g_program.n = 3 + (int)any(&x, SOME / 2);
      for (int i = 0; i < g_program.n; i++) g_program.of[i] = task_by_chance(&x, (int)any(&x, i ? SORTS : BY_ITSELF), ITS_LOCKS, ITS_CHANS);
    } else {
      memcpy(g_program.of, of, sizeof of);
      g_program.n = n;
      for (int changes = 1 + (int)any(&x, 3); changes--;) {
        const int i = (int)any(&x, (unsigned)g_program.n);
        const in_program one = task_by_chance(&x, (int)any(&x, i ? SORTS : BY_ITSELF), ITS_LOCKS, ITS_CHANS); /* the first one goes on by itself, or all might wait for ever */
        in_program *p = &g_program.of[i];
        switch (any(&x, 10)) {
        case 0: p->does = strchr(one.does, 'M') && p->lock == p->other ? "L.cU" : one.does; break;
        case 1: p->lock = one.lock; p->other = one.other; if (p->lock == p->other && strchr(p->does, 'M')) p->does = "L.cU"; break;
        case 2: p->chan = one.chan; break;
        case 3: p->form = one.form; break;
        case 4: case 5: p->us = one.us; break;
        case 6: case 7: p->us = 1 + (int)(p->us * (int64_t)(500 + any(&x, 1500)) / 1000); break;
        case 8: if (g_program.n < SOME) g_program.of[g_program.n++] = *p; break;
        case 9: if (i && g_program.n > 3) *p = g_program.of[--g_program.n]; break;
        }
      }
    }
    program_fits();
    waited = worst_runs(io);
    if (waited < longest) continue;
    if (waited > longest) vain = 0;
    longest = waited;
    n = g_program.n;
    memcpy(of, g_program.of, sizeof of);
    if (waited > most) { most = waited; worst_n = n; memcpy(worst, of, sizeof of); }
  }
  for (int i = worst_n - 1; i > 0; i--) { /* whoever is not needed for that is left out */
    memcpy(g_program.of, worst, sizeof worst);
    g_program.of[i] = g_program.of[worst_n - 1];
    g_program.n = worst_n - 1;
    if (worst_runs(io) < most - 500000) continue;
    memcpy(worst, g_program.of, sizeof worst);
    worst_n--;
  }
  g_program.n = worst_n;
  g_program.x = 1;
  memcpy(g_program.of, worst, sizeof worst);
  all = program_runs(io, &waited);
  fprintf(stderr, "the worst of %d: ", times);
  program_shown(all, waited);
}
static void test_locks_of_one(int64_t io) {
  RUN(test_lock_by_turns(io, 0, 0));
  RUN(test_lock_by_turns(io, 0, AN_HOUR));
  RUN(test_lock_by_turns(io, AN_HOUR, 0));
  RUN(test_lock_by_turns(io, AN_HOUR, AN_HOUR));
  RUN(test_lock_gives_way(io));
  test_locks_in_line(io);
  if (!TSAN && !g_again && !ON_MAC) {
    RUN(test_lock_shared(io));
    RUN(test_lock_slept(io));
    RUN(test_lock_calls(io, 0, 0));
    RUN(test_lock_calls(io, 0, 2));
    RUN(test_waits_known(io));
    RUN(test_waits_by_chance(io));
    RUN(test_waits_worst(io));
  }
  RUN(test_lock_calls(io, 1, 0));
  RUN(test_lock_calls(io, 1, 2));
  RUN(test_lock_visit(io));
  RUN(test_lock_far());
  RUN(test_lock_not_taken());
  RUN(test_lock_late(LATE_NOT));
  RUN(test_lock_late(LATE_CALLED));
  RUN(test_lock_late(LATE_LOOKS));
  RUN(test_lock_late_first());
  RUN(test_lock_late_again());
  RUN(test_lock_waves());
  RUN(test_lock_waves_in_vain());
  RUN(test_lock_here());
  RUN(test_lock_late_there());
  RUN(test_lock_again());
  RUN(test_lock_stays());
  RUN(test_lock_looks_on(LOOKS_ON));
  RUN(test_lock_looks_on(CAME_SOON));
  RUN(test_lock_looks_on(ALL_ALONE));
  RUN(test_lock_unsure());
  RUN(test_lock_left());
  RUN(test_lock_late_unsure());
  RUN(test_lock_in_vain(0));
  RUN(test_lock_in_vain(1));
  RUN(test_lock_released(io));
  RUN(test_lock_first(io));
  RUN(test_lock_shard(0));
  RUN(test_lock_shard(1));
  test_locks(io);
}
