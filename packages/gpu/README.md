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
  `read_rgba16f` `Rgba16Float` ones; `read_rgba8_into` / `read_rgba16f_into` (v0.9.3) read into a
  buffer of the caller, so that one serves every frame. On Direct3D 11, `BufferUsage::Uniform` buffers are capped at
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
  `glReadPixels` or `eglMakeCurrent`. By default each pass saves and restores the GL state it changes. The
  state the host must keep at its defaults, the queries that may not be active and the two
  restoration limits are listed under "GLES3" in `native/pion_gpu_host.h`.

### Submitting several passes on an adopted GLES3 context

A host that can reset its own GL state can avoid synchronous GL queries during submission.
Check `PION_GPU_HOST_API_HAS(api, gles3_batch_end)` before reading the two optional entries.
With an older table, keep using the ordinary calls.

1. Prepare targets, buffers, pipelines and samplers. Call `gles3_batch_begin(dev, &err)` with
   the adopted context current. Keep that context exclusively for the batch.
2. Check each `render_pass_host`, vertex or uniform `buffer_update` and `texture_wrap` as usual.
   Each wrapped name must be a live `GL_TEXTURE_2D` matching its descriptor. Wrapping trusts
   the name and issues no GL commands. Existing index buffers can be drawn. Updating one
   returns `PION_GPU_E_UNSUPPORTED` to keep the CPU copy used for bounds checks accurate.
3. Pair every successful begin with `gles3_batch_end(dev, &err)`, including on early exit.
   Check its result before using any output. It reports GL errors for the whole batch
   without waiting for completion. Rebind the state your renderer uses, including any cached
   bindings, before drawing again. See `native/pion_gpu_host.h` for the full contract.

## Pipeline jobs (v0.9, compiling off the render thread, host ABI)

`pion_gpu_pipelines_new` compiles inside the call, so a host that draws waits for the driver's
compiler. A pipeline job is the same batch with the compile on a thread of the host's choice:

```c
/* render thread */ int64_t job = api->pipeline_job_new(dev, descs, len, &err);
/* worker */        api->pipeline_job_run(job);          /* takes as long as the compile */
/* render thread */ n = api->pipeline_job_finish(dev, job, pipes, cap, &failed_index, &err);
/* any thread */    api->pipeline_job_drop(job);         /* no longer wanted; never waits */
```

The four functions are appended to the host table; test for them with
`PION_GPU_HOST_API_HAS(api, pipeline_job_new)`. They take adopted devices only. The contract is in
`native/pion_gpu_host.h`. The points a host gets wrong most easily:

- **Judge by the return value only.** After a success `err` can hold a note for the log.
- **`drop` and `device_close` do not wait for `run`.** What `run` uses must live until it returns:
  on GLES3 that is the worker's context and the display.
- **GLES3: wait before a normal exit.** See below.
- **GLES3: a job dropped after its `run` counts as a live one** (of 1024) until the device thread has
  freed what it compiled. It frees up to 8 pipelines per ordinary pass, successful
  `gles3_batch_end` or `finish`, and all remaining pipelines at close. Elsewhere
  `drop` frees it at once.

| | Metal | D3D11 | GLES3 |
| --- | --- | --- | --- |
| Thread of `run` | any | any | one with a current context of its own that shares with the adopted one, on the same `EGLDisplay`; the adopted one is refused |
| Jobs at the same time | yes | yes | one per context; some drivers serialize the compiles of a share group |
| Within a batch | parallel | parallel (up to 8 threads) | in order |
| A dropped `run` stops after | the library or pipeline being built | the pipelines being built | the shader or link the driver is in |
| Warm-up draw in `run` | no | no | yes |
| Leaving the process during `run` | allowed | allowed | end the jobs and wait first |

**Metal's library cache** is shared by jobs and `pion_gpu_pipelines_new` under a lock of its own
that is not held during a compile. When k calls that overlap in time bring the same uncached
source, it is compiled at most k times, once per call; later calls find it in the cache.

**Warm-up.** Drivers may leave a good part of the work to the first draw with a program, which
would bring the stall back to the render thread. On GLES3 `run` therefore draws once with every
program, into a 1x1 target of the worker's context, and waits there until the draws are done. An
active query that would count them keeps them from being made. A draw that is left out or fails
leaves the pipeline good and its reason in the note of `finish`. One shader of 100 statements,
medians of 5, in milliseconds:

| | compile | first draw | second draw |
| --- | --- | --- | --- |
| llvmpipe (Mesa 25.0.7), `pipelines_new` | 22 | 3459 | 0.09 |
| llvmpipe, job | 3450, on the worker | 11 | 0.11 |
| Metal (Apple M5 Pro), `pipelines_new` | 301 | 1.03 | 0.87 |
| Metal, job | 225, on the worker | 1.04 | 0.86 |

WARP (D3D11's software renderer), 16 statements: 5.6 to compile, 0.70 and 0.16 to draw.

The 34 pipelines of a real 3D scene, as a downstream app measured them through
`pion_gpu_pipelines_new` (cold, medians of 3, 1x and 4x MSAA), in milliseconds:

| | one batch | one by one | first draw of the scene |
| --- | --- | --- | --- |
| Metal (Apple M5 Pro) | 806 / 788 | 5072 / 5064 | about 15 |
| llvmpipe | 230 / 187 | 186 / 175 | 2451 / 2637 |

On Metal the compile is the cost and a batch is worth it: a job keeps compiling its batch in
parallel, which a test holds it to. Next to nothing is left for the first draw, so there is no
warm-up. On D3D11 only a context can draw, and the one there is belongs to the render thread, so
`run` cannot do it. **The llvmpipe figures of the single shader are an extreme**: a software
renderer, and a shader made of nothing but trigonometric functions, which its code generator is
very slow at. They show where the time goes, not what a real device takes.

**Exit on GLES3.** Mesa releases itself in an exit handler; a compile still running then crashes
the process. Child processes that left by `exit` during `run` (Mesa 25.0.7, llvmpipe, 40 for each
case, 80 where the host waited):

| At exit | 34 small pipelines | one shader of 2000 statements |
| --- | --- | --- |
| nothing | 23 of 40 crashed | 10 of 40 |
| nothing, 100 ms of other exit handlers | 40 of 40 | 40 of 40 |
| device closed, then waited for `run` | 0 of 80 | 0 of 80 |

Closing the device without waiting crashes as well. So the host closes the device (or drops the
jobs) first and then waits, without a time limit. The wait depends on the one shader the driver is
working on, not on the size of the batch: 7 ms (median, at most 34 ms) for the small pipelines,
0.8 to 1.0 s (at most 1.56 s) for the shader of 2000 statements, which is the extreme described
above. On Metal 40 child processes called `exit` with the compile inside the driver and none ended
abnormally; every CI run repeats it there and on WARP.

## Not waiting on the web (v0.10)

In a page the calling thread is the one that answers the user, and a first question about a program
that still compiles stops it until the driver is through. Three calls let a caller go on instead:

```pion
let pipes = dev.begin_pipelines_with(items)?   // every compile and link is sent, nothing is asked
// in each later frame, until all are ready:
dev.pipeline_ready(pipes[i])?                  // Ok(false): still compiling. Err: does not compile
// after the first draw, before the read back:
dev.is_idle()?                                 // Ok(false): the GPU still draws
```

- On WebGL2 `pipeline_ready` asks `COMPLETION_STATUS_KHR` (`KHR_parallel_shader_compile`) and reads
  the results only once it is true. Without the extension the first ask answers `Ok(false)` and the
  second one waits: everything was sent before, so it is one wait, not one per pipeline.
- `create_pipelines_with` also sends the whole batch before it asks about the first pipeline.
- Drawing with a pipeline that still compiles is right, but waits for it. A pipeline that does not
  compile gives its error from `pipeline_ready` and from every draw; destroy it as any other.
- Destroying a pipeline or closing the device while it compiles leaves nothing behind.
- The native backends compile inside the call, as before: `pipeline_ready` and `is_idle` are
  `Ok(true)`. A native render thread uses the pipeline jobs above.

**When WebGL2 reports a GL error.** `getError` waits for the GPU process, so the web bridge no longer
asks it after every upload, target and pass, but where it waits anyway: the next read back, or the
`is_idle` that finds the GPU through. An out-of-memory of an upload is therefore the error of that
later call. Everything the bridge checks itself is still refused at once.

- The error is told once, to the device whose calls it came from, though devices share one context;
  its message names every kind of call sent since the last answer, the one that failed among them.
- After an out-of-memory nobody can say which upload it was, so everything the device made since the
  last answer (buffers, textures, targets) counts as not made: each pass that uses one is
  `OutOfMemory`, instead of drawing it black. Objects from before, and those made again, are fine.
- A caller that draws and neither reads back nor asks `is_idle` never learns of an error. Ask
  `is_idle` in such a loop.
- Two devices that send by turns wait at each change of turn, as every call did before v0.10. Asking
  `is_idle` is no turn: it answers for the device's own commands, whatever the others send.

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

`native/pion_gpu_job_test.h` holds the pipeline job tests that all three host tests run: `finish`
against `drop`, `finish` twice, forged and outdated handles, a device closed or lost during `run`,
passes and uploads during a compile, a batch handed to the driver all at once (Metal, D3D11), jobs
dropped faster than anything is drawn, exit during `run`, and what a first draw takes. A watchdog
(150 s) prints the step a stuck test is in and the stacks of all threads. Its knobs:
`PION_GPU_JOB_WATCHDOG` (seconds), `PION_GPU_JOB_EXIT_RUNS` (child processes per case),
`PION_GPU_JOB_EXIT_HEAVY` and `PION_GPU_JOB_FIRST_DRAW` (statements in the shader), and
`PION_GPU_JOB_MEASURE` (statements; times the render thread's calls during a compile).

`bench/pipelines_bench.c` (Metal, not in CI) times N distinct, realistically sized shaders built
one by one against one `pion_gpu_pipelines_new` batch, each on a cold shader cache (every source
salted per run), then again with the device's library cache warm. On an 18-core Apple M5 Pro
(macOS 27.3), 32 shaders, median of 3: one by one 9456 ms, batched 1148 ms (8.2x).
