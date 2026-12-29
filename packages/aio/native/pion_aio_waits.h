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
typedef struct owned { /* a task that shares a tid and holds a `Mutex`, or a scope with threads */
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
  _Atomic int32_t waiting;       /* in this shard, for all its rings */
} shard;
static shard g_shards[SHARED] = {[0 ... SHARED - 1] = {.mu = PTHREAD_MUTEX_INITIALIZER}};
static _Alignas(LINE_SIZE) parked *g_queues[SHARED][QUEUES]; /* apart from the locks: a `fork` takes all of these, and each page that it writes to is copied */
static _Atomic int32_t g_owned;

/* An older runtime can still run on threads. */
#if defined(__APPLE__) && !defined(PION_AIO_TESTING)
extern void *pion_mutex_new(int64_t, int32_t);
int32_t pion_mutex_try_lock(void *, int64_t *);
__attribute__((weak)) int32_t pion_mutex_try_lock(void *m, int64_t *v) { (void)m, (void)v; return -2; }
#else
extern int32_t pion_mutex_try_lock(void *, int64_t *) __attribute__((weak));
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
#ifdef _MSC_VER /* `pionc` leaves them out for a linker that does not know them */
#define KNOWN_BY ", which `lld-link` knows and `link.exe` does not"
#else
#define KNOWN_BY ""
#endif
static const char *waits_unlinked(void) {
  return 0 FLAGS(ANY) ? "this program was linked with only some of the `--wrap` flags of aio's `pion.toml`" KNOWN_BY
                      : "this program was linked without the `--wrap` flags of aio's `pion.toml`" KNOWN_BY;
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
/* With a static library on macOS even a weak import must have a definition. Try an empty lock
 * when asked for Fibers. Only the stub above can refuse it. */
static int can_try_mutex(void) {
#if defined(__APPLE__) && !defined(PION_AIO_TESTING)
  void *m = pion_mutex_new(0, 0);
  int ok = pion_mutex_try_lock(m, NULL) == 1;
  if (ok) __real_pion_mutex_unlock(m);
  pion_rc_dec(m);
  return ok;
#else
  return pion_mutex_try_lock != NULL;
#endif
}
/* Why this program can have no such tasks, or "". */
static const char *waits_lack(void) {
#ifndef __APPLE__
  if (stacks_forbidden()) return "the processor checks for this program where its calls return to, so it can have no stacks of its own";
#endif
#ifdef _WIN32
  if (!g_win.open || !g_win.ask || !g_win.error || !g_win.wait || !g_win.call) return "this Windows is too old";
#endif
  if (!waits_linked()) return waits_unlinked();
  return can_try_mutex() ? "" : "the Pion runtime has no pion_mutex_try_lock";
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
  atomic_fetch_sub_explicit(&shard_of(p->at)->waiting, 1, memory_order_acq_rel);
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
  atomic_fetch_add_explicit(&h->waiting, 1, memory_order_acq_rel);
}
#ifndef _WIN32
/* In the child of a `fork`: tasks of other threads wait no longer. One of them would be woken, use that for nothing, and all
 * behind it would sleep for ever. */
static void waits_forked(void) {
  for (int i = 0; i < SHARED; i++) {
    if (!atomic_load(&g_shards[i].waiting)) continue;
    for (int j = 0; j < QUEUES; j++) for (parked **r = &g_queues[i][j]; *r;) {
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
static AWAY void wake_first(shard *h, const void *at) {
  CALL_HERE();
  io_t *call = NULL;
  pthread_mutex_lock(&h->mu);
  INSIDE(1);
  wake_from(h, at, TO_LOCK, &call);
  INSIDE(-1);
  pthread_mutex_unlock(&h->mu);
  seats_told(call);
}
/* Inline, like all that a program without such tasks goes through: it pays for these looks. */
#define QUICK static inline __attribute__((always_inline)) /* pionc builds with -Os, which inlines little */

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

/* ---- Mutexes and scopes ---- */
static owned *owned_find(shard *h, const void *at) {
  for (owned *x = h->owned; x; x = x->next) if (x->at == at) return x;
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
/* A task with a tid of its own is the only one that can get -1 for its lock. With the thread's tid, a lock
 * without a mark belongs to the thread itself, even across a group or from before the first Io. `f` runs here. */
static int mutex_ours(const void *m, const fiber *f) {
  if (f->as) return 1;
  shard *h = shard_of(m);
  pthread_mutex_lock(&h->mu);
  owned *x = owned_find(h, m);
  int mine = x ? x->by == f : f == &t_sched->first;
  pthread_mutex_unlock(&h->mu);
  return mine;
}
/* A little as with a Channel: only if there is no other task here and another thread can give the lock back.
 * Each time that came to nothing, let twice as many waits pass before trying again. */
#ifndef LOOK_ON_NS
#define LOOK_ON_NS 20000
#endif
static int side_by_side(void);
static AWAY int mutex_looks(void *m, int64_t *v) {
  sched *s = t_sched; /* the last wait may have ended on a different thread */
  if (s->lock_pass && s->lock_pass--) return 0;
  if (!side_by_side() || can_go(s) || fresh_here(s) || atomic_load_explicit(&s->posted, memory_order_relaxed)) return 0;
  if (s->since) pace_of(s);
  int64_t from = now_ns(), end = from + LOOK_ON_NS;
  for (;;) {
    for (int i = 0; i < 8; i++) {
      for (int k = 0; k < 4; k++) relax();
      if (pion_mutex_try_lock(m, v) == 1) { s->lock_vain = 0; looked_on(from); return 1; }
    }
    if (now_ns() >= end || atomic_load_explicit(&s->posted, memory_order_relaxed) || atomic_load_explicit(&s->told, memory_order_relaxed)) break;
  }
  s->lock_pass = s->lock_vain = s->lock_vain ? s->lock_vain < 1024 ? s->lock_vain * 2 : s->lock_vain : 1;
  looked_on(from);
  return 0;
}
/* Whether a task has ever had to wait for a `Mutex`: until then whoever lets go of one has nobody to look for, and pays for one plain look.
 * The first one that waits says so, and has the system stop all other threads for a moment. So whoever let go of its lock before that and saw
 * nothing has let go for all to see, and the try in the line gets it; everybody else sees that there is something to look for. 1: that is not
 * over yet, so others do it too. Where the system cannot do that it is 2 from the beginning on (`HALTS`). */
#ifdef __APPLE__
static _Atomic int32_t g_lock_waits = 2;
#else
static _Atomic int32_t g_lock_waits;
static __attribute__((constructor)) void lock_waits_ask(void) { if (!HALTS) atomic_store(&g_lock_waits, 2); } /* behind `own_ask` */
#endif
static void lock_waits(void) {
  if (atomic_load_explicit(&g_lock_waits, memory_order_acquire) == 2) return;
  atomic_store(&g_lock_waits, 1);
  if (!all_halt()) say_last("aio: membarrier failed\n");
  atomic_store_explicit(&g_lock_waits, 2, memory_order_release);
}
#ifdef PION_AIO_TESTING
int32_t pion_aio_test_lock_waits(int32_t to) { return to < 0 ? atomic_load(&g_lock_waits) : atomic_exchange(&g_lock_waits, to); }
#endif
static AWAY int mutex_wait(void *m, fiber *f, int64_t *v) { /* 0: it goes on without the others of its thread, and does not have it */
  shard *h = shard_of(m);
  lock_waits();
  for (;;) {
#ifdef HELD
    if (is_bound(atomic_load(&f->on)) && !helm_give()) return 0; /* it has another one, or a batch */
#endif
    if (f->as && mutex_looks(m, v)) return 1;
    gap(0);
    parked p;
    pthread_mutex_lock(&h->mu);
    park_on(h, &p, m, TO_LOCK);
    /* A busy result by itself gives no ordering. Try again behind the count that `mutex_left` looks at. */
    if (pion_mutex_try_lock(m, v) == 1) {
      ring_drop(ring_at(h, m, TO_LOCK), &p);
      pthread_mutex_unlock(&h->mu);
      return 1;
    }
    pthread_mutex_unlock(&h->mu);
    fiber_wait(f, 0);
    park_off(h, &p);
    if (pion_mutex_try_lock(m, v) == 1) return 1;
  }
}
/* `got`: what the runtime said. 0: the task has it already, and the runtime reports that. Behind this it may be at another thread. */
static AWAY int mutex_gets(void *m, int32_t got, int64_t *v) {
  sched *s = t_sched;
  if (got < 0 && mutex_ours(m, runs_here(s))) return 0;
  const int whole = s && in_release();
  if (whole && got < 0) say_last("aio: a C function that is called as an object is let go of waits for a lock, but another task of this thread has it and cannot go on before that\n");
  if (s && !whole && mutex_wait(m, s->cur, v)) return 1;
  if (whole) waits_whole();
  int64_t was = __real_pion_mutex_lock(m); /* it has the thread for itself, or holds it up */
  if (whole) waited_whole();
  if (v) *v = was;
  return 1;
}
static AWAY int mutex_busy(void *m, int32_t got, int64_t *v) {
  CALL(WAITS);
  return mutex_gets(m, got, v);
}
QUICK int mutex_get(void *m, int64_t *v) { /* 0: the task has it already, and the runtime reports that */
  int32_t got = pion_mutex_try_lock(m, v);
  if (got < 0) { /* with a `tid` of its own that is so, and there is nothing to come in for */
    const fiber *f = runs_task();
    if (f && f->as) return 0;
  }
  return got == 1 || mutex_busy(m, got, v);
}
/* A task that counts as its thread, which it never leaves: to the runtime all of these are one owner. */
static AWAY int64_t mutex_marked(void *m, fiber *f) {
  int64_t v;
  if (!mutex_get(m, &v)) return __real_pion_mutex_lock(m);
  shard *h = shard_of(m);
  pthread_mutex_lock(&h->mu);
  owned_add(h, m, f);
  pthread_mutex_unlock(&h->mu);
  return v;
}
/* A lock counts for the task alone (`stays`). So with a tid of its own it comes in for none of this: when another thread has just taken the
 * others over, it may as well be bound where it is. Only one that has a group whose seat they took along must not (`fiber.inside`). */
#ifdef HELD
static AWAY int64_t mutex_inside(void *m) {
  CALL(BINDS);
  int64_t v;
  int32_t got = pion_mutex_try_lock(m, &v);
  if (got != 1 && !mutex_gets(m, got, &v)) return __real_pion_mutex_lock(m);
  runs_inside()->stays++;
  return v;
}
#endif
/* Whoever it is: the thread itself, a task that is over and lets go of what it had, or one that did not get it at once. */
static AWAY int64_t mutex_any(void *m) {
  fiber *f = runs_now();
  if (f && !f->as && f != &t_sched->first) return mutex_marked(m, f);
#ifdef HELD
  if (f && f->inside) return mutex_inside(m); /* what goes with it may open a group as well */
#endif
  int64_t v;
  if (!f || !mutex_get(m, &v)) return __real_pion_mutex_lock(m);
  if (f->as) f->stays++;
  return v;
}
/* Nearly all are tasks with a tid of their own that find it free. So these come first, and keep nothing in a register over a call. */
int64_t __wrap_pion_mutex_lock(void *m) {
  fiber *f = runs_task();
  if (!f) return HAS_TASKS() ? mutex_any(m) : __real_pion_mutex_lock(m);
  if (!f->as) return mutex_marked(m, f);
#ifdef HELD
  if (f->inside) return mutex_inside(m);
#endif
  int64_t v;
  if (pion_mutex_try_lock(m, &v) != 1) return mutex_any(m);
#ifdef HELD
  f = runs_task(); /* the same */
#endif
  f->stays++; /* the thread that locked it must unlock it */
  return v;
}
static AWAY void mutex_leaves(void *m) {
  fiber *f = runs_now();
  if (f && f->as) __atomic_store_n(&f->stays, f->stays - 1, __ATOMIC_RELAXED); /* `helm_seen` may read it just then */
  else if (f && f != &t_sched->first) owned_take(m, f);
}
QUICK void mutex_leaving(void *m) {
  fiber *f = runs_task();
  if (f && f->as) __atomic_store_n(&f->stays, f->stays - 1, __ATOMIC_RELAXED); /* here too */
  else if (f) owned_take(m, f);
  else if (HAS_TASKS()) mutex_leaves(m);
}
/* Even a thread that took the lock before any Io opened comes here. All changes to `waiting` read
 * and write it with acquire and release. If the wait joined first we go through the shard's lock.
 * If this add of zero came first, the next one to join sees the unlock when it tries again. With
 * a load here, both that and the try could see the old values and the task would sleep for ever. */
QUICK void mutex_left(void *m) {
  if (!atomic_load_explicit(&g_lock_waits, memory_order_relaxed)) return;
  shard *h = shard_of(m);
  if (atomic_fetch_add_explicit(&h->waiting, 0, memory_order_acq_rel)) wake_first(h, m);
}
void __wrap_pion_mutex_unlock(void *m) {
  mutex_leaving(m);
  __real_pion_mutex_unlock(m);
  mutex_left(m);
}
void __wrap_pion_mutex_set_and_unlock(void *m, int64_t v) {
  mutex_leaving(m);
  __real_pion_mutex_set_and_unlock(m, v);
  mutex_left(m);
}
void __wrap_pion_mutex_set(void *m, int64_t v) {
  if (!HAS_TASKS()) __real_pion_mutex_set(m, v);
  else {
    if (!mutex_get(m, NULL)) {
      __real_pion_mutex_set(m, v); /* the caller keeps its lock */
      return;
    }
    __real_pion_mutex_set_and_unlock(m, v); /* and no call in between, so it is at the same thread still */
  }
  mutex_left(m);
}

/* ---- The end of a scope, sleeping ---- */
void __wrap_pion_scope_spawn(void *scope, void (*fn)(void *), void *env) {
  if (HAS_TASKS()) {
    shard *h = shard_of(scope);
    pthread_mutex_lock(&h->mu);
    if (!owned_find(h, scope)) owned_add(h, scope, NULL);
    pthread_mutex_unlock(&h->mu);
  }
  __real_pion_scope_spawn(scope, fn, env);
}
static int32_t end_scope(void *scope) { __real_pion_scope_end(scope); return 0; }
static AWAY int scope_aside(void *scope) { /* it joins threads, which may wait for a task here. 0: there is none, or no thread for that, or it is in a release */
  CALL(WAITS);
  return t_sched && !in_release() && !fiber_aside_or(end_scope, scope, 1);
}
void __wrap_pion_scope_end(void *scope) {
  if (!owned_drop(scope, NULL) || !scope_aside(scope)) __real_pion_scope_end(scope);
}
static AWAY int task_sleeps(int32_t ms) { /* 0: this is none, or in the middle of a release */
  CALL(WAITS);
  const sched *s = t_sched;
  if (!s || in_release()) return 0;
  fiber *me = s->cur;
  int64_t end = now_ns() + (ms > 0 ? ms * INT64_C(1000000) : 0);
  if (ms <= 0) fiber_turn();
  me->firm = 1;
  while (now_ns() < end) fiber_sleep(end);
  me->firm = 0;
  return 1;
}
void __wrap_pion_sleep_ms(void *w, int32_t ms) {
  (void)w;
  if (task_sleeps(ms)) return;
  /* As the runtime does it. */
#ifdef _WIN32
  if (ms > 0) Sleep((DWORD)ms);
#elif defined(__APPLE__) /* or rather as it means to, see `poll_until` */
  int64_t until = now_ns() + (ms > 0 ? ms * INT64_C(1000000) : 0);
  while (ms > 0 && poll_until(NULL, 0, until) < 0 && errno == EINTR) {}
#else
  struct timespec t = {ms / 1000, ms % 1000 * 1000000L};
  while (ms > 0 && nanosleep(&t, &t) && errno == EINTR) {}
#endif
}
