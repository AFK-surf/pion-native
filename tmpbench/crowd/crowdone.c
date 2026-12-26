/* runs the crowd test alone, some times, on 2 and 4 threads */
#define main whole_suite
#include "pion_aio_test.c"
#undef main
int main(int argc, char **argv) {
  setenv("SHOW", "1", 1);
  pthread_t watcher;
  CHECK(!pthread_create(&watcher, NULL, watch_over, NULL));
  g_name = "crowd";
  for (int i = 0; i < (argc > 1 ? atoi(argv[1]) : 3); i++) for (g_cores = 2; g_cores <= 4; g_cores += 2) {
    int64_t io = pion_aio_open(PION_AIO_FIBERS, 5000);
    CHECK(io > 0);
    RUN(test_cores_crowd(io));
    IS(pion_aio_shutdown(io), 0);
  }
  puts("ok");
  return 0;
}
