/* Metal host-adoption test suite for `packages/gpu` (`pion_gpu_host.h`).
 *
 * This program acts as the host renderer: it owns its own `MTLDevice`, `MTLCommandQueue`,
 * `MTLTexture`s, and `MTLCommandBuffer`s, commits command buffers itself, and reads back host
 * textures directly. It covers:
 *   1. Byte-for-byte parity with a self-created device (depth triangle, 4x MSAA, 4-instance
 *      mat4 stream, sampling a wrapped host texture, RGBA16Float HDR target) + batch pipelines,
 *      adopted-device self-created RT (first-pass clear without a queue) and uploaded texture.
 *   2. Multi-frame no-wait uniform buffer updates (proving buffer renaming prevents CPU/GPU
 *      races across in-flight command buffers).
 *   3. Rejections before touching the GPU (format/size/levels/sample/usage mismatches, foreign
 *      handles, self-sampling via two handles to the same MTLTexture, sync calls on adopted
 *      devices, NULL/committed/foreign host_cmd).
 *   4. Lifetimes and concurrency (host releases texture early while wrapper lives; device_close
 *      racing with render_pass_host on another thread; host device & textures usable after
 *      device_close).
 *   5. Pipeline jobs (`pion_gpu_job_test.h`), and the library cache they share.
 *   6. Building and running under `-DPION_GPU_HOST_ONLY`. */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

#include "pion_gpu_host.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef PION_GPU_TESTING
extern void pion_gpu_test_set_lib_cache_max(int n);
extern void pion_gpu_test_fail_next_index_copy(void);
extern void pion_gpu_test_force_device_mismatch(void);
extern void pion_gpu_test_last_load_actions(int *color_load, int *depth_load);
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

static void drop_err(char **err) {
  pion_gpu_free(*err);
  *err = NULL;
}

/* ---- Little-endian descriptor writer ---- */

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
  const char *msl, *msl_vs, *msl_fs;
  int n_ub;
  int ub_slot[4];
  const char *ub_name[4];
  int n_tb;
  int tb_tex[4], tb_samp[4];
  const char *tb_name[4];
  int stride, n_attrs;
  int attr[8][4]; /* loc, fmt, off, stream */
  int color_format, has_depth, samples, topology, cull, front;
  int depth_test, depth_write, depth_cmp;
  int blend, src_rgb, dst_rgb, op_rgb, src_a, dst_a, op_a;
  int ext, po;
  float po_factor, po_units;
  int n_streams;
  int stream_stride[8], stream_step[8];
} tpipe;

static wb encode_pipe(const tpipe *p) {
  wb b = {0};
  wstr(&b, "");
  wstr(&b, "");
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
  if (p->ext) {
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
  int inst, n_vb;
  int64_t vbx[8];
} tdraw;

typedef struct tpass {
  int has_cc;
  float cc[4];
  int has_cd;
  float cd;
  int vx, vy, vw, vh;
  int ext;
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

/* ---- MSL Shaders ---- */

static const char *MSL_COLOR =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct VIn { float3 pos [[attribute(0)]]; float4 col [[attribute(1)]]; };\n"
    "struct VOut { float4 pos [[position]]; float4 col; };\n"
    "vertex VOut vs_color(VIn v [[stage_in]]) { VOut o; o.pos = float4(v.pos, 1.0); o.col = v.col; return o; }\n"
    "fragment float4 fs_color(VOut v [[stage_in]]) { return v.col; }\n";

static const char *MSL_INST =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct VIn {\n"
    "  float2 pos [[attribute(0)]];\n"
    "  float4 m0 [[attribute(1)]]; float4 m1 [[attribute(2)]];\n"
    "  float4 m2 [[attribute(3)]]; float4 m3 [[attribute(4)]];\n"
    "  float4 col [[attribute(5)]];\n"
    "};\n"
    "struct VOut { float4 pos [[position]]; float4 col; };\n"
    "vertex VOut vs_inst(VIn v [[stage_in]]) {\n"
    "  float4x4 m = float4x4(v.m0, v.m1, v.m2, v.m3);\n"
    "  VOut o; o.pos = m * float4(v.pos, 0.0, 1.0); o.col = v.col; return o;\n"
    "}\n"
    "fragment float4 fs_inst(VOut v [[stage_in]]) { return v.col; }\n";

static const char *MSL_TEX =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct VIn { float2 pos [[attribute(0)]]; float2 uv [[attribute(1)]]; };\n"
    "struct VOut { float4 pos [[position]]; float2 uv; };\n"
    "struct U { float4 tint; };\n"
    "vertex VOut vs_tex(VIn v [[stage_in]]) { VOut o; o.pos = float4(v.pos, 0.0, 1.0); o.uv = v.uv; return o; }\n"
    "fragment float4 fs_tex(VOut v [[stage_in]], constant U& u [[buffer(0)]],\n"
    "                       texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
    "  return t.sample(s, v.uv) * u.tint;\n"
    "}\n";

static const char *MSL_UBO_COLOR =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct VIn { float2 pos [[attribute(0)]]; };\n"
    "struct VOut { float4 pos [[position]]; };\n"
    "struct U { float4 col; float4 extra; };\n"
    "vertex VOut vs_u(VIn v [[stage_in]]) { VOut o; o.pos = float4(v.pos, 0.0, 1.0); return o; }\n"
    "fragment float4 fs_u(VOut v [[stage_in]], constant U& u [[buffer(0)]]) { return u.col + u.extra; }\n";

static const char *MSL_UBO_MID =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct VIn { float2 pos [[attribute(0)]]; };\n"
    "struct VOut { float4 pos [[position]]; };\n"
    "struct U3 { float4 pre; float4 mid; float4 suf; };\n"
    "vertex VOut vs_u3(VIn v [[stage_in]]) { VOut o; o.pos = float4(v.pos, 0.0, 1.0); return o; }\n"
    "fragment float4 fs_u3(VOut v [[stage_in]], constant U3& u [[buffer(0)]]) { return u.pre + u.mid + u.suf; }\n";

static tpipe make_color_tpipe(int color_fmt, int has_depth, int samples) {
  tpipe p;
  memset(&p, 0, sizeof p);
  p.msl = MSL_COLOR;
  p.msl_vs = "vs_color";
  p.msl_fs = "fs_color";
  p.stride = 28;
  p.n_attrs = 2;
  p.attr[0][0] = 0, p.attr[0][1] = PION_GPU_VF_FLOAT32X3, p.attr[0][2] = 0;
  p.attr[1][0] = 1, p.attr[1][1] = PION_GPU_VF_FLOAT32X4, p.attr[1][2] = 12;
  p.color_format = color_fmt;
  p.has_depth = has_depth;
  p.samples = samples;
  p.depth_test = has_depth;
  p.depth_write = has_depth;
  p.depth_cmp = PION_GPU_CMP_LESS;
  p.src_rgb = p.src_a = PION_GPU_BLEND_ONE;
  return p;
}

static tpipe make_inst_tpipe(int color_fmt) {
  tpipe p;
  memset(&p, 0, sizeof p);
  p.msl = MSL_INST;
  p.msl_vs = "vs_inst";
  p.msl_fs = "fs_inst";
  p.stride = 8;
  p.n_attrs = 6;
  p.attr[0][0] = 0, p.attr[0][1] = PION_GPU_VF_FLOAT32X2, p.attr[0][2] = 0, p.attr[0][3] = 0;
  for (int i = 0; i < 5; i++) {
    p.attr[i + 1][0] = i + 1;
    p.attr[i + 1][1] = PION_GPU_VF_FLOAT32X4;
    p.attr[i + 1][2] = i * 16;
    p.attr[i + 1][3] = 1;
  }
  p.color_format = color_fmt;
  p.samples = 1;
  p.depth_cmp = PION_GPU_CMP_LESS;
  p.src_rgb = p.src_a = PION_GPU_BLEND_ONE;
  p.ext = 1;
  p.n_streams = 2;
  p.stream_stride[0] = 8, p.stream_step[0] = PION_GPU_STEP_VERTEX;
  p.stream_stride[1] = 80, p.stream_step[1] = PION_GPU_STEP_INSTANCE;
  return p;
}

static tpipe make_tex_tpipe(int color_fmt) {
  tpipe p;
  memset(&p, 0, sizeof p);
  p.msl = MSL_TEX;
  p.msl_vs = "vs_tex";
  p.msl_fs = "fs_tex";
  p.n_ub = 1, p.ub_slot[0] = 0, p.ub_name[0] = "_U_frame";
  p.n_tb = 1, p.tb_tex[0] = 0, p.tb_samp[0] = 0, p.tb_name[0] = "u_tex";
  p.stride = 16;
  p.n_attrs = 2;
  p.attr[0][0] = 0, p.attr[0][1] = PION_GPU_VF_FLOAT32X2, p.attr[0][2] = 0;
  p.attr[1][0] = 1, p.attr[1][1] = PION_GPU_VF_FLOAT32X2, p.attr[1][2] = 8;
  p.color_format = color_fmt;
  p.samples = 1;
  p.depth_cmp = PION_GPU_CMP_LESS;
  p.src_rgb = p.src_a = PION_GPU_BLEND_ONE;
  return p;
}

static tpipe make_ubo_tpipe(int color_fmt) {
  tpipe p;
  memset(&p, 0, sizeof p);
  p.msl = MSL_UBO_COLOR;
  p.msl_vs = "vs_u";
  p.msl_fs = "fs_u";
  p.n_ub = 1, p.ub_slot[0] = 0, p.ub_name[0] = "_U_col";
  p.stride = 8;
  p.n_attrs = 1;
  p.attr[0][0] = 0, p.attr[0][1] = PION_GPU_VF_FLOAT32X2, p.attr[0][2] = 0;
  p.color_format = color_fmt;
  p.samples = 1;
  p.depth_cmp = PION_GPU_CMP_LESS;
  p.src_rgb = p.src_a = PION_GPU_BLEND_ONE;
  return p;
}

/* ---- Host Metal helpers ---- */

static id<MTLTexture> host_make_tex(id<MTLDevice> dev, int w, int h, MTLPixelFormat fmt,
                                    MTLTextureUsage usage, int levels) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                                width:(NSUInteger)w
                                                                               height:(NSUInteger)h
                                                                            mipmapped:levels > 1];
  td.mipmapLevelCount = (NSUInteger)levels;
  td.storageMode = MTLStorageModeShared;
  td.usage = usage;
  return [dev newTextureWithDescriptor:td];
}

static void host_read_tex(id<MTLTexture> tex, int w, int h, int bpp, unsigned char *out) {
  [tex getBytes:out
       bytesPerRow:(NSUInteger)w * (NSUInteger)bpp
        fromRegion:MTLRegionMake2D(0, 0, (NSUInteger)w, (NSUInteger)h)
       mipmapLevel:0];
}

static void swap_bgra_to_rgba(unsigned char *px, size_t npixels) {
  for (size_t i = 0; i < npixels; i++) {
    unsigned char tmp = px[i * 4 + 0];
    px[i * 4 + 0] = px[i * 4 + 2];
    px[i * 4 + 2] = tmp;
  }
}

static int64_t make_pipe(const pion_gpu_host_api *api, int64_t dev, const tpipe *tp, char **err) {
  wb b = encode_pipe(tp);
  int64_t h = api->pipeline_new(dev, b.p, (int64_t)b.n, err);
  free(b.p);
  return h;
}

static int run_host_pass(const pion_gpu_host_api *api, int64_t dev, int64_t rt, const tpass *tp,
                         const tdraw *d, int n, id<MTLCommandBuffer> cb, char **err) {
  wb b = encode_pass(tp, d, n);
  int rc = api->render_pass_host(dev, rt, b.p, (int64_t)b.n, (__bridge void *)cb, err);
  free(b.p);
  return rc;
}

/* ---- Test 1: Byte-for-byte parity with self-created device ---- */

static void test_parity_and_features(id<MTLDevice> mdev, id<MTLCommandQueue> queue,
                                     const pion_gpu_host_api *api) {
  enum { W = 32, H = 32 };
  char *err = NULL;
  pion_gpu_host_device hd = {(uint32_t)sizeof hd, PION_GPU_HOST_METAL, (__bridge void *)mdev, NULL};
  int64_t adev = api->device_adopt(&hd, &err);
  CHECK(adev > 0);
  CHECK(err == NULL);
#ifndef PION_GPU_HOST_ONLY
  int64_t sdev = pion_gpu_device_new(&err);
  CHECK(sdev > 0);
  CHECK(err == NULL);
#endif

  /* 1a. Depth triangles: near green triangle overlapping far red triangle. */
  {
    const float verts[] = {
        /* Far red triangle (z = 0.8) */
        -0.8f, -0.8f, 0.8f, 1.0f, 0.1f, 0.2f, 1.0f,
         0.8f, -0.8f, 0.8f, 1.0f, 0.1f, 0.2f, 1.0f,
         0.0f,  0.8f, 0.8f, 1.0f, 0.1f, 0.2f, 1.0f,
        /* Near green triangle (z = 0.2) */
        -0.5f, -0.5f, 0.2f, 0.1f, 0.9f, 0.3f, 1.0f,
         0.5f, -0.5f, 0.2f, 0.1f, 0.9f, 0.3f, 1.0f,
         0.0f,  0.6f, 0.2f, 0.1f, 0.9f, 0.3f, 1.0f,
    };
    id<MTLTexture> htex = host_make_tex(mdev, W, H, MTLPixelFormatBGRA8Unorm,
                                        MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1);
    pion_gpu_host_texture ht = {(uint32_t)sizeof ht, (__bridge void *)htex, W, H,
                                PION_GPU_FMT_BGRA8_UNORM, 1};
    int64_t art = api->rt_wrap(adev, &ht, PION_GPU_FMT_DEPTH32_FLOAT, 1, &err);
    tpipe atp = make_color_tpipe(PION_GPU_FMT_BGRA8_UNORM, 1, 1);
    int64_t apipe = make_pipe(api, adev, &atp, &err);
    int64_t avb = api->buffer_new(adev, PION_GPU_BUF_VERTEX, verts, (int64_t)sizeof verts, &err);
    CHECK(art > 0 && apipe > 0 && avb > 0);
    tpass ps = {1, {0.05f, 0.1f, 0.2f, 1.0f}, 1, 1.0f, 0, 0, W, H, 0};
    tdraw dr = {0};
    dr.pipe = apipe, dr.vb = avb, dr.count = 6;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    CHECK_EQ(run_host_pass(api, adev, art, &ps, &dr, 1, cb, &err), PION_GPU_OK);
    [cb commit];
    [cb waitUntilCompleted];
    unsigned char host_px[W * H * 4];
    host_read_tex(htex, W, H, 4, host_px);
    swap_bgra_to_rgba(host_px, W * H);
    /* Center pixel must be the near green triangle. */
    const unsigned char *mid = host_px + ((H / 2) * W + W / 2) * 4;
    CHECK(mid[1] > 200 && mid[0] < 40);
#ifndef PION_GPU_HOST_ONLY
    int64_t srt = pion_gpu_rt_new(sdev, W, H, PION_GPU_FMT_RGBA8_UNORM, 1, 1, &err);
    tpipe stp = make_color_tpipe(PION_GPU_FMT_RGBA8_UNORM, 1, 1);
    int64_t spipe = make_pipe(api, sdev, &stp, &err);
    int64_t svb = pion_gpu_buffer_new(sdev, PION_GPU_BUF_VERTEX, verts, (int64_t)sizeof verts, &err);
    tdraw sdr = {0};
    sdr.pipe = spipe, sdr.vb = svb, sdr.count = 6;
    wb spb = encode_pass(&ps, &sdr, 1);
    CHECK_EQ(pion_gpu_render_pass(sdev, srt, spb.p, (int64_t)spb.n, &err), PION_GPU_OK);
    free(spb.p);
    unsigned char self_px[W * H * 4];
    CHECK_EQ(pion_gpu_read_rgba8(sdev, srt, self_px, (int64_t)sizeof self_px, &err), PION_GPU_OK);
    CHECK_EQ(memcmp(host_px, self_px, sizeof host_px), 0);
    pion_gpu_buffer_destroy(sdev, svb);
    pion_gpu_pipeline_destroy(sdev, spipe);
    pion_gpu_rt_destroy(sdev, srt);
#endif
    api->buffer_destroy(adev, avb);
    api->pipeline_destroy(adev, apipe);
    api->rt_destroy(adev, art);
  }

  /* 1b. 4x MSAA + depth resolve texture on wrapped host target. */
  {
    const float verts[] = {
        -0.75f, -0.8f, 0.3f, 0.9f, 0.4f, 0.1f, 1.0f,
         0.85f, -0.6f, 0.3f, 0.9f, 0.4f, 0.1f, 1.0f,
         0.15f,  0.85f, 0.3f, 0.9f, 0.4f, 0.1f, 1.0f,
    };
    id<MTLTexture> htex = host_make_tex(mdev, W, H, MTLPixelFormatBGRA8Unorm,
                                        MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1);
    pion_gpu_host_texture ht = {(uint32_t)sizeof ht, (__bridge void *)htex, W, H,
                                PION_GPU_FMT_BGRA8_UNORM, 1};
    int64_t art = api->rt_wrap(adev, &ht, PION_GPU_FMT_DEPTH32_FLOAT, 4, &err);
    tpipe atp = make_color_tpipe(PION_GPU_FMT_BGRA8_UNORM, 1, 4);
    int64_t apipe = make_pipe(api, adev, &atp, &err);
    int64_t avb = api->buffer_new(adev, PION_GPU_BUF_VERTEX, verts, (int64_t)sizeof verts, &err);
    CHECK(art > 0 && apipe > 0 && avb > 0);
    /* Wrapped 4x target with depth also exposes a resolved depth texture on Apple3+/Mac2. */
    int64_t dtex = api->rt_depth_texture(adev, art, &err);
    CHECK(dtex > 0);
    api->texture_destroy(adev, dtex);
    tpass ps = {1, {0.0f, 0.0f, 0.0f, 1.0f}, 1, 1.0f, 0, 0, W, H, 0};
    tdraw dr = {0};
    dr.pipe = apipe, dr.vb = avb, dr.count = 3;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    CHECK_EQ(run_host_pass(api, adev, art, &ps, &dr, 1, cb, &err), PION_GPU_OK);
    [cb commit];
    [cb waitUntilCompleted];
    unsigned char host_px[W * H * 4];
    host_read_tex(htex, W, H, 4, host_px);
    swap_bgra_to_rgba(host_px, W * H);
    /* Verify MSAA produced intermediate coverage values along the diagonal edges. */
    int partial = 0;
    for (int i = 0; i < W * H; i++) {
      if (host_px[i * 4] > 10 && host_px[i * 4] < 210) {
        partial++;
      }
    }
    CHECK(partial > 0);
#ifndef PION_GPU_HOST_ONLY
    int64_t srt = pion_gpu_rt_new(sdev, W, H, PION_GPU_FMT_RGBA8_UNORM, 1, 4, &err);
    tpipe stp = make_color_tpipe(PION_GPU_FMT_RGBA8_UNORM, 1, 4);
    int64_t spipe = make_pipe(api, sdev, &stp, &err);
    int64_t svb = pion_gpu_buffer_new(sdev, PION_GPU_BUF_VERTEX, verts, (int64_t)sizeof verts, &err);
    tdraw sdr = {0};
    sdr.pipe = spipe, sdr.vb = svb, sdr.count = 3;
    wb spb = encode_pass(&ps, &sdr, 1);
    CHECK_EQ(pion_gpu_render_pass(sdev, srt, spb.p, (int64_t)spb.n, &err), PION_GPU_OK);
    free(spb.p);
    unsigned char self_px[W * H * 4];
    CHECK_EQ(pion_gpu_read_rgba8(sdev, srt, self_px, (int64_t)sizeof self_px, &err), PION_GPU_OK);
    CHECK_EQ(memcmp(host_px, self_px, sizeof host_px), 0);
    pion_gpu_buffer_destroy(sdev, svb);
    pion_gpu_pipeline_destroy(sdev, spipe);
    pion_gpu_rt_destroy(sdev, srt);
#endif
    api->buffer_destroy(adev, avb);
    api->pipeline_destroy(adev, apipe);
    api->rt_destroy(adev, art);
  }

  /* 1c. Four-instance mat4 stream. */
  {
    const float geo[] = {-0.35f, -0.35f, 0.35f, -0.35f, 0.35f, 0.35f,
                         -0.35f, -0.35f, 0.35f,  0.35f, -0.35f, 0.35f};
    const float inst[4 * 20] = {
        1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -0.5f,  0.5f, 0, 1, 1, 0, 0, 1,
        1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0,  0.5f,  0.5f, 0, 1, 0, 1, 0, 1,
        1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -0.5f, -0.5f, 0, 1, 0, 0, 1, 1,
        1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0,  0.5f, -0.5f, 0, 1, 1, 1, 0, 1,
    };
    id<MTLTexture> htex = host_make_tex(mdev, W, H, MTLPixelFormatBGRA8Unorm,
                                        MTLTextureUsageRenderTarget, 1);
    pion_gpu_host_texture ht = {(uint32_t)sizeof ht, (__bridge void *)htex, W, H,
                                PION_GPU_FMT_BGRA8_UNORM, 1};
    int64_t art = api->rt_wrap(adev, &ht, PION_GPU_FMT_NONE, 1, &err);
    tpipe atp = make_inst_tpipe(PION_GPU_FMT_BGRA8_UNORM);
    int64_t apipe = make_pipe(api, adev, &atp, &err);
    int64_t ageo = api->buffer_new(adev, PION_GPU_BUF_VERTEX, geo, (int64_t)sizeof geo, &err);
    int64_t ainst = api->buffer_new(adev, PION_GPU_BUF_VERTEX, inst, (int64_t)sizeof inst, &err);
    CHECK(art > 0 && apipe > 0 && ageo > 0 && ainst > 0);
    tpass ps = {1, {0, 0, 0, 1}, 0, 1.0f, 0, 0, W, H, 1};
    tdraw dr = {0};
    dr.pipe = apipe, dr.vb = ageo, dr.count = 6, dr.inst = 4, dr.n_vb = 2, dr.vbx[1] = ainst;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    CHECK_EQ(run_host_pass(api, adev, art, &ps, &dr, 1, cb, &err), PION_GPU_OK);
    [cb commit];
    [cb waitUntilCompleted];
    unsigned char host_px[W * H * 4];
    host_read_tex(htex, W, H, 4, host_px);
    swap_bgra_to_rgba(host_px, W * H);
    /* Top-left red, top-right green, bottom-left blue, bottom-right yellow. */
    CHECK_EQ(host_px[(8 * W + 8) * 4 + 0], 255);
    CHECK_EQ(host_px[(8 * W + 24) * 4 + 1], 255);
    CHECK_EQ(host_px[(24 * W + 8) * 4 + 2], 255);
    CHECK_EQ(host_px[(24 * W + 24) * 4 + 0], 255);
    CHECK_EQ(host_px[(24 * W + 24) * 4 + 1], 255);
#ifndef PION_GPU_HOST_ONLY
    int64_t srt = pion_gpu_rt_new(sdev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
    tpipe stp = make_inst_tpipe(PION_GPU_FMT_RGBA8_UNORM);
    int64_t spipe = make_pipe(api, sdev, &stp, &err);
    int64_t sgeo = pion_gpu_buffer_new(sdev, PION_GPU_BUF_VERTEX, geo, (int64_t)sizeof geo, &err);
    int64_t sinst = pion_gpu_buffer_new(sdev, PION_GPU_BUF_VERTEX, inst, (int64_t)sizeof inst, &err);
    tdraw sdr = {0};
    sdr.pipe = spipe, sdr.vb = sgeo, sdr.count = 6, sdr.inst = 4, sdr.n_vb = 2, sdr.vbx[1] = sinst;
    wb spb = encode_pass(&ps, &sdr, 1);
    CHECK_EQ(pion_gpu_render_pass(sdev, srt, spb.p, (int64_t)spb.n, &err), PION_GPU_OK);
    free(spb.p);
    unsigned char self_px[W * H * 4];
    CHECK_EQ(pion_gpu_read_rgba8(sdev, srt, self_px, (int64_t)sizeof self_px, &err), PION_GPU_OK);
    CHECK_EQ(memcmp(host_px, self_px, sizeof host_px), 0);
    pion_gpu_buffer_destroy(sdev, sinst);
    pion_gpu_buffer_destroy(sdev, sgeo);
    pion_gpu_pipeline_destroy(sdev, spipe);
    pion_gpu_rt_destroy(sdev, srt);
#endif
    api->buffer_destroy(adev, ainst);
    api->buffer_destroy(adev, ageo);
    api->pipeline_destroy(adev, apipe);
    api->rt_destroy(adev, art);
  }

  /* 1d. Sampling a wrapped host BGRA8 texture into a wrapped BGRA8 target. */
  {
    const float quad_uv[] = {
        -1, -1, 0, 1,  1, -1, 1, 1,  1, 1, 1, 0,
        -1, -1, 0, 1,  1,  1, 1, 0, -1, 1, 0, 0,
    };
    const float tint[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    /* 2x2 pattern in RGBA, and its BGRA twin for the host texture. */
    const unsigned char pat_rgba[16] = {
        220, 40,  10,  255,  20,  210, 60,  255,
        30,  80,  240, 255,  200, 180, 50,  255,
    };
    unsigned char pat_bgra[16];
    memcpy(pat_bgra, pat_rgba, 16);
    swap_bgra_to_rgba(pat_bgra, 4);
    id<MTLTexture> src_htex =
        host_make_tex(mdev, 2, 2, MTLPixelFormatBGRA8Unorm, MTLTextureUsageShaderRead, 1);
    [src_htex replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:pat_bgra bytesPerRow:8];
    id<MTLTexture> dst_htex =
        host_make_tex(mdev, W, H, MTLPixelFormatBGRA8Unorm, MTLTextureUsageRenderTarget, 1);
    pion_gpu_host_texture hsrc = {(uint32_t)sizeof hsrc, (__bridge void *)src_htex, 2, 2,
                                  PION_GPU_FMT_BGRA8_UNORM, 1};
    pion_gpu_host_texture hdst = {(uint32_t)sizeof hdst, (__bridge void *)dst_htex, W, H,
                                  PION_GPU_FMT_BGRA8_UNORM, 1};
    int64_t atex = api->texture_wrap(adev, &hsrc, &err);
    int64_t art = api->rt_wrap(adev, &hdst, PION_GPU_FMT_NONE, 1, &err);
    int64_t asamp = api->sampler_new(adev, PION_GPU_ADDR_CLAMP, PION_GPU_ADDR_CLAMP,
                                     PION_GPU_FILTER_NEAREST, PION_GPU_FILTER_NEAREST,
                                     PION_GPU_CMP_NONE, &err);
    tpipe atp = make_tex_tpipe(PION_GPU_FMT_BGRA8_UNORM);
    int64_t apipe = make_pipe(api, adev, &atp, &err);
    int64_t avb = api->buffer_new(adev, PION_GPU_BUF_VERTEX, quad_uv, (int64_t)sizeof quad_uv, &err);
    int64_t aub = api->buffer_new(adev, PION_GPU_BUF_UNIFORM, tint, (int64_t)sizeof tint, &err);
    CHECK(atex > 0 && art > 0 && asamp > 0 && apipe > 0 && avb > 0 && aub > 0);
    tpass ps = {1, {0, 0, 0, 1}, 0, 1.0f, 0, 0, W, H, 0};
    tdraw dr = {0};
    dr.pipe = apipe, dr.vb = avb, dr.count = 6;
    dr.n_u = 1, dr.u_slot[0] = 0, dr.u_buf[0] = aub;
    dr.n_t = 1, dr.t_slot[0] = 0, dr.s_slot[0] = 0, dr.tex[0] = atex, dr.samp[0] = asamp;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    CHECK_EQ(run_host_pass(api, adev, art, &ps, &dr, 1, cb, &err), PION_GPU_OK);
    [cb commit];
    [cb waitUntilCompleted];
    unsigned char host_px[W * H * 4];
    host_read_tex(dst_htex, W, H, 4, host_px);
    swap_bgra_to_rgba(host_px, W * H);
    CHECK_EQ(memcmp(host_px + (4 * W + 4) * 4, pat_rgba + 0, 4), 0);
    CHECK_EQ(memcmp(host_px + (4 * W + 24) * 4, pat_rgba + 4, 4), 0);
    CHECK_EQ(memcmp(host_px + (24 * W + 4) * 4, pat_rgba + 8, 4), 0);
    CHECK_EQ(memcmp(host_px + (24 * W + 24) * 4, pat_rgba + 12, 4), 0);
#ifndef PION_GPU_HOST_ONLY
    int64_t stex = pion_gpu_texture_new(sdev, 2, 2, PION_GPU_FMT_RGBA8_UNORM, 0, pat_rgba, 16, &err);
    int64_t srt = pion_gpu_rt_new(sdev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
    int64_t ssamp = pion_gpu_sampler_new(sdev, PION_GPU_ADDR_CLAMP, PION_GPU_ADDR_CLAMP,
                                         PION_GPU_FILTER_NEAREST, PION_GPU_FILTER_NEAREST,
                                         PION_GPU_CMP_NONE, &err);
    tpipe stp = make_tex_tpipe(PION_GPU_FMT_RGBA8_UNORM);
    int64_t spipe = make_pipe(api, sdev, &stp, &err);
    int64_t svb = pion_gpu_buffer_new(sdev, PION_GPU_BUF_VERTEX, quad_uv, (int64_t)sizeof quad_uv, &err);
    int64_t sub = pion_gpu_buffer_new(sdev, PION_GPU_BUF_UNIFORM, tint, (int64_t)sizeof tint, &err);
    tdraw sdr = {0};
    sdr.pipe = spipe, sdr.vb = svb, sdr.count = 6;
    sdr.n_u = 1, sdr.u_slot[0] = 0, sdr.u_buf[0] = sub;
    sdr.n_t = 1, sdr.t_slot[0] = 0, sdr.s_slot[0] = 0, sdr.tex[0] = stex, sdr.samp[0] = ssamp;
    wb spb = encode_pass(&ps, &sdr, 1);
    CHECK_EQ(pion_gpu_render_pass(sdev, srt, spb.p, (int64_t)spb.n, &err), PION_GPU_OK);
    free(spb.p);
    unsigned char self_px[W * H * 4];
    CHECK_EQ(pion_gpu_read_rgba8(sdev, srt, self_px, (int64_t)sizeof self_px, &err), PION_GPU_OK);
    CHECK_EQ(memcmp(host_px, self_px, sizeof host_px), 0);
    pion_gpu_buffer_destroy(sdev, sub);
    pion_gpu_buffer_destroy(sdev, svb);
    pion_gpu_pipeline_destroy(sdev, spipe);
    pion_gpu_sampler_destroy(sdev, ssamp);
    pion_gpu_rt_destroy(sdev, srt);
    pion_gpu_texture_destroy(sdev, stex);
#endif
    api->buffer_destroy(adev, aub);
    api->buffer_destroy(adev, avb);
    api->pipeline_destroy(adev, apipe);
    api->sampler_destroy(adev, asamp);
    api->rt_destroy(adev, art);
    api->texture_destroy(adev, atex);
  }

  /* 1e. RGBA16Float HDR wrapped host target (values > 1 and negative). */
  {
    const float verts[] = {
        -1.0f, -1.0f, 0.0f, 2.5f, -0.5f, 4.0f, 1.0f,
         1.0f, -1.0f, 0.0f, 2.5f, -0.5f, 4.0f, 1.0f,
         1.0f,  1.0f, 0.0f, 2.5f, -0.5f, 4.0f, 1.0f,
        -1.0f, -1.0f, 0.0f, 2.5f, -0.5f, 4.0f, 1.0f,
         1.0f,  1.0f, 0.0f, 2.5f, -0.5f, 4.0f, 1.0f,
        -1.0f,  1.0f, 0.0f, 2.5f, -0.5f, 4.0f, 1.0f,
    };
    id<MTLTexture> htex = host_make_tex(mdev, W, H, MTLPixelFormatRGBA16Float,
                                        MTLTextureUsageRenderTarget, 1);
    pion_gpu_host_texture ht = {(uint32_t)sizeof ht, (__bridge void *)htex, W, H,
                                PION_GPU_FMT_RGBA16_FLOAT, 1};
    int64_t art = api->rt_wrap(adev, &ht, PION_GPU_FMT_NONE, 1, &err);
    tpipe atp = make_color_tpipe(PION_GPU_FMT_RGBA16_FLOAT, 0, 1);
    int64_t apipe = make_pipe(api, adev, &atp, &err);
    int64_t avb = api->buffer_new(adev, PION_GPU_BUF_VERTEX, verts, (int64_t)sizeof verts, &err);
    CHECK(art > 0 && apipe > 0 && avb > 0);
    tpass ps = {1, {0, 0, 0, 0}, 0, 1.0f, 0, 0, W, H, 0};
    tdraw dr = {0};
    dr.pipe = apipe, dr.vb = avb, dr.count = 6;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    CHECK_EQ(run_host_pass(api, adev, art, &ps, &dr, 1, cb, &err), PION_GPU_OK);
    [cb commit];
    [cb waitUntilCompleted];
    unsigned char host_px[W * H * 8];
    host_read_tex(htex, W, H, 8, host_px);
    /* IEEE binary16: 2.5 = 0x4100, -0.5 = 0xB800, 4.0 = 0x4400, 1.0 = 0x3C00. */
    uint16_t h0[4];
    memcpy(h0, host_px, 8);
    CHECK_EQ(h0[0], 0x4100);
    CHECK_EQ(h0[1], 0xB800);
    CHECK_EQ(h0[2], 0x4400);
    CHECK_EQ(h0[3], 0x3C00);
#ifndef PION_GPU_HOST_ONLY
    int64_t srt = pion_gpu_rt_new(sdev, W, H, PION_GPU_FMT_RGBA16_FLOAT, 0, 1, &err);
    int64_t spipe = make_pipe(api, sdev, &atp, &err);
    int64_t svb = pion_gpu_buffer_new(sdev, PION_GPU_BUF_VERTEX, verts, (int64_t)sizeof verts, &err);
    tdraw sdr = {0};
    sdr.pipe = spipe, sdr.vb = svb, sdr.count = 6;
    wb spb = encode_pass(&ps, &sdr, 1);
    CHECK_EQ(pion_gpu_render_pass(sdev, srt, spb.p, (int64_t)spb.n, &err), PION_GPU_OK);
    free(spb.p);
    unsigned char self_px[W * H * 8];
    CHECK_EQ(pion_gpu_read_rgba16f(sdev, srt, self_px, (int64_t)sizeof self_px, &err), PION_GPU_OK);
    CHECK_EQ(memcmp(host_px, self_px, sizeof host_px), 0);
    pion_gpu_buffer_destroy(sdev, svb);
    pion_gpu_pipeline_destroy(sdev, spipe);
    pion_gpu_rt_destroy(sdev, srt);
#endif
    api->buffer_destroy(adev, avb);
    api->pipeline_destroy(adev, apipe);
    api->rt_destroy(adev, art);
  }

  /* 1f. Adopted device: batch pipelines (library cache), self-created RT (first-pass forced
   * clear without a queue), and CPU-uploaded texture (replaceRegion without a queue). */
  {
    tpipe tp0 = make_color_tpipe(PION_GPU_FMT_RGBA8_UNORM, 0, 1);
    tpipe tp1 = make_color_tpipe(PION_GPU_FMT_BGRA8_UNORM, 0, 1);
    wb b0 = encode_pipe(&tp0), b1 = encode_pipe(&tp1);
    wb batch = {0};
    w32(&batch, 2);
    w32(&batch, (int32_t)b0.n);
    wb_put(&batch, b0.p, b0.n);
    w32(&batch, (int32_t)b1.n);
    wb_put(&batch, b1.p, b1.n);
    int64_t pipes[2] = {0, 0};
    int32_t fi = -99;
    CHECK_EQ(api->pipelines_new(adev, batch.p, (int64_t)batch.n, pipes, 2, &fi, &err), 2);
    CHECK(pipes[0] > 0 && pipes[1] > 0);
    free(batch.p);
    free(b0.p);
    free(b1.p);

    /* Self-created RT on adopted device (no clear in pass -> forced clear to 0) + uploaded tex. */
    const unsigned char red4[16] = {255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255};
    int64_t utex = api->texture_new(adev, 2, 2, PION_GPU_FMT_RGBA8_UNORM, 0, red4, 16, &err);
    CHECK(utex > 0);
    /* Mipmapped upload on adopted device is Unsupported (needs a command buffer). */
    CHECK_EQ(api->texture_new(adev, 2, 2, PION_GPU_FMT_RGBA8_UNORM, 1, red4, 16, &err),
             PION_GPU_E_UNSUPPORTED);
    drop_err(&err);

    int64_t owned_rt = api->rt_new_ex(adev, 8, 8, PION_GPU_FMT_RGBA8_UNORM, PION_GPU_FMT_NONE, 1, 0, &err);
    int64_t owned_tex = api->rt_texture(adev, owned_rt, &err);
    CHECK(owned_rt > 0 && owned_tex > 0);
    id<MTLTexture> dst_htex =
        host_make_tex(mdev, 8, 8, MTLPixelFormatBGRA8Unorm, MTLTextureUsageRenderTarget, 1);
    pion_gpu_host_texture hdst = {(uint32_t)sizeof hdst, (__bridge void *)dst_htex, 8, 8,
                                  PION_GPU_FMT_BGRA8_UNORM, 1};
    int64_t wrt = api->rt_wrap(adev, &hdst, PION_GPU_FMT_NONE, 1, &err);
    const float quad_uv[] = {-1, -1, 0, 1, 1, -1, 1, 1, 1, 1, 1, 0,
                             -1, -1, 0, 1, 1,  1, 1, 0, -1, 1, 0, 0};
    const float tint[4] = {1, 1, 1, 1};
    int64_t vb = api->buffer_new(adev, PION_GPU_BUF_VERTEX, quad_uv, (int64_t)sizeof quad_uv, &err);
    int64_t ub = api->buffer_new(adev, PION_GPU_BUF_UNIFORM, tint, (int64_t)sizeof tint, &err);
    int64_t samp = api->sampler_new(adev, 0, 0, PION_GPU_FILTER_NEAREST, PION_GPU_FILTER_NEAREST, 0, &err);
    tpipe ttp = make_tex_tpipe(PION_GPU_FMT_BGRA8_UNORM);
    int64_t tpipe_h = make_pipe(api, adev, &ttp, &err);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    /* Pass 1: empty pass with has_clear_color=0 into owned_rt -> forced clear to (0,0,0,0). */
    tpass ps1 = {0, {0, 0, 0, 0}, 0, 1.0f, 0, 0, 8, 8, 0};
    CHECK_EQ(run_host_pass(api, adev, owned_rt, &ps1, NULL, 0, cb, &err), PION_GPU_OK);
    /* Pass 2: sample uploaded red texture into wrt. */
    tpass ps2 = {1, {0, 0, 0, 1}, 0, 1.0f, 0, 0, 8, 8, 0};
    tdraw dr = {0};
    dr.pipe = tpipe_h, dr.vb = vb, dr.count = 6;
    dr.n_u = 1, dr.u_slot[0] = 0, dr.u_buf[0] = ub;
    dr.n_t = 1, dr.t_slot[0] = 0, dr.s_slot[0] = 0, dr.tex[0] = utex, dr.samp[0] = samp;
    CHECK_EQ(run_host_pass(api, adev, wrt, &ps2, &dr, 1, cb, &err), PION_GPU_OK);
    [cb commit];
    [cb waitUntilCompleted];
    unsigned char px[8 * 8 * 4];
    host_read_tex(dst_htex, 8, 8, 4, px);
    swap_bgra_to_rgba(px, 64);
    CHECK_EQ(px[0], 255);
    CHECK_EQ(px[1], 0);
    CHECK_EQ(px[2], 0);
    CHECK_EQ(px[3], 255);

    api->pipeline_destroy(adev, tpipe_h);
    api->pipeline_destroy(adev, pipes[0]);
    api->pipeline_destroy(adev, pipes[1]);
    api->sampler_destroy(adev, samp);
    api->buffer_destroy(adev, ub);
    api->buffer_destroy(adev, vb);
    api->rt_destroy(adev, wrt);
    api->rt_destroy(adev, owned_rt);
    api->texture_destroy(adev, utex);
  }

  CHECK(err == NULL);
#ifndef PION_GPU_HOST_ONLY
  pion_gpu_device_close(sdev);
#endif
  api->device_close(adev);
}

/* ---- Test 2: Multi-frame no-wait uniform updates (buffer renaming) ---- */

static void test_nowait_uniform_renaming(id<MTLDevice> mdev, id<MTLCommandQueue> queue,
                                         const pion_gpu_host_api *api) {
  enum { N = 48, W = 16, H = 16 };
  char *err = NULL;
  pion_gpu_host_device hd = {(uint32_t)sizeof hd, PION_GPU_HOST_METAL, (__bridge void *)mdev, NULL};
  int64_t dev = api->device_adopt(&hd, &err);
  CHECK(dev > 0);
  tpipe tp = make_ubo_tpipe(PION_GPU_FMT_BGRA8_UNORM);
  int64_t pipe = make_pipe(api, dev, &tp, &err);
  const float quad[] = {-1, -1, 1, -1, 1, 1, -1, -1, 1, 1, -1, 1};
  int64_t vb = api->buffer_new(dev, PION_GPU_BUF_VERTEX, quad, (int64_t)sizeof quad, &err);
  float init_u[8] = {0, 0, 0, 1, 0, 0, 0, 0};
  int64_t ub = api->buffer_new(dev, PION_GPU_BUF_UNIFORM, init_u, (int64_t)sizeof init_u, &err);
  CHECK(pipe > 0 && vb > 0 && ub > 0);

  NSMutableArray<id<MTLTexture>> *texs = [NSMutableArray arrayWithCapacity:N];
  NSMutableArray<id<MTLCommandBuffer>> *cbs = [NSMutableArray arrayWithCapacity:N];
  int64_t rts[N];
  for (int i = 0; i < N; i++) {
    id<MTLTexture> t = host_make_tex(mdev, W, H, MTLPixelFormatBGRA8Unorm,
                                     MTLTextureUsageRenderTarget, 1);
    [texs addObject:t];
    pion_gpu_host_texture ht = {(uint32_t)sizeof ht, (__bridge void *)t, W, H,
                                PION_GPU_FMT_BGRA8_UNORM, 1};
    rts[i] = api->rt_wrap(dev, &ht, PION_GPU_FMT_NONE, 1, &err);
    CHECK(rts[i] > 0);
  }

  /* Submit N frames back-to-back without waiting, updating the same uniform buffer each frame
   * (including a partial-offset update on the second vec4 to test prefix/suffix preservation). */
  for (int i = 0; i < N; i++) {
    float c0[4] = {(float)(i * 5) / 255.0f, (float)(250 - i * 5) / 255.0f, 0.0f, 1.0f};
    float c1[4] = {0.0f, 0.0f, (float)((i * 3) % 255) / 255.0f, 0.0f};
    CHECK_EQ(api->buffer_update(dev, ub, 0, c0, 16, &err), PION_GPU_OK);
    CHECK_EQ(api->buffer_update(dev, ub, 16, c1, 16, &err), PION_GPU_OK);
    tpass ps = {1, {0, 0, 0, 1}, 0, 1.0f, 0, 0, W, H, 0};
    tdraw dr = {0};
    dr.pipe = pipe, dr.vb = vb, dr.count = 6;
    dr.n_u = 1, dr.u_slot[0] = 0, dr.u_buf[0] = ub;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    CHECK_EQ(run_host_pass(api, dev, rts[i], &ps, &dr, 1, cb, &err), PION_GPU_OK);
    [cb commit]; /* intentionally DO NOT wait */
    [cbs addObject:cb];
  }

  for (int i = 0; i < N; i++) {
    [cbs[(NSUInteger)i] waitUntilCompleted];
  }

  int mismatches = 0;
  for (int i = 0; i < N; i++) {
    unsigned char px[W * H * 4];
    host_read_tex(texs[(NSUInteger)i], W, H, 4, px);
    swap_bgra_to_rgba(px, W * H);
    int want_r = i * 5;
    int want_g = 250 - i * 5;
    int want_b = (i * 3) % 255;
    int got_r = px[0], got_g = px[1], got_b = px[2];
    if (abs(got_r - want_r) > 1 || abs(got_g - want_g) > 1 || abs(got_b - want_b) > 1) {
      if (mismatches < 5) {
        fprintf(stderr, "  frame %d: got (%d,%d,%d) want (%d,%d,%d)\n", i, got_r, got_g, got_b,
                want_r, want_g, want_b);
      }
      mismatches++;
    }
  }
  CHECK_EQ(mismatches, 0);

  /* H3: Single mid-offset partial update on an in-flight buffer must copy BOTH prefix and suffix. */
  {
    tpipe tp3 = make_ubo_tpipe(PION_GPU_FMT_BGRA8_UNORM);
    tp3.msl = MSL_UBO_MID, tp3.msl_vs = "vs_u3", tp3.msl_fs = "fs_u3";
    int64_t pipe3 = make_pipe(api, dev, &tp3, &err);
    float u3_init[12] = {1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 0}; /* pre=red, mid=0, suf=blue */
    int64_t ub3 = api->buffer_new(dev, PION_GPU_BUF_UNIFORM, u3_init, (int64_t)sizeof u3_init, &err);
    CHECK(pipe3 > 0 && ub3 > 0);
    tpass ps = {1, {0, 0, 0, 1}, 0, 1.0f, 0, 0, W, H, 0};
    tdraw dr = {0};
    dr.pipe = pipe3, dr.vb = vb, dr.count = 6;
    dr.n_u = 1, dr.u_slot[0] = 0, dr.u_buf[0] = ub3;
    id<MTLCommandBuffer> cb1 = [queue commandBuffer];
    CHECK_EQ(run_host_pass(api, dev, rts[0], &ps, &dr, 1, cb1, &err), PION_GPU_OK);
    [cb1 commit]; /* marks ub3 dirty_inflight */
    /* One partial update at offset 16 (mid = green); offset 0..15 and 32..47 are untouched. */
    float mid_green[4] = {0, 1, 0, 0};
    CHECK_EQ(api->buffer_update(dev, ub3, 16, mid_green, 16, &err), PION_GPU_OK);
    id<MTLCommandBuffer> cb2 = [queue commandBuffer];
    CHECK_EQ(run_host_pass(api, dev, rts[1], &ps, &dr, 1, cb2, &err), PION_GPU_OK);
    [cb2 commit];
    [cb1 waitUntilCompleted];
    [cb2 waitUntilCompleted];
    unsigned char px1[W * H * 4], px2[W * H * 4];
    host_read_tex(texs[0], W, H, 4, px1);
    host_read_tex(texs[1], W, H, 4, px2);
    swap_bgra_to_rgba(px1, W * H);
    swap_bgra_to_rgba(px2, W * H);
    CHECK_EQ(px1[0], 255);
    CHECK_EQ(px1[1], 0);
    CHECK_EQ(px1[2], 255);
    CHECK_EQ(px2[0], 255); /* prefix preserved */
    CHECK_EQ(px2[1], 255); /* mid updated */
    CHECK_EQ(px2[2], 255); /* suffix preserved */
    api->buffer_destroy(dev, ub3);
    api->pipeline_destroy(dev, pipe3);
  }

  /* H2a: Vertex buffer no-wait renaming across N in-flight frames. */
  {
    tpipe ctp = make_color_tpipe(PION_GPU_FMT_BGRA8_UNORM, 0, 1);
    int64_t cpipe = make_pipe(api, dev, &ctp, &err);
    float vinit[6 * 7] = {0};
    int64_t dvb = api->buffer_new(dev, PION_GPU_BUF_VERTEX, vinit, (int64_t)sizeof vinit, &err);
    CHECK(cpipe > 0 && dvb > 0);
    NSMutableArray<id<MTLCommandBuffer>> *vcbs = [NSMutableArray arrayWithCapacity:N];
    for (int i = 0; i < N; i++) {
      float r = (float)(i * 5) / 255.0f, g = (float)(250 - i * 5) / 255.0f;
      const float pts[6][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, -1}, {1, 1}, {-1, 1}};
      float verts[6 * 7];
      for (int k = 0; k < 6; k++) {
        verts[k * 7 + 0] = pts[k][0], verts[k * 7 + 1] = pts[k][1], verts[k * 7 + 2] = 0.0f;
        verts[k * 7 + 3] = r, verts[k * 7 + 4] = g, verts[k * 7 + 5] = 0.0f, verts[k * 7 + 6] = 1.0f;
      }
      CHECK_EQ(api->buffer_update(dev, dvb, 0, verts, (int64_t)sizeof verts, &err), PION_GPU_OK);
      tpass ps = {1, {0, 0, 0, 1}, 0, 1.0f, 0, 0, W, H, 0};
      tdraw dr = {0};
      dr.pipe = cpipe, dr.vb = dvb, dr.count = 6;
      id<MTLCommandBuffer> cb = [queue commandBuffer];
      CHECK_EQ(run_host_pass(api, dev, rts[i], &ps, &dr, 1, cb, &err), PION_GPU_OK);
      [cb commit];
      [vcbs addObject:cb];
    }
    for (int i = 0; i < N; i++) {
      [vcbs[(NSUInteger)i] waitUntilCompleted];
    }
    int vmismatches = 0;
    for (int i = 0; i < N; i++) {
      unsigned char px[W * H * 4];
      host_read_tex(texs[(NSUInteger)i], W, H, 4, px);
      swap_bgra_to_rgba(px, W * H);
      if (abs((int)px[0] - i * 5) > 1 || abs((int)px[1] - (250 - i * 5)) > 1) {
        vmismatches++;
      }
    }
    CHECK_EQ(vmismatches, 0);
    api->buffer_destroy(dev, dvb);
    api->pipeline_destroy(dev, cpipe);
  }

  /* H2b: Index buffer no-wait renaming across N in-flight frames. */
  {
    tpipe ctp = make_color_tpipe(PION_GPU_FMT_BGRA8_UNORM, 0, 1);
    int64_t cpipe = make_pipe(api, dev, &ctp, &err);
    /* 4 full-screen quads in one VB (16 vertices): red, green, blue, yellow. */
    const float cols[4][4] = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}, {1, 1, 0, 1}};
    const float corners[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
    float verts[16 * 7];
    for (int q = 0; q < 4; q++) {
      for (int c = 0; c < 4; c++) {
        float *o = verts + (q * 4 + c) * 7;
        o[0] = corners[c][0], o[1] = corners[c][1], o[2] = 0.0f;
        memcpy(o + 3, cols[q], 16);
      }
    }
    uint16_t init_idx[6] = {0, 1, 2, 0, 2, 3};
    int64_t qvb = api->buffer_new(dev, PION_GPU_BUF_VERTEX, verts, (int64_t)sizeof verts, &err);
    int64_t qib = api->buffer_new(dev, PION_GPU_BUF_INDEX16, init_idx, (int64_t)sizeof init_idx, &err);
    CHECK(cpipe > 0 && qvb > 0 && qib > 0);
    NSMutableArray<id<MTLCommandBuffer>> *icbs = [NSMutableArray arrayWithCapacity:N];
    for (int i = 0; i < N; i++) {
      uint16_t base = (uint16_t)((i % 4) * 4);
      uint16_t idx[6] = {base, (uint16_t)(base + 1), (uint16_t)(base + 2), base,
                         (uint16_t)(base + 2), (uint16_t)(base + 3)};
      CHECK_EQ(api->buffer_update(dev, qib, 0, idx, (int64_t)sizeof idx, &err), PION_GPU_OK);
      tpass ps = {1, {0, 0, 0, 1}, 0, 1.0f, 0, 0, W, H, 0};
      tdraw dr = {0};
      dr.pipe = cpipe, dr.vb = qvb, dr.ib = qib, dr.u32 = 0, dr.count = 6;
      id<MTLCommandBuffer> cb = [queue commandBuffer];
      CHECK_EQ(run_host_pass(api, dev, rts[i], &ps, &dr, 1, cb, &err), PION_GPU_OK);
      [cb commit];
      [icbs addObject:cb];
    }
    for (int i = 0; i < N; i++) {
      [icbs[(NSUInteger)i] waitUntilCompleted];
    }
    int imismatches = 0;
    for (int i = 0; i < N; i++) {
      unsigned char px[W * H * 4];
      host_read_tex(texs[(NSUInteger)i], W, H, 4, px);
      swap_bgra_to_rgba(px, W * H);
      int q = i % 4;
      int wr = (int)(cols[q][0] * 255), wg = (int)(cols[q][1] * 255), wb_c = (int)(cols[q][2] * 255);
      if (px[0] != wr || px[1] != wg || px[2] != wb_c) {
        imismatches++;
      }
    }
    CHECK_EQ(imismatches, 0);
    api->buffer_destroy(dev, qib);
    api->buffer_destroy(dev, qvb);
    api->pipeline_destroy(dev, cpipe);
  }

  CHECK(err == NULL);
  api->device_close(dev);
}

/* ---- Test 3: Rejections before touching GPU ---- */

static void test_rejections(id<MTLDevice> mdev, id<MTLCommandQueue> queue,
                            const pion_gpu_host_api *api) {
  enum { W = 8, H = 8 };
  char *err = NULL;
  pion_gpu_host_device hd = {(uint32_t)sizeof hd, PION_GPU_HOST_METAL, (__bridge void *)mdev, NULL};
  int64_t dev = api->device_adopt(&hd, &err);
  int64_t dev2 = api->device_adopt(&hd, &err);
  CHECK(dev > 0 && dev2 > 0);

  id<MTLTexture> bgra_rw = host_make_tex(mdev, W, H, MTLPixelFormatBGRA8Unorm,
                                         MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1);
  id<MTLTexture> bgra_rt_only =
      host_make_tex(mdev, W, H, MTLPixelFormatBGRA8Unorm, MTLTextureUsageRenderTarget, 1);
  id<MTLTexture> bgra_read_only =
      host_make_tex(mdev, W, H, MTLPixelFormatBGRA8Unorm, MTLTextureUsageShaderRead, 1);
  MTLTextureDescriptor *msd =
      [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                         width:W
                                                        height:H
                                                     mipmapped:NO];
  msd.textureType = MTLTextureType2DMultisample;
  msd.sampleCount = 4;
  msd.storageMode = MTLStorageModePrivate;
  msd.usage = MTLTextureUsageRenderTarget;
  id<MTLTexture> msaa_tex = [mdev newTextureWithDescriptor:msd];

  /* Format mismatch. */
  pion_gpu_host_texture bad = {(uint32_t)sizeof bad, (__bridge void *)bgra_rw, W, H,
                               PION_GPU_FMT_RGBA8_UNORM, 1};
  CHECK_EQ(api->rt_wrap(dev, &bad, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  CHECK_EQ(api->texture_wrap(dev, &bad, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);

  /* Dimension mismatch. */
  bad.fmt = PION_GPU_FMT_BGRA8_UNORM;
  bad.w = W + 1;
  CHECK_EQ(api->rt_wrap(dev, &bad, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  CHECK_EQ(api->texture_wrap(dev, &bad, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);

  /* Mip levels mismatch. */
  bad.w = W;
  bad.levels = 2;
  CHECK_EQ(api->rt_wrap(dev, &bad, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  CHECK_EQ(api->texture_wrap(dev, &bad, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);

  /* Multisampled host texture rejected (rt_wrap borrows single-sample resolve target). */
  pion_gpu_host_texture ms_ht = {(uint32_t)sizeof ms_ht, (__bridge void *)msaa_tex, W, H,
                                 PION_GPU_FMT_BGRA8_UNORM, 1};
  CHECK_EQ(api->rt_wrap(dev, &ms_ht, PION_GPU_FMT_NONE, 4, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  CHECK_EQ(api->texture_wrap(dev, &ms_ht, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);

  /* Usage mismatches. */
  pion_gpu_host_texture ro = {(uint32_t)sizeof ro, (__bridge void *)bgra_read_only, W, H,
                              PION_GPU_FMT_BGRA8_UNORM, 1};
  CHECK_EQ(api->rt_wrap(dev, &ro, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  pion_gpu_host_texture rt_only = {(uint32_t)sizeof rt_only, (__bridge void *)bgra_rt_only, W, H,
                                   PION_GPU_FMT_BGRA8_UNORM, 1};
  CHECK_EQ(api->texture_wrap(dev, &rt_only, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  int64_t rt_nosr = api->rt_wrap(dev, &rt_only, PION_GPU_FMT_NONE, 1, &err);
  CHECK(rt_nosr > 0);
  CHECK_EQ(api->rt_texture(dev, rt_nosr, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  api->rt_destroy(dev, rt_nosr);

  /* Self-sampling via two distinct handles wrapping the same underlying id<MTLTexture>. */
  pion_gpu_host_texture rw = {(uint32_t)sizeof rw, (__bridge void *)bgra_rw, W, H,
                              PION_GPU_FMT_BGRA8_UNORM, 1};
  int64_t rt = api->rt_wrap(dev, &rw, PION_GPU_FMT_NONE, 1, &err);
  int64_t aliased_tex = api->texture_wrap(dev, &rw, &err);
  int64_t samp = api->sampler_new(dev, 0, 0, PION_GPU_FILTER_NEAREST, PION_GPU_FILTER_NEAREST, 0, &err);
  tpipe ttp = make_tex_tpipe(PION_GPU_FMT_BGRA8_UNORM);
  int64_t pipe = make_pipe(api, dev, &ttp, &err);
  const float quad_uv[] = {-1, -1, 0, 1, 1, -1, 1, 1, 1, 1, 1, 0,
                           -1, -1, 0, 1, 1,  1, 1, 0, -1, 1, 0, 0};
  const float tint[4] = {1, 1, 1, 1};
  int64_t vb = api->buffer_new(dev, PION_GPU_BUF_VERTEX, quad_uv, (int64_t)sizeof quad_uv, &err);
  int64_t ub = api->buffer_new(dev, PION_GPU_BUF_UNIFORM, tint, (int64_t)sizeof tint, &err);
  CHECK(rt > 0 && aliased_tex > 0 && samp > 0 && pipe > 0 && vb > 0 && ub > 0);

  /* Pre-fill bgra_rw with a sentinel byte so we can prove a refused pass draws nothing. */
  unsigned char sentinel[W * H * 4];
  memset(sentinel, 0x5A, sizeof sentinel);
  [bgra_rw replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:sentinel bytesPerRow:W * 4];

  tpass ps = {1, {1, 0, 0, 1}, 0, 1.0f, 0, 0, W, H, 0};
  tdraw dr = {0};
  dr.pipe = pipe, dr.vb = vb, dr.count = 6;
  dr.n_u = 1, dr.u_slot[0] = 0, dr.u_buf[0] = ub;
  dr.n_t = 1, dr.t_slot[0] = 0, dr.s_slot[0] = 0, dr.tex[0] = aliased_tex, dr.samp[0] = samp;
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  CHECK_EQ(run_host_pass(api, dev, rt, &ps, &dr, 1, cb, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);

  /* Foreign handle from dev2 rejected. */
  int64_t vb2 = api->buffer_new(dev2, PION_GPU_BUF_VERTEX, quad_uv, (int64_t)sizeof quad_uv, &err);
  CHECK(vb2 > 0);
  tdraw fdr = dr;
  fdr.vb = vb2;
  CHECK_EQ(run_host_pass(api, dev, rt, &ps, &fdr, 1, cb, &err), PION_GPU_E_INVALID_HANDLE);

  /* NULL host_cmd rejected. */
  wb empty_pass = encode_pass(&ps, NULL, 0);
  CHECK_EQ(api->render_pass_host(dev, rt, empty_pass.p, (int64_t)empty_pass.n, NULL, &err),
           PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);

  /* Already-committed host_cmd rejected. */
  [cb commit];
  [cb waitUntilCompleted];
  CHECK_EQ(api->render_pass_host(dev, rt, empty_pass.p, (int64_t)empty_pass.n, (__bridge void *)cb,
                                 &err),
           PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);

  /* Unretained-references command buffer rejected without encoding anything. */
  id<MTLCommandBuffer> ucb = [queue commandBufferWithUnretainedReferences];
  CHECK_EQ(api->render_pass_host(dev, rt, empty_pass.p, (int64_t)empty_pass.n, (__bridge void *)ucb,
                                 &err),
           PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  [ucb commit];
  [ucb waitUntilCompleted];

#ifdef PION_GPU_TESTING
  /* Misaligned u16 index copy OOM: must fail BEFORE opening the encoder (nothing cleared/drawn). */
  {
    const float cverts[] = {
        -1, -1, 0, 1, 0, 0, 1,  1, -1, 0, 1, 0, 0, 1,  1, 1, 0, 1, 0, 0, 1,
        -1, -1, 0, 1, 0, 0, 1,  1,  1, 0, 1, 0, 0, 1, -1, 1, 0, 1, 0, 0, 1,
    };
    const uint16_t idx[] = {0, 0, 1, 2};
    tpipe ctp = make_color_tpipe(PION_GPU_FMT_BGRA8_UNORM, 0, 1);
    int64_t cpipe = make_pipe(api, dev, &ctp, &err);
    int64_t cvb = api->buffer_new(dev, PION_GPU_BUF_VERTEX, cverts, (int64_t)sizeof cverts, &err);
    int64_t cib = api->buffer_new(dev, PION_GPU_BUF_INDEX16, idx, (int64_t)sizeof idx, &err);
    CHECK(cpipe > 0 && cvb > 0 && cib > 0);
    tdraw oom_draws[2] = {{0}, {0}};
    oom_draws[0].pipe = cpipe, oom_draws[0].vb = cvb, oom_draws[0].count = 6;
    oom_draws[1].pipe = cpipe, oom_draws[1].vb = cvb, oom_draws[1].ib = cib;
    oom_draws[1].u32 = 0, oom_draws[1].first = 1, oom_draws[1].count = 3; /* byte offset 2: unaligned */
    id<MTLCommandBuffer> ocb = [queue commandBuffer];
    pion_gpu_test_fail_next_index_copy();
    CHECK_EQ(run_host_pass(api, dev, rt, &ps, oom_draws, 2, ocb, &err), PION_GPU_E_OUT_OF_MEMORY);
    drop_err(&err);
    [ocb commit];
    [ocb waitUntilCompleted];
    api->buffer_destroy(dev, cib);
    api->buffer_destroy(dev, cvb);
    api->pipeline_destroy(dev, cpipe);
  }
#endif

  /* Verify sentinel untouched after all refused passes. */
  unsigned char after[W * H * 4];
  host_read_tex(bgra_rw, W, H, 4, after);
  CHECK_EQ(memcmp(sentinel, after, sizeof sentinel), 0);

  /* A: Self-sampling via a texture view (newTextureViewWithPixelFormat) and via two textures
   * backed by the same IOSurface must both be refused as aliases. */
  {
    MTLTextureDescriptor *vtd =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:W
                                                          height:H
                                                       mipmapped:NO];
    vtd.storageMode = MTLStorageModeShared;
    vtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    id<MTLTexture> base_tex = [mdev newTextureWithDescriptor:vtd];
    id<MTLTexture> view_tex = [base_tex newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
    pion_gpu_host_texture hb = {(uint32_t)sizeof hb, (__bridge void *)base_tex, W, H,
                                PION_GPU_FMT_BGRA8_UNORM, 1};
    pion_gpu_host_texture hv = {(uint32_t)sizeof hv, (__bridge void *)view_tex, W, H,
                                PION_GPU_FMT_BGRA8_UNORM, 1};
    int64_t vrt = api->rt_wrap(dev, &hb, PION_GPU_FMT_NONE, 1, &err);
    int64_t vtex = api->texture_wrap(dev, &hv, &err);
    CHECK(vrt > 0 && vtex > 0);
    tdraw vdr = dr;
    vdr.tex[0] = vtex;
    id<MTLCommandBuffer> vcb = [queue commandBuffer];
    CHECK_EQ(run_host_pass(api, dev, vrt, &ps, &vdr, 1, vcb, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    api->texture_destroy(dev, vtex);
    api->rt_destroy(dev, vrt);

    NSDictionary *io_props = @{
      (__bridge NSString *)kIOSurfaceWidth : @(W),
      (__bridge NSString *)kIOSurfaceHeight : @(H),
      (__bridge NSString *)kIOSurfaceBytesPerElement : @(4),
      (__bridge NSString *)kIOSurfacePixelFormat : @(0x42475241u), /* 'BGRA' */
    };
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)io_props);
    CHECK(surf != NULL);
    if (surf) {
      MTLTextureDescriptor *itd =
          [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                             width:W
                                                            height:H
                                                         mipmapped:NO];
      itd.storageMode = MTLStorageModeShared;
      itd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
      id<MTLTexture> io_a = [mdev newTextureWithDescriptor:itd iosurface:surf plane:0];
      id<MTLTexture> io_b = [mdev newTextureWithDescriptor:itd iosurface:surf plane:0];
      CHECK(io_a != nil && io_b != nil && io_a != io_b);
      pion_gpu_host_texture ha = {(uint32_t)sizeof ha, (__bridge void *)io_a, W, H,
                                  PION_GPU_FMT_BGRA8_UNORM, 1};
      pion_gpu_host_texture hio = {(uint32_t)sizeof hio, (__bridge void *)io_b, W, H,
                                   PION_GPU_FMT_BGRA8_UNORM, 1};
      int64_t iort = api->rt_wrap(dev, &ha, PION_GPU_FMT_NONE, 1, &err);
      int64_t iotex = api->texture_wrap(dev, &hio, &err);
      CHECK(iort > 0 && iotex > 0);
      tdraw idr = dr;
      idr.tex[0] = iotex;
      id<MTLCommandBuffer> icb = [queue commandBuffer];
      CHECK_EQ(run_host_pass(api, dev, iort, &ps, &idr, 1, icb, &err), PION_GPU_E_INVALID_ARGUMENT);
      CHECK(err != NULL && strstr(err, "shares backing storage") != NULL);
      drop_err(&err);
      api->texture_destroy(dev, iotex);
      api->rt_destroy(dev, iort);
      CFRelease(surf);
    }

    /* Multi-plane IOSurface: two textures on DIFFERENT planes (plane 0 vs plane 1) do NOT alias. */
    {
      NSUInteger plane_bpr = 64;
      NSUInteger plane_sz = plane_bpr * H;
      NSDictionary *p0 = @{
        (__bridge NSString *)kIOSurfacePlaneWidth : @(W),
        (__bridge NSString *)kIOSurfacePlaneHeight : @(H),
        (__bridge NSString *)kIOSurfacePlaneBytesPerElement : @(4),
        (__bridge NSString *)kIOSurfacePlaneBytesPerRow : @(plane_bpr),
        (__bridge NSString *)kIOSurfacePlaneOffset : @(0),
        (__bridge NSString *)kIOSurfacePlaneSize : @(plane_sz),
      };
      NSDictionary *p1 = @{
        (__bridge NSString *)kIOSurfacePlaneWidth : @(W),
        (__bridge NSString *)kIOSurfacePlaneHeight : @(H),
        (__bridge NSString *)kIOSurfacePlaneBytesPerElement : @(4),
        (__bridge NSString *)kIOSurfacePlaneBytesPerRow : @(plane_bpr),
        (__bridge NSString *)kIOSurfacePlaneOffset : @(plane_sz),
        (__bridge NSString *)kIOSurfacePlaneSize : @(plane_sz),
      };
      NSDictionary *mp_props = @{
        (__bridge NSString *)kIOSurfaceWidth : @(W),
        (__bridge NSString *)kIOSurfaceHeight : @(H),
        (__bridge NSString *)kIOSurfaceAllocSize : @(plane_sz * 2),
        (__bridge NSString *)kIOSurfacePlaneInfo : @[ p0, p1 ],
      };
      IOSurfaceRef msurf = IOSurfaceCreate((__bridge CFDictionaryRef)mp_props);
      CHECK(msurf != NULL);
      if (msurf) {
        MTLTextureDescriptor *itd =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:W
                                                              height:H
                                                           mipmapped:NO];
        itd.storageMode = MTLStorageModeShared;
        itd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> io_p0 = [mdev newTextureWithDescriptor:itd iosurface:msurf plane:0];
        id<MTLTexture> io_p1 = [mdev newTextureWithDescriptor:itd iosurface:msurf plane:1];
        CHECK(io_p0 != nil && io_p1 != nil && io_p0.iosurface == io_p1.iosurface &&
              io_p0.iosurfacePlane == 0 && io_p1.iosurfacePlane == 1);
        pion_gpu_host_texture hp0 = {(uint32_t)sizeof hp0, (__bridge void *)io_p0, W, H,
                                     PION_GPU_FMT_BGRA8_UNORM, 1};
        pion_gpu_host_texture hp1 = {(uint32_t)sizeof hp1, (__bridge void *)io_p1, W, H,
                                     PION_GPU_FMT_BGRA8_UNORM, 1};
        int64_t rt_p0 = api->rt_wrap(dev, &hp0, PION_GPU_FMT_NONE, 1, &err);
        int64_t tex_p1 = api->texture_wrap(dev, &hp1, &err);
        CHECK(rt_p0 > 0 && tex_p1 > 0);
        tdraw mpdr = dr;
        mpdr.tex[0] = tex_p1;
        id<MTLCommandBuffer> mpcb = [queue commandBuffer];
        CHECK_EQ(run_host_pass(api, dev, rt_p0, &ps, &mpdr, 1, mpcb, &err), PION_GPU_OK);
        [mpcb commit];
        [mpcb waitUntilCompleted];
        api->texture_destroy(dev, tex_p1);
        api->rt_destroy(dev, rt_p0);
        CFRelease(msurf);
      }
    }

    /* Same MTLBuffer: disjoint byte ranges must be ACCEPTED; exact and partial overlaps REFUSED. */
    NSUInteger align = [mdev minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatBGRA8Unorm];
    if (align < 256) {
      align = 256;
    }
    NSUInteger bpr = ((W * 4 + align - 1) / align) * align;
    NSUInteger sz = bpr * H;
    id<MTLBuffer> shared_buf = [mdev newBufferWithLength:sz * 2 options:MTLResourceStorageModeShared];
    MTLTextureDescriptor *btd =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:W
                                                          height:H
                                                       mipmapped:NO];
    btd.storageMode = MTLStorageModeShared;
    btd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> bt_a = [shared_buf newTextureWithDescriptor:btd offset:0 bytesPerRow:bpr];
    id<MTLTexture> bt_disjoint = [shared_buf newTextureWithDescriptor:btd offset:sz bytesPerRow:bpr];
    id<MTLTexture> bt_overlap = [shared_buf newTextureWithDescriptor:btd offset:0 bytesPerRow:bpr];
    id<MTLTexture> bt_partial =
        [shared_buf newTextureWithDescriptor:btd offset:bpr * (H / 2) bytesPerRow:bpr];
    CHECK(bt_a != nil && bt_disjoint != nil && bt_overlap != nil && bt_partial != nil);
    pion_gpu_host_texture h_bta = {(uint32_t)sizeof h_bta, (__bridge void *)bt_a, W, H,
                                   PION_GPU_FMT_BGRA8_UNORM, 1};
    pion_gpu_host_texture h_btd = {(uint32_t)sizeof h_btd, (__bridge void *)bt_disjoint, W, H,
                                   PION_GPU_FMT_BGRA8_UNORM, 1};
    pion_gpu_host_texture h_bto = {(uint32_t)sizeof h_bto, (__bridge void *)bt_overlap, W, H,
                                   PION_GPU_FMT_BGRA8_UNORM, 1};
    pion_gpu_host_texture h_btp = {(uint32_t)sizeof h_btp, (__bridge void *)bt_partial, W, H,
                                   PION_GPU_FMT_BGRA8_UNORM, 1};
    int64_t brt = api->rt_wrap(dev, &h_bta, PION_GPU_FMT_NONE, 1, &err);
    int64_t btex_dis = api->texture_wrap(dev, &h_btd, &err);
    int64_t btex_ovl = api->texture_wrap(dev, &h_bto, &err);
    int64_t btex_part = api->texture_wrap(dev, &h_btp, &err);
    CHECK(brt > 0 && btex_dis > 0 && btex_ovl > 0 && btex_part > 0);
    tdraw bdr = dr;
    bdr.tex[0] = btex_dis;
    id<MTLCommandBuffer> bcb1 = [queue commandBuffer];
    CHECK_EQ(run_host_pass(api, dev, brt, &ps, &bdr, 1, bcb1, &err), PION_GPU_OK);
    [bcb1 commit];
    [bcb1 waitUntilCompleted];
    bdr.tex[0] = btex_ovl;
    id<MTLCommandBuffer> bcb2 = [queue commandBuffer];
    CHECK_EQ(run_host_pass(api, dev, brt, &ps, &bdr, 1, bcb2, &err), PION_GPU_E_INVALID_ARGUMENT);
    CHECK(err != NULL && strstr(err, "shares backing storage") != NULL);
    drop_err(&err);
    bdr.tex[0] = btex_part;
    id<MTLCommandBuffer> bcb3 = [queue commandBuffer];
    CHECK_EQ(run_host_pass(api, dev, brt, &ps, &bdr, 1, bcb3, &err), PION_GPU_E_INVALID_ARGUMENT);
    CHECK(err != NULL && strstr(err, "shares backing storage") != NULL);
    drop_err(&err);
    api->texture_destroy(dev, btex_part);
    api->texture_destroy(dev, btex_ovl);
    api->texture_destroy(dev, btex_dis);
    api->rt_destroy(dev, brt);
  }

  /* B: Passing a wrong-protocol ObjC object (id<MTLBuffer>) must return InvalidArgument, not crash. */
  {
    id<MTLBuffer> wrong = [mdev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    pion_gpu_host_device bad_dev = {(uint32_t)sizeof bad_dev, PION_GPU_HOST_METAL,
                                    (__bridge void *)wrong, NULL};
    CHECK_EQ(api->device_adopt(&bad_dev, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    pion_gpu_host_texture bad_tex = {(uint32_t)sizeof bad_tex, (__bridge void *)wrong, W, H,
                                     PION_GPU_FMT_BGRA8_UNORM, 1};
    CHECK_EQ(api->texture_wrap(dev, &bad_tex, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    CHECK_EQ(api->rt_wrap(dev, &bad_tex, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    CHECK_EQ(api->render_pass_host(dev, rt, empty_pass.p, (int64_t)empty_pass.n,
                                   (__bridge void *)wrong, &err),
             PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
  }

  /* C: Memoryless and untracked host textures must be rejected by both rt_wrap and texture_wrap. */
  {
    MTLTextureDescriptor *mld =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:W
                                                          height:H
                                                       mipmapped:NO];
    mld.storageMode = MTLStorageModeMemoryless;
    mld.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> ml_tex = [mdev newTextureWithDescriptor:mld];
    if (ml_tex) {
      pion_gpu_host_texture hml = {(uint32_t)sizeof hml, (__bridge void *)ml_tex, W, H,
                                   PION_GPU_FMT_BGRA8_UNORM, 1};
      CHECK_EQ(api->rt_wrap(dev, &hml, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
      drop_err(&err);
      CHECK_EQ(api->texture_wrap(dev, &hml, &err), PION_GPU_E_INVALID_ARGUMENT);
      drop_err(&err);
    }
    MTLTextureDescriptor *utd =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:W
                                                          height:H
                                                       mipmapped:NO];
    utd.storageMode = MTLStorageModeShared;
    utd.hazardTrackingMode = MTLHazardTrackingModeUntracked;
    utd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> ut_tex = [mdev newTextureWithDescriptor:utd];
    CHECK(ut_tex != nil);
    pion_gpu_host_texture hut = {(uint32_t)sizeof hut, (__bridge void *)ut_tex, W, H,
                                 PION_GPU_FMT_BGRA8_UNORM, 1};
    CHECK_EQ(api->rt_wrap(dev, &hut, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    CHECK_EQ(api->texture_wrap(dev, &hut, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
  }

  /* D & E: Fail-closed struct_size (zero trailing bytes accepted, non-zero trailing rejected
   * with Unsupported, > MAX rejected with InvalidArgument) + device_caps zeroing trailing bytes. */
  {
    struct {
      pion_gpu_host_device base;
      uint64_t future_field;
    } big_hd = {{(uint32_t)sizeof big_hd, PION_GPU_HOST_METAL, (__bridge void *)mdev, NULL}, 0};
    int64_t big_dev = api->device_adopt(&big_hd.base, &err);
    CHECK(big_dev > 0);
    big_hd.future_field = 0xDEADBEEF;
    CHECK_EQ(api->device_adopt(&big_hd.base, &err), PION_GPU_E_UNSUPPORTED);
    drop_err(&err);
    big_hd.base.struct_size = PION_GPU_HOST_MAX_STRUCT_SIZE + 1;
    CHECK_EQ(api->device_adopt(&big_hd.base, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);

    struct {
      pion_gpu_host_texture base;
      uint64_t future_field;
    } big_ht = {{(uint32_t)sizeof big_ht, (__bridge void *)bgra_rw, W, H, PION_GPU_FMT_BGRA8_UNORM, 1}, 0};
    int64_t big_rt = api->rt_wrap(big_dev, &big_ht.base, PION_GPU_FMT_NONE, 1, &err);
    int64_t big_tex = api->texture_wrap(big_dev, &big_ht.base, &err);
    CHECK(big_rt > 0 && big_tex > 0);
    big_ht.future_field = 42;
    CHECK_EQ(api->rt_wrap(big_dev, &big_ht.base, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_UNSUPPORTED);
    drop_err(&err);
    CHECK_EQ(api->texture_wrap(big_dev, &big_ht.base, &err), PION_GPU_E_UNSUPPORTED);
    drop_err(&err);

    struct {
      pion_gpu_host_caps base;
      uint64_t tail;
    } big_caps = {{(uint32_t)sizeof big_caps, 0, 0, 0, 0, 0, 0}, 0x1122334455667788ULL};
    CHECK_EQ(api->device_caps(big_dev, &big_caps.base, &err), PION_GPU_OK);
    CHECK(big_caps.base.max_texture_dim >= 4096);
    CHECK_EQ(big_caps.base.msaa_4x, 1);
    CHECK_EQ(big_caps.base.float_targets, 1);
    CHECK_EQ(big_caps.base.float_msaa, 1);
    CHECK_EQ(big_caps.base.depth_resolve_4x, 1);
    CHECK_EQ(big_caps.base.bgra8_targets, 1);
    CHECK_EQ(big_caps.tail, 0); /* output trailing bytes must be zeroed */

    pion_gpu_host_caps small_caps = {PION_GPU_HOST_CAPS_V1_SIZE - 1, 0, 0, 0, 0, 0, 0};
    CHECK_EQ(api->device_caps(big_dev, &small_caps, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    small_caps.struct_size = PION_GPU_HOST_MAX_STRUCT_SIZE + 1;
    CHECK_EQ(api->device_caps(big_dev, &small_caps, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    api->device_close(big_dev);
  }

  /* Enforced clear for wrapped targets' internal attachments (4x MSAA and depth); 1x color-only
   * wrapped target preserves host texture contents when clear_color is omitted. */
  {
    tpass nocl = {0, {0, 0, 0, 0}, 0, 1.0f, 0, 0, W, H, 0};
    tpass clear_c_only = {1, {0, 0, 0, 1}, 0, 1.0f, 0, 0, W, H, 0};
    tpass clear_d_only = {0, {0, 0, 0, 0}, 1, 1.0f, 0, 0, W, H, 0};
    tpass clear_both = {1, {0, 0, 0, 1}, 1, 1.0f, 0, 0, W, H, 0};

    /* 4x color-only wrapped target: omitting clear_color must be refused. */
    int64_t wrt4_nodepth = api->rt_wrap(dev, &rw, PION_GPU_FMT_NONE, 4, &err);
    CHECK(wrt4_nodepth > 0);
    id<MTLCommandBuffer> cb_e1 = [queue commandBuffer];
    CHECK_EQ(run_host_pass(api, dev, wrt4_nodepth, &nocl, NULL, 0, cb_e1, &err),
             PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    CHECK_EQ(run_host_pass(api, dev, wrt4_nodepth, &clear_c_only, NULL, 0, cb_e1, &err), PION_GPU_OK);
    [cb_e1 commit];
    [cb_e1 waitUntilCompleted];
    api->rt_destroy(dev, wrt4_nodepth);

    /* 1x + depth wrapped target: omitting clear_depth must be refused. */
    int64_t wrt1_depth = api->rt_wrap(dev, &rw, PION_GPU_FMT_DEPTH32_FLOAT, 1, &err);
    CHECK(wrt1_depth > 0);
    id<MTLCommandBuffer> cb_e2 = [queue commandBuffer];
    CHECK_EQ(run_host_pass(api, dev, wrt1_depth, &clear_c_only, NULL, 0, cb_e2, &err),
             PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    CHECK_EQ(run_host_pass(api, dev, wrt1_depth, &clear_d_only, NULL, 0, cb_e2, &err), PION_GPU_OK);
    [cb_e2 commit];
    [cb_e2 waitUntilCompleted];
    api->rt_destroy(dev, wrt1_depth);

    /* 4x + depth wrapped target: must have BOTH clear_color and clear_depth. */
    int64_t wrt4_depth = api->rt_wrap(dev, &rw, PION_GPU_FMT_DEPTH32_FLOAT, 4, &err);
    CHECK(wrt4_depth > 0);
    id<MTLCommandBuffer> cb_e3 = [queue commandBuffer];
    CHECK_EQ(run_host_pass(api, dev, wrt4_depth, &clear_c_only, NULL, 0, cb_e3, &err),
             PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    CHECK_EQ(run_host_pass(api, dev, wrt4_depth, &clear_d_only, NULL, 0, cb_e3, &err),
             PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    CHECK_EQ(run_host_pass(api, dev, wrt4_depth, &clear_both, NULL, 0, cb_e3, &err), PION_GPU_OK);
    [cb_e3 commit];
    [cb_e3 waitUntilCompleted];
    api->rt_destroy(dev, wrt4_depth);

    /* 1x color-only wrapped target: omitting clear_color preserves existing host contents. */
    [bgra_rw replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:sentinel bytesPerRow:W * 4];
    id<MTLCommandBuffer> cb_e4 = [queue commandBuffer];
    CHECK_EQ(run_host_pass(api, dev, rt, &nocl, NULL, 0, cb_e4, &err), PION_GPU_OK);
    [cb_e4 commit];
    [cb_e4 waitUntilCompleted];
    host_read_tex(bgra_rw, W, H, 4, after);
    CHECK_EQ(memcmp(sentinel, after, sizeof sentinel), 0);
  }

#ifdef PION_GPU_TESTING
  /* H1: Self-created RT on adopted device forces Clear on pass 1 (2) and uses Load on pass 2 (1);
   * wrapped 1x color-only uses Load (1) when clear_color is omitted. */
  {
    int64_t owned = api->rt_new_ex(dev, W, H, PION_GPU_FMT_RGBA8_UNORM, PION_GPU_FMT_DEPTH32_FLOAT, 1, 0, &err);
    CHECK(owned > 0);
    tpass nocl = {0, {0, 0, 0, 0}, 0, 1.0f, 0, 0, W, H, 0};
    int cl = 0, dl = 0;
    id<MTLCommandBuffer> cb_a = [queue commandBuffer];
    CHECK_EQ(run_host_pass(api, dev, owned, &nocl, NULL, 0, cb_a, &err), PION_GPU_OK);
    pion_gpu_test_last_load_actions(&cl, &dl);
    CHECK_EQ(cl, 2); /* Clear */
    CHECK_EQ(dl, 2); /* Clear */
    CHECK_EQ(run_host_pass(api, dev, owned, &nocl, NULL, 0, cb_a, &err), PION_GPU_OK);
    pion_gpu_test_last_load_actions(&cl, &dl);
    CHECK_EQ(cl, 1); /* Load */
    CHECK_EQ(dl, 1); /* Load */
    [cb_a commit];
    [cb_a waitUntilCompleted];
    api->rt_destroy(dev, owned);

    id<MTLCommandBuffer> cb_b = [queue commandBuffer];
    CHECK_EQ(run_host_pass(api, dev, rt, &nocl, NULL, 0, cb_b, &err), PION_GPU_OK);
    pion_gpu_test_last_load_actions(&cl, &dl);
    CHECK_EQ(cl, 1); /* Load */
    CHECK_EQ(dl, 0); /* no depth */
    [cb_b commit];
    [cb_b waitUntilCompleted];
  }

  /* H4: Simulated mt.device / cb.device mismatch rejected with InvalidArgument. */
  {
    pion_gpu_test_force_device_mismatch();
    CHECK_EQ(api->texture_wrap(dev, &rw, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    pion_gpu_test_force_device_mismatch();
    CHECK_EQ(api->rt_wrap(dev, &rw, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    id<MTLCommandBuffer> mcb = [queue commandBuffer];
    pion_gpu_test_force_device_mismatch();
    CHECK_EQ(api->render_pass_host(dev, rt, empty_pass.p, (int64_t)empty_pass.n,
                                   (__bridge void *)mcb, &err),
             PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
  }
#endif

  /* Sync render_pass / read_* / generate_mipmaps on adopted device return Unsupported. */
  CHECK_EQ(pion_gpu_render_pass(dev, rt, empty_pass.p, (int64_t)empty_pass.n, &err),
           PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  CHECK_EQ(pion_gpu_read_rgba8(dev, rt, after, (int64_t)sizeof after, &err), PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  CHECK_EQ(pion_gpu_read_rgba16f(dev, rt, after, (int64_t)sizeof after, &err),
           PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  CHECK_EQ(pion_gpu_texture_generate_mipmaps(dev, aliased_tex, &err), PION_GPU_E_UNSUPPORTED);
  drop_err(&err);

#ifndef PION_GPU_HOST_ONLY
  /* Host-only entry points on a self-created device return Unsupported; BGRA8 pipelines are
   * also Unsupported on self-created devices (caps.bgra8_targets == 0). */
  int64_t sdev = pion_gpu_device_new(&err);
  CHECK(sdev > 0);
  pion_gpu_host_caps scaps = {PION_GPU_HOST_CAPS_V1_SIZE, 0, 0, 0, 0, 0, 0};
  CHECK_EQ(api->device_caps(sdev, &scaps, &err), PION_GPU_OK);
  CHECK_EQ(scaps.bgra8_targets, 0);
  tpipe bgra_tp = make_color_tpipe(PION_GPU_FMT_BGRA8_UNORM, 0, 1);
  CHECK_EQ(make_pipe(api, sdev, &bgra_tp, &err), PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  CHECK_EQ(api->texture_wrap(sdev, &rw, &err), PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  CHECK_EQ(api->rt_wrap(sdev, &rw, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  int64_t srt = pion_gpu_rt_new(sdev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  id<MTLCommandBuffer> cb2 = [queue commandBuffer];
  CHECK_EQ(api->render_pass_host(sdev, srt, empty_pass.p, (int64_t)empty_pass.n,
                                 (__bridge void *)cb2, &err),
           PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  pion_gpu_device_close(sdev);
#else
  /* Under PION_GPU_HOST_ONLY, self-created devices are compiled out and return Unsupported. */
  CHECK_EQ(pion_gpu_device_new(&err), PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
#endif

  free(empty_pass.p);
  api->device_close(dev2);
  api->device_close(dev);
}

/* ---- Test 4: Lifetimes & concurrency ---- */

typedef struct race_ctx {
  const pion_gpu_host_api *api;
  int64_t dev, rt;
  id<MTLCommandQueue> queue;
  int ok;
} race_ctx;

static void *race_worker(void *arg) {
  race_ctx *c = (race_ctx *)arg;
  tpass ps = {1, {0.2f, 0.3f, 0.4f, 1.0f}, 0, 1.0f, 0, 0, 8, 8, 0};
  wb pb = encode_pass(&ps, NULL, 0);
  for (int i = 0; i < 200; i++) {
    @autoreleasepool {
      id<MTLCommandBuffer> cb = [c->queue commandBuffer];
      int rc = c->api->render_pass_host(c->dev, c->rt, pb.p, (int64_t)pb.n, (__bridge void *)cb, NULL);
      if (rc == PION_GPU_E_INVALID_HANDLE) {
        break;
      }
      if (rc != PION_GPU_OK) {
        c->ok = 0;
        break;
      }
      [cb commit];
    }
  }
  free(pb.p);
  return NULL;
}

/* ---- Pipeline jobs ---- */

#include "pion_gpu_job_test.h"

typedef struct mt_ctx {
  const pion_gpu_host_api *api;
  id<MTLDevice> dev;
  id<MTLCommandQueue> queue;
  id<MTLTexture> tex;
} mt_ctx;

static int64_t mt_adopt(void *p) {
  const mt_ctx *c = (const mt_ctx *)p;
  pion_gpu_host_device hd = {(uint32_t)sizeof hd, PION_GPU_HOST_METAL, (__bridge void *)c->dev, NULL};
  return c->api->device_adopt(&hd, NULL);
}

static int64_t mt_wrap(void *p, int64_t dev) {
  const mt_ctx *c = (const mt_ctx *)p;
  pion_gpu_host_texture ht = {(uint32_t)sizeof ht, (__bridge void *)c->tex, JT_W, JT_H,
                              PION_GPU_FMT_RGBA8_UNORM, 1};
  return c->api->rt_wrap(dev, &ht, PION_GPU_FMT_NONE, 1, NULL);
}

static int mt_pass(void *p, int64_t dev, int64_t rt, const void *pass, int64_t len, int submit,
                   char **err) {
  const mt_ctx *c = (const mt_ctx *)p;
  @autoreleasepool {
    id<MTLCommandBuffer> cb = [c->queue commandBuffer];
    int rc = c->api->render_pass_host(dev, rt, pass, len, (__bridge void *)cb, err);
    if (submit && rc == PION_GPU_OK) {
      [cb commit];
      [cb waitUntilCompleted];
    }
    return rc;
  }
}

static void mt_read(void *p, unsigned char px[4]) {
  const mt_ctx *c = (const mt_ctx *)p;
  unsigned char all[JT_W * JT_H * 4];
  host_read_tex(c->tex, JT_W, JT_H, 4, all);
  memcpy(px, all + (JT_H / 2 * JT_W + JT_W / 2) * 4, 4);
}

static void mt_worker(void *p, int slot) {
  (void)p;
  (void)slot;
}

#ifdef PION_GPU_TESTING
extern long long pion_gpu_test_msl_compiles(void);

/* Compiles do not hold the library cache's lock, so overlapping calls may compile one source more
 * than once: at most once per call. Later ones find it. */
static void test_overlapping_jobs_and_cache(const jt_env *e) {
  jt_scene s = jt_scene_new(e);
  const jt_pipe p = {JT_SOLID, 0, 1, 0, jt_salt(), 2};
  int64_t out = 0, job[3];
  jt_runner r[2];
  for (int i = 0; i < 3; i++) {
    job[i] = jt_job(e, s.dev, &p, 1);
  }
  long long before = pion_gpu_test_msl_compiles();
  jt_gate(1);
  jt_runner_start(&r[0], e, 0, job[0]);
  jt_runner_start(&r[1], e, 1, job[1]);
  jt_wait_entered(2); /* both looked in the cache before either compiled */
  jt_gate(0);
  jt_join(r[0].th);
  jt_join(r[1].th);
  CHECK_EQ(pion_gpu_test_msl_compiles() - before, 2);
  CHECK_EQ(jt_run_on_worker(e, job[2]), PION_GPU_OK);
  wb b = jt_batch(&p, 1);
  CHECK_EQ(e->api->pipelines_new(s.dev, b.p, (int64_t)b.n, &out, 1, NULL, NULL), 1);
  free(b.p);
  CHECK_EQ(pion_gpu_test_msl_compiles() - before, 2);
  for (int i = 0; i < 3; i++) {
    CHECK_EQ(jt_finish(e, s.dev, job[i], &out, 1), 1);
    jt_draw(e, &s, JT_SOLID, out, 0, 1, 0);
  }
  /* Many threads on the cache at once, evicting each other's entries. */
  pion_gpu_test_set_lib_cache_max(3);
  for (int round = 0; round < 12; round++) {
    jt_runner w[4];
    for (int i = 0; i < 4; i++) {
      jt_pipe q[3];
      for (int k = 0; k < 3; k++) {
        q[k] = (jt_pipe){JT_SOLID, 1, 0, 0, (unsigned)((round + i + k) % 6 + 1), 0};
      }
      jt_runner_start(&w[i], e, i, jt_job(e, s.dev, q, 3));
    }
    const jt_pipe own = {JT_SOLID, 1, 0, 0, (unsigned)(round % 6 + 1), 0};
    b = jt_batch(&own, 1);
    CHECK_EQ(e->api->pipelines_new(s.dev, b.p, (int64_t)b.n, &out, 1, NULL, NULL), 1);
    free(b.p);
    for (int i = 0; i < 4; i++) {
      int64_t three[3];
      jt_join(w[i].th);
      CHECK_EQ(w[i].rc, PION_GPU_OK);
      CHECK_EQ(jt_finish(e, s.dev, w[i].job, three, 3), 3);
    }
  }
  pion_gpu_test_set_lib_cache_max(0);
  e->api->device_close(s.dev);
  JT_CHECK_NO_LIVE_JOBS();
}
#endif

static void test_pipeline_jobs(id<MTLDevice> mdev, id<MTLCommandQueue> queue,
                               const pion_gpu_host_api *api, const char *self, int child) {
  static mt_ctx c; /* static: an exit child's worker may still use it */
  c.api = api;
  c.dev = mdev;
  c.queue = queue;
  c.tex = host_make_tex(mdev, JT_W, JT_H, MTLPixelFormatRGBA8Unorm, MTLTextureUsageRenderTarget, 1);
  static jt_env e;
  e = (jt_env){api, &c, mt_adopt, mt_wrap, mt_pass, mt_read, mt_worker, mt_worker, NULL, 0, 0, 0, 1, 400, 0};
#ifdef PION_GPU_TESTING
  if (child) {
    jt_exit_child(&e, child - 1);
  }
#else
  (void)child;
#endif
  jt_run(&e, self);
#ifdef PION_GPU_TESTING
  pion_gpu_test_set_compile_hook(jt_hook);
  test_overlapping_jobs_and_cache(&e);
  pion_gpu_test_set_compile_hook(NULL);
#endif
}

static void test_lifetimes_and_concurrency(id<MTLDevice> mdev, id<MTLCommandQueue> queue,
                                         const pion_gpu_host_api *api) {
  enum { W = 8, H = 8 };
  char *err = NULL;
  pion_gpu_host_device hd = {(uint32_t)sizeof hd, PION_GPU_HOST_METAL, (__bridge void *)mdev, NULL};
  int64_t dev = api->device_adopt(&hd, &err);
  CHECK(dev > 0);

  /* Host drops its own references immediately after wrapping; wrapped handles retain them. */
  int64_t wrt = 0, wtex = 0;
  @autoreleasepool {
    id<MTLTexture> t_rt =
        host_make_tex(mdev, W, H, MTLPixelFormatBGRA8Unorm, MTLTextureUsageRenderTarget, 1);
    id<MTLTexture> t_in =
        host_make_tex(mdev, 2, 2, MTLPixelFormatBGRA8Unorm, MTLTextureUsageShaderRead, 1);
    unsigned char blue[16] = {255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255};
    [t_in replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:blue bytesPerRow:8];
    pion_gpu_host_texture h1 = {(uint32_t)sizeof h1, (__bridge void *)t_rt, W, H,
                                PION_GPU_FMT_BGRA8_UNORM, 1};
    pion_gpu_host_texture h2 = {(uint32_t)sizeof h2, (__bridge void *)t_in, 2, 2,
                                PION_GPU_FMT_BGRA8_UNORM, 1};
    wrt = api->rt_wrap(dev, &h1, PION_GPU_FMT_NONE, 1, &err);
    wtex = api->texture_wrap(dev, &h2, &err);
    t_rt = nil;
    t_in = nil;
  }
  CHECK(wrt > 0 && wtex > 0);
  tpass ps = {1, {0.5f, 0.5f, 0.5f, 1.0f}, 0, 1.0f, 0, 0, W, H, 0};
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  CHECK_EQ(run_host_pass(api, dev, wrt, &ps, NULL, 0, cb, &err), PION_GPU_OK);
  [cb commit];
  [cb waitUntilCompleted];
  api->texture_destroy(dev, wtex);
  api->rt_destroy(dev, wrt);

  /* device_close racing with render_pass_host on another thread (TSan clean). */
  id<MTLTexture> persistent_tex =
      host_make_tex(mdev, W, H, MTLPixelFormatBGRA8Unorm, MTLTextureUsageRenderTarget, 1);
  pion_gpu_host_texture pht = {(uint32_t)sizeof pht, (__bridge void *)persistent_tex, W, H,
                               PION_GPU_FMT_BGRA8_UNORM, 1};
  int64_t race_rt = api->rt_wrap(dev, &pht, PION_GPU_FMT_NONE, 1, &err);
  CHECK(race_rt > 0);
  race_ctx rc = {api, dev, race_rt, queue, 1};
  pthread_t th;
  pthread_create(&th, NULL, race_worker, &rc);
  api->device_close(dev);
  pthread_join(th, NULL);
  CHECK(rc.ok);

  /* After device_close, the host's MTLDevice, queue, and texture are still fully usable. */
  MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
  rpd.colorAttachments[0].texture = persistent_tex;
  rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
  rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
  rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 1.0, 0.0, 1.0);
  id<MTLCommandBuffer> cb_after = [queue commandBuffer];
  id<MTLRenderCommandEncoder> enc = [cb_after renderCommandEncoderWithDescriptor:rpd];
  [enc endEncoding];
  [cb_after commit];
  [cb_after waitUntilCompleted];
  unsigned char px[W * H * 4];
  host_read_tex(persistent_tex, W, H, 4, px);
  swap_bgra_to_rgba(px, W * H);
  CHECK_EQ(px[0], 0);
  CHECK_EQ(px[1], 255);
  CHECK_EQ(px[2], 0);
  CHECK_EQ(px[3], 255);
  CHECK(err == NULL);
}

int main(int argc, char **argv) {
  CHECK_EQ(setenv("PION_GPU_NO_DISK_CACHE", "1", 1), 0);
  int child = jt_child_index(argc, argv);
  @autoreleasepool {
    const pion_gpu_host_api *api = pion_gpu_host_api_v1();
    CHECK(api != NULL);
    CHECK_EQ(api->struct_size, sizeof *api);
    CHECK_EQ(api->version, PION_GPU_HOST_API_VERSION);
    CHECK(api->backend_name && !strcmp(api->backend_name(), "metal"));
    CHECK(api->device_adopt && api->device_caps && api->device_close && api->buffer_new &&
          api->buffer_update && api->buffer_destroy && api->texture_new && api->texture_wrap &&
          api->texture_destroy && api->sampler_new && api->sampler_destroy && api->rt_new_ex &&
          api->rt_wrap && api->rt_texture && api->rt_depth_texture && api->rt_size &&
          api->rt_destroy && api->pipeline_new && api->pipelines_new && api->pipeline_destroy &&
          api->render_pass_host && api->free);

    id<MTLDevice> mdev = MTLCreateSystemDefaultDevice();
    if (!mdev) {
      const char *req = getenv("PION_GPU_REQUIRE_DEVICE");
      if (req && !strcmp(req, "1")) {
        fprintf(stderr, "gpu host: PION_GPU_REQUIRE_DEVICE=1 but no Metal device\n");
        return 1;
      }
      printf("gpu host: %d checks ok; Metal tests skipped (no device)\n", g_checks);
      return g_failed ? 1 : 0;
    }
    id<MTLCommandQueue> queue = [mdev newCommandQueue];
    CHECK(queue != nil);

    if (child) {
      test_pipeline_jobs(mdev, queue, api, argv[0], child);
    }
    test_parity_and_features(mdev, queue, api);
    test_nowait_uniform_renaming(mdev, queue, api);
    test_rejections(mdev, queue, api);
    test_lifetimes_and_concurrency(mdev, queue, api);
    test_pipeline_jobs(mdev, queue, api, argv[0], 0);

    if (g_failed) {
      fprintf(stderr, "gpu host: %d of %d checks failed\n", g_failed, g_checks);
      return 1;
    }
#ifdef PION_GPU_HOST_ONLY
    printf("gpu host (metal, HOST_ONLY): %d checks ok\n", g_checks);
#else
    printf("gpu host (metal): %d checks ok\n", g_checks);
#endif
    return 0;
  }
}
