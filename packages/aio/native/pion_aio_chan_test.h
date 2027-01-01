/* Pion's `Channel` as the library makes it (`pion_aio_chan.h`): a part of `pion_aio_fiber_test.h`. Every rule here belongs to
 * a line there without which the test hangs or fails. No test waits for a time to pass: it waits until the others are so far. */
static _Atomic int g_things;
static void thing_gone(void *o) { (void)o; g_things--; }
static int64_t thing(void) {
  g_things++;
  return (int64_t)(uintptr_t)pion_alloc(8, 4, thing_gone);
}
static void let_go(int64_t v) { pion_rc_dec((void *)(uintptr_t)v); }
static _Atomic int g_waits, g_parks; /* so many calls began to wait; so many times one lay down */
static void counts_waits(int32_t at) {
  if (at == 1) g_waits++;
  if (at == 5) g_parks++;
}
static void watch_waits(void) {
  g_waits = g_parks = 0;
  pion_aio_test_gap(counts_waits);
}
static void until_waits(int n) { UNTIL(g_waits >= n); }
static void until_parks(int n) { UNTIL(g_parks >= n); }
static unsigned any(unsigned *x, unsigned n) { /* below `n`; `*x` is never 0 */
  *x ^= *x << 13;
  *x ^= *x >> 17;
  *x ^= *x << 5;
  return *x % n;
}

/* ---- What the calls answer, for one thread ---- */
typedef struct { chan *c; int64_t v; int32_t r, ms; } call;
static void *sends_one(void *p) { call *a = p; a->r = __wrap_pion_chan_send(a->c, a->v); return NULL; }
static void *takes_one(void *p) {
  call *a = p;
  a->r = a->ms ? __wrap_pion_chan_recv_timeout(a->c, a->ms, &a->v) : __wrap_pion_chan_recv(a->c, &a->v);
  return NULL;
}
static void test_chan_order(void) {
  int64_t v, in = 0, out = 0;
  int32_t sizes[] = {1, 3, 16, 20, 0}; /* 0: without a limit */
  for (int k = 0; k < 5; k++) {
    chan *c = CHAN(sizes[k]);
    in = out = 0;
    IS(__wrap_pion_chan_recv_timeout(c, 0, &v), -1);
    for (int round = 0; round < 40; round++) { /* it goes round, and grows while its first one lies in the middle */
      for (int i = 0; i < 7 + round && (!sizes[k] || in - out < sizes[k]); i++) IS(__wrap_pion_chan_try_send(c, in++), 1);
      if (sizes[k] && in - out == sizes[k]) IS(__wrap_pion_chan_try_send(c, -1), -1);
      for (int i = 0; i < 5 && out < in; i++) { IS(__wrap_pion_chan_recv(c, &v), 1); IS(v, out++); }
    }
    __wrap_pion_chan_close(c);
    IS(__wrap_pion_chan_send(c, 1), 0);
    IS(__wrap_pion_chan_try_send(c, 1), 0);
    while (out < in) { IS(__wrap_pion_chan_recv_timeout(c, 0, &v), 1); IS(v, out++); } /* what was in it still comes */
    IS(__wrap_pion_chan_recv(c, &v), 0);
    IS(__wrap_pion_chan_recv_timeout(c, 1, &v), 0);
    pion_rc_dec(c);
  }
  chan *c = CHAN(1);
  int64_t from = now_us();
  IS(__wrap_pion_chan_recv_timeout(c, 3, &v), -1);
  CHECK(now_us() - from >= 3000);
  pion_rc_dec(c);
}
/* Whoever holds an object: its count goes up when it lies in the channel, and only then. */
static void test_chan_objects(void) {
  watch_waits();
  chan *c = __wrap_pion_chan_new(1, 1);
  int64_t first = thing(), late = thing(), v;
  call a = {.c = c, .v = late, .r = -1};
  pthread_t t;
  IS(__wrap_pion_chan_send(c, first), 1);
  let_go(first);
  IS(__wrap_pion_chan_try_send(c, late), -1);
  CHECK(!pthread_create(&t, NULL, sends_one, &a));
  until_waits(1);
  __wrap_pion_chan_close(c); /* it waits with its value, which stays its own */
  CHECK(!pthread_join(t, NULL));
  IS(a.r, 0);
  IS(g_things, 2);
  let_go(late);
  IS(g_things, 1);
  IS(__wrap_pion_chan_recv(c, &v), 1);
  IS(v, first);
  let_go(v);
  IS(g_things, 0);
  pion_rc_dec(c);
  c = __wrap_pion_chan_new(0, 1);
  for (int i = 0; i < 50; i++) { IS(__wrap_pion_chan_send(c, v = thing()), 1); let_go(v); }
  for (int i = 0; i < 3; i++) { IS(__wrap_pion_chan_recv(c, &v), 1); let_go(v); }
  IS(g_things, 47);
  pion_rc_dec(c); /* and what nobody took goes with it */
  IS(g_things, 0);
  /* Straight into the hand of one that waits. */
  c = __wrap_pion_chan_new(1, 1);
  a = (call){.c = c};
  watch_waits();
  CHECK(!pthread_create(&t, NULL, takes_one, &a));
  until_waits(1);
  IS(__wrap_pion_chan_send(c, v = thing()), 1);
  let_go(v);
  CHECK(!pthread_join(t, NULL));
  IS(a.v, v);
  IS(g_things, 1);
  let_go(a.v);
  IS(g_things, 0);
  pion_rc_dec(c);
}
/* Only the first of those that wait is called, and it calls the next: each has to get its own, also one that waits for so long at
 * most. */
static void test_chan_called_in_turn(void) {
  enum { SOME = 3 };
  chan *c = CHAN(SOME);
  call a[SOME];
  pthread_t t[SOME];
  int64_t sum = 0;
  watch_waits();
  for (int i = 0; i < SOME; i++) { a[i] = (call){.c = c, .ms = i & 1 ? 3600000 : 0}; CHECK(!pthread_create(&t[i], NULL, takes_one, &a[i])); }
  until_waits(SOME);
  for (int i = 0; i < SOME; i++) IS(__wrap_pion_chan_send(c, 10 << i), 1);
  for (int i = 0; i < SOME; i++) { CHECK(!pthread_join(t[i], NULL)); IS(a[i].r, 1); sum += a[i].v; }
  IS(sum, 70);
  pion_rc_dec(c);
}
/* A thread that waits sleeps, with a limit and without: it does not go round and round. */
static void test_chan_sleeps(void) {
  chan *c = CHAN(1);
  call a[2] = {{.c = c}, {.c = c, .ms = 3600000}};
  pthread_t t[2];
  watch_waits();
  for (int i = 0; i < 2; i++) CHECK(!pthread_create(&t[i], NULL, takes_one, &a[i]));
  until_parks(2);
  nap(20);
  CHECK(g_parks < 10); /* one may wake for nothing now and then */
  for (int i = 0; i < 2; i++) IS(__wrap_pion_chan_send(c, 7), 1);
  for (int i = 0; i < 2; i++) { CHECK(!pthread_join(t[i], NULL)); IS(a[i].v, 7); }
  pion_rc_dec(c);
}
/* It takes what lies there, not what the others bring once there is room, and as many of those then come in. */
static void flat_gone(void *o) { let_go(((int64_t *)o)[1]); }
static void test_chan_drain(void) {
  enum { ROOM = 4, MORE_COME = 6 };
  chan *c = CHAN(ROOM);
  parray into = {.stride = 8};
  call a[MORE_COME];
  pthread_t t[MORE_COME];
  int64_t v, sum = 0;
  IS(__wrap_pion_chan_try_drain(c, &into, 10), 0);
  watch_waits();
  for (int i = 0; i < ROOM; i++) IS(__wrap_pion_chan_send(c, i), 1);
  for (int i = 0; i < MORE_COME; i++) { a[i] = (call){.c = c, .v = 100}; CHECK(!pthread_create(&t[i], NULL, sends_one, &a[i])); }
  until_waits(MORE_COME);
  IS(__wrap_pion_chan_try_drain(c, &into, 0), 0);
  IS(__wrap_pion_chan_try_drain(c, &into, 100), ROOM);
  IS(into.len, ROOM);
  for (int i = 0; i < ROOM; i++) IS(((int64_t *)into.data)[i], i);
  IS(__wrap_pion_chan_try_send(c, 0), -1); /* full again at once, before any of them has run */
  IS(__wrap_pion_chan_try_drain(c, &into, 3), 3);
  for (int left = 3; left--;) { IS(__wrap_pion_chan_recv(c, &v), 1); sum += v; }
  IS(sum, 300);
  for (int i = 0; i < MORE_COME; i++) { CHECK(!pthread_join(t[i], NULL)); IS(a[i].r, 1); }
  __wrap_pion_chan_close(c);
  IS(__wrap_pion_chan_try_drain(c, &into, 1), -1);
  pion_rc_dec(c);
  free(into.data);
  /* Structures of two words, of which the second is an object: they come in boxes and lie side by side in the array. */
  c = __wrap_pion_chan_new(0, 1);
  parray flat = {.stride = 16, .objects = 2};
  for (int i = 0; i < 5; i++) {
    int64_t *box = pion_alloc_uninit(16, 8, flat_gone);
    box[0] = i;
    box[1] = thing();
    IS(__wrap_pion_chan_send(c, (int64_t)(uintptr_t)box), 1);
    pion_rc_dec(box);
  }
  IS(__wrap_pion_chan_try_drain(c, &flat, 10), 5);
  IS(g_things, 5);
  for (int i = 0; i < 5; i++) { IS(((int64_t *)flat.data)[2 * i], i); let_go(((int64_t *)flat.data)[2 * i + 1]); }
  IS(g_things, 0);
  free(flat.data);
  pion_rc_dec(c);
}
/* A thread sleeps on its own stack. Who wakes it does so when that may be gone: here it is, for certain. */
static own_stack g_sleeper;
static int g_sleeper_gone;
static void lets_it_go(int32_t at) {
  if (at == 1) g_waits++;
  if (at != 4) return;
  own_stack_goes(&g_sleeper); /* its time was over */
  g_sleeper_gone = 1;
}
static void test_chan_stack_gone(void) {
  chan *c = CHAN(1);
  call a = {.c = c, .ms = 30};
  g_waits = g_sleeper_gone = 0;
  pion_aio_test_gap(lets_it_go);
  own_stack_starts(&g_sleeper, takes_one, &a);
  until_waits(1);
  int32_t r = __wrap_pion_chan_try_send(c, 5);
  IS(r, 1);
  if (!g_sleeper_gone) { /* this thread was held up until the other one gave up: nothing was shown */
    own_stack_goes(&g_sleeper);
    IS(a.r, -1);
  } else IS(a.v, 5);
  pion_aio_test_gap(NULL);
  pion_rc_dec(c);
}
#if defined(__linux__) || defined(__APPLE__)
static void is_signaled(int sig) { (void)sig; }
static void test_chan_signal(void) { /* one that ends the sleep of a thread does not end its wait */
  chan *c = CHAN(1);
  call a = {.c = c, .ms = 3600000};
  struct sigaction to = {.sa_handler = is_signaled}, was;
  pthread_t t;
  CHECK(!sigaction(SIGUSR2, &to, &was));
  watch_waits();
  CHECK(!pthread_create(&t, NULL, takes_one, &a));
  for (until_parks(1); g_parks < 3; sched_yield()) CHECK(!pthread_kill(t, SIGUSR2));
  IS(__wrap_pion_chan_send(c, 7), 1);
  CHECK(!pthread_join(t, NULL));
  CHECK(!sigaction(SIGUSR2, &was, NULL));
  IS(a.v, 7);
  pion_rc_dec(c);
}
#endif
static void test_chan_idle(void) { /* what a thread keeps back for itself goes back before it sleeps */
  chan *c = CHAN(1);
  call a = {.c = c};
  pthread_t t;
  int before = g_slab_idle;
  watch_waits();
  CHECK(!pthread_create(&t, NULL, takes_one, &a));
  until_waits(1);
  IS(g_slab_idle, before + 1);
  IS(__wrap_pion_chan_send(c, 1), 1);
  CHECK(!pthread_join(t, NULL));
  pion_rc_dec(c);
}
#ifndef _WIN32
/* The child goes on once its parent did `first`. */
static pid_t fork_behind(void (*first)(void)) {
  int p[2];
  char x;
  CHECK(!pipe(p));
  pid_t child = forks();
  if (child && first) first();
  close(p[1]);
  if (!child) IS(read(p[0], &x, 1), 0); /* both have closed it */
  close(p[0]);
  return child;
}
#endif
/* What ends the program, and what it says then: seen in the child of a `fork`, behind `first` in the parent. Without a `why` nobody
 * reads that. `by`: the signal that ends it, 0 where it goes on. */
#if !defined(__SANITIZE_THREAD__) && !defined(_WIN32)
static void ends_behind(void (*first)(void), void (*f)(void), int by, const char *why) {
  char said[200] = {0};
  int p[2], how;
  CHECK(!pipe(p) && (why || !close(p[0])));
  pid_t child = fork_behind(first);
  if (!child) {
    alarm(20);
    signal(SIGABRT, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);
#ifdef __linux__
    prctl(PR_SET_DUMPABLE, 0); /* nobody wants a picture of its memory, which takes 0.2 s */
#endif
    dup2(p[1], 2);
    f();
    _exit(0);
  }
  close(p[1]);
  CHECK(waitpid(child, &how, 0) == child);
  IS(WIFSIGNALED(how) ? WTERMSIG(how) : how, by);
  if (!why) return;
  CHECK(read(p[0], said, sizeof said - 1) > 0);
  close(p[0]);
  if (!strstr(said, why)) fprintf(stderr, "said: %s\n", said);
  CHECK(strstr(said, why));
}
static void ends_with(void (*f)(void), const char *why) { ends_behind(NULL, f, SIGABRT, why); }
static void sends_to_foreign(void) { /* one that `pion_chan_new` did not make here is refused at once, not misread */
  int64_t other[64] = {0};
  __wrap_pion_chan_send(other, 1);
}
void pion_aio_test_most(int64_t n);
static int64_t g_fit;
static void sends_too_many(void) { /* into one without a limit, which has one all the same: exactly as many fit as API.md says */
  chan *c = CHAN(0);
  pion_aio_test_most(g_fit);
  for (int64_t i = 0; i < g_fit; i++) IS(__wrap_pion_chan_send(c, i), 1);
  for (int64_t i = 0, v; i < g_fit; i++) IS(__wrap_pion_chan_recv(c, &v) * 1000 + v, 1000 + i);
  for (int64_t i = 0; i < g_fit; i++) IS(__wrap_pion_chan_send(c, i), 1);
  fprintf(stderr, "all in\n");
  __wrap_pion_chan_send(c, 1);
}
static void test_chan_ends(void) {
  static const int64_t fit[] = {63, 64, 65, 100};
  ends_with(sends_to_foreign, "not of this library");
  for (int i = 0; i < 4; i++) { g_fit = fit[i]; ends_with(sends_too_many, "all in\npanic: container length exceeds maximum"); }
}
#endif

/* ---- Tasks ---- */
static void takes_all(fjob *j) { int64_t v; while (__wrap_pion_chan_recv(j->in, &v) > 0) j->got += v; }
static void *takes_all_there(void *p) { /* `a`: in a task */
  fjob *of = p, j = {.f = takes_all, .io = of->io, .in = of->in};
  if (!of->a) { takes_all(&j); return NULL; }
  IS(pion_aio_group_enter(of->io), 0);
  fgo(&j);
  pion_aio_group_exit();
  return NULL;
}
/* What comes between the moment one is in the queue and the moment it lies down, from another thread. With `io` a task there does it, and a quick one: whom
 * that wakes is not told that it came from afar. */
static struct { chan *c; int sends; int64_t io; } g_between;
void pion_aio_test_quick(int32_t yes);
static void does_between(fjob *j) {
  int64_t v = 7;
  if (j) pion_aio_test_quick(1);
  IS(g_between.sends ? __wrap_pion_chan_recv(g_between.c, &v) : __wrap_pion_chan_send(g_between.c, v), 1);
}
static void *comes_between(void *p) {
  if (!g_between.io) { does_between(NULL); return p; }
  fjob j = {.f = does_between, .io = g_between.io};
  IS(pion_aio_group_enter(j.io), 0);
  fgo(&j);
  pion_aio_group_exit();
  return p;
}
static void between(int32_t at) {
  pthread_t t;
  if (at != 1) return;
  pion_aio_test_gap(NULL);
  CHECK(!pthread_create(&t, NULL, comes_between, NULL) && !pthread_join(t, NULL));
}
/* `io.take` and `io.put` tell of a cancel also when there is a value or room, and nobody else does. */
static void buffered(fjob *j) {
  chan *c = j->in;
  int64_t v, put = 0, took = 0;
  for (int i = 0; i < 3; i++) { /* first grow it, then go past its end */
    while (put - took < 17) {
      v = ++put;
      IS(soft(j->io, c, 1, &v), 1);
    }
    IS(__wrap_pion_chan_try_send(c, -1), -1);
    for (int k = 0; k < 9; k++) {
      IS(soft(j->io, c, 0, &v), 1);
      IS(v, ++took);
    }
  }
  if (j->a) {
    v = ++put;
    IS(soft(j->io, c, 1, &v), 1);
  }
  pion_aio_task_cancel(j->id);
  IS(__wrap_pion_chan_recv(j->out, &v), 1); /* ordinary recv waits all the same */
  IS(v, 77);
  IS(j->a ? pion_aio_chan_send(j->io, c, -1) : pion_aio_chan_recv(j->io, c, &v), PION_AIO_E_CANCELED);
  __wrap_pion_chan_close(c);
  IS(soft(j->io, c, 1, &v), 0); /* closed, though there is room */
  while (took < put) {
    IS(soft(j->io, c, 0, &v), 1);
    IS(v, ++took);
  }
  IS(soft(j->io, c, 0, &v), 0);
  j->got = 1;
}
/* There is room and this thread has the channel to itself. An object still needs a count of its own in it. */
static void test_chan_own_object(int64_t io) {
  chan *c = __wrap_pion_chan_new(1, 1);
  int64_t one = thing(), v;
  IS(pion_aio_group_enter(io), 0);
  IS(pion_aio_chan_send(io, c, one), 50); /* here is no task that could wait: nothing was done */
  IS(pion_aio_chan_recv(io, c, &v), 50);
  IS(__wrap_pion_chan_recv_timeout(c, 0, &v), -1); /* this thread is the first to use it */
  IS(__wrap_pion_chan_send(c, one), 1);
  let_go(one);
  IS(g_things, 1);
  IS(__wrap_pion_chan_recv(c, &v), 1);
  IS(v, one);
  let_go(v);
  IS(g_things, 0);
  pion_aio_group_exit();
  pion_rc_dec(c);
}
static void test_chan_buffered(int64_t io) {
  for (int sends = 0; sends < 2; sends++) {
    fjob j = {.f = buffered, .io = io, .in = CHAN(17), .out = CHAN(1), .a = sends};
    watch_waits();
    IS(pion_aio_group_enter(io), 0);
    fgo(&j);
    while (!g_parks) IS(pion_aio_check(io), 0);
    IS(__wrap_pion_chan_send(j.out, 77), 1);
    pion_aio_group_exit();
    pion_aio_test_gap(NULL);
    IS(j.got, 1);
    pion_rc_dec(j.in);
    pion_rc_dec(j.out);
  }
}
/* Once it has queued, which answer belongs to this call, and what is left for the next? With HAND_OVER the other
 * thread comes after the cancel woke the task, just before it looks again with the lock. */
enum { GIVE_UP, SHUT, TIME_UP, HAND_OVER };
static void hand_over(int32_t at) {
  counts_waits(at);
  if (at == 9) between(1);
}
static void waits_for_answer(fjob *j) {
  int64_t v = j->limit ? 7 : -1;
  if (j->a == TIME_UP) IS(__wrap_pion_chan_recv_timeout(j->in, 1, &v), -1);
  else {
    int64_t r = j->limit ? pion_aio_chan_send(j->io, j->in, v) : pion_aio_chan_recv(j->io, j->in, &v);
    IS(r, j->a == HAND_OVER ? 0 : INT64_MAX);
    if (j->a != SHUT) IS(pion_aio_chan_recv(j->io, j->in, &v), PION_AIO_E_CANCELED);
  }
  IS(v, j->limit || j->a == HAND_OVER ? 7 : -1);
  IS(pion_aio_check(j->io), 0);
  j->got = 1;
}
static void test_chan_answer(int64_t io, int how) {
  for (int sends = 0; sends <= (how != TIME_UP); sends++) {
    chan *c = CHAN(1);
    fjob j = {.f = waits_for_answer, .io = io, .in = c, .a = how, .limit = sends};
    if (sends) IS(__wrap_pion_chan_send(c, 11), 1);
    watch_waits();
    if (how == HAND_OVER) {
      g_between.c = c;
      g_between.sends = sends;
      pion_aio_test_gap(hand_over);
    }
    IS(pion_aio_group_enter(io), 0);
    fgo(&j);
    while (!g_parks) IS(pion_aio_check(io), 0);
    if (how == SHUT) __wrap_pion_chan_close(c);
    else if (how != TIME_UP) pion_aio_task_cancel(j.id);
    pion_aio_group_exit();
    pion_aio_test_gap(NULL);
    IS(j.got, 1);
    int64_t v;
    if (sends) {
      IS(__wrap_pion_chan_recv_timeout(c, 0, &v), 1);
      IS(v, how == HAND_OVER ? 7 : 11);
    }
    IS(__wrap_pion_chan_recv_timeout(c, 0, &v), how == SHUT ? 0 : -1);
    pion_rc_dec(c);
  }
}
static void once(fjob *j) {
  int64_t v = 7;
  switch (j->a) {
    case 0: IS(j->limit ? __wrap_pion_chan_send(j->in, v) : __wrap_pion_chan_recv(j->in, &v), 1); break;
    case 1: IS(soft(j->io, j->in, j->limit, &v), 1); break;
    default: IS(j->limit ? __wrap_pion_chan_send(j->in, v) : __wrap_pion_chan_recv_timeout(j->in, 3600000, &v), 1);
  }
  j->got = v;
  int64_t from = now_us();
  IS(pion_aio_sleep(j->io, 2), j->nth); /* nothing of that wait ends the next one */
  CHECK(j->nth || now_us() - from >= 2000);
}
/* On an empty list, let the other thread finish just after we leave the channel (1), or after we have seen WAITING
 * but before we sleep (5). In the first case we must see its answer at once. In the second the wake must last. */
static void answered_early(int32_t at) {
  CHECK(at != 5);
  if (at != 1) return;
  IS(++g_waits, 1);
  between(at); /* joins the thread and turns the hook off */
  pion_aio_test_gap(answered_early);
}
static void answered_late(int32_t at) {
  counts_waits(at);
  if (at == 5) between(1);
}
static void test_chan_between(int64_t io, int late) {
  for (int way = 0; way < 6; way++) {
    g_between.c = CHAN(1);
    if ((g_between.sends = way & 1)) IS(__wrap_pion_chan_send(g_between.c, 7), 1);
    fjob j = {.f = once, .io = io, .in = g_between.c, .limit = way & 1, .a = way / 2};
    g_waits = g_parks = 0;
    pion_aio_test_gap(late ? answered_late : answered_early);
    IS(pion_aio_group_enter(io), 0);
    fgo(&j);
    pion_aio_group_exit();
    pion_aio_test_gap(NULL);
    IS(g_waits, 1);
    IS(g_parks, late);
    IS(j.got, 7);
    IS(chan_holds(g_between.c), way & 1);
    pion_rc_dec(g_between.c);
  }
}
static void test_chan_answers(int64_t io) {
  RUN(test_chan_between(io, 0));
  RUN(test_chan_between(io, 1));
  RUN(test_chan_answer(io, GIVE_UP));
  RUN(test_chan_answer(io, SHUT));
  RUN(test_chan_answer(io, TIME_UP));
  RUN(test_chan_answer(io, HAND_OVER));
}
/* The same task again at once, before its thread has looked at what others left for it: a wake that stayed there would have
 * itself behind it, a list without an end. */
static void again(fjob *j) {
  for (int i = 0; i < 3; i++) {
    int64_t v = 7;
    pion_aio_test_gap(between);
    IS(g_between.sends ? __wrap_pion_chan_send(j->in, v) : __wrap_pion_chan_recv(j->in, &v), 1);
    IS(v, 7);
  }
  pion_aio_sleep(j->io, 1); /* and now it looks */
  j->got = 1;
}
static void test_chan_between_again(int64_t io, int64_t by) { /* `by` tasks of that Io, or by a plain thread */
  g_between.io = by;
  for (int way = 0; way < 2; way++) {
    g_between.c = CHAN(1);
    if ((g_between.sends = way)) IS(__wrap_pion_chan_send(g_between.c, 7), 1);
    fjob j = {.f = again, .io = io, .in = g_between.c};
    IS(pion_aio_group_enter(io), 0);
    fgo(&j);
    pion_aio_group_exit();
    IS(j.got, 1);
    pion_rc_dec(g_between.c);
  }
  g_between.io = 0;
}
/* Two wait on one thread, and two values come before either has run. The first is told of the first one alone, and takes no
 * second: whatever became of it meanwhile, it has to see to it that the other one gets its own. */
static void test_chan_passed_on(int64_t io) {
  for (int way = 0; way < 8; way++) {
    int sends = way & 1, how = way / 2;
    chan *c = CHAN(1);
    int64_t v;
    if (sends) IS(__wrap_pion_chan_send(c, 1), 1);
    fjob j[2] = {{.f = once, .io = io, .in = c, .limit = sends, .a = how % 3, .nth = how == 1 ? PION_AIO_E_CANCELED : 0}, {.f = once, .io = io, .in = c, .limit = sends}};
    IS(pion_aio_group_enter(io), 0);
    watch_waits();
    for (int i = 0; i < 2; i++) { fgo(&j[i]); IS(pion_aio_check(io), 0); }
    IS(g_waits, 2);
    for (int i = 0; i < 2; i++) IS(sends ? __wrap_pion_chan_recv(c, &v) : __wrap_pion_chan_send(c, 7), 1);
    if (how == 1) pion_aio_task_cancel(j[0].id); /* too late for this wait, which has its value: the next one is_signaled of it */
    pion_aio_group_exit();
    for (int i = 0; i < 2; i++) IS(j[i].got, 7);
    IS(chan_holds(c), sends);
    pion_rc_dec(c);
  }
  pion_aio_test_gap(NULL);
}
/* One whose time is over, on the thread of one that is told already and did not run yet: a value lies there for that one to
 * pass on, and the channel is full, so somebody waits to send. Who is here first takes it, and lets that one in at once. */
static struct { chan *c; _Atomic int sent, done; pthread_t by; } g_in_time;
static void *three_come(void *p) {
  for (int i = 0; i < 3; i++) { IS(__wrap_pion_chan_send(g_in_time.c, 7 + i), 1); g_in_time.sent++; }
  return p;
}
static void in_time(int32_t at) {
  if (at == 1) g_waits++;
  if (at != 3 || atomic_exchange(&g_in_time.done, 1)) return;
  CHECK(!pthread_create(&g_in_time.by, NULL, three_come, NULL));
  until_waits(4);
}
static void a_moment(fjob *j) {
  int64_t v;
  IS(__wrap_pion_chan_recv_timeout(j->in, 1, &v), 1);
  UNTIL(g_in_time.sent == 3); /* nobody else of this thread gets on meanwhile */
  j->got = v;
}
static void test_chan_in_time(int64_t io) {
  g_in_time.c = CHAN(1);
  g_in_time.sent = g_in_time.done = g_waits = 0;
  fjob j[3] = {{.f = once, .io = io, .in = g_in_time.c}, {.f = once, .io = io, .in = g_in_time.c}, {.f = a_moment, .io = io, .in = g_in_time.c}};
  pion_aio_test_gap(in_time);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 3; i++) { fgo(&j[i]); IS(pion_aio_check(io), 0); }
  pion_aio_group_exit();
  CHECK(!pthread_join(g_in_time.by, NULL));
  pion_aio_test_gap(NULL);
  IS(j[0].got, 7);
  IS(j[1].got, 9);
  IS(j[2].got, 8);
  pion_rc_dec(g_in_time.c);
}
/* A cancel does not end a wait that was not asked to, nor does it wake the task for nothing. */
static void deaf(fjob *j) {
  int64_t v;
  IS(__wrap_pion_chan_recv_timeout(j->in, 3600000, &v), 1);
  j->got = v;
  IS(pion_aio_check(j->io), PION_AIO_E_CANCELED);
}
static void test_chan_deaf(int64_t io) {
  fjob j = {.f = deaf, .io = io, .in = CHAN(1)};
  watch_waits();
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  while (!g_parks) IS(pion_aio_check(io), 0);
  pion_aio_task_cancel(j.id);
  IS(pion_aio_sleep(io, 1), 0); /* it would lie down again */
  IS(__wrap_pion_chan_send(j.in, 7), 1);
  pion_aio_group_exit();
  pion_aio_test_gap(NULL);
  IS(j.got, 7);
  IS(g_parks, 1);
  pion_rc_dec(j.in);
}
static void *one_comes(void *p) { IS(__wrap_pion_chan_send(g_in_time.c, 7), 1); return p; }
static void in_time_from_thread(void) {
  pthread_t t;
  CHECK(!pthread_create(&t, NULL, one_comes, NULL) && !pthread_join(t, NULL));
}
/* The time is over, and before the channel is asked the value comes all the same. */
static void just_then(int32_t at) {
  if (at == 9 && !atomic_exchange(&g_in_time.done, 1)) in_time_from_thread();
}
static void in_the_end(fjob *j) { int64_t v; IS(__wrap_pion_chan_recv_timeout(j->in, 1, &v), 1); j->got = v; }
static void test_chan_just_then(int64_t io) {
  g_in_time.c = CHAN(1);
  g_in_time.done = 0;
  fjob j = {.f = in_the_end, .io = io, .in = g_in_time.c};
  pion_aio_test_gap(just_then);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_group_exit();
  pion_aio_test_gap(NULL);
  IS(j.got, 7);
  pion_rc_dec(g_in_time.c);
}
/* A close wakes tasks of several threads and threads, all in one go. */
static void test_chan_all_woken(int64_t io) {
  enum { EACH = 3 };
  chan *c = CHAN(1);
  fjob of[2] = {{.io = io, .in = c, .a = 1}, {.in = c}};
  pthread_t t[2 * EACH];
  watch_waits();
  for (int i = 0; i < 2 * EACH; i++) CHECK(!pthread_create(&t[i], NULL, takes_all_there, &of[i & 1]));
  until_waits(2 * EACH);
  __wrap_pion_chan_close(c);
  for (int i = 0; i < 2 * EACH; i++) CHECK(!pthread_join(t[i], NULL));
  pion_aio_test_gap(NULL);
  pion_rc_dec(c);
}
/* One that asks again and again, without ever waiting, lets those of its thread go on that would bring it. */
static void asks(fjob *j) {
  parray into = {.stride = 8};
  int64_t v;
  int32_t r;
  do r = j->a == 0   ? __wrap_pion_chan_recv_timeout(j->in, 0, &v)
         : j->a == 1 ? __wrap_pion_chan_try_drain(j->in, &into, 1)
                     : __wrap_pion_chan_try_send(j->in, 5);
  while (r != 1);
  free(into.data);
}
static void brings(fjob *j) {
  int64_t v = 5;
  IS(j->a == 2 ? __wrap_pion_chan_recv(j->in, &v) : __wrap_pion_chan_send(j->in, v), 1);
}
static void test_chan_asks(int64_t io) {
  for (int way = 0; way < 3; way++) {
    chan *c = CHAN(1);
    if (way == 2) IS(__wrap_pion_chan_send(c, 1), 1);
    fjob j[2] = {{.f = asks, .io = io, .in = c, .a = way}, {.f = brings, .io = io, .in = c, .a = way}};
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 2; i++) fgo(&j[i]);
    pion_aio_group_exit();
    pion_rc_dec(c);
  }
}
/* The next value does not wait for one that was told of the last and cannot run, since its thread computes: another thread
 * has somebody for it, however many had tasks before, and with `alive` of them that wait elsewhere, so that these two are
 * left without a bit (`party_new`). */
enum { PARTIES = 61, ALIVE = 70, SOME_WAIT = 3 };
static _Atomic int g_second;
uint64_t pion_aio_test_parties(uint64_t back);
static void keeps_busy(fjob *j) {
  (void)j;
  g_second = 1;
  UNTIL(g_second == 2);
}
static void second_goes(fjob *j) {
  once(j);
  g_second = 2;
}
static void *waits_there(void *p) {
  fjob *j = p;
  IS(pion_aio_group_enter(j->io), 0);
  fgo(j);
  pion_aio_group_exit();
  return NULL;
}
static void *some_wait(void *p) {
  fjob *of = p, j[SOME_WAIT], busy = {.f = keeps_busy, .io = of->io};
  int before = g_waits;
  IS(pion_aio_group_enter(of->io), 0);
  for (int i = 0; i < SOME_WAIT; i++) { j[i] = (fjob){.f = once, .io = of->io, .in = of->in}; fgo(&j[i]); }
  while (g_waits < before + SOME_WAIT) IS(pion_aio_check(of->io), 0);
  fgo(&busy);
  pion_aio_group_exit();
  for (int i = 0; i < SOME_WAIT; i++) of->got += j[i].got;
  return NULL;
}
static void test_chan_busy(int64_t io, int alive) {
  chan *c = CHAN(4), *gate[2] = {CHAN(1), CHAN(1)};
  fjob of = {.io = io, .in = c}, j = {.f = second_goes, .io = io, .in = c}, there = {.io = io, .in = gate[0], .a = 1}, gone = {.io = io, .in = gate[1], .a = 1};
  pthread_t t[2], other[ALIVE + PARTIES];
  g_second = 0;
  watch_waits();
  for (int i = 0; i < alive; i++) CHECK(!pthread_create(&other[i], NULL, takes_all_there, &there));
  until_waits(alive);
  CHECK(!pthread_create(&t[0], NULL, some_wait, &of));
  UNTIL(g_second);
  for (int i = alive; i < alive + PARTIES; i++) CHECK(!pthread_create(&other[i], NULL, takes_all_there, &gone));
  until_waits(alive + SOME_WAIT + PARTIES);
  __wrap_pion_chan_close(gate[1]);
  for (int i = alive; i < alive + PARTIES; i++) CHECK(!pthread_join(other[i], NULL));
  CHECK(!pthread_create(&t[1], NULL, waits_there, &j));
  until_waits(alive + SOME_WAIT + PARTIES + 1);
  for (int i = 0; i < 2; i++) IS(__wrap_pion_chan_send(c, 7), 1);
  UNTIL(g_second == 2); /* so the first one computes until the second value is there */
  for (int i = 1; i < SOME_WAIT; i++) IS(__wrap_pion_chan_send(c, 7), 1);
  for (int i = 0; i < 2; i++) CHECK(!pthread_join(t[i], NULL));
  __wrap_pion_chan_close(gate[0]);
  for (int i = 0; i < alive; i++) CHECK(!pthread_join(other[i], NULL));
  pion_aio_test_gap(NULL);
  IS(j.got, 7);
  IS(of.got, 7 * SOME_WAIT);
  pion_rc_dec(c);
  for (int i = 0; i < 2; i++) pion_rc_dec(gate[i]);
}
/* What a task waits to send is there for whoever asks, also while its thread computes. `bare`: no thread has a bit, and there
 * are three. `task`: one of another thread asks. */
enum { SENDERS = 8 };
static _Atomic int g_computes;
static void holds_there(fjob *j) {
  (void)j;
  g_computes++;
  UNTIL(g_second);
}
static void sends_its(fjob *j) {
  j->got = __wrap_pion_chan_send(j->in, j->nth);
  g_came++;
}
static void *all_send(void *p) { /* once `a` wait, here and elsewhere, it computes. `nth`: before the first one's number */
  fjob *of = p, j[SENDERS], busy = {.f = holds_there, .io = of->io};
  IS(pion_aio_group_enter(of->io), 0);
  for (int i = 0; i < SENDERS; i++) { j[i] = (fjob){.f = sends_its, .io = of->io, .in = of->in, .nth = of->nth + i + 1}; fgo(&j[i]); }
  while (g_waits < of->a) IS(pion_aio_check(of->io), 0);
  fgo(&busy);
  pion_aio_group_exit();
  for (int i = 0; i < SENDERS; i++) of->got += j[i].got;
  return NULL;
}
static void takes_while_busy(fjob *j) { /* `limit` values, of which `a` lie there. `nth`: the call */
  parray into = {.stride = 8};
  int64_t v, *got, room = j->a, nth = 0, came[3] = {0};
  for (int64_t left = j->limit; left;) {
    int n = 1;
    got = &v;
    if (!j->nth || nth < room + j->limit / SENDERS) IS(__wrap_pion_chan_recv(j->in, &v), 1); /* so much is there already, with those on their way */
    else if (j->nth == 1) IS(__wrap_pion_chan_recv_timeout(j->in, 0, &v), 1);
    else {
      into.len = 0;
      IS(n = __wrap_pion_chan_try_drain(j->in, &into, j->limit), left < room ? left : room);
      got = into.data;
    }
    left -= n;
    for (int i = 0; i < n; i++) {
      int64_t *last = &came[(got[i] - 1) / SENDERS];
      CHECK(got[i] > *last); /* those of one thread come in their order */
      *last = got[i];
      j->got |= INT64_C(1) << got[i];
      nth++;
    }
  }
  free(into.data);
}
static void test_chan_busy_sends(int64_t io, int way, int bare, int task) {
  uint64_t all = bare ? pion_aio_test_parties(0) : 0;
  int room = way < 3 ? 1 : 3, n = bare ? 3 : 1;
  chan *c = CHAN(room);
  fjob of[3], to = {.f = takes_while_busy, .io = io, .in = c, .a = room, .nth = way % 3, .limit = n * SENDERS};
  pthread_t t[3];
  g_second = g_computes = 0;
  watch_waits();
  for (int i = 0; i < n; i++) {
    of[i] = (fjob){.io = io, .in = c, .a = n * SENDERS - room, .nth = i * SENDERS};
    CHECK(!pthread_create(&t[i], NULL, all_send, &of[i]));
  }
  UNTIL(g_computes == n);
  if (task) waits_there(&to);
  else takes_while_busy(&to);
  g_second = 1; /* so long the others compute */
  for (int i = 0; i < n; i++) { CHECK(!pthread_join(t[i], NULL)); IS(of[i].got, SENDERS); }
  pion_aio_test_gap(NULL);
  IS(to.got, (INT64_C(2) << n * SENDERS) - 2);
  IS(!bare || pion_aio_test_parties(all) == 0, 1);
  pion_rc_dec(c);
}
/* But once it is closed nothing more goes in. */
static void test_chan_closed_busy(int64_t io, int bare) {
  uint64_t all = bare ? pion_aio_test_parties(0) : 0;
  chan *c = CHAN(1);
  fjob of = {.io = io, .in = c, .a = SENDERS - 1};
  parray into = {.stride = 8};
  int64_t v = 0;
  pthread_t t;
  g_second = g_computes = 0;
  watch_waits();
  CHECK(!pthread_create(&t, NULL, all_send, &of));
  UNTIL(g_computes);
  IS(__wrap_pion_chan_recv(c, &v), 1); /* the second one is on its way, and what it sends is there */
  __wrap_pion_chan_close(c);
  IS(__wrap_pion_chan_try_drain(c, &into, SENDERS), 1);
  IS(__wrap_pion_chan_try_drain(c, &into, SENDERS), -1);
  IS(__wrap_pion_chan_recv(c, &v), 0);
  g_second = 1;
  CHECK(!pthread_join(t, NULL));
  pion_aio_test_gap(NULL);
  free(into.data);
  IS(of.got, 2);
  IS(!bare || pion_aio_test_parties(all) == 0, 1);
  pion_rc_dec(c);
}
/* Those that send at the thread of the one that takes go on by themselves once it waits: it calls none while one is on its way there. */
static void test_chan_sent_here(int64_t io, int bare) {
  uint64_t all = bare ? pion_aio_test_parties(0) : 0;
  chan *c = CHAN(1);
  fjob j[3];
  call a = {.c = c};
  int64_t v = 0;
  pthread_t t;
  g_came = 0;
  watch_waits();
  pion_aio_test_tick(1000); /* turns are short here, however long the machine takes for them: else it calls each of them (`long_way`) */
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 3; i++) { j[i] = (fjob){.f = sends_its, .io = io, .in = c, .nth = i + 1}; fgo(&j[i]); }
  while (g_waits < 2) IS(pion_aio_check(io), 0);
  CHECK(!pthread_create(&t, NULL, takes_one, &a)); /* from then on it is not of one thread alone */
  CHECK(!pthread_join(t, NULL));
  IS(a.v, 1);
  for (int i = 2; i < 4; i++) { IS(__wrap_pion_chan_recv(c, &v), 1); IS(v, i); }
  CHECK(g_came >= 2); /* the second one was on its way when only the third one's was left */
  pion_aio_group_exit();
  pion_aio_test_tick(0);
  pion_aio_test_gap(NULL);
  IS(!bare || pion_aio_test_parties(all) == 0, 1);
  pion_rc_dec(c);
}
/* A thread ends while one that sends has just read that a task of it is on its way. So long its bit is its own, then the next
 * one's, and that one gets what comes for it. */
static _Thread_local int32_t t_stops; /* there it stops once */
static _Atomic int32_t g_stopped, g_goes_on;
static void stops_there(int32_t at) {
  if (at != 5 || t_stops == 3) counts_waits(at); /* count only those who will stop after waking: another may lie down more than once */
  if (!at || at != t_stops) return;
  t_stops = 0;
  g_stopped = at;
  UNTIL(g_goes_on == at);
}
static void takes_from_both(fjob *j) {
  int64_t v = 0;
  IS(!j->out || __wrap_pion_chan_recv(j->out, &v) == 1, 1);
  IS(__wrap_pion_chan_recv(j->in, &v), 1);
  j->got = v;
}
static void *stops_and_waits(void *p) { t_stops = 3; return waits_there(p); }
static void *stops_and_sends(void *p) { t_stops = 14; return sends_one(p); }
static void test_chan_bit_goes_on(int64_t io) {
  uint64_t all = pion_aio_test_parties(0), one = all & -all;
  chan *c = CHAN(4), *first = CHAN(1);
  call a[2] = {{.c = c}, {.c = c}}, second = {.c = c, .v = 2};
  fjob before = {.f = takes_from_both, .io = io, .in = c}, after = {.f = takes_from_both, .io = io, .in = c, .out = first};
  pthread_t t[2], by, plain[2];
  IS(__builtin_popcountll(all), PARTIES);
  pion_aio_test_parties(one);
  g_stopped = g_goes_on = 0;
  g_waits = g_parks = 0;
  pion_aio_test_gap(stops_there);
  CHECK(!pthread_create(&t[0], NULL, stops_and_waits, &before));
  until_parks(1); /* only one that lies down stops there */
  for (int i = 0; i < 2; i++) { CHECK(!pthread_create(&plain[i], NULL, takes_one, &a[i])); until_waits(2 + i); }
  IS(__wrap_pion_chan_send(c, 1), 1);
  UNTIL(g_stopped == 3); /* it was called, and did not look yet */
  IS(pion_aio_test_parties(0), 0);
  CHECK(!pthread_create(&by, NULL, stops_and_sends, &second));
  UNTIL(g_stopped == 14);
  g_goes_on = 3;
  CHECK(!pthread_join(t[0], NULL));
  IS(pion_aio_test_parties(0), one);
  pion_aio_test_parties(one);
  CHECK(!pthread_create(&t[1], NULL, waits_there, &after));
  until_waits(4);
  IS(pion_aio_test_parties(0), 0); /* the next one has it */
  IS(__wrap_pion_chan_send(first, 1), 1);
  g_goes_on = 14;
  until_waits(5);
  for (int i = 0; i < 2; i++) IS(__wrap_pion_chan_send(c, 3), 1);
  CHECK(!pthread_join(t[1], NULL) && !pthread_join(by, NULL));
  for (int i = 0; i < 2; i++) CHECK(!pthread_join(plain[i], NULL));
  pion_aio_test_gap(NULL);
  IS(before.got, 1);
  IS(after.got, 3);
  IS(a[0].v + a[1].v, 5);
  IS(pion_aio_test_parties(all), one);
  pion_rc_dec(c);
  pion_rc_dec(first);
}
/* A thread without a bit is given one value and no more while it computes, though a second task of it waits: that one came once
 * a bit was free again, or (`called`) while the first one was on its way. Whoever has time gets the next value. The first one has to be on its way until
 * somebody else waits, too. But a thread that waits here for so long that its turns seem to take long asks at its next look and hears of it: then all may go,
 * and it is done again. */
static void *next_waits(void *p) {
  fjob *j = p, busy = {.f = keeps_busy, .io = j->io};
  IS(pion_aio_group_enter(j->io), 0);
  for (int i = 0; i < 2; i++) {
    fgo(&j[i]);
    while (g_waits <= i) IS(pion_aio_check(j->io), 0);
    if (i) break;
    if (j->nth) { UNTIL(g_came); } /* nobody told this thread of it yet */
    else pion_aio_test_parties((uint64_t)j->a);
  }
  if (j[0].got) g_came = 2;
  if (j->nth < 2) until_waits(3);
  fgo(&busy);
  pion_aio_group_exit();
  return NULL;
}
static void takes_next(fjob *j) {
  int64_t v = 0;
  IS(__wrap_pion_chan_recv(j->in, &v), 1);
  j->got = v;
}
static int next_waits_there(int64_t io, int called) {
  uint64_t all = pion_aio_test_parties(0), one = all & -all;
  chan *c = CHAN(4);
  fjob j[2] = {{.f = takes_next, .io = io, .in = c, .a = (int64_t)one, .nth = called}, {.f = takes_next, .io = io, .in = c}};
  call a = {.c = c};
  int64_t v;
  pthread_t t, plain;
  g_second = g_came = 0;
  watch_waits();
  CHECK(!pthread_create(&t, NULL, next_waits, j));
  if (called) {
    until_parks(1); /* it sleeps, or it would be through with that at once and the second one be given the next */
    IS(__wrap_pion_chan_send(c, 1), 1);
    g_came = 1;
  }
  until_waits(2);
  CHECK(!pthread_create(&plain, NULL, takes_one, &a));
  UNTIL(g_second);
  int heard = g_came == 2;
  for (int i = called; i < 2; i++) IS(__wrap_pion_chan_send(c, i + 1), 1);
  if (!heard) {
    CHECK(!pthread_join(plain, NULL)); /* so long the other thread computes */
    IS(__wrap_pion_chan_recv_timeout(c, 0, &v), -1); /* one waits there, but not to send */
  }
  g_second = 2;
  IS(__wrap_pion_chan_send(c, 3), 1);
  CHECK(!heard || !pthread_join(plain, NULL));
  CHECK(!pthread_join(t, NULL));
  pion_aio_test_gap(NULL);
  IS(j[0].got, 1);
  IS(a.v + j[1].got, 5);
  IS(heard || a.v == 2, 1);
  IS(pion_aio_test_parties(all), called ? 0 : one);
  pion_rc_dec(c);
  return !heard;
}
static void test_chan_next_waits(int64_t io, int called) {
  for (int round = 1; !next_waits_there(io, called); round++) SAY_WHY(round == 100, "its thread heard each time of the one that was called\n");
}
/* Nor does it need the next thread that was called to send, where the channel has room for one or two. With an `io` a task takes, the
 * first one that uses this channel: its thread may not have it for itself, or nobody looks for those that waited there before. */
static void held_up(int32_t at) {
  counts_waits(at);
  if (at == 3) UNTIL(g_second); /* somebody has called it, and the system does not let it go on */
}
static void takes_in_order(fjob *j) {
  int64_t v = 0;
  for (int64_t i = 1; i <= j->a; i++) { IS(__wrap_pion_chan_recv_timeout(j->in, 0, &v), 1); IS(v, i); }
}
static void test_chan_little_room(int64_t io, int room) {
  enum { THEY = 4 };
  chan *c = CHAN(room);
  call a[THEY];
  pthread_t t[THEY];
  fjob j = {.f = takes_in_order, .io = io, .in = c, .a = room + THEY};
  g_second = g_waits = g_parks = 0;
  pion_aio_test_gap(held_up);
  for (int i = 1; i <= room; i++) IS(__wrap_pion_chan_send(c, i), 1);
  for (int i = 0; i < THEY; i++) {
    a[i] = (call){.c = c, .v = room + 1 + i};
    CHECK(!pthread_create(&t[i], NULL, sends_one, &a[i]));
    until_parks(i + 1);
  }
  if (io) {
    IS(pion_aio_group_enter(io), 0);
    fgo(&j);
    pion_aio_group_exit();
  } else takes_in_order(&j);
  g_second = 1;
  for (int i = 0; i < THEY; i++) { CHECK(!pthread_join(t[i], NULL)); IS(a[i].r, 1); }
  pion_aio_test_gap(NULL);
  pion_rc_dec(c);
}
/* A task that waits once more, when nobody else of its thread does, is not put in front of those that stood behind it the last
 * time: these are gone. `beside`: nor over those of other threads that were below it in the tree. */
static _Atomic int g_turn;
static void takes_twice(fjob *j) { /* the second time once it is its turn, if it has one */
  for (int i = 0; i < 2; i++) {
    int64_t v = 0;
    IS(__wrap_pion_chan_recv(j->in, &v), 1);
    j->got = j->got * 10 + v;
    g_came++;
    if (i || !j->nth) return;
    while (g_turn < j->nth) IS(pion_aio_check(j->io), 0);
  }
}
static void *three_wait(void *p) {
  fjob *j = p;
  IS(pion_aio_group_enter(j->io), 0);
  for (int i = 0; i < 3; i++) fgo(&j[i]);
  pion_aio_group_exit();
  return NULL;
}
static void test_chan_comes_again(int64_t io, int beside) {
  uint64_t all = pion_aio_test_parties(0);
  int again = beside ? 3 : 1;
  chan *c = CHAN(4);
  fjob j[3];
  pthread_t t[3];
  int64_t v = 0;
  g_came = g_turn = 0;
  watch_waits();
  for (int i = 0; i < 3; i++) j[i] = (fjob){.f = takes_twice, .io = io, .in = c, .nth = i < again ? i + 1 : 0};
  for (int i = 0; i < again; i++) {
    CHECK(!pthread_create(&t[i], NULL, beside ? waits_there : three_wait, &j[i]));
    until_waits(beside ? i + 1 : 3);
  }
  for (int i = 1; i <= 3; i++) { IS(__wrap_pion_chan_send(c, i), 1); UNTIL(g_came == i); } /* each leaves while the others are there */
  for (int i = 1; i <= again; i++) {
    g_turn = i;
    until_waits(3 + i);
    IS(__wrap_pion_chan_send(c, 3 + i), 1);
    IS(__wrap_pion_chan_recv_timeout(c, 0, &v), -1); /* the one that waits has it */
    UNTIL(g_came == 3 + i);
  }
  IS(__wrap_pion_chan_send(c, 9), 1); /* nobody waits any more, so it stays there */
  IS(__wrap_pion_chan_recv_timeout(c, 0, &v), 1);
  IS(v, 9);
  for (int i = 0; i < again; i++) CHECK(!pthread_join(t[i], NULL));
  pion_aio_test_gap(NULL);
  IS(j[0].got, 14);
  IS(j[1].got, beside ? 25 : 2);
  IS(j[2].got, beside ? 36 : 3);
  IS(pion_aio_test_parties(all), 0);
  pion_rc_dec(c);
}
/* Nor does one that takes, while it is on its way there, keep out what another one of that thread sends. */
static void sends_two(fjob *j) { for (int i = 2; i < 4; i++) IS(__wrap_pion_chan_send(j->in, i), 1); }
static void test_chan_next_sends(int64_t io) {
  uint64_t all = pion_aio_test_parties(0);
  chan *c = CHAN(1);
  fjob j[2] = {{.f = takes_next, .io = io, .in = c, .nth = 2}, {.f = sends_two, .io = io, .in = c}};
  int64_t v = 0;
  pthread_t t;
  g_second = g_came = 0;
  watch_waits();
  CHECK(!pthread_create(&t, NULL, next_waits, j));
  until_waits(1);
  IS(__wrap_pion_chan_send(c, 1), 1);
  g_came = 1;
  UNTIL(g_second);
  for (int i = 2; i < 4; i++) { IS(__wrap_pion_chan_recv(c, &v), 1); IS(v, i); } /* so long the other thread computes */
  g_second = 2;
  CHECK(!pthread_join(t, NULL));
  pion_aio_test_gap(NULL);
  IS(j[0].got, 1);
  IS(pion_aio_test_parties(all), 0);
  pion_rc_dec(c);
}
/* Nor what one of the thread sends that got its number right before its own: then that one would be called to take. */
static void sends_two_then(fjob *j) {
  int64_t v;
  IS(__wrap_pion_chan_recv(j->out, &v), 1);
  sends_two(j);
}
static void test_chan_next_number(int64_t io) {
  uint64_t all = pion_aio_test_parties(0);
  chan *c = CHAN(1), *first = CHAN(1);
  fjob sends = {.f = sends_two_then, .io = io, .in = c, .out = first}, takes = {.f = takes_next, .io = io, .in = c};
  int64_t v = 0;
  pthread_t t[2];
  g_stopped = g_goes_on = 0;
  g_waits = g_parks = 0;
  pion_aio_test_gap(stops_there);
  CHECK(!pthread_create(&t[0], NULL, waits_there, &sends)); /* a thread gets its number at the first wait */
  until_waits(1);
  CHECK(!pthread_create(&t[1], NULL, stops_and_waits, &takes));
  until_parks(1);
  IS(__wrap_pion_chan_send(c, 1), 1);
  UNTIL(g_stopped == 3); /* it was called, and did not look yet */
  IS(__wrap_pion_chan_send(first, 1), 1);
  until_waits(3);
  g_goes_on = 3;
  CHECK(!pthread_join(t[1], NULL));
  for (int i = 2; i < 4; i++) { IS(__wrap_pion_chan_recv(c, &v), 1); IS(v, i); }
  CHECK(!pthread_join(t[0], NULL));
  pion_aio_test_gap(NULL);
  IS(takes.got, 1);
  IS(pion_aio_test_parties(all), 0);
  pion_rc_dec(c);
  pion_rc_dec(first);
}
/* One that waits to take when nothing lies there counts on those of its thread that are on their way: the last of these brings
 * it what others wait to send, though it sends nothing more itself (there are `here` of them), or takes nothing more (0: each
 * that takes does so once). `none`: 1, this thread has no bit, 2, the one that computes has none, or 3, both. */
static void bits(uint64_t *gone, int has) { /* for the threads that wait for the first time from here on */
  if (has && *gone) { pion_aio_test_parties(*gone); *gone = 0; }
  else if (!has && !*gone) *gone = pion_aio_test_parties(0);
}
static void *wait_there(void *p) { /* all up to the one without an `f` */
  fjob *j = p;
  IS(pion_aio_group_enter(j->io), 0);
  while (j->f) fgo(j++);
  pion_aio_group_exit();
  return NULL;
}
static void takes_later(fjob *j) { /* `nth` values */
  g_came = 1;
  UNTIL(g_computes);
  for (int i = 0; i < j->nth; i++) { takes_next(j); j->a += j->got; }
}
static void test_chan_brought_in(int64_t io, int none, int here) {
  int n = SENDERS + here;
  int64_t got = 0;
  uint64_t gone = 0;
  chan *c = CHAN(1);
  fjob j[SENDERS + 2] = {{0}}, of = {.io = io, .in = c, .nth = here, .a = here ? n : 2 * SENDERS - 2};
  pthread_t t[2];
  g_second = g_computes = g_came = 0;
  watch_waits();
  pion_aio_test_tick(1000); /* `stall_watch` finds no turns long, or each value would go to the next one that waits, and nobody would wait to send (`long_way`) */
  if (here) IS(__wrap_pion_chan_send(c, 0), 1);
  else for (int i = 0; i < SENDERS; i++) j[i] = (fjob){.f = takes_next, .io = io, .in = c};
  for (int i = 0; i < here; i++) j[i] = (fjob){.f = sends_its, .io = io, .in = c, .nth = i + 1};
  fjob *last = &j[here ? here : SENDERS];
  *last = (fjob){.f = takes_later, .io = io, .in = c, .nth = here ? n + 1 : 0};
  bits(&gone, !(none & 1));
  CHECK(!pthread_create(&t[0], NULL, wait_there, j));
  UNTIL(g_came); /* the others wait, and it holds them up */
  bits(&gone, !(none & 2));
  CHECK(!pthread_create(&t[1], NULL, all_send, &of));
  CHECK(!pthread_join(t[0], NULL));
  g_second = 1; /* so long the other one computes */
  CHECK(!pthread_join(t[1], NULL));
  pion_aio_test_tick(0);
  pion_aio_test_gap(NULL);
  bits(&gone, 1);
  for (fjob *one = j; one != last; one++) got += here ? 0 : one->got;
  IS(got + last->a, n * (n + 1) / 2);
  pion_rc_dec(c);
}
/* Not what plain threads wait to send, where the channel has room for more than two: these come soon, and nobody goes round and
 * round for them meanwhile. */
static void *stops_then_sends(void *p) { t_stops = 3; return sends_one(p); }
static void test_chan_threads_come(int64_t io, int bare) {
  uint64_t gone = 0;
  chan *c = CHAN(3);
  fjob j[4] = {{0}};
  call a[2];
  pthread_t t, plain[2];
  int64_t v, got = 0;
  g_stopped = g_goes_on = 0;
  g_waits = g_parks = 0;
  pion_aio_test_gap(stops_there);
  bits(&gone, !bare);
  for (int i = 1; i < 4; i++) IS(__wrap_pion_chan_send(c, i), 1);
  for (int i = 0; i < 2; i++) {
    a[i] = (call){.c = c, .v = 4 + i};
    CHECK(!pthread_create(&plain[i], NULL, stops_then_sends, &a[i]));
    until_parks(i + 1);
  }
  for (int i = 1; i < 5; i++) { IS(__wrap_pion_chan_recv(c, &v), 1); IS(v, i); } /* the first of them is called, and stops */
  for (int i = 0; i < 3; i++) j[i] = (fjob){.f = takes_next, .io = io, .in = c};
  CHECK(!pthread_create(&t, NULL, wait_there, j));
  until_waits(5);
  for (int i = 6; i < 8; i++) IS(__wrap_pion_chan_send(c, i), 1);
  UNTIL(j[0].got && j[1].got); /* both have looked for the third one */
  UNTIL(g_stopped == 3);
  g_goes_on = 3;
  CHECK(!pthread_join(t, NULL));
  for (int i = 0; i < 2; i++) CHECK(!pthread_join(plain[i], NULL));
  pion_aio_test_gap(NULL);
  bits(&gone, 1);
  for (int i = 0; i < 3; i++) got += j[i].got;
  IS(got, 5 + 6 + 7);
  pion_rc_dec(c);
}
/* By chance: the tasks of two threads, and `plain` ones, send some values and take some, while a third thread computes whose
 * tasks wait to send one each. It does so until all that was sent has been taken. */
enum { BY_CHANCE = 60, THERE = 4 };
static _Atomic int g_sum, g_all;
static void takes_or_sends(fjob *j) { /* `nth` values, sent if `limit`, once `out` is closed */
  unsigned x = (unsigned)j->a;
  int64_t v;
  IS(__wrap_pion_chan_recv(j->out, &v), 0);
  for (int i = 0; i < j->nth; i++) {
    if (j->io && !any(&x, 3)) IS(pion_aio_check(j->io), 0);
    if (j->limit) { IS(__wrap_pion_chan_send(j->in, ++g_all), 1); continue; }
    IS(__wrap_pion_chan_recv(j->in, &v), 1);
    g_sum += (int)v;
  }
}
static void *plainly(void *p) { takes_or_sends(p); return NULL; }
static void sends_next(fjob *j) {
  g_came++;
  IS(__wrap_pion_chan_send(j->in, ++g_all), 1);
}
static void *send_and_compute(void *p) { /* until the sum of all that came is `a` */
  fjob *of = p, j[SENDERS];
  IS(pion_aio_group_enter(of->io), 0);
  for (int i = 0; i < SENDERS; i++) { j[i] = (fjob){.f = sends_next, .io = of->io, .in = of->in}; fgo(&j[i]); }
  UNTIL(pion_aio_check(of->io) || g_came == SENDERS); /* its tasks, which may be at another thread by then */
  IS(g_came, SENDERS);
  g_computes = 1;
  UNTIL(g_sum == of->a);
  pion_aio_group_exit();
  return NULL;
}
static void one_by_chance(int64_t io, int plain, unsigned *x) {
  chan *c = CHAN(1 + any(x, 3)), *gate = CHAN(1);
  fjob j[3][THERE + 1] = {{{0}}}, of = {.io = io, .in = c}, *who[3 * THERE];
  int n = 0, all = 2 * THERE + plain, sent = SENDERS, late = any(x, 2);
  pthread_t t[3], other[THERE];
  uint64_t gone = 0;
  g_came = g_all = g_sum = g_computes = 0;
  watch_waits();
  for (int i = 0; i < all; i++) {
    int sends = i && !any(x, 3);
    who[i] = &j[i / THERE][i % THERE];
    *who[i] = (fjob){.f = takes_or_sends, .io = i < 2 * THERE ? io : 0, .in = c, .out = gate, .limit = sends, .nth = sends ? 1 + any(x, 2) : 0, .a = any(x, 1000) + 1};
    sent += who[i]->nth;
  }
  while (n < sent) {
    fjob *one = who[any(x, (unsigned)all)];
    if (!one->limit) { one->nth++; n++; }
  }
  of.a = sent * (sent + 1) / 2;
  for (int i = 0; i < 2; i++) {
    bits(&gone, any(x, 2));
    CHECK(!pthread_create(&t[i], NULL, wait_there, j[i]));
    until_waits(THERE * (i + 1));
  }
  for (int i = 0; i < plain; i++) CHECK(!pthread_create(&other[i], NULL, plainly, &j[2][i]));
  until_waits(all);
  bits(&gone, any(x, 2));
  CHECK(!pthread_create(&t[2], NULL, send_and_compute, &of));
  if (late) UNTIL(g_computes);
  __wrap_pion_chan_close(gate);
  for (int i = 0; i < 3; i++) CHECK(!pthread_join(t[i], NULL));
  for (int i = 0; i < plain; i++) CHECK(!pthread_join(other[i], NULL));
  pion_aio_test_gap(NULL);
  bits(&gone, 1);
  IS(g_sum, of.a);
  pion_rc_dec(c);
  pion_rc_dec(gate);
}
static void test_chan_by_chance(int64_t io, int plain) {
  unsigned x = by_chance();
  for (int i = 0; i < BY_CHANCE; i++) one_by_chance(io, plain, &x);
}
/* The tasks of one thread get what comes in the order in which they waited, also those that came while the first one was on
 * its way, and without one that gave up. `bare`: no thread has a bit, and they stand behind each other. `beside`: a task of
 * another thread waits there too, whose turn is the second one. */
static void comes_late(fjob *j) {
  int64_t v;
  if (j->a) { g_second = (int)j->a; UNTIL(g_second > j->a); } /* so long nobody else goes on at this thread */
  int64_t r = j->nth == 2 ? soft(j->io, j->in, 0, &v) : __wrap_pion_chan_recv(j->in, &v);
  j->got = r == 1 ? g_came + 1 : r;
  if (r == 1) g_came++;
}
static void *wait_in_line(void *p) {
  fjob *j = p;
  IS(pion_aio_group_enter(j->io), 0);
  for (int i = 0; i < 5; i++) {
    fgo(&j[i]);
    if (i == 1) while (g_waits < 2) IS(pion_aio_check(j->io), 0);
  }
  pion_aio_group_exit();
  return NULL;
}
static void test_chan_in_line(int64_t io, int bare, int beside) {
  uint64_t all = bare ? pion_aio_test_parties(0) : 0;
  chan *c = CHAN(1);
  fjob j[5], other = {.f = comes_late, .io = io, .in = c}, *in_line[5];
  pthread_t t[2];
  int n = 0;
  for (int i = 0; i < 5; i++) {
    j[i] = (fjob){.f = comes_late, .io = io, .in = c, .nth = i, .a = i == 2};
    if (i != 2) in_line[n++] = &j[i];
    if (!i && beside) in_line[n++] = &other;
  }
  g_second = g_came = 0;
  watch_waits();
  CHECK(!pthread_create(&t[0], NULL, wait_in_line, j));
  UNTIL(g_second);
  if (beside) CHECK(!pthread_create(&t[1], NULL, waits_there, &other));
  until_waits(2 + beside);
  IS(__wrap_pion_chan_send(c, 1), 1); /* the first one is called, and goes on only once the last three wait */
  g_second = 2;
  until_waits(5 + beside);
  UNTIL(g_came);
  pion_aio_task_cancel(j[2].id);
  UNTIL(j[2].got);
  IS(j[2].got, PION_AIO_E_CANCELED);
  for (int i = 0; i < n; i++) {
    if (i) IS(__wrap_pion_chan_send(c, 1), 1);
    UNTIL(g_came > i);
    IS(in_line[i]->got, i + 1);
  }
  for (int i = 0; i <= beside; i++) CHECK(!pthread_join(t[i], NULL));
  pion_aio_test_gap(NULL);
  if (bare) pion_aio_test_parties(all);
  pion_rc_dec(c);
}
/* Threads that wait first do not keep the tasks from their turn. */
static void test_chan_in_turn(int64_t io) {
  chan *c = CHAN(1);
  call a[2] = {{.c = c}, {.c = c}};
  fjob j = {.f = once, .io = io, .in = c};
  pthread_t t[2];
  watch_waits();
  for (int i = 0; i < 2; i++) { CHECK(!pthread_create(&t[i], NULL, takes_one, &a[i])); until_waits(i + 1); }
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  while (g_waits < 3) IS(pion_aio_check(io), 0);
  IS(__wrap_pion_chan_send(c, 1), 1);
  CHECK(!pthread_join(t[0], NULL)); /* before that no other thread is called, whoever's turn it is */
  for (int i = 1; i < 3; i++) IS(__wrap_pion_chan_send(c, i + 1), 1);
  pion_aio_group_exit();
  CHECK(!pthread_join(t[1], NULL));
  pion_aio_test_gap(NULL);
  IS(a[0].v, 1);
  IS(j.got, 2);
  IS(a[1].v, 3);
  pion_rc_dec(c);
}
/* However many wait, nobody goes past them: a step for each other thread that has some there, at most. */
static void test_chan_many(int64_t io) {
  enum { MANY = 1000, VALUES = 20000 };
  static fjob j[MANY];
  chan *c = CHAN(64);
  int64_t sum = 0;
  IS(pion_aio_group_enter(io), 0);
  watch_waits();
  for (int i = 0; i < MANY; i++) { j[i] = (fjob){.f = takes_all, .io = io, .in = c}; fgo(&j[i]); }
  while (g_waits < MANY) IS(pion_aio_check(io), 0);
  int64_t passed = pion_aio_test_passed();
  for (int i = 0; i < VALUES; i++) IS(__wrap_pion_chan_send(c, i), 1);
  passed = pion_aio_test_passed() - passed;
  __wrap_pion_chan_close(c);
  pion_aio_group_exit();
  pion_aio_test_gap(NULL);
  for (int i = 0; i < MANY; i++) sum += j[i].got;
  IS(sum, (int64_t)VALUES * (VALUES - 1) / 2);
  if (passed >= MANY) fprintf(stderr, "%d values went past %lld that wait\n", VALUES, (long long)passed);
  CHECK(passed < MANY);
  pion_rc_dec(c);
}
/* Nor do those of threads without a bit, however many threads: whoever comes there finds the one of its thread in a few steps,
 * and so does one that ran, and whoever finds no value has nothing to look for. Some are canceled in the end, and each value
 * comes all the same. */
enum { BARE = 64, FOUR = 4 };
static void takes_some(fjob *j) { for (int64_t v; soft(j->io, j->in, 0, &v) == 1;) j->got += v; }
static void *many_there(void *p) {
  fjob *j = p;
  IS(pion_aio_group_enter(j->io), 0);
  for (int i = 0; i < FOUR; i++) fgo(&j[i]);
  pion_aio_group_exit();
  return NULL;
}
static void test_chan_many_bare(int64_t io) {
  enum { VALUES = TIMES(400, 100), STEPS = 2 * 12 }; /* twice for each value, 6 for 64 threads if the tree were even */
  static fjob j[BARE][FOUR];
  uint64_t all = pion_aio_test_parties(0);
  chan *c = CHAN(64);
  pthread_t t[BARE];
  int64_t sum = 0;
  watch_waits();
  for (int i = 0; i < BARE; i++) {
    for (int k = 0; k < FOUR; k++) j[i][k] = (fjob){.f = k == i % FOUR ? takes_some : takes_all, .io = io, .in = c};
    CHECK(!pthread_create(&t[i], NULL, many_there, j[i]));
  }
  until_waits(BARE * FOUR);
  int64_t passed = pion_aio_test_passed(), v;
  for (int i = 0; i < VALUES; i++) {
    IS(__wrap_pion_chan_send(c, i), 1);
    until_waits(BARE * FOUR + i + 1);
    IS(__wrap_pion_chan_recv_timeout(c, 0, &v), -1);
  }
  passed = pion_aio_test_passed() - passed;
  pion_aio_test_gap(NULL);
  for (int i = 0; i < 2 * BARE; i++) {
    if (i < BARE) pion_aio_task_cancel(j[i][i % FOUR].id);
    IS(__wrap_pion_chan_send(c, VALUES + i), 1);
  }
  __wrap_pion_chan_close(c);
  for (int i = 0; i < BARE; i++) {
    CHECK(!pthread_join(t[i], NULL));
    for (int k = 0; k < FOUR; k++) sum += j[i][k].got;
  }
  pion_aio_test_parties(all);
  IS(sum, (int64_t)(VALUES + 2 * BARE) * (VALUES + 2 * BARE - 1) / 2);
  if (passed > VALUES * STEPS) fprintf(stderr, "%d values went past %lld that wait\n", VALUES, (long long)passed);
  CHECK(passed <= VALUES * STEPS);
  pion_rc_dec(c);
}
/* One `Io` ends while its tasks wait for the same as those of another one. */
static void test_chan_io_ends(int64_t io) {
  chan *c = CHAN(1);
  int64_t other = pion_aio_open(PION_AIO_FIBERS, 8);
  fjob a = {.f = softly, .io = other, .in = c}, b = {.f = once, .io = io, .in = c}, of = {.io = other, .in = c};
  pthread_t t;
  watch_waits();
  IS(pion_aio_group_enter(other), 0);
  fgo(&a);
  while (g_waits < 1) IS(pion_aio_check(other), 0);
  IS(pion_aio_group_enter(io), 0);
  fgo(&b);
  while (g_waits < 2) IS(pion_aio_check(io), 0);
  CHECK(!pthread_create(&t, NULL, shuts, &of));
  while (!a.got) IS(pion_aio_sleep(io, 1), 0);
  CHECK(a.got == PION_AIO_E_CLOSED || a.got == PION_AIO_E_CANCELED);
  IS(__wrap_pion_chan_send(c, 7), 1);
  pion_aio_group_exit();
  pion_aio_group_exit();
  CHECK(!pthread_join(t, NULL));
  IS(b.got, 7);
  pion_aio_test_gap(NULL);
  pion_rc_dec(c);
}
/* A cancel and a value at the same moment: the value is with the task or still in the channel, never both and never gone. */
static void *cancels_eight(void *p) { fjob *j = p; for (int i = 0; i < 8; i++) pion_aio_task_cancel(j[i].id); return NULL; }
typedef struct { chan *c; int64_t sum; int n; } taker;
static void *takes_things(void *p) {
  taker *a = p;
  for (int64_t v; __wrap_pion_chan_recv(a->c, &v) > 0; a->n++) let_go(v);
  return NULL;
}
static void takes_thing(fjob *j) {
  int64_t v;
  j->got = soft(j->io, j->in, 0, &v);
  if (j->got == 1) let_go(v);
}
static void gives_thing(fjob *j) {
  int64_t v = thing();
  j->got = soft(j->io, j->in, 1, &v);
  let_go(v);
}
static void test_chan_canceled(int64_t io) {
  for (int round = 0; round < 60; round++) {
    int sends = round & 1, got = 0;
    chan *c = __wrap_pion_chan_new(sends ? 1 : 8, 1);
    taker a = {.c = c};
    fjob j[8];
    pthread_t t, by;
    IS(pion_aio_group_enter(io), 0);
    watch_waits();
    for (int i = 0; i < 8; i++) { j[i] = (fjob){.f = sends ? gives_thing : takes_thing, .io = io, .in = c}; fgo(&j[i]); }
    while (g_waits < 8 - sends) IS(pion_aio_check(io), 0);
    pion_aio_test_gap(round & 2 ? dawdle : NULL);
    CHECK(!pthread_create(&t, NULL, cancels_eight, j));
    if (sends) CHECK(!pthread_create(&by, NULL, takes_things, &a));
    else for (int i = 0; i < 8; i++) { int64_t v = thing(); IS(__wrap_pion_chan_send(c, v), 1); let_go(v); }
    pion_aio_group_exit();
    CHECK(!pthread_join(t, NULL));
    __wrap_pion_chan_close(c);
    if (sends) CHECK(!pthread_join(by, NULL));
    for (int i = 0; i < 8; i++) {
      CHECK(j[i].got == 1 || j[i].got == PION_AIO_E_CANCELED);
      got += j[i].got == 1;
    }
    if (!sends) takes_things(&a);
    IS(sends ? a.n : a.n + got, sends ? got : 8);
    IS(g_things, 0);
    pion_rc_dec(c);
  }
  pion_aio_test_gap(NULL);
}
/* Two that wake each other go ahead of the rest, but not for ever; and so does one that never has to wait. */
static _Atomic int g_enough;
static void comes(fjob *j) { j->got = g_came++; }
static void bounces(fjob *j) {
  for (int64_t v; __wrap_pion_chan_recv(j->in, &v) > 0;) if (!__wrap_pion_chan_send(j->out, v)) return;
}
static void to_itself(fjob *j) {
  int64_t v = 1;
  while (!g_enough) { IS(soft(j->io, j->in, 1, &v), 1); IS(soft(j->io, j->in, 0, &v), 1); }
}
static void test_chan_turns(int64_t io) {
  chan *a = CHAN(1), *b = CHAN(1), *own = CHAN(0);
  fjob j[3] = {{.f = bounces, .io = io, .in = a, .out = b}, {.f = bounces, .io = io, .in = b, .out = a}, {.f = to_itself, .io = io, .in = own}};
  g_enough = 0;
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) fgo(&j[i]);
  IS(__wrap_pion_chan_send(a, 1), 1);
  for (int i = 0; i < 20; i++) IS(pion_aio_check(io), 0);
  __wrap_pion_chan_close(a);
  __wrap_pion_chan_close(b);
  fgo(&j[2]);
  for (int i = 0; i < 20; i++) IS(pion_aio_check(io), 0);
  g_enough = 1;
  pion_aio_group_exit();
  /* One that is woken goes on before those that have not begun. */
  chan *c = CHAN(1);
  fjob first = {.f = in_crowd, .io = io, .in = c}, k[10];
  g_came = 0;
  IS(pion_aio_group_enter(io), 0);
  fgo(&first);
  IS(pion_aio_check(io), 0);
  for (int i = 0; i < 10; i++) { k[i] = (fjob){.f = comes, .io = io}; fgo(&k[i]); }
  IS(__wrap_pion_chan_send(c, 1), 1);
  pion_aio_group_exit();
  IS(first.got, 0);
  pion_rc_dec(a);
  pion_rc_dec(b);
  pion_rc_dec(own);
  pion_rc_dec(c);
}
/* One hands work to others and takes their answers, again and again, and each wake goes in front. Those that only stand by in
 * the queue have their turn all the same: of `n` that can go on each within `n * (IN_A_ROW + 1)` switches. */
enum {
  HELPERS = 100, ROW = 32, /* `IN_A_ROW` */
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
  OTHERS = 100
#else
  OTHERS = 900
#endif
};
static struct { chan *to[HELPERS], *back; int helpers, rounds, over, turns, late; } g_work;
static void gives_work(fjob *j) {
  int64_t v;
  for (int i = 0; i < g_work.rounds; i++) {
    for (int k = 0; k < g_work.helpers; k++) IS(__wrap_pion_chan_send(g_work.to[k], k), 1);
    for (int k = 0; k < g_work.helpers; k++) IS(__wrap_pion_chan_recv(g_work.back, &v), 1);
  }
  g_work.over = 1;
  for (int k = 0; k < g_work.helpers; k++) __wrap_pion_chan_close(g_work.to[k]);
  j->got = 1;
}
static void stands_by(fjob *j) {
  for (; !g_work.over; g_work.turns++) {
    int32_t n = pion_aio_test_ready() + 1, from = pion_aio_test_switches();
    IS(pion_aio_check(j->io), 0);
    int32_t took = pion_aio_test_switches() - from;
    if (took > n * (ROW + 1) && !g_work.late++) fprintf(stderr, "one of %d that could go on waited for %d switches\n", n, took);
  }
}
static void test_chan_stands_by(int64_t io) {
  static fjob j[HELPERS + OTHERS];
  static const struct { int helpers, shared, others, rounds; } ways[] = {{1, 0, OTHERS, 33 * OTHERS}, {2, 0, 1, 1000}, {2, 1, 1, 1000}, {HELPERS, 0, 1, 20}};
  for (int way = 0; way < 4; way++) {
    int n = 0, helpers = ways[way].helpers;
    fjob first = {.f = gives_work, .io = io};
    g_work.helpers = helpers;
    g_work.rounds = ways[way].rounds;
    g_work.over = g_work.turns = g_work.late = 0;
    g_work.back = CHAN(1);
    for (int k = 0; k < helpers; k++) g_work.to[k] = k && ways[way].shared ? g_work.to[0] : CHAN(1);
    IS(pion_aio_group_enter(io), 0);
    for (int k = 0; k < helpers; k++) j[n++] = (fjob){.f = bounces, .io = io, .in = g_work.to[k], .out = g_work.back};
    for (int k = 0; k < ways[way].others; k++) j[n++] = (fjob){.f = stands_by, .io = io};
    for (int i = 0; i < n; i++) fgo(&j[i]);
    fgo(&first);
    pion_aio_group_exit();
    IS(first.got, 1);
    CHECK(g_work.turns > ways[way].others);
    IS(g_work.late, 0);
    pion_rc_dec(g_work.back);
    for (int k = 0; k < (ways[way].shared ? 1 : helpers); k++) pion_rc_dec(g_work.to[k]);
  }
}
#if defined(__linux__) && !defined(__SANITIZE_THREAD__) /* it allows no thread behind a `fork` */
/* At a `fork` a task of another thread is on its way, and nobody will say in the child that it has come. So nobody there gets
 * the bit of that thread, or what comes for the new one would lie there for ever. Of the threads without a bit: the one on its
 * way still stands where the others are looked for, though its stack, if that is the thread's own, belongs to another one. */
enum { WITH_BIT, WITHOUT, ITSELF };
static void *one_called(void *p) {
  fjob *j = p, busy = {.f = keeps_busy, .io = j->io};
  IS(pion_aio_group_enter(j->io), 0);
  if (j->a == ITSELF) {
    fgo(&busy);
    takes_next(j);
  } else {
    fgo(j);
    while (!g_waits) IS(pion_aio_check(j->io), 0);
    fgo(&busy);
  }
  pion_aio_group_exit();
  return NULL;
}
static void *writes_over(void *p) { /* the stack it was given, while all the others are at theirs */
  volatile char all[65536];
  for (size_t i = 0; i < sizeof all; i++) all[i] = 0x55;
  g_came++;
  UNTIL(g_came >= 8);
  return all[0] ? p : NULL;
}
static void in_child(chan *c) {
  fjob j = {.f = takes_next, .io = pion_aio_open(PION_AIO_FIBERS, 8), .in = c};
  pthread_t t[8];
  alarm(30);
  g_came = 0;
  for (int i = 0; i < 8; i++) CHECK(!pthread_create(&t[i], NULL, writes_over, NULL));
  for (int i = 0; i < 8; i++) CHECK(!pthread_join(t[i], NULL));
  watch_waits();
  CHECK(!pthread_create(&t[0], NULL, waits_there, &j));
  until_waits(1);
  IS(pion_aio_test_parties(0), 0);
  IS(__wrap_pion_chan_send(c, 3), 1);
  CHECK(!pthread_join(t[0], NULL));
  IS(j.got, 3);
  _exit(0);
}
static void test_chan_forked(int64_t io, int which) {
  uint64_t all = pion_aio_test_parties(0), one = all & -all, two = which == WITH_BIT ? one | one << 1 : 0;
  chan *c = CHAN(4);
  fjob j = {.f = takes_next, .io = io, .in = c, .a = which};
  call a = {.c = c};
  pthread_t t, plain;
  int how;
  if (two) pion_aio_test_parties(two);
  g_second = 0;
  watch_waits();
  CHECK(!pthread_create(&t, NULL, one_called, &j));
  UNTIL(g_second);
  CHECK(!pthread_create(&plain, NULL, takes_one, &a));
  until_waits(2);
  for (int i = 0; i < 2; i++) IS(__wrap_pion_chan_send(c, i + 1), 1); /* the first one is told to look for the second */
  CHECK(!pthread_join(plain, NULL));
  pid_t child = forks();
  if (!child) in_child(c);
  CHECK(waitpid(child, &how, 0) == child);
  IS(how, 0);
  g_second = 2;
  CHECK(!pthread_join(t, NULL));
  pion_aio_test_gap(NULL);
  IS(j.got, 1);
  IS(a.v, 2);
  IS(pion_aio_test_parties(all), two);
  pion_rc_dec(c);
}
#endif
#ifndef __APPLE__
/* A channel that one thread has for itself, and another one comes: right before the first says that it is at it, which it then
 * must not be without the lock, and while it is, when the other one has to wait. Or it said so a moment before, and that shows
 * no sooner than when the system has stopped it (31): then the other one waits as well, until it is through (7), and whoever
 * goes on from there has to see that it is no longer its own. */
static struct { chan *c; _Atomic int at; int alone; pthread_t by; } g_owned;
static void *comes_too(void *p) { IS(__wrap_pion_chan_send(g_owned.c, 2), 1); return p; }
static _Atomic int g_other_waits, g_shows_late, g_still_its;
static void owned(int32_t at) {
  if (at == 31 && atomic_load(&g_shows_late)) g_still_its = pion_aio_test_inside(g_owned.c, 1);
  if (at == 7) {
    g_other_waits = 1;
    if (atomic_exchange(&g_shows_late, 0)) pion_aio_test_inside(g_owned.c, 0);
  }
  if (at == 8) g_owned.alone++;
  if (at != g_owned.at) return;
  g_owned.at = 0;
  CHECK(!pthread_create(&g_owned.by, NULL, comes_too, NULL));
  if (at == 6) CHECK(!pthread_join(g_owned.by, NULL));
  else UNTIL(g_other_waits);
}
static void has_it(fjob *j) {
  int64_t v, sum = 0;
  IS(__wrap_pion_chan_send(j->in, 1), 1); /* from here on it is this thread's */
  g_owned.alone = 0;
  g_owned.at = (int)j->a;
  pion_aio_test_gap(owned);
  IS(__wrap_pion_chan_try_send(j->in, 4), 1);
  int alone = g_owned.alone;
  if (j->a == 8) CHECK(!pthread_join(g_owned.by, NULL));
  for (int i = 0; i < 3; i++) { IS(__wrap_pion_chan_recv(j->in, &v), 1); sum += v; }
  pion_aio_test_gap(NULL);
  IS(sum, 7);
  IS(alone, j->a == 8);
  IS(g_owned.alone, alone); /* and never again */
  j->got = 1;
}
static void test_chan_owned(int64_t io) {
  for (int way = 0; way < 3; way++) {
    g_other_waits = 0;
    g_shows_late = way == 2;
    g_owned.c = CHAN(8);
    fjob j = {.f = has_it, .io = io, .in = g_owned.c, .a = way == 1 ? 8 : 6};
    IS(pion_aio_group_enter(io), 0);
    fgo(&j);
    pion_aio_group_exit();
    IS(j.got, 1);
    IS(g_other_waits, way > 0);
    IS(g_still_its, 0);
    pion_rc_dec(g_owned.c);
  }
}
/* The same without a word from the test about when: the other one comes while the first sends and takes as fast as it can.
 * What both have brought is there once, each one's own in its order. Without `membarrier` some of it is gone, or there twice.
 * A longer run with `-DBREAKS=`. */
#ifndef BREAKS
#define BREAKS 3000
#define BREAKS_FOR 60000
#else
#define BREAKS_FOR (INT64_MAX / 2)
#endif
enum { ANOTHER = 1 << 30 };
static struct { chan *c; int64_t got; _Atomic int go, done; } g_breaks;
static void *breaks_in(void *p) {
  unsigned x = 88172645;
  for (int n = 1;; n++) {
    int go;
    for (unsigned i = 1; (go = g_breaks.go) < n; i++) {
      if (go < 0) return p;
      if (i % 4096 == 0) sched_yield();
    }
    for (volatile unsigned wait = any(&x, 200); wait; wait--) {}
    g_breaks.got = ANOTHER;
    IS(n & 1 ? __wrap_pion_chan_send(g_breaks.c, ANOTHER) : __wrap_pion_chan_recv(g_breaks.c, &g_breaks.got), 1);
    g_breaks.done = n;
  }
}
static void has_it_at_first(fjob *j) {
  int64_t until = now_us() + BREAKS_FOR;
  for (int n = 1; n <= BREAKS && (n == 1 || now_us() < until); n++, j->got++) { /* once, however long the system kept it from that */
    chan *c = g_breaks.c = CHAN(8);
    int64_t in = 0, out = 0, missing = ANOTHER, v; /* so many of its own */
    int others = 0, over;
    for (; in < 4; in++) IS(__wrap_pion_chan_send(c, in), 1);
    g_breaks.go = n;
    for (unsigned i = 1; (over = g_breaks.done == n), out < in; i++) {
      if (!over) IS(__wrap_pion_chan_send(c, in++), 1);
      if (over && out == in - 1 && !(n & 1) && missing == ANOTHER) { missing = out++; break; } /* the last one was taken */
      IS(__wrap_pion_chan_recv(c, &v), 1);
      if (v == ANOTHER) others++;
      else {
        if (v != out && missing == ANOTHER) missing = out++;
        IS(v, out++);
      }
      if (i % 4096 == 0) sched_yield();
    }
    while (__wrap_pion_chan_recv_timeout(c, 0, &v) > 0) { IS(v, ANOTHER); others++; }
    IS(others, n & 1);
    IS(missing, g_breaks.got);
    pion_rc_dec(c);
  }
  g_breaks.go = -1;
}
static void test_chan_breaks(int64_t io) {
  for (int left = TIMES(8, 2); left; left--) { /* where the system has both on one core nothing shows, so each time with a new thread */
    fjob j = {.f = has_it_at_first, .io = io};
    pthread_t t;
    g_breaks.go = g_breaks.done = 0;
    CHECK(!pthread_create(&t, NULL, breaks_in, NULL));
    IS(pion_aio_group_enter(io), 0);
    fgo(&j);
    pion_aio_group_exit();
    CHECK(!pthread_join(t, NULL));
    CHECK(j.got > 0);
  }
}
#endif
/* A thread to which little comes from others does not stay awake for it; one without tasks never does, nor any where only one
 * can run at a time. */
int32_t pion_aio_test_looked(void);
void pion_aio_test_beside(int32_t cores);
static void *takes_all_on_one(void *p) {
#ifdef __linux__
  cpu_set_t one; /* the first of those that it may use */
  int at = 0;
  CHECK(!sched_getaffinity(0, sizeof one, &one));
  while (!CPU_ISSET(at, &one)) at++;
  CPU_ZERO(&one);
  CPU_SET(at, &one);
  CHECK(!sched_setaffinity(0, sizeof one, &one));
  pion_aio_test_beside(0);
#else
  pion_aio_test_beside(1);
#endif
  return takes_all_there(p);
}
static void test_chan_rare(int64_t io) {
  enum { RARE = 200 };
  for (int way = 0; way < 3; way++) {
    chan *c = CHAN(1);
    fjob of = {.io = io, .in = c, .a = way > 0};
    pthread_t t;
    int32_t looked = pion_aio_test_looked();
    pion_aio_test_beside(2);
    watch_waits();
    CHECK(!pthread_create(&t, NULL, way > 1 ? takes_all_on_one : takes_all_there, &of));
    for (int i = 0; i < RARE; i++) {
      until_waits(i + 1); /* the last one has been taken */
      until_parks(i + 1); /* and it sleeps, or is about to */
      IS(__wrap_pion_chan_send(c, 1), 1);
    }
    __wrap_pion_chan_close(c);
    CHECK(!pthread_join(t, NULL));
    looked = pion_aio_test_looked() - looked;
    if (looked > 12) fprintf(stderr, "looked on %d times in vain\n", looked);
    CHECK(way == 1 ? looked > 0 && looked <= 12 : !looked);
    pion_rc_dec(c);
  }
  pion_aio_test_beside(0);
  pion_aio_test_gap(NULL);
}
/* Tasks of four threads and two plain threads wait for the same, and the one that was woken is gone at once, or its time is
 * over or it is canceled at that very moment. Either less is sent than wait for ever, and then nothing may stay there (or,
 * where they send, no room); or it goes on until each of these has had something. A wake that nobody passes on is a wait
 * without an end in both. A longer run with `-DBATCHES=`. */
#ifndef BATCHES
#define BATCHES 16
#endif
enum { AT_ONCE = 32, STEP = 30 /* us */, FOR_EVER = 0, FOR_A_WHILE, UNTIL_CANCELED, FOR_EVER_TOO, KINDS };
static struct {
  int64_t io, from;
  int sends;
  chan *c[AT_ONCE];
  int plain[AT_ONCE]; /* the plain threads wait for ever too */
  fjob j[4][AT_ONCE][KINDS];
  _Atomic int begun[AT_ONCE], through[AT_ONCE], still[AT_ONCE]; /* still: so many wait for ever */
  _Atomic int64_t sum[AT_ONCE];
} g_many;
static void came_through(int k, int64_t v, int for_ever) {
  g_many.sum[k] += v;
  g_many.through[k]++;
  if (for_ever) g_many.still[k]--;
}
static void one_of_many(fjob *j) {
  int64_t v = j->nth + 1, r;
  int k = (int)j->a / KINDS, kind = (int)j->a % KINDS;
  if (kind == UNTIL_CANCELED || (g_many.sends && kind == FOR_A_WHILE)) r = soft(j->io, j->in, g_many.sends, &v);
  else if (g_many.sends) r = __wrap_pion_chan_send(j->in, v);
  else r = kind == FOR_A_WHILE ? __wrap_pion_chan_recv_timeout(j->in, 1, &v) : __wrap_pion_chan_recv(j->in, &v);
  if (r == 1) came_through(k, v, kind == FOR_EVER || kind == FOR_EVER_TOO);
}
static void *starts_many(void *p) { /* one after the other, so that the time of each is over at another moment */
  fjob(*j)[KINDS] = p;
  unsigned x = (unsigned)(uintptr_t)p ^ (unsigned)g_many.from;
  IS(pion_aio_group_enter(g_many.io), 0);
  for (int k = 0; k < AT_ONCE; k++) {
    do IS(pion_aio_check(g_many.io), 0);
    while (now_us() < g_many.from + STEP * k);
    for (int i = 0, first = (int)any(&x, KINDS); i < KINDS; i++) {
      int kind = (first + i) % KINDS;
      j[k][kind] = (fjob){.f = one_of_many, .io = g_many.io, .in = g_many.c[k], .a = k * KINDS + kind, .nth = (int32_t)any(&x, 1000)};
      fgo(&j[k][kind]);
    }
    g_many.begun[k]++;
  }
  pion_aio_group_exit();
  return NULL;
}
static void *waits_beside(void *p) { /* a plain thread, at one after the other */
  for (int k = 0; k < AT_ONCE; k++) {
    int64_t v = 5;
    int32_t r = g_many.sends ? __wrap_pion_chan_send(g_many.c[k], v) : g_many.plain[k] ? __wrap_pion_chan_recv(g_many.c[k], &v) : __wrap_pion_chan_recv_timeout(g_many.c[k], 1, &v);
    if (r == 1) came_through(k, v, g_many.plain[k]);
  }
  return p;
}
static void until_its_time(int k, unsigned *x) { /* when that of its tasks is over, more or less */
  int64_t then = g_many.from + 1000 + STEP * k + any(x, 120) - 60;
  UNTIL(g_many.begun[k] == 4 && now_us() >= then);
}
static void *cancels_many(void *p) {
  unsigned x = (unsigned)g_many.from | 1;
  for (int k = 0; k < AT_ONCE; k++) {
    until_its_time(k, &x);
    for (int i = 0, first = (int)any(&x, 4); i < 4; i++)
      for (int kind = FOR_A_WHILE + !g_many.sends; kind <= UNTIL_CANCELED; kind++) pion_aio_task_cancel(g_many.j[(first + i) % 4][k][kind].id);
  }
  return p;
}
static void test_chan_batch(int64_t io, int sends) {
  pthread_t t[7];
  int64_t sum[AT_ONCE] = {0}, v;
  int n[AT_ONCE];
  g_many.io = io;
  g_many.sends = sends;
  g_many.from = now_us() + 100;
  unsigned x = (unsigned)g_many.from * 7 | 1;
  for (int k = 0; k < AT_ONCE; k++) {
    int most = 1 + (int)any(&x, 3);
    g_many.begun[k] = g_many.through[k] = 0;
    g_many.sum[k] = 0;
    g_many.plain[k] = sends || any(&x, 2);
    g_many.still[k] = 8 + 2 * g_many.plain[k];
    n[k] = any(&x, 2) ? 0 : 1 + (int)any(&x, (unsigned)g_many.still[k]); /* 0: until each has had something */
    g_many.c[k] = CHAN(most);
    for (int i = 0; sends && i < most; i++) { IS(__wrap_pion_chan_send(g_many.c[k], 7), 1); sum[k] -= 7; }
  }
  for (int i = 0; i < 4; i++) CHECK(!pthread_create(&t[i], NULL, starts_many, g_many.j[i]));
  for (int i = 4; i < 6; i++) CHECK(!pthread_create(&t[i], NULL, waits_beside, NULL));
  CHECK(!pthread_create(&t[6], NULL, cancels_many, NULL));
  for (int k = 0; k < AT_ONCE; k++) {
    until_its_time(k, &x);
    for (int i = 0; n[k] ? i < n[k] : g_many.still[k] > 0; i++) {
      for (volatile unsigned wait = any(&x, 400); wait; wait--) {}
      v = 1 + i;
      if (n[k]) IS(sends ? __wrap_pion_chan_recv(g_many.c[k], &v) : __wrap_pion_chan_send(g_many.c[k], v), 1);
      else if ((sends ? __wrap_pion_chan_recv_timeout(g_many.c[k], 0, &v) : __wrap_pion_chan_try_send(g_many.c[k], v)) != 1) { sched_yield(); continue; }
      sum[k] += v;
    }
    UNTIL(!n[k] || g_many.through[k] == n[k]); /* nothing comes any more that would call one */
    __wrap_pion_chan_close(g_many.c[k]);
  }
  for (int i = 0; i < 7; i++) CHECK(!pthread_join(t[i], NULL));
  for (int k = 0; k < AT_ONCE; k++) {
    while (__wrap_pion_chan_recv_timeout(g_many.c[k], 0, &v) > 0) {
      CHECK(sends || !n[k]);
      sum[k] += sends ? v : -v;
    }
    if (n[k]) IS(g_many.through[k], n[k]);
    IS(g_many.sum[k], sum[k]);
    pion_rc_dec(g_many.c[k]);
  }
}
#ifdef __APPLE__
int32_t pion_aio_test_late_sleeps(void), pion_aio_test_words(int32_t on);
static int g_in_words; /* whether a thread sleeps in the word that it waits for, and not in a condition, as before macOS 14.4 */
#endif
static void test_chan_alone(void) {
  RUN(test_chan_order());
  RUN(test_chan_objects());
  RUN(test_chan_called_in_turn());
  RUN(test_chan_sleeps());
  RUN(test_chan_drain());
  RUN(test_chan_stack_gone());
  for (int i = 1; i <= 2; i++) RUN(test_chan_little_room(0, i));
  RUN(test_chan_idle());
#ifdef __linux__
  RUN(test_chan_signal());
#elif defined(__APPLE__)
  if (g_in_words) RUN(test_chan_signal());
#endif
#if !defined(__SANITIZE_THREAD__) && !defined(_WIN32)
  RUN(test_chan_ends());
#endif
  pion_aio_test_gap(NULL);
}
#ifdef __APPLE__
/* As before macOS 14.4: there a thread that waits for so long at most may go on late, but is woken all the same. */
static void in_a_bed(void) {
  chan *none = CHAN(1);
  int64_t v;
  int32_t late = pion_aio_test_late_sleeps();
  while (pion_aio_test_late_sleeps() == late) IS(__wrap_pion_chan_recv_timeout(none, 2, &v), -1); /* the time may be over before it sleeps */
  pion_rc_dec(none);
}
static void test_chan_in_beds(void) {
  pion_aio_test_words(g_in_words = 0);
  RUN(in_a_bed());
  test_chan_alone();
  g_in_words = pion_aio_test_words(1);
}
#endif
/* Plain threads that take long after waking are woken directly instead of waiting for the first to run `arrive()`;
 * fast ones stay throttled to one in flight, and flip back from slow to throttled after a fast wakeup. */
static _Atomic int g_woke_before_arrive, g_let_arrive, g_task_wakes_on;
static void wakes_threads(int32_t at) {
  counts_waits(at);
  if (at == 3 && atomic_load(&g_task_wakes_on)) {
    g_woke_before_arrive++;
    UNTIL(atomic_load(&g_let_arrive));
  }
}
static void spin_until_us(int64_t us) {
  int64_t t0 = now_us();
  while (now_us() - t0 < us) {}
}
void pion_aio_test_chan_took(int64_t ns);
int32_t pion_aio_test_chan_slow(void *ch);
typedef struct { chan *c; int n; } took_arg;
static void *wakes_and_marks_slow(void *p) {
  chan *c = p;
  int64_t v = 0;
  IS(__wrap_pion_chan_recv(c, &v), 1);
  IS(v, 100);
  spin_until_us(200); /* 200 us, well above `SLOW_BASE << SLOW_SHIFT` (~8 us) */
  chan *made = CHAN(1); /* what most threads make of it goes to another channel: that is nothing given back (`gives_back`) */
  IS(__wrap_pion_chan_send(made, v), 1);
  pion_rc_dec(made);
  parray none = {.stride = 8};
  IS(__wrap_pion_chan_try_drain(c, &none, 1), 0); /* commits `c->slow > 0`, as the next receive of `feeds_took` does */
  return NULL;
}
static void *feeds_took(void *p) {
  took_arg *a = p;
  int64_t v = 0;
  for (int i = 0; i < a->n; i++) {
    IS(i & 1 ? __wrap_pion_chan_recv_timeout(a->c, 3600000, &v) : __wrap_pion_chan_recv(a->c, &v), 1); /* one with a limit counts as well */
    IS(v, 100 + i);
    IS(__wrap_pion_chan_recv_timeout(a->c, 0, &v), -1); /* commits `slow_note` using overridden `took` */
  }
  return NULL;
}
static void mark_chan_slow(chan *c) {
  pthread_t t;
  g_waits = g_parks = 0;
  pion_aio_test_gap(counts_waits);
  CHECK(!pthread_create(&t, NULL, wakes_and_marks_slow, c));
  until_parks(1);
  IS(__wrap_pion_chan_send(c, 100), 1);
  CHECK(!pthread_join(t, NULL));
  pion_aio_test_gap(NULL);
}
static void feed_chan_took(chan *c, int64_t ns, int n) {
  took_arg a = {.c = c, .n = n};
  pthread_t t;
  g_waits = g_parks = 0;
  pion_aio_test_chan_took(ns);
  pion_aio_test_gap(counts_waits);
  CHECK(!pthread_create(&t, NULL, feeds_took, &a));
  for (int i = 0; i < n; i++) {
    until_waits(i + 1); /* not `until_parks`: one that is called a second time for the value before lies down twice */
    IS(__wrap_pion_chan_send(c, 100 + i), 1);
  }
  CHECK(!pthread_join(t, NULL));
  pion_aio_test_gap(NULL);
  pion_aio_test_chan_took(-1);
}
static void sends_four(fjob *j) {
  int64_t v = 0;
  for (int i = 0; i < 4; i++) IS(__wrap_pion_chan_send(j->in, 10 + i), 1);
  IS(__wrap_pion_chan_recv_timeout(j->in, 0, &v), -1); /* all four went straight to waiting threads */
  UNTIL(g_woke_before_arrive == 4); /* all four woke before any ran `arrive()` */
  g_let_arrive = 1;
  IS(__wrap_pion_chan_send(j->in, 14), 1); /* the fifth still wakes across concurrent `arrive()` */
  j->got = 1;
}
static void check_parallel_burst(int64_t io, chan *c) {
  enum { SOME = 5 };
  call a[SOME];
  pthread_t t[SOME];
  fjob j = {.f = sends_four, .io = io, .in = c};
  int seen = 0;
  g_woke_before_arrive = g_let_arrive = 0;
  g_task_wakes_on = 1;
  g_waits = g_parks = 0;
  pion_aio_test_gap(wakes_threads);
  pion_aio_test_tick(1000); /* keep turns short so `long_way` does not mask a throttled wake */
  for (int i = 0; i < SOME; i++) {
    a[i] = (call){.c = c, .ms = i & 1 ? 3600000 : 0};
    CHECK(!pthread_create(&t[i], NULL, takes_one, &a[i]));
  }
  until_parks(SOME);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_group_exit();
  for (int i = 0; i < SOME; i++) {
    CHECK(!pthread_join(t[i], NULL));
    IS(a[i].r, 1);
    CHECK(a[i].v >= 10 && a[i].v < 10 + SOME);
    seen |= 1 << (a[i].v - 10);
  }
  pion_aio_test_tick(0);
  pion_aio_test_gap(NULL);
  g_task_wakes_on = 0;
  IS(j.got, 1);
  IS(seen, (1 << SOME) - 1);
}
static void test_chan_task_wakes_threads(int64_t io) {
  chan *c = CHAN(5);
  mark_chan_slow(c);
  check_parallel_burst(io, c);
  pion_rc_dec(c);
}
static void sends_burst_throttled(fjob *j) {
  int64_t v = 0;
  int drained = 0;
  for (int i = 0; i < 32; i++) IS(__wrap_pion_chan_send(j->in, 10 + i), 1);
  UNTIL(g_woke_before_arrive >= 1);
  while (__wrap_pion_chan_recv_timeout(j->in, 0, &v) == 1) drained++;
  IS(drained, 31); /* only the first waiter got a value before `arrive()` */
  IS(g_woke_before_arrive, 1);
  g_let_arrive = 1;
  j->got = 1;
}
static void check_throttled_burst(int64_t io, chan *c) {
  enum { SOME = 4 };
  call a[SOME];
  pthread_t t[SOME];
  fjob j = {.f = sends_burst_throttled, .io = io, .in = c};
  int got_one = 0, got_zero = 0;
  g_woke_before_arrive = g_let_arrive = 0;
  g_task_wakes_on = 1;
  g_waits = g_parks = 0;
  pion_aio_test_gap(wakes_threads);
  pion_aio_test_tick(1000);
  for (int i = 0; i < SOME; i++) {
    a[i] = (call){.c = c, .ms = i & 1 ? 3600000 : 0};
    CHECK(!pthread_create(&t[i], NULL, takes_one, &a[i]));
  }
  until_parks(SOME);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_group_exit();
  __wrap_pion_chan_close(c);
  for (int i = 0; i < SOME; i++) {
    CHECK(!pthread_join(t[i], NULL));
    if (a[i].r == 1) { IS(a[i].v, 10); got_one++; }
    else { IS(a[i].r, 0); got_zero++; }
  }
  pion_aio_test_tick(0);
  pion_aio_test_gap(NULL);
  g_task_wakes_on = 0;
  IS(j.got, 1);
  IS(got_one, 1);
  IS(got_zero, SOME - 1);
}
static void *asks_another(void *p) { /* woken at the first one, and asks the second one next */
  chan **c = p;
  int64_t v = 0;
  IS(__wrap_pion_chan_recv(c[0], &v), 1);
  IS(__wrap_pion_chan_recv_timeout(c[1], 0, &v), -1);
  return NULL;
}
static void *gives_it_back(void *p) {
  int64_t v = 0;
  IS(__wrap_pion_chan_recv(p, &v), 1);
  IS(__wrap_pion_chan_send(p, v), 1);
  IS(__wrap_pion_chan_recv_timeout(p, 0, &v), 1);
  return NULL;
}
static void test_chan_fast_threads_stay_throttled(int64_t io) {
  /* 1. Fresh channel (`slow == 0`) stays throttled. */
  chan *c = CHAN(32);
  check_throttled_burst(io, c);
  pion_rc_dec(c);
  /* 2. 99% 0.1 us + 1% 9 us (`step=0` + `99*-4`) stays 0; 11 us (`+1`) + 0.1 us (`-4`) returns to 0. */
  c = CHAN(32);
  feed_chan_took(c, 9000, 1);
  feed_chan_took(c, 100, 99);
  check_throttled_burst(io, c);
  pion_rc_dec(c);
  c = CHAN(32);
  feed_chan_took(c, 11000, 1);
  feed_chan_took(c, 100, 1);
  check_throttled_burst(io, c);
  pion_rc_dec(c);
  /* 3. 95% 0.1 us + 5% 260 us (`+122` + `19*-4` = `+46 > 0`) stays parallel. */
  c = CHAN(32);
  feed_chan_took(c, 260000, 1);
  feed_chan_took(c, 100, 19);
  check_parallel_burst(io, c);
  pion_rc_dec(c);
  /* 4. 0.1 us and 20 us 1-for-1 alternating (`+5` - `4` = `+1` per pair) stays parallel. */
  c = CHAN(32);
  for (int i = 0; i < 4; i++) {
    feed_chan_took(c, 20000, 1);
    feed_chan_took(c, 100, 1);
  }
  check_parallel_burst(io, c);
  pion_rc_dec(c);
  /* 5. 4 ms spike caps at 255; 63 x 0.1 us leaves 3 (parallel), 64th drains to 0 (throttled). */
  c = CHAN(32);
  feed_chan_took(c, 4000000, 1);
  feed_chan_took(c, 100, 63);
  check_parallel_burst(io, c);
  feed_chan_took(c, 100, 1);
  check_throttled_burst(io, c);
  pion_rc_dec(c);
  /* 6. One more at the roof stays there: behind it the count would begin anew. */
  c = CHAN(32);
  feed_chan_took(c, 4000000, 1);
  feed_chan_took(c, 11000, 1);
  check_parallel_burst(io, c);
  pion_rc_dec(c);
  /* 7. What one took of another channel says nothing of this one. */
  chan *both[2] = {CHAN(1), CHAN(32)};
  pthread_t t;
  watch_waits();
  pion_aio_test_chan_took(4000000);
  CHECK(!pthread_create(&t, NULL, asks_another, both));
  until_parks(1);
  IS(__wrap_pion_chan_send(both[0], 100), 1);
  CHECK(!pthread_join(t, NULL));
  pion_aio_test_gap(NULL);
  pion_aio_test_chan_took(-1);
  check_throttled_burst(io, both[1]);
  for (int i = 0; i < 2; i++) pion_rc_dec(both[i]);
  /* 8. Nor does how long one had what it gave back, as a permit of a pool. */
  c = CHAN(32);
  watch_waits();
  pion_aio_test_chan_took(4000000);
  CHECK(!pthread_create(&t, NULL, gives_it_back, c));
  until_parks(1);
  IS(__wrap_pion_chan_send(c, 100), 1);
  CHECK(!pthread_join(t, NULL));
  pion_aio_test_gap(NULL);
  pion_aio_test_chan_took(-1);
  check_throttled_burst(io, c);
  pion_rc_dec(c);
  /* 9. By the real clock, too, who asks again at once took no half a millisecond, unless the machine held it up just then. */
  c = CHAN(1);
  for (int round = 1;; round++) {
    feed_chan_took(c, -1, 1);
    if (pion_aio_test_chan_slow(c) < 255) break;
    SAY_WHY(round == 100, "who asked again at once took half a millisecond each time\n");
    feed_chan_took(c, 100, 64);
  }
  pion_rc_dec(c);
}
/* One is on its way, and a value more was left for it (`MORE`), when the channel turns out to be slow: what comes then wakes the next one all the same. */
static _Atomic int g_turns_slow;
static void *turns_it_slow(void *p) {
  int64_t v = 0;
  IS(__wrap_pion_chan_recv(p, &v), 1);
  IS(v, 100);
  g_turns_slow = 1;
  UNTIL(g_turns_slow == 2);
  IS(__wrap_pion_chan_recv_timeout(p, 0, &v), 1);
  IS(v, 2);
  return NULL;
}
static void test_chan_slow_behind_more(void) {
  enum { SOME = 3 }; /* the last one that waits gets it in any case */
  chan *c = CHAN(8);
  call a[SOME];
  pthread_t t[SOME], slow;
  int64_t v, sum = 0;
  g_waits = g_parks = g_woke_before_arrive = g_let_arrive = g_task_wakes_on = g_turns_slow = 0;
  pion_aio_test_gap(wakes_threads);
  pion_aio_test_chan_took(4000000);
  CHECK(!pthread_create(&slow, NULL, turns_it_slow, c));
  until_parks(1);
  IS(__wrap_pion_chan_send(c, 100), 1);
  UNTIL(g_turns_slow == 1);
  g_task_wakes_on = 1;
  for (int i = 0; i < SOME; i++) { a[i] = (call){.c = c}; CHECK(!pthread_create(&t[i], NULL, takes_one, &a[i])); until_parks(2 + i); }
  for (int i = 1; i < 3; i++) IS(__wrap_pion_chan_send(c, i), 1); /* the first one wakes one, which comes to `arrive` only later; the second one is left for it */
  UNTIL(g_woke_before_arrive == 1);
  g_turns_slow = 2;
  CHECK(!pthread_join(slow, NULL));
  IS(__wrap_pion_chan_send(c, 3), 1);
  IS(__wrap_pion_chan_recv_timeout(c, 0, &v), -1); /* it went to another one */
  g_let_arrive = 1;
  IS(__wrap_pion_chan_send(c, 4), 1);
  for (int i = 0; i < SOME; i++) { CHECK(!pthread_join(t[i], NULL)); IS(a[i].r, 1); sum += a[i].v; }
  IS(sum, 1 + 3 + 4);
  pion_aio_test_gap(NULL);
  pion_aio_test_chan_took(-1);
  g_task_wakes_on = 0;
  pion_rc_dec(c);
}
static void test_chan(int64_t io) {
  RUN(test_chan_own_object(io));
  RUN(test_chan_buffered(io));
  ALWAYS(test_chan_answers(io));
  RUN(test_chan_between_again(io, 0));
  RUN(test_chan_passed_on(io));
  RUN(test_chan_in_time(io));
  RUN(test_chan_just_then(io));
  RUN(test_chan_all_woken(io));
  RUN(test_chan_task_wakes_threads(io));
  RUN(test_chan_fast_threads_stay_throttled(io));
  RUN(test_chan_slow_behind_more());
  RUN(test_chan_deaf(io));
  RUN(test_chan_asks(io));
  RUN(test_chan_busy(io, 0));
  RUN(test_chan_busy(io, ALIVE));
  for (int i = 0; i < 24; i++) RUN(test_chan_busy_sends(io, i % 6, i / 6 % 2, i / 12));
  for (int i = 0; i < 2; i++) RUN(test_chan_closed_busy(io, i));
  for (int i = 0; i < 2; i++) RUN(test_chan_sent_here(io, i));
  RUN(test_chan_bit_goes_on(io));
  for (int i = 0; i < 2; i++) RUN(test_chan_next_waits(io, i));
  /* Where each lies in the tree goes by its number: in one of any four such rounds one goes that has nobody below it. */
  for (int i = 0; i < 5; i++) RUN(test_chan_comes_again(io, i > 0));
  RUN(test_chan_next_sends(io));
  RUN(test_chan_next_number(io));
  for (int i = 0; i < 12; i++) RUN(test_chan_brought_in(io, i & 3, i >> 2));
  for (int i = 0; i < 2; i++) RUN(test_chan_threads_come(io, i));
  for (int i = 1; i <= 2; i++) RUN(test_chan_little_room(io, i));
  RUN(test_chan_by_chance(io, 2));
  for (int i = 0; i < 4; i++) RUN(test_chan_in_line(io, i & 1, i >> 1));
  RUN(test_chan_in_turn(io));
  RUN(test_chan_many(io));
  RUN(test_chan_many_bare(io));
  RUN(test_chan_io_ends(io));
  RUN(test_chan_canceled(io));
  RUN(test_chan_turns(io));
  RUN(test_chan_stands_by(io));
  RUN(test_chan_rare(io));
  for (int i = 0; i < BATCHES; i++) {
    uint64_t all = i & 2 ? pion_aio_test_parties(0) : 0; /* then no thread has a bit of its own */
    RUN(test_chan_batch(io, i & 1));
    if (all) IS(__builtin_popcountll(pion_aio_test_parties(all) | all), PARTIES);
  }
#if defined(__linux__) && !defined(__SANITIZE_THREAD__)
  for (int i = WITH_BIT; i <= ITSELF; i++) RUN(test_chan_forked(io, i));
#endif
#ifndef __APPLE__
  RUN(test_chan_owned(io));
  RUN(test_chan_breaks(io));
#endif
}
