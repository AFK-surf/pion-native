/* Pion's `Channel`, for tasks that are no threads and for threads alike. A part of `pion_aio.c`, behind `pion_aio_waits.h`.
 *
 * The linker sends all that the compiler calls on a channel to these here, `pion_chan_new` too, so the runtime never sees
 * one of ours, nor we one of its own (`known`). What they do is what `pion_rt.c` does; only how one waits is different.
 *
 * Who waits lies on its own stack, in one of two rings of the channel, and whoever brings what it waits for does the whole
 * deed for it: the value is written into its place, or taken out of it, before it is woken. So a call goes into the channel
 * once, and one that was woken not again. As long as only the tasks of one thread use it, that takes no lock (`enter`).
 *
 * Not everybody is woken at once. While one is on its way (`coming`), what comes next stays in the channel: it will go on
 * with that by itself, and a switch to somebody else for each value would cost more than all the rest. (Not where turns take
 * long or many stand in line, see `long_way`, nor for plain threads that have much to do with each value, see `slow_step`.) Once it runs it looks whether something was left for others, and then wakes the next (`arrive`).
 * Whatever ended its wait, it does so: else values would lie there and everybody sleep. That goes by the thread at which
 * each of them waits: one that is busy for long must not keep others from what they could do now. So the tasks of one thread
 * are a party, all plain threads are one, the parties are a ring, and whether there is anybody to wake is one look at two
 * words, however many wait. A word has bits for 61 threads with tasks; how it goes with more is told at `bare_at`. For what
 * somebody waits to send no thread has to run: so whoever comes to take something and finds nothing lets in the next one
 * that sends itself (`take_next`), and whoever looks does it for those that wait to take (`bring_in`). */
#ifdef __APPLE__
#include <dlfcn.h>
#include <os/lock.h>
#elif defined(__linux__)
#include <linux/futex.h>
#endif
#if defined(_WIN32) && defined(FIBERS)
#define NEAR_SCHED (*(sched **)near_word(MY_SCHED)) /* `t_sched`, once `is_far` has said no */
#else
#define is_far(word) 0 /* only there may a thread's own words be, see `pion_aio_win_fibers.h` */
#define NEAR_SCHED t_sched
#endif
enum { RECV, SEND };
enum { WAITING = -1 };
/* Whether the next wait at a thread had better look on (`look_on`): FROM_FAR if the last one ended by a wake from another thread, of one that goes on for long there. Whom a steady one
 * wakes had better sleep, since it comes along then, and so it is with a quick one whose turns take long. But a wait with a limit, or with a group open, comes along with nobody, and of
 * which kind the next one is only that one knows (IF_IT_STAYS, `stays_here`). ROBBED: others took something from this thread. */
enum { NOT_FAR, FROM_FAR, IF_IT_STAYS, ROBBED };
typedef struct waiter { /* on the stack of the one that waits */
  struct waiter *next, *before; /* a ring, its party: the first one's `before` is the last */
  struct waiter *right, *left;  /* of the first one of a party: those of the parties beside it, a ring too. Else NULL, but see `behind` */
  fiber *f;                     /* NULL: a thread */
  uint64_t party;               /* a bit */
  int64_t v;                    /* what it sends, or what it got */
  _Atomic int32_t got;          /* what the call returns, once that is known. Written last: from then on it may be gone */
  int32_t fd;                   /* of a thread that a cancel wakes too, else -1 */
  int32_t up;                   /* FROM_FAR or ROBBED: it still looks at `got` by itself (`look_on`), so nobody need call it. Under the lock */
  int32_t far;                  /* NOT_FAR, FROM_FAR or IF_IT_STAYS, for the next wait there: `wake_far` alone writes the last two */
  int32_t told;                 /* it has to look once it runs, see `arrive` */
#ifdef __APPLE__
  struct bed *bed;
#endif
  uint64_t comes; /* its bit in `coming` once it is woken: `party`, or 0 of the OTHERS */
} waiter;
#define CELLS 16 /* so many values lie in the channel itself */
/* Sleeps while `at` holds `is`, until it is called or `until`: it may also wake for nothing. */
#ifdef __APPLE__
/* Only from macOS 14.4 on is there a call for that. Found by name, since the program may be built with an older SDK, or run on
 * an older system. */
static struct {
  int (*wait)(void *at, uint64_t is, size_t size, uint32_t how, uint32_t clock, uint64_t ns); /* `os_sync_wait_on_address_with_timeout` */
  int (*call)(void *at, size_t size, uint32_t how);                                             /* `os_sync_wake_by_address_any` */
} g_mac;
static __attribute__((constructor)) void words_begin(void) {
  void *wait = dlsym(RTLD_DEFAULT, "os_sync_wait_on_address_with_timeout"), *call = dlsym(RTLD_DEFAULT, "os_sync_wake_by_address_any");
  if (!wait || !call) return;
  memcpy(&g_mac.wait, &wait, sizeof wait);
  memcpy(&g_mac.call, &call, sizeof call);
}
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_no_words;
int32_t pion_aio_test_words(int32_t on); /* 0: as before macOS 14.4. Whether there are any */
int32_t pion_aio_test_words(int32_t on) { atomic_store(&g_no_words, !on); return g_mac.call != NULL; }
#define HAS_WORDS() (g_mac.call && !atomic_load(&g_no_words))
#else
#define HAS_WORDS() (g_mac.call != NULL)
#endif
static void word_wait(_Atomic int32_t *at, int32_t is, int64_t until) {
  int64_t left = until == FOREVER ? INT64_MAX / 4 : until - now_ns(); /* that is 73 years */
  if (left > 0) g_mac.wait((void *)at, (uint32_t)is, sizeof is, 0, 32 /* `OS_CLOCK_MACH_ABSOLUTE_TIME` */, (uint64_t)left);
}
static void word_call(_Atomic int32_t *at) { g_mac.call((void *)at, sizeof *at, 0); }
#elif defined(_WIN32)
static void word_wait(_Atomic int32_t *at, int32_t is, int64_t until) { g_win.wait(at, &is, sizeof is, until == FOREVER ? INFINITE : ms_until(until)); }
static void word_call(_Atomic int32_t *at) { g_win.call(at); }
#else
static void word_wait(_Atomic int32_t *at, int32_t is, int64_t until) {
  struct timespec t;
  if (until != FOREVER) {
    t.tv_sec = (time_t)(until / 1000000000);
    t.tv_nsec = (long)(until % 1000000000);
  }
  syscall(SYS_futex, at, FUTEX_WAIT_BITSET_PRIVATE, is, until == FOREVER ? NULL : &t, NULL, FUTEX_BITSET_MATCH_ANY);
}
static void word_call(_Atomic int32_t *at) { syscall(SYS_futex, at, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0); }
#endif
/* The lock of a channel, taken twice for each value: a `pthread_mutex_t` is a call that first asks of which kind it is. */
#ifdef __APPLE__
typedef os_unfair_lock lock;
static void lock_new(lock *l) { *l = OS_UNFAIR_LOCK_INIT; }
QUICK int lock_is_taken(lock *l) { /* by a thread that is not here any more: nobody else is at it */
  if (!os_unfair_lock_trylock(l)) return 1;
  os_unfair_lock_unlock(l);
  return 0;
}
/* macOS copies the memory for the child of a `fork` one region after the other, and other threads go on meanwhile. A channel, what it has grown into and each object in it lie in several of these: the child could find an
 * object in it that somebody had taken out and given back by the time that this one was copied, or of which nothing was written yet. So nobody changes a channel while another thread forks. Whoever comes to one waits
 * until that is over, without the lock (`lock_later`). Whoever is at one finishes that and lets go of the lock, but stays in its call until then (`leave_late`), and in the child that one is empty (`chan_here`).
 * Each asks behind taking the lock, and again behind all that it writes. A plain read is enough: to copy a region the system takes the right to write there from all threads. A write that comes too late for the copy has to
 * wait for that, and all that comes behind it, this read too, is done anew. */
static _Atomic uintptr_t g_copier; /* the thread that forks, from where it has all locks until that is over. It may be at a channel itself (`pthread_atfork`), and waits for nobody */
#define COPIES() __builtin_expect(atomic_load_explicit(&g_copier, memory_order_relaxed) != 0, 0)
static int copies(void) { /* another thread does */
  const uintptr_t by = atomic_load(&g_copier);
  return by && by != (uintptr_t)pthread_self();
}
static void copies_over(void);
static __attribute__((noinline)) void lock_later(lock *l) {
  while (copies()) {
    os_unfair_lock_unlock(l);
    copies_over();
    os_unfair_lock_lock(l);
  }
}
QUICK void lock_take(lock *l) {
  lock_known(l, "a lock of a channel");
  os_unfair_lock_lock(l);
  if (COPIES()) lock_later(l);
}
QUICK void lock_leave(lock *l) { os_unfair_lock_unlock(l); }
#else
typedef _Atomic int32_t lock; /* 0: free, 1: taken, 2: and somebody may sleep for it */
static void lock_new(lock *l) { atomic_init(l, 0); }
QUICK int lock_is_taken(lock *l) { return atomic_load(l) != 0; }
static __attribute__((noinline)) void lock_wait(lock *l) {
  while (atomic_exchange_explicit(l, 2, memory_order_acquire)) word_wait(l, 2, FOREVER);
}
static __attribute__((noinline)) void lock_call(lock *l) { word_call(l); }
QUICK int lock_try(lock *l) {
  int32_t was = 0;
  lock_known(l, "a lock of a channel");
  return __builtin_expect(atomic_compare_exchange_strong_explicit(l, &was, 1, memory_order_acquire, memory_order_relaxed), 1);
}
QUICK void lock_take(lock *l) {
  if (!lock_try(l)) lock_wait(l);
}
QUICK void lock_leave(lock *l) {
  if (__builtin_expect(atomic_exchange_explicit(l, 0, memory_order_release) == 2, 0)) lock_call(l);
}
#endif
typedef struct {
  _Atomic(const char *) mark;
  lock mu; /* a leaf, but for the memory of `grow` and the lock of a `bed` */
  _Atomic int32_t inside;     /* `whose` is at it. On macOS: so many are through with it, and wait until a `fork` is over (`leave_late`) */
  _Atomic uintptr_t whose;    /* the `sched` of the one thread that needs no lock here, NOBODY yet, or EVERYBODY has to take it */
  waiter *first[2];           /* of the party whose turn it is */
  uint64_t there[2];          /* the parties that wait */
  _Atomic uint64_t coming[2]; /* those with a woken one that did not run yet, and `MORE` */
  int64_t *at;                /* a ring of `room` places */
  int64_t head, room, most, count; /* the first not beside the last: GCC would add the two in a register for vectors, with five instructions for two */
  int8_t closed, objects, plain; /* `plain`: `at` is no object, see `grow` */
  uint8_t slow;                  /* leaky bucket of plain threads' time after waking; see `slow_step` */
  int32_t left;               /* so many more values a thread's tasks take out before it is theirs, while `whose` is SO_FAR. With the lock */
  fiber *bare;                /* the OTHERS, a tree, see `bare_at` */
  waiter *behind;             /* who stands behind one of these and waits to send: a ring by `right`, the oldest first */
  int64_t cells[];
} channel;
/* The party of all that are no tasks. The system may keep one of them waiting too, but to call each for its own value costs
 * more: with four that send and four that take, a third more than with one on its way at a time. */
#define THREADS UINT64_C(1)
#define OTHERS (UINT64_C(1) << 62) /* that of the tasks whose threads have no bit of their own, see `bare_at` */
#define MORE (UINT64_C(1) << 63) /* one of those has to look, since something was left for it. Goes under the lock alone */
#define EVENLY UINT64_C(0x9e3779b97f4a7c15) /* its multiples lie as far from each other as can be, so a tree of them is even */
/* By this a call knows a channel of this library. In the child of a `fork` new ones have another mark, so there the first call that comes to one from before finds out, at no cost for all others. */
static char g_marks[1 << 12]; /* one for each child of a child. Nothing is written there */
static const char *g_mark = g_marks;

extern void *pion_alloc_uninit(uint32_t size, uint16_t tag, void (*drop)(void *));
extern void pion_rc_inc_mask(void *base, uint64_t mask);
extern void pion_arr_push_owned(void *array, int64_t v);
extern void *pion_arr_push_flat_grow(void *array);
extern _Noreturn void pion_panic(const char *why, const char *file, int32_t line);
extern void pion_slab_idle(void) __attribute__((weak)); /* gives back what a thread keeps for itself, once somebody asked */
typedef struct { /* `PionArray` of `pion_rt.h`, which the compiler too reads by itself */
  int64_t len, cap;
  int32_t objects, stride;
  void *data;
} array;
#define TAG_CHANNEL 8
#define chan_fail(why) pion_panic(why, "aio", __LINE__)
#define TOO_LONG "container length exceeds maximum" /* as the runtime says it */
#ifdef PION_AIO_TESTING
static int64_t g_most = UINT32_MAX / 8;
void pion_aio_test_most(int64_t n);
void pion_aio_test_most(int64_t n) { g_most = n; }
#define MOST g_most
#else
#define MOST ((int64_t)UINT32_MAX / 8) /* values, in one block of the runtime's heap */
#endif

QUICK void nobody_waits(channel *c) {
  atomic_init(&c->inside, 0);
  atomic_init(&c->whose, 0); /* NOBODY */
  c->first[RECV] = c->first[SEND] = NULL;
  c->there[RECV] = c->there[SEND] = 0;
  atomic_init(&c->coming[RECV], 0);
  atomic_init(&c->coming[SEND], 0);
  c->slow = 0;
  c->bare = NULL;
  c->behind = NULL;
}
QUICK void chan_empty(channel *c, int64_t room) {
  c->at = c->cells;
  c->room = room;
  c->head = c->count = 0;
  c->plain = 0;
}
#ifndef _WIN32
/* In the child of a `fork`: whoever waited at this one is in the parent alone, and with them all that says so here. What lay in it is there, a copy of its own. But if another thread was at it just
 * then, nobody knows how far that one came, and lets go of the lock: then it is empty. */
static void chans_forked(void) { if (++g_mark == g_marks + sizeof g_marks) g_mark = g_marks; }
static void chan_here(channel *c) {
  const int amid = lock_is_taken(&c->mu) || atomic_load(&c->inside);
  gap(55);
  lock_new(&c->mu);
  lock_take(&c->mu); /* so whoever comes behind this one sees all of it */
  nobody_waits(c);
  if (amid) chan_empty(c, c->most < CELLS ? c->most : CELLS);
  lock_leave(&c->mu);
  atomic_store(&c->mark, g_mark);
}
#endif
static __attribute__((noinline)) void chan_unknown(channel *c) {
  if ((uintptr_t)atomic_load(&c->mark) - (uintptr_t)g_marks >= sizeof g_marks) chan_fail("a Channel that is not of this library: `pion_chan_new` was not led here (see pion.toml)");
#ifndef _WIN32
  shard *h = shard_of(c);
  gap(42);
  lock_soon(&h->mu);
  if (atomic_load(&c->mark) != g_mark) chan_here(c); /* or another thread of the child was first */
  pthread_mutex_unlock(&h->mu);
#endif
}
/* Whoever finds the new mark finds all that `chan_here` wrote, too: `whose` is asked for before any lock is taken. */
QUICK int is_known(const channel *c) { return __builtin_expect(atomic_load_explicit(&c->mark, memory_order_acquire) == g_mark, 1); }
QUICK channel *known(void *p) {
  channel *c = p;
  if (!is_known(c)) chan_unknown(c);
  return c;
}

/* ---- Who may be at it ----
 * A channel between tasks of one thread needs no lock, but whether another thread will ever come cannot be known. So the
 * first thread with tasks that uses one has it for itself. It says so with two plain writes instead of the four locked ones
 * of a lock taken twice for each value, which were more than half of what a value costs. When another thread does come, that
 * one takes the lock, writes that the channel is EVERYBODY's, and has the system stop all others for a moment
 * (`all_halt`): whoever goes on behind that has either said `inside` before, and is waited for, or sees that it is no longer
 * the owner. That happens once in the life of a channel.
 *
 * With one core of `Auto` another thread may take over all tasks of that one, but only while it is outside (`pion_aio_held.h`). So these have
 * a channel for themselves as well, though in a call alone, behind the gate. `whose` tells the two apart (`IN_A_CALL`), or one that is outside would
 * take it for its own. Whoever takes the tasks over has the same `sched` from then on, and with it the channel. The task that is left
 * without the others has none, so it comes as any other thread does.
 *
 * There whoever opened the group is another thread, and often comes: a channel for a single answer may be made for each task. To take away what a thread has
 * for itself costs as much as what it spared in some hundred uses, on Windows in some thousand. So it has it only once its tasks took so much out of it
 * (`ITS_FROM`), and nobody else did meanwhile. To count that costs no more than what is left out for it, since only several cores need that (`goes_on`).
 * What others sent meanwhile does not count, which costs one stop more at most. But as long as one of them waits there to do so nobody gets it. */
enum {
  NOBODY,
  IN_A_CALL,         /* on top of the `sched`, whose address ends in four bits that are 0, */
  SO_FAR,            /* and this one: each still takes the lock, but it may have it soon (`left`) */
  EVERYBODY = SO_FAR /* and nobody will */
};
#ifdef _WIN32
#define ITS_FROM 2048
#else
#define ITS_FROM 64
#endif
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_its_from = ITS_FROM;
AS_WIDE(ITS_FROM, g_its_from);
int32_t pion_aio_test_its_from(int32_t n) { return atomic_exchange(&g_its_from, n); }
#undef ITS_FROM
#define ITS_FROM atomic_load(&g_its_from)
#endif
#ifndef __APPLE__
QUICK uintptr_t whose_is(const channel *c) { return atomic_load_explicit(&c->whose, memory_order_relaxed); }
static __attribute__((noinline)) void own_sort(channel *c, sched *me) { /* with the lock */
  uintptr_t was = whose_is(c), now = EVERYBODY;
  if (was == NOBODY || was & SO_FAR) {
    /* With more cores it is not worth it. And whoever has it for itself does not look for what others wait to send there (`chan_recvs`), which would wait for as long as their
     * thread computes. So nobody else may, be it a plain thread since before or a task of another one that came while it was SO_FAR: nothing else tells of these. */
    if (HALTS && me && (!was || was == (uintptr_t)me + SO_FAR) && !(c->there[SEND] & ~me->party) && !c->behind) {
      if (!me->seats) {
        now = (uintptr_t)me;
        me->owns = 1;
      } else if (is_alone(me)) {
        if (!was) c->left = ITS_FROM - 1;
        now = (uintptr_t)me + (c->left > 0 ? SO_FAR : IN_A_CALL);
      }
    }
    atomic_store_explicit(&c->whose, now, memory_order_relaxed);
    return;
  }
  atomic_store_explicit(&c->whose, EVERYBODY, memory_order_relaxed);
  if (!all_halt()) chan_fail("membarrier failed");
  while (atomic_load_explicit(&c->inside, memory_order_acquire)) {
    gap(7);
    sched_yield();
  }
}
#endif
#ifdef PION_AIO_TESTING
int32_t pion_aio_test_inside(void *chan, int32_t yes) {
  channel *c = known(chan);
  uintptr_t w = atomic_load(&c->whose);
  if (yes >= 0) atomic_store(&c->inside, yes);
  return w > EVERYBODY && !(w & SO_FAR);
}
int32_t pion_aio_test_owner_left(void *chan) {
  uintptr_t its = atomic_load(&known(chan)->whose);
  int32_t n = 0;
  pthread_mutex_lock(&g_watch_lock);
  for (const sched *s = atomic_load(&g_owners); s; s = s->next) n += (uintptr_t)s == its;
  pthread_mutex_unlock(&g_watch_lock);
  return n;
}
#endif
#ifndef __APPLE__
#ifdef PION_AIO_TESTING
static void own_known(const channel *c, uintptr_t its) { /* all that wait to send there are its own */
  const sched *me = (const sched *)(its & ~(uintptr_t)IN_A_CALL);
  if (c->there[SEND] & ~(me->bare ? OTHERS : me->party) || (c->behind && !me->bare)) say_last("aio: a thread has a channel for itself where others wait to send\n");
}
#else
#define own_known(c, its) ((void)0)
#endif
QUICK int enter_as(channel *c, const uintptr_t its) { /* that is this thread's, by a look just now */
  gate_known_its(its & IN_A_CALL);
  gap(6);
  atomic_store_explicit(&c->inside, 1, memory_order_relaxed);
  atomic_signal_fence(memory_order_seq_cst); /* the other half is `membarrier` */
  if (__builtin_expect(whose_is(c) == its, 1)) {
    own_known(c, its);
    gap(8);
    INSIDE(1);
    return 1;
  }
  atomic_store_explicit(&c->inside, 0, memory_order_release);
  return 0;
}
/* The first two come behind `is_far`: on Windows, too, no call is in them then. */
QUICK int enter_own(channel *c) { /* also from outside (`CALL`) */
  const sched *me = __atomic_load_n(&NEAR_SCHED, __ATOMIC_RELAXED);
  return __builtin_expect(me && whose_is(c) == (uintptr_t)me, 1) && enter_as(c, (uintptr_t)me);
}
QUICK int enter_called(channel *c) { /* in a call of a thread that has tasks */
  uintptr_t its = whose_is(c);
  return __builtin_expect((its & ~(uintptr_t)IN_A_CALL) == (uintptr_t)sure_of(NEAR_SCHED), 1) && enter_as(c, its);
}
QUICK int enter_inside(channel *c, const int tasks) { /* in a call */
  uintptr_t its = whose_is(c);
  if (its & SO_FAR) return 0; /* and `t_sched` is not asked for: on Windows that is no single instruction */
  const sched *me = MINE(tasks);
  return __builtin_expect(me && (its & ~(uintptr_t)IN_A_CALL) == (uintptr_t)me, 1) && enter_as(c, its);
}
QUICK int is_everybodys(const channel *c) { return whose_is(c) == EVERYBODY; } /* it stays so for good */
#else
QUICK int enter_own(channel *c) { (void)c; return 0; }
QUICK int enter_inside(channel *c, const int tasks) { (void)c; (void)tasks; return 0; }
QUICK int is_everybodys(const channel *c) { (void)c; return 1; }
#endif
QUICK int enter_everybodys(channel *c) {
  lock_take(&c->mu);
  INSIDE(1);
  return 0;
}
#ifndef __APPLE__
/* With the lock: whose it is from here on. That stays as it is where it is everybody's, where a task sends to one that is SO_FAR, whoever's, where this thread is
 * at its own, and where one without tasks is the first. What comes most often is asked first, and `t_sched` only if need be, as above. */
QUICK void own_told(channel *c, const int tasks, const int takes) {
  uintptr_t its = whose_is(c);
  if (tasks > 0 && !takes ? its & SO_FAR : tasks <= 0 && its == EVERYBODY) return;
  sched *me = MINE(tasks);
  if (takes && __builtin_expect(its == (uintptr_t)me + SO_FAR, 1)) {
    if (--c->left) return;
  } else if (its == EVERYBODY || (its & SO_FAR ? me && !takes : (its & ~(uintptr_t)IN_A_CALL) == (uintptr_t)me)) return;
  own_sort(c, me);
}
#endif
QUICK int enter_locked(channel *c, const int tasks, const int takes) { /* in a call, whatever it is. `takes`: this one takes something out, if there is any */
#ifndef __APPLE__
  gap(32);
  lock_take(&c->mu);
  own_told(c, tasks, takes);
  INSIDE(1);
  return 0;
#else
  (void)tasks;
  (void)takes;
  return enter_everybodys(c);
#endif
}
QUICK int enter(channel *c, const int tasks) {
  return enter_inside(c, tasks) || enter_locked(c, tasks, 0);
}
#ifdef __APPLE__
static __attribute__((noinline)) void leave_late(channel *c) {
  const int waits = copies();
  if (waits) atomic_fetch_add(&c->inside, 1);
  lock_leave(&c->mu);
  if (!waits) return;
  copies_over();
  atomic_fetch_sub(&c->inside, 1);
}
#endif
QUICK void leave_it(channel *c, int own) {
  INSIDE(-1);
#ifdef __APPLE__
  atomic_signal_fence(memory_order_seq_cst);
  if (COPIES()) { leave_late(c); return; }
#endif
  if (own) atomic_store_explicit(&c->inside, 0, memory_order_release);
  else lock_leave(&c->mu);
}

/* ---- What lies in it, with the lock ---- */
static void ring_gone(channel *c) {
  if (c->plain) free(c->at);
  else if (c->at != c->cells) pion_rc_dec(c->at);
}
static void grow(channel *c) {
  int64_t most = c->most < MOST ? c->most : MOST, room = c->room > most / 2 ? most : c->room * 2;
  if (c->room >= most) chan_fail(TOO_LONG);
  /* An object, so it counts for the limit of the heap. But in the middle of a release none may be made, and a function in C may send there. */
  const int8_t plain = (int8_t)in_release();
  int64_t *at = plain ? malloc((size_t)room * 8) : pion_alloc_uninit((uint32_t)room * 8, TAG_CHANNEL, NULL);
  if (!at) chan_fail("out of memory");
  if (!plain) pion_rc_freeze(at); /* any thread may be the last one */
  int64_t first = c->room - c->head;
  memcpy(at, c->at + c->head, (size_t)first * 8);
  memcpy(at + first, c->at, (size_t)c->head * 8);
  ring_gone(c);
  c->at = at;
  c->plain = plain;
  c->head = 0;
  c->room = room;
}
QUICK void put_here(channel *c, int64_t v) {
  int64_t at = c->head + c->count;
  if (at >= c->room) at -= c->room;
  c->at[at] = v;
  c->count++;
}
/* Its count goes up only here: a value that is not taken stays as it was. */
QUICK void put_in(channel *c, int64_t v) {
  if (__builtin_expect(c->count == c->room, 0)) grow(c);
  if (c->objects && v) pion_rc_inc((void *)(uintptr_t)v);
  put_here(c, v);
}
QUICK int64_t take_out(channel *c) {
  int64_t v = c->at[c->head];
  if (++c->head == c->room) c->head = 0;
  gap(47);
  c->count--;
  return v;
}

/* ---- Waking ---- */
#ifdef __APPLE__
/* Where no call waits for a word (`HAS_WORDS`) a thread borrows one of these to sleep in, and none is ever freed: whoever wakes it
 * may still be at it when its next one already sleeps there, which then looks once in vain. Whoever sleeps there for so long at
 * most may go on late, see `poll_until`. */
typedef struct bed {
  struct bed *next;
  pthread_mutex_t mu;
  pthread_cond_t cv;
} bed;
static bed *g_beds;
static pthread_mutex_t g_beds_lock = PTHREAD_MUTEX_INITIALIZER;
static void copies_over(void) { /* whoever forks has that one, as all in `g_shared`, so nobody else comes here with one of them */
  gap(49);
  pthread_mutex_lock(&g_beds_lock);
  pthread_mutex_unlock(&g_beds_lock);
}
static bed *bed_take(void) {
  hear_forks(); /* a program that opens no Io comes here all the same */
  pthread_mutex_lock(&g_beds_lock);
  bed *b = g_beds;
  if (b) g_beds = b->next;
  pthread_mutex_unlock(&g_beds_lock);
  if (b) return b;
  if (!(b = calloc(1, sizeof *b))) chan_fail("out of memory");
  pthread_mutex_init(&b->mu, NULL);
  pthread_cond_init(&b->cv, NULL);
  return b;
}
static void bed_leave(bed *b) {
  pthread_mutex_lock(&g_beds_lock);
  b->next = g_beds;
  g_beds = b;
  pthread_mutex_unlock(&g_beds_lock);
}
/* In the child of a `fork`: whoever was about to wake somebody there may have the lock of one, and is gone. */
static void beds_forked(void) { g_beds = NULL; }
static void bed_call(bed *b) {
  pthread_mutex_lock(&b->mu); /* it has looked before this, and sleeps, or looks behind it */
  pthread_cond_broadcast(&b->cv);
  pthread_mutex_unlock(&b->mu);
}
static void bed_sleep(waiter *w, int64_t until) {
  bed *b = w->bed;
  pthread_mutex_lock(&b->mu);
  while (atomic_load_explicit(&w->got, memory_order_acquire) == WAITING) {
    int64_t left = until == FOREVER ? 0 : until - now_ns();
    if (until == FOREVER) pthread_cond_wait(&b->cv, &b->mu);
    else if (left <= 0) break;
    else pthread_cond_timedwait_relative_np(&b->cv, &b->mu, &(struct timespec){(time_t)(left / 1000000000), (long)(left % 1000000000)});
  }
  pthread_mutex_unlock(&b->mu);
}
#define lie_down(w, sleeps) ((w)->bed = (sleeps) && !HAS_WORDS() ? bed_take() : NULL)
#define get_up(w) ((w)->bed ? bed_leave((w)->bed) : (void)0)
#else
#define lie_down(w, sleeps) ((void)(sleeps))
#define get_up(w) ((void)0)
#endif
/* Only the address goes to the kernel, which does not look there: if its thread is gone by then, at worst somebody else who
 * waits at the same place looks once in vain. */
typedef void *thread_at;
static thread_at thread_of(waiter *w) {
#ifdef __APPLE__
  if (w->bed) return w->bed;
#endif
  return (void *)&w->got;
}
static void thread_wake(thread_at at) {
#ifdef __APPLE__
  if (!HAS_WORDS()) { bed_call(at); return; }
#endif
  word_call(at);
}
/* Keep the compiler from working out seconds and nanoseconds in a task that never calls this. */
static __attribute__((noinline)) void thread_sleep(waiter *w, int64_t until) {
#ifdef __APPLE__
  if (w->bed) { bed_sleep(w, until); return; }
#endif
  word_wait(&w->got, WAITING, until);
}
/* What is left to do for a woken one once the lock is free: a call of the system. Where several are woken in one go (`close`,
 * a drain) only the last one's waits that long. */
typedef struct {
  sched *s;
  thread_at thread;
  int own; /* what `enter` said */
  int due; /* one of the two, or `seats_due` */
  int woke;
  int calm; /* whom it wakes need not go on at once, see `let_in` */
} bell;
static __attribute__((noinline)) void ring_now(bell *b) { /* with the lock only if there is one more to call */
  int64_t from = t_sched ? now_ns() : 0;
  if (b->s) {
#ifdef PION_AIO_TESTING
    if (atomic_load(&g_post_gap)) pause_us(atomic_load(&g_post_gap));
#endif
    sched_poke(b->s);
    gap(15);
    atomic_fetch_sub(&b->s->posting, 1);
  }
  if (b->thread) {
    gap(4);
    thread_wake(b->thread);
  }
  if (from) told_since(from);
  b->s = NULL;
  b->thread = NULL;
}
static __attribute__((noinline)) void ring_bell(bell *b) {
  if (b->s || b->thread) ring_now(b);
  if (t_sched) seats_due(t_sched);
}
QUICK void unlock_and_ring(channel *c, bell *b) {
  leave_it(c, b->own);
  if (__builtin_expect(b->due, 0)) ring_bell(b);
}
/* The running task wakes `f` (NULL: a thread), which waits at another thread. `me`: this one, if it has seats. What `f` belongs to may be read here. But what it is doing (`g`, `stays`) its
 * thread writes once it is off its stack, and by then somebody may have woken it. */
static int far_of(const sched *me, const fiber *f) {
  if (!me || !comes_along(me, f)) return FROM_FAR;
  if (me->cur->pace == QUICK_ONE && !me->slow) return NOT_FAR; /* it stops soon */
  const seat *v = f && f->of ? seat_in(me, f->of->io) : NULL;
  return v && may_run(v, f) ? IF_IT_STAYS : FROM_FAR;
}
/* The only way in which one that waits for a channel is woken: it is out of the ring, and `got` is what its call returns.
 * With the lock. `got` comes last, so that whoever reads it need not take the lock to know that nobody is at it any more:
 * its wake lies on its thread's list by then, or its descriptor was used. One that hears of the wake sooner takes the lock. */
static __attribute__((noinline)) void wake_far(waiter *w, int32_t got, bell *b) {
  fiber *f = w->f;
  io_t *call = NULL;
  int how;
  sched *me = t_sched && t_sched->seats ? t_sched : NULL, *home = f ? f->on : NULL;
  w->far = f && home == t_sched ? NOT_FAR : far_of(me, f);
  if (w->up) { /* it looks by itself */
    if (me) pace_from(me, f);
  } else if (!f) {
    if (w->fd >= 0) poke(w->fd);
    else {
      if (b->thread) ring_now(b);
      b->thread = thread_of(w);
      b->due = 1;
    }
  } else if ((how = fiber_along(f, &call, b->calm)) == ALONG) { /* it goes on here, or where there is time */
    w->far = NOT_FAR;
    if (call) {
      seat_due(me, call);
      b->due = 1;
    }
  } else if (home == t_sched) {
    fiber_first(t_sched, f);
  } else {
    if (how != NOT_ALONG) w->far = FROM_FAR; /* it was left there, by a quick one too */
    if (how == TO_TELL || (how == NOT_ALONG && fiber_list(home, f))) { /* as `fiber_post`, but for the signal */
      if (b->s) ring_now(b);
      b->s = home;
      b->due = 1;
    }
  }
  atomic_store_explicit(&w->got, got, memory_order_release);
}
static __attribute__((noinline)) void wake_here(waiter *w, int32_t got) { /* one of this thread's that stays there */
  fiber_first(t_sched, w->f);
  atomic_store_explicit(&w->got, got, memory_order_release);
}
QUICK void wake_quickly(waiter *w, int32_t got, sched *s) { /* it goes on as soon as the running one waits */
  soon_quickly(s, w->f);
  atomic_store_explicit(&w->got, got, memory_order_release);
}
/* The two most frequent cases first: all tasks have one thread, or two of them only talk to each other. One of this thread's
 * sleeps (it is not `up`), since another one runs. */
QUICK void wake(waiter *w, int32_t got, bell *b, const int tasks) {
  fiber *f = w->f;
  sched *s = MINE(tasks);
  b->woke = 1;
  if (!tasks || !f || f->on != s) wake_far(w, got, b); /* !tasks: none of them can be this thread's, which GCC does not see */
  else if (!atomic_load_explicit(&f->loose, memory_order_relaxed)) wake_here(w, got);
  else if (b->calm || f->is_long || !soon_quick(s)) wake_far(w, got, b);
  else wake_quickly(w, got, s);
}

#ifdef PION_AIO_TESTING
/* A task with this pace, at a thread that is `slow`, or not, and has seats in `ios` (0: in one, but not in theirs; -1: in theirs, but they are another guest's), wakes the tasks of `there` other threads
 * by turns, `kinds` of each and `n` in one turn, or, where there is no such thread, its own ones.
 * None of these has anything to do, and each takes at once what was left there, or (`late`) does not come, or (2) somebody else has called it before, and it comes when one more is left there; or (3) each task looks by itself, or (4) each but the first one of each thread.
 * One more thread looks for all, and sleeps until its next look. `out` says what becomes of each: T it is left at its thread, which is to be told; L it is left there, and nobody has to tell it; H it comes into the hand; R into
 * the ring; C there, too, and the one that looks is to be called; and of who looks by itself: F it had better do so the next time as well, S it had better sleep, M so too if it can move then. 1: the next turn goes the same way, and so do what
 * comes behind a wait without a switch (`same_turn`) and a turn of another thread that has the same number there. */
int32_t pion_aio_test_woken_apart(int32_t pace, int32_t slow, int32_t ios, int32_t there, int32_t kinds, int32_t late, int32_t n, char *out);
int32_t pion_aio_test_woken_apart(int32_t pace, int32_t slow, int32_t ios, int32_t there, int32_t kinds, int32_t late, int32_t n, char *out) {
  model m = model_new((there ? there : 1) * kinds + 1);
  sched *s = m.s, *others = calloc((size_t)(there ? there : 1), sizeof *others);
  io_t io[2] = {0};
  static seat at[2];
  group g = {.root = &at[ios < 0]};
  task t = {.io = &io[ios == 0], .in = &g};
  int32_t same = 1;
  if (!others) abort();
  memset(at, 0, sizeof at);
  pthread_mutex_init(&s->mu, NULL);
  for (int32_t i = 0; i < there; i++) {
    pthread_mutex_init(&others[i].mu, NULL);
    atomic_store(&others[i].rests, 1);
  }
  for (int i = 0; i < 2; i++) {
    atomic_store(&io[i].cores, there + 1);
    atomic_store(&io[i].guests, 1);
    atomic_store(&io[i].nidle, 1);
    atomic_store(&io[i].watched, 1);
    atomic_store(&io[i].dozes, 1);
    at[i].io = &io[i];
    at[i].on = s;
  }
  at[0].beside = ios > 1 ? &at[1] : NULL;
  s->seats = at;
  s->slow = slow;
  s->switches = 1000;
  s->number = 1;
  for (int turn = 0; turn < 4; turn++) {
    for (int32_t i = 0; late == 2 && i < there; i++) atomic_store(&others[i].posted, &m.f[there * kinds]);
    for (int32_t i = 0; i < n; i++) {
      sched *home = there ? &others[i % there] : s;
      fiber *f = &m.f[there ? i % there * kinds + i / there % kinds : i % kinds];
      waiter w = {.f = f, .fd = -1, .got = WAITING, .up = late == 3 || (late == 4 && i >= there)};
      bell b = {0};
      f->of = &t;
      atomic_store(&f->loose, 1);
      atomic_store(&f->on, home);
      if (there) here_add(home, f);
      s->cur->pace = (int8_t)pace;
      s->cur->due = pace == QUICK_ONE ? 2 : 0;
      wake_far(&w, 1, &b);
      const int left = there && atomic_load(&f->on) == home, laid = atomic_load(&at[0].head[0]) != atomic_load(&at[0].tail[0]);
      const char is = w.up ? "SFM"[w.far] : left != w.far || (left && atomic_load(&home->posted) != f) || (b.s && b.s != home) || (at[0].due && !laid) ? '?' : left ? b.s ? 'T' : 'L' : soon_of(s) == f ? 'H' : !laid ? '?' : at[0].due ? 'C' : 'R';
      if (!turn) out[i] = is;
      else if (out[i] != is) same = 0;
      atomic_store(&s->soon, NULL); /* it went on, and waits again */
      for (int k = 0; k < 2; k++) atomic_store(&at[0].head[k], atomic_load(&at[0].tail[k]));
      at[0].due = 0;
      if (late != 1 && there) atomic_store(&home->posted, NULL);
      s->here = NULL;
      if (there) home->here = NULL;
    }
    out[n] = 0;
    for (int32_t i = 0; i < there; i++) atomic_store(&others[i].posted, NULL);
    if (turn == 0) s->switches++;
    else if (turn == 1) same_turn(s);
    else { s->number++; s->called_in--; } /* that one called nobody so far */
  }
  pthread_mutex_destroy(&s->mu);
  for (int32_t i = 0; i < there; i++) pthread_mutex_destroy(&others[i].mu);
  free(others);
  model_over(m);
  return same;
}
#endif

/* ---- Who waits, with the lock ---- */
/* The first wait of a task on this thread takes a bit that no other thread has, until `sched_exit`: of two with the same one
 * whoever computes would keep from the other what comes. When all are taken the thread does without, until then as well: a
 * task that has one would lie in the ring beside one that has none, and each be given a value. */
static __attribute__((noinline)) void party_new(waiter *w) {
  static _Atomic uint64_t n;
  sched *s = t_sched;
  if (!s->bare) {
    uint64_t left = atomic_load_explicit(&g_parties, memory_order_relaxed);
    while (left && !atomic_compare_exchange_weak(&g_parties, &left, left & (left - 1))) {}
    if (left) { w->party = w->comes = s->party = left & -left; return; }
    s->bare = (atomic_fetch_add(&n, 2) + 2) * EVENLY; /* even: so the key of one that sends is odd */
  }
  w->party = OTHERS;
}
#ifdef PION_AIO_TESTING
/* Takes away all bits that no thread has, and says which; or gives these back. */
uint64_t pion_aio_test_parties(uint64_t back);
uint64_t pion_aio_test_parties(uint64_t back) { return back ? atomic_fetch_or(&g_parties, back) : atomic_exchange(&g_parties, 0); }
#endif
static waiter *party_in(const channel *c, int side, uint64_t some) { /* the first one that has any of these bits */
  waiter *w = c->first[side];
  while (!(w->party & some)) {
    w = w->right;
    PASSED();
  }
  return w;
}
QUICK void queue(channel *c, waiter *w, int side) {
  waiter *first = c->first[side];
  w->next = w->before = w;
  if (!first) {
    /* WAITING was set in waiter_new. Both rings and the bit must be in place before leave_it:
     * another thread can finish the exchange before our first look at got. */
    c->there[side] = w->party;
    c->first[side] = w->right = w->left = w;
  } else if (c->there[side] & w->party) {
    w->right = w->left = NULL;
    first = party_in(c, side, w->party);
    w->next = first;
    w->before = first->before;
    first->before = first->before->next = w;
  } else { /* behind all the others */
    c->there[side] |= w->party;
    w->right = first;
    w->left = first->left;
    first->left = first->left->right = w;
  }
}
static void leave(channel *c, waiter *w, int side) {
  waiter *next = w->next;
  w->before->next = next;
  next->before = w->before;
  if (!w->right) return; /* not the first of its party */
  if (next == w) {
    c->there[side] &= ~w->party;
    next = w->right == w ? NULL : w->right;
    w->left->right = w->right;
    w->right->left = w->left;
  } else {
    int alone = w->right == w;
    next->right = alone ? next : w->right;
    next->left = alone ? next : w->left;
    next->right->left = next->left->right = next;
  }
  if (c->first[side] == w) c->first[side] = next;
}
/* Tasks of threads that have no bit are one party, the OTHERS, and none of them is ever in `coming`: so each value wakes one.
 * But of each such thread only one at a time lies in the ring or is on its way, and the rest waits behind that one, or a thread
 * that computes would be given as many values as it has tasks here. Whoever comes has to find the one of its thread for that,
 * and may not walk past all the others: so these are a tree. From each one the next bit of the key, the highest first, leads
 * to one of two below it, which are as many steps as the number of threads has digits. One that was woken stays in there until
 * it has run, which is why it always looks (`told`), and then its place is the next one's. All those behind one that wait to send
 * are a ring besides (`behind`), so that `take_next` need not go through the tree for the next of them. */
static fiber **bare_at(channel *c, uint64_t key) { /* where the one with this key is, or would be */
  fiber **at = &c->bare;
  for (uint64_t left = key; *at && (*at)->key != key; left <<= 1) {
    PASSED();
    at = &(*at)->below[left >> 63];
  }
  return at;
}
static __attribute__((noinline)) void bare_queue(channel *c, waiter *w, int side) {
  fiber *f = w->f;
  f->key = t_sched->bare + (side == SEND ? EVENLY : 0);
  f->rest = NULL;
  f->below[0] = f->below[1] = NULL;
  w->told = 1;
  fiber **at = bare_at(c, f->key), *one = *at;
  if (!one) {
    *at = f;
    queue(c, w, side);
    return;
  }
  waiter *first = one->rest;
  if (!first) {
    one->rest = w->next = w->before = w;
  } else {
    w->next = first;
    w->before = first->before;
    first->before = first->before->next = w;
  }
  w->right = w->left = NULL;
  if (side == RECV) return;
  if (!(first = c->behind)) {
    c->behind = w->right = w->left = w;
  } else {
    w->right = first;
    w->left = first->left;
    first->left = first->left->right = w;
  }
}
static void bare_goes(channel *c, fiber *one, waiter *w) { /* it is no longer behind that one */
  if (one->rest == w) one->rest = w->next == w ? NULL : w->next;
  w->next->before = w->before;
  w->before->next = w->next;
  if (!w->right) return;
  if (c->behind == w) c->behind = w->right == w ? NULL : w->right;
  w->right->left = w->left;
  w->left->right = w->right;
}
static void bare_next(channel *c, waiter *w, int side) { /* it has run, or gave up */
  fiber *f = w->f;
  if (c->bare == f && !f->rest && !f->below[0] && !f->below[1]) { c->bare = NULL; return; } /* the only one */
  fiber **at = bare_at(c, f->key), **end = at, *next;
  if ((w = f->rest)) {
    next = w->f;
    bare_goes(c, f, w);
    next->rest = f->rest;
    queue(c, w, side);
  } else { /* one below it that has nobody below itself takes the place */
    while ((*end)->below[0] || (*end)->below[1]) end = &(*end)->below[!(*end)->below[0]];
    next = *end;
    *end = NULL;
    if (next == f) return;
  }
  next->below[0] = f->below[0];
  next->below[1] = f->below[1];
  *at = next;
}
/* Nobody woke it. */
static void give_up(channel *c, waiter *w, int side) {
  fiber *one = w->comes ? NULL : *bare_at(c, w->f->key);
  if (one && one != w->f) { bare_goes(c, one, w); return; }
  leave(c, w, side);
  if (one) bare_next(c, w, side);
}
/* Once turns take long at this thread, or so many stand in line there that fewer go in front (`fewer`), one that is on its way comes only when all others there have computed. So nothing is left for it then, and what
 * comes goes to whoever waits next. Else whoever runs takes it again at once, as often as it likes, and of many that share a few tokens most get none (`test_woken_tokens`). And each would be called only once the one before it had its turn (`test_how_late`). */
QUICK int is_long_way(const sched *me) { return me && (ARE_LONG(me) || me->fewer); }
QUICK int long_way(void) { return is_long_way(t_sched); }
/* Plain threads' first item after waking feeds a 1-byte leaky bucket (`uint8_t slow`, 2048 ns per step, 8192 ns
 * drain per item): fast threads stay throttled to one in flight, slower or mixed ones wake in parallel without
 * waiting for `arrive()`, and a preemption spike drains back to 0 within 64 fast items. */
#ifdef PION_AIO_TESTING
static _Atomic int64_t g_chan_took = -1; /* >= 0: override measured `took` ns */
void pion_aio_test_chan_took(int64_t ns);
void pion_aio_test_chan_took(int64_t ns) { atomic_store(&g_chan_took, ns); }
QUICK int64_t chan_took(int64_t since) {
  int64_t o = atomic_load(&g_chan_took);
  return o >= 0 ? o : now_ns() - since;
}
#else
QUICK int64_t chan_took(int64_t since) { return now_ns() - since; }
#endif
#define SLOW_SHIFT 11 /* 2048 ns per step */
#define SLOW_BASE 4   /* falls below 8.2 us, rises from 10.2 us */
#define SLOW_NONE (-128)
#ifdef _WIN32 /* as `t_far`: GCC's `_Thread_local` is a call there, and every receive and `send` of a plain thread asks */
#define t_woke_c (*(const channel **)(void *)my_word(MY_WOKE))
#else
static _Thread_local const channel *t_woke_c;
#endif
static _Thread_local int64_t t_woke_at;
QUICK int32_t slow_step(const channel *c) {
  if (__builtin_expect(!t_woke_c, 1)) return SLOW_NONE;
  const channel *was = t_woke_c;
  int64_t since = t_woke_at;
  t_woke_c = NULL;
  if (was != c) return SLOW_NONE;
  int64_t took = chan_took(since);
  if (took < 0) return -SLOW_BASE;
  if (took >= ((int64_t)(255 + SLOW_BASE) << SLOW_SHIFT)) return 255;
  return (int32_t)(took >> SLOW_SHIFT) - SLOW_BASE;
}
/* Who puts something into the very channel from which it was woken hands things round, as the permits of a pool, and is no worker: how long it had one says nothing of how soon it asks for more. */
QUICK void gives_back(const channel *c) {
  if (__builtin_expect(t_woke_c == c, 0)) t_woke_c = NULL;
}
QUICK void slow_note(channel *c, int32_t step) {
  int32_t next = (int32_t)c->slow + step;
  uint8_t val = next <= 0 ? 0 : next >= 255 ? 255 : (uint8_t)next;
  if (c->slow != val) c->slow = val;
}
/* Who is to be woken next, or NULL: nobody waits, or of each party that does one is on its way, and will look. Of plain threads that are `slow` there is always a next one. */
static waiter *next_of(channel *c, int side) {
  uint64_t there = c->there[side], coming = atomic_load_explicit(&c->coming[side], memory_order_relaxed);
  gap(14);
  if (!there) return NULL;
  if (!(there & ~coming)) {
    if (long_way()) return c->first[side];
    if (side == RECV && c->slow && (there & THREADS)) return party_in(c, side, THREADS);
    if (coming & MORE) return NULL;
    coming = atomic_fetch_or(&c->coming[side], MORE); /* unless it has just looked */
    if (!(there & ~coming)) return NULL;
  }
  return party_in(c, side, there & ~coming);
}
/* That nobody is to be woken, as `next_of` finds it, for the most frequent cases. `near`: behind `is_far`, so that on Windows, too, no call is in it. */
QUICK int all_told(const channel *c, int side, const int near) {
  uint64_t there = c->there[side], coming;
  return !there || ((coming = atomic_load_explicit(&c->coming[side], memory_order_relaxed)) & MORE && !(there & ~coming) && !is_long_way(near ? NEAR_SCHED : t_sched) && !(side == RECV && c->slow && (there & THREADS)));
}
static void take_leave(channel *c, waiter *w, int side) { /* it is woken for what it waits for */
  waiter *right = w->right;
  leave(c, w, side);
  if (right != w) c->first[side] = right; /* the next party has its turn */
  if (!c->there[side]) return; /* nobody is left for whom it could look */
  w->told = 1;
  uint64_t coming = atomic_load_explicit(&c->coming[side], memory_order_relaxed);
  if (coming & ~MORE) atomic_fetch_or(&c->coming[side], w->comes);
  /* Nobody is on its way: this needs no locked instruction. Of several that a drain let in beside each other the later ones
   * may still take a bit away, also this one's. Then one more is woken than had to be, and never one less. */
  else atomic_store_explicit(&c->coming[side], w->comes, memory_order_relaxed);
}
#define PLENTY 16 /* with so many values there, whoever sent one may as well go on a little later */
static void let_in(channel *c, waiter *w, bell *b) { /* one that sends */
  take_leave(c, w, SEND);
  put_in(c, w->v);
  b->calm = c->count >= PLENTY;
  wake(w, 1, b, -1);
  b->calm = 0;
}
static void hand_to(channel *c, waiter *w, bell *b) {
  take_leave(c, w, RECV);
  w->v = take_out(c);
  wake(w, 1, b, -1);
}
/* After every change: what lies there goes to whoever waits for it, and who waits with a value brings it in. */
static void even_out(channel *c, bell *b) {
  for (waiter *w;;) {
    if (c->count && (w = next_of(c, RECV))) hand_to(c, w, b);
    else if (c->count < c->most && (w = next_of(c, SEND))) let_in(c, w, b);
    else return;
  }
}
/* The next one that waits to send comes in, though one of its thread is on its way: that thread may compute for long before it
 * runs. Of plain threads one comes soon, so with those it is done only where hardly anything fits in, and is up to five times
 * as fast there. */
#define LITTLE 2
static void bare_in(channel *c, int64_t most, bell *b) { /* of those that wait behind one of their thread, see `bare_at` */
  for (waiter *w; c->count < most && (w = c->behind);) {
    bare_goes(c, *bare_at(c, w->f->key), w);
    w->told = 0; /* the one it stood behind looks */
    put_in(c, w->v);
    wake(w, 1, b, -1);
  }
}
static void next_in(channel *c, bell *b) {
  uint64_t some = c->there[SEND] & (c->most <= LITTLE ? ~UINT64_C(0) : ~THREADS);
  if (some) let_in(c, party_in(c, SEND, some), b);
  else bare_in(c, 1, b);
}
/* Nothing is there, but one waits to take, and none of its thread is on its way that would look. */
static __attribute__((noinline)) void bring_in(channel *c, bell *b) {
  while (!c->count && c->there[SEND] | (uintptr_t)c->behind && next_of(c, RECV)) {
    next_in(c, b);
    if (!c->count) return; /* plain threads */
    even_out(c, b);
  }
}
static void shut(channel *c, bell *b) { /* what is in there still comes, and all that wait hear that no more does */
  while (c->first[RECV] && c->count) hand_to(c, c->first[RECV], b);
  for (int side = RECV; side <= SEND; side++)
    for (waiter *w; (w = c->first[side]);) {
      leave(c, w, side);
      wake(w, 0, b, -1);
    }
}
/* Whoever was told looks for work left for the others, whatever else became of its wait. */
static void arrive(channel *c, waiter *w, int side) {
  if (w->comes && !(atomic_fetch_and(&c->coming[side], ~w->comes) & MORE)) return;
  bell b = {.own = enter(c, -1)};
  if (w->comes || atomic_load_explicit(&c->coming[side], memory_order_relaxed) & MORE) atomic_fetch_and(&c->coming[side], ~MORE); /* or the next one would look too, for nothing */
  if (!w->comes) {
    bare_next(c, w, side);
    if (!c->first[RECV] && !c->first[SEND]) { leave_it(c, b.own); return; } /* so it is mostly, with one task at each thread */
  }
  if (c->closed) shut(c, &b); /* nobody is there but who stood behind it */
  else {
    even_out(c, &b);
    if (!c->count && c->first[RECV]) bring_in(c, &b);
  }
  unlock_and_ring(c, &b);
}

/* ---- Waiting ----
 * `soft` is the task whose cancel ends the wait, from `io.take` and `io.put`, else NULL. It then answers as if the time were
 * over, and they look why. */
/* A task that never has to wait lets others go on after so many calls, some 5 us of nothing but this. With 32 it costs a
 * tenth more, since each switch then serves fewer values, and what would have been done in one go stops in the middle and
 * keeps its stack; with 256 nothing is won any more.
 *
 * One that computes in between has its thread for as long as that takes, so often: for 13 ms with 0.1 ms each, and of 24 that all want the same `Lock`
 * one waited for 0.6 s. So after `STRAIGHT_NS` they go on as well. With 0.3 ms eight tasks that read here and there in 1 MB of their own each would take a
 * tenth longer, since the others have thrown that out of the cache by then; with 1 ms it is 3 %. */
#ifndef STRAIGHT
#define STRAIGHT 128
#endif
#ifndef STRAIGHT_NS
#define STRAIGHT_NS 1000000
#endif
QUICK int soft_over(task *t) { return atomic_load(&t->cancel) == 1 || atomic_load(&t->io->closing); }
/* The same on a thread without tasks: 0, `t` may wait now. */
static int64_t soft_alone(int64_t io, task *t) {
  if (!t || t->io->self != io || !waits_linked()) {
    int32_t r = checks(io);
    return r ? r : 50;
  }
  wake_fd_of(t);
  return !soft_over(t) ? 0 : take_cancel(t) ? CANCELED : CLOSED;
}
static AWAY int64_t soft_other(int64_t io, task *t) { /* 0: `t` may wait now, and is perhaps at another thread */
  CALL(BINDS);
  if (!t_sched) return soft_alone(io, t);
  if (!t || t->io->self != io) {
    int32_t r = checks(io);
    return r ? r : 50;
  }
  if (soft_over(t)) return take_cancel(t) ? CANCELED : CLOSED;
  return 0;
}
/* The others go first once it went on without them for `STRAIGHT` calls or for `STRAIGHT_NS`. That is in front of a take, and behind a put: what it has in its hand
 * somebody may wait for, who would else wait for all of them.
 *
 * To read the clock takes as long as four of these calls. So that is done as its turn begins, and again with as many calls (`look`) as will take that long, going by those
 * before, but with twice as many as it knows of at most. One that has made all `STRAIGHT` of them by then does so in one turn of `SURE`. And one that waits in between does not
 * at all: `straight` begins anew with each wait, and each look in a turn that nobody saw begin makes the next one come later. So a task's first look is not with its first call
 * either (`LOOKS_WITH`).
 *
 * One that was quick may take long all of a sudden. Once its thread is known to have long turns (`ARE_LONG`) it looks in each call. */
#define SURE 8
/* `n`: it is a new one and has made so many calls. Its thread looked last before those, and where that was a moment ago they were quick, and it need not look with each: of many tasks
 * that make a few calls and are over each looks once. (One that waited for something else in between may have made some of them before that look. It finds out with twice as many.) */
static AWAY void soft_from(task *t, int32_t n) { /* by itself, since behind a turn of others this may be another thread, or one that has no tasks any more */
  sched *s = t_sched;
  if (!s) return;
  COUNTS(clocked);
  const int64_t now = turns_now();
  if (n && (uint64_t)(now - s->looked_at) < STRAIGHT_NS / 2) t->look = 2 * n;
  t->since = s->looked_at = now;
  t->turn = (uint32_t)s->switches;
}
static AWAY void soft_turn(task *t) {
  CALL(BINDS);
  sched *s = t_sched;
  if (!s || !t || !t->straight) return;
  const int32_t n = t->straight;
  int over = n >= STRAIGHT;
  if (over && t->sure) t->sure--;
  else if (t->since && t->turn == (uint32_t)s->switches) {
    COUNTS(clocked);
    const int64_t took = turns_now() - t->since, fit = took > 0 ? (int64_t)n * STRAIGHT_NS / took : STRAIGHT;
    int32_t most = 2 * n > t->look ? 2 * n : t->look;
    if (most > STRAIGHT) most = STRAIGHT;
    t->look = fit > most ? most : fit > 1 ? (int32_t)fit : 1;
    if (took >= STRAIGHT_NS) {
      turn_lasted(s, t->since);
      over = 1;
    }
    if (!over) return;
    t->sure = t->look == STRAIGHT ? SURE - 1 : 0;
  } else t->look = !t->since ? 1 : t->look < STRAIGHT / 2 ? 2 * t->look : STRAIGHT;
  s->turns_at -= n; /* see `chan_wait` */
  t->straight = 0;
  if (over) fiber_turn_spin();
  if (!over || !t->sure) soft_from(t, over || t->since ? 0 : n);
}
QUICK int soft_begin(int64_t io, task *t) { /* 1: `t` may wait now. 0: ask `soft_other`, and `soft_turn` */
  if (__builtin_expect(!t || t->io->self != io, 0)) return 0;
  const sched *s = TASKS(); /* whoever takes its tasks over keeps that for as long as this one is not over (`some_called`) */
  if (__builtin_expect(!s || ++t->straight >= t->look || ARE_LONG(s), 0)) return 0;
  return __builtin_expect(!soft_over(t), 1);
}
/* What comes from another thread often comes at once, and to be put to sleep and called again takes both of them far longer
 * than that. So one whose last value came from there looks on for as long as that would take, if its thread has nothing else
 * to do. When it was in vain it lets pass twice as many waits as the last time before it tries again: a thread to which
 * little comes sleeps, as it should. */
#ifdef _WIN32 /* the three share one word */
#define t_far (((int32_t *)(void *)my_word(MY_FAR))[0])
#define t_pass (((int16_t *)(void *)my_word(MY_FAR))[2])
#define t_vain (((int16_t *)(void *)my_word(MY_FAR))[3])
#else
static _Thread_local int32_t t_pass, t_vain; /* waits to let pass, the first one too; and how many the next time */
static _Thread_local int32_t t_far;
#endif
/* Whether two threads of this program may run at the same moment. If not, who looks on only keeps the other from coming. */
static _Atomic int32_t g_beside; /* the cores, once somebody asked */
static int side_by_side(void) {
  int32_t n = atomic_load_explicit(&g_beside, memory_order_relaxed);
  if (!n) atomic_store_explicit(&g_beside, n = usable_cores(), memory_order_relaxed);
  return n > 1;
}
static int known_beside(void) { return atomic_load_explicit(&g_beside, memory_order_relaxed) > 1; } /* and does not ask any file, so 0 as well if nobody has */
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_far_asks; /* so often a wait had to call this */
int32_t pion_aio_test_far_asks(void);
int32_t pion_aio_test_far_asks(void) { return atomic_load(&g_far_asks); }
#endif
static inline __attribute__((always_inline)) int was_robbed(const sched *s) { return s->seats && !s->nready && atomic_load_explicit(&s->seats->taken, memory_order_relaxed) > 0; }
static AWAY int may_look_far(const int stays) {
  const sched *s = t_sched;
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_far_asks, 1);
#endif
  const int far = t_far == FROM_FAR || (t_far && stays_here(stays));
  if (!far && (!was_robbed(s) || !AWAKE() || LASTS(s->seats->io) > LASTS_MOST || !side_by_side())) return 0;
  if (t_pass && t_pass--) return 0;
  if (can_go(s) || fresh_here(s) || atomic_load_explicit(&s->posted, memory_order_relaxed)) return 0;
  return far ? FROM_FAR : ROBBED;
}
/* What others took from this thread, and what does not last long, is as good as that. But first of all it is asked whether there
 * is something in the thread's hand: with several cores that is so in each wait of two tasks that talk to each other, and to
 * find that out behind a call took them 51 instructions more for each message, of 614 (`test_fresh_talks`). */
static inline __attribute__((always_inline)) int may_look_on(const int tasks, const int stays) { /* 0, FROM_FAR or ROBBED; `stays` as `stays_here` has it */
  const sched *s = MINE(tasks);
  return s && !soon_of(s) && (t_far || was_robbed(s)) ? may_look_far(stays) : 0;
}
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_looked;
int32_t pion_aio_test_looked(void);
int32_t pion_aio_test_looked(void) { return atomic_load(&g_looked); }
/* 0: as many as there are. Whoever asks for that has files open meanwhile, so it is asked here: the next thread that looks on may do so just when a test
 * counts what is open. */
void pion_aio_test_beside(int32_t cores);
void pion_aio_test_beside(int32_t cores) { atomic_store(&g_beside, cores ? cores : usable_cores()); }
#endif
static void look_on(channel *c, waiter *w) {
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_looked, 1);
#endif
  if (t_sched && t_sched->since) pace_of(t_sched); /* that is as good as a stop */
  int64_t from = now_ns();
  for (int64_t end = from + (w->up == FROM_FAR ? LOOK_ON_NS : AWAKE());;) {
    for (int i = 0; i < 32; i++) {
      if (atomic_load_explicit(&w->got, memory_order_acquire) != WAITING) { t_vain = 0; looked_on(from); return; }
      relax();
    }
    if (now_ns() >= end || (t_sched && (atomic_load_explicit(&t_sched->posted, memory_order_relaxed) || atomic_load_explicit(&t_sched->told, memory_order_relaxed)))) break;
  }
  t_pass = t_vain = t_vain ? t_vain < 1024 ? t_vain * 2 : t_vain : 1;
  looked_on(from);
  int own = enter(c, -1);
  w->up = 0; /* from here on it has to be called */
  leave_it(c, own);
}
QUICK void chan_woken(channel *c, waiter *w, int side) {
  get_up(w);
  t_far = w->far && side_by_side() ? w->far : NOT_FAR;
  /* Something else may have ended the wait at the same moment: nothing of this one may reach the next. */
  if (w->f && atomic_load(&t_sched->posted)) sched_posted(t_sched, w->f);
  if (w->told) arrive(c, w, side);
}
/* A call with `tasks` 1 came in through the gate alone, so it goes out by itself, whatever way it ends. */
#ifdef HELD
#define LEAVES(tasks) do { if ((tasks) > 0) gate_out(); } while (0)
#define LEAVES_AWAY(tasks) do { if ((tasks) > 0) goes_out(); } while (0) /* behind a wait */
#else
#define LEAVES(tasks) ((void)0)
#define LEAVES_AWAY(tasks) ((void)0)
#endif
static AWAY void chan_woken_away(channel *c, waiter *w, int side) { chan_woken(c, w, side); }
/* The same for a task as the last thing of a call: that asks for the thread, too. Mostly nothing is left to do, and a function that only finds that out saves no
 * registers. So what there may be to do is in one by itself. */
static AWAY void chan_woken_rare(channel *c, waiter *w, int side) {
  chan_woken(c, w, side);
  GATE_OUT();
}
static AWAY void chan_woken_out(channel *c, waiter *w, int side) {
  if (__builtin_expect((w->far | w->told) || atomic_load(&t_sched->posted), 0)) {
    chan_woken_rare(c, w, side);
    return;
  }
  t_far = NOT_FAR;
  GATE_OUT();
}
/* It goes on, and nobody seems to have woken it: 0, it has to wait again. Else its call is over, all of it is done, and
 * `got` is what it answers: its wake came just now, or it gives up. */
static AWAY int chan_vain(channel *c, waiter *w, int side, int64_t until, task *soft, int32_t *got) {
  bell b = {.own = enter(c, -1)};
  if ((*got = atomic_load_explicit(&w->got, memory_order_relaxed)) != WAITING) {
    leave_it(c, b.own);
    if (w->f && w->f->as) chan_woken_away(c, w, side);
    else chan_woken(c, w, side);
    return 1;
  }
  if (!(soft ? soft_over(soft) : until != FOREVER && now_ns() >= until)) {
    leave_it(c, b.own);
    return 0;
  }
  give_up(c, w, side);
  if (!soft && c->count) { /* it was left for one on its way, but this one is here */
    w->v = take_out(c);
    *got = 1;
    even_out(c, &b);
  }
  unlock_and_ring(c, &b);
  get_up(w);
  return 1;
}
/* A thread sleeps, also under a task in the middle of a release: all that its call does with the channel is still a part of what the thread does with its
 * tasks, but for the wait itself. Whether there are tasks is asked in here, or a compiler keeps the address for that behind the other waits of `chan_waits`. */
static __attribute__((noinline)) void whole_sleep(waiter *w, int64_t until) {
  if (!TASKS()) { waits_among(); thread_sleep(w, until); return; }
  waits_whole();
  thread_sleep(w, until);
  waited_whole();
}
/* It is in the ring and the lock is free. `until`: FOREVER, or when it gives up. `away`: it may come back on another thread,
 * so nothing here asks for the thread then (`pion_aio_move.h`). Without that a task is at a thread without `seats`, and waits for ever.
 * `tasks` as LEAVES has it: behind this comes the end of the call. */
QUICK int32_t chan_waits(channel *c, waiter *w, fiber *const f, int side, int64_t until, task *soft, const int away, const int tasks) {
  int32_t got;
  for (;;) {
    if ((got = atomic_load_explicit(&w->got, memory_order_acquire)) != WAITING) break;
    gap(5);
    if (away && until == FOREVER) fiber_wait(f, soft != NULL);
    else if (f && until == FOREVER) {
      if (soft) f->in_ring = ONLY_TIME;
      fiber_alone(t_sched);
    }
    else if (f) {
      f->firm = 1; /* a cancel wakes nobody, as with a thread */
      fiber_sleep(until);
      f->firm = 0;
    } else if (soft) { /* no descriptor left: it looks now and then */
      waits_among();
      if (w->fd < 0) gap(11);
#ifdef _WIN32
      if (w->fd < 0) Sleep(20);
      else if (WaitForSingleObject(file_of(w->fd), INFINITE) == WAIT_OBJECT_0) drain(w->fd);
#else
      struct pollfd p = {.fd = w->fd, .events = POLLIN};
      if (poll(&p, 1, w->fd < 0 ? 20 : -1) > 0) drain(w->fd);
#endif
    } else whole_sleep(w, until);
    gap(3);
    if ((got = atomic_load_explicit(&w->got, memory_order_acquire)) != WAITING) break;
    gap(9);
    if (chan_vain(c, w, side, until, soft, &got)) {
      LEAVES_AWAY(tasks);
      return soft ? got > 0 : got;
    }
  }
  if (away && tasks > 0) chan_woken_out(c, w, side);
  else if (away) chan_woken_away(c, w, side);
  else {
    chan_woken(c, w, side);
    LEAVES(tasks);
  }
  return got;
}
static AWAY int32_t chan_wait_away(channel *c, waiter *w, int side, int64_t until, task *soft) { return chan_waits(c, w, w->f, side, until, soft, 1, -1); }
/* The last thing that a call does here: with `tasks` 1 it is outside behind it. */
QUICK int32_t chan_wait(channel *c, waiter *w, int side, int64_t until, task *soft, const int tasks) {
  fiber *const f = w->f;
  if (tasks > 0 && !f) __builtin_unreachable();
  const int away = tasks && f && t_sched->seats;
  gap(1);
  task *t = t_task;
  if (t) { /* a task that is over may wait here too, while it lets go of its closure */
    if (away && t->straight > 1) t_sched->turns_at -= t->straight - 1; /* for `turns_over`: so often it used a `Channel` */
    t->straight = 0;
  }
  if (w->up) look_on(c, w);
  if (until == FOREVER) return away ? chan_waits(c, w, f, side, FOREVER, soft, 1, tasks) : chan_waits(c, w, f, side, FOREVER, soft, 0, tasks);
  int32_t got = chan_wait_away(c, w, side, until, soft);
  LEAVES_AWAY(tasks);
  return got;
}
/* 1: it goes into the line of its thread, which has no bit of its own (`bare_queue`). */
QUICK int waiter_new(waiter *w, int64_t v, task *soft, const int own, const int tasks, const int timed) {
  int bare = 0;
  sched *s = MINE(tasks);
  if (own && !s) __builtin_unreachable(); /* nobody else goes without the lock */
  w->f = s ? s->cur : NULL;
  if (s && !w->f) __builtin_unreachable();
  w->party = w->comes = !w->f ? THREADS : s->party;
  if (__builtin_expect(!w->party, 0)) {
    party_new(w);
    bare = !w->comes;
  }
  w->v = v;
  w->up = own ? 0 : may_look_on(tasks, timed); /* where only this thread has been so far, nothing comes from another one */
  w->far = w->told = 0;
#ifdef PION_AIO_TESTING
  if (soft) gap(10);
#endif
  w->fd = soft && !s ? atomic_load(&soft->wake_fd) : -1;
  lie_down(w, !w->f && !soft);
  atomic_store_explicit(&w->got, WAITING, memory_order_relaxed);
  return bare;
}

/* ---- The calls ---- */
/* Each of these two is made in several ways, so `own` and `tasks` are known where they are called. `own`: 1, this thread is at the channel already, and needs no
 * lock; -1, it is everybody's; -2, that too, and this thread has the lock already; 0, neither is known. `tasks`: 1, it came in through the gate alone, so this
 * thread has some, and it goes out by itself; 0, this thread has none; -1, neither is known. */
enum { NOT_AT_ALL = 0 };
QUICK int enter_for(channel *c, const int own, const int first, const int tasks, const int takes) { /* `first`: nobody has asked `enter_inside` yet */
  return own > 0 ? 1 : own < -1 ? 0 : own < 0 ? enter_everybodys(c) : (first && enter_inside(c, tasks)) || enter_locked(c, tasks, takes);
}
/* The running task goes on, and woke nobody. One whose thread has the channel for itself, now or soon, leaves that out: with one core there is no hand, and
 * else, if it is from before this thread had more, whoever looks sees to that (`soon_left`). */
QUICK void goes_on(const channel *c, const bell *b, const int own, const int tasks) {
  if (!b->own && !b->woke && tasks && (own < 0 || is_everybodys(c))) went_on(tasks);
}
#ifdef HELD
static int32_t bound_sends(channel *c, int64_t v, task *soft), bound_takes(channel *c, int64_t *out, task *soft);
#endif
static int32_t chan_send_alone(channel *c, int64_t v, task *soft), chan_recv_alone(channel *c, int64_t *out, int64_t until, task *soft);
QUICK int is_alone_there(const waiter *w) { return w->next == w && w->right == w; }
QUICK void given(channel *c, waiter *one, int64_t v) { /* the only one that waits to take */
  c->first[RECV] = NULL;
  c->there[RECV] = 0;
  one->v = v;
}
QUICK int32_t chan_sends(channel *c, int64_t v, int64_t until, task *soft, const int own, const int tasks) {
  waiter w;
  bell b = {0};
  if (own != -2 && c->objects && v && !soft) pion_rc_freeze((void *)(uintptr_t)v); /* `send_via` and `chan_send_locked` have done that, `send` not with every type */
  if (tasks <= 0 && own <= 0) gives_back(c);
  b.own = enter_for(c, own, until == NOT_AT_ALL, tasks, 0);
  int32_t r = c->closed ? 0 : c->count < c->most ? 1 : WAITING;
  waiter *one = c->first[RECV];
  if (r > 0 && one && !c->count && is_alone_there(one)) { /* two that take turns: as below, but shorter */
    if (c->objects && v) pion_rc_inc((void *)(uintptr_t)v);
    given(c, one, v);
    wake(one, 1, &b, tasks);
  } else if (r > 0) {
    put_in(c, v);
    if (!all_told(c, RECV, 0)) even_out(c, &b);
  }
  if (r != WAITING || until == NOT_AT_ALL || (soft && soft_over(soft))) {
    unlock_and_ring(c, &b);
    if (r > 0) goes_on(c, &b, own, tasks);
    if (r == WAITING && MINE(tasks)) { /* it may be asked again and again */
      fiber_turn_vain();
      LEAVES_AWAY(tasks);
    } else LEAVES(tasks);
    return soft ? r > 0 : r;
  }
#ifdef HELD
  if (tasks > 0 && is_bound(t_sched)) {
    leave_it(c, b.own);
    return bound_sends(c, v, soft);
  }
#endif
  if (!soft && (own > 0 || MINE(tasks)) && in_release()) { /* so the thread waits, as one without tasks, and looks for nothing that one of its own would bring */
    leave_it(c, b.own);
    r = chan_send_alone(c, v, NULL);
    LEAVES_AWAY(tasks);
    return r;
  }
  if (__builtin_expect(waiter_new(&w, v, soft, b.own, tasks, until != FOREVER), 0)) bare_queue(c, &w, SEND);
  else queue(c, &w, SEND);
  leave_it(c, b.own);
  return chan_wait(c, &w, SEND, until, soft, tasks);
}
QUICK int32_t takes(channel *c, int64_t *out, bell *b, const int own, const int tasks) { /* what lies there, and lets go of the channel */
  int64_t v = take_out(c);
  if (!all_told(c, SEND, 0)) even_out(c, b);
  unlock_and_ring(c, b);
  goes_on(c, b, own, tasks);
  if (out) *out = v;
  return 1;
}
/* Whether one that sends is on its way at this thread, and looks once it runs. */
static int one_comes(channel *c, const sched *s) {
  if (s->bare) return *bare_at(c, s->bare + EVENLY) != NULL;
  uint64_t coming = atomic_load_explicit(&c->coming[SEND], memory_order_relaxed);
  return coming & s->party && (coming & MORE || atomic_fetch_or(&c->coming[SEND], MORE) & s->party);
}
/* Whoever finds nothing takes what somebody waits to send. Not so if one is on its way at this thread: then it goes on as soon
 * as this task waits, and brings in much at once, which costs less than to call them one by one. (Where turns take long it does
 * not go on soon.) */
static __attribute__((noinline)) int32_t take_next(channel *c, int64_t *out, const sched *s) { /* a function of its own, or what lies there costs more to take */
  bell b = {0};
  if (s && !is_long_way(s) && one_comes(c, s)) return 0;
  next_in(c, &b);
  return c->count ? takes(c, out, &b, 0, -1) : 0;
}
/* By itself: a wait lies before it, and the address of a thread's own things may not be kept over that (`pion_aio_moved.py`). */
static AWAY void woke_just_now(const channel *c) {
  if (t_sched) return; /* in the middle of a release it only waited as one without tasks */
  t_woke_c = c;
  t_woke_at = now_ns();
}
QUICK int32_t chan_recvs(channel *c, int64_t *out, int64_t until, task *soft, const int own, const int tasks) {
  waiter w;
  int32_t step = tasks <= 0 && own <= 0 ? slow_step(c) : SLOW_NONE;
  const int mine = enter_for(c, own, until != FOREVER, tasks, 1);
  if (tasks <= 0 && own <= 0 && !mine && __builtin_expect(step != SLOW_NONE, 0)) slow_note(c, step);
  int32_t r = c->count ? 1 : c->closed ? 0 : WAITING;
  if (r > 0) {
    bell b = {.own = mine};
    takes(c, out, &b, own, tasks);
    LEAVES(tasks);
    return 1;
  }
  /* Those of a channel that is `mine` are all at this thread (`own_sort`), and come as soon as it has nothing else to do. */
  if (!mine && c->there[SEND] | (uintptr_t)c->behind && r && take_next(c, out, MINE(tasks))) {
    LEAVES(tasks);
    return 1;
  }
  if (!r || until == NOT_AT_ALL || (soft && soft_over(soft))) {
    leave_it(c, mine);
    if (r && MINE(tasks)) {
      fiber_turn_vain();
      LEAVES_AWAY(tasks);
    } else LEAVES(tasks);
    return soft ? r > 0 : r;
  }
#ifdef HELD
  if (tasks > 0 && is_bound(t_sched)) {
    leave_it(c, mine);
    return bound_takes(c, out, soft);
  }
#endif
  if (!soft && (own > 0 || MINE(tasks)) && in_release()) {
    leave_it(c, mine);
    r = chan_recv_alone(c, out, until, NULL);
    LEAVES_AWAY(tasks);
    return r;
  }
  if (__builtin_expect(waiter_new(&w, 0, soft, mine, tasks, until != FOREVER), 0)) bare_queue(c, &w, RECV);
  else queue(c, &w, RECV);
  leave_it(c, mine);
  if (own <= 0 && tasks <= 0 && !MINE(tasks) && pion_slab_idle) pion_slab_idle();
  if ((r = chan_wait(c, &w, RECV, until, soft, tasks)) > 0) {
    if (out) *out = w.v;
    if (tasks <= 0 && own <= 0 && !w.f) woke_just_now(c);
  }
  return r;
}

/* On a thread without tasks, or in the middle of a release. */
static __attribute__((noinline)) int32_t chan_send_alone(channel *c, int64_t v, task *soft) { return chan_sends(c, v, FOREVER, soft, 0, 0); }
static __attribute__((noinline)) int32_t chan_recv_alone(channel *c, int64_t *out, int64_t until, task *soft) { return chan_recvs(c, out, until, soft, 0, 0); }
/* `mine`: this thread is at it already, and needs no lock (`enter_own`). */
static __attribute__((noinline)) int32_t chan_send_mine(channel *c, int64_t v, task *soft) { return chan_sends(c, v, FOREVER, soft, 1, -1); }
static __attribute__((noinline)) int32_t chan_recv_mine(channel *c, int64_t *out, task *soft) { return chan_recvs(c, out, FOREVER, soft, 1, -1); }
#ifdef HELD
#ifndef __APPLE__
/* The same in a call. */
static __attribute__((noinline)) int32_t chan_send_inside(channel *c, int64_t v, task *soft) { return chan_sends(c, v, FOREVER, soft, 1, 1); }
static __attribute__((noinline)) int32_t chan_recv_inside(channel *c, int64_t *out, task *soft) { return chan_recvs(c, out, FOREVER, soft, 1, 1); }
/* Neither, by a look before: it is still to be sorted whose it is, or it is this thread's soon. And what `chan_send_shared`/`chan_recv_shared` leave to it. */
static __attribute__((noinline)) int32_t chan_send_locked(channel *c, int64_t v, task *soft);
static __attribute__((noinline)) int32_t chan_recv_locked(channel *c, int64_t *out, task *soft);
static __attribute__((noinline)) int32_t chan_send_first(channel *c, int64_t v, task *soft) {
  if (c->objects && v && !soft) pion_rc_freeze((void *)(uintptr_t)v);
  enter_locked(c, 1, 0);
  return chan_send_locked(c, v, soft);
}
static __attribute__((noinline)) int32_t chan_recv_first(channel *c, int64_t *out, task *soft) {
  enter_locked(c, 1, 1);
  return chan_recv_locked(c, out, soft);
}
/* Everybody's (or already locked by `first`), and this thread has the lock. */
static __attribute__((noinline)) int32_t chan_send_locked(channel *c, int64_t v, task *soft) { return chan_sends(c, v, FOREVER, soft, -2, 1); }
static __attribute__((noinline)) int32_t chan_recv_locked(channel *c, int64_t *out, task *soft) { return chan_recvs(c, out, FOREVER, soft, -2, 1); }
/* Of two that take turns one waits to take whenever the other one sends, and goes on next. That calls nobody. So whoever does it by itself, and leaves all else to
 * one of the above, saves no register for it. 0: it is something else, and nothing is done yet. */
QUICK int hands_over(channel *c, waiter *one, int64_t v) {
  sched *s = sure_of(NEAR_SCHED);
  fiber *f = one->f;
  if (c->count || !is_alone_there(one) || !f || f->on != s || !atomic_load_explicit(&f->loose, memory_order_relaxed) || f->is_long || !soon_quick(s)) return 0;
  given(c, one, v);
  wake_quickly(one, 1, s);
  return 1;
}
/* Everybody's. An object is told before the lock is taken that others will have it (`chan_sends`), and nobody waits at one that is closed (`shut`). */
static __attribute__((noinline)) int32_t chan_send_shared(channel *c, int64_t v, task *soft) {
  if (is_far(MY_SCHED) || c->objects || !lock_try(&c->mu)) return chan_send_first(c, v, soft);
  INSIDE(1);
  waiter *one = c->first[RECV];
  if (__builtin_expect(!one || !hands_over(c, one, v), 0)) return chan_send_locked(c, v, soft);
  leave_it(c, 0);
  gate_out_near();
  return 1;
}
static __attribute__((noinline)) int32_t chan_recv_wait_lock(channel *c, int64_t *out, task *soft) {
  lock_wait(&c->mu);
  INSIDE(1);
  return chan_recv_locked(c, out, soft);
}
static __attribute__((noinline)) int32_t chan_recv_shared(channel *c, int64_t *out, task *soft) {
  if (is_far(MY_SCHED)) return chan_recv_first(c, out, soft);
  if (__builtin_expect(!lock_try(&c->mu), 0)) return chan_recv_wait_lock(c, out, soft);
  INSIDE(1);
  return chan_recv_locked(c, out, soft);
}
/* This thread's, or nobody's yet. What one of two that take turns wants to take is never there, so it has to wait, and `chan_recv_inside` saves the registers for
 * that. Whoever calls these has asked whether the gate `is_far`. */
static __attribute__((noinline)) int32_t chan_send_own(channel *c, int64_t v, task *soft) {
  if (is_far(MY_SCHED) || !enter_called(c)) return chan_send_first(c, v, soft);
  if (__builtin_expect(c->objects || c->closed || c->count >= c->room, 0)) return chan_send_inside(c, v, soft);
  waiter *one = c->first[RECV];
  if (!one) put_here(c, v);
  else if (__builtin_expect(!hands_over(c, one, v), 0)) return chan_send_inside(c, v, soft);
  leave_it(c, 1);
  gate_out_near();
  return 1;
}
static __attribute__((noinline)) int32_t chan_recv_own(channel *c, int64_t *out, task *soft) {
  if (is_far(MY_SCHED) || !enter_called(c)) return chan_recv_first(c, out, soft);
  if (__builtin_expect(!c->count || !all_told(c, SEND, 1), 0)) return chan_recv_inside(c, out, soft);
  int64_t v = take_out(c);
  leave_it(c, 1);
  gate_out_near();
  if (out) *out = v;
  return 1;
}
#endif
/* The gate is shut. 1: that is over by now, and the task may be at another thread; else it goes on as on a thread without tasks. */
static AWAY int came_late(task *soft) {
  int back = comes_late(BINDS);
  goes_out();
  if (back == 3 && soft) wake_fd_of(soft);
  return back == 1;
}
static __attribute__((noinline)) int32_t chan_send(channel *c, int64_t v, task *soft);
static __attribute__((noinline)) int32_t chan_recv(channel *c, int64_t *out, task *soft);
/* A thread without tasks comes this way with each message, so it does nothing here but take back what it wrote. */
static __attribute__((noinline)) int32_t chan_send_late(channel *c, int64_t v, task *soft) {
  if (!HAS_TASKS()) { gate_leaves(); return chan_send_alone(c, v, soft); }
  return came_late(soft) ? chan_send(c, v, soft) : chan_send_alone(c, v, soft);
}
static __attribute__((noinline)) int32_t chan_recv_late(channel *c, int64_t *out, task *soft) {
  if (!HAS_TASKS()) { gate_leaves(); return chan_recv_alone(c, out, FOREVER, soft); }
  return came_late(soft) ? chan_recv(c, out, soft) : chan_recv_alone(c, out, FOREVER, soft);
}
#ifdef _WIN32
static __attribute__((noinline)) int32_t chan_send_far(channel *c, int64_t v, task *soft) {
  gate_known();
  return gate_in() ? chan_send_late(c, v, soft) : chan_send_first(c, v, soft);
}
static __attribute__((noinline)) int32_t chan_recv_far(channel *c, int64_t *out, task *soft) {
  gate_known();
  return gate_in() ? chan_recv_late(c, out, soft) : chan_recv_first(c, out, soft);
}
#endif
/* Each case is a function by itself, and these two save no register before they know which one it is. */
static __attribute__((noinline)) int32_t chan_send(channel *c, int64_t v, task *soft) {
  if (HOOKED()) return chan_sends(c, v, FOREVER, soft, 0, -1);
#ifdef _WIN32
  if (is_far(MY_GATE)) return chan_send_far(c, v, soft);
#endif
  gate_known();
  if (__builtin_expect(gate_in(), 0)) return chan_send_late(c, v, soft);
#ifndef __APPLE__
  uintptr_t its = whose_is(c);
  return its == EVERYBODY ? chan_send_shared(c, v, soft) : its & SO_FAR ? chan_send_first(c, v, soft) : chan_send_own(c, v, soft);
#else
  return chan_sends(c, v, FOREVER, soft, -1, 1);
#endif
}
static __attribute__((noinline)) int32_t chan_recv(channel *c, int64_t *out, task *soft) {
  if (HOOKED()) return chan_recvs(c, out, FOREVER, soft, 0, -1);
#ifdef _WIN32
  if (is_far(MY_GATE)) return chan_recv_far(c, out, soft);
#endif
  gate_known();
  if (__builtin_expect(gate_in(), 0)) return chan_recv_late(c, out, soft);
#ifndef __APPLE__
  uintptr_t its = whose_is(c);
  return its == EVERYBODY ? chan_recv_shared(c, out, soft) : its & SO_FAR ? chan_recv_first(c, out, soft) : chan_recv_own(c, out, soft);
#else
  return chan_recvs(c, out, FOREVER, soft, -1, 1);
#endif
}
/* It would wait among the others at a thread to which it is bound: see `helm_give`. */
static AWAY int gives_first(task *soft) {
  int stays = gives_to_wait();
  goes_out();
  if (!stays && soft) wake_fd_of(soft);
  return !stays;
}
static __attribute__((noinline)) int32_t bound_sends(channel *c, int64_t v, task *soft) { return gives_first(soft) ? chan_send_alone(c, v, soft) : chan_send(c, v, soft); }
static __attribute__((noinline)) int32_t bound_takes(channel *c, int64_t *out, task *soft) { return gives_first(soft) ? chan_recv_alone(c, out, FOREVER, soft) : chan_recv(c, out, soft); }
#else
static __attribute__((noinline)) int32_t chan_send(channel *c, int64_t v, task *soft) { return chan_sends(c, v, FOREVER, soft, 0, -1); }
static __attribute__((noinline)) int32_t chan_recv(channel *c, int64_t *out, task *soft) { return chan_recvs(c, out, FOREVER, soft, 0, -1); }
#endif

static void chan_drop(void *p) {
  channel *c = p;
  if (c->at == c->cells && !(c->objects && c->count)) return;
  known(c); /* in the child of a `fork` it may have been in the middle of a change */
  while (c->objects && c->count) {
    int64_t v = take_out(c);
    if (v) pion_rc_dec((void *)(uintptr_t)v);
  }
  ring_gone(c);
}
void *__wrap_pion_chan_new(int64_t most, int32_t objects) {
  if (most > INT64_MAX / 8) chan_fail(TOO_LONG);
  hear_forks(); /* as at an `Io`: a program may have channels alone */
  int64_t room = most > 0 && most < CELLS ? most : CELLS;
  channel *c = pion_alloc((uint32_t)(sizeof *c + (size_t)room * 8), TAG_CHANNEL, chan_drop);
  atomic_init(&c->mark, g_mark);
  lock_new(&c->mu);
  nobody_waits(c);
  chan_empty(c, room);
  c->most = most > 0 ? most : INT64_MAX;
  c->closed = 0;
  c->objects = objects != 0;
  pion_rc_freeze(c);
  return c;
}
/* Such a call is the last thing that the quick way does, or that one would need a stack for it. */
static __attribute__((noinline)) int32_t send_unknown(channel *c, int64_t v, task *soft) { return chan_send(known(c), v, soft); }
static __attribute__((noinline)) int32_t recv_unknown(channel *c, int64_t *out, task *soft) { return chan_recv(known(c), out, soft); }
QUICK int32_t send_here(void *ch, int64_t v, task *soft) {
  channel *c = ch;
  if (!is_known(c)) return send_unknown(c, v, soft);
  if (is_far(MY_SCHED)) return chan_send(c, v, soft);
  int own = enter_own(c);
  if (__builtin_expect(own && !c->objects && !c->closed && c->count < c->room && !c->first[RECV], 1)) {
    put_here(c, v);
    leave_it(c, 1);
    return 1;
  }
  if (own) return chan_send_mine(c, v, soft);
  return chan_send(c, v, soft);
}
int32_t __wrap_pion_chan_send(void *ch, int64_t v) { return send_here(ch, v, NULL); }
int32_t __wrap_pion_chan_try_send(void *ch, int64_t v) {
  CALL(NO_WAIT);
  return chan_sends(known(ch), v, NOT_AT_ALL, NULL, 0, -1);
}
QUICK int32_t recv_here(void *ch, int64_t *out, task *soft) {
  channel *c = ch;
  if (!is_known(c)) return recv_unknown(c, out, soft);
  if (is_far(MY_SCHED)) return chan_recv(c, out, soft);
  int own = enter_own(c);
  if (__builtin_expect(own && c->count && all_told(c, SEND, 1), 1)) {
    int64_t v = take_out(c);
    leave_it(c, 1);
    if (out) *out = v;
    return 1;
  }
  if (own) return chan_recv_mine(c, out, soft);
  return chan_recv(c, out, soft);
}
int32_t __wrap_pion_chan_recv(void *ch, int64_t *out) { return recv_here(ch, out, NULL); }
/* A cancel is told before the channel is looked at, or one that always finds room or a value would never hear of it. Behind `soft_other` the
 * task may be at another thread: so what comes then is a function by itself. */
static AWAY int32_t send_there(void *ch, int64_t v, task *t) { return send_here(ch, v, t); }
static AWAY int32_t recv_there(void *ch, int64_t *out, task *t) { return recv_here(ch, out, t); }
/* A thread without tasks stays one, whatever it waits for, and has no gate to pass: to go through the two above took it a third longer. */
static __attribute__((noinline)) int64_t puts_alone(int64_t io, void *ch, int64_t v, task *t) {
  int64_t r = soft_alone(io, t);
  if (r) return r;
  gap(16);
  return chan_send_alone(known(ch), v, t) ? 0 : FOREVER;
}
static __attribute__((noinline)) int64_t takes_alone(int64_t io, void *ch, int64_t *out, task *t) {
  int64_t r = soft_alone(io, t);
  if (r) return r;
  gap(16);
  return chan_recv_alone(known(ch), out, FOREVER, t) ? 0 : FOREVER;
}
static AWAY int64_t puts_there(int64_t io, void *ch, int64_t v, task *t) { /* the slow way, by itself: so the quick one keeps nothing on the stack for it */
  if (!HAS_TASKS()) return puts_alone(io, ch, v, t);
  int64_t r = soft_other(io, t);
  if (!r) { gap(16); r = send_there(ch, v, t) ? 0 : FOREVER; }
  soft_turn(t);
  return r;
}
static AWAY int64_t takes_there(int64_t io, void *ch, int64_t *out, task *t) {
  if (!HAS_TASKS()) return takes_alone(io, ch, out, t);
  soft_turn(t);
  int64_t r = soft_other(io, t);
  if (r) return r;
  gap(16);
  return recv_there(ch, out, t) ? 0 : FOREVER;
}
int64_t pion_aio_chan_send(int64_t io, void *ch, int64_t v) {
  task *t = t_task;
  if (soft_begin(io, t)) { gap(16); return send_here(ch, v, t) ? 0 : FOREVER; }
  return puts_there(io, ch, v, t);
}
int64_t pion_aio_chan_recv(int64_t io, void *ch, int64_t *out) {
  task *t = t_task;
  if (soft_begin(io, t)) { gap(16); return recv_here(ch, out, t) ? 0 : FOREVER; }
  return takes_there(io, ch, out, t);
}
int32_t __wrap_pion_chan_recv_timeout(void *ch, int64_t ms, int64_t *out) {
  _Static_assert(NO_WAIT == 0 && WAITS == 1, "else GCC makes a branch of it (`NEW_BLOCK`)");
  CALL(ms > 0 ? WAITS : NO_WAIT);
  int64_t until = ms <= 0 ? NOT_AT_ALL : now_ns() + (ms > INT64_MAX / 2000000 ? INT64_MAX / 2 : ms * 1000000);
  return chan_recvs(known(ch), out, until, NULL, 0, -1);
}
/* Takes what lies there and no more; those that wait to send then fill it again, as many as there is room for. */
int32_t __wrap_pion_chan_try_drain(void *ch, void *into, int64_t max) {
  CALL(NO_WAIT);
  channel *c = known(ch);
  array *a = into;
  bell b = {0};
  if (max <= 0) return 0;
  if (max > INT32_MAX) max = INT32_MAX;
  int32_t step = !t_sched ? slow_step(c) : SLOW_NONE;
  b.own = enter(c, -1);
  if (!b.own && __builtin_expect(step != SLOW_NONE, 0)) slow_note(c, step);
  if (!c->count && !c->closed) { /* as in `take_next` */
    while (c->first[SEND] && c->count < c->most) let_in(c, c->first[SEND], &b);
    bare_in(c, c->most, &b);
  }
  int64_t n = c->count < max ? c->count : max;
  for (int64_t i = 0; i < n; i++) {
    int64_t v = take_out(c);
    if (a->stride < 16) { pion_arr_push_owned(a, v); continue; }
    /* A flat structure lies in a box of its own until here. */
    void *to = a->len < a->cap ? (char *)a->data + (size_t)a->len * (size_t)a->stride : pion_arr_push_flat_grow(a);
    memcpy(to, (void *)(uintptr_t)v, (size_t)a->stride);
    a->len++;
    pion_rc_inc_mask(to, (uint32_t)a->objects);
    pion_rc_dec((void *)(uintptr_t)v);
  }
  int32_t r = n ? (int32_t)n : -c->closed;
  if (n) {
    while (c->first[SEND] && c->count < c->most) let_in(c, c->first[SEND], &b);
    if (c->first[RECV]) even_out(c, &b);
  }
  unlock_and_ring(c, &b);
  if (!r && t_sched) fiber_turn_vain();
  else goes_on(c, &b, 0, -1);
  return r;
}
void __wrap_pion_chan_close(void *ch) {
  CALL(NO_WAIT);
  channel *c = known(ch);
  bell b = {0};
  b.own = enter(c, -1);
  c->closed = 1;
  shut(c, &b);
  unlock_and_ring(c, &b);
}
#ifdef PION_AIO_TESTING
int32_t pion_aio_test_chan_slow(void *ch);
int32_t pion_aio_test_chan_slow(void *ch) { return known(ch)->slow; } /* while nobody is at it */
/* The first byte in which these two differ, but for where their values lie, and for what only counts while it is SO_FAR; -1: they are alike. */
int32_t pion_aio_test_chan_unlike(const void *a, const void *b);
int32_t pion_aio_test_chan_unlike(const void *a, const void *b) {
  for (size_t i = 0; i < sizeof(channel); i++) {
    const int left_out = (i >= offsetof(channel, at) && i < offsetof(channel, head)) || (i >= offsetof(channel, left) && i < offsetof(channel, bare));
    if (!left_out && ((const char *)a)[i] != ((const char *)b)[i]) return (int32_t)i;
  }
  return -1;
}
/* For the next call it is one from before the last `fork`. */
void pion_aio_test_chan_old(void *c);
void pion_aio_test_chan_old(void *c) { atomic_store(&((channel *)c)->mark, g_mark == g_marks ? g_mark + 1 : g_mark - 1); }
/* The tasks of one thread that wait here took long the last time, or (0) did not: on a machine where all takes long they may have. How many had, until now. */
int32_t pion_aio_test_took_long(void *ch, int32_t yes);
int32_t pion_aio_test_took_long(void *ch, int32_t yes) {
  CALL(NO_WAIT);
  channel *c = known(ch);
  bell b = {0};
  int32_t had = 0;
  b.own = enter(c, -1);
  waiter *first = c->first[SEND] ? c->first[SEND] : c->first[RECV], *w = first;
  while (w) {
    had += w->f->is_long;
    w->f->is_long = yes != 0;
    w = w->next == first ? NULL : w->next;
  }
  unlock_and_ring(c, &b);
  return had;
}
#endif
