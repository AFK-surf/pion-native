/* Tasks that are no threads: a stack of their own each, on the thread that opened the group or on one of those that the Io
 * has for its other cores (`seat`). A part of `pion_aio.c`, included once. EXPERIMENT, Linux and macOS on x86-64 and arm64.
 *
 * With one core a task never leaves its thread. So the thread's own state (Pion's owner of a count, `#thread_local`, what C
 * libraries keep there) is the right one by itself. With more it may go on elsewhere after a wait for its socket, and has the
 * first two for itself (`pion_aio_move.h`). A scheduler is its thread's, and needs no lock. What waits hands an entry
 * to the thread's ring and goes on with another task; the ring is asked when none can go on. The ring is io_uring
 * (`pion_aio_fiber_uring.h`), or on macOS what `pion_aio_fiber_kqueue.h` makes of a kqueue. `pion_aio_waits.h` does the same
 * for what Pion itself waits with. C code that sleeps holds up the whole thread, and `stall_watch` says so. */
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include "pion_aio_sanitize.h"
#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
#include <sanitizer/common_interface_defs.h>
#elif defined(__SANITIZE_THREAD__)
#include <sanitizer/tsan_interface.h>
#endif

typedef struct {
  void *sp, *bp, *ip;
} place;
/* Until when a task waits: see `timer_meld`. */
typedef struct {
  int64_t until;                /* 0: it is not among the thread's `timers` */
  fiber *child, *beside, *over;
} limit;
#ifdef __APPLE__
/* What a task waits for in a kqueue: a descriptor, a second one that says that it is over. */
typedef struct on_fd {
  struct on_fd *next, *prev;
  fiber *f;
  int fd, side; /* side: 0 to read, 1 to write, -1 not in use */
} on_fd;
typedef struct {
  on_fd fds[2];
} waits_for;
typedef struct {
  int fd; /* the kqueue, which is also what wakes the thread */
  int32_t broken, nchanges, nfds;
  struct kevent changes[256];
  on_fd *(*fds)[2]; /* by descriptor, who waits to read and to write, the last one: its `next` is the first */
} ring;
#endif
/* What a task runs on. It gets one when it begins and leaves it when it is over, so tasks that wait to begin need none, and
 * those that never wait have one after the other the same. This lies at its upper end. */
typedef struct stack {
  place at;       /* while nobody has it: in `fiber_main` */
  struct stack *next;
  char *low;      /* its guard, and above that `FIBER_ROOM` */
  void *shadow;   /* of ThreadSanitizer */
  uint32_t tid;   /* in Pion's runtime, of the tasks that have it, one after the other; 0: none of them needed one */
} stack;
struct fiber {
  place at;
  _Atomic(sched *) on; /* where it runs; until it begins others may take it */
  task *t, *of;   /* `t_task` and `t_group` while others run; `of`: the task it runs */
  group *g, *leaves; /* `leaves`: once its task is over, the group that waits until the closure is gone too */
  void (*run)(void *);
  void *closure;
#ifdef PION_AIO_TESTING
  int lone;
#endif
  fiber *next;    /* ready ones or idle ones */
  fiber *posted;  /* woken by another thread */
  fiber *before, *behind; /* `here`: those that run a task on this thread, once `waited` */
  int32_t res, in_ring; /* in_ring: 1 the kernel tells when it goes on, ONLY_TIME it waits for `lim` alone */
  limit lim;
  int32_t queued;
  int32_t led;    /* it was put in front of the others, see `fiber_first` */
  int32_t waited; /* the task has given up its turn once */
  int32_t firm;   /* what it waits for runs to its end, also when the task is canceled */
  stack *stack;   /* NULL: it has not begun, or it is a thread's own */
  /* `pion_aio_move.h` */
  uint32_t as;         /* whose its counts are: the `tid` of its stack, 0: the thread's */
  int32_t roams, moves; /* what it waits for lets it move: 1, only the kernel ends the wait, 2, only another task; it is on its way to another thread */
  _Atomic int32_t loose; /* with 2: its stack is at rest, so whoever wakes it may take it along, see `fiber_along` */
  int32_t stays;       /* so many reasons not to move */
  int32_t pace, due, step; /* what it does once it has woken somebody, see `pace_of`; so many wakes until that is measured again, and how many the last time */
  uint32_t nth;        /* the last round of its thread's in which it ran */
  int32_t nown, room_own;
  struct own *own;
  void *shadow;   /* of the sanitizers */
#ifdef __APPLE__
  waits_for w;
#endif
};
#if defined(__x86_64__)
#define relax() __builtin_ia32_pause()
#else
#define relax() __asm__ volatile("yield")
#endif
#ifdef __linux__
#include <linux/membarrier.h>
static int g_own_ok; /* whether `membarrier` is there. Written before `main` */
/* While the program has one thread this takes no time, later it would wait for all processors. */
static __attribute__((constructor)) void own_ask(void) { g_own_ok = !syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0); }
static int all_halt(void) { return !syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0); }
#define HALTS g_own_ok
#else
static int all_halt(void) { return 0; }
#define HALTS 0
#endif
struct sched {
  ring r;
  int wake_fd, armed;
  int32_t groups, unasked;
  int32_t batches; /* so many of its tasks wait for one: see `ring_ask` */
  int32_t nahead;               /* started here, only for here, and not begun */
  int32_t nready, owed;         /* so many can go on; so many do before the ring has to be asked again */
  int32_t nled;                 /* so many went in front since one had its turn from the queue */
  uint64_t fp;                  /* floating-point controls of this thread when its first group began */
  int64_t write_rest, write_watch; /* no write is done at once before the first, see `file_at_once` */
  int32_t far;                  /* the kernel tells of more at once than a turn has room for */
  _Atomic(fiber *) posted;
  _Atomic int32_t posting;      /* threads that still use this one's `wake_fd` for that */
  _Atomic int32_t told;         /* another thread canceled something here */
  _Atomic int32_t busy;         /* tasks that have begun here, or are about to, and are not over */
  _Atomic int32_t asleep;       /* in the ring */
  _Atomic int32_t rests;        /* it has nothing to do, and takes what it is given at once. Written with `mu` */
  _Atomic int32_t find;         /* `stall_watch`: somebody keeps what another thread could do */
  _Atomic int64_t beat;
  sched *next;                  /* all of them, for `stall_watch`, which owns the rest of this line and the next */
  int64_t seen;
  int32_t still;
  int64_t held_at;              /* the `beat` when something was in its hand */
  void *alt;                    /* the stack for `out_of_stack` */
  fiber first, *cur;            /* first: what the thread did before, on its own stack */
  fiber none;                   /* `cur` between two tasks */
  fiber idler;                  /* where the thread waits when a task is over and none can go on: nobody else gets a stack that is slept on */
  _Atomic(fiber *) soon;        /* what the running task woke last. It goes on next, unless that one does not stop, see `soon_over` */
  _Atomic(fiber *) robbed;      /* that one, once another thread has it. Written with `mu`, see `soon_take` */
  fiber *ready, *ready_last, *here;
  fiber *spare;                 /* of tasks that are over */
  fiber *starved, *starved_last; /* they would begin, but the system has no memory for a stack */
  int32_t nspare;
  stack *idle, *idle_last;
  int32_t nidle, unused;        /* so many of them nobody needed since `tidied` */
  int64_t tidied;
  char *room;                   /* and `nroom` places for more */
  int32_t nroom, nmade;
  fiber *timers;                /* whose time is over first */
  seat *seats;                  /* one for each Io with more cores that has a group here */
  _Atomic int32_t seated;       /* whether it has any, for `stall_watch` */
  int32_t odd;                  /* see `sched_next` */
  int64_t switches, enters;
  int64_t since;                /* while that is measured: when the running task woke somebody, see `pace_of` */
  int32_t calls;
  int32_t slow;                 /* the last turns took `QUICK_NS` or more each, on average, see `sched_share` */
  _Atomic int32_t turn;
  int64_t turns_at, turns_from, slept; /* where those are counted from, when that was, and how long since then no task ran */
  int64_t share_at;             /* `sched_share` is due once so many `switches` are over */
  int64_t door;                 /* `let_in` clients were taken since this one of the `switches` */
  int32_t let_in;
  uint32_t as;                  /* whose counts are this thread's now, see `fiber.as` */
  fiber *left;                  /* the one that stopped last, until the next one is on its own stack */
  pthread_mutex_t mu;           /* of `here`, since others may take a task from there (`fiber_along`, `woken_look`). A leaf */
  struct {
    int64_t since, busy, from;  /* when it began to measure, its own time then, its `switches` then */
    int64_t until;
    int32_t tasks, idle;        /* so many ran since then; so often there was nothing to do */
    uint32_t nth;
    int32_t give, hired;        /* so many are still to go to `to`, before `until` */
    int32_t uneven;             /* by the last measure it should have given some away */
    const seat *to;
    const io_t *io;
    _Atomic int64_t ns, told, given; /* a round, 0: it has time left; when that was measured; when somebody gave it tasks */
    _Atomic int32_t used;       /* of its time, in 1/1024 */
  } lap;
};
/* Of Pion's runtime. One that does not have them yet gets these, and then no task moves. */
extern uint64_t pion_rc_new_tid(void);
extern void pion_rc_set_tid(uint64_t tid);
#ifndef PION_AIO_TESTING
__attribute__((weak)) uint64_t pion_rc_new_tid(void) { return 0; }
__attribute__((weak)) void pion_rc_set_tid(uint64_t tid) { (void)tid; }
#endif
static uint64_t own_get(struct fiber *f, uint32_t *of, uint64_t (*init)(void), int32_t obj);
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
#define QUICK_NS 200000 /* everything takes longer there */
#else
#define QUICK_NS 5000 /* about what it takes to have another thread go on with something */
#endif
#ifndef FIBER_ROOM
#define FIBER_ROOM ((size_t)8 << 20) /* as a thread's: only what was used takes memory */
#endif
#define FIBER_GUARD ((size_t)1 << 20) /* below it, and wide, since a big frame may step over a narrow one */
#define FIBER_STACK (FIBER_GUARD + FIBER_ROOM)
#define FIBER_WARM 64  /* so many idle stacks are kept for good */
#define STACKS_AT_ONCE 64 /* at most, of which the system is asked for the room */
#define TIDY_AFTER 100000000 /* ns: a stack that nobody needed for so long goes back to the system, */
#define TIDY_NEXT 10000000   /* some every so often, */
#define TIDY_MOST 128        /* since each takes a microsecond or more */
#define SPARE 1024           /* so many of the small parts of a task are kept */
#define AHEAD 64             /* whoever started so many that have not begun lets them go first: ten thousand that are over soon
                              * then need the memory of these, and that lies in the cache */
#define STARVED 10000000     /* ns until a task tries again to get a stack */
#define ONLY_TIME 2
#define UD_BELL 1 /* 0: nobody asks; else the fiber */

/* The compiler keeps what it still needs on the stack, since every register is told to be lost. GCC would else look into
 * the function and keep in its caller what the list leaves out (`noipa`). */
#if defined(__has_attribute)
#if __has_attribute(noipa)
#define JUMP __attribute__((noinline, noipa))
#endif
#endif
#ifndef JUMP
#define JUMP __attribute__((noinline))
#endif
/* A wait from which a task may come back on another thread, and all behind it that asks for the thread: `pion_aio_move.h`. */
#define AWAY JUMP
#ifdef __aarch64__
#ifdef __APPLE__
#define X18 /* the system's own: no code there uses it */
#else
#define X18 "x18",
#endif
static JUMP void fiber_jump(place *from, place *to) {
  register place *a __asm__("x0") = from;
  register place *b __asm__("x1") = to;
  __asm__ volatile(
      "adr x17, 1f\n\tmov x16, sp\n\tstp x16, x29, [x0]\n\tstr x17, [x0, #16]\n\t"
      "ldp x16, x29, [x1]\n\tldr x17, [x1, #16]\n\tmov sp, x16\n\tbr x17\n"
      "1:\thint #36\n" /* `bti j` */
      : "+r"(a), "+r"(b)
      :
      : "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", X18 "x19", "x20",
        "x21", "x22", "x23", "x24", "x25", "x26", "x27", "x28", "x30", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8",
        "v9", "v10", "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25",
        "v26", "v27", "v28", "v29", "v30", "v31", "cc", "memory");
}
#else
static JUMP void fiber_jump(place *from, place *to) {
  __asm__ volatile(
      "leaq 1f(%%rip), %%rax\n\t"
      "movq %%rsp, 0(%%rdi)\n\tmovq %%rbp, 8(%%rdi)\n\tmovq %%rax, 16(%%rdi)\n\t"
      "movq 0(%%rsi), %%rsp\n\tmovq 8(%%rsi), %%rbp\n\tjmpq *16(%%rsi)\n"
      "1:\tendbr64\n"
      : "+D"(from), "+S"(to)
      :
      : "rax", "rbx", "rcx", "rdx", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "xmm0", "xmm1", "xmm2", "xmm3",
        "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "cc", "memory");
}
#endif
/* The tasks of one thread share its floating-point controls. C code must put them back before it waits or returns.
 * Reading them at every switch costs up to 7 ns on an EPYC. Look when the thread asks its ring, and when it leaves. */
static uint64_t fp_now(void) {
#ifdef __aarch64__
  uint64_t v;
  __asm__ volatile("mrs %0, fpcr" : "=r"(v));
  return v;
#else
  uint32_t sse;
  uint16_t x87;
  __asm__ volatile("stmxcsr %0\n\tfnstcw %1" : "=m"(sse), "=m"(x87));
  return (uint64_t)x87 << 32 | (sse & ~0x3fu); /* without what has happened, which a call may change */
#endif
}
static void fp_set(uint64_t v) {
#ifdef __aarch64__
  __asm__ volatile("msr fpcr, %0" : : "r"(v));
#else
  uint32_t sse = (uint32_t)v;
  uint16_t x87 = (uint16_t)(v >> 32);
  __asm__ volatile("ldmxcsr %0\n\tfldcw %1" : : "m"(sse), "m"(x87));
#endif
}
static void fp_check(const sched *s) {
  if (fp_now() == s->fp) return;
  fp_set(s->fp);
  static atomic_flag said = ATOMIC_FLAG_INIT;
  if (!atomic_flag_test_and_set(&said))
    fputs("aio: a task changed the floating-point controls of its thread. Restore them before waiting or returning.\n", stderr);
}
static void fiber_ready(fiber *f) {
  sched *s = f->on;
  if (f->queued) return;
  f->queued = 1;
  f->led = 0;
  s->nready++;
  f->next = NULL;
  if (s->ready) s->ready_last->next = f;
  else s->ready = f;
  s->ready_last = f;
}
/* A stack that was idle may come back on another thread. These are no part of whoever calls them: the compiler would keep
 * where a thread's own things are, from before. */
static JUMP void fiber_landed(void) {
  sched *s = t_sched;
  fiber *me = s->cur, *left = s->left;
  if (left) {
    s->left = NULL;
    atomic_store_explicit(&left->loose, 1, memory_order_release);
  }
#if defined(__SANITIZE_ADDRESS__)
  __sanitizer_finish_switch_fiber(me->shadow, NULL, NULL);
#endif
  t_task = me->t;
  t_group = me->g;
}
#if defined(__SANITIZE_ADDRESS__)
/* These run on while what the sanitizer has for this stack goes, so they must have nothing there. */
#define PLAIN __attribute__((noinline, no_sanitize_address))
static __attribute__((noinline)) void own_stack(void **low, size_t *n) {
#ifdef __APPLE__
  *n = pthread_get_stacksize_np(pthread_self());
  *low = (char *)pthread_get_stackaddr_np(pthread_self()) - *n;
#else
  pthread_attr_t a;
  pthread_getattr_np(pthread_self(), &a);
  pthread_attr_getstack(&a, low, n);
  pthread_attr_destroy(&a);
#endif
}
#else
#define PLAIN
#endif
static _Atomic int32_t g_starved; /* tasks that would begin, but have no stack, see `sched.starved` */
static stack *stack_get(sched *s);
static void stack_put(sched *s, stack *k);
static uint32_t tid_new(void);
/* From here on Pion counts for this one. */
static void counts_of(sched *s, const fiber *to) { if (to->as != s->as) pion_rc_set_tid(s->as = to->as); }
static void stack_lend(fiber *f, stack *k) {
  f->stack = k;
  if (!f->of->in->at) return; /* it never leaves this thread */
  if (!k->tid) k->tid = tid_new();
  f->as = k->tid;
}
/* Once it waits, whoever wakes it may take it along, so its thread does not sleep on its stack. Not once its task is over:
 * what it lets go of then may wait too, but nothing tells any more where it might go on. */
static int may_loose(const fiber *f) { return f->roams == 2 && f->as && f->of && !f->stays && !f->g; }
/* With several cores, just before `to` goes on in place of `me`. */
static inline __attribute__((always_inline)) void fiber_leaves(sched *s, fiber *me, fiber *to, int over) {
  if (to->nth != s->lap.nth && to != &s->idler) { to->nth = s->lap.nth; s->lap.tasks++; }
  counts_of(s, to);
  if (!over && may_loose(me)) s->left = me;
}
/* How long a task goes on once it has woken somebody, until it uses a `Channel` again or stops.
 * Below QUICK_NS whom it wakes may well wait for that, and comes along (`fiber_along`). Reading the clock costs a fifth of all
 * that two do who only talk to each other: so once a task is known to be quick that is measured after 1, 2, 4 wakes, and
 * then after each 64th. */
enum { UNKNOWN, QUICK_ONE, LONG_ONE };
static _Atomic int64_t zz[16];
static __attribute__((destructor)) void zz_out(void) {
  static const char *const as[] = {"along", "home", "laid", "halves", "taken", "unstuck", "calls", "slow+", "slow-", "far", "spins", "vain", "switches", "posted", "looks", "roused"};
  for (int i = 0; i < 16; i++) fprintf(stderr, "%s %lld%s", as[i], (long long)atomic_load(&zz[i]), i < 15 ? " " : "\n");
}
#define ZZ(i, n) atomic_fetch_add_explicit(&zz[i], n, memory_order_relaxed)
#ifndef ST_MOST
#define ST_MOST 64
#endif
static __attribute__((noinline)) void pace_of(sched *s) {
  fiber *me = s->cur;
  int quick = now_ns() - s->since < QUICK_NS;
  s->since = 0;
  me->step = !quick ? 0 : me->pace != QUICK_ONE ? 1 : me->step < ST_MOST ? 2 * me->step : ST_MOST;
  me->due = me->step;
  me->pace = quick ? QUICK_ONE : LONG_ONE;
}
/* The running task waited and goes on, with no switch in between: for what turns take (`turns_over`) that is one too. */
static void same_turn(sched *s) {
  s->turns_at--;
  s->share_at--;
}
/* `over`: the task is, and its stack is free for another one that begins. */
static PLAIN void fiber_go(sched *s, fiber *to, int over) {
  fiber *me = s->cur;
  if (to == me) { same_turn(s); return; }
  me->t = t_task;
  me->g = t_group;
  s->cur = to;
  s->switches++;
  atomic_store_explicit(&s->beat, s->switches, memory_order_relaxed);
#if defined(__SANITIZE_ADDRESS__)
  void **kept = over ? NULL : &me->shadow; /* NULL: what the sanitizer has for this stack goes too */
  if (over) me->shadow = NULL;
  void *low = to->stack ? to->stack->low + FIBER_GUARD : NULL;
  size_t n = FIBER_ROOM;
  if (!to->stack) own_stack(&low, &n);
  __sanitizer_start_switch_fiber(kept, low, n);
#elif defined(__SANITIZE_THREAD__)
  __tsan_switch_to_fiber(to->stack ? to->stack->shadow : to->shadow, 0);
#endif
  if (s->seats) fiber_leaves(s, me, to, over); /* else no task here ever leaves this thread, and all have its counts */
  fiber_jump(over ? &me->stack->at : &me->at, &to->at);
  fiber_landed();
}
static void ring_ask(sched *s, int64_t wait);
static void stacks_tidy(sched *s);
static void stacks_lack(void), stacks_share(sched *s);
static int starved_next(sched *s) { /* it tries again */
  fiber *f = s->starved;
  if (!f) return 0;
  s->starved = f->next;
  atomic_fetch_sub(&g_starved, 1);
  fiber_ready(f);
  return 1;
}
/* `wait`: so long until something came, at most, in ns; 0 not at all. */
static void sched_ask(sched *s, int64_t wait) {
  if (s->nidle > FIBER_WARM) {
    stacks_tidy(s);
    if (s->nidle > FIBER_WARM && (wait == FOREVER || wait > TIDY_AFTER)) wait = TIDY_AFTER;
  }
  if (s->starved) {
    if (wait == FOREVER || wait > STARVED) wait = s->idle ? 0 : STARVED;
  } else if (s->nidle && atomic_load(&g_starved)) stacks_share(s);
  fp_check(s);
  ring_ask(s, wait);
  starved_next(s);
}
#ifdef __APPLE__
static unsigned ring_ready(const ring *r);
#endif
static int fresh_begin(sched *s);
static int32_t woken_here(const sched *s);
static int sched_next(sched *s);
static void sched_idle(sched *s);
static void sched_busy(sched *s);
/* As with a batch: the ring is asked each turn, but not while a turn's worth can go on already. What it tells of is read
 * by the kernel then and there, and read long before its answer it costs a packet more. Yet once twice as many went on as
 * it told of last, it is asked: whoever answers fast would else go round and round. What it told of and did not fit in a
 * turn is taken as soon as there is room, or a few that never stop would keep it out for as long. */
static fiber *soon_of(const sched *s) { return atomic_load_explicit(&s->soon, memory_order_relaxed); }
/* Another thread may have it by now (`soon_rob`). That one writes `robbed`, has the system stop all others for a moment
 * (`membarrier`), and only then looks whether it still lies here. So whoever goes on behind that has either taken it before, or
 * sees `robbed`: a plain write and a look do. A locked instruction for each wake made two that only talk to each other a
 * tenth slower. */
static __attribute__((noinline)) fiber *soon_ask(sched *s, fiber *f) {
  pthread_mutex_lock(&s->mu); /* by then the other one knows whether it has it */
  if (atomic_load_explicit(&s->robbed, memory_order_relaxed) == f) f = NULL;
  atomic_store_explicit(&s->robbed, NULL, memory_order_relaxed);
  pthread_mutex_unlock(&s->mu);
  return f;
}
static inline __attribute__((always_inline)) fiber *soon_take(sched *s) {
  fiber *f = soon_of(s);
  if (!f) return NULL;
  if (__builtin_expect(!HALTS, 0)) return atomic_exchange(&s->soon, NULL);
  atomic_store_explicit(&s->soon, NULL, memory_order_relaxed);
  atomic_signal_fence(memory_order_seq_cst); /* the other half is `membarrier` */
  return __builtin_expect(atomic_load_explicit(&s->robbed, memory_order_relaxed) != NULL, 0) ? soon_ask(s, f) : f;
}
static int32_t can_go(const sched *s) { return s->nready + (s->seats ? (soon_of(s) != NULL) + woken_here(s) : 0); }
static int has_enough(sched *s) { return can_go(s) + (int32_t)ring_ready(&s->r) >= TURN && s->owed > 0; }
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_move_all;
#define MOVE_ALL() atomic_load_explicit(&g_move_all, memory_order_relaxed)
#else
#define MOVE_ALL() 0
#endif
static void sched_posted(sched *s, const fiber *but);
static void sched_look(sched *s) {
  if (s->seats && atomic_load_explicit(&s->posted, memory_order_relaxed)) sched_posted(s, NULL);
  if ((++s->unasked >= TURN && (can_go(s) < TURN || s->owed <= 0)) || MOVE_ALL()) sched_ask(s, 0);
}
static void is_brief(io_t *io, int32_t yes) {
  if (atomic_load_explicit(&io->brief, memory_order_relaxed) != yes) atomic_store_explicit(&io->brief, yes, memory_order_relaxed);
}
static void sched_share(sched *s);
enum { NOT_ALONG, ALONG, TO_TELL, IS_TOLD }; /* it stays at its thread, which is on that thread's list, and has to be told, or is */
static int fiber_along(fiber *f, io_t **call, int calm);
static void sched_rests(sched *s, int yes);
static void fiber_arrived(sched *s, fiber *f);
/* Every so often, and while it gives some away each time that the ring was asked: only then are there many to choose from. */
#define SHARES(s) ((s)->switches >= (s)->share_at || ((s)->lap.give > 0 && (s)->unasked <= 1) || MOVE_ALL())
/* What follows is the thread's own as long as it has no `seats`: no other one gives it a task or takes one from it. */
static void busy_add(sched *s, int32_t n) {
  if (s->seats) atomic_fetch_add_explicit(&s->busy, n, memory_order_relaxed);
  else atomic_store_explicit(&s->busy, atomic_load_explicit(&s->busy, memory_order_relaxed) + n, memory_order_relaxed);
}
static void here_add(sched *s, fiber *f) {
  if (s->seats) pthread_mutex_lock(&s->mu);
  f->before = NULL;
  if ((f->behind = s->here)) s->here->before = f;
  s->here = f;
  if (s->seats) pthread_mutex_unlock(&s->mu);
}
static void here_left(sched *s, fiber *f) { /* with its lock */
  if (f->before) f->before->behind = f->behind;
  else s->here = f->behind;
  if (f->behind) f->behind->before = f->before;
}
static void here_drop(sched *s, fiber *f) {
  if (s->seats) pthread_mutex_lock(&s->mu);
  here_left(s, f);
  if (s->seats) pthread_mutex_unlock(&s->mu);
}
/* The task gives up its turn for the first time, and from here on a cancel has to find it. One that never does is not on
 * that list: to go there and leave again took a tenth of all that such a task costs. */
static __attribute__((noinline)) void fiber_waits(sched *s, fiber *f) {
  f->waited = 1;
  here_add(s, f);
  is_brief(f->of->io, 0);
}
/* The same for one that the running task wakes, but it goes on as soon as that one stops, in front of all others: what it is
 * told of is still at hand, and a task that has begun gets done before the next one begins, which would only take its place in
 * the same queue and a stack for it. Those that wake each other would keep all others out like that, so at most so many go in
 * front for each turn that somebody has from the queue: of `n` that can go on each has its own within `n * (IN_A_ROW + 1)`
 * switches. */
#ifndef IN_A_ROW
#define IN_A_ROW TURN
#endif
static __attribute__((noinline)) PLAIN void fiber_other(sched *s, int over) {
  if (s->since) pace_of(s);
  if (!s->cur->waited && s->cur->of && !over) fiber_waits(s, s->cur); /* before the ring is asked: it may tell of a cancel */
  sched_look(s);
  if (s->seats) {
    if (SHARES(s)) sched_share(s);
    fiber *f = s->nled < IN_A_ROW ? soon_take(s) : NULL;
    if (f) {
      s->nled++;
      if (s->owed > 0) s->owed--;
      if (over) stack_put(s, s->cur->stack);
      fiber_go(s, f, over);
      return;
    }
    sched_next(s);
  }
  if (!s->ready && (over || may_loose(s->cur))) {
    if (over) stack_put(s, s->cur->stack);
    s->idler.at = s->idler.stack->at;
    fiber_go(s, &s->idler, over);
    return;
  }
  if (s->seats) {
    if (!s->ready) {
      int64_t from = now_ns();
      s->lap.idle++;
      sched_rests(s, 1);
      do sched_idle(s); while (!s->ready && !sched_next(s));
      sched_busy(s);
      sched_rests(s, 0);
      s->slept += now_ns() - from;
    }
  }
  fiber *f;
  for (;;) {
    while (!s->ready) sched_ask(s, FOREVER);
    f = s->ready;
    s->ready = f->next;
    f->queued = 0;
    s->nready--;
    if (!f->led) s->nled = 0;
    if (s->owed > 0) s->owed--;
    if (!f->run) break;
    if (!f->of->in->at) s->nahead--;
    if (over) { /* nothing of this stack is needed any more, so there is nothing to switch */
      fiber *me = s->cur;
      stack_lend(f, me->stack);
      s->cur = f;
      counts_of(s, f);
      s->lap.tasks++;
      f->nth = s->lap.nth;
      atomic_store_explicit(&s->beat, ++s->switches, memory_order_relaxed);
      t_task = f->t;
      t_group = f->g;
      return;
    }
    stack *k = stack_get(s);
    if (k) {
      stack_lend(f, k);
      f->at = k->at; /* where the one before left this stack */
      break;
    }
    f->next = NULL; /* it waits for another one to end */
    if (s->starved) s->starved_last->next = f;
    else s->starved = f;
    s->starved_last = f;
    if (!atomic_fetch_add(&g_starved, 1)) stacks_lack();
    if (!f->of->in->at) s->nahead++;
  }
  if (over) stack_put(s, s->cur->stack); /* still in use, but nobody takes it before `fiber_go` is through */
  fiber_go(s, f, over || s->cur == &s->idler); /* that one keeps nothing either */
}
/* The running one stops here until somebody calls `fiber_ready` for it. Whom it woke last goes on, if nothing else is due: that is
 * the way of two who only talk to each other. */
static PLAIN void fiber_next(sched *s, int over) {
  fiber *f;
  if (!soon_of(s) || over || s->since || !s->cur->waited || s->nled >= IN_A_ROW || s->unasked + 1 >= TURN || s->switches >= s->share_at || s->lap.give > 0 || MOVE_ALL() ||
      !(f = soon_take(s))) {
    fiber_other(s, over);
    return;
  }
  s->nled++;
  s->unasked++;
  if (s->owed > 0) s->owed--;
  fiber_go(s, f, 0);
}
static void fiber_park(sched *s) { fiber_next(s, 0); }
/* Lets the others go first. Whatever may go round without waiting calls it. */
static void fiber_turn(void) {
  sched *s = t_sched;
  sched_look(s);
  if (!s->ready && !soon_of(s) && !(s->seats && sched_next(s))) return;
  fiber_ready(s->cur);
  fiber_park(s);
}
/* The same before a client is taken, but not for each: with a crowd at the door every one of them would wait for a turn of all
 * that are in already. So many may come in a row as may be started in one. */
static void fiber_door(void) {
  sched *s = t_sched;
  if (s->door != s->switches) { s->door = s->switches; s->let_in = 0; }
  if (++s->let_in > AHEAD) fiber_turn();
}
static void op_cancel(fiber *f);
/* With the thread's `mu` where the task may be taken along (`fiber_along`): one of the two has it. From here on it stays, since
 * whoever woke it as well may be about to tell this thread. */
static void fiber_cancel(fiber *f) {
  if (!f->in_ring || f->firm) return;
  f->roams = 0;
  atomic_store_explicit(&f->loose, 0, memory_order_relaxed);
  op_cancel(f);
}
static void fiber_resume(fiber *f) {
  if (f->in_ring) op_cancel(f); /* it only waits for the time there */
  else fiber_ready(f);
}
static void fiber_front(sched *s, fiber *f) { /* it goes on now */
  f->queued = 1;
  f->led = 0;
  s->nready++;
  if (!(f->next = s->ready)) s->ready_last = f;
  s->ready = f;
}
static void fiber_first(fiber *f) {
  sched *s = t_sched;
  fiber *last = s->ready ? s->ready_last : NULL;
  if (f->queued) return;
  fiber_resume(f);
  if (!last || s->nled >= IN_A_ROW) return;
  s->nled++;
  f->led = 1;
  last->next = NULL;
  s->ready_last = last;
  f->next = s->ready;
  s->ready = f;
}
static int fiber_list(sched *s, fiber *f) {
  ZZ(13, 1); /* 1: the caller has to tell that thread, and then takes back `posting` */
  atomic_fetch_add(&s->posting, 1); /* once it is on the list that thread may go on, and be over, before it was woken */
  fiber *had = atomic_load(&s->posted);
  do f->posted = had; while (!atomic_compare_exchange_weak(&s->posted, &had, f));
  if (had) atomic_fetch_sub(&s->posting, 1); /* whoever came first does it, and the thread takes them all */
  return !had;
}
static void fiber_told(sched *s) {
#ifdef PION_AIO_TESTING
  if (atomic_load(&g_post_gap)) usleep((useconds_t)atomic_load(&g_post_gap));
#endif
  poke(s->wake_fd);
  atomic_fetch_sub(&s->posting, 1);
}
static void fiber_post(sched *s, fiber *f) {
  if (fiber_list(s, f)) fiber_told(s);
}
/* Whoever wakes one this way does it once for each time that one stops, see `parked`. What comes back is for `seats_told`,
 * once no lock is held; never for one that waits with `fiber_park` or `fiber_sleep`, since that one stays. */
static io_t *fiber_wake(fiber *f) {
  sched *s = f->on;
  io_t *call = NULL;
  switch (fiber_along(f, &call, 0)) {
  case NOT_ALONG:
    if (s == t_sched) fiber_resume(f);
    else fiber_post(s, f);
    break;
  case TO_TELL: fiber_told(s);
  }
  return call;
}
static void posted_lay(sched *s, fiber *f);
static void sched_posted(sched *s, const fiber *but) {
  for (fiber *f = atomic_exchange(&s->posted, NULL), *next; f; f = next) {
    next = f->posted;
    if (f->moves) fiber_arrived(s, f);
    if (f == but) continue;
    if (s->ready && s->seats && atomic_load_explicit(&f->loose, memory_order_relaxed)) posted_lay(s, f);
    else fiber_resume(f);
  }
}
/* Called by whoever cancels, with the Io's lock held. */
static void fiber_tell(task *t) {
  sched *s = t->fib->on;
  if (s == t_sched) {
    POST_GAP();
    pthread_mutex_lock(&s->mu);
    if (atomic_load(&t->fib->on) == s) fiber_cancel(t->fib); /* else somebody woke it and took it along */
    pthread_mutex_unlock(&s->mu);
  } else {
    atomic_store(&s->told, 1);
    poke(s->wake_fd);
  }
}
/* A signal came for this thread's ring. */
static void sched_heard(sched *s) {
  sched_posted(s, NULL);
  if (!atomic_exchange(&s->told, 0)) return;
  pthread_mutex_lock(&s->mu);
  for (fiber *f = s->here; f; f = f->behind)
    if (f->in_ring && f->of && (atomic_load(&f->of->cancel) == 1 || atomic_load(&f->of->io->closing))) fiber_cancel(f);
  pthread_mutex_unlock(&s->mu);
}
#if defined(PION_AIO_TESTING) && defined(__APPLE__)
static void (*_Atomic g_on_full)(void); /* as if the ring had no room left right now */
void pion_aio_test_on_full(void (*f)(void)) { atomic_store(&g_on_full, f); }
#endif
/* What a file does at once, see `file_at_once`. */
#define WRITE_LONG 1000000 /* ns */
#define WRITE_SMALL (64 << 10)
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_at_once, g_slow_write; /* so many went without the ring; how long one takes, in ms */
#define AT_ONCE() atomic_fetch_add(&g_at_once, 1)
#define SLOW_WRITE() atomic_load(&g_slow_write)
/* How many since it was asked last; from now on a write sleeps that long, or below 0 it is busy for 2 ms. */
int32_t pion_aio_test_switches(void);
int32_t pion_aio_test_switches(void) { return (int32_t)t_sched->switches; }
int32_t pion_aio_test_ready(void); /* and how many can go on */
int32_t pion_aio_test_ready(void) { return t_sched->nready; }
int32_t pion_aio_test_asks(int32_t *shown); /* how often the kernel was asked, and whether it shows when that is worth it */
int32_t pion_aio_test_asks(int32_t *shown) {
#ifdef __linux__
  *shown = t_sched->r.shown != NULL;
#else
  *shown = 0;
#endif
  return (int32_t)t_sched->enters;
}
int32_t pion_aio_test_at_once(int32_t slow);
int32_t pion_aio_test_at_once(int32_t slow) {
  atomic_store(&g_slow_write, slow);
  t_sched->write_rest = t_sched->write_watch = 0;
  return atomic_exchange(&g_at_once, 0);
}
#else
#define AT_ONCE() ((void)0)
#define SLOW_WRITE() 0
#endif
#ifndef OWN_ERRNO
#define OWN_ERRNO errno
#endif
#include "pion_aio_fiber_timers.h"
/* What each of the two rings has: `sched_ask`, `op_cancel`, `fiber_sleep` until a time, `fiber_poll` until something can be
 * read or written (0 or an error; `bell`: a second descriptor, or -1, that ends it too), `fiber_send`, `fiber_file`. */
#ifdef __APPLE__
#include "pion_aio_fiber_kqueue.h"
#else
#include "pion_aio_fiber_uring.h"
#endif

/* Why a wait ended that brought nothing: 0, it has to be tried again. */
static AWAY int32_t fiber_why(int32_t res, slot *s, io_t *io, task *t, int64_t deadline) {
  if (take_cancel(t)) return CANCELED;
  if (s ? is_closing(s) : io && atomic_load(&io->closing)) return CLOSED;
  if (t && atomic_load(&t->io->closing)) return CLOSED;
  if (deadline != FOREVER && now_ns() >= deadline) return TIMED_OUT;
  return res == -ECANCELED || res == -EINTR || res == -EAGAIN || res == -ETIME ? 0 : res;
}
#ifdef __APPLE__
static int bell_of(slot *s) { return s ? atomic_load(&s->bell) : -1; }
#else
#define bell_of(s) (-1)
#endif
static int32_t fiber_wait_fd(int fd, short events, slot *s, io_t *io, task *t, int64_t deadline) {
  for (;;) {
    int32_t e = fiber_why(0, s, io, t, FOREVER);
    if (e) return e;
    int32_t r = fd < 0 ? fiber_sleep(deadline) : fiber_poll(fd, events, bell_of(s), deadline);
    if (r >= 0) return s && is_closing(s) ? CLOSED : 0;
    if ((e = fiber_why(r, s, io, t, deadline))) return e;
  }
}
static AWAY int32_t recv_away(int fd, uint8_t *p, int32_t len) { return recv_now(fd, p, len); }
static int32_t fiber_recv(slot *s, task *t, uint8_t *p, int32_t len, int64_t deadline) {
  fiber *me = t_sched->cur;
  if (take_cancel(t)) return CANCELED; /* behind a wait `fiber_why` asks for that */
  for (;;) {
    int32_t n;
    me->roams = 1;
#ifndef __APPLE__
    if (!atomic_load(&me->on)->far) n = fiber_op(IORING_OP_RECV, s->fd, (uint64_t)(uintptr_t)p, (uint32_t)len, 0, 0, deadline);
    else
#endif
    { /* the kernel only waits, and it is read when its turn has come */
      n = fiber_poll(s->fd, POLLIN, -1, deadline);
      if (n >= 0) n = is_closing(s) ? 0 : recv_away(s->fd, p, len);
    }
    me->roams = 0;
    if (n > 0) return n;
    if (n == 0) return is_closing(s) ? CLOSED : 0;
    if ((n = fiber_why(n, s, NULL, t, deadline))) return n;
  }
}
/* Until `fd` of a batch has something, the time is over or the task was canceled: the caller looks which. */
static int32_t fiber_until(int fd, int64_t deadline) {
  t_sched->batches++;
  int32_t r = fiber_poll(fd, POLLIN, -1, deadline);
  t_sched->batches--;
  return r >= 0 || r == -ECANCELED || r == -EINTR || r == -EAGAIN ? 0 : r;
}
static AWAY int32_t fiber_nap(io_t *io, task *t, int64_t deadline) {
  fiber *me = t_sched->cur;
  me->roams = 1;
  int32_t r = fiber_wait_fd(-1, 0, NULL, io, t, deadline);
  me->roams = 0;
  return r;
}
static void fiber_rest(void) { fiber_sleep(now_ns() + 1000000); }
#include "pion_aio_hands.h"
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_asides;
int32_t pion_aio_test_asides(void);
int32_t pion_aio_test_asides(void) { return atomic_load(&g_asides); }
#endif
/* What sleeps in its own way (the system's resolver, `blocking`) gets a thread, and the task waits for that. With no
 * thread left it runs here, and holds up the others. */
static int32_t fiber_aside(int32_t (*f)(void *), void *with) {
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_asides, 1);
#endif
  aside a = {.f = f, .with = with, .who = t_sched->cur};
  if (hand_take(&a)) return f(with);
  fiber_park(t_sched); /* a cancel does not end it */
  if (a.leaves) hands_join(a.leaves);
  OWN_ERRNO = a.err;
  return a.r;
}
static void aside_run(aside *a) {
  aside_do(a);
  fiber_wake(a->who); /* and nothing of `a` from here on: who waits goes on */
}
#ifdef __APPLE__
/* The same on one of the few threads that the `Io` has for the files of its batches, for what ends soon. */
static int32_t fiber_pool(int64_t io, int32_t (*f)(void *), void *with) {
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_asides, 1);
#endif
  slot *s = pin(io, K_IO);
  if (!s) return CLOSED;
  aside a = {.f = f, .with = with, .who = t_sched->cur};
  op o = {.aside = &a};
  if (pool_add(s->p, &o)) a.r = f(with);
  else fiber_park(t_sched);
  unpin(s);
  return a.r;
}
#endif
typedef struct {
  const char *name, *service;
  const struct addrinfo *hints;
  struct addrinfo **out;
} lookup;
static int32_t look_up(void *v) {
  lookup *l = v;
  return ask_names(l->name, l->service, l->hints, l->out);
}
static int fiber_lookup(const char *name, const char *service, const struct addrinfo *hints, struct addrinfo **out) {
  return fiber_aside(look_up, &(lookup){name, service, hints, out});
}

/* ---- A task that needs more stack than it has ---- */
#ifdef __APPLE__
#define GUARD_HIT SIGBUS
#else
#define GUARD_HIT SIGSEGV
#endif
static struct sigaction g_hit_before;
static void out_of_stack(int sig, siginfo_t *what, void *context) {
  (void)context;
  const sched *s = t_sched;
  uintptr_t at = (uintptr_t)what->si_addr, low = s && s->cur->stack ? (uintptr_t)s->cur->stack->low : 0;
  if (low && at >= low && at < low + FIBER_GUARD) {
    static const char text[] = "aio: a task needs more stack than the 8 MiB it has (recursion without an end?)\n";
    if (write(2, text, sizeof text - 1) < 0) {}
  }
  sigaction(sig, &g_hit_before, NULL); /* it happens again, and ends the program as it always would */
}
static void watch_stacks(void) {
  struct sigaction now;
  /* Both kinds of handler lie in the same place; macOS says SA_SIGINFO where there is none. */
  if (sigaction(GUARD_HIT, NULL, &now) || now.sa_handler != SIG_DFL) return; /* somebody else's */
  g_hit_before = now;
  struct sigaction ours = {.sa_sigaction = out_of_stack, .sa_flags = SA_SIGINFO | SA_ONSTACK};
  sigemptyset(&ours.sa_mask);
  sigaction(GUARD_HIT, &ours, NULL);
}
#define ALT_STACK ((size_t)64 << 10)

/* ---- A task that holds up the others ----
 * It computes for long, or sleeps in something this library knows nothing of. Nothing can be done about it from outside,
 * but nobody should have to guess: one thread for the whole program looks once a second. */
#ifndef FIBER_STALL
#define FIBER_STALL 5
#endif
static pthread_mutex_t g_watch_lock = PTHREAD_MUTEX_INITIALIZER;
static sched *g_watched;
static int g_watching; /* there is such a thread: while it has something to look at. `g_watch_lock`, as all of that */
static _Atomic int32_t g_stalls;
/* Of nobody: tasks may begin on one thread and end on another, and a thread may need some again. */
static struct {
  stack *all;
  int32_t n, unused; /* so many nobody needed since `stall_watch` looked last */
} g_stacks;
static stack *stacks_unused(void);
static void stacks_free(stack *k);
#include "pion_aio_rings.h"
/* Once a second, but every `HELD_MOST` while a thread with several cores runs tasks: what a task woke waits for it, and when
 * that one does not stop, and nobody looks for something to do, nobody but this thread is there to see it (`soon_seen`). */
#define HELD_MOST 20000000 /* ns */
static _Atomic int32_t g_brisk;
static pthread_cond_t g_watch_call = PTHREAD_COND_INITIALIZER;
static void watch_briskly(void) { /* by a thread that has something to do again. Hardly ever: `soon_seen` takes it back */
  if (atomic_exchange(&g_brisk, 1)) return;
  pthread_mutex_lock(&g_watch_lock);
  pthread_cond_signal(&g_watch_call);
  pthread_mutex_unlock(&g_watch_lock);
}
#ifdef PION_AIO_TESTING
/* Whoever waits for what that thread does lets it look now. */
static _Atomic int g_look_now;
void pion_aio_test_look(void);
void pion_aio_test_look(void) {
  pthread_mutex_lock(&g_watch_lock);
  atomic_store(&g_look_now, 1);
  pthread_cond_signal(&g_watch_call);
  pthread_mutex_unlock(&g_watch_lock);
}
#define LOOK_NOW() atomic_load(&g_look_now)
#define LOOKS_NOW() atomic_store(&g_look_now, 0)
#else
#define LOOK_NOW() 0
#define LOOKS_NOW() ((void)0)
#endif
/* With `g_watch_lock`: until then, or until something changed. */
static void watch_until(int64_t at) {
#ifdef __APPLE__
  int64_t left = at - now_ns();
  if (left > 0) pthread_cond_timedwait_relative_np(&g_watch_call, &g_watch_lock, &(struct timespec){(time_t)(left / 1000000000), (long)(left % 1000000000)});
#else
  pthread_cond_timedwait(&g_watch_call, &g_watch_lock, &(struct timespec){.tv_sec = (time_t)(at / 1000000000), .tv_nsec = (long)(at % 1000000000)});
#endif
}
/* With `g_watch_lock`. A thread that sleeps looks what the others keep, when one of them seems to do so. */
static void soon_seen(void) {
  int kept = 0, runs = 0;
  atomic_store(&g_brisk, 0); /* first: whoever goes on then looks at it */
  for (sched *s = g_watched; s; s = s->next) {
    if (!atomic_load(&s->seated) || atomic_load(&s->rests)) continue;
    int64_t beat = atomic_load_explicit(&s->beat, memory_order_relaxed);
    int has = atomic_load(&s->soon) && !atomic_load(&s->robbed);
    runs = 1;
    kept |= has && s->held_at == beat;
    s->held_at = has ? beat : -1;
  }
  if (runs) atomic_store(&g_brisk, 1);
  for (sched *s = g_watched; kept && s; s = s->next)
    if (atomic_load(&s->rests)) { atomic_store(&s->find, 1); poke(s->wake_fd); }
}
static void *stall_watch(void *v) {
  (void)v;
  for (int more = 1; more;) {
    pthread_mutex_lock(&g_watch_lock);
    for (int64_t end = now_ns() + 1000000000, now; !LOOK_NOW() && (now = now_ns()) < end;) {
      int brisk = atomic_load(&g_brisk);
      if (brisk) soon_seen();
      watch_until(brisk && end - now > HELD_MOST ? now + HELD_MOST : end);
    }
    LOOKS_NOW();
    for (sched *s = g_watched; s; s = s->next) {
      int64_t beat = atomic_load_explicit(&s->beat, memory_order_relaxed);
      int32_t busy = atomic_load_explicit(&s->busy, memory_order_relaxed);
      s->still = busy && !atomic_load_explicit(&s->asleep, memory_order_relaxed) && beat == s->seen ? s->still + 1 : 0;
      s->seen = beat;
      if (s->still != FIBER_STALL) continue;
      atomic_fetch_add(&g_stalls, 1);
      fprintf(stderr, "aio: for %d s one task has held up its thread, with %d more on it. It sleeps in something that is not of "
              "this library, or computes without `io.check()`. Put that into `io.blocking`.\n", FIBER_STALL, busy - 1);
    }
    stack *rest = stacks_unused();
    rings_look();
    more = g_watching = g_watched || g_stacks.n || rings_left();
    pthread_mutex_unlock(&g_watch_lock);
    stacks_free(rest);
  }
  return NULL;
}
/* With `g_watch_lock`, by whoever has something for it to look at. 0: the system has no thread for that. */
static int watch_begin(void) {
  pthread_t th;
  pthread_attr_t a;
  sigset_t all, had;
  if (g_watching) return 1;
  if (pthread_attr_init(&a)) return 0;
#ifndef __APPLE__
  pthread_condattr_t c; /* nobody waits for it: also not in the child of a `fork`, though it may say so there */
  pthread_condattr_init(&c);
  pthread_condattr_setclock(&c, CLOCK_MONOTONIC);
  pthread_cond_init(&g_watch_call, &c);
  pthread_condattr_destroy(&c);
#endif
  pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&a, 128 << 10);
  sigfillset(&all);
  pthread_sigmask(SIG_SETMASK, &all, &had); /* the program's signals are for its own threads */
  g_watching = !pthread_create(&th, &a, stall_watch, NULL);
  pthread_sigmask(SIG_SETMASK, &had, NULL);
  pthread_attr_destroy(&a);
  return g_watching;
}

/* ---- Tasks ---- */
static int32_t fresh_add(seat *v, fiber *f, int waits);
static void task_gone(group *g);
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_mapped, g_stacks_left = -1; /* how many there are; how many more the system has, -1: no limit */
int32_t pion_aio_test_stacks(int32_t of_nobody), pion_aio_test_stacks_left(int32_t n);
int32_t pion_aio_test_stacks(int32_t of_nobody) {
  if (!of_nobody) return atomic_load(&g_mapped);
  pthread_mutex_lock(&g_watch_lock);
  int32_t n = g_stacks.n;
  pthread_mutex_unlock(&g_watch_lock);
  return n;
}
int32_t pion_aio_test_stacks_left(int32_t n) { return atomic_exchange(&g_stacks_left, n); }
#define MAPPED(n) atomic_fetch_add(&g_mapped, n)
#else
#define MAPPED(n) ((void)0)
#endif
static void tid_back(uint32_t tid);
static void own_drop(fiber *f);
static void stack_free(stack *k) {
  char *low = k->low;
  if (k->tid) tid_back(k->tid);
#if defined(__SANITIZE_THREAD__)
  __tsan_destroy_fiber(k->shadow);
#endif
#if defined(__SANITIZE_ADDRESS__)
  __asan_unpoison_memory_region(low, FIBER_STACK); /* it ends in the middle; GCC 11 keeps that for the next `mmap` */
#endif
  munmap(low, FIBER_STACK);
  MAPPED(-1);
}
static void stacks_free(stack *k) {
  for (stack *next; k; k = next) { next = k->next; stack_free(k); }
}
static stack *stacks_take(stack **from, int32_t n, stack **last) { /* the first `n`, of at least as many */
  stack *all = *from;
  *last = NULL;
  if (!n) return NULL;
  for (*last = all; --n; *last = (*last)->next) {}
  *from = (*last)->next;
  (*last)->next = NULL;
  return all;
}
static void stacks_leave(stack *all, stack *last, int32_t n) { /* to nobody */
  if (!all) return;
  pthread_mutex_lock(&g_watch_lock);
  watch_begin();
  last->next = g_stacks.all;
  g_stacks.all = all;
  g_stacks.n += n;
  pthread_mutex_unlock(&g_watch_lock);
}
/* Once a second, by `stall_watch`: those that nobody took since the last time. */
static stack *stacks_unused(void) {
  int32_t keep = g_watched ? FIBER_WARM : 0, n = g_stacks.unused < g_stacks.n - keep ? g_stacks.unused : g_stacks.n - keep;
  stack *last, *k = n > 0 ? stacks_take(&g_stacks.all, n, &last) : NULL;
  if (n > 0) g_stacks.n -= n;
  g_stacks.unused = g_stacks.n;
  return k;
}
/* The same for those of a thread that has more to do than that: a few at a time. */
static void stacks_tidy(sched *s) {
  int64_t now = now_ns();
  if (now < s->tidied) return;
  int32_t n = s->unused < s->nidle - FIBER_WARM ? s->unused : s->nidle - FIBER_WARM;
  if (n > TIDY_MOST) n = TIDY_MOST;
  s->tidied = now + (n == TIDY_MOST ? TIDY_NEXT : TIDY_AFTER);
  if (n > 0) {
    stack *last;
    stacks_free(stacks_take(&s->idle, n, &last));
    s->nidle -= n;
  }
  s->unused = s->nidle;
}
/* Another thread may keep idle ones, and sleep: it hears of it, and lets go of them. It is there while it is on that list. */
static void stacks_lack(void) {
  pthread_mutex_lock(&g_watch_lock);
  for (sched *s = g_watched; s; s = s->next) if (s != t_sched) poke(s->wake_fd);
  pthread_mutex_unlock(&g_watch_lock);
}
static void stacks_share(sched *s) {
  stacks_leave(s->idle, s->idle_last, s->nidle);
  s->idle = NULL;
  s->nidle = s->unused = 0;
}
static void stack_put(sched *s, stack *k) {
  if (s->seats && s->nidle >= 2 * FIBER_WARM) { /* for the thread that lacks them */
    stack *last, *all = stacks_take(&s->idle, FIBER_WARM, &last);
    stacks_leave(all, last, FIBER_WARM);
    s->nidle -= FIBER_WARM;
    if (s->unused > s->nidle) s->unused = s->nidle;
  }
  if (s->nidle++ == FIBER_WARM) { s->tidied = now_ns() + TIDY_AFTER; s->unused = 0; }
  if (!(k->next = s->idle)) s->idle_last = k;
  s->idle = k;
}
static void fiber_main(void);
#ifdef __APPLE__
#define STACK_FLAG 0
#else
#define STACK_FLAG MAP_STACK
#endif
/* A new one. The room for several is taken at once, twice as many each time; what lies there costs nothing yet. */
static stack *stack_map(sched *s) {
  if (!s->nroom) {
    int32_t n = s->nmade < 1 ? 1 : s->nmade < STACKS_AT_ONCE ? s->nmade : STACKS_AT_ONCE;
    char *m = MAP_FAILED;
    for (; n > 0 && m == MAP_FAILED; n = m == MAP_FAILED ? n / 2 : n)
      m = mmap(NULL, (size_t)n * FIBER_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | STACK_FLAG, -1, 0);
    if (m == MAP_FAILED) return NULL;
#ifndef __APPLE__
    madvise(m, (size_t)n * FIBER_STACK, MADV_NOHUGEPAGE); /* else each one could take 2 MiB */
#endif
    s->room = m;
    s->nroom = n;
  }
  char *m = s->room + (size_t)(s->nroom - 1) * FIBER_STACK; /* from above */
  if (mprotect(m, FIBER_GUARD, PROT_NONE)) return NULL;
  s->nroom--;
  s->nmade++;
  MAPPED(1);
  stack *k = (stack *)(void *)(m + FIBER_STACK - ((sizeof(stack) + 63) & ~(size_t)63));
  k->low = m;
  void **top = (void **)(void *)k - 2;
#ifdef __x86_64__
  *--top = NULL; /* where a caller would be */
#endif
  k->at = (place){top, NULL, (void *)(uintptr_t)fiber_main};
#if defined(__SANITIZE_THREAD__)
  k->shadow = __tsan_create_fiber(0);
#endif
  return k;
}
static stack *stack_try(sched *s) {
#ifdef PION_AIO_TESTING
  int32_t left = atomic_load(&g_stacks_left);
  if (!left) return NULL;
  if (left > 0) atomic_store(&g_stacks_left, left - 1);
#endif
  return stack_map(s);
}
static stack *stack_new(sched *s) {
  stack *k = stack_try(s);
  return !k && rings_give_way(ENOMEM) ? stack_try(s) : k;
}
/* A thread that opens groups all the time takes the one again that it, or another, left: made anew each time, those of
 * ThreadSanitizer end the program sooner or later. */
static struct { stack *all; int32_t n; } g_idlers; /* `g_watch_lock` */
static JUMP PLAIN void idler_once(void) { fiber_next(t_sched, 0); } /* its stack may come back on another thread */
static void idler_main(void) {
  fiber_landed();
  for (;;) idler_once();
}
static int idler_new(sched *s) {
  pthread_mutex_lock(&g_watch_lock);
  stack *k = g_idlers.all;
  if (k) { g_idlers.all = k->next; g_idlers.n--; }
  pthread_mutex_unlock(&g_watch_lock);
  if (!k) {
    if (!(k = stack_map(s)) && !(rings_give_way(ENOMEM) && (k = stack_map(s)))) return 0;
    k->at.ip = (void *)(uintptr_t)idler_main;
    MAPPED(-1); /* it is no task's */
  }
  s->idler.stack = k;
  s->fp = fp_now();
  atomic_store(&s->idler.on, s);
  return 1;
}
static void idler_leave(sched *s) {
  fp_check(s); /* a short group may never have asked the ring */
  stack *k = s->idler.stack;
  pthread_mutex_lock(&g_watch_lock);
  int keep = g_idlers.n < FIBER_WARM;
  if (keep) { k->next = g_idlers.all; g_idlers.all = k; g_idlers.n++; }
  pthread_mutex_unlock(&g_watch_lock);
  if (keep) return;
  MAPPED(1);
  stack_free(k);
}
static stack *stack_get(sched *s) {
  if (!s->idle) {
    pthread_mutex_lock(&g_watch_lock);
    int32_t n = g_stacks.n < FIBER_WARM ? g_stacks.n : FIBER_WARM;
    s->idle = stacks_take(&g_stacks.all, n, &s->idle_last);
    g_stacks.n -= n;
    if (g_stacks.unused > g_stacks.n) g_stacks.unused = g_stacks.n;
    pthread_mutex_unlock(&g_watch_lock);
    s->nidle = n;
  }
  stack *k = s->idle;
  if (!k) return stack_new(s);
  s->idle = k->next;
  if (--s->nidle < s->unused) s->unused = s->nidle;
  return k;
}
static void fiber_free(sched *s, fiber *f) {
  if (s->nspare >= SPARE) { free(f); return; }
  f->next = s->spare;
  s->spare = f;
  s->nspare++;
}
/* What is left to do once a task is over, and the next one. Apart from `fiber_once`: the compiler would use what that one knew
 * of the thread before, and the task may have come back on another. */
static AWAY sched *fiber_over(fiber *me) {
  sched *s = atomic_load(&me->on);
  pion_aio_task_end();
  pion_rc_dec(me->closure);
  me->closure = NULL;
  s->since = 0;
  if (me->room_own) own_drop(me);
  if (me->waited) here_drop(s, me);
  group *g = me->leaves;
  me->leaves = NULL;
  if (g) task_gone(g); /* from here on the group may be over, on another thread too */
  s->none.stack = me->stack;
  s->cur = &s->none;
  fiber_free(s, me);
  return s;
}
static AWAY PLAIN void fiber_done(fiber *me) { fiber_next(fiber_over(me), 1); }
/* One task. `JUMP`: a part of nobody, since the compiler would keep where the thread's own things are (arm64 has that in a
 * register), and the next task may have this stack on another thread. So nothing in here uses any of them behind `run`.
 * `PLAIN`, as `fiber_done`: nor what the sanitizer had for this stack, which by then belonged to another task. */
static JUMP PLAIN void fiber_once(void) {
  sched *s = t_sched;
  fiber *me = s->cur;
  void (*run)(void *) = me->run;
  me->run = NULL; /* it has begun */
  me->waited = 0;
  run(me->closure);
  fiber_done(me); /* comes back as another task */
}
static void fiber_main(void) {
  fiber_landed();
  for (;;) fiber_once();
}
/* NULL: there is no memory, not for a stack either. A task gets that only when it begins, which it can as soon as another
 * one is over: so its thread needs to be sure of one that is idle now. */
static fiber *fiber_new(sched *s) {
  if (!s->idle) {
    stack *k = stack_get(s);
    if (!k) return NULL;
    stack_put(s, k);
  }
  fiber *f = s->spare;
  if (f) {
    s->spare = f->next;
    s->nspare--;
    f->stack = NULL;
    f->shadow = NULL;
  } else if (!(f = calloc(1, sizeof *f))) return NULL;
  atomic_store_explicit(&f->on, s, memory_order_relaxed); /* nobody knows of it yet */
  return f;
}
static void fiber_give(fiber *f, task *t) {
  f->of = f->t = t;
  f->g = NULL;
  f->as = f->nth = 0;
  f->stays = f->pace = f->due = f->step = 0;
  t->fib = f;
}
/* It begins when the caller waits next, or somewhere else before that. Where it can only begin on this thread, the counts
 * of its closure stay this thread's own. */
static void fiber_start(fiber *f, void *run, void *closure, int waits) {
  f->run = (void (*)(void *))(uintptr_t)run;
  f->closure = closure;
  if (f->of->in->at) {
    pion_enter_mt();
    pion_rc_freeze(closure); /* by now: who takes it from here cannot, while this thread goes on */
    pion_rc_inc(closure);
    if (fresh_add(f->of->in->at, f, waits) >= AHEAD) fiber_turn();
    return;
  }
  pion_rc_inc(closure);
  sched *s = f->on;
  busy_add(s, 1);
  fiber_ready(f);
  if (++s->nahead >= AHEAD) fiber_turn();
}
static int32_t sched_enter(void) {
  sched *s = t_sched;
  if (!s) {
    if (!(s = calloc(1, sizeof *s))) return -ENOMEM;
    int32_t e = ring_begin(s);
    if (e < 0) { free(s); return e; }
    if (!idler_new(s)) {
      if (s->nroom) munmap(s->room, (size_t)s->nroom * FIBER_STACK);
      ring_end(s);
      free(s);
      return -ENOMEM;
    }
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, watch_stacks);
    stack_t had;
    if (!sigaltstack(NULL, &had) && (had.ss_flags & SS_DISABLE) && (s->alt = malloc(ALT_STACK)))
      sigaltstack(&(stack_t){.ss_sp = s->alt, .ss_size = ALT_STACK}, NULL);
    s->cur = &s->first;
    pthread_mutex_init(&s->mu, NULL);
    atomic_store(&s->first.on, s);
#if defined(__SANITIZE_THREAD__)
    s->first.shadow = __tsan_get_current_fiber();
#endif
    pthread_mutex_lock(&g_watch_lock);
    watch_begin(); /* else nobody says who holds up the others */
    s->next = g_watched;
    g_watched = s;
    pthread_mutex_unlock(&g_watch_lock);
    t_sched = s;
  }
  s->groups++;
  return 0;
}
static void sched_exit(void) {
  sched *s = t_sched;
  if (--s->groups) return;
#ifdef FIBER_STATS
  fprintf(stderr, "aio fibers: %lld switches, %lld enters\n", (long long)s->switches, (long long)s->enters);
#endif
  pthread_mutex_lock(&g_watch_lock);
  for (sched **at = &g_watched; *at; at = &(*at)->next)
    if (*at == s) { *at = s->next; break; }
  pthread_mutex_unlock(&g_watch_lock);
  idler_leave(s);
  stacks_leave(s->idle, s->idle_last, s->nidle); /* the next one to open a group may want them; else `stall_watch` gives them back */
  if (s->nroom) munmap(s->room, (size_t)s->nroom * FIBER_STACK);
  while (atomic_load(&s->posting)) sched_yield(); /* `fiber_post` */
  if (s->alt) sigaltstack(&(stack_t){.ss_flags = SS_DISABLE}, NULL);
  free(s->alt);
  ring_end(s);
  for (fiber *f = s->spare, *next; f; f = next) { next = f->next; free(f); }
  t_sched = NULL;
  pthread_mutex_destroy(&s->mu);
  free(s);
}
