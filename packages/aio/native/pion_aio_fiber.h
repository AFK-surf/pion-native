/* Tasks that are no threads: a stack of their own each, on the thread that opened the group or on one of those that the Io
 * has for its other cores (`seat`). A part of `pion_aio.c`, included once. EXPERIMENT, Linux on x86-64 and arm64.
 *
 * A task that has begun never leaves its thread. So the thread's own state (Pion's owner of a count, `#thread_local`, what C libraries
 * keep there) is the right one by itself, and nothing in here needs a lock against another task. What waits hands an entry
 * to the thread's ring and goes on with another task; the ring is asked when none can go on. `pion_aio_waits.h` does the same
 * for what Pion itself waits with. C code that sleeps holds up the whole thread, and `stall_watch` says so. */
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
#include <sanitizer/common_interface_defs.h>
#elif defined(__SANITIZE_THREAD__)
#include <sanitizer/tsan_interface.h>
#endif

typedef struct {
  void *sp, *bp, *ip;
  uint64_t fp; /* how numbers are rounded: a call keeps that, so a switch does */
} place;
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
  fiber *before, *behind; /* `here`: those that run a task on this thread */
  int32_t res, in_ring;
  int32_t queued;
  int32_t waited; /* the task has given up its turn once */
  int32_t firm;   /* what it waits for runs to its end, also when the task is canceled */
  char *stack;
  void *shadow;   /* of the sanitizers */
};
struct sched {
  ring r;
  int wake_fd, armed;
  int32_t groups, unasked, nidle;
  int32_t nready, owed;         /* so many can go on; so many do before the ring has to be asked again */
  int64_t write_rest, write_watch; /* no write is done at once before the first, see `file_at_once` */
  int32_t far;                  /* the kernel tells of more at once than a turn has room for */
  _Atomic(fiber *) posted;
  _Atomic int32_t posting;      /* threads that still use this one's `wake_fd` for that */
  _Atomic int32_t told;         /* another thread canceled something here */
  _Atomic int32_t busy;         /* tasks that have begun here, or are about to, and are not over */
  _Atomic int32_t asleep;       /* in the ring */
  _Atomic int64_t beat;
  sched *next;                  /* all of them, for `stall_watch`, which owns the rest of this line and the next */
  int64_t seen;
  int32_t still;
  void *alt;                    /* the stack for `out_of_stack` */
  fiber first, *cur;            /* first: what the thread did before, on its own stack */
  fiber *ready, *ready_last, *idle, *here;
  seat *seats;                  /* one for each Io with more cores that has a group here */
  int64_t switches, enters;
};
#ifndef FIBER_ROOM
#define FIBER_ROOM ((size_t)8 << 20) /* as a thread's: only what was used takes memory */
#endif
#define FIBER_GUARD ((size_t)1 << 20) /* below it, and wide, since a big frame may step over a narrow one */
#define FIBER_STACK (FIBER_GUARD + FIBER_ROOM)
#define FIBER_WARM 64  /* so many idle stacks keep their memory */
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
#ifdef __aarch64__
static JUMP void fiber_jump(place *from, place *to) {
  register place *a __asm__("x0") = from;
  register place *b __asm__("x1") = to;
  __asm__ volatile(
      "adr x17, 1f\n\tmov x16, sp\n\tstp x16, x29, [x0]\n\tstr x17, [x0, #16]\n\t"
      "ldp x16, x29, [x1]\n\tldr x17, [x1, #16]\n\tmov sp, x16\n\tbr x17\n"
      "1:\thint #36\n" /* `bti j` */
      : "+r"(a), "+r"(b)
      :
      : "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x18", "x19", "x20",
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
/* Reading it is cheap, setting it is not, and it is nearly always the same. */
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
static void fiber_ready(fiber *f) {
  sched *s = f->on;
  if (f->queued) return;
  f->queued = 1;
  s->nready++;
  f->next = NULL;
  if (s->ready) s->ready_last->next = f;
  else s->ready = f;
  s->ready_last = f;
}
/* A stack that was idle may come back on another thread. These are no part of whoever calls them: the compiler would keep
 * where a thread's own things are, from before. */
static JUMP void fiber_landed(fiber *me) {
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
  pthread_attr_t a;
  pthread_getattr_np(pthread_self(), &a);
  pthread_attr_getstack(&a, low, n);
  pthread_attr_destroy(&a);
}
#else
#define PLAIN
#endif
/* `over`: it keeps nothing on its stack that is still needed. */
static PLAIN void fiber_go(sched *s, fiber *to, int over) {
  fiber *me = s->cur;
  if (to == me) return;
  me->t = t_task;
  me->g = t_group;
  s->cur = to;
  s->switches++;
  atomic_store_explicit(&s->beat, s->switches, memory_order_relaxed);
  me->at.fp = fp_now();
  if (to->at.fp != me->at.fp) fp_set(to->at.fp);
#if defined(__SANITIZE_ADDRESS__)
  void **kept = over ? NULL : &me->shadow; /* NULL: what the sanitizer has for this stack goes too */
  if (over) me->shadow = NULL;
  void *low = to->stack ? to->stack + FIBER_GUARD : NULL;
  size_t n = FIBER_ROOM;
  if (!to->stack) own_stack(&low, &n);
  __sanitizer_start_switch_fiber(kept, low, n);
#elif defined(__SANITIZE_THREAD__)
  __tsan_switch_to_fiber(to->shadow, 0);
#endif
  (void)over;
  fiber_jump(&me->at, &to->at);
  fiber_landed(me);
}
static void sched_ask(sched *s, int64_t wait);
static int fresh_begin(sched *s);
static void sched_idle(sched *s);
static void sched_busy(sched *s);
/* As with a batch: the ring is asked each turn, but not while a turn's worth can go on already. What it tells of is read
 * by the kernel then and there, and read long before its answer it costs a packet more. Yet once twice as many went on as
 * it told of last, it is asked: whoever answers fast would else go round and round. */
static int has_enough(sched *s) { return s->nready + (int32_t)ring_ready(&s->r) >= TURN && s->owed > 0; }
static void sched_look(sched *s) {
  if (++s->unasked >= TURN && !has_enough(s)) sched_ask(s, 0);
}
static void is_brief(io_t *io, int32_t yes) {
  if (atomic_load_explicit(&io->brief, memory_order_relaxed) != yes) atomic_store_explicit(&io->brief, yes, memory_order_relaxed);
}
/* The running one stops here until somebody calls `fiber_ready` for it. */
static PLAIN void fiber_next(sched *s, int over) {
  sched_look(s);
  if (!s->cur->waited && !over) {
    s->cur->waited = 1;
    if (s->cur->of) is_brief(s->cur->of->io, 0);
  }
  if (s->seats) {
    fresh_begin(s);
    if (!s->ready) {
      do sched_idle(s); while (!s->ready && !fresh_begin(s));
      sched_busy(s);
    }
  }
  while (!s->ready) sched_ask(s, FOREVER);
  fiber *f = s->ready;
  s->ready = f->next;
  f->queued = 0;
  s->nready--;
  if (s->owed > 0) s->owed--;
  fiber_go(s, f, over);
}
static void fiber_park(sched *s) { fiber_next(s, 0); }
/* Lets the others go first. Whatever may go round without waiting calls it. */
static void fiber_turn(void) {
  sched *s = t_sched;
  sched_look(s);
  if (!s->ready && !(s->seats && fresh_begin(s))) return;
  fiber_ready(s->cur);
  fiber_park(s);
}
/* The kernel may still write to the buffers of its tasks, so nobody can be told to go on. */
static _Noreturn void ring_lost(const ring *r) {
  fprintf(stderr, "aio: io_uring failed: %s\n", strerror(-r->broken));
  abort();
}
static struct io_uring_sqe *fiber_sqe(ring *r) {
  struct io_uring_sqe *q = ring_sqe(r);
  if (!q) ring_lost(r);
  return q;
}
static void op_cancel(fiber *f) {
  struct io_uring_sqe *q = fiber_sqe(&f->on->r);
  q->opcode = IORING_OP_ASYNC_CANCEL;
  q->addr = (uint64_t)(uintptr_t)f;
}
static void fiber_cancel(fiber *f) {
  if (f->in_ring && !f->firm) op_cancel(f);
}
static void fiber_resume(fiber *f) {
  if (f->in_ring) op_cancel(f); /* it only waits for the time there */
  else fiber_ready(f);
}
static void fiber_post(sched *s, fiber *f) {
  atomic_fetch_add(&s->posting, 1); /* once it is on the list that thread may go on, and be over, before it was woken */
  fiber *had = atomic_load(&s->posted);
  do f->posted = had; while (!atomic_compare_exchange_weak(&s->posted, &had, f));
#ifdef PION_AIO_TESTING
  if (atomic_load(&g_post_gap)) usleep((useconds_t)atomic_load(&g_post_gap));
#endif
  if (!had) poke(s->wake_fd); /* else whoever came first does it, and the thread takes them all */
  atomic_fetch_sub(&s->posting, 1);
}
/* Whoever wakes one this way does it once for each time that one stops, see `parked`. */
static void fiber_wake(fiber *f) {
  sched *s = f->on;
  if (s == t_sched) { fiber_resume(f); return; }
  fiber_post(s, f);
}
static void sched_posted(sched *s, const fiber *but) {
  for (fiber *f = atomic_exchange(&s->posted, NULL), *next; f; f = next) {
    next = f->posted;
    if (f != but) fiber_resume(f);
  }
}
/* Called by whoever cancels, with the Io's lock held. */
static void fiber_tell(task *t) {
  sched *s = t->fib->on;
  if (s == t_sched) fiber_cancel(t->fib);
  else {
    atomic_store(&s->told, 1);
    poke(s->wake_fd);
  }
}
/* `wait`: so long until something came, at most, in ns; 0 not at all. */
static void sched_ask(sched *s, int64_t wait) {
  ring *r = &s->r;
  s->unasked = 0;
  if (!s->armed) {
    struct io_uring_sqe *q = fiber_sqe(r);
    q->opcode = IORING_OP_POLL_ADD;
    q->fd = s->wake_fd;
    q->poll32_events = POLLIN;
    q->user_data = UD_BELL;
    s->armed = 1;
  }
  unsigned told = ring_ready(r);
  int later = has_enough(s); /* then the kernel only takes what is new */
  if (!r->broken && (r->tail != r->sent || !told || !later)) {
    int32_t sleeps = !told && wait;
    if (sleeps) atomic_store_explicit(&s->asleep, 1, memory_order_relaxed);
    r->broken = ring_enter(r, sleeps, wait == FOREVER ? -1 : wait, later ? 0 : IORING_ENTER_GETEVENTS);
    if (sleeps) atomic_store_explicit(&s->asleep, 0, memory_order_relaxed);
    s->enters++;
    told = ring_ready(r);
    if (!later) {
      s->owed = 2 * (int32_t)(told > TURN ? told : TURN);
      s->far = !r->few && told > 2 * TURN; /* see `uring_step` */
    }
  }
  if (r->broken) ring_lost(r);
  for (unsigned n = told < TURN ? told : TURN; n > 0; n--) {
    struct io_uring_cqe c = r->cqes[*r->cq_head & r->cq_mask];
    atomic_store_explicit((_Atomic unsigned *)r->cq_head, *r->cq_head + 1, memory_order_release);
    if (c.user_data == UD_BELL) {
      s->armed = 0;
      drain(s->wake_fd);
      sched_posted(s, NULL);
      for (fiber *f = atomic_exchange(&s->told, 0) ? s->here : NULL; f; f = f->behind)
        if (f->in_ring && f->of && (atomic_load(&f->of->cancel) == 1 || atomic_load(&f->of->io->closing))) fiber_cancel(f);
    } else if (c.user_data) {
      fiber *f = (fiber *)(uintptr_t)c.user_data;
      f->res = c.res;
      f->in_ring = 0;
      fiber_ready(f);
    }
  }
}

#ifdef PION_AIO_TESTING
static void (*_Atomic g_on_full)(void); /* as if the ring had no room left right now */
void pion_aio_test_on_full(void (*f)(void)) { atomic_store(&g_on_full, f); }
#endif
/* One operation of the kernel: what it answered. `deadline`: it is canceled then. */
static int32_t fiber_op(int32_t opcode, int fd, uint64_t addr, uint32_t len, uint64_t off, uint32_t flags, int64_t deadline) {
  sched *s = t_sched;
  ring *r = &s->r;
  fiber *me = s->cur;
  int asked = 0;
  struct __kernel_timespec ts = {.tv_sec = 3600}; /* whoever only sleeps, and has no limit, does that again */
  if (deadline != FOREVER) {
    int64_t left = deadline - now_ns();
    if (left < 0) left = 0;
    ts.tv_sec = left / 1000000000;
    ts.tv_nsec = left % 1000000000;
#ifdef PION_AIO_TESTING
    void (*full)(void) = atomic_exchange(&g_on_full, NULL);
    if (full) { full(); sched_ask(s, 0); asked = 1; }
#endif
    for (; r->tail - r->sent + 2 > r->sq_size; asked = 1) sched_ask(s, 0); /* both go in one, or the kernel takes them for strangers */
  }
  /* Up there it may have been woken from what it is about to wait for, and is on its way already: then nothing may be under
   * way for it, or the end of that would wake it from something else, later on. */
  if (me->queued) { fiber_park(s); return -ECANCELED; }
  if (opcode == IORING_OP_TIMEOUT) { addr = (uint64_t)(uintptr_t)&ts; len = 1; }
  struct io_uring_sqe *q = fiber_sqe(r);
  q->opcode = (uint8_t)opcode;
  q->fd = fd;
  q->addr = addr;
  q->len = len;
  q->off = off;
  q->msg_flags = flags;
  /* Never at once, though something may lie there: that would let it go in front of all who wait. Not known before 5.19. */
  if (opcode == IORING_OP_RECV && r->tells) q->ioprio = IORING_RECVSEND_POLL_FIRST;
  q->user_data = (uint64_t)(uintptr_t)me;
  if (deadline != FOREVER && opcode != IORING_OP_TIMEOUT) {
    q->flags = IOSQE_IO_LINK;
    q = fiber_sqe(r);
    q->opcode = IORING_OP_LINK_TIMEOUT;
    q->addr = (uint64_t)(uintptr_t)&ts;
    q->len = 1;
  }
  me->in_ring = 1;
  /* A cancel from another thread that was told of up there found nothing of this task under way. */
  if (asked && me->of && (atomic_load(&me->of->cancel) == 1 || atomic_load(&me->of->io->closing))) fiber_cancel(me);
  fiber_park(s);
  return me->res;
}
/* Why a wait ended that brought nothing: 0, it has to be tried again. */
static int32_t fiber_why(int32_t res, slot *s, io_t *io, task *t, int64_t deadline) {
  if (take_cancel(t)) return CANCELED;
  if (s ? is_closing(s) : io && atomic_load(&io->closing)) return CLOSED;
  if (t && atomic_load(&t->io->closing)) return CLOSED;
  if (deadline != FOREVER && now_ns() >= deadline) return TIMED_OUT;
  return res == -ECANCELED || res == -EINTR || res == -EAGAIN || res == -ETIME ? 0 : res;
}
static int32_t fiber_wait_fd(int fd, short events, slot *s, io_t *io, task *t, int64_t deadline) {
  for (;;) {
    int32_t e = fiber_why(0, s, io, t, FOREVER);
    if (e) return e;
    int32_t r = fd < 0 ? fiber_op(IORING_OP_TIMEOUT, -1, 0, 0, 0, 0, deadline)
                       : fiber_op(IORING_OP_POLL_ADD, fd, 0, 0, 0, (uint32_t)events, deadline);
    if (r >= 0) return s && is_closing(s) ? CLOSED : 0;
    if ((e = fiber_why(r, s, io, t, deadline))) return e;
  }
}
static int32_t fiber_recv(slot *s, task *t, uint8_t *p, int32_t len, int64_t deadline) {
  for (;;) {
    if (take_cancel(t)) return CANCELED;
    int32_t n;
    if (t_sched->far) { /* the kernel only waits, and it is read when its turn has come */
      n = fiber_op(IORING_OP_POLL_ADD, s->fd, 0, 0, 0, POLLIN, deadline);
      if (n >= 0) {
        ssize_t k = is_closing(s) ? 0 : recv(s->fd, p, (size_t)len, MSG_DONTWAIT);
        n = k < 0 ? -errno : (int32_t)k;
      }
    } else n = fiber_op(IORING_OP_RECV, s->fd, (uint64_t)(uintptr_t)p, (uint32_t)len, 0, 0, deadline);
    if (n > 0) return n;
    if (n == 0) return is_closing(s) ? CLOSED : 0;
    if ((n = fiber_why(n, s, NULL, t, deadline))) return n;
  }
}
static int32_t fiber_send(slot *s, task *t, const uint8_t *p, int32_t len, int64_t deadline) {
  for (int32_t done = 0; done < len;) {
    if (take_cancel(t)) return CANCELED;
    int32_t n = fiber_op(IORING_OP_SEND, s->fd, (uint64_t)(uintptr_t)(p + done), (uint32_t)(len - done), 0, MSG_NOSIGNAL, deadline);
    if (n >= 0) done += n;
    else if ((n = fiber_why(n, s, NULL, t, deadline))) return n;
  }
  return 0;
}
/* Until `fd` has something, the time is over or the task was canceled: the caller looks which. */
static int32_t fiber_until(int fd, int64_t deadline) {
  int32_t r = fiber_op(IORING_OP_POLL_ADD, fd, 0, 0, 0, POLLIN, deadline);
  return r >= 0 || r == -ECANCELED || r == -EINTR || r == -EAGAIN ? 0 : r;
}
static void fiber_rest(void) { fiber_op(IORING_OP_TIMEOUT, -1, 0, 0, 0, 0, now_ns() + 1000000); }
/* What goes through the page cache is done at once: the ring gives a write to one of the kernel's threads, some ten times
 * the work of a small one. A read that would wait for the disk says so. For a write ext4 has no such answer and btrfs gives
 * it always, yet one may wait, behind too much that is not on the disk yet. After one that took longer than `WRITE_LONG` the
 * next ones are watched, and once one of those really slept (on a busy machine the thread may just not have had its turn),
 * the ring gets them for a hundred times as long: the thread stands still for some hundredth of the time. */
#define WRITE_SMALL (64 << 10)
#define WRITE_LONG 1000000 /* ns */
#define READ_TOGETHER 8 /* with so many others ready their reads go to the ring in one call, which is cheaper than a call each */
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_at_once, g_slow_write; /* so many went without the ring; how long one takes, in ms */
#define AT_ONCE() atomic_fetch_add(&g_at_once, 1)
#define SLOW_WRITE() atomic_load(&g_slow_write)
/* How many since it was asked last; from now on a write sleeps that long, or below 0 it is busy for 2 ms. */
int32_t pion_aio_test_switches(void);
int32_t pion_aio_test_switches(void) { return (int32_t)t_sched->switches; }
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
/* How often this thread gave up its turn by itself. */
static int64_t naps(void) {
  struct rusage u;
  return getrusage(RUSAGE_THREAD, &u) ? 0 : u.ru_nvcsw;
}
/* Whether it was done, `n` as the system call answered. */
static int file_at_once(int32_t opcode, slot *s, uint8_t *p, int32_t len, int64_t at, int32_t *n) {
  if (s->direct) return 0;
  if (opcode == IORING_OP_READ) {
    if (t_sched->nready >= READ_TOGETHER) return 0;
    *n = (int32_t)preadv2(s->fd, &(struct iovec){p, (size_t)len}, 1, at, RWF_NOWAIT);
    return *n >= 0;
  }
  sched *w = t_sched;
  int64_t t = now_ns();
  if (opcode != IORING_OP_WRITE || len > WRITE_SMALL || t < w->write_rest) return 0;
  int64_t slept = t < w->write_watch ? naps() : -1;
  *n = (int32_t)pwrite(s->fd, p, (size_t)len, at);
  int e = errno;
  if (SLOW_WRITE() > 0) usleep((useconds_t)SLOW_WRITE() * 1000);
  while (SLOW_WRITE() < 0 && now_ns() - t < 2 * WRITE_LONG) {}
  int64_t now = now_ns(), took = now - t;
  if (took > WRITE_LONG) {
    if (slept >= 0 && naps() > slept) w->write_rest = now + 100 * took;
    w->write_watch = now + 200 * took;
  }
  errno = e;
  return 1; /* also if it failed: then it is known why */
}
/* As `pread`, `pwrite` and `fsync` answer. A cancel does not end it, as it does not end those. */
static int32_t fiber_file(int32_t opcode, slot *s, uint8_t *p, int32_t len, int64_t at) {
  fiber *me = t_sched->cur;
  int32_t n;
  if (file_at_once(opcode, s, p, len, at, &n)) {
    int e = errno;
    AT_ONCE();
    fiber_turn();
    errno = e;
    return n;
  }
  me->firm = 1;
  n = fiber_op(opcode, s->fd, (uint64_t)(uintptr_t)p, (uint32_t)len, (uint64_t)at, 0, FOREVER);
  me->firm = 0;
  if (n == -EAGAIN) /* a file system that cannot start it without waiting */
    return (int32_t)(opcode == IORING_OP_READ ? pread(s->fd, p, (size_t)len, at) : opcode == IORING_OP_WRITE ? pwrite(s->fd, p, (size_t)len, at) : fsync(s->fd));
  if (n >= 0) return n;
  errno = -n;
  return -1;
}
/* What sleeps in its own way (the system's resolver, `blocking`) gets a thread, and the task waits for that. With no
 * thread left it runs here, and holds up the others. */
typedef struct {
  int32_t (*f)(void *);
  void *with;
  int over, err;
  int32_t r;
} aside;
static void *aside_main(void *v) {
  aside *a = v;
  a->r = a->f(a->with);
  a->err = errno;
  poke(a->over);
  return NULL;
}
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_asides;
int32_t pion_aio_test_asides(void);
int32_t pion_aio_test_asides(void) { return atomic_load(&g_asides); }
#endif
static int32_t fiber_aside(int32_t (*f)(void *), void *with) {
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_asides, 1);
#endif
  aside a = {.f = f, .with = with, .over = wake_new()};
  pthread_t th;
  pthread_attr_t how;
  int bad = a.over < 0 || pthread_attr_init(&how);
  if (!bad) {
    bad = pthread_attr_setstacksize(&how, WORKER_STACK) || pthread_create(&th, &how, aside_main, &a);
    pthread_attr_destroy(&how);
  }
  if (bad) {
    if (a.over >= 0) close(a.over);
    return f(with);
  }
  fiber *me = t_sched->cur;
  me->firm = 1;
  fiber_op(IORING_OP_POLL_ADD, a.over, 0, 0, 0, POLLIN, FOREVER);
  me->firm = 0;
  pthread_join(th, NULL); /* also when the wait failed */
  close(a.over);
  errno = a.err;
  return a.r;
}
typedef struct {
  const char *name, *service;
  const struct addrinfo *hints;
  struct addrinfo **out;
} lookup;
static int32_t look_up(void *v) {
  lookup *l = v;
  return getaddrinfo(l->name, l->service, l->hints, l->out);
}
static int fiber_lookup(const char *name, const char *service, const struct addrinfo *hints, struct addrinfo **out) {
  return fiber_aside(look_up, &(lookup){name, service, hints, out});
}

/* ---- A task that needs more stack than it has ---- */
static struct sigaction g_segv_before;
static void out_of_stack(int sig, siginfo_t *what, void *context) {
  (void)context;
  const sched *s = t_sched;
  uintptr_t at = (uintptr_t)what->si_addr, low = s && s->cur->stack ? (uintptr_t)s->cur->stack : 0;
  if (low && at >= low && at < low + FIBER_GUARD) {
    static const char text[] = "aio: a task needs more stack than the 8 MiB it has (recursion without an end?)\n";
    if (write(2, text, sizeof text - 1) < 0) {}
  }
  sigaction(sig, &g_segv_before, NULL); /* it happens again, and ends the program as it always would */
}
static void watch_stacks(void) {
  struct sigaction now;
  if (sigaction(SIGSEGV, NULL, &now) || (now.sa_flags & SA_SIGINFO) || now.sa_handler != SIG_DFL) return; /* somebody else's */
  g_segv_before = now;
  struct sigaction ours = {.sa_sigaction = out_of_stack, .sa_flags = SA_SIGINFO | SA_ONSTACK};
  sigemptyset(&ours.sa_mask);
  sigaction(SIGSEGV, &ours, NULL);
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
static _Atomic int32_t g_stalls;
static void *stall_watch(void *v) {
  (void)v;
  for (;;) {
    nanosleep(&(struct timespec){.tv_sec = 1}, NULL);
    pthread_mutex_lock(&g_watch_lock);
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
    pthread_mutex_unlock(&g_watch_lock);
  }
  return NULL;
}
static void watch_begin(void) {
  pthread_t th;
  pthread_attr_t a;
  if (pthread_attr_init(&a)) return;
  pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&a, 128 << 10);
  if (pthread_create(&th, &a, stall_watch, NULL)) {} /* then nobody says it */
  pthread_attr_destroy(&a);
}

/* ---- Tasks ---- */
static void fresh_add(seat *v, fiber *f, int waits);
static void task_gone(group *g);
static fiber *g_stacks; /* of nobody, under `g_watch_lock`: tasks may begin on one thread and end on another */
#ifdef PION_AIO_TESTING
int32_t pion_aio_test_stacks(void);
int32_t pion_aio_test_stacks(void) {
  int32_t n = 0;
  pthread_mutex_lock(&g_watch_lock);
  for (const fiber *f = g_stacks; f; f = f->next) n++;
  pthread_mutex_unlock(&g_watch_lock);
  return n;
}
#endif
static void fiber_free(fiber *f) {
#if defined(__SANITIZE_THREAD__)
  __tsan_destroy_fiber(f->shadow);
#endif
#if defined(__SANITIZE_ADDRESS__)
  __asan_unpoison_memory_region(f->stack, FIBER_STACK); /* it ends in the middle; GCC 11 keeps that for the next `mmap` */
#endif
  munmap(f->stack, FIBER_STACK);
  free(f);
}
static void fiber_back(sched *s, fiber *f) {
  if (s->seats && s->nidle >= 2 * FIBER_WARM) { /* for the thread that lacks them */
    pthread_mutex_lock(&g_watch_lock);
    for (; s->nidle > FIBER_WARM; s->nidle--) {
      fiber *x = s->idle;
      s->idle = x->next;
      x->next = g_stacks;
      g_stacks = x;
    }
    pthread_mutex_unlock(&g_watch_lock);
  }
  s->nidle++;
  f->next = s->idle;
  s->idle = f;
}
/* One task, until the stack is somebody else's. `JUMP`: a part of nobody, since the compiler would keep where the thread's
 * own things are (arm64 has that in a register), and this stack may come back on another thread. So nothing in here uses
 * any of them behind `fiber_next`. */
static JUMP void fiber_once(void) {
  sched *s = t_sched;
  fiber *me = s->cur;
  me->waited = 0;
  me->before = NULL;
  if ((me->behind = s->here)) s->here->before = me;
  s->here = me;
  me->run(me->closure);
  pion_rc_dec(me->closure); /* the task itself ended in there (`pion_aio_task_end`) */
  me->closure = NULL;
  if (me->before) me->before->behind = me->behind;
  else s->here = me->behind;
  if (me->behind) me->behind->before = me->before;
  group *g = me->leaves;
  me->leaves = NULL;
  if (g) task_gone(g); /* from here on the group may be over, on another thread too */
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
  if (s->nidle >= FIBER_WARM) { /* what is below here is of no use to anybody */
    uintptr_t low = (uintptr_t)me->stack + FIBER_GUARD, page = (uintptr_t)sysconf(_SC_PAGESIZE); /* up to 64 KiB on arm64 */
    uintptr_t here = ((uintptr_t)__builtin_frame_address(0) - 4096) & ~(page - 1); /* what runs now needs less than that */
#ifdef PION_AIO_TESTING
    volatile uint64_t mark = 0x5afe5afe; /* a wrong page size would have the system round up, over what still runs here */
#endif
    int e = madvise((void *)low, here - low, MADV_DONTNEED);
#ifdef PION_AIO_TESTING
    if (e || mark != 0x5afe5afe) abort();
#endif
    (void)e;
  }
#endif
  fiber_back(s, me);
  fiber_next(s, 1); /* comes back as another task */
}
static void fiber_main(void) {
  fiber_landed(t_sched->cur);
  for (;;) fiber_once();
}
static fiber *fiber_new(sched *s) {
  if (!s->idle && s->seats) {
    pthread_mutex_lock(&g_watch_lock);
    for (fiber *x; s->nidle < FIBER_WARM && (x = g_stacks); s->nidle++) {
      g_stacks = x->next;
      x->next = s->idle;
      s->idle = x;
    }
    pthread_mutex_unlock(&g_watch_lock);
  }
  fiber *f = s->idle;
  if (f) {
    s->idle = f->next;
    s->nidle--;
  } else {
    if (!(f = calloc(1, sizeof *f))) return NULL;
    char *m = mmap(NULL, FIBER_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_STACK, -1, 0);
    if (m == MAP_FAILED || mprotect(m, FIBER_GUARD, PROT_NONE)) {
      if (m != MAP_FAILED) munmap(m, FIBER_STACK);
      free(f);
      return NULL;
    }
    madvise(m, FIBER_STACK, MADV_NOHUGEPAGE); /* else each one could take 2 MiB */
    f->stack = m;
    void **top = (void **)(void *)(m + FIBER_STACK) - 2;
#ifdef __x86_64__
    *--top = NULL; /* where a caller would be */
#endif
    f->at = (place){top, NULL, (void *)(uintptr_t)fiber_main, 0};
#if defined(__SANITIZE_THREAD__)
    f->shadow = __tsan_create_fiber(0);
#endif
  }
  atomic_store(&f->on, s);
  return f;
}
static void fiber_give(fiber *f, task *t) {
  f->of = f->t = t;
  f->g = NULL;
  t->fib = f;
}
/* It begins when the caller waits next, or somewhere else before that. Where it can only begin on this thread, the counts
 * of its closure stay this thread's own. */
static void fiber_start(fiber *f, void *run, void *closure, int waits) {
  f->at.fp = fp_now(); /* as a thread takes it from the one that starts it */
  f->run = (void (*)(void *))(uintptr_t)run;
  f->closure = closure;
  if (f->of->in->at) {
    pion_enter_mt();
    pion_rc_freeze(closure); /* by now: who takes it from here cannot, while this thread goes on */
    pion_rc_inc(closure);
    fresh_add(f->of->in->at, f, waits);
    return;
  }
  pion_rc_inc(closure);
  atomic_fetch_add_explicit(&f->on->busy, 1, memory_order_relaxed);
  fiber_ready(f);
}
static int32_t sched_enter(void) {
  sched *s = t_sched;
  if (!s) {
    if (!(s = calloc(1, sizeof *s))) return -ENOMEM;
    if ((s->wake_fd = wake_new()) < 0) { int32_t e = s->wake_fd; free(s); return e; }
    int32_t e = ring_open(&s->r, 256, 8192, 0);
    if (e < 0) { close(s->wake_fd); free(s); return e; }
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, watch_stacks);
    stack_t had;
    if (!sigaltstack(NULL, &had) && (had.ss_flags & SS_DISABLE) && (s->alt = malloc(ALT_STACK)))
      sigaltstack(&(stack_t){.ss_sp = s->alt, .ss_size = ALT_STACK}, NULL);
    s->cur = &s->first;
    atomic_store(&s->first.on, s);
#if defined(__SANITIZE_THREAD__)
    s->first.shadow = __tsan_get_current_fiber();
#endif
    static pthread_once_t watched = PTHREAD_ONCE_INIT;
    pthread_once(&watched, watch_begin);
    pthread_mutex_lock(&g_watch_lock);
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
  fiber *left = g_watched ? NULL : g_stacks;
  if (left) g_stacks = NULL;
  pthread_mutex_unlock(&g_watch_lock);
  for (fiber *next; left; left = next) { next = left->next; fiber_free(left); }
  while (atomic_load(&s->posting)) sched_yield(); /* `fiber_post` */
  if (s->alt) sigaltstack(&(stack_t){.ss_flags = SS_DISABLE}, NULL);
  free(s->alt);
  ring_close(&s->r);
  close(s->wake_fd);
  for (fiber *f = s->idle, *next; f; f = next) { next = f->next; fiber_free(f); }
  t_sched = NULL;
  free(s);
}
