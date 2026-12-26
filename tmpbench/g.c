/* What 10,000 stacks cost, each with 8 MiB of room and a guard of 1 MiB, and one page of each written. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#define M ((size_t)1 << 20)
#ifndef MADV_GUARD_INSTALL
#define MADV_GUARD_INSTALL 102
#endif
#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23
#endif
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }
static void die(const char *w) { printf("%s: %s\n", w, strerror(errno)); fflush(stdout); _exit(1); }
#define N 10000
#define B 64
typedef struct { const char *name; int guard; /* 0 mprotect, 1 one madvise each, 2 a batch */ int fill; /* 0 no, 1 each, 2 a batch */ size_t stride, guard_n; int odd; } kind;
static const kind K[] = {
  {"now: mprotect, faults", 0, 0, 9 * M, M, 0},
  {"mprotect, fill batch", 0, 2, 9 * M, M, 0},
  {"guard one by one, faults", 1, 0, 9 * M, M, 0},
  {"guard batch, faults", 2, 0, 9 * M, M, 0},
  {"guard batch, fill batch", 2, 2, 9 * M, M, 0},
  {"same, 10 MiB apart", 2, 2, 10 * M, M, 0},
  {"same, guard beside the page", 2, 2, 10 * M, M, 1},
  {"same, guard 256 KiB", 2, 2, 10 * M, M / 4, 1},
  {"no guard, fill batch", 3, 2, 9 * M, M, 0},
  {"no guard, faults", 3, 0, 9 * M, M, 0},
};
static void madv(int fd, struct iovec *v, int n, int what, const char *name) {
  size_t all = 0; for (int i = 0; i < n; i++) all += v[i].iov_len;
  ssize_t r = syscall(SYS_process_madvise, fd, v, n, what, 0);
  if (r != (ssize_t)all) { printf("%zd of %zu ", r, all); die(name); }
}
static char *tops[N];
static void run(const kind *k) {
  int fd = (int)syscall(SYS_pidfd_open, getpid(), 0);
  if (fd < 0) die("pidfd_open");
  double t[5] = {0}, a, b;
  char *rooms[N / B + 1]; int nr = 0; size_t len = B * k->stride + 2 * M;
  for (int i = 0; i < N; i += B) {
    int n = N - i < B ? N - i : B;
    struct iovec g[B], p[B];
    a = now();
    char *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_STACK, -1, 0);
    if (m == MAP_FAILED) die("mmap");
    rooms[nr++] = m;
    madvise(m, len, MADV_NOHUGEPAGE);
    /* odd: the guard begins 1 MiB behind a multiple of 2 MiB, right behind the page below that is written */
    char *at = k->odd ? (char *)(((uintptr_t)m + 2 * M - 1) & ~(2 * M - 1)) + M : m;
    for (int j = 0; j < n; j++) {
      char *low = at + (size_t)j * k->stride;
      g[j] = (struct iovec){low, k->guard_n};
      tops[i + j] = low + 9 * M;
      p[j] = (struct iovec){low + 9 * M - 4096, 4096};
    }
    b = now(); t[0] += b - a; a = b;
    if (k->guard == 0) for (int j = 0; j < n; j++) { if (mprotect(g[j].iov_base, g[j].iov_len, PROT_NONE)) die("mprotect"); }
    if (k->guard == 1) for (int j = 0; j < n; j++) { if (madvise(g[j].iov_base, g[j].iov_len, MADV_GUARD_INSTALL)) die("guard"); }
    if (k->guard == 2) madv(fd, g, n, MADV_GUARD_INSTALL, "guards");
    b = now(); t[1] += b - a; a = b;
    if (k->fill == 2) madv(fd, p, n, MADV_POPULATE_WRITE, "fill");
    b = now(); t[2] += b - a; a = b;
    for (int j = 0; j < n; j++) *(volatile char *)(tops[i + j] - 900) = 1;
    t[3] += now() - a;
  }
  a = now();
  for (int i = 0; i < nr; i++) munmap(rooms[i], len);
  t[4] = now() - a;
  printf("%.3f %.3f %.3f %.3f %.3f\n", t[0] / N, t[1] / N, t[2] / N, t[3] / N, t[4] / N);
}
static int by(const void *a, const void *b) { double d = *(const double *)a - *(const double *)b; return d < 0 ? -1 : d > 0; }
int main(void) {
  struct utsname u; uname(&u);
  printf("%s %s\nmicroseconds for each of %d stacks, medians of 9: room, guard, fill, first write, sum of these | unmap\n", u.release, u.machine, N);
  int nk = sizeof K / sizeof *K; static double v[16][6][9]; char bad[16][200] = {{0}};
  for (int r = 0; r < 9; r++) for (int k = 0; k < nk; k++) {
    int p[2]; if (pipe(p)) return 1;
    fflush(stdout);
    if (!fork()) { dup2(p[1], 1); run(&K[k]); fflush(stdout); _exit(0); }
    close(p[1]); char s[300] = {0}; size_t n = 0; ssize_t g; while ((g = read(p[0], s + n, sizeof s - 1 - n)) > 0) n += (size_t)g;
    close(p[0]); wait(NULL);
    double x[5];
    if (sscanf(s, "%lf %lf %lf %lf %lf", x, x + 1, x + 2, x + 3, x + 4) == 5) { for (int i = 0; i < 5; i++) v[k][i][r] = x[i]; v[k][5][r] = x[0] + x[1] + x[2] + x[3]; }
    else snprintf(bad[k], sizeof bad[k], "%s", s);
  }
  for (int k = 0; k < nk; k++) {
    if (bad[k][0]) { printf("%-30s %s", K[k].name, bad[k]); continue; }
    double q[6]; for (int i = 0; i < 6; i++) { qsort(v[k][i], 9, sizeof(double), by); q[i] = v[k][i][4]; }
    printf("%-30s %.2f %.2f %.2f %.2f = %.2f | %.2f\n", K[k].name, q[0], q[1], q[2], q[3], q[5], q[4]);
  }
}
