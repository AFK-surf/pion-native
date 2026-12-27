/* Standalone C11 test of the GPU bridge: handle safety (forged / stale / foreign / closed
 * handles, double destroy and close, generation reuse), argument validation before any backend
 * call, and real rendering checked pixel by pixel through `pion_gpu_read_rgba8`: clears, RGBA
 * channel order and top-left origin, winding and culling, depth test, alpha blending,
 * viewport and scissor, indexed draws, RGBA8 / sRGB / RG16F textures, render-to-texture
 * orientation, 4x MSAA, shader compile and link errors, and concurrent use of one device from
 * several threads (destroy and close racing with draws).
 *
 * Without a usable GPU backend (no libEGL / GLES 3 driver, no Metal device, or Windows) the
 * rendering part reports itself skipped, unless PION_GPU_REQUIRE_DEVICE=1. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "pion_gpu.h"
#include "pion_gpu_host.h"

#include <stdatomic.h>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef HANDLE t_thread;
typedef struct t_start_arg {
  void *(*fn)(void *);
  void *arg;
} t_start_arg;
static DWORD WINAPI t_trampoline(LPVOID p) {
  t_start_arg a = *(t_start_arg *)p;
  free(p);
  a.fn(a.arg);
  return 0;
}
static void t_create(t_thread *th, void *(*fn)(void *), void *arg) {
  t_start_arg *a = (t_start_arg *)malloc(sizeof *a);
  if (!a) {
    abort();
  }
  a->fn = fn;
  a->arg = arg;
  *th = CreateThread(NULL, 0, t_trampoline, a, 0, NULL);
  if (!*th) {
    free(a);
    abort();
  }
}
static void t_join(t_thread th) {
  WaitForSingleObject(th, INFINITE);
  CloseHandle(th);
}
static void t_yield(void) { SwitchToThread(); }
#else
#include <pthread.h>
#include <sched.h>
typedef pthread_t t_thread;
static void t_create(t_thread *th, void *(*fn)(void *), void *arg) {
  pthread_create(th, NULL, fn, arg);
}
static void t_join(t_thread th) { pthread_join(th, NULL); }
static void t_yield(void) { sched_yield(); }
#endif
#if defined(__linux__)
#include <dlfcn.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
/* Mesa / the system GL stack allocate process-lifetime state we never own (the EGL display is
 * kept for the life of the process by design). */
const char *__lsan_default_suppressions(void);
const char *__lsan_default_suppressions(void) {
  return "leak:libEGL\nleak:libGLESv2\nleak:libgallium\nleak:_dri.so\nleak:libLLVM\nleak:libglapi\n"
         "leak:libexpat\nleak:libdrm\n";
}
#endif

static int g_checks, g_failed;

#define CHECK(cond)                                                          \
  do {                                                                       \
    g_checks++;                                                              \
    if (!(cond)) {                                                           \
      g_failed++;                                                            \
      fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
    }                                                                        \
  } while (0)

#define CHECK_EQ(a, b)                                                                          \
  do {                                                                                          \
    long long va_ = (long long)(a), vb_ = (long long)(b);                                       \
    g_checks++;                                                                                 \
    if (va_ != vb_) {                                                                           \
      g_failed++;                                                                               \
      fprintf(stderr, "%s:%d: CHECK_EQ failed: %s = %lld, %s = %lld\n", __FILE__, __LINE__, #a, \
              va_, #b, vb_);                                                                    \
    }                                                                                           \
  } while (0)

/* ---- Descriptor writer (the format `src/gpu.pion` produces) ---- */

typedef struct wb {
  unsigned char *p;
  size_t n, cap;
} wb;

static void wb_put(wb *b, const void *src, size_t n) {
  if (b->n + n > b->cap) {
    size_t c = b->cap ? b->cap * 2 : 256;
    while (c < b->n + n) {
      c *= 2;
    }
    unsigned char *q = (unsigned char *)realloc(b->p, c);
    if (!q) {
      abort();
    }
    b->p = q;
    b->cap = c;
  }
  memcpy(b->p + b->n, src, n);
  b->n += n;
}

static void w32(wb *b, int32_t v) {
  unsigned char q[4] = {(unsigned char)v, (unsigned char)(v >> 8), (unsigned char)(v >> 16),
                        (unsigned char)((uint32_t)v >> 24)};
  wb_put(b, q, 4);
}

static void w64(wb *b, int64_t v) {
  w32(b, (int32_t)(uint32_t)((uint64_t)v & 0xFFFFFFFFu));
  w32(b, (int32_t)(uint32_t)((uint64_t)v >> 32));
}

static void wf(wb *b, float f) {
  uint32_t u;
  memcpy(&u, &f, 4);
  w32(b, (int32_t)u);
}

static void wstr(wb *b, const char *s) {
  w32(b, (int32_t)strlen(s));
  wb_put(b, s, strlen(s));
}

typedef struct tpipe {
  const char *vs, *fs, *msl, *msl_vs, *msl_fs;
  const char *hlsl, *hlsl_vs, *hlsl_fs; /* v0.4 extension, written when `hlsl != NULL` */
  int n_ub;
  int ub_slot[4];
  const char *ub_name[4];
  int n_tb;
  int tb_tex[4], tb_samp[4];
  const char *tb_name[4];
  int stride, n_attrs;
  int attr[8][4]; /* location, format, offset, stream (v0.2 extension) */
  int color_format, has_depth, samples, topology, cull, front;
  int depth_test, depth_write, depth_cmp;
  int blend, src_rgb, dst_rgb, op_rgb, src_a, dst_a, op_a;
  /* v0.2 extension, written when `ext` or `hlsl`: polygon offset, vertex buffer streams. */
  int ext, po;
  float po_factor, po_units;
  int n_streams; /* 0: one stream of `stride` */
  int stream_stride[9], stream_step[9]; /* 9: room for an over-long malformed case */
} tpipe;

static wb encode_pipe(const tpipe *p) {
  wb b = {0};
  wstr(&b, p->vs);
  wstr(&b, p->fs);
  wstr(&b, p->msl);
  wstr(&b, p->msl_vs);
  wstr(&b, p->msl_fs);
  w32(&b, p->n_ub);
  for (int i = 0; i < p->n_ub; i++) {
    w32(&b, p->ub_slot[i]);
    wstr(&b, p->ub_name[i]);
  }
  w32(&b, p->n_tb);
  for (int i = 0; i < p->n_tb; i++) {
    w32(&b, p->tb_tex[i]);
    w32(&b, p->tb_samp[i]);
    wstr(&b, p->tb_name[i]);
  }
  w32(&b, p->stride);
  w32(&b, p->n_attrs);
  for (int i = 0; i < p->n_attrs; i++) {
    w32(&b, p->attr[i][0]);
    w32(&b, p->attr[i][1]);
    w32(&b, p->attr[i][2]);
  }
  int tail[] = {p->color_format, p->has_depth, p->samples, p->topology, p->cull, p->front,
                p->depth_test,   p->depth_write, p->depth_cmp, p->blend, p->src_rgb, p->dst_rgb,
                p->op_rgb,       p->src_a,     p->dst_a,   p->op_a};
  for (size_t i = 0; i < sizeof tail / sizeof tail[0]; i++) {
    w32(&b, tail[i]);
  }
  if (p->ext || p->hlsl) {
    w32(&b, p->po);
    wf(&b, p->po_factor);
    wf(&b, p->po_units);
    int ns = p->n_streams ? p->n_streams : 1;
    w32(&b, ns);
    for (int i = 0; i < ns; i++) {
      w32(&b, p->n_streams ? p->stream_stride[i] : p->stride);
      w32(&b, p->n_streams ? p->stream_step[i] : PION_GPU_STEP_VERTEX);
    }
    for (int i = 0; i < p->n_attrs; i++) {
      w32(&b, p->attr[i][3]);
    }
    if (p->hlsl) {
      wstr(&b, p->hlsl);
      wstr(&b, p->hlsl_vs ? p->hlsl_vs : "");
      wstr(&b, p->hlsl_fs ? p->hlsl_fs : "");
    }
  }
  return b;
}

typedef struct tdraw {
  int64_t pipe, vb, ib;
  int u32, count, first;
  int n_u;
  int u_slot[4];
  int64_t u_buf[4];
  int n_t;
  int t_slot[4], s_slot[4];
  int64_t tex[4], samp[4];
  int sc, sx, sy, sw, sh;
  int inst;        /* v0.2 extension (tpass.ext): instances (written as given) */
  int n_vb;        /* streams (0: 1) */
  int64_t vbx[9];  /* streams 1.. (9: room for an over-long malformed case) */
} tdraw;

typedef struct tpass {
  int has_cc;
  float cc[4];
  int has_cd;
  float cd;
  int vx, vy, vw, vh;
  int ext; /* write the v0.2 per-draw extension */
} tpass;

static wb encode_pass(const tpass *p, const tdraw *d, int n) {
  wb b = {0};
  w32(&b, p->has_cc);
  for (int i = 0; i < 4; i++) {
    wf(&b, p->cc[i]);
  }
  w32(&b, p->has_cd);
  wf(&b, p->cd);
  w32(&b, p->vx);
  w32(&b, p->vy);
  w32(&b, p->vw);
  w32(&b, p->vh);
  w32(&b, n);
  for (int i = 0; i < n; i++) {
    w64(&b, d[i].pipe);
    w64(&b, d[i].vb);
    w64(&b, d[i].ib);
    w32(&b, d[i].u32);
    w32(&b, d[i].count);
    w32(&b, d[i].first);
    w32(&b, d[i].n_u);
    for (int k = 0; k < d[i].n_u; k++) {
      w32(&b, d[i].u_slot[k]);
      w64(&b, d[i].u_buf[k]);
    }
    w32(&b, d[i].n_t);
    for (int k = 0; k < d[i].n_t; k++) {
      w32(&b, d[i].t_slot[k]);
      w32(&b, d[i].s_slot[k]);
      w64(&b, d[i].tex[k]);
      w64(&b, d[i].samp[k]);
    }
    w32(&b, d[i].sc);
    w32(&b, d[i].sx);
    w32(&b, d[i].sy);
    w32(&b, d[i].sw);
    w32(&b, d[i].sh);
  }
  if (p->ext) {
    for (int i = 0; i < n; i++) {
      int nvb = d[i].n_vb ? d[i].n_vb : 1;
      w32(&b, d[i].inst);
      w32(&b, nvb);
      for (int k = 1; k < nvb; k++) {
        w64(&b, d[i].vbx[k]);
      }
    }
  }
  return b;
}

/* ---- Shaders (GLSL ES 3.00 and the equivalent MSL) ---- */

static const char *VS_COLOR =
    "#version 300 es\n"
    "layout(location = 0) in vec3 a_pos;\n"
    "layout(location = 1) in vec4 a_col;\n"
    "out vec4 v_col;\n"
    "void main() { v_col = a_col; gl_Position = vec4(a_pos, 1.0); }\n";
static const char *FS_COLOR =
    "#version 300 es\n"
    "precision highp float;\n"
    "in vec4 v_col;\n"
    "out vec4 o_col;\n"
    "void main() { o_col = v_col; }\n";
static const char *MSL_COLOR =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct VIn { float3 pos [[attribute(0)]]; float4 col [[attribute(1)]]; };\n"
    "struct VOut { float4 pos [[position]]; float4 col; };\n"
    "vertex VOut vs_color(VIn v [[stage_in]]) { VOut o; o.pos = float4(v.pos, 1.0); o.col = v.col; return o; }\n"
    "fragment float4 fs_color(VOut v [[stage_in]]) { return v.col; }\n";
static const char *HLSL_COLOR =
    "struct VIn { float3 pos : ATTR0; float4 col : ATTR1; };\n"
    "struct VOut { float4 pos : SV_Position; float4 col : COLOR0; };\n"
    "VOut vs_color(VIn v) { VOut o; o.pos = float4(v.pos, 1.0); o.col = v.col; return o; }\n"
    "float4 fs_color(VOut v) : SV_Target { return v.col; }\n";

static const char *VS_TEX =
    "#version 300 es\n"
    "layout(location = 0) in vec2 a_pos;\n"
    "layout(location = 1) in vec2 a_uv;\n"
    "out vec2 v_uv;\n"
    "void main() { v_uv = a_uv; gl_Position = vec4(a_pos, 0.0, 1.0); }\n";
static const char *FS_TEX =
    "#version 300 es\n"
    "precision highp float;\n"
    "uniform sampler2D u_tex;\n"
    "layout(std140) uniform _U_frame { vec4 tint; vec4 mode; };\n"
    "in vec2 v_uv;\n"
    "out vec4 o_col;\n"
    "void main() {\n"
    "  vec4 t = texture(u_tex, v_uv);\n"
    "  o_col = mode.x > 0.5 ? vec4(t.r, t.g, 0.0, 1.0) * tint : t * tint;\n"
    "}\n";
static const char *MSL_TEX =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct VIn { float2 pos [[attribute(0)]]; float2 uv [[attribute(1)]]; };\n"
    "struct VOut { float4 pos [[position]]; float2 uv; };\n"
    "struct U { float4 tint; float4 mode; };\n"
    "vertex VOut vs_tex(VIn v [[stage_in]]) { VOut o; o.pos = float4(v.pos, 0.0, 1.0); o.uv = v.uv; return o; }\n"
    "fragment float4 fs_tex(VOut v [[stage_in]], constant U& u [[buffer(0)]],\n"
    "                       texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
    "  float4 c = t.sample(s, v.uv);\n"
    "  return u.mode.x > 0.5 ? float4(c.r, c.g, 0.0, 1.0) * u.tint : c * u.tint;\n"
    "}\n";
static const char *HLSL_TEX =
    "cbuffer _U_frame : register(b0) { float4 tint; float4 mode; };\n"
    "Texture2D<float4> u_tex : register(t0);\n"
    "SamplerState u_samp : register(s0);\n"
    "struct VIn { float2 pos : ATTR0; float2 uv : ATTR1; };\n"
    "struct VOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VOut vs_tex(VIn v) { VOut o; o.pos = float4(v.pos, 0.0, 1.0); o.uv = v.uv; return o; }\n"
    "float4 fs_tex(VOut v) : SV_Target {\n"
    "  float4 c = u_tex.Sample(u_samp, v.uv);\n"
    "  return mode.x > 0.5 ? float4(c.r, c.g, 0.0, 1.0) * tint : c * tint;\n"
    "}\n";

static tpipe color_pipe(void) {
  tpipe p;
  memset(&p, 0, sizeof p);
  p.vs = VS_COLOR;
  p.fs = FS_COLOR;
  p.msl = MSL_COLOR;
  p.msl_vs = "vs_color";
  p.msl_fs = "fs_color";
  p.hlsl = HLSL_COLOR;
  p.hlsl_vs = "vs_color";
  p.hlsl_fs = "fs_color";
  p.stride = 28;
  p.n_attrs = 2;
  p.attr[0][0] = 0, p.attr[0][1] = PION_GPU_VF_FLOAT32X3, p.attr[0][2] = 0;
  p.attr[1][0] = 1, p.attr[1][1] = PION_GPU_VF_FLOAT32X4, p.attr[1][2] = 12;
  p.color_format = PION_GPU_FMT_RGBA8_UNORM;
  p.samples = 1;
  p.depth_cmp = PION_GPU_CMP_LESS;
  p.src_rgb = p.src_a = PION_GPU_BLEND_ONE;
  return p;
}

static tpipe tex_pipe(void) {
  tpipe p;
  memset(&p, 0, sizeof p);
  p.vs = VS_TEX;
  p.fs = FS_TEX;
  p.msl = MSL_TEX;
  p.msl_vs = "vs_tex";
  p.msl_fs = "fs_tex";
  p.hlsl = HLSL_TEX;
  p.hlsl_vs = "vs_tex";
  p.hlsl_fs = "fs_tex";
  p.n_ub = 1;
  p.ub_slot[0] = 0;
  p.ub_name[0] = "_U_frame";
  p.n_tb = 1;
  p.tb_tex[0] = 0;
  p.tb_samp[0] = 0;
  p.tb_name[0] = "u_tex";
  p.stride = 16;
  p.n_attrs = 2;
  p.attr[0][0] = 0, p.attr[0][1] = PION_GPU_VF_FLOAT32X2, p.attr[0][2] = 0;
  p.attr[1][0] = 1, p.attr[1][1] = PION_GPU_VF_FLOAT32X2, p.attr[1][2] = 8;
  p.color_format = PION_GPU_FMT_RGBA8_UNORM;
  p.samples = 1;
  p.depth_cmp = PION_GPU_CMP_LESS;
  p.src_rgb = p.src_a = PION_GPU_BLEND_ONE;
  return p;
}

static int64_t make_pipe(int64_t dev, const tpipe *p, char **err) {
  wb b = encode_pipe(p);
  int64_t h = pion_gpu_pipeline_new(dev, b.p, (int64_t)b.n, err);
  free(b.p);
  return h;
}

static int run_pass(int64_t dev, int64_t rt, const tpass *p, const tdraw *d, int n, char **err) {
  wb b = encode_pass(p, d, n);
  int rc = pion_gpu_render_pass(dev, rt, b.p, (int64_t)b.n, err);
  free(b.p);
  return rc;
}

/* Quad as two CCW triangles (x0, y0) .. (x1, y1) in NDC, one color, 6 vertices of 7 floats. */
static void quad(float *v, float x0, float y0, float x1, float y1, float z, const float c[4]) {
  const float pts[6][2] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y0}, {x1, y1}, {x0, y1}};
  for (int i = 0; i < 6; i++) {
    float *o = v + i * 7;
    o[0] = pts[i][0], o[1] = pts[i][1], o[2] = z;
    memcpy(o + 3, c, 4 * sizeof(float));
  }
}

static const float RED[4] = {1, 0, 0, 1}, GREEN[4] = {0, 1, 0, 1}, BLUE[4] = {0, 0, 1, 1};

static unsigned char *read_rt(int64_t dev, int64_t rt, int w, int h) {
  unsigned char *px = (unsigned char *)malloc((size_t)w * h * 4);
  char *err = NULL;
  int rc = pion_gpu_read_rgba8(dev, rt, px, (int64_t)w * h * 4, &err);
  CHECK_EQ(rc, PION_GPU_OK);
  if (err) {
    fprintf(stderr, "read: %s\n", err);
  }
  pion_gpu_free(err);
  return px;
}

static int px_near(const unsigned char *px, int w, int x, int y, int r, int g, int b, int a, int tol) {
  const unsigned char *p = px + ((size_t)y * w + x) * 4;
  int ok = abs(p[0] - r) <= tol && abs(p[1] - g) <= tol && abs(p[2] - b) <= tol && abs(p[3] - a) <= tol;
  if (!ok) {
    fprintf(stderr, "  pixel (%d,%d) = %d %d %d %d, want %d %d %d %d\n", x, y, p[0], p[1], p[2], p[3],
            r, g, b, a);
  }
  return ok;
}

static tpass full_pass(int w, int h) {
  tpass p;
  memset(&p, 0, sizeof p);
  p.vw = w;
  p.vh = h;
  return p;
}

/* ---- Tests without a device ---- */

static void test_forged_handles(void) {
  char *err = NULL;
  const int64_t bad[] = {0, -1, 1, 65535, 65536, (int64_t)1 << 62, INT64_MAX, INT64_MIN, 0x10000 | 16383};
  unsigned char byte = 0;
  for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
    CHECK_EQ(pion_gpu_buffer_new(bad[i], PION_GPU_BUF_VERTEX, &byte, 1, &err), PION_GPU_E_INVALID_HANDLE);
    CHECK_EQ(pion_gpu_texture_new(bad[i], 1, 1, 0, 0, NULL, 0, &err), PION_GPU_E_INVALID_HANDLE);
    CHECK_EQ(pion_gpu_sampler_new(bad[i], 0, 0, 0, 0, 0, &err), PION_GPU_E_INVALID_HANDLE);
    CHECK_EQ(pion_gpu_rt_new(bad[i], 4, 4, 0, 0, 1, &err), PION_GPU_E_INVALID_HANDLE);
    CHECK_EQ(pion_gpu_rt_texture(bad[i], bad[i], &err), PION_GPU_E_INVALID_HANDLE);
    int64_t wh[2];
    CHECK_EQ(pion_gpu_rt_size(bad[i], bad[i], wh), PION_GPU_E_INVALID_HANDLE);
    CHECK_EQ(pion_gpu_buffer_update(bad[i], bad[i], 0, &byte, 1, &err), PION_GPU_E_INVALID_HANDLE);
    CHECK_EQ(pion_gpu_read_rgba8(bad[i], bad[i], &byte, 1, &err), PION_GPU_E_INVALID_HANDLE);
    pion_gpu_buffer_destroy(bad[i], bad[i]);
    pion_gpu_texture_destroy(bad[i], bad[i]);
    pion_gpu_sampler_destroy(bad[i], bad[i]);
    pion_gpu_rt_destroy(bad[i], bad[i]);
    pion_gpu_pipeline_destroy(bad[i], bad[i]);
    pion_gpu_device_close(bad[i]);
  }
  CHECK(err == NULL); /* handle errors carry no message */
}

static void test_args_before_device(void) {
  char *err = NULL;
  unsigned char d4[4] = {0};
  /* Argument checks run before the device lookup. */
  CHECK_EQ(pion_gpu_buffer_new(0, 9, d4, 4, &err), PION_GPU_E_INVALID_ARGUMENT);
  CHECK(err != NULL);
  pion_gpu_free(err);
  err = NULL;
  CHECK_EQ(pion_gpu_buffer_new(0, PION_GPU_BUF_VERTEX, d4, 0, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_buffer_new(0, PION_GPU_BUF_VERTEX, NULL, 4, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_buffer_new(0, PION_GPU_BUF_INDEX32, d4, 2, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_buffer_new(0, PION_GPU_BUF_VERTEX, d4, PION_GPU_MAX_BUFFER_BYTES + 1, NULL),
           PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_texture_new(0, 0, 1, 0, 0, NULL, 0, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_texture_new(0, 1, -3, 0, 0, NULL, 0, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_texture_new(0, 20000, 1, 0, 0, NULL, 0, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_texture_new(0, 1, 1, PION_GPU_FMT_DEPTH32_FLOAT, 0, NULL, 0, NULL),
           PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_texture_new(0, 1, 1, 77, 0, NULL, 0, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_texture_new(0, 1, 1, 0, 0, d4, 3, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_texture_new(0, 1, 1, PION_GPU_FMT_RGBA16_FLOAT, 0, d4, 4, NULL),
           PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_sampler_new(0, 3, 0, 0, 0, 0, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_sampler_new(0, 0, 0, PION_GPU_FILTER_LINEAR_MIPMAP_LINEAR, 0, 0, NULL),
           PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_sampler_new(0, 0, 0, 0, 6, 0, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_sampler_new(0, 0, 0, PION_GPU_FILTER_NEAREST_MIPMAP_NEAREST, 0, 0, NULL),
           PION_GPU_E_INVALID_ARGUMENT);
  for (int f = PION_GPU_FILTER_NEAREST_MIPMAP_NEAREST; f <= PION_GPU_FILTER_NEAREST_MIPMAP_LINEAR; f++) {
    CHECK_EQ(pion_gpu_sampler_new(0, 0, 0, 0, f, 0, NULL), PION_GPU_E_INVALID_HANDLE); /* accepted */
  }
  /* v0.2 render targets and textures. */
  CHECK_EQ(pion_gpu_rt_new_ex(0, 4, 4, PION_GPU_FMT_NONE, PION_GPU_FMT_NONE, 1, 0, NULL),
           PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_rt_new_ex(0, 4, 4, PION_GPU_FMT_NONE, PION_GPU_FMT_DEPTH32_FLOAT, 4, 0, NULL),
           PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_rt_new_ex(0, 4, 4, PION_GPU_FMT_NONE, PION_GPU_FMT_DEPTH32_FLOAT, 1, 1, NULL),
           PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_rt_new_ex(0, 4, 4, PION_GPU_FMT_DEPTH32_FLOAT, PION_GPU_FMT_NONE, 1, 0, NULL),
           PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_rt_new_ex(0, 4, 4, PION_GPU_FMT_RGBA8_UNORM, PION_GPU_FMT_RGBA8_UNORM, 1, 0, NULL),
           PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_rt_new_ex(0, 4, 4, PION_GPU_FMT_RGBA8_UNORM, PION_GPU_FMT_NONE, 1, 2, NULL),
           PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_rt_new_ex(0, 4, 4, PION_GPU_FMT_RGBA32_FLOAT, PION_GPU_FMT_NONE, 1, 0, NULL),
           PION_GPU_E_INVALID_ARGUMENT);
  /* BGRA8_UNORM is host-wrapped only (never uploaded or self-created). */
  CHECK_EQ(pion_gpu_texture_new(0, 4, 4, PION_GPU_FMT_BGRA8_UNORM, 0, NULL, 0, NULL),
           PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_rt_new(0, 4, 4, PION_GPU_FMT_BGRA8_UNORM, 0, 1, NULL),
           PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_rt_new_ex(0, 4, 4, PION_GPU_FMT_BGRA8_UNORM, PION_GPU_FMT_NONE, 1, 0, NULL),
           PION_GPU_E_INVALID_ARGUMENT);
  /* Host adoption table & argument checks before device. */
  const pion_gpu_host_api *api = pion_gpu_host_api_v1();
  CHECK(api != NULL && api->struct_size == sizeof *api && api->version == PION_GPU_HOST_API_VERSION);
  CHECK(api->backend_name && api->free && api->device_adopt && api->device_caps &&
        api->device_close && api->buffer_new && api->buffer_update && api->buffer_destroy &&
        api->texture_new && api->texture_wrap && api->texture_destroy && api->sampler_new &&
        api->sampler_destroy && api->rt_new_ex && api->rt_wrap && api->rt_texture &&
        api->rt_depth_texture && api->rt_size && api->rt_destroy && api->pipeline_new &&
        api->pipelines_new && api->pipeline_destroy && api->render_pass_host);
  CHECK_EQ(pion_gpu_device_caps(0, NULL, NULL), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_host_caps caps = {PION_GPU_HOST_CAPS_V1_SIZE - 1, 0, 0, 0, 0, 0, 0};
  CHECK_EQ(pion_gpu_device_caps(0, &caps, NULL), PION_GPU_E_INVALID_ARGUMENT);
  caps.struct_size = PION_GPU_HOST_CAPS_V1_SIZE;
  CHECK_EQ(pion_gpu_device_caps(0, &caps, NULL), PION_GPU_E_INVALID_HANDLE);
  CHECK_EQ(pion_gpu_device_adopt(NULL, NULL), PION_GPU_E_INVALID_ARGUMENT);
  int dummy = 0;
  pion_gpu_host_device hd = {(uint32_t)sizeof hd - 1, PION_GPU_HOST_METAL, &dummy, NULL};
  CHECK_EQ(pion_gpu_device_adopt(&hd, NULL), PION_GPU_E_INVALID_ARGUMENT);
  hd.struct_size = (uint32_t)sizeof hd;
  hd.backend = 99;
  CHECK_EQ(pion_gpu_device_adopt(&hd, NULL), PION_GPU_E_INVALID_ARGUMENT);
  hd.backend = PION_GPU_HOST_METAL;
  hd.device = NULL;
  CHECK_EQ(pion_gpu_device_adopt(&hd, NULL), PION_GPU_E_INVALID_ARGUMENT);
  hd.device = &dummy;
  hd.context = &dummy;
  CHECK_EQ(pion_gpu_device_adopt(&hd, NULL), PION_GPU_E_INVALID_ARGUMENT);
  hd.backend = PION_GPU_HOST_D3D11;
  hd.context = NULL;
  CHECK_EQ(pion_gpu_device_adopt(&hd, NULL), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_host_texture ht = {(uint32_t)sizeof ht, &dummy, 4, 4, PION_GPU_FMT_BGRA8_UNORM, 1};
  CHECK_EQ(pion_gpu_texture_wrap(0, NULL, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_texture_wrap(0, &ht, NULL), PION_GPU_E_INVALID_HANDLE);
  CHECK_EQ(pion_gpu_rt_wrap(0, NULL, PION_GPU_FMT_NONE, 1, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_rt_wrap(0, &ht, PION_GPU_FMT_NONE, 1, NULL), PION_GPU_E_INVALID_HANDLE);
  CHECK_EQ(pion_gpu_render_pass_host(0, 0, NULL, 0, NULL, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_rt_new(0, 4, 4, PION_GPU_FMT_RGBA32_FLOAT, 0, 1, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_rt_new(0, 4, 4, PION_GPU_FMT_NONE, 1, 1, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_rt_new_ex(0, 4, 4, PION_GPU_FMT_NONE, PION_GPU_FMT_DEPTH24_STENCIL8, 1, 0, NULL),
           PION_GPU_E_INVALID_HANDLE); /* accepted */
  CHECK_EQ(pion_gpu_texture_new(0, 1, 1, PION_GPU_FMT_RGBA32_FLOAT, 1, NULL, 0, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_texture_new(0, 1, 1, PION_GPU_FMT_RGBA32_FLOAT, 0, d4, 4, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_texture_new(0, 1, 1, PION_GPU_FMT_RGBA32_FLOAT, 0, NULL, 0, NULL), PION_GPU_E_INVALID_HANDLE);
  CHECK_EQ(pion_gpu_rt_depth_texture(0, 0, NULL), PION_GPU_E_INVALID_HANDLE);
  CHECK_EQ(pion_gpu_texture_generate_mipmaps(0, 0, NULL), PION_GPU_E_INVALID_HANDLE);
  CHECK_EQ(pion_gpu_read_rgba16f(0, 0, d4, 4, NULL), PION_GPU_E_INVALID_HANDLE);
  CHECK_EQ(pion_gpu_sampler_new(0, 0, 0, 0, 0, 9, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_rt_new(0, 4, 4, 0, 0, 2, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_rt_new(0, 0, 4, 0, 0, 1, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_rt_new(0, 4, 4, PION_GPU_FMT_DEPTH24_STENCIL8, 0, 1, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_pipeline_new(0, NULL, 0, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(pion_gpu_render_pass(0, 0, NULL, 0, NULL), PION_GPU_E_INVALID_ARGUMENT);
}

/* Every truncation of a valid descriptor, and a few corrupted fields, are refused cleanly. */
static void test_malformed_descriptors(void) {
  /* Pure v0.1 descriptor (no v0.2/v0.4 tail). */
  tpipe p = tex_pipe();
  p.hlsl = NULL;
  wb b = encode_pipe(&p);
  CHECK_EQ(pion_gpu_pipeline_new(0, b.p, (int64_t)b.n, NULL), PION_GPU_E_INVALID_HANDLE);
  for (size_t cut = 1; cut < b.n; cut += (cut < 64 ? 1 : 37)) {
    CHECK_EQ(pion_gpu_pipeline_new(0, b.p, (int64_t)cut, NULL), PION_GPU_E_INVALID_ARGUMENT);
  }
  wb extra = encode_pipe(&p);
  w32(&extra, 0);
  CHECK_EQ(pion_gpu_pipeline_new(0, extra.p, (int64_t)extra.n, NULL), PION_GPU_E_INVALID_ARGUMENT);
  free(extra.p);
  /* v0.4 descriptor (HLSL tail): strided truncations across the full tail and trailing garbage
   * are refused; full descriptor reaches the device check. */
  tpipe p2 = tex_pipe();
  p2.hlsl = NULL;
  p2.ext = 1;
  wb b2 = encode_pipe(&p2);
  size_t v2_end = b2.n;
  free(b2.p);
  tpipe p3 = tex_pipe();
  p3.ext = 1;
  wb b3 = encode_pipe(&p3);
  CHECK(b3.n > v2_end);
  CHECK_EQ(pion_gpu_pipeline_new(0, b3.p, (int64_t)b3.n, NULL), PION_GPU_E_INVALID_HANDLE);
  for (size_t cut = v2_end + 1; cut < b3.n;
       cut += (cut < v2_end + 16 || cut + 16 >= b3.n) ? 1 : 13) {
    CHECK_EQ(pion_gpu_pipeline_new(0, b3.p, (int64_t)cut, NULL), PION_GPU_E_INVALID_ARGUMENT);
  }
  w32(&b3, 0);
  CHECK_EQ(pion_gpu_pipeline_new(0, b3.p, (int64_t)b3.n, NULL), PION_GPU_E_INVALID_ARGUMENT);
  free(b3.p);
  /* A string length larger than the descriptor. */
  unsigned char save[4];
  memcpy(save, b.p, 4);
  b.p[0] = 0xFF, b.p[1] = 0xFF, b.p[2] = 0xFF, b.p[3] = 0x7F;
  CHECK_EQ(pion_gpu_pipeline_new(0, b.p, (int64_t)b.n, NULL), PION_GPU_E_INVALID_ARGUMENT);
  b.p[3] = 0xFF; /* negative */
  CHECK_EQ(pion_gpu_pipeline_new(0, b.p, (int64_t)b.n, NULL), PION_GPU_E_INVALID_ARGUMENT);
  memcpy(b.p, save, 4);
  free(b.p);
  struct {
    int field;
    int value;
  } bad[] = {{0, 4}, {1, -1}, {2, 3}, {3, 2}, {4, 5}, {5, 1}, {6, 99}};
  for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
    tpipe q = tex_pipe();
    switch (bad[i].field) {
      case 0: q.color_format = PION_GPU_FMT_DEPTH24_STENCIL8; break;
      case 1: q.stride = 0; break;
      case 2: q.stride = 18; break;              /* not a multiple of 4 */
      case 3: q.samples = bad[i].value; break;   /* 2 samples */
      case 4: q.attr[1][2] = 12; break;          /* float2 at 12 overflows stride 16 */
      case 5: q.attr[1][0] = 0; break;           /* duplicate location */
      case 6: q.ub_slot[0] = 16; break;          /* slot out of range */
    }
    b = encode_pipe(&q);
    CHECK_EQ(pion_gpu_pipeline_new(0, b.p, (int64_t)b.n, NULL), PION_GPU_E_INVALID_ARGUMENT);
    free(b.p);
  }
  /* v0.2 extension fields. */
  for (int c = 0; c < 9; c++) {
    tpipe q = tex_pipe();
    q.ext = 1;
    switch (c) {
      case 0: q.po = 2; break;                                       /* not a bool */
      case 1: q.po = 1, q.po_units = 1.0f / 0.0f; break;            /* infinite */
      case 2: q.n_streams = 9; break;                               /* too many streams */
      case 3: q.n_streams = 2, q.stream_stride[0] = 8, q.stream_stride[1] = 8; break; /* != stride */
      case 4: q.n_streams = 2, q.stream_stride[0] = 16, q.stream_stride[1] = 8, q.stream_step[1] = 2; break;
      case 5: q.n_streams = 1, q.stream_stride[0] = 16, q.attr[1][3] = 1; break;   /* no stream 1 */
      case 6: q.n_streams = 2, q.stream_stride[0] = 16, q.stream_stride[1] = 6, q.attr[1][3] = 1; break;
      case 7: q.n_streams = 2, q.stream_stride[0] = 16, q.stream_stride[1] = 4, q.attr[1][3] = 1; break;
      case 8: q.color_format = PION_GPU_FMT_DEPTH32_FLOAT; break; /* depth-only without depth */
    }
    b = encode_pipe(&q);
    CHECK_EQ(pion_gpu_pipeline_new(0, b.p, (int64_t)b.n, NULL), PION_GPU_E_INVALID_ARGUMENT);
    free(b.p);
  }
  {
    tpipe q = tex_pipe();
    q.color_format = PION_GPU_FMT_RGBA32_FLOAT;
    b = encode_pipe(&q);
    CHECK_EQ(pion_gpu_pipeline_new(0, b.p, (int64_t)b.n, NULL), PION_GPU_E_INVALID_ARGUMENT);
    free(b.p);
    q = tex_pipe();
    q.ext = 1;
    q.n_streams = 2, q.stream_stride[0] = 16, q.stream_stride[1] = 8, q.stream_step[1] = 1;
    q.attr[1][3] = 1, q.attr[1][2] = 0;
    b = encode_pipe(&q); /* valid: reaches the device lookup */
    CHECK_EQ(pion_gpu_pipeline_new(0, b.p, (int64_t)b.n, NULL), PION_GPU_E_INVALID_HANDLE);
    free(b.p);
  }
  tpipe q = tex_pipe();
  q.depth_test = 1;
  q.has_depth = 1;
  q.depth_cmp = PION_GPU_CMP_NONE;
  b = encode_pipe(&q);
  CHECK_EQ(pion_gpu_pipeline_new(0, b.p, (int64_t)b.n, NULL), PION_GPU_E_INVALID_ARGUMENT);
  free(b.p);
  q = tex_pipe();
  q.ub_name[0] = "bad name";
  b = encode_pipe(&q);
  CHECK_EQ(pion_gpu_pipeline_new(0, b.p, (int64_t)b.n, NULL), PION_GPU_E_INVALID_ARGUMENT);
  free(b.p);
  /* Render pass descriptors: truncations and a huge draw count. */
  tpass ps = full_pass(4, 4);
  tdraw dr;
  memset(&dr, 0, sizeof dr);
  dr.n_u = 1;
  dr.n_t = 1;
  wb pb = encode_pass(&ps, &dr, 1);
  for (size_t cut = 1; cut < pb.n; cut++) {
    CHECK_EQ(pion_gpu_render_pass(0, 0, pb.p, (int64_t)cut, NULL), PION_GPU_E_INVALID_ARGUMENT);
  }
  free(pb.p);
  pb = encode_pass(&ps, NULL, 0);
  pb.p[pb.n - 1] = 0x7F; /* n_draws = 0x7F000000 */
  CHECK_EQ(pion_gpu_render_pass(0, 0, pb.p, (int64_t)pb.n, NULL), PION_GPU_E_INVALID_ARGUMENT);
  free(pb.p);
  ps.cc[0] = 0.0f / 0.0f;
  ps.has_cc = 1;
  pb = encode_pass(&ps, NULL, 0);
  CHECK_EQ(pion_gpu_render_pass(0, 0, pb.p, (int64_t)pb.n, NULL), PION_GPU_E_INVALID_ARGUMENT);
  free(pb.p);
  /* v0.2 pass extension: truncated, too many streams. */
  ps = full_pass(4, 4);
  ps.ext = 1;
  memset(&dr, 0, sizeof dr);
  dr.inst = 1;
  dr.n_vb = 2;
  pb = encode_pass(&ps, &dr, 1);
  for (size_t cut = pb.n - 15; cut < pb.n; cut++) {
    CHECK_EQ(pion_gpu_render_pass(0, 0, pb.p, (int64_t)cut, NULL), PION_GPU_E_INVALID_ARGUMENT);
  }
  CHECK_EQ(pion_gpu_render_pass(0, 0, pb.p, (int64_t)pb.n, NULL), PION_GPU_E_INVALID_HANDLE);
  free(pb.p);
  dr.n_vb = 9;
  pb = encode_pass(&ps, &dr, 1);
  CHECK_EQ(pion_gpu_render_pass(0, 0, pb.p, (int64_t)pb.n, NULL), PION_GPU_E_INVALID_ARGUMENT);
  free(pb.p);
  /* Well-formed but for a dead device. */
  ps = full_pass(4, 4);
  pb = encode_pass(&ps, NULL, 0);
  CHECK_EQ(pion_gpu_render_pass(12345, 678, pb.p, (int64_t)pb.n, NULL), PION_GPU_E_INVALID_HANDLE);
  free(pb.p);
}

/* ---- Rendering ---- */

#define W 16
#define H 16

static int64_t vbuf(int64_t dev, const float *v, int nfloats) {
  return pion_gpu_buffer_new(dev, PION_GPU_BUF_VERTEX, v, (int64_t)nfloats * 4, NULL);
}

static void test_clear_and_orientation(int64_t dev) {
  char *err = NULL;
  int64_t rt = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  CHECK(rt > 0);
  int64_t wh[2] = {0, 0};
  CHECK_EQ(pion_gpu_rt_size(dev, rt, wh), PION_GPU_OK);
  CHECK_EQ(wh[0], W);
  CHECK_EQ(wh[1], H);
  /* A new target reads as zero. */
  unsigned char *px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 5, 5, 0, 0, 0, 0, 0));
  free(px);
  tpass ps = full_pass(W, H);
  ps.has_cc = 1;
  ps.cc[0] = 0.2f, ps.cc[1] = 0.4f, ps.cc[2] = 0.6f, ps.cc[3] = 0.8f;
  CHECK_EQ(run_pass(dev, rt, &ps, NULL, 0, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  int all = 1;
  for (int y = 0; y < H; y++) {
    for (int x = 0; x < W; x++) {
      all &= px_near(px, W, x, y, 51, 102, 153, 204, 1);
    }
  }
  CHECK(all);
  free(px);

  /* Top half red, bottom half green, top-left quadrant blue (drawn last). */
  int64_t pipe = make_pipe(dev, (tpipe[]){color_pipe()}, &err);
  if (err) {
    fprintf(stderr, "pipeline: %s\n", err);
    pion_gpu_free(err);
    err = NULL;
  }
  CHECK(pipe > 0);
  float v[18 * 7];
  quad(v, -1, 0, 1, 1, 0, RED);
  quad(v + 42, -1, -1, 1, 0, 0, GREEN);
  quad(v + 84, -1, 0, 0, 1, 0, BLUE);
  int64_t vb = vbuf(dev, v, 18 * 7);
  CHECK(vb > 0);
  tdraw d;
  memset(&d, 0, sizeof d);
  d.pipe = pipe, d.vb = vb, d.count = 18;
  ps.cc[0] = 0, ps.cc[1] = 0, ps.cc[2] = 0, ps.cc[3] = 1;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 0, 0, 0, 0, 255, 255, 0));          /* top-left: blue */
  CHECK(px_near(px, W, W - 1, 0, 255, 0, 0, 255, 0));      /* top-right: red */
  CHECK(px_near(px, W, 0, H - 1, 0, 255, 0, 255, 0));      /* bottom-left: green */
  CHECK(px_near(px, W, W - 1, H - 1, 0, 255, 0, 255, 0));  /* bottom-right: green */
  CHECK(px_near(px, W, W / 2 - 1, H / 2 - 1, 0, 0, 255, 255, 0));
  CHECK(px_near(px, W, W / 2, H / 2 - 1, 255, 0, 0, 255, 0));
  free(px);

  /* Viewport from the top-left: green over the top-left quadrant only. */
  float g[6 * 7];
  quad(g, -1, -1, 1, 1, 0, GREEN);
  int64_t vg = vbuf(dev, g, 6 * 7);
  tpass pv = full_pass(W, H);
  pv.has_cc = 1;
  pv.cc[3] = 1;
  pv.vw = W / 2, pv.vh = H / 2;
  d.vb = vg, d.count = 6;
  CHECK_EQ(run_pass(dev, rt, &pv, &d, 1, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 0, 0, 0, 255, 0, 255, 0));
  CHECK(px_near(px, W, W / 2 - 1, H / 2 - 1, 0, 255, 0, 255, 0));
  CHECK(px_near(px, W, W / 2, 0, 0, 0, 0, 255, 0));
  CHECK(px_near(px, W, 0, H / 2, 0, 0, 0, 255, 0));
  free(px);
  /* Viewport outside the target. */
  pv.vx = W / 2 + 1;
  CHECK_EQ(run_pass(dev, rt, &pv, &d, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_free(err);
  err = NULL;

  /* Scissor from the top-left (bottom-right quadrant), clipped to the target. */
  tpass pf = full_pass(W, H);
  pf.has_cc = 1;
  pf.cc[3] = 1;
  d.sc = 1, d.sx = W / 2, d.sy = H / 2, d.sw = W * 4, d.sh = H * 4;
  CHECK_EQ(run_pass(dev, rt, &pf, &d, 1, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, W - 1, H - 1, 0, 255, 0, 255, 0));
  CHECK(px_near(px, W, W / 2, H / 2, 0, 255, 0, 255, 0));
  CHECK(px_near(px, W, W / 2 - 1, H / 2, 0, 0, 0, 255, 0));
  CHECK(px_near(px, W, 0, 0, 0, 0, 0, 255, 0));
  free(px);
  /* An empty scissor draws nothing; a negative size is refused. */
  d.sw = 0;
  CHECK_EQ(run_pass(dev, rt, &pf, &d, 1, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, W - 1, H - 1, 0, 0, 0, 255, 0));
  free(px);
  d.sw = -1;
  CHECK_EQ(run_pass(dev, rt, &pf, &d, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_free(err);
  err = NULL;

  /* Vertex range checks. */
  d.sc = 0;
  d.count = 7; /* 6 vertices in the buffer */
  CHECK_EQ(run_pass(dev, rt, &pf, &d, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_free(err);
  err = NULL;
  d.count = 6, d.first = 1;
  CHECK_EQ(run_pass(dev, rt, &pf, &d, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_free(err);
  err = NULL;
  d.first = -1;
  CHECK_EQ(run_pass(dev, rt, &pf, &d, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_free(err);
  err = NULL;
  d.first = 0, d.count = 0; /* nothing to draw: fine */
  CHECK_EQ(run_pass(dev, rt, &pf, &d, 1, &err), PION_GPU_OK);

  pion_gpu_buffer_destroy(dev, vg);
  pion_gpu_buffer_destroy(dev, vb);
  pion_gpu_pipeline_destroy(dev, pipe);
  pion_gpu_rt_destroy(dev, rt);
}

static void test_indexed_cull_depth_blend(int64_t dev) {
  char *err = NULL;
  int64_t rt = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 1, 1, &err);
  CHECK(rt > 0);
  /* Four corners of a full-screen quad; red at z 0.2 (near) and green at z 0.6 (far). */
  float v[8 * 7];
  const float xy[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
  for (int i = 0; i < 8; i++) {
    float *o = v + i * 7;
    o[0] = xy[i % 4][0], o[1] = xy[i % 4][1], o[2] = i < 4 ? 0.2f : 0.6f;
    memcpy(o + 3, i < 4 ? RED : GREEN, 16);
  }
  int64_t vb = vbuf(dev, v, 8 * 7);
  const uint16_t i16[12] = {0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
  const uint32_t i32[12] = {0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
  int64_t ib16 = pion_gpu_buffer_new(dev, PION_GPU_BUF_INDEX16, i16, sizeof i16, &err);
  int64_t ib32 = pion_gpu_buffer_new(dev, PION_GPU_BUF_INDEX32, i32, sizeof i32, &err);
  CHECK(vb > 0 && ib16 > 0 && ib32 > 0);
  tpipe p = color_pipe();
  p.has_depth = 1;
  p.depth_test = 1;
  p.depth_write = 1;
  p.depth_cmp = PION_GPU_CMP_LESS;
  int64_t pdepth = make_pipe(dev, &p, &err);
  CHECK(pdepth > 0);
  tpass ps = full_pass(W, H);
  ps.has_cc = 1;
  ps.cc[3] = 1;
  ps.has_cd = 1;
  ps.cd = 1.0f;
  /* Near red first, then far green: the depth test keeps red. */
  tdraw d[2];
  memset(d, 0, sizeof d);
  d[0].pipe = pdepth, d[0].vb = vb, d[0].ib = ib16, d[0].count = 6, d[0].first = 0;
  d[1] = d[0];
  d[1].first = 6;
  CHECK_EQ(run_pass(dev, rt, &ps, d, 2, &err), PION_GPU_OK);
  unsigned char *px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 3, 3, 255, 0, 0, 255, 0));
  free(px);
  /* Same with 32-bit indices, far first: red wins too. */
  d[0].ib = d[1].ib = ib32;
  d[0].u32 = d[1].u32 = 1;
  d[0].first = 6, d[1].first = 0;
  CHECK_EQ(run_pass(dev, rt, &ps, d, 2, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 3, 3, 255, 0, 0, 255, 0));
  free(px);
  /* Depth test off: the last draw (red, near) still wins; reversed order makes it green. */
  p.depth_test = 0;
  p.depth_write = 0;
  int64_t pnodepth = make_pipe(dev, &p, &err);
  d[0].pipe = d[1].pipe = pnodepth;
  d[0].first = 0, d[1].first = 6;
  CHECK_EQ(run_pass(dev, rt, &ps, d, 2, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 3, 3, 0, 255, 0, 255, 0));
  free(px);
  /* Index checks: wrong width, range past the index buffer, index past the vertex buffer. */
  d[0].u32 = 0;
  CHECK_EQ(run_pass(dev, rt, &ps, d, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_free(err);
  err = NULL;
  d[0].u32 = 1;
  d[0].first = 7;
  CHECK_EQ(run_pass(dev, rt, &ps, d, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_free(err);
  err = NULL;
  const uint32_t big[3] = {0, 1, 8};
  int64_t ibad = pion_gpu_buffer_new(dev, PION_GPU_BUF_INDEX32, big, sizeof big, &err);
  d[0].ib = ibad, d[0].first = 0, d[0].count = 3;
  CHECK_EQ(run_pass(dev, rt, &ps, d, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_free(err);
  err = NULL;
  d[0].count = 2; /* indices 0 and 1 only */
  CHECK_EQ(run_pass(dev, rt, &ps, d, 1, &err), PION_GPU_OK);
  /* update_buffer keeps the range check current. */
  const uint32_t fix = 3;
  CHECK_EQ(pion_gpu_buffer_update(dev, ibad, 8, &fix, 4, &err), PION_GPU_OK);
  d[0].count = 3;
  CHECK_EQ(run_pass(dev, rt, &ps, d, 1, &err), PION_GPU_OK);
  CHECK_EQ(pion_gpu_buffer_update(dev, ibad, 2, &fix, 4, &err), PION_GPU_E_INVALID_ARGUMENT); /* unaligned */
  pion_gpu_free(err);
  err = NULL;
  CHECK_EQ(pion_gpu_buffer_update(dev, ibad, 12, &fix, 4, &err), PION_GPU_E_INVALID_ARGUMENT); /* past the end */
  pion_gpu_free(err);
  err = NULL;
  const uint32_t over = 100;
  CHECK_EQ(pion_gpu_buffer_update(dev, ibad, 4, &over, 4, &err), PION_GPU_OK);
  CHECK_EQ(run_pass(dev, rt, &ps, d, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_free(err);
  err = NULL;
  /* The index buffer is not a vertex buffer and vice versa. */
  d[0].vb = ib16;
  CHECK_EQ(run_pass(dev, rt, &ps, d, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_free(err);
  err = NULL;

  /* Culling: the CCW quad with back-face culling is drawn when front is CCW, culled when CW. */
  tpipe pc = color_pipe();
  pc.has_depth = 1;
  pc.cull = PION_GPU_CULL_BACK;
  pc.front = PION_GPU_FRONT_CCW;
  int64_t pccw = make_pipe(dev, &pc, &err);
  pc.front = PION_GPU_FRONT_CW;
  int64_t pcw = make_pipe(dev, &pc, &err);
  CHECK(pccw > 0 && pcw > 0);
  memset(d, 0, sizeof d);
  d[0].pipe = pccw, d[0].vb = vb, d[0].ib = ib16, d[0].count = 6;
  CHECK_EQ(run_pass(dev, rt, &ps, d, 1, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 8, 8, 255, 0, 0, 255, 0));
  free(px);
  d[0].pipe = pcw;
  CHECK_EQ(run_pass(dev, rt, &ps, d, 1, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 8, 8, 0, 0, 0, 255, 0));
  free(px);

  /* Alpha blending: red at alpha 0.25 over blue. */
  tpipe pb = color_pipe();
  pb.has_depth = 1;
  pb.blend = 1;
  pb.src_rgb = PION_GPU_BLEND_SRC_ALPHA, pb.dst_rgb = PION_GPU_BLEND_ONE_MINUS_SRC_ALPHA;
  pb.src_a = PION_GPU_BLEND_ONE, pb.dst_a = PION_GPU_BLEND_ZERO;
  int64_t pblend = make_pipe(dev, &pb, &err);
  float tv[6 * 7];
  const float red_q[4] = {1, 0, 0, 0.25f};
  quad(tv, -1, -1, 1, 1, 0.5f, red_q);
  int64_t vt = vbuf(dev, tv, 6 * 7);
  ps.cc[0] = 0, ps.cc[1] = 0, ps.cc[2] = 1, ps.cc[3] = 1;
  memset(d, 0, sizeof d);
  d[0].pipe = pblend, d[0].vb = vt, d[0].count = 6;
  CHECK_EQ(run_pass(dev, rt, &ps, d, 1, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 5, 5, 64, 0, 191, 64, 2));
  free(px);
  /* Max blend op ignores factors. */
  pb.op_rgb = PION_GPU_OP_MAX;
  int64_t pmax = make_pipe(dev, &pb, &err);
  d[0].pipe = pmax;
  CHECK_EQ(run_pass(dev, rt, &ps, d, 1, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 5, 5, 255, 0, 255, 64, 2));
  free(px);

  /* A pipeline must match the target: depth / no depth, sample count, format. */
  tpipe pm = color_pipe();
  int64_t pnd = make_pipe(dev, &pm, &err); /* no depth */
  d[0].pipe = pnd;
  CHECK_EQ(run_pass(dev, rt, &ps, d, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_free(err);
  err = NULL;

  int64_t all[] = {pdepth, pnodepth, pccw, pcw, pblend, pmax, pnd};
  for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) {
    pion_gpu_pipeline_destroy(dev, all[i]);
  }
  pion_gpu_buffer_destroy(dev, vb);
  pion_gpu_buffer_destroy(dev, vt);
  pion_gpu_buffer_destroy(dev, ib16);
  pion_gpu_buffer_destroy(dev, ib32);
  pion_gpu_buffer_destroy(dev, ibad);
  pion_gpu_rt_destroy(dev, rt);
}

/* Full-screen quad with uv (0, 0) at the top-left of the image. */
static int64_t uv_quad(int64_t dev) {
  const float v[6 * 4] = {-1, 1, 0, 0, -1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, -1, 1, 1, 1, 1, 1, 0};
  return vbuf(dev, v, 24);
}

static int64_t ubo(int64_t dev, float r, float g, float b, float a, float mode) {
  const float u[8] = {r, g, b, a, mode, 0, 0, 0};
  return pion_gpu_buffer_new(dev, PION_GPU_BUF_UNIFORM, u, sizeof u, NULL);
}

static uint16_t half(float f) {
  /* Exact for the values used here (0, 0.25, 0.5, 1, 2). */
  if (f == 0) return 0;
  uint32_t u;
  memcpy(&u, &f, 4);
  int e = (int)((u >> 23) & 0xFF) - 127 + 15;
  return (uint16_t)(((u >> 16) & 0x8000) | (uint32_t)(e << 10) | ((u >> 13) & 0x3FF));
}

static void test_textures(int64_t dev) {
  char *err = NULL;
  int64_t rt = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  int64_t pipe = make_pipe(dev, (tpipe[]){tex_pipe()}, &err);
  if (err) {
    fprintf(stderr, "tex pipeline: %s\n", err);
    pion_gpu_free(err);
    err = NULL;
  }
  CHECK(rt > 0 && pipe > 0);
  int64_t vb = uv_quad(dev);
  int64_t u_white = ubo(dev, 1, 1, 1, 1, 0);
  int64_t u_rg = ubo(dev, 1, 1, 1, 1, 1);
  int64_t samp = pion_gpu_sampler_new(dev, PION_GPU_ADDR_CLAMP, PION_GPU_ADDR_CLAMP,
                                      PION_GPU_FILTER_NEAREST, PION_GPU_FILTER_NEAREST, 0, &err);
  CHECK(vb > 0 && u_white > 0 && u_rg > 0 && samp > 0);
  /* 2x2 RGBA8: row 0 = red, green; row 1 = blue, white. */
  const unsigned char texels[16] = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255};
  int64_t tex = pion_gpu_texture_new(dev, 2, 2, PION_GPU_FMT_RGBA8_UNORM, 0, texels, 16, &err);
  CHECK(tex > 0);
  tpass ps = full_pass(W, H);
  ps.has_cc = 1;
  tdraw d;
  memset(&d, 0, sizeof d);
  d.pipe = pipe, d.vb = vb, d.count = 6;
  d.n_u = 1, d.u_slot[0] = 0, d.u_buf[0] = u_white;
  d.n_t = 1, d.t_slot[0] = 0, d.s_slot[0] = 0, d.tex[0] = tex, d.samp[0] = samp;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
  if (err) {
    fprintf(stderr, "tex pass: %s\n", err);
    pion_gpu_free(err);
    err = NULL;
  }
  unsigned char *px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 0, 0, 255, 0, 0, 255, 0));           /* texel (0,0) at the top-left */
  CHECK(px_near(px, W, W - 1, 0, 0, 255, 0, 255, 0));
  CHECK(px_near(px, W, 0, H - 1, 0, 0, 255, 255, 0));
  CHECK(px_near(px, W, W - 1, H - 1, 255, 255, 255, 255, 0));
  free(px);
  /* Mipmapped texture (generation must succeed). */
  int64_t texm = pion_gpu_texture_new(dev, 2, 2, PION_GPU_FMT_RGBA8_UNORM, 1, texels, 16, &err);
  CHECK(texm > 0);
  pion_gpu_texture_destroy(dev, texm);

  /* sRGB: 188 decodes to ((188 / 255 + 0.055) / 1.055)^2.4 = 0.503 linear -> 128 in a UNORM
   * target (an undecoded read would give 188). */
  unsigned char s4[4 * 4];
  for (int i = 0; i < 4; i++) {
    s4[i * 4] = 188, s4[i * 4 + 1] = 188, s4[i * 4 + 2] = 188, s4[i * 4 + 3] = 255;
  }
  int64_t ts = pion_gpu_texture_new(dev, 2, 2, PION_GPU_FMT_RGBA8_UNORM_SRGB, 0, s4, 16, &err);
  CHECK(ts > 0);
  d.tex[0] = ts;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 7, 7, 128, 128, 128, 255, 2));
  free(px);

  /* RG16F: (1.0, 0.5) per texel, shown as (r, g, 0, 1). */
  uint16_t hf[4 * 2];
  for (int i = 0; i < 4; i++) {
    hf[i * 2] = half(1.0f), hf[i * 2 + 1] = half(0.5f);
  }
  int64_t trg = pion_gpu_texture_new(dev, 2, 2, PION_GPU_FMT_RG16_FLOAT, 0, hf, sizeof hf, &err);
  CHECK(trg > 0);
  d.tex[0] = trg;
  d.u_buf[0] = u_rg;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 7, 7, 255, 128, 0, 255, 1));
  free(px);
  /* RGBA16F: (0.25, 0.5, 1, 1). */
  uint16_t h4[4 * 4];
  for (int i = 0; i < 4; i++) {
    h4[i * 4] = half(0.25f), h4[i * 4 + 1] = half(0.5f), h4[i * 4 + 2] = half(1), h4[i * 4 + 3] = half(1);
  }
  int64_t t16 = pion_gpu_texture_new(dev, 2, 2, PION_GPU_FMT_RGBA16_FLOAT, 0, h4, sizeof h4, &err);
  CHECK(t16 > 0);
  d.tex[0] = t16;
  d.u_buf[0] = u_white;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 7, 7, 64, 128, 255, 255, 1));
  free(px);
  /* An empty (zero-filled) texture samples as transparent black. */
  int64_t tz = pion_gpu_texture_new(dev, 3, 5, PION_GPU_FMT_RGBA8_UNORM, 0, NULL, 0, &err);
  CHECK(tz > 0);
  d.tex[0] = tz;
  ps.cc[0] = 1, ps.cc[3] = 1;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 7, 7, 0, 0, 0, 0, 0));
  free(px);

  /* Bindings: missing uniform slot, missing texture, too-small uniform buffer, wrong usage. */
  tdraw bad = d;
  bad.n_u = 0;
  CHECK_EQ(run_pass(dev, rt, &ps, &bad, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_free(err);
  err = NULL;
  bad = d;
  bad.n_t = 0;
  CHECK_EQ(run_pass(dev, rt, &ps, &bad, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_free(err);
  err = NULL;
  const float small[4] = {1, 1, 1, 1};
  int64_t u_small = pion_gpu_buffer_new(dev, PION_GPU_BUF_UNIFORM, small, sizeof small, &err);
  bad = d;
  bad.u_buf[0] = u_small;
  CHECK_EQ(run_pass(dev, rt, &ps, &bad, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_free(err);
  err = NULL;
  bad = d;
  bad.u_buf[0] = vb;
  CHECK_EQ(run_pass(dev, rt, &ps, &bad, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_free(err);
  err = NULL;
  bad = d;
  bad.tex[0] = samp; /* a sampler handle as a texture */
  CHECK_EQ(run_pass(dev, rt, &ps, &bad, 1, &err), PION_GPU_E_INVALID_HANDLE);

  /* Render to texture: top half red into rt_a, then rt_a sampled into rt: the top stays on top. */
  int64_t rt_a = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  int64_t cpipe = make_pipe(dev, (tpipe[]){color_pipe()}, &err);
  float qv[6 * 7];
  quad(qv, -1, 0, 1, 1, 0, RED);
  int64_t qb = vbuf(dev, qv, 6 * 7);
  tdraw dq;
  memset(&dq, 0, sizeof dq);
  dq.pipe = cpipe, dq.vb = qb, dq.count = 6;
  tpass pa = full_pass(W, H);
  pa.has_cc = 1;
  pa.cc[1] = 1, pa.cc[3] = 1; /* green background */
  CHECK_EQ(run_pass(dev, rt_a, &pa, &dq, 1, &err), PION_GPU_OK);
  int64_t ta = pion_gpu_rt_texture(dev, rt_a, &err);
  CHECK(ta > 0);
  CHECK_EQ(pion_gpu_rt_texture(dev, rt_a, &err), ta); /* the same handle */
  d.tex[0] = ta;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 4, 0, 255, 0, 0, 255, 0));
  CHECK(px_near(px, W, 4, H - 1, 0, 255, 0, 255, 0));
  free(px);
  /* A target cannot sample its own texture. */
  CHECK_EQ(run_pass(dev, rt_a, &ps, &d, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_free(err);
  err = NULL;
  /* Dropping the texture handle keeps the target; a new handle can be taken. */
  pion_gpu_texture_destroy(dev, ta);
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_E_INVALID_HANDLE);
  int64_t ta2 = pion_gpu_rt_texture(dev, rt_a, &err);
  CHECK(ta2 > 0 && ta2 != ta);
  /* Destroying the target invalidates its texture handle. */
  pion_gpu_rt_destroy(dev, rt_a);
  d.tex[0] = ta2;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_E_INVALID_HANDLE);
  pion_gpu_texture_destroy(dev, ta2); /* no-op */
  CHECK_EQ(pion_gpu_read_rgba8(dev, rt_a, NULL, 0, &err), PION_GPU_E_INVALID_HANDLE);

  /* Float render target: rendering works, read_rgba8 refuses it. */
  int64_t rtf = pion_gpu_rt_new(dev, 4, 4, PION_GPU_FMT_RGBA16_FLOAT, 0, 1, &err);
  if (rtf > 0) {
    unsigned char tiny[64];
    CHECK_EQ(pion_gpu_read_rgba8(dev, rtf, tiny, sizeof tiny, &err), PION_GPU_E_UNSUPPORTED);
    pion_gpu_free(err);
    err = NULL;
    pion_gpu_rt_destroy(dev, rtf);
  } else {
    CHECK_EQ(rtf, PION_GPU_E_UNSUPPORTED);
    pion_gpu_free(err);
    err = NULL;
  }
  /* read_rgba8 with a short buffer. */
  unsigned char one[4];
  CHECK_EQ(pion_gpu_read_rgba8(dev, rt, one, 4, &err), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_free(err);
  err = NULL;

  pion_gpu_buffer_destroy(dev, qb);
  pion_gpu_pipeline_destroy(dev, cpipe);
  int64_t texs[] = {tex, ts, trg, t16, tz};
  for (size_t i = 0; i < sizeof texs / sizeof texs[0]; i++) {
    pion_gpu_texture_destroy(dev, texs[i]);
  }
  pion_gpu_sampler_destroy(dev, samp);
  pion_gpu_buffer_destroy(dev, u_small);
  pion_gpu_buffer_destroy(dev, u_white);
  pion_gpu_buffer_destroy(dev, u_rg);
  pion_gpu_buffer_destroy(dev, vb);
  pion_gpu_pipeline_destroy(dev, pipe);
  pion_gpu_rt_destroy(dev, rt);
}

static void test_msaa(int64_t dev) {
  char *err = NULL;
  int64_t rt = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 1, 4, &err);
  CHECK(rt > 0);
  tpipe p = color_pipe();
  p.samples = 4;
  p.has_depth = 1;
  p.depth_test = 1;
  p.depth_write = 1;
  int64_t pipe = make_pipe(dev, &p, &err);
  CHECK(pipe > 0);
  float v[6 * 7];
  quad(v, -1, 0, 1, 1, 0.5f, BLUE);
  int64_t vb = vbuf(dev, v, 6 * 7);
  tpass ps = full_pass(W, H);
  ps.has_cc = 1;
  ps.cc[0] = 1, ps.cc[3] = 1;
  ps.has_cd = 1;
  ps.cd = 1;
  tdraw d;
  memset(&d, 0, sizeof d);
  d.pipe = pipe, d.vb = vb, d.count = 6;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
  unsigned char *px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 3, 2, 0, 0, 255, 255, 0));
  CHECK(px_near(px, W, 3, H - 2, 255, 0, 0, 255, 0));
  free(px);
  /* A second pass without clears keeps (loads) the multisampled contents. */
  tpass keep = full_pass(W, H);
  CHECK_EQ(run_pass(dev, rt, &keep, NULL, 0, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 3, 2, 0, 0, 255, 255, 0));
  CHECK(px_near(px, W, 3, H - 2, 255, 0, 0, 255, 0));
  free(px);
  /* A single-sample pipeline cannot draw into it. */
  int64_t p1 = make_pipe(dev, (tpipe[]){color_pipe()}, &err);
  d.pipe = p1;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_free(err);
  pion_gpu_pipeline_destroy(dev, p1);
  pion_gpu_pipeline_destroy(dev, pipe);
  pion_gpu_buffer_destroy(dev, vb);
  pion_gpu_rt_destroy(dev, rt);
}

static void test_shader_errors(int64_t dev, const char *backend) {
  char *err = NULL;
  tpipe p = color_pipe();
  p.fs = "#version 300 es\nprecision highp float;\nout vec4 o;\nvoid main() { o = undefined_thing; }\n";
  p.msl = "#include <metal_stdlib>\nvertex float4 vs_color() { return undefined_thing; }\n";
  p.hlsl = "float4 vs_color() : SV_Position { return undefined_thing; }\n";
  CHECK_EQ(make_pipe(dev, &p, &err), PION_GPU_E_SHADER_COMPILE);
  CHECK(err != NULL && strlen(err) > 0);
  pion_gpu_free(err);
  err = NULL;
  p = color_pipe();
  p.vs = "#version 300 es\nvoid main() { gl_Position = vec4(0.0) +; }\n";
  p.msl_vs = "no_such_entry";
  p.hlsl_vs = "no_such_entry";
  CHECK_EQ(make_pipe(dev, &p, &err), PION_GPU_E_SHADER_COMPILE);
  CHECK(err != NULL);
  pion_gpu_free(err);
  err = NULL;
  p = color_pipe();
  p.vs = "void main() { gl_Position = vec4(0.0); }\n"; /* no #version */
  p.msl_fs = "";
  p.hlsl_fs = "";
  CHECK_EQ(make_pipe(dev, &p, &err), PION_GPU_E_SHADER_COMPILE);
  pion_gpu_free(err);
  err = NULL;
  if (!strcmp(backend, "gles3")) {
    /* Interface mismatch fails at link time. */
    p = color_pipe();
    p.fs = "#version 300 es\nprecision highp float;\nin vec3 v_other;\nout vec4 o;\n"
           "void main() { o = vec4(v_other, 1.0); }\n";
    CHECK_EQ(make_pipe(dev, &p, &err), PION_GPU_E_PIPELINE_LINK);
    CHECK(err != NULL);
    pion_gpu_free(err);
    err = NULL;
  }
  /* Without an error string a refused shader is still a compile error, never OOM. */
  p = color_pipe();
  p.vs = "#version 300 es\nvoid main() { gl_Position = vec4(0.0) +; }\n";
  p.msl_vs = "no_such_entry";
  p.hlsl_vs = "no_such_entry";
  CHECK_EQ(make_pipe(dev, &p, NULL), PION_GPU_E_SHADER_COMPILE);
  p.vs = "void main() { gl_Position = vec4(0.0); }\n";
  p.hlsl = NULL; /* missing hlsl_source on d3d11 */
  CHECK_EQ(make_pipe(dev, &p, NULL), PION_GPU_E_SHADER_COMPILE);
  if (!strcmp(backend, "gles3")) {
    p.vs = "#version 300 es /* never closed\nvoid main() { gl_Position = vec4(0.0); }\n";
    CHECK_EQ(make_pipe(dev, &p, NULL), PION_GPU_E_SHADER_COMPILE);
    CHECK_EQ(make_pipe(dev, &p, &err), PION_GPU_E_SHADER_COMPILE);
    CHECK(err != NULL);
    pion_gpu_free(err);
    err = NULL;
    /* Compiler messages keep the user's line numbers. Driver-independent proof: the shader's
     * own `__LINE__` must equal its line in the user's text, or it fails to compile. */
    p = color_pipe();
    p.vs = "#version 300 es\n"
           "#if __LINE__ != 2\n#error wrapper shifted the line numbers\n#endif\n"
           "layout(location = 0) in vec3 a_pos;\nlayout(location = 1) in vec4 a_col;\nout vec4 v_col;\n"
           "void main() {\n#if __LINE__ != 9\n#error wrapper shifted the line numbers\n#endif\n"
           "  v_col = a_col; gl_Position = vec4(a_pos, 1.0); }\n";
    p.fs = "#version 300 es /* a comment\nover lines */\nprecision highp float;\nin vec4 v_col;\n"
           "out vec4 o_col;\n#if __LINE__ != 6\n#error wrapper shifted the line numbers\n#endif\n"
           "void main() { o_col = v_col * vec4(gl_PointCoord, 1.0, 1.0); }\n";
    int64_t lp = make_pipe(dev, &p, &err);
    CHECK(lp > 0);
    if (err) {
      fprintf(stderr, "  __LINE__ shader: %s\n", err);
      pion_gpu_free(err);
      err = NULL;
    }
    pion_gpu_pipeline_destroy(dev, lp);
    p = color_pipe();
    p.msl_vs = "no_such_entry";
    p.vs = "#version 300 es /* a comment\nover lines */\n\nvoid main() { gl_Position = vec4(0.0) +; }\n";
    CHECK_EQ(make_pipe(dev, &p, &err), PION_GPU_E_SHADER_COMPILE);
    /* Logs that name lines as "0:<line>" (Mesa, ANGLE and most drivers) must name line 4. */
    CHECK(err != NULL && (strstr(err, "0:4") != NULL || strstr(err, "0:") == NULL));
    if (err && strstr(err, "0:") && !strstr(err, "0:4")) {
      fprintf(stderr, "  log: %s\n", err);
    }
    pion_gpu_free(err);
    err = NULL;
  }
  /* The device still works afterwards. */
  int64_t ok = make_pipe(dev, (tpipe[]){color_pipe()}, &err);
  CHECK(ok > 0);
  pion_gpu_pipeline_destroy(dev, ok);
}

/* A block comment opened on the `#version` line and closed on a later one, with code right
 * after it: the wrapper's `#define` goes after the comment, and the y flip still applies. */
static void test_version_line_comment(int64_t dev) {
  static const char *vs[] = {
      "#version 300 es /* multi\nline */ layout(location = 0) in vec3 a_pos;\n"
      "layout(location = 1) in vec4 a_col;\nout vec4 v_col;\n"
      "void main() { v_col = a_col; gl_Position = vec4(a_pos, 1.0); }\n",
      "#version 300 es // a line comment\n/* and a block */ layout(location = 0) in vec3 a_pos;\n"
      "layout(location = 1) in vec4 a_col;\nout vec4 v_col;\n"
      "void main() { v_col = a_col; gl_Position = vec4(a_pos, 1.0); }\n",
      "#version 300 es /* multi\nline */\n// then a line comment\nlayout(location = 0) in vec3 a_pos;\n"
      "layout(location = 1) in vec4 a_col;\nout vec4 v_col; /* multi\nline */ void main() {\n"
      "  v_col = a_col; gl_Position = vec4(a_pos, 1.0); }\n",
  };
  char *err = NULL;
  int64_t rt = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  CHECK(rt > 0);
  float v[6 * 7];
  quad(v, -1, 0, 1, 1, 0, RED); /* top half */
  int64_t vb = vbuf(dev, v, 6 * 7);
  CHECK(vb > 0);
  for (size_t i = 0; i < sizeof vs / sizeof vs[0]; i++) {
    tpipe tp = color_pipe();
    tp.vs = vs[i];
    int64_t pipe = make_pipe(dev, &tp, &err);
    CHECK(pipe > 0);
    if (err) {
      fprintf(stderr, "  shader %zu: %s\n", i, err);
      pion_gpu_free(err);
      err = NULL;
    }
    tpass ps = full_pass(W, H);
    ps.has_cc = 1;
    ps.cc[3] = 1;
    tdraw d;
    memset(&d, 0, sizeof d);
    d.pipe = pipe, d.vb = vb, d.count = 6;
    CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
    unsigned char *px = read_rt(dev, rt, W, H);
    CHECK(px_near(px, W, 0, 0, 255, 0, 0, 255, 0));
    CHECK(px_near(px, W, 0, H - 1, 0, 0, 0, 255, 0));
    free(px);
    pion_gpu_pipeline_destroy(dev, pipe);
  }
  pion_gpu_buffer_destroy(dev, vb);
  pion_gpu_rt_destroy(dev, rt);
}

#if defined(__linux__)
/* A host's own EGL context current on the calling thread (a UI toolkit drawing on it) stays
 * current, with its display and surfaces, through device creation, uploads, passes, readback
 * and close; a thread with nothing current is left with nothing current. */
typedef void *(*t_getproc)(const char *);
typedef void *(*t_getdpy)(void *);
typedef void *(*t_getpdpy)(unsigned, void *, const int32_t *);
typedef unsigned (*t_init)(void *, int32_t *, int32_t *);
typedef unsigned (*t_choose)(void *, const int32_t *, void **, int32_t, int32_t *);
typedef void *(*t_ctx)(void *, void *, void *, const int32_t *);
typedef void *(*t_pbuf)(void *, void *, const int32_t *);
typedef unsigned (*t_make)(void *, void *, void *, void *);
typedef unsigned (*t_destroy)(void *, void *);
typedef unsigned (*t_bind)(unsigned);
typedef unsigned (*t_query_api)(void);
typedef void *(*t_cur)(void);
typedef void *(*t_cur_surf)(int32_t);

static void host_check(int64_t dev, void *dpy, void *surf, void *ctx, t_cur cur_dpy, t_cur cur_ctx,
                       t_cur_surf cur_surf, t_query_api query_api) {
  char *err = NULL;
  int ok = cur_ctx() == ctx && cur_dpy() == dpy && cur_surf(0x3059) == surf &&
           cur_surf(0x305A) == surf && query_api() == 0x30A0;
  CHECK(ok);
  int64_t rt = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  CHECK(rt > 0);
  CHECK(cur_ctx() == ctx && cur_dpy() == dpy && cur_surf(0x3059) == surf && cur_surf(0x305A) == surf);
  float v[6 * 7];
  quad(v, -1, -1, 1, 1, 0, GREEN);
  int64_t vb = vbuf(dev, v, 6 * 7);
  CHECK(vb > 0);
  CHECK_EQ(pion_gpu_buffer_update(dev, vb, 0, v, 7 * 4, NULL), PION_GPU_OK);
  CHECK(cur_ctx() == ctx && cur_surf(0x3059) == surf);
  int64_t pipe = make_pipe(dev, (tpipe[]){color_pipe()}, &err);
  CHECK(pipe > 0);
  CHECK(cur_ctx() == ctx && cur_surf(0x3059) == surf);
  tpass ps = full_pass(W, H);
  tdraw d;
  memset(&d, 0, sizeof d);
  d.pipe = pipe, d.vb = vb, d.count = 6;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
  CHECK(cur_ctx() == ctx && cur_dpy() == dpy && cur_surf(0x3059) == surf && cur_surf(0x305A) == surf);
  unsigned char *px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 3, 3, 0, 255, 0, 255, 0));
  free(px);
  CHECK(cur_ctx() == ctx && cur_dpy() == dpy && cur_surf(0x3059) == surf && cur_surf(0x305A) == surf);
  CHECK(query_api() == 0x30A0);
  pion_gpu_free(err);
}

static void test_host_egl_context(void) {
  void *lib = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
  CHECK(lib != NULL);
  if (!lib) {
    return;
  }
  t_getproc getproc;
  t_getdpy get_display;
  t_init init;
  t_choose choose;
  t_ctx create_ctx;
  t_pbuf create_pbuf;
  t_make make;
  t_destroy destroy_ctx, destroy_surf;
  t_bind bind;
  t_query_api query_api;
  t_cur cur_dpy, cur_ctx;
  t_cur_surf cur_surf;
  *(void **)&getproc = dlsym(lib, "eglGetProcAddress");
  *(void **)&get_display = dlsym(lib, "eglGetDisplay");
  *(void **)&init = dlsym(lib, "eglInitialize");
  *(void **)&choose = dlsym(lib, "eglChooseConfig");
  *(void **)&create_ctx = dlsym(lib, "eglCreateContext");
  *(void **)&create_pbuf = dlsym(lib, "eglCreatePbufferSurface");
  *(void **)&make = dlsym(lib, "eglMakeCurrent");
  *(void **)&destroy_ctx = dlsym(lib, "eglDestroyContext");
  *(void **)&destroy_surf = dlsym(lib, "eglDestroySurface");
  *(void **)&bind = dlsym(lib, "eglBindAPI");
  *(void **)&query_api = dlsym(lib, "eglQueryAPI");
  *(void **)&cur_dpy = dlsym(lib, "eglGetCurrentDisplay");
  *(void **)&cur_ctx = dlsym(lib, "eglGetCurrentContext");
  *(void **)&cur_surf = dlsym(lib, "eglGetCurrentSurface");
  t_getpdpy get_pdpy = NULL;
  if (getproc) {
    *(void **)&get_pdpy = getproc("eglGetPlatformDisplayEXT");
  }
  void *dpy = get_pdpy ? get_pdpy(0x31DD /* EGL_PLATFORM_SURFACELESS_MESA */, NULL, NULL) : NULL;
  if (!dpy || !init(dpy, NULL, NULL)) {
    dpy = get_display(NULL);
    CHECK(dpy != NULL && init(dpy, NULL, NULL));
  }
  const int32_t cfg_attrs[] = {0x3040 /* RENDERABLE_TYPE */, 0x40 /* ES3 */, 0x3033 /* SURFACE_TYPE */,
                               0x1 /* PBUFFER */, 0x3038};
  void *cfg = NULL;
  int32_t n = 0;
  CHECK(choose(dpy, cfg_attrs, &cfg, 1, &n) && n == 1);
  CHECK(bind(0x30A0));
  const int32_t ctx_attrs[] = {0x3098, 3, 0x3038};
  void *ctx = create_ctx(dpy, cfg, NULL, ctx_attrs);
  const int32_t pb[] = {0x3057, 4, 0x3056, 4, 0x3038};
  void *surf = create_pbuf(dpy, cfg, pb);
  CHECK(ctx != NULL && surf != NULL);
  if (!ctx || !surf) {
    return;
  }
  CHECK(make(dpy, surf, surf, ctx));

  /* Device creation, use and close, all on the host's thread. */
  char *err = NULL;
  int64_t dev = pion_gpu_device_new(&err);
  CHECK(dev > 0);
  pion_gpu_free(err);
  CHECK(cur_ctx() == ctx && cur_dpy() == dpy && cur_surf(0x3059) == surf && cur_surf(0x305A) == surf);
  if (dev > 0) {
    host_check(dev, dpy, surf, ctx, cur_dpy, cur_ctx, cur_surf, query_api);
    pion_gpu_device_close(dev);
  }
  CHECK(cur_ctx() == ctx && cur_dpy() == dpy && cur_surf(0x3059) == surf && cur_surf(0x305A) == surf);

  /* Nothing current before: nothing current after. */
  CHECK(make(dpy, NULL, NULL, NULL));
  dev = pion_gpu_device_new(NULL);
  CHECK(dev > 0);
  float zeros[16] = {0};
  int64_t b = pion_gpu_buffer_new(dev, PION_GPU_BUF_VERTEX, zeros, sizeof zeros, NULL);
  CHECK(b > 0);
  CHECK(cur_ctx() == NULL && cur_dpy() == NULL);
  pion_gpu_device_close(dev);
  CHECK(cur_ctx() == NULL && cur_dpy() == NULL);
  destroy_surf(dpy, surf);
  destroy_ctx(dpy, ctx);
  /* The library stays loaded and the display initialized: both are shared with the bridge. */
}
#endif

/* Closing a device that owns more objects than one teardown batch (64) frees them all, render
 * targets (and their texture handles) included; LSan (ASan build) sees any leaked wrapper. */
static void test_close_many(void) {
  int64_t dev = pion_gpu_device_new(NULL);
  CHECK(dev > 0);
  float v[16] = {0};
  int bufs = 0, rts = 0;
  for (int i = 0; i < 150; i++) {
    bufs += pion_gpu_buffer_new(dev, PION_GPU_BUF_VERTEX, v, sizeof v, NULL) > 0;
  }
  for (int i = 0; i < 70; i++) {
    int64_t rt = pion_gpu_rt_new(dev, 4, 4, PION_GPU_FMT_RGBA8_UNORM, i & 1, 1, NULL);
    rts += rt > 0 && pion_gpu_rt_texture(dev, rt, NULL) > 0 &&
           (!(i & 1) || pion_gpu_rt_depth_texture(dev, rt, NULL) > 0);
  }
  int depth_rts = 0;
  for (int i = 0; i < 70; i++) {
    int64_t rt = pion_gpu_rt_new_ex(dev, 4, 4, PION_GPU_FMT_NONE,
                                    i & 1 ? PION_GPU_FMT_DEPTH32_FLOAT : PION_GPU_FMT_DEPTH24_STENCIL8, 1, 0, NULL);
    depth_rts += rt > 0 && pion_gpu_rt_depth_texture(dev, rt, NULL) > 0;
  }
  CHECK_EQ(bufs, 150);
  CHECK_EQ(rts, 70);
  CHECK_EQ(depth_rts, 70);
  pion_gpu_device_close(dev);
  CHECK_EQ(pion_gpu_buffer_new(dev, PION_GPU_BUF_VERTEX, v, sizeof v, NULL), PION_GPU_E_INVALID_HANDLE);
}

static void test_lifetimes(int64_t dev) {
  char *err = NULL;
  const float v[4] = {1, 2, 3, 4};
  int64_t b = pion_gpu_buffer_new(dev, PION_GPU_BUF_VERTEX, v, 16, &err);
  CHECK(b > 0);
  CHECK_EQ(pion_gpu_buffer_update(dev, b, 4, v, 12, &err), PION_GPU_OK);
  CHECK_EQ(pion_gpu_buffer_update(dev, b, 8, v, 12, &err), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_free(err);
  err = NULL;
  CHECK_EQ(pion_gpu_buffer_update(dev, b, -1, v, 4, &err), PION_GPU_E_INVALID_ARGUMENT);
  pion_gpu_free(err);
  err = NULL;
  CHECK_EQ(pion_gpu_buffer_update(dev, b, 16, v, 0, &err), PION_GPU_OK);
  /* Handles of other kinds are refused. */
  CHECK_EQ(pion_gpu_rt_texture(dev, b, &err), PION_GPU_E_INVALID_HANDLE);
  CHECK_EQ(pion_gpu_buffer_update(dev, dev, 0, v, 4, &err), PION_GPU_E_INVALID_HANDLE);
  CHECK_EQ(pion_gpu_buffer_new(b, PION_GPU_BUF_VERTEX, v, 16, &err), PION_GPU_E_INVALID_HANDLE);
  pion_gpu_device_close(b); /* not a device: ignored */
  CHECK_EQ(pion_gpu_buffer_update(dev, b, 0, v, 4, &err), PION_GPU_OK);
  /* Destroy twice; stale handle afterwards, also once the slot is reused. */
  pion_gpu_buffer_destroy(dev, b);
  pion_gpu_buffer_destroy(dev, b);
  CHECK_EQ(pion_gpu_buffer_update(dev, b, 0, v, 4, &err), PION_GPU_E_INVALID_HANDLE);
  int64_t b2 = pion_gpu_buffer_new(dev, PION_GPU_BUF_VERTEX, v, 16, &err);
  CHECK(b2 > 0 && b2 != b);
  CHECK_EQ(b2 & 0xFFFF, b & 0xFFFF); /* same slot, new generation */
  CHECK_EQ(pion_gpu_buffer_update(dev, b, 0, v, 4, &err), PION_GPU_E_INVALID_HANDLE);
  CHECK_EQ(pion_gpu_buffer_update(dev, b2, 0, v, 4, &err), PION_GPU_OK);
  /* A forged handle: right slot, generation + 1. */
  CHECK_EQ(pion_gpu_buffer_update(dev, b2 + 0x10000, 0, v, 4, &err), PION_GPU_E_INVALID_HANDLE);

  /* Objects of another device are refused. */
  int64_t dev2 = pion_gpu_device_new(&err);
  CHECK(dev2 > 0);
  CHECK_EQ(pion_gpu_buffer_update(dev2, b2, 0, v, 4, &err), PION_GPU_E_INVALID_HANDLE);
  pion_gpu_buffer_destroy(dev2, b2); /* ignored: not dev2's */
  CHECK_EQ(pion_gpu_buffer_update(dev, b2, 0, v, 4, &err), PION_GPU_OK);
  int64_t rt2 = pion_gpu_rt_new(dev2, 4, 4, 0, 0, 1, &err);
  int64_t s2 = pion_gpu_sampler_new(dev2, 0, 0, 0, 0, 0, &err);
  int64_t t2 = pion_gpu_texture_new(dev2, 1, 1, 0, 0, NULL, 0, &err);
  int64_t p2 = make_pipe(dev2, (tpipe[]){color_pipe()}, &err);
  int64_t vt2 = pion_gpu_rt_texture(dev2, rt2, &err);
  CHECK(rt2 > 0 && s2 > 0 && t2 > 0 && p2 > 0 && vt2 > 0);
  /* Closing the device destroys everything it owns; every handle dies. */
  pion_gpu_device_close(dev2);
  pion_gpu_device_close(dev2);
  CHECK_EQ(pion_gpu_rt_size(dev2, rt2, NULL), PION_GPU_E_INVALID_HANDLE);
  CHECK_EQ(pion_gpu_rt_texture(dev2, rt2, &err), PION_GPU_E_INVALID_HANDLE);
  CHECK_EQ(pion_gpu_texture_new(dev2, 1, 1, 0, 0, NULL, 0, &err), PION_GPU_E_INVALID_HANDLE);
  pion_gpu_texture_destroy(dev2, t2);
  pion_gpu_rt_destroy(dev2, rt2);
  /* The first device is untouched. */
  CHECK_EQ(pion_gpu_buffer_update(dev, b2, 0, v, 4, &err), PION_GPU_OK);
  pion_gpu_buffer_destroy(dev, b2);
  CHECK(err == NULL);
}

/* ---- Threads ---- */

typedef struct thr_ctx {
  int64_t dev, rt, pipe, shared_vb;
  int id, ok;
} thr_ctx;

static void *worker(void *arg) {
  thr_ctx *c = (thr_ctx *)arg;
  float v[6 * 7];
  quad(v, -1, -1, 1, 1, 0, c->id & 1 ? RED : GREEN);
  for (int i = 0; i < 30; i++) {
    int64_t vb = vbuf(c->dev, v, 6 * 7);
    if (vb <= 0) {
      c->ok = 0;
      continue;
    }
    pion_gpu_buffer_update(c->dev, vb, 0, v, 28, NULL);
    tpass ps = full_pass(W, H);
    tdraw d[2];
    memset(d, 0, sizeof d);
    d[0].pipe = c->pipe, d[0].vb = vb, d[0].count = 6;
    d[1] = d[0];
    d[1].vb = c->shared_vb; /* destroyed by thread 0 midway */
    int rc = run_pass(c->dev, c->rt, &ps, d, 2, NULL);
    if (rc != PION_GPU_OK && rc != PION_GPU_E_INVALID_HANDLE) {
      c->ok = 0;
    }
    if (c->id == 0 && i == 10) {
      pion_gpu_buffer_destroy(c->dev, c->shared_vb);
    }
    unsigned char *px = (unsigned char *)malloc(W * H * 4);
    if (pion_gpu_read_rgba8(c->dev, c->rt, px, W * H * 4, NULL) != PION_GPU_OK) {
      c->ok = 0;
    }
    free(px);
    pion_gpu_buffer_destroy(c->dev, vb);
  }
  return NULL;
}

typedef struct closer_ctx {
  int64_t dev, rt;
  int ok;
} closer_ctx;

/* Keeps drawing on a device another thread closes: every call either works or reports a dead
 * handle, and none crashes. */
static void *closer_victim(void *arg) {
  closer_ctx *c = (closer_ctx *)arg;
  for (int i = 0; i < 200; i++) {
    tpass ps = full_pass(W, H);
    ps.has_cc = 1;
    int rc = run_pass(c->dev, c->rt, &ps, NULL, 0, NULL);
    if (rc == PION_GPU_E_INVALID_HANDLE) {
      return NULL;
    }
    if (rc != PION_GPU_OK) {
      c->ok = 0;
    }
  }
  return NULL;
}

static void test_threads(void) {
  char *err = NULL;
  int64_t dev = pion_gpu_device_new(&err);
  CHECK(dev > 0);
  int64_t rt = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  int64_t pipe = make_pipe(dev, (tpipe[]){color_pipe()}, &err);
  float v[6 * 7];
  quad(v, -1, -1, 1, 1, 0, BLUE);
  int64_t shared = vbuf(dev, v, 6 * 7);
  enum { N = 4 };
  t_thread th[N];
  thr_ctx ctx[N];
  for (int i = 0; i < N; i++) {
    ctx[i] = (thr_ctx){dev, rt, pipe, shared, i, 1};
    t_create(&th[i], worker, &ctx[i]);
  }
  for (int i = 0; i < N; i++) {
    t_join(th[i]);
    CHECK(ctx[i].ok);
  }
  CHECK_EQ(pion_gpu_buffer_update(dev, shared, 0, v, 4, NULL), PION_GPU_E_INVALID_HANDLE);
  /* Close racing with a drawing thread. */
  closer_ctx cc = {dev, rt, 1};
  t_thread victim;
  t_create(&victim, closer_victim, &cc);
  pion_gpu_device_close(dev);
  t_join(victim);
  CHECK(cc.ok);
  CHECK_EQ(pion_gpu_rt_size(dev, rt, NULL), PION_GPU_E_INVALID_HANDLE);
}

/* ---- v0.2: depth targets, compare sampling, polygon offset, filters, HDR, instancing, points,
 * vertex texture fetch ---- */

static const char *FS_DEPTH =
    "#version 300 es\n"
    "precision highp float;\n"
    "uniform highp sampler2D u_tex;\n"
    "layout(std140) uniform _U_frame { vec4 tint; vec4 mode; };\n"
    "in vec2 v_uv;\n"
    "out vec4 o_col;\n"
    "void main() { float d = texture(u_tex, v_uv).r; o_col = vec4(d, d, d, 1.0) * tint; }\n";
static const char *FS_SHADOW =
    "#version 300 es\n"
    "precision highp float;\n"
    "uniform highp sampler2DShadow u_tex;\n"
    "layout(std140) uniform _U_frame { vec4 tint; vec4 mode; };\n"
    "in vec2 v_uv;\n"
    "out vec4 o_col;\n"
    "void main() { float r = texture(u_tex, vec3(v_uv, mode.x)); o_col = vec4(r, r, r, 1.0) * tint; }\n";
static const char *MSL_DEPTH =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct VIn { float2 pos [[attribute(0)]]; float2 uv [[attribute(1)]]; };\n"
    "struct VOut { float4 pos [[position]]; float2 uv; };\n"
    "struct U { float4 tint; float4 mode; };\n"
    "vertex VOut vs_tex(VIn v [[stage_in]]) { VOut o; o.pos = float4(v.pos, 0.0, 1.0); o.uv = v.uv; return o; }\n"
    "fragment float4 fs_depth(VOut v [[stage_in]], constant U& u [[buffer(0)]],\n"
    "                         depth2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
    "  float d = t.sample(s, v.uv); return float4(d, d, d, 1.0) * u.tint;\n"
    "}\n"
    "fragment float4 fs_shadow(VOut v [[stage_in]], constant U& u [[buffer(0)]],\n"
    "                          depth2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
    "  float r = t.sample_compare(s, v.uv, u.mode.x); return float4(r, r, r, 1.0) * u.tint;\n"
    "}\n";
static const char *HLSL_DEPTH =
    "cbuffer _U_frame : register(b0) { float4 tint; float4 mode; };\n"
    "Texture2D<float> u_tex : register(t0);\n"
    "SamplerState u_samp : register(s0);\n"
    "struct VIn { float2 pos : ATTR0; float2 uv : ATTR1; };\n"
    "struct VOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VOut vs_tex(VIn v) { VOut o; o.pos = float4(v.pos, 0.0, 1.0); o.uv = v.uv; return o; }\n"
    "float4 fs_depth(VOut v) : SV_Target {\n"
    "  float d = u_tex.Sample(u_samp, v.uv);\n"
    "  return float4(d, d, d, 1.0) * tint;\n"
    "}\n";
static const char *HLSL_SHADOW =
    "cbuffer _U_frame : register(b0) { float4 tint; float4 mode; };\n"
    "Texture2D<float> u_tex : register(t0);\n"
    "SamplerComparisonState u_cmp : register(s0);\n"
    "struct VIn { float2 pos : ATTR0; float2 uv : ATTR1; };\n"
    "struct VOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VOut vs_tex(VIn v) { VOut o; o.pos = float4(v.pos, 0.0, 1.0); o.uv = v.uv; return o; }\n"
    "float4 fs_shadow(VOut v) : SV_Target {\n"
    "  float r = u_tex.SampleCmp(u_cmp, v.uv, mode.x);\n"
    "  return float4(r, r, r, 1.0) * tint;\n"
    "}\n";

static tpipe depth_sample_pipe(int shadow) {
  tpipe p = tex_pipe();
  p.fs = shadow ? FS_SHADOW : FS_DEPTH;
  p.msl = MSL_DEPTH;
  p.msl_fs = shadow ? "fs_shadow" : "fs_depth";
  p.hlsl = shadow ? HLSL_SHADOW : HLSL_DEPTH;
  p.hlsl_fs = shadow ? "fs_shadow" : "fs_depth";
  return p;
}

/* A depth-only pipeline (no fragment stage on Metal / D3D11) for `depth_fmt` targets. */
static tpipe depth_only_pipe(int depth_fmt) {
  tpipe p = color_pipe();
  p.color_format = depth_fmt;
  p.has_depth = 1;
  p.depth_test = 1;
  p.depth_write = 1;
  p.depth_cmp = PION_GPU_CMP_LESS;
  p.msl_fs = "";
  p.hlsl_fs = "";
  return p;
}

static int64_t ubo2(int64_t dev, float r, float g, float b, float a, float m0) {
  return ubo(dev, r, g, b, a, m0);
}

static int px_r(const unsigned char *px, int w, int x, int y) { return px[((size_t)y * w + x) * 4]; }

static int near_i(int got, int want, int tol, const char *what) {
  int ok = abs(got - want) <= tol;
  if (!ok) {
    fprintf(stderr, "  %s: got %d, want %d (+-%d)\n", what, got, want, tol);
  }
  return ok;
}

/* One full-target textured draw of `tex` with `samp` through `pipe` into `rt`. */
static int tex_pass(int64_t dev, int64_t rt, int w, int h, int64_t pipe, int64_t vb, int64_t ub,
                    int64_t tex, int64_t samp, char **err) {
  tpass ps = full_pass(w, h);
  ps.has_cc = 1;
  tdraw d;
  memset(&d, 0, sizeof d);
  d.pipe = pipe, d.vb = vb, d.count = 6;
  d.n_u = 1, d.u_slot[0] = 0, d.u_buf[0] = ub;
  d.n_t = 1, d.t_slot[0] = 0, d.s_slot[0] = 0, d.tex[0] = tex, d.samp[0] = samp;
  return run_pass(dev, rt, &ps, &d, 1, err);
}

static void drop_err(char **err) {
  pion_gpu_free(*err);
  *err = NULL;
}

/* Shadow-map style depth-only targets of both formats, sampled raw and through hardware
 * compare (both directions, nearest and linear), a color target's own depth texture (single-sample
 * and 4x multisampled, resolved), and every refusal: compare samplers on color textures, filtered
 * raw depth reads, a pass sampling the depth of its own target, pipeline / target mismatches,
 * missing depth textures. */
static void test_depth_targets(int64_t dev, const char *backend) {
  char *err = NULL;
  const int gles = !strcmp(backend, "gles3");
  /* z_ndc 0.5 stored as GLES 0.5 * z + 0.5, Metal z. */
  const float dl = gles ? 0.75f : 0.5f;
  const int dl8 = (int)(dl * 255.0f + 0.5f);
  int64_t rt = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  int64_t vb_uv = uv_quad(dev);
  float lq[6 * 7];
  quad(lq, -1, -1, 0, 1, 0.5f, RED); /* the left half at z 0.5 */
  int64_t vb_left = vbuf(dev, lq, 6 * 7);
  int64_t ub_white = ubo2(dev, 1, 1, 1, 1, 0);
  int64_t ub_ref = ubo2(dev, 1, 1, 1, 1, (dl + 1.0f) / 2.0f); /* between the left depth and 1 */
  int64_t raw_pipe = make_pipe(dev, (tpipe[]){depth_sample_pipe(0)}, &err);
  if (err) {
    fprintf(stderr, "depth pipeline: %s\n", err);
    drop_err(&err);
  }
  int64_t cmp_pipe = make_pipe(dev, (tpipe[]){depth_sample_pipe(1)}, &err);
  if (err) {
    fprintf(stderr, "shadow pipeline: %s\n", err);
    drop_err(&err);
  }
  CHECK(rt > 0 && vb_uv > 0 && vb_left > 0 && raw_pipe > 0 && cmp_pipe > 0);
  int64_t s_near = pion_gpu_sampler_new(dev, 0, 0, PION_GPU_FILTER_NEAREST, PION_GPU_FILTER_NEAREST, 0, &err);
  int64_t s_lin = pion_gpu_sampler_new(dev, 0, 0, PION_GPU_FILTER_LINEAR, PION_GPU_FILTER_LINEAR, 0, &err);
  int64_t s_less = pion_gpu_sampler_new(dev, 0, 0, PION_GPU_FILTER_NEAREST, PION_GPU_FILTER_NEAREST,
                                        PION_GPU_CMP_LESS, &err);
  int64_t s_greater = pion_gpu_sampler_new(dev, 0, 0, PION_GPU_FILTER_NEAREST, PION_GPU_FILTER_NEAREST,
                                           PION_GPU_CMP_GREATER, &err);
  int64_t s_pcf = pion_gpu_sampler_new(dev, 0, 0, PION_GPU_FILTER_LINEAR, PION_GPU_FILTER_LINEAR,
                                       PION_GPU_CMP_LESS, &err);
  CHECK(s_near > 0 && s_lin > 0 && s_less > 0 && s_greater > 0 && s_pcf > 0);
  const int fmts[2] = {PION_GPU_FMT_DEPTH32_FLOAT, PION_GPU_FMT_DEPTH24_STENCIL8};
  for (int f = 0; f < 2; f++) {
    int64_t shadow = pion_gpu_rt_new_ex(dev, W, H, PION_GPU_FMT_NONE, fmts[f], 1, 0, &err);
    int64_t dpipe = make_pipe(dev, (tpipe[]){depth_only_pipe(fmts[f])}, &err);
    if (err) {
      fprintf(stderr, "depth-only pipeline: %s\n", err);
      drop_err(&err);
    }
    CHECK(shadow > 0 && dpipe > 0);
    tpass ps = full_pass(W, H);
    ps.has_cc = 1; /* ignored: no color */
    ps.has_cd = 1;
    ps.cd = 1;
    tdraw d;
    memset(&d, 0, sizeof d);
    d.pipe = dpipe, d.vb = vb_left, d.count = 6;
    CHECK_EQ(run_pass(dev, shadow, &ps, &d, 1, &err), PION_GPU_OK);
    /* No color: no color texture, no RGBA8 readback. */
    CHECK_EQ(pion_gpu_rt_texture(dev, shadow, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    unsigned char tiny[W * H * 4];
    CHECK_EQ(pion_gpu_read_rgba8(dev, shadow, tiny, sizeof tiny, &err), PION_GPU_E_UNSUPPORTED);
    drop_err(&err);
    int64_t dt = pion_gpu_rt_depth_texture(dev, shadow, &err);
    CHECK(dt > 0);
    CHECK_EQ(pion_gpu_rt_depth_texture(dev, shadow, &err), dt);
    /* Raw depth (nearest): the left half holds dl, the right half the cleared 1. */
    CHECK_EQ(tex_pass(dev, rt, W, H, raw_pipe, vb_uv, ub_white, dt, s_near, &err), PION_GPU_OK);
    unsigned char *px = read_rt(dev, rt, W, H);
    CHECK(near_i(px_r(px, W, 3, 8), dl8, 1, "raw depth left"));
    CHECK(near_i(px_r(px, W, 12, 8), 255, 0, "raw depth right"));
    free(px);
    /* Hardware compare, result = ref OP depth: LESS passes only where depth is 1. */
    CHECK_EQ(tex_pass(dev, rt, W, H, cmp_pipe, vb_uv, ub_ref, dt, s_less, &err), PION_GPU_OK);
    px = read_rt(dev, rt, W, H);
    CHECK(near_i(px_r(px, W, 3, 8), 0, 0, "compare less left"));
    CHECK(near_i(px_r(px, W, 12, 8), 255, 0, "compare less right"));
    free(px);
    CHECK_EQ(tex_pass(dev, rt, W, H, cmp_pipe, vb_uv, ub_ref, dt, s_greater, &err), PION_GPU_OK);
    px = read_rt(dev, rt, W, H);
    CHECK(near_i(px_r(px, W, 3, 8), 255, 0, "compare greater left"));
    CHECK(near_i(px_r(px, W, 12, 8), 0, 0, "compare greater right"));
    free(px);
    CHECK_EQ(tex_pass(dev, rt, W, H, cmp_pipe, vb_uv, ub_ref, dt, s_pcf, &err), PION_GPU_OK);
    px = read_rt(dev, rt, W, H);
    CHECK(near_i(px_r(px, W, 2, 8), 0, 0, "pcf left"));
    CHECK(near_i(px_r(px, W, 13, 8), 255, 0, "pcf right"));
    free(px);
    /* Raw depth needs nearest filters; compare samplers need depth textures. */
    CHECK_EQ(tex_pass(dev, rt, W, H, raw_pipe, vb_uv, ub_white, dt, s_lin, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    int64_t ct = pion_gpu_texture_new(dev, 2, 2, PION_GPU_FMT_RGBA8_UNORM, 0, NULL, 0, &err);
    CHECK_EQ(tex_pass(dev, rt, W, H, cmp_pipe, vb_uv, ub_ref, ct, s_less, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    pion_gpu_texture_destroy(dev, ct);
    /* Pipelines must match: a color pipeline cannot draw into a depth-only target. */
    int64_t cp = make_pipe(dev, (tpipe[]){color_pipe()}, &err);
    d.pipe = cp;
    CHECK_EQ(run_pass(dev, shadow, &ps, &d, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    d.pipe = dpipe;
    CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    pion_gpu_pipeline_destroy(dev, cp);
    /* The texture handle can be dropped and taken again; destroying the target kills it. */
    pion_gpu_texture_destroy(dev, dt);
    CHECK_EQ(tex_pass(dev, rt, W, H, raw_pipe, vb_uv, ub_white, dt, s_near, &err), PION_GPU_E_INVALID_HANDLE);
    int64_t dt2 = pion_gpu_rt_depth_texture(dev, shadow, &err);
    CHECK(dt2 > 0 && dt2 != dt);
    pion_gpu_rt_destroy(dev, shadow);
    CHECK_EQ(tex_pass(dev, rt, W, H, raw_pipe, vb_uv, ub_white, dt2, s_near, &err), PION_GPU_E_INVALID_HANDLE);
    pion_gpu_texture_destroy(dev, dt2);
    pion_gpu_pipeline_destroy(dev, dpipe);
  }
  /* A color target's own depth buffer, sampled afterwards; never by a pass drawing into it. */
  int64_t rtc = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 1, 1, &err);
  tpipe cpd = color_pipe();
  cpd.has_depth = 1, cpd.depth_test = 1, cpd.depth_write = 1;
  int64_t cdp = make_pipe(dev, &cpd, &err);
  tpass ps = full_pass(W, H);
  ps.has_cc = 1, ps.has_cd = 1, ps.cd = 1;
  tdraw d;
  memset(&d, 0, sizeof d);
  d.pipe = cdp, d.vb = vb_left, d.count = 6;
  CHECK_EQ(run_pass(dev, rtc, &ps, &d, 1, &err), PION_GPU_OK);
  int64_t dtc = pion_gpu_rt_depth_texture(dev, rtc, &err);
  CHECK(dtc > 0);
  CHECK_EQ(tex_pass(dev, rt, W, H, raw_pipe, vb_uv, ub_white, dtc, s_near, &err), PION_GPU_OK);
  unsigned char *px = read_rt(dev, rt, W, H);
  CHECK(near_i(px_r(px, W, 3, 3), dl8, 1, "color target depth left"));
  CHECK(near_i(px_r(px, W, 12, 3), 255, 0, "color target depth right"));
  free(px);
  tpipe self = depth_sample_pipe(0);
  self.has_depth = 1;
  int64_t self_pipe = make_pipe(dev, &self, &err);
  CHECK_EQ(tex_pass(dev, rtc, W, H, self_pipe, vb_uv, ub_white, dtc, s_near, &err), PION_GPU_E_INVALID_ARGUMENT);
  CHECK(err != NULL && strstr(err, "own texture") != NULL);
  drop_err(&err);
  /* 4x multisampled color + depth targets resolve their depth after every pass when the device
   * supports 4x depth resolve (RGBA8 with Depth24Stencil8; RGBA16F with Depth32Float where float
   * MSAA is supported). When `depth_resolve_4x == 0` (e.g. D3D11 FL 10_0), `rt_depth_texture`
   * must refuse the 4x target rather than silently skipping. */
  pion_gpu_host_caps dcaps;
  memset(&dcaps, 0, sizeof dcaps);
  dcaps.struct_size = PION_GPU_HOST_CAPS_V1_SIZE;
  CHECK_EQ(pion_gpu_device_caps(dev, &dcaps, &err), PION_GPU_OK);
  const int ms_fmts[2][2] = {{PION_GPU_FMT_RGBA8_UNORM, PION_GPU_FMT_DEPTH24_STENCIL8},
                             {PION_GPU_FMT_RGBA16_FLOAT, PION_GPU_FMT_DEPTH32_FLOAT}};
  for (int f = 0; f < 2; f++) {
    int64_t ms = pion_gpu_rt_new_ex(dev, W, H, ms_fmts[f][0], ms_fmts[f][1], 4, 0, &err);
    if (f == 1 && ms == PION_GPU_E_UNSUPPORTED) {
      drop_err(&err);
      continue;
    }
    CHECK(ms > 0);
    if (!dcaps.depth_resolve_4x) {
      CHECK_EQ(pion_gpu_rt_depth_texture(dev, ms, &err), PION_GPU_E_INVALID_ARGUMENT);
      drop_err(&err);
      pion_gpu_rt_destroy(dev, ms);
      continue;
    }
    int64_t dtm = pion_gpu_rt_depth_texture(dev, ms, &err);
    if (err) {
      fprintf(stderr, "msaa depth texture: %s\n", err);
      drop_err(&err);
    }
    CHECK(dtm > 0);
    CHECK_EQ(pion_gpu_rt_depth_texture(dev, ms, &err), dtm);
    /* Before any pass the resolved depth is the initial clear, 1. */
    CHECK_EQ(tex_pass(dev, rt, W, H, raw_pipe, vb_uv, ub_white, dtm, s_near, &err), PION_GPU_OK);
    px = read_rt(dev, rt, W, H);
    CHECK(near_i(px_r(px, W, 3, 3), 255, 0, "msaa depth initial left"));
    CHECK(near_i(px_r(px, W, 12, 3), 255, 0, "msaa depth initial right"));
    free(px);
    tpipe mpd = color_pipe();
    mpd.color_format = ms_fmts[f][0];
    mpd.samples = 4;
    mpd.has_depth = 1, mpd.depth_test = 1, mpd.depth_write = 1;
    int64_t mdp = make_pipe(dev, &mpd, &err);
    CHECK(mdp > 0);
    memset(&d, 0, sizeof d);
    d.pipe = mdp, d.vb = vb_left, d.count = 6;
    CHECK_EQ(run_pass(dev, ms, &ps, &d, 1, &err), PION_GPU_OK);
    CHECK_EQ(tex_pass(dev, rt, W, H, raw_pipe, vb_uv, ub_white, dtm, s_near, &err), PION_GPU_OK);
    px = read_rt(dev, rt, W, H);
    CHECK(near_i(px_r(px, W, 3, 3), dl8, 1, "msaa depth left"));
    CHECK(near_i(px_r(px, W, 12, 3), 255, 0, "msaa depth right"));
    free(px);
    /* A pass drawing into the target still cannot sample its resolved depth. */
    tpipe mself = depth_sample_pipe(0);
    mself.color_format = ms_fmts[f][0];
    mself.samples = 4;
    mself.has_depth = 1;
    int64_t mself_pipe = make_pipe(dev, &mself, &err);
    CHECK(mself_pipe > 0);
    CHECK_EQ(tex_pass(dev, ms, W, H, mself_pipe, vb_uv, ub_white, dtm, s_near, &err),
             PION_GPU_E_INVALID_ARGUMENT);
    CHECK(err != NULL && strstr(err, "own texture") != NULL);
    drop_err(&err);
    /* Destroying the target kills its depth texture handle. */
    pion_gpu_rt_destroy(dev, ms);
    CHECK_EQ(tex_pass(dev, rt, W, H, raw_pipe, vb_uv, ub_white, dtm, s_near, &err),
             PION_GPU_E_INVALID_HANDLE);
    drop_err(&err);
    pion_gpu_pipeline_destroy(dev, mself_pipe);
    pion_gpu_pipeline_destroy(dev, mdp);
  }
  /* Without a depth buffer there is no depth texture, multisampled or not. */
  int64_t ms = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 4, &err);
  CHECK(ms > 0);
  CHECK_EQ(pion_gpu_rt_depth_texture(dev, ms, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  CHECK_EQ(pion_gpu_rt_depth_texture(dev, rt, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  /* A depth-only pipeline needs depth and one sample. */
  tpipe bad = depth_only_pipe(PION_GPU_FMT_DEPTH32_FLOAT);
  bad.samples = 4;
  CHECK_EQ(make_pipe(dev, &bad, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  int64_t objs[] = {s_near, s_lin, s_less, s_greater, s_pcf};
  for (size_t i = 0; i < sizeof objs / sizeof objs[0]; i++) {
    pion_gpu_sampler_destroy(dev, objs[i]);
  }
  pion_gpu_rt_destroy(dev, ms);
  pion_gpu_rt_destroy(dev, rtc);
  pion_gpu_pipeline_destroy(dev, self_pipe);
  pion_gpu_pipeline_destroy(dev, cdp);
  pion_gpu_pipeline_destroy(dev, raw_pipe);
  pion_gpu_pipeline_destroy(dev, cmp_pipe);
  pion_gpu_buffer_destroy(dev, vb_uv);
  pion_gpu_buffer_destroy(dev, vb_left);
  pion_gpu_buffer_destroy(dev, ub_white);
  pion_gpu_buffer_destroy(dev, ub_ref);
  pion_gpu_rt_destroy(dev, rt);
}

/* Coplanar geometry: the second quad (green) lands on exactly the first one's depths, so
 * without an offset LESS refuses it and LEQUAL accepts it; a negative offset wins LESS, a
 * positive one loses LEQUAL. `units` alone moves a flat quad, `factor` alone a sloped one. */
static void test_polygon_offset(int64_t dev) {
  char *err = NULL;
  int64_t rt = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 1, 1, &err);
  float red[6 * 7], green[6 * 7];
  quad(red, -1, -1, 1, 1, 0.25f, RED);
  quad(green, -1, -1, 1, 1, 0.25f, GREEN);
  /* Sloped copies: z from 0.1 (left) to 0.7 (right), inside both clip ranges (Metal clips z < 0). */
  float sred[6 * 7], sgreen[6 * 7];
  memcpy(sred, red, sizeof red);
  memcpy(sgreen, green, sizeof green);
  for (int i = 0; i < 6; i++) {
    float z = sred[i * 7] < 0 ? 0.1f : 0.7f;
    sred[i * 7 + 2] = z;
    sgreen[i * 7 + 2] = z;
  }
  int64_t vr = vbuf(dev, red, 6 * 7), vg = vbuf(dev, green, 6 * 7);
  int64_t svr = vbuf(dev, sred, 6 * 7), svg = vbuf(dev, sgreen, 6 * 7);
  struct {
    int cmp, po;
    float factor, units;
    int sloped;
    int want_green;
  } cases[] = {
      {PION_GPU_CMP_LESS, 0, 0, 0, 0, 0},      {PION_GPU_CMP_LESS, 1, 0, -4, 0, 1},
      {PION_GPU_CMP_LESS, 1, 0, 0, 0, 0},      {PION_GPU_CMP_LEQUAL, 0, 0, 0, 0, 1},
      {PION_GPU_CMP_LEQUAL, 1, 0, 4, 0, 0},    {PION_GPU_CMP_LESS, 1, -2, 0, 1, 1},
      {PION_GPU_CMP_LESS, 1, 0, 0, 1, 0},      {PION_GPU_CMP_LEQUAL, 1, 2, 0, 1, 0},
  };
  tpipe base = color_pipe();
  base.has_depth = 1, base.depth_test = 1, base.depth_write = 1, base.depth_cmp = PION_GPU_CMP_LESS;
  int64_t first = make_pipe(dev, &base, &err);
  for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
    tpipe p = base;
    p.depth_cmp = cases[c].cmp;
    p.ext = 1;
    p.po = cases[c].po;
    p.po_factor = cases[c].factor;
    p.po_units = cases[c].units;
    int64_t second = make_pipe(dev, &p, &err);
    CHECK(second > 0);
    tpass ps = full_pass(W, H);
    ps.has_cc = 1, ps.has_cd = 1, ps.cd = 1;
    tdraw d[2];
    memset(d, 0, sizeof d);
    d[0].pipe = first, d[0].vb = cases[c].sloped ? svr : vr, d[0].count = 6;
    d[1].pipe = second, d[1].vb = cases[c].sloped ? svg : vg, d[1].count = 6;
    CHECK_EQ(run_pass(dev, rt, &ps, d, 2, &err), PION_GPU_OK);
    unsigned char *px = read_rt(dev, rt, W, H);
    int g = cases[c].want_green;
    for (int y = 2; y < H; y += 5) {
      for (int x = 2; x < W; x += 5) {
        if (!px_near(px, W, x, y, g ? 0 : 255, g ? 255 : 0, 0, 255, 0)) {
          fprintf(stderr, "  polygon offset case %zu\n", c);
          g_failed++;
          x = W, y = H;
        }
      }
    }
    free(px);
    pion_gpu_pipeline_destroy(dev, second);
  }
  pion_gpu_pipeline_destroy(dev, first);
  pion_gpu_buffer_destroy(dev, vr);
  pion_gpu_buffer_destroy(dev, vg);
  pion_gpu_buffer_destroy(dev, svr);
  pion_gpu_buffer_destroy(dev, svg);
  pion_gpu_rt_destroy(dev, rt);
}

/* A full-target quad whose uv spans `span` around (uc, uc): sampled at (uc, uc) with a
 * constant derivative, so lod = log2(span * texture width) in a 1x1 target. */
static int64_t uv_span_quad(int64_t dev, float uc, float span) {
  float a = uc - span / 2, b = uc + span / 2;
  const float v[6 * 4] = {-1, 1, a, a, -1, -1, a, b, 1, -1, b, b, -1, 1, a, a, 1, -1, b, b, 1, 1, b, a};
  return vbuf(dev, v, 24);
}

/* The six minification filters on a 4x4 mipmapped texture of columns 255 255 0 0 (level 1:
 * 255 0, level 2: 128), each sampled at two points: lod 1.3 between texel centers (within-level
 * filter, nearest level 1) and lod 1.7 on a uniform region (nearest level 2). Every filter gives
 * a different pair. Then a mipmapped render target: levels follow `generate_mipmaps` only. */
static void test_filter_modes(int64_t dev) {
  char *err = NULL;
  unsigned char texels[4 * 4 * 4];
  for (int i = 0; i < 16; i++) {
    unsigned char v = (i % 4) < 2 ? 255 : 0;
    texels[i * 4] = texels[i * 4 + 1] = texels[i * 4 + 2] = v;
    texels[i * 4 + 3] = 255;
  }
  int64_t tex = pion_gpu_texture_new(dev, 4, 4, PION_GPU_FMT_RGBA8_UNORM, 1, texels, sizeof texels, &err);
  int64_t rt = pion_gpu_rt_new(dev, 1, 1, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  int64_t pipe = make_pipe(dev, (tpipe[]){tex_pipe()}, &err);
  int64_t ub = ubo(dev, 1, 1, 1, 1, 0);
  int64_t qa = uv_span_quad(dev, 0.4375f, 0.6156f); /* lod 1.3 */
  int64_t qb = uv_span_quad(dev, 0.25f, 0.8123f);   /* lod 1.7 */
  CHECK(tex > 0 && rt > 0 && pipe > 0 && ub > 0 && qa > 0 && qb > 0);
  static const struct {
    int filter, a, b, tol;
    const char *name;
  } want[] = {
      {PION_GPU_FILTER_NEAREST, 255, 255, 3, "Nearest"},
      {PION_GPU_FILTER_LINEAR, 191, 255, 4, "Linear"},
      {PION_GPU_FILTER_NEAREST_MIPMAP_NEAREST, 255, 128, 3, "NearestMipmapNearest"},
      {PION_GPU_FILTER_LINEAR_MIPMAP_NEAREST, 159, 128, 4, "LinearMipmapNearest"},
      {PION_GPU_FILTER_NEAREST_MIPMAP_LINEAR, 217, 166, 14, "NearestMipmapLinear"},
      {PION_GPU_FILTER_LINEAR_MIPMAP_LINEAR, 150, 166, 14, "LinearMipmapLinear"},
  };
  for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
    int64_t s = pion_gpu_sampler_new(dev, PION_GPU_ADDR_REPEAT, PION_GPU_ADDR_REPEAT, PION_GPU_FILTER_NEAREST,
                                     want[i].filter, 0, &err);
    CHECK(s > 0);
    CHECK_EQ(tex_pass(dev, rt, 1, 1, pipe, qa, ub, tex, s, &err), PION_GPU_OK);
    unsigned char *px = read_rt(dev, rt, 1, 1);
    CHECK(near_i(px[0], want[i].a, want[i].tol, want[i].name));
    free(px);
    CHECK_EQ(tex_pass(dev, rt, 1, 1, pipe, qb, ub, tex, s, &err), PION_GPU_OK);
    px = read_rt(dev, rt, 1, 1);
    CHECK(near_i(px[0], want[i].b, want[i].tol, want[i].name));
    free(px);
    pion_gpu_sampler_destroy(dev, s);
  }
  /* Mipmapped render target: render level 0, generate, sample lower levels. */
  int64_t rtm = pion_gpu_rt_new_ex(dev, 4, 4, PION_GPU_FMT_RGBA8_UNORM, PION_GPU_FMT_NONE, 1, 1, &err);
  int64_t cp = make_pipe(dev, (tpipe[]){color_pipe()}, &err);
  float v[6 * 7];
  const float white[4] = {1, 1, 1, 1};
  quad(v, -1, -1, 0, 1, 0, white); /* columns 0, 1 white over black */
  int64_t vw = vbuf(dev, v, 6 * 7);
  quad(v, -1, -1, 1, 1, 0, white);
  int64_t vall = vbuf(dev, v, 6 * 7);
  CHECK(rtm > 0 && cp > 0 && vw > 0 && vall > 0);
  tpass ps = full_pass(4, 4);
  ps.has_cc = 1, ps.cc[3] = 1;
  tdraw d;
  memset(&d, 0, sizeof d);
  d.pipe = cp, d.vb = vw, d.count = 6;
  CHECK_EQ(run_pass(dev, rtm, &ps, &d, 1, &err), PION_GPU_OK);
  int64_t tm = pion_gpu_rt_texture(dev, rtm, &err);
  CHECK_EQ(pion_gpu_texture_generate_mipmaps(dev, tm, &err), PION_GPU_OK);
  int64_t snn = pion_gpu_sampler_new(dev, PION_GPU_ADDR_REPEAT, PION_GPU_ADDR_REPEAT, PION_GPU_FILTER_NEAREST,
                                     PION_GPU_FILTER_NEAREST_MIPMAP_NEAREST, 0, &err);
  int64_t sln = pion_gpu_sampler_new(dev, PION_GPU_ADDR_REPEAT, PION_GPU_ADDR_REPEAT, PION_GPU_FILTER_NEAREST,
                                     PION_GPU_FILTER_LINEAR_MIPMAP_NEAREST, 0, &err);
  CHECK_EQ(tex_pass(dev, rt, 1, 1, pipe, qb, ub, tm, snn, &err), PION_GPU_OK);
  unsigned char *px = read_rt(dev, rt, 1, 1);
  CHECK(near_i(px[0], 128, 3, "generated level 2"));
  free(px);
  CHECK_EQ(tex_pass(dev, rt, 1, 1, pipe, qa, ub, tm, sln, &err), PION_GPU_OK);
  px = read_rt(dev, rt, 1, 1);
  CHECK(near_i(px[0], 159, 4, "generated level 1"));
  free(px);
  /* Level 0 turns white: the lower levels keep the old content until regenerated. */
  d.vb = vall;
  CHECK_EQ(run_pass(dev, rtm, &ps, &d, 1, &err), PION_GPU_OK);
  CHECK_EQ(tex_pass(dev, rt, 1, 1, pipe, qb, ub, tm, snn, &err), PION_GPU_OK);
  px = read_rt(dev, rt, 1, 1);
  CHECK(near_i(px[0], 128, 3, "stale level 2"));
  free(px);
  CHECK_EQ(pion_gpu_texture_generate_mipmaps(dev, tm, &err), PION_GPU_OK);
  CHECK_EQ(tex_pass(dev, rt, 1, 1, pipe, qb, ub, tm, snn, &err), PION_GPU_OK);
  px = read_rt(dev, rt, 1, 1);
  CHECK(near_i(px[0], 255, 0, "regenerated level 2"));
  free(px);
  /* Nothing to generate: single-level and depth textures. */
  int64_t flat = pion_gpu_texture_new(dev, 4, 4, PION_GPU_FMT_RGBA8_UNORM, 0, NULL, 0, &err);
  CHECK_EQ(pion_gpu_texture_generate_mipmaps(dev, flat, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  int64_t sh = pion_gpu_rt_new_ex(dev, 4, 4, PION_GPU_FMT_NONE, PION_GPU_FMT_DEPTH32_FLOAT, 1, 0, &err);
  CHECK_EQ(pion_gpu_texture_generate_mipmaps(dev, pion_gpu_rt_depth_texture(dev, sh, &err), &err),
           PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  CHECK_EQ(pion_gpu_texture_generate_mipmaps(dev, pion_gpu_rt_texture(dev, rt, &err), &err),
           PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  /* HDR mipmaps (IBL / PMREM chains) where float targets exist. */
  int64_t rth = pion_gpu_rt_new_ex(dev, 8, 8, PION_GPU_FMT_RGBA16_FLOAT, PION_GPU_FMT_NONE, 1, 1, &err);
  if (rth > 0) {
    CHECK_EQ(pion_gpu_texture_generate_mipmaps(dev, pion_gpu_rt_texture(dev, rth, &err), &err), PION_GPU_OK);
    pion_gpu_rt_destroy(dev, rth);
  } else {
    CHECK_EQ(rth, PION_GPU_E_UNSUPPORTED);
    drop_err(&err);
  }
  pion_gpu_texture_destroy(dev, flat);
  pion_gpu_rt_destroy(dev, sh);
  pion_gpu_sampler_destroy(dev, snn);
  pion_gpu_sampler_destroy(dev, sln);
  pion_gpu_rt_destroy(dev, rtm);
  pion_gpu_pipeline_destroy(dev, cp);
  pion_gpu_buffer_destroy(dev, vw);
  pion_gpu_buffer_destroy(dev, vall);
  pion_gpu_buffer_destroy(dev, qa);
  pion_gpu_buffer_destroy(dev, qb);
  pion_gpu_buffer_destroy(dev, ub);
  pion_gpu_pipeline_destroy(dev, pipe);
  pion_gpu_texture_destroy(dev, tex);
  pion_gpu_rt_destroy(dev, rt);
}

static uint16_t rd16(const unsigned char *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

/* RGBA16F targets keep values above 1 and below 0 bit-exactly (`read_rgba16f`, top-down), sample
 * as HDR textures, RG16F renders, and float MSAA resolves. */
static void test_hdr(int64_t dev) {
  char *err = NULL;
  int64_t rtf = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA16_FLOAT, 0, 1, &err);
  if (rtf <= 0) {
    CHECK_EQ(rtf, PION_GPU_E_UNSUPPORTED);
    drop_err(&err);
    return;
  }
  tpipe p = color_pipe();
  p.color_format = PION_GPU_FMT_RGBA16_FLOAT;
  int64_t pipe = make_pipe(dev, &p, &err);
  const float hdr[4] = {2.0f, 0.5f, -1.0f, 1.0f};
  float v[6 * 7];
  quad(v, -1, 0, 1, 1, 0, hdr); /* the top half */
  int64_t vb = vbuf(dev, v, 6 * 7);
  CHECK(pipe > 0 && vb > 0);
  tpass ps = full_pass(W, H);
  ps.has_cc = 1, ps.cc[0] = 0.25f, ps.cc[3] = 1;
  tdraw d;
  memset(&d, 0, sizeof d);
  d.pipe = pipe, d.vb = vb, d.count = 6;
  CHECK_EQ(run_pass(dev, rtf, &ps, &d, 1, &err), PION_GPU_OK);
  unsigned char *px = (unsigned char *)malloc(W * H * 8);
  CHECK_EQ(pion_gpu_read_rgba16f(dev, rtf, px, W * H * 8, &err), PION_GPU_OK);
  const unsigned char *top = px + (2 * W + 3) * 8, *bottom = px + ((H - 2) * W + 3) * 8;
  CHECK_EQ(rd16(top), 0x4000);     /* 2.0 */
  CHECK_EQ(rd16(top + 2), 0x3800); /* 0.5 */
  CHECK_EQ(rd16(top + 4), 0xBC00); /* -1.0 */
  CHECK_EQ(rd16(top + 6), 0x3C00); /* 1.0 */
  CHECK_EQ(rd16(bottom), 0x3400);  /* 0.25 */
  CHECK_EQ(rd16(bottom + 2), 0);
  CHECK_EQ(rd16(bottom + 6), 0x3C00);
  CHECK_EQ(pion_gpu_read_rgba16f(dev, rtf, px, W * H * 8 - 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  free(px);
  /* Sampled with a 0.25 tint into RGBA8: 2.0 survives as 0.5. */
  int64_t rt = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  unsigned char one[8];
  CHECK_EQ(pion_gpu_read_rgba16f(dev, rt, one, sizeof one, &err), PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  int64_t tpipe_h = make_pipe(dev, (tpipe[]){tex_pipe()}, &err);
  int64_t vuv = uv_quad(dev);
  int64_t uq = ubo(dev, 0.25f, 0.25f, 0.25f, 1, 0);
  int64_t ur = ubo(dev, 0.5f, 0.5f, 0.5f, 1, 1);
  int64_t s = pion_gpu_sampler_new(dev, 0, 0, PION_GPU_FILTER_NEAREST, PION_GPU_FILTER_NEAREST, 0, &err);
  CHECK_EQ(tex_pass(dev, rt, W, H, tpipe_h, vuv, uq, pion_gpu_rt_texture(dev, rtf, &err), s, &err), PION_GPU_OK);
  unsigned char *p8 = read_rt(dev, rt, W, H);
  CHECK(px_near(p8, W, 3, 2, 128, 32, 0, 255, 1));
  CHECK(px_near(p8, W, 3, H - 2, 16, 0, 0, 255, 1));
  free(p8);
  /* RG16F: (1.5, 0.25) shown as (r, g, 0, 1) * 0.5. */
  int64_t rtg = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RG16_FLOAT, 0, 1, &err);
  tpipe pg = color_pipe();
  pg.color_format = PION_GPU_FMT_RG16_FLOAT;
  int64_t pipe_g = make_pipe(dev, &pg, &err);
  const float rg[4] = {1.5f, 0.25f, 0, 1};
  quad(v, -1, -1, 1, 1, 0, rg);
  int64_t vrg = vbuf(dev, v, 6 * 7);
  CHECK(rtg > 0 && pipe_g > 0);
  d.pipe = pipe_g, d.vb = vrg;
  CHECK_EQ(run_pass(dev, rtg, &ps, &d, 1, &err), PION_GPU_OK);
  CHECK_EQ(tex_pass(dev, rt, W, H, tpipe_h, vuv, ur, pion_gpu_rt_texture(dev, rtg, &err), s, &err), PION_GPU_OK);
  p8 = read_rt(dev, rt, W, H);
  CHECK(px_near(p8, W, 8, 8, 191, 32, 0, 255, 1));
  free(p8);
  /* 4x MSAA float target, where supported. */
  int64_t rtm = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA16_FLOAT, 0, 4, &err);
  if (rtm > 0) {
    tpipe pm = p;
    pm.samples = 4;
    int64_t pipe_m = make_pipe(dev, &pm, &err);
    d.pipe = pipe_m, d.vb = vb;
    CHECK_EQ(run_pass(dev, rtm, &ps, &d, 1, &err), PION_GPU_OK);
    unsigned char m[W * H * 8];
    CHECK_EQ(pion_gpu_read_rgba16f(dev, rtm, m, sizeof m, &err), PION_GPU_OK);
    CHECK_EQ(rd16(m + (2 * W + 3) * 8), 0x4000);
    CHECK_EQ(rd16(m + ((H - 2) * W + 3) * 8), 0x3400);
    pion_gpu_pipeline_destroy(dev, pipe_m);
    pion_gpu_rt_destroy(dev, rtm);
  } else {
    CHECK_EQ(rtm, PION_GPU_E_UNSUPPORTED);
    drop_err(&err);
  }
  pion_gpu_sampler_destroy(dev, s);
  int64_t bufs[] = {vb, vuv, uq, ur, vrg};
  for (size_t i = 0; i < sizeof bufs / sizeof bufs[0]; i++) {
    pion_gpu_buffer_destroy(dev, bufs[i]);
  }
  pion_gpu_pipeline_destroy(dev, pipe);
  pion_gpu_pipeline_destroy(dev, pipe_g);
  pion_gpu_pipeline_destroy(dev, tpipe_h);
  pion_gpu_rt_destroy(dev, rtg);
  pion_gpu_rt_destroy(dev, rt);
  pion_gpu_rt_destroy(dev, rtf);
}

static const char *VS_INST =
    "#version 300 es\n"
    "layout(location = 0) in vec2 a_pos;\n"
    "layout(location = 1) in vec2 a_off;\n"
    "layout(location = 2) in vec4 a_col;\n"
    "out vec4 v_col;\n"
    "void main() { v_col = a_col; gl_Position = vec4(a_pos + a_off, 0.0, 1.0); }\n";
static const char *MSL_INST =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct VIn { float2 pos [[attribute(0)]]; float2 off [[attribute(1)]]; float4 col [[attribute(2)]]; };\n"
    "struct VOut { float4 pos [[position]]; float4 col; };\n"
    "vertex VOut vs_inst(VIn v [[stage_in]]) { VOut o; o.pos = float4(v.pos + v.off, 0.0, 1.0); o.col = v.col; return o; }\n"
    "fragment float4 fs_color(VOut v [[stage_in]]) { return v.col; }\n";
static const char *HLSL_INST =
    "struct VIn { float2 pos : ATTR0; float2 off : ATTR1; float4 col : ATTR2; };\n"
    "struct VOut { float4 pos : SV_Position; float4 col : COLOR0; };\n"
    "VOut vs_inst(VIn v) { VOut o; o.pos = float4(v.pos + v.off, 0.0, 1.0); o.col = v.col; return o; }\n"
    "float4 fs_color(VOut v) : SV_Target { return v.col; }\n";

/* Two vertex buffer streams: stream 0 per vertex (a quad), stream 1 per instance (offset and
 * color); four instances land in the four quadrants. Bounds of both streams are checked. */
static void test_instancing(int64_t dev) {
  char *err = NULL;
  tpipe p = color_pipe();
  p.vs = VS_INST;
  p.msl = MSL_INST;
  p.msl_vs = "vs_inst";
  p.hlsl = HLSL_INST;
  p.hlsl_vs = "vs_inst";
  p.stride = 8;
  p.n_attrs = 3;
  p.attr[0][0] = 0, p.attr[0][1] = PION_GPU_VF_FLOAT32X2, p.attr[0][2] = 0, p.attr[0][3] = 0;
  p.attr[1][0] = 1, p.attr[1][1] = PION_GPU_VF_FLOAT32X2, p.attr[1][2] = 0, p.attr[1][3] = 1;
  p.attr[2][0] = 2, p.attr[2][1] = PION_GPU_VF_FLOAT32X4, p.attr[2][2] = 8, p.attr[2][3] = 1;
  p.ext = 1;
  p.n_streams = 2;
  p.stream_stride[0] = 8, p.stream_step[0] = PION_GPU_STEP_VERTEX;
  p.stream_stride[1] = 24, p.stream_step[1] = PION_GPU_STEP_INSTANCE;
  int64_t pipe = make_pipe(dev, &p, &err);
  if (err) {
    fprintf(stderr, "instancing pipeline: %s\n", err);
    drop_err(&err);
  }
  const float geo[12] = {-0.4f, -0.4f, 0.4f, -0.4f, 0.4f, 0.4f, -0.4f, -0.4f, 0.4f, 0.4f, -0.4f, 0.4f};
  const float inst[4 * 6] = {-0.5f, 0.5f, 1, 0, 0, 1, 0.5f, 0.5f, 0, 1, 0, 1,
                             -0.5f, -0.5f, 0, 0, 1, 1, 0.5f, -0.5f, 1, 1, 1, 1};
  int64_t vg = vbuf(dev, geo, 12), vi = vbuf(dev, inst, 24);
  uint16_t idx[6] = {0, 1, 2, 3, 4, 5};
  int64_t ib = pion_gpu_buffer_new(dev, PION_GPU_BUF_INDEX16, idx, sizeof idx, &err);
  int64_t rt = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  CHECK(pipe > 0 && vg > 0 && vi > 0 && ib > 0 && rt > 0);
  tpass ps = full_pass(W, H);
  ps.has_cc = 1, ps.cc[3] = 1;
  ps.ext = 1;
  tdraw d;
  memset(&d, 0, sizeof d);
  d.pipe = pipe, d.vb = vg, d.count = 6, d.inst = 4, d.n_vb = 2, d.vbx[1] = vi;
  for (int indexed = 0; indexed < 2; indexed++) {
    d.ib = indexed ? ib : 0;
    CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
    unsigned char *px = read_rt(dev, rt, W, H);
    CHECK(px_near(px, W, 4, 4, 255, 0, 0, 255, 0));
    CHECK(px_near(px, W, 11, 4, 0, 255, 0, 255, 0));
    CHECK(px_near(px, W, 4, 11, 0, 0, 255, 255, 0));
    CHECK(px_near(px, W, 11, 11, 255, 255, 255, 255, 0));
    CHECK(px_near(px, W, 0, 0, 0, 0, 0, 255, 0));
    CHECK(px_near(px, W, 8, 8, 0, 0, 0, 255, 0));
    free(px);
  }
  /* Refusals draw nothing (the instances stay on the target). */
  tdraw bad = d;
  bad.inst = 5; /* the instance stream holds 4 */
  CHECK_EQ(run_pass(dev, rt, &ps, &bad, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  CHECK(err && strstr(err, "instance"));
  drop_err(&err);
  bad.inst = -1;
  CHECK_EQ(run_pass(dev, rt, &ps, &bad, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  bad = d;
  bad.n_vb = 1; /* the pipeline has two streams */
  CHECK_EQ(run_pass(dev, rt, &ps, &bad, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  bad = d;
  bad.ib = 0, bad.count = 7; /* past the per-vertex stream */
  CHECK_EQ(run_pass(dev, rt, &ps, &bad, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  bad = d;
  bad.vbx[1] = ib; /* an index buffer as a vertex stream */
  CHECK_EQ(run_pass(dev, rt, &ps, &bad, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  unsigned char *px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 11, 11, 255, 255, 255, 255, 0));
  free(px);
  /* Zero instances: nothing drawn. */
  bad = d;
  bad.inst = 0;
  CHECK_EQ(run_pass(dev, rt, &ps, &bad, 1, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 4, 4, 0, 0, 0, 255, 0));
  free(px);
  /* A v0.1 single-stream pipeline drawn through the extension with instances: every instance
   * repeats the same vertices. */
  int64_t cp = make_pipe(dev, (tpipe[]){color_pipe()}, &err);
  float qv[6 * 7];
  quad(qv, -1, 0, 1, 1, 0, BLUE);
  int64_t qb = vbuf(dev, qv, 6 * 7);
  memset(&bad, 0, sizeof bad);
  bad.pipe = cp, bad.vb = qb, bad.count = 6, bad.inst = 3;
  CHECK_EQ(run_pass(dev, rt, &ps, &bad, 1, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 3, 3, 0, 0, 255, 255, 0));
  free(px);
  pion_gpu_pipeline_destroy(dev, cp);
  pion_gpu_buffer_destroy(dev, qb);
  pion_gpu_pipeline_destroy(dev, pipe);
  pion_gpu_buffer_destroy(dev, vg);
  pion_gpu_buffer_destroy(dev, vi);
  pion_gpu_buffer_destroy(dev, ib);
  pion_gpu_rt_destroy(dev, rt);
}

static const char *VS_POINT =
    "#version 300 es\n"
    "layout(location = 0) in vec3 a_pos;\n"
    "layout(location = 1) in vec4 a_col;\n"
    "void main() { gl_Position = vec4(a_pos, 1.0); gl_PointSize = 8.0; }\n";
static const char *FS_POINT =
    "#version 300 es\n"
    "precision highp float;\n"
    "out vec4 o_col;\n"
    "void main() { o_col = vec4(gl_PointCoord.x, gl_PointCoord.y, 0.0, 1.0); }\n";
static const char *MSL_POINT =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct VIn { float3 pos [[attribute(0)]]; float4 col [[attribute(1)]]; };\n"
    "struct VOut { float4 pos [[position]]; float size [[point_size]]; };\n"
    "vertex VOut vs_point(VIn v [[stage_in]]) { VOut o; o.pos = float4(v.pos, 1.0); o.size = 8.0; return o; }\n"
    "fragment float4 fs_point(VOut v [[stage_in]], float2 pc [[point_coord]]) { return float4(pc.x, pc.y, 0.0, 1.0); }\n";

/* An 8x8 point at the center: its size is honored and the point coordinate runs left to right
 * and top to bottom (y = 0 at the top) on GLES and Metal; D3D11 refuses PointList. */
static void test_points(int64_t dev, const char *backend) {
  char *err = NULL;
  tpipe p = color_pipe();
  p.vs = VS_POINT;
  p.fs = FS_POINT;
  p.msl = MSL_POINT;
  p.msl_vs = "vs_point";
  p.msl_fs = "fs_point";
  p.topology = PION_GPU_TOPO_POINTS;
  int64_t pipe = make_pipe(dev, &p, &err);
  if (!strcmp(backend, "d3d11")) {
    CHECK_EQ(pipe, PION_GPU_E_UNSUPPORTED);
    CHECK(err != NULL && strlen(err) > 0);
    drop_err(&err);
    return;
  }
  if (err) {
    fprintf(stderr, "point pipeline: %s\n", err);
    drop_err(&err);
  }
  const float v[7] = {0, 0, 0, 1, 1, 1, 1};
  int64_t vb = vbuf(dev, v, 7);
  int64_t rt = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  CHECK(pipe > 0 && vb > 0 && rt > 0);
  tpass ps = full_pass(W, H);
  ps.has_cc = 1;
  tdraw d;
  memset(&d, 0, sizeof d);
  d.pipe = pipe, d.vb = vb, d.count = 1;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
  unsigned char *px = read_rt(dev, rt, W, H);
  /* Pixel centers of the point at (k + 0.5) / 8 for k = 0..7: 16, 48, .., 239. */
  CHECK(px_near(px, W, 4, 4, 16, 16, 0, 255, 2));    /* top-left of the point */
  CHECK(px_near(px, W, 11, 4, 239, 16, 0, 255, 2));  /* top-right */
  CHECK(px_near(px, W, 4, 11, 16, 239, 0, 255, 2));  /* bottom-left */
  CHECK(px_near(px, W, 11, 11, 239, 239, 0, 255, 2));
  CHECK(px_near(px, W, 3, 7, 0, 0, 0, 0, 0));        /* outside: 8 pixels wide */
  CHECK(px_near(px, W, 7, 12, 0, 0, 0, 0, 0));
  free(px);
  pion_gpu_pipeline_destroy(dev, pipe);
  pion_gpu_buffer_destroy(dev, vb);
  pion_gpu_rt_destroy(dev, rt);
}

static const char *VS_VTF =
    "#version 300 es\n"
    "layout(location = 0) in vec3 a_pos;\n"
    "layout(location = 1) in vec4 a_col;\n"
    "uniform highp sampler2D u_lut;\n"
    "out vec4 v_col;\n"
    "void main() { vec4 o = texture(u_lut, vec2(0.25, 0.5)); v_col = a_col; gl_Position = vec4(a_pos.xy + o.xy, a_pos.z, 1.0); }\n";
static const char *MSL_VTF =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct VIn { float3 pos [[attribute(0)]]; float4 col [[attribute(1)]]; };\n"
    "struct VOut { float4 pos [[position]]; float4 col; };\n"
    "vertex VOut vs_vtf(VIn v [[stage_in]], texture2d<float> lut [[texture(0)]], sampler s [[sampler(0)]]) {\n"
    "  float4 o = lut.sample(s, float2(0.25, 0.5), level(0));\n"
    "  VOut r; r.pos = float4(v.pos.xy + o.xy, v.pos.z, 1.0); r.col = v.col; return r;\n"
    "}\n"
    "fragment float4 fs_color(VOut v [[stage_in]]) { return v.col; }\n";
static const char *HLSL_VTF =
    "Texture2D<float4> u_lut : register(t0);\n"
    "SamplerState u_samp : register(s0);\n"
    "struct VIn { float3 pos : ATTR0; float4 col : ATTR1; };\n"
    "struct VOut { float4 pos : SV_Position; float4 col : COLOR0; };\n"
    "VOut vs_vtf(VIn v) {\n"
    "  float4 o = u_lut.SampleLevel(u_samp, float2(0.25, 0.5), 0);\n"
    "  VOut r; r.pos = float4(v.pos.xy + o.xy, v.pos.z, 1.0); r.col = v.col; return r;\n"
    "}\n"
    "float4 fs_color(VOut v) : SV_Target { return v.col; }\n";

/* An RGBA32F lookup texture read in the vertex stage moves a quad by an exact float offset. */
static void test_vertex_texture_fetch(int64_t dev) {
  char *err = NULL;
  const float lut[8] = {0.5f, -0.25f, 0.0f, 1.0f, -0.5f, 0.25f, 0.0f, 1.0f};
  int64_t tex = pion_gpu_texture_new(dev, 2, 1, PION_GPU_FMT_RGBA32_FLOAT, 0, lut, sizeof lut, &err);
  tpipe p = color_pipe();
  p.vs = VS_VTF;
  p.msl = MSL_VTF;
  p.msl_vs = "vs_vtf";
  p.hlsl = HLSL_VTF;
  p.hlsl_vs = "vs_vtf";
  p.n_tb = 1;
  p.tb_tex[0] = 0, p.tb_samp[0] = 0, p.tb_name[0] = "u_lut";
  int64_t pipe = make_pipe(dev, &p, &err);
  if (err) {
    fprintf(stderr, "vtf pipeline: %s\n", err);
    drop_err(&err);
  }
  float v[6 * 7];
  quad(v, -0.25f, -0.25f, 0.25f, 0.25f, 0, RED);
  int64_t vb = vbuf(dev, v, 6 * 7);
  int64_t rt = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  int64_t sn = pion_gpu_sampler_new(dev, 0, 0, PION_GPU_FILTER_NEAREST, PION_GPU_FILTER_NEAREST, 0, &err);
  int64_t sl = pion_gpu_sampler_new(dev, 0, 0, PION_GPU_FILTER_LINEAR, PION_GPU_FILTER_NEAREST, 0, &err);
  CHECK(tex > 0 && pipe > 0 && vb > 0 && rt > 0 && sn > 0 && sl > 0);
  tpass ps = full_pass(W, H);
  ps.has_cc = 1, ps.cc[3] = 1;
  tdraw d;
  memset(&d, 0, sizeof d);
  d.pipe = pipe, d.vb = vb, d.count = 6;
  d.n_t = 1, d.t_slot[0] = 0, d.s_slot[0] = 0, d.tex[0] = tex, d.samp[0] = sn;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
  unsigned char *px = read_rt(dev, rt, W, H);
  /* x 0.25..0.75 -> pixels 10..13, y -0.5..0 -> rows 8..11 (top-left origin). */
  CHECK(px_near(px, W, 11, 9, 255, 0, 0, 255, 0));
  CHECK(px_near(px, W, 13, 11, 255, 0, 0, 255, 0));
  CHECK(px_near(px, W, 7, 7, 0, 0, 0, 255, 0)); /* the unmoved place stays empty */
  CHECK(px_near(px, W, 11, 7, 0, 0, 0, 255, 0));
  CHECK(px_near(px, W, 9, 9, 0, 0, 0, 255, 0));
  free(px);
  /* RGBA32F samples with nearest filters only. */
  d.samp[0] = sl;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  pion_gpu_sampler_destroy(dev, sn);
  pion_gpu_sampler_destroy(dev, sl);
  pion_gpu_texture_destroy(dev, tex);
  pion_gpu_pipeline_destroy(dev, pipe);
  pion_gpu_buffer_destroy(dev, vb);
  pion_gpu_rt_destroy(dev, rt);
}

/* A pipeline pairing texture slot 0 with sampler slot 1 (GLES: one unit; Metal: texture(0) with
 * sampler(1)). Format rules apply to that pair, not to the draw rows binding them. */
static const char *MSL_TEX_S1 =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct VIn { float2 pos [[attribute(0)]]; float2 uv [[attribute(1)]]; };\n"
    "struct VOut { float4 pos [[position]]; float2 uv; };\n"
    "struct U { float4 tint; float4 mode; };\n"
    "vertex VOut vs_tex(VIn v [[stage_in]]) { VOut o; o.pos = float4(v.pos, 0.0, 1.0); o.uv = v.uv; return o; }\n"
    "fragment float4 fs_tex(VOut v [[stage_in]], constant U& u [[buffer(0)]],\n"
    "                       texture2d<float> t [[texture(0)]], sampler s [[sampler(1)]]) {\n"
    "  return t.sample(s, v.uv) * u.tint;\n"
    "}\n";
static const char *HLSL_TEX_S1 =
    "cbuffer _U_frame : register(b0) { float4 tint; float4 mode; };\n"
    "Texture2D<float4> u_tex : register(t0);\n"
    "SamplerState u_samp : register(s1);\n"
    "struct VIn { float2 pos : ATTR0; float2 uv : ATTR1; };\n"
    "struct VOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VOut vs_tex(VIn v) { VOut o; o.pos = float4(v.pos, 0.0, 1.0); o.uv = v.uv; return o; }\n"
    "float4 fs_tex(VOut v) : SV_Target { return u_tex.Sample(u_samp, v.uv) * tint; }\n";

static void test_cross_pairs(int64_t dev) {
  char *err = NULL;
  tpipe tp = tex_pipe();
  tp.msl = MSL_TEX_S1;
  tp.hlsl = HLSL_TEX_S1;
  tp.tb_samp[0] = 1;
  int64_t pipe = make_pipe(dev, &tp, &err);
  const float green32[4] = {0, 1, 0, 1};
  const unsigned char red8[4] = {255, 0, 0, 255};
  int64_t t32 = pion_gpu_texture_new(dev, 1, 1, PION_GPU_FMT_RGBA32_FLOAT, 0, green32, 16, &err);
  int64_t t8 = pion_gpu_texture_new(dev, 1, 1, PION_GPU_FMT_RGBA8_UNORM, 0, red8, 4, &err);
  int64_t snear = pion_gpu_sampler_new(dev, 0, 0, PION_GPU_FILTER_NEAREST, PION_GPU_FILTER_NEAREST, 0, &err);
  int64_t nmn = pion_gpu_sampler_new(dev, 0, 0, PION_GPU_FILTER_NEAREST,
                                     PION_GPU_FILTER_NEAREST_MIPMAP_NEAREST, 0, &err);
  int64_t lin = pion_gpu_sampler_new(dev, 0, 0, PION_GPU_FILTER_LINEAR, PION_GPU_FILTER_LINEAR, 0, &err);
  int64_t rt = pion_gpu_rt_new(dev, 2, 2, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  int64_t vb = uv_quad(dev), ub = ubo(dev, 1, 1, 1, 1, 0);
  CHECK(pipe > 0 && t32 > 0 && t8 > 0 && snear > 0 && nmn > 0 && lin > 0 && rt > 0 && vb > 0 && ub > 0);
  CHECK(err == NULL);
  static const struct {
    int s0_linear, s1_linear, ok;
  } cases[] = {
      {0, 1, 0}, /* rows fine (T0+Nearest, T1+Linear); the pipeline's pair T0+Linear is not */
      {1, 0, 1}, /* row 0 (T0+Linear) unused; the pipeline's pair T0+Nearest is fine */
      {1, 2, 1}, /* T0 + NearestMipmapNearest: one level, unfiltered */
  };
  for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
    tpass ps = full_pass(2, 2);
    ps.has_cc = 1;
    tdraw d;
    memset(&d, 0, sizeof d);
    d.pipe = pipe, d.vb = vb, d.count = 6;
    d.n_u = 1, d.u_slot[0] = 0, d.u_buf[0] = ub;
    d.n_t = 2;
    d.t_slot[0] = 0, d.s_slot[0] = 0, d.tex[0] = t32, d.samp[0] = cases[c].s0_linear ? lin : snear;
    d.t_slot[1] = 1, d.s_slot[1] = 1, d.tex[1] = t8;
    d.samp[1] = cases[c].s1_linear == 1 ? lin : cases[c].s1_linear == 2 ? nmn : snear;
    int rc = run_pass(dev, rt, &ps, &d, 1, &err);
    if (!cases[c].ok) {
      CHECK_EQ(rc, PION_GPU_E_INVALID_ARGUMENT);
      CHECK(err != NULL && strstr(err, "Rgba32Float") != NULL);
      drop_err(&err);
      continue;
    }
    CHECK_EQ(rc, PION_GPU_OK);
    unsigned char *px = read_rt(dev, rt, 2, 2);
    int good = px && px_near(px, 2, 1, 1, 0, 255, 0, 255, 2);
    CHECK(good);
    if (!good) {
      fprintf(stderr, "  cross pair case %zu\n", c);
    }
    free(px);
  }
  /* The same pairing rule for a depth texture read without compare. */
  int64_t drt = pion_gpu_rt_new(dev, 2, 2, PION_GPU_FMT_RGBA8_UNORM, 1, 1, &err);
  int64_t dtex = drt > 0 ? pion_gpu_rt_depth_texture(dev, drt, &err) : -1;
  CHECK(dtex > 0);
  tpass ps = full_pass(2, 2);
  ps.has_cc = 1;
  tdraw d;
  memset(&d, 0, sizeof d);
  d.pipe = pipe, d.vb = vb, d.count = 6;
  d.n_u = 1, d.u_slot[0] = 0, d.u_buf[0] = ub;
  d.n_t = 2;
  d.t_slot[0] = 0, d.s_slot[0] = 0, d.tex[0] = dtex, d.samp[0] = snear;
  d.t_slot[1] = 1, d.s_slot[1] = 1, d.tex[1] = t8, d.samp[1] = lin;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  CHECK(err != NULL && strstr(err, "without compare") != NULL);
  drop_err(&err);
  d.samp[0] = lin, d.samp[1] = nmn;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
  CHECK(err == NULL);
  pion_gpu_rt_destroy(dev, drt);
  pion_gpu_rt_destroy(dev, rt);
  pion_gpu_sampler_destroy(dev, snear);
  pion_gpu_sampler_destroy(dev, nmn);
  pion_gpu_sampler_destroy(dev, lin);
  pion_gpu_texture_destroy(dev, t32);
  pion_gpu_texture_destroy(dev, t8);
  pion_gpu_pipeline_destroy(dev, pipe);
  pion_gpu_buffer_destroy(dev, vb);
  pion_gpu_buffer_destroy(dev, ub);
}

/* A render target's texture handle dropped while another thread still samples it (so the drop
 * drains), while a third asks for the target's texture again and the target is destroyed right
 * after: the new handle must not replace the draining one (the target's destroy would then free
 * the target under the drop still using it; ASan reports that). */
typedef struct view_race {
  int64_t dev, rt, view, dst, pipe, vb, ub, samp;
  atomic_int sampled, dropping;
  int64_t got;
  int ok;
} view_race;

static void *view_sampler(void *arg) {
  view_race *c = (view_race *)arg;
  for (int i = 0; i < 400; i++) {
    int rc = tex_pass(c->dev, c->dst, W, H, c->pipe, c->vb, c->ub, c->view, c->samp, NULL);
    atomic_store(&c->sampled, 1);
    if (rc == PION_GPU_E_INVALID_HANDLE) {
      return NULL;
    }
    if (rc != PION_GPU_OK) {
      c->ok = 0;
    }
  }
  return NULL;
}

static void *view_dropper(void *arg) {
  view_race *c = (view_race *)arg;
  while (!atomic_load(&c->sampled)) {
    t_yield();
  }
  atomic_store(&c->dropping, 1);
  pion_gpu_texture_destroy(c->dev, c->view);
  return NULL;
}

static void *view_getter(void *arg) {
  view_race *c = (view_race *)arg;
  while (!atomic_load(&c->dropping)) {
    t_yield();
  }
  for (;;) {
    int64_t h = pion_gpu_rt_texture(c->dev, c->rt, NULL);
    if (h != c->view) {
      c->got = h;
      return NULL;
    }
    t_yield();
  }
}

static void test_view_race(void) {
  char *err = NULL;
  int64_t dev = pion_gpu_device_new(&err);
  CHECK(dev > 0);
  int64_t dst = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  int64_t pipe = make_pipe(dev, (tpipe[]){tex_pipe()}, &err);
  int64_t vb = uv_quad(dev), ub = ubo(dev, 1, 1, 1, 1, 0);
  int64_t samp = pion_gpu_sampler_new(dev, 0, 0, PION_GPU_FILTER_NEAREST, PION_GPU_FILTER_NEAREST, 0, &err);
  CHECK(dst > 0 && pipe > 0 && vb > 0 && ub > 0 && samp > 0);
  for (int it = 0; it < 24; it++) {
    view_race c;
    memset(&c, 0, sizeof c);
    c.dev = dev, c.dst = dst, c.pipe = pipe, c.vb = vb, c.ub = ub, c.samp = samp, c.ok = 1;
    c.rt = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, it & 1, 1, &err);
    c.view = c.rt > 0 ? pion_gpu_rt_texture(dev, c.rt, &err) : -1;
    CHECK(c.rt > 0 && c.view > 0);
    atomic_init(&c.sampled, 0);
    atomic_init(&c.dropping, 0);
    t_thread ts, td, tg;
    t_create(&ts, view_sampler, &c);
    t_create(&td, view_dropper, &c);
    t_create(&tg, view_getter, &c);
    t_join(tg);
    pion_gpu_rt_destroy(dev, c.rt);
    t_join(td);
    t_join(ts);
    CHECK(c.ok);
    CHECK(c.got > 0 && c.got != c.view);
    CHECK_EQ(pion_gpu_rt_texture(dev, c.rt, NULL), PION_GPU_E_INVALID_HANDLE);
  }
  CHECK(err == NULL);
  pion_gpu_device_close(dev);
}

/* ---- v0.2.2: batched pipeline creation ---- */

#if defined(__APPLE__) && defined(PION_GPU_TESTING)
/* Metal test hooks (`pion_gpu_metal.m`, C suite only). */
long long pion_gpu_test_msl_compiles(void);
void pion_gpu_test_set_lib_cache_max(int n);
#define PG_MSL_HOOKS 1
#endif

/* `[u32 count][u32 len][desc]...` over `n` descriptors. */
static wb encode_batch(const tpipe *ps, int n) {
  wb b = {0};
  w32(&b, n);
  for (int i = 0; i < n; i++) {
    wb one = encode_pipe(&ps[i]);
    w32(&b, (int32_t)one.n);
    wb_put(&b, one.p, one.n);
    free(one.p);
  }
  return b;
}

static int make_pipes(int64_t dev, const tpipe *ps, int n, int64_t *out, int32_t *failed, char **err) {
  wb b = encode_batch(ps, n);
  int rc = pion_gpu_pipelines_new(dev, b.p, (int64_t)b.n, out, n, failed, err);
  free(b.p);
  return rc;
}

/* Framing is checked before anything else, every descriptor before the device. */
static void test_batch_frames(void) {
  char *err = NULL;
  int64_t out[4];
  int32_t failed = 7;
  unsigned char tiny[3] = {0};
  CHECK_EQ(pion_gpu_pipelines_new(1, NULL, 4, out, 4, &failed, &err), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(failed, -1);
  drop_err(&err);
  CHECK_EQ(pion_gpu_pipelines_new(1, tiny, 3, out, 4, &failed, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  /* Past the batch limit. */
  wb b = {0};
  w32(&b, PION_GPU_MAX_BATCH_PIPELINES + 1);
  CHECK_EQ(pion_gpu_pipelines_new(1, b.p, (int64_t)b.n, out, 4, &failed, &err), PION_GPU_E_INVALID_ARGUMENT);
  CHECK(err != NULL && strstr(err, "at most 256") != NULL);
  drop_err(&err);
  free(b.p);
  /* Output too small, missing items, trailing bytes, empty items. */
  tpipe two[2] = {color_pipe(), color_pipe()};
  b = encode_batch(two, 2);
  CHECK_EQ(pion_gpu_pipelines_new(1, b.p, (int64_t)b.n, out, 1, &failed, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  CHECK_EQ(pion_gpu_pipelines_new(1, b.p, (int64_t)b.n, NULL, 2, &failed, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  CHECK_EQ(pion_gpu_pipelines_new(1, b.p, (int64_t)b.n - 1, out, 2, &failed, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  wb_put(&b, "x", 1);
  CHECK_EQ(pion_gpu_pipelines_new(1, b.p, (int64_t)b.n, out, 2, &failed, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  free(b.p);
  b = (wb){0};
  w32(&b, 1);
  w32(&b, 0);
  CHECK_EQ(pion_gpu_pipelines_new(1, b.p, (int64_t)b.n, out, 1, &failed, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  free(b.p);
  /* A frame wrong in two ways: the output is looked at before the frame is walked. */
  const unsigned char cut[4] = {1, 0, 0, 0}, none[5] = {0};
  CHECK_EQ(pion_gpu_pipelines_new(1, cut, 4, NULL, 0, &failed, &err), PION_GPU_E_INVALID_ARGUMENT);
  CHECK(err && !strcmp(err, "pipeline batch output too small"));
  CHECK_EQ(failed, -1);
  drop_err(&err);
  CHECK_EQ(pion_gpu_pipelines_new(1, cut, 4, out, 1, &failed, &err), PION_GPU_E_INVALID_ARGUMENT);
  CHECK(err && !strcmp(err, "malformed pipeline batch"));
  drop_err(&err);
  CHECK_EQ(pion_gpu_pipelines_new(1, none, 5, NULL, 0, &failed, &err), PION_GPU_E_INVALID_ARGUMENT);
  CHECK(err && !strcmp(err, "malformed pipeline batch"));
  drop_err(&err);
  /* A bad descriptor is found (and named) before the device handle is looked at. */
  tpipe bad3[3] = {color_pipe(), color_pipe(), color_pipe()};
  bad3[1].color_format = 99;
  failed = -5;
  CHECK_EQ(make_pipes(12345, bad3, 3, out, &failed, &err), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(failed, 1);
  CHECK(err != NULL && !strncmp(err, "pipeline 1: ", 12));
  drop_err(&err);
  /* Valid descriptors, dead device; an empty batch still needs a live device. */
  CHECK_EQ(make_pipes(12345, two, 2, out, &failed, &err), PION_GPU_E_INVALID_HANDLE);
  CHECK_EQ(failed, -1);
  CHECK_EQ(make_pipes(12345, two, 0, out, &failed, &err), PION_GPU_E_INVALID_HANDLE);
  CHECK(err == NULL);
}

#ifdef PG_MSL_HOOKS
/* Shaders with a per-call salt (a distinct source each time). */
static char *salted_msl(int salt) {
  static const char *fmt =
      "#include <metal_stdlib>\n"
      "using namespace metal;\n"
      "// salt %d\n"
      "struct VIn { float3 pos [[attribute(0)]]; float4 col [[attribute(1)]]; };\n"
      "struct VOut { float4 pos [[position]]; float4 col; };\n"
      "vertex VOut vs_color(VIn v [[stage_in]]) { VOut o; o.pos = float4(v.pos, 1.0); o.col = v.col; return o; }\n"
      "fragment float4 fs_color(VOut v [[stage_in]]) { return v.col * %d.0 / %d.0; }\n";
  char *s = (char *)malloc(1024);
  snprintf(s, 1024, fmt, salt, salt + 1, salt + 1);
  return s;
}

static char *salted_fs(int salt) {
  static const char *fmt =
      "#version 300 es\n"
      "precision highp float;\n"
      "// salt %d\n"
      "in vec4 v_col;\n"
      "out vec4 o_col;\n"
      "void main() { o_col = v_col * %d.0 / %d.0; }\n";
  char *s = (char *)malloc(512);
  snprintf(s, 512, fmt, salt, salt + 1, salt + 1);
  return s;
}
#endif

enum { BT_PLAIN, BT_DEPTH, BT_MSAA };

typedef struct bcase {
  tpipe p;
  int target;  /* BT_* */
  int inst;    /* instanced (four quadrants) */
  int want[4]; /* RGBA at the probe: center, or the top-right quadrant when instanced */
} bcase;

/* 16 pipelines: six cull / winding / blend variants of one source, the same on a depth target,
 * plain and blended 4x MSAA, and plain and blended two-stream instancing (a second source); each
 * drawn over a red clear through the handle it got back. */
static int batch_cases(bcase *c) {
  int n = 0;
  for (int depth = 0; depth < 2; depth++) {
    for (int v = 0; v < 6; v++) {
      bcase *b = &c[n++];
      memset(b, 0, sizeof *b);
      b->p = color_pipe();
      b->target = depth ? BT_DEPTH : BT_PLAIN;
      if (depth) {
        b->p.has_depth = 1, b->p.depth_test = 1, b->p.depth_write = 1, b->p.depth_cmp = PION_GPU_CMP_LESS;
      }
      int green[4] = {0, 255, 0, 255}, red[4] = {255, 0, 0, 255}, yellow[4] = {255, 255, 0, 255};
      const int *w = green;
      switch (v) {
        case 1:
          b->p.cull = PION_GPU_CULL_BACK; /* CCW front: drawn */
          break;
        case 2:
          b->p.cull = PION_GPU_CULL_FRONT; /* culled */
          w = red;
          break;
        case 3:
          b->p.cull = PION_GPU_CULL_BACK, b->p.front = PION_GPU_FRONT_CW; /* culled */
          w = red;
          break;
        case 4:
          b->p.blend = 1, b->p.src_rgb = b->p.dst_rgb = b->p.src_a = b->p.dst_a = PION_GPU_BLEND_ONE;
          w = yellow;
          break;
        case 5:
          b->p.blend = 1, b->p.src_rgb = b->p.src_a = PION_GPU_BLEND_ZERO;
          b->p.dst_rgb = b->p.dst_a = PION_GPU_BLEND_ONE;
          w = red;
          break;
        default:
          break;
      }
      memcpy(b->want, w, sizeof b->want);
    }
  }
  for (int blend = 0; blend < 2; blend++) {
    bcase *b = &c[n++];
    memset(b, 0, sizeof *b);
    b->p = color_pipe();
    b->p.samples = 4;
    b->target = BT_MSAA;
    if (blend) {
      b->p.blend = 1, b->p.src_rgb = b->p.dst_rgb = b->p.src_a = b->p.dst_a = PION_GPU_BLEND_ONE;
    }
    int w[4] = {blend ? 255 : 0, 255, 0, 255};
    memcpy(b->want, w, sizeof w);
  }
  for (int blend = 0; blend < 2; blend++) {
    bcase *b = &c[n++];
    memset(b, 0, sizeof *b);
    tpipe p = color_pipe();
    p.vs = VS_INST;
    p.msl = MSL_INST;
    p.msl_vs = "vs_inst";
    p.hlsl = HLSL_INST;
    p.hlsl_vs = "vs_inst";
    p.stride = 8;
    p.n_attrs = 3;
    p.attr[0][0] = 0, p.attr[0][1] = PION_GPU_VF_FLOAT32X2, p.attr[0][2] = 0, p.attr[0][3] = 0;
    p.attr[1][0] = 1, p.attr[1][1] = PION_GPU_VF_FLOAT32X2, p.attr[1][2] = 0, p.attr[1][3] = 1;
    p.attr[2][0] = 2, p.attr[2][1] = PION_GPU_VF_FLOAT32X4, p.attr[2][2] = 8, p.attr[2][3] = 1;
    p.ext = 1;
    p.n_streams = 2;
    p.stream_stride[0] = 8, p.stream_step[0] = PION_GPU_STEP_VERTEX;
    p.stream_stride[1] = 24, p.stream_step[1] = PION_GPU_STEP_INSTANCE;
    if (blend) {
      p.blend = 1, p.src_rgb = p.dst_rgb = p.src_a = p.dst_a = PION_GPU_BLEND_ONE;
    }
    b->p = p;
    b->inst = 1;
    int w[4] = {blend ? 255 : 0, 255, 0, 255}; /* instance 1 is green */
    memcpy(b->want, w, sizeof w);
  }
  return n;
}

/* Draws case `c` with `pipe` over a red clear and checks its probe pixel. */
static int draw_case(int64_t dev, const bcase *c, int64_t pipe, const int64_t *rts, int64_t vq, int64_t vg,
                     int64_t vi) {
  tpass ps = full_pass(W, H);
  ps.has_cc = 1, ps.cc[0] = 1, ps.cc[3] = 1;
  ps.has_cd = 1, ps.cd = 1;
  tdraw d;
  memset(&d, 0, sizeof d);
  d.pipe = pipe, d.vb = vq, d.count = 6;
  int x = 8, y = 8;
  if (c->inst) {
    ps.ext = 1;
    d.vb = vg, d.inst = 4, d.n_vb = 2, d.vbx[1] = vi;
    x = 11, y = 4;
  }
  int64_t rt = rts[c->target];
  char *err = NULL;
  int rc = run_pass(dev, rt, &ps, &d, 1, &err);
  if (rc != PION_GPU_OK) {
    fprintf(stderr, "  batch draw: %d %s\n", rc, err ? err : "");
    pion_gpu_free(err);
    return 0;
  }
  unsigned char *px = read_rt(dev, rt, W, H);
  int ok = px_near(px, W, x, y, c->want[0], c->want[1], c->want[2], c->want[3], 1);
  free(px);
  return ok;
}

static void test_batch_pipelines(void) {
  char *err = NULL;
  int64_t dev = pion_gpu_device_new(&err);
  CHECK(dev > 0);
  int64_t rts[3] = {pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err),
                    pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 1, 1, &err),
                    pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 4, &err)};
  float q[6 * 7];
  quad(q, -1, -1, 1, 1, 0, GREEN);
  int64_t vq = vbuf(dev, q, 6 * 7);
  const float geo[12] = {-0.4f, -0.4f, 0.4f, -0.4f, 0.4f, 0.4f, -0.4f, -0.4f, 0.4f, 0.4f, -0.4f, 0.4f};
  const float inst[4 * 6] = {-0.5f, 0.5f, 1, 0, 0, 1, 0.5f, 0.5f, 0, 1, 0, 1,
                             -0.5f, -0.5f, 0, 0, 1, 1, 0.5f, -0.5f, 1, 1, 1, 1};
  int64_t vg = vbuf(dev, geo, 12), vi = vbuf(dev, inst, 24);
  CHECK(rts[0] > 0 && rts[1] > 0 && rts[2] > 0 && vq > 0 && vg > 0 && vi > 0);
  int32_t failed = 0;
  int64_t out[32];
  /* Empty batch on a live device. */
  CHECK_EQ(make_pipes(dev, NULL, 0, out, &failed, &err), 0);
  CHECK_EQ(failed, -1);
  /* One. */
  tpipe one = color_pipe();
  CHECK_EQ(make_pipes(dev, &one, 1, out, &failed, &err), 1);
  CHECK(out[0] > 0);
  bcase c1;
  memset(&c1, 0, sizeof c1);
  c1.p = one;
  int g4[4] = {0, 255, 0, 255};
  memcpy(c1.want, g4, sizeof g4);
  CHECK(draw_case(dev, &c1, out[0], rts, vq, vg, vi));
  /* begin / status / idle: the native backends are done when a call returns. */
  CHECK_EQ(pion_gpu_pipeline_status(dev, out[0], &err), 1);
  CHECK_EQ(pion_gpu_device_idle(dev, &err), 1);
  pion_gpu_pipeline_destroy(dev, out[0]);
  CHECK_EQ(pion_gpu_pipeline_status(dev, out[0], &err), PION_GPU_E_INVALID_HANDLE);
  CHECK_EQ(pion_gpu_pipeline_status(dev, rts[0], &err), PION_GPU_E_INVALID_HANDLE);
  CHECK_EQ(pion_gpu_device_idle(rts[0], &err), PION_GPU_E_INVALID_HANDLE);
  CHECK_EQ(pion_gpu_pipelines_begin(dev, NULL, 0, out, 4, &failed, NULL), PION_GPU_E_INVALID_ARGUMENT);
  /* 16 variants over two sources (repeated sources compile once on Metal). */
  bcase cs[16];
  int n = batch_cases(cs);
  CHECK_EQ(n, 16);
  tpipe ps[16];
  for (int i = 0; i < n; i++) {
    ps[i] = cs[i].p;
  }
#ifdef PG_MSL_HOOKS
  long long c0 = pion_gpu_test_msl_compiles();
#endif
  int rc = make_pipes(dev, ps, n, out, &failed, &err);
  CHECK_EQ(rc, n);
  if (err) {
    fprintf(stderr, "batch: %s\n", err);
    drop_err(&err);
  }
#ifdef PG_MSL_HOOKS
  /* MSL_COLOR was compiled (and cached) by the single pipeline above: only MSL_INST is new. */
  CHECK_EQ(pion_gpu_test_msl_compiles() - c0, 1);
#endif
  for (int i = 0; rc == n && i < n; i++) {
    CHECK(out[i] > 0);
    for (int j = 0; j < i; j++) {
      CHECK(out[i] != out[j]);
    }
    int ok = draw_case(dev, &cs[i], out[i], rts, vq, vg, vi);
    CHECK(ok);
    if (!ok) {
      fprintf(stderr, "  batch case %d\n", i);
    }
  }
  /* The same pipelines one by one agree with the batch. */
  for (int i = 0; i < n; i += 5) {
    int64_t s = make_pipe(dev, &ps[i], &err);
    CHECK(s > 0);
    CHECK(draw_case(dev, &cs[i], s, rts, vq, vg, vi));
    pion_gpu_pipeline_destroy(dev, s);
  }
  for (int i = 0; rc == n && i < n; i++) {
    pion_gpu_pipeline_destroy(dev, out[i]);
  }

  /* All or nothing. The slot freed last is the next one handed out, so a failed batch that
   * consumed (or leaked) no slot leaves it on top. */
  int64_t probe = make_pipe(dev, &one, &err);
  CHECK(probe > 0);
  pion_gpu_pipeline_destroy(dev, probe);
  struct {
    int at, kind; /* 0: bad descriptor, 1: shader syntax error, 2: missing MSL entry point */
    int status;
  } fails[] = {
      {8, 0, PION_GPU_E_INVALID_ARGUMENT},
      {0, 1, PION_GPU_E_SHADER_COMPILE},
      {8, 1, PION_GPU_E_SHADER_COMPILE},
      {15, 1, PION_GPU_E_SHADER_COMPILE},
      {5, 2, PION_GPU_E_SHADER_COMPILE},
  };
  const int has_entry = !strcmp(pion_gpu_backend_name(), "metal") || !strcmp(pion_gpu_backend_name(), "d3d11");
  for (size_t f = 0; f < sizeof fails / sizeof fails[0]; f++) {
    if (fails[f].kind == 2 && !has_entry) {
      continue; /* GLES reads no entry point name */
    }
    tpipe bad[16];
    memcpy(bad, ps, sizeof bad);
    tpipe *b = &bad[fails[f].at];
    if (fails[f].kind == 0) {
      b->stride = 6; /* not a multiple of 4 */
    } else if (fails[f].kind == 1) {
      b->fs = "#version 300 es\nprecision highp float;\nout vec4 o;\nvoid main() { o = vec4(1.0) }\n";
      b->msl = "#include <metal_stdlib>\nusing namespace metal;\nvertex float4 vs_color( {\n";
      b->hlsl = "float4 vs_color( {\n";
    } else {
      b->msl_vs = "no_such_entry";
      b->hlsl_vs = "no_such_entry";
    }
    for (int i = 0; i < 16; i++) {
      out[i] = 0x7777;
    }
    failed = -9;
    rc = make_pipes(dev, bad, 16, out, &failed, &err);
    CHECK_EQ(rc, fails[f].status);
    CHECK_EQ(failed, fails[f].at);
    for (int i = 0; i < 16; i++) {
      CHECK_EQ(out[i], 0x7777); /* nothing written on failure */
    }
    char head[32];
    snprintf(head, sizeof head, "pipeline %d: ", fails[f].at);
    int named = err != NULL && !strncmp(err, head, strlen(head)) && strlen(err) > strlen(head);
    CHECK(named);
    if (!named) {
      fprintf(stderr, "  batch failure %zu: %s\n", f, err ? err : "(none)");
    }
    drop_err(&err);
    int64_t again = make_pipe(dev, &one, &err);
    CHECK_EQ(again & 0xFFFF, probe & 0xFFFF);
    pion_gpu_pipeline_destroy(dev, again);
  }
  /* The device still works for batches after the failures. */
  CHECK_EQ(make_pipes(dev, ps, n, out, &failed, &err), n);
  CHECK(draw_case(dev, &cs[4], out[4], rts, vq, vg, vi));

#ifdef PG_MSL_HOOKS
  /* Bounded cache: with room for 4 libraries, 10 distinct sources evict the oldest; pipelines
   * keep working after their library left the cache, and an evicted source compiles again. */
  pion_gpu_test_set_lib_cache_max(4);
  int64_t dev2 = pion_gpu_device_new(&err);
  int64_t rt2 = pion_gpu_rt_new(dev2, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  int64_t vq2 = vbuf(dev2, q, 6 * 7);
  CHECK(dev2 > 0 && rt2 > 0 && vq2 > 0);
  char *msl[10], *fs[10];
  tpipe sp[10];
  for (int i = 0; i < 10; i++) {
    msl[i] = salted_msl(1000 + i);
    fs[i] = salted_fs(1000 + i);
    sp[i] = color_pipe();
    sp[i].msl = msl[i];
    sp[i].fs = fs[i];
  }
  long long k0 = pion_gpu_test_msl_compiles();
  int64_t first = make_pipe(dev2, &sp[0], &err);
  int64_t rest[9];
  CHECK_EQ(make_pipes(dev2, sp + 1, 9, rest, &failed, &err), 9);
  CHECK_EQ(pion_gpu_test_msl_compiles() - k0, 10);
  int64_t rt2s[3] = {rt2, rt2, rt2};
  bcase g;
  memset(&g, 0, sizeof g);
  memcpy(g.want, g4, sizeof g4);
  CHECK(draw_case(dev2, &g, first, rt2s, vq2, 0, 0));
  k0 = pion_gpu_test_msl_compiles();
  int64_t again0 = make_pipe(dev2, &sp[0], &err); /* evicted: compiles again */
  int64_t again9 = make_pipe(dev2, &sp[9], &err); /* most recent: cached */
  CHECK(again0 > 0 && again9 > 0);
  CHECK_EQ(pion_gpu_test_msl_compiles() - k0, 1);
  CHECK(draw_case(dev2, &g, again0, rt2s, vq2, 0, 0));
  pion_gpu_device_close(dev2);
  pion_gpu_test_set_lib_cache_max(0);
  for (int i = 0; i < 10; i++) {
    free(msl[i]);
    free(fs[i]);
  }
#endif
  CHECK(err == NULL);
  pion_gpu_device_close(dev); /* frees the last batch with the device */
  CHECK_EQ(pion_gpu_rt_size(dev, rts[0], NULL), PION_GPU_E_INVALID_HANDLE);
}

/* Several threads create batches (some with a broken shader) on one device while it is closed
 * under them: every call succeeds whole, fails whole, or reports the dead device. */
typedef struct batch_race {
  int64_t dev;
  int id, ok;
  atomic_int *done;
} batch_race;

static void *batch_worker(void *arg) {
  batch_race *c = (batch_race *)arg;
  tpipe ps[4] = {color_pipe(), color_pipe(), color_pipe(), color_pipe()};
  ps[1].blend = 1;
  ps[2].cull = PION_GPU_CULL_BACK;
  for (int it = 0; it < 6; it++) {
    tpipe bad[4];
    memcpy(bad, ps, sizeof bad);
    const int broken = (it + c->id) % 3 == 0;
    if (broken) {
      bad[3].fs = "#version 300 es\nvoid main() { syntax error }\n";
      bad[3].msl = "#include <metal_stdlib>\nsyntax error\n";
      bad[3].hlsl = "syntax error\n";
    }
    int64_t out[4];
    int32_t failed = 0;
    char *err = NULL;
    int rc = pion_gpu_pipelines_new(c->dev, NULL, 0, out, 4, &failed, NULL); /* refused frame */
    if (rc != PION_GPU_E_INVALID_ARGUMENT) {
      c->ok = 0;
    }
    rc = make_pipes(c->dev, bad, 4, out, &failed, &err);
    pion_gpu_free(err);
    if (rc == PION_GPU_E_INVALID_HANDLE) {
      break;
    }
    if (broken ? (rc != PION_GPU_E_SHADER_COMPILE || failed != 3) : rc != 4) {
      c->ok = 0;
    }
    if (rc == 4) {
      for (int i = 0; i < 4; i += 2) {
        pion_gpu_pipeline_destroy(c->dev, out[i]); /* the rest die with the device */
      }
    }
    if (it == 1) {
      atomic_fetch_add(c->done, 1);
    }
  }
  return NULL;
}

static void test_batch_race(void) {
  int64_t dev = pion_gpu_device_new(NULL);
  CHECK(dev > 0);
  enum { N = 3 };
  atomic_int done;
  atomic_init(&done, 0);
  t_thread th[N];
  batch_race ctx[N];
  for (int i = 0; i < N; i++) {
    ctx[i] = (batch_race){dev, i, 1, &done};
    t_create(&th[i], batch_worker, &ctx[i]);
  }
  while (atomic_load(&done) < N) {
    t_yield();
  }
  pion_gpu_device_close(dev);
  for (int i = 0; i < N; i++) {
    t_join(th[i]);
    CHECK(ctx[i].ok);
  }
  int64_t out[1];
  tpipe one = color_pipe();
  CHECK_EQ(make_pipes(dev, &one, 1, out, NULL, NULL), PION_GPU_E_INVALID_HANDLE);
}

/* Uniform buffer partial updates (via CPU shadow on D3D11) and 64 KiB cap on D3D11. */
static void test_uniform_updates_and_cap(int64_t dev, const char *backend) {
  char *err = NULL;
  int64_t rt = pion_gpu_rt_new(dev, 4, 4, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  int64_t pipe = make_pipe(dev, (tpipe[]){tex_pipe()}, &err);
  int64_t vb = uv_quad(dev);
  const unsigned char white[4] = {255, 255, 255, 255};
  int64_t tex = pion_gpu_texture_new(dev, 1, 1, PION_GPU_FMT_RGBA8_UNORM, 0, white, 4, &err);
  int64_t samp = pion_gpu_sampler_new(dev, 0, 0, PION_GPU_FILTER_NEAREST, PION_GPU_FILTER_NEAREST, 0, &err);
  int64_t ub = ubo(dev, 1, 1, 1, 1, 0);
  CHECK(rt > 0 && pipe > 0 && vb > 0 && tex > 0 && samp > 0 && ub > 0);
  /* Partial update at offset 4 (green channel) from a stack buffer mutated right after. */
  float g = 0.25f;
  CHECK_EQ(pion_gpu_buffer_update(dev, ub, 4, &g, 4, &err), PION_GPU_OK);
  g = 0.0f;
  CHECK_EQ(tex_pass(dev, rt, 4, 4, pipe, vb, ub, tex, samp, &err), PION_GPU_OK);
  unsigned char *px = read_rt(dev, rt, 4, 4);
  CHECK(px_near(px, 4, 2, 2, 255, 64, 255, 255, 1));
  free(px);
  if (!strcmp(backend, "d3d11")) {
    unsigned char *big = (unsigned char *)calloc(1, 65537);
    CHECK(big != NULL);
    if (big) {
      CHECK_EQ(pion_gpu_buffer_new(dev, PION_GPU_BUF_UNIFORM, big, 65537, &err),
               PION_GPU_E_UNSUPPORTED);
      CHECK(err != NULL && strlen(err) > 0);
      drop_err(&err);
      int64_t max_u = pion_gpu_buffer_new(dev, PION_GPU_BUF_UNIFORM, big, 65536, &err);
      CHECK(max_u > 0);
      pion_gpu_buffer_destroy(dev, max_u);
      free(big);
    }
  }
  pion_gpu_buffer_destroy(dev, ub);
  pion_gpu_sampler_destroy(dev, samp);
  pion_gpu_texture_destroy(dev, tex);
  pion_gpu_buffer_destroy(dev, vb);
  pion_gpu_pipeline_destroy(dev, pipe);
  pion_gpu_rt_destroy(dev, rt);
}

static void test_host_caps_and_unsupported(int64_t dev, const char *backend) {
  char *err = NULL;
  pion_gpu_host_caps caps;
  memset(&caps, 0, sizeof caps);
  caps.struct_size = PION_GPU_HOST_CAPS_V1_SIZE;
  CHECK_EQ(pion_gpu_device_caps(dev, &caps, &err), PION_GPU_OK);
  CHECK(caps.max_texture_dim >= 4096);
  CHECK_EQ(caps.bgra8_targets, 0);
  int dummy = 0;
  pion_gpu_host_texture ht = {(uint32_t)sizeof ht, &dummy, 4, 4, PION_GPU_FMT_RGBA8_UNORM, 1};
  CHECK_EQ(pion_gpu_texture_wrap(dev, &ht, &err), PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  CHECK_EQ(pion_gpu_rt_wrap(dev, &ht, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  if (!strcmp(backend, "gles3")) {
    pion_gpu_host_device hd = {(uint32_t)sizeof hd, PION_GPU_HOST_D3D11, &dummy, &dummy};
    CHECK_EQ(pion_gpu_device_adopt(&hd, &err), PION_GPU_E_UNSUPPORTED);
    CHECK(err != NULL && strlen(err) > 0);
    drop_err(&err);
  } else if (!strcmp(backend, "d3d11")) {
    pion_gpu_host_device hd = {(uint32_t)sizeof hd, PION_GPU_HOST_METAL, &dummy, NULL};
    CHECK_EQ(pion_gpu_device_adopt(&hd, &err), PION_GPU_E_UNSUPPORTED);
    CHECK(err != NULL && strlen(err) > 0);
    drop_err(&err);
  }
}

/* Cross-backend cbuffer 4x4 matrix packing check: uploads one column-major translation matrix
 * (+0.5, +0.5 in NDC) and asserts GLSL `M * v`, MSL `M * v` and HLSL `mul(M, v)` land at the
 * same top-right quadrant (guards against row-major packing, `mul(v, M)`, or transposed upload). */
static void test_uniform_matrix_layout(int64_t dev) {
  static const char *vs_glsl =
      "#version 300 es\n"
      "layout(location = 0) in vec2 a_pos;\n"
      "layout(std140) uniform UMat { mat4 u_mvp; };\n"
      "void main() { gl_Position = u_mvp * vec4(a_pos, 0.0, 1.0); }\n";
  static const char *fs_glsl =
      "#version 300 es\n"
      "precision highp float;\n"
      "out vec4 o;\n"
      "void main() { o = vec4(0.0, 1.0, 0.0, 1.0); }\n";
  static const char *msl =
      "#include <metal_stdlib>\n"
      "using namespace metal;\n"
      "struct VIn { float2 pos [[attribute(0)]]; };\n"
      "struct UMat { float4x4 mvp; };\n"
      "vertex float4 vs_mat(VIn in [[stage_in]], constant UMat &u [[buffer(0)]]) {\n"
      "  return u.mvp * float4(in.pos, 0.0, 1.0);\n"
      "}\n"
      "fragment float4 fs_mat() { return float4(0.0, 1.0, 0.0, 1.0); }\n";
  static const char *hlsl =
      "cbuffer UMat : register(b0) { float4x4 u_mvp; };\n"
      "struct VIn { float2 pos : ATTR0; };\n"
      "float4 vs_mat(VIn v) : SV_Position { return mul(u_mvp, float4(v.pos, 0.0, 1.0)); }\n"
      "float4 fs_mat() : SV_Target { return float4(0.0, 1.0, 0.0, 1.0); }\n";
  char *err = NULL;
  tpipe p;
  memset(&p, 0, sizeof p);
  p.vs = vs_glsl, p.fs = fs_glsl, p.msl = msl, p.msl_vs = "vs_mat", p.msl_fs = "fs_mat";
  p.hlsl = hlsl, p.hlsl_vs = "vs_mat", p.hlsl_fs = "fs_mat";
  p.n_ub = 1, p.ub_slot[0] = 0, p.ub_name[0] = "UMat";
  p.stride = 8, p.n_attrs = 1;
  p.attr[0][0] = 0, p.attr[0][1] = PION_GPU_VF_FLOAT32X2, p.attr[0][2] = 0;
  p.color_format = PION_GPU_FMT_RGBA8_UNORM, p.samples = 1, p.topology = PION_GPU_TOPO_TRIANGLES;
  p.cull = PION_GPU_CULL_NONE, p.front = PION_GPU_FRONT_CCW;
  int64_t pipe = make_pipe(dev, &p, &err);
  CHECK(pipe > 0);
  int64_t rt = pion_gpu_rt_new(dev, 16, 16, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  CHECK(rt > 0);
  /* Centered quad [-0.25, +0.25]^2; translated by (+0.5, +0.5) -> [0.25, 0.75]^2 (top-right). */
  const float verts[12] = {-0.25f, -0.25f, 0.25f, -0.25f, 0.25f, 0.25f,
                           -0.25f, -0.25f, 0.25f, 0.25f,  -0.25f, 0.25f};
  int64_t vb = vbuf(dev, verts, 12);
  /* Column-major 4x4 translation matrix: column 3 = (0.5, 0.5, 0, 1). */
  const float mat[16] = {
      1.0f, 0.0f, 0.0f, 0.0f,
      0.0f, 1.0f, 0.0f, 0.0f,
      0.0f, 0.0f, 1.0f, 0.0f,
      0.5f, 0.5f, 0.0f, 1.0f,
  };
  int64_t ub = pion_gpu_buffer_new(dev, PION_GPU_BUF_UNIFORM, mat, sizeof mat, &err);
  CHECK(vb > 0 && ub > 0);
  tpass ps = full_pass(16, 16);
  ps.has_cc = 1, ps.cc[3] = 1.0f;
  tdraw d;
  memset(&d, 0, sizeof d);
  d.pipe = pipe, d.vb = vb, d.count = 6;
  d.n_u = 1, d.u_slot[0] = 0, d.u_buf[0] = ub;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
  unsigned char *px = read_rt(dev, rt, 16, 16);
  /* Top-right pixel (12, 4) is green; center (8, 8) and bottom-left (4, 12) remain black. */
  CHECK(px_near(px, 16, 12, 4, 0, 255, 0, 255, 0));
  CHECK(px_near(px, 16, 8, 8, 0, 0, 0, 255, 0));
  CHECK(px_near(px, 16, 4, 12, 0, 0, 0, 255, 0));
  free(px);
  pion_gpu_buffer_destroy(dev, ub);
  pion_gpu_buffer_destroy(dev, vb);
  pion_gpu_pipeline_destroy(dev, pipe);
  pion_gpu_rt_destroy(dev, rt);
}

#if defined(PION_GPU_TESTING) && defined(_WIN32)
int pion_gpu_test_d3d11_bound_objects(int64_t dev);
int pion_gpu_test_d3d11_bind_stale(int64_t dev, int64_t buf);
int pion_gpu_test_d3d11_adapter_info(int64_t dev, char *buf, size_t cap);
#endif

/* D3D11-specific validation: cbuffer slot > 13 refused, undeclared b/t/s registers refused,
 * unsupported resource types (tbuffer) refused, VS non-SV input with n_attrs == 0 refused,
 * and pass-end ClearState drops COM buffer references on the immediate context. */
static void test_d3d11_validation_and_clear_state(int64_t dev, const char *backend) {
  if (strcmp(backend, "d3d11") != 0) {
    return;
  }
  char *err = NULL;
#if defined(PION_GPU_TESTING) && defined(_WIN32)
  {
    const char *max_fl = getenv("PION_GPU_D3D11_MAX_FL");
    if (max_fl && !strcmp(max_fl, "10_0")) {
      pion_gpu_host_caps caps;
      memset(&caps, 0, sizeof caps);
      caps.struct_size = PION_GPU_HOST_CAPS_V1_SIZE;
      CHECK_EQ(pion_gpu_device_caps(dev, &caps, &err), PION_GPU_OK);
      CHECK_EQ(caps.depth_resolve_4x, 0);
    }
  }
#endif
  /* 1. Uniform slot 14 is outside D3D11's 14 constant buffer slots (b0..b13). */
  {
    tpipe p = color_pipe();
    p.n_ub = 1, p.ub_slot[0] = 14, p.ub_name[0] = "UBig";
    CHECK_EQ(make_pipe(dev, &p, &err), PION_GPU_E_UNSUPPORTED);
    CHECK(err != NULL && strstr(err, "b0..b13") != NULL);
    drop_err(&err);
  }
  /* 2. Undeclared register(b1), register(t1), register(s1) are refused with InvalidArgument. */
  {
    tpipe p = color_pipe();
    p.hlsl =
        "cbuffer Extra : register(b1) { float4 tint; };\n"
        "struct VIn { float3 p : ATTR0; float4 c : ATTR1; };\n"
        "struct VOut { float4 p : SV_Position; float4 c : COLOR0; };\n"
        "VOut vs_color(VIn v) { VOut o; o.p = float4(v.p, 1.0); o.c = v.c * tint; return o; }\n"
        "float4 fs_color(VOut v) : SV_Target { return v.c; }\n";
    CHECK_EQ(make_pipe(dev, &p, &err), PION_GPU_E_INVALID_ARGUMENT);
    CHECK(err != NULL && strstr(err, "b1") != NULL && strstr(err, "Extra") != NULL);
    drop_err(&err);
  }
  {
    tpipe p = color_pipe();
    p.n_tb = 1, p.tb_tex[0] = 0, p.tb_samp[0] = 0, p.tb_name[0] = "u_tex";
    p.hlsl =
        "Texture2D u_tex : register(t1);\n"
        "SamplerState u_s : register(s0);\n"
        "struct VIn { float3 p : ATTR0; float4 c : ATTR1; };\n"
        "struct VOut { float4 p : SV_Position; };\n"
        "VOut vs_color(VIn v) { VOut o; o.p = float4(v.p, 1.0); return o; }\n"
        "float4 fs_color(VOut v) : SV_Target { return u_tex.Sample(u_s, float2(0.5, 0.5)); }\n";
    CHECK_EQ(make_pipe(dev, &p, &err), PION_GPU_E_INVALID_ARGUMENT);
    CHECK(err != NULL && strstr(err, "t1") != NULL);
    drop_err(&err);
  }
  {
    tpipe p = color_pipe();
    p.n_tb = 1, p.tb_tex[0] = 0, p.tb_samp[0] = 0, p.tb_name[0] = "u_tex";
    p.hlsl =
        "Texture2D u_tex : register(t0);\n"
        "SamplerState u_s : register(s1);\n"
        "struct VIn { float3 p : ATTR0; float4 c : ATTR1; };\n"
        "struct VOut { float4 p : SV_Position; };\n"
        "VOut vs_color(VIn v) { VOut o; o.p = float4(v.p, 1.0); return o; }\n"
        "float4 fs_color(VOut v) : SV_Target { return u_tex.Sample(u_s, float2(0.5, 0.5)); }\n";
    CHECK_EQ(make_pipe(dev, &p, &err), PION_GPU_E_INVALID_ARGUMENT);
    CHECK(err != NULL && strstr(err, "s1") != NULL);
    drop_err(&err);
  }
  /* 2b. Unsupported shader resource type (tbuffer) is refused fail-closed with Unsupported. */
  {
    tpipe p = color_pipe();
    p.n_tb = 1, p.tb_tex[0] = 0, p.tb_samp[0] = 0, p.tb_name[0] = "T";
    p.hlsl =
        "tbuffer T : register(t0) { float4 x; };\n"
        "struct VIn { float3 p : ATTR0; float4 c : ATTR1; };\n"
        "struct VOut { float4 p : SV_Position; float4 c : COLOR0; };\n"
        "VOut vs_color(VIn v) { VOut o; o.p = float4(v.p, 1.0); o.c = v.c * x; return o; }\n"
        "float4 fs_color(VOut v) : SV_Target { return v.c; }\n";
    CHECK_EQ(make_pipe(dev, &p, &err), PION_GPU_E_UNSUPPORTED);
    CHECK(err != NULL && strstr(err, "'T'") != NULL && strstr(err, "type 1") != NULL);
    drop_err(&err);
  }
  /* 3. n_attrs == 0 with a VS declaring a non-SV input (ATTR0) is refused. */
  {
    tpipe p = color_pipe();
    p.n_attrs = 0;
    CHECK_EQ(make_pipe(dev, &p, &err), PION_GPU_E_PIPELINE_LINK);
    CHECK(err != NULL && strstr(err, "ATTR0") != NULL);
    drop_err(&err);
  }
  /* 4. Pass-end ClearState: draw with a uniform buffer, destroy it, then run a pass without b0. */
  {
    int64_t rt = pion_gpu_rt_new(dev, 8, 8, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
    int64_t tp = make_pipe(dev, (tpipe[]){tex_pipe()}, &err);
    int64_t cp = make_pipe(dev, (tpipe[]){color_pipe()}, &err);
    unsigned char white_px[4] = {255, 255, 255, 255};
    int64_t tex = pion_gpu_texture_new(dev, 1, 1, PION_GPU_FMT_RGBA8_UNORM, 0, white_px, 4, &err);
    int64_t samp = pion_gpu_sampler_new(dev, PION_GPU_ADDR_CLAMP, PION_GPU_ADDR_CLAMP,
                                        PION_GPU_FILTER_NEAREST, PION_GPU_FILTER_NEAREST, 0, &err);
    int64_t ub = ubo(dev, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f);
    int64_t ub_stale = ubo(dev, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f);
    int64_t tvb = uv_span_quad(dev, 0.0f, 1.0f);
    float cv[6 * 7];
    const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    quad(cv, -1.0f, -1.0f, 1.0f, 1.0f, 0.0f, blue);
    int64_t cvb = vbuf(dev, cv, 6 * 7);
    CHECK(rt > 0 && tp > 0 && cp > 0 && tex > 0 && samp > 0 && ub > 0 && ub_stale > 0 &&
          tvb > 0 && cvb > 0);
#if defined(PION_GPU_TESTING) && defined(_WIN32)
    /* Control probe: binding a stale cbuffer at slot 13 is visible before the pass, and
     * tex_pass (which only touches slot 0) clears it via ClearState() at pass end. */
    CHECK_EQ(pion_gpu_test_d3d11_bind_stale(dev, ub_stale), PION_GPU_OK);
    CHECK(pion_gpu_test_d3d11_bound_objects(dev) >= 1);
#endif
    CHECK_EQ(tex_pass(dev, rt, 8, 8, tp, tvb, ub, tex, samp, &err), PION_GPU_OK);
#if defined(PION_GPU_TESTING) && defined(_WIN32)
    CHECK_EQ(pion_gpu_test_d3d11_bound_objects(dev), 0);
#endif
    pion_gpu_buffer_destroy(dev, ub_stale);
    pion_gpu_buffer_destroy(dev, ub);
    tpass ps = full_pass(8, 8);
    ps.has_cc = 1, ps.cc[3] = 1.0f;
    tdraw d;
    memset(&d, 0, sizeof d);
    d.pipe = cp, d.vb = cvb, d.count = 6;
    CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
    unsigned char *px = read_rt(dev, rt, 8, 8);
    CHECK(px_near(px, 8, 4, 4, 0, 0, 255, 255, 0));
    free(px);
#if defined(PION_GPU_TESTING) && defined(_WIN32)
    CHECK_EQ(pion_gpu_test_d3d11_bound_objects(dev), 0);
    /* Internal paths (4x color resolve, 4x depth resolve when supported, generate_mipmaps)
     * must also leave 0 bound objects on the immediate context. */
    {
      int64_t rt4c = pion_gpu_rt_new(dev, 8, 8, PION_GPU_FMT_RGBA8_UNORM, 0, 4, &err);
      tpipe p4c = color_pipe();
      p4c.samples = 4;
      int64_t cp4c = make_pipe(dev, &p4c, &err);
      CHECK(rt4c > 0 && cp4c > 0);
      tdraw d4;
      memset(&d4, 0, sizeof d4);
      d4.pipe = cp4c, d4.vb = cvb, d4.count = 6;
      CHECK_EQ(run_pass(dev, rt4c, &ps, &d4, 1, &err), PION_GPU_OK);
      CHECK_EQ(pion_gpu_test_d3d11_bound_objects(dev), 0);
      pion_gpu_pipeline_destroy(dev, cp4c);
      pion_gpu_rt_destroy(dev, rt4c);

      pion_gpu_host_caps caps;
      memset(&caps, 0, sizeof caps);
      caps.struct_size = PION_GPU_HOST_CAPS_V1_SIZE;
      CHECK_EQ(pion_gpu_device_caps(dev, &caps, &err), PION_GPU_OK);
      if (caps.depth_resolve_4x) {
        int64_t rt4d = pion_gpu_rt_new_ex(dev, 8, 8, PION_GPU_FMT_RGBA8_UNORM,
                                          PION_GPU_FMT_DEPTH24_STENCIL8, 4, 0, &err);
        tpipe p4d = color_pipe();
        p4d.samples = 4, p4d.has_depth = 1, p4d.depth_test = 1, p4d.depth_write = 1;
        int64_t cp4d = make_pipe(dev, &p4d, &err);
        CHECK(rt4d > 0 && cp4d > 0);
        memset(&d4, 0, sizeof d4);
        d4.pipe = cp4d, d4.vb = cvb, d4.count = 6;
        tpass psd = full_pass(8, 8);
        psd.has_cc = 1, psd.cc[3] = 1.0f, psd.has_cd = 1, psd.cd = 1.0f;
        CHECK_EQ(run_pass(dev, rt4d, &psd, &d4, 1, &err), PION_GPU_OK);
        CHECK_EQ(pion_gpu_test_d3d11_bound_objects(dev), 0);
        pion_gpu_pipeline_destroy(dev, cp4d);
        pion_gpu_rt_destroy(dev, rt4d);
      }

      unsigned char mip_px[4 * 4 * 4];
      memset(mip_px, 128, sizeof mip_px);
      int64_t tmip =
          pion_gpu_texture_new(dev, 4, 4, PION_GPU_FMT_RGBA8_UNORM, 1, mip_px, sizeof mip_px, &err);
      CHECK(tmip > 0);
      CHECK_EQ(pion_gpu_texture_generate_mipmaps(dev, tmip, &err), PION_GPU_OK);
      CHECK_EQ(pion_gpu_test_d3d11_bound_objects(dev), 0);
      pion_gpu_texture_destroy(dev, tmip);
    }
#endif
    pion_gpu_buffer_destroy(dev, cvb);
    pion_gpu_buffer_destroy(dev, tvb);
    pion_gpu_sampler_destroy(dev, samp);
    pion_gpu_texture_destroy(dev, tex);
    pion_gpu_pipeline_destroy(dev, cp);
    pion_gpu_pipeline_destroy(dev, tp);
    pion_gpu_rt_destroy(dev, rt);
  }
}

#if defined(__SANITIZE_THREAD__)
#define PG_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define PG_TSAN 1
#endif
#endif

#if defined(_WIN32) || defined(__APPLE__)
static void b64_encode_test(const unsigned char *in, size_t n, char *out) {
  static const char T[65] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t i = 0, o = 0;
  while (i + 3 <= n) {
    unsigned v = ((unsigned)in[i] << 16) | ((unsigned)in[i + 1] << 8) | (unsigned)in[i + 2];
    out[o++] = T[(v >> 18) & 63];
    out[o++] = T[(v >> 12) & 63];
    out[o++] = T[(v >> 6) & 63];
    out[o++] = T[v & 63];
    i += 3;
  }
  if (i < n) {
    unsigned v = (unsigned)in[i] << 16;
    if (i + 1 < n) {
      v |= (unsigned)in[i + 1] << 8;
    }
    out[o++] = T[(v >> 18) & 63];
    out[o++] = T[(v >> 12) & 63];
    out[o++] = (i + 1 < n) ? T[(v >> 6) & 63] : '=';
    out[o++] = '=';
  }
  out[o] = '\0';
}
#endif

#if defined(_WIN32)

typedef struct t_d3d_blob_vtbl {
  HRESULT(STDMETHODCALLTYPE *QueryInterface)(void *, const void *, void **);
  ULONG(STDMETHODCALLTYPE *AddRef)(void *);
  ULONG(STDMETHODCALLTYPE *Release)(void *);
  void *(STDMETHODCALLTYPE *GetBufferPointer)(void *);
  SIZE_T(STDMETHODCALLTYPE *GetBufferSize)(void *);
} t_d3d_blob_vtbl;
typedef struct t_d3d_blob {
  const t_d3d_blob_vtbl *lpVtbl;
} t_d3d_blob;
typedef HRESULT(WINAPI *t_d3d_compile_fn)(const void *, SIZE_T, const char *, const void *, void *,
                                          const char *, const char *, UINT, UINT, t_d3d_blob **,
                                          t_d3d_blob **);

static void test_d3d11_precompiled_dxbc(int64_t dev, const char *backend) {
  if (strcmp(backend, "d3d11") != 0) {
    return;
  }
  HMODULE mod = LoadLibraryA("d3dcompiler_47.dll");
  CHECK(mod != NULL);
  if (!mod) {
    return;
  }
  t_d3d_compile_fn comp = NULL;
  FARPROC fp = GetProcAddress(mod, "D3DCompile");
  if (fp) {
    memcpy(&comp, &fp, sizeof comp);
  }
  CHECK(comp != NULL);
  if (!comp) {
    FreeLibrary(mod);
    return;
  }
  t_d3d_blob *vsb = NULL, *psb = NULL, *eb = NULL;
  UINT flags = (1u << 4) | (1u << 11) | (1u << 14); /* PACK_COLUMN_MAJOR | STRICTNESS | OPT_L1 */
  HRESULT hr1 = comp(HLSL_COLOR, strlen(HLSL_COLOR), NULL, NULL, NULL, "vs_color", "vs_4_0", flags,
                     0, &vsb, &eb);
  if (eb) {
    eb->lpVtbl->Release(eb);
    eb = NULL;
  }
  HRESULT hr2 = comp(HLSL_COLOR, strlen(HLSL_COLOR), NULL, NULL, NULL, "fs_color", "ps_4_0", flags,
                     0, &psb, &eb);
  if (eb) {
    eb->lpVtbl->Release(eb);
    eb = NULL;
  }
  CHECK(SUCCEEDED(hr1) && vsb != NULL);
  CHECK(SUCCEEDED(hr2) && psb != NULL);
  if (!vsb || !psb) {
    if (vsb) vsb->lpVtbl->Release(vsb);
    if (psb) psb->lpVtbl->Release(psb);
    FreeLibrary(mod);
    return;
  }
  size_t vn = (size_t)vsb->lpVtbl->GetBufferSize(vsb);
  size_t pn = (size_t)psb->lpVtbl->GetBufferSize(psb);
  size_t cap = 16 + ((vn + 2) / 3) * 4 + 1 + ((pn + 2) / 3) * 4 + 1;
  char *payload = (char *)malloc(cap);
  CHECK(payload != NULL);
  memcpy(payload, "//PION_DXBC_V1:", 15);
  b64_encode_test((const unsigned char *)vsb->lpVtbl->GetBufferPointer(vsb), vn, payload + 15);
  size_t off = strlen(payload);
  payload[off++] = ':';
  b64_encode_test((const unsigned char *)psb->lpVtbl->GetBufferPointer(psb), pn, payload + off);
  vsb->lpVtbl->Release(vsb);
  psb->lpVtbl->Release(psb);
  FreeLibrary(mod);

  char *err = NULL;
  int64_t rt = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  float v[6 * 7];
  quad(v, -1, -1, 1, 1, 0, RED);
  int64_t vb = vbuf(dev, v, 6 * 7);
  CHECK(rt > 0 && vb > 0);

  /* Pre-compiled DXBC pipeline renders identically to text HLSL. */
  tpipe p_dxbc = color_pipe();
  p_dxbc.hlsl = payload;
  int64_t pipe = make_pipe(dev, &p_dxbc, &err);
  CHECK(pipe > 0);
  drop_err(&err);
  tpass ps = full_pass(W, H);
  ps.has_cc = 1;
  ps.cc[3] = 1.0f;
  tdraw d;
  memset(&d, 0, sizeof d);
  d.pipe = pipe, d.vb = vb, d.count = 6;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
  unsigned char *px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 3, 3, 255, 0, 0, 255, 0));
  free(px);
  pion_gpu_pipeline_destroy(dev, pipe);

  /* Malformed pre-compiled DXBC payloads are rejected cleanly. */
  const char *bad_payloads[] = {
      "//PION_DXBC_V1:!!!:!!!",
      "//PION_DXBC_V1:QUFBQUFBQUE=:QkJCQkJCQkI=",
      "//PION_DXBC_V1:RFhCQw==",
  };
  for (size_t i = 0; i < sizeof bad_payloads / sizeof bad_payloads[0]; i++) {
    tpipe bad = color_pipe();
    bad.hlsl = bad_payloads[i];
    CHECK_EQ(make_pipe(dev, &bad, &err), PION_GPU_E_SHADER_COMPILE);
    drop_err(&err);
  }

  /* Parallel batch mixing pre-compiled DXBC and text HLSL (in-process cache hit). */
  tpipe mix[4];
  mix[0] = p_dxbc;
  mix[1] = color_pipe();
  mix[2] = p_dxbc;
  mix[3] = color_pipe();
  int64_t out[4] = {0};
  int32_t failed = -9;
  CHECK_EQ(make_pipes(dev, mix, 4, out, &failed, &err), 4);
  CHECK_EQ(failed, -1);
  drop_err(&err);
  for (int i = 0; i < 4; i++) {
    CHECK(out[i] > 0);
    d.pipe = out[i];
    CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
    px = read_rt(dev, rt, W, H);
    CHECK(px_near(px, W, 3, 3, 255, 0, 0, 255, 0));
    free(px);
    pion_gpu_pipeline_destroy(dev, out[i]);
  }

  pion_gpu_buffer_destroy(dev, vb);
  pion_gpu_rt_destroy(dev, rt);
  free(payload);
}
#endif

#if defined(__APPLE__)
#include <unistd.h>
static void test_metal_precompiled_metallib(int64_t dev, const char *backend) {
  if (strcmp(backend, "metal") != 0) {
    return;
  }
  char *err = NULL;
  /* Malformed pre-compiled metallib payloads are rejected cleanly. */
  const char *bad_payloads[] = {
      "//PION_METALLIB_V1:!!!",
      "//PION_METALLIB_V1:QUFBQUFBQUE=",
  };
  for (size_t i = 0; i < sizeof bad_payloads / sizeof bad_payloads[0]; i++) {
    tpipe bad = color_pipe();
    bad.msl = bad_payloads[i];
    CHECK_EQ(make_pipe(dev, &bad, &err), PION_GPU_E_SHADER_COMPILE);
    drop_err(&err);
  }
  char src_path[128], air_path[128], lib_path[128], cmd[512];
  unsigned pid = (unsigned)getpid();
  snprintf(src_path, sizeof src_path, "/tmp/pg_test_%u.metal", pid);
  snprintf(air_path, sizeof air_path, "/tmp/pg_test_%u.air", pid);
  snprintf(lib_path, sizeof lib_path, "/tmp/pg_test_%u.metallib", pid);
  FILE *f = fopen(src_path, "wb");
  if (!f) {
    return;
  }
  fwrite(MSL_COLOR, 1, strlen(MSL_COLOR), f);
  fclose(f);
  snprintf(cmd, sizeof cmd,
           "xcrun -sdk macosx metal -mmacosx-version-min=12.0 -O2 -c '%s' -o '%s' 2>/dev/null"
           " && xcrun -sdk macosx metallib '%s' -o '%s' 2>/dev/null",
           src_path, air_path, air_path, lib_path);
  int rc = system(cmd);
  unlink(src_path);
  unlink(air_path);
  if (rc != 0) {
    unlink(lib_path);
    return; /* metal CLI absent on headless runner; malformed-payload checks still ran */
  }
  f = fopen(lib_path, "rb");
  CHECK(f != NULL);
  if (!f) {
    unlink(lib_path);
    return;
  }
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  unsigned char *raw = (unsigned char *)malloc((size_t)(sz > 0 ? sz : 1));
  CHECK(raw != NULL && sz > 4 && fread(raw, 1, (size_t)sz, f) == (size_t)sz);
  fclose(f);
  unlink(lib_path);
  size_t cap = 20 + (((size_t)sz + 2) / 3) * 4 + 1;
  char *payload = (char *)malloc(cap);
  CHECK(payload != NULL);
  memcpy(payload, "//PION_METALLIB_V1:", 19);
  b64_encode_test(raw, (size_t)sz, payload + 19);
  free(raw);

  int64_t rt = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  float v[6 * 7];
  quad(v, -1, -1, 1, 1, 0, RED);
  int64_t vb = vbuf(dev, v, 6 * 7);
  CHECK(rt > 0 && vb > 0);
  tpipe p_ml = color_pipe();
  p_ml.msl = payload;
  int64_t pipe = make_pipe(dev, &p_ml, &err);
  CHECK(pipe > 0);
  drop_err(&err);
  tpass ps = full_pass(W, H);
  ps.has_cc = 1;
  ps.cc[3] = 1.0f;
  tdraw d;
  memset(&d, 0, sizeof d);
  d.pipe = pipe, d.vb = vb, d.count = 6;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
  unsigned char *px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 3, 3, 255, 0, 0, 255, 0));
  free(px);
  pion_gpu_pipeline_destroy(dev, pipe);
  pion_gpu_buffer_destroy(dev, vb);
  pion_gpu_rt_destroy(dev, rt);
  free(payload);
}
#endif

#if defined(PION_GPU_TESTING) && defined(_WIN32)
long long pion_gpu_test_d3d11_compiles(void);
void pion_gpu_test_d3d11_clear_mem_cache(void);

static void test_d3d11_disk_cache(int64_t dev, const char *backend) {
  if (strcmp(backend, "d3d11") != 0) {
    return;
  }
  char tmp_root[MAX_PATH], cache_dir[MAX_PATH + 64], sub_dir[MAX_PATH + 96], pat[MAX_PATH + 128];
  DWORD tn = GetTempPathA(MAX_PATH, tmp_root);
  CHECK(tn > 0 && tn < MAX_PATH - 48);
  if (tn == 0 || tn >= MAX_PATH - 48) {
    return;
  }
  int created = 0;
  unsigned long tick = (unsigned long)GetTickCount();
  for (unsigned attempt = 0; attempt < 32; attempt++) {
    snprintf(cache_dir, sizeof cache_dir, "%spion_gpu_dxbc_test_%lu_%lu_%u", tmp_root,
             (unsigned long)GetCurrentProcessId(), tick, attempt);
    if (CreateDirectoryA(cache_dir, NULL)) {
      created = 1;
      break;
    }
  }
  CHECK(created);
  if (!created) {
    return;
  }
  snprintf(sub_dir, sizeof sub_dir, "%s\\dxbc-v1", cache_dir);
  SetEnvironmentVariableA("PION_GPU_CACHE_DIR", cache_dir);

  char hlsl_salted[1024];
  snprintf(hlsl_salted, sizeof hlsl_salted, "/* disk_cache_salt_%lu */\n%s",
           (unsigned long)GetCurrentProcessId(), HLSL_COLOR);

  char *err = NULL;
  int64_t rt = pion_gpu_rt_new(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  float v[6 * 7];
  quad(v, -1, -1, 1, 1, 0, RED);
  int64_t vb = vbuf(dev, v, 6 * 7);
  CHECK(rt > 0 && vb > 0);
  tpass ps = full_pass(W, H);
  ps.has_cc = 1;
  ps.cc[3] = 1.0f;
  tdraw d;
  memset(&d, 0, sizeof d);
  d.vb = vb, d.count = 6;
  tpipe p = color_pipe();
  p.hlsl = hlsl_salted;

  /* 1. Cold compile populates disk cache. */
  pion_gpu_test_d3d11_clear_mem_cache();
  long long c0 = pion_gpu_test_d3d11_compiles();
  int64_t p1 = make_pipe(dev, &p, &err);
  CHECK(p1 > 0);
  drop_err(&err);
  CHECK_EQ(pion_gpu_test_d3d11_compiles() - c0, 1);
  d.pipe = p1;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
  unsigned char *px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 3, 3, 255, 0, 0, 255, 0));
  free(px);
  pion_gpu_pipeline_destroy(dev, p1);

  /* 2. Clear RAM cache -> second build must hit disk cache with 0 D3DCompile calls. */
  pion_gpu_test_d3d11_clear_mem_cache();
  long long c1 = pion_gpu_test_d3d11_compiles();
  int64_t p2 = make_pipe(dev, &p, &err);
  CHECK(p2 > 0);
  drop_err(&err);
  CHECK_EQ(pion_gpu_test_d3d11_compiles() - c1, 0);
  d.pipe = p2;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 3, 3, 255, 0, 0, 255, 0));
  free(px);
  pion_gpu_pipeline_destroy(dev, p2);

  /* 3. Corrupt every .dxbc file -> must silently fall back, recompile, and repair disk entry. */
  snprintf(pat, sizeof pat, "%s\\*.dxbc", sub_dir);
  WIN32_FIND_DATAA fd;
  HANDLE hf = FindFirstFileA(pat, &fd);
  int corrupted = 0;
  if (hf != INVALID_HANDLE_VALUE) {
    do {
      char fpath[MAX_PATH * 2 + 128];
      snprintf(fpath, sizeof fpath, "%s\\%s", sub_dir, fd.cFileName);
      FILE *fp = fopen(fpath, "wb");
      if (fp) {
        const char junk[] = "CORRUPT_DXBC_ENTRY_FOR_TEST";
        fwrite(junk, 1, sizeof junk, fp);
        fclose(fp);
        corrupted++;
      }
    } while (FindNextFileA(hf, &fd));
    FindClose(hf);
  }
  CHECK(corrupted >= 1);

  pion_gpu_test_d3d11_clear_mem_cache();
  long long c2 = pion_gpu_test_d3d11_compiles();
  int64_t p3 = make_pipe(dev, &p, &err);
  CHECK(p3 > 0);
  drop_err(&err);
  CHECK_EQ(pion_gpu_test_d3d11_compiles() - c2, 1);
  d.pipe = p3;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 3, 3, 255, 0, 0, 255, 0));
  free(px);
  pion_gpu_pipeline_destroy(dev, p3);

  /* 3b. Corrupt DXBC payload inside valid PGDX envelope (passes outer checksum, fails D3DReflect
   *     / CreateShader) -> must silently recompile from HLSL and repair disk + RAM cache. */
  hf = FindFirstFileA(pat, &fd);
  int forged = 0;
  if (hf != INVALID_HANDLE_VALUE) {
    do {
      char fpath[MAX_PATH * 2 + 128];
      snprintf(fpath, sizeof fpath, "%s\\%s", sub_dir, fd.cFileName);
      FILE *fp = fopen(fpath, "rb");
      if (fp) {
        fseek(fp, 0, SEEK_END);
        long fsz = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        if (fsz > 80) {
          unsigned char *buf = (unsigned char *)malloc((size_t)fsz);
          if (buf && fread(buf, 1, (size_t)fsz, fp) == (size_t)fsz) {
            /* Keep "PGDX" header + key + "DXBC" magic, scramble payload body, recompute FNV-1a. */
            for (long k = 56; k < fsz - 8 && k < 120; k++) {
              buf[k] ^= 0xa5u;
            }
            uint64_t h = 14695981039346656037ULL;
            for (long k = 0; k < fsz - 8; k++) {
              h ^= (uint64_t)buf[k];
              h *= 1099511628211ULL;
            }
            for (int b = 0; b < 8; b++) {
              buf[fsz - 8 + b] = (unsigned char)((h >> (b * 8)) & 0xffu);
            }
            fclose(fp);
            fp = fopen(fpath, "wb");
            if (fp) {
              fwrite(buf, 1, (size_t)fsz, fp);
              forged++;
            }
          }
          free(buf);
        }
        if (fp) fclose(fp);
      }
    } while (FindNextFileA(hf, &fd));
    FindClose(hf);
  }
  CHECK(forged >= 1);

  pion_gpu_test_d3d11_clear_mem_cache();
  long long c2b = pion_gpu_test_d3d11_compiles();
  int64_t p3b = make_pipe(dev, &p, &err);
  CHECK(p3b > 0);
  drop_err(&err);
  CHECK_EQ(pion_gpu_test_d3d11_compiles() - c2b, 1);
  d.pipe = p3b;
  CHECK_EQ(run_pass(dev, rt, &ps, &d, 1, &err), PION_GPU_OK);
  px = read_rt(dev, rt, W, H);
  CHECK(px_near(px, W, 3, 3, 255, 0, 0, 255, 0));
  free(px);
  pion_gpu_pipeline_destroy(dev, p3b);

  /* 4. Repaired disk entry hits again after clearing RAM cache. */
  pion_gpu_test_d3d11_clear_mem_cache();
  long long c3 = pion_gpu_test_d3d11_compiles();
  int64_t p4 = make_pipe(dev, &p, &err);
  CHECK(p4 > 0);
  drop_err(&err);
  CHECK_EQ(pion_gpu_test_d3d11_compiles() - c3, 0);
  pion_gpu_pipeline_destroy(dev, p4);

  pion_gpu_buffer_destroy(dev, vb);
  pion_gpu_rt_destroy(dev, rt);
  SetEnvironmentVariableA("PION_GPU_CACHE_DIR", NULL);

  /* Cleanup temp files and directories created exclusively for this test. */
  snprintf(pat, sizeof pat, "%s\\*", sub_dir);
  hf = FindFirstFileA(pat, &fd);
  if (hf != INVALID_HANDLE_VALUE) {
    do {
      if (strcmp(fd.cFileName, ".") != 0 && strcmp(fd.cFileName, "..") != 0) {
        char fpath[MAX_PATH * 2 + 128];
        snprintf(fpath, sizeof fpath, "%s\\%s", sub_dir, fd.cFileName);
        DeleteFileA(fpath);
      }
    } while (FindNextFileA(hf, &fd));
    FindClose(hf);
  }
  CHECK(RemoveDirectoryA(sub_dir) != 0);
  CHECK(RemoveDirectoryA(cache_dir) != 0);
}
#endif

#if defined(PION_GPU_TESTING) && defined(__APPLE__)
#include <dirent.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
long long pion_gpu_test_metal_archive_hits(void);
long long pion_gpu_test_metal_archive_flushes(void);
void pion_gpu_test_set_metal_flush_hook(void (*fn)(const char *));
int pion_gpu_test_metal_archive_supported(void);
int64_t pion_gpu_test_metal_adopt(char **err);

static _Atomic int g_metal_hook_entered;
static _Atomic int g_metal_hook_abort;
static char g_metal_hook_paths[2][512];

static double metal_mono_sec(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void metal_flush_overlap_hook(const char *tmp_path) {
  int slot = atomic_fetch_add(&g_metal_hook_entered, 1);
  if (slot >= 0 && slot < 2 && tmp_path) {
    snprintf(g_metal_hook_paths[slot], sizeof g_metal_hook_paths[slot], "%s", tmp_path);
  }
  double deadline = metal_mono_sec() + 5.0;
  while (atomic_load(&g_metal_hook_entered) < 2 && atomic_load(&g_metal_hook_abort) == 0 &&
         metal_mono_sec() < deadline) {
    t_yield();
  }
}

typedef struct metal_flush_arg {
  int64_t dev;
  const char *msl;
  _Atomic int *ready;
  _Atomic int *go;
  int64_t pipe;
} metal_flush_arg;

static void *metal_concurrent_flush_worker(void *vp) {
  metal_flush_arg *a = (metal_flush_arg *)vp;
  tpipe p = color_pipe();
  p.msl = a->msl;
  char *err = NULL;
  atomic_fetch_add(a->ready, 1);
  while (atomic_load(a->go) == 0 && atomic_load(&g_metal_hook_abort) == 0) {
    t_yield();
  }
  if (atomic_load(&g_metal_hook_abort) == 0) {
    a->pipe = make_pipe(a->dev, &p, &err);
    drop_err(&err);
  }
  /* If this worker exited without entering the flush hook (e.g. compile/serialize failure),
   * unblock any peer waiting in `metal_flush_overlap_hook` so join + cleanup always complete. */
  if (atomic_load(&g_metal_hook_entered) < 2) {
    atomic_store(&g_metal_hook_abort, 1);
  }
  return NULL;
}

static void test_metal_adopt_without_archive(const tpipe *p) {
  long long hits = pion_gpu_test_metal_archive_hits();
  long long flushes = pion_gpu_test_metal_archive_flushes();
  char *err = NULL;
  int64_t dev = pion_gpu_test_metal_adopt(&err);
  CHECK(dev > 0 && !err);
  drop_err(&err);
  if (dev <= 0) return;
  CHECK(make_pipe(dev, p, &err) > 0 && !err);
  drop_err(&err);
  pion_gpu_device_close(dev);
  CHECK_EQ(pion_gpu_test_metal_archive_hits(), hits);
  CHECK_EQ(pion_gpu_test_metal_archive_flushes(), flushes);
}

static void test_metal_disk_archive_cache(const char *backend) {
  if (strcmp(backend, "metal") != 0) {
    return;
  }
  int supported = pion_gpu_test_metal_archive_supported();
  char cache_dir[160];
  int created = 0;
  for (int attempt = 0; attempt < 32; attempt++) {
    snprintf(cache_dir, sizeof cache_dir, "/tmp/pion_gpu_metal_cache_%u_%d", (unsigned)getpid(),
             attempt);
    if (mkdir(cache_dir, 0700) == 0) {
      created = 1;
      break;
    }
  }
  if (!created) {
    CHECK(0 && "mkdir cache_dir failed");
    return;
  }
  setenv("PION_GPU_CACHE_DIR", cache_dir, 1);

  char msl_salted[1024];
  snprintf(msl_salted, sizeof msl_salted, "/* metal_archive_salt_%u */\n%s", (unsigned)getpid(),
           MSL_COLOR);
  tpipe p = color_pipe();
  p.msl = msl_salted;

  /* Adopting a device and creating a pipeline must leave the empty directory alone. */
  test_metal_adopt_without_archive(&p);
  DIR *empty = opendir(cache_dir);
  CHECK(empty != NULL);
  if (empty) {
    struct dirent *de;
    while ((de = readdir(empty)) != NULL) {
      CHECK(!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."));
    }
    closedir(empty);
  }

  /* 1. Cold device builds pipeline and serializes MTLBinaryArchive to disk. */
  char *err = NULL;
  int64_t d1 = pion_gpu_device_new(&err);
  CHECK(d1 > 0);
  drop_err(&err);
  int64_t rt1 = pion_gpu_rt_new(d1, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  float v[6 * 7];
  quad(v, -1, -1, 1, 1, 0, RED);
  int64_t vb1 = vbuf(d1, v, 6 * 7);
  int64_t p1 = make_pipe(d1, &p, &err);
  CHECK(rt1 > 0 && vb1 > 0 && p1 > 0);
  drop_err(&err);
  tpass ps = full_pass(W, H);
  ps.has_cc = 1;
  ps.cc[3] = 1.0f;
  tdraw dr;
  memset(&dr, 0, sizeof dr);
  dr.pipe = p1, dr.vb = vb1, dr.count = 6;
  CHECK_EQ(run_pass(d1, rt1, &ps, &dr, 1, &err), PION_GPU_OK);
  unsigned char *px = read_rt(d1, rt1, W, H);
  CHECK(px_near(px, W, 3, 3, 255, 0, 0, 255, 0));
  free(px);
  pion_gpu_device_close(d1);

  /* 2. Fresh device loads persisted archive and hits it on the same pipeline. */
  long long h0 = pion_gpu_test_metal_archive_hits();
  int64_t d2 = pion_gpu_device_new(&err);
  CHECK(d2 > 0);
  drop_err(&err);
  int64_t rt2 = pion_gpu_rt_new(d2, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  int64_t vb2 = vbuf(d2, v, 6 * 7);
  int64_t p2 = make_pipe(d2, &p, &err);
  CHECK(rt2 > 0 && vb2 > 0 && p2 > 0);
  drop_err(&err);
  if (supported) {
    CHECK(pion_gpu_test_metal_archive_hits() - h0 >= 1);
  }
  dr.pipe = p2, dr.vb = vb2;
  CHECK_EQ(run_pass(d2, rt2, &ps, &dr, 1, &err), PION_GPU_OK);
  px = read_rt(d2, rt2, W, H);
  CHECK(px_near(px, W, 3, 3, 255, 0, 0, 255, 0));
  free(px);
  pion_gpu_device_close(d2);

  if (supported) {
    /* The same pipeline hits on a standalone device but must not hit on adoption. */
    test_metal_adopt_without_archive(&p);

    /* 3. Corrupt .metalbin on disk -> fresh device falls back cleanly and repairs archive. */
    DIR *dirp = opendir(cache_dir);
    int corrupted = 0;
    char fp[512] = {0};
    const char junk[] = "CORRUPT_METALBIN_ARCHIVE";
    if (dirp) {
      struct dirent *de;
      while ((de = readdir(dirp)) != NULL) {
        if (strstr(de->d_name, ".metalbin")) {
          snprintf(fp, sizeof fp, "%s/%s", cache_dir, de->d_name);
          FILE *f = fopen(fp, "wb");
          if (f) {
            CHECK_EQ(fwrite(junk, 1, sizeof junk, f), sizeof junk);
            CHECK_EQ(fclose(f), 0);
            corrupted++;
          }
        }
      }
      closedir(dirp);
    }
    CHECK(corrupted >= 1);

    /* Adoption must still succeed and leave the broken file for d3 to repair. */
    test_metal_adopt_without_archive(&p);
    FILE *file = fopen(fp, "rb");
    CHECK(file != NULL);
    if (file) {
      char got[sizeof junk + 1];
      CHECK(fread(got, 1, sizeof got, file) == sizeof junk && !memcmp(got, junk, sizeof junk));
      fclose(file);
    }

    long long h1 = pion_gpu_test_metal_archive_hits();
    int64_t d3 = pion_gpu_device_new(&err);
    CHECK(d3 > 0);
    drop_err(&err);
    int64_t p3 = make_pipe(d3, &p, &err);
    CHECK(p3 > 0);
    drop_err(&err);
    CHECK_EQ(pion_gpu_test_metal_archive_hits() - h1, 0);
    pion_gpu_device_close(d3);

    /* 4. Repaired archive hits again, and two separate devices on two threads flushing
     *    distinct uncached pipelines concurrently never collide on temp staging paths. */
    long long h2 = pion_gpu_test_metal_archive_hits();
    int64_t d4 = pion_gpu_device_new(&err);
    int64_t d5 = pion_gpu_device_new(&err);
    CHECK(d4 > 0 && d5 > 0);
    drop_err(&err);
    int64_t p4 = make_pipe(d4, &p, &err);
    CHECK(p4 > 0);
    drop_err(&err);
    CHECK(pion_gpu_test_metal_archive_hits() - h2 >= 1);

    char msl_a[1024], msl_b[1024];
    snprintf(msl_a, sizeof msl_a,
             "/* metal_conc_a_%u */\n#include <metal_stdlib>\nusing namespace metal;\n"
             "struct VIn { float3 pos [[attribute(0)]]; float4 col [[attribute(1)]]; };\n"
             "struct VOut { float4 pos [[position]]; float4 col; };\n"
             "vertex VOut vs_color(VIn v [[stage_in]]) { VOut o; o.pos = float4(v.pos, 1.0); o.col = v.col; return o; }\n"
             "fragment float4 fs_color(VOut v [[stage_in]]) { return float4(v.col.r, 0.25, v.col.b, 1.0); }\n",
             (unsigned)getpid());
    snprintf(msl_b, sizeof msl_b,
             "/* metal_conc_b_%u */\n#include <metal_stdlib>\nusing namespace metal;\n"
             "struct VIn { float3 pos [[attribute(0)]]; float4 col [[attribute(1)]]; };\n"
             "struct VOut { float4 pos [[position]]; float4 col; };\n"
             "vertex VOut vs_color(VIn v [[stage_in]]) { VOut o; o.pos = float4(v.pos, 1.0); o.col = v.col; return o; }\n"
             "fragment float4 fs_color(VOut v [[stage_in]]) { return float4(0.5, v.col.g, v.col.b, 1.0); }\n",
             (unsigned)getpid());

    _Atomic int ready = 0, go = 0;
    metal_flush_arg a = {d4, msl_a, &ready, &go, 0};
    metal_flush_arg b = {d5, msl_b, &ready, &go, 0};
    long long f0 = pion_gpu_test_metal_archive_flushes();
    atomic_store(&g_metal_hook_entered, 0);
    atomic_store(&g_metal_hook_abort, 0);
    g_metal_hook_paths[0][0] = '\0';
    g_metal_hook_paths[1][0] = '\0';
    pion_gpu_test_set_metal_flush_hook(metal_flush_overlap_hook);
    pthread_t ta, tb;
    int rc_a = pthread_create(&ta, NULL, metal_concurrent_flush_worker, &a);
    int rc_b = pthread_create(&tb, NULL, metal_concurrent_flush_worker, &b);
    CHECK_EQ(rc_a, 0);
    CHECK_EQ(rc_b, 0);
    if (rc_a == 0 && rc_b == 0) {
      double ready_deadline = metal_mono_sec() + 5.0;
      while (atomic_load(&ready) < 2 && metal_mono_sec() < ready_deadline) {
        t_yield();
      }
      if (atomic_load(&ready) < 2) {
        atomic_store(&g_metal_hook_abort, 1);
      }
      atomic_store(&go, 1);
    } else {
      atomic_store(&g_metal_hook_abort, 1);
      atomic_store(&go, 1);
    }
    if (rc_a == 0) {
      pthread_join(ta, NULL);
    }
    if (rc_b == 0) {
      pthread_join(tb, NULL);
    }
    pion_gpu_test_set_metal_flush_hook(NULL);
    CHECK(a.pipe > 0 && b.pipe > 0);
    CHECK_EQ(atomic_load(&g_metal_hook_entered), 2);
    CHECK(g_metal_hook_paths[0][0] != '\0' && g_metal_hook_paths[1][0] != '\0');
    CHECK(strcmp(g_metal_hook_paths[0], g_metal_hook_paths[1]) != 0);
    CHECK_EQ(pion_gpu_test_metal_archive_flushes() - f0, 2);
    pion_gpu_device_close(d4);
    pion_gpu_device_close(d5);

    /* Verify no leftover .tmp files and the winning persisted archive reloads & hits cleanly. */
    int leftover_tmp = 0, metalbins = 0;
    dirp = opendir(cache_dir);
    if (dirp) {
      struct dirent *de;
      while ((de = readdir(dirp)) != NULL) {
        if (strstr(de->d_name, ".tmp.")) leftover_tmp++;
        if (strstr(de->d_name, ".metalbin") && !strstr(de->d_name, ".tmp.")) metalbins++;
      }
      closedir(dirp);
    }
    CHECK_EQ(leftover_tmp, 0);
    CHECK_EQ(metalbins, 1);

    long long h3 = pion_gpu_test_metal_archive_hits();
    int64_t d6 = pion_gpu_device_new(&err);
    CHECK(d6 > 0);
    drop_err(&err);
    tpipe pa = color_pipe();
    pa.msl = msl_a;
    tpipe pb = color_pipe();
    pb.msl = msl_b;
    int64_t p6a = make_pipe(d6, &pa, &err);
    int64_t p6b = make_pipe(d6, &pb, &err);
    CHECK(p6a > 0 && p6b > 0);
    drop_err(&err);
    CHECK(pion_gpu_test_metal_archive_hits() - h3 >= 1);
    pion_gpu_device_close(d6);
  }

  unsetenv("PION_GPU_CACHE_DIR");
  DIR *dirp_clean = opendir(cache_dir);
  if (dirp_clean) {
    struct dirent *de;
    while ((de = readdir(dirp_clean)) != NULL) {
      if (strcmp(de->d_name, ".") != 0 && strcmp(de->d_name, "..") != 0) {
        char fp[512];
        snprintf(fp, sizeof fp, "%s/%s", cache_dir, de->d_name);
        unlink(fp);
      }
    }
    closedir(dirp_clean);
  }
  CHECK(rmdir(cache_dir) == 0);
}
#endif

#if defined(PION_GPU_TESTING) && defined(_WIN32)
static void test_d3d11_no_compiler(void) {
  char *err = NULL;
  int64_t dev = pion_gpu_device_new(&err);
  CHECK(dev > 0);
  if (dev <= 0) {
    drop_err(&err);
    return;
  }
  pion_gpu_host_caps caps;
  memset(&caps, 0, sizeof caps);
  caps.struct_size = PION_GPU_HOST_CAPS_V1_SIZE;
  CHECK_EQ(pion_gpu_device_caps(dev, &caps, &err), PION_GPU_OK);
  CHECK(caps.max_texture_dim >= 4096);
  CHECK_EQ(caps.depth_resolve_4x, 0);
  /* Pipeline creation returns Unsupported with a clear reason when d3dcompiler_47.dll is absent. */
  tpipe p = color_pipe();
  CHECK_EQ(make_pipe(dev, &p, &err), PION_GPU_E_UNSUPPORTED);
  CHECK(err != NULL && strstr(err, "d3dcompiler_47.dll") != NULL);
  drop_err(&err);
  /* Device stays usable for buffers, textures, render targets, clear-only passes and readback. */
  const float data[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  int64_t buf = pion_gpu_buffer_new(dev, PION_GPU_BUF_UNIFORM, data, sizeof data, &err);
  CHECK(buf > 0);
  CHECK_EQ(pion_gpu_buffer_update(dev, buf, 0, data, sizeof data, &err), PION_GPU_OK);
  unsigned char px4[4] = {10, 20, 30, 255};
  int64_t tex = pion_gpu_texture_new(dev, 1, 1, PION_GPU_FMT_RGBA8_UNORM, 0, px4, 4, &err);
  CHECK(tex > 0);
  /* GenerateMips uses fixed-function D3D11 and does not require d3dcompiler_47.dll. */
  unsigned char mip_px[4 * 4 * 4];
  memset(mip_px, 200, sizeof mip_px);
  int64_t tmip =
      pion_gpu_texture_new(dev, 4, 4, PION_GPU_FMT_RGBA8_UNORM, 1, mip_px, sizeof mip_px, &err);
  CHECK(tmip > 0);
  CHECK_EQ(pion_gpu_texture_generate_mipmaps(dev, tmip, &err), PION_GPU_OK);
  pion_gpu_texture_destroy(dev, tmip);
  int64_t rt = pion_gpu_rt_new(dev, 8, 8, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  CHECK(rt > 0);
  int64_t rt4 = pion_gpu_rt_new_ex(dev, 8, 8, PION_GPU_FMT_RGBA8_UNORM,
                                   PION_GPU_FMT_DEPTH24_STENCIL8, 4, 0, &err);
  CHECK(rt4 > 0);
  CHECK_EQ(pion_gpu_rt_depth_texture(dev, rt4, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  tpass ps = full_pass(8, 8);
  ps.has_cc = 1;
  ps.cc[0] = 0.25f, ps.cc[1] = 0.5f, ps.cc[2] = 0.75f, ps.cc[3] = 1.0f;
  CHECK_EQ(run_pass(dev, rt, &ps, NULL, 0, &err), PION_GPU_OK);
  unsigned char *px = read_rt(dev, rt, 8, 8);
  CHECK(px_near(px, 8, 4, 4, 64, 128, 191, 255, 1));
  free(px);
  /* 4x color+depth clear-only pass also works without d3dcompiler_47.dll. */
  ps.has_cd = 1, ps.cd = 1.0f;
  CHECK_EQ(run_pass(dev, rt4, &ps, NULL, 0, &err), PION_GPU_OK);
  px = read_rt(dev, rt4, 8, 8);
  CHECK(px_near(px, 8, 4, 4, 64, 128, 191, 255, 1));
  free(px);
  pion_gpu_rt_destroy(dev, rt4);
  pion_gpu_rt_destroy(dev, rt);
  pion_gpu_texture_destroy(dev, tex);
  pion_gpu_buffer_destroy(dev, buf);
  pion_gpu_device_close(dev);
}
#endif

int main(void) {
#if defined(PG_TSAN) && !defined(_WIN32)
  /* Mesa's software rasterizer (llvmpipe) synchronizes its own worker threads inside the
   * uninstrumented driver, which TSan cannot see; rasterize on the calling threads instead.
   * Every call of this bridge still runs from several threads below. */
  setenv("LP_NUM_THREADS", "0", 0);
#endif
#if defined(PION_GPU_TESTING) && defined(_WIN32)
  const char *no_comp = getenv("PION_GPU_D3D11_NO_COMPILER");
  if (no_comp && !strcmp(no_comp, "1")) {
    test_d3d11_no_compiler();
    if (g_failed) {
      fprintf(stderr, "gpu: %d of %d checks failed\n", g_failed, g_checks);
      return 1;
    }
    printf("gpu (%s, no-compiler): %d checks ok\n", pion_gpu_backend_name(), g_checks);
    return 0;
  }
#endif
  test_forged_handles();
  test_args_before_device();
  test_malformed_descriptors();
  test_batch_frames();
  const char *backend = pion_gpu_backend_name();
  char *err = NULL;
  int64_t dev = pion_gpu_device_new(&err);
  const char *req = getenv("PION_GPU_REQUIRE_DEVICE");
  if (dev == PION_GPU_E_UNSUPPORTED) {
    fprintf(stderr, "gpu: no device (%s)\n", err ? err : "unsupported");
    pion_gpu_free(err);
    if (req && !strcmp(req, "1")) {
      fprintf(stderr, "gpu: PION_GPU_REQUIRE_DEVICE=1 but no device\n");
      return 1;
    }
    if (g_failed) {
      fprintf(stderr, "gpu: %d of %d checks failed\n", g_failed, g_checks);
      return 1;
    }
    printf("gpu (%s): %d checks ok; rendering skipped (no device)\n", backend, g_checks);
    return 0;
  }
  CHECK(dev > 0);
  if (dev > 0) {
#if defined(PION_GPU_TESTING) && defined(_WIN32)
    if (!strcmp(backend, "d3d11")) {
      char info[384];
      if (pion_gpu_test_d3d11_adapter_info(dev, info, sizeof info) == PION_GPU_OK) {
        printf("gpu (d3d11): %s\n", info);
      }
      CHECK_EQ(pion_gpu_test_d3d11_bound_objects(dev), 0);
    }
#endif
    test_clear_and_orientation(dev);
    test_indexed_cull_depth_blend(dev);
    test_textures(dev);
    test_msaa(dev);
    test_shader_errors(dev, backend);
    if (!strcmp(backend, "gles3")) {
      test_version_line_comment(dev);
    }
    test_depth_targets(dev, backend);
    test_polygon_offset(dev);
    test_filter_modes(dev);
    test_hdr(dev);
    test_instancing(dev);
    test_points(dev, backend);
    test_vertex_texture_fetch(dev);
    test_cross_pairs(dev);
    test_uniform_updates_and_cap(dev, backend);
    test_uniform_matrix_layout(dev);
    test_d3d11_validation_and_clear_state(dev, backend);
#if defined(_WIN32)
    test_d3d11_precompiled_dxbc(dev, backend);
#if defined(PION_GPU_TESTING)
    test_d3d11_disk_cache(dev, backend);
#endif
#elif defined(__APPLE__)
    test_metal_precompiled_metallib(dev, backend);
#endif
    test_host_caps_and_unsupported(dev, backend);
    test_lifetimes(dev);
    pion_gpu_device_close(dev);
    pion_gpu_device_close(dev);
    test_threads();
    test_view_race();
    test_close_many();
    test_batch_pipelines();
    test_batch_race();
#if defined(PION_GPU_TESTING) && defined(__APPLE__)
    test_metal_disk_archive_cache(backend);
#endif
#if defined(__linux__)
    if (!strcmp(backend, "gles3")) {
      test_host_egl_context();
    }
#endif
  }
  if (g_failed) {
    fprintf(stderr, "gpu: %d of %d checks failed\n", g_failed, g_checks);
    return 1;
  }
  printf("gpu (%s): %d checks ok\n", backend, g_checks);
  return 0;
}
