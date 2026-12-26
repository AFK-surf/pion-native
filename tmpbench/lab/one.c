/* one.c: some tests of the suite by their names. one [name..] */
#define main whole_suite
#include "pion_aio_test.c"
#undef main
static int64_t ms_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
#define T(name, call) if (all || has(argc, argv, name)) { int64_t t0 = ms_now(); RUN(call); printf("ok %-24s %5d ms\n", name, (int)(ms_now() - t0)); ran++; }
static int has(int argc, char **argv, const char *n) { for (int i = 1; i < argc; i++) if (!strcmp(argv[i], n)) return 1; return 0; }
int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  pthread_t watcher; CHECK(!pthread_create(&watcher, NULL, watch_over, NULL));
  g_mode = PION_AIO_FIBERS; g_name = "fibers";
  int all = argc < 2, ran = 0;
  snprintf(g_path, sizeof g_path, "/tmp/pion_aio_test_XXXXXX");
  int tmp = mkstemp(g_path);
  CHECK(tmp >= 0 && !close(tmp));
  T("crew_time", test_fiber_crew_time())
  T("lap", test_fiber_lap())
  T("mix", test_fiber_mix())
  T("order", test_fiber_order())
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 1000); CHECK(io > 0);
  T("overdue", test_fiber_overdue(io))
  T("times", test_fiber_times(io))
  T("time_among_busy", test_fiber_time_among_busy(io))
  T("pair_at_end", test_fiber_pair_at_end(io))
  T("quiet", test_fiber_quiet(io, 0))
  T("looked_for", test_fiber_looked_for(io))
  T("fair100", test_fiber_fair(io, 100))
  T("fair300", test_fiber_fair(io, 300))
  T("fair_times", test_fiber_fair_times(io))
  T("fair_late", test_fiber_fair_late(io))
  T("crews1", test_fiber_crews(io, 100000, 0, EATS))
  T("crews2", test_fiber_crews(io, 100000, 150, EATS))
  T("crews3", test_fiber_crews(io, 50, 0, EATS))
  T("crews4", test_fiber_crews(io, 50, 0, ANSWERS))
  T("crews5", test_fiber_crews(io, 0, 0, EATS))
  T("crews6", test_fiber_crews(io, 100000, 0, THINKS))
  T("crews7", test_fiber_crews(io, 0, 0, COMPUTES))
  T("crews8", test_fiber_crews(io, 0, 0, TALKS))
  T("crews9", test_fiber_crews(io, 100000, 150, TALKS))
  T("halves1", test_fiber_crews(io, 0, 0, HALVES))
  T("halves2", test_fiber_crews(io, 100000, 150, HALVES))
  T("amid", test_fiber_amid(io))
  T("few", test_fiber_few(io))
  T("doors", test_fiber_doors(io))
  T("begins", test_fiber_begins(io))
  if (all || has(argc, argv, "own_work")) for (int kind = 0; kind < 3; kind++) for (int k = 0; k < 7; k++) { int n = (int[]){129, 130, 131, 132, 150, 180, 300}[k]; printf("own_work %d %d\n", kind, n); RUN(test_fiber_own_work(io, kind, n)); ran++; }
  T("channels", test_fiber_channels(io))
  T("pairs2", test_fiber_among_pairs(io, 2, 0))
  T("pairs16", test_fiber_among_pairs(io, 16, 0))
  T("crowd", test_fiber_crowd(io))
  T("chan", test_chan(io))
  T("door", test_fiber_door(io))
  T("door_busy", test_fiber_door_busy(io))
  T("full_ring", test_fiber_full_ring(io))
  T("batches", test_fiber_batches(io))
  IS(pion_aio_shutdown(io), 0);
  T("fibers", test_fibers())
  T("cores2", test_cores(2))
  T("cores4", test_cores(4))
  T("old", test_fibers_old())
  CHECK(ran);
  printf("all ok: %d\n", ran);
  return 0;
}
