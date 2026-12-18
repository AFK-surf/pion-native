/* Placeholder backend for targets without one yet (Windows: a Direct3D 11 backend is planned).
 * Every device creation reports `PION_GPU_E_UNSUPPORTED`, so no other backend call is ever
 * reached; they exist so the portable core links unchanged. */
#include "pion_gpu_backend.h"

const char *pgb_backend_name(void) { return "unsupported"; }

int pgb_device_new(void **dev, pgb_caps *caps, char **err) {
  (void)dev;
  (void)caps;
  pgb_set_err(err, "windows backend pending");
  return PION_GPU_E_UNSUPPORTED;
}

void pgb_device_free(void *dev) { (void)dev; }
int pgb_enter(void *dev) {
  (void)dev;
  return PION_GPU_E_UNSUPPORTED;
}
int pgb_leave(void *dev) {
  (void)dev;
  return PION_GPU_OK;
}

int pgb_buffer_new(void *dev, int usage, const void *data, size_t len, void **out) {
  (void)dev, (void)usage, (void)data, (void)len, (void)out;
  return PION_GPU_E_UNSUPPORTED;
}
int pgb_buffer_write(void *dev, void *buf, size_t offset, const void *data, size_t len) {
  (void)dev, (void)buf, (void)offset, (void)data, (void)len;
  return PION_GPU_E_UNSUPPORTED;
}
void pgb_buffer_free(void *dev, void *buf) { (void)dev, (void)buf; }

int pgb_texture_new(void *dev, int w, int h, int fmt, int mipmaps, const void *data, void **out,
                    char **err) {
  (void)dev, (void)w, (void)h, (void)fmt, (void)mipmaps, (void)data, (void)out, (void)err;
  return PION_GPU_E_UNSUPPORTED;
}
void pgb_texture_free(void *dev, void *tex) { (void)dev, (void)tex; }
int pgb_texture_generate_mipmaps(void *dev, void *tex, char **err) {
  (void)dev, (void)tex, (void)err;
  return PION_GPU_E_UNSUPPORTED;
}

int pgb_sampler_new(void *dev, const pgb_sampler_desc *d, void **out) {
  (void)dev, (void)d, (void)out;
  return PION_GPU_E_UNSUPPORTED;
}
void pgb_sampler_free(void *dev, void *samp) { (void)dev, (void)samp; }

int pgb_rt_new(void *dev, int w, int h, int fmt, int depth_fmt, int samples, int mipmaps, void **out,
               void **color, void **depth, char **err) {
  (void)dev, (void)w, (void)h, (void)fmt, (void)depth_fmt, (void)samples, (void)mipmaps, (void)out,
      (void)color, (void)depth, (void)err;
  return PION_GPU_E_UNSUPPORTED;
}
void pgb_rt_free(void *dev, void *rt) { (void)dev, (void)rt; }

int pgb_pipeline_new(void *dev, const pgb_pipeline_desc *d, void **out, int64_t *ub_min_size,
                     char **err) {
  (void)dev, (void)d, (void)out, (void)ub_min_size, (void)err;
  return PION_GPU_E_UNSUPPORTED;
}
void pgb_pipeline_free(void *dev, void *pipe) { (void)dev, (void)pipe; }
int pgb_pipelines_new(void *dev, const pgb_pipeline_desc *d, int n, void **out, int64_t *ub_min_size,
                      int *failed, char **err) {
  (void)dev, (void)d, (void)n, (void)out, (void)ub_min_size, (void)err;
  *failed = -1;
  return PION_GPU_E_UNSUPPORTED;
}

int pgb_render_pass(void *dev, void *rt, const pgb_pass *pass, const pgb_draw *draws, int n,
                    char **err) {
  (void)dev, (void)rt, (void)pass, (void)draws, (void)n, (void)err;
  return PION_GPU_E_UNSUPPORTED;
}
int pgb_read_rgba8(void *dev, void *rt, int w, int h, unsigned char *out, char **err) {
  (void)dev, (void)rt, (void)w, (void)h, (void)out, (void)err;
  return PION_GPU_E_UNSUPPORTED;
}
int pgb_read_rgba16f(void *dev, void *rt, int w, int h, unsigned char *out, char **err) {
  (void)dev, (void)rt, (void)w, (void)h, (void)out, (void)err;
  return PION_GPU_E_UNSUPPORTED;
}

int pgb_device_adopt(int backend, void *device, void *context, void **out, pgb_caps *caps,
                     char **err) {
  (void)backend, (void)device, (void)context, (void)out, (void)caps;
  pgb_set_err(err, "windows backend pending");
  return PION_GPU_E_UNSUPPORTED;
}

int pgb_texture_wrap(void *dev, void *native_tex, int w, int h, int fmt, int levels, void **out,
                     char **err) {
  (void)dev, (void)native_tex, (void)w, (void)h, (void)fmt, (void)levels, (void)out, (void)err;
  return PION_GPU_E_UNSUPPORTED;
}

int pgb_rt_wrap(void *dev, void *native_color, int w, int h, int fmt, int levels, int depth_fmt,
                int samples, void **out, void **color, void **depth, int *sampleable, char **err) {
  (void)dev, (void)native_color, (void)w, (void)h, (void)fmt, (void)levels, (void)depth_fmt,
      (void)samples, (void)out, (void)color, (void)depth, (void)sampleable, (void)err;
  return PION_GPU_E_UNSUPPORTED;
}

int pgb_textures_alias(void *a, void *b) { return a && a == b ? 1 : 0; }

int pgb_render_pass_host(void *dev, void *rt, const pgb_pass *pass, const pgb_draw *draws, int n,
                         void *host_cmd, char **err) {
  (void)dev, (void)rt, (void)pass, (void)draws, (void)n, (void)host_cmd, (void)err;
  return PION_GPU_E_UNSUPPORTED;
}
