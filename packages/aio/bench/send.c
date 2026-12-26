// Several tasks that send on one connection at once. Prints the microseconds for each `send`, from the first to the last.
// send <fibers|threads> <cores> <tasks> <sends of each> <bytes> [lock]
// With `lock` each one takes a lock of the program around its `send`, a channel with one value in it as `io.lock` has it.
#include "sys.h"

#include "pion_aio.h"
#include <sys/wait.h>
void *__wrap_pion_chan_new(int64_t most, int32_t objects);
int32_t __wrap_pion_chan_send(void *c, int64_t v), __wrap_pion_chan_recv(void *c, int64_t *v);
static int64_t io, conn;
static int sends, bytes;
static void *lock;
static char *data;
static int64_t must(int64_t r, const char *what) {
  if (r < 0) {
    fprintf(stderr, "%s: %lld\n", what, (long long)r);
    exit(1);
  }
  return r;
}
static void task(void *p) {
  int64_t v;
  for (int i = 0; i < sends; i++) {
    if (lock) __wrap_pion_chan_recv(lock, &v);
    must(pion_aio_send(io, conn, data, bytes, -1), "send");
    if (lock) __wrap_pion_chan_send(lock, v);
  }
  (void)p;
  pion_aio_task_end();
}
int main(int c, char **v) {
  if (c < 6) return 2;
  int cores = atoi(v[2]), tasks = atoi(v[3]);
  sends = atoi(v[4]);
  bytes = atoi(v[5]);
  data = calloc(1, (size_t)bytes);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t n = sizeof a;
  int door = socket(AF_INET, SOCK_STREAM, 0), st;
  if (bind(door, (void *)&a, n) || listen(door, 1) || getsockname(door, (void *)&a, &n)) DIE("listen");
  if (!fork()) { // the other side only reads
    static char into[1 << 20];
    int s = accept(door, 0, 0);
    int64_t left = (int64_t)tasks * sends * bytes;
    for (ssize_t r; (r = read(s, into, sizeof into)) > 0;) left -= r;
    _exit(left != 0);
  }
  io = must(pion_aio_open(v[1][0] == 'f' ? PION_AIO_FIBERS : PION_AIO_THREADS, tasks + 1, cores), "open");
  conn = must(pion_aio_connect(io, "127.0.0.1", 9, ntohs(a.sin_port), -1), "connect");
  if (c > 6) __wrap_pion_chan_send(lock = __wrap_pion_chan_new(1, 0), 1);
  int64_t from = now_ns();
  void *none = 0;
  must(pion_aio_group_enter(io), "group");
  for (int i = 0; i < tasks; i++) must(pion_aio_task_start(io, (void *)(uintptr_t)task, &none, 0, 0), "task");
  pion_aio_group_exit();
  double us = (double)(now_ns() - from) / 1e3 / tasks / sends;
  pion_aio_close(io, conn);
  must(pion_aio_shutdown(io), "shutdown");
  if (wait(&st) < 0 || st) DIE("not all of it came");
  printf("%.2f us\n", us);
  return 0;
}
