// Tasks that ask for the size and the times of files again and again, each of its own; or open these to read, or to write, and close them; or make them and
// delete them. Prints how many times a second, the processor time for each, and by how much one more task, which sleeps for 1 ms at a time, was late meanwhile.
// names <fibers|auto|threads> <cores> <tasks> <ms> <directory> [stat|open|write|make]
// It makes the files in the directory, and removes them at the end: so what counts there is the file system of that one. With
// `/proc` it asks for `/proc/self/stat`, which no system tells from memory alone. `auto` is as PION_AIO_TASKS says.
#include "sys.h"

#include "pion_aio.h"
#include <sys/resource.h>
static int64_t io, until;
static char *names, does;
#define NAME(i) (names + (size_t)(i) * 4096)
static _Atomic int64_t answers;
static int64_t *late, nlate, room;
static int64_t must(int64_t r, const char *what) {
  if (r < 0) {
    fprintf(stderr, "%s: %lld\n", what, (long long)r);
    exit(1);
  }
  return r;
}
static void task(void *p) {
  int64_t n = 0, st[7];
  int32_t len = (int32_t)strlen(p);
  for (; now_ns() < until; n++) {
    if (does != 's') pion_aio_close_file(io, must(pion_aio_open_file(io, p, len, 0, does == 'm' ? 3 : does == 'w'), "open"));
    if (does == 's') must(pion_aio_path(io, PION_AIO_STAT, p, len, "", 0, 1, st), "stat");
    if (does == 'm') must(pion_aio_path(io, PION_AIO_DELETE_FILE, p, len, "", 0, 0, NULL), "delete");
  }
  atomic_fetch_add(&answers, n);
  pion_aio_task_end();
}
static void sleeper(void *p) {
  (void)p;
  for (int64_t at = now_ns(), now; at < until && nlate < room; at = now) {
    must(pion_aio_sleep(io, 1), "sleep");
    now = now_ns();
    late[nlate++] = now - at - 1000000;
  }
  pion_aio_task_end();
}
static int by_size(const void *a, const void *b) {
  int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
  return (x > y) - (x < y);
}
static double used_us(void) {
  struct rusage r;
  getrusage(RUSAGE_SELF, &r);
  return (double)(r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1e6 + (double)(r.ru_utime.tv_usec + r.ru_stime.tv_usec);
}
int main(int c, char **v) {
  if (c < 6) return 2;
  int cores = atoi(v[2]), tasks = atoi(v[3]), own = strcmp(v[5], "/proc") != 0;
  does = c > 6 ? v[6][0] : 's';
  names = calloc((size_t)tasks, 4096);
  late = calloc((size_t)(room = atoi(v[4]) + 1), sizeof *late);
  for (int i = 0; i < tasks; i++) {
    if (!own) { strcpy(NAME(i), "/proc/self/stat"); continue; }
    if (snprintf(NAME(i), 4096, "%s/names-%d-%d", v[5], (int)getpid(), i) >= 4096) return 2;
    int fd = open(NAME(i), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0 || close(fd)) DIE(NAME(i));
  }
  io = must(pion_aio_open(v[1][0] == 'f' ? PION_AIO_FIBERS : v[1][0] == 'a' ? PION_AIO_AUTO : PION_AIO_THREADS, tasks + 2, cores), "open");
  double before = used_us();
  int64_t from = now_ns();
  until = from + atoi(v[4]) * 1000000LL;
  must(pion_aio_group_enter(io), "group");
  must(pion_aio_task_start(io, (void *)(uintptr_t)sleeper, NULL, NULL, 0), "task");
  for (int i = 0; i < tasks; i++) must(pion_aio_task_start(io, (void *)(uintptr_t)task, NAME(i), NULL, 0), "task");
  pion_aio_group_exit();
  double s = (double)(now_ns() - from) / 1e9, us = used_us() - before;
  must(pion_aio_shutdown(io), "shutdown");
  for (int i = 0; own && i < tasks; i++) unlink(NAME(i));
  qsort(late, (size_t)nlate, sizeof *late, by_size);
#define LATE(of) ((double)late[(nlate - 1) * (of) / 1000] / 1e3)
  printf("%.0f a second, %.2f us of processor time each; the sleeper late by %.0f us, 1%% of the time by %.0f, at most by %.0f\n", (double)answers / s,
         us / (double)answers, nlate ? LATE(500) : 0, nlate ? LATE(990) : 0, nlate ? LATE(1000) : 0);
  return 0;
}
