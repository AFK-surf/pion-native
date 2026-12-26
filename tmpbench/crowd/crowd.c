/* crowd.c NAME CORES TASKS NAP_MS WORK_US SECONDS [ONE]: tasks that sleep for the same time again and again and compute for a
 * moment in between, on several threads: how they spread over these. ONE: all of them begin at one thread and only then the
 * others may take some. Built with aio's own test. */
#define main whole_suite
#include "pion_aio_test.c"
#undef main
static _Atomic int64_t g_where[32000];
static _Atomic int g_stop;
static _Atomic int64_t g_rounds;
static int64_t g_busy_ns;
static int64_t clock_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }
static __attribute__((noinline)) int64_t at_thread(void) { __asm__ volatile("" ::: "memory"); return (int64_t)pthread_self(); }
static void naps_on(fjob *j) {
  while (!atomic_load(&g_stop)) {
    IS(pion_aio_sleep(j->io, j->limit), 0);
    atomic_store(&g_where[j->nth], at_thread());
    for (int64_t end = clock_ns() + g_busy_ns; clock_ns() < end;) {}
    atomic_fetch_add(&g_rounds, 1);
  }
}
struct sampler { int n; const char *name; double sum, most; int samples; };
static void *samples(void *p) {
  struct sampler *s = p;
  static int64_t t[64]; static int c[64];
  while (!atomic_load(&g_stop)) {
    usleep(20000);
    int k = 0, most = 0, all = 0;
    for (int i = 0; i < s->n; i++) {
      int64_t w = atomic_load(&g_where[i]);
      if (!w) continue;
      int at = 0;
      while (at < k && t[at] != w) at++;
      if (at == k) { t[k] = w; c[k++] = 0; }
      c[at]++; all++;
    }
    if (all < s->n) continue;
    for (int i = 0; i < k; i++) if (c[i] > most) most = c[i];
    double share = (double)most / all;
    if (getenv("EACH")) { printf("%d:", s->samples); for (int i = 0; i < k; i++) printf(" %d", c[i]); printf("\n"); }
    s->sum += share; s->samples++;
    if (share > s->most) s->most = share;
  }
  return NULL;
}
int64_t pion_aio_test_moved(void);
int main(int argc, char **argv) {
  CHECK(argc >= 7);
  int cores = atoi(argv[2]), n = atoi(argv[3]), nap = atoi(argv[4]);
  g_busy_ns = atoll(argv[5]) * 1000;
  double secs = atof(argv[6]);
  pthread_t watcher, t;
  CHECK(!pthread_create(&watcher, NULL, watch_over, NULL));
  g_name = "crowd";
  g_cores = cores;
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 32000);
  CHECK(io > 0);
  fjob *j = calloc((size_t)n, sizeof *j);
  struct sampler s = {.n = n, .name = argv[1]};
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < n; i++) { j[i] = (fjob){.f = naps_on, .io = io, .nth = i, .limit = nap}; fgo(&j[i]); }
  CHECK(!pthread_create(&t, NULL, samples, &s));
  int64_t from = clock_ns(), had = atomic_load(&g_rounds), moved = pion_aio_test_moved();
  while (clock_ns() - from < (int64_t)(secs * 1e9)) IS(pion_aio_sleep(io, 50), 0);
  double took = (double)(clock_ns() - from) / 1e9;
  int64_t rounds = atomic_load(&g_rounds) - had;
  atomic_store(&g_stop, 1);
  pion_aio_group_exit();
  CHECK(!pthread_join(t, NULL));
  printf("CROWD %-6s %d cores %5d tasks nap %d ms work %lld us: %8.0f rounds/s, the fullest thread has %4.1f%% (at most %4.1f%%) of them, %lld moved\n",
         argv[1], cores, n, nap, (long long)g_busy_ns / 1000, (double)rounds / took, 100 * s.sum / (s.samples ? s.samples : 1), 100 * s.most, (long long)(pion_aio_test_moved() - moved));
  IS(pion_aio_shutdown(io), 0);
  return 0;
}
