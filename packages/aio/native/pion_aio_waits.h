/* What Pion itself waits with (`Mutex`, the end of a `scope`, `sleep`; for `Channel` see `pion_aio_chan.h`) when a task is
 * no thread. A part of `pion_aio.c`, behind `pion_aio_fiber.h`.
 *
 * The linker sends every call of a Pion program to these here (`--wrap`, see `pion.toml`; for macOS see `waits_lead`), so
 * neither the compiler nor the runtime knows of it. A thread that has no such tasks goes on to the real one. On one that
 * has, the real one is only asked what can be answered at once; if it cannot, the task stops and others go on. */
#define QUEUES 64 /* lists in each of `SHARED` */
enum { TO_LOCK, TO_ACCEPT };
typedef struct parked { /* on the stack of the one that waits */
  struct parked *next, *before; /* a ring of all that wait for the same: the first one's `before` is the last */
  struct parked *beside;        /* of the first one: the first one of the next ring */
  const void *at;
  fiber *f;
  int32_t what, woken;
} parked;
typedef struct owned { /* a `Mutex` that somebody has or is about to get, or a scope with threads */
  struct owned *next;
  const void *at, *by;
} owned;
#ifdef __APPLE__
#define LINE_SIZE 128
#else
#define LINE_SIZE 64
#endif
typedef struct {
  _Alignas(LINE_SIZE) pthread_mutex_t mu; /* a leaf, on a line of the cache of its own */
  owned *owned, *spare;
} shard;
static shard g_shards[SHARED] = {[0 ... SHARED - 1] = {.mu = PTHREAD_MUTEX_INITIALIZER}};
static _Alignas(LINE_SIZE) parked *g_queues[SHARED][QUEUES]; /* apart from the locks: a `fork` takes all of these, and each page that it writes to is copied */
static _Atomic int32_t g_parked, g_owned;
#ifdef _WIN32
#define t_me (*my_block())
#else
static _Thread_local char t_me;
#endif

/* A `Channel` is ours from its beginning to its end (`pion_aio_chan.h`): nobody asks the runtime's, and where the linker can
 * leave it out it is not in the program. */
#define CHANNELS(OWN) \
  OWN(void *, chan_new, int64_t, int32_t) \
  OWN(int32_t, chan_send, void *, int64_t) \
  OWN(int32_t, chan_try_send, void *, int64_t) \
  OWN(int32_t, chan_recv, void *, int64_t *) \
  OWN(int32_t, chan_recv_timeout, void *, int64_t, int64_t *) \
  OWN(int32_t, chan_try_drain, void *, void *, int64_t) \
  OWN(void, chan_close, void *)
#define OWN(type, name, ...) extern type __wrap_pion_##name(__VA_ARGS__);
CHANNELS(OWN)
#define WAITS(REAL) \
  REAL(int64_t, mutex_lock, void *) \
  REAL(void, mutex_set, void *, int64_t) \
  REAL(void, mutex_set_and_unlock, void *, int64_t) \
  REAL(void, mutex_unlock, void *) \
  REAL(void, scope_spawn, void *, void (*)(void *), void *) \
  REAL(void, scope_end, void *) \
  REAL(uint64_t, tl_get, uint32_t *, uint64_t (*)(void), int32_t)
#if !defined(__APPLE__) || defined(PION_AIO_TESTING)
/* Weak: each is there only with its own flag, and a program that lacks one gets no `Fibers`. A weak name brings no member of the
 * runtime's library into the program, so only those of `pion_rt.o` may be here, which is always in it. `pion_sleep_ms` is not.
 * What is asked for stays in the program, though, so one of the runtime's `Channel` stands for all seven: they are 3.5 KB. */
#define REAL(type, name, ...) extern type __real_pion_##name(__VA_ARGS__) __attribute__((weak));
#define FLAGS(REAL) WAITS(REAL) REAL(void *, chan_new, int64_t, int32_t)
FLAGS(REAL)
#define HAS(type, name, ...) && __real_pion_##name
#define ANY(type, name, ...) || __real_pion_##name
static int waits_linked(void) { return 1 FLAGS(HAS); }
static const char *waits_unlinked(void) {
  return 0 FLAGS(ANY) ? "this program was linked with only some of the `--wrap` flags of aio's `pion.toml`"
                      : "this program was linked without the `--wrap` flags of aio's `pion.toml`";
}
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
#define LED(type, name, ...) extern type pion_##name(__VA_ARGS__);
CHANNELS(LED)
extern void pion_sleep_ms(void *, int32_t);
extern void __wrap_pion_sleep_ms(void *, int32_t);
void pion_aio_waits_mark(void);
__attribute__((noinline)) void pion_aio_waits_mark(void) { __asm__ volatile(""); }
static int g_led;
static int waits_linked(void) { return g_led; }
static const char *waits_unlinked(void) { return "this program was linked without `-interposable`, or for a macOS before 12 without `-bind_at_load`"; }
static void lead_all(const struct mach_header_64 *image, const char *segment, const char *section) {
#define PAIR(type, name, ...) {(void *)pion_##name, (void *)__wrap_pion_##name},
  static void *const pairs[][2] = {WAITS(PAIR) CHANNELS(PAIR){(void *)pion_sleep_ms, (void *)__wrap_pion_sleep_ms}};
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
#ifdef __linux__
/* Where the processor keeps a second list of a thread's calls (its shadow stack), no other stack may be put in place of the thread's:
 * the first return on it ends the program. A thread has that from the one that began it, the first one from what began the program.
 * Neither of these does anything on a processor that knows nothing of it. */
static int stacks_forbidden(void) {
#ifdef __aarch64__
  register uint64_t off __asm__("x16") = 1;
  __asm__ volatile("hint #40" : "+r"(off)); /* `chkfeat x16` */
  return !off;
#else
  uint64_t at = 0;
  __asm__ volatile("rdsspq %0" : "+r"(at)); /* where that list is */
  return at != 0;
#endif
}
#endif
/* Why this program can have no such tasks, or "". */
static const char *waits_lack(void) {
#ifndef __APPLE__
  if (stacks_forbidden()) return "the processor checks for this program where its calls return to, so it can have no stacks of its own";
#endif
#ifdef _WIN32
  if (!g_win.open || !g_win.ask || !g_win.error || !g_win.wait || !g_win.call) return "this Windows is too old";
#endif
  return waits_linked() ? "" : waits_unlinked();
}

/* Waits until another task or thread wakes this one, or, with `soft`, a cancel; it may come back on another thread. */
static AWAY void fiber_wait(fiber *me, int soft) {
  me->g = t_group;
  me->roams = 2;
  if (soft) me->in_ring = ONLY_TIME;
  fiber_park(atomic_load(&me->on));
  me->roams = 0;
  atomic_store_explicit(&me->loose, 0, memory_order_relaxed); /* a wake may have come before it was `left` */
}
static shard *shard_of(const void *at) { return &g_shards[share_of(at)]; }
/* The stack a thread came with is the same one in a group and outside of it. */
static const void *who(void) { return t_sched && t_sched->cur != &t_sched->first ? (const void *)t_sched->cur : &t_me; }

/* With the shard's lock: where the ring of those hangs, or belongs. However many wait for the same, nobody goes past them:
 * each one lies on another stack, and a thousand steps from one to the next take 0.1 ms. */
static parked **ring_at(shard *h, const void *at, int32_t what) {
  parked **r = &g_queues[h - g_shards][((((uintptr_t)at >> 4) * 0x9E3779B97F4A7C15u >> 52) + (unsigned)what) & (QUEUES - 1)];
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
static AWAY void park_on(shard *h, parked *p, const void *at, int32_t what) { /* with the shard's lock */
  parked **r = ring_at(h, at, what), *first = *r;
  *p = (parked){.next = p, .before = p, .at = at, .f = t_sched->cur, .what = what};
  if (first) {
    p->next = first;
    p->before = first->before;
    first->before = first->before->next = p;
  } else *r = p;
  atomic_fetch_add(&g_parked, 1);
}
#ifndef _WIN32
/* In the child of a `fork`: tasks of other threads wait no longer. One of them would be woken, use that for nothing, and all
 * behind it would sleep for ever. */
static void waits_forked(void) {
  if (!atomic_load(&g_parked)) return;
  for (int i = 0; i < SHARED * QUEUES; i++)
    for (parked **r = &g_queues[i / QUEUES][i % QUEUES]; *r;) {
      int32_t n = 1, stay = 0;
      for (parked *p = (*r)->next; p != *r; p = p->next) n++;
      for (parked *p = *r, *next; n--; p = next) {
        next = p->next;
        if (atomic_load(&p->f->on) == t_sched) stay = 1;
        else ring_drop(r, p);
      }
      if (stay) r = &(*r)->beside; /* else the next one is here now */
    }
}
#endif
/* Whether somebody woke it: then it has to use that, or tell the next one. */
static AWAY int park_off(shard *h, parked *p) {
  pthread_mutex_lock(&h->mu);
  int32_t woken = p->woken;
  if (!woken) ring_drop(ring_at(h, p->at, p->what), p);
  pthread_mutex_unlock(&h->mu);
  if (woken && p->f) sched_posted(atomic_load(&p->f->on), p->f); /* nothing of this wait may reach the next one */
  return woken;
}
/* The one that waits longest. */
static int wake_from(shard *h, const void *at, int32_t what, io_t **call) { /* 0: there was none. `call`: for `seats_told`, without the lock */
  parked **r = ring_at(h, at, what), *p = *r;
  if (!p) return 0;
  ring_drop(r, p);
  p->woken = 1;
  *call = fiber_wake(p->f);
  return 1;
}
static AWAY void wake_first(const void *at, int32_t what) {
  shard *h = shard_of(at);
  io_t *call = NULL;
  pthread_mutex_lock(&h->mu);
  INSIDE(1);
  wake_from(h, at, what, &call);
  INSIDE(-1);
  pthread_mutex_unlock(&h->mu);
  seats_told(call);
}
/* Inline, like all that a program without such tasks goes through: it pays for these looks. */
#define QUICK static inline __attribute__((always_inline)) /* pionc builds with -Os, which inlines little */
QUICK void wake_parked(const void *at, int32_t what) {
  if (atomic_load(&g_parked)) wake_first(at, what);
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
  io_t *call = NULL;
  pthread_mutex_lock(&h->mu);
  INSIDE(1);
  s->asked = (uint8_t)wake_from(h, s, TO_ACCEPT, &call);
  INSIDE(-1);
  pthread_mutex_unlock(&h->mu);
  seats_told(call);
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
  else if (!(x = malloc(sizeof *x))) say_last("aio: out of memory\n");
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
/* Afterwards this is written down as the one that has it, or is next. It may be on another thread then. */
static AWAY void mutex_claim(void *m) {
  shard *h = shard_of(m);
  const void *me = who();
  fiber *f = t_sched ? t_sched->cur : NULL; /* asked once: it may come back on another thread */
  for (;;) {
    parked p;
    pthread_mutex_lock(&h->mu);
    if (!f || owned_find(h, m, me, 1) || !owned_find(h, m, me, 0)) {
      if (!owned_find(h, m, me, 1)) { /* else the real one says what is wrong */
        owned_add(h, m, me);
        if (f) f->stays++; /* the thread that locks it has to unlock it */
      }
      pthread_mutex_unlock(&h->mu);
      return;
    }
    park_on(h, &p, m, TO_LOCK);
    pthread_mutex_unlock(&h->mu);
    fiber_wait(f, 0);
    park_off(h, &p);
  }
}
QUICK void mutex_left(void *m) {
  if (!atomic_load(&g_owned) || !owned_take(m, who())) return;
  if (t_sched) t_sched->cur->stays--;
  wake_parked(m, TO_LOCK);
}
static AWAY void mutex_left_away(void *m) { mutex_left(m); } /* the same behind a wait */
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
  if (brief) mutex_left_away(m);
}

/* ---- `#thread_local` ---- A task that may change its thread has its own, see `pion_aio_move.h`. */
uint64_t __wrap_pion_tl_get(uint32_t *id, uint64_t (*init)(void), int32_t obj) {
  if (t_sched && t_sched->cur->as) return own_get(t_sched->cur, id, init, obj);
  return __real_pion_tl_get(id, init, obj);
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
#ifdef _WIN32
    if (ms > 0) Sleep((DWORD)ms);
#elif defined(__APPLE__) /* or rather as it means to, see `poll_until` */
    int64_t until = now_ns() + (ms > 0 ? ms * INT64_C(1000000) : 0);
    while (ms > 0 && poll_until(NULL, 0, until) < 0 && errno == EINTR) {}
#else
    struct timespec t = {ms / 1000, ms % 1000 * 1000000L};
    while (ms > 0 && nanosleep(&t, &t) && errno == EINTR) {}
#endif
    return;
  }
  fiber *me = t_sched->cur;
  int64_t end = now_ns() + (ms > 0 ? ms * INT64_C(1000000) : 0);
  if (ms <= 0) fiber_turn();
  me->firm = 1;
  while (now_ns() < end) fiber_sleep(end);
  me->firm = 0;
}
