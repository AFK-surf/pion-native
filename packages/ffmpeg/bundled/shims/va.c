// Stands in for libva when the bundled FFmpeg is linked: every function FFmpeg calls looks up the
// system's libva.so.2 / libva-drm.so.2 on first use. Without them `vaGetDisplayDRM` returns NULL, which
// FFmpeg reports as "no VAAPI device", so that a program starts on machines that have no libva.
// A function that the system's libva is too old for answers `VA_STATUS_ERROR_UNIMPLEMENTED`. The ones here that not
// every libva.so.2 has, and what FFmpeg then does:
//   vaExportSurfaceHandle (2.1)  exports through vaAcquireBufferHandle instead
//   vaSyncBuffer (2.9)           asks for it when an encoder opens, and waits with vaSyncSurface instead
//   vaMapBuffer2 (2.21)          fails, so it is replaced below
// Check this list, in FFmpeg's source, whenever a function is added or FFmpeg is updated.
// Compiled into the bundled libraries with hidden symbols; the declarations are libva's own headers.
#include <dlfcn.h>
#include <pthread.h>
#include <stddef.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_str.h>
#include <va/va_vpp.h>

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static void *g_va, *g_drm;

static void load(void) {
  g_va = dlopen("libva.so.2", RTLD_NOW | RTLD_LOCAL);
  if (g_va) g_drm = dlopen("libva-drm.so.2", RTLD_NOW | RTLD_LOCAL);
}

static void *find(const char *name, int drm) {
  pthread_once(&g_once, load);
  void *lib = drm ? g_drm : g_va;
  return lib ? dlsym(lib, name) : NULL;
}

// A lookup that races with another one stores the same address.
#define VA_CALL(ret, name, params, args, drm, missing)               \
  ret name params {                                                  \
    static ret(*_Atomic cached) params;                              \
    ret(*fn) params = cached;                                        \
    if (!fn) {                                                       \
      *(void **)&fn = find(#name, drm);                              \
      if (!fn) return missing;                                       \
      cached = fn;                                                   \
    }                                                                \
    return fn args;                                                  \
  }

VA_CALL(VAStatus, vaAcquireBufferHandle, (VADisplay dpy, VABufferID buf_id, VABufferInfo *buf_info),
        (dpy, buf_id, buf_info), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaBeginPicture, (VADisplay dpy, VAContextID context, VASurfaceID render_target),
        (dpy, context, render_target), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaCreateBuffer, (VADisplay dpy, VAContextID context, VABufferType type, unsigned int size, unsigned int num_elements, void *data, VABufferID *buf_id),
        (dpy, context, type, size, num_elements, data, buf_id), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaCreateConfig, (VADisplay dpy, VAProfile profile, VAEntrypoint entrypoint, VAConfigAttrib *attrib_list, int num_attribs, VAConfigID *config_id),
        (dpy, profile, entrypoint, attrib_list, num_attribs, config_id), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaCreateContext, (VADisplay dpy, VAConfigID config_id, int picture_width, int picture_height, int flag, VASurfaceID *render_targets, int num_render_targets, VAContextID *context),
        (dpy, config_id, picture_width, picture_height, flag, render_targets, num_render_targets, context), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaCreateImage, (VADisplay dpy, VAImageFormat *format, int width, int height, VAImage *image),
        (dpy, format, width, height, image), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaCreateSurfaces, (VADisplay dpy, unsigned int format, unsigned int width, unsigned int height, VASurfaceID *surfaces, unsigned int num_surfaces, VASurfaceAttrib *attrib_list, unsigned int num_attribs),
        (dpy, format, width, height, surfaces, num_surfaces, attrib_list, num_attribs), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaDeriveImage, (VADisplay dpy, VASurfaceID surface, VAImage *image),
        (dpy, surface, image), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaDestroyBuffer, (VADisplay dpy, VABufferID buffer_id),
        (dpy, buffer_id), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaDestroyConfig, (VADisplay dpy, VAConfigID config_id),
        (dpy, config_id), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaDestroyContext, (VADisplay dpy, VAContextID context),
        (dpy, context), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaDestroyImage, (VADisplay dpy, VAImageID image),
        (dpy, image), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaDestroySurfaces, (VADisplay dpy, VASurfaceID *surfaces, int num_surfaces),
        (dpy, surfaces, num_surfaces), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaEndPicture, (VADisplay dpy, VAContextID context),
        (dpy, context), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(const char *, vaEntrypointStr, (VAEntrypoint entrypoint),
        (entrypoint), 0, "libva is not installed")
VA_CALL(const char *, vaErrorStr, (VAStatus error_status),
        (error_status), 0, "libva is not installed")
VA_CALL(VAStatus, vaExportSurfaceHandle, (VADisplay dpy, VASurfaceID surface_id, uint32_t mem_type, uint32_t flags, void *descriptor),
        (dpy, surface_id, mem_type, flags, descriptor), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaGetConfigAttributes, (VADisplay dpy, VAProfile profile, VAEntrypoint entrypoint, VAConfigAttrib *attrib_list, int num_attribs),
        (dpy, profile, entrypoint, attrib_list, num_attribs), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VADisplay, vaGetDisplayDRM, (int fd),
        (fd), 1, NULL)
VA_CALL(VAStatus, vaGetImage, (VADisplay dpy, VASurfaceID surface, int x, int y, unsigned int width, unsigned int height, VAImageID image),
        (dpy, surface, x, y, width, height, image), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaInitialize, (VADisplay dpy, int *major_version, int *minor_version),
        (dpy, major_version, minor_version), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaMapBuffer, (VADisplay dpy, VABufferID buf_id, void **pbuf),
        (dpy, buf_id, pbuf), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
// The flags are hints; libva itself does the same for a driver without it.
VA_CALL(VAStatus, vaMapBuffer2, (VADisplay dpy, VABufferID buf_id, void **pbuf, uint32_t flags),
        (dpy, buf_id, pbuf, flags), 0, vaMapBuffer(dpy, buf_id, pbuf))
VA_CALL(int, vaMaxNumEntrypoints, (VADisplay dpy),
        (dpy), 0, 0)
VA_CALL(int, vaMaxNumImageFormats, (VADisplay dpy),
        (dpy), 0, 0)
VA_CALL(int, vaMaxNumProfiles, (VADisplay dpy),
        (dpy), 0, 0)
VA_CALL(const char *, vaProfileStr, (VAProfile profile),
        (profile), 0, "libva is not installed")
VA_CALL(VAStatus, vaPutImage, (VADisplay dpy, VASurfaceID surface, VAImageID image, int src_x, int src_y, unsigned int src_width, unsigned int src_height, int dest_x, int dest_y, unsigned int dest_width, unsigned int dest_height),
        (dpy, surface, image, src_x, src_y, src_width, src_height, dest_x, dest_y, dest_width, dest_height), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaQueryConfigEntrypoints, (VADisplay dpy, VAProfile profile, VAEntrypoint *entrypoint_list, int *num_entrypoints),
        (dpy, profile, entrypoint_list, num_entrypoints), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaQueryConfigProfiles, (VADisplay dpy, VAProfile *profile_list, int *num_profiles),
        (dpy, profile_list, num_profiles), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaQueryImageFormats, (VADisplay dpy, VAImageFormat *format_list, int *num_formats),
        (dpy, format_list, num_formats), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaQuerySurfaceAttributes, (VADisplay dpy, VAConfigID config, VASurfaceAttrib *attrib_list, unsigned int *num_attribs),
        (dpy, config, attrib_list, num_attribs), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(const char *, vaQueryVendorString, (VADisplay dpy),
        (dpy), 0, "libva is not installed")
VA_CALL(VAStatus, vaQueryVideoProcFilterCaps, (VADisplay dpy, VAContextID context, VAProcFilterType type, void *filter_caps, unsigned int *num_filter_caps),
        (dpy, context, type, filter_caps, num_filter_caps), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaQueryVideoProcFilters, (VADisplay dpy, VAContextID context, VAProcFilterType *filters, unsigned int *num_filters),
        (dpy, context, filters, num_filters), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaQueryVideoProcPipelineCaps, (VADisplay dpy, VAContextID context, VABufferID *filters, unsigned int num_filters, VAProcPipelineCaps *pipeline_caps),
        (dpy, context, filters, num_filters, pipeline_caps), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaReleaseBufferHandle, (VADisplay dpy, VABufferID buf_id),
        (dpy, buf_id), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaRenderPicture, (VADisplay dpy, VAContextID context, VABufferID *buffers, int num_buffers),
        (dpy, context, buffers, num_buffers), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaSetDriverName, (VADisplay dpy, char *driver_name),
        (dpy, driver_name), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAMessageCallback, vaSetErrorCallback, (VADisplay dpy, VAMessageCallback callback, void *user_context),
        (dpy, callback, user_context), 0, NULL)
VA_CALL(VAMessageCallback, vaSetInfoCallback, (VADisplay dpy, VAMessageCallback callback, void *user_context),
        (dpy, callback, user_context), 0, NULL)
VA_CALL(VAStatus, vaSyncBuffer, (VADisplay dpy, VABufferID buf_id, uint64_t timeout_ns),
        (dpy, buf_id, timeout_ns), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaSyncSurface, (VADisplay dpy, VASurfaceID render_target),
        (dpy, render_target), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaTerminate, (VADisplay dpy),
        (dpy), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
VA_CALL(VAStatus, vaUnmapBuffer, (VADisplay dpy, VABufferID buf_id),
        (dpy, buf_id), 0, VA_STATUS_ERROR_UNIMPLEMENTED)
