/* LD_PRELOAD for the rows NAME-epoll-*: `aio` is refused io_uring, as in most containers. Their own way, a filter that
 * the kernel runs before every system call, would make all of them slower. x86-64, as all of this. */
#include <errno.h>
#include <stdarg.h>
#include <sys/syscall.h>

long syscall(long n, ...) {
  if (n == SYS_io_uring_setup) {
    errno = EPERM;
    return -1;
  }
  va_list v;
  va_start(v, n);
  long a = va_arg(v, long), b = va_arg(v, long), c = va_arg(v, long), r = n;
  register long d __asm__("r10") = va_arg(v, long);
  register long e __asm__("r8") = va_arg(v, long);
  register long f __asm__("r9") = va_arg(v, long);
  va_end(v);
  __asm__ volatile("syscall" : "+a"(r) : "D"(a), "S"(b), "d"(c), "r"(d), "r"(e), "r"(f) : "rcx", "r11", "memory");
  if (r >= 0 || r < -4095) return r;
  errno = (int)-r;
  return -1;
}
