/* Direct3D 11 host-adoption C11 test suite (Windows).
 *
 * Acts as a native D3D11 host renderer (creating a WARP ID3D11Device + immediate context,
 * adopting it through `pion_gpu_host.h`, wrapping host textures, and reading back on the host
 * side with CopyResource + Map) and verifies:
 *   1. Byte-for-byte parity vs self-created devices (RGBA8, BGRA8, RGBA16F, 4x MSAA, 4x depth
 *      resolve / FL 10_0 refusal, and self-created target `needs_init_clear`).
 *   2. Hostile host state isolation & exact restoration via SwapDeviceContextState (blend state
 *      with sample mask 0, rasterizer state, depth-stencil state, slot 13 cbuffer, viewport,
 *      false predicate, and the target texture bound as PS SRV 0).
 *   3. Refused passes never touch the host context or record commands.
 *   4. All negative cases: deferred context, wrong COM types, SINGLETHREADED device, foreign
 *      device texture, TYPELESS, MSAA, missing bind flags, size/mip mismatch, array & cube
 *      textures, and same-texture aliasing.
 *   5. Buffer update ordering (`update A -> pass1 -> update B -> pass2`).
 *   6. Unsupported calls on adopted devices (`texture_new(mipmaps=1)`, `generate_mipmaps`,
 *      `read_rgba8`, `read_rgba16f`, synchronous `render_pass`).
 *   7. Pipeline jobs (`pion_gpu_job_test.h`).
 *   8. Clean build & run under `-DPION_GPU_HOST_ONLY`. */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <d3d11_1.h>

#include "pion_gpu.h"
#include "pion_gpu_host.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0, g_failed = 0;

#define CHECK(cond)                                                               \
  do {                                                                            \
    g_checks++;                                                                   \
    if (!(cond)) {                                                                \
      g_failed++;                                                                 \
      fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);    \
    }                                                                             \
  } while (0)

#define CHECK_EQ(a, b)                                                                            \
  do {                                                                                            \
    long long _a = (long long)(a), _b = (long long)(b);                                           \
    g_checks++;                                                                                   \
    if (_a != _b) {                                                                               \
      g_failed++;                                                                                 \
      fprintf(stderr, "%s:%d: CHECK_EQ failed: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, \
              _a, #b, _b);                                                                        \
    }                                                                                             \
  } while (0)

static void drop_err(char **err) {
  if (err && *err) {
    pion_gpu_free(*err);
    *err = NULL;
  }
}

#define CHECK_HANDLE(h, what, errp)                                                               \
  do {                                                                                            \
    int64_t _h = (h);                                                                             \
    g_checks++;                                                                                   \
    if (_h <= 0) {                                                                                \
      g_failed++;                                                                                 \
      fprintf(stderr, "%s:%d: %s failed (rc=%lld, err=%s)\n", __FILE__, __LINE__, (what),         \
              (long long)_h, (*(errp) ? *(errp) : "(null)"));                                     \
    }                                                                                             \
    drop_err(errp);                                                                               \
  } while (0)

#define CHECK_OK(rc, what, errp)                                                                  \
  do {                                                                                            \
    int _rc = (rc);                                                                               \
    g_checks++;                                                                                   \
    if (_rc != PION_GPU_OK) {                                                                     \
      g_failed++;                                                                                 \
      fprintf(stderr, "%s:%d: %s failed (rc=%d, err=%s)\n", __FILE__, __LINE__, (what), _rc,      \
              (*(errp) ? *(errp) : "(null)"));                                                    \
    }                                                                                             \
    drop_err(errp);                                                                               \
  } while (0)

/* ---- Minimal descriptor / pass encoders (matching pion_gpu.c wire format) ---- */

typedef struct wb {
  unsigned char *p;
  size_t n, cap;
} wb;

static void wb_put(wb *b, const void *src, size_t len) {
  if (b->n + len > b->cap) {
    size_t nc = b->cap ? b->cap * 2 : 256;
    while (nc < b->n + len) {
      nc *= 2;
    }
    b->p = (unsigned char *)realloc(b->p, nc);
    b->cap = nc;
  }
  if (len) {
    memcpy(b->p + b->n, src, len);
  }
  b->n += len;
}

static void w32(wb *b, int32_t v) { wb_put(b, &v, 4); }
static void w64(wb *b, int64_t v) { wb_put(b, &v, 8); }
static void wf32(wb *b, float v) { wb_put(b, &v, 4); }
static void wstr(wb *b, const char *s) {
  w32(b, (int32_t)strlen(s));
  wb_put(b, s, strlen(s));
}

static const char *HLSL_SOLID =
    "cbuffer UCol : register(b0) { float4 u_col; };\n"
    "struct VIn { float2 pos : ATTR0; };\n"
    "float4 vs_main(VIn v) : SV_Position { return float4(v.pos, 0.5, 1.0); }\n"
    "float4 fs_main() : SV_Target { return u_col; }\n";

static const char *HLSL_TEX =
    "Texture2D u_tex : register(t0);\n"
    "SamplerState u_s : register(s0);\n"
    "struct VIn { float2 pos : ATTR0; float2 uv : ATTR1; };\n"
    "struct VOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VOut vs_main(VIn v) { VOut o; o.pos = float4(v.pos, 0.5, 1.0); o.uv = v.uv; return o; }\n"
    "float4 fs_main(VOut v) : SV_Target { return u_tex.Sample(u_s, v.uv); }\n";

static int64_t make_solid_pipe(int64_t dev, int color_fmt, int has_depth, int samples, char **err) {
  wb b = {0};
  wstr(&b, "");
  wstr(&b, "");
  wstr(&b, "");
  wstr(&b, "");
  wstr(&b, "");
  w32(&b, 1);
  w32(&b, 0);
  wstr(&b, "UCol");
  w32(&b, 0);
  w32(&b, 8);
  w32(&b, 1);
  w32(&b, 0);
  w32(&b, PION_GPU_VF_FLOAT32X2);
  w32(&b, 0);
  w32(&b, color_fmt);
  w32(&b, has_depth);
  w32(&b, samples);
  w32(&b, PION_GPU_TOPO_TRIANGLES);
  w32(&b, PION_GPU_CULL_NONE);
  w32(&b, PION_GPU_FRONT_CCW);
  w32(&b, has_depth);
  w32(&b, has_depth);
  w32(&b, PION_GPU_CMP_LESS);
  w32(&b, 0);
  w32(&b, PION_GPU_BLEND_ONE);
  w32(&b, PION_GPU_BLEND_ZERO);
  w32(&b, PION_GPU_OP_ADD);
  w32(&b, PION_GPU_BLEND_ONE);
  w32(&b, PION_GPU_BLEND_ZERO);
  w32(&b, PION_GPU_OP_ADD);
  /* v0.2 tail (1 per-vertex stream of stride 8, attr 0 -> stream 0) + v0.4 HLSL tail */
  w32(&b, 0);
  wf32(&b, 0.0f);
  wf32(&b, 0.0f);
  w32(&b, 1);
  w32(&b, 8);
  w32(&b, PION_GPU_STEP_VERTEX);
  w32(&b, 0);
  wstr(&b, HLSL_SOLID);
  wstr(&b, "vs_main");
  wstr(&b, "fs_main");
  int64_t p = pion_gpu_pipeline_new(dev, b.p, (int64_t)b.n, err);
  free(b.p);
  return p;
}

static int64_t make_tex_pipe(int64_t dev, int color_fmt, int samples, char **err) {
  wb b = {0};
  wstr(&b, "");
  wstr(&b, "");
  wstr(&b, "");
  wstr(&b, "");
  wstr(&b, "");
  w32(&b, 0);
  w32(&b, 1);
  w32(&b, 0);
  w32(&b, 0);
  wstr(&b, "u_tex");
  w32(&b, 16);
  w32(&b, 2);
  w32(&b, 0);
  w32(&b, PION_GPU_VF_FLOAT32X2);
  w32(&b, 0);
  w32(&b, 1);
  w32(&b, PION_GPU_VF_FLOAT32X2);
  w32(&b, 8);
  w32(&b, color_fmt);
  w32(&b, 0);
  w32(&b, samples);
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
  /* v0.2 tail (1 per-vertex stream of stride 16, attrs 0 & 1 -> stream 0) + v0.4 HLSL tail */
  w32(&b, 0);
  wf32(&b, 0.0f);
  wf32(&b, 0.0f);
  w32(&b, 1);
  w32(&b, 16);
  w32(&b, PION_GPU_STEP_VERTEX);
  w32(&b, 0);
  w32(&b, 0);
  wstr(&b, HLSL_TEX);
  wstr(&b, "vs_main");
  wstr(&b, "fs_main");
  int64_t p = pion_gpu_pipeline_new(dev, b.p, (int64_t)b.n, err);
  free(b.p);
  return p;
}

static wb encode_solid_pass(int w, int h, int has_cc, const float cc[4], int has_cd, float cd,
                            int64_t pipe, int64_t vb, int64_t ub) {
  wb b = {0};
  w32(&b, has_cc);
  wf32(&b, cc ? cc[0] : 0.0f);
  wf32(&b, cc ? cc[1] : 0.0f);
  wf32(&b, cc ? cc[2] : 0.0f);
  wf32(&b, cc ? cc[3] : 1.0f);
  w32(&b, has_cd);
  wf32(&b, cd);
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, w);
  w32(&b, h);
  w32(&b, pipe > 0 ? 1 : 0);
  if (pipe > 0) {
    w64(&b, pipe);
    w64(&b, vb);
    w64(&b, 0);
    w32(&b, 0);
    w32(&b, 6);
    w32(&b, 0);
    w32(&b, 1);
    w32(&b, 0);
    w64(&b, ub);
    w32(&b, 0);
    w32(&b, 0);
    w32(&b, 0);
    w32(&b, 0);
    w32(&b, 0);
    w32(&b, 0);
  }
  return b;
}

static wb encode_tex_pass(int w, int h, int has_cc, int64_t pipe, int64_t vb, int64_t tex,
                          int64_t samp) {
  wb b = {0};
  w32(&b, has_cc);
  wf32(&b, 0.0f);
  wf32(&b, 0.0f);
  wf32(&b, 0.0f);
  wf32(&b, 1.0f);
  w32(&b, 0);
  wf32(&b, 1.0f);
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, w);
  w32(&b, h);
  w32(&b, 1);
  w64(&b, pipe);
  w64(&b, vb);
  w64(&b, 0);
  w32(&b, 0);
  w32(&b, 6);
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, 1);
  w32(&b, 0);
  w32(&b, 0);
  w64(&b, tex);
  w64(&b, samp);
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, 0);
  return b;
}

/* ---- Host D3D11 helpers ---- */

#ifdef PION_GPU_TESTING
int pion_gpu_test_d3d11_adapter_info(int64_t dev, char *buf, size_t cap);
int pion_gpu_test_d3d11_last_init_clear(int64_t dev);
#endif

static HRESULT try_host_device(D3D_DRIVER_TYPE drv, UINT flags, ID3D11Device **dev,
                               ID3D11DeviceContext **ctx, D3D_FEATURE_LEVEL *fl) {
  static const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                             D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
  const char *max_fl = getenv("PION_GPU_D3D11_MAX_FL");
  if (max_fl && !strcmp(max_fl, "10_0")) {
    return D3D11CreateDevice(NULL, drv, NULL, flags, levels + 3, 1, D3D11_SDK_VERSION, dev, fl,
                             ctx);
  }
  HRESULT hr = D3D11CreateDevice(NULL, drv, NULL, flags, levels, 4, D3D11_SDK_VERSION, dev, fl,
                                 ctx);
  if (hr == E_INVALIDARG) {
    hr = D3D11CreateDevice(NULL, drv, NULL, flags, levels + 1, 3, D3D11_SDK_VERSION, dev, fl, ctx);
  }
  return hr;
}

static HRESULT create_host_device(UINT flags, ID3D11Device **dev, ID3D11DeviceContext **ctx,
                                  D3D_FEATURE_LEVEL *fl) {
  const char *force_warp = getenv("PION_GPU_D3D11_FORCE_WARP");
  const char *no_warp = getenv("PION_GPU_D3D11_NO_WARP");
  int warp_only = force_warp && !strcmp(force_warp, "1");
  int allow_warp = !(no_warp && !strcmp(no_warp, "1"));
  HRESULT hr = E_FAIL;
  if (!warp_only) {
    hr = try_host_device(D3D_DRIVER_TYPE_HARDWARE, flags, dev, ctx, fl);
  }
  if (warp_only || (FAILED(hr) && allow_warp)) {
    hr = try_host_device(D3D_DRIVER_TYPE_WARP, flags, dev, ctx, fl);
  }
  return hr;
}

static ID3D11Texture2D *make_host_tex(ID3D11Device *dev, UINT w, UINT h, DXGI_FORMAT fmt,
                                      UINT mips, UINT arr, UINT samples, UINT bind, UINT misc) {
  D3D11_TEXTURE2D_DESC td;
  memset(&td, 0, sizeof td);
  td.Width = w;
  td.Height = h;
  td.MipLevels = mips;
  td.ArraySize = arr;
  td.Format = fmt;
  td.SampleDesc.Count = samples;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = bind;
  td.MiscFlags = misc;
  ID3D11Texture2D *t = NULL;
  HRESULT hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &t);
  return SUCCEEDED(hr) ? t : NULL;
}

static void host_readback(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *tex, int w,
                          int h, int bpp, DXGI_FORMAT fmt, unsigned char *out) {
  D3D11_TEXTURE2D_DESC sd;
  memset(&sd, 0, sizeof sd);
  sd.Width = (UINT)w;
  sd.Height = (UINT)h;
  sd.MipLevels = 1;
  sd.ArraySize = 1;
  sd.Format = fmt;
  sd.SampleDesc.Count = 1;
  sd.Usage = D3D11_USAGE_STAGING;
  sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ID3D11Texture2D *st = NULL;
  CHECK(SUCCEEDED(ID3D11Device_CreateTexture2D(dev, &sd, NULL, &st)) && st != NULL);
  if (!st) {
    return;
  }
  ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)st, (ID3D11Resource *)tex);
  D3D11_MAPPED_SUBRESOURCE map;
  memset(&map, 0, sizeof map);
  CHECK(SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &map)));
  if (map.pData) {
    size_t row = (size_t)w * (size_t)bpp;
    for (int y = 0; y < h; y++) {
      memcpy(out + (size_t)y * row, (const unsigned char *)map.pData + (size_t)y * map.RowPitch,
             row);
    }
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)st, 0);
  }
  ID3D11Texture2D_Release(st);
}

static const float QUAD_XY[12] = {-0.5f, -0.5f, 0.5f, -0.5f, 0.5f,  0.5f,
                                  -0.5f, -0.5f, 0.5f, 0.5f,  -0.5f, 0.5f};
static const float FULL_UV[24] = {
    -1.0f, 1.0f,  0.0f, 0.0f, -1.0f, -1.0f, 0.0f, 1.0f, 1.0f, -1.0f, 1.0f, 1.0f,
    -1.0f, 1.0f,  0.0f, 0.0f, 1.0f,  -1.0f, 1.0f, 1.0f, 1.0f, 1.0f,  1.0f, 0.0f,
};

/* ---- Test 1: Parity, BGRA8, RGBA16F, 4x MSAA, 4x depth resolve, needs_init_clear ---- */

static void test_parity_and_formats(ID3D11Device *hdev, ID3D11DeviceContext *hctx, int64_t adev) {
  char *err = NULL;
  pion_gpu_host_caps caps;
  memset(&caps, 0, sizeof caps);
  caps.struct_size = PION_GPU_HOST_CAPS_V1_SIZE;
  CHECK_EQ(pion_gpu_device_caps(adev, &caps, &err), PION_GPU_OK);
  CHECK(caps.max_texture_dim >= 8192);
  CHECK_EQ(caps.bgra8_targets, 1);

  const int W = 16, H = 16;
  const float bg[4] = {0.1f, 0.2f, 0.3f, 1.0f};
  const float red[4] = {1.0f, 0.25f, 0.5f, 1.0f};

  int64_t avb = pion_gpu_buffer_new(adev, PION_GPU_BUF_VERTEX, QUAD_XY, sizeof QUAD_XY, &err);
  int64_t aub = pion_gpu_buffer_new(adev, PION_GPU_BUF_UNIFORM, red, sizeof red, &err);
  int64_t auvb = pion_gpu_buffer_new(adev, PION_GPU_BUF_VERTEX, FULL_UV, sizeof FULL_UV, &err);
  int64_t asamp = pion_gpu_sampler_new(adev, PION_GPU_ADDR_CLAMP, PION_GPU_ADDR_CLAMP,
                                       PION_GPU_FILTER_NEAREST, PION_GPU_FILTER_NEAREST, 0, &err);
  CHECK(avb > 0 && aub > 0 && auvb > 0 && asamp > 0);

  /* 1a. RGBA8 1x & 4x parity against self-created device (when not HOST_ONLY). */
  for (int sc = 0; sc < 2; sc++) {
    int samples = sc == 0 ? 1 : 4;
    ID3D11Texture2D *htex = make_host_tex(hdev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1,
                                          D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
    CHECK(htex != NULL);
    pion_gpu_host_texture ht;
    memset(&ht, 0, sizeof ht);
    ht.struct_size = PION_GPU_HOST_TEXTURE_V1_SIZE;
    ht.texture = htex, ht.w = W, ht.h = H, ht.fmt = PION_GPU_FMT_RGBA8_UNORM, ht.levels = 1;
    int64_t art = pion_gpu_rt_wrap(adev, &ht, PION_GPU_FMT_NONE, samples, &err);
    CHECK_HANDLE(art, "rt_wrap RGBA8", &err);
    int64_t apipe = make_solid_pipe(adev, PION_GPU_FMT_RGBA8_UNORM, 0, samples, &err);
    CHECK_HANDLE(apipe, "make_solid_pipe RGBA8", &err);
    wb ps = encode_solid_pass(W, H, 1, bg, 0, 1.0f, apipe, avb, aub);
    CHECK_OK(pion_gpu_render_pass_host(adev, art, ps.p, (int64_t)ps.n, hctx, &err),
             "render_pass_host RGBA8", &err);
    unsigned char host_px[16 * 16 * 4];
    host_readback(hdev, hctx, htex, W, H, 4, DXGI_FORMAT_R8G8B8A8_UNORM, host_px);
    /* Center pixel (8, 8) is red (255, 64, 128, 255); corner (1, 1) is bg (26, 51, 77, 255). */
    CHECK(host_px[(8 * W + 8) * 4 + 0] == 255 && host_px[(8 * W + 8) * 4 + 1] >= 63 &&
          host_px[(8 * W + 8) * 4 + 1] <= 65);
#ifndef PION_GPU_HOST_ONLY
    int64_t sdev = pion_gpu_device_new(&err);
    CHECK(sdev > 0);
    int64_t svb = pion_gpu_buffer_new(sdev, PION_GPU_BUF_VERTEX, QUAD_XY, sizeof QUAD_XY, &err);
    int64_t sub = pion_gpu_buffer_new(sdev, PION_GPU_BUF_UNIFORM, red, sizeof red, &err);
    int64_t srt = pion_gpu_rt_new(sdev, W, H, PION_GPU_FMT_RGBA8_UNORM, 0, samples, &err);
    int64_t spipe = make_solid_pipe(sdev, PION_GPU_FMT_RGBA8_UNORM, 0, samples, &err);
    wb sps = encode_solid_pass(W, H, 1, bg, 0, 1.0f, spipe, svb, sub);
    CHECK_EQ(pion_gpu_render_pass(sdev, srt, sps.p, (int64_t)sps.n, &err), PION_GPU_OK);
    unsigned char self_px[16 * 16 * 4];
    CHECK_EQ(pion_gpu_read_rgba8(sdev, srt, self_px, sizeof self_px, &err), PION_GPU_OK);
    CHECK_EQ(memcmp(host_px, self_px, sizeof host_px), 0);
    free(sps.p);
    pion_gpu_device_close(sdev);
#endif
    free(ps.p);
    pion_gpu_pipeline_destroy(adev, apipe);
    pion_gpu_rt_destroy(adev, art);
    ID3D11Texture2D_Release(htex);
  }

  /* 1b. BGRA8_UNORM wrapped target: shader outputs (1, 0.25, 0.5, 1) -> memory bytes B,G,R,A. */
  {
    ID3D11Texture2D *htex = make_host_tex(hdev, W, H, DXGI_FORMAT_B8G8R8A8_UNORM, 1, 1, 1,
                                          D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
    CHECK(htex != NULL);
    pion_gpu_host_texture ht;
    memset(&ht, 0, sizeof ht);
    ht.struct_size = PION_GPU_HOST_TEXTURE_V1_SIZE;
    ht.texture = htex, ht.w = W, ht.h = H, ht.fmt = PION_GPU_FMT_BGRA8_UNORM, ht.levels = 1;
    int64_t art = pion_gpu_rt_wrap(adev, &ht, PION_GPU_FMT_NONE, 1, &err);
    CHECK_HANDLE(art, "rt_wrap BGRA8", &err);
    int64_t apipe = make_solid_pipe(adev, PION_GPU_FMT_BGRA8_UNORM, 0, 1, &err);
    CHECK_HANDLE(apipe, "make_solid_pipe BGRA8", &err);
    wb ps = encode_solid_pass(W, H, 1, bg, 0, 1.0f, apipe, avb, aub);
    CHECK_OK(pion_gpu_render_pass_host(adev, art, ps.p, (int64_t)ps.n, hctx, &err),
             "render_pass_host BGRA8", &err);
    unsigned char px[16 * 16 * 4];
    host_readback(hdev, hctx, htex, W, H, 4, DXGI_FORMAT_B8G8R8A8_UNORM, px);
    /* In BGRA8 memory: byte 0 = B (~128), byte 1 = G (~64), byte 2 = R (255), byte 3 = A (255). */
    const unsigned char *c = &px[(8 * W + 8) * 4];
    CHECK(c[0] >= 127 && c[0] <= 128 && c[1] >= 63 && c[1] <= 64 && c[2] == 255 && c[3] == 255);
    free(ps.p);
    pion_gpu_pipeline_destroy(adev, apipe);
    pion_gpu_rt_destroy(adev, art);
    ID3D11Texture2D_Release(htex);
  }

  /* 1c. RGBA16F wrapped target parity. */
  if (caps.float_targets) {
    ID3D11Texture2D *htex = make_host_tex(hdev, W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, 1, 1,
                                          D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
    CHECK(htex != NULL);
    pion_gpu_host_texture ht;
    memset(&ht, 0, sizeof ht);
    ht.struct_size = PION_GPU_HOST_TEXTURE_V1_SIZE;
    ht.texture = htex, ht.w = W, ht.h = H, ht.fmt = PION_GPU_FMT_RGBA16_FLOAT, ht.levels = 1;
    int64_t art = pion_gpu_rt_wrap(adev, &ht, PION_GPU_FMT_NONE, 1, &err);
    CHECK_HANDLE(art, "rt_wrap RGBA16F", &err);
    int64_t apipe = make_solid_pipe(adev, PION_GPU_FMT_RGBA16_FLOAT, 0, 1, &err);
    CHECK_HANDLE(apipe, "make_solid_pipe RGBA16F", &err);
    wb ps = encode_solid_pass(W, H, 1, bg, 0, 1.0f, apipe, avb, aub);
    CHECK_OK(pion_gpu_render_pass_host(adev, art, ps.p, (int64_t)ps.n, hctx, &err),
             "render_pass_host RGBA16F", &err);
    unsigned char host_px[16 * 16 * 8];
    host_readback(hdev, hctx, htex, W, H, 8, DXGI_FORMAT_R16G16B16A16_FLOAT, host_px);
#ifndef PION_GPU_HOST_ONLY
    int64_t sdev = pion_gpu_device_new(&err);
    int64_t svb = pion_gpu_buffer_new(sdev, PION_GPU_BUF_VERTEX, QUAD_XY, sizeof QUAD_XY, &err);
    int64_t sub = pion_gpu_buffer_new(sdev, PION_GPU_BUF_UNIFORM, red, sizeof red, &err);
    int64_t srt = pion_gpu_rt_new(sdev, W, H, PION_GPU_FMT_RGBA16_FLOAT, 0, 1, &err);
    int64_t spipe = make_solid_pipe(sdev, PION_GPU_FMT_RGBA16_FLOAT, 0, 1, &err);
    wb sps = encode_solid_pass(W, H, 1, bg, 0, 1.0f, spipe, svb, sub);
    CHECK_EQ(pion_gpu_render_pass(sdev, srt, sps.p, (int64_t)sps.n, &err), PION_GPU_OK);
    unsigned char self_px[16 * 16 * 8];
    CHECK_EQ(pion_gpu_read_rgba16f(sdev, srt, self_px, sizeof self_px, &err), PION_GPU_OK);
    CHECK_EQ(memcmp(host_px, self_px, sizeof host_px), 0);
    free(sps.p);
    pion_gpu_device_close(sdev);
#endif
    free(ps.p);
    pion_gpu_pipeline_destroy(adev, apipe);
    pion_gpu_rt_destroy(adev, art);
    ID3D11Texture2D_Release(htex);
  }

  /* 1d. 4x MSAA wrapped target with depth: branch on caps.depth_resolve_4x (FL 10_0 refuses). */
  {
    ID3D11Texture2D *htex = make_host_tex(hdev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1,
                                          D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
    CHECK(htex != NULL);
    pion_gpu_host_texture ht;
    memset(&ht, 0, sizeof ht);
    ht.struct_size = PION_GPU_HOST_TEXTURE_V1_SIZE;
    ht.texture = htex, ht.w = W, ht.h = H, ht.fmt = PION_GPU_FMT_RGBA8_UNORM, ht.levels = 1;
    int64_t art = pion_gpu_rt_wrap(adev, &ht, PION_GPU_FMT_DEPTH24_STENCIL8, 4, &err);
    CHECK(art > 0);
    int64_t dtex = pion_gpu_rt_depth_texture(adev, art, &err);
    if (!caps.depth_resolve_4x) {
      CHECK_EQ(dtex, PION_GPU_E_INVALID_ARGUMENT);
      drop_err(&err);
    } else {
      CHECK(dtex > 0);
      int64_t apipe = make_solid_pipe(adev, PION_GPU_FMT_RGBA8_UNORM, 1, 4, &err);
      CHECK_HANDLE(apipe, "make_solid_pipe 4x depth", &err);
      wb ps = encode_solid_pass(W, H, 1, bg, 1, 1.0f, apipe, avb, aub);
      CHECK_OK(pion_gpu_render_pass_host(adev, art, ps.p, (int64_t)ps.n, hctx, &err),
               "render_pass_host 4x depth", &err);
      /* Sample resolved depth into a second wrapped target to verify depth == 0.5 inside quad. */
      ID3D11Texture2D *out_tex = make_host_tex(
          hdev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, D3D11_BIND_RENDER_TARGET, 0);
      pion_gpu_host_texture oht = ht;
      oht.texture = out_tex;
      int64_t ort = pion_gpu_rt_wrap(adev, &oht, PION_GPU_FMT_NONE, 1, &err);
      CHECK_HANDLE(ort, "rt_wrap depth sample out", &err);
      int64_t tpipe = make_tex_pipe(adev, PION_GPU_FMT_RGBA8_UNORM, 1, &err);
      CHECK_HANDLE(tpipe, "make_tex_pipe depth sample", &err);
      wb tps = encode_tex_pass(W, H, 1, tpipe, auvb, dtex, asamp);
      CHECK_OK(pion_gpu_render_pass_host(adev, ort, tps.p, (int64_t)tps.n, hctx, &err),
               "render_pass_host depth sample", &err);
      unsigned char dpx[16 * 16 * 4];
      host_readback(hdev, hctx, out_tex, W, H, 4, DXGI_FORMAT_R8G8B8A8_UNORM, dpx);
      /* Center (8,8) depth = 0.5 -> ~128; corner (1,1) depth = 1.0 -> 255. */
      CHECK(dpx[(8 * W + 8) * 4] >= 126 && dpx[(8 * W + 8) * 4] <= 129);
      CHECK(dpx[(1 * W + 1) * 4] == 255);
      free(tps.p);
      free(ps.p);
      pion_gpu_pipeline_destroy(adev, tpipe);
      pion_gpu_rt_destroy(adev, ort);
      pion_gpu_pipeline_destroy(adev, apipe);
      ID3D11Texture2D_Release(out_tex);
    }
    pion_gpu_rt_destroy(adev, art);
    ID3D11Texture2D_Release(htex);
  }

  /* 1e. Self-created rt_new_ex on adopted device defers initial clear to first pass. */
  {
    int64_t self_rt = pion_gpu_rt_new_ex(adev, W, H, PION_GPU_FMT_RGBA8_UNORM, PION_GPU_FMT_NONE, 1,
                                         0, &err);
    CHECK_HANDLE(self_rt, "rt_new_ex self_rt", &err);
    int64_t self_tex = pion_gpu_rt_texture(adev, self_rt, &err);
    CHECK_HANDLE(self_tex, "rt_texture self_rt", &err);
    int64_t apipe = make_solid_pipe(adev, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
    CHECK_HANDLE(apipe, "make_solid_pipe self_rt", &err);
    /* First pass omits clear_color: needs_init_clear must clear background to (0,0,0,0) first. */
    wb ps = encode_solid_pass(W, H, 0, NULL, 0, 1.0f, apipe, avb, aub);
    CHECK_OK(pion_gpu_render_pass_host(adev, self_rt, ps.p, (int64_t)ps.n, hctx, &err),
             "render_pass_host self_rt", &err);
#ifdef PION_GPU_TESTING
    CHECK_EQ(pion_gpu_test_d3d11_last_init_clear(adev), 1);
#endif
    /* Second pass on the same target must not re-issue the deferred initial clear. */
    CHECK_OK(pion_gpu_render_pass_host(adev, self_rt, ps.p, (int64_t)ps.n, hctx, &err),
             "render_pass_host self_rt second", &err);
#ifdef PION_GPU_TESTING
    CHECK_EQ(pion_gpu_test_d3d11_last_init_clear(adev), 0);
#endif
    ID3D11Texture2D *out_tex = make_host_tex(hdev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1,
                                             D3D11_BIND_RENDER_TARGET, 0);
    pion_gpu_host_texture oht;
    memset(&oht, 0, sizeof oht);
    oht.struct_size = PION_GPU_HOST_TEXTURE_V1_SIZE;
    oht.texture = out_tex, oht.w = W, oht.h = H, oht.fmt = PION_GPU_FMT_RGBA8_UNORM, oht.levels = 1;
    int64_t ort = pion_gpu_rt_wrap(adev, &oht, PION_GPU_FMT_NONE, 1, &err);
    int64_t tpipe = make_tex_pipe(adev, PION_GPU_FMT_RGBA8_UNORM, 1, &err);
    wb tps = encode_tex_pass(W, H, 1, tpipe, auvb, self_tex, asamp);
    CHECK_EQ(pion_gpu_render_pass_host(adev, ort, tps.p, (int64_t)tps.n, hctx, &err), PION_GPU_OK);
    unsigned char px[16 * 16 * 4];
    host_readback(hdev, hctx, out_tex, W, H, 4, DXGI_FORMAT_R8G8B8A8_UNORM, px);
    /* Corner (1,1) was cleared to (0,0,0,0) by needs_init_clear; center (8,8) is red. */
    CHECK(px[(1 * W + 1) * 4 + 0] == 0 && px[(1 * W + 1) * 4 + 3] == 0);
    CHECK(px[(8 * W + 8) * 4 + 0] == 255);
    free(tps.p);
    free(ps.p);
    pion_gpu_pipeline_destroy(adev, tpipe);
    pion_gpu_rt_destroy(adev, ort);
    pion_gpu_pipeline_destroy(adev, apipe);
    pion_gpu_rt_destroy(adev, self_rt);
    ID3D11Texture2D_Release(out_tex);
  }

  pion_gpu_sampler_destroy(adev, asamp);
  pion_gpu_buffer_destroy(adev, auvb);
  pion_gpu_buffer_destroy(adev, aub);
  pion_gpu_buffer_destroy(adev, avb);
}

/* ---- Test 2: Hostile host context state isolation & exact restoration ---- */

static void test_hostile_state_isolation(ID3D11Device *hdev, ID3D11DeviceContext *hctx,
                                         int64_t adev) {
  char *err = NULL;
  const int W = 16, H = 16;
  const float bg[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};

  ID3D11Texture2D *htex = make_host_tex(hdev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1,
                                        D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
  ID3D11ShaderResourceView *target_srv = NULL;
  CHECK(SUCCEEDED(ID3D11Device_CreateShaderResourceView(hdev, (ID3D11Resource *)htex, NULL,
                                                        &target_srv)));
  /* Create hostile state objects on the host context. */
  D3D11_BLEND_DESC bsd;
  memset(&bsd, 0, sizeof bsd);
  bsd.RenderTarget[0].RenderTargetWriteMask = 0; /* blocks all writes if leaked */
  ID3D11BlendState *hbs = NULL;
  CHECK(SUCCEEDED(ID3D11Device_CreateBlendState(hdev, &bsd, &hbs)));

  D3D11_RASTERIZER_DESC rsd;
  memset(&rsd, 0, sizeof rsd);
  rsd.FillMode = D3D11_FILL_SOLID;
  rsd.CullMode = D3D11_CULL_FRONT;
  rsd.ScissorEnable = TRUE;
  ID3D11RasterizerState *hrs = NULL;
  CHECK(SUCCEEDED(ID3D11Device_CreateRasterizerState(hdev, &rsd, &hrs)));

  D3D11_DEPTH_STENCIL_DESC dsd;
  memset(&dsd, 0, sizeof dsd);
  dsd.DepthEnable = TRUE;
  dsd.DepthFunc = D3D11_COMPARISON_NEVER;
  ID3D11DepthStencilState *hdss = NULL;
  CHECK(SUCCEEDED(ID3D11Device_CreateDepthStencilState(hdev, &dsd, &hdss)));

  D3D11_BUFFER_DESC cbd;
  memset(&cbd, 0, sizeof cbd);
  cbd.ByteWidth = 16;
  cbd.Usage = D3D11_USAGE_DEFAULT;
  cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  ID3D11Buffer *hcb = NULL;
  CHECK(SUCCEEDED(ID3D11Device_CreateBuffer(hdev, &cbd, NULL, &hcb)));

  D3D11_QUERY_DESC pqd;
  memset(&pqd, 0, sizeof pqd);
  pqd.Query = D3D11_QUERY_OCCLUSION_PREDICATE;
  ID3D11Predicate *hpred = NULL;
  CHECK(SUCCEEDED(ID3D11Device_CreatePredicate(hdev, &pqd, &hpred)));
  /* Issue an empty occlusion predicate (0 samples passed -> FALSE when PredicateValue == FALSE). */
  ID3D11DeviceContext_Begin(hctx, (ID3D11Asynchronous *)hpred);
  ID3D11DeviceContext_End(hctx, (ID3D11Asynchronous *)hpred);

  /* Bind all hostile states on the host context, including target_srv at PS slot 0! */
  const float bf[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  const D3D11_VIEWPORT hvp = {1.0f, 2.0f, 3.0f, 4.0f, 0.0f, 1.0f};
  const D3D11_RECT hsc = {0, 0, 0, 0};
  ID3D11DeviceContext_OMSetBlendState(hctx, hbs, bf, 0x0u); /* sample mask 0! */
  ID3D11DeviceContext_RSSetState(hctx, hrs);
  ID3D11DeviceContext_RSSetViewports(hctx, 1, &hvp);
  ID3D11DeviceContext_RSSetScissorRects(hctx, 1, &hsc);
  ID3D11DeviceContext_OMSetDepthStencilState(hctx, hdss, 77u);
  ID3D11DeviceContext_VSSetConstantBuffers(hctx, 13, 1, &hcb);
  ID3D11DeviceContext_PSSetShaderResources(hctx, 0, 1, &target_srv);
  ID3D11DeviceContext_SetPredication(hctx, hpred, FALSE);

  pion_gpu_host_texture ht;
  memset(&ht, 0, sizeof ht);
  ht.struct_size = PION_GPU_HOST_TEXTURE_V1_SIZE;
  ht.texture = htex, ht.w = W, ht.h = H, ht.fmt = PION_GPU_FMT_RGBA8_UNORM, ht.levels = 1;
  int64_t art = pion_gpu_rt_wrap(adev, &ht, PION_GPU_FMT_NONE, 1, &err);
  CHECK_HANDLE(art, "rt_wrap hostile", &err);
  int64_t apipe = make_solid_pipe(adev, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  CHECK_HANDLE(apipe, "make_solid_pipe hostile", &err);
  int64_t avb = pion_gpu_buffer_new(adev, PION_GPU_BUF_VERTEX, QUAD_XY, sizeof QUAD_XY, &err);
  CHECK_HANDLE(avb, "buffer_new hostile vb", &err);
  int64_t aub = pion_gpu_buffer_new(adev, PION_GPU_BUF_UNIFORM, green, sizeof green, &err);
  CHECK_HANDLE(aub, "buffer_new hostile ub", &err);

  /* First: a refused pass (viewport outside target) must not touch host state or target. */
  wb bad_ps = encode_solid_pass(W + 1, H, 1, bg, 0, 1.0f, apipe, avb, aub);
  CHECK_EQ(pion_gpu_render_pass_host(adev, art, bad_ps.p, (int64_t)bad_ps.n, hctx, &err),
           PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  free(bad_ps.p);

  /* Now: accepted pass must draw green cleanly despite hostile host state. */
  wb ps = encode_solid_pass(W, H, 1, bg, 0, 1.0f, apipe, avb, aub);
  CHECK_EQ(pion_gpu_render_pass_host(adev, art, ps.p, (int64_t)ps.n, hctx, &err), PION_GPU_OK);
  free(ps.p);

  /* Verify EVERY hostile host state item was restored identically by SwapDeviceContextState! */
  ID3D11BlendState *gbs = NULL;
  float gbf[4] = {0};
  UINT gmask = 0xFFFFFFFFu;
  ID3D11DeviceContext_OMGetBlendState(hctx, &gbs, gbf, &gmask);
  CHECK(gbs == hbs && gmask == 0u && gbf[0] == 0.25f && gbf[1] == 0.5f);
  if (gbs) ID3D11BlendState_Release(gbs);

  ID3D11RasterizerState *grs = NULL;
  ID3D11DeviceContext_RSGetState(hctx, &grs);
  CHECK(grs == hrs);
  if (grs) ID3D11RasterizerState_Release(grs);

  D3D11_VIEWPORT gvp;
  UINT nv = 1;
  memset(&gvp, 0, sizeof gvp);
  ID3D11DeviceContext_RSGetViewports(hctx, &nv, &gvp);
  CHECK(nv == 1 && gvp.TopLeftX == 1.0f && gvp.TopLeftY == 2.0f && gvp.Width == 3.0f &&
        gvp.Height == 4.0f);

  ID3D11DepthStencilState *gdss = NULL;
  UINT gsref = 0;
  ID3D11DeviceContext_OMGetDepthStencilState(hctx, &gdss, &gsref);
  CHECK(gdss == hdss && gsref == 77u);
  if (gdss) ID3D11DepthStencilState_Release(gdss);

  ID3D11Buffer *gcb = NULL;
  ID3D11DeviceContext_VSGetConstantBuffers(hctx, 13, 1, &gcb);
  CHECK(gcb == hcb);
  if (gcb) ID3D11Buffer_Release(gcb);

  ID3D11ShaderResourceView *gsrv = NULL;
  ID3D11DeviceContext_PSGetShaderResources(hctx, 0, 1, &gsrv);
  CHECK(gsrv == target_srv);
  if (gsrv) ID3D11ShaderResourceView_Release(gsrv);

  ID3D11Predicate *gpred = NULL;
  BOOL gpval = TRUE;
  ID3D11DeviceContext_GetPredication(hctx, &gpred, &gpval);
  CHECK(gpred == hpred && gpval == FALSE);
  if (gpred) ID3D11Predicate_Release(gpred);

  /* Clear host context state before readback, then confirm green quad rendered cleanly. */
  ID3D11DeviceContext_ClearState(hctx);
  unsigned char px[16 * 16 * 4];
  host_readback(hdev, hctx, htex, W, H, 4, DXGI_FORMAT_R8G8B8A8_UNORM, px);
  CHECK(px[(8 * W + 8) * 4 + 0] == 0 && px[(8 * W + 8) * 4 + 1] == 255 &&
        px[(8 * W + 8) * 4 + 2] == 0 && px[(8 * W + 8) * 4 + 3] == 255);
  CHECK(px[(1 * W + 1) * 4 + 0] == 0 && px[(1 * W + 1) * 4 + 1] == 0);

  pion_gpu_buffer_destroy(adev, aub);
  pion_gpu_buffer_destroy(adev, avb);
  pion_gpu_pipeline_destroy(adev, apipe);
  pion_gpu_rt_destroy(adev, art);
  ID3D11Predicate_Release(hpred);
  ID3D11Buffer_Release(hcb);
  ID3D11DepthStencilState_Release(hdss);
  ID3D11RasterizerState_Release(hrs);
  ID3D11BlendState_Release(hbs);
  ID3D11ShaderResourceView_Release(target_srv);
  ID3D11Texture2D_Release(htex);
}

/* ---- Test 3: Negative cases, aliasing, buffer update ordering, unsupported calls ---- */

static void test_negatives_aliasing_and_updates(ID3D11Device *hdev, ID3D11DeviceContext *hctx,
                                                int64_t adev) {
  char *err = NULL;
  const int W = 8, H = 8;

  /* 3a. Deferred context rejected as device_adopt context and as render_pass_host host_cmd. */
  ID3D11DeviceContext *def_ctx = NULL;
  CHECK(SUCCEEDED(ID3D11Device_CreateDeferredContext(hdev, 0, &def_ctx)) && def_ctx != NULL);
  {
    pion_gpu_host_device hd;
    memset(&hd, 0, sizeof hd);
    hd.struct_size = PION_GPU_HOST_DEVICE_V1_SIZE;
    hd.backend = PION_GPU_HOST_D3D11;
    hd.device = hdev;
    hd.context = def_ctx;
    CHECK_EQ(pion_gpu_device_adopt(&hd, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
  }

  /* 3b. SINGLETHREADED device rejected. */
  {
    ID3D11Device *st_dev = NULL;
    ID3D11DeviceContext *st_ctx = NULL;
    D3D_FEATURE_LEVEL st_fl;
    if (SUCCEEDED(create_host_device(D3D11_CREATE_DEVICE_SINGLETHREADED, &st_dev, &st_ctx,
                                     &st_fl))) {
      pion_gpu_host_device hd;
      memset(&hd, 0, sizeof hd);
      hd.struct_size = PION_GPU_HOST_DEVICE_V1_SIZE;
      hd.backend = PION_GPU_HOST_D3D11;
      hd.device = st_dev;
      hd.context = st_ctx;
      CHECK_EQ(pion_gpu_device_adopt(&hd, &err), PION_GPU_E_INVALID_ARGUMENT);
      drop_err(&err);
      ID3D11DeviceContext_Release(st_ctx);
      ID3D11Device_Release(st_dev);
    }
  }

  /* 3c. Foreign device + wrong COM object type (ID3D11Buffer) rejected. */
  ID3D11Device *other_dev = NULL;
  ID3D11DeviceContext *other_ctx = NULL;
  D3D_FEATURE_LEVEL other_fl;
  CHECK(SUCCEEDED(create_host_device(0, &other_dev, &other_ctx, &other_fl)));
  D3D11_BUFFER_DESC bd;
  memset(&bd, 0, sizeof bd);
  bd.ByteWidth = 16, bd.Usage = D3D11_USAGE_DEFAULT, bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
  ID3D11Buffer *raw_buf = NULL;
  CHECK(SUCCEEDED(ID3D11Device_CreateBuffer(hdev, &bd, NULL, &raw_buf)));
  {
    pion_gpu_host_device hd;
    memset(&hd, 0, sizeof hd);
    hd.struct_size = PION_GPU_HOST_DEVICE_V1_SIZE;
    hd.backend = PION_GPU_HOST_D3D11;
    hd.device = raw_buf, hd.context = hctx;
    CHECK_EQ(pion_gpu_device_adopt(&hd, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    hd.device = hdev, hd.context = raw_buf;
    CHECK_EQ(pion_gpu_device_adopt(&hd, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    hd.device = hdev, hd.context = other_ctx;
    CHECK_EQ(pion_gpu_device_adopt(&hd, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
  }

  /* 3d. Texture wrap / RT wrap rejections: foreign, TYPELESS, MSAA, bind flags, size, mip,
   * array, cube, wrong COM type. */
  pion_gpu_host_texture ht;
  memset(&ht, 0, sizeof ht);
  ht.struct_size = PION_GPU_HOST_TEXTURE_V1_SIZE;
  ht.w = W, ht.h = H, ht.fmt = PION_GPU_FMT_RGBA8_UNORM, ht.levels = 1;

  /* Wrong COM type (ID3D11Buffer as texture) */
  ht.texture = raw_buf;
  CHECK_EQ(pion_gpu_texture_wrap(adev, &ht, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  CHECK_EQ(pion_gpu_rt_wrap(adev, &ht, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);

  /* Foreign device texture */
  ID3D11Texture2D *t_other = make_host_tex(other_dev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1,
                                           D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                                           0);
  ht.texture = t_other;
  CHECK_EQ(pion_gpu_texture_wrap(adev, &ht, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  CHECK_EQ(pion_gpu_rt_wrap(adev, &ht, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  ID3D11Texture2D_Release(t_other);

  /* TYPELESS texture */
  ID3D11Texture2D *t_typeless = make_host_tex(
      hdev, W, H, DXGI_FORMAT_R8G8B8A8_TYPELESS, 1, 1, 1,
      D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
  ht.texture = t_typeless;
  CHECK_EQ(pion_gpu_texture_wrap(adev, &ht, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  CHECK_EQ(pion_gpu_rt_wrap(adev, &ht, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  ID3D11Texture2D_Release(t_typeless);

  /* MSAA texture */
  ID3D11Texture2D *t_msaa = make_host_tex(hdev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 4,
                                          D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
  ht.texture = t_msaa;
  CHECK_EQ(pion_gpu_texture_wrap(adev, &ht, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  CHECK_EQ(pion_gpu_rt_wrap(adev, &ht, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  ID3D11Texture2D_Release(t_msaa);

  /* Missing bind flags */
  ID3D11Texture2D *t_rt_only =
      make_host_tex(hdev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, D3D11_BIND_RENDER_TARGET, 0);
  ID3D11Texture2D *t_srv_only =
      make_host_tex(hdev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, D3D11_BIND_SHADER_RESOURCE, 0);
  ht.texture = t_rt_only;
  CHECK_EQ(pion_gpu_texture_wrap(adev, &ht, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  ht.texture = t_srv_only;
  CHECK_EQ(pion_gpu_rt_wrap(adev, &ht, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  ID3D11Texture2D_Release(t_rt_only);
  ID3D11Texture2D_Release(t_srv_only);

  /* Array & cube textures */
  ID3D11Texture2D *t_arr = make_host_tex(hdev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 2, 1,
                                         D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
  ht.texture = t_arr;
  CHECK_EQ(pion_gpu_texture_wrap(adev, &ht, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  ID3D11Texture2D_Release(t_arr);

  ID3D11Texture2D *t_cube =
      make_host_tex(hdev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 6, 1, D3D11_BIND_SHADER_RESOURCE,
                    D3D11_RESOURCE_MISC_TEXTURECUBE);
  ht.texture = t_cube;
  CHECK_EQ(pion_gpu_texture_wrap(adev, &ht, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  ID3D11Texture2D_Release(t_cube);

  /* Single-slice texture with a disallowed MiscFlag so validation reaches the MiscFlags allowlist. */
  {
    ID3D11Texture2D *t_misc = make_host_tex(
        hdev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1,
        D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
        D3D11_RESOURCE_MISC_RESOURCE_CLAMP);
    if (t_misc) {
      ht.texture = t_misc;
      CHECK_EQ(pion_gpu_texture_wrap(adev, &ht, &err), PION_GPU_E_INVALID_ARGUMENT);
      drop_err(&err);
      CHECK_EQ(pion_gpu_rt_wrap(adev, &ht, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
      drop_err(&err);
      ID3D11Texture2D_Release(t_misc);
    } else {
      printf("gpu host (d3d11): note: D3D11_RESOURCE_MISC_RESOURCE_CLAMP unsupported on this "
             "feature level, skipping MiscFlags allowlist negative\n");
    }
  }

  /* Size & mip mismatch + Aliasing + Deferred context host_cmd + Buffer update ordering */
  ID3D11Texture2D *t_good = make_host_tex(hdev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1,
                                          D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
  ht.texture = t_good;
  ht.w = W + 2;
  CHECK_EQ(pion_gpu_texture_wrap(adev, &ht, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  ht.w = W, ht.levels = 2;
  CHECK_EQ(pion_gpu_texture_wrap(adev, &ht, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  ht.levels = 1;

  int64_t art = pion_gpu_rt_wrap(adev, &ht, PION_GPU_FMT_NONE, 1, &err);
  CHECK_HANDLE(art, "rt_wrap alias", &err);
  int64_t atex = pion_gpu_texture_wrap(adev, &ht, &err);
  CHECK_HANDLE(atex, "texture_wrap alias", &err);
  int64_t tpipe = make_tex_pipe(adev, PION_GPU_FMT_RGBA8_UNORM, 1, &err);
  CHECK_HANDLE(tpipe, "make_tex_pipe alias", &err);
  int64_t spipe = make_solid_pipe(adev, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  CHECK_HANDLE(spipe, "make_solid_pipe alias", &err);
  int64_t avb = pion_gpu_buffer_new(adev, PION_GPU_BUF_VERTEX, QUAD_XY, sizeof QUAD_XY, &err);
  CHECK_HANDLE(avb, "buffer_new alias vb", &err);
  int64_t auvb = pion_gpu_buffer_new(adev, PION_GPU_BUF_VERTEX, FULL_UV, sizeof FULL_UV, &err);
  CHECK_HANDLE(auvb, "buffer_new alias uvb", &err);
  int64_t asamp = pion_gpu_sampler_new(adev, PION_GPU_ADDR_CLAMP, PION_GPU_ADDR_CLAMP,
                                       PION_GPU_FILTER_NEAREST, PION_GPU_FILTER_NEAREST, 0, &err);
  CHECK_HANDLE(asamp, "sampler_new alias", &err);
  const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
  const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
  int64_t aub = pion_gpu_buffer_new(adev, PION_GPU_BUF_UNIFORM, red, sizeof red, &err);
  CHECK_HANDLE(aub, "buffer_new alias ub", &err);

  /* Aliasing: sampling `atex` while rendering into `art` (same ID3D11Texture2D) must be refused! */
  wb alias_ps = encode_tex_pass(W, H, 1, tpipe, auvb, atex, asamp);
  CHECK_EQ(pion_gpu_render_pass_host(adev, art, alias_ps.p, (int64_t)alias_ps.n, hctx, &err),
           PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  free(alias_ps.p);

  /* Deferred context & wrong COM type as host_cmd must fail and record zero commands. */
  const float clear_zero[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  wb ps0 = encode_solid_pass(W, H, 1, clear_zero, 0, 1.0f, 0, 0, 0);
  CHECK_EQ(pion_gpu_render_pass_host(adev, art, ps0.p, (int64_t)ps0.n, hctx, &err), PION_GPU_OK);
  free(ps0.p);
  wb draw_red = encode_solid_pass(W, H, 1, red, 0, 1.0f, spipe, avb, aub);
  CHECK_EQ(pion_gpu_render_pass_host(adev, art, draw_red.p, (int64_t)draw_red.n, def_ctx, &err),
           PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  CHECK_EQ(pion_gpu_render_pass_host(adev, art, draw_red.p, (int64_t)draw_red.n, raw_buf, &err),
           PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  ID3D11CommandList *clist = NULL;
  CHECK(SUCCEEDED(ID3D11DeviceContext_FinishCommandList(def_ctx, FALSE, &clist)));
  if (clist) {
    ID3D11DeviceContext_ExecuteCommandList(hctx, clist, FALSE);
    ID3D11CommandList_Release(clist);
  }
  unsigned char px[8 * 8 * 4];
  host_readback(hdev, hctx, t_good, W, H, 4, DXGI_FORMAT_R8G8B8A8_UNORM, px);
  CHECK(px[(4 * W + 4) * 4 + 0] == 0); /* still black: deferred ctx recorded nothing */

  /* Buffer update ordering: update A -> pass1 -> update B -> pass2. */
  ID3D11Texture2D *t2 = make_host_tex(hdev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1,
                                      D3D11_BIND_RENDER_TARGET, 0);
  pion_gpu_host_texture ht2 = ht;
  ht2.texture = t2;
  int64_t art2 = pion_gpu_rt_wrap(adev, &ht2, PION_GPU_FMT_NONE, 1, &err);
  CHECK(art2 > 0);
  CHECK_EQ(pion_gpu_buffer_update(adev, aub, 0, red, sizeof red, &err), PION_GPU_OK);
  CHECK_EQ(pion_gpu_render_pass_host(adev, art, draw_red.p, (int64_t)draw_red.n, hctx, &err),
           PION_GPU_OK);
  CHECK_EQ(pion_gpu_buffer_update(adev, aub, 0, blue, sizeof blue, &err), PION_GPU_OK);
  CHECK_EQ(pion_gpu_render_pass_host(adev, art2, draw_red.p, (int64_t)draw_red.n, hctx, &err),
           PION_GPU_OK);
  unsigned char px1[8 * 8 * 4], px2[8 * 8 * 4];
  host_readback(hdev, hctx, t_good, W, H, 4, DXGI_FORMAT_R8G8B8A8_UNORM, px1);
  host_readback(hdev, hctx, t2, W, H, 4, DXGI_FORMAT_R8G8B8A8_UNORM, px2);
  CHECK(px1[(4 * W + 4) * 4 + 0] == 255 && px1[(4 * W + 4) * 4 + 2] == 0);
  CHECK(px2[(4 * W + 4) * 4 + 0] == 0 && px2[(4 * W + 4) * 4 + 2] == 255);

  /* Predicated buffer_update: must succeed while a skipping predicate is active on the host
   * context and must restore the exact host predicate and value on return. First verify via a
   * positive control (predicated ClearRenderTargetView on a separate host texture) that the
   * predicate actually skips commands on this driver. */
  {
    D3D11_QUERY_DESC pqd;
    memset(&pqd, 0, sizeof pqd);
    pqd.Query = D3D11_QUERY_OCCLUSION_PREDICATE;
    ID3D11Predicate *pp = NULL;
    CHECK(SUCCEEDED(ID3D11Device_CreatePredicate(hdev, &pqd, &pp)));
    ID3D11DeviceContext_Begin(hctx, (ID3D11Asynchronous *)pp);
    ID3D11DeviceContext_End(hctx, (ID3D11Asynchronous *)pp);

    ID3D11Texture2D *t_ctrl = make_host_tex(hdev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1,
                                            D3D11_BIND_RENDER_TARGET, 0);
    ID3D11RenderTargetView *rtv_ctrl = NULL;
    CHECK(t_ctrl && SUCCEEDED(ID3D11Device_CreateRenderTargetView(hdev, (ID3D11Resource *)t_ctrl,
                                                                  NULL, &rtv_ctrl)));
    const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    const float magenta[4] = {1.0f, 0.0f, 1.0f, 1.0f};
    ID3D11DeviceContext_ClearRenderTargetView(hctx, rtv_ctrl, green);
    ID3D11DeviceContext_SetPredication(hctx, pp, FALSE);
    ID3D11DeviceContext_ClearRenderTargetView(hctx, rtv_ctrl, magenta);
    ID3D11DeviceContext_SetPredication(hctx, NULL, FALSE);
    unsigned char px_ctrl[8 * 8 * 4];
    host_readback(hdev, hctx, t_ctrl, W, H, 4, DXGI_FORMAT_R8G8B8A8_UNORM, px_ctrl);
    ID3D11RenderTargetView_Release(rtv_ctrl);
    ID3D11Texture2D_Release(t_ctrl);
    int pred_effective = (px_ctrl[0] == 0 && px_ctrl[1] == 255 && px_ctrl[2] == 0);
    if (pred_effective) {
      printf("gpu host (d3d11): predication positive control OK\n");
    } else {
      printf("gpu host (d3d11): note: predication did not skip ClearRenderTargetView on this "
             "driver, skipping predicated buffer_update pixel check\n");
    }

    ID3D11DeviceContext_SetPredication(hctx, pp, FALSE);
    CHECK_EQ(pion_gpu_buffer_update(adev, aub, 0, red, sizeof red, &err), PION_GPU_OK);
    ID3D11Predicate *gp = NULL;
    BOOL gv = TRUE;
    ID3D11DeviceContext_GetPredication(hctx, &gp, &gv);
    CHECK(gp == pp && gv == FALSE);
    if (gp) {
      ID3D11Predicate_Release(gp);
      gp = NULL;
    }
    CHECK_EQ(pion_gpu_render_pass_host(adev, art2, draw_red.p, (int64_t)draw_red.n, hctx, &err),
             PION_GPU_OK);
    gv = TRUE;
    ID3D11DeviceContext_GetPredication(hctx, &gp, &gv);
    CHECK(gp == pp && gv == FALSE);
    if (gp) {
      ID3D11Predicate_Release(gp);
    }
    ID3D11DeviceContext_SetPredication(hctx, NULL, FALSE);
    if (pred_effective) {
      unsigned char px3[8 * 8 * 4];
      host_readback(hdev, hctx, t2, W, H, 4, DXGI_FORMAT_R8G8B8A8_UNORM, px3);
      CHECK(px3[(4 * W + 4) * 4 + 0] == 255 && px3[(4 * W + 4) * 4 + 2] == 0);
    }
    ID3D11Predicate_Release(pp);
  }

  /* Unsupported calls on adopted device. */
  unsigned char mip_data[4 * 4 * 4];
  memset(mip_data, 255, sizeof mip_data);
  CHECK_EQ(pion_gpu_texture_new(adev, 4, 4, PION_GPU_FMT_RGBA8_UNORM, 1, mip_data, sizeof mip_data,
                                &err),
           PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  CHECK_EQ(pion_gpu_texture_generate_mipmaps(adev, atex, &err), PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  CHECK_EQ(pion_gpu_read_rgba8(adev, art, px1, sizeof px1, &err), PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  CHECK_EQ(pion_gpu_read_rgba16f(adev, art, px1, sizeof px1, &err), PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  CHECK_EQ(pion_gpu_render_pass(adev, art, draw_red.p, (int64_t)draw_red.n, &err),
           PION_GPU_E_UNSUPPORTED);
  drop_err(&err);

  free(draw_red.p);
  pion_gpu_rt_destroy(adev, art2);
  ID3D11Texture2D_Release(t2);
  pion_gpu_buffer_destroy(adev, aub);
  pion_gpu_sampler_destroy(adev, asamp);
  pion_gpu_buffer_destroy(adev, auvb);
  pion_gpu_buffer_destroy(adev, avb);
  pion_gpu_pipeline_destroy(adev, spipe);
  pion_gpu_pipeline_destroy(adev, tpipe);
  pion_gpu_texture_destroy(adev, atex);
  pion_gpu_rt_destroy(adev, art);
  ID3D11Texture2D_Release(t_good);
  ID3D11Buffer_Release(raw_buf);
  ID3D11DeviceContext_Release(other_ctx);
  ID3D11Device_Release(other_dev);
  ID3D11DeviceContext_Release(def_ctx);
}

/* ---- Pipeline jobs ---- */

#include "pion_gpu_job_test.h"

typedef struct dj_ctx {
  ID3D11Device *dev;
  ID3D11DeviceContext *ctx;
  ID3D11Texture2D *tex;
} dj_ctx;

static int64_t dj_adopt(void *p) {
  const dj_ctx *c = (const dj_ctx *)p;
  pion_gpu_host_device hd = {(uint32_t)sizeof hd, PION_GPU_HOST_D3D11, c->dev, c->ctx};
  return pion_gpu_device_adopt(&hd, NULL);
}

static int64_t dj_wrap(void *p, int64_t dev) {
  const dj_ctx *c = (const dj_ctx *)p;
  pion_gpu_host_texture ht = {(uint32_t)sizeof ht, c->tex, JT_W, JT_H, PION_GPU_FMT_RGBA8_UNORM, 1};
  return pion_gpu_rt_wrap(dev, &ht, PION_GPU_FMT_NONE, 1, NULL);
}

static int dj_pass(void *p, int64_t dev, int64_t rt, const void *pass, int64_t len, int submit,
                   char **err) {
  const dj_ctx *c = (const dj_ctx *)p;
  (void)submit;
  return pion_gpu_render_pass_host(dev, rt, pass, len, c->ctx, err);
}

static void dj_read(void *p, unsigned char px[4]) {
  const dj_ctx *c = (const dj_ctx *)p;
  unsigned char all[JT_W * JT_H * 4];
  memset(all, 9, sizeof all);
  host_readback(c->dev, c->ctx, c->tex, JT_W, JT_H, 4, DXGI_FORMAT_R8G8B8A8_UNORM, all);
  memcpy(px, all + (JT_H / 2 * JT_W + JT_W / 2) * 4, 4);
}

static void dj_worker(void *p, int slot) {
  (void)p;
  (void)slot;
}

#ifdef PION_GPU_TESTING
void pion_gpu_test_d3d11_remove_next(void);
static void dj_lose(int mode) {
  (void)mode;
  pion_gpu_test_d3d11_remove_next();
}
#endif

static void test_pipeline_jobs(ID3D11Device *hdev, ID3D11DeviceContext *hctx, const char *self,
                               int child) {
  static dj_ctx c; /* static: an exit child's worker may still use it */
  c.dev = hdev;
  c.ctx = hctx;
  c.tex = make_host_tex(hdev, JT_W, JT_H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1,
                        D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
  CHECK(c.tex != NULL);
  static jt_env e;
  e.api = pion_gpu_host_api_v1();
  e.ctx = &c;
  e.adopt = dj_adopt;
  e.wrap_target = dj_wrap;
  e.pass = dj_pass;
  e.read = dj_read;
  e.enter_worker = dj_worker;
  e.leave_worker = dj_worker;
  e.two_steps = 1;
  e.heavy = 1000;
#ifdef PION_GPU_TESTING
  e.lose_next = dj_lose;
  e.lost_modes = 1;
  if (child) {
    jt_exit_child(&e, child - 1);
  }
#else
  (void)child;
#endif
  jt_run(&e, self);
  ID3D11Texture2D_Release(c.tex);
}

int main(int argc, char **argv) {
  SetEnvironmentVariableA("PION_GPU_NO_DISK_CACHE", "1");
  int child = jt_child_index(argc, argv);
  char *err = NULL;
#ifdef PION_GPU_HOST_ONLY
  CHECK_EQ(pion_gpu_device_new(&err), PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
#endif
  ID3D11Device *hdev = NULL;
  ID3D11DeviceContext *hctx = NULL;
  D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_10_0;
  HRESULT hr = create_host_device(0, &hdev, &hctx, &fl);
  CHECK(SUCCEEDED(hr) && hdev != NULL && hctx != NULL);
  if (FAILED(hr) || !hdev || !hctx) {
    return 1;
  }
  if (child) {
    test_pipeline_jobs(hdev, hctx, argv[0], child);
  }
  pion_gpu_host_device hd;
  memset(&hd, 0, sizeof hd);
  hd.struct_size = PION_GPU_HOST_DEVICE_V1_SIZE;
  hd.backend = PION_GPU_HOST_D3D11;
  hd.device = hdev;
  hd.context = hctx;
  int64_t adev = pion_gpu_device_adopt(&hd, &err);
  if (adev <= 0) {
    fprintf(stderr, "pion_gpu_device_adopt failed: %s\n", err ? err : "(null)");
    drop_err(&err);
    ID3D11DeviceContext_Release(hctx);
    ID3D11Device_Release(hdev);
    return 1;
  }
  CHECK(adev > 0);
#ifdef PION_GPU_TESTING
  {
    char info[384];
    if (pion_gpu_test_d3d11_adapter_info(adev, info, sizeof info) == PION_GPU_OK) {
      printf("gpu host (d3d11): %s\n", info);
    }
  }
#endif
  test_parity_and_formats(hdev, hctx, adev);
  test_hostile_state_isolation(hdev, hctx, adev);
  test_negatives_aliasing_and_updates(hdev, hctx, adev);
  pion_gpu_device_close(adev);
  test_pipeline_jobs(hdev, hctx, argv[0], 0);
  ID3D11DeviceContext_Release(hctx);
  ID3D11Device_Release(hdev);
  if (g_failed) {
    fprintf(stderr, "gpu host (d3d11): %d of %d checks failed\n", g_failed, g_checks);
    return 1;
  }
#ifdef PION_GPU_HOST_ONLY
  printf("gpu host-only (d3d11): %d checks ok\n", g_checks);
#else
  printf("gpu host (d3d11): %d checks ok\n", g_checks);
#endif
  return 0;
}
