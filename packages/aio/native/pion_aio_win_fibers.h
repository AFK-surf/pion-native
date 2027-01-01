/* What tasks that are no threads (`Fibers`) need of Windows, beside the ring (`pion_aio_fiber_afd.h`): a word of its own for
 * each thread, the functions that not every compiler has a library for, a timer that is not as coarse as the system's clock, and
 * whether a stack of our own may be used at all. A part of `pion_aio.c`, included once. */
#include <winternl.h>
#include "pion_aio_win_threads.h"
#undef far /* names of 16-bit times that `windef.h` still takes for itself */
#undef near

/* ---- A thread's own words ----
 * GCC's `_Thread_local` is a call there that takes 20 ns, and each switch looks several times. Windows keeps 64 words in
 * the thread's own block, and 1024 more behind a pointer in there; `TlsAlloc` says which one is ours. */
enum { MY_TASK, MY_GROUP, MY_SCHED, MY_ASIDE, MY_FAR, MY_WOKE, MY_GATE, MY_HELM, MY_WORDS }; /* the last two: `pion_aio_gate.h` */
#define TEB_WORDS 0x1480
#define TEB_MORE_WORDS 0x1780
static DWORD g_words[MY_WORDS]; /* where each one is, from the beginning of the block, as if all were in a row there. Written before `main` */
static inline __attribute__((always_inline)) char *my_block(void) {
  char *teb;
  __asm__ volatile("movq %%gs:0x30, %0" : "=r"(teb)); /* each time anew: behind a wait it may be another thread's (`pion_aio_move.h`) */
  return teb;
}
static __attribute__((noinline)) int64_t far_word(DWORD at) { /* where one of the 1024 is at this thread */
  char *teb = my_block();
  DWORD n = (at - TEB_WORDS) / 8;
  void ***more = (void ***)(void *)(teb + TEB_MORE_WORDS);
  if (!*more && !TlsSetValue(n, NULL)) { fprintf(stderr, "aio: out of memory\n"); abort(); } /* that makes them */
  return (int64_t)((uintptr_t)(*more + (n - 64)) - (uintptr_t)teb);
}
/* From the beginning of the block, which is where `gs` begins. */
static inline __attribute__((always_inline)) int64_t my_place(int which) {
  DWORD at = g_words[which];
  return __builtin_expect(at < TEB_WORDS + 64 * 8, 1) ? at : far_word(at);
}
/* Whether that one is among the 1024, and takes a call. A function with that call in it saves registers for it each time, whether it is made or not. So what
 * only passes a message on asks this first, and leaves the rest to another function then. */
static inline __attribute__((always_inline)) int is_far(int which) { return __builtin_expect(g_words[which] >= TEB_WORDS + 64 * 8, 0); }
static inline __attribute__((always_inline)) void **near_word(int which) { return (void **)(void *)(my_block() + g_words[which]); } /* once that said no: without the call */
static inline __attribute__((always_inline)) void **my_word(int which) {
  int64_t at = my_place(which);
  return (void **)(void *)(my_block() + at);
}
static void words_take(void) {
  for (int i = 0; i < MY_WORDS; i++) {
    DWORD n = TlsAlloc();
    if (n == TLS_OUT_OF_INDEXES) { fprintf(stderr, "aio: this program has no thread-local words left\n"); abort(); }
    g_words[i] = TEB_WORDS + n * 8;
  }
}
#ifdef PION_AIO_TESTING
/* 1: as where the libraries of a program have taken all 64 words of the block. 0: as before. Only while there is no `Io`: then no thread has anything in a
 * word. It says whether each one is where Windows itself would look for it. */
int pion_aio_test_far_words(int on);
int pion_aio_test_far_words(int on) {
  static DWORD had[MY_WORDS], others[64];
  static int n;
  if (on) {
    DWORD at;
    while ((at = TlsAlloc()) < 64) others[n++] = at;
    TlsFree(at);
    memcpy(had, g_words, sizeof had);
    words_take();
  } else {
    for (int i = 0; i < MY_WORDS; i++) TlsFree((g_words[i] - TEB_WORDS) / 8);
    memcpy(g_words, had, sizeof had);
    while (n) TlsFree(others[--n]);
  }
  int there = 1;
  for (int i = 0; i < MY_WORDS; i++) {
    DWORD at = (g_words[i] - TEB_WORDS) / 8;
    there &= TlsSetValue(at, had) && *my_word(i) == had && TlsSetValue(at, NULL);
  }
  return there;
}
#endif

/* ---- Functions ---- */
typedef NTSTATUS(NTAPI *open_fn)(HANDLE *, ACCESS_MASK, OBJECT_ATTRIBUTES *, IO_STATUS_BLOCK *, LARGE_INTEGER *, ULONG, ULONG, ULONG, ULONG, void *, ULONG);
typedef NTSTATUS(NTAPI *ask_fn)(HANDLE, HANDLE, void *, void *, IO_STATUS_BLOCK *, ULONG, void *, ULONG, void *, ULONG);
typedef ULONG(NTAPI *error_fn)(NTSTATUS);
typedef NTSTATUS(NTAPI *packet_fn)(HANDLE *, ACCESS_MASK, OBJECT_ATTRIBUTES *);
typedef NTSTATUS(NTAPI *bind_fn)(HANDLE, HANDLE, HANDLE, void *, void *, NTSTATUS, ULONG_PTR, BOOLEAN *);
typedef NTSTATUS(NTAPI *unbind_fn)(HANDLE, BOOLEAN);
typedef BOOL(WINAPI *wait_fn)(volatile void *, void *, SIZE_T, DWORD);
typedef void(WINAPI *call_fn)(void *);
typedef BOOL(WINAPI *machine_fn)(HANDLE, USHORT *, USHORT *);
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
  machine_fn machine; /* `IsWow64Process2`, from Windows 10 on */
  notify_fn notify; /* `ProcessSocketNotifications`, from Windows 11 and Server 2022 on: `pion_aio_fiber_notes.h` */
} g_win;
static __attribute__((constructor)) void win_begin(void) {
  words_take();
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
  FIND(machine, base, "IsWow64Process2");
  FIND(notify, net, "ProcessSocketNotifications");
#undef FIND
}

/* ---- Timers ---- Waits of the system's own end with a tick of its clock, each 15.6 ms. */
static HANDLE timer_new(void) {
  HANDLE t = CreateWaitableTimerExW(NULL, NULL, 2 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
  return t ? t : CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS); /* before Windows 10 1803 */
}
static int timer_set(HANDLE t, int64_t wait) { /* in ns */
  LARGE_INTEGER due = {.QuadPart = -(wait + 99) / 100};
  return SetWaitableTimer(t, &due, 0, NULL, NULL, FALSE);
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
