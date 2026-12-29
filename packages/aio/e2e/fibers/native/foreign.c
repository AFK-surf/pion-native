/* A C library as tasks meet them: it keeps something for each thread, and it sleeps. */
#ifdef _WIN32
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <psapi.h>
#include <processsnapshot.h>
#else
#include <dirent.h>
#endif
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/vm_statistics.h>
#endif
static _Thread_local int32_t t_count;
int32_t foreign_count(void) { return ++t_count; }
/* An object of this library. As Pion lets go of it, it waits with what Pion itself sleeps with. That may hold up its thread, and nothing else: no other
   task counts there meanwhile, and nobody writes where the object lies. One below 64 waits until somebody says that it may go. */
extern void *pion_alloc(uint32_t size, uint16_t tag, void (*drop)(void *));
extern void pion_sleep_ms(void *world, int32_t ms);
#ifdef __MINGW32__ /* GNU ld has a weak function there only for the file that it is in. So `aio`'s own for an older runtime is not to be had here */
static int32_t pion_rc_in_drop(void) { return 0; }
#else
extern int32_t pion_rc_in_drop(void);
#endif
typedef struct { int64_t nr, not_nr; } thing;
static _Atomic int64_t g_gone, g_disturbed, g_told; /* `g_told`: so often the runtime knew that it lets go of something */
static _Atomic int32_t g_may[64];
static void thing_goes(void *at) {
  thing *t = at;
  int64_t nr = t->nr;
  int32_t was = t_count;
  if (pion_rc_in_drop()) atomic_fetch_add(&g_told, 1);
  do pion_sleep_ms(NULL, 1); while (nr < 64 && !atomic_load(&g_may[nr]));
  if (t_count != was || t->nr != nr || t->not_nr != ~nr) atomic_fetch_add(&g_disturbed, 1);
  atomic_fetch_add(&g_gone, 1);
}
void foreign_thing(int64_t nr, void *out) {
  thing *t = pion_alloc(sizeof *t, 4, thing_goes); /* 4: a struct */
  *t = (thing){nr, ~nr};
  memcpy(out, &t, sizeof t);
}
void foreign_may_go(int64_t nr) { t_count++; atomic_store(&g_may[nr], 1); }
int64_t foreign_things(int32_t what) { return what == 0 ? g_gone : what == 1 ? g_disturbed : g_told; }
int64_t foreign_thread(void) { return (int64_t)(intptr_t)&t_count; }
/* What a profiler does to find out who called whom: from one frame to the one before, until there is none. So many there are,
   or -1 when what stands there leads out of the stack. */
int32_t foreign_frames(void) {
  int32_t n = 0;
  for (uintptr_t *at = __builtin_frame_address(0), *next; at; at = next, n++) {
    next = (uintptr_t *)at[0];
    if (next && (next <= at || (uintptr_t)next % sizeof(void *) || next - at > (8 << 20) / (int)sizeof *at)) return -1;
  }
  return n;
}
/* More variables than a task has stack, and fewer. Only the last one on the way down is used, so nothing of the guard is touched
   unless the compiler has a function touch each page on its way. Clang must not know which one that is: with `--release` it
   would leave out all the others. */
static volatile int last;
int32_t foreign_too_wide(void) { volatile char room[10 << 20]; room[last] = 1; return room[last]; }
int32_t foreign_wide(void) { volatile char room[3 << 20]; room[last] = 1; return room[last]; }
/* Which GCC compiled this, and so the library's C part as well. 0 for any other compiler. */
int32_t foreign_gcc(void) {
#if defined(__GNUC__) && !defined(__clang__)
  return __GNUC__;
#else
  return 0;
#endif
}
/* 0: memory in KB, 1: address space in MB, 2: mappings, 3: descriptors, 4: threads, 5: threads that the system keeps, once there was a socket */
#ifdef _WIN32
/* The Windows thread pool can grow between counts. Its workers enter through
   ntdll. Ours enter through the C runtime or the program itself. */
static int64_t threads(int pool) {
  HANDLE me = GetCurrentProcess();
  HMODULE nt = GetModuleHandleW(L"ntdll.dll");
  HPSS snap;
  HPSSWALK walk;
  if (!nt || PssCaptureSnapshot(me, PSS_CAPTURE_THREADS, 0, &snap)) return -1;
  DWORD err = PssWalkMarkerCreate(NULL, &walk);
  int64_t n = 0;
  if (!err) {
    PSS_THREAD_ENTRY t;
    while (!(err = PssWalkSnapshot(snap, PSS_WALK_THREADS, walk, &t, sizeof t))) {
      MEMORY_BASIC_INFORMATION r;
      int system = t.Win32StartAddress && VirtualQuery(t.Win32StartAddress, &r, sizeof r) && r.AllocationBase == nt;
      if (system == pool) n++;
    }
    PssWalkMarkerFree(walk);
  }
  PssFreeSnapshot(me, snap);
  return err == ERROR_NO_MORE_ITEMS ? n : -1;
}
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
      if (r.State != MEM_FREE) n += what == 1 ? (int64_t)r.RegionSize : r.BaseAddress == r.AllocationBase;
    /* A mapping is what was reserved in one go: inside of that the system's heap takes and gives back pages as it likes, some
       twenty parts more or less each time. Each pool thread has a stack of the default size. */
    int64_t pool = threads(1);
    if (pool < 0) return -1;
    if (what == 2) return n - pool;
    ULONG_PTR lo, hi;
    GetCurrentThreadStackLimits(&lo, &hi);
    return (n - (int64_t)(hi - lo) * pool) >> 20;
  }
  if (what == 3) {
    DWORD all = 0;
    return GetProcessHandleCount(GetCurrentProcess(), &all) ? (int64_t)all : -1;
  }
  if (what == 5) return 1;
  return threads(0);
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
  if (what == 1 || what == 2) {
    mach_vm_address_t at = 0;
    for (;;) {
      natural_t depth = 0;
      mach_vm_size_t size;
      vm_region_submap_info_data_64_t r;
      mach_msg_type_number_t k = VM_REGION_SUBMAP_INFO_COUNT_64;
      kern_return_t e = mach_vm_region_recurse(me, &at, &size, &depth, (vm_region_recurse_info_t)&r, &k);
      if (e == KERN_INVALID_ADDRESS) return what == 1 ? n >> 20 : n;
      if (e != KERN_SUCCESS || !size || at + size <= at) return -1;
      /* malloc can keep another 128 MiB for medium blocks after all stacks have gone back.
         Leave it out of the address count only. Task stacks use anonymous mmap with no tag. */
      if (what == 2) n++;
      else if (r.user_tag != VM_MEMORY_MALLOC_MEDIUM) n += size;
      at += size;
    }
  }
  struct mach_task_basic_info i;
  mach_msg_type_number_t k = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(me, MACH_TASK_BASIC_INFO, (task_info_t)&i, &k)) return -1;
  return (int64_t)(i.resident_size >> 10);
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
