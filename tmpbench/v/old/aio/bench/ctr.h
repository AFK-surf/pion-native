#include <linux/perf_event.h>
/* syscalls (tracepoint id in $SYSID), user and kernel instructions of a process
 * and its later threads */
static int ctrs[3];
static int ctr_one(uint32_t type, uint64_t cfg, int no_u, int no_k, pid_t pid) {
  struct perf_event_attr a;
  memset(&a, 0, sizeof a);
  a.type = type;
  a.size = sizeof a;
  a.config = cfg;
  a.inherit = 1;
  a.exclude_user = (unsigned)no_u;
  a.exclude_kernel = (unsigned)no_k;
  a.exclude_hv = 1;
  a.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
  return (int)syscall(__NR_perf_event_open, &a, pid, -1, -1, 0);
}
static void ctr_open(pid_t pid) {
  const char *id = getenv("SYSID");
  ctrs[0] = id ? ctr_one(PERF_TYPE_TRACEPOINT, strtoull(id, 0, 10), 0, 0, pid) : -1;
  ctrs[1] = ctr_one(PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS, 0, 1, pid);
  ctrs[2] = ctr_one(PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS, 1, 0, pid);
}
static void ctr_read(double *v) {
  for (int i = 0; i < 3; i++) {
    uint64_t x[3];
    v[i] = -1;
    if (ctrs[i] >= 0 && read(ctrs[i], x, 24) == 24 && x[2]) v[i] = (double)x[0] * ((double)x[1] / (double)x[2]);
  }
}
static void ctr_print(const double *a, const double *b, double n) {
  for (int i = 0; i < 3; i++) printf("\t%.3f", a[i] < 0 && b[i] < 0 ? -1.0 : (b[i] - (a[i] < 0 ? 0 : a[i])) / n);
}
