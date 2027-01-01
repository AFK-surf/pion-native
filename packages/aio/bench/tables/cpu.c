/* cpu COMMAND ARGUMENTS..: the first line that it printed, and the processor time that it took, in us */
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char **argv) {
  int p[2], how;
  char said[512];
  struct rusage u;
  if (argc < 2 || pipe(p)) return 2;
  pid_t child = fork();
  if (child < 0) return 2;
  if (!child) {
    dup2(p[1], 1);
    close(p[0]);
    close(p[1]);
    execv(argv[1], argv + 1);
    _exit(127);
  }
  close(p[1]);
  size_t had = 0;
  for (ssize_t n; had < sizeof said - 1 && (n = read(p[0], said + had, sizeof said - 1 - had)) > 0;) had += (size_t)n;
  said[had] = 0;
  said[strcspn(said, "\n")] = 0;
  if (wait4(child, &how, 0, &u) != child || how) return 1;
  printf("%s cpu %ld\n", said, (long)(u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1000000 + (long)(u.ru_utime.tv_usec + u.ru_stime.tv_usec));
  return 0;
}
