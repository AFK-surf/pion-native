/* Linux's error numbers on macOS and iOS, for `pion_aio.c` and its test. Behind every header of the system. */
#ifndef PION_AIO_MAC_H
#define PION_AIO_MAC_H
#include <errno.h>
#include <stdint.h>
#include <sys/event.h>

/* A program reads the same numbers everywhere, Linux's. They agree up to 34 except for 11, which is `EDEADLK`
 * here and `EAGAIN` there; what Linux has no number for is 20000 + the system's own. */
static inline int linux_error(int e) {
  static const uint8_t same[][2] = {
      {EAGAIN, 11}, {EDEADLK, 35}, {ENAMETOOLONG, 36}, {ENOLCK, 37}, {ENOSYS, 38}, {ENOTEMPTY, 39}, {ELOOP, 40},
      {EPROTO, 71}, {EOVERFLOW, 75}, {EILSEQ, 84}, {EUSERS, 87}, {ENOTSOCK, 88}, {EDESTADDRREQ, 89}, {EMSGSIZE, 90},
      {ENOPROTOOPT, 92}, {EPROTONOSUPPORT, 93}, {ESOCKTNOSUPPORT, 94}, {ENOTSUP, 95}, {EOPNOTSUPP, 95},
      {EPFNOSUPPORT, 96}, {EAFNOSUPPORT, 97}, {EADDRINUSE, 98}, {EADDRNOTAVAIL, 99}, {ENETDOWN, 100},
      {ENETUNREACH, 101}, {ENETRESET, 102}, {ECONNABORTED, 103}, {ECONNRESET, 104}, {ENOBUFS, 105}, {EISCONN, 106},
      {ENOTCONN, 107}, {ESHUTDOWN, 108}, {ETOOMANYREFS, 109}, {ETIMEDOUT, 110}, {ECONNREFUSED, 111},
      {EHOSTDOWN, 112}, {EHOSTUNREACH, 113}, {EALREADY, 114}, {EINPROGRESS, 115}, {ESTALE, 116}, {EDQUOT, 122},
      {ECANCELED, 125},
      {EPROTOTYPE, EPIPE}, /* what `send` says while the connection is being torn down */
  };
  if (e <= 34 && e != EDEADLK) return e;
  for (unsigned i = 0; i < sizeof same / sizeof *same; i++)
    if (same[i][0] == e) return same[i][1];
  return 20000 + e;
}
static inline int linux_errno(void) { return linux_error(errno); }
#define OWN_ERRNO (*__error()) /* the system's own number, which can be set */

/* From here on `errno` is only read, and in those numbers. */
#undef errno
#define errno linux_errno()
#undef EAGAIN
#undef ENAMETOOLONG
#undef ENOTEMPTY
#undef EPROTO
#undef EMSGSIZE
#undef ENOPROTOOPT
#undef EOPNOTSUPP
#undef EAFNOSUPPORT
#undef EADDRINUSE
#undef ENETDOWN
#undef ENOBUFS
#undef ENOTCONN
#undef ENETUNREACH
#undef ECONNABORTED
#undef ECONNRESET
#undef ETIMEDOUT
#undef ECONNREFUSED
#undef EHOSTDOWN
#undef EHOSTUNREACH
#undef EINPROGRESS
#undef ECANCELED
#define EAGAIN 11
#define ENAMETOOLONG 36
#define ENOTEMPTY 39
#define EPROTO 71
#define EMSGSIZE 90
#define ENOPROTOOPT 92
#define EOPNOTSUPP 95
#define EAFNOSUPPORT 97
#define EADDRINUSE 98
#define ENETDOWN 100
#define ENETUNREACH 101
#define ECONNABORTED 103
#define ECONNRESET 104
#define ENOBUFS 105
#define ENOTCONN 107
#define ETIMEDOUT 110
#define ECONNREFUSED 111
#define EHOSTDOWN 112
#define EHOSTUNREACH 113
#define EINPROGRESS 115
#define ECANCELED 125
/* The others would silently be the system's own numbers, so there are none: give one its number up there before it is used. */
#undef EDEADLK
#undef ENOLCK
#undef ENOSYS
#undef ELOOP
#undef EOVERFLOW
#undef EILSEQ
#undef EUSERS
#undef ENOTSOCK
#undef EDESTADDRREQ
#undef EPROTONOSUPPORT
#undef ESOCKTNOSUPPORT
#undef ENOTSUP
#undef EPFNOSUPPORT
#undef EADDRNOTAVAIL
#undef ENETRESET
#undef EISCONN
#undef ESHUTDOWN
#undef ETOOMANYREFS
#undef EALREADY
#undef ESTALE
#undef EDQUOT
#endif
