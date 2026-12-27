/* What tasks that are no threads (`Fibers`) need of Windows, beside the ring (`pion_aio_fiber_afd.h`): a word of its own for
 * each thread, the functions that not every compiler has a library for, and whether a stack of our own may be used at all.
 * A part of `pion_aio.c`, included once. */
#include <winternl.h>
#include "pion_aio_win_threads.h"
#undef far /* names of 16-bit times that `windef.h` still takes for itself */
#undef near

/* ---- A thread's own words ----
 * GCC's `_Thread_local` is a call there that takes 20 ns, and each switch looks several times. Windows keeps 64 words in
 * the thread's own block, and 1024 more behind a pointer in there; `TlsAlloc` says which one is ours. */
enum { MY_TASK, MY_GROUP, MY_SCHED, MY_ASIDE, MY_FAR, MY_WORDS };
static DWORD g_words[MY_WORDS]; /* written before `main` */
#define TEB_WORDS 0x1480
#define TEB_MORE_WORDS 0x1780
static __attribute__((noinline)) void **far_word(char *teb, DWORD at) {
  void ***more = (void ***)(void *)(teb + TEB_MORE_WORDS);
  if (!*more && !TlsSetValue(at, NULL)) { fprintf(stderr, "aio: out of memory\n"); abort(); } /* that makes them */
  return *more + (at - 64);
}
static inline __attribute__((always_inline)) char *my_block(void) {
  char *teb;
  __asm__ volatile("movq %%gs:0x30, %0" : "=r"(teb)); /* each time anew: behind a wait it may be another thread's (`pion_aio_move.h`) */
  return teb;
}
static inline __attribute__((always_inline)) void **my_word(int which) {
  char *teb = my_block();
  DWORD at = g_words[which];
  return __builtin_expect(at < 64, 1) ? (void **)(void *)(teb + TEB_WORDS) + at : far_word(teb, at);
}

/* ---- Functions ---- */
typedef NTSTATUS(NTAPI *open_fn)(HANDLE *, ACCESS_MASK, OBJECT_ATTRIBUTES *, IO_STATUS_BLOCK *, LARGE_INTEGER *, ULONG, ULONG, ULONG, ULONG, void *, ULONG);
typedef NTSTATUS(NTAPI *ask_fn)(HANDLE, HANDLE, void *, void *, IO_STATUS_BLOCK *, ULONG, void *, ULONG, void *, ULONG);
typedef ULONG(NTAPI *error_fn)(NTSTATUS);
typedef NTSTATUS(NTAPI *packet_fn)(HANDLE *, ACCESS_MASK, OBJECT_ATTRIBUTES *);
typedef NTSTATUS(NTAPI *bind_fn)(HANDLE, HANDLE, HANDLE, void *, void *, NTSTATUS, ULONG_PTR, BOOLEAN *);
typedef NTSTATUS(NTAPI *unbind_fn)(HANDLE, BOOLEAN);
typedef BOOL(WINAPI *wait_fn)(volatile void *, void *, SIZE_T, DWORD);
typedef void(WINAPI *call_fn)(void *);
typedef struct note { /* SOCK_NOTIFY_REGISTRATION, which not every compiler has, nor the function */
  SOCKET socket;
  int64_t key; /* of a pointer's size */
  UINT16 events;
  UINT8 op, trigger;
  DWORD result;
} note;
typedef DWORD(WINAPI *notify_fn)(HANDLE, UINT32, note *, UINT32, ULONG, OVERLAPPED_ENTRY *, UINT32 *);
static struct {
  open_fn open;
  ask_fn ask;
  error_fn error;
  packet_fn packet; /* these three, from Windows 10 on, let a timer end the wait for a port */
  bind_fn bind;
  unbind_fn unbind;
  wait_fn wait;     /* `WaitOnAddress` and `WakeByAddressSingle` */
  call_fn call;
  notify_fn notify; /* `ProcessSocketNotifications`, from Windows 11 and Server 2022 on: `pion_aio_fiber_notes.h` */
} g_win;
static __attribute__((constructor)) void win_begin(void) {
  for (int i = 0; i < MY_WORDS; i++)
    if ((g_words[i] = TlsAlloc()) == TLS_OUT_OF_INDEXES) { fprintf(stderr, "aio: this program has no thread-local words left\n"); abort(); }
  HMODULE nt = GetModuleHandleW(L"ntdll.dll"), base = GetModuleHandleW(L"kernelbase.dll"), net = GetModuleHandleW(L"ws2_32.dll");
  FARPROC f;
#define FIND(to, from, name) (f = from ? GetProcAddress(from, name) : NULL, memcpy(&g_win.to, &f, sizeof f))
  FIND(open, nt, "NtCreateFile");
  FIND(ask, nt, "NtDeviceIoControlFile");
  FIND(error, nt, "RtlNtStatusToDosError");
  FIND(packet, nt, "NtCreateWaitCompletionPacket");
  FIND(bind, nt, "NtAssociateWaitCompletionPacket");
  FIND(unbind, nt, "NtCancelWaitCompletionPacket");
  FIND(wait, base, "WaitOnAddress");
  FIND(call, base, "WakeByAddressSingle");
  FIND(notify, net, "ProcessSocketNotifications");
#undef FIND
}

/* ---- Stacks ----
 * Where a program has the processor keep a second list of its calls, no other stack may be put in place of a thread's. */
static int stacks_forbidden(void) {
  DWORD flags = 0;
  return GetProcessMitigationPolicy(GetCurrentProcess(), (PROCESS_MITIGATION_POLICY)15 /* ProcessUserShadowStackPolicy */, &flags, sizeof flags) && (flags & 1);
}
/* What the thread itself counts for its time, in ns: `GetThreadTimes` goes on only each 15.6 ms. The cycles are those of
 * `rdtsc`, whose length shows against the clock since the program began. */
static uint64_t g_cycles_from;
static int64_t g_ns_from;
static __attribute__((constructor)) void cycles_begin(void) {
  g_ns_from = now_ns();
  g_cycles_from = __builtin_ia32_rdtsc();
}
static int64_t thread_ns(void) {
  ULONG64 mine = 0;
  if (QueryThreadCycleTime(GetCurrentThread(), &mine) && mine) {
    uint64_t all = __builtin_ia32_rdtsc() - g_cycles_from;
    return (int64_t)((double)mine * (double)(now_ns() - g_ns_from) / (double)(all ? all : 1));
  }
  FILETIME a, b, k, u;
  if (!GetThreadTimes(GetCurrentThread(), &a, &b, &k, &u)) return 0;
  return (int64_t)((((uint64_t)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((uint64_t)u.dwHighDateTime << 32 | u.dwLowDateTime)) * 100);
}
