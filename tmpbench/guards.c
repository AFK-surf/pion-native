// guards.c: what a stack of 8 MiB with a guard of 1 MiB below it costs, with 1 and 4 threads at once, 1000 stacks in all
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define MARK 102
#define ROOM ((size_t)8 << 20)
#define ALL 1024
static size_t G = (size_t)1 << 20; static int way, touch, N; static int64_t took[8]; static pthread_barrier_t bar; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }
static void die(const char *s) { printf("GUARDS %s: %s\n", s, strerror(errno)); fflush(stdout); _exit(0); }
static void *run(void *p) {
  int me = (int)(intptr_t)p, n = ALL / N, got = 0; size_t S = ROOM + G; pthread_barrier_wait(&bar); int64_t t = now();
  for (int at = 1; got < n; at = got < 64 ? got : 64) {
    if (at > n - got) at = n - got;
    char *m = mmap(NULL, at * S, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_STACK, -1, 0);
    if (m == MAP_FAILED) die("mmap");
    madvise(m, at * S, MADV_NOHUGEPAGE);
    if (way == 1) for (int i = 0; i < at; i++) if (madvise(m + i * S, G, MARK)) _exit(0);
    if (way == 2) { struct iovec v[64]; for (int i = 0; i < at; i++) v[i] = (struct iovec){m + i * S, G};
      static int fd; if (!fd) fd = syscall(SYS_pidfd_open, getpid(), 0);
      ssize_t r = syscall(SYS_process_madvise, fd, v, (size_t)at, MARK, 0); if (r != (ssize_t)(at * G)) _exit(0); }
    if (way == 3) for (int i = 0; i < at; i++) if (mprotect(m + i * S, G, PROT_NONE)) die("mprotect");
    if (way == 4) { pthread_mutex_lock(&mu); for (int i = 0; i < at; i++) if (mprotect(m + i * S, G, PROT_NONE)) die("mprotect"); pthread_mutex_unlock(&mu); }
    for (int i = 0; i < at; i++) {
      if (way == 0 && mprotect(m + i * S, G, PROT_NONE)) die("mprotect");
      if (touch) *(volatile char *)(m + i * S + S - 64) = 1;
    }
    got += at;
  }
  took[me] = now() - t; return NULL;
}
int main(void) {
  const char *name[] = {"mprotect, each when needed", "mark, each", "mark, 64 in one call", "mprotect, all of a room", "the same behind a lock", "no guard"};
  for (int g = 0; g < 2; g++) for (touch = 0; touch < 2; touch++) for (N = 1; N <= 4; N += 3) for (way = 0; way < 6; way++) {
    G = g ? (size_t)64 << 10 : (size_t)1 << 20;
    double best[9];
    for (int r = 0; r < 9; r++) {
      int fd[2]; if (pipe(fd)) return 1; fflush(stdout);
      pid_t c = fork();
      if (!c) { /* each time in a fresh process */
        pthread_t t[8]; pthread_barrier_init(&bar, NULL, N);
        for (int i = 0; i < N; i++) pthread_create(&t[i], NULL, run, (void *)(intptr_t)i);
        int64_t most = 0; for (int i = 0; i < N; i++) { pthread_join(t[i], NULL); if (took[i] > most) most = took[i]; }
        struct timespec u; clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &u); int64_t o[2] = {most, (int64_t)u.tv_sec * 1000000000 + u.tv_nsec};
        if (write(fd[1], o, sizeof o) < 0) {} _exit(0);
      }
      close(fd[1]); int64_t o[2] = {0, 0}; if (read(fd[0], o, sizeof o) != sizeof o) o[0] = 0; close(fd[0]); waitpid(c, NULL, 0);
      best[r] = o[0] / 1e6; static double cpu[9]; cpu[r] = o[1] / 1e6;
      if (r == 8) { for (int i = 0; i < 9; i++) for (int j = i + 1; j < 9; j++) { if (best[j] < best[i]) { double x = best[i]; best[i] = best[j]; best[j] = x; } if (cpu[j] < cpu[i]) { double x = cpu[i]; cpu[i] = cpu[j]; cpu[j] = x; } }
        printf("GUARDS guard=%zuK touch=%d threads=%d %-28s wall %.2f ms, processors %.2f ms\n", G >> 10, touch, N, name[way], best[4], cpu[4]); }
    }
  }
}
