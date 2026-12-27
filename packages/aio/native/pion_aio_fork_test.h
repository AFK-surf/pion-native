/* What the child of a `fork` can do, and what stays with its parent (`pion_aio_fork.h`). A part of `pion_aio_test.c`, on Linux and
 * macOS; what only a kept ring or an epoll set has is in `pion_aio_rings_test.h`. With ThreadSanitizer such a child may begin no
 * thread, as each group with tasks does (`stall_watch`), nor change from one task to another, since from there on it looks only at
 * some of them: so there the child does what needs neither. */
int32_t pion_aio_test_hold(int32_t kind, _Atomic int32_t *has);
void pion_aio_test_lock_unlisted(void), pion_aio_test_lock_backwards(void);
/* The child ends well, or this test does not. One that stands still ends by its alarm, and one whose only thread ended somewhere else with 0. */
enum { WENT_WELL = 17 };
static void child_does(pid_t child, void (*f)(void)) {
  int how;
  if (!child) {
    alarm(20);
    f();
    _exit(WENT_WELL);
  }
  CHECK(waitpid(child, &how, 0) == child);
  IS(WIFEXITED(how) ? WEXITSTATUS(how) : -how, WENT_WELL);
}
/* The same in a child of the child, before that one does it: Pion's `std/proc` starts what is to outlive the program that way. */
static void (*g_does)(void);
static void twice(void) {
  child_does(forks(), g_does);
  g_does();
}
static void fork_does(void (*first)(void), void (*f)(void)) {
  g_does = f;
  child_does(fork_behind(first), twice);
}

/* ---- Locks that threads share ---- */
enum { FILLS = 1 << 18 };
static void sends_a_lot(fjob *j) {
  char *p = calloc(1, FILLS);
  j->got = pion_aio_send(j->io, j->a, p, FILLS, -1);
  free(p);
}
static void locks_twice(fjob *j) {
  for (int i = 0; i < 2; i++) {
    int64_t v = __wrap_pion_mutex_lock(j->m);
    IS(pion_aio_sleep(j->io, 1), 0);
    __wrap_pion_mutex_set_and_unlock(j->m, v + 1);
  }
}
static void sends_seven(fjob *j) { IS(__wrap_pion_chan_send(j->out, 7), 1); }
/* What needs each of them, with an Io of its own. `cores`: tasks go to so many threads; 0: without any. */
static void needs_all(int32_t cores) {
  enum { EACH = 4 };
  chan *c = CHAN(1);
  int64_t v, io = (pion_aio_open)(cores ? PION_AIO_FIBERS : PION_AIO_SINGLE, 100, cores ? cores : 1), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int raw, few = 1 << 14;
  IS(io < 0 ? io : l < 0 ? l : 0, 0);
  int64_t at = pair(io, l, &raw);
  IS(__wrap_pion_chan_recv_timeout(c, 2, &v), -1); /* a thread that has no tasks sleeps */
  if (cores) {
    lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
    fjob sends[EACH], locks[EACH], aside = {.f = goes_outside, .io = io}, one = {.f = sends_seven, .io = io, .out = c};
    char *into = malloc(EACH * FILLS);
    IS(setsockopt(pion_aio_test_fd(at), SOL_SOCKET, SO_SNDBUF, &few, sizeof few), 0);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < EACH; i++) {
      sends[i] = (fjob){.f = sends_a_lot, .io = io, .a = at, .got = 1}; /* the first one fills the way, and the others get in line behind it */
      locks[i] = (fjob){.f = locks_twice, .io = io, .m = &m};
      fgo(&sends[i]);
      fgo(&locks[i]);
    }
    fgo(&aside);
    fgo(&one);
    IS(__wrap_pion_chan_recv(c, &v), 1);
    IS(v, 7);
    few = 1 << 20;
    IS(setsockopt(pion_aio_test_fd(at), SOL_SOCKET, SO_SNDBUF, &few, sizeof few), 0);
    for (int got = 0, n; got < EACH * FILLS; got += n) {
      while (poll(&(struct pollfd){.fd = raw, .events = POLLIN}, 1, 0) != 1) IS(pion_aio_sleep(io, 0), 0);
      CHECK((n = get(raw, into, (size_t)(EACH * FILLS - got))) > 0);
    }
    pion_aio_group_exit();
    for (int i = 0; i < EACH; i++) IS(sends[i].got, 0);
    IS(m.v, 2 * EACH);
    IS(aside.got, 100);
    free(into);
  }
  char x = 0;
  CHECK(put(raw, "y", 1) == 1);
  IS(pion_aio_recv(io, at, &x, 1, 10000), 1);
  IS(x, 'y');
  hang_up(raw);
  IS(pion_aio_shutdown(io), 0);
  pion_rc_dec(c);
}
#ifdef __SANITIZE_THREAD__
#define IN_CHILD(cores) 0
#else
#define IN_CHILD(cores) (cores)
#endif
static struct { int32_t kind; _Atomic int32_t has; } g_holds;
static void *holds_all(void *p) {
  pion_aio_test_hold(g_holds.kind, &g_holds.has);
  return p;
}
static void child_needs_all(void) {
  int32_t made;
  IS(pion_aio_test_hands(-1, &made), 0); /* the one that rests is not here */
#ifdef __linux__
  IS(pion_aio_test_area_try(), 0); /* with one core only thousands of tasks need that one */
#endif
  needs_all(IN_CHILD(g_holds.kind & 1 ? 3 : 1));
}
/* Another thread has a lock that all share while this one forks, each kind once. In the child, where nobody lets go of it, all that
 * needs it goes on as in the parent. */
static void test_fork_locks(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 10);
  int32_t made, kinds = 0;
  CHECK(io > 0);
#ifdef __APPLE__
  pion_aio_test_words(0); /* as before macOS 14.4: only there somebody needs a bed */
#endif
  needs_all(2);
  for (g_holds.kind = 0; g_holds.kind < 8; g_holds.kind++) {
    if (!pion_aio_test_hold(g_holds.kind, NULL)) continue;
    pthread_t t;
    fjob j = {.f = goes_outside, .io = io};
    IS(pion_aio_group_enter(io), 0);
    fgo(&j);
    pion_aio_group_exit();
    IS(pion_aio_test_hands(-1, &made), 1);
    g_holds.has = 0;
    CHECK(!pthread_create(&t, NULL, holds_all, NULL));
    UNTIL(g_holds.has);
    fork_does(NULL, child_needs_all);
    CHECK(!pthread_join(t, NULL));
    kinds++;
  }
#ifdef __APPLE__
  IS(kinds, 7);
  pion_aio_test_words(1);
#else
  IS(kinds, 6);
#endif
  needs_all(2); /* nor did the parent keep one */
  IS(pion_aio_shutdown(io), 0);
}

/* What runs outside for a task, or for the body of a group, forks. The child goes on with the values it has seen and makes what is
 * missing, although nobody is there who could be asked for it; the parent hears of nothing. */
static uint64_t g_split;
static void own_in_child(void) {
  CHECK(OWN_OF(0, own_plain) == g_split);
  uint64_t v = OWN_OF(1, own_plain);
  CHECK(v != g_split && OWN_OF(1, own_plain) == v);
}
static void forks_outside(void *p) {
  (void)p;
  g_split = OWN_OF(0, own_plain);
  child_does(forks(), own_in_child);
  own_in_child();
}
static void has_child(fjob *j) {
  uint64_t had = OWN_OF(0, own_plain);
  seen s = {.io = j->io};
  go_outside(forks_outside, &s);
  CHECK(g_split == had && OWN_OF(0, own_plain) == had);
}
static void test_fork_own(void) {
  fjob j = {.f = has_child, .io = pion_aio_open(PION_AIO_FIBERS, 10)};
  for (int i = 0; i < 2; i++) {
    IS(pion_aio_group_enter(j.io), 0);
    if (i) fgo(&j);
    else has_child(&j);
    pion_aio_group_exit();
  }
  values_go();
  IS(pion_aio_shutdown(j.io), 0);
}

#if !defined(__SANITIZE_THREAD__)
/* ---- Who waits ---- */
/* Tasks of two threads wait for the same `Mutex`, by turns, and only those of one are in the child: whoever lets go of it there calls
 * the next one that is. */
static struct { lock m; _Atomic int32_t there; int64_t io; fjob here[2]; } g_one;
static void gets_it(fjob *j) {
  __wrap_pion_mutex_lock(&g_one.m);
  j->got = 1;
  __wrap_pion_mutex_unlock(&g_one.m);
}
static void *others_wait(void *p) {
  fjob j[2];
  IS(pion_aio_group_enter(g_one.io), 0);
  for (int i = 0; i < 2; i++) {
    UNTIL(g_one.there == 2 * i + 1);
    j[i] = (fjob){.f = gets_it, .io = g_one.io};
    fgo(&j[i]);
    IS(pion_aio_check(g_one.io), 0);
    g_one.there = 2 * i + 2;
  }
  pion_aio_group_exit();
  IS(j[0].got + j[1].got, 2);
  return p;
}
static void both_get_it(void) {
  __wrap_pion_mutex_unlock(&g_one.m);
  pion_aio_group_exit();
  IS(g_one.here[0].got + g_one.here[1].got, 2);
}
static void test_fork_mutex(void) {
  pthread_t t;
  CHECK((g_one.io = pion_aio_open(PION_AIO_FIBERS, 100)) > 0);
  g_one.m = (lock){.mu = PTHREAD_MUTEX_INITIALIZER};
  g_one.there = 0;
  CHECK(!pthread_create(&t, NULL, others_wait, NULL));
  IS(pion_aio_group_enter(g_one.io), 0);
  __wrap_pion_mutex_lock(&g_one.m);
  for (int i = 0; i < 2; i++) {
    g_one.there = 2 * i + 1;
    UNTIL(g_one.there == 2 * i + 2);
    g_one.here[i] = (fjob){.f = gets_it, .io = g_one.io};
    fgo(&g_one.here[i]);
    IS(pion_aio_check(g_one.io), 0);
    IS(g_one.here[i].got, 0);
  }
  fork_does(NULL, both_get_it);
  both_get_it();
  CHECK(!pthread_join(t, NULL));
  IS(pion_aio_shutdown(g_one.io), 0);
}
#endif

/* ---- What the parent waits for ---- */
/* Something waits for a byte, and behind the `fork` the parent begins one more of these. Then the child tries that too, on a third
 * connection: it is told that it cannot, and the parent misses nothing. With io_uring both would prepare what is next at the same place,
 * in memory that is one and the same in both. */
static struct { int64_t io, l, u, b, c[3]; int raw[3]; fjob j[3]; } g_both;
static void waits_begin(int32_t mode) {
  CHECK((g_both.io = pion_aio_open(mode, 100)) > 0);
  CHECK((g_both.l = pion_aio_listen(g_both.io, "127.0.0.1", 9, 0)) > 0);
  CHECK((g_both.u = pion_aio_udp_open(g_both.io, "127.0.0.1", 9, 0)) > 0);
  for (int i = 0; i < 3; i++) g_both.c[i] = pair(g_both.io, g_both.l, &g_both.raw[i]);
}
static void bytes_come(void) { for (int i = 0; i < 2; i++) CHECK(put(g_both.raw[i], "x", 1) == 1); }
static void waits_end(void) {
  for (int i = 0; i < 3; i++) hang_up(g_both.raw[i]);
  IS(pion_aio_shutdown(g_both.io), 0);
}
#if !defined(__SANITIZE_THREAD__)
static void gets_byte(fjob *j) { char x; j->got = pion_aio_recv(j->io, j->a, &x, 1, 10000); }
static void one_waits(int i) {
  int32_t shown, asks = pion_aio_test_asks(&shown);
  g_both.j[i] = (fjob){.f = gets_byte, .io = g_both.io, .a = g_both.c[i]};
  fgo(&g_both.j[i]);
  IS(pion_aio_check(g_both.io), 0);
  IS(g_both.j[i].got, 0);
  IS(pion_aio_test_asks(&shown), asks); /* so a ring has only prepared it */
}
static void parent_waits(void) { one_waits(1); }
static void child_waits(void) {
  one_waits(2);
  pion_aio_sleep(g_both.io, 1);
}
static void test_fork_tasks(void) {
  waits_begin(PION_AIO_FIBERS);
  IS(pion_aio_group_enter(g_both.io), 0);
  one_waits(0);
  ends_behind(parent_waits, child_waits, SIGABRT, "in the child of a `fork`");
  ends_behind(NULL, child_waits, SIGABRT, NULL);
  bytes_come();
  pion_aio_group_exit();
  for (int i = 0; i < 2; i++) IS(g_both.j[i].got, 1);
  waits_end();
}
/* Another thread has just woken a task here, and is not done with that yet: the child leaves its group all the same. */
static struct { chan *c; _Atomic int32_t rang, forked; } g_rung;
static void stays_at_it(int32_t at) {
  if (at != 15) return;
  g_rung.rang = 1;
  while (!g_rung.forked) poll(NULL, 0, 1);
}
static void *says_seven(void *p) {
  IS(__wrap_pion_chan_send(g_rung.c, 7), 1);
  return p;
}
static void gets_seven(fjob *j) {
  int64_t v;
  IS(__wrap_pion_chan_recv(g_rung.c, &v), 1);
  j->got = v;
}
static void test_fork_told(void) {
  fjob j = {.f = gets_seven, .io = pion_aio_open(PION_AIO_FIBERS, 10)};
  pthread_t t;
  CHECK(j.io > 0);
  g_rung.c = CHAN(1);
  g_rung.rang = g_rung.forked = 0;
  IS(pion_aio_group_enter(j.io), 0);
  fgo(&j);
  IS(pion_aio_sleep(j.io, 1), 0); /* so it waits */
  pion_aio_test_gap(stays_at_it);
  CHECK(!pthread_create(&t, NULL, says_seven, NULL));
  while (!j.got) IS(pion_aio_sleep(j.io, 1), 0);
  UNTIL(g_rung.rang);
  child_does(forks(), pion_aio_group_exit);
  g_rung.forked = 1;
  pion_aio_group_exit();
  CHECK(!pthread_join(t, NULL));
  pion_aio_test_gap(NULL);
  pion_rc_dec(g_rung.c);
  IS(pion_aio_shutdown(j.io), 0);
}
static void test_fork_unlisted(void) { ends_with(pion_aio_test_lock_unlisted, "belongs into `g_shared`"); }
static void test_fork_order(void) { ends_with(pion_aio_test_lock_backwards, "`&g_table_lock` is taken by a thread that has `&g_lines[0]`"); }
#endif
static int64_t one_more(int i) { return pion_aio_batch_submit(g_both.b, PION_AIO_RECV, g_both.c[i], buf_of(g_both.b), 0, -1, 0, i); }
static void parent_submits(void) { CHECK(one_more(1) > 0); }
/* The number of what is gone goes to what is opened next, which stays open when the child closes what it was a part of. */
static void child_submits(void) {
  pion_aio_done d;
  int fd[64], n = 0, had;
  while (n < 64 && (n < 8 || fd[n - 1] < 200)) CHECK((fd[n++] = dup(2)) >= 0);
  IS(one_more(2), -EBADF);
  IS(pion_aio_batch_wait(g_both.b, &d, 1, 10), -EBADF);
  had = count_fds();
  pion_aio_batch_close(g_both.b);
  if (g_mode == PION_AIO_FIBERS) pion_aio_group_exit();
  for (int i = 0; i < 3; i++) pion_aio_close(g_both.io, g_both.c[i]);
  pion_aio_close(g_both.io, g_both.l);
  pion_aio_close(g_both.io, g_both.u);
#ifdef __APPLE__
  IS(count_fds(), had - 5);
#else
  IS(count_fds(), had - 5 - (g_mode == PION_AIO_THREADS)); /* what a thread of the pool waits with */
#endif
  for (int i = 0; i < n; i++) CHECK(fcntl(fd[i], F_GETFD) >= 0);
}
static void test_fork_batch(void) {
  waits_begin(g_mode);
  if (g_mode == PION_AIO_FIBERS) IS(pion_aio_group_enter(g_both.io), 0);
  g_both.b = pion_aio_batch_open(g_both.io, 8, 64);
  int had = count_fds();
  CHECK(one_more(0) > 0);
  if (g_mode == PION_AIO_THREADS) UNTIL(count_fds() == had + 1); /* now a thread of the pool waits, and `child_submits` finds what with */
  fork_does(parent_submits, child_submits);
  bytes_come();
  for (int i = 0; i < 2; i++) IS(one(g_both.b).res, 1);
  pion_aio_batch_close(g_both.b);
  if (g_mode == PION_AIO_FIBERS) pion_aio_group_exit();
  waits_end();
}

#ifdef __linux__
/* The bell of a listener (`is_deaf`) is the parent's: the child would ring it with its own `close`, and it stays rung. */
static int g_had;
static void has_no_bell(void) { IS(count_fds(), g_had - 1); }
static void test_fork_bell(void) {
  pion_aio_test_deaf(1);
  int64_t io = pion_aio_open(PION_AIO_EPOLL, 1);
  CHECK(pion_aio_listen(io, "127.0.0.1", 9, 0) > 0);
  g_had = count_fds();
  child_does(forks(), has_no_bell);
  IS(pion_aio_shutdown(io), 0);
  pion_aio_test_deaf(0);
}
#endif

/* ---- Where nobody reads stderr ----
 * What the library only tells there ends no program with a `SIGPIPE`, and one that has to end does so for its own reason. */
#if !defined(__SANITIZE_THREAD__)
static void told_of(void (*f)(fjob *)) {
  fjob j = {.f = f, .io = pion_aio_open(PION_AIO_FIBERS, 1)};
  IS(pion_aio_group_enter(j.io), 0);
  fgo(&j);
  pion_aio_group_exit();
  IS(j.got, 1);
  IS(pion_aio_shutdown(j.io), 0);
  CHECK(ferror(stderr)); /* so it was told */
}
static void told_of_rounding(void) {
  pion_aio_test_fp_unsaid();
  told_of(forgets);
}
static void holds_up(fjob *j) {
  for (int32_t n = pion_aio_test_stalls(); pion_aio_test_stalls() == n; nap(1)) pion_aio_test_look();
  j->got = 1;
}
static void told_of_stall(void) { told_of(holds_up); }
#if !defined(__SANITIZE_ADDRESS__) /* that one looks at it itself */
#ifdef __APPLE__
#define GUARD_HIT SIGBUS
#else
#define GUARD_HIT SIGSEGV
#endif
static void needs_more(fjob *j) { j->got = goes_deep(3999); }
static void told_of_stack(void) { told_of(needs_more); }
#endif
static void test_told_nobody(void) {
  ends_behind(NULL, told_of_rounding, 0, NULL);
  ends_behind(NULL, told_of_stall, 0, NULL);
#if !defined(__SANITIZE_ADDRESS__)
  ends_behind(NULL, told_of_stack, GUARD_HIT, "a task needs more stack than the 8 MiB it has");
  ends_behind(NULL, told_of_stack, GUARD_HIT, NULL);
#endif
}
#endif

/* ---- At any time ---- */
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__) /* not every version of these lets go of its own locks */
static struct { int64_t io; _Atomic int32_t over; } g_any;
static void *does_all(void *p) {
  for (int32_t cores = 1; !g_any.over; cores ^= 2) needs_all(cores);
  return p;
}
static void needs_one(void) { needs_all(1); }
static void test_fork_any_time(void) {
  pthread_t t[3];
  g_any.over = 0;
  for (int i = 0; i < 3; i++) CHECK(!pthread_create(&t[i], NULL, does_all, NULL));
  for (int i = 0; i < 40; i++) {
    nap(1);
    CHECK(!pthread_mutex_lock(&g_made_lock)); /* the one lock that the tests have for themselves */
    pid_t child = fork();
    CHECK(child >= 0);
    CHECK(!pthread_mutex_unlock(&g_made_lock));
    child_does(child, needs_one);
  }
  g_any.over = 1;
  for (int i = 0; i < 3; i++) CHECK(!pthread_join(t[i], NULL));
}
#endif
static void test_forks(void) {
  RUN(test_fork_locks());
#ifdef __linux__
  RUN(test_fork_bell());
#endif
  RUN(test_fork_own());
#if !defined(__SANITIZE_THREAD__)
  RUN(test_fork_mutex());
  RUN(test_fork_unlisted());
  RUN(test_fork_order());
  RUN(test_fork_tasks());
  RUN(test_told_nobody());
  RUN(test_fork_told());
#endif
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
  RUN(test_fork_any_time());
#endif
}
