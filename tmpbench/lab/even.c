/* even.c NAME CORES CONNS SLEEP_MS SECS: connections on which there is always one more question, on several threads: how even
 * the threads are, how many tasks go from one to another, and how long a question waits at most (the sleep is not counted) */
#define main whole_suite
#include "pion_aio_test.c"
#undef main
#include <sys/resource.h>
static int64_t clock_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }
int64_t pion_aio_test_moved(void);
static int g_ms, g_n; static _Atomic int64_t g_end;
static struct one { _Atomic int64_t at; _Atomic int64_t most; _Atomic int64_t answers; char pad[40]; } *g_of;
static _Atomic int64_t g_over[3];
static void answers_all(fjob *j) {
  char x; struct one *me = &g_of[j->nth]; int64_t t = 0, end;
  while ((end = atomic_load_explicit(&g_end, memory_order_relaxed))) {
    if (pion_aio_recv(j->io, j->a, &x, 1, 20000) != 1) return;
    if (g_ms) pion_aio_sleep(j->io, g_ms);
    if (pion_aio_send(j->io, j->a, &x, 1, 20000)) return;
    int64_t now = clock_ns(), took = now - (t ? t : now) - (int64_t)g_ms * 1000000;
    if (took > atomic_load_explicit(&me->most, memory_order_relaxed)) atomic_store_explicit(&me->most, took, memory_order_relaxed);
    if (took > 300000000) atomic_fetch_add(&g_over[0], 1);
    t = now;
    atomic_fetch_add_explicit(&me->answers, 1, memory_order_relaxed);
    atomic_store_explicit(&me->at, (int64_t)pthread_self(), memory_order_relaxed);
    if (now > end) return;
  }
}
static int by(const void *a, const void *b) { int64_t x = *(const int64_t *)a, y = *(const int64_t *)b; return (x > y) - (x < y); }
static const char *g_name; static int g_threads;
static void *watch(void *p) {
  (void)p; int64_t was = 0, moved = pion_aio_test_moved(), t0 = clock_ns();
  while (clock_ns() < atomic_load(&g_end)) {
    usleep(500000);
    int64_t ids[64] = {0}, count[64] = {0}, sum = 0, most = 0; int n = 0;
    for (int i = 0; i < g_n; i++) {
      int64_t at = atomic_load(&g_of[i].at), m = atomic_exchange(&g_of[i].most, 0); sum += atomic_load(&g_of[i].answers); if (m > most) most = m;
      if (!at) continue;
      int k = 0; while (k < n && ids[k] != at) k++;
      if (k == n && n < 64) ids[n++] = at;
      count[k]++;
    }
    qsort(count, (size_t)n, sizeof *count, by);
    printf("  %s %5.1f s: %6.0f answers/s, longest %4.0f ms, moved %6lld; at each thread", g_name, (clock_ns() - t0) / 1e9, (sum - was) / 0.5, most / 1e6, (long long)(pion_aio_test_moved() - moved));
    for (int k = 0; k < n; k++) printf(" %lld", (long long)count[k]);
    puts(""); fflush(stdout);
    was = sum; moved = pion_aio_test_moved();
  }
  return NULL;
}
int main(int argc, char **argv) {
  CHECK(argc == 6);
  g_name = argv[1]; g_cores = g_threads = atoi(argv[2]); g_n = atoi(argv[3]); g_ms = atoi(argv[4]); int secs = atoi(argv[5]);
  struct rlimit r = {65536, 65536}; setrlimit(RLIMIT_NOFILE, &r);
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 32000); CHECK(io > 0);
  fjob *j = calloc((size_t)g_n, sizeof *j); int *raw = calloc((size_t)g_n, sizeof *raw); g_of = calloc((size_t)g_n, sizeof *g_of);
  static char much[3000];
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  for (int i = 0; i < g_n; i++) { j[i] = (fjob){.f = answers_all, .io = io, .nth = i, .a = pair(io, l, &raw[i])}; CHECK(put(raw[i], much, sizeof much) == sizeof much); }
  pthread_t t; atomic_store(&g_end, clock_ns() + (int64_t)secs * 1000000000);
  int64_t moved = pion_aio_test_moved();
  CHECK(!pthread_create(&t, NULL, watch, NULL));
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < g_n; i++) fgo(&j[i]);
  pion_aio_group_exit();
  pthread_join(t, NULL);
  int64_t sum = 0; for (int i = 0; i < g_n; i++) sum += atomic_load(&g_of[i].answers);
  struct rusage u; getrusage(RUSAGE_SELF, &u); double cpu = u.ru_utime.tv_sec + u.ru_utime.tv_usec / 1e6 + u.ru_stime.tv_sec + u.ru_stime.tv_usec / 1e6;
  printf("EVEN %s cores %d conns %d sleep %d: %.0f answers/s, cpu each %.2f us, over 0.3 s %lld, moved %lld, rss %ld MB\n", g_name, g_threads, g_n, g_ms, sum / (double)secs, cpu * 1e6 / (double)sum, (long long)atomic_load(&g_over[0]), (long long)(pion_aio_test_moved() - moved), u.ru_maxrss / 1024);
  fflush(stdout);
  _exit(0);
}
