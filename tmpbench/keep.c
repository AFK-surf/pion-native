/* What a library does that opens a ring for each group or batch, or keeps it: see `main`. */
#define _GNU_SOURCE
#include "pion_aio.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdatomic.h>
#include <stdint.h>
void pion_enter_mt(void) {}
void pion_rc_freeze(void *o) { (void)o; }
void pion_rc_inc(void *o) { atomic_fetch_add_explicit((_Atomic int64_t *)o, 1, memory_order_relaxed); }
void pion_rc_dec(void *o) { atomic_fetch_sub_explicit((_Atomic int64_t *)o, 1, memory_order_release); }
void pion_rc_inc_mask(void *o, uint64_t m) { (void)o; (void)m; }
void *pion_alloc_uninit(uint32_t n, uint16_t tag, void (*d)(void *)) { (void)tag; (void)d; return malloc(n); }
void *pion_alloc(uint32_t n, uint16_t tag, void (*d)(void *)) { (void)tag; (void)d; return calloc(1, n); }
void pion_arr_push_owned(void *a, int64_t v) { (void)a; (void)v; }
void *pion_arr_push_flat_grow(void *a) { return a; }
_Noreturn void pion_panic(const char *w, const char *f, int32_t l) { fprintf(stderr, "%s %s:%d\n", w, f, l); abort(); }
static _Atomic uint64_t g_t = 100;
uint64_t pion_rc_new_tid(void) { return atomic_fetch_add(&g_t, 1); }
void pion_rc_set_tid(uint64_t t) { (void)t; }
static _Atomic int64_t g_ran;
static int64_t g_io;
static void empty(void *c) { (void)c; atomic_fetch_add_explicit(&g_ran, 1, memory_order_relaxed); }
static void turn(void *c) { (void)c; atomic_fetch_add_explicit(&g_ran, 1, memory_order_relaxed); pion_aio_sleep(g_io, 1); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e9 + t.tv_nsec; }
static int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#ifndef MOST_MB
#define MOST_MB 5000 /* then it stops */
#endif

static _Atomic int g_over, g_stand;
static _Atomic int64_t g_did;
static const char *g_mode;
static int64_t g_file;
static void bad(const char *w, int64_t e) { fprintf(stderr, "%s %lld\n", w, (long long)e); exit(3); }
static void group(int64_t io) {
  int32_t e = pion_aio_group_enter(io);
  if (e) bad("group", e);
  pion_aio_group_exit();
}
static void own_io(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 100, 1);
  if (io < 0) bad("io", io);
  group(io);
  pion_aio_shutdown(io);
}
static void batch(int32_t ops) { /* one read of a file that is in memory */
  int64_t b = pion_aio_batch_open(g_io, ops, 64), done[32];
  if (b <= 0) bad("batch", b);
  int64_t op = pion_aio_batch_submit(b, PION_AIO_READ, g_file, pion_aio_batch_buf(b), 0, 16, 0, 1);
  if (op <= 0) bad("read", op);
  if (pion_aio_batch_wait(b, done, 1, -1) != 1) bad("wait", 0);
  pion_aio_batch_close(b);
}
static void one(void) {
  switch (*g_mode) {
    case 'g': case 'G': group(g_io); break;
    case 'i': own_io(); break;
    case 'b': batch(8); break;
    case 'B': batch(4000); break;
  }
}
static void *once(void *p) { group(g_io); return p; }
static int64_t free_mb(void) { /* what the machine has left */
  char b[4096];
  int f = open("/proc/meminfo", O_RDONLY), n = read(f, b, sizeof b - 1);
  close(f);
  b[n > 0 ? n : 0] = 0;
  char *a = strstr(b, "MemAvailable:");
  return a ? atoll(a + 13) / 1024 : 0;
}
static int64_t g_before, g_least, g_stopped;
static double g_from;
static void *watches(void *p) {
  while (!atomic_load(&g_over)) {
    int64_t x = free_mb();
    if (x < g_least) g_least = x;
    if (g_before - x > MOST_MB) { g_stopped = (int64_t)((now() - g_from) / 1e6); atomic_store(&g_over, 1); }
    usleep(5000);
  }
  return p;
}
static void *again(void *p) {
  int64_t n = 0;
  if (*g_mode == 's') { /* each once, all at the same time; then it sleeps */
    int32_t e = pion_aio_group_enter(g_io);
    if (e) bad("group", e);
    atomic_fetch_add(&g_stand, 1);
    while (atomic_load(&g_stand) < (int)(intptr_t)p) usleep(500);
    pion_aio_group_exit();
    atomic_fetch_add(&g_did, 1);
    while (!atomic_load(&g_over)) usleep(10000);
    return p;
  }
  for (; !atomic_load_explicit(&g_over, memory_order_relaxed); n++) {
    if (*g_mode == 't') { pthread_t t; if (pthread_create(&t, NULL, once, NULL)) exit(5); pthread_join(t, NULL); }
    else one();
  }
  atomic_fetch_add(&g_did, n);
  return p;
}
static double g_took[20000];
static void times(const char *what, int n, int pause_us) {
  g_mode = what;
  for (int i = 0; i < n; i++) {
    double a = now();
    one();
    g_took[i] = (now() - a) / 1e3;
    if (pause_us) usleep((unsigned)pause_us);
  }
  qsort(g_took, (size_t)n, sizeof *g_took, cmp);
  printf("us %-6s pause %7d us: median %7.2f, one in ten more than %7.2f\n", what, pause_us, g_took[n / 2], g_took[n * 9 / 10]);
}
/* keep MODE THREADS SECONDS: that many threads do one thing over and over; how often, and what the machine loses meanwhile.
 *   group: a group of no task. io: an `Io` of its own with one group. batch, Batch: a batch of 8, of 4000, with one read.
 *   thread: a new thread each time, which opens one group. stay: each opens one group, all at once, and then sleeps.
 * keep times: how long one of them takes. */
int main(int argc, char **argv) {
  if (argc < 2) return 9;
  g_mode = argv[1];
  char path[] = "/tmp/keep.XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0 || write(fd, "0123456789abcdef", 16) != 16) return 8;
  g_io = pion_aio_open(PION_AIO_FIBERS, 32768, 1);
  if (g_io < 0) bad("open", g_io);
  g_file = pion_aio_open_file(g_io, path, (int32_t)strlen(path), 0, 0);
  if (g_file <= 0) bad("file", g_file);
  unlink(path);
  if (!strcmp(g_mode, "times")) {
    static const char *const k[] = {"group", "batch", "Batch", "io"};
    for (int i = 0; i < 4; i++) { times(k[i], 300, 1000); times(k[i], 300, 0); }
    times("group", 5, 2500000);
    return 0;
  }
  int n = atoi(argv[2]);
  double sec = atof(argv[3]);
  static pthread_t t[8000];
  pthread_attr_t at;
  pthread_attr_init(&at);
  pthread_attr_setstacksize(&at, 64 << 10);
  g_before = g_least = free_mb();
  double a = g_from = now();
  pthread_t w;
  pthread_create(&w, NULL, watches, NULL);
  for (int i = 0; i < n; i++) if (pthread_create(&t[i], &at, again, (void *)(intptr_t)n)) return 2;
  int64_t early = 0;
  while (!atomic_load(&g_over) && now() - a < sec * 1e9) {
    usleep(1000);
    if (*g_mode == 's' && !early && atomic_load(&g_did) == n) { usleep(300000); early = g_before - free_mb(); }
  }
  int64_t late = g_before - free_mb();
  atomic_store(&g_over, 1);
  for (int i = 0; i < n; i++) pthread_join(t[i], NULL);
  double s = (now() - a) / 1e9;
  pthread_join(w, NULL);
  double e = now();
  while (g_before - free_mb() > 100 && now() - e < 10e9) usleep(5000);
  printf("%-6s x%-4d %8.0f/s, the machine lost %5lld MB", g_mode, n, atomic_load(&g_did) / s, (long long)(g_before - g_least));
  if (*g_mode == 's') printf("; 0.3 s behind the groups %lld MB, at %.0f s %lld MB", (long long)early, sec, (long long)late);
  if (g_stopped) printf(", STOPPED after %lld ms", (long long)g_stopped);
  printf("; back after %.0f ms\n", (now() - e) / 1e6);
}
/* the runtime's own, never used here */
int64_t __real_pion_mutex_lock(void *m) { (void)m; return 0; }
void __real_pion_mutex_set(void *m, int64_t v) { (void)m; (void)v; }
void __real_pion_mutex_set_and_unlock(void *m, int64_t v) { (void)m; (void)v; }
void __real_pion_mutex_unlock(void *m) { (void)m; }
void __real_pion_scope_spawn(void *s, void (*f)(void *), void *e) { (void)s; (void)f; (void)e; }
void __real_pion_scope_end(void *s) { (void)s; }
uint64_t __real_pion_tl_get(uint32_t *i, uint64_t (*f)(void), int32_t o) { (void)i; (void)o; return f(); }
