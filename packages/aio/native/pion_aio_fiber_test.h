/* Tasks that are no threads, for the sanitizers above all. A part of `pion_aio_test.c`; what Pion programs see of them is
 * in `e2e/fibers`. Pion's runtime is played by the few lines that follow. */
#include <fenv.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif
#ifdef _WIN32
#include <direct.h>
#include <psapi.h>
#include <tlhelp32.h>
#define poll WSAPoll
#else
#include <poll.h>
#include <sys/mman.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/resource.h>
#endif
#include "pion_aio_sanitize.h"
#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
#ifdef __linux__
#include <sanitizer/lsan_interface.h>
#endif
#elif defined(__SANITIZE_THREAD__)
#include <sanitizer/tsan_interface.h>
#endif
/* The channels are the library's own, called as a program does. A number, or a counted object where it says so. */
#define CALLED(type, name, ...) type __wrap_pion_##name(__VA_ARGS__)
CALLED(void *, chan_new, int64_t most, int32_t objects);
CALLED(int32_t, chan_send, void *c, int64_t v);
CALLED(int32_t, chan_try_send, void *c, int64_t v);
CALLED(int32_t, chan_recv, void *c, int64_t *v);
CALLED(int32_t, chan_recv_timeout, void *c, int64_t ms, int64_t *v);
CALLED(int32_t, chan_try_drain, void *c, void *into, int64_t max);
CALLED(void, chan_close, void *c);
typedef void chan;
#define CHAN(most) __wrap_pion_chan_new(most, 0)
static int32_t chan_holds(chan *c) { /* and nothing after that */
  int64_t v;
  int32_t n = 0;
  while (__wrap_pion_chan_recv_timeout(c, 0, &v) > 0) n++;
  return n;
}
static _Thread_local uint64_t t_tid;
typedef struct { pthread_mutex_t mu; int64_t v; _Atomic uint64_t owner; int32_t obj; } lock; /* `obj`: `v` is counted */
static uint64_t lock_tid(void) { return t_tid ? t_tid : (uintptr_t)&t_tid; }
static _Atomic int g_one_thread; /* the runtime knows of one thread only: then all have the number 1 */
uint64_t pion_cur_tid(void);
uint64_t pion_cur_tid(void) { return atomic_load(&g_one_thread) ? 1 : lock_tid(); }
int32_t pion_mutex_try_lock(void *m, int64_t *v);
int32_t pion_mutex_try_lock(void *m, int64_t *v) {
  lock *l = m;
  uint64_t me = lock_tid(), owner = atomic_load_explicit(&l->owner, memory_order_relaxed);
  if (owner) return owner == me ? -1 : 0;
#ifdef _WIN32
  if (!TryAcquireSRWLockExclusive(&l->mu)) return 0;
#else
  if (pthread_mutex_trylock(&l->mu)) return 0;
#endif
  atomic_store_explicit(&l->owner, me, memory_order_relaxed);
  if (v) *v = l->v;
  return 1;
}
static _Atomic int g_says_release = 1; /* 0: an older runtime, which does not say when it is in the middle of a release */
static _Atomic int g_held_up; /* so many times a thread began to wait there */
#define MADE(type, name, ...) type __real_pion_##name(__VA_ARGS__); type __wrap_pion_##name(__VA_ARGS__); type __real_pion_##name(__VA_ARGS__)
MADE(int64_t, mutex_lock, void *m) {
  lock *l = m;
  CHECK(l->owner != lock_tid());
  if (t_releases) atomic_fetch_add(&g_held_up, 1);
  CHECK(!pthread_mutex_lock(&l->mu));
  l->owner = lock_tid();
  return l->v;
}
MADE(void, mutex_unlock, void *m) {
  lock *l = m;
  CHECK(l->owner == lock_tid());
  l->owner = 0;
  CHECK(!pthread_mutex_unlock(&l->mu));
}
/* What was in it is let go of behind the unlock, in the same call. */
MADE(void, mutex_set, void *m, int64_t v) {
  lock *l = m;
  int own = l->owner == lock_tid();
  if (!own && t_releases) atomic_fetch_add(&g_held_up, 1);
  if (!own) CHECK(!pthread_mutex_lock(&l->mu));
  int64_t was = l->obj ? l->v : 0;
  l->v = v;
  if (!own) CHECK(!pthread_mutex_unlock(&l->mu));
  if (was) pion_rc_dec((void *)(uintptr_t)was);
}
MADE(void, mutex_set_and_unlock, void *m, int64_t v) {
  lock *l = m;
  int64_t was = l->obj ? l->v : 0;
  l->v = v;
  __real_pion_mutex_unlock(m);
  if (was) pion_rc_dec((void *)(uintptr_t)was);
}

MADE(void, scope_spawn, void *s, void (*f)(void *), void *v) { if (f) CHECK(!pthread_create(s, NULL, (void *(*)(void *))(uintptr_t)f, v)); }
MADE(void, scope_end, void *s) {
  if (t_releases) atomic_fetch_add(&g_held_up, 1);
  if (*(pthread_t *)s) CHECK(!pthread_join(*(pthread_t *)s, NULL));
}
MADE(void *, chan_new, int64_t most, int32_t objects) { (void)most, (void)objects; CHECK(!"nobody asks for the runtime's `Channel`"); return NULL; }
void __wrap_pion_sleep_ms(void *w, int32_t ms);
/* Whose the counts of a thread are. Nobody's are two threads' at once. */
uint64_t pion_rc_new_tid(void);
void pion_rc_set_tid(uint64_t tid);
static _Atomic uint32_t g_tid;
static _Atomic char g_tid_on[1 << 20];
int32_t pion_rc_in_drop(void);
int32_t pion_aio_test_over(void);
int32_t pion_rc_in_drop(void) { return atomic_load(&g_says_release) ? t_releases > 0 : pion_aio_test_over(); }
uint64_t pion_rc_new_tid(void) { uint32_t r = atomic_fetch_add(&g_tid, 1) + 100; CHECK(r < 1 << 20); return r; }
void pion_rc_set_tid(uint64_t tid) {
  CHECK(!t_releases);
  if (t_tid) CHECK(atomic_exchange(&g_tid_on[t_tid], 0));
  if ((t_tid = tid)) CHECK(!atomic_exchange(&g_tid_on[tid], 1));
}
/* What `pionc run --profile` is told at every switch of these tests: where the stack is that comes next, and then that the
 * thread is there. Of its own it is told NULL, and that lies elsewhere than the one it leaves. In the middle of a release there is none. */
void pion_prof_stack_switch(const void *low, const void *high, const void **was_low, const void **was_high);
void pion_prof_stack_switched(void);
static _Thread_local struct { uintptr_t low, high; int own, there; } t_stack = {0, 0, 1, 1};
static void (*_Atomic g_in_switch)(void); /* right before the jump: whoever leaves is still on its stack */
void pion_prof_stack_switch(const void *low, const void *high, const void **was_low, const void **was_high) {
  CHECK(!t_releases);
  CHECK(t_stack.there && !was_low && !was_high && !low == !high && (low || !t_stack.own));
  if (low) t_stack.low = (uintptr_t)low, t_stack.high = (uintptr_t)high;
  t_stack.own = !low;
  t_stack.there = 0;
  void (*f)(void) = atomic_load(&g_in_switch);
  if (f) f();
}
void pion_prof_stack_switched(void) {
  uintptr_t at = (uintptr_t)__builtin_frame_address(0);
  CHECK(!t_stack.there && (at > t_stack.low && at < t_stack.high) == !t_stack.own);
  t_stack.there = 1;
}

/* The values of a thread. One that needs itself ends the program, and so does one that a task asks for: it has its own. */
typedef struct { const uint32_t *of; uint64_t v; int32_t obj, there; } value;
static _Thread_local struct { value at[16]; int32_t n, asked; } t_values;
MADE(uint64_t, tl_get, uint32_t *of, uint64_t (*init)(void), int32_t obj) {
  value *p = t_values.at;
  t_values.asked++;
  while (p < &t_values.at[t_values.n] && p->of != of) p++;
  int32_t had = p < &t_values.at[t_values.n];
  if (t_tid || (had && !p->there)) pion_panic("#thread_local reentry", __FILE__, __LINE__);
  if (had) return p->v;
  CHECK(t_values.n++ < 16);
  *p = (value){.of = of, .obj = obj};
  uint64_t v = init();
  p->v = v;
  p->there = 1;
  return v;
}
static void values_go(void) { /* as this thread's end lets go of them */
  for (int32_t i = 0; i < t_values.n; i++) if (t_values.at[i].obj) pion_rc_dec((void *)(uintptr_t)t_values.at[i].v);
  t_values.n = 0;
}

int32_t pion_aio_test_at_once(int32_t slow, int32_t waited), pion_aio_test_switches(void), pion_aio_test_asks(int32_t *shown), pion_aio_test_waits_first(void), pion_aio_test_counted(void);
#ifdef __linux__
int32_t pion_aio_test_cores_ring_ask(void);
#endif
void pion_aio_test_small_ring(int32_t room);
int32_t pion_aio_test_owned(void), pion_aio_test_looks_after(int fd);
void pion_aio_test_turns(int32_t crew, int32_t far, int64_t round), pion_aio_test_tick(int64_t ns);
int64_t pion_aio_test_now(int64_t more);
int64_t pion_aio_test_crew(int32_t n, int32_t before, int32_t early, int64_t us);
int32_t pion_aio_test_many(int32_t n);
int64_t pion_aio_test_stay(void), pion_aio_test_overdue(void);
#ifdef __APPLE__
#define UNSHOWN 1 /* whether the kernel has something to tell, as with an epoll set: see `ask_rests` */
#else
#define UNSHOWN g_ringless
#endif
typedef struct fjob { void (*f)(struct fjob *); int64_t io, a; _Atomic int64_t id, got; chan *in, *out; lock *m; int32_t limit, waits, nth; } fjob;
static void fjob_run(void *p) { fjob *j = p; j->f(j); pion_aio_task_end(); }
static void fbegin(int64_t io, fjob *j, void (*run)(void *)) {
  j->id = pion_aio_task_start(io, (void *)(uintptr_t)run, j, NULL, j->waits);
}
static void fgo(fjob *j) {
  fbegin(j->io, j, fjob_run);
  CHECK(j->id > 0);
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
      case 0: IS(pion_aio_sleep(j->io, (int64_t)(x % 4) - 1), 0); break;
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
static void test_fiber_busy(int64_t io) {
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
  pthread_t t[3];
  fjob of[3];
  for (int i = 0; i < 3; i++) { of[i] = (fjob){.io = io, .m = &m}; CHECK(!pthread_create(&t[i], NULL, busy_thread, &of[i])); }
  for (int i = 0; i < 3; i++) CHECK(!pthread_join(t[i], NULL));
  IS(m.v, of[0].got + of[1].got + of[2].got);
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
  chan *c = (void *)(uintptr_t)*sum;
  for (*sum = 0; __wrap_pion_chan_recv(c, &v) > 0;) *sum += v;
  return NULL;
}
void pion_aio_test_gap(void (*f)(int32_t)), pion_aio_test_move_all(int32_t yes);
int64_t pion_aio_test_moved(void);
static void dawdle(int32_t at) { /* now and then, or most of the time would go into it */
  static _Atomic unsigned n;
  if (at < 6 && atomic_fetch_add(&n, 1) % 7 == 0) usleep(20);
}
/* From threads through tasks to a thread: every wake crosses one way or the other. */
static void test_fiber_channels(int64_t io) {
  for (int round = 0; round < 4; round++) {
    int cap = round & 1 ? 4 : 1;
    pion_aio_test_gap(round > 1 ? dawdle : NULL);
    chan *in = CHAN(cap), *out = CHAN(cap);
    pthread_t t[4];
    int64_t sum = (int64_t)(uintptr_t)out;
    fjob j[8];
    for (int i = 0; i < 3; i++) CHECK(!pthread_create(&t[i], NULL, feeds, in));
    CHECK(!pthread_create(&t[3], NULL, takes, &sum));
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 8; i++) { j[i] = (fjob){.f = passes, .io = io, .a = i, .in = in, .out = out}; fgo(&j[i]); }
    for (int all = 0; all < 1200;) {
      IS(pion_aio_sleep(io, 1), 0);
      all = 0;
      for (int i = 0; i < 8; i++) all += (int)j[i].got;
    }
    __wrap_pion_chan_close(in);
    pion_aio_group_exit();
    __wrap_pion_chan_close(out);
    for (int i = 0; i < 4; i++) CHECK(!pthread_join(t[i], NULL));
    IS(sum, 3 * (400 * 399 / 2 + 400));
    pion_rc_dec(in);
    pion_rc_dec(out);
  }
  pion_aio_test_gap(NULL);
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
#ifdef __APPLE__ /* io_uring makes room without a look at what others tell */
/* A cancel that another thread tells of while an operation makes room for itself in the ring: nothing of the task is under
 * way yet, so whoever hears of it there finds nothing to end. */
static int64_t g_full_id;
static void *cancels_that(void *p) { pion_aio_task_cancel(g_full_id); return p; }
static void cancels_in_full(void) {
  pthread_t t;
  CHECK(!pthread_create(&t, NULL, cancels_that, NULL) && !pthread_join(t, NULL));
}
static void sleeps_there(fjob *j) {
  while (!atomic_load(&j->got)) __wrap_pion_sleep_ms(NULL, 1); /* until its name is known */
  pion_aio_test_on_full(cancels_in_full);
  j->got = pion_aio_accept(j->io, j->a, 3600000);
}
static void test_fiber_cancel_in_full(int64_t io) {
  fjob j = {.f = sleeps_there, .io = io, .a = pion_aio_listen(io, "127.0.0.1", 9, 0)};
  CHECK(j.a > 0);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  g_full_id = j.id;
  j.got = 1;
  pion_aio_group_exit();
  IS(j.got, PION_AIO_E_CANCELED);
  pion_aio_close(io, j.a);
}
/* What a task waits for goes to the kernel only with the next question. One that has left by then no longer keeps its descriptor
 * open: the number may be another one's, and macOS never comes back from closing that if it is asked for just then. */
static void hears_there(fjob *j) { char p[4]; j->got = pion_aio_recv(j->io, j->a, p, 4, 20000); }
static void test_fiber_left_before(int64_t io) {
  enum { LEFT, SHUT, TWO, ONE, N };
  static const int at[] = {LEFT, SHUT, TWO, TWO, ONE};
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), c[N];
  int raw[N], fd[N];
  int32_t shown;
  fjob j[5];
  for (int i = 0; i < N; i++) { c[i] = pair(io, l, &raw[i]); fd[i] = pion_aio_test_fd(c[i]); }
  IS(pion_aio_group_enter(io), 0);
  IS(pion_aio_sleep(io, 1), 0);
  int32_t asks = pion_aio_test_asks(&shown);
  for (int i = 0; i < 5; i++) { j[i] = (fjob){.f = hears_there, .io = io, .a = c[at[i]]}; fgo(&j[i]); }
  IS(pion_aio_sleep(io, 0), 0); /* now all of them wait */
  pion_aio_task_cancel(j[0].id);
  pion_aio_task_cancel(j[2].id);
  IS(pion_aio_sleep(io, 0), 0);
  IS(j[0].got, PION_AIO_E_CANCELED);
  IS(j[2].got, PION_AIO_E_CANCELED);
  pion_aio_close(io, c[LEFT]);
  CHECK(fcntl(fd[LEFT], F_GETFD) < 0);
  CHECK(dup2(pion_aio_test_fd(l), fd[LEFT]) == fd[LEFT]); /* nobody comes to that door */
  pion_aio_close(io, c[SHUT]);
  CHECK(fcntl(fd[SHUT], F_GETFD) >= 0); /* somebody still waits */
  IS(pion_aio_test_asks(&shown), asks);
  IS(pion_aio_sleep(io, 1), 0);
  IS(pion_aio_test_looks_after(fd[LEFT]), 0);
  close(fd[LEFT]);
  while (!j[1].got) IS(pion_aio_sleep(io, 1), 0);
  IS(j[1].got, PION_AIO_E_CLOSED);
  CHECK(fcntl(fd[SHUT], F_GETFD) < 0);
  IS(j[3].got, 0); /* the other one of two still waits, and so does one whose place in the list is another now */
  IS(j[4].got, 0);
  CHECK(put(raw[TWO], "x", 1) == 1);
  CHECK(put(raw[ONE], "xy", 2) == 2);
  pion_aio_group_exit();
  IS(j[3].got, 1);
  IS(j[4].got, 2);
  for (int i = 0; i < N; i++) { if (i >= TWO) pion_aio_close(io, c[i]); hang_up(raw[i]); }
  pion_aio_close(io, l);
}
#endif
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
  chan *c = CHAN(1);
  fjob j = {.f = ends_scope, .io = io, .in = c};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  IS(pion_aio_sleep(io, 10), 0);
  pion_aio_task_cancel(j.id);
  IS(pion_aio_sleep(io, 10), 0);
  IS(__wrap_pion_chan_send(c, 1), 1);
  pion_aio_group_exit();
  IS(j.got, PION_AIO_E_CANCELED);
  pion_rc_dec(c);
}
/* Two threads give one scope its first thread at the same moment: it is written down once, and gone with its end. */
enum { SCOPES = 500 };
static pthread_t g_scopes[SCOPES];
static _Atomic int32_t g_come[SCOPES];
static void *shares_scopes(void *p) {
  int64_t io = ((fjob *)p)->io;
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < SCOPES; i++) {
    atomic_fetch_add(&g_come[i], 1);
    UNTIL(atomic_load(&g_come[i]) == 2);
    __wrap_pion_scope_spawn(&g_scopes[i], NULL, NULL);
  }
  pion_aio_group_exit();
  return NULL;
}
static void test_fiber_scope_shared(int64_t io) {
  fjob j = {.io = io};
  pthread_t t[2];
  for (int i = 0; i < SCOPES; i++) g_come[i] = 0;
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
  CHECK(put((int)j->a, "hello", 5) == 5);
}
/* `got` is when that had come, however late loopback is: something for a task was sent behind it, and is there. */
static void says_and_sees(fjob *j) {
  const int64_t *to = (const int64_t *)(uintptr_t)j->a; /* two raw ends, and the connection of the second one */
  fjob k = {.io = j->io, .a = to[0]};
  char p[4];
  says(&k);
  CHECK(put((int)to[1], "x", 1) == 1);
  IS(pion_aio_recv(j->io, to[2], p, 4, 20000), 1);
  j->got = now_us();
}
int32_t pion_aio_test_set_has(int64_t h); /* on Linux */
static void test_fiber_batches(int64_t io) {
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int raw[10];
  fjob j[10];
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 10; i++) { j[i] = (fjob){.f = waits_batch, .io = io, .a = pair(io, l, &raw[i])}; fgo(&j[i]); }
  IS(pion_aio_sleep(io, 10), 0);
  for (int i = 9; i >= 0; i--) CHECK(put(raw[i], "hello", 5) == 5);
  pion_aio_group_exit();
  /* Told at once, not some 20 ms later: half of 50 are, once the machine lets them. One alone may be in time by chance. */
  int64_t b = pion_aio_batch_open(io, 2, 64), to[3] = {raw[0], raw[1], j[1].a};
  int soon = 0;
  pion_aio_done d;
  for (int i = 0; i % 50 || soon < 25; i++) {
    SAY_WHY(i == 1000, "only %d of the last 50 were told at once\n", soon);
    if (i % 50 == 0) soon = 0;
    fjob k = {.f = says_and_sees, .io = io, .a = (int64_t)(uintptr_t)to};
    CHECK(pion_aio_batch_submit(b, PION_AIO_RECV, j[0].a, buf_of(b), 0, -1, 0, 0) > 0);
    IS(pion_aio_group_enter(io), 0);
    fgo(&k);
    IS(pion_aio_batch_wait(b, &d, 1, 20000), 1);
    int64_t told = now_us();
    pion_aio_batch_free(b, d.buf);
    pion_aio_group_exit();
    soon += told - k.got < 5000;
  }
#ifdef __linux__
  /* What comes for one that nobody waits for wakes an epoll set only so often, and the next wait is told again. */
  IS(pion_aio_group_enter(io), 0);
  for (int round = 0; round < 3; round++) {
    CHECK(pion_aio_batch_submit(b, PION_AIO_RECV, j[0].a, buf_of(b), 0, -1, 0, 0) > 0);
    for (int i = 0; !i || (g_ringless && !pion_aio_test_set_has(b)); i++) { /* on a busy machine the time may be over before it waits */
      SAY_WHY(i == 1000, "its set does not have the batch\n");
      IS(pion_aio_batch_wait(b, &d, 1, 1), 0);
    }
    int64_t was = pion_aio_test_in_vain(b); /* for the batch alone: a set may just then be told of something else in vain */
    for (int i = 0; i < 10; i++) { CHECK(put(raw[0], "x", 1) == 1); IS(pion_aio_sleep(io, 1), 0); }
    IS(pion_aio_test_in_vain(b) - was, g_ringless ? 4 : 0);
    for (int got = 0; got < 10; got += d.res) {
      if (got) CHECK(pion_aio_batch_submit(b, PION_AIO_RECV, j[0].a, buf_of(b), 0, -1, 0, 0) > 0);
      IS(pion_aio_batch_wait(b, &d, 1, 20000), 1);
      pion_aio_batch_free(b, d.buf);
    }
  }
  pion_aio_group_exit();
#endif
  pion_aio_batch_close(b);
  for (int i = 0; i < 10; i++) { IS(j[i].got, 5); hang_up(raw[i]); pion_aio_close(io, j[i].a); }
  pion_aio_close(io, l);
}
/* A batch of an `Io` with `Threads`: others work for it, and whoever waits for these leaves its thread to the tasks there. What it waits for is sent by one of them, or it is there
 * before anybody waits, or it comes just as the batch looks for the last time. */
static void waits_batch_of(fjob *j) { /* `got`: the `Io` */
  fjob k = {.io = j->got, .a = j->a};
  waits_batch(&k);
  j->got = (int64_t)k.got;
}
int32_t pion_aio_test_unheard(int64_t b);
#ifdef _WIN32
enum { BATCH_LOOKS = 0 }; /* another thread waits for it */
#else
enum { BATCH_LOOKS = 1 };
#endif
static struct { int64_t b; int raw; } g_batch_of;
static _Thread_local int t_as_it_looks, t_batch_looks;
static void batch_is_told(int64_t b, int raw) { /* that it came, by whoever took it */
  CHECK(put(raw, "hello", 5) == 5);
  UNTIL(pion_aio_test_unheard(b));
}
static void comes_as_it_looks(int32_t at) {
  if (at != 43) return;
  t_batch_looks++;
  if (!t_as_it_looks) return;
  t_as_it_looks = 0;
  batch_is_told(g_batch_of.b, g_batch_of.raw);
}
static void woken_as_it_looks(int32_t at) {
  if (at != 48 || !t_as_it_looks) return;
  t_as_it_looks = 0;
  IS(pion_aio_batch_wake(g_batch_of.b), 0);
}
/* The same for the two others who ring, though nothing is over then: a connection is closed whose standing receive waits for a buffer, or the `Io` is. Another thread does it, since both may wait. */
static struct { int64_t of, c; } g_ringer;
static void *rings_it(void *p) {
  if (g_ringer.c) pion_aio_close(g_ringer.of, g_ringer.c);
  else IS(pion_aio_shutdown(g_ringer.of), 0);
  return p;
}
static void rung_as_it_looks(int32_t at) {
  if (at != 48 || !t_as_it_looks) return;
  t_as_it_looks = 0;
  pthread_t t;
  CHECK(!pthread_create(&t, NULL, rings_it, NULL) && !pthread_join(t, NULL));
}
static void batch_is_rung(int by_close) {
  int64_t of = (pion_aio_open)(PION_AIO_THREADS, 10, 1), l = pion_aio_listen(of, "127.0.0.1", 9, 0), b = pion_aio_batch_open(of, 1, 64);
  int raw;
  pion_aio_done d;
  CHECK(of > 0 && b > 0);
  int64_t c = pair(of, l, &raw);
  g_ringer.of = of, g_ringer.c = by_close ? c : 0;
  pion_aio_batch_waker(b); /* so it sleeps with nothing under way, too */
  if (by_close) {
    buf_of(b);
    CHECK(pion_aio_batch_submit(b, PION_AIO_RECV_ALL, c, 0, 0, -1, 0, 7) > 0);
    CHECK(put(raw, "hello", 5) == 5);
    while (!pion_aio_test_parked(of)) IS(pion_aio_batch_wait(b, &d, 1, 1), 0);
  }
  const int64_t from = now_us();
  if (BATCH_LOOKS) t_as_it_looks = 1;
  else rings_it(NULL);
  IS(pion_aio_batch_wait(b, &d, 1, 20000), by_close ? 1 : PION_AIO_E_CLOSED);
  CHECK(!t_as_it_looks && now_us() - from < 10000000);
  if (by_close) { IS(d.tag, 7); IS(d.res, PION_AIO_E_CLOSED); }
  pion_aio_batch_close(b);
  hang_up(raw);
  if (by_close) IS(pion_aio_shutdown(of), 0);
}
static void test_fiber_batch_of_threads(int64_t io) {
  int64_t of = (pion_aio_open)(PION_AIO_THREADS, 10, 1), l = pion_aio_listen(of, "127.0.0.1", 9, 0), b = pion_aio_batch_open(of, 1, 64);
  int raw[3];
  fjob j[3];
  pion_aio_done d;
  CHECK(of > 0 && b > 0);
  for (int i = 0; i < 3; i++) j[i] = (fjob){.f = waits_batch_of, .io = io, .a = pair(of, l, &raw[i]), .got = of};
  g_batch_of.b = b;
  g_batch_of.raw = raw[2];
  pion_aio_test_gap(comes_as_it_looks);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) fgo(&j[i]);
  for (int i = 0; i < 60; i++) {
    fjob k = {.f = says, .io = io, .a = raw[2]};
    CHECK(pion_aio_batch_submit(b, PION_AIO_RECV, j[2].a, buf_of(b), 0, -1, 0, 0) > 0);
    if (i % 3 == 2) {
      const int looks = t_batch_looks;
      IS(pion_aio_batch_wait(b, &d, 1, 5), 0);
      CHECK(t_batch_looks - looks < 20); /* it sleeps until its time is over, though it had been told of the one before */
      fgo(&k);
    } else if (BATCH_LOOKS && i % 3 == 1) t_as_it_looks = 1;
    else batch_is_told(b, raw[2]);
    IS(pion_aio_batch_wait(b, &d, 1, -1), 1); /* no limit: at its end it finds what nobody told it of */
    IS(d.res, 5);
    pion_aio_batch_free(b, d.buf);
  }
  pion_aio_test_gap(woken_as_it_looks);
  pion_aio_batch_waker(b);
  for (int i = 0; i < 3; i++) { /* a `BatchWaker` that comes just then is heard as well */
    const int64_t from = now_us();
    if (BATCH_LOOKS) t_as_it_looks = 1;
    else IS(pion_aio_batch_wake(b), 0);
    IS(pion_aio_batch_wait(b, &d, 1, 20000), 0);
    CHECK(!t_as_it_looks && now_us() - from < 10000000);
  }
  pion_aio_test_gap(rung_as_it_looks);
  batch_is_rung(1);
  batch_is_rung(0);
  pion_aio_test_gap(NULL);
  for (int i = 0; i < 2; i++) CHECK(put(raw[i], "hello", 5) == 5);
  CHECK(pion_aio_batch_submit(b, PION_AIO_RECV, j[2].a, buf_of(b), 0, -1, 0, 0) > 0);
  pion_aio_batch_close(b); /* that waits for the thread that is at it */
  pion_aio_group_exit();
  for (int i = 0; i < 3; i++) { IS(i < 2 ? j[i].got : 5, 5); hang_up(raw[i]); pion_aio_close(of, j[i].a); }
  pion_aio_close(of, l);
  IS(pion_aio_shutdown(of), 0);
}
/* What a batch waits for may have to come from another task of its thread, so it never holds that one up: where it takes a
 * thread to wait (Windows) and none is left, it is refused. Only its close waits there itself. */
int32_t pion_aio_test_asides(void);
int32_t pion_aio_test_hands(int32_t ms, int32_t *made);
static _Atomic int g_may_say;
static void says_later(fjob *j) {
  while (!atomic_load(&g_may_say)) IS(pion_aio_sleep(j->io, 1), 0);
  CHECK(put((int)j->a, "hello", 5) == 5);
}
static void no_hands(void) {
  int32_t made;
  IS(pion_aio_shutdown(pion_aio_open(PION_AIO_FIBERS, 10)), 0); /* with an Io go all that have nothing to do */
  IS(pion_aio_test_hands(-1, &made), 0);
}
static void goes_outside(fjob *j);
static void test_fiber_batch_alone(int64_t io) {
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), b = pion_aio_batch_open(io, 2, 64);
  int raw;
  fjob j = {.f = says_later, .io = io};
  int64_t c = pair(io, l, &raw);
  pion_aio_done d;
  CHECK(pion_aio_batch_submit(b, PION_AIO_RECV, c, buf_of(b), 0, -1, 0, 0) > 0);
  atomic_store(&g_may_say, 0);
  j.a = raw;
  no_hands();
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
#ifdef _WIN32
  pion_aio_test_no_thread();
  IS(pion_aio_batch_wait(b, &d, 1, 20000), PION_AIO_E_NO_CONCURRENCY);
#else
  int32_t asides = pion_aio_test_asides();
#endif
  atomic_store(&g_may_say, 1);
  IS(pion_aio_batch_wait(b, &d, 1, 20000), 1); /* what it waits for was not given up meanwhile */
  IS(d.res, 5);
  pion_aio_batch_free(b, d.buf);
  pion_aio_group_exit();
#ifndef _WIN32
  IS(pion_aio_test_asides(), asides); /* it takes none there */
#endif
  CHECK(pion_aio_batch_submit(b, PION_AIO_RECV, c, buf_of(b), 0, -1, 0, 0) > 0);
  no_hands();
  IS(pion_aio_group_enter(io), 0);
  pion_aio_test_no_thread();
  pion_aio_batch_close(b);
  j = (fjob){.f = goes_outside, .io = io};
  fgo(&j); /* if not the close, then this one is the one without a thread */
  pion_aio_group_exit();
  IS(j.got, 100);
  hang_up(raw);
  pion_aio_close(io, c);
  pion_aio_close(io, l);
}
/* A receive that brings less than it has room for says nothing about what stands behind: the end, or an urgent byte, which an
 * epoll set may have told of already, with what the receive took or before. */
enum { ENDED, RESET, URGED, MORE };
enum { BEFORE_ANYONE, WITH_IT, ONCE_TOLD, ONCE_READ, ELSEWHERE, LATER };
static void comes_behind(int raw, int kind) {
  if (kind == ENDED) CHECK(!shutdown(raw, SHUT_WR));
  else if (kind == RESET) reset_by_peer(raw);
  else {
    if (kind == URGED) CHECK(send(raw, "c", 1, MSG_OOB) == 1);
    CHECK(put(raw, "de", 2) == 2);
  }
}
static void reads_twice(fjob *j) {
  char p[64];
  int kind = j->limit, when = j->waits;
  IS(pion_aio_recv(j->io, j->a, p, 64, 5000), 2);
  CHECK(!memcmp(p, "ab", 2));
  j->got = 1;
  if (when == ONCE_READ || when == ELSEWHERE) comes_behind(j->nth, kind);
  if (when == ELSEWHERE) IS(pion_aio_sleep(j->io, 1), 0); /* told to nobody */
  IS(pion_aio_recv(j->io, j->a, p, 64, 5000), kind == ENDED ? 0 : kind == RESET ? -ECONNRESET : 2);
  if (kind >= URGED) CHECK(!memcmp(p, "de", 2));
}
static void is_told_first(fjob *j) {
  char x;
  IS(pion_aio_recv(j->io, j->a, &x, 1, 5000), 1);
  comes_behind(j->nth, j->limit);
}
static void test_fiber_short(int64_t io) {
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int raw[2];
  for (int when = 0; when <= LATER; when++) for (int kind = 0; kind <= MORE; kind++) {
#ifdef _WIN32
    int at_once = kind != ENDED; /* there nothing need stop at an urgent byte, nor stay when the peer gives up */
#else
    int at_once = kind == MORE; /* one receive takes both */
#endif
    if (at_once && when < ONCE_READ) continue;
    int64_t c[2] = {pair(io, l, &raw[0]), pair(io, l, &raw[1])};
    fjob first = {.f = is_told_first, .io = io, .a = c[1], .nth = raw[0], .limit = kind};
    fjob j = {.f = reads_twice, .io = io, .a = c[0], .nth = raw[0], .limit = kind, .waits = when};
    if (when == BEFORE_ANYONE) { CHECK(put(raw[0], "ab", 2) == 2); comes_behind(raw[0], kind); }
    IS(pion_aio_group_enter(io), 0);
    fgo(&j);
    if (when == ONCE_TOLD) fgo(&first);
    IS(pion_aio_sleep(io, 1), 0); /* now both wait */
    if (when == ONCE_TOLD) CHECK(put(raw[1], "x", 1) == 1);
    if (when != BEFORE_ANYONE) CHECK(put(raw[0], "ab", 2) == 2);
    if (when == LATER) {
      while (!j.got) IS(pion_aio_sleep(io, 1), 0);
      IS(pion_aio_sleep(io, 1), 0); /* now it waits again */
    }
    if (when == WITH_IT || when == LATER) comes_behind(raw[0], kind);
    pion_aio_group_exit();
    if (kind != RESET) hang_up(raw[0]);
    hang_up(raw[1]);
    for (int i = 0; i < 2; i++) pion_aio_close(io, c[i]);
  }
  pion_aio_close(io, l);
}
/* One that sends more than there is room for waits until there is some again, and nobody asks the kernel for it meanwhile. */
#define TOO_MUCH (4 << 20)
static void sends_much(fjob *j) {
  char *p = calloc(1, TOO_MUCH);
  j->got = pion_aio_send(j->io, j->a, p, TOO_MUCH, 600000); /* 1 s by itself: with so little room the system confirms late */
  free(p);
}
static void test_fiber_no_room(int64_t io) {
  static char some[TOO_MUCH];
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int raw, little = 16384;
  fjob j = {.f = sends_much, .io = io, .a = pair(io, l, &raw), .got = 1};
  CHECK(!setsockopt(pion_aio_test_fd(j.a), SOL_SOCKET, SO_SNDBUF, (void *)&little, sizeof little));
  no_wait(raw);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  IS(pion_aio_sleep(io, 5), 0);
#ifdef __linux__
  int32_t shown, before = pion_aio_test_asks(&shown);
  IS(pion_aio_sleep(io, 20), 0);
  CHECK(pion_aio_test_asks(&shown) - before <= 10);
#endif
  IS(j.got, 1);
  for (int left = TOO_MUCH, n; left > 0; left -= n) {
    while ((n = get(raw, some, sizeof some)) < 0) { CHECK(would_block()); IS(pion_aio_sleep(io, 1), 0); }
    CHECK(n > 0);
  }
  pion_aio_group_exit();
  IS(j.got, 0);
  hang_up(raw);
  pion_aio_close(io, j.a);
  pion_aio_close(io, l);
}
#ifdef __linux__
void pion_aio_test_stretch(int64_t ns);
void pion_aio_test_get_on(int32_t yes);
int32_t pion_aio_test_ready(void);
typedef struct { int64_t io, c; _Atomic int stop, sent, asleep, woke, at; _Atomic uintptr_t pt, end_pt; int32_t err, limit; } fast_send_arg;
typedef struct { int fd; _Atomic int stop; } fast_send_drain_arg;
static void *fast_send_drain_fn(void *p) {
  fast_send_drain_arg *d = p;
  char buf[65536];
  struct pollfd pfd = {.fd = d->fd, .events = POLLIN};
  while (!atomic_load(&d->stop)) {
    int pr = poll(&pfd, 1, 10);
    if (pr <= 0) continue;
    for (;;) {
      ssize_t n = recv(d->fd, buf, sizeof buf, MSG_DONTWAIT);
      if (n > 0) continue;
      if (n == 0) return NULL;
      if (errno == EAGAIN || errno == EWOULDBLOCK) break;
      if (errno == EINTR) continue;
      return NULL;
    }
  }
  return NULL;
}
static void fast_send_full_fn(fjob *j) {
  fast_send_arg *a = (fast_send_arg *)(uintptr_t)j->a;
  uint8_t buf[1500];
  for (int i = 0; i < 128 && !a->err; i++) {
    memset(buf, (uint8_t)(i + 1), sizeof buf);
    int32_t r = pion_aio_send(a->io, a->c, buf, sizeof buf, 20000);
    if (r) a->err = r;
    else atomic_fetch_add(&a->sent, 1);
  }
}
static void fast_send_loop_fn(fjob *j) {
  fast_send_arg *a = (fast_send_arg *)(uintptr_t)j->a;
  uint8_t buf[64];
  memset(buf, 'q', sizeof buf);
  int limit = a->limit ? a->limit : 20000;
  for (int i = 0; i < limit && !atomic_load(&a->stop); i++) {
    int32_t r = pion_aio_send(a->io, a->c, buf, sizeof buf, 20000);
    if (r) { a->err = r; break; }
    atomic_fetch_add(&a->sent, 1);
  }
}
static void fast_send_peer_fn(fjob *j) {
  fast_send_arg *a = (fast_send_arg *)(uintptr_t)j->a;
  pion_aio_stay(1);
  IS(pion_aio_sleep(a->io, 1), 0);
  atomic_store(&a->stop, 1);
  pion_aio_stay(-1);
}
static void fast_send_pinned_nap_fn(fjob *j) {
  fast_send_arg *a = (fast_send_arg *)(uintptr_t)j->a;
  atomic_store(&a->pt, (uintptr_t)pthread_self());
  pion_aio_stay(1);
  IS(pion_aio_check(a->io), 0);
  atomic_store(&a->asleep, 1);
  IS(pion_aio_sleep(a->io, 1), 0);
  atomic_store(&a->end_pt, (uintptr_t)pthread_self());
  atomic_store(&a->at, atomic_load(&a->sent));
  j->got = atomic_load(&a->sent);
  atomic_store(&a->woke, 1);
  pion_aio_stay(-1);
}
static void fast_send_tail_fn(fjob *j) {
  fast_send_arg *a = (fast_send_arg *)(uintptr_t)j->a;
  uint8_t tail[39];
  memset(tail, 0xab, sizeof tail);
  a->err = pion_aio_send(a->io, a->c, tail, sizeof tail, 20000);
  atomic_store(&a->stop, 1);
}
static void test_fiber_fast_send(int64_t io) {
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int raw;
  int64_t c = pair(io, l, &raw);
  uint8_t small[64], big[65536], got[65536];
  for (size_t i = 0; i < sizeof small; i++) small[i] = (uint8_t)(i * 3 + 1);
  for (size_t i = 0; i < sizeof big; i++) big[i] = (uint8_t)(i * 7 + 5);
  no_wait(raw);
  /* 1. Single-core control: small and large sends arrive intact without taking the multi-core fast path. */
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 32; i++) IS(pion_aio_send(io, c, small, sizeof small, 20000), 0);
  IS(pion_aio_send(io, c, big, sizeof big, 20000), 0);
  pion_aio_group_exit();
  for (int i = 0; i < 32; i++) {
    int32_t got_n = 0;
    while (got_n < (int32_t)sizeof small) {
      int n = get(raw, (char *)got + got_n, sizeof small - (size_t)got_n);
      if (n < 0) { CHECK(would_block()); nap(1); continue; }
      CHECK(n > 0);
      got_n += n;
    }
    CHECK(!memcmp(got, small, sizeof small));
  }
  int32_t got_big = 0;
  while (got_big < (int32_t)sizeof big) {
    int n = get(raw, (char *)got + got_big, sizeof big - (size_t)got_big);
    if (n < 0) { CHECK(would_block()); nap(1); continue; }
    CHECK(n > 0);
    got_big += n;
  }
  CHECK(!memcmp(got, big, sizeof big));
  pion_aio_close(io, c);
  hang_up(raw);
  pion_aio_close(io, l);

  /* 2. Multi-core (seats != NULL): exercise fallback, ordering, fairness, reset error,
   * fast-path bypass, deterministic 49/50 us SPINS_FOR gating, and real 1 ms neighbor wakeup. */
  pion_aio_test_get_on(1);
  pion_aio_test_takes(0);
  int64_t mio = (pion_aio_open)(PION_AIO_FIBERS, 8, 2);
  CHECK(mio > 0);
  int64_t ml = pion_aio_listen(mio, "127.0.0.1", 9, 0);
  int mraw;
  int64_t mc;

  /* 2a. Full send buffer with FAST_SEND_MAX (1500 B) on multi-core falls back cleanly. */
  int little = 16384;
  mc = pair(mio, ml, &mraw);
  CHECK(!setsockopt(pion_aio_test_fd(mc), SOL_SOCKET, SO_SNDBUF, (void *)&little, sizeof little));
  no_wait(mraw);
  fast_send_arg full = {.io = mio, .c = mc};
  fjob jfull = {.f = fast_send_full_fn, .io = mio, .a = (int64_t)(uintptr_t)&full};
  IS(pion_aio_group_enter(mio), 0);
  fgo(&jfull);
  IS(pion_aio_sleep(mio, 5), 0);
  for (int i = 0; i < 128; i++) {
    int32_t got_n = 0;
    while (got_n < 1500) {
      int n = get(mraw, (char *)got + got_n, 1500 - (size_t)got_n);
      if (n < 0) { CHECK(would_block()); IS(pion_aio_sleep(mio, 1), 0); continue; }
      CHECK(n > 0);
      got_n += n;
    }
    for (int k = 0; k < 1500; k++) IS(got[k], (uint8_t)(i + 1));
  }
  pion_aio_group_exit();
  IS(full.err, 0);
  IS(atomic_load(&full.sent), 128);
  pion_aio_close(mio, mc);
  hang_up(mraw);

  /* 2b. Partial buffer timeout deterministically triggers S_LEFT and preserves FIFO order:
   * probe the steady loopback capacity on a matching socket pair, send (cap - 3750) B of 0x22
   * so capacity jitter of ±k*1500 B still lands ~750 B into the next 1500 B frame (far from
   * both 0 and 1500), advance with 1500 B frames (0xc0 + i) until the first 10 ms timeout,
   * strictly assert S_LEFT, overwrite caller buffer with 0x77, send a 39 B 0xab tail frame,
   * and verify exact FIFO byte order and S_FREE at the end. Retry up to 4 pairs if prefill
   * stalls early (e.g. a scheduling pause shrinks loopback's window vs pmc) or misses S_LEFT;
   * S_LEFT is still strictly required after the loop. */
  static uint8_t stream[256 * 1500 + 1500 + 39];
  uint8_t fill[1500], frame[1500];
  memset(fill, 0x22, sizeof fill);
  int32_t cap = 0, pbytes = 0, prefix = 0;
  int sent_ok = 0, timed_out = 0;
  for (int attempt = 0; attempt < 4; attempt++) {
    cap = 0;
    {
      int praw;
      int64_t pmc = pair(mio, ml, &praw);
      int psfd = pion_aio_test_fd(pmc);
      CHECK(!setsockopt(psfd, SOL_SOCKET, SO_SNDBUF, (void *)&little, sizeof little));
      CHECK(!setsockopt(praw, SOL_SOCKET, SO_RCVBUF, (void *)&little, sizeof little));
      no_wait(praw);
      for (int quiet = 0; quiet < 5; ) {
        int32_t chunk = (int32_t)sizeof fill;
        while (chunk > 0) {
          CHECK(cap + chunk <= (int32_t)(256 * 1500));
          ssize_t n = send(psfd, fill, (size_t)chunk, MSG_DONTWAIT | MSG_NOSIGNAL);
          if (n > 0) { cap += (int32_t)n; quiet = 0; continue; }
          CHECK(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
          chunk = chunk > 64 ? 64 : chunk > 1 ? 1 : 0;
        }
        struct pollfd pfd = {.fd = psfd, .events = POLLOUT};
        int pr = poll(&pfd, 1, 100);
        if (pr > 0) continue;
        CHECK(pr == 0);
        quiet++;
      }
      pion_aio_close(mio, pmc);
      hang_up(praw);
    }
    CHECK(cap > 3750 && cap <= (int32_t)(256 * 1500 - 8 * 1500));
    mc = pair(mio, ml, &mraw);
    int sfd = pion_aio_test_fd(mc);
    CHECK(!setsockopt(sfd, SOL_SOCKET, SO_SNDBUF, (void *)&little, sizeof little));
    CHECK(!setsockopt(mraw, SOL_SOCKET, SO_RCVBUF, (void *)&little, sizeof little));
    no_wait(mraw);
    pbytes = cap - 3750;
    prefix = 0;
    int stalled = 0;
    for (int tries = 0; prefix < pbytes; ) {
      int32_t chunk = pbytes - prefix;
      if (chunk > (int32_t)sizeof fill) chunk = (int32_t)sizeof fill;
      ssize_t n = send(sfd, fill, (size_t)chunk, MSG_DONTWAIT | MSG_NOSIGNAL);
      if (n > 0) { prefix += (int32_t)n; tries = 0; continue; }
      CHECK(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
      if (++tries > 20) { stalled = 1; break; }
      struct pollfd pfd = {.fd = sfd, .events = POLLOUT};
      int pr = poll(&pfd, 1, 200);
      if (pr == 0 && tries >= 3) { stalled = 1; break; }
      CHECK(pr >= 0 || errno == EINTR);
    }
    sent_ok = 0;
    timed_out = 0;
    if (!stalled) {
      IS(prefix, pbytes);
      IS(pion_aio_group_enter(mio), 0);
      for (int i = 0; i < 8; i++) {
        memset(frame, (uint8_t)(0xc0 + i), sizeof frame);
        int32_t r = pion_aio_send(mio, mc, frame, sizeof frame, 10);
        if (r == 0) { sent_ok++; continue; }
        IS(r, PION_AIO_E_TIMED_OUT);
        timed_out = 1;
        break;
      }
      if (timed_out && pion_aio_test_send_line(mc) == S_LEFT) break;
      if (attempt < 3) pion_aio_group_exit();
    }
    if (attempt < 3) {
      pion_aio_close(mio, mc);
      hang_up(mraw);
    }
  }
  IS(prefix, pbytes);
  CHECK(timed_out);
  IS(pion_aio_test_send_line(mc), S_LEFT);
  memset(frame, 0x77, sizeof frame); /* overwrite caller buffer before queueing the tail frame */
  fast_send_arg tail_arg = {.io = mio, .c = mc};
  fjob jtail = {.f = fast_send_tail_fn, .io = mio, .a = (int64_t)(uintptr_t)&tail_arg};
  fgo(&jtail);
  int32_t want = pbytes + (sent_ok + 1) * (int32_t)sizeof frame + 39;
  int32_t total = 0;
  while (!atomic_load(&tail_arg.stop) && total < want) {
    int n = get(mraw, (char *)stream + total, (size_t)(want - total));
    if (n < 0) { CHECK(would_block()); IS(pion_aio_sleep(mio, 1), 0); continue; }
    if (n == 0) break;
    total += n;
  }
  pion_aio_group_exit();
  IS(tail_arg.err, 0);
  IS(pion_aio_test_send_line(mc), S_FREE);
  pion_aio_close(mio, mc);
  while (total < (int32_t)sizeof stream) {
    int n = get(mraw, (char *)stream + total, sizeof stream - (size_t)total);
    if (n < 0) { CHECK(would_block()); nap(1); continue; }
    if (n == 0) break;
    total += n;
  }
  hang_up(mraw);
  IS(total, want);
  for (int i = 0; i < pbytes; i++) IS(stream[i], 0x22);
  for (int i = 0; i <= sent_ok; i++) {
    for (int k = 0; k < (int32_t)sizeof frame; k++) IS(stream[pbytes + i * (int32_t)sizeof frame + k], (uint8_t)(0xc0 + i));
  }
  for (int i = 0; i < 39; i++) IS(stream[pbytes + (sent_ok + 1) * (int32_t)sizeof frame + i], 0xab);

  /* 2c. Tight small-send loop on multi-core yields fairly to a peer fiber on the same thread. */
  mc = pair(mio, ml, &mraw);
  int big_rcv = 1 << 20;
  CHECK(!setsockopt(mraw, SOL_SOCKET, SO_RCVBUF, (void *)&big_rcv, sizeof big_rcv));
  fast_send_drain_arg drain_arg = {.fd = mraw};
  pthread_t drain_t;
  CHECK(!pthread_create(&drain_t, NULL, fast_send_drain_fn, &drain_arg));
  fast_send_arg loop = {.io = mio, .c = mc, .limit = 20000};
  fjob jloop = {.f = fast_send_loop_fn, .io = mio, .a = (int64_t)(uintptr_t)&loop};
  fjob jpeer = {.f = fast_send_peer_fn, .io = mio, .a = (int64_t)(uintptr_t)&loop};
  IS(pion_aio_group_enter(mio), 0);
  fgo(&jloop);
  fgo(&jpeer);
  pion_aio_group_exit();
  IS(loop.err, 0);
  IS(atomic_load(&loop.stop), 1);
  CHECK(atomic_load(&loop.sent) > 0 && atomic_load(&loop.sent) < loop.limit);
  pion_aio_close(mio, mc);
  atomic_store(&drain_arg.stop, 1);
  CHECK(!pthread_join(drain_t, NULL));
  hang_up(mraw);

  /* 2d. Peer-reset socket on multi-core reports a real error (not timeout). */
  mc = pair(mio, ml, &mraw);
  struct linger lg = {.l_onoff = 1, .l_linger = 0};
  setsockopt(mraw, SOL_SOCKET, SO_LINGER, &lg, sizeof lg);
  hang_up(mraw);
  int32_t err = 0;
  IS(pion_aio_group_enter(mio), 0);
  for (int i = 0; i < 64 && !err; i++) {
    err = pion_aio_send(mio, mc, small, sizeof small, 5000);
    if (!err) IS(pion_aio_sleep(mio, 1), 0);
  }
  pion_aio_group_exit();
  CHECK(err < 0 && err != PION_AIO_E_TIMED_OUT);
  pion_aio_close(mio, mc);

  /* 2e. Multi-core io_uring fast path bypasses io_uring_enter while idle (< SPINS_FOR)
   * and deterministically wakes a due same-thread peer at 50 us (not 49 us). */
  mc = pair(mio, ml, &mraw);
  no_wait(mraw);
  int32_t shown = 0;
  if (!g_ringless) {
    IS(pion_aio_group_enter(mio), 0);
    IS(pion_aio_sleep(mio, 1), 0);
    pion_aio_test_tick(1);
    pion_aio_test_stretch(0);
    int32_t asks = pion_aio_test_asks(&shown);
    for (int i = 0; i < 16; i++) IS(pion_aio_send(mio, mc, small, sizeof small, 20000), 0);
    if (shown) IS(pion_aio_test_asks(&shown), asks);
    pion_aio_test_tick(0);
    pion_aio_test_stretch(-1);
    pion_aio_group_exit();

    /* Deterministic 0 / 49 / 50 us SPINS_FOR check with a pinned, armed, due neighbor. */
    fast_send_arg due = {.io = mio, .c = mc};
    fjob jdue = {.f = fast_send_pinned_nap_fn, .io = mio, .a = (int64_t)(uintptr_t)&due};
    IS(pion_aio_group_enter(mio), 0);
    uintptr_t my_pt = (uintptr_t)pthread_self();
    pion_aio_test_tick(1);
    fgo(&jdue);
    while (!atomic_load(&due.asleep) || pion_aio_test_ready()) IS(pion_aio_check(mio), 0);
    IS(atomic_load(&due.woke), 0);
    IS(atomic_load(&due.pt), my_pt);
    pion_aio_test_tick(1);
    pion_aio_test_stretch(0);
    IS(pion_aio_send(mio, mc, small, sizeof small, 10000), 0);
    atomic_fetch_add(&due.sent, 1);
    IS(atomic_load(&due.woke), 0);
    nap(3);
    pion_aio_test_now(now_us() * 1000 + 10000 - pion_aio_test_now(0));
    pion_aio_test_stretch(49000);
    IS(pion_aio_send(mio, mc, small, sizeof small, 10000), 0);
    atomic_fetch_add(&due.sent, 1);
    IS(atomic_load(&due.woke), 0);
    pion_aio_test_stretch(1000);
    IS(pion_aio_send(mio, mc, small, sizeof small, 10000), 0);
    atomic_fetch_add(&due.sent, 1);
    IS(atomic_load(&due.woke), 1);
    IS(atomic_load(&due.end_pt), my_pt);
    IS((int32_t)jdue.got, 2);
    pion_aio_test_tick(0);
    pion_aio_test_stretch(-1);
    pion_aio_group_exit();

    /* 2f. Real-clock 1 ms neighbor wakeup pinned to the same scheduler thread. */
    fast_send_arg wake = {.io = mio, .c = mc};
    fjob jwpeer = {.f = fast_send_pinned_nap_fn, .io = mio, .a = (int64_t)(uintptr_t)&wake};
    IS(pion_aio_group_enter(mio), 0);
    fgo(&jwpeer);
    while (!atomic_load(&wake.asleep) || pion_aio_test_ready()) IS(pion_aio_check(mio), 0);
    IS(atomic_load(&wake.pt), my_pt);
    for (int i = 0; i < 32 && !atomic_load(&wake.woke); i++) {
      int64_t end = now_us() + 1000;
      while (now_us() < end) {}
      IS(pion_aio_send(mio, mc, small, sizeof small, 20000), 0);
      atomic_fetch_add(&wake.sent, 1);
    }
    pion_aio_group_exit();
    IS(atomic_load(&wake.woke), 1);
    IS(atomic_load(&wake.end_pt), my_pt);
    CHECK(atomic_load(&wake.at) < 8);
  }
  pion_aio_close(mio, mc);
  hang_up(mraw);
  pion_aio_close(mio, ml);
  IS(pion_aio_shutdown(mio), 0);
  pion_aio_test_tick(0);
  pion_aio_test_stretch(-1);
  pion_aio_test_get_on(0);
  pion_aio_test_takes(1);
}
#endif
static void idle_once(fjob *j) { j->got = pion_aio_sleep(j->io, 1); }
static void idle_politely(fjob *j) { idle_once(j); pion_aio_check(j->io); } /* then the others go first */
/* A task has a stack from its first step to its last: those that wait to begin have none, and what never waits needs one
 * for all. */
int32_t pion_aio_test_stacks(int32_t of_nobody), pion_aio_test_stacks_left(int32_t n), pion_aio_test_rings_kept(void);
void pion_aio_test_look(void);
int32_t pion_aio_test_look_pending(void);
/* No thread has any, and those of nobody go: the watch gives them back once it found them unused twice. */
static void no_stacks(void) { for (; pion_aio_test_stacks(0); usleep(1000)) pion_aio_test_look(); }
static int g_order;
static void in_order(fjob *j) { j->got = ++g_order; }
static void sleeps_long(fjob *j), waits_until(fjob *j);
#ifdef __linux__
extern int32_t pion_aio_test_emulate, pion_aio_test_room;
extern const size_t pion_aio_test_span;
extern int32_t pion_aio_test_fail_protect, pion_aio_test_fail_guard, pion_aio_test_fail_unmap;
extern _Atomic int32_t pion_aio_test_marked;
void *pion_aio_test_map(int many, int old, char **low);
void pion_aio_test_unmap(void *p);
/* Whether it is out of reach. To touch it would end the test program. */
static int is_shut(const char *p) { return access(p, F_OK) && errno == EFAULT; }
/* MADV_GUARD_INSTALL. Not everyone who says yes to it makes a guard. */
static int marks_pages(void) {
  char *p = mmap(NULL, 1, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
  CHECK(p != MAP_FAILED);
  int there = !madvise(p, 1, 102) && is_shut(p);
  CHECK(!munmap(p, 1));
  return there;
}
/* Below each stack there is a guard, which is shut as a whole, or just `BAND` at either end of it: whether it is that. */
#ifdef __aarch64__
enum { GUARD = 1 << 20, BAND = 64 << 10 };
#else
enum { GUARD = 1 << 20, BAND = 32 << 10 };
#endif
static int guard_is(const char *low, int band) {
  int marked = !is_shut(low + GUARD / 2);
  CHECK(is_shut(low) && is_shut(low + band - 1) && is_shut(low + GUARD - band) && is_shut(low + GUARD - 1));
  if (marked) CHECK(!is_shut(low + band) && !is_shut(low + GUARD - band - 1));
  CHECK(!is_shut(low + GUARD));
  return marked;
}
#define HIGH(stack) ((char *)(stack) - 8192) /* near its upper end, below the saved state */
/* Count the mappings over this area alone. The sanitizers map memory of their own. */
static int area_maps(uintptr_t first, uintptr_t end) {
  FILE *f = fopen("/proc/self/maps", "r");
  CHECK(f);
  char line[512];
  unsigned long a, b;
  int n = 0;
  while (fgets(line, sizeof line, f))
    if (sscanf(line, "%lx-%lx", &a, &b) == 2 && a < end && b > first) n++;
  CHECK(!ferror(f) && !fclose(f));
  return n;
}
static void test_fiber_guards(int areas) {
  enum { count = 64 };
  int marks = marks_pages();
  if (areas) {
    pion_aio_test_emulate = !marks;
    printf("stack guards: %s\n", marks ? "MADV_GUARD_INSTALL" : "emulated with mprotect");
  }
  char *low[count], *was[count];
  void *k[count];
  for (int pass = 0; pass < 3; pass++) { /* the first one of a thread, an old kernel, then those of an area for 64 */
    int marked = pass != 1 && (marks || areas);
    for (int i = 0; i < count; i++) {
      CHECK(k[i] = pion_aio_test_map(pass != 0, pass == 1, &low[i]));
      IS(guard_is(low[i], BAND), marked);
      low[i][GUARD] = *HIGH(k[i]) = (char)(i + 1);
      if (marked) low[i][GUARD / 2] = 1; /* as whoever steps over the upper end does */
      was[i] = low[i];
    }
    if (marked && pass) {
      uint64_t seen[2] = {0};
      for (int i = 0; i < count; i++) {
        CHECK(low[i] == low[0] + (size_t)i * pion_aio_test_span);
        /* The next guard needs no page table that this stack does not need itself. */
        if (i) CHECK((uintptr_t)HIGH(k[i - 1]) >> 21 == (uintptr_t)low[i] >> 21 && (uintptr_t)low[i] >> 21 == (uintptr_t)(low[i] + GUARD - 1) >> 21);
        /* No two of them begin at the same place of the 512 KiB by which processors look up a page. */
        uintptr_t page = (uintptr_t)k[i] / 4096 % 128;
        CHECK(!(seen[page / 64] >> page % 64 & 1));
        seen[page / 64] |= UINT64_C(1) << page % 64;
      }
      if (marks) IS(area_maps((uintptr_t)low[0], (uintptr_t)low[count - 1] + pion_aio_test_span), 1);
    }
    /* Give back every second one. A hole in a shared area is reusable, with its guard in place. */
    for (int i = 0; i < count; i += 2) pion_aio_test_unmap(k[i]);
    for (int i = 0; i < count; i += 2) {
      CHECK(k[i] = pion_aio_test_map(pass != 0, pass == 1, &low[i]));
      if (marked && pass) CHECK(low[i] == was[i]);
      IS(guard_is(low[i], BAND), marked);
      if (marked) IS(low[i][GUARD / 2], 0);
      IS(low[i][GUARD], 0);
      IS(*HIGH(k[i]), 0);
    }
    for (int i = 0; i < count; i++) {
      if (i & 1) {
        IS(low[i][GUARD], i + 1);
        IS(*HIGH(k[i]), i + 1);
      }
      pion_aio_test_unmap(k[i]);
    }
  }
}
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
static void *tools_stack(void); /* what the sanitizer has for the stack of whoever asks, see `test_fiber_told` */
#else
static void *tools_stack(void) { return NULL; }
#endif
static void test_fiber_stacks(int64_t io) {
  static fjob j[1000];
  void *own = tools_stack();
  IS(pion_aio_group_enter(io), 0);
  g_order = 0;
  int ahead = 0;
  int32_t before = pion_aio_test_stacks(0);
  for (int i = 0; i < 1000; i++) {
    j[i] = (fjob){.f = in_order, .io = io};
    fgo(&j[i]);
    if (i + 1 - g_order > ahead) ahead = i + 1 - g_order;
    if (i == 500) IS(ahead, 63); /* before there are more they go first; but not each time */
    if (i == 500) ahead = 0;
  }
  IS(ahead, 63);
  CHECK(pion_aio_test_stacks(0) <= before + !before); /* fewer where this took so long that idle ones went back meanwhile */
  IS(pion_aio_sleep(io, 0), 0);
  for (int i = 0; i < 1000; i++) IS(j[i].got, i + 1); /* in the order in which they were started */
  CHECK(pion_aio_test_stacks(0) <= before + 1);
  for (int i = 0; i < 200; i++) { j[i] = (fjob){.f = sleeps_long, .io = io}; fgo(&j[i]); }
  for (int i = 0; i < 200; i++) pion_aio_task_cancel(j[i].id); /* before they began */
  for (int i = 0; i < 200; i++) while (!j[i].got) IS(pion_aio_sleep(io, 1), 0);
  for (int i = 0; i < 200; i++) IS(j[i].got, PION_AIO_E_CANCELED);
  /* Many at once, and then hardly any for a while: most go back to the system while the thread lives on. */
  _Atomic int go_on = 0;
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 700; i++) { j[i] = (fjob){.f = waits_until, .io = io, .a = (int64_t)(uintptr_t)&go_on}; fgo(&j[i]); }
  for (int i = 0; i < 700; i++) while (!j[i].got) IS(pion_aio_sleep(io, 1), 0);
  int32_t many = pion_aio_test_stacks(0);
  atomic_store(&go_on, 1);
  pion_aio_group_exit();
  CHECK(many >= 700);
  for (int i = 0; i < 400 && pion_aio_test_stacks(0) > 200; i++) IS(pion_aio_sleep(io, i & 1 ? 1 : 30), 0);
  CHECK(pion_aio_test_stacks(0) <= 200);
  CHECK(own == tools_stack()); /* this thread gave them back, and with each what the sanitizer had for it, but not its own */
  pion_aio_group_exit();
}
/* The system has no more: whoever would begin waits for a stack that another one leaves, or for the system. */
static void *has_some(void *p) {
  usleep(30000);
  atomic_store((_Atomic int *)p, 1);
  pion_aio_test_stacks_left(-1);
  return NULL;
}
static void cancels_three(fjob *j) { for (int i = 1; i <= 3; i++) pion_aio_task_cancel(j[-i].id); }
static void opens(fjob *j) { atomic_store((_Atomic int *)(uintptr_t)j->a, 1); }
typedef struct { int64_t io; chan *over; } lacks;
static void *lacks_one(void *p) { /* a thread with one stack for two tasks, the first of which waits for the second */
  const lacks *l = p;
  _Atomic int go_on = 0;
  fjob j[2] = {{.f = waits_until, .io = l->io, .a = (int64_t)(uintptr_t)&go_on}, {.f = opens, .io = l->io, .a = (int64_t)(uintptr_t)&go_on}};
  IS(pion_aio_group_enter(l->io), 0);
  fgo(&j[0]);
  fgo(&j[1]);
  pion_aio_group_exit();
  IS(__wrap_pion_chan_send(l->over, 1), 1);
  return NULL;
}
static void test_fiber_no_stack(void) {
  static fjob j[60] /* fewer than `AHEAD` */;
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 1000);
  _Atomic int had = 0;
  pthread_t th;
  CHECK(io > 0);
  no_stacks();
  int handles = pion_aio_test_open_handles();
  IS(pion_aio_group_enter(io), 0);
  pion_aio_test_stacks_left(0);
#ifdef __linux__
  pion_aio_batch_close(pion_aio_batch_open(io, 4, 64)); /* the thread keeps its ring, but not when memory is short */
#endif
  j[0] = (fjob){.f = idle_once, .io = io};
  fbegin(j[0].io, &j[0], fjob_run);
  IS(j[0].id, -ENOMEM); /* the first one is told */
#ifdef __linux__
  IS(pion_aio_test_rings_kept(), 0);
#endif
  IS(pion_aio_test_open_handles(), handles);
  pion_aio_test_stacks_left(3);
  for (int i = 0; i < 60; i++) { j[i] = (fjob){.f = idle_once, .io = io, .got = 1}; fgo(&j[i]); }
  IS(pion_aio_sleep(io, 1), 0);
  IS(pion_aio_test_stacks(0), 3);
  fjob more = {.f = idle_once, .io = io};
  fbegin(more.io, &more, fjob_run);
  IS(more.id, -ENOMEM); /* some wait for one: there is no room */
  pion_aio_group_exit();
  for (int i = 0; i < 60; i++) IS(j[i].got, 0);
  IS(pion_aio_test_stacks(0), 3);
  /* All have one but the last, and only that ends them: the thread sleeps, and nothing tells it that the system has some. */
  IS(pion_aio_group_enter(io), 0);
  pion_aio_test_stacks_left(0);
  for (int i = 0; i < 3; i++) { j[i] = (fjob){.f = sleeps_long, .io = io}; fgo(&j[i]); }
  j[3] = (fjob){.f = cancels_three, .io = io};
  fgo(&j[3]);
  IS(pthread_create(&th, NULL, has_some, &had), 0);
  pion_aio_group_exit();
  CHECK(atomic_load(&had));
  for (int i = 0; i < 3; i++) IS(j[i].got, PION_AIO_E_CANCELED);
  pthread_join(th, NULL);
  /* This thread has one to spare and sleeps, another one lacks one. */
  no_stacks();
  chan *over = CHAN(1);
  lacks one = {io, over};
  int64_t v;
  IS(pion_aio_group_enter(io), 0);
  j[0] = (fjob){.f = idle_once, .io = io, .got = 1};
  fgo(&j[0]);
  while (j[0].got) IS(pion_aio_sleep(io, 1), 0);
  pion_aio_test_stacks_left(1);
  IS(pthread_create(&th, NULL, lacks_one, &one), 0);
  IS(__wrap_pion_chan_recv(over, &v), 1);
  pthread_join(th, NULL);
  pion_rc_dec(over);
  pion_aio_group_exit();
  /* A stack goes to the one that waits for it as soon as it is free, not when that one looks the next time: here that one has
   * looked in vain just before, and nothing else keeps the thread awake. */
  no_stacks();
  int soon = 0;
  IS(pion_aio_group_enter(io), 0);
  pion_aio_test_stacks_left(1);
  for (int round = 0; round % 30 || soon < 10; round++) {
    SAY_WHY(round == 900, "only %d of the last 30 had it at once\n", soon);
    if (round % 30 == 0) soon = 0;
    int64_t t = now_us();
    for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = i ? idle_once : idle_politely, .io = io, .got = 1}; fgo(&j[i]); }
    for (int i = 0; i < 2; i++) pion_aio_task_wait(j[i].id);
    soon += now_us() - t < 9000;
  }
  pion_aio_group_exit();
  pion_aio_test_stacks_left(-1);
  IS(pion_aio_test_open_handles(), handles);
  IS(pion_aio_shutdown(io), 0);
}
/* Whoever cancels a task may come when it, its group and the thread's scheduler are long gone. */
typedef struct { pthread_mutex_t mu; pthread_cond_t some; int32_t n; } sema; /* macOS has none without a name */
#define SEMA {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0}
static void sema_post(sema *s) {
  pthread_mutex_lock(&s->mu);
  s->n++;
  pthread_cond_signal(&s->some);
  pthread_mutex_unlock(&s->mu);
}
static void sema_wait(sema *s) {
  pthread_mutex_lock(&s->mu);
  while (!s->n) pthread_cond_wait(&s->some, &s->mu);
  s->n--;
  pthread_mutex_unlock(&s->mu);
}
static sema g_at_cancel = SEMA, g_group_gone = SEMA;
static void too_late(int32_t at) {
  if (at != 2) return;
  sema_post(&g_at_cancel);
  sema_wait(&g_group_gone);
}
static void *cancels_late(void *p) { pion_aio_task_cancel(((fjob *)p)->id); return NULL; }
static void waits_cancel(fjob *j) {
  int64_t v;
  j->got = __wrap_pion_chan_recv(j->in, &v);
}
static void test_fiber_cancel_late(int64_t io) {
  chan *c = CHAN(1);
  fjob j = {.f = waits_cancel, .io = io, .in = c};
  pthread_t t;
  pion_aio_test_gap(too_late);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  CHECK(!pthread_create(&t, NULL, cancels_late, &j));
  sema_wait(&g_at_cancel);
  IS(__wrap_pion_chan_send(c, 1), 1);
  pion_aio_group_exit();
  pion_aio_test_gap(NULL);
  sema_post(&g_group_gone);
  CHECK(!pthread_join(t, NULL));
  IS(j.got, 1);
  pion_rc_dec(c);
}
/* A thread got a `Mutex` before there was any group, and gives it back only once a task told it to. */
static void *held_before(void *p) {
  fjob *j = p;
  int64_t v;
  __wrap_pion_mutex_lock(j->m);
  sema_post(&g_at_cancel);
  IS(__wrap_pion_chan_recv(j->in, &v), 1);
  __wrap_pion_mutex_unlock(j->m);
  return NULL;
}
static void wants(fjob *j) { __wrap_pion_mutex_lock(j->m); __wrap_pion_mutex_unlock(j->m); }
static void tells(fjob *j) { IS(__wrap_pion_chan_send(j->in, 1), 1); }
static void test_fiber_held_before(int64_t io) {
  chan *c = CHAN(1);
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
  fjob j[3] = {{.in = c, .m = &m}, {.f = wants, .io = io, .m = &m}, {.f = tells, .io = io, .in = c}};
  pthread_t t;
  CHECK(!pthread_create(&t, NULL, held_before, j));
  sema_wait(&g_at_cancel);
  int early = !io;
  if (early) {
    CHECK((io = pion_aio_open(PION_AIO_FIBERS, 8)) > 0);
    j[1].io = j[2].io = io;
  }
  IS(pion_aio_group_enter(io), 0);
  fgo(&j[1]);
  if (early) IS(pion_aio_check(io), 0); /* the only thread has to run the one that wants it first */
  fgo(&j[2]);
  pion_aio_group_exit();
  CHECK(!pthread_join(t, NULL));
  pion_rc_dec(c);
  if (early) IS(pion_aio_shutdown(io), 0);
}
/* The owner lets go right after the first try. Its wake finds nobody yet. Or it has let go without one, since no task had ever waited for a
 * `Mutex`, and that shows no sooner than when the system has stopped it (`lock_waits`). */
static sema g_tried = SEMA, g_released = SEMA;
static _Atomic int g_lets_go_at;
static void just_tried(int32_t at) {
  if (at != atomic_load(&g_lets_go_at)) return;
  if (at) IS(pion_aio_test_lock_waits(-1), 1); /* so whoever lets go from now on looks for them */
  atomic_store(&g_lets_go_at, -1);
  sema_post(&g_tried);
  sema_wait(&g_released);
}
static void *lets_go_between(void *m) {
  int unasked = atomic_load(&g_lets_go_at) == 31;
  IS(__wrap_pion_mutex_lock(m), 0);
  sema_post(&g_released);
  sema_wait(&g_tried);
  if (unasked) __real_pion_mutex_set_and_unlock(m, 41);
  else __wrap_pion_mutex_set_and_unlock(m, 41);
  sema_post(&g_released);
  return NULL;
}
static void test_fiber_lock_again(int64_t io, int at) {
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
  pthread_t t;
  if (at && !pion_aio_test_halts()) return;
  atomic_store(&g_lets_go_at, at);
  CHECK(!pthread_create(&t, NULL, lets_go_between, &m));
  sema_wait(&g_released);
  IS(pion_aio_group_enter(io), 0);
  if (at) pion_aio_test_lock_waits(0);
  pion_aio_test_gap(just_tried);
  IS(__wrap_pion_mutex_lock(&m), 41);
  pion_aio_test_gap(NULL);
  if (pion_aio_test_halts()) IS(pion_aio_test_lock_waits(-1), 2);
  __wrap_pion_mutex_unlock(&m);
  pion_aio_group_exit();
  CHECK(!pthread_join(t, NULL));
  IS(pion_aio_test_owned(), 0);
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
/* On x86-64 fegetround alone sees the x87 control word. The arithmetic uses SSE. */
static int rounds_as(int how) {
  volatile double one = 1.0, bit = 0x1p-54;
  volatile double up = one + bit, down = one - bit;
  return fegetround() == how && (up > one) == (how == FE_UPWARD) && (down < one) == (how == FE_DOWNWARD);
}
/* A task that puts the controls back keeps them even if it goes on elsewhere. */
static void rounds(fjob *j) {
  static const int how[] = {FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO};
  j->got = rounds_as((int)j->a);
  for (int i = 0; i < 8; i++) {
    int mine = how[i & 3];
    IS(fesetround(mine), 0);
    IS(fegetround(), mine);
    IS(fesetround((int)j->a), 0);
    IS(pion_aio_check(j->io), 0);
    j->got &= rounds_as((int)j->a);
    IS(pion_aio_sleep(j->io, i & 1), 0);
    j->got &= rounds_as((int)j->a);
  }
}
int32_t pion_aio_test_guest_fp(void);
/* A task that never waits can pass its stack straight to the next one. Make their controls differ
 * even if the two guests happen to run one after the other. */
static void rounds_briefly(fjob *j) {
  j->got = rounds_as((int)j->a);
  if (g_cores > 1) {
    IS(fesetround(FE_TOWARDZERO), 0);
    CHECK(pion_aio_test_guest_fp());
  }
}
static void *rounding_group(void *p) {
  enum { N = 96 };
  fjob *of = p, j[N];
  IS(fesetround((int)of->a), 0);
  IS(pion_aio_group_enter(of->io), 0);
  for (int i = 0; i < N; i++) {
    j[i] = (fjob){.f = i & 1 ? rounds_briefly : rounds, .io = of->io, .a = of->a};
    fgo(&j[i]);
  }
  pion_aio_group_exit();
  CHECK(rounds_as((int)of->a));
  for (int i = 0; i < N; i++) IS(j[i].got, 1);
  return NULL;
}
static void outside_rounds(void *p) {
  fjob *j = p;
  j->got += rounds_as((int)j->a);
}
static void forgets(fjob *j) {
  volatile double one = 1.0, zero = 0.0, inf;
  j->got = !fesetround(FE_DOWNWARD) && rounds_as(FE_DOWNWARD);
  inf = one / zero; /* some `fesetround` take the flags away */
  j->got &= inf > one;
  if (j->a) j->got &= !pion_aio_sleep(j->io, 1) && rounds_as(FE_UPWARD);
}
static void after_forgetful(fjob *j) {
  fjob *first = (fjob *)(uintptr_t)j->a;
  j->got = first->got && !pion_aio_sleep(j->io, 1) && rounds_as(FE_UPWARD);
}
void pion_aio_test_fp_unsaid(void);
static void test_fiber_rounding(int64_t io) {
  fenv_t was;
  IS(fegetenv(&was), 0);
  fjob up = {.io = io, .a = FE_UPWARD}, down = {.io = io, .a = FE_DOWNWARD};
  if (g_cores > 1) { /* Two guests share the same workers, also for tasks that change threads. */
    pthread_t t;
    int64_t before = pion_aio_test_moved();
    pion_aio_test_move_all(1);
    CHECK(!pthread_create(&t, NULL, rounding_group, &down));
    rounding_group(&up);
    CHECK(!pthread_join(t, NULL));
    pion_aio_test_move_all(0);
    CHECK(pion_aio_test_moved() > before);
    IS(fesetenv(&was), 0);
    return;
  }
  IS(fesetround(FE_UPWARD), 0);
  FILE *out = tmpfile();
  CHECK(out);
  pion_aio_test_log = out;
  /* Inexact arithmetic changes an exception flag, never a control. */
  IS(feclearexcept(FE_ALL_EXCEPT), 0);
  IS(pion_aio_group_enter(io), 0);
  volatile double one = 1.0, three = 3.0, third = one / three;
  CHECK(third > 0 && fetestexcept(FE_INEXACT));
  pion_aio_group_exit();
  IS(ftell(out), 0);
  /* One forgets and waits, one forgets and the next task waits, one leaves without a wait at all. */
  fjob bad[3], next = {.f = after_forgetful, .io = io, .a = (int64_t)(uintptr_t)&bad[1]};
  pion_aio_test_fp_unsaid();
  for (int i = 0; i < 3; i++) {
    IS(feclearexcept(FE_DIVBYZERO), 0);
    IS(pion_aio_group_enter(io), 0);
    volatile double zero = 0.0, inf = one / zero;
    CHECK(inf > one && fetestexcept(FE_DIVBYZERO));
    bad[i] = (fjob){.f = forgets, .io = io, .a = i == 0};
    fgo(&bad[i]);
    if (i == 1) fgo(&next);
    pion_aio_group_exit();
    CHECK(fetestexcept(FE_DIVBYZERO)); /* correcting the controls leaves the flags alone */
    CHECK(rounds_as(FE_UPWARD));
    IS(bad[i].got, 1);
  }
  IS(next.got, 1);
  char line[256];
  rewind(out);
  CHECK(fgets(line, sizeof line, out) && strstr(line, "a task changed the floating-point controls"));
  CHECK(!fgets(line, sizeof line, out)); /* said once, corrected three times */
  pion_aio_test_log = NULL;
  fclose(out);
  rounding_group(&up);
  /* A thread kept for io.blocking has to change rounding with its caller. */
  for (int i = 0; i < 2; i++) {
    fjob *j = i ? &up : &down;
    void *cell = j;
    IS(fesetround((int)j->a), 0);
    IS(pion_aio_group_enter(io), 0);
    for (int k = 0; k < 100; k++) pion_aio_blocking((void *)(uintptr_t)outside_rounds, &cell);
    pion_aio_group_exit();
    IS(j->got, 100);
  }
  IS(fesetenv(&was), 0);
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
  chan *c = CHAN(1);
  int raw;
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), quiet = pair(io, l, &raw);
  for (int round = 0; round < 2; round++) { /* once with a single one ahead, so that a pair falls on the end */
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < N; i++) { j[i] = (fjob){.f = i || !round ? limited : idle_once, .io = io, .a = i % 3 ? quiet : 0, .in = c}; fgo(&j[i]); }
    pion_aio_group_exit();
    for (int i = round; i < N; i++) IS(j[i].got, PION_AIO_E_TIMED_OUT);
  }
  hang_up(raw);
  pion_aio_close(io, quiet);
  pion_aio_close(io, l);
  pion_rc_dec(c);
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
/* Times of all kinds in a mess: some pass, some are left early, from anywhere among the others, some are canceled. */
static int64_t g_quiet_door;
static _Atomic int g_through;
static void times(fjob *j) {
  unsigned x = (unsigned)j->nth * 2654435761u + 1;
  char p[4];
  int64_t v;
  for (int i = 0; i < 25; i++) {
    x ^= x << 13, x ^= x >> 17, x ^= x << 5;
    int32_t ms = (int32_t)(x >> 8) % 12 + 1;
    int64_t from = now_us();
    int over = 1;
    switch (x % 5) {
      case 0: IS(pion_aio_sleep(j->io, ms), 0); break;
      case 1: IS(pion_aio_recv(j->io, j->a, p, 4, ms), PION_AIO_E_TIMED_OUT); break;
      case 2: IS(pion_aio_accept(j->io, g_quiet_door, ms), PION_AIO_E_TIMED_OUT); break;
      case 3: over = __wrap_pion_chan_recv_timeout(j->in, ms, &v) < 0; break;
      default: over = 0; __wrap_pion_chan_try_send(j->in, i);
    }
    int64_t took = (now_us() - from) / 1000;
    if (over) CHECK(took >= ms);
    CHECK(took < 60000);
  }
  atomic_fetch_add(&g_through, 1);
  j->got = pion_aio_recv(j->io, j->a, p, 4, j->nth % 3 ? 5 : 100000);
}
static void test_fiber_times(int64_t io) {
  enum { N = 300 };
  static fjob j[N];
  chan *c = CHAN(3);
  int raw;
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), quiet = pair(io, l, &raw);
  g_quiet_door = l;
  atomic_store(&g_through, 0);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < N; i++) { j[i] = (fjob){.f = times, .io = io, .a = quiet, .in = c, .nth = i}; fgo(&j[i]); }
  while (atomic_load(&g_through) < N) IS(pion_aio_sleep(io, 1), 0);
  for (int i = 0; i < N; i += 3) {
    IS(j[i].got, 0);
    pion_aio_task_cancel(j[i].id);
  }
  pion_aio_group_exit();
  for (int i = 0; i < N; i++) IS(j[i].got, i % 3 ? PION_AIO_E_TIMED_OUT : PION_AIO_E_CANCELED);
  hang_up(raw);
  pion_aio_close(io, quiet);
  pion_aio_close(io, l);
  pion_rc_dec(c);
}
/* A time is over also while others always have something to do. */
static _Atomic int g_time_over;
static void goes_round(fjob *j) {
  int64_t from = now_us();
  while (!atomic_load(&g_time_over)) { IS(pion_aio_sleep(j->io, 0), 0); CHECK((now_us() - from) / 1000 < 10000); }
}
static void test_fiber_time_among_busy(int64_t io) {
  static fjob j[200];
  char p[4];
  int raw;
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), quiet = pair(io, l, &raw);
  atomic_store(&g_time_over, 0);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 200; i++) { j[i] = (fjob){.f = goes_round, .io = io}; fgo(&j[i]); }
  IS(pion_aio_sleep(io, 5), 0);
  IS(pion_aio_recv(io, quiet, p, 4, 5), PION_AIO_E_TIMED_OUT);
  atomic_store(&g_time_over, 1);
  pion_aio_group_exit();
  hang_up(raw);
  pion_aio_close(io, quiet);
  pion_aio_close(io, l);
}
/* `n` connections on which something always lies ready. Whoever reads there is told so by the kernel each time, and only then
 * are there crews, whoever else goes on. Half of it was eaten: then so much comes again, since where a byte costs one system
 * call a quick machine takes more than all of it in the 0.1 s of a test. */
enum { A_LOT = 100000 };
static struct { int64_t l, a[16]; int n, raw[16]; _Atomic int over, eaten[16]; } g_fed;
static void lays_down(int i, int n) {
  static char much[A_LOT];
  CHECK(put(g_fed.raw[i], much, n) == n);
}
static void feed_on(int64_t io, int n) {
  g_fed.l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  g_fed.n = n;
  atomic_store(&g_fed.over, 0);
  for (int i = 0; i < n; i++) { g_fed.a[i] = pair(io, g_fed.l, &g_fed.raw[i]); atomic_store(&g_fed.eaten[i], 0); lays_down(i, A_LOT); }
}
static void feed_off(int64_t io) {
  for (int i = 0; i < g_fed.n; i++) { pion_aio_close(io, g_fed.a[i]); hang_up(g_fed.raw[i]); }
  pion_aio_close(io, g_fed.l);
}
static void eats_one(int64_t io, int i) {
  char x;
  IS(pion_aio_recv(io, g_fed.a[i], &x, 1, 20000), 1);
  if ((atomic_fetch_add(&g_fed.eaten[i], 1) + 1) % (A_LOT / 2) == 0) lays_down(i, A_LOT / 2);
}
static void is_fed(fjob *j) { while (!atomic_load(&g_fed.over)) eats_one(j->io, 0); }
/* While one computes the time of another passes, which slept (`a` is 0) or would have received something: with crews that one has
 * waited since then, not only since the thread saw it. */
static void computes_long(fjob *j) {
  j->got = pion_aio_sleep(j->io, 1); /* the other one waits by then */
  for (int64_t until = now_us() + 40000; now_us() < until;) {}
  IS(pion_aio_sleep(j->io, 1), 0);
  atomic_store(&g_fed.over, 1);
}
static void waits_shortly(fjob *j) {
  char x;
  j->got = j->a ? pion_aio_recv(j->io, j->a, &x, 1, 5) : pion_aio_sleep(j->io, 5);
}
static void test_fiber_overdue(int64_t io) {
  int raw;
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), quiet = pair(io, l, &raw);
  feed_on(io, 1);
  pion_aio_test_turns(1, 1, 0); /* one is a crew, and far from its last turn as soon as another one had one */
  for (int k = 0; k < 2; k++) {
    int64_t late = 0;
    for (int i = 0; late < 30000000; i++) { /* on a busy machine the time may have passed before it computes */
      SAY_WHY(i == 100, "it was late by %lld ns, not by 30 ms\n", (long long)late);
      /* Two are fed: without a ring one would never have to wait, and so never be there when the kernel is asked. */
      fjob j[4] = {{.f = waits_shortly, .io = io, .a = k ? quiet : 0}, {.f = computes_long, .io = io}, {.f = is_fed, .io = io}, {.f = is_fed, .io = io}};
      atomic_store(&g_fed.over, 0);
      pion_aio_test_overdue();
      IS(pion_aio_group_enter(io), 0);
      for (int n = 0; n < 4; n++) fgo(&j[n]);
      pion_aio_group_exit();
      late = pion_aio_test_overdue();
      IS(j[0].got, k ? PION_AIO_E_TIMED_OUT : 0);
      IS(j[1].got, 0);
    }
  }
  pion_aio_test_turns(0, 0, 0);
  feed_off(io);
  hang_up(raw);
  pion_aio_close(io, quiet);
  pion_aio_close(io, l);
}
/* ---- What comes while others go on ----
 * Some tasks always have something to do, so the thread never sleeps: what comes for those that wait has to be looked for. How
 * late it is seen is counted in rounds of the busy ones, from the moment it was there. */
enum { COMING = 80, FEW = 16 /* places in a small ring */, SHORTLY = 12 /* ms: until then all wait */ };
static struct {
  const char *what;
  int all, busy, looks, before, bytes; /* so many wait, others go on, may it take, rounds of all until they wait, and so much comes for each */
  int came, over, late, rounds, from;
  int64_t at;
  _Atomic int go, there;
  int64_t cancel; /* this task */
  int64_t c[COMING];
  pthread_t by;
} g_look;
static void goes_on(fjob *j) {
  while (!g_look.over) {
    g_look.rounds++;
    if (!g_look.from && g_look.at && now_us() >= g_look.at) g_look.from = g_look.rounds;
    if (g_look.from && g_look.rounds - g_look.from > 20000) { /* nobody looks */
      fprintf(stderr, "%s, %d busy: %d of %d never seen\n", g_look.what, g_look.busy, g_look.all - g_look.came, g_look.all);
      g_look.late = g_look.over = 1;
    }
    IS(pion_aio_check(j->io), 0);
  }
}
/* A look each 32 rounds, which finds 20 at least of many (Linux 6.13 and later; the rest shows), and then the others have their turn
 * first. With 32 and more that can go on the next one may be put off, for twice as many rounds as were told of last, yet
 * only once the kernel was asked: that is each time where it does not show when it is worth it, and for a batch. For each byte
 * a task stands in line once. */
static void has_come(int batch) {
  int took = g_look.from ? g_look.rounds - g_look.from : 0, looks = g_look.looks + g_look.came / 20;
  int32_t shown, many = g_look.busy >= 32;
  pion_aio_test_asks(&shown);
  int most = (many && (!shown || batch || g_look.all > 1) ? 64 : 32) * looks + g_look.bytes * g_look.busy + (many ? 2 * g_look.all : 0) + 8;
  if (took > most && !g_look.late++) fprintf(stderr, "%s, %d busy: number %d of %d after %d rounds, not %d\n", g_look.what, g_look.busy, g_look.came, g_look.all, took, most);
  if (++g_look.came == g_look.all) g_look.over = 1;
}
static void by_net(fjob *j) {
  char x;
  IS(pion_aio_recv(j->io, j->a, &x, 1, 20000), 1);
  has_come(0);
}
static void by_net_twice(fjob *j) { /* the kernel is asked for the second one while the others go on, even if that is a single one */
  char x;
  IS(pion_aio_recv(j->io, j->a, &x, 1, 20000), 1);
  if (UNSHOWN) g_look.at = now_us() + 11, g_look.from = 0; /* it was asked just now, and rests again (`REST`) */
  by_net(j);
}
#ifndef _WIN32 /* there another thread waits for it, and nobody knows when that one gets its turn */
static void by_batch(fjob *j) { /* a ring of its own, for which the thread waits in the other one */
  int64_t b = pion_aio_batch_open(j->io, 4, 64);
  pion_aio_done d;
  CHECK(b > 0 && pion_aio_batch_submit(b, PION_AIO_RECV, j->a, buf_of(b), 0, -1, 0, 0) > 0);
  IS(pion_aio_batch_wait(b, &d, 1, 20000), 1);
  has_come(1);
  pion_aio_batch_close(b);
}
#else
#define by_batch NULL
#endif
static void by_thread(fjob *j) {
  int64_t v;
  IS(__wrap_pion_chan_recv(j->in, &v), 1);
  has_come(0);
}
static void by_time(fjob *j) { IS(pion_aio_sleep(j->io, 3), 0); has_come(0); }
static void by_cancel(fjob *j) { IS(pion_aio_sleep(j->io, 20000), PION_AIO_E_CANCELED); has_come(0); }
static void by_limit(fjob *j) {
  char x;
  IS(pion_aio_recv(j->io, j->a, &x, 1, SHORTLY), PION_AIO_E_TIMED_OUT);
  has_come(0);
}
static void *brings_there(void *p) {
  fjob *j = p;
  const int *raw = (const int *)(uintptr_t)j->a;
  UNTIL(atomic_load(&g_look.go));
  if (j->in) IS(__wrap_pion_chan_send(j->in, 1), 1);
  if (g_look.cancel) pion_aio_task_cancel(g_look.cancel);
  if (raw) put_there(raw, g_look.c, g_look.all, "xx", g_look.bytes);
  atomic_store(&g_look.there, 1);
  return NULL;
}
/* All of it is there at once, and this thread was not in the kernel meanwhile, which hears of more then. */
static void lets_come(fjob *j) {
  for (int i = 0; i < g_look.before; i++) { /* by then all wait, and the kernel knows */
    if (!j->limit && i == g_look.before - 40) CHECK(!pthread_create(&g_look.by, NULL, brings_there, j)); /* it turns until its time comes */
    IS(pion_aio_check(j->io), 0);
  }
  if (j->limit) {
    g_look.at = now_us() + j->limit * 1000;
    while (g_look.all > 1 && now_us() <= g_look.at) {}
  } else {
    atomic_store(&g_look.go, 1);
    while (!atomic_load(&g_look.there)) {}
    g_look.at = now_us() + (UNSHOWN && j->a ? 11 : 0); /* `REST`: it may have been asked just before */
  }
}
static void test_fiber_looked_for(int64_t io) {
  static int raw[COMING];
  static fjob j[1 + COMING + 200];
  int64_t c[COMING], l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  for (int i = 0; i < COMING; i++) c[i] = pair(io, l, &raw[i]);
  static const struct { const char *what; void (*f)(fjob *); int all, looks, limit, room; } ways[] = {
      {"from the net", by_net, 1, 1, 0, 0}, {"much from the net", by_net, COMING, 2, 0, 0}, {"twice from the net", by_net_twice, 1, 2, 0, 0},
      {"much twice from the net", by_net_twice, COMING, 4, 0, 0},
#ifndef _WIN32
      {"from the net in a batch", by_batch, 1, 2, 0, 0},
#endif
      {"from a thread", by_thread, 1, 1, 0, 0}, {"a cancel", by_cancel, 1, 1, 0, 0}, {"a time", by_time, 1, 1, 3, 0}, {"a limit", by_limit, 1, 2, SHORTLY, 0},
      /* Two answers for each, and the kernel keeps for itself what has no place. */
      {"more limits than places", by_limit, COMING, 4 + 2 * COMING / FEW, SHORTLY, FEW}};
  static const int busy[] = {0, 1, 2, 40, 200}; /* not the last one with a sanitizer: it takes longer than all others */
  pion_aio_test_turns(0, 1 << 30, 0); /* one by one: a crew of those that are busy would go on for a while */
  /* What takes no time comes now and then between two looks. */
  for (size_t w = 0; w < sizeof ways / sizeof *ways; w++) for (int k = 0; k < TIMES(5, 4); k++) for (int at = 0; at < (ways[w].limit ? 1 : TIMES(3, 1)); at++) {
    int n = ways[w].all;
    chan *in = CHAN(1);
    memset(&g_look, 0, sizeof g_look);
    memcpy(g_look.c, c, sizeof c);
    g_look.what = ways[w].what, g_look.all = n, g_look.busy = busy[k], g_look.looks = ways[w].looks, g_look.before = 200 + 5 * at, g_look.bytes = 1 + (ways[w].f == by_net_twice);
    pion_aio_test_small_ring(ways[w].room);
    IS(pion_aio_group_enter(io), 0);
    j[0] = (fjob){.f = lets_come, .io = io, .a = ways[w].f == by_net || ways[w].f == by_net_twice || ways[w].f == by_batch ? (int64_t)(uintptr_t)raw : 0, .in = ways[w].f == by_thread ? in : NULL, .limit = ways[w].limit};
    for (int i = 0; i < n; i++) { j[i + 1] = (fjob){.f = ways[w].f, .io = io, .a = c[i], .in = in}; fgo(&j[i + 1]); }
    if (ways[w].f == by_cancel) g_look.cancel = j[1].id;
    for (int i = 0; i < busy[k]; i++) { j[n + 1 + i] = (fjob){.f = goes_on, .io = io}; fgo(&j[n + 1 + i]); }
    fgo(&j[0]);
    pion_aio_group_exit();
    pion_aio_test_small_ring(0);
    IS(g_look.came, n);
    IS(g_look.late, 0);
    if (!ways[w].limit) CHECK(!pthread_join(g_look.by, NULL));
    pion_rc_dec(in);
  }
  pion_aio_test_turns(0, 0, 0);
  for (int i = 0; i < COMING; i++) { hang_up(raw[i]); pion_aio_close(io, c[i]); }
  pion_aio_close(io, l);
}
/* With nothing to hand over and nothing to be told of nobody asks the kernel, where that shows it. */
enum { TOSSES = TIMES(50000, 10000) };
static void tosses(fjob *j) {
  for (int64_t i = 0, v; i < TOSSES; i++) {
    if (j->a) IS(__wrap_pion_chan_send(j->out, i), 1);
    IS(__wrap_pion_chan_recv(j->in, &v), 1);
    if (!j->a) IS(__wrap_pion_chan_send(j->out, v), 1);
  }
  j->got = 1;
}
static void hears_one(fjob *j) { char c; j->got = pion_aio_recv(j->io, j->a, &c, 1, 60000); }
/* `waits`: a task waits for a connection all the while. */
static void test_fiber_quiet(int64_t io, int old, int waits) {
  chan *a = CHAN(1), *b = CHAN(1);
  int raw;
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), c = pair(io, l, &raw);
  fjob before[2] = {{.f = waits_batch, .io = io, .a = c}, {.f = says, .io = io, .a = raw}}; /* it asks for a batch, and only then */
  fjob all_the_while = {.f = hears_one, .io = io, .a = c};
  fjob j[2] = {{.f = tosses, .io = io, .a = 1, .in = a, .out = b}, {.f = tosses, .io = io, .in = b, .out = a}};
  int32_t shown;
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) fgo(&before[i]);
  while (!before[0].got) IS(pion_aio_sleep(io, 1), 0);
  if (waits) fgo(&all_the_while);
  IS(pion_aio_sleep(io, 1), 0);
  for (int i = 0; i < 2; i++) fgo(&j[i]);
  int32_t asks = pion_aio_test_asks(&shown), switches = pion_aio_test_switches();
  int64_t took = now_us();
  while (!j[0].got || !j[1].got) IS(pion_aio_check(io), 0);
  took = now_us() - took;
  asks = pion_aio_test_asks(&shown) - asks;
  switches = pion_aio_test_switches() - switches;
  int32_t sleeps = 0;
  for (int i = 0; i < 100 && !sleeps; i++) { /* none, if the thread loses its turn on the way there until the time is over */
    sleeps = -pion_aio_test_asks(&shown);
    IS(pion_aio_sleep(io, 1), 0);
    sleeps += pion_aio_test_asks(&shown);
  }
  if (sleeps < 1 || sleeps > 10) { fprintf(stderr, "a sleep of 1 ms asked %d times\n", sleeps); CHECK(0); } /* in the kernel, and does not go round */
  if (waits) CHECK(put(raw, "x", 1) == 1);
  pion_aio_group_exit();
  IS(all_the_while.got, waits);
  CHECK(switches >= 2 * TOSSES);
  /* An epoll set or a kqueue does not show it, so while somebody waits for what it tells it is asked once in 10 us (`REST`). */
  if (UNSHOWN && waits ? !asks || asks > took / 10 + 10 : UNSHOWN || shown ? asks > 10 : asks < switches / 64) {
    fprintf(stderr, "asked %d times in %d switches, which took %lld us\n", asks, switches, (long long)took);
    CHECK(0);
  }
#ifdef __linux__ /* IORING_SETUP_SINGLE_ISSUER, _DEFER_TASKRUN and _TASKRUN_FLAG: Linux 6.1 */
  struct io_uring_params p = {.flags = 1U << 12 | 1U << 13 | 1U << 9};
  int fd = (int)syscall(__NR_io_uring_setup, 4, &p);
  if (fd >= 0) close(fd);
  IS(shown, !old && !g_ringless && fd >= 0);
#else
  (void)old;
#endif
  hang_up(raw);
  pion_aio_close(io, c);
  pion_aio_close(io, l);
  pion_rc_dec(a);
  pion_rc_dec(b);
}
/* Many that always have something, and one quiet one that gets something behind all of them: how often the others go first. */
static _Atomic int g_eaten, g_before;
static int g_peer;
static void eats(fjob *j) {
  char x;
  for (int i = 0; i < 600 && atomic_load(&g_before) < 0; i++) { /* whoever comes after the quiet one tells nothing */
    IS(pion_aio_recv(j->io, j->a, &x, 1, 20000), 1);
    if (atomic_fetch_add(&g_eaten, 1) == 100) {
      CHECK(put(g_peer, "x", 1) == 1);
      is_through(g_peer);
    }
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
/* So many of `n` small writes were done at once, when each is as slow as that (`pion_aio_test_at_once`). */
static int at_once(int64_t io, int64_t f, int n, int32_t slow, int32_t waited) {
  pion_aio_test_at_once(slow, waited);
  for (int i = 0; i < n; i++) IS(pion_aio_write_at(io, f, 0, "12345678", 8), 0);
  return pion_aio_test_at_once(0, 0);
}
#ifdef __linux__
extern _Atomic int32_t pion_aio_test_no_preadv2;
#endif
static void test_fiber_files(int64_t io) {
  static char big[1 << 20];
#ifdef _WIN32
  char p[8], path[sizeof g_path + 8];
  snprintf(path, sizeof path, "%s.small", g_path);
  FILE *made = fopen(path, "w");
  CHECK(made && !fclose(made));
#else
  char p[8], path[] = "/var/tmp/aio-fiber-XXXXXX";
  int fd = mkstemp(path);
  CHECK(fd >= 0 && !close(fd));
#endif
  int64_t f = pion_aio_open_file(io, path, (int32_t)strlen(path), 0, 1);
  CHECK(f > 0);
  IS(pion_aio_group_enter(io), 0);
  fjob j = {.f = ticks, .io = io};
  atomic_store(&g_ticks, 0);
  fgo(&j);
  pion_aio_test_at_once(0, -1); /* however long one takes, it is not said to have waited: while others write, some do */
  for (int i = 0; i < 100; i++) IS(pion_aio_write_at(io, f, i * 8, "12345678", 8), 0);
  for (int i = 0; i < 100; i++) { IS(pion_aio_read_at(io, f, i * 8, p, 8), 8); CHECK(!memcmp(p, "12345678", 8)); }
  IS(pion_aio_test_at_once(0, -1), 200);
  CHECK(atomic_load(&g_ticks) > 0);
#ifdef __linux__ /* the same on a kernel that has no call to ask whether something lies in memory */
  atomic_store(&pion_aio_test_no_preadv2, 1);
  for (int i = 0; i < 100; i++) { IS(pion_aio_read_at(io, f, i * 8, p, 8), 8); CHECK(!memcmp(p, "12345678", 8)); }
  atomic_store(&pion_aio_test_no_preadv2, 0);
  IS(pion_aio_test_at_once(0, -1), 100);
#endif
  IS(pion_aio_read_at(io, f, 796, p, 8), 4); /* the end of the file */
  IS(pion_aio_read_at(io, f, 900, p, 8), 0);
  IS(pion_aio_test_at_once(0, 0), 3); /* what was short is asked once more */
  IS(pion_aio_write_at(io, f, 0, big, sizeof big), 0); /* no small one */
  IS(pion_aio_sync(io, f), 0); /* never at once: it waits for the disk */
  IS(pion_aio_test_at_once(0, 0), 0);
  IS(at_once(io, f, 20, 30, 1), 2); /* after a long one the next is watched, and since that waited the ring has them for 3 s */
  IS(at_once(io, f, 20, 2, -1), 20); /* as long, and worked */
  /* What the system says of the two. A machine with too much to do blurs it, so right once is enough. */
  int n = 0;
  for (int round = 0; round < 50 && n != 2; round++) n = at_once(io, f, 5, 30, 0);
  IS(n, 2);
  n = 0;
  for (int round = 0; round < 50 && n != 20; round++) n = at_once(io, f, 20, -1, 0);
  IS(n, 20);
  pion_aio_group_exit();
  pion_aio_close(io, f);
  unlink(path);
}
/* Several that wait for the same, and only one is told of each client. */
static void takes_client(fjob *j) {
  int64_t c = pion_aio_accept(j->io, j->a, 20000);
  CHECK(c > 0);
  pion_aio_close(j->io, c);
}
static void test_fiber_same(int64_t io) {
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  fjob j[3];
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 3; i++) { j[i] = (fjob){.f = takes_client, .io = io, .a = l}; fgo(&j[i]); }
  for (int i = 0; i < 3; i++) {
    IS(pion_aio_sleep(io, 5), 0);
    hang_up(raw_to(pion_aio_port(io, l)));
  }
  pion_aio_group_exit();
  pion_aio_close(io, l);
}
/* So long has this thread worked. On Windows `GetThreadTimes` tells it in steps of 15.6 ms; where the system counts the
 * thread's cycles, they tell more. */
static int64_t worked_us(void) {
#ifdef _WIN32
  static _Atomic uint64_t in_ms; /* so many cycles, the same for all threads */
  ULONG64 mine = 0;
  if (QueryThreadCycleTime(GetCurrentThread(), &mine) && mine) {
    uint64_t n = atomic_load(&in_ms);
    if (!n) {
      int64_t us = now_us();
      uint64_t from = __builtin_ia32_rdtsc();
      Sleep(20);
      uint64_t found = (__builtin_ia32_rdtsc() - from) * 1000 / (uint64_t)(now_us() - us);
      if (atomic_compare_exchange_strong(&in_ms, &n, found)) n = found;
    }
    return (int64_t)((double)mine * 1000 / (double)n);
  }
  ULARGE_INTEGER in[2];
  FILETIME since, ended, of[2];
  CHECK(GetThreadTimes(GetCurrentThread(), &since, &ended, &of[0], &of[1]));
  memcpy(in, of, sizeof in);
  return (int64_t)((in[0].QuadPart + in[1].QuadPart) / 10);
#else
  struct timespec t;
  CHECK(!clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t));
  return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
#endif
}
/* A little work. By the clock on the wall, which goes on evenly everywhere. */
static void works(int us) { for (int64_t until = now_us() + us; now_us() < until;) {} }
/* What comes for a wait that ended early keeps the thread awake once at most. */
static void test_fiber_left(int64_t io) {
  int raw;
  char x;
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), c = pair(io, l, &raw);
  IS(pion_aio_group_enter(io), 0);
  CHECK(pion_aio_recv(io, c, &x, 1, 5) < 0);
  CHECK(put(raw, "x", 1) == 1);
  int64_t before = worked_us();
  IS(pion_aio_sleep(io, 200), 0);
  CHECK(worked_us() - before < 100000);
  IS(pion_aio_recv(io, c, &x, 1, 20000), 1);
  pion_aio_group_exit();
  pion_aio_close(io, c);
  pion_aio_close(io, l);
  hang_up(raw);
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
  pion_aio_test_turns(0, 1 << 30, 0); /* one by one */
  g_peer = raw[hot];
  atomic_store(&g_eaten, 0);
  atomic_store(&g_before, -1);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j[hot]);
  for (int i = 0; i < hot; i++) fgo(&j[i]);
  pion_aio_group_exit();
  pion_aio_test_turns(0, 0, 0);
  if (getenv("SHOW")) fprintf(stderr, "%d hot: %d before\n", hot, atomic_load(&g_before));
  for (int i = 0; i <= hot; i++) { pion_aio_close(io, j[i].a); hang_up(raw[i]); }
  pion_aio_close(io, l);
#ifdef __linux__
  int most = g_ringless ? 6 * hot : hot; /* with a ring whoever had to wait goes in front of those that were done at once */
#else
  int most = 6 * hot;
#endif
  CHECK(atomic_load(&g_before) >= 0 && atomic_load(&g_before) <= most);
}
/* Starts `all`, the first `n` of which sleep for `g_nap` ms, and lets nobody go on until the time of these is over for `late` ms.
 * On a slow machine the first may be awake before the last one sleeps: then once more, for longer. */
static int g_nap;
static _Atomic int g_asleep;
static int64_t g_since;
static int32_t naps_for(fjob *j) {
  atomic_fetch_add(&g_asleep, 1);
  return pion_aio_sleep(j->io, g_nap);
}
static void nap_together(int64_t io, fjob *j, int all, int n, int late) {
  int soon = 1;
  for (g_nap = 5; soon; g_nap *= 4) {
    atomic_store(&g_eaten, 0);
    atomic_store(&g_asleep, 0);
    int64_t since = now_us();
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < all; i++) fgo(&j[i]);
    while (atomic_load(&g_asleep) < n) IS(pion_aio_check(io), 0);
    IS(pion_aio_check(io), 0); /* the first sleep of each begins with a turn for the others */
    soon = now_us() - since >= g_nap * 1000;
    usleep((unsigned)(g_nap + late) * 1000);
    g_since = pion_aio_test_switches();
    pion_aio_group_exit();
  }
}
/* Many whose time is over at once, and one for whom something comes as the first of them goes on: how often they go first. */
static void rises(fjob *j) {
  char x = 'x';
  if (j->nth < 0) {
    IS(pion_aio_recv(j->io, j->a, &x, 1, 20000), 1);
    atomic_store(&g_before, atomic_load(&g_eaten));
    return;
  }
  IS(naps_for(j), 0);
  if (!atomic_fetch_add(&g_eaten, 1)) {
    CHECK(put(g_peer, "x", 1) == 1);
    is_through(g_peer);
  }
  IS(pion_aio_send(j->io, j->a, &x, 1, 20000), 0); /* as an answer: over at once, and yet the ring tells of it like of any other */
  atomic_fetch_add(&g_eaten, 1);
}
static void test_fiber_fair_times(int64_t io) {
  enum { MANY = 300 };
  static fjob j[MANY + 1];
  static int raw[MANY + 1];
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  for (int i = 0; i <= MANY; i++) j[i] = (fjob){.f = rises, .io = io, .a = pair(io, l, &raw[i]), .nth = i < MANY ? i : -1};
  g_peer = raw[MANY];
  pion_aio_test_late(INT64_C(60000000000)); /* a machine with too much to do makes all of them that late by itself */
  nap_together(io, j, MANY + 1, MANY, 2);
  pion_aio_test_late(0);
  if (getenv("SHOW")) fprintf(stderr, "%d at once: %d before\n", MANY, atomic_load(&g_before));
  for (int i = 0; i <= MANY; i++) { pion_aio_close(io, j[i].a); hang_up(raw[i]); }
  pion_aio_close(io, l);
  CHECK(atomic_load(&g_before) <= MANY / 2);
}
/* Many whose time was over long ago, among others that always can go on, so that the ring is asked seldom: how many turns there
 * are until the last of them had its own. If only some went on with each question, that would be twelve for each. */
static void eats_on(fjob *j) {
  char x;
  while (atomic_load(&g_eaten) < j->nth) IS(pion_aio_recv(j->io, j->a, &x, 1, 20000), 1);
}
static void turns_on(fjob *j) {
  while (atomic_load(&g_eaten) < j->nth) IS(pion_aio_check(j->io), 0);
}
static void rises_late(fjob *j) {
  IS(naps_for(j), 0);
  if (atomic_fetch_add(&g_eaten, 1) + 1 == j->nth) atomic_store(&g_before, (int)(pion_aio_test_switches() - g_since));
}
static void test_fiber_fair_late(int64_t io) {
  enum { MANY = 300, HOT = 100, BUSY = 40 };
  static char much[2000];
  static fjob j[MANY + HOT + BUSY];
  static int raw[HOT];
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  for (int i = 0; i < MANY + HOT + BUSY; i++) j[i] = (fjob){.f = i < MANY ? rises_late : i < MANY + HOT ? eats_on : turns_on, .io = io, .nth = MANY};
  for (int i = 0; i < HOT; i++) {
    j[MANY + i].a = pair(io, l, &raw[i]);
    CHECK(put(raw[i], much, sizeof much) == sizeof much);
  }
  nap_together(io, j, MANY + HOT + BUSY, MANY, 100);
  if (getenv("SHOW")) fprintf(stderr, "%d late: %d turns until the last\n", MANY, atomic_load(&g_before));
  for (int i = 0; i < HOT; i++) { pion_aio_close(io, j[MANY + i].a); hang_up(raw[i]); }
  pion_aio_close(io, l);
  CHECK(atomic_load(&g_before) <= 4 * MANY);
}
/* A crowd that never stops: for each of `CROWDED` tasks something always lies ready. All of this is on one thread, and its time
 * goes by its turns, `tick` for each (`pion_aio_test_tick`): so a slow machine or a busy one finds the same. Without a tool it
 * also goes by the system's clock (`tick` 0), and then what counts is how long the thread itself worked. */
#define CROWDED 300
enum { LAID = 20000 }; /* so many bytes lie there for each */
static struct {
  int64_t end, asked, late, hog, round; /* us */
  int turns, left, last[CROWDED], gap, older, kind, tick, fd, stay; /* `left`: so many had no turn yet; `stay`: a crew had so many */
  int32_t peer;
  int raw[CROWDED], ate[CROWDED]; /* where more comes from, and how much each had */
} g_rush;
static chan *g_talk[1000];
static void lays_out(int fd, int n) {
  static char p[LAID];
  CHECK(put(fd, p, (size_t)n) == n);
}
static int64_t rush_us(void) { return g_rush.tick ? pion_aio_test_now(0) / 1000 : worked_us(); }
/* What each of them does all the time: something new comes for it (`EATS`), which it answers (`ANSWERS`), or half of them sleep for
 * 1 ms behind that and the other half eats (`THINKS`). Those that sleep would be no crowd by themselves, since without crews only a
 * few of those whose time is over go into line at a time (`timer_turn`). The kernel has nothing for the others: they compute for a
 * little and let everybody go (`COMPUTES`), or two of them send each other messages. These have no vote for crews, so the other half
 * computes (`TALKS`), or eats (`HALVES`). Those that compute or talk have no crews until the kernel tells of something, for
 * whomever, and `round` after that the last one. */
enum { EATS, ANSWERS, THINKS, HALVES, COMPUTES, TALKS };
static int rush(fjob *j) {
  char x;
  int64_t v;
  if ((g_rush.kind == TALKS || g_rush.kind == HALVES) && !(j->nth & 2)) return __wrap_pion_chan_send(g_talk[j->nth ^ 1], 1) == 1 && __wrap_pion_chan_recv(g_talk[j->nth], &v) == 1;
  if (g_rush.kind >= COMPUTES) {
    if (!g_rush.tick) works(2);
    return !pion_aio_check(j->io);
  }
  IS(pion_aio_recv(j->io, j->a, &x, 1, 20000), 1);
  if (!(++g_rush.ate[j->nth] % (LAID / 2))) lays_out(g_rush.raw[j->nth], LAID / 2); /* the few of a crew that do not sleep have all of its turns: one had 42459 */
  if (g_rush.kind == ANSWERS) IS(pion_aio_send(j->io, j->a, &x, 1, 20000), 0);
  if (g_rush.kind == THINKS && j->nth & 2) IS(pion_aio_sleep(j->io, 1), 0);
  return 1;
}
static void is_there(int fd) { /* on macOS a thread of the system's brings it */
  struct pollfd p = {.fd = fd, .events = POLLIN};
  IS(poll(&p, 1, 20000), 1);
}
static int rush_on(int64_t t) { /* with `HALVES` those that eat have only one of some 60 turns */
  return g_rush.turns < TIMES(20000, 10000) * (g_rush.kind == HALVES ? 5 : 1) || t < g_rush.end || g_rush.left || !g_rush.asked;
}
static void rushes(fjob *j) {
  int me = j->nth, began = g_rush.turns; /* one that comes late: who starts them lets the others go first (`AHEAD`) */
  for (int64_t t = rush_us(), now; rush_on(t) && rush(j); t = now) {
    now = rush_us();
    if (now - t > j->got) j->got = now - t;
    int nth = ++g_rush.turns, gap = nth - (g_rush.last[me] ? g_rush.last[me] : began), older = 0;
    if (gap > CROWDED / 2 && nth > 4 * CROWDED && rush_on(now)) { /* it comes from the line, and by now there are crews: few should have waited longer */
      for (int i = 0; i < CROWDED; i++) older += g_rush.last[i] && g_rush.last[i] < g_rush.last[me]; /* 0: what it waits for first may have come just now */
      if (older > g_rush.older) g_rush.older = older;
    }
    if (gap > g_rush.gap) g_rush.gap = gap;
    g_rush.left -= !g_rush.last[me];
    g_rush.last[me] = nth;
    if (nth == 3 * CROWDED && g_rush.hog) {
      if (g_rush.tick) pion_aio_test_now(g_rush.hog * 1000);
      else while (worked_us() < now + g_rush.hog) {}
    }
    if (nth >= 4 * CROWDED * (g_rush.kind == TALKS ? 32 : 1) && !g_rush.left && !g_rush.asked) { /* those that talk have some 32 turns in a row */
      if (g_rush.kind >= COMPUTES) IS(pion_aio_test_stay(), 0);
      CHECK(put(g_rush.peer, "x", 1) == 1);
      if (g_ringless || !takes_at_once()) is_there(g_rush.fd);
      g_rush.asked = rush_us();
      if (g_rush.kind >= COMPUTES && g_rush.tick) g_rush.end = g_rush.asked + g_rush.round * 7 / 4;
    }
    if (g_rush.kind >= COMPUTES && g_rush.tick && !g_rush.stay && g_rush.asked && now > g_rush.asked + g_rush.round * 3 / 2) g_rush.stay = (int)pion_aio_test_stay();
  }
  __wrap_pion_chan_close(g_talk[me ^ 1]);
}
static void comes_once(fjob *j) {
  char x;
  IS(pion_aio_recv(j->io, j->a, &x, 1, 20000), 1);
  g_rush.late = rush_us() - g_rush.asked;
}
/* Back and forth over the border: a hundred connections always have something, and to two hundred others it comes all at once, again and
 * again. While all go on they are far apart (`FAR_APART` is 200 here), and there are crews; the hundred alone are near each other, and
 * there are none. Whoever is in the middle of something when that changes gets each byte, once and in order, and nobody is left behind.
 * The clock goes by turns. */
enum { TIDE_KEPT = 100, TIDE_COMES = 200, TIDE_BYTES = 40, TIDES = TIMES(20, 2), TIDE_TURNS = 8000 /* turns: some laps of all that are in */ };
static struct { int raw[TIDE_KEPT + TIDE_COMES], eaten, over; } g_tide;
static char tide_of(int64_t nth, int i) { return (char)(nth * 7 + i); }
static void tide_comes(int nth, int from, int n) {
  static char p[20000];
  for (int i = 0; i < n; i++) p[i] = tide_of(nth, from + i);
  CHECK(put(g_tide.raw[nth], p, (size_t)n) == n);
}
static void eats_tide(fjob *j) {
  char x;
  int64_t n;
  for (; (n = pion_aio_recv(j->io, j->a, &x, 1, 20000)) == 1 && !g_tide.over; g_tide.eaten += j->nth >= TIDE_KEPT) CHECK(x == tide_of(j->nth, (int)j->got++));
  IS(n, g_tide.over ? n : 1);
}
static void moves_tide(fjob *j) {
  for (int i = 0; i < TIDES; i++) {
    for (int k = TIDE_KEPT; k < TIDE_KEPT + TIDE_COMES; k++) tide_comes(k, i * TIDE_BYTES, TIDE_BYTES);
    pion_aio_test_waits_first();
    while (g_tide.eaten < (i + 1) * TIDE_COMES * TIDE_BYTES) IS(pion_aio_check(j->io), 0);
    CHECK(pion_aio_test_stay() >= 64);
    CHECK(pion_aio_test_waits_first() > 0); /* whose time is over has to stand in line first */
    for (int k = 0; k < 2; k++) { /* the first while is for them to see that they are near again (up to 4 * STAY_MOST with rule 2) */
      int32_t shown, asks = -pion_aio_test_asks(&shown), need = k ? TIDE_TURNS : 4 * TIDE_TURNS;
      pion_aio_test_waits_first();
      for (int32_t at = pion_aio_test_switches(); pion_aio_test_switches() - at < need;) IS(pion_aio_check(j->io), 0);
      asks += pion_aio_test_asks(&shown);
      int64_t stay = pion_aio_test_stay();
      int32_t waits = pion_aio_test_waits_first();
      if (!k) continue;
      IS(stay, 0);
#ifdef __linux__
      if (g_ringless) continue;
      CHECK(asks <= TIDE_TURNS / TIDE_KEPT + 10); /* once for a round of all of them */
      IS(waits, 0); /* what lies there already each has at once */
#else
      (void)asks;
      (void)waits;
#endif
    }
  }
  g_tide.over = 1;
  for (int k = TIDE_KEPT; k < TIDE_KEPT + TIDE_COMES; k++) CHECK(put(g_tide.raw[k], "x", 1) == 1);
}
static void test_fiber_tide(int64_t io) {
  static fjob j[TIDE_KEPT + TIDE_COMES + 1];
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  memset(&g_tide, 0, sizeof g_tide);
  for (int i = 0; i < TIDE_KEPT + TIDE_COMES; i++) {
    j[i] = (fjob){.f = eats_tide, .io = io, .a = pair(io, l, &g_tide.raw[i]), .nth = i};
    if (i < TIDE_KEPT) tide_comes(i, 0, 20000);
  }
  j[TIDE_KEPT + TIDE_COMES] = (fjob){.f = moves_tide, .io = io};
  pion_aio_test_turns(0, 200, 0);
  pion_aio_test_stay();
  pion_aio_test_tick(2000);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i <= TIDE_KEPT + TIDE_COMES; i++) fgo(&j[i]);
  pion_aio_group_exit();
  pion_aio_test_tick(0);
  pion_aio_test_turns(0, 0, 0);
  for (int i = 0; i < TIDE_KEPT + TIDE_COMES; i++) {
    if (i >= TIDE_KEPT) IS(j[i].got, TIDES * TIDE_BYTES);
    pion_aio_close(io, j[i].a);
    hang_up(g_tide.raw[i]);
  }
  pion_aio_close(io, l);
}
/* How long the next crew goes on, in us, when of `n` tasks the first `early` could go on `us` before the others: 64 of them are
 * the first crew, and wait. `before`: so many could do so 1 ms before these, and 64 of them are a crew too. */
static void test_fiber_crew_time(void) {
  static const struct { int32_t n, before, early; int64_t us, stay; } of[] = {
    {194, 0, 194, 0, 12000}, {564, 0, 564, 0, 4864}, {1064, 0, 1064, 0, 2432}, {1564, 0, 1564, 0, 9820}, {2064, 0, 2064, 0, 7441}, {3864, 0, 3864, 0, 3975},
    {10064, 0, 10064, 0, 1526}, /* as many parts of `ROUND` as crews, and what the first one still has comes off before */
    {10064, 0, 10064, 120000, 768},
    {16064, 0, 8064, 180000, 480}, /* thousands that came long ago, though as many behind them came just now */
    {16128, 120, 8008, 180000, 472}, /* and right behind a few others, with whom they are counted */
    {1064, 0, 1064, 240000, 0}, {1064, 0, 1064, 900000, 0}, {1064, 0, 200, 900000, 0}, /* late: one turn for each */
  };
  for (int k = 0; k < (int)(sizeof of / sizeof *of); k++) IS(pion_aio_test_crew(of[k].n, of[k].before, of[k].early, of[k].us), of[k].stay);
}
/* One after the other `crews` of them join, `us` apart, and from the last one on all have something to do: how long until that one is through, in us. Each has as much for itself as if it were there alone, and
 * all together take as long as one after the other (of the last eight that is). Whose time is over does not count, nor do those from before all stood in one line again (`anew`). */
int64_t pion_aio_test_side(int32_t n, int32_t crews, int64_t us, int32_t anew);
static void test_fiber_crews_beside(void) {
  static const struct { int32_t n, crews; int64_t us; int32_t anew; int64_t stay; } of[] = {
    {3000, 1, 0, 0, 5120}, {3000, 2, 0, 0, 10240}, {3000, 3, 0, 0, 15360}, {3000, 8, 0, 0, 40960}, {3000, 9, 0, 0, 40960}, {4000, 20, 0, 0, 35358},
    {3000, 3, 5120, 0, 5120}, {3000, 3, 5119, 0, 5122}, /* the first one is through, or has 1 us left, and then the second one has 2 when the third one joins */
    {500, 4, 250, 0, 24126}, {500, 4, 1000, 0, 21876}, /* overlapping crews with growing stays as `n` shrinks below 1000 */
    {10000, 2, 0, 0, 3072}, {10000, 3, 0, 0, 4608}, /* as many parts of `ROUND` as crews, for each */
    {1500, 2, 0, 1, 10697}, {1500, 9, 0, 1, 2462},
  };
  for (int k = 0; k < (int)(sizeof of / sizeof *of); k++) IS(pion_aio_test_side(of[k].n, of[k].crews, of[k].us, of[k].anew), of[k].stay);
}
int32_t pion_aio_test_worth(void);
static void test_fiber_worth(void) { IS(pion_aio_test_worth(), 0); }
/* However far apart they are, fewer than a crew have none. Once there are any, they go on until fewer than a crew can. */
static void test_fiber_many(void) {
  static const struct { int32_t n, turns; } of[] = {{63, 0}, {64, 64}, {127, 64}, {128, 128}, {191, 128}, {192, 192}};
  for (int k = 0; k < (int)(sizeof of / sizeof *of); k++) IS(pion_aio_test_many(of[k].n), of[k].turns);
}
/* When crews begin and when they are over: when most of those that have a turn say that so many others, 300 here, had one since their
 * last. In each step the tasks from the first number to the second have a turn each, so many times. With the last number they came
 * from another thread before each (1), or each is a new one where another has been (2). 64 votes and no more, or -1: there are crews. */
int32_t pion_aio_test_votes(int32_t n, const int32_t (*of)[4], int32_t steps);
static void test_fiber_votes(void) {
  static const struct { const char *what; int32_t votes, of[4][4]; } of[] = {
    {"300 others in between", 64, {{0, 301, 2}}},
    {"and then all of them once more", -1, {{0, 301, 3}}},
    {"299 others in between", 0, {{0, 300, 50}}},
    {"crews, and then only 264 go on", -1, {{0, 301, 3}, {0, 264, 5}}}, /* an eighth nearer is far enough for them to stay */
    {"crews, and then only 263 go on", 0, {{0, 301, 3}, {0, 263, 5}}},
    {"crews, and then only 100 go on", 0, {{0, 301, 3}, {0, 100, 3}}},
    {"crews, and then 50 of them now and 50 then", 0, {{0, 301, 3}, {0, 50, 3}, {50, 100, 3}, {0, 50, 3}}},
    {"each comes for the first time", 0, {{0, 1000, 1}, {1000, 1500, 1}, {1500, 2000, 1}}},
    {"40 come for the first time after such votes", 64, {{0, 301, 2}, {1000, 1040, 1}}},
    {"each is new where another has been", 0, {{0, 1000, 1}, {0, 1000, 1, 2}, {0, 1000, 1, 2}}},
    {"40 are new where others have been, after such votes", 64, {{0, 301, 2}, {0, 40, 1, 2}}},
    {"each comes from another thread", 0, {{0, 1000, 1}, {0, 1000, 1, 1}}},
    {"40 come from another thread after such votes", 64, {{0, 301, 2}, {0, 40, 1, 1}}},
    {"each comes from another thread, and then goes on at this one", 64, {{0, 1000, 1}, {0, 1000, 1, 1}, {0, 1000, 1}}},
    {"one comes after a long time", 1, {{1000, 1001, 1}, {0, 10, 100}, {1000, 1001, 1}}},
    {"and then 200 at once", 1, {{1000, 1001, 1}, {0, 10, 100}, {1000, 1001, 1}, {1100, 1300, 1}}},
    {"and those that come all the time go on", 0, {{1000, 1001, 1}, {0, 10, 100}, {1000, 1001, 1}, {0, 10, 1}}},
    {"63 come after a long time", 63, {{1000, 1063, 1}, {0, 10, 100}, {1000, 1063, 1}}},
  };
  pion_aio_test_turns(0, 300, 0);
  for (int k = 0; k < (int)(sizeof of / sizeof *of); k++) {
    int32_t votes = pion_aio_test_votes(2000, of[k].of, 4); /* a step that is not there has no tasks */
    if (votes != of[k].votes || getenv("SHOW")) fprintf(stderr, "%s: %d votes for crews, of %d\n", of[k].what, (int)votes, (int)of[k].votes);
    IS(votes, of[k].votes);
  }
  pion_aio_test_turns(0, 0, 0);
}
/* Of 64 that begin and sleep the first one sleeps only when all of them have begun, so they do so until about the same time, and
 * the thread wakes up for all of them once. */
static int64_t g_begun_at;
static void sleeps_later(fjob *j) {
  int64_t t = g_begun_at = now_us();
  while (now_us() - t < 100) {}
  IS(pion_aio_sleep(j->io, 20), 0);
  j->got = now_us();
}
static void test_fiber_together(int64_t io) {
  static fjob j[64];
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 64; i++) { j[i] = (fjob){.f = sleeps_later, .io = io}; fgo(&j[i]); }
  pion_aio_group_exit();
  for (int i = 0; i < 64; i++) CHECK(j[i].got >= g_begun_at + 20000);
}
/* A sleep lasts from its call on, whatever the others do meanwhile. Here one computes for twice as long as the other sleeps: the
 * body of a group, or a task that has waited before. If these let it go first, they would be back only after three times as long. */
enum { NAPS_FOR = 20 };
static int g_napped; /* us */
static void computes_beside(fjob *j) { works(2000 * NAPS_FOR); (void)j; }
static void naps_beside(fjob *j) {
  fjob k = {.f = computes_beside, .io = j->io};
  IS(pion_aio_group_enter(j->io), 0);
  fgo(&k);
  int64_t since = now_us();
  IS(pion_aio_sleep(j->io, NAPS_FOR), 0);
  g_napped = (int)(now_us() - since);
  pion_aio_group_exit();
}
static void naps_twice(fjob *j) {
  IS(pion_aio_sleep(j->io, 1), 0);
  naps_beside(j);
}
static void test_fiber_sleeps_at_once(int64_t io) {
  for (int task = 0; task < 2; task++) for (int round = 1;; round++) {
    fjob j = {.f = naps_twice, .io = io};
    if (task) {
      IS(pion_aio_group_enter(io), 0);
      fgo(&j);
      pion_aio_group_exit();
    } else {
      naps_beside(&j);
    }
    CHECK(g_napped >= 1000 * NAPS_FOR);
    if (g_napped < 3000 * NAPS_FOR) break;
    SAY_WHY(round % 50 == 0, "to sleep for %d ms beside one that computes for %d took %s %d us\n", NAPS_FOR, 2 * NAPS_FOR, task ? "a task" : "the body", g_napped);
  }
}
/* However many there are that never have anything new, nobody waits for longer than anybody should. If they wake each other they
 * go in front of all others each time, but only in their crew's own time. Else some go on with the crew and the others fill the
 * short line, and whoever has something new still has a quarter of the turns or more: with two of each 4 half of all only send
 * messages while the other half only answers clients. */
int64_t pion_aio_test_mix(int32_t n, int32_t each, int32_t talk, int64_t us, int64_t turns[2]);
static void test_fiber_mix(void) {
  static const struct { int32_t n, each, talk; int64_t us; } of[] = {
    {500, 500, 1, 2}, {5000, 5000, 1, 2}, {5000, 2, 1, 20}, {5000, 64, 1, 50}, {2000, 64, 1, 200}, {10000, 4, 1, 5}, {10000, 4, 0, 5}, {10000, 20, 0, 5}, {5000, 2, 0, 5},
    {600, 2, 1, 100}, {900, 3, 1, 50}, {100, 2, 1, 1000}, {1300, 2, 1, 30}, /* so few are near each other, and there are no crews */
  };
  for (int k = 0; k < (int)(sizeof of / sizeof *of); k += TIMES(1, 3)) {
    int64_t turns[2] = {0}, most = pion_aio_test_mix(of[k].n, of[k].each, of[k].talk, of[k].us, turns);
    if (getenv("SHOW")) fprintf(stderr, "%d, two of each %d %s, %d us: %lld turns, the others %lld, longest wait %lld us\n", of[k].n, of[k].each, of[k].talk ? "talk" : "go on", (int)of[k].us, (long long)turns[0], (long long)turns[1], (long long)most);
    CHECK(most <= 300000);
    CHECK(turns[0] > 500);
    if (of[k].each > 2 && !of[k].talk) CHECK(3 * turns[1] >= turns[0]);
  }
}
/* Every order in which tasks can go on, wait and come back, or many of them; and with sizes at which all of it happens often. The steps are
 * the same in each build, and nothing in them is another thread's. */
int32_t pion_aio_test_order(uint64_t seed, int32_t n, int32_t crew, int64_t round, int32_t steps, int64_t *most);
static void test_fiber_order(void) {
  static const int32_t of[][4] = {{6, 2, 200000, 300}, {40, 4, 400000, 400}, {90, 8, 400000, 1000}, {300, 16, 300000, 3000}, {1000, 64, 200000, 20000}, {3000, 64, 300000, 60000}};
  for (int k = 0; k < 6; k++) {
    int64_t most = 0;
    uint64_t seed = seed_or(1) + (uint64_t)k;
    int32_t line = pion_aio_test_order(seed, of[k][0], of[k][1], of[k][3] * 1000, of[k][2] / TIMES(1, 5), &most); /* the first ones of them */
    if (line || getenv("SHOW")) fprintf(stderr, "order: seed %llu, %d tasks, crews of %d: line %d, longest wait %lld of %d us\n", (unsigned long long)seed, of[k][0], of[k][1], line, (long long)most / 1000, of[k][3]);
    IS(line, 0);
  }
}
/* While turns take long each is measured by itself (`turn_ends`). Who goes in front then shows in the rows: so many turns `n` tasks in a ring, each of which wakes
 * the next one, have before each turn of one more that stands in line. The clock goes by the turns, and `has_it_for` looks at it every 20 ms, as `stall_watch` does. */
int32_t pion_aio_test_long(int32_t now), pion_aio_test_seen(int32_t had), pion_aio_test_ready(void);
void pion_aio_test_quick(int32_t yes);
enum { ROWS = 60, LOOK = 32 };
static struct way { int ring, odd, from, odds, line, late, beside; } g_way; /* us: a turn of the ring, but from that turn on so many take `odd`; one of the one in line, but `late` in row 20; so many stand there beside it, and below 0 not even that one */
static struct { int turns, row, rows[ROWS], over, looks, told, had; int64_t looked; } g_rows;
static void has_it_for(int us) {
  int64_t now = pion_aio_test_now((int64_t)us * 1000);
  for (; !g_rows.told && now - g_rows.looked >= 20000000; g_rows.looked += 20000000) g_rows.had = pion_aio_test_seen(g_rows.had);
}
static void in_a_ring(fjob *j) {
  int64_t v;
  for (int begins = !j->nth, over = 0; !over; begins = 0) {
    if (!begins) IS(__wrap_pion_chan_recv(j->in, &v), 1);
    if (!(over = g_rows.over)) {
      int odd = g_rows.turns++ - g_way.from;
      if (g_rows.told && (odd == -g_rows.told || odd == 330)) g_rows.looks += pion_aio_test_long(1);
      has_it_for(odd >= 0 && odd < g_way.odds ? g_way.odd : g_way.ring);
      if (g_way.beside < 0 && g_rows.turns == ROWS * LOOK) { g_rows.looks += pion_aio_test_long(0); g_rows.over = 1; }
    }
    pion_aio_test_quick(1); /* so the next one lies in the hand of its thread, where there is one, however fast this machine is just then */
    IS(__wrap_pion_chan_send(j->out, 1), 1);
  }
}
static void in_line(fjob *j) {
  for (int before = 0; g_rows.row < ROWS; g_rows.row++) {
    g_rows.rows[g_rows.row] = g_rows.turns - before;
    before = g_rows.turns;
    has_it_for(g_rows.row == 20 ? g_way.late : g_way.line);
    IS(pion_aio_check(j->io), 0);
  }
  g_rows.looks += pion_aio_test_long(0);
  g_rows.over = 1;
}
static void beside_it(fjob *j) { while (!g_rows.over) IS(pion_aio_check(j->io), 0); }
/* `told`: nobody looks at the clock. The thread is told that turns take long so many turns of the ring before `from`, and once more 330 behind it. */
static void rows_of(int64_t io, int n, int told) {
  static fjob j[42];
  static chan *c[40];
  memset(&g_rows, 0, sizeof g_rows);
  g_rows.told = told;
  for (int i = 0; i < n; i++) c[i] = CHAN(1);
  pion_aio_test_tick(100);
  IS(pion_aio_group_enter(io), 0);
  pion_aio_test_long(0);
  g_rows.looked = pion_aio_test_now(0);
  g_rows.had = pion_aio_test_switches();
  for (int i = 0; i <= g_way.beside; i++) { j[n + i] = (fjob){.f = i ? beside_it : in_line, .io = io}; fgo(&j[n + i]); }
  for (int i = 0; i < n; i++) { j[i] = (fjob){.f = in_a_ring, .io = io, .in = c[i], .out = c[(i + 1) % n], .nth = i}; fgo(&j[i]); }
  pion_aio_group_exit();
  pion_aio_test_tick(0);
  for (int i = 0; i < n; i++) pion_rc_dec(c[i]);
  if (getenv("SHOW")) {
    fprintf(stderr, "%d in a ring, told %d before: %d looks, rows", n, told, g_rows.looks);
    for (int i = 0; i < ROWS; i++) fprintf(stderr, " %d", g_rows.rows[i]);
    fprintf(stderr, "\n");
  }
}
static void test_fiber_long(int64_t io) {
  static const struct { int n; struct way way; int after, least, most; } of[] = {
    {2, {0, 0, 0, 0, 19000, 19000, 0}, 2, 33, 33}, /* two that are quick have all their turns beside one that computes */
    {2, {0, 0, 0, 0, 19000, 200000, 0}, 30, 33, 33}, /* and again once it took ten times as long, */
    {2, {0, 10000, 334, 1, 19000, 19000, 0}, 30, 33, 33}, {2, {0, 100000, 344, 1, 19000, 19000, 0}, 30, 33, 33}, /* or one of them did */
    {2, {200, 0, 0, 0, 19000, 19000, 0}, 30, 33, 33}, {2, {400, 0, 0, 0, 19000, 19000, 0}, 4, 1, 1}, /* quick is what takes less than `LONG_TURN` */
    {2, {5000, 0, 0, 0, 0, 0, 0}, 4, 1, 1}, /* two that compute have as many as whoever stands in line. In row 3 one of them goes in front once more: its first long turn was one in line, and that says nothing (`turn_ends`) */
    {40, {0, 10000, 330, 100000, 0, 0, 0}, 12, 0, 2}, /* and so have many, one after the other, that nobody has measured yet */
  };
  for (int k = 0; k < (int)(sizeof of / sizeof *of); k++) {
    g_way = of[k].way;
    rows_of(io, of[k].n, 0);
    for (int i = of[k].after; i < ROWS; i++) CHECK(g_rows.rows[i] >= of[k].least && g_rows.rows[i] <= of[k].most);
  }
  /* Of what was found out nothing counts behind the 32 looks that find it. One of the ring takes long, once, in row 11, so many turns after the thread was told that they
   * do: early among these 32, as one of the last, or as they are over. As one of the last it has more of them come, until both that stood in line then had a turn: two looks for the one that lets the others go
   * first, one for the other one of the ring. When it is told again, in row 22, there is no debt any more. */
  static const int told[] = {1, 10, 27, 28, 29, 30, 31, 32, 33};
  g_way = (struct way){.odd = 100000, .from = 340, .odds = 1};
  for (int k = 0; k < (int)(sizeof told / sizeof *told); k++) {
    rows_of(io, 2, told[k]);
    const int more = told[k] < 30 && told[k] > 26 ? told[k] - 26 : 0;
    IS(g_rows.looks, 2 * LOOK + more);
    IS(g_rows.rows[1], 34);
    for (int i = 2; i < ROWS; i++)
      if (told[k] > 26 || i < 11 || i > 22) IS(g_rows.rows[i], !more || i < 11 || i > 12 ? 33 : i == 11 ? 10 : 1);
  }
  /* With nobody in line the two go on in front of nobody. Their turns count as well: else what the one took would be owed for ever, and the kernel asked behind each turn from then on. */
  g_way.beside = -1;
  rows_of(io, 2, 10);
  IS(g_rows.looks, 2 * LOOK);
  /* One that has all of what is owed by itself is enough, though two more that stood in line then had no turn yet: the look in the middle of its turn is the last one. */
  g_way = (struct way){.odd = 100000, .from = 660, .odds = 1, .late = 200000, .beside = 1};
  rows_of(io, 2, 31);
  IS(g_rows.looks, 2 * LOOK + 1);
}
/* So nobody is late: neither whoever stands in line beside two that wake each other and compute for long, nor one of a hundred that somebody wakes at once. The clock
 * goes by the turns and by what each of them takes, as above. */
enum { TWO, TWO_THAT_STAY, ONE_WAKES_ALL }; /* `TWO_THAT_STAY`: they wait with a limit, which leaves no task to another thread */
static struct { int who, us, n, over; int64_t until, in_line, woken, from; chan *to[252], *back; } g_lates;
static void later(int64_t *most, int64_t from) {
  int64_t took = pion_aio_test_now(0) - from;
  if (took > *most) *most = took;
}
static int64_t hears_late(chan *c) {
  int64_t v;
  IS(g_lates.who == TWO_THAT_STAY ? __wrap_pion_chan_recv_timeout(c, 3600000, &v) : __wrap_pion_chan_recv(c, &v), 1);
  return v;
}
static void late_in_line(fjob *j) {
  while (!g_lates.over) {
    int64_t from = pion_aio_test_now(0);
    IS(pion_aio_check(j->io), 0);
    later(&g_lates.in_line, from);
    has_it_for((int)j->a);
  }
}
static void one_of_two(fjob *j) {
  for (int64_t go = !j->nth || hears_late(j->in); go; go = go && hears_late(j->in)) {
    has_it_for((int)j->a);
    if (g_lates.who != ONE_WAKES_ALL && pion_aio_test_now(0) >= g_lates.until) g_lates.over = 1;
    go = !g_lates.over;
    IS(__wrap_pion_chan_send(j->out, go), 1);
  }
}
static void one_of_all(fjob *j) {
  while (hears_late(j->in)) {
    later(&g_lates.woken, g_lates.from);
    has_it_for(g_lates.us);
    IS(__wrap_pion_chan_send(j->out, 1), 1);
  }
}
static void wakes_all(fjob *j) {
  (void)j;
  while (!g_lates.over) {
    has_it_for(g_lates.us);
    g_lates.over = pion_aio_test_now(0) >= g_lates.until;
    g_lates.from = pion_aio_test_now(0);
    for (int i = 0; i < g_lates.n; i++) IS(__wrap_pion_chan_send(g_lates.to[i], !g_lates.over), 1);
    for (int i = 0; i < g_lates.n && !g_lates.over; i++) hears_late(g_lates.back);
  }
}
static void test_fiber_late(int64_t io) {
  static const struct { int who, many, us, n, each, two; } of[] = { /* so many of them, and us that each takes; so many in line, and us that one of these takes; besides two by themselves, for so many us */
    {TWO, 2, 10000, 100, 0, 0}, {TWO_THAT_STAY, 2, 10000, 3, 0, 0},
    {TWO, 100, 250, 1, 0, 0}, {TWO_THAT_STAY, 100, 250, 1, 0, 0}, /* too short for `stall_watch` to see it, but there are many pairs */
    {ONE_WAKES_ALL, 101, 250, 10, 10000, 0}, {ONE_WAKES_ALL, 251, 300, 3, 10000, 0},
    {ONE_WAKES_ALL, 101, 1000, 0, 0, 290}, /* nobody stands in line, and all that were woken wait for these two all the same */
  };
  static fjob j[254];
  g_lates.back = CHAN(250);
  for (int i = 0; i < 252; i++) g_lates.to[i] = CHAN(1);
  for (int k = 0; k < (int)(sizeof of / sizeof *of); k++) {
    int all = of[k].who == ONE_WAKES_ALL, n = of[k].many, two = of[k].two ? 2 : 0;
    g_lates.who = of[k].who;
    g_lates.us = of[k].us;
    g_lates.n = n - 1;
    g_lates.over = 0;
    g_lates.in_line = g_lates.woken = 0;
    memset(&g_rows, 0, sizeof g_rows);
    pion_aio_test_tick(1000);
    IS(pion_aio_group_enter(io), 0);
    pion_aio_test_long(0);
    g_rows.looked = pion_aio_test_now(0);
    g_rows.had = pion_aio_test_switches();
    g_lates.until = g_rows.looked + 1500000000;
    if (all) j[0] = (fjob){.f = wakes_all, .io = io};
    for (int i = all; i < n; i++) j[i] = (fjob){.f = all ? one_of_all : one_of_two, .io = io, .in = g_lates.to[i - all], .out = all ? g_lates.back : g_lates.to[i ^ 1], .a = of[k].us, .nth = i % 2};
    for (int i = n; i < n + of[k].n; i++) j[i] = (fjob){.f = late_in_line, .io = io, .a = of[k].each};
    for (int i = 0; i < two; i++) j[n + of[k].n + i] = (fjob){.f = one_of_two, .io = io, .in = g_lates.to[250 + i], .out = g_lates.to[251 - i], .a = of[k].two, .nth = i};
    for (int i = 0; i < n + of[k].n + two; i++) fgo(&j[i]);
    pion_aio_group_exit();
    pion_aio_test_tick(0);
    if (getenv("SHOW")) fprintf(stderr, "%s, %d, %d us each, beside %d in line of %d us: these wait up to %lld us, one that is woken %lld\n", all ? "one wakes all others" : of[k].who == TWO ? "by twos" : "by twos that stay", n, of[k].us, of[k].n, of[k].each, (long long)g_lates.in_line / 1000, (long long)g_lates.woken / 1000);
    CHECK(g_lates.in_line <= 300000000);
    /* All who are woken at once go on before anybody who stands in line then has a second turn, and of those two at most one for each. The clock takes 1 us for each. */
    CHECK(g_lates.woken <= 1000 * (int64_t)(of[k].n * (of[k].each + 1) + n * (of[k].us + 1 + (two ? of[k].two + 1 : 0))));
  }
  pion_rc_dec(g_lates.back);
  for (int i = 0; i < 252; i++) pion_rc_dec(g_lates.to[i]);
}
/* Tasks that never wait for anything new: files alone (0), answers that all go out at once (1) or never do (2). So there is
 * a time when all who can go on belong to a crew, and nobody is in line. They have no vote for crews themselves, so 16 who
 * are told of something all the time go on until there are some. */
static struct { int kind, n, left, conns, raw[400], stay; int64_t until; } g_own;
static void own_work(fjob *j) {
  static char much[1 << 20];
  char p[8];
  do {
    if (g_own.kind == 0) for (int i = 0; i < 16; i++) IS(pion_aio_read_at(j->io, j->a, (j->nth % 90) * 8, p, 8), 8);
    else IS(pion_aio_send(j->io, j->a, much, sizeof much, g_own.kind == 1 ? 600000 : 5), g_own.kind == 1 ? 0 : PION_AIO_E_TIMED_OUT);
    j->got++;
  } while (g_own.kind != 1 && (now_us() < g_own.until || (!g_own.kind && !g_own.stay && j->got < 100)));
  if (!--g_own.left) atomic_store(&g_fed.over, 1);
}
static void wants_crews(fjob *j) {
  while (!atomic_load(&g_fed.over) && !g_own.stay) {
    eats_one(j->io, j->nth);
    if (!g_own.stay) g_own.stay = (int)pion_aio_test_stay();
  }
}
static void *reads_all(void *p) { /* the peers: all at once, from when everybody waits */
  static char into[1 << 16];
  (void)p;
  usleep(25000);
  for (int64_t left = (int64_t)g_own.n << 20; left;)
    for (int i = 0; i < g_own.conns; i++) {
      int n = get(g_own.raw[i], into, sizeof into);
      if (n > 0) left -= n;
    }
  return NULL;
}
/* A file of `n` bytes for one test. Its name goes at once, or on Windows once it is closed (`remove`). */
static int64_t own_file(int64_t io, char name[320], int n, int32_t how) {
#ifdef _WIN32
  snprintf(name, 320, "%s.own", g_path);
  FILE *f = fopen(name, "wb");
#else
  strcpy(name, "/tmp/pion_aio_own_XXXXXX");
  FILE *f = fdopen(mkstemp(name), "wb");
#endif
  CHECK(f);
  for (int i = 0; i < n; i++) CHECK(putc('1' + i % 8, f) != EOF);
  CHECK(!fclose(f));
  int64_t h = pion_aio_open_file(io, name, (int32_t)strlen(name), 0, how);
  CHECK(h > 0);
#ifndef _WIN32
  unlink(name);
#endif
  return h;
}
static void test_fiber_own_work(int64_t io, int kind, int n) {
  static fjob j[400];
  static int64_t to[400];
  static fjob fed[16];
  int64_t f = 0, l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  char at[320];
  if (!kind) f = own_file(io, at, 800, 1);
  g_own.kind = kind;
  g_own.n = n;
#ifdef __APPLE__ /* where nobody reads a connection holds half a megabyte there, and a Mac in the CI has 96 for everybody: then `send` says ENOBUFS */
  g_own.conns = kind ? 10 : 0;
#else
  g_own.conns = kind ? n : 0;
#endif
  for (int i = 0, few = 1 << 16; i < g_own.conns; i++) {
    to[i] = pair(io, l, &g_own.raw[i]);
    no_wait(g_own.raw[i]);
    IS(setsockopt(pion_aio_test_fd(to[i]), SOL_SOCKET, SO_SNDBUF, (void *)&few, sizeof few), 0); /* so that no `send` fits */
  }
  for (int i = 0; i < n; i++) j[i] = (fjob){.f = own_work, .io = io, .a = kind ? to[i % g_own.conns] : f, .nth = i};
  g_own.until = now_us() + 50000;
  pthread_t peers;
  if (kind == 1) CHECK(!pthread_create(&peers, NULL, reads_all, NULL));
  feed_on(io, 16);
  pion_aio_test_turns(0, 1, 0);
  pion_aio_test_stay();
  g_own.stay = 0;
  g_own.left = n;
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 16; i++) { fed[i] = (fjob){.f = wants_crews, .io = io, .nth = i}; fgo(&fed[i]); }
  for (int i = 0; i < n; i++) fgo(&j[i]);
  pion_aio_group_exit();
  pion_aio_test_turns(0, 0, 0);
  feed_off(io);
  if (getenv("SHOW")) fprintf(stderr, "own work %d by %d: crews of %d\n", kind, n, g_own.stay);
  CHECK(kind || g_own.stay); /* the others may all be done before so many can go on at once */
  if (kind == 1) CHECK(!pthread_join(peers, NULL));
  for (int i = 0; i < n; i++) CHECK(j[i].got > 0);
  for (int i = 0; i < g_own.conns; i++) { pion_aio_close(io, to[i]); hang_up(g_own.raw[i]); }
  if (!kind) pion_aio_close(io, f);
#ifdef _WIN32
  if (!kind) CHECK(!remove(at));
#endif
  pion_aio_close(io, l);
}
#ifdef __linux__
/* A ring shows that something came. An epoll set does not: were it not asked, only whoever waits there would know. So some
 * hundred tasks never stop, and to a connection where one more waits a byte comes, each time a little later between two looks. How many
 * turns pass until the thread has heard of it: with crews the set is asked at every look, else at every other one, but not
 * within `REST` of the last time. The clock goes by turns, `tick` for each. Once the thread is told that they take long (`LONG_TURNS`) that is one turn, and so each
 * task here tells it. */
int32_t pion_aio_test_set_waits(int64_t h);
enum { NEVER_STOP = 300, SHORTEST = TIMES(100, 1000) }; /* of those that talk to each other half can go on, still more than a crew */
enum { BYTES = 15 };
static struct { int64_t c, peer; int kind, crews, told, begun, sent, over; int32_t since, there, late; } g_seen;
static void heard_of(void) {
  int32_t took = pion_aio_test_switches() - g_seen.there;
  if (took > g_seen.late && !(g_seen.crews && g_seen.sent == 1)) g_seen.late = took; /* the first one may begin the crews */
  g_seen.there = g_seen.since = 0;
}
static int does_more(fjob *j) {
  int64_t v;
  if (g_seen.kind == EATS) eats_one(j->io, j->nth % 16);
  if (g_seen.kind == COMPUTES || (g_seen.kind == TALKS && j->nth & 2)) return !pion_aio_check(j->io);
  return g_seen.kind != TALKS || (__wrap_pion_chan_send(g_talk[j->nth ^ 1], 1) == 1 && __wrap_pion_chan_recv(g_talk[j->nth], &v) == 1);
}
static void never_stops(fjob *j) {
  if (++g_seen.begun == NEVER_STOP && g_seen.crews) pion_aio_test_turns(0, 100, 0); /* with them it takes long until all have begun */
  while (!g_seen.over && does_more(j)) {
    if (g_seen.told) pion_aio_test_long(1);
    int32_t now = pion_aio_test_switches();
    int waits = pion_aio_test_set_waits(g_seen.c);
    if (g_seen.there) {
      if (!waits) heard_of(); /* in the turn before this one */
      else CHECK(now - g_seen.there < 100 * LOOK);
    } else if (waits && g_seen.begun == NEVER_STOP) {
      if (!g_seen.since) g_seen.since = now;
      if (now - g_seen.since < 2 * LOOK + 5 * g_seen.sent) continue;
      CHECK(put(pion_aio_test_fd(g_seen.peer), "x", 1) == 1);
      is_there(pion_aio_test_fd(g_seen.c));
      g_seen.there = now;
      g_seen.sent++;
    }
  }
  __wrap_pion_chan_close(g_talk[j->nth ^ 1]);
}
static void waits_often(fjob *j) {
  char x;
  for (int i = 0; i < BYTES; i++) {
    IS(pion_aio_recv(j->io, g_seen.c, &x, 1, 20000), 1);
    if (g_seen.there) heard_of(); /* it goes on at once, and would wait again before anybody else has a turn */
  }
  g_seen.over = 1;
}
static void test_set_seen(void) {
  static fjob j[NEVER_STOP + 1];
  int64_t io = pion_aio_open(PION_AIO_FIBERS, NEVER_STOP + 1), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int64_t c = pion_aio_connect(io, "127.0.0.1", 9, pion_aio_port(io, l), 5000), peer = pion_aio_accept(io, l, 5000);
  IS_OPEN(c); /* one that it made: so with crews it goes on soon each time, and waits for the next byte */
  IS_OPEN(peer);
  feed_on(io, 16);
  enum { TOLD = 1000000 };
  for (int crews = 0; crews < 2; crews++) for (int kind = 0; kind < 3; kind++) for (int tick = SHORTEST; tick <= (crews ? 1000 : TOLD); tick = tick == 1000 ? TOLD : tick * 10) {
    memset(&g_seen, 0, sizeof g_seen);
    g_seen.told = tick == TOLD;
    g_seen.c = c, g_seen.peer = peer, g_seen.crews = crews, g_seen.kind = (int[]){EATS, COMPUTES, TALKS}[kind];
    for (int i = 0; i < NEVER_STOP; i++) { g_talk[i] = CHAN(1); j[i] = (fjob){.f = never_stops, .io = io, .nth = i}; }
    j[NEVER_STOP] = (fjob){.f = waits_often, .io = io};
    pion_aio_test_turns(0, 1 << 30, 0);
    pion_aio_test_stay();
    pion_aio_test_tick(tick);
    IS(pion_aio_group_enter(io), 0);
    for (int i = NEVER_STOP; i >= 0; i--) fgo(&j[i]);
    pion_aio_group_exit();
    pion_aio_test_tick(0);
    IS(pion_aio_test_stay() > 0, crews);
    for (int i = 0; i < NEVER_STOP; i++) pion_rc_dec(g_talk[i]);
    /* The first look once `REST` has passed. It need not lie a multiple of `LOOK` turns behind the last time that the set was asked: a thread that the machine
     * holds up is told at any moment that its turns take long, and looks at each of the next ones. */
    int look = tick == TOLD ? 1 : LOOK, rest = 10000 / tick + look - 1, least = crews || tick == TOLD ? look : 2 * look, most = rest > least ? rest : least;
    if (getenv("SHOW")) fprintf(stderr, "%d that %s, %s, %d ns a turn: heard of within %d turns, of %d\n", NEVER_STOP, (const char *[]){"receive", "compute", "talk"}[kind], crews ? "in crews" : "one by one", tick, g_seen.late, most);
    IS(g_seen.sent, BYTES);
    CHECK(g_seen.late <= most + 1);
  }
  pion_aio_test_turns(0, 0, 0);
  feed_off(io);
  IS(pion_aio_shutdown(io), 0);
}
#endif
/* Among 300 that compute and one that is told of something one starts many more, and after every `AHEAD` lets them go first. They
 * begin with the crew that is there or in the short line, so it is stopped about once for each `AHEAD` while turns are short. When
 * the crew's time is over before each of them had one, those that it started stand behind the rest of that crew. Meanwhile it has
 * the short line for itself and starts one more each time, up to `AGAIN` times until it stands in the long line. Among 64 there are
 * no crews: those are near each other, and what begins in between does not count. */
static struct { _Atomic int32_t begun; _Atomic int over; int stops, most; } g_births;
enum { BIRTHS = 2500 };
static void begins(fjob *j) { j->got++; atomic_fetch_add(&g_births.begun, 1); }
static void starts_all(fjob *j) {
  static fjob k[BIRTHS];
  IS(pion_aio_group_enter(j->io), 0);
  for (int i = 0; i < BIRTHS; i++) {
    int before = atomic_load(&g_births.begun);
    k[i] = (fjob){.f = begins, .io = j->io};
    fgo(&k[i]);
    int now = atomic_load(&g_births.begun);
    g_births.stops += now != before;
    if (i + 1 - now > g_births.most) g_births.most = i + 1 - now;
  }
  pion_aio_group_exit();
  for (int i = 0; i < BIRTHS; i++) IS(k[i].got, 1);
  atomic_store(&g_births.over, 1);
  atomic_store(&g_fed.over, 1);
}
static void computes_till_then(fjob *j) {
  while (!atomic_load(&g_births.over)) {
    works(2);
    IS(pion_aio_check(j->io), 0);
  }
}
static void test_fiber_begins(int64_t io, int n, int tick) {
  static fjob j[300];
  fjob fed = {.f = is_fed, .io = io};
  memset(&g_births, 0, sizeof g_births);
  feed_on(io, 1);
  pion_aio_test_turns(0, 100, 0);
  pion_aio_test_stay();
  pion_aio_test_tick(tick);
  IS(pion_aio_group_enter(io), 0);
  fgo(&fed);
  for (int i = 0; i < n; i++) { j[i] = (fjob){.f = i == n / 2 ? starts_all : computes_till_then, .io = io}; fgo(&j[i]); }
  pion_aio_group_exit();
  pion_aio_test_tick(0);
  pion_aio_test_turns(0, 0, 0);
  IS(pion_aio_test_stay() > 0, n == 300);
  feed_off(io);
  if (getenv("SHOW")) fprintf(stderr, "begins: stopped %d times for %d, at most %d ahead\n", g_births.stops, BIRTHS, g_births.most);
  CHECK(g_births.most < 2 * 64 && g_births.stops <= BIRTHS / (tick < 10000 ? 32 : 4));
}
/* `round`: us that nobody should wait longer, 0 as it is by itself: then a few hundred take a few ms; `hog`: ms that one of
 * them computes in between; `kind`: see `EATS`. Whatever puts tasks in line must keep to this. */
static void crews_by(int64_t io, int round, int hog, int kind, int tick) {
  static fjob j[CROWDED + 1];
  static int raw[CROWDED + 1];
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), most = 0;
  memset(&g_rush, 0, sizeof g_rush);
  for (int i = 0; i <= CROWDED; i++) {
    j[i] = (fjob){.f = i < CROWDED ? rushes : comes_once, .io = io, .a = pair(io, l, &raw[i]), .nth = i};
    if (i < CROWDED) g_talk[i] = CHAN(1);
    if (i == CROWDED || kind >= COMPUTES) continue;
    g_rush.raw[i] = raw[i];
    lays_out(raw[i], LAID);
  }
  for (int i = 0; i < CROWDED && kind < COMPUTES; i++) is_there(pion_aio_test_fd(j[i].a));
  pion_aio_test_turns(0, 100, (int64_t)round * 1000);
  pion_aio_test_stay();
  g_rush.peer = raw[CROWDED];
  g_rush.fd = pion_aio_test_fd(j[CROWDED].a);
  g_rush.hog = hog * 1000;
  g_rush.kind = kind;
  g_rush.tick = tick;
  g_rush.left = CROWDED;
  g_rush.round = round ? round : 240000;
  g_rush.end = tick ? 0 : worked_us() + (round >= 1000 ? 250000 : round ? 100000 : 200000) + hog * 1000;
  pion_aio_test_tick(tick);
  IS(pion_aio_group_enter(io), 0);
  for (int i = CROWDED; i >= 0; i--) fgo(&j[i]);
  pion_aio_group_exit();
  pion_aio_test_tick(0);
  int64_t stay = pion_aio_test_stay();
  if (g_rush.stay) { IS(stay, 0); stay = g_rush.stay; }
  pion_aio_test_turns(0, 0, 0);
  for (int i = 0; i < CROWDED; i++) { pion_rc_dec(g_talk[i]); if (j[i].got > most) most = j[i].got; }
  if (getenv("SHOW")) fprintf(stderr, "round %d us, hog %d ms, kind %d, %d ns: %d turns, crews of %d, most %d us, the new one %d us, gap %d, older %d\n", round, hog, kind, tick, g_rush.turns, (int)stay, (int)most, (int)g_rush.late, g_rush.gap, g_rush.older);
  for (int i = 0; i <= CROWDED; i++) { pion_aio_close(io, j[i].a); hang_up(raw[i]); }
  pion_aio_close(io, l);
  CHECK(stay >= 64); /* how much more depends on the machine; that a crew takes in others is in `test_fiber_order` */
  IS(!!g_rush.stay, kind >= COMPUTES && tick);
  if (kind == COMPUTES && !round) CHECK(stay <= (tick ? 4500 : 65000)); /* 8.1 ms (`STAY_SHORT * 64 / 300`), though nobody asks the kernel for anything */
  int64_t bound = round >= 1000 ? round * 6 / 5 : !round ? (tick ? 50000 : 120000) : tick ? 10000 : 75000;
  CHECK(most < (kind >= THINKS && kind != COMPUTES ? 2 : 1) * bound + hog * 1000); /* 2: it waits twice */
  CHECK(g_rush.late < bound);
  if (round && round < 1000) { /* all have waited too long already: then by turns, and whoever waited longest goes first */
    CHECK(g_rush.gap <= 4 * CROWDED);
    if (g_ringless || !tells_backwards()) CHECK(g_rush.older <= 20);
  }
}
static void test_fiber_crews(int64_t io, int round, int hog, int kind) {
  if (kind != THINKS) crews_by(io, round, hog, kind, round < 1000 ? 2000 : 20000);
#ifndef PION_AIO_SLOW /* how long it takes for real says something of a quick build alone, and one kind for each length is enough */
  if (!g_again && (kind == EATS || kind == COMPUTES || kind == THINKS)) crews_by(io, round, hog, kind, 0);
#endif
}
/* Among all those one has something that it has begun: 64 pieces of a file, or of an answer on a connection that it made, or
 * datagrams to send. It goes on soon each time, but behind everybody each 16 times. */
enum { PIECES = 64 };
static struct { int far, most; int64_t to[4]; } g_pieces;
static void piece_by_piece(fjob *j) {
  char p[8] = {0};
  int32_t at = 0;
  pion_aio_test_at_once(0, -1); /* however long a read takes, none goes to a thread behind it: that one would come back behind the others, too */
  for (int i = 0; i < PIECES; i++) {
    if (j->nth == 0) IS(pion_aio_read_at(j->io, j->a, i * 8, p, 8), 8);
    else if (j->nth == 1) IS(pion_aio_recv(j->io, j->a, p, 1, 20000), 1);
    else IS(pion_aio_send_to(j->io, j->a, p, 8, g_pieces.to, 20000), 0);
    int32_t now = pion_aio_test_switches(), gap = at ? now - at : 0;
    at = now;
    if (gap > 4 * 96) g_pieces.far++; /* twice the way of the short line; the long one takes some 2000 turns */
    else if (gap > g_pieces.most) g_pieces.most = gap;
  }
  pion_aio_test_at_once(0, 0);
  atomic_store(&g_eaten, 1);
}
static void eats_until(fjob *j) {
  char x;
  while (!atomic_load(&g_eaten)) IS(pion_aio_recv(j->io, j->a, &x, 1, 20000), 1);
}
static void test_fiber_amid(int64_t io) {
  static char much[20000];
  static fjob j[CROWDED + 1];
  static int raw[CROWDED];
  char at[320];
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), f = own_file(io, at, 8 * PIECES, 0);
  int64_t mine = pion_aio_connect(io, "127.0.0.1", 9, pion_aio_port(io, l), 5000), peer = pion_aio_accept(io, l, 5000);
  int64_t to[4], from = pion_aio_udp_open(io, "127.0.0.1", 9, 0), nobody = udp_at(io, "127.0.0.1", to); /* who never looks */
  IS_OPEN(mine);
  CHECK(f > 0 && peer > 0 && from > 0 && nobody > 0);
  IS(pion_aio_send(io, peer, much, PIECES, 5000), 0);
  for (int i = 0; i < CROWDED; i++) { j[i] = (fjob){.f = eats_until, .io = io, .a = pair(io, l, &raw[i])}; CHECK(put(raw[i], much, sizeof much) == sizeof much); }
  for (int i = 0; i < CROWDED; i++) is_there(pion_aio_test_fd(j[i].a));
  for (int kind = 0; kind < 3; kind++) {
    memset(&g_pieces, 0, sizeof g_pieces);
    memcpy(g_pieces.to, to, sizeof to);
    atomic_store(&g_eaten, 0);
    j[CROWDED] = (fjob){.f = piece_by_piece, .io = io, .a = (int64_t[]){f, mine, from}[kind], .nth = kind};
    pion_aio_test_turns(0, 100, 0);
    pion_aio_test_tick(2000);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i <= CROWDED; i++) fgo(&j[i]);
    pion_aio_group_exit();
    pion_aio_test_tick(0);
    pion_aio_test_turns(0, 0, 0);
    if (getenv("SHOW")) fprintf(stderr, "%s: %d of %d pieces behind all, the others within %d turns\n", (const char *[]){"file", "own answer", "datagrams"}[kind], g_pieces.far, PIECES, g_pieces.most);
    CHECK(g_pieces.far >= 2 && g_pieces.far <= PIECES / 16 + 1);
  }
  for (int i = 0; i < CROWDED; i++) { pion_aio_close(io, j[i].a); hang_up(raw[i]); }
  for (int i = 0; i < 5; i++) pion_aio_close(io, (int64_t[]){mine, peer, f, from, nobody}[i]);
#ifdef _WIN32
  CHECK(!remove(at));
#endif
  pion_aio_close(io, l);
}
/* An answer goes at once: the first thing that a task sends in the turn in which something came for it, on a connection that it has to itself. That may be a
 * question to somebody else, of whom it has to ask something first. All else lets the others go first: what it sends before that or behind it, or once it has
 * waited for another task, and each receive. Only what a new task receives first of all it takes at once over epoll, since it stood in line to begin
 * (elsewhere each receive waits for the kernel's word). Each of these has something to do all the time: all questions are there before it begins. */
enum { ANSWERERS = 3, QUESTIONS = 40, SENDS = 3 };
static struct { _Atomic int on; int waited, pushed, began; } g_answers;
static int32_t turns_to_send(fjob *j, int64_t to) {
  const int32_t from = pion_aio_test_switches();
  IS(pion_aio_send(j->io, to, "x", 1, j->limit), 0);
  return pion_aio_test_switches() - from;
}
static int32_t turns_to_take(fjob *j, int64_t of) {
  char x;
  const int32_t from = pion_aio_test_switches();
  IS(pion_aio_recv(j->io, of, &x, 1, 20000), 1);
  return pion_aio_test_switches() - from;
}
static void goes_behind(fjob *j, int32_t (*call)(fjob *, int64_t), int64_t conn) { /* as long as all of them are there that takes a turn of each, or more */
  const int all = atomic_load(&g_answers.on) == ANSWERERS;
  const int32_t turns = call(j, conn);
  if (all) g_answers.pushed += turns < ANSWERERS;
}
static void helps(fjob *j) {
  for (int64_t v; __wrap_pion_chan_recv(j->in, &v);) IS(__wrap_pion_chan_send(j->out, v), 1);
}
static void answers_at_once(fjob *j) {
  int64_t v;
  if (j->nth) { /* then the first receive is not the first thing any more */
    goes_behind(j, turns_to_send, j->a);
    goes_behind(j, turns_to_take, j->a);
  } else g_answers.began += turns_to_take(j, j->a) != 0;
  for (int i = 1; i < QUESTIONS; i++) {
    goes_behind(j, turns_to_take, j->a); /* the first time that is the second one in a row */
    if (i % 3 == 1) { /* it asks somebody else first */
      g_answers.waited += turns_to_send(j, j->got) != 0;
      goes_behind(j, turns_to_take, j->got);
    }
    if (i % 3 == 2) { /* or another task, as one does that gathers what others have for this connection */
      IS(__wrap_pion_chan_send(j->in, i), 1);
      IS(__wrap_pion_chan_recv(j->out, &v), 1);
      goes_behind(j, turns_to_send, j->a);
    } else g_answers.waited += turns_to_send(j, j->a) != 0;
    for (int k = 1; k < SENDS; k++) goes_behind(j, turns_to_send, j->a);
  }
  atomic_fetch_sub(&g_answers.on, 1);
  __wrap_pion_chan_close(j->in);
}
static void test_fiber_answers(int64_t io) {
  fjob j[2 * ANSWERERS];
  int raw[2 * ANSWERERS];
  char much[QUESTIONS] = {0};
#ifdef __linux__
  if (!g_ringless) return; /* there the ring is handed all of them, and a task goes on once the kernel has done what it asked for */
#endif
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  for (int how = 0; how < 4; how++) { /* 1: each says something first. 2: each send has a limit of 0, and on Linux that goes another way */
    memset(&g_answers, 0, sizeof g_answers);
    atomic_store(&g_answers.on, ANSWERERS);
    for (int i = 0; i < ANSWERERS; i++) {
      j[i] = (fjob){.f = answers_at_once, .io = io, .a = pair(io, l, &raw[i]), .got = pair(io, l, &raw[ANSWERERS + i]), .nth = how & 1, .limit = how & 2 ? 0 : 20000};
      j[ANSWERERS + i] = (fjob){.f = helps, .io = io, .in = j[i].in = CHAN(1), .out = j[i].out = CHAN(1)};
      for (int k = i; k < 2 * ANSWERERS; k += ANSWERERS) IS(put(raw[k], much, sizeof much), sizeof much);
      is_there(pion_aio_test_fd(j[i].a));
      is_there(pion_aio_test_fd(j[i].got));
    }
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 2 * ANSWERERS; i++) fgo(&j[i]);
    pion_aio_group_exit();
    if (getenv("SHOW"))
      fprintf(stderr, "%s%s: %d of %d answers stood in line, %d calls went before the others, %d let them begin first\n", how & 1 ? "says something first" : "is asked first",
              how & 2 ? ", with a limit of 0" : "", g_answers.waited, ANSWERERS * (QUESTIONS - 1), g_answers.pushed, g_answers.began);
    IS(g_answers.waited, 0);
    IS(g_answers.pushed, 0);
#ifdef __linux__
    IS(g_answers.began, 0);
#endif
    for (int i = 0; i < ANSWERERS; i++) {
      pion_aio_close(io, j[i].a);
      pion_aio_close(io, j[i].got);
      pion_rc_dec(j[i].in);
      pion_rc_dec(j[i].out);
    }
    for (int i = 0; i < 2 * ANSWERERS; i++) hang_up(raw[i]);
  }
  pion_aio_close(io, l);
}
/* Who has a connection to itself, and so answers at once there (`y`), and who does not (`n`). A large letter receives something and answers it, a small one
 * only sends, or only receives (`.`). `a` and `b` stay. Each `n` is a new task, and the one before it is over: so it has the same record, and they count as
 * one. Every one of them waits before, so there always is somebody in line. */
static struct { const char *who, *at_once; _Atomic int at; int wrong; } g_comes;
static void who_comes(fjob *j) {
  const int at = atomic_load(&g_comes.at);
  const char how = g_comes.at_once[at];
  char x;
  if (g_comes.who[at] < 'a' || how == '.') IS(pion_aio_recv(j->io, j->a, &x, 1, 20000), 1);
  if (how != '.') {
    const int32_t from = pion_aio_test_switches();
    IS(pion_aio_send(j->io, j->a, "x", 1, 20000), 0);
    g_comes.wrong += (pion_aio_test_switches() == from) != (how == 'y');
  }
  atomic_store(&g_comes.at, at + 1);
}
static void comes_again(fjob *j) {
  for (char who; (who = g_comes.who[atomic_load(&g_comes.at)]);) {
    if ((who | 32) == j->nth) who_comes(j);
    IS(pion_aio_sleep(j->io, 0), 0);
  }
}
static void comes_anew(fjob *j) {
  for (char who; (who = g_comes.who[atomic_load(&g_comes.at)]);) {
    if ((who | 32) != 'n') { IS(pion_aio_sleep(j->io, 0), 0); continue; }
    fjob one = {.f = who_comes, .io = j->io, .a = j->a};
    IS(pion_aio_group_enter(j->io), 0);
    fgo(&one);
    pion_aio_group_exit();
  }
}
static void test_fiber_who_comes(int64_t io) {
  static const char *const of[][2] = {
    {"AaAaaA", "yny.ny"}, /* alone. It may receive in one turn and send in another */
    {"AAbAB", "yynnn"},   /* somebody else says something, for once */
    {"AAbAB", "yy.nn"},   /* or receives something */
    {"ABA", "ynn"},
    {"abAB", ".nnn"},     /* one that sends for all others */
    {"baBA", "nnnn"},
    {"NNNnN", "yyyny"},   /* one after the other */
    {"NNANA", "yynnn"},
    {"A", "y"},           /* each has the slot of the one before, whose users say nothing here */
  };
#ifdef __linux__
  if (!g_ringless) return;
#endif
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  for (size_t k = 0; k < sizeof of / sizeof *of; k++) {
    fjob j[3];
    int raw;
    const int64_t a = pair(io, l, &raw);
    IS(put(raw, "0123456789", 10), 10);
    g_comes.who = of[k][0], g_comes.at_once = of[k][1], g_comes.wrong = 0;
    atomic_store(&g_comes.at, 0);
    j[0] = (fjob){.f = comes_again, .io = io, .a = a, .nth = 'a'};
    j[1] = (fjob){.f = comes_again, .io = io, .a = a, .nth = 'b'};
    j[2] = (fjob){.f = comes_anew, .io = io, .a = a};
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 3; i++) fgo(&j[i]);
    pion_aio_group_exit();
    if (getenv("SHOW")) fprintf(stderr, "%s: %d of them wrong\n", g_comes.who, g_comes.wrong);
    IS(g_comes.wrong, 0);
    pion_aio_close(io, a);
    hang_up(raw);
  }
  pion_aio_close(io, l);
}
/* Many tasks share one connection, on both sides of it: each asks over it and waits for its answer, and one more reads these and hands them out. What that
 * costs are the calls of the system. All that many have at the same time can go in two, or in one for each, and then half to a tenth as much got done. So
 * whoever changes when a task sends hears of it here, whatever the machine is, and `ask` and `box` of `bench/fair` tell what it makes of that in a second.
 *
 * At the other end there is a task for each question, as with HTTP/2 or an RPC protocol. It sends its answer itself. Or both there and here one task sends
 * for all: they leave what they have in a list, and whoever finds that empty tells it so. Or there are as many tasks as ask, and each receives one question
 * after the other and answers it.
 *
 * With one core on Linux each round takes as many calls as the one before it. With several, or on macOS, where the loopback has a thread of its own, the
 * tasks are not always there at the same time, and a round may take a lot more than the next. But now and then one goes well, and none does where each
 * message goes by itself. Each round has a connection of its own, since this one may not know of any other. */
enum { ASKERS = 32, ASKED = 100, MESSAGES = 2 * ASKERS * ASKED };
enum { BY_ITSELF, ONE_FOR_ALL, BY_TURNS, SHARINGS };
typedef struct { lock m; char b[ASKERS]; int n; chan *some; } outbox; /* what lies there for the one that sends for all, and how it hears of that */
static struct { int way; _Atomic int sends; chan *came[ASKERS]; outbox left[2]; fjob by[ASKERS * ASKED]; } g_ask;
static void sends_it(fjob *j, const char *b, int n) {
  atomic_fetch_add(&g_ask.sends, 1);
  IS(pion_aio_send(j->io, j->a, b, n, 20000), 0);
}
static void says_it(fjob *j, outbox *l) { /* whose it is */
  const char whose = (char)j->nth;
  if (g_ask.way != ONE_FOR_ALL) { sends_it(j, &whose, 1); return; }
  __wrap_pion_mutex_lock(&l->m);
  const int first = !l->n;
  l->b[l->n++] = whose;
  __wrap_pion_mutex_unlock(&l->m);
  if (first) IS(__wrap_pion_chan_send(l->some, 1), 1);
}
static void sends_for_all(fjob *j) {
  outbox *l = &g_ask.left[j->nth];
  char b[ASKERS];
  int64_t v;
  for (int all = 0, n; all < ASKERS * ASKED; all += n) {
    IS(__wrap_pion_chan_recv(l->some, &v), 1);
    __wrap_pion_mutex_lock(&l->m);
    memcpy(b, l->b, (size_t)(n = l->n));
    l->n = 0;
    __wrap_pion_mutex_unlock(&l->m);
    sends_it(j, b, n);
  }
}
static void asks_over_it(fjob *j) {
  int64_t v;
  for (int i = 0; i < ASKED; i++) {
    says_it(j, &g_ask.left[0]);
    IS(__wrap_pion_chan_recv(j->in, &v), 1);
  }
}
static void answers_it(fjob *j) { says_it(j, &g_ask.left[1]); }
static void answers_by_turns(fjob *j) {
  char whose;
  for (int i = 0; i < ASKED; i++) {
    IS(pion_aio_recv(j->io, j->a, &whose, 1, 20000), 1);
    sends_it(j, &whose, 1);
  }
}
static void reads_over_it(fjob *j) { /* the questions, or (`nth`) the answers */
  char b[ASKERS];
  IS(pion_aio_group_enter(j->io), 0);
  for (int at = 0, n; at < ASKERS * ASKED; at += n) {
    CHECK((n = pion_aio_recv(j->io, j->a, b, sizeof b, 20000)) > 0);
    for (int i = 0; i < n; i++) {
      const int whose = b[i];
      if (j->nth) { IS(__wrap_pion_chan_send(g_ask.came[whose], 1), 1); continue; }
      g_ask.by[at + i] = (fjob){.f = answers_it, .io = j->io, .a = j->a, .nth = whose};
      fgo(&g_ask.by[at + i]);
    }
  }
  pion_aio_group_exit();
}
static int calls_for_all(int64_t io, int64_t l, int way) {
  int64_t end[2] = {pion_aio_connect(io, "127.0.0.1", 9, pion_aio_port(io, l), 5000), 0}, together = s_count(S_TOGETHER), parts = s_count(S_PARTS);
  fjob j[2 * ASKERS + 3];
  int n = 0;
  CHECK(end[0] > 0 && (end[1] = pion_aio_accept(io, l, 5000)) > 0);
  g_ask.way = way;
  atomic_store(&g_ask.sends, 0);
  j[n++] = (fjob){.f = reads_over_it, .io = io, .a = end[0], .nth = 1};
  if (way != BY_TURNS) j[n++] = (fjob){.f = reads_over_it, .io = io, .a = end[1]};
  for (int i = 0; i < 2; i++) {
    g_ask.left[i] = (outbox){.m = {.mu = PTHREAD_MUTEX_INITIALIZER}, .some = CHAN(1)};
    if (way == ONE_FOR_ALL) j[n++] = (fjob){.f = sends_for_all, .io = io, .a = end[i], .nth = i};
  }
  for (int i = 0; i < ASKERS && way == BY_TURNS; i++) j[n++] = (fjob){.f = answers_by_turns, .io = io, .a = end[1]};
  for (int i = 0; i < ASKERS; i++) j[n++] = (fjob){.f = asks_over_it, .io = io, .a = end[0], .in = g_ask.came[i] = CHAN(1), .nth = i};
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < n; i++) fgo(&j[i]);
  pion_aio_group_exit();
  together = s_count(S_TOGETHER) - together, parts = s_count(S_PARTS) - parts;
  for (int i = 0; i < ASKERS; i++) pion_rc_dec(g_ask.came[i]);
  for (int i = 0; i < 2; i++) { pion_rc_dec(g_ask.left[i].some); pion_aio_close(io, end[i]); }
  return (int)(atomic_load(&g_ask.sends) - parts + together); /* whoever was in none of these went alone */
}
static void test_fiber_shared(int64_t io) {
  static const char *const way[] = {"each sends by itself", "one sends for all", "each answers by turns"};
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  for (int k = 0; k < SHARINGS; k++) for (int round = 1, calls;; round++) {
    calls = calls_for_all(io, l, k);
    if (getenv("SHOW")) fprintf(stderr, "%s: %d calls of the system for %d questions and answers\n", way[k], calls, (int)MESSAGES);
    if (calls <= MESSAGES * 3 / 8) break;
    SAY_WHY(round == 100, "%s: %d calls of the system for %d questions and answers\n", way[k], calls, (int)MESSAGES);
    CHECK(round < 100);
  }
  pion_aio_close(io, l);
}
/* Four that go on among 300 that all wait: few can go on, however many there are and however far apart. So there is no crew, and the
 * kernel is not asked more often than for four: once for 32 looks, of which each of these turns has two (`turn_for`, `fiber_next`). */
static void waits_quietly(fjob *j) {
  char x;
  IS(pion_aio_recv(j->io, j->a, &x, 1, 20000), 1);
}
static void one_of_few(fjob *j) {
  int32_t shown;
  if (!j->nth) {
    for (int i = 0; i < 100; i++) IS(pion_aio_check(j->io), 0); /* by now all wait */
    pion_aio_test_stay();
    j->got = pion_aio_test_asks(&shown);
    j->limit = pion_aio_test_switches();
  }
  for (int i = 0; i < 1600; i++) IS(pion_aio_check(j->io), 0);
  if (j->nth) return;
  j->got = pion_aio_test_asks(&shown) - j->got;
  j->limit = pion_aio_test_switches() - j->limit;
  IS(pion_aio_test_stay(), 0);
  for (int i = 0; i < CROWDED; i++) CHECK(put(((const int *)(uintptr_t)j->a)[i], "x", 1) == 1);
}
static void test_fiber_few(int64_t io) {
  static fjob j[CROWDED + 4];
  static int raw[CROWDED];
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  for (int i = 0; i < CROWDED + 4; i++) j[i] = i < CROWDED ? (fjob){.f = waits_quietly, .io = io, .a = pair(io, l, &raw[i])} : (fjob){.f = one_of_few, .io = io, .a = (int64_t)(uintptr_t)raw, .nth = i - CROWDED};
  pion_aio_test_turns(0, 1, 0);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < CROWDED + 4; i++) fgo(&j[i]);
  pion_aio_group_exit();
  pion_aio_test_turns(0, 0, 0);
  if (getenv("SHOW")) fprintf(stderr, "a few: the kernel asked %d times in %d turns\n", (int)j[CROWDED].got, (int)j[CROWDED].limit);
  CHECK(j[CROWDED].limit > 4000 && j[CROWDED].got <= j[CROWDED].limit / 16 + 10);
  for (int i = 0; i < CROWDED; i++) { pion_aio_close(io, j[i].a); hang_up(raw[i]); }
  pion_aio_close(io, l);
}
/* Two doors with a crowd at each, while all inside always have something new: of both together 8 come in for each 64 turns of the
 * others, and who came in is answered soon. */
enum { EACH = 60 };
static struct { int row, most, turn, turns, first, in, late, left, crews; } g_doors;
static void is_answered(fjob *j) { /* `limit`: since when it is in */
  char x;
  int64_t c = j->a;
  IS(pion_aio_recv(j->io, c, &x, 1, 20000), 1);
  IS(pion_aio_send(j->io, c, &x, 1, 20000), 0);
  int32_t took = pion_aio_test_switches() - (int32_t)j->limit;
  if (took > g_doors.late) g_doors.late = took;
  pion_aio_close(j->io, c);
  if (!--g_doors.left) atomic_store(&g_eaten, 1);
}
static void lets_all_in(fjob *j) {
  static fjob k[2][EACH];
  while (!g_doors.crews) { /* in one line it would take all who are there */
    IS(pion_aio_check(j->io), 0);
    if (!g_doors.crews) g_doors.crews = (int)pion_aio_test_stay();
  }
  IS(pion_aio_group_enter(j->io), 0);
  for (int i = 0; i < EACH; i++) {
    int64_t c = pion_aio_accept(j->io, j->a, 20000);
    CHECK(c > 0);
    int32_t now = pion_aio_test_switches();
    if (now != g_doors.turn) { g_doors.turn = now; g_doors.turns++; g_doors.row = 0; }
    if (!g_doors.first) g_doors.first = now;
    if (++g_doors.row > g_doors.most) g_doors.most = g_doors.row;
    if (++g_doors.in == 2 * EACH) g_doors.in = now - g_doors.first;
    k[j->nth][i] = (fjob){.f = is_answered, .io = j->io, .a = c, .limit = now};
    fgo(&k[j->nth][i]);
  }
  pion_aio_group_exit();
}
static void test_fiber_doors(int64_t io) {
  static char much[20000];
  static fjob j[CROWDED + 2];
  static int raw[CROWDED], new[2 * EACH];
  int64_t l[2] = {pion_aio_listen(io, "127.0.0.1", 9, 0), pion_aio_listen(io, "127.0.0.1", 9, 0)};
  for (int i = 0; i < CROWDED; i++) { j[i] = (fjob){.f = eats_until, .io = io, .a = pair(io, l[0], &raw[i])}; CHECK(put(raw[i], much, sizeof much) == sizeof much); }
  for (int i = 0; i < CROWDED; i++) is_there(pion_aio_test_fd(j[i].a));
  for (int i = 0; i < 2 * EACH; i++) { new[i] = raw_to(pion_aio_port(io, l[i % 2])); CHECK(put(new[i], "x", 1) == 1); }
  for (int i = 0; i < 2; i++) j[CROWDED + i] = (fjob){.f = lets_all_in, .io = io, .a = l[i], .nth = i};
  memset(&g_doors, 0, sizeof g_doors);
  g_doors.left = 2 * EACH;
  pion_aio_test_stay();
  atomic_store(&g_eaten, 0);
  pion_aio_test_turns(0, 100, 0);
  pion_aio_test_tick(2000);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < CROWDED + 2; i++) fgo(&j[i]);
  pion_aio_group_exit();
  pion_aio_test_tick(0);
  pion_aio_test_turns(0, 0, 0);
  if (getenv("SHOW")) fprintf(stderr, "%d came in through two doors in %d turns, at most %d in one; it took %d turns of all, and %d until one was answered\n", 2 * EACH, g_doors.turns, g_doors.most, g_doors.in, g_doors.late);
  for (int i = 0; i < 2 * EACH; i++) hang_up(new[i]);
  for (int i = 0; i < CROWDED; i++) { pion_aio_close(io, j[i].a); hang_up(raw[i]); }
  for (int i = 0; i < 2; i++) pion_aio_close(io, l[i]);
  CHECK(g_doors.most <= 8);
  CHECK(g_doors.in >= (2 * EACH / 8 - 2) * 64 && g_doors.in <= 2 * (2 * EACH / 8) * 65);
  CHECK(g_doors.late <= 1000);
}
/* What a tool keeps for a stack goes with it: AddressSanitizer has some 2 MB for each (`detect_stack_use_after_return`). */
#ifdef __SANITIZE_ADDRESS__
const char *__asan_default_options(void);
const char *__asan_default_options(void) { return "detect_stack_use_after_return=1"; }
#endif
/* For the tools each task has a stack of its own too, and the thread finds its own one again. A tool that nobody tells takes
 * all of them for one, which gets longer with each stack that is dropped in the middle of its calls. */
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
static void *tools_stack(void) {
#ifdef __SANITIZE_ADDRESS__
  return __asan_get_current_fake_stack();
#else
  return __tsan_get_current_fiber();
#endif
}
static void is_told(fjob *j) {
  _Atomic int *n = (_Atomic int *)(uintptr_t)j->a;
  j->got = (int64_t)(uintptr_t)tools_stack();
  atomic_fetch_add(n, 1);
  while (atomic_load(n) < 10) IS(pion_aio_sleep(j->io, 1), 0); /* all are there at once */
  CHECK(j->got == (int64_t)(uintptr_t)tools_stack());
}
#ifdef __SANITIZE_ADDRESS__
static void has_one(fjob *j) {
  volatile char one[64];
  one[0] = 1;
  j->got = (int64_t)(uintptr_t)one;
}
#endif
static void test_fiber_told(int64_t io) {
  _Atomic int n = 0;
  fjob j[10];
  void *own = tools_stack();
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 10; i++) { j[i] = (fjob){.f = is_told, .io = io, .a = (int64_t)(uintptr_t)&n}; fgo(&j[i]); }
  pion_aio_group_exit();
  CHECK(own && own == tools_stack());
  for (int i = 0; i < 10; i++) {
    CHECK(j[i].got && j[i].got != (int64_t)(uintptr_t)own);
    for (int k = 0; k < i; k++) CHECK(j[i].got != j[k].got);
  }
#ifdef __SANITIZE_ADDRESS__
  /* The next task on a stack has the same memory, so this tool still knows a variable of one that is over. But not for ever, since that memory grows: for each
   * stack one of `SHADOW_TASKS` is the last one. Mostly all have the same stack here. */
  int over = 0, known = 0;
  IS(pion_aio_group_enter(io), 0);
  for (; over < 64 || (known == over && over < 10000); over++) {
    j[0] = (fjob){.f = has_one, .io = io};
    fgo(&j[0]);
    pion_aio_task_wait(j[0].id);
    known += __asan_address_is_poisoned((void *)(uintptr_t)j[0].got);
  }
  pion_aio_group_exit();
  if (getenv("SHOW")) fprintf(stderr, "of %d tasks that are over a variable is known of %d\n", over, known);
  CHECK(known >= over * 3 / 4 && known < over);
#endif
}
#ifdef __SANITIZE_ADDRESS__
/* A task ends in the middle of its stack, and what is noted there is of no use to whoever has that memory next. */
static void leaves_a_note(fjob *j) {
  char *low = (char *)__builtin_frame_address(0) - 16384;
  __asan_poison_memory_region(low, 64);
  j->got = (int64_t)(uintptr_t)low;
}
static void test_fiber_notes_go(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 10);
  fjob j = {.f = leaves_a_note, .io = io};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_task_wait(j.id);
  CHECK(__asan_address_is_poisoned((void *)(uintptr_t)j.got));
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
  no_stacks();
  CHECK(!__asan_address_is_poisoned((void *)(uintptr_t)j.got));
}
#endif
#endif
/* ---- What goes along when a thread turns to another task ----
 * All that a call leaves as it was: the registers that the system's rules name, both floating-point controls, and on Windows
 * what the thread's own block says of the stack, by which the system makes more of it and finds its way for exceptions. */
#ifdef __x86_64__
typedef struct { uint64_t whole[8]; _Alignas(16) uint8_t wide[10][16]; } regs;
/* Puts `r[0]` into the registers, calls `f(v)`, and writes down in `r[1]` what is in them then. */
static __attribute__((noinline)) void call_with(regs *r, void (*f)(void *), void *v) {
  void *with[3] = {r, (void *)(uintptr_t)f, v}, *at = with;
  __asm__ volatile(
      "movq %%rsp, %%rax\n\tleaq -512(%%rsp), %%rsp\n\tandq $-64, %%rsp\n\t"
      "movq %%rax, 64(%%rsp)\n\tmovq %%rbp, 72(%%rsp)\n\t"
      "movq 0(%%rdx), %%rax\n\tmovq %%rax, 80(%%rsp)\n\tmovq 8(%%rdx), %%r10\n\t"
#ifdef _WIN32
      "movq 16(%%rdx), %%rcx\n\tmovq 48(%%rax), %%rdi\n\tmovq 56(%%rax), %%rsi\n\t"
#ifdef __SANITIZE_ADDRESS__
      "movq %%rbp, 8(%%rax)\n\t" /* its own: that tool has Windows walk the stack at each `free`, and this frame is found by it */
#endif
      "movups 64(%%rax), %%xmm6\n\tmovups 80(%%rax), %%xmm7\n\tmovups 96(%%rax), %%xmm8\n\tmovups 112(%%rax), %%xmm9\n\t"
      "movups 128(%%rax), %%xmm10\n\tmovups 144(%%rax), %%xmm11\n\tmovups 160(%%rax), %%xmm12\n\tmovups 176(%%rax), %%xmm13\n\t"
      "movups 192(%%rax), %%xmm14\n\tmovups 208(%%rax), %%xmm15\n\t"
#else
      "movq 16(%%rdx), %%rdi\n\t"
#endif
      "movq 0(%%rax), %%rbx\n\tmovq 8(%%rax), %%rbp\n\tmovq 16(%%rax), %%r12\n\tmovq 24(%%rax), %%r13\n\t"
      "movq 32(%%rax), %%r14\n\tmovq 40(%%rax), %%r15\n\t"
      "callq *%%r10\n\t"
      "movq 80(%%rsp), %%rax\n\tleaq 224(%%rax), %%rax\n\t"
      "movq %%rbx, 0(%%rax)\n\tmovq %%rbp, 8(%%rax)\n\tmovq %%r12, 16(%%rax)\n\tmovq %%r13, 24(%%rax)\n\t"
      "movq %%r14, 32(%%rax)\n\tmovq %%r15, 40(%%rax)\n\t"
#ifdef _WIN32
      "movq %%rdi, 48(%%rax)\n\tmovq %%rsi, 56(%%rax)\n\t"
      "movups %%xmm6, 64(%%rax)\n\tmovups %%xmm7, 80(%%rax)\n\tmovups %%xmm8, 96(%%rax)\n\tmovups %%xmm9, 112(%%rax)\n\t"
      "movups %%xmm10, 128(%%rax)\n\tmovups %%xmm11, 144(%%rax)\n\tmovups %%xmm12, 160(%%rax)\n\tmovups %%xmm13, 176(%%rax)\n\t"
      "movups %%xmm14, 192(%%rax)\n\tmovups %%xmm15, 208(%%rax)\n\t"
#endif
      "movq 72(%%rsp), %%rbp\n\tmovq 64(%%rsp), %%rsp\n"
      : "+d"(at)
      :
      : "rax", "rbx", "rcx", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5",
        "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "cc", "memory");
}
_Static_assert(sizeof(regs) == 224, "`call_with`");
static uint64_t controls(void) {
  uint32_t sse;
  uint16_t x87;
  __asm__ volatile("stmxcsr %0\n\tfnstcw %1" : "=m"(sse), "=m"(x87));
  return (uint64_t)x87 << 32 | (sse & ~0x3fu);
}
static void set_controls(uint64_t v) {
  uint32_t sse = (uint32_t)v;
  uint16_t x87 = (uint16_t)(v >> 32);
  __asm__ volatile("ldmxcsr %0\n\tfldcw %1" : : "m"(sse), "m"(x87));
}
#ifdef _WIN32
typedef struct { char *high, *limit, *low; } bounds;
static __attribute__((noinline)) bounds my_bounds(void) {
  bounds b;
  __asm__ volatile("movq %%gs:0x08, %0\n\tmovq %%gs:0x10, %1\n\tmovq %%gs:0x1478, %2" : "=r"(b.high), "=r"(b.limit), "=r"(b.low));
  return b;
}
static bounds on_it(void) { /* and this very call is there */
  bounds b = my_bounds();
  char here;
  CHECK(b.low < b.limit && b.limit <= &here && &here < b.high);
  return b;
}
static __attribute__((noinline)) int deep(int n, volatile char *above) { /* 64 KB each: clang makes a loop of it unless the next one writes there */
  volatile char some[64 << 10];
  some[0] = some[sizeof some - 1] = (char)n;
  if (above) above[1] = 0;
  return n ? deep(n - 1, some) + some[0] - (char)n + 1 : 1;
}
static _Atomic int g_raised;
static LONG CALLBACK sees_raised(EXCEPTION_POINTERS *e) {
  if (e->ExceptionRecord->ExceptionCode != 0xE0000A10) return EXCEPTION_CONTINUE_SEARCH;
  atomic_fetch_add(&g_raised, 1);
  return EXCEPTION_CONTINUE_EXECUTION;
}
#endif
static void naps_once(void *p) { const fjob *j = p; IS(pion_aio_sleep(j->io, j->limit & 1), 0); }
static void goes_along(fjob *j) {
  regs r[2];
#ifdef _WIN32
  bounds at = on_it();
  IS(at.high - at.low, 8 * 1024 * 1024 + 64 * 1024);
#endif
  for (int round = 0; round < 20; round++) {
    for (size_t i = 0; i < sizeof *r; i++) ((uint8_t *)&r[0])[i] = (uint8_t)(j->nth * 31 + round * 7 + (int)i + 1);
    r[1] = r[0];
    ((uint8_t *)&r[1])[0]++; /* or a call that writes nothing down would do */
    j->limit = j->nth + round;
    call_with(r, naps_once, j);
#ifndef _WIN32 /* a call there may change these */
    memcpy(&r[1].whole[6], &r[0].whole[6], sizeof *r - 6 * 8);
#endif
    CHECK(!memcmp(&r[0], &r[1], sizeof *r));
    CHECK(controls() == (uint64_t)j->a);
#ifdef _WIN32
    bounds now = on_it();
    CHECK(now.high == at.high && now.low == at.low && now.limit <= at.limit);
    if (round == 5 && j->nth % 3 == 0) {
      IS(deep(60, NULL), 61); /* 4 MB more, which the system makes as they are used */
      CHECK(my_bounds().limit < at.high - (3 << 20));
    }
    at = my_bounds();
    if (round == 10) RaiseException(0xE0000A10, 0, 0, NULL); /* one that somebody deals with */
#endif
  }
  j->got = 1;
}
static void test_fiber_goes_along(int64_t io) {
  /* To zero, without what is too small for a number, and 53 bits on the x87: nothing that somebody has by himself. */
  const uint64_t was = controls(), other = (uint64_t)0x0e7f << 32 | 0xffc0;
  enum { SOME = 20 };
  fjob j[2 * SOME];
#ifdef _WIN32
  bounds before = on_it();
  void *h = AddVectoredExceptionHandler(0, sees_raised); /* behind that of AddressSanitizer, whose own memory comes in by such exceptions */
  g_raised = 0;
#endif
  set_controls(other);
  CHECK(controls() == other);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2 * SOME; i++) { /* the later ones have the stacks of those that are over */
    j[i] = (fjob){.f = goes_along, .io = io, .a = (int64_t)other, .nth = i};
    fgo(&j[i]);
    if (i == SOME) while (!j[0].got) IS(pion_aio_sleep(io, 1), 0);
  }
  pion_aio_group_exit();
  CHECK(controls() == other);
  set_controls(was);
  for (int i = 0; i < 2 * SOME; i++) IS(j[i].got, 1);
#ifdef _WIN32
  bounds now = on_it();
  CHECK(now.high == before.high && now.low == before.low && now.limit <= before.limit);
  IS(g_raised, 2 * SOME);
  CHECK(RemoveVectoredExceptionHandler(h));
#endif
}
/* ---- Who gets a trap of the x87 ----
 * What goes wrong there while its trap is off is only noted, in a word that stays with the thread. Once the controls ask for
 * that trap, the next x87 instruction gets it, whosever it is. SSE traps for what the instruction itself does, and no more.
 * The instructions stand there themselves: with clang for MSVC a `long double` is a `double`, which SSE reckons with. */
#define X87(bits) ((uint64_t)(bits) << 32) /* where `controls` has them */
/* In the controls the first two keep their trap off. In what is noted they say that it came to that. */
enum { BY_ZERO = 4, NOT_EXACT = 32, UPWARD = 0x800 };
static _Thread_local int t_divided;
static _Atomic int g_divided_before; /* so often one that wants the trap came right behind one that divided without it */
static int noted_87(void) {
  uint16_t w;
  __asm__ volatile("fnstsw %0" : "=m"(w));
  return w & 0x3f;
}
static void divides_87(void *p) {
  fjob *j = p;
  float zero = 0;
  double inf;
  __asm__ volatile("fld1\n\tfdivs %1\n\tfstpl %0" : "=m"(inf) : "m"(zero));
  j->got = inf > 1 && noted_87() & BY_ZERO;
  t_divided = 1;
}
static void adds_87(void *p) {
  fjob *j = p;
  float one = 1;
  double two;
  __asm__ volatile("fld1\n\tfadds %1\n\tfstpl %0" : "=m"(two) : "m"(one));
  j->got = two == 2 && controls() == (uint64_t)j->a;
  if (t_divided) atomic_fetch_add(&g_divided_before, 1);
  t_divided = 0;
}
/* With several cores as a task of another caller, with one as a task that forgets to put the controls back. */
static void divides_untrapped(fjob *j) {
  set_controls((controls() | X87(BY_ZERO)) ^ X87(UPWARD));
  if (g_cores > 1) CHECK(pion_aio_test_guest_fp());
  divides_87(j);
}
static void adds_trapped(fjob *j) { adds_87(j); }
#ifdef __linux__
static _Atomic int g_trapped;
static void is_trapped(int n, siginfo_t *i, void *c) {
  (void)n, (void)i;
  ((ucontext_t *)c)->uc_mcontext.fpregs->swd &= 0x7f00; /* or it comes again and again */
  atomic_fetch_add(&g_trapped, 1);
}
/* The trap comes at the next x87 instruction, which is not here. It is the one for what is not exact: any other leaves the number in
 * the x87's registers, and the same test later in this program, on epoll, then divides wrongly. */
static void rounds_last(fjob *j) {
  long double fine = 0x1.000000000000001p0L; /* too fine for a `double` */
  double less;
  set_controls(controls() ^ X87(UPWARD));
  __asm__ volatile("fldt %1\n\tfstpl %0" : "=m"(less) : "m"(fine));
  j->got = 1;
}
#endif
static void test_fiber_traps(int64_t io) {
  const uint64_t was = controls(), of[2] = {was, was & ~X87(BY_ZERO)};
  fjob j[64];
  __asm__ volatile("fnclex");
  atomic_store(&g_divided_before, 0);
  if (g_cores > 1) {
    set_controls(of[1]);
    for (int round = 0; atomic_load(&g_divided_before) < 100; round++) {
      SAY_WHY(round == 100, "only %d came right behind one that divided\n", atomic_load(&g_divided_before));
      IS(pion_aio_group_enter(io), 0);
      for (int i = 0; i < 64; i++) { j[i] = (fjob){.f = i & 1 ? adds_trapped : divides_untrapped, .io = io, .a = (int64_t)of[1]}; fgo(&j[i]); }
      pion_aio_group_exit();
      for (int i = 0; i < 64; i++) IS(j[i].got, 1);
    }
    set_controls(was);
    return;
  }
  for (int i = 0; i < 2; i++) { /* the caller goes on behind the task */
    set_controls(of[i]);
    j[0] = (fjob){.f = divides_untrapped, .io = io};
    j[1] = (fjob){.a = (int64_t)of[i]};
    IS(pion_aio_group_enter(io), 0);
    fgo(&j[0]);
    pion_aio_group_exit();
    IS(noted_87() & BY_ZERO, i ? 0 : BY_ZERO); /* what nobody here wants a trap for stays noted */
    adds_87(&j[1]);
    for (int k = 0; k < 2; k++) IS(j[k].got, 1);
    __asm__ volatile("fnclex");
  }
  atomic_store(&g_divided_before, 0);
  for (int round = 0; !atomic_load(&g_divided_before); round++) { /* a thread kept for io.blocking goes from one caller to the next */
    int i = round & 1;
    void *cell = &j[i];
    SAY_WHY(round == 1000, "no call was on the thread of the one before\n");
    set_controls(of[i]);
    j[i] = (fjob){.a = (int64_t)of[i]};
    IS(pion_aio_group_enter(io), 0);
    pion_aio_blocking((void *)(uintptr_t)(i ? adds_87 : divides_87), &cell);
    pion_aio_group_exit();
    IS(j[i].got, 1);
  }
#ifdef __linux__
  /* A trap that is still to come for the task itself does come, though the caller wants the same one. */
  struct sigaction to = {.sa_sigaction = is_trapped, .sa_flags = SA_SIGINFO}, old;
  CHECK(!sigaction(SIGFPE, &to, &old));
  atomic_store(&g_trapped, 0);
  set_controls(was & ~X87(NOT_EXACT));
  j[0] = (fjob){.f = rounds_last, .io = io};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j[0]);
  pion_aio_group_exit();
  IS(j[0].got, 1);
  IS(atomic_load(&g_trapped), 1);
  CHECK(!sigaction(SIGFPE, &old, NULL));
#endif
  set_controls(was);
}
#endif

/* ---- Something ends the wait for a connection ----
 * by another thread, at the two moments when that is hardest: the system has been asked and the task has not stopped yet, and
 * it has answered and the task has not gone on yet. In the second one what was waited for is there, too. Then either may
 * win, but the cancel is told once, and nothing is left open. */
enum { BY_CANCEL, BY_CLOSE, BY_SHUTDOWN, BY_ALL };
static struct {
  _Atomic int at;           /* at which moment; 0: that was */
  int by;
  int64_t io, h, last;      /* `last`: `shutdown` closes it behind all others */
  _Atomic int64_t task;
  _Atomic int now, done;
} g_end;
static void *ends_wait(void *p) {
  UNTIL(atomic_load(&g_end.now));
  if (g_end.by == BY_CANCEL) pion_aio_task_cancel(atomic_load(&g_end.task));
  if (g_end.by == BY_CLOSE) pion_aio_close(g_end.io, g_end.h);
  atomic_store(&g_end.done, 1);
  if (g_end.by == BY_SHUTDOWN) IS(pion_aio_shutdown(g_end.io), 0);
  return p;
}
static void ends_right_then(int32_t at) {
  if (!at || at != atomic_load(&g_end.at)) return;
  atomic_store(&g_end.at, 0);
  atomic_store(&g_end.now, 1);
  UNTIL(atomic_load(&g_end.done) && (g_end.by != BY_SHUTDOWN || pion_aio_port(g_end.io, g_end.last) < 0));
}
static void waits_client(fjob *j) {
  j->got = pion_aio_accept(j->io, j->a, 20000);
  if (j->got > 0) pion_aio_close(j->io, j->got);
  j->waits = pion_aio_check(j->io);
}
static void waits_bytes(fjob *j) {
  char p[4];
  j->got = pion_aio_recv(j->io, j->a, p, 4, 20000);
  j->waits = pion_aio_check(j->io);
}
static void waits_room(fjob *j) {
  static char much[32 << 20];
  j->got = pion_aio_send(j->io, j->a, much, sizeof much, 20000);
  j->waits = pion_aio_check(j->io);
}
static void waits_answer(fjob *j) {
  j->got = pion_aio_connect(j->io, "127.0.0.1", 9, j->nth, 20000);
  j->waits = pion_aio_check(j->io);
}
static void *reads_on(void *p) {
  static char much[1 << 16];
  while (get(*(int *)p, much, sizeof much) > 0) {}
  return p;
}
static void test_fiber_ended(void) {
  static const struct { const char *what; void (*f)(fjob *); } ways[] = {{"a client", waits_client}, {"bytes", waits_bytes}, {"room", waits_room}, {"an answer", waits_answer}};
  static const char *by[] = {"a cancel", "a close", "`shutdown`"};
  for (int way = 0; way < 4; way++) for (int at = 12; at <= 13; at++) for (int k = 0; k < BY_ALL; k++) {
    if (way == 3 && (at == 13 || k == BY_CLOSE)) continue; /* nobody has it yet, and the answer may be there before it is asked for */
    if (getenv("SHOW")) fprintf(stderr, "%s, ended by %s when the system %s\n", ways[way].what, by[k], at == 12 ? "was asked" : "had answered");
    int raw = -1;
    int64_t io = pion_aio_open(PION_AIO_FIBERS, 100), l = pion_aio_listen(io, "127.0.0.1", 9, 0), c = way % 3 ? pair(io, l, &raw) : l;
    pthread_t t, reader;
    CHECK(io > 0 && l > 0 && c > 0);
    g_end.by = k, g_end.io = io, g_end.h = c, g_end.last = pion_aio_listen(io, "127.0.0.1", 9, 0);
    atomic_store(&g_end.now, 0);
    atomic_store(&g_end.done, 0);
    fjob j = {.f = ways[way].f, .io = io, .a = c, .nth = 1}; /* nobody has that port: Windows asks again for 2 s */
    CHECK(!pthread_create(&t, NULL, ends_wait, NULL));
    IS(pion_aio_group_enter(io), 0);
    atomic_store(&g_end.at, at == 12 ? 12 : 0);
    pion_aio_test_gap(ends_right_then);
    fgo(&j);
    atomic_store(&g_end.task, j.id);
    if (at == 13) {
      do IS(pion_aio_sleep(io, 1), 0);
      while (pion_aio_test_ready() > 0); /* it waits by now: one sleep may be over before it got there, where the system holds this thread up */
      atomic_store(&g_end.at, 13);
      if (way == 0) raw = raw_to(pion_aio_port(io, l));
      if (way == 1) CHECK(put(raw, "abcd", 4) == 4);
      if (way == 2) CHECK(!pthread_create(&reader, NULL, reads_on, &raw));
    }
    pion_aio_group_exit();
    int never = atomic_exchange(&g_end.at, 0); /* it did not have to wait */
    atomic_store(&g_end.now, 1);
    CHECK(!pthread_join(t, NULL));
    pion_aio_test_gap(NULL);
    if (getenv("SHOW")) fprintf(stderr, "  it answers %lld, and the next call %d\n", (long long)j.got, j.waits);
    if (never) CHECK(way == 3 && j.got == -ECONNREFUSED && !j.waits);
    else if (j.got == PION_AIO_E_CLOSED) CHECK(k == BY_SHUTDOWN ? j.waits == PION_AIO_E_CANCELED : k == BY_CLOSE && !j.waits);
    else if (j.got == PION_AIO_E_CANCELED) CHECK(k != BY_CLOSE && (k == BY_SHUTDOWN || !j.waits)); /* told once */
    else {
      CHECK(way == 3 ? j.got == -ECONNREFUSED : at == 13 && (way < 2 ? j.got > 0 : j.got == 0)); /* what came was faster, or all of it went */
      IS(j.waits, k == BY_CLOSE ? 0 : PION_AIO_E_CANCELED);
    }
    if (k != BY_SHUTDOWN) {
      pion_aio_close(io, c);
      pion_aio_close(io, l);
      IS(pion_aio_shutdown(io), 0);
    }
    if (way == 2 && at == 13) CHECK(!pthread_join(reader, NULL));
    if (raw >= 0) hang_up(raw);
  }
}

/* At one connection a task waits for a byte and another one for room. Each hears of what it waits for, whoever of them began and
 * whatever comes first, also when the one that began gives up: Windows tells only that one of anything. */
static _Atomic int32_t g_waiting;
static void counts_waiting(int32_t at) { if (at == 12) atomic_fetch_add(&g_waiting, 1); }
static void test_fiber_both_ways(int64_t io) {
  enum { A_BYTE, ROOM, GIVES_UP, YET = 99 };
  static char some[1 << 16];
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  pion_aio_test_gap(counts_waiting);
  for (int began = A_BYTE; began <= ROOM; began++) for (int first = A_BYTE; first <= GIVES_UP; first++) {
    int raw;
    int64_t c = pair(io, l, &raw);
    fjob j[] = {{.f = waits_bytes, .io = io, .a = c, .got = YET}, {.f = waits_room, .io = io, .a = c, .got = YET}};
    no_wait(raw);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 2; i++) {
      int32_t before = atomic_load(&g_waiting);
      fgo(&j[began ^ i]);
      while (atomic_load(&g_waiting) == before) IS(pion_aio_sleep(io, 1), 0);
    }
    if (first == GIVES_UP) {
      pion_aio_task_cancel(j[began].id);
      while (j[began].got == YET) IS(pion_aio_sleep(io, 1), 0);
      IS(j[began].got, PION_AIO_E_CANCELED);
    }
    for (int i = first == GIVES_UP; i < 2; i++) {
      int what = first == GIVES_UP ? !began : first ^ i;
      if (what == A_BYTE) IS(put(raw, "x", 1), 1);
      while (j[what].got == YET) if (what == A_BYTE || get(raw, some, sizeof some) < 0) IS(pion_aio_sleep(io, 1), 0);
      IS(j[what].got, what == A_BYTE);
    }
    pion_aio_group_exit();
    hang_up(raw);
    pion_aio_close(io, c);
  }
  pion_aio_test_gap(NULL);
  pion_aio_close(io, l);
}
/* As `test_bytes_once`, with tasks that are no threads. */
static void takes_its_way(fjob *j) { j->got = takes_bytes(j->io, j->a, j->limit, j->nth); }
static void test_fiber_bytes_once(int64_t io) {
  const int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  for (int way = 0; way < TAKES; way++) {
    int raw;
    const int64_t c = pair(io, l, &raw);
    fjob j[TAKERS];
    pthread_t t;
    IS(pion_aio_group_enter(io), 0);
    CHECK(!pthread_create(&t, NULL, puts_bytes, &raw));
    for (int i = 0; i < TAKERS; i++) { j[i] = (fjob){.f = takes_its_way, .io = io, .a = c, .limit = way, .nth = i, .got = 1}; fgo(&j[i]); }
    pion_aio_group_exit();
    CHECK(!pthread_join(t, NULL));
    for (int i = 0; i < TAKERS; i++) IS(j[i].got, 0);
    came_once(0, way, OF_EACH);
    hang_up(raw);
    pion_aio_close(io, c);
  }
  pion_aio_close(io, l);
}
static void gives_its_way(fjob *j) { gives_bytes(j->io, j->a, j->limit, j->nth); j->got = 0; }
static void test_fiber_bytes_sent_once(int64_t io) {
  const int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  for (int way = 0; way < TAKES; way++) {
    int raw;
    const int64_t c = pair(io, l, &raw);
    fjob j[TAKERS];
    pthread_t t;
    CHECK(!pthread_create(&t, NULL, gets_bytes, &raw));
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < TAKERS; i++) { j[i] = (fjob){.f = gives_its_way, .io = io, .a = c, .limit = way, .nth = i, .got = 1}; fgo(&j[i]); }
    pion_aio_group_exit();
    for (int i = 0; i < TAKERS; i++) IS(j[i].got, 0);
    pion_aio_close(io, c);
    CHECK(!pthread_join(t, NULL));
    came_once(1, way, OF_EACH_SENT);
    hang_up(raw);
  }
  pion_aio_close(io, l);
}
#ifdef _WIN32
/* AFD may answer only one question. All the readers have to see the end of a stream, and where the peer sends one
 * byte for each, they must all get theirs before it closes. More readers than fit behind one handle of AFD's. */
static void test_fiber_readers(int64_t io) {
  enum { N = 70 };
  pion_aio_test_gap(counts_waiting);
  for (int data = 0; data <= 1; data++) {
    int raw;
    int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), c = pair(io, l, &raw);
    fjob j[N];
    IS(pion_aio_group_enter(io), 0);
    int32_t before = atomic_load(&g_waiting);
    for (int i = 0; i < N; i++) { j[i] = (fjob){.f = hears_one, .io = io, .a = c}; fgo(&j[i]); }
    while (atomic_load(&g_waiting) - before < N) IS(pion_aio_sleep(io, 1), 0);
    if (data) {
      char bytes[N] = {0};
      IS(put(raw, bytes, N), N);
    } else hang_up(raw);
    pion_aio_group_exit();
    for (int i = 0; i < N; i++) IS(j[i].got, data);
    if (data) hang_up(raw);
    pion_aio_close(io, c);
    pion_aio_close(io, l);
  }
  pion_aio_test_gap(NULL);
}
/* A wait that is over early takes back what it asked the system, or each one on a quiet connection would leave something. */
static void waits_short(fjob *j) {
  char x;
  IS(pion_aio_recv(j->io, j->a, &x, 1, 1 + j->nth % 3), PION_AIO_E_TIMED_OUT);
  j->got = 1;
}
static void test_fiber_takes_back(int64_t io) {
  int raw;
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), c = pair(io, l, &raw);
  fjob j[100];
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 100; i++) { j[i] = (fjob){.f = waits_short, .io = io, .a = c, .nth = i}; fgo(&j[i]); }
  for (int i = 0; i < 100; i++) while (!j[i].got) IS(pion_aio_sleep(io, 1), 0);
  for (int i = 0; i < 1000 && pion_aio_test_asked(0); i++) IS(pion_aio_sleep(io, 1), 0); /* the system says so of each */
  IS(pion_aio_test_asked(0), 0);
  IS(pion_aio_test_asked(1), 0); /* and the next one may have it */
  pion_aio_group_exit();
  pion_aio_close(io, c);
  pion_aio_close(io, l);
  hang_up(raw);
}
#include "pion_aio_notes_test.h"
#endif

static int64_t memory_taken(void) { /* of addresses that may be written to; on Windows of memory that was promised */
#ifdef _WIN32
  PROCESS_MEMORY_COUNTERS i;
  CHECK(K32GetProcessMemoryInfo(GetCurrentProcess(), &i, sizeof i));
  return (int64_t)i.PagefileUsage;
#elif defined(__APPLE__)
  struct mach_task_basic_info i;
  mach_msg_type_number_t n = MACH_TASK_BASIC_INFO_COUNT;
  CHECK(task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&i, &n) == KERN_SUCCESS);
  return (int64_t)i.virtual_size;
#else
  long all = 0;
  FILE *f = fopen("/proc/self/statm", "r");
  CHECK(f && fscanf(f, "%*d %*d %*d %*d %*d %ld", &all) == 1);
  fclose(f);
  return all * (int64_t)sysconf(_SC_PAGESIZE);
#endif
}
static void uses_stack(fjob *j) {
  static _Atomic int64_t began;
  volatile char some[256] = {0};
  some[j->a & 255] = 1;
  for (int64_t round = (atomic_fetch_add(&began, 1) / 16 + 1) * 16; atomic_load(&began) < round;) IS(pion_aio_sleep(j->io, 1), 0); /* as many stacks in each */
  j->got = some[j->a & 255];
}
static void test_fiber_memory(int64_t io) {
  fjob j[16];
  int64_t before = 0;
  for (int round = 0; round < 12; round++) {
    if (round == 2) before = memory_taken();
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 16; i++) { j[i] = (fjob){.f = uses_stack, .io = io, .a = i}; fgo(&j[i]); }
    pion_aio_group_exit();
    for (int i = 0; i < 16; i++) IS(j[i].got, 1);
  }
  CHECK(memory_taken() - before < 60 << 20);
}
/* Letting go of what a task held may take time, or wait: whoever waits for the task's group or for the end of the Io waits
 * for that too, a cancel then finds no task any more, and yet there is room for the next one. */
static void lets_go(void *o) { (void)o; __wrap_pion_sleep_ms(NULL, 1); }
static void ends_soon(fjob *j) { j->got = pion_aio_sleep(j->io, 1); }
static void *cancels_some(void *p) {
  fjob *j = p;
  usleep(3000);
  for (int i = 0; i < 8; i += 2) pion_aio_task_cancel(j[i].id);
  return NULL;
}
static void *shuts(void *p) {
  fjob *of = p;
  usleep(1000 + 500 * (unsigned)of->a);
  IS(pion_aio_shutdown(of->io), 0);
  of->got = g_held;
  return NULL;
}
static void ends_and_tells(void *p) { fjob *j = p; pion_aio_task_end(); __wrap_pion_chan_close(j->in); }
static _Atomic int64_t g_ends;
static void ends_from_inside(void *o) {
  (void)o;
  int64_t io = atomic_load(&g_ends);
  if (io > 0) atomic_store(&g_ends, pion_aio_shutdown(io));
}
/* The group's one place is taken. A refused start leaves the closure with the caller. */
static void try_another(fjob *j) {
  fjob next = {.f = ends_soon, .io = j->io, .got = -1};
  IS(g_held, 2); /* this task and its caller */
  IS(pion_aio_group_enter(j->io), 0);
  IS(pion_aio_start(j->io, (void *)(uintptr_t)fjob_run, &next), PION_AIO_E_NO_CONCURRENCY);
  IS(g_held, 2);
  pion_aio_group_exit();
  IS(next.got, -1);
  j->got = 1;
}
static void test_transfer(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 1);
  CHECK(io > 0);
  fjob j = {.f = try_another, .io = io};
  IS(g_held, 0);
  pion_rc_inc(&j);
  IS(pion_aio_start(io, (void *)(uintptr_t)fjob_run, &j), PION_AIO_E_INVALID);
  IS(g_held, 1);
  IS(pion_aio_group_enter(io), 0);
  IS(pion_aio_start(io, (void *)(uintptr_t)fjob_run, &j), 0);
  pion_aio_group_exit();
  IS(j.got, 1);
  IS(g_held, 1);
  pion_rc_dec(&j);
  IS(g_held, 0);
  IS(pion_aio_shutdown(io), 0);
}
static void shared_job(fjob *j) { j->got++; }
/* With several cores each group enters multi-threaded mode once, but freezes both closures. */
static void test_share(int64_t io) {
  for (int round = 0; round < 2; round++) {
    unsigned enters = t_enters, freezes = t_freezes;
    IS(pion_aio_group_enter(io), 0);
    fjob j = {.f = shared_job, .io = io};
    IS(pion_aio_start(io, (void *)(uintptr_t)fjob_run, &j), 0);
    IS(t_enters - enters, g_cores > 1);
    IS(t_freezes - freezes, g_cores > 1);
    if (g_cores > 1) {
      IS(t_at_freeze, t_enters);
      CHECK(t_frozen == &j);
    }
    fgo(&j);
    pion_aio_group_exit();
    IS(j.got, 2);
    IS(t_enters - enters, g_cores > 1);
    IS(t_freezes - freezes, g_cores > 1 ? 2 : 0);
  }
}
static void test_fiber_let_go(int64_t io) {
  fjob j[8];
  pthread_t t;
  int64_t v;
  IS(g_held, 0);
  atomic_store(&g_on_dec, lets_go);
  for (int round = 0; round < 12; round++) {
    int way = round % 3;
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 8; i++) { j[i] = (fjob){.f = way && i % 2 == 0 ? sleeps : ends_soon, .io = io}; fgo(&j[i]); }
    if (way == 1) CHECK(!pthread_create(&t, NULL, cancels_some, j));
    if (way == 2) {
      IS(pion_aio_sleep(io, 3), 0);
      IS(pion_aio_group_cancel(io), 0);
      IS(g_held, 0);
    }
    pion_aio_group_exit();
    IS(g_held, 0);
    if (way == 1) CHECK(!pthread_join(t, NULL));
    for (int i = 0; i < 8; i++) CHECK(way && i % 2 == 0 ? j[i].got == PION_AIO_E_CANCELED : !j[i].got || (way == 2 && j[i].got == PION_AIO_E_CANCELED));
  }
  for (int round = 0; round < 6; round++) {
    int64_t other = pion_aio_open(PION_AIO_FIBERS, 8);
    fjob of = {.io = other, .a = round};
    IS(pion_aio_group_enter(other), 0);
    CHECK(!pthread_create(&t, NULL, shuts, &of));
    for (int i = 0; i < 8; i++) {
      j[i] = (fjob){.f = ends_soon, .io = other};
      fbegin(j[i].io, &j[i], fjob_run);
      if (j[i].id < 0) { IS(j[i].id, PION_AIO_E_CLOSED); break; }
    }
    pion_aio_group_exit();
    CHECK(!pthread_join(t, NULL));
    IS(of.got, 0);
  }
  int64_t one = pion_aio_open(PION_AIO_FIBERS, 1);
  IS(pion_aio_group_enter(one), 0); /* it would wait for itself */
  j[0] = (fjob){.f = ends_soon, .io = one};
  atomic_store(&g_ends, one);
  atomic_store(&g_on_dec, ends_from_inside);
  fbegin(j[0].io, &j[0], fjob_run);
  CHECK(j[0].id > 0);
  pion_aio_group_exit();
  atomic_store(&g_on_dec, lets_go);
  IS(atomic_load(&g_ends), PION_AIO_E_STUCK);
  IS(pion_aio_group_enter(one), 0);
  chan *c[8]; /* a task may still be about to leave its own when the next one begins */
  for (int i = 0; i < 8; i++) {
    c[i] = CHAN(1);
    j[i] = (fjob){.io = one, .in = c[i]};
    fbegin(j[i].io, &j[i], ends_and_tells);
    CHECK(j[i].id > 0);
    IS(__wrap_pion_chan_recv(c[i], &v), 0);
  }
  pion_aio_group_exit();
  IS(pion_aio_shutdown(one), 0);
  atomic_store(&g_on_dec, NULL);
  for (int i = 0; i < 8; i++) pion_rc_dec(c[i]);
}

/* ---- `io.take` and `io.put`, with tasks of every kind ---- */
static int64_t soft(int64_t io, chan *c, int sends, int64_t *v) {
  for (;;) {
    int64_t ms = sends ? pion_aio_chan_send(io, c, *v) : pion_aio_chan_recv(io, c, v);
    if (ms <= 0) return ms ? ms : 1;
    IS(ms, INT64_MAX);
    int32_t r = sends ? __wrap_pion_chan_try_send(c, *v) : __wrap_pion_chan_recv_timeout(c, 0, v);
    if (r >= 0) return r;
  }
}
static void softly(fjob *j) { int64_t v = 7; j->got = soft(j->io, j->in, j->limit, &v); }
static void softly_after_one(fjob *j) {
  while (!j->id) nap(1); /* on a thread of its own it may be faster */
  pion_aio_task_cancel(j->id);
  softly(j);
  IS(j->got, PION_AIO_E_CANCELED);
  softly(j);
}
static void test_soft_handed_on(int64_t io, int sends) {
  chan *c = CHAN(1);
  fjob j[2] = {{.f = softly, .io = io, .in = c, .limit = sends, .got = 2}, {.f = softly, .io = io, .in = c, .limit = sends}};
  int64_t v;
  if (sends) IS(__wrap_pion_chan_send(c, 1), 1);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) {
    fgo(&j[i]);
    IS(pion_aio_sleep(io, 2), 0);
  }
  /* The first is told of a cancel and is the one that the channel wakes: that wake is the second one's. */
  pion_aio_task_cancel(j[0].id);
  IS(sends ? __wrap_pion_chan_recv(c, &v) : __wrap_pion_chan_send(c, 7), 1);
  while (j[0].got == 2) IS(pion_aio_sleep(io, 1), 0);
  if (j[0].got == 1) IS(sends ? __wrap_pion_chan_recv(c, &v) : __wrap_pion_chan_send(c, 7), 1); /* it was faster */
  else IS(j[0].got, PION_AIO_E_CANCELED);
  pion_aio_group_exit();
  IS(j[1].got, 1);
  IS(chan_holds(c), sends);
  pion_rc_dec(c);
}
static void *shuts_soon(void *p) { nap(5); IS(pion_aio_shutdown(*(int64_t *)p), 0); return NULL; }
/* A cancel right between the look and the wait, before there is anything that could wake the task; and from another thread
 * even later, once the channel has looked too: from there on nobody does until something wakes it. */
static _Atomic int64_t g_to_cancel;
static _Atomic int32_t g_cancel_at;
static _Atomic int g_blind; /* had nothing to be woken with, and looked now and then */
static void *cancels_it(void *id) { pion_aio_task_cancel(*(int64_t *)id); return id; }
static void cancels_then(int32_t at) {
  int64_t id;
  pthread_t t;
  if (at == 11) g_blind++;
  if (at != g_cancel_at || !(id = atomic_exchange(&g_to_cancel, 0))) return;
  if (at == 16) pion_aio_task_cancel(id);
  else CHECK(!pthread_create(&t, NULL, cancels_it, &id) && !pthread_join(t, NULL));
}
static void hears_too_late(fjob *j) {
  int64_t v;
  while (!j->id) nap(1); /* on a thread of its own it may be faster */
  g_cancel_at = j->limit ? 10 : 16;
  atomic_store(&g_to_cancel, j->id);
  IS(j->a ? pion_aio_chan_send(j->io, j->in, 2) : pion_aio_chan_recv(j->io, j->in, &v), INT64_MAX);
  j->got = j->a ? pion_aio_chan_send(j->io, j->in, 2) : pion_aio_chan_recv(j->io, j->in, &v);
}
static void test_soft(int64_t io) {
  for (int round = 0; round < 40; round++) test_soft_handed_on(io, round & 1);
  pion_aio_test_gap(cancels_then);
  for (int sends = 0; sends < 2; sends++) {
    chan *c = CHAN(1);
    if (sends) {
      IS(__wrap_pion_chan_send(c, 1), 1);
    }
    for (int later = 0; later < 3; later++) {
      pion_aio_test_move_all(later == 2); /* its thread hears of it while the task stops, for the first time that it does */
      fjob late = {.f = hears_too_late, .io = io, .in = c, .limit = later, .a = sends};
      IS(pion_aio_group_enter(io), 0);
      fgo(&late);
      pion_aio_group_exit();
      IS(late.got, PION_AIO_E_CANCELED);
      IS(g_to_cancel + g_blind, 0);
    }
    if (sends) {
      int64_t v;
      IS(__wrap_pion_chan_recv(c, &v), 1); IS(v, 1);
    }
    pion_rc_dec(c);
  }
  pion_aio_test_move_all(0);
  pion_aio_test_gap(NULL);
  /* Nobody sends: the end of the `Io` ends the wait, also of one that was told of a cancel before, and so does that of the channel. */
  chan *c = CHAN(1);
  int64_t other = io_open(4);
  fjob j = {.f = softly, .io = other, .in = c}, after = {.f = softly_after_one, .io = other, .in = c};
  pthread_t t;
  IS(pion_aio_group_enter(other), 0);
  fgo(&j);
  fgo(&after);
  CHECK(!pthread_create(&t, NULL, shuts_soon, &other));
  pion_aio_group_exit();
  CHECK(!pthread_join(t, NULL));
  CHECK(j.got == PION_AIO_E_CANCELED || j.got == PION_AIO_E_CLOSED);
  IS(after.got, PION_AIO_E_CLOSED);
  j = (fjob){.f = softly, .io = io, .in = c};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  IS(pion_aio_sleep(io, 2), 0);
  __wrap_pion_chan_close(c);
  pion_aio_group_exit();
  IS(j.got, 0);
  pion_rc_dec(c);
}
#ifdef __linux__
/* The same with a small send. With several cores it may ask the ring before it waits, for whether others can go on (`fast_send_tries`), and its thread
 * hears there what others told it. A cancel that had come by then was gone, and the send waited until its peer read. So one sends twice in one turn
 * here, the second time where there is no room. In between somebody cancels the one beside it, or there would be nothing to hear. And as the thread
 * hears of that, it is canceled itself (`cancels_then`). */
typedef struct { int64_t room, full; fjob *beside; _Atomic int asleep, over; } told_send;
static void told_beside(fjob *j) {
  pion_aio_stay(1);
  atomic_store(&((told_send *)(uintptr_t)j->a)->asleep, 1);
  j->got = pion_aio_sleep(j->io, 20000);
  pion_aio_stay(-1);
}
static void told_sends(fjob *j) {
  told_send *a = (told_send *)(uintptr_t)j->a;
  static const uint8_t some[64];
  int64_t beside = a->beside->id;
  int32_t turn;
  pthread_t t;
  pion_aio_stay(1);
  IS(pion_aio_sleep(j->io, 1), 0);
  do { /* until nobody wants to go first, or the next one would be the first in a turn, which never asks by the clock */
    turn = pion_aio_test_switches();
    IS(pion_aio_send(j->io, a->room, some, 1, 20000), 0);
  } while (pion_aio_test_switches() != turn);
  for (int64_t end = now_us() + 100; now_us() < end;) {} /* and behind this it does */
  CHECK(!pthread_create(&t, NULL, cancels_it, &beside) && !pthread_join(t, NULL));
  atomic_store(&g_to_cancel, j->id);
  j->got = pion_aio_send(j->io, a->full, some, sizeof some, 20000);
  atomic_store(&a->over, 1);
  pion_aio_stay(-1);
}
static void test_fiber_fast_send_told(void) {
  static const uint8_t lots[65536];
  int reads, never;
  pion_aio_test_get_on(1); /* all of them stay at this thread */
  pion_aio_test_takes(0);
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 8, 2), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  told_send a = {.room = pair(io, l, &reads), .full = pair(io, l, &never)};
  fjob beside = {.f = told_beside, .io = io, .a = (int64_t)(uintptr_t)&a}, sends = {.f = told_sends, .io = io, .a = (int64_t)(uintptr_t)&a};
  little_room(a.full);
  for (int full = 0; full < 6;) { /* nothing goes in for a while: the other side may say up to 40 ms late what has come */
    if (send(pion_aio_test_fd(a.full), lots, sizeof lots, MSG_DONTWAIT | MSG_NOSIGNAL) > 0) full = 0;
    else { full++; nap(10); }
  }
  a.beside = &beside;
  g_cancel_at = 24;
  pion_aio_test_gap(cancels_then);
  IS(pion_aio_group_enter(io), 0);
  fgo(&beside);
  while (!atomic_load(&a.asleep) || pion_aio_test_ready()) IS(pion_aio_check(io), 0);
  fgo(&sends);
  for (int i = 0; i < 5000 && !atomic_load(&a.over); i++) IS(pion_aio_sleep(io, 1), 0);
  IS(atomic_load(&a.over), 1); /* long before its limit */
  pion_aio_group_exit();
  IS(sends.got, PION_AIO_E_CANCELED);
  IS(beside.got, PION_AIO_E_CANCELED);
  IS(g_to_cancel, 0);
  pion_aio_test_gap(NULL);
  pion_aio_close(io, a.room);
  pion_aio_close(io, a.full);
  hang_up(reads);
  hang_up(never);
  pion_aio_close(io, l);
  IS(pion_aio_shutdown(io), 0);
  pion_aio_test_get_on(0);
  pion_aio_test_takes(1);
}
#endif
/* A thread without tasks has none to lose, so it never asks what became of them. With each message of a `Channel` between two threads it did so
 * twice, on its way through a dozen calls, and that took a third longer. What it says to one through `io` does not even come to the gate. */
static void passes_by(fjob *j) {
  int raw;
  int64_t v = 0, c = pair(j->io, j->a, &raw);
  char p[1];
  int32_t asked = pion_aio_test_lates();
  for (int64_t i = 1; i < 10; i++) {
    int32_t calls = pion_aio_test_calls();
    IS(pion_aio_chan_send(j->io, j->in, i), 0);
    IS(pion_aio_chan_recv(j->io, j->in, &v), 0); IS(v, i);
    IS(pion_aio_test_calls(), calls);
    IS(__wrap_pion_chan_send(j->in, i), 1);
    IS(__wrap_pion_chan_recv(j->in, &v), 1);
    IS(__wrap_pion_chan_try_send(j->in, i), 1);
    IS(__wrap_pion_chan_recv_timeout(j->in, 0, &v), 1);
    IS(pion_aio_send(j->io, c, "a", 1, -1), 0);
    IS(put(raw, "b", 1), 1);
    IS(pion_aio_recv(j->io, c, p, 1, -1), 1);
  }
  IS(pion_aio_test_lates(), asked);
  hang_up(raw);
  pion_aio_close(j->io, c);
}
static void test_passes_by(int64_t io, int64_t l) {
  fjob j = {.f = passes_by, .io = io, .a = l, .in = CHAN(1)};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_group_exit();
  pion_rc_dec(j.in);
}

/* Many wait for the same: the one that waits longest gets it, whoever left before, and nobody has to go past the others. */
#define CROWD 300
static _Atomic int64_t g_came;
static void in_crowd(fjob *j) {
  int64_t v = -1;
  if (j->limit) IS(__wrap_pion_chan_recv_timeout(j->in, 1, &v), -1);
  else IS(__wrap_pion_chan_recv(j->in, &v), 1);
  j->got = j->limit ? v : g_came++;
}
static void to_crowd(fjob *j) { IS(__wrap_pion_chan_send(j->in, j->a), 1); }
static void test_fiber_crowd(int64_t io) {
  static fjob j[CROWD];
  static chan *own[CROWD];
  chan *c = CHAN(1);
  int64_t passed = pion_aio_test_passed(), v;
  int32_t leaves = 0;
  g_came = 0;
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < CROWD; i++) {
    /* The first, the last, one alone in the middle and two in a row leave. */
    int limit = !i || i == CROWD - 1 || i == 100 || i == 200 || i == 201;
    leaves += limit;
    j[i] = (fjob){.f = in_crowd, .io = io, .in = c, .limit = limit};
    fgo(&j[i]);
  }
  for (int i = 0; i < CROWD; i++)
    while (j[i].limit && j[i].got != -1) IS(pion_aio_sleep(io, 1), 0);
  pion_aio_test_tick(1000); /* turns are short here, however long the machine takes for them: else many are called at once, and the last of these goes on first (`long_way`) */
  for (int i = leaves; i < CROWD; i++) IS(__wrap_pion_chan_send(c, i), 1);
  pion_aio_group_exit();
  pion_aio_test_tick(0);
  for (int i = 0, n = 0; i < CROWD; i++)
    if (!j[i].limit) IS(j[i].got, n++);
  /* The same with those that send. */
  IS(__wrap_pion_chan_send(c, -1), 1);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < CROWD; i++) {
    j[i] = (fjob){.f = to_crowd, .io = io, .in = c, .a = i};
    fgo(&j[i]);
  }
  IS(pion_aio_sleep(io, 1), 0);
  for (int i = -1; i < CROWD; i++) { IS(__wrap_pion_chan_recv(c, &v), 1); IS(v, i); }
  pion_aio_group_exit();
  /* Each for one of its own. */
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < CROWD; i++) {
    own[i] = CHAN(1);
    j[i] = (fjob){.f = in_crowd, .io = io, .in = own[i]};
    fgo(&j[i]);
  }
  IS(pion_aio_sleep(io, 1), 0);
  for (int i = CROWD; i-- > 0;) IS(__wrap_pion_chan_send(own[i], i), 1);
  pion_aio_group_exit();
  for (int i = 0; i < CROWD; i++) pion_rc_dec(own[i]);
  passed = pion_aio_test_passed() - passed;
  if (passed >= CROWD) fprintf(stderr, "went past %lld that wait for something else\n", (long long)passed);
  CHECK(passed < CROWD);
  pion_rc_dec(c);
}
#include "pion_aio_chan_test.h"
#ifdef __APPLE__
/* Nobody whose sleep somebody waits for sleeps in what may end late there (`poll_until`), a thread as little as a task. The clock
 * would not tell: now and then that ends in time too. */
static int32_t sleeps_in_each(int64_t io, chan *none) {
  int32_t late = pion_aio_test_late_sleeps();
  int64_t v, from = now_us();
  IS(pion_aio_sleep(io, 2), 0);
  __wrap_pion_sleep_ms(NULL, 2);
  IS(__wrap_pion_chan_recv_timeout(none, 2, &v), -1);
  CHECK(now_us() - from >= 6000);
  return pion_aio_test_late_sleeps() - late;
}
static void test_in_time(int64_t io) {
  chan *none = CHAN(1);
  if (pion_aio_test_words(1)) IS(sleeps_in_each(io, none), 0);
  IS(pion_aio_group_enter(io), 0);
  IS(sleeps_in_each(io, none), 0);
  pion_aio_group_exit();
  pion_rc_dec(none);
}
#endif
/* A crowd at the door: for each client one task looks, not all. The first one, which asks the system, leaves early, and so do
 * others: whoever is next takes over. */
static void at_door(fjob *j) {
  int64_t c = pion_aio_accept(j->io, j->a, j->limit ? 1 : -1);
  if (c > 0) { pion_aio_close(j->io, c); g_came++; }
  j->got = c;
}
static void test_fiber_door(int64_t io) {
  static fjob j[CROWD];
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int raw[40], port = pion_aio_port(io, l);
  g_came = 0;
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < CROWD; i++) {
    j[i] = (fjob){.f = at_door, .io = io, .a = l, .limit = !i || i == 100};
    fgo(&j[i]);
  }
  while (!j[0].got || !j[100].got) IS(pion_aio_sleep(io, 1), 0);
  IS(j[0].got, PION_AIO_E_TIMED_OUT);
  IS(j[100].got, PION_AIO_E_TIMED_OUT);
  pion_aio_task_cancel(j[1].id); /* it asks now */
  pion_aio_task_cancel(j[200].id);
  while (!j[1].got || !j[200].got) IS(pion_aio_sleep(io, 1), 0);
  IS(j[1].got, PION_AIO_E_CANCELED);
  IS(j[200].got, PION_AIO_E_CANCELED);
  int64_t passed = pion_aio_test_passed();
  for (int i = 0; i < 40; i++) {
    raw[i] = raw_to(port);
    if (i % 4) continue; /* some come together */
    while (g_came <= i) IS(pion_aio_sleep(io, 1), 0);
  }
  while (g_came < 40) IS(pion_aio_sleep(io, 1), 0);
  for (int i = 0; i < 40; i++) hang_up(raw[i]);
  passed = pion_aio_test_passed() - passed;
  if (passed > 3 * 40) fprintf(stderr, "looked %lld times\n", (long long)passed);
  CHECK(passed <= 3 * 40);
  pion_aio_close(io, l);
  pion_aio_group_exit();
  int closed = 0;
  for (int i = 0; i < CROWD; i++) closed += j[i].got == PION_AIO_E_CLOSED;
  IS(closed, CROWD - 40 - 4);
}
#ifdef __linux__
static int sets_have(int64_t h) { /* so many descriptors in the epoll sets of this program are there for `h` */
  char at[300], line[200];
  unsigned long long of;
  int n = 0;
  DIR *all = opendir("/proc/self/fdinfo");
  CHECK(all);
  for (struct dirent *e; (e = readdir(all));) {
    snprintf(at, sizeof at, "/proc/self/fdinfo/%s", e->d_name);
    FILE *f = fopen(at, "r");
    while (f && fgets(line, sizeof line, f)) n += sscanf(line, "tfd: %*d events: %*x data: %llx", &of) == 1 && (int64_t)of == h;
    if (f) fclose(f);
  }
  closedir(all);
  return n;
}
/* Where the end of a listener wakes nobody who waits there (`is_deaf`) its bell does. That lies in the set of their thread too, and both are
 * taken out when clients came that nobody waited for. */
static void test_fiber_deaf(int64_t io) {
  pion_aio_test_deaf(1);
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  fjob j[3];
  pthread_t t;
  IS(pion_aio_group_enter(io), 0);
  do IS(pion_aio_accept(io, l, 1), PION_AIO_E_TIMED_OUT); while (!pion_aio_test_set_has(l)); /* on a busy machine that is over before it waits */
  IS(sets_have(l), 2);
  while (pion_aio_test_set_has(l)) {
    int raw = raw_to(pion_aio_port(io, l));
    is_there(pion_aio_test_fd(l));
    IS(pion_aio_sleep(io, 1), 0);
    pion_aio_close(io, pion_aio_accept(io, l, 0));
    hang_up(raw);
  }
  IS(sets_have(l), 0);
  for (int i = 0; i < 3; i++) { j[i] = (fjob){.f = at_door, .io = io, .a = l}; fgo(&j[i]); }
  g_at.io = io;
  CHECK(!pthread_create(&t, NULL, late_close, &l));
  pion_aio_group_exit();
  CHECK(!pthread_join(t, NULL));
  for (int i = 0; i < 3; i++) IS(j[i].got, PION_AIO_E_CLOSED);
  pion_aio_test_deaf(0);
}
/* When there is room for one of the two and not for the other, neither stays: nobody would know of it, and each client would wake this thread for nothing. */
static void test_fiber_set_full(int64_t io) {
  pion_aio_test_deaf(1);
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  IS(pion_aio_group_enter(io), 0);
  for (int behind = 0; behind < 2; behind++) {
    pion_aio_test_set_full(behind);
    IS(pion_aio_accept(io, l, 10000), -ENOSPC);
    IS(sets_have(l), 0);
  }
  pion_aio_test_set_full(-1);
  do IS(pion_aio_accept(io, l, 1), PION_AIO_E_TIMED_OUT); while (!pion_aio_test_set_has(l));
  IS(sets_have(l), 2);
  pion_aio_group_exit();
  pion_aio_close(io, l);
  pion_aio_test_deaf(0);
}
#endif
/* A crowd at the door while all inside are busy: it does not wait for a turn of all of them for each that comes in, nor do they
 * wait until the last one is in. */
static int g_row, g_longest; /* so many came in since one of the others had its turn */
static void lets_in(fjob *j) {
  int32_t from = pion_aio_test_switches();
  for (int i = 0; i < j->nth; i++) {
    int64_t c = pion_aio_accept(j->io, j->a, 20000);
    CHECK(c > 0);
    pion_aio_close(j->io, c);
    if (++g_row > g_longest) g_longest = g_row;
  }
  j->got = pion_aio_test_switches() - from;
  atomic_store(&g_eaten, 1);
}
static void is_inside(fjob *j) {
  while (!atomic_load(&g_eaten)) { g_row = 0; IS(pion_aio_check(j->io), 0); }
}
static void test_fiber_door_busy(int64_t io) {
  enum { NEW = 100 /* macOS lets no more than 128 wait */, HOT = 100 };
  static fjob j[HOT + 1];
  int raw[NEW];
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  crowd_at(pion_aio_port(io, l), raw, NEW);
  atomic_store(&g_eaten, 0);
  g_row = g_longest = 0;
  pion_aio_test_turns(0, 1 << 30, 0); /* with crews see `test_fiber_doors` */
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i <= HOT; i++) { j[i] = (fjob){.f = i < HOT ? is_inside : lets_in, .io = io, .a = l, .nth = NEW}; fgo(&j[i]); }
  pion_aio_group_exit();
  pion_aio_test_turns(0, 0, 0);
  if (getenv("SHOW")) fprintf(stderr, "%d came in while others had %d turns, at most %d in a row\n", NEW, (int)j[HOT].got, g_longest);
  for (int i = 0; i < NEW; i++) hang_up(raw[i]);
  pion_aio_close(io, l);
  CHECK(j[HOT].got <= 4 * HOT);
  CHECK(g_longest <= 64);
}
/* Each has a group of its own: a cancel of all goes to those of the task it is for. */
static void naps_long(fjob *j) { j->got = pion_aio_sleep(j->io, 1000000); }
static void has_group(fjob *j) {
  fjob k[2] = {{.f = naps_long, .io = j->io}, {.f = naps_long, .io = j->io}};
  IS(pion_aio_group_enter(j->io), 0);
  fgo(&k[0]);
  IS(pion_aio_group_enter(j->io), 0); /* and one in that */
  fgo(&k[1]);
  g_came++;
  pion_aio_group_exit();
  pion_aio_group_exit();
  IS(k[0].got, PION_AIO_E_CANCELED);
  IS(k[1].got, PION_AIO_E_CANCELED);
  IS(pion_aio_group_enter(j->io), 0); /* one that it opens and leaves again is its own no more */
  pion_aio_group_exit();
  j->got = 1;
}
static void test_fiber_nested_cancel(int64_t io) {
  static fjob j[CROWD];
  g_came = 0;
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < CROWD; i++) { j[i] = (fjob){.f = has_group, .io = io}; fgo(&j[i]); }
  while (g_came < CROWD) IS(pion_aio_sleep(io, 1), 0);
  int64_t passed = pion_aio_test_passed();
  IS(pion_aio_group_cancel(io), 0);
  passed = pion_aio_test_passed() - passed;
  if (passed > 3 * CROWD) fprintf(stderr, "went past %lld groups\n", (long long)passed);
  CHECK(passed <= 3 * CROWD);
  pion_aio_group_exit();
  for (int i = 0; i < CROWD; i++) IS(j[i].got, 1);
}
/* Whoever opened a group ends its Io before the tasks are over. They are this very thread's, so while it waits for them it has to let them go on. */
static void sleeps_again(fjob *j) { /* told to stop once, and only the end of the Io ends the second one */
  j->got = pion_aio_sleep(j->io, 3600000);
  j->a = pion_aio_sleep(j->io, 3600000);
}
static void test_fiber_ended_inside(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 10);
  fjob j[3];
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 3; i++) { j[i] = (fjob){.f = sleeps_again, .io = io}; fgo(&j[i]); }
  IS(pion_aio_sleep(io, 1), 0); /* all of them are at it */
  IS(pion_aio_shutdown(io), 0);
  for (int i = 0; i < 3; i++) { IS(j[i].got, PION_AIO_E_CANCELED); IS(j[i].a, PION_AIO_E_CLOSED); }
  pion_aio_group_exit();
}
/* The calls for names and datagrams from tasks, where nothing may hold up the others of the thread. */
static void all_calls(fjob *j) {
  names_calls(j->io);
  address_calls(j->io);
  udp_calls(j->io);
  j->got = 1;
}
static void no_memory_for_it(fjob *j) {
  udp_no_memory(j->io);
  j->got = 1;
}
static void waits_for_datagram(fjob *j) {
  char p[8];
  from_t who;
  j->got = pion_aio_receive_from(j->io, j->a, p, 8, &who, -1);
}
/* What runs outside waits for a task of this very thread. */
static _Atomic int g_asked, g_answered;
static void outside_waits(void *p) {
  for (int i = 0; i < 10000 && !g_answered; i++) { g_asked = 1; nap(1); }
  *(int64_t *)p = g_answered;
}
static void asks_outside(fjob *j) {
  int64_t got = 0;
  void *cell = &got;
  pion_aio_blocking((void *)(uintptr_t)outside_waits, &cell);
  j->got = got;
}
static void answers(fjob *j) {
  while (!g_asked) IS(pion_aio_sleep(j->io, 1), 0);
  g_answered = 1;
}
int32_t pion_aio_test_asides(void);
static void lists_aside(fjob *j) {
  int32_t before = pion_aio_test_asides();
  int kind;
  j->got = count_names(j->io, ".", "", &kind) >= 0; /* there may be nothing in it */
  IS(pion_aio_test_asides(), before + 1); /* the ring cannot list a directory */
}
/* Another thread opens a file, and the others go on however long that takes. One to read a task opens by itself if the system has the name in memory, which only
 * Linux tells (`test_names_known`). */
static _Atomic int g_others_go;
static _Atomic int64_t g_opener;
static void opens_late(int32_t at) {
  if (at != 36) return;
  CHECK(this_thread() != atomic_load(&g_opener));
  UNTIL(atomic_load(&g_others_go));
}
static void opens_aside(fjob *j) {
  int32_t before = pion_aio_test_asides();
  atomic_store(&g_opener, this_thread());
  int64_t f = pion_aio_open_file(j->io, g_path, (int32_t)strlen(g_path), 0, j->nth), n;
  CHECK(f > 0 && atomic_load(&g_others_go));
  IS(pion_aio_test_asides(), before + 1);
  CHECK((n = pion_aio_size(j->io, f)) >= 0);
  if (j->nth & 2) IS(n, 0);
  pion_aio_close(j->io, f);
  j->got = 1;
}
static void lets_it_open(fjob *j) { atomic_store(&g_others_go, 1); j->got = 1; }
static void test_fiber_opens(int64_t io) {
#ifdef __linux__
  enum { FROM = 1 };
#else
  enum { FROM = 0 };
#endif
  pion_aio_test_gap(opens_late);
  for (int write = FROM; write < 4; write += write ? 2 : 1) {
    fjob j[2] = {{.f = opens_aside, .io = io, .nth = write}, {.f = lets_it_open, .io = io}};
    atomic_store(&g_others_go, 0);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 2; i++) fgo(&j[i]);
    pion_aio_group_exit();
    CHECK(j[0].got && j[1].got);
  }
  pion_aio_test_gap(NULL);
}
/* Whoever closes a file does that by itself. Only where it is known to take long another thread does it for a task, and the others go on meanwhile (`may_drag`). What just lets go of a
 * file closes it by itself in any case. */
enum { TO_READ, TO_READ_GONE, NEW, CHANGED, NEW_GONE, LARGE_GONE, WAS_LARGE_GONE, BATCHED_GONE, OLD_EMPTIED, OLD_LARGE_ANEW, CLOSINGS };
enum { ONE_PAGE = 4096, ONE_MIB = 1 << 20 };
static const struct { int had, write, puts, gone, drags; } g_closings[CLOSINGS] = { /* so much was there; how it is opened; so much is written; it is deleted then; another thread closes it */
  [TO_READ] = {ONE_MIB, 0, 0, 0, 0},
  [TO_READ_GONE] = {ONE_MIB, 0, 0, 1, 1},
  [NEW] = {0, 3, ONE_MIB, 0, 0},
  [CHANGED] = {ONE_MIB, 1, ONE_MIB, 0, 0},
  [NEW_GONE] = {0, 3, ONE_PAGE, 1, 0},
  [LARGE_GONE] = {0, 3, ONE_MIB, 1, 1},
  [WAS_LARGE_GONE] = {ONE_MIB, 1, ONE_PAGE, 1, 1},
  [BATCHED_GONE] = {0, 3, ONE_MIB, 1, 1},
  [OLD_EMPTIED] = {ONE_PAGE, 3, ONE_PAGE, 0, 1},
  [OLD_LARGE_ANEW] = {ONE_PAGE, 3, ONE_MIB, 0, 1}};
enum { CLOSES_IT, CLOSES_CANCELED, DROPS_IT };
static struct { _Atomic int64_t by, io, id; _Atomic int times, over; } g_closer;
static void *shuts_that(void *io) { IS(pion_aio_shutdown(*(int64_t *)io), 0); return NULL; }
static void is_closed(int32_t at) {
  int64_t io = atomic_load(&g_closer.io);
  pthread_t t;
  if (at == 39 && io) CHECK(!pthread_create(&t, NULL, shuts_that, &io) && !pthread_join(t, NULL));
  if (at != 38) return;
  atomic_store(&g_closer.by, this_thread());
  atomic_fetch_add(&g_closer.times, 1);
  if (this_thread() != atomic_load(&g_opener)) UNTIL(atomic_load(&g_others_go));
}
static int g_elsewhere; /* no system says that a file lies on this machine */
#if defined(__linux__) || defined(__APPLE__)
void pion_aio_test_not_here(int32_t on);
#else
#define pion_aio_test_not_here(on) ((void)(on))
#endif
#ifdef __linux__
static struct statx says_of(const char *name) {
  struct statx x;
  CHECK(!statx(AT_FDCWD, name, 0, STATX_BASIC_STATS | STATX_BTIME, &x));
  return x;
}
/* It was changed later than in the tick of the system's clock in which it was made. Else nobody can tell it from a new one. */
static int is_old(const char *name) {
  struct statx x = says_of(name);
  return x.stx_btime.tv_sec != x.stx_ctime.tv_sec || x.stx_btime.tv_nsec != x.stx_ctime.tv_nsec;
}
/* Whether another thread is to close a file that was just opened. */
static int is_to_drag(const char *name, int kind) {
  struct statfs fs;
  CHECK(!statfs(name, &fs));
  const uint32_t type = (uint32_t)fs.f_type;
  const int write = g_closings[kind].write, drags = g_closings[kind].drags;
  if (type == 0x6969 || type == 0xff534d42 || type == 0xfe534d42 || type == 0x65735546 || type == 0x01021997) return 1; /* NFS, SMB of both kinds, FUSE, 9P */
  if (type == 0x01021994 /* TMPFS_MAGIC */) return drags && kind < OLD_EMPTIED;
  if (write && (g_elsewhere || !(says_of(name).stx_attributes_mask & 0x40 /* STATX_ATTR_NODUMP */))) return 1; /* it lies on another machine, for all that the library knows */
  return drags || (write == 3 && is_old(name)); /* not each file system says when one was made */
}
#else
#define is_old(name) 1
#ifdef __APPLE__
#include <sys/mount.h>
static int is_to_drag(const char *name, int kind) { /* any on another machine; else a large one that was written */
  struct statfs fs;
  CHECK(!statfs(name, &fs));
  if (g_elsewhere || !(fs.f_flags & MNT_LOCAL)) return 1;
  const int write = g_closings[kind].write, had = write & 2 ? 0 : g_closings[kind].had;
  return write && (had >= ONE_MIB || g_closings[kind].puts >= ONE_MIB);
}
#else
#define is_to_drag(name, kind) (g_closings[kind].write != 0)
#endif
#endif
static void puts_there(int64_t io, int64_t f, const uint8_t *p, int n, int batched) {
  if (!n) return;
  if (!batched) { IS(pion_aio_write_at(io, f, 0, p, n), 0); return; }
  int64_t b = pion_aio_batch_open(io, 1, n), h = buf_of(b);
  IS(pion_aio_batch_copy_in(b, h, 0, p, n), 0);
  pion_aio_done d;
  CHECK(pion_aio_batch_submit(b, PION_AIO_WRITE, f, h, 0, n, 0, 0) > 0);
  IS(pion_aio_batch_wait(b, &d, 1, -1), 1); /* a disk that others use as well may take long */
  IS(d.res, 0);
  pion_aio_batch_close(b);
}
static int64_t to_close(int64_t io, int64_t of, int kind, int *late) {
  static uint8_t much[ONE_MIB];
  const int had = g_closings[kind].had, write = g_closings[kind].write;
  char name[320];
  snprintf(name, sizeof name, "%s.closed", g_path);
  int32_t len = (int32_t)strlen(name);
  int64_t f;
  for (int i = 0; i < ONE_MIB; i++) much[i] = (uint8_t)((unsigned)i * 2654435761u >> 13); /* nothing that a file system could make less of */
  (void)on_path(io, PION_AIO_DELETE_FILE, name, "", NULL);
  if (had) {
    CHECK((f = pion_aio_open_file(of, name, len, 0, 3)) > 0);
    IS(pion_aio_write_at(of, f, 0, much, had), 0);
    while (write && !is_old(name)) {
      IS(pion_aio_sleep(io, 1), 0);
      IS(pion_aio_write_at(of, f, 0, much, 1), 0);
    }
    pion_aio_close(of, f);
  }
  CHECK((f = pion_aio_open_file(of, name, len, 0, write)) > 0);
  *late = is_to_drag(name, kind);
  puts_there(of, f, much, g_closings[kind].puts, kind == BATCHED_GONE);
  if (g_closings[kind].gone) IS(on_path(io, PION_AIO_DELETE_FILE, name, "", NULL), 0);
  return f;
}
/* Returns whether another thread did it. */
static int is_closed_by_other(int64_t of, int64_t f, int how) {
  atomic_store(&g_closer.times, 0);
  atomic_store(&g_opener, this_thread());
  atomic_store(&g_others_go, 0);
  if (how == DROPS_IT) pion_aio_close(of, f);
  else pion_aio_close_file(of, f);
  IS(atomic_load(&g_closer.times), 1); /* and it is not back before that is done */
  IS(pion_aio_is_open(f), 0);
  int other = atomic_load(&g_closer.by) != atomic_load(&g_opener);
  CHECK(!other || atomic_load(&g_others_go));
  return other;
}
static void closes_files(fjob *j) {
  while (!atomic_load(&g_closer.id)) IS(pion_aio_sleep(j->io, 1), 0); /* with several cores it may be under way before whoever began it knows its number */
  for (int kind = j->nth == CLOSES_CANCELED ? LARGE_GONE : 0; kind < CLOSINGS; kind++) {
    int late;
    int64_t f = to_close(j->io, j->io, kind, &late);
#ifndef _WIN32
    int fds = count_fds();
#endif
    if (j->nth == CLOSES_CANCELED) pion_aio_task_cancel(atomic_load(&g_closer.id));
    int32_t before = pion_aio_test_asides();
    late &= j->nth != DROPS_IT;
    IS(is_closed_by_other(j->io, f, j->nth), late);
    IS(pion_aio_test_asides() - before, late);
#ifndef _WIN32
    IS(count_fds(), fds - 1);
#endif
    if (j->nth != CLOSES_CANCELED) continue;
    IS(pion_aio_check(j->io), PION_AIO_E_CANCELED); /* told now */
    break;
  }
  atomic_store(&g_closer.over, 1);
}
/* A file of another `Io`, which is shut down once it is settled that a thread of that one closes the file. So nobody is left to do it, and the task does. */
static void closes_anothers(fjob *j) {
  int late;
  int64_t of = pion_aio_open(PION_AIO_FIBERS, 4), f;
  CHECK(of > 0);
  f = to_close(j->io, of, LARGE_GONE, &late);
  atomic_store(&g_closer.io, of);
  IS(is_closed_by_other(of, f, CLOSES_IT), 0);
  IS(pion_aio_backend(of), PION_AIO_E_CLOSED);
  atomic_store(&g_closer.io, 0);
  atomic_store(&g_closer.over, 1);
}
static void do_go_on(fjob *j) {
  while (!atomic_load(&g_closer.over)) {
    atomic_store(&g_others_go, 1);
    IS(pion_aio_sleep(j->io, 1), 0);
  }
}
#ifdef __linux__
static _Atomic int g_asked_what;
static void counts_questions(int32_t at) { if (at == 53) atomic_fetch_add(&g_asked_what, 1); }
/* What a system is whoever has the files is asked, so that is done once for each: on CephFS it takes as long as to open a file. Only a `tmpfs` is asked each time. That takes no time, and
 * with its number the next one may be a server's (`test_names_served`), or lie on a disk. */
static void test_asked_once(int64_t io) {
  enum { OPENED = 8 };
  struct statfs fs;
  char name[320];
  int64_t f;
  snprintf(name, sizeof name, "%s.asked", g_path);
  int32_t len = (int32_t)strlen(name);
  CHECK((f = pion_aio_open_file(io, name, len, 0, 3)) > 0 && !statfs(name, &fs));
  do IS(pion_aio_write_at(io, f, 0, (const uint8_t *)"x", 1), 0);
  while (!is_old(name) && !pion_aio_sleep(io, 1)); /* what is new needs no question where the system says that it lies here */
  pion_aio_close_file(io, f);
  pion_aio_test_gap(counts_questions);
  for (int elsewhere = 0; elsewhere < 2; elsewhere++) {
    pion_aio_test_not_here(elsewhere);
    atomic_store(&g_asked_what, 0);
    for (int i = 0; i < OPENED; i++) {
      CHECK((f = pion_aio_open_file(io, name, len, 0, 3)) > 0);
      pion_aio_close_file(io, f);
    }
    if (fs.f_type == 0x01021994 /* TMPFS_MAGIC */) IS(atomic_load(&g_asked_what), OPENED);
    else if (atomic_load(&g_asked_what)) IS(atomic_load(&g_asked_what), 1); /* or it was known already */
  }
  pion_aio_test_not_here(0);
  pion_aio_test_gap(NULL);
  CHECK(!unlink(name));
}
#endif
static void test_fiber_closes(int64_t io) {
  int late;
  pion_aio_test_gap(is_closed);
  for (int i = 0; i < 5; i++) {
    const int how = i % 4, anothers = how > DROPS_IT;
    fjob j[2] = {{.f = anothers ? closes_anothers : closes_files, .io = io, .nth = how}, {.f = do_go_on, .io = io}};
    g_elsewhere = i == 4;
    pion_aio_test_not_here(g_elsewhere);
    atomic_store(&g_closer.over, 0);
    atomic_store(&g_closer.id, 0);
    IS(pion_aio_group_enter(io), 0);
    for (int k = 0; k < 2; k++) fgo(&j[k]);
    atomic_store(&g_closer.id, j[0].id);
    pion_aio_group_exit();
  }
  g_elsewhere = 0;
  pion_aio_test_not_here(0);
  int64_t f = to_close(io, io, LARGE_GONE, &late);
  int32_t before = pion_aio_test_asides();
  IS(is_closed_by_other(io, f, CLOSES_IT), 0); /* a thread without tasks may wait */
  IS(pion_aio_test_asides(), before);
  pion_aio_test_gap(NULL);
#ifdef __linux__
  test_asked_once(io);
#endif
}
/* Once a change of names has begun it is not broken off, so a cancel never hides that it was made. */
static void makes_dir(fjob *j) {
  while (j->got == 0) {
    char name[320];
    snprintf(name, sizeof name, "%s.%d", g_path, j->nth);
    int32_t e = on_path(j->io, PION_AIO_MAKE_DIR, name, "", NULL);
    if (e == 0) IS(rmdir(name), 0);
    else j->got = e;
  }
}
static void test_fiber_names_whole(int64_t io) {
  for (int i = 0; i < 10; i++) {
    fjob j[8];
    IS(pion_aio_group_enter(io), 0);
    for (int k = 0; k < 8; k++) { j[k] = (fjob){.f = makes_dir, .io = io, .nth = k}; fgo(&j[k]); }
    IS(pion_aio_sleep(io, 1), 0);
    for (int k = 0; k < 8; k++) pion_aio_task_cancel(j[k].id);
    pion_aio_group_exit();
    for (int k = 0; k < 8; k++) IS(j[k].got, PION_AIO_E_CANCELED);
  }
}
/* The part of `test_fiber_calls` that goes by how the thread asks the kernel. With names it does not, since threads of the pool do those. */
static void gets_datagrams(fjob *j) { udp_calls(j->io); j->got = 1; }
static void test_fiber_datagrams(int64_t io) {
  int64_t a[4];
  fjob j = {.f = gets_datagrams, .io = io};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_group_exit();
  IS(j.got, 1);
  for (int i = 0; i < 20; i++) {
    int64_t s = udp_at(io, "127.0.0.1", a);
    fjob w = {.f = waits_for_datagram, .io = io, .a = s};
    IS(pion_aio_group_enter(io), 0);
    fgo(&w);
    if (i & 2) IS(pion_aio_sleep(io, 1), 0);
    if (i & 1) pion_aio_task_cancel(w.id);
    else pion_aio_close(io, s);
    pion_aio_group_exit();
    IS(w.got, i & 1 ? PION_AIO_E_CANCELED : PION_AIO_E_CLOSED);
    pion_aio_close(io, s);
  }
}
static void test_fiber_calls(int64_t io) {
  fjob j[4] = {{.f = all_calls, .io = io}, {.f = all_calls, .io = io}, {.f = asks_outside, .io = io}, {.f = answers, .io = io}};
  g_asked = g_answered = 0;
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 4; i++) fgo(&j[i]);
  pion_aio_group_exit();
  for (int i = 0; i < 3; i++) IS(j[i].got, 1);
  for (int i = 0; i < 2; i++) {
    j[0] = (fjob){.f = i ? no_memory_for_it : lists_aside, .io = io};
    IS(pion_aio_group_enter(io), 0);
    fgo(&j[0]);
    pion_aio_group_exit();
    CHECK(j[0].got > 0);
  }
  test_fiber_names_whole(io);
  test_fiber_opens(io);
  test_fiber_closes(io);
  test_fiber_datagrams(io);
}

/* The threads of what blocks: kept for the next call, so many and so long, and none is left when the Io is shut down. */
int32_t pion_aio_test_hands(int32_t ms, int32_t *made);
static _Atomic int g_met;
static void outside_brief(void *p) { (*(int64_t *)p)++; }
static void outside_meets(void *p) { /* nobody comes through before all are there */
  int n = (int)*(int64_t *)p;
  atomic_fetch_add(&g_met, 1);
  for (int i = 0; i < 2000 && atomic_load(&g_met) < n; i++) nap(10);
  *(int64_t *)p = atomic_load(&g_met) >= n;
}
static void goes_outside(fjob *j) {
  int64_t v = j->a;
  void *cell = &v;
  for (int i = 0; i < (j->a ? 1 : 100); i++) pion_aio_blocking((void *)(uintptr_t)(j->a ? outside_meets : outside_brief), &cell);
  j->got = v;
}
static void test_fiber_hands(void) {
  int32_t made, was, handles = pion_aio_test_open_handles();
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 1000);
  CHECK(io > 0);
  IS(pion_aio_test_hands(-1, &was), 0);
  fjob j[100] = {{.f = goes_outside, .io = io}};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j[0]);
  pion_aio_group_exit();
  IS(j[0].got, 100);
  IS(pion_aio_test_hands(-1, &made), 1);
  IS(made, was + 1); /* one after the other: the same one each time */
  for (int round = 0; round < 2; round++) {
    atomic_store(&g_met, 0);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 100; i++) { j[i] = (fjob){.f = goes_outside, .io = io, .a = 100}; fgo(&j[i]); }
    pion_aio_group_exit();
    for (int i = 0; i < 100; i++) IS(j[i].got, 1);
    int32_t rest = pion_aio_test_hands(-1, &made);
    CHECK(rest > 0 && rest <= 16);
  }
  CHECK(made <= was + 200 - 16); /* those that stayed were used again */
  /* They leave by themselves: of those that rest, and may for long, one works again and rests from then on for 20 ms. */
  int32_t before = pion_aio_test_hands(20, &made);
  CHECK(before >= 1);
  j[0] = (fjob){.f = goes_outside, .io = io};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j[0]);
  pion_aio_group_exit();
  while (pion_aio_test_hands(20, &made) >= before) nap(10);
  /* With no thread left it runs right there. */
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_test_hands(-1, &made), 0);
  io = pion_aio_open(PION_AIO_FIBERS, 1000);
  pion_aio_test_no_thread();
  j[0] = (fjob){.f = goes_outside, .io = io};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j[0]);
  pion_aio_group_exit();
  IS(j[0].got, 100);
  /* Another Io's end takes the ones that rest, and nothing else of this one. */
  int64_t other = pion_aio_open(PION_AIO_FIBERS, 10);
  IS(pion_aio_test_hands(-1, &made), 1);
  IS(pion_aio_shutdown(other), 0);
  IS(pion_aio_test_hands(-1, &made), 0);
  IS(pion_aio_group_enter(io), 0);
  j[0] = (fjob){.f = goes_outside, .io = io};
  fgo(&j[0]);
  pion_aio_group_exit();
  IS(j[0].got, 100);
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_test_hands(-1, &made), 0);
  IS(pion_aio_test_open_handles(), handles);
}

/* What a thread has for itself, behind a wait, is that of the thread where the task goes on: where its stack lies, `errno`, its
 * variables. Each is asked for by a function of its own. A compiler takes the address of such a thing for the same one all
 * through a function: one that uses `errno` before a wait and behind it has that of the thread it left with glibc, and one
 * that does so with a variable has that with MinGW. */
#if defined(__has_attribute)
#if __has_attribute(noipa)
#define OF_ITS_OWN __attribute__((noinline, noipa))
#endif
#endif
#ifndef OF_ITS_OWN
#define OF_ITS_OWN __attribute__((noinline))
#endif
static _Thread_local int64_t t_whose; /* written once, by the first task that looks there */
static OF_ITS_OWN int64_t whose_here(int64_t id) { ASKED_ANEW; return t_whose ? t_whose : (t_whose = id); }
static OF_ITS_OWN void errno_be(int e) { ASKED_ANEW; OWN_ERRNO = e; }
static OF_ITS_OWN int errno_here(void) { ASKED_ANEW; return OWN_ERRNO; }
static int64_t system_thread(void) {
#ifdef _WIN32
  return GetCurrentThreadId();
#elif defined(__APPLE__)
  uint64_t id = 0;
  pthread_threadid_np(NULL, &id);
  return (int64_t)id;
#else
  return syscall(SYS_gettid);
#endif
}
static void at_home(void) {
  static _Atomic int n;
  int64_t id = system_thread();
  int e = atomic_fetch_add(&n, 1) % 30 + 1;
  IS(whose_here(id), id);
  errno_be(e);
  IS(errno_here(), e);
#ifdef _WIN32
  on_it();
#endif
}
/* Two that wake each other all the time let the others at their thread go on: between two turns of one of those, no more
 * steps than `IN_FRONT` for each pair. `steps`: those of pairs that are both at its thread, since one whose other half is
 * elsewhere may always find something. */
static struct { _Atomic int64_t at, steps, left, of[16]; } g_among;
static void among_turns(fjob *j) {
  int64_t v = 0;
  if (!j->nth) IS(__wrap_pion_chan_send(j->out, 0), 1);
  for (int i = 0; i < j->limit; i++) {
    IS(__wrap_pion_chan_recv(j->in, &v), 1);
    int64_t at = this_thread();
    atomic_store(&g_among.of[j->got], at);
    if (atomic_load(&g_among.at) == at && atomic_load(&g_among.of[j->got ^ 1]) == at) CHECK(atomic_fetch_add(&g_among.steps, 1) <= j->a);
    if (i + 1 < j->limit || j->nth) IS(__wrap_pion_chan_send(j->out, v + 1), 1);
  }
  atomic_fetch_sub(&g_among.left, 1);
}
static void among_waits(fjob *j) {
  int64_t v;
  chan *none = CHAN(1);
  atomic_store(&g_among.at, this_thread());
  while (atomic_load(&g_among.left)) {
    IS(__wrap_pion_chan_recv_timeout(none, 0, &v), -1); /* the others go first */
    if (atomic_exchange(&g_among.steps, 0)) j->got++;
  }
  pion_rc_dec(none);
}
#define IN_FRONT 32 /* `IN_A_ROW` */
static void test_fiber_among_pairs(int64_t io, int n, int all) {
  static chan *c[16];
  fjob j[17];
  atomic_store(&g_among.at, 0);
  atomic_store(&g_among.steps, 0);
  atomic_store(&g_among.left, n);
  pion_aio_test_move_all(all);
  IS(pion_aio_group_enter(io), 0);
  j[n] = (fjob){.f = among_waits, .io = io};
  fgo(&j[n]);
  for (int i = 0; i < n; i++) c[i] = CHAN(1);
  for (int i = 0; i < n; i++) {
    j[i] = (fjob){.f = among_turns, .io = io, .in = c[i], .out = c[i ^ 1], .nth = i & 1, .got = i, .limit = all ? 500 : TIMES(3000, 1000), .a = (n / 2 + 1) * (IN_FRONT + 2)};
    fgo(&j[i]);
  }
  pion_aio_group_exit();
  for (int i = 0; i < n; i++) pion_rc_dec(c[i]);
  pion_aio_test_move_all(0);
  if (g_cores == 1) CHECK(j[n].got > 10); /* else they may all be elsewhere */
}
/* The table has room only for this Io and four tasks. Three threads each hold a closed slot when the fourth
 * opens its task. All four places must still be available to a caller that needs them. */
int32_t pion_aio_test_saved(void), pion_aio_test_trays(int64_t *records);
static void took_turn(fjob *j) { j->got++; }
static void *holds_slot(void *p) {
  fjob *j = p;
  IS(pion_aio_group_enter(j->io), 0);
  fgo(j);
  IS(pion_aio_check(j->io), 0);
  IS(j->got, 1);
  atomic_store(&j->got, 2);
  UNTIL(atomic_load(&j->got) == 3);
  pion_aio_group_exit();
  return NULL;
}
static void take_four(int64_t other[4]) {
  for (int i = 0; i < 4; i++) {
    other[i] = pion_aio_fake_open(NULL, 0, 1);
    CHECK(other[i] > 0);
  }
  IS(pion_aio_test_saved(), 0);
  IS(pion_aio_test_open_handles(), (1 << 20) - 1);
}
static void test_fiber_slots(void) {
  int trays = pion_aio_test_trays(NULL);
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 4);
  CHECK(io > 0);
  pthread_t th[3];
  fjob jobs[3];
  for (int i = 0; i < 3; i++) {
    jobs[i] = (fjob){.f = took_turn, .io = io};
    CHECK(!pthread_create(&th[i], NULL, holds_slot, &jobs[i]));
  }
  for (int i = 0; i < 3; i++) { UNTIL(atomic_load(&jobs[i].got) == 2); }
  IS(pion_aio_test_saved(), 3);
  IS(pion_aio_group_enter(io), 0);
  fjob j = {.f = took_turn, .io = io};
  fgo(&j);
  pion_aio_test_skip_slots(1 << 20);
  int all = (1 << 20) - 1;
  IS(pion_aio_test_open_handles(), all - 3);
  IS(pion_aio_check(io), 0);
  IS(j.got, 1);
  IS(pion_aio_test_saved(), 4);
  IS(pion_aio_test_open_handles(), all - 4);
  int64_t old = j.id;
  fgo(&j);
  IS(j.id, old + (1 << 20)); /* same slot, next generation */
  IS(pion_aio_is_open(old), 0);
  IS(pion_aio_is_open(j.id), 1);
  pion_aio_task_cancel(old);
  pion_aio_task_wait(old);
  IS(j.got, 1);
  IS(pion_aio_check(io), 0);
  IS(j.got, 2);

  int64_t other[4];
  take_four(other);
  fbegin(io, &j, fjob_run);
  IS(j.id, -ENFILE);
  for (int i = 0; i < 3; i++) {
    atomic_store(&jobs[i].got, 3);
    CHECK(!pthread_join(th[i], NULL));
  }
  for (int i = 0; i < 4; i++) IS(pion_aio_shutdown(other[i]), 0);
  fgo(&j);
  IS(pion_aio_check(io), 0);
  IS(j.got, 3);
  for (int left = 0; left < 2; left++) { /* it lies there while the thread sleeps, and at the Io from one group to the next */
    old = j.id;
    IS(pion_aio_test_saved(), 1);
    if (left) { pion_aio_group_exit(); IS(pion_aio_test_saved(), 1); IS(pion_aio_group_enter(io), 0); }
    else IS(pion_aio_sleep(io, 2), 0);
    IS(pion_aio_test_saved(), 1);
    fgo(&j);
    IS(j.id, old + (1 << 20));
    IS(pion_aio_check(io), 0);
    IS(j.got, 4 + left);
  }
  pion_aio_group_exit();
  IS(pion_aio_test_saved(), 1);
  IS(pion_aio_test_open_handles(), all - 4);
  take_four(other); /* from there, too */
  for (int i = 0; i < 4; i++) IS(pion_aio_shutdown(other[i]), 0);
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_test_open_handles(), all - 5);
  IS(pion_aio_test_trays(NULL), trays);
}
#define SLOT_OF(h) ((h) & ((1 << 20) - 1))
/* One thread keeps the slots of its tasks for the next ones and takes them from the end. Another one fills the table, which
 * takes them back from the front. Where the two meet, one of them has the slot, never both. All in here is relaxed: whether
 * whoever gets a slot sees what the one before left there, ThreadSanitizer can only tell if the test puts them in no order. */
enum { SLOTS_LEFT = 50 };
static _Atomic char g_slot_used[1 << 20];
static _Atomic int g_slots_full, g_slots_done;
static void slot_used(int64_t h, char yes) { CHECK(atomic_exchange_explicit(&g_slot_used[SLOT_OF(h)], yes, memory_order_relaxed) != yes); }
static void uses_slot(fjob *j) { slot_used(j->id, 1); j->got = 1; slot_used(j->id, 0); }
static void *takes_slots(void *p) {
  fjob *w = p;
  int64_t h[SLOTS_LEFT + 1];
  while (!atomic_load_explicit(&g_slots_done, memory_order_relaxed)) {
    int n = 0;
    while ((h[n] = pion_aio_fake_conn(w->io, -1)) > 0) slot_used(h[n++], 1);
    IS(h[n], -ENFILE);
    w->a += n;
    atomic_store_explicit(&g_slots_full, 1, memory_order_relaxed);
    while (n--) { slot_used(h[n], 0); pion_aio_close(w->io, h[n]); }
  }
  return NULL;
}
static void test_fiber_slots_taken(void) {
  pion_aio_test_skip_slots((1 << 20) - SLOTS_LEFT);
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 1000), mine = 0;
  fjob w = {.io = pion_aio_fake_open(NULL, 0, 1)}, j[32];
  CHECK(io > 0 && w.io > 0);
  atomic_store(&g_slots_full, 0);
  atomic_store(&g_slots_done, 0);
  pthread_t t;
  CHECK(!pthread_create(&t, NULL, takes_slots, &w));
  UNTIL(atomic_load_explicit(&g_slots_full, memory_order_relaxed)); /* a busy machine lets it wait for its first turn */
  IS(pion_aio_group_enter(io), 0);
  for (int64_t until = now_us() + 300000; now_us() < until || !mine;) {
    for (int i = 0; i < 32; i++) { j[i] = (fjob){.f = uses_slot, .io = io}; fbegin(io, &j[i], fjob_run); }
    IS(pion_aio_check(io), 0); /* now they are over */
    for (int i = 0; i < 32; i++) { IS(j[i].got, j[i].id > 0); if (j[i].id < 0) IS(j[i].id, -ENFILE); else mine++; }
  }
  atomic_store_explicit(&g_slots_done, 1, memory_order_relaxed);
  CHECK(!pthread_join(t, NULL));
  pion_aio_group_exit();
  if (getenv("SHOW")) fprintf(stderr, "%lld tasks, %lld others in their slots\n", (long long)mine, (long long)w.a);
  CHECK(mine > 0 && w.a > 0);
  IS(pion_aio_shutdown(w.io), 0);
  IS(pion_aio_shutdown(io), 0);
}
/* A slot that is left from an earlier task is no way into an Io that ends. */
static void test_fiber_slots_closing(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 4);
  CHECK(io > 0);
  int kept = pion_aio_test_saved(), trays = pion_aio_test_trays(NULL); /* by the Io that all tests here have */
  fjob j = {.f = took_turn, .io = io}, of = {.io = io};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  IS(pion_aio_check(io), 0);
  IS(pion_aio_test_saved(), kept + 1);
  pthread_t t;
  CHECK(!pthread_create(&t, NULL, shuts, &of));
  UNTIL(pion_aio_check(io) == PION_AIO_E_CLOSED);
  IS(pion_aio_test_saved(), kept + 1);
  fbegin(io, &j, fjob_run);
  IS(j.id, PION_AIO_E_CLOSED);
  IS(pion_aio_test_saved(), kept + 1); /* it is back */
  CHECK(!pthread_join(t, NULL)); /* the Io is over, and only then this group ends */
  pion_aio_group_exit();
  IS(j.got, 1);
  IS(pion_aio_test_trays(NULL), trays);
  IS(pion_aio_test_saved(), kept);
}
/* Whoever starts tasks need not run them, and with `Auto` it never does. Yet what is left of one serves the next, however many begin and wherever they end: a record is made
 * only when whoever starts one has none left, nor has the Io a full tray. So all there are belong to tasks that are not over, or lie at a thread, `ON_TRAY` at most.
 * Only one that kept its thread takes its own along: where the system holds up threads there are some of these. */
enum { RECORDS = 500, ON_TRAY = 64, TRAYS = 16 };
static void naps_maybe(fjob *j) { if (j->a) IS(pion_aio_sleep(j->io, 1), 0); j->got++; }
static void test_records_few(int64_t io, int threads, int may_be_held) {
  static fjob j[RECORDS];
  int64_t from, made;
  int trays = pion_aio_test_trays(&from);
  CHECK(io > 0);
  for (int round = 0; round < TIMES(40, 10); round++) {
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < RECORDS; i++) { j[i] = (fjob){.f = naps_maybe, .io = io, .a = round & 1}; fgo(&j[i]); }
    pion_aio_group_exit();
    for (int i = 0; i < RECORDS; i++) IS(j[i].got, 1);
  }
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_test_trays(&made), trays);
  if (getenv("SHOW")) fprintf(stderr, "%lld records for %d tasks, %d at once\n", (long long)(made - from), RECORDS * TIMES(40, 10), RECORDS);
  CHECK(made - from <= RECORDS + threads * ON_TRAY + (may_be_held ? RECORDS : 0));
}
/* However many there were at once, an Io keeps no more than `TRAYS` full ones: the table and the system have the rest again. */
static void test_trays_few(void) {
  enum { MANY = (TRAYS + 4) * ON_TRAY };
  static fjob j[MANY];
  int kept = pion_aio_test_saved(), trays = pion_aio_test_trays(NULL);
  int64_t io = pion_aio_open(PION_AIO_FIBERS, MANY);
  CHECK(io > 0);
  for (int round = 0; round < 2; round++) {
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < MANY; i++) { j[i] = (fjob){.f = sleeps, .io = io}; fgo(&j[i]); }
    IS(pion_aio_group_cancel(io), 0);
    pion_aio_group_exit();
    for (int i = 0; i < MANY; i++) IS(j[i].got, PION_AIO_E_CANCELED);
    IS(pion_aio_test_saved(), kept + TRAYS * ON_TRAY);
    IS(pion_aio_test_trays(NULL), trays + TRAYS);
  }
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_test_saved(), kept);
  IS(pion_aio_test_trays(NULL), trays);
}
/* The same where each thread that leaves has one with a little on it. (Nobody else may be idle there, or that one takes the task.) */
static struct { _Atomic int in, go; } g_leavers;
static void *leaves_one(void *p) {
  fjob j = {.f = took_turn, .io = *(int64_t *)p};
  IS(pion_aio_group_enter(j.io), 0);
  fgo(&j);
  IS(pion_aio_check(j.io), 0);
  IS(j.got, 1);
  atomic_fetch_add(&g_leavers.in, 1);
  UNTIL(atomic_load(&g_leavers.go));
  pion_aio_group_exit();
  return p;
}
static void test_trays_left(void) {
  pthread_t t[TRAYS + 3];
  int kept = pion_aio_test_saved(), trays = pion_aio_test_trays(NULL);
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 100);
  CHECK(io > 0);
  atomic_store(&g_leavers.in, 0);
  atomic_store(&g_leavers.go, 0);
  for (int i = 0; i < TRAYS + 3; i++) CHECK(!pthread_create(&t[i], NULL, leaves_one, &io));
  UNTIL(atomic_load(&g_leavers.in) == TRAYS + 3);
  IS(pion_aio_test_saved(), kept + TRAYS + 3);
  IS(pion_aio_test_trays(NULL), trays + TRAYS + 3);
  atomic_store(&g_leavers.go, 1);
  for (int i = 0; i < TRAYS + 3; i++) CHECK(!pthread_join(t[i], NULL));
  IS(pion_aio_test_saved(), kept + TRAYS);
  IS(pion_aio_test_trays(NULL), trays + TRAYS);
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_test_saved(), kept);
  IS(pion_aio_test_trays(NULL), trays);
}
/* Whoever takes a tray from an Io has that one alone: those that lay below it are still the Io's. So a thread of the library, which gives back what it has as it ends, gives
 * back no more than that. These are all at a task each until the trays lie there, so each of the others has what is left of its own task itself. */
static void takes_tray(fjob *j) {
  fjob k = {.f = took_turn, .io = j->io};
  atomic_fetch_add(&g_leavers.in, 1);
  UNTIL(atomic_load(&g_leavers.go) == 2);
  IS(pion_aio_group_enter(j->io), 0);
  fgo(&k);
  pion_aio_group_exit();
  j->got = k.got;
}
static void test_trays_below(void) {
  pthread_t t[TRAYS];
  fjob j[8];
  int kept = pion_aio_test_saved(), trays = pion_aio_test_trays(NULL), hired = g_cores - 1;
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 100);
  CHECK(io > 0 && hired && hired <= 8);
  atomic_store(&g_leavers.in, 0);
  atomic_store(&g_leavers.go, 0);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < hired; i++) { j[i] = (fjob){.f = takes_tray, .io = io}; fgo(&j[i]); }
  UNTIL(atomic_load(&g_leavers.in) == hired); /* this thread runs none of them */
  for (int i = 0; i < TRAYS; i++) CHECK(!pthread_create(&t[i], NULL, leaves_one, &io));
  UNTIL(atomic_load(&g_leavers.in) == hired + TRAYS);
  atomic_store(&g_leavers.go, 1);
  for (int i = 0; i < TRAYS; i++) CHECK(!pthread_join(t[i], NULL));
  IS(pion_aio_test_trays(NULL), trays + TRAYS);
  atomic_store(&g_leavers.go, 2);
  pion_aio_group_exit();
  for (int i = 0; i < hired; i++) IS(j[i].got, 1);
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_test_saved(), kept);
  IS(pion_aio_test_trays(NULL), trays);
}
/* Somebody is just about to cancel a task as that ends. Until this one has gone nobody else gets what is left of it, or the cancel would hit the next task there. And it
 * may last until the group and the Io are over. `later`: the task is not the first one that is over at this thread, which has a tray by then. */
static struct { _Atomic int in, go; } g_pin;
static _Thread_local int t_pins;
static void stays_with_pin(int32_t at) {
  if (at != 2 || !t_pins) return;
  atomic_store(&g_pin.in, 1);
  UNTIL(atomic_load(&g_pin.go));
}
static void *cancels_pinned(void *p) {
  t_pins = 1;
  pion_aio_task_cancel(*(_Atomic int64_t *)p);
  return p;
}
/* `shutdown` waits for tasks, not for a thread that is only about to open a group. It gave back all that lay there, so that thread must not find it any more. */
static _Thread_local int t_comes_late;
static void enters_after(int32_t at) {
  if (at != 40 || !t_comes_late) return;
  atomic_store(&g_pin.in, 1);
  UNTIL(atomic_load(&g_pin.go));
}
static void *enters_late(void *p) {
  fjob j = {.f = took_turn, .io = *(int64_t *)p};
  t_comes_late = 1;
  IS(pion_aio_group_enter(j.io), 0);
  fbegin(j.io, &j, fjob_run);
  IS(j.id, PION_AIO_E_CLOSED);
  pion_aio_group_exit();
  return p;
}
static void test_trays_gone(void) {
  int kept = pion_aio_test_saved(), trays = pion_aio_test_trays(NULL);
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 4);
  pthread_t t;
  CHECK(io > 0);
  atomic_store(&g_leavers.go, 1);
  CHECK(!pthread_create(&t, NULL, leaves_one, &io));
  CHECK(!pthread_join(t, NULL));
  IS(pion_aio_test_trays(NULL), trays + 1);
  atomic_store(&g_pin.in, 0);
  atomic_store(&g_pin.go, 0);
  pion_aio_test_gap(enters_after);
  CHECK(!pthread_create(&t, NULL, enters_late, &io));
  UNTIL(atomic_load(&g_pin.in));
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_test_trays(NULL), trays);
  atomic_store(&g_pin.go, 1);
  CHECK(!pthread_join(t, NULL));
  pion_aio_test_gap(NULL);
  IS(pion_aio_test_saved(), kept);
  IS(pion_aio_test_trays(NULL), trays);
}
static void is_no_cancel(fjob *j) { j->got = 1 + pion_aio_check(j->io); }
static void test_record_pinned(int outlives, int later) {
  int kept = pion_aio_test_saved(), trays = pion_aio_test_trays(NULL), handles = pion_aio_test_open_handles();
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 4);
  fjob j[2] = {{.f = is_no_cancel, .io = io}, {.f = is_no_cancel, .io = io}};
  pthread_t t;
  CHECK(io > 0);
  atomic_store(&g_pin.in, 0);
  atomic_store(&g_pin.go, 0);
  pion_aio_test_gap(stays_with_pin);
  IS(pion_aio_group_enter(io), 0);
  if (later) {
    fjob first = {.f = took_turn, .io = io};
    fgo(&first);
    IS(pion_aio_check(io), 0);
    IS(first.got, 1);
    IS(pion_aio_test_saved(), kept + 1);
  }
  fgo(&j[0]);
  CHECK(!pthread_create(&t, NULL, cancels_pinned, &j[0].id));
  UNTIL(atomic_load(&g_pin.in));
  while (!j[0].got) IS(pion_aio_check(io), 0);
  IS(j[0].got, 1);
  IS(pion_aio_test_saved(), kept);
  fgo(&j[1]);
  CHECK(SLOT_OF(j[1].id) != SLOT_OF(j[0].id));
  if (!outlives) {
    atomic_store(&g_pin.go, 1);
    CHECK(!pthread_join(t, NULL));
  }
  pion_aio_group_exit();
  IS(j[1].got, 1);
  IS(pion_aio_test_saved(), kept + 1);
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_test_saved(), kept); /* the Io gives back what it kept there and then, also while somebody still has it */
  IS(pion_aio_test_trays(NULL), trays);
  if (outlives) {
    IS(pion_aio_test_open_handles(), handles + 1);
    atomic_store(&g_pin.go, 1);
    CHECK(!pthread_join(t, NULL));
  }
  pion_aio_test_gap(NULL);
  IS(pion_aio_test_open_handles(), handles);
}
/* A thread keeps the slot of a task for its next one, but not when that was the last handle there (`test_slot_used_up`): then neither it nor the table gives the slot
 * away again. `later`: the thread has a tray by then, on which what is left of nearly each task is laid without a call. */
static void test_record_used_up(int later) {
  int kept = pion_aio_test_saved(), handles = pion_aio_test_open_handles();
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 4), before;
  fjob j = {.f = took_turn, .io = io};
  CHECK(io > 0);
  IS(pion_aio_group_enter(io), 0);
  if (later) {
    fgo(&j);
    IS(pion_aio_check(io), 0);
    IS(j.got, 1);
    before = j.id;
  } else {
    before = pion_aio_fake_open(NULL, 0, 1);
    IS(pion_aio_shutdown(before), 0);
  }
  IS(pion_aio_test_saved(), kept + later);
  pion_aio_test_used_up(SLOT_OF(before), 1);
  fgo(&j);
  int64_t last = j.id;
  IS(last, ((INT64_C(1) << 42) - 1) << 20 | SLOT_OF(before));
  IS(pion_aio_is_open(before), 0);
  IS(pion_aio_is_open(last), 1);
  IS(pion_aio_check(io), 0);
  IS(j.got, 1 + later);
  IS(pion_aio_is_open(last), 0);
  IS(pion_aio_test_saved(), kept);
  fgo(&j);
  CHECK(SLOT_OF(j.id) != SLOT_OF(last));
  IS(pion_aio_check(io), 0);
  IS(j.got, 2 + later);
  IS(pion_aio_test_saved(), kept + 1);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_test_saved(), kept);
  IS(pion_aio_test_open_handles(), handles + 1);
  pion_aio_test_used_up(SLOT_OF(last), 0);
  IS(pion_aio_test_open_handles(), handles);
}
/* Tasks of two callers that round in opposite ways start others on the threads they share. So a slot there, and the record
 * that goes with it, serves both by turns, and each task rounds as whoever started it all the same. */
static int64_t g_inner;                  /* an Io of one core, whose tasks begin where they were started */
static _Atomic char g_slot_way[1 << 20]; /* 1 up, 2 down: the last task in it */
static _Atomic int g_slot_turns;         /* so often that was one of the other caller's */
static void rounds_in_slot(fjob *j) {
  j->got = rounds_as((int)j->a);
  char way = j->a == FE_UPWARD ? 1 : 2, was = atomic_exchange(&g_slot_way[SLOT_OF(j->id)], way);
  if (was && was != way) atomic_fetch_add(&g_slot_turns, 1);
}
static void starts_rounding(fjob *j) {
  for (int round = 0; round < 8; round++) {
    fjob k[4];
    IS(pion_aio_group_enter(g_inner), 0);
    for (int i = 0; i < 4; i++) { k[i] = (fjob){.f = rounds_in_slot, .io = g_inner, .a = j->a}; fgo(&k[i]); }
    pion_aio_group_exit();
    for (int i = 0; i < 4; i++) IS(k[i].got, 1);
    IS(pion_aio_sleep(j->io, 0), 0); /* then one of the other caller's goes on here */
    j->got = rounds_as((int)j->a);
  }
}
static void *rounding_starters(void *p) {
  fjob *of = p, j[16];
  IS(fesetround((int)of->a), 0);
  while (atomic_load(&g_slot_turns) < 200) {
    IS(pion_aio_group_enter(of->io), 0);
    for (int i = 0; i < 16; i++) { j[i] = (fjob){.f = starts_rounding, .io = of->io, .a = of->a}; fgo(&j[i]); }
    pion_aio_group_exit();
    for (int i = 0; i < 16; i++) IS(j[i].got, 1);
  }
  return NULL;
}
static void test_cores_slot_rounding(int64_t io) {
  fjob of[2] = {{.io = io, .a = FE_UPWARD}, {.io = io, .a = FE_DOWNWARD}};
  pthread_t t[2];
  g_inner = (pion_aio_open)(PION_AIO_FIBERS, 1000, 1);
  CHECK(g_inner > 0);
  atomic_store(&g_slot_turns, 0);
  for (int i = 0; i < 2; i++) CHECK(!pthread_create(&t[i], NULL, rounding_starters, &of[i]));
  for (int i = 0; i < 2; i++) CHECK(!pthread_join(t[i], NULL));
  IS(pion_aio_shutdown(g_inner), 0);
}
/* ---- What is left when an Io is gone ----
 * Nothing: the system's handles, the threads and the memory are as before, whatever its tasks did and however many there
 * were. The first round is not compared, since `stall_watch` stays, and what the system keeps for itself. */
#define THINGS 400 /* tasks in each round, whose stacks are 3200 MB of addresses, or 27 MB of memory */
#ifdef _WIN32
#define MUCH (4 << 20)
#else
#define MUCH (40 << 20)
#endif
static int count_threads(void) {
#ifdef _WIN32
  THREADENTRY32 e = {.dwSize = sizeof e};
  HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  HMODULE nt = GetModuleHandleW(L"ntdll.dll");
  LONG(NTAPI *ask)(HANDLE, int, void *, ULONG, ULONG *) = (LONG(NTAPI *)(HANDLE, int, void *, ULONG, ULONG *))(void (*)(void))GetProcAddress(nt, "NtQueryInformationThread");
  int n = 0;
  CHECK(all != INVALID_HANDLE_VALUE && ask);
  for (BOOL is = Thread32First(all, &e); is; is = Thread32Next(all, &e)) {
    HANDLE t = e.th32OwnerProcessID == GetCurrentProcessId() ? OpenThread(THREAD_QUERY_INFORMATION, FALSE, e.th32ThreadID) : NULL;
    HMODULE in = NULL;
    void *from = NULL;
    if (!t) continue;
    ask(t, 9 /* where it began */, &from, sizeof from, NULL);
    CloseHandle(t);
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, from, &in);
    n += in != nt; /* those of the system's pool begin there, and come and go as it likes: two are there from the start, for 30 s or more */
  }
  CHECK(CloseHandle(all));
  return n;
#elif defined(__APPLE__)
  thread_act_array_t all;
  mach_msg_type_number_t n;
  CHECK(task_threads(mach_task_self(), &all, &n) == KERN_SUCCESS);
  for (mach_msg_type_number_t i = 0; i < n; i++) mach_port_deallocate(mach_task_self(), all[i]);
  CHECK(vm_deallocate(mach_task_self(), (vm_address_t)all, n * sizeof *all) == KERN_SUCCESS);
  return (int)n;
#else
  DIR *d = opendir("/proc/self/task");
  int n = 0;
  CHECK(d);
  for (const struct dirent *e; (e = readdir(d));) {
    char path[300], name[8] = "";
    snprintf(path, sizeof path, "/proc/self/task/%s/comm", e->d_name);
    FILE *f = *e->d_name == '.' ? NULL : fopen(path, "r");
    if (!f) continue;
    if (fgets(name, sizeof name, f) && strncmp(name, "iou-", 4)) n++; /* those of the kernel's come and go as it likes */
    fclose(f);
  }
  closedir(d);
  return n;
#endif
}
static struct { int64_t l, quiet, file; _Atomic int over; } g_left;
/* 4 KB of the stack each time, and looked at again behind the call: else GCC would make a loop of it. */
static __attribute__((noinline)) int goes_deep(int n) {
  volatile char some[4000];
  some[n] = 1;
  int below = n ? goes_deep(n - 1) : -1;
  return some[n] + below;
}
static void does_one(fjob *j) {
  char p[8] = "abcd";
  int64_t c, v = 1;
  void *cell = &v;
  IS(goes_deep(16), 16);
  switch (j->nth % 8) {
  case 0: IS(pion_aio_sleep(j->io, 1 + j->nth % 5), 0); break;
  case 1: case 2:
    c = j->nth % 8 == 1 ? pion_aio_accept(j->io, g_left.l, 20000) : pion_aio_connect(j->io, "127.0.0.1", 9, pion_aio_port(j->io, g_left.l), 20000);
    IS_OPEN(c);
    IS(pion_aio_send(j->io, c, p, 4, 20000), 0);
    IS(pion_aio_recv(j->io, c, p, 8, 20000), 4);
    v = pion_aio_recv(j->io, c, p, 8, 1); /* what it asked the system is taken back, unless the other one was faster */
    CHECK(v == PION_AIO_E_TIMED_OUT || !v);
    if (j->nth % 3) pion_aio_close(j->io, c); /* else the end of the Io does */
    break;
  case 3: IS(pion_aio_read_at(j->io, g_left.file, 0, p, 8), 8); break;
  case 4: pion_aio_blocking((void *)(uintptr_t)outside_brief, &cell); IS(v, 2); break;
  case 5: IS(__wrap_pion_chan_send(j->out, 7), 1); break;
  case 6: IS(__wrap_pion_chan_recv(j->in, &v), 1); IS(v, 7); break;
  default: /* nothing comes, and a cancel ends it */
    if (j->nth % 3 == 0) IS(pion_aio_accept(j->io, g_left.quiet, -1), PION_AIO_E_CANCELED);
    if (j->nth % 3 == 1) IS(pion_aio_sleep(j->io, 60000), PION_AIO_E_CANCELED);
    if (j->nth % 3 == 2) {
      pion_aio_done d;
      int64_t b = pion_aio_batch_open(j->io, 4, 64);
      v = pion_aio_batch_wait(b, &d, 1, 1);
      CHECK(!v || v == PION_AIO_E_CANCELED);
      pion_aio_batch_close(b);
    }
    return;
  }
  atomic_fetch_add(&g_left.over, 1);
}
static struct { int64_t first; chan *second; _Atomic int on, now, done; } g_twice;
static void comes_then(int32_t at) {
  if (at != 24 || !atomic_exchange(&g_twice.on, 0)) return;
  atomic_store(&g_twice.now, 1);
  UNTIL(atomic_load(&g_twice.done));
}
static void *rings_twice(void *p) {
  atomic_store(&g_twice.on, 1);
  pion_aio_task_cancel(g_twice.first);
  UNTIL(atomic_load(&g_twice.now));
  IS(__wrap_pion_chan_send(g_twice.second, 1), 1);
  atomic_store(&g_twice.done, 1);
  return p;
}
static void sleeps_until(fjob *j) { j->got = pion_aio_sleep(j->io, 60000); }
static void takes_that(fjob *j) {
  int64_t v;
  j->got = __wrap_pion_chan_recv(j->in, &v);
}
/* Another thread rings, and this one looks for whom. One that is woken just behind that has to ring again, or its task sleeps on: on
 * Windows for 5 s, elsewhere until something else comes. */
static void test_fiber_rung(int64_t io) {
  for (int64_t took = INT64_MAX; took > 2000000;) {
    pthread_t t;
    chan *c = g_twice.second = CHAN(1);
    fjob j[2] = {{.f = sleeps_until, .io = io}, {.f = takes_that, .io = io, .in = c}};
    atomic_store(&g_twice.now, 0);
    atomic_store(&g_twice.done, 0);
    int64_t from = now_us();
    pion_aio_test_gap(comes_then);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 2; i++) fgo(&j[i]);
    IS(pion_aio_sleep(io, 1), 0); /* both wait */
    g_twice.first = j[0].id;
    CHECK(!pthread_create(&t, NULL, rings_twice, NULL));
    pion_aio_group_exit();
    CHECK(!pthread_join(t, NULL));
    pion_aio_test_gap(NULL);
    took = now_us() - from;
    IS(j[0].got, PION_AIO_E_CANCELED);
    IS(j[1].got, 1);
    pion_rc_dec(c);
  }
}
/* `fds` was counted right behind something that is over, and the system may count what a thread had open for a moment after that one ended. So it may be too many, and then
 * fewer are open in the end (Windows). */
static void no_more_open(int still_open, int fds) {
  if (still_open > fds) IS(still_open, fds);
}
static void test_fiber_gives_back(void) {
  static fjob j[THINGS];
  int handles = pion_aio_test_open_handles(), fds = 0, threads = 0;
  int64_t memory = 0;
  for (int round = 0; round < TIMES(3, 2); round++) {
    int64_t io = pion_aio_open(PION_AIO_FIBERS, THINGS);
    chan *c = CHAN(1);
    CHECK(io > 0);
    g_left.l = pion_aio_listen(io, "127.0.0.1", 9, 0);
    g_left.quiet = pion_aio_listen(io, "127.0.0.1", 9, 0);
    g_left.file = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 0, 1);
    CHECK(g_left.l > 0 && g_left.quiet > 0 && g_left.file > 0);
    IS(pion_aio_write_at(io, g_left.file, 0, "for case 3", 8), 0);
    atomic_store(&g_left.over, 0);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < THINGS; i++) { j[i] = (fjob){.f = does_one, .io = io, .nth = i, .in = c, .out = c}; fgo(&j[i]); }
    while (atomic_load(&g_left.over) < THINGS / 8 * 7) IS(pion_aio_sleep(io, 1), 0);
    IS(pion_aio_group_cancel(io), 0);
    pion_aio_group_exit();
    pion_rc_dec(c);
    IS(pion_aio_shutdown(io), 0);
    no_stacks(); /* these go a moment later, unless somebody needs one */
    IS(pion_aio_test_open_handles(), handles);
    if (!round) { fds = count_fds(); threads = count_threads(); memory = memory_taken(); }
  }
  int still_open;
  for (int i = 0; ((still_open = count_fds()) > fds || count_threads() > threads) && i < 20000; i++) nap(1); /* the system takes a moment for a thread */
  no_more_open(still_open, fds);
  CHECK(count_threads() <= threads);
  if (getenv("SHOW")) fprintf(stderr, "%d handles, %d threads (%d before), %lld KB more\n", count_fds(), count_threads(), threads, (long long)(memory_taken() - memory) / 1024);
  CHECK(memory_taken() - memory < MUCH);
}
#include "pion_aio_own_test.h"
#include "pion_aio_abroad_test.h"
#include "pion_aio_release_test.h"
/* in `pion_aio_led_test.h` */
static void test_led_guests(int64_t io);
static void test_led_again(int64_t io);
/* One thread does all of these. What the kernel tells it, and when, has a part in them. */
static void test_fibers_alone(int64_t io) {
  RUN(test_fiber_times(io));
  RUN(test_fiber_overdue(io));
  RUN(test_fiber_bytes_once(io));
  RUN(test_fiber_bytes_sent_once(io));
  RUN(test_fiber_both_ways(io));
  RUN(test_fiber_quiet(io, 0, 0));
  RUN(test_fiber_quiet(io, 0, 1));
  RUN(test_fiber_looked_for(io));
  RUN(test_fiber_crews(io, 100000, 150, EATS));
  RUN(test_fiber_crews(io, 50, 0, ANSWERS));
  RUN(test_fiber_crews(io, 100000, 150, TALKS));
  RUN(test_fiber_crews(io, 100000, 150, HALVES));
  RUN(test_fiber_amid(io));
  RUN(test_fiber_answers(io));
  RUN(test_fiber_who_comes(io));
  RUN(test_fiber_tide(io));
#ifdef __linux__
  if (g_ringless) RUN(test_set_seen());
#endif
  RUN(test_fiber_few(io));
  RUN(test_fiber_doors(io));
  RUN(test_fiber_together(io));
  RUN(test_fiber_sleeps_at_once(io));
  for (int kind = 0; kind < 3; kind++) for (int n = 97; n <= 300; n += 203) RUN(test_fiber_own_work(io, kind, n));
  RUN(test_fiber_crowd(io));
}
/* One thread does all of these too, and they are about its tasks alone. */
static void test_woken_ends(int64_t io), test_woken_tokens(int64_t io, int sends, int its), test_woken_asks(int64_t io); /* `pion_aio_woken_test.h` */
static void test_fibers_by_turns(int64_t io) {
  RUN(test_fiber_stacks(io));
  RUN(test_own_ends());
  if (ON_MAC) return; /* the rest takes the same steps there as on Linux */
  RUN(test_records_few(pion_aio_open(PION_AIO_FIBERS, 1000), 1, 0));
  RUN(test_trays_few());
  RUN(test_fiber_crews(io, TIMES(0, 100000), 0, COMPUTES)); /* 0, as it is by itself, makes ten times as many turns */
#if TIMES(1, 0) /* a sanitizer has seen each kind now */
  RUN(test_fiber_crews(io, 100000, 0, EATS));
  RUN(test_fiber_crews(io, 50, 0, EATS));
  RUN(test_fiber_crews(io, 0, 0, EATS));
  RUN(test_fiber_crews(io, 100000, 0, THINKS));
  RUN(test_fiber_crews(io, 0, 0, TALKS));
  RUN(test_fiber_crews(io, 0, 0, HALVES));
#endif
  RUN(test_fiber_crew_time());
  RUN(test_fiber_crews_beside());
  RUN(test_fiber_worth());
  RUN(test_fiber_many());
  RUN(test_fiber_votes());
  RUN(test_fiber_mix());
  RUN(test_fiber_order());
  RUN(test_fiber_long(io));
  RUN(test_fiber_late(io));
  RUN(test_woken_ends(io));
  for (int sends = 0; sends < 2; sends++) RUN(test_woken_tokens(io, sends, pion_aio_test_halts()));
  RUN(test_woken_asks(io));
  RUN(test_fiber_begins(io, 300, 2000));
  RUN(test_fiber_begins(io, 300, 22000));
  RUN(test_fiber_begins(io, 64, 2000));
  RUN(test_fiber_among_pairs(io, 2, 0));
  RUN(test_fiber_among_pairs(io, 16, 0));
}
static void test_locks_of_one(int64_t io);
static void test_fibers_part(int part) {
#ifdef _WIN32
  int fds = count_fds();
#endif
  if (part == 0) RUN(test_fiber_held_before(0)); /* even before the first Io */
#ifdef __SANITIZE_ADDRESS__
  if (part == 0 && !g_again) RUN(test_fiber_notes_go());
#endif
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 1000);
  int handles = pion_aio_test_open_handles();
#ifndef _WIN32
  int fds = count_fds();
#endif
  CHECK(io > 0);
  if (part == 0) {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    RUN(test_fiber_told(io));
#endif
    RUN(test_fiber_busy(io));
    char why[96];
    IS(pion_aio_reason(io, why, 95) > 0, g_ringless);
#ifdef __x86_64__
    RUN(test_fiber_goes_along(io));
#endif
    RUN(test_fiber_ended());
    RUN(test_fiber_rung(io));
#ifdef _WIN32
    RUN(test_fiber_readers(io));
    test_notes(io);
    BY_AFD(RUN(test_fiber_ended()); RUN(test_fiber_ends_there(io)); RUN(test_fiber_both_ways(io)); RUN(test_fiber_takes_back(io)); RUN(test_fiber_readers(io)));
#endif
    RUN(test_fiber_memory(io));
    RUN(test_fiber_cancel_late(io));
    RUN(test_fiber_held_before(io));
    RUN(test_fiber_held_across(io));
    RUN(test_fiber_lock_again(io, 0));
    RUN(test_fiber_lock_again(io, 31));
    test_locks_of_one(io);
  } else if (part == 1) {
    RUN(test_fiber_sleep(io));
#ifdef __APPLE__
    RUN(test_in_time(io));
#endif
    RUN(test_fiber_rounding(io));
#ifdef __x86_64__
    RUN(test_fiber_traps(io));
#endif
    RUN(test_fiber_full_ring(io));
    RUN(test_fiber_time_among_busy(io));
    RUN(test_fiber_pair_at_end(io));
    RUN(test_fiber_files(io));
    RUN(test_fiber_same(io));
    RUN(test_fiber_left(io));
    RUN(test_fiber_fair(io, 100));
    RUN(test_fiber_fair(io, 300));
    RUN(test_fiber_fair_times(io));
    RUN(test_fiber_fair_late(io));
    if (!TSAN && !LINUX_HAS_IT) test_fibers_alone(io);
    if (!TSAN && !g_again) test_fibers_by_turns(io);
  } else if (part == 2) {
    if (!LINUX_HAS_IT) RUN(test_fiber_shared(io));
    RUN(test_fiber_channels(io));
    if (!g_again && !LINUX_HAS_IT) ALWAYS(test_chan(io));
    RUN(test_fiber_door(io));
#ifdef __linux__
    if (g_ringless) { RUN(test_fiber_deaf(io)); RUN(test_fiber_set_full(io)); }
#endif
    RUN(test_fiber_door_busy(io));
    RUN(test_fiber_nested_cancel(io));
    RUN(test_fiber_cancels(io));
    RUN(test_fiber_ended_inside());
#ifdef __APPLE__
    RUN(test_fiber_cancel_in_full(io));
    RUN(test_fiber_left_before(io));
#endif
    if (g_again) RUN(test_fiber_datagrams(io));
    else RUN(test_fiber_calls(io));
    RUN(test_transfer());
    RUN(test_kept_first(pion_aio_open(PION_AIO_FIBERS, 1000)));
    RUN(test_share(io));
    RUN(test_fiber_let_go(io));
    if (!g_again) ALWAYS(test_releases(io));
#if !defined(__SANITIZE_THREAD__) && !defined(_WIN32)
    if (!g_again) RUN(test_released_locked());
#endif
    RUN(test_fiber_slots_closing());
    for (int i = 0; i < 4; i++) RUN(test_record_pinned(i & 1, i >> 1));
    for (int i = 0; i < 2; i++) RUN(test_record_used_up(i));
    if (!g_again) RUN(test_trays_left());
    RUN(test_trays_gone());
  } else {
    RUN(test_own(io));
    RUN(test_own_outside(io));
    RUN(test_own_body(io));
    test_abroad_all(io);
    RUN(test_fiber_scope(io));
    if (!g_again) RUN(test_fiber_scope_shared(io));
    RUN(test_fiber_batches(io));
    RUN(test_fiber_batch_of_threads(io));
    RUN(test_fiber_batch_alone(io));
    test_sends(io, FIBER);
    RUN(test_fiber_short(io));
    RUN(test_fiber_no_room(io));
#ifdef __linux__
    RUN(test_fiber_fast_send(io));
    if (!g_ringless) RUN(test_fiber_fast_send_told());
#endif
    RUN(test_led_guests(io));
    RUN(test_led_again(io));
    RUN(test_fiber_no_stack());
  }
  IS(g_held, 0);
  IS(pion_aio_test_owned(), 0);
  IS(pion_aio_test_open_handles(), handles);
#ifndef _WIN32 /* each thread that waits there for more to do has a handle: `test_fiber_gives_back` counts them all */
  IS(count_fds(), fds);
#endif
  IS(pion_aio_shutdown(io), 0);
  if (part == 3) {
    RUN(test_fiber_hands());
    if (!LINUX_HAS_IT) RUN(test_fiber_gives_back());
  }
  no_stacks(); /* on Windows wait for stall_watch to exit so the next section does not count its thread handle */
#ifdef _WIN32
  int still_open;
  for (int i = 0; (still_open = count_fds()) > fds && i < 2000; i++) nap(1);
  no_more_open(still_open, fds);
  RUN(test_notes_over());
#endif
}
#ifndef _WIN32
static void test_fibers(void) {
  for (int part = 0; part < 4; part++) test_fibers_part(part);
}
#endif
/* ---- More than one core ---- */
int32_t pion_aio_test_here(int32_t what);
enum { HERE_IDLE, HERE_LOOKS, HERE_DOZES, HERE_HAND, HERE_RING, HERE_PACE, HERE_SLOW, HERE_TALKS, HERE_GAVE_UP, HERE_LACKS, HERE_FRESH, HERE_TAKEN, HERE_ASLEEP, HERE_LASTS, HERE_NTH, HERE_USED };
#define HERE(what) pion_aio_test_here(HERE_##what) /* threads of this Io with nothing to do, and so on; of this thread; of this task */
static void *only_waits(void *p) { /* another guest, which sleeps all the time until it is told that all is over */
  fjob *of = p;
  int64_t v;
  IS(pion_aio_group_enter(of->io), 0);
  of->got = 1;
  IS(__wrap_pion_chan_recv(of->in, &v), 1);
  pion_aio_group_exit();
  return NULL;
}
static void here(fjob *j) { j->got = this_thread(); }
static void waits_here(fjob *j) { here(j); IS(pion_aio_sleep(j->io, 30), 0); here(j); }
static int on_threads(const fjob *j, int n, int *most) { /* how many there are, and the tasks of the busiest one */
  int different = 0;
  *most = 0;
  for (int i = 0; i < n; i++) {
    int same = 0, before = 0;
    for (int k = 0; k < n; k++) if (j[k].got == j[i].got) { same++; before += k < i; }
    different += !before;
    if (same > *most) *most = same;
  }
  return different;
}
static void waits_for_all(fjob *j) {
  _Atomic int *n = (_Atomic int *)(uintptr_t)j->a;
  here(j);
  atomic_fetch_add(n, 1);
  while (atomic_load(n) < 40) IS(pion_aio_sleep(j->io, 1), 0);
}
static void waits_until(fjob *j) { while (!atomic_load((_Atomic int *)(uintptr_t)j->a)) { IS(pion_aio_sleep(j->io, 1), 0); j->got = 1; } }
/* Those that wait spread evenly, and those that are over at once are not given to others. Where a thread does not get its
 * turn another one helps it out, so on a busy machine they do not spread evenly each time. */
int32_t pion_aio_test_missed(void); /* tasks that only the backstop found, see `HANDS` */
int32_t pion_aio_test_given(void), pion_aio_test_called(void);
static void test_cores_spread(int64_t io) {
  fjob j[41];
  int most = 40, threads = 0;
  for (int round = 0; most > 40 / g_cores || threads != g_cores; round++) {
    SAY_WHY(round == 100, "%d threads had one, the busiest %d of 40\n", threads, most);
    _Atomic int n = 0;
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 40; i++) { j[i] = (fjob){.f = waits_for_all, .io = io, .a = (int64_t)(uintptr_t)&n}; fgo(&j[i]); }
    pion_aio_group_exit();
    threads = on_threads(j, 40, &most);
  }
  static fjob k[1000]; /* so many that whoever starts them lets some go first meanwhile */
  int32_t least = 1000;
  for (int round = 0; round < 5; round++) {
    _Atomic int go_on = 0; /* 41 others have begun that wait, the odd one here: so there are threads with less to do, and yet */
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 41; i++) { j[i] = (fjob){.f = waits_until, .io = io, .a = (int64_t)(uintptr_t)&go_on}; fgo(&j[i]); }
    for (int i = 0; i < 41; i++) while (!j[i].got) IS(pion_aio_sleep(io, 1), 0);
    int32_t given = pion_aio_test_given();
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 1000; i++) { k[i] = (fjob){.f = here, .io = io}; fgo(&k[i]); }
    pion_aio_group_exit();
    given = pion_aio_test_given() - given; /* until the first one is over they go where fewer have begun, each with a share of the rest: 1 + 24, 1 + 18, 1 + 13 */
    if (getenv("SHOW")) fprintf(stderr, "%d of 1000 that are over at once went to others\n", given);
    if (given < least) least = given;
    atomic_store(&go_on, 1);
    pion_aio_group_exit();
  }
  CHECK(least <= 60);
}
/* More stacks than a thread keeps for itself go to the others, and with the last thread they are gone. */
void pion_aio_test_second(int64_t ns);
static void test_cores_stacks(int64_t io) {
  fjob j[600];
  _Atomic int go_on = 0;
  pion_aio_test_second(100000000000); /* `stall_watch` gives some back only when it is asked to */
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 600; i++) { j[i] = (fjob){.f = waits_until, .io = io, .a = (int64_t)(uintptr_t)&go_on}; fgo(&j[i]); }
  IS(pion_aio_sleep(io, 5), 0);
  atomic_store(&go_on, 1);
  pion_aio_group_exit();
  CHECK(pion_aio_test_stacks(1) > 0);
  /* Even with a group open, two looks after the last stacks came in leave at most FIBER_WARM. Each other thread may
   * still hand in one batch after its last task called task_gone. One pass can take seconds to free stacks under ASan. */
  IS(pion_aio_group_enter(io), 0);
  int32_t left = pion_aio_test_stacks(1);
  for (int i = 0; left > 64 && i < 2 * g_cores; i++) {
    pion_aio_test_look();
    while (pion_aio_test_look_pending()) nap(1);
    left = pion_aio_test_stacks(1); /* takes the watch lock after the look */
  }
  CHECK(left <= 64);
  pion_aio_group_exit();
  pion_aio_test_second(1000000000);
}
/* Whoever starts many does not get far ahead of them. */
static void in_any_order(fjob *j) { atomic_fetch_add((_Atomic int *)(uintptr_t)j->a, 1); }
static void test_cores_ahead(int64_t io) {
  static fjob j[900];
  _Atomic int over = 0;
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 900; i++) {
    j[i] = (fjob){.f = in_any_order, .io = io, .a = (int64_t)(uintptr_t)&over};
    fgo(&j[i]);
    CHECK(i + 1 - over < 300); /* 64 here, and some may have gone to a thread that does not get its turn */
  }
  pion_aio_group_exit();
  IS(over, 900);
}
/* This thread only starts tasks and does none of them itself: not as many lie there as it would let go first. Where each has
 * something to do, whoever looks helps it each time, though it gets on with starting them. Where they are over at once it is
 * left to itself sooner or later. */
int64_t pion_aio_test_got_on(int32_t several);
void pion_aio_test_looks_in_time(int32_t yes), pion_aio_test_lasts(int64_t ns);
static void for_a_while(fjob *j) {
  works(50);
  in_any_order(j);
}
static void test_cores_only_starts(int64_t io) {
  static fjob j[500];
  _Atomic int over = 0;
  int64_t left = 0;
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 500; i++) {
    j[i] = (fjob){.f = for_a_while, .io = io, .a = (int64_t)(uintptr_t)&over};
    fgo(&j[i]);
    UNTIL(atomic_load(&over) >= (i < 10 ? i + 1 : i - 60));
    if (i == 9) left = pion_aio_test_got_on(1); /* one of them had four by now, so it is known how long the third took */
  }
  UNTIL(atomic_load(&over) >= 500);
  IS(pion_aio_test_got_on(1), left);
  /* A look goes by how many were started since the last one. Where the machine has too much to do that one was long ago, and it
   * can take half a minute until one finds enough. */
  pion_aio_test_looks_in_time(1);
#ifdef PION_AIO_SLOW
  pion_aio_test_lasts(1); /* there nothing is over at once */
#endif
  for (int round = 0; pion_aio_test_got_on(1) == left; round++) {
    SAY_WHY(round == 10000, "nobody left them to the one who started them\n");
    atomic_store(&over, 0);
    for (int i = 0; i < 60; i++) {
      j[i] = (fjob){.f = in_any_order, .io = io, .a = (int64_t)(uintptr_t)&over};
      fgo(&j[i]);
    }
    UNTIL(atomic_load(&over) >= 60);
  }
  pion_aio_test_looks_in_time(0);
  pion_aio_test_lasts(0);
  pion_aio_group_exit();
}
/* A single one is left to a thread that gets on, however long it takes. Once a second one lies there too somebody takes one. */
void pion_aio_test_get_on(int32_t yes);
static void test_cores_last_one(int64_t io) {
  fjob j[2];
  _Atomic int over = 0;
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 4 * g_cores; i++) { /* so it is known how long they take */
    j[0] = (fjob){.f = for_a_while, .io = io, .a = (int64_t)(uintptr_t)&over};
    fgo(&j[0]);
    UNTIL(atomic_load(&over) > i);
  }
  pion_aio_test_get_on(2);
  atomic_store(&over, 0);
  for (int i = 0; i < 2; i++) {
    j[i] = (fjob){.f = for_a_while, .io = io, .a = (int64_t)(uintptr_t)&over};
    fgo(&j[i]);
    UNTIL(atomic_load(&over) >= i);
    int64_t left = pion_aio_test_got_on(0);
    UNTIL(pion_aio_test_got_on(0) - left >= 3 || atomic_load(&over) > i);
    IS(over, i);
  }
  pion_aio_group_exit();
  IS(over, 2);
  pion_aio_test_get_on(0);
}
/* One that its starter waits for at once begins there, and no thread is called for it. */
static int begins_here(int64_t io, int waits) {
  fjob j = {.f = here, .io = io, .waits = waits};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_group_exit();
  return j.got == this_thread();
}
static void test_cores_lone(int64_t io) {
  int32_t called = pion_aio_test_called(), given = pion_aio_test_given(), n = 0;
  for (int round = 0; n <= 50; round++) { /* one that does not sleep yet may find it, on a busy machine above all */
    SAY_WHY(round == 100, "only %d of 100 began here\n", n);
    n = 0;
    for (int i = 0; i < 100; i++) n += begins_here(io, 1);
    IS(pion_aio_test_called(), called);
    IS(pion_aio_test_given(), given);
  }
  for (int i = 0; pion_aio_test_called() == called; i++) { /* else one is, once there is one that sleeps */
    SAY_WHY(i == 10000, "nobody was called\n");
    begins_here(io, 0);
    if (i % 100 == 99) IS(pion_aio_sleep(io, 1), 0);
  }
}
/* Who waits for another thread stays awake for that only while its own has nothing else to do, and a task that lies here and has
 * not begun is something: or that other thread would do all of them, one after the other. */
static void sends_from_here(fjob *j) { IS(__wrap_pion_chan_send(j->in, 1), 1); }
static void *waits_for_both(void *p) { /* a new thread: it has not looked on in vain yet */
  fjob *of = p, j = {.f = sends_from_here, .io = of->io, .in = of->in};
  int64_t v;
  IS(pion_aio_group_enter(of->io), 0);
  for (int lies = 1; lies >= 0; lies--) {
    IS(__wrap_pion_chan_recv(of->in, &v), 1); /* it comes from the other one, so the next may come soon */
    int32_t looked = pion_aio_test_looked();
    if (lies) fgo(&j);
    IS(__wrap_pion_chan_recv(of->in, &v), 1);
    IS(pion_aio_test_looked() - looked, !lies);
  }
  pion_aio_group_exit();
  return NULL;
}
static void test_cores_begins_first(int64_t io) {
  fjob of = {.io = io, .in = CHAN(1)};
  pthread_t t;
  pion_aio_test_beside(2);
  pion_aio_test_get_on(1); /* nobody takes the one that lies there */
  watch_waits();
  CHECK(!pthread_create(&t, NULL, waits_for_both, &of));
  for (int n = 1; n <= 4; n++) if (n != 2) { until_waits(n); IS(__wrap_pion_chan_send(of.in, 1), 1); }
  CHECK(!pthread_join(t, NULL));
  pion_aio_test_gap(NULL);
  pion_aio_test_get_on(0);
  pion_aio_test_beside(0);
  pion_rc_dec(of.in);
}
/* As many as there are cores, none of which ends before all of them have begun, and none ever waits: each needs a thread. */
static void meets(fjob *j) {
  _Atomic int *n = (_Atomic int *)(uintptr_t)j->a;
  atomic_fetch_add(n, 1);
  UNTIL(atomic_load(n) >= j->limit); /* on one thread they never meet */
}
static void meet(fjob *j) {
  _Atomic int n = 0;
  fjob k[8];
  IS(pion_aio_group_enter(j->io), 0);
  for (int i = 0; i < g_cores; i++) { k[i] = (fjob){.f = meets, .io = j->io, .a = (int64_t)(uintptr_t)&n, .limit = g_cores}; fgo(&k[i]); }
  pion_aio_group_exit();
}
static void test_cores_compute(int64_t io) {
  fjob j = {.f = meet, .io = io};
  for (int i = 0; i < 5; i++) {
    meet(&j);
    IS(pion_aio_group_enter(io), 0);
    fgo(&j); /* the same from a task */
    pion_aio_group_exit();
    usleep(300); /* the others may sleep by now, or not yet */
  }
}
/* Half of it given away, the other half done here, without waiting: each that is started begins elsewhere, the first one too. */
static void computes_on(fjob *j) {
  atomic_fetch_add((_Atomic int *)(uintptr_t)j->a, 1);
  UNTIL(atomic_load((_Atomic int *)(uintptr_t)j->a) >= 100);
}
static void test_cores_half(void) {
  for (int round = 0; round < TIMES(10, 3); round++) {
    int64_t io = pion_aio_open(PION_AIO_FIBERS, 200);
    for (int again = 0; again < 3; again++) {
      _Atomic int n = 0;
      fjob j[8];
      IS(pion_aio_group_enter(io), 0);
      for (int i = 1; i < g_cores; i++) {
        j[i] = (fjob){.f = computes_on, .io = io, .a = (int64_t)(uintptr_t)&n};
        fgo(&j[i]);
        UNTIL(atomic_load(&n) >= i);
      }
      atomic_store(&n, 100);
      pion_aio_group_exit();
    }
    IS(pion_aio_shutdown(io), 0);
  }
}
/* A thread that has a group of its own open never runs what another one started. */
static void *guest(void *p) {
  fjob *of = p, j[30];
  IS(pion_aio_group_enter(of->io), 0);
  for (int i = 0; i < 30; i++) { j[i] = (fjob){.f = i & 1 ? waits_here : busy, .io = of->io, .a = 60, .m = of->m}; fgo(&j[i]); }
  pion_aio_group_exit();
  for (int i = 1; i < 30; i += 2) for (int k = 0; k < 3; k++) CHECK(k == of->a || j[i].got != of[k - of->a].id);
  return NULL;
}
static void *guest_main(void *p) {
  fjob *of = p;
  static _Atomic int come;
  of->id = this_thread();
  atomic_fetch_add(&come, 1);
  UNTIL(atomic_load(&come) % 3 == 0);
  return guest(p);
}
static void test_cores_guests(int64_t io) {
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
  pthread_t t[3];
  fjob of[3];
  for (int i = 0; i < 3; i++) of[i] = (fjob){.io = io, .a = i, .m = &m};
  for (int i = 0; i < 3; i++) CHECK(!pthread_create(&t[i], NULL, guest_main, &of[i]));
  for (int i = 0; i < 3; i++) CHECK(!pthread_join(t[i], NULL));
}
/* Also not while it has nothing else to do and the other one's tasks compute: only a hired thread helps there. */
static void computes(fjob *j) { j->got = this_thread(); for (int64_t end = now_us() + 300; now_us() < end;) {} }
static void *idles(void *p) {
  fjob *of = p;
  IS(pion_aio_group_enter(of->io), 0);
  of->got = this_thread();
  IS(pion_aio_sleep(of->io, 15), 0);
  pion_aio_group_exit();
  return NULL;
}
static void test_cores_guest_idle(int64_t io) {
  for (int round = 0; round < 3; round++) {
    fjob of[3], j[60];
    pthread_t t[3];
    for (int i = 0; i < 3; i++) { of[i] = (fjob){.io = io}; CHECK(!pthread_create(&t[i], NULL, idles, &of[i])); }
    usleep(3000);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 60; i++) { j[i] = (fjob){.f = computes, .io = io}; fgo(&j[i]); }
    pion_aio_group_exit();
    for (int i = 0; i < 3; i++) CHECK(!pthread_join(t[i], NULL));
    for (int i = 0; i < 60; i++) for (int k = 0; k < 3; k++) CHECK(j[i].got != of[k].got);
  }
}
/* Two guests wait, and tasks of both lie on the same hired thread: each guest helps with its own there, not with the other's. */
static void starts_there(fjob *j) {
  fjob *k = (fjob *)(uintptr_t)j->a;
  IS(pion_aio_group_enter(j->io), 0);
  for (int i = 0; i < 20; i++) { k[i] = (fjob){.f = computes, .io = j->io}; fgo(&k[i]); }
  pion_aio_group_exit();
}
static void *waits_for_those(void *p) {
  fjob *of = p, first = {.f = starts_there, .io = of->io, .a = of->a};
  of->got = this_thread();
  IS(pion_aio_group_enter(of->io), 0);
  fgo(&first);
  for (int64_t end = now_us() + 1000; now_us() < end;) {} /* meanwhile it begins on a hired thread */
  pion_aio_group_exit();
  return NULL;
}
static void test_cores_whose(int64_t io) {
  for (int round = 0; round < 5; round++) {
    fjob of[2], k[2][20];
    pthread_t t[2];
    for (int i = 0; i < 2; i++) { of[i] = (fjob){.io = io, .a = (int64_t)(uintptr_t)k[i]}; CHECK(!pthread_create(&t[i], NULL, waits_for_those, &of[i])); }
    for (int i = 0; i < 2; i++) CHECK(!pthread_join(t[i], NULL));
    for (int i = 0; i < 20; i++) for (int o = 0; o < 2; o++) CHECK(k[o][i].got != of[!o].got);
  }
}
/* Tasks on every thread, some with a group of their own, all waiting: one cancel or the end of the Io reaches each. */
static void waits_deep(fjob *j) {
  if (j->a <= 0) { sleeps(j); return; }
  fjob k[2];
  IS(pion_aio_group_enter(j->io), 0);
  for (int i = 0; i < 2; i++) {
    k[i] = (fjob){.f = waits_deep, .io = j->io, .a = j->a - 1};
    fbegin(k[i].io, &k[i], fjob_run);
    if (k[i].id < 0) { CHECK(k[i].id == PION_AIO_E_CLOSED); k[i].got = k[i].id; }
  }
  pion_aio_group_exit();
  for (int i = 0; i < 2; i++) CHECK(k[i].got == PION_AIO_E_CANCELED || k[i].got == PION_AIO_E_CLOSED);
  j->got = k[0].got;
}
static void test_cores_cancel(int64_t io) {
  for (int round = 0; round < 30; round++) {
    fjob j[12];
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 12; i++) { j[i] = (fjob){.f = waits_deep, .io = io, .a = i % 3}; fgo(&j[i]); }
    if (round % 3) IS(pion_aio_sleep(io, round % 3 - 1), 0); /* before they begin, while they do, once they wait */
    IS(pion_aio_group_cancel(io), 0);
    for (int i = 0; i < 12; i++) IS(j[i].got, PION_AIO_E_CANCELED);
    pion_aio_group_exit();
  }
}
/* A cancel of one group is nothing to another one, wherever their tasks are. */
static void own_group(fjob *j) {
  fjob k[6];
  IS(pion_aio_group_enter(j->io), 0);
  for (int i = 0; i < 6; i++) { k[i] = (fjob){.f = j->a ? sleeps : ends_soon, .io = j->io}; fgo(&k[i]); }
  if (j->a) IS(pion_aio_group_cancel(j->io), 0);
  pion_aio_group_exit();
  for (int i = 0; i < 6; i++) IS(k[i].got, j->a ? PION_AIO_E_CANCELED : 0);
  IS(pion_aio_check(j->io), 0);
}
static void test_cores_cancel_one(int64_t io) {
  for (int round = 0; round < 30; round++) {
    fjob j[12];
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 12; i++) { j[i] = (fjob){.f = own_group, .io = io, .a = i & 1}; fgo(&j[i]); }
    pion_aio_group_exit();
  }
}
static void *ends_io(void *p) { usleep((unsigned)(((fjob *)p)->a * 100)); IS(pion_aio_shutdown(((fjob *)p)->io), 0); return NULL; }
static void test_cores_shutdown(void) {
  for (int round = 0; round < 30; round++) {
    pion_aio_test_post_gap(round % 2 ? 300 : 0); /* whoever was woken is over before its waker has done */
    int64_t io = pion_aio_open(PION_AIO_FIBERS, 200);
    fjob j[12], end = {.io = io, .a = round};
    pthread_t t;
    CHECK(!pthread_create(&t, NULL, ends_io, &end));
    int32_t e = pion_aio_group_enter(io);
    if (e) IS(e, PION_AIO_E_CLOSED);
    else {
      int n = 0;
      for (; n < 12; n++) {
        j[n] = (fjob){.f = waits_deep, .io = io, .a = n % 3};
        fbegin(j[n].io, &j[n], fjob_run);
        if (j[n].id < 0) { IS(j[n].id, PION_AIO_E_CLOSED); break; }
      }
      pion_aio_group_exit();
      while (n--) CHECK(j[n].got == PION_AIO_E_CLOSED || j[n].got == PION_AIO_E_CANCELED);
    }
    CHECK(!pthread_join(t, NULL));
  }
  pion_aio_test_post_gap(0);
}
/* A thread's group is over as soon as two others woke both its tasks, and the signal of the first comes late. */
static void gets_one(fjob *j) { int64_t v; IS(__wrap_pion_chan_recv(j->in, &v), 1); }
static void *has_two(void *p) {
  fjob *of = p, j[2];
  IS(pion_aio_group_enter(of->io), 0);
  for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = gets_one, .io = of->io, .in = i ? of->out : of->in}; fgo(&j[i]); }
  pion_aio_group_exit();
  return NULL;
}
static void *wakes(void *p) { usleep((unsigned)((fjob *)p)->a); IS(__wrap_pion_chan_send(((fjob *)p)->in, 1), 1); return NULL; }
static void test_fiber_exit_wake(int64_t io) {
  pion_aio_test_post_gap(300);
  for (int round = 0; round < 30; round++) {
    chan *c[2] = {CHAN(1), CHAN(1)};
    fjob j[3] = {{.io = io, .in = c[0], .out = c[1]}, {.in = c[0], .a = 1000}, {.in = c[1], .a = 1150}};
    pthread_t t[3];
    for (int i = 0; i < 3; i++) CHECK(!pthread_create(&t[i], NULL, i ? wakes : has_two, &j[i]));
    for (int i = 0; i < 3; i++) CHECK(!pthread_join(t[i], NULL));
    for (int i = 0; i < 2; i++) pion_rc_dec(c[i]);
  }
  pion_aio_test_post_gap(0);
}
/* A task of one Io has a group in another one, both with threads of their own. */
static void visits(fjob *j) {
  fjob k[4];
  IS(pion_aio_group_enter(j->io), 0);
  for (int i = 0; i < 4; i++) { k[i] = (fjob){.f = i & 1 ? waits_here : busy, .io = j->io, .a = 60, .m = j->m}; fgo(&k[i]); }
  pion_aio_group_exit();
  for (int i = 0; i < 4; i++) j->got += i & 1 ? 0 : k[i].got;
}
static void test_cores_two(int64_t io) {
  int64_t other = pion_aio_open(PION_AIO_FIBERS, 200);
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
  int64_t all = 0;
  for (int round = 0; round < 5; round++) {
    fjob j[20];
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 20; i++) { j[i] = (fjob){.f = i & 1 ? visits : waits_here, .io = i & 1 ? other : io, .m = &m}; }
    for (int i = 0; i < 20; i++) {
      fbegin(io, &j[i], fjob_run);
      CHECK(j[i].id > 0);
    }
    pion_aio_group_exit();
    for (int i = 1; i < 20; i += 2) all += j[i].got;
  }
  IS(m.v, all);
  IS(pion_aio_shutdown(other), 0);
}
/* A hired thread of one Io is a guest of another one, and looks for work there for as long as this goes on: a thread there
 * starts one small task after the other and does not turn to them, but has fewer than it, so it gets none. The first Io
 * needs its help all the same, and before that is over. */
typedef struct { int64_t io, other; _Atomic int busy, over, met; } two_ios;
static void starts_more(fjob *j) {
  two_ios *w = (two_ios *)(uintptr_t)j->a;
  enum { MOST = 120000 }; /* `RUN` ends the test before that many went by, half a ms apart */
  fjob *k = calloc(MOST, sizeof *k); /* a place for each, since nothing says when one of them is over */
  CHECK(k);
  IS(pion_aio_group_enter(j->io), 0);
  for (int i = 0; !atomic_load(&w->over); i++) {
    CHECK(i < MOST);
    k[i] = (fjob){.f = here, .io = j->io};
    fgo(&k[i]);
    if (i < 4) continue;
    atomic_store(&w->busy, 1);
    usleep(500);
  }
  pion_aio_group_exit();
  free(k);
}
static void looks_there(fjob *j) {
  two_ios *w = (two_ios *)(uintptr_t)j->a;
  fjob k[2] = {{.f = ends_soon, .io = w->other}, {.f = starts_more, .io = w->other, .a = j->a}};
  IS(pion_aio_group_enter(w->other), 0);
  for (int i = 0; i < 2; i++) fgo(&k[i]);
  pion_aio_group_exit();
  j->got = 1;
}
static void *needs_both(void *p) {
  two_ios *w = p;
  fjob j[2];
  while (!atomic_load(&w->busy)) usleep(100);
  usleep(20000);
  IS(pion_aio_group_enter(w->io), 0);
  for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = meets, .io = w->io, .a = (int64_t)(uintptr_t)&w->met, .limit = 2}; fgo(&j[i]); }
  pion_aio_group_exit();
  atomic_store(&w->over, 1);
  return NULL;
}
static void test_cores_two_looks(void) {
  two_ios w = {.io = pion_aio_open(PION_AIO_FIBERS, 200), .other = pion_aio_open(PION_AIO_FIBERS, 1000)};
  fjob j[12];
  pthread_t t;
  IS(pion_aio_group_enter(w.io), 0);
  for (int i = 0; i < 11; i++) { j[i] = (fjob){.f = sleeps, .io = w.io}; fgo(&j[i]); } /* nothing else ever wakes that thread */
  IS(pion_aio_sleep(w.io, 5), 0);
  j[11] = (fjob){.f = looks_there, .io = w.io, .a = (int64_t)(uintptr_t)&w};
  fgo(&j[11]); /* the hired thread has fewer */
  CHECK(!pthread_create(&t, NULL, needs_both, &w));
  while (!j[11].got) IS(pion_aio_sleep(w.io, 1), 0);
  CHECK(!pthread_join(t, NULL));
  IS(pion_aio_group_cancel(w.io), 0);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(w.other), 0);
  IS(pion_aio_shutdown(w.io), 0);
}
/* The one that looks finds nothing for itself, and another thread's task came meanwhile: who started that saw that somebody
 * looks. The hired thread sleeps by then, and nothing but that task ever wakes it. */
typedef struct { int64_t io; chan *begun, *done; _Atomic int stage, met; int64_t guest; } handed;
static void small_group(fjob *j) {
  handed *w = (handed *)(uintptr_t)j->a;
  int64_t v;
  int none = 0;
  here(j);
  if (j->got == w->guest || !atomic_compare_exchange_strong(&w->stage, &none, 1)) {
    IS(pion_aio_sleep(j->io, 1), 0); /* one that does not wait would keep the next ones here */
    return;
  }
  IS(__wrap_pion_chan_send(w->begun, 1), 1);
  IS(pion_aio_sleep(j->io, 5), 0); /* the first thread has nothing to do by now */
  fjob k = {.f = here, .io = j->io};
  IS(pion_aio_group_enter(j->io), 0);
  fgo(&k); /* it is called for that, and comes too late */
  atomic_store(&w->stage, 2);
  pion_aio_group_exit();
  IS(__wrap_pion_chan_recv(w->done, &v), 1);
}
static void *starts_two(void *p) {
  handed *w = p;
  fjob j[2];
  int64_t v;
  IS(__wrap_pion_chan_recv(w->begun, &v), 1);
  UNTIL(atomic_load(&w->stage) >= 2);
  usleep(4500); /* the hired thread has done its own and sleeps; the first one has looked, and has not said yet that it stops */
  IS(pion_aio_group_enter(w->io), 0);
  for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = meets, .io = w->io, .a = (int64_t)(uintptr_t)&w->met, .limit = 2}; fgo(&j[i]); }
  pion_aio_group_exit();
  IS(__wrap_pion_chan_send(w->done, 1), 1);
  return NULL;
}
static void test_cores_handed_on(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 200);
  for (int round = 0; round < 10; round++) {
    handed w = {.io = io, .begun = CHAN(1), .done = CHAN(1), .guest = this_thread()};
    fjob j[4], one = {.f = ends_soon, .io = io};
    pthread_t t;
    IS(pion_aio_group_enter(io), 0);
    fgo(&one); /* one that waited, so the next ones spread */
    pion_aio_group_exit();
    pion_aio_test_post_gap(3000);
    CHECK(!pthread_create(&t, NULL, starts_two, &w));
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 4; i++) { j[i] = (fjob){.f = small_group, .io = io, .a = (int64_t)(uintptr_t)&w}; fgo(&j[i]); }
    while (atomic_load(&w.stage) < 1) { fjob k = {.f = small_group, .io = io, .a = (int64_t)(uintptr_t)&w}; IS(pion_aio_group_enter(io), 0); fgo(&k); IS(pion_aio_sleep(io, 1), 0); pion_aio_group_exit(); }
    pion_aio_group_exit();
    CHECK(!pthread_join(t, NULL));
    pion_aio_test_post_gap(0);
    pion_rc_dec(w.begun);
    pion_rc_dec(w.done);
  }
  IS(pion_aio_shutdown(io), 0);
}
/* The Io ends while a thread is still being hired: the task for which that was has been taken by another one meanwhile. */
typedef struct { int64_t io; _Atomic int begun, go, over; } hired_late;
static void frees_itself(fjob *j) {
  hired_late *w = (hired_late *)(uintptr_t)j->a;
  atomic_store(&w->begun, 1);
  UNTIL(atomic_load(&w->go));
  for (int64_t end = now_us() + 5000; now_us() < end;) {} /* the new thread is on its way by then, and slow */
  pion_aio_test_post_gap(0);
}
static void ends_it(fjob *j) { atomic_store(&((hired_late *)(uintptr_t)j->a)->over, 1); }
static void *ends_then(void *p) {
  hired_late *w = p;
  while (!atomic_load(&w->over)) usleep(100);
  IS(pion_aio_shutdown(w->io), 0);
  return NULL;
}
static void test_cores_hired_late(void) {
  int fds = count_fds();
  for (int round = 0; round < 5; round++) {
    hired_late w = {.io = pion_aio_open(PION_AIO_FIBERS, 200)};
    fjob j = {.f = frees_itself, .io = w.io, .a = (int64_t)(uintptr_t)&w}, k = {.f = ends_it, .io = w.io, .a = j.a};
    pthread_t t;
    CHECK(!pthread_create(&t, NULL, ends_then, &w));
    IS(pion_aio_group_enter(w.io), 0);
    fgo(&j);
    UNTIL(atomic_load(&w.begun)); /* on the first hired thread, since this one computes */
    pion_aio_test_post_gap(30000);
    atomic_store(&w.go, 1);
    fgo(&k);
    pion_aio_group_exit();
    CHECK(!pthread_join(t, NULL));
    IS(count_fds(), fds);
  }
}
/* One that does not get on is helped by an idle thread, however much that has, never by one that computes too. */
typedef struct { _Atomic int64_t clear, also; _Atomic int over, met, left; int64_t from; } crowded; /* those that began at these two threads end */
static void sits(fjob *j) {
  crowded *w = (crowded *)(uintptr_t)j->a;
  here(j);
  while (!atomic_load(&w->over) && atomic_load(&w->clear) != j->got && atomic_load(&w->also) != j->got) IS(pion_aio_sleep(j->io, 1), 0);
  atomic_fetch_add(&w->left, 1);
}
static void meets_there(fjob *j) { /* not at the thread that starts them, or the second one would never come */
  crowded *w = (crowded *)(uintptr_t)j->a;
  here(j);
  if (j->got == w->from) return;
  atomic_fetch_add(&w->met, 1);
  UNTIL(atomic_load(&w->met) >= 2 || atomic_load(&w->over));
}
static void test_cores_idle_helps(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 200), me = this_thread();
  for (int round = 0, times = 0; round < 10; times++) {
    SAY_WHY(times == 200, "only %d went as they should\n", round);
    crowded w = {.from = me};
    fjob j[24], k[2];
    int64_t other = 0;
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 24; i++) { j[i] = (fjob){.f = sits, .io = io, .a = (int64_t)(uintptr_t)&w}; fgo(&j[i]); }
    for (int i = 0; i < 24; i++) while (!j[i].got) IS(pion_aio_sleep(io, 1), 0);
    for (int i = 0; i < 24; i++) if (j[i].got != me) other = j[i].got;
    if (!other) { /* no other thread has had a turn */
      atomic_store(&w.over, 1);
      pion_aio_group_exit();
      continue;
    }
    int there = 0, mine = 0;
    for (int i = 0; i < 24; i++) { there += j[i].got == other; mine += j[i].got == me; }
    /* That thread has the least once those are over. Before that the next one may stay here, and wait for this very thread. */
    atomic_store(&w.clear, other);
    while (atomic_load(&w.left) < there) IS(pion_aio_sleep(io, 1), 0);
    k[0] = (fjob){.f = meets_there, .io = io, .a = (int64_t)(uintptr_t)&w};
    k[1] = k[0];
    fgo(&k[0]);
    while (!k[0].got) IS(pion_aio_sleep(io, 1), 0);
    if (k[0].got != me) { /* else some have moved meanwhile, and this thread had the least */
      atomic_store(&w.also, me); /* as it has now: whoever is idle has more to do than either of the two that compute */
      for (int left = 0, naps = 0; left < there + mine && naps < 100; naps++) {
        IS(pion_aio_sleep(io, 1), 0);
        if (atomic_load(&w.left) != left) { left = atomic_load(&w.left); naps = 0; }
      }
      if (atomic_load(&w.left) >= there + mine) { /* else one went to the thread of the first one meanwhile, and there nobody goes on before that one is through */
        fgo(&k[1]);
        UNTIL(atomic_load(&w.met) >= 2); /* the first one computes until the second one has begun, and so does this thread */
        round++;
      }
    }
    atomic_store(&w.over, 1);
    pion_aio_group_exit();
  }
  IS(pion_aio_shutdown(io), 0);
}
/* A thread that has a group in two Ios gives tasks of the one to a thread of that one, also when the other one has a thread
 * with nothing to do, but no task here that could go there. */
static void toils(fjob *j) { /* until those where it began have to go, or all */
  crowded *w = (crowded *)(uintptr_t)j->a;
  here(j);
  while (!atomic_load(&w->over) && atomic_load(&w->clear) != j->got) {
    for (int64_t end = now_us() + 1000; atomic_load(&w->clear) && now_us() < end;) {} /* so that a round takes long */
    IS(pion_aio_sleep(j->io, 1), 0);
  }
}
static void test_cores_two_even(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 500), idle = pion_aio_open(PION_AIO_FIBERS, 10), other = 0;
  static fjob j[400];
  crowded w = {0};
  chan *c = CHAN(1);
  IS(pion_aio_group_enter(io), 0);
  for (int n = 0, mine = 0; mine < 40 || !other; n++) {
    CHECK(n < 400);
    if (mine >= 40) IS(pion_aio_sleep(io, 50), 0); /* no other thread has had a turn */
    j[n] = (fjob){.f = toils, .io = io, .a = (int64_t)(uintptr_t)&w};
    fgo(&j[n]);
    while (!j[n].got) IS(pion_aio_sleep(io, 1), 0);
    if (j[n].got == this_thread()) mine++;
    else other = j[n].got;
  }
  IS(pion_aio_group_enter(idle), 0);
  fjob k[2] = {{.f = gets_one, .io = idle, .in = c}, {.f = gets_one, .io = idle, .in = c}};
  for (int i = 0; i < 2; i++) fgo(&k[i]);
  int64_t moved = pion_aio_test_moved();
  atomic_store(&w.clear, other);
  for (int64_t end = now_us() + 20000000; pion_aio_test_moved() == moved;) { CHECK(now_us() < end); IS(pion_aio_sleep(idle, 1), 0); }
  atomic_store(&w.over, 1);
  for (int i = 0; i < 2; i++) IS(__wrap_pion_chan_send(c, 1), 1);
  pion_aio_group_exit();
  pion_aio_group_exit();
  pion_rc_dec(c);
  IS(pion_aio_shutdown(idle), 0);
  IS(pion_aio_shutdown(io), 0);
}
/* What only a guest can take may lie behind others that it must not run. */
typedef struct { int64_t io; chan *go; _Atomic int chosen[2], first, over; } behind;
static void ran(fjob *j) { atomic_store((_Atomic int *)(uintptr_t)j->a, 1); }
static void behind_task(fjob *j) { /* `limit`: whose guest's it is */
  behind *w = (behind *)(uintptr_t)j->a;
  int64_t v;
  fjob k[2];
  here(j);
  while (!atomic_load(&w->chosen[j->limit])) IS(pion_aio_sleep(j->io, 1), 0);
  if (atomic_load(&w->chosen[j->limit]) != j->nth + 1) return;
  if (j->limit) { /* it goes on as soon as the other one waits, and then computes until its own task has run */
    atomic_fetch_add(&w->first, 1);
    IS(__wrap_pion_chan_recv(w->go, &v), 1);
    IS(pion_aio_group_enter(j->io), 0);
    k[0] = (fjob){.f = ran, .io = j->io, .a = (int64_t)(uintptr_t)&w->over};
    fgo(&k[0]);
    UNTIL(atomic_load(&w->over));
    pion_aio_group_exit();
    return;
  }
  while (!atomic_load(&w->first)) IS(pion_aio_sleep(j->io, 1), 0);
  IS(pion_aio_sleep(j->io, 5), 0);
  IS(pion_aio_group_enter(j->io), 0);
  IS(__wrap_pion_chan_send(w->go, 1), 1);
  for (int i = 0; i < 2; i++) { k[i] = (fjob){.f = here, .io = j->io}; fgo(&k[i]); }
  pion_aio_group_exit();
}
typedef struct { behind *w; int which; } behind_guest;
static void *behind_starts(void *p) {
  behind_guest *b = p;
  behind *w = b->w;
  fjob j[60], one = {.f = ends_soon, .io = w->io};
  int32_t at = -1;
  IS(pion_aio_group_enter(w->io), 0);
  fgo(&one);
  pion_aio_group_exit();
  IS(pion_aio_group_enter(w->io), 0);
  for (int32_t n = 0; at < 0; n += 6) { /* until one is on the hired thread, like the other guest's: that one may have more there */
    CHECK(n < 60);
    for (int32_t i = n; i < n + 6; i++) { j[i] = (fjob){.f = behind_task, .io = w->io, .a = (int64_t)(uintptr_t)w, .limit = b->which, .nth = i}; fgo(&j[i]); }
    for (int32_t i = n; i < n + 6; i++) {
      while (!j[i].got) IS(pion_aio_sleep(w->io, 1), 0);
      if (j[i].got != this_thread()) at = i;
    }
    if (at < 0) IS(pion_aio_sleep(w->io, 20 * n), 0); /* no other thread has had a turn */
  }
  atomic_store(&w->chosen[b->which], at + 1);
  if (!b->which) UNTIL(atomic_load(&w->over)); /* this one does not take any */
  pion_aio_group_exit();
  return NULL;
}
static void test_cores_behind(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 200);
  /* The hired thread is there before the guests come. It may begin late, and as long as one guest waits for it all that the
   * other one starts stays with that one. */
  fjob first = {.f = here, .io = io};
  pion_aio_test_post_gap(50000);
  IS(pion_aio_group_enter(io), 0);
  fgo(&first);
  UNTIL(first.got); /* it runs only there, since this thread computes */
  pion_aio_test_post_gap(0);
  pion_aio_group_exit();
  for (int round = 0; round < 10; round++) {
    behind w = {.io = io, .go = CHAN(1)};
    behind_guest b[2] = {{&w, 0}, {&w, 1}};
    pthread_t t[2];
    for (int i = 0; i < 2; i++) CHECK(!pthread_create(&t[i], NULL, behind_starts, &b[i]));
    for (int i = 0; i < 2; i++) CHECK(!pthread_join(t[i], NULL));
    pion_rc_dec(w.go);
  }
  IS(pion_aio_shutdown(io), 0);
}
/* As `test_close_in_use`, with tasks: they are on every thread, and one of them closes what the others use. */
static void fib_uses(fjob *j) { cu_uses((shared *)(uintptr_t)j->a); }
static void fib_batch(fjob *j) { cu_batch((shared *)(uintptr_t)j->a); }
static void fib_reads(fjob *j) {
  char x[16];
  int32_t r = pion_aio_recv(j->io, j->a, x, 16, -1);
  CHECK(r > 0 || over_or(r, PION_AIO_E_CANCELED));
  for (int i = 0; i < r; i++) CHECK(x[i] == mark(j->a));
}
static void fib_cancels(fjob *j) {
  shared *s = (shared *)(uintptr_t)j->a;
  while (!s->over) {
    fjob k = {.f = fib_reads, .io = s->io, .a = s->c};
    IS(pion_aio_group_enter(s->io), 0);
    fgo(&k);
    IS(pion_aio_sleep(s->io, k.a & 1), 0); /* before it waits, or while it does */
    pion_aio_task_cancel(k.id);
    pion_aio_group_exit();
  }
}
static void fib_closes(fjob *j) {
  shared *s = (shared *)(uintptr_t)j->a;
  int raw = (int)j->limit, next;
  for (int i = 0; i < TIMES(300, 100); i++) {
    int64_t old = s->c, c;
    char x = mark(old);
    CHECK(put(raw, &x, 1) == 1);
    if (i % 3 == 0) IS(pion_aio_sleep(s->io, 1), 0);
    c = pair(s->io, s->l, &next);
    if (i & 1) s->c = c;
    pion_aio_close(s->io, old);
    s->c = c;
    hang_up(raw);
    raw = next;
  }
  s->over = 1;
  pion_aio_close(s->io, s->c);
  hang_up(raw);
}
static void test_cores_close(int64_t io) {
  shared s = {.io = io, .l = pion_aio_listen(io, "127.0.0.1", 9, 0)};
  int raw;
  fjob j[9];
  s.c = pair(io, s.l, &raw);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 9; i++) {
    j[i] = (fjob){.f = i == 4 ? fib_closes : i % 3 == 0 ? fib_uses : i % 3 == 1 ? fib_batch : fib_cancels, .io = io, .a = (int64_t)(uintptr_t)&s, .limit = raw};
    fgo(&j[i]);
  }
  pion_aio_group_exit();
  pion_aio_close(io, s.l);
}
/* The system has no thread left: those that are there do it. */
/* A task goes to a thread that has no stack for it, and the one that has some sleeps. */
static void test_cores_no_stack(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 200);
  fjob j[4];
  no_stacks();
  IS(pion_aio_group_enter(io), 0);
  pion_aio_test_stacks_left(1);
  for (int round = 0; round < 10; round++) {
    j[0] = (fjob){.f = waits_here, .io = io, .waits = 1};
    fbegin(io, &j[0], fjob_run);
    if (j[0].id > 0) pion_aio_task_wait(j[0].id);
    else CHECK(round && j[0].id == -ENOMEM); /* the only one is at the other thread by now */
    for (int i = 0; i < 4; i++) { j[i] = (fjob){.f = waits_here, .io = io}; fbegin(io, &j[i], fjob_run); CHECK(j[i].id > 0 || ((round || i) && j[i].id == -ENOMEM)); }
    for (int i = 0; i < 4; i++) if (j[i].id > 0) pion_aio_task_wait(j[i].id);
  }
  pion_aio_group_exit();
  pion_aio_test_stacks_left(-1);
  IS(pion_aio_shutdown(io), 0);
}
static void test_cores_no_thread(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 200);
  fjob j[20];
  int most;
  pion_aio_test_threads_left(1);
  for (int round = 0, threads = 0; threads < 2; round++) { /* the one that there is may have no turn as long as they last */
    SAY_WHY(round == 100, "all begin here\n");
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 20; i++) { j[i] = (fjob){.f = waits_here, .io = io}; fgo(&j[i]); }
    pion_aio_group_exit();
    threads = on_threads(j, 20, &most);
    CHECK(threads <= 2);
  }
  IS(pion_aio_group_enter(io), 0);
  UNTIL(HERE(ASLEEP) == 1);
  IS(HERE(IDLE), 1); /* those that the system did not have do not count any more */
  pion_aio_group_exit();
  pion_aio_test_threads_left(-1);
  IS(pion_aio_shutdown(io), 0);
#ifndef _WIN32 /* it has no limit to try that with */
  io = pion_aio_open(PION_AIO_FIBERS, 200); /* there is a thread, but no descriptor for its ring */
  IS(pion_aio_group_enter(io), 0);
  int next = dup(0);
  struct rlimit was, few;
  CHECK(next > 0 && !close(next) && !getrlimit(RLIMIT_NOFILE, &was));
  few = was;
  few.rlim_cur = (rlim_t)next;
  CHECK(!setrlimit(RLIMIT_NOFILE, &few));
  for (int i = 0; i < 20; i++) { j[i] = (fjob){.f = waits_here, .io = io}; fgo(&j[i]); }
  IS(HERE(IDLE), 0);
  pion_aio_group_exit();
  CHECK(!setrlimit(RLIMIT_NOFILE, &was));
  IS(on_threads(j, 20, &most), 1);
  IS(pion_aio_shutdown(io), 0);
#endif
}
/* Tasks that go on at another thread after each wait for their connection, but not while they may not: with a lock, a batch, a
 * group of their own or `pion_aio_stay`. What is theirs as if they were threads goes along. */
static uint64_t own_waits(void) { static uint32_t in; uint64_t v = __wrap_pion_tl_get(&in, own_plain, 0); __wrap_pion_sleep_ms(NULL, 1); return v + 1; }
static void echoes(fjob *j) {
  static uint32_t keys[12];
  char p[500];
  uint64_t was[12], tid = this_tid();
  int64_t at = this_thread(), b = 0;
  CHECK(tid);
  for (int k = 0; k < 12; k++) was[k] = __wrap_pion_tl_get(&keys[k], k == 5 ? own_waits : k > 8 ? own_counted : own_plain, k > 8);
  lock over = {.mu = PTHREAD_MUTEX_INITIALIZER}; /* what kept it here is over, so it goes again */
  __wrap_pion_mutex_lock(&over);
  pion_aio_stay(1);
  CHECK((b = pion_aio_batch_open(j->io, 1, 64)) > 0);
  pion_aio_batch_close(b);
  pion_aio_stay(-1);
  __wrap_pion_mutex_unlock(&over);
  for (int round = 0;; round++) {
    int kind = j->nth ? (round + j->nth) % 8 : 0; /* 1 to 4: it may not go */
    lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
    at = this_thread();
    if (kind == 1) __wrap_pion_mutex_lock(&m);
    if (kind == 2) { pion_aio_stay(1); pion_aio_stay(1); pion_aio_stay(-1); }
    if (kind == 3) CHECK((b = pion_aio_batch_open(j->io, 1, 64)) > 0);
    if (kind == 4) IS(pion_aio_group_enter(j->io), 0);
    int32_t n = pion_aio_recv(j->io, j->a, p, (int32_t)sizeof p, -1);
    if (n > 0) { int32_t e = pion_aio_send(j->io, j->a, p, n, -1); if (e) n = e; }
    if (kind >= 1 && kind <= 4) IS(this_thread(), at);
    if (kind == 1) __wrap_pion_mutex_unlock(&m);
    if (kind == 2) pion_aio_stay(-1);
    if (kind == 3) pion_aio_batch_close(b);
    if (kind == 4) pion_aio_group_exit();
    if (this_thread() != at) atomic_fetch_add(&j->got, 1);
    at_home();
    IS(this_tid(), tid);
    for (int k = 0; k < 12; k++) IS(__wrap_pion_tl_get(&keys[k], own_plain, 0), was[k]);
    if (n <= 0) { j->limit = n; return; }
    if (round % 7 == 0 && (j->limit = pion_aio_sleep(j->io, 0))) return; /* a cancel is told once */
  }
}
static void *asks_movers(void *v) { /* so many rounds with all of them, each time one more byte */
  fjob *of = v;
  const int *raw = (const int *)(uintptr_t)of->a;
  char p[500], q[500];
  for (int round = 1; round <= of->limit; round++) {
    for (int i = 0; i < of->nth; i++) { memset(p, i + round, (size_t)round); CHECK(put(raw[i], p, (size_t)round) == round); }
    for (int i = 0; i < of->nth; i++) { memset(p, i + round, (size_t)round); raw_read(raw[i], q, (size_t)round); CHECK(!memcmp(p, q, (size_t)round)); }
  }
  atomic_store(&of->got, 1);
  return NULL;
}
#define MOVERS 48
static void test_cores_move(int64_t io, int few) {
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), before = pion_aio_test_moved(), gone = atomic_load(&g_own_gone);
  int raw[MOVERS];
  fjob j[MOVERS];
  pthread_t t;
  pion_aio_test_move_all(1);
  for (int mixed = 0; mixed < 2; mixed++) {
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < MOVERS; i++) { j[i] = (fjob){.f = echoes, .io = io, .a = pair(io, l, &raw[i]), .nth = mixed ? i + 1 : 0}; fgo(&j[i]); }
    fjob of = {.a = (int64_t)(uintptr_t)raw, .nth = MOVERS, .limit = few ? 10 : TIMES(40, 10)};
    CHECK(!pthread_create(&t, NULL, asks_movers, &of));
    while (!atomic_load(&of.got)) IS(pion_aio_sleep(io, 1), 0); /* some of them are here */
    CHECK(!pthread_join(t, NULL));
    for (int i = 0; i < MOVERS; i++) hang_up(raw[i]);
    pion_aio_group_exit();
    int64_t moved = 0;
    for (int i = 0; i < MOVERS; i++) { IS(j[i].limit, 0); moved += j[i].got; pion_aio_close(io, j[i].a); }
    CHECK(moved > 0 && moved <= pion_aio_test_moved() - before);
  }
  IS(atomic_load(&g_own_gone) - gone, 2 * 3 * MOVERS);
  /* Canceled, closed or shut down on their way. */
  for (int round = 0; round < (few ? 6 : TIMES(24, 12)); round++) {
    int64_t of_io = round % 3 == 2 ? pion_aio_open(PION_AIO_FIBERS, 200) : io, m = round % 3 == 2 ? pion_aio_listen(of_io, "127.0.0.1", 9, 0) : l;
    IS(pion_aio_group_enter(of_io), 0);
    for (int i = 0; i < 12; i++) { j[i] = (fjob){.f = echoes, .io = of_io, .a = pair(of_io, m, &raw[i])}; fgo(&j[i]); }
    fjob of = {.a = (int64_t)(uintptr_t)raw, .nth = 12, .limit = 1 + round / 2};
    CHECK(!pthread_create(&t, NULL, asks_movers, &of));
    while (!atomic_load(&of.got)) IS(pion_aio_sleep(of_io, 1), 0); /* some of them are here */
    CHECK(!pthread_join(t, NULL));
    for (int i = 0; i < 12; i++) CHECK(put(raw[i], "x", 1) == 1);
    if (round & 1) usleep(100);
    if (round % 3 == 0) IS(pion_aio_group_cancel(io), 0);
    if (round % 3 == 1) for (int i = 0; i < 12; i++) pion_aio_close(io, j[i].a);
    fjob end = {.io = of_io};
    if (round % 3 == 2) CHECK(!pthread_create(&t, NULL, ends_io, &end));
    pion_aio_group_exit();
    if (round % 3 == 2) CHECK(!pthread_join(t, NULL));
    for (int i = 0; i < 12; i++) {
      CHECK(round % 3 == 0 ? j[i].limit == PION_AIO_E_CANCELED : j[i].limit == PION_AIO_E_CLOSED || (round % 3 == 2 && j[i].limit == PION_AIO_E_CANCELED));
      hang_up(raw[i]);
      if (round % 3 == 0) pion_aio_close(io, j[i].a);
    }
  }
  pion_aio_close(io, l);
  pion_aio_test_move_all(0);
}
/* One that sends more than there is room for waits halfway, and goes on with the rest wherever it is by then. Only on Linux
 * may that be another thread. */
#define LOAD 262144
static uint8_t g_load[LOAD];
static void sends_on(fjob *j) {
  for (int round = 0; round < j->nth && !j->limit; round++) {
    int64_t at = this_thread();
    j->limit = pion_aio_send(j->io, j->a, g_load, LOAD, 20000);
    j->got += this_thread() != at;
  }
}
static void *reads_movers(void *v) { /* so many rounds of all of them, one after the other: the rest waits meanwhile */
  fjob *of = v;
  const int *raw = (const int *)(uintptr_t)of->a;
  uint8_t *p = malloc(LOAD);
  for (int round = 0; round < of->limit; round++) for (int i = 0; i < of->nth; i++) {
    raw_read(raw[i], p, LOAD);
    CHECK(!memcmp(p, g_load, LOAD));
  }
  free(p);
  atomic_store(&of->got, 1);
  return NULL;
}
static void test_cores_move_out(int64_t io) {
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), moved = 0;
  int raw[12], little = 16384;
  fjob j[12];
  pthread_t t;
  for (int i = 0; i < LOAD; i++) g_load[i] = (uint8_t)(i * 7 + (i >> 8));
  pion_aio_test_move_all(1);
  for (int end = 0; end < 3; end++) { /* once all is there, or canceled or closed halfway */
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 12; i++) {
      j[i] = (fjob){.f = sends_on, .io = io, .a = pair(io, l, &raw[i]), .nth = end ? 1000 : 4};
      CHECK(!setsockopt(pion_aio_test_fd(j[i].a), SOL_SOCKET, SO_SNDBUF, (void *)&little, sizeof little));
      fgo(&j[i]);
    }
    fjob of = {.a = (int64_t)(uintptr_t)raw, .nth = 12, .limit = end ? 1 : 4};
    CHECK(!pthread_create(&t, NULL, reads_movers, &of));
    while (!atomic_load(&of.got)) IS(pion_aio_sleep(io, 1), 0); /* some of them are here */
    CHECK(!pthread_join(t, NULL));
    if (end == 1) IS(pion_aio_group_cancel(io), 0);
    if (end == 2) for (int i = 0; i < 12; i++) pion_aio_close(io, j[i].a);
    pion_aio_group_exit();
    for (int i = 0; i < 12; i++) {
      IS(j[i].limit, !end ? 0 : end == 1 ? PION_AIO_E_CANCELED : PION_AIO_E_CLOSED);
      moved += j[i].got;
      hang_up(raw[i]);
      if (end < 2) pion_aio_close(io, j[i].a);
    }
  }
#ifdef __linux__
  CHECK(moved > 0);
#else
  IS(moved, 0);
#endif
  pion_aio_close(io, l);
  pion_aio_test_move_all(0);
}
#ifdef __linux__
/* A task waited for a connection at one thread and goes on at another. What comes is told at the first one too, whose epoll set
 * still has it: four times for nobody, then it is taken out and nothing more is told. Whoever waits there again is told again. */
static struct { _Atomic int say, over; _Atomic int64_t from, at; int raw; chan *away; } g_behind;
static void says_then(int32_t where) { /* the task waits by now, and its thread knows where */
  if (where != 12 || !atomic_exchange(&g_behind.say, 0)) return;
  atomic_store(&g_behind.from, this_thread());
  CHECK(put(g_behind.raw, "x", 1) == 1);
}
static void is_about(fjob *j) { /* so many of these that with `move_all` one is soon at another thread */
  while (!atomic_load(&g_behind.over)) {
    IS(pion_aio_sleep(j->io, 1), 0);
    int64_t at = atomic_load(&g_behind.at);
    if (at && at != this_thread() && atomic_exchange(&g_behind.at, 0)) IS(__wrap_pion_chan_send(g_behind.away, 0), 1); /* it comes along */
  }
}
static void leaves_behind(fjob *j) {
  char x;
  for (int round = 0; round < 6; round++) {
    atomic_store(&g_behind.say, 1);
    IS(pion_aio_recv(j->io, j->a, &x, 1, 20000), 1);
    int64_t at = atomic_load(&g_behind.from), v; /* it waited there */
    pion_aio_test_move_all(1);
    while (this_thread() == at) { atomic_store(&g_behind.at, at); IS(__wrap_pion_chan_recv(g_behind.away, &v), 1); }
    pion_aio_test_move_all(0);
    int64_t was = pion_aio_test_in_vain(j->a);
    for (int i = 0, more = 20; more && i < 5000; i++) {
      if (pion_aio_test_in_vain(j->a) - was == 4) more--;
      CHECK(put(g_behind.raw, "x", 1) == 1);
      is_there(pion_aio_test_fd(j->a)); /* so this one never waits for it */
      IS(pion_aio_recv(j->io, j->a, &x, 1, 20000), 1);
      IS(pion_aio_sleep(j->io, 1), 0);
    }
    IS(pion_aio_test_in_vain(j->a) - was, 4);
  }
  atomic_store(&g_behind.over, 1);
}
static void test_cores_left_behind(int64_t io) {
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int raw;
  fjob j[9] = {{.f = leaves_behind, .io = io, .a = pair(io, l, &raw)}};
  memset(&g_behind, 0, sizeof g_behind);
  g_behind.away = CHAN(1);
  g_behind.raw = raw;
  pion_aio_test_gap(says_then);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j[0]);
  for (int i = 1; i < 9; i++) { j[i] = (fjob){.f = is_about, .io = io}; fgo(&j[i]); }
  pion_aio_group_exit();
  pion_aio_test_gap(NULL);
  pion_rc_dec(g_behind.away);
  hang_up(raw);
  pion_aio_close(io, j[0].a);
  pion_aio_close(io, l);
}
#endif
#ifdef __x86_64__
/* Again until a hundred were given to another thread. One pass brings 40 to 400 of them, as the machine has it: one goes only where two
 * stand in line, and while all four threads run side by side that is rare. */
static void test_cores_goes_along(int64_t io) {
  int64_t before = pion_aio_test_moved(), moved = 0;
  pion_aio_test_move_all(1);
  for (int pass = 1; moved <= 100; pass++) {
    test_fiber_goes_along(io);
    moved = pion_aio_test_moved() - before;
    SAY_WHY(pass == 100, "only %lld were given to another thread\n", (long long)moved);
  }
  pion_aio_test_move_all(0);
}
#endif
/* Two that wait for each other all the time come to one thread, wherever they began: whoever wakes one takes it along. What
 * is theirs goes along here too, and one that has something of its thread's stays. */
int64_t pion_aio_test_pulled(void);
static void takes_turns(fjob *j) {
  static uint32_t key;
  uint64_t tid = this_tid(), was = __wrap_pion_tl_get(&key, own_plain, 0);
  int64_t v = 0, at;
  static _Atomic int64_t first;
  if (!j->a) { /* the two begin apart: one keeps its thread until the other runs elsewhere */
    if (j->nth) {
      atomic_store(&first, this_thread());
      int64_t end = now_us() + 20000000;
      while (atomic_load(&first) && now_us() < end) {}
      IS(atomic_load(&first), 0);
    } else {
      int64_t o;
      while (!(o = atomic_load(&first))) IS(pion_aio_sleep(j->io, 0), 0);
      CHECK(o != this_thread());
      atomic_store(&first, 0);
    }
  }
  if (!j->nth) IS(__wrap_pion_chan_send(j->out, 0), 1);
  for (int i = 0; i < j->limit; i++) {
    at = this_thread();
    lock own = {.mu = PTHREAD_MUTEX_INITIALIZER};
    int stays = j->a && i % 5 == j->nth, group = j->a && i % 7 == j->nth;
    if (stays) __wrap_pion_mutex_lock(&own);
    if (group) IS(pion_aio_group_enter(j->io), 0);
    IS(__wrap_pion_chan_recv(j->in, &v), 1);
    if (stays || group) IS(this_thread(), at);
    if (group) pion_aio_group_exit();
    if (stays) __wrap_pion_mutex_unlock(&own);
    if (this_thread() != at) j->got++;
    at_home();
    IS(this_tid(), tid);
    if (j->m && i % 3 == 0) {
      __wrap_pion_mutex_lock(j->m);
      j->m->v++;
      if (i % 9 == 0) IS(pion_aio_sleep(j->io, 0), 0);
      __wrap_pion_mutex_unlock(j->m);
    }
    if (j->a && i % 50 == 7) { int32_t e = pion_aio_sleep(j->io, 1); CHECK(!e); }
    if (i + 1 < j->limit || j->nth) IS(__wrap_pion_chan_send(j->out, v + 1), 1);
  }
  IS(__wrap_pion_tl_get(&key, own_plain, 0), was);
  j->a = v;
}
/* Two that wake each other and then go on for long: each has a thread of its own, wherever they began, and stays there. So do
 * those that send on one connection in between (`a`), once they are apart: how long one waits there for the others says nothing
 * of how long it computes. One that leads there may wake the other, too, and goes on for long behind that as well: it would be a
 * quick one if it stopped at once, and take the other along the next time. */
#ifdef PION_AIO_SLOW
#define LONG_ENOUGH 500 /* us: more than twice `QUICK_NS` */
#define LONG_BEHIND 1000 /* and more than four times: with less one that need not wait behind it is steady (`pace_of`) */
#else
#define LONG_ENOUGH 20
#define LONG_BEHIND 30
#endif
enum { APART_IN = 5000 }; /* rounds: so many only when they never part, or nobody else sends */
static _Atomic int64_t g_side[2];
static void takes_long(void) { for (int64_t end = now_us() + LONG_ENOUGH; now_us() < end;) {} }
static void goes_on_after(fjob *j) {
  int64_t v = 1, on = 1;
  for (int apart = 0; on && v; apart += atomic_load(&g_side[0]) != atomic_load(&g_side[1])) {
    atomic_store(&g_side[j->nth], this_thread());
    on = j->nth || (++j->got <= APART_IN && (apart < j->limit || (j->a && j->waits < j->limit))); /* the first one says when it is over */
    IS(__wrap_pion_chan_send(j->out, on), 1);
    takes_long();
    if (j->a && apart) {
      j->waits += pion_aio_test_send_line(j->a) != 0; /* somebody sends */
      IS(pion_aio_send(j->io, j->a, "a", 1, -1), 0);
      takes_long();
    }
    IS(__wrap_pion_chan_recv(j->in, &v), 1);
  }
}
static void stay_apart(int64_t io, int64_t conn) {
  int64_t pulled = pion_aio_test_pulled();
  fjob j[2];
  chan *c[2] = {CHAN(2), CHAN(2)}; /* neither ever waits for room */
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = goes_on_after, .io = io, .a = conn, .in = c[i], .out = c[i ^ 1], .nth = i, .limit = 40}; fgo(&j[i]); }
  pion_aio_group_exit();
  if (getenv("SHOW")) fprintf(stderr, "apart%s: %d rounds, %d taken along\n", conn ? ", sending" : "", (int)j[0].got, (int)(pion_aio_test_pulled() - pulled));
  IS(pion_aio_test_pulled(), pulled);
  CHECK(j[0].got <= APART_IN);
  for (int i = 0; i < 2; i++) pion_rc_dec(c[i]);
}
static void test_cores_apart(int64_t io) { stay_apart(io, 0); }
static struct { int64_t io, c; int fd; _Atomic int over; } g_sharers;
static void *reads_it_all(void *p) {
  static char x[1 << 16];
  while (get(g_sharers.fd, x, sizeof x) > 0) {}
  return p;
}
static void *keeps_it_busy(void *p) { /* no task: beside one a thread has something to do, and what is woken there goes elsewhere */
  static uint8_t x[1 << 16];
  while (!g_sharers.over) IS(pion_aio_send(g_sharers.io, g_sharers.c, x, sizeof x, -1), 0);
  return p;
}
static void test_cores_apart_sending(int64_t io) {
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  pthread_t t[2];
  g_sharers.io = io;
  g_sharers.over = 0;
  g_sharers.c = pair(io, l, &g_sharers.fd);
  CHECK(!pthread_create(&t[0], NULL, reads_it_all, NULL) && !pthread_create(&t[1], NULL, keeps_it_busy, NULL));
  stay_apart(io, g_sharers.c);
  g_sharers.over = 1;
  CHECK(!pthread_join(t[1], NULL));
  pion_aio_close(io, g_sharers.c);
  CHECK(!pthread_join(t[0], NULL));
  hang_up(g_sharers.fd);
  pion_aio_close(io, l);
}
void pion_aio_test_rob(int32_t yes);
#ifndef _WIN32
/* `test_fiber_quiet` with several cores: there the one that goes on next lies in the hand of its thread, not in the queue.
 * No other thread can be hired, so both are at one. */
static void says_quietly(fjob *j) {
  for (int64_t v; __wrap_pion_chan_recv(j->in, &v) == 1 && v;) IS(__wrap_pion_chan_send(j->out, v), 1);
}
static void asks_quietly(fjob *j) {
  int32_t shown, before = pion_aio_test_asks(&shown);
  for (int64_t i = 10000, v; i >= 0; i--) {
    IS(__wrap_pion_chan_send(j->out, i), 1);
    if (i) IS(__wrap_pion_chan_recv(j->in, &v), 1);
  }
  int32_t asks = pion_aio_test_asks(&shown) - before;
  CHECK(asks <= 10 || (!shown && !UNSHOWN));
}
static void test_cores_quiet(void) {
  chan *a = CHAN(1), *b = CHAN(1);
  pion_aio_test_threads_left(0);
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 10);
  fjob j[2] = {{.f = asks_quietly, .io = io, .in = a, .out = b}, {.f = says_quietly, .io = io, .in = b, .out = a}};
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) fgo(&j[i]);
  pion_aio_group_exit();
  pion_aio_test_threads_left(-1);
  IS(pion_aio_shutdown(io), 0);
  pion_rc_dec(a);
  pion_rc_dec(b);
}
#endif
/* A cancel and what is waited for come at the same moment, and with that a wake that would take the task along: nothing that
 * was sent is lost or comes twice, and the cancel is told once. */
static void takes_till_canceled(fjob *j) {
  int64_t v = -1, told = 0, r;
  for (j->got = 0;; j->got++) {
    if (!told && (r = soft(j->io, j->in, 0, &v)) != 1) {
      if (!r) return; /* it was closed before that */
      IS(r, PION_AIO_E_CANCELED);
      told = 1;
      j->waits = 1;
    }
    if (told && __wrap_pion_chan_recv(j->in, &v) <= 0) return;
    IS(v, j->got);
  }
}
static void sends_all(fjob *j) {
  for (int i = 0; i < j->limit; i++) IS(__wrap_pion_chan_send(j->in, i), 1);
  __wrap_pion_chan_close(j->in);
}
static void *cancels_takers(void *p) {
  fjob *j = p;
  for (int i = 0; i < 16; i += 2) {
    if (j[i].nth) usleep((unsigned)j[i].nth);
    pion_aio_task_cancel(j[i].id);
  }
  return NULL;
}
static void cancels_one(fjob *j) {
  for (int i = 0; i < j->limit; i++) IS(pion_aio_sleep(j->io, 0), 0);
  pion_aio_task_cancel(j->a);
}
static void test_cores_pull_canceled(int64_t io) {
  int64_t pulled = pion_aio_test_pulled();
  int told = 0;
  for (int round = 0; round < (g_cores > 2 ? 16 : TIMES(48, 32)); round++) { /* each of the ways, with two threads twice */
    static fjob j[16], k[8];
    chan *c[8];
    pthread_t t;
    int late = (round & 6) == 2, n = late ? 30 : 200;
    pion_aio_test_move_all(!(round & 8));
    pion_aio_test_rob(round >> 3 & 1); /* out of a hand, too */
    if (late) pion_aio_test_post_gap(50); /* the other one comes just before it is done */
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 16; i++) {
      if (!(i & 1)) c[i / 2] = CHAN(1);
      j[i] = (fjob){.f = i & 1 ? sends_all : takes_till_canceled, .io = io, .in = c[i / 2], .limit = n, .nth = round * 7 % 60};
      fgo(&j[i]);
    }
    if (round & 1) CHECK(!pthread_create(&t, NULL, cancels_takers, j));
    else for (int i = 0; i < 8; i++) { k[i] = (fjob){.f = cancels_one, .io = io, .a = j[2 * i].id, .limit = round}; fgo(&k[i]); }
    pion_aio_group_exit();
    if (round & 1) CHECK(!pthread_join(t, NULL));
    pion_aio_test_post_gap(0);
    for (int i = 0; i < 16; i += 2) { IS(j[i].got, n); told += j[i].waits; pion_rc_dec(c[i / 2]); }
  }
  pion_aio_test_move_all(0);
  pion_aio_test_rob(0);
  CHECK(told > 0 && pion_aio_test_pulled() > pulled);
}
static void test_cores_pull(int64_t io) {
  static fjob j[40];
  static chan *c[40];
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
  int64_t pulled = 0;
  for (int all = 1, again = 0; all >= 0;) {
    int n = all ? 40 : 2, rounds = all ? 90 : TIMES(20000, 2000);
    int64_t changed = 0;
    if (!again) pulled = pion_aio_test_pulled();
    m.v = 0;
    pion_aio_test_move_all(all);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < n; i++) c[i] = CHAN(1);
    for (int i = 0; i < n; i++) {
      j[i] = (fjob){.f = takes_turns, .io = io, .in = c[i], .out = c[i ^ 1], .nth = all ? i & 1 : !i, .limit = rounds, .a = all, .m = all ? &m : NULL};
      fgo(&j[i]);
    }
    pion_aio_group_exit();
    for (int i = 0; i < n; i++) { pion_rc_dec(c[i]); changed += j[i].got; IS(j[i].a, 2 * rounds - 2 + (j[i].nth ? 0 : 1)); }
    if (all) IS(m.v, n * (rounds / 3));
    if (pion_aio_test_pulled() == pulled) { /* on a machine with too much to do both may count as slow for long */
      SAY_WHY(++again == 10, "none of %d was taken along\n", n);
      continue;
    }
    if (all) CHECK(changed > 0);
    else CHECK(changed < rounds / 10); /* they stay together */
    all--;
    again = 0;
  }
}
/* As long as a task is on its stack nobody else may go on there, so whoever wakes it just then leaves it at its thread. This one is held in the very switch in which it leaves for the first time, until
 * the one that woke it has let others go on. If it was taken along, it begins anew there. Both keep their thread until then, so they are at two of them. */
static struct { _Atomic int64_t at; _Atomic int leaves, over; } g_slow_one;
static void is_slow_there(void) {
  int64_t at = this_thread();
  if (!atomic_compare_exchange_strong(&g_slow_one.at, &at, 0)) return;
  atomic_store(&g_slow_one.leaves, 1);
  UNTIL(atomic_load(&g_slow_one.over));
}
static void leaves_slowly(fjob *j) {
  int64_t v = 0;
  IS(j->waits++, 0);
  atomic_store(&j->got, this_thread());
  UNTIL(!atomic_load(&j->got));
  atomic_store(&g_slow_one.at, this_thread());
  IS(__wrap_pion_chan_recv(j->in, &v), 1);
  IS(v, 7);
}
static void wakes_the_slow_one(fjob *j) {
  fjob *o = (fjob *)(uintptr_t)j->a;
  UNTIL(atomic_load(&o->got));
  CHECK(atomic_exchange(&o->got, 0) != this_thread());
  UNTIL(atomic_load(&g_slow_one.leaves));
  IS(__wrap_pion_chan_send(j->in, 7), 1);
  IS(pion_aio_sleep(j->io, 1), 0);
  atomic_store(&g_slow_one.over, 1);
}
static void test_cores_pull_early(int64_t io) {
  chan *c = CHAN(1);
  fjob j[2] = {{.f = leaves_slowly, .io = io, .in = c}, {.f = wakes_the_slow_one, .io = io, .in = c, .a = (int64_t)(uintptr_t)&j[0]}};
  atomic_store(&g_slow_one.leaves, 0);
  atomic_store(&g_slow_one.over, 0);
  atomic_store(&g_in_switch, is_slow_there);
  pion_aio_test_move_all(1);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) fgo(&j[i]);
  pion_aio_group_exit();
  pion_aio_test_move_all(0);
  atomic_store(&g_in_switch, NULL);
  IS(j[0].waits, 1);
  pion_rc_dec(c);
}
/* A task is over, and what its closure held waits as it goes, for a `Channel` or a `Mutex`. A task on another thread ends that wait. But a release
 * belongs to its thread, so this one waits there with all that it has, and goes on there. */
typedef struct { chan *in; lock *m; _Atomic int64_t *at; _Atomic int *last; } leaving;
static void leaves_late(void *p) {
  leaving *o = p;
  int64_t at = this_thread(), v;
  atomic_store(o->at, at);
  if (o->in) IS(__wrap_pion_chan_recv(o->in, &v), 1);
  else { __wrap_pion_mutex_lock(o->m); __wrap_pion_mutex_unlock(o->m); }
  IS(this_thread(), at);
}
static void ends_as_last(void *p) {
  _Atomic int *last = ((leaving *)p)->last;
  UNTIL(atomic_load(last)); /* or the one that started it would let go of the closure, and wait for itself */
  pion_aio_task_end();
}
static void test_cores_let_go(int64_t io) {
  chan *c = CHAN(1);
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
  int elsewhere = 0;
  for (int round = 0; elsewhere < 20; round++) {
    SAY_WHY(round == 200, "only %d of them went on elsewhere\n", elsewhere);
    _Atomic int64_t at = 0;
    _Atomic int last = 0;
    leaving *o = pion_alloc(sizeof *o, 8, leaves_late);
    *o = (leaving){.in = round & 1 ? c : NULL, .m = &m, .at = &at, .last = &last};
    fjob before = {.f = ends_soon, .io = io};
    IS(pion_aio_group_enter(io), 0);
    fgo(&before);
    pion_aio_task_wait(before.id); /* behind one that waited the next one is given to a thread that has time */
    if (!(round & 1)) __wrap_pion_mutex_lock(&m);
    CHECK(pion_aio_task_start(io, (void *)(uintptr_t)ends_as_last, o, NULL, 0) > 0);
    pion_rc_dec(o);
    atomic_store(&last, 1);
    for (int64_t end = now_us() + 100000; !atomic_load(&at) && now_us() < end;) {}
    usleep(500); /* until it sleeps */
    elsewhere += atomic_load(&at) && atomic_load(&at) != this_thread();
    if (round & 1) IS(__wrap_pion_chan_send(c, 1), 1);
    else __wrap_pion_mutex_unlock(&m);
    pion_aio_group_exit();
  }
  pion_rc_dec(c);
}
/* `Mutex::set` waits for whoever has the lock, and may come back on another thread: it lets go of it there, and nothing keeps
 * its task where that is. */
static void holds(fjob *j) {
  for (int i = 0; i < j->limit; i++) {
    __wrap_pion_mutex_lock(j->m);
    IS(pion_aio_sleep(j->io, i & 1), 0);
    __wrap_pion_mutex_unlock(j->m);
    IS(pion_aio_sleep(j->io, 1), 0);
  }
}
static void sets(fjob *j) {
  for (int i = 0; i < j->limit; i++) {
    int64_t at = this_thread();
    __wrap_pion_mutex_set(j->m, j->nth);
    if (this_thread() != at) j->got++;
    at = this_thread();
    IS(pion_aio_sleep(j->io, 1), 0);
    if (j->got && this_thread() != at) j->a++;
  }
}
static void test_cores_set(int64_t io) {
  static fjob j[16];
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
  int64_t there = 0, on = 0;
  pion_aio_test_move_all(1);
  for (int round = 0; there < 50 || on < 5; round++) { /* with ThreadSanitizer few go on elsewhere on some processors */
    SAY_WHY(round == 200, "%lld found it set, and %lld went on elsewhere with it\n", (long long)there, (long long)on);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 16; i++) { j[i] = (fjob){.f = i % 4 ? sets : holds, .io = io, .m = &m, .limit = 20, .nth = i}; fgo(&j[i]); }
    pion_aio_group_exit();
    IS(pion_aio_test_owned(), 0);
    for (int i = 0; i < 16; i++) { there += j[i].got; on += j[i].a; }
  }
  pion_aio_test_move_all(0);
  IS(pion_aio_group_enter(io), 0);
  j[0] = (fjob){.f = wants, .io = io, .m = &m};
  fgo(&j[0]);
  pion_aio_group_exit();
}
/* Many that sleep until the same moment again and again and compute in between, at first all of them at one thread. It lets only
 * some of them go on at once, but enough that it has some to give away: so they come to all threads, and to none more than make
 * it even. Where a thread does not get its turn others rightly get more, so on a busy machine not each time. */
#define NAPPERS 128
static struct { chan *hold[2]; _Atomic int held, over; } g_naps;
static void holds_place(fjob *j) {
  int64_t v;
  chan *c = g_naps.hold[this_thread() != j->a];
  atomic_fetch_add(&g_naps.held, 1);
  IS(__wrap_pion_chan_recv(c, &v), 0);
}
static void naps_again(fjob *j) {
  while (!atomic_load(&g_naps.over)) {
    IS(pion_aio_sleep(j->io, 1), 0);
    j->got = this_thread();
    for (int64_t end = now_us() + 60; now_us() < end;) {}
  }
}
static void test_cores_crowd(int64_t io) {
  static fjob k[NAPPERS * 5], j[NAPPERS];
  int64_t first = this_thread(), at[NAPPERS];
  int even = 0, elsewhere = NAPPERS, places = NAPPERS * 5 / 4 * g_cores;
  CHECK(places <= (int)(sizeof k / sizeof *k));
  for (int round = 0; !even || elsewhere > NAPPERS * 5 / 8; round++) {
    SAY_WHY(round == 10, "%d at one of %d threads: even after %d us, at most %d at another one\n", NAPPERS, g_cores, even, elsewhere);
    atomic_store(&g_naps.held, 0);
    atomic_store(&g_naps.over, 0);
    for (int i = 0; i < 2; i++) g_naps.hold[i] = CHAN(1);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < places; i++) { k[i] = (fjob){.f = holds_place, .io = io, .a = first}; fgo(&k[i]); }
    while (atomic_load(&g_naps.held) < places) IS(pion_aio_sleep(io, 1), 0);
    __wrap_pion_chan_close(g_naps.hold[0]); /* now each other thread has more tasks than will be here, so all of these begin here */
    IS(pion_aio_sleep(io, 1), 0);
    for (int i = 0; i < NAPPERS; i++) { j[i] = (fjob){.f = naps_again, .io = io}; fgo(&j[i]); }
    for (int i = 0; i < NAPPERS; i++) while (!j[i].got) IS(pion_aio_sleep(io, 1), 0);
    __wrap_pion_chan_close(g_naps.hold[1]);
    even = elsewhere = 0;
    for (int64_t from = now_us(), now = from, was = 0; now - from < 2000000 && (!was || now - was < 50000);) {
      int threads = 0, most = 0;
      IS(pion_aio_sleep(io, 2), 0);
      now = now_us();
      for (int i = 0; i < NAPPERS; i++) at[i] = j[i].got;
      for (int i = 0; i < NAPPERS; i++) {
        int n = 0, before = 0;
        for (int m = 0; m < NAPPERS; m++) if (at[m] == at[i]) { n++; before += m < i; }
        threads += !before;
        if (n > most) most = n;
        if (n > elsewhere && at[i] != first) elsewhere = n;
      }
      if (was || threads != g_cores || most > NAPPERS / g_cores * 3 / 2) continue;
      was = now;
      even = (int)(now - from);
    }
    atomic_store(&g_naps.over, 1);
    pion_aio_group_exit();
    for (int i = 0; i < 2; i++) pion_rc_dec(g_naps.hold[i]);
    if (getenv("SHOW")) fprintf(stderr, "%d at one of %d threads: even after %d us, at most %d at another one\n", NAPPERS, g_cores, even, elsewhere);
  }
}
/* Who gives some away is told by how long a round takes, and that by two counts of a thread (`lap_turn`): of the turns that
 * somebody had from the queue, and of the tasks here that had them. Two that only talk to each other go in front and have none of
 * these. A task that is over is not here any more, however many of them there were beside those that only wait, nor is one that
 * another thread took along. And one that has the thread for itself has its turns, too. Where all that had one are over by then,
 * or nobody had one, a round still takes some time. The only other thread computes meanwhile, so all begin here. */
int64_t pion_aio_test_lap(int32_t begin, int32_t *tasks);
int64_t pion_aio_test_lap_look(int64_t each);
int64_t pion_aio_test_lap_least(int32_t in_line);
#define ROUNDERS 20
static struct { _Atomic int busy, over, done, gone, alone; int64_t took[2]; } g_round;
static void round_computes(fjob *j) {
  j->got = 1;
  UNTIL(!atomic_load(&g_round.busy));
}
static void round_turns(fjob *j) { for (; !atomic_load(&g_round.over); j->got++) IS(pion_aio_check(j->io), 0); }
/* Two that talk to each other. Once they are alone, and whoever left them has stopped, one of them looks three times: as if each
 * turn until then had taken 1000 ns, as if each of their own since then had taken 10, and, after a new beginning, 500. */
#define WHILE_ALONE TIMES(3300, 660) /* so many messages: every 33rd time one of the two comes from the queue */
static void round_talks(fjob *j) {
  int64_t v, from = 0;
  if (j->nth) IS(__wrap_pion_chan_send(j->out, 1), 1);
  for (; __wrap_pion_chan_recv(j->in, &v) > 0; j->got++) {
    if (!j->nth && atomic_load(&g_round.alone)) {
      if (!from) from = j->got;
      if (j->got == from + WHILE_ALONE) pion_aio_test_lap_look(1000);
      if (j->got == from + 2 * WHILE_ALONE) {
        g_round.took[0] = pion_aio_test_lap_look(10);
        pion_aio_test_lap(1, NULL);
      }
      if (j->got == from + 3 * WHILE_ALONE) {
        g_round.took[1] = pion_aio_test_lap_look(500);
        break;
      }
    }
    IS(__wrap_pion_chan_send(j->out, 1), 1);
  }
  __wrap_pion_chan_close(j->out);
}
static void round_short(fjob *j) {
  for (int i = 0; i < 2; i++) IS(pion_aio_check(j->io), 0);
  atomic_fetch_add(&g_round.done, 1);
}
static void round_calls(chan *to) { /* whoever waits there goes in front */
  pion_aio_test_quick(1);
  IS(__wrap_pion_chan_send(to, 1), 1);
}
static void round_once(fjob *j) { if (atomic_fetch_add(&g_round.done, 1) == ROUNDERS - 1) round_calls(j->out); }
static void round_answers(fjob *j) {
  int64_t v;
  for (j->got = 1; __wrap_pion_chan_recv(j->in, &v) > 0;) round_calls(j->out);
}
/* It only ever goes in front: called by the last of those that are over at once, and then by the one that answers. */
static void round_sees(fjob *j) {
  int64_t v;
  int32_t tasks;
  j->got = 1;
  for (int i = 0; i < 2; i++) {
    CHECK(__wrap_pion_chan_recv(j->in, &v) > 0);
    IS(pion_aio_test_lap(0, &tasks), i ? 0 : ROUNDERS);
    IS(tasks, 0);
    IS(pion_aio_test_lap_look(1000), 1000);
    pion_aio_test_lap(1, NULL);
    if (!i) round_calls(j->out);
  }
  __wrap_pion_chan_close(j->out);
}
static void round_waits(fjob *j) {
  int64_t v;
  j->got = 1;
  IS(__wrap_pion_chan_recv(j->in, &v), 0);
  if (this_thread() != j->a) atomic_fetch_add(&g_round.gone, 1);
  IS(__wrap_pion_chan_recv(j->out, &v), 0);
}
static void test_cores_round(void) {
  static fjob j[ROUNDERS * 5], k[ROUNDERS * 4];
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 1000, 2), me = this_thread(), had;
  fjob two[2], other = {.f = round_computes, .io = io};
  int32_t tasks;
  chan *c[7];
  CHECK(io > 0);
  for (int i = 0; i < 7; i++) c[i] = CHAN(1);
  atomic_store(&g_round.busy, 1);
  atomic_store(&g_round.over, 0);
  atomic_store(&g_round.done, 0);
  atomic_store(&g_round.gone, 0);
  atomic_store(&g_round.alone, 0);
  IS(pion_aio_group_enter(io), 0);
  pion_aio_test_tick(100); /* or one that the system holds up on its way took long, and is put into the queue for that */
  pion_aio_test_lap(1, NULL);
  fgo(&other);
  UNTIL(other.got);
  pion_aio_test_get_on(1); /* what begins from here on does so at this thread */

  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) { two[i] = (fjob){.f = round_talks, .io = io, .in = c[i], .out = c[i ^ 1], .nth = i}; fgo(&two[i]); }
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < ROUNDERS; i++) { j[i] = (fjob){.f = round_turns, .io = io}; fgo(&j[i]); }
  while (two[0].got < 10 || !j[ROUNDERS - 1].got) IS(pion_aio_check(io), 0);
  pion_aio_test_lap(1, NULL);
  had = two[0].got;
  for (int i = 0; i < 10; i++) IS(pion_aio_check(io), 0);
  IS(pion_aio_test_lap(0, &tasks), (ROUNDERS + 1) * 10);
  IS(tasks, ROUNDERS + 1);
  CHECK(two[0].got > had); /* they did go in front meanwhile */
  /* So long it measures at least: shorter where some stand in line, as all of these only let the others go first (`test_cores_soon`). */
  IS(pion_aio_test_lap_least(3), 20000000);
  IS(pion_aio_test_lap_least(4), 1000000);
  /* That is how long it takes to tell, by this thread's own clock: with its next look 1 ms after it began to measure, not after 20. */
  IS(HERE(USED), -1);
  pion_aio_test_tick(2000);
  int64_t began = pion_aio_test_now(0);
  while (HERE(USED) < 0) IS(pion_aio_check(io), 0);
  CHECK(pion_aio_test_now(0) - began >= 1000000);
  CHECK(pion_aio_test_now(0) - began < 5000000);
  pion_aio_test_tick(100);
  pion_aio_test_lap(1, NULL);
  atomic_store(&g_round.over, 1);
  pion_aio_group_exit();
  atomic_store(&g_round.alone, 1);
  pion_aio_group_exit();
  IS(g_round.took[0], 3 * 1000); /* this one counts, too */
  IS(g_round.took[1], 2 * 500);

  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < ROUNDERS * 5; i++) { j[i] = (fjob){.f = round_waits, .io = io, .in = c[2], .out = c[2], .a = me}; fgo(&j[i]); }
  while (!j[ROUNDERS * 5 - 1].got) IS(pion_aio_check(io), 0);
  pion_aio_test_lap(1, NULL);
  int turns = 0;
  for (int i = 0; i < ROUNDERS * 4; i++) {
    k[i] = (fjob){.f = round_short, .io = io};
    fgo(&k[i]);
    for (; atomic_load(&g_round.done) < (i < ROUNDERS * 4 - 1 ? i - 7 : i + 1); turns++) IS(pion_aio_check(io), 0);
  }
  IS(pion_aio_test_lap(0, &tasks), turns + ROUNDERS * 4 * 3);
  IS(tasks, 1);
  __wrap_pion_chan_close(c[2]);
  pion_aio_group_exit();

  atomic_store(&g_round.done, 0);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) { two[i] = (fjob){.f = i ? round_answers : round_sees, .io = io, .in = c[5 + i], .out = c[6 - i]}; fgo(&two[i]); }
  while (!two[0].got || !two[1].got) IS(pion_aio_check(io), 0);
  pion_aio_test_lap(1, NULL);
  for (int i = 0; i < ROUNDERS; i++) { k[i] = (fjob){.f = round_once, .io = io, .out = c[5]}; fgo(&k[i]); }
  pion_aio_group_exit();

  IS(pion_aio_group_enter(io), 0);
  pion_aio_test_lap(1, NULL);
  for (int i = 0; i < ROUNDERS; i++) { j[i] = (fjob){.f = round_waits, .io = io, .in = c[3], .out = c[4], .a = me}; fgo(&j[i]); }
  while (!j[ROUNDERS - 1].got) IS(pion_aio_check(io), 0);
  pion_aio_test_lap(0, &tasks);
  IS(tasks, ROUNDERS + 1);
  atomic_store(&g_round.busy, 0);
  __wrap_pion_chan_close(c[3]);
  UNTIL(atomic_load(&g_round.gone)); /* this one does not stop, so the other one takes some */
  int gone = atomic_load(&g_round.gone);
  pion_aio_test_lap(0, &tasks);
  CHECK(tasks <= ROUNDERS + 1 - gone);
  __wrap_pion_chan_close(c[4]);
  pion_aio_group_exit();

  pion_aio_test_tick(0);
  pion_aio_test_lap(1, NULL);
  for (int i = 0; i < 3; i++) IS(pion_aio_sleep(io, 1), 0);
  CHECK(pion_aio_test_lap(0, &tasks) >= 3);
  IS(tasks, 1);
  pion_aio_test_lap(-1, NULL);
  pion_aio_test_get_on(0);
  pion_aio_group_exit();
  for (int i = 0; i < 7; i++) pion_rc_dec(c[i]);
  IS(pion_aio_shutdown(io), 0);
}
/* With several cores a thread has crews as it has with one, where many of its tasks are far apart and the kernel tells of something (each
 * 40th reads). It keeps them while one of its tasks is where several cores work, and everybody in line goes on having turns. And it always has something to do then,
 * which `soon_seen` has to see, or it would never know that turns take long (`paused`). */
int32_t pion_aio_test_paused(void);
static struct { int64_t many; int n, before, amid, after; _Atomic int over; } g_visit;
static void turns_once(fjob *j) {
  if (j->nth) eats_one(j->io, j->nth - 1);
  else IS(pion_aio_check(j->io), 0);
}
static void turns_often(fjob *j) { for (int i = 0; i < TIMES(200, 60); i++) turns_once(j); }
static void turns_till_then(fjob *j) { for (; !atomic_load(&g_visit.over); j->got++) turns_once(j); }
static void sees_crew(fjob *j) { /* or it goes on for so long that there never is one */
  for (int i = 0; i < TIMES(20000, 6000) && !(j->got = pion_aio_test_stay() > 0); i++) turns_once(j);
  atomic_store(&g_visit.over, 1);
}
static int all_turn(fjob *all, const fjob *me) { /* each of the others has one more. How many a crew had meanwhile, 0: there was none */
  int64_t had[300];
  pion_aio_test_stay();
  for (int i = 0; i < g_visit.n; i++) had[i] = all[i].got;
  for (int i = 0; i < g_visit.n; i++) while (&all[i] != me && all[i].got == had[i]) IS(pion_aio_check(me->io), 0);
  return (int)pion_aio_test_stay();
}
static void visits_cores(fjob *j) {
  fjob k[4], *all = (fjob *)(uintptr_t)j->a;
  for (int i = 0; i < 4; i++) g_visit.before = all_turn(all, j);
  IS(pion_aio_test_counted() > 0, g_visit.n == 300);
  pion_aio_test_paused();
  all_turn(all, j);
  IS(pion_aio_test_paused(), 0);
  IS(pion_aio_group_enter(g_visit.many), 0);
  for (int i = 0; i < 4; i++) { k[i] = (fjob){.f = turns_often, .io = g_visit.many}; fgo(&k[i]); }
  for (int i = 0; i < 4; i++) g_visit.amid = all_turn(all, j);
  pion_aio_group_exit();
  g_visit.after = all_turn(all, j);
  atomic_store(&g_visit.over, 1);
}
static void test_cores_crews(int64_t io) {
  static fjob j[600];
  feed_on(io, 15);
  pion_aio_test_turns(0, 100, 0);
  pion_aio_test_stay();
  IS(pion_aio_group_enter(io), 0);
  atomic_store(&g_visit.over, 0);
  for (int i = 0; i < 600; i++) { j[i] = (fjob){.f = i == 300 ? sees_crew : turns_till_then, .io = io, .nth = i % 40 ? 0 : i / 40 + 1}; fgo(&j[i]); }
  pion_aio_group_exit();
  IS(j[300].got, 1);
  feed_off(io);
  int64_t one = (pion_aio_open)(PION_AIO_FIBERS, 1000, 1);
  CHECK(one > 0);
  g_visit.many = io;
  feed_on(one, 8);
  for (int n = 300; n; n = n == 300 ? 10 : 0) { /* a crowd, or a few that never had a crew */
    g_visit.n = n;
    pion_aio_test_stay();
    atomic_store(&g_visit.over, 0);
    IS(pion_aio_group_enter(one), 0);
    for (int i = 0; i < n; i++) { j[i] = (fjob){.f = i == n / 2 ? visits_cores : turns_till_then, .io = one, .a = (int64_t)(uintptr_t)j, .nth = i % 40 ? 0 : i / 40 + 1}; fgo(&j[i]); }
    pion_aio_group_exit();
    IS(g_visit.before > 0, n == 300);
    CHECK(g_visit.amid > 0 || n < 300); /* with a few it says nothing: a thread of the other Io may still have what the 600 left it with */
    IS(g_visit.after > 0, n == 300);
  }
  pion_aio_test_turns(0, 0, 0);
  feed_off(one);
  IS(pion_aio_shutdown(one), 0);
}
#ifdef __linux__
/* How many cores there are to use: the least of what each container around allows, rounded up. */
int32_t pion_aio_test_cores(const char *root, const char *path);
static void limit_in(const char *dir, const char *name, const char *text) {
  char path[300];
  snprintf(path, sizeof path, "%s/%s", dir, name);
  FILE *f = fopen(path, "w");
  CHECK(f && fputs(text, f) >= 0 && !fclose(f));
}
static void test_cores_usable(void) {
  char root[] = "/tmp/aio-cores-XXXXXX", a[64], b[64];
  CHECK(mkdtemp(root));
  snprintf(a, sizeof a, "%s/a", root);
  snprintf(b, sizeof b, "%s/a/b", root);
  CHECK(!mkdir(a, 0700) && !mkdir(b, 0700));
  IS(pion_aio_test_cores(root, "/a/b"), INT32_MAX);
  limit_in(b, "cpu.max", "max 100000\n");
  IS(pion_aio_test_cores(root, "/a/b"), INT32_MAX);
  limit_in(b, "cpu.max", "250000 100000\n");
  IS(pion_aio_test_cores(root, "/a/b"), 3);
  limit_in(a, "cpu.max", "50000 100000\n");
  IS(pion_aio_test_cores(root, "/a/b"), 1);
  IS(pion_aio_test_cores(root, "/a/gone"), 1); /* seen from inside a container the path may lead nowhere */
  IS(pion_aio_test_cores(root, "/"), INT32_MAX);
  limit_in(root, "cpu.cfs_quota_us", "400000\n"); /* the old way */
  limit_in(root, "cpu.cfs_period_us", "200000\n");
  IS(pion_aio_test_cores(root, "/"), 2);
  limit_in(root, "cpu.cfs_quota_us", "-1\n");
  IS(pion_aio_test_cores(root, "/"), INT32_MAX);
  char rm[64];
  snprintf(rm, sizeof rm, "rm -r '%s'", root);
  IS(system(rm), 0);
  long n = pion_aio_test_cores(NULL, NULL);
  CHECK(n >= 1 && n <= sysconf(_SC_NPROCESSORS_CONF));
}
#elif defined(_WIN32)
int32_t pion_aio_test_cores_of(uint64_t mine, uint64_t all, int32_t spans, int32_t every);
static void test_cores_usable(void) {
  IS(pion_aio_test_cores_of(0xf, 0xf, 1, 4), 4);
  IS(pion_aio_test_cores_of(0x5, 0xf, 1, 4), 2);     /* the program's own limit */
  IS(pion_aio_test_cores_of(~0ULL, ~0ULL, 1, 192), 192); /* three groups, and it has them all */
  IS(pion_aio_test_cores_of(~0ULL, ~0ULL, 0, 192), 64);  /* before Windows 11 it has one of them */
  IS(pion_aio_test_cores_of(0xff, ~0ULL, 1, 192), 8);
  IS(pion_aio_test_cores_of(0, 0, 1, 192), 192);         /* its threads have limits of their own, each in another group */
  DWORD_PTR mine, all;
  CHECK(GetProcessAffinityMask(GetCurrentProcess(), &mine, &all) && mine);
  int32_t n = pion_aio_test_cores_of(0, 0, 0, 0);
  CHECK(n >= 1 && n <= (int32_t)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
  CHECK(SetProcessAffinityMask(GetCurrentProcess(), mine & (~mine + 1))); /* one of them */
  int32_t one = pion_aio_test_cores_of(0, 0, 0, 0);
  CHECK(SetProcessAffinityMask(GetCurrentProcess(), mine));
  IS(one, all == (all & (~all + 1)) ? n : 1);
}
#endif
#include "pion_aio_woken_test.h"
#include "pion_aio_lock_test.h"
#include "pion_aio_fresh_test.h"
#ifdef __linux__
static int has_any(const char *kind) { /* whether this program has a descriptor of that kind */
  DIR *d = opendir("/proc/self/fd");
  int any = 0;
  CHECK(d);
  for (struct dirent *e; (e = readdir(d));) {
    char to[64] = {0};
    any |= readlinkat(dirfd(d), e->d_name, to, sizeof to - 1) > 0 && strstr(to, kind);
  }
  closedir(d);
  return any;
}
#endif
#include "pion_aio_led_test.h"
int32_t pion_aio_test_checking(void);
enum { CHECK_AWAY_TURN = 32 }; /* iterations per loop */
typedef struct {
  int64_t io;
  chan *wake, *c2_go;
  _Atomic int64_t spin_tid, waiter_tid, fresh_tid;
  _Atomic int waiter_in, c2_in, c2_turns, c1_turns, fresh_ran, waiter_ran, c2_parking;
} check_away_st;
static void check_away_waiter(fjob *j) {
  check_away_st *st = (check_away_st *)(uintptr_t)j->a;
  int64_t val = 0;
  pion_aio_stay(1);
  atomic_store(&st->waiter_tid, this_thread());
  atomic_store(&st->waiter_in, 1);
  IS(__wrap_pion_chan_recv(st->wake, &val), 1);
  IS(val, 1);
  IS(this_thread(), atomic_load(&st->spin_tid));
  atomic_store(&st->waiter_ran, 1);
  pion_aio_stay(-1);
}
static void check_away_c2(fjob *j) {
  check_away_st *st = (check_away_st *)(uintptr_t)j->a;
  int64_t val = 0;
  pion_aio_stay(1);
  atomic_store(&st->c2_in, 1);
  IS(__wrap_pion_chan_recv(st->c2_go, &val), 1);
  IS(this_thread(), atomic_load(&st->spin_tid));
  while (!atomic_load(&st->waiter_ran) || atomic_load(&st->c1_turns) <= CHECK_AWAY_TURN ||
         atomic_load(&st->c2_turns) <= CHECK_AWAY_TURN) {
    atomic_fetch_add(&st->c2_turns, 1);
    IS(pion_aio_check(st->io), 0);
  }
  atomic_store(&st->c2_parking, 1);
  IS(__wrap_pion_chan_recv(st->c2_go, &val), 1);
  pion_aio_stay(-1);
}
static void check_away_fresh(fjob *j) {
  check_away_st *st = (check_away_st *)(uintptr_t)j->a;
  atomic_store(&st->fresh_tid, this_thread());
  CHECK(atomic_load(&st->fresh_tid) != atomic_load(&st->spin_tid));
  IS(__wrap_pion_chan_send(st->wake, 1), 1);
  atomic_store(&st->fresh_ran, 1);
}
static void check_away_c1(fjob *j) {
  check_away_st *st = (check_away_st *)(uintptr_t)j->a;
  IS(atomic_load(&st->waiter_in), 1);
  IS(atomic_load(&st->c2_in), 1);
  atomic_store(&st->spin_tid, this_thread());
  IS(atomic_load(&st->waiter_tid), atomic_load(&st->spin_tid));
  IS(pion_aio_check(st->io), 0);
  IS(pion_aio_test_checking(), 1);
  IS(__wrap_pion_chan_send(st->c2_go, 1), 1);
  while (atomic_load(&st->c2_turns) <= CHECK_AWAY_TURN || atomic_load(&st->c1_turns) <= CHECK_AWAY_TURN) {
    atomic_fetch_add(&st->c1_turns, 1);
    IS(pion_aio_check(st->io), 0);
  }
  IS(pion_aio_test_checking(), 2);
  pion_aio_test_get_on(2); /* keep `v->slow == 0` so only `!v->checking` steals under `LASTS_LITTLE` */
  fjob fresh = {.f = check_away_fresh, .io = st->io, .a = (int64_t)(uintptr_t)st};
  IS(pion_aio_group_enter(st->io), 0);
  fgo(&fresh);
  /* Wait without calling `pion_aio_check` so `fresh_begin`/`seat_for` cannot push `fresh`:
   * only an idle core's `seat_look` seeing `v->checking > 0` under `LASTS_LITTLE` can take it. */
  for (int64_t end = now_us() + 2000000; !atomic_load(&st->fresh_ran);) { CHECK(now_us() < end); usleep(50); }
  while (!atomic_load(&st->waiter_ran)) IS(pion_aio_check(st->io), 0);
  /* Wait for `c2` to park on `c2_go` (same OS thread via `pion_aio_stay(1)`), proving `fiber_park` unchecks. */
  while (!atomic_load(&st->c2_parking)) IS(pion_aio_check(st->io), 0);
  IS(pion_aio_test_checking(), 1);
  IS(__wrap_pion_chan_send(st->c2_go, 1), 1);
  pion_aio_group_exit();
  /* Re-mark before returning so `task_over` must clear `checked` even if `group_exit` parked above. */
  IS(pion_aio_check(st->io), 0);
}
/* Covers `pion_aio_check` on several cores: ready waiter runs on the same core, idle core steals from
 * `v->fresh` under `LASTS_LITTLE` (`!v->checking`), two compute loops yield in turn, and counters clear to 0. */
static void test_cores_check_away(int64_t io) {
  check_away_st st = {.io = io, .wake = CHAN(1), .c2_go = CHAN(1)};
  fjob waiter = {.f = check_away_waiter, .io = io, .a = (int64_t)(uintptr_t)&st};
  fjob c2 = {.f = check_away_c2, .io = io, .a = (int64_t)(uintptr_t)&st};
  fjob c1 = {.f = check_away_c1, .io = io, .a = (int64_t)(uintptr_t)&st};
  all_there(io, g_cores);
  IS(pion_aio_group_enter(io), 0);
  UNTIL(HERE(ASLEEP) == g_cores - 1);
  pion_aio_test_lasts(LASTS_LITTLE);
  pion_aio_test_get_on(1);
  IS(pion_aio_group_enter(io), 0);
  fgo(&waiter);
  fgo(&c2);
  fgo(&c1);
  pion_aio_group_exit();
  /* Still inside the outer group so `v0` is the exact seat `c1`/`c2` ran on (catches leaked `v->checking`). */
  IS(pion_aio_test_checking(), 0);
  pion_aio_group_exit();
  as_usual();
  pion_rc_dec(st.wake);
  pion_rc_dec(st.c2_go);
}
/* Regression for `fresh_begin` deferral when the idle hired core holds more parked tasks than the
 * computing core (`least > v->on->busy`) while `v->moves` keeps refreshing within `STUCK_FOR`. */
typedef struct {
  int64_t io;
  chan *stop_ch, *go_ch;
  _Atomic int64_t home_tid;
  _Atomic int parked, c_in, c_spin, probe_ran, probe_while_busy, stop;
} check_busier_st;
static void busier_wait(fjob *j) {
  check_busier_st *st = (check_busier_st *)(uintptr_t)j->a;
  int64_t v = 0;
  CHECK(this_thread() != atomic_load(&st->home_tid));
  pion_aio_stay(1);
  atomic_fetch_add(&st->parked, 1);
  __wrap_pion_chan_recv(st->stop_ch, &v);
  pion_aio_stay(-1);
}
static void busier_spin(fjob *j) {
  check_busier_st *st = (check_busier_st *)(uintptr_t)j->a;
  int64_t v = 0;
  pion_aio_stay(1);
  atomic_fetch_add(&st->c_in, 1);
  IS(__wrap_pion_chan_recv(st->go_ch, &v), 1);
  IS(this_thread(), atomic_load(&st->home_tid));
  IS(pion_aio_check(st->io), 0);
  atomic_fetch_add(&st->c_spin, 1);
  while (!atomic_load(&st->stop) && !atomic_load(&st->probe_ran)) IS(pion_aio_check(st->io), 0);
  pion_aio_stay(-1);
}
static void busier_probe(fjob *j) {
  check_busier_st *st = (check_busier_st *)(uintptr_t)j->a;
  if (!atomic_load(&st->stop)) atomic_store(&st->probe_while_busy, 1);
  atomic_store(&st->probe_ran, 1);
}
static void busier_bump(fjob *j) { (void)j; }
static void busier_driver(fjob *j) {
  check_busier_st *st = (check_busier_st *)(uintptr_t)j->a;
  enum { MAX_BUMP = 200 };
  fjob w[8], c[2], p0, bumps[MAX_BUMP];
  int nb = 0;
  pion_aio_stay(1);
  atomic_store(&st->home_tid, this_thread());
  IS(pion_aio_group_enter(st->io), 0);
  for (int i = 0; i < 8; i++) {
    w[i] = (fjob){.f = busier_wait, .io = st->io, .a = (int64_t)(uintptr_t)st};
    fgo(&w[i]);
  }
  for (int64_t wait_end = now_us() + 10000000; atomic_load(&st->parked) < 8;) {
    CHECK(now_us() < wait_end);
    usleep(100);
  }
  pion_aio_test_get_on(1);
  for (int i = 0; i < 2; i++) { c[i] = (fjob){.f = busier_spin, .io = st->io, .a = (int64_t)(uintptr_t)st}; fgo(&c[i]); }
  while (atomic_load(&st->c_in) < 2) IS(pion_aio_sleep(st->io, 1), 0);
  pion_aio_test_get_on(0);
  for (int i = 0; i < 2; i++) IS(__wrap_pion_chan_send(st->go_ch, 1), 1);
  while (atomic_load(&st->c_spin) < 2) IS(pion_aio_sleep(st->io, 1), 0);
  p0 = (fjob){.f = busier_probe, .io = st->io, .a = (int64_t)(uintptr_t)st};
  fgo(&p0);
  int64_t deadline = now_us() + 1000000;
  while (!atomic_load(&st->probe_ran) && now_us() < deadline && nb < MAX_BUMP) {
    IS(pion_aio_sleep(st->io, 1), 0);
    if (!atomic_load(&st->probe_ran)) {
      bumps[nb] = (fjob){.f = busier_bump, .io = st->io, .a = (int64_t)(uintptr_t)st};
      fgo(&bumps[nb++]);
    }
  }
  atomic_store(&st->stop, 1);
  __wrap_pion_chan_close(st->stop_ch);
  pion_aio_group_exit();
  pion_aio_stay(-1);
}
static void test_cores_check_busier_idle(void) {
  int32_t was = g_cores;
  g_cores = 2;
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 1000);
  g_cores = was;
  CHECK(io > 0);
  all_there(io, 2);
  check_busier_st st = {.io = io, .stop_ch = CHAN(1), .go_ch = CHAN(2)};
  fjob drv = {.f = busier_driver, .io = io, .a = (int64_t)(uintptr_t)&st};
  IS(pion_aio_group_enter(io), 0);
  fgo(&drv);
  pion_aio_group_exit();
  IS(atomic_load(&st.parked), 8);
  IS(atomic_load(&st.probe_ran), 1);
  IS(atomic_load(&st.probe_while_busy), 1);
  IS(pion_aio_shutdown(io), 0);
  pion_rc_dec(st.stop_ch);
  pion_rc_dec(st.go_ch);
}
/* Regression for `fresh_begin` deferral when an idle guest thread counts in `io->nidle`
 * though `lies_for` forbids it from taking the second guest's tasks, while the hired core spins too. */
typedef struct {
  int64_t io;
  chan *stop_ch, *go_ch;
  _Atomic int64_t g0_tid, g1_tid, h_tid;
  _Atomic int g0_in, c_in, h_in, spin_n, says_ran, says_while_busy, stop;
} check_guest_st;
static void cguest_sleep(fjob *j) {
  check_guest_st *st = (check_guest_st *)(uintptr_t)j->a;
  int64_t v = 0;
  pion_aio_stay(1);
  atomic_store(&st->g0_in, 1);
  __wrap_pion_chan_recv(st->stop_ch, &v);
  pion_aio_stay(-1);
}
static void cguest_spin(fjob *j) {
  check_guest_st *st = (check_guest_st *)(uintptr_t)j->a;
  int64_t v = 0;
  pion_aio_stay(1);
  atomic_fetch_add(&st->c_in, 1);
  IS(__wrap_pion_chan_recv(st->go_ch, &v), 1);
  IS(this_thread(), atomic_load(&st->g1_tid));
  IS(pion_aio_check(st->io), 0);
  atomic_fetch_add(&st->spin_n, 1);
  while (!atomic_load(&st->stop) && !atomic_load(&st->says_ran)) IS(pion_aio_check(st->io), 0);
  pion_aio_stay(-1);
}
static void cguest_hired_spin(fjob *j) {
  check_guest_st *st = (check_guest_st *)(uintptr_t)j->a;
  int64_t v = 0;
  int64_t me = this_thread();
  CHECK(me != atomic_load(&st->g1_tid) && me != atomic_load(&st->g0_tid));
  pion_aio_stay(1);
  atomic_store(&st->h_tid, me);
  atomic_fetch_add(&st->h_in, 1);
  IS(__wrap_pion_chan_recv(st->go_ch, &v), 1);
  IS(pion_aio_check(st->io), 0);
  atomic_fetch_add(&st->spin_n, 1);
  while (!atomic_load(&st->stop) && !atomic_load(&st->says_ran)) IS(pion_aio_check(st->io), 0);
  pion_aio_stay(-1);
}
static void cguest_says(fjob *j) {
  check_guest_st *st = (check_guest_st *)(uintptr_t)j->a;
  if (!atomic_load(&st->stop)) atomic_store(&st->says_while_busy, 1);
  atomic_store(&st->says_ran, 1);
}
static void cguest_driver(fjob *j) {
  check_guest_st *st = (check_guest_st *)(uintptr_t)j->a;
  fjob c[2], h[2], says;
  pion_aio_stay(1);
  atomic_store(&st->g1_tid, this_thread());
  while (!atomic_load(&st->g0_in)) IS(pion_aio_sleep(st->io, 1), 0);
  IS(pion_aio_group_enter(st->io), 0);
  pion_aio_test_get_on(1);
  for (int i = 0; i < 2; i++) { c[i] = (fjob){.f = cguest_spin, .io = st->io, .a = (int64_t)(uintptr_t)st}; fgo(&c[i]); }
  while (atomic_load(&st->c_in) < 2) IS(pion_aio_sleep(st->io, 1), 0);
  pion_aio_test_get_on(0);
  for (int i = 0; i < 2; i++) {
    h[i] = (fjob){.f = cguest_hired_spin, .io = st->io, .a = (int64_t)(uintptr_t)st};
    fgo(&h[i]);
  }
  for (int64_t wait_end = now_us() + 10000000; atomic_load(&st->h_in) < 2;) {
    CHECK(now_us() < wait_end);
    usleep(100);
  }
  for (int i = 0; i < 4; i++) IS(__wrap_pion_chan_send(st->go_ch, 1), 1);
  while (atomic_load(&st->spin_n) < 4) IS(pion_aio_sleep(st->io, 1), 0);
  says = (fjob){.f = cguest_says, .io = st->io, .a = (int64_t)(uintptr_t)st};
  fgo(&says);
  int64_t deadline = now_us() + 1000000;
  while (!atomic_load(&st->says_ran) && now_us() < deadline) IS(pion_aio_sleep(st->io, 1), 0);
  atomic_store(&st->stop, 1);
  __wrap_pion_chan_close(st->stop_ch);
  pion_aio_group_exit();
  pion_aio_stay(-1);
}
static void *cguest_second(void *p) {
  check_guest_st *st = p;
  fjob drv = {.f = cguest_driver, .io = st->io, .a = (int64_t)(uintptr_t)st};
  IS(pion_aio_group_enter(st->io), 0);
  pion_aio_test_get_on(1);
  fgo(&drv);
  pion_aio_group_exit();
  return NULL;
}
static void test_cores_check_guest_idle(void) {
  int32_t was = g_cores;
  g_cores = 2;
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 1000);
  g_cores = was;
  CHECK(io > 0);
  all_there(io, 2);
  check_guest_st st = {.io = io, .stop_ch = CHAN(1), .go_ch = CHAN(4)};
  fjob sleeper = {.f = cguest_sleep, .io = io, .a = (int64_t)(uintptr_t)&st};
  pthread_t t2;
  atomic_store(&st.g0_tid, this_thread());
  IS(pion_aio_group_enter(io), 0);
  pion_aio_test_get_on(1);
  fgo(&sleeper);
  CHECK(!pthread_create(&t2, NULL, cguest_second, &st));
  pion_aio_group_exit();
  CHECK(!pthread_join(t2, NULL));
  pion_aio_test_get_on(0);
  IS(atomic_load(&st.says_ran), 1);
  IS(atomic_load(&st.says_while_busy), 1);
  IS(pion_aio_shutdown(io), 0);
  pion_rc_dec(st.stop_ch);
  pion_rc_dec(st.go_ch);
}
/* Checks that `pion_aio_check` flushes unsubmitted ring entries (kqueue changes / io_uring SQEs / notes on Windows)
 * before `TURN` switches, and does not spuriously enter the kernel once the ring is quiet. */
typedef struct {
  int64_t io, c;
  int raw;
  chan *go;
  _Atomic int waiter_in, waiter_recv, waiter_got;
  int32_t asks, told;
} check_flush_st;
/* The kernel was asked so many times since this was called last. A round in which the system held the thread up says nothing: then `stall_watch` tells it to ask
 * at each look, and what was to be handed in by one of those that count is gone already. */
static void cflush_asked(check_flush_st *st, int32_t want) {
  int32_t shown, had = st->asks;
  st->asks = pion_aio_test_asks(&shown);
  st->told += pion_aio_test_long(0);
  if (!st->told) IS(st->asks - had, want);
}
static void cflush_waiter(fjob *j) {
  check_flush_st *st = (check_flush_st *)(uintptr_t)j->a;
  int64_t v = 0;
  char buf[4];
  pion_aio_stay(1);
  atomic_store(&st->waiter_in, 1);
  IS(__wrap_pion_chan_recv(st->go, &v), 1);
  atomic_store(&st->waiter_recv, 1);
  atomic_store(&st->waiter_got, pion_aio_recv(st->io, st->c, buf, 1, 5000));
  pion_aio_stay(-1);
}
static void cflush_driver(fjob *j) {
  check_flush_st *st = (check_flush_st *)(uintptr_t)j->a;
  fjob w = {.f = cflush_waiter, .io = st->io, .a = (int64_t)(uintptr_t)st};
  pion_aio_stay(1);
  pion_aio_test_get_on(1);
  IS(pion_aio_group_enter(st->io), 0);
  fgo(&w);
  while (!atomic_load(&st->waiter_in)) IS(pion_aio_sleep(st->io, 1), 0);
  IS(pion_aio_sleep(st->io, 1), 0); /* reset s->unasked and empty the ring */
  st->told = 1; /* nothing counts yet */
  cflush_asked(st, 0);
  st->told = 0;
  pion_aio_test_quick(1);
  IS(__wrap_pion_chan_send(st->go, 1), 1);
  IS(pion_aio_check(st->io), 0); /* runs waiter via s->soon; waiter queues recv and parks */
  IS(atomic_load(&st->waiter_recv), 1);
  IS(atomic_load(&st->waiter_got), 0);
  cflush_asked(st, 0);
  IS(pion_aio_check(st->io), 0); /* must flush queued recv immediately */
#ifdef __APPLE__
  cflush_asked(st, 1);
  IS(pion_aio_check(st->io), 0); /* quiet kqueue: no extra syscall */
  cflush_asked(st, 0);
#elif defined(__linux__)
  if (!g_ringless) {
    cflush_asked(st, 1);
    IS(pion_aio_check(st->io), 0); /* quiet ring (or unshown pre-6.1 ring): no extra syscall */
    cflush_asked(st, 0);
    /* What has come for another task is seen by the next check, not only once `TURN` of them went by. */
    CHECK(put(st->raw, "x", 1) == 1);
    for (int left = 1; left; usleep(100)) CHECK(!ioctl(st->raw, TIOCOUTQ, &left));
    IS(pion_aio_check(st->io), 0);
    IS(atomic_load(&st->waiter_got), 1);
  }
#else
  if (has_notes()) { /* AFD has been asked at once */
    cflush_asked(st, 1);
    IS(pion_aio_check(st->io), 0);
    cflush_asked(st, 0);
  }
#endif
  if (!atomic_load(&st->waiter_got)) CHECK(put(st->raw, "x", 1) == 1);
  pion_aio_group_exit();
  pion_aio_stay(-1);
}
static void test_cores_check_flush(int64_t io) {
  int raw;
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), c = pair(io, l, &raw);
  check_flush_st st = {.io = io, .c = c, .raw = raw, .go = CHAN(1)};
  all_there(io, g_cores);
  int round = 0;
  do {
    SAY_WHY(++round == 100, "the thread was told each time that its turns take long\n");
    fjob drv = {.f = cflush_driver, .io = io, .a = (int64_t)(uintptr_t)&st};
    st.waiter_in = st.waiter_recv = st.waiter_got = 0;
    IS(pion_aio_group_enter(io), 0);
    IS(pion_aio_group_enter(io), 0);
    fgo(&drv);
    pion_aio_group_exit();
    IS(pion_aio_test_checking(), 0);
    pion_aio_group_exit();
    IS(atomic_load(&st.waiter_got), 1);
  } while (st.told);
  as_usual();
  hang_up(raw);
  pion_aio_close(io, c);
  pion_aio_close(io, l);
  pion_rc_dec(st.go);
}
static void test_cores_busy(int64_t io) {
  for (int round = 0; round < TIMES(3, 1); round++) test_fiber_busy(io);
#ifdef __linux__
  IS(has_any("io_uring"), !g_ringless); /* of the hired ones, which are still there: all wait in the same way */
  IS(has_any("eventpoll"), g_ringless);
#endif
}
/* Who gets some, and how many, by what the others told last, whichever of them comes first: one with time left, the more the
 * better, and only then the one with the shortest round, if it takes half as long again here, and all that for the second time.
 * One with little time left gets none, and must not stand in front of the others either: once all tasks stayed where they were
 * for as long as there was such a one, though a round took a third thread a fortieth of the time and less. */
int32_t pion_aio_test_even(const int32_t (*told)[2], int32_t n, int32_t again, int32_t *to);
static void test_cores_even(int64_t io) {
  enum { ALL = 1024 };
  static const struct { int32_t told[3][2], goes, to; } is[] = { /* a round in us, so much of the time in use */
    {{{0, 0}, {0, 600}, {10, ALL}}, 50, 0},
    {{{0, 639}, {0, 921}, {10, ALL}}, 27, 0},
    {{{100, ALL}, {0, 640}, {9000, ALL}}, 49, 0},
    {{{6666, ALL}, {0, 640}, {0, 921}}, 16, 0},
    {{{6667, ALL}, {0, 640}, {0, 921}}, 0, -1},
    {{{1000, ALL}, {2000, ALL}, {3000, ALL}}, 45, 0}};
  all_there(io, g_cores);
  IS(pion_aio_group_enter(io), 0);
  UNTIL(HERE(ASLEEP) == g_cores - 1);
  for (size_t i = 0; i < sizeof is / sizeof *is; i++)
    for (int first = 0; first < 3; first++) {
      int32_t told[3][2], to;
      for (int k = 0; k < 3; k++) memcpy(told[(first + k) % 3], is[i].told[k], sizeof told[0]);
      IS(pion_aio_test_even(told, 3, 0, &to), 0);
      IS(pion_aio_test_even(told, 3, 1, &to), is[i].goes);
      IS(to, is[i].to < 0 ? -1 : first);
    }
  /* Of two guests each may run its own tasks alone. So the other one is not the best though it sleeps, or nothing would go. */
  fjob of = {.io = io, .in = CHAN(1)};
  pthread_t t;
  int chosen = 0;
  CHECK(!pthread_create(&t, NULL, only_waits, &of));
  for (int i = 0; i < g_cores; i++) {
    int32_t told[4][2] = {{0}}, to;
    for (int k = 0; k < g_cores; k++) told[k][1] = k == i ? 0 : 600;
    UNTIL(of.got && HERE(ASLEEP) == g_cores);
    IS(pion_aio_test_even(told, g_cores, 1, &to) > 0, 1);
    chosen += to == i;
  }
  IS(chosen, g_cores - 1);
  pion_aio_group_exit();
  IS(__wrap_pion_chan_send(of.in, 1), 1);
  CHECK(!pthread_join(t, NULL));
  pion_rc_dec(of.in);
}
/* All of these tasks are at the one thread that was hired, since each of them waits before the next one begins, and go on at once. */
typedef struct { chan *go; _Atomic int64_t at[4]; _Atomic int wait, over; } at_one;
static void at_one_begin(int64_t io, at_one *w, fjob *j, int n) {
  w->go = CHAN(1);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < n; i++) {
    j[i].io = io;
    j[i].a = (int64_t)(uintptr_t)w;
    fgo(&j[i]);
    UNTIL(atomic_load(&w->wait) > i && HERE(ASLEEP));
  }
  __wrap_pion_chan_close(w->go);
  pion_aio_group_exit();
  pion_rc_dec(w->go);
}
static at_one *at_one_waits(fjob *j) {
  at_one *w = (at_one *)(uintptr_t)j->a;
  int64_t v;
  pion_aio_stay(1); /* or another thread could take it as it is woken */
  atomic_fetch_add(&w->wait, 1);
  IS(__wrap_pion_chan_recv(w->go, &v), 0);
  pion_aio_stay(-1);
  return w;
}
/* One that could be hired has all of its time left: so it comes behind one that sleeps, and before all others. But none is hired
 * when that shows for the first time, nor where no task may go. */
static void naps_at_one(fjob *j) {
  at_one *w = at_one_waits(j);
  if (j->nth) pion_aio_stay(1);
  while (!atomic_load(&w->over)) IS(pion_aio_sleep(j->io, 1), 0);
  if (j->nth) pion_aio_stay(-1);
}
static void tells_who_gets(fjob *j) {
  at_one *w = at_one_waits(j);
  int32_t told[4][2] = {{0}}, to;
  IS(pion_aio_sleep(j->io, 1), 0); /* the others have begun with theirs */
  computes_for(2000);
  UNTIL(HERE(ASLEEP) == 1); /* the guest, which is the first of them here */
  IS(pion_aio_test_even(told, 1, 1, &to), 50);
  IS(to, 0);
  for (int there = 1; there < g_cores; there++) {
    int hires = there < g_cores - 1 && !j->nth;
    for (int i = 0; i < there; i++) told[i][1] = 639 + i;
    IS(pion_aio_test_even(told, there, 0, &to), 0);
    IS(pion_aio_test_even(told, there, 1, &to), hires ? 50 : j->nth ? 0 : 27);
    IS(to, hires ? there : j->nth ? -1 : 0);
    if (j->nth) break;
    UNTIL(HERE(ASLEEP) == there + hires);
  }
  if (j->nth) IS(HERE(ASLEEP), 1);
  atomic_store(&w->over, 1);
}
static void test_cores_even_hires(int bound) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 10);
  at_one w = {0};
  fjob j[] = {{.f = naps_at_one, .nth = bound}, {.f = naps_at_one, .nth = bound}, {.f = tells_who_gets, .nth = bound}};
  at_one_begin(io, &w, j, 3);
  IS(pion_aio_shutdown(io), 0);
}
/* As many as there are cores sleep for a moment and then keep their thread for long, by turns, until each is at one of its own. None
 * of them is new, nor woken by another one: so only their thread can see that they wait for their turns there. It has to hire for
 * them, and to give away the only one that waits, and soon, though it has few turns in all that time. Another guest has nothing to
 * do either, but may run none of them. How much of a processor their thread had says nothing: it has none, as where the machine has
 * too much to do. */
static void naps_and_computes(fjob *j) {
  at_one *w = at_one_waits(j);
  while (!atomic_load(&w->over)) {
    int apart = 1;
    IS(pion_aio_sleep(j->io, 1), 0);
    atomic_store(&w->at[j->nth], this_thread());
    usleep(2000);
    j->got++;
    for (int i = 0; i < g_cores; i++) for (int k = 0; k <= i; k++) apart &= atomic_load(&w->at[i]) != (k < i ? atomic_load(&w->at[k]) : 0);
    if (apart) atomic_store(&w->over, 1);
  }
}
static void test_cores_one_each(void) {
  int64_t turns = 0;
  for (int round = 0, good = 0; good < 2; round++) { /* in a row: one may go well by chance */
    SAY_WHY(round == 20, "only after %lld turns of the first one\n", (long long)turns);
    int64_t io = pion_aio_open(PION_AIO_FIBERS, 10);
    at_one w = {0};
    fjob j[4], of = {.io = io, .in = CHAN(1)};
    pthread_t t;
    CHECK(!pthread_create(&t, NULL, only_waits, &of));
    UNTIL(of.got);
    for (int i = 0; i < g_cores; i++) j[i] = (fjob){.f = naps_and_computes, .nth = i};
    at_one_begin(io, &w, j, g_cores);
    IS(__wrap_pion_chan_send(of.in, 1), 1);
    CHECK(!pthread_join(t, NULL));
    pion_rc_dec(of.in);
    turns = j[0].got;
    good = turns <= 10 + 5 * g_cores ? good + 1 : 0;
    if (getenv("SHOW")) fprintf(stderr, "one each after %lld turns of the first one\n", (long long)turns);
    IS(pion_aio_shutdown(io), 0);
  }
}
/* A thread that had nothing to do in between tells the others how much of its time it used, not how long a round took: that is long
 * where all of its tasks wait for something, and then nobody would give it any. */
static void uses_little(fjob *j) {
  for (int32_t used = -1; used < 0 || used == 1024; used = HERE(USED)) IS(pion_aio_sleep(j->io, 1), 0); /* -1: it did not tell yet */
  j->got = 1;
}
static void test_cores_use(int64_t io) {
  fjob j = {.f = uses_little, .io = io};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_group_exit();
  IS(j.got, 1);
}
/* How soon a thread with too much to do gives some away. While each task waits behind its turn, or has only let the others go first for what
 * it has begun, it measures over 20 ms, however many stand in line. Once one had more to do than its turn it is over 1 ms, and over three turns of
 * each task where that takes longer: by the thread's own clock, so that it is the same on every machine. Whatever it finds has to show twice
 * in a row. */
int32_t pion_aio_test_lap_gives(void);
static void soon_waits(fjob *j) {
  int64_t v;
  if (j->out) IS(__wrap_pion_chan_send(j->out, 1), 1); /* the last one: all of them are here */
  IS(__wrap_pion_chan_recv(j->in, &v), 0);
}
static void test_cores_soon(void) {
  static const int32_t none[1][2];
  static fjob j[ROUNDERS * 5], more;
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 1000, 2), v;
  int32_t to;
  chan *ends = CHAN(1), *all = CHAN(1);
  CHECK(io > 0);
  all_there(io, 2);
  atomic_store(&g_round.over, 0);
  IS(pion_aio_group_enter(io), 0);
  pion_aio_test_get_on(1); /* what begins from here on does so at this thread */
  pion_aio_test_tick(100);
  pion_aio_test_lap(1, NULL);
  for (int i = 0; i < ROUNDERS * 5; i++) { j[i] = (fjob){.f = soon_waits, .io = io, .in = ends, .out = i == ROUNDERS * 5 - 1 ? all : NULL}; fgo(&j[i]); } /* behind 64 of them this one gives way */
  IS(__wrap_pion_chan_recv(all, &v), 1);
  IS(pion_aio_test_lap_least(ROUNDERS), 20000000);
  more = (fjob){.f = round_turns, .io = io};
  fgo(&more);
  while (!more.got) IS(pion_aio_check(io), 0);
  IS(pion_aio_test_lap_least(ROUNDERS), 1000000);
  pion_aio_test_lap(1, NULL);
  IS(pion_aio_test_lap_least(ROUNDERS), 20000000);
  atomic_store(&g_round.over, 1);
  __wrap_pion_chan_close(ends);
  pion_aio_group_exit();
  for (int are_long = 0; are_long < 2; are_long++) { /* a round takes 10 us, or 1 ms */
    atomic_store(&g_round.over, 0);
    IS(pion_aio_group_enter(io), 0);
    pion_aio_test_tick(are_long ? 10000 : 100);
    pion_aio_test_lap(1, NULL);
    for (int i = 0; i < ROUNDERS * 5; i++) { j[i] = (fjob){.f = round_turns, .io = io}; fgo(&j[i]); }
    while (!j[ROUNDERS * 5 - 1].got) IS(pion_aio_check(io), 0);
    UNTIL(HERE(ASLEEP) == 1);
    IS(pion_aio_test_even(none, 1, 0, &to), 0); /* and what the other one told before says nothing any more */
    const int64_t from = pion_aio_test_now(0);
    int rounds = 0, n;
    pion_aio_test_lap(-1, NULL);
    for (; !(n = pion_aio_test_lap_gives()); rounds++) IS(pion_aio_check(io), 0);
    const int64_t took = pion_aio_test_now(0) - from;
    if (getenv("SHOW")) fprintf(stderr, "gives %d of %d after %d us and %d rounds\n", n, ROUNDERS * 5 + 1, (int)(took / 1000), rounds);
    IS(n, (ROUNDERS * 5 + 1) / 2);
    CHECK(took >= 2 * 1000000 && took < 20000000);
    CHECK(rounds >= 2 * 3);
    atomic_store(&g_round.over, 1);
    pion_aio_group_exit();
  }
  pion_aio_test_tick(0);
  pion_aio_test_get_on(0);
  pion_rc_dec(ends);
  pion_rc_dec(all);
  IS(pion_aio_shutdown(io), 0);
}
/* The same in front of a call that may wait. There a task lets the others go first, too, but has nothing else to do: without a ring before each receive, everywhere before
 * one of a datagram and before the `wait` of a `Batch`. All of it is there already, so nobody does wait, and the two go by turns. But where somebody had more to do that holds
 * for the whole round, whoever has a turn behind it: whoever opened the group, or one of its tasks. */
enum { FROM_STREAM, FROM_DATAGRAMS, FROM_BATCH };
enum { NOBODY_HAS_MORE, OPENER_CHECKS, OPENER_SLEEPS, TASK_CHECKS, TASK_SLEEPS, TASK_SLEEPS_ITSELF, MORE_KINDS };
static void soon_receives(fjob *j) {
  char x;
  int64_t at[4], h = j->nth == FROM_STREAM ? j->a : j->nth == FROM_DATAGRAMS ? udp_at(j->io, "127.0.0.1", at) : pion_aio_batch_open(j->io, 1, 8);
  from_t who;
  pion_aio_done d;
  CHECK(h > 0);
  if (j->limit == TASK_CHECKS) IS(pion_aio_check(j->io), 0);
  if (j->limit == TASK_SLEEPS) IS(pion_aio_sleep(j->io, 0), 0);
  if (j->limit == TASK_SLEEPS_ITSELF) __wrap_pion_sleep_ms(NULL, 0); /* `sleep` of the runtime, not of an `Io` */
  for (int i = 0; i < 5; i++) {
    if (j->nth == FROM_STREAM) IS(pion_aio_recv(j->io, h, &x, 1, 5000), 1);
    else if (j->nth == FROM_DATAGRAMS) IS(arrives(j->io, h, h, at, "x", 1, &x, 1, &who), 1);
    else IS(pion_aio_batch_wait(h, &d, 1, 0), 0);
  }
  if (j->nth == FROM_BATCH) pion_aio_batch_close(h);
  else pion_aio_close(j->io, h);
}
static void test_cores_no_hurry(void) {
  int64_t io = (pion_aio_open)(PION_AIO_FIBERS, 100, 2), l = pion_aio_listen(io, "127.0.0.1", 9, 0), c[2];
  int raw[2];
  CHECK(io > 0 && l > 0);
  all_there(io, 2);
  IS(pion_aio_group_enter(io), 0);
  pion_aio_test_get_on(1);
  pion_aio_test_tick(100);
  for (int kind = 0; kind <= FROM_BATCH; kind++) for (int more = 0; more < MORE_KINDS; more++) {
    fjob j[2];
    for (int i = 0; i < 2 && kind == FROM_STREAM; i++) c[i] = pair(io, l, &raw[i]);
    if (kind == FROM_STREAM) put_there(raw, c, 2, "12345", 5);
    IS(pion_aio_group_enter(io), 0);
    pion_aio_test_lap(1, NULL);
    for (int i = 0; i < 2; i++) { j[i] = (fjob){.f = soon_receives, .io = io, .a = c[i], .nth = kind, .limit = i ? 0 : more}; fgo(&j[i]); }
    if (more == OPENER_CHECKS || more == OPENER_SLEEPS) IS(more == OPENER_CHECKS ? pion_aio_check(io) : pion_aio_sleep(io, 0), 0);
    pion_aio_group_exit();
    IS(pion_aio_test_lap_least(ROUNDERS), more ? 1000000 : 20000000);
    for (int i = 0; i < 2 && kind == FROM_STREAM; i++) hang_up(raw[i]);
  }
  pion_aio_group_exit();
  pion_aio_test_tick(0);
  pion_aio_test_get_on(0);
  IS(pion_aio_shutdown(io), 0);
}
#ifdef __linux__
/* With several cores and io_uring, receives on unshared sockets take data that already lies there at once (`takes_at_once`,
 * neither setting `IORING_RECVSEND_POLL_FIRST` when `r->tells` nor falling back via `s->far`), while `ring_ask` partitions each
 * drained batch of at most `TURN` (32) CQEs (`alone`, `f->turn <= before` before `f->turn > before`). First check that batch
 * ordering, `takes_at_once`, wraparound, and accounting deterministically on a seated scheduler; then run 300 hot sockets
 * against a quiet one (matching `test_fiber_fair` so Linux < 6.14 also hits `told > 2 * TURN` / `s->far`). */
static void test_cores_uring_fair(int64_t io) {
  IS(pion_aio_test_cores_ring_ask(), 0);
  if (g_ringless) return;
  enum { HOT = 300 };
  static char much[600];
  static fjob j[HOT + 1];
  static int raw[HOT + 1];
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int ok = 0;
  for (int round = 0; !ok; round++) {
    SAY_WHY(round == 20, "multi-core io_uring fair: last before=%d (limit %d)\n", atomic_load(&g_before), 2 * HOT);
    for (int i = 0; i <= HOT; i++) {
      j[i] = (fjob){.f = i < HOT ? eats : quiet_one, .io = io, .a = pair(io, l, &raw[i])};
      if (i < HOT) CHECK(put(raw[i], much, sizeof much) == sizeof much);
    }
    pion_aio_test_turns(0, 1 << 30, 0);
    pion_aio_test_waits_first();
    g_peer = raw[HOT];
    atomic_store(&g_eaten, 0);
    atomic_store(&g_before, -1);
    IS(pion_aio_group_enter(io), 0);
    fgo(&j[HOT]);
    for (int i = 0; i < HOT; i++) fgo(&j[i]);
    pion_aio_group_exit();
    int32_t waits = pion_aio_test_waits_first();
    pion_aio_test_turns(0, 0, 0);
    for (int i = 0; i <= HOT; i++) { pion_aio_close(io, j[i].a); hang_up(raw[i]); }
    IS(waits, 0);
    int bef = atomic_load(&g_before);
    ok = bef >= 0 && bef <= 2 * HOT;
  }
  pion_aio_close(io, l);
}
#endif
/* What needs just two cores. */
static void test_cores_of_two(int64_t io) {
  RUN(test_cores_pull_canceled(io)); /* with four a canceled task that is pulled shows only now and then */
  RUN(test_cores_no_hurry());
  if (g_again) return; /* the rest is among the tasks themselves */
#ifdef __linux__
  RUN(test_cores_uring_fair(io));
#endif
#if TIMES(0, 1) /* a quick build does all with two as well */
  RUN(test_woken_many(io)); /* with four a ring that loses one shows only now and then */
#endif
  RUN(test_cores_two_looks());
  if (!LINUX_HAS_IT) RUN(test_cores_two_even());
  RUN(test_cores_round());
  RUN(test_cores_soon());
  RUN(test_cores_use(io));
  for (int are_long = 0; are_long < 2; are_long++) RUN(test_woken_free(io, are_long));
  RUN(test_cores_handed_on());
  RUN(test_cores_behind());
  test_fresh_of_two(io);
  RUN(test_woken_of_two());
  RUN(test_woken_last_guest(io));
  test_led_of_two(io);
}
static void test_cores_all_1(int64_t io) {
  RUN(test_cores_busy(io));
  RUN(test_cores_guests(io));
  RUN(test_cores_guest_idle(io));
  RUN(test_cores_cancel(io));
  RUN(test_cores_cancel_one(io));
  RUN(test_cores_shutdown());
  RUN(test_cores_close(io));
  RUN(test_fiber_bytes_once(io));
  RUN(test_fiber_bytes_sent_once(io));
  RUN(test_fiber_both_ways(io));
  RUN(test_cores_move(io, 0));
  RUN(test_cores_move_out(io));
#ifdef __linux__
  if (g_ringless) RUN(test_cores_left_behind(io));
#endif
#ifndef _WIN32
  RUN(test_cores_quiet());
#endif
  RUN(test_cores_pull(io));
  if (g_cores > 2 && !LINUX_HAS_IT) RUN(test_cores_pull_canceled(io));
  RUN(test_cores_set(io));
  RUN(test_cores_apart(io));
  RUN(test_cores_apart_sending(io));
  RUN(test_woken_alone());
  if (!LINUX_HAS_IT) RUN(test_cores_crowd(io));
  RUN(test_cores_one_each());
  if (!LINUX_HAS_IT) RUN(test_cores_crews(io));
  RUN(test_cores_two(io));
  RUN(test_fiber_cancel_late(io));
  RUN(test_fiber_exit_wake(io));
  RUN(test_fiber_sleep(io));
  RUN(test_fiber_full_ring(io));
  if (!LINUX_HAS_IT) RUN(test_fiber_times(io));
  RUN(test_fiber_time_among_busy(io));
  if (!LINUX_HAS_IT) RUN(test_fiber_shared(io));
  RUN(test_fiber_channels(io));
  RUN(test_fiber_cancels(io));
#ifdef __APPLE__
  RUN(test_fiber_cancel_in_full(io));
#endif
  if (g_again || g_cores == 2) RUN(test_fiber_datagrams(io));
  else RUN(test_fiber_calls(io));
  RUN(test_kept_first(pion_aio_open(PION_AIO_FIBERS, 1000)));
  RUN(test_fiber_let_go(io));
  RUN(test_fiber_batches(io));
  RUN(test_fiber_batch_of_threads(io));
  RUN(test_fiber_batch_alone(io));
  test_sends(io, FIBER);
  RUN(test_soft(io));
  ALWAYS(test_chan_answers(io));
  test_abroad_all(io);
}
static void test_cores_all_2(int64_t io) {
  if (g_again) return; /* the rest is among the tasks themselves */
  RUN(test_records_few(pion_aio_open(PION_AIO_FIBERS, 1000), g_cores, 1));
  RUN(test_trays_below());
  RUN(test_chan_by_chance(io, 0)); /* one whom a plain thread wakes goes on at its own thread, also if that computes */
  RUN(test_cores_spread(io));
  RUN(test_cores_ahead(io));
  RUN(test_cores_only_starts(io));
  RUN(test_cores_last_one(io));
  RUN(test_cores_lone(io));
  RUN(test_cores_begins_first(io));
  RUN(test_cores_compute(io));
  RUN(test_cores_half());
  if (g_cores > 2 && !TSAN) RUN(test_cores_even(io)); /* one thread alone chooses */
  if (g_cores > 2 && !TSAN) RUN(test_cores_even_hires(0));
  if (g_cores > 2 && !TSAN) RUN(test_cores_even_hires(1));
  RUN(test_cores_whose(io));
  RUN(test_cores_pull_early(io));
  RUN(test_cores_let_go(io));
  ALWAYS(test_releases(io));
  RUN(test_cores_check_away(io));
  RUN(test_cores_check_busier_idle());
  RUN(test_cores_check_guest_idle());
  RUN(test_cores_check_flush(io));
  test_fresh(io);
  test_woken(io);
  RUN(test_fiber_among_pairs(io, 2, 0));
  if (!LINUX_HAS_IT) RUN(test_fiber_among_pairs(io, 16, 1));
  if (g_cores > 2) RUN(test_cores_hired_late());
  if (g_cores > 2) RUN(test_cores_idle_helps());
  if (g_cores > 2) RUN(test_cores_no_thread());
  RUN(test_fiber_held_before(io));
  RUN(test_fiber_held_across(io));
  RUN(test_fiber_lock_again(io, 0));
  RUN(test_fiber_lock_again(io, 31));
  RUN(test_fiber_rounding(io));
  RUN(test_cores_slot_rounding(io));
#ifdef __x86_64__
  RUN(test_cores_goes_along(io));
  RUN(test_fiber_traps(io));
#endif
  RUN(test_transfer());
  RUN(test_share(io));
  RUN(test_own(io));
  RUN(test_own_outside(io));
  RUN(test_own_body(io));
  RUN(test_own_ends());
  RUN(test_fiber_scope(io));
  RUN(test_fiber_scope_shared(io));
  test_led(io);
  test_locks(io);
  RUN(test_cores_stacks(io));
}
/* With a sanitizer what two cores do as four do runs with four alone: there are more threads that share it. */
static void test_cores_part(int32_t cores, int part) {
  int run_all = cores > TIMES(1, 2);
  if (part == 0 && cores != 2) return;
  if (part > 0 && !run_all) return;
  g_cores = cores;
  int fds = count_fds();
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 1000);
  int handles = pion_aio_test_open_handles();
  CHECK(io > 0);
  if (part == 0) test_cores_of_two(io);
  else if (part == 1) test_cores_all_1(io);
  else test_cores_all_2(io);
  IS(g_held, 0);
  IS(pion_aio_test_owned(), 0);
  IS(pion_aio_test_open_handles(), handles);
  IS(pion_aio_shutdown(io), 0);
  if (!g_again && (part == 2 || (part == 0 && !run_all))) {
    RUN(test_woken_no_stack());
    RUN(test_cores_no_stack());
  }
  no_stacks();
  int still_open;
  for (int i = 0; (still_open = count_fds()) > fds && i < 2000; i++) nap(1); /* as in `test_fiber_gives_back` */
  no_more_open(still_open, fds);
  IS(pion_aio_test_missed(), 0);
#ifdef _WIN32
  RUN(test_notes_over());
#endif
  g_cores = 1;
}
#ifndef _WIN32
static void test_cores(int32_t cores) {
  if (cores == 2) test_cores_part(cores, 0);
  if (cores > TIMES(1, 2)) {
    test_cores_part(cores, 1);
    test_cores_part(cores, 2);
  }
}
#endif
#ifdef __linux__
/* As `test_cancel_behind`, but of a task: the kernel is asked again. That goes by a timer, so the limit that two of three have here has to make room for it. */
static void waits_in_ring(fjob *j) {
  char c;
  j->got = j->nth ? pion_aio_recv(j->io, j->a, &c, 1, j->limit) : pion_aio_accept(j->io, j->a, j->limit);
}
static void test_fiber_cancel_again(void) {
  pion_aio_test_refuse_uring(11);
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 8), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int raw;
  int64_t c = pair(io, l, &raw);
  for (int i = 0; i < 8; i++) {
    const int in_time = i & 1;
    fjob j[3];
    IS(pion_aio_group_enter(io), 0);
    for (int k = 0; k < 3; k++) {
      j[k] = (fjob){.f = waits_in_ring, .io = io, .nth = i >> 1 & 1, .limit = in_time ? 1 : k ? 60000 : -1};
      j[k].a = j[k].nth ? c : l;
      fgo(&j[k]);
    }
    IS(pion_aio_sleep(io, i >> 2 ? 2 : 0), 0);
    for (int k = 0; k < 3 && !in_time; k++) pion_aio_task_cancel(j[k].id);
    pion_aio_group_exit();
    for (int k = 0; k < 3; k++) IS(j[k].got, in_time ? PION_AIO_E_TIMED_OUT : PION_AIO_E_CANCELED);
  }
  hang_up(raw);
  IS(pion_aio_shutdown(io), 0);
  pion_aio_test_refuse_uring(0);
}
/* Where io_uring is as old as Linux 5.15 has it, or an epoll set is only asked in whole milliseconds, as before Linux 5.11. */
static void test_fibers_old(void) {
  if (g_ringless) pion_aio_test_no_pwait2(1);
  else pion_aio_test_old_ring(1);
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 1000);
  CHECK(io > 0);
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
  fjob of = {.io = io, .m = &m};
  busy_thread(&of);
  RUN(test_fiber_full_ring(io));
  if (!TSAN) RUN(test_fiber_times(io));
  RUN(test_fiber_time_among_busy(io));
  RUN(test_fiber_pair_at_end(io));
  if (!TSAN && !g_ringless) { /* there the thread never sleeps, and nothing else is different with an epoll set */
    RUN(test_fiber_quiet(io, 1, 0));
    RUN(test_fiber_quiet(io, 1, 1));
    RUN(test_fiber_looked_for(io));
  }
  RUN(test_fiber_batches(io));
  RUN(test_fiber_batch_of_threads(io));
  RUN(test_fiber_batch_alone(io));
  RUN(test_fiber_datagrams(io));
  IS(pion_aio_shutdown(io), 0);
  if (!g_ringless) { /* this ring does not show whether the kernel has something to tell */
    RUN(test_fiber_cancel_again());
    int32_t was = g_cores;
    g_cores = 2;
    CHECK((io = pion_aio_open(PION_AIO_FIBERS, 1000)) > 0);
    RUN(test_cores_check_flush(io));
    IS(pion_aio_shutdown(io), 0);
    g_cores = was;
  }
  pion_aio_test_no_pwait2(0);
  pion_aio_test_old_ring(0);
}
#endif
#ifdef __linux__
extern int32_t pion_aio_test_guard_error, pion_aio_test_protect_nth, pion_aio_test_all_error, pion_aio_test_all_most, pion_aio_test_page, pion_aio_test_lock;
extern int32_t pion_aio_test_this_thread;
extern _Atomic int32_t pion_aio_test_attempts, pion_aio_test_alls, pion_aio_test_named;
void *pion_aio_test_next_stack(char **low);
void pion_aio_test_guard_reset(void);
int32_t pion_aio_test_area_try(void);
static void *take_stack(int many, char **low, int marked) {
  void *k = pion_aio_test_map(many, 0, low);
  CHECK(k);
  IS(guard_is(*low, BAND), marked);
  return k;
}
static void test_stack_failures(void) {
  char *low;
  pion_aio_test_fail_protect = 1;
  pion_aio_test_unmap(take_stack(0, &low, 1)); /* the first ones need no `mprotect` either */
  pion_aio_test_fail_protect = 0;
  /* Without memory for the marks `mprotect` does it. That says nothing about the next area. */
  pion_aio_test_fail_guard = 1;
  pion_aio_test_unmap(take_stack(1, &low, 0));
  pion_aio_test_fail_guard = 0;
  void *first = take_stack(1, &low, 1);
  uintptr_t start = (uintptr_t)low, end = start + 64 * pion_aio_test_span;
  pion_aio_test_fail_unmap = 1;
  pion_aio_test_unmap(first);
  pion_aio_test_fail_unmap = 0;
  CHECK(area_maps(start, end) > 0);
  first = take_stack(1, &low, 1);
  CHECK((uintptr_t)low == start); /* the whole area was offered again */
  pion_aio_test_unmap(first);
  IS(area_maps(start, end), 0);
  IS(pion_aio_test_stacks(0), 0);
}
/* One call marks all of an area. Where that is refused, as in many containers, there is a call for each place, and it is not
 * tried again; for want of a descriptor it is. */
static void test_marked_at_once(void) {
  static const struct { int error, most, calls, twice, singles; } all[] = {
    {0, 0, 1, 2, 0}, {EPERM, 0, 1, 1, 128}, {ENOSYS, 0, 1, 1, 128}, {EMFILE, 0, 1, 2, 128}, {0, 5, 1, 2, 123}};
  char *low;
  for (size_t i = 0; i < sizeof all / sizeof *all; i++) {
    pion_aio_test_guard_reset();
    pion_aio_test_all_error = all[i].error;
    pion_aio_test_all_most = all[i].most;
    for (int area = 1; area <= 2; area++) {
      void *k[64];
      for (int j = 0; j < 64; j++) k[j] = take_stack(1, &low, 1);
      IS(atomic_load(&pion_aio_test_alls), area == 1 ? all[i].calls : all[i].twice);
      IS(atomic_load(&pion_aio_test_attempts), 2 + area * all[i].singles); /* two to know what the kernel can do */
      for (int j = 0; j < 64; j++) pion_aio_test_unmap(k[j]);
    }
  }
  pion_aio_test_all_error = 0;
  /* It comes to an end in the middle, and there is no memory for the rest either: two have both marks, and are used. */
  pion_aio_test_fail_guard = 1;
  void *k[3];
  char *at[3];
  for (int i = 0; i < 3; i++) k[i] = take_stack(1, &at[i], 1);
  CHECK(at[1] == at[0] + pion_aio_test_span && at[2] != at[1] + pion_aio_test_span);
  for (int i = 0; i < 3; i++) pion_aio_test_unmap(k[i]);
  for (int i = 0; i < 3; i += 2) IS(area_maps((uintptr_t)at[i], (uintptr_t)at[i] + 64 * pion_aio_test_span), 0);
  pion_aio_test_all_most = 0;
  pion_aio_test_fail_guard = 0;
  /* With larger pages at least one of them is marked. */
  pion_aio_test_page = 2 * BAND;
  void *wide = pion_aio_test_map(1, 0, &low);
  CHECK(wide);
  IS(guard_is(low, 2 * BAND), 1);
  pion_aio_test_unmap(wide);
  pion_aio_test_page = 0;
}
/* The call that marks all names its own process without a descriptor. Kernels before 6.15 take that for one that is not open, as
 * each does with this number, and are asked again with one. */
static void test_marked_by_name(void) {
  char *low;
  int mine = pion_aio_test_this_thread;
  for (int old = 0; old < 2; old++) {
    pion_aio_test_guard_reset();
    if (old) pion_aio_test_this_thread = -1;
    int32_t named = atomic_load(&pion_aio_test_named);
    pion_aio_test_unmap(take_stack(1, &low, 1));
    pion_aio_test_this_thread = mine;
    IS(atomic_load(&pion_aio_test_attempts), 2); /* none was marked by itself */
    named = atomic_load(&pion_aio_test_named) - named;
    if (pion_aio_test_emulate) IS(named, 0);
    else if (old || since_linux(6, 15)) IS(named, old);
  }
}
/* Of a stack whose first page is 2 MiB large that much is in use. Nothing asks a kernel that marks pages for small ones. */
static void test_small_pages(void) {
  char *low;
  void *k = take_stack(1, &low, 1);
  IS(may_be_large(low), 0);
  pion_aio_test_unmap(k);
}
/* The kernel said that it can mark pages, and refuses. When a mapping is locked (EINVAL) the next one is tried again. */
static void test_marks_refused(void) {
  static const struct { int error, again; } all[] = {{EINVAL, 1}, {EPERM, 0}};
  char *low;
  for (int i = 0; i < 2; i++) {
    pion_aio_test_guard_reset();
    pion_aio_test_unmap(take_stack(1, &low, 1));
    pion_aio_test_guard_error = all[i].error;
    pion_aio_test_unmap(take_stack(1, &low, 0));
    int32_t asked = atomic_load(&pion_aio_test_attempts);
    pion_aio_test_unmap(take_stack(1, &low, 0));
    IS(atomic_load(&pion_aio_test_attempts) - asked, all[i].again);
    pion_aio_test_guard_error = 0;
    void *k = pion_aio_test_map(1, 0, &low);
    CHECK(k);
    IS(guard_is(low, BAND), all[i].again);
    pion_aio_test_unmap(k);
  }
  pion_aio_test_guard_reset();
}
/* The child of a `fork` marks its own memory, with as many calls as its parent. */
static void test_marked_by_child(void) {
  char *low;
  pion_aio_test_guard_reset();
  pion_aio_test_unmap(take_stack(1, &low, 1));
  int32_t asked = atomic_load(&pion_aio_test_attempts);
  pid_t child = fork();
  CHECK(child >= 0);
  if (!child) {
    take_stack(1, &low, 1);
    _exit(atomic_load(&pion_aio_test_attempts) - asked == asked - 2 ? 0 : 3); /* that of the parent knows by now what the kernel can do */
  }
  int status;
  CHECK(waitpid(child, &status, 0) == child);
  CHECK(WIFEXITED(status));
  IS(WEXITSTATUS(status), 0);
}
/* An area of 64 would not fit. Take two halves, then give back one at a time.
 * Let the thread that made them leave so it holds no pointer to either descriptor. */
typedef struct { void *stack[64]; char *low[64]; } full_areas;
static void *fill_areas(void *p) {
  full_areas *a = p;
  for (int i = 0; i < 64; i++) a->stack[i] = take_stack(1, &a->low[i], 1);
  return NULL;
}
static void test_full_areas(void) {
  full_areas a;
  pthread_t t;
  pion_aio_test_room = 32;
  CHECK(!pthread_create(&t, NULL, fill_areas, &a));
  CHECK(!pthread_join(t, NULL));
  pion_aio_test_room = 0;
#if defined(__SANITIZE_ADDRESS__)
  IS(__lsan_do_recoverable_leak_check(), 0); /* full, in use and not on the free list */
#endif
  for (int at = 0; at < 64; at += 32) {
    uintptr_t start = (uintptr_t)a.low[at];
    for (int i = 0; i < 32; i++) {
      CHECK((uintptr_t)a.low[at + i] == start + i * pion_aio_test_span);
      pion_aio_test_unmap(a.stack[at + i]);
    }
    IS(area_maps(start, start + 32 * pion_aio_test_span), 0);
  }
  IS(pion_aio_test_stacks(0), 0);
}
/* Four threads take and give back places in an area that stays mapped. */
static void *share_area(void *p) {
  char tag = *(char *)p;
  for (int round = 0; round < 32; round++) {
    void *k[8];
    char *low[8];
    for (int i = 0; i < 8; i++) {
      k[i] = take_stack(1, &low[i], 1);
      IS(low[i][GUARD], 0);
      low[i][GUARD] = tag;
    }
    for (int i = 0; i < 8; i++) {
      IS(low[i][GUARD], tag);
      pion_aio_test_unmap(k[i]);
    }
  }
  return NULL;
}
static void test_share_area(void) {
  pthread_t threads[4];
  char *low, tags[] = "abcd";
  void *k = take_stack(1, &low, 1);
  for (int i = 0; i < 4; i++) CHECK(!pthread_create(&threads[i], NULL, share_area, tags + i));
  for (int i = 0; i < 4; i++) CHECK(!pthread_join(threads[i], NULL));
  pion_aio_test_unmap(k);
  IS(pion_aio_test_stacks(0), 0);
}

/* The last byte below the usable stack has to stop a write, in the child too, and there both ends of the guard are shut. */
static void hits_guard(char *low) {
  volatile char *top = low + GUARD;
  *top = 42;
  pid_t child = fork();
  CHECK(child >= 0);
  if (!child) {
    struct sigaction act = {.sa_handler = SIG_DFL};
    if (sigemptyset(&act.sa_mask) || sigaction(SIGSEGV, &act, NULL)) _exit(2);
    guard_is(low, BAND);
    prctl(PR_SET_DUMPABLE, 0); /* leave no core for a deliberate fault */
    top[-1] = 7;
    _exit(3);
  }
  int status;
  CHECK(waitpid(child, &status, 0) == child);
  CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
  IS(*top, 42);
}
/* The kernel does not take the advice, or (`err` -1) says yes to it and does nothing, as QEMU to a program for another
 * processor. It is asked just once, `asked` calls in all, and `mprotect` makes each guard. */
static void refused_guard(int err, int asked) {
  pion_aio_test_guard_reset();
  pion_aio_test_guard_error = err;
  char *low;
  for (int area = 0; area < 2; area++) {
    void *k[3];
    for (int i = 0; i < 3; i++) {
      CHECK(k[i] = pion_aio_test_next_stack(&low));
      IS(guard_is(low, BAND), 0);
      hits_guard(low);
    }
    IS(atomic_load(&pion_aio_test_attempts), asked);
    for (int i = 0; i < 3; i++) pion_aio_test_unmap(k[i]);
  }
  pion_aio_test_guard_error = 0;
}
static void guard_in_child(int discard) {
  char *low;
  void *k = pion_aio_test_next_stack(&low);
  CHECK(k);
  IS(guard_is(low, BAND), 1);
  if (discard) {
    low[GUARD] = 17;
    IS(madvise(low, (size_t)(HIGH(k) - low) & ~(size_t)65535, MADV_DONTNEED), 0);
    IS(low[GUARD], 0);
  }
  hits_guard(low);
  pion_aio_test_unmap(k);
}
/* The kernel marks nothing in a mapping that is locked, as all new ones are behind mlockall(MCL_FUTURE). Here one page of it is, which
 * a process may do in any case. */
static void locked_guard(void) {
  struct rlimit mem;
  IS(getrlimit(RLIMIT_MEMLOCK, &mem), 0);
  char *low;
  /* The page with which it learns what the kernel can do is locked, too: that still holds for all that comes later. */
  if (mem.rlim_cur >= 1 << 20 && !syscall(SYS_mlockall, MCL_FUTURE | MCL_ONFAULT)) {
    pion_aio_test_guard_reset();
    void *k = pion_aio_test_next_stack(&low); /* there may be no room for one until then */
    IS(syscall(SYS_munlockall), 0);
    if (k) pion_aio_test_unmap(k);
    guard_in_child(0);
  }
  pion_aio_test_lock = 1;
  void *k = pion_aio_test_next_stack(&low);
  CHECK(k);
  if (pion_aio_test_lock) puts("stack guards: cannot lock even one page");
  else {
    IS(guard_is(low, BAND), 0);
    hits_guard(low);
  }
  pion_aio_test_lock = 0;
  pion_aio_test_unmap(k);
  guard_in_child(0); /* only the locked mapping was refused */
}
/* Reaching the mapping limit part way through a batch leaves its guarded end usable. */
static void short_batch(void) {
  pion_aio_test_guard_reset();
  pion_aio_test_guard_error = EINVAL;
  pion_aio_test_room = 4;
  pion_aio_test_protect_nth = 3;
  char *p, *q, *low;
  void *a = pion_aio_test_next_stack(&p);
  CHECK(a);
  IS(pion_aio_test_protect_nth, 0);
  pion_aio_test_fail_protect = 1;
  void *b = pion_aio_test_next_stack(&q);
  CHECK(b && q == p + pion_aio_test_span);
  hits_guard(p);
  hits_guard(q);
  CHECK(!pion_aio_test_next_stack(&low));
  pion_aio_test_fail_protect = 0;
  pion_aio_test_guard_error = 0;
  pion_aio_test_unmap(a);
  pion_aio_test_unmap(b);
  pion_aio_test_room = 0;
  /* The two places at the end that got no guard have to go back too. */
  IS(area_maps((uintptr_t)p, (uintptr_t)p + 4 * pion_aio_test_span), 0);
}
/* At the limit there may be no mapping left for the first guard of an area, nor one to take the area out again. So the
 * next ones try with the same one, and once there is room for a guard it is an area like any other. */
static void bare_area(void) {
  pion_aio_test_guard_reset();
  pion_aio_test_guard_error = EINVAL;
  pion_aio_test_room = 4;
  pion_aio_test_fail_protect = 1;
  pion_aio_test_fail_unmap = 1;
  char *low;
  CHECK(!pion_aio_test_next_stack(&low));
  long pages = mapped_pages();
  for (int i = 0; i < 5; i++) CHECK(!pion_aio_test_next_stack(&low));
  CHECK(mapped_pages() - pages < (long)(pion_aio_test_span / 4096));
  pion_aio_test_fail_protect = 0;
  pion_aio_test_fail_unmap = 0;
  void *k[4];
  uintptr_t first = 0;
  for (int i = 0; i < 4; i++) {
    CHECK(k[i] = pion_aio_test_next_stack(&low));
    if (!i) first = (uintptr_t)low;
    IS((uintptr_t)low - first, (uintptr_t)i * pion_aio_test_span);
    hits_guard(low);
  }
  CHECK(mapped_pages() - pages < (long)(pion_aio_test_span / 4096));
  for (int i = 0; i < 4; i++) pion_aio_test_unmap(k[i]);
  pion_aio_test_guard_error = 0;
  pion_aio_test_room = 0;
  IS(area_maps(first, first + 4 * pion_aio_test_span), 0);
}
/* A thread with one core makes its guards one by one where the kernel marks no pages. It opens no area there itself, but takes a
 * place that is free in one of the others, which needs no mapping more. */
static void beside_area(void) {
  pion_aio_test_guard_reset();
  pion_aio_test_guard_error = EINVAL;
  pion_aio_test_room = 4;
  char *low, *mine;
  pion_aio_test_protect_nth = 1;
  CHECK(!pion_aio_test_map(0, 1, &mine));
  void *k = pion_aio_test_next_stack(&low);
  CHECK(k);
  pion_aio_test_fail_protect = 1;
  void *own = pion_aio_test_map(0, 1, &mine);
  pion_aio_test_fail_protect = 0;
  CHECK(own && mine == low + pion_aio_test_span);
  hits_guard(mine);
  pion_aio_test_unmap(own);
  pion_aio_test_unmap(k);
  pion_aio_test_guard_error = 0;
  pion_aio_test_room = 0;
  IS(area_maps((uintptr_t)low, (uintptr_t)low + 4 * pion_aio_test_span), 0);
}
/* While one thread opens an area the others take places and give them back. Here it is the same thread, in the middle of that, which
 * it could not do with the lock of the list. Its own stack is then from the new area all the same: nobody might ever use that
 * else, and it would stay. But where the kernel gives no guard for that one it is from what came back. */
static void *g_comes_back;
static int g_gets_none;
static void gives_meanwhile(int32_t at) {
  char *low, *again;
  if (at != 41) return;
  pion_aio_test_gap(NULL);
  IS(pion_aio_test_area_try(), 2); /* the one lock, and not that of the list */
  pion_aio_test_unmap(g_comes_back);
  void *k = pion_aio_test_next_stack(&low);
  CHECK(k);
  pion_aio_test_unmap(k);
  CHECK(k = pion_aio_test_next_stack(&again));
  CHECK(again == low);
  pion_aio_test_unmap(k);
  g_comes_back = NULL;
  pion_aio_test_fail_protect = g_gets_none;
}
static void area_meanwhile(void) {
  for (int old = 0; old < 3; old++) {
    void *k[3];
    char *low[3];
    pion_aio_test_guard_reset();
    if (old) pion_aio_test_guard_error = EINVAL;
    g_gets_none = old == 2;
    pion_aio_test_room = 2;
    for (int i = 0; i < 2; i++) CHECK(k[i] = pion_aio_test_next_stack(&low[i]));
    CHECK(low[1] == low[0] + pion_aio_test_span);
    g_comes_back = k[0];
    pion_aio_test_gap(gives_meanwhile);
    CHECK(k[2] = pion_aio_test_next_stack(&low[2]));
    CHECK(!g_comes_back && (low[2] == low[0]) == g_gets_none);
    pion_aio_test_fail_protect = 0;
    if (g_gets_none) { /* the next one gets the new area */
      CHECK(k[0] = pion_aio_test_next_stack(&low[0]));
      CHECK(low[0] != low[2]);
      pion_aio_test_unmap(k[0]);
    }
    pion_aio_test_unmap(k[1]);
    pion_aio_test_unmap(k[2]);
    pion_aio_test_guard_error = 0;
    pion_aio_test_room = 0;
    for (int i = 0; i < 3; i += 2) IS(area_maps((uintptr_t)low[i], (uintptr_t)low[i] + 2 * pion_aio_test_span), 0);
  }
}
/* Whoever finds no place while one is at it waits for that one, and takes a place there: instead of an area of its own, and with
 * `old` instead of room for one stack alone. */
static struct { _Atomic int32_t asks, has; int old; void *stack; char *low; pthread_t t; } g_lacks;
static void *takes_awaited(void *p) {
  atomic_store(&g_lacks.asks, 1);
  g_lacks.stack = pion_aio_test_map(!g_lacks.old, g_lacks.old, &g_lacks.low);
  atomic_store(&g_lacks.has, 1);
  return p;
}
static void awaited_meanwhile(int32_t at) {
  if (at != 41) return;
  pion_aio_test_gap(NULL);
  CHECK(!pthread_create(&g_lacks.t, NULL, takes_awaited, NULL));
  UNTIL(atomic_load(&g_lacks.asks));
  nap(5);
  IS(atomic_load(&g_lacks.has), 0);
}
static void area_awaited(void) {
  for (int old = 0; old < 2; old++) {
    char *low;
    pion_aio_test_guard_reset();
    if (old) pion_aio_test_guard_error = EINVAL;
    g_lacks.asks = g_lacks.has = 0;
    g_lacks.old = old;
    pion_aio_test_room = 2;
    pion_aio_test_gap(awaited_meanwhile);
    void *k = pion_aio_test_next_stack(&low);
    CHECK(k && g_lacks.asks);
    CHECK(!pthread_join(g_lacks.t, NULL));
    CHECK(g_lacks.stack && g_lacks.low == low + pion_aio_test_span);
    pion_aio_test_unmap(g_lacks.stack);
    pion_aio_test_unmap(k);
    pion_aio_test_guard_error = 0;
    pion_aio_test_room = 0;
    IS(area_maps((uintptr_t)low, (uintptr_t)low + 2 * pion_aio_test_span), 0);
  }
}
static void parallel_guards(void) {
  g_cores = 2;
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 64);
  CHECK(io > 0);
  IS(pion_aio_group_enter(io), 0);
  /* Ask for enough stacks to take the next ones from an area for 64. */
  char *low;
  for (int i = 0; i < 4; i++) {
    void *k = pion_aio_test_next_stack(&low);
    CHECK(k);
    IS(guard_is(low, BAND), 1);
    pion_aio_test_unmap(k);
  }
  RUN(guard_in_child(0));
  RUN(guard_in_child(1));
  if (!pion_aio_test_emulate) RUN(locked_guard());
  RUN(refused_guard(EINVAL, 1));
  RUN(refused_guard(EPERM, 1));
  RUN(refused_guard(-1, 2));
  RUN(short_batch());
  RUN(bare_area());
  RUN(beside_area());
  RUN(area_meanwhile());
  RUN(area_awaited());
  pion_aio_test_guard_reset();
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
  no_stacks();
}
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
/* Whoever asks for a stack mostly stands on that of a task, and what is touched there stays so for as long as somebody uses it. So
 * it is little where an area has a place. */
static own_stack g_asks;
static int64_t g_depth;
static __attribute__((noinline)) void *asks_for_next(int measured) {
  char *mine = (char *)__builtin_frame_address(0), *at = g_asks.stack, *low; /* all of it is the test's own */
  if (measured) memset(at, 0x5a, (size_t)(mine - 1024 - at));
  void *k = pion_aio_test_next_stack(&low);
  CHECK(k);
  if (measured) while (at < mine - 1024 && *at == 0x5a) at++;
  g_depth = mine - at;
  return k;
}
static void *asks_on_its_own(void *p) {
  void *k[8]; /* the fifth one opens an area for 64 */
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 64);
  CHECK(io > 0);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 8; i++) k[i] = asks_for_next(i == 7);
  for (int i = 0; i < 8; i++) pion_aio_test_unmap(k[i]);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
  return p;
}
static void test_area_depth(void) {
  g_cores = 2;
  pion_aio_test_guard_reset();
  own_stack_starts(&g_asks, asks_on_its_own, NULL);
  own_stack_goes(&g_asks);
  IS(g_depth, 1024); /* or less */
  no_stacks();
}
#endif
static void test_areas(void) {
  int64_t began = now_us();
  ALWAYS(test_fiber_guards(1)); /* sets up guard emulation on older kernels */
  RUN(test_full_areas());
  RUN(test_stack_failures());
  RUN(test_marked_at_once());
  RUN(test_marked_by_name());
  if (!pion_aio_test_emulate) RUN(test_small_pages());
  RUN(test_marks_refused());
  RUN(test_marked_by_child());
  RUN(test_share_area());
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
  RUN(test_area_depth());
#endif
  ALWAYS(parallel_guards());
  for (g_cores = 1; g_cores <= 2; g_cores++) {
    int ran = g_ran;
    int32_t before = atomic_load(&pion_aio_test_marked);
    int64_t io = pion_aio_open(PION_AIO_FIBERS, 1000);
    CHECK(io > 0);
    if (g_cores == 1) {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
      RUN(test_fiber_told(io));
#endif
      RUN(test_fiber_memory(io));
      RUN(test_fiber_stacks(io));
    } else RUN(test_cores_stacks(io));
    IS(pion_aio_shutdown(io), 0);
    no_stacks();
    if (g_ran == ran) continue; /* the filter left out all the tests that use these stacks */
    int32_t marked = atomic_load(&pion_aio_test_marked) - before;
    CHECK(marked > 0);
    printf("stack areas: cores=%d, %d places marked\n", g_cores, marked);
  }
  printf("stack areas ok in %lld us\n", (long long)(now_us() - began));
}
#endif
