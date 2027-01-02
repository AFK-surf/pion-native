/* How often this program asked the system to send something. `aio` is linked into it, so what that calls comes here first. */
#ifdef __linux__
#define _GNU_SOURCE
#endif
#include <stdint.h>
int64_t fair_sends(void);
#ifdef _WIN32
int64_t fair_sends(void) { return -1; } /* there it is told of all that is to be sent in another way */
#else
#include <stdatomic.h>
#include <sys/socket.h>
#include <sys/types.h>
static _Atomic int64_t g_sends;
int64_t fair_sends(void) { return atomic_load(&g_sends); }
#ifdef __linux__
#include <sys/syscall.h>
#include <unistd.h>
#define REAL_SEND(s, from, len, flags) syscall(SYS_sendto, s, from, len, flags, 0L, 0L)
#define REAL_SENDMSG(s, m, flags) syscall(SYS_sendmsg, s, m, flags)
#else
#include <dlfcn.h>
#define REAL_SEND(s, from, len, flags) ((ssize_t (*)(int, const void *, size_t, int))dlsym(RTLD_NEXT, "send"))(s, from, len, flags)
#define REAL_SENDMSG(s, m, flags) ((ssize_t (*)(int, const struct msghdr *, int))dlsym(RTLD_NEXT, "sendmsg"))(s, m, flags)
#endif
ssize_t send(int s, const void *from, size_t len, int flags) {
  atomic_fetch_add_explicit(&g_sends, 1, memory_order_relaxed);
  return REAL_SEND(s, from, len, flags);
}
ssize_t sendmsg(int s, const struct msghdr *m, int flags) {
  atomic_fetch_add_explicit(&g_sends, 1, memory_order_relaxed);
  return REAL_SENDMSG(s, m, flags);
}
#endif
