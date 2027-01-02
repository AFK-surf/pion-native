/* What becomes of the others while one task keeps their thread for itself. A part of `pion_aio.c`, behind `pion_aio_move.h`. On
 * Linux (epoll, or io_uring with DEFER_TASKRUN), macOS (kqueue) and Windows (a completion port), for the threads that an Io hires.
 *
 * With threads the system gives everybody a turn, whatever one of them does. Tasks have to give up their thread by themselves,
 * and one that computes for long, or sleeps in something that the library knows nothing of, does not: all others of its thread
 * would be late, or wait for ever where it waits for one of them. So `stall_watch` looks every `HELD_MOST` whether a thread is at the
 * same task as before and outside (`pion_aio_gate.h`), and then another one takes over: all that the thread had, its scheduler
 * with its set, its seat and all tasks but that one (`helm_takes`). That is for good. The held one goes on where it is, and
 * knows nothing of it: its thread is from then on one that never had tasks (`t_sched` is NULL), so whatever it calls takes the way
 * that it has there. Only with its next call that may wait it goes to where the others are (`held_back`), and is one of them again.
 * Its thread then has nothing to do any more: it ends, or rests for the next one (`pion_aio_hands.h`).
 *
 * One that has to stay at its thread (`stays`) waits right there, as a thread does, until nothing binds it any more. When it is
 * about to wait at a thread that it shares with others, it gives them away first (`helm_give`): with it among them nobody could take
 * them over later, since it cannot leave. That is so where `strict` is set, for an Io that `Auto` opened. Where a program asks for
 * `Fibers` by name a bound one waits among the others, as before, and as long as one does nobody takes them.
 *
 * One that calls the library before the thread that was called for its others has come still has them. Then they go first (`comes_late`): one that
 * never waits, and calls again and again, would else be back in time for ever.
 *
 * `g_watch_lock` guards who has which: `sched.by` and `wants`, and what one thread writes into another one's `helm`, which has to be
 * outside then with its gate shut. */
#ifdef HELD
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_takes = 1; /* 0: nobody takes over; -1: nor could anybody; 2: at any moment, see `pion_aio.h` */
static _Atomic int64_t g_took[5];   /* so many times somebody took over; one that was held went back; one gave the others away; nobody
                                     * was called, since not all waited that a ring was handed; somebody was called */
void pion_aio_test_takes(int32_t yes) {
  pthread_mutex_lock(&g_watch_lock);
  atomic_store(&g_takes, yes);
  g_watch_next = 0; /* it looks at once */
  pthread_cond_signal(&g_watch_call);
  pthread_mutex_unlock(&g_watch_lock);
}
int64_t pion_aio_test_took(int32_t what) { return atomic_load(&g_took[what]); }
static _Thread_local int32_t t_lates, t_calls;
int32_t pion_aio_test_lates(void) { return t_lates; }
int32_t pion_aio_test_calls(void) { return t_calls; }
#ifdef _WIN32
int32_t pion_aio_test_helm(void) { return *my_word(MY_HELM) != NULL; }
#endif
int32_t pion_aio_test_alone(void) { /* this one is outside, so another thread may just be writing there */
  pthread_mutex_lock(&g_watch_lock);
  int32_t yes = t_helm.held != NULL;
  pthread_mutex_unlock(&g_watch_lock);
  return yes;
}
/* `sched.gives_first` where the others of the running task are, and its own `gives`: how many that was. From here on it is `n`, or as before if that is below 0. */
int32_t pion_aio_test_gives_first(int32_t n), pion_aio_test_gives(int32_t n);
int32_t pion_aio_test_gives_first(int32_t n) {
  CALL(NO_WAIT);
  sched *s = t_sched ? t_sched : atomic_load(&t_helm.held->on);
  return n < 0 ? atomic_load(&s->gives_first) : atomic_exchange(&s->gives_first, n);
}
int32_t pion_aio_test_gives(int32_t n) {
  CALL(NO_WAIT);
  fiber *me = t_sched ? t_sched->cur : t_helm.held;
  const int32_t had = me->gives;
  if (n >= 0) me->gives = (uint16_t)n;
  return had;
}
/* The clock for the stretches (`keeps_turn`) stands from here on, and goes `ns` further each time; below 0: by itself again. */
void pion_aio_test_stretch(int64_t ns);
void pion_aio_test_stretch(int64_t ns) { atomic_store(&g_stretch_at, ns < 0 ? 0 : stretch_now() + ns); }
#define TAKES() atomic_load(&g_takes)
#define TOOK(what) atomic_fetch_add(&g_took[what], 1)
#else
#define TAKES() 1
#define TOOK(what) ((void)0)
#endif
#if defined(__x86_64__) && !defined(__APPLE__) && !defined(GATE_LOCKED)
#include <cpuid.h>
/* Whether something translates these x86-64 instructions, as an arm64 does that runs a container for amd64, or Windows' programs for x64. The one in
 * `gate_in` is several there, and `membarrier` may stop the thread between two of them: then it goes on with tasks that another one has by now. All else
 * that rests on `membarrier` writes one word and then reads another, and that stays right. QEMU and FEX give their names where a hypervisor gives its own,
 * Rosetta and Box64 in the name of the processor. KVM and the others run the instructions as they are. (A whole machine that QEMU translates says the same,
 * though nothing is stopped within an instruction there. It does without for nothing.) Windows itself says what it runs on. */
static int is_translator(const char *hypervisor, const char *cpu) {
  return !strcmp(hypervisor, "TCGTCGTCGTCG") || !strcmp(hypervisor, "FEXIFEXIEMU") || strstr(cpu, "VirtualApple") || strstr(cpu, "Box64");
}
static int is_translated(void) {
#ifdef _WIN32
  USHORT program, machine = 0;
  if (g_win.machine && g_win.machine(GetCurrentProcess(), &program, &machine) && machine == IMAGE_FILE_MACHINE_ARM64) return 1;
#endif
  unsigned a, b, c, d, hv[4] = {0}, cpu[13] = {0};
  __cpuid(1, a, b, c, d);
  if (c >> 31) __cpuid(0x40000000, a, hv[0], hv[1], hv[2]);
  for (unsigned i = 0; i < 3; i++) __cpuid(0x80000002 + i, cpu[4 * i], cpu[4 * i + 1], cpu[4 * i + 2], cpu[4 * i + 3]);
  return is_translator((const char *)hv, (const char *)cpu);
}
#ifdef PION_AIO_TESTING
int32_t pion_aio_test_translator(const char *hypervisor, const char *cpu) { return is_translator(hypervisor, cpu); }
#endif
#else
#define is_translated() 0
#endif
/* Why no thread could go on with what another one had, or "": that one has to be stopped for a moment, between two of its
 * instructions, and each task needs counts of its own, which not every runtime has. `Auto` does without `Fibers` then. Asked only once there are
 * tasks: a program without any does not pay for it when it starts. */
static const char *takeover_lacks(void) {
  static const char *const why[] = {NULL, "", "the system has no `membarrier`, so one task could hold up others for good",
                                    "Pion's runtime is too old, so one task could hold up others for good",
                                    "this program runs under a CPU emulator, so one task could hold up others for good"};
  static _Atomic int32_t known;
  if (!atomic_load(&known)) {
    uint32_t tid = tid_new();
    if (tid) tid_back(tid);
#ifdef GATE_LOCKED
    atomic_store(&known, tid ? 1 : 3);
#else
    atomic_store(&known, !tid ? 3 : !HALTS ? 2 : is_translated() ? 4 : 1);
#endif
  }
  return TAKES() < 0 ? "a test has it so" : why[atomic_load(&known)];
}
static atomic_flag g_relief_said = ATOMIC_FLAG_INIT;
static void say_no_relief(void) {
  lock_none(); /* each time, though only the first one says it */
  if (!atomic_flag_test_and_set(&g_relief_said))
    say("aio: one task holds up all others of its thread, and the system has no thread or no descriptor for them. They wait until it is through, or there is one.\n");
}
/* Of a thread that an Io hired, once it has all it needs: from here on another one may take over. */
static void helm_begin(int strict) {
  sched *s = t_sched;
  if (!RING_CAN_TAKE(s) || *takeover_lacks()) return;
  s->strict = strict;
  pthread_mutex_lock(&g_watch_lock);
  s->by = &t_helm;
  pthread_mutex_unlock(&g_watch_lock);
  t_helm.may = 1;
}
#ifdef __linux__
/* `waits_listed` and `ring_waits` live in `pion_aio.c` so `uring_works` can probe `PollList:` support too. */
static uint32_t ring_has(const ring *r) { return r->sent - atomic_load_explicit((_Atomic unsigned *)r->cq_tail, memory_order_acquire); }
/* Whether all that `r` was handed and has not told of waits for its socket. If not, some of it may be with a thread of the kernel: a receive goes
 * there once it was woken 128 times for nothing, or when there is no memory to wait with. That thread may be in the middle of it, or
 * through and the ring was not told yet: then the message lies with a task that would receive over it. The kernel lists what waits in the ring's
 * own `fdinfo`, and none of it goes on but by the thread that has the ring, which is outside. What found something at once is not listed either
 * until that thread asks the ring, nor is any of it before Linux 6.1.7. So nobody takes over then, nor when the list cannot be read. Whether
 * the program has such a thread at all tells less: a walk through /proc/self/task may leave one out just as another thread ends,
 * and one that was there once stays, with nothing to do. */
static int ring_all_wait(const ring *r) {
  int32_t n = ring_waits(r);
  return n >= 0 && (uint32_t)n == ring_has(r);
}
#ifdef PION_AIO_TESTING
int32_t pion_aio_test_ring_waits(uint32_t *of), pion_aio_test_waits_listed(int32_t fd);
int32_t pion_aio_test_ring_waits(uint32_t *of) {
  *of = ring_has(&t_sched->r);
  return ring_waits(&t_sched->r);
}
int32_t pion_aio_test_waits_listed(int32_t fd) { return waits_listed(fd); }
int32_t pion_aio_test_ring_told(void);
int32_t pion_aio_test_ring_told(void) {
  ring *r = &t_sched->r;
  r->broken = ring_enter(r, 0, -1, IORING_ENTER_GETEVENTS);
  return r->broken ? r->broken : (int32_t)ring_ready(r);
}
#endif
/* Thread A came back after losing its ring: cancel all in-flight operations, drain CQEs, and keep the clean ring for reuse. */
static void old_ring_clean(helm *h) {
  if (h->old_ring.fd < 0) return;
  int saved = errno;
  ring r = h->old_ring;
  h->old_ring = (ring){.fd = -1};
  ring_cancel_all(&r, h->old_ops);
  atomic_fetch_sub(&g_rings_left, 1);
  ring_keep(&r, -1, 0);
  errno = saved;
}
/* With `g_watch_lock`: from here on `s` asks the epoll set `ep_fd`, for good, and its ring stays with `h`, whose thread it belongs to. */
static void ring_to_set(helm *h, sched *s, int ep_fd) {
  h->old_ring = s->r;
  atomic_fetch_add(&g_rings_left, 1);
  h->old_ops = ring_drain_taken(s, &h->old_ring);
  s->r = (ring){.fd = -1};
  s->set.fd = ep_fd;
  s->far = 1;
  s->armed = 0;
  s->bell_missed = 1;
  if (s->aio.fd >= 0) {
    s->aio.armed = 1;
    if (s->aio.inflight) s->aio_missed = 1;
  }
}
#else
static inline void old_ring_clean(helm *h) { (void)h; }
#endif

/* ---- Who is held up ---- */
/* `sched.wants`. Each call has a number of its own, so whoever called, and hears that the system has no thread, sees whether it is still up
 * to that call: others may have gone on there meanwhile, who were called before, and may have given it all away as well. */
#define NOT_CALLED (-1)
static int64_t g_helm_calls; /* under `g_watch_lock` */
/* By `stall_watch`. `same`: the thread has not changed tasks since the last look.
 * 1: another one is to go on with these. When a task is bound to this thread
 * and waits here, or has opened a group whose tasks have nothing of their own, they all stay. So they do when the held one is bound and
 * has a group of an Io that this thread is a guest of: it has to give up that seat behind it, which goes with the others. So long as it has
 * such a group a task is bound from inside alone (`fiber.inside`), and goes where the others are before that. Any other one may be bound at any moment,
 * so nobody asks whether it is. */
static int helm_seen(sched *s, int same) {
  if (!s->by || s->wants) return 0;
  if ((!same && TAKES() < 2) || TAKES() <= 0) return 0;
  if (!gate_shut(s->by)) return 0;
  const fiber *f = s->cur;
  if (!f->as || s->tied || s->nstays != f->counted || (f->inside && __atomic_load_n(&f->stays, __ATOMIC_RELAXED))) return 0;
#ifdef __linux__
  if (RING_TIED(s)) {
    if (!s->r.shown || (atomic_load_explicit((_Atomic unsigned *)s->r.shown, memory_order_relaxed) & IORING_SQ_CQ_OVERFLOW)) return 0;
    if (s->ring_ops > 0 && !ring_all_wait(&s->r)) { TOOK(3); return 0; }
  }
#endif
  s->wants = NOT_CALLED;
  return 1;
}
/* How long until the next look, when `held` were just found. A crowd of tasks that all hold their thread (each sleeps in a library of its
 * own, say) would get on one by one in two looks each. So while one comes after the other the looks come sooner, down to 1 ms, but
 * never so that threads are busy with that alone: ten times what it took the last one to come. */
#define HELD_LEAST 1000000 /* ns */
#define HELD_CALM 4        /* so many looks without one, and it takes twice as long again */
static int64_t g_held_wait = HELD_MOST, g_helm_called, g_helm_took; /* all under `g_watch_lock`, and `g_held_calm` */
static int32_t g_held_calm;
static int64_t held_wait(int held) {
  if (TAKES() == 2) return 100000;
  int64_t least = g_helm_took > HELD_LEAST / 10 ? g_helm_took * 10 : HELD_LEAST;
  if (held) { g_held_wait /= 2; g_held_calm = 0; }
  else if (++g_held_calm >= HELD_CALM) { g_held_wait *= 2; g_held_calm = 0; }
  if (g_held_wait < least) g_held_wait = least;
  if (g_held_wait > HELD_MOST) g_held_wait = HELD_MOST;
  return g_held_wait;
}
#ifdef PION_AIO_TESTING
/* In ns, and from here on as if whoever is called were there at once: else a slow machine alone makes it long. */
int64_t pion_aio_test_held_wait(void);
int64_t pion_aio_test_held_wait(void) {
  pthread_mutex_lock(&g_watch_lock);
  g_helm_took = 0;
  int64_t wait = g_held_wait;
  pthread_mutex_unlock(&g_watch_lock);
  return wait;
}
#endif
/* A thread has to come for each that wants one. It takes no others: these would wait for one that never comes, once the system has none
 * for them. With `g_watch_lock`, but not while it calls them. */
static void helms_call(void) {
  for (sched *s = g_watched; s;) {
    if (s->wants != NOT_CALLED) { s = s->next; continue; }
    int64_t call = s->wants = ++g_helm_calls;
    int needs_ring = RING_TIED(s);
    TOOK(4);
    g_helm_called = now_ns();
    hands_call();
    pthread_mutex_unlock(&g_watch_lock);
    gap(19);
    int bad = hand_take_ex(&g_relief, s, call, needs_ring);
    if (bad) { gap(18); say_no_relief(); }
    pthread_mutex_lock(&g_watch_lock);
    if (bad) { /* a later look tries again */
      for (sched *t = g_watched; t; t = t->next)
        if (t->wants == NOT_CALLED || t->wants == call) t->wants = 0;
      g_held_wait = HELD_MOST;
      return;
    }
    s = g_watched; /* that one may be gone by now */
  }
}
/* The task that runs at `h` goes on without the others of `s`. With `g_watch_lock`. For these that is a switch, too, and from then on it is in no
 * round of theirs (`nth`), until their thread goes on with it: so nobody takes what it left behind when it stopped last for where it waits
 * (`look_judge`). */
static void helm_parts(helm *h, sched *s) {
  h->held = s->cur;
  s->cur->nth = NUMBERS; /* distinct from 0 (newly moved) and from any thread's number (1..NUMBERS-1) */
  SWITCHED(s);
  atomic_signal_fence(memory_order_seq_cst); /* both before another one is `cur` */
  h->rest = s->first.at;
  h->shadow = s->first.shadow;
  h->fp = s->first.fp;
  h->alt = s->alt;
  s->alt = NULL;
  s->nstays -= s->cur->counted;
  s->cur->counted = 0;
  if (__builtin_expect(s->cur->checked & (CHECKED | CHECK_TURN), 0)) fiber_uncheck(s, s->cur);
  s->by = NULL;
}

/* ---- The thread's own stack ---- */
/* Behind the jump to it. 0: the tasks are at another thread. What had this one until now has left it, and only now somebody else may
 * have that: it was still in use until the jump was over. */
static AWAY int helm_lands(void) {
  helm *h = &t_helm;
#if defined(PION_AIO_TESTING) && defined(_WIN32) /* else only what needs more of it would find out, and end without a word */
  char *high, *low, *here = __builtin_frame_address(0);
  __asm__("movq %%gs:0x08, %0\n\tmovq %%gs:0x1478, %1" : "=r"(high), "=r"(low));
  if (here < low || here >= high) say_last("aio: a thread is back on its own stack, but Windows was told of another one\n");
#endif
  if (t_sched) {
    fiber_landed();
    return 1;
  }
#ifdef PROFILED
  pion_prof_stack_switched();
#endif
#if defined(__SANITIZE_ADDRESS__)
  __sanitizer_finish_switch_fiber(h->shadow, NULL, NULL);
#endif
  fiber *back = h->gives;
  stack *k = h->drops;
  h->gives = NULL;
  h->drops = NULL;
  h->may = 0;
  t_task = NULL;
  t_group = NULL;
  pion_rc_set_tid(0);
  fp_set(h->fp);
  stack_ends(h->alt);
  h->alt = NULL;
  if (back) {
    TOOK(1);
    fiber_post(back->on, back);
  } else stacks_leave(k, k, 1);
  gate_closes(0);
  return 0;
}
/* The thread goes on with its tasks, and comes back here when its Io is over (1), or once it has lost them (0). */
static JUMP int helm_park(void) {
  sched *s = t_sched;
  fiber *f = soon_take(s);
  if (f) seats_told(woken_lay(s, f, 0)); /* the idler goes on from where it left off, and it does not leave for one in the hand */
  stack_enter(&s->idler, s->idler.stack); /* no task had an end here just now, so nobody is on that one */
  fiber_stops(s, &s->first, &s->idler, 0, 1);
  fiber_jump(&s->first.at, &s->idler.at);
  return helm_lands();
}
/* The Io is over, and with it what this thread had last. `seats_dismiss` waits for that, and nothing of the Io is there behind it. */
static void helm_over(void) {
  seat *v = t_sched->seats;
  io_t *io = v->io;
  sched_exit();
  gate_closes(0);
  t_helm.may = 0;
  mu_lock(&io->lock);
  v->gone = 1;
  cv_all(&io->cond);
  mu_unlock(&io->lock);
}
/* What `hand_main` calls for `g_relief`: this thread goes on with those tasks, unless their own came back in time (0). Then they may be over by
 * now, and what is at that place may belong to others: that is all the same, since it is known by `wants`. `stall_watch`, which began this thread as a rule,
 * blocks all signals: so from here on this one blocks what theirs did, or a task could not tell that its stack is used up, and what it starts could not be ended. */
static int helm_takes(const sched *whose, int64_t call, int needs_ring) {
  helm *h = &t_helm;
#ifdef __linux__
  int ep_fd = needs_ring ? epoll_new() : -1;
#else
  (void)needs_ring;
#endif
#if defined(_WIN32) && defined(PION_AIO_TESTING)
  if (GetThreadPriority(GetCurrentThread()) != THREAD_PRIORITY_TIME_CRITICAL) say_last("aio: who was called for the tasks of a held thread does not go first\n");
#endif
  gap(17);
  pthread_mutex_lock(&g_watch_lock);
  sched *s = g_watched;
  while (s && s != whose) s = s->next;
  if (s && !s->wants) s = NULL;
#ifdef __linux__
  if (s && RING_TIED(s) && (ep_fd < 0 || epoll_begins(ep_fd, s) < 0)) {
    int mine = s->wants == call;
    if (mine) {
      s->wants = 0; /* a later look tries again, and none comes sooner for that */
      g_held_wait = HELD_MOST;
    }
    pthread_mutex_unlock(&g_watch_lock);
    if (ep_fd >= 0) close(ep_fd);
    if (mine) say_no_relief();
    return 0;
  }
#else
  (void)call;
#endif
  if (s) {
    helm *was = s->by;
    if (was) { /* outside, and so it stays while this one has the lock */
      gate_known_shut(was);
      helm_parts(was, s);
      if (was->held->checked & TIMED) atomic_store_explicit(&s->gives_first, TURN, memory_order_relaxed); /* its stretch is a long one, though it is not over */
      g_helm_took = now_ns() - g_helm_called;
    }
#ifdef __linux__
    if (RING_TIED(s)) {
#ifdef PION_AIO_TESTING
      if (!was) say_last("aio: io_uring takeover without owner\n");
#endif
      ring_to_set(was, s, ep_fd);
      ep_fd = -1;
    }
#endif
    if (was) __atomic_store_n(&SCHED_OF(was), NULL, __ATOMIC_RELEASE);
    s->wants = 0;
    s->by = h;
    h->may = 1;
    s->held_beat = -1;
    s->first.t = NULL;
    s->first.g = NULL;
#if defined(__SANITIZE_THREAD__)
    s->first.shadow = __tsan_get_current_fiber();
#endif
    s->fp = s->first.fp = fp_now(); /* the idler goes first and gives the thread its own tid, but it has no controls */
    s->since = s->turns_from = s->row_from = s->lap.since = s->looked_at = 0; /* what was measured was measured there */
    stack_begins(s);
    s->runs = &t_task;
    s->cur = &s->first;
    __atomic_store_n(&t_sched, s, __ATOMIC_RELAXED);
    gate_opens();
    TOOK(0); /* `pion_aio_test_alone` is true from here on */
  }
  pthread_mutex_unlock(&g_watch_lock);
#ifdef __linux__
  if (ep_fd >= 0) close(ep_fd);
#endif
  if (!s) return 0;
#ifdef _WIN32
  runs_first(GetCurrentThread(), 0); /* what the tasks do is worth no more than before */
#else
  pthread_sigmask(SIG_SETMASK, &s->signals, NULL);
#endif
#ifdef __linux__
  if (s->bell_missed) { s->bell_missed = 0; sched_heard(s); }
  if (s->aio.inflight || s->aio_missed) { s->aio_missed = 0; aio_drain(s); }
#endif
  if (helm_park()) helm_over();
  return 1;
}

/* ---- The task that is held ---- */
/* From its stack to the thread's own. `kept`: NULL, and what the sanitizer has for this stack goes. */
PLAINLY void helm_leaves(helm *h, void **kept) {
#if defined(__SANITIZE_ADDRESS__)
  void *low;
  size_t n;
#ifdef _WIN32
  low = h->rest.low;
  n = (size_t)((char *)h->rest.high - (char *)h->rest.low);
#else
  own_stack(&low, &n);
#endif
  __sanitizer_start_switch_fiber(kept, low, n);
#elif defined(__SANITIZE_THREAD__)
  __tsan_switch_to_fiber(h->shadow, 0);
#endif
#ifdef PROFILED
  pion_prof_stack_switch(NULL, NULL, NULL, NULL);
#endif
  (void)h;
  (void)kept;
}
/* It goes on where the others are. */
static JUMP PLAIN void held_back(void) {
  helm *h = &t_helm;
  fiber *me = h->held;
#ifdef PION_AIO_TESTING /* it runs, so all of this is so already, and the thread with the others reads it (`sched_heard`) */
  if (me->in_ring || me->roams || atomic_load(&me->loose)) say_last("aio: one that is held waits for something\n");
  if (me->checked) say_last("aio: one that is held is still checked\n");
  if (me->door) say_last("aio: one that is held still stands at the door\n");
#endif
  me->t = t_task;
  me->g = t_group;
  h->held = NULL;
  h->gives = me;
  helm_leaves(h, &me->shadow);
  fiber_jump(&me->at, &h->rest);
  fiber_landed();
}
/* Its task is over, and so is it: what `fiber_over` does, from a thread that has nothing else of the others. */
static AWAY stack *held_ends(void) {
  helm *h = &t_helm;
  old_ring_clean(h);
  fiber *me = h->held;
#ifdef PION_AIO_TESTING
  if (me->checked & (CHECKED | CHECK_TURN)) say_last("aio: one that is held is still checked\n"); /* what its closure did behind it nobody asks for any more */
  if (me->door) say_last("aio: one that is held still stands at the door\n");
#endif
  if (me->waited) { /* as in `here_drop`, but which seats that one has is its own affair */
    sched *s = atomic_load(&me->on);
    lock_soon(&s->mu);
    here_left(s, me);
    pthread_mutex_unlock(&s->mu);
  }
  if (me->from) taken_over(me);
  group *g = me->leaves;
  stack *k = me->stack;
  h->held = NULL;
  h->drops = k;
  record_left(&record_of(me)->t, NULL);
  task_gone(g); /* from here on the Io may be over, and all that it had */
  return k;
}
static JUMP PLAIN void held_over(void) {
  stack *k = held_ends();
  helm_leaves(&t_helm, NULL);
  fiber_jump(&k->at, &t_helm.rest);
  fiber_landed(); /* as another task, which got this stack */
}
#ifndef _WIN32
/* In the child of a `fork` it was the last one there, and the process ends with it, as with the last of its threads. */
static AWAY _Noreturn void held_last(void) {
  held_ends();
  gate_closes(0);
  exit(0);
}
/* Whoever forked goes on in the child without the others, as one that is held, only that they are nowhere (`alone`). What the thread had for them stays where it is:
 * a channel may know it for its owner (`own_sort`), and one that waits for something still leads there. */
static void held_forked(void) {
  helm *h = &t_helm;
  sched *s = t_sched;
  if (s) {
    if (s->cur != &s->first) {
      helm_parts(h, s);
      h->may = 1;
      t_holds = NULL;
    }
    t_sched = NULL;
    gate_closes(0);
  }
  if (h->held) h->held->waited = 0; /* it is in no list of theirs any more (`here`), whose lock another thread may have had */
  h->alone = 1;
}
#endif
/* The running task is bound to this thread and about to wait. 0: the others are at another thread from here on, and it waits as a thread
 * does. 1: they have to stay, and it waits among them. Only `strict` (`Auto` + `Fibers`) calls this.
 * On Linux, if `s` still uses io_uring, switch it once to epoll here before handing off so subsequent bound handoffs move a single
 * epoll descriptor in O(1) instead of draining and re-submitting every waiting io_uring operation each time. */
static AWAY int helm_give(void) {
  helm *h = &t_helm;
  sched *s = t_sched;
  fiber *me = s->cur;
  int stay = !may_part(s); /* nearly as in `helm_seen` */
  uint32_t nth = me->nth;
#ifdef __linux__
  int ep_fd = -1;
  if (!stay && RING_TIED(s)) {
    if (s->ring_ops > 0 && !ring_quiet(&s->r))
      (void)syscall(__NR_io_uring_enter, s->r.fd, 0, 0, IORING_ENTER_GETEVENTS, NULL, 0);
    if (!s->r.shown || (atomic_load_explicit((_Atomic unsigned *)s->r.shown, memory_order_relaxed) & IORING_SQ_CQ_OVERFLOW))
      stay = 1;
    else if (s->ring_ops > 0 && !ring_all_wait(&s->r)) { TOOK(3); stay = 1; }
    else if ((ep_fd = epoll_open_fd(s)) < 0) { say_no_relief(); stay = 1; }
  }
#endif
  if (!stay) {
    pthread_mutex_lock(&g_watch_lock);
    helm_parts(h, s);
#ifdef __linux__
    if (ep_fd >= 0) {
      ring_to_set(h, s, ep_fd);
    }
#endif
    int64_t call = s->wants = ++g_helm_calls;
    __atomic_store_n(&t_sched, NULL, __ATOMIC_RELAXED);
    gate_closes(1);
    hands_call();
    pthread_mutex_unlock(&g_watch_lock);
    if (!hand_take_ex(&g_relief, s, call, 0)) {
      old_ring_clean(h);
      TOOK(2);
      return 0;
    }
    gap(18);
    old_ring_clean(h);
    pthread_mutex_lock(&g_watch_lock);
    stay = s->wants == call; /* else one has them that was called before, when this thread was held up, or had them */
    if (stay) { /* all as it was (now on epoll if we just switched) */
      me->nth = nth;
      s->wants = 0;
      s->by = h;
      s->alt = h->alt;
      h->alt = NULL;
      h->held = NULL;
      __atomic_store_n(&t_sched, s, __ATOMIC_RELAXED);
      gate_opens();
    }
    pthread_mutex_unlock(&g_watch_lock);
    if (!stay) { TOOK(2); return 0; }
#ifdef __linux__
    if (ep_fd >= 0) {
      if (s->bell_missed) { s->bell_missed = 0; sched_heard(s); }
      if (s->aio.inflight || s->aio_missed) { s->aio_missed = 0; aio_drain(s); }
    }
#endif
    say_no_relief();
  }
  if (stay) me->stuck = (uint32_t)s->switches; /* it tries again before its next wait */
  return stay;
}

/* ---- Coming in ---- */
#ifdef PION_AIO_TESTING
static int is_within(void) {
#ifdef ONE_WORD
  return (__atomic_load_n(&MY_IN, __ATOMIC_RELAXED) & INT32_MAX) > 0;
#else
  return __atomic_load_n(&t_helm.in, __ATOMIC_RELAXED) > 0;
#endif
}
/* Asked before that: a call that may wait is no part of another one. */
static AWAY void gate_known(void) {
  t_calls++;
  if (is_within() && (!t_sched || t_sched->by) && !HOOKED()) say_last("aio: a call that may wait, within another one\n");
}
#ifndef __APPLE__ /* nobody has a channel for itself there */
/* And what a thread has for itself in a call alone (`enter_inside`) is used in one. Who could lose its tasks has nothing for itself outside of that. */
static AWAY void gate_known_its(int in_a_call) {
  if (in_a_call ? !is_within() : t_sched->by != NULL) say_last("aio: a thread has a channel for itself where another one could take that over\n");
}
#endif
#endif
/* 1: it is inside; 3: it goes on without the others, which are at another thread. */
static AWAY int or_gives(void) { return gives_to_wait() ? 1 : 3; }
/* The gate is shut, and the task goes on at this thread. 0: that one has no tasks, else as above. */
static AWAY int stays_late(void) {
  helm *h = &t_helm;
#ifdef PION_AIO_TESTING
  t_lates++;
#endif
  if (TASKS()) {
    gate_waits(1);
    pthread_mutex_lock(&g_watch_lock);
    sched *s = t_sched;
    if (s) {
      gate_opens();
      if (s->by == h) s->wants = 0; /* it came in time */
    } else gate_waits(0);
    pthread_mutex_unlock(&g_watch_lock);
    if (s) return 1;
  }
#ifdef __linux__
  if (h->old_ring.fd >= 0) old_ring_clean(h);
#endif
  return h->held ? 3 : 0; /* that it has none it was told as the last thing, so all of `h` is there */
}
/* The same, but if the others are at another thread it goes there first. And where it still has them they go first, whatever there is for it: it was at
 * its thread at two looks (`helm_seen`), and is back before another one came for them. Whoever calls again sooner than a thread can come, and never
 * waits, would else keep them for ever. In the middle of a release neither may be (`in_release`): then it stays without them, and gives them away if need be. */
static AWAY int comes_late(int how) {
  int r = stays_late();
  const int amid = r && in_release();
  if (r == 1) {
    fiber *me = t_sched->cur;
    if (amid ? t_sched->strict : is_bound(t_sched)) {
      const int64_t now = how == WAITS ? 0 : stretch_now();
      if (how == TRIES && !amid) stretch_begins(me, now);
      if (!(how == WAITS ? gives_to_wait() : gives_on(me, now))) return 3;
    }
    if (!amid) fiber_turn(); /* one whose others could not leave goes among them, as in `keeps_turn` */
    return 1;
  }
  if (r != 3 || amid || how == NO_WAIT || t_helm.alone) return r;
  fiber *me = t_helm.held;
  if (me->stays) {
    if (how == TRIES) stretch_begins(me, stretch_now());
    else if (how == WAITS) gives_to_wait();
    return r;
  }
  if (me->checked) turn_judged(me);
  held_back(); /* and nothing of this thread behind it */
  return 1;
}
#endif
