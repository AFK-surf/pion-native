/* A prototype: tasks on stacks of their own on Windows, by the system's fibers or by a jump of our own, over one
 * completion port. wf switch|make|mem|deep|crash|echo ... */
#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <psapi.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef SOMAXCONN_HINT
#define SOMAXCONN_HINT(b) (-(b))
#endif
#define NOIN __attribute__((noinline))
static void die(const char *s) { fprintf(stderr, "%s: %lu %d\n", s, GetLastError(), WSAGetLastError()); exit(3); }
static double now(void) { LARGE_INTEGER t, f; QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f); return (double)t.QuadPart / (double)f.QuadPart; }

/* ---- our own ---- What Windows knows of a stack stands in the thread's block (TEB): where it begins, how far it is
 * committed, where its memory starts, what is kept back for the end. All of that goes along, so the kernel grows this
 * stack at its guard page, and tells of its end, as it does for a thread's. */
typedef struct { void *sp, *bp, *ip, *base, *limit, *low; uint64_t kept; } place;
#if defined(__x86_64__)
static __attribute__((noinline)) void jump(place *from, place *to) {
  __asm__ volatile(
      "leaq 1f(%%rip), %%rax\n\t"
      "movq %%rsp, 0(%%rdi)\n\tmovq %%rbp, 8(%%rdi)\n\tmovq %%rax, 16(%%rdi)\n\t"
      "movq %%gs:0x10, %%rax\n\tmovq %%rax, 32(%%rdi)\n\t"
      "movl %%gs:0x1748, %%eax\n\tmovq %%rax, 48(%%rdi)\n\t"
      "movq 24(%%rsi), %%rax\n\tmovq 32(%%rsi), %%rcx\n\tmovq 40(%%rsi), %%rdx\n\tmovq 48(%%rsi), %%r8\n\t"
      "movq %%rax, %%gs:0x8\n\tmovq %%rcx, %%gs:0x10\n\tmovq %%rdx, %%gs:0x1478\n\tmovl %%r8d, %%gs:0x1748\n\t"
      "movq 0(%%rsi), %%rsp\n\tmovq 8(%%rsi), %%rbp\n\tjmpq *16(%%rsi)\n"
      "1:\tendbr64\n"
      : "+D"(from), "+S"(to)
      :
      : "rax", "rbx", "rcx", "rdx", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "xmm0", "xmm1", "xmm2", "xmm3",
        "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "cc", "memory");
}
#elif defined(__aarch64__)
static __attribute__((noinline)) void jump(place *from, place *to) {
  register place *a __asm__("x0") = from;
  register place *b __asm__("x1") = to;
  __asm__ volatile(
      "adr x17, 1f\n\tmov x16, sp\n\tstp x16, x29, [x0]\n\tstr x17, [x0, #16]\n\t"
      "ldr x2, [x18, #0x10]\n\tstr x2, [x0, #32]\n\tldr w2, [x18, #0x1748]\n\tstr x2, [x0, #48]\n\t"
      "ldp x2, x3, [x1, #24]\n\tldp x4, x5, [x1, #40]\n\t"
      "str x2, [x18, #8]\n\tstr x3, [x18, #0x10]\n\tstr x4, [x18, #0x1478]\n\tstr w5, [x18, #0x1748]\n\t"
      "ldp x16, x29, [x1]\n\tldr x17, [x1, #16]\n\tmov sp, x16\n\tbr x17\n"
      "1:\thint #36\n"
      : "+r"(a), "+r"(b)
      :
      : "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x19", "x20",
        "x21", "x22", "x23", "x24", "x25", "x26", "x27", "x28", "x30", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8",
        "v9", "v10", "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25",
        "v26", "v27", "v28", "v29", "v30", "v31", "cc", "memory");
}
#endif
static char *teb(void) { return (char *)NtCurrentTeb(); }

/* ---- a task ---- */
enum { SYS, SYSNF, OWN };
static int g_how;
typedef struct fib fib;
struct fib {
  OVERLAPPED ov;
  void *sys;
  place at;
  void (*f)(void *);
  void *with;
  fib *next;
  DWORD got;
  int over;
};
static fib g_first, *g_cur = &g_first;
/* How numbers are rounded, which a call keeps. */
static uint64_t fp_now(void) {
#ifdef __aarch64__
  uint64_t v;
  __asm__ volatile("mrs %0, fpcr" : "=r"(v));
  return v;
#else
  uint32_t sse;
  uint16_t x87;
  __asm__ volatile("stmxcsr %0\n\tfnstcw %1" : "=m"(sse), "=m"(x87));
  return (uint64_t)x87 << 32 | (sse & ~0x3fu);
#endif
}
static void fp_set(uint64_t v) {
#ifdef __aarch64__
  __asm__ volatile("msr fpcr, %0" : : "r"(v));
#else
  uint32_t sse = (uint32_t)v;
  uint16_t x87 = (uint16_t)(v >> 32);
  __asm__ volatile("ldmxcsr %0\n\tfldcw %1" : : "m"(sse), "m"(x87));
#endif
}
static NOIN void fgo(fib *to) {
  fib *me = g_cur;
  g_cur = to;
  if (g_how == OWN) {
    uint64_t fp = fp_now();
    jump(&me->at, &to->at);
    if (fp_now() != fp) fp_set(fp);
  }
  else SwitchToFiber(to->sys);
}
static void first(void) {
  if (g_how == OWN) {
    g_first.at.base = *(void **)(teb() + 8);
    g_first.at.low = *(void **)(teb() + 0x1478);
  } else if (!(g_first.sys = ConvertThreadToFiberEx(NULL, g_how == SYS ? FIBER_FLAG_FLOAT_SWITCH : 0))) die("ConvertThreadToFiberEx");
}
static void run(void) {
  fib *me = g_cur;
  me->f(me->with);
  abort(); /* a task never comes back here in this prototype */
}
static VOID WINAPI run_sys(void *v) { (void)v; run(); }
static fib *make(void (*f)(void *), void *with, size_t commit, size_t reserve) {
  fib *b = calloc(1, sizeof *b);
  if (!b) die("calloc");
  b->f = f;
  b->with = with;
  if (g_how != OWN) {
    if (!(b->sys = CreateFiberEx(commit, reserve, g_how == SYS ? FIBER_FLAG_FLOAT_SWITCH : 0, run_sys, b))) die("CreateFiberEx");
    return b;
  }
  char *low = VirtualAlloc(NULL, reserve, MEM_RESERVE, PAGE_READWRITE), *top = low + reserve, *limit = top - commit;
  if (!low || !VirtualAlloc(limit - 4096, commit + 4096, MEM_COMMIT, PAGE_READWRITE)) die("VirtualAlloc");
  DWORD was;
  if (!VirtualProtect(limit - 4096, 4096, PAGE_READWRITE | PAGE_GUARD, &was)) die("VirtualProtect");
  void **sp = (void **)(top - 64) - 1; /* as behind a call; the place it came from is 0, and there whoever walks the stack stops */
#ifdef __aarch64__
  sp--;
#endif
  *sp = NULL;
  b->at = (place){.sp = sp, .ip = (void *)run, .base = top, .limit = limit, .low = low};
  return b;
}
static void drop(fib *b) {
  if (g_how == OWN) VirtualFree(b->at.low, 0, MEM_RELEASE);
  else DeleteFiber(b->sys);
  free(b);
}

/* ---- switch ---- */
static int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static fib *g_ring[5001];
static int g_n;
static void around(void *v) { for (intptr_t i = (intptr_t)v;;) fgo(g_ring[(i + 1) % g_n]); }
static void do_switch(int n) {
  first();
  g_n = n;
  g_ring[0] = &g_first;
  for (int i = 1; i < n; i++) g_ring[i] = make(around, (void *)(intptr_t)i, 4096, 1 << 18);
  double t[9];
  long rounds = 20000000 / n;
  for (int k = -1; k < 9; k++) {
    double a = now();
    for (long i = 0; i < rounds; i++) fgo(g_ring[1]);
    if (k >= 0) t[k] = (now() - a) * 1e9 / ((double)rounds * n);
  }
  qsort(t, 9, sizeof *t, cmp);
  printf("switch how %d among %d: %.1f ns (%.1f..%.1f)\n", g_how, n, t[4], t[0], t[8]);
}

/* ---- making one ---- */
static void once(void *v) { (void)v; for (;;) fgo(&g_first); }
static void do_make(void) {
  first();
  double t[9];
  for (int k = 0; k < 9; k++) {
    double a = now();
    for (int i = 0; i < 5000; i++) { fib *b = make(once, NULL, 4096, 1 << 18); fgo(b); drop(b); }
    t[k] = (now() - a) * 1e6 / 5000;
  }
  qsort(t, 9, sizeof *t, cmp);
  printf("make+run+drop how %d: %.1f us\n", g_how, t[4]);
}

/* ---- memory ---- */
static NOIN void uses(int kb) {
  volatile char room[4096];
  room[0] = room[4095] = (char)kb;
  if (kb > 4) uses(kb - 4);
  room[1] = 1;
}
static int g_kb;
static void sits(void *v) {
  char s[64];
  snprintf(s, sizeof s, "%p %g", v, 1.5); /* the C runtime makes what it keeps for a thread, or for a fiber */
  if (g_kb) uses(g_kb);
  for (;;) fgo(&g_first);
}
static DWORD WINAPI sits_thread(void *v) {
  char s[64];
  snprintf(s, sizeof s, "%p %g", v, 1.5);
  if (g_kb) uses(g_kb);
  InterlockedIncrement((volatile LONG *)&g_n);
  Sleep(INFINITE);
  return 0;
}
static void mem(double *priv, double *work, double *all) {
  PROCESS_MEMORY_COUNTERS_EX m = {.cb = sizeof m};
  PERFORMANCE_INFORMATION p = {.cb = sizeof p};
  GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&m, sizeof m);
  GetPerformanceInfo(&p, sizeof p);
  *priv = (double)m.PrivateUsage;
  *work = (double)m.WorkingSetSize;
  *all = (double)p.CommitTotal * (double)p.PageSize;
}
static void do_mem(int threads, int kb) {
  double a[3], b[3];
  int n = 5000;
  g_kb = kb;
  if (!threads) first();
  mem(a, a + 1, a + 2);
  double t = now();
  for (int i = 0; i < n; i++) {
    if (threads) {
      HANDLE h = CreateThread(NULL, 1 << 18, sits_thread, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
      if (!h) die("CreateThread");
      CloseHandle(h);
    } else fgo(make(sits, NULL, 4096, 1 << 18));
  }
  while (threads && g_n < n) Sleep(1);
  t = now() - t;
  mem(b, b + 1, b + 2);
  printf("mem %s %d, %d KB used: private %.1f KB, working set %.1f KB, whole system's commit %.1f KB each; %.1f us to begin one\n",
         threads ? "thread" : "how", g_how, kb, (b[0] - a[0]) / n / 1024, (b[1] - a[1]) / n / 1024, (b[2] - a[2]) / n / 1024, t * 1e6 / n);
}

/* ---- the end of a stack, and a crash ---- */
static LONG CALLBACK told(EXCEPTION_POINTERS *e) {
  if (e->ExceptionRecord->ExceptionCode != (DWORD)EXCEPTION_STACK_OVERFLOW) return EXCEPTION_CONTINUE_SEARCH;
  static const char s[] = "told: a task has used up its stack\n";
  DWORD n;
  WriteFile(GetStdHandle(STD_ERROR_HANDLE), s, sizeof s - 1, &n, NULL);
  TerminateProcess(GetCurrentProcess(), 77);
  return EXCEPTION_CONTINUE_SEARCH;
}
static volatile int g_deep;
static NOIN int deeper(int n) {
  volatile char room[1000];
  room[n % 1000] = (char)n;
  g_deep = n;
  return deeper(n + 1) + room[n % 1000];
}
static NOIN int wide(int n) { /* one frame far beyond the guard page: the compiler has to touch each page */
  volatile char room[1 << 20];
  room[n] = 1;
  return room[n];
}
static int g_wide, g_handled;
static void ends(void *v) {
  (void)v;
  ULONG kept = 16384;
  if (g_handled) SetThreadStackGuarantee(&kept);
  if (g_wide) wide(5);
  else deeper(0);
}
static NOIN void crash_c(int *p) { *p = 1; }
static NOIN void crash_b(int *p) { crash_c(p); g_deep++; }
static NOIN void crash_a(int *p) { crash_b(p); g_deep++; }
static NOIN void walk_b(void) {
  void *at[32];
  int n = CaptureStackBackTrace(0, 32, at, NULL);
  printf("walk how %d: %d frames, the last ones in this program: %d\n", g_how, n, n > 0 && (char *)at[n - 1] != NULL);
  fflush(stdout);
}
static NOIN void walk_a(void) { walk_b(); g_deep++; }
static void crashes(void *v) { walk_a(); crash_a(v); }

/* ---- echo ---- */
static HANDLE g_port;
static fib *g_ready, **g_last = &g_ready;
static OVERLAPPED_ENTRY g_ends[64];
static long long g_switches, g_asks;
static void ready(fib *b) { b->next = NULL; *g_last = b; g_last = &b->next; }
static void ask(DWORD wait) {
  ULONG n = 0;
  g_asks++;
  if (!GetQueuedCompletionStatusEx(g_port, g_ends, 64, &n, wait, FALSE)) { if (GetLastError() == WAIT_TIMEOUT) return; die("port"); }
  for (ULONG i = 0; i < n; i++) {
    fib *b = CONTAINING_RECORD(g_ends[i].lpOverlapped, fib, ov);
    b->got = g_ends[i].lpOverlapped->Internal ? 0 : g_ends[i].dwNumberOfBytesTransferred;
    ready(b);
  }
}
static void park(void) {
  static int turn;
  if (++turn >= 64) { turn = 0; ask(0); }
  while (!g_ready) { turn = 0; ask(INFINITE); }
  fib *b = g_ready;
  if (!(g_ready = b->next)) g_last = &g_ready;
  g_switches++;
  if (b != g_cur) fgo(b);
}
static void serves(void *v) {
  SOCKET s = (SOCKET)v;
  char buf[512];
  for (fib *me = g_cur;;) {
    WSABUF w = {sizeof buf, buf};
    DWORD n = 0, flags = 0;
    memset(&me->ov, 0, sizeof me->ov);
    if (WSARecv(s, &w, 1, &n, &flags, &me->ov, NULL) == 0) { me->got = n; ready(me); park(); }
    else if (WSAGetLastError() == WSA_IO_PENDING) park();
    else break;
    if (!(w.len = me->got)) break;
    memset(&me->ov, 0, sizeof me->ov);
    if (WSASend(s, &w, 1, &n, 0, &me->ov, NULL)) { if (WSAGetLastError() != WSA_IO_PENDING) break; park(); }
  }
  closesocket(s);
  ExitProcess(0); /* the first one that goes ends all */
}
static DWORD WINAPI serves_thread(void *v) {
  SOCKET s = (SOCKET)v;
  char buf[512];
  for (int n; (n = recv(s, buf, sizeof buf, 0)) > 0 && send(s, buf, n, 0) == n;) {}
  ExitProcess(0);
}
static void server(int threads, int n, int port) {
  SOCKET l = WSASocketW(AF_INET, SOCK_STREAM, 0, NULL, 0, WSA_FLAG_OVERLAPPED);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((u_short)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  if (bind(l, (void *)&a, sizeof a) || listen(l, SOMAXCONN_HINT(8192))) die("listen");
  if (!threads) { first(); g_port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1); }
  for (int i = 0; i < n; i++) {
    SOCKET s = accept(l, NULL, NULL);
    if (s == INVALID_SOCKET) die("accept");
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (char *)&one, sizeof one);
    if (threads) {
      HANDLE h = CreateThread(NULL, 1 << 18, serves_thread, (void *)s, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
      if (!h) die("CreateThread");
      CloseHandle(h);
    } else {
      if (!CreateIoCompletionPort((HANDLE)s, g_port, 0, 0)) die("to the port");
      SetFileCompletionNotificationModes((HANDLE)s, FILE_SKIP_COMPLETION_PORT_ON_SUCCESS | FILE_SKIP_SET_EVENT_ON_HANDLE);
      ready(make(serves, (void *)s, 4096, 1 << 18));
    }
  }
  if (threads) Sleep(INFINITE);
  park();
}
typedef struct { OVERLAPPED ov; SOCKET s; double at; int phase; char buf[64]; } cl;
static volatile LONG g_on;
typedef struct { cl *c; int n; long long done; uint32_t *hist; } part;
#define HIST 200000 /* of 10 us */
static void csend(cl *c) {
  WSABUF w = {64, c->buf};
  c->at = now();
  memset(&c->ov, 0, sizeof c->ov);
  c->phase = 0;
  if (WSASend(c->s, &w, 1, NULL, 0, &c->ov, NULL) && WSAGetLastError() != WSA_IO_PENDING) die("client send");
}
static void crecv(cl *c) {
  WSABUF w = {64, c->buf};
  DWORD flags = 0;
  memset(&c->ov, 0, sizeof c->ov);
  c->phase = 1;
  if (WSARecv(c->s, &w, 1, NULL, &flags, &c->ov, NULL) && WSAGetLastError() != WSA_IO_PENDING) die("client recv");
}
static DWORD WINAPI client(void *v) {
  part *p = v;
  HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
  for (int i = 0; i < p->n; i++) if (!CreateIoCompletionPort((HANDLE)p->c[i].s, port, 0, 0)) die("client port");
  for (int i = 0; i < p->n; i++) csend(&p->c[i]);
  OVERLAPPED_ENTRY e[64];
  while (g_on < 2) {
    ULONG n;
    if (!GetQueuedCompletionStatusEx(port, e, 64, &n, 1000, FALSE)) continue;
    for (ULONG i = 0; i < n; i++) {
      cl *c = CONTAINING_RECORD(e[i].lpOverlapped, cl, ov);
      if (!e[i].dwNumberOfBytesTransferred) die("client: the server is gone");
      if (c->phase == 0) { crecv(c); continue; }
      if (g_on == 1) {
        int us = (int)((now() - c->at) * 1e5);
        p->hist[us < HIST ? us : HIST - 1]++;
        p->done++;
      }
      csend(c);
    }
  }
  return 0;
}
static double cpu_of(HANDLE h) {
  FILETIME a, b, k, u;
  GetProcessTimes(h, &a, &b, &k, &u);
  return (double)(((uint64_t)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((uint64_t)u.dwHighDateTime << 32 | u.dwLowDateTime)) / 1e7;
}
static HANDLE start(const char *args, DWORD mask) {
  char self[600], line[700];
  GetModuleFileNameA(NULL, self, sizeof self);
  snprintf(line, sizeof line, "\"%s\" %s", self, args);
  STARTUPINFOA si = {.cb = sizeof si};
  PROCESS_INFORMATION pi;
  if (!CreateProcessA(NULL, line, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL, &si, &pi)) die("CreateProcess");
  if (mask) SetProcessAffinityMask(pi.hProcess, mask);
  ResumeThread(pi.hThread);
  CloseHandle(pi.hThread);
  return pi.hProcess;
}
static void echo(const char *kind, int n, int port) {
  char args[100];
  snprintf(args, sizeof args, "server %s %d %d", kind, n, port);
  HANDLE h = start(args, 1);
  SetProcessAffinityMask(GetCurrentProcess(), 0xC);
  cl *c = calloc((size_t)n, sizeof *c);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((u_short)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  for (int i = 0; i < n; i++) {
    for (int k = 0;; k++) {
      c[i].s = WSASocketW(AF_INET, SOCK_STREAM, 0, NULL, 0, WSA_FLAG_OVERLAPPED);
      int one = 1;
      setsockopt(c[i].s, IPPROTO_TCP, TCP_NODELAY, (char *)&one, sizeof one);
      if (!connect(c[i].s, (void *)&a, sizeof a)) break;
      if (k == 20) die("connect");
      closesocket(c[i].s);
      Sleep(50);
    }
  }
  part p[2];
  HANDLE t[2];
  for (int i = 0; i < 2; i++) {
    p[i] = (part){c + i * (n / 2), n / 2, 0, calloc(HIST, 4)};
    t[i] = CreateThread(NULL, 0, client, &p[i], 0, NULL);
  }
  Sleep(1500);
  double c0 = cpu_of(h), t0 = now();
  ULONG64 y0 = 0, y1 = 0;
  QueryProcessCycleTime(h, &y0);
  g_on = 1;
  Sleep(3000);
  double c1 = cpu_of(h), t1 = now();
  QueryProcessCycleTime(h, &y1);
  g_on = 2;
  PROCESS_MEMORY_COUNTERS_EX m = {.cb = sizeof m};
  GetProcessMemoryInfo(h, (PROCESS_MEMORY_COUNTERS *)&m, sizeof m);
  WaitForMultipleObjects(2, t, TRUE, 5000);
  long long done = p[0].done + p[1].done, sum = 0;
  int p50 = -1, p99 = -1, most = 0;
  for (int i = 0; i < HIST; i++) {
    uint32_t x = p[0].hist[i] + p[1].hist[i];
    if (!x) continue;
    sum += x;
    most = i;
    if (p50 < 0 && sum * 2 >= done) p50 = i;
    if (p99 < 0 && sum * 100 >= done * 99) p99 = i;
  }
  printf("echo %-7s %5d: rps %7.0f us/req %6.2f kcyc/req %6.1f cpu %3.0f%% p50 %.2f p99 %.2f max %.2f ms private %.1f MB\n", kind, n, (double)done / (t1 - t0),
         (c1 - c0) * 1e6 / (double)done, (double)(y1 - y0) / 1e3 / (double)done, 100 * (c1 - c0) / (t1 - t0), p50 / 100.0, p99 / 100.0, most / 100.0,
         (double)m.PrivateUsage / 1048576);
  fflush(stdout);
  TerminateProcess(h, 0);
  ExitProcess(0);
}
static int is(const char *a, const char *b) { return !strcmp(a, b); }
static int how(const char *s) { return is(s, "sys") ? SYS : is(s, "sysnf") ? SYSNF : is(s, "own") ? OWN : 9; }
int main(int argc, char **v) {
  setvbuf(stdout, NULL, _IONBF, 0);
  WSADATA d;
  if (argc < 3) return 2;
  g_how = how(v[2]);
  if (is(v[1], "switch")) { SetThreadAffinityMask(GetCurrentThread(), 4); do_switch(atoi(v[3])); return 0; }
  if (is(v[1], "make")) { do_make(); return 0; }
  if (is(v[1], "mem")) { do_mem(g_how == 9, atoi(v[3])); ExitProcess(0); }
  if (is(v[1], "shadow")) {
    PROCESS_MITIGATION_USER_SHADOW_STACK_POLICY p = {0};
    BOOL ok = GetProcessMitigationPolicy(GetCurrentProcess(), ProcessUserShadowStackPolicy, &p, sizeof p);
    printf("shadow stacks: asked %d, flags %lx\n", ok, (unsigned long)p.Flags);
    do_switch(2);
    return 0;
  }
  if (is(v[1], "deep") || is(v[1], "crash")) {
    SetErrorMode(argc > 4 ? 0 : SEM_NOGPFAULTERRORBOX);
    first();
    g_handled = argc > 3 && strchr(v[3], 'h') != NULL;
    g_wide = argc > 3 && strchr(v[3], 'w') != NULL;
    if (g_handled) AddVectoredExceptionHandler(1, told);
    fgo(make(v[1][0] == 'd' ? ends : crashes, NULL, 4096, 1 << 18));
    return 1;
  }
  if (WSAStartup(0x202, &d)) die("WSAStartup");
  if (is(v[1], "server")) { server(g_how == 9, atoi(v[3]), atoi(v[4])); return 0; }
  if (is(v[1], "echo")) echo(v[2], atoi(v[3]), atoi(v[4]));
  return 2;
}
