/* What the child of a `fork` can do, and what stays with its parent (`pion_aio_fork.h`). A part of `pion_aio_test.c`, on Linux and
 * macOS; what only a kept ring or an epoll set has is in `pion_aio_rings_test.h`. With ThreadSanitizer such a child may begin no
 * thread, as each group with tasks does and each batch that leaves its ring behind (`stall_watch`): so there the child does what
 * needs none. */
int32_t pion_aio_test_hold(int32_t kind, _Atomic int32_t *has), pion_aio_test_look_told(void);
void pion_aio_test_lock_unlisted(void), pion_aio_test_lock_backwards(void), pion_aio_test_lock_says(void);
void pion_aio_test_as_child(int32_t yes);
int32_t pion_aio_test_unlike(int64_t h, int64_t fresh), pion_aio_test_batches(int64_t h);
/* A `fork` takes a Mac of CI 0.05 to 0.1 s of a processor with AddressSanitizer and 0.3 to 0.5 s with ThreadSanitizer, even while the
 * program is small, and nothing else there gets on while three programs are at it. And with the latter nobody can wait in the child. */
#ifdef __SANITIZE_THREAD__
#define FORKS(all, some) 1
#else
#define FORKS(all, some) TIMES(all, some)
#endif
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
/* The same in a child of the child, before that one does it: Pion's `std/proc` starts what is to outlive the program that way. Not
 * with ThreadSanitizer, which compares what threads do: the child has one, so it would say nothing there. */
static void (*g_does)(void);
static void twice(void) {
  if (!TSAN) child_does(forks(), g_does);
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
  IS(pion_aio_test_area_try(), 0); /* with one core only thousands of tasks need these two */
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
  for (g_holds.kind = 0; g_holds.kind < 10; g_holds.kind++) {
    if (!pion_aio_test_hold(g_holds.kind, NULL)) continue;
    pthread_t t;
    fjob j = {.f = goes_outside, .io = io};
    IS(pion_aio_group_enter(io), 0);
    fgo(&j);
    pion_aio_group_exit();
    CHECK(pion_aio_test_hands(-1, &made) > 0); /* more if one that took over in the Io of `needs_all` came to rest after its end */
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
  IS(kinds, 8);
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

/* What may take long goes to one of the threads that an `Io` has for files and names, if a task asks for it: a file to open, a write behind one that waited, `sync` and each name, and one to close that was
 * deleted. None of these threads is in the child, so there others begin for the tasks that it starts. Whoever forked has nobody beside it who would have to wait meanwhile, and does it all by itself, as a
 * thread does. */
static void files_there(int64_t io, int32_t aside) { /* `aside`: 1 for a task */
  enum { SECTOR = 4096 };
  int32_t len = (int32_t)strlen(g_path), before = pion_aio_test_asides();
  int64_t f = pion_aio_open_file(io, g_path, len, 0, 1), direct;
  IS(pion_aio_test_asides() - before, aside);
  direct = pion_aio_open_file(io, g_path, len, 1, 0);
  before = pion_aio_test_asides();
  uint8_t *p = aligned(SECTOR);
  CHECK(f > 0 && p);
  if (aside) pion_aio_test_at_once(1, 1); /* a write that is done at once waits for 1 ms and does nothing else, and behind the second one they go to the pool for a while */
  for (int i = 0; !i || pion_aio_test_asides() - before < aside; i++) {
    SAY_WHY(i == 1000, "no write went to a thread\n");
    IS(pion_aio_write_at(io, f, 0, "y", 1), 0);
  }
  IS(pion_aio_sync(io, f), 0);
  IS(on_path(io, PION_AIO_MAKE_DIR, g_path, "", NULL), -EEXIST);
  IS(pion_aio_test_asides() - before, 3 * aside); /* each goes there */
  IS(pion_aio_read_at(io, f, 0, p, 1), 1);
  CHECK(*p == 'y');
  int had = count_fds();
  if (direct > 0) IS(pion_aio_read_at(io, direct, 0, p, SECTOR), 1); /* not every file system has them */
  if (!aside) IS(count_fds(), had); /* what the kernel would tell a task of it with is not even opened */
  int late;
  had = count_fds();
  f = to_close(io, io, LARGE_GONE, &late);
  before = pion_aio_test_asides();
  pion_aio_close_file(io, f);
  IS(pion_aio_test_asides() - before, aside);
  IS(count_fds(), had);
  aligned_free(p);
}
static void makes_file(void) {
  FILE *f = fopen(g_path, "wb");
  CHECK(f && fputc('x', f) == 'x' && !fclose(f));
}
static int64_t g_parents;
static void files_of_task(fjob *j) { files_there(j->io, 1); }
static void files_here(void) {
  fjob j = {.f = files_of_task, .io = g_parents};
  files_there(g_parents, 0);
  if (!TSAN) fgo(&j);
  pion_aio_group_exit();
}
static void reads_directly(fjob *j) { /* the kernel tells its thread of that by a descriptor, which it has from there on */
  int64_t f = pion_aio_open_file(j->io, g_path, (int32_t)strlen(g_path), 1, 0);
  uint8_t *p = aligned(4096);
  if (f > 0) IS(pion_aio_read_at(j->io, f, 0, p, 4096), 1); /* not every file system has them */
  if (f > 0) pion_aio_close(j->io, f);
  aligned_free(p);
}
static void test_fork_files(void) {
  makes_file();
  CHECK((g_parents = pion_aio_open(PION_AIO_FIBERS, 10)) > 0);
  IS(pion_aio_group_enter(g_parents), 0);
  fjob j = {.f = reads_directly, .io = g_parents};
  fgo(&j);
  pion_aio_task_wait(j.id);
  fork_does(NULL, files_here);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(g_parents), 0);
}
/* ---- Nobody else is there ----
 * Of all tasks the child has the one that forked, as of all threads the one that did. Whoever that was, and whatever the others were at, none of these has a turn there. It goes on without them: it waits for
 * what it likes, starts others, also in the groups that it has open, and leaves those. And once it is over, the child ends as by `exit(0)`, like any process whose last thread does. */
enum { FOR_A_BYTE, FOR_A_VALUE, FOR_A_LOCK, FOR_A_FILE, FOR_A_TIME, GOES_ROUND, NOT_YET, STATES };
enum { AN_OPENER, A_THREAD, A_TASK, ONE_HELD, INSIDE_ANOTHER, WHO_OPENED_SOME, IN_ITS_TASKS_GROUP, OUTSIDE_OF_IT, WHO_FORKS };
enum { LONE = 12 }; /* so many tasks each Io here has room for */
static struct {
  int64_t c, io[2]; /* where whoever forks is, and whose others are there */
  int32_t mode, cores;
  int raw, who;
  uint64_t own;
  chan *none;
  lock m, its;
  _Atomic int64_t turns[STATES];
  _Atomic int32_t over, begun;
  fjob j[STATES], one, around, both[2], more[6];
} g_lone;
static int64_t lone_open(void) {
  int64_t io = (pion_aio_open)(g_lone.mode, LONE, g_lone.cores);
  CHECK(io > 0);
  return io;
}
static void opens_until_over(int32_t at) { while (at == 36 && !g_lone.over) poll(NULL, 0, 1); }
static void is_another(fjob *j) {
  char x;
  int64_t v;
  do {
    g_lone.turns[j->nth]++;
    switch (j->nth) {
      case FOR_A_BYTE: IS(pion_aio_recv(j->io, g_lone.c, &x, 1, -1), 1); break;
      case FOR_A_VALUE: IS(__wrap_pion_chan_recv(g_lone.none, &v), 1); break;
      case FOR_A_LOCK: __wrap_pion_mutex_lock(&g_lone.m); __wrap_pion_mutex_unlock(&g_lone.m); break;
      case FOR_A_FILE: pion_aio_close(j->io, pion_aio_open_file(j->io, g_path, (int32_t)strlen(g_path), 0, 1)); break;
      case FOR_A_TIME: IS(pion_aio_sleep(j->io, 1), 0); break;
      case GOES_ROUND: IS(pion_aio_check(j->io), 0); poll(NULL, 0, 1); break;
      default: return;
    }
  } while (!g_lone.over);
}
static void starts_another(int64_t io, int nth) {
  g_lone.j[nth] = (fjob){.f = is_another, .io = io, .nth = nth};
  fgo(&g_lone.j[nth]);
}
static void adds_one(fjob *j) {
  int64_t v;
  IS(pion_aio_sleep(j->io, 1), 0);
  IS(__wrap_pion_chan_recv(j->in, &v), 1);
  IS(__wrap_pion_chan_send(j->out, v + 1), 1);
}
static void both_are_there(fjob *j) {
  (void)j;
  g_lone.begun++;
  UNTIL(g_lone.begun % 2 == 0);
}
static void three_add(int64_t io, fjob *k) { /* in the group that it has open, which is left with that */
  chan *in = CHAN(1), *out = CHAN(1);
  for (int i = 0; g_lone.cores > 1 && i < 2; i++) { g_lone.both[i] = (fjob){.f = both_are_there, .io = io}; fgo(&g_lone.both[i]); } /* at two threads at once */
  for (int i = 0; i < 3; i++) { k[i] = (fjob){.f = adds_one, .io = io, .in = in, .out = out}; fgo(&k[i]); }
  for (int64_t i = 0, v; i < 3; i++) {
    IS(__wrap_pion_chan_send(in, i), 1);
    IS(__wrap_pion_chan_recv(out, &v), 1);
    IS(v, i + 1);
  }
  pion_aio_group_exit();
  pion_rc_dec(in);
  pion_rc_dec(out);
}
/* None of those in the parent takes a place, so as many can begin as there is room for beside `there`. */
static void stays_asleep(fjob *j) { j->got = pion_aio_sleep(j->io, 3600000); }
static void fills_it(int64_t io, int there) {
  fjob j[LONE + 1];
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i <= LONE - there; i++) {
    j[i] = (fjob){.f = stays_asleep, .io = io};
    fbegin(io, &j[i], fjob_run);
    if (i < LONE - there) CHECK(j[i].id > 0);
    else IS(j[i].id, PION_AIO_E_NO_CONCURRENCY);
  }
  IS(pion_aio_group_cancel(io), 0);
  pion_aio_group_exit();
}
static void says_there(fjob *j) { if (g_mode == PION_AIO_FIBERS) IS(__wrap_pion_chan_send(j->out, 7), 1); } /* whom that goes to is not there; the stack of a thread neither, and that is where it would be written */
static void ends_well(void) { /* nobody is left whom an Io would wait for */
  for (int i = 0; i < 2; i++) if (g_lone.io[i]) IS(pion_aio_shutdown(g_lone.io[i]), 0);
  _exit(WENT_WELL);
}
static void knows_its_own(void *o) { if (o == &g_lone.one) CHECK(OWN_OF(0, own_plain) == g_lone.own); } /* what the task held goes behind its end, but with it */
/* 1: this is the child, and only the end of who forked is left to it. `open`: it has two groups open. */
static int forks_there(int64_t io, int open) {
  if (open) starts_another(io, NOT_YET);
  uint64_t own = OWN_OF(0, own_plain), tid = this_tid();
  __wrap_pion_mutex_lock(&g_lone.its);
  g_worn = io;
  pid_t child = forks();
  g_worn = 0;
  if (child) {
    child_does(child, NULL);
    __wrap_pion_mutex_unlock(&g_lone.its);
    return 0;
  }
  alarm(20);
  CHECK(!atexit(ends_well));
  int anew[64]; /* these get the numbers of what the parent's threads are woken by */
  for (int i = 0; i < 64; i += 2) CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, &anew[i]));
  pion_aio_test_gap(NULL);
  int64_t had[STATES], v;
  for (int i = 0; i < STATES; i++) had[i] = g_lone.turns[i];
  if (g_lone.who == A_THREAD) { /* it has nothing of that Io, so that is like a new one */
    int64_t as = lone_open();
    IS(pion_aio_test_unlike(io, as), 0);
    IS(pion_aio_shutdown(as), 0);
  }
  g_worn = io;
  child = TSAN ? 0 : forks(); /* what it does there can the child of the child, too */
  g_worn = 0;
  if (child) child_does(child, NULL);
  else alarm(18); /* before that of its parent, which then says that it was this one who stood still */
  int raw, as_task = g_lone.who > A_THREAD && (g_lone.who != OUTSIDE_OF_IT || g_mode != PION_AIO_FIBERS); /* a thread for each task is the task's there, too */
  char x;
  chan *c = CHAN(1);
  __wrap_pion_mutex_unlock(&g_lone.its);
  IS(pion_aio_sleep(io, 2), 0);
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), at = pair(io, l, &raw);
  IS(pion_aio_recv(io, at, &x, 1, 1), PION_AIO_E_TIMED_OUT);
  IS(__wrap_pion_chan_recv_timeout(c, 2, &v), -1);
  __wrap_pion_mutex_lock(&g_lone.its);
  __wrap_pion_mutex_unlock(&g_lone.its);
  for (int i = 0; i < STATES; i++) { /* it is over for whoever asks */
    pion_aio_task_cancel(g_lone.j[i].id);
    pion_aio_task_wait(g_lone.j[i].id);
  }
  if (TSAN) { /* it allows no thread there */
    for (int i = 0; open && i < 2; i++) pion_aio_group_exit();
  } else {
    if (open) three_add(io, g_lone.more);
    IS(pion_aio_group_enter(io), 0);
    fjob says = {.f = says_there, .io = io, .out = g_lone.none};
    fgo(&says);
    three_add(io, g_lone.more + 3);
    fills_it(io, as_task);
    if (!child && g_mode == PION_AIO_FIBERS) needs_all(IN_CHILD(3)); /* a thread for each task leaves the process to those that rest behind that, for 2 s */
  }
  CHECK(OWN_OF(0, own_plain) == own && this_tid() == tid);
  for (int i = 0; i < STATES; i++) IS(g_lone.turns[i], had[i]);
  if (open && !TSAN) { /* the outer one is as it was, too: what is told to the task that has it open goes on to those in there */
    fjob late = {.f = stays_asleep, .io = io};
    fgo(&late);
    if (as_task) pion_aio_task_cancel(g_lone.one.id);
    else IS(pion_aio_group_cancel(io), 0);
    pion_aio_group_exit();
    IS(late.got, PION_AIO_E_CANCELED);
  }
  for (int i = 0; i < 64; i++) IS(recv(anew[i], &x, 1, MSG_DONTWAIT), -1); /* and nobody woke anybody there */
  for (int i = 0; i < 64; i++) close(anew[i]);
  if (as_task && !(TSAN && g_mode != PION_AIO_FIBERS)) { /* which cannot follow a thread there to its end */
    g_lone.own = own;
    atomic_store(&g_on_dec, knows_its_own);
    return 1;
  }
  if (!as_task) ends_well();
  _exit(WENT_WELL);
}
static void forks_in_blocking(void *p) { forks_there(((seen *)p)->io, 0); }
static void *forks_apart(void *p) {
  forks_there(g_lone.io[0], 0);
  return p;
}
static void is_the_one(fjob *j) {
  const int opens = g_lone.who == WHO_OPENED_SOME ? 2 : 0;
  while (!j->id) nap(1); /* at a thread of its own it may be faster than whoever starts it, and then nobody in the child would know it */
  if (g_lone.who == OUTSIDE_OF_IT) { go_outside(forks_in_blocking, &(seen){.io = j->io}); return; }
  if (g_lone.who == ONE_HELD) { UNTIL(pion_aio_test_alone()); }
  else if (g_lone.who != A_TASK) IS(pion_aio_sleep(j->io, 1), 0); /* from then on its thread has it on a list */
  for (int i = 0; i < opens; i++) IS(pion_aio_group_enter(j->io), 0);
  if (forks_there(j->io, opens)) return;
  for (int i = 0; i < opens; i++) pion_aio_group_exit();
}
static void starts_the_one(int64_t io) {
  g_lone.one = (fjob){.f = is_the_one, .io = io};
  fgo(&g_lone.one);
  if (g_lone.who != WHO_OPENED_SOME) starts_another(io, NOT_YET);
}
static void starts_it_in_its_own(fjob *j) {
  IS(pion_aio_group_enter(j->io), 0);
  starts_the_one(j->io);
  pion_aio_group_exit();
}
/* It keeps its thread, or has one of its own, and that runs the tasks of another Io there. These count as the one whose thread it is. */
static void starts_it_inside(fjob *j) {
  const int held = g_mode == PION_AIO_FIBERS;
  if (held) pion_aio_stay(1);
  if (held) UNTIL(pion_aio_test_alone());
  int64_t io = g_lone.io[1] = (pion_aio_open)(PION_AIO_FIBERS, LONE, 1);
  IS(pion_aio_group_enter(io), 0);
  IS(pion_aio_test_alone(), held);
  starts_the_one(io);
  pion_aio_group_exit();
  g_lone.io[1] = 0;
  IS(pion_aio_shutdown(io), 0);
  if (held) pion_aio_stay(-1);
  (void)j;
}
int32_t pion_aio_test_slot(int64_t h, void *is, size_t room, int32_t back);
static void test_fork_alone(int32_t mode, int32_t cores) {
  g_lone.mode = mode;
  g_lone.cores = cores;
  int64_t io = g_lone.io[0] = lone_open(), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  makes_file();
  for (int who = 0; who < WHO_FORKS; who++) {
    pthread_t t;
    if ((who == ONE_HELD || (who == INSIDE_ANOTHER && g_mode == PION_AIO_FIBERS)) && !(mode == PION_AIO_AUTO && cores == 1)) continue;
    char is[80];
    snprintf(is, sizeof is, "test_fork_alone: mode %d, %d cores, who %d", mode, cores, who);
    begins_now(is);
    g_lone.who = who;
    g_lone.m = g_lone.its = (lock){.mu = PTHREAD_MUTEX_INITIALIZER};
    g_lone.over = g_lone.begun = 0;
    g_lone.none = CHAN(1);
    g_lone.c = pair(io, l, &g_lone.raw);
    __wrap_pion_mutex_lock(&g_lone.m);
    pion_aio_test_gap(opens_until_over);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < NOT_YET; i++) {
      g_lone.turns[i] = 0;
      if (TSAN && i >= FOR_A_TIME) continue; /* these are awake now and then, and not every version of it lets go of its own locks */
      starts_another(io, i);
      while (!g_lone.turns[i]) IS(pion_aio_sleep(io, 1), 0);
    }
    if (who == AN_OPENER) {
      IS(pion_aio_group_enter(io), 0);
      forks_there(io, 1);
      pion_aio_group_exit();
    } else if (who == A_THREAD) CHECK(!pthread_create(&t, NULL, forks_apart, NULL) && !pthread_join(t, NULL));
    else if (who != INSIDE_ANOTHER && who != IN_ITS_TASKS_GROUP) starts_the_one(io);
    else {
      g_lone.around = (fjob){.f = who == IN_ITS_TASKS_GROUP ? starts_it_in_its_own : starts_it_inside, .io = io};
      fgo(&g_lone.around);
    }
    if (who > A_THREAD) pion_aio_task_wait(who == INSIDE_ANOTHER || who == IN_ITS_TASKS_GROUP ? g_lone.around.id : g_lone.one.id);
    g_lone.over = 1;
    CHECK(put(g_lone.raw, "x", 1) == 1);
    IS(__wrap_pion_chan_send(g_lone.none, 7), 1);
    __wrap_pion_mutex_unlock(&g_lone.m);
    pion_aio_group_exit();
    pion_aio_test_gap(NULL);
    pion_rc_dec(g_lone.none);
    pion_aio_close(io, g_lone.c);
    hang_up(g_lone.raw);
  }
  pion_aio_close(io, l);
  IS(pion_aio_shutdown(io), 0);
}
#if !defined(__SANITIZE_THREAD__)
/* A thread of the child ends the Io. The one that forked is told, or what it started in the group that it had open, and the thread is back once that is over. TOLD: a task that was told to stop before the
 * `fork` still is, so what it starts there is at once.
 * The others wait in the middle of a group, and at their thread its tasks go on meanwhile (`sched.outer`). WITHIN: it is the one that they had open; ABROAD: one of another `Io` with `Fibers`, which they
 * open only there; ABROAD_BEFORE: such a one from before. `alone`: no thread ends anything there, but a task of that group tells the one that forked to stop. */
enum { AS_OPENER, AS_TASK, TOLD, WITHIN, ABROAD, ABROAD_BEFORE, AS_ALL };
static struct { int64_t io; int as, alone; fjob one, more; pthread_t t; _Atomic int32_t begun, waits, over; } g_ended;
static void *stops_it(void *p) {
  UNTIL(g_ended.waits && others_sleep());
  IS(pion_aio_shutdown(g_ended.io), 0);
  IS(g_ended.over, 1);
  return p;
}
static void is_stopped(fjob *j) {
  const int both = g_ended.as == WITHIN && !g_ended.alone; /* two of the `Io` wait at one thread: the first one that is told wakes the other as well, whose cancel may still be to come */
  g_ended.waits = 1;
  stays_asleep(j);
  if (!both || j->got != PION_AIO_E_CLOSED) IS(j->got, PION_AIO_E_CANCELED);
  g_ended.over = 1;
}
static void tells_it_to(fjob *j) {
  IS(pion_aio_sleep(j->io, 1), 0);
  if (g_ended.alone) pion_aio_task_cancel(g_ended.one.id);
  while (g_ended.as != WITHIN && !g_ended.over) IS(pion_aio_sleep(j->io, 1), 0);
}
static void has_stopped(void) {
  if (g_ended.alone) IS(pion_aio_shutdown(g_ended.io), 0);
  else if (!pthread_equal(pthread_self(), g_ended.t)) CHECK(!pthread_join(g_ended.t, NULL)); /* where each task is a thread, the last one ends the child, and that may be it */
  _exit(WENT_WELL);
}
static int64_t enters_another(void) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 1);
  IS(pion_aio_group_enter(io), 0);
  return io;
}
static void forks_to_stop(fjob *j) {
  const uint64_t own = OWN_OF(0, own_plain);
  while (g_ended.as != AS_OPENER && !j->id) nap(1); /* as in `is_the_one` */
  IS(pion_aio_group_enter(j->io), 0);
  int64_t at = g_ended.as == ABROAD_BEFORE ? enters_another() : j->io;
  if (g_ended.as == TOLD) pion_aio_task_cancel(j->id);
  g_worn = j->io;
  pid_t child = forks();
  g_worn = 0;
  if (child) {
    child_does(child, NULL);
    if (at != j->io) { pion_aio_group_exit(); IS(pion_aio_shutdown(at), 0); }
    pion_aio_group_exit();
    return;
  }
  alarm(20);
  CHECK(!atexit(has_stopped));
  if (!g_ended.alone) CHECK(!pthread_create(&g_ended.t, NULL, stops_it, NULL));
  if (g_ended.as == ABROAD) at = enters_another();
  g_ended.more = (fjob){.f = g_ended.as > WITHIN || (g_ended.as == WITHIN && g_ended.alone) ? tells_it_to : is_stopped, .io = at};
  if (g_ended.as != AS_TASK) fgo(&g_ended.more);
  if (g_ended.as >= WITHIN) is_stopped(j);
  CHECK(OWN_OF(0, own_plain) == own);
  if (at != j->io) {
    pion_aio_group_exit();
    IS(pion_aio_shutdown(at), 0);
    for (int i = 0; i < 3; i++, nap(2)) pion_aio_test_look(); /* where each task is a thread the child ends with the last one, and the one that looks would stay for 2 s more */
  }
  pion_aio_group_exit();
  if (g_ended.as == AS_TASK) is_stopped(j);
  if (g_ended.as == AS_OPENER) has_stopped();
}
static void test_fork_stops(int32_t mode, int32_t cores) {
  CHECK((g_ended.io = (pion_aio_open)(mode, 10, cores)) > 0);
  for (g_ended.as = AS_OPENER; g_ended.as < AS_ALL; g_ended.as++)
    for (g_ended.alone = g_ended.as == TOLD; g_ended.alone <= (g_ended.as >= TOLD); g_ended.alone++) {
      g_ended.waits = g_ended.over = 0;
      g_ended.one = (fjob){.f = forks_to_stop, .io = g_ended.io};
      if (g_ended.as == AS_OPENER) { forks_to_stop(&g_ended.one); continue; }
      IS(pion_aio_group_enter(g_ended.io), 0);
      fgo(&g_ended.one);
      pion_aio_group_exit();
    }
  IS(pion_aio_shutdown(g_ended.io), 0);
}
/* One that another thread is just ending is over in the child, too. Who has a group open there leaves that all the same, and the one that forked ends. */
static void *ends_that_io(void *p) {
  while (!others_sleep()) usleep(50);
  IS(pion_aio_shutdown(g_ended.io), 0);
  return p;
}
static void is_closed_there(void) {
  IS(pion_aio_shutdown(g_ended.io), PION_AIO_E_CLOSED);
  _exit(WENT_WELL);
}
static void forks_amid_its_end(fjob *j) {
  IS(pion_aio_group_enter(j->io), 0);
  g_ended.begun = 1;
  stays_asleep(j);
  IS(j->got, PION_AIO_E_CANCELED);
  g_worn = j->io;
  pid_t child = forks();
  g_worn = 0;
  if (child) {
    child_does(child, NULL);
    pion_aio_group_exit();
    return;
  }
  alarm(20);
  CHECK(!atexit(is_closed_there));
  g_ended.more = (fjob){.f = is_stopped, .io = j->io};
  fbegin(j->io, &g_ended.more, fjob_run);
  IS(g_ended.more.id, PION_AIO_E_CLOSED);
  pion_aio_group_exit();
}
static void leaves_it(void) { pion_aio_group_exit(); }
static void test_fork_amid_its_end(int32_t mode, int32_t cores) {
  int64_t io = g_ended.io = (pion_aio_open)(mode, 10, cores);
  CHECK(io > 0);
  g_ended.begun = 0;
  g_ended.one = (fjob){.f = forks_amid_its_end, .io = io};
  IS(pion_aio_group_enter(io), 0);
  fgo(&g_ended.one);
  while (!g_ended.begun) IS(pion_aio_sleep(io, 1), 0);
  CHECK(!pthread_create(&g_ended.t, NULL, ends_that_io, NULL));
  pion_aio_group_exit();
  CHECK(!pthread_join(g_ended.t, NULL));
  /* And one that has ended already, of which nothing is left but this group: it has no handle any more. */
  CHECK((io = (pion_aio_open)(mode, 1, cores)) > 0);
  IS(pion_aio_group_enter(io), 0);
  IS(pion_aio_shutdown(io), 0);
  g_worn = -1;
  child_does(forks(), leaves_it);
  g_worn = 0;
  pion_aio_group_exit();
}
#endif
/* A task is over before what it held is let go of, but its group and its Io wait for that, too. So they do in the child, if it is there that somebody forks. */
static void forks_as_it_goes(void *o) {
  if (o != &g_lone.one) return;
  g_worn = g_lone.io[0];
  pid_t child = forks();
  g_worn = 0;
  if (child) { child_does(child, NULL); return; }
  alarm(20);
  CHECK(!atexit(ends_well));
  IS(pion_aio_shutdown(g_lone.io[0]), PION_AIO_E_STUCK);
  if (TSAN && g_mode != PION_AIO_FIBERS) _exit(WENT_WELL);
}
static void ends_at_once(fjob *j) { (void)j; }
static void test_fork_in_release(int32_t mode, int32_t cores) {
  g_lone.mode = mode;
  g_lone.cores = cores;
  int64_t io = g_lone.io[0] = lone_open();
  g_lone.one = (fjob){.f = ends_at_once, .io = io};
  atomic_store(&g_on_dec, forks_as_it_goes);
  IS(pion_aio_group_enter(io), 0);
  fgo(&g_lone.one);
  pion_aio_group_exit();
  atomic_store(&g_on_dec, NULL);
  IS(pion_aio_shutdown(io), 0);
}
#if defined(__SANITIZE_ADDRESS__) && defined(__linux__)
/* Else it looks for leaks now, finds what other threads of the parent had, and ends with a code of its own. */
static void over_with(int with, void *p) { (void)p; _exit(with); }
#endif
/* Whoever waits for that process finds that it ended with 0. */
static void forks_and_is_over(fjob *j) {
  int how;
  (void)j;
  pid_t child = forks();
  if (!child) {
    alarm(20);
#if defined(__SANITIZE_ADDRESS__) && defined(__linux__)
    CHECK(!on_exit(over_with, NULL));
#endif
    return;
  }
  CHECK(waitpid(child, &how, 0) == child);
  IS(WIFEXITED(how) ? WEXITSTATUS(how) : -how, 0);
}
static void test_fork_ends(int32_t mode, int32_t cores) {
  fjob j = {.f = forks_and_is_over, .io = (pion_aio_open)(mode, 10, cores)};
  IS(pion_aio_group_enter(j.io), 0);
  fgo(&j);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(j.io), 0);
}
#if !defined(__SANITIZE_THREAD__)
/* A task that goes on for long has the one that it just woke in the hand of its thread, until somebody sees that and has another thread come for it. In the child nobody looks for that any more. So whoever starts the
 * first task in a group from before calls for it, as whoever opens one does. Each thread that begins would call as well, and one that slept: so here none has begun yet, and this one has something to do all the time. */
static void is_looked_for(void) {
  several w = {.rest = CHAN(1)};
  fjob j[2];
  sigset_t one;
  sigemptyset(&one);
  sigaddset(&one, SIGUSR2);
  IS(pthread_sigmask(SIG_BLOCK, &one, NULL), 0); /* `is_run_there` */
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 10, 1);
  IS(pion_aio_group_enter(io), 0); /* somebody looks for the threads of all Ios, and no longer often, since this one has nothing to do */
  UNTIL(!pion_aio_test_brisk());
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
  for (int i = 0; i < 2; i++) {
    j[i] = (fjob){.f = i ? goes_on_for_long : is_run_there, .io = g_parents, .a = (int64_t)(uintptr_t)&w, .waits = 1, .nth = 1};
    fgo(&j[i]);
  }
  pion_aio_group_exit();
  pion_rc_dec(w.rest);
}
static void test_fork_kept(void) {
  g_parents = (pion_aio_open)(PION_AIO_FIBERS, 10, 2);
  IS(pion_aio_group_enter(g_parents), 0);
  fork_does(NULL, is_looked_for);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(g_parents), 0);
}
/* macOS copies the memory piece by piece while other threads go on, so the table that the child has may be older than what lies behind it: there it finds something open that another thread has closed by then.
 * That has to be there all the same. Here everything is so: another thread goes on once the forking one has all locks, until it can go no further, and the child has the slot as it was before. */
enum { A_BATCH, A_THREADS_TASK, A_RECORD };
static struct { int64_t io; _Atomic int64_t h; _Atomic int32_t there, goes; char was[256]; } g_older;
static void was_open(void) {
  pion_aio_test_slot(g_older.h, g_older.was, sizeof g_older.was, 1);
  g_in_child = NULL;
}
static void closes_meanwhile(void) {
  pion_aio_test_slot(g_older.h, g_older.was, sizeof g_older.was, 0);
  g_older.goes = 1;
  UNTIL(pion_aio_test_slot(g_older.h, NULL, 0, 0) && others_sleep());
}
static void begins_to(void) {
  g_older.there = 1;
  UNTIL(g_older.goes);
}
static void *has_a_batch(void *p) {
  g_older.h = pion_aio_batch_open(g_older.io, 1, 1);
  begins_to();
  pion_aio_batch_close(g_older.h);
  return p;
}
static void ends_meanwhile(fjob *j) {
  if (!j->a) return;
  pion_aio_task_wait(j->a); /* so this thread has a tray by now, where that one lies */
  begins_to();
}
static void nothing_more(void) {}
static void leaves_older(void) {
  pion_aio_task_wait(g_older.h); /* it is over there */
  pion_aio_group_exit();
  IS(pion_aio_shutdown(g_older.io), 0);
}
static void test_fork_older(void) {
  pion_aio_test_takes(0); /* a task that was relieved wants a lock that the one that forks has, before it says that it is over */
  for (int what = A_BATCH; what <= A_RECORD; what++) {
    pthread_t t;
    fjob j[2];
    int64_t io = g_older.io = (pion_aio_open)(what == A_RECORD ? PION_AIO_AUTO : PION_AIO_THREADS, 10, 1);
    CHECK(io > 0);
    g_older.h = g_older.there = g_older.goes = 0;
    if (what == A_BATCH) { /* with which its Io goes, too */
      CHECK(!pthread_create(&t, NULL, has_a_batch, NULL));
      UNTIL(g_older.h);
      CHECK(g_older.h > 0);
      IS(pion_aio_shutdown(io), 0);
    } else IS(pion_aio_group_enter(io), 0);
    for (int i = 0; what != A_BATCH && i < 2; i++) {
      j[i] = (fjob){.f = ends_meanwhile, .io = io, .a = i ? j[0].id : 0};
      fgo(&j[i]);
      g_older.h = j[i].id;
    }
    UNTIL(g_older.there); /* on its way there it wants locks as well */
    g_amid_fork = closes_meanwhile;
    g_in_child = was_open;
    pid_t child = forks();
    g_amid_fork = g_in_child = NULL;
    child_does(child, what == A_BATCH ? nothing_more : leaves_older);
    if (what == A_BATCH) { CHECK(!pthread_join(t, NULL)); continue; }
    pion_aio_group_exit();
    IS(pion_aio_shutdown(io), 0);
  }
  pion_aio_test_takes(1);
}
#endif
/* ---- A `Channel` from before ----
 * Whoever waits at it waits in the parent, on a stack that the child need not even have. So for the child nobody does, whichever call comes to it first, and what it sends there it can take out
 * again. What lay in it the child has too, a copy of its own. Only where another thread was just changing it nobody knows how far that came: such a one is empty. In all else it is as a new one. */
enum { FIRST_SEND, FIRST_TRY_SEND, FIRST_RECV, FIRST_RECV_NOW, FIRST_DRAIN, FIRST_CLOSE, FIRST_ALL }; /* the call that comes to it first */
enum { AT_EACH = 3, MANY = 40 }; /* so many tasks wait at each of them, and a thread; so many values are in one that has grown */
/* Where a thread is just then: in the middle of taking a value out, also of one that grew in the middle of a release, an object, or one for which it needs no lock; or woken, and not back yet, while two more wait
 * behind it. */
enum { TAKES_OUT, TAKES_GROWN_THERE, TAKES_THING, TAKES_ITS_OWN, WOKEN_TO_TAKE, WOKEN_TO_SEND, ON_THE_WAY };
int32_t pion_aio_test_chan_unlike(const void *a, const void *b);
void pion_aio_test_chan_old(void *c);
static struct {
  int64_t io;
  chan *c[FIRST_ALL + 1][2], *way[ON_THE_WAY]; /* an empty one, where they wait to take, and a full one, where they wait to send. The last two are for the child's own tasks */
  _Atomic int32_t stops, stopped, over;
} g_from;
static void stays_on_its_way(int32_t at) { /* the first one that comes by where it is to stop */
  counts_waits(at);
  int32_t want = at;
  if (!at || !atomic_compare_exchange_strong(&g_from.stops, &want, 0)) return;
  g_from.stopped++;
  while (!g_from.over) poll(NULL, 0, 1);
}
/* With all that came to it and went before: a digit comes in, `-`: the first one goes out. */
static chan *chan_after(int most, const char *so) {
  chan *c = CHAN(most);
  int64_t v;
  for (; *so; so++) IS(*so == '-' ? __wrap_pion_chan_recv(c, &v) : __wrap_pion_chan_send(c, *so - '0'), 1);
  return c;
}
static int64_t all_out_of(chan *c) { /* what is in it, as the digits of a number */
  int64_t v, all = 0;
  while (__wrap_pion_chan_recv_timeout(c, 0, &v) == 1) all = 10 * all + v;
  return all;
}
static int64_t comes_first(chan *c, int by, int full) {
  parray into = {.stride = 8};
  int64_t v = 0, r = 0;
  switch (by) {
    case FIRST_SEND: r = full ? 0 : __wrap_pion_chan_send(c, 5); break; /* it would wait for ever */
    case FIRST_TRY_SEND: r = __wrap_pion_chan_try_send(c, 5); break;
    case FIRST_RECV: r = full ? __wrap_pion_chan_recv(c, &v) : __wrap_pion_chan_recv_timeout(c, 2, &v); break;
    case FIRST_RECV_NOW: r = __wrap_pion_chan_recv_timeout(c, 0, &v); break;
    case FIRST_DRAIN: r = __wrap_pion_chan_try_drain(c, &into, 10); if (into.len) v = *(int64_t *)into.data; break;
    default: __wrap_pion_chan_close(c); break;
  }
  free(into.data);
  return 100 * r + v;
}
/* The same call finds the same as at a new one of which this child knows all, and leaves the same behind. `full`: a value more would have to wait. */
static void is_as_new(chan *c, chan *as, int by, int full) {
  IS(comes_first(c, by, full), comes_first(as, by, full));
  const int untouched = by == FIRST_SEND && full; /* that one is only let go of */
  IS(pion_aio_test_chan_unlike(c, as), untouched ? 0 : -1); /* the mark of the parent's */
  if (!untouched) IS(all_out_of(c), all_out_of(as));
  for (int i = 1; !untouched && by != FIRST_CLOSE && i < 4; i++) { IS(__wrap_pion_chan_send(c, i), 1); IS(all_out_of(c), i); }
  pion_rc_dec(as);
}
static void begins_at(chan *c, int64_t v, call *a, pthread_t *t, void *(*f)(void *)) {
  *a = (call){.c = c, .v = v};
  CHECK(!pthread_create(t, NULL, f, a));
}
static void comes_out(chan *c, int64_t v) { int64_t got; IS(__wrap_pion_chan_recv(c, &got), 1); IS(got, v); }
static void takes_two(fjob *j) {
  int64_t v;
  for (int i = 0; i < 2; i++) {
    if (j->nth) IS(pion_aio_chan_recv(j->io, j->in, &v), 0);
    else IS(__wrap_pion_chan_recv(j->in, &v), 1);
    j->got = 10 * j->got + v;
  }
}
static void sends_two_more(fjob *j) {
  for (int i = 3; i < 5; i++) {
    if (j->nth) IS(pion_aio_chan_send(j->io, j->in, i), 0);
    else IS(__wrap_pion_chan_send(j->in, i), 1);
  }
}
static _Atomic int32_t g_came_first; /* so many calls found that it is from before */
static void comes_first_there(int32_t at) {
  if (at == 42) g_came_first++;
  stays_on_its_way(at);
}
/* For a child of this one its threads are as those of the parent for this one. */
static void nobody_waits_again(void) {
  IS(__wrap_pion_chan_try_send(g_from.way[WOKEN_TO_TAKE], 2), 1);
  IS(all_out_of(g_from.way[WOKEN_TO_TAKE]), 2);
  IS(all_out_of(g_from.way[WOKEN_TO_SEND]), 387);
}
/* Two of its threads come to it at once. The one that is first makes it a new one, and waits by the time that the other one goes on: that one finds it as it is. Or (`amid`) it is still in the middle of that when the
 * other one comes, which waits until it is through. */
static void two_come_first(int amid) {
  chan *c = CHAN(1);
  call a[2];
  pthread_t t[2];
  g_from.stops = amid ? 55 : 42;
  g_from.stopped = g_from.over = g_waits = g_came_first = 0;
  pion_aio_test_gap(comes_first_there);
  pion_aio_test_chan_old(c);
  for (int i = 0; i < 2; i++) {
    begins_at(c, 0, &a[i], &t[i], takes_one);
    UNTIL(g_from.stopped == 1 && (amid ? g_came_first + g_waits > i && others_sleep() : g_waits == i));
  }
  g_from.over = 1;
  until_waits(2);
  for (int i = 1; i < 3; i++) IS(__wrap_pion_chan_send(c, i), 1);
  for (int i = 0; i < 2; i++) CHECK(!pthread_join(t[i], NULL) && a[i].r == 1);
  IS(a[0].v + a[1].v, 3);
  pion_rc_dec(c);
}
/* Its own wait there and are woken, tasks and threads. */
static void its_own_wait(void) {
  fjob j[4];
  chan *to_take = g_from.way[WOKEN_TO_TAKE], *to_send = g_from.way[WOKEN_TO_SEND];
  call a[3];
  pthread_t t[3];
  watch_waits();
  IS(pion_aio_group_enter(g_from.io), 0);
  for (int full = 0; full < 2; full++) {
    j[full] = (fjob){.f = full ? sends_two_more : takes_two, .io = g_from.io, .in = g_from.c[FIRST_ALL][full], .nth = 1};
    fgo(&j[full]);
  }
  while (g_waits < 2) IS(pion_aio_sleep(g_from.io, 1), 0);
  for (int full = 0; full < 2; full++) {
    j[2 + full] = (fjob){.f = full ? takes_two : sends_two_more, .io = g_from.io, .in = g_from.c[FIRST_ALL][full]};
    fgo(&j[2 + full]);
  }
  pion_aio_group_exit();
  IS(j[0].got, 34);
  IS(j[3].got, 73);
  IS(all_out_of(g_from.c[FIRST_ALL][1]), 4);
  watch_waits();
  IS(all_out_of(to_take), 6);
  IS(__wrap_pion_chan_try_send(to_send, 7), 1); /* no place in it is kept for one that was woken */
  for (int i = 0; i < 3; i++) begins_at(i < 2 ? to_take : to_send, 9, &a[i], &t[i], i < 2 ? takes_one : sends_one);
  until_waits(3);
  child_does(forks(), nobody_waits_again);
  for (int i = 1; i < 3; i++) IS(__wrap_pion_chan_send(to_take, i), 1); /* none of them counts on another one that is on its way */
  comes_out(to_send, 3);
  for (int i = 0; i < 3; i++) CHECK(!pthread_join(t[i], NULL) && a[i].r == 1);
  IS(a[0].v + a[1].v, 3);
  IS(all_out_of(to_send), 879);
}
static void has_channels_alone(void) {
  pion_aio_test_gap(NULL);
  for (int by = 0; by < FIRST_ALL; by++) for (int full = 0; full < 2; full++) is_as_new(g_from.c[by][full], chan_after(1, full ? "7" : ""), by, full);
  is_as_new(g_from.way[TAKES_OUT], CHAN(0), FIRST_RECV_NOW, 0);
  is_as_new(g_from.way[TAKES_GROWN_THERE], CHAN(0), FIRST_SEND, 0);
  pion_rc_dec(g_from.way[TAKES_GROWN_THERE]); /* with the room that it has now */
  is_as_new(g_from.way[TAKES_ITS_OWN], CHAN(3), FIRST_TRY_SEND, 0);
  if (TSAN) {
    is_as_new(g_from.way[WOKEN_TO_TAKE], chan_after(3, "5-5-6"), FIRST_RECV, 1);
    is_as_new(g_from.way[WOKEN_TO_SEND], chan_after(3, "123-8-"), FIRST_TRY_SEND, 0);
  } else {
    its_own_wait();
    for (int amid = 0; amid < 2; amid++) two_come_first(amid);
  }
  const int things = g_things;
  pion_rc_dec(g_from.way[TAKES_THING]); /* whose they are nobody knows, so they stay */
  IS(g_things, things);
  for (int by = 0; by <= FIRST_ALL; by++) for (int full = 0; full < 2; full++) pion_rc_dec(g_from.c[by][full]);
}
static void has_channels_there(fjob *j) {
  fork_does(NULL, has_channels_alone);
  if (j->out) IS(__wrap_pion_chan_send(j->out, 1), 1);
}
static void waits_at_one(fjob *j) { /* `nth`: with a value of its own */
  int64_t v = 8;
  IS(j->nth ? __wrap_pion_chan_send(j->in, 8) : __wrap_pion_chan_recv(j->in, &v), 1);
  j->got = v;
}
static void takes_its_own(fjob *j) {
  int64_t v;
  for (int i = 1; i < 4; i++) IS(__wrap_pion_chan_send(j->in, i), 1);
  IS(__wrap_pion_chan_recv(j->in, &v), 1);
  j->got = v;
}
static void *has_one_alone(void *p) { /* a thread with a task, and nobody else has been at that one: so it takes no lock (but on macOS) */
  call *a = p;
  fjob j = {.f = takes_its_own, .io = (pion_aio_open)(PION_AIO_FIBERS, 1, 1), .in = a->c};
  IS(pion_aio_group_enter(j.io), 0);
  fgo(&j);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(j.io), 0);
  a->r = 1, a->v = j.got;
  return NULL;
}
/* By a thread without tasks: one that has some wakes the next one too where their turns take long (`long_way`), as they seem to on a machine with much to do. */
static int64_t in_passing(chan *c, int64_t v, void *(*f)(void *)) {
  call a;
  pthread_t t;
  begins_at(c, v, &a, &t, f);
  CHECK(!pthread_join(t, NULL) && a.r == 1);
  return a.v;
}
static void grows_there(void *p) { (void)p; for (int k = 1; k <= MANY; k++) IS(__wrap_pion_chan_send(g_from.way[TAKES_GROWN_THERE], k), 1); }
static void test_fork_channels(int32_t mode, int32_t cores, int by_task, int bare) {
  uint64_t all = bare ? pion_aio_test_parties(0) : 0;
  int64_t io = g_from.io = (pion_aio_open)(mode, 100, cores), v;
  fjob j[FIRST_ALL + 1][2][AT_EACH], f = {.f = has_channels_there, .io = io, .out = by_task ? CHAN(1) : NULL};
  call a[FIRST_ALL + 1][2], b[ON_THE_WAY][3];
  pthread_t t[FIRST_ALL + 1][2], u[ON_THE_WAY][3];
  CHECK(io > 0);
  g_from.stops = g_from.stopped = g_from.over = g_waits = 0;
  chan *slow = CHAN(1);
  feed_chan_took(slow, 4000000, 1); /* who waited there took long: the child begins anew with that as well */
  g_waits = 0;
  pion_aio_test_gap(stays_on_its_way);
  IS(pion_aio_group_enter(io), 0);
  for (int by = 0; by <= FIRST_ALL; by++) for (int full = 0; full < 2; full++) {
    chan *c = g_from.c[by][full] = by == FIRST_SEND && !full ? slow : chan_after(1, full ? "7" : "");
    for (int i = 0; i < AT_EACH; i++) { j[by][full][i] = (fjob){.f = waits_at_one, .io = io, .in = c, .nth = full}; fgo(&j[by][full][i]); }
    begins_at(c, 8, &a[by][full], &t[by][full], full ? sends_one : takes_one);
  }
  while (g_waits < (FIRST_ALL + 1) * 2 * (AT_EACH + 1)) IS(pion_aio_sleep(io, 1), 0);
  for (int i = 0; i < ON_THE_WAY; i++) {
    const int things = i == TAKES_THING, woken = i >= WOKEN_TO_TAKE, sends = i == WOKEN_TO_SEND, before = g_waits;
    chan *c = g_from.way[i] = things ? __wrap_pion_chan_new(3, 1) : chan_after(i <= TAKES_GROWN_THERE ? 0 : 3, sends ? "123" : i == WOKEN_TO_TAKE ? "5-" : "");
    for (int k = 1; i == TAKES_OUT && k <= MANY; k++) IS(__wrap_pion_chan_send(c, k), 1);
    if (i == TAKES_GROWN_THERE) pion_rc_dec(pion_alloc(8, 8, grows_there));
    for (int k = 0; things && k < 3; k++) { IS(__wrap_pion_chan_send(c, v = thing()), 1); let_go(v); }
    if (!woken) g_from.stops = 47;
    for (int k = 0; k < (woken ? 3 : 1); k++) begins_at(c, 8, &b[i][k], &u[i][k], sends ? sends_one : i == TAKES_ITS_OWN ? has_one_alone : takes_one);
    for (int k = 0; woken && k < 2; k++) { /* what comes second is left for the one that is on its way: once it is back it looks */
      if (!k) { UNTIL(g_waits == before + 3 && others_sleep()); g_from.stops = 3; } /* or the first one is told before it sleeps, and does not come by there */
      IS(in_passing(c, 5 + k, sends ? takes_one : sends_one), sends ? 1 + k : 5 + k);
      UNTIL(g_from.stopped == i + 1);
    }
    UNTIL(g_from.stopped == i + 1);
  }
  if (by_task) { fgo(&f); comes_out(f.out, 1); }
  else has_channels_there(&f);
  g_from.over = 1;
  for (int by = 0; by <= FIRST_ALL; by++) for (int full = 0; full < 2; full++) for (int i = 0; i <= AT_EACH; i++) {
    if (full) comes_out(g_from.c[by][full], i ? 8 : 7);
    else IS(__wrap_pion_chan_send(g_from.c[by][full], 5), 1);
  }
  pion_aio_group_exit();
  if (by_task) pion_rc_dec(f.out);
  for (int by = 0; by <= FIRST_ALL; by++) for (int full = 0; full < 2; full++) {
    CHECK(!pthread_join(t[by][full], NULL) && a[by][full].r == 1 && a[by][full].v == (full ? 8 : 5));
    for (int i = 0; i < AT_EACH; i++) IS(j[by][full][i].got, full ? 8 : 5);
    IS(all_out_of(g_from.c[by][full]), full ? 8 : 0);
    pion_rc_dec(g_from.c[by][full]);
  }
  IS(__wrap_pion_chan_send(g_from.way[WOKEN_TO_TAKE], 7), 1); /* for the third one */
  comes_out(g_from.way[WOKEN_TO_SEND], 3);
  for (int i = 0; i < ON_THE_WAY; i++) {
    for (int k = 0; k < (i >= WOKEN_TO_TAKE ? 3 : 1); k++) CHECK(!pthread_join(u[i][k], NULL) && b[i][k].r == 1);
    if (i == TAKES_THING) let_go(b[i][0].v);
    else if (i == WOKEN_TO_TAKE) IS(b[i][0].v + b[i][1].v + b[i][2].v, 5 + 6 + 7);
    else if (i != WOKEN_TO_SEND) IS(b[i][0].v, 1);
    for (int k = 2; i <= TAKES_GROWN_THERE && k <= MANY; k++) comes_out(g_from.way[i], k);
    if (i != TAKES_THING) IS(all_out_of(g_from.way[i]), i == WOKEN_TO_SEND ? 888 : i == TAKES_ITS_OWN ? 23 : 0);
    pion_rc_dec(g_from.way[i]);
  }
  IS(g_things, 0);
  IS(pion_aio_shutdown(io), 0);
  pion_aio_test_gap(NULL);
  IS(!bare || pion_aio_test_parties(all) == 0, 1);
}
/* A program may use channels alone, so whoever makes the first one hears of a `fork` from there on. Nothing has opened an `Io` yet as this runs, unless it runs again. */
static void sends_to_itself(void) {
  IS(__wrap_pion_chan_try_send(g_from.way[0], 5), 1);
  IS(all_out_of(g_from.way[0]), 5);
}
static void test_fork_without_io(void) {
  chan *c = g_from.way[0] = CHAN(1);
  call a;
  pthread_t t;
  watch_waits();
  begins_at(c, 0, &a, &t, takes_one);
  until_waits(1);
  fork_does(NULL, sends_to_itself);
  IS(__wrap_pion_chan_send(c, 3), 1);
  CHECK(!pthread_join(t, NULL) && a.r == 1);
  IS(a.v, 3);
  pion_rc_dec(c);
}
/* Whoever finds that another thread has put it right has all that this one wrote before, though no lock is taken for that. Nothing else puts the two in an order here, so ThreadSanitizer tells. */
static struct { int64_t wrote; _Atomic int32_t done; } g_put_right; /* the first one is no atomic for that */
static void *puts_right(void *c) {
  g_put_right.wrote = 5;
  __wrap_pion_chan_try_send(c, 5);
  atomic_store_explicit(&g_put_right.done, 1, memory_order_relaxed);
  return NULL;
}
static void test_channel_put_right(void) {
  chan *c = CHAN(1);
  pthread_t t;
  g_put_right.wrote = g_put_right.done = 0;
  pion_aio_test_chan_old(c);
  CHECK(!pthread_create(&t, NULL, puts_right, c));
  UNTIL(atomic_load_explicit(&g_put_right.done, memory_order_relaxed));
  pion_aio_test_inside(c, -1); /* only looks whether it knows it, and whose it is */
  IS(g_put_right.wrote, 5);
  CHECK(!pthread_join(t, NULL));
  IS(all_out_of(c), 5);
  pion_rc_dec(c);
}
#if defined(__APPLE__) && !defined(__SANITIZE_THREAD__)
/* macOS copies the memory piece by piece while other threads go on. So none of them may change a channel meanwhile, nor give back what it has just taken out of one: the child would find it there all the same. Here they
 * go on as far as they can once whoever forks has all locks: one comes to a channel just then, and another one is in the middle of taking something out of its own. Whoever forks may be at both and waits for nobody. */
enum { COMES_THEN, IS_AT_IT, MEANWHILE };
static struct { chan *c[MEANWHILE]; _Atomic int32_t goes, waits, over; } g_meanwhile;
static void waits_meanwhile(int32_t at) {
  if (at == 49) g_meanwhile.waits++;
  stays_on_its_way(at);
}
static void *takes_meanwhile(void *p) {
  call *a = p;
  if (a->c == g_meanwhile.c[COMES_THEN]) UNTIL(g_meanwhile.goes);
  takes_one(a);
  let_go(a->v);
  g_meanwhile.over++;
  return NULL;
}
static void go_on_meanwhile(void) {
  g_from.over = g_meanwhile.goes = 1;
  UNTIL(g_meanwhile.waits + g_meanwhile.over == MEANWHILE);
  IS(g_meanwhile.over, 0);
  for (int i = 0; i < MEANWHILE; i++) IS(__wrap_pion_chan_try_send(g_meanwhile.c[i], 0), 1);
}
static void has_what_lay_there(void) {
  int64_t v;
  for (int left = 5; left >= 3; left--) {
    IS(__wrap_pion_chan_recv(g_meanwhile.c[COMES_THEN], &v), 1);
    let_go(v);
    IS(g_things, left);
  }
  comes_out(g_meanwhile.c[COMES_THEN], 0);
  for (int i = 0; i < MEANWHILE; i++) {
    IS(__wrap_pion_chan_recv_timeout(g_meanwhile.c[i], 0, &v), -1);
    IS(__wrap_pion_chan_send(g_meanwhile.c[i], 0), 1);
    comes_out(g_meanwhile.c[i], 0);
  }
}
static void test_fork_meanwhile(void) {
  call a[MEANWHILE];
  pthread_t t[MEANWHILE];
  int64_t v;
  g_from.stopped = g_from.over = g_meanwhile.goes = g_meanwhile.waits = g_meanwhile.over = 0;
  g_from.stops = 47;
  pion_aio_test_gap(waits_meanwhile);
  for (int i = 0; i < MEANWHILE; i++) {
    chan *c = g_meanwhile.c[i] = __wrap_pion_chan_new(0, 1);
    for (int k = 0; k < 3; k++) { IS(__wrap_pion_chan_send(c, v = thing()), 1); let_go(v); }
    begins_at(c, 0, &a[i], &t[i], takes_meanwhile);
  }
  UNTIL(g_from.stopped);
  g_amid_fork = go_on_meanwhile;
  pid_t child = forks();
  g_amid_fork = NULL;
  child_does(child, has_what_lay_there);
  for (int i = 0; i < MEANWHILE; i++) {
    CHECK(!pthread_join(t[i], NULL) && a[i].r == 1);
    pion_rc_dec(g_meanwhile.c[i]);
  }
  IS(g_things, 0);
  pion_aio_test_gap(NULL);
}
#endif
/* By name the thread that opened the group runs its tasks, too; as by default it has no part in that, and one that keeps its thread for itself is held there. */
static void test_fork_among_tasks(void) {
  for (int i = TSAN && ON_MAC ? 3 : 0; i < 4; i += TSAN ? 3 : 1) {
    int32_t mode = i < 2 ? PION_AIO_FIBERS : PION_AIO_AUTO, cores = i & 1 ? 3 : 1;
    RUN(test_fork_alone(mode, cores));
    RUN(test_fork_ends(mode, cores));
    RUN(test_fork_in_release(mode, cores));
    for (int by_task = 0; by_task < 2; by_task++) RUN(test_fork_channels(mode, cores, by_task, 0));
    if (mode == PION_AIO_FIBERS) RUN(test_fork_channels(mode, cores, i & 1, 1)); /* and as if there were more threads with tasks than have a bit of their own */
#if !defined(__SANITIZE_THREAD__)
    RUN(test_fork_stops(mode, cores));
    RUN(test_fork_amid_its_end(mode, cores));
#endif
  }
#if !defined(__SANITIZE_THREAD__)
  RUN(test_fork_kept());
#endif
  if (!(TSAN && ON_MAC)) RUN(test_fork_channels(PION_AIO_THREADS, 1, 1, 0));
  RUN(test_channel_put_right());
}
#if !defined(__SANITIZE_THREAD__)
/* What a task gave to `io.blocking` has nobody to come back to there, since the task is in the parent alone. */
static void comes_back(void *p) {
  int how;
  (void)p;
  pid_t child = forks();
  if (!child) {
    alarm(20);
    return;
  }
  CHECK(waitpid(child, &how, 0) == child && WIFSIGNALED(how));
  raise(WTERMSIG(how));
}
static void goes_out_there(fjob *j) { go_outside(comes_back, &(seen){.io = j->io}); }
static void one_comes_back(void) {
  fjob j = {.f = goes_out_there, .io = pion_aio_open(PION_AIO_FIBERS, 10)};
  IS(pion_aio_group_enter(j.io), 0);
  fgo(&j);
  pion_aio_group_exit();
}
static void test_fork_comes_back(void) { ends_with(one_comes_back, "in the child of a `fork` a function came back that a task gave to `io.blocking`"); }
#endif

#if !defined(__SANITIZE_THREAD__)
/* ---- Who waits ---- */
/* Tasks of two threads wait for the same `Mutex`, by turns, and none of them is in the child: whoever lets go of it there calls nobody, and can have it again. Tasks that the child starts get in line for it as
 * anywhere. */
static struct { lock m; _Atomic int32_t there; int64_t io; fjob here[2], j[2]; } g_one;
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
static void its_own_get_it(void) {
  __wrap_pion_mutex_unlock(&g_one.m);
  __wrap_pion_mutex_lock(&g_one.m);
  for (int i = 0; i < 2; i++) { g_one.j[i] = (fjob){.f = gets_it, .io = g_one.io}; fgo(&g_one.j[i]); }
  IS(pion_aio_sleep(g_one.io, 1), 0);
  IS(g_one.j[0].got + g_one.j[1].got, 0);
  __wrap_pion_mutex_unlock(&g_one.m);
  pion_aio_group_exit();
  IS(g_one.j[0].got + g_one.j[1].got, 2);
  IS(g_one.here[0].got + g_one.here[1].got, 0);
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
  fork_does(NULL, its_own_get_it);
  both_get_it();
  CHECK(!pthread_join(t, NULL));
  IS(pion_aio_shutdown(g_one.io), 0);
}
/* The first one of the line is called, so the lock is free and kept for it. But neither that one nor any other is in the child, where nobody would come for it any more: whoever wants it there has it. */
static void nobody_is_left(void) { /* so it is kept for nobody */
  IS(pion_aio_test_lock_line(&g_line.m, NULL, NULL), 0);
  IS(pion_aio_test_kept(), 0);
}
static void it_is_free(void) {
  const int32_t had = g_line.n;
  nobody_is_left();
  has_it_once(9);
  pion_aio_group_exit();
  IS(g_line.n, had + 1);
  nobody_is_left();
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
      fork_does(NULL, it_is_free);
    } else usleep(1000);
    IS(pion_aio_group_enter(io), 0);
    fgo(&j[2]);
    if (sure == 2) {
      IS(pion_aio_check(io), 0);
      IS(pion_aio_test_lock_line(&g_line.m, NULL, NULL), 3);
      fork_does(NULL, it_is_free);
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
  fork_does(NULL, it_is_free);
  pion_aio_group_exit();
  line_was("2");
  IS(pion_aio_shutdown(io), 0);
}
/* One was called here and is not there yet (1), so whoever stands behind it was passed over (2). In the child the lock waits for neither. */
static void *had_it(void *p) { had_here(NULL); return p; }
static void elsewhere(void) { /* somebody has it for a moment */
  pthread_t t;
  CHECK(!pthread_create(&t, NULL, had_it, NULL) && !pthread_join(t, NULL));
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
      fork_does(NULL, it_is_free);
    }
    pion_aio_group_exit();
    line_was(g_line.who[0] ? "102" : "012");
  }
  IS(pion_aio_shutdown(io), 0);
}
/* Whatever has become of the line by then, with some that were called before, passed over, or came in vain: the thread that forks has the lock, and once it lets go of it in the child, it is free. */
static _Atomic int g_had_enough;
static void wants_it_on(fjob *j) {
  for (unsigned x = (unsigned)j->a; !atomic_load(&g_had_enough); works((int)any(&x, 20))) {
    __wrap_pion_mutex_lock(&g_line.m);
    works((int)any(&x, 20));
    __wrap_pion_mutex_unlock(&g_line.m);
  }
}
static void *wants_it_there(void *p) { wants_it_on(p); return NULL; }
static void it_is_let_go_of(void) {
  __wrap_pion_mutex_unlock(&g_line.m);
  it_is_free();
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
    fork_does(NULL, it_is_let_go_of);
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
/* Something waits for a byte, and behind the `fork` the parent begins one more of these. Then the child does so too, at a third connection. It hears
 * of that one alone, and the parent misses nothing. With io_uring both would prepare what is next at the same place, in memory that is one and the
 * same in both. A batch of the parent's gives an error there. */
static struct { int64_t io, l, u, b, c[3]; int raw[3], shared; fjob j[3]; } g_both; /* shared: as `test_as_child` has it */
static void waits_begin(int32_t mode) {
  memset(g_both.j, 0, sizeof g_both.j); /* another section may have been here before */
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
  int32_t shown;
  g_both.j[i] = (fjob){.f = gets_byte, .io = g_both.io, .a = g_both.c[i]};
  fgo(&g_both.j[i]);
  int32_t asks = pion_aio_test_asks(&shown);
  IS(pion_aio_check(g_both.io), 0);
  IS(g_both.j[i].got, 0);
  IS(pion_aio_test_asks(&shown), asks); /* so a ring has only prepared it */
}
static void parent_waits(void) { one_waits(1); }
static void child_waits(void) {
  one_waits(2);
  IS(pion_aio_sleep(g_both.io, 1), 0);
  CHECK(put(g_both.raw[2], "x", 1) == 1);
  pion_aio_group_exit();
  for (int i = 0; i < 3; i++) IS(g_both.j[i].got, i == 2);
}
static void test_fork_tasks(void) {
  waits_begin(PION_AIO_FIBERS);
  IS(pion_aio_group_enter(g_both.io), 0);
  one_waits(0);
  fork_does(parent_waits, child_waits);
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
/* It was woken just before, and its thread has not looked yet. In the child it is not there, so it has no turn. */
static void got(int64_t what) {
  pion_aio_group_exit();
  IS(g_rung.got, what);
}
static void got_nothing(void) { got(0); }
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
  fork_does(NULL, got_nothing);
  got(7);
  pion_rc_dec(g_rung.c);
  IS(pion_aio_shutdown(j.io), 0);
}
/* What another thread does for a task here while this one forks: that file is not open in the child, and its number may be that of one of the child's own. The task is not there to use it, and in the parent it
 * goes on. */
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
static void is_not_there(void) {
  for (int i = 0; i < 100; i++) IS(pion_aio_check(g_rung.io), 0);
  IS(pion_aio_sleep(g_rung.io, 1), 0);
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
  child_does(child, is_not_there);
  if (!j->a) CHECK(!pthread_join(t, NULL));
}
static void test_fork_amid(void) {
  pion_aio_test_takes(0); /* else the other one may be at another thread by then */
  pion_aio_test_gap(opens_amid);
  for (int i = ON_MAC; i < 4; i += 1 + ON_MAC) { /* there nobody can say anything just then (`g_copier`) */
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
/* What its thread knew of the others is of no use there: whether it was told that its turns take long, and asks the kernel as it looks (`stall_watch`), whether one took long the last time, and is measured as
 * it goes on out of a ring (`turn_begins`), and when it looks next whom it could give away (`sched_share`). The child begins anew with all that, and it is as in the parent: so in each of these tests the child
 * does the same from the start, while the parent is in the middle of it (`amid`). */
static void one_is_long(void (*amid)(void)) {
  pthread_t t;
  g_rung.j = (fjob){.f = gets_seven, .io = g_rung.io};
  g_rung.c = CHAN(1);
  IS(pion_aio_group_enter(g_rung.io), 0);
  fgo(&g_rung.j);
  while (pion_aio_test_ready() > 0) IS(pion_aio_check(g_rung.io), 0); /* until it waits */
  UNTIL(pion_aio_test_look_told() == 2);
  if (amid) fork_does(NULL, amid);
  CHECK(!pthread_create(&t, NULL, says_seven, NULL));
  while (!g_rung.j.got) IS(pion_aio_check(g_rung.io), 0);
  CHECK(!pthread_join(t, NULL));
  pion_aio_group_exit();
  IS(g_rung.j.got, 7);
  pion_rc_dec(g_rung.c);
}
static void one_is_long_there(void) {
  pion_aio_group_exit();
  one_is_long(NULL);
}
static void test_fork_long(void) {
  CHECK((g_rung.io = pion_aio_open(PION_AIO_FIBERS, 10)) > 0);
  one_is_long(one_is_long_there);
  IS(pion_aio_shutdown(g_rung.io), 0);
}
static void one_took_long(void (*amid)(void)) {
  fjob j = {.f = gets_seven, .io = g_rung.io};
  g_rung.c = CHAN(1);
  IS(pion_aio_group_enter(j.io), 0);
  pion_aio_test_quick(0); /* whom somebody wakes lies in the ring */
  fgo(&j);
  pion_aio_test_tick(1000000); /* for each turn */
  pion_aio_test_long(1);
  for (int i = 0; i < 3; i++) IS(pion_aio_check(j.io), 0); /* until it waits */
  pion_aio_test_tick(0);
  if (amid) fork_does(NULL, amid);
  pion_aio_test_long(0);
  IS(__wrap_pion_chan_send(g_rung.c, 7), 1);
  for (int i = 0; i < 3; i++) IS(pion_aio_check(j.io), 0); /* it has its turn, and there are two more looks */
  CHECK(pion_aio_test_long(0) >= 1); /* `stall_watch` may tell it so in between */
  pion_aio_group_exit();
  IS(j.got, 7);
  pion_rc_dec(g_rung.c);
}
static void one_took_long_there(void) {
  pion_aio_group_exit();
  one_took_long(NULL);
}
static void test_fork_took_long(void) {
  CHECK((g_rung.io = (pion_aio_open)(PION_AIO_FIBERS, 10, 2)) > 0);
  pion_aio_test_threads_left(0); /* nobody else is there to take it */
  one_took_long(one_took_long_there);
  pion_aio_test_threads_left(-1);
  IS(pion_aio_shutdown(g_rung.io), 0);
}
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
/* That look is with its next turn here, since the last round took 100 ms (`LAP_MOST`), and without a ring it asks then, as somebody waits for a byte (`ask_rests`). None can be hired, so all stay at it. */
static void one_shares(int waits, void (*amid)(void)) {
  for (int i = 0; i < 2; i++) g_talk[i] = CHAN(1);
  fjob j = {.f = answers_seven, .io = g_both.io, .in = g_talk[0], .out = g_talk[1]};
  IS(pion_aio_group_enter(g_both.io), 0);
  one_waits(waits);
  while (pion_aio_test_ready() > 0) IS(pion_aio_check(g_both.io), 0);
  pion_aio_test_lap(-1, NULL); /* a round begins with the next turn */
  UNTIL(pion_aio_test_look_told() == 2);
  fgo(&j);
  one_answer(1);
  nap(100);
  UNTIL(pion_aio_test_look_told() == 2);
  if (amid) fork_does(NULL, amid);
  one_answer(0);
  CHECK(put(g_both.raw[waits], "x", 1) == 1);
  pion_aio_group_exit();
  IS(g_both.j[waits].got, 1);
  for (int i = 0; i < 2; i++) pion_rc_dec(g_talk[i]);
}
static void one_shares_there(void) {
  pion_aio_group_exit();
  one_shares(2, NULL);
}
static void test_fork_apart(void) {
  g_cores = 4;
  waits_begin(PION_AIO_FIBERS);
  g_cores = 1;
  pion_aio_test_threads_left(0);
  one_shares(0, one_shares_there);
  pion_aio_test_threads_left(-1);
  waits_end();
}
static void test_fork_unlisted(void) { ends_with(pion_aio_test_lock_unlisted, "belongs into `g_shared`"); }
static void test_fork_order(void) { ends_with(pion_aio_test_lock_backwards, "`&g_table_lock` is taken by a thread that has `&g_lines[0]`"); }
static void test_fork_says(void) { ends_with(pion_aio_test_lock_says, "something is said by a thread that has `&g_table_lock`"); }
#endif
static int64_t one_more(int i) { return pion_aio_batch_submit(g_both.b, PION_AIO_RECV, g_both.c[i], buf_of(g_both.b), 0, -1, 0, i); }
static void parent_submits(void) { CHECK(one_more(1) > 0); }
static const void *g_bufs; /* where those of the batch lie in the parent */
static int g_bufs_there;   /* and in the child as well: a container refused what keeps them from it */
#ifdef __linux__
static int is_mapped(const void *page) {
  unsigned char in;
  return !mincore((void *)(uintptr_t)page, 1, &in);
}
#endif
/* The number of what is gone goes to what is opened next, which stays open when the child closes what it was a part of. */
static void child_submits(void) {
  pion_aio_done d;
  int fd[64], n = 0, had;
  while (n < 64 && (n < 8 || fd[n - 1] < 200)) CHECK((fd[n++] = dup(2)) >= 0);
  IS(one_more(2), -EBADF);
  IS(pion_aio_batch_wake(g_both.b), -EBADF);
  IS(pion_aio_batch_wait(g_both.b, &d, 1, 10), -EBADF);
  /* Its buffers stayed with the parent, or what comes into them there could be lost. */
  int64_t buf = buf_of(g_both.b);
  char c = 0;
  IS(pion_aio_batch_copy_in(g_both.b, buf, 0, "x", 1), -EBADF);
  IS(pion_aio_batch_copy_out(g_both.b, buf, 0, &c, 1), -EBADF);
#ifdef __linux__
  /* So nothing lies in their place here, and what comes to lie there is not the batch's when it is closed. */
  char *there = NULL;
  IS(is_mapped(g_bufs), g_bufs_there);
  if (!g_bufs_there) CHECK((there = mmap((void *)(uintptr_t)g_bufs, 64, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)) == g_bufs);
#endif
  had = count_fds();
  pion_aio_batch_close(g_both.b);
#ifdef __linux__
  IS(is_mapped(g_bufs), !g_bufs_there);
  if (there) {
    *(volatile char *)there = 1;
    CHECK(!munmap(there, 64));
  }
#endif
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
static void test_fork_batch(int refused) {
  waits_begin(g_mode);
  if (g_mode == PION_AIO_FIBERS) IS(pion_aio_group_enter(g_both.io), 0);
#ifdef __linux__
  pion_aio_test_refuse_apart(EPERM, refused);
#endif
  g_bufs_there = refused;
  g_both.b = pion_aio_batch_open(g_both.io, 8, 64);
  g_bufs = pion_aio_test_bufs(g_both.b);
  int had = count_fds();
  CHECK(one_more(0) > 0);
  /* So that `child_submits` finds what it waits with: a thread of the pool begins with that now, and a ring has tried it first. */
  if (g_mode == PION_AIO_THREADS) UNTIL(count_fds() == had + 1 + g_both.shared);
  if (g_both.shared && has_ring()) IS(pion_aio_batch_wait(g_both.b, &(pion_aio_done){0}, 1, 1), 0);
  g_some_come++;
  fork_does(parent_submits, child_submits);
  g_some_come--;
  bytes_come();
  for (int i = 0; i < 2; i++) IS(one(g_both.b).res, 1);
  pion_aio_batch_close(g_both.b);
  if (g_mode == PION_AIO_FIBERS) pion_aio_group_exit();
  waits_end();
}

/* One from before is still one of its Io's in the child, with what is under way in it, until it is closed there. Behind that the Io is as a new one. */
static struct { int64_t io, b[2]; } g_open_batches;
static void has_two_batches(void) {
  int64_t io = g_open_batches.io;
  IS(pion_aio_test_batches(io), 2);
  IS(pion_aio_test_parked(io), 0); /* nobody asks that one any more */
  pion_aio_batch_close(g_open_batches.b[0]);
  IS(pion_aio_test_batches(io), 1);
  int64_t another = TSAN ? 0 : pion_aio_batch_open(io, 1, 1), as = io_open(1); /* its ring is kept, and a thread looks after those, but with TSan the child may begin none */
  CHECK(TSAN || another > 0);
  IS(pion_aio_test_batches(io), TSAN ? 1 : 2);
  pion_aio_batch_close(g_open_batches.b[1]);
  pion_aio_batch_close(another);
  IS(pion_aio_test_batches(io), 0);
  IS(pion_aio_test_unlike(io, as), 0);
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_shutdown(as), 0);
}
static void test_fork_batches(void) {
  int64_t before = io_open(1), io = g_open_batches.io = io_open(1), l = pion_aio_listen(io, "127.0.0.1", 9, 0), c;
  int raw;
  IS(pion_aio_shutdown(before), 0); /* the next handle gets its place, so one of the two stands in front of their Io, and the other one behind it */
  for (int i = 0; i < 2; i++) CHECK((g_open_batches.b[i] = pion_aio_batch_open(io, 1, 1)) > 0);
  c = pair(io, l, &raw);
  buf_of(g_open_batches.b[0]);
  CHECK(put(raw, "x", 1) == 1);
  CHECK(pion_aio_batch_submit(g_open_batches.b[0], PION_AIO_RECV_ALL, c, 0, 0, 0, 0, 0) > 0);
  while (!pion_aio_test_parked(io)) IS(pion_aio_batch_wait(g_open_batches.b[0], &(pion_aio_done){0}, 1, 1), 0); /* there is no room for what came */
  g_worn = io;
  fork_does(NULL, has_two_batches);
  g_worn = 0;
  for (int i = 0; i < 2; i++) pion_aio_batch_close(g_open_batches.b[i]);
  hang_up(raw);
  pion_aio_close(io, c);
  pion_aio_close(io, l);
  IS(pion_aio_shutdown(io), 0);
}
/* Nothing of a fake one is the system's, so both go on with all of it, in the order that was asked for. The first of the three has no room for what came until then. */
static struct { int64_t io, b, c[3], buf[2]; } g_fake;
static void fake_gets(int i, int32_t kind) { CHECK(pion_aio_batch_submit(g_fake.b, kind, g_fake.c[i], i ? g_fake.buf[i - 1] : 0, 0, -1, 0, i) > 0); }
static void goes_on_in_order(void) {
  IS(pion_aio_test_batch(g_fake.b, 0), 0);
  IS(pion_aio_fake_feed(g_fake.io, g_fake.c[2], 0, "x", 1, 0), 0);
  fake_gets(2, PION_AIO_RECV);
  for (int i = 3; i-- > 0;) {
    pion_aio_done d = one(g_fake.b);
    IS(d.tag, i);
    IS(d.res, 1);
    pion_aio_batch_free(g_fake.b, d.buf);
  }
  pion_aio_batch_close(g_fake.b);
  IS(pion_aio_shutdown(g_fake.io), 0);
}
static void test_fork_fake(void) {
  g_fake.io = pion_aio_fake_open((int32_t[]){2, 1}, 2, 1);
  g_fake.b = pion_aio_batch_open(g_fake.io, 2, 1);
  for (int i = 0; i < 2; i++) g_fake.buf[i] = buf_of(g_fake.b);
  for (int i = 0; i < 3; i++) g_fake.c[i] = pion_aio_fake_conn(g_fake.io, 1);
  for (int i = 0; i < 2; i++) IS(pion_aio_fake_feed(g_fake.io, g_fake.c[i], 0, "x", 1, 0), 0);
  fake_gets(0, PION_AIO_RECV_ALL);
  IS(pion_aio_batch_wait(g_fake.b, &(pion_aio_done){0}, 1, 1), 0);
  IS(pion_aio_test_parked(g_fake.io), 1);
  fake_gets(1, PION_AIO_RECV);
  g_worn = g_fake.io;
  fork_does(NULL, goes_on_in_order);
  g_worn = 0;
  goes_on_in_order();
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
  g_some_come++;
  stayer s = does_and_stays(child_closes);
  if (parent == NOBODY) begin_there(&g_ours.w, BY_CALLS, -1);
  g_some_come--;
  comes_there(&g_ours.w);
  close_ours();
  for (int i = GETS; i <= FULL; i++) {
    reads_end(g_ours.raw[i]);
    hang_up(g_ours.raw[i]);
  }
  goes_now(s);
  IS(pion_aio_shutdown(g_ours.io), 0);
}
static void test_fork_open(void) {
  int its = g_mode == PION_AIO_FIBERS ? AS_TASKS : BY_CALLS;
  const int cases[][2] = { /* who waits in the parent, and who in the child */
    {its, NOBODY}, {BY_CALLS, its}, {BY_CALLS, IN_BATCH}, {IN_BATCH, SHUTS},
    {NOBODY, its}, {NOBODY, IN_BATCH}, {NOBODY, SHUTS}, {BY_CALLS, SHUTS}, {IN_BATCH, NOBODY},
  };
  for (int i = 0; i < FORKS(9, 4); i++) both_have(cases[i][0], cases[i][1]);
}
/* One is in the middle of sending something there, and another one waits until it is through. In the child neither stands in the way. */
static struct { int64_t io, c; int raw; } g_sends;
static void *sends_there(void *p) {
  sends_a_lot(p);
  return p;
}
static void sends_its_own(void) {
  char *into = malloc(2 * FILLS), x = 0;
  for (int got = 0, n; got < 2 * FILLS; got += n) CHECK((n = get(g_sends.raw, into, (size_t)(2 * FILLS - got))) > 0); /* those of the parent go on meanwhile */
  IS(pion_aio_send(g_sends.io, g_sends.c, "x", 1, -1), 0);
  CHECK(get(g_sends.raw, &x, 1) == 1 && x == 'x');
  free(into);
}
static void test_fork_sends(void) {
  pthread_t t[2];
  g_sends.io = io_open(2);
  int64_t l = pion_aio_listen(g_sends.io, "127.0.0.1", 9, 0);
  g_sends.c = stands_full(g_sends.io, l, &g_sends.raw);
  fjob j = {.io = g_sends.io, .a = g_sends.c};
  for (int i = 0; i < 2; i++) CHECK(!pthread_create(&t[i], NULL, sends_there, &j));
  g_some_come++;
  child_does(forks(), sends_its_own);
  g_some_come--;
  for (int i = 0; i < 2; i++) CHECK(!pthread_join(t[i], NULL));
  IS(j.got, 0);
  hang_up(g_sends.raw);
  IS(pion_aio_shutdown(g_sends.io), 0);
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
  RUN(test_fork_batch(0));
  g_both.shared = 0;
#endif
  int64_t io = io_open(64), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  RUN(test_standing_random(io, l));
  if (has_ring()) {
    pion_aio_test_refuse_uring(10);
    RUN(test_standing_random(io, l));
    pion_aio_test_refuse_uring(0);
  }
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
static struct { int64_t io; int32_t nth; _Atomic int32_t over; } g_any;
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
/* One task forks again and again while others do everything there is to do, some at its thread and some at others. In the child it goes on at once, whatever was half done, and so do those that it starts there.
 * Each file is as long as `a` says, so whoever gets another one sees that. */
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
  } while (!g_any.over);
}
static void is_busy(fjob *j) { do busy(j); while (!g_any.over); }
enum { OPEN = 64, OPEN_THERE = 8, FILES = 16 };
static void starts_mixed(int64_t io, fjob *j, int n, lock *m) {
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < n; i++) {
    j[i] = (fjob){.f = i % 4 ? opens_its_own : is_busy, .io = io, .a = i % 4 ? 100 + i % FILES : i / 4, .m = m};
    fgo(&j[i]);
  }
}
static void ends_mixed(const fjob *j, int n, const lock *m) { /* each busy one counts how often it had the lock */
  int64_t had = 0;
  pion_aio_group_exit();
  for (int i = 0; i < n; i += 4) had += j[i].got;
  IS(m->v, had);
}
static void does_the_same(void) {
  fjob j[OPEN_THERE];
  int fds[8];
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
  for (int i = 0; i < 8; i++) CHECK((fds[i] = open(g_path, O_RDONLY | O_CLOEXEC)) >= 0);
  g_any.over = 1;
  starts_mixed(g_any.io, j, OPEN_THERE, &m);
  ends_mixed(j, OPEN_THERE, &m);
  if (g_any.nth % 5 == 0) needs_all(3);
  for (int i = 0; i < 8; i++) CHECK(!close(fds[i])); /* nobody has closed one that is not its own */
}
static void forks_often(fjob *j) {
  int had_others = 0;
  for (g_any.nth = 0; g_any.nth < 20; g_any.nth++) {
    IS(pion_aio_sleep(j->io, 1), 0);
    had_others += !pion_aio_test_alone();
    pid_t child = fork();
    CHECK(child >= 0);
    child_does(child, does_the_same);
  }
  g_any.over = 1;
  CHECK(had_others);
}
static void test_fork_opens(void) {
  char name[sizeof g_path + 20];
  int64_t io = g_any.io = pion_aio_open(PION_AIO_AUTO, OPEN + OPEN / 4 + 1); /* each busy one has another one now and then */
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
  fjob j[OPEN], forker = {.f = forks_often, .io = io};
  CHECK(io > 0);
  g_any.over = 0;
  for (int i = 0; i < FILES; i++) {
    int fd = open(as_long(name, 100 + i), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    CHECK(fd >= 0 && !ftruncate(fd, 100 + i) && !close(fd));
  }
  starts_mixed(io, j, OPEN, &m);
  fgo(&forker);
  ends_mixed(j, OPEN, &m);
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
  RUN(test_fork_sends());
  RUN(test_fork_fake());
  test_fork_among_tasks();
#if !defined(__SANITIZE_THREAD__)
  RUN(test_fork_older());
#ifdef __APPLE__
  RUN(test_fork_meanwhile());
#endif
  RUN(test_fork_comes_back());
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
