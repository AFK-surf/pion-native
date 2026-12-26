/* CPU of taking a large block, filling it and giving it back. big KIND N: "R kind cpu_ms wall_ms" per round. */
#include "pion_rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
static double cpu(void) { FILETIME a, b, k, u; GetProcessTimes(GetCurrentProcess(), &a, &b, &k, &u);
  return (((uint64_t)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((uint64_t)u.dwHighDateTime << 32 | u.dwLowDateTime)) / 1e4; }
static double wall(void) { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return c.QuadPart * 1e3 / f.QuadPart; }
static double rss(void) { PROCESS_MEMORY_COUNTERS m; K32GetProcessMemoryInfo(GetCurrentProcess(), &m, sizeof m); return m.WorkingSetSize / 1048576.0; }
#else
#include <sys/resource.h>
#include <unistd.h>
static double cpu(void) { struct rusage r; getrusage(RUSAGE_SELF, &r);
  return (r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1e3 + (r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1e3; }
static double wall(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
#ifdef __APPLE__
#include <mach/mach.h>
static double rss(void) { task_vm_info_data_t i; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
  task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&i, &n); return i.phys_footprint / 1048576.0; }
#else
static double rss(void) { long a = 0, b = 0; FILE *f = fopen("/proc/self/statm", "r"); if (fscanf(f, "%ld %ld", &a, &b) != 2) b = 0; fclose(f);
  return b * (double)sysconf(_SC_PAGESIZE) / 1048576.0; }
#endif
#endif
#define K4 (3840u * 2160u * 4u) /* 31.6 MiB */
#define DCI (4096u * 2160u * 4u) /* 33.75 MiB */
#define M16 (16u << 20)
static char *take(uint32_t n) { char *p = pion_alloc_uninit(n, PION_TAG_STRUCT, NULL); memset(p, 90, n); __asm__ volatile("" : : "r"(p) : "memory"); return p; }
static void one(uint32_t n) { pion_rc_dec(take(n)); }
static int g_n;
static void worker(void *a) { (void)a; for (int i = 0; i < g_n; i++) one(K4); }
int main(int c, char **v) {
  const char *k = v[1]; int n = c > 2 ? atoi(v[2]) : 100; g_n = n; char *held = NULL;
  if (!strcmp(k, "rss")) {
    double a = rss(); char *p = take(K4); double b = rss(); pion_rc_dec(p); double d = rss(); pion_rt_trim(); double e = rss();
    printf("RSS %s start %.1f held %.1f freed %.1f trimmed %.1f MiB\n", v[3], a, b, d, e); return 0;
  }
  if (!strcmp(k, "keep")) held = take(K4);
  double c0 = cpu(), w0 = wall();
  if (!strcmp(k, "threads")) { void *s = pion_scope_begin(); for (int i = 0; i < 4; i++) pion_scope_spawn(s, worker, NULL); pion_scope_end(s); }
  else for (int i = 0; i < n; i++) {
    if (held) { memset(held, 90, K4); __asm__ volatile("" : : "r"(held) : "memory"); }
    else if (!strcmp(k, "one")) one(K4);
    else if (!strcmp(k, "dci")) one(DCI);
    else if (!strcmp(k, "zero")) pion_rc_dec(pion_bytes_new(K4));
    else if (!strcmp(k, "two")) { char *a = take(K4), *b = take(K4); pion_rc_dec(a); pion_rc_dec(b); }
    else if (!strcmp(k, "mix")) { one(K4); one(M16); one(M16 - 65536); }
    else if (!strcmp(k, "worst")) { one(DCI); char *a = take(M16), *b = take(M16); pion_rc_dec(a); pion_rc_dec(b); }
    else if (!strcmp(k, "four16")) { char *p[4]; for (int j = 0; j < 4; j++) p[j] = take(M16); for (int j = 0; j < 4; j++) pion_rc_dec(p[j]); }
    else if (!strcmp(k, "small")) one(1u << 20);
    else return 2;
  }
  printf("R %s %s %.4f %.4f\n", v[3], k, (cpu() - c0) / n, (wall() - w0) / n);
  return 0;
}
