/* A C library as tasks meet them: it keeps something for each thread, and it sleeps. */
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
static _Thread_local int32_t t_count;
int32_t foreign_count(void) { return ++t_count; }
int32_t foreign_nap(int32_t ms) {
  struct timespec t = {ms / 1000, ms % 1000 * 1000000L};
  errno = 0;
  while (nanosleep(&t, &t) && errno == EINTR) {}
  return ms;
}
/* 0: memory in KB, 1: address space in MB, 2: mappings, 3: descriptors, 4: threads */
int64_t foreign_use(int32_t what) {
  char line[512];
  int64_t n = 0;
  if (what == 3) {
    DIR *d = opendir("/proc/self/fd");
    while (d && readdir(d)) n++;
    if (d) closedir(d);
    return n;
  }
  FILE *f = fopen(what == 2 ? "/proc/self/maps" : "/proc/self/status", "r");
  const char *key = what == 0 ? "VmRSS:" : what == 1 ? "VmSize:" : "Threads:";
  while (f && fgets(line, sizeof line, f)) {
    if (what == 2) n++;
    else if (!strncmp(line, key, strlen(key))) sscanf(line + strlen(key), "%ld", &n);
  }
  if (f) fclose(f);
  return what == 1 ? n / 1024 : n;
}
