/* late.c: MANY tasks that sleep until the same moment, HOT connections where there is always something, and BUSY tasks that
 * always go on: how late the last sleeper goes on, and how late the one in the middle. Built with aio's own test. */
#define main whole_suite
#include "pion_aio_test.c"
#undef main
static int64_t g_due, g_behind[32000], g_turns, g_from;
static int g_sleepers;
static int64_t clock_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }
static void eats_much(fjob *j) {
  char x[16];
  while (atomic_load(&g_eaten) < g_sleepers) { IS(pion_aio_recv(j->io, j->a, x, 1, 20000), 1); g_turns++; }
}
static void turns_much(fjob *j) {
  while (atomic_load(&g_eaten) < g_sleepers) { IS(pion_aio_check(j->io), 0); g_turns++; }
}
static void rises_once(fjob *j) {
  int64_t ms = (g_due - clock_ns()) / 1000000;
  IS(pion_aio_sleep(j->io, ms), 0);
  int n = atomic_fetch_add(&g_eaten, 1);
  if (!n) g_from = g_turns;
  g_behind[n] = clock_ns() - g_due;
}
static int by(const void *a, const void *b) { int64_t x = *(const int64_t *)a, y = *(const int64_t *)b; return (x > y) - (x < y); }
int main(int argc, char **argv) {
  CHECK(argc == 5);
  int many = atoi(argv[2]), hot = atoi(argv[3]), busy = atoi(argv[4]), all = many + hot + busy;
  static char much[60000];
  g_sleepers = many;
  pthread_t watcher;
  CHECK(!pthread_create(&watcher, NULL, watch_over, NULL));
  g_name = "late";
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 32000);
  CHECK(io > 0);
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  fjob *j = calloc((size_t)all, sizeof *j);
  int *raw = calloc((size_t)hot, sizeof *raw);
  for (int i = 0; i < all; i++) j[i] = (fjob){.f = i < many ? rises_once : i < many + hot ? eats_much : turns_much, .io = io, .nth = i};
  for (int i = 0; i < hot; i++) { j[many + i].a = pair(io, l, &raw[i]); CHECK(put(raw[i], much, sizeof much) == sizeof much); }
  atomic_store(&g_eaten, 0);
  g_due = clock_ns() + INT64_C(1000000) * (300 + many / 20);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < all; i++) fgo(&j[i]);
  pion_aio_group_exit();
  int64_t turns = g_turns - g_from;
  qsort(g_behind, (size_t)many, sizeof *g_behind, by);
  printf("LATE %-8s %5d sleepers %4d hot %3d busy: the last %8.1f ms, the middle one %8.1f ms; %8lld turns of the others meanwhile\n",
         argv[1], many, hot, busy, g_behind[many - 1] / 1e6, g_behind[many / 2] / 1e6, (long long)turns);
  for (int i = 0; i < hot; i++) { pion_aio_close(io, j[many + i].a); hang_up(raw[i]); }
  pion_aio_close(io, l);
  IS(pion_aio_shutdown(io), 0);
  return 0;
}
