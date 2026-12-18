/* Pipeline creation benchmark (not part of CI): N distinct, realistically sized fragment
 * shaders built one by one with `pion_gpu_pipeline_new` versus one `pion_gpu_pipelines_new`
 * batch, each on a cold shader cache: every source carries a per-run nonce and a per-shader salt
 * (comment and constant), so neither the driver's on-disk cache nor the device's library cache
 * has seen it. Then the warm cases: the same sources again with other fixed-function state (the
 * device's library cache), one by one and batched.
 *
 * Metal only (the shaders are MSL):
 *
 *   cc -std=c11 -O2 -Wall -Wextra -Werror -fobjc-arc packages/gpu/native/pion_gpu.c \
 *     packages/gpu/native/pion_gpu_metal.m packages/gpu/bench/pipelines_bench.c \
 *     -framework Metal -framework Foundation -o pipelines_bench
 *   ./pipelines_bench [N = 32] [rounds = 3]
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "../native/pion_gpu.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct wb {
  unsigned char *p;
  size_t n, cap;
} wb;

static void put(wb *b, const void *src, size_t n) {
  if (b->n + n > b->cap) {
    size_t c = b->cap ? b->cap * 2 : 4096;
    while (c < b->n + n) {
      c *= 2;
    }
    b->p = (unsigned char *)realloc(b->p, c);
    if (!b->p) {
      abort();
    }
    b->cap = c;
  }
  memcpy(b->p + b->n, src, n);
  b->n += n;
}

static void w32(wb *b, int32_t v) {
  unsigned char q[4] = {(unsigned char)v, (unsigned char)(v >> 8), (unsigned char)(v >> 16),
                        (unsigned char)((uint32_t)v >> 24)};
  put(b, q, 4);
}

static void wstr(wb *b, const char *s) {
  w32(b, (int32_t)strlen(s));
  put(b, s, strlen(s));
}

/* A physically based forward shading fragment shader (normal mapping, 8 lights with GGX /
 * Smith / Schlick, 16-tap PCF shadow, image-based ambient, fog, ACES tone mapping), salted. */
static const char *MSL_FMT =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "// run %llu shader %d\n"
    "constant float SALT = %d.0 / 1048576.0;\n"
    "struct VIn { float3 pos [[attribute(0)]]; float3 nrm [[attribute(1)]]; float2 uv [[attribute(2)]]; };\n"
    "struct VOut { float4 pos [[position]]; float3 wpos; float3 nrm; float2 uv; float4 spos; };\n"
    "struct Light { float4 pos_range; float4 color_intensity; float4 dir_cone; };\n"
    "struct Frame { float4x4 view_proj; float4x4 shadow_vp; float4x4 model; float4 camera; float4 fog;\n"
    "               float4 ambient; float4 params; Light lights[8]; };\n"
    "vertex VOut vs_main(VIn v [[stage_in]], constant Frame& f [[buffer(0)]]) {\n"
    "  VOut o; float4 w = f.model * float4(v.pos, 1.0); o.wpos = w.xyz; o.pos = f.view_proj * w;\n"
    "  o.nrm = normalize((f.model * float4(v.nrm, 0.0)).xyz); o.uv = v.uv; o.spos = f.shadow_vp * w; return o;\n"
    "}\n"
    "static float d_ggx(float nh, float a) { float a2 = a * a; float d = nh * nh * (a2 - 1.0) + 1.0;\n"
    "  return a2 / (M_PI_F * d * d + 1e-5); }\n"
    "static float g_smith(float nv, float nl, float a) { float k = (a + 1.0) * (a + 1.0) / 8.0;\n"
    "  float gv = nv / (nv * (1.0 - k) + k); float gl = nl / (nl * (1.0 - k) + k); return gv * gl; }\n"
    "static float3 f_schlick(float3 f0, float c) { return f0 + (1.0 - f0) * pow(1.0 - c, 5.0); }\n"
    "static float3 aces(float3 x) { const float a = 2.51, b = 0.03, c = 2.43, d = 0.59, e = 0.14;\n"
    "  return saturate((x * (a * x + b)) / (x * (c * x + d) + e)); }\n"
    "static float3 perturb(float3 n, float3 p, float2 uv, float3 t) {\n"
    "  float3 dp1 = dfdx(p), dp2 = dfdy(p); float2 du1 = dfdx(uv), du2 = dfdy(uv);\n"
    "  float3 tg = normalize(dp1 * du2.y - dp2 * du1.y); float3 bt = normalize(cross(n, tg));\n"
    "  return normalize(float3x3(tg, bt, n) * (t * 2.0 - 1.0)); }\n"
    "static float pcf(depth2d<float> sm, sampler cs, float4 sp, float bias) {\n"
    "  float3 c = sp.xyz / sp.w; float2 uv = c.xy * float2(0.5, -0.5) + 0.5; float s = 0.0;\n"
    "  for (int y = -2; y < 2; y++) { for (int x = -2; x < 2; x++) {\n"
    "    s += sm.sample_compare(cs, uv + float2(x, y) / 2048.0, c.z - bias); } }\n"
    "  return s / 16.0; }\n"
    "fragment float4 fs_main(VOut in [[stage_in]], constant Frame& f [[buffer(0)]],\n"
    "    texture2d<float> albedo [[texture(0)]], texture2d<float> normal_map [[texture(1)]],\n"
    "    texture2d<float> mr [[texture(2)]], depth2d<float> shadow [[texture(3)]],\n"
    "    texturecube<float> env [[texture(4)]], sampler s [[sampler(0)]], sampler cs [[sampler(1)]]) {\n"
    "  float4 base = albedo.sample(s, in.uv); float2 m = mr.sample(s, in.uv).bg;\n"
    "  float metal_v = m.x, rough = max(m.y, 0.04);\n"
    "  float3 n = perturb(normalize(in.nrm), in.wpos, in.uv, normal_map.sample(s, in.uv).xyz);\n"
    "  float3 v = normalize(f.camera.xyz - in.wpos); float nv = max(dot(n, v), 1e-4);\n"
    "  float3 f0 = mix(float3(0.04), base.rgb, metal_v); float3 lo = 0.0;\n"
    "  for (int i = 0; i < 8; i++) {\n"
    "    Light L = f.lights[i]; float3 l = L.pos_range.xyz - in.wpos; float dist = length(l); l /= dist;\n"
    "    float att = saturate(1.0 - pow(dist / L.pos_range.w, 4.0)); att = att * att / (dist * dist + 1.0);\n"
    "    float cone = smoothstep(L.dir_cone.w, L.dir_cone.w + 0.1, dot(-l, normalize(L.dir_cone.xyz)));\n"
    "    float3 h = normalize(v + l); float nl = max(dot(n, l), 0.0), nh = max(dot(n, h), 0.0);\n"
    "    float3 F = f_schlick(f0, max(dot(h, v), 0.0)); float D = d_ggx(nh, rough * rough);\n"
    "    float G = g_smith(nv, nl, rough); float3 spec = D * G * F / (4.0 * nv * nl + 1e-4);\n"
    "    float3 kd = (1.0 - F) * (1.0 - metal_v);\n"
    "    lo += (kd * base.rgb / M_PI_F + spec) * L.color_intensity.rgb * L.color_intensity.w * nl * att * cone;\n"
    "  }\n"
    "  float sh = pcf(shadow, cs, in.spos, f.params.x);\n"
    "  float3 r = reflect(-v, n); float3 irr = env.sample(s, n, level(6.0)).rgb;\n"
    "  float3 pre = env.sample(s, r, level(rough * 6.0)).rgb;\n"
    "  float3 amb = (irr * base.rgb * (1.0 - metal_v) + pre * f_schlick(f0, nv)) * f.ambient.rgb;\n"
    "  float3 c = lo * sh + amb; float fogf = saturate(exp(-f.fog.w * length(f.camera.xyz - in.wpos)));\n"
    "  c = mix(f.fog.rgb, c, fogf); c = aces(c * f.params.y + SALT);\n"
    "  return float4(pow(c, float3(1.0 / 2.2)), base.a);\n"
    "}\n";

static char *make_source(unsigned long long run, int i) {
  size_t cap = strlen(MSL_FMT) + 128;
  char *s = (char *)malloc(cap);
  snprintf(s, cap, MSL_FMT, run, i, i + 1);
  return s;
}

static wb encode(const char *msl, int blend) {
  wb b = {0};
  wstr(&b, "");
  wstr(&b, "");
  wstr(&b, msl);
  wstr(&b, "vs_main");
  wstr(&b, "fs_main");
  w32(&b, 1); /* uniform blocks */
  w32(&b, 0);
  wstr(&b, "Frame");
  w32(&b, 5); /* texture bindings */
  const char *tn[5] = {"albedo", "normal_map", "mr", "shadow", "env"};
  for (int i = 0; i < 5; i++) {
    w32(&b, i);
    w32(&b, i == 3 ? 1 : 0);
    wstr(&b, tn[i]);
  }
  w32(&b, 32); /* stride */
  w32(&b, 3);
  int attrs[3][3] = {{0, PION_GPU_VF_FLOAT32X3, 0}, {1, PION_GPU_VF_FLOAT32X3, 12}, {2, PION_GPU_VF_FLOAT32X2, 24}};
  for (int i = 0; i < 3; i++) {
    for (int k = 0; k < 3; k++) {
      w32(&b, attrs[i][k]);
    }
  }
  int tail[] = {PION_GPU_FMT_RGBA16_FLOAT, 1, 1, PION_GPU_TOPO_TRIANGLES, PION_GPU_CULL_BACK, PION_GPU_FRONT_CCW,
                1, 1, PION_GPU_CMP_LESS, blend, PION_GPU_BLEND_SRC_ALPHA, PION_GPU_BLEND_ONE_MINUS_SRC_ALPHA,
                PION_GPU_OP_ADD, PION_GPU_BLEND_ONE, PION_GPU_BLEND_ONE_MINUS_SRC_ALPHA, PION_GPU_OP_ADD};
  for (size_t i = 0; i < sizeof tail / sizeof tail[0]; i++) {
    w32(&b, tail[i]);
  }
  return b;
}

static double now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static void die(const char *what, int rc, char *err) {
  fprintf(stderr, "%s failed: %d %s\n", what, rc, err ? err : "");
  exit(1);
}

/* Serial: N single creations. */
static double run_serial(int64_t dev, char **src, int n, int blend, int64_t *out) {
  double t0 = now_ms();
  for (int i = 0; i < n; i++) {
    wb b = encode(src[i], blend);
    char *err = NULL;
    out[i] = pion_gpu_pipeline_new(dev, b.p, (int64_t)b.n, &err);
    free(b.p);
    if (out[i] <= 0) {
      die("pipeline_new", (int)out[i], err);
    }
  }
  return now_ms() - t0;
}

/* Batch: one call (framing included in the time). */
static double run_batch(int64_t dev, char **src, int n, int blend, int64_t *out) {
  double t0 = now_ms();
  wb f = {0};
  w32(&f, n);
  for (int i = 0; i < n; i++) {
    wb b = encode(src[i], blend);
    w32(&f, (int32_t)b.n);
    put(&f, b.p, b.n);
    free(b.p);
  }
  char *err = NULL;
  int32_t failed = -1;
  int rc = pion_gpu_pipelines_new(dev, f.p, (int64_t)f.n, out, n, &failed, &err);
  free(f.p);
  if (rc != n) {
    die("pipelines_new", rc, err);
  }
  return now_ms() - t0;
}

static void destroy_all(int64_t dev, int64_t *p, int n) {
  for (int i = 0; i < n; i++) {
    pion_gpu_pipeline_destroy(dev, p[i]);
  }
}

static int cmp_d(const void *a, const void *b) {
  double x = *(const double *)a, y = *(const double *)b;
  return x < y ? -1 : x > y;
}

static double median(double *v, int n) {
  qsort(v, (size_t)n, sizeof *v, cmp_d);
  return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}

int main(int argc, char **argv) {
  int n = argc > 1 ? atoi(argv[1]) : 32;
  int rounds = argc > 2 ? atoi(argv[2]) : 3;
  if (n < 1 || n > PION_GPU_MAX_BATCH_PIPELINES || rounds < 1 || rounds > 16) {
    fprintf(stderr, "usage: %s [N 1..256] [rounds 1..16]\n", argv[0]);
    return 2;
  }
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  unsigned long long nonce = ((unsigned long long)ts.tv_sec << 20) ^ (unsigned long long)ts.tv_nsec ^
                             ((unsigned long long)getpid() << 40);
  printf("backend %s, %d distinct shaders, %d rounds, nonce %llx\n", pion_gpu_backend_name(), n, rounds, nonce);
  double ser[16], bat[16], ser_hit[16], bat_hit[16];
  int64_t *out = (int64_t *)calloc((size_t)n, sizeof *out);
  char **src = (char **)calloc((size_t)n, sizeof *src);
  for (int r = 0; r < rounds; r++) {
    /* Alternate which mode goes first so neither always runs on a warmer system. */
    for (int k = 0; k < 2; k++) {
      int batch = (k + r) % 2;
      char *err = NULL;
      int64_t dev = pion_gpu_device_new(&err);
      if (dev <= 0) {
        die("device_new", (int)dev, err);
      }
      for (int i = 0; i < n; i++) {
        free(src[i]);
        src[i] = make_source(nonce + (unsigned long long)(r * 2 + k) * 7919ULL, i); /* cold everywhere */
      }
      if (batch) {
        bat[r] = run_batch(dev, src, n, 0, out);
        destroy_all(dev, out, n);
        bat_hit[r] = run_batch(dev, src, n, 1, out); /* libraries cached, new pipeline states */
      } else {
        ser[r] = run_serial(dev, src, n, 0, out);
        destroy_all(dev, out, n);
        ser_hit[r] = run_serial(dev, src, n, 1, out);
      }
      destroy_all(dev, out, n);
      pion_gpu_device_close(dev);
      printf("round %d %-6s cold %8.1f ms (%6.2f ms/pipeline)  library-cached %8.1f ms\n", r,
             batch ? "batch" : "serial", batch ? bat[r] : ser[r], (batch ? bat[r] : ser[r]) / n,
             batch ? bat_hit[r] : ser_hit[r]);
      fflush(stdout);
    }
  }
  double ms = median(ser, rounds), mb = median(bat, rounds);
  double mhs = median(ser_hit, rounds), mhb = median(bat_hit, rounds);
  printf("median cold: serial %.1f ms, batch %.1f ms, speedup %.2fx\n", ms, mb, ms / mb);
  printf("median library-cached (new blend state): serial %.1f ms, batch %.1f ms, speedup %.2fx\n", mhs, mhb,
         mhs / mhb);
  for (int i = 0; i < n; i++) {
    free(src[i]);
  }
  free(src);
  free(out);
  return 0;
}
