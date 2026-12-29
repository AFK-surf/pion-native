/* Whether a thread is inside this library. A part of `pion_aio.c`, included once, right behind `t_sched`.
 *
 * While a task computes, or waits for something that the library knows nothing of, all others of its thread wait. Nobody can stop
 * it, but another thread can go on with all the others (`pion_aio_held.h`). Only not while the library runs at that thread, which
 * is in the middle of something with them. So a thread with tasks says where it is: inside, from the beginning of each call
 * of the program to its end, or outside.
 *
 * Each message of a `Channel` pays for both, so that is one instruction each on x86-64. There it is one word: who comes in adds 1
 * and is told by the same instruction whether that is below 0. Whoever wants the tasks writes GATE_SHUT where a 0 is, which says
 * outside, and has the system stop that thread for a moment (`membarrier`). That stops it before an instruction or behind one,
 * never within: so either it finds the gate shut when it comes in, or it was in already and wrote over that, and then nobody
 * takes anything. Windows does the same with `FlushProcessWriteBuffers`. Elsewhere on Linux these are two words: the thread writes the
 * first and then reads the second, the other one writes the second, has it stopped, and then reads the first. On macOS (and under
 * ThreadSanitizer) it is one word with an atomic add (`GATE_LOCKED`), so nobody ever suspends another thread (avoiding long-syscall
 * stalls and Rosetta instruction splits).
 *
 * No call that may wait is made within another one: whoever goes out says that nobody is in here any more, and so does each task
 * that goes on behind its wait, whatever others did at this thread in between. Only one that never waits may be a part of another one
 * (`BRIEF_CALL`), and leaves all as it was.
 *
 * What `in` says counts only at a thread whose tasks another one may take. Elsewhere one that waits for a `Channel` that its thread has
 * for itself does so without coming in, and whoever goes on then may think that it is inside, or not: that is all the same there.
 *
 * Who finds the gate shut asks with `g_watch_lock` what became of its tasks (`comes_late`). Nobody else opens it again, also
 * whoever shut it and then took nothing: that thread is slower by one lock, once. It is shut on a thread without tasks, too, so one
 * look tells both. */
#ifdef FIBERS
typedef struct {
  void *sp, *bp, *ip;
#ifdef _WIN32
  void *high, *limit, *low; /* the stack, as the thread's own block has it: `StackBase`, `StackLimit`, `DeallocationStack` */
#endif
} place;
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
#if defined(__x86_64__)
#define relax() __builtin_ia32_pause()
#else
#define relax() __asm__ volatile("yield")
#endif
#ifdef PION_AIO_TESTING /* what the others do until they are stopped a test does right there */
static void gap(int32_t at);
#define STOPS(call) (gap(31), (call))
#else
#define STOPS(call) (call)
#endif
#ifdef __linux__
#include <linux/membarrier.h>
static int g_own_ok; /* whether `membarrier` is there. Written before `main` */
/* While the program has one thread this takes no time, later it would wait for all processors. */
static __attribute__((constructor)) void own_ask(void) { g_own_ok = !syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0); }
static int all_halt(void) { return !STOPS(syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0)); }
#define HALTS g_own_ok
#define HELD 1 /* a thread can lose its tasks to another one on Linux (epoll, or io_uring with DEFER_TASKRUN) */
#elif defined(__APPLE__)
static int all_halt(void) { return 0; }
#define HALTS 0
#define HELD 1 /* a thread can lose its tasks to another one on macOS (kqueue), with an atomic gate */
#elif defined(_WIN32)
static int all_halt(void) { STOPS(FlushProcessWriteBuffers()); return 1; }
#define HALTS 1
#define HELD 1 /* and on Windows: a completion port belongs to no thread */
#else
static int all_halt(void) { return 0; }
#define HALTS 0
#endif
#endif

/* What a call that begins with `CALL` may do. BINDS: its task may have to stay at its thread from then on. TRIES: it may wait as well, but asks the
 * system first and mostly has not to. So one that is bound comes in with the others, and gives them away right before it waits (`waits_among`). The numbers
 * count: `x ? WAITS : NO_WAIT` must be no branch (`NEW_BLOCK`). */
enum { BINDS = -1, NO_WAIT, WAITS, TRIES };
#ifdef HELD
/* What a thread has of its own for that, whether it has tasks or not. */
typedef struct helm {
#ifdef _WIN32
  sched **sched;  /* where `t_sched` and the gate are, for whoever takes over from this thread: words of its block, and there as long as it is */
  int32_t *in;
#else
  sched *sched;   /* `t_sched`: here, so that an arm64 has to work out one address for both. First: GCC on x86-64 needs no address for that */
  int32_t in;     /* 0: outside; above 0: inside. Below 0 it is shut: GATE_SHUT, or a little more, once this thread came in and found out. Where
                   * there are two words: this thread is about to wait for the lock */
  int32_t shut;   /* where there are two words, that one */
#endif
  int32_t may;    /* another thread may take the tasks from here, or did so, and one still goes on here */
  int32_t alone;  /* in the child of a `fork`: the others of `held` are nowhere */
  fiber *held;    /* the task that goes on here, though its others are at another thread, or NULL */
  fiber *gives;   /* the same once it has left this thread, to go on where they are; */
  struct stack *drops; /* or once it is over: what it ran on */
  place rest;     /* where the thread's own stack is meanwhile, */
  void *shadow;   /* what the sanitizers have for it, */
  uint64_t fp;    /* its floating-point controls, */
  void *alt;      /* and its stack for `out_of_stack` */
#ifdef __APPLE__
  struct aside *aside; /* `t_aside`: here too, so checking `t_sched`, `t_aside`, and the gate needs one TLS call on macOS */
#endif
#ifdef __linux__
  ring old_ring;  /* abandoned io_uring of this thread, to cancel and keep once it returns (fd < 0 if none) */
  int32_t old_ops; /* so many tasks waited in it whose operations the kernel still has */
  struct helm *old_next; /* list `g_old_rings`, under `g_watch_lock`, so `fork` closes every thread's abandoned ring */
#endif
} helm;
#ifdef _WIN32
/* The gate is a word of the thread's own block there (`my_word`). It begins as 0 at every thread, which has to mean that it is shut and has no
 * tasks: so below 0 it is open, and 0 or more says that it is shut. */
#define GATE_SHUT 0
#define GATE_OPEN INT32_MIN
#define IS_SHUT(in) ((in) >= 0)
#define IF_SHUT "jns"
#define MY_IN (*(int32_t *)(void *)my_word(MY_GATE))
#define GATE_WORD "%%gs:%0"
#define GATE_AT(place) (*(int32_t *)(void *)(int64_t)(place)) /* for `GATE_WORD` alone: that is no address without its `gs` */
#define THE_GATE GATE_AT(my_place(MY_GATE))
#define IN_OF(h) (*(h)->in)
#define SCHED_OF(h) (*(h)->sched)
/* And only a thread whose tasks another one may take has a `helm`, on its stack. A `_Thread_local` would be a call each time, and GCC's opens an event
 * for each thread that asks for one. The others all have this one, where nobody ever writes. */
static const helm g_no_helm = {0};
static inline __attribute__((always_inline)) helm *my_helm(void) {
  helm *h = *my_word(MY_HELM);
  return h ? h : (helm *)(uintptr_t)&g_no_helm;
}
static void helm_gone(const helm *h) { (void)h; *my_word(MY_HELM) = NULL; }
/* At the beginning of such a thread. */
#define HELM_HERE() helm helm_ __attribute__((cleanup(helm_gone))) = {.sched = &t_sched, .in = &MY_IN}; *my_word(MY_HELM) = &helm_
#define t_helm (*my_helm())
#else
#define GATE_SHUT INT32_MIN
#define GATE_OPEN 0
#define IS_SHUT(in) ((in) < 0)
#define IF_SHUT "js"
#define MY_IN t_helm.in
#define GATE_WORD "%0" /* the gate as an instruction has it, and what this is there */
#define THE_GATE t_helm.in
#define IN_OF(h) (h)->in
#define SCHED_OF(h) (h)->sched
#define HELM_HERE() ((void)0)
#ifdef __linux__
static _Thread_local helm t_helm = {.in = GATE_SHUT, .shut = 1, .old_ring = {.fd = -1}};
static _Atomic int32_t g_rings_left; /* how many threads currently hold an abandoned `old_ring` */
static helm *g_old_rings; /* under `g_watch_lock`: every `helm` with `old_ring.fd >= 0` */
#else
static _Thread_local helm t_helm = {.in = GATE_SHUT, .shut = 1};
#endif
#if defined(PION_AIO_CHECKED) && defined(__linux__) && defined(__aarch64__)
/* With a sanitizer GCC works out on arm64 where these are before `comes_in` already, and keeps that: the tool is told of each look by a call, so it has the
 * address over a call anyway. Behind `comes_in` the task may be at another thread, and would go on in the group of whoever runs at the old one. So there
 * each look asks anew. As `pionc` compiles this (-O2) GCC does no such thing, and `pion_aio_moved.py` looks at both. The `asm` is for clang: it knows no
 * `noipa`, would see that such a function always answers the same, and ask only once. */
static AWAY helm *helm_now(void) { helm *p = &t_helm; __asm__ volatile("" : "+r"(p)); return p; }
static AWAY task **task_now(void) { task **p = &t_task; __asm__ volatile("" : "+r"(p)); return p; }
static AWAY group **group_now(void) { group **p = &t_group; __asm__ volatile("" : "+r"(p)); return p; }
static AWAY struct aside **aside_now(void) { struct aside **p = &t_aside; __asm__ volatile("" : "+r"(p)); return p; }
#define t_helm (*helm_now())
#define t_task (*task_now())
#define t_group (*group_now())
#define t_aside (*aside_now())
#endif
#define t_sched t_helm.sched
#endif
#ifdef __APPLE__
#define t_aside t_helm.aside
#endif
#if defined(__SANITIZE_THREAD__) || defined(__APPLE__)
#define GATE_LOCKED 1 /* with one locked instruction instead: TSan knows nothing of `membarrier`, and macOS avoids `thread_suspend` stalls and Rosetta splits */
#endif
#if defined(GATE_LOCKED) || defined(_WIN32) || (defined(__x86_64__) && !defined(__SANITIZE_ADDRESS__)) /* so that one runs what arm64 has, too */
#define ONE_WORD 1
#endif
#ifdef PION_AIO_TESTING
static _Thread_local int32_t t_hooked; /* it does what a test wants done in the middle of a call, with this library maybe */
static AWAY void hooked(int32_t n) { t_hooked += n; }
#define HOOKED() (t_hooked > 0)
static AWAY void gate_known(void);
#ifndef __APPLE__
static AWAY void gate_known_its(int in_a_call);
#endif
#else
#define HOOKED() 0
#define gate_known() ((void)0)
#define gate_known_its(in_a_call) ((void)0)
#endif
static inline __attribute__((always_inline)) int gate_in(void) { /* 1: it is shut */
#ifdef GATE_LOCKED
  return IS_SHUT(__atomic_fetch_add(&t_helm.in, 1, __ATOMIC_SEQ_CST));
#elif defined(ONE_WORD)
  __asm__ goto("addl $1, " GATE_WORD "\n\t" IF_SHUT " %l1" : : "m"(THE_GATE) : "cc", "memory" : shut);
  return 0;
shut:
  return 1;
#else
  __atomic_store_n(&t_helm.in, 1, __ATOMIC_RELAXED);
  atomic_signal_fence(memory_order_seq_cst); /* the other half is `membarrier` */
  return __atomic_load_n(&t_helm.shut, __ATOMIC_RELAXED);
#endif
}
/* What this thread's tasks belong to, asked from outside: another thread may take them just then. */
#define TASKS() __atomic_load_n(&t_sched, __ATOMIC_ACQUIRE)
/* Whether this thread runs a task, or did something before that had tasks started here. */
#define HAS_TASKS() (TASKS() || t_helm.held)
/* The task goes out, at a thread that has tasks. Only where it cannot have changed its thread since it came in: a compiler may know from
 * there where `t_helm` is. */
static inline __attribute__((always_inline)) void gate_out(void) {
#ifdef GATE_LOCKED
  __atomic_store_n(&t_helm.in, 0, __ATOMIC_RELEASE);
#elif defined(ONE_WORD)
  __asm__ volatile("movl %1, " GATE_WORD : "=m"(THE_GATE) : "i"(GATE_OPEN) : "memory"); /* the same, but GCC works out an address first for that */
#else
  atomic_signal_fence(memory_order_seq_cst);
  __atomic_store_n(&t_helm.in, 0, __ATOMIC_RELAXED); /* what it wrote before may be seen later than this: `gate_shut` sees to that */
#endif
}
#ifdef _WIN32 /* the same once `is_far` has said no */
static inline __attribute__((always_inline)) void gate_out_near(void) { __asm__ volatile("movl %1, " GATE_WORD : "=m"(GATE_AT(g_words[MY_GATE])) : "i"(GATE_OPEN) : "memory"); }
#else
#define gate_out_near gate_out
#endif
/* The same at any thread: where it is shut it stays so. Either way only what tells the two apart is left (INT32_MIN), which one of them is. */
static inline __attribute__((always_inline)) void gate_leaves(void) {
#ifdef GATE_LOCKED
  __atomic_store_n(&t_helm.in, __atomic_load_n(&t_helm.in, __ATOMIC_RELAXED) & INT32_MIN, __ATOMIC_RELEASE);
#elif defined(ONE_WORD)
  __asm__ volatile("andl %1, " GATE_WORD : "+m"(THE_GATE) : "i"(INT32_MIN) : "cc", "memory");
#else
  gate_out();
#endif
}
static AWAY void goes_out(void) { gate_leaves(); }
/* It found the gate shut, and is about to wait for the lock (1), or was, and has none (0). */
static inline void gate_waits(int yes) {
#ifdef ONE_WORD
  (void)yes;
#else
  __atomic_store_n(&t_helm.in, yes ? -1 : 1, __ATOMIC_RELEASE);
#endif
}
/* This thread has tasks, and is inside. With `g_watch_lock` where another one may know of them. */
static AWAY void gate_opens(void) {
  __atomic_store_n(&MY_IN, GATE_OPEN + 1, __ATOMIC_RELAXED);
#ifndef _WIN32
  __atomic_store_n(&t_helm.shut, 0, __ATOMIC_RELAXED);
#endif
}
/* It has none any more. `in`: it is in a call. */
static AWAY void gate_closes(int in) {
#ifdef ONE_WORD
  __atomic_store_n(&MY_IN, GATE_SHUT + in, __ATOMIC_RELAXED);
#else
  __atomic_store_n(&t_helm.in, in, __ATOMIC_RELAXED);
  __atomic_store_n(&t_helm.shut, 1, __ATOMIC_RELAXED);
#endif
}
/* Another thread, with `g_watch_lock`. 1: that one is outside, or about to come in and waits for the lock, so it is at none of its
 * tasks before that is free. One that calls again and again is seldom outside, so this tries for some µs. */
static int gate_shut(helm *h) {
#ifdef ONE_WORD
  for (int i = 0; i < 100; i++) {
    int32_t at = GATE_OPEN;
    if (__atomic_compare_exchange_n(&IN_OF(h), &at, GATE_SHUT, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
#ifdef GATE_LOCKED
      return 1;
#else
      return all_halt() && IS_SHUT(__atomic_load_n(&IN_OF(h), __ATOMIC_ACQUIRE)); /* else it came in just then and wrote over it */
#endif
    }
    if (IS_SHUT(at)) return 1; /* since an earlier look */
    relax();
  }
#else
  if (!__atomic_exchange_n(&h->shut, 1, __ATOMIC_SEQ_CST) && !all_halt()) return 0;
  for (int i = 0; i < 100; i++) {
    if (__atomic_load_n(&h->in, __ATOMIC_ACQUIRE) <= 0) return all_halt(); /* once more: now all is to be seen that it wrote before that */
    relax();
  }
#endif
  return 0;
}
#ifdef PION_AIO_TESTING
/* With `g_watch_lock`: somebody is about to take the tasks of that thread. */
static void gate_known_shut(const helm *h) {
#ifdef ONE_WORD
  if (IS_SHUT(__atomic_load_n(&IN_OF(h), __ATOMIC_RELAXED))) return;
#else
  if (__atomic_load_n(&h->shut, __ATOMIC_RELAXED)) return;
#endif
  say_last("aio: a thread loses its tasks, though its gate is open\n");
}
/* `gate_shut` by itself, at the gate of a thread that there is not (`test_held_gate`). What that one says: 0 outside, 1 inside, 2 about to wait for the lock,
 * and 8 more where it is shut. */
static helm g_lone_gate;
void pion_aio_test_gate_set(int32_t is) {
#ifdef _WIN32
  static int32_t in;
  g_lone_gate.in = &in;
#endif
#ifdef ONE_WORD
  __atomic_store_n(&IN_OF(&g_lone_gate), is & 8 ? GATE_SHUT + (is != 8) : GATE_OPEN + is, __ATOMIC_RELEASE);
#else
  __atomic_store_n(&g_lone_gate.in, (is & 3) == 2 ? -1 : is & 3, __ATOMIC_RELEASE);
  __atomic_store_n(&g_lone_gate.shut, is >> 3, __ATOMIC_RELEASE);
#endif
}
int32_t pion_aio_test_gate_is(void) {
  int32_t in = __atomic_load_n(&IN_OF(&g_lone_gate), __ATOMIC_ACQUIRE);
#ifdef ONE_WORD
  return IS_SHUT(in) ? 8 + 2 * (in != GATE_SHUT) : in - GATE_OPEN;
#else
  return (in < 0 ? 2 : in) + 8 * g_lone_gate.shut;
#endif
}
int32_t pion_aio_test_gate_shut(void) { return gate_shut(&g_lone_gate); }
int32_t pion_aio_test_halts(void) { return HALTS; }
/* How many words it is made of; 0: one with locked instructions, so nobody is stopped. */
int32_t pion_aio_test_gate_words(void) {
#ifdef GATE_LOCKED
  return 0;
#elif defined(ONE_WORD)
  return 1;
#else
  return 2;
#endif
}
#else
#define gate_known_shut(h) ((void)0)
#endif
/* Each call of a program that has to do with the thread's tasks begins with `CALL`, and whatever way it ends, the thread is outside
 * again. What `t_sched` says is so from there on: NULL, and all goes as on a thread that never had any. So whatever may wait for
 * long is WAITS or TRIES, and the task whose others are at another thread goes there first (`held_back`). */
static AWAY int stays_late(void), comes_late(int how), or_gives(void), helm_give(void), gives_to_wait(void);
static AWAY void fiber_turn_tries(void);
static inline __attribute__((always_inline)) int is_bound(const sched *s);
/* 1: the gate is shut. */
static inline __attribute__((always_inline)) int is_late(void) {
  if (HOOKED()) return 0;
  gate_known();
  return __builtin_expect(gate_in(), 0);
}
static AWAY void comes_in(int how) {
  if (is_late()) {
    if (HAS_TASKS()) comes_late(how); /* else it is a thread like any other, and stays one */
  } else if (how >= WAITS && !HOOKED() && is_bound(t_sched)) {
    if (how == WAITS) or_gives();
    else fiber_turn_tries(); /* it may call again and again and never wait */
  }
}
static AWAY void goes_out_away(void) { if (!HOOKED()) gate_leaves(); }
static inline __attribute__((always_inline)) void goes_out_of(const char *away) {
  if (*away) goes_out_away();
  else if (!HOOKED()) gate_leaves();
}
#define GOES_OUT(away) char away_ __attribute__((cleanup(goes_out_of), unused)) = away
#if defined(__linux__) && defined(__x86_64__) && defined(__PIC__) && !defined(__PIE__) && !defined(__clang__) && __GNUC__ >= 16
/* In a library (`-fPIC`) a call gives the address of a thread's data. Since 16 GCC makes one of all such calls in a function for x86-64, at the beginning of
 * the last block that every look lies behind. Where that is the block with `comes_in` it has asked before the task came to another thread. So a new block
 * begins behind that call, with a label to which nobody jumps. The `asm` there keeps it from being the head of a loop, which GCC would go in front of. With a
 * branch in front of `CALL` on what is asked again behind it GCC would go two ways with a `comes_in` each, and ask in front of both. It copies at most 100
 * instructions for that, and takes each line of an `asm` for one. So the `asm goto`, which ends the block with `comes_in`, has 128, all of them empty.
 * `pion_aio_moved.py` sees where it asks. */
#define LINES_16 "\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n"
#define LINES_128 LINES_16 LINES_16 LINES_16 LINES_16 LINES_16 LINES_16 LINES_16 LINES_16
#define NEW_BLOCK() __extension__ ({ __label__ behind; __asm__ goto(LINES_128 : : : : behind); behind: __asm__ volatile(""); })
#else
#define NEW_BLOCK() ((void)0)
#endif
/* The task may be at another thread behind either of the two, so a compiler must not know where `t_helm` was. */
#define CALL(how) GOES_OUT(1); comes_in(how); NEW_BLOCK()
/* In the middle of a call that is to wait with its whole thread (`in_release`), before that and behind it. */
#define waits_whole() goes_out_away()
#define waited_whole() (is_in_again(), gap(33))
static AWAY void is_in_again(void) { if (is_late()) stays_late(); }
/* For what is called often, and stays at its thread: a held one goes on without the others, and if it lets others go first it sets `away_`. */
#define CALL_HERE() GOES_OUT(0); if (is_late()) stays_late()
/* And one that never waits, nor lets others go first, with this: no function of the program's may run in it. */
static inline __attribute__((always_inline)) int32_t comes_in_briefly(void) {
#ifdef ONE_WORD
  if (__builtin_expect(gate_in(), 0)) stays_late();
  return 1;
#else
  int32_t was = __atomic_load_n(&t_helm.in, __ATOMIC_RELAXED);
  if (was <= 0 && __builtin_expect(gate_in(), 0)) stays_late();
  return was;
#endif
}
static inline __attribute__((always_inline)) void goes_out_briefly(const int32_t *was) {
#ifdef GATE_LOCKED
  __atomic_fetch_sub(&t_helm.in, *was, __ATOMIC_SEQ_CST);
#elif defined(ONE_WORD)
  __asm__ volatile("subl %1, " GATE_WORD : "+m"(THE_GATE) : "er"(*was) : "cc", "memory");
#else
  atomic_signal_fence(memory_order_seq_cst);
  __atomic_store_n(&t_helm.in, *was, __ATOMIC_RELAXED);
#endif
}
#define BRIEF_CALL() const int32_t in_ __attribute__((cleanup(goes_out_briefly), unused)) = comes_in_briefly()
#define GATE_OUT() gate_out()
#else
#ifdef PION_AIO_TESTING
#define hooked(n) ((void)0)
#endif
#define gate_known_its(in_a_call) ((void)0)
#define TASKS() t_sched
#define HAS_TASKS() (t_sched != NULL)
#define GOES_OUT(away) char away_ __attribute__((unused)) = away
#define CALL(how) ((void)0)
#define CALL_HERE() GOES_OUT(0)
#define waits_whole() ((void)0)
#define waited_whole() ((void)0)
#define is_late() 0
#define BRIEF_CALL() ((void)0)
#define GATE_OUT() ((void)0)
#define gate_opens() ((void)0)
#define gate_closes(in) ((void)0)
#endif
#ifdef FIBERS
/* `t_sched`, for what is a part of calls that know more. `tasks`: 1, this thread is inside, so it has some; 0, it has none; -1: ask. */
static inline __attribute__((always_inline)) sched *sure_of(sched *s) {
  if (!s) __builtin_unreachable();
  return s;
}
#define MINE(tasks) ((tasks) == 0 ? NULL : (tasks) > 0 ? sure_of(t_sched) : t_sched)
/* Whether a call goes the way of a task. One that is bound and still has the others of its thread (TRIES) goes that of a thread until it waits. */
#ifdef HELD
#define AMONG() (t_sched && (HOOKED() || !is_bound(t_sched)))
#else
#define AMONG() (t_sched != NULL)
#endif
/* The running task is about to wait. 1: among the others of its thread. 0: as a thread does, since it is one, or since it is bound and has just given
 * them away. So nobody asks this with a lock of the library. */
static AWAY int waits_among(void) {
#ifdef HELD
  if (t_sched ? !AMONG() : t_helm.held != NULL) return gives_to_wait();
#endif
  return t_sched != NULL;
}
#else /* there only threads wait, and they stay what they are */
#define AWAY __attribute__((noinline))
#define INSIDE(n) ((void)0)
#endif
