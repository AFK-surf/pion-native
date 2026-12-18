/* OpenGL ES 3.0 backend of the GPU bridge (Linux, Android): an offscreen EGL context per
 * device (Mesa's surfaceless platform when present, else the default display; no window
 * system needed), drawing into framebuffer objects.
 *
 * libEGL / libGLESv2 are loaded at run time (`dlopen`, kept loaded), never linked: a machine
 * without them gets `PION_GPU_E_UNSUPPORTED` from `pion_gpu_device_new` instead of a binary
 * that fails to start, and building needs no GL development headers (the few types and
 * constants used are declared below with their Khronos values).
 *
 * The context is made current on the calling thread in `pgb_enter` and released in
 * `pgb_leave`, so any thread may use any device (calls on one device are serialized by the
 * core). Whatever the thread had bound before (API, display, draw / read surfaces, context:
 * a host toolkit's own context) is saved in `pgb_enter` and made current again in
 * `pgb_leave`, so a call never unbinds a host context. The EGL display is initialized once per process and never terminated (terminating
 * it would destroy the contexts of every other device on it).
 *
 * Top-left origin: the vertex shader is wrapped so that it negates `gl_Position.y` after the
 * user's `main`, which makes framebuffer row 0 (GL window y = 0) the top of the image, like
 * Metal: `glReadPixels` rows are already top-down, a render target sampled as a texture has
 * v = 0 at its top, `gl_FragCoord` starts at the top-left, and viewport / scissor rectangles
 * given from the top-left are GL window rectangles as they are. The flip reverses winding, so
 * the front face is swapped. */
#if defined(__linux__) || defined(__ANDROID__)

#define _GNU_SOURCE 1

#include "pion_gpu_backend.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Khronos types and constants (values from the EGL 1.5 / GLES 3.0 registries) ---- */
typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLContext;
typedef void *EGLSurface;
typedef int32_t EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;

#define EGL_FALSE 0
#define EGL_NONE 0x3038
#define EGL_ALPHA_SIZE 0x3021
#define EGL_BLUE_SIZE 0x3022
#define EGL_GREEN_SIZE 0x3023
#define EGL_RED_SIZE 0x3024
#define EGL_SURFACE_TYPE 0x3033
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_PBUFFER_BIT 0x0001
#define EGL_OPENGL_ES3_BIT 0x0040
#define EGL_EXTENSIONS 0x3055
#define EGL_HEIGHT 0x3056
#define EGL_WIDTH 0x3057
#define EGL_OPENGL_ES_API 0x30A0
#define EGL_DRAW 0x3059
#define EGL_READ 0x305A
#define EGL_CONTEXT_CLIENT_VERSION 0x3098
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD

typedef unsigned int GLenum;
typedef unsigned int GLuint;
typedef unsigned int GLbitfield;
typedef int GLint;
typedef int GLsizei;
typedef float GLfloat;
typedef unsigned char GLboolean;
typedef unsigned char GLubyte;
typedef char GLchar;
typedef intptr_t GLintptr;
typedef intptr_t GLsizeiptr;

#define GL_NO_ERROR 0
#define GL_NONE 0
#define GL_ZERO 0
#define GL_ONE 1
#define GL_POINTS 0x0000
#define GL_LINES 0x0001
#define GL_TRIANGLES 0x0004
#define GL_DEPTH_BUFFER_BIT 0x00000100
#define GL_STENCIL_BUFFER_BIT 0x00000400
#define GL_COLOR_BUFFER_BIT 0x00004000
#define GL_NEVER 0x0200
#define GL_SRC_COLOR 0x0300
#define GL_ONE_MINUS_SRC_COLOR 0x0301
#define GL_SRC_ALPHA 0x0302
#define GL_ONE_MINUS_SRC_ALPHA 0x0303
#define GL_DST_ALPHA 0x0304
#define GL_ONE_MINUS_DST_ALPHA 0x0305
#define GL_DST_COLOR 0x0306
#define GL_ONE_MINUS_DST_COLOR 0x0307
#define GL_FRONT 0x0404
#define GL_BACK 0x0405
#define GL_OUT_OF_MEMORY 0x0505
#define GL_CW 0x0900
#define GL_CCW 0x0901
#define GL_CULL_FACE 0x0B44
#define GL_DEPTH_TEST 0x0B71
#define GL_DITHER 0x0BD0
#define GL_BLEND 0x0BE2
#define GL_SCISSOR_TEST 0x0C11
#define GL_UNPACK_ALIGNMENT 0x0CF5
#define GL_PACK_ALIGNMENT 0x0D05
#define GL_MAX_TEXTURE_SIZE 0x0D33
#define GL_TEXTURE_2D 0x0DE1
#define GL_UNSIGNED_BYTE 0x1401
#define GL_UNSIGNED_SHORT 0x1403
#define GL_UNSIGNED_INT 0x1405
#define GL_FLOAT 0x1406
#define GL_HALF_FLOAT 0x140B
#define GL_RGBA 0x1908
#define GL_DEPTH_COMPONENT 0x1902
#define GL_POLYGON_OFFSET_FILL 0x8037
#define GL_DEPTH_STENCIL 0x84F9
#define GL_UNSIGNED_INT_24_8 0x84FA
#define GL_DEPTH_ATTACHMENT 0x8D00
#define GL_VERSION 0x1F02
#define GL_RENDERER 0x1F01
#define GL_NEAREST 0x2600
#define GL_LINEAR 0x2601
#define GL_NEAREST_MIPMAP_NEAREST 0x2700
#define GL_LINEAR_MIPMAP_NEAREST 0x2701
#define GL_NEAREST_MIPMAP_LINEAR 0x2702
#define GL_LINEAR_MIPMAP_LINEAR 0x2703
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_REPEAT 0x2901
#define GL_FUNC_ADD 0x8006
#define GL_MIN 0x8007
#define GL_MAX 0x8008
#define GL_FUNC_SUBTRACT 0x800A
#define GL_FUNC_REVERSE_SUBTRACT 0x800B
#define GL_RGBA8 0x8058
#define GL_SAMPLES 0x80A9
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_DEPTH_STENCIL_ATTACHMENT 0x821A
#define GL_NUM_EXTENSIONS 0x821D
#define GL_RG 0x8227
#define GL_RG16F 0x822F
#define GL_MIRRORED_REPEAT 0x8370
#define GL_TEXTURE0 0x84C0
#define GL_RGBA32F 0x8814
#define GL_RGBA16F 0x881A
#define GL_TEXTURE_COMPARE_MODE 0x884C
#define GL_TEXTURE_COMPARE_FUNC 0x884D
#define GL_COMPARE_REF_TO_TEXTURE 0x884E
#define GL_ARRAY_BUFFER 0x8892
#define GL_ELEMENT_ARRAY_BUFFER 0x8893
#define GL_STATIC_DRAW 0x88E4
#define GL_DYNAMIC_DRAW 0x88E8
#define GL_DEPTH24_STENCIL8 0x88F0
#define GL_UNIFORM_BUFFER 0x8A11
#define GL_UNIFORM_BLOCK_DATA_SIZE 0x8A40
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_INFO_LOG_LENGTH 0x8B84
#define GL_SRGB8_ALPHA8 0x8C43
#define GL_READ_FRAMEBUFFER 0x8CA8
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#define GL_DEPTH_COMPONENT32F 0x8CAC
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_FRAMEBUFFER 0x8D40
#define GL_RENDERBUFFER 0x8D41
#define GL_COPY_WRITE_BUFFER 0x8F37
#define GL_INVALID_INDEX 0xFFFFFFFFu

/* ---- Loaded entry points ---- */
#define PG_EGL_FUNCS(X)                                                                   \
  X(EGLDisplay, eglGetDisplay, (void *))                                                  \
  X(EGLBoolean, eglInitialize, (EGLDisplay, EGLint *, EGLint *))                          \
  X(const char *, eglQueryString, (EGLDisplay, EGLint))                                   \
  X(EGLBoolean, eglBindAPI, (EGLenum))                                                    \
  X(EGLBoolean, eglChooseConfig, (EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *)) \
  X(EGLContext, eglCreateContext, (EGLDisplay, EGLConfig, EGLContext, const EGLint *))    \
  X(EGLBoolean, eglDestroyContext, (EGLDisplay, EGLContext))                              \
  X(EGLSurface, eglCreatePbufferSurface, (EGLDisplay, EGLConfig, const EGLint *))         \
  X(EGLBoolean, eglDestroySurface, (EGLDisplay, EGLSurface))                              \
  X(EGLBoolean, eglMakeCurrent, (EGLDisplay, EGLSurface, EGLSurface, EGLContext))         \
  X(EGLint, eglGetError, (void))                                                          \
  X(EGLenum, eglQueryAPI, (void))                                                         \
  X(EGLDisplay, eglGetCurrentDisplay, (void))                                             \
  X(EGLSurface, eglGetCurrentSurface, (EGLint))                                           \
  X(EGLContext, eglGetCurrentContext, (void))                                             \
  X(void *, eglGetProcAddress, (const char *))

#define PG_GL_FUNCS(X)                                                                    \
  X(GLenum, glGetError, (void))                                                           \
  X(const GLubyte *, glGetString, (GLenum))                                               \
  X(const GLubyte *, glGetStringi, (GLenum, GLuint))                                      \
  X(void, glGetIntegerv, (GLenum, GLint *))                                               \
  X(void, glGetInternalformativ, (GLenum, GLenum, GLenum, GLsizei, GLint *))              \
  X(void, glGenBuffers, (GLsizei, GLuint *))                                              \
  X(void, glDeleteBuffers, (GLsizei, const GLuint *))                                     \
  X(void, glBindBuffer, (GLenum, GLuint))                                                 \
  X(void, glBufferData, (GLenum, GLsizeiptr, const void *, GLenum))                       \
  X(void, glBufferSubData, (GLenum, GLintptr, GLsizeiptr, const void *))                  \
  X(void, glBindBufferBase, (GLenum, GLuint, GLuint))                                     \
  X(void, glGenTextures, (GLsizei, GLuint *))                                             \
  X(void, glDeleteTextures, (GLsizei, const GLuint *))                                    \
  X(void, glBindTexture, (GLenum, GLuint))                                                \
  X(void, glTexStorage2D, (GLenum, GLsizei, GLenum, GLsizei, GLsizei))                    \
  X(void, glTexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *)) \
  X(void, glGenerateMipmap, (GLenum))                                                     \
  X(void, glActiveTexture, (GLenum))                                                      \
  X(void, glPixelStorei, (GLenum, GLint))                                                 \
  X(void, glGenSamplers, (GLsizei, GLuint *))                                             \
  X(void, glDeleteSamplers, (GLsizei, const GLuint *))                                    \
  X(void, glSamplerParameteri, (GLuint, GLenum, GLint))                                   \
  X(void, glBindSampler, (GLuint, GLuint))                                                \
  X(void, glGenFramebuffers, (GLsizei, GLuint *))                                         \
  X(void, glDeleteFramebuffers, (GLsizei, const GLuint *))                                \
  X(void, glBindFramebuffer, (GLenum, GLuint))                                            \
  X(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint))                \
  X(void, glFramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint))                    \
  X(GLenum, glCheckFramebufferStatus, (GLenum))                                           \
  X(void, glGenRenderbuffers, (GLsizei, GLuint *))                                        \
  X(void, glDeleteRenderbuffers, (GLsizei, const GLuint *))                               \
  X(void, glBindRenderbuffer, (GLenum, GLuint))                                           \
  X(void, glRenderbufferStorageMultisample, (GLenum, GLsizei, GLenum, GLsizei, GLsizei))  \
  X(void, glBlitFramebuffer, (GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum)) \
  X(GLuint, glCreateShader, (GLenum))                                                     \
  X(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *))        \
  X(void, glCompileShader, (GLuint))                                                      \
  X(void, glGetShaderiv, (GLuint, GLenum, GLint *))                                       \
  X(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                     \
  X(void, glDeleteShader, (GLuint))                                                       \
  X(GLuint, glCreateProgram, (void))                                                      \
  X(void, glAttachShader, (GLuint, GLuint))                                               \
  X(void, glLinkProgram, (GLuint))                                                        \
  X(void, glGetProgramiv, (GLuint, GLenum, GLint *))                                      \
  X(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                    \
  X(void, glDeleteProgram, (GLuint))                                                      \
  X(void, glUseProgram, (GLuint))                                                         \
  X(GLuint, glGetUniformBlockIndex, (GLuint, const GLchar *))                             \
  X(void, glUniformBlockBinding, (GLuint, GLuint, GLuint))                                \
  X(void, glGetActiveUniformBlockiv, (GLuint, GLuint, GLenum, GLint *))                   \
  X(GLint, glGetUniformLocation, (GLuint, const GLchar *))                                \
  X(void, glUniform1i, (GLint, GLint))                                                    \
  X(void, glGenVertexArrays, (GLsizei, GLuint *))                                         \
  X(void, glDeleteVertexArrays, (GLsizei, const GLuint *))                                \
  X(void, glBindVertexArray, (GLuint))                                                    \
  X(void, glEnableVertexAttribArray, (GLuint))                                            \
  X(void, glDisableVertexAttribArray, (GLuint))                                           \
  X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *)) \
  X(void, glVertexAttribIPointer, (GLuint, GLint, GLenum, GLsizei, const void *))         \
  X(void, glVertexAttribDivisor, (GLuint, GLuint))                                        \
  X(void, glDrawArraysInstanced, (GLenum, GLint, GLsizei, GLsizei))                       \
  X(void, glDrawElementsInstanced, (GLenum, GLsizei, GLenum, const void *, GLsizei))      \
  X(void, glDrawBuffers, (GLsizei, const GLenum *))                                       \
  X(void, glReadBuffer, (GLenum))                                                         \
  X(void, glPolygonOffset, (GLfloat, GLfloat))                                            \
  X(void, glDrawArrays, (GLenum, GLint, GLsizei))                                         \
  X(void, glDrawElements, (GLenum, GLsizei, GLenum, const void *))                        \
  X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                                   \
  X(void, glScissor, (GLint, GLint, GLsizei, GLsizei))                                    \
  X(void, glEnable, (GLenum))                                                             \
  X(void, glDisable, (GLenum))                                                            \
  X(void, glCullFace, (GLenum))                                                           \
  X(void, glFrontFace, (GLenum))                                                          \
  X(void, glDepthFunc, (GLenum))                                                          \
  X(void, glDepthMask, (GLboolean))                                                       \
  X(void, glColorMask, (GLboolean, GLboolean, GLboolean, GLboolean))                      \
  X(void, glBlendFuncSeparate, (GLenum, GLenum, GLenum, GLenum))                          \
  X(void, glBlendEquationSeparate, (GLenum, GLenum))                                      \
  X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))                             \
  X(void, glClearDepthf, (GLfloat))                                                       \
  X(void, glClear, (GLbitfield))                                                          \
  X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))         \
  X(void, glFinish, (void))

typedef struct pg_gl {
#define PG_FIELD(ret, name, args) ret(*name) args;
  PG_EGL_FUNCS(PG_FIELD)
  PG_GL_FUNCS(PG_FIELD)
#undef PG_FIELD
  EGLDisplay (*eglGetPlatformDisplayEXT)(EGLenum, void *, const EGLint *);
} pg_gl;

static pthread_mutex_t g_init_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_init_state; /* 0: not tried, 1: ready, -1: failed */
static char g_init_err[256];
static pg_gl g_gl;
static EGLDisplay g_dpy;
static int g_surfaceless_ctx; /* EGL_KHR_surfaceless_context */

#define GL (&g_gl)

/* What the calling thread had bound before a call (a host's own EGL context, e.g. a UI
 * toolkit drawing on the same thread): put back exactly when the call returns. */
typedef struct egl_saved {
  EGLenum api;
  EGLDisplay dpy;
  EGLSurface draw, read;
  EGLContext ctx;
} egl_saved;

typedef struct gb_device {
  EGLContext ctx;
  EGLSurface surf; /* 1x1 pbuffer, or NULL when surfaceless */
  EGLConfig cfg;
  int current;     /* between pgb_enter and pgb_leave */
  egl_saved saved; /* the thread's bindings at pgb_enter (calls on a device are serialized) */
} gb_device;

typedef struct gb_buffer {
  GLuint id;
} gb_buffer;

typedef struct gb_texture {
  GLuint id;
} gb_texture;

typedef struct gb_sampler {
  GLuint id;
} gb_sampler;

typedef struct gb_rt {
  GLuint fbo;       /* single-sample framebuffer: color texture (+ depth) */
  GLuint msaa_fbo;  /* samples > 1: multisampled renderbuffers, resolved into fbo */
  GLuint msaa_color, depth; /* renderbuffers */
  int w, h, samples, has_depth, has_color;
  gb_texture color;
  gb_texture dtex;  /* single-sample depth: a sampleable depth texture */
} gb_rt;

typedef struct gb_pipeline {
  GLuint prog, vao;
  int n_attrs;
  pgb_attr attrs[PION_GPU_MAX_ATTRS];
  int n_streams;
  int stream_stride[PION_GPU_MAX_VERTEX_BUFFERS];
  int stream_step[PION_GPU_MAX_VERTEX_BUFFERS];
  int n_tb;
  int tb_tex[PION_GPU_MAX_TEXTURE_BINDINGS], tb_samp[PION_GPU_MAX_TEXTURE_BINDINGS];
  GLenum mode;
  int cull_mode, front_face, depth_test, depth_write, depth_compare;
  int blend_enabled, src_rgb, dst_rgb, op_rgb, src_alpha, dst_alpha, op_alpha;
  int polygon_offset;
  float offset_factor, offset_units;
} gb_pipeline;

const char *pgb_backend_name(void) { return "gles3"; }

static int has_ext(const char *list, const char *name) {
  if (!list) {
    return 0;
  }
  size_t n = strlen(name);
  for (const char *p = list; (p = strstr(p, name)) != NULL; p += n) {
    if ((p == list || p[-1] == ' ') && (p[n] == ' ' || p[n] == 0)) {
      return 1;
    }
  }
  return 0;
}

static int load_sym(void *lib, const char *name, void *slot) {
  void *p = lib ? dlsym(lib, name) : NULL;
  if (!p && g_gl.eglGetProcAddress) {
    p = g_gl.eglGetProcAddress(name);
  }
  memcpy(slot, &p, sizeof p);
  return p != NULL;
}

static void init_once(void) {
#if defined(__ANDROID__)
  const char *egl_names[] = {"libEGL.so", NULL};
  const char *gles_names[] = {"libGLESv3.so", "libGLESv2.so", NULL};
#else
  const char *egl_names[] = {"libEGL.so.1", "libEGL.so", NULL};
  const char *gles_names[] = {"libGLESv2.so.2", "libGLESv2.so", NULL};
#endif
  void *egl = NULL, *gles = NULL;
  for (int i = 0; !egl && egl_names[i]; i++) {
    egl = dlopen(egl_names[i], RTLD_NOW | RTLD_LOCAL);
  }
  for (int i = 0; !gles && gles_names[i]; i++) {
    gles = dlopen(gles_names[i], RTLD_NOW | RTLD_LOCAL);
  }
  if (!egl || !gles) {
    snprintf(g_init_err, sizeof g_init_err, "OpenGL ES 3 unavailable: cannot load %s",
             !egl ? "libEGL" : "libGLESv2");
    g_init_state = -1;
    return;
  }
  /* Both stay loaded for the life of the process. */
  const char *missing = NULL;
#define PG_LOAD_EGL(ret, name, args) \
  if (!load_sym(egl, #name, &g_gl.name) && !missing) missing = #name;
  PG_EGL_FUNCS(PG_LOAD_EGL)
#undef PG_LOAD_EGL
#define PG_LOAD_GL(ret, name, args) \
  if (!load_sym(gles, #name, &g_gl.name) && !missing) missing = #name;
  PG_GL_FUNCS(PG_LOAD_GL)
#undef PG_LOAD_GL
  if (missing) {
    snprintf(g_init_err, sizeof g_init_err, "OpenGL ES 3 unavailable: missing %s", missing);
    g_init_state = -1;
    return;
  }
  const char *client = g_gl.eglQueryString(NULL, EGL_EXTENSIONS); /* EGL_NO_DISPLAY */
  g_dpy = NULL;
  if (has_ext(client, "EGL_MESA_platform_surfaceless") &&
      (has_ext(client, "EGL_EXT_platform_base") || has_ext(client, "EGL_KHR_platform_base"))) {
    load_sym(NULL, "eglGetPlatformDisplayEXT", &g_gl.eglGetPlatformDisplayEXT);
    if (g_gl.eglGetPlatformDisplayEXT) {
      g_dpy = g_gl.eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
      if (g_dpy && !g_gl.eglInitialize(g_dpy, NULL, NULL)) {
        g_dpy = NULL;
      }
    }
  }
  if (!g_dpy) {
    g_dpy = g_gl.eglGetDisplay(NULL); /* EGL_DEFAULT_DISPLAY */
    if (g_dpy && !g_gl.eglInitialize(g_dpy, NULL, NULL)) {
      g_dpy = NULL;
    }
  }
  if (!g_dpy) {
    snprintf(g_init_err, sizeof g_init_err, "OpenGL ES 3 unavailable: no EGL display (0x%x)",
             (unsigned)g_gl.eglGetError());
    g_init_state = -1;
    return;
  }
  g_surfaceless_ctx = has_ext(g_gl.eglQueryString(g_dpy, EGL_EXTENSIONS), "EGL_KHR_surfaceless_context");
  g_init_state = 1;
}

static void drain_gl_errors(void) {
  for (int i = 0; i < 32 && GL->glGetError() != GL_NO_ERROR; i++) {
  }
}

static int gl_status(char **err, const char *what) {
  GLenum e = GL->glGetError();
  if (e == GL_NO_ERROR) {
    return PION_GPU_OK;
  }
  drain_gl_errors();
  if (e == GL_OUT_OF_MEMORY) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  if (err && !*err) {
    char buf[96];
    snprintf(buf, sizeof buf, "GL error 0x%04x in %s", (unsigned)e, what);
    pgb_set_err(err, buf);
  }
  return PION_GPU_E_IO;
}

static int ext_supported(const char *name) {
  GLint n = 0;
  GL->glGetIntegerv(GL_NUM_EXTENSIONS, &n);
  for (GLint i = 0; i < n; i++) {
    const GLubyte *e = GL->glGetStringi(0x1F03 /* GL_EXTENSIONS */, (GLuint)i);
    if (e && !strcmp((const char *)e, name)) {
      return 1;
    }
  }
  return 0;
}

static int max_samples_for(GLenum fmt) {
  GLint s[16] = {0};
  GL->glGetInternalformativ(GL_RENDERBUFFER, fmt, GL_SAMPLES, 16, s);
  return s[0];
}

/* The calling thread's current API and bindings (`eglGetCurrent*` answer for the bound API). */
static void egl_save(egl_saved *sv) {
  sv->api = GL->eglQueryAPI();
  sv->dpy = GL->eglGetCurrentDisplay();
  sv->draw = GL->eglGetCurrentSurface(EGL_DRAW);
  sv->read = GL->eglGetCurrentSurface(EGL_READ);
  sv->ctx = GL->eglGetCurrentContext();
}

/* Puts back what `egl_save` saw: the host's context and surfaces when it had one (nothing
 * current otherwise, as before the call), then its bound API. A failure is reported, never
 * swallowed: when the host's context cannot be made current again, the device's context is
 * released anyway (never left current on the thread) and the call fails `DEVICE_LOST`. */
static int egl_restore(const egl_saved *sv) {
  int ok = 1;
  if (sv->ctx) {
    if (sv->api) {
      ok = GL->eglBindAPI(sv->api) != EGL_FALSE;
    }
    if (!GL->eglMakeCurrent(sv->dpy, sv->draw, sv->read, sv->ctx)) {
      ok = 0;
      /* Do not leave the device's context bound to a thread whose host context is gone. */
      if (GL->eglBindAPI(EGL_OPENGL_ES_API)) {
        (void)GL->eglMakeCurrent(g_dpy, NULL, NULL, NULL); /* best effort; already failing */
      }
    }
  } else {
    ok = GL->eglMakeCurrent(g_dpy, NULL, NULL, NULL) != EGL_FALSE;
    if (sv->api && !GL->eglBindAPI(sv->api)) {
      ok = 0;
    }
  }
  return ok ? PION_GPU_OK : PION_GPU_E_DEVICE_LOST;
}

int pgb_device_new(void **out, pgb_caps *caps, char **err) {
  pthread_mutex_lock(&g_init_lock);
  if (g_init_state == 0) {
    init_once();
  }
  int st = g_init_state;
  pthread_mutex_unlock(&g_init_lock);
  if (st < 0) {
    pgb_set_err(err, g_init_err);
    return PION_GPU_E_UNSUPPORTED;
  }
  gb_device *d = (gb_device *)calloc(1, sizeof *d);
  if (!d) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  const EGLint cfg_attrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE,
                              g_surfaceless_ctx ? 0 : EGL_PBUFFER_BIT, EGL_NONE};
  EGLint n = 0;
  if (!GL->eglChooseConfig(g_dpy, cfg_attrs, &d->cfg, 1, &n) || n < 1) {
    free(d);
    pgb_set_err(err, "OpenGL ES 3 unavailable: no EGL config");
    return PION_GPU_E_UNSUPPORTED;
  }
  /* eglCreateContext creates a context of the thread's bound API: bind GLES for it only. */
  const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
  EGLenum api = GL->eglQueryAPI();
  d->ctx = GL->eglBindAPI(EGL_OPENGL_ES_API) ? GL->eglCreateContext(g_dpy, d->cfg, NULL, ctx_attrs)
                                             : NULL;
  if (api && api != EGL_OPENGL_ES_API && !GL->eglBindAPI(api)) {
    if (d->ctx) {
      GL->eglDestroyContext(g_dpy, d->ctx);
    }
    free(d);
    pgb_set_err(err, "OpenGL ES 3 unavailable: cannot restore the thread's bound EGL API");
    return PION_GPU_E_UNSUPPORTED;
  }
  if (!d->ctx) {
    char buf[96];
    snprintf(buf, sizeof buf, "OpenGL ES 3 unavailable: eglCreateContext failed (0x%x)",
             (unsigned)GL->eglGetError());
    free(d);
    pgb_set_err(err, buf);
    return PION_GPU_E_UNSUPPORTED;
  }
  if (!g_surfaceless_ctx) {
    const EGLint pb[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    d->surf = GL->eglCreatePbufferSurface(g_dpy, d->cfg, pb);
    if (!d->surf) {
      GL->eglDestroyContext(g_dpy, d->ctx);
      free(d);
      pgb_set_err(err, "OpenGL ES 3 unavailable: eglCreatePbufferSurface failed");
      return PION_GPU_E_UNSUPPORTED;
    }
  }
  if (pgb_enter(d) != PION_GPU_OK) {
    pgb_device_free(d);
    pgb_set_err(err, "OpenGL ES 3 unavailable: eglMakeCurrent failed");
    return PION_GPU_E_UNSUPPORTED;
  }
  const char *ver = (const char *)GL->glGetString(GL_VERSION);
  if (!ver || strncmp(ver, "OpenGL ES 3", 11) != 0) {
    (void)pgb_leave(d); /* failing already */
    pgb_device_free(d);
    pgb_set_err(err, "OpenGL ES 3 unavailable: context is not OpenGL ES 3.x");
    return PION_GPU_E_UNSUPPORTED;
  }
  GLint mt = 0;
  GL->glGetIntegerv(GL_MAX_TEXTURE_SIZE, &mt);
  caps->max_texture_dim = mt;
  caps->float_targets =
      ext_supported("GL_EXT_color_buffer_float") || ext_supported("GL_EXT_color_buffer_half_float");
  caps->float_msaa = caps->float_targets && max_samples_for(GL_RG16F) >= 4 &&
                     max_samples_for(GL_RGBA16F) >= 4;
  caps->msaa_4x = max_samples_for(GL_RGBA8) >= 4 ? 1 : 0;
  caps->depth_resolve_4x = caps->msaa_4x;
  caps->bgra8_targets = 0;
  drain_gl_errors();
  if (pgb_leave(d) != PION_GPU_OK) {
    pgb_device_free(d);
    pgb_set_err(err, "OpenGL ES 3: cannot restore the thread's EGL bindings");
    return PION_GPU_E_DEVICE_LOST;
  }
  *out = d;
  return PION_GPU_OK;
}

void pgb_device_free(void *dev) {
  gb_device *d = (gb_device *)dev;
  if (d->surf) {
    GL->eglDestroySurface(g_dpy, d->surf);
  }
  GL->eglDestroyContext(g_dpy, d->ctx);
  free(d);
}

/* Saves the calling thread's EGL bindings, then makes this device's context current; the
 * bindings are restored by `pgb_leave`, or here when the switch fails. A host context on the
 * thread is never left unbound (switching contexts flushes it, as EGL specifies). */
int pgb_enter(void *dev) {
  gb_device *d = (gb_device *)dev;
  egl_save(&d->saved);
  if (!GL->eglBindAPI(EGL_OPENGL_ES_API) ||
      !GL->eglMakeCurrent(g_dpy, d->surf, d->surf, d->ctx)) {
    (void)egl_restore(&d->saved); /* the call fails DEVICE_LOST either way */
    return PION_GPU_E_DEVICE_LOST;
  }
  d->current = 1;
  drain_gl_errors();
  return PION_GPU_OK;
}

int pgb_leave(void *dev) {
  gb_device *d = (gb_device *)dev;
  d->current = 0;
  return egl_restore(&d->saved);
}

/* ---- Buffers ---- */

int pgb_buffer_new(void *dev, int usage, const void *data, size_t len, void **out) {
  (void)dev;
  gb_buffer *b = (gb_buffer *)calloc(1, sizeof *b);
  if (!b) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  GL->glGenBuffers(1, &b->id);
  GL->glBindBuffer(GL_COPY_WRITE_BUFFER, b->id);
  GL->glBufferData(GL_COPY_WRITE_BUFFER, (GLsizeiptr)len, data,
                   usage == PION_GPU_BUF_UNIFORM ? GL_DYNAMIC_DRAW : GL_STATIC_DRAW);
  GL->glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
  int rc = gl_status(NULL, "glBufferData");
  if (rc != PION_GPU_OK) {
    GL->glDeleteBuffers(1, &b->id);
    free(b);
    return rc;
  }
  *out = b;
  return PION_GPU_OK;
}

int pgb_buffer_write(void *dev, void *buf, size_t offset, const void *data, size_t len) {
  (void)dev;
  gb_buffer *b = (gb_buffer *)buf;
  GL->glBindBuffer(GL_COPY_WRITE_BUFFER, b->id);
  GL->glBufferSubData(GL_COPY_WRITE_BUFFER, (GLintptr)offset, (GLsizeiptr)len, data);
  GL->glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
  return gl_status(NULL, "glBufferSubData");
}

void pgb_buffer_free(void *dev, void *buf) {
  gb_buffer *b = (gb_buffer *)buf;
  if (((gb_device *)dev)->current) {
    GL->glDeleteBuffers(1, &b->id);
  }
  free(b);
}

/* ---- Textures and samplers ---- */

static void fmt_gl(int fmt, GLenum *ifmt, GLenum *f, GLenum *type, int *bpp) {
  switch (fmt) {
    case PION_GPU_FMT_RGBA8_UNORM_SRGB:
      *ifmt = GL_SRGB8_ALPHA8, *f = GL_RGBA, *type = GL_UNSIGNED_BYTE, *bpp = 4;
      break;
    case PION_GPU_FMT_RG16_FLOAT:
      *ifmt = GL_RG16F, *f = GL_RG, *type = GL_HALF_FLOAT, *bpp = 4;
      break;
    case PION_GPU_FMT_RGBA16_FLOAT:
      *ifmt = GL_RGBA16F, *f = GL_RGBA, *type = GL_HALF_FLOAT, *bpp = 8;
      break;
    case PION_GPU_FMT_RGBA32_FLOAT:
      *ifmt = GL_RGBA32F, *f = GL_RGBA, *type = GL_FLOAT, *bpp = 16;
      break;
    case PION_GPU_FMT_DEPTH24_STENCIL8:
      *ifmt = GL_DEPTH24_STENCIL8, *f = GL_DEPTH_STENCIL, *type = GL_UNSIGNED_INT_24_8, *bpp = 4;
      break;
    case PION_GPU_FMT_DEPTH32_FLOAT:
      *ifmt = GL_DEPTH_COMPONENT32F, *f = GL_DEPTH_COMPONENT, *type = GL_FLOAT, *bpp = 4;
      break;
    default:
      *ifmt = GL_RGBA8, *f = GL_RGBA, *type = GL_UNSIGNED_BYTE, *bpp = 4;
      break;
  }
}

static int mip_levels(int w, int h) {
  int m = w > h ? w : h, n = 1;
  while (m > 1) {
    m >>= 1;
    n++;
  }
  return n;
}

int pgb_texture_new(void *dev, int w, int h, int fmt, int mipmaps, const void *data, void **out,
                    char **err) {
  (void)dev;
  GLenum ifmt, f, type;
  int bpp;
  fmt_gl(fmt, &ifmt, &f, &type, &bpp);
  void *zero = NULL;
  if (!data) {
    zero = calloc((size_t)w * (size_t)h, (size_t)bpp);
    if (!zero) {
      return PION_GPU_E_OUT_OF_MEMORY;
    }
    data = zero;
  }
  gb_texture *t = (gb_texture *)calloc(1, sizeof *t);
  if (!t) {
    free(zero);
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  GL->glGenTextures(1, &t->id);
  GL->glActiveTexture(GL_TEXTURE0);
  GL->glBindTexture(GL_TEXTURE_2D, t->id);
  GL->glTexStorage2D(GL_TEXTURE_2D, mipmaps ? mip_levels(w, h) : 1, ifmt, w, h);
  GL->glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  GL->glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, f, type, data);
  int rc = gl_status(err, "texture upload");
  if (rc == PION_GPU_OK && mipmaps) {
    GL->glGenerateMipmap(GL_TEXTURE_2D);
    GLenum e = GL->glGetError();
    if (e != GL_NO_ERROR) {
      drain_gl_errors();
      if (e == GL_OUT_OF_MEMORY) {
        rc = PION_GPU_E_OUT_OF_MEMORY;
      } else {
        pgb_set_err(err, "mipmap generation is not supported for this format on this device");
        rc = PION_GPU_E_UNSUPPORTED;
      }
    }
  }
  GL->glBindTexture(GL_TEXTURE_2D, 0);
  free(zero);
  if (rc != PION_GPU_OK) {
    GL->glDeleteTextures(1, &t->id);
    free(t);
    return rc;
  }
  *out = t;
  return PION_GPU_OK;
}

void pgb_texture_free(void *dev, void *tex) {
  gb_texture *t = (gb_texture *)tex;
  if (((gb_device *)dev)->current) {
    GL->glDeleteTextures(1, &t->id);
  }
  free(t);
}

int pgb_texture_generate_mipmaps(void *dev, void *tex, char **err) {
  (void)dev;
  GL->glActiveTexture(GL_TEXTURE0);
  GL->glBindTexture(GL_TEXTURE_2D, ((gb_texture *)tex)->id);
  GL->glGenerateMipmap(GL_TEXTURE_2D);
  GLenum e = GL->glGetError();
  GL->glBindTexture(GL_TEXTURE_2D, 0);
  if (e == GL_NO_ERROR) {
    return PION_GPU_OK;
  }
  drain_gl_errors();
  if (e == GL_OUT_OF_MEMORY) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  pgb_set_err(err, "mipmap generation is not supported for this format on this device");
  return PION_GPU_E_UNSUPPORTED;
}

static GLint wrap_gl(int m) {
  return m == PION_GPU_ADDR_REPEAT ? GL_REPEAT : m == PION_GPU_ADDR_MIRROR ? GL_MIRRORED_REPEAT
                                                                          : GL_CLAMP_TO_EDGE;
}

/* GL_NEVER .. GL_ALWAYS are 0x0200 .. 0x0207 in the order of `CompareFunc` from `Never`. */
static GLenum cmp_gl(int c) {
  if (c < PION_GPU_CMP_NEVER || c > PION_GPU_CMP_ALWAYS) {
    c = PION_GPU_CMP_ALWAYS;
  }
  return (GLenum)(GL_NEVER + (c - PION_GPU_CMP_NEVER));
}

static GLint min_filter_gl(int f) {
  switch (f) {
    case PION_GPU_FILTER_NEAREST:
      return GL_NEAREST;
    case PION_GPU_FILTER_LINEAR:
      return GL_LINEAR;
    case PION_GPU_FILTER_NEAREST_MIPMAP_NEAREST:
      return GL_NEAREST_MIPMAP_NEAREST;
    case PION_GPU_FILTER_LINEAR_MIPMAP_NEAREST:
      return GL_LINEAR_MIPMAP_NEAREST;
    case PION_GPU_FILTER_NEAREST_MIPMAP_LINEAR:
      return GL_NEAREST_MIPMAP_LINEAR;
    default:
      return GL_LINEAR_MIPMAP_LINEAR;
  }
}

int pgb_sampler_new(void *dev, const pgb_sampler_desc *sd, void **out) {
  (void)dev;
  gb_sampler *s = (gb_sampler *)calloc(1, sizeof *s);
  if (!s) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  GL->glGenSamplers(1, &s->id);
  GL->glSamplerParameteri(s->id, GL_TEXTURE_WRAP_S, wrap_gl(sd->wrap_s));
  GL->glSamplerParameteri(s->id, GL_TEXTURE_WRAP_T, wrap_gl(sd->wrap_t));
  GL->glSamplerParameteri(s->id, GL_TEXTURE_MAG_FILTER,
                          sd->mag == PION_GPU_FILTER_NEAREST ? GL_NEAREST : GL_LINEAR);
  GL->glSamplerParameteri(s->id, GL_TEXTURE_MIN_FILTER, min_filter_gl(sd->min));
  if (sd->compare != PION_GPU_CMP_NONE) {
    GL->glSamplerParameteri(s->id, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
    GL->glSamplerParameteri(s->id, GL_TEXTURE_COMPARE_FUNC, (GLint)cmp_gl(sd->compare));
  }
  int rc = gl_status(NULL, "sampler");
  if (rc != PION_GPU_OK) {
    GL->glDeleteSamplers(1, &s->id);
    free(s);
    return rc;
  }
  *out = s;
  return PION_GPU_OK;
}

void pgb_sampler_free(void *dev, void *samp) {
  gb_sampler *s = (gb_sampler *)samp;
  if (((gb_device *)dev)->current) {
    GL->glDeleteSamplers(1, &s->id);
  }
  free(s);
}

/* ---- Render targets ---- */

static void rt_delete(gb_rt *r) {
  if (r->fbo) {
    GL->glDeleteFramebuffers(1, &r->fbo);
  }
  if (r->msaa_fbo) {
    GL->glDeleteFramebuffers(1, &r->msaa_fbo);
  }
  if (r->msaa_color) {
    GL->glDeleteRenderbuffers(1, &r->msaa_color);
  }
  if (r->depth) {
    GL->glDeleteRenderbuffers(1, &r->depth);
  }
  if (r->color.id) {
    GL->glDeleteTextures(1, &r->color.id);
  }
  if (r->dtex.id) {
    GL->glDeleteTextures(1, &r->dtex.id);
  }
}

static GLenum depth_attachment(int depth_fmt) {
  return depth_fmt == PION_GPU_FMT_DEPTH32_FLOAT ? GL_DEPTH_ATTACHMENT : GL_DEPTH_STENCIL_ATTACHMENT;
}

/* Every target keeps its color (with its mip chain) and depth in single-sample textures
 * attached to `fbo`, so both can be sampled; multisampled targets render into renderbuffers of
 * `msaa_fbo` and resolve the color and the depth into `fbo` after every pass. A depth-only
 * target has no color attachment and draws into no color buffer. */
int pgb_rt_new(void *dev, int w, int h, int fmt, int depth_fmt, int samples, int mipmaps, void **out,
               void **color, void **depth, char **err) {
  (void)dev;
  gb_rt *r = (gb_rt *)calloc(1, sizeof *r);
  if (!r) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  r->w = w;
  r->h = h;
  r->samples = samples;
  r->has_depth = depth_fmt != PION_GPU_FMT_NONE;
  r->has_color = fmt != PION_GPU_FMT_NONE;
  GLenum ifmt = 0, f, type, difmt = 0;
  int bpp;
  if (r->has_color) {
    fmt_gl(fmt, &ifmt, &f, &type, &bpp);
  }
  if (r->has_depth) {
    fmt_gl(depth_fmt, &difmt, &f, &type, &bpp);
  }
  GL->glActiveTexture(GL_TEXTURE0);
  GL->glGenFramebuffers(1, &r->fbo);
  GL->glBindFramebuffer(GL_FRAMEBUFFER, r->fbo);
  if (r->has_color) {
    GL->glGenTextures(1, &r->color.id);
    GL->glBindTexture(GL_TEXTURE_2D, r->color.id);
    GL->glTexStorage2D(GL_TEXTURE_2D, mipmaps ? mip_levels(w, h) : 1, ifmt, w, h);
    GL->glBindTexture(GL_TEXTURE_2D, 0);
    GL->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, r->color.id, 0);
  } else {
    const GLenum none = GL_NONE;
    GL->glDrawBuffers(1, &none);
    GL->glReadBuffer(GL_NONE);
  }
  if (r->has_depth) {
    GL->glGenTextures(1, &r->dtex.id);
    GL->glBindTexture(GL_TEXTURE_2D, r->dtex.id);
    GL->glTexStorage2D(GL_TEXTURE_2D, 1, difmt, w, h);
    GL->glBindTexture(GL_TEXTURE_2D, 0);
    GL->glFramebufferTexture2D(GL_FRAMEBUFFER, depth_attachment(depth_fmt), GL_TEXTURE_2D, r->dtex.id, 0);
  }
  int ok = GL->glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
  if (samples > 1) {
    /* Only targets with color are multisampled (the core refuses depth-only ones). */
    GL->glGenRenderbuffers(1, &r->msaa_color);
    GL->glBindRenderbuffer(GL_RENDERBUFFER, r->msaa_color);
    GL->glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, ifmt, w, h);
    GL->glGenFramebuffers(1, &r->msaa_fbo);
    GL->glBindFramebuffer(GL_FRAMEBUFFER, r->msaa_fbo);
    GL->glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, r->msaa_color);
    if (r->has_depth) {
      GL->glGenRenderbuffers(1, &r->depth);
      GL->glBindRenderbuffer(GL_RENDERBUFFER, r->depth);
      GL->glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, difmt, w, h);
      GL->glFramebufferRenderbuffer(GL_FRAMEBUFFER, depth_attachment(depth_fmt), GL_RENDERBUFFER, r->depth);
    }
    ok = ok && GL->glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
  }
  GL->glBindRenderbuffer(GL_RENDERBUFFER, 0);
  GL->glBindFramebuffer(GL_FRAMEBUFFER, 0);
  int rc = gl_status(err, "render target");
  if (rc == PION_GPU_OK && !ok) {
    pgb_set_err(err, "render target configuration is not supported by this device");
    rc = PION_GPU_E_UNSUPPORTED;
  }
  if (rc != PION_GPU_OK) {
    rt_delete(r);
    free(r);
    return rc;
  }
  /* Zero the new target (and its depth to 1) so it never shows earlier memory. */
  GL->glBindFramebuffer(GL_FRAMEBUFFER, r->msaa_fbo ? r->msaa_fbo : r->fbo);
  GL->glDisable(GL_SCISSOR_TEST);
  GL->glColorMask(1, 1, 1, 1);
  GL->glDepthMask(1);
  GL->glClearColor(0, 0, 0, 0);
  GL->glClearDepthf(1.0f);
  GL->glClear((r->has_color ? GL_COLOR_BUFFER_BIT : 0) |
              (r->has_depth ? GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT : 0));
  if (r->msaa_fbo) {
    /* The resolved textures too: depth sampled before any pass reads 1. */
    GL->glBindFramebuffer(GL_FRAMEBUFFER, r->fbo);
    GL->glClear(GL_COLOR_BUFFER_BIT | (r->has_depth ? GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT : 0));
  }
  GL->glBindFramebuffer(GL_FRAMEBUFFER, 0);
  *out = r;
  *color = r->has_color ? &r->color : NULL;
  *depth = r->dtex.id ? &r->dtex : NULL;
  return PION_GPU_OK;
}

void pgb_rt_free(void *dev, void *rt) {
  gb_rt *r = (gb_rt *)rt;
  if (((gb_device *)dev)->current) {
    rt_delete(r);
  }
  free(r);
}

/* ---- Pipelines ---- */

static char *shader_log(GLuint obj, int is_prog, const char *what) {
  GLint n = 0;
  if (is_prog) {
    GL->glGetProgramiv(obj, GL_INFO_LOG_LENGTH, &n);
  } else {
    GL->glGetShaderiv(obj, GL_INFO_LOG_LENGTH, &n);
  }
  if (n < 1) {
    n = 1;
  }
  if (n > 65536) {
    n = 65536;
  }
  size_t wl = strlen(what);
  char *s = (char *)malloc(wl + 2 + (size_t)n + 1);
  if (!s) {
    return NULL;
  }
  memcpy(s, what, wl);
  s[wl] = ':';
  s[wl + 1] = ' ';
  GLsizei got = 0;
  if (is_prog) {
    GL->glGetProgramInfoLog(obj, n, &got, s + wl + 2);
  } else {
    GL->glGetShaderInfoLog(obj, n, &got, s + wl + 2);
  }
  if (got < 0 || got >= n) {
    got = n - 1;
  }
  s[wl + 2 + got] = 0;
  return s;
}

/* Where a shader's own text may take extra lines: right after its `#version` directive's line,
 * outside any comment (a block comment may run over several lines; then the insertion goes
 * after it, on its last line). `*line` is the 1-based line number of the user's text that
 * follows, for a `#line` directive keeping compiler messages on the user's own lines. NULL with
 * `*rc` set on error (`*rc` is the status whether or not `err` is given). */
static const char *insertion_point(const char *src, const char *what, unsigned long *line, char **err,
                                   int *rc) {
  char msg[96];
  const char *p = src;
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
    p++;
  }
  if (strncmp(p, "#version", 8) != 0) {
    snprintf(msg, sizeof msg, "%s: GLSL source must start with `#version 300 es`", what);
    pgb_set_err(err, msg);
    *rc = PION_GPU_E_SHADER_COMPILE;
    return NULL;
  }
  const char *q = p + 8, *at = NULL;
  int spanned = 0; /* a block comment carried the scan onto a later line */
  while (*q) {
    if (q[0] == '/' && q[1] == '*') {
      const char *end = strstr(q + 2, "*/");
      if (!end) {
        snprintf(msg, sizeof msg, "%s: unterminated block comment after #version", what);
        pgb_set_err(err, msg);
        *rc = PION_GPU_E_SHADER_COMPILE;
        return NULL;
      }
      if (memchr(q, '\n', (size_t)(end - q))) {
        spanned = 1;
      }
      q = end + 2;
    } else if (q[0] == '/' && q[1] == '/') {
      while (*q && *q != '\n') {
        q++;
      }
    } else if (*q == '\n') {
      at = q + 1;
      break;
    } else if (spanned && *q != ' ' && *q != '\t' && *q != '\r') {
      at = q; /* code after a multi-line comment, on that comment's last line */
      break;
    } else {
      q++;
    }
  }
  if (!at) {
    snprintf(msg, sizeof msg, "%s: no code after the #version line", what);
    pgb_set_err(err, msg);
    *rc = PION_GPU_E_SHADER_COMPILE;
    return NULL;
  }
  unsigned long n = 1;
  for (const char *c = src; c < at; c++) {
    n += *c == '\n';
  }
  *line = n;
  return at;
}

/* `src` with `head` (followed by `#line N`) inserted at its insertion point and `tail`
 * appended; NULL with `*rc` set on error. */
static char *splice(const char *src, const char *what, const char *head, const char *tail, char **err,
                    int *rc) {
  unsigned long line = 0;
  const char *at = insertion_point(src, what, &line, err, rc);
  if (!at) {
    return NULL;
  }
  char lbuf[48];
  int ll = snprintf(lbuf, sizeof lbuf, "#line %lu\n", line);
  const char *nl = at[-1] == '\n' ? "" : "\n";
  size_t vl = (size_t)(at - src), hl = strlen(head), rest = strlen(at), tl = strlen(tail);
  char *s = (char *)malloc(vl + strlen(nl) + hl + (size_t)ll + rest + tl + 1);
  if (!s) {
    *rc = PION_GPU_E_OUT_OF_MEMORY;
    return NULL;
  }
  char *o = s;
  memcpy(o, src, vl), o += vl;
  memcpy(o, nl, strlen(nl)), o += strlen(nl);
  memcpy(o, head, hl), o += hl;
  memcpy(o, lbuf, (size_t)ll), o += ll;
  memcpy(o, at, rest), o += rest;
  memcpy(o, tail, tl + 1);
  return s;
}

/* The user's vertex shader with its `main` renamed and wrapped to flip clip-space y (see the
 * file comment). */
static char *wrap_vertex(const char *src, char **err, int *rc) {
  return splice(src, "vertex shader", "#define main pion_gpu_user_main\n",
                "\n#undef main\nvoid main() {\n  pion_gpu_user_main();\n  gl_Position.y = -gl_Position.y;\n}\n",
                err, rc);
}

/* The user's fragment shader, with `gl_PointCoord` read top-down like Metal's `[[point_coord]]`
 * when it uses it: GL's point sprite origin is the upper-left corner in window space, which the
 * y flip turns into the bottom of the image. A macro is not expanded again inside its own
 * expansion, so the right side reads the real built-in. */
static char *wrap_fragment(const char *src, char **err, int *rc) {
  if (!strstr(src, "gl_PointCoord")) {
    char *s = pgb_strdup(src);
    if (!s) {
      *rc = PION_GPU_E_OUT_OF_MEMORY;
    }
    return s;
  }
  return splice(src, "fragment shader",
                "#define gl_PointCoord vec2(gl_PointCoord.x, 1.0 - gl_PointCoord.y)\n", "", err, rc);
}

static GLuint compile(GLenum kind, const char *src, const char *what, char **err, int *rc) {
  GLuint sh = GL->glCreateShader(kind);
  GL->glShaderSource(sh, 1, &src, NULL);
  GL->glCompileShader(sh);
  GLint ok = 0;
  GL->glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    if (err && !*err) {
      *err = shader_log(sh, 0, what);
    }
    GL->glDeleteShader(sh);
    *rc = PION_GPU_E_SHADER_COMPILE;
    return 0;
  }
  return sh;
}

static GLenum blend_gl(int f) {
  static const GLenum t[] = {GL_ZERO,      GL_ONE,          GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR,
                             GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_COLOR,
                             GL_ONE_MINUS_DST_COLOR, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA};
  return t[f];
}

static GLenum op_gl(int o) {
  static const GLenum t[] = {GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT, GL_MIN, GL_MAX};
  return t[o];
}

int pgb_pipeline_new(void *dev, const pgb_pipeline_desc *pd, void **out, int64_t *ub_min_size,
                     char **err) {
  (void)dev;
  if (!pd->glsl_vertex[0] || !pd->glsl_fragment[0]) {
    pgb_set_err(err, "the gles3 backend needs glsl_vertex and glsl_fragment");
    return PION_GPU_E_SHADER_COMPILE;
  }
  int rc = PION_GPU_OK;
  char *vsrc = wrap_vertex(pd->glsl_vertex, err, &rc);
  if (!vsrc) {
    return rc;
  }
  GLuint vs = compile(GL_VERTEX_SHADER, vsrc, "vertex shader", err, &rc);
  free(vsrc);
  if (!vs) {
    return rc;
  }
  char *fsrc = wrap_fragment(pd->glsl_fragment, err, &rc);
  if (!fsrc) {
    GL->glDeleteShader(vs);
    return rc;
  }
  GLuint fs = compile(GL_FRAGMENT_SHADER, fsrc, "fragment shader", err, &rc);
  free(fsrc);
  if (!fs) {
    GL->glDeleteShader(vs);
    return rc;
  }
  GLuint prog = GL->glCreateProgram();
  GL->glAttachShader(prog, vs);
  GL->glAttachShader(prog, fs);
  GL->glLinkProgram(prog);
  GL->glDeleteShader(vs);
  GL->glDeleteShader(fs);
  GLint ok = 0;
  GL->glGetProgramiv(prog, GL_LINK_STATUS, &ok);
  if (!ok) {
    if (err && !*err) {
      *err = shader_log(prog, 1, "link");
    }
    GL->glDeleteProgram(prog);
    return PION_GPU_E_PIPELINE_LINK;
  }
  gb_pipeline *p = (gb_pipeline *)calloc(1, sizeof *p);
  if (!p) {
    GL->glDeleteProgram(prog);
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  p->prog = prog;
  /* Blocks / samplers the compiler dropped as unused are simply not bound. */
  for (int i = 0; i < pd->n_uniform_blocks; i++) {
    GLuint bi = GL->glGetUniformBlockIndex(prog, pd->uniform_blocks[i].name);
    if (bi != GL_INVALID_INDEX) {
      GL->glUniformBlockBinding(prog, bi, (GLuint)pd->uniform_blocks[i].slot);
      GLint size = 0;
      GL->glGetActiveUniformBlockiv(prog, bi, GL_UNIFORM_BLOCK_DATA_SIZE, &size);
      ub_min_size[pd->uniform_blocks[i].slot] = size;
    }
  }
  GL->glUseProgram(prog);
  for (int i = 0; i < pd->n_texture_bindings; i++) {
    GLint loc = GL->glGetUniformLocation(prog, pd->texture_bindings[i].name);
    if (loc >= 0) {
      GL->glUniform1i(loc, i); /* texture unit i */
    }
    p->tb_tex[i] = pd->texture_bindings[i].slot;
    p->tb_samp[i] = pd->texture_bindings[i].slot2;
  }
  GL->glUseProgram(0);
  p->n_tb = pd->n_texture_bindings;
  GL->glGenVertexArrays(1, &p->vao);
  p->n_attrs = pd->n_attrs;
  memcpy(p->attrs, pd->attrs, sizeof p->attrs);
  p->n_streams = pd->n_streams;
  memcpy(p->stream_stride, pd->stream_stride, sizeof p->stream_stride);
  memcpy(p->stream_step, pd->stream_step, sizeof p->stream_step);
  p->polygon_offset = pd->polygon_offset;
  p->offset_factor = pd->offset_factor;
  p->offset_units = pd->offset_units;
  p->mode = pd->topology == PION_GPU_TOPO_LINES    ? GL_LINES
            : pd->topology == PION_GPU_TOPO_POINTS ? GL_POINTS
                                                   : GL_TRIANGLES;
  p->cull_mode = pd->cull_mode;
  p->front_face = pd->front_face;
  p->depth_test = pd->depth_test;
  p->depth_write = pd->depth_write;
  p->depth_compare = pd->depth_compare;
  p->blend_enabled = pd->blend_enabled;
  p->src_rgb = pd->src_rgb;
  p->dst_rgb = pd->dst_rgb;
  p->op_rgb = pd->op_rgb;
  p->src_alpha = pd->src_alpha;
  p->dst_alpha = pd->dst_alpha;
  p->op_alpha = pd->op_alpha;
  rc = gl_status(err, "pipeline");
  if (rc != PION_GPU_OK) {
    GL->glDeleteVertexArrays(1, &p->vao);
    GL->glDeleteProgram(prog);
    free(p);
    return rc;
  }
  *out = p;
  return PION_GPU_OK;
}

void pgb_pipeline_free(void *dev, void *pipe) {
  gb_pipeline *p = (gb_pipeline *)pipe;
  if (((gb_device *)dev)->current) {
    GL->glDeleteVertexArrays(1, &p->vao);
    GL->glDeleteProgram(p->prog);
  }
  free(p);
}

/* One context, so the batch compiles in order; all or nothing like every backend. */
int pgb_pipelines_new(void *dev, const pgb_pipeline_desc *d, int n, void **out, int64_t *ub_min_size,
                      int *failed, char **err) {
  *failed = -1;
  for (int i = 0; i < n; i++) {
    out[i] = NULL;
  }
  for (int i = 0; i < n; i++) {
    int rc = pgb_pipeline_new(dev, &d[i], &out[i], ub_min_size + (size_t)i * (PION_GPU_MAX_BINDING_SLOT + 1),
                              err);
    if (rc != PION_GPU_OK) {
      for (int j = i; j >= 0; j--) {
        if (out[j]) {
          pgb_pipeline_free(dev, out[j]);
          out[j] = NULL;
        }
      }
      *failed = i;
      return rc;
    }
  }
  return PION_GPU_OK;
}

/* ---- Render pass ---- */

static void apply_pipeline(const gb_pipeline *p) {
  GL->glUseProgram(p->prog);
  GL->glBindVertexArray(p->vao);
  if (p->cull_mode == PION_GPU_CULL_NONE) {
    GL->glDisable(GL_CULL_FACE);
  } else {
    GL->glEnable(GL_CULL_FACE);
    GL->glCullFace(p->cull_mode == PION_GPU_CULL_FRONT ? GL_FRONT : GL_BACK);
  }
  /* Clip-space y is negated (top-left origin), which mirrors the winding. */
  GL->glFrontFace(p->front_face == PION_GPU_FRONT_CCW ? GL_CW : GL_CCW);
  if (p->depth_test || p->depth_write) {
    GL->glEnable(GL_DEPTH_TEST);
    GL->glDepthFunc(p->depth_test ? cmp_gl(p->depth_compare) : cmp_gl(PION_GPU_CMP_ALWAYS));
    GL->glDepthMask(p->depth_write ? 1 : 0);
  } else {
    GL->glDisable(GL_DEPTH_TEST);
    GL->glDepthMask(0);
  }
  if (p->polygon_offset) {
    GL->glEnable(GL_POLYGON_OFFSET_FILL);
    GL->glPolygonOffset(p->offset_factor, p->offset_units);
  } else {
    GL->glDisable(GL_POLYGON_OFFSET_FILL);
  }
  if (p->blend_enabled) {
    GL->glEnable(GL_BLEND);
    GL->glBlendFuncSeparate(blend_gl(p->src_rgb), blend_gl(p->dst_rgb), blend_gl(p->src_alpha),
                            blend_gl(p->dst_alpha));
    GL->glBlendEquationSeparate(op_gl(p->op_rgb), op_gl(p->op_alpha));
  } else {
    GL->glDisable(GL_BLEND);
  }
}

int pgb_render_pass(void *dev, void *rtp, const pgb_pass *pass, const pgb_draw *draws, int n,
                    char **err) {
  (void)dev;
  gb_rt *rt = (gb_rt *)rtp;
  GL->glBindFramebuffer(GL_FRAMEBUFFER, rt->msaa_fbo ? rt->msaa_fbo : rt->fbo);
  GL->glDisable(GL_DITHER);
  GL->glDisable(GL_SCISSOR_TEST);
  GL->glColorMask(1, 1, 1, 1);
  GLbitfield clear = 0;
  if (pass->has_clear_color && rt->has_color) {
    GL->glClearColor(pass->clear_color[0], pass->clear_color[1], pass->clear_color[2],
                     pass->clear_color[3]);
    clear |= GL_COLOR_BUFFER_BIT;
  }
  if (pass->has_clear_depth && rt->has_depth) {
    GL->glDepthMask(1);
    GL->glClearDepthf(pass->clear_depth);
    clear |= GL_DEPTH_BUFFER_BIT;
  }
  if (clear) {
    GL->glClear(clear);
  }
  GL->glViewport(pass->vx, pass->vy, pass->vw, pass->vh);
  const gb_pipeline *cur = NULL;
  for (int i = 0; i < n; i++) {
    const pgb_draw *d = &draws[i];
    if (d->count == 0 || d->instance_count == 0 || (d->has_scissor && (d->sw == 0 || d->sh == 0))) {
      continue;
    }
    const gb_pipeline *p = (const gb_pipeline *)d->pipeline;
    if (p != cur) {
      apply_pipeline(p);
      cur = p;
    }
    if (d->has_scissor) {
      GL->glEnable(GL_SCISSOR_TEST);
      GL->glScissor(d->sx, d->sy, d->sw, d->sh);
    } else {
      GL->glDisable(GL_SCISSOR_TEST);
    }
    /* Each attribute reads its own stream; per-instance streams advance once per instance. */
    for (int a = 0; a < p->n_attrs; a++) {
      const pgb_attr *at = &p->attrs[a];
      GLuint loc = (GLuint)at->location;
      int stride = p->stream_stride[at->slot];
      const void *off = (const void *)(intptr_t)at->offset;
      GL->glBindBuffer(GL_ARRAY_BUFFER, ((const gb_buffer *)d->vertex_buffers[at->slot])->id);
      GL->glEnableVertexAttribArray(loc);
      if (at->format == PION_GPU_VF_UINT32) {
        GL->glVertexAttribIPointer(loc, 1, GL_UNSIGNED_INT, stride, off);
      } else {
        GL->glVertexAttribPointer(loc, at->format + 1, GL_FLOAT, 0, stride, off);
      }
      GL->glVertexAttribDivisor(loc, p->stream_step[at->slot] == PION_GPU_STEP_INSTANCE ? 1 : 0);
    }
    for (int u = 0; u < d->n_uniforms; u++) {
      GL->glBindBufferBase(GL_UNIFORM_BUFFER, (GLuint)d->uniform_slot[u],
                           ((const gb_buffer *)d->uniform_buffer[u])->id);
    }
    for (int t = 0; t < p->n_tb; t++) {
      GLuint tex = 0, samp = 0;
      for (int k = 0; k < d->n_textures; k++) {
        if (d->textures[k].tex_slot == p->tb_tex[t]) {
          tex = ((const gb_texture *)d->textures[k].texture)->id;
        }
        if (d->textures[k].samp_slot == p->tb_samp[t]) {
          samp = ((const gb_sampler *)d->textures[k].sampler)->id;
        }
      }
      GL->glActiveTexture(GL_TEXTURE0 + (GLenum)t);
      GL->glBindTexture(GL_TEXTURE_2D, tex);
      GL->glBindSampler((GLuint)t, samp);
    }
    if (d->index_buffer) {
      int isz = d->index_is_u32 ? 4 : 2;
      GL->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ((const gb_buffer *)d->index_buffer)->id);
      GL->glDrawElementsInstanced(cur->mode, d->count, d->index_is_u32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT,
                                  (const void *)((intptr_t)d->first * isz), d->instance_count);
    } else {
      GL->glDrawArraysInstanced(cur->mode, d->first, d->count, d->instance_count);
    }
  }
  if (cur) {
    for (int a = 0; a < cur->n_attrs; a++) {
      GL->glVertexAttribDivisor((GLuint)cur->attrs[a].location, 0);
      GL->glDisableVertexAttribArray((GLuint)cur->attrs[a].location);
    }
  }
  GL->glBindVertexArray(0);
  GL->glUseProgram(0);
  GL->glDisable(GL_SCISSOR_TEST);
  GL->glDisable(GL_POLYGON_OFFSET_FILL);
  if (rt->msaa_fbo) {
    GL->glBindFramebuffer(GL_READ_FRAMEBUFFER, rt->msaa_fbo);
    GL->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, rt->fbo);
    GL->glBlitFramebuffer(0, 0, rt->w, rt->h, 0, 0, rt->w, rt->h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    /* Depth (and stencil) resolve in their own blit: some drivers mishandle float color and
     * depth in one call. GLES 3.0 resolves a multisampled depth by taking one sample. */
    if (rt->dtex.id) {
      GL->glBlitFramebuffer(0, 0, rt->w, rt->h, 0, 0, rt->w, rt->h,
                            GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, GL_NEAREST);
    }
  }
  GL->glBindFramebuffer(GL_FRAMEBUFFER, 0);
  GL->glFinish();
  return gl_status(err, "render pass");
}

int pgb_read_rgba8(void *dev, void *rtp, int w, int h, unsigned char *out, char **err) {
  (void)dev;
  gb_rt *rt = (gb_rt *)rtp;
  GL->glBindFramebuffer(GL_READ_FRAMEBUFFER, rt->fbo);
  GL->glPixelStorei(GL_PACK_ALIGNMENT, 4);
  /* Row 0 of the framebuffer is the top of the image (see the file comment). */
  GL->glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, out);
  GL->glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
  return gl_status(err, "glReadPixels");
}

/* IEEE binary32 -> binary16, round to nearest even (exact for values a half holds). */
static uint16_t f32_to_f16(float f) {
  uint32_t u;
  memcpy(&u, &f, 4);
  uint32_t sign = (u >> 16) & 0x8000u, exp = (u >> 23) & 0xFFu, man = u & 0x7FFFFFu;
  if (exp == 0xFFu) {
    return (uint16_t)(sign | 0x7C00u | (man ? 0x200u : 0u)); /* inf / NaN */
  }
  int e = (int)exp - 127 + 15;
  if (e >= 31) {
    return (uint16_t)(sign | 0x7C00u); /* overflow: inf */
  }
  if (e <= 0) {
    if (e < -10) {
      return (uint16_t)sign; /* underflow: signed zero */
    }
    man |= 0x800000u; /* subnormal half */
    int shift = 14 - e;
    uint32_t h = man >> shift, rem = man & ((1u << shift) - 1), half = 1u << (shift - 1);
    if (rem > half || (rem == half && (h & 1u))) {
      h++;
    }
    return (uint16_t)(sign | h);
  }
  uint32_t h = ((uint32_t)e << 10) | (man >> 13), rem = man & 0x1FFFu;
  if (rem > 0x1000u || (rem == 0x1000u && (h & 1u))) {
    h++; /* may carry into the exponent, up to inf: still correct */
  }
  return (uint16_t)(sign | h);
}

/* GLES 3 guarantees RGBA / FLOAT reads of a float color buffer (half-float reads are optional),
 * so the floats are read and narrowed here; the values come from a half-float buffer, so the
 * conversion is exact. */
int pgb_read_rgba16f(void *dev, void *rtp, int w, int h, unsigned char *out, char **err) {
  (void)dev;
  gb_rt *rt = (gb_rt *)rtp;
  if (w <= 0 || h <= 0 || (size_t)w > SIZE_MAX / 16 / (size_t)h) {
    return PION_GPU_E_OUT_OF_MEMORY; /* w * h * 4 floats would not fit in size_t */
  }
  size_t n = (size_t)w * (size_t)h * 4;
  float *tmp = (float *)malloc(n * sizeof *tmp);
  if (!tmp) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  GL->glBindFramebuffer(GL_READ_FRAMEBUFFER, rt->fbo);
  GL->glPixelStorei(GL_PACK_ALIGNMENT, 4);
  GL->glReadPixels(0, 0, w, h, GL_RGBA, GL_FLOAT, tmp);
  GL->glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
  int rc = gl_status(err, "glReadPixels");
  if (rc == PION_GPU_OK) {
    for (size_t i = 0; i < n; i++) {
      uint16_t v = f32_to_f16(tmp[i]);
      out[i * 2] = (unsigned char)(v & 0xFF);
      out[i * 2 + 1] = (unsigned char)(v >> 8);
    }
  }
  free(tmp);
  return rc;
}

/* ---- Host device adoption (not implemented for GLES3) ---- */

int pgb_device_adopt(int backend, void *device, void *context, void **out, pgb_caps *caps,
                     char **err) {
  (void)backend, (void)device, (void)context, (void)out, (void)caps;
  pgb_set_err(err, "host device adoption is not supported on the gles3 backend");
  return PION_GPU_E_UNSUPPORTED;
}

int pgb_texture_wrap(void *dev, void *native_tex, int w, int h, int fmt, int levels, void **out,
                     char **err) {
  (void)dev, (void)native_tex, (void)w, (void)h, (void)fmt, (void)levels, (void)out;
  pgb_set_err(err, "host texture wrapping is not supported on the gles3 backend");
  return PION_GPU_E_UNSUPPORTED;
}

int pgb_rt_wrap(void *dev, void *native_color, int w, int h, int fmt, int levels, int depth_fmt,
                int samples, void **out, void **color, void **depth, int *sampleable, char **err) {
  (void)dev, (void)native_color, (void)w, (void)h, (void)fmt, (void)levels, (void)depth_fmt,
      (void)samples, (void)out, (void)color, (void)depth, (void)sampleable;
  pgb_set_err(err, "host render target wrapping is not supported on the gles3 backend");
  return PION_GPU_E_UNSUPPORTED;
}

int pgb_textures_alias(void *a, void *b) { return a && a == b ? 1 : 0; }

int pgb_render_pass_host(void *dev, void *rt, const pgb_pass *pass, const pgb_draw *draws, int n,
                         void *host_cmd, char **err) {
  (void)dev, (void)rt, (void)pass, (void)draws, (void)n, (void)host_cmd;
  pgb_set_err(err, "host render passes are not supported on the gles3 backend");
  return PION_GPU_E_UNSUPPORTED;
}

#else
typedef int pion_gpu_gles3_unused; /* not a Linux / Android build */
#endif
