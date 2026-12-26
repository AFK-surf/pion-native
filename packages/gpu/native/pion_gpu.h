/* Cross-platform offscreen 3D GPU bridge for Pion: the C ABI of `packages/gpu`.
 *
 * Every object (device, buffer, texture, sampler, render target, pipeline) is an opaque
 * 64-bit handle into one generation-checked slot table: `generation << 16 | slot`, the
 * generation 47 bits wide and starting at 1, so a handle is always > 0 and a stale, forged or
 * foreign handle never reaches the backend. Resources belong to the device that created them
 * and are only accepted together with it. Every call on one device runs under that device's
 * lock (backends are not thread-safe); `pion_gpu_device_close` and the `*_destroy` calls wait
 * for calls in flight on other threads before the backend object is freed.
 *
 * Functions returning `int64_t` give a handle (> 0) or a negative status; `int` functions give
 * 0 or a negative status, except `pion_gpu_pipelines_new`, which gives the pipeline count (>= 0). `err` (may be NULL) receives a `malloc`ed NUL-terminated message for
 * some failures (shader logs, unsupported features); release it with `pion_gpu_free`.
 *
 * Coordinate conventions (identical on every backend): framebuffer origin top-left, so row 0
 * of a render target is the top of the image, `pion_gpu_read_rgba8` returns rows top-down,
 * viewport and scissor rectangles are measured from the top-left corner, a render target
 * sampled as a texture has v = 0 at its top row, and an uploaded texture has v = 0 at its
 * first data row. Clip space is the backend's own (NDC y = +1 is the top).
 */
#ifndef PION_GPU_H
#define PION_GPU_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Status codes (mirrored by `GpuError` in `src/gpu.pion`). */
#define PION_GPU_OK 0
#define PION_GPU_E_UNSUPPORTED (-1)
#define PION_GPU_E_DEVICE_LOST (-2)
#define PION_GPU_E_INVALID_HANDLE (-3)
#define PION_GPU_E_INVALID_ARGUMENT (-4)
#define PION_GPU_E_SHADER_COMPILE (-5)
#define PION_GPU_E_PIPELINE_LINK (-6)
#define PION_GPU_E_OUT_OF_MEMORY (-7)
#define PION_GPU_E_IO (-8)

/* Texture formats (`TextureFormat`). */
#define PION_GPU_FMT_RGBA8_UNORM 0
#define PION_GPU_FMT_RGBA8_UNORM_SRGB 1
#define PION_GPU_FMT_RG16_FLOAT 2
#define PION_GPU_FMT_RGBA16_FLOAT 3
#define PION_GPU_FMT_DEPTH24_STENCIL8 4
#define PION_GPU_FMT_DEPTH32_FLOAT 5
/* Four little-endian float32 (16 bytes per texel): sampled textures only, Nearest filters, no
 * mipmaps (not a render target or pipeline color format). */
#define PION_GPU_FMT_RGBA32_FLOAT 6
/* Host-wrapped textures and pipelines targeting them only (not uploaded or self-created). */
#define PION_GPU_FMT_BGRA8_UNORM 7
/* No color (or no depth) attachment, in `pion_gpu_rt_new_ex`. */
#define PION_GPU_FMT_NONE (-1)

/* Buffer usages (`BufferUsage`). */
#define PION_GPU_BUF_VERTEX 0
#define PION_GPU_BUF_INDEX16 1
#define PION_GPU_BUF_INDEX32 2
#define PION_GPU_BUF_UNIFORM 3

/* `AddressMode`, `FilterMode`, `CompareFunc`, `VertexFormat`, `PrimitiveTopology`, `CullMode`,
 * `FrontFace`, `BlendFactor`, `BlendOp`: the enum's declaration order, from 0. */
#define PION_GPU_ADDR_CLAMP 0
#define PION_GPU_ADDR_REPEAT 1
#define PION_GPU_ADDR_MIRROR 2
#define PION_GPU_FILTER_NEAREST 0
#define PION_GPU_FILTER_LINEAR 1
#define PION_GPU_FILTER_LINEAR_MIPMAP_LINEAR 2
#define PION_GPU_FILTER_NEAREST_MIPMAP_NEAREST 3 /* v0.2: values kept, new ones appended */
#define PION_GPU_FILTER_LINEAR_MIPMAP_NEAREST 4
#define PION_GPU_FILTER_NEAREST_MIPMAP_LINEAR 5
#define PION_GPU_CMP_NONE 0
#define PION_GPU_CMP_NEVER 1
#define PION_GPU_CMP_LESS 2
#define PION_GPU_CMP_EQUAL 3
#define PION_GPU_CMP_LEQUAL 4
#define PION_GPU_CMP_GREATER 5
#define PION_GPU_CMP_NOTEQUAL 6
#define PION_GPU_CMP_GEQUAL 7
#define PION_GPU_CMP_ALWAYS 8
#define PION_GPU_VF_FLOAT32 0
#define PION_GPU_VF_FLOAT32X2 1
#define PION_GPU_VF_FLOAT32X3 2
#define PION_GPU_VF_FLOAT32X4 3
#define PION_GPU_VF_UINT32 4
#define PION_GPU_TOPO_TRIANGLES 0
#define PION_GPU_TOPO_LINES 1
#define PION_GPU_TOPO_POINTS 2
/* `VertexStepMode`: how a vertex buffer stream advances. */
#define PION_GPU_STEP_VERTEX 0
#define PION_GPU_STEP_INSTANCE 1
#define PION_GPU_CULL_NONE 0
#define PION_GPU_CULL_FRONT 1
#define PION_GPU_CULL_BACK 2
#define PION_GPU_FRONT_CCW 0
#define PION_GPU_FRONT_CW 1
#define PION_GPU_BLEND_ZERO 0
#define PION_GPU_BLEND_ONE 1
#define PION_GPU_BLEND_SRC_COLOR 2
#define PION_GPU_BLEND_ONE_MINUS_SRC_COLOR 3
#define PION_GPU_BLEND_SRC_ALPHA 4
#define PION_GPU_BLEND_ONE_MINUS_SRC_ALPHA 5
#define PION_GPU_BLEND_DST_COLOR 6
#define PION_GPU_BLEND_ONE_MINUS_DST_COLOR 7
#define PION_GPU_BLEND_DST_ALPHA 8
#define PION_GPU_BLEND_ONE_MINUS_DST_ALPHA 9
#define PION_GPU_OP_ADD 0
#define PION_GPU_OP_SUBTRACT 1
#define PION_GPU_OP_REVERSE_SUBTRACT 2
#define PION_GPU_OP_MIN 3
#define PION_GPU_OP_MAX 4

/* Limits enforced before any backend call. */
#define PION_GPU_MAX_SLOTS 16384           /* live objects of every kind, all devices */
#define PION_GPU_MAX_BINDING_SLOT 15       /* uniform, texture and sampler slots 0..15 */
#define PION_GPU_MAX_ATTRS 16              /* vertex attribute locations 0..15 */
#define PION_GPU_MAX_TEXTURE_BINDINGS 16   /* per pipeline */
#define PION_GPU_MAX_STRIDE 2048           /* vertex stride, a positive multiple of 4 */
#define PION_GPU_MAX_VERTEX_BUFFERS 8      /* vertex buffer streams per pipeline / draw */
#define PION_GPU_MAX_INSTANCES (1 << 24)   /* per draw */
#define PION_GPU_MAX_BUFFER_BYTES (256LL << 20)
#define PION_GPU_MAX_TEXTURE_DIM 16384     /* also capped by the device's own limit */
#define PION_GPU_MAX_DRAWS 65536           /* per render pass */
#define PION_GPU_MAX_DESC_BYTES (64LL << 20)
#define PION_GPU_MAX_BATCH_PIPELINES 256   /* per `pion_gpu_pipelines_new` call */
#define PION_GPU_MAX_BATCH_BYTES (256LL << 20)

/* The compiled-in backend: "gles3", "metal", "d3d11" or "unsupported" (static string). */
const char *pion_gpu_backend_name(void);
void pion_gpu_free(void *p);

int64_t pion_gpu_device_new(char **err);
/* Idempotent: a closed, stale or foreign handle is ignored. Destroys every object of the
 * device after the calls in flight drain. */
void pion_gpu_device_close(int64_t dev);

int64_t pion_gpu_buffer_new(int64_t dev, int usage, const void *data, int64_t len, char **err);
/* Inside an adopted GLES3 batch (pion_gpu_host.h), vertex and uniform writes
 * report driver errors at pion_gpu_gles3_batch_end. An index buffer update
 * returns PION_GPU_E_UNSUPPORTED before any GL call or change to the CPU copy
 * or maximum index used for bounds checks. Existing indices remain drawable.
 * End and check the batch before updating indices through the normal path.
 * A write leaves GL_COPY_WRITE_BUFFER unbound. End unbinds the array buffer
 * and each indexed UBO used by the batch (also resetting the generic UBO
 * binding). Rebind host state as described in pion_gpu_host.h. */
int pion_gpu_buffer_update(int64_t dev, int64_t buf, int64_t offset, const void *data, int64_t len,
                           char **err);
void pion_gpu_buffer_destroy(int64_t dev, int64_t buf);

/* `len` is 0 (zero-filled texture) or exactly `w * h * bytes_per_texel` (4, 8 for RGBA16F, 16
 * for RGBA32F; half floats as IEEE binary16 little-endian). Depth formats are refused, as are
 * mipmaps of RGBA32F. */
int64_t pion_gpu_texture_new(int64_t dev, int w, int h, int fmt, int mipmaps, const void *data,
                             int64_t len, char **err);
void pion_gpu_texture_destroy(int64_t dev, int64_t tex);
/* Regenerates levels 1.. of a mipmapped color texture (uploaded with mipmaps, or a mipmapped
 * render target's texture) from level 0. Float formats need float render target support. */
int pion_gpu_texture_generate_mipmaps(int64_t dev, int64_t tex, char **err);

/* `mag` is Nearest or Linear; `min` any filter (the mipmap ones read lower levels of mipmapped
 * textures). `compare` other than None makes a depth-compare sampler: it may only sample depth
 * textures (GLES `GL_COMPARE_REF_TO_TEXTURE`, Metal `compareFunction`; result = ref OP depth).
 * A depth texture sampled without compare reads the raw depth and needs Nearest filters (GLES 3
 * cannot filter it): mag Nearest, min Nearest or NearestMipmapNearest (one level, unfiltered); so
 * do RGBA32F textures. These rules hold for each (texture slot, sampler slot) pair a pipeline
 * declares, whichever draw rows bind the two. */
int64_t pion_gpu_sampler_new(int64_t dev, int wrap_s, int wrap_t, int mag, int min, int compare,
                             char **err);
void pion_gpu_sampler_destroy(int64_t dev, int64_t samp);

/* `has_depth` gives the target a depth buffer (`PION_GPU_FMT_DEPTH24_STENCIL8`: GLES
 * `DEPTH24_STENCIL8`, Metal `Depth32Float`). Same as `pion_gpu_rt_new_ex` with that depth format
 * (or none) and no mipmaps. */
int64_t pion_gpu_rt_new(int64_t dev, int w, int h, int color_fmt, int has_depth, int samples,
                        char **err);
/* `color_fmt` a color format or `PION_GPU_FMT_NONE` (a depth-only target, e.g. a shadow map:
 * passes write depth only, its pipelines use the depth format as `color_format`), `depth_fmt`
 * `PION_GPU_FMT_DEPTH24_STENCIL8` / `PION_GPU_FMT_DEPTH32_FLOAT` (Metal stores both as
 * `Depth32Float`) or `PION_GPU_FMT_NONE`; at least one of them. `mipmaps` gives the color texture
 * a full mip chain (level 0 is rendered; `pion_gpu_texture_generate_mipmaps` fills the rest).
 * Depth-only targets take 1 sample and no mipmaps. */
int64_t pion_gpu_rt_new_ex(int64_t dev, int w, int h, int color_fmt, int depth_fmt, int samples,
                           int mipmaps, char **err);
/* The render target's (resolved) color texture as a texture handle owned by the render
 * target: the same handle on every call while it lives; destroying the render target
 * invalidates it, destroying the texture handle only drops the handle. */
int64_t pion_gpu_rt_texture(int64_t dev, int64_t rt, char **err);
/* The render target's depth buffer as a sampleable depth texture (single-sample targets with a
 * depth buffer), owned by the render target like `pion_gpu_rt_texture`: v = 0 at its top row,
 * values as the depth test stored them (GLES: `0.5 * z_ndc + 0.5`, Metal: `z_ndc`). A pass
 * drawing into the target cannot sample it. */
int64_t pion_gpu_rt_depth_texture(int64_t dev, int64_t rt, char **err);
/* Width and height into out[0], out[1]. */
int pion_gpu_rt_size(int64_t dev, int64_t rt, int64_t *out);
void pion_gpu_rt_destroy(int64_t dev, int64_t rt);

/* `desc` is the serialized `PipelineDesc` (see `src/gpu.pion`, `encode_pipeline`). */
int64_t pion_gpu_pipeline_new(int64_t dev, const void *desc, int64_t len, char **err);
void pion_gpu_pipeline_destroy(int64_t dev, int64_t pipe);
/* Creates `count` pipelines in one call, all or nothing. `descs` frames them as
 * `[u32 count][u32 len_0][desc_0 bytes][u32 len_1][desc_1 bytes]...` (each a serialized
 * `PipelineDesc`, little-endian lengths), at most `PION_GPU_MAX_BATCH_PIPELINES` of them and
 * `PION_GPU_MAX_BATCH_BYTES` in all. Every descriptor is validated before the device is touched;
 * a backend may then compile the shaders concurrently (Metal: unique sources and pipeline states
 * in parallel, sources cached per device). On success `out[0..count)` (`cap` >= count) receive
 * the handles in order and the call returns `count` (0 for an empty batch); on failure it returns
 * a status, no handle of the batch survives, `*failed_index` (may be NULL) receives the index of
 * the failing descriptor (-1 when the failure is not one descriptor's) and `err` its message
 * prefixed with `pipeline <index>: `. */
int pion_gpu_pipelines_new(int64_t dev, const void *descs, int64_t len, int64_t *out, int64_t cap,
                           int32_t *failed_index, char **err);

/* The three calls for a caller that must not wait for the driver (a web page's one thread).
 *
 * `pion_gpu_pipelines_begin` is `pion_gpu_pipelines_new` that may return before the shaders are compiled: only
 * what the descriptors themselves show is refused here. `pion_gpu_pipeline_status` never waits: 1 once the
 * pipeline can be drawn with, 0 while it compiles (ask again later), or the status its compile failed with, the
 * same at every ask. A failed pipeline is still destroyed by its handle. Drawing with one that compiles waits
 * for it. `pion_gpu_device_idle` never waits either: 1 once the GPU is through with everything sent before the
 * call that first answered 0, so a read back comes at once; 0 while it is not; a status where the device was
 * lost or a command sent before failed.
 *
 * WebGL2 answers 0. The native backends compile and draw inside the calls: they answer 1 or a status. */
int pion_gpu_pipelines_begin(int64_t dev, const void *descs, int64_t len, int64_t *out, int64_t cap,
                             int32_t *failed_index, char **err);
int pion_gpu_pipeline_status(int64_t dev, int64_t pipe, char **err);
int pion_gpu_device_idle(int64_t dev, char **err);

/* `pass` is the serialized `RenderPassDesc` followed by its draw calls (`encode_pass`). The
 * pass completes on the GPU before the call returns. */
int pion_gpu_render_pass(int64_t dev, int64_t rt, const void *pass, int64_t len, char **err);

/* Copies the render target's color (RGBA8 / RGBA8 sRGB targets only) as top-down RGBA8 into
 * `out`, which must hold `w * h * 4` bytes (`cap`). */
int pion_gpu_read_rgba8(int64_t dev, int64_t rt, void *out, int64_t cap, char **err);
/* Copies an RGBA16F target's color as top-down RGBA half floats (IEEE binary16, little-endian,
 * 8 bytes per pixel) into `out`, which must hold `w * h * 8` bytes. */
int pion_gpu_read_rgba16f(int64_t dev, int64_t rt, void *out, int64_t cap, char **err);

#ifdef __cplusplus
}
#endif

#endif
