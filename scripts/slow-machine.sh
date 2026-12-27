#!/bin/sh
# Runs single C tests of `aio` as on a machine that is slow and has too much to do. A test that takes a short `nap` for "by now the other
# thread had its turn", or has a limit that only a quick machine keeps, is red here within some runs, and in CI once in a hundred.
# For whoever writes a test that has to do with time; CI does not run it.
#
#   sh scripts/slow-machine.sh test_fiber_mix test_fiber_order   # each in a program of its own; a part of its call is enough
#   PION_AIO_ONLY=fibers sh scripts/slow-machine.sh test_fiber    # only in that section of the tests
#
#   PION_AIO_ONLY='stack areas' sh scripts/slow-machine.sh bare_area  # Linux, in the separate --areas process
#
# 1. 30 times as slow: the clock goes so much faster, and all that sleeps goes by it. So within a limit or a `nap` so much less gets done.
# 2. 10 times as slow, and in every other moment threads are held up, each for itself, while the others go on: the next one that wakes up
#    gets a processor up to 100 ms later. That is what too much to do looks like. 40 runs, with other moments in each.
# 3. The same with ThreadSanitizer, which makes everything slower still and also tells what two threads do at once.
#
# What this machine is late by counts as many times. So it wants one with little else to do, or tests are red that are fine.
set -eu
[ $# -gt 0 ] || { echo "usage: sh scripts/slow-machine.sh <a test's name, or a part of it>.." >&2; exit 2; }
native=$(cd "$(dirname "$0")/../packages/aio/native" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM

cat >"$tmp/clock.c" <<'END'
/* Linked in front of the system's functions: a clock that goes `g_times` as fast, by which all sleeps go, and threads that are held up. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/event.h>
#else
#include <linux/futex.h>
#include <linux/io_uring.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#endif
typedef long long ns;
typedef struct timespec when;
#define FOUND(f, by) ({ static void *_Atomic at; if (!at) at = by; (__typeof__(&f))at; })
#define REAL(f) FOUND(f, dlsym(RTLD_NEXT, #f))
#if defined(__GLIBC__) && defined(__x86_64__)
/* It has two kinds of conditions, and before 2.36 `dlsym` finds the waits of the old one, which lose the wakes of the other. */
void __tsan_init(void) __attribute__((weak)); /* that has waits of its own, which stand in front */
#define REAL_WAIT(f) FOUND(f, __tsan_init ? dlsym(RTLD_NEXT, #f) : dlvsym(RTLD_NEXT, #f, "GLIBC_2.3.2"))
#else
#define REAL_WAIT(f) REAL(f)
#endif
static ns g_times, g_held; /* it goes so many times as fast; and a thread is held up for so many ms by it at most, 0: never */
static ns g_from;          /* when the program began */
static ns of(when t) { return t.tv_sec * 1000000000LL + t.tv_nsec; }
static when as(ns t) { return (when){.tv_sec = t / 1000000000, .tv_nsec = t % 1000000000}; }
static ns real_now(clockid_t clock) { when t; REAL(clock_gettime)(clock, &t); return of(t); }
static ns now(void) { return g_from + (real_now(CLOCK_MONOTONIC) - g_from) * g_times; }
__attribute__((constructor)) static void begins(void) {
  g_from = real_now(CLOCK_MONOTONIC);
  if (sscanf(getenv("SLOW"), "%lld %lld", &g_times, &g_held) != 2) abort();
}
static ns drawn(ns nth, ns below) { /* splitmix64: others each time that the program runs */
  unsigned long long x = (unsigned long long)(g_from + nth) * 0x9E3779B97F4A7C15ULL;
  x = (x ^ x >> 30) * 0xBF58476D1CE4E5B9ULL;
  x = (x ^ x >> 27) * 0x94D049BB133111EBULL;
  return (ns)((x ^ x >> 31) % (unsigned long long)below);
}
/* As one that has been woken, or was taken off its processor, and waits for the next one while the others go on. In half of all
 * 200 ms nobody is: a test may wait for a moment in which the machine lets it. `m`: it mostly has that only behind it. */
static void held_up(ns one_of, pthread_mutex_t *m) {
  static _Atomic ns nth;
  if (!g_held || drawn(now() / 200000000, 2)) return;
  ns n = atomic_fetch_add(&nth, 4);
  if (drawn(n, one_of)) return;
  when t = as(drawn(n + 1, g_held * 1000000) / (drawn(n + 2, 2) ? 10 : 1) / g_times);
  int e = errno;
  if (m && !drawn(n + 3, 4)) m = NULL;
  if (m) pthread_mutex_unlock(m);
  REAL(nanosleep)(&t, NULL);
  if (m) pthread_mutex_lock(m);
  errno = e;
}
#define THEN_HELD(type, call, m) type r = call; held_up(2, m); return r

int clock_gettime(clockid_t clock, when *t) {
  if (REAL(clock_gettime)(clock, t)) return -1;
  if (clock == CLOCK_THREAD_CPUTIME_ID) *t = as(of(*t) * g_times);
  if (clock == CLOCK_MONOTONIC) {
    *t = as(now());
    held_up(64, NULL);
  }
  return 0;
}
/* What is so long, or until then, by that clock, for the system. */
static when brief(const when *t) { return as((of(*t) + g_times - 1) / g_times); }
static int brief_ms(int ms) { return ms > 0 ? (int)((ms + g_times - 1) / g_times) : ms; }
static when moment(const when *t) {
  clockid_t clock = t->tv_sec > 1500000000 ? CLOCK_REALTIME : CLOCK_MONOTONIC; /* on the wall it is that late */
  ns left = of(*t) - (clock == CLOCK_REALTIME ? real_now(clock) : now());
  return as(real_now(clock) + (left > 0 ? left : 0) / g_times);
}
int nanosleep(const when *t, when *rest) {
  when b = brief(t);
  int e = REAL(nanosleep)(&b, rest);
  if (e && rest) *rest = as(of(*rest) * g_times);
  THEN_HELD(int, e, NULL);
}
int usleep(useconds_t us) { return nanosleep(&(when){us / 1000000, us % 1000000 * 1000}, NULL); }
int poll(struct pollfd *p, nfds_t n, int ms) { THEN_HELD(int, REAL(poll)(p, n, brief_ms(ms)), NULL); }
int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) { THEN_HELD(int, REAL_WAIT(pthread_cond_wait)(c, m), m); }
int pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const when *t) {
  when until = moment(t);
  THEN_HELD(int, REAL_WAIT(pthread_cond_timedwait)(c, m, &until), m);
}
static struct first { void *(*f)(void *), *p; _Atomic int used; } g_first[4096]; /* what threads that begin are to do */
static void *begin(void *p) {
  struct first *f = p, is = {.f = f->f, .p = f->p};
  atomic_store(&f->used, 0);
  held_up(2, NULL);
  return is.f(is.p);
}
int pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*f)(void *), void *p) {
  struct first *at = g_first;
  while (atomic_exchange(&at->used, 1)) if (++at == g_first + 4096) abort();
  at->f = f, at->p = p;
  int e = REAL(pthread_create)(t, a, begin, at);
  if (e) atomic_store(&at->used, 0);
  return e;
}
#ifdef __APPLE__
int kevent64(int q, const struct kevent64_s *in, int nin, struct kevent64_s *out, int nout, unsigned how, const when *t) {
  when b;
  if (!nout) return REAL(kevent64)(q, in, nin, out, nout, how, t);
  THEN_HELD(int, REAL(kevent64)(q, in, nin, out, nout, how, t ? (b = brief(t), &b) : NULL), NULL);
}
int pthread_cond_timedwait_relative_np(pthread_cond_t *c, pthread_mutex_t *m, const when *t) {
  when b = brief(t);
  THEN_HELD(int, REAL(pthread_cond_timedwait_relative_np)(c, m, &b), m);
}
int os_sync_wait_on_address_with_timeout(void *at, uint64_t is, size_t size, uint32_t how, uint32_t clock, uint64_t t) {
  THEN_HELD(int, REAL(os_sync_wait_on_address_with_timeout)(at, is, size, how, clock, t / (uint64_t)g_times + 1), NULL);
}
#else
int ppoll(struct pollfd *p, nfds_t n, const when *t, const sigset_t *set) {
  when b;
  THEN_HELD(int, REAL(ppoll)(p, n, t ? (b = brief(t), &b) : NULL, set), NULL);
}
int epoll_wait(int fd, struct epoll_event *out, int n, int ms) { THEN_HELD(int, REAL(epoll_wait)(fd, out, n, brief_ms(ms)), NULL); }
long syscall(long which, ...) {
  long a[6];
  when t;
  struct io_uring_getevents_arg arg;
  va_list l;
  va_start(l, which);
  for (int i = 0; i < 6; i++) a[i] = va_arg(l, long);
  va_end(l);
  if (which == SYS_futex && (a[1] & FUTEX_CMD_MASK) == FUTEX_WAIT_BITSET) {
    if (a[3]) { t = moment((when *)a[3]); a[3] = (long)&t; }
  } else if (which == 441 /* epoll_pwait2 */) {
    if (a[3]) { t = brief((when *)a[3]); a[3] = (long)&t; }
  } else if (which == __NR_io_uring_enter && a[2]) {
    if (a[3] & IORING_ENTER_EXT_ARG) {
      arg = *(struct io_uring_getevents_arg *)a[4];
      if (arg.ts) { t = brief((when *)(uintptr_t)arg.ts); arg.ts = (uintptr_t)&t; }
      a[4] = (long)&arg;
    }
  } else return REAL(syscall)(which, a[0], a[1], a[2], a[3], a[4], a[5]); /* it does not wait */
  THEN_HELD(long, REAL(syscall)(which, a[0], a[1], a[2], a[3], a[4], a[5]), NULL);
}
#endif
END

cc=${CC:-cc}
ok=1
# Not built with ThreadSanitizer: it sets `errno`, which on a Mac lies where a thread that is gone had its own. That would look like a race.
"$cc" -std=c11 -O2 -g -c -o "$tmp/clock.o" "$tmp/clock.c"
"$cc" -std=c11 -O2 -g -DPION_AIO_TESTING -DPION_AIO_SLOW -o "$tmp/slow" "$native/pion_aio.c" "$native/pion_aio_test.c" "$tmp/clock.o" -lm -lpthread -ldl &
slow=$!
"$cc" -std=c11 -O1 -g -fsanitize=thread -DPION_AIO_TESTING -o "$tmp/tsan" "$native/pion_aio.c" "$native/pion_aio_test.c" "$tmp/clock.o" -lm -lpthread -ldl || ok=
wait "$slow" || ok=
[ -n "$ok" ] || exit 1
in_place= # ThreadSanitizer wants its memory where Linux may put something else
if [ "$(uname -s)" = Linux ] && setarch -R true 2>/dev/null; then in_place="setarch -R"; fi
# On a Mac without Developer mode the tool that tells it the names of functions waits for a password: the test hangs, and nobody sees why.
if DevToolsSecurity -status 2>/dev/null | grep -q disabled; then export TSAN_OPTIONS="symbolize=0 ${TSAN_OPTIONS:-}"; fi

# A connection that is over still takes up room: on a Mac its port for 30 s, of 16384 for all that runs there, and with a firewall on Linux
# one of mostly 262144 places for 120 s. Some tests make 7000, and without room the next one hangs. So half of it stays free.
crowded() {
  seen=/proc/sys/net/netfilter/nf_conntrack
  if [ "$(uname -s)" = Darwin ]; then
    [ "$(netstat -anp tcp | awk '$6 == "TIME_WAIT" { sub(/.*[.]/, "", $4); if (!had[$4]++) n++ } END { print n + 0 }')" -gt 8000 ]
  else
    [ -r "${seen}_count" ] && [ "$(cat "${seen}_count")" -gt $(($(cat "${seen}_max") / 2)) ]
  fi
}
red=0
try() { # try <in words> <runs> <times> <ms> <command>..: four at once
  words=$1 runs=$2 bad=0 last=1 run=0 from=$(date +%s)
  export SLOW="$3 $4"
  shift 4
  if [ "${PION_AIO_ONLY:-}" = "stack areas" ] && [ "$(uname -s)" = Linux ]; then set -- "$@" --areas; fi
  while [ "$run" -lt "$runs" ]; do
    while crowded; do sleep 1; done
    pids=
    for _ in 1 2 3 4; do
      [ "$run" -lt "$runs" ] || break
      run=$((run + 1))
      { "$@" || exit 1; } >"$tmp/said$run" 2>&1 & # so what the shell says of one that aborts goes there, too
      pids="$pids $!:$run"
    done
    for pid in $pids; do wait "${pid%:*}" || bad=$((bad + 1)) last=${pid#*:}; done
  done
  if [ "$bad" = 0 ]; then
    echo "ok   $words, $(($(date +%s) - from)) s"
  elif grep -q '^no test has' "$tmp/said$last"; then
    echo "none $words" # not on this system, or not with this build
  else
    red=1
    echo "RED  $words, $bad of $runs, $(($(date +%s) - from)) s"
    tail -n 25 "$tmp/said$last"
  fi
}
for name in "$@"; do
  export PION_AIO_TEST="$name"
  try "$name, as on this machine" 1 1 0 "$tmp/slow"
  if grep -q '^no test has' "$tmp/said1"; then red=1; continue; fi
  try "$name, 30 times as slow" 1 30 0 "$tmp/slow"
  try "$name, 10 times as slow and held up" 40 10 100 "$tmp/slow"
  # shellcheck disable=SC2086 # nothing, or two words
  try "$name, the same with ThreadSanitizer" 40 10 100 $in_place "$tmp/tsan"
done
exit $red
