/* What Pion itself waits with (`Channel`, `Mutex`, the end of a `scope`, `sleep`) when a task is no thread. A part of
 * `pion_aio.c`, behind `pion_aio_fiber.h`.
 *
 * The linker sends every call of a Pion program to these here (`--wrap`, see `pion.toml`; for macOS see `waits_lead`), so
 * neither the compiler nor the runtime knows of it. A thread that has no such tasks goes on to the real one. On one that has, the real one is only asked
 * what can be answered at once; if it cannot, the task stops and others go on. */
#define SHARDS 64
#define QUEUES 64 /* lists in each */
enum { TO_RECV, TO_SEND, TO_LOCK, TO_ACCEPT };
typedef struct parked { /* on the stack of the one that waits */
  struct parked *next, *before; /* a ring of all that wait for the same: the first one's `before` is the last */
  struct parked *beside;        /* of the first one: the first one of the next ring */
  const void *at;
  fiber *f; /* NULL: a thread, which waits on `fd` */
  int32_t what, woken, fd;
} parked;
typedef struct owned { /* a `Mutex` that somebody has or is about to get, or a scope with threads */
  struct owned *next;
  const void *at, *by;
} owned;
typedef struct {
  pthread_mutex_t mu; /* a leaf */
  parked *first[QUEUES];
  owned *owned, *spare;
} shard;
static shard g_shards[SHARDS] = {[0 ... SHARDS - 1] = {.mu = PTHREAD_MUTEX_INITIALIZER}};
static _Atomic int32_t g_parked, g_owned;
static _Thread_local char t_me;

#define WAITS(REAL) \
  REAL(int32_t, chan_send, void *, int64_t) \
  REAL(int32_t, chan_try_send, void *, int64_t) \
  REAL(int32_t, chan_recv, void *, int64_t *) \
  REAL(int32_t, chan_recv_timeout, void *, int64_t, int64_t *) \
  REAL(int32_t, chan_try_drain, void *, void *, int64_t) \
  REAL(void, chan_close, void *) \
  REAL(int64_t, mutex_lock, void *) \
  REAL(void, mutex_set, void *, int64_t) \
  REAL(void, mutex_set_and_unlock, void *, int64_t) \
  REAL(void, mutex_unlock, void *) \
  REAL(void, scope_spawn, void *, void (*)(void *), void *) \
  REAL(void, scope_end, void *)
#if !defined(__APPLE__) || defined(PION_AIO_TESTING)
/* Weak: a program linked without the flags has none, and gets no `Fibers`. A weak name brings no member of the runtime's
 * library into the program, so only those of `pion_rt.o` may be here, which is always in it. `pion_sleep_ms` is not. */
#define REAL(type, name, ...) extern type __real_pion_##name(__VA_ARGS__) __attribute__((weak));
WAITS(REAL)
#define HAS(type, name, ...) && __real_pion_##name
static int waits_linked(void) { return 1 WAITS(HAS); }
#else
/* The linker of macOS has no `--wrap`. With `-interposable` (see `pion.toml`) it has each call from one file to another go
 * through a place that holds the address, one for each function, and those places are ours to change. That happens before
 * `main`, so no thread has read one of them yet, and only in the program or library that this code is a part of. The real
 * ones are `volatile`: a compiler that knows what they hold calls by name, which is one more such place, and leads back.
 * A program linked for a macOS before 12 has places that are filled in only at the first call (`__la_symbol_ptr`). What
 * they hold until then tells nothing, so such a program gets no `Fibers`, unless it is linked with `-bind_at_load`. */
#include <dlfcn.h>
#include <mach-o/getsect.h>
#include <mach/mach.h>
#define REAL(type, name, ...) \
  extern type pion_##name(__VA_ARGS__); \
  extern type __wrap_pion_##name(__VA_ARGS__); \
  static type (*volatile const __real_pion_##name)(__VA_ARGS__) = pion_##name;
WAITS(REAL)
extern void pion_sleep_ms(void *, int32_t);
extern void __wrap_pion_sleep_ms(void *, int32_t);
void pion_aio_waits_mark(void);
__attribute__((noinline)) void pion_aio_waits_mark(void) { __asm__ volatile(""); }
static int g_led;
static int waits_linked(void) { return g_led; }
static void lead_all(const struct mach_header_64 *image, const char *segment, const char *section) {
#define PAIR(type, name, ...) {(void *)pion_##name, (void *)__wrap_pion_##name},
  static void *const pairs[][2] = {WAITS(PAIR){(void *)pion_sleep_ms, (void *)__wrap_pion_sleep_ms}};
  unsigned long size = 0;
  _Atomic(void *) *at = (_Atomic(void *) *)(void *)getsectiondata(image, segment, section, &size);
  vm_prot_t was = strcmp(segment, "__DATA") ? VM_PROT_READ : VM_PROT_READ | VM_PROT_WRITE;
  if (!at || !size || vm_protect(mach_task_self(), (vm_address_t)at, size, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY)) return;
  for (unsigned long i = 0; i < size / sizeof *at; i++) {
    void *to = atomic_load_explicit(&at[i], memory_order_relaxed);
    if (to == (void *)pion_aio_waits_mark) g_led = 1; /* a call within this very file has such a place: so all have */
    for (size_t k = 0; k < sizeof pairs / sizeof *pairs; k++)
      if (to == pairs[k][0]) atomic_store_explicit(&at[i], pairs[k][1], memory_order_relaxed);
  }
  vm_protect(mach_task_self(), (vm_address_t)at, size, 0, was);
}
__attribute__((constructor)) static void waits_lead(void) {
  Dl_info mine;
  unsigned long late = 0;
  pion_aio_waits_mark();
  if (!dladdr((void *)pion_aio_waits_mark, &mine) || (getsectiondata(mine.dli_fbase, "__DATA", "__la_symbol_ptr", &late) && late)) return;
  lead_all(mine.dli_fbase, "__DATA_CONST", "__got");
  lead_all(mine.dli_fbase, "__DATA", "__got");
}
#endif

static shard *shard_of(const void *at) { return &g_shards[((uintptr_t)at >> 4) * 0x9E3779B97F4A7C15u >> 58]; }
/* The stack a thread came with is the same one in a group and outside of it. */
static const void *who(void) { return t_sched && t_sched->cur != &t_sched->first ? (const void *)t_sched->cur : &t_me; }

/* With the shard's lock: where the ring of those hangs, or belongs. However many wait for the same, nobody goes past them:
 * each one lies on another stack, and a thousand steps from one to the next take 0.1 ms. */
static parked **ring_at(shard *h, const void *at, int32_t what) {
  parked **r = &h->first[((((uintptr_t)at >> 4) * 0x9E3779B97F4A7C15u >> 52) + (unsigned)what) & (QUEUES - 1)];
  while (*r && ((*r)->at != at || (*r)->what != what)) {
    r = &(*r)->beside;
    PASSED();
  }
  return r;
}
static void ring_drop(parked **r, parked *p) {
  atomic_fetch_sub(&g_parked, 1);
  if (p->next == p) { *r = p->beside; return; }
  p->before->next = p->next;
  p->next->before = p->before;
  if (*r != p) return;
  p->next->beside = p->beside;
  *r = p->next;
}
static void park_on(shard *h, parked *p, const void *at, int32_t what) { /* with the shard's lock */
  parked **r = ring_at(h, at, what), *first = *r;
  *p = (parked){.next = p, .before = p, .at = at, .f = t_sched ? t_sched->cur : NULL, .what = what, .fd = -1};
  if (first) {
    p->next = first;
    p->before = first->before;
    first->before = first->before->next = p;
  } else *r = p;
  atomic_fetch_add(&g_parked, 1);
}
/* Whether somebody woke it: then it has to use that, or tell the next one. */
static int park_off(shard *h, parked *p) {
  pthread_mutex_lock(&h->mu);
  int32_t woken = p->woken;
  if (!woken) ring_drop(ring_at(h, p->at, p->what), p);
  pthread_mutex_unlock(&h->mu);
  if (woken && p->f) sched_posted(t_sched, p->f); /* nothing of this wait may reach the next one */
  return woken;
}
/* The one that waits longest, or all of them. The poke is under the lock, so that the thread is still there. */
static int wake_from(shard *h, const void *at, int32_t what, int all) { /* 0: there was none */
  parked **r = ring_at(h, at, what), *p = *r;
  for (int more = p != NULL; more;) {
    parked *next = p->next;
    more = all && next != p;
    ring_drop(r, p);
    p->woken = 1;
    if (p->f) fiber_wake(p->f);
    else poke(p->fd);
    p = next;
  }
  return p != NULL;
}
static void wake_first(const void *at, int32_t what, int all) {
  shard *h = shard_of(at);
  pthread_mutex_lock(&h->mu);
  wake_from(h, at, what, all);
  pthread_mutex_unlock(&h->mu);
}
/* Inline, like all that a program without such tasks goes through: it pays for these looks. */
#define QUICK static inline __attribute__((always_inline)) /* pionc builds with -Os, which inlines little */
QUICK void wake_parked(const void *at, int32_t what, int all) {
  if (atomic_load(&g_parked)) wake_first(at, what, all);
}

/* ---- Channels ----
 * `io.take` and `io.put` say with `pion_aio_doze`, right before they ask the channel, that this one wait may end when their
 * task is canceled. It then answers as if the time were over, and they look why. */
static _Thread_local task *t_soft; /* that task, until the call right behind */
static task *soft_task(void) {
  task *t = t_soft;
  t_soft = NULL; /* others may run on this thread before the wait is over */
  return t;
}
static int soft_over(task *t) { return atomic_load(&t->cancel) == 1 || atomic_load(&t->io->closing); }
static int32_t soft_ask(void *ch, int32_t what, int64_t *out, int64_t v) {
  return what == TO_RECV ? __real_pion_chan_recv_timeout(ch, 0, out) : __real_pion_chan_try_send(ch, v);
}
static int32_t soft_call(task *t, void *ch, int32_t what, int64_t *out, int64_t v) {
  shard *h = shard_of(ch);
  for (;;) {
    int32_t r = soft_ask(ch, what, out, v);
    if (r < 0) {
      parked p;
      int fd = t_sched ? -1 : wake_fd_of(t);
      gap(0);
      pthread_mutex_lock(&h->mu);
      park_on(h, &p, ch, what);
      p.fd = fd;
      pthread_mutex_unlock(&h->mu);
      r = soft_ask(ch, what, out, v);
      gap(1);
      int over = 0;
      if (r < 0 && !(over = soft_over(t))) {
        struct pollfd wake = {.fd = fd, .events = POLLIN};
        if (t_sched) fiber_sleep(FOREVER);
        else if (poll(&wake, 1, fd < 0 ? 20 : -1) > 0) drain(fd); /* no descriptor left: it looks now and then */
        over = soft_over(t);
      }
      if (park_off(h, &p) && (r >= 0 || over)) wake_parked(ch, what, 0); /* the next one may use it */
      if (r < 0 && over) return r;
      if (r < 0) continue;
    }
    if (r > 0) wake_parked(ch, what == TO_RECV ? TO_SEND : TO_RECV, 0);
    return r;
  }
}
int32_t __wrap_pion_chan_send(void *ch, int64_t v) {
  if (!t_sched) {
    int32_t r = __real_pion_chan_send(ch, v);
    wake_parked(ch, TO_RECV, 0);
    return r;
  }
  shard *h = shard_of(ch);
  for (;;) {
    int32_t r = __real_pion_chan_try_send(ch, v);
    if (r < 0) {
      parked p;
      gap(0);
      pthread_mutex_lock(&h->mu);
      park_on(h, &p, ch, TO_SEND);
      pthread_mutex_unlock(&h->mu);
      r = __real_pion_chan_try_send(ch, v); /* room that came before the others could see it wait */
      gap(1);
      if (r < 0) fiber_park(t_sched);
      if (park_off(h, &p) && r >= 0) wake_parked(ch, TO_SEND, 0);
      if (r < 0) continue;
    }
    wake_parked(ch, TO_RECV, 0);
    return r;
  }
}
int32_t __wrap_pion_chan_try_send(void *ch, int64_t v) {
  if (t_soft) return soft_call(soft_task(), ch, TO_SEND, NULL, v);
  int32_t r = __real_pion_chan_try_send(ch, v);
  if (r > 0) wake_parked(ch, TO_RECV, 0);
  else if (r < 0 && t_sched) fiber_turn(); /* it may be asked again and again */
  return r;
}
static int32_t chan_recv(void *ch, int64_t ms, int64_t *out) {
  shard *h = shard_of(ch);
  int64_t deadline = ms < 0 ? FOREVER : now_ns() + (ms > INT64_MAX / 2000000 ? INT64_MAX / 2 : ms * 1000000);
  fiber *me = t_sched->cur;
  for (;;) {
    int32_t r = __real_pion_chan_recv_timeout(ch, 0, out);
    if (r < 0) {
      if (deadline != FOREVER && now_ns() >= deadline) return r;
      parked p;
      gap(0);
      pthread_mutex_lock(&h->mu);
      park_on(h, &p, ch, TO_RECV);
      pthread_mutex_unlock(&h->mu);
      r = __real_pion_chan_recv_timeout(ch, 0, out);
      gap(1);
      if (r < 0 && deadline == FOREVER) fiber_park(t_sched);
      else if (r < 0) {
        me->firm = 1; /* here a cancel wakes nobody, as with a thread */
        fiber_sleep(deadline);
        me->firm = 0;
      }
      if (park_off(h, &p) && r >= 0) wake_parked(ch, TO_RECV, 0);
      if (r < 0) continue;
    }
    if (r > 0) wake_parked(ch, TO_SEND, 0);
    return r;
  }
}
int32_t __wrap_pion_chan_recv_timeout(void *ch, int64_t ms, int64_t *out) {
  if (t_soft) return soft_call(soft_task(), ch, TO_RECV, out, 0);
  if (t_sched && ms > 0) return chan_recv(ch, ms, out);
  int32_t r = __real_pion_chan_recv_timeout(ch, ms, out);
  if (r > 0) wake_parked(ch, TO_SEND, 0);
  else if (r < 0 && t_sched) fiber_turn();
  return r;
}
int32_t __wrap_pion_chan_recv(void *ch, int64_t *out) {
  if (t_sched) return chan_recv(ch, -1, out);
  int32_t r = __real_pion_chan_recv(ch, out);
  if (r > 0) wake_parked(ch, TO_SEND, 0);
  return r;
}
int32_t __wrap_pion_chan_try_drain(void *ch, void *into, int64_t max) {
  int32_t r = __real_pion_chan_try_drain(ch, into, max);
  if (r > 0) wake_parked(ch, TO_SEND, 1);
  else if (r == 0 && t_sched) fiber_turn();
  return r;
}
void __wrap_pion_chan_close(void *ch) {
  __real_pion_chan_close(ch);
  wake_parked(ch, TO_RECV, 1);
  wake_parked(ch, TO_SEND, 1);
}

/* ---- Clients ----
 * `s->asked`, under the shard's lock: a task asks the system for all that wait at this listener. It hands that on. */
static int32_t turn_wait(slot *s, task *t, int64_t deadline) { /* 0: it is this one now */
  shard *h = shard_of(s);
  for (;;) {
    parked p;
    pthread_mutex_lock(&h->mu);
    int free = !s->asked;
    s->asked = 1;
    if (!free) park_on(h, &p, s, TO_ACCEPT);
    pthread_mutex_unlock(&h->mu);
    if (free) return 0;
    gap(1);
    int32_t e = fiber_why(0, s, NULL, t, deadline);
    if (!e) fiber_sleep(deadline);
    if (park_off(h, &p)) {
      if (!e) return 0;
      turn_over(s);
    }
    if (e || (e = fiber_why(0, s, NULL, t, deadline))) return e;
  }
}
static void turn_over(slot *s) {
  shard *h = shard_of(s);
  pthread_mutex_lock(&h->mu);
  s->asked = (uint8_t)wake_from(h, s, TO_ACCEPT, 0);
  pthread_mutex_unlock(&h->mu);
}

/* ---- Mutexes ----
 * The runtime knows threads only: to it, two tasks of one thread are the same owner. So who has one is written down here,
 * before the real one is asked, by every thread, from when the first Io with such tasks is opened: one that a thread got
 * earlier still, and keeps, holds up the whole thread of a task that wants it (`stall_watch` says so). */
static owned *owned_find(shard *h, const void *at, const void *by, int same) {
  for (owned *x = h->owned; x; x = x->next)
    if (x->at == at && (x->by == by) == same) return x;
  return NULL;
}
static void owned_add(shard *h, const void *at, const void *by) {
  owned *x = h->spare;
  if (x) h->spare = x->next;
  else if (!(x = malloc(sizeof *x))) { fprintf(stderr, "aio: out of memory\n"); abort(); }
  *x = (owned){.next = h->owned, .at = at, .by = by};
  h->owned = x;
  atomic_fetch_add(&g_owned, 1);
}
static int owned_take(const void *at, const void *by) {
  shard *h = shard_of(at);
  int had = 0;
  pthread_mutex_lock(&h->mu);
  for (owned **x = &h->owned; *x; x = &(*x)->next)
    if ((*x)->at == at && (*x)->by == by) {
      owned *gone = *x;
      *x = gone->next;
      gone->next = h->spare;
      h->spare = gone;
      atomic_fetch_sub(&g_owned, 1);
      had = 1;
      break;
    }
  pthread_mutex_unlock(&h->mu);
  return had;
}
#ifdef PION_AIO_TESTING
int32_t pion_aio_test_owned(void);
int32_t pion_aio_test_owned(void) { return atomic_load(&g_owned); }
#endif
QUICK int owned_drop(const void *at, const void *by) { return atomic_load(&g_owned) && owned_take(at, by); }
static int owned_by(const void *at, const void *by) {
  shard *h = shard_of(at);
  pthread_mutex_lock(&h->mu);
  int r = owned_find(h, at, by, 1) != NULL;
  pthread_mutex_unlock(&h->mu);
  return r;
}
/* Afterwards this is written down as the one that has it, or is next. */
static void mutex_claim(void *m) {
  shard *h = shard_of(m);
  const void *me = who();
  for (;;) {
    parked p;
    pthread_mutex_lock(&h->mu);
    if (!t_sched || owned_find(h, m, me, 1) || !owned_find(h, m, me, 0)) {
      if (!owned_find(h, m, me, 1)) owned_add(h, m, me); /* else the real one says what is wrong */
      pthread_mutex_unlock(&h->mu);
      return;
    }
    park_on(h, &p, m, TO_LOCK);
    pthread_mutex_unlock(&h->mu);
    fiber_park(t_sched);
    park_off(h, &p);
  }
}
QUICK void mutex_left(void *m) {
  if (atomic_load(&g_owned) && owned_take(m, who())) wake_parked(m, TO_LOCK, 0);
}
int64_t __wrap_pion_mutex_lock(void *m) {
  if (atomic_load(&g_fiber_ios)) mutex_claim(m);
  return __real_pion_mutex_lock(m);
}
void __wrap_pion_mutex_unlock(void *m) {
  __real_pion_mutex_unlock(m);
  mutex_left(m);
}
void __wrap_pion_mutex_set_and_unlock(void *m, int64_t v) {
  __real_pion_mutex_set_and_unlock(m, v);
  mutex_left(m);
}
void __wrap_pion_mutex_set(void *m, int64_t v) {
  int brief = t_sched && !owned_by(m, who());
  if (brief) mutex_claim(m);
  __real_pion_mutex_set(m, v);
  if (brief) mutex_left(m);
}

/* ---- The end of a scope, sleeping ---- */
void __wrap_pion_scope_spawn(void *scope, void (*fn)(void *), void *env) {
  if (t_sched) {
    shard *h = shard_of(scope);
    pthread_mutex_lock(&h->mu);
    if (!owned_find(h, scope, NULL, 1)) owned_add(h, scope, NULL);
    pthread_mutex_unlock(&h->mu);
  }
  __real_pion_scope_spawn(scope, fn, env);
}
static int32_t end_scope(void *scope) { __real_pion_scope_end(scope); return 0; }
void __wrap_pion_scope_end(void *scope) {
  if (owned_drop(scope, NULL) && t_sched) fiber_aside(end_scope, scope); /* it joins threads, which may wait for a task here */
  else __real_pion_scope_end(scope);
}
void __wrap_pion_sleep_ms(void *w, int32_t ms) {
  (void)w;
  if (!t_sched) { /* as the runtime does it */
    struct timespec t = {ms / 1000, ms % 1000 * 1000000L};
    while (ms > 0 && nanosleep(&t, &t) && errno == EINTR) {}
    return;
  }
  fiber *me = t_sched->cur;
  int64_t end = now_ns() + (ms > 0 ? ms * INT64_C(1000000) : 0);
  if (ms <= 0) fiber_turn();
  me->firm = 1;
  while (now_ns() < end) fiber_sleep(end);
  me->firm = 0;
}
