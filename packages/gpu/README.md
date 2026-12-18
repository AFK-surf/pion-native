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
  `GL_EXT_color_buffer_float` on GLES). Depth formats are not color formats; a render target's
  depth buffer comes from `has_depth` (GLES `DEPTH24_STENCIL8`, Metal `Depth32Float`).
  `read_rgba8` reads `Rgba8Unorm` / `Rgba8UnormSrgb` targets.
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

## Platforms

| Target | Link config | Backend |
| --- | --- | --- |
| Linux | `libs = ["dl", "m", "pthread"]` | `dlopen("libEGL.so.1")` + `dlopen("libGLESv2.so.2")`, Mesa surfaceless EGL (else the default display); runtime packages only (`libegl1 libegl-mesa0 libgles2 libgl1-mesa-dri`; llvmpipe without a GPU) |
| Android | `libs = ["dl", "m"]` | `libEGL.so` + `libGLESv3.so` |
| macOS / iOS | `frameworks = ["Metal", "Foundation"]`, `-fobjc-arc` | `MTLCreateSystemDefaultDevice` |
| Windows | — | `Unsupported` |

## Tests

`native/pion_gpu_test.c` (C suite: `-O2`, ASan + UBSan, TSan) and `gpu_test.pion` render real
frames (llvmpipe in Linux CI) and check them byte by byte, plus handle safety, malformed
descriptors and multi-threaded destroy / close races.
