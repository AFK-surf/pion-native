// cpu <server cpus> <command...>: what it prints, and the processor time it took, in us
#define _GNU_SOURCE
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
int main(int c, char **v) {
  cpu_set_t s; CPU_ZERO(&s);
  for (char *p = strtok(v[1], ","); p; p = strtok(0, ",")) CPU_SET(atoi(p), &s);
  sched_setaffinity(0, sizeof s, &s);
  int pp[2]; if (pipe(pp)) return 1;
  pid_t pid = fork();
  if (!pid) { dup2(pp[1], 1); execv(v[2], v + 2); _exit(127); }
  close(pp[1]);
  char b[512]; ssize_t n = 0, k;
  while (n < 500 && (k = read(pp[0], b + n, 500 - (size_t)n)) > 0) n += k;
  b[n] = 0; char *e = strchr(b, '\n'); if (e) *e = 0;
  int st; struct rusage u; wait4(pid, &st, 0, &u);
  printf("%s cpu %ld exit %d\n", b, (u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1000000L + u.ru_utime.tv_usec + u.ru_stime.tv_usec, st);
}
