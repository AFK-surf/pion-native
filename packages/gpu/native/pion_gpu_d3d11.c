/* Direct3D 11 backend of the GPU bridge (Windows): hardware device with automatic WARP
 * software fallback (feature level >= 10_0), offscreen render targets, dynamic loading of
 * `d3dcompiler_47.dll` from System32 for HLSL compilation (`vs_4_0` / `ps_4_0`, column-major)
 * and `D3DReflect` constant-buffer size reflection.
 *
 * Conventions match GLES 3 and Metal directly: color targets are R8G8B8A8_UNORM (never BGRA) /
 * R8G8B8A8_UNORM_SRGB / R16G16_FLOAT / R16G16B16A16_FLOAT, depth is D32_FLOAT or D24_UNORM_S8_UINT
 * (typeless when single-sample so it can also be bound as an SRV), framebuffer row 0 is the top
 * of the image, NDC y = +1 is the top, depth is 0..1, textures have v = 0 at row 0, and
 * `FrontCounterClockwise` matches clip-space winding.
 *
 * Constant buffers (BufferUsage::Uniform) are rounded up to a 16-byte multiple (max 64 KiB)
 * with a CPU shadow so arbitrary `(offset, len)` updates re-upload the whole cbuffer while
 * preserving the caller's logical size in the portable core for `ub_min_size` checks.
 * `PointList` is refused with `PION_GPU_E_UNSUPPORTED` because D3D11 has no variable point
 * size or point sprite coordinates.
 *
 * Only `d3d11` is linked; GUIDs are local `static const` copies (no `dxguid` / `uuid`), and
 * `d3dcompiler_47.dll` is loaded with `LOAD_LIBRARY_SEARCH_SYSTEM32`. */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>

#include "pion_gpu_backend.h"
#include "pion_gpu_host.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif

/* Local copies of COM IIDs so `dxguid` / `uuid` are never linked. */
static const GUID PG_IID_IUnknown = {
    0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const GUID PG_IID_ID3D11Device = {
    0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40}};
static const GUID PG_IID_ID3D11Device1 = {
    0xa04bfb29, 0x08ef, 0x43d6, {0xa4, 0x9c, 0xa9, 0xbd, 0xbd, 0xcb, 0xe6, 0x86}};
static const GUID PG_IID_ID3D11DeviceContext = {
    0xc0bfa96c, 0xe089, 0x44fb, {0x8e, 0xaf, 0x26, 0xf8, 0x79, 0x61, 0x90, 0xda}};
static const GUID PG_IID_ID3D11DeviceContext1 = {
    0xbb2c6faa, 0xb5fb, 0x4082, {0x8e, 0x6b, 0x38, 0x8b, 0x8c, 0xfa, 0x90, 0xe1}};
static const GUID PG_IID_ID3D11Texture2D = {
    0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
static const GUID PG_IID_ID3D11ShaderReflection = {
    0x8d536ca1, 0x0cca, 0x4956, {0xa8, 0x37, 0x78, 0x69, 0x63, 0x75, 0x55, 0x84}};

static int com_same_object(IUnknown *a, IUnknown *b) {
  if (!a || !b) {
    return 0;
  }
  IUnknown *ua = NULL, *ub = NULL;
  if (FAILED(IUnknown_QueryInterface(a, &PG_IID_IUnknown, (void **)&ua)) || !ua) {
    return 0;
  }
  if (FAILED(IUnknown_QueryInterface(b, &PG_IID_IUnknown, (void **)&ub)) || !ub) {
    IUnknown_Release(ua);
    return 0;
  }
  int same = (ua == ub);
  IUnknown_Release(ub);
  IUnknown_Release(ua);
  return same;
}

/* D3D11 constant buffer size cap (4096 float4 vectors = 64 KiB). */
#define PG_D3D11_MAX_CBUFFER_BYTES 65536u

typedef HRESULT(WINAPI *pg_d3d_compile_fn)(LPCVOID pSrcData, SIZE_T SrcDataSize,
                                           LPCSTR pSourceName, const D3D_SHADER_MACRO *pDefines,
                                           ID3DInclude *pInclude, LPCSTR pEntrypoint,
                                           LPCSTR pTarget, UINT Flags1, UINT Flags2,
                                           ID3DBlob **ppCode, ID3DBlob **ppErrorMsgs);

typedef HRESULT(WINAPI *pg_d3d_reflect_fn)(LPCVOID pSrcData, SIZE_T SrcDataSize, REFIID pInterface,
                                           void **ppReflector);

static INIT_ONCE g_d3dc_once = INIT_ONCE_STATIC_INIT;
static pg_d3d_compile_fn g_d3d_compile;
static pg_d3d_reflect_fn g_d3d_reflect;

static BOOL CALLBACK load_d3dcompiler_once(PINIT_ONCE once, PVOID param, PVOID *ctx) {
  (void)once;
  (void)param;
  (void)ctx;
  HMODULE mod = LoadLibraryExA("d3dcompiler_47.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!mod) {
    return TRUE;
  }
  FARPROC p_compile = GetProcAddress(mod, "D3DCompile");
  FARPROC p_reflect = GetProcAddress(mod, "D3DReflect");
  if (p_compile && p_reflect) {
    memcpy(&g_d3d_compile, &p_compile, sizeof g_d3d_compile);
    memcpy(&g_d3d_reflect, &p_reflect, sizeof g_d3d_reflect);
  } else {
    FreeLibrary(mod);
  }
  return TRUE;
}

static int ensure_d3dcompiler(char **err) {
#ifdef PION_GPU_TESTING
  const char *no_comp = getenv("PION_GPU_D3D11_NO_COMPILER");
  if (no_comp && !strcmp(no_comp, "1")) {
    pgb_set_err(err, "Direct3D 11 shader compiler (d3dcompiler_47.dll) is unavailable");
    return PION_GPU_E_UNSUPPORTED;
  }
#endif
  InitOnceExecuteOnce(&g_d3dc_once, load_d3dcompiler_once, NULL, NULL);
  if (!g_d3d_compile || !g_d3d_reflect) {
    pgb_set_err(err, "Direct3D 11 shader compiler (d3dcompiler_47.dll) is unavailable");
    return PION_GPU_E_UNSUPPORTED;
  }
  return PION_GPU_OK;
}

typedef struct pg_d3d_dev {
  ID3D11Device *dev;
  ID3D11DeviceContext *ctx;
  ID3D11DeviceContext1 *ctx1;           /* adopted devices only: SwapDeviceContextState */
  ID3DDeviceContextState *bridge_state; /* adopted devices only: isolated pass state */
  ID3D11Query *event_query;             /* self-created devices only */
  D3D_FEATURE_LEVEL fl;
  int adopted;
#ifdef PION_GPU_TESTING
  int ctx_allowed;          /* 1 only inside buffer_update / render_pass_host on adopted devices */
  int last_pass_init_clear; /* 1 if the most recent render pass issued a deferred initial clear */
#endif
  /* Lazy fullscreen pass that resolves a 4x MSAA depth buffer (sample 0) into a single-sample
   * depth texture on feature level 10_1+ (D3D11 ResolveSubresource does not support depth). */
  ID3D11VertexShader *dres_vs;
  ID3D11PixelShader *dres_ps;
  ID3D11RasterizerState *dres_rs;
  ID3D11DepthStencilState *dres_dss;
  int dres_state; /* 0: uninit, 1: ready, -1: unavailable */
} pg_d3d_dev;

/* Single access point for `d->ctx`. Under PION_GPU_TESTING, aborts if any call other than
 * `buffer_update` or `render_pass_host` touches the immediate context of an adopted device. */
static ID3D11DeviceContext *d3d_ctx(pg_d3d_dev *d) {
#ifdef PION_GPU_TESTING
  if (d->adopted && !d->ctx_allowed) {
    fprintf(stderr,
            "pion_gpu_d3d11: immediate context accessed outside buffer_update/render_pass_host "
            "on an adopted device\n");
    abort();
  }
#endif
  return d->ctx;
}

typedef struct pg_d3d_buf {
  ID3D11Buffer *buf;
  int usage;
  size_t size;
  size_t alloc_size;
  unsigned char *shadow; /* Uniform buffers only: alloc_size bytes, zero-padded to 16 B */
} pg_d3d_buf;

typedef struct pg_d3d_tex {
  ID3D11Texture2D *tex;
  ID3D11ShaderResourceView *srv;
  DXGI_FORMAT fmt;
  int w, h;
} pg_d3d_tex;

typedef struct pg_d3d_sampler {
  ID3D11SamplerState *state;
} pg_d3d_sampler;

typedef struct pg_d3d_rt {
  pg_d3d_tex color; /* resolved single-sample color texture; color.tex == NULL if depth-only */
  ID3D11Texture2D *msaa;
  ID3D11RenderTargetView *rtv;
  pg_d3d_tex depth; /* sampleable single-sample depth (or unresolved MSAA depth if srv == NULL) */
  ID3D11DepthStencilView *dsv;
  /* Multisampled depth resolve (samples > 1 on FL 10_1+): `msaa_depth` is rendered to through
   * `dsv` and resolved (sample 0) into `depth.tex` through `depth_resolve_dsv` after each pass. */
  ID3D11Texture2D *msaa_depth;
  ID3D11ShaderResourceView *msaa_depth_srv;
  ID3D11DepthStencilView *depth_resolve_dsv;
  DXGI_FORMAT color_dxgi;
  int w, h, samples;
  int needs_init_clear; /* adopted self-created target: clear lazily on first pass */
} pg_d3d_rt;

typedef struct pg_d3d_pipe {
  ID3D11VertexShader *vs;
  ID3D11PixelShader *ps;
  ID3D11InputLayout *layout;
  ID3D11RasterizerState *rs;
  ID3D11DepthStencilState *dss;
  ID3D11BlendState *bs;
  D3D11_PRIMITIVE_TOPOLOGY prim;
  int n_streams;
  UINT stream_stride[PION_GPU_MAX_VERTEX_BUFFERS];
} pg_d3d_pipe;

const char *pgb_backend_name(void) { return "d3d11"; }

static int hr_status(HRESULT hr) {
  if (hr == E_OUTOFMEMORY) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
      hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR) {
    return PION_GPU_E_DEVICE_LOST;
  }
  return PION_GPU_E_IO;
}

static void set_hr_err(char **err, const char *what, HRESULT hr) {
  if (!err || *err) {
    return;
  }
  char buf[256];
  snprintf(buf, sizeof buf, "%s (HRESULT 0x%08lx)", what, (unsigned long)hr);
  pgb_set_err(err, buf);
}

static void set_blob_err(char **err, const char *stage, ID3DBlob *blob, HRESULT hr) {
  if (!err || *err) {
    return;
  }
  if (blob) {
    const char *msg = (const char *)blob->lpVtbl->GetBufferPointer(blob);
    SIZE_T sz = blob->lpVtbl->GetBufferSize(blob);
    if (msg && sz > 0) {
      size_t slen = strlen(stage);
      char *out = (char *)malloc(slen + 2 + sz + 1);
      if (out) {
        memcpy(out, stage, slen);
        out[slen] = ':';
        out[slen + 1] = ' ';
        memcpy(out + slen + 2, msg, sz);
        out[slen + 2 + sz] = '\0';
        *err = out;
        return;
      }
    }
  }
  set_hr_err(err, stage, hr);
}

static DXGI_FORMAT color_dxgi_format(int fmt) {
  switch (fmt) {
    case PION_GPU_FMT_RGBA8_UNORM_SRGB:
      return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case PION_GPU_FMT_BGRA8_UNORM:
      return DXGI_FORMAT_B8G8R8A8_UNORM;
    case PION_GPU_FMT_RG16_FLOAT:
      return DXGI_FORMAT_R16G16_FLOAT;
    case PION_GPU_FMT_RGBA16_FLOAT:
      return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case PION_GPU_FMT_RGBA32_FLOAT:
      return DXGI_FORMAT_R32G32B32A32_FLOAT;
    default:
      return DXGI_FORMAT_R8G8B8A8_UNORM;
  }
}

static int texel_size(int fmt) {
  return fmt == PION_GPU_FMT_RGBA32_FLOAT ? 16 : fmt == PION_GPU_FMT_RGBA16_FLOAT ? 8 : 4;
}

static D3D11_COMPARISON_FUNC d3d_compare(int c) {
  switch (c) {
    case PION_GPU_CMP_NEVER:
      return D3D11_COMPARISON_NEVER;
    case PION_GPU_CMP_LESS:
      return D3D11_COMPARISON_LESS;
    case PION_GPU_CMP_EQUAL:
      return D3D11_COMPARISON_EQUAL;
    case PION_GPU_CMP_LEQUAL:
      return D3D11_COMPARISON_LESS_EQUAL;
    case PION_GPU_CMP_GREATER:
      return D3D11_COMPARISON_GREATER;
    case PION_GPU_CMP_NOTEQUAL:
      return D3D11_COMPARISON_NOT_EQUAL;
    case PION_GPU_CMP_GEQUAL:
      return D3D11_COMPARISON_GREATER_EQUAL;
    default:
      return D3D11_COMPARISON_ALWAYS;
  }
}

#ifndef PION_GPU_HOST_ONLY
static int wait_gpu(pg_d3d_dev *d, char **err) {
  ID3D11DeviceContext *ctx = d3d_ctx(d);
  ID3D11DeviceContext_End(ctx, (ID3D11Asynchronous *)d->event_query);
  ID3D11DeviceContext_Flush(ctx);
  for (;;) {
    HRESULT hr =
        ID3D11DeviceContext_GetData(ctx, (ID3D11Asynchronous *)d->event_query, NULL, 0, 0);
    if (hr == S_OK) {
      return PION_GPU_OK;
    }
    if (hr == S_FALSE) {
      Sleep(0);
      continue;
    }
    HRESULT reason = ID3D11Device_GetDeviceRemovedReason(d->dev);
    if (FAILED(reason)) {
      set_hr_err(err, "Direct3D 11 device lost", reason);
      return PION_GPU_E_DEVICE_LOST;
    }
    set_hr_err(err, "Direct3D 11 event query failed", hr);
    return hr_status(hr);
  }
}
#endif

/* ---- Device ---- */

#ifndef PION_GPU_HOST_ONLY
static HRESULT try_create_device(D3D_DRIVER_TYPE drv, ID3D11Device **dev, ID3D11DeviceContext **ctx,
                                 D3D_FEATURE_LEVEL *fl) {
  static const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                             D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
#ifdef PION_GPU_TESTING
  const char *max_fl = getenv("PION_GPU_D3D11_MAX_FL");
  if (max_fl && !strcmp(max_fl, "10_0")) {
    return D3D11CreateDevice(NULL, drv, NULL, 0, levels + 3, 1, D3D11_SDK_VERSION, dev, fl, ctx);
  }
#endif
  HRESULT hr = D3D11CreateDevice(NULL, drv, NULL, 0, levels, 4, D3D11_SDK_VERSION, dev, fl, ctx);
  if (hr == E_INVALIDARG) {
    hr = D3D11CreateDevice(NULL, drv, NULL, 0, levels + 1, 3, D3D11_SDK_VERSION, dev, fl, ctx);
  }
  return hr;
}
#endif

static int fmt_supports_rt(ID3D11Device *dev, DXGI_FORMAT fmt) {
  UINT sup = 0;
  if (FAILED(ID3D11Device_CheckFormatSupport(dev, fmt, &sup))) {
    return 0;
  }
  const UINT need = D3D11_FORMAT_SUPPORT_RENDER_TARGET | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE;
  return (sup & need) == need;
}

static int fmt_supports_rt_bind(ID3D11Device *dev, DXGI_FORMAT fmt) {
  UINT sup = 0;
  if (FAILED(ID3D11Device_CheckFormatSupport(dev, fmt, &sup))) {
    return 0;
  }
  return (sup & D3D11_FORMAT_SUPPORT_RENDER_TARGET) != 0;
}

static int fmt_supports_msaa4(ID3D11Device *dev, DXGI_FORMAT fmt) {
  UINT q = 0;
  return SUCCEEDED(ID3D11Device_CheckMultisampleQualityLevels(dev, fmt, 4, &q)) && q > 0;
}

static void fill_caps(ID3D11Device *dev, D3D_FEATURE_LEVEL fl, int adopted, pgb_caps *caps) {
  caps->max_texture_dim = fl >= D3D_FEATURE_LEVEL_11_0 ? D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION
                                                       : D3D10_REQ_TEXTURE2D_U_OR_V_DIMENSION;
  caps->float_targets = fmt_supports_rt(dev, DXGI_FORMAT_R16G16B16A16_FLOAT) &&
                        fmt_supports_rt(dev, DXGI_FORMAT_R16G16_FLOAT);
  caps->float_msaa = caps->float_targets &&
                     fmt_supports_msaa4(dev, DXGI_FORMAT_R16G16B16A16_FLOAT) &&
                     fmt_supports_msaa4(dev, DXGI_FORMAT_R16G16_FLOAT);
  caps->msaa_4x = fmt_supports_msaa4(dev, DXGI_FORMAT_R8G8B8A8_UNORM) &&
                  fmt_supports_msaa4(dev, DXGI_FORMAT_D24_UNORM_S8_UINT);
  caps->depth_resolve_4x =
      caps->msaa_4x && fl >= D3D_FEATURE_LEVEL_10_1 && ensure_d3dcompiler(NULL) == PION_GPU_OK;
  caps->bgra8_targets = adopted ? fmt_supports_rt_bind(dev, DXGI_FORMAT_B8G8R8A8_UNORM) : 0;
}

int pgb_device_new(void **out, pgb_caps *caps, char **err) {
#ifdef PION_GPU_HOST_ONLY
  (void)out;
  (void)caps;
  pgb_set_err(err, "self-created Direct3D 11 devices are disabled under PION_GPU_HOST_ONLY");
  return PION_GPU_E_UNSUPPORTED;
#else
  ID3D11Device *dev = NULL;
  ID3D11DeviceContext *ctx = NULL;
  D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_10_0;
  HRESULT hr = E_FAIL;
#ifdef PION_GPU_TESTING
  const char *force_warp = getenv("PION_GPU_D3D11_FORCE_WARP");
  const char *no_warp = getenv("PION_GPU_D3D11_NO_WARP");
  int warp_only = force_warp && !strcmp(force_warp, "1");
  int allow_warp = !(no_warp && !strcmp(no_warp, "1"));
  if (!warp_only) {
    hr = try_create_device(D3D_DRIVER_TYPE_HARDWARE, &dev, &ctx, &fl);
  }
  if (warp_only || (FAILED(hr) && allow_warp)) {
    hr = try_create_device(D3D_DRIVER_TYPE_WARP, &dev, &ctx, &fl);
  }
#else
  hr = try_create_device(D3D_DRIVER_TYPE_HARDWARE, &dev, &ctx, &fl);
  if (FAILED(hr)) {
    hr = try_create_device(D3D_DRIVER_TYPE_WARP, &dev, &ctx, &fl);
  }
#endif
  if (FAILED(hr) || !dev || !ctx) {
    if (ctx) {
      ID3D11DeviceContext_Release(ctx);
    }
    if (dev) {
      ID3D11Device_Release(dev);
    }
    set_hr_err(err, "Direct3D 11 unavailable: D3D11CreateDevice failed", hr);
    return PION_GPU_E_UNSUPPORTED;
  }
  D3D11_QUERY_DESC qd;
  memset(&qd, 0, sizeof qd);
  qd.Query = D3D11_QUERY_EVENT;
  ID3D11Query *eq = NULL;
  hr = ID3D11Device_CreateQuery(dev, &qd, &eq);
  if (FAILED(hr) || !eq) {
    ID3D11DeviceContext_Release(ctx);
    ID3D11Device_Release(dev);
    set_hr_err(err, "Direct3D 11 CreateQuery(EVENT) failed", hr);
    return hr_status(hr);
  }
  pg_d3d_dev *d = (pg_d3d_dev *)calloc(1, sizeof *d);
  if (!d) {
    ID3D11Query_Release(eq);
    ID3D11DeviceContext_Release(ctx);
    ID3D11Device_Release(dev);
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  d->dev = dev;
  d->ctx = ctx;
  d->event_query = eq;
  d->fl = fl;
  fill_caps(dev, fl, 0, caps);
  *out = d;
  return PION_GPU_OK;
#endif
}

void pgb_device_free(void *dev) {
  pg_d3d_dev *d = (pg_d3d_dev *)dev;
  if (!d) {
    return;
  }
  /* Adopted devices never touch the host context on close (only release retained references). */
  if (!d->adopted && d->ctx) {
    ID3D11DeviceContext *ctx = d3d_ctx(d);
    ID3D11DeviceContext_ClearState(ctx);
    ID3D11DeviceContext_Flush(ctx);
  }
  if (d->bridge_state) {
    ID3DDeviceContextState_Release(d->bridge_state);
  }
  if (d->ctx1) {
    ID3D11DeviceContext1_Release(d->ctx1);
  }
  if (d->dres_dss) {
    ID3D11DepthStencilState_Release(d->dres_dss);
  }
  if (d->dres_rs) {
    ID3D11RasterizerState_Release(d->dres_rs);
  }
  if (d->dres_ps) {
    ID3D11PixelShader_Release(d->dres_ps);
  }
  if (d->dres_vs) {
    ID3D11VertexShader_Release(d->dres_vs);
  }
  if (d->event_query) {
    ID3D11Query_Release(d->event_query);
  }
  if (d->ctx) {
    ID3D11DeviceContext_Release(d->ctx);
  }
  if (d->dev) {
    ID3D11Device_Release(d->dev);
  }
  free(d);
}

int pgb_enter(void *dev) {
  (void)dev;
  return PION_GPU_OK;
}

int pgb_leave(void *dev) {
  (void)dev;
  return PION_GPU_OK;
}

/* ---- Buffers ---- */

int pgb_buffer_new(void *dev, int usage, const void *data, size_t len, void **out) {
  pg_d3d_dev *d = (pg_d3d_dev *)dev;
  if (usage == PION_GPU_BUF_UNIFORM && len > PG_D3D11_MAX_CBUFFER_BYTES) {
    return PION_GPU_E_UNSUPPORTED;
  }
  pg_d3d_buf *b = (pg_d3d_buf *)calloc(1, sizeof *b);
  if (!b) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  b->usage = usage;
  b->size = len;
  b->alloc_size = usage == PION_GPU_BUF_UNIFORM ? ((len + 15u) & ~(size_t)15u) : len;
  const void *init_ptr = data;
  if (usage == PION_GPU_BUF_UNIFORM) {
    b->shadow = (unsigned char *)calloc(1, b->alloc_size);
    if (!b->shadow) {
      free(b);
      return PION_GPU_E_OUT_OF_MEMORY;
    }
    memcpy(b->shadow, data, len);
    init_ptr = b->shadow;
  }
  D3D11_BUFFER_DESC bd;
  memset(&bd, 0, sizeof bd);
  bd.ByteWidth = (UINT)b->alloc_size;
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = usage == PION_GPU_BUF_UNIFORM  ? D3D11_BIND_CONSTANT_BUFFER
                 : usage == PION_GPU_BUF_VERTEX ? D3D11_BIND_VERTEX_BUFFER
                                                : D3D11_BIND_INDEX_BUFFER;
  D3D11_SUBRESOURCE_DATA init;
  memset(&init, 0, sizeof init);
  init.pSysMem = init_ptr;
  HRESULT hr = ID3D11Device_CreateBuffer(d->dev, &bd, &init, &b->buf);
  if (FAILED(hr) || !b->buf) {
    free(b->shadow);
    free(b);
    return hr_status(hr);
  }
  *out = b;
  return PION_GPU_OK;
}

int pgb_buffer_write(void *dev, void *buf, size_t offset, const void *data, size_t len) {
  pg_d3d_dev *d = (pg_d3d_dev *)dev;
  pg_d3d_buf *b = (pg_d3d_buf *)buf;
#ifdef PION_GPU_TESTING
  d->ctx_allowed = 1;
#endif
  ID3D11DeviceContext *ctx = d3d_ctx(d);
  /* UpdateSubresource obeys D3D11 predication: suspend any active host predicate around the upload
   * on adopted devices and restore it identically before returning. This is the only command
   * issued directly on the host's active context state; any future command added here must guard
   * predication the same way. */
  ID3D11Predicate *saved_pred = NULL;
  BOOL saved_pred_val = FALSE;
  if (d->adopted) {
    ID3D11DeviceContext_GetPredication(ctx, &saved_pred, &saved_pred_val);
    if (saved_pred) {
      ID3D11DeviceContext_SetPredication(ctx, NULL, FALSE);
    }
  }
  if (b->usage == PION_GPU_BUF_UNIFORM) {
    /* Copy caller bytes into the CPU shadow immediately, then upload the full 16-byte-aligned
     * cbuffer (D3D11.0 does not support partial constant buffer UpdateSubresource). */
    memcpy(b->shadow + offset, data, len);
    ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)b->buf, 0, NULL, b->shadow, 0, 0);
  } else {
    D3D11_BOX box;
    box.left = (UINT)offset;
    box.top = 0;
    box.front = 0;
    box.right = (UINT)(offset + len);
    box.bottom = 1;
    box.back = 1;
    ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)b->buf, 0, &box, data, 0, 0);
  }
  if (saved_pred) {
    ID3D11DeviceContext_SetPredication(ctx, saved_pred, saved_pred_val);
    ID3D11Predicate_Release(saved_pred);
  }
#ifdef PION_GPU_TESTING
  d->ctx_allowed = 0;
#endif
  HRESULT reason = ID3D11Device_GetDeviceRemovedReason(d->dev);
  if (FAILED(reason)) {
    return PION_GPU_E_DEVICE_LOST;
  }
  return PION_GPU_OK;
}

void pgb_buffer_free(void *dev, void *buf) {
  (void)dev;
  pg_d3d_buf *b = (pg_d3d_buf *)buf;
  if (!b) {
    return;
  }
  if (b->buf) {
    ID3D11Buffer_Release(b->buf);
  }
  free(b->shadow);
  free(b);
}

/* ---- Textures and samplers ---- */

int pgb_texture_new(void *dev, int w, int h, int fmt, int mipmaps, const void *data, void **out,
                    char **err) {
  pg_d3d_dev *d = (pg_d3d_dev *)dev;
  if (d->adopted && mipmaps) {
    pgb_set_err(err, "mipmapped texture_new is not supported on adopted Direct3D 11 devices");
    return PION_GPU_E_UNSUPPORTED;
  }
  DXGI_FORMAT dfmt = color_dxgi_format(fmt);
  size_t row = (size_t)w * (size_t)texel_size(fmt);
  size_t total = row * (size_t)h;
  void *zero = NULL;
  if (!data) {
    zero = calloc(1, total);
    if (!zero) {
      return PION_GPU_E_OUT_OF_MEMORY;
    }
    data = zero;
  }
  pg_d3d_tex *t = (pg_d3d_tex *)calloc(1, sizeof *t);
  if (!t) {
    free(zero);
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  t->fmt = dfmt;
  t->w = w;
  t->h = h;
  D3D11_TEXTURE2D_DESC td;
  memset(&td, 0, sizeof td);
  td.Width = (UINT)w;
  td.Height = (UINT)h;
  td.MipLevels = mipmaps ? 0 : 1;
  td.ArraySize = 1;
  td.Format = dfmt;
  td.SampleDesc.Count = 1;
  td.SampleDesc.Quality = 0;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (mipmaps ? D3D11_BIND_RENDER_TARGET : 0);
  td.MiscFlags = mipmaps ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0;

  D3D11_SUBRESOURCE_DATA init;
  memset(&init, 0, sizeof init);
  init.pSysMem = data;
  init.SysMemPitch = (UINT)row;
  init.SysMemSlicePitch = (UINT)total;

  HRESULT hr = ID3D11Device_CreateTexture2D(d->dev, &td, mipmaps ? NULL : &init, &t->tex);
  if (FAILED(hr) || !t->tex) {
    free(zero);
    free(t);
    set_hr_err(err, "Direct3D 11 CreateTexture2D failed", hr);
    return hr_status(hr);
  }
  D3D11_SHADER_RESOURCE_VIEW_DESC sd;
  memset(&sd, 0, sizeof sd);
  sd.Format = dfmt;
  sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  sd.Texture2D.MostDetailedMip = 0;
  sd.Texture2D.MipLevels = (UINT)-1;
  hr = ID3D11Device_CreateShaderResourceView(d->dev, (ID3D11Resource *)t->tex, &sd, &t->srv);
  if (FAILED(hr) || !t->srv) {
    ID3D11Texture2D_Release(t->tex);
    free(zero);
    free(t);
    set_hr_err(err, "Direct3D 11 CreateShaderResourceView failed", hr);
    return hr_status(hr);
  }
  if (mipmaps) {
    ID3D11DeviceContext *ctx = d3d_ctx(d);
    ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)t->tex, 0, NULL, data, (UINT)row,
                                          (UINT)total);
    ID3D11DeviceContext_GenerateMips(ctx, t->srv);
  }
  free(zero);
  HRESULT reason = ID3D11Device_GetDeviceRemovedReason(d->dev);
  if (FAILED(reason)) {
    ID3D11ShaderResourceView_Release(t->srv);
    ID3D11Texture2D_Release(t->tex);
    free(t);
    set_hr_err(err, "Direct3D 11 device lost", reason);
    return PION_GPU_E_DEVICE_LOST;
  }
  *out = t;
  return PION_GPU_OK;
}

void pgb_texture_free(void *dev, void *tex) {
  (void)dev;
  pg_d3d_tex *t = (pg_d3d_tex *)tex;
  if (!t) {
    return;
  }
  if (t->srv) {
    ID3D11ShaderResourceView_Release(t->srv);
  }
  if (t->tex) {
    ID3D11Texture2D_Release(t->tex);
  }
  free(t);
}

int pgb_texture_generate_mipmaps(void *dev, void *tex, char **err) {
#ifdef PION_GPU_HOST_ONLY
  (void)dev;
  (void)tex;
  pgb_set_err(err, "generate_mipmaps is disabled under PION_GPU_HOST_ONLY");
  return PION_GPU_E_UNSUPPORTED;
#else
  pg_d3d_dev *d = (pg_d3d_dev *)dev;
  pg_d3d_tex *t = (pg_d3d_tex *)tex;
  ID3D11DeviceContext_GenerateMips(d3d_ctx(d), t->srv);
  HRESULT reason = ID3D11Device_GetDeviceRemovedReason(d->dev);
  if (FAILED(reason)) {
    set_hr_err(err, "Direct3D 11 device lost", reason);
    return PION_GPU_E_DEVICE_LOST;
  }
  return PION_GPU_OK;
#endif
}

static D3D11_TEXTURE_ADDRESS_MODE address_mode(int m) {
  return m == PION_GPU_ADDR_REPEAT   ? D3D11_TEXTURE_ADDRESS_WRAP
         : m == PION_GPU_ADDR_MIRROR ? D3D11_TEXTURE_ADDRESS_MIRROR
                                     : D3D11_TEXTURE_ADDRESS_CLAMP;
}

static D3D11_FILTER d3d_filter(int min, int mag, int compare) {
  int min_l = min == PION_GPU_FILTER_LINEAR || min == PION_GPU_FILTER_LINEAR_MIPMAP_NEAREST ||
              min == PION_GPU_FILTER_LINEAR_MIPMAP_LINEAR;
  int mag_l = mag == PION_GPU_FILTER_LINEAR;
  int mip_l = min == PION_GPU_FILTER_NEAREST_MIPMAP_LINEAR ||
              min == PION_GPU_FILTER_LINEAR_MIPMAP_LINEAR;
  int idx = (min_l << 2) | (mag_l << 1) | mip_l;
  static const D3D11_FILTER normal[8] = {
      D3D11_FILTER_MIN_MAG_MIP_POINT,
      D3D11_FILTER_MIN_MAG_POINT_MIP_LINEAR,
      D3D11_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT,
      D3D11_FILTER_MIN_POINT_MAG_MIP_LINEAR,
      D3D11_FILTER_MIN_LINEAR_MAG_MIP_POINT,
      D3D11_FILTER_MIN_LINEAR_MAG_POINT_MIP_LINEAR,
      D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT,
      D3D11_FILTER_MIN_MAG_MIP_LINEAR,
  };
  static const D3D11_FILTER cmp[8] = {
      D3D11_FILTER_COMPARISON_MIN_MAG_MIP_POINT,
      D3D11_FILTER_COMPARISON_MIN_MAG_POINT_MIP_LINEAR,
      D3D11_FILTER_COMPARISON_MIN_POINT_MAG_LINEAR_MIP_POINT,
      D3D11_FILTER_COMPARISON_MIN_POINT_MAG_MIP_LINEAR,
      D3D11_FILTER_COMPARISON_MIN_LINEAR_MAG_MIP_POINT,
      D3D11_FILTER_COMPARISON_MIN_LINEAR_MAG_POINT_MIP_LINEAR,
      D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT,
      D3D11_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR,
  };
  return compare != PION_GPU_CMP_NONE ? cmp[idx] : normal[idx];
}

int pgb_sampler_new(void *dev, const pgb_sampler_desc *sd, void **out) {
  pg_d3d_dev *d = (pg_d3d_dev *)dev;
  int is_mipmapped = sd->min != PION_GPU_FILTER_NEAREST && sd->min != PION_GPU_FILTER_LINEAR;
  D3D11_SAMPLER_DESC desc;
  memset(&desc, 0, sizeof desc);
  desc.Filter = d3d_filter(sd->min, sd->mag, sd->compare);
  desc.AddressU = address_mode(sd->wrap_s);
  desc.AddressV = address_mode(sd->wrap_t);
  desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  desc.MipLODBias = 0.0f;
  desc.MaxAnisotropy = 1;
  desc.ComparisonFunc =
      sd->compare != PION_GPU_CMP_NONE ? d3d_compare(sd->compare) : D3D11_COMPARISON_NEVER;
  desc.MinLOD = 0.0f;
  /* D3D11 chooses minification vs magnification using the clamped LOD (LOD <= 0 selects mag,
   * LOD > 0 selects min) for both regular and COMPARISON_* samplers. Clamping MaxLOD to 0.0f
   * forces magnification even when minifying, breaking non-mipmapped samplers with mag != min.
   * Any value in (0, 0.5) keeps positive LODs positive (selecting the min filter) while
   * MIP_POINT rounds 0.25f to mip level 0 so level 1 is never sampled. */
  desc.MaxLOD = is_mipmapped ? D3D11_FLOAT32_MAX : 0.25f;
  pg_d3d_sampler *s = (pg_d3d_sampler *)calloc(1, sizeof *s);
  if (!s) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  HRESULT hr = ID3D11Device_CreateSamplerState(d->dev, &desc, &s->state);
  if (FAILED(hr) || !s->state) {
    free(s);
    return hr_status(hr);
  }
  *out = s;
  return PION_GPU_OK;
}

void pgb_sampler_free(void *dev, void *samp) {
  (void)dev;
  pg_d3d_sampler *s = (pg_d3d_sampler *)samp;
  if (!s) {
    return;
  }
  if (s->state) {
    ID3D11SamplerState_Release(s->state);
  }
  free(s);
}

/* ---- Render targets ---- */

static void free_rt_fields(pg_d3d_rt *r) {
  if (r->rtv) {
    ID3D11RenderTargetView_Release(r->rtv);
  }
  if (r->msaa) {
    ID3D11Texture2D_Release(r->msaa);
  }
  if (r->color.srv) {
    ID3D11ShaderResourceView_Release(r->color.srv);
  }
  if (r->color.tex) {
    ID3D11Texture2D_Release(r->color.tex);
  }
  if (r->depth_resolve_dsv) {
    ID3D11DepthStencilView_Release(r->depth_resolve_dsv);
  }
  if (r->msaa_depth_srv) {
    ID3D11ShaderResourceView_Release(r->msaa_depth_srv);
  }
  if (r->msaa_depth) {
    ID3D11Texture2D_Release(r->msaa_depth);
  }
  if (r->dsv) {
    ID3D11DepthStencilView_Release(r->dsv);
  }
  if (r->depth.srv) {
    ID3D11ShaderResourceView_Release(r->depth.srv);
  }
  if (r->depth.tex) {
    ID3D11Texture2D_Release(r->depth.tex);
  }
}

/* Lazily builds the internal fullscreen depth-resolve shader (sample 0) on FL 10_1+. Returns 1
 * when ready, 0 when unavailable (FL 10_0 or missing d3dcompiler_47.dll). */
static int ensure_depth_resolve(pg_d3d_dev *d) {
  if (d->dres_state != 0) {
    return d->dres_state > 0;
  }
  if (d->fl < D3D_FEATURE_LEVEL_10_1 || ensure_d3dcompiler(NULL) != PION_GPU_OK) {
    d->dres_state = -1;
    return 0;
  }
  static const char *src =
      "float4 vs_dres(uint id : SV_VertexID) : SV_Position {\n"
      "  return float4((id & 1u) ? 3.0 : -1.0, (id & 2u) ? -3.0 : 1.0, 0.0, 1.0);\n"
      "}\n"
      "Texture2DMS<float> src_depth : register(t0);\n"
      "float ps_dres(float4 pos : SV_Position) : SV_Depth {\n"
      "  return src_depth.Load(int2(pos.xy), 0);\n"
      "}\n";
  size_t slen = strlen(src);
  ID3DBlob *vsb = NULL, *psb = NULL;
  HRESULT hr = g_d3d_compile(src, slen, NULL, NULL, NULL, "vs_dres", "vs_4_1",
                             D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &vsb, NULL);
  if (FAILED(hr) || !vsb) {
    goto fail;
  }
  hr = g_d3d_compile(src, slen, NULL, NULL, NULL, "ps_dres", "ps_4_1",
                     D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &psb, NULL);
  if (FAILED(hr) || !psb) {
    goto fail;
  }
  hr = ID3D11Device_CreateVertexShader(d->dev, vsb->lpVtbl->GetBufferPointer(vsb),
                                       vsb->lpVtbl->GetBufferSize(vsb), NULL, &d->dres_vs);
  if (FAILED(hr) || !d->dres_vs) {
    goto fail;
  }
  hr = ID3D11Device_CreatePixelShader(d->dev, psb->lpVtbl->GetBufferPointer(psb),
                                      psb->lpVtbl->GetBufferSize(psb), NULL, &d->dres_ps);
  if (FAILED(hr) || !d->dres_ps) {
    goto fail;
  }
  D3D11_RASTERIZER_DESC rsd;
  memset(&rsd, 0, sizeof rsd);
  rsd.FillMode = D3D11_FILL_SOLID;
  rsd.CullMode = D3D11_CULL_NONE;
  rsd.DepthClipEnable = FALSE;
  rsd.ScissorEnable = FALSE;
  hr = ID3D11Device_CreateRasterizerState(d->dev, &rsd, &d->dres_rs);
  if (FAILED(hr) || !d->dres_rs) {
    goto fail;
  }
  D3D11_DEPTH_STENCIL_DESC dsd;
  memset(&dsd, 0, sizeof dsd);
  dsd.DepthEnable = TRUE;
  dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
  dsd.DepthFunc = D3D11_COMPARISON_ALWAYS;
  hr = ID3D11Device_CreateDepthStencilState(d->dev, &dsd, &d->dres_dss);
  if (FAILED(hr) || !d->dres_dss) {
    goto fail;
  }
  vsb->lpVtbl->Release(vsb);
  psb->lpVtbl->Release(psb);
  d->dres_state = 1;
  return 1;
fail:
  if (vsb) {
    vsb->lpVtbl->Release(vsb);
  }
  if (psb) {
    psb->lpVtbl->Release(psb);
  }
  if (d->dres_dss) {
    ID3D11DepthStencilState_Release(d->dres_dss);
    d->dres_dss = NULL;
  }
  if (d->dres_rs) {
    ID3D11RasterizerState_Release(d->dres_rs);
    d->dres_rs = NULL;
  }
  if (d->dres_ps) {
    ID3D11PixelShader_Release(d->dres_ps);
    d->dres_ps = NULL;
  }
  if (d->dres_vs) {
    ID3D11VertexShader_Release(d->dres_vs);
    d->dres_vs = NULL;
  }
  d->dres_state = -1;
  return 0;
}

int pgb_rt_new(void *dev, int w, int h, int fmt, int depth_fmt, int samples, int mipmaps, void **out,
               void **color, void **depth, char **err) {
  pg_d3d_dev *d = (pg_d3d_dev *)dev;
  DXGI_FORMAT cfmt = fmt != PION_GPU_FMT_NONE ? color_dxgi_format(fmt) : DXGI_FORMAT_UNKNOWN;
  DXGI_FORMAT dsv_fmt = depth_fmt == PION_GPU_FMT_DEPTH32_FLOAT ? DXGI_FORMAT_D32_FLOAT
                                                                : DXGI_FORMAT_D24_UNORM_S8_UINT;
  if (samples > 1) {
    if (fmt != PION_GPU_FMT_NONE && !fmt_supports_msaa4(d->dev, cfmt)) {
      pgb_set_err(err, "this device does not support 4x multisampling for the color format");
      return PION_GPU_E_UNSUPPORTED;
    }
    if (depth_fmt != PION_GPU_FMT_NONE && !fmt_supports_msaa4(d->dev, dsv_fmt)) {
      pgb_set_err(err, "this device does not support 4x multisampling for the depth format");
      return PION_GPU_E_UNSUPPORTED;
    }
  }
  pg_d3d_rt *r = (pg_d3d_rt *)calloc(1, sizeof *r);
  if (!r) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  r->w = w;
  r->h = h;
  r->samples = samples;
  r->color_dxgi = cfmt;

  HRESULT hr = S_OK;
  if (fmt != PION_GPU_FMT_NONE) {
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof td);
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = mipmaps ? 0 : 1;
    td.ArraySize = 1;
    td.Format = cfmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = mipmaps ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0;
    hr = ID3D11Device_CreateTexture2D(d->dev, &td, NULL, &r->color.tex);
    if (FAILED(hr) || !r->color.tex) {
      set_hr_err(err, "Direct3D 11 render target color texture failed", hr);
      goto fail;
    }
    r->color.fmt = cfmt;
    r->color.w = w;
    r->color.h = h;

    D3D11_SHADER_RESOURCE_VIEW_DESC sd;
    memset(&sd, 0, sizeof sd);
    sd.Format = cfmt;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MostDetailedMip = 0;
    sd.Texture2D.MipLevels = (UINT)-1;
    hr = ID3D11Device_CreateShaderResourceView(d->dev, (ID3D11Resource *)r->color.tex, &sd,
                                               &r->color.srv);
    if (FAILED(hr) || !r->color.srv) {
      set_hr_err(err, "Direct3D 11 render target color SRV failed", hr);
      goto fail;
    }
    if (samples > 1) {
      D3D11_TEXTURE2D_DESC md;
      memset(&md, 0, sizeof md);
      md.Width = (UINT)w;
      md.Height = (UINT)h;
      md.MipLevels = 1;
      md.ArraySize = 1;
      md.Format = cfmt;
      md.SampleDesc.Count = (UINT)samples;
      md.Usage = D3D11_USAGE_DEFAULT;
      md.BindFlags = D3D11_BIND_RENDER_TARGET;
      hr = ID3D11Device_CreateTexture2D(d->dev, &md, NULL, &r->msaa);
      if (FAILED(hr) || !r->msaa) {
        set_hr_err(err, "Direct3D 11 MSAA color texture failed", hr);
        goto fail;
      }
      D3D11_RENDER_TARGET_VIEW_DESC rd;
      memset(&rd, 0, sizeof rd);
      rd.Format = cfmt;
      rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMS;
      hr = ID3D11Device_CreateRenderTargetView(d->dev, (ID3D11Resource *)r->msaa, &rd, &r->rtv);
    } else {
      D3D11_RENDER_TARGET_VIEW_DESC rd;
      memset(&rd, 0, sizeof rd);
      rd.Format = cfmt;
      rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
      rd.Texture2D.MipSlice = 0;
      hr = ID3D11Device_CreateRenderTargetView(d->dev, (ID3D11Resource *)r->color.tex, &rd,
                                               &r->rtv);
    }
    if (FAILED(hr) || !r->rtv) {
      set_hr_err(err, "Direct3D 11 CreateRenderTargetView failed", hr);
      goto fail;
    }
  }

  if (depth_fmt != PION_GPU_FMT_NONE) {
    DXGI_FORMAT typeless_fmt =
        depth_fmt == PION_GPU_FMT_DEPTH32_FLOAT ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS;
    DXGI_FORMAT srv_fmt = depth_fmt == PION_GPU_FMT_DEPTH32_FLOAT ? DXGI_FORMAT_R32_FLOAT
                                                                  : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    int msaa_resolve = samples > 1 && ensure_depth_resolve(d);
    if (msaa_resolve) {
      /* Multisampled depth texture (bound as DSV during the pass, as Texture2DMS SRV during the
       * resolve pass) plus a single-sample resolved depth texture (written via depth_resolve_dsv
       * and exposed to callers as `depth.srv`). */
      D3D11_TEXTURE2D_DESC md;
      memset(&md, 0, sizeof md);
      md.Width = (UINT)w;
      md.Height = (UINT)h;
      md.MipLevels = 1;
      md.ArraySize = 1;
      md.Format = typeless_fmt;
      md.SampleDesc.Count = (UINT)samples;
      md.Usage = D3D11_USAGE_DEFAULT;
      md.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
      hr = ID3D11Device_CreateTexture2D(d->dev, &md, NULL, &r->msaa_depth);
      if (FAILED(hr) || !r->msaa_depth) {
        set_hr_err(err, "Direct3D 11 MSAA depth texture failed", hr);
        goto fail;
      }
      D3D11_DEPTH_STENCIL_VIEW_DESC dsvd;
      memset(&dsvd, 0, sizeof dsvd);
      dsvd.Format = dsv_fmt;
      dsvd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
      hr = ID3D11Device_CreateDepthStencilView(d->dev, (ID3D11Resource *)r->msaa_depth, &dsvd,
                                               &r->dsv);
      if (FAILED(hr) || !r->dsv) {
        set_hr_err(err, "Direct3D 11 MSAA CreateDepthStencilView failed", hr);
        goto fail;
      }
      D3D11_SHADER_RESOURCE_VIEW_DESC msd;
      memset(&msd, 0, sizeof msd);
      msd.Format = srv_fmt;
      msd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
      hr = ID3D11Device_CreateShaderResourceView(d->dev, (ID3D11Resource *)r->msaa_depth, &msd,
                                                 &r->msaa_depth_srv);
      if (FAILED(hr) || !r->msaa_depth_srv) {
        set_hr_err(err, "Direct3D 11 MSAA depth SRV failed", hr);
        goto fail;
      }

      D3D11_TEXTURE2D_DESC rd;
      memset(&rd, 0, sizeof rd);
      rd.Width = (UINT)w;
      rd.Height = (UINT)h;
      rd.MipLevels = 1;
      rd.ArraySize = 1;
      rd.Format = typeless_fmt;
      rd.SampleDesc.Count = 1;
      rd.Usage = D3D11_USAGE_DEFAULT;
      rd.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
      hr = ID3D11Device_CreateTexture2D(d->dev, &rd, NULL, &r->depth.tex);
      if (FAILED(hr) || !r->depth.tex) {
        set_hr_err(err, "Direct3D 11 resolved depth texture failed", hr);
        goto fail;
      }
      r->depth.fmt = srv_fmt;
      r->depth.w = w;
      r->depth.h = h;
      D3D11_DEPTH_STENCIL_VIEW_DESC rdsvd;
      memset(&rdsvd, 0, sizeof rdsvd);
      rdsvd.Format = dsv_fmt;
      rdsvd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
      hr = ID3D11Device_CreateDepthStencilView(d->dev, (ID3D11Resource *)r->depth.tex, &rdsvd,
                                               &r->depth_resolve_dsv);
      if (FAILED(hr) || !r->depth_resolve_dsv) {
        set_hr_err(err, "Direct3D 11 resolved depth DSV failed", hr);
        goto fail;
      }
      D3D11_SHADER_RESOURCE_VIEW_DESC dsd;
      memset(&dsd, 0, sizeof dsd);
      dsd.Format = srv_fmt;
      dsd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      dsd.Texture2D.MostDetailedMip = 0;
      dsd.Texture2D.MipLevels = 1;
      hr = ID3D11Device_CreateShaderResourceView(d->dev, (ID3D11Resource *)r->depth.tex, &dsd,
                                                 &r->depth.srv);
      if (FAILED(hr) || !r->depth.srv) {
        set_hr_err(err, "Direct3D 11 resolved depth SRV failed", hr);
        goto fail;
      }
    } else {
      D3D11_TEXTURE2D_DESC dd;
      memset(&dd, 0, sizeof dd);
      dd.Width = (UINT)w;
      dd.Height = (UINT)h;
      dd.MipLevels = 1;
      dd.ArraySize = 1;
      dd.Format = samples == 1 ? typeless_fmt : dsv_fmt;
      dd.SampleDesc.Count = (UINT)samples;
      dd.Usage = D3D11_USAGE_DEFAULT;
      dd.BindFlags = D3D11_BIND_DEPTH_STENCIL | (samples == 1 ? D3D11_BIND_SHADER_RESOURCE : 0);
      hr = ID3D11Device_CreateTexture2D(d->dev, &dd, NULL, &r->depth.tex);
      if (FAILED(hr) || !r->depth.tex) {
        set_hr_err(err, "Direct3D 11 depth texture failed", hr);
        goto fail;
      }
      r->depth.fmt = srv_fmt;
      r->depth.w = w;
      r->depth.h = h;

      D3D11_DEPTH_STENCIL_VIEW_DESC dsvd;
      memset(&dsvd, 0, sizeof dsvd);
      dsvd.Format = dsv_fmt;
      dsvd.ViewDimension =
          samples > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
      hr = ID3D11Device_CreateDepthStencilView(d->dev, (ID3D11Resource *)r->depth.tex, &dsvd,
                                               &r->dsv);
      if (FAILED(hr) || !r->dsv) {
        set_hr_err(err, "Direct3D 11 CreateDepthStencilView failed", hr);
        goto fail;
      }
      if (samples == 1) {
        D3D11_SHADER_RESOURCE_VIEW_DESC dsd;
        memset(&dsd, 0, sizeof dsd);
        dsd.Format = srv_fmt;
        dsd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        dsd.Texture2D.MostDetailedMip = 0;
        dsd.Texture2D.MipLevels = 1;
        hr = ID3D11Device_CreateShaderResourceView(d->dev, (ID3D11Resource *)r->depth.tex, &dsd,
                                                   &r->depth.srv);
        if (FAILED(hr) || !r->depth.srv) {
          set_hr_err(err, "Direct3D 11 depth SRV failed", hr);
          goto fail;
        }
      }
    }
  }

  /* Clear to transparent black (depth 1) so a new target never shows earlier memory.
   * On adopted devices, defer the initial clear to the first render_pass_host so rt_new never
   * touches the host immediate context or waits on the GPU. */
  if (d->adopted) {
    r->needs_init_clear = 1;
    HRESULT reason = ID3D11Device_GetDeviceRemovedReason(d->dev);
    if (FAILED(reason)) {
      free_rt_fields(r);
      free(r);
      set_hr_err(err, "Direct3D 11 device lost", reason);
      return PION_GPU_E_DEVICE_LOST;
    }
  } else {
#ifndef PION_GPU_HOST_ONLY
    ID3D11DeviceContext *ctx = d3d_ctx(d);
    if (r->rtv) {
      const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
      ID3D11DeviceContext_ClearRenderTargetView(ctx, r->rtv, zero);
      if (r->msaa) {
        ID3D11DeviceContext_ResolveSubresource(ctx, (ID3D11Resource *)r->color.tex, 0,
                                               (ID3D11Resource *)r->msaa, 0, r->color_dxgi);
      }
    }
    if (r->dsv) {
      ID3D11DeviceContext_ClearDepthStencilView(ctx, r->dsv,
                                                D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
    }
    if (r->depth_resolve_dsv) {
      ID3D11DeviceContext_ClearDepthStencilView(ctx, r->depth_resolve_dsv,
                                                D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
    }
    int rc = wait_gpu(d, err);
    if (rc != PION_GPU_OK) {
      free_rt_fields(r);
      free(r);
      return rc;
    }
#endif
  }
  *color = r->color.tex ? &r->color : NULL;
  *depth = r->depth.srv ? &r->depth : NULL;
  *out = r;
  return PION_GPU_OK;
fail:
  free_rt_fields(r);
  free(r);
  return hr_status(hr);
}

void pgb_rt_free(void *dev, void *rt) {
  (void)dev;
  pg_d3d_rt *r = (pg_d3d_rt *)rt;
  if (!r) {
    return;
  }
  free_rt_fields(r);
  free(r);
}

/* ---- Pipelines ---- */

static D3D11_BLEND blend_factor(int f, int is_alpha) {
  switch (f) {
    case PION_GPU_BLEND_ZERO:
      return D3D11_BLEND_ZERO;
    case PION_GPU_BLEND_ONE:
      return D3D11_BLEND_ONE;
    case PION_GPU_BLEND_SRC_COLOR:
      return is_alpha ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_SRC_COLOR;
    case PION_GPU_BLEND_ONE_MINUS_SRC_COLOR:
      return is_alpha ? D3D11_BLEND_INV_SRC_ALPHA : D3D11_BLEND_INV_SRC_COLOR;
    case PION_GPU_BLEND_SRC_ALPHA:
      return D3D11_BLEND_SRC_ALPHA;
    case PION_GPU_BLEND_ONE_MINUS_SRC_ALPHA:
      return D3D11_BLEND_INV_SRC_ALPHA;
    case PION_GPU_BLEND_DST_COLOR:
      return is_alpha ? D3D11_BLEND_DEST_ALPHA : D3D11_BLEND_DEST_COLOR;
    case PION_GPU_BLEND_ONE_MINUS_DST_COLOR:
      return is_alpha ? D3D11_BLEND_INV_DEST_ALPHA : D3D11_BLEND_INV_DEST_COLOR;
    case PION_GPU_BLEND_DST_ALPHA:
      return D3D11_BLEND_DEST_ALPHA;
    case PION_GPU_BLEND_ONE_MINUS_DST_ALPHA:
      return D3D11_BLEND_INV_DEST_ALPHA;
    default:
      return D3D11_BLEND_ONE;
  }
}

static D3D11_BLEND_OP blend_op(int o) {
  static const D3D11_BLEND_OP t[] = {D3D11_BLEND_OP_ADD, D3D11_BLEND_OP_SUBTRACT,
                                     D3D11_BLEND_OP_REV_SUBTRACT, D3D11_BLEND_OP_MIN,
                                     D3D11_BLEND_OP_MAX};
  return t[o];
}

static DXGI_FORMAT vertex_format(int f) {
  switch (f) {
    case PION_GPU_VF_FLOAT32:
      return DXGI_FORMAT_R32_FLOAT;
    case PION_GPU_VF_FLOAT32X2:
      return DXGI_FORMAT_R32G32_FLOAT;
    case PION_GPU_VF_FLOAT32X3:
      return DXGI_FORMAT_R32G32B32_FLOAT;
    case PION_GPU_VF_FLOAT32X4:
      return DXGI_FORMAT_R32G32B32A32_FLOAT;
    default:
      return DXGI_FORMAT_R32_UINT;
  }
}

static INT clamp_depth_bias(float units) {
  double r = round((double)units);
  if (r <= (double)INT_MIN) {
    return INT_MIN;
  }
  if (r >= (double)INT_MAX) {
    return INT_MAX;
  }
  return (INT)r;
}

static int has_uniform_slot(const pgb_pipeline_desc *pd, UINT slot) {
  for (int i = 0; i < pd->n_uniform_blocks; i++) {
    if ((UINT)pd->uniform_blocks[i].slot == slot) {
      return 1;
    }
  }
  return 0;
}

static int has_texture_slot(const pgb_pipeline_desc *pd, UINT slot) {
  for (int i = 0; i < pd->n_texture_bindings; i++) {
    if ((UINT)pd->texture_bindings[i].slot == slot) {
      return 1;
    }
  }
  return 0;
}

static int has_sampler_slot(const pgb_pipeline_desc *pd, UINT slot) {
  for (int i = 0; i < pd->n_texture_bindings; i++) {
    if ((UINT)pd->texture_bindings[i].slot2 == slot) {
      return 1;
    }
  }
  return 0;
}

static int pipe_create_status(HRESULT hr) {
  int st = hr_status(hr);
  return (st == PION_GPU_E_OUT_OF_MEMORY || st == PION_GPU_E_DEVICE_LOST)
             ? st
             : PION_GPU_E_PIPELINE_LINK;
}

static int reflect_shader_bytes(const void *code, size_t code_len, const pgb_pipeline_desc *pd,
                                int is_vs, int64_t *ub_min_size, char **err) {
  ID3D11ShaderReflection *refl = NULL;
  HRESULT hr =
      g_d3d_reflect(code, code_len, &PG_IID_ID3D11ShaderReflection, (void **)&refl);
  if (FAILED(hr) || !refl) {
    set_hr_err(err, "pipeline: Direct3D 11 shader reflection failed", hr);
    return PION_GPU_E_UNSUPPORTED;
  }
  D3D11_SHADER_DESC sdesc;
  memset(&sdesc, 0, sizeof sdesc);
  hr = refl->lpVtbl->GetDesc(refl, &sdesc);
  if (FAILED(hr)) {
    refl->lpVtbl->Release(refl);
    set_hr_err(err, "pipeline: Direct3D 11 reflection GetDesc failed", hr);
    return PION_GPU_E_UNSUPPORTED;
  }
  for (UINT i = 0; i < sdesc.BoundResources; i++) {
    D3D11_SHADER_INPUT_BIND_DESC bdesc;
    memset(&bdesc, 0, sizeof bdesc);
    if (FAILED(refl->lpVtbl->GetResourceBindingDesc(refl, i, &bdesc))) {
      refl->lpVtbl->Release(refl);
      pgb_set_err(err, "pipeline: Direct3D 11 reflection binding query failed");
      return PION_GPU_E_UNSUPPORTED;
    }
    UINT count = bdesc.BindCount ? bdesc.BindCount : 1u;
    if (bdesc.Type == D3D_SIT_CBUFFER) {
      for (UINT k = 0; k < count; k++) {
        UINT slot = bdesc.BindPoint + k;
        if (slot >= D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT ||
            !has_uniform_slot(pd, slot)) {
          char msg[160];
          snprintf(msg, sizeof msg,
                   "pipeline: HLSL uses undeclared constant buffer '%s' at register(b%u)",
                   bdesc.Name ? bdesc.Name : "", slot);
          refl->lpVtbl->Release(refl);
          pgb_set_err(err, msg);
          return PION_GPU_E_INVALID_ARGUMENT;
        }
      }
      ID3D11ShaderReflectionConstantBuffer *cb =
          refl->lpVtbl->GetConstantBufferByName(refl, bdesc.Name);
      D3D11_SHADER_BUFFER_DESC cbdesc;
      memset(&cbdesc, 0, sizeof cbdesc);
      if (!cb || FAILED(cb->lpVtbl->GetDesc(cb, &cbdesc))) {
        refl->lpVtbl->Release(refl);
        pgb_set_err(err, "pipeline: Direct3D 11 reflection cbuffer query failed");
        return PION_GPU_E_UNSUPPORTED;
      }
      for (UINT k = 0; k < count; k++) {
        UINT slot = bdesc.BindPoint + k;
        if ((int64_t)cbdesc.Size > ub_min_size[slot]) {
          ub_min_size[slot] = (int64_t)cbdesc.Size;
        }
      }
    } else if (bdesc.Type == D3D_SIT_TEXTURE) {
      if (bdesc.Dimension != D3D_SRV_DIMENSION_TEXTURE2D) {
        char msg[160];
        snprintf(msg, sizeof msg,
                 "pipeline: HLSL texture '%s' at register(t%u) must be Texture2D (dim %u)",
                 bdesc.Name ? bdesc.Name : "", bdesc.BindPoint, (unsigned)bdesc.Dimension);
        refl->lpVtbl->Release(refl);
        pgb_set_err(err, msg);
        return PION_GPU_E_UNSUPPORTED;
      }
      for (UINT k = 0; k < count; k++) {
        UINT slot = bdesc.BindPoint + k;
        if (!has_texture_slot(pd, slot)) {
          char msg[128];
          snprintf(msg, sizeof msg, "pipeline: HLSL uses undeclared texture register(t%u)", slot);
          refl->lpVtbl->Release(refl);
          pgb_set_err(err, msg);
          return PION_GPU_E_INVALID_ARGUMENT;
        }
      }
    } else if (bdesc.Type == D3D_SIT_SAMPLER) {
      for (UINT k = 0; k < count; k++) {
        UINT slot = bdesc.BindPoint + k;
        if (!has_sampler_slot(pd, slot)) {
          char msg[128];
          snprintf(msg, sizeof msg, "pipeline: HLSL uses undeclared sampler register(s%u)", slot);
          refl->lpVtbl->Release(refl);
          pgb_set_err(err, msg);
          return PION_GPU_E_INVALID_ARGUMENT;
        }
      }
    } else {
      char msg[160];
      snprintf(msg, sizeof msg,
               "pipeline: HLSL uses unsupported shader resource binding '%s' (type %u)",
               bdesc.Name ? bdesc.Name : "", (unsigned)bdesc.Type);
      refl->lpVtbl->Release(refl);
      pgb_set_err(err, msg);
      return PION_GPU_E_UNSUPPORTED;
    }
  }
  if (is_vs && pd->n_attrs == 0) {
    for (UINT i = 0; i < sdesc.InputParameters; i++) {
      D3D11_SIGNATURE_PARAMETER_DESC pdesc;
      memset(&pdesc, 0, sizeof pdesc);
      if (FAILED(refl->lpVtbl->GetInputParameterDesc(refl, i, &pdesc))) {
        refl->lpVtbl->Release(refl);
        pgb_set_err(err, "pipeline: Direct3D 11 reflection input signature query failed");
        return PION_GPU_E_UNSUPPORTED;
      }
      if (pdesc.SystemValueType == D3D_NAME_UNDEFINED &&
          (!pdesc.SemanticName || (strncmp(pdesc.SemanticName, "SV_", 3) != 0 &&
                                   strncmp(pdesc.SemanticName, "sv_", 3) != 0))) {
        char msg[128];
        snprintf(msg, sizeof msg,
                 "pipeline: HLSL vertex shader declares input %s%u but descriptor has no attributes",
                 pdesc.SemanticName ? pdesc.SemanticName : "", pdesc.SemanticIndex);
        refl->lpVtbl->Release(refl);
        pgb_set_err(err, msg);
        return PION_GPU_E_PIPELINE_LINK;
      }
    }
  }
  refl->lpVtbl->Release(refl);
  return PION_GPU_OK;
}

static void free_pipe_fields(pg_d3d_pipe *p) {
  if (p->bs) {
    ID3D11BlendState_Release(p->bs);
  }
  if (p->dss) {
    ID3D11DepthStencilState_Release(p->dss);
  }
  if (p->rs) {
    ID3D11RasterizerState_Release(p->rs);
  }
  if (p->layout) {
    ID3D11InputLayout_Release(p->layout);
  }
  if (p->ps) {
    ID3D11PixelShader_Release(p->ps);
  }
  if (p->vs) {
    ID3D11VertexShader_Release(p->vs);
  }
}

/* Precompiled DXBC base64 decoder + process-wide compiled DXBC cache (`SRWLOCK`-guarded). */
#define PG_DXBC_CACHE_MAX 64
#define PG_DXBC_CACHE_MAX_BYTES ((size_t)8 << 20)

typedef struct pg_dxbc_entry {
  uint64_t hash;
  size_t src_len;
  char *src;
  char *vs_entry;
  char *ps_entry;
  int has_ps;
  unsigned char *vs_bytes;
  size_t vs_len;
  unsigned char *ps_bytes;
  size_t ps_len;
  uint64_t last_used;
} pg_dxbc_entry;

static SRWLOCK g_dxbc_lock = SRWLOCK_INIT;
static pg_dxbc_entry g_dxbc_cache[PG_DXBC_CACHE_MAX];
static size_t g_dxbc_cache_bytes = 0;
static uint64_t g_dxbc_clock = 0;

static uint64_t fnv1a64_bytes(const void *p, size_t n, uint64_t h) {
  const unsigned char *b = (const unsigned char *)p;
  for (size_t i = 0; i < n; i++) {
    h ^= (uint64_t)b[i];
    h *= 1099511628211ULL;
  }
  return h;
}

static uint64_t dxbc_key_hash(const char *src, size_t src_len, const char *ve, const char *pe,
                              int has_ps) {
  uint64_t h = 14695981039346656037ULL;
  h = fnv1a64_bytes(src, src_len, h);
  h = fnv1a64_bytes(ve, strlen(ve) + 1, h);
  if (has_ps && pe) {
    h = fnv1a64_bytes(pe, strlen(pe) + 1, h);
  }
  unsigned char hp = (unsigned char)(has_ps ? 1 : 0);
  return fnv1a64_bytes(&hp, 1, h);
}

static void dxbc_entry_free(pg_dxbc_entry *e) {
  if (e->src) {
    size_t sz = e->src_len + e->vs_len + e->ps_len;
    if (g_dxbc_cache_bytes >= sz) {
      g_dxbc_cache_bytes -= sz;
    } else {
      g_dxbc_cache_bytes = 0;
    }
  }
  free(e->src);
  free(e->vs_entry);
  free(e->ps_entry);
  free(e->vs_bytes);
  free(e->ps_bytes);
  memset(e, 0, sizeof *e);
}

static int dxbc_cache_get(const char *src, size_t src_len, const char *ve, const char *pe,
                          int has_ps, unsigned char **vs_out, size_t *vs_len_out,
                          unsigned char **ps_out, size_t *ps_len_out) {
  uint64_t h = dxbc_key_hash(src, src_len, ve, pe, has_ps);
  int found = 0;
  AcquireSRWLockExclusive(&g_dxbc_lock);
  for (int i = 0; i < PG_DXBC_CACHE_MAX; i++) {
    pg_dxbc_entry *e = &g_dxbc_cache[i];
    if (!e->src || e->hash != h || e->src_len != src_len || e->has_ps != has_ps) {
      continue;
    }
    if (strcmp(e->vs_entry, ve) != 0) {
      continue;
    }
    if (has_ps && strcmp(e->ps_entry, pe) != 0) {
      continue;
    }
    if (memcmp(e->src, src, src_len) != 0) {
      continue;
    }
    unsigned char *vb = (unsigned char *)malloc(e->vs_len);
    unsigned char *pb = (has_ps && e->ps_len > 0) ? (unsigned char *)malloc(e->ps_len) : NULL;
    if (!vb || (has_ps && e->ps_len > 0 && !pb)) {
      free(vb);
      free(pb);
      break;
    }
    memcpy(vb, e->vs_bytes, e->vs_len);
    if (pb) {
      memcpy(pb, e->ps_bytes, e->ps_len);
    }
    e->last_used = ++g_dxbc_clock;
    *vs_out = vb;
    *vs_len_out = e->vs_len;
    *ps_out = pb;
    *ps_len_out = e->ps_len;
    found = 1;
    break;
  }
  ReleaseSRWLockExclusive(&g_dxbc_lock);
  return found;
}

static void dxbc_cache_put(const char *src, size_t src_len, const char *ve, const char *pe,
                           int has_ps, const void *vs, size_t vs_len, const void *ps,
                           size_t ps_len) {
  size_t entry_bytes = src_len + vs_len + ps_len;
  if (entry_bytes > PG_DXBC_CACHE_MAX_BYTES / 2 || vs_len < 32) {
    return;
  }
  uint64_t h = dxbc_key_hash(src, src_len, ve, pe, has_ps);
  char *sc = (char *)malloc(src_len + 1);
  char *vc = (char *)malloc(strlen(ve) + 1);
  char *pc = (has_ps && pe) ? (char *)malloc(strlen(pe) + 1) : NULL;
  unsigned char *vb = (unsigned char *)malloc(vs_len);
  unsigned char *pb = (has_ps && ps && ps_len > 0) ? (unsigned char *)malloc(ps_len) : NULL;
  if (!sc || !vc || (has_ps && pe && !pc) || !vb || (has_ps && ps && ps_len > 0 && !pb)) {
    free(sc);
    free(vc);
    free(pc);
    free(vb);
    free(pb);
    return;
  }
  memcpy(sc, src, src_len);
  sc[src_len] = '\0';
  memcpy(vc, ve, strlen(ve) + 1);
  if (pc) {
    memcpy(pc, pe, strlen(pe) + 1);
  }
  memcpy(vb, vs, vs_len);
  if (pb) {
    memcpy(pb, ps, ps_len);
  }
  AcquireSRWLockExclusive(&g_dxbc_lock);
  int slot = -1;
  uint64_t oldest = UINT64_MAX;
  for (int i = 0; i < PG_DXBC_CACHE_MAX; i++) {
    pg_dxbc_entry *e = &g_dxbc_cache[i];
    if (e->src && e->hash == h && e->src_len == src_len && e->has_ps == has_ps &&
        strcmp(e->vs_entry, ve) == 0 && (!has_ps || strcmp(e->ps_entry, pe) == 0) &&
        memcmp(e->src, src, src_len) == 0) {
      e->last_used = ++g_dxbc_clock;
      ReleaseSRWLockExclusive(&g_dxbc_lock);
      free(sc);
      free(vc);
      free(pc);
      free(vb);
      free(pb);
      return;
    }
    if (!e->src && slot < 0) {
      slot = i;
    }
  }
  while (g_dxbc_cache_bytes + entry_bytes > PG_DXBC_CACHE_MAX_BYTES) {
    int victim = -1;
    oldest = UINT64_MAX;
    for (int i = 0; i < PG_DXBC_CACHE_MAX; i++) {
      if (g_dxbc_cache[i].src && g_dxbc_cache[i].last_used < oldest) {
        oldest = g_dxbc_cache[i].last_used;
        victim = i;
      }
    }
    if (victim < 0) {
      break;
    }
    dxbc_entry_free(&g_dxbc_cache[victim]);
    if (slot < 0) {
      slot = victim;
    }
  }
  if (slot < 0) {
    oldest = UINT64_MAX;
    for (int i = 0; i < PG_DXBC_CACHE_MAX; i++) {
      if (g_dxbc_cache[i].last_used < oldest) {
        oldest = g_dxbc_cache[i].last_used;
        slot = i;
      }
    }
    if (slot >= 0) {
      dxbc_entry_free(&g_dxbc_cache[slot]);
    }
  }
  if (slot >= 0) {
    pg_dxbc_entry *e = &g_dxbc_cache[slot];
    e->hash = h;
    e->src_len = src_len;
    e->src = sc;
    e->vs_entry = vc;
    e->ps_entry = pc;
    e->has_ps = has_ps;
    e->vs_bytes = vb;
    e->vs_len = vs_len;
    e->ps_bytes = pb;
    e->ps_len = ps_len;
    e->last_used = ++g_dxbc_clock;
    g_dxbc_cache_bytes += entry_bytes;
  } else {
    free(sc);
    free(vc);
    free(pc);
    free(vb);
    free(pb);
  }
  ReleaseSRWLockExclusive(&g_dxbc_lock);
}

static int b64_val(unsigned char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

static int decode_b64_dxbc(const char *p, size_t len, unsigned char **out_buf, size_t *out_len) {
  while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == '\n' || p[len - 1] == ' ' ||
                     p[len - 1] == '\t')) {
    len--;
  }
  if (len == 0 || (len % 4) != 0) {
    return 0;
  }
  size_t pad = 0;
  if (p[len - 1] == '=') pad++;
  if (len >= 2 && p[len - 2] == '=') pad++;
  size_t cap = (len / 4) * 3 - pad;
  if (cap < 32) {
    return 0;
  }
  unsigned char *buf = (unsigned char *)malloc(cap);
  if (!buf) {
    return 0;
  }
  size_t o = 0;
  for (size_t i = 0; i < len; i += 4) {
    int a = b64_val((unsigned char)p[i]);
    int b = b64_val((unsigned char)p[i + 1]);
    int c = (p[i + 2] == '=') ? -2 : b64_val((unsigned char)p[i + 2]);
    int d = (p[i + 3] == '=') ? -2 : b64_val((unsigned char)p[i + 3]);
    if (a < 0 || b < 0 || c == -1 || d == -1 || (c == -2 && d != -2)) {
      free(buf);
      return 0;
    }
    if ((c == -2 || d == -2) && i + 4 != len) {
      free(buf);
      return 0;
    }
    buf[o++] = (unsigned char)((a << 2) | (b >> 4));
    if (c >= 0) buf[o++] = (unsigned char)(((b & 15) << 4) | (c >> 2));
    if (d >= 0) buf[o++] = (unsigned char)(((c & 3) << 6) | d);
  }
  if (o < 32 || memcmp(buf, "DXBC", 4) != 0) {
    free(buf);
    return 0;
  }
  *out_buf = buf;
  *out_len = o;
  return 1;
}

#ifdef PION_GPU_TESTING
/* C suite only: the next CreateVertexShader reports the device removed. */
static volatile LONG g_test_removed;
void pion_gpu_test_d3d11_remove_next(void) { InterlockedExchange(&g_test_removed, 1); }
#endif

int pgb_pipeline_new(void *dev, const pgb_pipeline_desc *pd, void **out, int64_t *ub_min_size,
                     char **err) {
  pg_d3d_dev *d = (pg_d3d_dev *)dev;
  if (pd->topology == PION_GPU_TOPO_POINTS) {
    pgb_set_err(
        err,
        "Direct3D 11 does not support PointList with variable point size or point coordinates; "
        "use instanced TriangleList quads instead");
    return PION_GPU_E_UNSUPPORTED;
  }
  for (int i = 0; i < pd->n_uniform_blocks; i++) {
    if (pd->uniform_blocks[i].slot >= D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT) {
      pgb_set_err(err,
                  "Direct3D 11 supports at most 14 constant buffer slots per stage (b0..b13)");
      return PION_GPU_E_UNSUPPORTED;
    }
  }
  if (!pd->hlsl_source || !pd->hlsl_source[0]) {
    pgb_set_err(err, "the Direct3D 11 backend needs hlsl_source (set PipelineOptions.hlsl)");
    return PION_GPU_E_SHADER_COMPILE;
  }
  int rc = ensure_d3dcompiler(err);
  if (rc != PION_GPU_OK) {
    return rc;
  }
  if (!pd->hlsl_vertex_entry || !pd->hlsl_vertex_entry[0]) {
    pgb_set_err(err, "hlsl: missing vertex entry point");
    return PION_GPU_E_SHADER_COMPILE;
  }
  int has_ps = pd->hlsl_fragment_entry && pd->hlsl_fragment_entry[0];
  if (!has_ps && !pd->depth_only) {
    pgb_set_err(err, "hlsl: missing fragment entry point");
    return PION_GPU_E_SHADER_COMPILE;
  }

  unsigned char *vs_owned = NULL, *ps_owned = NULL;
  const void *vs_ptr = NULL, *ps_ptr = NULL;
  size_t vs_len = 0, ps_len = 0;
  ID3DBlob *vs_blob = NULL, *ps_blob = NULL, *err_blob = NULL;
  HRESULT hr = S_OK;
  size_t src_len = strlen(pd->hlsl_source);

  /* Fast path 1: pre-compiled DXBC container `//PION_DXBC_V1:<vs_b64>:<ps_b64>`. */
  if (src_len > 15 && memcmp(pd->hlsl_source, "//PION_DXBC_V1:", 15) == 0) {
    const char *body = pd->hlsl_source + 15;
    const char *sep = strchr(body, ':');
    size_t v_b64_len = sep ? (size_t)(sep - body) : strlen(body);
    if (!decode_b64_dxbc(body, v_b64_len, &vs_owned, &vs_len)) {
      pgb_set_err(err, "hlsl: invalid precompiled DXBC vertex payload");
      return PION_GPU_E_SHADER_COMPILE;
    }
    if (has_ps) {
      if (!sep || !decode_b64_dxbc(sep + 1, strlen(sep + 1), &ps_owned, &ps_len)) {
        free(vs_owned);
        pgb_set_err(err, "hlsl: invalid precompiled DXBC pixel payload");
        return PION_GPU_E_SHADER_COMPILE;
      }
    }
    vs_ptr = vs_owned;
    ps_ptr = ps_owned;
  } else if (dxbc_cache_get(pd->hlsl_source, src_len, pd->hlsl_vertex_entry,
                            pd->hlsl_fragment_entry, has_ps, &vs_owned, &vs_len, &ps_owned,
                            &ps_len)) {
    /* Fast path 2: in-process compiled DXBC cache hit (0 D3DCompile). */
    vs_ptr = vs_owned;
    ps_ptr = ps_owned;
  } else {
    const UINT flags = D3DCOMPILE_PACK_MATRIX_COLUMN_MAJOR | D3DCOMPILE_ENABLE_STRICTNESS |
                       D3DCOMPILE_OPTIMIZATION_LEVEL1;
    PG_COMPILE_POINT(0);
    hr = g_d3d_compile(pd->hlsl_source, src_len, NULL, NULL, NULL, pd->hlsl_vertex_entry, "vs_4_0",
                       flags, 0, &vs_blob, &err_blob);
    if (FAILED(hr) || !vs_blob) {
      set_blob_err(err, "hlsl vertex", err_blob, hr);
      if (err_blob) {
        err_blob->lpVtbl->Release(err_blob);
      }
      if (vs_blob) {
        vs_blob->lpVtbl->Release(vs_blob);
      }
      return PION_GPU_E_SHADER_COMPILE;
    }
    if (err_blob) {
      err_blob->lpVtbl->Release(err_blob);
      err_blob = NULL;
    }
    if (has_ps) {
      hr = g_d3d_compile(pd->hlsl_source, src_len, NULL, NULL, NULL, pd->hlsl_fragment_entry,
                         "ps_4_0", flags, 0, &ps_blob, &err_blob);
      if (FAILED(hr) || !ps_blob) {
        set_blob_err(err, "hlsl fragment", err_blob, hr);
        if (err_blob) {
          err_blob->lpVtbl->Release(err_blob);
        }
        if (ps_blob) {
          ps_blob->lpVtbl->Release(ps_blob);
        }
        vs_blob->lpVtbl->Release(vs_blob);
        return PION_GPU_E_SHADER_COMPILE;
      }
      if (err_blob) {
        err_blob->lpVtbl->Release(err_blob);
        err_blob = NULL;
      }
    }
    PG_COMPILE_POINT(1);
    vs_ptr = vs_blob->lpVtbl->GetBufferPointer(vs_blob);
    vs_len = vs_blob->lpVtbl->GetBufferSize(vs_blob);
    if (ps_blob) {
      ps_ptr = ps_blob->lpVtbl->GetBufferPointer(ps_blob);
      ps_len = ps_blob->lpVtbl->GetBufferSize(ps_blob);
    }
    dxbc_cache_put(pd->hlsl_source, src_len, pd->hlsl_vertex_entry, pd->hlsl_fragment_entry,
                   has_ps, vs_ptr, vs_len, ps_ptr, ps_len);
  }

  rc = reflect_shader_bytes(vs_ptr, vs_len, pd, 1, ub_min_size, err);
  if (rc == PION_GPU_OK && ps_ptr) {
    rc = reflect_shader_bytes(ps_ptr, ps_len, pd, 0, ub_min_size, err);
  }
  if (rc != PION_GPU_OK) {
    free(vs_owned);
    free(ps_owned);
    if (vs_blob) vs_blob->lpVtbl->Release(vs_blob);
    if (ps_blob) ps_blob->lpVtbl->Release(ps_blob);
    return rc;
  }

  pg_d3d_pipe *p = (pg_d3d_pipe *)calloc(1, sizeof *p);
  if (!p) {
    free(vs_owned);
    free(ps_owned);
    if (vs_blob) vs_blob->lpVtbl->Release(vs_blob);
    if (ps_blob) ps_blob->lpVtbl->Release(ps_blob);
    return PION_GPU_E_OUT_OF_MEMORY;
  }

  PG_COMPILE_POINT(2);
  hr = ID3D11Device_CreateVertexShader(d->dev, vs_ptr, vs_len, NULL, &p->vs);
#ifdef PION_GPU_TESTING
  if (InterlockedExchange(&g_test_removed, 0)) {
    hr = DXGI_ERROR_DEVICE_REMOVED;
  }
#endif
  if (FAILED(hr) || !p->vs) {
    set_hr_err(err, "pipeline: CreateVertexShader failed", hr);
    rc = pipe_create_status(hr);
    goto fail;
  }
  if (ps_ptr) {
    hr = ID3D11Device_CreatePixelShader(d->dev, ps_ptr, ps_len, NULL, &p->ps);
    if (FAILED(hr) || !p->ps) {
      set_hr_err(err, "pipeline: CreatePixelShader failed", hr);
      rc = pipe_create_status(hr);
      goto fail;
    }
  }
  if (pd->n_attrs > 0) {
    D3D11_INPUT_ELEMENT_DESC elems[PION_GPU_MAX_ATTRS];
    memset(elems, 0, sizeof elems);
    for (int i = 0; i < pd->n_attrs; i++) {
      int slot = pd->attrs[i].slot;
      int inst = pd->stream_step[slot] == PION_GPU_STEP_INSTANCE;
      elems[i].SemanticName = "ATTR";
      elems[i].SemanticIndex = (UINT)pd->attrs[i].location;
      elems[i].Format = vertex_format(pd->attrs[i].format);
      elems[i].InputSlot = (UINT)slot;
      elems[i].AlignedByteOffset = (UINT)pd->attrs[i].offset;
      elems[i].InputSlotClass =
          inst ? D3D11_INPUT_PER_INSTANCE_DATA : D3D11_INPUT_PER_VERTEX_DATA;
      elems[i].InstanceDataStepRate = inst ? 1u : 0u;
    }
    hr = ID3D11Device_CreateInputLayout(d->dev, elems, (UINT)pd->n_attrs, vs_ptr, vs_len,
                                        &p->layout);
    if (FAILED(hr) || !p->layout) {
      set_hr_err(err, "pipeline: CreateInputLayout failed", hr);
      rc = pipe_create_status(hr);
      goto fail;
    }
  }
  PG_COMPILE_POINT(3);
  free(vs_owned);
  free(ps_owned);
  vs_owned = ps_owned = NULL;
  if (vs_blob) {
    vs_blob->lpVtbl->Release(vs_blob);
    vs_blob = NULL;
  }
  if (ps_blob) {
    ps_blob->lpVtbl->Release(ps_blob);
    ps_blob = NULL;
  }

  D3D11_RASTERIZER_DESC rsd;
  memset(&rsd, 0, sizeof rsd);
  rsd.FillMode = D3D11_FILL_SOLID;
  rsd.CullMode = pd->cull_mode == PION_GPU_CULL_FRONT  ? D3D11_CULL_FRONT
                 : pd->cull_mode == PION_GPU_CULL_BACK ? D3D11_CULL_BACK
                                                       : D3D11_CULL_NONE;
  rsd.FrontCounterClockwise = pd->front_face == PION_GPU_FRONT_CCW ? TRUE : FALSE;
  if (pd->polygon_offset && pd->topology != PION_GPU_TOPO_LINES) {
    rsd.DepthBias = clamp_depth_bias(pd->offset_units);
    rsd.SlopeScaledDepthBias = pd->offset_factor;
  }
  rsd.DepthBiasClamp = 0.0f;
  rsd.DepthClipEnable = TRUE;
  rsd.ScissorEnable = TRUE;
  rsd.MultisampleEnable = pd->sample_count > 1 ? TRUE : FALSE;
  rsd.AntialiasedLineEnable = FALSE;
  hr = ID3D11Device_CreateRasterizerState(d->dev, &rsd, &p->rs);
  if (FAILED(hr) || !p->rs) {
    set_hr_err(err, "pipeline: CreateRasterizerState failed", hr);
    rc = hr_status(hr);
    goto fail;
  }

  D3D11_DEPTH_STENCIL_DESC dsd;
  memset(&dsd, 0, sizeof dsd);
  dsd.DepthEnable = (pd->depth_test || pd->depth_write) ? TRUE : FALSE;
  dsd.DepthWriteMask =
      pd->depth_write ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
  dsd.DepthFunc = pd->depth_test ? d3d_compare(pd->depth_compare) : D3D11_COMPARISON_ALWAYS;
  dsd.StencilEnable = FALSE;
  hr = ID3D11Device_CreateDepthStencilState(d->dev, &dsd, &p->dss);
  if (FAILED(hr) || !p->dss) {
    set_hr_err(err, "pipeline: CreateDepthStencilState failed", hr);
    rc = hr_status(hr);
    goto fail;
  }

  D3D11_BLEND_DESC bsd;
  memset(&bsd, 0, sizeof bsd);
  bsd.RenderTarget[0].BlendEnable = (pd->blend_enabled && !pd->depth_only) ? TRUE : FALSE;
  bsd.RenderTarget[0].SrcBlend = blend_factor(pd->src_rgb, 0);
  bsd.RenderTarget[0].DestBlend = blend_factor(pd->dst_rgb, 0);
  bsd.RenderTarget[0].BlendOp = blend_op(pd->op_rgb);
  bsd.RenderTarget[0].SrcBlendAlpha = blend_factor(pd->src_alpha, 1);
  bsd.RenderTarget[0].DestBlendAlpha = blend_factor(pd->dst_alpha, 1);
  bsd.RenderTarget[0].BlendOpAlpha = blend_op(pd->op_alpha);
  bsd.RenderTarget[0].RenderTargetWriteMask = pd->depth_only ? 0 : D3D11_COLOR_WRITE_ENABLE_ALL;
  hr = ID3D11Device_CreateBlendState(d->dev, &bsd, &p->bs);
  if (FAILED(hr) || !p->bs) {
    set_hr_err(err, "pipeline: CreateBlendState failed", hr);
    rc = hr_status(hr);
    goto fail;
  }

  p->prim = pd->topology == PION_GPU_TOPO_LINES ? D3D11_PRIMITIVE_TOPOLOGY_LINELIST
                                                : D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
  p->n_streams = pd->n_streams;
  for (int k = 0; k < pd->n_streams; k++) {
    p->stream_stride[k] = (UINT)pd->stream_stride[k];
  }
  *out = p;
  return PION_GPU_OK;

fail:
  free(vs_owned);
  free(ps_owned);
  if (vs_blob) {
    vs_blob->lpVtbl->Release(vs_blob);
  }
  if (ps_blob) {
    ps_blob->lpVtbl->Release(ps_blob);
  }
  free_pipe_fields(p);
  free(p);
  return rc;
}

void pgb_pipeline_free(void *dev, void *pipe) {
  (void)dev;
  pg_d3d_pipe *p = (pg_d3d_pipe *)pipe;
  if (!p) {
    return;
  }
  free_pipe_fields(p);
  free(p);
}

typedef struct pg_pipe_batch_ctx {
  void *dev;
  const pgb_pipeline_desc *descs;
  int n;
  volatile LONG next_idx;
  void **out;
  int64_t *ub_min_size;
  int *rcs;
  char **errs;
  pgb_cancelled_fn cancelled; /* jobs only */
  void *cancel_ctx;
} pg_pipe_batch_ctx;

static DWORD WINAPI pg_pipe_batch_worker(LPVOID arg) {
  pg_pipe_batch_ctx *c = (pg_pipe_batch_ctx *)arg;
  for (;;) {
    LONG i = InterlockedIncrement(&c->next_idx) - 1;
    if (i >= c->n) {
      break;
    }
    if (c->cancelled && c->cancelled(c->cancel_ctx)) {
      c->rcs[i] = PION_GPU_E_INVALID_HANDLE;
      continue;
    }
    c->rcs[i] = pgb_pipeline_new(
        c->dev, &c->descs[i], &c->out[i],
        c->ub_min_size + (size_t)i * (PION_GPU_MAX_BINDING_SLOT + 1), &c->errs[i]);
  }
  return 0;
}

/* A batch, on the device thread (`cancelled` NULL) or for a job on any other. It uses only
 * `dev->dev` (an ID3D11Device is free-threaded; SINGLETHREADED ones are never adopted). */
static int build_batch(pg_d3d_dev *dev, const pgb_pipeline_desc *d, int n, void **out,
                       int64_t *ub_min_size, pgb_cancelled_fn cancelled, void *cancel_ctx,
                       int *failed, char **err) {
  *failed = -1;
  for (int i = 0; i < n; i++) {
    out[i] = NULL;
  }
  if (n <= 1) {
    for (int i = 0; i < n; i++) {
      int rc = pgb_pipeline_new(dev, &d[i], &out[i],
                                ub_min_size + (size_t)i * (PION_GPU_MAX_BINDING_SLOT + 1), err);
      if (rc != PION_GPU_OK) {
        *failed = i;
        return rc;
      }
    }
    return PION_GPU_OK;
  }
  int rcs[PION_GPU_MAX_BATCH_PIPELINES];
  char *errs[PION_GPU_MAX_BATCH_PIPELINES];
  memset(rcs, 0, sizeof rcs);
  memset(errs, 0, sizeof errs);
  pg_pipe_batch_ctx ctx = {dev, d, n, 0, out, ub_min_size, rcs, errs, cancelled, cancel_ctx};
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  int threads = (int)si.dwNumberOfProcessors;
  if (threads < 1) threads = 1;
  if (threads > 8) threads = 8;
  if (threads > n) threads = n;
  HANDLE handles[8];
  int spawned = 0;
  for (int t = 0; t < threads - 1; t++) {
    HANDLE h = CreateThread(NULL, 0, pg_pipe_batch_worker, &ctx, 0, NULL);
    if (h) {
      handles[spawned++] = h;
    }
  }
  pg_pipe_batch_worker(&ctx);
  if (spawned > 0) {
    WaitForMultipleObjects((DWORD)spawned, handles, TRUE, INFINITE);
    for (int t = 0; t < spawned; t++) {
      CloseHandle(handles[t]);
    }
  }
  int first_fail = -1;
  for (int i = 0; i < n; i++) {
    if (rcs[i] != PION_GPU_OK && first_fail < 0) {
      first_fail = i;
    }
  }
  if (first_fail >= 0) {
    if (err && !*err && errs[first_fail]) {
      *err = errs[first_fail];
      errs[first_fail] = NULL;
    }
    for (int i = 0; i < n; i++) {
      free(errs[i]);
      if (out[i]) {
        pgb_pipeline_free(dev, out[i]);
        out[i] = NULL;
      }
    }
    *failed = first_fail;
    return rcs[first_fail];
  }
  for (int i = 0; i < n; i++) {
    free(errs[i]);
  }
  return PION_GPU_OK;
}

int pgb_pipelines_new(void *dev, const pgb_pipeline_desc *d, int n, void **out,
                      int64_t *ub_min_size, int *failed, char **err) {
  return build_batch((pg_d3d_dev *)dev, d, n, out, ub_min_size, NULL, NULL, failed, err);
}

const int pgb_free_needs_device_thread = 0; /* the device and its objects are free-threaded */

/* A job's context: its own reference to the ID3D11Device and nothing else, so no job can reach the
 * immediate context. */
int pgb_job_open(void *dev, void **job, char **err) {
  const pg_d3d_dev *d = (const pg_d3d_dev *)dev;
  int rc = ensure_d3dcompiler(err);
  if (rc != PION_GPU_OK) {
    return rc;
  }
  pg_d3d_dev *j = (pg_d3d_dev *)calloc(1, sizeof *j);
  if (!j) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  j->dev = d->dev;
  ID3D11Device_AddRef(j->dev);
  j->fl = d->fl;
  j->adopted = 1;
  *job = j;
  return PION_GPU_OK;
}

void pgb_job_close(void *job) {
  pg_d3d_dev *j = (pg_d3d_dev *)job;
  ID3D11Device_Release(j->dev);
  free(j);
}

int pgb_job_compile(void *job, const pgb_pipeline_desc *d, int n, void **out, int64_t *ub_min_size,
                    pgb_cancelled_fn cancelled, void *ctx, int *failed, char **err) {
  return build_batch((pg_d3d_dev *)job, d, n, out, ub_min_size, cancelled, ctx, failed, err);
}

void pgb_job_discard(void *job, void **pipes, int n) {
  for (int i = 0; i < n; i++) {
    pgb_pipeline_free(job, pipes[i]);
    pipes[i] = NULL;
  }
}

int pgb_job_adopt(void *dev, void **pipes, int n, char **err) {
  (void)dev;
  (void)pipes;
  (void)n;
  (void)err;
  return PION_GPU_OK;
}

/* ---- Render pass ---- */

static void unbind_srvs(ID3D11DeviceContext *ctx) {
  static ID3D11ShaderResourceView *const nulls[PION_GPU_MAX_BINDING_SLOT + 1] = {NULL};
  ID3D11DeviceContext_VSSetShaderResources(ctx, 0, PION_GPU_MAX_BINDING_SLOT + 1, nulls);
  ID3D11DeviceContext_PSSetShaderResources(ctx, 0, PION_GPU_MAX_BINDING_SLOT + 1, nulls);
}

static void encode_render_pass(pg_d3d_dev *d, ID3D11DeviceContext *ctx, pg_d3d_rt *r,
                               const pgb_pass *pass, const pgb_draw *draws, int n) {
  /* Unbind SRVs before attaching RTV/DSV to avoid D3D11 read-after-write hazards across passes. */
  unbind_srvs(ctx);
#ifdef PION_GPU_TESTING
  d->last_pass_init_clear = r->needs_init_clear ? 1 : 0;
#endif
  if (r->needs_init_clear) {
    if (r->rtv && !pass->has_clear_color) {
      const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
      ID3D11DeviceContext_ClearRenderTargetView(ctx, r->rtv, zero);
    }
    if (r->dsv && !pass->has_clear_depth) {
      ID3D11DeviceContext_ClearDepthStencilView(ctx, r->dsv,
                                                D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
    }
    if (r->depth_resolve_dsv) {
      ID3D11DeviceContext_ClearDepthStencilView(ctx, r->depth_resolve_dsv,
                                                D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
    }
    r->needs_init_clear = 0;
  }
  if (pass->has_clear_color && r->rtv) {
    ID3D11DeviceContext_ClearRenderTargetView(ctx, r->rtv, pass->clear_color);
  }
  if (pass->has_clear_depth && r->dsv) {
    ID3D11DeviceContext_ClearDepthStencilView(ctx, r->dsv,
                                              D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL,
                                              pass->clear_depth, 0);
  }
  ID3D11DeviceContext_OMSetRenderTargets(ctx, r->rtv ? 1u : 0u, r->rtv ? &r->rtv : NULL, r->dsv);
  D3D11_VIEWPORT vp;
  vp.TopLeftX = (FLOAT)pass->vx;
  vp.TopLeftY = (FLOAT)pass->vy;
  vp.Width = (FLOAT)pass->vw;
  vp.Height = (FLOAT)pass->vh;
  vp.MinDepth = 0.0f;
  vp.MaxDepth = 1.0f;
  ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);

  const D3D11_RECT full = {0, 0, (LONG)r->w, (LONG)r->h};
  const float blend_zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  pg_d3d_pipe *cur = NULL;
  for (int i = 0; i < n; i++) {
    const pgb_draw *dr = &draws[i];
    if (dr->count == 0 || dr->instance_count == 0 ||
        (dr->has_scissor && (dr->sw == 0 || dr->sh == 0))) {
      continue;
    }
    pg_d3d_pipe *p = (pg_d3d_pipe *)dr->pipeline;
    if (p != cur) {
      ID3D11DeviceContext_IASetInputLayout(ctx, p->layout);
      ID3D11DeviceContext_IASetPrimitiveTopology(ctx, p->prim);
      ID3D11DeviceContext_VSSetShader(ctx, p->vs, NULL, 0);
      ID3D11DeviceContext_PSSetShader(ctx, p->ps, NULL, 0);
      ID3D11DeviceContext_RSSetState(ctx, p->rs);
      ID3D11DeviceContext_OMSetDepthStencilState(ctx, p->dss, 0);
      ID3D11DeviceContext_OMSetBlendState(ctx, p->bs, blend_zero, 0xFFFFFFFFu);
      cur = p;
    }
    D3D11_RECT sc = full;
    if (dr->has_scissor) {
      sc.left = (LONG)dr->sx;
      sc.top = (LONG)dr->sy;
      sc.right = (LONG)(dr->sx + dr->sw);
      sc.bottom = (LONG)(dr->sy + dr->sh);
    }
    ID3D11DeviceContext_RSSetScissorRects(ctx, 1, &sc);

    ID3D11Buffer *vbs[PION_GPU_MAX_VERTEX_BUFFERS];
    UINT offs[PION_GPU_MAX_VERTEX_BUFFERS] = {0};
    for (int k = 0; k < dr->n_vertex_buffers; k++) {
      vbs[k] = ((pg_d3d_buf *)dr->vertex_buffers[k])->buf;
    }
    if (dr->n_vertex_buffers > 0) {
      ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, (UINT)dr->n_vertex_buffers, vbs,
                                             p->stream_stride, offs);
    }
    for (int u = 0; u < dr->n_uniforms; u++) {
      ID3D11Buffer *cb = ((pg_d3d_buf *)dr->uniform_buffer[u])->buf;
      UINT slot = (UINT)dr->uniform_slot[u];
      ID3D11DeviceContext_VSSetConstantBuffers(ctx, slot, 1, &cb);
      ID3D11DeviceContext_PSSetConstantBuffers(ctx, slot, 1, &cb);
    }
    for (int t = 0; t < dr->n_textures; t++) {
      ID3D11ShaderResourceView *srv = ((pg_d3d_tex *)dr->textures[t].texture)->srv;
      ID3D11SamplerState *sm = ((pg_d3d_sampler *)dr->textures[t].sampler)->state;
      UINT tslot = (UINT)dr->textures[t].tex_slot;
      UINT sslot = (UINT)dr->textures[t].samp_slot;
      ID3D11DeviceContext_VSSetShaderResources(ctx, tslot, 1, &srv);
      ID3D11DeviceContext_PSSetShaderResources(ctx, tslot, 1, &srv);
      ID3D11DeviceContext_VSSetSamplers(ctx, sslot, 1, &sm);
      ID3D11DeviceContext_PSSetSamplers(ctx, sslot, 1, &sm);
    }
    if (dr->index_buffer) {
      ID3D11Buffer *ib = ((pg_d3d_buf *)dr->index_buffer)->buf;
      ID3D11DeviceContext_IASetIndexBuffer(
          ctx, ib, dr->index_is_u32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT, 0);
      ID3D11DeviceContext_DrawIndexedInstanced(ctx, (UINT)dr->count, (UINT)dr->instance_count,
                                               (UINT)dr->first, 0, 0);
    } else {
      ID3D11DeviceContext_DrawInstanced(ctx, (UINT)dr->count, (UINT)dr->instance_count,
                                        (UINT)dr->first, 0);
    }
  }

  unbind_srvs(ctx);
  ID3D11DeviceContext_OMSetRenderTargets(ctx, 0, NULL, NULL);
  if (r->msaa) {
    ID3D11DeviceContext_ResolveSubresource(ctx, (ID3D11Resource *)r->color.tex, 0,
                                           (ID3D11Resource *)r->msaa, 0, r->color_dxgi);
  }
  if (r->msaa_depth_srv && r->depth_resolve_dsv) {
    D3D11_VIEWPORT rvp = {0.0f, 0.0f, (FLOAT)r->w, (FLOAT)r->h, 0.0f, 1.0f};
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 0, NULL, r->depth_resolve_dsv);
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &rvp);
    ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(ctx, d->dres_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, d->dres_ps, NULL, 0);
    ID3D11DeviceContext_RSSetState(ctx, d->dres_rs);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, d->dres_dss, 0);
    ID3D11DeviceContext_OMSetBlendState(ctx, NULL, blend_zero, 0xFFFFFFFFu);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &r->msaa_depth_srv);
    ID3D11DeviceContext_Draw(ctx, 3, 0);
  }
  /* Release every resource reference held by the immediate context so destroyed buffers/textures
   * free promptly and no stale bindings leak into a later pass. */
  ID3D11DeviceContext_ClearState(ctx);
}

int pgb_render_pass(void *dev, void *rtp, const pgb_pass *pass, const pgb_draw *draws, int n,
                    char **err) {
#ifdef PION_GPU_HOST_ONLY
  (void)dev, (void)rtp, (void)pass, (void)draws, (void)n;
  pgb_set_err(err, "synchronous render_pass is disabled under PION_GPU_HOST_ONLY");
  return PION_GPU_E_UNSUPPORTED;
#else
  pg_d3d_dev *d = (pg_d3d_dev *)dev;
  pg_d3d_rt *r = (pg_d3d_rt *)rtp;
  encode_render_pass(d, d3d_ctx(d), r, pass, draws, n);
  return wait_gpu(d, err);
#endif
}

/* ---- Readback ---- */

#ifndef PION_GPU_HOST_ONLY
static int read_color(void *dev, void *rtp, int w, int h, int bpp, unsigned char *out, char **err) {
  pg_d3d_dev *d = (pg_d3d_dev *)dev;
  pg_d3d_rt *r = (pg_d3d_rt *)rtp;
  ID3D11DeviceContext *ctx = d3d_ctx(d);
  D3D11_TEXTURE2D_DESC sd;
  memset(&sd, 0, sizeof sd);
  sd.Width = (UINT)w;
  sd.Height = (UINT)h;
  sd.MipLevels = 1;
  sd.ArraySize = 1;
  sd.Format = r->color_dxgi;
  sd.SampleDesc.Count = 1;
  sd.Usage = D3D11_USAGE_STAGING;
  sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ID3D11Texture2D *staging = NULL;
  HRESULT hr = ID3D11Device_CreateTexture2D(d->dev, &sd, NULL, &staging);
  if (FAILED(hr) || !staging) {
    set_hr_err(err, "Direct3D 11 readback staging texture failed", hr);
    return hr_status(hr);
  }
  ID3D11DeviceContext_CopySubresourceRegion(ctx, (ID3D11Resource *)staging, 0, 0, 0, 0,
                                            (ID3D11Resource *)r->color.tex, 0, NULL);
  D3D11_MAPPED_SUBRESOURCE map;
  memset(&map, 0, sizeof map);
  hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &map);
  if (FAILED(hr)) {
    ID3D11Texture2D_Release(staging);
    set_hr_err(err, "Direct3D 11 readback Map failed", hr);
    return hr_status(hr);
  }
  size_t row = (size_t)w * (size_t)bpp;
  const unsigned char *src = (const unsigned char *)map.pData;
  for (int y = 0; y < h; y++) {
    memcpy(out + (size_t)y * row, src + (size_t)y * map.RowPitch, row);
  }
  ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)staging, 0);
  ID3D11Texture2D_Release(staging);
  return PION_GPU_OK;
}
#endif

int pgb_read_rgba8(void *dev, void *rtp, int w, int h, unsigned char *out, char **err) {
#ifdef PION_GPU_HOST_ONLY
  (void)dev, (void)rtp, (void)w, (void)h, (void)out;
  pgb_set_err(err, "readback is disabled under PION_GPU_HOST_ONLY");
  return PION_GPU_E_UNSUPPORTED;
#else
  return read_color(dev, rtp, w, h, 4, out, err);
#endif
}

int pgb_read_rgba16f(void *dev, void *rtp, int w, int h, unsigned char *out, char **err) {
#ifdef PION_GPU_HOST_ONLY
  (void)dev, (void)rtp, (void)w, (void)h, (void)out;
  pgb_set_err(err, "readback is disabled under PION_GPU_HOST_ONLY");
  return PION_GPU_E_UNSUPPORTED;
#else
  return read_color(dev, rtp, w, h, 8, out, err);
#endif
}

/* ---- Host device adoption ---- */

int pgb_device_adopt(int backend, void *device, void *context, void **out, pgb_caps *caps,
                     char **err) {
  if (backend != PION_GPU_HOST_D3D11) {
    pgb_set_err(err, "host device backend must be PION_GPU_HOST_D3D11 on Windows");
    return PION_GPU_E_UNSUPPORTED;
  }
  if (!device || !context) {
    pgb_set_err(err, "host device and immediate context must be non-NULL");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  ID3D11Device *dev = NULL;
  if (FAILED(IUnknown_QueryInterface((IUnknown *)device, &PG_IID_ID3D11Device, (void **)&dev)) ||
      !dev) {
    pgb_set_err(err, "host device does not implement ID3D11Device");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  ID3D11DeviceContext *ctx = NULL;
  if (FAILED(IUnknown_QueryInterface((IUnknown *)context, &PG_IID_ID3D11DeviceContext,
                                     (void **)&ctx)) ||
      !ctx) {
    ID3D11Device_Release(dev);
    pgb_set_err(err, "host context does not implement ID3D11DeviceContext");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  if (ID3D11DeviceContext_GetType(ctx) != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
    ID3D11DeviceContext_Release(ctx);
    ID3D11Device_Release(dev);
    pgb_set_err(err, "host context must be an immediate ID3D11DeviceContext");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  ID3D11Device *ctx_dev = NULL;
  ID3D11DeviceContext_GetDevice(ctx, &ctx_dev);
  int same_dev = com_same_object((IUnknown *)dev, (IUnknown *)ctx_dev);
  if (ctx_dev) {
    ID3D11Device_Release(ctx_dev);
  }
  if (!same_dev) {
    ID3D11DeviceContext_Release(ctx);
    ID3D11Device_Release(dev);
    pgb_set_err(err, "host context does not belong to the host device");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  if (ID3D11Device_GetCreationFlags(dev) & D3D11_CREATE_DEVICE_SINGLETHREADED) {
    ID3D11DeviceContext_Release(ctx);
    ID3D11Device_Release(dev);
    pgb_set_err(err, "host Direct3D 11 device must not be created with "
                     "D3D11_CREATE_DEVICE_SINGLETHREADED");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  D3D_FEATURE_LEVEL fl = ID3D11Device_GetFeatureLevel(dev);
  if (fl < D3D_FEATURE_LEVEL_10_0) {
    ID3D11DeviceContext_Release(ctx);
    ID3D11Device_Release(dev);
    pgb_set_err(err, "host Direct3D 11 device feature level must be >= 10_0");
    return PION_GPU_E_UNSUPPORTED;
  }
  ID3D11Device1 *dev1 = NULL;
  ID3D11DeviceContext1 *ctx1 = NULL;
  if (FAILED(IUnknown_QueryInterface((IUnknown *)dev, &PG_IID_ID3D11Device1, (void **)&dev1)) ||
      !dev1 ||
      FAILED(IUnknown_QueryInterface((IUnknown *)ctx, &PG_IID_ID3D11DeviceContext1,
                                     (void **)&ctx1)) ||
      !ctx1) {
    if (ctx1) {
      ID3D11DeviceContext1_Release(ctx1);
    }
    if (dev1) {
      ID3D11Device1_Release(dev1);
    }
    ID3D11DeviceContext_Release(ctx);
    ID3D11Device_Release(dev);
    pgb_set_err(err, "Direct3D 11.1 (ID3D11Device1 / ID3D11DeviceContext1) is required for host "
                     "device adoption");
    return PION_GPU_E_UNSUPPORTED;
  }
  D3D_FEATURE_LEVEL state_fl = fl;
  ID3DDeviceContextState *bstate = NULL;
  HRESULT hr = ID3D11Device1_CreateDeviceContextState(dev1, 0, &state_fl, 1, D3D11_SDK_VERSION,
                                                      &PG_IID_ID3D11Device, NULL, &bstate);
  ID3D11Device1_Release(dev1);
  if (FAILED(hr) || !bstate) {
    ID3D11DeviceContext1_Release(ctx1);
    ID3D11DeviceContext_Release(ctx);
    ID3D11Device_Release(dev);
    set_hr_err(err, "Direct3D 11.1 CreateDeviceContextState failed", hr);
    return hr == E_OUTOFMEMORY ? PION_GPU_E_OUT_OF_MEMORY : PION_GPU_E_UNSUPPORTED;
  }
  pg_d3d_dev *d = (pg_d3d_dev *)calloc(1, sizeof *d);
  if (!d) {
    ID3DDeviceContextState_Release(bstate);
    ID3D11DeviceContext1_Release(ctx1);
    ID3D11DeviceContext_Release(ctx);
    ID3D11Device_Release(dev);
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  d->dev = dev;
  d->ctx = ctx;
  d->ctx1 = ctx1;
  d->bridge_state = bstate;
  d->fl = fl;
  d->adopted = 1;
  fill_caps(dev, fl, 1, caps);
  *out = d;
  return PION_GPU_OK;
}

static int validate_host_texture(pg_d3d_dev *d, void *native_tex, int w, int h, int fmt, int levels,
                                 UINT req_bind, ID3D11Texture2D **out_tex,
                                 D3D11_TEXTURE2D_DESC *out_desc, char **err) {
  if (!native_tex) {
    pgb_set_err(err, "host texture must be non-NULL");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  ID3D11Texture2D *tex = NULL;
  if (FAILED(IUnknown_QueryInterface((IUnknown *)native_tex, &PG_IID_ID3D11Texture2D,
                                     (void **)&tex)) ||
      !tex) {
    pgb_set_err(err, "host texture does not implement ID3D11Texture2D");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  ID3D11Device *tdev = NULL;
  ID3D11Texture2D_GetDevice(tex, &tdev);
  int same_dev = com_same_object((IUnknown *)d->dev, (IUnknown *)tdev);
  if (tdev) {
    ID3D11Device_Release(tdev);
  }
  if (!same_dev) {
    ID3D11Texture2D_Release(tex);
    pgb_set_err(err, "host texture does not belong to the adopted device");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  D3D11_TEXTURE2D_DESC td;
  memset(&td, 0, sizeof td);
  ID3D11Texture2D_GetDesc(tex, &td);
  if (td.ArraySize != 1) {
    ID3D11Texture2D_Release(tex);
    pgb_set_err(err, "host texture must have ArraySize == 1");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  if (td.SampleDesc.Count != 1) {
    ID3D11Texture2D_Release(tex);
    pgb_set_err(err, "host texture must be single-sampled (SampleDesc.Count == 1)");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  if (td.Width != (UINT)w || td.Height != (UINT)h) {
    ID3D11Texture2D_Release(tex);
    pgb_set_err(err, "host texture dimensions do not match descriptor");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  if (td.MipLevels != (UINT)levels) {
    ID3D11Texture2D_Release(tex);
    pgb_set_err(err, "host texture MipLevels does not match descriptor");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  /* Allowlist of supported color formats (rejects TYPELESS, depth, YUV, etc.). */
  DXGI_FORMAT want_fmt = DXGI_FORMAT_UNKNOWN;
  if (fmt == PION_GPU_FMT_RGBA8_UNORM || fmt == PION_GPU_FMT_RGBA8_UNORM_SRGB ||
      fmt == PION_GPU_FMT_BGRA8_UNORM || fmt == PION_GPU_FMT_RG16_FLOAT ||
      fmt == PION_GPU_FMT_RGBA16_FLOAT ||
      (fmt == PION_GPU_FMT_RGBA32_FLOAT && (req_bind & D3D11_BIND_RENDER_TARGET) == 0)) {
    want_fmt = color_dxgi_format(fmt);
  }
  if (want_fmt == DXGI_FORMAT_UNKNOWN || td.Format != want_fmt) {
    ID3D11Texture2D_Release(tex);
    pgb_set_err(err, "host texture format does not match descriptor or is unsupported");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  const UINT allowed_misc = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
                            D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                            D3D11_RESOURCE_MISC_GDI_COMPATIBLE | D3D11_RESOURCE_MISC_GENERATE_MIPS;
  if (td.MiscFlags & ~allowed_misc) {
    ID3D11Texture2D_Release(tex);
    pgb_set_err(err, "host texture has unsupported MiscFlags (e.g. cube or tiled)");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  if ((td.BindFlags & req_bind) != req_bind) {
    ID3D11Texture2D_Release(tex);
    pgb_set_err(err, "host texture is missing required bind flags");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  UINT sup = 0;
  if (FAILED(ID3D11Device_CheckFormatSupport(d->dev, want_fmt, &sup))) {
    ID3D11Texture2D_Release(tex);
    pgb_set_err(err, "host texture format support query failed");
    return PION_GPU_E_UNSUPPORTED;
  }
  if ((req_bind & D3D11_BIND_RENDER_TARGET) && !(sup & D3D11_FORMAT_SUPPORT_RENDER_TARGET)) {
    ID3D11Texture2D_Release(tex);
    pgb_set_err(err, "host device does not support render target usage for this format");
    return PION_GPU_E_UNSUPPORTED;
  }
  if ((req_bind & D3D11_BIND_SHADER_RESOURCE) && !(sup & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE)) {
    ID3D11Texture2D_Release(tex);
    pgb_set_err(err, "host device does not support shader sampling for this format");
    return PION_GPU_E_UNSUPPORTED;
  }
  *out_tex = tex;
  *out_desc = td;
  return PION_GPU_OK;
}

int pgb_texture_wrap(void *dev, void *native_tex, int w, int h, int fmt, int levels, void **out,
                     char **err) {
  pg_d3d_dev *d = (pg_d3d_dev *)dev;
  ID3D11Texture2D *tex = NULL;
  D3D11_TEXTURE2D_DESC td;
  int rc = validate_host_texture(d, native_tex, w, h, fmt, levels, D3D11_BIND_SHADER_RESOURCE, &tex,
                                 &td, err);
  if (rc != PION_GPU_OK) {
    return rc;
  }
  pg_d3d_tex *t = (pg_d3d_tex *)calloc(1, sizeof *t);
  if (!t) {
    ID3D11Texture2D_Release(tex);
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  D3D11_SHADER_RESOURCE_VIEW_DESC sd;
  memset(&sd, 0, sizeof sd);
  sd.Format = td.Format;
  sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  sd.Texture2D.MostDetailedMip = 0;
  sd.Texture2D.MipLevels = td.MipLevels;
  HRESULT hr = ID3D11Device_CreateShaderResourceView(d->dev, (ID3D11Resource *)tex, &sd, &t->srv);
  if (FAILED(hr) || !t->srv) {
    ID3D11Texture2D_Release(tex);
    free(t);
    set_hr_err(err, "Direct3D 11 wrapped texture SRV failed", hr);
    return hr_status(hr);
  }
  t->tex = tex;
  t->fmt = td.Format;
  t->w = w;
  t->h = h;
  *out = t;
  return PION_GPU_OK;
}

int pgb_rt_wrap(void *dev, void *native_color, int w, int h, int fmt, int levels, int depth_fmt,
                int samples, void **out, void **color, void **depth, int *sampleable, char **err) {
  pg_d3d_dev *d = (pg_d3d_dev *)dev;
  ID3D11Texture2D *tex = NULL;
  D3D11_TEXTURE2D_DESC td;
  int rc = validate_host_texture(d, native_color, w, h, fmt, levels, D3D11_BIND_RENDER_TARGET, &tex,
                                 &td, err);
  if (rc != PION_GPU_OK) {
    return rc;
  }
  DXGI_FORMAT cfmt = td.Format;
  DXGI_FORMAT dsv_fmt = depth_fmt == PION_GPU_FMT_DEPTH32_FLOAT ? DXGI_FORMAT_D32_FLOAT
                                                                : DXGI_FORMAT_D24_UNORM_S8_UINT;
  if (samples > 1) {
    if (!fmt_supports_msaa4(d->dev, cfmt)) {
      ID3D11Texture2D_Release(tex);
      pgb_set_err(err, "host device does not support 4x multisampling for the color format");
      return PION_GPU_E_UNSUPPORTED;
    }
    if (depth_fmt != PION_GPU_FMT_NONE && !fmt_supports_msaa4(d->dev, dsv_fmt)) {
      ID3D11Texture2D_Release(tex);
      pgb_set_err(err, "host device does not support 4x multisampling for the depth format");
      return PION_GPU_E_UNSUPPORTED;
    }
  }
  pg_d3d_rt *r = (pg_d3d_rt *)calloc(1, sizeof *r);
  if (!r) {
    ID3D11Texture2D_Release(tex);
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  r->w = w;
  r->h = h;
  r->samples = samples;
  r->color_dxgi = cfmt;
  r->color.tex = tex;
  r->color.fmt = cfmt;
  r->color.w = w;
  r->color.h = h;

  HRESULT hr = S_OK;
  *sampleable = 0;
  if (td.BindFlags & D3D11_BIND_SHADER_RESOURCE) {
    UINT sup = 0;
    if (SUCCEEDED(ID3D11Device_CheckFormatSupport(d->dev, cfmt, &sup)) &&
        (sup & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE)) {
      D3D11_SHADER_RESOURCE_VIEW_DESC sd;
      memset(&sd, 0, sizeof sd);
      sd.Format = cfmt;
      sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      sd.Texture2D.MostDetailedMip = 0;
      sd.Texture2D.MipLevels = td.MipLevels;
      hr = ID3D11Device_CreateShaderResourceView(d->dev, (ID3D11Resource *)tex, &sd, &r->color.srv);
      if (FAILED(hr) || !r->color.srv) {
        set_hr_err(err, "Direct3D 11 wrapped render target color SRV failed", hr);
        goto fail;
      }
      *sampleable = 1;
    }
  }
  if (samples > 1) {
    D3D11_TEXTURE2D_DESC md;
    memset(&md, 0, sizeof md);
    md.Width = (UINT)w;
    md.Height = (UINT)h;
    md.MipLevels = 1;
    md.ArraySize = 1;
    md.Format = cfmt;
    md.SampleDesc.Count = (UINT)samples;
    md.Usage = D3D11_USAGE_DEFAULT;
    md.BindFlags = D3D11_BIND_RENDER_TARGET;
    hr = ID3D11Device_CreateTexture2D(d->dev, &md, NULL, &r->msaa);
    if (FAILED(hr) || !r->msaa) {
      set_hr_err(err, "Direct3D 11 MSAA color texture failed", hr);
      goto fail;
    }
    D3D11_RENDER_TARGET_VIEW_DESC rd;
    memset(&rd, 0, sizeof rd);
    rd.Format = cfmt;
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMS;
    hr = ID3D11Device_CreateRenderTargetView(d->dev, (ID3D11Resource *)r->msaa, &rd, &r->rtv);
  } else {
    D3D11_RENDER_TARGET_VIEW_DESC rd;
    memset(&rd, 0, sizeof rd);
    rd.Format = cfmt;
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rd.Texture2D.MipSlice = 0;
    hr = ID3D11Device_CreateRenderTargetView(d->dev, (ID3D11Resource *)tex, &rd, &r->rtv);
  }
  if (FAILED(hr) || !r->rtv) {
    set_hr_err(err, "Direct3D 11 wrapped render target RTV failed", hr);
    goto fail;
  }

  if (depth_fmt != PION_GPU_FMT_NONE) {
    DXGI_FORMAT typeless_fmt =
        depth_fmt == PION_GPU_FMT_DEPTH32_FLOAT ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS;
    DXGI_FORMAT srv_fmt = depth_fmt == PION_GPU_FMT_DEPTH32_FLOAT ? DXGI_FORMAT_R32_FLOAT
                                                                  : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    int msaa_resolve = samples > 1 && ensure_depth_resolve(d);
    if (msaa_resolve) {
      D3D11_TEXTURE2D_DESC md;
      memset(&md, 0, sizeof md);
      md.Width = (UINT)w;
      md.Height = (UINT)h;
      md.MipLevels = 1;
      md.ArraySize = 1;
      md.Format = typeless_fmt;
      md.SampleDesc.Count = (UINT)samples;
      md.Usage = D3D11_USAGE_DEFAULT;
      md.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
      hr = ID3D11Device_CreateTexture2D(d->dev, &md, NULL, &r->msaa_depth);
      if (FAILED(hr) || !r->msaa_depth) {
        set_hr_err(err, "Direct3D 11 MSAA depth texture failed", hr);
        goto fail;
      }
      D3D11_DEPTH_STENCIL_VIEW_DESC dsvd;
      memset(&dsvd, 0, sizeof dsvd);
      dsvd.Format = dsv_fmt;
      dsvd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
      hr = ID3D11Device_CreateDepthStencilView(d->dev, (ID3D11Resource *)r->msaa_depth, &dsvd,
                                               &r->dsv);
      if (FAILED(hr) || !r->dsv) {
        set_hr_err(err, "Direct3D 11 MSAA CreateDepthStencilView failed", hr);
        goto fail;
      }
      D3D11_SHADER_RESOURCE_VIEW_DESC msd;
      memset(&msd, 0, sizeof msd);
      msd.Format = srv_fmt;
      msd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
      hr = ID3D11Device_CreateShaderResourceView(d->dev, (ID3D11Resource *)r->msaa_depth, &msd,
                                                 &r->msaa_depth_srv);
      if (FAILED(hr) || !r->msaa_depth_srv) {
        set_hr_err(err, "Direct3D 11 MSAA depth SRV failed", hr);
        goto fail;
      }
      D3D11_TEXTURE2D_DESC rd2;
      memset(&rd2, 0, sizeof rd2);
      rd2.Width = (UINT)w;
      rd2.Height = (UINT)h;
      rd2.MipLevels = 1;
      rd2.ArraySize = 1;
      rd2.Format = typeless_fmt;
      rd2.SampleDesc.Count = 1;
      rd2.Usage = D3D11_USAGE_DEFAULT;
      rd2.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
      hr = ID3D11Device_CreateTexture2D(d->dev, &rd2, NULL, &r->depth.tex);
      if (FAILED(hr) || !r->depth.tex) {
        set_hr_err(err, "Direct3D 11 resolved depth texture failed", hr);
        goto fail;
      }
      r->depth.fmt = srv_fmt;
      r->depth.w = w;
      r->depth.h = h;
      D3D11_DEPTH_STENCIL_VIEW_DESC rdsvd;
      memset(&rdsvd, 0, sizeof rdsvd);
      rdsvd.Format = dsv_fmt;
      rdsvd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
      hr = ID3D11Device_CreateDepthStencilView(d->dev, (ID3D11Resource *)r->depth.tex, &rdsvd,
                                               &r->depth_resolve_dsv);
      if (FAILED(hr) || !r->depth_resolve_dsv) {
        set_hr_err(err, "Direct3D 11 resolved depth DSV failed", hr);
        goto fail;
      }
      D3D11_SHADER_RESOURCE_VIEW_DESC dsd;
      memset(&dsd, 0, sizeof dsd);
      dsd.Format = srv_fmt;
      dsd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      dsd.Texture2D.MostDetailedMip = 0;
      dsd.Texture2D.MipLevels = 1;
      hr = ID3D11Device_CreateShaderResourceView(d->dev, (ID3D11Resource *)r->depth.tex, &dsd,
                                                 &r->depth.srv);
      if (FAILED(hr) || !r->depth.srv) {
        set_hr_err(err, "Direct3D 11 resolved depth SRV failed", hr);
        goto fail;
      }
    } else {
      D3D11_TEXTURE2D_DESC dd;
      memset(&dd, 0, sizeof dd);
      dd.Width = (UINT)w;
      dd.Height = (UINT)h;
      dd.MipLevels = 1;
      dd.ArraySize = 1;
      dd.Format = samples == 1 ? typeless_fmt : dsv_fmt;
      dd.SampleDesc.Count = (UINT)samples;
      dd.Usage = D3D11_USAGE_DEFAULT;
      dd.BindFlags = D3D11_BIND_DEPTH_STENCIL | (samples == 1 ? D3D11_BIND_SHADER_RESOURCE : 0);
      hr = ID3D11Device_CreateTexture2D(d->dev, &dd, NULL, &r->depth.tex);
      if (FAILED(hr) || !r->depth.tex) {
        set_hr_err(err, "Direct3D 11 depth texture failed", hr);
        goto fail;
      }
      r->depth.fmt = srv_fmt;
      r->depth.w = w;
      r->depth.h = h;
      D3D11_DEPTH_STENCIL_VIEW_DESC dsvd;
      memset(&dsvd, 0, sizeof dsvd);
      dsvd.Format = dsv_fmt;
      dsvd.ViewDimension =
          samples > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
      hr = ID3D11Device_CreateDepthStencilView(d->dev, (ID3D11Resource *)r->depth.tex, &dsvd,
                                               &r->dsv);
      if (FAILED(hr) || !r->dsv) {
        set_hr_err(err, "Direct3D 11 CreateDepthStencilView failed", hr);
        goto fail;
      }
      if (samples == 1) {
        D3D11_SHADER_RESOURCE_VIEW_DESC dsd;
        memset(&dsd, 0, sizeof dsd);
        dsd.Format = srv_fmt;
        dsd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        dsd.Texture2D.MostDetailedMip = 0;
        dsd.Texture2D.MipLevels = 1;
        hr = ID3D11Device_CreateShaderResourceView(d->dev, (ID3D11Resource *)r->depth.tex, &dsd,
                                                   &r->depth.srv);
        if (FAILED(hr) || !r->depth.srv) {
          set_hr_err(err, "Direct3D 11 depth SRV failed", hr);
          goto fail;
        }
      }
    }
  }

  *out = r;
  *color = &r->color;
  *depth = r->depth.srv ? &r->depth : NULL;
  return PION_GPU_OK;

fail:
  free_rt_fields(r);
  free(r);
  return hr_status(hr);
}

int pgb_textures_alias(void *a, void *b) {
  if (!a || !b) {
    return 0;
  }
  if (a == b) {
    return 1;
  }
  pg_d3d_tex *ta = (pg_d3d_tex *)a;
  pg_d3d_tex *tb = (pg_d3d_tex *)b;
  if (!ta->tex || !tb->tex) {
    return 0;
  }
  return com_same_object((IUnknown *)ta->tex, (IUnknown *)tb->tex);
}

int pgb_render_pass_host(void *dev, void *rtp, const pgb_pass *pass, const pgb_draw *draws, int n,
                         void *host_cmd, char **err) {
  pg_d3d_dev *d = (pg_d3d_dev *)dev;
  pg_d3d_rt *r = (pg_d3d_rt *)rtp;
  if (!host_cmd || !com_same_object((IUnknown *)host_cmd, (IUnknown *)d->ctx)) {
    pgb_set_err(err, "host_cmd must be the adopted immediate ID3D11DeviceContext");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
#ifdef PION_GPU_TESTING
  d->ctx_allowed = 1;
#endif
  ID3D11DeviceContext *ctx = d3d_ctx(d);
  ID3DDeviceContextState *prev_state = NULL;
  ID3D11DeviceContext1_SwapDeviceContextState(d->ctx1, d->bridge_state, &prev_state);
  /* Start from a clean bridge state and restore the host's exact state on return. */
  ID3D11DeviceContext_ClearState(ctx);
  encode_render_pass(d, ctx, r, pass, draws, n);
  ID3D11DeviceContext1_SwapDeviceContextState(d->ctx1, prev_state, NULL);
  if (prev_state) {
    ID3DDeviceContextState_Release(prev_state);
  }
#ifdef PION_GPU_TESTING
  d->ctx_allowed = 0;
#endif
  HRESULT reason = ID3D11Device_GetDeviceRemovedReason(d->dev);
  if (FAILED(reason)) {
    set_hr_err(err, "Direct3D 11 device lost", reason);
    return PION_GPU_E_DEVICE_LOST;
  }
  return PION_GPU_OK;
}

#ifdef PION_GPU_TESTING
int pgb_test_d3d11_bound_objects(void *dev) {
  pg_d3d_dev *d = (pg_d3d_dev *)dev;
  ID3D11DeviceContext *ctx = d->ctx;
  int n = 0;
  ID3D11Buffer *cbs[14];
  memset(cbs, 0, sizeof cbs);
  ID3D11DeviceContext_VSGetConstantBuffers(ctx, 0, 14, cbs);
  for (int i = 0; i < 14; i++) {
    if (cbs[i]) {
      n++;
      ID3D11Buffer_Release(cbs[i]);
    }
  }
  memset(cbs, 0, sizeof cbs);
  ID3D11DeviceContext_PSGetConstantBuffers(ctx, 0, 14, cbs);
  for (int i = 0; i < 14; i++) {
    if (cbs[i]) {
      n++;
      ID3D11Buffer_Release(cbs[i]);
    }
  }
  ID3D11ShaderResourceView *srvs[16];
  memset(srvs, 0, sizeof srvs);
  ID3D11DeviceContext_VSGetShaderResources(ctx, 0, 16, srvs);
  for (int i = 0; i < 16; i++) {
    if (srvs[i]) {
      n++;
      ID3D11ShaderResourceView_Release(srvs[i]);
    }
  }
  memset(srvs, 0, sizeof srvs);
  ID3D11DeviceContext_PSGetShaderResources(ctx, 0, 16, srvs);
  for (int i = 0; i < 16; i++) {
    if (srvs[i]) {
      n++;
      ID3D11ShaderResourceView_Release(srvs[i]);
    }
  }
  ID3D11SamplerState *samps[16];
  memset(samps, 0, sizeof samps);
  ID3D11DeviceContext_VSGetSamplers(ctx, 0, 16, samps);
  for (int i = 0; i < 16; i++) {
    if (samps[i]) {
      n++;
      ID3D11SamplerState_Release(samps[i]);
    }
  }
  memset(samps, 0, sizeof samps);
  ID3D11DeviceContext_PSGetSamplers(ctx, 0, 16, samps);
  for (int i = 0; i < 16; i++) {
    if (samps[i]) {
      n++;
      ID3D11SamplerState_Release(samps[i]);
    }
  }
  ID3D11Buffer *vbs[16];
  UINT strides[16], offs[16];
  memset(vbs, 0, sizeof vbs);
  memset(strides, 0, sizeof strides);
  memset(offs, 0, sizeof offs);
  ID3D11DeviceContext_IAGetVertexBuffers(ctx, 0, 16, vbs, strides, offs);
  for (int i = 0; i < 16; i++) {
    if (vbs[i]) {
      n++;
      ID3D11Buffer_Release(vbs[i]);
    }
  }
  ID3D11Buffer *ib = NULL;
  DXGI_FORMAT ifmt = DXGI_FORMAT_UNKNOWN;
  UINT ioff = 0;
  ID3D11DeviceContext_IAGetIndexBuffer(ctx, &ib, &ifmt, &ioff);
  if (ib) {
    n++;
    ID3D11Buffer_Release(ib);
  }
  ID3D11RenderTargetView *rtv = NULL;
  ID3D11DepthStencilView *dsv = NULL;
  ID3D11DeviceContext_OMGetRenderTargets(ctx, 1, &rtv, &dsv);
  if (rtv) {
    n++;
    ID3D11RenderTargetView_Release(rtv);
  }
  if (dsv) {
    n++;
    ID3D11DepthStencilView_Release(dsv);
  }
  ID3D11VertexShader *vs = NULL;
  UINT nci = 0;
  ID3D11DeviceContext_VSGetShader(ctx, &vs, NULL, &nci);
  if (vs) {
    n++;
    ID3D11VertexShader_Release(vs);
  }
  ID3D11PixelShader *ps = NULL;
  nci = 0;
  ID3D11DeviceContext_PSGetShader(ctx, &ps, NULL, &nci);
  if (ps) {
    n++;
    ID3D11PixelShader_Release(ps);
  }
  ID3D11InputLayout *il = NULL;
  ID3D11DeviceContext_IAGetInputLayout(ctx, &il);
  if (il) {
    n++;
    ID3D11InputLayout_Release(il);
  }
  ID3D11RasterizerState *rs = NULL;
  ID3D11DeviceContext_RSGetState(ctx, &rs);
  if (rs) {
    n++;
    ID3D11RasterizerState_Release(rs);
  }
  ID3D11DepthStencilState *dss = NULL;
  UINT sref = 0;
  ID3D11DeviceContext_OMGetDepthStencilState(ctx, &dss, &sref);
  if (dss) {
    n++;
    ID3D11DepthStencilState_Release(dss);
  }
  ID3D11BlendState *bs = NULL;
  float bf[4] = {0};
  UINT smask = 0;
  ID3D11DeviceContext_OMGetBlendState(ctx, &bs, bf, &smask);
  if (bs) {
    n++;
    ID3D11BlendState_Release(bs);
  }
  ID3D11GeometryShader *gs = NULL;
  nci = 0;
  ID3D11DeviceContext_GSGetShader(ctx, &gs, NULL, &nci);
  if (gs) {
    n++;
    ID3D11GeometryShader_Release(gs);
  }
  ID3D11HullShader *hs = NULL;
  nci = 0;
  ID3D11DeviceContext_HSGetShader(ctx, &hs, NULL, &nci);
  if (hs) {
    n++;
    ID3D11HullShader_Release(hs);
  }
  ID3D11DomainShader *ds = NULL;
  nci = 0;
  ID3D11DeviceContext_DSGetShader(ctx, &ds, NULL, &nci);
  if (ds) {
    n++;
    ID3D11DomainShader_Release(ds);
  }
  ID3D11Buffer *sos[4];
  memset(sos, 0, sizeof sos);
  ID3D11DeviceContext_SOGetTargets(ctx, 4, sos);
  for (int i = 0; i < 4; i++) {
    if (sos[i]) {
      n++;
      ID3D11Buffer_Release(sos[i]);
    }
  }
  ID3D11Predicate *pred = NULL;
  BOOL pval = FALSE;
  ID3D11DeviceContext_GetPredication(ctx, &pred, &pval);
  if (pred) {
    n++;
    ID3D11Predicate_Release(pred);
  }
  return n;
}

int pgb_test_d3d11_bind_stale(void *dev, void *buf) {
  pg_d3d_dev *d = (pg_d3d_dev *)dev;
  pg_d3d_buf *b = (pg_d3d_buf *)buf;
  if (!b || !b->buf) {
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  ID3D11DeviceContext_VSSetConstantBuffers(d->ctx, 13, 1, &b->buf);
  return PION_GPU_OK;
}

int pgb_test_d3d11_adapter_info(void *dev, char *buf, size_t cap) {
  static const GUID iid_dxgi_dev = {
      0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
  pg_d3d_dev *d = (pg_d3d_dev *)dev;
  if (!d || !d->dev || !buf || cap == 0) {
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  char name[256] = "?";
  DXGI_ADAPTER_DESC desc;
  memset(&desc, 0, sizeof desc);
  IDXGIDevice *xd = NULL;
  if (SUCCEEDED(ID3D11Device_QueryInterface(d->dev, &iid_dxgi_dev, (void **)&xd)) && xd) {
    IDXGIAdapter *ad = NULL;
    if (SUCCEEDED(IDXGIDevice_GetAdapter(xd, &ad)) && ad) {
      if (SUCCEEDED(IDXGIAdapter_GetDesc(ad, &desc))) {
        WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, (int)sizeof name, NULL, NULL);
      }
      IDXGIAdapter_Release(ad);
    }
    IDXGIDevice_Release(xd);
  }
  const char *fl_str = d->fl == D3D_FEATURE_LEVEL_11_1   ? "11_1"
                       : d->fl == D3D_FEATURE_LEVEL_11_0 ? "11_0"
                       : d->fl == D3D_FEATURE_LEVEL_10_1 ? "10_1"
                       : d->fl == D3D_FEATURE_LEVEL_10_0 ? "10_0"
                                                         : "other";
  /* Microsoft Basic Render Driver (WARP) uses vendor 0x1414, device 0x008c. */
  int is_warp = (desc.VendorId == 0x1414u && desc.DeviceId == 0x008cu);
  snprintf(buf, cap, "adapter \"%s\" vendor=0x%04x device=0x%04x driver=%s fl=%s", name,
           (unsigned)desc.VendorId, (unsigned)desc.DeviceId, is_warp ? "warp" : "hardware", fl_str);
  return PION_GPU_OK;
}

int pgb_test_d3d11_last_init_clear(void *dev) {
  pg_d3d_dev *d = (pg_d3d_dev *)dev;
  return d ? d->last_pass_init_clear : -1;
}
#endif
