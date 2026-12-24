# gpu

Cross-platform offscreen 3D GPU access for Pion: one small, safe hardware abstraction over
**OpenGL ES 3.0** (Linux, Android), **Metal** (macOS, iOS) and **Direct3D 11** (Windows) for
renderers, visualization and image tools that need real GPU rasterization without a window.

```pion
let dev = Device::new_headless()?          // Err(Unsupported(..)) without a GPU backend
let rt = dev.create_render_target(256, 256, TextureFormat::Rgba8Unorm, true, 4)?
let pipe = dev.create_pipeline(desc)?      // GLSL ES 3.00 pair and / or MSL source
let vb = dev.create_buffer(BufferUsage::Vertex, vertices)?
dev.render_pass(rt, RenderPassDesc::{
  clear_color: Some((0.0, 0.0, 0.0, 1.0)), clear_depth: Some(1.0),
  viewport_x: 0, viewport_y: 0, viewport_w: 256, viewport_h: 256,
}, [DrawCall::{
  pipeline: pipe, vertex_buffer: vb, index_buffer: None, index_is_u32: false,
  count: 3, first: 0, uniforms: [], textures: [], scissor: None,
}])?
let rgba = dev.read_rgba8(rt)?             // 256 * 256 * 4 bytes, rows top-down
dev.close()
```

## Contract

- **Objects**: `Device`, `Buffer`, `Texture`, `Sampler`, `RenderTarget`, `Pipeline` hold only a
  `priv handle : Int64` into a generation-checked native table. An object is accepted only with
  the device that created it; after `destroy_*` / `close` (each idempotent) every use is
  `Err(InvalidHandle)`. `close` destroys every object of the device. Calls on one device are
  serialized natively and may come from any thread.
- **Validation before the GPU**: enums, sizes (buffers 1 B .. 256 MiB, textures 1 .. 16384 and the
  device limit), descriptor fields, viewport inside the target, pipeline format / depth / sample
  count equal to the target's, vertex and index ranges, every index against the vertex count,
  uniform buffers at least as large as the shader's block, every uniform / texture binding of the
  pipeline bound, and no pass sampling its own target. A refused pass draws nothing.
- **Coordinates (identical on all backends)**: framebuffer origin top-left; `read_rgba8` returns
  top-down `R, G, B, A` bytes; viewport and scissor are measured from the top-left; a render
  target sampled as a texture has v = 0 at its top row and an uploaded texture at its first data
  row; `front_face` is the clip-space winding (NDC y = +1 is the top). The GLES backend achieves
  this by negating `gl_Position.y` after the user's vertex `main` (and swapping the front face).
- **Shaders**: GLES uses `glsl_vertex` / `glsl_fragment` (`#version 300 es` first), binding
  uniform blocks by name to their slot (`glUniformBlockBinding`) and `sampler2D` uniforms to one
  texture unit per `texture_bindings` entry. Metal uses `msl_source` with the two entry points;
  vertex data is at `[[buffer(16)]]` (`[[stage_in]]` attributes at their locations), uniform
  buffers at `[[buffer(slot)]]`, textures and samplers at `[[texture(slot)]]` /
  `[[sampler(slot)]]`, bound to both stages. Direct3D 11 uses `PipelineOptions::hlsl`
  (`HlslShader { source, vertex_entry, fragment_entry }`, compiled as `vs_4_0` / `ps_4_0` with
  column-major matrix packing): vertex attributes use `ATTR<location>` semantics, uniform buffers
  `cbuffer ... : register(b<slot>)`, textures `register(t<tex_slot>)` and samplers
  `register(s<samp_slot>)`, all bound to both vertex and pixel stages (depth-only pipelines may
  leave `fragment_entry` empty). Blocks or samplers the compiler dropped as unused are skipped.
- **Formats & Limits**: `Rgba8Unorm`, `Rgba8UnormSrgb` (decoded when sampled, encoded when
  rendered), `Rg16Float` / `Rgba16Float` (IEEE half floats, little-endian; float render targets
  need `GL_EXT_color_buffer_float` or `GL_EXT_color_buffer_half_float` on GLES), `Rgba32Float`
  (sampled only). Depth formats are not color formats; a render target's depth buffer comes from
  `has_depth` (GLES `DEPTH24_STENCIL8`, Metal `Depth32Float`, D3D11 `D24_UNORM_S8_UINT`) or
  `RenderTargetDesc::depth_format`. `read_rgba8` reads `Rgba8Unorm` / `Rgba8UnormSrgb` targets,
  `read_rgba16f` `Rgba16Float` ones. On Direct3D 11, `BufferUsage::Uniform` buffers are capped at
  **64 KiB (65536 bytes)** (larger sizes return `Unsupported`), internally rounded up to a 16-byte
  multiple with a CPU shadow so partial `update_buffer` calls re-upload the whole cbuffer while
  preserving the caller's logical size for `ub_min_size` validation (`D3DReflect` reports cbuffer
  sizes rounded up to 16 bytes).
- **Ordering and completion**: calls on one device run one at a time, in the order they are
  made. Uploads (`buffer_new`, `update_buffer`, `texture_new`) have copied the caller's bytes
  when they return, so that memory can be reused at once, and report allocation failures
  (`OutOfMemory`) and driver errors from that call; the GPU may still be consuming the copy,
  but every later call on the device sees it. `render_pass` and `read_rgba8` wait for the GPU to
  finish before they return, so after a pass buffers can be updated and objects destroyed right
  away.
- **Host contexts (GLES)**: whatever EGL state the calling thread had (bound API, display,
  draw / read surfaces, context, e.g. a UI toolkit's own context) is current again when a call
  returns; the device's context is only current during the call.

## v0.2 additions

All v0.1 calls and descriptors keep their meaning; the new features come through new types and
methods.

- **Depth textures and shadow maps**: `create_depth_render_target(w, h, depth_format)` (no color
  attachment: draw into it with a depth-only pipeline, `color_format` = the same depth format)
  and `create_render_target_ex(RenderTargetDesc)` (`color_format : Option[..]`,
  `depth_format : Option[..]` `Depth24Stencil8` / `Depth32Float`, samples, `mipmaps`).
  `render_target_depth_texture(rt)` returns the depth buffer of a target as a texture owned by
  the target (v = 0 at its top row, GLES stores `0.5 * z_ndc + 0.5`, Metal and D3D11 store `z_ndc`); a 4x target
  resolves its depth into it after every pass (one sample per pixel). A sampler with `compare != None` is a hardware compare sampler (GLES
  `GL_COMPARE_REF_TO_TEXTURE` + `sampler2DShadow`, Metal `compareFunction` + `sample_compare`;
  `Linear` filters give 2x2 PCF); `compare = None` reads raw depth (mag `Nearest`, min `Nearest` or `NearestMipmapNearest`). Compare
  samplers accept depth textures only, and a pass may not sample its own target's depth.
- **Polygon offset**: `create_pipeline_with(desc, PipelineOptions)` with
  `polygon_offset_enabled` / `_factor` / `_units` (GLES `glPolygonOffset(factor, units)`, Metal
  `setDepthBias:units slopeScale:factor clamp:0`, D3D11 `DepthBias` / `SlopeScaledDepthBias`).
  On Direct3D 11, `DepthBias` is an integer, so fractional `polygon_offset_units` values are
  rounded to the nearest integer (clamped to `INT` range). `PipelineOptions::default()` changes
  nothing.
- **Batches (v0.2.2)**: `create_pipelines(descs)` / `create_pipelines_with([(desc, options)])`
  create up to `MAX_BATCH_PIPELINES` (256) pipelines in one call, in order, all or nothing: any
  refused descriptor or shader that does not compile fails the whole batch (its message starts
  with `pipeline <index>: `) and leaves no pipeline behind; `[]` gives `Ok([])`. Metal compiles
  the batch's distinct MSL sources concurrently, then its pipeline states concurrently
  (`dispatch_apply` on the global queue), and keeps each device's compiled libraries in a bounded
  cache keyed by source (256 entries / 64 MiB, least recently used out), so pipelines differing
  only in fixed-function state, in a batch or one by one, compile their source once. GLES 3 has
  one context per device and builds a batch in order with the same semantics.
- **Filters and mipmaps**: `FilterMode` has all six GL minification filters
  (`Nearest`, `Linear`, `NearestMipmapNearest`, `LinearMipmapNearest`, `NearestMipmapLinear`,
  `LinearMipmapLinear`; mipmap modes are minification only), mapped exactly on Metal
  (`minFilter` + `mipFilter`). `generate_mipmaps(tex)` rebuilds levels 1.. of a mipmapped texture
  or of a mipmapped render target's color texture after rendering.
- **HDR**: `Rgba16Float` / `Rg16Float` render targets (GLES needs `GL_EXT_color_buffer_float`
  or `GL_EXT_color_buffer_half_float`, else `Unsupported`) and `read_rgba16f(rt)`: top-down
  `w * h * 8` bytes of little-endian half floats exactly as stored (values above 1 and negative
  ones included).
- **Instancing**: `PipelineOptions::vertex_streams` (up to 8 `VertexStream`s, each with its
  stride, `VertexStepMode::Vertex` / `Instance` and attributes; a `mat4` is four `Float32x4`
  attributes at offsets 0 / 16 / 32 / 48) and `render_pass_instanced` with `InstancedDraw`
  (`call.vertex_buffer` = stream 0, `extra_vertex_buffers` = streams 1.., `instance_count`
  0..2^24, 0 draws nothing). Every per-vertex stream is checked against the vertices the draw
  reads and every per-instance stream against `instance_count`. GLES uses attribute divisors and
  `glDraw*Instanced`, Metal `[[buffer(16 + k)]]` with a per-instance step function.
- **Points**: `PointList` with `gl_PointSize` / `[[point_size]]`; `gl_PointCoord` /
  `[[point_coord]]` is (0, 0) at the point's top-left on GLES and Metal (the GLES wrapper flips
  its y to match the top-left framebuffer convention). **Direct3D 11 does not support `PointList`**
  (D3D11 has no variable point size or point coordinates; creating a `PointList` pipeline returns
  `Unsupported`). Cross-platform variable-size point sprites should use `TriangleList` with
  `VertexStepMode::Instance`.
- **`Rgba32Float`** sampled textures (16 bytes per texel, mag `Nearest` and min `Nearest` or `NearestMipmapNearest`, no mipmaps, never a
  render target), e.g. lookup tables read in the vertex shader: Metal binds every texture and
  sampler to the vertex stage as well as the fragment stage.

## Host adoption (v0.3, `native/pion_gpu_host.h`)

A native host renderer that already owns a GPU device can adopt it through the C ABI in
`native/pion_gpu_host.h` instead of creating a second device, rendering directly into host
textures without CPU readback. The Pion API intentionally does not wrap adopted devices (Pion
`Device` values cannot adopt a host device); Pion exposes only `host_api_v1() -> Ptr`, a pointer
to the static read-only v1 function table (not a resource handle), so a host renderer does not
need a link-time dependency on `packages/gpu`.

- **`pion_gpu_device_adopt` / `pion_gpu_device_caps`**: borrows the host's `id<MTLDevice>`
  (Metal), `ID3D11Device*` + immediate `ID3D11DeviceContext*` (Direct3D 11, requiring D3D11.1
  `ID3D11Device1` / `ID3D11DeviceContext1` and rejecting `D3D11_CREATE_DEVICE_SINGLETHREADED`) or
  the calling thread's current OpenGL ES 3 `EGLContext` (GLES3, since v0.7) and returns a normal
  generation-checked `Device` handle.
  `pion_gpu_device_caps` queries device limits and feature support (`max_texture_dim`, `msaa_4x`,
  `float_targets`, `float_msaa`, `depth_resolve_4x`, `bgra8_targets`) so hosts can choose
  fallbacks without probing. `pion_gpu_device_close` destroys bridge-owned objects and drops its
  reference without tearing down the host device.
- **Forward-compatible descriptors (fail-closed)**: `pion_gpu_host_device`,
  `pion_gpu_host_texture`, and `pion_gpu_host_caps` accept `struct_size` in
  `[PION_GPU_HOST_*_V1_SIZE, PION_GPU_HOST_MAX_STRUCT_SIZE]` (4096); new struct and function-table
  fields are append-only with zero-value v1 compatibility. Input structs with non-zero trailing
  bytes unknown to this version are rejected (`Unsupported`); output structs (`pion_gpu_host_caps`)
  zero any trailing bytes in `[sizeof(*out), struct_size)`.
- **`pion_gpu_rt_wrap` / `pion_gpu_texture_wrap`**: wrap single-sample 2D host textures (including
  `PION_GPU_FMT_BGRA8_UNORM`) after validating the underlying texture's protocol, device, 2D
  single-sample type, storage mode (refusing `MTLStorageModeMemoryless`), hazard tracking mode
  (refusing `MTLHazardTrackingModeUntracked`), pixel format, dimensions, mip count and usage
  bits. Wrapped render targets allocate and own their own MSAA and depth attachments (including
  resolved 4x depth textures on Apple3+ / Mac2 GPUs). Self-sampling is refused by underlying
  backing identity (`parentTexture` root, overlapping `buffer` byte ranges, and matching
  `iosurface` + `iosurfacePlane`) even across texture views or distinct handles.
  - **Internal attachment retention (enforced)**: bridge-allocated internal attachments on wrapped
    targets (4x MSAA color and depth) are NOT preserved across passes. Every pass into a wrapped
    target with `samples == 4` must set `clear_color`, and every pass into a wrapped target with
    depth must set `clear_depth` (otherwise refused with `InvalidArgument` before encoding).
    Single-sample color-only wrapped targets have no internal attachments and may omit
    `clear_color` to draw over existing host texture contents. Pass outputs remain sampleable via
    `rt_texture` / `rt_depth_texture` until the next pass. Self-created targets (`rt_new_ex`)
    keep their normal preserve-when-not-cleared semantics.
  - **Internal attachment memory budget (Metal)**: MSAA color (`samples == 4`) allocates
    `w * h * 4 * bpp` bytes (`bpp` = 4 for `Rgba8Unorm`/`Rgba8UnormSrgb`/`Bgra8Unorm`/`Rg16Float`,
    8 for `Rgba16Float`); depth (`depth_fmt != None`) allocates `w * h * samples * 4` bytes
    (`Depth32Float`); resolved depth (`depth_fmt != None && samples == 4`, Apple3+ / Mac2 GPUs)
    allocates `w * h * 4` bytes (`Depth32Float`).
- **`pion_gpu_render_pass_host`**: validates and encodes a serialized pass into the host's own
  `id<MTLCommandBuffer>` (Metal) or adopted immediate `ID3D11DeviceContext*` (D3D11) without
  committing, flushing, or waiting (a refused pass touches nothing). On D3D11, `host_cmd` must
  match the adopted immediate context by `IUnknown` identity (deferred or foreign contexts return
  `InvalidArgument`), and pipeline state is isolated with `SwapDeviceContextState` so the host's
  exact state is restored on return; unlike Metal (where `buffer_update` is thread-safe),
  D3D11 `buffer_update` and `render_pass_host` must run on the thread owning the immediate
  context (all other calls use `ID3D11Device` only). On Metal, `host_cmd` must belong to the
  adopted device, must retain its references (`retainedReferences`,
  not `commandBufferWithUnretainedReferences`), and must have no encoder currently open on it.
  If the host discards (does not commit) an encoded `host_cmd`, the target's contents are
  undefined and the next pass must clear; sampling a self-created target before its first pass
  also reads undefined contents.
- **Buffer renaming & cost**: on adopted Metal devices, `buffer_update` renames a buffer after
  it has been bound in a host pass so in-flight command buffers never race with CPU writes;
  synchronous `render_pass`, `read_rgba8`, `read_rgba16f` and `generate_mipmaps` return
  `Unsupported`. Because renaming allocates and copies the entire buffer even for a small partial
  update, hosts doing small per-frame updates should split them into smaller buffers.
- **`-DPION_GPU_HOST_ONLY`**: compiles out self-created devices, command queues, `commit` and
  wait paths completely (verified by `nm` and `strings` in `scripts/c-suite.sh`). This macro only
  applies when a host compiles the C/ObjC sources directly with `-DPION_GPU_HOST_ONLY`; packages
  built through `pionc` do not receive this define and still link self-created device / queue /
  `commit` symbols. `native/pion_gpu_host_test.m` acts as a Metal host and tests parity, no-wait
  buffer renaming, rejections, lifetimes and concurrency under `-O2`, ASan+UBSan, TSan and
  `PION_GPU_HOST_ONLY`.

## v0.4 additions (Direct3D 11 / HLSL)

- **Direct3D 11 backend (Windows)**: tries `D3D_DRIVER_TYPE_HARDWARE` first and falls back to
  `D3D_DRIVER_TYPE_WARP` (feature level >= `10_0`). Links only `d3d11` (local `GUID` copies, no
  `dxguid`/`uuid`); `d3dcompiler_47.dll` is loaded lazily from System32
  (`LoadLibraryExA(..., LOAD_LIBRARY_SEARCH_SYSTEM32)`). If `d3dcompiler_47.dll` is missing,
  pipeline creation returns `Unsupported` while the device remains usable.
- **WGSL for external backends (v0.8)**: `PipelineOptions::wgsl` defaults to `None`.
  An external renderer can consume `WgslShader { source, vertex_entry, fragment_entry }`
  directly from the options. The native and WebGL2 implementations neither compile
  WGSL nor encode it in pipeline descriptors. Supply their usual shader sources too.
  For explicit options literals, add `wgsl: None` or use `..PipelineOptions::default()`.
- **HLSL via `PipelineOptions::hlsl`**: `HlslShader { source, vertex_entry, fragment_entry }` is
  passed through `PipelineOptions::hlsl` (default `None`, encoded as an optional v0.4 trailing
  extension after v0.2; v0.1 / v0.2 descriptors parse unchanged). Binding contract:
  - Vertex attributes: `ATTR<location>` (`SemanticName = "ATTR"`, `SemanticIndex = location`);
    when `n_attrs == 0`, a vertex shader declaring non-`SV_*` inputs is refused via reflection
  - Uniform buffers: `cbuffer ... : register(b<slot>)` with slots **`0..13`** (`b0..b13`, D3D11
    limit; slots 14–15 return `Unsupported`; max 64 KiB; `D3DReflect` reports 16-byte aligned
    sizes; bound to both VS and PS)
  - Textures & samplers: `register(t<tex_slot>)` and `register(s<samp_slot>)` (bound to both VS
    and PS; compare samplers use `SamplerComparisonState` + `SampleCmp`); any `b` / `t` / `s`
    register used by VS or PS without a matching descriptor binding is refused (`InvalidArgument`)
  - Targets, strictness & matrix layout: compiled as `vs_4_0` / `ps_4_0` with
    `D3DCOMPILE_PACK_MATRIX_COLUMN_MAJOR | D3DCOMPILE_ENABLE_STRICTNESS` (legacy `sampler2D` /
    `tex2D` syntax is rejected). Under column-major packing, write `mul(M, v)` in HLSL to match
    `M * v` in GLSL and MSL; only `float4`, `float4x4`, and `float4[N]` share identical cbuffer
    layout with GLSL `std140` and MSL (other types such as `float; float2` or `float3x3` differ)
- **D3D11 differences vs Metal / GLES 3**:
  - `PointList` returns `Unsupported`; uniform buffers are capped at 64 KiB and slots `0..13`;
    fractional `polygon_offset_units` rounds to `INT` (and depth bias is disabled on `LineList`).
  - Under 4x MSAA (`MultisampleEnable = TRUE`), `LineList` uses quadrilateral line
    rasterization (~1.4 px wide) rather than 1 px multisampled lines.
  - For `mag = Linear` + `min = NearestMipmap*`, D3D11 and Metal switch between mag and min at
    LOD `0.0` (OpenGL ES switches at `0.5`), which only affects LOD in `(0, 0.5]`.
  - Synchronous `render_pass` and `read_*` currently wait for GPU completion with a yielding
    event-query poll (`Sleep(0)`).
- **4x MSAA depth resolve**: on feature level `10_1+` (when `d3dcompiler_47.dll` is available),
  4x MSAA color + depth targets resolve sample 0 into a single-sample depth texture via an internal
  fullscreen pass (`Texture2DMS<float>::Load`, `ps_4_1`, `SV_Depth`); on feature level `10_0` (or
  without `d3dcompiler_47.dll`), `render_target_depth_texture` refuses the 4x target.

## v0.6 additions (pre-compiled shaders & D3D11 cache / parallel batch)

- **Pre-compiled DXBC (D3D11)**: passing `//PION_DXBC_V1:<vs_b64>:<ps_b64>` as `hlsl_source`
  skips `D3DCompile`, validates `"DXBC"` magic and runs full `D3DReflect` descriptor validation
  directly on the decoded bytecode (works inside strict GPU sandboxes without disk shader caches).
- **Pre-compiled Metal AIR (Metal)**: passing `//PION_METALLIB_V1:<b64>` as `msl_source` validates
  `"MTLB"` magic and loads via `[MTLDevice newLibraryWithData:error:]`, reusing the per-device
  `MTLLibrary` cache.
- **D3D11 in-process DXBC cache & parallel batch compile**: text HLSL compilations are cached in a
  process-wide `SRWLOCK`-protected LRU cache (64 entries / 8 MiB), and `pion_gpu_pipelines_new`
  compiles distinct shaders concurrently across up to 8 Win32 worker threads.

## v0.7 additions (GLES3 host adoption)

- **`PION_GPU_HOST_GLES3`** (Linux / Android): adopts the calling thread's current `EGLContext`
  (`host_cmd` stays `NULL`) and draws into host `GL_TEXTURE_2D` textures without `glFinish`,
  `glReadPixels` or `eglMakeCurrent`. Each pass saves and restores the GL state it changes; the
  state the host must keep at its defaults, the queries that may not be active and the two
  restoration limits are listed under "GLES3" in `native/pion_gpu_host.h`.

## Platforms

| Target | Link config | Backend |
| --- | --- | --- |
| Linux | `libs = ["dl", "m", "pthread"]` | `dlopen("libEGL.so.1")` + `dlopen("libGLESv2.so.2")`, Mesa surfaceless EGL (else the default display); runtime packages only (`libegl1 libegl-mesa0 libgles2 libgl1-mesa-dri`; llvmpipe without a GPU) |
| Android | `libs = ["dl", "m"]` | `libEGL.so` + `libGLESv3.so` |
| macOS / iOS | `frameworks = ["Metal", "Foundation"]`, `-fobjc-arc` | `MTLCreateSystemDefaultDevice` |
| Windows | `libs = ["d3d11"]` | Direct3D 11 (`D3D11CreateDevice` hardware, fallback WARP, FL >= `10_0`); `d3dcompiler_47.dll` loaded from System32. `PointList` returns `Unsupported`; Uniform buffers capped at 64 KiB; fractional `polygon_offset_units` rounded to `INT` |
| Web (`wasm32`) | ES module `web/pion_gpu_webgl2.mjs` (`attachGpuBridge(rt, opts)`) | Offscreen WebGL2 (`OffscreenCanvas` / `<canvas>`, `"webgl2"` backend); shares one lazily created offscreen WebGL2 context per bridge (released on `bridge.dispose()`, never evicting host canvases); full GLES3 parity (47-bit handle table, top-left origin, 4x MSAA color + depth resolve, depth-only shadow targets + compare samplers, `Rgba16Float` / `Rgba32Float`, instancing, `PointList`, batched pipelines). Call `attachGpuBridge(rt)` before `rt.bindExports(...)` (or pass `opts.memory`); `opts.createContext` must return a dedicated context; wire-protocol changes in `src/gpu.pion` must be synced to `web/pion_gpu_webgl2.mjs`. `host_api_v1()` returns `0` |

## Tests

`native/pion_gpu_test.c` runs in Linux CI (llvmpipe, `-O2` / ASan+UBSan / TSan), macOS CI (Metal,
`-O2` / ASan+UBSan / TSan), and Windows CI (WARP, `-O2`, covering the default feature level,
`PION_GPU_D3D11_MAX_FL=10_0`, and `PION_GPU_D3D11_NO_COMPILER=1`), alongside
`native/pion_gpu_host_test_d3d11.c` on Windows (default FL, `PION_GPU_D3D11_MAX_FL=10_0`, and
`-DPION_GPU_HOST_ONLY`). `PION_GPU_TESTING`-only Windows environment knobs:
`PION_GPU_D3D11_FORCE_WARP=1` (skip hardware adapter), `PION_GPU_D3D11_NO_WARP=1` (forbid WARP
fallback so hardware runs cannot silently fall back), `PION_GPU_D3D11_MAX_FL=10_0` (cap feature
level at `10_0`), and `PION_GPU_D3D11_NO_COMPILER=1` (simulate missing `d3dcompiler_47.dll`).
`gpu_test.pion` runs in Linux and macOS CI (`pionc test` is not run in the Windows CI job). The
v0.2 / v0.3 / v0.4 tests cover depth targets with raw and compare sampling, 4x
MSAA depth resolve, polygon offset on coplanar quads, all six filters with generated mipmaps, HDR
readback, a four-instance `mat4` stream, point coordinates (or `Unsupported` on D3D11), a vertex
shader reading an `Rgba32Float` table, uniform partial updates and the 64 KiB D3D11 cap, and
batched pipeline creation.

`bench/pipelines_bench.c` (Metal, not in CI) times N distinct, realistically sized shaders built
one by one against one `pion_gpu_pipelines_new` batch, each on a cold shader cache (every source
salted per run), then again with the device's library cache warm. On an 18-core Apple M5 Pro
(macOS 27.3), 32 shaders, median of 3: one by one 9456 ms, batched 1148 ms (8.2x).
