/* Native host-embedder ABI for `packages/gpu`: adopt a host-owned GPU device, wrap host
 * textures as sampling inputs or render targets, and encode render passes into the host's own
 * command stream without committing or waiting for the GPU.
 *
 * Host renderers that do not want a link-time dependency on `packages/gpu` can receive the
 * `pion_gpu_host_api` function table at run time from Pion (`gpu::host_api_v1()`) or directly
 * via `pion_gpu_host_api_v1()`.
 *
 * ============================================================================================
 * Binary ABI for `pion_gpu_pipeline_new` and `pion_gpu_render_pass_host`
 * ============================================================================================
 *
 * All integers are little-endian two's-complement (`i32` = 4 bytes, `i64` = 8 bytes), floats
 * are IEEE 754 binary32 little-endian (`f32` = 4 bytes), booleans are `i32` (0 or 1), and
 * strings (`str`) are `i32 len` (0..max) followed by `len` UTF-8 bytes with no embedded NUL
 * (not NUL-terminated on the wire).
 *
 * 1. Serialized PipelineDesc (`pion_gpu_pipeline_new`):
 *    v0.1 body (required):
 *      str  glsl_vertex         (<= 16 MiB)
 *      str  glsl_fragment       (<= 16 MiB)
 *      str  msl_source          (<= 16 MiB)
 *      str  msl_vertex_entry    (<= 255 B)
 *      str  msl_fragment_entry  (<= 255 B)
 *      i32  n_uniform_blocks    (0..16)
 *        repeat n_uniform_blocks:
 *          i32  slot            (0..15, unique)
 *          str  name            (GLSL uniform block identifier, <= 255 B, unique)
 *      i32  n_texture_bindings  (0..16)
 *        repeat n_texture_bindings:
 *          i32  tex_slot        (0..15)
 *          i32  samp_slot       (0..15; (tex_slot, samp_slot) pair unique)
 *          str  name            (GLSL sampler uniform identifier, <= 255 B, unique)
 *      i32  stride              (stream 0 stride: multiple of 4 in 4..2048 when n_attrs > 0)
 *      i32  n_attrs             (0..16)
 *        repeat n_attrs:
 *          i32  location        (0..15, unique)
 *          i32  format          (PION_GPU_VF_*)
 *          i32  offset          (multiple of 4, offset + sizeof(format) <= stream stride)
 *      i32  color_format        (PION_GPU_FMT_*: color target format, BGRA8_UNORM, or depth
 *                                format for a depth-only pipeline)
 *      i32  has_depth           (0 or 1)
 *      i32  sample_count        (1 or 4)
 *      i32  topology            (PION_GPU_TOPO_*)
 *      i32  cull_mode           (PION_GPU_CULL_*)
 *      i32  front_face          (PION_GPU_FRONT_*)
 *      i32  depth_test          (0 or 1)
 *      i32  depth_write         (0 or 1)
 *      i32  depth_compare       (PION_GPU_CMP_*; != NONE when depth_test == 1)
 *      i32  blend_enabled       (0 or 1)
 *      i32  src_rgb             (PION_GPU_BLEND_*)
 *      i32  dst_rgb             (PION_GPU_BLEND_*)
 *      i32  op_rgb              (PION_GPU_OP_*)
 *      i32  src_alpha           (PION_GPU_BLEND_*)
 *      i32  dst_alpha           (PION_GPU_BLEND_*)
 *      i32  op_alpha            (PION_GPU_OP_*)
 *
 *    v0.2 trailing extension (optional; omit for 1 per-vertex stream with no polygon offset):
 *      i32  polygon_offset      (0 or 1)
 *      f32  offset_factor       (finite)
 *      f32  offset_units        (finite)
 *      i32  n_streams           (1..PION_GPU_MAX_VERTEX_BUFFERS = 8)
 *        repeat n_streams:
 *          i32  stream_stride   (stream 0 must equal `stride` above)
 *          i32  stream_step     (PION_GPU_STEP_VERTEX = 0 | PION_GPU_STEP_INSTANCE = 1)
 *        repeat n_attrs:
 *          i32  attr_stream     (0..n_streams - 1)
 *
 * 2. Serialized pipeline batch (`pion_gpu_pipelines_new`):
 *      i32  count               (0..PION_GPU_MAX_BATCH_PIPELINES = 256)
 *      repeat count:
 *        i32  desc_len          (1..PION_GPU_MAX_DESC_BYTES)
 *        byte desc[desc_len]    (one serialized PipelineDesc as in section 1)
 *    Total frame length <= PION_GPU_MAX_BATCH_BYTES (256 MiB).
 *
 * 3. Serialized RenderPass (`pion_gpu_render_pass` / `pion_gpu_render_pass_host`):
 *    Header:
 *      i32  has_clear_color     (0 or 1)
 *      f32  clear_color[4]      (R, G, B, A; all finite)
 *      i32  has_clear_depth     (0 or 1)
 *      f32  clear_depth         (finite, 0.0..1.0)
 *      i32  viewport_x          (>= 0)
 *      i32  viewport_y          (>= 0)
 *      i32  viewport_w          (> 0, viewport_x + viewport_w <= target width)
 *      i32  viewport_h          (> 0, viewport_y + viewport_h <= target height)
 *      i32  n_draws             (0..PION_GPU_MAX_DRAWS = 65536)
 *
 *    v0.1 draw records (repeat n_draws):
 *      i64  pipeline            (live Pipeline handle)
 *      i64  vertex_buffer       (live Vertex Buffer handle for stream 0)
 *      i64  index_buffer        (0 for non-indexed, or live Index16 / Index32 Buffer handle)
 *      i32  index_is_u32        (0 or 1; must match index_buffer usage when index_buffer != 0)
 *      i32  count               (>= 0; indices when indexed, else vertices)
 *      i32  first               (>= 0; first index or first vertex)
 *      i32  n_uniforms          (0..16)
 *        repeat n_uniforms:
 *          i32  slot            (0..15, unique per draw)
 *          i64  buffer          (live Uniform Buffer handle, size >= shader block size)
 *      i32  n_textures          (0..16)
 *        repeat n_textures:
 *          i32  tex_slot        (0..15, unique per draw)
 *          i32  samp_slot       (0..15)
 *          i64  texture         (live Texture handle; must not alias the target's attachments)
 *          i64  sampler         (live Sampler handle)
 *      i32  has_scissor         (0 or 1)
 *      i32  scissor_x
 *      i32  scissor_y
 *      i32  scissor_w           (>= 0 when has_scissor == 1)
 *      i32  scissor_h           (>= 0 when has_scissor == 1)
 *
 *    v0.2 trailing extension (optional; only when n_draws > 0):
 *      repeat n_draws:
 *        i32  instance_count    (0..PION_GPU_MAX_INSTANCES = 16777216; 0 skips the draw)
 *        i32  n_vertex_buffers  (1..PION_GPU_MAX_VERTEX_BUFFERS = 8; must equal pipeline's n_streams)
 *        repeat (n_vertex_buffers - 1):
 *          i64  extra_vb        (live Vertex Buffer handle for stream 1..n_vertex_buffers-1)
 */
#ifndef PION_GPU_HOST_H
#define PION_GPU_HOST_H

#include "pion_gpu.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PION_GPU_HOST_METAL 1
#define PION_GPU_HOST_D3D11 2
#define PION_GPU_HOST_GLES3 3

/* Forward-compatible struct and function-table versioning (fail-closed):
 * - New fields are only ever appended at the end of a struct or function table
 *   (`pion_gpu_host_api`); existing fields are never reordered or resized.
 * - Zero-initialization of any future trailing field must preserve v1 behavior.
 * - Callers set `struct_size = sizeof(*s)` (bounded by `PION_GPU_HOST_MAX_STRUCT_SIZE` = 4096).
 * - Input structs: `struct_size` must be in `[PION_GPU_HOST_*_V1_SIZE, PION_GPU_HOST_MAX_STRUCT_SIZE]`.
 *   Any trailing bytes past what this library version knows must be all zero, otherwise the call
 *   fails with `PION_GPU_E_UNSUPPORTED` (never silently ignoring unknown non-zero options).
 * - Output structs (`pion_gpu_host_caps`): the bridge writes the fields it knows and zeroes any
 *   trailing bytes in `[sizeof(*out), out->struct_size)`.
 * - Callers MUST zero-fill the entire struct with `memset(&s, 0, sizeof s)` before setting
 *   fields (`= {0}` does not guarantee zeroed padding bytes in C) so padding bytes are never
 *   left non-zero and rejected as unknown trailing data.
 * - Future extensions MUST fill any alignment gaps with explicit `reserved` fields rather than
 *   leaving implicit compiler padding.
 * - NEVER change the three `*_V1_SIZE` constants below when appending future fields: they are
 *   defined from the last v1 field's offset + size so they stay constant across extensions. */
#define PION_GPU_HOST_MAX_STRUCT_SIZE 4096u

typedef struct pion_gpu_host_device {
  uint32_t struct_size; /* >= PION_GPU_HOST_DEVICE_V1_SIZE */
  uint32_t backend;     /* PION_GPU_HOST_METAL | PION_GPU_HOST_D3D11 | PION_GPU_HOST_GLES3 */
  void *device;         /* Metal: id<MTLDevice> | D3D11: ID3D11Device* | GLES3: EGLDisplay or NULL */
  void *context;        /* Metal: NULL | D3D11: immediate ID3D11DeviceContext* | GLES3: current EGLContext (non-NULL) */
} pion_gpu_host_device;
#define PION_GPU_HOST_DEVICE_V1_SIZE \
  ((uint32_t)(offsetof(pion_gpu_host_device, context) + sizeof(((pion_gpu_host_device *)0)->context)))

typedef struct pion_gpu_host_texture {
  uint32_t struct_size; /* >= PION_GPU_HOST_TEXTURE_V1_SIZE */
  void *texture;        /* Metal: id<MTLTexture> | D3D11: ID3D11Texture2D* | GLES3: (void *)(uintptr_t)gl_tex_id (non-zero GLuint) */
  int w, h, fmt, levels;
} pion_gpu_host_texture;
#define PION_GPU_HOST_TEXTURE_V1_SIZE \
  ((uint32_t)(offsetof(pion_gpu_host_texture, levels) + sizeof(((pion_gpu_host_texture *)0)->levels)))

typedef struct pion_gpu_host_caps {
  uint32_t struct_size;    /* caller sets >= PION_GPU_HOST_CAPS_V1_SIZE */
  int max_texture_dim;     /* largest texture / render target dimension */
  int msaa_4x;             /* 1 if 4x multisampled targets are supported */
  int float_targets;       /* 1 if RG16F / RGBA16F render targets are supported */
  int float_msaa;          /* 1 if 4x multisampled float targets are supported */
  int depth_resolve_4x;    /* 1 if 4x targets expose a resolved depth texture */
  int bgra8_targets;       /* 1 if BGRA8_UNORM wrapped targets / pipelines are supported */
} pion_gpu_host_caps;
#define PION_GPU_HOST_CAPS_V1_SIZE                                       \
  ((uint32_t)(offsetof(pion_gpu_host_caps, bgra8_targets) +              \
              sizeof(((pion_gpu_host_caps *)0)->bgra8_targets)))

#if !defined(__cplusplus) && defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(offsetof(pion_gpu_host_device, struct_size) == 0 &&
                   offsetof(pion_gpu_host_device, backend) == 4 &&
                   offsetof(pion_gpu_host_device, device) == 8 &&
                   offsetof(pion_gpu_host_device, context) == 8 + sizeof(void *),
               "pion_gpu_host_device v1 field offsets must never change");
_Static_assert(offsetof(pion_gpu_host_texture, struct_size) == 0 &&
                   offsetof(pion_gpu_host_texture, texture) == sizeof(void *) &&
                   offsetof(pion_gpu_host_texture, w) == 2 * sizeof(void *) &&
                   offsetof(pion_gpu_host_texture, h) == 2 * sizeof(void *) + 4 &&
                   offsetof(pion_gpu_host_texture, fmt) == 2 * sizeof(void *) + 8 &&
                   offsetof(pion_gpu_host_texture, levels) == 2 * sizeof(void *) + 12,
               "pion_gpu_host_texture v1 field offsets must never change");
_Static_assert(offsetof(pion_gpu_host_caps, struct_size) == 0 &&
                   offsetof(pion_gpu_host_caps, max_texture_dim) == 4 &&
                   offsetof(pion_gpu_host_caps, msaa_4x) == 8 &&
                   offsetof(pion_gpu_host_caps, float_targets) == 12 &&
                   offsetof(pion_gpu_host_caps, float_msaa) == 16 &&
                   offsetof(pion_gpu_host_caps, depth_resolve_4x) == 20 &&
                   offsetof(pion_gpu_host_caps, bgra8_targets) == 24,
               "pion_gpu_host_caps v1 field offsets must never change");
#endif

/* Adopts a host-owned GPU device. The bridge retains a reference to the host device until
 * `pion_gpu_device_close`, which releases all bridge-created objects and its reference without
 * destroying the host's device. On Metal, an adopted device creates no command queue and never
 * calls `commit` or waits for the GPU. */
int64_t pion_gpu_device_adopt(const pion_gpu_host_device *host, char **err);

/* Queries the capabilities of a live device (adopted or self-created) so the host can decide
 * feature fallbacks without probing. Caller sets `out->struct_size >= PION_GPU_HOST_CAPS_V1_SIZE`. */
int pion_gpu_device_caps(int64_t dev, pion_gpu_host_caps *out, char **err);

/* Wraps a borrowed host 2D texture as a render target's color attachment (or resolve target
 * when `samples == 4`). Depth (`depth_fmt`, or `PION_GPU_FMT_NONE`) and multisample attachments
 * are allocated and owned by the target. Validates that the host texture belongs to `dev` and
 * matches `w`, `h`, `fmt`, `levels`, single-sample 2D type, and render-target usage.
 *
 * Internal attachment retention (enforced):
 * - Bridge-allocated internal attachments (the 4x MSAA color buffer and any depth buffer) are
 *   NOT preserved across passes: every pass into a wrapped target with `samples == 4` must set
 *   `has_clear_color = 1`, and every pass into a wrapped target with depth must set
 *   `has_clear_depth = 1`; otherwise `pion_gpu_render_pass_host` fails with
 *   `PION_GPU_E_INVALID_ARGUMENT` before encoding anything.
 * - A single-sample color-only wrapped target has no internal attachments and may omit
 *   `clear_color` to draw over the host texture's existing contents.
 * - Pass outputs remain sampleable through `pion_gpu_rt_texture` / `pion_gpu_rt_depth_texture`
 *   until the next pass. Self-created targets (`pion_gpu_rt_new_ex`) keep their normal
 *   preserve-when-not-cleared semantics.
 *
 * Internal GPU memory allocated by the target on Metal (for host memory budgeting):
 *   - MSAA color (`samples == 4`): `w * h * 4 * bpp(fmt)` bytes (`bpp` = 4 for Rgba8Unorm,
 *     Rgba8UnormSrgb, Bgra8Unorm, Rg16Float; 8 for Rgba16Float).
 *   - Depth (`depth_fmt != PION_GPU_FMT_NONE`): `w * h * samples * 4` bytes (Depth32Float).
 *   - Resolved depth (`depth_fmt != PION_GPU_FMT_NONE && samples == 4`, Apple3+ / Mac2 GPUs):
 *     `w * h * 4` bytes (Depth32Float). */
int64_t pion_gpu_rt_wrap(int64_t dev, const pion_gpu_host_texture *color, int depth_fmt, int samples,
                         char **err);

/* Wraps a borrowed host 2D texture as a sampleable texture handle. Validates that the host
 * texture belongs to `dev` and matches `w`, `h`, `fmt`, `levels`, single-sample 2D type, and
 * shader-read usage. */
int64_t pion_gpu_texture_wrap(int64_t dev, const pion_gpu_host_texture *tex, char **err);

/* Encodes a validated render pass into the host's command stream without committing or waiting.
 * A refused or OOM pass encodes nothing into `host_cmd`.
 *
 * Metal: `host_cmd` must be an open `id<MTLCommandBuffer>` belonging to the adopted device,
 * created with retained references (`retainedReferences == YES`; unretained command buffers are
 * refused with `PION_GPU_E_INVALID_ARGUMENT`), and with no command encoder currently active on
 * it. This call encodes one render command encoder, ends it, and never commits or waits.
 *
 * Lifetime & cost notes:
 * - If the host discards (does not commit) an encoded `host_cmd`, the target's contents are
 *   undefined and the next pass must clear explicitly. Sampling a self-created target on an
 *   adopted device before its first encoded pass reads undefined contents.
 * - Buffer renaming: after a buffer is bound in `pion_gpu_render_pass_host`, the next
 *   `pion_gpu_buffer_update` allocates a new `MTLBuffer` and copies the entire buffer (even for
 *   a small partial update). Split small per-frame data into smaller buffers rather than
 *   updating a few bytes of a multi-megabyte buffer each frame.
 * - `-DPION_GPU_HOST_ONLY` applies only when the host compiles these C/ObjC sources directly
 *   with that macro; packages built through `pionc` do not receive that define and still link
 *   self-created device/queue/commit symbols.
 *
 * D3D11: `host_cmd` is an `ID3D11DeviceContext*` of the adopted device. This version accepts only
 * the immediate context registered at adoption (compared by `IUnknown` identity); any other
 * context fails with `PION_GPU_E_INVALID_ARGUMENT` without being touched. Calls that touch the
 * immediate context (`pion_gpu_buffer_update` and `pion_gpu_render_pass_host`) must run on the
 * thread that owns the immediate context (unlike Metal, where `pion_gpu_buffer_update` is
 * thread-safe); all other calls touch only `ID3D11Device` and may run on any thread (the host
 * device must not be created with `D3D11_CREATE_DEVICE_SINGLETHREADED`). `pion_gpu_buffer_update`
 * is unaffected by host predication and leaves the host context's predication unchanged on return.
 * A pass refused by validation never touches `host_cmd`. An accepted pass records its draws and
 * resolves on `host_cmd` and returns with the context's pipeline state exactly as it was before
 * the call (saved and restored with `SwapDeviceContextState`; requires `ID3D11Device1` /
 * `ID3D11DeviceContext1`, otherwise `pion_gpu_device_adopt` returns `PION_GPU_E_UNSUPPORTED`).
 * Queries the host has begun are not ended and include this pass's work. The bridge never calls
 * `Flush`, `Present`, `Begin`/`End`, or `AcquireSync`/`ReleaseSync`; textures with
 * `D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX` must be acquired by the host across the call.
 * `texture_wrap` / `rt_wrap` validate `ID3D11Texture2D` identity, owning device, `ArraySize == 1`,
 * single-sample, dimensions, mip levels, non-typeless format (`RGBA8_UNORM`, `RGBA8_UNORM_SRGB`,
 * `BGRA8_UNORM`, `RG16_FLOAT`, `RGBA16_FLOAT`, and `RGBA32_FLOAT` for `texture_wrap`),
 * allowlisted `MiscFlags` (cube / tiled refused), bind flags, and `CheckFormatSupport`. Aliasing
 * is detected by `IUnknown` identity on `ID3D11Texture2D` (two separate openings of a shared
 * handle on the same device cannot be detected as aliases). `texture_new(mipmaps = 1)`,
 * `generate_mipmaps`, `read_*`, and non-host `render_pass` return `PION_GPU_E_UNSUPPORTED`.
 * Under `-DPION_GPU_HOST_ONLY`, self-created device paths and `D3D11CreateDevice` references are
 * compiled out.
 *
 * GLES3: `host->device` is the host `EGLDisplay` (or `NULL` to skip the display identity check),
 * and `host->context` must be the calling thread's current `EGLContext` (non-NULL). Adoption
 * requires `eglGetCurrentContext` (and `eglGetCurrentDisplay` when `host->device != NULL`),
 * returning `PION_GPU_E_UNSUPPORTED` if unavailable, refuses mismatched contexts or displays
 * without calling `eglMakeCurrent`, and validates `GL_VERSION` starts with `"OpenGL ES 3"`.
 * `host_cmd` must be `NULL` (any non-NULL value fails with `PION_GPU_E_INVALID_ARGUMENT`).
 * `pion_gpu_*_destroy` and `pion_gpu_device_close` must be called while the adopted `EGLContext`
 * is current on the calling thread; calling `pion_gpu_*_destroy` on a different context leaves
 * the handle live (does not retire the slot) so the caller can switch back and retry without
 * leaking bridge-owned GL objects, whereas `pion_gpu_device_close` on the wrong context cannot
 * delete remaining GL objects. Callers should invoke adopted entry points without pending GL
 * errors (outside a GLES3 batch the bridge drains prior errors on entry).
 *
 * The bridge verifies the adopted context on entry (`PION_GPU_E_DEVICE_LOST` on mismatch).
 * By default it restores the GL state it changes on success and failure, subject to the extension
 * limits below. Passes set standard ES 3.0 rasterization and per-fragment state affecting
 * draws to known values, including line width 1 and fixed-index restart off. They also
 * disable the sample mask on ES 3.1+. With ES 3.2 or EXT/OES_draw_buffers_indexed, only
 * draw buffer zero's blend and color mask change. Adoption returns `PION_GPU_E_UNSUPPORTED`
 * if the corresponding indexed setters are missing. Target setup leaves the program bound.
 * `pipeline_new` and `render_pass_host` return `PION_GPU_E_INVALID_ARGUMENT` if the current
 * program is pending deletion or failed to relink, or transform feedback is active and unpaused.
 *
 * No bound object may have been deleted in another shared context. During `render_pass_host`,
 * the host must have no active GL_ANY_SAMPLES_PASSED, GL_ANY_SAMPLES_PASSED_CONSERVATIVE
 * or GL_PRIMITIVES_GENERATED query because bridge draws would count toward its result.
 * GL_TIME_ELAPSED_EXT may remain active and includes the time spent in the pass.
 * Where supported, disable GL_SAMPLE_SHADING and leave GL_PRIMITIVE_BOUNDING_BOX and
 * extension state at defaults, including EXT_clip_control, EXT_depth_clamp,
 * EXT_sRGB_write_control and EXT_clip_cull_distance. Two restoration limits apply:
 * glPolygonOffset resets the EXT_polygon_offset_clamp clamp to zero. With OES/NV_viewport_array,
 * glViewport, glScissor, glDepthRangef and glEnable/glDisable(GL_SCISSOR_TEST) may overwrite
 * all indices. The bridge saves only index zero, so the host must not rely on preservation of
 * other indices. GL_FRAGMENT_SHADER_DERIVATIVE_HINT is neither set nor restored: the host's
 * value applies to bridge draws.
 *
 * `rt_wrap` never clears or deletes the borrowed color texture. `texture_wrap` never deletes
 * the borrowed texture. The bridge compares `GLuint` names to prevent self-sampling through
 * different wrappers. Adopted passes never call `glFinish` or `glReadPixels`, and `device_close` never
 * destroys the host context or surface. `BGRA8_UNORM` targets/textures,
 * `texture_new(mipmaps = 1)`, `generate_mipmaps`, `read_*`, and synchronous `render_pass` return
 * `PION_GPU_E_UNSUPPORTED`. Under `-DPION_GPU_HOST_ONLY`, self-created EGL context/display paths,
 * `eglMakeCurrent`, `glFinish`, and `glReadPixels` are compiled out. */
int pion_gpu_render_pass_host(int64_t dev, int64_t rt, const void *pass, int64_t len, void *host_cmd,
                              char **err);

/* Optional on adopted GLES3 only (otherwise PION_GPU_E_UNSUPPORTED). Check
 * PION_GPU_HOST_API_HAS(api, gles3_batch_end) before using either table entry.
 * The host gives the bridge exclusive use of the current context until end.
 * Keep the same device and context current, issue no other GL commands (even
 * through another adoption), and meet all the pass preconditions above for the
 * whole batch. Begin checks the program and transform feedback once. Batches
 * cannot nest. A nested begin or unmatched end returns PION_GPU_E_INVALID_ARGUMENT.
 *
 * Prepare resources first. In a batch use render_pass_host, buffer_update on
 * vertex and uniform buffers, texture_wrap and destroy. An index buffer may be
 * drawn but not updated (see pion_gpu.h). Resource creation, rt_wrap and job
 * finish return PION_GPU_E_UNSUPPORTED. A refused finish leaves its job live.
 * The host guarantees that each wrapped name is a live, shared GL_TEXTURE_2D
 * matching the descriptor and keeps it alive through use. The bridge checks
 * the descriptor, GLuint range and feedback aliases but does no GL validation
 * of the name. No pass or update saves or restores host state in this mode.
 *
 * Check every return value. Handle, argument, allocation and current-context
 * failures are immediate. GL errors are deferred. After each successful begin,
 * call and check end even on early exit, before using results or closing the
 * device. A context mismatch leaves the batch open for retry on the right
 * context. Otherwise end closes it even on GL failure, reporting DEVICE_LOST,
 * OUT_OF_MEMORY or IO (in that order of precedence). No rollback or completion
 * wait is implied. Treat all batch outputs as unreliable on failure.
 *
 * End unbinds both framebuffers, the array buffer and the uniform buffer,
 * 2D texture and sampler slots used in the batch. Before resuming rebind the
 * target, viewport, scissor, program, VAO, array/copy-write and uniform buffers
 * (including indexed bindings), active texture unit, 2D textures and samplers
 * as needed. Reestablish raster, depth, stencil, sample, blend and color mask
 * state and clear values used by the host. Invalidate any matching state cache. */
int pion_gpu_gles3_batch_begin(int64_t dev, char **err);
int pion_gpu_gles3_batch_end(int64_t dev, char **err);

/* ---- Pipeline jobs ----
 *
 * `pion_gpu_pipelines_new` compiles inside the call, holding the device lock, so the thread that
 * draws waits for the driver's compiler. A job is the same batch (same descriptors, same all or
 * nothing) with the compile moved to a thread the host chooses. Adopted devices only.
 *
 *   job = pion_gpu_pipeline_job_new(dev, descs, len, &err);   any thread; short
 *   pion_gpu_pipeline_job_run(job);                           a worker; as long as the compile
 *   n = pion_gpu_pipeline_job_finish(dev, job, out, ...);     the device thread; short
 *   pion_gpu_pipeline_job_drop(job);                          any thread; short, never waits
 *
 * The bridge starts no thread of its own for a job and calls nothing back: the host runs `run`
 * and learns that it is over from its return.
 *
 * `new` parses, checks and copies the descriptors, so `descs` may be freed when it returns. It
 * returns the job handle (> 0) or a status, with `pipeline <index>: ` before the message when one
 * descriptor is at fault. An empty batch is `PION_GPU_E_INVALID_ARGUMENT`, a self-created device
 * `PION_GPU_E_UNSUPPORTED`, more than `PION_GPU_MAX_PIPELINE_JOBS` live jobs
 * `PION_GPU_E_OUT_OF_MEMORY`.
 *
 * `run` compiles, once per job, and returns the batch's status. While it runs, every other call on
 * the device proceeds as if the job did not exist: it holds no lock and no pin of the device. A
 * second `run` is `PION_GPU_E_INVALID_ARGUMENT`. `PION_GPU_E_INVALID_HANDLE` means the job does
 * not exist, or was dropped (or its device closed) before `run` returned.
 *
 * `finish` ends a job that has run. On success it returns the number of pipelines and writes their
 * handles (ordinary ones, freed with `pion_gpu_pipeline_destroy`) to `out`, which needs `cap` >=
 * that number. When the compile failed it returns that status and message, `failed_index` as
 * `pion_gpu_pipelines_new` gives it. Only the return value tells success from failure: after a
 * success `*err` may be set as well, to a note worth logging about work that was left out (today a
 * GLES3 warm-up draw, below); the pipelines are good, and the note is freed like any message.
 * Either way the job is gone afterwards, and a second `finish` is `PION_GPU_E_INVALID_HANDLE`.
 * These refusals leave the job as it was, to be finished later: `run` has not returned or `out` is
 * too small (`PION_GPU_E_INVALID_ARGUMENT`), and on GLES3 the host's context is not current
 * (`PION_GPU_E_DEVICE_LOST`) or a GLES3 batch is open (`PION_GPU_E_UNSUPPORTED`).
 * A host that gives up after any error may simply `drop`: that does
 * nothing when the job is gone already.
 *
 * `drop` ends a job in any state, the handle is dead when it returns, and it never waits. A job
 * that is being run is not interrupted inside the driver: the running thread stops after the step
 * the driver is in (one shader, one link, one pipeline), frees everything and returns. What a job
 * that had run already compiled is freed by `drop` itself on Metal and D3D11. On GLES3 only the
 * device thread can free it: each `finish` and `pion_gpu_render_pass_host` (once at successful
 * `gles3_batch_end` for a batch of passes) frees up to 8 such
 * pipelines, `pion_gpu_device_close` all. Until then the job counts as a live one, so a host that
 * goes on compiling and dropping without drawing is refused by `new` in the end.
 *
 * `pion_gpu_device_close` drops the device's jobs in the same way: it does not wait for `run`,
 * which may still be inside the driver when the close returns. So what `run` uses must outlive
 * `run`, not the device: the host's native device is kept by a reference of the job's own (Metal,
 * D3D11); on GLES3 the host keeps the worker's context and the display until `run` has returned.
 *
 * Metal: `run` may be called on any thread, and jobs may run at the same time. The device's library
 * cache is shared with `pion_gpu_pipelines_new`; its lock is not held during a compile, so when k
 * calls that overlap in time bring the same uncached source it is compiled at most k times (once
 * per call), and every later call takes it from the cache.
 *
 * D3D11: `run` may be called on any thread, and jobs may run at the same time; it uses only the
 * `ID3D11Device`, never a context. `new` is `PION_GPU_E_UNSUPPORTED` without `d3dcompiler_47.dll`.
 * A driver may still finish translating a shader at its first draw.
 *
 * GLES3: `run` compiles in the context current on its thread, and leaves it current. The host
 * makes that context itself: on the same `EGLDisplay`, OpenGL ES 3, sharing objects with the
 * adopted one (`share_context`), never current on two threads at once. Without a current context,
 * or on another display than the one given at adoption, `run` fails with `PION_GPU_E_DEVICE_LOST`.
 * The adopted context itself is refused with `PION_GPU_E_INVALID_ARGUMENT` before anything is done in
 * it, and the job has failed: a host without a second context uses `pion_gpu_pipelines_new`, a few
 * pipelines at a time.
 * A context that does not share is refused with `PION_GPU_E_INVALID_ARGUMENT`: by `run`, before
 * anything is made in it, or by `finish` on a driver whose object names hide it. In that case the
 * programs stay in that context, and go with it. `run` also waits, on its own thread and for at most
 * 10 s, until the programs and the draws below are complete, and so usable from other contexts. A
 * context lost at any point of `run` or `finish` is `PION_GPU_E_DEVICE_LOST`, never the fault of a
 * pipeline (`failed_index` -1), and once a call on the device has seen the loss every later `finish`
 * fails so. GL reports a loss once per context, so the adopted one is for a single open device: an
 * error read made in it by anyone else (the host, a second device that adopted it, a job of another
 * device) can take that report away. A host that learns of the loss first closes the device.
 * Whether the driver compiles two contexts of one share group at the same time is its own
 * affair: some serialize them, so one worker is a good default.
 * Many drivers put off a good part of the compile until a program is first drawn with. So `run`
 * ends with a warm-up draw of each program, from zeroed inputs into a 1x1 target of its own with the
 * descriptor's formats, samples, blend and depth state (a depth buffer beside a color is taken as
 * 32-bit float, textures as RGBA8). It uses only the running thread's context and leaves its state
 * as it was. The draws are left out, with a note, while a GL_ANY_SAMPLES_PASSED,
 * GL_ANY_SAMPLES_PASSED_CONSERVATIVE or GL_PRIMITIVES_GENERATED query is active in that context,
 * because they would count toward its result (GL_TIME_ELAPSED_EXT measures all of `run`). A draw
 * that fails costs only itself: the pipeline is still good, and `finish` hands on the reason.
 *
 * A lost device never leaves a job unfinished: `run` returns, with a failure, or with pipelines
 * that are then as dead as the device's other objects.
 *
 * Exiting the process. Metal, D3D11: `exit`, or a return from `main`, may come while `run` is in
 * the driver. GLES3: it may not. Mesa takes itself down in an exit handler, and a compile that is
 * still running then crashes the process. So before a normal exit the host first ends every job
 * (`pion_gpu_device_close`, or `drop`), then waits for `run` to return on its workers (joins them),
 * without a time limit; that takes as long as the step the driver is in. Ending the jobs alone is
 * not enough: they leave the driver only when `run` returns. The same goes for anything else the host
 * compiles on threads of its own, so one shutdown function that ends and joins all of it, called
 * before `exit`, is the simplest way to keep this. The bridge does not do it by itself. See
 * "Pipeline jobs" in `README.md` for what was measured. */
#define PION_GPU_MAX_PIPELINE_JOBS 1024 /* live jobs, all devices of the process */

int64_t pion_gpu_pipeline_job_new(int64_t dev, const void *descs, int64_t len, char **err);
int pion_gpu_pipeline_job_run(int64_t job);
int pion_gpu_pipeline_job_finish(int64_t dev, int64_t job, int64_t *out, int64_t cap,
                                 int32_t *failed_index, char **err);
void pion_gpu_pipeline_job_drop(int64_t job);

#define PION_GPU_HOST_API_VERSION 1u

/* The table only ever grows at its end, without a version change. A host built against this header
 * but handed an older bridge's table checks a later field with `PION_GPU_HOST_API_HAS(api, field)`
 * before reading it. */
#define PION_GPU_HOST_API_HAS(api, field) \
  ((size_t)(api)->struct_size >= offsetof(pion_gpu_host_api, field) + sizeof((api)->field))

typedef struct pion_gpu_host_api {
  uint32_t struct_size;
  uint32_t version;
  const char *(*backend_name)(void);
  void (*free)(void *p);
  int64_t (*device_adopt)(const pion_gpu_host_device *host, char **err);
  int (*device_caps)(int64_t dev, pion_gpu_host_caps *out, char **err);
  void (*device_close)(int64_t dev);
  int64_t (*buffer_new)(int64_t dev, int usage, const void *data, int64_t len, char **err);
  int (*buffer_update)(int64_t dev, int64_t buf, int64_t offset, const void *data, int64_t len,
                       char **err);
  void (*buffer_destroy)(int64_t dev, int64_t buf);
  int64_t (*texture_new)(int64_t dev, int w, int h, int fmt, int mipmaps, const void *data,
                         int64_t len, char **err);
  int64_t (*texture_wrap)(int64_t dev, const pion_gpu_host_texture *tex, char **err);
  void (*texture_destroy)(int64_t dev, int64_t tex);
  int64_t (*sampler_new)(int64_t dev, int wrap_s, int wrap_t, int mag, int min, int compare,
                         char **err);
  void (*sampler_destroy)(int64_t dev, int64_t samp);
  int64_t (*rt_new_ex)(int64_t dev, int w, int h, int color_fmt, int depth_fmt, int samples,
                       int mipmaps, char **err);
  int64_t (*rt_wrap)(int64_t dev, const pion_gpu_host_texture *color, int depth_fmt, int samples,
                     char **err);
  int64_t (*rt_texture)(int64_t dev, int64_t rt, char **err);
  int64_t (*rt_depth_texture)(int64_t dev, int64_t rt, char **err);
  int (*rt_size)(int64_t dev, int64_t rt, int64_t *out);
  void (*rt_destroy)(int64_t dev, int64_t rt);
  int64_t (*pipeline_new)(int64_t dev, const void *desc, int64_t len, char **err);
  int (*pipelines_new)(int64_t dev, const void *descs, int64_t len, int64_t *out, int64_t cap,
                       int32_t *failed_index, char **err);
  void (*pipeline_destroy)(int64_t dev, int64_t pipe);
  int (*render_pass_host)(int64_t dev, int64_t rt, const void *pass, int64_t len, void *host_cmd,
                          char **err);
  int64_t (*pipeline_job_new)(int64_t dev, const void *descs, int64_t len, char **err);
  int (*pipeline_job_run)(int64_t job);
  int (*pipeline_job_finish)(int64_t dev, int64_t job, int64_t *out, int64_t cap,
                             int32_t *failed_index, char **err);
  void (*pipeline_job_drop)(int64_t job);
  int (*gles3_batch_begin)(int64_t dev, char **err);
  int (*gles3_batch_end)(int64_t dev, char **err);
} pion_gpu_host_api;

/* Returns a pointer to the static read-only v1 host API function table. */
const pion_gpu_host_api *pion_gpu_host_api_v1(void);

#ifdef __cplusplus
}
#endif

#endif
