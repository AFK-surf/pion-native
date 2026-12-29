/* What Pion itself waits with (`Mutex`, the end of a `scope`, `sleep`; for `Channel` see `pion_aio_chan.h`) when a task is
 * no thread. A part of `pion_aio.c`, behind `pion_aio_fiber.h`.
 *
 * The linker sends every call of a Pion program to these here (`--wrap`, see `pion.toml`; for macOS see `waits_lead`), so
 * neither the compiler nor the runtime knows of it. A thread that has no such tasks goes on to the real one. On one that
 * has, the real one is only asked what can be answered at once; if it cannot, the task stops and others go on. */
#define QUEUES 64 /* lists in each of `SHARED` */
enum { TO_LOCK, TO_ACCEPT };
typedef struct parked { /* on the stack of the one that waits */
  struct parked *next, *before; /* a ring of all that wait for the same: the first one's `before` is the last. A `next` of NULL: it is in none */
  struct parked *beside;        /* of the first one: the first one of the next ring */
  const void *at;
  fiber *f; /* NULL: a thread without tasks, which sleeps in `bed` */
  cv *bed;
  int32_t what, woken;
  /* Of one that waits for a lock, see "Who gets it next". */
  int32_t waved;  /* it counts in `wave` of `with` */
  sched *with;    /* the thread where it was called, until it is there: it counts in `called` of that one */
  int64_t near;   /* once it is called the lock is kept for it from everybody, for so many ns */
  int64_t called; /* when that was */
  int64_t nth;    /* they stand in this order */
  /* And of the first one, for all of them. */
  struct {
    int32_t sure;           /* the lock is kept for whoever gets it next */
    int64_t fair_at;        /* from when on it is, once somebody lets go of it */
    struct parked *comes;   /* the one that was called last, until it is there */
    struct parked *next;    /* nobody before this one has to be called, */
    struct parked *over;    /* but from this one on some that were passed over, see `is_passed` */
  } line;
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
  _Atomic int32_t waiting, sure; /* in this shard, for all its rings; so many locks are kept for somebody */
  int64_t nth;
} shard;
static shard g_shards[SHARED] = {[0 ... SHARED - 1] = {.mu = PTHREAD_MUTEX_INITIALIZER}};
static _Alignas(LINE_SIZE) parked *g_queues[SHARED][QUEUES]; /* apart from the locks: a `fork` takes all of these, and each page that it writes to is copied */
static _Atomic int32_t g_owned, g_sure; /* `sure` of all shards */

/* An older runtime can still run on threads. */
#if defined(__APPLE__) && !defined(PION_AIO_TESTING)
extern void *pion_mutex_new(int64_t, int32_t);
int32_t pion_mutex_try_lock(void *, int64_t *);
__attribute__((weak)) int32_t pion_mutex_try_lock(void *m, int64_t *v) { (void)m, (void)v; return -2; }
#else
extern int32_t pion_mutex_try_lock(void *, int64_t *) __attribute__((weak));
#endif
extern uint64_t pion_cur_tid(void);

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
/* Whoever has it is soon done. But when one thread hands a `Mutex` to another, both want it at the same moment: the one that let go of the `Mutex`, to see who is next, and
 * the one that got it, to leave the line. Whoever finds a `pthread_mutex_t` taken sleeps at once, and to be woken takes longer than all the rest of such a turn. So it is
 * tried for a moment first. */
static void shard_lock(shard *h) {
  for (int i = 0; (pthread_mutex_trylock)(&h->mu); i++) {
    if (i == 100) { (pthread_mutex_lock)(&h->mu); return; }
    for (int k = 0; k < 4; k++) relax();
  }
}
#if defined(PION_AIO_TESTING) && !defined(_WIN32)
#define shard_lock(h) (lock_in_order(&(h)->mu, "h->mu"), shard_lock(h))
#endif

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
/* A thread that is at something else for long goes on with the task that was called last. So whoever was called first would have to wait for all that are called later, and might never get
 * there. So all that are called for one lock while none of them is there are a wave, and nobody else of that thread is called for that lock until all of these are there. */
static void is_called(parked *p, sched *s) {
  uintptr_t of = 0;
  p->with = s;
  if (!atomic_fetch_add_explicit(&s->called, 1, memory_order_relaxed)) atomic_store_explicit(&s->called_at, now_ns(), memory_order_relaxed);
  if (atomic_compare_exchange_strong(&s->wave.of, &of, (uintptr_t)p->at)) s->wave.n = s->wave.shut = 0;
  else if (of != (uintptr_t)p->at || s->wave.shut) return; /* of another lock, for which this one does not count */
  s->wave.n++;
  p->waved = 1;
}
/* Whether this one has to wait for that. Not if it came in vain: it was of those, and its turn is next. */
static int is_passed(const parked *p) {
  if (!p->f || p->near) return 0;
  sched *s = atomic_load(&p->f->on);
  return atomic_load(&s->wave.of) == (uintptr_t)p->at && s->wave.shut;
}
static void is_there(parked *p) { /* whatever thread a task may go to has its `sched` for as long as that task is not over */
  sched *s = p->with;
  if (!s) return;
  if (atomic_fetch_sub_explicit(&s->called, 1, memory_order_relaxed) > 1) atomic_store_explicit(&s->called_at, now_ns(), memory_order_relaxed);
  p->with = NULL;
  if (!p->waved) return;
  p->waved = 0;
  s->wave.shut = 1;
  if (--s->wave.n) return;
  atomic_store(&s->wave.of, 0);
  parked *first = *ring_at(shard_of(p->at), p->at, p->what), *over = first->line.over;
  if (over && (!first->line.next || over->nth < first->line.next->nth)) first->line.next = over;
  first->line.over = NULL;
}
static void make_sure(shard *h, parked *first, int32_t yes) {
  if (first->line.sure == yes) return;
  first->line.sure = yes;
  atomic_fetch_add_explicit(&h->sure, yes ? 1 : -1, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_sure, yes ? 1 : -1, memory_order_relaxed);
}
static void ring_drop(parked **r, parked *p) {
  shard *h = shard_of(p->at);
  parked *first = *r, *next = p->next;
  atomic_fetch_sub_explicit(&h->waiting, 1, memory_order_acq_rel);
  p->next = NULL;
  if (next == p) { make_sure(h, p, 0); *r = p->beside; return; }
  p->before->next = next;
  next->before = p->before;
  if (first->line.next == p) first->line.next = next == first ? NULL : next;
  if (first->line.comes == p) first->line.comes = NULL;
  if (first != p) return;
  next->beside = p->beside;
  next->line = p->line;
  *r = next;
}
#ifdef PION_AIO_TESTING
/* What has to hold of those that wait for a lock whenever that of its shard is free: each was called, or will be, or was passed over for others that are not there yet. Else it waits for ever,
 * and mostly for nobody to see. `gone`: somebody let go of the lock just now, so one of them has to be on the way, and the lock is kept for no other one. */
static AWAY void line_known(const shard *h, const parked *first, int gone) {
  if (!first || first->what != TO_LOCK || atomic_load(&h->waiting) > 64) return; /* with more of them it takes too long */
  const parked *p = first, *comes = first->line.comes, *next = first->line.next, *over = first->line.over;
  int32_t there = 0, woken = 0, waved = 0, stray = 0, lost = 0;
  do {
    there += (p == comes) + (p == next) + (p == over);
    woken += p->woken;
    waved += p->waved;
    stray += p->waved && !p->with;
    lost += !p->woken && !(next && p->nth >= next->nth) && !(over && p->nth >= over->nth);
  } while ((p = p->next) != first);
  if (there == !!comes + !!next + !!over && !stray && !lost && (comes ? comes->woken : !gone) && (!over || waved)) return;
  fprintf(stderr, "aio: of the line for a lock %d of %d are there, %d were called, %d of a wave, %d of none that is on, and nobody will call %d%s%s%s%s\n", there, !!comes + !!next + !!over,
    woken, waved, stray, lost, comes ? comes->woken ? ", comes" : ", comes uncalled" : "", next ? ", next" : "", over ? ", over" : "", gone ? ", gone" : "");
  abort();
}
#else
#define line_known(h, first, gone) ((void)0)
#endif
#define FAIR_EACH 500000 /* ns, see "Who gets it next" */
#ifdef PION_AIO_TESTING
static _Atomic int64_t g_fair_each = FAIR_EACH, g_locks_seen; /* it is odd during a look */
static _Atomic int32_t g_looks_at_locks = 1;
void pion_aio_test_fair(int64_t each, int32_t looks);
void pion_aio_test_fair(int64_t each, int32_t looks) { /* `looks`: whether `stall_watch` does anything about locks. If not it is not at one either behind this */
  atomic_store(&g_fair_each, each);
  atomic_store(&g_looks_at_locks, looks);
  for (int64_t n = atomic_load(&g_locks_seen); !looks && n % 2 && atomic_load(&g_locks_seen) == n;) pause_us(20);
}
#define LOOKS_AT_LOCKS() atomic_load(&g_looks_at_locks)
#undef FAIR_EACH
#define FAIR_EACH atomic_load(&g_fair_each)
#else
#define LOOKS_AT_LOCKS() 1
#endif
static AWAY void park_on(shard *h, parked *p, const void *at, int32_t what, cv *bed) { /* with the shard's lock */
  parked **r = ring_at(h, at, what), *first = *r;
  *p = (parked){.next = p, .before = p, .at = at, .f = bed ? NULL : t_sched->cur, .bed = bed, .what = what, .nth = h->nth++};
  if (first) {
    if (!first->line.next) first->line.next = p;
    p->next = first;
    p->before = first->before;
    first->before = first->before->next = p;
  } else {
    if (what == TO_LOCK) p->line.fair_at = now_ns() + FAIR_EACH;
    p->line.next = p;
    *r = p;
  }
  atomic_fetch_add_explicit(&h->waiting, 1, memory_order_acq_rel);
}
#ifndef _WIN32
/* In the child of a `fork`: tasks of other threads wait no longer. One of them would be woken, use that for nothing, and all
 * behind it would sleep for ever. So the first one that is left at a lock looks for itself: whoever was on its way to that, or had let go
 * of it and was about to call somebody, may be gone, too. */
static void waits_forked(void) {
  if (t_sched) atomic_store(&t_sched->called, 0), atomic_store(&t_sched->wave.of, 0);
  for (int i = 0; i < SHARED; i++) {
    if (!atomic_load(&g_shards[i].waiting)) continue;
    for (int j = 0; j < QUEUES; j++) for (parked **r = &g_queues[i][j]; *r;) {
      int32_t n = 1, stay = 0;
      for (parked *p = (*r)->next; p != *r; p = p->next) n++;
      for (parked *p = *r, *next; n--; p = next) {
        next = p->next;
        if (!p->f || atomic_load(&p->f->on) != t_sched) { ring_drop(r, p); continue; }
        stay = 1;
        p->with = NULL; /* and nobody counts as called any more */
        p->waved = 0;
      }
      parked *p = *r;
      if (!stay) continue; /* that is the next one, if there is any */
      if (p->what == TO_LOCK) {
        if (!p->woken) fiber_resume(p->f);
        p->woken = 1;
        p->called = now_ns();
        p->line.comes = p;
        p->line.next = p->next != p ? p->next : NULL;
        p->line.over = NULL;
        line_known(&g_shards[i], p, 1);
      }
      r = &p->beside;
    }
  }
}
#endif
/* Whether somebody woke it: then it has to use that, or tell the next one. */
static AWAY int park_off(shard *h, parked *p) {
  shard_lock(h);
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
/* Inline, like all that a program without such tasks goes through: it pays for these looks. */
#define QUICK static inline __attribute__((always_inline)) /* pionc builds with -Os, which inlines little */

/* ---- Clients ----
 * `s->asked`, under the shard's lock: a task asks the system for all that wait at this listener. It hands that on. */
static int32_t turn_wait(slot *s, task *t, int64_t deadline) { /* 0: it is this one now */
  shard *h = shard_of(s);
  for (;;) {
    parked p;
    shard_lock(h);
    int free = !s->asked;
    s->asked = 1;
    if (!free) park_on(h, &p, s, TO_ACCEPT, NULL);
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
  shard_lock(h);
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
  shard_lock(h);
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
  shard_lock(h);
  owned *x = owned_find(h, m);
  int mine = x ? x->by == f : f == &t_sched->first;
  pthread_mutex_unlock(&h->mu);
  return mine;
}
QUICK int some_are_sure(void) { return __builtin_expect(atomic_load_explicit(&g_sure, memory_order_relaxed) != 0, 0); }
static AWAY int is_sure(const void *m) { return atomic_load_explicit(&shard_of(m)->sure, memory_order_relaxed) != 0; } /* this lock may be kept for somebody */
/* As a rule a lock is let go of sooner than whoever waits for it is asleep and called again. So it looks on for a while first, unless the lock is kept for
 * somebody. `s`: its thread's, or NULL. */
#ifndef LOOK_ON_NS
#define LOOK_ON_NS 20000
#endif
static int side_by_side(void);
static int lock_looks(void *m, int64_t *v, const sched *s) {
  int64_t end = now_ns() + LOOK_ON_NS;
  do {
    for (int i = 0; i < 8; i++) {
      for (int k = 0; k < 4; k++) relax();
      if (pion_mutex_try_lock(m, v) == 1) return 1;
    }
  } while (now_ns() < end && !(s && (atomic_load_explicit(&s->posted, memory_order_relaxed) || atomic_load_explicit(&s->told, memory_order_relaxed))));
  return 0;
}
static AWAY int thread_looks(void *m, int64_t *v) { return side_by_side() && !is_sure(m) && lock_looks(m, v, NULL); }
/* A task does so a little as with a Channel: only if there is no other task here and another thread can give the lock back.
 * Each time that came to nothing, let twice as many waits pass before trying again. */
static AWAY int mutex_looks(void *m, int64_t *v) {
  sched *s = t_sched; /* the last wait may have ended on a different thread */
  if (s->lock_pass && s->lock_pass--) return 0;
  if (!side_by_side() || is_sure(m) || can_go(s) || fresh_here(s) || atomic_load_explicit(&s->posted, memory_order_relaxed)) return 0;
  if (s->since) pace_of(s);
  int64_t from = now_ns();
  int got = lock_looks(m, v, s);
  if (got) s->lock_vain = 0;
  else s->lock_pass = s->lock_vain = s->lock_vain ? s->lock_vain < 1024 ? s->lock_vain * 2 : s->lock_vain : 1;
  looked_on(from);
  return got;
}
/* ---- Who gets it next ----
 * All who wait for a lock stand in line, tasks and threads without any (`thread_gets`), and each keeps its place until it has the lock. Whoever lets go of it calls the
 * next one. Until that one is there anybody may take the lock. Mostly that is who has just had it and wants it again: so nobody has to stop, and a lock that many want
 * does the most for them.
 *
 * But then the one that was called may find it taken each time, for as long as others come back sooner than it does. So once in `FAIR_EACH` the lock is kept for it
 * (`sure`): from the moment when somebody lets go of it until it is there whoever else wants it stands behind it, as if it had the lock already. It cannot be given the
 * lock itself, which to the runtime belongs to the thread or the `tid` that took it. And if it were kept each time every task would have to stop at each lock that others
 * want, too, however short it has it.
 *
 * What is kept for one that is not there is of no use to anybody. So whose turn at its thread comes later has it kept from the others of that thread alone (`gives_way`):
 * they are what it waits for, and whoever comes from elsewhere may have the lock meanwhile. It is kept from everybody (`near`) for one that is there at once, a thread
 * without tasks or a task whose thread has nothing else to do, and for one that came in vain, twice as long each time, or that could go on for ever.
 *
 * All the others wait for whoever has it next. So that one goes in front of what else its thread has to do, also when it took long the last time (`fiber.awaited`), and
 * where nobody goes in front any more at least behind the next turn of the line (`fiber_soon`).
 *
 * Still its thread may be at something else for long, and that may even wait for somebody who wants the lock, too. So nobody waits for it longer than `LOCK_COMES`: behind
 * that whoever lets go of the lock calls the one behind it as well, and so on (`line_calls`), and each of them has the lock as it comes.
 *
 * And nobody may let go of the lock any more for whom all these wait, or whoever did may not come to call one for long. So a thread without tasks looks for itself now and
 * then (`thread_gets`), and for the tasks `stall_watch` does what one does who lets go of it (`locks_seen`).
 *
 * `pion_aio_lock_model.py` goes through every order of all this. Before there are tasks there is no line (`g_in_line`), and a thread that has begun to wait by then does so
 * in the runtime's own, that once. */
#define LOCK_COMES 50000    /* ns: who was called is there by then, unless its thread is at something else for long */
#define LOCK_KEPT 1000000   /* for so long the lock is kept from everybody for one that is there at once. For any other one it is `LOCK_COMES`, after the first time in vain. Then twice as long each time, */
#define LOCK_MOST 128000000 /* until it is as long as that */
#define LOCK_STAYS 1000000  /* one that came late looks on for so long until it has it (`mutex_stays`) */
#define LOCK_LOOKS 50000    /* and a thread without tasks looks for itself after so long, then after twice as long (`thread_gets`) */
#ifdef PION_AIO_TESTING
enum { AT_COMES, AT_KEPT, AT_STAYS, AT_LOOKS, LOCK_TIMES };
static const int64_t lock_times[LOCK_TIMES] = {LOCK_COMES, LOCK_KEPT, LOCK_STAYS, LOCK_LOOKS};
static _Atomic int64_t g_lock_times[LOCK_TIMES] = {LOCK_COMES, LOCK_KEPT, LOCK_STAYS, LOCK_LOOKS};
void pion_aio_test_lock_times(int64_t comes, int64_t kept, int64_t stays, int64_t looks);
void pion_aio_test_lock_times(int64_t comes, int64_t kept, int64_t stays, int64_t looks) { /* below 0: as it is without a test */
  int64_t to[LOCK_TIMES] = {comes, kept, stays, looks};
  for (int i = 0; i < LOCK_TIMES; i++) atomic_store(&g_lock_times[i], to[i] < 0 ? lock_times[i] : to[i]);
}
#undef LOCK_COMES
#define LOCK_COMES atomic_load(&g_lock_times[AT_COMES])
#undef LOCK_KEPT
#define LOCK_KEPT atomic_load(&g_lock_times[AT_KEPT])
#undef LOCK_STAYS
#define LOCK_STAYS atomic_load(&g_lock_times[AT_STAYS])
#undef LOCK_LOOKS
#define LOCK_LOOKS atomic_load(&g_lock_times[AT_LOOKS])
#endif
/* With the shard's lock, as all of these. */
static const parked *next_one(const parked *first) { return first->line.comes ? first->line.comes : first->line.next; }
static int is_near(const parked *first, const parked *p, int64_t now) { return first->line.sure && now - p->called < p->near; }
/* The running task had a lock in this very turn, for which somebody waits, and others of its thread were called, which cannot come before it stops. `long_ago`: and they have waited for that
 * for `FAIR_EACH`, or somebody who wants the same lock again and again would have to stop each time. */
static AWAY int gives_way(int long_ago) {
  const sched *s = TASKS();
  return s && atomic_load_explicit(&s->called, memory_order_relaxed) > 0 && atomic_load_explicit(&s->let_go_in, memory_order_relaxed) == SWITCHES(s) &&
    (!long_ago || now_ns() - atomic_load_explicit(&s->called_at, memory_order_relaxed) >= FAIR_EACH);
}
/* Whether the lock is kept for somebody from whoever asks: `p`, whose turn is not before that one's, or, if that is NULL, one that does not stand in line. */
static AWAY int is_kept(const parked *first, const parked *p) {
  const parked *to = next_one(first);
  return to && to != p && (is_near(first, to, now_ns()) || gives_way(0));
}
/* This one was called and is not there: its thread is at something else for long, and as long as that is the same nobody else comes from there either. But who was
 * called at this very thread comes as soon as this task stops, and nobody else of it does before that. */
static int is_absent(const parked *first, const parked *p, int64_t now) {
  sched *s = p->f ? atomic_load(&p->f->on) : NULL;
  if (s) {
    if (s == t_sched) return 0;
    if (atomic_load_explicit(&s->late_at, memory_order_relaxed) == SWITCHES(s)) return 1;
  }
  if (now - p->called < LOCK_COMES || is_near(first, p, now)) return 0;
  if (s) atomic_store_explicit(&s->late_at, SWITCHES(s), memory_order_relaxed);
  return 1;
}
static io_t *lock_calls(parked *p, int64_t now) { /* what comes back is for `seats_told`, without the lock */
  io_t *call = NULL;
  p->woken = 1;
  p->called = now;
  if (!p->f) {
    if (!p->near) p->near = LOCK_KEPT;
    cv_one(p->bed);
    return NULL;
  }
  sched *s = p->f->on;
  int idle = s != t_sched && seems_idle(s), how = fiber_along(p->f, &call, 0);
  if (idle && how != ALONG && !p->near) p->near = LOCK_KEPT; /* else it goes on here, and only once this one stops */
  if (how == NOT_ALONG) {
    if (s == t_sched) fiber_soon(s, p->f);
    else fiber_post(s, p->f);
  } else if (how == TO_TELL) fiber_told(s);
  is_called(p, atomic_load(&p->f->on)); /* it may have come along to this thread */
  return call;
}
/* Calls the next one, unless the one that was called last will be there soon. */
static io_t *line_calls(parked *first, int64_t now) {
  io_t *call = NULL;
  for (int left = 64, steps = 1024; !call && left && steps-- && first->line.next && (!first->line.comes || is_absent(first, first->line.comes, now));) {
    parked *p = first->line.next;
    first->line.next = p->next != first ? p->next : NULL;
    if (p->woken) continue; /* it is on its way, too */
    if (is_passed(p)) { if (!first->line.over) first->line.over = p; continue; }
    left--;
    first->line.comes = p;
    call = lock_calls(p, now); /* it came along to this thread, and another one may take it from here: then it is not called any more, but on its way */
  }
  if (!first->line.comes && first->woken) first->line.comes = first; /* all were called, and are on their way */
  return call;
}
static AWAY void next_called(shard *h, const void *m) { /* somebody has let go of it */
  CALL_HERE();
  io_t *call = NULL;
  shard_lock(h);
  INSIDE(1);
  parked *first = *ring_at(h, m, TO_LOCK);
  if (first) {
    int64_t now = now_ns();
    call = line_calls(first, now);
    if (!first->line.sure && now >= first->line.fair_at) { make_sure(h, first, 1); first->line.fair_at = now + FAIR_EACH; }
    if (t_sched) atomic_store_explicit(&t_sched->let_go_in, t_sched->switches, memory_order_relaxed);
    line_known(h, first, 1);
  }
  INSIDE(-1);
  pthread_mutex_unlock(&h->mu);
  seats_told(call);
}
/* Nobody was called, and nobody has the lock: whoever let go of it has not come to that yet. What was in a `Mutex` goes behind the unlock, but before the runtime is back here
 * (`__wrap_pion_mutex_set_and_unlock`), and may wait for whoever has the lock next. In a program of one thread all have the number 1, so that one would take the lock for its own. But there nobody
 * could go on meanwhile either. */
static int is_left(const parked *first) {
  void *m = (void *)(uintptr_t)first->at;
  if (pion_cur_tid() == 1 || pion_mutex_try_lock(m, NULL) != 1) return 0;
  __real_pion_mutex_unlock(m);
  return 1;
}
/* By `stall_watch`, at each look. */
static void locks_seen(void) {
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_locks_seen, 1);
#endif
  for (int i = 0; LOOKS_AT_LOCKS() && i < SHARED; i++) {
    shard *h = &g_shards[i];
    if (!atomic_load(&h->waiting)) continue;
    shard_lock(h);
    INSIDE(1);
    int64_t now = now_ns();
    for (int j = 0; j < QUEUES; j++) for (parked *first = g_queues[i][j]; first; first = first->beside)
      if (first->what == TO_LOCK && (first->line.comes || is_left(first))) {
        line_calls(first, now); /* and nobody of this thread's */
        line_known(h, first, 1);
      }
    INSIDE(-1);
    pthread_mutex_unlock(&h->mu);
  }
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_locks_seen, 1);
#endif
}
QUICK int some_called(const sched *s) { return __builtin_expect(s && atomic_load_explicit(&s->called, memory_order_relaxed) > 0, 0); }
/* As `pion_mutex_try_lock`, but 0 too while the lock is kept for somebody. Only the runtime knows whether the caller has it already, so that is asked first. */
static AWAY int32_t mutex_asks(void *m, int64_t *v) {
  if (!is_sure(m) && !gives_way(1)) return pion_mutex_try_lock(m, v);
  shard *h = shard_of(m);
  shard_lock(h);
  const parked *first = *ring_at(h, m, TO_LOCK);
  int32_t got = pion_mutex_try_lock(m, v);
  if (got == 1 && first && is_kept(first, NULL)) {
    __real_pion_mutex_unlock(m);
    got = 0;
  }
  pthread_mutex_unlock(&h->mu);
  return got;
}
#ifdef PION_AIO_TESTING
int64_t pion_aio_test_locks_seen(void); /* so often `stall_watch` has looked at them */
int64_t pion_aio_test_locks_seen(void) { return atomic_load(&g_locks_seen) / 2; }
int32_t pion_aio_test_kept(void); /* so many locks are kept for somebody */
int32_t pion_aio_test_kept(void) { return atomic_load(&g_sure); }
/* So many are in the ring of this lock. `called`: and so many of these were. `sure`: it is kept for whose turn it is, from the tasks of its thread (1) or from all (2). */
int32_t pion_aio_test_lock_line(void *m, int32_t *called, int32_t *sure);
int32_t pion_aio_test_lock_line(void *m, int32_t *called, int32_t *sure) {
  shard *h = shard_of(m);
  int32_t n = 0, woken = 0;
  shard_lock(h);
  const parked *first = *ring_at(h, m, TO_LOCK), *p = first;
  if (first) do n++, woken += p->woken; while ((p = p->next) != first);
  if (called) *called = woken;
  if (sure) *sure = !first || !first->line.sure ? 0 : 1 + (next_one(first) && next_one(first)->near != 0);
  pthread_mutex_unlock(&h->mu);
  return n;
}
void pion_aio_test_with_shard(void *m, void (*f)(void)); /* `f` runs with what guards the line for this lock */
void pion_aio_test_with_shard(void *m, void (*f)(void)) {
  shard *h = shard_of(m);
  shard_lock(h);
  f();
  pthread_mutex_unlock(&h->mu);
}
/* As if somebody had let go of it just now, and another one had it before anybody else could. What comes back: for so many ns it is kept from everybody for whose turn it is then. */
int64_t pion_aio_test_lock_in_vain(void *m);
int64_t pion_aio_test_lock_in_vain(void *m) {
  shard *h = shard_of(m);
  next_called(h, m);
  for (;; pause_us(20)) {
    shard_lock(h);
    const parked *first = *ring_at(h, m, TO_LOCK);
    int64_t near = first->woken ? -1 : first->near;
    pthread_mutex_unlock(&h->mu);
    if (near >= 0) return near;
  }
}
#endif
QUICK int32_t mutex_try(void *m, int64_t *v) { return some_are_sure() || some_called(TASKS()) ? mutex_asks(m, v) : pion_mutex_try_lock(m, v); }
static void lock_served(shard *h, parked *p) {
  is_there(p);
  parked **r = ring_at(h, p->at, TO_LOCK);
  const parked *to = next_one(*r);
  if (!to || p->nth <= to->nth) make_sure(h, *r, 0);
  ring_drop(r, p);
  line_known(h, *r, 0);
  p->at = NULL;
}
/* With the shard's lock. 1: `p` has it, and is in no ring. Else it is, and has to wait until it is `woken`. */
static int mutex_has(shard *h, parked *p, cv *bed, void *m, int64_t *v) {
  if (!p->at) park_on(h, p, m, TO_LOCK, bed);
  parked *first = *ring_at(h, m, TO_LOCK);
  is_there(p);
  if (p->woken) { /* somebody else has it: so it is to be called before all that came later */
    p->near = !p->near ? LOCK_COMES : p->near < LOCK_MOST ? 2 * p->near : p->near;
    p->woken = 0;
    if (first->line.comes && p->nth <= first->line.comes->nth) first->line.comes = NULL;
    if (!first->line.next || p->nth < first->line.next->nth) first->line.next = p;
  }
  /* A busy result by itself gives no ordering. Try again behind the count that `mutex_left` looks at. */
  if (is_kept(first, p) || pion_mutex_try_lock(m, v) != 1) {
    line_known(h, first, 0);
    return 0;
  }
  lock_served(h, p);
  return 1;
}
static AWAY void park_over(parked *p) { /* by one that got it by itself, or waits another way from here on. Whoever waits behind it is called once it lets go of the lock */
  if (!p->at) return;
  shard *h = shard_of(p->at);
  shard_lock(h);
  lock_served(h, p);
  pthread_mutex_unlock(&h->mu);
}
static void lock_waits(void);
/* A thread without tasks, or a task that went on without the others of its thread. 0: it has it already, or there have been no tasks yet. So that is for the runtime. */
static AWAY int thread_gets(void *m, int64_t *v) {
  int32_t got = mutex_try(m, v);
  if (got || !atomic_load_explicit(&g_in_line, memory_order_acquire)) return got == 1;
  if (thread_looks(m, v)) return 1;
  lock_waits();
  shard *h = shard_of(m);
  parked p = {0};
  cv bed;
  int has;
  cv_init(&bed);
  do {
    shard_lock(h);
    has = mutex_has(h, &p, &bed, m, v);
    /* Nobody may let go of the lock any more, so that nobody calls this one. So it looks for itself now and then, ever more seldom. */
    for (int64_t looks = LOCK_LOOKS; !has && !p.woken; looks *= 2) {
      cv_wait_ns(&bed, &h->mu, looks);
      if (!p.woken) has = mutex_has(h, &p, &bed, m, v);
    }
    pthread_mutex_unlock(&h->mu);
  } while (!has && !thread_looks(m, v));
  park_over(&p);
  cv_destroy(&bed);
  return 1;
}
static AWAY int64_t thread_waits(void *m) {
  int64_t v;
  return thread_gets(m, &v) ? v : __real_pion_mutex_lock(m);
}
/* Whether anybody has ever stood in line for a `Mutex`: until then whoever lets go of one has nobody to look for, and pays for one plain look.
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
void pion_aio_test_no_line(void); /* as if there had been no tasks yet, and nobody had waited for a lock */
void pion_aio_test_no_line(void) {
  atomic_store(&g_in_line, 0);
  if (HALTS) atomic_store(&g_lock_waits, 0);
}
#endif
/* The task was called, came late, and somebody else has the lock now. There is more to do at this thread, so it might be as late the next time. So the lock is kept for it, and it
 * looks on until it has it, for a while. */
static AWAY int mutex_stays(shard *h, parked *p, void *m, int64_t *v) {
  const sched *s = t_sched;
  if (!side_by_side() || !(can_go(s) || fresh_here(s))) return 0;
#ifdef HELD
  if (s->nstays) return 0; /* one of the others here may have it */
#endif
  int64_t now = now_ns();
  if (now - p->called < LOCK_COMES) return 0;
  shard_lock(h);
  parked *first = *ring_at(h, m, TO_LOCK);
  const parked *to = next_one(first); /* or one before it that came in vain, too: whoever lets go of the lock calls that one, and must not find this one here in its place */
  int next = !to || p->nth <= to->nth;
  if (next) {
    if (p->near < LOCK_STAYS) p->near = LOCK_STAYS;
    p->called = now;
    first->line.comes = p;
    make_sure(h, first, 1);
    line_known(h, first, 0);
  }
  pthread_mutex_unlock(&h->mu);
  if (!next) return 0;
  int32_t got;
  for (int64_t end = now + LOCK_STAYS; !(got = pion_mutex_try_lock(m, v)) && now_ns() < end;) for (int k = 0; k < 16; k++) relax();
  return got == 1;
}
static AWAY int mutex_wait(void *m, fiber *f, int64_t *v) { /* 0: it goes on without the others of its thread, and does not have it */
  shard *h = shard_of(m);
  parked p = {0};
  int has;
  f->awaited = 1;
  for (;; fiber_wait(f, 0)) { /* only who is `woken` goes on behind that, and once */
    has = 0;
#ifdef HELD
    if (is_bound(atomic_load(&f->on)) && !gives_to_wait()) break; /* it has another one, or a batch */
#endif
    if (f->as && (has = mutex_looks(m, v))) break;
    if (p.woken && (has = mutex_stays(h, &p, m, v))) break;
    gap(0);
    shard_lock(h);
    has = mutex_has(h, &p, NULL, m, v);
    pthread_mutex_unlock(&h->mu);
    if (has) break;
  }
  f->awaited = 0;
  park_over(&p);
  return has;
}
/* `got`: what the runtime said. 0: the task has it already, and the runtime reports that. Behind this it may be at another thread. */
static AWAY int mutex_gets(void *m, int32_t got, int64_t *v) {
  sched *s = t_sched;
  if (got < 0 && mutex_ours(m, runs_here(s))) return 0;
  int64_t was;
  if (s && in_release()) { /* the real one knows of no line: whoever this lock is kept for may be a task of this thread */
    if (got < 0) say_last("aio: a C function that is called as an object is let go of waits for a lock, but another task of this thread has it and cannot go on before that\n");
    waits_whole();
    was = __real_pion_mutex_lock(m);
    waited_whole();
  } else {
    lock_waits();
    if (s && mutex_wait(m, s->cur, v)) return 1;
    was = thread_waits(m); /* it has the thread for itself */
  }
  if (v) *v = was;
  return 1;
}
static AWAY int mutex_busy(void *m, int32_t got, int64_t *v) {
  CALL(WAITS);
  return mutex_gets(m, got, v);
}
QUICK int mutex_get(void *m, int64_t *v) { /* 0: the task has it already, and the runtime reports that */
  int32_t got = mutex_try(m, v);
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
  shard_lock(h);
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
  int32_t got = mutex_try(m, &v);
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
  if (!f) return HAS_TASKS() ? mutex_any(m) : atomic_load_explicit(&g_in_line, memory_order_relaxed) ? thread_waits(m) : __real_pion_mutex_lock(m);
  if (!f->as) return mutex_marked(m, f);
#ifdef HELD
  if (f->inside) return mutex_inside(m);
#endif
  int64_t v;
  if (some_are_sure() || some_called(atomic_load_explicit(&f->on, memory_order_relaxed)) || pion_mutex_try_lock(m, &v) != 1) return mutex_any(m);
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
  if (atomic_fetch_add_explicit(&h->waiting, 0, memory_order_acq_rel)) next_called(h, m);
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
  int tasks = HAS_TASKS();
  if (!tasks && !atomic_load_explicit(&g_in_line, memory_order_relaxed)) __real_pion_mutex_set(m, v);
  else if (tasks ? mutex_get(m, NULL) : thread_gets(m, NULL)) __real_pion_mutex_set_and_unlock(m, v); /* and no call in between, so it is at the same thread still */
  else {
    __real_pion_mutex_set(m, v); /* the caller keeps its lock */
    return;
  }
  mutex_left(m);
}

/* ---- The end of a scope, sleeping ---- */
void __wrap_pion_scope_spawn(void *scope, void (*fn)(void *), void *env) {
  if (HAS_TASKS()) {
    shard *h = shard_of(scope);
    shard_lock(h);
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
