/* Pipeline job tests (`pion_gpu_pipeline_job_*`), shared by the three host-adoption test programs.
 *
 * The including file owns the host device and defines CHECK, CHECK_EQ, drop_err and the
 * little-endian writer (wb, w32, w64, wstr) before the include, then fills a `jt_env` and calls
 * `jt_run`. Most tests hold a compile at a gate right before the driver call (PION_GPU_TESTING
 * hook), so what must happen "while the compile runs" is ordered, never timed. The only clock is a
 * watchdog that ends a hung run.
 *
 * `jt_exit_child` / `jt_exit_parent` cover leaving the process while a compile is inside the
 * driver: the parent starts this program again and again and checks that each child ends with
 * status 0 and that the compile really was still going on when it called `exit`, as the child's
 * first exit handler saw it. Where the driver does not bear that (`exit_waits`), the child does
 * first what the contract asks of a host, ends the job and waits for `run`, and the check is that no
 * `run` was left at that moment. */
#ifndef PION_GPU_JOB_TEST_H
#define PION_GPU_JOB_TEST_H

#include <stdatomic.h>
#include <time.h>
#if defined(_WIN32)
#include <tlhelp32.h>
#endif

/* ---- Threads ---- */

typedef void (*jt_fn)(void *arg);
typedef struct jt_start {
  jt_fn fn;
  void *arg;
} jt_start;

#if defined(_WIN32)
typedef HANDLE jt_thread;
#define JT_SELF() GetCurrentThreadId()
#define JT_SAME(a, b) ((a) == (b))
typedef DWORD jt_tid;
static void jt_sleep_ms(int ms) { Sleep((DWORD)ms); }
static inline int jt_cpus(void) {
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  return (int)si.dwNumberOfProcessors;
}
static double jt_now_ms(void) {
  LARGE_INTEGER f, c;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&c);
  return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}
static DWORD WINAPI jt_trampoline(LPVOID p) {
  jt_start s = *(jt_start *)p;
  free(p);
  s.fn(s.arg);
  return 0;
}
static jt_thread jt_spawn(jt_fn fn, void *arg) {
  jt_start *s = (jt_start *)malloc(sizeof *s);
  if (!s) {
    abort();
  }
  s->fn = fn;
  s->arg = arg;
  HANDLE h = CreateThread(NULL, 0, jt_trampoline, s, 0, NULL);
  if (!h) {
    abort();
  }
  return h;
}
static void jt_join(jt_thread t) {
  WaitForSingleObject(t, INFINITE);
  CloseHandle(t);
}
static void jt_detach(jt_thread t) { CloseHandle(t); }
#define jt_popen _popen
#define jt_pclose _pclose
#else
#include <pthread.h>
#include <unistd.h>
typedef pthread_t jt_thread;
#define JT_SELF() pthread_self()
#define JT_SAME(a, b) pthread_equal(a, b)
typedef pthread_t jt_tid;
static void jt_sleep_ms(int ms) {
  struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
  nanosleep(&ts, NULL);
}
static inline int jt_cpus(void) { return (int)sysconf(_SC_NPROCESSORS_ONLN); }
static double jt_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}
static void *jt_trampoline(void *p) {
  jt_start s = *(jt_start *)p;
  free(p);
  s.fn(s.arg);
  return NULL;
}
static jt_thread jt_spawn(jt_fn fn, void *arg) {
  jt_start *s = (jt_start *)malloc(sizeof *s);
  if (!s) {
    abort();
  }
  s->fn = fn;
  s->arg = arg;
  pthread_t t;
  if (pthread_create(&t, NULL, jt_trampoline, s) != 0) {
    abort();
  }
  return t;
}
static void jt_join(jt_thread t) { pthread_join(t, NULL); }
static void jt_detach(jt_thread t) { pthread_detach(t); }
#define jt_popen popen
#define jt_pclose pclose
#endif

/* ---- What a backend's test program provides ---- */

enum { JT_W = 8, JT_H = 8, JT_WORKERS = 2 };

typedef struct jt_env {
  const pion_gpu_host_api *api;
  void *ctx;
  /* Adopts the host device again: a new bridge device. */
  int64_t (*adopt)(void *ctx);
  /* A host RGBA8 texture of JT_W x JT_H wrapped as a target of `dev` (always the same texture). */
  int64_t (*wrap_target)(void *ctx, int64_t dev);
  /* `render_pass_host` in the host's stream; `submit` also submits it and waits for the GPU. */
  int (*pass)(void *ctx, int64_t dev, int64_t rt, const void *pass, int64_t len, int submit,
              char **err);
  /* The middle pixel of the host texture. */
  void (*read)(void *ctx, unsigned char px[4]);
  /* Prepares the calling thread to run jobs, as worker `slot`, and undoes it. */
  void (*enter_worker)(void *ctx, int slot);
  void (*leave_worker)(void *ctx, int slot);
  /* Test builds: the next compile finds the device lost, in way `mode` (< `lost_modes`). */
  void (*lose_next)(int mode);
  int lost_modes;
  int serial; /* compiles a batch one pipeline after another on the running thread */
  int exit_waits; /* the driver does not survive a compile past exit(): the host waits for `run` */
  int two_steps; /* the driver makes a pipeline in a step after the compile (points 2 and 3) */
  int heavy;  /* statements that keep this backend's compiler busy for about a second */
  int late_free; /* what a dropped job compiled is freed by the device thread, a few at a time */
} jt_env;

/* ---- Shaders, the same picture on every backend ---- */

enum { JT_SOLID = 0, JT_UNIFORM, JT_TWO_TEX, JT_BROKEN };

typedef struct jt_pipe {
  int kind;
  int r, g, b;    /* JT_SOLID: the color, 0 or 1 each */
  unsigned salt;  /* makes the source unlike any other (0: none) */
  int heavy;      /* that many statements the compiler cannot drop */
} jt_pipe;

static void jt_cat(wb *b, const char *s) { wb_put(b, s, strlen(s)); }

/* The statements of the fragment shader, in the common subset of GLSL, MSL and HLSL. */
static void jt_body(wb *b, const jt_pipe *p) {
  char line[256];
  if (p->heavy || p->salt) {
    snprintf(line, sizeof line, "  V4 a = V4(%u.0, 0.25, 0.5, 0.75) + P * 0.01;\n  V4 q = a.wzyx;\n",
             p->salt % 60000u);
    jt_cat(b, line);
    for (int i = 0; i < p->heavy; i++) {
      snprintf(line, sizeof line,
               "  a = FR(a * V4(%d.5, 1.25, %d.75, 2.5) + sin(q.yxwz * %d.125) + cos(a.zwxy + %d.0));\n"
               "  q = FR(q + a.%s * sqrt(abs(a - q) + 0.%d));\n",
               i % 97 + 1, i % 53 + 1, i % 31 + 1, i % 71, i % 2 ? "yzwx" : "wxyz", i % 89 + 1);
      jt_cat(b, line);
    }
    jt_cat(b, "  V4 z = min(FR(a) + FR(q), V4(0.0, 0.0, 0.0, 0.0));\n");
  } else {
    jt_cat(b, "  V4 z = P * 0.0;\n");
  }
}

static wb jt_encode(const jt_pipe *p) {
  wb body = {0}, gl = {0}, msl = {0}, hlsl = {0}, b = {0};
  char tail[160];
  jt_body(&body, p);
  wb_put(&body, "", 1);
  const char *stmts = (const char *)body.p;
  const char *value = p->kind == JT_UNIFORM ? "COL" : p->kind == JT_TWO_TEX ? "TEXB" : NULL;
  if (value) {
    snprintf(tail, sizeof tail, "  V4 o = %s + z;\n", value);
  } else {
    snprintf(tail, sizeof tail, "  V4 o = V4(%d.0, %d.0, %d.0, 1.0) + z;\n", p->r, p->g, p->b);
  }
  if (p->kind == JT_BROKEN) {
    snprintf(tail, sizeof tail, "  V4 o = no_such_name;\n");
  }

  jt_cat(&gl, "#version 300 es\nprecision highp float;\n#define V4 vec4\n#define FR fract\n"
              "#define P gl_FragCoord\n#define COL u_col\n#define TEXB texture(u_b, vec2(0.5))\n");
  jt_cat(&gl, p->kind == JT_UNIFORM ? "layout(std140) uniform UCol { vec4 u_col; };\n" : "");
  jt_cat(&gl, p->kind == JT_TWO_TEX ? "uniform sampler2D u_a;\nuniform sampler2D u_b;\n" : "");
  jt_cat(&gl, "out vec4 frag;\nvoid main() {\n");
  jt_cat(&gl, stmts);
  jt_cat(&gl, tail);
  jt_cat(&gl, p->kind == JT_TWO_TEX ? "  o += min(texture(u_a, vec2(0.5)), vec4(0.0));\n" : "");
  jt_cat(&gl, "  frag = o;\n}\n");
  wb_put(&gl, "", 1);

  jt_cat(&msl, "#include <metal_stdlib>\nusing namespace metal;\n#define V4 float4\n#define FR fract\n"
               "#define P v.pos\n#define COL u.col\n#define TEXB tb.sample(s, float2(0.5))\n"
               "struct VIn { float2 pos [[attribute(0)]]; };\n"
               "struct VOut { float4 pos [[position]]; };\nstruct UCol { float4 col; };\n"
               "vertex VOut vs_main(VIn v [[stage_in]]) { VOut o; o.pos = float4(v.pos, 0.5, 1.0); return o; }\n"
               "fragment float4 fs_main(VOut v [[stage_in]]");
  jt_cat(&msl, p->kind == JT_UNIFORM ? ", constant UCol &u [[buffer(0)]]" : "");
  jt_cat(&msl, p->kind == JT_TWO_TEX ? ", texture2d<float> ta [[texture(0)]], "
                                       "texture2d<float> tb [[texture(1)]], sampler s [[sampler(0)]]"
                                     : "");
  jt_cat(&msl, ") {\n");
  jt_cat(&msl, stmts);
  jt_cat(&msl, tail);
  jt_cat(&msl, p->kind == JT_TWO_TEX ? "  o += min(ta.sample(s, float2(0.5)), float4(0.0));\n" : "");
  jt_cat(&msl, "  return o;\n}\n");
  wb_put(&msl, "", 1);

  jt_cat(&hlsl, "#define V4 float4\n#define FR frac\n#define P v.pos\n#define COL u_col\n"
                "#define TEXB u_b.Sample(u_s, float2(0.5, 0.5))\n"
                "struct VIn { float2 pos : ATTR0; };\nstruct VOut { float4 pos : SV_Position; };\n");
  jt_cat(&hlsl, p->kind == JT_UNIFORM ? "cbuffer UCol : register(b0) { float4 u_col; };\n" : "");
  jt_cat(&hlsl, p->kind == JT_TWO_TEX ? "Texture2D u_a : register(t0);\nTexture2D u_b : register(t1);\n"
                                        "SamplerState u_s : register(s0);\n"
                                      : "");
  jt_cat(&hlsl, "VOut vs_main(VIn v) { VOut o; o.pos = float4(v.pos, 0.5, 1.0); return o; }\n"
                "float4 fs_main(VOut v) : SV_Target {\n");
  jt_cat(&hlsl, stmts);
  jt_cat(&hlsl, tail);
  jt_cat(&hlsl, p->kind == JT_TWO_TEX
                    ? "  o += min(u_a.Sample(u_s, float2(0.5, 0.5)), float4(0.0, 0.0, 0.0, 0.0));\n"
                    : "");
  jt_cat(&hlsl, "  return o;\n}\n");
  wb_put(&hlsl, "", 1);

  wstr(&b, "#version 300 es\nlayout(location = 0) in vec2 pos;\n"
           "void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n");
  wstr(&b, (const char *)gl.p);
  wstr(&b, (const char *)msl.p);
  wstr(&b, "vs_main");
  wstr(&b, "fs_main");
  w32(&b, p->kind == JT_UNIFORM);
  if (p->kind == JT_UNIFORM) {
    w32(&b, 0);
    wstr(&b, "UCol");
  }
  w32(&b, p->kind == JT_TWO_TEX ? 2 : 0);
  if (p->kind == JT_TWO_TEX) {
    w32(&b, 0);
    w32(&b, 0);
    wstr(&b, "u_a");
    w32(&b, 1);
    w32(&b, 0);
    wstr(&b, "u_b");
  }
  w32(&b, 8); /* stride */
  w32(&b, 1); /* attributes: location, format, offset */
  w32(&b, 0);
  w32(&b, PION_GPU_VF_FLOAT32X2);
  w32(&b, 0);
  w32(&b, PION_GPU_FMT_RGBA8_UNORM);
  w32(&b, 0); /* has_depth */
  w32(&b, 1); /* samples */
  w32(&b, PION_GPU_TOPO_TRIANGLES);
  w32(&b, PION_GPU_CULL_NONE);
  w32(&b, PION_GPU_FRONT_CCW);
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, PION_GPU_CMP_ALWAYS);
  w32(&b, 0);
  w32(&b, PION_GPU_BLEND_ONE);
  w32(&b, PION_GPU_BLEND_ZERO);
  w32(&b, PION_GPU_OP_ADD);
  w32(&b, PION_GPU_BLEND_ONE);
  w32(&b, PION_GPU_BLEND_ZERO);
  w32(&b, PION_GPU_OP_ADD);
  w32(&b, 0); /* polygon offset off, factor, units */
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, 1); /* one per-vertex stream; attribute 0 reads it */
  w32(&b, 8);
  w32(&b, PION_GPU_STEP_VERTEX);
  w32(&b, 0);
  wstr(&b, (const char *)hlsl.p);
  wstr(&b, "vs_main");
  wstr(&b, "fs_main");
  free(body.p);
  free(gl.p);
  free(msl.p);
  free(hlsl.p);
  return b;
}

static wb jt_batch(const jt_pipe *ps, int n) {
  wb b = {0};
  w32(&b, n);
  for (int i = 0; i < n; i++) {
    wb d = jt_encode(&ps[i]);
    w32(&b, (int32_t)d.n);
    wb_put(&b, d.p, d.n);
    free(d.p);
  }
  return b;
}

/* A source no earlier run compiled, so no on-disk cache of the driver has it. */
static unsigned jt_salt(void) {
  static _Atomic unsigned n;
  static unsigned base;
  unsigned k = atomic_fetch_add(&n, 1);
  if (k == 0) {
    base = (unsigned)time(NULL) * 2654435761u + (unsigned)(size_t)&base;
#if defined(_WIN32)
    base += (unsigned)GetCurrentProcessId() * 7919u;
#else
    base += (unsigned)getpid() * 7919u;
#endif
  }
  unsigned s = base + k * 131u;
  return s % 60000u ? s : s + 1;
}

/* ---- The bridge's own state, as far as the build shows it ---- */

#ifdef PION_GPU_TESTING
void pion_gpu_test_set_compile_hook(void (*hook)(int phase));
int pion_gpu_test_live_jobs(void);
#define JT_CHECK_NO_LIVE_JOBS() CHECK_EQ(pion_gpu_test_live_jobs(), 0)

/* The gate: while closed, every thread but the device's stops right before the driver compiles. */
static jt_tid jt_device_thread;
static _Atomic int jt_gate_closed, jt_entered, jt_left, jt_on_device_thread;
static _Atomic int jt_making, jt_made; /* the step after the compile, where there is one */
static _Atomic int jt_making_held;     /* 1: threads wait right before that step */

static void jt_hook(int phase) {
  int dev_thread = JT_SAME(JT_SELF(), jt_device_thread);
  if (phase != 0) {
    if (!dev_thread) {
      atomic_fetch_add(phase == 1 ? &jt_left : phase == 2 ? &jt_making : &jt_made, 1);
      while (phase == 2 && atomic_load(&jt_making_held)) {
        jt_sleep_ms(1);
      }
    }
    return;
  }
  if (dev_thread) {
    atomic_fetch_add(&jt_on_device_thread, 1);
    return;
  }
  atomic_fetch_add(&jt_entered, 1);
  while (atomic_load(&jt_gate_closed)) {
    jt_sleep_ms(1);
  }
}

static void jt_gate(int closed) {
  if (closed) {
    atomic_store(&jt_entered, 0);
    atomic_store(&jt_left, 0);
    atomic_store(&jt_on_device_thread, 0);
  }
  atomic_store(&jt_gate_closed, closed);
}

static void jt_wait_entered(int n) {
  while (atomic_load(&jt_entered) < n) {
    jt_sleep_ms(1);
  }
}
#else
#define JT_CHECK_NO_LIVE_JOBS() ((void)0)
#endif

/* What the test is doing, for the watchdog. */
static const char *_Atomic jt_step = "";
#define JT_STEP(name) atomic_store(&jt_step, name)

/* Every thread's stack and whether it runs or waits, to tell a slow driver from a deadlock. Runs on
 * the watchdog's thread right before the process gives up, so it need not be tidy. */
#if defined(_WIN32)
static void jt_print_threads(void) {
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  THREADENTRY32 te;
  te.dwSize = sizeof te;
  for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
    if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId()) {
      continue;
    }
    HANDLE h = OpenThread(THREAD_ALL_ACCESS, FALSE, te.th32ThreadID);
    FILETIME made, gone, k0, u0, k1, u1;
    if (!h || !GetThreadTimes(h, &made, &gone, &k0, &u0)) {
      continue;
    }
    Sleep(100);
    GetThreadTimes(h, &made, &gone, &k1, &u1);
    int ran = k0.dwLowDateTime != k1.dwLowDateTime || u0.dwLowDateTime != u1.dwLowDateTime;
    fprintf(stderr, "thread %lu, %s:\n", (unsigned long)te.th32ThreadID, ran ? "running" : "waiting");
#if defined(_M_X64) || defined(__x86_64__)
    CONTEXT c;
    memset(&c, 0, sizeof c);
    c.ContextFlags = CONTEXT_FULL;
    void *pcs[32];
    int n = 0;
    SuspendThread(h); /* no printing until it runs again: it may hold the stream's lock */
    if (GetThreadContext(h, &c)) {
      while (n < 32 && c.Rip) {
        pcs[n++] = (void *)(uintptr_t)c.Rip;
        DWORD64 base = 0, frame = 0;
        void *data = NULL;
        PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &base, NULL);
        if (!f) {
          break;
        }
        RtlVirtualUnwind(0, base, c.Rip, f, &c, &data, &frame, NULL);
      }
    }
    ResumeThread(h);
    for (int i = 0; i < n; i++) {
      HMODULE m = NULL;
      char name[MAX_PATH] = "?";
      if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                 GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             (LPCSTR)pcs[i], &m)) {
        GetModuleFileNameA(m, name, sizeof name);
      }
      fprintf(stderr, "  %s+0x%llx\n", name, (unsigned long long)((uintptr_t)pcs[i] - (uintptr_t)m));
    }
#endif
    CloseHandle(h);
  }
  CloseHandle(snap);
}
#elif defined(__APPLE__)
static void jt_print_threads(void) {
  char cmd[96];
  snprintf(cmd, sizeof cmd, "sample %d 1 -mayDie -file /dev/stderr", (int)getpid());
  fflush(NULL);
  if (system(cmd) != 0) {
    fprintf(stderr, "no stacks: `sample` failed\n");
  }
}
#elif defined(__linux__) && defined(__GLIBC__)
#include <dirent.h>
#include <execinfo.h>
#include <signal.h>
#include <sys/syscall.h>
static void jt_print_own_stack(int sig) {
  (void)sig;
  void *pcs[48];
  backtrace_symbols_fd(pcs, backtrace(pcs, 48), 2);
}
static void jt_print_threads(void) {
  signal(SIGUSR2, jt_print_own_stack);
  DIR *d = opendir("/proc/self/task");
  for (struct dirent *t = d ? readdir(d) : NULL; t; t = readdir(d)) {
    int tid = atoi(t->d_name);
    char path[64], line[256];
    snprintf(path, sizeof path, "/proc/self/task/%d/status", tid);
    FILE *f = tid && tid != (int)syscall(SYS_gettid) ? fopen(path, "r") : NULL;
    if (!f) {
      continue;
    }
    fprintf(stderr, "thread %d\n", tid);
    while (fgets(line, sizeof line, f)) {
      if (!strncmp(line, "Name:", 5) || !strncmp(line, "State:", 6)) { /* R runs, S waits */
        fputs(line, stderr);
      }
    }
    fclose(f);
    syscall(SYS_tgkill, getpid(), tid, SIGUSR2);
    jt_sleep_ms(200); /* one stack at a time */
  }
}
#else
static void jt_print_threads(void) {}
#endif

/* PION_GPU_JOB_WATCHDOG: seconds until the run counts as hung (150). */
static void jt_watchdog(void *arg) {
  (void)arg;
  const char *s = getenv("PION_GPU_JOB_WATCHDOG");
  jt_sleep_ms((s ? atoi(s) : 150) * 1000);
  fflush(stdout);
  fprintf(stderr, "pipeline jobs: the test hangs, or is very slow, in: %s\n", atomic_load(&jt_step));
  jt_print_threads();
  fflush(stderr);
  _Exit(3);
}

/* ---- Helpers ---- */

typedef struct jt_scene { /* what a device needs to draw with a pipeline */
  int64_t dev, rt, vb, ub, ta, tb, samp;
} jt_scene;

static const float JT_TRI[6] = {-1.0f, -1.0f, 3.0f, -1.0f, -1.0f, 3.0f};

static jt_scene jt_scene_new(const jt_env *e) {
  static const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
  static const unsigned char red4[4] = {255, 0, 0, 255}, blue4[4] = {0, 0, 255, 255};
  char *err = NULL;
  jt_scene s;
  s.dev = e->adopt(e->ctx);
  s.rt = e->wrap_target(e->ctx, s.dev);
  s.vb = e->api->buffer_new(s.dev, PION_GPU_BUF_VERTEX, JT_TRI, sizeof JT_TRI, &err);
  s.ub = e->api->buffer_new(s.dev, PION_GPU_BUF_UNIFORM, green, sizeof green, &err);
  s.ta = e->api->texture_new(s.dev, 1, 1, PION_GPU_FMT_RGBA8_UNORM, 0, red4, 4, &err);
  s.tb = e->api->texture_new(s.dev, 1, 1, PION_GPU_FMT_RGBA8_UNORM, 0, blue4, 4, &err);
  s.samp = e->api->sampler_new(s.dev, PION_GPU_ADDR_CLAMP, PION_GPU_ADDR_CLAMP,
                               PION_GPU_FILTER_NEAREST, PION_GPU_FILTER_NEAREST, 0, &err);
  CHECK(s.dev > 0 && s.rt > 0 && s.vb > 0 && s.ub > 0 && s.ta > 0 && s.tb > 0 && s.samp > 0);
  CHECK(err == NULL);
  drop_err(&err);
  return s;
}

static wb jt_encode_pass(const jt_scene *s, int kind, int64_t pipe, int64_t ub) {
  static const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  const float one = 1.0f;
  wb b = {0};
  w32(&b, 1);
  wb_put(&b, black, sizeof black);
  w32(&b, 0);
  wb_put(&b, &one, 4);
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, JT_W);
  w32(&b, JT_H);
  w32(&b, 1);
  w64(&b, pipe);
  w64(&b, s->vb);
  w64(&b, 0);
  w32(&b, 0);
  w32(&b, 3);
  w32(&b, 0);
  w32(&b, kind == JT_UNIFORM);
  if (kind == JT_UNIFORM) {
    w32(&b, 0);
    w64(&b, ub);
  }
  w32(&b, kind == JT_TWO_TEX ? 2 : 0);
  if (kind == JT_TWO_TEX) {
    w32(&b, 0);
    w32(&b, 0);
    w64(&b, s->ta);
    w64(&b, s->samp);
    w32(&b, 1);
    w32(&b, 0);
    w64(&b, s->tb);
    w64(&b, s->samp);
  }
  for (int i = 0; i < 5; i++) {
    w32(&b, 0);
  }
  return b;
}

/* Draws the whole target with `pipe` and checks its color. */
static void jt_draw(const jt_env *e, const jt_scene *s, int kind, int64_t pipe, int r, int g, int bl) {
  char *err = NULL;
  unsigned char px[4] = {9, 9, 9, 9};
  wb p = jt_encode_pass(s, kind, pipe, s->ub);
  int rc = e->pass(e->ctx, s->dev, s->rt, p.p, (int64_t)p.n, 1, &err);
  CHECK_EQ(rc, PION_GPU_OK);
  if (err) {
    fprintf(stderr, "pass: %s\n", err);
  }
  drop_err(&err);
  free(p.p);
  e->read(e->ctx, px);
  CHECK_EQ(px[0], r * 255);
  CHECK_EQ(px[1], g * 255);
  CHECK_EQ(px[2], bl * 255);
}

static int64_t jt_job(const jt_env *e, int64_t dev, const jt_pipe *ps, int n) {
  char *err = NULL;
  wb b = jt_batch(ps, n);
  int64_t j = e->api->pipeline_job_new(dev, b.p, (int64_t)b.n, &err);
  memset(b.p, 0xEE, b.n); /* the job keeps its own copy */
  free(b.p);
  CHECK(j > 0);
  if (err) {
    fprintf(stderr, "pipeline_job_new: %s\n", err);
  }
  drop_err(&err);
  return j;
}

typedef struct jt_runner {
  const jt_env *e;
  int slot;
  int64_t job;
  int rc;
  jt_thread th;
} jt_runner;

static _Atomic int jt_runs; /* threads inside `run` */

static void jt_run_job(void *arg) {
  jt_runner *r = (jt_runner *)arg;
  r->e->enter_worker(r->e->ctx, r->slot);
  atomic_fetch_add(&jt_runs, 1);
  r->rc = r->e->api->pipeline_job_run(r->job);
  atomic_fetch_sub(&jt_runs, 1);
  r->e->leave_worker(r->e->ctx, r->slot);
}

static void jt_runner_start(jt_runner *r, const jt_env *e, int slot, int64_t job) {
  r->e = e;
  r->slot = slot;
  r->job = job;
  r->rc = 12345;
  r->th = jt_spawn(jt_run_job, r);
}

/* Runs `job` to its end on a worker thread. */
static int jt_run_on_worker(const jt_env *e, int64_t job) {
  jt_runner r;
  jt_runner_start(&r, e, 0, job);
  jt_join(r.th);
  return r.rc;
}

static int jt_finish(const jt_env *e, int64_t dev, int64_t job, int64_t *out, int64_t cap) {
  char *err = NULL;
  int32_t bad = 77;
  int rc = e->api->pipeline_job_finish(dev, job, out, cap, &bad, &err);
  CHECK_EQ(bad, -1);
  CHECK(rc <= 0 || !err); /* no note: nothing was left out */
  drop_err(&err);
  return rc;
}

/* ---- Tests ---- */

/* D3DCompile names an unnamed source after its address (`Shader@0x...`), which differs each time. */
static int jt_same_message(const char *a, const char *b) {
  static const char at[] = "Shader@0x";
  for (; *a && *a == *b; a++, b++) {
    if (!strncmp(a, at, sizeof at - 1) && !strncmp(b, at, sizeof at - 1)) {
      a += sizeof at - 1;
      b += sizeof at - 1;
      a += strspn(a, "0123456789abcdefABCDEF") - 1;
      b += strspn(b, "0123456789abcdefABCDEF") - 1;
    }
  }
  return *a == *b;
}

static void jt_test_results(const jt_env *e) {
  const pion_gpu_host_api *api = e->api;
  jt_scene s = jt_scene_new(e);
  char *err = NULL;
  int64_t out[8] = {0};
  int32_t bad = 77;
  if (strcmp(api->backend_name(), "gles3")) {
    CHECK_EQ(api->gles3_batch_begin(s.dev, NULL), PION_GPU_E_UNSUPPORTED);
    CHECK_EQ(api->gles3_batch_end(s.dev, NULL), PION_GPU_E_UNSUPPORTED);
  }

  /* A batch whose pipelines carry a color, a uniform block and texture units of their own. */
  const jt_pipe ps[4] = {{JT_SOLID, 1, 0, 1, jt_salt(), 4},
                         {JT_UNIFORM, 0, 0, 0, 0, 0},
                         {JT_TWO_TEX, 0, 0, 0, 0, 0},
                         {JT_SOLID, 1, 1, 0, 0, 0}};
  int64_t job = jt_job(e, s.dev, ps, 4);
  CHECK_EQ(api->pipeline_job_finish(s.dev, job, out, 8, &bad, &err), PION_GPU_E_INVALID_ARGUMENT);
  CHECK(err && strstr(err, "not finished"));
  CHECK_EQ(bad, -1);
  drop_err(&err);
  CHECK_EQ(jt_run_on_worker(e, job), PION_GPU_OK);
  CHECK_EQ(jt_run_on_worker(e, job), PION_GPU_E_INVALID_ARGUMENT); /* once per job */
  CHECK_EQ(jt_finish(e, s.dev, job, out, 3), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(jt_finish(e, s.dev, job, NULL, 8), PION_GPU_E_INVALID_ARGUMENT);
  if (!strcmp(api->backend_name(), "gles3")) {
    CHECK_EQ(api->gles3_batch_begin(s.dev, NULL), PION_GPU_OK);
    CHECK_EQ(jt_finish(e, s.dev, job, out, 4), PION_GPU_E_UNSUPPORTED);
    CHECK_EQ(api->gles3_batch_end(s.dev, NULL), PION_GPU_OK);
  }
  CHECK(out[0] == 0);
  CHECK_EQ(jt_finish(e, s.dev, job, out, 4), 4);
  jt_draw(e, &s, JT_SOLID, out[0], 1, 0, 1);
  jt_draw(e, &s, JT_UNIFORM, out[1], 0, 1, 0);
  jt_draw(e, &s, JT_TWO_TEX, out[2], 0, 0, 1);
  jt_draw(e, &s, JT_SOLID, out[3], 1, 1, 0);
  /* The uniform size the compiler reported came along: a smaller buffer is refused. */
  float small = 1.0f;
  int64_t ub4 = api->buffer_new(s.dev, PION_GPU_BUF_UNIFORM, &small, 4, &err);
  wb p = jt_encode_pass(&s, JT_UNIFORM, out[1], ub4);
  CHECK(e->pass(e->ctx, s.dev, s.rt, p.p, (int64_t)p.n, 1, &err) != PION_GPU_OK);
  drop_err(&err);
  free(p.p);
  api->buffer_destroy(s.dev, ub4);
  /* The job is gone. */
  CHECK_EQ(jt_finish(e, s.dev, job, out, 4), PION_GPU_E_INVALID_HANDLE);
  CHECK_EQ(api->pipeline_job_run(job), PION_GPU_E_INVALID_HANDLE);
  api->pipeline_job_drop(job);
  for (int i = 0; i < 4; i++) {
    api->pipeline_destroy(s.dev, out[i]);
  }
  JT_CHECK_NO_LIVE_JOBS();

  /* All or nothing, with the failing index and the message of `pipelines_new`. */
  const jt_pipe mixed[3] = {{JT_SOLID, 1, 0, 0, 0, 0}, {JT_BROKEN, 0, 0, 0, 0, 0}, {JT_SOLID, 0, 1, 0, 0, 0}};
  char *serr = NULL;
  int32_t sbad = 77;
  int64_t none[3] = {-5, -5, -5};
  wb b = jt_batch(mixed, 3);
  int src = api->pipelines_new(s.dev, b.p, (int64_t)b.n, none, 3, &sbad, &serr);
  free(b.p);
  job = jt_job(e, s.dev, mixed, 3);
  CHECK_EQ(jt_run_on_worker(e, job), src);
  CHECK_EQ(src, PION_GPU_E_SHADER_COMPILE);
  CHECK_EQ(api->pipeline_job_finish(s.dev, job, none, 3, &bad, &err), src);
  CHECK_EQ(bad, 1);
  CHECK_EQ(sbad, 1);
  int same = err && serr && !strncmp(err, "pipeline 1: ", 12) && jt_same_message(err, serr);
  CHECK(same);
  if (!same) {
    fprintf(stderr, "a job's message: %s\npipelines_new's: %s\n", err ? err : "", serr ? serr : "");
  }
  CHECK(none[0] == -5 && none[1] == -5 && none[2] == -5);
  drop_err(&err);
  drop_err(&serr);
  CHECK_EQ(jt_finish(e, s.dev, job, none, 3), PION_GPU_E_INVALID_HANDLE);
  JT_CHECK_NO_LIVE_JOBS();

  /* What `new` refuses. */
  const unsigned char empty[4] = {0, 0, 0, 0};
  CHECK_EQ(api->pipeline_job_new(s.dev, empty, 4, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  CHECK_EQ(api->pipeline_job_new(s.dev, empty, 3, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  CHECK_EQ(api->pipeline_job_new(s.dev, NULL, 4, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  b = jt_batch(mixed, 1);
  CHECK_EQ(api->pipeline_job_new(s.dev, b.p, (int64_t)b.n - 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  CHECK_EQ(api->pipeline_job_new(s.dev + (1LL << 16), b.p, (int64_t)b.n, &err),
           PION_GPU_E_INVALID_HANDLE);
  drop_err(&err);
#ifndef PION_GPU_HOST_ONLY
  int64_t own = pion_gpu_device_new(&err);
  drop_err(&err);
  if (own > 0) {
    CHECK_EQ(api->gles3_batch_begin(own, NULL), PION_GPU_E_UNSUPPORTED);
    CHECK_EQ(api->gles3_batch_end(own, NULL), PION_GPU_E_UNSUPPORTED);
    CHECK_EQ(api->pipeline_job_new(own, b.p, (int64_t)b.n, &err), PION_GPU_E_UNSUPPORTED);
    drop_err(&err);
    pion_gpu_device_close(own);
  }
#endif
  free(b.p);
  api->device_close(s.dev);
  JT_CHECK_NO_LIVE_JOBS();
}

/* Handles that name no job, another device's job, or something that is not a job. */
static void jt_test_handles(const jt_env *e) {
  const pion_gpu_host_api *api = e->api;
  jt_scene s = jt_scene_new(e), t = jt_scene_new(e);
  const jt_pipe red = {JT_SOLID, 1, 0, 0, 0, 0};
  char *err = NULL;
  int64_t out = 0;
  int64_t job = jt_job(e, s.dev, &red, 1);
  CHECK_EQ(jt_run_on_worker(e, job), PION_GPU_OK);
  const int64_t forged[] = {0,         -1,       INT64_MIN,           INT64_MAX,           s.dev, s.vb,
                            job + 1,   job - 1,  job + (1LL << 16),   job - (1LL << 16),   0xFFFF, -job,
                            (job & 0xFFFF)};
  for (size_t i = 0; i < sizeof forged / sizeof *forged; i++) {
    CHECK_EQ(api->pipeline_job_run(forged[i]), PION_GPU_E_INVALID_HANDLE);
    CHECK_EQ(jt_finish(e, s.dev, forged[i], &out, 1), PION_GPU_E_INVALID_HANDLE);
    api->pipeline_job_drop(forged[i]);
  }
  /* A job handle is no object: nothing of these touches the job. */
  CHECK_EQ(api->buffer_update(s.dev, job, 0, JT_TRI, 4, &err), PION_GPU_E_INVALID_HANDLE);
  drop_err(&err);
  CHECK_EQ(jt_finish(e, job, job, &out, 1), PION_GPU_E_INVALID_HANDLE);
  api->buffer_destroy(s.dev, job);
  api->pipeline_destroy(s.dev, job);
  api->device_close(job);
  /* Another device's job stays that device's. */
  CHECK_EQ(jt_finish(e, t.dev, job, &out, 1), PION_GPU_E_INVALID_HANDLE);
  api->device_close(t.dev);
  CHECK_EQ(jt_finish(e, s.dev, job, &out, 1), 1);
  jt_draw(e, &s, JT_SOLID, out, 1, 0, 0);
  /* Slots are reused, handles are not. */
  for (int i = 0; i < 100; i++) {
    int64_t next = jt_job(e, s.dev, &red, 1);
    CHECK(next != job);
    CHECK_EQ(api->pipeline_job_run(job), PION_GPU_E_INVALID_HANDLE);
    api->pipeline_job_drop(job);
    job = next;
    api->pipeline_job_drop(job);
  }
  /* The table is full, then usable again. */
  static int64_t many[PION_GPU_MAX_PIPELINE_JOBS];
  wb b = jt_batch(&red, 1);
  for (int i = 0; i < PION_GPU_MAX_PIPELINE_JOBS; i++) {
    many[i] = api->pipeline_job_new(s.dev, b.p, (int64_t)b.n, &err);
  }
  CHECK(many[PION_GPU_MAX_PIPELINE_JOBS - 1] > 0 && err == NULL);
  CHECK_EQ(api->pipeline_job_new(s.dev, b.p, (int64_t)b.n, &err), PION_GPU_E_OUT_OF_MEMORY);
  CHECK(err && strstr(err, "too many live pipeline jobs"));
  drop_err(&err);
  free(b.p);
  api->pipeline_job_drop(many[500]);
  int64_t again = jt_job(e, s.dev, &red, 1);
  CHECK((again & 0xFFFF) == (many[500] & 0xFFFF) && again != many[500]);
  api->device_close(s.dev); /* with a full table of jobs nobody ran */
  CHECK_EQ(api->pipeline_job_run(again), PION_GPU_E_INVALID_HANDLE);
  JT_CHECK_NO_LIVE_JOBS();
}

#ifdef PION_GPU_TESTING
/* While a compile is held right before the driver, the device thread does everything else. */
static void jt_test_gate(const jt_env *e) {
  const pion_gpu_host_api *api = e->api;
  jt_scene s = jt_scene_new(e);
  char *err = NULL;
  const jt_pipe slow = {JT_SOLID, 0, 1, 1, jt_salt(), 8}, sync = {JT_SOLID, 1, 0, 0, jt_salt(), 2};
  jt_runner r;
  int64_t out = 0, spipe = 0;
  int64_t job = jt_job(e, s.dev, &slow, 1);
  jt_gate(1);
  jt_runner_start(&r, e, 0, job);
  jt_wait_entered(1);
  CHECK_EQ(jt_finish(e, s.dev, job, &out, 1), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(api->pipeline_job_run(job), PION_GPU_E_INVALID_ARGUMENT);
  for (int i = 0; i < 3; i++) {
    const float c[4] = {0.0f, i % 2 ? 1.0f : 0.0f, 0.0f, 1.0f};
    CHECK_EQ(api->buffer_update(s.dev, s.ub, 0, c, sizeof c, &err), PION_GPU_OK);
    const jt_pipe uni = {JT_UNIFORM, 0, 0, 0, 0, 0};
    wb b = jt_batch(&uni, 1);
    CHECK_EQ(api->pipelines_new(s.dev, b.p, (int64_t)b.n, &spipe, 1, NULL, &err), 1);
    free(b.p);
    jt_draw(e, &s, JT_UNIFORM, spipe, 0, i % 2, 0);
    api->pipeline_destroy(s.dev, spipe);
  }
  wb b = jt_batch(&sync, 1);
  CHECK_EQ(api->pipelines_new(s.dev, b.p, (int64_t)b.n, &spipe, 1, NULL, &err), 1);
  free(b.p);
  jt_draw(e, &s, JT_SOLID, spipe, 1, 0, 0);
  api->pipeline_destroy(s.dev, spipe);
  api->pipeline_job_drop(jt_job(e, s.dev, &slow, 1));
  /* All of that happened during the compile, and none of the compile on this thread. */
  CHECK_EQ(atomic_load(&jt_left), 0);
  CHECK_EQ(r.rc, 12345);
  int before = atomic_load(&jt_on_device_thread);
  jt_gate(0);
  jt_join(r.th);
  CHECK_EQ(r.rc, PION_GPU_OK);
  CHECK_EQ(jt_finish(e, s.dev, job, &out, 1), 1);
  CHECK_EQ(atomic_load(&jt_on_device_thread), before);
  CHECK_EQ(atomic_load(&jt_left), 1);
  jt_draw(e, &s, JT_SOLID, out, 0, 1, 1);
  api->pipeline_destroy(s.dev, out);
  api->device_close(s.dev);
  CHECK(err == NULL);
  JT_CHECK_NO_LIVE_JOBS();
}

/* A job hands its whole batch to the driver at once, as `pipelines_new` does: with every compile
 * held right before the driver, as many arrive there as there are processors (4 are enough here);
 * the same for the step that makes the pipelines. One after another, only the first would. Nothing
 * depends on how fast that is: a batch that works passes as soon as they have arrived, and the 20 s
 * only bound how long a broken one takes to fail. */
static void jt_test_parallel(const jt_env *e) {
  enum { BATCH = 8, ENOUGH = 4, LIMIT_MS = 20000 };
  const int cpus = jt_cpus(), want = cpus < ENOUGH ? cpus : ENOUGH;
  if (e->serial || want < 2) {
    return;
  }
  jt_scene s = jt_scene_new(e);
  jt_pipe ps[BATCH];
  int64_t out[BATCH];
  for (int i = 0; i < BATCH; i++) {
    ps[i] = (jt_pipe){JT_SOLID, i & 1, i >> 1 & 1, i >> 2 & 1, jt_salt(), 2};
  }
  int64_t job = jt_job(e, s.dev, ps, BATCH);
  jt_runner r;
  jt_gate(1);
  atomic_store(&jt_making, 0);
  atomic_store(&jt_making_held, 1);
  jt_runner_start(&r, e, 0, job);
  double end = jt_now_ms() + LIMIT_MS;
  while (atomic_load(&jt_entered) < want && jt_now_ms() < end) {
    jt_sleep_ms(1);
  }
  CHECK(atomic_load(&jt_entered) >= want);
  CHECK_EQ(atomic_load(&jt_left), 0); /* so all of them were there at the same time */
  jt_gate(0);
  end = jt_now_ms() + LIMIT_MS;
  while (e->two_steps && atomic_load(&jt_making) < want && jt_now_ms() < end) {
    jt_sleep_ms(1);
  }
  const int made = atomic_load(&jt_made);
  if (e->two_steps) {
    CHECK(atomic_load(&jt_making) >= want);
  }
  atomic_store(&jt_making_held, 0);
  jt_join(r.th);
  CHECK_EQ(r.rc, PION_GPU_OK);
  CHECK_EQ(atomic_load(&jt_made) - made, e->two_steps ? BATCH : 0); /* none was made meanwhile */
  CHECK_EQ(jt_finish(e, s.dev, job, out, BATCH), BATCH);
  for (int i = 0; i < BATCH; i++) {
    jt_draw(e, &s, JT_SOLID, out[i], ps[i].r, ps[i].g, ps[i].b);
  }
  e->api->device_close(s.dev);
  JT_CHECK_NO_LIVE_JOBS();
}

/* `drop` and `device_close` in every state of a job; neither waits for a running one. */
static void jt_test_drop_and_close(const jt_env *e) {
  const pion_gpu_host_api *api = e->api;
  enum { NEW, RUNNING, DONE, FAILED, STATES };
  for (int close = 0; close < 2; close++) {
    for (int state = 0; state < STATES; state++) {
      jt_scene s = jt_scene_new(e);
      const jt_pipe p = {state == FAILED ? JT_BROKEN : JT_SOLID, 0, 1, 0, jt_salt(), 2};
      int64_t out = 0, job = jt_job(e, s.dev, &p, 1);
      jt_runner r;
      if (state == RUNNING) {
        jt_gate(1);
        jt_runner_start(&r, e, 0, job);
        jt_wait_entered(1);
      } else if (state != NEW) {
        CHECK_EQ(jt_run_on_worker(e, job),
                 state == FAILED ? PION_GPU_E_SHADER_COMPILE : PION_GPU_OK);
      }
      if (close) {
        api->device_close(s.dev);
      } else {
        api->pipeline_job_drop(job);
      }
      /* The handle is dead at once, whatever the worker is doing. */
      CHECK_EQ(api->pipeline_job_run(job), PION_GPU_E_INVALID_HANDLE);
      CHECK_EQ(jt_finish(e, s.dev, job, &out, 1), PION_GPU_E_INVALID_HANDLE);
      api->pipeline_job_drop(job);
      if (state == RUNNING) {
        CHECK_EQ(atomic_load(&jt_left), 0); /* still before the driver call */
        CHECK_EQ(pion_gpu_test_live_jobs(), 1);
        jt_gate(0);
        jt_join(r.th);
        CHECK_EQ(r.rc, PION_GPU_E_INVALID_HANDLE);
      }
      if (!close) {
        CHECK_EQ(pion_gpu_test_live_jobs(), state == DONE && e->late_free);
        const jt_pipe q = {JT_SOLID, 1, 0, 0, 0, 0};
        wb b = jt_batch(&q, 1);
        CHECK_EQ(api->pipelines_new(s.dev, b.p, (int64_t)b.n, &out, 1, NULL, NULL), 1);
        free(b.p);
        jt_draw(e, &s, JT_SOLID, out, 1, 0, 0);
        JT_CHECK_NO_LIVE_JOBS();
        api->device_close(s.dev);
      }
      JT_CHECK_NO_LIVE_JOBS();
    }
  }
}

/* Compiled and dropped again and again while nothing is drawn: nothing piles up. Where only the
 * device thread can free, dropped jobs count as live ones, so `new` refuses in the end, and that
 * thread frees 8 pipelines in each call, however many wait. */
static void jt_test_dropped(const jt_env *e) {
  enum { MANY = 20, STEP = 8 };
  const pion_gpu_host_api *api = e->api;
  jt_scene s = jt_scene_new(e);
  const jt_pipe red = {JT_SOLID, 1, 0, 0, 0, 0};
  jt_pipe ps[MANY];
  char *err = NULL;
  int64_t pipe = 0;
  for (int i = 0; i < MANY; i++) {
    ps[i] = red;
  }
  wb b = jt_batch(&red, 1);
  CHECK_EQ(api->pipelines_new(s.dev, b.p, (int64_t)b.n, &pipe, 1, NULL, NULL), 1);
  if (!e->late_free) {
    for (int i = 0; i < 50; i++) {
      int64_t job = jt_job(e, s.dev, ps, i % 2 ? 1 : MANY);
      CHECK_EQ(jt_run_on_worker(e, job), PION_GPU_OK);
      api->pipeline_job_drop(job);
      JT_CHECK_NO_LIVE_JOBS();
    }
  } else {
    static int64_t idle[PION_GPU_MAX_PIPELINE_JOBS - 3];
    enum { IDLE = sizeof idle / sizeof idle[0] };
    for (int i = 0; i < IDLE; i++) {
      idle[i] = api->pipeline_job_new(s.dev, b.p, (int64_t)b.n, &err);
    }
    CHECK(idle[IDLE - 1] > 0 && !err);
    const int counts[3] = {MANY, 1, 1}; /* 22 pipelines: three steps */
    for (int i = 0; i < 3; i++) {
      int64_t job = jt_job(e, s.dev, ps, counts[i]);
      CHECK_EQ(jt_run_on_worker(e, job), PION_GPU_OK);
      api->pipeline_job_drop(job);
      CHECK_EQ(api->pipeline_job_run(job), PION_GPU_E_INVALID_HANDLE);
      api->pipeline_job_drop(job);
    }
    for (int step = 0; step <= 3; step++) {
      const int full = (step + 1) * STEP < MANY + 2 + STEP;
      CHECK_EQ(pion_gpu_test_live_jobs(), full ? PION_GPU_MAX_PIPELINE_JOBS : IDLE);
      int64_t job = api->pipeline_job_new(s.dev, b.p, (int64_t)b.n, &err);
      if (full) {
        CHECK_EQ(job, PION_GPU_E_OUT_OF_MEMORY);
        CHECK(err && strstr(err, "too many live pipeline jobs"));
        jt_draw(e, &s, JT_SOLID, pipe, 1, 0, 0);
      } else {
        CHECK(job > 0);
        api->pipeline_job_drop(job);
      }
      drop_err(&err);
    }
    for (int i = 0; i < IDLE; i++) {
      api->pipeline_job_drop(idle[i]); /* never compiled: gone at once */
    }
    JT_CHECK_NO_LIVE_JOBS();
    /* Closing the device frees all of it, half-freed jobs too. */
    int64_t job = jt_job(e, s.dev, ps, MANY);
    CHECK_EQ(jt_run_on_worker(e, job), PION_GPU_OK);
    api->pipeline_job_drop(job);
    jt_draw(e, &s, JT_SOLID, pipe, 1, 0, 0);
    CHECK_EQ(pion_gpu_test_live_jobs(), 1);
  }
  free(b.p);
  api->device_close(s.dev);
  JT_CHECK_NO_LIVE_JOBS();
}

/* A device lost during the compile ends the job, as a failure; it never stays unfinished. */
static void jt_test_lost(const jt_env *e) {
  jt_scene s = jt_scene_new(e);
  const jt_pipe p = {JT_SOLID, 1, 0, 0, 0, 0};
  int64_t out = 0;
  for (int mode = 0; mode < e->lost_modes; mode++) {
    char *err = NULL;
    int64_t job = jt_job(e, s.dev, &p, 1);
    e->lose_next(mode);
    CHECK_EQ(jt_run_on_worker(e, job), PION_GPU_E_DEVICE_LOST);
    CHECK_EQ(e->api->pipeline_job_finish(s.dev, job, &out, 1, NULL, &err), PION_GPU_E_DEVICE_LOST);
    CHECK(err != NULL && out == 0);
    drop_err(&err);
    job = jt_job(e, s.dev, &p, 1);
    CHECK_EQ(jt_run_on_worker(e, job), PION_GPU_OK);
    CHECK_EQ(jt_finish(e, s.dev, job, &out, 1), 1);
    jt_draw(e, &s, JT_SOLID, out, 1, 0, 0);
    e->api->pipeline_destroy(s.dev, out);
    out = 0;
  }
  e->api->device_close(s.dev);
  JT_CHECK_NO_LIVE_JOBS();
}

/* A dropped batch stops before its next pipeline instead of compiling all of them. */
static void jt_test_cancel(const jt_env *e) {
  jt_scene s = jt_scene_new(e);
  static jt_pipe ps[PION_GPU_MAX_BATCH_PIPELINES];
  for (int i = 0; i < PION_GPU_MAX_BATCH_PIPELINES; i++) {
    ps[i] = (jt_pipe){JT_SOLID, 1, 0, 0, jt_salt(), 1};
  }
  int64_t job = jt_job(e, s.dev, ps, PION_GPU_MAX_BATCH_PIPELINES);
  jt_runner r;
  jt_gate(1);
  jt_runner_start(&r, e, 0, job);
  jt_wait_entered(1);
  e->api->pipeline_job_drop(job);
  jt_gate(0);
  jt_join(r.th);
  CHECK_EQ(r.rc, PION_GPU_E_INVALID_HANDLE);
  if (e->serial) {
    CHECK_EQ(atomic_load(&jt_entered), 1);
    CHECK_EQ(atomic_load(&jt_left), 0); /* and it stopped before the link of the first */
  } else {
    /* At most one per worker thread was past the check when the job was dropped. */
    CHECK(atomic_load(&jt_entered) < PION_GPU_MAX_BATCH_PIPELINES);
  }
  JT_CHECK_NO_LIVE_JOBS();
  e->api->device_close(s.dev);
}
#endif

/* ---- Races: each round starts two threads at once ---- */

enum { JT_OP_RUN, JT_OP_FINISH, JT_OP_DROP };

typedef struct jt_racer {
  const jt_env *e;
  _Atomic int *go;
  int op, slot, rc;
  int64_t dev, job, out;
} jt_racer;

static void jt_race_op(jt_racer *r) {
  if (r->op == JT_OP_RUN) {
    r->rc = r->e->api->pipeline_job_run(r->job);
  } else if (r->op == JT_OP_FINISH) {
    char *err = NULL;
    r->rc = r->e->api->pipeline_job_finish(r->dev, r->job, &r->out, 1, NULL, &err);
    pion_gpu_free(err);
  } else {
    r->e->api->pipeline_job_drop(r->job);
    r->rc = 0;
  }
}

static void jt_race_thread(void *arg) {
  jt_racer *r = (jt_racer *)arg;
  if (r->op == JT_OP_RUN) {
    r->e->enter_worker(r->e->ctx, r->slot);
  }
  atomic_fetch_add(r->go, 1);
  while (atomic_load(r->go) < 2) {
  }
  jt_race_op(r);
  if (r->op == JT_OP_RUN) {
    r->e->leave_worker(r->e->ctx, r->slot);
  }
}

/* `theirs` on another thread against `mine` (-1: device_close) on this one. */
static void jt_race(const jt_env *e, const jt_scene *s, int ran, int theirs, int mine, int *won) {
  const jt_pipe red = {JT_SOLID, 1, 0, 0, 0, 0};
  _Atomic int go = 0;
  int64_t job = jt_job(e, s->dev, &red, 1);
  if (ran) {
    CHECK_EQ(jt_run_on_worker(e, job), PION_GPU_OK);
  }
  jt_racer a = {e, &go, theirs, 0, 999, s->dev, job, 0}, b = {e, &go, mine, 0, 999, s->dev, job, 0};
  jt_thread th = jt_spawn(jt_race_thread, &a);
  while (atomic_load(&go) < 1) {
  }
  atomic_fetch_add(&go, 1);
  if (mine < 0) {
    e->api->device_close(s->dev);
  } else {
    jt_race_op(&b);
  }
  jt_join(th);
  if (theirs == JT_OP_FINISH && mine == JT_OP_FINISH) {
    CHECK_EQ((a.rc == 1) + (b.rc == 1), 1);
    CHECK(a.rc == 1 || a.rc == PION_GPU_E_INVALID_HANDLE || a.rc == PION_GPU_E_DEVICE_LOST);
    CHECK(b.rc == 1 || b.rc == PION_GPU_E_INVALID_HANDLE);
  } else if (mine == JT_OP_FINISH && theirs == JT_OP_DROP) {
    CHECK(b.rc == 1 || b.rc == PION_GPU_E_INVALID_HANDLE);
  } else if (theirs == JT_OP_RUN && mine != JT_OP_FINISH) {
    CHECK(a.rc == PION_GPU_OK || a.rc == PION_GPU_E_INVALID_HANDLE);
  } else if (theirs == JT_OP_RUN) {
    CHECK_EQ(a.rc, PION_GPU_OK);
    if (b.rc != 1) { /* too early: the job is still there, and is finished now */
      CHECK_EQ(b.rc, PION_GPU_E_INVALID_ARGUMENT);
      CHECK_EQ(jt_finish(e, s->dev, job, &b.out, 1), 1);
      b.rc = 1;
      *won -= 1;
    }
  }
  *won += b.rc == 1;
  if (mine >= 0) {
    int64_t out = a.rc == 1 ? a.out : b.rc == 1 ? b.out : 0;
    if (out) {
      jt_draw(e, s, JT_SOLID, out, 1, 0, 0);
      e->api->pipeline_destroy(s->dev, out);
    }
    CHECK_EQ(jt_finish(e, s->dev, job, &out, 1), PION_GPU_E_INVALID_HANDLE); /* once only */
    e->api->pipeline_job_drop(job);
  }
}

static void jt_test_races(const jt_env *e) {
  enum { ROUNDS = 150 };
  jt_scene s = jt_scene_new(e);
  int won[6] = {0};
  for (int i = 0; i < ROUNDS; i++) {
    jt_race(e, &s, 1, JT_OP_DROP, JT_OP_FINISH, &won[0]);
    jt_race(e, &s, 1, JT_OP_FINISH, JT_OP_FINISH, &won[1]);
    jt_race(e, &s, 1, JT_OP_DROP, JT_OP_DROP, &won[2]);
    jt_race(e, &s, 0, JT_OP_RUN, JT_OP_DROP, &won[3]);
    jt_race(e, &s, 0, JT_OP_RUN, JT_OP_FINISH, &won[4]);
  }
  e->api->device_close(s.dev);
  JT_CHECK_NO_LIVE_JOBS();
  for (int i = 0; i < 40; i++) {
    jt_scene c = jt_scene_new(e);
    jt_race(e, &c, 0, JT_OP_RUN, -1, &won[5]);
    c = jt_scene_new(e);
    jt_race(e, &c, 1, JT_OP_DROP, -1, &won[5]);
    JT_CHECK_NO_LIVE_JOBS();
  }
  printf("pipeline jobs: finish won %d of %d rounds against drop\n", won[0], ROUNDS);
}

/* Not a check: how long the device thread's calls take while a heavy shader is really compiling,
 * next to the same compile made on the device thread. */
static void jt_measure(const jt_env *e, int heavy) {
  const pion_gpu_host_api *api = e->api;
  jt_scene s = jt_scene_new(e);
  const jt_pipe uni = {JT_UNIFORM, 0, 0, 0, 0, 0}, big = {JT_SOLID, 1, 1, 1, jt_salt(), heavy},
                big2 = {JT_SOLID, 1, 1, 1, jt_salt(), heavy};
  int64_t pipe = 0, out = 0;
  char *err = NULL;
  wb b = jt_batch(&uni, 1);
  CHECK_EQ(api->pipelines_new(s.dev, b.p, (int64_t)b.n, &pipe, 1, NULL, &err), 1);
  free(b.p);
  wb pass = jt_encode_pass(&s, JT_UNIFORM, pipe, s.ub);
  int64_t job = jt_job(e, s.dev, &big, 1);
  jt_runner r;
  double worst = 0, t0 = jt_now_ms();
  jt_runner_start(&r, e, 0, job);
  int frames = 0, rc = PION_GPU_E_INVALID_ARGUMENT;
  while (rc == PION_GPU_E_INVALID_ARGUMENT) {
    const float c[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    double a = jt_now_ms();
    CHECK_EQ(api->buffer_update(s.dev, s.ub, 0, c, sizeof c, &err), PION_GPU_OK);
    CHECK_EQ(e->pass(e->ctx, s.dev, s.rt, pass.p, (int64_t)pass.n, 0, &err), PION_GPU_OK);
    double d = jt_now_ms() - a;
    worst = d > worst ? d : worst;
    frames++;
    drop_err(&err);
    rc = api->pipeline_job_finish(s.dev, job, &out, 1, NULL, &err);
    drop_err(&err);
    jt_sleep_ms(1);
  }
  double total = jt_now_ms() - t0;
  jt_join(r.th);
  CHECK_EQ(rc, 1);
  jt_draw(e, &s, JT_SOLID, out, 1, 1, 1);
  b = jt_batch(&big2, 1);
  t0 = jt_now_ms();
  CHECK_EQ(api->pipelines_new(s.dev, b.p, (int64_t)b.n, &out, 1, NULL, &err), 1);
  double sync = jt_now_ms() - t0;
  free(b.p);
  free(pass.p);
  printf("pipeline jobs: a shader of %d statements: job %.1f ms, during it %d update + pass on the "
         "device thread, the longest %.2f ms; compiled on the device thread it blocks %.1f ms\n",
         heavy, total, frames, worst, sync);
  api->device_close(s.dev);
}

static int jt_cmp_ms(const void *a, const void *b) {
  double x = *(const double *)a, y = *(const double *)b;
  return (x > y) - (x < y);
}

/* Not a check: the first draw with a fresh pipeline next to the second, each until its pixels are
 * read back, for a pipeline a job made and one `pipelines_new` made. What the first takes longer
 * the driver had put off until then. PION_GPU_JOB_FIRST_DRAW: statements of the shader (16; some
 * drivers need seconds for a hundred). */
static void jt_first_draw(const jt_env *e) {
  enum { ROUNDS = 5 };
  const char *hs = getenv("PION_GPU_JOB_FIRST_DRAW");
  const int heavy = hs ? atoi(hs) : 16;
  double ms[2][3][ROUNDS]; /* made by a job, or not; made, first draw, second draw */
  jt_scene s = jt_scene_new(e);
  for (int i = 0; i < 2 * ROUNDS; i++) {
    const int sync = i % 2, k = i / 2;
    const jt_pipe p = {JT_SOLID, 1, 0, 1, jt_salt(), heavy};
    int64_t pipe = 0;
    double t = jt_now_ms();
    if (sync) {
      wb b = jt_batch(&p, 1);
      CHECK_EQ(e->api->pipelines_new(s.dev, b.p, (int64_t)b.n, &pipe, 1, NULL, NULL), 1);
      free(b.p);
    } else {
      int64_t job = jt_job(e, s.dev, &p, 1);
      CHECK_EQ(jt_run_on_worker(e, job), PION_GPU_OK);
      CHECK_EQ(jt_finish(e, s.dev, job, &pipe, 1), 1);
    }
    for (int j = 0; j < 3; j++) {
      if (j) {
        jt_draw(e, &s, JT_SOLID, pipe, 1, 0, 1);
      }
      double now = jt_now_ms();
      ms[sync][j][k] = now - t;
      t = now;
    }
    e->api->pipeline_destroy(s.dev, pipe);
  }
  e->api->device_close(s.dev);
  for (int sync = 0; sync < 2; sync++) {
    for (int j = 0; j < 3; j++) {
      qsort(ms[sync][j], ROUNDS, sizeof(double), jt_cmp_ms);
    }
    printf("pipeline jobs: a shader of %d statements made by %s: %.2f ms, first draw %.2f ms, "
           "second %.2f ms (medians of %d)\n",
           heavy, sync ? "pipelines_new" : "a job", ms[sync][0][ROUNDS / 2], ms[sync][1][ROUNDS / 2],
           ms[sync][2][ROUNDS / 2], ROUNDS);
  }
}

/* ---- Leaving the process during a compile ---- */

#ifdef PION_GPU_TESTING
static _Atomic int jt_child_linger;
static int jt_at_end, jt_at_exit, jt_runs_at_exit; /* inside the driver at these moments */

static int jt_in_driver(void) {
  return atomic_load(&jt_entered) > atomic_load(&jt_left) ||
         atomic_load(&jt_making) > atomic_load(&jt_made);
}

/* Registered last, so it is the first thing `exit` runs. */
static void jt_child_exits(void) {
  jt_at_exit = jt_in_driver();
  jt_runs_at_exit = atomic_load(&jt_runs);
}

/* Registered before the driver was loaded, so it runs after the driver's own exit handlers: a
 * compile that outlives them, and goes on for a while, is the worst case. */
static void jt_child_at_exit(void) {
  int late = 0;
  if (atomic_load(&jt_child_linger)) {
    jt_sleep_ms(100);
    late = jt_in_driver();
  }
  printf("child %d %d %d %d\n", jt_at_end, jt_at_exit, jt_runs_at_exit, late);
  fflush(stdout);
}

/* Call first thing in main: `--job-exit-child <k>` makes this process a child. Returns k + 1. */
static int jt_child_index(int argc, char **argv) {
  if (argc != 3 || strcmp(argv[1], "--job-exit-child") != 0) {
    return 0;
  }
  atexit(jt_child_at_exit);
  return atoi(argv[2]) + 1;
}

/* The child: leaves with the compile inside the driver. Bit 0 of `k`: the device is closed first;
 * bit 1: other exit handlers take 100 ms; bit 2: the shaders are compiled and the driver is making
 * the pipeline, where that is a step of its own. */
static void jt_exit_child(const jt_env *e, int k) {
  static jt_runner r;
  jt_device_thread = JT_SELF();
  pion_gpu_test_set_compile_hook(jt_hook);
  int64_t dev = e->adopt(e->ctx);
  const char *hs = getenv("PION_GPU_JOB_EXIT_HEAVY");
  const jt_pipe big = {JT_SOLID, 1, 1, 1, jt_salt(), hs ? atoi(hs) : e->heavy};
  int64_t job = jt_job(e, dev, &big, 1);
  jt_runner_start(&r, e, 0, job);
  jt_wait_entered(1);
  while (e->two_steps && k & 4 && atomic_load(&jt_making) < 1) { /* no sleep: the step is short */
  }
  jt_sleep_ms((k / 8) % 10 * 5);
  jt_at_end = jt_in_driver();
  if (k & 1) {
    e->api->device_close(dev);
  }
  if (e->exit_waits) {
    e->api->pipeline_job_drop(job); /* nothing after a close */
    double t = jt_now_ms();
    jt_join(r.th);
    printf("waited %.1f\n", jt_now_ms() - t);
  } else {
    jt_detach(r.th);
  }
  atomic_store(&jt_child_linger, k & 2);
  atexit(jt_child_exits);
  exit(g_failed ? 1 : 0);
}

/* Runs `n` children (PION_GPU_JOB_EXIT_RUNS, 8) and checks that all of them end normally. */
static void jt_exit_parent(const jt_env *e, const char *self) {
  const char *ns = getenv("PION_GPU_JOB_EXIT_RUNS");
  int n = ns ? atoi(ns) : 8, told = 0, bad = 0;
  int sum[4] = {0}; /* children inside the driver as they ended the job; at exit; `run` not back at
                     * exit; inside 100 ms after the driver's exit handlers */
  double waited = 0;
#if !defined(_WIN32)
  /* Exiting with the worker still running is the point; and memory the driver's thread holds at
   * that moment is no leak. */
  setenv("TSAN_OPTIONS", "report_thread_leaks=0:atexit_sleep_ms=0", 0);
  setenv("ASAN_OPTIONS", "detect_leaks=0", 0);
#endif
  enum { WIDTH = 4 }; /* children at a time */
  FILE *fs[WIDTH] = {NULL};
  for (int k = 0; k < n; k++) {
    char cmd[4096], line[256] = "";
    fflush(NULL);
    for (int i = k; k % WIDTH == 0 && i < k + WIDTH && i < n; i++) {
      snprintf(cmd, sizeof cmd, "\"%s\" --job-exit-child %d", self, i);
      fs[i - k] = jt_popen(cmd, "r");
    }
    FILE *f = fs[k % WIDTH];
    CHECK(f != NULL);
    if (!f) {
      continue;
    }
    while (fgets(line, sizeof line, f)) {
      int v[4];
      if (sscanf(line, "child %d %d %d %d", &v[0], &v[1], &v[2], &v[3]) == 4) {
        told++;
        for (int i = 0; i < 4; i++) {
          sum[i] += v[i] > 0;
        }
      }
      double ms = strncmp(line, "waited ", 7) ? 0 : atof(line + 7);
      waited = ms > waited ? ms : waited;
    }
    int st = jt_pclose(f);
    if (st != 0) {
      bad++;
      fprintf(stderr, "pipeline jobs: exit child %d ended with status 0x%x\n", k, (unsigned)st);
    }
  }
  CHECK_EQ(bad, 0);
  CHECK_EQ(told, n);
  if (e->exit_waits) {
    CHECK(n == 0 || sum[0] > 0); /* there was something to wait for */
    CHECK_EQ(sum[2], 0);
    printf("pipeline jobs: %d of %d processes ended their job inside the driver, waited for `run` "
           "(at most %.1f ms) and called exit with %d still running, %d ended abnormally\n",
           sum[0], n, waited, sum[2], bad);
    return;
  }
  CHECK(n == 0 || sum[1] > 0);
  printf("pipeline jobs: %d of %d processes called exit with the compile inside the driver (%d were "
         "there 100 ms after the driver's exit handlers), %d ended abnormally\n",
         sum[1], n, sum[3], bad);
}
#else
static int jt_child_index(int argc, char **argv) {
  (void)argc;
  (void)argv;
  return 0;
}
#endif

/* ---- All of it ---- */

/* The table's layout before jobs were added, written out once more: it must never change. */
#define JT_FIRST_API(X)                                                                     \
  X(struct_size) X(version) X(backend_name) X(free) X(device_adopt) X(device_caps)          \
  X(device_close) X(buffer_new) X(buffer_update) X(buffer_destroy) X(texture_new)           \
  X(texture_wrap) X(texture_destroy) X(sampler_new) X(sampler_destroy) X(rt_new_ex)         \
  X(rt_wrap) X(rt_texture) X(rt_depth_texture) X(rt_size) X(rt_destroy) X(pipeline_new)     \
  X(pipelines_new) X(pipeline_destroy) X(render_pass_host)
typedef struct jt_first_api {
  uint32_t struct_size, version;
  void (*backend_name)(void), (*free)(void), (*device_adopt)(void), (*device_caps)(void),
      (*device_close)(void), (*buffer_new)(void), (*buffer_update)(void), (*buffer_destroy)(void),
      (*texture_new)(void), (*texture_wrap)(void), (*texture_destroy)(void), (*sampler_new)(void),
      (*sampler_destroy)(void), (*rt_new_ex)(void), (*rt_wrap)(void), (*rt_texture)(void),
      (*rt_depth_texture)(void), (*rt_size)(void), (*rt_destroy)(void), (*pipeline_new)(void),
      (*pipelines_new)(void), (*pipeline_destroy)(void), (*render_pass_host)(void);
} jt_first_api;

static void jt_run(const jt_env *e, const char *self) {
  jt_detach(jt_spawn(jt_watchdog, NULL));
  const pion_gpu_host_api *api = e->api;
  CHECK(PION_GPU_HOST_API_HAS(api, pipeline_job_drop));
  CHECK(api->pipeline_job_new && api->pipeline_job_run && api->pipeline_job_finish &&
        api->pipeline_job_drop);
  /* The jobs came last: a table that ends at `render_pass_host` is told apart, and has kept the
   * layout hosts were built with. */
#define JT_SAME_PLACE(f)                                                             \
  _Static_assert(offsetof(pion_gpu_host_api, f) == offsetof(jt_first_api, f) &&      \
                     sizeof(((pion_gpu_host_api *)0)->f) == sizeof(((jt_first_api *)0)->f), \
                 "the host table changed before its end: " #f);
  JT_FIRST_API(JT_SAME_PLACE)
  _Static_assert(offsetof(pion_gpu_host_api, pipeline_job_new) == sizeof(jt_first_api),
                 "the jobs follow the first table at once");
  pion_gpu_host_api old = *api;
  old.struct_size = (uint32_t)offsetof(pion_gpu_host_api, pipeline_job_new);
  CHECK(PION_GPU_HOST_API_HAS(&old, render_pass_host));
  CHECK(!PION_GPU_HOST_API_HAS(&old, pipeline_job_new));
  old.struct_size = (uint32_t)(offsetof(pion_gpu_host_api, pipeline_job_drop) +
                               sizeof old.pipeline_job_drop);
  CHECK(PION_GPU_HOST_API_HAS(&old, pipeline_job_drop));
  CHECK(!PION_GPU_HOST_API_HAS(&old, gles3_batch_begin));
  CHECK(!PION_GPU_HOST_API_HAS(&old, gles3_batch_end));
  CHECK(PION_GPU_HOST_API_HAS(api, gles3_batch_end));
  CHECK(api->gles3_batch_begin && api->gles3_batch_end);
#ifdef PION_GPU_TESTING
  jt_device_thread = JT_SELF();
  pion_gpu_test_set_compile_hook(jt_hook);
#endif
  JT_STEP("jt_test_results");
  jt_test_results(e);
  JT_STEP("jt_test_handles");
  jt_test_handles(e);
#ifdef PION_GPU_TESTING
  JT_STEP("jt_test_gate");
  jt_test_gate(e);
  JT_STEP("jt_test_parallel");
  jt_test_parallel(e);
  JT_STEP("jt_test_drop_and_close");
  jt_test_drop_and_close(e);
  JT_STEP("jt_test_dropped");
  jt_test_dropped(e);
  JT_STEP("jt_test_cancel");
  jt_test_cancel(e);
  JT_STEP("jt_test_lost");
  jt_test_lost(e);
#endif
  JT_STEP("jt_test_races");
  jt_test_races(e);
  JT_STEP("jt_first_draw");
  jt_first_draw(e);
  if (getenv("PION_GPU_JOB_MEASURE")) {
    JT_STEP("jt_measure");
    jt_measure(e, atoi(getenv("PION_GPU_JOB_MEASURE")));
  }
#ifdef PION_GPU_TESTING
  pion_gpu_test_set_compile_hook(NULL);
  JT_STEP("jt_exit_parent");
  jt_exit_parent(e, self);
#else
  (void)self;
#endif
  JT_STEP("the tests after the shared ones");
}

#endif
