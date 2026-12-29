/* What `pion_aio.c` and its test need of Windows: the headers, locks, and the error numbers. */
#ifndef PION_AIO_WIN_H
#define PION_AIO_WIN_H
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>
#include <process.h>
#include <errno.h>
#include <stdint.h>

/* A program reads the same numbers everywhere, Linux's; the C runtime of Windows has others for most of these. */
#undef ENAMETOOLONG
#undef ENOTEMPTY
#undef EMSGSIZE
#undef ENETDOWN
#undef ENETUNREACH
#undef ECONNABORTED
#undef ECONNRESET
#undef ENOBUFS
#undef ENOTCONN
#undef ETIMEDOUT
#undef ECONNREFUSED
#undef EHOSTUNREACH
#undef EADDRINUSE
#undef EADDRNOTAVAIL
#undef EAFNOSUPPORT
#undef ECANCELED
#define ENAMETOOLONG 36
#define ENOTEMPTY 39
#define EMSGSIZE 90
#define EAFNOSUPPORT 97
#define EADDRINUSE 98
#define EADDRNOTAVAIL 99
#define ENETDOWN 100
#define ENETUNREACH 101
#define ECONNABORTED 103
#define ECONNRESET 104
#define ENOBUFS 105
#define ENOTCONN 107
#define ETIMEDOUT 110
#define ECONNREFUSED 111
#define EHOSTUNREACH 113
#define ECANCELED 125

typedef SRWLOCK mu;
typedef CONDITION_VARIABLE cv;
#define MU_INIT SRWLOCK_INIT
static inline void mu_init(mu *m) { InitializeSRWLock(m); }
static inline void mu_destroy(mu *m) { (void)m; }
static inline void mu_lock(mu *m) { AcquireSRWLockExclusive(m); }
static inline void mu_unlock(mu *m) { ReleaseSRWLockExclusive(m); }
static inline void cv_init(cv *c) { InitializeConditionVariable(c); }
static inline void cv_destroy(cv *c) { (void)c; }
static inline void cv_wait(cv *c, mu *m) { SleepConditionVariableSRW(c, m, INFINITE, 0); }
static inline void cv_wait_ms(cv *c, mu *m, DWORD ms) { SleepConditionVariableSRW(c, m, ms, 0); }
static inline void cv_wait_ns(cv *c, mu *m, int64_t ns) { cv_wait_ms(c, m, (DWORD)(ns / 1000000) + 1); } /* or longer */
static inline void cv_all(cv *c) { WakeAllConditionVariable(c); }
static inline void cv_one(cv *c) { WakeConditionVariable(c); }

/* A completion port, for any number of threads that run (the last number). Windows counts one as that at the port that it asked last, for as
 * long as it computes, and gives nobody else what lies there once so many do as the port was made for. */
static inline HANDLE port_new(void) { return CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, INT32_MAX); }

static inline int64_t now_ns(void) {
  LARGE_INTEGER f, t;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&t);
  return t.QuadPart / f.QuadPart * 1000000000 + t.QuadPart % f.QuadPart * 1000000000 / f.QuadPart;
}
#endif
