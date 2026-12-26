/* guard MB SECONDS cmd...: runs cmd, and kills it (its own process group alone) once the machine has MB less than at the start,
 * or after SECONDS. `systemd-run --scope` cannot limit anything here: a command stays in the station's own cgroup. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static long avail(void) {
  char line[128];
  long kb = -1;
  FILE *f = fopen("/proc/meminfo", "r");
  while (f && fgets(line, sizeof line, f)) if (sscanf(line, "MemAvailable: %ld", &kb) == 1) break;
  if (f) fclose(f);
  return kb / 1024;
}
int main(int argc, char **argv) {
  if (argc < 4) return 2;
  long most = atol(argv[1]), start = avail(), low = start;
  time_t end = time(NULL) + atol(argv[2]);
  pid_t me = getpid(), p = fork();
  if (p < 0) return 2;
  if (!p) {
    setpgid(0, 0);
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (getppid() != me) _exit(2);
    execvp(argv[3], argv + 3);
    perror(argv[3]);
    _exit(127);
  }
  setpgid(p, p);
  for (int st;;) {
    pid_t r = waitpid(p, &st, WNOHANG);
    if (r == p) {
      fprintf(stderr, "guard: %s %d, the machine had at most %ld MB less\n", WIFSIGNALED(st) ? "signal" : "exit", WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st), start - low);
      return WIFSIGNALED(st) ? 128 + WTERMSIG(st) : WEXITSTATUS(st);
    }
    long now = avail();
    if (now < low) low = now;
    const char *why = start - now > most ? "memory" : now < 3000 ? "machine nearly full" : time(NULL) > end ? "time" : NULL;
    if (why && p > 1) {
      kill(-p, SIGKILL);
      waitpid(p, &st, 0);
      fprintf(stderr, "guard: killed (%s): %ld MB less than at the start\n", why, start - now);
      return 125;
    }
    nanosleep(&(struct timespec){0, 20000000}, NULL);
  }
}
