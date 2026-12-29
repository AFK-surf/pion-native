/* What a function in C does that the runtime calls in the middle of a release (`drop_fn`): the last count of an object went, and it is let go of. It may wait
 * for whatever a thread waits for. But until it is through no other task goes on at its thread, nor its own at another one, and nothing is made. The runtime that
 * these tests have ends the program as soon as one of these happens (`t_releases`). So what ends the wait comes from a thread that has no tasks.
 * A part of `pion_aio_fiber_test.h`; `pion_aio_held_test.h` has those whose others another thread takes over (`test_held_releases`). */
enum { SLEEPS_THERE, SLEEPS_FOR_NOTHING, FINDS_IT_LOCKED, SETS_WHAT_IS_LOCKED, FINDS_IT_FULL, FINDS_NOTHING, FINDS_NOTHING_YET, IS_TOLD_THE_END, JOINS_A_THREAD,
       WAITS_THERE, TRIES_IN_VAIN = WAITS_THERE, FILLS_IT, BRINGS_IN_THE_NEXT, DOES_THERE };
/* Who lets go: a task, or whoever opened the group; or a task that is over and lets go of its closure, which is all that is known where an older runtime does not
 * say that it is in the middle of a release. */
enum { AMID, OPENS_IT, OVER, OVER_UNSAID, LETS_GO };
/* And whether its others leave it: no; nor when another thread comes for them right behind the wait, where it is inside again; while it waits; before that; or it has to
 * give them away itself, since it is bound to its thread. */
enum { WITH_THEM, KEPT_BEHIND, LEFT_AS_IT_WAITS, LEFT_BEFORE, BOUND_THERE };
#define ALONE_THERE(left) ((left) > KEPT_BEHIND)
enum { MANY_THERE = 60 }; /* more than a channel has room for at first, so that it has to grow in there: twice */
static struct {
  int does, who, left;
  chan *c;
  lock m;
  int64_t n;
  _Atomic int began, turns, through, last, locked, back;
} g_there;
static void left_alone(void), keeps_them_all(void);
int32_t pion_aio_test_lock_line(void *m, int32_t *called, int32_t *sure);
static int is_alone_there(void);
static void counts_there(int32_t at) {
  if (at == 5 && t_releases) atomic_fetch_add(&g_held_up, 1);
  if (at != 33) return;
  atomic_store(&g_there.back, 1);
  if (g_there.left != KEPT_BEHIND) return;
  keeps_them_all();
  pion_aio_test_takes(0);
}
static void *lets_it_go_on(void *p) { /* once that one waits */
  int64_t v;
  if (g_there.does == FINDS_IT_LOCKED || g_there.does == SETS_WHAT_IS_LOCKED) {
    __wrap_pion_mutex_lock(&g_there.m);
    atomic_store(&g_there.locked, 1);
  }
  if (g_there.does > SLEEPS_THERE) UNTIL(atomic_load(&g_held_up) || pion_aio_test_lock_line(&g_there.m, NULL, NULL)); /* that is no part of a call, or nobody could take over there. Nor may anybody before it */
  UNTIL(atomic_load(&g_there.began));
  if (g_there.left == LEFT_AS_IT_WAITS || g_there.left == BOUND_THERE) {
    int had = atomic_load(&g_there.turns);
    if (g_there.left == LEFT_AS_IT_WAITS) pion_aio_test_takes(2);
    UNTIL(atomic_load(&g_there.turns) > had + 3 || atomic_load(&g_there.through)); /* they go on, so another thread came for them. One that sleeps saw that itself */
    pion_aio_test_takes(0);
  }
  switch (g_there.does) {
    case FINDS_IT_LOCKED: case SETS_WHAT_IS_LOCKED: __wrap_pion_mutex_set_and_unlock(&g_there.m, 5); break;
    case FINDS_IT_FULL: IS(__wrap_pion_chan_recv(g_there.c, &v), 1); IS(v, 1); break;
    case FINDS_NOTHING: case FINDS_NOTHING_YET: IS(__wrap_pion_chan_send(g_there.c, 3), 1); break;
    case IS_TOLD_THE_END: __wrap_pion_chan_close(g_there.c); break;
    default: break;
  }
  return p;
}
static void lets_go_on_there(void *p) { lets_it_go_on(p); }
static void does_there(void *p) { /* the function */
  chan *c = g_there.c;
  int64_t v = 0, me = this_thread();
  uint64_t tid = this_tid();
  pthread_t t;
  parray into = {.stride = 8};
  (void)p;
  if (g_there.left == LEFT_BEFORE) left_alone();
  atomic_store(&g_there.began, 1);
  switch (g_there.does) {
    case SLEEPS_THERE: do __wrap_pion_sleep_ms(NULL, 1); while (ALONE_THERE(g_there.left) && !is_alone_there()); break;
    case SLEEPS_FOR_NOTHING: do IS(__wrap_pion_chan_recv_timeout(c, 1, &v), -1); while (ALONE_THERE(g_there.left) && !is_alone_there()); break;
    case FINDS_IT_LOCKED: IS(__wrap_pion_mutex_lock(&g_there.m), 5); __wrap_pion_mutex_unlock(&g_there.m); break;
    case SETS_WHAT_IS_LOCKED: __wrap_pion_mutex_set(&g_there.m, 6); break;
    case FINDS_IT_FULL: IS(__wrap_pion_chan_send(c, 2), 1); break;
    case FINDS_NOTHING: IS(__wrap_pion_chan_recv(c, &v), 1); IS(v, 3); break;
    case FINDS_NOTHING_YET: IS(__wrap_pion_chan_recv_timeout(c, 60000, &v), 1); IS(v, 3); break;
    case IS_TOLD_THE_END: IS(__wrap_pion_chan_recv(c, &v), 0); break;
    case JOINS_A_THREAD: __wrap_pion_scope_spawn(&t, lets_go_on_there, NULL); __wrap_pion_scope_end(&t); break;
    case TRIES_IN_VAIN: /* anywhere else the others have a turn behind each of these */
      __wrap_pion_sleep_ms(NULL, 0);
      IS(__wrap_pion_chan_recv_timeout(c, 0, &v), -1);
      IS(__wrap_pion_chan_try_drain(c, &into, 1), 0);
      IS(__wrap_pion_chan_send(c, 1), 1);
      IS(__wrap_pion_chan_try_send(c, 1), -1);
      __wrap_pion_chan_close(c);
      IS(__wrap_pion_mutex_lock(&g_there.m), 0); /* nobody has it */
      __wrap_pion_mutex_unlock(&g_there.m);
      break;
    case FILLS_IT: for (int i = 0; i < MANY_THERE; i++) IS(__wrap_pion_chan_send(c, g_there.n++), 1); break;
    case BRINGS_IN_THE_NEXT: /* the task that sent 1 is woken, and would bring in the 2 that the next one waits to send. But it goes on only behind this */
      for (int i = 1; i <= 2; i++) { IS(__wrap_pion_chan_recv(c, &v), 1); IS(v, i); }
      break;
    default: break;
  }
  CHECK(me == this_thread() && tid == this_tid());
  if (ALONE_THERE(g_there.left)) CHECK(is_alone_there());
  if (g_there.who >= OVER) atomic_store(&g_there.through, 1);
}
static void *it_goes(void) { return pion_alloc(8, 8, does_there); }
static void takes_the_first(void) {
  int64_t v;
  if (g_there.does == BRINGS_IN_THE_NEXT) { IS(__wrap_pion_chan_recv(g_there.c, &v), 1); IS(v, 0); }
}
static void lets_go_amid(int64_t io) {
  if (g_there.left == BOUND_THERE) pion_aio_stay(1);
  takes_the_first();
  pion_rc_dec(it_goes());
  if (g_there.does == FILLS_IT) { /* what it got there is as good as any other to go on with, and the other way round */
    for (int i = 0; i < MANY_THERE; i++) IS(__wrap_pion_chan_send(g_there.c, g_there.n++), 1);
    pion_rc_dec(it_goes());
  }
  if (g_there.left == BOUND_THERE) pion_aio_stay(-1);
  IS(pion_aio_sleep(io, 1), 0); /* behind it all is as ever */
  CHECK(!ALONE_THERE(g_there.left) || !is_alone_there());
  atomic_store(&g_there.through, 1);
}
static void lets_go_in_a_task(fjob *j) { lets_go_amid(j->io); }
static void ends_over(void *o) {
  (void)o;
  UNTIL(atomic_load(&g_there.last)); /* or whoever started it would be the last one */
  pion_aio_task_end();
}
static void gets_on(fjob *j) { /* it could go on at any time */
  while (!atomic_load(&g_there.through)) {
    atomic_fetch_add(&g_there.turns, 1);
    IS(pion_aio_sleep(j->io, 0), 0);
  }
  if (j->out) IS(__wrap_pion_chan_send(j->out, 1), 1);
}
static void sends_behind(fjob *j) { IS(__wrap_pion_chan_send(j->in, j->nth), 1); }
static void release_there(int64_t io, int does, int who, int left) {
  chan *told = CHAN(1);
  fjob on[2] = {{.f = gets_on, .io = io, .out = told}, {.f = gets_on, .io = io}}, next[2], one = {.f = lets_go_in_a_task, .io = io};
  const int ends = does < JOINS_A_THREAD && (left == LEFT_AS_IT_WAITS || does > SLEEPS_FOR_NOTHING);
  pthread_t t;
  int64_t v;
  if (getenv("SHOW")) fprintf(stderr, "%d by %d, left %d\n", does, who, left);
  g_there.does = does;
  g_there.who = who;
  g_there.left = left;
  g_there.c = CHAN(does == FILLS_IT ? 0 : 1);
  g_there.m = (lock){.mu = PTHREAD_MUTEX_INITIALIZER};
  g_there.n = 0;
  atomic_store(&g_there.began, 0);
  atomic_store(&g_there.turns, 0);
  atomic_store(&g_there.through, 0);
  atomic_store(&g_there.last, 0);
  atomic_store(&g_there.locked, 0);
  atomic_store(&g_there.back, 0);
  atomic_store(&g_held_up, 0);
  atomic_store(&g_says_release, who != OVER_UNSAID);
  if (does == FINDS_IT_FULL) IS(__wrap_pion_chan_send(g_there.c, 1), 1);
  if (does == BRINGS_IN_THE_NEXT) IS(__wrap_pion_chan_send(g_there.c, 0), 1);
  if (ends) CHECK(!pthread_create(&t, NULL, lets_it_go_on, NULL));
  if (does == FINDS_IT_LOCKED || does == SETS_WHAT_IS_LOCKED) UNTIL(atomic_load(&g_there.locked));
  IS(pion_aio_group_enter(io), 0);
  watch_waits();
  for (int i = 0; i < 2 && does == BRINGS_IN_THE_NEXT; i++) {
    next[i] = (fjob){.f = sends_behind, .io = io, .in = g_there.c, .nth = i + 1};
    fgo(&next[i]);
    while (g_parks <= i) IS(pion_aio_sleep(io, 1), 0);
  }
  pion_aio_test_gap(counts_there);
  for (int i = 0; i < 2; i++) fgo(&on[i]);
  if (who == AMID) fgo(&one);
  else if (who == OPENS_IT) lets_go_amid(io);
  else {
    void *o = it_goes();
    takes_the_first();
    CHECK(pion_aio_task_start(io, (void *)(uintptr_t)ends_over, o, NULL, 0) > 0);
    pion_rc_dec(o);
    atomic_store(&g_there.last, 1);
  }
  IS(__wrap_pion_chan_recv(told, &v), 1); /* whoever opened the group is none that is over, so the others go on meanwhile */
  pion_aio_group_exit();
  if (ends) CHECK(!pthread_join(t, NULL));
  pion_aio_test_gap(NULL);
  atomic_store(&g_says_release, 1);
  if (does > SLEEPS_THERE && does < JOINS_A_THREAD && who != OPENS_IT && left < LEFT_BEFORE) CHECK(atomic_load(&g_there.back)); /* what the library does behind the wait it does inside */
  if (does == SETS_WHAT_IS_LOCKED) IS(g_there.m.v, 6);
  if (does == FILLS_IT) {
    IS(g_there.n, (who < OVER ? 3 : 1) * MANY_THERE);
    for (int64_t i = 0; i < g_there.n; i++) { IS(__wrap_pion_chan_recv_timeout(g_there.c, 0, &v), 1); IS(v, i); }
  }
  pion_rc_dec(g_there.c);
  pion_rc_dec(told);
}
static void test_released(int64_t io, int does, int who) { release_there(io, does, who, WITH_THEM); }
static void test_releases(int64_t io) {
  for (int who = 0; who < LETS_GO; who++)
    for (int does = 0; does < DOES_THERE; does++) RUN(test_released(io, does, who));
}
/* What a `Mutex` had is let go of behind its unlock, but in the same call, so before anybody here is called for the lock (`pion_mutex_set_and_unlock`). And that may wait for just the one who has it next.
 * Who sets it: a task that has it, one that stands in line for it itself, or a thread without tasks that has it. And whether the function waits by a call of the library, or for something that only it
 * knows. */
enum { SETS_ITS_OWN, SETS_ANY, SETS_FROM_OUTSIDE };
void pion_aio_test_second(int64_t ns), pion_aio_test_lock_times(int64_t comes, int64_t kept, int64_t stays, int64_t looks);
int32_t pion_aio_test_brisk(void);
static struct { int by_itself; lock m; chan *said; _Atomic int locked, had; } g_old;
static int32_t old_line(void) { return pion_aio_test_lock_line(&g_old.m, NULL, NULL); }
static void wants_the_next(void *p) {
  int64_t v;
  (void)p;
  if (g_old.by_itself) { UNTIL(atomic_load(&g_old.had)); return; }
  IS(__wrap_pion_chan_recv(g_old.said, &v), 1);
  IS(v, 1);
}
static void has_it_next(fjob *j) {
  (void)j;
  IS(__wrap_pion_mutex_lock(&g_old.m), 0);
  atomic_store(&g_old.had, 1);
  IS(__wrap_pion_chan_send(g_old.said, 1), 1);
  __wrap_pion_mutex_unlock(&g_old.m);
}
static void sets_its_own(fjob *j) {
  __wrap_pion_mutex_lock(&g_old.m);
  atomic_store(&g_old.locked, 1);
  if (j) while (!old_line()) IS(pion_aio_sleep(j->io, 1), 0);
  else UNTIL(old_line() && !pion_aio_test_brisk()); /* no thread has anything to do any more, so `stall_watch` looks only once a second */
  __wrap_pion_mutex_set_and_unlock(&g_old.m, 0);
}
static void sets_any(fjob *j) { (void)j; __wrap_pion_mutex_set(&g_old.m, 0); }
static void *sets_from_outside(void *p) { sets_its_own(NULL); return p; }
static void lets_go_of_old(int64_t io, int how, int by_itself) {
  fjob set = {.f = how == SETS_ANY ? sets_any : sets_its_own, .io = io}, next = {.f = has_it_next, .io = io};
  pthread_t t;
  g_old.by_itself = by_itself;
  g_old.m = (lock){.mu = PTHREAD_MUTEX_INITIALIZER, .v = (int64_t)(uintptr_t)pion_alloc(8, 8, wants_the_next), .obj = 1};
  g_old.said = CHAN(1);
  atomic_store(&g_old.locked, 0);
  atomic_store(&g_old.had, 0);
  pion_aio_test_lock_times(INT64_C(3600) * 1000000000, -1, -1, -1); /* whoever is called is not taken to be late, so that the one behind it does not get in first */
  if (how == SETS_ANY) __wrap_pion_mutex_lock(&g_old.m);
  if (how == SETS_FROM_OUTSIDE) {
    pion_aio_test_second(1000000);
    CHECK(!pthread_create(&t, NULL, sets_from_outside, NULL));
  }
  IS(pion_aio_group_enter(io), 0);
  if (how != SETS_FROM_OUTSIDE) fgo(&set);
  while (how == SETS_ANY ? !old_line() : !atomic_load(&g_old.locked)) IS(pion_aio_sleep(io, 1), 0);
  fgo(&next);
  if (how == SETS_ANY) {
    while (old_line() < 2) IS(pion_aio_sleep(io, 1), 0);
    __wrap_pion_mutex_unlock(&g_old.m);
  }
  pion_aio_group_exit();
  if (how == SETS_FROM_OUTSIDE) CHECK(!pthread_join(t, NULL));
  pion_aio_test_second(1000000000);
  pion_aio_test_lock_times(-1, -1, -1, -1);
  IS(g_old.m.v, 0);
  IS(atomic_load(&g_old.had), 1);
  if (by_itself) IS(chan_holds(g_old.said), 1);
  pion_rc_dec(g_old.said);
}
static void test_lets_go_of_old(int64_t io) {
  RUN(lets_go_of_old(io, SETS_ITS_OWN, 0));
  RUN(lets_go_of_old(io, SETS_ANY, 0));
  RUN(lets_go_of_old(io, SETS_FROM_OUTSIDE, 0));
  RUN(lets_go_of_old(io, SETS_ITS_OWN, 1));
  RUN(lets_go_of_old(io, SETS_ANY, 1));
  RUN(lets_go_of_old(io, SETS_FROM_OUTSIDE, 1));
}
/* At a thread that has no tasks it only matters that nothing is made. */
static void test_released_alone(void) {
  g_there.does = FILLS_IT;
  g_there.who = AMID;
  g_there.left = WITH_THEM;
  g_there.n = 0;
  g_there.c = CHAN(0);
  pion_rc_dec(it_goes());
  IS(chan_holds(g_there.c), MANY_THERE);
  pion_rc_dec(g_there.c);
}
/* With one core that a program asks for by name all tasks count as their thread. So where one of them has the lock, and waits, nothing would ever give it back. */
#if !defined(__SANITIZE_THREAD__) && !defined(_WIN32)
static lock g_kept_lock = {.mu = PTHREAD_MUTEX_INITIALIZER};
static void keeps_the_lock(fjob *j) {
  __wrap_pion_mutex_lock(&g_kept_lock);
  IS(pion_aio_sleep(j->io, 60000), 0);
}
static void wants_it_too(void *p) {
  (void)p;
  __wrap_pion_mutex_lock(&g_kept_lock);
}
static void wants_what_is_kept(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 10);
  fjob j = {.f = keeps_the_lock, .io = io};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  IS(pion_aio_sleep(io, 1), 0);
  pion_rc_dec(pion_alloc(8, 8, wants_it_too));
}
static void test_released_locked(void) { ends_with(wants_what_is_kept, "another task of this thread has it"); }
#endif
