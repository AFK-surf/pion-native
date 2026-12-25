/* Tasks that are no threads, for the sanitizers above all. A part of `pion_aio_test.c`; what Pion programs see of them is
 * in `e2e/fibers`. Pion's runtime is played by the few lines that follow. */
#include <fenv.h>
#include <semaphore.h>
#include <sys/mman.h>
#include <sys/resource.h>
typedef struct {
  pthread_mutex_t mu;
  pthread_cond_t some, room;
  int64_t kept[4];
  int32_t n, cap, over;
} chan;
#define CHAN(c) {.mu = PTHREAD_MUTEX_INITIALIZER, .some = PTHREAD_COND_INITIALIZER, .room = PTHREAD_COND_INITIALIZER, .cap = c}
static int32_t chan_put(chan *c, int64_t v, int waits) {
  pthread_mutex_lock(&c->mu);
  while (waits && !c->over && c->n == c->cap) pthread_cond_wait(&c->room, &c->mu);
  int32_t r = c->over ? 0 : c->n == c->cap ? -1 : 1;
  if (r > 0) c->kept[c->n++] = v;
  pthread_mutex_unlock(&c->mu);
  pthread_cond_signal(&c->some);
  return r;
}
static int32_t chan_get(chan *c, int64_t *v, int waits) {
  pthread_mutex_lock(&c->mu);
  while (waits && !c->over && !c->n) pthread_cond_wait(&c->some, &c->mu);
  int32_t r = c->n ? 1 : c->over ? 0 : -1;
  if (r > 0) {
    *v = c->kept[0];
    memmove(c->kept, c->kept + 1, sizeof c->kept - sizeof *c->kept);
    c->n--;
  }
  pthread_mutex_unlock(&c->mu);
  pthread_cond_signal(&c->room);
  return r;
}
typedef struct { pthread_mutex_t mu; int64_t v; } lock;
#define MADE(type, name, ...) type __real_pion_##name(__VA_ARGS__); type __wrap_pion_##name(__VA_ARGS__); type __real_pion_##name(__VA_ARGS__)
MADE(int32_t, chan_send, void *c, int64_t v) { return chan_put(c, v, 1); }
MADE(int32_t, chan_try_send, void *c, int64_t v) { return chan_put(c, v, 0); }
MADE(int32_t, chan_recv, void *c, int64_t *v) { return chan_get(c, v, 1); }
MADE(int32_t, chan_recv_timeout, void *c, int64_t ms, int64_t *v) { CHECK(ms == 0); return chan_get(c, v, 0); }
MADE(int32_t, chan_try_drain, void *c, void *a, int64_t n) { (void)n; return chan_get(c, a, 0); }
MADE(void, chan_close, void *v) {
  chan *c = v;
  pthread_mutex_lock(&c->mu);
  c->over = 1;
  pthread_mutex_unlock(&c->mu);
  pthread_cond_broadcast(&c->some);
  pthread_cond_broadcast(&c->room);
}
MADE(int64_t, mutex_lock, void *m) { CHECK(!pthread_mutex_lock(&((lock *)m)->mu)); return ((lock *)m)->v; }
MADE(void, mutex_unlock, void *m) { CHECK(!pthread_mutex_unlock(&((lock *)m)->mu)); }
MADE(void, mutex_set, void *m, int64_t v) { ((lock *)m)->v = v; }
MADE(void, mutex_set_and_unlock, void *m, int64_t v) { ((lock *)m)->v = v; CHECK(!pthread_mutex_unlock(&((lock *)m)->mu)); }
MADE(void, scope_spawn, void *s, void (*f)(void *), void *v) { if (f) CHECK(!pthread_create(s, NULL, (void *(*)(void *))(uintptr_t)f, v)); }
MADE(void, scope_end, void *s) { if (*(pthread_t *)s) CHECK(!pthread_join(*(pthread_t *)s, NULL)); }
void __wrap_pion_sleep_ms(void *w, int32_t ms);

int32_t pion_aio_test_at_once(int32_t slow), pion_aio_test_switches(void);
int32_t pion_aio_test_owned(void);
typedef struct fjob { void (*f)(struct fjob *); int64_t io, a, id; int64_t got; chan *in, *out; lock *m; int32_t limit; } fjob;
static void fjob_run(void *p) { fjob *j = p; j->f(j); pion_aio_task_end(); }
static void fgo(fjob *j) {
  void *cell = j;
  j->id = pion_aio_task_new(j->io);
  CHECK(j->id > 0);
  IS(pion_aio_task_start(j->id, (void *)(uintptr_t)fjob_run, &cell), 0);
}
/* Something of everything, with a good part of the stack in use while it waits. */
static void busy(fjob *j) {
  volatile char deep[20000];
  unsigned x = (unsigned)j->a * 2654435761u + 1;
  for (int i = 0; i < 20000; i += 512) deep[i] = (char)(j->a + i);
  char p[600];
  double kept = (double)j->a / 3;
  for (int i = 0; i < 12; i++) {
    x ^= x << 13, x ^= x >> 17, x ^= x << 5;
    switch (x % 6) {
      case 0: IS(pion_aio_sleep(j->io, x % 3), 0); break;
      case 1: IS(pion_aio_check(j->io), 0); break;
      case 2: __wrap_pion_sleep_ms(NULL, (int32_t)(x % 2)); break;
      case 3: {
        int64_t f = pion_aio_open_file(j->io, g_path, (int)strlen(g_path), 0, 1);
        CHECK(f > 0);
        memset(p, (int)j->a, sizeof p);
        IS(pion_aio_write_at(j->io, f, j->a * 600, p, 600), 0);
        IS(pion_aio_read_at(j->io, f, j->a * 600, p, 600), 600);
        CHECK(p[599] == (char)j->a);
        pion_aio_close(j->io, f);
        break;
      }
      case 4: {
        int64_t v = __wrap_pion_mutex_lock(j->m);
        if (x & 64) IS(pion_aio_sleep(j->io, 1), 0);
        __wrap_pion_mutex_set_and_unlock(j->m, v + 1);
        j->got++;
        break;
      }
      default: { /* a group in a task */
        fjob k = {.f = busy, .io = j->io, .a = j->a + 50, .m = j->m};
        if (j->a >= 50) break;
        IS(pion_aio_group_enter(j->io), 0);
        fgo(&k);
        pion_aio_group_exit();
        j->got += k.got;
      }
    }
  }
  for (int i = 0; i < 20000; i += 512) CHECK(deep[i] == (char)(j->a + i));
  CHECK(kept * 3 > (double)j->a - 0.001);
}
static void *busy_thread(void *p) {
  fjob *of = p, j[40];
  IS(pion_aio_group_enter(of->io), 0);
  for (int i = 0; i < 40; i++) { j[i] = (fjob){.f = busy, .io = of->io, .a = i, .m = of->m}; fgo(&j[i]); }
  pion_aio_group_exit();
  for (int i = 0; i < 40; i++) of->got += j[i].got;
  return NULL;
}
static void passes(fjob *j) {
  int64_t v;
  int32_t r;
  while ((r = j->a & 1 ? __wrap_pion_chan_recv(j->in, &v) : __wrap_pion_chan_recv_timeout(j->in, 3, &v))) {
    if (r < 0) continue;
    j->got++;
    IS(__wrap_pion_chan_send(j->out, v + 1), 1);
  }
}
static void *feeds(void *p) {
  for (int i = 0; i < 400; i++) IS(__wrap_pion_chan_send(p, i), 1);
  return NULL;
}
static void *takes(void *p) {
  int64_t v, *sum = p;
  chan *c = (chan *)(uintptr_t)*sum;
  for (*sum = 0; __wrap_pion_chan_recv(c, &v) > 0;) *sum += v;
  return NULL;
}
void pion_aio_test_gap(void (*f)(int32_t));
static void dawdle(int32_t at) { (void)at; usleep(20); }
/* From threads through tasks to a thread: every wake crosses one way or the other. */
static void test_fiber_channels(int64_t io) {
  for (int round = 0; round < 4; round++) {
    int cap = round & 1 ? 4 : 1;
    pion_aio_test_gap(round > 1 ? dawdle : NULL);
    chan in = CHAN(cap), out = CHAN(cap);
    pthread_t t[4];
    int64_t sum = (int64_t)(uintptr_t)&out;
    fjob j[8];
    for (int i = 0; i < 3; i++) CHECK(!pthread_create(&t[i], NULL, feeds, &in));
    CHECK(!pthread_create(&t[3], NULL, takes, &sum));
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 8; i++) { j[i] = (fjob){.f = passes, .io = io, .a = i, .in = &in, .out = &out}; fgo(&j[i]); }
    for (int all = 0; all < 1200;) {
      IS(pion_aio_sleep(io, 1), 0);
      all = 0;
      for (int i = 0; i < 8; i++) all += (int)j[i].got;
    }
    __wrap_pion_chan_close(&in);
    pion_aio_group_exit();
    __wrap_pion_chan_close(&out);
    for (int i = 0; i < 4; i++) CHECK(!pthread_join(t[i], NULL));
    IS(sum, 3 * (400 * 399 / 2 + 400));
  }
  pion_aio_test_gap(NULL);
}
/* The gaps themselves, on purpose. The first task finds nothing to receive (or no room to send). Before anybody can see it
 * wait there is something after all: it has to look again. While it takes that, a second one begins to wait elsewhere, and the
 * next thing wakes the first, which has no use for it: it has to tell the second. */
static struct { chan c; int64_t io; int sends; pthread_t other; _Atomic int stage; } g_late;
static _Thread_local int t_ahead;
static void late_task(fjob *j) {
  int64_t v = 7;
  IS(j->a ? __wrap_pion_chan_send(j->in, v) : __wrap_pion_chan_recv(j->in, &v), 1);
  j->got = v;
}
static void late_group(void) {
  fjob j = {.f = late_task, .io = g_late.io, .a = g_late.sends, .in = &g_late.c};
  IS(pion_aio_group_enter(j.io), 0);
  fgo(&j);
  pion_aio_group_exit();
  IS(j.got, 7);
}
static void *late_second(void *p) { late_group(); return p; }
static void *late_deed(void *p) {
  int64_t v = 7;
  IS(g_late.sends ? __wrap_pion_chan_recv(&g_late.c, &v) : __wrap_pion_chan_send(&g_late.c, v), 1);
  IS(v, 7);
  return p;
}
static void late(int32_t at) {
  pthread_t t;
  if (!t_ahead) { if (at == 1) atomic_store(&g_late.stage, 3); return; }
  if (atomic_load(&g_late.stage) != at) return; /* each once */
  atomic_store(&g_late.stage, at + 1);
  if (at == 1) {
    CHECK(!pthread_create(&g_late.other, NULL, late_second, NULL));
    while (atomic_load(&g_late.stage) != 3) usleep(100);
  }
  CHECK(!pthread_create(&t, NULL, late_deed, NULL) && !pthread_join(t, NULL));
}
static void test_fiber_late(int64_t io) {
  for (int sends = 0; sends < 2; sends++) {
    g_late.c = (chan)CHAN(1);
    g_late.io = io;
    g_late.sends = sends;
    atomic_store(&g_late.stage, 0);
    if (sends) IS(__wrap_pion_chan_send(&g_late.c, 7), 1);
    t_ahead = 1;
    pion_aio_test_gap(late);
    late_group();
    CHECK(!pthread_join(g_late.other, NULL));
    pion_aio_test_gap(NULL);
    t_ahead = 0;
    IS(g_late.c.n, sends);
  }
}
static void sleeps(fjob *j) { j->got = pion_aio_sleep(j->io, 3600000); }
static void *cancels(void *p) {
  fjob *j = p;
  for (int i = 0; i < 40; i++) pion_aio_task_cancel(j[i].id);
  return NULL;
}
static void test_fiber_cancels(int64_t io) {
  for (int round = 0; round < 20; round++) {
    fjob j[40];
    pthread_t t;
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 40; i++) { j[i] = (fjob){.f = sleeps, .io = io}; fgo(&j[i]); }
    if (round & 1) IS(pion_aio_sleep(io, round & 2 ? 1 : 0), 0);
    CHECK(!pthread_create(&t, NULL, cancels, j)); /* before they wait, while they begin to, afterwards */
    pion_aio_group_exit();
    CHECK(!pthread_join(t, NULL));
    for (int i = 0; i < 40; i++) IS(j[i].got, PION_AIO_E_CANCELED);
  }
}
/* The end of a scope waits for its thread, and that for another task: also when the one that waits was canceled. */
static void *hears(void *p) {
  int64_t v;
  IS(__wrap_pion_chan_recv(p, &v), 1);
  return NULL;
}
static void ends_scope(fjob *j) {
  pthread_t scope;
  __wrap_pion_scope_spawn(&scope, (void (*)(void *))(uintptr_t)hears, j->in);
  __wrap_pion_scope_end(&scope);
  j->got = pion_aio_check(j->io);
}
static void test_fiber_scope(int64_t io) {
  chan c = CHAN(1);
  fjob j = {.f = ends_scope, .io = io, .in = &c};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  IS(pion_aio_sleep(io, 10), 0);
  pion_aio_task_cancel(j.id);
  IS(pion_aio_sleep(io, 10), 0);
  IS(__wrap_pion_chan_send(&c, 1), 1);
  pion_aio_group_exit();
  IS(j.got, PION_AIO_E_CANCELED);
}
/* Two threads give one scope its first thread at the same moment: it is written down once, and gone with its end. */
enum { SCOPES = 4000 };
static pthread_t g_scopes[SCOPES];
static _Atomic int32_t g_come[SCOPES];
static void *shares_scopes(void *p) {
  int64_t io = ((fjob *)p)->io;
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < SCOPES; i++) {
    atomic_fetch_add(&g_come[i], 1);
    while (atomic_load(&g_come[i]) < 2) sched_yield();
    __wrap_pion_scope_spawn(&g_scopes[i], NULL, NULL);
  }
  pion_aio_group_exit();
  return NULL;
}
static void test_fiber_scope_shared(int64_t io) {
  fjob j = {.io = io};
  pthread_t t[2];
  for (int i = 0; i < 2; i++) CHECK(!pthread_create(&t[i], NULL, shares_scopes, &j));
  for (int i = 0; i < 2; i++) CHECK(!pthread_join(t[i], NULL));
  for (int i = 0; i < SCOPES; i++) __wrap_pion_scope_end(&g_scopes[i]);
  IS(pion_aio_test_owned(), 0);
}
static void waits_batch(fjob *j) {
  int64_t b = pion_aio_batch_open(j->io, 4, 64);
  pion_aio_done d;
  CHECK(b > 0 && pion_aio_batch_submit(b, PION_AIO_RECV, j->a, buf_of(b), 0, -1, 0, 0) > 0);
  int32_t n = pion_aio_batch_wait(b, &d, 1, 1); /* on a busy machine it may be there already */
  if (!n) n = pion_aio_batch_wait(b, &d, 1, 20000);
  IS(n, 1);
  j->got = d.res;
  pion_aio_batch_close(b);
}
static void says(fjob *j) {
  IS(pion_aio_sleep(j->io, 1), 0);
  j->got = now_us();
  CHECK(put((int)j->a, "hello", 5) == 5);
}
static void test_fiber_batches(int64_t io) {
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int raw[10];
  fjob j[10];
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 10; i++) { j[i] = (fjob){.f = waits_batch, .io = io, .a = pair(io, l, &raw[i])}; fgo(&j[i]); }
  IS(pion_aio_sleep(io, 10), 0);
  for (int i = 9; i >= 0; i--) CHECK(put(raw[i], "hello", 5) == 5);
  pion_aio_group_exit();
  /* Told at once, not some 20 ms later: the best of many, since a machine may be busy. */
  int64_t b = pion_aio_batch_open(io, 2, 64), best = INT64_MAX;
  pion_aio_done d;
  for (int i = 0; i < 50; i++) {
    fjob k = {.f = says, .io = io, .a = raw[0]};
    CHECK(pion_aio_batch_submit(b, PION_AIO_RECV, j[0].a, buf_of(b), 0, -1, 0, 0) > 0);
    IS(pion_aio_group_enter(io), 0);
    fgo(&k);
    IS(pion_aio_batch_wait(b, &d, 1, 20000), 1);
    int64_t took = now_us() - k.got;
    if (took < best) best = took;
    pion_aio_batch_free(b, d.buf);
    pion_aio_group_exit();
  }
  CHECK(best < 5000);
  pion_aio_batch_close(b);
  for (int i = 0; i < 10; i++) { IS(j[i].got, 5); hang_up(raw[i]); pion_aio_close(io, j[i].a); }
  pion_aio_close(io, l);
}
static void idle_once(fjob *j) { j->got = pion_aio_sleep(j->io, 1); }
/* The system gives no more stacks: that is told, and nothing is lost. */
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__) /* they need the addresses themselves */
static void test_fiber_no_stack(void) {
  struct rlimit was, few;
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 1000), t = 0;
  int n = 0, handles = pion_aio_test_open_handles();
  static fjob j[1000];
  CHECK(io > 0 && !getrlimit(RLIMIT_AS, &was));
  IS(pion_aio_group_enter(io), 0);
  few = was;
  few.rlim_cur = 1u << 30;
  CHECK(!setrlimit(RLIMIT_AS, &few));
  for (; n < 1000; n++) {
    void *cell = &j[n];
    j[n] = (fjob){.f = idle_once, .io = io};
    if ((t = pion_aio_task_new(io)) < 0) break;
    IS(pion_aio_task_start(t, (void *)(uintptr_t)fjob_run, &cell), 0);
  }
  CHECK(!setrlimit(RLIMIT_AS, &was));
  IS(t, -ENOMEM);
  CHECK(n > 10 && n < 1000);
  pion_aio_group_exit();
  IS(pion_aio_test_open_handles(), handles);
  IS(pion_aio_shutdown(io), 0);
}
#endif
/* Whoever cancels a task may come when it, its group and the thread's scheduler are long gone. */
static sem_t g_at_cancel, g_group_gone;
static void too_late(int32_t at) {
  if (at != 2) return;
  sem_post(&g_at_cancel);
  sem_wait(&g_group_gone);
}
static void *cancels_late(void *p) { pion_aio_task_cancel(((fjob *)p)->id); return NULL; }
static void waits_cancel(fjob *j) {
  int64_t v;
  j->got = __wrap_pion_chan_recv(j->in, &v);
}
static void test_fiber_cancel_late(int64_t io) {
  chan c = CHAN(1);
  fjob j = {.f = waits_cancel, .io = io, .in = &c};
  pthread_t t;
  CHECK(!sem_init(&g_at_cancel, 0, 0) && !sem_init(&g_group_gone, 0, 0));
  pion_aio_test_gap(too_late);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  CHECK(!pthread_create(&t, NULL, cancels_late, &j));
  sem_wait(&g_at_cancel);
  IS(__wrap_pion_chan_send(&c, 1), 1);
  pion_aio_group_exit();
  pion_aio_test_gap(NULL);
  sem_post(&g_group_gone);
  CHECK(!pthread_join(t, NULL));
  IS(j.got, 1);
}
/* A thread got a `Mutex` before there was any group, and gives it back only once a task told it to. */
static void *held_before(void *p) {
  fjob *j = p;
  int64_t v;
  __wrap_pion_mutex_lock(j->m);
  sem_post(&g_at_cancel);
  IS(__wrap_pion_chan_recv(j->in, &v), 1);
  __wrap_pion_mutex_unlock(j->m);
  return NULL;
}
static void wants(fjob *j) { __wrap_pion_mutex_lock(j->m); __wrap_pion_mutex_unlock(j->m); }
static void tells(fjob *j) { IS(__wrap_pion_chan_send(j->in, 1), 1); }
static void test_fiber_held_before(int64_t io) {
  chan c = CHAN(1);
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
  fjob j[3] = {{.in = &c, .m = &m}, {.f = wants, .io = io, .m = &m}, {.f = tells, .io = io, .in = &c}};
  pthread_t t;
  CHECK(!pthread_create(&t, NULL, held_before, j));
  sem_wait(&g_at_cancel);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j[1]);
  fgo(&j[2]);
  pion_aio_group_exit();
  CHECK(!pthread_join(t, NULL));
}
/* The thread that opens a group has the same `Mutex` before, in and after it. */
static void test_fiber_held_across(int64_t io) {
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER, .v = 1};
  fjob j = {.f = wants, .io = io, .m = &m};
  IS(__wrap_pion_mutex_lock(&m), 1);
  IS(pion_aio_group_enter(io), 0);
  __wrap_pion_mutex_set(&m, 2);
  pion_aio_group_exit();
  __wrap_pion_mutex_unlock(&m);
  IS(pion_aio_test_owned(), 0);
  IS(pion_aio_group_enter(io), 0); /* taken in a group, given back behind it */
  IS(__wrap_pion_mutex_lock(&m), 2);
  pion_aio_group_exit();
  __wrap_pion_mutex_unlock(&m);
  IS(pion_aio_test_owned(), 0);
  IS(__wrap_pion_mutex_lock(&m), 2); /* and the other way round */
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  IS(pion_aio_sleep(io, 1), 0); /* it wants it meanwhile */
  __wrap_pion_mutex_unlock(&m);
  pion_aio_group_exit();
  IS(pion_aio_test_owned(), 0);
}
/* Without a limit: until it is canceled, whatever lay on the stack before. */
static __attribute__((noinline)) void leave_behind(int what) {
  volatile char some[4096];
  for (size_t i = 0; i < sizeof some; i++) some[i] = (char)what;
}
static void sleeps_long(fjob *j) {
  leave_behind((int)j->a);
  j->got = pion_aio_sleep(j->io, INT64_MAX);
}
static void test_fiber_sleep(int64_t io) {
  fjob j[2] = {{.f = sleeps_long, .io = io, .a = 0xff, .got = 1}, {.f = sleeps_long, .io = io, .got = 1}};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j[0]);
  fgo(&j[1]);
  IS(pion_aio_sleep(io, 1), 0);
  int32_t before = pion_aio_test_switches();
  IS(pion_aio_sleep(io, 20), 0);
  CHECK(pion_aio_test_switches() - before < 10); /* nor does it go round and round */
  for (int i = 0; i < 2; i++) { IS(j[i].got, 1); pion_aio_task_cancel(j[i].id); }
  pion_aio_group_exit();
  for (int i = 0; i < 2; i++) IS(j[i].got, PION_AIO_E_CANCELED);
}
/* How numbers are rounded is a task's own, and a new one has it from the one that starts it. */
static void rounds(fjob *j) {
  static const int how[] = {FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO};
  j->got = fegetround() == FE_UPWARD;
  for (int i = 0; i < 8; i++) {
    int mine = how[(j->a + i) & 3];
    fesetround(mine);
    IS(pion_aio_check(j->io), 0);
    IS(pion_aio_sleep(j->io, i & 1), 0);
    j->got &= fegetround() == mine;
  }
}
static void test_fiber_rounding(int64_t io) {
  fjob j[4];
  int was = fegetround();
  IS(pion_aio_group_enter(io), 0);
  fesetround(FE_UPWARD);
  for (int i = 0; i < 4; i++) { j[i] = (fjob){.f = rounds, .io = io, .a = i}; fgo(&j[i]); }
  fesetround(was);
  pion_aio_group_exit();
  IS(fegetround(), was);
  for (int i = 0; i < 4; i++) IS(j[i].got, 1);
}
/* More operations at once than the ring takes, each with its limit: none may lose that. */
static void limited(fjob *j) {
  int64_t v;
  char p[4];
  if (j->a) j->got = pion_aio_recv(j->io, j->a, p, 4, j->limit ? j->limit : 20);
  else { IS(__wrap_pion_chan_recv_timeout(j->in, 20, &v), -1); j->got = PION_AIO_E_TIMED_OUT; }
}
static void test_fiber_full_ring(int64_t io) {
  enum { N = 400 };
  static fjob j[N];
  chan c = CHAN(1);
  int raw;
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), quiet = pair(io, l, &raw);
  for (int round = 0; round < 2; round++) { /* once with a single one ahead, so that a pair falls on the end */
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < N; i++) { j[i] = (fjob){.f = i || !round ? limited : idle_once, .io = io, .a = i % 3 ? quiet : 0, .in = &c}; fgo(&j[i]); }
    pion_aio_group_exit();
    for (int i = round; i < N; i++) IS(j[i].got, PION_AIO_E_TIMED_OUT);
  }
  hang_up(raw);
  pion_aio_close(io, quiet);
  pion_aio_close(io, l);
}
/* Who fills the ring without ever waiting, then has a limit: the kernel takes that only together with its operation. */
static void test_fiber_pair_at_end(int64_t io) {
  enum { N = 300 };
  static fjob j[N];
  int raw;
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), quiet = pair(io, l, &raw);
  for (int before = 253; before <= 256; before++) { /* the bell is there too, or not */
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < before; i++) { j[i] = (fjob){.f = limited, .io = io, .a = quiet}; j[i].limit = 20000; fgo(&j[i]); }
    IS(pion_aio_sleep(io, 5), 0);
    for (int i = 0; i < before; i++) pion_aio_task_cancel(j[i].id);
    IS(pion_aio_accept(io, l, 20), PION_AIO_E_TIMED_OUT);
    pion_aio_group_exit();
    for (int i = 0; i < before; i++) IS(j[i].got, PION_AIO_E_CANCELED);
  }
  hang_up(raw);
  pion_aio_close(io, quiet);
  pion_aio_close(io, l);
}
/* Many that always have something, and one quiet one that gets something behind all of them: how often the others go first. */
static _Atomic int g_eaten, g_before;
static int g_peer;
static void eats(fjob *j) {
  char x;
  for (int i = 0; i < 600; i++) {
    IS(pion_aio_recv(j->io, j->a, &x, 1, 20000), 1);
    if (atomic_fetch_add(&g_eaten, 1) == 100) CHECK(put(g_peer, "x", 1) == 1);
  }
}
static void quiet_one(fjob *j) {
  char x;
  IS(pion_aio_recv(j->io, j->a, &x, 1, 20000), 1);
  atomic_store(&g_before, atomic_load(&g_eaten) - 101);
}
/* Small pieces of a file go without the ring, unless one took long; they let the others go on all the same. */
static _Atomic int g_ticks;
static void ticks(fjob *j) {
  for (int i = 0; i < 100; i++) { IS(pion_aio_sleep(j->io, 0), 0); atomic_fetch_add(&g_ticks, 1); }
}
static void test_fiber_files(int64_t io) {
  static char big[1 << 20];
  char p[8], path[] = "/var/tmp/aio-fiber-XXXXXX";
  int fd = mkstemp(path);
  CHECK(fd >= 0);
  close(fd);
  int64_t f = pion_aio_open_file(io, path, (int32_t)strlen(path), 0, 1);
  CHECK(f > 0);
  IS(pion_aio_group_enter(io), 0);
  fjob j = {.f = ticks, .io = io};
  atomic_store(&g_ticks, 0);
  fgo(&j);
  pion_aio_test_at_once(0);
  int most = 0;
  for (int round = 0; round < 50 && most < 200; round++) { /* a write may take long, if only since something else runs */
    for (int i = 0; i < 100; i++) IS(pion_aio_write_at(io, f, i * 8, "12345678", 8), 0);
    for (int i = 0; i < 100; i++) { IS(pion_aio_read_at(io, f, i * 8, p, 8), 8); CHECK(!memcmp(p, "12345678", 8)); }
    int n = pion_aio_test_at_once(0);
    if (n > most) most = n;
  }
  IS(most, 200);
  CHECK(atomic_load(&g_ticks) > 0);
  IS(pion_aio_read_at(io, f, 796, p, 8), 4); /* the end of the file */
  IS(pion_aio_read_at(io, f, 900, p, 8), 0);
  IS(pion_aio_test_at_once(0), 3); /* what was short is asked once more */
  IS(pion_aio_write_at(io, f, 0, big, sizeof big), 0); /* no small one */
  IS(pion_aio_test_at_once(30), 0);
  for (int i = 0; i < 20; i++) IS(pion_aio_write_at(io, f, 0, "12345678", 8), 0);
  IS(pion_aio_test_at_once(-1), 2); /* the second one was watched: then 3 s for the ring */
  for (int round = most = 0; round < 50 && most < 20; round++) { /* here, too, one may really sleep */
    for (int i = 0; i < 20; i++) IS(pion_aio_write_at(io, f, 0, "12345678", 8), 0);
    int n = pion_aio_test_at_once(-1);
    if (n > most) most = n;
  }
  IS(most, 20);
  pion_aio_test_at_once(0);
  pion_aio_group_exit();
  pion_aio_close(io, f);
  unlink(path);
}
static void test_fiber_fair(int64_t io, int hot) {
  static char much[600];
  static fjob j[301];
  static int raw[301];
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  for (int i = 0; i <= hot; i++) {
    j[i] = (fjob){.f = i < hot ? eats : quiet_one, .io = io, .a = pair(io, l, &raw[i])};
    if (i < hot) CHECK(put(raw[i], much, sizeof much) == sizeof much);
  }
  g_peer = raw[hot];
  atomic_store(&g_eaten, 0);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j[hot]);
  for (int i = 0; i < hot; i++) fgo(&j[i]);
  pion_aio_group_exit();
  if (getenv("SHOW")) fprintf(stderr, "%d hot: %d before\n", hot, atomic_load(&g_before));
  for (int i = 0; i <= hot; i++) { pion_aio_close(io, j[i].a); hang_up(raw[i]); }
  pion_aio_close(io, l);
  CHECK(atomic_load(&g_before) <= 6 * hot);
}
/* What a tool keeps for a stack goes with it: AddressSanitizer has some 2 MB for each (`detect_stack_use_after_return`). */
#ifdef __SANITIZE_ADDRESS__
const char *__asan_default_options(void);
const char *__asan_default_options(void) { return "detect_stack_use_after_return=1"; }
#endif
static int64_t memory_pages(void) {
  long all = 0, here = 0;
  FILE *f = fopen("/proc/self/statm", "r");
  CHECK(f && fscanf(f, "%ld %ld", &all, &here) == 2);
  fclose(f);
  return all;
}
static void uses_stack(fjob *j) {
  volatile char some[256] = {0};
  some[j->a & 255] = 1;
  IS(pion_aio_sleep(j->io, 1), 0);
  j->got = some[j->a & 255];
}
static void test_fiber_memory(int64_t io) {
  fjob j[16];
  int64_t before = 0;
  for (int round = 0; round < 12; round++) {
    if (round == 2) before = memory_pages();
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 16; i++) { j[i] = (fjob){.f = uses_stack, .io = io, .a = i}; fgo(&j[i]); }
    pion_aio_group_exit();
    for (int i = 0; i < 16; i++) IS(j[i].got, 1);
  }
  CHECK((memory_pages() - before) * sysconf(_SC_PAGESIZE) < 60 << 20);
}
static void test_fibers(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 1000);
  int handles = pion_aio_test_open_handles(), fds = count_fds();
  CHECK(io > 0);
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
  pthread_t t[3];
  fjob of[3];
  for (int i = 0; i < 3; i++) { of[i] = (fjob){.io = io, .m = &m}; CHECK(!pthread_create(&t[i], NULL, busy_thread, &of[i])); }
  for (int i = 0; i < 3; i++) CHECK(!pthread_join(t[i], NULL));
  IS(m.v, of[0].got + of[1].got + of[2].got);
  test_fiber_memory(io);
  test_fiber_cancel_late(io);
  test_fiber_held_before(io);
  test_fiber_held_across(io);
  test_fiber_sleep(io);
  test_fiber_rounding(io);
  test_fiber_full_ring(io);
  test_fiber_pair_at_end(io);
  test_fiber_files(io);
  test_fiber_fair(io, 100);
  test_fiber_fair(io, 300);
  test_fiber_late(io);
  test_fiber_channels(io);
  test_fiber_cancels(io);
  test_fiber_scope(io);
  test_fiber_scope_shared(io);
  test_fiber_batches(io);
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
  test_fiber_no_stack();
#endif
  IS(g_held, 0);
  IS(pion_aio_test_owned(), 0);
  IS(pion_aio_test_open_handles(), handles);
  IS(count_fds(), fds);
  IS(pion_aio_shutdown(io), 0);
}
/* Where io_uring is as old as Linux 5.15 has it. */
static void test_fibers_old(void) {
  pion_aio_test_old_ring(1);
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 1000);
  CHECK(io > 0);
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
  fjob of = {.io = io, .m = &m};
  busy_thread(&of);
  test_fiber_full_ring(io);
  test_fiber_pair_at_end(io);
  test_fiber_late(io);
  test_fiber_batches(io);
  IS(pion_aio_shutdown(io), 0);
  pion_aio_test_old_ring(0);
}
