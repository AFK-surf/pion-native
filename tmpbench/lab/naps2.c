/* naps2.c NAME MANY MS ROUNDS: as naps.c, and where the time goes: until the last one is started, and after it */
#define main whole_suite
#include "pion_aio_test.c"
#undef main
static int64_t clock_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }
static int64_t cpu_ns(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }
static int g_ms; int64_t lab_enters(void), lab_crews(void);
static int64_t g_ringed; static int g_woke; static int64_t g_wakes[20000];
static void naps_once(fjob *j) { IS(pion_aio_sleep(j->io, g_ms), 0); g_wakes[g_woke++] = clock_ns(); g_ringed = lab_enters(); }
int main(int argc, char **argv) {
  CHECK(argc == 5);
  int many = atoi(argv[2]), rounds = atoi(argv[4]);
  g_ms = atoi(argv[3]);
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 32000);
  CHECK(io > 0);
  fjob *j = calloc((size_t)many, sizeof *j);
  for (int r = 0; r < rounds; r++) {
    g_woke = 0;
    for (int i = 0; i < many; i++) j[i] = (fjob){.f = naps_once, .io = io, .nth = i};
    int64_t e0 = lab_enters(), k0 = lab_crews(), c0 = cpu_ns(), t0 = clock_ns();
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < many; i++) fgo(&j[i]);
    int64_t c1 = cpu_ns(), t1 = clock_ns(), e1 = lab_enters(), k1 = lab_crews(); int woke = g_woke;
    pion_aio_group_exit();
    int64_t c2 = cpu_ns(), t2 = clock_ns(), e2 = g_ringed, k2 = lab_crews();
    int lumps = 0; int64_t gap = 0; for (int i = 1; i < g_woke; i++) if (g_wakes[i] - g_wakes[i - 1] > 100000) lumps++, gap += g_wakes[i] - g_wakes[i - 1];
    struct rusage u; getrusage(RUSAGE_SELF, &u);
    printf("NAPS2 %-6s all %.2f cpu %.2f ms; until the last was started %.2f cpu %.2f, %d had woken; after it %.2f cpu %.2f; lumps %d, between them %.2f ms; ring asked %lld + %lld, crews %lld + %lld; faults %ld vol %ld invol %ld\n", argv[1], (t2 - t0) / 1e6, (c2 - c0) / 1e6, (t1 - t0) / 1e6, (c1 - c0) / 1e6, woke, (t2 - t1) / 1e6, (c2 - c1) / 1e6, lumps, gap / 1e6, (long long)(e1 - e0), (long long)(e2 - e1), (long long)(k1 - k0), (long long)(k2 - k1), u.ru_minflt, u.ru_nvcsw, u.ru_nivcsw);
  }
  IS(pion_aio_shutdown(io), 0);
  return 0;
}
