/* Internal interface between the portable core (`pion_gpu.c`: handle table, locking, argument
 * validation, descriptor parsing) and one backend (`pion_gpu_gles3.c`, `pion_gpu_metal.m`,
 * `pion_gpu_stub.c`). Every `pgb_*` call except `pgb_device_new` runs with the device's lock
 * held, between `pgb_enter` and `pgb_leave`, on arguments the core has already validated:
 * handles resolved to live backend objects of the same device, formats and enums in range,
 * sizes within the documented limits and every draw's vertex / index range proven in bounds.
 * Backends never call into Pion and never touch the handle table. */
#ifndef PION_GPU_BACKEND_H
#define PION_GPU_BACKEND_H

#include "pion_gpu.h"

typedef struct pgb_caps {
  int max_texture_dim;  /* largest texture / render target side */
  int float_targets;    /* RG16F / RGBA16F render targets supported */
  int float_msaa;       /* ... also with 4 samples */
} pgb_caps;

typedef struct pgb_sampler_desc {
  int wrap_s, wrap_t, mag, min, compare;
} pgb_sampler_desc;

typedef struct pgb_attr {
  int location, format, offset;
} pgb_attr;

typedef struct pgb_name_slot {
  int slot;      /* uniform slot, or texture slot */
  int slot2;     /* sampler slot (texture bindings only) */
  const char *name; /* NUL-terminated, points into the descriptor copy */
} pgb_name_slot;

typedef struct pgb_pipeline_desc {
  const char *glsl_vertex, *glsl_fragment, *msl_source, *msl_vertex_entry, *msl_fragment_entry;
  int n_uniform_blocks;
  pgb_name_slot uniform_blocks[PION_GPU_MAX_BINDING_SLOT + 1];
  int n_texture_bindings;
  pgb_name_slot texture_bindings[PION_GPU_MAX_TEXTURE_BINDINGS];
  int stride;
  int n_attrs;
  pgb_attr attrs[PION_GPU_MAX_ATTRS];
  int color_format, has_depth, sample_count, topology, cull_mode, front_face;
  int depth_test, depth_write, depth_compare;
  int blend_enabled, src_rgb, dst_rgb, op_rgb, src_alpha, dst_alpha, op_alpha;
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
  void *vertex_buffer;
  void *index_buffer; /* NULL: non-indexed */
  int index_is_u32;
  int count, first;   /* indices (indexed) or vertices */
  int n_uniforms;
  int uniform_slot[PION_GPU_MAX_BINDING_SLOT + 1];
  void *uniform_buffer[PION_GPU_MAX_BINDING_SLOT + 1];
  int n_textures;
  pgb_tex_bind textures[PION_GPU_MAX_TEXTURE_BINDINGS];
  int has_scissor;    /* already clipped to the target; skip the draw when empty */
  int sx, sy, sw, sh;
} pgb_draw;

/* "gles3" / "metal" / "unsupported". */
const char *pgb_backend_name(void);

/* Creates a device (no lock held). On failure returns a status and may set `*err`. */
int pgb_device_new(void **dev, pgb_caps *caps, char **err);
void pgb_device_free(void *dev); /* no other call can reach the device any more */
int pgb_enter(void *dev);        /* e.g. make the GL context current on this thread */
void pgb_leave(void *dev);

int pgb_buffer_new(void *dev, int usage, const void *data, size_t len, void **out);
int pgb_buffer_write(void *dev, void *buf, size_t offset, const void *data, size_t len);
void pgb_buffer_free(void *dev, void *buf);

/* `data` is NULL (zero-fill) or exactly w * h * bpp bytes. */
int pgb_texture_new(void *dev, int w, int h, int fmt, int mipmaps, const void *data, void **out,
                    char **err);
void pgb_texture_free(void *dev, void *tex);

int pgb_sampler_new(void *dev, const pgb_sampler_desc *d, void **out);
void pgb_sampler_free(void *dev, void *samp);

/* `*color` receives the render target's sampleable (resolved) color texture, owned by it. */
int pgb_rt_new(void *dev, int w, int h, int fmt, int has_depth, int samples, void **out,
               void **color, char **err);
void pgb_rt_free(void *dev, void *rt);

/* `ub_min_size[slot]` receives the byte size the shaders need from the uniform buffer bound at
 * `slot` (0 when unknown); draws binding a smaller buffer are refused. */
int pgb_pipeline_new(void *dev, const pgb_pipeline_desc *d, void **out, int64_t *ub_min_size,
                     char **err);
void pgb_pipeline_free(void *dev, void *pipe);

int pgb_render_pass(void *dev, void *rt, const pgb_pass *pass, const pgb_draw *draws, int n,
                    char **err);
/* Top-down RGBA8, w * h * 4 bytes. */
int pgb_read_rgba8(void *dev, void *rt, int w, int h, unsigned char *out, char **err);

/* Shared helpers (defined in pion_gpu.c). */
char *pgb_strdup(const char *s);
void pgb_set_err(char **err, const char *msg);

#endif
