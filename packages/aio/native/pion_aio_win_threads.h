/* What the tasks (`Fibers`) and the tests use of POSIX' threads, made of what Windows itself has. Behind `pion_aio_win.h`.
 * MinGW's own library opens an event for a lock when two threads first meet there and never closes it. Only what is used is
 * here, and only as it is used: a lock is taken and left by the same thread, an attribute is a size or that nobody joins. */
#ifndef PION_AIO_WIN_THREADS_H
#define PION_AIO_WIN_THREADS_H
#include <malloc.h>
#include <stdlib.h>

typedef SRWLOCK pthread_mutex_t;
typedef CONDITION_VARIABLE pthread_cond_t;
typedef INIT_ONCE pthread_once_t;
typedef struct { unsigned stack, detached, first; } pthread_attr_t; /* `first`: see `runs_first` */
typedef struct win_thread { HANDLE h; void *(*f)(void *), *p, *got; int detached; } *pthread_t;
#define PTHREAD_MUTEX_INITIALIZER SRWLOCK_INIT
#define PTHREAD_COND_INITIALIZER CONDITION_VARIABLE_INIT
#define PTHREAD_ONCE_INIT INIT_ONCE_STATIC_INIT
#define PTHREAD_CREATE_DETACHED 1
static inline int pthread_mutex_init(pthread_mutex_t *m, const void *none) { (void)none; InitializeSRWLock(m); return 0; }
static inline int pthread_mutex_destroy(pthread_mutex_t *m) { (void)m; return 0; }
static inline int pthread_mutex_lock(pthread_mutex_t *m) { AcquireSRWLockExclusive(m); return 0; }
static inline int pthread_mutex_trylock(pthread_mutex_t *m) { return !TryAcquireSRWLockExclusive(m); }
static inline int pthread_mutex_unlock(pthread_mutex_t *m) { ReleaseSRWLockExclusive(m); return 0; }
static inline int pthread_cond_init(pthread_cond_t *c, const void *none) { (void)none; InitializeConditionVariable(c); return 0; }
static inline int pthread_cond_destroy(pthread_cond_t *c) { (void)c; return 0; }
static inline int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) { SleepConditionVariableSRW(c, m, INFINITE, 0); return 0; }
static inline int pthread_cond_signal(pthread_cond_t *c) { WakeConditionVariable(c); return 0; }
static inline int pthread_cond_broadcast(pthread_cond_t *c) { WakeAllConditionVariable(c); return 0; }

static BOOL CALLBACK win_once(PINIT_ONCE once, void *f, void **none) {
  (void)once, (void)none;
  ((void (*)(void))(uintptr_t)f)();
  return TRUE;
}
static inline int pthread_once(pthread_once_t *once, void (*f)(void)) {
  InitOnceExecuteOnce(once, win_once, (void *)(uintptr_t)f, NULL);
  return 0;
}

/* Whoever goes on with the tasks of others, or looks whether somebody has to, goes before all that compute until that is done. A thread that a clock woke, or a
 * new one, else stands behind each of those for as long as Windows lets one of them compute at a time. With eight of them on four processors (Windows Server
 * 2025) whoever was called for the tasks of a held thread did not get to run for seconds. */
static inline void runs_first(HANDLE thread, int yes) { SetThreadPriority(thread, yes ? THREAD_PRIORITY_TIME_CRITICAL : THREAD_PRIORITY_NORMAL); }
static inline int pthread_attr_init(pthread_attr_t *a) { *a = (pthread_attr_t){0}; return 0; }
static inline int pthread_attr_destroy(pthread_attr_t *a) { (void)a; return 0; }
static inline int pthread_attr_setstacksize(pthread_attr_t *a, size_t n) { a->stack = (unsigned)n; return 0; }
static inline int pthread_attr_setdetachstate(pthread_attr_t *a, int detached) { a->detached = (unsigned)detached; return 0; }
static _Thread_local pthread_t t_self;
static _Thread_local char t_not_made_here;
static inline pthread_t pthread_self(void) { return t_self ? t_self : (pthread_t)(void *)&t_not_made_here; }
static unsigned __stdcall win_thread_main(void *p) {
  pthread_t t = p;
  t_self = t;
  t->got = t->f(t->p);
  if (t->detached) free(t);
  return 0;
}
static __attribute__((noinline, unused)) int pthread_create(pthread_t *to, const pthread_attr_t *a, void *(*f)(void *), void *p) {
  pthread_t t = calloc(1, sizeof *t);
  if (!t) return ENOMEM;
  t->f = f;
  t->p = p;
  int alone = t->detached = a && a->detached;
  HANDLE h = (HANDLE)_beginthreadex(NULL, a ? a->stack : 0, win_thread_main, t, CREATE_SUSPENDED | STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
  if (!h) { free(t); return EAGAIN; }
  *to = t;
  t->h = h; /* before it runs: it may be over, and `t` gone, as soon as it does */
  if (a && a->first) runs_first(h, 1);
  ResumeThread(h);
  if (alone) CloseHandle(h);
  return 0;
}
static __attribute__((noinline, unused)) int pthread_join(pthread_t t, void **got) {
  if (WaitForSingleObject(t->h, INFINITE) != WAIT_OBJECT_0 || !CloseHandle(t->h)) return EINVAL;
  if (got) *got = t->got;
  free(t);
  return 0;
}
#define sched_yield() ((void)SwitchToThread())
static inline int posix_memalign(void **to, size_t at, size_t n) { return (*to = _aligned_malloc(n, at)) ? 0 : ENOMEM; }
#define memalign_free(p) _aligned_free(p) /* `free` does not know such memory */
#endif
