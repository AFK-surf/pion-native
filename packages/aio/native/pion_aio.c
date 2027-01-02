/* See pion_aio.h, and "aio" in AGENTS.md for the rules this file keeps.
 *
 * Parts: handles | the Io, its tasks and groups | the fake | direct calls | the thread pool |
 * batches (common) | batches over epoll, kqueue and threads | batches over io_uring | entry points.
 * Windows' own part is pion_aio_iocp.h. */
#define _GNU_SOURCE
#define _CRT_SECURE_NO_WARNINGS /* Microsoft's headers warn of `strerror` */
#include "pion_aio.h"
#include <errno.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include "pion_aio_win.h"
#else
#include <dirent.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#endif
#ifdef __linux__
#include <linux/aio_abi.h>
#include <linux/io_uring.h>
#include <linux/openat2.h>
#include <linux/time_types.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#ifndef IOCB_FLAG_RESFD
#define IOCB_FLAG_RESFD (1 << 0)
#endif
#ifndef RWF_NOWAIT
#define RWF_NOWAIT 0x00000008
#endif
#ifdef PION_AIO_TESTING
_Atomic int32_t pion_aio_test_no_preadv2; /* as if the kernel had none */
#define HAS_PREADV2() (!atomic_load(&pion_aio_test_no_preadv2) || (errno = ENOSYS, 0))
#else
#define HAS_PREADV2() 1
#endif
/* What the system has in memory, and no more. By the number of `preadv2`, which glibc has had since 2.26, and musl since 1.2.5. Where the
 * kernel has no such call (before 4.6) that is as with a file that cannot say, so EOPNOTSUPP, as from glibc: then `fiber_file` just reads. */
static ssize_t read_cached(int fd, void *p, size_t len, int64_t at) {
  ssize_t n = HAS_PREADV2() ? syscall(__NR_preadv2, fd, &(struct iovec){p, len}, 1, (long)at, (long)(at >> 32), RWF_NOWAIT) : -1;
  if (n < 0 && errno == ENOSYS) errno = EOPNOTSUPP;
  return n;
}
#endif
#include "pion_aio_sanitize.h"
#ifdef __APPLE__
#include <sys/mount.h>
#include <TargetConditionals.h>
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
#include <mach/mach.h>
#endif
#include "pion_aio_mac.h" /* the last one: it changes the error numbers */
#endif
#ifndef OWN_ERRNO
#define OWN_ERRNO errno
#endif
#ifdef PION_AIO_TESTING
/* Whether this is the one behind so many others, which a test counts down. -1: none is, -2: each. */
static int falls_on(_Atomic int32_t *behind) {
  int32_t n = atomic_load(behind);
  while (n >= 0 && !atomic_compare_exchange_weak(behind, &n, n - 1)) {}
  return !n || n == -2;
}
static _Atomic int32_t g_room_behind = -1;
static const char *_Atomic g_no_room_at;
static int no_room(const char *at) {
  if (!falls_on(&g_room_behind)) return 0;
  atomic_store(&g_no_room_at, at);
  return 1;
}
int32_t pion_aio_test_no_room(int32_t behind) { return atomic_exchange(&g_room_behind, behind); }
const char *pion_aio_test_no_room_at(void) { return atomic_load(&g_no_room_at); }
#define IN_WORDS(line) #line
#define LINE_OF(line) IN_WORDS(line)
#define NO_ROOM() no_room(__FILE__ ":" LINE_OF(__LINE__))
#define malloc(n) (NO_ROOM() ? NULL : malloc(n))
#define calloc(n, size) (NO_ROOM() ? NULL : calloc(n, size))
#define realloc(p, n) (NO_ROOM() ? NULL : realloc(p, n))
#ifdef _WIN32
#define _aligned_malloc(n, at) (NO_ROOM() ? NULL : _aligned_malloc(n, at))
#define VirtualAlloc(...) (NO_ROOM() ? (SetLastError(ERROR_NOT_ENOUGH_MEMORY), NULL) : VirtualAlloc(__VA_ARGS__))
#else
#define posix_memalign(to, at, n) (NO_ROOM() ? ENOMEM : posix_memalign(to, at, n))
#define mmap(...) (NO_ROOM() ? (OWN_ERRNO = ENOMEM, MAP_FAILED) : mmap(__VA_ARGS__))
#endif
#endif

#define CANCELED PION_AIO_E_CANCELED
#define TIMED_OUT PION_AIO_E_TIMED_OUT
#define CLOSED PION_AIO_E_CLOSED
#define INVALID PION_AIO_E_INVALID
#define UNSUPPORTED PION_AIO_E_UNSUPPORTED
#define HANGS (-6001) /* fake: this operation does not end by itself */
#define FOREVER INT64_MAX
/* Tasks that are no threads. Whether the linker led what Pion itself waits with to this library, which MSVC's own cannot do,
 * the program finds out once it runs (`pion_aio_waits.h`). With `PION_AIO_NO_FIBERS` the library is what iOS and Windows on ARM get, so that its
 * tests can run anywhere. */
#ifdef PION_AIO_NO_FIBERS
#elif (defined(__linux__) || (defined(__APPLE__) && TARGET_OS_OSX)) && (defined(__x86_64__) || defined(__aarch64__))
#define FIBERS 1
#elif defined(_WIN32) && defined(__x86_64__)
#define FIBERS 1
#include "pion_aio_win_fibers.h"
#endif

/* What this library has to say goes to stderr, and in a test to where that reads it. */
#ifdef PION_AIO_TESTING
extern _Thread_local FILE *pion_aio_test_log;
#define SAY_TO (pion_aio_test_log ? pion_aio_test_log : stderr)
#else
#define SAY_TO stderr
#endif
/* Whatever a test may set to something else is as wide as what the library has there without tests: else that one computes with fewer bits, and neither the tests nor UBSan see it. */
#define AS_WIDE(constant, set) _Static_assert(sizeof(constant) == sizeof(set), #constant " is of another width in the tests than in the library")
#if defined(PION_AIO_TESTING) && !defined(_WIN32)
static void lock_none(void);
#else
#define lock_none() ((void)0)
#endif
/* A line of it. Where nobody reads stderr any more, writing there brings a `SIGPIPE`, which would end the program over a hint. So
 * this one is taken back, and no other. */
static void say_line(const char *line) {
#ifdef _WIN32
  fputs(line, SAY_TO);
#elif defined(__APPLE__) /* there any thread may get it, whatever this one keeps out */
  flockfile(SAY_TO); /* what is set is the file's, and another thread may be here too */
  int fd = fileno(SAY_TO), never = fcntl(fd, F_GETNOSIGPIPE);
  fcntl(fd, F_SETNOSIGPIPE, 1);
  fputs(line, SAY_TO);
  if (!never) fcntl(fd, F_SETNOSIGPIPE, 0);
  funlockfile(SAY_TO);
#else
  sigset_t pipes, had, due;
  sigemptyset(&pipes);
  sigaddset(&pipes, SIGPIPE);
  pthread_sigmask(SIG_BLOCK, &pipes, &had);
  sigpending(&due);
  if (fputs(line, SAY_TO) < 0 && !sigismember(&due, SIGPIPE)) sigtimedwait(&pipes, NULL, &(struct timespec){0});
  pthread_sigmask(SIG_SETMASK, &had, NULL);
#endif
}
/* It waits for whoever writes there just then, which may be a task that holds up all others of its thread. So never with a lock that whoever takes over
 * needs, or both wait for ever: in a test nobody may have one that threads share. */
static void say(const char *line) {
  lock_none();
  say_line(line);
}
#ifdef PION_AIO_TESTING
void pion_aio_test_say(const char *line) { say(line); }
#endif
#if defined(FIBERS) || defined(PION_AIO_TESTING)
/* Where it cannot go on. Also with nobody to read that line the program ends as `abort` has it end. */
static _Noreturn void say_last(const char *line) {
  say_line(line);
  abort();
}
#endif
/* Whoever opens something first: from then on a `fork` leaves the child what it can use, see `pion_aio_fork.h`. */
#ifdef _WIN32
#define hear_forks() ((void)0)
#else
static int hear_forks(void);
#endif
/* While something is looked at again and again: whoever shares the core gets more of it meanwhile. */
#if defined(__x86_64__) || defined(__i386__)
#define relax() __builtin_ia32_pause()
#elif defined(__aarch64__)
#define relax() __asm__ volatile("yield")
#else
#define relax() __asm__ volatile("" ::: "memory")
#endif
#ifndef _WIN32
typedef pthread_mutex_t mu;
typedef pthread_cond_t cv;
#define MU_INIT PTHREAD_MUTEX_INITIALIZER
static void mu_init(mu *m) { pthread_mutex_init(m, NULL); }
static void mu_destroy(mu *m) { pthread_mutex_destroy(m); }
static void mu_unlock(mu *m) { pthread_mutex_unlock(m); }
static void cv_init(cv *c) { /* its waits that have an end go by the clock that nobody sets */
#ifdef __APPLE__
  pthread_cond_init(c, NULL);
#else
  pthread_condattr_t a;
  pthread_condattr_init(&a);
  pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
  pthread_cond_init(c, &a);
  pthread_condattr_destroy(&a);
#endif
}
static void cv_destroy(cv *c) { pthread_cond_destroy(c); }
static void cv_wait(cv *c, mu *m) { pthread_cond_wait(c, m); }
static void cv_all(cv *c) { pthread_cond_broadcast(c); }
static void cv_one(cv *c) { pthread_cond_signal(c); }
static int64_t now_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
static void cv_wait_ns(cv *c, mu *m, int64_t ns) { /* or longer */
#ifdef __APPLE__ /* it cannot be told of another clock, but takes how long as well */
  pthread_cond_timedwait_relative_np(c, m, &(struct timespec){(time_t)(ns / 1000000000), (long)(ns % 1000000000)});
#else
  ns += now_ns();
  pthread_cond_timedwait(c, m, &(struct timespec){.tv_sec = (time_t)(ns / 1000000000), .tv_nsec = (long)(ns % 1000000000)});
#endif
}
#undef CLOCK_REALTIME /* nothing here goes by the clock on the wall: where that is set back whoever waits would wait for so much longer */
/* What a lock guards here is mostly done in some 100 ns. Yet whoever finds a `pthread_mutex_t` taken goes to sleep at once, and to be called again
 * takes many times as long, also for the one that has to call. So it is tried for `SOON_NS` first. */
#define SOON_NS 1000
#ifdef PION_AIO_TESTING /* 0: this thread found a lock taken, 1: it goes to sleep for it */
static void (*_Atomic g_finds_taken)(int32_t);
void pion_aio_test_finds_taken(void (*f)(int32_t));
void pion_aio_test_finds_taken(void (*f)(int32_t)) { atomic_store(&g_finds_taken, f); }
static void finds_taken(int32_t sleeps) {
  void (*f)(int32_t) = atomic_load(&g_finds_taken);
  if (f) f(sleeps);
}
#else
#define finds_taken(sleeps) ((void)0)
#endif
static __attribute__((noinline)) void lock_tries(pthread_mutex_t *m) {
  int64_t until = now_ns() + SOON_NS;
  for (int i = 1;; i++) {
    for (int k = 0; k < 4; k++) relax();
    if (!pthread_mutex_trylock(m)) return;
    finds_taken(0);
    if (!(i & 3) && now_ns() >= until) break;
  }
  finds_taken(1);
  pthread_mutex_lock(m);
}
static void lock_soon(pthread_mutex_t *m) { if (pthread_mutex_trylock(m)) lock_tries(m); }
static void mu_lock(mu *m) { lock_soon(m); }
#else
#define lock_soon(m) pthread_mutex_lock(m) /* Windows does so by itself */
#ifdef PION_AIO_TESTING
void pion_aio_test_finds_taken(void (*f)(int32_t));
void pion_aio_test_finds_taken(void (*f)(int32_t)) { (void)f; }
#endif
#endif
#ifdef PION_AIO_TESTING
/* So many of these locks this thread has: with one of them nobody is told anything, see `to_tell`. */
static _Thread_local int32_t t_locks;
static __attribute__((noinline)) void has_lock(int32_t n) { t_locks += n; }
static __attribute__((noinline)) void has_none(void) {
  if (!t_locks) return;
  fprintf(stderr, "aio: a thread is told something with the lock of an Io held\n");
  abort();
}
#endif
/* A lock that threads share is known to a `fork`, and taken in the same order as there, or the tests end here. */
#if defined(PION_AIO_TESTING) && !defined(_WIN32)
static void lock_known(const void *m, const char *name), lock_in_order(const void *m, const char *name), lock_left(const void *m);
#define mu_lock(m) (lock_in_order(m, #m), mu_lock(m), has_lock(1))
#define mu_unlock(m) (has_lock(-1), lock_left(m), mu_unlock(m))
#define pthread_mutex_lock(m) (lock_in_order(m, #m), pthread_mutex_lock(m))
#define lock_soon(m) (lock_in_order(m, #m), lock_soon(m))
#define pthread_mutex_trylock(m) (lock_known(m, #m), pthread_mutex_trylock(m)) /* it waits for nobody */
#define pthread_mutex_unlock(m) (lock_left(m), pthread_mutex_unlock(m))
#else
#ifdef PION_AIO_TESTING
#define mu_lock(m) (mu_lock(m), has_lock(1))
#define mu_unlock(m) (has_lock(-1), mu_unlock(m))
#endif
#define lock_known(m, name) ((void)0)
#endif
#ifdef PION_AIO_TESTING
/* So often this thread slept in what may end late on macOS, see `poll_until`. */
int32_t pion_aio_test_late_sleeps(void);
#ifdef __APPLE__
static _Thread_local int32_t t_late_sleeps;
int32_t pion_aio_test_late_sleeps(void) { return t_late_sleeps; }
#define nanosleep(...) (t_late_sleeps++, nanosleep(__VA_ARGS__))
#define pthread_cond_timedwait_relative_np(...) (t_late_sleeps++, pthread_cond_timedwait_relative_np(__VA_ARGS__))
#else
int32_t pion_aio_test_late_sleeps(void) { return 0; }
#endif
#ifdef __linux__
static _Atomic int32_t g_as_deaf, g_deaf_asked;
#define AS_DEAF() atomic_load(&g_as_deaf)
#endif
#endif
#ifndef AS_DEAF
#define AS_DEAF() 0
#endif

/* So many locks are shared by the lines of all connections (`pion_aio_send.h`), as many by all that tasks wait for
 * (`pion_aio_waits.h`), and as many by those who open a ring. Whoever forks takes them all, and ThreadSanitizer knows of no more than 64 that one thread has. */
#ifdef __SANITIZE_THREAD__
#define SHARED_BITS 3
#else
#define SHARED_BITS 6
#endif
#define SHARED (1 << SHARED_BITS)
static unsigned share_of(const void *at) { return (unsigned)(((uintptr_t)at >> 4) * 0x9E3779B97F4A7C15u >> (64 - SHARED_BITS)); }

/* ---- Handles ----
 * handle = generation << SLOT_BITS | slot. A slot's state word is generation << GEN_AT | closing | pins.
 * Closing never waits: it ends the handle at once, and whoever lets go of the last pin frees what is behind
 * it. So a descriptor stays open, and its number unused, for as long as any call or the kernel uses it. */
enum { K_IO = 1, K_TASK, K_LISTENER, K_CONN, K_FILE, K_BATCH, K_UDP };
enum { IF_DELETED = 1, DRAGS, LARGE_FILE = 256 << 10 }; /* `slot.drags`: only if somebody deletes it meanwhile, which counts from that size on; or in any case */
#define DRAGS_OF(s) __atomic_load_n(&(s)->drags, __ATOMIC_RELAXED)
#define SLOT_BITS 20
#define SLOTS (1 << SLOT_BITS)
#define MAX_GEN ((INT64_C(1) << 42) - 1)
#define PINS UINT64_C(0xfffff) /* one for each slot: every task may be inside a call on the same Io */
#define CLOSING (PINS + 1)
#define GEN_AT (SLOT_BITS + 1)
#define CHUNK 65536 /* tables with a place for each slot grow by so many */
#define CHUNKS (SLOTS / CHUNK)
#ifdef _WIN32
#define SLOT_SIZE 128 /* the second line is for tasks that wait there, and for `out` */
#else
#define SLOT_SIZE 64 /* a line of the cache (one of Apple's holds two slots): a call finds there all that it asks of a connection */
#endif
typedef struct {
  _Alignas(SLOT_SIZE) _Atomic uint64_t state;
  _Atomic int64_t owner; /* handle of the Io it belongs to */
  int32_t fd;
  int32_t at;                /* which slot this is */
  union {
    struct {
      union {
        int32_t next_free;
        _Atomic int32_t mine;  /* in the child of a `fork`, see `bell_in` */
      };
      union {
        _Atomic int32_t has;   /* an Io: so many things open that its `shutdown` closes, so 0 in the end; changed under the table's lock */
        _Atomic int32_t whole; /* a connection on macOS: see `whole_of` */
#ifdef __linux__
        _Atomic int32_t held_in_ring; /* Linux io_uring: set while an abandoned ring may still hold an op on this socket */
#endif
      };
    };
#ifdef _WIN32
    mu in;                   /* a connection: who receives there has it alone, see `recv_now` */
#endif
  };
  _Atomic uint8_t kind;
  union {
    uint8_t ours;            /* a connection that this side opened: what comes there is an answer */
    uint8_t drags;           /* a file: whether it may take long to close it, see `may_drag` */
  };
  uint8_t shared;            /* a socket in the child of a `fork` that its parent has, too: MSG_DONTWAIT, else 0 (see `bell_in`) */
#ifdef _WIN32
  _Atomic uint8_t ends;      /* a connection: its sending side is about to end, or has. See `end_sending` */
#endif
  union {                    /* a connection has nothing of the first four */
    struct {
      uint8_t direct, six, over; /* six: an IPv6 listener; over: an Io that takes no new handles, under the table's lock */
      uint8_t asked;         /* a listener: see `turn_wait` */
    };
    _Atomic uint32_t user;   /* a connection: the task that has it to itself, or that several use it: see `has_to_itself` */
  };
  void *p; /* an io, task, batch or fake object */
  struct sending *first;     /* of a connection: those that wait to send, see `pion_aio_send.h` */
  _Atomic int32_t line;      /* and whether one does: LINE_* below */
  /* Rings when it closes, for those that the system does not wake then. macOS: of a listener or a socket for datagrams, since
   * `shutdown` wakes nobody who waits there. Linux: of a listener, where that is so too (`is_deaf`). In the child of a `fork`: of
   * all that was open before, once somebody waited there (`bell_in`). Windows: of a connection, see `room_bell`. */
  _Atomic int32_t bell;
#ifdef _WIN32
  _Alignas(64) mu out;        /* of a connection: all who hand the system something to send have it together, and who ends that side has it alone */
#ifdef FIBERS
  mu mu;                      /* of the next four. Only that of a `home` is taken with it */
  struct asked *asks;         /* about this socket: `ask_again` */
  struct home *_Atomic home;  /* the thread whose port tells of it: `pion_aio_fiber_notes.h` */
  _Atomic int32_t elsewhere;  /* so many waits in a row were not at its `home` */
  _Atomic uint8_t mute;       /* this side sends no more: nobody waits until it can */
  /* The rest is its home's alone. */
  int8_t armed;               /* what the system is to tell of next */
  int16_t wanted;             /* its place in `wants`, from 1 on */
  struct on_fd *waits[2];     /* who waits there, to read and to write: the last one */
  int64_t let_go;             /* the handle, from the packet that says that its note is gone until the system takes a new one: it may refuse that */
#endif
#endif
} slot;
/* `slot.line`, used by `pion_aio_fiber.h` and `pion_aio_send.h`. */
enum { LINE_FREE, LINE_ONE, LINE_SOME, LINE_LEFT };
_Static_assert(sizeof(slot) == SLOT_SIZE, "whole lines for each");
static slot g_first[CHUNK];
static slot *_Atomic g_slots[CHUNKS] = {g_first}; /* made when they are needed, never freed: a handle may outlive all else */
static slot *slot_at(int64_t h) {
  int32_t i = (int32_t)(h & (SLOTS - 1));
  slot *c = atomic_load_explicit(&g_slots[i / CHUNK], memory_order_acquire);
  return c ? &c[i % CHUNK] : NULL;
}
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_full;
static void (*_Atomic g_on_sweep)(void);
void pion_aio_test_on_sweep(void (*f)(void)) { atomic_store(&g_on_sweep, f); }
#endif
#ifdef PION_AIO_TESTING
static _Atomic int64_t g_passed; /* steps that must not grow with how many wait: past others, or in vain */
int64_t pion_aio_test_passed(void) { return atomic_load(&g_passed); }
#define PASSED() atomic_fetch_add(&g_passed, 1)
#else
#define PASSED() ((void)0)
#endif
static mu g_table_lock = MU_INIT; /* a leaf: nothing is locked under it */
static int32_t g_free = -1, g_used = 1;                          /* slot 0 stays unused, so 0 is no handle */
#ifdef PION_AIO_TESTING
static int32_t g_nfree; /* how many there are from `g_free` on */
#define FREED(n) (g_nfree += (n))
static int32_t g_sweep_from = 1; /* nothing is open in a slot before it, all that `pion_aio_test_skip_slots` left out */
#define SWEEP_FROM g_sweep_from
#else
#define FREED(n) ((void)0)
#define SWEEP_FROM 1
#endif
static void thing_ends(slot *s);
static void behind_ends(int32_t kind, void *p);
static void close_handle(int64_t h);
/* Pion's own, `pion_rt.h`. */
extern void *pion_alloc_uninit(uint32_t size, uint16_t tag, void (*drop)(void *));
extern void *pion_alloc(uint32_t size, uint16_t tag, void (*drop)(void *));
#define WORKER_STACK (8u << 20) /* of every thread that runs what Pion wrote: as the main thread's and those of its `spawn` */
extern void pion_enter_mt(void);
extern void pion_rc_freeze(void *);
extern void pion_rc_inc(void *);
extern void pion_rc_dec(void *);

static int slots_find(void);
/* Whether there is a slot to take, under the table's lock. */
static int has_slot(void) {
  if (g_free >= 0) return 1;
  if (g_used == SLOTS) return slots_find();
  if (slot_at(g_used)) return 1;
  uintptr_t c = (uintptr_t)calloc(CHUNK + 1, sizeof(slot)); /* one more, since it may begin inside a line */
  if (c) atomic_store_explicit(&g_slots[g_used / CHUNK], (slot *)((c + SLOT_SIZE - 1) & ~(uintptr_t)(SLOT_SIZE - 1)), memory_order_release);
  return c || slots_find();
}
/* Whether nothing more can be opened. Asked before a client is taken: one that waits outside can still be let in later. */
static int table_full(void) {
#ifdef PION_AIO_TESTING
  if (atomic_load(&g_full)) return 1;
#endif
  mu_lock(&g_table_lock);
  int full = !has_slot();
  mu_unlock(&g_table_lock);
  return full;
}

static int64_t handle_of(const slot *s, uint64_t state) { return (int64_t)(state >> GEN_AT << SLOT_BITS) | s->at; }

/* What `shutdown` closes: tasks and batches it only tells. */
static int is_thing(int32_t kind) { return kind == K_CONN || kind == K_LISTENER || kind == K_UDP || kind == K_FILE; }

#ifndef _WIN32
/* In the child of a `fork`: its parent has it, too (`bell_in`). */
static void share(slot *s) {
  s->shared = MSG_DONTWAIT;
  atomic_store(&s->mine, 1);
}
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_as_child;
#endif
#endif

/* The new generation makes the whole slot visible to whoever pins it. */
static int64_t slot_publish(slot *s, int64_t owner, unsigned pins) {
  uint64_t gen = (atomic_load(&s->state) >> GEN_AT) + 1;
  atomic_store_explicit(&s->owner, owner, memory_order_relaxed);
  atomic_store_explicit(&s->state, gen << GEN_AT | pins, memory_order_release);
  return handle_of(s, gen << GEN_AT);
}

/* Takes over `fd` / `p` only when it succeeds. The new handle starts with `pins` pins. All under the lock, so that
 * `shutdown` finds every handle of its Io whole, and none comes after it looked. */
static int64_t slot_new(int32_t kind, int64_t owner, int fd, void *p, unsigned pins) {
  int64_t h = -ENFILE;
  mu_lock(&g_table_lock);
  slot *io = slot_at(owner);
  if (owner && (!io || atomic_load(&io->state) >> GEN_AT != (uint64_t)owner >> SLOT_BITS || io->over)) h = CLOSED;
  else if (has_slot()) {
    slot *s = slot_at(g_free >= 0 ? g_free : g_used);
    if (g_free >= 0) { g_free = s->next_free; FREED(-1); }
    else s->at = g_used++; /* once: `shutdown` reads it without the lock */
    s->fd = fd;
    s->p = p;
    s->direct = s->six = s->over = s->asked = s->ours = s->shared = 0; /* and with the first four `user` */
    s->first = NULL;
    atomic_store(&s->line, 0);
#if defined(_WIN32) && defined(FIBERS)
    atomic_store(&s->mute, 0);
#endif
#if defined(PION_AIO_TESTING) && !defined(_WIN32)
    if (atomic_load(&g_as_child) && is_thing(kind) && kind != K_FILE) share(s);
#endif
    if (is_thing(kind)) atomic_fetch_add(&io->has, 1);
#ifdef _WIN32
    atomic_store(&s->ends, 0);
    mu_init(&s->in); /* and with it `has` */
#else
    atomic_store_explicit(&s->whole, 0, memory_order_relaxed);
#endif
    atomic_store(&s->bell, -1);
    atomic_store(&s->kind, kind);
    h = slot_publish(s, owner, pins);
  }
  mu_unlock(&g_table_lock);
  return h;
}

#ifdef PION_AIO_TESTING
/* What a handle was refused for last on this thread: `Closed` alone does not say which way it came. */
static _Thread_local char t_why[160];
const char *pion_aio_test_why(void) { return t_why; }
#define REFUSE(what, v) (snprintf(t_why, sizeof t_why, "%s: handle %llx, state %llx, kind %d", what, (unsigned long long)h, (unsigned long long)(v), (int)kind), (slot *)NULL)
#else
#define REFUSE(what, v) ((slot *)NULL)
#endif
static slot *pin_with(int64_t h, int32_t kind, uint64_t also) {
  if (h < SLOTS) return REFUSE("no handle", 0); /* generation 0: a slot never used */
  slot *s = slot_at(h);
  if (!s) return REFUSE("no such part of the table", 0);
  uint64_t v = atomic_load(&s->state);
  do {
    if (v >> GEN_AT != (uint64_t)h >> SLOT_BITS) return REFUSE("another generation", v);
    if ((v & CLOSING) || (v & PINS) == PINS) return REFUSE("closing", v);
    if (kind && atomic_load(&s->kind) != kind) return REFUSE("another kind", v);
  } while (!atomic_compare_exchange_weak(&s->state, &v, (v + 1) | also));
  return s;
}
static slot *pin(int64_t h, int32_t kind) { return pin_with(h, kind, 0); }
static int is_closing(slot *s) { return (atomic_load(&s->state) & CLOSING) != 0; }

static void unpin(slot *s) {
  uint64_t v = atomic_fetch_sub(&s->state, 1) - 1;
#ifdef PION_AIO_TESTING
  if (!((v + 1) & PINS)) say_last("aio: a slot is let go of that nobody held\n");
#endif
  if (!(v & CLOSING) || (v & PINS)) return;
  int32_t kind = atomic_load(&s->kind);
  void *behind = s->p;
  if (is_thing(kind)) thing_ends(s);
  uint64_t gen = v >> GEN_AT;
  atomic_store(&s->owner, 0);
  s->p = NULL;
  s->fd = -1;
  mu_lock(&g_table_lock);
  if (gen < (uint64_t)MAX_GEN) { /* a slot whose generations are used up is retired, never reused */
    s->next_free = g_free;
    g_free = s->at;
    FREED(1);
  }
  mu_unlock(&g_table_lock);
  /* Behind that lock, which whoever forks has. macOS copies the memory piece by piece while other threads go on, so in the child the
   * table may be older than what lies behind it: what is open there has to be there all the same. */
  if (!is_thing(kind)) behind_ends(kind, behind);
}

static int64_t deadline_of(int64_t ms) {
  if (ms < 0 || ms > INT64_MAX / 4000000) return FOREVER;
  return ms == 0 ? 0 : now_ns() + ms * 1000000;
}

/* ---- The Io, its tasks and groups ---- */
typedef struct task task;
typedef struct group group;
typedef struct batch batch;
typedef struct op op;
typedef struct fobj fobj;
typedef struct fiber fiber;
typedef struct sched sched;
typedef struct seat seat;
typedef struct tray tray;
#define REASON 224 /* as `Io::info` has room for. It was 96: two lines of the cache more, so what stands behind it lies as it did */
typedef struct {
  _Atomic int32_t refs, closing;
  int32_t mode, max_tasks;
  char reason[REASON];
  int64_t self;
  mu lock; /* everything below, every list of tasks, groups and pool work, every fake object */
  cv cond;  /* a task ended, a pool thread ended, something was canceled or closed */
  int32_t live, placed; /* tasks; places kept for operations of a threads batch. `max_tasks` holds for both */
  int32_t active; /* what the groups wait for, including closures still being let go of */
  int32_t no_ring; /* fibers: whoever begins with it gets an epoll set. 1: the kernel gives it no io_uring, 2: only its batches use one (`Auto` before Linux 6.1.7, or without `/proc`); never changes */
  int32_t strict; /* fibers: they run on hired threads alone, and nobody waits for long there who is bound to one, see `pion_aio_held.h` */
  uint32_t look; /* of the pool, and here since there was room: so many times one looked whom of its threads something holds up. See `pool_minds` */
  group *groups;
  batch *batches;
  _Atomic int32_t nparked; /* in all batches, see `park` */
  uint8_t comes, looks; /* one was called for the `jobs` and has not had the lock since; one looks on for them. See `pool_comes` */
  uint8_t pass, vain; /* so many more go to sleep without looking on, and how many that was the last time, see `pool_looks` */
  op *jobs, *jobs_end;
  cv work;
  int32_t idle;
  _Atomic int32_t queued; /* changes under the lock, but one that looks on reads it without */
  int32_t threads, max_threads;
#ifdef _WIN32
  HANDLE port;   /* of every socket of this Io; none for threads and the fake */
  batch *leader; /* whose thread looks at the port right now */
#endif
  /* fibers, see `pion_aio_cores.h` */
  _Atomic int32_t cores; /* so many threads may run its tasks */
  uint32_t waits; /* of the pool, in us: since when the `jobs` wait, as whoever brought more of them saw it. 0: nobody did since the last was taken */
  seat *seats;     /* one for each that does */
  seat *_Atomic *hired; /* those of its own, `cores` - 1 places */
  _Atomic int32_t nhired, nfresh, watched;
  _Atomic int32_t nidle; /* threads that have nothing to do, and those that could still be hired: whoever has something for one calls it all the same */
  _Atomic int32_t laid; /* 0: nothing lies in the ring of any seat, see `woken_sees` */
  _Atomic int32_t dozes; /* the one that looks sleeps until it is time to look again */
  _Atomic int32_t guests; /* so many of the seats are no hired thread's. Changes under the lock */
  int32_t hiring; /* 2: and somebody else wanted one meanwhile */
#ifdef PION_AIO_TESTING
  _Atomic int32_t hands;
#endif
  _Atomic int32_t brief; /* the last task that told was over without ever waiting, on whichever thread */
  int8_t alone; /* of the pool, and here since there was room: so many of those that were taken last came alone, about. See `pool_took` */
  _Atomic int64_t lasts; /* what idle threads take from others keeps them busy for so many ns, about; 0: they took nothing yet */
#ifndef _WIN32
  sigset_t signals; /* what the last guest blocked that came while nobody was hired. Under the lock */
#endif
  tray *full, *bare; /* what is left of tasks that are over, for whoever starts the next ones, and those with nothing on them. `ntrays` in all */
  int32_t ntrays;
#ifndef _WIN32
  int32_t child; /* `g_child` when what stands here was true last, see `io_here` */
#endif
  /* fake */
  fobj *fakes;
  int32_t *order, order_len;
  int64_t submitted;
  /* the pool, what only those want for whom nobody is free, see `pool_minds` */
  int32_t held;  /* so many of its threads do not count in `max_threads` */
  int32_t minds; /* 0: nobody is there to look, 1: that one sleeps, 2: it looks */
  struct pooled *pooled;
  cv minder;
} io_t;
#ifndef _WIN32
/* Whether its batches have a ring each. */
static int on_ring(const io_t *io) {
#ifdef __linux__
  return io->mode == PION_AIO_URING || (io->mode == PION_AIO_FIBERS && io->no_ring != 1);
#else
  (void)io;
  return 0;
#endif
}
#endif

typedef struct worker {
  struct worker *next;
#ifdef _WIN32
  HANDLE thread;
#else
  pthread_t thread;
#endif
  int64_t task;
  void (*run)(void *);
  void *closure;
  _Atomic int32_t gone; /* it does nothing more but end */
} worker;
struct group {
  worker *workers;
  group *next, *prev, *below; /* the Io's list; the group opened before this one on the same thread */
  group *outer;               /* the one its owner had open already */
  io_t *io;
  task *owner, *tasks;
  int32_t live, canceled;
  int32_t waiting; /* a plain thread waits on `io->cond` for this group (`group_wait`) */
  _Atomic int32_t local; /* all the fibers of this group count as one in live and active while > 0 */
  int32_t shared; /* only the owner starts tasks here. The first on several cores puts Pion in multi-threaded mode */
  fiber *waiter; /* fibers: who waits for the group to end */
  seat *at, *root; /* and, with more than one core: whose tasks it starts, and the thread that waits for all of them in the end */
  int32_t entered; /* the thread has tasks for it (`sched_enter`) */
  int32_t apart;   /* it has no part in them (`group_home`): `at` is a hired thread's, and gone once the Io is over, which this group may outlive */
  tray *tray;      /* that of its thread while that has no tasks */
};
typedef struct waiting { /* on the stack of the one that waits, under the Io's lock */
  struct waiting *next;
  cv cond;
  fiber *f; /* NULL: a thread, which waits on `cond` */
  int32_t over;
} waiting;
#define LOOKS_WITH 3 /* the first `look` of a task: many make one call or two, and no more */
struct task {
  task *next, *prev;
  io_t *io;
  group *in, *open; /* `open`: the innermost of its own */
  int64_t self;
  waiting *waits;          /* for its end */
  struct future *is;       /* what Pion holds of it, or NULL */
  void **made;             /* where its closure leaves what it returned */
  int32_t over;
  _Atomic int32_t cancel;  /* 0 no, 1 asked for, 2 reported */
  int32_t straight; /* `io.take` and `io.put` since this task waited for a channel, gave up its turn or read the clock as one began */
  int32_t look;     /* with so many of these it reads the clock, see `soft_turn` */
  int32_t sure;     /* or not even with `STRAIGHT` of them, in so many turns more */
  uint32_t turn;    /* it read it as a turn began: that one, by the `switches` of its thread, */
  int64_t since;    /* at that time */
  _Atomic int32_t wake_fd; /* made when it first has to wait */
#ifdef _WIN32
  batch *waits_in; /* under the Io's lock */
#endif
  fiber *fib; /* fibers: what runs it */
  sched *inner; /* its thread's, while it has a group open in which it is no task itself: it waits as the `first` of that. Under the Io's lock */
};
/* `t_sched`: of a thread that is in a group of `PION_AIO_FIBERS`. `t_aside`: of one that does something for such a task. */
#if defined(_WIN32) && defined(FIBERS)
typedef struct asked asked;
#define t_task (*(task **)my_word(MY_TASK))
#define t_group (*(group **)my_word(MY_GROUP))
#define t_sched (*(sched **)my_word(MY_SCHED))
#define t_aside (*(aside **)my_word(MY_ASIDE))
#else
static _Thread_local task *t_task;
static _Thread_local group *t_group;
#ifdef FIBERS
#ifndef __APPLE__ /* on macOS `t_aside` is in `t_helm` too, so one TLS call finds both `t_sched` and `t_aside` */
static _Thread_local struct aside *t_aside;
#endif
#endif
#endif
#ifdef __linux__
typedef struct {
  int fd;
  unsigned *sq_head, *sq_tail, *cq_head, *cq_tail, sq_mask, sq_size, cq_mask, tail, sent;
  unsigned *shown; /* where the kernel shows that it has something to tell to one who asks; NULL: it does not */
  unsigned *lost, lost_told; /* so many answers it lost, by its own count, and of so many a batch was told, see `answers_lost` */
  int32_t tells; /* whether something lies behind what was received */
  int32_t few;   /* that it moves only some 20 operations when asked, see `uring_step` */
  int32_t lends; /* that a standing receive gains by buffers it was lent, see `lent_open` */
  int32_t defer; /* that the kernel accepted DEFER_TASKRUN (Linux 6.1+), so `OF_TASKS` can hand its ring over */
  int32_t reg_slot; /* 1-based slot from IORING_REGISTER_RING_FDS (Linux 5.18+), 0: unregistered */
  int32_t broken; /* why it takes no more operations; for good, only the close of its batch asks it again (`uring_again`) */
  int32_t use;    /* as `ring_open` was asked, whatever the kernel knew of that */
  uint32_t named; /* so many requests of batches it was given, see `name_of` */
  struct io_uring_sqe *sqes;
  struct io_uring_cqe *cqes;
  void *map;
  size_t map_len, sqes_len;
  struct open_ring *own; /* where it stands in `g_open_rings`; NULL: nothing of it is open */
#ifdef PION_AIO_TESTING
  uint64_t worked; /* the name of the last one of a batch that a thread of the kernel does */
#endif
} ring;
#endif
#include "pion_aio_gate.h"
static _Thread_local group *t_holds; /* of a task's thread: the group that waits until its closure is gone too */
#ifdef PION_AIO_TESTING
/* 0: a task is about to go on the list of a wait, 1: about to stop; 2: somebody is about to cancel one; 12: the system has
 * been asked, and the task is about to stop; 13: it answered, and the task has not gone on yet; 14: whoever looks for one to
 * wake at a `Channel` knows who is on its way; 15: a thread was just told of one that others woke; 19: a thread is about to be called for the tasks of another one, 17: it came
 * and is about to look for them, 18: the system had none; 20: a thread has seen the next one in its ring and not taken it yet,
 * 21: or another one that takes half of them; 22: somebody is about to wait at what a parent has, too, and may lack its bell
 * yet, 23: or to ask for an address; 24: a thread has just looked whom others woke; 25: on Windows a task is about to wait for a
 * socket, and nobody has heard of it yet; 26: one for which nobody waits any more is about to be closed there, 27: or just was;
 * 44: one of the threads for files has taken something, and is about to do it; 45: another one of these begins, 46: or the one that looks who is held up;
 * 28: a task is in the middle of asking what the system knows of a name; 29: a thread that was hired begins, 30: and is there, but has
 * not looked for anything yet; 31: the system is about to stop all other threads for a moment; 32: one saw that a channel takes its lock, and does not have that yet;
 * 43: with `Threads` a batch has heard for the last time before it waits that something is over, and has not looked yet what that is; 48: it has not heard yet;
 * 33: a thread has waited in the middle of a release, and is inside again; 34: a call of one that is bound has looked at the clock as it came in, and now asks
 * whether the others are to go; 35: one that goes on has just given the others away; 36: a file is about to be opened, by whoever does it for a task if that is
 * not done at once; 37: a task has let go of its closure, and nobody has heard of it yet; 38: a file is about to be closed, 39: and before that, once it is
 * settled that another thread does it for a task; 40: a thread is about to open a group of an `Io` that may be over by now; 41: there is room for new
 * stacks, without their guards yet; 42: in the child of a `fork` a call has come to a channel from before, and is about to put it right, 55: or in the middle of that; 47: a value was taken out of a channel, and is not
 * taken off its count yet; 49: on macOS one that is at a channel is about to wait, since another thread forks; 50: a call has looked whether somebody canceled it, and
 * is about to have what a cancel rings; 51: a thread without tasks was called for a `Mutex`, and is not there yet; 52: on Windows
 * the system does not take a socket, and whoever waits there has not heard of it yet; 53: a file is about to be asked how it is closed;
 * 54: on Windows something is about to be handed to the system to send; 56: the kernel has made a ring, which does not stand among those that are open yet;
 * 57: on Windows somebody is about to receive at a connection.
 * What others do right then is what the tests are after. */
static void (*_Atomic g_gap)(int32_t);
void pion_aio_test_gap(void (*f)(int32_t));
void pion_aio_test_gap(void (*f)(int32_t)) { atomic_store(&g_gap, f); }
static void gap(int32_t at) {
  void (*f)(int32_t) = atomic_load(&g_gap);
  if (!f) return;
  hooked(1);
  f(at);
  hooked(-1);
}
#else
#define gap(at) ((void)0)
#endif
#if defined(FIBERS) || defined(__linux__)
static pthread_mutex_t g_watch_lock = PTHREAD_MUTEX_INITIALIZER; /* of `stall_watch` and all that it looks at (`pion_aio_fiber.h`), and of the rings that are open */
#endif
#ifdef FIBERS
static void fiber_tell(task *t);
static int32_t fiber_wait_fd(int fd, short events, slot *s, io_t *io, task *t, int64_t deadline);
static int32_t fiber_recv(slot *s, task *t, uint8_t *p, int32_t len, int64_t deadline);
#ifdef __linux__
static int32_t fiber_send(slot *s, task *t, const uint8_t *p, int32_t len, int64_t deadline, int32_t *done);
#endif
static int32_t fiber_file(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at);
static void fiber_turn(void);
static fiber *door_open(void);
static void door_shut(fiber *me);
static void fiber_turn_amid(void), fiber_turn_send(slot *s);
static const char *waits_lack(void);
static int32_t turn_wait(slot *s, task *t, int64_t deadline);
static void turn_over(slot *s);
#ifdef __linux__
static _Atomic int32_t g_ring_ios; /* so many use io_uring */
static void rings_back(int room);
/* A call got no descriptor or no memory: the rings that are kept for later go, and it is made once more. */
static int rings_give_way(int err);
#endif
static void fiber_rest(void);
#ifdef _WIN32
static int32_t fiber_aside(int32_t (*f)(void *), void *with), fiber_aside_or(int32_t (*f)(void *), void *with, int32_t or_else);
static void asks_end(slot *s, int mute), socket_end(slot *s);
#else
static int32_t fiber_until(batch *b, int64_t deadline);
#endif
struct addrinfo;
static int fiber_lookup(const char *name, const char *service, const struct addrinfo *hints, struct addrinfo **out);
#endif
#if !defined(__linux__) || !defined(FIBERS)
#define rings_give_way(err) 0 /* nobody keeps one */
#endif
/* The current task when it belongs to this Io; a cancel ends no call on another one. */
static task *task_in(int64_t io);
static int32_t checks(int64_t io); /* `pion_aio_check` for one that came in already */

static void io_ref(io_t *io) { atomic_fetch_add(&io->refs, 1); }
static void fakes_free(io_t *io);
static void io_unref(io_t *io) {
  if (atomic_fetch_sub(&io->refs, 1) != 1) return;
  fakes_free(io);
  free(io->order);
  free(io->hired);
  mu_destroy(&io->lock);
  cv_destroy(&io->cond);
  cv_destroy(&io->work);
  cv_destroy(&io->minder);
#ifdef _WIN32
  if (io->port) CloseHandle(io->port);
#endif
#if defined(FIBERS) && defined(__linux__)
  if (on_ring(io) && atomic_fetch_sub(&g_ring_ios, 1) == 1) rings_back(0);
#endif
  free(io);
}

/* What ends the wait of one task: an eventfd, a kqueue with one user event (both can be polled), an event of Windows. */
#ifdef _WIN32
static void poke(int fd) { if (fd >= 0) SetEvent((HANDLE)(intptr_t)fd); }
static void drain(int fd) { ResetEvent((HANDLE)(intptr_t)fd); }
static void wake_free(int fd) { if (fd >= 0) CloseHandle((HANDLE)(intptr_t)fd); }
#else
static void wake_free(int fd) { if (fd >= 0) close(fd); }
#ifdef __APPLE__
/* With a time of 0 `kevent` does not come back at once when nothing is there: the thread goes to sleep, and is woken some 14 us
 * later because its time is over. So it is with `poll`. Only `kevent64` can be told not to wait, which takes 0.2 us. A kqueue that
 * has been asked by one of the two calls refuses the other, so all goes through here. `wait`: in ns, or FOREVER. */
typedef struct kevent64_s event;
static int kq_ask(int kq, const event *change, int changes, event *got, int most, int64_t wait) {
  struct timespec ts = {.tv_sec = wait / 1000000000, .tv_nsec = wait % 1000000000};
  return kevent64(kq, change, changes, got, most, wait ? 0 : KEVENT_FLAG_IMMEDIATE, wait == FOREVER ? NULL : &ts);
}
static int kq_change(int kq, uint64_t id, int16_t filter, uint16_t flags, uint32_t more, uint64_t says) { /* or an error */
  event e;
  int r;
  EV_SET64(&e, id, filter, flags, more, 0, says, 0, 0);
  while ((r = kq_ask(kq, &e, 1, NULL, 0, 0)) < 0 && errno == EINTR) {}
  return r < 0 ? -errno : 0;
}
static int wake_new(void) {
  int fd = kqueue(); /* no child process gets it */
  if (fd < 0) return -errno;
  int err = kq_change(fd, 0, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0);
  if (!err) return fd;
  close(fd);
  return err;
}
static void poke(int fd) { if (fd >= 0) kq_change(fd, 0, EVFILT_USER, 0, NOTE_TRIGGER, 0); }
static int drain(int fd) { /* 1: somebody had rung */
  event e;
  int n;
  while ((n = kq_ask(fd, NULL, 0, &e, 1, 0)) < 0 && errno == EINTR) {}
  return n > 0;
}
#else
static int wake_new(void) {
  int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (fd < 0 && rings_give_way(errno)) fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  return fd < 0 ? -errno : fd;
}
static void poke(int fd) {
  uint64_t one = 1;
  if (fd >= 0) while (write(fd, &one, 8) < 0 && errno == EINTR) {}
}
static int drain(int fd) { /* 1: somebody had rung */
  uint64_t x;
  ssize_t n;
  while ((n = read(fd, &x, 8)) < 0 && errno == EINTR) {}
  return n > 0;
}
#endif
#endif
/* The child of a `fork` has none of its parent's: on Linux it would take from there what the parent is told of. */
static void wake_left(int fd) {
#ifdef __APPLE__
  (void)fd; /* it did not come along, see `things_forked` */
#else
  wake_free(fd);
#endif
}

#ifndef _WIN32
/* ---- What a child has from its parent ----
 * A socket that was open at a `fork` is one and the same for both. So the child must not `shutdown` what it closes: that would end
 * it for the parent, too, for whoever waits there and for the peer. Nor can it wait until nobody uses it: `state` counts what the
 * parent's other threads were doing there, and these are not in the child to let go of it.
 *
 * So there a `close` gives back the child's own descriptor and nothing else, as soon as nobody of the child waits at it. Those are
 * counted from the `fork` on (`mine`: they, and one until it is closed), and each of them waits for the `bell` as well, which the
 * first one makes. The number stays taken, by something that is no socket: another thread of the child may be about to use it.
 *
 * That they are counted is for macOS: what a kqueue is given while it is being closed keeps that `close` from ever coming back.
 *
 * Whoever waits has to be woken by the bell, so nothing of the child may stay with the kernel at such a socket: what a ring does
 * there answers at once (`shared`), and what waits for it is a poll of both (`with_bell`). */
static int32_t g_child; /* so many times this process, and those that it comes from, were the child of a `fork` */
#ifdef PION_AIO_TESTING
/* As if every socket from here on came from a parent. */
void pion_aio_test_as_child(int32_t yes);
void pion_aio_test_as_child(int32_t yes) {
  g_child++;
  atomic_store(&g_as_child, yes);
}
#endif
/* Behind a wait that `roams` too, where the compiler may still have the `errno` of the thread before it: so it is a call. */
static __attribute__((noinline)) void give_back(slot *s) {
  int none = wake_new();
  if (none < 0) return; /* there is no other descriptor to be had: this one stays open */
#ifdef __APPLE__
  while (dup2(none, s->fd) < 0 && errno == EINTR) {}
  fcntl(s->fd, F_SETFD, FD_CLOEXEC);
#else
  while (dup3(none, s->fd, O_CLOEXEC) < 0 && errno == EINTR) {}
#endif
  close(none);
}
/* `held`: as `bell_in` gave it. What was taken in front of another `fork` counts no longer. */
static void bell_out(slot *s, int32_t held) {
  if (held && held == g_child && atomic_fetch_sub(&s->mine, 1) == 1) give_back(s);
}
/* Before the system is asked to wait for `s`, or is given it. `bell` can be read once `s` is closed; -1: whoever waits there hears
 * of that without. 0, or why nobody can wait there; behind a 0 comes a `bell_out`, once the system has nothing more of this. */
static int32_t bell_in(slot *s, int *bell, int32_t *held) {
  *bell = atomic_load(&s->bell);
  *held = 0;
  if (!s->shared) return 0;
  int32_t n = atomic_load(&s->mine), none = -1;
  do
    if (!n) return CLOSED;
  while (!atomic_compare_exchange_weak(&s->mine, &n, n + 1));
  *held = g_child;
  gap(22);
  if (*bell < 0 && (*bell = wake_new()) >= 0 && !atomic_compare_exchange_strong(&s->bell, &none, *bell)) {
    wake_free(*bell);
    *bell = none;
  }
  n = is_closing(s) ? CLOSED : *bell < 0 ? *bell : 0; /* asked behind the bell: a `close` before this may not have seen it */
  if (n) bell_out(s, *held);
  return n;
}
#endif
static void wake_batch(batch *b);

/* With the Io's lock held. Also ends what the task itself is waiting for in its own groups. */
static void cancel_group_tasks(group *g);
static void cancel_task(task *t) {
  int32_t none = 0;
  /* One that was told before is not told again, but an Io that closes ends its wait all the same. */
  if (atomic_compare_exchange_strong(&t->cancel, &none, 1) || atomic_load(&t->io->closing)) {
    poke(atomic_load(&t->wake_fd));
#ifdef FIBERS
    fiber_tell(t);
#endif
#ifdef _WIN32
    if (t->waits_in) wake_batch(t->waits_in);
#endif
  }
  for (group *g = t->open; g; g = g->outer) {
    PASSED();
    cancel_group_tasks(g);
  }
}
static void cancel_group_tasks(group *g) {
  g->canceled = 1;
  for (task *t = g->tasks; t; t = t->next) cancel_task(t);
}

/* Whether the current call has to end with `Canceled`: once for each request. */
static int take_cancel(task *t) {
  int32_t asked = 1;
  if (!t || !atomic_compare_exchange_strong(&t->cancel, &asked, 2)) return 0;
  int fd = atomic_load(&t->wake_fd);
  if (fd >= 0) drain(fd);
  return 1;
}

#ifndef _WIN32
/* A cancel sets the flag, then signals; whoever sees the signal drains it and looks at the flag again. */
static void drain_task(void) {
  if (t_task && atomic_load(&t_task->wake_fd) >= 0) drain(atomic_load(&t_task->wake_fd));
}
#endif

/* ---- Fake ---- */
typedef struct feed {
  struct feed *next;
  int64_t conn;
  int32_t kind, len, used, err;
  uint8_t data[];
} feed;
struct fobj {
  fobj *next;
  int64_t self, bad_at;
  int32_t kind, send_limit, send_step, len, cap;
  feed *feeds, **end;
  uint8_t *data; /* sent bytes, or the file */
};

static void fakes_free(io_t *io) {
  for (fobj *o = io->fakes, *n; o; o = n) {
    n = o->next;
    for (feed *f = o->feeds, *m; f; f = m) { m = f->next; free(f); }
    free(o->data);
    free(o);
  }
}
static fobj *fake_of(io_t *io, int64_t h) {
  fobj *o = io->fakes;
  while (o && o->self != h) o = o->next;
  return o;
}
static int fake_grow(fobj *o, int64_t len) {
  if (len > INT32_MAX) return -EFBIG;
  if (len > o->cap) {
    int64_t cap = len * 2 > INT32_MAX ? INT32_MAX : len * 2;
    uint8_t *p = realloc(o->data, (size_t)cap);
    if (!p) return -ENOMEM;
    memset(p + o->cap, 0, (size_t)(cap - o->cap));
    o->data = p;
    o->cap = (int32_t)cap;
  }
  if (len > o->len) o->len = (int32_t)len;
  return 0;
}
static void feed_drop(fobj *o) {
  feed *f = o->feeds;
  o->feeds = f->next;
  if (!o->feeds) o->end = &o->feeds;
  free(f);
}
/* One operation, with the Io's lock held. Accept gives the handle, everything else a count or an error. */
static int64_t fake_do(fobj *o, int32_t kind, uint8_t *p, int32_t len, int64_t at) {
  feed *f = o->feeds;
  switch (kind) {
    case PION_AIO_ACCEPT: {
      if (!f) return CLOSED;
      if (f->kind == 2) return HANGS;
      int64_t r = f->conn ? f->conn : f->err;
      feed_drop(o);
      return r;
    }
    case PION_AIO_RECV: {
      if (!f) return 0;
      if (f->kind == 2) return HANGS;
      if (f->kind == 1) {
        int32_t err = f->err;
        feed_drop(o);
        return err;
      }
      int32_t n = f->len - f->used < len ? f->len - f->used : len;
      memcpy(p, f->data + f->used, (size_t)n);
      f->used += n;
      if (f->used == f->len) feed_drop(o);
      return n;
    }
    case PION_AIO_SEND: {
      int32_t n = o->send_limit >= 0 && o->len + (int64_t)len > o->send_limit ? o->send_limit - o->len : len, old = o->len;
      int e = n > 0 ? fake_grow(o, (int64_t)old + n) : 0;
      if (e) return e;
      if (n > 0) memcpy(o->data + old, p, (size_t)n);
      return n < len ? -ECONNRESET : 0;
    }
    case PION_AIO_READ: {
      int64_t n = at >= o->len ? 0 : o->len - at < len ? o->len - at : len;
      if (o->bad_at >= at && o->bad_at < at + n) return -EIO;
      if (n > 0) memcpy(p, o->data + at, (size_t)n);
      return n;
    }
    case PION_AIO_WRITE: {
      if (o->bad_at >= at && o->bad_at - at < len) return -EIO;
      int e = at > INT32_MAX ? -EFBIG : fake_grow(o, at + len);
      if (e) return e;
      memcpy(o->data + at, p, (size_t)len);
      return 0;
    }
    default: return 0;
  }
}
/* A direct call on a fake object. */
static int64_t fake_call(io_t *io, slot *s, task *t, int32_t kind, uint8_t *p, int32_t len, int64_t at, int64_t deadline) {
  int64_t r;
  mu_lock(&io->lock);
  for (;;) {
    if (take_cancel(t)) { r = CANCELED; break; }
    if (is_closing(s)) { r = CLOSED; break; }
    r = fake_do(s->p, kind, p, len, at);
    if (r != HANGS) break;
    if (deadline != FOREVER) { r = TIMED_OUT; break; } /* no real time passes in a fake */
    cv_wait(&io->cond, &io->lock);
  }
  mu_unlock(&io->lock);
  return r;
}
/* Non-blocking send on a fake connection: never waits and never takes a cancel. */
static int32_t fake_try_send(io_t *io, slot *s, const uint8_t *p, int32_t len) {
  int32_t r;
  mu_lock(&io->lock);
  if (is_closing(s)) r = CLOSED;
  else {
    fobj *o = s->p;
    if (o->send_limit >= 0 && o->len >= o->send_limit) r = -ECONNRESET;
    else {
      int32_t want = o->send_step >= 0 && len > o->send_step ? o->send_step : len;
      if (want == 0) r = 0;
      else {
        int32_t n = o->send_limit >= 0 && o->len + (int64_t)want > o->send_limit ? o->send_limit - o->len : want;
        int32_t old = o->len;
        int e = fake_grow(o, (int64_t)old + n);
        if (e) r = e;
        else {
          memcpy(o->data + old, p, (size_t)n);
          r = n;
        }
      }
    }
  }
  mu_unlock(&io->lock);
  return r;
}

#ifdef PION_AIO_TESTING
static int32_t (*_Atomic g_on_client)(void);
static int32_t client_came(void) {
  int32_t (*f)(void) = atomic_exchange(&g_on_client, NULL);
  if (!f) return 0;
  hooked(1);
  int32_t r = f();
  hooked(-1);
  return r;
}
static void (*_Atomic g_on_ready)(void);
#else
static int32_t client_came(void) { return 0; }
#endif

/* ---- Direct calls ----
 * Try first, wait only when the kernel has nothing: with one operation under way there is nothing to gain from
 * io_uring. The task is given, since a pool thread works for an operation of a batch, not for a task. */
static int is_backend(int32_t mode) { return mode >= PION_AIO_AUTO && mode <= PION_AIO_FIBERS && mode != PION_AIO_FAKE; }
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_no_fibers;
void pion_aio_test_no_fibers(int32_t yes) { atomic_store(&g_no_fibers, yes); }
#endif
/* Why this program cannot have it, whatever the system says when it is asked. "": nothing. */
static const char *backend_lacks(int32_t mode) {
#if defined(_WIN32)
  if (mode == PION_AIO_URING || mode == PION_AIO_EPOLL || mode == PION_AIO_KQUEUE) return "it belongs to another system";
#elif defined(__APPLE__)
  if (mode == PION_AIO_URING || mode == PION_AIO_EPOLL || mode == PION_AIO_IOCP) return "it belongs to another system";
#else
  if (mode == PION_AIO_IOCP || mode == PION_AIO_KQUEUE) return "it belongs to another system";
#endif
  if (mode != PION_AIO_FIBERS) return "";
#ifdef PION_AIO_TESTING
  if (atomic_load(&g_no_fibers)) return "a test has it so";
#endif
#ifdef FIBERS
  return waits_lack();
#else
  return "there are none for this processor or system yet";
#endif
}

#ifndef _WIN32
/* ---- What Linux says in one call ----
 * A socket: TCP_NODELAY, not blocking, closed in child processes, and no signal when the peer is gone. Those of
 * macOS stay that way, since `send` does not heed MSG_DONTWAIT there; a client gets it from its listener.
 * And no call says that flag there. While another thread is inside of such a call at the same socket, macOS answers one that says it with
 * EAGAIN, whatever lies there or has room. A batch that believes this waits for good: of what it was told already nobody tells it again.
 * Without the flag a call waits until that other one is out, which waits for nothing. */
#ifdef __APPLE__
#define RECV_FLAGS 0
#define SEND_FLAGS 0
static int tcp_socket(int family) {
  int one = 1, fd = socket(family, SOCK_STREAM, 0);
  if (fd < 0) return -errno;
  if (!fcntl(fd, F_SETFD, FD_CLOEXEC) && !fcntl(fd, F_SETFL, O_NONBLOCK) &&
      !setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one) && !setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one))
    return fd;
  int e = errno;
  close(fd);
  return -e;
}
static int take_client(int listener) {
  int fd = accept(listener, NULL, NULL);
  if (fd >= 0) fcntl(fd, F_SETFD, FD_CLOEXEC);
  return fd;
}
static int settle(int fd) { (void)fd; return 0; }
static int is_deaf(void) { return 1; }
#else
#define RECV_FLAGS MSG_DONTWAIT
#define SEND_FLAGS (MSG_DONTWAIT | MSG_NOSIGNAL)
static int tcp_socket(int family) {
  int one = 1, how = SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, fd = socket(family, how, 0);
  if (fd < 0 && rings_give_way(errno)) fd = socket(family, how, 0);
  if (fd < 0) return -errno;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  return fd;
}
static AWAY int take_client(int listener) { /* behind a wait it may be another thread, whose `errno` is elsewhere */
  int fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
  return fd < 0 && rings_give_way(errno) ? accept4(listener, NULL, NULL, SOCK_CLOEXEC) : fd;
}
/* Connected, or opened: from here on it blocks. io_uring would take the other as an answer EAGAIN. */
static AWAY int settle(int fd) { return fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK) ? -errno : 0; }
/* Whether `shutdown` wakes nobody who waits at a listener. Linux wakes them, but gVisor, where many containers run, does not: whoever
 * looks behind it finds nothing there either, so one thread can tell. Asked once, of a listener of its own. Without an answer a
 * bell does no harm. */
static _Atomic int32_t g_deaf; /* 1: it wakes them, 2: it does not, 0: nobody asked yet */
#ifdef PION_AIO_TESTING
int32_t pion_aio_test_deaf(int32_t yes) {
  atomic_store(&g_as_deaf, yes);
  atomic_store(&g_deaf, 0);
  return atomic_exchange(&g_deaf_asked, 0);
}
#define ASKED() atomic_fetch_add(&g_deaf_asked, 1)
#else
#define ASKED() ((void)0)
#endif
static int is_deaf(void) {
  int32_t k = atomic_load_explicit(&g_deaf, memory_order_relaxed), n = -1;
  if (k) return k == 2;
  ASKED();
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  struct pollfd p = {.fd = tcp_socket(AF_INET), .events = POLLIN};
  if (p.fd < 0) return 1;
  if (!bind(p.fd, (struct sockaddr *)&a, sizeof a) && !listen(p.fd, 1) && (AS_DEAF() || !shutdown(p.fd, SHUT_RDWR))) n = poll(&p, 1, 0);
  if (n >= 0) atomic_store_explicit(&g_deaf, k = n ? 1 : 2, memory_order_relaxed);
  close(p.fd);
  return k != 1;
}
#endif
/* `poll` with a deadline. In a program that `launchd` started, as a service is, macOS lets whoever sleeps go on late, to save
 * power: a sleep of 20 ms may end some 150 ms late, and it changes nothing when the thread says that it is urgent. It is so for
 * `nanosleep`, for a condition and for the timers of a kqueue, but not for the limits of `poll` and `kevent`, nor for whoever waits
 * for a word (`word_wait`): who has to go on in time there sleeps in one of these, even with nothing to look at. */
static int poll_until(struct pollfd *p, nfds_t n, int64_t deadline) {
  int64_t left = deadline == FOREVER ? -1 : deadline == 0 ? 0 : deadline - now_ns();
  if (deadline != FOREVER && left < 0) left = 0;
#ifdef __APPLE__
  int64_t ms = left < 0 ? -1 : left / 1000000 + (left % 1000000 != 0);
  int r = poll(p, n, ms > INT32_MAX ? INT32_MAX : (int)ms);
  return r == 0 && ms > INT32_MAX ? poll_until(p, n, deadline) : r;
#else
  struct timespec ts = {.tv_sec = (time_t)(left / 1000000000), .tv_nsec = (long)(left % 1000000000)};
  return ppoll(p, n, left < 0 ? NULL : &ts, NULL);
#endif
}

static int wake_fd_of(task *t) {
  int fd = atomic_load(&t->wake_fd);
  if (fd < 0) {
    fd = wake_new();
    if (fd < 0) return fd;
    gap(50);
    atomic_store(&t->wake_fd, fd); /* a cancel before this is seen by the check after it */
  }
  return fd;
}

/* `p`: what it waits for, what a cancel rings and what a `close` does. */
static int32_t wait_polls(struct pollfd p[3], slot *s, io_t *io, task *t, int64_t deadline) {
  for (;;) {
    if (take_cancel(t)) return CANCELED;
    if (s ? is_closing(s) : io && atomic_load(&io->closing)) return CLOSED;
    int n = poll_until(p, 3, deadline);
    if (n < 0 && errno != EINTR) return -errno;
    if (n == 0) return TIMED_OUT;
    if (n < 0) continue;
    if (p[1].revents) { drain(p[1].fd); continue; }
    if (p[0].revents) return is_closing(s) ? CLOSED : 0;
  }
}
/* Waits until `fd` (or nothing, -1) is ready: 0, or why the call has to end. A task may come back from there on another thread. */
static AWAY int32_t wait_fd(int fd, short events, slot *s, io_t *io, task *t, int64_t deadline) {
#ifdef FIBERS
  if (deadline && waits_among()) return fiber_wait_fd(fd, events, s, io, t, deadline);
#endif
  struct pollfd p[3] = {{.fd = fd, .events = events}, {.fd = -1, .events = POLLIN}, {.fd = -1, .events = POLLIN}};
  int32_t held = 0, e = 0;
  if (t && (p[1].fd = wake_fd_of(t)) < 0) return p[1].fd;
  if (s && (e = bell_in(s, &p[2].fd, &held))) return e;
  e = wait_polls(p, s, io, t, deadline);
  if (s) bell_out(s, held);
  return e;
}

static AWAY int this_errno(void) { return errno; }
/* Errors of `accept` that belong to one client, not to the listener (accept(2), "Error handling"). */
static int client_gone(int e) {
  return e == ECONNABORTED || e == EPROTO || e == EPERM || e == ENETDOWN || e == ENOPROTOOPT || e == EHOSTDOWN ||
#ifdef ENONET
         e == ENONET ||
#endif
         e == EHOSTUNREACH || e == EOPNOTSUPP || e == ENETUNREACH || e == EINTR;
}
/* Owns `fd`. On Linux the descriptor blocks; every call says MSG_DONTWAIT itself. TCP_NODELAY comes from the listener. */
static int64_t conn_new(int64_t io, int fd) {
  int64_t h = slot_new(K_CONN, io, fd, NULL, 0);
  if (h < 0) close(fd);
  return h;
}
static int64_t accept_next(slot *s, task *t, int64_t deadline, int *mine) {
  (void)mine;
  for (;;) {
    if (take_cancel(t)) return CANCELED;
    if (table_full()) return is_closing(s) ? CLOSED : -ENFILE;
    int fd = take_client(s->fd);
    if (fd >= 0) client_came();
    if (is_closing(s) && (fd < 0 || !s->shared)) { /* the parent goes on listening, so there no client is sent away for it */
      if (fd >= 0) close(fd);
      return CLOSED;
    }
    if (fd >= 0) return conn_new(atomic_load(&s->owner), fd);
    int no = this_errno(); /* it may be another thread than the last time */
    if (client_gone(no)) continue;
    if (no != EAGAIN) return -no;
#ifdef FIBERS
    if (deadline && !*mine && waits_among()) {
      int32_t r = turn_wait(s, t, deadline);
      if (r) return r;
      *mine = 1;
      continue; /* somebody may have come meanwhile */
    }
    PASSED();
#endif
    int32_t e = wait_fd(s->fd, POLLIN, s, NULL, t, deadline);
    if (e) return e;
  }
}
/* Of the tasks that wait for a client of this listener only one asks the system: it would wake all of them for each. */
static int64_t do_accept(slot *s, task *t, int64_t deadline) {
  int mine = 0;
#ifdef FIBERS
  fiber *me = AMONG() ? door_open() : NULL;
#endif
  int64_t r = accept_next(s, t, deadline, &mine);
#ifdef FIBERS
  if (mine) turn_over(s); /* whatever came of it: the next one looks for itself */
  if (me) door_shut(me);
#endif
  return r;
}
/* What is there; -EAGAIN: nothing. */
static int32_t recv_now(slot *s, uint8_t *p, int32_t len) {
  ssize_t n;
  do n = recv(s->fd, p, (size_t)len, RECV_FLAGS);
  while (n < 0 && errno == EINTR);
  return n < 0 ? -errno : (int32_t)n;
}
static int32_t until_readable(slot *s, task *t) { return wait_fd(s->fd, POLLIN, s, NULL, t, FOREVER); }
static int32_t do_recv(slot *s, task *t, uint8_t *p, int32_t len, int64_t deadline) {
#ifdef FIBERS
  if (AMONG()) {
    if (deadline) return fiber_recv(s, t, p, len, deadline);
    fiber_turn();
  }
#endif
  for (;;) {
    if (take_cancel(t)) return CANCELED;
    ssize_t n = recv(s->fd, p, (size_t)len, RECV_FLAGS);
    if (n > 0) return (int32_t)n;
    int e = errno;
    if (is_closing(s)) return CLOSED;
    if (n == 0) return 0;
    if (e == EINTR) continue;
    if (e != EAGAIN) return -e;
    int32_t w = wait_fd(s->fd, POLLIN, s, NULL, t, deadline);
    if (w) return w;
  }
}
/* ---- A Mac without memory ----
 * What was sent and not read yet is kept in memory that all connections of a Mac share. Where many peers do not read, `send` says
 * ENOBUFS, or ENOMEM on newer ones, for a connection that has room of its own too, and nothing tells when that is over. So it is
 * tried again, 1 ms later at first and each time twice as long after that, up to `PAUSE_MOST`. (One case is not told apart: where
 * a packet fails below TCP the data is in the connection's buffer already. TCP keeps ENOBUFS to itself then, but not ENOMEM, which
 * only the system's own IPsec says there.)
 *
 * But macOS takes what it is given in chains of `CHAIN` bytes. When it has no memory for the second or a later one it says that
 * alone, not that the first ones went, and to try again would send them twice. A connection takes all or nothing only of what is no
 * more than its SO_SNDLOWAT (`whole_of`). Of anything else nobody knows how much went, so nothing goes out there any more, and the
 * caller is told. From then on this process gives the system no more than what goes whole, on all connections, until `CALM` bytes
 * more went and it had memory for all of them. Always to do so would cost those who send 256 KB and more at once a quarter to two
 * fifths of what they get through. */
#define CHAIN 65536                /* `sosendmaxchain` in its kernel, which no sysctl tells */
#define LEAST 2048                 /* SO_SNDLOWAT of a connection for which nobody asked */
#define CALM (INT64_C(512) << 20)  /* a Mac has no more of that memory for all, unless it was started with another limit */
#define PAUSE_MOST 64              /* ms */
enum { NO_MEMORY = -6001 };        /* only between those that send: nothing went, and it may be tried again */
static _Atomic int64_t g_chains;   /* so many bytes more go in single chains */
static int in_chains(void) { return atomic_load_explicit(&g_chains, memory_order_relaxed) > 0; }
#ifdef __APPLE__
/* Of so many bytes this connection takes all or nothing. It is told so when that begins to matter: with less room than that its `send`
 * says EAGAIN. That is right as long as it always has the room. Once it had not, it is to take as much as there is again, and whoever waits
 * there goes on as soon as there is a little, as without this. So from then on it is `LEAST`. */
static int32_t whole_of(slot *s, int32_t len) {
  int32_t n = atomic_load_explicit(&s->whole, memory_order_relaxed);
  if (n || len <= LEAST || (len > CHAIN && !in_chains())) return n ? n : LEAST;
  socklen_t size = sizeof n;
  setsockopt(s->fd, SOL_SOCKET, SO_SNDLOWAT, &(int32_t){CHAIN}, size);
  if (getsockopt(s->fd, SOL_SOCKET, SO_SNDLOWAT, &n, &size)) n = LEAST; /* less than that with a smaller buffer */
  atomic_store_explicit(&s->whole, n, memory_order_relaxed);
  return n;
}
static int has_no_room(slot *s) {
  if (atomic_load_explicit(&s->whole, memory_order_relaxed) <= LEAST) return 0;
  setsockopt(s->fd, SOL_SOCKET, SO_SNDLOWAT, &(int32_t){LEAST}, sizeof(int32_t));
  atomic_store_explicit(&s->whole, LEAST, memory_order_relaxed);
  return 1;
}
#else /* no other system says that of a connection: this is for the tests */
static int32_t whole_of(slot *s, int32_t len) { (void)s; (void)len; return CHAIN; }
static int has_no_room(slot *s) { (void)s; return 0; }
#endif
static AWAY int32_t send_failed(void) {
#ifdef __APPLE__
  if (errno == ENOBUFS || errno == ENOMEM) return NO_MEMORY;
#endif
  return -errno;
}
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_no_memory, g_no_memory_behind;
static int no_memory(int fd, const struct iovec *v, int32_t len) {
  int32_t n = atomic_load(&g_no_memory_behind);
  if (n && len > n && atomic_compare_exchange_strong(&g_no_memory_behind, &n, 0)) {
    for (int32_t at = 0; n > 0;) {
      ssize_t went = send(fd, (const char *)v->iov_base + at, n < (int32_t)v->iov_len - at ? (size_t)n : v->iov_len - (size_t)at, SEND_FLAGS);
      if (went < 0 && errno != EAGAIN) abort();
      if (went < 0) { poll(&(struct pollfd){.fd = fd, .events = POLLOUT}, 1, 10); continue; }
      n -= (int32_t)went;
      if ((at += (int32_t)went) == (int32_t)v->iov_len) { v++; at = 0; }
    }
    return 1;
  }
  n = atomic_load(&g_no_memory);
  while (n > 0 && !atomic_compare_exchange_weak(&g_no_memory, &n, n - 1)) {}
  return n != 0;
}
#else
#define no_memory(fd, v, len) 0
#endif
/* What lies at these `n` places, `len` bytes together, as far as it goes in one call: how much that was, -EAGAIN when there is no
 * room, NO_MEMORY, or what the caller is told. */
static int32_t send_some(slot *s, struct iovec *v, int32_t n, int32_t len) {
  for (;;) {
    int32_t whole = whole_of(s, len);
    ssize_t r = NO_MEMORY;
    if (len > whole && in_chains()) {
      if (n > 1) return -EAGAIN; /* the first of them goes alone then */
      len = whole;
    }
#if defined(__APPLE__) && defined(PION_AIO_TESTING)
    int32_t least;
    socklen_t size = sizeof least;
    if (!getsockopt(s->fd, SOL_SOCKET, SO_SNDLOWAT, &least, &size) && least < (len < whole ? len : whole)) abort();
#endif
    if (!no_memory(s->fd, v, len)) {
      do r = n > 1 ? sendmsg(s->fd, &(struct msghdr){.msg_iov = v, .msg_iovlen = n}, SEND_FLAGS) : send(s->fd, v->iov_base, (size_t)len, SEND_FLAGS);
      while (r < 0 && errno == EINTR);
      if (r < 0) r = send_failed();
    }
    if (r == -EAGAIN && has_no_room(s)) continue;
    if (r > 0 && in_chains()) atomic_fetch_sub(&g_chains, r);
    if (r != NO_MEMORY) return (int32_t)r;
    atomic_store(&g_chains, CALM);
    if (len <= whole) return NO_MEMORY;
    shutdown(s->fd, SHUT_WR);
    return -ENOBUFS;
  }
}
static int64_t next_pause(int32_t *ms) {
  int64_t until = now_ns() + *ms * INT64_C(1000000);
  if (*ms < PAUSE_MOST) *ms *= 2;
  return until;
}
/* 0: it may be tried again now. Else why the call has to end; a `close` is seen between two of these. */
static int32_t until_memory(slot *s, task *t, int32_t *ms, int64_t deadline) {
  if (deadline == 0) return TIMED_OUT;
  int64_t until = next_pause(ms);
  int32_t e = wait_fd(-1, 0, s, NULL, t, until < deadline ? until : deadline);
  return e == TIMED_OUT && until < deadline ? 0 : e;
}
/* `done`: how much went, whatever became of the rest. */
static int32_t do_send(slot *s, task *t, const uint8_t *p, int32_t len, int64_t deadline, int32_t *done) {
#ifdef FIBERS
  if (AMONG()) {
#ifdef __linux__
    if (deadline) return fiber_send(s, t, p, len, deadline, done);
#endif
    fiber_turn_send(s);
  }
#endif
  int32_t pause = 1;
  for (*done = 0; *done < len;) {
    if (take_cancel(t)) return CANCELED;
    struct iovec v = {.iov_base = (void *)(uintptr_t)(p + *done), .iov_len = (size_t)(len - *done)};
    int32_t n = send_some(s, &v, 1, len - *done), w;
    if (n >= 0) { *done += n; pause = 1; continue; }
    if (is_closing(s)) return CLOSED;
    if (n == -EAGAIN) w = wait_fd(s->fd, POLLOUT, s, NULL, t, deadline);
    else if (n == NO_MEMORY) w = until_memory(s, t, &pause, deadline);
    else return n;
    if (w) return w;
  }
  return 0;
}
static AWAY int32_t connect_result(int fd) {
  int err = 0;
  socklen_t n = sizeof err;
  if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &n)) return -errno;
#ifdef __APPLE__
  err = linux_error(err);
#endif
  return -err;
}
static int64_t do_connect(int64_t io, task *t, const struct sockaddr_storage *a, socklen_t len, int64_t deadline) {
  if (take_cancel(t)) return CANCELED;
  int fd = tcp_socket(a->ss_family);
  if (fd < 0) return fd;
  slot *s = NULL;
  int32_t e = 0;
  /* As a handle from the start, so that `shutdown` of the Io ends the wait. */
  int64_t h = slot_new(K_CONN, io, fd, NULL, 1);
  if (h < 0) { close(fd); return h; }
  s = slot_at(h);
  s->ours = 1;
  if (connect(fd, (const struct sockaddr *)a, len)) {
    e = errno == EINPROGRESS || errno == EINTR ? wait_fd(fd, POLLOUT, s, NULL, t, deadline) : -errno;
    if (!e) e = connect_result(fd);
  }
  if (!e) e = settle(fd);
  if (!e && is_closing(s)) e = CLOSED;
  if (e) close_handle(h);
  unpin(s);
  return e ? e : h;
}

/* One call, or -errno. */
static int32_t file_now(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at) {
  ssize_t n;
#ifdef __APPLE__ /* `fsync` leaves it in the drive's own memory there; some file systems know no more than that */
  if (kind == PION_AIO_SYNC) {
    do n = fcntl(s->fd, F_FULLFSYNC); while (n < 0 && errno == EINTR);
    if (n >= 0) return 0;
  }
#endif
  n = kind == PION_AIO_READ ? pread(s->fd, p, (size_t)len, at) : kind == PION_AIO_WRITE ? pwrite(s->fd, p, (size_t)len, at) : fsync(s->fd);
  return n < 0 ? -errno : (int32_t)n;
}

/* ---- Listening, opening ---- */
#define SOCK(fd) (fd)
static void sock_close(int fd) { close(fd); }
static void file_close(int fd) { close(fd); }
#ifdef __APPLE__
/* A port for a socket at `::` that takes IPv4 as well. What the system gives such a one may be an IPv4 socket's already, and then all
 * that comes by IPv4 goes to that one. So an IPv4 socket asks for the port, and keeps it until this one has it too. */
static int32_t bind_both(int fd, struct sockaddr_in6 six) {
  int kind;
  socklen_t n = sizeof kind;
  if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &kind, &n)) return -errno;
  int32_t e = -EADDRINUSE;
  for (int i = 0; e == -EADDRINUSE && i < 16; i++) { /* it may be an IPv6 socket's */
    struct sockaddr_in four = {.sin_len = sizeof four, .sin_family = AF_INET};
    int first = socket(AF_INET, kind, 0);
    if (first < 0) return -errno;
    fcntl(first, F_SETFD, FD_CLOEXEC);
    n = sizeof four;
    e = bind(first, (struct sockaddr *)&four, n) || getsockname(first, (struct sockaddr *)&four, &n) ? -errno : 0;
    six.sin6_port = four.sin_port;
    if (!e && bind(fd, (struct sockaddr *)&six, sizeof six)) e = -errno;
    close(first);
  }
  return e;
}
#endif
static int32_t bind_to(int fd, const struct sockaddr *a, socklen_t len) {
#ifdef __APPLE__
  struct sockaddr_in6 six = {0};
  if (a->sa_family == AF_INET6 && len >= sizeof six) memcpy(&six, a, sizeof six);
  if (six.sin6_family && !six.sin6_port && IN6_IS_ADDR_UNSPECIFIED(&six.sin6_addr)) return bind_both(fd, six);
#endif
  return bind(fd, a, len) ? -errno : 0;
}
static int open_listener(io_t *io, const struct sockaddr *a, socklen_t len, int share) {
  (void)io;
  int one = 1, fd = tcp_socket(a->sa_family);
  if (fd < 0) return fd;
  int no = setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) || (share && setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one));
  int32_t e = no ? -errno : bind_to(fd, a, len);
  if (!e && listen(fd, 4096)) e = -errno;
  if (!e) return fd;
  close(fd);
  return e;
}
/* O_NONBLOCK: a pipe must not hold up `open`. O_TRUNC empties a file and nothing else, and not one that it has just made. Of one that was emptied ext4 and
 * btrfs think that it is being written anew, and begin to write it to the disk as it is closed: with `ftruncate` behind `open` they did that with each new file. */
static int opens_with(int write, int direct) {
  int how = O_CLOEXEC | O_NONBLOCK | (write ? O_RDWR | O_CREAT : O_RDONLY) | (write & 2 ? O_TRUNC : 0);
#ifdef __APPLE__
  (void)direct; /* see `opened` */
#else
  if (direct) how |= O_DIRECT;
#endif
  return how;
}
/* What was just opened, and is such a thing as `mode` says. Anything else than a file is closed again: -errno. */
static int opened(int fd, mode_t mode, int direct) {
  int32_t e = S_ISREG(mode) ? 0 : S_ISDIR(mode) ? -EISDIR : INVALID;
#ifdef __APPLE__ /* nothing here could tell how long a block device is */
  if (!e && direct && fcntl(fd, F_NOCACHE, 1) < 0) e = -errno;
#else
  (void)direct;
  if (S_ISBLK(mode)) e = 0;
#endif
  if (!e) e = settle(fd);
  if (!e) return fd;
  close(fd);
  return e;
}
#if defined(PION_AIO_TESTING) && (defined(__linux__) || defined(__APPLE__))
static _Atomic int32_t g_not_here;
void pion_aio_test_not_here(int32_t on) { atomic_store(&g_not_here, on); } /* no file system says that its files lie on this machine, as FAT on Linux does not */
#endif
#ifdef __APPLE__
static int lies_here(int fd) {
  struct statfs fs;
#ifdef PION_AIO_TESTING
  if (atomic_load(&g_not_here)) return 0;
#endif
  return !fstatfs(fd, &fs) && (fs.f_flags & MNT_LOCAL);
}
#endif
#ifdef __linux__
/* `statx`, by its number and with a type of our own for what it writes: glibc has had it since 2.28, and musl since 1.2.5, but without a name for NODUMP. */
typedef struct { int64_t tv_sec; uint32_t tv_nsec; int32_t none; } file_time;
typedef struct {
  uint32_t mask, block;
  uint64_t attributes;
  uint32_t nlink, uid, gid;
  uint16_t mode, none;
  uint64_t ino, size, blocks, attributes_mask;
  file_time atime, btime, ctime, mtime;
  uint32_t of_device[2], dev[2];
  uint64_t rest[14];
} file_says;
_Static_assert(sizeof(file_says) == 256, "as Linux writes it");
#define HERE 0x40 /* STATX_ATTR_NODUMP in `attributes_mask`: it lies on this machine, see `is_in_memory` */
static int ask_file(int fd, file_says *x) {
  int e = (int)syscall(__NR_statx, fd, "", 0x1000 | 0x4000 /* AT_EMPTY_PATH, AT_STATX_DONT_SYNC */, 0xfff /* STATX_BASIC_STATS, STATX_BTIME */, x);
#ifdef PION_AIO_TESTING
  if (!e && atomic_load(&g_not_here)) x->attributes_mask &= ~(uint64_t)HERE;
#endif
  return e;
}
/* What `close` has to do with a file of that system. `fstatfs` goes where the files are, too, and not only with those that are named here (CephFS asks its monitors each time):
 * so the answer is kept for each device. After an `umount` the next system may get its number: one that says that it lies on this machine never gets the
 * answer of one that does not say so, nor the other way round. But both kinds may come behind a `tmpfs`: before Linux 6.1 it does not say so, and Btrfs has
 * such a number, too. With its answer a task would wait for the server, or for the disk. So that one is not kept: to ask a `tmpfs` takes no time. */
enum { HAS_NO_DISK = 1, ASKS_THERE, HAS_ANY };
#ifdef PION_AIO_TESTING
enum { DEVICES = 1 }; /* so each takes the place of the one before */
#else
enum { DEVICES = 16 };
#endif
static int closes_how(int fd, const file_says *x) {
  static _Atomic uint64_t g_known[DEVICES];
  _Atomic uint64_t *at = &g_known[x->dev[1] % DEVICES];
  const uint64_t here = (x->attributes_mask & HERE) != 0, dev = (uint64_t)x->dev[0] << 21 | (uint64_t)x->dev[1] << 1 | here;
  const uint64_t known = atomic_load_explicit(at, memory_order_relaxed);
  if (known >> 2 == dev && (known & 3)) return (int)(known & 3);
  struct statfs fs;
  int how = HAS_ANY;
  gap(53);
  switch (fstatfs(fd, &fs) ? 0x65735546 : (uint32_t)fs.f_type) { /* that fails only where somebody else has to answer */
    case 0x01021994: how = HAS_NO_DISK; break; /* TMPFS_MAGIC */
    case 0x6969: case 0xff534d42: case 0xfe534d42: case 0x65735546: case 0x01021997: how = ASKS_THERE; /* NFS_SUPER_MAGIC, CIFS_SUPER_MAGIC, SMB2_SUPER_MAGIC, FUSE_SUPER_MAGIC, V9FS_MAGIC */
  }
  if (how != HAS_NO_DISK) atomic_store_explicit(at, dev << 2 | (uint64_t)how, memory_order_relaxed);
  return how;
}
/* Whether the system may take long to close this file, which was just opened. One on NFS, SMB, 9P or FUSE it asks the server for, and that has to have all that was written before. One that `O_TRUNC`
 * emptied ext4, XFS and Btrfs begin to write to the disk then, and `close` is back once the disk has taken all of it: half a second for 128 MiB, and up to 60 ms for 4 KiB. That there was
 * one is told by when it was made. Any other takes some µs (but see `may_drag`); one to write counts as slow where the system does not say that it lies on this machine, but for a `tmpfs`, which does so only since Linux 6.1. */
static int closes_slowly(int fd, int write, const file_says *x) {
  const int emptied = (write & 2) && (x->btime.tv_sec != x->ctime.tv_sec || x->btime.tv_nsec != x->ctime.tv_nsec);
  if ((x->attributes_mask & HERE) && !emptied) return 0;
  const int how = closes_how(fd, x);
  return how == ASKS_THERE || (write && how != HAS_NO_DISK);
}
static uint8_t drags_as(int fd, int write, const file_says *x) { return closes_slowly(fd, write, x) ? DRAGS : x->blocks < LARGE_FILE / 512 ? 0 : IF_DELETED; }
#endif
static int open_path(io_t *io, const char *name, int write, int *direct, uint8_t *drags) {
  (void)io;
  struct stat st;
  int fd, tries = 0;
  do fd = open(name, opens_with(write, *direct), 0666);
  while (fd < 0 && (errno == EINTR || (!tries++ && rings_give_way(errno))));
  if (fd < 0) return -errno;
#ifdef __linux__
  file_says x;
  *drags = IF_DELETED;
  if (!ask_file(fd, &x)) {
    *drags = drags_as(fd, write, &x);
    return opened(fd, x.mode, *direct);
  }
#endif
  if (!fstat(fd, &st)) {
#ifdef __APPLE__ /* any on another machine; of the others only one to write that is large, now or later (`fills`) */
    if ((write && st.st_blocks >= LARGE_FILE / 512) || !lies_here(fd)) *drags = DRAGS;
#endif
    return opened(fd, st.st_mode, *direct);
  }
  int32_t e = -errno;
  close(fd);
  return e;
}
static int64_t size_of(slot *s) {
  int64_t n = lseek(s->fd, 0, SEEK_END); /* also right for a block device; nothing here uses the position */
  return n < 0 ? -errno : n;
}
static int32_t rest(io_t *io, task *t, int64_t deadline) { return wait_fd(-1, 0, NULL, io, t, deadline); }
#endif

/* O_DIRECT wants everything on a sector; 512 is the smallest there is, the device may want more (EINVAL). */
static int misaligned(const slot *s, const uint8_t *p, int32_t len, int64_t at) {
  return s->direct && (((uintptr_t)p | (uint64_t)len | (uint64_t)at) & 511);
}
#ifdef PION_AIO_TESTING
static void (*_Atomic g_on_room)(void *, int64_t);
void pion_aio_test_on_room(void (*f)(void *, int64_t)) { atomic_store(&g_on_room, f); }
static void on_room(void *at, int64_t len) {
  void (*f)(void *, int64_t) = atomic_load(&g_on_room);
  if (f) f(at, len);
}
#define ON_ROOM(at, len) on_room(at, (int64_t)(len))
#else
#define ON_ROOM(at, len) ((void)0)
#endif
#ifdef __linux__
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_copies_large;
void pion_aio_test_copies_large(int32_t yes) { atomic_store(&g_copies_large, yes); }
#define COPIES_LARGE() atomic_load(&g_copies_large)
#else
#define COPIES_LARGE() 0
#endif
/* Whether the kernel splits a large page that the child of a `fork` has as well, once the program writes there: since Linux 5.8. Before that it copied
 * all 2 MiB of it. Nothing but the version tells. */
static int splits_large_pages(void) {
  static _Atomic int g_splits; /* 1: it does, -1: it does not, 0: nobody asked yet */
  int splits = atomic_load_explicit(&g_splits, memory_order_relaxed), major = 0, minor = 0;
  if (!splits) {
    struct utsname u;
    splits = !uname(&u) && sscanf(u.release, "%d.%d", &major, &minor) == 2 && (major > 5 || (major == 5 && minor >= 8)) ? 1 : -1;
    atomic_store_explicit(&g_splits, splits, memory_order_relaxed);
  }
  return splits > 0 && !COPIES_LARGE();
}
#endif
#ifndef _WIN32
#ifdef __linux__
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_apart_refuses, g_apart_times;
void pion_aio_test_refuse_apart(int32_t code, int32_t times) { atomic_store(&g_apart_refuses, code); atomic_store(&g_apart_times, times); }
#endif
static int not_for_forks(void *at, size_t len) {
#ifdef PION_AIO_TESTING
  if (atomic_load(&g_apart_times) > 0) { atomic_fetch_sub(&g_apart_times, 1); errno = atomic_load(&g_apart_refuses); return -1; }
#endif
  return madvise(at, len, MADV_DONTFORK);
}
#endif
/* Pages of its own for what the disk reads and writes; NULL: there is no memory for that, also not once the kept rings gave way. On Linux they are small, whatever
 * the system gives to everybody. `*apart` asks for such as the child of a `fork` does not get, and says then whether it is so: the rules of a container may
 * refuse that. For want of memory the kernel does, too: then there are none. */
static uint8_t *own_pages(size_t len, int32_t *apart) {
  uint8_t *at;
  int e, tries = 0;
  do {
    at = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    e = at == MAP_FAILED ? errno : 0;
#ifdef __linux__
    if (!e && madvise(at, len, MADV_NOHUGEPAGE) && errno == ENOMEM) e = ENOMEM;
    if (!e && *apart && not_for_forks(at, len)) {
      if (errno == ENOMEM) e = ENOMEM;
      else *apart = 0;
    }
    if (e && at != MAP_FAILED) munmap(at, len);
#else
    *apart = 0;
#endif
  } while (e && !tries++ && rings_give_way(e));
  return e ? NULL : at;
}
#endif
/* A direct call has a room of its own between the disk and the program's buffer, and copies. Where that buffer lies nobody chooses, while a disk wants
 * whole sectors (some have 4096 bytes). And what else lies on its pages the program writes to at any time, which behind a `fork` loses what is just being
 * read (`pion_aio_batch_open`). So nothing else lies on those of the room. */
#define PIECE (1 << 20)
static int32_t do_read(slot *s, uint8_t *p, int32_t len, int64_t at);
static int32_t do_write(slot *s, const uint8_t *p, int32_t len, int64_t at);
static int32_t by_pieces(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at) {
#ifdef _WIN32
  size_t page = 4096;
#else
  size_t page = (size_t)sysconf(_SC_PAGESIZE);
#endif
  size_t whole = ((size_t)(len < PIECE ? len : PIECE) + page - 1) & ~(page - 1);
  uint8_t *room = NULL, *a;
#ifdef __linux__
  int32_t own = !splits_large_pages(), apart = 1; /* the heap may lie on large pages, with all kinds of things */
  if (own) {
    if (!(a = own_pages(whole, &apart))) return -ENOMEM;
  } else
#endif
  {
    if (!(room = malloc(whole + page))) return -ENOMEM;
    a = room + (page - ((uintptr_t)room & (page - 1)));
  }
  ON_ROOM(a, whole);
  int32_t done = 0, r = 0;
  while (done < len) {
    int32_t n = len - done < PIECE ? len - done : PIECE;
    if (kind == PION_AIO_WRITE) {
      memcpy(a, p + done, (size_t)n);
      if ((r = do_write(s, a, n, at + done)) < 0) break;
      done += n;
      continue;
    }
    if ((r = do_read(s, a, n, at + done)) <= 0) break;
    memcpy(p + done, a, (size_t)r);
    done += r;
    if (r < n) break; /* the end of the file */
  }
  free(room);
#ifdef __linux__
  if (own) munmap(a, whole);
#endif
  return r < 0 ? r : kind == PION_AIO_WRITE ? 0 : done;
}
#ifdef _WIN32
static int32_t net_init(void);
#else
static int32_t net_init(void) { return 0; }
#endif
/* The system's resolver. With no descriptor for it glibc says at times that there is no such name. */
static int ask_names(const char *name, const char *service, const struct addrinfo *hints, struct addrinfo **out) {
#ifdef __linux__
  int e, tries = 0;
  do {
    errno = 0;
    e = getaddrinfo(name, service, hints, out);
  } while (e && !tries++ && rings_give_way(errno));
  return e == EAI_NONAME && (errno == EMFILE || errno == ENFILE) ? EAI_SYSTEM : e;
#else
  return getaddrinfo(name, service, hints, out);
#endif
}
/* `host` as an address, or through the system's resolver (which blocks, and cannot be canceled). */
static AWAY int32_t resolve(const void *host, int32_t len, int32_t port, int names, struct addrinfo **out) {
  char name[256], service[8];
  if (len <= 0 || len >= (int32_t)sizeof name || memchr(host, 0, (size_t)len) || port < 0 || port > 65535) return INVALID;
  memcpy(name, host, (size_t)len);
  name[len] = 0;
  snprintf(service, sizeof service, "%d", port);
  int32_t bad = net_init();
  if (bad) return bad;
  struct addrinfo hints = {.ai_socktype = SOCK_STREAM, .ai_flags = AI_NUMERICHOST | AI_NUMERICSERV};
  int e = getaddrinfo(name, service, &hints, out);
  if (e == EAI_NONAME && names) {
    hints.ai_flags = AI_NUMERICSERV;
#ifdef FIBERS
    if (t_sched) e = fiber_lookup(name, service, &hints, out);
    else
#endif
      e = ask_names(name, service, &hints, out);
    if (e == EAI_NONAME) return -EHOSTUNREACH;
  }
  if (e == 0) return 0;
#ifdef EAI_SYSTEM
  if (e == EAI_SYSTEM) return -this_errno();
#endif
  return e == EAI_MEMORY ? -ENOMEM : e == EAI_AGAIN ? -EAGAIN : names ? -EHOSTUNREACH : INVALID;
}
/* ---- Batches: what all implementations share ----
 * A batch belongs to the thread that opened it. Operations and buffers are arrays; an operation's slot is free
 * again only when its completion was handed out. In one batch, operations of one direction on one socket run in
 * the order they were submitted: only the first of the chain is started. Accepts have no order (`chain_of`). */
enum { FREE, QUEUED, RUN, POLLING, DONE };
struct op {
  int32_t kind, state, res, buf, from, len, done, fd;
  int32_t next;  /* chain, list of finished ones or list of free ones; -1 ends it */
  int32_t start; /* list of those to start */
  int32_t heap;  /* place among the timers, -1 for none */
  int32_t canceled, placed;
  int32_t all;     /* a standing receive: goes on after every piece of data, see `take` */
  int32_t resting; /* its last piece was not handed out yet */
  int32_t single; /* it met an empty pool: a piece at a time */
  int32_t pause;  /* a send: so many ms until it is tried again when the system has no memory for it, see `until_memory` */
  uint32_t named; /* io_uring: the upper half of what its last request is called, see `name_of` */
  int64_t gen, target, made, at, tag, order, ret; /* ret: what a pool thread got */
  slot *s;
  void *obj; /* what Pion has for `target`, counted, see `pion_aio_batch_keep` */
  op *job_next;
  batch *b;
#ifdef FIBERS
  struct aside *aside; /* no operation of a batch, but what a task waits for */
#endif
  task waiter; /* threads: what a cancel wakes */
  struct sockaddr_storage addr;
  socklen_t addr_len;
#ifdef _WIN32
  OVERLAPPED ov;
  int32_t flying; /* the kernel has it: only its packet ends it */
  int32_t again;  /* a connect: it has its second socket, see `is_port_refused` */
#endif
};
typedef struct {
  int64_t h;
  int32_t head[2], tail[2];
  uint8_t can[2], watched;
  uint8_t empty; /* io_uring: nothing lay behind what was received last */
} watch;
typedef struct { int32_t first, last; } list;
typedef struct { int32_t op, len, next; } piece;
#ifdef __linux__
/* `struct io_uring_buf`, which the headers of older systems lack; `resv` of the first one is the tail of the ring. */
typedef struct { uint64_t addr; uint32_t len; uint16_t bid, resv; } lent_buf;
#endif
struct batch {
  io_t *io;
  batch *next, *prev;
  int64_t self;
#ifdef _WIN32
  DWORD thread;
  cv cond; /* when another thread looks at the port */
  int32_t woken, sleeping;
#else
  pthread_t thread;
#endif
#ifdef FIBERS
  struct fiber *keeps; /* the task that made it stays at its thread while the batch is open */
#endif
  /* `nops` buffers, and `nops` operations without one: so whoever holds a buffer can always start something with it. */
  int32_t nops, nslots, nplain, buf_size, nfree_bufs, timers, pending;
  int32_t unasked; /* handed out since the system was asked last */
  int32_t left;    /* by the parent to the child of a `fork`, where nothing of it ends any more */
  int32_t apart;   /* the child has nothing of `mem` */
  _Atomic int32_t has_waker; /* a BatchWaker was handed out: `wait` sleeps even with nothing in flight */
  int32_t listed;    /* still in `io->batches` and not closed; guarded by `io->lock` */
  _Atomic int32_t wake_flag; /* set by `pion_aio_batch_wake` before signaling, cleared by `batch_run` */
  int64_t watched_task; /* whose wake descriptor is in the epoll set, the kqueue or the ring, 0 for nobody's */
  int32_t nwatched;     /* waits for one in the ring: those of tasks that used the batch before are there still */
  size_t stride;        /* from one buffer to the next */
  op *ops;
  int32_t free_op;
  list done, came, to_start; /* came: the finished accepts, see `hand_out` */
  int32_t came_last;         /* an accept was handed out last */
  piece *pieces;             /* by buffer: what a standing receive got; `nslots` + buffer in the list `done` */
  int32_t npieces;           /* of them wait to be handed out */
  int32_t ndone;             /* length of `done` */
  int32_t owed;              /* io_uring: so many are handed out before the kernel has to be asked again */
  list parked;               /* the standing receives that stopped for want of a buffer, see `park` */
  int32_t nparked, passed;   /* passed: handed out since `unpark` looked at each of them */
  int32_t nall;              /* standing receives that have not ended */
  uint8_t *mem, *in_use;
  size_t mem_len;
  int64_t *buf_gen;
  int32_t *free_bufs, *heap;
  watch *watches[CHUNKS]; /* by the slot of the connection or listener, see `watch_of` */
  /* what other threads finished, under the Io's lock */
  op *over;
  int wake_fd, ep; /* ep: the epoll set, or the kqueue, whose own user event is then what wakes the batch */
#ifdef __linux__
  ring r;
  lent_buf *lent; /* a ring of LENT: the buffers the kernel may fill for standing receives, `nlent` now */
  uint16_t lent_tail;
  int32_t nlent, lent_works, no_lent; /* works: the kernel used it; no: it cannot */
  int32_t nring;                      /* standing receives the kernel has, which may take a buffer of `lent` */
  int32_t far;                        /* the kernel reads far ahead: see `uring_step` */
  int32_t large;                      /* it was asked for pages of 2 MiB, see `large_pages` */
#endif
};
#define BUF_BITS 20
#define LENT 256   /* a power of two */
#define LENT_OUT 3 /* `in_use`: 1 the program has it, 2 an operation, 3 the kernel for standing receives */
#define TURN 32 /* so much is handed out before the system is asked again, or whoever answers fast is served over and
                * over while others wait for their first answer */
/* Room in io_uring's largest queue for a completion of each (`nslots`) and the pieces of standing receives. What cancels
 * answer on top of that the kernel keeps until there is room (`IORING_FEAT_NODROP`). */
#define MAX_OPS 32000

static int32_t *link_of(batch *b, int32_t i, int by_start) {
  return i >= b->nslots ? &b->pieces[i - b->nslots].next : by_start ? &b->ops[i].start : &b->ops[i].next;
}
static void append(batch *b, list *l, int32_t i, int by_start) {
  *link_of(b, i, by_start) = -1;
  if (l->first < 0) l->first = i;
  else *link_of(b, l->last, by_start) = i;
  l->last = i;
}
/* What a batch knows of a socket. There from the first operation of a chain on it (`watch_room`) to the batch's end. */
static watch *watch_of(const batch *b, int64_t target) {
  int32_t i = (int32_t)(target & (SLOTS - 1));
  return b->watches[i / CHUNK] ? &b->watches[i / CHUNK][i % CHUNK] : NULL;
}
static int watch_room(batch *b, int64_t target) {
  watch **c = &b->watches[(target & (SLOTS - 1)) / CHUNK];
  return *c || (*c = calloc(CHUNK, sizeof **c));
}
static uint8_t *buf_ptr(const batch *b, int32_t i) { return b->mem + (size_t)i * b->stride; }
static int side_of(int32_t kind) { return kind == PION_AIO_SEND ? 1 : kind == PION_AIO_RECV || kind == PION_AIO_ACCEPT ? 0 : -1; }
/* The chain an operation waits in, -1 for none. Where the kernel does the work it gets all accepts at once, or it
 * would take one client a turn. Epoll and kqueue go through the chain when one comes; a thread holds one accept. */
static int chain_of(const batch *b, int32_t kind) {
#ifdef _WIN32
  int all = b->io->port != NULL;
#else
  int all = on_ring(b->io);
#endif
  if (kind == PION_AIO_ACCEPT && all) return -1;
  return side_of(kind);
}
static int any_done(const batch *b) { return b->done.first >= 0 || b->came.first >= 0; }

static int sooner(batch *b, int32_t x, int32_t y) { return b->ops[x].at < b->ops[y].at; }
static void heap_put(batch *b, int32_t at, int32_t i) { b->heap[at] = i; b->ops[i].heap = at; }
static void heap_fix(batch *b, int32_t at) {
  int32_t i = b->heap[at];
  while (at > 0 && sooner(b, i, b->heap[(at - 1) / 2])) { heap_put(b, at, b->heap[(at - 1) / 2]); at = (at - 1) / 2; }
  for (;;) {
    int32_t c = at * 2 + 1;
    if (c >= b->timers) break;
    if (c + 1 < b->timers && sooner(b, b->heap[c + 1], b->heap[c])) c++;
    if (!sooner(b, b->heap[c], i)) break;
    heap_put(b, at, b->heap[c]);
    at = c;
  }
  heap_put(b, at, i);
}
static void heap_add(batch *b, int32_t i) {
  b->heap[b->timers] = i;
  heap_fix(b, b->timers++);
}
static void heap_remove(batch *b, int32_t i) {
  int32_t at = b->ops[i].heap, last = b->heap[--b->timers];
  b->ops[i].heap = -1;
  if (last == i) return;
  heap_put(b, at, last);
  heap_fix(b, at);
}

static void buf_free(batch *b, int32_t i) {
  b->in_use[i] = 0;
  b->buf_gen[i]++;
  b->free_bufs[b->nfree_bufs++] = i;
}

/* A standing receive got `len` bytes. It cannot be the list's own entry: it goes on, and may have several. */
static void add_piece(batch *b, int32_t i, int32_t buf, int32_t len) {
  b->pieces[buf] = (piece){.op = i, .len = len};
  b->in_use[buf] = 2;
  b->npieces++;
  b->ndone++;
  append(b, &b->done, b->nslots + buf, 0);
}
/* ---- Standing receives that stopped ----
 * One that finds no free buffer waits in the queue `parked`, and its data in the system: no event of the system would
 * start it again. Four things let it go on: a free buffer, its cancel, the end of its connection, the end of the batch
 * (which cancels everything). Nobody who does one of these says so. Instead `unpark`, the only way out of the queue, asks
 * each one that is in there, and `batch_run` neither sleeps nor gives up before that found no reason for any. A close
 * comes from another thread: `io->nparked` is counted up here, before `unpark` looks at the connection, and `close_handle`
 * marks the connection before it looks at the count. So either `unpark` sees the mark, or the batch is woken and looks
 * again. */
static void park(batch *b, int32_t i) {
  b->ops[i].state = QUEUED;
  append(b, &b->parked, i, 1);
  b->nparked++;
  atomic_fetch_add(&b->io->nparked, 1);
}
static int32_t free_bufs(const batch *b) {
#ifdef __linux__
  if (b->lent && !b->no_lent) return b->nfree_bufs + b->nlent;
#endif
  return b->nfree_bufs;
}
/* Lets go on whoever has a reason to; how many did. Not `each`: only the first ones, as many as there are buffers. Those
 * that are over but further back have to wait then, which is for whoever has something else to do. */
static int32_t unpark(batch *b, int each) {
  int32_t had = b->nparked, n = 0;
  if (!had) return 0;
  if (b->npieces < TURN) n = free_bufs(b); /* else they bring more at once, and the kernel is never asked (`uring_step`) */
#ifdef __linux__
  if (b->lent && !b->no_lent && n > LENT / 2) n = LENT / 2; /* more would find nothing lent; those come next time */
#endif
  if (n && b->io->mode == PION_AIO_FAKE) n = had; /* it takes its buffer later */
  if (!n && !each) return 0;
  list all = b->parked;
  b->parked.first = -1;
  for (int32_t i = all.first, next; i >= 0; i = next) {
    op *o = &b->ops[i];
    if (!n && !each) { /* the rest stays as it is */
      b->parked = (list){i, all.last};
      break;
    }
    next = o->start;
    int go = n > 0 || o->canceled || is_closing(o->s);
    if (n > 0) n--;
    if (go) b->nparked--;
    append(b, go ? &b->to_start : &b->parked, i, 1);
  }
  if (each) b->passed = 0;
  atomic_fetch_sub(&b->io->nparked, had - b->nparked);
  return had - b->nparked;
}

#ifdef __linux__
static void unlend(batch *b);
#endif
/* The one way an operation ends. Starting what waited behind it is left to `start_waiting`. */
static void finish(batch *b, int32_t i, int64_t res) {
  op *o = &b->ops[i];
  int side = side_of(o->kind);
  if (res == -ECANCELED) res = CANCELED;
  if ((o->kind == PION_AIO_ACCEPT || o->kind == PION_AIO_CONNECT) && res > 0) { o->made = res; res = 0; }
  if (o->made && o->kind == PION_AIO_ACCEPT) client_came();
  if (o->s) {
    int kept = o->made && o->s->shared; /* as in `accept_next` */
    if (side >= 0 && is_closing(o->s) && !kept && (res < 0 || o->kind != PION_AIO_SEND)) {
      if (o->made) { close_handle(o->made); o->made = 0; }
      if (res <= 0) res = CLOSED;
    }
    if (chain_of(b, o->kind) >= 0) {
      watch *w = watch_of(b, o->target);
      if (w->head[side] == i) { /* one canceled further back was taken out already */
        w->head[side] = o->next;
        if (o->next >= 0) append(b, &b->to_start, o->next, 1);
      }
    }
    unpin(o->s);
    o->s = NULL;
  }
  if (o->placed) {
    o->placed = 0;
    mu_lock(&b->io->lock);
    b->io->placed--;
    mu_unlock(&b->io->lock);
  }
  if (o->all) {
    b->nall--;
#ifdef __linux__
    unlend(b);
#endif
  }
  o->res = (int32_t)res;
  o->state = DONE;
  b->ndone += o->kind != PION_AIO_ACCEPT;
  append(b, o->kind == PION_AIO_ACCEPT ? &b->came : &b->done, i, 0);
}

static void start(batch *b, int32_t i);
static void start_waiting(batch *b) {
  while (b->to_start.first >= 0) {
    int32_t i = b->to_start.first;
    b->to_start.first = b->ops[i].start;
    if (b->ops[i].state == QUEUED) start(b, i);
  }
}

#ifndef _WIN32
static void wake_batch(batch *b) {
  if (b->io->mode == PION_AIO_FAKE) cv_all(&b->io->cond);
  else poke(b->wake_fd);
}
/* What only this operation has: the socket that it is connecting, or see `with_bell`. */
static void op_fd_close(op *o) {
  if (o->fd >= 0) close(o->fd);
  o->fd = -1;
}
#endif
static uint8_t *op_ptr(batch *b, const op *o) {
  return buf_ptr(b, o->buf) + o->from + o->done;
}
static int32_t recv_now(slot *s, uint8_t *p, int32_t len);
/* The step of a standing receive where the kernel does not do it all: takes what is there into a free buffer. 1: there
 * is nothing, wait until it can be read. So one that waits holds no buffer. The next piece is taken after this one was
 * handed out: whoever sends fast cannot fill the pool. */
static int take(batch *b, int32_t i) {
  op *o = &b->ops[i];
  if (!b->nfree_bufs) { park(b, i); return 0; }
  int32_t x = b->free_bufs[b->nfree_bufs - 1], n = recv_now(o->s, buf_ptr(b, x), b->buf_size);
  if (n == -EAGAIN) return 1;
  if (n <= 0) { finish(b, i, n); return 0; }
  b->nfree_bufs--;
  o->state = QUEUED;
  o->resting = 1;
  o->done = n;
  add_piece(b, i, x, n);
  return 0;
}

#ifndef __APPLE__ /* only where the kernel does the work and then tells */
/* The kernel moved `n` bytes for `i`: ends it, or goes on with the rest. */
static void moved(batch *b, int32_t i, int64_t n) {
  op *o = &b->ops[i];
  o->done += (int32_t)n;
  int whole = o->done >= o->len;
  switch (o->kind) {
    case PION_AIO_SEND: if (whole) { finish(b, i, 0); return; } break;
    case PION_AIO_WRITE:
      if (whole || n == 0) { finish(b, i, whole ? 0 : -EIO); return; }
      break;
    case PION_AIO_READ:
      if (whole || n == 0 || (o->s->direct && (n & 511))) { finish(b, i, o->done); return; }
      break;
    default:
      if (o->all) { o->state = QUEUED; append(b, &b->to_start, i, 1); return; } /* it can be read now */
      finish(b, i, n);
      return;
  }
  start(b, i);
}
#endif

#ifdef PION_AIO_TESTING
static _Atomic int64_t g_pool_ops;
static _Atomic int32_t g_no_thread;
static _Atomic int32_t g_threads_left = -1; /* for tasks; -1: no limit */
#ifdef __APPLE__
#define NO_THREAD 35 /* the system's own EAGAIN */
#else
#define NO_THREAD EAGAIN
#endif
#ifdef _WIN32
static _Atomic int32_t g_lost_port, g_abort_next, g_ports_refused;
#endif
#endif
#ifdef _WIN32
#include "pion_aio_iocp.h"
#endif

/* ---- Files ---- */
static AWAY int32_t file_step(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at) {
#ifdef FIBERS
  if (t_sched) return fiber_file(kind, s, p, len, at);
#endif
  return file_now(kind, s, p, len, at);
}
static int32_t do_read(slot *s, uint8_t *p, int32_t len, int64_t at) {
  int32_t done = 0;
  while (done < len) {
    int32_t n = file_step(PION_AIO_READ, s, p + done, len - done, at + done);
    if (n == -EINTR) continue;
    if (n < 0) return n;
    done += n;
    if (n == 0 || (s->direct && (n & 511))) break;
  }
  return done;
}
/* Whoever closes a file that was written so far asks whether it was deleted meanwhile (`may_drag`). */
static void fills(slot *s, int64_t at, int32_t len) {
#ifdef __linux__
  if (at >= LARGE_FILE - len && !DRAGS_OF(s)) __atomic_store_n(&s->drags, IF_DELETED, __ATOMIC_RELAXED);
#elif defined(__APPLE__)
  if (at >= LARGE_FILE - len && !DRAGS_OF(s)) __atomic_store_n(&s->drags, DRAGS, __ATOMIC_RELAXED);
#else
  (void)s, (void)at, (void)len; /* there any that was written may take long */
#endif
}
static int32_t do_write(slot *s, const uint8_t *p, int32_t len, int64_t at) {
  fills(s, at, len);
  for (int32_t done = 0; done < len;) {
    int32_t n = file_step(PION_AIO_WRITE, s, (uint8_t *)(uintptr_t)(p + done), len - done, at + done);
    if (n == -EINTR) continue;
    if (n <= 0) return n < 0 ? n : -EIO;
    done += n;
  }
  return 0;
}
static int32_t do_sync(slot *s) {
  int32_t n;
  do n = file_step(PION_AIO_SYNC, s, NULL, 0, 0); while (n == -EINTR);
  return n < 0 ? n : 0;
}

/* ---- The thread pool: files of an epoll or IOCP batch, everything of a threads batch ---- */
static int32_t send_part(slot *s, task *t, const uint8_t *p, int32_t len, int64_t deadline);
static int64_t run_op(op *o) {
  uint8_t *p = o->buf >= 0 ? op_ptr(o->b, o) : NULL;
  int32_t len = o->len - o->done;
  switch (o->kind) {
    case PION_AIO_ACCEPT: return do_accept(o->s, &o->waiter, FOREVER);
    case PION_AIO_CONNECT: return do_connect(o->b->io->self, &o->waiter, &o->addr, o->addr_len, FOREVER);
    case PION_AIO_RECV: return o->all ? until_readable(o->s, &o->waiter) : do_recv(o->s, &o->waiter, p, len, FOREVER);
    case PION_AIO_SEND: return send_part(o->s, &o->waiter, p, len, FOREVER);
    case PION_AIO_READ: return do_read(o->s, p, len, o->at + o->done);
    case PION_AIO_WRITE: return do_write(o->s, p, len, o->at + o->done);
    default: return do_sync(o->s);
  }
}
#ifdef FIBERS
static int aside_run(struct aside *a);
#endif
/* To put a thread of the pool to sleep and to call it again takes longer than most of what it does there. So one is called at a
 * time, for all that lies there. That one takes the first of it, and calls two more if that much is left: a few short ones are done by
 * the time that others would have come, and for many long ones all are there after a few steps.
 *
 * It is here after 5 to 12 us, as a rule. But where every processor has something to do, a task that computes or another program, it may
 * take a hundred times as long, and all that lies there would wait for it. So when nobody took anything for `POOL_LATE_US`, whoever brings
 * something calls one more, which another processor may have time for. With one core that is no use, since all wait for the same one.
 *
 * Two things have to hold. While something lies there and one sleeps, `pool_comes`: it was called, or it looks on. And whoever takes
 * something calls the others before it begins with that, since it may never end (a receive, with `Threads`).
 * `native/pion_aio_pool_model.py` goes through every order. */
#ifdef PION_AIO_TESTING
static _Atomic int64_t g_pool_called, g_pool_looked, g_pool_looking, g_pool_look, g_pool_clock; /* see `pion_aio_test_pool` */
static _Atomic int32_t g_pool_in_turn, g_pool_lost;
static int64_t pool_now(void) { int64_t now = atomic_load(&g_pool_clock); return now ? now : now_ns(); }
#else
#define pool_now() now_ns()
#endif
#ifndef POOL_LATE_US
#define POOL_LATE_US 20
#endif
#ifdef FIBERS
static int side_by_side(void), known_beside(void);
#else
#define known_beside() 1
#endif
/* No `||`: with that GCC reads all 8 bytes there on arm64, `nparked` too, and ThreadSanitizer calls it a race. */
static int pool_comes(const io_t *io) { return io->comes | io->looks; }
static int pool_late(io_t *io, uint32_t now) { /* with the lock: whether the one that comes is late. `now` is 0 where nothing lay there */
  if (!now || !known_beside()) return 0;
  if (!io->waits) io->waits = now;
  return (int32_t)(now - io->waits) >= POOL_LATE_US; /* less than 0 if somebody asked the clock later and had the lock first */
}
static int32_t pool_calls(io_t *io, int32_t most) { /* with the lock: so many are to be called, once it is let go of */
  int32_t n = io->queued < io->idle ? io->queued : io->idle;
  io->comes = n > 0;
  io->waits = 0;
  return n < most ? n : most;
}
static void pool_call(io_t *io, int32_t n) { /* without it, or the first thing they do is to wait for it */
#ifdef PION_AIO_TESTING
  has_none();
  atomic_fetch_add(&g_pool_called, n);
  if (n > 0) n -= atomic_exchange(&g_pool_lost, 0);
#endif
  while (n-- > 0) cv_one(&io->work);
}
/* What somebody asks for next often comes as soon as they have heard of the last. So one thread looks on for about as long as that
 * takes before it sleeps, and then nobody has to be called. After one that did so in vain twice as many sleep at once as the time
 * before: where something comes only now and then that costs next to nothing. 20 us bring no more than 10, and take more processor
 * time where something comes at a fixed rate.
 *
 * On a Mac two threads that wake each other in turn are quick, and slower if one of them stays awake: one task alone, which asks for one
 * thing after the other, got up to a fifth fewer answers that way, for half as much processor time again. So there nobody looks on
 * behind an answer that had to wake its thread, if nearly all of the last things came alone. With two at a time it is worth it. */
#ifdef FIBERS
#ifndef POOL_LOOK_NS
#define POOL_LOOK_NS INT64_C(10000)
#endif
#ifndef LOOKS_IN_TURN
#ifdef __APPLE__
#define LOOKS_IN_TURN 0
#else
#define LOOKS_IN_TURN 1
#endif
#endif
#ifdef PION_AIO_TESTING
AS_WIDE(POOL_LOOK_NS, g_pool_look);
AS_WIDE(LOOKS_IN_TURN, g_pool_in_turn);
#define POOL_LOOK() (atomic_load(&g_pool_look) ? atomic_load(&g_pool_look) : POOL_LOOK_NS)
#define IN_TURN() (atomic_load(&g_pool_look) ? atomic_load(&g_pool_in_turn) : LOOKS_IN_TURN)
#else
#define POOL_LOOK() POOL_LOOK_NS
#define IN_TURN() LOOKS_IN_TURN
#endif
/* With the lock, for each one that is taken. It came alone if whoever takes it had to wait for it and all other threads sleep. Of 100 that
 * is so for all while one task asks at a time, for some 90 if another one asks now and then, and for up to 86 if two ask all the time: so
 * each that did not counts for eight that did. */
static void pool_took(io_t *io, int waited) {
  if (IN_TURN()) return;
  int n = io->alone;
  if (waited && io->threads - io->idle == 1) n += n < 64;
  else n = n > 8 ? n - 8 : 0;
  if (n != io->alone) io->alone = n; /* the threads of its tasks read what lies beside it */
}
static int pool_looks(io_t *io, int slept) { /* with the lock, which it lets go of meanwhile. 0: it did not */
  if (pool_comes(io) || (slept && io->alone >= 32)) return 0;
  if (io->pass) { io->pass--; return 0; }
  int64_t now = now_ns(), end = now + POOL_LOOK();
  io->looks = 1;
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_pool_looking, 1);
#endif
  mu_unlock(&io->lock);
  if (!side_by_side()) end = 0; /* with one core whoever brings something needs that one */
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_pool_looked, now < end);
#endif
  for (; now < end && !atomic_load_explicit(&io->queued, memory_order_relaxed); now = now_ns())
    for (int i = 0; i < 32 && !atomic_load_explicit(&io->queued, memory_order_relaxed); i++) relax();
  mu_lock(&io->lock);
#ifdef PION_AIO_TESTING
  atomic_fetch_sub(&g_pool_looking, 1);
#endif
  io->looks = 0;
  io->pass = io->vain = io->jobs ? 0 : !io->vain ? 1 : io->vain < 64 ? 2 * io->vain : io->vain;
  return 1;
}
#else
#define pool_took(io, waited) ((void)(waited))
#define pool_looks(io, slept) ((void)(slept), 0)
#endif
/* `max_threads` do all that this machine can do at a time. But one that waits for a server does nothing else for as long, and once all of them do whatever
 * else lies there waits as well, also for a file of this machine: for good, if that server is gone. So one that is at the same thing for longer than
 * `POOL_HELD_NS` does not count, and another one begins in its place, up to `POOL_MOST` in all. When it is through with that it ends, if there are too many.
 *
 * Nobody reads a clock for that, or writes what the others want to read. Each thread notes the number of the look with which it begins something (`since`).
 * And while something lies there for which nobody is free, one more thread, which does nothing else, looks every `POOL_HELD_NS` (`pool_minds`): what was
 * there at the look before is held up. As long as nobody looks the numbers stand still, and nobody needs to know. Once it was called it stays for a whole
 * round, whatever it finds: where nearly all are held up nobody is free for a moment each time that something comes, and it would be called for each.
 *
 * To look more often is no way to more answers from a server that is only slow. With few processors many that just compute are not over sooner either when all
 * began at a time, and with more threads each of them takes even longer. */
#ifndef POOL_HELD_NS
#define POOL_HELD_NS INT64_C(100000000)
#endif
#define POOL_MOST 512
#ifdef PION_AIO_TESTING
static _Atomic int64_t g_pool_held;
static _Atomic int32_t g_pool_most, g_pool_minders;
AS_WIDE(POOL_HELD_NS, g_pool_held);
AS_WIDE(POOL_MOST, g_pool_most);
#undef POOL_MOST
#define POOL_MOST (atomic_load(&g_pool_most) ? atomic_load(&g_pool_most) : 512)
#define POOL_HELD() (atomic_load(&g_pool_held) ? atomic_load(&g_pool_held) : POOL_HELD_NS)
#else
#define POOL_HELD() POOL_HELD_NS
#endif
typedef struct pooled { /* a thread of the pool, all of it under the lock */
  struct pooled *next, **at;
  uint32_t since;
  int32_t busy;
} pooled;
static int32_t pool_most(const io_t *io) { return io->max_threads + io->held; }
static int pool_grow(io_t *io);
static int pool_more(io_t *io) { /* with the lock. 0 or an errno */
  int err = pool_grow(io);
  if (!err) { io->threads++; io_ref(io); }
  return err;
}
/* With the lock: something lies there for which nobody is free. Only `pool_add` can make that so, and calls the one that looks. */
static int pool_full(const io_t *io) { return io->queued > io->idle + io->looks; }
/* With the lock: one thing less lies there. While the `Io` closes the one that looks ends as soon as nobody needs it any more, not with its next look. */
static void pool_fewer(io_t *io) {
  io->queued--;
  if (io->minds == 2 && atomic_load(&io->closing) && !pool_full(io)) cv_one(&io->minder);
}
static void pool_look(io_t *io) { /* with the lock */
  int32_t held = 0, there = 0, room = io->max_threads < POOL_MOST ? POOL_MOST - io->max_threads : 0;
  io->look++;
  for (const pooled *p = io->pooled; p; p = p->next, there++) held += p->busy && io->look - p->since > 1;
  io->held = held < room ? held : room;
  /* Those that began and are not here yet are for what lies there, too. */
  for (int32_t n = io->queued - io->idle - io->looks - (io->threads - there); n > 0 && io->threads < pool_most(io); n--)
    if (pool_more(io)) break; /* it is tried again with the next look */
}
static void pool_minds(io_t *io) {
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_pool_minders, 1);
#endif
  gap(46);
  mu_lock(&io->lock);
  while (pool_full(io) || !atomic_load(&io->closing)) {
    io->minds = 2; /* also where `shutdown` woke it, and nobody who brought something */
    pool_look(io);
    cv_wait_ns(&io->minder, &io->lock, POOL_HELD());
    while (!pool_full(io) && !atomic_load(&io->closing)) {
      io->minds = 1;
      cv_wait(&io->minder, &io->lock);
      if (io->minds == 2) break;
    }
  }
  io->minds = 0;
  mu_unlock(&io->lock);
  io_unref(io);
#ifdef PION_AIO_TESTING
  atomic_fetch_sub(&g_pool_minders, 1);
#endif
}
/* With the lock, behind what a look came by. 1: this thread ends, since another one is there in its place. */
static int pool_replaced(io_t *io, const pooled *me) {
  if (io->look - me->since > 1 && io->held > 0) io->held--;
  return io->threads > pool_most(io);
}
static void pool_run(io_t *io) {
  int slept = 0; /* the thread of the task that got the last answer */
  pooled me = {0};
  gap(45);
  mu_lock(&io->lock);
  if ((me.next = io->pooled)) me.next->at = &me.next;
  me.at = &io->pooled;
  io->pooled = &me;
  for (;;) {
    int waited = 0;
    while (!io->jobs && !atomic_load(&io->closing)) {
      waited = 1;
      if (pool_looks(io, slept)) continue;
      io->idle++;
      cv_wait(&io->work, &io->lock);
      io->idle--;
      io->comes = 0;
    }
    op *o = io->jobs;
    if (!o) break;
    io->jobs = o->job_next;
    pool_fewer(io);
    pool_took(io, waited);
    int32_t calls = 0;
    if (pool_comes(io)) io->waits = 0; /* nobody is late as long as somebody takes what lies there */
    else calls = pool_calls(io, 2);
    me.since = io->look;
    me.busy = 1;
    mu_unlock(&io->lock);
    pool_call(io, calls);
    gap(44);
#ifdef FIBERS
    if (o->aside) { /* of a task, which goes on: `o` is over with it */
      slept = aside_run(o->aside);
      mu_lock(&io->lock);
    } else
#endif
    {
      int64_t r = run_op(o);
      slept = 0;
      mu_lock(&io->lock);
      batch *b = o->b;
      o->ret = r;
      o->job_next = b->over;
      b->over = o;
      wake_batch(b); /* under the lock: the batch is freed only after it took this from the list */
    }
    me.busy = 0;
    if (io->look != me.since && pool_replaced(io, &me)) break;
  }
  if ((*me.at = me.next)) me.next->at = me.at;
  io->threads--;
  cv_all(&io->cond);
  mu_unlock(&io->lock);
  io_unref(io);
}
/* 0 or an errno. */
#ifdef _WIN32
static DWORD WINAPI pool_thread(void *io) { pool_run(io); return 0; }
static DWORD WINAPI pool_minder(void *io) { pool_minds(io); return 0; }
static int pool_begin(DWORD(WINAPI *run)(void *), io_t *io) {
#ifdef PION_AIO_TESTING
  if (atomic_exchange(&g_no_thread, 0)) return NO_THREAD;
#endif
  HANDLE t = CreateThread(NULL, 0, run, io, 0, NULL);
  if (!t) return EAGAIN;
  CloseHandle(t);
  return 0;
}
static int pool_grow(io_t *io) { return pool_begin(pool_thread, io); }
static int pool_eye(io_t *io) { return pool_begin(pool_minder, io); }
#else
static void *pool_thread(void *io) { pool_run(io); return NULL; }
static void *pool_minder(void *io) { pool_minds(io); return NULL; }
/* A thread that nobody waits for, and that gets none of the program's signals: these are for its own threads. `stack`: 0 is what the
 * system gives. 0, or an errno. */
static int thread_begin(void *(*run)(void *), void *with, size_t stack) {
  pthread_t t;
  pthread_attr_t a;
  sigset_t all, old;
  sigfillset(&all);
  pthread_attr_init(&a);
  pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
  if (stack) pthread_attr_setstacksize(&a, stack);
  pthread_sigmask(SIG_SETMASK, &all, &old);
  int err;
#ifdef PION_AIO_TESTING
  if ((run == pool_thread || run == pool_minder) && atomic_exchange(&g_no_thread, 0)) err = NO_THREAD;
  else
#endif
    err = pthread_create(&t, &a, run, with);
  pthread_sigmask(SIG_SETMASK, &old, NULL);
  pthread_attr_destroy(&a);
#ifdef __APPLE__
  err = linux_error(err); /* it is returned, not in `errno` */
#endif
  return err;
}
static int pool_grow(io_t *io) { return thread_begin(pool_thread, io, 0); }
static int pool_eye(io_t *io) { return thread_begin(pool_minder, io, 0); }
#endif
/* With the lock: somebody has to look from now on. 1: that one is to be called for it, once the lock is let go of. */
static int pool_mind(io_t *io) {
  int sleeps = io->minds;
  if (!sleeps) {
    if (pool_eye(io)) return 0; /* whoever brings the next thing tries again */
    io_ref(io);
  }
  io->minds = 2;
  return sleeps;
}
/* 0, or an errno: then nobody does it. */
static int32_t pool_add(io_t *io, op *o) {
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_pool_ops, 1);
#endif
  o->job_next = NULL;
  int32_t err = 0, calls = 0, minds = 0;
  /* Before the lock, or whoever wants that waits for the clock as well: a Mac lost up to a fifth of its answers that way. */
  uint32_t now = atomic_load_explicit(&io->queued, memory_order_relaxed) ? (uint32_t)(pool_now() / 1000) : 0;
  mu_lock(&io->lock);
  /* One thread for each piece of work that waits: a thread already woken is no longer free (`queued`, not `idle`). */
  if (io->queued + 1 > io->idle + io->looks) {
    int none = io->threads >= pool_most(io) || (err = pool_more(io));
    /* Files wait for a thread that exists; an operation on a socket could wait behind one that never ends. */
    if (io->threads > 0 && io->mode != PION_AIO_THREADS) {
      err = 0;
      if (none && io->minds != 2) minds = pool_mind(io);
    }
  }
  if (!err) {
    if (io->jobs) io->jobs_end->job_next = o;
    else io->jobs = o;
    io->jobs_end = o;
    io->queued++;
    if (!pool_comes(io) || pool_late(io, now)) calls = pool_calls(io, 1);
  }
  mu_unlock(&io->lock);
  pool_call(io, calls);
  if (minds) cv_one(&io->minder);
  return err;
}
static void to_pool(batch *b, int32_t i) {
  op *o = &b->ops[i];
  o->waiter = (task){.io = b->io};
  atomic_store(&o->waiter.wake_fd, -1);
  int32_t err = pool_add(b->io, o);
  if (err) finish(b, i, -err);
}
static void take_over(batch *b) {
  mu_lock(&b->io->lock);
  op *o = b->over, *n, *in_order = NULL;
  b->over = NULL;
  mu_unlock(&b->io->lock);
  for (; o; o = n) { n = o->job_next; o->job_next = in_order; in_order = o; }
  for (o = in_order; o; o = n) {
    n = o->job_next;
#ifdef _WIN32
    if (o->flying) { port_ended(b, (int32_t)(o - b->ops)); continue; }
#endif
    wake_free(atomic_exchange(&o->waiter.wake_fd, -1));
    if (o->all && !o->ret) { start(b, (int32_t)(o - b->ops)); continue; }
    finish(b, (int32_t)(o - b->ops), o->kind == PION_AIO_READ && o->ret >= 0 ? o->ret + o->done : o->ret);
  }
}


#ifndef _WIN32
/* ---- Batches over epoll and kqueue ----
 * Edge-triggered, each socket registered once; `can` remembers whether trying is worth it. */
#define EV_WAKE UINT64_MAX
#define EV_TASK (UINT64_MAX - 1)
#define EV_CONNECT (UINT64_C(1) << 63)

#ifdef __APPLE__
static int kq_add(batch *b, int fd, int16_t filter, uint16_t flags, uint64_t id) { return kq_change(b->ep, (uint64_t)fd, filter, EV_ADD | flags, 0, id); }
static int32_t set_open(batch *b) {
  b->ep = b->wake_fd = wake_new();
  if (b->ep < 0) return b->ep;
  return 0;
}
static int32_t set_task(batch *b, int fd) { return kq_add(b, fd, EVFILT_READ, 0, EV_TASK); }
static int32_t set_connect(batch *b, int fd, int32_t i) { return kq_add(b, fd, EVFILT_WRITE, EV_ONESHOT, EV_CONNECT | (uint64_t)i); }
static int32_t set_both(batch *b, slot *s, int bell, int64_t h) {
  int32_t e = kq_add(b, s->fd, EVFILT_READ, EV_CLEAR, (uint64_t)h);
  if (!e && bell >= 0) e = kq_add(b, bell, EVFILT_READ, EV_CLEAR, (uint64_t)h);
  return e || atomic_load(&s->kind) != K_CONN ? e : kq_add(b, s->fd, EVFILT_WRITE, EV_CLEAR, (uint64_t)h);
}
#else
static int32_t set_add(batch *b, int fd, uint32_t events, uint64_t id) {
  struct epoll_event e = {.events = events, .data.u64 = id};
  return epoll_ctl(b->ep, EPOLL_CTL_ADD, fd, &e) ? -errno : 0;
}
static int32_t set_open(batch *b) {
  if ((b->wake_fd = wake_new()) < 0) return b->wake_fd;
  b->ep = epoll_create1(EPOLL_CLOEXEC);
  if (b->ep < 0 && rings_give_way(errno)) b->ep = epoll_create1(EPOLL_CLOEXEC);
  return b->ep < 0 ? -errno : set_add(b, b->wake_fd, EPOLLIN, EV_WAKE);
}
static int32_t set_task(batch *b, int fd) {
  int32_t e = set_add(b, fd, EPOLLIN, EV_TASK);
  return e == -EEXIST ? 0 : e;
}
static int32_t set_connect(batch *b, int fd, int32_t i) { return set_add(b, fd, EPOLLOUT | EPOLLONESHOT, EV_CONNECT | (uint64_t)i); }
static int32_t set_both(batch *b, slot *s, int bell, int64_t h) {
  int32_t e = set_add(b, s->fd, EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET, (uint64_t)h);
  if (!e && bell >= 0 && (e = set_add(b, bell, EPOLLIN | EPOLLET, (uint64_t)h))) epoll_ctl(b->ep, EPOLL_CTL_DEL, s->fd, NULL);
  return e;
}
#endif
static int32_t set_socket(batch *b, slot *s, int64_t h) {
  int bell;
  int32_t held, e = bell_in(s, &bell, &held);
  if (e) return e;
  e = set_both(b, s, bell, h);
  bell_out(s, held);
  return e;
}

/* After a receive: is there more? Asked at once, since a recv that waits for the hand-out finds the next request there,
 * if the answer to this one was fast. Taking that would let whoever answers fast jump the queue, and read so early it
 * costs a packet more (`room_for`). An event says when there is more, also before the hand-out. */
static void look_behind(int fd, int64_t got, int32_t asked, watch *w) {
  if (got <= 0 || got >= asked) return;
#ifdef __APPLE__ /* where a `poll` that finds nothing sleeps, see `kq_ask` */
  char c;
  if (recv(fd, &c, 1, MSG_PEEK | RECV_FLAGS) < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) w->can[0] = 0;
#else
  struct pollfd p = {.fd = fd, .events = POLLIN};
  if (!poll(&p, 1, 0)) w->can[0] = 0;
#endif
}
static int attempt(batch *b, int32_t i, watch *w) {
  op *o = &b->ops[i];
  int side = side_of(o->kind);
  if (o->heap >= 0) heap_remove(b, i); /* its connection has news before its pause is over */
  for (;;) {
    int64_t n;
    if (is_closing(o->s)) { finish(b, i, CLOSED); return 1; } /* the bell of a listener says only that */
    if (o->all) {
      if (take(b, i)) return w->can[0] = 0;
      if (o->resting) look_behind(o->s->fd, o->done, b->buf_size, w);
      return 1;
    }
    if (o->kind == PION_AIO_ACCEPT && table_full()) { finish(b, i, -ENFILE); return 1; }
    if (o->kind == PION_AIO_SEND) n = send_some(o->s, &(struct iovec){.iov_base = op_ptr(b, o), .iov_len = (size_t)(o->len - o->done)}, 1, o->len - o->done);
    else if (o->kind == PION_AIO_RECV) n = recv_now(o->s, op_ptr(b, o), o->len);
    else if ((n = take_client(o->s->fd)) < 0) n = -errno;
    if (n >= 0) {
      if (o->kind == PION_AIO_ACCEPT) { finish(b, i, conn_new(b->io->self, (int)n)); return 1; }
      /* A short read says nothing: it also ends at urgent data, and at what came before the peer finished. */
      if (o->kind == PION_AIO_RECV) { look_behind(o->s->fd, n, o->len, w); finish(b, i, n); return 1; }
      o->done += (int32_t)n;
      o->pause = 1;
      if (o->done < o->len) continue;
      finish(b, i, 0);
      return 1;
    }
    if (o->kind == PION_AIO_ACCEPT && client_gone((int)-n) && !is_closing(o->s)) continue;
    if (n == -EAGAIN) { w->can[side] = 0; return 0; }
    if (n == NO_MEMORY) { /* no event will say when: it stays the first of its chain and stands among the timers */
      o->at = next_pause(&o->pause);
      heap_add(b, i);
      return 0;
    }
    finish(b, i, n);
    return 1;
  }
}
static void set_start(batch *b, int32_t i) {
  op *o = &b->ops[i];
  int side = side_of(o->kind);
  if (o->kind == PION_AIO_CONNECT) {
    o->fd = tcp_socket(o->addr.ss_family);
    if (o->fd < 0) { int e = o->fd; o->fd = -1; finish(b, i, e); return; }
    int32_t bad = connect(o->fd, (struct sockaddr *)&o->addr, o->addr_len) && errno != EINPROGRESS && errno != EINTR ? -errno : set_connect(b, o->fd, i);
    if (bad) {
      close(o->fd);
      o->fd = -1;
      finish(b, i, bad);
    }
    return;
  }
  if (side < 0) {
    if (b->io->mode == PION_AIO_SINGLE) { o->waiter = (task){0}; finish(b, i, run_op(o)); return; }
#ifdef __linux__
    /* What the page cache holds needs no thread. Past the cache RWF_NOWAIT still waits for the disk. */
    if (o->kind == PION_AIO_READ && !o->s->direct) {
      ssize_t n = read_cached(o->s->fd, op_ptr(b, o), (size_t)(o->len - o->done), o->at + o->done);
      if (n == o->len - o->done) { finish(b, i, o->len); return; }
      if (n > 0) o->done += (int32_t)n;
    }
#endif
    to_pool(b, i);
    return;
  }
  watch *w = watch_of(b, o->target);
  if (!w->watched) {
    int32_t e = set_socket(b, o->s, o->target);
    if (e) { finish(b, i, e); return; }
    w->watched = w->can[0] = w->can[1] = 1;
  }
  if (w->can[side]) attempt(b, i, w);
}
static void set_event(batch *b, uint64_t id, int in, int out) {
  if (id == EV_WAKE) { drain(b->wake_fd); return; }
  if (id == EV_TASK) { drain_task(); return; }
  if (id & EV_CONNECT) {
    int32_t i = (int32_t)(id & INT32_MAX);
    op *o = &b->ops[i];
    if (o->kind != PION_AIO_CONNECT || o->state != RUN || o->fd < 0) return;
    int fd = o->fd;
    o->fd = -1;
#ifdef __linux__
    epoll_ctl(b->ep, EPOLL_CTL_DEL, fd, NULL);
#endif
    int32_t e = connect_result(fd);
    if (!e) e = settle(fd);
    if (e) close(fd);
    finish(b, i, e ? e : conn_new(b->io->self, fd));
    return;
  }
  watch *w = watch_of(b, id);
  if (w->h != (int64_t)id) return;
  if (in) w->can[0] = 1;
  if (out) w->can[1] = 1;
  for (int side = 0; side < 2; side++) {
    int32_t i = w->head[side];
    if (i < 0 || b->ops[i].state != RUN) continue;
    if (w->can[side] || is_closing(b->ops[i].s)) attempt(b, i, w); /* a bell can only be read, whoever waits there */
  }
}
/* How much to take from the system: no more than one turn hands out. What was read lies here until its turn comes, and
 * Linux confirms data at once that is read long before its answer: a packet more for each request, which was a third of
 * the time with 5000 connections. In the system's queue it costs nothing. A few in any case, so that nobody starves. */
static int room_for(const batch *b) { return b->ndone > TURN - 4 ? 4 : TURN - b->ndone; }
/* Takes at most `most` events; how many there were. */
static int set_events(batch *b, int most, int64_t left) {
#ifdef __APPLE__
  event ev[TURN];
  int n = kq_ask(b->ep, NULL, 0, ev, most, left < 0 ? FOREVER : left);
  for (int k = 0; k < n; k++) {
    if (ev[k].filter == EVFILT_USER) continue; /* the wake of this batch, over by being told */
    set_event(b, ev[k].udata, ev[k].filter == EVFILT_READ, ev[k].filter == EVFILT_WRITE); /* a lost connection says both */
  }
#else
  struct epoll_event ev[TURN];
  int64_t ms = left < 0 ? -1 : (left + 999999) / 1000000;
  int n = epoll_wait(b->ep, ev, most, ms > INT32_MAX ? INT32_MAX : (int)ms);
  for (int k = 0; k < n; k++) {
    uint32_t e = ev[k].events;
    set_event(b, ev[k].data.u64, (e & (EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR)) != 0, (e & (EPOLLOUT | EPOLLHUP | EPOLLERR)) != 0);
  }
#endif
  return n;
}
/* 0 or an error; the caller looks at the lists again. */
static int32_t set_step(batch *b, int64_t deadline) {
  int64_t left = deadline == FOREVER ? -1 : deadline == 0 ? 0 : deadline - now_ns();
  if (deadline != FOREVER && left < 0) left = 0;
  int most = room_for(b), had = b->ndone, n;
#ifdef FIBERS
  if (t_sched && left) { /* the thread has more to do than this batch */
    n = set_events(b, most, 0);
    if (n == 0) {
      int32_t e = fiber_until(b, deadline);
      if (e < 0) return e;
      n = set_events(b, most, 0);
    }
  } else
#endif
    n = set_events(b, most, left);
  /* Events may say what is known, one for each connection that just sent something: those do not use up the room. */
  for (int k = 0; k < TURN && n == most && b->ndone == had && b->came.first < 0; k++) n = set_events(b, most, 0);
  return n < 0 && errno != EINTR ? -errno : 0;
}
#endif

#ifdef __linux__
/* ---- Batches over io_uring ----
 * Raw system calls; the memory order of the two queues follows liburing. The ring has one issuer, and
 * completions are run only when this thread asks for them, so nothing interrupts it. */
#ifndef IORING_SETUP_COOP_TASKRUN
#define IORING_SETUP_COOP_TASKRUN (1U << 8)
#endif
#ifndef IORING_SETUP_TASKRUN_FLAG
#define IORING_SETUP_TASKRUN_FLAG (1U << 9)
#endif
#ifndef IORING_SQ_TASKRUN
#define IORING_SQ_TASKRUN (1U << 2)
#endif
#ifndef IORING_SETUP_SINGLE_ISSUER
#define IORING_SETUP_SINGLE_ISSUER (1U << 12)
#endif
#ifndef IORING_SETUP_DEFER_TASKRUN
#define IORING_SETUP_DEFER_TASKRUN (1U << 13)
#endif
#ifndef IORING_CQE_F_SOCK_NONEMPTY
#define IORING_CQE_F_SOCK_NONEMPTY (1U << 2)
#endif
#ifndef IORING_RECVSEND_POLL_FIRST
#define IORING_RECVSEND_POLL_FIRST (1U << 0)
#endif
#define FEAT_MIN_TIMEOUT (1U << 15) /* Linux 6.12, see `lent_open` */
#define FEAT_RW_ATTR (1U << 16) /* Linux 6.14: the first feature told behind the limit of 6.13, see `uring_step` */
#ifndef IORING_RECV_MULTISHOT
#define IORING_RECV_MULTISHOT (1U << 1)
#endif
#ifndef IORING_ENTER_REGISTERED_RING
#define IORING_ENTER_REGISTERED_RING (1U << 4)
#endif
#define REGISTER_RING_FDS 20 /* Linux 5.18 enumerators */
#define UNREGISTER_RING_FDS 21
#define REGISTER_PBUF_RING 22 /* an enumerator, so nobody can ask whether the headers have it */
#define UNREGISTER_PBUF_RING 23
#define UD_IGNORE UINT64_MAX
#define UD_WAKE (UINT64_MAX - 1)
#define UD_TASK (UINT64_MAX - 2)
static _Atomic int32_t g_refuse_uring;
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_uring_answer, g_lose_ring, g_old_ring, g_small_ring, g_short_calls, g_short_error, g_short_tasks, g_short_told;
static _Atomic uint32_t g_cancels; /* so many, see `op_cancel` and `uring_cancel` */
static _Atomic uint32_t g_far_turn;
#define OLD_RING() atomic_load(&g_old_ring) /* as Linux 5.15 has it */
#define ROOM(n) (atomic_load(&g_small_ring) ? (unsigned)atomic_load(&g_small_ring) : (n))
static _Atomic int32_t g_rings;
static _Atomic int32_t g_rings_asked;
int32_t pion_aio_test_rings(void), pion_aio_test_rings_asked(void);
int32_t pion_aio_test_rings(void) { return atomic_load(&g_rings); } /* so many were opened */
int32_t pion_aio_test_rings_asked(void) { return atomic_load(&g_rings_asked); } /* and so often the kernel was asked for one */
#else
#define OLD_RING() 0
#define ROOM(n) (n)
#endif

/* Every ring that is open: that of a batch, one in which a thread waits, one that is kept, and one that somebody has in hand between these. The child of a
 * `fork` has to close them all, or the kernel cannot free them as long as it lives. So whoever opens one has one of
 * `g_setup_locks` until it stands here, and whoever closes one has `g_watch_lock` until it is gone from here. The kernel takes its time to make one: with
 * `g_watch_lock` nobody waits for that, and as many are made at once as there are threads that need one. */
typedef struct open_ring {
  struct open_ring *next, **at;
  ring r; /* as it was opened */
} open_ring;
static open_ring *g_open_rings; /* `g_watch_lock` */
static mu g_setup_locks[SHARED] = {[0 ... SHARED - 1] = MU_INIT};
static void ring_shut(ring *r) {
  if (r->sqes) munmap(r->sqes, r->sqes_len);
  if (r->map) munmap(r->map, r->map_len);
  if (r->fd >= 0) close(r->fd);
  memset(r, 0, sizeof *r);
  r->fd = -1;
}
/* With `g_watch_lock`. */
static void ring_out(ring *r) {
  open_ring *o = r->own;
  if (!o) return;
  ring_shut(r);
  if ((*o->at = o->next)) o->next->at = o->at;
  free(o);
}
static void ring_close(ring *r) {
  pthread_mutex_lock(&g_watch_lock);
  ring_out(r);
  pthread_mutex_unlock(&g_watch_lock);
}
#ifdef FIBERS
typedef struct { uint32_t offset, resv; uint64_t data; } ring_fd_reg;
static void ring_reg(ring *r) {
  if (r->fd < 0 || r->reg_slot > 0) return;
  ring_fd_reg up = {.offset = UINT32_MAX, .data = (uint64_t)(uint32_t)r->fd};
  if (syscall(__NR_io_uring_register, r->fd, REGISTER_RING_FDS, &up, 1) == 1) r->reg_slot = (int32_t)up.offset + 1;
}
static void ring_unreg(ring *r) {
  if (r->fd < 0 || r->reg_slot <= 0) { r->reg_slot = 0; return; }
  ring_fd_reg up = {.offset = (uint32_t)(r->reg_slot - 1)};
  syscall(__NR_io_uring_register, r->fd, UNREGISTER_RING_FDS, &up, 1);
  r->reg_slot = 0;
}
#endif
/* In the child of a `fork`, behind all that knows where its rings are: those that another thread had in hand. */
static void open_rings_forked(void) { while (g_open_rings) ring_out(&g_open_rings->r); }
/* In the child of a `fork`: it is its parent's. For whoever has it here it is broken, and nothing ever ends in it. */
static void ring_left(ring *r) {
  static unsigned none;
  ring_out(r);
  r->sq_head = r->sq_tail = r->cq_head = r->cq_tail = r->lost = &none;
  r->broken = -EBADF;
}
/* What a ring is for, and what is asked for then: the first from there on that the kernel knows.
 * OF_TASKS: a thread asks it again and again though it need not wait. So the kernel shows when that is worth it (`shown`),
 * but only here: with COOP_TASKRUN what is to be told lies in one list for all rings of a thread, and shows in the ring
 * alone that was first (seen in Linux 5.19 to 6.17).
 * WATCHED: the thread waits for it in another ring. Then no DEFER_TASKRUN: with that the kernel tells whoever polls the
 * ring's descriptor (or its eventfd) some 20 ms late, seen on 6.12. */
enum { OF_TASKS, OF_BATCH, WATCHED, AS_BEFORE_5_19 };
static int32_t ring_try(ring *r, unsigned entries, unsigned completions, int use) {
  static const unsigned flags[] = {
      [OF_TASKS] = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_TASKRUN_FLAG,
      [OF_BATCH] = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN,
      [WATCHED] = IORING_SETUP_COOP_TASKRUN,
      [AS_BEFORE_5_19] = 0};
  const unsigned need = IORING_FEAT_SINGLE_MMAP | IORING_FEAT_NODROP | IORING_FEAT_SUBMIT_STABLE | IORING_FEAT_FAST_POLL |
                        IORING_FEAT_EXT_ARG;
  struct io_uring_params p;
  memset(r, 0, sizeof *r);
  r->fd = -1;
  r->use = use;
  if (atomic_load(&g_refuse_uring) == 1) return -EPERM;
  int fd = eventfd(0, EFD_CLOEXEC); /* the kernel makes all of a ring before it looks for a descriptor, and frees it late: so without one it is not asked */
  if (fd < 0) return -errno;
  close(fd);
  if (OLD_RING()) use = AS_BEFORE_5_19;
  for (; use <= AS_BEFORE_5_19 && r->fd < 0; use++) {
    memset(&p, 0, sizeof p);
    p.flags = flags[use] | IORING_SETUP_CLAMP | IORING_SETUP_CQSIZE;
    p.cq_entries = completions;
#ifdef PION_AIO_TESTING
    atomic_fetch_add(&g_rings_asked, 1);
#endif
    r->fd = (int)syscall(__NR_io_uring_setup, entries, &p);
    if (r->fd < 0 && errno != EINVAL) return -errno;
    r->tells = flags[use] != 0; /* Linux 5.19, as the oldest of these flags */
  }
  if (r->fd < 0) return -errno;
  r->few = (p.features & FEAT_RW_ATTR) != 0;
  r->lends = (p.features & FEAT_MIN_TIMEOUT) != 0;
  r->defer = (p.flags & IORING_SETUP_DEFER_TASKRUN) != 0;
  if ((p.features & need) != need) { ring_shut(r); return -ENOSYS; }
  size_t sq = p.sq_off.array + p.sq_entries * sizeof(unsigned), cq = p.cq_off.cqes + p.cq_entries * sizeof *r->cqes;
  r->map_len = sq > cq ? sq : cq;
  r->sqes_len = p.sq_entries * sizeof *r->sqes;
  char *m = mmap(NULL, r->map_len, PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, IORING_OFF_SQ_RING);
  void *q = mmap(NULL, r->sqes_len, PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, IORING_OFF_SQES);
  int err = errno;
  if (m != MAP_FAILED) r->map = m;
  if (q != MAP_FAILED) r->sqes = q;
  if (!r->map || !r->sqes) { ring_shut(r); return -err; }
  r->sq_head = (unsigned *)(void *)(m + p.sq_off.head);
  r->sq_tail = (unsigned *)(void *)(m + p.sq_off.tail);
  r->cq_head = (unsigned *)(void *)(m + p.cq_off.head);
  r->cq_tail = (unsigned *)(void *)(m + p.cq_off.tail);
  r->lost = (unsigned *)(void *)(m + p.cq_off.overflow);
  if (p.flags & IORING_SETUP_TASKRUN_FLAG) r->shown = (unsigned *)(void *)(m + p.sq_off.flags);
  r->cqes = (struct io_uring_cqe *)(void *)(m + p.cq_off.cqes);
  r->sq_mask = p.sq_entries - 1;
  r->sq_size = p.sq_entries;
  r->cq_mask = p.cq_entries - 1;
  unsigned *array = (unsigned *)(void *)(m + p.sq_off.array);
  for (unsigned i = 0; i < p.sq_entries; i++) array[i] = i;
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_rings, 1);
#endif
  return 0;
}
static int32_t ring_new(ring *r, unsigned entries, unsigned completions, int use) {
  static _Atomic unsigned turn;
  open_ring *o = malloc(sizeof *o);
  if (!o) return -ENOMEM;
  mu *l = &g_setup_locks[atomic_fetch_add(&turn, 1) % SHARED];
  mu_lock(l);
  int32_t e = ring_try(r, entries, completions, use);
  if (!e) {
    gap(56);
    r->own = o;
    pthread_mutex_lock(&g_watch_lock);
    *o = (open_ring){.next = g_open_rings, .at = &g_open_rings, .r = *r};
    if (o->next) o->next->at = &o->next;
    g_open_rings = o;
    pthread_mutex_unlock(&g_watch_lock);
  }
  mu_unlock(l);
  if (e) free(o);
  return e;
}
static int32_t ring_open(ring *r, unsigned entries, unsigned completions, int use) {
  int32_t e = ring_new(r, entries, completions, use);
  return e < 0 && rings_give_way(-e) ? ring_new(r, entries, completions, use) : e;
}
static unsigned ring_ready(const ring *r) {
  return atomic_load_explicit((_Atomic unsigned *)r->cq_tail, memory_order_acquire) - *r->cq_head;
}
/* So many answers will never come, since the kernel had neither room nor memory for them. It says so (EBADR) only to a thread that waits in it, so to no task, and
 * before Linux 5.19 to nobody. But it counts them. The ring was full then, so whoever waits for its news has woken up. */
static unsigned answers_lost(const ring *r) { return atomic_load_explicit((_Atomic unsigned *)r->lost, memory_order_relaxed) - r->lost_told; }
#ifdef FIBERS
/* The kernel has nothing to tell, and that is known without asking it. Only a glance: what comes just then is seen by the
 * next one. */
static int ring_quiet(ring *r) {
  return r->shown && !(atomic_load_explicit((_Atomic unsigned *)r->shown, memory_order_relaxed) & (IORING_SQ_TASKRUN | IORING_SQ_CQ_OVERFLOW));
}
#endif
#ifdef PION_AIO_TESTING
/* What the kernel says when it has no memory for what is handed over now, see `pion_aio_test_ring_short`. 0: it has. */
static int no_memory_for(const ring *r) {
  const int32_t calls = atomic_load(&g_short_calls);
  if (!calls || r->tail == r->sent || (r->use == OF_TASKS) != atomic_load(&g_short_tasks)) return 0;
  if (calls > 0) atomic_fetch_sub(&g_short_calls, 1);
  atomic_fetch_add(&g_short_told, 1);
  return atomic_load(&g_short_error);
}
#else
#define no_memory_for(r) 0
#endif
/* Hands over what was prepared and waits for `want` completions, at most `left` ns (negative: no limit). Without the flag
 * GETEVENTS it only hands over: the kernel then moves nothing for operations that waited. */
static int32_t ring_enter(ring *r, unsigned want, int64_t left, unsigned flags) {
  struct __kernel_timespec ts = {.tv_sec = left / 1000000000, .tv_nsec = left % 1000000000};
  struct io_uring_getevents_arg arg = {.ts = (uint64_t)(uintptr_t)&ts};
  int timed = want && left >= 0;
  if (timed) flags |= IORING_ENTER_EXT_ARG;
#ifdef PION_AIO_TESTING
  for (unsigned i = r->sent; OLD_RING() && i != r->tail; i++) /* it refuses what it does not know */
    if (r->sqes[i & r->sq_mask].ioprio) abort();
#endif
  atomic_store_explicit((_Atomic unsigned *)r->sq_tail, r->tail, memory_order_release);
  int fd = r->reg_slot > 0 ? r->reg_slot - 1 : r->fd;
  if (r->reg_slot > 0) flags |= IORING_ENTER_REGISTERED_RING;
  int err = no_memory_for(r);
  if (!err && syscall(__NR_io_uring_enter, fd, r->tail - r->sent, want, flags, timed ? (void *)&arg : NULL, timed ? sizeof arg : 0) < 0) err = errno;
  /* The kernel's own count of what it took, also when it took some and then failed to wait. */
  r->sent = atomic_load_explicit((_Atomic unsigned *)r->sq_head, memory_order_acquire);
  if (err && err != ETIME && err != EINTR && err != EBUSY && err != EAGAIN && err != ENOMEM) return -err;
  /* Without memory it takes nothing (EAGAIN, and ENOMEM for the first call of a thread) or not all, and then it does not wait. Whoever waits asks again, a
   * millisecond later. */
  if (want && r->tail != r->sent && !ring_ready(r)) nanosleep(&(struct timespec){0, timed && left < 1000000 ? (long)left : 1000000}, NULL);
  return 0;
}
/* NULL once the kernel takes nothing any more, for good: whoever waits is told by `uring_step`, and by none of the errors that say to try again (`IoError::busy`). */
static struct io_uring_sqe *ring_sqe(ring *r) {
  for (int tries = 0; !r->broken && r->tail - r->sent >= r->sq_size; tries++) {
    r->broken = ring_enter(r, 0, -1, IORING_ENTER_GETEVENTS);
    if (tries > 1000) r->broken = -EIO;
    if (tries > 10) nanosleep(&(struct timespec){0, 100000}, NULL); /* short of memory: the kernel said to try again */
  }
  if (r->broken) return NULL;
  struct io_uring_sqe *q = &r->sqes[r->tail++ & r->sq_mask];
  memset(q, 0, sizeof *q);
  return q;
}
/* What the last request of an operation is called, as no other one of this ring was before. The lower half is its place in the batch. That alone
 * will not do: a thread of the kernel may still be at what it has just done there (a `sync`, a write or a read) when that place has its next
 * operation. A cancel looks among those threads first, and up to Linux 5.16 nowhere else once it found one of that name. So the operation that
 * it was for would wait for ever, and whoever closes the batch as well. */
static uint64_t name_of(const batch *b, int32_t i) { return (uint64_t)b->ops[i].named << 32 | (uint32_t)i; }
static uint64_t name_new(batch *b, int32_t i) {
  b->ops[i].named = ++b->r.named;
  return name_of(b, i);
}
/* Up to Linux 5.16 a cancel finds nothing while a thread of the kernel only just takes the request up. A receive, a send or a connect gets there
 * once it was woken for nothing (128 times as a rule), or without memory to wait with, and would then wait for ever. So there the kernel is asked
 * again until the answer has come, as for a task (`op_cancel`). Not for work at a file: that ends by itself, and `at` is its place there. */
#define ASKS_AGAIN INT64_C(10000000) /* ns */
static void uring_cancel(batch *b, int32_t i) {
  op *o = &b->ops[i];
  const int again = !b->r.tells && o->state == RUN && (side_of(o->kind) >= 0 || o->kind == PION_AIO_CONNECT);
  struct io_uring_sqe *q = ring_sqe(&b->r);
  if (!q) return;
  q->opcode = IORING_OP_ASYNC_CANCEL;
  q->addr = name_of(b, i);
  q->user_data = UD_IGNORE;
#ifdef PION_AIO_TESTING
  int32_t stage = atomic_load(&g_refuse_uring);
  const int waits = o->state == RUN && o->kind != PION_AIO_READ && o->kind != PION_AIO_WRITE && o->kind != PION_AIO_SYNC;
  if ((stage == 11 && q->addr == b->r.worked) || (stage == 12 && waits && !(atomic_fetch_add(&g_cancels, 1) & 1)))
    q->addr = UD_IGNORE; /* nothing waits by that name */
#endif
  if (!again) return;
  o->at = now_ns() + ASKS_AGAIN;
  heap_add(b, i);
}
static int uring_poll(batch *b, int fd, unsigned events, uint64_t id) {
  struct io_uring_sqe *q = ring_sqe(&b->r);
  if (!q) return 0;
  q->opcode = IORING_OP_POLL_ADD;
  q->fd = fd;
  q->poll32_events = events;
  q->user_data = id;
  return 1;
}
/* A ring waits for one descriptor. So this is a new one for both, the socket and its bell (`bell_in`), and whoever waited
 * closes it; or below 0. */
static int with_bell(slot *s, uint32_t events) {
  int bell, both;
  int32_t held, e = bell_in(s, &bell, &held);
  if (e) return e;
  both = epoll_create1(EPOLL_CLOEXEC);
  if (both < 0 && rings_give_way(errno)) both = epoll_create1(EPOLL_CLOEXEC);
  if (both < 0 || epoll_ctl(both, EPOLL_CTL_ADD, s->fd, &(struct epoll_event){.events = events}) ||
      epoll_ctl(both, EPOLL_CTL_ADD, bell, &(struct epoll_event){.events = EPOLLIN})) {
    e = -errno;
    if (both >= 0) close(both);
    both = e;
  }
  bell_out(s, held);
  return both;
}
/* The operation waits for its socket, and is tried when that can be used. */
static void uring_wait(batch *b, int32_t i) {
  op *o = &b->ops[i];
  unsigned events = o->kind == PION_AIO_SEND ? POLLOUT : POLLIN;
  if (o->s->shared) {
    int both = with_bell(o->s, events);
    if (both < 0) { finish(b, i, both); return; }
    o->fd = both;
    events = POLLIN;
  }
  o->state = POLLING;
  if (uring_poll(b, o->fd >= 0 ? o->fd : o->s->fd, events, name_new(b, i))) return;
  op_fd_close(o);
  finish(b, i, b->r.broken);
}
static void tell_lent(batch *b) {
  atomic_store_explicit((_Atomic uint16_t *)(void *)&b->lent[0].resv, b->lent_tail, memory_order_release);
}
/* Lets the kernel fill free buffers, at most half of all: the program needs some to send. */
static void lend(batch *b) {
  int32_t most = b->nops / 2;
  if (!b->nall || !b->lent || b->no_lent) return;
  if (most > LENT) most = LENT;
  if (b->nlent >= most || !b->nfree_bufs) return;
  while (b->nlent < most && b->nfree_bufs) {
    int32_t i = b->free_bufs[--b->nfree_bufs];
    lent_buf *x = &b->lent[b->lent_tail++ & (LENT - 1)];
    b->in_use[i] = LENT_OUT;
    x->addr = (uint64_t)(uintptr_t)buf_ptr(b, i);
    x->len = (uint32_t)b->buf_size;
    x->bid = (uint16_t)i;
    b->nlent++;
  }
  tell_lent(b);
}
/* Takes back what is lent once nobody needs it, but not before the kernel ended every receive that could use it: the
 * kernel took the first ones of the ring, so what is left are the last `nlent`. */
static void unlend(batch *b) {
  if (b->nring || !b->nlent || (b->nall && !b->no_lent)) return;
  for (; b->nlent; b->nlent--) buf_free(b, b->lent[--b->lent_tail & (LENT - 1)].bid);
  tell_lent(b);
}
/* With the first standing receive. Linux 5.19 has the ring of buffers, 6.0 the receive that uses it more than once. Yet with 6.1 some
 * machines answer 15 % more that way and others 3 % less, and it names a buffer even where it says that none is left, so from 6.12 on. Before
 * that, or with a single buffer, which the program could then never have, the operation waits until there is something to read, as
 * everywhere else. */
static void lent_open(batch *b) {
  if (b->lent || b->no_lent) return;
  if (b->nops < 2 || !b->r.lends || OLD_RING()) { b->no_lent = 1; return; }
  void *m = mmap(NULL, LENT * sizeof *b->lent, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
  struct { uint64_t addr; uint32_t entries; uint16_t group, flags; uint64_t resv[3]; } reg = {.addr = (uint64_t)(uintptr_t)m, .entries = LENT};
  b->no_lent = m == MAP_FAILED ||
#ifdef PION_AIO_TESTING
               atomic_load(&g_refuse_uring) == 3 || atomic_load(&g_refuse_uring) == 5 ||
#endif
               syscall(__NR_io_uring_register, b->r.fd, REGISTER_PBUF_RING, &reg, 1);
  if (!b->no_lent) b->lent = m;
  else if (m != MAP_FAILED) munmap(m, LENT * sizeof *b->lent);
}
/* Takes a client that is there. 0: there is none. */
static int client_now(batch *b, int32_t i) {
  int fd;
  if (table_full()) { finish(b, i, -ENFILE); return 1; }
  do fd = take_client(b->ops[i].s->fd);
  while (fd < 0 && client_gone(errno));
  if (fd < 0 && errno == EAGAIN) return 0;
  finish(b, i, fd < 0 ? -errno : conn_new(b->io->self, fd));
  return 1;
}
static void uring_start(batch *b, int32_t i) {
  static const uint8_t code[] = {[PION_AIO_ACCEPT] = IORING_OP_ACCEPT, [PION_AIO_CONNECT] = IORING_OP_CONNECT,
                                 [PION_AIO_RECV] = IORING_OP_RECV,     [PION_AIO_SEND] = IORING_OP_SEND,
                                 [PION_AIO_READ] = IORING_OP_READ,     [PION_AIO_WRITE] = IORING_OP_WRITE,
                                 [PION_AIO_SYNC] = IORING_OP_FSYNC};
  op *o = &b->ops[i];
  if (o->all) {
    lent_open(b);
    lend(b);
    if (!(b->no_lent ? b->nfree_bufs : b->nlent)) { park(b, i); return; }
  }
  /* Behind those that have something, as `look_behind`; read once its turn comes, see `poll_ended`. */
  if (o->all ? b->no_lent || (b->far && b->nfree_bufs) : (b->far && o->kind == PION_AIO_RECV) || (o->kind == PION_AIO_ACCEPT && (b->far || o->s->shared))) {
    /* The ring is long then, and a client would wait at its end twice: for the poll and for the accept. And no accept is with the
     * kernel in the child of a `fork`, where no `close` would end it. */
    if (o->kind == PION_AIO_ACCEPT && client_now(b, i)) { b->unasked = TURN; return; } /* what waits in the ring has its turn too */
    uring_wait(b, i);
    return;
  }
  if (o->kind == PION_AIO_CONNECT) {
    int one = 1;
    o->fd = socket(o->addr.ss_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (o->fd < 0 && rings_give_way(errno)) o->fd = socket(o->addr.ss_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (o->fd < 0) { finish(b, i, -errno); return; }
    setsockopt(o->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  }
  struct io_uring_sqe *q = ring_sqe(&b->r);
  if (!q) {
    op_fd_close(o);
    finish(b, i, b->r.broken);
    return;
  }
  q->opcode = code[o->kind];
  q->fd = o->s ? o->s->fd : o->fd;
  q->user_data = name_new(b, i);
#ifdef PION_AIO_TESTING
  if (o->kind == PION_AIO_READ || o->kind == PION_AIO_WRITE || o->kind == PION_AIO_SYNC) b->r.worked = q->user_data;
#endif
  if (o->all) {
    b->nring++;
    q->flags = IOSQE_BUFFER_SELECT;
    q->ioprio = o->single ? 0 : IORING_RECV_MULTISHOT;
#ifdef PION_AIO_TESTING
    if (atomic_load(&g_refuse_uring) == 4) q->ioprio |= 1 << 15; /* the kernel knows no such flag */
#endif
  }
  /* As `look_behind`: not tried first where nothing was left, but behind those that have something. A shared one never waits. */
  if (o->kind == PION_AIO_RECV && !o->all && !o->s->shared && watch_of(b, o->target)->empty)
    q->ioprio = IORING_RECVSEND_POLL_FIRST;
  if (o->buf >= 0) {
    q->addr = (uint64_t)(uintptr_t)op_ptr(b, o);
    q->len = (uint32_t)(o->len - o->done);
  }
  if (o->kind == PION_AIO_READ || o->kind == PION_AIO_WRITE) q->off = (uint64_t)(o->at + o->done);
  if (o->kind == PION_AIO_RECV) q->msg_flags = o->s->shared;
  if (o->kind == PION_AIO_SEND) q->msg_flags = MSG_NOSIGNAL | o->s->shared;
  if (o->kind == PION_AIO_ACCEPT) q->accept_flags = SOCK_CLOEXEC;
  if (o->kind == PION_AIO_CONNECT) { q->addr = (uint64_t)(uintptr_t)&o->addr; q->off = o->addr_len; }
}
/* The kernel's answer to a standing receive. 1: it is over, which `uring_result` sees to. */
static int uring_piece(batch *b, int32_t i, int32_t res, unsigned flags) {
  op *o = &b->ops[i];
  /* One that may not wait (`shared`) and finds nothing: Linux 6.12.0 to 6.12.80 and 6.13 to 6.17 name the buffer they would have
   * filled, which stays in the ring. */
  if (flags & IORING_CQE_F_BUFFER && res != -EAGAIN) {
    int32_t x = (int32_t)(flags >> IORING_CQE_BUFFER_SHIFT);
    b->nlent--;
    if (res > 0) add_piece(b, i, x, res);
    else buf_free(b, x);
  }
  if (res > 0) { b->lent_works = 1; o->done = res; }
  if (flags & IORING_CQE_F_MORE) return 0;
  b->nring--;
  if (res == -EINVAL && !b->lent_works) b->no_lent = 1; /* the ring stays: what others have under way may still use it */
  unlend(b);
  /* The kernel gives one connection up to 32 pieces in a row. With too few buffers whoever sends much would get them
   * all, again and again. So one that filled its last buffer, or had none yet, takes a piece in a turn from here on,
   * until it has caught up. */
  if (res == -ENOBUFS) { o->single = !o->done || o->done == b->buf_size; park(b, i); return 0; }
  o->single = o->single && res == b->buf_size;
  if (o->single) { park(b, i); return 0; } /* behind the others */
  if (!res) { finish(b, i, 0); return 0; } /* the peer finished */
  if (res < 0 && !(res == -EINVAL && b->no_lent)) return 1;
  o->state = QUEUED;
  append(b, &b->to_start, i, 1);
  return 0;
}
/* The socket of an operation that only waited for it can be used, or the wait was canceled. A receive takes what is
 * there itself: from the kernel it would come later, and `uring_step` could not count it. */
static void poll_ended(batch *b, int32_t i, int32_t res) {
  op *o = &b->ops[i];
#ifdef PION_AIO_TESTING
  void (*f)(void) = atomic_exchange(&g_on_ready, NULL);
  if (f) { hooked(1); f(); hooked(-1); }
#endif
  op_fd_close(o);
  o->state = QUEUED;
  if (res < 0) { finish(b, i, res); return; }
  if (o->kind != PION_AIO_RECV || o->canceled || is_closing(o->s)) { start(b, i); return; }
  if (o->all) {
    if (!take(b, i)) return;
  } else {
    int32_t n = recv_now(o->s, op_ptr(b, o), o->len);
    if (n != -EAGAIN) { finish(b, i, n); return; }
  }
  uring_wait(b, i); /* another reader was faster */
}
/* Takes the kernel's answer; an operation that was canceled is not tried again. */
static void uring_result(batch *b, uint64_t id, int32_t res, unsigned flags) {
  if (id == UD_IGNORE) return;
  if (id == UD_WAKE) { drain(b->wake_fd); uring_poll(b, b->wake_fd, POLLIN, UD_WAKE); return; }
  if (id == UD_TASK) { drain_task(); b->watched_task = 0; b->nwatched--; return; }
  int32_t i = (int32_t)id; /* see `name_of` */
  op *o = &b->ops[i];
  if (o->heap >= 0) heap_remove(b, i); /* here is what the kernel would be asked for again, see `uring_cancel` */
#ifdef PION_AIO_TESTING
  int32_t lie = o->state == POLLING ? 0 : atomic_exchange(&g_uring_answer, 0);
  if (lie) res = lie;
  if (atomic_load(&g_refuse_uring) == 10 && o->all && o->state == RUN && res == -EAGAIN && b->nlent)
    flags |= IORING_CQE_F_BUFFER | (unsigned)b->lent[(b->lent_tail - b->nlent) & (LENT - 1)].bid << IORING_CQE_BUFFER_SHIFT;
#endif
  if (o->all && o->state == RUN && !uring_piece(b, i, res, flags)) return;
  if (o->state == POLLING) { poll_ended(b, i, res); return; }
  if (o->kind == PION_AIO_CONNECT) {
    int fd = o->fd;
    o->fd = -1;
    if (res >= 0) { finish(b, i, conn_new(b->io->self, fd)); return; }
    close(fd);
  }
  if (o->kind == PION_AIO_RECV && !o->all) watch_of(b, o->target)->empty = b->r.tells && res > 0 && !(flags & IORING_CQE_F_SOCK_NONEMPTY);
  if (res >= 0) {
    if (o->kind == PION_AIO_ACCEPT) finish(b, i, conn_new(b->io->self, res));
    else moved(b, i, res);
    return;
  }
  if (o->kind == PION_AIO_ACCEPT && !o->canceled && rings_give_way(-res)) {
    if (client_now(b, i)) return; /* it was still there, or this one gets no descriptor either */
    res = -EAGAIN; /* another one took it */
  }
  int again = res == -EINTR || (o->kind == PION_AIO_ACCEPT && client_gone(-res)), later = res == -EAGAIN && side_of(o->kind) >= 0;
  if (o->canceled && (again || later)) { finish(b, i, CANCELED); return; }
  if (again) { o->state = QUEUED; start(b, i); return; }
  if (later) { /* a non-blocking descriptor, or another reader was faster */
    uring_wait(b, i);
    return;
  }
  finish(b, i, res);
}
static void uring_next(batch *b) {
  ring *r = &b->r;
  struct io_uring_cqe *c = &r->cqes[*r->cq_head & r->cq_mask];
  uint64_t id = c->user_data;
  int32_t res = c->res;
  unsigned flags = c->flags;
  atomic_store_explicit((_Atomic unsigned *)r->cq_head, *r->cq_head + 1, memory_order_release);
  uring_result(b, id, res, flags);
}
static int32_t uring_step(batch *b, int64_t deadline) {
  ring *r = &b->r;
  /* With enough at hand the kernel is not asked for more, see `room_for`; but once twice as much is handed out as it told
   * last (an answer for each), it is: connections that always have something would else keep it from ever telling of
   * others. Not only once all that is at hand is: newer kernels (seen on 7.0) tell some 20 things at a time. */
  int later = b->ndone + (int32_t)ring_ready(r) >= TURN && b->owed > 0;
  int asked = 0;
  lend(b);
  if (!r->broken && (r->tail != r->sent || (!later && !ring_ready(r)))) {
    int64_t left = deadline == FOREVER ? -1 : deadline == 0 ? 0 : deadline - now_ns();
    if (deadline != FOREVER && left < 0) left = 0;
    const unsigned lost = answers_lost(r); /* nobody waits for these: then only a look, by which newer kernels can say so themselves */
    int32_t want = !ring_ready(r) && (lost || deadline != 0), e;
    if (lost) left = 0;
#ifdef FIBERS
    if (want && !lost && t_sched) { /* the thread has more to do than this batch */
      e = ring_enter(r, 0, -1, IORING_ENTER_GETEVENTS);
      if (!e && !ring_ready(r)) {
        /* Without memory the kernel did not take all of it, and it never tells of what it did not take: that is handed over again soon. */
        if (r->tail != r->sent) fiber_rest();
        else if ((e = fiber_until(b, deadline))) return e; /* no fault of the ring */
      }
      if (!e) e = ring_enter(r, 0, -1, IORING_ENTER_GETEVENTS);
    } else
#endif
      e = ring_enter(r, want, left, later ? 0 : IORING_ENTER_GETEVENTS);
#ifdef PION_AIO_TESTING
    const int32_t loses = atomic_load(&g_lose_ring);
    if (loses == 1) { atomic_store(&g_lose_ring, 0); e = -EBADF; }
    for (unsigned n = 0; loses > 1 && n < ring_ready(r); n++) {
      struct io_uring_cqe *first = &r->cqes[*r->cq_head & r->cq_mask], *c = &r->cqes[(*r->cq_head + n) & r->cq_mask];
      if (((int32_t)c->user_data < 0) != (loses == 3)) continue;
      *c = *first;
      atomic_store_explicit((_Atomic unsigned *)r->cq_head, *r->cq_head + 1, memory_order_release);
      ++*r->lost;
      atomic_store(&g_lose_ring, 0);
      break;
    }
#endif
    if (!e && lost && !later && !ring_ready(r)) e = -EBADR;
    if (e == -EBADR) r->lost_told += answers_lost(r);
    if (e < 0) r->broken = e; /* and what is ready comes first */
    else asked = !later;
  }
  unsigned told = ring_ready(r);
  /* Kernels before 6.14 or so move everything there is when asked: with thousands of connections each request would be
   * read long before its answer, which costs what `room_for` says. Where that shows (`far`), receives and accepts only
   * wait in the kernel and are done here, no more than the turn has room for; the ring keeps the rest, in order. A standing
   * receive as well, unless all that is free is lent: whoever is parked counts on that, too (`free_bufs`). */
  if (asked) b->far = !r->few && told > 2 * TURN;
#ifdef PION_AIO_TESTING
  int32_t stage = atomic_load(&g_refuse_uring);
  if (stage == 5 || stage == 8) b->far = 1;
  if (stage == 9 && asked) b->far = (int32_t)((atomic_fetch_add(&g_far_turn, 1) * UINT32_C(2654435761)) >> 31);
#endif
  int32_t full = b->ndone + room_for(b);
  for (unsigned n = told; n > 0 && b->ndone < full; n--) uring_next(b);
  if (asked) b->owed = 2 * (int32_t)(told > TURN ? told : TURN);
  return r->broken;
}

/* So many operations wait by what the `fdinfo` of a ring says, from `fd` to its end; -1: not all of that could be read. It comes in parts, and a
 * line that begins in one may go on in the next. Never by stdio: this happens with `g_watch_lock`, and `fopen` waits for the lock of the list of all
 * streams, which a held task has that is in the middle of `fflush(NULL)`. */
static int32_t waits_listed(int fd) {
  char part[4096], line[9]; /* how that line begins, as much as is asked for */
  size_t at = 0;
  int32_t n = 0;
  ssize_t got;
  for (int in = 0; (got = read(fd, part, sizeof part)) > 0;)
    for (ssize_t i = 0; i < got; i++) {
      if (part[i] != '\n') {
        if (at < sizeof line) line[at] = part[i];
        at++;
        continue;
      }
      if (at > 5 && !memcmp(line, "  op=", 5)) n += in;
      else in = at == 9 && !memcmp(line, "PollList:", 9);
      at = 0;
    }
  return got ? -1 : n;
}
static int32_t ring_waits(const ring *r) {
  if (atomic_load(&g_refuse_uring) == 13) return 0;
  char path[48];
  snprintf(path, sizeof path, "/proc/thread-self/fdinfo/%d", r->fd);
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  int32_t n = waits_listed(fd);
  close(fd);
  return n;
}

/* Whether io_uring really works here: a container may allow the setup and refuse the rest. */
static int32_t uring_works(char *why, size_t cap, int *can_take) {
  static const uint8_t used[] = {IORING_OP_ACCEPT, IORING_OP_CONNECT, IORING_OP_RECV, IORING_OP_SEND, IORING_OP_READ,
                                 IORING_OP_WRITE, IORING_OP_FSYNC, IORING_OP_POLL_ADD, IORING_OP_ASYNC_CANCEL};
  if (can_take) *can_take = 0;
  ring r;
  int32_t e = ring_open(&r, 4, 8, OF_BATCH);
  if (e < 0) { snprintf(why, cap, "io_uring_setup: %s", strerror(-e)); return e; }
  union { struct io_uring_probe p; uint8_t room[sizeof(struct io_uring_probe) + 256 * sizeof(struct io_uring_probe_op)]; } pr;
  memset(&pr, 0, sizeof pr);
  if (syscall(__NR_io_uring_register, r.fd, IORING_REGISTER_PROBE, &pr, 256)) e = -errno;
  for (size_t k = 0; !e && k < sizeof used; k++)
    if (used[k] > pr.p.last_op || !(pr.p.ops[used[k]].flags & IO_URING_OP_SUPPORTED) ||
        (used[k] == IORING_OP_FSYNC && atomic_load(&g_refuse_uring) == 6))
      e = -EOPNOTSUPP;
  if (e < 0) snprintf(why, cap, "io_uring lacks an operation: %s", strerror(-e));
  int sv[2] = {-1, -1};
  char got = 0;
  if (!e) {
    int bad = socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv);
    if (bad && rings_give_way(errno)) bad = socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv);
    if (bad || write(sv[1], "x", 1) != 1) {
      e = -errno;
      snprintf(why, cap, "no sockets to try io_uring with: %s", strerror(-e));
    }
    if (bad) sv[0] = -1; /* the kernel may have written two there that it took back */
  }
  if (!e) {
    struct io_uring_sqe *q = ring_sqe(&r);
    q->opcode = IORING_OP_RECV;
    q->fd = sv[0];
    q->addr = (uint64_t)(uintptr_t)&got;
    q->len = 1;
    if (atomic_load(&g_refuse_uring) == 2) e = -EPERM;
    int64_t end = now_ns() + (atomic_load(&g_refuse_uring) == 7 ? -1 : 1000000000);
    while (!e && !ring_ready(&r)) {
      e = ring_enter(&r, 1, 100000000, IORING_ENTER_GETEVENTS);
      if (!e && !ring_ready(&r) && now_ns() > end) e = r.tail != r.sent ? -ENOMEM : -ETIMEDOUT; /* the answer may be there, and only this thread was late */
    }
    if (!e) { int32_t res = r.cqes[*r.cq_head & r.cq_mask].res; e = res < 0 ? res : res == 1 && got == 'x' ? 0 : -EIO; }
    if (e < 0) snprintf(why, cap, "io_uring_enter: %s", strerror(-e));
  }
  /* Takeover also requires `/proc/thread-self/fdinfo` to list waiting ops (`PollList:`, Linux 6.1.7+ with `/proc`). */
  if (!e && can_take && r.defer) {
    struct io_uring_sqe *pq = ring_sqe(&r);
    pq->opcode = IORING_OP_POLL_ADD;
    pq->fd = sv[0];
    pq->poll32_events = POLLIN;
    *can_take = !ring_enter(&r, 0, -1, 0) && ring_waits(&r) == 1;
  }
  ring_close(&r); /* before `got` goes away */
  if (sv[0] >= 0) { close(sv[0]); close(sv[1]); }
  return e;
}
#endif

/* ---- Batches: common, second half ---- */
static void start(batch *b, int32_t i) {
  op *o = &b->ops[i];
  if (o->canceled) { finish(b, i, CANCELED); return; }
  if (o->s && side_of(o->kind) >= 0 && is_closing(o->s)) { finish(b, i, CLOSED); return; }
  if (o->kind == PION_AIO_ACCEPT && b->io->mode != PION_AIO_FAKE && table_full()) { finish(b, i, -ENFILE); return; }
  o->state = RUN;
  switch (b->io->mode) {
    case PION_AIO_THREADS: if (!o->all || take(b, i)) to_pool(b, i); break;
    case PION_AIO_FAKE: break;
#ifdef _WIN32
    default: if (!o->all || take(b, i)) port_start(b, i);
#elif defined(__linux__)
    default: if (on_ring(b->io)) uring_start(b, i); else set_start(b, i);
#else
    default: set_start(b, i);
#endif
  }
  if (o->kind == PION_AIO_ACCEPT && o->state == RUN) b->unasked = TURN; /* a client may be there: the next wait asks */
}

/* The fake's turn: which pending operation ends next was written down by the test. */
static int fake_step(batch *b) {
  io_t *io = b->io;
  int32_t best = -1;
  int64_t best_rank = INT64_MAX, res = 0;
  mu_lock(&io->lock);
  for (int32_t i = 0; i < b->nslots; i++) {
    op *o = &b->ops[i];
    if (o->state != RUN) continue;
    if (o->all && !b->nfree_bufs && !is_closing(o->s)) { park(b, i); continue; }
    if (o->s && o->s->p && side_of(o->kind) >= 0 && !is_closing(o->s) && ((fobj *)o->s->p)->feeds &&
        ((fobj *)o->s->p)->feeds->kind == 2 && o->kind != PION_AIO_SEND)
      continue; /* hangs */
    int64_t rank = (int64_t)io->order_len + o->order;
    for (int32_t k = 0; k < io->order_len; k++)
      if (io->order[k] == o->order) { rank = k; break; }
    if (rank < best_rank) { best_rank = rank; best = i; }
  }
  if (best >= 0) {
    op *o = &b->ops[best];
    if (o->kind == PION_AIO_CONNECT) res = -ECONNREFUSED;
    else if (o->s && side_of(o->kind) >= 0 && is_closing(o->s)) res = CLOSED;
    else if (o->s)
      res = o->all ? fake_do(o->s->p, o->kind, buf_ptr(b, b->free_bufs[b->nfree_bufs - 1]), b->buf_size, 0)
                   : fake_do(o->s->p, o->kind, o->buf < 0 ? NULL : buf_ptr(b, o->buf) + o->from, o->len, o->at);
  }
  mu_unlock(&io->lock);
  if (best < 0) return 0;
  if (b->ops[best].heap >= 0) heap_remove(b, best);
  if (b->ops[best].all && res > 0) {
    b->ops[best].state = QUEUED;
    b->ops[best].resting = 1;
    add_piece(b, best, b->free_bufs[--b->nfree_bufs], (int32_t)res);
    return 1;
  }
  finish(b, best, res);
  return 1;
}

/* Whether a `BatchWaker` woke this batch since the last time that this said so. Only the flag is looked at: `wake_fd` also tells that the
 * pool is through with something, so it is emptied only where `take_over` comes next. What is left in it costs the next `wait` one round. */
static int take_wake(batch *b) {
  return atomic_load_explicit(&b->wake_flag, memory_order_relaxed) && atomic_exchange_explicit(&b->wake_flag, 0, memory_order_acq_rel);
}

/* Runs until something is finished, the time is over, the task (which may be NULL) was canceled or the Io closed.
 * `last`: while the batch is closed, when only its operations count. */
static int32_t batch_run(batch *b, task *t, int64_t deadline, int last) {
  io_t *io = b->io;
  if (b->left) return -EBADF;
  int waker = !last && atomic_load_explicit(&b->has_waker, memory_order_acquire);
  for (;;) {
    unpark(b, b->passed >= b->nparked); /* each is asked before that many others were handed out */
    start_waiting(b);
    if (io->mode != PION_AIO_FAKE && b->timers) {
      int64_t now = now_ns();
      while (b->timers && b->ops[b->heap[0]].at <= now) {
        int32_t i = b->heap[0];
        heap_remove(b, i);
        if (b->ops[i].kind == PION_AIO_TIMER) finish(b, i, 0);
#ifdef __linux__
        else if (b->ops[i].canceled) uring_cancel(b, i);
#endif
        else start(b, i); /* a send, see `attempt` */
      }
    }
    if (io->mode == PION_AIO_FAKE) {
      if (any_done(b) || (!b->pending && !waker && (last || !atomic_load(&io->closing)))) { if (waker) take_wake(b); return 0; }
      if (take_cancel(t)) return CANCELED;
      if (fake_step(b)) { if (waker) take_wake(b); return 0; }
      if (unpark(b, 1)) continue; /* before a wake is taken, as below */
      if (!last && atomic_load(&io->closing)) return CLOSED;
      if (waker && take_wake(b)) return 0;
      if (deadline != FOREVER && (b->pending || deadline == 0)) return 0;
      if (!last && !waker && b->nparked == b->pending) return PION_AIO_E_FULL; /* as below */
      mu_lock(&io->lock);
      /* A cancel, a wake or a close under the lock broadcasts; look once more before sleeping. */
      int wait = !(t && atomic_load(&t->cancel) == 1) &&
                 (last || (!atomic_load(&io->closing) && !atomic_load_explicit(&b->wake_flag, memory_order_acquire)));
      for (int32_t i = 0; wait && i < b->nslots; i++) wait = !((b->ops[i].state == RUN || b->ops[i].state == QUEUED) && b->ops[i].s && is_closing(b->ops[i].s));
      if (wait) {
        if (deadline == FOREVER) cv_wait(&io->cond, &io->lock);
        else {
          int64_t left = deadline - now_ns();
          if (left > 0) cv_wait_ns(&io->cond, &io->lock, left > INT64_C(86400) * 1000000000 ? INT64_C(86400) * 1000000000 : left);
        }
      }
      mu_unlock(&io->lock);
      if (!last && take_wake(b)) return 0;
      if (deadline != FOREVER && !b->pending && now_ns() >= deadline) return 0;
      continue;
    }
    int have = any_done(b);
    if (!have && !b->pending && !waker && (last || !atomic_load(&io->closing))) return 0;
    if (!have && take_cancel(t)) return CANCELED;
    if (!have && !last && atomic_load(&io->closing)) return CLOSED;
    if (!have && unpark(b, 1)) continue; /* before a wake is taken: whoever wakes often would keep out these, too */
    int woken = waker && take_wake(b); /* then the system is still asked once, or whoever wakes often keeps out all the rest */
    /* Nothing is under way but what is parked, and only the program can change that: without a waker it would wait for ever. */
    if (!have && !waker && !last && deadline == FOREVER && b->nparked == b->pending) return PION_AIO_E_FULL;
    if (!have && !b->pending && (woken || deadline == 0)) return 0;
    if (have && b->unasked < TURN) return 0; /* the system is asked less often than there is something */
    b->unasked = 0;
    int64_t until = have || woken ? 0 : deadline;
    int by_timer = 0;
    if (until && b->timers && b->ops[b->heap[0]].at < until) { until = b->ops[b->heap[0]].at; by_timer = 1; }
    int32_t e = 0;
#ifdef _WIN32
    e = port_step(b, t, until, last);
    take_over(b);
#else
    if (t && b->watched_task != t->self && !have) {
      int fd = wake_fd_of(t);
      if (fd < 0) return fd;
#ifdef __linux__
      if (on_ring(io)) b->nwatched += uring_poll(b, fd, POLLIN, UD_TASK);
#endif
      if (b->ep >= 0 && (e = set_task(b, fd))) return e;
      b->watched_task = t->self;
      if (take_cancel(t)) return CANCELED;
    }
#ifdef __linux__
    if (on_ring(io)) e = uring_step(b, until);
    else
#endif
    switch (io->mode) {
      case PION_AIO_THREADS: {
        if (have) break;
#ifdef FIBERS
        if (t_sched && until) { /* the thread has more to do than this batch, as in `set_step` */
          gap(48);
          int rung = drain(b->wake_fd);
          gap(43);
          take_over(b); /* what was over until now has said so */
          /* Others ring as well: a `BatchWaker`, a `shutdown`, the close of a connection. What for was asked above, so it is asked again. */
          if (!rung && !any_done(b)) e = fiber_until(b, until);
          break;
        }
#endif
        struct pollfd p[2] = {{.fd = b->wake_fd, .events = POLLIN}, {.fd = t ? wake_fd_of(t) : -1, .events = POLLIN}};
        if (poll_until(p, 2, until) < 0 && errno != EINTR) e = -errno;
        if (p[0].revents) drain(b->wake_fd);
        if (p[1].revents) drain_task();
        break;
      }
      default: e = set_step(b, until);
    }
    if (io->mode != PION_AIO_SINGLE && !on_ring(io)) take_over(b);
#endif
    if (e < 0 && !any_done(b)) return e;
    start_waiting(b);
    if (waker && take_wake(b)) woken = 1;
    if (any_done(b) || woken || (deadline != FOREVER && !by_timer && (deadline == 0 || now_ns() >= deadline))) return 0;
  }
}

static void cancel_op(batch *b, int32_t i) {
  op *o = &b->ops[i];
  io_t *io = b->io;
  if (o->state == DONE || o->state == FREE || (o->canceled && !b->left)) return;
  const int asked = o->canceled;
  o->canceled = 1;
  if (o->heap >= 0) {
    heap_remove(b, i);
    if (!asked) { finish(b, i, CANCELED); return; } /* else see `uring_cancel` */
  }
  int side = side_of(o->kind);
  if (o->all && o->state == QUEUED && watch_of(b, o->target)->head[0] == i && !b->left) return; /* `start` ends it */
  if (chain_of(b, o->kind) >= 0) { /* not started yet: out of the chain */
    watch *w = watch_of(b, o->target);
    if (w->head[side] != i) {
      int32_t p = w->head[side];
      while (b->ops[p].next != i) p = b->ops[p].next;
      b->ops[p].next = o->next;
      if (w->tail[side] == i) w->tail[side] = p;
      finish(b, i, CANCELED);
      return;
    }
  }
  if (io->mode == PION_AIO_FAKE) { finish(b, i, CANCELED); return; }
#ifdef _WIN32
  if (o->flying) { CancelIoEx(handle_in(o), &o->ov); return; } /* its own completion ends it */
  if (io->mode != PION_AIO_THREADS && (side >= 0 || o->kind == PION_AIO_CONNECT)) return; /* waits to be started again */
#else
#ifdef __linux__
  if (on_ring(io)) {
    if (b->left) { op_fd_close(o); finish(b, i, CANCELED); return; }
    if (o->state == RUN || o->state == POLLING) uring_cancel(b, i);
    return; /* its own completion ends it; one that waits to be started again sees `canceled` */
  }
#endif
  if (io->mode != PION_AIO_THREADS && (side >= 0 || o->kind == PION_AIO_CONNECT)) {
    op_fd_close(o);
    finish(b, i, CANCELED);
    return;
  }
#endif
  mu_lock(&io->lock);
  op **at = &io->jobs, *prev = NULL;
  while (*at && *at != o) { prev = *at; at = &(*at)->job_next; }
  int queued = *at == o;
  if (queued) {
    *at = o->job_next;
    if (io->jobs_end == o) io->jobs_end = prev;
    pool_fewer(io);
  } else if (io->mode == PION_AIO_THREADS && !b->left) {
    atomic_store(&o->waiter.cancel, 1);
    poke(atomic_load(&o->waiter.wake_fd));
  }
  mu_unlock(&io->lock);
  if (b->left && o->state == RUN) wake_left(atomic_exchange(&o->waiter.wake_fd, -1)); /* whoever had it is not in the child of a `fork` */
  if (queued || b->left) finish(b, i, CANCELED);
}

static void batch_free_all(batch *b) {
#ifdef __linux__
  if (on_ring(b->io)) ring_close(&b->r);
#endif
#ifdef _WIN32
  if (b->mem) VirtualFree(b->mem, 0, MEM_RELEASE);
#else
  if (b->ep >= 0 && b->ep != b->wake_fd) close(b->ep);
  wake_free(b->wake_fd);
  if (b->mem) munmap(b->mem, b->mem_len);
#endif
#ifdef __linux__
  if (b->lent) munmap(b->lent, LENT * sizeof *b->lent);
#endif
  free(b->ops);
  free(b->in_use);
  free(b->buf_gen);
  free(b->free_bufs);
  free(b->heap);
  free(b->pieces);
  for (int k = 0; k < CHUNKS; k++) free(b->watches[k]);
  io_unref(b->io);
  free(b);
}

#ifndef _WIN32
/* In the child of a `fork`. What it was at stays until it is closed there. Its buffers are the parent's alone. */
static void batch_left(batch *b) {
  if (b->io->mode == PION_AIO_FAKE) return; /* nothing of that is the system's */
#ifdef __linux__
  if (on_ring(b->io)) ring_left(&b->r);
  if (b->ep >= 0) close(b->ep);
#endif
  wake_left(b->wake_fd);
  b->ep = b->wake_fd = -1;
  b->left = 1;
#ifdef __linux__
  if (b->apart) b->mem = NULL; /* the child has nothing there, or something else by now */
#endif
  atomic_fetch_sub(&b->io->nparked, b->nparked); /* nobody asks these any more */
  b->nparked = 0;
}
#endif

#ifndef _WIN32
/* Noted first, so that the child of a `fork` can tell what it still has of one that is just being closed (`things_forked`). One
 * right in between leaves it a descriptor that nobody there knows of: with the note behind it could close one that is somebody
 * else's by then. */
static void fd_close(slot *s) {
  int fd = s->fd, bell = atomic_exchange(&s->bell, -1);
  s->fd = -1;
  close(fd);
  wake_free(bell);
}
#endif
/* What is behind a handle, once nobody uses it. A fake object stays for the test to look at. */
static void thing_ends(slot *s) {
  free(s->first); /* nobody waits any more, but something may be left */
  if (s->fd < 0) return;
  if (atomic_load(&s->kind) == K_FILE) gap(38);
#ifdef _WIN32
  if (atomic_load(&s->kind) == K_FILE) CloseHandle(file_of(s->fd));
  else socket_end(s);
  wake_free(atomic_load(&s->bell));
#else
  fd_close(s);
#endif
}
static void behind_ends(int32_t kind, void *p) {
  if (kind == K_IO) io_unref(p);
  else if (kind == K_BATCH) batch_free_all(p);
  else {
    task *t = p;
    wake_free(atomic_load(&t->wake_fd));
    io_unref(t->io);
    free(t);
  }
}

#if defined(_WIN32) && defined(PION_AIO_TESTING)
/* `Sleep` goes on to a tick of the clock, up to 15.6 ms, and below a millisecond MinGW's `usleep` does not sleep at all. The tests
 * count the handles, but none that comes from here, since another thread may just be sleeping in one: that is what the `A` says. */
void pion_aio_test_pause(int64_t us) {
  HANDLE t = CreateWaitableTimerExA(NULL, NULL, 2 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
  LARGE_INTEGER due = {.QuadPart = -us * 10};
  if (!t) t = CreateWaitableTimerExA(NULL, NULL, 0, TIMER_ALL_ACCESS); /* before Windows 10 1803 */
  if (!t || !SetWaitableTimer(t, &due, 0, NULL, NULL, FALSE) || WaitForSingleObject(t, INFINITE)) abort();
  CloseHandle(t);
}
#endif

#ifdef FIBERS
#if defined(_WIN32) && defined(PION_AIO_TESTING)
#define pause_us(us) pion_aio_test_pause(us)
#elif defined(_WIN32)
#define pause_us(us) Sleep(((DWORD)(us) + 999) / 1000)
#else
#define pause_us(us) usleep((useconds_t)(us))
#endif
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_post_gap; /* so many us pass between a wake on the list and its signal */
void pion_aio_test_post_gap(int32_t us) { atomic_store(&g_post_gap, us); }
#define POST_GAP() (atomic_load(&g_post_gap) ? (void)pause_us(atomic_load(&g_post_gap)) : (void)0)
#else
#define POST_GAP() ((void)0)
#endif
#include "pion_aio_fiber.h"
#include "pion_aio_cores.h"
#include "pion_aio_waits.h"
#include "pion_aio_own.h"
#include "pion_aio_move.h"
#include "pion_aio_held.h"
#include "pion_aio_chan.h"
#else
static int slots_find(void) { return 0; }
#define PLAIN
#endif
#include "pion_aio_send.h"
#include "pion_aio_tasks.h"
#ifndef _WIN32
#include "pion_aio_fork.h"
#endif

#ifdef __linux__
/* For each `Io`, since what is allowed may change; but with hundreds of them in a second it is as when it worked last. */
static int32_t uring_tried(char *why, size_t cap, int *can_take) {
  hear_forks();
#ifdef FIBERS
  static _Atomic int32_t works; /* 0: no/untested, 1: works without `shown`, 2: works with `shown` (DEFER_TASKRUN) */
  if (!ring_to_try()) {
    int32_t w = atomic_load(&works);
    if (w) { if (can_take) *can_take = w == 2; return 0; }
  }
  int take = 0;
  int32_t e = uring_works(why, cap, &take);
  atomic_store(&works, e ? 0 : 1 + take);
  if (can_take) *can_take = take;
  return e;
#else
  if (can_take) *can_take = 0;
  return uring_works(why, cap, NULL);
#endif
}
#ifdef PION_AIO_TESTING
int32_t pion_aio_test_can_take(void);
int32_t pion_aio_test_can_take(void) {
  char why[80] = "";
  int can_take = 0;
  return uring_tried(why, sizeof why, &can_take) == 0 && can_take;
}
#endif
/* The ring of a batch, and what wakes it. */
static int32_t batch_ring(batch *b) {
  unsigned entries = b->nops < 4094 ? (unsigned)b->nops + 2 : 4096, completions = (unsigned)b->nslots + 8;
  int use = OF_BATCH;
#ifdef FIBERS
  if (t_sched || b->io->mode == PION_AIO_FIBERS) use = WATCHED;
  kept *x = ring_take(use, entries, completions);
  if (x) {
    b->r = x->r;
    b->wake_fd = x->wake_fd;
    free(x);
    return 0;
  }
#endif
  if ((b->wake_fd = wake_new()) < 0) return b->wake_fd;
  int32_t e = ring_open(&b->r, entries, completions, use);
  if (!e) uring_poll(b, b->wake_fd, POLLIN, UD_WAKE);
  return e;
}
#ifdef FIBERS
/* For the next batch of this thread. Nothing of this one is under way any more, but its ring may still wait for a cancel of its
 * tasks, and know its buffers. If one of the two cannot be taken back, the ring stays with the batch, and goes with it. */
static void batch_ring_keep(batch *b) {
  ring *r = &b->r;
  struct { uint64_t addr; uint32_t entries; uint16_t group, flags; uint64_t resv[3]; } reg = {0};
  if (answers_lost(r)) return; /* of none of its operations, but the next batch would be told */
  while (b->nwatched) { /* one by one: a second cancel would find the same wait as the first until that one is over */
    int32_t had = b->nwatched;
    struct io_uring_sqe *q = ring_sqe(r);
    if (!q) return;
    q->opcode = IORING_OP_ASYNC_CANCEL;
    q->addr = UD_TASK;
    q->user_data = UD_IGNORE;
    while (b->nwatched == had) {
      if (!ring_ready(r) && (ring_enter(r, 1, -1, IORING_ENTER_GETEVENTS) || r->tail != r->sent)) return; /* or it has no memory for that now */
      while (ring_ready(r)) uring_next(b);
    }
  }
  if (b->lent && syscall(__NR_io_uring_register, r->fd, UNREGISTER_PBUF_RING, &reg, 1)) return;
  ring_keep(r, b->wake_fd, 1);
  *r = (ring){.fd = -1};
  b->wake_fd = -1;
}
#endif
#endif

/* ---- Entry points: Io, tasks ---- */
static int64_t io_new(int32_t mode, int32_t no_ring, int32_t strict, int32_t tasks, int32_t cores, const char *reason, int32_t *order, int32_t order_len) {
  io_t *io = calloc(1, sizeof *io);
  if (!io) return -ENOMEM;
  hear_forks();
  atomic_store(&io->refs, 1);
  io->mode = mode;
  io->no_ring = no_ring;
  io->strict = strict;
#if defined(FIBERS) && defined(__linux__)
  if (on_ring(io)) atomic_fetch_add(&g_ring_ios, 1);
#endif
  io->max_tasks = tasks;
  if (cores > 1) io->hired = calloc((size_t)cores - 1, sizeof *io->hired); /* else it uses one */
  atomic_store(&io->cores, cores);
  atomic_store(&io->nidle, cores > 1 ? cores - 1 : 0);
  io->max_threads = mode == PION_AIO_THREADS ? tasks : tasks < 32 ? tasks : 32;
  io->order = order;
  io->order_len = order_len;
  snprintf(io->reason, sizeof io->reason, "%s", reason);
  mu_init(&io->lock);
  cv_init(&io->cond);
  cv_init(&io->work);
  cv_init(&io->minder);
  int64_t h = cores > 1 && !io->hired ? -ENOMEM : 0;
#ifdef _WIN32
  if (!h && (mode == PION_AIO_IOCP || mode == PION_AIO_SINGLE || mode == PION_AIO_FIBERS) && !(io->port = port_new())) h = last_error();
#endif
  if (!h) h = slot_new(K_IO, 0, -1, io, 1);
  if (h < 0) { io->order = NULL; io_unref(io); return h; }
  io->self = h;
#ifdef FIBERS
  if (mode == PION_AIO_FIBERS) hands_open();
#endif
  unpin(slot_at(h));
  return h;
}
/* What PION_AIO_TASKS says; "" when there is nothing. It may be anything, and goes into a log: so no more of it than this, and only
 * what can be printed. */
static void tasks_said(char said[40]) {
#ifdef _WIN32
  char is[200] = ""; /* `getenv` only knows there what was so when the program began */
  if (GetEnvironmentVariableA("PION_AIO_TASKS", is, sizeof is) >= sizeof is) memcpy(is, "...", 4); /* and this gives nothing of a longer one */
#else
  const char *is = getenv("PION_AIO_TASKS");
  if (!is) is = "";
#endif
  if (snprintf(said, 40, "%s", is) >= 40) memcpy(said + 36, "...", 4);
  for (; *said; said++) if (*said < ' ' || *said > '~') *said = '?';
}
/* Whether `Auto` is to take `Fibers`. Whoever runs a program says so, to try them or to get away from them at once, without a change
 * to it. So nobody but `Auto` asks, each time, and nothing that stands there lets `open` fail. What came of it goes into `why`;
 * `*unmet` when that is not what it says. */
static int fibers_said(char why[REASON], int *unmet) {
  char said[40];
  tasks_said(said);
  if (!*said) {
#if defined(HELD) && !defined(_WIN32)
    const char *lacks = backend_lacks(PION_AIO_FIBERS);
    if (!*lacks) lacks = takeover_lacks();
    if (!*lacks) return 1;
    snprintf(why, REASON, "%s", lacks);
#endif
    return 0;
  }
  int fibers = !strcmp(said, "fibers"), known = fibers || !strcmp(said, "threads");
  const char *lacks = fibers ? backend_lacks(PION_AIO_FIBERS) : "";
#ifdef HELD
  if (fibers && !*lacks) lacks = takeover_lacks();
#endif
  if (known) snprintf(why, REASON, "PION_AIO_TASKS=%s%s%s", said, *lacks ? ", but " : "", lacks);
  else snprintf(why, REASON, "PION_AIO_TASKS is \"%s\", neither `fibers` nor `threads`", said);
  *unmet = !known || *lacks;
  return fibers && !*lacks;
}
/* Few programs log what `Io::info` tells, and whoever set the variable would think that it did what it says. Once in a process,
 * since some open an `Io` for each thing they do. */
static atomic_flag g_unmet_said = ATOMIC_FLAG_INIT;
#ifdef PION_AIO_TESTING
void pion_aio_test_unmet_unsaid(void) { atomic_flag_clear(&g_unmet_said); }
#endif
static void say_unmet(const char *why, int32_t took) {
  if (atomic_flag_test_and_set(&g_unmet_said)) return;
  char line[REASON + 80];
  const char *name = took == PION_AIO_URING ? "Uring" : took == PION_AIO_EPOLL ? "Epoll" : took == PION_AIO_IOCP ? "Iocp" : "Kqueue";
  snprintf(line, sizeof line, "aio: %s. So `Auto` took `%s`, where each task has a thread\n", why, name);
  say(line);
}
int64_t pion_aio_open(int32_t backend, int32_t tasks, int32_t cores) {
  /* A task needs a handle. Slot zero and one for the Io itself are already spoken for. */
  if (tasks < 1 || tasks > SLOTS - 2 || cores < 0 || cores > 1024) return INVALID;
  if (!is_backend(backend)) return INVALID;
  if (*backend_lacks(backend)) return UNSUPPORTED;
  int32_t e, no_ring = 0, strict = 0;
  int unmet = 0, by_auto = backend == PION_AIO_AUTO;
  char why[REASON] = "";
  if (backend == PION_AIO_AUTO && fibers_said(why, &unmet)) backend = PION_AIO_FIBERS;
#ifdef __linux__
  if (backend == PION_AIO_AUTO || backend == PION_AIO_URING || backend == PION_AIO_FIBERS) {
    char no[80] = "";
    int can_take = 0;
    e = uring_tried(no, sizeof no, &can_take);
    if (e < 0 && backend == PION_AIO_URING) return e;
    no_ring = e < 0;
#ifdef HELD
    if (!no_ring && by_auto && backend == PION_AIO_FIBERS && !can_take) {
      no_ring = 2; /* its tasks alone: a batch never leaves its thread */
      snprintf(no, sizeof no, "io_uring cannot hand its ring over");
    }
#endif
    size_t n = strlen(why);
    if (no_ring) snprintf(why + n, sizeof why - n, "%s%s%s", n ? "; " : "", backend == PION_AIO_FIBERS ? "epoll, since " : "", no); /* that is no backend of its own */
    if (backend == PION_AIO_AUTO) backend = no_ring ? PION_AIO_EPOLL : PION_AIO_URING;
  }
#else
  if ((e = net_init())) return e;
#ifdef _WIN32
  if (backend == PION_AIO_AUTO) backend = PION_AIO_IOCP;
#else
  if (backend == PION_AIO_AUTO) backend = PION_AIO_KQUEUE;
#endif
#endif
#ifdef HELD
  strict = by_auto && backend == PION_AIO_FIBERS;
#endif
#ifdef FIBERS
  cores = backend != PION_AIO_FIBERS ? 1 : cores ? cores : usable_cores();
  cores += strict; /* whoever opens a group runs none of its tasks there, so one more is hired */
#else
  cores = 1;
#endif
  (void)by_auto;
  int64_t io = io_new(backend, no_ring, strict, tasks, cores, why, NULL, 0);
  if (unmet && io > 0) say_unmet(why, backend);
  return io;
}
int32_t pion_aio_why_not(int32_t backend, void *out, int32_t cap) {
  const char *says = is_backend(backend) ? backend_lacks(backend) : "it cannot be opened by its name";
#ifdef __linux__
  char why[96] = "";
  if (!*says && backend == PION_AIO_URING && uring_tried(why, sizeof why, NULL) < 0) says = why;
#endif
  int32_t n = (int32_t)strlen(says);
  if (n > cap) n = cap < 0 ? 0 : cap;
  memcpy(out, says, (size_t)n);
  return n;
}
int32_t pion_aio_backend(int64_t h) {
  slot *s = pin(h, K_IO);
  if (!s) return CLOSED;
  int32_t m = ((io_t *)s->p)->mode;
  unpin(s);
  return m;
}
int32_t pion_aio_reason(int64_t h, void *out, int32_t cap) {
  slot *s = pin(h, K_IO);
  if (!s) return 0;
  int32_t n = (int32_t)strlen(((io_t *)s->p)->reason);
  if (n > cap) n = cap < 0 ? 0 : cap;
  memcpy(out, ((io_t *)s->p)->reason, (size_t)n);
  unpin(s);
  return n;
}
/* `s` is closed, and may have a standing receive that is parked. */
static void tell_parked(slot *s) {
  slot *si = pin(atomic_load(&s->owner), K_IO);
  if (!si) return;
  io_t *io = si->p;
  if (atomic_load(&io->nparked)) {
    mu_lock(&io->lock);
    for (batch *b = io->batches; b; b = b->next) wake_batch(b);
    cv_all(&io->cond);
    mu_unlock(&io->lock);
  }
  unpin(si);
}
/* A thing is closed and no longer counted in one hold of the lock, so that `shutdown` neither misses one nor looks for one that
 * is gone. Its Io is still there: the `shutdown` of that would have closed it. */
static slot *pin_to_close(int64_t h) {
  const slot *o = slot_at(h);
  if (!o || !is_thing(atomic_load(&o->kind))) return pin_with(h, 0, CLOSING); /* a place that has another one by now has another generation */
  mu_lock(&g_table_lock);
  slot *s = pin_with(h, 0, CLOSING);
  if (s) atomic_fetch_sub(&slot_at(atomic_load(&s->owner))->has, 1);
  mu_unlock(&g_table_lock);
  return s;
}
static void close_handle(int64_t h) {
  slot *s = pin_to_close(h);
  if (!s) return;
  int32_t k = atomic_load(&s->kind);
  if (k == K_CONN) tell_parked(s);
#ifndef _WIN32
  int used = (k == K_CONN || k == K_LISTENER || k == K_UDP) && s->fd >= 0 && (atomic_load(&s->state) & PINS) > 1, held = 0;
#if defined(HELD) && defined(__linux__)
  held = (k == K_CONN || k == K_LISTENER) && s->fd >= 0 && atomic_load_explicit(&s->held_in_ring, memory_order_acquire) &&
         atomic_load_explicit(&g_rings_left, memory_order_acquire) > 0;
#endif
  if ((used || held) && !s->shared && !(k == K_LISTENER && AS_DEAF())) shutdown(s->fd, SHUT_RDWR);
  if (k == K_LISTENER || k == K_UDP || s->shared) poke(atomic_load(&s->bell)); /* it stays rung */
  if (used && s->shared) bell_out(s, g_child);
#else
  /* Who starts something after this sees the close itself. */
  if ((k == K_CONN || k == K_LISTENER || k == K_UDP) && s->fd >= 0 && (atomic_load(&s->state) & PINS) > 1) {
    CancelIoEx((HANDLE)sock_of(s->fd), NULL);
#ifdef FIBERS
    asks_end(s, 0);
#endif
  }
  if (k == K_CONN) poke(atomic_load(&s->bell));
#endif
  unpin(s);
}
/* It is over for everybody from here on. Of a file more is left: that whoever calls lets go of it (`unpin`), and then the system may take its time. */
static slot *ends_file(int64_t h, int64_t what) {
  BRIEF_CALL();
  const slot *w = what > 0 ? slot_at(what) : NULL;
  if (h <= 0 || !w) return NULL;
  /* Whoever got the slot since then has another generation, which `pin_to_close` sees. */
  int32_t k = atomic_load(&w->kind);
  if (!is_thing(k) || atomic_load(&w->owner) != h) return NULL;
  slot *file = k == K_FILE ? pin_to_close(what) : NULL;
  if (k != K_FILE) close_handle(what);
  slot *s = pin(h, K_IO); /* a fake wait sleeps on the Io's condition */
  if (!s) return file;
  io_t *io = s->p;
  if (io->mode == PION_AIO_FAKE) {
    mu_lock(&io->lock);
    cv_all(&io->cond);
    mu_unlock(&io->lock);
  }
  unpin(s);
  return file;
}
/* A file is let go of outside, as if the program itself had closed it: should that take long, another thread goes on with the others (`pion_aio_held.h`). This may be the middle of a
 * release (`let_go`), where no task may wait for a thread that does it (`in_release`). */
void pion_aio_close(int64_t h, int64_t what) {
  slot *file = ends_file(h, what);
  if (file) unpin(file);
}
/* ---- What Pion holds ----
 * A Conn, Listener or File is an object of Pion's with the handle in it, made here so that Pion calls `let_go` when the
 * last one who had it is gone: that closes the handle, if nobody did before. An operation of a batch has one count of it
 * (`pion_aio_batch_keep`) until its event was handed out, and every piece of a standing receive takes another. The counts
 * are Pion's: they are changed on a thread that Pion runs on, and never under a lock of this library. */
static void let_go(void *obj) {
  int64_t h;
  memcpy(&h, obj, sizeof h);
  pion_aio_close(atomic_load(&slot_at(h)->owner), h);
}
void pion_aio_own(int64_t h, void *out) {
  void *o = pion_alloc(sizeof h, 4, let_go); /* 4: a struct */
  memcpy(o, &h, sizeof h);
  memcpy(out, &o, sizeof o);
}
void pion_aio_give(int64_t obj, void *out) {
  void *o = (void *)(intptr_t)obj;
  memcpy(out, &o, sizeof o);
}
int32_t pion_aio_is_open(int64_t h) {
  slot *s = pin(h, 0);
  if (s) unpin(s);
  return s != NULL;
}
int32_t pion_aio_shutdown(int64_t h) {
  CALL(WAITS);
  slot *s = pin(h, K_IO);
  if (!s) return CLOSED;
  io_t *io = s->p;
  int own = task_in(h) != NULL || (t_holds && t_holds->io == io); /* the closure of a task that is over calls it */
#ifdef FIBERS
  const fiber *now = runs_inside(), *of = t_sched ? now : NULL; /* `of`: they may be this very thread's, so it waits as a task does */
  if (now && now->leaves && now->leaves->io == io) own = 1;
#endif
  if (own) { unpin(s); return PION_AIO_E_STUCK; }
  mu_lock(&io->lock);
  if (atomic_exchange(&io->closing, 1)) { /* another thread does it already */
    mu_unlock(&io->lock);
    unpin(s);
    return CLOSED;
  }
  for (group *g = io->groups; g; g = g->next) cancel_group_tasks(g);
  for (batch *b = io->batches; b; b = b->next) wake_batch(b);
  cv_all(&io->cond);
  cv_all(&io->work);
  cv_all(&io->minder);
  mu_unlock(&io->lock);
  mu_lock(&g_table_lock);
  s->over = 1; /* from here on nobody gets a new handle of this Io */
  int32_t first = SWEEP_FROM, used = g_used;
  mu_unlock(&g_table_lock);
  for (int32_t i = first; atomic_load(&s->has) > 0 && i < used; i++) { /* the table never shrinks, so nobody goes on for nothing */
    PASSED();
    const slot *o = slot_at(i);
    uint64_t v = atomic_load(&o->state); /* first: closing checks that the owner was of this generation */
    if (atomic_load(&o->owner) == h && !(v & CLOSING) && is_thing(atomic_load(&o->kind))) {
#ifdef PION_AIO_TESTING
      void (*f)(void) = atomic_exchange(&g_on_sweep, NULL);
      if (f) { hooked(1); f(); hooked(-1); }
#endif
      close_handle(handle_of(o, v));
    }
  }
  mu_lock(&io->lock);
  cv_all(&io->cond);
  while (io->active) {
#ifdef FIBERS
    if (of) {
      mu_unlock(&io->lock);
      fiber_rest();
      mu_lock(&io->lock);
      continue;
    }
#endif
    cv_wait(&io->cond, &io->lock);
  }
#ifdef FIBERS
  tray *full = io->full, *bare = io->bare; /* now, since a thread of the pool may have the Io for some time yet */
  io->full = io->bare = NULL;
#endif
  mu_unlock(&io->lock);
#ifdef FIBERS
  trays_free(full);
  trays_free(bare);
  seats_dismiss(io);
  if (io->mode == PION_AIO_FIBERS) hands_close();
#endif
  close_handle(h);
  unpin(s);
  return 0;
}

/* What blocks, or needs much stack. Where a task is a thread it runs right here. */
#ifdef FIBERS
/* 0: there are no tasks here, or no thread is to be had. Then it runs where it is, once this call is over: it may take long, and call this library. */
static AWAY int blocks_aside(void (*run)(void *), void *closure) {
  CALL(WAITS);
  return t_sched && fiber_outside(run, closure);
}
#endif
void pion_aio_blocking(void *run, const void *cell) {
  void *closure = *(void *const *)cell;
#ifdef FIBERS
  if (blocks_aside((void (*)(void *))(uintptr_t)run, closure)) return;
#endif
  ((void (*)(void *))(uintptr_t)run)(closure);
}
void pion_aio_stay(int32_t more) {
#ifdef FIBERS
  CALL(more > 0 ? BINDS : NO_WAIT);
  stays_add(more);
#else
  (void)more;
#endif
}
#ifdef FIBERS
/* This thread runs tasks of `g` from here on: all of them, or with `spare`, which is for `seat_take`, together with others. 0, or why it cannot. */
static int32_t group_enters(group *g, io_t *io, seat **spare) {
  int32_t e = io->hired && !(*spare = seat_new(io)) ? -ENOMEM : sched_enter(io->no_ring, 0);
  if (e) { seat_free(*spare); return e; }
  g->entered = 1;
#ifdef HELD
  if (!*spare) t_sched->tied++;
  if (t_sched->by) runs_inside()->inside++;
#endif
  if (*spare) soon_none(t_sched, io);
  return 0;
}
/* The first task that starts in a group from before a `fork`, in the child: nothing of what its thread had for that is left (`groups_forked`). */
static int32_t group_anew(group *g) {
  seat *spare = NULL;
  int32_t e = group_enters(g, g->io, &spare);
  if (e || !spare) return e;
  mu_lock(&g->io->lock);
  seat_take(g, spare);
  mu_unlock(&g->io->lock);
  watch_anew();
  return 0;
}
#endif
int32_t pion_aio_group_enter(int64_t h) {
  CALL(WAITS);
  slot *s = pin(h, K_IO);
  if (!s) return CLOSED;
  io_t *io = s->p;
  group *g = calloc(1, sizeof *g);
  if (!g) { unpin(s); return -ENOMEM; }
#ifdef FIBERS
  seat *spare = NULL, *own = io->hired && t_sched ? seat_in(t_sched, io) : NULL;
  if (own && own->hired) g->at = own; /* this thread is there for all of them anyway */
  else if (io->mode == PION_AIO_FIBERS && !io->strict) { /* else it has no part in them, see `group_home` */
    int32_t e = group_enters(g, io, &spare);
    if (e) { free(g); unpin(s); return e; }
  }
#endif
  io_ref(io);
  g->io = io;
  g->owner = task_in(h);
  g->below = t_group;
  t_group = g;
  gap(40);
  mu_lock(&io->lock);
  g->next = io->groups;
  if (g->next) g->next->prev = g;
  io->groups = g;
  if (g->owner) { g->outer = g->owner->open; g->owner->open = g; }
#ifdef FIBERS
  if (spare) seat_take(g, spare);
  else if (g->at) g->root = g->owner ? g->owner->in->root : g->at;
  tray_fetch(io, tray_of(g));
#endif
  /* A task that was told to stop does not start more. */
  g->canceled = atomic_load(&io->closing) || (g->owner && atomic_load(&g->owner->cancel) == 1);
  mu_unlock(&io->lock);
#ifdef FIBERS
  if (g->at) watch_anew();
#endif
  unpin(s);
  return 0;
}
#ifdef FIBERS
/* With the Io's lock. A task that told its result is still about to end at another thread, which takes it less than it would take
 * this one to sleep and to be woken. 1: they are all over. */
#define TAIL_NS 3000
static __attribute__((noinline)) int group_looks(const group *g) {
  if (!may_look_on(-1, 1)) return 0;
  mu_unlock(&g->io->lock);
  for (int64_t end = now_ns() + TAIL_NS; __atomic_load_n(&g->live, __ATOMIC_RELAXED) > 0 && now_ns() < end;)
    for (int i = 0; i < 8; i++) relax();
  mu_lock(&g->io->lock);
  return g->live <= 0;
}
#endif
static void group_wait(group *g) {
#ifdef FIBERS
  fiber *me = t_sched ? t_sched->cur : NULL; /* asked once: it may come back on another thread */
  while (g->live > 0 && me && g->io->mode == PION_AIO_FIBERS) {
    if (g->at && group_looks(g)) break;
    g->waiter = me;
    mu_unlock(&g->io->lock);
    fiber_park(atomic_load(&me->on));
    mu_lock(&g->io->lock);
  }
#endif
  if (g->live > 0) {
    g->waiting = 1;
    while (g->live > 0) cv_wait(&g->io->cond, &g->io->lock);
    g->waiting = 0;
  }
}
/* Only the group's own thread touches the list. `all`: waits until every thread is gone, not just its task. */
static void group_reap(group *g, int all) {
  for (worker **at = &g->workers, *w; (w = *at);) {
    if (!all && !atomic_load(&w->gone)) { at = &w->next; continue; }
    *at = w->next;
#ifdef _WIN32
    WaitForSingleObject(w->thread, INFINITE);
    CloseHandle(w->thread);
#else
    pthread_join(w->thread, NULL);
#endif
    free(w);
  }
}
#ifdef FIBERS
/* With the Io's lock, behind the wait of `group_ends`. */
static AWAY tray *group_leaves(const group *g) {
  tray *over = tray_leave(g->io, g->tray, NULL);
  if (!g->entered || t_sched->groups > 1) return over;
  over = tray_leave(g->io, t_sched->tray, over);
  t_sched->tray = NULL;
  return over;
}
#endif
static AWAY void group_ends(const group *g) { /* behind its wait, so it may be another thread than when that began */
  t_group = g->below;
#ifdef FIBERS
  if (!g->entered) return;
#ifdef HELD
  if (!g->at) t_sched->tied--;
  if (t_sched->by) runs_inside()->inside--;
#endif
  sched_exit();
#endif
}
void pion_aio_group_exit(void) {
  CALL(WAITS);
  group *g = t_group;
  if (!g) return;
  io_t *io = g->io;
  mu_lock(&io->lock);
  group_wait(g);
  if (g->prev) g->prev->next = g->next;
  else io->groups = g->next;
  if (g->next) g->next->prev = g->prev;
  if (g->owner) g->owner->open = g->outer;
#ifdef FIBERS
  int calls = g->at && !g->apart && seat_leave(g);
  tray *over = group_leaves(g);
#endif
  mu_unlock(&io->lock);
#ifdef FIBERS
  if (calls) {
    seat_call(io);
    HANDS(io, -1);
  }
  trays_free(over);
#endif
  group_reap(g, 1);
  group_ends(g);
  io_unref(io);
  free(g);
}
int32_t pion_aio_group_cancel(int64_t h) {
  CALL(WAITS);
  group *g = t_group;
  if (!g || g->io->self != h) return INVALID;
  mu_lock(&g->io->lock);
  cancel_group_tasks(g);
  cv_all(&g->io->cond);
  group_wait(g);
  g->canceled = atomic_load(&g->io->closing);
  mu_unlock(&g->io->lock);
  group_reap(g, 1);
  return 0;
}
/* What Pion knows as `Future::{ task, made, .. }`. Pion's own objects do not change once another thread may see them, and a
 * `Mutex` in each cost more than all the rest of a task: so this one is made here, and written once, before its task is
 * over, which whoever reads it has waited for. */
typedef struct future { int64_t task; void *made; int64_t rest[2]; } future;
static void future_drop(void *obj) {
  future *f = obj;
  if (f->made) pion_rc_dec(f->made);
}
static future *future_new(int64_t task, void **place, int shared) {
  future *f = pion_alloc_uninit(sizeof *f, 4, future_drop); /* 4: a struct */
  *f = (future){.task = task};
  /* The closure keeps place, including its count of f, through task_end. Where it may run with another thread's
   * counts, freeze f before handing it over. Always freeze the result since the Future may travel on its own. */
  if (shared) pion_rc_freeze(f);
  place[0] = f;
  return f;
}
/* A place for one more task in the innermost group of this thread, pinned `pins` times; `fib` runs it, or a thread. `used`: the slot that it had before, off the tray `mine`. When
 * there is no place `fib` is gone. */
static int64_t task_new(int64_t h, fiber *fib, slot *used, tray **mine, unsigned pins, task **out) {
  group *g = t_group;
  if (!g || g->io->self != h) return pion_aio_is_open(h) ? INVALID : CLOSED;
  io_t *io = g->io;
  if (io->mode == PION_AIO_SINGLE) return PION_AIO_E_NO_CONCURRENCY;
#ifdef FIBERS
  task *t = fib ? &record_of(fib)->t : malloc(sizeof *t);
#else
  (void)mine;
  task *t = malloc(sizeof *t);
#endif
  if (!t) return -ENOMEM;
  *t = (task){.io = io, .in = g, .fib = fib, .wake_fd = -1, .look = LOOKS_WITH};
#ifdef FIBERS
  if (fib) fiber_give(fib, t); /* before anybody can cancel it, and as all of this before the lock, for which others wait */
#endif
  mu_lock(&io->lock);
  int64_t r = atomic_load(&io->closing) ? CLOSED : io->live + io->placed >= io->max_tasks ? PION_AIO_E_NO_CONCURRENCY : 0;
#ifdef FIBERS
  if (!r && fib && !atomic_load_explicit(&fib->on, memory_order_relaxed)) /* others run it, and they are still there: the Io is not over */
    atomic_store_explicit(&fib->on, g->at->on, memory_order_relaxed);
#endif
  /* A slot that was a task's keeps this record and has kind K_TASK. Shutdown has to take io->lock before looking at
   * the tasks of this group, so no task can start behind it. */
  if (!r) r = used ? slot_publish(used, h, pins) : slot_new(K_TASK, h, -1, t, pins);
  if (r > 0) {
    t->self = r;
    if (!fib) io_ref(io); /* fibers use the group's reference until task_gone */
    io->live++;
    /* All the fibers of this group count as one in `live` and `active` until the last closure is gone (`local == 0`).
     * On one core without `g->at` only this thread touches `local`; with `g->at` an atomic counter avoids taking `io->lock`
     * on every task's `task_gone`. */
    int first = !fib;
    if (fib) {
      if (!g->at) {
        int32_t n = atomic_load_explicit(&g->local, memory_order_relaxed);
        atomic_store_explicit(&g->local, n + 1, memory_order_relaxed);
        first = !n;
      } else first = atomic_fetch_add_explicit(&g->local, 1, memory_order_relaxed) == 0;
    }
    if (first) {
      __atomic_store_n(&g->live, g->live + 1, __ATOMIC_RELAXED); /* `group_looks` */
      io->active++;
    }
    t->next = g->tasks;
    if (t->next) t->next->prev = t;
    g->tasks = t;
    if (g->canceled) atomic_store(&t->cancel, 1);
#ifdef FIBERS
    if (fib) tray_fetch(io, mine); /* for the next one */
#endif
  }
  mu_unlock(&io->lock);
  if (r > 0) *out = t;
  else if (!used) free(t); /* with its fiber */
#ifdef FIBERS
  else tray_put(*mine, used);
#endif
  return r;
}
#ifdef PION_AIO_TESTING
int64_t pion_aio_test_task(int64_t h);
int64_t pion_aio_test_task(int64_t h) { task *t; return task_new(h, NULL, NULL, NULL, 0, &t); } /* on whatever thread calls `pion_aio_task_begin` */
#endif
void pion_aio_task_begin(int64_t h) {
  slot *s = pin(h, K_TASK); /* until `pion_aio_task_end` */
  t_task = s ? s->p : NULL;
}
/* One less for which the group waits. */
static __attribute__((noinline)) void group_less(group *g) {
  io_t *io = g->io;
#ifdef FIBERS
  sched *told = NULL;
#endif
  mu_lock(&io->lock);
  io->active--;
  int32_t left = g->live - 1;
  __atomic_store_n(&g->live, left, __ATOMIC_RELAXED);
  if (!left) {
#ifdef FIBERS
    if (g->waiter) { told = fiber_waited(g->waiter); g->waiter = NULL; }
#endif
    if (g->waiting || !io->active) cv_all(&io->cond);
  }
  mu_unlock(&io->lock); /* that was the last of the group for this thread */
#ifdef FIBERS
  if (told) fiber_told(told);
#endif
}
/* With the Io's lock, but for the moment in which another thread is told. Whoever waits looks under the lock, so all that are on
 * the list are still there. */
static __attribute__((noinline)) void waits_over(task *t) {
  for (waiting *w; (w = t->waits);) {
    t->waits = w->next;
    w->over = 1;
#ifdef FIBERS
    if (w->f) {
      sched *told = fiber_waited(w->f);
      if (!told) continue;
      mu_unlock(&t->io->lock);
      fiber_told(told);
      mu_lock(&t->io->lock);
    } else
#endif
      cv_one(&w->cond);
  }
}
/* With its pin. `holds`: its closure is still there, and whoever runs it says when it is gone. */
#ifdef PION_AIO_TESTING
static void (*_Atomic g_on_over)(void); /* a task of `Fibers` has let go of its fiber, and is not over yet */
void pion_aio_test_on_over(void (*f)(void)) { atomic_store(&g_on_over, f); }
#endif
static void task_over(task *t, int holds) {
  io_t *io = t->io;
  slot *s = slot_at(t->self);
#ifdef FIBERS
  if (t->fib) {
    if (__builtin_expect(t->fib->checked, 0)) checked_off(t_sched, t->fib);
    t->fib->of = NULL;
    t->fib->leaves = t->in;
    busy_less(t->fib);
    if (!t->fib->waited) is_brief(io, 1);
  }
#endif
  if (!t->fib) io_ref(io); /* a thread's own reference goes with its handle */
  mu_lock(&io->lock);
  io->live--; /* there is room for another one, but the group waits for the closure */
#ifdef FIBERS
  int fib = t->fib != NULL;
  t->fib = NULL; /* who cancels may come as late as after the end of the group, which frees it */
  if (fib && t_sched) tray_lay(io, &t_sched->tray); /* that has to have room for this one: `record_left` */
#endif
  if (t->prev) t->prev->next = t->next;
  else t->in->tasks = t->next;
  if (t->next) t->next->prev = t->prev;
#ifdef PION_AIO_TESTING
  void (*f)(void) = atomic_load(&g_on_over);
  if (f) f();
#endif
  t->over = 1;
  if (t->waits) waits_over(t);
  mu_unlock(&io->lock);
#ifdef FIBERS
  if (fib) {
    atomic_fetch_or(&s->state, CLOSING); /* its pin goes with its closure, see `record_left` */
    return;
  }
#endif
  close_handle(t->self);
  group *g = t->in;
  unpin(s);
  if (!holds) group_less(g);
  io_unref(io);
}
#ifdef FIBERS
/* The fiber of a task that is over has let go of its closure, and so of all that the task held. */
QUICK void task_gone(group *g) {
  if (g->at) {
    if (atomic_fetch_sub_explicit(&g->local, 1, memory_order_acq_rel) == 1) group_less(g);
    return;
  }
  int32_t n = atomic_load_explicit(&g->local, memory_order_relaxed) - 1;
  atomic_store_explicit(&g->local, n, memory_order_relaxed);
  if (n) return;
  io_t *io = g->io;
  mu_lock(&io->lock);
  io->active--;
  if (!--g->live) {
    if (g->waiter) { fiber_resume(g->waiter); g->waiter = NULL; } /* it is at this thread as they all are, so nobody has to be told */
    if (g->waiting || !io->active) cv_all(&io->cond);
  }
  mu_unlock(&io->lock);
}
#endif
AWAY void pion_aio_task_end(void) {
  task *t = t_task;
  if (!t) return;
  BRIEF_CALL();
  t_task = NULL;
  future *f = t->is;
  if (f && (f->made = t->made[0])) { /* `task_over` lets others see it */
    pion_rc_freeze(f->made);
    pion_rc_inc(f->made);
  }
  task_over(t, t_holds != NULL);
}
void pion_aio_task_wait(int64_t h) {
  CALL(WAITS);
  slot *s = pin(h, K_TASK);
  if (!s) return; /* it is over */
  task *t = s->p;
  mu_lock(&t->io->lock);
  if (!t->over) {
    waiting w = {.next = t->waits};
    t->waits = &w;
#ifdef FIBERS
    if (t_sched) {
      fiber *me = w.f = t_sched->cur;
      while (!w.over) {
        mu_unlock(&t->io->lock);
        fiber_park(atomic_load(&me->on));
        mu_lock(&t->io->lock);
      }
    } else
#endif
    {
      cv_init(&w.cond);
      while (!w.over) cv_wait(&w.cond, &t->io->lock);
      cv_destroy(&w.cond);
    }
  }
  mu_unlock(&t->io->lock);
  unpin(s);
}
static void worker_run(worker *w) {
  pion_aio_task_begin(w->task);
  group *g = t_holds = t_task->in;
  w->run(w->closure);
  pion_aio_task_end();
  pion_rc_dec(w->closure); /* what it held is closed before the group, or `shutdown`, is back */
  t_holds = NULL;
  group_less(g); /* the group's own thread joins this one before it lets go of the two */
  atomic_store(&w->gone, 1);
}
#ifdef _WIN32
static unsigned __stdcall worker_main(void *w) { worker_run(w); return 0; }
#else
static void *worker_main(void *w) { worker_run(w); return NULL; }
#endif
int64_t pion_aio_task_start(int64_t h, void *run, void *closure, void *place, int32_t waits) {
  CALL_HERE();
  void **places = place;
  task *t;
#ifdef FIBERS
  if (t_group && t_group->io->self == h && t_group->io->mode == PION_AIO_FIBERS) { /* `record_left` takes the pin */
    int32_t e = t_group->at || t_group->entered ? 0 : t_group->io->strict ? group_home(t_group) : group_anew(t_group);
    if (e) return e;
    seat *v = t_group->at;
    int here = !v || (!t_group->apart && v->on == t_sched); /* else others run it, and this thread has no part in that */
    tray **mine = tray_of(t_group);
    slot *used;
    fiber *f = fiber_new(here ? t_sched : NULL, *mine, &used);
    if (!f) return -ENOMEM;
    if (!here) waits = 0;
    int64_t r = task_new(h, f, used, mine, 1, &t);
    if (r < 0) return r;
    if (places) {
      t->is = future_new(r, places, t->in->at != NULL || t_sched->as);
      t->made = places + 1;
    }
    /* From here the task cannot fail to start. It needs one reference through its last step. */
    pion_rc_inc(closure);
    away_ = (char)fiber_start(f, run, closure, waits);
    return r;
  }
#endif
  (void)waits;
  int64_t r = task_new(h, NULL, NULL, NULL, 1, &t);
  if (r < 0) return r;
  t->is = places ? future_new(r, places, 1) : NULL;
  t->made = places ? places + 1 : NULL;
  group *g = t->in;
  group_reap(g, 0);
  int32_t e = -ENOMEM;
  worker *w = calloc(1, sizeof *w);
  if (w) {
    w->task = r;
    w->run = (void (*)(void *))(uintptr_t)run;
    w->closure = closure;
    pion_enter_mt();
    pion_rc_freeze(w->closure); /* the counts of what it holds are now for all threads */
    pion_rc_inc(w->closure);
#ifdef PION_AIO_TESTING
    int32_t left = atomic_load(&g_threads_left);
    if (left > 0) atomic_store(&g_threads_left, left - 1);
    if (!left) e = -EAGAIN;
    else
#endif
    {
#ifdef _WIN32
      w->thread = (HANDLE)(uintptr_t)_beginthreadex(NULL, WORKER_STACK, worker_main, w, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
      e = w->thread ? 0 : -EAGAIN;
#else
      pthread_attr_t a;
      if (!(e = -pthread_attr_init(&a))) {
        if (!(e = -pthread_attr_setstacksize(&a, WORKER_STACK))) e = -pthread_create(&w->thread, &a, worker_main, w);
        pthread_attr_destroy(&a);
      }
#ifdef __APPLE__
      e = -linux_error(-e);
#endif
#endif
    }
    if (e) { pion_rc_dec(w->closure); free(w); }
    else { w->next = g->workers; g->workers = w; }
  }
  if (!e) { unpin(slot_at(r)); return r; }
  task_over(t, 0); /* takes this pin */
  return e;
}
int32_t pion_aio_start(int64_t h, void *run, void *closure) {
  int64_t r = pion_aio_task_start(h, run, closure, NULL, 0);
  return r < 0 ? (int32_t)r : 0;
}
void pion_aio_task_cancel(int64_t h) {
  BRIEF_CALL();
  slot *s = pin(h, K_TASK);
  if (!s) return; /* it has ended */
  task *t = s->p;
#ifdef FIBERS
  gap(2);
#endif
  mu_lock(&t->io->lock);
  cancel_task(t);
  cv_all(&t->io->cond);
  mu_unlock(&t->io->lock);
  unpin(s);
}
static task *task_in(int64_t io) { return t_task && t_task->io->self == io ? t_task : NULL; }

static AWAY int32_t may_go_on(int64_t h) { /* behind a turn of others, so it may be another thread by now */
  slot *s = pin(h, K_IO);
  int32_t r = !s ? CLOSED : take_cancel(task_in(h)) ? CANCELED : atomic_load(&((io_t *)s->p)->closing) ? CLOSED : 0;
  if (s) unpin(s);
  return r;
}
#ifdef FIBERS
/* Separate from `check_cores_away`: after `fiber_turn_spin()` the task may be on another thread or held (`t_sched == NULL`). */
static AWAY void check_after(void) {
  sched *s = t_sched;
  if (s && s->cur->checked & CHECK_TURN) s->cur->checked ^= CHECKED | CHECK_TURN;
}
static void check_cores_away(sched *s, seat *v) {
  fiber *me = s->cur;
  if (!(me->checked & CHECKED)) {
    me->checked |= CHECKED;
    seat_checks(v, 1);
  }
#ifdef __APPLE__
  if (s->r.nchanges > 0) sched_ask(s, 0);
#elif defined(_WIN32)
  if (s->r.nwants > 0) sched_ask(s, 0);
#elif defined(__linux__)
  /* Before Linux 6.1 the kernel does not show whether it has something to tell (`shown`): asking each time would be a system call for each check. */
  if (!RINGLESS(s) && (s->r.tail != s->r.sent || ring_ready(&s->r) || (s->r.shown && !ring_quiet(&s->r)))) sched_ask(s, 0);
#endif
  me->checked ^= CHECKED | CHECK_TURN;
  fiber_turn_spin();
  check_after();
}
#endif
static int32_t checks(int64_t h) {
#ifdef FIBERS
  sched *s = t_sched;
  if (s) {
#ifdef HELD
    if (is_bound(s)) { fiber_turn_spin(); return may_go_on(h); }
#endif
    task *t = task_in(h);
    if (s->seats && t && s->cur->of == t && atomic_load_explicit(&t->io->cores, memory_order_relaxed) > 1) {
      seat *v = seat_in(s, t->io);
      if (v) { check_cores_away(s, v); return may_go_on(h); }
    }
    fiber_turn_spin();
  }
#endif
  return may_go_on(h);
}
int32_t pion_aio_check(int64_t h) {
  CALL(BINDS);
  return checks(h);
}
#ifndef FIBERS
/* A `Channel` is the runtime's here, and a cancel does not end its waits: they last 50 ms at most until the next look. */
static int64_t chan_look(int64_t io) {
  int32_t r = pion_aio_check(io);
  return r ? r : 50;
}
int64_t pion_aio_chan_send(int64_t io, void *ch, int64_t v) { return (void)ch, (void)v, chan_look(io); }
int64_t pion_aio_chan_recv(int64_t io, void *ch, int64_t *out) { return (void)ch, (void)out, chan_look(io); }
#endif
static AWAY int32_t sleeps(int64_t h, int64_t ms);
int32_t pion_aio_sleep(int64_t h, int64_t ms) {
  CALL(WAITS);
#ifdef FIBERS
  /* It sleeps from now on: a turn for the others first would come on top of its time, and that takes as long as all who stand in
   * line do. Only a task that has not waited yet lets them go first. So those that were started with it begin too, all of them sleep
   * until about the same time, and the thread wakes up for them once. */
  if (t_sched && ms <= 0) fiber_turn_spin();
  else if (t_sched && t_sched->cur->of && !t_sched->cur->waited) fiber_turn_amid();
#endif
  return sleeps(h, ms);
}
static AWAY int32_t sleeps(int64_t h, int64_t ms) {
  int32_t r = may_go_on(h);
  if (r || ms <= 0) return r;
  slot *s = pin(h, K_IO);
  if (!s) return CLOSED;
  io_t *io = s->p;
  if (io->mode != PION_AIO_FAKE) {
    /* A thread that is no task has nothing to wake it when the Io closes: it looks now and then. */
    int64_t end = deadline_of(ms);
    task *t = task_in(h);
#ifdef FIBERS
    int fib = t && t_sched;
#else
#define fib 0
#define fiber_nap(...) 0
#endif
    do {
      int64_t slice = t ? FOREVER : now_ns() + 50000000;
      r = fib ? fiber_nap(io, t, end) : rest(io, t, end < slice ? end : slice);
    } while (r == TIMED_OUT && end != 0 && now_ns() < end);
    if (r == TIMED_OUT) r = 0;
  }
  unpin(s);
  return r;
}

/* ---- Entry points: direct calls ---- */
/* Pins what a direct call works on, and tells whether it is this Io's. */
static slot *target_of(int64_t io, int64_t h, int32_t kind) {
  slot *s = pin(h, kind);
  if (s && atomic_load(&s->owner) != io) { unpin(s); return NULL; }
  return s;
}
static io_t *fake_io(int64_t h, slot **s) {
  *s = pin(h, K_IO);
  if (*s && ((io_t *)(*s)->p)->mode == PION_AIO_FAKE) return (*s)->p;
  if (*s) unpin(*s);
  *s = NULL;
  return NULL;
}
/* Every direct call on a handle goes through here. */
static int64_t call(int64_t io, int64_t h, int32_t slot_kind, int32_t kind, uint8_t *p, int32_t len, int64_t at, int64_t ms) {
  slot *s = target_of(io, h, slot_kind);
  if (!s) return CLOSED;
  int64_t r = INVALID, deadline = deadline_of(ms);
  if ((kind != PION_AIO_ACCEPT && kind != PION_AIO_SYNC && len <= 0) || at < 0) goto out;
  if (s->p) {
    slot *si;
    io_t *f = fake_io(io, &si);
#ifdef FIBERS
    waits_among(); /* a fake waits as a thread does, whoever calls it */
#endif
    r = f ? fake_call(f, s, task_in(io), kind, p, len, at, deadline) : CLOSED;
    if (si) unpin(si);
    goto out;
  }
  task *t = task_in(io);
  if (slot_kind == K_FILE) {
    if (take_cancel(t)) { r = CANCELED; goto out; }
    if (kind != PION_AIO_SYNC && misaligned(s, NULL, len, at)) goto out;
    if (kind != PION_AIO_SYNC && s->direct) { r = by_pieces(kind, s, p, len, at); goto out; }
  }
  switch (kind) {
    case PION_AIO_ACCEPT: r = do_accept(s, t, deadline); break;
    case PION_AIO_RECV: r = do_recv(s, t, p, len, deadline); break;
    case PION_AIO_SEND: r = send_part(s, t, p, len, deadline); break;
    case PION_AIO_READ: r = do_read(s, p, len, at); break;
    case PION_AIO_WRITE: r = do_write(s, p, len, at); break;
    default: r = do_sync(s);
  }
out:
  unpin(s);
  return r;
}
int64_t pion_aio_accept(int64_t io, int64_t l, int64_t ms) {
  CALL(TRIES);
  return call(io, l, K_LISTENER, PION_AIO_ACCEPT, NULL, 0, 0, ms);
}
int32_t pion_aio_recv(int64_t io, int64_t c, void *p, int32_t len, int64_t ms) {
  CALL(TRIES);
  return (int32_t)call(io, c, K_CONN, PION_AIO_RECV, p, len, 0, ms);
}
int32_t pion_aio_send(int64_t io, int64_t c, const void *p, int32_t len, int64_t ms) {
  CALL(TRIES);
  return (int32_t)call(io, c, K_CONN, PION_AIO_SEND, (uint8_t *)(uintptr_t)p, len, 0, ms);
}
static int32_t try_send_call(int64_t io, int64_t h, const void *p, int32_t len) {
  slot *s = target_of(io, h, K_CONN);
  if (!s) return CLOSED;
  int32_t r = INVALID;
  if (len > 0) {
    if (s->p) {
      slot *si;
      io_t *f = fake_io(io, &si);
      r = f ? fake_try_send(f, s, p, len) : CLOSED;
      if (si) unpin(si);
    } else r = try_send_part(s, p, len);
  }
  unpin(s);
  return r;
}
int32_t pion_aio_try_send(int64_t io, int64_t c, const void *p, int32_t len) {
  CALL(NO_WAIT);
  int32_t r = try_send_call(io, c, p, len);
#ifdef FIBERS
  if (t_sched) fiber_turn_spin();
#endif
  return r;
}
int32_t pion_aio_read_at(int64_t io, int64_t f, int64_t at, void *p, int32_t len) {
  CALL(TRIES);
  return (int32_t)call(io, f, K_FILE, PION_AIO_READ, p, len, at, -1);
}
int32_t pion_aio_write_at(int64_t io, int64_t f, int64_t at, const void *p, int32_t len) {
  CALL(TRIES);
  return (int32_t)call(io, f, K_FILE, PION_AIO_WRITE, (uint8_t *)(uintptr_t)p, len, at, -1);
}
int32_t pion_aio_sync(int64_t io, int64_t f) {
  CALL(WAITS);
  return (int32_t)call(io, f, K_FILE, PION_AIO_SYNC, NULL, 0, 0, -1);
}

int64_t pion_aio_size(int64_t io, int64_t h) {
  slot *s = target_of(io, h, K_FILE);
  if (!s) return CLOSED;
  int64_t r = s->p ? pion_aio_fake_content(io, h, NULL, 0) : 0;
  if (!s->p) r = size_of(s);
  unpin(s);
  return r;
}
/* Whether there is a real Io behind `h`, or why not. */
static int32_t real_io(int64_t h) {
  slot *s = pin(h, K_IO);
  if (!s) return CLOSED;
  io_t *io = s->p;
  int32_t r = atomic_load(&io->closing) ? CLOSED : io->mode == PION_AIO_FAKE ? INVALID : 0;
  unpin(s);
  return r;
}
/* With SO_REUSEPORT macOS lets several listen on one port too, but then one of them gets all clients. Windows has no such thing. */
#ifdef __linux__
#define SPREADS_CLIENTS 1
#else
#define SPREADS_CLIENTS 0
#endif
int64_t pion_aio_listen(int64_t io, const void *host, int32_t len, int32_t port, int32_t share) {
  CALL(WAITS); /* a name */
  struct addrinfo *a;
  int32_t e = real_io(io);
  if (!e && share && !SPREADS_CLIENTS) e = UNSUPPORTED;
  if (!e) e = resolve(host, len, port, 1, &a);
  if (e) return e;
  slot *si = pin(io, K_IO);
  int six = 0, fd = si ? -EHOSTUNREACH : CLOSED;
#ifndef _WIN32
  int deaf = is_deaf(); /* that takes a descriptor for a moment, so not behind the one that may be the last */
#endif
  /* A name may have an address of a kind that this system does not use, before one that works. */
  for (const struct addrinfo *x = a; si && x && fd < 0; x = x->ai_next) {
    int32_t was = fd;
    six = x->ai_family == AF_INET6;
    fd = open_listener(si->p, x->ai_addr, x->ai_addrlen, share);
    if (fd < 0 && x != a) fd = was; /* the first one says why */
  }
  if (si) unpin(si);
  freeaddrinfo(a);
  if (fd < 0) return fd;
  int64_t h = slot_new(K_LISTENER, io, fd, NULL, 1);
  if (h < 0) { sock_close(fd); return h; }
  slot *s = slot_at(h);
  s->six = (uint8_t)six;
#ifndef _WIN32
  if (deaf) {
    atomic_store(&s->bell, e = wake_new()); /* nobody knows the handle yet but `shutdown`, and that ends it as well */
    if (e < 0) close_handle(h);
  }
#endif
  unpin(s);
  return e < 0 ? e : h;
}
int32_t pion_aio_port(int64_t io, int64_t l) {
  slot *s = target_of(io, l, K_LISTENER);
  if (!s) return CLOSED;
  struct sockaddr_storage a;
  socklen_t n = sizeof a;
  int32_t r = s->p || getsockname(SOCK(s->fd), (struct sockaddr *)&a, &n) ? 0
              : ntohs(a.ss_family == AF_INET6 ? ((struct sockaddr_in6 *)&a)->sin6_port : ((struct sockaddr_in *)&a)->sin_port);
  unpin(s);
  return r;
}
int64_t pion_aio_connect(int64_t io, const void *host, int32_t len, int32_t port, int64_t ms) {
  CALL(WAITS);
  struct addrinfo *all;
  task *t = task_in(io);
  int64_t deadline = deadline_of(ms), r = real_io(io);
  if (!r) r = resolve(host, len, port, 1, &all);
  if (r) return r;
  for (struct addrinfo *a = all; a; a = a->ai_next) {
    struct sockaddr_storage to = {0};
    memcpy(&to, a->ai_addr, a->ai_addrlen);
    r = do_connect(io, t, &to, a->ai_addrlen, deadline);
    if (r > 0 || r == CANCELED || r == TIMED_OUT || r == CLOSED) break;
  }
  freeaddrinfo(all);
  return r;
}

#include "pion_aio_path.h"
#include "pion_aio_udp.h"

/* ---- Entry points: batches ---- */
/* The batch, for the thread it belongs to; any other gets NULL. Pinned. */
static batch *batch_of(int64_t h, slot **s) {
  *s = pin(h, K_BATCH);
  if (!*s) return NULL;
  batch *b = (*s)->p;
#ifdef _WIN32
  if (b->thread == GetCurrentThreadId()) return b;
#else
  if (pthread_equal(b->thread, pthread_self())) return b;
#endif
  unpin(*s);
  return NULL;
}
int64_t pion_aio_batch_open(int64_t h, int32_t ops, int32_t buf_size) {
  CALL(BINDS);
  if (ops < 1 || ops > MAX_OPS || buf_size < 1 || (int64_t)ops * buf_size > INT64_C(1) << 40) return INVALID;
  slot *s = pin(h, K_IO);
  if (!s) return CLOSED;
  io_t *io = s->p;
  batch *b = calloc(1, sizeof *b);
  if (!b) { unpin(s); return -ENOMEM; }
  size_t n = (size_t)ops;
  io_ref(io);
  b->io = io;
#ifdef _WIN32
  b->thread = GetCurrentThreadId();
  cv_init(&b->cond);
#else
  b->thread = pthread_self();
#endif
  b->nops = b->nfree_bufs = ops;
  b->nslots = 2 * ops;
  b->buf_size = buf_size;
  b->done.first = b->came.first = b->parked.first = b->to_start.first = b->wake_fd = b->ep = -1;
  b->ops = calloc(2 * n, sizeof *b->ops);
  b->in_use = calloc(n, 1);
  b->buf_gen = calloc(n, sizeof *b->buf_gen);
  b->free_bufs = calloc(n, sizeof *b->free_bufs);
  b->heap = calloc(2 * n, sizeof *b->heap);
  b->pieces = calloc(n, sizeof *b->pieces);
  /* Each on a sector, for files opened past the cache; below one sector none can be used there. */
  b->stride = buf_size < 512 ? (size_t)buf_size : ((size_t)buf_size + 511) & ~(size_t)511;
  b->mem_len = n * b->stride;
  int64_t e = b->ops && b->in_use && b->buf_gen && b->free_bufs && b->heap && b->pieces ? 0 : -ENOMEM;
#ifdef __linux__
  b->r.fd = -1;
#endif
#ifdef _WIN32
  b->mem = VirtualAlloc(NULL, b->mem_len, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  if (!b->mem) e = -ENOMEM;
#else
  /* What a direct read brings goes into the page that lay there when it began. If the child of a `fork` had that page too, the program would get another one
   * as soon as it writes there, be it into the next buffer: it would hear that all has come, and find what was there before (`open(2)`). So the child gets
   * none of them (`batch_left`), but for a fake batch, which is no file's. Small ones, or the first buffer takes 2 MiB where the system has large ones for
   * everybody. See `large_pages`. */
  b->apart = io->mode != PION_AIO_FAKE;
  if (!(b->mem = own_pages(b->mem_len, &b->apart))) e = -ENOMEM;
  if (!e && io->mode == PION_AIO_THREADS && (b->wake_fd = wake_new()) < 0) e = b->wake_fd;
  if (!e && !on_ring(io) && io->mode != PION_AIO_THREADS && io->mode != PION_AIO_FAKE) e = set_open(b);
#endif
#ifdef __linux__
  if (!e && on_ring(io)) e = batch_ring(b);
#endif
  if (!e) {
    for (int32_t i = 0; i < b->nslots; i++) {
      b->ops[i].next = i + 1 < b->nslots ? i + 1 : -1;
      b->ops[i].gen = 1;
      b->ops[i].heap = b->ops[i].fd = -1;
    }
    for (int32_t i = 0; i < ops; i++) {
      b->buf_gen[i] = 1;
      b->free_bufs[i] = ops - 1 - i;
    }
    mu_lock(&io->lock);
    e = atomic_load(&io->closing) ? CLOSED : slot_new(K_BATCH, h, -1, b, 0);
    if (e > 0) {
      b->self = e;
      b->listed = 1;
      b->next = io->batches;
      if (b->next) b->next->prev = b;
      io->batches = b;
#ifdef FIBERS
      if ((b->keeps = runs_inside())) stays_add(1); /* a batch is its thread's */
#endif
    }
    mu_unlock(&io->lock);
  }
  if (e < 0) batch_free_all(b);
  unpin(s);
  return e;
}

static int64_t buf_handle(batch *b, int32_t i) { return b->buf_gen[i] << BUF_BITS | i; }
/* The buffer that `h` names and the program holds, or -1. */
static int32_t held(batch *b, int64_t h) {
  int32_t i = (int32_t)(h & ((1 << BUF_BITS) - 1));
  return h > 0 && i < b->nops && h >> BUF_BITS == b->buf_gen[i] && b->in_use[i] == 1 ? i : -1;
}
int64_t pion_aio_batch_buf(int64_t h) {
  slot *s;
  batch *b = batch_of(h, &s);
  if (!b) return CLOSED;
  int64_t r = PION_AIO_E_FULL;
  if (b->nfree_bufs > 0) {
    int32_t i = b->free_bufs[--b->nfree_bufs];
    b->in_use[i] = 1;
    r = buf_handle(b, i);
  }
  unpin(s);
  return r;
}
void pion_aio_batch_free(int64_t h, int64_t buf) {
  slot *s;
  batch *b = batch_of(h, &s);
  if (!b) return;
  int32_t i = held(b, buf);
  if (i >= 0) buf_free(b, i);
  unpin(s);
}
static int32_t copy(int64_t h, int64_t buf, int32_t at, void *into, const void *data, int32_t len) {
  slot *s;
  batch *b = batch_of(h, &s);
  if (!b) return CLOSED;
  int32_t i = held(b, buf), r = i < 0 ? PION_AIO_E_STALE : at < 0 || len < 0 || at > b->buf_size - len ? INVALID : b->left ? -EBADF : 0;
  if (!r && len > 0) {
    uint8_t *p = buf_ptr(b, i) + at;
    if (into) memcpy(into, p, (size_t)len);
    else if (data) memcpy(p, data, (size_t)len);
  }
  unpin(s);
  return r;
}
int32_t pion_aio_batch_copy_in(int64_t h, int64_t buf, int32_t to, const void *data, int32_t len) {
  return copy(h, buf, to, NULL, data, len);
}
int32_t pion_aio_batch_copy_out(int64_t h, int64_t buf, int32_t from, void *into, int32_t len) {
  return copy(h, buf, from, into, NULL, len);
}

/* A threads batch runs each operation on a thread of its own, so it needs a place, as a task does. */
static int32_t take_place(io_t *io, op *o) {
  if (io->mode != PION_AIO_THREADS) return 0;
  mu_lock(&io->lock);
  int32_t r = io->live + io->placed < io->max_tasks ? 0 : PION_AIO_E_NO_CONCURRENCY;
  if (!r) { io->placed++; o->placed = 1; }
  mu_unlock(&io->lock);
  return r;
}
/* A standing receive is under way there, so nothing behind it could ever start. */
static int is_taken(const batch *b, int64_t target) {
  const watch *w = watch_of(b, target);
  return w && w->h == target && w->head[0] >= 0 && b->ops[w->tail[0]].all;
}
#ifdef __linux__
/* What goes past the cache goes straight between the disk and these pages, and the kernel takes hold of each of them: that is most of what a read of 64 KiB
 * costs the processor. Of large ones it needs one. For all else they are of no use, and take memory for what nobody uses (`pion_aio_batch_open`). And not
 * where the child of a `fork` has them too, with a kernel that then copies all 2 MiB. */
static void large_pages(batch *b) {
  b->large = 1;
  if (b->stride > 4096 && (b->apart || splits_large_pages())) madvise(b->mem, b->mem_len, MADV_HUGEPAGE);
}
#endif
static int64_t submit(batch *b, int32_t kind, int64_t target, int64_t buf, int32_t from, int32_t len, int64_t at, int64_t tag,
                      const void *addr, int32_t addr_len) {
  static const int32_t on[] = {0, K_LISTENER, 0, K_CONN, K_CONN, K_FILE, K_FILE, K_FILE, 0};
  io_t *io = b->io;
  (void)addr; /* the fake never connects */
  int all = kind == PION_AIO_RECV_ALL;
  if (all) kind = PION_AIO_RECV;
  int has_buf = !all && kind >= PION_AIO_RECV && kind <= PION_AIO_WRITE, side = side_of(kind);
  int32_t bi = has_buf ? held(b, buf) : -1;
  slot *s = NULL;
  int64_t r = 0;
  if (has_buf && bi < 0) return PION_AIO_E_STALE;
  if (has_buf && len == -1 && from >= 0) len = b->buf_size - from;
  if (kind < PION_AIO_ACCEPT || kind > PION_AIO_TIMER || at < 0) r = INVALID;
  else if (has_buf && (from < 0 || len <= 0 || from > b->buf_size - len)) r = INVALID;
  else if (atomic_load(&io->closing)) r = CLOSED;
  else if (b->left) r = -EBADF;
  else if (on[kind] && !(s = target_of(io->self, target, on[kind]))) r = CLOSED;
  else if (kind == PION_AIO_RECV && is_taken(b, target)) r = INVALID;
  else if (chain_of(b, kind) >= 0 && !watch_room(b, target)) r = -ENOMEM;
  else if (!has_buf && b->nplain == b->nops) r = PION_AIO_E_FULL;
  else if (has_buf && side < 0 && !s->p && misaligned(s, buf_ptr(b, bi) + from, len, at)) r = INVALID;
  int32_t i = b->free_op;
  op *o = &b->ops[i < 0 ? 0 : i]; /* there is one, unless `r` says so already */
  if (!r && kind != PION_AIO_TIMER) r = take_place(io, o);
  if (r) {
    if (bi >= 0) buf_free(b, bi);
    if (s) unpin(s);
    return r;
  }
#ifdef __linux__
  if (has_buf && side < 0 && s->direct && !b->large) large_pages(b);
#endif
  b->free_op = o->next;
  b->nplain += !has_buf;
  b->nall += all;
  o->kind = kind;
  o->all = all;
  o->resting = o->single = 0;
#ifdef _WIN32
  o->again = 0;
#endif
  o->pause = 1;
  o->state = QUEUED;
  o->buf = bi;
  o->from = from;
  o->len = len;
  o->done = o->canceled = o->res = 0;
  o->fd = o->next = -1;
  o->target = target;
  o->made = 0;
  o->at = at;
  o->tag = tag;
  o->s = s;
  o->obj = NULL;
  o->b = b;
  if (addr_len) {
    memcpy(&o->addr, addr, (size_t)addr_len);
    o->addr_len = (socklen_t)addr_len;
  }
  if (bi >= 0) { b->in_use[bi] = 2; b->buf_gen[bi]++; }
  if (kind == PION_AIO_WRITE) fills(s, at, len);
  if (io->mode == PION_AIO_FAKE) {
    mu_lock(&io->lock);
    o->order = io->submitted++;
    mu_unlock(&io->lock);
  }
  b->pending++;
  r = o->gen << BUF_BITS | i;
  if (kind == PION_AIO_TIMER) {
    o->state = RUN;
    o->at = at > INT64_MAX / 4000000 ? FOREVER : io->mode == PION_AIO_FAKE ? at : now_ns() + at * 1000000;
    heap_add(b, i);
    return r;
  }
  if (chain_of(b, kind) >= 0) {
    watch *w = watch_of(b, target);
    if (w->h != target) *w = (watch){.h = target, .head = {-1, -1}};
    if (w->head[side] >= 0) { /* one like it is under way on this socket: after that one */
      b->ops[w->tail[side]].next = i;
      w->tail[side] = i;
      return r;
    }
    w->head[side] = w->tail[side] = i;
  }
  start(b, i);
  return r;
}
int64_t pion_aio_batch_submit(int64_t h, int32_t kind, int64_t target, int64_t buf, int32_t from, int32_t len, int64_t at, int64_t tag) {
  CALL(NO_WAIT);
  slot *s;
  batch *b = batch_of(h, &s);
  if (!b) return CLOSED;
  int64_t r = kind == PION_AIO_CONNECT ? INVALID : submit(b, kind, target, buf, from, len, at, tag, NULL, 0);
  unpin(s);
  return r;
}
void pion_aio_batch_keep(int64_t h, int64_t id, void *place) {
  CALL(NO_WAIT);
  slot *s;
  batch *b = batch_of(h, &s);
  if (!b) return;
  int32_t i = (int32_t)(id & ((1 << BUF_BITS) - 1));
  if (id > 0 && i < b->nslots && b->ops[i].gen == id >> BUF_BITS && !b->ops[i].obj) {
    memcpy(&b->ops[i].obj, place, sizeof(void *));
    memset(place, 0, sizeof(void *));
  }
  unpin(s);
}
int64_t pion_aio_batch_connect(int64_t h, const void *host, int32_t len, int32_t port, int64_t tag) {
  CALL(NO_WAIT);
  slot *s;
  batch *b = batch_of(h, &s);
  if (!b) return CLOSED;
  int64_t r;
  struct addrinfo *a;
  r = resolve(host, len, port, 0, &a);
  if (!r) {
    r = submit(b, PION_AIO_CONNECT, 0, 0, 0, 0, 0, tag, a->ai_addr, (int32_t)a->ai_addrlen);
    freeaddrinfo(a);
  }
  unpin(s);
  return r;
}
void pion_aio_batch_cancel(int64_t h, int64_t id) {
  CALL(NO_WAIT);
  slot *s;
  batch *b = batch_of(h, &s);
  if (!b) return;
  int32_t i = (int32_t)(id & ((1 << BUF_BITS) - 1));
  if (id > 0 && i < b->nslots && b->ops[i].gen == id >> BUF_BITS) cancel_op(b, i);
  unpin(s);
}
/* Takes one finished operation out; its slot is free afterwards. Accepts go first, by turns with the rest: behind
 * everything the clients already here have ended, new ones would wait for seconds while a crowd arrives. */
static void hand_out(batch *b, pion_aio_done *d) {
  list *l = b->came.first >= 0 && (!b->came_last || b->done.first < 0) ? &b->came : &b->done;
  int32_t i = l->first;
  b->came_last = l == &b->came;
  if (b->passed < b->nparked) b->passed++;
  if (l == &b->done) {
    b->ndone--;
    if (b->owed > 0) b->owed--;
  }
  if (i >= b->nslots) {
    piece *p = &b->pieces[i -= b->nslots];
    op *of = &b->ops[p->op];
    l->first = p->next;
    b->npieces--;
    b->in_use[i] = 1;
    *d = (pion_aio_done){.kind = PION_AIO_RECV_ALL, .res = p->len, .target = of->target, .buf = buf_handle(b, i),
                         .op = of->gen << BUF_BITS | p->op, .tag = of->tag, .obj = (intptr_t)of->obj};
    if (of->obj) pion_rc_inc(of->obj);
    if (of->resting) { of->resting = 0; append(b, &b->to_start, p->op, 1); }
    return;
  }
  op *o = &b->ops[i];
  l->first = o->next;
  *d = (pion_aio_done){.kind = o->kind, .res = o->res, .target = o->target, .made = o->made,
                       .op = o->gen << BUF_BITS | i, .tag = o->tag, .at = o->at, .obj = (intptr_t)o->obj};
  if (o->buf >= 0) { b->in_use[o->buf] = 1; d->buf = buf_handle(b, o->buf); }
  else b->nplain--;
  o->state = FREE;
  o->gen++;
  o->next = b->free_op;
  b->free_op = i;
  b->pending--;
}
int32_t pion_aio_batch_wait(int64_t h, void *done, int32_t max, int64_t ms) {
  CALL(WAITS);
  slot *s;
  batch *b = batch_of(h, &s);
  if (!b) return CLOSED;
#ifdef FIBERS
  if (t_sched) fiber_turn(); /* one that always has something never waits */
#endif
  int32_t n = max < 1 ? INVALID : batch_run(b, task_in(b->io->self), deadline_of(ms), 0);
  if (n == 0) {
    if (max > TURN) max = TURN;
    while (n < max && any_done(b)) {
      pion_aio_done d;
      hand_out(b, &d);
      memcpy((uint8_t *)done + (size_t)n++ * sizeof d, &d, sizeof d);
    }
    if (b->unasked < TURN) b->unasked += n < 4 ? 4 : n; /* what the program does with one may take long */
  }
  unpin(s);
  return n;
}
void pion_aio_batch_waker(int64_t h) {
  CALL(NO_WAIT);
  slot *s;
  batch *b = batch_of(h, &s);
  if (!b) return;
  atomic_store_explicit(&b->has_waker, 1, memory_order_release);
  unpin(s);
}
/* May be called from any thread. Order: pin -> check b->left -> io->lock -> check b->listed/io->closing ->
 * set wake_flag -> wake_batch -> unlock -> unpin, so pion_aio_batch_close cannot recycle wake_fd
 * (batch_ring_keep) or close it while a concurrent wake writes to it. */
int32_t pion_aio_batch_wake(int64_t h) {
  CALL(NO_WAIT);
  slot *s = pin(h, K_BATCH);
  if (!s) return CLOSED;
  batch *b = s->p;
  io_t *io = b->io;
  if (b->left) { /* before the lock: in the child of a `fork` nobody lets go of it when another thread had it just then */
    unpin(s);
    return -EBADF;
  }
  mu_lock(&io->lock);
  if (!b->listed || atomic_load(&io->closing)) {
    mu_unlock(&io->lock);
    unpin(s);
    return CLOSED;
  }
  if (!atomic_exchange_explicit(&b->wake_flag, 1, memory_order_acq_rel)) wake_batch(b); /* else the signal of an earlier one still counts */
  mu_unlock(&io->lock);
  unpin(s);
  return 0;
}
/* ---- The close of a batch whose ring failed ----
 * `wait` asked that ring for nothing more, but the kernel goes on with what it has: a receive that nobody takes back gets what comes next on its
 * connection, for nobody. So the ring is asked once more, since mostly only one call failed: without memory the kernel took nothing for a while
 * (EIO, see `ring_sqe`), or it lost an answer and says so, but not whose (EBADR). What it never took is not under way, and all the rest is canceled. */
typedef struct { int32_t failed, lost, error; } ring_fate; /* so often the ring did, whether an answer will never come, and what `wait` said */
#ifdef __linux__
static void uring_again(batch *b, ring_fate *c) {
  ring *r = &b->r;
  if (!c->failed++) c->error = r->broken;
  c->lost |= r->broken == -EBADR;
  for (; r->tail != r->sent; r->tail--) {
    const int32_t i = (int32_t)r->sqes[(r->tail - 1) & r->sq_mask].user_data; /* see `name_of`; below 0 it is of no operation */
    if (i < 0) continue;
    op_fd_close(&b->ops[i]);
    finish(b, i, CANCELED);
  }
  r->broken = 0;
  for (int32_t i = 0; i < b->nslots; i++) {
    const op *o = &b->ops[i];
    if (!o->canceled || (o->state != RUN && o->state != POLLING)) continue; /* `cancel_op` has the others before it */
    if (o->heap >= 0) heap_remove(b, i);
    uring_cancel(b, i);
  }
}
/* It takes not even that, or an answer is lost and nothing more came for a second. Whatever the kernel may still be at is closed: nobody goes on with a
 * connection on which something may be missing. The ring goes with the batch, and then the kernel ends the rest in its own time. Until then it may
 * write into the buffers, so their place is nobody's any more. And it has the socket of a `connect`, so that is shut down as well: in a crowd it takes
 * the kernel more than a second, and after one TCP asks once more to be let in, when somebody else may be at that port. (Linux 5.15 only begins that
 * `connect` once more then, but ends it with the ring at once.) */
static void uring_gives_up(batch *b) {
  for (int32_t i = 0; i < b->nslots; i++)
    if (b->ops[i].state == RUN && b->ops[i].s) close_handle(b->ops[i].target);
  while (ring_ready(&b->r)) uring_next(b); /* a client that it let in before that would else stay open, with a descriptor that nobody knows */
  for (int32_t i = 0; i < b->nslots; i++) {
    op *o = &b->ops[i];
    if (o->state != RUN && o->state != POLLING) continue;
    if (o->state == RUN && (o->all || o->buf >= 0)) b->mem = NULL;
    if (o->fd >= 0) shutdown(o->fd, SHUT_RDWR);
    op_fd_close(o);
    finish(b, i, CANCELED);
  }
}
#endif
/* Until something of a batch that is being closed is over. 0: nobody will ever say so. */
static int closing_wait(batch *b, ring_fate *c) {
  const int32_t e = batch_run(b, NULL, c->lost ? now_ns() + INT64_C(1000000000) : FOREVER, 1);
#ifdef __linux__
  if (!any_done(b) && on_ring(b->io) && !b->left) {
    if (e < 0 && c->failed < 3) uring_again(b, c);
    else uring_gives_up(b);
    return 1;
  }
#endif
  return e >= 0;
}
/* Something came or went on a connection, or the system said once that it broke, and no event will tell of that. What has the error of the ring never got
 * to the kernel. */
static int goes_untold(const batch *b, const pion_aio_done *d, const ring_fate *c) {
  const int sends = d->kind == PION_AIO_SEND;
  if (!sends && d->kind != PION_AIO_RECV && d->kind != PION_AIO_RECV_ALL) return 0;
  return (d->res && d->res != CANCELED && d->res != c->error) || (sends && b->ops[d->op & ((1 << BUF_BITS) - 1)].done > 0);
}
void pion_aio_batch_close(int64_t h) {
  CALL(WAITS);
  slot *s;
  batch *b = batch_of(h, &s);
  if (!b) return;
  io_t *io = b->io;
  ring_fate c = {0};
#ifdef __linux__
  if (on_ring(io) && !b->left && b->r.broken) uring_again(b, &c);
#endif
  for (int32_t i = 0; i < b->nslots; i++) cancel_op(b, i);
  /* Until the kernel and the pool let go of every buffer; a file operation under way runs to its end. */
  while (b->pending > 0) {
    if (!any_done(b) && !closing_wait(b, &c)) break;
    while (any_done(b)) {
      pion_aio_done d;
      hand_out(b, &d);
      if (d.made) close_handle(d.made); /* nobody will ever hear of it */
      if (c.failed && goes_untold(b, &d, &c)) close_handle(d.target); /* else whoever closes did not wait for it */
      if (d.obj) pion_rc_dec((void *)(intptr_t)d.obj);
    }
  }
  mu_lock(&io->lock);
  b->listed = 0;
  if (b->prev) b->prev->next = b->next;
  else io->batches = b->next;
  if (b->next) b->next->prev = b->prev;
#ifndef _WIN32
  if (io->mode != PION_AIO_FAKE && b->pending == 0 && !b->left && b->wake_fd >= 0 && b->wake_fd != b->ep) drain(b->wake_fd);
#endif
  mu_unlock(&io->lock);
  close_handle(h); /* before its ring goes: from here on a `fork` leaves that alone (`things_forked`) */
#ifdef FIBERS
#ifdef __linux__
  if (on_ring(io) && b->pending == 0 && !c.failed) batch_ring_keep(b); /* one that failed may not even wait for wake-ups any more */
#endif
  if (b->keeps && b->keeps == runs_inside()) stays_add(-1);
#endif
  /* With something still under way the kernel may write into the buffers: this pin stays for ever, and them with it. */
  if (b->pending == 0) unpin(s);
}

/* ---- Entry points: fake ---- */
int64_t pion_aio_fake_open(const void *order, int32_t count, int32_t tasks) {
  if (count < 0 || tasks < 1) return INVALID;
  int32_t *copy_of = NULL;
  if (count > 0) {
    if (!(copy_of = malloc((size_t)count * sizeof *copy_of))) return -ENOMEM;
    memcpy(copy_of, order, (size_t)count * sizeof *copy_of);
  }
  int64_t h = io_new(PION_AIO_FAKE, 0, 0, tasks, 1, "", copy_of, count);
  if (h < 0) free(copy_of);
  return h;
}
static int64_t fake_new(int64_t h, int32_t slot_kind, int32_t send_limit, const void *data, int32_t len, int64_t bad_at) {
  slot *si;
  io_t *io = fake_io(h, &si);
  if (!io) return CLOSED;
  fobj *o = calloc(1, sizeof *o);
  int64_t r = o ? 0 : -ENOMEM;
  if (o) {
    o->end = &o->feeds;
    o->send_limit = send_limit;
    o->send_step = -1;
    o->bad_at = bad_at;
    if (len > 0 && !(r = fake_grow(o, len))) memcpy(o->data, data, (size_t)len);
    if (!r) r = slot_new(slot_kind, h, -1, o, 0);
  }
  if (r > 0) {
    o->self = r;
    mu_lock(&io->lock);
    o->next = io->fakes;
    io->fakes = o;
    mu_unlock(&io->lock);
  } else if (o) { free(o->data); free(o); }
  unpin(si);
  return r;
}
int64_t pion_aio_fake_conn(int64_t io, int32_t send_limit) { return fake_new(io, K_CONN, send_limit, NULL, 0, -1); }
int32_t pion_aio_fake_try_send_limit(int64_t h, int64_t c, int32_t limit) {
  slot *si;
  io_t *io = fake_io(h, &si);
  if (!io) return CLOSED;
  mu_lock(&io->lock);
  fobj *o = fake_of(io, c);
  int32_t r = o ? (o->send_step = limit, 0) : CLOSED;
  mu_unlock(&io->lock);
  unpin(si);
  return r;
}
int64_t pion_aio_fake_listener(int64_t io) { return fake_new(io, K_LISTENER, -1, NULL, 0, -1); }
int64_t pion_aio_fake_file(int64_t io, const void *data, int32_t len, int64_t bad_at) {
  return fake_new(io, K_FILE, -1, data, len, bad_at);
}
static int32_t feed_add(int64_t h, int64_t to, int32_t kind, int64_t conn, const void *data, int32_t len, int32_t err) {
  if (len < 0 || (kind == 0 && !conn && len == 0)) return INVALID;
  slot *si;
  io_t *io = fake_io(h, &si);
  if (!io) return CLOSED;
  feed *f = malloc(sizeof *f + (size_t)len);
  int32_t r = f ? 0 : -ENOMEM;
  if (f) {
    *f = (feed){.kind = kind, .conn = conn, .len = len, .err = err};
    if (len > 0) memcpy(f->data, data, (size_t)len);
    mu_lock(&io->lock);
    fobj *o = fake_of(io, to);
    if (o) { *o->end = f; o->end = &f->next; }
    else { free(f); r = CLOSED; }
    cv_all(&io->cond);
    mu_unlock(&io->lock);
  }
  unpin(si);
  return r;
}
int32_t pion_aio_fake_feed(int64_t io, int64_t c, int32_t kind, const void *data, int32_t len, int32_t err) {
  return feed_add(io, c, kind, 0, data, len, err);
}
int32_t pion_aio_fake_client(int64_t io, int64_t l, int64_t conn, int32_t err) {
  return feed_add(io, l, conn ? 0 : 1, conn, NULL, 0, err);
}
int32_t pion_aio_fake_content(int64_t h, int64_t what, void *out, int32_t cap) {
  slot *si;
  io_t *io = fake_io(h, &si);
  if (!io) return CLOSED;
  mu_lock(&io->lock);
  fobj *o = fake_of(io, what);
  int32_t n = o ? o->len : CLOSED;
  if (n > 0 && cap > 0 && out) memcpy(out, o->data, (size_t)(n < cap ? n : cap));
  mu_unlock(&io->lock);
  unpin(si);
  return n;
}

#ifdef PION_AIO_TESTING
#include "pion_aio_hooks.h"
#endif
