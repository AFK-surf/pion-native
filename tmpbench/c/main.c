#define main all_of_it
#include "pion_aio_test.c"
#undef main
#include <time.h>
#define T(x) if (!getenv("ONLY") || strstr(#x, getenv("ONLY"))) do { int64_t a = now_us(); x; printf("%-28s %6lld ms\n", #x, (long long)(now_us() - a) / 1000); } while (0)
int main(void) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  pthread_t watcher;
  CHECK(!pthread_create(&watcher, NULL, watch_over, NULL));
  g_name = "chan";
  g_mode = PION_AIO_FIBERS;
#if !defined(__SANITIZE_THREAD__)
  T(RUN(test_chan_ends()));
#endif
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 1000);
  CHECK(io > 0);
  T(RUN(test_soft(io)));
  g_mode = PION_AIO_THREADS;
  int64_t io2 = pion_aio_open(PION_AIO_THREADS, 1000);
  T(RUN(test_soft(io2)));
  g_mode = PION_AIO_FIBERS;
  T(RUN(test_chan_stands_by(io)));
  T(RUN(test_chan_rare(io)));
  T(for (int i = 0; i < BATCHES; i++) RUN(test_chan_batch(io, i & 1)));
#ifdef __linux__
  T(RUN(test_chan_breaks(io)));
#endif
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_shutdown(io2), 0);
  printf("ok\n");
  return 0;
}
