// Linux peak-RSS trampoline for bench_compare.py: rss_spawn OUT PROG ARGS...
//
// Linux keeps a process's peak RSS across execve (the old address space's high-water mark is
// folded into the new image's), so a program spawned straight from the Python runner reports at
// least the runner's own RSS. This process is small after its own exec; the program it forks
// starts from that small image, so wait4 here reads the program's real peak RSS. It writes
// "maxrss_kib utime_us stime_us" to OUT and exits with the program's status.
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: rss_spawn OUT PROG [ARGS...]\n");
        return 2;
    }
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 2;
    }
    if (pid == 0) {
        execv(argv[2], argv + 2);
        perror("execv");
        _exit(127);
    }
    int status = 0;
    struct rusage ru;
    while (wait4(pid, &status, 0, &ru) < 0) {
        if (errno != EINTR) {
            perror("wait4");
            return 2;
        }
    }
    FILE *f = fopen(argv[1], "w");
    if (f == NULL) {
        perror("fopen");
        return 2;
    }
    fprintf(f, "%ld %lld %lld\n", ru.ru_maxrss,
            (long long)ru.ru_utime.tv_sec * 1000000LL + ru.ru_utime.tv_usec,
            (long long)ru.ru_stime.tv_sec * 1000000LL + ru.ru_stime.tv_usec);
    fclose(f);
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
}
