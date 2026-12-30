/* What the child of a `fork` can do, and what stays with its parent (`pion_aio_fork.h`). A part of `pion_aio_test.c`, on Linux and
 * macOS; what only a kept ring or an epoll set has is in `pion_aio_rings_test.h`. With ThreadSanitizer such a child may begin no
 * thread, as each group with tasks does and each batch that leaves its ring behind (`stall_watch`), nor change from one task to
 * another, since from there on it looks only at some of them: so there the child does what needs neither. */
int32_t pion_aio_test_hold(int32_t kind, _Atomic int32_t *has), pion_aio_test_look_told(void);
void pion_aio_test_lock_unlisted(void), pion_aio_test_lock_backwards(void), pion_aio_test_lock_says(void);
void pion_aio_test_as_child(int32_t yes);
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

/* The threads that an `Io` has for files and names are not there, and to wait there ends the child (`test_fork_tasks`). So what goes to one of these elsewhere the
 * task does by itself there: a file to open, a write behind one that waited, `sync` and each name, and one to close that was deleted. So does it what a direct file is asked, for which it would wait
 * in the kernel. */
static void files_there(int64_t io) {
  enum { SECTOR = 4096 };
  int32_t len = (int32_t)strlen(g_path), aside = pion_aio_test_asides();
  int64_t f = pion_aio_open_file(io, g_path, len, 0, 1), direct;
  IS(pion_aio_test_asides() - aside, 1);
  direct = pion_aio_open_file(io, g_path, len, 1, 0);
  aside = pion_aio_test_asides();
  uint8_t *p = aligned(SECTOR);
  CHECK(f > 0 && p);
  pion_aio_test_at_once(1, 1); /* a write that is done at once waits for 1 ms and does nothing else, and behind the second one they go to the pool for a while */
  for (int i = 0; pion_aio_test_asides() == aside; i++) {
    SAY_WHY(i == 1000, "no write went to a thread\n");
    IS(pion_aio_write_at(io, f, 0, "y", 1), 0);
  }
  IS(pion_aio_sync(io, f), 0);
  IS(on_path(io, PION_AIO_MAKE_DIR, g_path, "", NULL), -EEXIST);
  IS(pion_aio_test_asides() - aside, 3); /* each would go there */
  IS(pion_aio_read_at(io, f, 0, p, 1), 1);
  CHECK(*p == 'y');
  int had = count_fds();
  if (direct > 0) IS(pion_aio_read_at(io, direct, 0, p, SECTOR), 1); /* not every file system has them */
  IS(count_fds(), had); /* what the kernel would tell of it with is not even opened: here nobody hears of that */
  int late;
  f = to_close(io, io, LARGE_GONE, &late);
  aside = pion_aio_test_asides();
  pion_aio_close_file(io, f);
  IS(pion_aio_test_asides() - aside, 1);
  IS(count_fds(), had);
  aligned_free(p);
}
static int64_t g_parents;
static void files_here(void) { files_there(g_parents); }
static void test_fork_files(void) {
  FILE *f = fopen(g_path, "wb");
  CHECK(f && fputc('x', f) == 'x' && !fclose(f));
  CHECK((g_parents = pion_aio_open(PION_AIO_FIBERS, 10)) > 0);
  IS(pion_aio_group_enter(g_parents), 0);
  fork_does(NULL, files_here);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(g_parents), 0);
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
/* The first one of the line is called, so the lock is free and kept for it. But it is another thread's, as is the next one, a thread without tasks: in the
 * child nobody comes for the lock any more, and nobody lets go of it. The one that is left has it all the same. */
static void here_has_it(void) {
  pion_aio_group_exit();
  IS(g_line.n, 1);
  IS(g_line.who[0], 2);
}
static void nobody_is_left(void) { /* so it is kept for nobody */
  IS(pion_aio_test_lock_line(&g_line.m, NULL, NULL), 0);
  IS(pion_aio_test_kept(), 0);
}
static void test_fork_called(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 100);
  CHECK(io > 0);
  pion_aio_test_beside(1);
  for (int32_t called, sure = 0; sure != 2;) { /* else the thread of the first one had not come to rest yet, and so it is not kept from this one here */
    fjob j[3];
    pthread_t t[2];
    line_from(0);
    pion_aio_test_lock_times(-1, AN_HOUR, -1, -1);
    atomic_store(&g_midway.nth, 0);
    pion_aio_test_gap(stops_as_called);
    __wrap_pion_mutex_lock(&g_line.m);
    for (int i = 0; i < 3; i++) j[i] = (fjob){.f = has_it_again, .io = io, .nth = i, .limit = 1};
    CHECK(!pthread_create(&t[0], NULL, task_has_it, &j[0]));
    UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 1);
    __wrap_pion_mutex_unlock(&g_line.m);
    sema_wait(&g_midway.came);
    pion_aio_test_lock_line(&g_line.m, &called, &sure);
    CHECK(called);
    CHECK(!pthread_create(&t[1], NULL, thread_has_it, &j[1]));
    if (sure == 2) {
      UNTIL(pion_aio_test_lock_line(&g_line.m, NULL, NULL) == 2);
      fork_does(NULL, nobody_is_left);
    } else usleep(1000);
    IS(pion_aio_group_enter(io), 0);
    fgo(&j[2]);
    if (sure == 2) {
      IS(pion_aio_check(io), 0);
      IS(pion_aio_test_lock_line(&g_line.m, NULL, NULL), 3);
      fork_does(NULL, here_has_it);
    }
    sema_post(&g_midway.goes);
    pion_aio_group_exit();
    for (int i = 0; i < 2; i++) CHECK(!pthread_join(t[i], NULL));
    pion_aio_test_gap(NULL);
    if (sure == 2) line_was("012");
  }
  pion_aio_test_beside(0);
  /* A task of this thread was called just before. */
  fjob j = {.f = has_it_again, .io = io, .nth = 2, .limit = 1};
  line_from(0);
  IS(pion_aio_group_enter(io), 0);
  __wrap_pion_mutex_lock(&g_line.m);
  fgo(&j);
  IS(pion_aio_check(io), 0);
  __wrap_pion_mutex_unlock(&g_line.m);
  int32_t called;
  IS(pion_aio_test_lock_line(&g_line.m, &called, NULL), 1);
  CHECK(called);
  fork_does(NULL, here_has_it);
  pion_aio_group_exit();
  line_was("2");
  IS(pion_aio_shutdown(io), 0);
}
/* One was called here and is not there yet (1), so whoever stands behind it was passed over (2). In the child both have the lock, one after the other. */
static void *had_it(void *p) { had_here(NULL); return p; }
static void elsewhere(void) { /* somebody has it for a moment */
  pthread_t t;
  CHECK(!pthread_create(&t, NULL, had_it, NULL) && !pthread_join(t, NULL));
}
static void all_had_it(void) {
  pion_aio_group_exit();
  IS(g_line.n, 3);
  for (int i = 0; i < 3; i++) IS(g_line.who[i], i);
}
static void test_fork_passed(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 100);
  CHECK(io > 0);
  for (int passed = 0; !passed;) { /* else its thread asked the kernel just then, and heard that it was called */
    fjob j[3];
    int32_t called;
    line_from(AN_HOUR);
    pion_aio_test_lock_times(1, -1, -1, AN_HOUR);
    for (int i = 0; i < 3; i++) j[i] = (fjob){.f = has_it_again, .io = io, .nth = i, .limit = 1};
    IS(pion_aio_group_enter(io), 0);
    __wrap_pion_mutex_lock(&g_line.m);
    for (int i = 0; i < 2; i++) fgo(&j[i]);
    IS(pion_aio_check(io), 0);
    IS(pion_aio_test_lock_line(&g_line.m, NULL, NULL), 2);
    __wrap_pion_mutex_unlock(&g_line.m);
    do elsewhere(); while (pion_aio_test_lock_line(&g_line.m, &called, NULL) == 2 && called < 2);
    IS(pion_aio_check(io), 0); /* the first one was called here, and is through with it now */
    __wrap_pion_mutex_lock(&g_line.m);
    fgo(&j[2]);
    IS(pion_aio_check(io), 0);
    passed = !g_line.who[0] && pion_aio_test_lock_line(&g_line.m, &called, NULL) == 2 && called == 1;
    __wrap_pion_mutex_unlock(&g_line.m);
    if (passed) {
      elsewhere();
      IS(pion_aio_test_lock_line(&g_line.m, &called, NULL), 2);
      IS(called, 1);
      fork_does(NULL, all_had_it);
    }
    pion_aio_group_exit();
    line_was(g_line.who[0] ? "102" : "012");
  }
  IS(pion_aio_shutdown(io), 0);
}
/* Whatever has become of the line by then: the thread that forks has the lock, and in the child each of its tasks has it as well, whether it was called before, passed over, or came in vain. */
static _Atomic int g_had_enough;
static void wants_it_on(fjob *j) {
  for (unsigned x = (unsigned)j->a; !atomic_load(&g_had_enough); works((int)any(&x, 20))) {
    __wrap_pion_mutex_lock(&g_line.m);
    works((int)any(&x, 20));
    __wrap_pion_mutex_unlock(&g_line.m);
  }
}
static void *wants_it_there(void *p) { wants_it_on(p); return NULL; }
static void all_here_have_it(void) {
  atomic_store(&g_had_enough, 1);
  __wrap_pion_mutex_unlock(&g_line.m);
  pion_aio_group_exit();
  nobody_is_left();
}
static void test_fork_in_line(void) {
  enum { HERE = 5, THERE = 3, ALL = HERE + THERE + 1 };
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 100);
  CHECK(io > 0);
  fjob j[ALL];
  pthread_t t[THERE];
  unsigned x = by_chance();
  line_from(0);
  atomic_store(&g_had_enough, 0);
  for (int i = 0; i < ALL; i++) j[i] = (fjob){.f = wants_it_on, .io = io, .a = any(&x, 1 << 20) + 1};
  j[HERE].a = (int64_t)(uintptr_t)&j[HERE + 1]; /* two tasks of another thread */
  CHECK(!pthread_create(&t[0], NULL, task_has_it, &j[HERE]));
  for (int i = 1; i < THERE; i++) CHECK(!pthread_create(&t[i], NULL, wants_it_there, &j[HERE + 1 + i]));
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < HERE; i++) fgo(&j[i]);
  for (int round = 0; round < TIMES(20, 6); round++) {
    pion_aio_test_lock_times(any(&x, 2) ? 1 : 5000, any(&x, 2) ? 1 : -1, any(&x, 2) ? 1 : -1, -1); /* so that many are late */
    for (unsigned n = any(&x, 4); n; n--) IS(pion_aio_check(io), 0);
    __wrap_pion_mutex_lock(&g_line.m);
    fork_does(NULL, all_here_have_it);
    __wrap_pion_mutex_unlock(&g_line.m);
  }
  atomic_store(&g_had_enough, 1);
  pion_aio_group_exit();
  for (int i = 0; i < THERE; i++) CHECK(!pthread_join(t[i], NULL));
  line_was("");
  IS(pion_aio_shutdown(io), 0);
}
#endif

/* ---- What the parent waits for ---- */
/* Something waits for a byte, and behind the `fork` the parent begins one more of these. Then the child tries that too, on a third
 * connection: it is told that it cannot, and the parent misses nothing. With io_uring both would prepare what is next at the same place,
 * in memory that is one and the same in both. */
static struct { int64_t io, l, u, b, c[3]; int raw[3], shared; fjob j[3]; } g_both; /* shared: as `test_as_child` has it */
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
static void gets_byte(fjob *j) { char x; j->got = pion_aio_recv(j->io, j->a, &x, 1, -1); } /* it comes once the children are over, whenever that is */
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
static struct { chan *c; int64_t io, got; fjob j; _Atomic int32_t goes, rang, forked; } g_rung;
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
/* It was woken just before, and its thread has not looked yet: in the child nobody rings for that any more. */
static void got_seven(void) {
  pion_aio_group_exit();
  IS(g_rung.got, 7);
}
static void gets_seven_there(fjob *j) {
  gets_seven(j);
  g_rung.got = j->got;
}
static void test_fork_woken(void) {
  fjob j = {.f = gets_seven_there, .io = pion_aio_open(PION_AIO_FIBERS, 10)};
  pthread_t t;
  CHECK(j.io > 0);
  g_rung.c = CHAN(1);
  g_rung.got = 0;
  IS(pion_aio_group_enter(j.io), 0);
  fgo(&j);
  while (pion_aio_test_ready() > 0) IS(pion_aio_check(j.io), 0); /* until it waits */
  CHECK(!pthread_create(&t, NULL, says_seven, NULL) && !pthread_join(t, NULL));
  fork_does(NULL, got_seven);
  got_seven();
  pion_rc_dec(g_rung.c);
  IS(pion_aio_shutdown(j.io), 0);
}
/* What another thread does for a task here while this one forks comes too late for the child: a file is not open there, and its number may be that of one of the child's own. So there the task
 * waits on, as if nobody had woken it, and in the parent it goes on. */
int32_t pion_aio_test_posted(void);
static void others_go_on(void) { /* until that task is woken */
  IS(pion_aio_test_posted(), 0);
  g_rung.goes = 1;
  UNTIL(pion_aio_test_posted());
}
static void opens_amid(int32_t at) { /* a thread of the pool */
  if (at == 36) UNTIL(g_rung.goes);
}
static void *says_seven_amid(void *p) {
  UNTIL(g_rung.goes);
  return says_seven(p);
}
static void opens_there(fjob *j) {
  g_rung.got = pion_aio_open_file(j->io, g_path, (int32_t)strlen(g_path), 0, 1);
  pion_aio_close(j->io, g_rung.got);
}
static void waits_on(void) {
  for (int i = 0; i < 100; i++) IS(pion_aio_check(g_rung.io), 0);
  IS(g_rung.got, 0);
}
static void forks_amid(fjob *j) { /* `a`: what the other one waits for is a file, not a value */
  pthread_t t;
  IS(pion_aio_sleep(j->io, 1), 0); /* so that one waits */
  if (!j->a) CHECK(!pthread_create(&t, NULL, says_seven_amid, NULL));
  IS(pion_aio_test_alone(), 0);
  g_amid_fork = others_go_on;
  pid_t child = forks();
  g_amid_fork = NULL;
  child_does(child, waits_on);
  if (!j->a) CHECK(!pthread_join(t, NULL));
}
static void test_fork_amid(void) {
  pion_aio_test_takes(0); /* else the other one may be at another thread by then */
  pion_aio_test_gap(opens_amid);
  for (int i = 0; i < 4; i++) {
    fjob j = {.f = forks_amid, .io = pion_aio_open(i < 2 ? PION_AIO_FIBERS : PION_AIO_AUTO, 10), .a = i % 2};
    CHECK(j.io > 0);
    g_rung.c = CHAN(1);
    g_rung.io = j.io;
    g_rung.got = 0;
    g_rung.goes = 0;
    g_rung.j = (fjob){.f = j.a ? opens_there : gets_seven_there, .io = j.io};
    IS(pion_aio_group_enter(j.io), 0);
    fgo(&g_rung.j);
    fgo(&j);
    pion_aio_group_exit();
    CHECK(j.a ? g_rung.got > 0 : g_rung.got == 7);
    pion_rc_dec(g_rung.c);
    IS(pion_aio_shutdown(j.io), 0);
  }
  pion_aio_test_gap(NULL);
  pion_aio_test_takes(1);
}
/* The first time that a thread asks the kernel there ends the child (`test_fork_tasks`). So no look does, however many calls it makes that never wait. Nor does it count
 * there that its turns take long, when each look would ask (`stall_watch`): neither what it was told before the `fork`, nor does the child's own `stall_watch` tell it so,
 * however long it is at one thing. But what a thread of the child tells it, it hears as it looks. */
static void *begins_group(void *p) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 10);
  IS(pion_aio_group_enter(io), 0);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
  return p;
}
static void says_seven_here(void) {
  pthread_t t;
  for (int i = 0; i < 100; i++) IS(pion_aio_check(g_rung.io), 0);
  CHECK(!pthread_create(&t, NULL, says_seven, NULL));
  while (!g_rung.j.got) IS(pion_aio_check(g_rung.io), 0);
  CHECK(!pthread_join(t, NULL));
  pion_aio_group_exit();
}
static void says_seven_late(void) {
  int64_t seen[SOON] = {0};
  pthread_t t;
  for (int i = 0; i < 8; i++) IS(pion_aio_check(g_rung.io), 0);
  CHECK(!pthread_create(&t, NULL, begins_group, NULL) && !pthread_join(t, NULL)); /* from here on somebody watches */
  pion_aio_test_soon(NULL);
  UNTIL((pion_aio_test_soon(seen), seen[NAPS]) > 4);
  IS(pion_aio_test_look_told(), 1); /* it was looked at, and that is all */
  says_seven_here();
}
static void test_fork_long(void) {
  int64_t io = g_rung.io = pion_aio_open(PION_AIO_FIBERS, 10);
  CHECK(io > 0);
  g_rung.j = (fjob){.f = gets_seven, .io = io};
  g_rung.c = CHAN(1);
  IS(pion_aio_group_enter(io), 0);
  fgo(&g_rung.j);
  while (pion_aio_test_ready() > 0) IS(pion_aio_check(io), 0); /* until it waits */
  UNTIL(pion_aio_test_look_told() == 2);
  fork_does(NULL, says_seven_late);
  says_seven_here();
  IS(g_rung.j.got, 7);
  pion_rc_dec(g_rung.c);
  IS(pion_aio_shutdown(io), 0);
}
/* Nor is one measured there that took long the last time and goes on out of a ring (`turn_begins`), since its thread asks the kernel for that as well: `asks` times. */
static void one_goes_on(int32_t asks) {
  pion_aio_test_long(0);
  IS(__wrap_pion_chan_send(g_rung.c, 7), 1);
  for (int i = 0; i < 3; i++) IS(pion_aio_check(g_rung.io), 0); /* it has its turn, and there are two more looks */
  int32_t asked = pion_aio_test_long(0);
  CHECK(asks ? asked >= asks : !asked); /* `stall_watch` may tell it so in between */
  pion_aio_group_exit();
}
static void one_goes_on_unasked(void) { one_goes_on(0); }
static void test_fork_took_long(void) {
  fjob j = {.f = gets_seven, .io = g_rung.io = (pion_aio_open)(PION_AIO_FIBERS, 10, 2)};
  CHECK(j.io > 0);
  g_rung.c = CHAN(1);
  pion_aio_test_threads_left(0); /* nobody else is there to take it */
  IS(pion_aio_group_enter(j.io), 0);
  pion_aio_test_quick(0); /* whom somebody wakes lies in the ring */
  fgo(&j);
  pion_aio_test_tick(1000000); /* for each turn */
  pion_aio_test_long(1);
  for (int i = 0; i < 3; i++) IS(pion_aio_check(j.io), 0); /* until it waits */
  pion_aio_test_tick(0);
  fork_does(NULL, one_goes_on_unasked);
  one_goes_on(1);
  IS(j.got, 7);
  pion_aio_test_threads_left(-1);
  pion_rc_dec(g_rung.c);
  IS(pion_aio_shutdown(j.io), 0);
}
/* Nor does a thread with several cores ask there where it looks whom it could give away (`sched_share`). Here that is with its next turn, since the last round took 100 ms
 * (`LAP_MOST`), and without a ring it would ask then, as somebody waits for a byte (`ask_rests`). None can be hired, so all stay at it. */
static void answers_seven(fjob *j) {
  for (int64_t v = 1; v;) {
    IS(__wrap_pion_chan_recv(j->in, &v), 1);
    IS(__wrap_pion_chan_send(j->out, 7), 1);
  }
}
static void one_answer(int64_t v) {
  IS(__wrap_pion_chan_send(g_talk[0], v), 1);
  IS(__wrap_pion_chan_recv(g_talk[1], &v), 1);
  IS(v, 7);
}
static void child_talks(void) { one_answer(1); }
static void test_fork_apart(void) {
  for (int i = 0; i < 2; i++) g_talk[i] = CHAN(1);
  g_cores = 4;
  waits_begin(PION_AIO_FIBERS);
  g_cores = 1;
  fjob j = {.f = answers_seven, .io = g_both.io, .in = g_talk[0], .out = g_talk[1]};
  pion_aio_test_threads_left(0);
  IS(pion_aio_group_enter(g_both.io), 0);
  one_waits(0);
  while (pion_aio_test_ready() > 0) IS(pion_aio_check(g_both.io), 0);
  pion_aio_test_lap(-1, NULL); /* a round begins with the next turn */
  UNTIL(pion_aio_test_look_told() == 2);
  fgo(&j);
  one_answer(1);
  nap(100);
  UNTIL(pion_aio_test_look_told() == 2);
  fork_does(NULL, child_talks);
  one_answer(0);
  bytes_come();
  pion_aio_group_exit();
  pion_aio_test_threads_left(-1);
  IS(g_both.j[0].got, 1);
  for (int i = 0; i < 2; i++) pion_rc_dec(g_talk[i]);
  waits_end();
}
static void test_fork_unlisted(void) { ends_with(pion_aio_test_lock_unlisted, "belongs into `g_shared`"); }
static void test_fork_order(void) { ends_with(pion_aio_test_lock_backwards, "`&g_table_lock` is taken by a thread that has `&g_lines[0]`"); }
static void test_fork_says(void) { ends_with(pion_aio_test_lock_says, "something is said by a thread that has `&g_table_lock`"); }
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
  IS(count_fds(), had - 5 - (g_mode == PION_AIO_THREADS || (g_both.shared && has_ring()))); /* what the parent waits with there */
#endif
  for (int i = 0; i < n; i++) CHECK(fcntl(fd[i], F_GETFD) >= 0);
}
static void test_fork_batch(void) {
  waits_begin(g_mode);
  if (g_mode == PION_AIO_FIBERS) IS(pion_aio_group_enter(g_both.io), 0);
  g_both.b = pion_aio_batch_open(g_both.io, 8, 64);
  int had = count_fds();
  CHECK(one_more(0) > 0);
  /* So that `child_submits` finds what it waits with: a thread of the pool begins with that now, and a ring has tried it first. */
  if (g_mode == PION_AIO_THREADS) UNTIL(count_fds() == had + 1 + g_both.shared);
  if (g_both.shared && has_ring()) IS(pion_aio_batch_wait(g_both.b, &(pion_aio_done){0}, 1, 1), 0);
  fork_does(parent_submits, child_submits);
  bytes_come();
  for (int i = 0; i < 2; i++) IS(one(g_both.b).res, 1);
  pion_aio_batch_close(g_both.b);
  if (g_mode == PION_AIO_FIBERS) pion_aio_group_exit();
  waits_end();
}

/* ---- What both have open ----
 * A socket from before the `fork` is one and the same in both. What the child closes is its own descriptor, whoever waits there:
 * those who do so in the child are told, and the parent and the peers notice nothing. Once the parent has closed it, too, the peer
 * hears of that, however long the child goes on, and one of its own. */
enum { DOOR, GETS, STANDS, FULL, MAIL, OURS }; /* a listener, two that something comes to, one with no room to send, datagrams */
/* Its peer reads nothing, so nothing goes there. For TCP that would hold for 200 ms: then it asks whether there is room by now. */
static int64_t stands_full(int64_t io, int64_t l, int *raw) {
  int two[2], small = 1 << 14;
  int64_t c = pair(io, l, raw);
  hang_up(*raw);
  CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, two) && dup2(two[0], pion_aio_test_fd(c)) >= 0);
  hang_up(two[0]);
  no_wait(pion_aio_test_fd(c));
  IS(setsockopt(pion_aio_test_fd(c), SOL_SOCKET, SO_SNDBUF, &small, sizeof small), 0);
  *raw = two[1];
  return c;
}
/* Who waits there: other threads (with `Fibers` tasks of another one), tasks of the one that forks, or a batch of it. SHUTS: nobody
 * does, and the child ends the whole Io. */
enum { NOBODY, BY_CALLS, AS_TASKS, IN_BATCH, SHUTS };
#define AWAITED INT64_MIN
typedef struct { int how; pthread_t t[OURS]; fjob j[OURS]; int64_t b; } waiting;
static struct { int64_t io, h[OURS]; int raw[OURS], parent, child; waiting w; _Atomic int32_t there; } g_ours;
static void waits_at(fjob *j) {
  char x;
  int64_t who[5];
  atomic_fetch_add(&g_ours.there, 1);
  if (j->nth == FULL) sends_a_lot(j);
  else if (j->nth == DOOR) j->got = pion_aio_accept(j->io, j->a, -1);
  else j->got = j->nth == MAIL ? pion_aio_receive_from(j->io, j->a, &x, 1, who, -1) : pion_aio_recv(j->io, j->a, &x, 1, -1);
}
static void *waits_alone(void *p) {
  waits_at(p);
  return p;
}
static void *wait_as_tasks(void *p) {
  waiting *w = p;
  IS(pion_aio_group_enter(g_ours.io), 0);
  for (int i = 0; i < OURS; i++) if (w->j[i].f) fgo(&w->j[i]);
  pion_aio_group_exit();
  return p;
}
static void settled(const waiting *w) { /* whoever still can has gone on */
  if (w->how == AS_TASKS) IS(pion_aio_sleep(g_ours.io, 1), 0);
  else while (!others_sleep()) usleep(50);
}
/* `but`: nobody waits there; -1: at all of them. */
static void begin_there(waiting *w, int how, int but) {
  static const int does[] = {PION_AIO_ACCEPT, PION_AIO_RECV, PION_AIO_RECV_ALL, PION_AIO_SEND};
  int n = 0, tasks = g_mode == PION_AIO_FIBERS;
  *w = (waiting){.how = how};
  g_ours.there = 0;
  if (tasks && how != BY_CALLS) IS(pion_aio_group_enter(g_ours.io), 0);
  if (how == IN_BATCH) {
    pion_aio_done d;
    CHECK((w->b = pion_aio_batch_open(g_ours.io, 8, FILLS)) > 0);
    int had = count_fds();
    for (int i = 0; i < MAIL; i++) if (i != but) { sub(w->b, does[i], g_ours.h[i], i); n++; }
    /* A thread of the pool does each, and may be late: it is there once it has what it waits with, and the child's its bell. */
    if (g_mode == PION_AIO_THREADS) UNTIL(count_fds() == had + (w == &g_ours.w ? n : 2 * n));
    IS(pion_aio_batch_wait(w->b, &d, 1, 1), 0);
    return;
  }
  for (int i = 0; i < OURS; i++) {
    if (i == but) continue;
    w->j[i] = (fjob){.f = waits_at, .io = g_ours.io, .a = g_ours.h[i], .nth = i, .got = AWAITED};
    n++;
    if (how == AS_TASKS) fgo(&w->j[i]);
    else if (!tasks) CHECK(!pthread_create(&w->t[i], NULL, waits_alone, &w->j[i]));
  }
  if (tasks && how == BY_CALLS) CHECK(!pthread_create(&w->t[0], NULL, wait_as_tasks, w));
  while (g_ours.there < n) if (how == AS_TASKS) IS(pion_aio_sleep(g_ours.io, 0), 0); else usleep(50);
  settled(w);
}
static void end_there(waiting *w, int but) {
  int tasks = g_mode == PION_AIO_FIBERS;
  if (w->how == IN_BATCH) pion_aio_batch_close(w->b);
  for (int i = 0; w->how == BY_CALLS && i < (tasks ? 1 : OURS); i++) if (tasks || i != but) CHECK(!pthread_join(w->t[i], NULL));
  if (tasks && w->how != BY_CALLS) pion_aio_group_exit();
}
/* Nobody was told of anything. */
static void still_there(waiting *w, int but) {
  pion_aio_done d;
  if (w->how == IN_BATCH) { IS(pion_aio_batch_wait(w->b, &d, 1, 1), 0); return; }
  settled(w);
  for (int i = 0; i < OURS; i++) if (i != but) IS(w->j[i].got, AWAITED);
}
static void told_closed(waiting *w, int but) {
  for (int n = but < 0 ? MAIL : MAIL - 1; w->how == IN_BATCH && n; n--) IS(one(w->b).res, PION_AIO_E_CLOSED);
  end_there(w, but);
  for (int i = 0; w->how != IN_BATCH && i < OURS; i++) if (i != but) IS(w->j[i].got, PION_AIO_E_CLOSED);
}
/* A child that has done `f` says so, and stays until it may go. */
typedef struct { pid_t pid; int go; } stayer;
static void goes_now(stayer s) {
  close(s.go);
  child_does(s.pid, NULL);
}
static stayer g_its; /* what the child has of that kind */
static stayer does_and_stays(void (*f)(void)) {
  int said[2], go[2];
  char x = 0;
  CHECK(!pipe(said) && !pipe(go));
  pid_t child = forks();
  if (!child) {
    alarm(20);
    close(go[1]);
    g_its = (stayer){0};
    f();
    CHECK(write(said[1], "x", 1) == 1);
    IS(read(go[0], &x, 1), 0);
    if (g_its.pid) goes_now(g_its);
    _exit(WENT_WELL);
  }
  close(said[1]);
  close(go[0]);
  IS(read(said[0], &x, 1), 1);
  close(said[0]);
  return (stayer){child, go[1]};
}
static void close_ours(void) { for (int i = 0; i < OURS; i++) pion_aio_close(g_ours.io, g_ours.h[i]); }
static void child_closes(void) {
  waiting w = {0};
  int had = count_fds(), but = g_ours.parent == NOBODY ? -1 : FULL, waits = g_ours.child != NOBODY && g_ours.child != SHUTS;
  if (waits) begin_there(&w, g_ours.child, but);
  g_its = does_and_stays(close_ours);
  if (waits) still_there(&w, but);
  if (g_ours.child == SHUTS) IS(pion_aio_shutdown(g_ours.io), 0);
  else close_ours();
  if (waits) told_closed(&w, but);
  if (g_ours.parent == IN_BATCH) end_there(&g_ours.w, -1);
  /* Where others were, the number stays taken, and the bell of those who waited there. */
  int left = !waits ? 0 : g_ours.child == IN_BATCH ? MAIL - 1 : OURS - 1;
  if (g_ours.parent == NOBODY || g_ours.parent == IN_BATCH) left = -OURS;
#ifndef __APPLE__
  if (g_ours.parent == IN_BATCH && g_mode == PION_AIO_THREADS) left -= MAIL; /* what each thread of the pool waits with */
#endif
  IS(count_fds(), had + 1 + left); /* 1: `g_its` */
  if (!waits) return;
  /* What it opens itself is its own, though it gets the place of one of these: nobody needs one more bell to wait there. */
  int64_t l = pion_aio_listen(g_ours.io, "127.0.0.1", 9, 0);
  had = count_fds();
  IS(pion_aio_accept(g_ours.io, l, 1), PION_AIO_E_TIMED_OUT);
  IS(count_fds(), had);
  pion_aio_close(g_ours.io, l);
}
/* All that they wait for comes. */
static void comes_there(waiting *w) {
  int raw = raw_to(pion_aio_port(g_ours.io, g_ours.h[DOOR])), n, left = w->how == IN_BATCH ? MAIL : OURS;
  int64_t at[4], got[OURS] = {[MAIL] = 1};
  char x[4096];
  pion_aio_done d;
  IS(pion_aio_addr(g_ours.io, g_ours.h[MAIL], 0, at), 0);
  for (int i = GETS; i <= FULL; i++) no_wait(g_ours.raw[i]);
  for (int i = GETS; i <= STANDS; i++) {
    CHECK(get(g_ours.raw[i], x, 1) < 0 && would_block()); /* the peer reads no end */
    CHECK(put(g_ours.raw[i], "x", 1) == 1);
  }
  while (left) {
    while ((n = get(g_ours.raw[FULL], x, sizeof x)) > 0) {}
    CHECK(n < 0 && would_block());
    if (w->how == IN_BATCH) {
      if (pion_aio_batch_wait(w->b, &d, 1, 1) != 1) continue;
      got[d.tag] = d.made ? d.made : d.res;
      left--;
    } else {
      IS(pion_aio_send_to(g_ours.io, g_ours.h[MAIL], "x", 1, at, 5000), 0); /* one may get lost */
      if (w->how == AS_TASKS) IS(pion_aio_sleep(g_ours.io, 1), 0);
      else poll(&(struct pollfd){.fd = g_ours.raw[FULL], .events = POLLIN}, 1, 1);
      left = 0;
      for (int i = 0; i < OURS; i++) left += (got[i] = w->j[i].got) == AWAITED;
    }
  }
  CHECK(got[DOOR] > 0);
  for (int i = GETS; i < OURS; i++) IS(got[i], i != FULL);
  end_there(w, -1);
  pion_aio_close(g_ours.io, got[DOOR]);
  hang_up(raw);
}
static void reads_end(int raw) {
  char x[4096];
  for (int n = 1; n;) {
    IS(poll(&(struct pollfd){.fd = raw, .events = POLLIN}, 1, -1), 1);
    CHECK((n = get(raw, x, sizeof x)) >= 0);
  }
}
static void both_have(int parent, int child) {
  g_ours.parent = parent;
  g_ours.child = child;
  g_ours.io = io_open(100);
  CHECK((g_ours.h[DOOR] = pion_aio_listen(g_ours.io, "127.0.0.1", 9, 0)) > 0);
  CHECK((g_ours.h[MAIL] = pion_aio_udp_open(g_ours.io, "127.0.0.1", 9, 0)) > 0);
  for (int i = GETS; i <= FULL; i++) g_ours.h[i] = (i == FULL ? stands_full : pair)(g_ours.io, g_ours.h[DOOR], &g_ours.raw[i]);
  if (parent != NOBODY) begin_there(&g_ours.w, parent, -1);
  stayer s = does_and_stays(child_closes);
  if (parent == NOBODY) begin_there(&g_ours.w, BY_CALLS, -1);
  comes_there(&g_ours.w);
  close_ours();
  for (int i = GETS; i <= FULL; i++) {
    reads_end(g_ours.raw[i]);
    hang_up(g_ours.raw[i]);
  }
  goes_now(s);
  IS(pion_aio_shutdown(g_ours.io), 0);
}
/* A `fork` takes a Mac of CI 0.03 s with AddressSanitizer and 0.2 s with ThreadSanitizer, even while the program is small. And with
 * the latter nobody can wait in the child. */
#ifdef __SANITIZE_THREAD__
#define FORKS(all, some) 1
#else
#define FORKS(all, some) TIMES(all, some)
#endif
static void test_fork_open(void) {
  int its = g_mode == PION_AIO_FIBERS ? AS_TASKS : BY_CALLS;
  /* Who waits in the parent, and who in the child. A `shutdown` there waits for ever for the tasks that others have. */
  const int cases[][2] = {
    {its, NOBODY}, {BY_CALLS, its}, {BY_CALLS, IN_BATCH}, {IN_BATCH, NOBODY},
    {NOBODY, its}, {NOBODY, IN_BATCH}, {NOBODY, SHUTS}, {BY_CALLS, its == BY_CALLS ? SHUTS : NOBODY},
  };
  for (int i = 0; i < FORKS(8, 4); i++) both_have(cases[i][0], cases[i][1]);
}
/* A client that comes just as the child closes the listener is handed out all the same: it is not sent away, for the parent goes on
 * listening. */
static int g_by_batch;
static void gets_client(void) {
  char x = 0;
  pion_aio_test_on_client(then_close);
  int64_t c = take_client(g_at.io, g_by_batch);
  IS(pion_aio_is_open(g_at.l), 0);
  CHECK(c > 0);
  IS(pion_aio_recv(g_at.io, c, &x, 1, -1), 1);
  IS(x, 'x');
}
static void test_fork_client(void) {
  g_at.io = io_open(4);
  CHECK((g_at.l = pion_aio_listen(g_at.io, "127.0.0.1", 9, 0)) > 0);
  for (g_by_batch = 0; g_by_batch < FORKS(2, 2); g_by_batch++) {
    int raw = raw_to(pion_aio_port(g_at.io, g_at.l));
    CHECK(put(raw, "x", 1) == 1);
    child_does(forks(), gets_client);
    hang_up(raw);
  }
  IS(pion_aio_shutdown(g_at.io), 0);
}
static int is_socket(int fd) {
  int kind;
  socklen_t n = sizeof kind;
  return !getsockopt(fd, SOL_SOCKET, SO_TYPE, &kind, &n);
}
/* What the parent is just closing is over in the child as well: the last one who uses it is not there to do that. */
static struct { int64_t io, l; int fd; _Atomic int32_t at, on; } g_late;
static int32_t is_held_up(void) {
  g_late.at = 1;
  while (!g_late.on) poll(NULL, 0, 1);
  return 0;
}
static void *comes_too_late(void *p) {
  IS(pion_aio_accept(g_late.io, g_late.l, -1), PION_AIO_E_CLOSED);
  return p;
}
static void is_gone_here(void) { CHECK(!is_socket(g_late.fd)); }
static void test_fork_closing(void) {
  pthread_t t;
  CHECK((g_late.io = pion_aio_open(PION_AIO_FIBERS, 10)) > 0);
  CHECK((g_late.l = pion_aio_listen(g_late.io, "127.0.0.1", 9, 0)) > 0);
  int raw = raw_to(pion_aio_port(g_late.io, g_late.l));
  g_late.fd = pion_aio_test_fd(g_late.l);
  g_late.at = g_late.on = 0;
  pion_aio_test_on_client(is_held_up);
  CHECK(!pthread_create(&t, NULL, comes_too_late, NULL));
  UNTIL(g_late.at);
  pion_aio_close(g_late.io, g_late.l);
  fork_does(NULL, is_gone_here);
  CHECK(is_socket(g_late.fd));
  g_late.on = 1;
  CHECK(!pthread_join(t, NULL));
  hang_up(raw);
  IS(pion_aio_shutdown(g_late.io), 0);
}
/* Somebody is about to wait and has no bell yet that a `close` could ring: one that comes just then is seen all the same, and the
 * number stays that of the socket for as long as the system may be given it. */
static struct { _Atomic int64_t c; int fd; _Atomic int at; pid_t pid; _Atomic int32_t there, on; } g_then;
static _Thread_local int t_stays;
static void closes_then(int32_t at) {
  int64_t c = g_then.c;
  if (at != g_then.at || !c) return;
  if (t_stays) {
    g_then.there = 1;
    while (!g_then.on) poll(NULL, 0, 1);
    return;
  }
  g_then.c = 0;
  pion_aio_close(g_at.io, c);
  CHECK(is_socket(g_then.fd) == (at != 23)); /* nobody waits then */
}
static void *stays_there(void *p) {
  char x;
  t_stays = 1;
  IS(pion_aio_recv(g_at.io, g_then.c, &x, 1, -1), PION_AIO_E_CLOSED);
  return p;
}
static void forks_then(int32_t at) {
  if (at != g_then.at) return;
  g_then.at = -1;
  g_then.pid = forks();
}
static void test_just_then(void) {
  int raw, ways = g_mode == PION_AIO_FIBERS ? 3 : 2;
  char x;
  int64_t io = g_at.io = io_open(4), l = pion_aio_listen(io, "127.0.0.1", 9, 0), b, c;
  CHECK(l > 0 && (b = pion_aio_batch_open(io, 1, 1)) > 0);
  pion_aio_test_gap(closes_then);
  for (int way = 0; way < ways; way++) { /* a call, a batch, a task */
    g_then.at = 22;
#ifdef __APPLE__
    for (; g_then.at >= (way == 2 ? 12 : 22); g_then.at -= 10) /* 12: until the task goes on, a kqueue may be told of it */
#endif
    {
      c = pair(io, l, &raw);
      g_then.fd = pion_aio_test_fd(c);
      g_then.c = c;
      if (way == 1) {
        sub(b, PION_AIO_RECV, c, 0);
        IS(one(b).res, PION_AIO_E_CLOSED);
      } else {
        if (way) IS(pion_aio_group_enter(io), 0);
        IS(pion_aio_recv(io, c, &x, 1, -1), PION_AIO_E_CLOSED);
        if (way) pion_aio_group_exit();
      }
      IS(g_then.c, 0);
      hang_up(raw);
    }
  }
  pion_aio_batch_close(b);
  /* Or its address is asked for: the number is no socket any more. */
  int64_t name[4];
  c = g_then.c = pair(io, l, &raw);
  g_then.fd = pion_aio_test_fd(c);
  g_then.at = 23;
  IS(pion_aio_addr(io, c, 0, name), PION_AIO_E_CLOSED);
  hang_up(raw);
  /* One that has sent a part of something leaves while another one is there still. The parent can go on sending all the same. */
  pthread_t t;
  char *much = calloc(1, FILLS);
  c = g_then.c = stands_full(io, l, &raw);
  g_then.fd = pion_aio_test_fd(c);
  g_then.at = 22;
  g_then.there = g_then.on = 0;
  CHECK(!pthread_create(&t, NULL, stays_there, NULL));
  UNTIL(g_then.there);
  IS(pion_aio_send(io, c, much, FILLS, -1), PION_AIO_E_CLOSED);
  no_wait(raw);
  int n;
  while ((n = get(raw, much, FILLS)) > 0) {}
  CHECK(n < 0 && would_block()); /* the peer reads no end */
  g_then.on = 1;
  CHECK(!pthread_join(t, NULL));
  hang_up(raw);
  free(much);
  /* A signal may `fork` there, too. One that goes on waiting in the child then was not counted by it, so its end closes nothing. */
  c = pair(io, l, &raw);
  g_then.fd = pion_aio_test_fd(c);
  g_then.at = 22;
  pion_aio_test_gap(forks_then);
  IS(pion_aio_recv(io, c, &x, 1, 1), PION_AIO_E_TIMED_OUT);
  pion_aio_test_gap(NULL);
  CHECK(is_socket(g_then.fd));
  if (!g_then.pid) _exit(WENT_WELL);
  child_does(g_then.pid, NULL);
  hang_up(raw);
  IS(pion_aio_shutdown(io), 0);
}
/* Several come at once, and none of them finds a bell: they wait for the same one, so it is there for all when it rings. The
 * last one to leave, whoever that is, gives the number back, and nobody does before: so many looks go in and out again at once
 * that a count which is taken in two steps is wrong by the end. */
static struct { int64_t l; _Atomic int32_t there, on; } g_door;
static void comes_with_others(int32_t at) {
  if (at != 22) return;
  g_door.there++;
  while (!g_door.on) poll(NULL, 0, 1);
}
static void *waits_with_others(void *p) {
  IS(pion_aio_accept(g_at.io, g_door.l, -1), PION_AIO_E_CLOSED);
  return p;
}
static void *looks_with_others(void *p) {
  for (int i = 0; i < 1000; i++) IS(pion_aio_accept(g_at.io, g_door.l, 0), PION_AIO_E_TIMED_OUT);
  return p;
}
static void test_same_bell(void) {
  enum { ALL = 4 };
  pthread_t t[ALL];
  g_at.io = io_open(1);
  for (int looks = 0; looks < 2; looks++) {
    CHECK((g_door.l = pion_aio_listen(g_at.io, "127.0.0.1", 9, 0)) > 0);
    int fd = pion_aio_test_fd(g_door.l);
    g_door.there = g_door.on = 0;
    if (!looks) pion_aio_test_gap(comes_with_others);
    for (int i = 0; i < ALL; i++) CHECK(!pthread_create(&t[i], NULL, looks ? looks_with_others : waits_with_others, NULL));
    if (!looks) {
      UNTIL(g_door.there == ALL);
      pion_aio_test_gap(NULL);
      g_door.on = 1;
      while (!others_sleep()) usleep(50);
      pion_aio_close(g_at.io, g_door.l);
    }
    for (int i = 0; i < ALL; i++) CHECK(!pthread_join(t[i], NULL));
    if (looks) {
      CHECK(is_socket(fd));
      pion_aio_close(g_at.io, g_door.l);
    }
    CHECK(!is_socket(fd));
  }
  IS(pion_aio_shutdown(g_at.io), 0);
}
/* Whoever waits at a socket that the parent has, too, is told of its close in another way than anywhere else (`bell_in`). So here
 * every socket is such a one, in a process that may have threads and tasks whichever sanitizer looks on. */
static void test_as_child(void) {
  pion_aio_test_as_child(1);
  RUN(test_just_then());
  RUN(test_same_bell());
#if !defined(__SANITIZE_THREAD__) /* it has seen that one */
  g_both.shared = 1;
  RUN(test_fork_batch());
  g_both.shared = 0;
#endif
  int64_t io = io_open(64), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  RUN(test_standing_random(io, l));
  RUN(test_random(io, l));
  RUN(test_close_in_use(io, l, 20)); /* a fifth: here it is about `bell_in` and `give_back` alone */
  IS(pion_aio_shutdown(io), 0);
  pion_aio_test_as_child(0);
}

#ifdef __linux__
/* The bell of a listener (`is_deaf`) is the parent's: the child would ring it with its own `close`, and it stays rung. */
static void test_fork_bell(void) {
  pion_aio_test_deaf(1);
  int64_t io = pion_aio_open(PION_AIO_EPOLL, 1);
  int had = open_now(), in_child = open_in_child();
  CHECK(pion_aio_listen(io, "127.0.0.1", 9, 0) > 0);
  IS(open_now(), had + 2);
  IS(open_in_child(), in_child + 1);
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
/* While threads of the pool open files for the other tasks here: a copy that goes on in the child has its own one. Each is as long as `a` says. There a copy never ends: that takes the
 * lock of this `Io`, and whoever had it at the `fork` is not there to let go of it. */
static pid_t g_parent;
static char *as_long(char *name, int64_t size) {
  snprintf(name, sizeof g_path + 20, "%s.%d", g_path, (int)size);
  return name;
}
static void opens_its_own(fjob *j) {
  char name[sizeof g_path + 20];
  int32_t len = (int32_t)strlen(as_long(name, j->a));
  do {
    int64_t st[7], f = pion_aio_open_file(j->io, name, len, 0, 1);
    CHECK(f > 0);
    IS(pion_aio_stat(j->io, f, st), 0);
    IS(st[1], j->a);
    pion_aio_close(j->io, f);
    while (getpid() != g_parent) (void)pion_aio_check(j->io);
  } while (!g_any.over);
}
static void opens_some(void) {
  int fds[8];
  int64_t io = pion_aio_open(PION_AIO_AUTO, 4);
  CHECK(io > 0);
  for (int i = 0; i < 8; i++) CHECK((fds[i] = open(g_path, O_RDONLY | O_CLOEXEC)) >= 0);
  for (int i = 0; i < 100; i++) IS(pion_aio_check(io), 0);
  for (int i = 0; i < 8; i++) CHECK(!close(fds[i]));
}
static void forks_often(fjob *j) {
  int had_others = 0;
  for (int i = 0; i < 20; i++) {
    IS(pion_aio_sleep(j->io, 1), 0);
    had_others += !pion_aio_test_alone();
    pid_t child = fork();
    CHECK(child >= 0);
    child_does(child, opens_some);
  }
  g_any.over = 1;
  CHECK(had_others);
}
static void test_fork_opens(void) {
  enum { OPEN = 64, FILES = 16 };
  char name[sizeof g_path + 20];
  int64_t io = pion_aio_open(PION_AIO_AUTO, OPEN + 1);
  fjob j[OPEN], forker = {.f = forks_often, .io = io};
  CHECK(io > 0);
  g_parent = getpid();
  g_any.over = 0;
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < FILES; i++) {
    int fd = open(as_long(name, 100 + i), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    CHECK(fd >= 0 && !ftruncate(fd, 100 + i) && !close(fd));
  }
  for (int i = 0; i < OPEN; i++) {
    j[i] = (fjob){.f = opens_its_own, .io = io, .a = 100 + i % FILES};
    fgo(&j[i]);
  }
  fgo(&forker);
  pion_aio_group_exit();
  for (int i = 0; i < FILES; i++) CHECK(!unlink(as_long(name, 100 + i)));
  IS(pion_aio_shutdown(io), 0);
}
#endif
/* A child calling `try_send` on an inherited socket sends without blocking and never shuts down the parent's end. */
static void test_fork_try_send(void) {
  int64_t io = io_open(4), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int raw;
  int64_t c = pair(io, l, &raw);
  pid_t pid = forks();
  if (pid == 0) {
    const char buf[] = "kid!";
    int32_t r = pion_aio_try_send(io, c, buf, 4);
    pion_aio_close(io, c);
    _exit(r == 4 ? 0 : 1);
  }
  int st = 0;
  CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
  IS(pion_aio_try_send(io, c, "dad!", 4), 4);
  char got[8] = {0};
  int at = 0;
  while (at < 8) {
    ssize_t n = get(raw, got + at, (size_t)(8 - at));
    CHECK(n > 0);
    at += (int)n;
  }
  CHECK(!memcmp(got, "kid!dad!", 8));
  hang_up(raw);
  pion_aio_close(io, c);
  pion_aio_close(io, l);
  IS(pion_aio_shutdown(io), 0);
}
static void test_forks(void) {
  RUN(test_fork_locks());
  RUN(test_fork_closing());
#ifdef __linux__
  RUN(test_fork_bell());
#endif
  RUN(test_fork_own());
  RUN(test_fork_files());
  RUN(test_fork_try_send());
#if !defined(__SANITIZE_THREAD__)
  RUN(test_fork_mutex());
  RUN(test_fork_called());
  RUN(test_fork_passed());
  RUN(test_fork_in_line());
  RUN(test_fork_unlisted());
  RUN(test_fork_order());
  RUN(test_fork_says());
  RUN(test_fork_tasks());
  RUN(test_told_nobody());
  RUN(test_fork_told());
  RUN(test_fork_woken());
  RUN(test_fork_amid());
  RUN(test_fork_long());
  RUN(test_fork_took_long());
#ifdef __linux__
  if (g_ringless)
#endif
    RUN(test_fork_apart());
#endif
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
  RUN(test_fork_any_time());
  RUN(test_fork_opens());
#endif
}
