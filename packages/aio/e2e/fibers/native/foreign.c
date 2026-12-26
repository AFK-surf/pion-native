/* A C library as tasks meet them: it keeps something for each thread, and it sleeps. */
#ifdef _WIN32
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#endif
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif
static _Thread_local int32_t t_count;
int32_t foreign_count(void) { return ++t_count; }
int64_t foreign_thread(void) { return (int64_t)(intptr_t)&t_count; }
/* 0: memory in KB, 1: address space in MB, 2: mappings, 3: descriptors, 4: threads, 5: cores for tasks, 0 for any number */
#ifdef _WIN32
int32_t foreign_nap(int32_t ms) { Sleep((DWORD)ms); return ms; }
int64_t foreign_use(int32_t what) {
  int64_t n = 0;
  if (what == 0) {
    PROCESS_MEMORY_COUNTERS i;
    return K32GetProcessMemoryInfo(GetCurrentProcess(), &i, sizeof i) ? (int64_t)(i.PagefileUsage >> 10) : -1;
  }
  if (what == 1 || what == 2) {
    MEMORY_BASIC_INFORMATION r;
    for (char *at = NULL; VirtualQuery(at, &r, sizeof r); at = (char *)r.BaseAddress + r.RegionSize)
      if (r.State != MEM_FREE) n += what == 1 ? (int64_t)r.RegionSize : 1;
    return what == 1 ? n >> 20 : n;
  }
  if (what == 3) {
    DWORD all = 0;
    return GetProcessHandleCount(GetCurrentProcess(), &all) ? (int64_t)all : -1;
  }
  if (what == 5) return 1;
  THREADENTRY32 e = {.dwSize = sizeof e};
  HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  for (BOOL is = Thread32First(all, &e); is; is = Thread32Next(all, &e)) n += e.th32OwnerProcessID == GetCurrentProcessId();
  CloseHandle(all);
  return n;
}
#else
int32_t foreign_nap(int32_t ms) {
  struct timespec t = {ms / 1000, ms % 1000 * 1000000L};
  errno = 0;
  while (nanosleep(&t, &t) && errno == EINTR) {}
  return ms;
}
int64_t foreign_use(int32_t what) {
  char line[512];
  int64_t n = 0;
  if (what == 5) return 0;
  if (what == 3) {
    DIR *d = opendir("/dev/fd");
    while (d && readdir(d)) n++;
    if (d) closedir(d);
    return n;
  }
#ifdef __APPLE__
  (void)line;
  task_t me = mach_task_self();
  if (what == 4) {
    thread_act_array_t all;
    mach_msg_type_number_t k = 0;
    if (task_threads(me, &all, &k)) return -1;
    for (mach_msg_type_number_t i = 0; i < k; i++) mach_port_deallocate(me, all[i]);
    vm_deallocate(me, (vm_address_t)all, k * sizeof *all);
    return k;
  }
  if (what == 2) {
    vm_address_t at = 0;
    for (vm_size_t size = 0;; at += size, n++) {
      vm_region_basic_info_data_64_t r;
      mach_msg_type_number_t k = VM_REGION_BASIC_INFO_COUNT_64;
      mach_port_t object;
      if (vm_region_64(me, &at, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&r, &k, &object)) return n;
    }
  }
  struct mach_task_basic_info i;
  mach_msg_type_number_t k = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(me, MACH_TASK_BASIC_INFO, (task_info_t)&i, &k)) return -1;
  return (int64_t)(what ? i.virtual_size >> 20 : i.resident_size >> 10);
#else
  FILE *f = fopen(what == 2 ? "/proc/self/maps" : "/proc/self/status", "r");
  const char *key = what == 0 ? "VmRSS:" : what == 1 ? "VmSize:" : "Threads:";
  while (f && fgets(line, sizeof line, f)) {
    if (what == 2) n++;
    else if (!strncmp(line, key, strlen(key))) sscanf(line + strlen(key), "%ld", &n);
  }
  if (f) fclose(f);
  return what == 1 ? n / 1024 : n;
#endif
}
#endif
