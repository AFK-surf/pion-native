# gpu

Cross-platform offscreen 3D GPU access for Pion: one small, safe hardware abstraction over
**OpenGL ES 3.0** (Linux, Android) and **Metal** (macOS, iOS) for renderers, visualization and
image tools that need real GPU rasterization without a window. Windows reports `Unsupported`
for now (a Direct3D 11 backend is planned).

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
- **Coordinates (identical on both backends)**: framebuffer origin top-left; `read_rgba8` returns
  top-down `R, G, B, A` bytes; viewport and scissor are measured from the top-left; a render
  target sampled as a texture has v = 0 at its top row and an uploaded texture at its first data
  row; `front_face` is the clip-space winding (NDC y = +1 is the top). The GLES backend achieves
  this by negating `gl_Position.y` after the user's vertex `main` (and swapping the front face).
- **Shaders**: GLES uses `glsl_vertex` / `glsl_fragment` (`#version 300 es` first), binding
  uniform blocks by name to their slot (`glUniformBlockBinding`) and `sampler2D` uniforms to one
  texture unit per `texture_bindings` entry. Metal uses `msl_source` with the two entry points;
  vertex data is at `[[buffer(16)]]` (`[[stage_in]]` attributes at their locations), uniform
  buffers at `[[buffer(slot)]]`, textures and samplers at `[[texture(slot)]]` /
  `[[sampler(slot)]]`, bound to both stages. Blocks or samplers the GLSL compiler dropped as
  unused are skipped.
- **Formats**: `Rgba8Unorm`, `Rgba8UnormSrgb` (decoded when sampled, encoded when rendered),
  `Rg16Float` / `Rgba16Float` (IEEE half floats, little-endian; float render targets need
  `GL_EXT_color_buffer_float` or `GL_EXT_color_buffer_half_float` on GLES), `Rgba32Float`
  (sampled only). Depth formats are not color formats; a render target's depth buffer comes from
  `has_depth` (GLES `DEPTH24_STENCIL8`, Metal `Depth32Float`) or `RenderTargetDesc::depth_format`.
  `read_rgba8` reads `Rgba8Unorm` / `Rgba8UnormSrgb` targets, `read_rgba16f` `Rgba16Float` ones.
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
  the target (v = 0 at its top row, GLES stores `0.5 * z_ndc + 0.5`, Metal `z_ndc`); a 4x target
  resolves its depth into it after every pass (one sample per pixel). A sampler with `compare != None` is a hardware compare sampler (GLES
  `GL_COMPARE_REF_TO_TEXTURE` + `sampler2DShadow`, Metal `compareFunction` + `sample_compare`;
  `Linear` filters give 2x2 PCF); `compare = None` reads raw depth (mag `Nearest`, min `Nearest` or `NearestMipmapNearest`). Compare
  samplers accept depth textures only, and a pass may not sample its own target's depth.
- **Polygon offset**: `create_pipeline_with(desc, PipelineOptions)` with
  `polygon_offset_enabled` / `_factor` / `_units` (GLES `glPolygonOffset(factor, units)`, Metal
  `setDepthBias:units slopeScale:factor clamp:0`). `PipelineOptions::default()` changes nothing.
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
  `[[point_coord]]` is (0, 0) at the point's top-left on both backends (the GLES wrapper flips
  its y to match the top-left framebuffer convention).
- **`Rgba32Float`** sampled textures (16 bytes per texel, mag `Nearest` and min `Nearest` or `NearestMipmapNearest`, no mipmaps, never a
  render target), e.g. lookup tables read in the vertex shader: Metal binds every texture and
  sampler to the vertex stage as well as the fragment stage.

## Platforms

| Target | Link config | Backend |
| --- | --- | --- |
| Linux | `libs = ["dl", "m", "pthread"]` | `dlopen("libEGL.so.1")` + `dlopen("libGLESv2.so.2")`, Mesa surfaceless EGL (else the default display); runtime packages only (`libegl1 libegl-mesa0 libgles2 libgl1-mesa-dri`; llvmpipe without a GPU) |
| Android | `libs = ["dl", "m"]` | `libEGL.so` + `libGLESv3.so` |
| macOS / iOS | `frameworks = ["Metal", "Foundation"]`, `-fobjc-arc` | `MTLCreateSystemDefaultDevice` |
| Windows | — | `Unsupported` |

## Tests

`native/pion_gpu_test.c` (C suite: `-O2`, ASan + UBSan, TSan) and `gpu_test.pion` render real
frames (llvmpipe in Linux CI, Metal on macOS) and check them byte by byte, plus handle safety,
malformed descriptors and multi-threaded destroy / close races. The v0.2 tests cover depth
targets with raw and compare sampling, polygon offset on coplanar quads, all six filters with
generated mipmaps, HDR readback, a four-instance `mat4` stream, point coordinates and a vertex
shader reading an `Rgba32Float` table.

`bench/pipelines_bench.c` (Metal, not in CI) times N distinct, realistically sized shaders built
one by one against one `pion_gpu_pipelines_new` batch, each on a cold shader cache (every source
salted per run), then again with the device's library cache warm. On an 18-core Apple M5 Pro
(macOS 27.3), 32 shaders, median of 3: one by one 9456 ms, batched 1148 ms (8.2x).
