/* The same behaviour on every implementation, then what only one of them has. A wrong result aborts. */
#define _GNU_SOURCE
#ifdef _WIN32 /* Microsoft's headers warn of `getenv` and `fopen`, and of `unlink` for its name */
#define _CRT_SECURE_NO_WARNINGS
#define _CRT_NONSTDC_NO_WARNINGS
#endif
#include "pion_aio.h"
#ifdef _WIN32
#include "pion_aio_win.h" /* the same error numbers */
#include "pion_aio_win_threads.h" /* never MinGW's <pthread.h>, whose events the count of handles below would see */
#include <malloc.h>
#undef far /* as in `pion_aio_win_fibers.h` */
#undef near
#else
#include <pthread.h>
#endif
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <unistd.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#endif
#ifdef __linux__
#include <sys/mount.h> /* behind <linux/fs.h> that of Ubuntu 22.04 does not compile */
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/io_uring.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <semaphore.h>
#include <stddef.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#endif
#ifdef __APPLE__
#include <mach/mach.h>
#include <signal.h>
#include <sys/resource.h>
#include "pion_aio_mac.h"
#endif
#ifndef OWN_ERRNO
#define OWN_ERRNO errno
#endif
#include "pion_aio_sanitize.h"
/* As in `pion_aio.c`. */
#ifdef PION_AIO_NO_FIBERS
#elif ((defined(__linux__) || defined(__APPLE__)) && (defined(__x86_64__) || defined(__aarch64__))) || (defined(_WIN32) && defined(__x86_64__))
#define FIBERS 1
#endif
#ifndef FIBERS
#pragma GCC diagnostic ignored "-Wunused-function" /* what only the tests of `Fibers` use */
#endif

/* So many rounds, or so few with a sanitizer. The plain build has to meet a rare moment, so its rounds are many. A sanitizer tells of
 * what two threads share, or of memory that is gone, whenever a round comes by there at all, and takes several times as long for it. */
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define TIMES(all, some) (some)
#else
#define TIMES(all, some) (all)
#endif
/* What a build goes through once it does not go through again in the same way. With io_uring the plain build and AddressSanitizer take
 * each test. Then before one that would show nothing else
 * - `if (!TSAN)`: a single thread does all of it, so there is nothing for ThreadSanitizer to compare, and each switch between two tasks
 *   takes twenty times as long there;
 * - `if (!g_again)`: tasks do it among themselves, however their thread asks the kernel, and here that is an epoll set where there is
 *   io_uring too. On macOS AddressSanitizer only has what is made for that system: Linux runs the rest of the same C with it;
 * - `if (!LINUX_HAS_IT)`: it is the same C on every system, and says who goes on, when and how often. Neither sanitizer finds anything
 *   there on a Mac that it did not find on Linux;
 * - `if (BY_THREADS)`: a thread does it with calls of its own, with a task or without. None of these asks its `Io` of what kind it is, as
 *   a batch does and a task of `Fibers`. On Windows a socket belongs to the port of its `Io`, so there each kind has it. */
#ifdef __SANITIZE_THREAD__
#define TSAN 1
#else
#define TSAN 0
#endif
#ifdef __linux__
static int g_again;
#elif defined(__APPLE__) && defined(__SANITIZE_ADDRESS__)
#define g_again 1
#else
#define g_again 0
#endif
#ifdef __APPLE__
#define ON_MAC 1
#else
#define ON_MAC 0
#endif
#define LINUX_HAS_IT (ON_MAC && TIMES(0, 1)) /* the very same C with the same sanitizer */
#ifdef _WIN32
#define BY_THREADS 1
#else
#define BY_THREADS (g_mode == (LINUX_HAS_IT ? PION_AIO_KQUEUE : PION_AIO_THREADS))
#endif
static const char *g_name = "";
static int32_t g_cores = 1; /* of `PION_AIO_FIBERS` */
/* Collect only the warning under test. Sanitizers and other threads still have stderr. */
_Thread_local FILE *pion_aio_test_log;
static _Noreturn void test_failed(void) {
  FILE *out = pion_aio_test_log;
  if (out) {
    char line[256];
    rewind(out);
    while (fgets(line, sizeof line, out)) fputs(line, stderr);
    fflush(stderr);
  }
  abort();
}
#ifdef __linux__
static int g_ringless; /* `PION_AIO_FIBERS` has an epoll set here, since io_uring is refused */
#else
#define g_ringless 0
#endif
#define pion_aio_open(backend, tasks) pion_aio_open(backend, tasks, g_cores)
#define pion_aio_listen(io, host, len, port) pion_aio_listen(io, host, len, port, 0) /* `test_share_port` has those that share */
#define CHECK(x) \
  do { \
    if (!(x)) { fprintf(stderr, "%s:%d [%s]: %s\n", __FILE__, __LINE__, g_name, #x); test_failed(); } \
  } while (0)
#define IS(got, want) \
  do { \
    long long g_ = (long long)(got), w_ = (long long)(want); \
    if (g_ != w_) { fprintf(stderr, "%s:%d [%s]: %s is %lld, not %lld (last refused: %s)\n", __FILE__, __LINE__, g_name, #got, g_, w_, pion_aio_test_why()); test_failed(); } \
  } while (0)
/* A handle, or it says which error came in its place. */
#define IS_OPEN(h) IS((h) > 0 ? 0 : (h) ? (h) : -1, 0)

#ifdef _WIN32
static void nap(int ms) {
  if (ms > 0) pion_aio_test_pause((int64_t)ms * 1000);
  else Sleep(0);
}
#define usleep(us) pion_aio_test_pause(us)
#else
static void nap(int ms) {
  struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
  nanosleep(&t, NULL);
}
#endif
#ifdef __linux__
static int since_linux(int major, int minor) { /* this kernel is as new, or newer */
  struct utsname u;
  int a, b;
  IS(uname(&u), 0);
  CHECK(sscanf(u.release, "%d.%d", &a, &b) == 2);
  return a > major || (a == major && b >= minor);
}
/* These tell a ring of all that came since it was last asked in the reverse order: so nobody can say there who waited longest. */
static int tells_backwards(void) { return since_linux(6, 0) && !since_linux(6, 5); }
/* And before this one a thread that has a ring is stopped in the middle of anything to receive what came for it: whoever looks for it at the socket finds nothing. */
static int takes_at_once(void) { return !since_linux(5, 19); }
#else
static int tells_backwards(void) { return 0; }
static int takes_at_once(void) { return 0; }
#endif

static int64_t now_us(void) {
#ifdef _WIN32
  return now_ns() / 1000;
#else
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
#endif
}
/* Waits for what another thread is about to do. It turns for 0.2 ms, so that both go on at the same moment, and then makes room
 * for the other one, but for less than that, so that it is back while that one turns. Whoever turns for longer has a core that the
 * other one waits for, once the machine has too much to do. A loop around `sched_yield` costs up to 10 ms a time on macOS then. */
static const char *_Atomic g_awaited; /* what this test waited for last, if that took a while */
#define UNTIL(what) for (int64_t since_ = now_us(); !(what);) if (now_us() - since_ > 200) { atomic_store(&g_awaited, #what); usleep(50); }

/* A random test that takes the same way in each run takes another one with SEED=.., for whoever looks for more by hand. */
static uint64_t seed_or(uint64_t own) {
  const char *said = getenv("SEED");
  return said ? strtoull(said, NULL, 10) : own;
}
/* What a test begins with that goes by chance. It says so, or nobody could do the same again: with SEED=.. it does. */
static unsigned by_chance(void) {
  unsigned x = (unsigned)seed_or((uint64_t)now_us()) | 1;
  fprintf(stderr, "[%s] by chance, SEED=%u\n", g_name, x);
  return x;
}

#define ASKED_ANEW __asm__ volatile("" ::: "memory") /* or the compiler takes the thread for one that stays the same */
/* Which thread this is: a number that no other one ever has. What `pthread_self` gives, the next one may have once this is over. */
static __attribute__((noinline)) int64_t this_thread(void) {
  static _Atomic int64_t g_threads;
  static _Thread_local int64_t t_nth;
  ASKED_ANEW;
  if (!t_nth) t_nth = ++g_threads;
  return t_nth;
}

/* Nothing here waits for ever: a test that hangs fails, and says which one it was. That goes by the seconds that this thread slept, for
 * `scripts/slow-machine.sh` has a clock of its own, by which `nap` goes, too. */
#ifdef _WIN32
#define A_SECOND() Sleep(1000)
#else
#define A_SECOND() sleep(1)
#endif
static _Atomic int g_seconds; /* so many are left to this test, 0: none has begun */
static const char *_Atomic g_test;
static void *watch_over(void *p) {
  for (;; A_SECOND())
    if (atomic_load(&g_seconds) && atomic_fetch_sub(&g_seconds, 1) == 1) {
      const char *what = atomic_load(&g_awaited);
      fprintf(stderr, "[%s] %s hangs%s%s\n", g_name, atomic_load(&g_test), what ? ", and waited last for " : "", what ? what : "");
      test_failed();
    }
  return p;
}
#ifdef _WIN32
/* A crash says nothing there by itself. */
static LONG WINAPI says_where(EXCEPTION_POINTERS *e) {
  const char *at = e->ExceptionRecord->ExceptionAddress, *of = (const char *)GetModuleHandleW(NULL);
  fprintf(stderr, "[%s] %s: exception %lx at %p, %llx in the program\n", g_name, atomic_load(&g_test), e->ExceptionRecord->ExceptionCode, (const void *)at, (long long)(at - of));
  return EXCEPTION_CONTINUE_SEARCH;
}
#endif
#if defined(__APPLE__) && !defined(__SANITIZE_THREAD__)
/* Nor on macOS: which calls it was in is only in a report of the system, which CI does not keep. And there is none at all of a child of a `fork` that stands still until its alarm ends it: that says where each of its
 * threads is. What a stack without room raises (`GUARD_HIT`) stays the library's. A thread whose stack is gone cannot run this: then the system says "Illegal instruction", and nothing else is said. */
#include <execinfo.h>
#include <sys/ucontext.h>
#ifdef __aarch64__
typedef arm_thread_state64_t its_regs;
enum { ITS_REGS = ARM_THREAD_STATE64, SO_MANY_REGS = ARM_THREAD_STATE64_COUNT };
#else
typedef x86_thread_state64_t its_regs;
enum { ITS_REGS = x86_THREAD_STATE64, SO_MANY_REGS = x86_THREAD_STATE64_COUNT };
#endif
static __attribute__((no_sanitize("address", "undefined"))) void says_calls(const its_regs *at) { /* `backtrace` does not follow the stack of a task */
  void *calls[64];
  int n = 0;
#ifdef __aarch64__
  uintptr_t frame = (uintptr_t)__darwin_arm_thread_state64_get_fp(*at);
  calls[n++] = (void *)__darwin_arm_thread_state64_get_pc(*at);
  calls[n++] = (void *)__darwin_arm_thread_state64_get_lr(*at);
#else
  uintptr_t frame = (uintptr_t)at->__rbp;
  calls[n++] = (void *)(uintptr_t)at->__rip;
#endif
  for (uintptr_t next; n < 64 && frame && !(frame % 16); frame = next) {
    next = *(uintptr_t *)frame;
    calls[n++] = ((void **)frame)[1];
    if (next <= frame || next - frame > 1 << 20) break;
  }
  backtrace_symbols_fd(calls, n, 2);
}
static void says_where(int sig, siginfo_t *what, void *context) {
  char line[600];
  const char *waits = atomic_load(&g_awaited);
  signal(sig, SIG_DFL); /* behind this it happens again, and ends the program as it always would */
  alarm(5);             /* and so does one that cannot even say this */
  int n = snprintf(line, sizeof line, "[%s] %s: signal %d at %p in process %d of %d%s%s\n", g_name, atomic_load(&g_test), sig, what->si_addr, (int)getpid(), (int)getppid(), waits ? ", which waited last for " : "", waits ? waits : "");
  if (write(2, line, n < (int)sizeof line ? (size_t)n : sizeof line - 1) < 0) {}
  says_calls(&((ucontext_t *)context)->uc_mcontext->__ss);
  if (sig != SIGALRM) return;
  thread_act_array_t all;
  mach_msg_type_number_t threads;
  if (task_threads(mach_task_self(), &all, &threads) != KERN_SUCCESS) threads = 0;
  for (mach_msg_type_number_t i = 0; i < threads; i++) {
    its_regs its;
    mach_msg_type_number_t size = SO_MANY_REGS;
    if (all[i] == pthread_mach_thread_np(pthread_self()) || thread_get_state(all[i], ITS_REGS, (thread_state_t)&its, &size) != KERN_SUCCESS) continue;
    if (write(2, "beside it:\n", 11) < 0) {}
    says_calls(&its);
  }
  raise(sig);
}
#endif
static void begins_now(const char *what) { /* the last one that a red program said the C suite repeats */
  if (getenv("SHOW")) fprintf(stderr, "%8lld ms [%s] %s\n", (long long)(now_us() / 1000 % 10000000), g_name, what);
}
static void test_begins(const char *test) {
  atomic_store(&g_test, test);
  atomic_store(&g_awaited, NULL);
  atomic_store(&g_seconds, 61);
  begins_now(test);
}
/* PION_AIO_TEST=test_fiber_mix, for whoever works on that one: only tests with this in their call, as it stands there, and all that they call. */
static int g_ran, g_within;
static int enters(const char *call) {
  const char *part = getenv("PION_AIO_TEST");
  if (part && !g_within && !strstr(call, part)) return 0;
  g_ran++;
  test_begins(call);
  return ++g_within;
}
#define RUN(test) (enters(#test) ? (void)((test), g_within--) : (void)0)
/* In any case: a row of tests, which have a `RUN` each, and what others count on. */
#define ALWAYS(test) (enters(#test) ? (void)((test), g_within--) : (test_begins(#test), (void)(test)))
/* A round that anything else on the machine can spoil is done again until one went as it should, however often: what the test looks
 * for spoils each of them, and `RUN` ends it then. So that it says why, too, a test tells here what kept them from it when that went
 * on for long. */
#define SAY_WHY(when, ...) do { if (when) { fprintf(stderr, "[%s] %s, for long now: ", g_name, atomic_load(&g_test)); fprintf(stderr, __VA_ARGS__); } } while (0)

/* Pion's own, which a program has from its runtime. Closures here are plain memory; what is held is counted. */
static _Atomic int g_held;
typedef struct made { struct made *next; void (*drop)(void *); int refs; _Alignas(16) int64_t h; } made;
static made *g_made; /* what Pion has for a handle */
static pthread_mutex_t g_made_lock = PTHREAD_MUTEX_INITIALIZER;
void *pion_alloc(uint32_t size, uint16_t tag, void (*drop)(void *));
void pion_enter_mt(void);
void pion_rc_freeze(void *o);
void pion_rc_inc(void *o);
void pion_rc_dec(void *o);
static _Thread_local unsigned t_enters, t_freezes, t_at_freeze;
static _Thread_local void *t_frozen;
/* The runtime calls a drop function in the middle of what it does as the last count goes (`SPEC.md` of Pion, `pion_alloc`): so nothing is made in there, no other
 * task goes on at that thread, and its own goes to no other one (`pion_prof_stack_switch`). It may hold up its thread. */
static _Thread_local int32_t t_releases; /* so many this one is in the middle of */
static __attribute__((noinline)) void release_by(void (*f)(void *), void *o) { t_releases++; f(o); t_releases--; }
void pion_enter_mt(void) { CHECK(!t_releases); t_enters++; }
static void *_Atomic g_slowly; /* what is done with the counts of this closure takes long (`test_kept_first`) */
static _Atomic int g_appeared; /* its task has begun */
static void slowly(const void *o) {
  if (!o || atomic_load(&g_slowly) != o) return;
  for (int i = 0; i < 20 && !atomic_load(&g_appeared); i++) nap(1);
  IS(atomic_load(&g_appeared), 0);
}
static void *_Atomic g_unfrozen; /* a test waits for this one to be frozen: NULL once it is */
void pion_rc_freeze(void *o) {
  slowly(o);
  t_frozen = o;
  t_freezes++;
  t_at_freeze = t_enters;
  if (atomic_load_explicit(&g_unfrozen, memory_order_relaxed) == o) atomic_store(&g_unfrozen, NULL);
}
void *pion_alloc(uint32_t size, uint16_t tag, void (*drop)(void *)) { /* a handle, a `Future`, or a channel */
  made *m = calloc(1, sizeof *m + size);
  CHECK(!t_releases);
  CHECK(m && (tag == 8 || ((size == 8 || size == 32) && tag == 4)));
  *m = (made){.drop = drop, .refs = 1};
  pthread_mutex_lock(&g_made_lock);
  m->next = g_made;
  g_made = m;
  pthread_mutex_unlock(&g_made_lock);
  return &m->h;
}
static void count_by(void *o, int by) {
  made *m, **at = &g_made;
  int left = 1;
  pthread_mutex_lock(&g_made_lock);
  for (; (m = *at) && (void *)&m->h != o; at = &m->next) {}
  if (m && !(left = m->refs += by)) *at = m->next;
  if (!m) g_held += by;
  pthread_mutex_unlock(&g_made_lock);
  if (left) return;
  if (m->drop) release_by(m->drop, o);
  free(m);
}
void *pion_alloc_uninit(uint32_t size, uint16_t tag, void (*drop)(void *));
void *pion_alloc_uninit(uint32_t size, uint16_t tag, void (*drop)(void *)) { return memset(pion_alloc(size, tag, drop), 0xA5, size); }
void pion_rc_inc(void *o) { slowly(o); count_by(o, 1); }
static void (*_Atomic g_on_dec)(void *); /* letting go of something may take its time */
void pion_rc_dec(void *o) {
  void (*f)(void *) = atomic_load(&g_on_dec);
  if (f) release_by(f, o);
  count_by(o, -1);
}
/* `pion_chan_try_drain` fills an array of Pion's. One of numbers or objects, or, with a `stride` of 16, of flat structures. */
typedef struct { int64_t len, cap; int32_t objects, stride; void *data; } parray;
void pion_arr_push_owned(void *a, int64_t v), *pion_arr_push_flat_grow(void *a), pion_rc_inc_mask(void *o, uint64_t mask), pion_slab_idle(void);
void *pion_arr_push_flat_grow(void *p) {
  parray *a = p;
  a->cap = a->cap ? a->cap * 2 : 2;
  CHECK((a->data = realloc(a->data, (size_t)a->cap * (size_t)a->stride)));
  return (char *)a->data + (size_t)a->len * (size_t)a->stride;
}
void pion_arr_push_owned(void *p, int64_t v) {
  parray *a = p;
  if (a->len == a->cap) pion_arr_push_flat_grow(a);
  ((int64_t *)a->data)[a->len++] = v;
}
void pion_rc_inc_mask(void *o, uint64_t mask) {
  for (int i = 0; mask; i++, mask >>= 1)
    if (mask & 1) pion_rc_inc((void *)(uintptr_t)((int64_t *)o)[i]);
}
static _Atomic int g_slab_idle; /* a thread that is about to sleep gives back what it holds back */
_Noreturn void pion_panic(const char *why, const char *file, int32_t line);
_Noreturn void pion_panic(const char *why, const char *file, int32_t line) {
  fprintf(stderr, "panic: %s (%s:%d)\n", why, file, line);
  abort();
}
void pion_slab_idle(void) { atomic_fetch_add(&g_slab_idle, 1); }
static void *own(int64_t h) {
  void *o;
  CHECK(h > 0);
  pion_aio_own(h, &o);
  IS(*(int64_t *)o, h);
  return o;
}

/* ---- A task, as the Pion side starts one ---- */
typedef struct {
  pthread_t t;
  int64_t id, io, a, b;
  void (*f)(void *);
  int64_t got[4];
  _Atomic int step;
} job;
int64_t pion_aio_test_task(int64_t io);
static void *job_main(void *p) {
  job *j = p;
  pion_aio_task_begin(j->id);
  j->f(j);
  pion_aio_task_end();
  return NULL;
}
static void go(job *j, int64_t io, void (*f)(void *), int64_t a, int64_t b) {
  j->io = io;
  j->f = f;
  j->a = a;
  j->b = b;
  j->id = pion_aio_test_task(io);
  CHECK(j->id > 0);
  CHECK(!pthread_create(&j->t, NULL, job_main, j));
}
static void done_with(job *j) { CHECK(!pthread_join(j->t, NULL)); }

/* ---- Fake: portable ---- */
static pion_aio_done one(int64_t b) {
  pion_aio_done d[8];
  IS(pion_aio_batch_wait(b, d, 1, 10000), 1);
  return d[0];
}
static int64_t buf_of(int64_t b) {
  int64_t h = pion_aio_batch_buf(b);
  CHECK(h > 0);
  return h;
}
static void fake_reader(void *p) {
  job *j = p;
  char c[8];
  j->got[0] = pion_aio_recv(j->io, j->a, c, 8, -1);
  j->got[1] = pion_aio_recv(j->io, j->a, c, 8, 0);
}
static void fake_batch_reader(void *p) {
  job *j = p;
  int64_t b = pion_aio_batch_open(j->io, 2, 16);
  pion_aio_done d;
  CHECK(pion_aio_batch_submit(b, PION_AIO_RECV, j->a, buf_of(b), 0, -1, 0, 0) > 0);
  j->step = 1;
  j->got[0] = pion_aio_batch_wait(b, &d, 1, -1);
  pion_aio_batch_close(b);
}
/* Threads that open things while the Io is shut down: whatever they got is closed, and nothing comes later. */
typedef struct { int64_t io; int file; _Atomic int on; } opener;
static char g_path[300];
static void *open_things(void *p) {
  opener *o = p;
  /* On a busy machine they would else take every place of the table. The last ones stay open: `shutdown` has to find them. */
  int64_t kept[100] = {0}, h = 0;
  o->on++;
  for (int at = 0; h != PION_AIO_E_CLOSED; at = (at + 1) % 100) {
    if (kept[at] > 0) pion_aio_close(o->io, kept[at]);
    h = o->file ? pion_aio_open_file(o->io, g_path, (int32_t)strlen(g_path), 0, 0) : pion_aio_fake_conn(o->io, -1);
    CHECK(h > 0 || h == PION_AIO_E_CLOSED || h == -ENFILE || h == -EMFILE);
    kept[at] = h;
  }
  return NULL;
}
static void shutdown_against(int64_t io, int file) {
  opener o = {.io = io, .file = file};
  pthread_t t[3];
  int before = pion_aio_test_open_handles();
  for (int i = 0; i < 3; i++) CHECK(!pthread_create(&t[i], NULL, open_things, &o));
  while (o.on < 3) nap(0);
  IS(pion_aio_shutdown(io), 0);
  for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
  IS(pion_aio_test_open_handles(), before - 1); /* the Io's own */
}
/* The handle that `shutdown` is about to close goes, and its place is another Io's by then. Relaxed: nothing here may put the
 * two threads in an order that they do not have by themselves, or ThreadSanitizer sees no race. */
static struct { int64_t io, other, h, got; _Atomic int go, done; } g_reuse;
static void swept(void) {
  atomic_store_explicit(&g_reuse.go, 1, memory_order_relaxed);
  while (!atomic_load_explicit(&g_reuse.done, memory_order_relaxed)) {}
}
static void *reuse(void *p) {
  while (!atomic_load_explicit(&g_reuse.go, memory_order_relaxed)) {}
  pion_aio_close(g_reuse.io, g_reuse.h);
  g_reuse.got = pion_aio_fake_conn(g_reuse.other, -1);
  atomic_store_explicit(&g_reuse.done, 1, memory_order_relaxed);
  return p;
}
static void test_shutdown_reuse(void) {
  pthread_t t;
  g_reuse.io = pion_aio_fake_open(NULL, 0, 4);
  g_reuse.other = pion_aio_fake_open(NULL, 0, 4);
  CHECK((g_reuse.h = pion_aio_fake_conn(g_reuse.io, -1)) > 0);
  CHECK(!pthread_create(&t, NULL, reuse, NULL));
  pion_aio_test_on_sweep(swept);
  IS(pion_aio_shutdown(g_reuse.io), 0);
  pthread_join(t, NULL);
  IS(g_reuse.got & 0xfffff, g_reuse.h & 0xfffff); /* the same place */
  IS(pion_aio_is_open(g_reuse.got), 1);
  IS(pion_aio_shutdown(g_reuse.other), 0);
}
/* `shutdown` looks for what its Io has open and stops once all of that is closed, also when another thread closes some of it just
 * then: the table never shrinks, and with a million places it took 2 ms to go through all of it. */
enum { THINGS = 300 };
static struct { int64_t io, h[THINGS]; pthread_t t; int began; } g_closing; /* in the order of their places */
static int64_t place(int64_t h) { return h & 0xfffff; }
static int by_place(const void *a, const void *b) {
  int64_t x = place(*(const int64_t *)a), y = place(*(const int64_t *)b);
  return (x > y) - (x < y);
}
static void close_last(void) { pion_aio_close(g_closing.io, g_closing.h[THINGS - 1]); }
static void *close_all(void *p) {
  for (int i = THINGS - 1; i >= 0; i--) pion_aio_close(g_closing.io, g_closing.h[i]);
  return p;
}
static void others_close(void) { CHECK(!pthread_create(&g_closing.t, NULL, close_all, NULL)); g_closing.began = 1; }
static int64_t looks(int64_t other, int open, void (*meanwhile)(void)) { /* at so many places, with the last `open` of them open */
  int64_t *h = g_closing.h, behind, n;
  g_closing.io = pion_aio_fake_open(NULL, 0, 4);
  for (int i = 0; i < THINGS; i++) CHECK((h[i] = pion_aio_fake_conn(g_closing.io, -1)) > 0);
  qsort(h, THINGS, sizeof *h, by_place);
  int64_t b = pion_aio_batch_open(g_closing.io, 1, 4);
  CHECK(pion_aio_batch_submit(b, PION_AIO_RECV, h[0], buf_of(b), 0, -1, 0, 0) > 0); /* closed, it stays in use */
  do CHECK((behind = pion_aio_fake_conn(other, -1)) > 0); while (place(behind) < place(h[THINGS - 1]));
  for (int i = 0; i < THINGS - open; i++) pion_aio_close(g_closing.io, h[i]);
  pion_aio_test_on_sweep(meanwhile); /* as it found the first one */
  n = pion_aio_test_passed();
  IS(pion_aio_shutdown(g_closing.io), 0);
  n = pion_aio_test_passed() - n;
  if (g_closing.began) { pthread_join(g_closing.t, NULL); g_closing.began = 0; }
  for (int i = 0; i < THINGS; i++) IS(pion_aio_is_open(h[i]), 0);
  IS(pion_aio_is_open(behind), 1);
  pion_aio_batch_close(b);
  return n;
}
static void test_shutdown_looks(void) {
  int64_t other = pion_aio_fake_open(NULL, 0, 4), *h = g_closing.h;
  IS(looks(other, 0, NULL), 0);
  IS(looks(other, 2, NULL), place(h[THINGS - 1]));
  IS(looks(other, 2, close_last), place(h[THINGS - 2]));
  for (int round = 0; round < 100; round++) looks(other, THINGS, others_close); /* where it stops depends on who gets a turn */
  IS(pion_aio_shutdown(other), 0);
}
static void test_handles(void) {
  g_name = "handles";
  IS(pion_aio_is_open(60000), 0); /* a place never used, generation 0 */
  pion_aio_close(0, 60000);
  IS(pion_aio_is_open((INT64_C(1) << 20) + 1000000), 0); /* in a part of the table that was not made yet */
  pion_aio_close(1, (INT64_C(1) << 20) + 1000000);
  for (int i = 0; i < TIMES(30, 10); i++) shutdown_against(pion_aio_fake_open(NULL, 0, 4), 0);
  test_shutdown_reuse();
  test_shutdown_looks();
  /* The place of a closed one is used again: its old handle reaches nothing. */
  int64_t io = pion_aio_fake_open(NULL, 0, 4), a = pion_aio_fake_file(io, "old", 3, -1);
  char p[4];
  pion_aio_close(io, a);
  int64_t n = pion_aio_fake_file(io, "new", 3, -1), b = pion_aio_batch_open(io, 1, 4);
  IS(n & 0xfffff, a & 0xfffff);
  IS(pion_aio_read_at(io, a, 0, p, 3), PION_AIO_E_CLOSED);
  IS(pion_aio_batch_submit(b, PION_AIO_SYNC, a, 0, 0, 0, 0, 0), PION_AIO_E_CLOSED);
  pion_aio_close(io, a);
  IS(pion_aio_read_at(io, n, 0, p, 3), 3);
  CHECK(!memcmp(p, "new", 3));
  pion_aio_batch_close(b);
  /* Far out, where a sum of position and length does not fit. */
  a = pion_aio_fake_file(io, "abc", 3, INT64_MAX);
  IS(pion_aio_write_at(io, a, INT64_MAX - 1, "xy", 2), -EIO);
  IS(pion_aio_read_at(io, a, INT64_MAX - 1, p, 2), 0);
  IS(pion_aio_reason(io, p, -1), 0);
  IS(pion_aio_fake_content(io, a, p, -1), 3);
  /* The same answers on every system. */
  b = pion_aio_batch_open(io, 2, 1);
  IS(pion_aio_batch_connect(b, "localhost", 9, 1, 0), PION_AIO_E_INVALID);
  IS(pion_aio_batch_connect(b, "127.0.0.1", 9, 65536, 0), PION_AIO_E_INVALID);
  CHECK(pion_aio_batch_connect(b, "127.0.0.1", 9, 1, 0) > 0);
  IS(pion_aio_listen(io, "127.0.0.1", 9, 0), PION_AIO_E_INVALID);
  pion_aio_batch_close(b);
  IS(pion_aio_shutdown(io), 0);
}
/* The generations of a slot are used up one day. Its last handle is like any other, and after that one nobody ever gets the slot again: else they would begin anew, and
 * a handle from long ago would reach what is open there now. */
static void test_slot_used_up(void) {
  int handles = pion_aio_test_open_handles();
  int64_t io = pion_aio_fake_open(NULL, 0, 4), first = pion_aio_fake_file(io, "old", 3, -1);
  int32_t at = first & 0xfffff;
  char p[4];
  CHECK(io > 0 && first > 0);
  pion_aio_close(io, first);
  pion_aio_test_used_up(at, 1);
  int64_t last = pion_aio_fake_file(io, "new", 3, -1);
  IS(last, ((INT64_C(1) << 42) - 1) << 20 | at);
  IS(pion_aio_read_at(io, last, 0, p, 3), 3);
  CHECK(!memcmp(p, "new", 3));
  IS(pion_aio_read_at(io, first, 0, p, 3), PION_AIO_E_CLOSED);
  pion_aio_close(io, last);
  IS(pion_aio_read_at(io, last, 0, p, 3), PION_AIO_E_CLOSED);
  for (int i = 0; i < 2; i++) {
    int64_t next = pion_aio_fake_file(io, "abc", 3, -1);
    CHECK(next > 0 && (next & 0xfffff) != at);
  }
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_test_open_handles(), handles + 1); /* nobody has it, nor can */
  pion_aio_test_used_up(at, 0);
  IS(pion_aio_test_open_handles(), handles);
}
static void fake_try_cancel(void *p) {
  job *j = p;
  atomic_store(&j->step, 1);
  while (atomic_load(&j->step) == 1) nap(1);
  j->got[0] = pion_aio_try_send(j->io, j->a, "xy", 2);
  j->got[1] = pion_aio_check(j->io);
  j->got[2] = pion_aio_check(j->io);
}
static void test_fake(void) {
  g_name = "fake";
  int before = pion_aio_test_open_handles();
  int32_t order[] = {2, 0};
  int64_t io = pion_aio_fake_open(order, 2, 8), c = pion_aio_fake_conn(io, 5);
  char p[32];
  IS(pion_aio_backend(io), PION_AIO_FAKE);
  IS(pion_aio_fake_feed(io, c, 0, "hello", 5, 0), 0);
  IS(pion_aio_fake_feed(io, c, 1, NULL, 0, -ETIMEDOUT), 0);
  IS(pion_aio_fake_feed(io, c, 0, "x", 1, 0), 0);
  IS(pion_aio_recv(io, c, p, 3, -1), 3);
  IS(pion_aio_recv(io, c, p + 3, 9, -1), 2);
  CHECK(!memcmp(p, "hello", 5));
  IS(pion_aio_recv(io, c, p, 9, -1), -ETIMEDOUT);
  IS(pion_aio_recv(io, c, p, 9, -1), 1);
  IS(pion_aio_recv(io, c, p, 9, -1), 0);
  IS(pion_aio_send(io, c, "abc", 3, -1), 0);
  IS(pion_aio_send(io, c, "def", 3, -1), -ECONNRESET);
  pion_aio_close(io, c);
  CHECK(!pion_aio_is_open(c));
  IS(pion_aio_recv(io, c, p, 9, -1), PION_AIO_E_CLOSED);
  IS(pion_aio_try_send(io, c, "a", 1), PION_AIO_E_CLOSED);
  IS(pion_aio_fake_content(io, c, p, 32), 5); /* two of the second three went out before the loss */
  CHECK(!memcmp(p, "abcde", 5));

  /* try_send on Fake: full (0), partial, full, send_limit (Os(104)), Invalid, Closed, cancel kept. */
  int64_t tc0 = pion_aio_fake_conn(io, -1), tc3 = pion_aio_fake_conn(io, 5);
  IS(pion_aio_fake_try_send_limit(io, tc0, 0), 0);
  IS(pion_aio_fake_try_send_limit(io, tc3, 3), 0);
  IS(pion_aio_try_send(io, tc0, "abc", 3), 0);
  IS(pion_aio_try_send(io, tc3, "abcdef", 0), PION_AIO_E_INVALID);
  IS(pion_aio_try_send(io, tc3, "abcdef", 6), 3);
  IS(pion_aio_try_send(io, tc3, "defg", 4), 2);
  IS(pion_aio_try_send(io, tc3, "g", 1), -ECONNRESET);
  IS(pion_aio_fake_content(io, tc3, p, 32), 5);
  CHECK(!memcmp(p, "abcde", 5));
  job tcj = {0};
  IS(pion_aio_group_enter(io), 0);
  go(&tcj, io, fake_try_cancel, tc0, 0);
  while (!atomic_load(&tcj.step)) nap(1);
  pion_aio_task_cancel(tcj.id);
  atomic_store(&tcj.step, 2);
  done_with(&tcj);
  pion_aio_group_exit();
  IS(tcj.got[0], 0);
  IS(tcj.got[1], PION_AIO_E_CANCELED);
  IS(tcj.got[2], 0);
  pion_aio_close(io, tc0);
  pion_aio_close(io, tc3);

  int64_t f = pion_aio_fake_file(io, "0123456789", 10, 7);
  IS(pion_aio_size(io, f), 10);
  IS(pion_aio_read_at(io, f, 0, p, 7), 7);
  IS(pion_aio_read_at(io, f, 0, p, 8), -EIO);
  IS(pion_aio_read_at(io, f, 8, p, 8), 2);
  IS(pion_aio_write_at(io, f, 12, "ab", 2), 0);
  IS(pion_aio_fake_content(io, f, p, 32), 14);
  CHECK(!memcmp(p, "0123456789\0\0ab", 14));

  /* The batch hands out 2, then 0, then the rest in order. */
  int64_t b = pion_aio_batch_open(io, 4, 16);
  for (int i = 0; i < 4; i++) CHECK(pion_aio_batch_submit(b, PION_AIO_READ, f, buf_of(b), 0, 1, i, 10 + i) > 0);
  IS(one(b).tag, 12);
  IS(one(b).tag, 10);
  IS(one(b).tag, 11);
  IS(one(b).tag, 13);
  IS(pion_aio_batch_wait(b, p, 0, 0), PION_AIO_E_INVALID);
  pion_aio_batch_close(b);

  int64_t l = pion_aio_fake_listener(io), c2 = pion_aio_fake_conn(io, -1), c3 = pion_aio_fake_conn(io, -1);
  IS(pion_aio_fake_client(io, l, 0, -EMFILE), 0);
  IS(pion_aio_fake_client(io, l, c2, 0), 0);
  IS(pion_aio_accept(io, l, -1), -EMFILE);
  IS(pion_aio_accept(io, l, -1), c2);
  IS(pion_aio_accept(io, l, -1), PION_AIO_E_CLOSED);

  /* What hangs ends by its limit, a cancel or a close. */
  IS(pion_aio_fake_feed(io, c2, 2, NULL, 0, 0), 0);
  IS(pion_aio_fake_feed(io, c3, 2, NULL, 0, 0), 0);
  IS(pion_aio_recv(io, c2, p, 1, 5), PION_AIO_E_TIMED_OUT);
  job j = {0}, k = {0};
  IS(pion_aio_group_enter(io), 0);
  go(&j, io, fake_reader, c2, 0);
  nap(5);
  pion_aio_task_cancel(j.id);
  done_with(&j);
  IS(j.got[0], PION_AIO_E_CANCELED);
  IS(j.got[1], PION_AIO_E_TIMED_OUT);
  go(&j, io, fake_reader, c2, 0);
  go(&k, io, fake_batch_reader, c3, 0);
  while (!k.step) nap(1);
  nap(5);
  pion_aio_close(io, c2);
  IS(pion_aio_group_cancel(io), 0);
  done_with(&j);
  done_with(&k);
  CHECK(j.got[0] == PION_AIO_E_CLOSED || j.got[0] == PION_AIO_E_CANCELED);
  IS(k.got[0], PION_AIO_E_CANCELED);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_shutdown(io), PION_AIO_E_CLOSED);
  IS(pion_aio_test_open_handles(), before);
}

/* Cancels, closes, ends and a lack of buffers in any order, a thousand rounds for each seed, and what has to hold is looked
 * at after every step. The fake decides when what happens, so a seed that fails fails again. */
static void test_fake_random(unsigned seed) {
  enum { CONNS = 150, OPS = 170 }; /* more than go on at once */
#define RND(n) ((int)((seed = seed * 1103515245u + 12345u) >> 16) % (n))
  struct { int64_t c, op; int left, hangs, err, over, next, want; } x[CONNS] = {{0}};
  int64_t held[OPS];
  int nheld = 0, order[64];
  static char say[32]; /* whoever runs next still reads it */
  snprintf(say, sizeof say, "fake, seed %u", seed);
  g_name = say;
  int before = pion_aio_test_open_handles();
  for (int i = 0; i < 64; i++) order[i] = RND(400);
  int64_t io = pion_aio_fake_open(order, 64, 8), b = pion_aio_batch_open(io, OPS, 4);
  for (int round = 0; round < 1000; round++) {
    int what = RND(16), i = RND(CONNS);
    if (what < 6) { /* some that have none get one */
      for (int k = RND(40); k > 0; k--, i = (i + 1) % CONNS) {
        if (x[i].op) continue;
        if (!x[i].c) {
          CHECK((x[i].c = pion_aio_fake_conn(io, -1)) > 0);
          x[i].left = RND(5);
          x[i].next = x[i].want = x[i].err = 0;
          for (int m = 0; m < x[i].left; m++) IS(pion_aio_fake_feed(io, x[i].c, 0, &(int){x[i].next++}, 4, 0), 0);
          x[i].hangs = RND(2);
          if (x[i].hangs) IS(pion_aio_fake_feed(io, x[i].c, 2, NULL, 0, 0), 0);
          else if (RND(2)) IS(pion_aio_fake_feed(io, x[i].c, 1, NULL, 0, x[i].err = -ECONNRESET), 0);
        }
        CHECK((x[i].op = pion_aio_batch_submit(b, PION_AIO_RECV_ALL, x[i].c, 0, 0, 0, 0, i)) > 0);
        x[i].over = 0;
      }
    } else if (what < 8) {
      for (int k = RND(OPS); k > 0; k--) {
        int64_t h = pion_aio_batch_buf(b);
        if (h == PION_AIO_E_FULL) break;
        CHECK(h > 0);
        held[nheld++] = h;
      }
    } else if (what < 10) {
      int most = RND(2) ? 4 : OPS;
      for (int k = RND(most); k > 0 && nheld; k--) { int m = RND(nheld); pion_aio_batch_free(b, held[m]); held[m] = held[--nheld]; }
    } else if (what == 10) {
      if (x[i].op) { pion_aio_batch_cancel(b, x[i].op); if (!x[i].over) x[i].over = PION_AIO_E_CANCELED; }
    } else if (what == 11) {
      if (x[i].c) {
        pion_aio_close(io, x[i].c);
        x[i].c = 0;
        if (x[i].op) x[i].over = x[i].over ? 1 : PION_AIO_E_CLOSED; /* 1: both, and either may be told */
      }
    } else {
      pion_aio_done d[OPS];
      int over = 0, ready = 0, under_way = 0;
      for (int k = 0; k < CONNS; k++) {
        under_way += x[k].op != 0;
        over += x[k].op && x[k].over;
        ready += x[k].op && (x[k].over || x[k].left || !x[k].hangs);
      }
      int for_ever = under_way && (ready || nheld == OPS) && RND(2); /* else it may rightly wait for ever */
      int n = pion_aio_batch_wait(b, d, 1 + RND(OPS), for_ever ? -1 : 0);
      if (n == PION_AIO_E_FULL) { CHECK(for_ever && nheld == OPS); n = 0; }
      else CHECK(n >= !!for_ever);
      if (!n) IS(over, 0);
      IS(pion_aio_test_batch(b, !n), 0);
      for (int k = 0; k < n; k++) {
        int w = (int)d[k].tag, got = -1;
        IS(d[k].op, x[w].op);
        if (d[k].kind == PION_AIO_RECV_ALL) {
          IS(d[k].res, 4);
          IS(pion_aio_batch_copy_out(b, d[k].buf, 0, &got, 4), 0);
          IS(got, x[w].want++);
          x[w].left--;
          held[nheld++] = d[k].buf;
          continue;
        }
        if (x[w].over) CHECK(x[w].over == 1 ? d[k].res == PION_AIO_E_CANCELED || d[k].res == PION_AIO_E_CLOSED : d[k].res == x[w].over || (!x[w].left && d[k].res == x[w].err));
        else { IS(x[w].left, 0); CHECK(!x[w].hangs); IS(d[k].res, x[w].err); }
        x[w].op = 0;
        if (x[w].c && d[k].res != PION_AIO_E_CANCELED) { pion_aio_close(io, x[w].c); x[w].c = 0; }
      }
    }
    IS(pion_aio_test_batch(b, 0), 0);
  }
  pion_aio_batch_close(b);
  for (int i = 0; i < CONNS; i++) if (x[i].c) pion_aio_close(io, x[i].c);
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_test_open_handles(), before);
#undef RND
}
/* The same from another thread, on the fake: one has no buffer, the other one hangs, so that `wait` sleeps. */
static void fake_batch_parked(void *p) {
  job *j = p;
  int64_t b = pion_aio_batch_open(j->io, 1, 16), h = buf_of(b);
  pion_aio_done d;
  CHECK(h > 0 && pion_aio_batch_submit(b, PION_AIO_RECV_ALL, j->a, 0, 0, 0, 0, 0) > 0);
  j->got[0] = pion_aio_batch_wait(b, &d, 1, -1);
  IS(j->got[0], PION_AIO_E_FULL);
  int64_t b2 = pion_aio_batch_open(j->io, 2, 16);
  CHECK(pion_aio_batch_submit(b2, PION_AIO_RECV, j->b, buf_of(b2), 0, -1, 0, 1) > 0 && buf_of(b2) > 0);
  pion_aio_batch_close(b);
  CHECK(pion_aio_batch_submit(b2, PION_AIO_RECV_ALL, j->a, 0, 0, 0, 0, 0) > 0);
  j->step = 1;
  IS(pion_aio_batch_wait(b2, &d, 1, -1), 1);
  IS(d.tag, 0);
  IS(d.res, PION_AIO_E_CLOSED);
  pion_aio_batch_close(b2);
}
static void test_fake_parked(void) {
  int64_t io = pion_aio_fake_open(NULL, 0, 8);
  for (int i = 0; i < 20; i++) {
    int64_t c[2];
    for (int k = 0; k < 2; k++) { c[k] = pion_aio_fake_conn(io, -1); IS(pion_aio_fake_feed(io, c[k], 2, NULL, 0, 0), 0); }
    job j = {0};
    IS(pion_aio_group_enter(io), 0);
    go(&j, io, fake_batch_parked, c[0], c[1]);
    while (!j.step) nap(1);
    if (i & 1) nap(2);
    pion_aio_close(io, c[0]);
    done_with(&j);
    pion_aio_group_exit();
    pion_aio_close(io, c[1]);
  }
  IS(pion_aio_shutdown(io), 0);
}

/* ---- Every real implementation ----
 * First what the test itself needs of the system: the file, and sockets that the library knows nothing of. */
static int g_mode;
#ifndef _WIN32
static int has_ring(void) { /* its batches wait with an io_uring, and those with tasks */
#ifdef __linux__
  return g_mode == PION_AIO_URING || (g_mode == PION_AIO_FIBERS && !g_ringless);
#else
  return 0;
#endif
}
#endif
#ifdef _WIN32
/* MinGW's libgcc finds a `_Thread_local` under a lock of winpthreads, which opens an event the first time two threads meet
 * there, one for the whole program, and never closes it, and one for each thread that comes there, until that ends. Windows
 * does the same: the lock that `closesocket` takes in WS2_32.dll makes one event the first time a thread has to wait there,
 * and keeps it. None is a leak of ours, so the events that are open and came from `CreateEventA`, or from WS2_32.dll, do
 * not count. The library itself calls `CreateEventW` alone, and nothing of WS2_32 that hands out an event. Nor do the timers
 * count that come from `CreateWaitableTimerExA`, which only `pion_aio_test_pause` calls: `pion_aio_test_post_gap` holds up every
 * thread that comes by, one of another Io too, and nobody waits until that one goes on. */
static HANDLE g_theirs[4096];
static int g_ntheirs;
static SRWLOCK g_theirs_lock = SRWLOCK_INIT;
static void makes_theirs(void) { AcquireSRWLockExclusive(&g_theirs_lock); } /* until it is in the list, or `count_fds` finds it before that */
static HANDLE is_theirs(HANDLE h) {
  DWORD err = GetLastError();
  if (h) { CHECK(g_ntheirs < 4096); g_theirs[g_ntheirs++] = h; }
  ReleaseSRWLockExclusive(&g_theirs_lock);
  SetLastError(err);
  return h;
}
static DWORD event_flags(BOOL manual, BOOL set) { return (manual ? CREATE_EVENT_MANUAL_RESET : 0) | (set ? CREATE_EVENT_INITIAL_SET : 0); }
static HANDLE WINAPI their_event(LPSECURITY_ATTRIBUTES a, BOOL manual, BOOL set, LPCSTR name) {
  makes_theirs();
  return is_theirs(CreateEventExA(a, name, event_flags(manual, set), EVENT_ALL_ACCESS));
}
static HANDLE WINAPI their_event_w(LPSECURITY_ATTRIBUTES a, BOOL manual, BOOL set, LPCWSTR name) {
  makes_theirs();
  return is_theirs(CreateEventExW(a, name, event_flags(manual, set), EVENT_ALL_ACCESS));
}
static HANDLE WINAPI their_timer(LPSECURITY_ATTRIBUTES a, LPCSTR none, DWORD flags, DWORD access) {
  (void)none;
  makes_theirs();
  return is_theirs(CreateWaitableTimerExW(a, NULL, flags, access));
}
static BOOL WINAPI any_close(HANDLE h) {
  BOOL(WINAPI *real)(HANDLE) = (BOOL(WINAPI *)(HANDLE))(void (*)(void))GetProcAddress(GetModuleHandleW(L"kernel32"), "CloseHandle");
  AcquireSRWLockExclusive(&g_theirs_lock);
  for (int i = 0; i < g_ntheirs; i++)
    if (g_theirs[i] == h) { g_theirs[i] = g_theirs[--g_ntheirs]; break; }
  BOOL ok = real(h); /* under the lock, since the number may be given out again at once */
  ReleaseSRWLockExclusive(&g_theirs_lock);
  return ok;
}
void *__imp_CreateEventA = (void *)their_event, *__imp_CreateWaitableTimerExA = (void *)their_timer, *__imp_CloseHandle = (void *)any_close; /* where calls of a DLL go through */
/* Leads what WS2_32.dll calls by the name `name` to `to`, in the table of what it imports. */
static int lead_ws2(const char *name, void *to) {
  uint8_t *at = (uint8_t *)GetModuleHandleW(L"ws2_32.dll");
  CHECK(at);
  IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(at + ((IMAGE_DOS_HEADER *)at)->e_lfanew);
  DWORD where = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
  int led = 0;
  if (!where) return 0;
  for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(at + where); d->Name; d++) {
    if (!d->OriginalFirstThunk) continue;
    IMAGE_THUNK_DATA *names = (IMAGE_THUNK_DATA *)(at + d->OriginalFirstThunk), *ways = (IMAGE_THUNK_DATA *)(at + d->FirstThunk);
    for (; names->u1.AddressOfData; names++, ways++) {
      if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
      if (strcmp((char *)((IMAGE_IMPORT_BY_NAME *)(at + names->u1.AddressOfData))->Name, name)) continue;
      DWORD was;
      CHECK(VirtualProtect(ways, sizeof *ways, PAGE_READWRITE, &was));
      ways->u1.Function = (ULONG_PTR)to;
      CHECK(VirtualProtect(ways, sizeof *ways, was, &was));
      led++;
    }
  }
  return led;
}
static int count_fds(void) {
  DWORD n = 0;
  AcquireSRWLockExclusive(&g_theirs_lock);
  CHECK(GetProcessHandleCount(GetCurrentProcess(), &n));
  if (n) n -= (DWORD)g_ntheirs; /* wine always says 0 */
  ReleaseSRWLockExclusive(&g_theirs_lock);
  return (int)n;
}
/* Before any other thread runs. `WSACreateEvent` shows that what WS2_32 makes and closes for itself no longer counts. */
static void leave_out_ws2(void) {
  CHECK(lead_ws2("CreateEventW", (void *)their_event_w) + lead_ws2("CreateEventA", (void *)their_event) > 0);
  CHECK(lead_ws2("CloseHandle", (void *)any_close) > 0);
  int fds = count_fds(), theirs = g_ntheirs;
  WSAEVENT e = WSACreateEvent();
  CHECK(e != WSA_INVALID_EVENT);
  IS(g_ntheirs, theirs + 1);
  IS(count_fds(), fds);
  CHECK(WSACloseEvent(e));
  IS(g_ntheirs, theirs);
  IS(count_fds(), fds);
}
static void cut_file(int size) {
  HANDLE f = CreateFileA(g_path, GENERIC_WRITE, 7, NULL, OPEN_EXISTING, 0, NULL);
  CHECK(f != INVALID_HANDLE_VALUE && SetFilePointer(f, size, NULL, FILE_BEGIN) == (DWORD)size && SetEndOfFile(f) &&
        FlushFileBuffers(f) && CloseHandle(f));
}
static void *aligned(size_t size) { return _aligned_malloc(size, 4096); }
static void aligned_free(void *p) { _aligned_free(p); }
static int put(int fd, const void *p, size_t n) { return send((SOCKET)fd, p, (int)n, 0); }
static int get(int fd, void *p, size_t n) { return recv((SOCKET)fd, p, (int)n, 0); }
static void hang_up(int fd) { closesocket((SOCKET)fd); }
static int would_block(void) { return WSAGetLastError() == WSAEWOULDBLOCK; }
static void no_wait(int fd) {
  u_long on = 1;
  CHECK(!ioctlsocket((SOCKET)fd, FIONBIO, &on));
}
#define SHUT_WR SD_SEND
#define SHUT_RDWR SD_BOTH
#else
/* But for the file that glibc looks into once in a program, when a thread gives memory back: that is open for a moment, and whoever counts just then had one too many. */
static int count_fds(void) {
  pion_aio_test_rings_back();
  DIR *d = opendir("/dev/fd");
  int n = 0;
  for (const struct dirent *e; (e = readdir(d));) {
    char to[64] = {0};
    n += readlinkat(dirfd(d), e->d_name, to, sizeof to - 1) < 0 ? errno != ENOENT : strcmp(to, "/proc/sys/vm/overcommit_memory") != 0;
  }
  closedir(d);
  return n;
}
static int others_sleep(void) {
  int awake = 0;
#ifdef __APPLE__
  thread_act_array_t all;
  mach_msg_type_number_t n;
  CHECK(task_threads(mach_task_self(), &all, &n) == KERN_SUCCESS);
  for (mach_msg_type_number_t i = 0; i < n; i++) {
    struct thread_basic_info is;
    mach_msg_type_number_t size = THREAD_BASIC_INFO_COUNT;
    if (all[i] != pthread_mach_thread_np(pthread_self()) && thread_info(all[i], THREAD_BASIC_INFO, (thread_info_t)&is, &size) == KERN_SUCCESS)
      awake += is.run_state != TH_STATE_WAITING;
    mach_port_deallocate(mach_task_self(), all[i]);
  }
  CHECK(vm_deallocate(mach_task_self(), (vm_address_t)all, n * sizeof *all) == KERN_SUCCESS);
#else
  DIR *d = opendir("/proc/self/task");
  CHECK(d);
  for (const struct dirent *e; (e = readdir(d));) {
    char path[300], is[100] = "";
    if (e->d_name[0] == '.' || atoi(e->d_name) == (int)syscall(SYS_gettid)) continue;
    snprintf(path, sizeof path, "/proc/self/task/%s/stat", e->d_name);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0 || read(fd, is, sizeof is - 1) <= 0) is[0] = 0; /* it has just gone */
    if (fd >= 0) close(fd);
    const char *name = strrchr(is, ')');
    awake += name && (name[2] == 'R' || name[2] == 'D');
  }
  closedir(d);
#endif
  return !awake;
}
/* A `fork` while every other thread sleeps. One that begins or ends has locks of the sanitizers, and one of a pool that was just
 * given something that of its `Io`: in the child nobody lets go of these. */
static void (*g_amid_fork)(void); /* what a test does behind the library's `fork_before`, before the system copies anything */
static _Thread_local int t_forks; /* this one does, by `forks` */
static void amid_fork(void) {
  if (g_amid_fork) g_amid_fork();
  pthread_mutex_lock(&g_made_lock); /* the one lock that the tests have for themselves. Somebody else may have it just then, and nobody in the child would let go of it */
  if (!t_forks) return;
#ifdef __SANITIZE_ADDRESS__
  /* `stall_watch` wakes by the clock, and may have had a thread begin since the look before. From here on it comes first to a lock that this one has. */
  for (int i = 0; i < 1000 && !others_sleep(); i++) poll(NULL, 0, 1);
#endif
}
void pion_aio_test_worn(int64_t h);
static int64_t g_worn; /* an Io, and the next child has it as if others had been in the middle of all of it */
static void (*g_in_child)(void); /* what a test does there first, before the library has done anything */
static void is_parent(void) { pthread_mutex_unlock(&g_made_lock); }
static void is_child(void) {
  pthread_mutex_unlock(&g_made_lock);
  if (g_worn) pion_aio_test_worn(g_worn);
  g_worn = 0;
  if (g_in_child) g_in_child();
}
/* What the parent waits in is not open in the child: no ring, no epoll set and no bell. It would keep them from being freed, and what it takes from there its parent never hears. But an operation of a batch has its own
 * until that batch is closed there, and so has a thread without tasks that waits until another one has sent: nothing leads to that one. */
static int g_some_come; /* there are so many tests that have one of these two */
#ifdef __linux__
static void has_none_of_these(void) {
  if (g_some_come) return;
  DIR *d = opendir("/proc/self/fd");
  CHECK(d);
  for (const struct dirent *e; (e = readdir(d));) {
    char path[300], is[100] = "";
    snprintf(path, sizeof path, "/proc/self/fd/%s", e->d_name);
    if (readlink(path, is, sizeof is - 1) <= 0 || strncmp(is, "anon_inode:", 11)) continue;
    fprintf(stderr, "[%s] %s: the child of a `fork` has descriptor %s of its parent, %s\n", g_name, atomic_load(&g_test), e->d_name, is);
    CHECK(!"it has none of these");
  }
  closedir(d);
}
#else
static void has_none_of_these(void) { (void)g_some_come; } /* no kqueue comes along anyway */
#endif
static pid_t forks(void) {
  while (!others_sleep()) usleep(50);
  t_forks = 1;
  pid_t child = fork();
  t_forks = 0;
  CHECK(child >= 0);
  if (!child) has_none_of_these();
  return child;
}
static void cut_file(int size) {
  int fd = open(g_path, O_WRONLY | O_CLOEXEC);
  CHECK(fd >= 0 && !ftruncate(fd, size) && !fsync(fd) && !close(fd));
}
static void *aligned(size_t size) { return aligned_alloc(4096, size); }
static void aligned_free(void *p) { free(p); }
static int put(int fd, const void *p, size_t n) { return (int)write(fd, p, n); }
static int get(int fd, void *p, size_t n) { return (int)read(fd, p, n); }
static void hang_up(int fd) { close(fd); }
static int would_block(void) { return errno == EAGAIN; }
static void no_wait(int fd) { CHECK(!fcntl(fd, F_SETFL, O_NONBLOCK)); }
#endif
static int64_t io_open(int tasks) {
  int64_t io = pion_aio_open(g_mode, tasks);
  CHECK(io > 0);
  IS(pion_aio_backend(io), g_mode);
  return io;
}
/* A connection of the Io, and the raw socket at its other end. `room`: so many bytes the system keeps there for whoever does not
 * read, 0: as many as it likes. That is said before the connect: behind it Windows Server 2022 stays with the 2 MB it began with. */
static int raw_with(int port, int room) {
  int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  if (room) CHECK(!setsockopt(fd, SOL_SOCKET, SO_RCVBUF, (void *)&room, sizeof room));
  int rc = connect(fd, (struct sockaddr *)&a, sizeof a);
#ifdef _WIN32
  if (rc && WSAGetLastError() == WSAENOBUFS) rc = connect(fd, (struct sockaddr *)&a, sizeof a); /* see `bind_port` */
  if (rc && WSAGetLastError() == WSAEADDRINUSE) { closesocket((SOCKET)fd); return raw_with(port, room); } /* see `is_port_refused` */
  if (rc) fprintf(stderr, "connect: error %d\n", WSAGetLastError()); /* `errno` knows nothing of it */
#else
  if (rc) perror("connect");
#endif
  CHECK(fd >= 0 && !rc);
  int one = 1; /* else a second small piece waits until the first is confirmed, which the other side does after 40 ms */
  CHECK(!setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (void *)&one, sizeof one));
  return fd;
}
static int raw_to(int port) { return raw_with(port, 0); }
/* So much of what was put into it the other end has not confirmed yet; on Windows without what still waits here for room there. */
static int unconfirmed(int fd) {
  int left = 0;
#ifdef _WIN32
  uint32_t info[22] = {0}, first = 0; /* `TCP_INFO_v0`, whose eighth number is that */
  DWORD len; /* wine cannot tell: Linux carries it over within `send` */
  if (!WSAIoctl((SOCKET)fd, 0xD8000027 /* SIO_TCP_INFO */, &first, sizeof first, info, sizeof info, &len, NULL, NULL)) left = (int)info[7];
#elif defined(__APPLE__)
  socklen_t len = sizeof left;
  CHECK(!getsockopt(fd, SOL_SOCKET, SO_NWRITE, &left, &len));
#else
  CHECK(!ioctl(fd, TIOCOUTQ, &left));
#endif
  return left;
}
/* The other end has what was put into each of these, and the listener the client. A `connect` is over before that: on macOS and Windows a
 * thread of the system carries over what goes to this machine itself, a little later. Red when it takes longer than 5 s. */
static void are_through(const int *fd, int n) {
  int64_t since = now_us();
  for (int i = 0; i < n;) {
    if (!unconfirmed(fd[i])) { i++; continue; }
    CHECK(now_us() - since < 5000000);
    nap(1);
  }
}
static void is_through(int fd) { are_through(&fd, 1); }
#ifdef __linux__
/* So many bytes came for this one so far: `tcpi_bytes_received`, the last of these in `struct tcp_info`, which older headers do not have. */
static uint64_t came_for(int64_t c) {
  uint64_t is[17];
  socklen_t len = sizeof is;
  CHECK(!getsockopt(pion_aio_test_fd(c), IPPROTO_TCP, TCP_INFO, is, &len) && len == sizeof is);
  return is[16];
}
#endif
/* Sends the same into each of these and returns once all of it is at the other ends `c`, though nobody reads there: until somebody does,
 * Linux says so up to 40 ms later, and `are_through` waits for that. */
static void put_there(const int *fd, const int64_t *c, int many, const void *p, int n) {
#ifdef __linux__
  uint64_t had[many];
  for (int i = 0; i < many; i++) had[i] = came_for(c[i]);
#else
  (void)c;
#endif
  for (int i = 0; i < many; i++) CHECK(put(fd[i], p, (size_t)n) == n);
#ifdef __linux__
  for (int i = 0; i < many; i++) UNTIL(came_for(c[i]) >= had[i] + (uint64_t)n);
#else
  are_through(fd, many);
#endif
}
/* So many clients at the door of a listener. */
static void crowd_at(int port, int *raw, int n) {
  for (int i = 0; i < n; i++) { raw[i] = raw_to(port); CHECK(put(raw[i], "x", 1) == 1); }
  are_through(raw, n);
}
/* One that was let in and closed, or not taken any more: then it is at the door, or on its way there. */
static void leaves_door(int64_t io, int64_t l, int raw) {
  int64_t c;
  char x;
  no_wait(raw);
  while ((c = pion_aio_accept(io, l, 1)) <= 0 && get(raw, &x, 1) < 0 && would_block()) {}
  if (c > 0) pion_aio_close(io, c);
  hang_up(raw);
}
static int port_of(int fd, int other) { /* of this end, or of the other one */
  struct sockaddr_storage a;
  socklen_t n = sizeof a;
  IS(other ? getpeername(fd, (struct sockaddr *)&a, &n) : getsockname(fd, (struct sockaddr *)&a, &n), 0);
  return ntohs(((struct sockaddr_in *)&a)->sin_port);
}
/* A client that some test before this one left at the door would come in here, and `raw` in the next test, and so on: eight
 * others were red for one that did. */
static int64_t pair_with(int64_t io, int64_t l, int *raw, int room) {
  *raw = raw_with(pion_aio_port(io, l), room);
  int64_t c = pion_aio_accept(io, l, 5000);
  CHECK(c > 0);
  IS(port_of(pion_aio_test_fd(c), 1), port_of(*raw, 0));
  return c;
}
static int64_t pair(int64_t io, int64_t l, int *raw) { return pair_with(io, l, raw, 0); }
/* The system knows the socket as a connected one. Windows learns that only when it is told, if it was made by an
 * overlapped accept or connect. */
static void is_connected(int64_t c) {
  struct sockaddr_storage a;
  socklen_t n = sizeof a;
  int kind = 0;
  IS(getpeername(pion_aio_test_fd(c), (struct sockaddr *)&a, &n), 0);
  n = sizeof kind;
  IS(getsockopt(pion_aio_test_fd(c), SOL_SOCKET, SO_TYPE, (void *)&kind, &n), 0);
  IS(kind, SOCK_STREAM);
}
static void raw_read(int fd, void *p, size_t n) {
  for (size_t k = 0; k < n;) {
    int r = get(fd, (char *)p + k, n - k);
    CHECK(r > 0);
    k += (size_t)r;
  }
}
static void reset_by_peer(int fd) {
  struct linger l = {1, 0};
  CHECK(!setsockopt(fd, SOL_SOCKET, SO_LINGER, (void *)&l, sizeof l) || errno == EINVAL); /* macOS, when the other end was faster */
  hang_up(fd);
}
static int64_t sub(int64_t b, int kind, int64_t target, int64_t tag) {
  int has = kind >= PION_AIO_RECV && kind <= PION_AIO_WRITE;
  int64_t o = pion_aio_batch_submit(b, kind, target, has ? buf_of(b) : 0, 0, -1, 0, tag);
  CHECK(o > 0);
  return o;
}

#ifdef __linux__
/* Whether the kernel notes this of the area where `p` lies (`VmFlags` in proc(5)). */
static int has_flag(const void *p, const char *flag) {
  char line[512];
  unsigned long first, end;
  int here = 0, has = -1;
  FILE *f = fopen("/proc/self/smaps", "r");
  CHECK(f);
  while (fgets(line, sizeof line, f)) {
    if (sscanf(line, "%lx-%lx ", &first, &end) == 2) here = first <= (uintptr_t)p && (uintptr_t)p < end;
    else if (here && !strncmp(line, "VmFlags:", 8)) has = strstr(line, flag) != NULL;
  }
  fclose(f);
  CHECK(has >= 0);
  return has;
}
#define NOT_FORKED " dc" /* "do not copy area on fork" */
static int may_be_large(const void *p) { return !access("/sys/kernel/mm/transparent_hugepage", F_OK) && !has_flag(p, " nh"); }
static long mapped_pages(void) {
  long n = 0;
  FILE *f = fopen("/proc/self/statm", "r");
  CHECK(f && fscanf(f, "%ld", &n) == 1);
  fclose(f);
  return n;
}
#endif
/* A direct call reads and writes through whole pages with nothing else on them: a write of the program's to one of them, behind a `fork`, would lose what comes. Before
 * Linux 5.8 so would one to the same 2 MiB, so there they are small ones, and the child does not get them. That a container may refuse. */
static _Atomic int g_rooms;
#ifdef __linux__
enum { IN_HEAP, APART, NOT_APART };
static _Atomic int g_room_from;
#endif
static void in_room(void *at, int64_t len) {
#ifdef _WIN32
  int64_t page = 4096;
#else
  int64_t page = sysconf(_SC_PAGESIZE);
#endif
  IS((int64_t)((uintptr_t)at % (uintptr_t)page), 0);
  CHECK(len > 0);
  IS(len % page, 0);
  memset(at, 0xEE, (size_t)len); /* ASan would say if not all of it were its own */
#ifdef __linux__
  IS(has_flag(at, NOT_FORKED), atomic_load(&g_room_from) == APART);
  if (atomic_load(&g_room_from) != IN_HEAP) IS(may_be_large(at), 0);
#endif
  atomic_fetch_add(&g_rooms, 1);
}
/* `f` holds 13 bytes. */
static void has_room(int64_t io, int64_t f, char *a) {
  static const int from[] = {0, 1, 512};
  pion_aio_test_on_room(in_room);
  for (int i = 0; i < 9; i++) {
#ifdef __linux__
    pion_aio_test_copies_large(i >= 3);
    pion_aio_test_refuse_apart(EINVAL, i >= 6);
    atomic_store(&g_room_from, i >= 6 ? NOT_APART : i >= 3 || !since_linux(5, 8) ? APART : IN_HEAP);
#endif
    atomic_store(&g_rooms, 0);
    memset(a, 0, 8192);
    IS(pion_aio_read_at(io, f, 0, a + from[i % 3], i % 2 ? 512 : 4096), 13);
    CHECK(!memcmp(a + from[i % 3], "0123456789abc", 14));
    IS(atomic_load(&g_rooms), 1);
  }
#ifdef __linux__
  /* Where there is no memory for that it says so, but asks twice: the library itself may have had some to give back (`test_rings_give_way`).
   * Without `Fibers` it never has. */
#ifdef FIBERS
  enum { ASKS = 2 };
#else
  enum { ASKS = 1 };
#endif
  atomic_store(&g_room_from, APART);
  for (int times = 2; times; times--) {
    pion_aio_test_refuse_apart(ENOMEM, times);
    IS(pion_aio_read_at(io, f, 0, a, 4096), times < ASKS ? 13 : -ENOMEM);
  }
  pion_aio_test_on_room(NULL);
  /* What it took it gives back each time, also what it had when it was refused. A thread that is new to `malloc` takes much at once, so the smallest of three counts. */
  char *much = malloc(1 << 20);
  int64_t most = INT64_MAX;
  for (int i = 0; i < 3; i++) {
    long had = mapped_pages();
    for (int k = 0; k < 16; k++) {
      pion_aio_test_refuse_apart(ENOMEM, ASKS - 1);
      IS(pion_aio_read_at(io, f, 0, much, 1 << 20), 13);
    }
    int64_t more = mapped_pages() - had;
    if (more < most) most = more;
  }
  CHECK(most * sysconf(_SC_PAGESIZE) < 8 << 20);
  free(much);
  pion_aio_test_copies_large(0);
#endif
  pion_aio_test_on_room(NULL);
}

static void test_direct(int64_t io, int64_t l) {
  int raw;
  char p[64];
  int64_t c = pair(io, l, &raw);
  int64_t before = now_us();
  IS(pion_aio_recv(io, c, p, 64, 20), PION_AIO_E_TIMED_OUT);
  CHECK(now_us() - before >= 20000);
  IS(pion_aio_recv(io, c, p, 64, 0), PION_AIO_E_TIMED_OUT);
  for (int64_t ms = 0; ms > -3; ms--) IS(pion_aio_sleep(io, ms), 0); /* other waits have no limit then */
  CHECK(put(raw, "hello", 5) == 5);
  IS(pion_aio_recv(io, c, p, 3, -1), 3);
  IS(pion_aio_recv(io, c, p + 3, 64 - 3, -1), 2);
  CHECK(!memcmp(p, "hello", 5));
  IS(pion_aio_recv(io, c, p, 0, -1), PION_AIO_E_INVALID);
  IS(pion_aio_send(io, c, "abc", 3, -1), 0);
  raw_read(raw, p, 3);
  CHECK(!memcmp(p, "abc", 3));
  /* More than the socket buffers hold: a send that stops at the first short write returns too early. */
  size_t big = 8 << 20;
  char *x = calloc(1, big);
  int32_t r = pion_aio_send(io, c, x, (int32_t)big, 50);
  IS(r, PION_AIO_E_TIMED_OUT);
  reset_by_peer(raw);
  while ((r = pion_aio_recv(io, c, p, 64, 5000)) > 0) {}
#ifdef _WIN32
  /* wine now and then tells the end of the stream instead: its server took the error. */
  CHECK(r == -ECONNRESET || r == -ECONNABORTED || (!r && GetProcAddress(GetModuleHandleA("ntdll.dll"), "wine_get_version")));
#else
  IS(r, -ECONNRESET);
#endif
  r = pion_aio_send(io, c, x, (int32_t)big, 5000);
  IS(r, -EPIPE); /* the one before had begun, and too much of it was left to keep */
  free(x);
  pion_aio_close(io, c);
  IS(pion_aio_recv(io, c, p, 1, -1), PION_AIO_E_CLOSED);
  IS(pion_aio_recv(io, l, p, 1, -1), PION_AIO_E_CLOSED); /* a listener is no connection */

  c = pair(io, l, &raw);
  shutdown(raw, SHUT_WR);
  IS(pion_aio_recv(io, c, p, 1, -1), 0);
  hang_up(raw);
  pion_aio_close(io, c);

  int64_t l2 = pion_aio_listen(io, "127.0.0.1", 9, 0), port = pion_aio_port(io, l2);
  IS(pion_aio_accept(io, l2, 10), PION_AIO_E_TIMED_OUT);
  c = pion_aio_connect(io, "localhost", 9, (int32_t)port, 60000); /* on a Mac another program looks the name up, in its own time */
  IS_OPEN(c);
  is_connected(c);
  pion_aio_close(io, c);
  pion_aio_close(io, l2);
  IS(pion_aio_connect(io, "127.0.0.1", 9, 1, 5000), -ECONNREFUSED); /* nobody has that one; the port just closed may be another program's by now */
  IS(pion_aio_listen(io, "a\0b", 3, 0), PION_AIO_E_INVALID);
}

static void test_files(int64_t io) {
  char p[100];
  cut_file(0);
  int64_t f = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 0, 1);
  CHECK(f > 0);
  IS(pion_aio_write_at(io, f, 0, "0123456789", 10), 0);
  IS(pion_aio_sync(io, f), 0);
  IS(pion_aio_size(io, f), 10);
  IS(pion_aio_read_at(io, f, 4, p, 100), 6);
  IS(pion_aio_read_at(io, f, 10, p, 100), 0);
  IS(pion_aio_read_at(io, f, -1, p, 100), PION_AIO_E_INVALID);
  IS(pion_aio_open_file(io, "/", 1, 0, 0), -EISDIR);
  IS(pion_aio_open_file(io, "/nonexistent", 12, 0, 0), -ENOENT);

  int64_t b = pion_aio_batch_open(io, 8, 100), h = buf_of(b);
  IS(pion_aio_batch_copy_in(b, h, 98, "abc", 3), PION_AIO_E_INVALID);
  IS(pion_aio_batch_copy_in(b, h, 20, "abc", 3), 0);
  CHECK(pion_aio_batch_submit(b, PION_AIO_WRITE, f, h, 20, 3, 10, 7) > 0);
  IS(pion_aio_batch_copy_out(b, h, 0, p, 3), PION_AIO_E_STALE); /* handed over */
  IS(pion_aio_batch_submit(b, PION_AIO_WRITE, f, h, 20, 3, 10, 7), PION_AIO_E_STALE);
  pion_aio_done d = one(b);
  IS(d.kind, PION_AIO_WRITE);
  IS(d.res, 0);
  IS(d.tag, 7);
  IS(d.at, 10);
  IS(d.target, f);
  CHECK(d.buf != h);
  IS(pion_aio_batch_copy_out(b, h, 0, p, 3), PION_AIO_E_STALE);
  sub(b, PION_AIO_SYNC, f, 0);
  IS(one(b).res, 0);
  CHECK(pion_aio_batch_submit(b, PION_AIO_READ, f, d.buf, 1, 50, 8, 0) > 0);
  d = one(b);
  IS(d.res, 5); /* fewer than asked for only at the end */
  IS(pion_aio_batch_copy_out(b, d.buf, 1, p, 5), 0);
  CHECK(!memcmp(p, "89abc", 5));
  IS(pion_aio_batch_submit(b, PION_AIO_READ, f, d.buf, 60, 41, 0, 0), PION_AIO_E_INVALID);
  IS(pion_aio_batch_copy_out(b, d.buf, 0, p, 1), PION_AIO_E_STALE); /* refused at once: free again */
  for (int i = 0; i < 2; i++) IS(pion_aio_batch_submit(b, PION_AIO_WRITE, f, buf_of(b), 60, i ? INT32_MIN : -2, 0, 0), PION_AIO_E_INVALID); /* -1 alone is all behind that */
  /* A file closed while an operation is under way: that one still ends with its own result. */
  sub(b, PION_AIO_READ, f, 0);
  pion_aio_close(io, f);
  IS(one(b).res, 13);
  pion_aio_batch_close(b);

  f = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 0, 0);
  IS(pion_aio_write_at(io, f, 0, "x", 1), -EBADF);
  pion_aio_close(io, f);
  f = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 1, 0);
  if (f > 0) { /* not every file system has O_DIRECT */
    char *a = aligned(8192);
    IS(pion_aio_read_at(io, f, 0, a, 100), PION_AIO_E_INVALID);
    IS(pion_aio_read_at(io, f, 1, a, 4096), PION_AIO_E_INVALID);
    IS(pion_aio_read_at(io, f, 0, a, 4096), 13);
    memset(a, 0, 8192);
    IS(pion_aio_read_at(io, f, 0, a + 1, 4096), 13); /* a program's own buffer lies anywhere */
    CHECK(!memcmp(a, "\0" "0123456789abc", 15));
    has_room(io, f, a);
    aligned_free(a);
    b = pion_aio_batch_open(io, 4, 4096);
    sub(b, PION_AIO_READ, f, 0);
    IS(one(b).res, 13);
    /* The disk is waited for by a thread, never by the batch: that would let one read run at a time. Whole blocks that
     * are on the disk: a short read, or one that finds unwritten pages in the cache, goes to a thread anyway. */
    cut_file(8192);
    int64_t before = pion_aio_test_pool_ops();
    for (int i = 0; i < 2; i++) {
      sub(b, PION_AIO_READ, f, 0);
      IS(one(b).res, 4096);
    }
    if (g_mode == PION_AIO_EPOLL || g_mode == PION_AIO_THREADS) IS(pion_aio_test_pool_ops() - before, 2);
    if (g_mode == PION_AIO_IOCP) IS(pion_aio_test_pool_ops() - before, 0); /* the port tells of it */
    cut_file(13);
    pion_aio_batch_close(b);
    b = pion_aio_batch_open(io, 3, 600); /* every buffer is aligned, whatever their size */
    for (int i = 0; i < 3; i++) {
      CHECK(pion_aio_batch_submit(b, PION_AIO_READ, f, buf_of(b), 0, 512, 0, 0) > 0);
      IS(one(b).res, 13);
    }
    pion_aio_batch_close(b);
    pion_aio_close(io, f);
    enum { BIG = (5 << 19) + 512 }; /* more than two pieces */
    char *big = malloc(2 * BIG + 2), *to = big + ((uintptr_t)big & 1 ? 0 : 1), *back = to + BIG;
    for (int i = 0; i < BIG; i++) to[i] = (char)(i * 7 + i / 4096);
    f = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 1, 3);
    CHECK(f > 0);
    IS(pion_aio_size(io, f), 0);
    int32_t e = pion_aio_write_at(io, f, 0, to, BIG);
    if (e != -EINVAL) { /* a disk with sectors of 4096 */
      IS(e, 0);
      IS(pion_aio_size(io, f), BIG);
      memset(back, 0, BIG);
      IS(pion_aio_read_at(io, f, 0, back, BIG), BIG);
      CHECK(!memcmp(to, back, BIG));
      IS(pion_aio_read_at(io, f, BIG - 512, back, 4096), 512);
      CHECK(!memcmp(to + BIG - 512, back, 512));
    }
    pion_aio_close(io, f);
    free(big);
  }
  /* What is there stays, unless it is asked to go. */
  cut_file(200);
  f = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 0, 1);
  IS(pion_aio_size(io, f), 200);
  pion_aio_close(io, f);
  IS(pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 0, 2), PION_AIO_E_INVALID);
  f = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 0, 3);
  IS(pion_aio_size(io, f), 0);
  IS(pion_aio_write_at(io, f, 0, "new", 3), 0);
  IS(pion_aio_size(io, f), 3);
  pion_aio_close(io, f);
}

/* What came is read to its end, also where the kernel stops early: at urgent data, and before the peer's end. Everything
 * is there before the first read, so that it all came with one signal. */
static void test_short_reads(int64_t io, int64_t l) {
  for (int urgent = 0; urgent < 2; urgent++) {
    int raw;
    int64_t c = pair(io, l, &raw), b = pion_aio_batch_open(io, 4, 64);
    pion_aio_done d;
    sub(b, PION_AIO_RECV, c, 0);
    IS(pion_aio_batch_wait(b, &d, 1, 20), 0);
    CHECK(put(raw, "x", 1) == 1);
    IS(one(b).res, 1);
    sub(b, PION_AIO_TIMER, 0, 0);
    IS(one(b).res, 0); /* the signals so far are taken */
    CHECK(put(raw, "AA", 2) == 2);
    if (urgent) {
      CHECK(send(raw, "X", 1, MSG_OOB) == 1);
      CHECK(put(raw, "BB", 2) == 2);
    } else shutdown(raw, SHUT_WR);
    nap(20);
    sub(b, PION_AIO_RECV, c, 1);
    int32_t got = one(b).res;
#ifdef _WIN32
    int all = urgent && got == 4; /* Windows need not stop at the mark */
#else
    int all = 0;
#endif
    if (!all) {
      IS(got, 2);
      sub(b, PION_AIO_RECV, c, 2);
      IS(one(b).res, urgent ? 2 : 0);
    }
    pion_aio_batch_close(b);
    pion_aio_close(io, c);
    hang_up(raw);
  }
}

static void test_batch_net(int64_t io, int64_t l) {
  int raw;
  char p[64];
  int64_t b = pion_aio_batch_open(io, 16, 64), h;
  pion_aio_done d;
  IS(pion_aio_batch_wait(b, &d, 1, -1), 0); /* nothing under way: no hang */
  /* Waiting for what the same batch sends later. */
  sub(b, PION_AIO_ACCEPT, l, 1);
  CHECK(pion_aio_batch_connect(b, "127.0.0.1", 9, pion_aio_port(io, l), 2) > 0);
  int64_t in = 0, out = 0;
  for (int i = 0; i < 2; i++) {
    d = one(b);
    IS(d.res, 0);
    IS(d.at, 0);
    *(d.tag == 1 ? &in : &out) = d.made;
    is_connected(d.made);
  }
  CHECK(in > 0 && out > 0);
  sub(b, PION_AIO_RECV, in, 3);
  IS(pion_aio_batch_wait(b, &d, 1, 20), 0);
  h = buf_of(b);
  IS(pion_aio_batch_copy_in(b, h, 0, "ping", 4), 0);
  CHECK(pion_aio_batch_submit(b, PION_AIO_SEND, out, h, 0, 4, 0, 4) > 0);
  for (int i = 0; i < 2; i++) {
    d = one(b);
    if (d.kind == PION_AIO_SEND) { IS(d.res, 0); continue; }
    IS(d.res, 4);
    IS(pion_aio_batch_copy_out(b, d.buf, 0, p, 4), 0);
    CHECK(!memcmp(p, "ping", 4));
    pion_aio_batch_free(b, d.buf);
  }
  /* Canceled: the connection lives on, and nothing the peer sent is lost. */
  int64_t o = sub(b, PION_AIO_RECV, in, 5), o2 = sub(b, PION_AIO_RECV, in, 6);
  IS(pion_aio_batch_wait(b, &d, 1, 20), 0);
  pion_aio_batch_cancel(b, o2); /* the one behind, which was never started */
  d = one(b);
  IS(d.tag, 6);
  IS(d.res, PION_AIO_E_CANCELED);
  CHECK(d.buf > 0);
  pion_aio_batch_cancel(b, o);
  pion_aio_batch_cancel(b, o);
  d = one(b);
  IS(d.tag, 5);
  IS(d.res, PION_AIO_E_CANCELED);
  IS(d.target, in);
  pion_aio_batch_cancel(b, o); /* it has ended: nothing happens to whatever has its place now */
  IS(pion_aio_send(io, out, "late", 4, -1), 0);
  sub(b, PION_AIO_RECV, in, 7);
  IS(one(b).res, 4);
  /* Closed under an operation, and one behind it: both end, each once, with their buffers. */
  sub(b, PION_AIO_RECV, in, 8);
  sub(b, PION_AIO_RECV, in, 9);
  IS(pion_aio_batch_wait(b, &d, 1, 20), 0);
  pion_aio_close(io, in);
  int64_t next = pair(io, l, &raw); /* must not get the closed one's descriptor while it is in use */
  for (int i = 8; i < 10; i++) {
    d = one(b);
    IS(d.tag, i);
    IS(d.res, PION_AIO_E_CLOSED);
    CHECK(d.buf > 0);
  }
  IS(pion_aio_batch_wait(b, &d, 1, 0), 0);
  IS(pion_aio_batch_submit(b, PION_AIO_RECV, in, buf_of(b), 0, -1, 0, 0), PION_AIO_E_CLOSED);
  IS(pion_aio_send(io, next, "ok", 2, -1), 0);
  raw_read(raw, p, 2);
  /* The peer is lost. */
  sub(b, PION_AIO_RECV, next, 10);
  IS(pion_aio_batch_wait(b, &d, 1, 20), 0);
  reset_by_peer(raw);
  IS(one(b).res, -ECONNRESET);
  pion_aio_close(io, next);
  pion_aio_close(io, out);
  CHECK(pion_aio_batch_connect(b, "127.0.0.1", 9, 1, 0) > 0);
  IS(one(b).res, -ECONNREFUSED);
  IS(pion_aio_batch_connect(b, "localhost", 9, 1, 0), PION_AIO_E_INVALID); /* an address, not a name */
  pion_aio_batch_close(b);
}

enum { LARGE = 1 << 20 };
/* So that not all of that goes out at once: on Linux a connection to this machine itself finds room for 4 MB while nobody reads. */
static void little_room(int64_t c) {
  int few = 65536;
  CHECK(!setsockopt(pion_aio_test_fd(c), SOL_SOCKET, SO_SNDBUF, (void *)&few, sizeof few));
}
static void *slow_reader(void *p) {
  int fd = *(int *)p;
  static unsigned char x[65536], want[sizeof x];
  for (int i = 1; i <= 2; i++) {
    memset(want, i, sizeof want);
    for (size_t at = 0; at < LARGE;) {
      if (at % (LARGE / 4) < sizeof x) nap(2);
      int n = get(fd, x, LARGE - at < sizeof x ? LARGE - at : sizeof x);
      CHECK(n > 0 && !memcmp(x, want, (size_t)n));
      at += (size_t)n;
    }
  }
  return NULL;
}
/* Two large sends on one connection: neither is cut short, and they do not mix. */
static void test_order(int64_t io, int64_t l) {
  int raw;
  pthread_t t;
  int64_t c = pair(io, l, &raw), b = pion_aio_batch_open(io, 2, LARGE);
  unsigned char *x = malloc(LARGE);
  little_room(c);
  for (int i = 1; i <= 2; i++) {
    int64_t h = buf_of(b);
    memset(x, i, LARGE);
    IS(pion_aio_batch_copy_in(b, h, 0, x, LARGE), 0);
    CHECK(pion_aio_batch_submit(b, PION_AIO_SEND, c, h, 0, -1, 0, i) > 0);
  }
  free(x);
  CHECK(!pthread_create(&t, NULL, slow_reader, &raw));
  for (int i = 1; i <= 2; i++) {
    pion_aio_done d = one(b);
    IS(d.tag, i);
    IS(d.res, 0);
  }
  pthread_join(t, NULL);
  hang_up(raw);
  pion_aio_close(io, c);
  pion_aio_batch_close(b);
}

#ifndef _WIN32
/* The system has no memory for what the batch sends: it does everything else and tries that again later, in the same order. Where
 * the kernel sends (io_uring) it never says so. */
static void sent(int64_t b, int tag, int32_t res) {
  pion_aio_done d = one(b);
  IS(d.tag, tag);
  IS(d.res, res);
  pion_aio_batch_free(b, d.buf);
  IS(pion_aio_test_batch(b, 0), 0);
}
static int64_t sends_nth(int64_t b, int64_t c, int tag) {
  int64_t h = buf_of(b), op;
  IS(pion_aio_batch_copy_in(b, h, 0, &"0123"[tag], 1), 0);
  CHECK((op = pion_aio_batch_submit(b, PION_AIO_SEND, c, h, 0, 1, 0, tag)) > 0);
  return op;
}
#ifdef __APPLE__
/* Whoever is told not to wait does not sleep (`kq_ask`): neither for a look at what a batch waits for, nor for the one behind what
 * a connection brought (`look_behind`). */
static int64_t slept(void) {
  struct rusage u;
  CHECK(!getrusage(RUSAGE_SELF, &u));
  return u.ru_nvcsw + u.ru_nivcsw; /* the system counts all of it in the second one */
}
static void test_looks_awake(int64_t io, int64_t l) {
  enum { LOOKS = 100 };
  int raw;
  int64_t c = pair(io, l, &raw), b = pion_aio_batch_open(io, 2, 8), looks = LOOKS, behind = LOOKS;
  pion_aio_done d;
  for (int round = 1; looks > LOOKS / 2 || behind > LOOKS / 2; round++) { /* whatever else runs on the machine makes it sleep, too */
    SAY_WHY(round == 1000, "slept %d times in %d looks, and %d times behind as many bytes\n", (int)looks, LOOKS, (int)behind);
    int64_t before = slept();
    sub(b, PION_AIO_RECV, c, 1);
    for (int i = 0; i < LOOKS; i++) IS(pion_aio_batch_wait(b, &d, 1, 0), 0);
    looks = slept() - before;
    behind = 0;
    for (int i = 0; i < LOOKS; i++) {
      if (i) sub(b, PION_AIO_RECV, c, 1);
      CHECK(put(raw, "x", 1) == 1);
      for (int there = 0; !there;) CHECK(!ioctl(pion_aio_test_fd(c), FIONREAD, &there));
      for (int64_t till = now_us() + 20; now_us() < till;) {} /* the system's thread that brought it still has the socket for a moment, and whoever asks for that then sleeps: on an M5 nearly always */
      before = slept();
      d = one(b);
      behind += slept() - before;
      IS(d.res, 1);
      pion_aio_batch_free(b, d.buf);
    }
  }
  pion_aio_batch_close(b);
  hang_up(raw);
  pion_aio_close(io, c);
}
#endif
static void test_batch_no_memory(int64_t io, int64_t l) {
  int raw[2];
  char x;
  pthread_t t;
  pion_aio_done d;
  int64_t c[2] = {pair(io, l, &raw[0]), pair(io, l, &raw[1])}, b = pion_aio_batch_open(io, 4, LARGE), op[4];
  pion_aio_test_no_memory(1000);
  for (int i = 0; i < 4; i++) op[i] = sends_nth(b, c[i / 3], i); /* three on one connection, and one on the other */
  /* Two of them go to the system, one on each connection. So the third try is one that is made again. */
  for (int tried = 0, round = 0; tried < 3; tried += 1000 - pion_aio_test_no_memory(1000)) {
    SAY_WHY(++round == 500, "%d tries in all\n", tried);
    CHECK(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 10, 4) > 0);
    d = one(b);
    if (d.tag == 4) continue;
    IS(pion_aio_test_no_memory(0), 1000); /* the kernel sends */
    pion_aio_batch_close(b);
    for (int i = 0; i < 2; i++) { hang_up(raw[i]); pion_aio_close(io, c[i]); }
    return;
  }
  pion_aio_test_no_memory(-1);
  pion_aio_batch_cancel(b, op[0]);
  sent(b, 0, PION_AIO_E_CANCELED);
  IS(pion_aio_batch_wait(b, &d, 1, 10), 0);
  pion_aio_close(io, c[1]);
  sent(b, 3, PION_AIO_E_CLOSED);
  pion_aio_test_no_memory(0);
  for (int i = 1; i < 3; i++) {
    sent(b, i, 0);
    raw_read(raw[0], &x, 1);
    IS(x, '0' + i);
  }
  /* Amid large ones, whose connection has news meanwhile. */
  unsigned char *p = malloc(LARGE);
  little_room(c[0]);
  for (int i = 1; i <= 2; i++) {
    int64_t h = buf_of(b);
    memset(p, i, LARGE);
    IS(pion_aio_batch_copy_in(b, h, 0, p, LARGE), 0);
    CHECK(pion_aio_batch_submit(b, PION_AIO_SEND, c[0], h, 0, -1, 0, i) > 0);
  }
  free(p);
  CHECK(!pthread_create(&t, NULL, slow_reader, &raw[0]));
  for (int i = 1, n, k = 0; i <= 2; k++) {
    if (k % 4 == 0) pion_aio_test_no_memory(1);
    CHECK((n = pion_aio_batch_wait(b, &d, 1, 2)) >= 0);
    IS(pion_aio_test_batch(b, 0), 0);
    if (!n) continue;
    IS(d.tag, i++);
    IS(d.res, 0);
    pion_aio_batch_free(b, d.buf);
  }
  CHECK(!pthread_join(t, NULL));
  pion_aio_test_no_memory(-1);
  sends_nth(b, c[0], 0);
  pion_aio_batch_close(b); /* with one that waits */
  pion_aio_test_no_memory(0);
  hang_up(raw[0]);
  hang_up(raw[1]);
  pion_aio_close(io, c[0]);
  CHECK(pion_aio_test_chains(0) > 0);
  /* And behind a part of something large: that part comes once, and nothing behind it. */
  static char much[200 << 10], got[sizeof much];
  for (size_t i = 0; i < sizeof much; i++) much[i] = (char)(i * 31 >> 3);
  c[0] = pair(io, l, &raw[0]);
  b = pion_aio_batch_open(io, 4, sizeof much);
  int64_t h = buf_of(b);
  IS(pion_aio_batch_copy_in(b, h, 0, much, sizeof much), 0);
  pion_aio_test_no_memory_behind(64 << 10);
  CHECK(pion_aio_batch_submit(b, PION_AIO_SEND, c[0], h, 0, -1, 0, 0) > 0);
  sends_nth(b, c[0], 1);
  sent(b, 0, -ENOBUFS);
  sent(b, 1, -EPIPE);
  IS(pion_aio_test_no_memory_behind(0), 0);
  CHECK(pion_aio_test_chains(0) > 0);
  raw_read(raw[0], got, 64 << 10);
  CHECK(!memcmp(got, much, 64 << 10));
  IS(get(raw[0], got, 1), 0);
  pion_aio_batch_close(b);
  hang_up(raw[0]);
  pion_aio_close(io, c[0]);
}
#endif
static void test_limits(int64_t io, int64_t l) {
  pion_aio_done d[4];
  int64_t b = pion_aio_batch_open(io, 2, 16), o = sub(b, PION_AIO_ACCEPT, l, 0);
  int64_t late = pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 60000, 1);
  CHECK(late > 0);
  IS(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 1, 0), PION_AIO_E_FULL);
  int64_t h1 = buf_of(b), h2 = buf_of(b);
  IS(pion_aio_batch_buf(b), PION_AIO_E_FULL);
  pion_aio_batch_free(b, h1);
  pion_aio_batch_free(b, h1);
  h1 = buf_of(b);
  CHECK(h1 != h2);
  IS(pion_aio_batch_buf(b), PION_AIO_E_FULL);
  IS(pion_aio_batch_wait(b, d, 4, 0), 0);
  pion_aio_batch_cancel(b, o);
  IS(one(b).res, PION_AIO_E_CANCELED);
  /* Timers end by time, not by submission; a canceled one says so. */
  CHECK(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 30, 2) > 0);
  IS(pion_aio_batch_wait(b, d, 4, -1), 1);
  IS(d[0].tag, 2);
  pion_aio_batch_cancel(b, late);
  IS(one(b).res, PION_AIO_E_CANCELED);
  sub(b, PION_AIO_ACCEPT, l, 0);
  pion_aio_batch_close(b); /* with one under way */
  IS(pion_aio_batch_wait(b, d, 1, 0), PION_AIO_E_CLOSED);
  IS(pion_aio_batch_open(io, 0, 1), PION_AIO_E_INVALID);
  IS(pion_aio_batch_open(io, 32001, 1), PION_AIO_E_INVALID);
}

/* ---- Tasks ---- */
static void t_recv_twice(void *p) {
  job *j = p;
  char c[8];
  j->step = 1;
  j->got[0] = pion_aio_recv(j->io, j->a, c, 8, -1);
  j->got[1] = pion_aio_recv(j->io, j->a, c, 8, 20); /* a cancel is reported once */
}
static void t_accept(void *p) {
  job *j = p;
  j->step = 1;
  j->got[0] = pion_aio_accept(j->io, j->a, -1);
}
static void t_sleep(void *p) {
  job *j = p;
  while (j->b && !((job *)(intptr_t)j->b)->step) nap(1);
  j->step = 1;
  j->got[0] = pion_aio_sleep(j->io, 60000);
  j->got[1] = pion_aio_check(j->io);
}
static void t_batch(void *p) {
  job *j = p;
  pion_aio_done d;
  int64_t b = pion_aio_batch_open(j->io, 4, 16);
  CHECK(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 60000, 0) > 0);
  j->step = 1;
  j->got[0] = pion_aio_batch_wait(b, &d, 1, -1);
  j->got[1] = pion_aio_batch_wait(b, &d, 1, 30);
  pion_aio_batch_close(b);
}
static void t_nested(void *p) {
  job *j = p, inner = {0};
  IS(pion_aio_group_enter(j->io), 0);
  go(&inner, j->io, t_sleep, 0, 0);
  while (!inner.step) nap(1);
  j->step = 1;
  pion_aio_group_exit(); /* waits for the inner one, which the cancel of this task has to reach */
  done_with(&inner);
  j->got[0] = inner.got[0];
}
static void t_shutdown(void *p) {
  job *j = p;
  j->got[0] = pion_aio_shutdown(j->io);
}
/* Told to stop once, and goes on: only the end of the Io may end it now. */
static void t_stubborn(void *p) {
  job *j = p;
  char c[8];
  pion_aio_done d;
  int64_t b = pion_aio_batch_open(j->io, 1, 1);
  CHECK(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 3000, 0) > 0);
  j->step = 1;
  j->got[0] = pion_aio_sleep(j->io, 3000);
  j->step = 2;
  j->got[1] = j->b == 0 ? pion_aio_sleep(j->io, 3000) : j->b == 1 ? pion_aio_recv(j->io, j->a, c, 8, 3000)
                                                                 : pion_aio_batch_wait(b, &d, 1, 3000);
  pion_aio_batch_close(b);
}
static void test_stubborn(void) {
  int64_t io = io_open(8), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int raw;
  int64_t c = pair(io, l, &raw);
  job j[3] = {{0}};
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 3; i++) go(&j[i], io, t_stubborn, c, i);
  for (int i = 0; i < 3; i++) {
    while (j[i].step < 1) nap(1);
    pion_aio_task_cancel(j[i].id);
    while (j[i].step < 2) nap(1);
  }
  nap(20);
  IS(pion_aio_shutdown(io), 0);
  pion_aio_group_exit();
  for (int i = 0; i < 3; i++) {
    done_with(&j[i]);
    IS(j[i].got[0], PION_AIO_E_CANCELED);
    IS(j[i].got[1], PION_AIO_E_CLOSED);
  }
  hang_up(raw);
}
/* A cancel is for calls on the task's own Io. */
static void t_other_io(void *p) {
  job *j = p;
  char c[8];
  while (!j->step) nap(1);
  j->got[0] = pion_aio_check(j->a);
  j->got[1] = pion_aio_recv(j->a, j->b, c, 8, 0);
  j->got[2] = pion_aio_sleep(j->a, 1);
  j->got[3] = pion_aio_check(j->io);
}
static void test_other_io(void) {
  int64_t io = io_open(4), other = io_open(4), l = pion_aio_listen(other, "127.0.0.1", 9, 0);
  int raw;
  int64_t c = pair(other, l, &raw);
  job j = {0};
  IS(pion_aio_group_enter(io), 0);
  go(&j, io, t_other_io, other, c);
  pion_aio_task_cancel(j.id);
  j.step = 1;
  done_with(&j);
  pion_aio_group_exit();
  IS(j.got[0], 0);
  IS(j.got[1], PION_AIO_E_TIMED_OUT);
  IS(j.got[2], 0);
  IS(j.got[3], PION_AIO_E_CANCELED);
  hang_up(raw);
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_shutdown(other), 0);
}
/* An Io closes only what is its own, also once it is over itself. */
static void test_close_own(void) {
  int64_t io = io_open(4), other = io_open(4), l = pion_aio_listen(other, "127.0.0.1", 9, 0);
  int raw;
  char p[4];
  int64_t c = pair(other, l, &raw), f = pion_aio_open_file(other, g_path, (int32_t)strlen(g_path), 0, 1);
  CHECK(f > 0);
  for (int over = 0; over < 2; over++) {
    pion_aio_close(io, c);
    pion_aio_close(io, l);
    pion_aio_close(io, f);
    pion_aio_close(0, c);
    CHECK(pion_aio_is_open(c) && pion_aio_is_open(l) && pion_aio_is_open(f));
    if (!over) IS(pion_aio_shutdown(io), 0);
  }
  CHECK(put(raw, "x", 1) == 1);
  IS(pion_aio_recv(other, c, p, 4, 5000), 1);
  pion_aio_close(other, c);
  pion_aio_close(other, l);
  pion_aio_close(other, f);
  CHECK(!pion_aio_is_open(c) && !pion_aio_is_open(l) && !pion_aio_is_open(f));
  hang_up(raw);
  IS(pion_aio_shutdown(other), 0);
}
/* ---- Threads for tasks ---- */
typedef struct { _Atomic int64_t task; _Atomic int ran, go; int64_t io; } work;
static void work_run(void *p) {
  work *w = p;
  while (!w->go) nap(1);
  w->ran++;
  IS(pion_aio_check(w->io), w->ran == 1 ? PION_AIO_E_CANCELED : 0); /* it is that task; see `test_start` */
  pion_aio_task_end();
}
static void count_start(void *p) { (*(int *)p)++; }
/* When the system has no thread left both calls say so. Nothing is lost by it: not the task's place, not what the
 * closure holds, not who the caller is. */
static void test_start(int64_t io) {
  work w = {.io = io};
  int handles = pion_aio_test_open_handles();
  IS(pion_aio_group_enter(io), 0);
  for (int left = 0; left < 4; left++) {
    pion_aio_test_threads_left(left);
    for (int i = 0; i < 100; i++) {
      w.ran = 0;
      w.go = 0;
      int64_t t = pion_aio_task_start(io, (void *)(uintptr_t)work_run, &w, NULL, 0);
      if (i >= left) IS(t, -EAGAIN);
      else {
        CHECK(t > 0);
        pion_aio_task_cancel(t);
        w.go = 1;
        while (pion_aio_is_open(t)) nap(1);
      }
      IS(w.ran, i < left);
    }
  }
  int ran = 0;
  pion_aio_test_threads_left(0);
  IS(pion_aio_start(io, (void *)(uintptr_t)count_start, &ran), -EAGAIN);
  IS(ran, 0);
  pion_aio_test_threads_left(-1);
  t_frozen = NULL;
  IS(pion_aio_start(io, (void *)(uintptr_t)count_start, &ran), 0);
  CHECK(t_frozen == &ran);
  pion_aio_group_exit();
  IS(ran, 1);
  IS(g_held, 0);
  IS(pion_aio_test_open_handles(), handles);
}
/* Once `shutdown` or the group is back, nothing is open any more that a task held, however long its closure takes to go: here
 * the last count of a listener of another `Io`. A `shutdown` that the closure itself calls as it goes would wait for itself, and
 * is told so, as in the task. */
typedef struct { void *l; int64_t io; _Atomic int go; } keeper;
static _Atomic int64_t g_kept;
static void keeper_gone(void *p) {
  keeper *k = p;
  nap(20);
  atomic_store(&g_kept, pion_aio_shutdown(k->io));
  pion_rc_dec(k->l);
}
static void keeper_run(void *p) { while (!atomic_load(&((keeper *)p)->go)) nap(1); } /* until it alone has the closure */
static void test_shutdown_closures(void) {
  int64_t other = io_open(4);
  int handles = pion_aio_test_open_handles();
  for (int by_group = 0; by_group < 2; by_group++) {
    int64_t io = io_open(4), l = pion_aio_listen(other, "127.0.0.1", 9, 0);
    keeper *k = pion_alloc(sizeof *k, 8, keeper_gone);
    k->l = own(l);
    k->io = io;
    atomic_store(&g_kept, 0);
    IS(pion_aio_group_enter(io), 0);
    int64_t t = pion_aio_task_start(io, (void *)(uintptr_t)keeper_run, k, NULL, 0);
    CHECK(t > 0);
    pion_rc_dec(k);
    atomic_store(&k->go, 1);
    pion_aio_task_wait(t);
    if (by_group) pion_aio_group_exit();
    else IS(pion_aio_shutdown(io), 0);
    CHECK(!pion_aio_is_open(l));
    IS(pion_aio_test_open_handles(), handles + by_group); /* the `Io` itself. A port that was let go of may be another program's by now. */
    IS(atomic_load(&g_kept), PION_AIO_E_STUCK);
    if (by_group) IS(pion_aio_shutdown(io), 0);
    else pion_aio_group_exit();
  }
  IS(pion_aio_shutdown(other), 0);
}
/* A task that is over makes room for the next one at once: whoever waited for it finds that, whatever its closure still does. */
static void slowly_gone(void *p) { (void)p; nap(1); }
static void nothing_run(void *p) { (void)p; }
static void test_room_behind(void) {
  int64_t io = io_open(1);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 50; i++) {
    void *closure = pion_alloc(8, 8, slowly_gone);
    int64_t t = pion_aio_task_start(io, (void *)(uintptr_t)nothing_run, closure, NULL, 0);
    IS(t > 0 ? 0 : t, 0);
    pion_rc_dec(closure);
    pion_aio_task_wait(t);
  }
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
}
/* A task has its own reference, and its closure is frozen if another thread may take it, before it can begin. So nothing goes
 * wrong when both take long, or when the task is over before `pion_aio_task_start` is back: more start here than may wait to
 * begin (`AHEAD`). */
static void comes_run(void *p) { (void)p; atomic_store(&g_appeared, 1); }
static void says_gone(void *p) { ++**(_Atomic int **)p; }
static void test_kept_first(int64_t io) { /* which is its own */
  static _Atomic int gone[200];
  CHECK(io > 0);
  int closure = 0;
  int n = pion_aio_backend(io) == PION_AIO_FIBERS ? 200 : 4; /* only fibers have an AHEAD, others take a thread each */
  IS(pion_aio_group_enter(io), 0);
  atomic_store(&g_appeared, 0);
  atomic_store(&g_slowly, &closure);
  int64_t t = pion_aio_task_start(io, (void *)(uintptr_t)comes_run, &closure, NULL, 0);
  IS(t > 0 ? 0 : t, 0);
  atomic_store(&g_slowly, NULL);
  for (int i = 0; i < n; i++) {
    _Atomic int **mine = pion_alloc(sizeof *mine, 8, says_gone);
    gone[i] = 0;
    *mine = &gone[i];
    t = pion_aio_task_start(io, (void *)(uintptr_t)nothing_run, mine, NULL, 0);
    IS(t > 0 ? 0 : t, 0);
    IS(gone[i], 0);
    pion_rc_dec(mine);
  }
  pion_aio_group_exit();
  IS(g_appeared, 1);
  for (int i = 0; i < n; i++) IS(gone[i], 1);
  IS(pion_aio_shutdown(io), 0);
}
/* What a task returned is there for everybody who waited for its end, whatever they are, and goes with the last `Future`. */
static _Atomic int g_gone;
static void gone(void *o) { (void)o; g_gone++; }
typedef struct { int64_t io, id; _Atomic int go; void *place[2]; } returns;
static void returns_run(void *p) {
  returns *r = p;
  while (!r->go) IS(pion_aio_sleep(r->io, 1), 0);
  atomic_store(&g_unfrozen, r->place[1] = pion_alloc(8, 4, gone));
}
typedef struct { returns *of; _Atomic int saw; } awaits;
static void awaits_run(void *p) {
  awaits *a = p;
  pion_aio_task_wait(a->of->id);
  a->saw = ((void **)a->of->place[0])[1] == a->of->place[1] && a->of->place[1] && !atomic_load(&g_unfrozen) ? 1 : -1;
}
static void *awaits_main(void *p) { awaits_run(p); return NULL; }
static void *awaits_elsewhere(void *p) { /* as a task of another Io */
  int64_t io = pion_aio_open(g_mode, 4);
  IS(pion_aio_group_enter(io), 0);
  CHECK(pion_aio_task_start(io, (void *)(uintptr_t)awaits_run, p, NULL, 0) > 0);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
  return NULL;
}
static void test_future(int64_t io) {
  for (int round = 0; round < 6; round++) {
    returns r = {.io = io};
    awaits a[8];
    pthread_t t[4];
    int early = round & 1;
    g_gone = 0;
    IS(pion_aio_group_enter(io), 0);
    r.id = pion_aio_task_start(io, (void *)(uintptr_t)returns_run, &r, r.place, 0);
    CHECK(r.id > 0);
    void *f = r.place[0];
    IS(*(int64_t *)f, r.id);
    if (early) { r.go = 1; pion_aio_task_wait(r.id); }
    for (int i = 0; i < 8; i++) a[i] = (awaits){.of = &r};
    for (int i = 0; i < 4; i++) CHECK(!pthread_create(&t[i], NULL, i & 1 ? awaits_elsewhere : awaits_main, &a[i]));
    for (int i = 4; i < 8; i++) CHECK(pion_aio_task_start(io, (void *)(uintptr_t)awaits_run, &a[i], NULL, 0) > 0);
    for (int i = 0; i < 10; i++) IS(pion_aio_sleep(io, 1), 0);
    if (!early) for (int i = 0; i < 8; i++) IS(a[i].saw, 0);
    r.go = 1;
    pion_aio_task_wait(r.id);
    CHECK(((void **)f)[1] == r.place[1]);
    pion_aio_group_exit();
    for (int i = 0; i < 4; i++) CHECK(!pthread_join(t[i], NULL));
    for (int i = 0; i < 8; i++) IS(a[i].saw, 1);
    pion_aio_task_wait(r.id); /* long over */
    pion_rc_dec(r.place[1]);
    IS(g_gone, 0); /* the `Future` has it */
    pion_rc_dec(f);
    IS(g_gone, 1);
  }
  IS(g_held, 0);
}
/* With no handle left a client is not taken and dropped: it waits, and is let in once there is one. */
static void test_full(int64_t io) {
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), b = pion_aio_batch_open(io, 2, 8);
  char p[4];
  for (int batched = 0; batched < 2; batched++) {
    int raw = raw_to(pion_aio_port(io, l));
    CHECK(put(raw, "in", 2) == 2);
    pion_aio_test_full(1);
    int64_t c;
    if (batched) {
      CHECK(pion_aio_batch_submit(b, PION_AIO_ACCEPT, l, 0, 0, 0, 0, 0) > 0);
      IS(one(b).res, -ENFILE);
    } else IS(pion_aio_accept(io, l, 5000), -ENFILE);
    pion_aio_test_full(0);
    if (batched) {
      CHECK(pion_aio_batch_submit(b, PION_AIO_ACCEPT, l, 0, 0, 0, 0, 0) > 0);
      c = one(b).made;
    } else c = pion_aio_accept(io, l, 5000);
    CHECK(c > 0);
    IS(pion_aio_recv(io, c, p, 4, 5000), 2);
    pion_aio_close(io, c);
    hang_up(raw);
  }
  pion_aio_batch_close(b);
  pion_aio_close(io, l);
}
static void test_six(int64_t io) {
  static const char *const hosts[] = {"::1", "localhost"};
  for (int i = 0; i < 2; i++) {
    const char *host = hosts[i];
    int32_t len = (int32_t)strlen(host);
    char p[4];
    int64_t l = pion_aio_listen(io, host, len, 0);
    if (!i && l < 0) { fprintf(stderr, "[%s] no IPv6 here\n", g_name); continue; }
    CHECK(l > 0);
    int64_t c = pion_aio_connect(io, host, len, pion_aio_port(io, l), 60000), s = pion_aio_accept(io, l, 5000);
    IS_OPEN(c);
    IS_OPEN(s);
    IS(pion_aio_send(io, c, "six", 3, 5000), 0);
    IS(pion_aio_recv(io, s, p, 4, 5000), 3);
    pion_aio_close(io, c);
    pion_aio_close(io, s);
    pion_aio_close(io, l);
  }
}
/* Writing past the cache. */
static void test_direct_write(int64_t io) {
  enum { N = 4096 };
  int64_t f = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 1, 1), b = pion_aio_batch_open(io, 2, N);
  if (f < 0) { fprintf(stderr, "[%s] no direct files here: %lld\n", g_name, (long long)f); pion_aio_batch_close(b); return; }
  for (int i = 0; i < 2; i++) {
    static char x[N], y[N];
    int64_t w = buf_of(b);
    memset(x, 'a' + i, N);
    IS(pion_aio_batch_copy_in(b, w, 0, x, N), 0);
    CHECK(pion_aio_batch_submit(b, PION_AIO_WRITE, f, w, 0, N, (int64_t)i * N, 0) > 0);
    pion_aio_done d = one(b);
    IS(d.res, 0);
    CHECK(pion_aio_batch_submit(b, PION_AIO_READ, f, d.buf, 0, N, (int64_t)i * N, 0) > 0);
    d = one(b);
    IS(d.res, N);
    IS(pion_aio_batch_copy_out(b, d.buf, 0, y, N), 0);
    CHECK(!memcmp(x, y, N));
    pion_aio_batch_free(b, d.buf);
  }
  pion_aio_batch_close(b);
  pion_aio_close(io, f);
}
static _Atomic int g_waits_on;
static void *cancel_then(void *p) {
  while (!atomic_load(&g_waits_on)) nap(1);
  nap(20); /* most likely it waits by now */
  pion_aio_task_cancel(*(int64_t *)p);
  return NULL;
}
/* One thread, one batch, one task after another: each can be canceled in it. */
static void test_next_task(int64_t io) {
  int64_t b = pion_aio_batch_open(io, 1, 1);
  pthread_t t;
  pion_aio_done d;
  CHECK(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 60000, 0) > 0);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) {
    int64_t id = pion_aio_test_task(io);
    CHECK(id > 0);
    atomic_store(&g_waits_on, 0);
    CHECK(!pthread_create(&t, NULL, cancel_then, &id));
    pion_aio_task_begin(id);
    if (i == 0) IS(pion_aio_batch_wait(b, &d, 1, 10), 0);
    atomic_store(&g_waits_on, 1);
    IS(pion_aio_batch_wait(b, &d, 1, -1), PION_AIO_E_CANCELED);
    pion_aio_task_end();
    pthread_join(t, NULL);
  }
  pion_aio_group_exit();
  pion_aio_batch_close(b);
}
#ifdef __linux__
/* What this kernel does not answer by itself, but another may. */
static void test_kernel_answers(void) {
  static const int32_t gone[] = {-EAGAIN, -EINTR, -ECONNABORTED};
  int64_t io = io_open(4), l = pion_aio_listen(io, "127.0.0.1", 9, 0), b = pion_aio_batch_open(io, 2, 8);
  pion_aio_done d;
  int raw;
  for (int i = 0; i < 3; i++) {
    int64_t o = sub(b, PION_AIO_ACCEPT, l, 0);
    IS(pion_aio_batch_wait(b, &d, 1, 10), 0);
    pion_aio_test_uring_answer(gone[i]);
    pion_aio_batch_cancel(b, o);
    IS(one(b).res, PION_AIO_E_CANCELED);
  }
  pion_aio_test_uring_answer(-EINTR); /* tried again */
  CHECK(pion_aio_batch_connect(b, "127.0.0.1", 9, pion_aio_port(io, l), 0) > 0);
  d = one(b);
  IS(d.res, 0);
  pion_aio_close(io, d.made);
  pion_aio_close(io, pion_aio_accept(io, l, 5000)); /* the first try */
  pion_aio_close(io, pion_aio_accept(io, l, 5000));
  int64_t c = pair(io, l, &raw);
  pion_aio_test_uring_answer(-EAGAIN); /* waits for the socket, then tries again; the byte before is lost with the lie */
  sub(b, PION_AIO_RECV, c, 0);
  CHECK(put(raw, "x", 1) == 1);
  IS(pion_aio_batch_wait(b, &d, 1, 20), 0);
  CHECK(put(raw, "yz", 2) == 2);
  IS(one(b).res, 2);
  pion_aio_batch_close(b);
  hang_up(raw);
  IS(pion_aio_shutdown(io), 0);
}
/* What a thread of the kernel did may still be in its hands when that place of the batch has its next operation, also in the next batch, which
 * gets the same ring. Each is canceled all the same, and by `close` as well. */
static void test_cancel_behind(void) {
  static const int32_t did[] = {PION_AIO_SYNC, PION_AIO_WRITE, PION_AIO_READ}, waits[] = {PION_AIO_ACCEPT, PION_AIO_RECV, PION_AIO_RECV_ALL};
  pion_aio_test_refuse_uring(11);
  int64_t io = io_open(4), l = pion_aio_listen(io, "127.0.0.1", 9, 0), f = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 0, 1);
  int raw;
  int64_t c = pair(io, l, &raw);
  CHECK(f > 0);
  for (int i = 0; i < 36; i++) {
    int64_t b = pion_aio_batch_open(io, 1, 8), before = sub(b, did[i % 3], f, 0);
    pion_aio_done d = one(b);
    CHECK(d.res >= 0);
    if (d.buf) pion_aio_batch_free(b, d.buf);
    if (i / 18) {
      pion_aio_batch_close(b);
      b = pion_aio_batch_open(io, 1, 8);
    }
    const int k = i / 3 % 3;
    int64_t o = sub(b, waits[k], k ? c : l, 1);
    IS(o & 0xfffff, before & 0xfffff);
    if (i / 9 % 2) {
      IS(pion_aio_batch_wait(b, &d, 1, i % 2), 0);
      pion_aio_batch_cancel(b, o);
      IS(one(b).res, PION_AIO_E_CANCELED);
    }
    pion_aio_batch_close(b);
  }
  hang_up(raw);
  IS(pion_aio_shutdown(io), 0);
  pion_aio_test_refuse_uring(0);
}
/* A door that nobody opens, with room for one before it, who is there already: whoever comes next waits as long as the system tries. Its port. */
static int shut_door(int raw[2]) {
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t len = sizeof a;
  raw[0] = socket(AF_INET, SOCK_STREAM, 0);
  CHECK(!bind(raw[0], (struct sockaddr *)&a, len) && !listen(raw[0], 0) && !getsockname(raw[0], (struct sockaddr *)&a, &len));
  raw[1] = raw_to(ntohs(a.sin_port));
  return ntohs(a.sin_port);
}
/* As Linux before 5.17 has it: a thread of the kernel just takes up what is canceled, so the first cancel finds nothing. It is asked again, and
 * what is over for the program is over for the kernel, too: the byte or the client that comes behind it is there for whoever waits next. */
static void test_cancel_again(void) {
  pion_aio_test_old_ring(1);
  pion_aio_test_refuse_uring(12);
  int64_t io = io_open(4), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int raw, other, door[2], port = shut_door(door);
  char x[8];
  int64_t c = pair(io, l, &raw);
  for (int i = 0; i < 12; i++) {
    int64_t b = pion_aio_batch_open(io, 1, 8), o;
    pion_aio_done d;
    if (i % 3 == 2) CHECK((o = pion_aio_batch_connect(b, "127.0.0.1", 9, port, 1)) > 0);
    else o = i % 3 ? sub(b, PION_AIO_ACCEPT, l, 1) : sub(b, PION_AIO_RECV, c, 1);
    if (i & 1) IS(pion_aio_batch_wait(b, &d, 1, 1), 0);
    if (i < 6) {
      pion_aio_batch_cancel(b, o);
      IS(one(b).res, PION_AIO_E_CANCELED);
      IS(pion_aio_test_batch(b, 1), 0);
      if (i % 3 == 0) {
        CHECK(put(raw, "x", 1) == 1);
        IS(pion_aio_recv(io, c, x, 8, 5000), 1);
      } else if (i % 3 == 1) {
        pion_aio_close(io, pair(io, l, &other));
        hang_up(other);
      }
    }
    pion_aio_batch_close(b);
  }
  /* The ring fails before that, and the close cancels all of them anew. Each is to be asked for again once, not twice: the second is, when the first is
   * long over. */
  int64_t b = pion_aio_batch_open(io, 3, 8), o[3];
  pion_aio_done d;
  for (int i = 0; i < 3; i++) o[i] = sub(b, PION_AIO_ACCEPT, l, 1);
  for (int i = 0; i < 3; i++) pion_aio_batch_cancel(b, o[i * 2 % 3]);
  pion_aio_test_lose_ring();
  while (pion_aio_batch_wait(b, &d, 1, 1) >= 0) {} /* what is over already comes first */
  pion_aio_batch_close(b);
  for (int i = 0; i < 2; i++) hang_up(door[i]);
  hang_up(raw);
  IS(pion_aio_shutdown(io), 0);
  pion_aio_test_refuse_uring(0);
  pion_aio_test_old_ring(0);
}
/* From now on the kernel takes nothing from the one ring there is: that of a batch which was opened behind
 * `pion_aio_test_rings_back`, so that no other is kept and it did not get one with more room than it has to have. */
static void end_ring(void) {
  int ring = -1, null = open("/dev/null", O_RDWR | O_CLOEXEC);
  for (int fd = 3; fd < 1024 && ring < 0; fd++) {
    char at[32], to[64] = "";
    snprintf(at, sizeof at, "/proc/self/fd/%d", fd);
    if (readlink(at, to, sizeof to - 1) > 0 && strstr(to, "io_uring")) ring = fd;
  }
  CHECK(ring > 0);
  CHECK(dup2(null, ring) == ring);
  close(null);
}
/* Room for 8: one waits for wake-ups, 3 connect, 3 cancel them, one more connects, or waits for a cancel of the task that waits for this batch. Then there is
 * none, for good: the next one fails, and so does the batch. */
static void fills_ring(int64_t b, int task, int32_t why) {
  int64_t o[3];
  for (int i = 0; i < 3; i++) o[i] = pion_aio_batch_connect(b, "127.0.0.1", 9, 1, i);
  for (int i = 0; i < 3; i++) pion_aio_batch_cancel(b, o[i]);
  if (!task) CHECK(pion_aio_batch_connect(b, "127.0.0.1", 9, 1, 8) > 0);
  int fds = count_fds();
  CHECK(pion_aio_batch_connect(b, "127.0.0.1", 9, 1, 9) > 0);
  IS(count_fds(), fds);
  pion_aio_done d = one(b);
  IS(d.tag, 9);
  IS(d.res, why);
  IS(pion_aio_batch_wait(b, &d, 1, -1), why);
  pion_aio_batch_close(b);
}
/* The ring is lost under a batch: whoever waits is told, nothing hangs, no descriptor is lost and the handle is over. */
static void test_lost_ring(void) {
  int had = count_fds(), handles = pion_aio_test_open_handles();
  int64_t io = io_open(4), b = pion_aio_batch_open(io, 6, 1);
  end_ring();
  fills_ring(b, 0, -EOPNOTSUPP);
  IS(pion_aio_batch_buf(b), PION_AIO_E_CLOSED);
  IS(pion_aio_is_open(b), 0);
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_test_open_handles(), handles);
  IS(count_fds(), had);
}
/* The table really full, not only said to be: the client stays outside until there is room. */
static void test_table(void) {
  int64_t io = io_open(4), l = pion_aio_listen(io, "127.0.0.1", 9, 0), fake = pion_aio_fake_open(NULL, 0, 1), c;
  int raw = raw_to(pion_aio_port(io, l)), n = 0;
  pion_aio_test_skip_slots((1 << 20) - 70000); /* the rest is enough to see the end of it */
  while ((c = pion_aio_fake_conn(fake, -1)) > 0) n++;
  IS(c, -ENFILE);
  CHECK(n > 60000);
  IS(pion_aio_accept(io, l, 5000), -ENFILE);
  IS(pion_aio_shutdown(fake), 0);
  CHECK((c = pion_aio_accept(io, l, 5000)) > 0);
  hang_up(raw);
  IS(pion_aio_shutdown(io), 0);
}
/* What was parked in a batch that is closed with a lost ring is not looked for any more. */
static void test_lost_parked(void) {
  pion_aio_test_rings_back();
  int64_t io = io_open(4), l = pion_aio_listen(io, "127.0.0.1", 9, 0), b = pion_aio_batch_open(io, 1, 8);
  int raw;
  int64_t c = pair(io, l, &raw);
  pion_aio_done d;
  buf_of(b);
  CHECK(put(raw, "x", 1) == 1);
  CHECK(pion_aio_batch_submit(b, PION_AIO_RECV_ALL, c, 0, 0, 0, 0, 0) > 0);
  pion_aio_batch_wait(b, &d, 1, 10);
  IS(pion_aio_test_parked(io), 1);
  pion_aio_test_lose_ring();
  CHECK(pion_aio_batch_wait(b, &d, 1, 10) < 0);
  pion_aio_batch_close(b);
  IS(pion_aio_test_parked(io), 0);
  pion_aio_close(io, c);
  hang_up(raw);
  IS(pion_aio_shutdown(io), 0);
}
/* It fails once, and the next look would find nothing wrong: what was lost meanwhile nobody knows, so it stays lost. */
static void test_ring_fails_once(void) {
  int fds = count_fds();
  int64_t io = io_open(4), b = pion_aio_batch_open(io, 1, 1);
  pion_aio_done d;
  CHECK(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 10000, 0) > 0);
  pion_aio_test_lose_ring();
  for (int i = 0; i < 3; i++) IS(pion_aio_batch_wait(b, &d, 1, 10), -EBADF);
  pion_aio_batch_close(b);
  IS(pion_aio_shutdown(io), 0);
  IS(count_fds(), fds);
}
#endif
static void *late_sender(void *p) {
  nap(150);
  CHECK(put(*(int *)p, "late", 4) == 4);
  return NULL;
}
/* However many receive at a connection at the same time, each byte comes to one of them, and once. They are counted by their value: from Windows as many come as were sent even where
 * one of them comes twice and another one never (`recv_now`). */
enum { DIFFERENT = 240, OF_EACH = 60, TAKERS = 6 };
enum { WITH_RECV, WITH_BATCHES, WITH_BOTH, TAKES };
static _Atomic int32_t g_of[DIFFERENT + 1];
static void are_taken(const uint8_t *b, int64_t n) {
  for (int64_t i = 0; i < n; i++) {
    CHECK(b[i] && b[i] <= DIFFERENT);
    atomic_fetch_add(&g_of[b[i]], 1);
  }
}
static int64_t takes_bytes(int64_t io, int64_t c, int way, int nth) { /* up to 1, 3, 5 or 7 at a time, until the end */
  const int32_t size = nth % 4 * 2 + 1;
  uint8_t x[8];
  if (way == WITH_RECV || (way == WITH_BOTH && nth % 2)) {
    int64_t n;
    while ((n = pion_aio_recv(io, c, x, size, 20000)) > 0) are_taken(x, n);
    return n;
  }
  const int64_t b = pion_aio_batch_open(io, 2, size);
  int64_t last = 0;
  CHECK(b > 0);
  for (int i = 0; i < 2; i++) sub(b, PION_AIO_RECV, c, 0);
  for (int left = 2; left;) {
    const pion_aio_done d = one(b);
    if (d.res > 0) {
      IS(pion_aio_batch_copy_out(b, d.buf, 0, x, (int32_t)d.res), 0);
      are_taken(x, d.res);
    }
    if (d.buf) pion_aio_batch_free(b, d.buf);
    if (d.res > 0) sub(b, PION_AIO_RECV, c, 0);
    else { last = d.res; left--; }
  }
  pion_aio_batch_close(b);
  return last;
}
static void *puts_bytes(void *p) {
  const int raw = *(int *)p;
  uint8_t all[DIFFERENT];
  for (int i = 0; i < DIFFERENT; i++) all[i] = (uint8_t)(i + 1);
  for (int i = 0; i < OF_EACH; i++) IS(put(raw, all, DIFFERENT), DIFFERENT);
  IS(shutdown(raw, SHUT_WR), 0);
  return NULL;
}
static void came_once(int sent, int way, int each) {
  static const char *const how[][TAKES] = {{"with recv", "with batches", "with both"}, {"with send", "with batches that send", "with both that send"}};
  int again = 0, never = 0;
  for (int i = 1; i <= DIFFERENT; i++) {
    const int n = atomic_exchange(&g_of[i], 0) - each;
    if (n > 0) again += n;
    else never -= n;
  }
  SAY_WHY(again || never, "%s: of %d bytes %d came once more, and %d never\n", how[sent][way], DIFFERENT * each, again, never);
  CHECK(!again && !never);
}
static void t_takes(void *p) {
  job *j = p;
  j->got[0] = takes_bytes(j->io, j->a, (int)j->b % TAKES, (int)j->b / TAKES);
}
static void test_bytes_once(int64_t io, int64_t l) {
  for (int way = 0; way < TAKES; way++) {
    int raw;
    const int64_t c = pair(io, l, &raw);
    job j[TAKERS] = {{0}};
    pthread_t t;
    IS(pion_aio_group_enter(io), 0);
    CHECK(!pthread_create(&t, NULL, puts_bytes, &raw));
    for (int i = 0; i < TAKERS; i++) go(&j[i], io, t_takes, c, way + i * TAKES);
    for (int i = 0; i < TAKERS; i++) { done_with(&j[i]); IS(j[i].got[0], 0); }
    pion_aio_group_exit();
    CHECK(!pthread_join(t, NULL));
    came_once(0, way, OF_EACH);
    hang_up(raw);
    pion_aio_close(io, c);
  }
}
/* And the other way round: as many send there at the same time, each of them bytes of 40 values of its own, up to 1, 3, 5 or 7 at a time. Each of these sends ends, and each byte
 * comes once. */
enum { ITS_VALUES = DIFFERENT / TAKERS, OF_EACH_SENT = 10 };
static int32_t next_bytes(uint8_t *x, int nth, int at) {
  const int size = nth % 4 * 2 + 1, left = ITS_VALUES * OF_EACH_SENT - at, n = left < size ? left : size;
  for (int i = 0; i < n; i++) x[i] = (uint8_t)(nth * ITS_VALUES + (at + i) % ITS_VALUES + 1);
  return n;
}
static void gives_bytes(int64_t io, int64_t c, int way, int nth) {
  uint8_t x[8];
  int32_t n;
  if (way == WITH_RECV || (way == WITH_BOTH && nth % 2)) {
    for (int at = 0; (n = next_bytes(x, nth, at)); at += n) IS(pion_aio_send(io, c, x, n, 20000), 0);
    return;
  }
  const int64_t b = pion_aio_batch_open(io, 2, sizeof x);
  int under_way = 0;
  CHECK(b > 0);
  for (int at = 0; (n = next_bytes(x, nth, at)) || under_way; at += n) {
    if (!n || under_way == 2) {
      const pion_aio_done d = one(b);
      IS(d.res, 0);
      pion_aio_batch_free(b, d.buf);
      under_way--;
    }
    if (!n) continue;
    const int64_t h = buf_of(b);
    IS(pion_aio_batch_copy_in(b, h, 0, x, n), 0);
    CHECK(pion_aio_batch_submit(b, PION_AIO_SEND, c, h, 0, n, 0, 0) > 0);
    under_way++;
  }
  pion_aio_batch_close(b);
}
static void *gets_bytes(void *p) {
  const int raw = *(int *)p;
  uint8_t x[512];
  int n;
  while ((n = get(raw, x, sizeof x)) > 0) are_taken(x, n);
  IS(n, 0);
  return NULL;
}
static void t_gives(void *p) {
  job *j = p;
  gives_bytes(j->io, j->a, (int)j->b % TAKES, (int)j->b / TAKES);
}
static void test_bytes_sent_once(int64_t io, int64_t l) {
  for (int way = 0; way < TAKES; way++) {
    int raw;
    const int64_t c = pair(io, l, &raw);
    job j[TAKERS] = {{0}};
    pthread_t t;
    CHECK(!pthread_create(&t, NULL, gets_bytes, &raw));
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < TAKERS; i++) go(&j[i], io, t_gives, c, way + i * TAKES);
    for (int i = 0; i < TAKERS; i++) done_with(&j[i]);
    pion_aio_group_exit();
    pion_aio_close(io, c);
    CHECK(!pthread_join(t, NULL));
    came_once(1, way, OF_EACH_SENT);
    hang_up(raw);
  }
}
#ifdef _WIN32
/* Whoever receives there has the connection alone for that call, whichever way it does that (`recv_now`), and nobody waits for one at another connection. */
void pion_aio_test_gap(void (*f)(int32_t));
enum { RECEIVES = 5 };
static struct { int64_t io, c[2]; _Atomic int inside, together, other; } g_goes_in;
static _Thread_local int t_receives; /* 1: at the first of the two, 2: at the other one */
static void holds_inside(int32_t at) {
  if (at != 57 || !t_receives) return;
  if (t_receives == 2) { g_goes_in.other = 1; return; }
  if (atomic_fetch_add(&g_goes_in.inside, 1)) g_goes_in.together = 1;
  UNTIL(g_goes_in.other);
  nap(2);
  atomic_fetch_sub(&g_goes_in.inside, 1);
}
static void *receives_there(void *p) {
  const int way = (int)(intptr_t)p;
  const int64_t b = way == 2 ? pion_aio_batch_open(g_goes_in.io, 1, 1) : 0;
  char x;
  t_receives = way == 3 ? 2 : 1;
  if (way == 3) UNTIL(g_goes_in.inside);
  for (int i = 0; i < (way == 3 ? 1 : RECEIVES); i++) {
    if (way != 2) { IS(pion_aio_recv(g_goes_in.io, g_goes_in.c[way == 3], &x, 1, way == 1 ? 0 : -1), 1); continue; }
    sub(b, PION_AIO_RECV, g_goes_in.c[0], 0);
    const pion_aio_done d = one(b);
    IS(d.res, 1);
    pion_aio_batch_free(b, d.buf);
  }
  if (b) pion_aio_batch_close(b);
  t_receives = 0;
  return NULL;
}
static void test_receives_alone(int64_t io, int64_t l) {
  int raw[2];
  pthread_t t[4];
  memset(&g_goes_in, 0, sizeof g_goes_in);
  g_goes_in.io = io;
  for (int i = 0; i < 2; i++) g_goes_in.c[i] = pair(io, l, &raw[i]);
  IS(put(raw[0], "abcdefghijklmno", 3 * RECEIVES), 3 * RECEIVES);
  IS(put(raw[1], "x", 1), 1);
  are_through(raw, 2);
  pion_aio_test_gap(holds_inside);
  for (int i = 0; i < 4; i++) CHECK(!pthread_create(&t[i], NULL, receives_there, (void *)(intptr_t)i));
  for (int i = 0; i < 4; i++) CHECK(!pthread_join(t[i], NULL));
  pion_aio_test_gap(NULL);
  IS(g_goes_in.together, 0);
  for (int i = 0; i < 2; i++) { hang_up(raw[i]); pion_aio_close(io, g_goes_in.c[i]); }
}
#endif
static void test_tasks(int64_t io, int64_t l) {
  int raw;
  job j[4] = {{0}};
  IS(pion_aio_test_task(io), PION_AIO_E_INVALID); /* outside of a group */
  IS(pion_aio_group_enter(io), 0);
  if (g_mode == PION_AIO_SINGLE) {
    IS(pion_aio_test_task(io), PION_AIO_E_NO_CONCURRENCY);
    pion_aio_group_exit();
    return;
  }
  int64_t c = pair(io, l, &raw);
  /* A thread outside of the Io brings the data later: the task waits for it, and nothing calls it stuck. */
  pthread_t t;
  go(&j[0], io, t_recv_twice, c, 0);
  CHECK(!pthread_create(&t, NULL, late_sender, &raw));
  done_with(&j[0]);
  pthread_join(t, NULL);
  IS(j[0].got[0], 4);
  IS(j[0].got[1], PION_AIO_E_TIMED_OUT);
  go(&j[0], io, t_recv_twice, c, 0);
  while (!j[0].step) nap(1);
  nap(10);
  pion_aio_task_cancel(j[0].id);
  done_with(&j[0]);
  IS(j[0].got[0], PION_AIO_E_CANCELED);
  IS(j[0].got[1], PION_AIO_E_TIMED_OUT);
  pion_aio_task_cancel(j[0].id); /* it has ended */
  /* All kinds of waiting, ended by one cancel of the group, also one level down. */
  go(&j[0], io, t_accept, l, 0);
  go(&j[1], io, t_sleep, 0, 0);
  go(&j[2], io, t_batch, 0, 0);
  go(&j[3], io, t_nested, 0, 0);
  for (int i = 0; i < 4; i++) while (!j[i].step) nap(1);
  nap(10);
  IS(pion_aio_group_cancel(io), 0);
  for (int i = 0; i < 4; i++) {
    done_with(&j[i]);
    IS(j[i].got[0], PION_AIO_E_CANCELED);
  }
  IS(j[1].got[1], 0);
  IS(j[2].got[1], 0);
  /* The group can be used again. Closed from another thread; a shutdown by a task that it waits for. */
  go(&j[0], io, t_accept, l, 0);
  while (!j[0].step) nap(1);
  nap(10);
  pion_aio_close(io, l);
  done_with(&j[0]);
  IS(j[0].got[0], PION_AIO_E_CLOSED);
  go(&j[0], io, t_shutdown, 0, 0);
  done_with(&j[0]);
  IS(j[0].got[0], PION_AIO_E_STUCK);
  pion_aio_group_exit();
  hang_up(raw);
}

static void *shut(void *p) {
  nap(20);
  IS(pion_aio_shutdown(*(int64_t *)p), 0);
  return NULL;
}
/* Nothing can begin once the `Io` is shut down: whoever waits hears that, also with nothing under way. What is over comes first, and that a task was canceled next. */
static void t_shut_batch(void *p) {
  job *j = p;
  int64_t b = pion_aio_batch_open(j->io, 1, 1), more;
  pion_aio_done d;
  j->step = 1;
  while ((more = pion_aio_batch_open(j->io, 1, 1)) > 0) pion_aio_batch_close(more);
  for (int i = 0; i < 2; i++) j->got[i] = pion_aio_batch_wait(b, &d, 1, -1);
  pion_aio_batch_close(b);
}
static void test_shut_batch(int64_t io) {
  int64_t b[3];
  pthread_t t;
  job j = {0};
  pion_aio_done d;
  for (int i = 0; i < 3; i++) CHECK((b[i] = pion_aio_batch_open(io, 1, 1)) > 0);
  CHECK(pion_aio_batch_submit(b[0], PION_AIO_TIMER, 0, 0, 0, 0, 0, 7) > 0);
  IS(pion_aio_batch_wait(b[1], &d, 1, -1), 0);
  pion_aio_batch_waker(b[2]);
  if (g_mode != PION_AIO_SINGLE) {
    IS(pion_aio_group_enter(io), 0);
    go(&j, io, t_shut_batch, 0, 0);
    while (!j.step) nap(1);
  }
  CHECK(!pthread_create(&t, NULL, shut, &io));
  pthread_join(t, NULL);
  IS(one(b[0]).tag, 7);
  for (int i = 0; i < 6; i++) IS(pion_aio_batch_wait(b[i % 3], &d, 1, i / 3 - 1), PION_AIO_E_CLOSED);
  if (g_mode != PION_AIO_SINGLE) {
    done_with(&j);
    IS(j.got[0], PION_AIO_E_CANCELED);
    IS(j.got[1], PION_AIO_E_CLOSED);
    pion_aio_group_exit();
  }
  for (int i = 0; i < 3; i++) pion_aio_batch_close(b[i]);
}
/* Shutdown ends what waits, also in a thread that is no task, and refuses what comes later. */
static void test_shutdown(void) {
  int64_t io = io_open(8), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  pthread_t t;
  job j = {0};
  if (g_mode != PION_AIO_SINGLE) {
    IS(pion_aio_group_enter(io), 0);
    go(&j, io, t_sleep, 0, 0);
    while (!j.step) nap(1);
  }
  int64_t b = pion_aio_batch_open(io, 4, 16);
  pion_aio_done d;
  CHECK(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 60000, 0) > 0);
  CHECK(!pthread_create(&t, NULL, shut, &io));
  IS(pion_aio_batch_wait(b, &d, 1, -1), PION_AIO_E_CLOSED);
  pthread_join(t, NULL);
  if (g_mode != PION_AIO_SINGLE) {
    done_with(&j);
    CHECK(j.got[0] == PION_AIO_E_CANCELED && j.got[1] == PION_AIO_E_CLOSED);
    IS(pion_aio_test_task(io), PION_AIO_E_CLOSED);
    pion_aio_group_exit();
  }
  pion_aio_batch_close(b);
  IS(pion_aio_accept(io, l, -1), PION_AIO_E_CLOSED);
  IS(pion_aio_sleep(io, 1), PION_AIO_E_CLOSED);
  IS(pion_aio_group_enter(io), PION_AIO_E_CLOSED);
}

/* Operations of a batch where every one needs a thread: refused when there is none, never left waiting behind
 * another that cannot end. A pool that merely queues them hangs here. */
static void test_must_be_concurrent(void) {
  int64_t io = io_open(1), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int raw;
  int64_t c = pair(io, l, &raw), b = pion_aio_batch_open(io, 4, 16);
  sub(b, PION_AIO_ACCEPT, l, 0);
  int64_t r = pion_aio_batch_submit(b, PION_AIO_RECV, c, buf_of(b), 0, -1, 0, 1);
  if (g_mode == PION_AIO_THREADS) IS(r, PION_AIO_E_NO_CONCURRENCY);
  else {
    CHECK(r > 0);
    CHECK(put(raw, "x", 1) == 1);
    IS(one(b).tag, 1);
  }
  pion_aio_batch_close(b);
  hang_up(raw);
  IS(pion_aio_shutdown(io), 0);
}

/* A pool thread that was woken but does not run yet is not free: what comes right behind needs one of its own, or
 * it waits for an operation that never ends. */
static void test_pool_wakeup(void) {
  for (int round = 0; round < 40; round++) {
    int64_t io = io_open(8), l = pion_aio_listen(io, "127.0.0.1", 9, 0), b = pion_aio_batch_open(io, 4, 16);
    int64_t f = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 0, 1);
    int raw;
    int64_t c = pair(io, l, &raw);
    CHECK(put(raw, "x", 1) == 1);
    sub(b, PION_AIO_SYNC, f, 0);
    IS(one(b).res, 0);
    if (round % 2) nap(1); /* the thread sleeps again */
    sub(b, PION_AIO_ACCEPT, l, 1);
    sub(b, PION_AIO_RECV, c, 2);
    IS(one(b).tag, 2);
    pion_aio_batch_close(b);
    hang_up(raw);
    IS(pion_aio_shutdown(io), 0);
  }
}

/* The system has no thread left: the operation ends with that error, and a later one works again. */
static void test_no_thread(void) {
  int64_t io = io_open(8), b = pion_aio_batch_open(io, 2, 16);
  int64_t f = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 0, 1);
  pion_aio_test_no_thread();
  sub(b, PION_AIO_SYNC, f, 0);
  IS(one(b).res, -EAGAIN);
  sub(b, PION_AIO_SYNC, f, 1);
  IS(one(b).res, 0);
  pion_aio_batch_close(b);
  IS(pion_aio_shutdown(io), 0);
}

/* A connection accepted for a batch that is closed before anyone heard of it does not stay open. */
static void test_unheard_accept(int64_t io, int64_t l) {
  for (int i = 0; i < 20; i++) {
    int before = pion_aio_test_open_handles(), raw = raw_to(pion_aio_port(io, l));
    int64_t b = pion_aio_batch_open(io, 2, 1);
    pion_aio_done d;
    sub(b, PION_AIO_ACCEPT, l, 0);
    CHECK(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 0, 0) > 0);
    if (i % 2) IS(pion_aio_batch_wait(b, &d, 1, -1), 1);
    if (i % 4 > 1) nap(1);
    int accepted = i % 2 && d.kind == PION_AIO_ACCEPT;
    pion_aio_batch_close(b);
    if (accepted) pion_aio_close(io, d.made);
    IS(pion_aio_test_open_handles(), before);
    leaves_door(io, l, raw);
  }
}

/* A batch is closed with a receive that is over and that nobody heard of: what that took is lost, as `close` says, but its connection goes on. */
static void test_unheard_receive(int64_t io, int64_t l) {
  int64_t c[2], b = pion_aio_batch_open(io, 2, 8);
  int raw[2];
  pion_aio_done d;
  for (int i = 0; i < 2; i++) {
    c[i] = pair(io, l, &raw[i]);
    sub(b, PION_AIO_RECV, c[i], i);
    CHECK(put(raw[i], "a", 1) == 1);
  }
  IS(pion_aio_batch_wait(b, &d, 1, 5000), 1);
  pion_aio_batch_close(b);
  for (int i = 0; i < 2; i++) {
    char x = 0;
    CHECK(put(raw[i], "z", 1) == 1);
    while (x != 'z') IS(pion_aio_recv(io, c[i], &x, 1, 5000), 1);
    pion_aio_close(io, c[i]);
    hang_up(raw[i]);
  }
}
/* What Pion has closes its handle once the last count is gone, also behind a close by hand, and an operation of a batch
 * counts until its event was handed out. */
static void *of(pion_aio_done d, int64_t h) {
  void *o;
  IS(d.target, h);
  pion_aio_give(d.obj, &o);
  CHECK(o);
  IS(*(int64_t *)o, h);
  return o;
}
/* Submits as Pion does: `o` stays the caller's, the batch gets a count of its own. */
static void kept(int64_t b, int32_t kind, void *o, int64_t at) {
  int32_t buffer = kind == PION_AIO_RECV || kind == PION_AIO_SEND;
  int64_t op = pion_aio_batch_submit(b, kind, *(int64_t *)o, buffer ? buf_of(b) : 0, 0, buffer ? -1 : 0, at, 0);
  void *place = o;
  CHECK(op > 0);
  pion_rc_inc(o);
  pion_aio_batch_keep(b, op, &place);
  CHECK(!place);
}
static void test_owned(void) {
  int before = pion_aio_test_open_handles(), raw[4], n = 0;
  int64_t io = io_open(8), h = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int32_t port = pion_aio_port(io, h);
  void *l = own(h), *o[2];
  pion_aio_done d;
  char x[4];
  int64_t a = pair(io, h, &raw[0]);
  void *c = own(a);
  pion_rc_inc(c);
  pion_rc_dec(c);
  IS(pion_aio_is_open(a), 1);
  pion_rc_dec(c);
  IS(pion_aio_is_open(a), 0);
  IS(get(raw[0], x, 1), 0); /* and the peer sees it */
  hang_up(raw[0]);
  /* Closed by hand, and its place taken by another one: that stays open. */
  a = pair(io, h, &raw[0]);
  c = own(a);
  pion_aio_close(io, a);
  int64_t next = pair(io, h, &raw[1]);
  IS(next & 0xfffff, a & 0xfffff);
  pion_rc_dec(c);
  IS(pion_aio_is_open(next), 1);
  pion_aio_close(io, next);
  hang_up(raw[0]);
  hang_up(raw[1]);
  int64_t f = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 0, 0);
  void *file = own(f);
  int64_t b = pion_aio_batch_open(io, 4, 16);
  kept(b, PION_AIO_SYNC, file, 0);
  pion_rc_dec(file);
  IS(pion_aio_is_open(f), 1);
  d = one(b);
  IS(pion_aio_is_open(f), 1);
  pion_rc_dec(of(d, f));
  IS(pion_aio_is_open(f), 0);
  CHECK(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 0, 0) > 0); /* in the place of that operation */
  IS(one(b).obj, 0);
  /* The program let go of all: the listener, then the connection, while the batch works with them. */
  kept(b, PION_AIO_ACCEPT, l, 0);
  pion_rc_dec(l);
  IS(pion_aio_is_open(h), 1);
  raw[0] = raw_to(port);
  d = one(b);
  IS(d.res, 0);
  a = d.made;
  c = own(a);
  pion_rc_dec(of(d, h));
  IS(pion_aio_is_open(h), 0);
  kept(b, PION_AIO_RECV, c, 0);
  kept(b, PION_AIO_SEND, c, 0);
  pion_rc_dec(c);
  CHECK(put(raw[0], "abc", 3) == 3);
  o[0] = of(one(b), a);
  IS(pion_aio_is_open(a), 1);
  o[1] = of(one(b), a);
  CHECK(o[0] == o[1]);
  pion_rc_dec(o[0]);
  IS(pion_aio_is_open(a), 1);
  pion_rc_dec(o[1]);
  IS(pion_aio_is_open(a), 0);
  hang_up(raw[0]);
  /* A standing receive counts for itself and for every piece it brought. */
  h = pion_aio_listen(io, "127.0.0.1", 9, 0);
  l = own(h);
  a = pair(io, h, &raw[0]);
  c = own(a);
  kept(b, PION_AIO_RECV_ALL, c, 0);
  pion_rc_dec(c);
  CHECK(put(raw[0], "abc", 3) == 3);
  d = one(b);
  IS(d.kind, PION_AIO_RECV_ALL);
  pion_aio_batch_free(b, d.buf);
  pion_rc_dec(of(d, a));
  IS(pion_aio_is_open(a), 1);
  hang_up(raw[0]);
  do { d = one(b); c = of(d, a); n++; IS(pion_aio_is_open(a), 1); pion_rc_dec(c); } while (d.kind == PION_AIO_RECV_ALL);
  IS(n, 1);
  IS(pion_aio_is_open(a), 0);
  /* A batch that is closed lets go of what it had, also of pieces and clients that nobody asked for. */
  for (int i = 0; i < 4; i++) {
    a = pair(io, h, &raw[0]);
    c = own(a);
    kept(b, i % 2 ? PION_AIO_RECV_ALL : PION_AIO_RECV, c, 0);
    kept(b, PION_AIO_ACCEPT, l, 0);
    CHECK(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 0, 0) > 0);
    raw[1] = raw_to(port = pion_aio_port(io, h));
    if (i > 1) CHECK(put(raw[0], "abc", 3) == 3);
    d = one(b);
    if (d.obj) pion_rc_dec((void *)(intptr_t)d.obj);
    if (d.made) pion_aio_close(io, d.made);
    if (d.buf) pion_aio_batch_free(b, d.buf);
    pion_rc_dec(c);
    pion_aio_batch_close(b);
    IS(pion_aio_is_open(a), 0);
    b = pion_aio_batch_open(io, 4, 16);
    hang_up(raw[0]);
    leaves_door(io, h, raw[1]);
  }
  /* It goes after the Io. */
  a = pair(io, h, &raw[0]);
  c = own(a);
  pion_aio_batch_close(b);
  IS(pion_aio_shutdown(io), 0);
  pion_rc_dec(c);
  pion_rc_dec(l);
  hang_up(raw[0]);
  CHECK(!g_made);
  IS(pion_aio_test_open_handles(), before);
}
/* What a fake accepts closes with whoever accepted it. */
static void test_fake_owned(void) {
  g_name = "fake, owned";
  int before = pion_aio_test_open_handles();
  int64_t io = pion_aio_fake_open(NULL, 0, 4), l = pion_aio_fake_listener(io), c[3], b = pion_aio_batch_open(io, 2, 4);
  for (int i = 0; i < 3; i++) {
    c[i] = pion_aio_fake_conn(io, -1);
    IS(pion_aio_fake_client(io, l, c[i], 0), 0);
  }
  IS(pion_aio_accept(io, l, -1), c[0]);
  pion_rc_dec(own(c[0]));
  IS(pion_aio_is_open(c[0]), 0);
  void *own_l = own(l);
  kept(b, PION_AIO_ACCEPT, own_l, 0);
  kept(b, PION_AIO_ACCEPT, own_l, 0);
  pion_rc_dec(own_l);
  pion_aio_done d = one(b); /* the other client stays with the batch */
  pion_rc_dec(of(d, l));
  IS(d.made, c[1]);
  pion_rc_dec(own(c[1]));
  IS(pion_aio_is_open(c[1]), 0);
  IS(pion_aio_is_open(l), 1);
  pion_aio_batch_close(b);
  IS(pion_aio_is_open(l), 0);
  IS(pion_aio_shutdown(io), 0);
  CHECK(!g_made);
  IS(pion_aio_test_open_handles(), before);
}

/* A crowd at the door: a batch with many accepts takes as many clients in one turn, and tells of them by turns with
 * what the clients already here have ended, also while there is always something else to tell. */
static void test_crowd(int64_t io, int64_t l) {
  enum { N = 12 };
  int raw[N], crowd[N], got = 0;
  int64_t c[N], op[N], b = pion_aio_batch_open(io, 3 * N, 16);
  int32_t port = pion_aio_port(io, l);
  pion_aio_done d[N];
  crowd_at(port, crowd, N);
  for (int i = 0; i < N; i++) sub(b, PION_AIO_ACCEPT, l, i);
  while (got < N) {
    int n = pion_aio_batch_wait(b, d + got, N - got, 5000);
    CHECK(n > 0);
#ifndef _WIN32 /* there each may have a packet of its own */
    if (g_mode != PION_AIO_THREADS) IS(n, N);
#endif
    got += n;
  }
  for (int i = 0; i < N; i++) { CHECK(d[i].made > 0); pion_aio_close(io, d[i].made); hang_up(crowd[i]); }

  /* One is canceled, the listener stays with the others. */
  for (int i = 0; i < 3; i++) op[i] = sub(b, PION_AIO_ACCEPT, l, i);
  IS(pion_aio_batch_wait(b, d, 1, 5), 0);
  pion_aio_batch_cancel(b, op[1]);
  *d = one(b);
  CHECK(d->res == PION_AIO_E_CANCELED && d->tag == 1);
  for (int i = 0; i < 2; i++) {
    crowd[i] = raw_to(port);
    *d = one(b);
    CHECK(d->made > 0 && d->tag != 1);
    pion_aio_close(io, d->made);
    hang_up(crowd[i]);
  }

  if (g_mode != PION_AIO_THREADS) {
    for (int i = 0; i < N; i++) { c[i] = pair(io, l, &raw[i]); CHECK(put(raw[i], "x", 1) == 1); }
    crowd_at(port, crowd, 2);
    are_through(raw, N);
    CHECK(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 0, 0) > 0);
    IS(one(b).kind, PION_AIO_TIMER); /* no accept came last */
    for (int i = 0; i < N; i++) sub(b, PION_AIO_RECV, c[i], i);
    for (int i = 0; i < 2; i++) sub(b, PION_AIO_ACCEPT, l, N);
    nap(20);
    for (int i = 0; i < 4; i++) {
      d[i] = one(b);
      IS(d[i].kind, i % 2 ? PION_AIO_RECV : PION_AIO_ACCEPT);
      if (d[i].made) { pion_aio_close(io, d[i].made); hang_up(crowd[i / 2]); }
    }
    for (int i = 2; i < N; i++) IS(one(b).kind, PION_AIO_RECV);
    for (int i = 0; i < N; i++) { pion_aio_close(io, c[i]); hang_up(raw[i]); }

    for (int i = 0; i < 4; i++) {
      crowd_at(port, crowd, 1);
      sub(b, PION_AIO_ACCEPT, l, 0); /* the system finds the two together */
      int turns = 0;
      do {
        CHECK(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 0, 0) > 0);
        *d = one(b);
      } while (d->kind == PION_AIO_TIMER && ++turns < 4);
      IS(d->kind, PION_AIO_ACCEPT);
      pion_aio_close(io, d->made);
      hang_up(crowd[0]);
      while (turns-- >= 0 && pion_aio_batch_wait(b, d, N, 0) > 0) {}
    }
  }

  /* All of them hear that the listener is over. */
  int64_t other = pion_aio_listen(io, "127.0.0.1", 9, 0);
  for (int i = 0; i < N; i++) sub(b, PION_AIO_ACCEPT, other, i);
  int64_t t = pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 5, 0);
  CHECK(t > 0);
  while (pion_aio_batch_wait(b, d, 1, 5000) == 1 && d->kind != PION_AIO_TIMER) {}
  pion_aio_close(io, other);
  for (int i = 0; i < N; i++) IS(one(b).res, PION_AIO_E_CLOSED);
  pion_aio_batch_close(b);
}

/* Connections that always have something more do not keep the others waiting: the system is asked again soon. */
static void test_fair(int64_t io) {
  enum { HOT = 100 };
  if (g_mode == PION_AIO_THREADS) return; /* there each waits in a thread of its own */
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), b = pion_aio_batch_open(io, HOT + 1, 1);
  int raw[HOT + 1];
  int64_t c[HOT + 1];
  static char much[4000];
  pion_aio_done d[HOT + 1];
  for (int i = 0; i <= HOT; i++) c[i] = pair(io, l, &raw[i]);
  sub(b, PION_AIO_RECV, c[HOT], HOT);
  IS(pion_aio_batch_wait(b, d, 1, 5), 0);
  for (int i = 0; i < HOT; i++) CHECK(put(raw[i], much, sizeof much) == sizeof much);
  are_through(raw, HOT);
  for (int i = 0; i < HOT; i++) sub(b, PION_AIO_RECV, c[i], i);
  int handed = 0, late = 0;
  for (int quiet = 1; quiet; ) {
    int n = pion_aio_batch_wait(b, d, HOT + 1, 5000);
    CHECK(n > 0 && n <= 32);
    if (!handed) { CHECK(put(raw[HOT], "x", 1) == 1); is_through(raw[HOT]); } /* now, behind all the others */
    for (int i = 0; i < n; i++) {
      IS(d[i].res, 1);
      pion_aio_batch_free(b, d[i].buf);
      if (d[i].tag == HOT) { quiet = 0; late = handed; }
      else sub(b, PION_AIO_RECV, c[d[i].tag], d[i].tag);
      handed++;
    }
  }
  if (late > 4 * HOT) { fprintf(stderr, "[%s] %d receives came before the quiet one\n", g_name, late); abort(); } /* 32 until the system is asked, then all in front */
  pion_aio_batch_close(b);
  for (int i = 0; i <= HOT; i++) { pion_aio_close(io, c[i]); hang_up(raw[i]); }
  pion_aio_close(io, l);
}
/* Nor does the pool, when it is through with something at each `wait`, keep out what the system says of a socket. */
static void test_fair_to_sockets(int64_t io) {
  int raw;
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), c = pair(io, l, &raw), f = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 0, 1);
  int64_t b = pion_aio_batch_open(io, 2, 1);
  pion_aio_done d;
  CHECK(f > 0 && b > 0);
  sub(b, PION_AIO_RECV, c, 1);
  IS(pion_aio_batch_wait(b, &d, 1, 5), 0);
  CHECK(put(raw, "x", 1) == 1);
  is_through(raw);
  for (int synced = 0;; synced++) {
    sub(b, PION_AIO_SYNC, f, 2);
    nap(5); /* it is over before the `wait` */
    IS(pion_aio_batch_wait(b, &d, 1, 5000), 1);
    if (d.tag == 1) break;
    if (synced == 100) { fprintf(stderr, "[%s] %d syncs came before the byte\n", g_name, synced); abort(); }
  }
  IS(d.res, 1);
  pion_aio_batch_close(b);
  pion_aio_close_file(io, f);
  pion_aio_close(io, c);
  hang_up(raw);
  pion_aio_close(io, l);
}
/* Nor do they keep new clients out: with few accepts under way each has to come back soon, however many are busy. */
static void test_crowd_busy(int64_t io) {
  enum { HOT = 200, NEW = 60, ACCEPTS = 4 };
  if (g_mode == PION_AIO_THREADS) return;
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), b = pion_aio_batch_open(io, HOT + ACCEPTS, 1), c[HOT];
  int raw[HOT], crowd[NEW], got = 0, handed = 0;
  static char much[8000];
  pion_aio_done d[32];
  for (int i = 0; i < HOT; i++) { c[i] = pair(io, l, &raw[i]); CHECK(put(raw[i], much, sizeof much) == sizeof much); }
  are_through(raw, HOT);
  for (int i = 0; i < ACCEPTS; i++) sub(b, PION_AIO_ACCEPT, l, HOT);
  for (int i = 0; i < HOT; i++) sub(b, PION_AIO_RECV, c[i], i);
  while (got < NEW) {
    int n = pion_aio_batch_wait(b, d, 32, 5000);
    CHECK(n > 0);
    if (!handed) crowd_at(pion_aio_port(io, l), crowd, NEW);
    for (int i = 0; i < n; i++) {
      if (d[i].tag == HOT) {
        CHECK(d[i].made > 0);
        pion_aio_close(io, d[i].made);
        got++;
        sub(b, PION_AIO_ACCEPT, l, HOT);
        continue;
      }
      IS(d[i].res, 1);
      pion_aio_batch_free(b, d[i].buf);
      sub(b, PION_AIO_RECV, c[d[i].tag], d[i].tag);
      handed++;
    }
  }
  /* At most one turn of all the others for each time the accepts start again. Linux 7.0 needs that, 6.8 a third, epoll
   * less; where they waited at the end of a long ring, none came in before the others were through: 1600000. */
  if (handed > (NEW / ACCEPTS + 5) * HOT) { fprintf(stderr, "[%s] %d receives came before the last new client\n", g_name, handed); abort(); }
  pion_aio_batch_close(b);
  for (int i = 0; i < HOT; i++) { pion_aio_close(io, c[i]); hang_up(raw[i]); }
  for (int i = 0; i < NEW; i++) hang_up(crowd[i]);
  pion_aio_close(io, l);
}

/* Standing receives. What was sent is a count, so that a byte lost, doubled or out of place shows. */
static int64_t all_of(int64_t b, int64_t c, int64_t tag) { return pion_aio_batch_submit(b, PION_AIO_RECV_ALL, c, 0, 0, 0, 0, tag); }
typedef struct { uint32_t out, in; } counted;
static uint8_t nth(uint32_t k) { return (uint8_t)(k * 7 + (k >> 8)); }
static void put_count(int raw, counted *n, int len) {
  uint8_t x[4096];
  for (int i = 0; i < len; i++) x[i] = nth(n->out + (uint32_t)i);
  int k = put(raw, x, (size_t)len);
  CHECK(k > 0 || would_block());
  if (k > 0) n->out += (uint32_t)k;
}
/* Looks at a piece; its buffer stays the caller's. */
static void is_next(int64_t b, const pion_aio_done *d, counted *n) {
  uint8_t x[4096];
  IS(d->kind, PION_AIO_RECV_ALL);
  CHECK(d->res > 0 && d->buf > 0);
  IS(pion_aio_batch_copy_out(b, d->buf, 0, x, d->res), 0);
  for (int i = 0; i < d->res; i++) IS(x[i], nth(n->in++));
}
static void is_over(const pion_aio_done *d, int32_t res) {
  IS(d->kind, PION_AIO_RECV);
  IS(d->res, res);
  IS(d->buf, 0);
}
/* Takes pieces until everything that was sent has come. */
static void take_all(int64_t b, counted *n) {
  while (n->in != n->out) {
    pion_aio_done d = one(b);
    is_next(b, &d, n);
    pion_aio_batch_free(b, d.buf);
  }
}
static void close_late(void *p) {
  job *j = p;
  nap(20);
  pion_aio_close(j->io, j->a);
}
static void test_standing(int64_t io, int64_t l) {
  pion_aio_done d;
  int raw, other;
  counted n = {0, 0}, m = {0, 0};
  int64_t b = pion_aio_batch_open(io, 8, 100), c = pair(io, l, &raw), o = all_of(b, c, 5);
  CHECK(o > 0);
  /* Nothing can wait behind it, and a refused receive gives its buffer back. */
  IS(all_of(b, c, 6), PION_AIO_E_INVALID);
  for (int i = 0; i < 20; i++) IS(pion_aio_batch_submit(b, PION_AIO_RECV, c, buf_of(b), 0, -1, 0, 0), PION_AIO_E_INVALID);
  IS(pion_aio_batch_wait(b, &d, 1, 5), 0);
  /* Far more than there are buffers, in many pieces and in few; sending goes on meanwhile. */
  for (int i = 0; i < 60; i++) {
    put_count(raw, &n, 1 + i * 37 % 1500);
    if (i % 3) take_all(b, &n);
    if (i % 10 == 0) {
      char x[100];
      sub(b, PION_AIO_SEND, c, 9);
      do {
        d = one(b);
        if (d.kind == PION_AIO_RECV_ALL) is_next(b, &d, &n);
        CHECK(d.res >= 0 && d.tag == (d.kind == PION_AIO_SEND ? 9 : 5) && (d.kind == PION_AIO_SEND || d.op == o));
        pion_aio_batch_free(b, d.buf);
      } while (d.kind != PION_AIO_SEND);
      raw_read(raw, x, 100);
    }
  }
  take_all(b, &n);
  /* What came before a cancel is handed out before the end of it, and what comes later is for the next one. */
  put_count(raw, &n, 300);
  is_through(raw);
  d = one(b);
  is_next(b, &d, &n);
  pion_aio_batch_free(b, d.buf);
  pion_aio_batch_cancel(b, o);
  while ((d = one(b)).kind == PION_AIO_RECV_ALL) { is_next(b, &d, &n); pion_aio_batch_free(b, d.buf); }
  is_over(&d, PION_AIO_E_CANCELED);
  CHECK(d.op == o && d.tag == 5);
  IS(pion_aio_batch_wait(b, &d, 1, -1), 0); /* nothing is under way */
  put_count(raw, &n, 10);
  sub(b, PION_AIO_RECV, c, 0); /* one behind a plain one starts after it */
  CHECK(all_of(b, c, 7) > 0);
  IS(pion_aio_test_batch(b, 0), 0);
  IS(pion_aio_batch_submit(b, PION_AIO_RECV, c, buf_of(b), 0, -1, 0, 0), PION_AIO_E_INVALID);
  d = one(b);
  IS(d.kind, PION_AIO_RECV);
  CHECK(d.buf > 0);
  d.kind = PION_AIO_RECV_ALL;
  is_next(b, &d, &n);
  pion_aio_batch_free(b, d.buf);
  /* The peer finishes: first all it sent, then 0. */
  put_count(raw, &n, 900);
  IS(shutdown(raw, SHUT_WR), 0);
  take_all(b, &n);
  d = one(b);
  is_over(&d, 0);
  IS(d.tag, 7);
  CHECK(all_of(b, c, 0) > 0); /* and again, as `recv` does */
  d = one(b);
  is_over(&d, 0);
  hang_up(raw);
  pion_aio_close(io, c);
  IS(all_of(b, c, 0), PION_AIO_E_CLOSED);

  /* Closed here, by this thread and by another one, with data at hand and without. */
  for (int i = 0; i < 4; i++) {
    n = (counted){0, 0};
    c = pair(io, l, &raw);
    CHECK(all_of(b, c, i) > 0);
    if (i & 1) { put_count(raw, &n, 50); d = one(b); is_next(b, &d, &n); pion_aio_batch_free(b, d.buf); }
    else IS(pion_aio_batch_wait(b, &d, 1, 2), 0);
    job j = {0};
    int late = i > 1 && g_mode != PION_AIO_SINGLE;
    if (late) { CHECK(pion_aio_group_enter(io) == 0); go(&j, io, close_late, c, 0); }
    else pion_aio_close(io, c);
    d = one(b);
    is_over(&d, PION_AIO_E_CLOSED);
    if (late) { done_with(&j); pion_aio_group_exit(); }
    hang_up(raw);
  }
  /* The peer breaks it off. */
  c = pair(io, l, &raw);
  CHECK(all_of(b, c, 0) > 0);
  IS(pion_aio_batch_wait(b, &d, 1, 2), 0);
  reset_by_peer(raw);
  d = one(b);
  is_over(&d, -ECONNRESET);
  pion_aio_close(io, c);
  pion_aio_batch_close(b);

  /* Every buffer is held: nothing is lost, nobody is told that the connection ended, and one that is given back is enough. */
  enum { HAVE = 4 };
  int64_t held[HAVE + 1], c2, o2;
  int nheld = 0, first = 0;
  b = pion_aio_batch_open(io, HAVE, 64);
  c = pair(io, l, &raw);
  c2 = pair(io, l, &other);
  n = m = (counted){0, 0};
  CHECK(all_of(b, c, 0) > 0);
  o2 = all_of(b, c2, 1);
  CHECK(o2 > 0);
  put_count(raw, &n, 1000);
  put_count(other, &m, 1000);
  int32_t r;
  while ((r = pion_aio_batch_wait(b, &d, 1, -1)) == 1) {
    CHECK(nheld < HAVE);
    is_next(b, &d, d.tag ? &m : &n);
    held[nheld++] = d.buf;
  }
  IS(r, PION_AIO_E_FULL); /* it would wait for ever */
  IS(nheld, HAVE);
  IS(pion_aio_batch_buf(b), PION_AIO_E_FULL);
  IS(pion_aio_batch_wait(b, &d, 1, 5), 0);
  while (n.in != n.out || m.in != m.out) {
    pion_aio_batch_free(b, held[first++ % HAVE]);
    IS(pion_aio_batch_wait(b, &d, 1, -1), 1);
    is_next(b, &d, d.tag ? &m : &n);
    held[(first - 1) % HAVE] = d.buf;
  }
  put_count(raw, &n, 100);
  put_count(other, &m, 100);
  IS(pion_aio_batch_wait(b, &d, 1, 20), 0);
  /* The end of one needs no buffer. */
  pion_aio_batch_cancel(b, o2);
  d = one(b);
  is_over(&d, PION_AIO_E_CANCELED);
  int64_t t = pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 60000, 0); /* so that it waits */
  CHECK(t > 0);
  if (g_mode != PION_AIO_SINGLE) {
    job j = {0};
    IS(pion_aio_group_enter(io), 0);
    go(&j, io, close_late, c, 0);
    IS(pion_aio_batch_wait(b, &d, 1, -1), 1);
    done_with(&j);
    pion_aio_group_exit();
  } else {
    pion_aio_close(io, c);
    d = one(b);
  }
  is_over(&d, PION_AIO_E_CLOSED);
  CHECK(all_of(b, c2, 0) > 0); /* closed with one that has no buffer and one that has data */
  pion_aio_batch_wait(b, &d, 1, 0);
  pion_aio_batch_close(b);
  pion_aio_close(io, c2);
  hang_up(raw);
  hang_up(other);

  b = pion_aio_batch_open(io, 8, 16);
  c = pair(io, l, &raw);
  n = (counted){0, 0};
  CHECK(all_of(b, c, 0) > 0);
  put_count(raw, &n, 500);
  is_through(raw);
  one(b);
  pion_aio_batch_close(b); /* pieces wait that nobody hears of */
  pion_aio_close(io, c);
  hang_up(raw);
}
/* Whoever holds a buffer can send it, however many operations without one are under way: else what came would be lost. */
static void test_always_room(int64_t io, int64_t l) {
  enum { OPS = 3, SIZE = 64 };
  int raw;
  unsigned char x[OPS * SIZE], y[OPS * SIZE];
  int64_t c = pair(io, l, &raw), b = pion_aio_batch_open(io, OPS, SIZE), h[OPS];
  for (int i = 0; i < OPS * SIZE; i++) x[i] = (unsigned char)(i * 7);
  CHECK(all_of(b, c, 0) > 0);
  for (int i = 1; i < OPS; i++) CHECK(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 60000, i) > 0);
  IS(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 1, 0), PION_AIO_E_FULL);
  for (int round = 0; round < 3; round++) {
    CHECK(put(raw, x, sizeof x) == sizeof x);
    for (int i = 0; i < OPS; i++) {
      pion_aio_done d = one(b);
      IS(d.kind, PION_AIO_RECV_ALL);
      IS(d.res, SIZE);
      h[i] = d.buf;
    }
    for (int i = 0; i < OPS; i++) CHECK(pion_aio_batch_submit(b, PION_AIO_SEND, c, h[i], 0, SIZE, 0, 7) > 0);
    for (int i = 0; i < OPS; i++) {
      pion_aio_done d = one(b);
      IS(d.kind, PION_AIO_SEND);
      IS(d.res, 0);
      pion_aio_batch_free(b, d.buf);
    }
    CHECK(recv(raw, (void *)y, sizeof y, MSG_WAITALL) == sizeof y && !memcmp(x, y, sizeof x));
  }
  IS(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 1, 0), PION_AIO_E_FULL);
  pion_aio_batch_close(b);
  pion_aio_close(io, c);
  hang_up(raw);
}

/* More of them without a buffer than are started again at once: all that are over are told, whichever they are. */
static void test_standing_over(int64_t io, int64_t l) {
  enum { MANY = 300 };
  static int64_t h[MANY], op[MANY], c[MANY];
  static int raw[MANY];
  const int ops = g_mode == PION_AIO_THREADS ? 40 : MANY; /* each has a thread */
  pion_aio_done d;
  for (int i = 0; i < ops; i++) c[i] = pair(io, l, &raw[i]);
  for (int how = 0; how < 3; how++) {
    int64_t b = pion_aio_batch_open(io, ops, 16);
    for (int i = 0; i < ops; i++) CHECK((h[i] = pion_aio_batch_buf(b)) > 0);
    for (int i = 0; i < ops; i++) CHECK((op[i] = all_of(b, c[i], i)) > 0);
    if (g_mode != PION_AIO_THREADS) IS(pion_aio_batch_wait(b, &d, 1, -1), PION_AIO_E_FULL);
    if (how) {
      if (how == 1) pion_aio_batch_cancel(b, op[ops - 10]);
      else pion_aio_close(io, c[ops - 10]);
      IS(pion_aio_batch_wait(b, &d, 1, 5000), 1);
      IS(d.tag, ops - 10);
      IS(d.res, how == 1 ? PION_AIO_E_CANCELED : PION_AIO_E_CLOSED);
      if (g_mode != PION_AIO_THREADS) IS(pion_aio_batch_wait(b, &d, 1, -1), PION_AIO_E_FULL);
    }
    pion_aio_batch_close(b);
  }
  for (int i = 0; i < ops; i++) { pion_aio_close(io, c[i]); hang_up(raw[i]); }
}
/* The program always has something else to do, and hears nevertheless of one that is over far back in the queue. */
static void test_standing_busy(int64_t io, int64_t l) {
  enum { MANY = 100 };
  int raw[MANY];
  int64_t c[MANY], op[MANY], b = pion_aio_batch_open(io, 2 * MANY, 16);
  const int ops = g_mode == PION_AIO_THREADS ? 40 : MANY;
  pion_aio_done d;
  for (int i = 0; i < 2 * MANY; i++) buf_of(b);
  for (int i = 0; i < ops; i++) { c[i] = pair(io, l, &raw[i]); CHECK((op[i] = all_of(b, c[i], i)) > 0); }
  for (int i = 0; i < 10; i++) CHECK(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 0, 1000) > 0);
  for (int how = 1; how < 3; how++) {
    int others = 0;
    for (int i = 0; i < 300; i++) { /* the timers go on */
      if (i == 150) { if (how == 1) pion_aio_batch_cancel(b, op[ops - how]); else pion_aio_close(io, c[ops - how]); }
      IS(pion_aio_batch_wait(b, &d, 1, 5000), 1);
      if (d.tag != 1000) { IS(d.tag, ops - how); break; }
      others++;
      CHECK(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 0, 1000) > 0);
    }
    CHECK(d.tag != 1000 && others >= 150);
  }
  pion_aio_batch_close(b);
  for (int i = 0; i < ops; i++) { pion_aio_close(io, c[i]); hang_up(raw[i]); }
}
/* A connection is closed by another thread while its receive finds no buffer: before, while or after `wait` goes to sleep. */
typedef struct { int64_t io, c; int us; } closing_at;
static void *close_at(void *p) {
  closing_at *a = p;
  for (int64_t end = now_us() + a->us; now_us() < end; ) {}
  pion_aio_close(a->io, a->c);
  return NULL;
}
static void test_standing_closed(int64_t io, int64_t l) {
  int64_t b = pion_aio_batch_open(io, 2, 16);
  CHECK(buf_of(b) > 0 && buf_of(b) > 0);
  for (int i = 0; i < TIMES(240, 120); i++) { /* each time that lies between them four times, or twice */
    int raw, sleeps = i & 1;
    closing_at a = {io, pair(io, l, &raw), i % 60};
    pthread_t t;
    pion_aio_done d;
    int64_t timer = sleeps ? pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 100000, 1000) : 0;
    CHECK(!pthread_create(&t, NULL, close_at, &a));
    int64_t id = all_of(b, a.c, i);
    CHECK(id > 0 || id == PION_AIO_E_CLOSED);
    if (id > 0) {
      int n;
      UNTIL((n = pion_aio_batch_wait(b, &d, 1, -1)) != PION_AIO_E_FULL || sleeps); /* it is full at once while nobody has closed it */
      IS(n, 1);
      IS(d.tag, i);
      IS(d.res, PION_AIO_E_CLOSED);
    }
    CHECK(!pthread_join(t, NULL));
    if (sleeps) { pion_aio_batch_cancel(b, timer); IS(one(b).res, PION_AIO_E_CANCELED); }
    hang_up(raw);
  }
  pion_aio_batch_close(b);
}
/* Once no standing receive is under way the program can have every buffer, and while one is a part of them. */
static void test_standing_lends(int64_t io, int64_t l) {
  for (int ops = 1; ops < 6; ops++) {
    int64_t b = pion_aio_batch_open(io, ops, 16), h[6];
    for (int round = 0; round < 3; round++) {
      int raw;
      int64_t c = pair(io, l, &raw);
      CHECK(all_of(b, c, 0) > 0);
      for (int i = 0; i < 3; i++) { /* an echo, which with one buffer has to do with that */
        char x[4] = "";
        CHECK(put(raw, "abc", 3) == 3);
        pion_aio_done d = one(b);
        IS(d.res, 3);
        CHECK(pion_aio_batch_submit(b, PION_AIO_SEND, c, d.buf, 0, 3, 0, 1) > 0);
        d = one(b);
        IS(d.kind, PION_AIO_SEND);
        pion_aio_batch_free(b, d.buf);
        raw_read(raw, x, 3);
        CHECK(!memcmp(x, "abc", 3));
      }
      int n = 0;
      while ((h[n] = pion_aio_batch_buf(b)) > 0) n++;
      CHECK(n >= (ops + 1) / 2);
      while (n) pion_aio_batch_free(b, h[--n]);
      hang_up(raw);
      IS(one(b).res, 0);
      for (n = 0; n < ops; n++) CHECK((h[n] = pion_aio_batch_buf(b)) > 0);
      IS(pion_aio_batch_buf(b), PION_AIO_E_FULL);
      while (n) pion_aio_batch_free(b, h[--n]);
      pion_aio_close(io, c);
    }
    pion_aio_batch_close(b);
  }
}
#ifndef _WIN32
/* Whether the kernel takes buffers for standing receives: some of Linux 6.8 refuse that as those before 5.19 do. */
static int lends(int64_t io, int64_t l) {
  if (g_mode != PION_AIO_URING) return 0;
  int raw, n = 0;
  int64_t c = pair(io, l, &raw), b = pion_aio_batch_open(io, 4, 16);
  pion_aio_done d;
  CHECK(all_of(b, c, 0) > 0);
  IS(pion_aio_batch_wait(b, &d, 1, 5), 0);
  while (pion_aio_batch_buf(b) > 0) n++;
  pion_aio_batch_close(b);
  pion_aio_close(io, c);
  hang_up(raw);
  return n < 4;
}
#endif
#ifdef __linux__
/* Canceled, and the kernel's last word is that it had no buffer. */
static void test_standing_canceled_dry(int64_t io, int64_t l) {
  if (g_mode != PION_AIO_URING) return;
  for (int how = 0; how < 2; how++) {
    int raw[2];
    int64_t c[2], id[2], b = pion_aio_batch_open(io, 2, 16);
    pion_aio_done d;
    for (int i = 0; i < 2; i++) { c[i] = pair(io, l, &raw[i]); CHECK((id[i] = all_of(b, c[i], i)) > 0); }
    CHECK(buf_of(b) > 0);
    CHECK(put(raw[1], "hello", 5) == 5); /* into the other buffer, the last one */
    IS(one(b).res, 5);
    for (int i = 0; i < 2; i++) pion_aio_batch_cancel(b, id[i]);
    pion_aio_test_uring_answer(-ENOBUFS);
    for (int i = 0; how && i < 2; i++) { IS(pion_aio_batch_wait(b, &d, 1, -1), 1); IS(d.res, PION_AIO_E_CANCELED); }
    pion_aio_batch_close(b);
    pion_aio_test_uring_answer(0);
    for (int i = 0; i < 2; i++) { pion_aio_close(io, c[i]); hang_up(raw[i]); }
  }
}
/* The kernel reads far ahead, so a standing receive that begins takes a piece only in its turn, and into a buffer that the program could have.
 * Where the program has all of those, what is lent serves. And buffers are lent all the while. */
static void test_standing_far(int64_t io, int64_t l) {
  if (!lends(io, l)) return;
  int raw[2], there;
  int64_t c[2], h[2], b = pion_aio_batch_open(io, 4, 16);
  counted n = {0, 0};
  pion_aio_done d;
  for (int i = 0; i < 2; i++) c[i] = pair(io, l, &raw[i]);
  CHECK(all_of(b, c[0], 0) > 0); /* two are lent for this one, which needs none */
  pion_aio_test_refuse_uring(8);
  IS(pion_aio_batch_wait(b, &d, 1, 5), 0);
  CHECK(all_of(b, c[1], 1) > 0);
  put_count(raw[1], &n, 48);
  is_through(raw[1]);
  d = one(b);
  is_next(b, &d, &n);
  CHECK(!ioctl(pion_aio_test_fd(c[1]), FIONREAD, &there));
  IS(there, 32);
  pion_aio_batch_free(b, d.buf);
  while (n.in != n.out) { d = one(b); is_next(b, &d, &n); pion_aio_batch_free(b, d.buf); }
  for (int round = 0; round < 3; round++) {
    IS(pion_aio_batch_wait(b, &d, 1, 1), 0);
    for (int i = 0; i < 2; i++) h[i] = buf_of(b);
    IS(pion_aio_batch_buf(b), PION_AIO_E_FULL);
    put_count(raw[1], &n, 40);
    while (n.in != n.out) { d = one(b); is_next(b, &d, &n); pion_aio_batch_free(b, d.buf); }
    for (int i = 0; i < 2; i++) pion_aio_batch_free(b, h[i]);
  }
  IS(pion_aio_test_batch(b, 0), 0);
  pion_aio_test_refuse_uring(0);
  pion_aio_batch_close(b);
  for (int i = 0; i < 2; i++) { pion_aio_close(io, c[i]); hang_up(raw[i]); }
}
/* The kernel refuses one while it has another: the buffers it was lent for that are not the program's before it ended. */
static void test_standing_refused_late(int64_t io, int64_t l) {
  if (!lends(io, l)) return;
  enum { OPS = 4 };
  int raw[2], n = 0;
  int64_t c[2], b = pion_aio_batch_open(io, OPS, 16), h[OPS];
  pion_aio_done d;
  for (int i = 0; i < 2; i++) c[i] = pair(io, l, &raw[i]);
  CHECK(all_of(b, c[0], 0) > 0);
  IS(pion_aio_batch_wait(b, &d, 1, 5), 0);
  pion_aio_test_refuse_uring(4);
  CHECK(all_of(b, c[1], 1) > 0);
  IS(pion_aio_batch_wait(b, &d, 1, 5), 0);
  pion_aio_test_refuse_uring(0);
  while ((h[n] = pion_aio_batch_buf(b)) > 0) { IS(pion_aio_batch_copy_in(b, h[n], 0, "mine", 4), 0); n++; }
  IS(n, OPS / 2);
  IS(pion_aio_test_batch(b, 0), 0);
  for (int i = 0; i < 2; i++) CHECK(put(raw[i], "more", 4) == 4);
  for (int k = 0; k < 2; k++) {
    char x[4];
    d = one(b);
    IS(d.res, 4);
    IS(pion_aio_batch_copy_out(b, d.buf, 0, x, 4), 0);
    CHECK(!memcmp(x, "more", 4));
    for (int i = 0; i < n; i++) { IS(pion_aio_batch_copy_out(b, h[i], 0, x, 4), 0); CHECK(!memcmp(x, "mine", 4)); }
    if (!k) pion_aio_batch_free(b, d.buf);
  }
  pion_aio_batch_close(b);
  for (int i = 0; i < 2; i++) { pion_aio_close(io, c[i]); hang_up(raw[i]); }
}
#endif
/* Many of them, few buffers, held at will, canceled and started again: each connection's bytes still come in order. */
static void test_standing_random(int64_t io, int64_t l) {
  enum { CONNS = 12, OPS = 14 };
  int raw[CONNS], nheld = 0;
  int64_t c[CONNS], op[CONNS] = {0}, held[OPS], b = pion_aio_batch_open(io, OPS, 256);
  counted n[CONNS] = {{0, 0}};
  unsigned seed = (unsigned)seed_or(4711);
#define RND(n) ((int)((seed = seed * 1103515245u + 12345u) >> 16) % (n))
  for (int i = 0; i < CONNS; i++) { c[i] = pair(io, l, &raw[i]); no_wait(raw[i]); }
  for (int round = 0, busy = 1; round < 4000 || busy; round++) {
    int i = RND(CONNS), what = round < 4000 ? RND(8) : 7;
    if (what < 3) put_count(raw[i], &n[i], 1 + RND(700));
    else if (what == 3 && op[i] && RND(4) == 0) pion_aio_batch_cancel(b, op[i]);
    else if (what == 4 && nheld) { int k = RND(nheld); pion_aio_batch_free(b, held[k]); held[k] = held[--nheld]; }
    else {
      pion_aio_done d[OPS];
      if (round >= 4000) while (nheld) pion_aio_batch_free(b, held[--nheld]);
      for (int k = 0; k < CONNS; k++) if (!op[k]) { op[k] = all_of(b, c[k], k); CHECK(op[k] > 0); }
      int got = pion_aio_batch_wait(b, d, OPS, round < 4000 ? 0 : 5000);
      CHECK(got >= 0 && (got || round < 4000));
      IS(pion_aio_test_batch(b, 0), 0);
      for (int k = 0; k < got; k++) {
        int64_t who = d[k].tag;
        IS(d[k].op, op[who]);
        if (d[k].kind == PION_AIO_RECV) { is_over(&d[k], PION_AIO_E_CANCELED); op[who] = 0; continue; }
        is_next(b, &d[k], &n[who]);
        held[nheld++] = d[k].buf;
      }
    }
    busy = 0;
    for (int k = 0; k < CONNS; k++) busy |= n[k].in != n[k].out;
  }
  pion_aio_batch_close(b);
  for (int i = 0; i < CONNS; i++) { pion_aio_close(io, c[i]); hang_up(raw[i]); }
#undef RND
}
/* Whoever answers fast does not jump the queue: its next request comes behind those that were there before. */
static void test_no_jump(int64_t io, int64_t l, int all) {
  (void)io, (void)l, (void)all;
#ifndef _WIN32 /* there and with the threads the wait starts again only after the hand-out */
  if (g_mode == PION_AIO_THREADS || (all && g_mode == PION_AIO_URING && !lends(io, l))) return; /* the latter: see `test_far` */
  if (g_mode == PION_AIO_URING && tells_backwards()) return;
  int raw[2];
  int64_t c[2], b = pion_aio_batch_open(io, 8, 16);
  pion_aio_done d;
  for (int i = 0; i < 2; i++) { c[i] = pair(io, l, &raw[i]); CHECK((all ? all_of(b, c[i], i) : sub(b, PION_AIO_RECV, c[i], i)) > 0); }
  IS(pion_aio_batch_wait(b, &d, 1, 5), 0);
  for (int round = 0; round < 3; round++) {
    CHECK(put(raw[0], "a", 1) == 1);
    IS(pion_aio_batch_wait(b, &d, 1, 5000), 1);
    IS(d.tag, 0);
    pion_aio_batch_free(b, d.buf);
    CHECK(put(raw[1], "b", 1) == 1);
    is_through(raw[1]);
    CHECK(put(raw[0], "c", 1) == 1);
    is_through(raw[0]);
    if (!all) sub(b, PION_AIO_RECV, c[0], 0);
    for (int i = 1; i >= 0; i--) {
      IS(pion_aio_batch_wait(b, &d, 1, 5000), 1);
      IS(d.tag, i);
      pion_aio_batch_free(b, d.buf);
      if (!all) sub(b, PION_AIO_RECV, c[i], i);
    }
  }
  pion_aio_batch_close(b);
  for (int i = 0; i < 2; i++) { pion_aio_close(io, c[i]); hang_up(raw[i]); }
#endif
}
/* Those who send without a pause do not keep one waiting that says little. */
static void test_standing_fair(int64_t io, int64_t l) {
  enum { HOT = 60 };
  if (g_mode == PION_AIO_THREADS) return;
  static char much[8000];
  int raw[HOT + 1], handed = 0;
  int64_t c[HOT + 1], b = pion_aio_batch_open(io, 4 * HOT, 16);
  pion_aio_done d[4 * HOT];
  for (int i = 0; i <= HOT; i++) { c[i] = pair(io, l, &raw[i]); CHECK(all_of(b, c[i], i) > 0); }
  IS(pion_aio_batch_wait(b, d, 1, 5), 0);
  for (int i = 0; i < HOT; i++) CHECK(put(raw[i], much, sizeof much) == sizeof much);
  are_through(raw, HOT);
  for (int quiet = 1; quiet; ) {
    int n = pion_aio_batch_wait(b, d, 4 * HOT, 5000);
    CHECK(n > 0 && n <= 32);
    if (!handed) { CHECK(put(raw[HOT], "x", 1) == 1); is_through(raw[HOT]); }
    for (int i = 0; i < n; i++) {
      IS(d[i].kind, PION_AIO_RECV_ALL);
      pion_aio_batch_free(b, d[i].buf);
      if (d[i].tag == HOT) quiet = 0;
      else handed += quiet;
    }
  }
  /* A few pieces of each go ahead, however many they are: 3 to 9 on io_uring (Linux 6.8 to 7.0), 5 to 8 on epoll. */
  if (handed > 10 * HOT) { fprintf(stderr, "[%s] %d pieces came before the quiet one\n", g_name, handed); abort(); }
  pion_aio_batch_close(b);
  for (int i = 0; i <= HOT; i++) { pion_aio_close(io, c[i]); hang_up(raw[i]); }
}

#ifdef __linux__
/* A kernel that cannot fill buffers of its own choice for standing receives, or not more than once. */
static void test_old_kernel(void) {
  for (int stage = 3; stage < 5; stage++) {
    int64_t io = io_open(64), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
    pion_aio_test_refuse_uring(stage);
    RUN(test_standing(io, l));
    RUN(test_always_room(io, l));
    RUN(test_standing_random(io, l));
    RUN(test_standing_fair(io, l));
    RUN(test_standing_over(io, l));
    RUN(test_standing_busy(io, l));
    RUN(test_standing_closed(io, l));
    RUN(test_standing_lends(io, l));
    pion_aio_test_refuse_uring(0);
    IS(pion_aio_shutdown(io), 0);
  }
}
#endif
/* Canceled before the kernel ever saw it: it reports the cancel, not what the kernel answered. */
static void test_cancel_at_once(int64_t io, int64_t l) {
  int64_t b = pion_aio_batch_open(io, 2, 1);
  for (int i = 0; i < 20; i++) {
    pion_aio_batch_cancel(b, sub(b, PION_AIO_ACCEPT, l, 0));
    IS(one(b).res, PION_AIO_E_CANCELED);
  }
  pion_aio_batch_close(b);
}

/* Random work on a few connections with cancels and closes in between. Every operation ends exactly once, and a
 * buffer that came back never changes again under the program. */
static void test_random(int64_t io, int64_t l) {
  enum { CONNS = 6, OPS = 24, SIZE = 4096 };
  int raw[CONNS];
  int64_t c[CONNS], b = pion_aio_batch_open(io, OPS, SIZE), op[OPS] = {0}, kept[OPS];
  int under_way = 0, nkept = 0, seen[OPS] = {0};
  unsigned seed = (unsigned)seed_or(12345);
  static char x[SIZE], y[SIZE];
#define RND(n) ((int)((seed = seed * 1103515245u + 12345u) >> 16) % (n))
  for (int i = 0; i < CONNS; i++) { c[i] = pair(io, l, &raw[i]); no_wait(raw[i]); }
  for (int round = 0; round < 1500; round++) {
    int i = RND(CONNS), what = RND(10);
    if (what < 5 && nkept + under_way < OPS) {
      int slot = 0;
      while (op[slot]) slot++;
      int64_t h = buf_of(b);
      int kind = RND(2) ? PION_AIO_RECV : PION_AIO_SEND;
      op[slot] = pion_aio_batch_submit(b, kind, c[i], h, 0, 1 + RND(SIZE), 0, slot);
      CHECK(op[slot] > 0);
      seen[slot] = 0;
      under_way++;
    } else if (what == 5) {
      int slot = RND(OPS);
      if (op[slot]) pion_aio_batch_cancel(b, op[slot]);
    } else if (what == 6 && RND(4) == 0) {
      pion_aio_close(io, c[i]);
      if (RND(2)) hang_up(raw[i]);
      else reset_by_peer(raw[i]);
      c[i] = pair(io, l, &raw[i]);
      no_wait(raw[i]);
    } else if (what < 8) {
      memset(x, 'r', SIZE);
      if (put(raw[i], x, (size_t)(1 + RND(SIZE))) < 0) CHECK(would_block());
      if (get(raw[i], x, SIZE) < 0) CHECK(would_block());
    } else {
      pion_aio_done d[OPS];
      int n = pion_aio_batch_wait(b, d, OPS, 0);
      CHECK(n >= 0);
      for (int k = 0; k < n; k++) {
        CHECK(op[d[k].tag] == d[k].op && !seen[d[k].tag]++);
        op[d[k].tag] = 0;
        under_way--;
        memset(x, 'k', SIZE);
        IS(pion_aio_batch_copy_in(b, d[k].buf, 0, x, SIZE), 0);
        kept[nkept++] = d[k].buf;
      }
    }
    if (nkept > 8) { /* long after it came back */
      int k = RND(nkept);
      memset(x, 'k', SIZE);
      IS(pion_aio_batch_copy_out(b, kept[k], 0, y, SIZE), 0);
      CHECK(!memcmp(x, y, SIZE));
      pion_aio_batch_free(b, kept[k]);
      kept[k] = kept[--nkept];
    }
  }
  pion_aio_batch_close(b);
  for (int i = 0; i < CONNS; i++) { pion_aio_close(io, c[i]); hang_up(raw[i]); }
#undef RND
}

/* Close against use: threads read, write, wait in a batch and are canceled on one connection while another closes it and its
 * place is taken again, there and by an Io that is shut down under its own users. Meant for the thread and address sanitizers.
 * Each connection carries a byte of its own, so whoever reads from the one that took its place is found out. */
typedef struct { int64_t io, l; _Atomic int64_t c, io2, c2; _Atomic int over; } shared;
static char mark(int64_t h) { return (char)('A' + (((uint64_t)h >> 20) ^ (uint64_t)h) % 53); }
static int over_or(int32_t r, int32_t also) {
  if (r == also || r == PION_AIO_E_CLOSED) return 1;
  fprintf(stderr, "answered %d\n", r);
  return 0;
}
static void *cu_uses(void *p) {
  shared *s = p;
  char x[16];
  while (!s->over) {
    int64_t c = s->c;
    int32_t r = pion_aio_recv(s->io, c, x, 16, 1);
    CHECK(r > 0 || over_or(r, PION_AIO_E_TIMED_OUT)); /* never what somebody else's cancel says */
    for (int i = 0; i < r; i++) CHECK(x[i] == mark(c));
    r = pion_aio_send(s->io, c, "y", 1, 5000); /* the other end never reads, but there is room for more than this */
    CHECK(over_or(r, 0));
  }
  return NULL;
}
static void *cu_batch(void *p) {
  shared *s = p;
  int64_t b = pion_aio_batch_open(s->io, 4, 16);
  for (int i = 0; !s->over; i++) {
    int64_t c = s->c, buf = buf_of(b), o = pion_aio_batch_submit(b, PION_AIO_RECV, c, buf, 0, -1, 0, i);
    char x[16];
    if (o < 0) { IS(o, PION_AIO_E_CLOSED); pion_aio_batch_free(b, buf); continue; }
    pion_aio_done d;
    int n = pion_aio_batch_wait(b, &d, 1, i % 3);
    if (!n) { pion_aio_batch_cancel(b, o); d = one(b); }
    IS(d.tag, i);
    CHECK(d.res > 0 || over_or(d.res, PION_AIO_E_CANCELED));
    if (d.res > 0) IS(pion_aio_batch_copy_out(b, d.buf, 0, x, d.res), 0);
    for (int k = 0; k < d.res; k++) CHECK(x[k] == mark(c));
    if (d.buf) pion_aio_batch_free(b, d.buf);
  }
  pion_aio_batch_close(b);
  return NULL;
}
static void cu_reads(void *p) {
  job *j = p;
  char x[16];
  j->step = 1;
  int32_t r = pion_aio_recv(j->io, j->a, x, 16, -1);
  CHECK(r > 0 || over_or(r, PION_AIO_E_CANCELED));
  for (int i = 0; i < r; i++) CHECK(x[i] == mark(j->a));
}
static void *cu_cancels(void *p) {
  shared *s = p;
  IS(pion_aio_group_enter(s->io), 0);
  for (int i = 0; !s->over; i++) {
    job j = {0};
    go(&j, s->io, cu_reads, s->c, 0);
    if (i & 1) while (!j.step) nap(0);
    pion_aio_task_cancel(j.id);
    done_with(&j);
  }
  pion_aio_group_exit();
  return NULL;
}
/* An Io whose own users are still at it. Not without an end: each round takes two ports, which Windows keeps for a minute or two
 * behind that, and it has 16384 for all. */
static void *cu_ends(void *p) {
  shared *s = p;
  for (int i = 0; i < 300 && !s->over; i++) {
    int64_t io = io_open(4), l = pion_aio_listen(io, "127.0.0.1", 9, 0), c = pion_aio_connect(io, "127.0.0.1", 9, pion_aio_port(io, l), 5000);
    IS_OPEN(l);
    IS_OPEN(c);
    s->io2 = io;
    s->c2 = c;
    nap(0);
    IS(pion_aio_shutdown(io), 0);
  }
  return NULL;
}
static void *cu_uses2(void *p) {
  shared *s = p;
  char x[16];
  while (!s->over) {
    int32_t r = pion_aio_recv(s->io2, s->c2, x, 16, 1);
    CHECK(r <= 0 && r != PION_AIO_E_CANCELED); /* the other end goes too, and then the system resets it */
    r = pion_aio_send(s->io2, s->c2, "y", 1, 1);
    CHECK(r <= 0 && r != PION_AIO_E_CANCELED);
  }
  return NULL;
}
static void test_close_in_use(int64_t io, int64_t l, int rounds) {
  static void *(*const role[])(void *) = {cu_uses, cu_uses, cu_batch, cu_ends, cu_uses2, cu_cancels};
  int n = g_mode == PION_AIO_SINGLE ? 5 : 6; /* no task runs beside another one there */
  shared s = {.io = io, .l = l};
  int raw, next;
  pthread_t t[6];
  s.c = pair(io, l, &raw);
  for (int i = 0; i < n; i++) CHECK(!pthread_create(&t[i], NULL, role[i], &s));
  for (int i = 0; i < rounds; i++) {
    int64_t old = s.c;
    char x = mark(old);
    CHECK(put(raw, &x, 1) == 1);
    if (i % 3 == 0) nap(1);
    int64_t c = pair(io, l, &next);
    if (i & 1) s.c = c;
    pion_aio_close(io, old);
    s.c = c;
    hang_up(raw);
    raw = next;
  }
  s.over = 1;
  for (int i = 0; i < n; i++) pthread_join(t[i], NULL);
  pion_aio_close(io, s.c);
  hang_up(raw);
}

/* Batches of several threads on one Io: a byte goes round, sent by one and received by the next. Whoever hears of an
 * operation of another one's batch has to tell it, at once. */
enum { RING = 4, ROUNDS = 300 };
typedef struct { int64_t io, in, out; int first; } link_of;
static void *pass_on(void *p) {
  link_of *k = p;
  int64_t b = pion_aio_batch_open(k->io, 4, 1);
  if (k->first) CHECK(pion_aio_send(k->io, k->out, "x", 1, -1) == 0);
  for (int i = 0; i < ROUNDS; i++) {
    sub(b, PION_AIO_RECV, k->in, 0);
    pion_aio_done d = one(b);
    IS(d.res, 1);
    if (k->first && i == ROUNDS - 1) break;
    CHECK(pion_aio_batch_submit(b, PION_AIO_SEND, k->out, d.buf, 0, 1, 0, 1) > 0);
    d = one(b);
    IS(d.kind, PION_AIO_SEND);
    IS(d.res, 0);
    pion_aio_batch_free(b, d.buf);
  }
  pion_aio_batch_close(b);
  return NULL;
}
static void test_many_batches(int64_t io, int64_t l) {
  link_of k[RING];
  pthread_t t[RING];
  int64_t from;
  for (int i = 0; i < RING; i++) {
    k[i].io = io;
    k[i].first = i == 0;
    k[i].out = pion_aio_connect(io, "127.0.0.1", 9, pion_aio_port(io, l), 5000);
    k[(i + 1) % RING].in = pion_aio_accept(io, l, 5000);
    IS_OPEN(k[i].out);
    IS_OPEN(k[(i + 1) % RING].in);
  }
  from = now_us();
  for (int i = 0; i < RING; i++) CHECK(!pthread_create(&t[i], NULL, pass_on, &k[i]));
  for (int i = 0; i < RING; i++) pthread_join(t[i], NULL);
  CHECK(now_us() - from < 20000000); /* nothing is found only because somebody looks again now and then */
  for (int i = 0; i < RING; i++) { pion_aio_close(io, k[i].in); pion_aio_close(io, k[i].out); }
}

/* One that waited first leaves; what arrives for the other one, and a cancel, still reach it at once. */
static void t_first(void *p) {
  job *j = p;
  int64_t b = pion_aio_batch_open(j->io, 1, 1);
  CHECK(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 100, 0) > 0);
  j->step = 1;
  IS(one(b).res, 0);
  pion_aio_batch_close(b);
}
static void t_second(void *p) {
  job *j = p;
  int64_t b = pion_aio_batch_open(j->io, 2, 1);
  pion_aio_done d;
  sub(b, PION_AIO_RECV, j->a, 0);
  IS(pion_aio_batch_wait(b, &d, 1, -1), 1);
  j->step = 1;
  sub(b, PION_AIO_RECV, j->a, 0);
  j->got[0] = pion_aio_batch_wait(b, &d, 1, -1);
  j->step = 2;
  pion_aio_batch_close(b);
}
static void until_step(job *j, int step) { while (j->step < step) nap(1); }
static void test_successor(int64_t io, int64_t l) {
  int raw;
  int64_t c = pair(io, l, &raw);
  job first = {0}, second = {0};
  IS(pion_aio_group_enter(io), 0);
  go(&first, io, t_first, 0, 0);
  while (!first.step) nap(1);
  nap(10);
  go(&second, io, t_second, c, 0);
  done_with(&first);
  nap(50);
  CHECK(put(raw, "x", 1) == 1);
  until_step(&second, 1);
  nap(50);
  pion_aio_task_cancel(second.id);
  until_step(&second, 2);
  done_with(&second);
  IS(second.got[0], PION_AIO_E_CANCELED);
  pion_aio_group_exit();
  pion_aio_close(io, c);
  hang_up(raw);
}
/* A byte and a cancel at the same moment: whichever call each of them reaches, neither is lost. */
static void t_byte_and_cancel(void *p) {
  job *j = p;
  char c;
  j->step = 1;
  j->got[0] = pion_aio_recv(j->io, j->a, &c, 1, -1);
  j->got[1] = pion_aio_recv(j->io, j->a, &c, 1, 5000);
}
static void t_impatient(void *p) {
  job *j = p;
  char c;
  int64_t b = pion_aio_batch_open(j->io, 1, 1);
  pion_aio_done d;
  for (int i = 0; i < 3; i++) IS(j->b ? pion_aio_accept(j->io, j->a, 5) : pion_aio_recv(j->io, j->a, &c, 1, 5), PION_AIO_E_TIMED_OUT);
  int64_t o = sub(b, j->b ? PION_AIO_ACCEPT : PION_AIO_RECV, j->a, 0);
  IS(pion_aio_batch_wait(b, &d, 1, 5), 0);
  pion_aio_batch_cancel(b, o);
  IS(one(b).res, PION_AIO_E_CANCELED);
  pion_aio_batch_close(b);
}
static void t_patient(void *p) {
  job *j = p;
  char c;
  j->step = 1;
  j->got[0] = j->b ? pion_aio_accept(j->io, j->a, 5000) : pion_aio_recv(j->io, j->a, &c, 1, 5000);
}
static void t_patient_batch(void *p) {
  job *j = p;
  int64_t b = pion_aio_batch_open(j->io, 1, 1);
  pion_aio_done d;
  sub(b, j->b ? PION_AIO_ACCEPT : PION_AIO_RECV, j->a, 0);
  j->step = 1;
  IS(pion_aio_batch_wait(b, &d, 1, 5000), 1);
  j->got[0] = d.res < 0 ? d.res : j->b ? d.made : d.res;
  pion_aio_batch_close(b);
}
/* Three wait on one socket. That one gives up, by its limit or a cancel, is nothing to the others. */
static void test_gives_up(int64_t io, int64_t l) {
  for (int accepts = 0; accepts < 2; accepts++) {
    int raw, more[2];
    int64_t c = pair(io, l, &raw), at = accepts ? l : c;
    job j[3] = {{0}};
    IS(pion_aio_group_enter(io), 0);
    go(&j[0], io, t_patient, at, accepts);
    go(&j[1], io, t_patient_batch, at, accepts);
    while (!j[0].step || !j[1].step) nap(1);
    nap(20);
    go(&j[2], io, t_impatient, at, accepts);
    done_with(&j[2]);
    if (accepts) for (int i = 0; i < 2; i++) more[i] = raw_to(pion_aio_port(io, l));
    else for (int i = 0; i < 2; i++) { CHECK(put(raw, "x", 1) == 1); nap(20); } /* each of the two that wait gets one */
    for (int i = 0; i < 2; i++) {
      done_with(&j[i]);
      if (!accepts) IS(j[i].got[0], 1);
      else { CHECK(j[i].got[0] > 0); is_connected(j[i].got[0]); pion_aio_close(io, j[i].got[0]); hang_up(more[i]); }
    }
    pion_aio_group_exit();
    pion_aio_close(io, c);
    hang_up(raw);
  }
}

/* What happens to a client, or to the listener, at the moment the client is taken. */
static struct { int64_t io, l; int port; _Atomic int raw, next; } g_at;
static void *late_client(void *p) {
  if (p) nap(30);
  atomic_store(&g_at.raw, raw_to(g_at.port));
  return NULL;
}
static int32_t then_close(void) { pion_aio_close(g_at.io, g_at.l); return 0; }
static int32_t then_reset(void) {
  while (atomic_load(&g_at.raw) < 0) nap(1);
  reset_by_peer(atomic_load(&g_at.raw));
  nap(20);
  atomic_store(&g_at.next, raw_to(g_at.port));
  return -ENOTCONN; /* Windows may say so; Server 2025 did not when this was written */
}
static int64_t take_client(int64_t io, int batch) {
  if (!batch) return pion_aio_accept(io, g_at.l, 10000);
  int64_t b = pion_aio_batch_open(io, 1, 1);
  sub(b, PION_AIO_ACCEPT, g_at.l, 0);
  pion_aio_done d = one(b);
  pion_aio_batch_close(b);
  return d.res ? d.res : d.made;
}
static void test_at_accept(int64_t io) {
  char x;
  for (int i = 0; i < 8; i++) {
    int batch = i & 1, waits = i & 2, closes = i & 4, before = pion_aio_test_open_handles();
    pthread_t t;
    g_at.io = io;
    CHECK((g_at.l = pion_aio_listen(io, "127.0.0.1", 9, 0)) > 0);
    g_at.port = pion_aio_port(io, g_at.l);
    atomic_store(&g_at.raw, -1);
    atomic_store(&g_at.next, -1);
    CHECK(!pthread_create(&t, NULL, late_client, waits ? &g_at : NULL));
    if (!waits) CHECK(!pthread_join(t, NULL));
    pion_aio_test_on_client(closes ? then_close : then_reset);
    int64_t c = take_client(io, batch);
    if (waits) CHECK(!pthread_join(t, NULL));
    if (closes) { /* nobody gets a client of a listener that is over, and the client is told */
      IS(c, PION_AIO_E_CLOSED);
      CHECK(get(atomic_load(&g_at.raw), &x, 1) <= 0);
      hang_up(atomic_load(&g_at.raw));
    } else { /* one that is gone again is handed out or skipped, as the system has it: never the listener's error */
      CHECK(c > 0);
      pion_aio_close(io, c);
      c = pion_aio_accept(io, g_at.l, 50);
      CHECK(c > 0 || c == PION_AIO_E_TIMED_OUT);
      if (c > 0) pion_aio_close(io, c);
      hang_up(atomic_load(&g_at.next));
      pion_aio_close(io, g_at.l);
    }
    IS(pion_aio_test_open_handles(), before);
  }
}

/* Several listen on one port, each in an `Io` of its own. The system gives every client to one of them, and there it stays. Nobody gets in beside one that
 * does not say that it shares, nor does such a one beside others. Where nothing spreads the clients this is refused. */
static int64_t listen_beside(int64_t io, int port) { return (pion_aio_listen)(io, "127.0.0.1", 9, port, 1); }
static void test_share_port(int64_t io) {
#ifndef __linux__
  int before = pion_aio_test_open_handles();
  IS(listen_beside(io, 0), PION_AIO_E_UNSUPPORTED);
  IS(pion_aio_test_open_handles(), before);
#else
  enum { DOORS = 3, COME = 96 }; /* one of these is left out once in 10^16 times */
  int64_t of[DOORS] = {io}, l[DOORS], alone = pion_aio_listen(io, "127.0.0.1", 9, 0), c;
  int raw[COME], port = pion_aio_port(io, alone);
  char x;
  c = pair(io, alone, &raw[0]);
  IS(listen_beside(io, port), -EADDRINUSE);
  pion_aio_close(io, c); /* this end goes first, so the system keeps the connection for a minute */
  IS(get(raw[0], &x, 1), 0);
  hang_up(raw[0]);
  pion_aio_close(io, alone);
  for (int i = 0; i < DOORS; i++) { /* on that very port */
    if (i) of[i] = io_open(4);
    CHECK((l[i] = listen_beside(of[i], port)) > 0);
    IS(pion_aio_port(of[i], l[i]), port);
  }
  IS(pion_aio_listen(io, "127.0.0.1", 9, port), -EADDRINUSE);
  for (int from = 0; from < 2; from++) { /* the second time without the first of them: its part goes to the others */
    int came[DOORS] = {0}, n = 0;
    crowd_at(port, raw, COME);
    while (n < COME)
      for (int i = from; i < DOORS; i++) {
        if ((c = pion_aio_accept(of[i], l[i], 0)) == PION_AIO_E_TIMED_OUT) continue;
        IS(pion_aio_recv(of[i], c, &x, 1, 5000), 1);
        pion_aio_close(of[i], c);
        came[i]++, n++;
      }
    for (int i = from; i < DOORS; i++) CHECK(came[i] > 0);
    for (int i = 0; i < COME; i++) hang_up(raw[i]);
    pion_aio_close(of[from], l[from]);
  }
  pion_aio_close(of[2], l[2]);
  for (int i = 1; i < DOORS; i++) IS(pion_aio_shutdown(of[i]), 0);
#endif
}

/* A batch waits for clients of a listener, or for bytes, and another thread closes that. */
static void *late_close(void *p) {
  nap(30);
  pion_aio_close(g_at.io, *(int64_t *)p);
  return NULL;
}
static void test_closed_under_batch(int64_t io) {
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), b = pion_aio_batch_open(io, 1, 1);
  int raw;
  int64_t c = pair(io, l, &raw);
  g_at.io = io;
  for (int i = 0; i < 2; i++) {
    pthread_t t;
    sub(b, i ? PION_AIO_ACCEPT : PION_AIO_RECV, i ? l : c, 0);
    CHECK(!pthread_create(&t, NULL, late_close, i ? &l : &c));
    IS(one(b).res, PION_AIO_E_CLOSED);
    CHECK(!pthread_join(t, NULL));
  }
  pion_aio_batch_close(b);
  hang_up(raw);
}
#ifdef __linux__
/* Whether the system tells whoever waits at a listener of its end. Linux does, gVisor does not. */
static int door_tells(void) {
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  struct pollfd p = {.fd = socket(AF_INET, SOCK_STREAM, 0), .events = POLLIN};
  CHECK(!bind(p.fd, (struct sockaddr *)&a, sizeof a) && !listen(p.fd, 1) && !shutdown(p.fd, SHUT_RDWR));
  int told = poll(&p, 1, 0);
  close(p.fd);
  return told;
}
/* Where it does not, the bell of the listener does, in whichever way somebody waits there. Where it does there is none: that would be
 * one descriptor more for each. */
static void before_door(void *p) { job *j = p; j->got[0] = pion_aio_accept(j->io, j->a, 10000); }
static void *before_door_alone(void *p) { before_door(p); return NULL; }
static void test_deaf(void) {
  if (has_ring()) return; /* no such system has one */
  int has_tasks = g_mode != PION_AIO_SINGLE;
  int64_t io = io_open(4), l;
  int fds = count_fds();
  pion_aio_test_deaf(0);
  for (int i = 0; i < 3; i++) {
    CHECK((l = pion_aio_listen(io, "127.0.0.1", 9, 0)) > 0);
    IS(count_fds(), fds + 2 - door_tells());
    pion_aio_close(io, l);
  }
  IS(pion_aio_test_deaf(1), 1); /* the system was asked once */
  CHECK((l = pion_aio_listen(io, "127.0.0.1", 9, 0)) > 0);
  job in_task, alone = {.io = io, .a = l};
  test_closed_under_batch(io);
  IS(pion_aio_group_enter(io), 0);
  if (has_tasks) go(&in_task, io, before_door, l, 0);
  CHECK(!pthread_create(&alone.t, NULL, before_door_alone, &alone));
  while (!others_sleep()) nap(1);
  pion_aio_close(io, l);
  done_with(&alone);
  IS(alone.got[0], PION_AIO_E_CLOSED);
  if (has_tasks) { done_with(&in_task); IS(in_task.got[0], PION_AIO_E_CLOSED); }
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
  pion_aio_test_deaf(0);
}
#endif
/* Many wait to be sent, and the peer resets the connection: every one is told. With so little room at both ends not one of them can
 * be through before the peer reads, and it never does. */
static void test_reset_under_sends(int64_t io, int64_t l) {
  enum { SENDS = 48 };
  int64_t b = pion_aio_batch_open(io, SENDS, 1 << 20);
  int raw, few = 1 << 14;
  int64_t c = pair_with(io, l, &raw, few);
  pion_aio_done d;
  char x;
#ifdef _WIN32
  few = 0; /* it takes all of a part while there is any room */
#endif
  IS(setsockopt(pion_aio_test_fd(c), SOL_SOCKET, SO_SNDBUF, (void *)&few, sizeof few), 0); /* so that not even the first one goes out whole */
  for (int i = 0; i < SENDS; i++) sub(b, PION_AIO_SEND, c, i);
  no_wait(raw);
  while (recv(raw, &x, 1, MSG_PEEK) != 1) IS(pion_aio_batch_wait(b, &d, 1, 1), 0); /* until the first one is on its way */
  reset_by_peer(raw);
  for (int i = 0; i < SENDS; i++) {
    d = one(b);
#ifdef _WIN32
    if (!i && !d.res) continue; /* Server 2022 says of the one on its way that it is through */
#endif
    CHECK(d.res == -ECONNRESET || d.res == -EPIPE || d.res == -ECONNABORTED);
  }
  pion_aio_batch_close(b);
  pion_aio_close(io, c);
}

static void test_late_cancel(int64_t io, int64_t l) {
  int raw;
  int64_t c = pair(io, l, &raw);
  IS(pion_aio_group_enter(io), 0);
#ifdef _WIN32
  int rounds = 100; /* `nap(1)` takes 16 ms there */
#else
  int rounds = 300;
#endif
  for (int i = 0; i < rounds; i++) {
    job j = {0};
    go(&j, io, t_byte_and_cancel, c, 0);
    while (!j.step) nap(0);
    if (i % 3) nap(1);
    if (i % 2) pion_aio_task_cancel(j.id);
    CHECK(put(raw, "x", 1) == 1);
    if (i % 2 == 0) pion_aio_task_cancel(j.id);
    done_with(&j);
    CHECK((j.got[0] == 1 && j.got[1] == PION_AIO_E_CANCELED) || (j.got[0] == PION_AIO_E_CANCELED && j.got[1] == 1));
  }
  pion_aio_group_exit();
  pion_aio_close(io, c);
  hang_up(raw);
}
#ifndef _WIN32
/* A call has looked for a cancel, and is about to have what one rings. The cancel that comes just then rings nothing, so there has to be one more look. */
void pion_aio_test_gap(void (*f)(int32_t));
static _Atomic int64_t g_canceled_then;
static void canceled_then(int32_t at) {
  int64_t id = at == 50 ? atomic_exchange(&g_canceled_then, 0) : 0;
  if (id) pion_aio_task_cancel(id);
}
static void t_canceled_then(void *p) {
  job *j = p;
  char c;
  pion_aio_done d;
  int64_t b = j->b ? pion_aio_batch_open(j->io, 1, 1) : 0;
  if (b) sub(b, PION_AIO_RECV, j->a, 0);
  atomic_store(&g_canceled_then, j->id);
  j->got[0] = b ? pion_aio_batch_wait(b, &d, 1, 5000) : pion_aio_recv(j->io, j->a, &c, 1, 5000);
  if (b) pion_aio_batch_close(b);
}
static void test_cancel_rings_nothing(int64_t io, int64_t l) {
  int raw;
  int64_t c = pair(io, l, &raw);
  pion_aio_test_gap(canceled_then);
  IS(pion_aio_group_enter(io), 0);
  for (int in_batch = 0; in_batch < 2; in_batch++) {
    job j = {0};
    go(&j, io, t_canceled_then, c, in_batch);
    done_with(&j);
    IS(atomic_load(&g_canceled_then), 0);
    IS(j.got[0], PION_AIO_E_CANCELED);
  }
  pion_aio_group_exit();
  pion_aio_test_gap(NULL);
  pion_aio_close(io, c);
  hang_up(raw);
}
#endif

#ifdef __linux__
static int64_t g_ready_io, g_ready_conn, g_ready_batch, g_ready_op;
static void then_taken(void) {
  char x;
  IS(pion_aio_recv(g_ready_io, g_ready_conn, &x, 1, 5000), 1);
}
static void then_canceled(void) { pion_aio_batch_cancel(g_ready_batch, g_ready_op); }
static void then_closed(void) { pion_aio_close(g_ready_io, g_ready_conn); }
/* A batch learns from the first answer of the kernel that it reads far ahead. Nobody asks the kernel for what is over already, as a
 * short timer may be. */
static int64_t far_batch(int64_t io, int ops) {
  int64_t b = pion_aio_batch_open(io, ops, 16), o = pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 60000, 0);
  pion_aio_done d;
  IS(pion_aio_batch_wait(b, &d, 1, 1), 0);
  pion_aio_batch_cancel(b, o);
  IS(one(b).res, PION_AIO_E_CANCELED);
  return b;
}
/* The ring says that there is something, but by then another reader has it, or nobody wants it any more. */
static void test_far_told_late(int64_t io, int64_t l) {
  for (int how = 0; how < 3; how++) {
    int raw;
    char x;
    int64_t c = pair(io, l, &raw), b = far_batch(io, 2), o = sub(b, PION_AIO_RECV, c, 0);
    pion_aio_done d;
    IS(pion_aio_batch_wait(b, &d, 1, 5), 0);
    CHECK(put(raw, "x", 1) == 1);
    is_through(raw);
    g_ready_io = io;
    g_ready_conn = c;
    g_ready_batch = b;
    g_ready_op = o;
    pion_aio_test_on_ready(how == 0 ? then_taken : how == 1 ? then_canceled : then_closed);
    if (how == 0) {
      IS(pion_aio_batch_wait(b, &d, 1, 20), 0);
      CHECK(put(raw, "yz", 2) == 2);
      IS(one(b).res, 2);
    } else IS(one(b).res, how == 1 ? PION_AIO_E_CANCELED : PION_AIO_E_CLOSED);
    if (how == 1) { IS(pion_aio_recv(io, c, &x, 1, 5000), 1); CHECK(x == 'x'); } /* nothing was taken */
    pion_aio_batch_close(b);
    pion_aio_close(io, c);
    hang_up(raw);
  }
}
/* The ring takes no more waits: who asks for one is told, not left to wait. */
static void test_far_broken(int64_t io, int64_t l) {
  int raw[6], had = count_fds(), handles = pion_aio_test_open_handles();
  int64_t c[6], o[6], b = far_batch(io, 6);
  for (int i = 0; i < 6; i++) c[i] = pair(io, l, &raw[i]);
  end_ring();
  /* Room for 8: 5 wait for a socket each, 3 cancel. */
  for (int i = 0; i < 5; i++) o[i] = sub(b, PION_AIO_RECV, c[i], i);
  for (int i = 0; i < 3; i++) pion_aio_batch_cancel(b, o[i]);
  sub(b, PION_AIO_RECV, c[5], 9);
  pion_aio_done d = one(b);
  IS(d.tag, 9);
  CHECK(d.res < 0);
  pion_aio_batch_close(b);
  for (int i = 0; i < 6; i++) { pion_aio_close(io, c[i]); hang_up(raw[i]); }
  IS(pion_aio_test_open_handles(), handles);
  IS(count_fds(), had);
}
/* A kernel that reads far ahead, or here: says that it does. Receives and accepts only wait in the ring.
 * Without `test_no_jump`: a wait for what is there already ends as it is handed over, before the kernel tells of those
 * that came since it was asked last. It tells of all of them when asked next, and `owed` sees to that. */
static void test_far(int stage) {
  int64_t io = io_open(64), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  pion_aio_test_refuse_uring(stage);
  RUN(test_batch_net(io, l));
  RUN(test_short_reads(io, l));
  RUN(test_order(io, l));
  RUN(test_crowd(io, l));
  RUN(test_fair(io));
  RUN(test_crowd_busy(io));
  RUN(test_standing(io, l));
  RUN(test_always_room(io, l));
  RUN(test_standing_random(io, l));
  RUN(test_standing_fair(io, l));
  RUN(test_standing_over(io, l));
  RUN(test_standing_busy(io, l));
  RUN(test_standing_closed(io, l));
  RUN(test_cancel_at_once(io, l));
  RUN(test_unheard_accept(io, l));
  RUN(test_at_accept(io));
  RUN(test_closed_under_batch(io));
  RUN(test_reset_under_sends(io, l));
  RUN(test_random(io, l));
  RUN(test_close_in_use(io, l, TIMES(100, 50)));
  RUN(test_many_batches(io, l));
  if (stage == 5) { /* these need it always */
    RUN(test_far_told_late(io, l));
    RUN(test_far_broken(io, l));
  }
  pion_aio_test_refuse_uring(0);
  IS(pion_aio_shutdown(io), 0);
}
#endif

/* ---- A thread whose stack goes with it ----
 * Whoever still reads or writes there afterwards ends the program: the stack is the test's own, since the system may keep its own for the next thread. */
typedef struct {
  pthread_t t;
  void *(*f)(void *), *p, *stack;
#ifdef __APPLE__
  mach_port_t port;
#endif
} own_stack;
enum { OWN_STACK = 1 << 20 };
static void *own_stack_runs(void *p) {
  own_stack *o = p;
#ifdef __APPLE__
  o->port = mach_thread_self();
#endif
  return o->f(o->p);
}
static void own_stack_starts(own_stack *o, void *(*f)(void *), void *p) {
  *o = (own_stack){.f = f, .p = p};
#ifdef _WIN32 /* where the system's own go with their threads */
  CHECK(!pthread_create(&o->t, NULL, own_stack_runs, o));
#else
  pthread_attr_t at;
  CHECK((o->stack = mmap(NULL, OWN_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)) != MAP_FAILED);
  CHECK(!pthread_attr_init(&at) && !pthread_attr_setstack(&at, o->stack, OWN_STACK) && !pthread_create(&o->t, &at, own_stack_runs, o));
  pthread_attr_destroy(&at);
#endif
}
static void own_stack_goes(own_stack *o) {
  CHECK(!pthread_join(o->t, NULL));
#ifdef __APPLE__
  /* Whoever comes to `pthread_join` there just behind the moment when the thread says that it is over is let go at once, and that thread still has some
   * instructions to go on its stack (`_pthread_terminate`). Only the kernel knows when it is gone. */
  struct thread_basic_info is;
  mach_msg_type_number_t n;
  while (n = THREAD_BASIC_INFO_COUNT, thread_info(o->port, THREAD_BASIC_INFO, (thread_info_t)&is, &n) == KERN_SUCCESS) sched_yield();
  CHECK(mach_port_deallocate(mach_task_self(), o->port) == KERN_SUCCESS);
#endif
#ifndef _WIN32
  CHECK(!munmap(o->stack, OWN_STACK));
#endif
}

#ifdef __linux__
/* Of a batch only what was used takes memory, and not 2 MiB with the first buffer. But what goes past the cache goes faster there, if it is more than a page.
 * The child of a `fork` gets none of it, or such a read could be lost. Where a container refuses that, there are no large ones before Linux 5.8: more would be. */
static void test_large_pages(int64_t io) {
  static const struct { int32_t size, direct, refused, copies, large; } all[] = {
      {LARGE, 0, 0, 0, 0}, {LARGE, 1, 0, 0, 1}, {4096, 1, 0, 0, 0}, {LARGE, 1, 0, 1, 1}, {LARGE, 1, 1, 0, 1}, {LARGE, 1, 1, 1, 0}};
  int none = access("/sys/kernel/mm/transparent_hugepage", F_OK) != 0;
  for (int i = 0; i < 6; i++) {
    int large = all[i].large && !none && (!all[i].refused || since_linux(5, 8));
    pion_aio_test_copies_large(all[i].copies);
    pion_aio_test_refuse_apart(EINVAL, all[i].refused);
    int64_t f = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), all[i].direct, 1), b = pion_aio_batch_open(io, 4, all[i].size);
    CHECK(b > 0);
    IS(may_be_large(pion_aio_test_bufs(b)), 0);
    IS(has_flag(pion_aio_test_bufs(b), NOT_FORKED), !all[i].refused);
    if (f < 0) IS(f, -EINVAL); /* this file system has nothing that goes past the cache */
    for (int write = 0; f > 0 && write < 2; write++) {
      CHECK(pion_aio_batch_submit(b, write ? PION_AIO_WRITE : PION_AIO_READ, f, buf_of(b), 0, 4096, 0, 0) > 0);
      IS(may_be_large(pion_aio_test_bufs(b)), large);
      IS(has_flag(pion_aio_test_bufs(b), NOT_FORKED), !all[i].refused);
      pion_aio_batch_free(b, one(b).buf);
    }
    pion_aio_batch_close(b);
    if (f > 0) pion_aio_close(io, f);
  }
  pion_aio_test_copies_large(0);
  cut_file(0);
}
#endif

#include "pion_aio_names_test.h"
#include "pion_aio_send_test.h"
#ifdef FIBERS
#include "pion_aio_fiber_test.h"
#include "pion_aio_tasks_test.h"
#ifdef __linux__
#include "pion_aio_rings_test.h"
#endif
#ifndef _WIN32
#include "pion_aio_fork_test.h"
#endif
#endif
#include "pion_aio_pool_test.h"
/* Slot zero is unused and the Io itself takes one. Opening it reserves no place in advance. */
static void test_task_limit(void) {
  IS(pion_aio_open(g_mode, 0), PION_AIO_E_INVALID);
  IS(pion_aio_open(g_mode, (1 << 20) - 1), PION_AIO_E_INVALID);
  int64_t io = io_open((1 << 20) - 2);
  IS(pion_aio_shutdown(io), 0);
}
/* As many handles and descriptors are open as before. */
static void left_nothing(int handles, int fds) {
  int still_open;
  IS(pion_aio_test_open_handles(), handles);
  /* Pool threads let go of the last things. */
  for (int i = 0; (still_open = count_fds()) != fds && i < 500; i++) nap(10);
  IS(still_open, fds);
}
#include "pion_aio_memory_test.h"
/* What no task has a part in. A thread without tasks calls the very same functions where its `Io` has `Fibers`, but for files. */
static void test_without_tasks(int64_t io, int64_t l) {
  RUN(test_order(io, l));
#ifndef _WIN32
  RUN(test_batch_no_memory(io, l));
#endif
#ifdef __linux__
  if (BY_THREADS) RUN(test_large_pages(io)); /* each batch has its memory in the same way */
#endif
  RUN(test_standing_closed(io, l));
  RUN(test_at_accept(io));
  if (BY_THREADS) RUN(test_share_port(io));
  RUN(test_closed_under_batch(io));
  RUN(test_many_batches(io, l));
  if (TSAN && g_mode != PION_AIO_THREADS) return; /* one thread does the rest, and only there others that belong to the library */
  if (BY_THREADS) RUN(test_direct(io, l));
  RUN(test_batch_net(io, l));
#ifdef __APPLE__
  if (g_mode == PION_AIO_KQUEUE) RUN(test_looks_awake(io, l));
#endif
  RUN(test_limits(io, l));
  RUN(test_crowd(io, l));
  RUN(test_fair(io));
  RUN(test_crowd_busy(io));
  RUN(test_always_room(io, l));
  RUN(test_standing_random(io, l));
  RUN(test_standing_over(io, l));
  RUN(test_standing_busy(io, l));
  RUN(test_standing_lends(io, l));
#ifdef __linux__
  RUN(test_standing_canceled_dry(io, l));
  RUN(test_standing_far(io, l));
  RUN(test_standing_refused_late(io, l));
#endif
  RUN(test_no_jump(io, l, 0));
  RUN(test_no_jump(io, l, 1));
  RUN(test_standing_fair(io, l));
  RUN(test_cancel_at_once(io, l));
  RUN(test_unheard_accept(io, l));
  RUN(test_unheard_receive(io, l));
  RUN(test_reset_under_sends(io, l));
  RUN(test_random(io, l));
}
typedef struct {
  int64_t b;
  _Atomic int32_t entered;
  _Atomic int32_t sent;
} bw_wake;
static void *bw_wake_later(void *p) {
  bw_wake *w = p;
  UNTIL(atomic_load(&w->entered));
  nap(50);
  atomic_store(&w->sent, 1);
  IS(pion_aio_batch_wake(w->b), 0);
  return NULL;
}
typedef struct {
  _Atomic int64_t b;
  _Atomic int32_t stop;
} bw_race;
static void *bw_hammer(void *p) {
  bw_race *r = p;
  while (!atomic_load(&r->stop)) {
    int64_t h = atomic_load(&r->b);
    if (h > 0) {
      int32_t e = pion_aio_batch_wake(h);
      CHECK(e == 0 || e == PION_AIO_E_CLOSED);
    } else {
      usleep(50);
    }
  }
  return NULL;
}
typedef struct {
  int64_t io;
  _Atomic int32_t ready;
  _Atomic int32_t got;
  _Atomic int32_t wake_after;
} bw_shut;
static void *bw_wait_shutdown(void *p) {
  bw_shut *s = p;
  int64_t b = pion_aio_batch_open(s->io, 2, 64);
  pion_aio_done d;
  CHECK(b > 0);
  pion_aio_batch_waker(b);
  atomic_store(&s->ready, 1);
  atomic_store(&s->got, pion_aio_batch_wait(b, &d, 1, -1));
  atomic_store(&s->wake_after, pion_aio_batch_wake(b));
  pion_aio_batch_close(b);
  return NULL;
}
/* It is told though somebody wakes the batch before each `wait`. */
static void told_beside_wakes(int64_t b, pion_aio_done *d, const char *what) {
  int32_t n;
  atomic_store(&g_awaited, what);
  do {
    IS(pion_aio_batch_wake(b), 0);
    n = pion_aio_batch_wait(b, d, 1, -1);
  } while (!n);
  atomic_store(&g_awaited, NULL);
  IS(n, 1);
}
static void test_batch_waker(int64_t io) {
  pion_aio_done d;
  /* Control: a batch without a waker still returns immediately with 0 pending. */
  int64_t plain = pion_aio_batch_open(io, 2, 64);
  CHECK(plain > 0);
  int64_t t0 = now_us();
  IS(pion_aio_batch_wait(plain, &d, 1, 20000), 0);
  CHECK(now_us() - t0 < 5000000);
  pion_aio_batch_close(plain);

  /* Wake before wait coalesces multiple wakes into one; next wait sleeps for timeout_ms. */
  int64_t b = pion_aio_batch_open(io, 4, 64);
  CHECK(b > 0);
  pion_aio_batch_waker(b);
  IS(pion_aio_batch_wake(b), 0);
  IS(pion_aio_batch_wake(b), 0);
  IS(pion_aio_batch_wake(b), 0);
  t0 = now_us();
  IS(pion_aio_batch_wait(b, &d, 1, 20000), 0);
  CHECK(now_us() - t0 < 5000000);
  t0 = now_us();
  IS(pion_aio_batch_wait(b, &d, 1, 0), 0);
  CHECK(now_us() - t0 < 5000000);
  t0 = now_us();
  IS(pion_aio_batch_wait(b, &d, 1, 30), 0);
  CHECK(now_us() - t0 >= 15000);
  IS(pion_aio_test_batch(b, 1), 0);

  /* Cross-thread wake during wait with 0 in-flight operations. */
  bw_wake w = {.b = b};
  pthread_t th;
  IS(pthread_create(&th, NULL, bw_wake_later, &w), 0);
  t0 = now_us();
  atomic_store(&w.entered, 1);
  IS(pion_aio_batch_wait(b, &d, 1, 20000), 0);
  int64_t dt = now_us() - t0;
  IS(atomic_load(&w.sent), 1);
  CHECK(dt < 15000000);
  IS(pthread_join(th, NULL), 0);

  /* Cross-thread wake during wait with an in-flight operation. */
  int is_fake = pion_aio_backend(io) == PION_AIO_FAKE;
  int64_t hang_conn = 0;
  if (is_fake) {
    hang_conn = pion_aio_fake_conn(io, -1);
    IS(pion_aio_fake_feed(io, hang_conn, 2, NULL, 0, 0), 0);
    CHECK(pion_aio_batch_submit(b, PION_AIO_RECV, hang_conn, buf_of(b), 0, -1, 0, 77) > 0);
  } else {
    CHECK(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 20000, 77) > 0);
  }
  atomic_store(&w.entered, 0);
  atomic_store(&w.sent, 0);
  IS(pthread_create(&th, NULL, bw_wake_later, &w), 0);
  t0 = now_us();
  atomic_store(&w.entered, 1);
  IS(pion_aio_batch_wait(b, &d, 1, is_fake ? -1 : 20000), 0);
  dt = now_us() - t0;
  IS(atomic_load(&w.sent), 1);
  CHECK(dt < 15000000);
  IS(pthread_join(th, NULL), 0);

  /* Wake combined with a ready completion clears the wake flag (real backends). */
  if (!is_fake) {
    int64_t b3 = pion_aio_batch_open(io, 2, 64);
    CHECK(b3 > 0);
    pion_aio_batch_waker(b3);
    CHECK(pion_aio_batch_submit(b3, PION_AIO_TIMER, 0, 0, 0, 0, 0, 88) > 0);
    nap(5);
    IS(pion_aio_batch_wake(b3), 0);
    IS(pion_aio_batch_wait(b3, &d, 1, 5000), 1);
    IS(d.tag, 88);
    IS(d.res, 0);
    t0 = now_us();
    IS(pion_aio_batch_wait(b3, &d, 1, 30), 0);
    CHECK(now_us() - t0 >= 15000);
    pion_aio_batch_close(b3);
  }

  /* With a wake that nobody took `close` still hears from the system that it let go of what was under way. */
  if (!is_fake) {
    int64_t b5 = pion_aio_batch_open(io, 2, 64), door = pion_aio_listen(io, "127.0.0.1", 9, 0);
    CHECK(b5 > 0 && door > 0);
    pion_aio_batch_waker(b5);
    CHECK(pion_aio_batch_submit(b5, PION_AIO_ACCEPT, door, 0, 0, 0, 0, 0) > 0);
    IS(pion_aio_batch_wait(b5, &d, 1, 1), 0);
    IS(pion_aio_batch_wake(b5), 0);
    atomic_store(&g_awaited, "the close of a batch with a wake that nobody took and an accept under way");
    pion_aio_batch_close(b5);
    atomic_store(&g_awaited, NULL);
    pion_aio_close(io, door);
  }

  /* With every buffer lent and nothing else under way `wait` sleeps on: whoever has one may wake it. */
  if (!is_fake) {
    int raw;
    int64_t b6 = pion_aio_batch_open(io, 1, 64), door = pion_aio_listen(io, "127.0.0.1", 9, 0), c = pair(io, door, &raw);
    CHECK(b6 > 0);
    pion_aio_batch_waker(b6);
    CHECK(pion_aio_batch_submit(b6, PION_AIO_RECV_ALL, c, 0, 0, 0, 0, 5) > 0);
    CHECK(put(raw, "ab", 2) == 2);
    IS(pion_aio_batch_wait(b6, &d, 1, -1), 1);
    IS(d.res, 2);
    bw_wake w6 = {.b = b6};
    IS(pthread_create(&th, NULL, bw_wake_later, &w6), 0);
    atomic_store(&w6.entered, 1);
    IS(pion_aio_batch_wait(b6, &d, 1, -1), 0);
    IS(atomic_load(&w6.sent), 1);
    IS(pthread_join(th, NULL), 0);
    hang_up(raw);
    pion_aio_batch_close(b6);
    pion_aio_close(io, c);
    pion_aio_close(io, door);
  }

  /* A wake takes along nothing that the system or the pool said before it, and keeps none of it out, however often one comes. */
  if (!is_fake) {
    int64_t b4 = pion_aio_batch_open(io, 2, 64), f = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 0, 1);
    CHECK(b4 > 0 && f > 0);
    pion_aio_batch_waker(b4);
    for (int often = 0; often < 2; often++) {
      int32_t n;
      CHECK(pion_aio_batch_submit(b4, PION_AIO_SYNC, f, 0, 0, 0, 0, 99) > 0);
      nap(20);
      do {
        if (!often) atomic_store(&g_awaited, "the end of a sync that was over before the wake");
        else atomic_store(&g_awaited, "the end of a sync with a wake before each wait");
        IS(pion_aio_batch_wake(b4), 0);
        n = pion_aio_batch_wait(b4, &d, 1, -1);
        if (!often && !n) n = pion_aio_batch_wait(b4, &d, 1, -1);
      } while (!n);
      IS(n, 1);
      IS(d.tag, 99);
      IS(d.res, 0);
    }
    /* The same for a socket, of which the system tells and not the pool. */
    int raw;
    int64_t door = pion_aio_listen(io, "127.0.0.1", 9, 0), c = pair(io, door, &raw);
    CHECK(pion_aio_batch_submit(b4, PION_AIO_RECV, c, buf_of(b4), 0, -1, 0, 100) > 0);
    IS(pion_aio_batch_wait(b4, &d, 1, 1), 0);
    CHECK(put(raw, "x", 1) == 1);
    nap(20);
    told_beside_wakes(b4, &d, "a byte that came, with a wake before each wait");
    IS(d.tag, 100);
    IS(d.res, 1);
    pion_aio_close(io, c);
    hang_up(raw);
    pion_aio_close(io, door);
    pion_aio_batch_close(b4);
    pion_aio_close_file(io, f);
  }

  /* Nor does a wake keep out that the connection of a standing receive was closed which waits for a free buffer: nobody but the batch itself looks for that. */
  int peer = -1;
  int64_t b7 = pion_aio_batch_open(io, 1, 64), door = is_fake ? 0 : pion_aio_listen(io, "127.0.0.1", 9, 0), c = is_fake ? pion_aio_fake_conn(io, -1) : pair(io, door, &peer);
  CHECK(b7 > 0 && c > 0);
  pion_aio_batch_waker(b7);
  if (is_fake) IS(pion_aio_fake_feed(io, c, 0, "y", 1, 0), 0);
  else CHECK(put(peer, "y", 1) == 1);
  CHECK(pion_aio_batch_submit(b7, PION_AIO_RECV_ALL, c, 0, 0, 0, 0, 101) > 0);
  IS(pion_aio_batch_wait(b7, &d, 1, -1), 1);
  IS(d.kind, PION_AIO_RECV_ALL); /* the only buffer is lent now */
  IS(pion_aio_batch_wait(b7, &d, 1, 1), 0);
  pion_aio_close(io, c);
  told_beside_wakes(b7, &d, "the end of a standing receive without a buffer, with a wake before each wait");
  IS(d.kind, PION_AIO_RECV);
  IS(d.res, PION_AIO_E_CLOSED);
  if (!is_fake) { hang_up(peer); pion_aio_close(io, door); }
  pion_aio_batch_close(b7);

  /* Leave an unread wake on b, close it, then reopen b2 (reusing ring/wake_fd on io_uring). */
  IS(pion_aio_batch_wake(b), 0);
  pion_aio_batch_close(b);
  if (hang_conn) pion_aio_close(io, hang_conn);
  IS(pion_aio_batch_wake(b), PION_AIO_E_CLOSED);
  int64_t b2 = pion_aio_batch_open(io, 4, 64);
  CHECK(b2 > 0);
  pion_aio_batch_waker(b2);
  IS(pion_aio_batch_wake(b), PION_AIO_E_CLOSED);
  t0 = now_us();
  IS(pion_aio_batch_wait(b2, &d, 1, 30), 0);
  CHECK(now_us() - t0 >= 15000);
  pion_aio_batch_close(b2);

  /* Concurrent wake() vs close() and reopen (wake_fd reuse stress). */
  bw_race r = {0};
  pthread_t t1, t2;
  IS(pthread_create(&t1, NULL, bw_hammer, &r), 0);
  IS(pthread_create(&t2, NULL, bw_hammer, &r), 0);
  for (int i = 0; i < TIMES(300, 40); i++) {
    int64_t cur = pion_aio_batch_open(io, 4, 64);
    CHECK(cur > 0);
    pion_aio_batch_waker(cur);
    atomic_store(&r.b, cur);
    if ((i & 7) == 0) (void)pion_aio_batch_wait(cur, &d, 1, 10);
    else (void)pion_aio_batch_wait(cur, &d, 1, 0);
    pion_aio_batch_close(cur);
    IS(pion_aio_batch_wake(cur), PION_AIO_E_CLOSED);
  }
  atomic_store(&r.stop, 1);
  IS(pthread_join(t1, NULL), 0);
  IS(pthread_join(t2, NULL), 0);
}
#if defined(FIBERS) && !defined(_WIN32)
/* In the child `wake` says whose batch it is and `close` returns, whatever other threads were at just then: one that wakes may have the lock of the `Io`, and nobody lets go of it there. */
static void wakes_there(void) {
  IS(pion_aio_batch_wake(g_both.b), -EBADF);
  pion_aio_batch_close(g_both.b);
}
static void test_fork_waker(void) {
  int64_t io = io_open(4);
  bw_race r = {0};
  pthread_t t[3];
  CHECK((g_both.b = pion_aio_batch_open(io, 2, 64)) > 0);
  pion_aio_batch_waker(g_both.b);
  for (int i = 0; i < 3; i++) IS(pthread_create(&t[i], NULL, bw_hammer, &r), 0);
  for (int i = 0; i < FORKS(20, 4); i++) {
    atomic_store(&r.b, g_both.b);
    nap(1); /* now they are at it, and not only about to be */
    pid_t child = fork(); /* not `forks`, which waits until all others sleep */
    if (child) atomic_store(&r.b, 0); /* what the child does they need not go on for */
    child_does(child, wakes_there);
  }
  atomic_store(&r.stop, 1);
  for (int i = 0; i < 3; i++) IS(pthread_join(t[i], NULL), 0);
  pion_aio_batch_close(g_both.b);
  IS(pion_aio_shutdown(io), 0);
}
#endif
static void test_batch_waker_shutdown(int64_t io2) {
  bw_shut s = {.io = io2};
  pthread_t th;
  IS(pthread_create(&th, NULL, bw_wait_shutdown, &s), 0);
  UNTIL(atomic_load(&s.ready) == 1);
  nap(20);
  IS(pion_aio_shutdown(io2), 0);
  IS(pthread_join(th, NULL), 0);
  IS(atomic_load(&s.got), PION_AIO_E_CLOSED);
  IS(atomic_load(&s.wake_after), PION_AIO_E_CLOSED);
}
static void test_backend(void) {
  const int mode = g_mode, starts = BY_THREADS || (mode == PION_AIO_FIBERS && !g_again); /* a task is a thread, or one of `Fibers` */
  int fds = count_fds(), handles = pion_aio_test_open_handles();
  RUN(test_task_limit());
  int64_t io = io_open(64), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  CHECK(l > 0);
  if (mode != PION_AIO_FIBERS) test_without_tasks(io, l);
  RUN(test_files(io));
  RUN(test_short_reads(io, l));
  RUN(test_standing(io, l));
  RUN(test_batch_waker(io));
  RUN(test_fair_to_sockets(io));
  RUN(test_close_in_use(io, l, TIMES(100, 50)));
  if (mode != PION_AIO_SINGLE) {
    RUN(test_next_task(io));
    RUN(test_successor(io, l));
#ifndef _WIN32
    RUN(test_cancel_rings_nothing(io, l));
#endif
    if (BY_THREADS) RUN(test_late_cancel(io, l));
    RUN(test_gives_up(io, l));
#ifdef FIBERS
    if (starts) RUN(test_soft(io));
    if (mode == PION_AIO_THREADS) { RUN(test_passes_by(io, l)); RUN(test_released_alone()); } /* the others that have threads do the same */
#endif
  }
  if (BY_THREADS) RUN(test_names_and_datagrams(io));
  if (mode != PION_AIO_SINGLE) {
    RUN(test_bytes_once(io, l));
    RUN(test_bytes_sent_once(io, l));
#ifdef _WIN32
    RUN(test_receives_alone(io, l));
#endif
  }
  RUN(test_tasks(io, l));
  RUN(test_full(io));
  if (BY_THREADS) RUN(test_six(io));
  RUN(test_direct_write(io));
  if (BY_THREADS && mode != PION_AIO_FIBERS) test_sends(io, PLAIN);
  if (BY_THREADS && mode != PION_AIO_SINGLE) test_sends(io, TASK);
  if (BY_THREADS && mode != PION_AIO_SINGLE && mode != PION_AIO_FIBERS) RUN(test_start(io));
  if (starts && mode != PION_AIO_SINGLE) RUN(test_future(io));
  IS(pion_aio_shutdown(io), 0);
  RUN(test_batch_waker_shutdown(io_open(4)));
  RUN(test_shutdown());
  RUN(test_shut_batch(io_open(4)));
  if (BY_THREADS) RUN(test_close_own());
#ifdef __linux__
  RUN(test_deaf());
#endif
  RUN(test_owned());
  if (starts && mode != PION_AIO_SINGLE) {
    RUN(test_shutdown_closures());
    RUN(test_room_behind());
    RUN(test_kept_first(io_open(1000)));
  }
  if (BY_THREADS && mode != PION_AIO_SINGLE) {
    RUN(test_stubborn());
    RUN(test_other_io());
  }
  if (BY_THREADS) for (int i = 0; i < 10; i++) RUN(shutdown_against(io_open(4), 1));
  RUN(test_must_be_concurrent());
  if (mode == PION_AIO_THREADS) { /* only there a socket needs a thread of the pool */
    RUN(test_pool_wakeup());
    RUN(test_no_thread());
  }
  left_nothing(handles, fds);
  printf("%s ok\n", g_name);
}
#if defined(FIBERS) && !defined(_WIN32)
/* What a `fork` does with each kind of `Io`. */
static void test_forked(void) {
  int fds = count_fds(), handles = pion_aio_test_open_handles();
  RUN(test_fork_batch(0));
#ifdef __linux__
  RUN(test_fork_batch(1));
#endif
  RUN(test_fork_waker());
  RUN(test_fork_open());
  RUN(test_fork_client());
  RUN(test_fork_batches());
  if (g_mode == (ON_MAC ? PION_AIO_KQUEUE : PION_AIO_THREADS) && !(TSAN && ON_MAC)) { /* a task is a thread, and the same one with each that gives it one */
    RUN(test_fork_alone(g_mode, 1));
    RUN(test_fork_in_release(g_mode, 1));
#if !defined(__SANITIZE_THREAD__) /* it cannot follow a thread there to its end */
    RUN(test_fork_ends(g_mode, 1));
    RUN(test_fork_stops(g_mode, 1));
    RUN(test_fork_amid_its_end(g_mode, 1));
#endif
  }
  test_as_child();
  left_nothing(handles, fds);
}
#endif

#ifndef __linux__
/* Once, before anything is counted: at the first connection and the first name the system opens things for its own use
 * (macOS a socket to its resolver) and keeps them. */
static void test_system_opens(int mode) {
  g_mode = mode;
  int64_t io = io_open(4), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  test_direct(io, l);
#ifdef _WIN32 /* mswsock.dll three more at the first `connect` that does not wait, which is how the tasks of `Fibers` connect */
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)pion_aio_port(io, l)), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  int c = (int)socket(AF_INET, SOCK_STREAM, 0);
  no_wait(c);
  CHECK(!connect((SOCKET)c, (struct sockaddr *)&a, sizeof a) || would_block());
  hang_up(c);
#ifdef FIBERS
  pion_aio_test_watch_timer(); /* and one that the library keeps */
#endif
#endif
  IS(pion_aio_shutdown(io), 0);
}
#else
/* ---- When io_uring is refused ---- */
static void expect_backend(int asked, int got, const char *first, const char *why, int use) {
  char p[96] = "";
  int64_t io = pion_aio_open(asked, 4);
  CHECK(io > 0);
  IS(pion_aio_backend(io), got);
  int32_t n = pion_aio_reason(io, p, 95);
  p[n] = 0;
  if (strncmp(p, first, strlen(first)) || !strstr(p, why)) { fprintf(stderr, "reason: %s\n", p); abort(); }
#ifdef FIBERS
  if (use) test_fiber_same(io);
#endif
  (void)use;
  IS(pion_aio_shutdown(io), 0);
}
static void say_tasks(const char *is);
static void expect_fallback(const char *why, int32_t error, int use) {
  (void)use;
#if defined(__linux__) && defined(FIBERS)
  char lacks[200];
  lacks[pion_aio_why_not(PION_AIO_FIBERS, lacks, sizeof lacks - 1)] = 0;
  if (!*lacks) expect_backend(PION_AIO_AUTO, PION_AIO_FIBERS, "epoll, since ", why, 0);
  else expect_backend(PION_AIO_AUTO, PION_AIO_EPOLL, "", why, 0);
  say_tasks("threads");
  expect_backend(PION_AIO_AUTO, PION_AIO_EPOLL, "PION_AIO_TASKS=threads; ", why, 0);
  say_tasks(NULL);
#else
  expect_backend(PION_AIO_AUTO, PION_AIO_EPOLL, "", why, 0);
#endif
#ifdef FIBERS
  expect_backend(PION_AIO_FIBERS, PION_AIO_FIBERS, "epoll, since ", why, use);
#endif
  IS(pion_aio_open(PION_AIO_URING, 4), error); /* asked for by name: never another one in silence */
}
static void test_fallback(int uring) {
  pion_aio_test_refuse_uring(1);
  expect_fallback("io_uring_setup", -EPERM, 1);
  if (uring) {
    pion_aio_test_refuse_uring(2);
    expect_fallback("io_uring_enter", -EPERM, 1);
    pion_aio_test_refuse_uring(6);
    expect_fallback("lacks an operation", -EOPNOTSUPP, 1);
    pion_aio_test_refuse_uring(7); /* this thread stood still for as long as the answer may take, but there it is */
    int64_t io = pion_aio_open(PION_AIO_URING, 4);
    CHECK(io > 0);
    IS(pion_aio_shutdown(io), 0);
    pion_aio_test_ring_short(0, EAGAIN, -1); /* and all the while it had no memory: then it may work later */
    IS(pion_aio_open(PION_AIO_URING, 4), -ENOMEM);
    pion_aio_test_refuse_uring(0);
    pion_aio_test_ring_short(0, ENOMEM, 3);
    CHECK((io = pion_aio_open(PION_AIO_URING, 4)) > 0);
    IS(pion_aio_test_ring_short(0, 0, 0), 3);
    IS(pion_aio_shutdown(io), 0);
  }
  pion_aio_test_refuse_uring(0);
  /* As a container does it. Its rules may not know `epoll_pwait2` either, and say so in one way or another. */
  static const struct { int nr, pwait2; } rules[] = {{__NR_io_uring_setup, 0}, {__NR_io_uring_setup, EPERM}, {__NR_io_uring_setup, ENOSYS}, {__NR_io_uring_setup, EACCES}, {__NR_io_uring_enter, 0}};
  for (int i = 0; i < (uring ? 5 : 4); i++) {
    int enter = rules[i].nr == __NR_io_uring_enter, no = rules[i].pwait2;
    pid_t pid = forks();
    if (!pid) {
      struct sock_filter f[] = {
          BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
          BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, rules[i].nr, 0, 1),
          BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
          BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 441 /* `epoll_pwait2`, everywhere */, 0, 1),
          BPF_STMT(BPF_RET | BPF_K, no ? SECCOMP_RET_ERRNO | no : SECCOMP_RET_ALLOW),
          BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
      };
      struct sock_fprog prog = {sizeof f / sizeof *f, f};
      if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog)) _exit(77);
#ifdef __SANITIZE_THREAD__
      int use = 0; /* it hears of no stack in a process that had more than one when it was forked */
#else
      int use = 1;
#endif
      expect_fallback(enter ? "io_uring_enter" : "io_uring_setup", -EPERM, use);
      _exit(0);
    }
    int st;
    CHECK(waitpid(pid, &st, 0) == pid);
    if (WIFEXITED(st) && WEXITSTATUS(st) == 77) printf("fallback under seccomp skipped: no filter allowed here\n");
    else IS(st, 0);
  }
  /* Descriptors left for the ring, but not for the sockets it is tried with. */
  if (uring) {
    pid_t pid = forks();
    if (!pid) {
      int next = dup(0);
      CHECK(next >= 0 && !close(next));
      struct rlimit most = {(rlim_t)next + 1, (rlim_t)next + 1};
      CHECK(!setrlimit(RLIMIT_NOFILE, &most));
      expect_fallback("no sockets", -EMFILE, 0);
      _exit(0);
    }
    int st;
    CHECK(waitpid(pid, &st, 0) == pid);
    IS(st, 0);
  }
  printf("fallback ok\n");
}
#endif
#ifdef _WIN32
/* Aborted without being asked, after it had moved something: nothing is lost, and nothing goes out twice. */
enum { PART = 4 << 20, PARTS = 4 };
static void *read_all(void *p) {
  char *x = malloc(PART);
  size_t all = 0;
  for (int n; (n = get(*(int *)p, x, PART)) > 0;) all += (size_t)n;
  free(x);
  return (void *)all;
}
static void test_aborted_late(void) {
  int64_t io = io_open(4), l = pion_aio_listen(io, "127.0.0.1", 9, 0), b = pion_aio_batch_open(io, PARTS + 1, PART);
  int raw, left = PARTS;
  int64_t c = pair(io, l, &raw);
  pion_aio_done d;
  pthread_t t;
  void *all;
  sub(b, PION_AIO_RECV, c, 0);
  pion_aio_test_abort_next();
  IS(pion_aio_batch_wait(b, &d, 1, 20), 0);
  CHECK(put(raw, "abc", 3) == 3);
  IS(one(b).res, 3);
  for (int i = 0; i < PARTS; i++) sub(b, PION_AIO_SEND, c, i);
  while (pion_aio_batch_wait(b, &d, 1, 50) == 1) { IS(d.res, 0); left--; }
  CHECK(left > 0); /* one waits in the system */
  pion_aio_test_abort_next();
  CHECK(!pthread_create(&t, NULL, read_all, &raw));
  while (left--) IS(one(b).res, 0);
  pion_aio_batch_close(b);
  pion_aio_close(io, c);
  CHECK(!pthread_join(t, &all));
  IS((size_t)all, (size_t)PART * PARTS);
  hang_up(raw);
  IS(pion_aio_shutdown(io), 0);
}
/* Windows gives out what lies at a port only while fewer threads run there than it was made for, and whoever asked it last counts as one
 * for as long as it computes. So beside as many as there are processors, all of which compute behind their `wait`, the next one has to get
 * what came for it all the same. */
typedef struct { pthread_t t; int64_t io, c; int raw; } at_port;
static _Atomic int g_port_told, g_port_left;
static void *told_at_port(void *p) {
  const at_port *m = p;
  int64_t b = pion_aio_batch_open(m->io, 1, 16);
  pion_aio_done d;
  sub(b, PION_AIO_RECV, m->c, 0);
  IS(pion_aio_batch_wait(b, &d, 1, 0), 0); /* now it is with the system: what is there before that comes without a packet */
  IS(put(m->raw, "x", 1), 1);
  IS(one(b).res, 1);
  atomic_fetch_add(&g_port_told, 1);
  while (!atomic_load(&g_port_left)) {} /* one that sleeps does not count, so it turns, for once */
  pion_aio_batch_close(b);
  return p;
}
static void test_port_for_all(void) {
  SYSTEM_INFO has;
  GetSystemInfo(&has);
  int n = (int)has.dwNumberOfProcessors + 1;
  at_port *m = calloc((size_t)n, sizeof *m);
  int64_t io = io_open(4), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  atomic_store(&g_port_told, 0);
  atomic_store(&g_port_left, 0);
  for (int i = 0; i < n; i++) {
    m[i].io = io;
    m[i].c = pair(io, l, &m[i].raw);
    CHECK(!pthread_create(&m[i].t, NULL, told_at_port, &m[i]));
    UNTIL(atomic_load(&g_port_told) > i);
  }
  atomic_store(&g_port_left, 1);
  for (int i = 0; i < n; i++) { CHECK(!pthread_join(m[i].t, NULL)); hang_up(m[i].raw); }
  IS(pion_aio_shutdown(io), 0);
  free(m);
}
/* Nobody can look at the port any more: whoever waits is told, and the buffers stay for the kernel. */
static void test_lost_port(void) {
  int before = pion_aio_test_open_handles();
  int64_t io = io_open(4), l = pion_aio_listen(io, "127.0.0.1", 9, 0), b = pion_aio_batch_open(io, 2, 16);
  int raw;
  int64_t c = pair(io, l, &raw);
  pion_aio_done d;
  sub(b, PION_AIO_RECV, c, 0);
  pion_aio_test_lose_port(1);
  IS(pion_aio_batch_wait(b, &d, 1, -1), -EBADF);
  pion_aio_batch_close(b);
  IS(pion_aio_is_open(b), 0);
  pion_aio_test_lose_port(0);
  hang_up(raw);
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_test_open_handles(), before + 2); /* the batch and its connection */
}
/* While 65534 is taken, Windows refuses the call that comes to it: neither a listener nor a connection may show that. */
static int next_port(void) {
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  int len = sizeof a;
  SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
  int port = !bind(s, (struct sockaddr *)&a, len) && !getsockname(s, (struct sockaddr *)&a, &len) ? ntohs(a.sin_port) : 0;
  closesocket(s);
  return port;
}
static void test_last_port(void) {
  int64_t io = io_open(4), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int32_t to = pion_aio_port(io, l);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(65534), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  SOCKET held = socket(AF_INET, SOCK_STREAM, 0);
  if (bind(held, (struct sockaddr *)&a, sizeof a)) { /* somebody else has it, or Windows itself: the counter still goes round */
    int e = WSAGetLastError();
    CHECK(e == WSAEADDRINUSE || e == WSAEACCES);
  }
  for (int connects = 0; connects < 2; connects++) {
    int port = 0;
    for (int i = 0; port < 65000 || port > 65500; i++) { CHECK(i < 100000); port = next_port(); }
    for (int i = 65535 - port + 8; i > 0; i--) {
      int64_t h = connects ? pion_aio_connect(io, "127.0.0.1", 9, to, 5000) : pion_aio_listen(io, "127.0.0.1", 9, 0);
      IS_OPEN(h);
      if (connects) {
        int64_t s = pion_aio_accept(io, l, 5000);
        CHECK(s > 0);
        pion_aio_close(io, s);
      }
      pion_aio_close(io, h);
    }
    CHECK(next_port() < port); /* Windows began anew */
  }
  closesocket(held);
  IS(pion_aio_shutdown(io), 0);
}
/* A connection from this port to the listener that has just ended: Windows keeps it for two minutes. 0: somebody has the port. */
static int just_ended(int port, SOCKET l) {
  struct sockaddr_in to, from = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  int len = sizeof to;
  char c;
  SOCKET a = socket(AF_INET, SOCK_STREAM, 0);
  IS(getsockname(l, (struct sockaddr *)&to, &len), 0);
  int is_there = !bind(a, (struct sockaddr *)&from, sizeof from);
  if (is_there && !connect(a, (struct sockaddr *)&to, len)) {
    SOCKET b = accept(l, NULL, NULL);
    CHECK(!shutdown(a, SD_SEND) && !recv(b, &c, 1, 0) && !shutdown(b, SD_SEND) && !recv(a, &c, 1, 0));
    closesocket(b);
  } else if (is_there) IS(WSAGetLastError(), WSAEADDRINUSE); /* that very one is there from before */
  closesocket(a);
  return is_there;
}
/* No socket has 65534, but such a connection, and another one the first port. Windows gives that one to the connect that comes to
 * 65534, and refuses it then: no way to connect may show that. */
static int64_t connect_by(int64_t io, int32_t port) { return pion_aio_connect(io, "127.0.0.1", 9, port, 5000); }
static int64_t connect_by_batch(int64_t io, int32_t port) {
  int64_t b = pion_aio_batch_open(io, 1, 64);
  CHECK(pion_aio_batch_connect(b, "127.0.0.1", 9, port, 0) > 0);
  int64_t h = one(b).made;
  pion_aio_batch_close(b);
  return h;
}
#ifdef FIBERS
static void connects(fjob *j) { j->got = connect_by(j->io, (int32_t)j->a); }
static int64_t connect_in_task(int64_t io, int32_t port) {
  fjob j = {.f = connects, .io = io, .a = port};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_group_exit();
  return j.got;
}
#endif
static void test_first_port(int64_t (*connect_it)(int64_t, int32_t)) {
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  int len = sizeof a, first = 49152, before = pion_aio_test_ports_refused();
  SOCKET l = socket(AF_INET, SOCK_STREAM, 0);
  CHECK(!bind(l, (struct sockaddr *)&a, len) && !listen(l, 16) && !getsockname(l, (struct sockaddr *)&a, &len));
  int64_t io = io_open(4);
  while (!just_ended(first, l)) first++;
  CHECK(just_ended(65534, l));
  /* Each connect takes a port, so one of these comes to 65534, whichever ports before that Windows passes by: the tests before this leave some 1,400
   * connections that just ended. When somebody else is the one that comes to it, they go round once more. */
  for (int round = 1; pion_aio_test_ports_refused() == before; round++) {
    SAY_WHY(round % 8 == 0, "went past 65534 %d times, but was never refused\n", round - 1);
    int port = 0;
    for (int i = 0; port < 65400; i++) { CHECK(i < 100000); port = next_port(); }
    for (int i = 65535 - port; i > 0 && pion_aio_test_ports_refused() == before; i--) {
      int64_t h = connect_it(io, ntohs(a.sin_port));
      CHECK(h > 0);
      closesocket(accept(l, NULL, NULL));
      pion_aio_close(io, h);
    }
  }
  closesocket(l);
  IS(pion_aio_shutdown(io), 0);
}
static void test_last_ports(void) {
  RUN(test_last_port());
  RUN(test_first_port(connect_by));
  RUN(test_first_port(connect_by_batch));
#ifdef FIBERS
  g_mode = PION_AIO_FIBERS;
  RUN(test_first_port(connect_in_task));
#endif
}
#endif

/* Skipping slots must drop freed slots below `to` while keeping those at or above `to`, even once `g_used == SLOTS`. */
static void test_skip_slots_keeps_free(void) {
  pion_aio_test_skip_slots((1 << 20) - 16);
  int64_t io = pion_aio_fake_open(NULL, 0, 1);
  CHECK(io > 0);
  CHECK((io & ((1 << 20) - 1)) >= (1 << 20) - 16);
  IS(pion_aio_shutdown(io), 0);
  pion_aio_test_skip_slots((1 << 20) - 8);
  io = pion_aio_fake_open(NULL, 0, 1);
  CHECK(io > 0);
  CHECK((io & ((1 << 20) - 1)) >= (1 << 20) - 8);
  int n = 0;
  int64_t c;
  while ((c = pion_aio_fake_conn(io, -1)) > 0) {
    CHECK((c & ((1 << 20) - 1)) >= (1 << 20) - 8);
    n++;
  }
  IS(c, -ENFILE);
  CHECK(n >= 1 && n <= 7);
  const int32_t order[] = {2, 0, 1};
  IS(pion_aio_fake_open(order, 3, 10), -ENFILE); /* and the list that it took of this is given back once */
  IS(pion_aio_shutdown(io), 0); /* freed slots remain on `g_free`, while `g_used == SLOTS` */
  pion_aio_test_skip_slots(65530);
  io = pion_aio_fake_open(NULL, 0, 1);
  CHECK(io > 0);
  CHECK((io & ((1 << 20) - 1)) >= 65530);
  IS(pion_aio_shutdown(io), 0);
}

static void test_fakes(void) {
  RUN(test_fake());
  for (unsigned k = 0; k < TIMES(20, 5); k++) RUN(test_fake_random((unsigned)seed_or(1) + k));
  g_name = "fake";
  RUN(test_fake_parked());
  RUN(test_handles());
  RUN(test_slot_used_up());
  RUN(test_fake_owned());
  RUN(test_fake_names());
  {
    int64_t fio = pion_aio_fake_open(NULL, 0, 8);
    CHECK(fio > 0);
    RUN(test_batch_waker(fio));
    IS(pion_aio_shutdown(fio), 0);
    RUN(test_batch_waker_shutdown(pion_aio_fake_open(NULL, 0, 4)));
    RUN(test_shut_batch(pion_aio_fake_open(NULL, 0, 4)));
  }
  printf("fake ok\n");
}
#ifdef __linux__
/* Kernels that know less or answer otherwise, and rings that fail. */
static void test_kernels(void) {
  RUN(test_kernel_answers());
  RUN(test_cancel_behind());
  RUN(test_cancel_again());
  RUN(test_ring_fails_once());
  test_old_kernel();
  test_far(5);
  test_far(9);
  RUN(test_lost_ring());
  RUN(test_lost_parked());
}
#endif

/* What needs nothing of the others, by the line where it stands. Programs that run side by side share them over an empty
 * directory (`aio_parts` in `scripts/c-suite.sh`, `aio-1` in `scripts/ci-windows.sh`): whoever makes a section's file there
 * runs it. */
static const char *g_shared;
static int is_mine(int section) {
  char path[512];
  if (!g_shared) return 1;
  snprintf(path, sizeof path, "%s/%d", g_shared, section);
#ifdef _WIN32
  HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
  int made = f != INVALID_HANDLE_VALUE;
  CHECK(made ? CloseHandle(f) : GetLastError() == ERROR_FILE_EXISTS || GetLastError() == ERROR_SHARING_VIOLATION);
#else
  int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600), made = fd >= 0;
  CHECK(made ? !close(fd) : errno == EEXIST); /* never left out without a word */
#endif
  return made;
}
/* What cannot be opened says why, and nothing else does. */
static void test_why_not(void) {
  char why[200];
  for (int32_t mode = PION_AIO_AUTO; mode <= PION_AIO_FIBERS; mode++) {
    int32_t n = pion_aio_why_not(mode, why, sizeof why);
    int64_t io = pion_aio_open(mode, 1);
    if (getenv("SHOW")) fprintf(stderr, "backend %d is %lld, \"%.*s\"\n", mode, (long long)io, n, why);
    CHECK(io > 0 ? !n : n > 20);
    if (io > 0) IS(pion_aio_shutdown(io), 0);
  }
  IS(pion_aio_why_not(PION_AIO_FAKE, why, 5), 5); /* no more than fits */
}
/* ---- What PION_AIO_TASKS says ---- */
static void say_tasks(const char *is) { /* NULL: nothing is there */
#ifdef _WIN32
  CHECK(SetEnvironmentVariableA("PION_AIO_TASKS", is) || GetLastError() == ERROR_ENVVAR_NOT_FOUND);
#else
  CHECK(!(is ? setenv("PION_AIO_TASKS", is, 1) : unsetenv("PION_AIO_TASKS")));
#endif
}
static void where_run(void *p) { *(int64_t *)p = this_thread(); }
/* What an `Io` is that was asked for so, what it says of that, and where its tasks are. */
static void gives(int32_t asked, int32_t mode, const char *why) {
  char p[300];
  int64_t at = 0, io = pion_aio_open(asked, 4);
  CHECK(io > 0);
  p[pion_aio_reason(io, p, sizeof p - 1)] = 0;
  if (pion_aio_backend(io) != mode || strcmp(p, why)) {
    fprintf(stderr, "[%s] backend %d is %d, \"%s\", not %d, \"%s\"\n", g_name, asked, pion_aio_backend(io), p, mode, why);
    test_failed();
  }
  if (mode != PION_AIO_SINGLE) { /* which has no tasks */
    IS(pion_aio_group_enter(io), 0);
    CHECK(pion_aio_task_start(io, (void *)(uintptr_t)where_run, &at, NULL, 0) > 0);
    pion_aio_group_exit();
    IS(at == this_thread(), mode == PION_AIO_FIBERS && asked != PION_AIO_AUTO); /* `Fibers` by name runs them right here. Where `Auto` took that, whoever opens the group only waits (`strict`) */
  }
  IS(pion_aio_shutdown(io), 0);
}
/* `Auto` goes by it and says in `Io::info` what came of it; when that is not what it says, once in a process on stderr too. It opens
 * all the same, and who asks for one by its name gets that. */
static void test_tasks_said(void) {
  static char big[3000];
  memset(big, 'x', sizeof big - 1);
  static const struct { const char *is, *shown; } wrong[] = {
      {"Fibers", "Fibers"},
      {"fibers ", "fibers "},
      {"1", "1"},
      {"threads\n\x1b[2J\xc3\xa9", "threads??[2J??"},
      {"012345678901234567890123456789012345678", "012345678901234567890123456789012345678"},
      {"0123456789012345678901234567890123456789", "012345678901234567890123456789012345..."},
#ifdef _WIN32
      {big, "..."},
#else
      {big, "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx..."},
#endif
  };
  char no[100] = "", lacks[200], why[400], first[500], line[500];
  int32_t threads = PION_AIO_KQUEUE;
  const char *name = "Kqueue";
#ifdef __linux__
  no[pion_aio_why_not(PION_AIO_URING, no, sizeof no - 1)] = 0; /* why there is no ring */
#ifdef FIBERS
  int can_take = !*no && pion_aio_test_can_take();
#endif
  threads = *no ? PION_AIO_EPOLL : PION_AIO_URING;
  name = *no ? "Epoll" : "Uring";
#elif defined(_WIN32)
  threads = PION_AIO_IOCP;
  name = "Iocp";
#endif
  const char *and = *no ? "; " : "", *since = *no ? "epoll, since " : "";
  lacks[pion_aio_why_not(PION_AIO_FIBERS, lacks, sizeof lacks - 1)] = 0;
  FILE *out = tmpfile();
  CHECK(out);
  pion_aio_test_log = out;
  pion_aio_test_unmet_unsaid(); /* this may run here a second time */
  for (int i = 0; i < 2; i++) {
    say_tasks(i ? "" : NULL);
#if (defined(__linux__) || defined(__APPLE__)) && defined(FIBERS)
    if (!*lacks) {
#ifdef __linux__
      if (*no) snprintf(why, sizeof why, "epoll, since %s", no);
      else if (!can_take) snprintf(why, sizeof why, "epoll, since io_uring cannot hand its ring over");
      else why[0] = 0;
#else
      why[0] = 0;
#endif
      gives(PION_AIO_AUTO, PION_AIO_FIBERS, why);
    } else {
      snprintf(why, sizeof why, "%s%s%s", lacks, and, no);
      gives(PION_AIO_AUTO, threads, why);
    }
#else
    gives(PION_AIO_AUTO, threads, no);
#endif
  }
#if (defined(__linux__) || defined(__APPLE__)) && defined(FIBERS)
  /* Unset fallback (when Fibers or takeover is unavailable) records the reason in `info()` silently without stderr noise. */
  if (!*lacks) {
    say_tasks(NULL);
    pion_aio_test_no_fibers(1);
    snprintf(why, sizeof why, "a test has it so%s%s", and, no);
    gives(PION_AIO_AUTO, threads, why);
    pion_aio_test_no_fibers(0);
    pion_aio_test_takes(-1);
    gives(PION_AIO_AUTO, threads, why);
    pion_aio_test_takes(1);
  }
#endif
  IS(ftell(out), 0); /* unset/default never writes an unmet warning to stderr */
  say_tasks("threads");
  snprintf(why, sizeof why, "PION_AIO_TASKS=threads%s%s", and, no);
  gives(PION_AIO_AUTO, threads, why);
  say_tasks("fibers");
#if defined(__linux__) && defined(FIBERS)
  if (*no) snprintf(why, sizeof why, "PION_AIO_TASKS=fibers; epoll, since %s", no);
  else if (!can_take) snprintf(why, sizeof why, "PION_AIO_TASKS=fibers; epoll, since io_uring cannot hand its ring over");
  else snprintf(why, sizeof why, "PION_AIO_TASKS=fibers");
#else
  snprintf(why, sizeof why, "PION_AIO_TASKS=fibers%s%s%s", and, since, no);
#endif
  if (!*lacks) gives(PION_AIO_AUTO, PION_AIO_FIBERS, why);
  IS(ftell(out), 0); /* it is as it says */
  for (int i = *lacks ? 0 : 1; i < 2; i++) {
    pion_aio_test_no_fibers(i);
    snprintf(why, sizeof why, "PION_AIO_TASKS=fibers, but %s%s%s", i ? "a test has it so" : lacks, and, no);
    if (!ftell(out)) snprintf(first, sizeof first, "aio: %s. So `Auto` took `%s`, where each task has a thread\n", why, name);
    gives(PION_AIO_AUTO, threads, why);
    IS(pion_aio_open(PION_AIO_FIBERS, 1), PION_AIO_E_UNSUPPORTED);
  }
  pion_aio_test_no_fibers(0);
#ifdef FIBERS
  if (!*lacks) { /* nobody could go on with what a task holds up: who asks for `Fibers` by name has them all the same */
    pion_aio_test_takes(-1);
    snprintf(why, sizeof why, "PION_AIO_TASKS=fibers, but a test has it so%s%s", and, no);
    gives(PION_AIO_AUTO, threads, why);
    snprintf(why, sizeof why, "%s%s", since, no);
    gives(PION_AIO_FIBERS, PION_AIO_FIBERS, why);
    pion_aio_test_takes(1);
  }
#endif
  for (size_t i = 0; i < sizeof wrong / sizeof *wrong; i++) {
    say_tasks(wrong[i].is);
    snprintf(why, sizeof why, "PION_AIO_TASKS is \"%s\", neither `fibers` nor `threads`%s%s", wrong[i].shown, and, no);
    gives(PION_AIO_AUTO, threads, why);
  }
  snprintf(why, sizeof why, "%s%s", since, no);
  for (int i = 0; i < 3; i++) {
    say_tasks(i ? i == 1 ? "threads" : "wrong" : "fibers");
    for (int32_t mode = PION_AIO_AUTO + 1; mode <= PION_AIO_FIBERS; mode++)
      if (!pion_aio_why_not(mode, line, sizeof line)) gives(mode, mode, mode == PION_AIO_FIBERS ? why : "");
  }
  say_tasks(NULL);
  pion_aio_test_log = NULL;
  rewind(out);
  CHECK(fgets(line, sizeof line, out) && !strcmp(line, first));
  CHECK(!fgets(line, sizeof line, out));
  fclose(out);
#ifdef FIBERS
  no_stacks(); /* the thread that gives them back is there as long as there are any: on Windows the next section would count its handle */
#endif
}
/* A program for which the processor keeps a second list of its calls (`stacks_forbidden`), as this child does from the first line on.
 * What was called before that may not return then: so nothing does, and it ends here. */
#if defined(__linux__) && defined(FIBERS) && !defined(__SANITIZE_THREAD__)
enum { NO_SUCH_LIST = 9 };
static _Noreturn __attribute__((noinline)) void listed(void) {
#ifdef __aarch64__ /* `prctl(PR_SET_SHADOW_STACK_STATUS, PR_SHADOW_STACK_ENABLE, 0, 0, 0)` */
  register long no __asm__("x0") = 75, a __asm__("x1") = 1, b __asm__("x2") = 0, c __asm__("x3") = 0, d __asm__("x4") = 0, call __asm__("x8") = 167;
  __asm__ volatile("svc 0" : "+r"(no) : "r"(a), "r"(b), "r"(c), "r"(d), "r"(call) : "memory", "cc");
#else /* `arch_prctl(ARCH_SHSTK_ENABLE, ARCH_SHSTK_SHSTK)` */
  long no;
  __asm__ volatile("syscall" : "=a"(no) : "a"(158), "D"(0x5001), "S"(1) : "rcx", "r11", "memory");
#endif
  char why[200] = "";
  if (no) _exit(NO_SUCH_LIST);
  pion_aio_why_not(PION_AIO_FIBERS, why, sizeof why - 1);
  CHECK(strstr(why, "where its calls return to"));
  test_tasks_said();
  _exit(0);
}
static void test_tasks_listed(void) {
  int how;
  pid_t child = forks();
  if (!child) {
    alarm(20);
    listed();
  }
  CHECK(waitpid(child, &how, 0) == child);
  if (WIFEXITED(how) && WEXITSTATUS(how) == NO_SUCH_LIST) puts("shadow stacks: this machine has none");
  else IS(how, 0);
}
#else
#define test_tasks_listed() ((void)0)
#endif
#ifndef _WIN32
static atomic_int g_piped;
static void piped(int sig) { (void)sig; g_piped++; }
static struct { FILE *to; atomic_int times[2]; } g_loud; /* two that say something, each until both have done so a thousand times */
static void *is_loud(void *times) {
  pion_aio_test_log = g_loud.to;
  do {
    pion_aio_test_say("\n");
    (*(atomic_int *)times)++;
  } while (g_loud.times[0] < 1000 || g_loud.times[1] < 1000);
  return NULL;
}
/* Nobody reads stderr any more: that line ends no program with a `SIGPIPE`, and leaves it all others. */
static void test_tasks_said_to_nobody(void) {
  int gone[2];
  sigset_t pipes, had, due;
  sigemptyset(&pipes);
  sigaddset(&pipes, SIGPIPE);
  CHECK(!pipe(gone) && !close(gone[0]));
  FILE *out = fdopen(gone[1], "w");
  CHECK(out && !setvbuf(out, NULL, _IONBF, 0)); /* as stderr is */
  void (*was)(int) = signal(SIGPIPE, piped);
  g_piped = 0;
  say_tasks("wrong");
  pthread_t t[2];
  g_loud.to = out;
  g_loud.times[0] = g_loud.times[1] = 0;
  for (int i = 0; i < 2; i++) CHECK(!pthread_create(&t[i], NULL, is_loud, &g_loud.times[i]));
  for (int i = 0; i < 2; i++) CHECK(!pthread_join(t[i], NULL));
  for (int i = 0; i < 3; i++) { /* the program lets them in, keeps them out, and has kept one out already */
    if (i == 1) IS(pthread_sigmask(SIG_BLOCK, &pipes, &had), 0);
    if (i == 2) IS(raise(SIGPIPE), 0);
    clearerr(out);
    pion_aio_test_log = out;
    pion_aio_test_unmet_unsaid();
    int64_t io = pion_aio_open(PION_AIO_AUTO, 1);
    CHECK(io > 0);
    IS(pion_aio_shutdown(io), 0);
    pion_aio_test_log = NULL;
    CHECK(ferror(out)); /* it was said */
    IS(sigpending(&due), 0);
    IS(sigismember(&due, SIGPIPE), i == 2);
    IS(g_piped, 0);
  }
  say_tasks(NULL);
  IS(pthread_sigmask(SIG_SETMASK, &had, NULL), 0);
  for (int i = 0; i < 500 && g_piped < 1; i++) nap(10);
  IS(g_piped, 1);
  IS(write(gone[1], "", 1), -1); /* what the program itself writes there is as before */
  for (int i = 0; i < 500 && g_piped < 2; i++) nap(10);
  IS(g_piped, 2);
  CHECK(signal(SIGPIPE, was) == piped);
  fclose(out);
}
#else
#define test_tasks_said_to_nobody() ((void)0) /* it has no such signal */
#endif
#ifdef FIBERS
#include "pion_aio_held_test.h"
#ifdef __linux__
#include "pion_aio_known_test.h"
#endif
#endif
/* PION_AIO_ONLY=fibers (or comma-separated names), for whoever works on them: only the named sections. */
static int is_asked(const char *name) {
  const char *only = getenv("PION_AIO_ONLY");
  if (!only) return 1;
  size_t n = strlen(name);
  for (const char *p = only; *p;) {
    const char *c = strchr(p, ',');
    size_t len = c ? (size_t)(c - p) : strlen(p);
    if (len == n && !memcmp(p, name, n)) return 1;
    p = c ? c + 1 : p + len;
  }
  return 0;
}
#define SECTION(mode, name, what) do { if (is_asked(name) && is_mine(__LINE__)) { g_mode = mode; g_name = name; what; } } while (0)
/* `Fibers` as where the kernel gives no io_uring. */
/* The tests of several cores hold threads up, and count on what is there to stay there. Those that list the tasks count on it, too: a task whose thread was held
 * up waits without the others, and is listed as one that runs. */
#define where_it_is(what) do { pion_aio_test_takes(getenv("TAKES") != NULL); what; pion_aio_test_takes(1); } while (0)
#define without_ring(what) do { pion_aio_test_refuse_uring(g_ringless = 1); g_again = io > 0; what; g_again = 0; pion_aio_test_refuse_uring(g_ringless = 0); } while (0)

static int no_test(void) {
  const char *part = getenv("PION_AIO_TEST");
  if (part) fprintf(stderr, "no test has %s in its call here\n", part);
  else fprintf(stderr, "no test in this section\n");
  return 1;
}
int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, BUFSIZ);
#ifdef _WIN32
  SetUnhandledExceptionFilter(says_where);
  leave_out_ws2();
#endif
#if defined(__APPLE__) && !defined(__SANITIZE_THREAD__)
  struct sigaction tells = {.sa_sigaction = says_where, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER};
  CHECK(!sigaction(SIGALRM, &tells, NULL));
#ifndef __SANITIZE_ADDRESS__ /* that says it by itself */
  CHECK(!sigaction(SIGSEGV, &tells, NULL));
#endif
#endif
#ifndef _WIN32
  CHECK(!pthread_atfork(amid_fork, is_parent, is_child)); /* before the library does that: so the first one comes behind it, and the last one in front of it */
#endif
  pthread_t watcher;
  CHECK(!pthread_create(&watcher, NULL, watch_over, NULL));
  pion_aio_test_beside(0); /* before any test counts what is open */
#ifdef _WIN32
#if defined(FIBERS) && !defined(__SANITIZE_ADDRESS__)
  if (argc > 1 && !strncmp(argv[1], TOLD_OF_IT, sizeof TOLD_OF_IT - 1)) {
    g_mode = PION_AIO_FIBERS;
    told_of_it(argv[1][sizeof TOLD_OF_IT - 1] == '1');
    return 0; /* nobody told */
  }
#endif
  if (argc > 1 && !strcmp(argv[1], "last_port")) { /* needs the ports of the machine for itself: PION_SKIP_LAST_PORT leaves it out below */
    SECTION(PION_AIO_IOCP, "last port", ALWAYS(test_last_ports()));
    printf("last port ok\n");
    return 0;
  }
#endif
#ifdef __linux__
  if (argc == 2 && !strcmp(argv[1], "--areas")) {
#ifdef FIBERS
    g_name = "stack areas";
    g_mode = PION_AIO_FIBERS;
    ALWAYS(test_areas());
    if (!g_ran) return no_test();
#endif
    return 0;
  }
#endif
  if (argc > 1) g_shared = argv[1];
#if !defined(_WIN32) && defined(FIBERS)
  SECTION(PION_AIO_FIBERS, "no Io yet", RUN(test_fork_without_io())); /* before anything opens one */
#endif
#if defined(__linux__) && defined(FIBERS)
  SECTION(PION_AIO_FIBERS, "guards", RUN(test_fiber_guards(0))); /* before schedulers keep stacks */
#endif
  if (!LINUX_HAS_IT) SECTION(PION_AIO_FAKE, "fake", RUN(test_why_not()); RUN(test_tasks_said()); RUN(test_tasks_listed()); RUN(test_tasks_said_to_nobody()); test_fakes());
  pion_aio_test_skip_slots(65530); /* all that follows has handles on both sides of where the tables grow */
#ifndef _WIN32
  snprintf(g_path, sizeof g_path, "/tmp/pion_aio_test_XXXXXX");
  int tmp = mkstemp(g_path);
  CHECK(tmp >= 0 && !close(tmp));
#endif
#ifdef __linux__
  g_name = "uring";
  int64_t io = pion_aio_open(PION_AIO_URING, 1);
  CHECK(io > 0 || !getenv("PION_AIO_REQUIRE_URING"));
  if (io > 0) pion_aio_shutdown(io);
  else printf("uring skipped: %s\n", strerror((int)-io));
#ifdef FIBERS
  /* First the tests of what a `fork` does, here and on macOS: each takes the longer the more the program has touched by then. */
  if (io > 0) {
    SECTION(PION_AIO_FIBERS, "fork", test_forks());
    SECTION(PION_AIO_FIBERS, "fork", test_forked());
    SECTION(PION_AIO_URING, "fork", test_forked());
    SECTION(PION_AIO_FIBERS, "tasks", where_it_is(ALWAYS(test_tasks_all())));
  }
  SECTION(PION_AIO_FIBERS, "fork on epoll", without_ring(test_forks()));
  SECTION(PION_AIO_FIBERS, "fork on epoll", without_ring(test_forked()));
#if !defined(__SANITIZE_THREAD__)
  SECTION(PION_AIO_EPOLL, "fork on epoll", without_ring(RUN(test_set_fork())));
#endif
  SECTION(PION_AIO_EPOLL, "fork", test_forked());
  SECTION(PION_AIO_THREADS, "fork", test_forked());
  SECTION(PION_AIO_SINGLE, "fork", test_forked());
  SECTION(PION_AIO_FIBERS, "tasks on epoll", without_ring(where_it_is(ALWAYS(test_tasks_all()))));
#endif
  SECTION(PION_AIO_EPOLL, "fallback", RUN(test_fallback(io > 0)));
  if (!TSAN) SECTION(PION_AIO_AUTO, "no memory", g_cores = 2; RUN(test_memory(PION_AIO_AUTO)); g_cores = 1; RUN(test_memory_ends()));
  if (!TSAN && io > 0) SECTION(PION_AIO_URING, "no memory", RUN(test_memory(PION_AIO_URING)));
  if (!TSAN) SECTION(PION_AIO_EPOLL, "no memory", RUN(test_memory(PION_AIO_EPOLL)));
#ifdef FIBERS
  if (!TSAN) SECTION(PION_AIO_FIBERS, "no memory", RUN(test_memory(PION_AIO_FIBERS)));
  SECTION(PION_AIO_AUTO, "no memory", RUN(test_memory_batch(PION_AIO_AUTO)); RUN(test_batch_untold(PION_AIO_AUTO)));
  SECTION(PION_AIO_FIBERS, "no memory", RUN(test_batch_untold(PION_AIO_FIBERS)); without_ring(RUN(test_memory_batch(PION_AIO_FIBERS)); RUN(test_batch_untold(PION_AIO_FIBERS))));
  if (!TSAN) SECTION(PION_AIO_FIBERS, "names", RUN(test_names_known()); RUN(test_names_in_vain()); RUN(test_names_elsewhere()); for (int i = 0; i < 2; i++) RUN(test_names_held_up(i)); RUN(test_names_bound()); RUN(test_names_too_late()); RUN(test_names_served()));
#endif
  if (io > 0) {
#ifdef FIBERS
    SECTION(PION_AIO_FIBERS, "held", test_held_ring());
    if (since_linux(6, 1)) {
      SECTION(PION_AIO_FIBERS, "held on a ring", test_held_1());
      SECTION(PION_AIO_FIBERS, "held on a ring", test_held_2());
      SECTION(PION_AIO_FIBERS, "held on a ring", test_held_3());
      SECTION(PION_AIO_FIBERS, "held on a ring", test_held_4());
      SECTION(PION_AIO_FIBERS, "held on a ring", test_held_5());
      SECTION(PION_AIO_FIBERS, "held on a ring", test_held_6());
      SECTION(PION_AIO_FIBERS, "held on a ring", test_held_7());
    }
    SECTION(PION_AIO_URING, "channels", test_chan_alone());
    SECTION(PION_AIO_URING, "fibers", ALWAYS(test_fibers()));
    SECTION(PION_AIO_URING, "2 cores", where_it_is(ALWAYS(test_cores(2))));
    SECTION(PION_AIO_URING, "4 cores", where_it_is(ALWAYS(test_cores(4))));
    SECTION(PION_AIO_FIBERS, "fibers", test_backend());
    SECTION(PION_AIO_FIBERS, "rings", test_rings());
    SECTION(PION_AIO_URING, "old fibers", RUN(test_cores_usable()); ALWAYS(test_fibers_old()));
#endif
    SECTION(PION_AIO_URING, "uring", test_backend());
    SECTION(PION_AIO_URING, "uring", test_kernels());
  }
#ifdef FIBERS
  SECTION(PION_AIO_EPOLL, "fibers on epoll", without_ring(ALWAYS(test_fibers())));
  SECTION(PION_AIO_EPOLL, "2 cores on epoll", without_ring(where_it_is(ALWAYS(test_cores(2)))));
  SECTION(PION_AIO_EPOLL, "4 cores on epoll", without_ring(where_it_is(ALWAYS(test_cores(4)))));
  SECTION(PION_AIO_FIBERS, "fibers on epoll", without_ring(RUN(test_why_not()); RUN(test_tasks_said()); test_backend()));
  SECTION(PION_AIO_EPOLL, "old fibers on epoll", without_ring(ALWAYS(test_fibers_old())));
  SECTION(PION_AIO_EPOLL, "epoll", RUN(test_bell_full()));
  SECTION(PION_AIO_FIBERS, "held on epoll", without_ring(test_held_1()));
  SECTION(PION_AIO_FIBERS, "held on epoll", without_ring(test_held_2()));
  SECTION(PION_AIO_FIBERS, "held on epoll", without_ring(test_held_3()));
  SECTION(PION_AIO_FIBERS, "held on epoll", without_ring(test_held_4()));
  SECTION(PION_AIO_FIBERS, "held on epoll", without_ring(test_held_5()));
  SECTION(PION_AIO_FIBERS, "held on epoll", without_ring(test_held_6()));
  SECTION(PION_AIO_FIBERS, "held on epoll", without_ring(test_held_7()));
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__) /* it shows that all of these end with threads, too */
  SECTION(PION_AIO_THREADS, "held by threads", test_held_1());
#endif
#endif
  SECTION(PION_AIO_EPOLL, "epoll", test_backend());
#elif defined(_WIN32)
  g_name = "iocp";
  char dir[200];
  CHECK(GetTempPathA(sizeof dir, dir) > 0);
  CHECK(GetTempFileNameA(dir, "aio", 0, g_path) > 0);
  IS(pion_aio_open(PION_AIO_URING, 1), PION_AIO_E_UNSUPPORTED);
  ALWAYS(test_system_opens(PION_AIO_IOCP));
#ifdef FIBERS
  /* Split heavy sections and run longest first so parallel `is_mine` workers finish close together. */
  SECTION(PION_AIO_IOCP, "2 cores", RUN(test_cores_usable()); BY_AFD(where_it_is(ALWAYS(test_cores_part(2, 2))))); /* all but these hear of a socket by itself, where the system can */
  SECTION(PION_AIO_IOCP, "2 cores", BY_AFD(where_it_is(ALWAYS(test_cores_part(2, 1)))));
  SECTION(PION_AIO_IOCP, "2 cores", BY_AFD(where_it_is(ALWAYS(test_cores_part(2, 0)))));
  SECTION(PION_AIO_IOCP, "4 cores", where_it_is(ALWAYS(test_cores_part(4, 2))));
  SECTION(PION_AIO_IOCP, "4 cores", where_it_is(ALWAYS(test_cores_part(4, 1))));
  SECTION(PION_AIO_IOCP, "fibers", ALWAYS(test_fibers_part(2)));
  SECTION(PION_AIO_IOCP, "fibers", ALWAYS(test_fibers_part(3)));
  SECTION(PION_AIO_IOCP, "fibers", ALWAYS(test_fibers_part(1)));
  SECTION(PION_AIO_IOCP, "fibers", ALWAYS(test_fibers_part(0)));
  SECTION(PION_AIO_FIBERS, "held", test_held_1());
  SECTION(PION_AIO_FIBERS, "held", test_held_4());
  SECTION(PION_AIO_FIBERS, "held", test_held_3());
  SECTION(PION_AIO_FIBERS, "held", test_held_7());
  SECTION(PION_AIO_FIBERS, "held", test_held_6());
  SECTION(PION_AIO_FIBERS, "tasks", where_it_is(ALWAYS(test_tasks_all())));
  SECTION(PION_AIO_FIBERS, "held", test_held_5());
  SECTION(PION_AIO_FIBERS, "held", test_held_2());
  SECTION(PION_AIO_FIBERS, "fibers", test_backend());
  SECTION(PION_AIO_IOCP, "channels", test_chan_alone());
  SECTION(PION_AIO_FIBERS, "no memory", g_cores = 2; RUN(test_memory(PION_AIO_FIBERS)); g_cores = 1);
#endif
  SECTION(PION_AIO_IOCP, "no memory", RUN(test_memory(PION_AIO_IOCP)));
  SECTION(PION_AIO_IOCP, "iocp", test_backend());
  SECTION(PION_AIO_IOCP, "aborted", RUN(test_aborted_late()); RUN(test_port_for_all()));
  SECTION(PION_AIO_IOCP, "lost port", RUN(test_lost_port()));
  if (!getenv("PION_SKIP_LAST_PORT")) SECTION(PION_AIO_IOCP, "last port", ALWAYS(test_last_ports()));
#else
  g_name = "kqueue";
  IS(linux_error(11), 35); /* EDEADLK, which Linux numbers like EAGAIN here */
  IS(linux_error(35), 11);
  IS(linux_error(34), 34);
  IS(pion_aio_open(PION_AIO_EPOLL, 1), PION_AIO_E_UNSUPPORTED);
  int64_t io = pion_aio_open(PION_AIO_AUTO, 1);
  CHECK(io > 0);
#ifdef FIBERS
  IS(pion_aio_backend(io), PION_AIO_FIBERS);
#else
  IS(pion_aio_backend(io), PION_AIO_KQUEUE);
#endif
  IS(pion_aio_shutdown(io), 0);
  ALWAYS(test_system_opens(PION_AIO_KQUEUE));
  if (!TSAN) SECTION(PION_AIO_AUTO, "no memory", g_cores = 2; RUN(test_memory(PION_AIO_AUTO)); g_cores = 1; RUN(test_memory_ends()));
  if (!TSAN) SECTION(PION_AIO_KQUEUE, "no memory", RUN(test_memory(PION_AIO_KQUEUE)));
#ifdef FIBERS
  if (!TSAN) SECTION(PION_AIO_FIBERS, "no memory", RUN(test_memory(PION_AIO_FIBERS)));
  SECTION(PION_AIO_AUTO, "no memory", RUN(test_memory_batch(PION_AIO_AUTO)); RUN(test_batch_untold(PION_AIO_AUTO)));
  SECTION(PION_AIO_FIBERS, "no memory", RUN(test_memory_batch(PION_AIO_FIBERS)); RUN(test_batch_untold(PION_AIO_FIBERS)));
  SECTION(PION_AIO_FIBERS, "fork", test_forks());
  SECTION(PION_AIO_FIBERS, "fork", test_forked());
  SECTION(PION_AIO_KQUEUE, "fork", test_forked());
  if (!LINUX_HAS_IT) SECTION(PION_AIO_THREADS, "fork", test_forked());
  if (!LINUX_HAS_IT) SECTION(PION_AIO_SINGLE, "fork", test_forked());
  SECTION(PION_AIO_FIBERS, "tasks", where_it_is(ALWAYS(test_tasks_all())));
  SECTION(PION_AIO_KQUEUE, "channels", g_in_words = pion_aio_test_words(1); test_chan_alone());
  SECTION(PION_AIO_KQUEUE, "channels in beds", test_chan_in_beds());
  SECTION(PION_AIO_KQUEUE, "fibers", ALWAYS(test_fibers()));
  SECTION(PION_AIO_KQUEUE, "2 cores", where_it_is(ALWAYS(test_cores(2))));
  SECTION(PION_AIO_KQUEUE, "4 cores", where_it_is(ALWAYS(test_cores(4))));
  SECTION(PION_AIO_FIBERS, "fibers", test_backend());
  SECTION(PION_AIO_FIBERS, "held", test_held_1());
  SECTION(PION_AIO_FIBERS, "held", test_held_2());
  SECTION(PION_AIO_FIBERS, "held", test_held_3());
  SECTION(PION_AIO_FIBERS, "held", test_held_4());
  SECTION(PION_AIO_FIBERS, "held", test_held_5());
  if (!LINUX_HAS_IT) SECTION(PION_AIO_FIBERS, "held", test_held_6());
  if (!LINUX_HAS_IT) SECTION(PION_AIO_FIBERS, "held", test_held_7());
#endif
  SECTION(PION_AIO_KQUEUE, "kqueue", test_backend());
#endif
  if (!LINUX_HAS_IT) SECTION(PION_AIO_THREADS, "threads", test_backend());
  if (!LINUX_HAS_IT) SECTION(PION_AIO_THREADS, "pool", ALWAYS(test_pool()));
  if (!LINUX_HAS_IT) SECTION(PION_AIO_SINGLE, "single", test_backend());
#ifdef __linux__
  if (!TSAN) SECTION(PION_AIO_EPOLL, "table", RUN(test_table()));
#endif
#ifdef FIBERS
#ifdef __linux__
  SECTION(PION_AIO_FIBERS, "taken slots on epoll", without_ring(RUN(test_fiber_slots_taken())));
  if (io > 0)
#endif
    if (!LINUX_HAS_IT) SECTION(PION_AIO_FIBERS, "taken slots", RUN(test_fiber_slots_taken()));
#endif
  if (!LINUX_HAS_IT) SECTION(PION_AIO_FAKE, "skip slots", RUN(test_skip_slots_keeps_free())); /* these last ones leave hardly any */
#ifdef FIBERS
#ifdef __linux__
  SECTION(PION_AIO_FIBERS, "task slots on epoll", without_ring(RUN(test_fiber_slots())));
  if (io > 0)
#endif
    SECTION(PION_AIO_FIBERS, "task slots", RUN(test_fiber_slots()));
#endif
  remove(g_path);
  if (!g_ran) return no_test();
  printf("aio: all tests passed\n");
  return 0;
}
