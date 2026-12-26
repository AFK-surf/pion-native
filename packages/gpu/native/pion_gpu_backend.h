/* Internal interface between the portable core (`pion_gpu.c`: handle table, locking, argument
 * validation, descriptor parsing) and one backend (`pion_gpu_gles3.c`, `pion_gpu_metal.m`,
 * `pion_gpu_d3d11.c`). Every `pgb_*` call except `pgb_device_new` runs with the device's lock
 * held, between `pgb_enter` and `pgb_leave`, on arguments the core has already validated:
 * handles resolved to live backend objects of the same device, formats and enums in range,
 * sizes within the documented limits and every draw's vertex / index range proven in bounds.
 * Backends never call into Pion and never touch the handle table. */
#ifndef PION_GPU_BACKEND_H
#define PION_GPU_BACKEND_H

#include "pion_gpu.h"

typedef struct pgb_caps {
  int max_texture_dim;  /* largest texture / render target side */
  int float_targets;    /* RG16F / RGBA16F render targets supported (GLES:
                           EXT_color_buffer_float or EXT_color_buffer_half_float) */
  int float_msaa;       /* ... also with 4 samples */
  int msaa_4x;          /* 4x multisampled color/depth targets supported */
  int depth_resolve_4x; /* 4x multisampled targets expose a resolved depth texture */
  int bgra8_targets;    /* BGRA8_UNORM pipelines / wrapped host targets supported */
} pgb_caps;

typedef struct pgb_sampler_desc {
  int wrap_s, wrap_t, mag, min, compare;
} pgb_sampler_desc;

typedef struct pgb_attr {
  int location, format, offset;
  int slot; /* vertex buffer stream 0..PION_GPU_MAX_VERTEX_BUFFERS-1 */
} pgb_attr;

typedef struct pgb_name_slot {
  int slot;      /* uniform slot, or texture slot */
  int slot2;     /* sampler slot (texture bindings only) */
  const char *name; /* NUL-terminated, points into the descriptor copy */
} pgb_name_slot;

typedef struct pgb_pipeline_desc {
  const char *glsl_vertex, *glsl_fragment, *msl_source, *msl_vertex_entry, *msl_fragment_entry;
  const char *hlsl_source, *hlsl_vertex_entry, *hlsl_fragment_entry; /* v0.4 optional, NULL when absent */
  int n_uniform_blocks;
  pgb_name_slot uniform_blocks[PION_GPU_MAX_BINDING_SLOT + 1];
  int n_texture_bindings;
  pgb_name_slot texture_bindings[PION_GPU_MAX_TEXTURE_BINDINGS];
  int stride; /* stream 0's (v0.1 field) */
  int n_attrs;
  pgb_attr attrs[PION_GPU_MAX_ATTRS];
  int n_streams; /* 1..PION_GPU_MAX_VERTEX_BUFFERS */
  int stream_stride[PION_GPU_MAX_VERTEX_BUFFERS];
  int stream_step[PION_GPU_MAX_VERTEX_BUFFERS]; /* PION_GPU_STEP_VERTEX / _INSTANCE */
  int color_format, has_depth, sample_count, topology, cull_mode, front_face;
  int depth_only; /* color_format is a depth format: no color attachment */
  int depth_test, depth_write, depth_compare;
  int blend_enabled, src_rgb, dst_rgb, op_rgb, src_alpha, dst_alpha, op_alpha;
  int polygon_offset;              /* depth bias on filled triangles */
  float offset_factor, offset_units; /* GL glPolygonOffset(factor, units), Metal slopeScale / bias */
} pgb_pipeline_desc;

typedef struct pgb_pass {
  int has_clear_color;
  float clear_color[4];
  int has_clear_depth;
  float clear_depth;
  int vx, vy, vw, vh; /* top-left origin, inside the target */
} pgb_pass;

typedef struct pgb_tex_bind {
  int tex_slot, samp_slot;
  void *texture;
  void *sampler;
} pgb_tex_bind;

typedef struct pgb_draw {
  void *pipeline;
  int n_vertex_buffers; /* the pipeline's stream count */
  void *vertex_buffers[PION_GPU_MAX_VERTEX_BUFFERS];
  void *index_buffer; /* NULL: non-indexed */
  int index_is_u32;
  int count, first;   /* indices (indexed) or vertices */
  int instance_count; /* >= 1 (draws with 0 instances are skipped by the core) */
  int n_uniforms;
  int uniform_slot[PION_GPU_MAX_BINDING_SLOT + 1];
  void *uniform_buffer[PION_GPU_MAX_BINDING_SLOT + 1];
  int n_textures;
  pgb_tex_bind textures[PION_GPU_MAX_TEXTURE_BINDINGS];
  int has_scissor;    /* already clipped to the target; skip the draw when empty */
  int sx, sy, sw, sh;
} pgb_draw;

/* "gles3" / "metal" / "d3d11". */
const char *pgb_backend_name(void);

/* Creates a device (no lock held). On failure returns a status and may set `*err`. */
int pgb_device_new(void **dev, pgb_caps *caps, char **err);
void pgb_device_free(void *dev); /* no other call can reach the device any more */
int pgb_enter(void *dev);        /* e.g. make the GL context current on this thread */
/* Undoes `pgb_enter`; a status when the thread's previous bindings could not be restored. */
int pgb_leave(void *dev);

/* The device lock protects a host batch. Check it before entering for anything
 * that would read (and consume) errors from the preceding submissions. */
int pgb_in_batch(void *dev);
int pgb_gles3_batch(void *dev, int begin, char **err);

int pgb_buffer_new(void *dev, int usage, const void *data, size_t len, void **out);
int pgb_buffer_write(void *dev, void *buf, size_t offset, const void *data, size_t len);
void pgb_buffer_free(void *dev, void *buf);

/* `data` is NULL (zero-fill) or exactly w * h * bpp bytes. */
int pgb_texture_new(void *dev, int w, int h, int fmt, int mipmaps, const void *data, void **out,
                    char **err);
void pgb_texture_free(void *dev, void *tex);
/* Regenerates levels 1.. of a mipmapped color texture from level 0. */
int pgb_texture_generate_mipmaps(void *dev, void *tex, char **err);

int pgb_sampler_new(void *dev, const pgb_sampler_desc *d, void **out);
void pgb_sampler_free(void *dev, void *samp);

/* `fmt` / `depth_fmt` are a format or PION_GPU_FMT_NONE (not both none; no color: 1 sample, no
 * mipmaps). `*color` receives the render target's sampleable (resolved) color texture (NULL
 * without color) and `*depth` its sampleable depth texture (only single-sample targets with
 * depth; NULL otherwise), both owned by it. */
int pgb_rt_new(void *dev, int w, int h, int fmt, int depth_fmt, int samples, int mipmaps, void **out,
               void **color, void **depth, char **err);
void pgb_rt_free(void *dev, void *rt);

/* `ub_min_size[slot]` receives the byte size the shaders need from the uniform buffer bound at
 * `slot` (0 when unknown); draws binding a smaller buffer are refused. */
int pgb_pipeline_new(void *dev, const pgb_pipeline_desc *d, void **out, int64_t *ub_min_size,
                     char **err);
void pgb_pipeline_free(void *dev, void *pipe);
/* Creates `n` (1..PION_GPU_MAX_BATCH_PIPELINES) pipelines, all or nothing: on success `out[i]`
 * receives pipeline i and `ub_min_size[i * (PION_GPU_MAX_BINDING_SLOT + 1) + slot]` its uniform
 * sizes (zeroed by the caller); on failure every pipeline the call made is freed, `out` is all
 * NULL, `*failed` receives the failing index (-1: not one descriptor's) and `err` its message
 * (without the index). */
int pgb_pipelines_new(void *dev, const pgb_pipeline_desc *d, int n, void **out, int64_t *ub_min_size,
                      int *failed, char **err);

/* Pipeline jobs (adopted devices): the same all-or-nothing batch, compiled away from the device
 * thread. A job context holds its own references to the native device, so it outlives `dev`.
 *
 * `pgb_job_open` runs with the device pinned but not locked (it only reads what never changes
 * after adoption). `pgb_job_compile` runs on any one thread with no lock held and never touches
 * `dev`; it asks `cancelled(ctx)` between the driver's steps and gives up (everything freed, status
 * ignored by the core) once that is non-zero. With `PION_GPU_OK` it may still set `*err`: a note for
 * the host's log about work left out, never a failure. `pgb_job_discard` frees compiled pipelines nobody
 * wants: on the thread that compiled them, right after `pgb_job_compile`, and later on any thread,
 * unless `pgb_free_needs_device_thread`, which leaves that to `pgb_pipeline_free` on the device
 * thread. `pgb_job_adopt` runs on the device thread like any other call (locked, entered) and
 * finishes what must be made there; from then on, and also when it fails, `pgb_pipeline_free` frees
 * them. It fails with DEVICE_LOST when any call on the device has seen that the device is lost, also
 * with `n` = 0 (a job that failed: is that the pipeline's fault?). */
extern const int pgb_free_needs_device_thread;
typedef int (*pgb_cancelled_fn)(void *ctx);
int pgb_job_open(void *dev, void **job, char **err);
void pgb_job_close(void *job);
int pgb_job_compile(void *job, const pgb_pipeline_desc *d, int n, void **out, int64_t *ub_min_size,
                    pgb_cancelled_fn cancelled, void *ctx, int *failed, char **err);
void pgb_job_discard(void *job, void **pipes, int n);
int pgb_job_adopt(void *dev, void **pipes, int n, char **err);

/* C suite only: called right before (0) and right after (1) the driver compiles a pipeline's
 * shaders, and, where that is a step of its own (Metal, D3D11), right before (2) and right after (3)
 * it makes the pipeline from them. */
#ifdef PION_GPU_TESTING
void pgb_test_compile_point(int phase);
#define PG_COMPILE_POINT(phase) pgb_test_compile_point(phase)
#else
#define PG_COMPILE_POINT(phase) ((void)0)
#endif

int pgb_render_pass(void *dev, void *rt, const pgb_pass *pass, const pgb_draw *draws, int n,
                    char **err);
/* Top-down RGBA8, w * h * 4 bytes. */
int pgb_read_rgba8(void *dev, void *rt, int w, int h, unsigned char *out, char **err);
/* Top-down RGBA half floats of an RGBA16F target, w * h * 8 bytes. */
int pgb_read_rgba16f(void *dev, void *rt, int w, int h, unsigned char *out, char **err);

/* Shared helpers (defined in pion_gpu.c). */
char *pgb_strdup(const char *s);
void pgb_set_err(char **err, const char *msg);

/* Host device adoption (backends without support return PION_GPU_E_UNSUPPORTED). */
int pgb_device_adopt(int backend, void *device, void *context, void **out, pgb_caps *caps,
                     char **err);
int pgb_texture_wrap(void *dev, void *native_tex, int w, int h, int fmt, int levels, void **out,
                     char **err);
int pgb_rt_wrap(void *dev, void *native_color, int w, int h, int fmt, int levels, int depth_fmt,
                int samples, void **out, void **color, void **depth, int *sampleable, char **err);
int pgb_textures_alias(void *a, void *b);
int pgb_render_pass_host(void *dev, void *rt, const pgb_pass *pass, const pgb_draw *draws, int n,
                         void *host_cmd, char **err);

#endif
