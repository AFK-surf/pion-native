// Tasks that ask for the size and the times of files again and again, each of its own. Prints how many answers a second come, and the
// processor time for each.
// names <fibers|auto|threads> <cores> <tasks> <ms> <directory>
// It makes the files in the directory, and removes them at the end: so what counts there is the file system of that one. With
// `/proc` it asks for `/proc/self/stat`, which no system tells from memory alone. `auto` is as PION_AIO_TASKS says.
#include "sys.h"

#include "pion_aio.h"
#include <sys/resource.h>
static int64_t io, until;
static char *names;
#define NAME(i) (names + (size_t)(i) * 4096)
static _Atomic int64_t answers;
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
  for (; now_ns() < until; n++) must(pion_aio_path(io, PION_AIO_STAT, p, len, "", 0, 1, st), "stat");
  atomic_fetch_add(&answers, n);
  pion_aio_task_end();
}
static double used_us(void) {
  struct rusage r;
  getrusage(RUSAGE_SELF, &r);
  return (double)(r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1e6 + (double)(r.ru_utime.tv_usec + r.ru_stime.tv_usec);
}
int main(int c, char **v) {
  if (c < 6) return 2;
  int cores = atoi(v[2]), tasks = atoi(v[3]), own = strcmp(v[5], "/proc") != 0;
  names = calloc((size_t)tasks, 4096);
  for (int i = 0; i < tasks; i++) {
    if (!own) { strcpy(NAME(i), "/proc/self/stat"); continue; }
    if (snprintf(NAME(i), 4096, "%s/names-%d-%d", v[5], (int)getpid(), i) >= 4096) return 2;
    int fd = open(NAME(i), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0 || close(fd)) DIE(NAME(i));
  }
  io = must(pion_aio_open(v[1][0] == 'f' ? PION_AIO_FIBERS : v[1][0] == 'a' ? PION_AIO_AUTO : PION_AIO_THREADS, tasks + 1, cores), "open");
  double before = used_us();
  int64_t from = now_ns();
  until = from + atoi(v[4]) * 1000000LL;
  must(pion_aio_group_enter(io), "group");
  for (int i = 0; i < tasks; i++) must(pion_aio_task_start(io, (void *)(uintptr_t)task, NAME(i), NULL, 0), "task");
  pion_aio_group_exit();
  double s = (double)(now_ns() - from) / 1e9, us = used_us() - before;
  must(pion_aio_shutdown(io), "shutdown");
  for (int i = 0; own && i < tasks; i++) unlink(NAME(i));
  printf("%.0f answers a second, %.2f us of processor time each\n", (double)answers / s, us / (double)answers);
  return 0;
}
