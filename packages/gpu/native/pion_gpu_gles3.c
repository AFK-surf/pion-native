/* OpenGL ES 3.0 backend of the GPU bridge (Linux, Android, OHOS): an offscreen EGL context per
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
#if defined(__linux__) || defined(__ANDROID__) || defined(__OHOS__)

#define _GNU_SOURCE 1

#include "pion_gpu_backend.h"
#include "pion_gpu_host.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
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
typedef void *GLsync;
typedef uint64_t GLuint64;
typedef intptr_t GLintptr;
typedef intptr_t GLsizeiptr;

#define GL_FALSE 0
#define GL_TRUE 1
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
#define GL_CONTEXT_LOST 0x0507
#define GL_CW 0x0900
#define GL_CCW 0x0901
#define GL_CULL_FACE 0x0B44
#define GL_CULL_FACE_MODE 0x0B45
#define GL_FRONT_FACE 0x0B46
#define GL_LINE_WIDTH 0x0B21
#define GL_DEPTH_RANGE 0x0B70
#define GL_DEPTH_TEST 0x0B71
#define GL_DEPTH_WRITEMASK 0x0B72
#define GL_DEPTH_CLEAR_VALUE 0x0B73
#define GL_DEPTH_FUNC 0x0B74
#define GL_STENCIL_TEST 0x0B90
#define GL_STENCIL_CLEAR_VALUE 0x0B91
#define GL_STENCIL_WRITEMASK 0x0B98
#define GL_VIEWPORT 0x0BA2
#define GL_DITHER 0x0BD0
#define GL_BLEND 0x0BE2
#define GL_SCISSOR_BOX 0x0C10
#define GL_SCISSOR_TEST 0x0C11
#define GL_COLOR_CLEAR_VALUE 0x0C22
#define GL_COLOR_WRITEMASK 0x0C23
#define GL_UNPACK_ROW_LENGTH 0x0CF2
#define GL_UNPACK_SKIP_ROWS 0x0CF3
#define GL_UNPACK_SKIP_PIXELS 0x0CF4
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
#define GL_POLYGON_OFFSET_UNITS 0x2A00
#define GL_POLYGON_OFFSET_FILL 0x8037
#define GL_POLYGON_OFFSET_FACTOR 0x8038
#define GL_SAMPLE_ALPHA_TO_COVERAGE 0x809E
#define GL_SAMPLE_COVERAGE 0x80A0
#define GL_SAMPLE_MASK 0x8E51
#define GL_PRIMITIVE_RESTART_FIXED_INDEX 0x8D69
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
#define GL_BLEND_EQUATION_RGB 0x8009
#define GL_FUNC_SUBTRACT 0x800A
#define GL_FUNC_REVERSE_SUBTRACT 0x800B
#define GL_RGBA8 0x8058
#define GL_TEXTURE_BINDING_2D 0x8069
#define GL_SAMPLES 0x80A9
#define GL_BLEND_DST_RGB 0x80C8
#define GL_BLEND_SRC_RGB 0x80C9
#define GL_BLEND_DST_ALPHA 0x80CA
#define GL_BLEND_SRC_ALPHA 0x80CB
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_DEPTH_STENCIL_ATTACHMENT 0x821A
#define GL_NUM_EXTENSIONS 0x821D
#define GL_RG 0x8227
#define GL_RG16F 0x822F
#define GL_MIRRORED_REPEAT 0x8370
#define GL_TEXTURE0 0x84C0
#define GL_ACTIVE_TEXTURE 0x84E0
#define GL_VERTEX_ARRAY_BINDING 0x85B5
#define GL_RGBA32F 0x8814
#define GL_RGBA16F 0x881A
#define GL_BLEND_EQUATION_ALPHA 0x883D
#define GL_CURRENT_QUERY 0x8865
#define GL_TEXTURE_COMPARE_MODE 0x884C
#define GL_TEXTURE_COMPARE_FUNC 0x884D
#define GL_COMPARE_REF_TO_TEXTURE 0x884E
#define GL_ARRAY_BUFFER 0x8892
#define GL_ELEMENT_ARRAY_BUFFER 0x8893
#define GL_ARRAY_BUFFER_BINDING 0x8894
#define GL_STATIC_DRAW 0x88E4
#define GL_DYNAMIC_DRAW 0x88E8
#define GL_PIXEL_UNPACK_BUFFER 0x88EC
#define GL_PIXEL_UNPACK_BUFFER_BINDING 0x88EF
#define GL_DEPTH24_STENCIL8 0x88F0
#define GL_SAMPLER_BINDING 0x8919
#define GL_UNIFORM_BUFFER 0x8A11
#define GL_UNIFORM_BUFFER_BINDING 0x8A28
#define GL_UNIFORM_BUFFER_START 0x8A29
#define GL_UNIFORM_BUFFER_SIZE 0x8A2A
#define GL_MAX_UNIFORM_BUFFER_BINDINGS 0x8A2F
#define GL_UNIFORM_BLOCK_DATA_SIZE 0x8A40
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS 0x8B4D
#define GL_DELETE_STATUS 0x8B80
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_INFO_LOG_LENGTH 0x8B84
#define GL_CURRENT_PROGRAM 0x8B8D
#define GL_ANY_SAMPLES_PASSED 0x8C2F
#define GL_SRGB8_ALPHA8 0x8C43
#define GL_PRIMITIVES_GENERATED 0x8C87
#define GL_RASTERIZER_DISCARD 0x8C89
#define GL_STENCIL_BACK_WRITEMASK 0x8CA5
#define GL_DRAW_FRAMEBUFFER_BINDING 0x8CA6
#define GL_RENDERBUFFER_BINDING 0x8CA7
#define GL_READ_FRAMEBUFFER 0x8CA8
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#define GL_READ_FRAMEBUFFER_BINDING 0x8CAA
#define GL_DEPTH_COMPONENT32F 0x8CAC
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_FRAMEBUFFER 0x8D40
#define GL_RENDERBUFFER 0x8D41
#define GL_ANY_SAMPLES_PASSED_CONSERVATIVE 0x8D6A
#define GL_TRANSFORM_FEEDBACK_PAUSED 0x8E23
#define GL_TRANSFORM_FEEDBACK_ACTIVE 0x8E24
#define GL_COPY_WRITE_BUFFER 0x8F37
#define GL_INVALID_INDEX 0xFFFFFFFFu
#define GL_INVALID_OPERATION 0x0502

/* ---- Loaded entry points ---- */
#ifndef PION_GPU_HOST_ONLY
#define PG_EGL_SELF_FUNCS(X)                                                                  \
  X(EGLDisplay, eglGetDisplay, (void *))                                                      \
  X(EGLBoolean, eglInitialize, (EGLDisplay, EGLint *, EGLint *))                              \
  X(const char *, eglQueryString, (EGLDisplay, EGLint))                                       \
  X(EGLBoolean, eglBindAPI, (EGLenum))                                                        \
  X(EGLBoolean, eglChooseConfig, (EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *)) \
  X(EGLContext, eglCreateContext, (EGLDisplay, EGLConfig, EGLContext, const EGLint *))        \
  X(EGLBoolean, eglDestroyContext, (EGLDisplay, EGLContext))                                  \
  X(EGLSurface, eglCreatePbufferSurface, (EGLDisplay, EGLConfig, const EGLint *))             \
  X(EGLBoolean, eglDestroySurface, (EGLDisplay, EGLSurface))                                  \
  X(EGLBoolean, eglMakeCurrent, (EGLDisplay, EGLSurface, EGLSurface, EGLContext))             \
  X(EGLint, eglGetError, (void))                                                              \
  X(EGLenum, eglQueryAPI, (void))                                                             \
  X(EGLSurface, eglGetCurrentSurface, (EGLint))
#endif

#define PG_EGL_HOST_FUNCS(X)                                                                  \
  X(EGLDisplay, eglGetCurrentDisplay, (void))                                                 \
  X(EGLContext, eglGetCurrentContext, (void))                                                 \
  X(void *, eglGetProcAddress, (const char *))

#ifndef PION_GPU_HOST_ONLY
#define PG_GL_SELF_FUNCS(X)                                                                   \
  X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))             \
  X(void, glFinish, (void))
#endif

typedef int64_t GLint64;

#define PG_GL_FUNCS(X)                                                                    \
  X(GLenum, glGetError, (void))                                                           \
  X(const GLubyte *, glGetString, (GLenum))                                               \
  X(const GLubyte *, glGetStringi, (GLenum, GLuint))                                      \
  X(void, glGetIntegerv, (GLenum, GLint *))                                               \
  X(void, glGetIntegeri_v, (GLenum, GLuint, GLint *))                                     \
  X(void, glGetInteger64i_v, (GLenum, GLuint, GLint64 *))                                 \
  X(void, glGetBooleanv, (GLenum, GLboolean *))                                           \
  X(void, glGetFloatv, (GLenum, GLfloat *))                                               \
  X(GLboolean, glIsEnabled, (GLenum))                                                     \
  X(GLboolean, glIsTexture, (GLuint))                                                     \
  X(void, glGetInternalformativ, (GLenum, GLenum, GLenum, GLsizei, GLint *))              \
  X(void, glGenBuffers, (GLsizei, GLuint *))                                              \
  X(void, glDeleteBuffers, (GLsizei, const GLuint *))                                     \
  X(void, glBindBuffer, (GLenum, GLuint))                                                 \
  X(void, glBufferData, (GLenum, GLsizeiptr, const void *, GLenum))                       \
  X(void, glBufferSubData, (GLenum, GLintptr, GLsizeiptr, const void *))                  \
  X(void, glBindBufferBase, (GLenum, GLuint, GLuint))                                     \
  X(void, glBindBufferRange, (GLenum, GLuint, GLuint, GLintptr, GLsizeiptr))              \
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
  X(GLboolean, glIsProgram, (GLuint))                                                     \
  X(void, glGetQueryiv, (GLenum, GLenum, GLint *))                                        \
  X(void, glFlush, (void))                                                                \
  X(GLsync, glFenceSync, (GLenum, GLbitfield))                                            \
  X(GLboolean, glIsSync, (GLsync))                                                        \
  X(GLenum, glClientWaitSync, (GLsync, GLbitfield, GLuint64))                             \
  X(void, glDeleteSync, (GLsync))                                                         \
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
  X(void, glLineWidth, (GLfloat))                                                         \
  X(void, glDepthRangef, (GLfloat, GLfloat))                                              \
  X(void, glStencilMask, (GLuint))                                                        \
  X(void, glStencilMaskSeparate, (GLenum, GLuint))                                        \
  X(void, glClearStencil, (GLint))                                                        \
  X(void, glColorMask, (GLboolean, GLboolean, GLboolean, GLboolean))                      \
  X(void, glBlendFuncSeparate, (GLenum, GLenum, GLenum, GLenum))                          \
  X(void, glBlendEquation, (GLenum))                                                      \
  X(void, glBlendEquationSeparate, (GLenum, GLenum))                                      \
  X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))                             \
  X(void, glClearDepthf, (GLfloat))                                                       \
  X(void, glClear, (GLbitfield))

#define GL_SYNC_GPU_COMMANDS_COMPLETE 0x9117
#define GL_SYNC_FLUSH_COMMANDS_BIT 0x00000001
#define GL_TIMEOUT_EXPIRED 0x911B
#define GL_WAIT_FAILED 0x911D

#define PG_GL_INDEXED_FUNCS(X)                                                            \
  X(void, glEnablei, (GLenum, GLuint))                                                    \
  X(void, glDisablei, (GLenum, GLuint))                                                   \
  X(void, glColorMaski, (GLuint, GLboolean, GLboolean, GLboolean, GLboolean))             \
  X(void, glBlendFuncSeparatei, (GLuint, GLenum, GLenum, GLenum, GLenum))                 \
  X(void, glBlendEquationi, (GLuint, GLenum))                                             \
  X(void, glBlendEquationSeparatei, (GLuint, GLenum, GLenum))

#define PG_FIELD(ret, name, args) ret(*name) args;
typedef struct {
  PG_GL_INDEXED_FUNCS(PG_FIELD)
  int ready;
} pg_indexed;

typedef struct pg_gl {
#ifndef PION_GPU_HOST_ONLY
  PG_EGL_SELF_FUNCS(PG_FIELD)
  PG_GL_SELF_FUNCS(PG_FIELD)
#endif
  PG_EGL_HOST_FUNCS(PG_FIELD)
  PG_GL_FUNCS(PG_FIELD)
#undef PG_FIELD
  pg_indexed indexed_core, indexed_ext, indexed_oes;
#ifndef PION_GPU_HOST_ONLY
  EGLDisplay (*eglGetPlatformDisplayEXT)(EGLenum, void *, const EGLint *);
#endif
} pg_gl;

static pthread_mutex_t g_init_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_gl_state;   /* 0: not tried, 1: ready, -1: failed */
static char g_gl_err[256];
static void *g_egl_lib;
static void *g_gles_lib;
static pg_gl g_gl;
#ifndef PION_GPU_HOST_ONLY
static int g_init_state; /* 0: not tried, 1: ready, -1: failed */
static char g_init_err[256];
static EGLDisplay g_dpy;
static int g_surfaceless_ctx; /* EGL_KHR_surfaceless_context */
#endif

#ifdef PION_GPU_TESTING
#include "pion_gpu_gles3_test.h"

/* Exercise the real driver through a counting table. Keep all queries here,
 * including the uncommon ones, so a pass cannot hide a new round trip. */
static _Thread_local gl_counts *record;
static _Thread_local pg_gl counted;

#define PG_COUNTED_VOID(X)                                                                  \
  X(get, glGetIntegerv, (GLenum k, GLint *p), (k, p))                                       \
  X(get, glGetIntegeri_v, (GLenum k, GLuint i, GLint *p), (k, i, p))                        \
  X(get, glGetInteger64i_v, (GLenum k, GLuint i, GLint64 *p), (k, i, p))                    \
  X(get, glGetBooleanv, (GLenum k, GLboolean *p), (k, p))                                   \
  X(get, glGetFloatv, (GLenum k, GLfloat *p), (k, p))                                       \
  X(program, glGetProgramiv, (GLuint i, GLenum k, GLint *p), (i, k, p))                     \
  X(get, glGetShaderiv, (GLuint i, GLenum k, GLint *p), (i, k, p))                          \
  X(get, glGetQueryiv, (GLenum i, GLenum k, GLint *p), (i, k, p))                           \
  X(get, glGetInternalformativ, (GLenum t, GLenum f, GLenum k, GLsizei n, GLint *p),        \
    (t, f, k, n, p))                                                                        \
  X(get, glGetActiveUniformBlockiv, (GLuint i, GLuint b, GLenum k, GLint *p), (i, b, k, p)) \
  X(get, glGetShaderInfoLog, (GLuint i, GLsizei n, GLsizei *l, GLchar *p), (i, n, l, p))    \
  X(get, glGetProgramInfoLog, (GLuint i, GLsizei n, GLsizei *l, GLchar *p), (i, n, l, p))   \
  X(writes, glBufferSubData, (GLenum t, GLintptr o, GLsizeiptr n, const void *p),           \
    (t, o, n, p))                                                                           \
  X(arrays, glDrawArraysInstanced, (GLenum m, GLint f, GLsizei n, GLsizei c), (m, f, n, c)) \
  X(elements, glDrawElementsInstanced,                                                      \
    (GLenum m, GLsizei n, GLenum t, const void *p, GLsizei c), (m, n, t, p, c))
#define PG_COUNTED_VALUE(X)                                                                 \
  X(get, const GLubyte *, glGetString, (GLenum k), (k))                                     \
  X(get, const GLubyte *, glGetStringi, (GLenum k, GLuint i), (k, i))                       \
  X(get, GLuint, glGetUniformBlockIndex, (GLuint i, const GLchar *s), (i, s))               \
  X(get, GLint, glGetUniformLocation, (GLuint i, const GLchar *s), (i, s))                  \
  X(enabled, GLboolean, glIsEnabled, (GLenum k), (k))                                       \
  X(is_texture, GLboolean, glIsTexture, (GLuint i), (i))                                    \
  X(get, GLboolean, glIsSync, (GLsync s), (s))                                              \
  X(get, GLboolean, glIsProgram, (GLuint i), (i))                                           \
  X(get, GLenum, glCheckFramebufferStatus, (GLenum k), (k))                                 \
  X(get, GLenum, glClientWaitSync, (GLsync s, GLbitfield f, GLuint64 t), (s, f, t))
#define PG_COUNT_VOID(field, name, args, call) \
  static void count_##name args { record->field++; g_gl.name call; }
#define PG_COUNT_VALUE(field, ret, name, args, call) \
  static ret count_##name args { record->field++; return g_gl.name call; }
PG_COUNTED_VOID(PG_COUNT_VOID)
PG_COUNTED_VALUE(PG_COUNT_VALUE)
#undef PG_COUNT_VOID
#undef PG_COUNT_VALUE

static GLenum count_error(void) {
  record->error++;
  GLenum e = record->inject;
  record->inject = GL_NO_ERROR;
  return e ? e : g_gl.glGetError();
}

void pion_gpu_test_gles3_record(gl_counts *counts) {
  record = counts;
  if (counts) {
    counted = g_gl;
    counted.glGetError = count_error;
#define PG_RECORD_VOID(field, name, args, call) counted.name = count_##name;
#define PG_RECORD_VALUE(field, ret, name, args, call) counted.name = count_##name;
    PG_COUNTED_VOID(PG_RECORD_VOID)
    PG_COUNTED_VALUE(PG_RECORD_VALUE)
#undef PG_RECORD_VOID
#undef PG_RECORD_VALUE
  }
}
#undef PG_COUNTED_VOID
#undef PG_COUNTED_VALUE
/* Count even unwrapped commands (e.g. a stray bind during texture_wrap).
 * EGL identity checks use the original table. */
#define GL (record ? (record->calls++, &counted) : &g_gl)
#else
#define GL (&g_gl)
#endif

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
  int adopted;
  int batch; /* adopted only, protected by the device lock */
  unsigned char batch_ubo[PION_GPU_MAX_BINDING_SLOT + 1];
  int batch_textures; /* texture units are dense, uniform bindings can be sparse */
  int lost; /* adopted: `t_context_lost` between the calls */
  void *host_dpy;
  void *host_ctx;
  GLsync share; /* adopted: made in the host's context, so known to those that share with it; or NULL */
  int es_minor;
  int n_tex_slots;
  int n_ubo_slots;
  const pg_indexed *idx;
  egl_saved saved; /* the thread's bindings at pgb_enter (calls on a device are serialized) */
} gb_device;

typedef struct gb_buffer {
  GLuint id;
} gb_buffer;

typedef struct gb_texture {
  GLuint id;
  int owned; /* 1: delete on free; 0: borrowed host texture */
} gb_texture;

typedef struct gb_sampler {
  GLuint id;
} gb_sampler;

typedef struct gb_rt {
  GLuint fbo;       /* single-sample framebuffer: color texture (+ depth) */
  GLuint msaa_fbo;  /* samples > 1: multisampled renderbuffers, resolved into fbo */
  GLuint msaa_color, depth; /* renderbuffers */
  int w, h, samples, has_depth, has_color;
  int color_owned;  /* 1: delete color.id on free; 0: borrowed host texture */
  gb_texture color;
  gb_texture dtex;  /* single-sample depth: a sampleable depth texture */
} gb_rt;

typedef struct gb_pipeline {
  GLuint prog, vao;
  /* Set from a job's compile until `pgb_job_adopt`: a fence made after `prog` in the context that
   * linked it. Sync objects are shared exactly like programs, so a context that does not know this
   * one does not share with that context, and `prog` there names nothing, or a stranger's program. */
  GLsync sync;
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

#ifndef PION_GPU_HOST_ONLY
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
#endif

static int load_sym_any(void *lib, const char *name, void *slot) {
  void *p = lib ? dlsym(lib, name) : NULL;
  if (!p) {
    p = dlsym(RTLD_DEFAULT, name);
  }
  if (!p && g_gl.eglGetProcAddress) {
    p = g_gl.eglGetProcAddress(name);
  }
  memcpy(slot, &p, sizeof p);
  return p != NULL;
}

static void load_indexed_gl(pg_indexed *idx, const char *suffix) {
  char sym[64];
  idx->ready = 1;
#define PG_LOAD_GL_IDX(ret, name, args)                                         \
  do {                                                                          \
    snprintf(sym, sizeof sym, "%s%s", #name, suffix);                            \
    if (!load_sym_any(g_gles_lib, sym, &idx->name)) idx->ready = 0;              \
  } while (0);
  PG_GL_INDEXED_FUNCS(PG_LOAD_GL_IDX)
#undef PG_LOAD_GL_IDX
}

static void init_gl_once_locked(void) {
  /* Guard against re-running under device_new() while an adopted device thread is reading g_gl. */
  if (g_gl_state != 0) {
    return;
  }
#if defined(__ANDROID__) || defined(__OHOS__)
  const char *egl_names[] = {"libEGL.so", NULL};
  const char *gles_names[] = {"libGLESv3.so", "libGLESv2.so", NULL};
#else
  const char *egl_names[] = {"libEGL.so.1", "libEGL.so", NULL};
  const char *gles_names[] = {"libGLESv2.so.2", "libGLESv2.so", NULL};
#endif
  if (!g_egl_lib) {
    for (int i = 0; !g_egl_lib && egl_names[i]; i++) {
      g_egl_lib = dlopen(egl_names[i], RTLD_NOW | RTLD_LOCAL);
    }
  }
  if (!g_gles_lib) {
    for (int i = 0; !g_gles_lib && gles_names[i]; i++) {
      g_gles_lib = dlopen(gles_names[i], RTLD_NOW | RTLD_LOCAL);
    }
  }
  /* Load optional EGL query helpers first so eglGetProcAddress can resolve GLES symbols too. */
#define PG_LOAD_EGL_HOST(ret, name, args) (void)load_sym_any(g_egl_lib, #name, &g_gl.name);
  PG_EGL_HOST_FUNCS(PG_LOAD_EGL_HOST)
#undef PG_LOAD_EGL_HOST
  const char *missing = NULL;
#define PG_LOAD_GL(ret, name, args) \
  if (!load_sym_any(g_gles_lib, #name, &g_gl.name) && !missing) missing = #name;
  PG_GL_FUNCS(PG_LOAD_GL)
#undef PG_LOAD_GL
  if (missing) {
    snprintf(g_gl_err, sizeof g_gl_err, "OpenGL ES 3 unavailable: missing %s", missing);
    g_gl_state = -1;
    return;
  }
  load_indexed_gl(&g_gl.indexed_core, "");
  load_indexed_gl(&g_gl.indexed_ext, "EXT");
  load_indexed_gl(&g_gl.indexed_oes, "OES");
  g_gl_state = 1;
}

#ifndef PION_GPU_HOST_ONLY
static void init_once(void) {
  init_gl_once_locked();
  if (g_gl_state < 0) {
    snprintf(g_init_err, sizeof g_init_err, "%s", g_gl_err);
    g_init_state = -1;
    return;
  }
  if (!g_egl_lib) {
    snprintf(g_init_err, sizeof g_init_err, "OpenGL ES 3 unavailable: cannot load libEGL");
    g_init_state = -1;
    return;
  }
  /* Both libraries stay loaded for the life of the process. */
  const char *missing = NULL;
#define PG_LOAD_EGL_SELF(ret, name, args) \
  if (!load_sym_any(g_egl_lib, #name, &g_gl.name) && !missing) missing = #name;
  PG_EGL_SELF_FUNCS(PG_LOAD_EGL_SELF)
#undef PG_LOAD_EGL_SELF
#define PG_LOAD_EGL_HOST_REQ(ret, name, args) \
  if (!g_gl.name && !missing) missing = #name;
  PG_EGL_HOST_FUNCS(PG_LOAD_EGL_HOST_REQ)
#undef PG_LOAD_EGL_HOST_REQ
#define PG_LOAD_GL_SELF(ret, name, args) \
  if (!load_sym_any(g_gles_lib, #name, &g_gl.name) && !missing) missing = #name;
  PG_GL_SELF_FUNCS(PG_LOAD_GL_SELF)
#undef PG_LOAD_GL_SELF
  if (missing) {
    snprintf(g_init_err, sizeof g_init_err, "OpenGL ES 3 unavailable: missing %s", missing);
    g_init_state = -1;
    return;
  }
  const char *client = g_gl.eglQueryString(NULL, EGL_EXTENSIONS); /* EGL_NO_DISPLAY */
  g_dpy = NULL;
  if (has_ext(client, "EGL_MESA_platform_surfaceless") &&
      (has_ext(client, "EGL_EXT_platform_base") || has_ext(client, "EGL_KHR_platform_base"))) {
    load_sym_any(NULL, "eglGetPlatformDisplayEXT", &g_gl.eglGetPlatformDisplayEXT);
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
#endif

#ifdef PION_GPU_TESTING
/* C suite only: the next pipeline job finds its context lost, or misconfigured, at one point:
 * at its fence, which fails (1) or never signals (2); after a link (3); at a compile (4) or a link
 * (5) that fails with it; at a warm-up draw (6); in `finish` (7). 8: the check that the worker's
 * context shares with the host's sees nothing, as where a driver's names collide.
 * `lose_at(n)`: the n-th error read from now is the loss, and no read after it. Returns what was
 * left of the last count: above 0 when that read never came. */
#include <stdatomic.h>
static _Atomic int g_test_fault, g_test_lose_at;
void pion_gpu_test_gles3_fault(int how) { atomic_store(&g_test_fault, how); }
int pion_gpu_test_gles3_lose_at(int n) { return atomic_exchange(&g_test_lose_at, n); }
static int take_fault(int how) {
  return atomic_compare_exchange_strong(&g_test_fault, &(int){how}, 0);
}
/* The same, and the next error read is the loss. */
static int lose_context(int how) {
  int now = take_fault(how);
  if (now) {
    atomic_store(&g_test_lose_at, 1);
  }
  return now;
}
static GLenum take_gl_error(void) {
  int n = atomic_load(&g_test_lose_at);
  while (n > 0 && !atomic_compare_exchange_weak(&g_test_lose_at, &n, n - 1)) {
  }
  return n == 1 ? GL_CONTEXT_LOST : GL_NO_ERROR;
}
#else
#define take_fault(how) 0
#define lose_context(how) 0
#define take_gl_error() GL_NO_ERROR
#endif

/* Whether the context this thread works with has been lost: any error read may be the one that takes
 * GL_CONTEXT_LOST, and drivers may report it only once. A job starts it at 0; for an adopted device
 * it is `lost`, carried from call to call, because a lost context never comes back. */
static _Thread_local int t_context_lost;

static GLenum gl_error(void) {
  GLenum e = take_gl_error();
  if (e == GL_NO_ERROR) {
    e = GL->glGetError();
  }
  if (e == GL_CONTEXT_LOST) {
    t_context_lost = 1;
  }
  return e;
}

static void drain_gl_errors(void) {
  for (int i = 0; i < 32 && gl_error() != GL_NO_ERROR; i++) {
  }
}

static int gl_status(char **err, const char *what) {
  GLenum e = gl_error();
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

/* ---- Host GL state save / restore (adopted devices, scoped per entry point) ---- */

enum {
  GL_SAVE_BUF = 1 << 0,       /* GL_COPY_WRITE_BUFFER only */
  GL_SAVE_TEX_SLOT0 = 1 << 1, /* GL_ACTIVE_TEXTURE, unit 0 tex2d, PBO, unpack params */
  GL_SAVE_PIPE = 1 << 2,      /* GL_CURRENT_PROGRAM only */
  GL_SAVE_PASS = 1 << 3,      /* full render pass */
  GL_SAVE_RT = 1 << 4,        /* target allocation and clear, no program change */
  GL_SAVE_TEX_BINDING = 1 << 5, /* validate a borrowed texture without uploading */
};

typedef struct gl_host_state {
  int flags;
  int n_tex;
  int n_ubo;
  const pg_indexed *idx;
  GLint copy_write_buf;
  GLint active_tex;
  GLint tex2d[PION_GPU_MAX_TEXTURE_BINDINGS];
  GLint sampler[PION_GPU_MAX_TEXTURE_BINDINGS];
  GLint draw_fbo;
  GLint read_fbo;
  GLint rbo;
  GLint vao;
  GLint vbo;
  GLint ubo;
  GLint pbo;
  GLint prog;
  GLint ubo_idx[PION_GPU_MAX_BINDING_SLOT + 1];
  GLint64 ubo_start[PION_GPU_MAX_BINDING_SLOT + 1];
  GLint64 ubo_size[PION_GPU_MAX_BINDING_SLOT + 1];
  GLint unpack_align;
  GLint unpack_row_len;
  GLint unpack_skip_rows;
  GLint unpack_skip_pixels;
  GLint viewport[4];
  GLboolean scissor_test;
  GLint scissor_box[4];
  GLboolean blend;
  GLint blend_src_rgb, blend_dst_rgb, blend_src_alpha, blend_dst_alpha;
  GLint blend_eq_rgb, blend_eq_alpha;
  GLboolean color_writemask[4];
  GLboolean depth_test;
  GLboolean depth_writemask;
  GLint depth_func;
  GLfloat depth_range[2];
  GLfloat line_width;
  GLboolean stencil_test;
  GLint stencil_writemask;
  GLint stencil_back_writemask;
  GLint stencil_clear;
  GLboolean rasterizer_discard;
  GLboolean sample_coverage;
  GLboolean primitive_restart;
  GLboolean sample_mask;
  GLboolean sample_alpha_to_coverage;
  GLboolean cull_face;
  GLint cull_face_mode;
  GLint front_face;
  GLboolean polygon_offset_fill;
  GLfloat polygon_offset_factor;
  GLfloat polygon_offset_units;
  GLboolean dither;
  GLfloat color_clear[4];
  GLfloat depth_clear;
} gl_host_state;

static int check_host_preconditions(const gb_device *d, char **err) {
  if (!d->adopted) {
    return PION_GPU_OK;
  }
  GLint cur_prog = 0;
  GL->glGetIntegerv(GL_CURRENT_PROGRAM, &cur_prog);
  if (cur_prog != 0) {
    GLint del_status = GL_FALSE;
    GL->glGetProgramiv((GLuint)cur_prog, GL_DELETE_STATUS, &del_status);
    if (del_status == GL_TRUE) {
      drain_gl_errors();
      pgb_set_err(err, "host current GL program is flagged for deletion");
      return PION_GPU_E_INVALID_ARGUMENT;
    }
    GLint link_status = GL_FALSE;
    GL->glGetProgramiv((GLuint)cur_prog, GL_LINK_STATUS, &link_status);
    if (link_status != GL_TRUE) {
      drain_gl_errors();
      pgb_set_err(err, "host current GL program failed to relink");
      return PION_GPU_E_INVALID_ARGUMENT;
    }
  }
  GLint tf_active = 0, tf_paused = 0;
  GL->glGetIntegerv(GL_TRANSFORM_FEEDBACK_ACTIVE, &tf_active);
  GL->glGetIntegerv(GL_TRANSFORM_FEEDBACK_PAUSED, &tf_paused);
  if (tf_active && !tf_paused) {
    drain_gl_errors();
    pgb_set_err(err, "host GL transform feedback is currently active");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  return PION_GPU_OK;
}

static void gl_state_save(const gb_device *d, gl_host_state *st, int flags) {
  memset(st, 0, sizeof *st);
  if (!d->adopted || !flags) {
    return;
  }
  st->flags = flags;
  if (flags & GL_SAVE_BUF) {
    GL->glGetIntegerv(GL_COPY_WRITE_BUFFER, &st->copy_write_buf);
  }
  if (flags & (GL_SAVE_TEX_BINDING | GL_SAVE_TEX_SLOT0 | GL_SAVE_RT)) {
    GL->glGetIntegerv(GL_ACTIVE_TEXTURE, &st->active_tex);
    GL->glActiveTexture(GL_TEXTURE0);
    GL->glGetIntegerv(GL_TEXTURE_BINDING_2D, &st->tex2d[0]);
    GL->glActiveTexture((GLenum)st->active_tex);
  }
  if (flags & GL_SAVE_TEX_SLOT0) {
    GL->glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &st->pbo);
    GL->glGetIntegerv(GL_UNPACK_ALIGNMENT, &st->unpack_align);
    GL->glGetIntegerv(GL_UNPACK_ROW_LENGTH, &st->unpack_row_len);
    GL->glGetIntegerv(GL_UNPACK_SKIP_ROWS, &st->unpack_skip_rows);
    GL->glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &st->unpack_skip_pixels);
  }
  if (flags & GL_SAVE_PIPE) {
    GL->glGetIntegerv(GL_CURRENT_PROGRAM, &st->prog);
  }
  if (flags & (GL_SAVE_RT | GL_SAVE_PASS)) {
    st->idx = d->idx;
    GL->glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &st->draw_fbo);
    GL->glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &st->read_fbo);
    GL->glGetIntegerv(GL_RENDERBUFFER_BINDING, &st->rbo);
    st->scissor_test = GL->glIsEnabled(GL_SCISSOR_TEST);
    GL->glGetBooleanv(GL_COLOR_WRITEMASK, st->color_writemask);
    GL->glGetBooleanv(GL_DEPTH_WRITEMASK, &st->depth_writemask);
    GL->glGetIntegerv(GL_STENCIL_WRITEMASK, &st->stencil_writemask);
    GL->glGetIntegerv(GL_STENCIL_BACK_WRITEMASK, &st->stencil_back_writemask);
    GL->glGetIntegerv(GL_STENCIL_CLEAR_VALUE, &st->stencil_clear);
    st->rasterizer_discard = GL->glIsEnabled(GL_RASTERIZER_DISCARD);
    GL->glGetFloatv(GL_COLOR_CLEAR_VALUE, st->color_clear);
    GL->glGetFloatv(GL_DEPTH_CLEAR_VALUE, &st->depth_clear);
  }
  if (flags & GL_SAVE_PASS) {
    st->n_tex = d->n_tex_slots;
    st->n_ubo = d->n_ubo_slots;
    GL->glGetIntegerv(GL_ACTIVE_TEXTURE, &st->active_tex);
    for (int i = 0; i < st->n_tex; i++) {
      GL->glActiveTexture(GL_TEXTURE0 + (GLenum)i);
      GL->glGetIntegerv(GL_TEXTURE_BINDING_2D, &st->tex2d[i]);
      GL->glGetIntegerv(GL_SAMPLER_BINDING, &st->sampler[i]);
    }
    GL->glActiveTexture((GLenum)st->active_tex);
    GL->glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &st->vao);
    GL->glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &st->vbo);
    GL->glGetIntegerv(GL_UNIFORM_BUFFER_BINDING, &st->ubo);
    GL->glGetIntegerv(GL_CURRENT_PROGRAM, &st->prog);
    for (int i = 0; i < st->n_ubo; i++) {
      GL->glGetIntegeri_v(GL_UNIFORM_BUFFER_BINDING, (GLuint)i, &st->ubo_idx[i]);
      GL->glGetInteger64i_v(GL_UNIFORM_BUFFER_START, (GLuint)i, &st->ubo_start[i]);
      GL->glGetInteger64i_v(GL_UNIFORM_BUFFER_SIZE, (GLuint)i, &st->ubo_size[i]);
    }
    GL->glGetIntegerv(GL_VIEWPORT, st->viewport);
    GL->glGetIntegerv(GL_SCISSOR_BOX, st->scissor_box);
    st->blend = GL->glIsEnabled(GL_BLEND);
    GL->glGetIntegerv(GL_BLEND_SRC_RGB, &st->blend_src_rgb);
    GL->glGetIntegerv(GL_BLEND_DST_RGB, &st->blend_dst_rgb);
    GL->glGetIntegerv(GL_BLEND_SRC_ALPHA, &st->blend_src_alpha);
    GL->glGetIntegerv(GL_BLEND_DST_ALPHA, &st->blend_dst_alpha);
    GL->glGetIntegerv(GL_BLEND_EQUATION_RGB, &st->blend_eq_rgb);
    GL->glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &st->blend_eq_alpha);
    st->depth_test = GL->glIsEnabled(GL_DEPTH_TEST);
    GL->glGetIntegerv(GL_DEPTH_FUNC, &st->depth_func);
    GL->glGetFloatv(GL_LINE_WIDTH, &st->line_width);
    GL->glGetFloatv(GL_DEPTH_RANGE, st->depth_range);
    st->stencil_test = GL->glIsEnabled(GL_STENCIL_TEST);
    st->primitive_restart = GL->glIsEnabled(GL_PRIMITIVE_RESTART_FIXED_INDEX);
    if (d->es_minor >= 1) {
      st->sample_mask = GL->glIsEnabled(GL_SAMPLE_MASK);
    }
    st->sample_coverage = GL->glIsEnabled(GL_SAMPLE_COVERAGE);
    st->sample_alpha_to_coverage = GL->glIsEnabled(GL_SAMPLE_ALPHA_TO_COVERAGE);
    st->cull_face = GL->glIsEnabled(GL_CULL_FACE);
    GL->glGetIntegerv(GL_CULL_FACE_MODE, &st->cull_face_mode);
    GL->glGetIntegerv(GL_FRONT_FACE, &st->front_face);
    st->polygon_offset_fill = GL->glIsEnabled(GL_POLYGON_OFFSET_FILL);
    GL->glGetFloatv(GL_POLYGON_OFFSET_FACTOR, &st->polygon_offset_factor);
    GL->glGetFloatv(GL_POLYGON_OFFSET_UNITS, &st->polygon_offset_units);
    st->dither = GL->glIsEnabled(GL_DITHER);
  }
}

static void set_enabled(GLenum cap, GLboolean on) {
  if (on) {
    GL->glEnable(cap);
  } else {
    GL->glDisable(cap);
  }
}

/* All bridge FBOs use only color attachment zero. Global setters would overwrite
 * the host's other draw buffers on contexts with independent blend state. */
static void color_mask(const pg_indexed *idx, GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
  if (idx) {
    idx->glColorMaski(0, r, g, b, a);
  } else {
    GL->glColorMask(r, g, b, a);
  }
}

static void blend_enable(const pg_indexed *idx, GLboolean on) {
  if (!idx) {
    set_enabled(GL_BLEND, on);
  } else if (on) {
    idx->glEnablei(GL_BLEND, 0);
  } else {
    idx->glDisablei(GL_BLEND, 0);
  }
}

static void blend_params(const pg_indexed *idx, GLenum sr, GLenum dr, GLenum sa, GLenum da,
                         GLenum rgb, GLenum alpha) {
  /* Advanced blend equations are only legal with the single-equation setters. */
  if (idx) {
    idx->glBlendFuncSeparatei(0, sr, dr, sa, da);
    if (rgb == alpha) {
      idx->glBlendEquationi(0, rgb);
    } else {
      idx->glBlendEquationSeparatei(0, rgb, alpha);
    }
  } else {
    GL->glBlendFuncSeparate(sr, dr, sa, da);
    if (rgb == alpha) {
      GL->glBlendEquation(rgb);
    } else {
      GL->glBlendEquationSeparate(rgb, alpha);
    }
  }
}

static void gl_state_restore(const gl_host_state *st) {
  if (!st->flags) {
    return;
  }
  if (st->flags & GL_SAVE_BUF) {
    GL->glBindBuffer(GL_COPY_WRITE_BUFFER, (GLuint)st->copy_write_buf);
  }
  if (st->flags & (GL_SAVE_TEX_BINDING | GL_SAVE_TEX_SLOT0 | GL_SAVE_RT)) {
    GL->glActiveTexture(GL_TEXTURE0);
    GL->glBindTexture(GL_TEXTURE_2D, (GLuint)st->tex2d[0]);
    GL->glActiveTexture((GLenum)st->active_tex);
  }
  if (st->flags & GL_SAVE_TEX_SLOT0) {
    GL->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, (GLuint)st->pbo);
    GL->glPixelStorei(GL_UNPACK_ALIGNMENT, st->unpack_align);
    GL->glPixelStorei(GL_UNPACK_ROW_LENGTH, st->unpack_row_len);
    GL->glPixelStorei(GL_UNPACK_SKIP_ROWS, st->unpack_skip_rows);
    GL->glPixelStorei(GL_UNPACK_SKIP_PIXELS, st->unpack_skip_pixels);
  }
  if ((st->flags & GL_SAVE_PIPE) && !(st->flags & GL_SAVE_PASS)) {
    GL->glUseProgram((GLuint)st->prog);
  }
  if (st->flags & (GL_SAVE_RT | GL_SAVE_PASS)) {
    GL->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)st->draw_fbo);
    GL->glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)st->read_fbo);
    GL->glBindRenderbuffer(GL_RENDERBUFFER, (GLuint)st->rbo);
    set_enabled(GL_SCISSOR_TEST, st->scissor_test);
    color_mask(st->idx, st->color_writemask[0], st->color_writemask[1],
               st->color_writemask[2], st->color_writemask[3]);
    GL->glDepthMask(st->depth_writemask);
    GL->glStencilMaskSeparate(GL_FRONT, (GLuint)st->stencil_writemask);
    GL->glStencilMaskSeparate(GL_BACK, (GLuint)st->stencil_back_writemask);
    GL->glClearStencil(st->stencil_clear);
    set_enabled(GL_RASTERIZER_DISCARD, st->rasterizer_discard);
    GL->glClearColor(st->color_clear[0], st->color_clear[1], st->color_clear[2], st->color_clear[3]);
    GL->glClearDepthf(st->depth_clear);
  }
  if (st->flags & GL_SAVE_PASS) {
    GL->glUseProgram((GLuint)st->prog);
    /* The VAO retains its element buffer even after the buffer name is deleted. */
    GL->glBindVertexArray((GLuint)st->vao);
    GL->glBindBuffer(GL_ARRAY_BUFFER, (GLuint)st->vbo);
    for (int i = 0; i < st->n_ubo; i++) {
      GLuint id = (GLuint)st->ubo_idx[i];
      if (id && st->ubo_size[i] > 0) {
        GL->glBindBufferRange(GL_UNIFORM_BUFFER, (GLuint)i, id, (GLintptr)st->ubo_start[i],
                              (GLsizeiptr)st->ubo_size[i]);
      } else {
        GL->glBindBufferBase(GL_UNIFORM_BUFFER, (GLuint)i, id);
      }
    }
    /* Restore generic UBO binding after indexed slots, which also update it. */
    GL->glBindBuffer(GL_UNIFORM_BUFFER, (GLuint)st->ubo);
    for (int i = 0; i < st->n_tex; i++) {
      GL->glActiveTexture(GL_TEXTURE0 + (GLenum)i);
      GL->glBindTexture(GL_TEXTURE_2D, (GLuint)st->tex2d[i]);
      GL->glBindSampler((GLuint)i, (GLuint)st->sampler[i]);
    }
    GL->glActiveTexture((GLenum)st->active_tex);
    GL->glViewport(st->viewport[0], st->viewport[1], st->viewport[2], st->viewport[3]);
    GL->glScissor(st->scissor_box[0], st->scissor_box[1], st->scissor_box[2], st->scissor_box[3]);
    blend_enable(st->idx, st->blend);
    blend_params(st->idx, st->blend_src_rgb, st->blend_dst_rgb, st->blend_src_alpha,
                 st->blend_dst_alpha, st->blend_eq_rgb, st->blend_eq_alpha);
    set_enabled(GL_DEPTH_TEST, st->depth_test);
    GL->glDepthFunc((GLenum)st->depth_func);
    GL->glLineWidth(st->line_width);
    GL->glDepthRangef(st->depth_range[0], st->depth_range[1]);
    set_enabled(GL_STENCIL_TEST, st->stencil_test);
    set_enabled(GL_PRIMITIVE_RESTART_FIXED_INDEX, st->primitive_restart);
    /* The pass only disables the mask. A false snapshot also covers ES 3.0. */
    if (st->sample_mask) {
      GL->glEnable(GL_SAMPLE_MASK);
    }
    set_enabled(GL_SAMPLE_COVERAGE, st->sample_coverage);
    set_enabled(GL_SAMPLE_ALPHA_TO_COVERAGE, st->sample_alpha_to_coverage);
    set_enabled(GL_CULL_FACE, st->cull_face);
    GL->glCullFace((GLenum)st->cull_face_mode);
    GL->glFrontFace((GLenum)st->front_face);
    set_enabled(GL_POLYGON_OFFSET_FILL, st->polygon_offset_fill);
    GL->glPolygonOffset(st->polygon_offset_factor, st->polygon_offset_units);
    set_enabled(GL_DITHER, st->dither);
  }
}

/* What saving, setting and restoring state needs to know of the current OpenGL ES 3 context. */
static int read_context(gb_device *d, char **err) {
  const char *ver = (const char *)GL->glGetString(GL_VERSION);
  if (!ver || strncmp(ver, "OpenGL ES 3", 11) != 0) {
    drain_gl_errors();
    pgb_set_err(err, "OpenGL ES 3 unavailable: current context is not OpenGL ES 3.x");
    return PION_GPU_E_UNSUPPORTED;
  }
  d->es_minor = (ver[11] == '.' && ver[12] >= '0' && ver[12] <= '9') ? (ver[12] - '0') : 0;
  GLint max_tex = 0, max_ubo = 0;
  GL->glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &max_tex);
  GL->glGetIntegerv(GL_MAX_UNIFORM_BUFFER_BINDINGS, &max_ubo);
  if (max_tex < 0) {
    max_tex = 0;
  }
  if (max_tex > PION_GPU_MAX_TEXTURE_BINDINGS) {
    max_tex = PION_GPU_MAX_TEXTURE_BINDINGS;
  }
  if (max_ubo < 0) {
    max_ubo = 0;
  }
  if (max_ubo > PION_GPU_MAX_BINDING_SLOT + 1) {
    max_ubo = PION_GPU_MAX_BINDING_SLOT + 1;
  }
  d->n_tex_slots = max_tex;
  d->n_ubo_slots = max_ubo;
  if (d->es_minor >= 2) {
    d->idx = &g_gl.indexed_core;
  } else if (ext_supported("GL_EXT_draw_buffers_indexed")) {
    d->idx = &g_gl.indexed_ext;
  } else if (ext_supported("GL_OES_draw_buffers_indexed")) {
    d->idx = &g_gl.indexed_oes;
  }
  if (d->idx && !d->idx->ready) {
    pgb_set_err(err, "missing indexed draw buffer entry points");
    return PION_GPU_E_UNSUPPORTED;
  }
  return PION_GPU_OK;
}

static void fill_caps(pgb_caps *caps) {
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
}

#ifndef PION_GPU_HOST_ONLY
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
#endif

int pgb_device_new(void **out, pgb_caps *caps, char **err) {
#ifdef PION_GPU_HOST_ONLY
  (void)out, (void)caps;
  pgb_set_err(err, "self-created GLES3 devices are disabled under PION_GPU_HOST_ONLY");
  return PION_GPU_E_UNSUPPORTED;
#else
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
  fill_caps(caps);
  drain_gl_errors();
  if (pgb_leave(d) != PION_GPU_OK) {
    pgb_device_free(d);
    pgb_set_err(err, "OpenGL ES 3: cannot restore the thread's EGL bindings");
    return PION_GPU_E_DEVICE_LOST;
  }
  *out = d;
  return PION_GPU_OK;
#endif
}

void pgb_device_free(void *dev) {
  gb_device *d = (gb_device *)dev;
  if (!d) {
    return;
  }
#ifndef PION_GPU_HOST_ONLY
  if (!d->adopted) {
    if (d->surf) {
      GL->eglDestroySurface(g_dpy, d->surf);
    }
    GL->eglDestroyContext(g_dpy, d->ctx);
  }
#endif
  if (d->share && GL->eglGetCurrentContext() == (EGLContext)d->host_ctx) {
    GL->glDeleteSync(d->share);
  }
  free(d);
}

/* Saves the calling thread's EGL bindings, then makes this device's context current; the
 * bindings are restored by `pgb_leave`, or here when the switch fails. Adopted devices never
 * switch contexts and only verify the host context is still current. */
int pgb_enter(void *dev) {
  gb_device *d = (gb_device *)dev;
  if (d->adopted) {
    if (!g_gl.eglGetCurrentContext || g_gl.eglGetCurrentContext() != (EGLContext)d->host_ctx) {
      return PION_GPU_E_DEVICE_LOST;
    }
    if (d->host_dpy &&
        (!g_gl.eglGetCurrentDisplay || g_gl.eglGetCurrentDisplay() != (EGLDisplay)d->host_dpy)) {
      return PION_GPU_E_DEVICE_LOST;
    }
    d->current = 1;
    t_context_lost = d->lost;
    if (!d->batch) {
      drain_gl_errors();
    }
    return PION_GPU_OK;
  }
#ifdef PION_GPU_HOST_ONLY
  return PION_GPU_E_UNSUPPORTED;
#else
  egl_save(&d->saved);
  if (!GL->eglBindAPI(EGL_OPENGL_ES_API) ||
      !GL->eglMakeCurrent(g_dpy, d->surf, d->surf, d->ctx)) {
    (void)egl_restore(&d->saved); /* the call fails DEVICE_LOST either way */
    return PION_GPU_E_DEVICE_LOST;
  }
  d->current = 1;
  drain_gl_errors();
  return PION_GPU_OK;
#endif
}

int pgb_leave(void *dev) {
  gb_device *d = (gb_device *)dev;
  d->current = 0;
  if (d->adopted) {
    d->lost = t_context_lost;
    return PION_GPU_OK;
  }
#ifdef PION_GPU_HOST_ONLY
  return PION_GPU_OK;
#else
  return egl_restore(&d->saved);
#endif
}

int pgb_in_batch(void *dev) { return ((gb_device *)dev)->batch; }

/* GL keeps a set of error flags. Read all of them at the boundary, even with
 * no message requested. A loss may be reported just once, after another error. */
static int batch_status(char **err) {
  GLenum first = GL_NO_ERROR;
  for (int i = 0; i < 32; i++) {
    GLenum e = gl_error();
    if (e == GL_NO_ERROR) {
      break;
    }
    if (first == GL_NO_ERROR || e == GL_OUT_OF_MEMORY) {
      first = e;
    }
  }
  if (t_context_lost) {
    pgb_set_err(err, "the context is lost");
    return PION_GPU_E_DEVICE_LOST;
  }
  if (first == GL_NO_ERROR) {
    return PION_GPU_OK;
  }
  char buf[96];
  snprintf(buf, sizeof buf, "GL error 0x%04x in GLES3 batch", (unsigned)first);
  pgb_set_err(err, buf);
  return first == GL_OUT_OF_MEMORY ? PION_GPU_E_OUT_OF_MEMORY : PION_GPU_E_IO;
}

int pgb_gles3_batch(void *dev, int begin, char **err) {
  gb_device *d = (gb_device *)dev;
  if (begin == d->batch) {
    pgb_set_err(err, begin ? "GLES3 batch already open" : "no GLES3 batch open");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  if (begin) {
    if (t_context_lost) {
      return PION_GPU_E_DEVICE_LOST;
    }
    int rc = check_host_preconditions(d, err);
    if (rc != PION_GPU_OK) {
      return t_context_lost ? PION_GPU_E_DEVICE_LOST : rc;
    }
    rc = batch_status(err);
    d->batch = rc == PION_GPU_OK;
    return rc;
  }
  /* Don't leave bridge objects bound across the host's reset. In particular,
   * deleting a buffer still in an indexed slot can reset the generic UBO
   * binding even after the host has rebound it. Do this also on GL failure. */
  GL->glBindFramebuffer(GL_FRAMEBUFFER, 0);
  GL->glBindBuffer(GL_ARRAY_BUFFER, 0);
  for (int i = 0; i < d->n_ubo_slots; i++) {
    if (d->batch_ubo[i]) {
      GL->glBindBufferBase(GL_UNIFORM_BUFFER, (GLuint)i, 0);
      d->batch_ubo[i] = 0;
    }
  }
  while (d->batch_textures > 0) {
    GLuint unit = (GLuint)--d->batch_textures;
    GL->glActiveTexture(GL_TEXTURE0 + unit);
    GL->glBindTexture(GL_TEXTURE_2D, 0);
    GL->glBindSampler(unit, 0);
  }
  d->batch = 0;
  return batch_status(err);
}

/* ---- Buffers ---- */

int pgb_buffer_new(void *dev, int usage, const void *data, size_t len, void **out) {
  gb_device *d = (gb_device *)dev;
  gb_buffer *b = (gb_buffer *)calloc(1, sizeof *b);
  if (!b) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  gl_host_state st;
  gl_state_save(d, &st, GL_SAVE_BUF);
  GL->glGenBuffers(1, &b->id);
  GL->glBindBuffer(GL_COPY_WRITE_BUFFER, b->id);
  GL->glBufferData(GL_COPY_WRITE_BUFFER, (GLsizeiptr)len, data,
                   usage == PION_GPU_BUF_UNIFORM ? GL_DYNAMIC_DRAW : GL_STATIC_DRAW);
  GL->glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
  int rc = gl_status(NULL, "glBufferData");
  if (rc != PION_GPU_OK) {
    GL->glDeleteBuffers(1, &b->id);
    gl_state_restore(&st);
    free(b);
    return rc;
  }
  gl_state_restore(&st);
  *out = b;
  return PION_GPU_OK;
}

int pgb_buffer_write(void *dev, void *buf, size_t offset, const void *data, size_t len) {
  gb_device *d = (gb_device *)dev;
  gb_buffer *b = (gb_buffer *)buf;
  const int batch = d->batch;
  gl_host_state st;
  if (!batch) {
    gl_state_save(d, &st, GL_SAVE_BUF);
  }
  GL->glBindBuffer(GL_COPY_WRITE_BUFFER, b->id);
  GL->glBufferSubData(GL_COPY_WRITE_BUFFER, (GLintptr)offset, (GLsizeiptr)len, data);
  GL->glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
  if (batch) {
    return PION_GPU_OK;
  }
  int rc = gl_status(NULL, "glBufferSubData");
  gl_state_restore(&st);
  return rc;
}

void pgb_buffer_free(void *dev, void *buf) {
  gb_device *d = (gb_device *)dev;
  gb_buffer *b = (gb_buffer *)buf;
  if (d->current) {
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
  gb_device *d = (gb_device *)dev;
  if (d->adopted && mipmaps) {
    pgb_set_err(err, "mipmapped texture_new is not supported on adopted GLES3 devices");
    return PION_GPU_E_UNSUPPORTED;
  }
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
  t->owned = 1;
  gl_host_state st;
  gl_state_save(d, &st, GL_SAVE_TEX_SLOT0);
  GL->glGenTextures(1, &t->id);
  GL->glActiveTexture(GL_TEXTURE0);
  GL->glBindTexture(GL_TEXTURE_2D, t->id);
  GL->glTexStorage2D(GL_TEXTURE_2D, mipmaps ? mip_levels(w, h) : 1, ifmt, w, h);
  if (d->adopted) {
    GL->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    GL->glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    GL->glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    GL->glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
  }
  GL->glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  GL->glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, f, type, data);
  int rc = gl_status(err, "texture upload");
  if (rc == PION_GPU_OK && mipmaps) {
    GL->glGenerateMipmap(GL_TEXTURE_2D);
    GLenum e = gl_error();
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
    gl_state_restore(&st);
    free(t);
    return rc;
  }
  gl_state_restore(&st);
  *out = t;
  return PION_GPU_OK;
}

void pgb_texture_free(void *dev, void *tex) {
  gb_device *d = (gb_device *)dev;
  gb_texture *t = (gb_texture *)tex;
  if (d->current && t->owned) {
    GL->glDeleteTextures(1, &t->id);
  }
  free(t);
}

int pgb_texture_generate_mipmaps(void *dev, void *tex, char **err) {
#ifdef PION_GPU_HOST_ONLY
  (void)dev, (void)tex;
  pgb_set_err(err, "generate_mipmaps is disabled under PION_GPU_HOST_ONLY");
  return PION_GPU_E_UNSUPPORTED;
#else
  gb_device *d = (gb_device *)dev;
  if (d->adopted) {
    pgb_set_err(err, "generate_mipmaps is not supported on adopted GLES3 devices");
    return PION_GPU_E_UNSUPPORTED;
  }
  GL->glActiveTexture(GL_TEXTURE0);
  GL->glBindTexture(GL_TEXTURE_2D, ((gb_texture *)tex)->id);
  GL->glGenerateMipmap(GL_TEXTURE_2D);
  GLenum e = gl_error();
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
#endif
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
  gb_device *d = (gb_device *)dev;
  gb_sampler *s = (gb_sampler *)samp;
  if (d->current) {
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
  if (r->color_owned && r->color.id) {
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
  gb_device *d = (gb_device *)dev;
  gb_rt *r = (gb_rt *)calloc(1, sizeof *r);
  if (!r) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  r->w = w;
  r->h = h;
  r->samples = samples;
  r->has_depth = depth_fmt != PION_GPU_FMT_NONE;
  r->has_color = fmt != PION_GPU_FMT_NONE;
  r->color_owned = r->has_color;
  r->color.owned = r->has_color;
  r->dtex.owned = r->has_depth;
  GLenum ifmt = 0, f, type, difmt = 0;
  int bpp;
  if (r->has_color) {
    fmt_gl(fmt, &ifmt, &f, &type, &bpp);
  }
  if (r->has_depth) {
    fmt_gl(depth_fmt, &difmt, &f, &type, &bpp);
  }
  gl_host_state st;
  gl_state_save(d, &st, GL_SAVE_RT);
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
    gl_state_restore(&st);
    free(r);
    return rc;
  }
  /* Zero the new target (and its depth to 1) so it never shows earlier memory. */
  GL->glBindFramebuffer(GL_FRAMEBUFFER, r->msaa_fbo ? r->msaa_fbo : r->fbo);
  GL->glDisable(GL_RASTERIZER_DISCARD);
  GL->glDisable(GL_SCISSOR_TEST);
  color_mask(d->idx, 1, 1, 1, 1);
  GL->glDepthMask(1);
  GL->glStencilMask(0xFFu);
  GL->glClearColor(0, 0, 0, 0);
  GL->glClearDepthf(1.0f);
  GL->glClearStencil(0);
  GL->glClear((r->has_color ? GL_COLOR_BUFFER_BIT : 0) |
              (r->has_depth ? GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT : 0));
  if (r->msaa_fbo) {
    /* The resolved textures too: depth sampled before any pass reads 1. */
    GL->glBindFramebuffer(GL_FRAMEBUFFER, r->fbo);
    GL->glClear(GL_COLOR_BUFFER_BIT | (r->has_depth ? GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT : 0));
  }
  if (!d->adopted) {
    GL->glBindFramebuffer(GL_FRAMEBUFFER, 0);
  }
  gl_state_restore(&st);
  *out = r;
  *color = r->has_color ? &r->color : NULL;
  *depth = r->dtex.id ? &r->dtex : NULL;
  return PION_GPU_OK;
}

void pgb_rt_free(void *dev, void *rt) {
  gb_device *d = (gb_device *)dev;
  gb_rt *r = (gb_rt *)rt;
  if (d->current) {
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
  if (lose_context(4)) {
    ok = 0;
  }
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

/* Everything of a pipeline but its vertex array (`vao` 0), in the current context: vertex arrays
 * are the one object here that contexts never share. A job is asked whether it was `cancelled`
 * (NULL: never) after each step, so that nobody waits for more than the step the driver is in. */
static int build_program(gb_device *d, const pgb_pipeline_desc *pd, gb_pipeline **out,
                         int64_t *ub_min_size, pgb_cancelled_fn cancelled, void *ctx, char **err) {
  if (!pd->glsl_vertex[0] || !pd->glsl_fragment[0]) {
    pgb_set_err(err, "the gles3 backend needs glsl_vertex and glsl_fragment");
    return PION_GPU_E_SHADER_COMPILE;
  }
  int rc = check_host_preconditions(d, err);
  if (rc != PION_GPU_OK) {
    return rc;
  }
  char *vsrc = wrap_vertex(pd->glsl_vertex, err, &rc);
  if (!vsrc) {
    return rc;
  }
  char *fsrc = wrap_fragment(pd->glsl_fragment, err, &rc);
  if (!fsrc) {
    free(vsrc);
    return rc;
  }
  gl_host_state st;
  gl_state_save(d, &st, GL_SAVE_PIPE);
  PG_COMPILE_POINT(0);
  GLuint vs = compile(GL_VERTEX_SHADER, vsrc, "vertex shader", err, &rc);
  free(vsrc);
  if (!vs) {
    free(fsrc);
    gl_state_restore(&st);
    return rc;
  }
  if (cancelled && cancelled(ctx)) {
    free(fsrc);
    GL->glDeleteShader(vs);
    gl_state_restore(&st);
    return PION_GPU_E_INVALID_HANDLE;
  }
  GLuint fs = compile(GL_FRAGMENT_SHADER, fsrc, "fragment shader", err, &rc);
  free(fsrc);
  if (fs && cancelled && cancelled(ctx)) {
    GL->glDeleteShader(fs);
    fs = 0;
    rc = PION_GPU_E_INVALID_HANDLE;
  }
  if (!fs) {
    GL->glDeleteShader(vs);
    gl_state_restore(&st);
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
  PG_COMPILE_POINT(1);
  if (lose_context(5)) {
    ok = 0;
  }
  (void)lose_context(3);
  if (!ok) {
    if (err && !*err) {
      *err = shader_log(prog, 1, "link");
    }
    GL->glDeleteProgram(prog);
    gl_state_restore(&st);
    return PION_GPU_E_PIPELINE_LINK;
  }
  gb_pipeline *p = (gb_pipeline *)calloc(1, sizeof *p);
  if (!p) {
    GL->glDeleteProgram(prog);
    gl_state_restore(&st);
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
  gl_state_restore(&st);
  if (rc != PION_GPU_OK) {
    GL->glDeleteProgram(prog);
    free(p);
    return rc;
  }
  *out = p;
  return PION_GPU_OK;
}

/* Whether `p` was compiled by a job in a context that does not share with the current one. */
static int is_foreign(const gb_pipeline *p) {
  return p->sync && (!GL->glIsSync(p->sync) || !GL->glIsProgram(p->prog));
}

int pgb_pipeline_new(void *dev, const pgb_pipeline_desc *pd, void **out, int64_t *ub_min_size,
                     char **err) {
  gb_pipeline *p = NULL;
  int rc = build_program((gb_device *)dev, pd, &p, ub_min_size, NULL, NULL, err);
  if (rc != PION_GPU_OK) {
    return rc;
  }
  GL->glGenVertexArrays(1, &p->vao);
  rc = gl_status(err, "pipeline");
  if (rc != PION_GPU_OK) {
    pgb_pipeline_free(dev, p);
    return rc;
  }
  *out = p;
  return PION_GPU_OK;
}

void pgb_pipeline_free(void *dev, void *pipe) {
  gb_device *d = (gb_device *)dev;
  gb_pipeline *p = (gb_pipeline *)pipe;
  if (d->current && !is_foreign(p)) {
    if (p->vao) {
      GL->glDeleteVertexArrays(1, &p->vao);
    }
    if (p->sync) {
      GL->glDeleteSync(p->sync);
    }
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

const int pgb_free_needs_device_thread = 1; /* the host's context is current nowhere else */

/* A job's context: the adopted device's own description, never used to enter the host's context.
 * Its GL calls go to whatever context is current on the running thread, which must share objects
 * with the host's. */
int pgb_job_open(void *dev, void **job, char **err) {
  (void)err;
  gb_device *j = (gb_device *)malloc(sizeof *j);
  if (!j) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  const gb_device *d = (const gb_device *)dev;
  memset(j, 0, sizeof *j); /* not a copy: `current` belongs to the device lock */
  j->adopted = 1;
  j->host_dpy = d->host_dpy;
  j->host_ctx = d->host_ctx;
  j->share = d->share;
  *job = j;
  return PION_GPU_OK;
}

void pgb_job_close(void *job) { free(job); }

/* The status of what this thread did with GL: `rc`, but DEVICE_LOST once the loss of the context has
 * shown in any error read. Whatever else failed did so because of that. */
static int or_context_lost(int rc, char **err) {
  drain_gl_errors();
  if (!t_context_lost || rc == PION_GPU_E_DEVICE_LOST) {
    return rc;
  }
  free(*err);
  *err = NULL;
  pgb_set_err(err, "the context is lost");
  return PION_GPU_E_DEVICE_LOST;
}

/* Waits, on the compiling thread, until the programs, their uniform values and the draws made with
 * them are complete, which is what makes the programs usable from the host's context. Bounded: a
 * context that never gets there is reported lost, so the job always ends. */
#define JOB_FENCE_SLICE_NS 1000000000ull
#define JOB_FENCE_SLICES 10
static int fence_batch(void **pipes, int n, pgb_cancelled_fn cancelled, void *ctx, char **err) {
  for (int i = 0; i < n; i++) {
    gb_pipeline *p = (gb_pipeline *)pipes[i];
    p->sync = GL->glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (!p->sync) {
      drain_gl_errors();
      pgb_set_err(err, "the compiling context is lost");
      return PION_GPU_E_DEVICE_LOST;
    }
  }
  GLsync last = ((gb_pipeline *)pipes[n - 1])->sync;
  const int fails = take_fault(1), hangs = take_fault(2);
  for (int k = 0; k < JOB_FENCE_SLICES; k++) {
    GLenum w = fails   ? GL_WAIT_FAILED
               : hangs ? GL_TIMEOUT_EXPIRED
                       : GL->glClientWaitSync(last, GL_SYNC_FLUSH_COMMANDS_BIT, JOB_FENCE_SLICE_NS);
    if (w == GL_WAIT_FAILED) {
      break;
    }
    if (w != GL_TIMEOUT_EXPIRED) {
      return PION_GPU_OK;
    }
    if (cancelled(ctx)) {
      return PION_GPU_E_INVALID_HANDLE;
    }
  }
  drain_gl_errors();
  pgb_set_err(err, "the compiling context is lost or hung");
  return PION_GPU_E_DEVICE_LOST;
}

/* What the warm-up draws of one batch share. */
typedef struct gb_warm {
  gb_device d; /* the running thread's context, as `render_pass_core` wants it described */
  void *vb, *ub, *tex, *samp; /* zeroes, a texel, a sampler: enough for any pipeline of the batch */
  void *rt;                   /* 1x1, kept while the next pipeline draws into the same formats */
  int fmt, depth_fmt, samples;
} gb_warm;
static int warm_open(gb_warm *w, const gb_device *job, const pgb_pipeline_desc *pds, int n,
                     const int64_t *ub_min_size, char **err);
static int warm_draw(gb_warm *w, gb_pipeline *p, const pgb_pipeline_desc *pd, char **err);
static void warm_close(gb_warm *w);

#define NOT_SHARED "the pipeline job ran in a context that shares no objects with the host's"

/* Compiles the batch, then draws once with each program (`warm_draw`), then fences it all. Never in
 * the adopted context, which is refused before a single error is read in it: every read there belongs
 * to a call on the device (`pgb_enter`), so the one report GL makes of a loss cannot be taken by a
 * job, which has no way to tell the device. */
int pgb_job_compile(void *job, const pgb_pipeline_desc *pds, int n, void **out, int64_t *ub_min_size,
                    pgb_cancelled_fn cancelled, void *ctx, int *failed, char **err) {
  gb_device *d = (gb_device *)job;
  *failed = -1;
  for (int i = 0; i < n; i++) {
    out[i] = NULL;
  }
  EGLContext cur = GL->eglGetCurrentContext();
  if (!cur) {
    pgb_set_err(err, "no EGL context is current on the thread running the pipeline job");
    return PION_GPU_E_DEVICE_LOST;
  }
  if (d->host_dpy && GL->eglGetCurrentDisplay() != (EGLDisplay)d->host_dpy) {
    pgb_set_err(err, "the pipeline job runs on another EGL display than the host's");
    return PION_GPU_E_DEVICE_LOST;
  }
  if (cur == (EGLContext)d->host_ctx) {
    pgb_set_err(err, "the pipeline job ran in the adopted context: it needs one of its own that shares"
                     " objects with it");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  d->current = 1;
  t_context_lost = 0;
  drain_gl_errors();
  int rc = PION_GPU_OK;
  if (d->share && !GL->glIsSync(d->share) && !take_fault(8)) {
    pgb_set_err(err, NOT_SHARED); /* found now, before there is a program the host cannot free */
    rc = PION_GPU_E_INVALID_ARGUMENT;
  }
  for (int i = 0; i < n && rc == PION_GPU_OK && !t_context_lost; i++) {
    if (cancelled(ctx)) {
      rc = PION_GPU_E_INVALID_HANDLE;
      break;
    }
    gb_pipeline *p = NULL;
    rc = build_program(d, &pds[i], &p, ub_min_size + (size_t)i * (PION_GPU_MAX_BINDING_SLOT + 1),
                       cancelled, ctx, err);
    if (rc != PION_GPU_OK) {
      *failed = i;
    }
    out[i] = p;
  }
  char *note = NULL;
  if (rc == PION_GPU_OK && !t_context_lost) {
    gb_warm w;
    char *why = NULL, buf[256];
    if (warm_open(&w, d, pds, n, ub_min_size, &why) != PION_GPU_OK) {
      snprintf(buf, sizeof buf, "no warm-up draws: %s", why ? why : "out of memory");
      pgb_set_err(&note, buf);
    } else {
      for (int i = 0; i < n && rc == PION_GPU_OK && !t_context_lost; i++) {
        if (cancelled(ctx)) {
          rc = PION_GPU_E_INVALID_HANDLE;
        } else if (warm_draw(&w, (gb_pipeline *)out[i], &pds[i], &why) != PION_GPU_OK && !note) {
          snprintf(buf, sizeof buf, "pipeline %d: no warm-up draw: %s", i, why ? why : "out of memory");
          pgb_set_err(&note, buf); /* the first failure; the others are tried all the same */
        }
      }
    }
    warm_close(&w);
    free(why);
    if (rc == PION_GPU_OK && !t_context_lost) {
      rc = fence_batch(out, n, cancelled, ctx, err);
    }
  }
  rc = or_context_lost(rc, err);
  if (rc == PION_GPU_E_DEVICE_LOST) {
    *failed = -1; /* no pipeline's fault */
  }
  if (rc != PION_GPU_OK) {
    pgb_job_discard(job, out, n);
    free(note);
    return rc;
  }
  if (note) {
    *err = note; /* the pipelines are good all the same: `pion_gpu_pipeline_job_finish` hands it on */
  }
  return rc;
}

void pgb_job_discard(void *job, void **pipes, int n) {
  for (int i = n - 1; i >= 0; i--) {
    if (pipes[i]) {
      pgb_pipeline_free(job, pipes[i]);
      pipes[i] = NULL;
    }
  }
}

int pgb_job_adopt(void *dev, void **pipes, int n, char **err) {
  (void)dev;
  int rc = PION_GPU_OK;
  char *why = NULL;
  for (int i = 0; i < n && rc == PION_GPU_OK; i++) {
    if (is_foreign((const gb_pipeline *)pipes[i])) {
      pgb_set_err(&why, NOT_SHARED);
      rc = PION_GPU_E_INVALID_ARGUMENT;
    }
  }
  for (int i = 0; i < n && rc == PION_GPU_OK; i++) {
    gb_pipeline *p = (gb_pipeline *)pipes[i];
    if (p->sync) {
      GL->glDeleteSync(p->sync);
      p->sync = NULL;
    }
    GL->glGenVertexArrays(1, &p->vao);
  }
  (void)lose_context(7);
  if (rc == PION_GPU_OK) {
    rc = gl_status(&why, "pipeline");
  }
  rc = or_context_lost(rc, &why);
  if (why && err && !*err) {
    *err = why;
  } else {
    free(why);
  }
  return rc;
}

/* ---- Render pass ---- */

static void apply_pipeline(const gb_device *d, const gb_pipeline *p) {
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
  blend_enable(d->idx, p->blend_enabled);
  if (p->blend_enabled) {
    blend_params(d->idx, blend_gl(p->src_rgb), blend_gl(p->dst_rgb), blend_gl(p->src_alpha),
                 blend_gl(p->dst_alpha), op_gl(p->op_rgb), op_gl(p->op_alpha));
  }
}

static int render_pass_core(gb_device *d, gb_rt *rt, const pgb_pass *pass, const pgb_draw *draws,
                            int n, int is_host, char **err) {
  const int batch = d->batch;
  gl_host_state st;
  if (!batch) {
    int pre = check_host_preconditions(d, err);
    if (pre != PION_GPU_OK) {
      return pre;
    }
    gl_state_save(d, &st, GL_SAVE_PASS);
  }
  GL->glBindFramebuffer(GL_FRAMEBUFFER, rt->msaa_fbo ? rt->msaa_fbo : rt->fbo);
  GL->glDisable(GL_RASTERIZER_DISCARD);
  GL->glDisable(GL_STENCIL_TEST);
  GL->glDisable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
  if (d->es_minor >= 1) {
    GL->glDisable(GL_SAMPLE_MASK);
  }
  GL->glDisable(GL_SAMPLE_COVERAGE);
  GL->glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
  GL->glDisable(GL_DITHER);
  GL->glDisable(GL_SCISSOR_TEST);
  color_mask(d->idx, 1, 1, 1, 1);
  GL->glLineWidth(1.0f);
  GL->glDepthRangef(0.0f, 1.0f);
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
    const pgb_draw *dr = &draws[i];
    if (dr->count == 0 || dr->instance_count == 0 || (dr->has_scissor && (dr->sw == 0 || dr->sh == 0))) {
      continue;
    }
    const gb_pipeline *p = (const gb_pipeline *)dr->pipeline;
    if (p != cur) {
      apply_pipeline(d, p);
      cur = p;
      if (batch && p->n_tb > d->batch_textures) {
        d->batch_textures = p->n_tb;
      }
    }
    if (dr->has_scissor) {
      GL->glEnable(GL_SCISSOR_TEST);
      GL->glScissor(dr->sx, dr->sy, dr->sw, dr->sh);
    } else {
      GL->glDisable(GL_SCISSOR_TEST);
    }
    /* Each attribute reads its own stream; per-instance streams advance once per instance. */
    for (int a = 0; a < p->n_attrs; a++) {
      const pgb_attr *at = &p->attrs[a];
      GLuint loc = (GLuint)at->location;
      int stride = p->stream_stride[at->slot];
      const void *off = (const void *)(intptr_t)at->offset;
      GL->glBindBuffer(GL_ARRAY_BUFFER, ((const gb_buffer *)dr->vertex_buffers[at->slot])->id);
      GL->glEnableVertexAttribArray(loc);
      if (at->format == PION_GPU_VF_UINT32) {
        GL->glVertexAttribIPointer(loc, 1, GL_UNSIGNED_INT, stride, off);
      } else {
        GL->glVertexAttribPointer(loc, at->format + 1, GL_FLOAT, 0, stride, off);
      }
      GL->glVertexAttribDivisor(loc, p->stream_step[at->slot] == PION_GPU_STEP_INSTANCE ? 1 : 0);
    }
    for (int u = 0; u < dr->n_uniforms; u++) {
      if (batch) {
        d->batch_ubo[dr->uniform_slot[u]] = 1;
      }
      GL->glBindBufferBase(GL_UNIFORM_BUFFER, (GLuint)dr->uniform_slot[u],
                           ((const gb_buffer *)dr->uniform_buffer[u])->id);
    }
    for (int t = 0; t < p->n_tb; t++) {
      GLuint tex = 0, samp = 0;
      for (int k = 0; k < dr->n_textures; k++) {
        if (dr->textures[k].tex_slot == p->tb_tex[t]) {
          tex = ((const gb_texture *)dr->textures[k].texture)->id;
        }
        if (dr->textures[k].samp_slot == p->tb_samp[t]) {
          samp = ((const gb_sampler *)dr->textures[k].sampler)->id;
        }
      }
      GL->glActiveTexture(GL_TEXTURE0 + (GLenum)t);
      GL->glBindTexture(GL_TEXTURE_2D, tex);
      GL->glBindSampler((GLuint)t, samp);
    }
    if (dr->index_buffer) {
      int isz = dr->index_is_u32 ? 4 : 2;
      GL->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ((const gb_buffer *)dr->index_buffer)->id);
      GL->glDrawElementsInstanced(cur->mode, dr->count, dr->index_is_u32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT,
                                  (const void *)((intptr_t)dr->first * isz), dr->instance_count);
    } else {
      GL->glDrawArraysInstanced(cur->mode, dr->first, dr->count, dr->instance_count);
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
#ifndef PION_GPU_HOST_ONLY
  if (!is_host) {
    GL->glBindFramebuffer(GL_FRAMEBUFFER, 0);
    GL->glFinish();
  }
#else
  (void)is_host;
#endif
  if (batch) {
    return PION_GPU_OK;
  }
  int rc = gl_status(err, "render pass");
  gl_state_restore(&st);
  return rc;
}

/* ---- Warm-up draws (pipeline jobs) ----
 *
 * Drivers finish a program when it is first drawn with: only then do they know the target's format
 * and samples, the blend and depth state and the vertex layout. One draw into a 1x1 target of the
 * descriptor's formats, with its state, moves that to the job's thread. Every input is zero, but a
 * shader can make a triangle out of nothing (`gl_VertexID`), so the pixel may be drawn: a query that
 * would count it keeps the draws from being made. What the descriptor does not say is guessed: a
 * depth buffer beside a color is 32-bit float, textures are RGBA8, buffers hold nothing. */

#ifdef PION_GPU_TESTING
/* C suite only: the next warm-up draw makes a GL error; how many draws there were. */
static _Atomic int g_test_warm_fault, g_test_warm_draws;
void pion_gpu_test_gles3_fail_warm_up(void) { atomic_store(&g_test_warm_fault, 1); }
int pion_gpu_test_gles3_warm_ups(void) { return atomic_load(&g_test_warm_draws); }
#endif

static int topo_verts(const pgb_pipeline_desc *pd) {
  return pd->topology == PION_GPU_TOPO_LINES ? 2 : pd->topology == PION_GPU_TOPO_POINTS ? 1 : 3;
}

/* Whether a draw would show in the result of a query the application has begun in this context.
 * (GL_TIME_ELAPSED_EXT may run on: it measures all of `run` in any case.) */
static int query_counts_draws(const gb_device *d) {
  static const GLenum targets[] = {GL_ANY_SAMPLES_PASSED, GL_ANY_SAMPLES_PASSED_CONSERVATIVE,
                                   GL_PRIMITIVES_GENERATED};
  const int primitives = d->es_minor >= 2 || ext_supported("GL_EXT_geometry_shader") ||
                         ext_supported("GL_OES_geometry_shader") ||
                         ext_supported("GL_EXT_tessellation_shader") ||
                         ext_supported("GL_OES_tessellation_shader");
  for (int i = 0; i < (primitives ? 3 : 2); i++) {
    GLint id = 0;
    GL->glGetQueryiv(targets[i], GL_CURRENT_QUERY, &id);
    if (id) {
      return 1;
    }
  }
  return 0;
}

static int warm_open(gb_warm *w, const gb_device *job, const pgb_pipeline_desc *pds, int n,
                     const int64_t *ub_min_size, char **err) {
  static const pgb_sampler_desc plain = {PION_GPU_ADDR_CLAMP, PION_GPU_ADDR_CLAMP, PION_GPU_FILTER_NEAREST,
                                         PION_GPU_FILTER_NEAREST, PION_GPU_CMP_NONE};
  memset(w, 0, sizeof *w);
  w->d = *job;
  int rc = read_context(&w->d, err);
  if (rc != PION_GPU_OK) {
    return rc;
  }
  if (query_counts_draws(&w->d)) {
    pgb_set_err(err, "a query that counts draws is active in the job's context");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  size_t vb = 16, ub = 16;
  for (int i = 0; i < n; i++) {
    for (int k = 0; k < pds[i].n_streams; k++) {
      size_t need = (size_t)pds[i].stream_stride[k] * (size_t)topo_verts(&pds[i]);
      vb = need > vb ? need : vb;
    }
    for (int k = 0; k <= PION_GPU_MAX_BINDING_SLOT; k++) {
      int64_t need = ub_min_size[(size_t)i * (PION_GPU_MAX_BINDING_SLOT + 1) + (size_t)k];
      ub = need > (int64_t)ub ? (size_t)need : ub;
    }
  }
  void *zeroes = calloc(1, vb > ub ? vb : ub);
  if (!zeroes) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  rc = pgb_buffer_new(&w->d, PION_GPU_BUF_VERTEX, zeroes, vb, &w->vb);
  if (rc == PION_GPU_OK) {
    rc = pgb_buffer_new(&w->d, PION_GPU_BUF_UNIFORM, zeroes, ub, &w->ub);
  }
  free(zeroes);
  if (rc == PION_GPU_OK) {
    rc = pgb_texture_new(&w->d, 1, 1, PION_GPU_FMT_RGBA8_UNORM, 0, NULL, &w->tex, err);
  }
  if (rc == PION_GPU_OK) {
    rc = pgb_sampler_new(&w->d, &plain, &w->samp);
  }
  return rc;
}

static int warm_draw(gb_warm *w, gb_pipeline *p, const pgb_pipeline_desc *pd, char **err) {
  static const pgb_pass pass = {1, {0.0f, 0.0f, 0.0f, 0.0f}, 1, 1.0f, 0, 0, 1, 1};
  int fmt = pd->depth_only ? PION_GPU_FMT_NONE : pd->color_format;
  int depth_fmt = pd->depth_only   ? pd->color_format
                  : pd->has_depth ? PION_GPU_FMT_DEPTH32_FLOAT
                                  : PION_GPU_FMT_NONE;
  if (!w->rt || w->fmt != fmt || w->depth_fmt != depth_fmt || w->samples != pd->sample_count) {
    void *color, *depth;
    if (w->rt) {
      pgb_rt_free(&w->d, w->rt);
      w->rt = NULL;
    }
    int rc = pgb_rt_new(&w->d, 1, 1, fmt, depth_fmt, pd->sample_count, 0, &w->rt, &color, &depth, err);
    if (rc != PION_GPU_OK) {
      return rc;
    }
    w->fmt = fmt;
    w->depth_fmt = depth_fmt;
    w->samples = pd->sample_count;
  }
  pgb_draw dr;
  memset(&dr, 0, sizeof dr);
  dr.pipeline = p;
  dr.n_vertex_buffers = pd->n_streams;
  for (int i = 0; i < pd->n_streams; i++) {
    dr.vertex_buffers[i] = w->vb;
  }
  dr.count = topo_verts(pd);
  dr.instance_count = 1;
  dr.n_uniforms = pd->n_uniform_blocks;
  for (int i = 0; i < pd->n_uniform_blocks; i++) {
    dr.uniform_slot[i] = pd->uniform_blocks[i].slot;
    dr.uniform_buffer[i] = w->ub;
  }
  dr.n_textures = p->n_tb;
  for (int i = 0; i < p->n_tb; i++) {
    dr.textures[i] = (pgb_tex_bind){p->tb_tex[i], p->tb_samp[i], w->tex, w->samp};
  }
  /* This context's own vertex array; `pgb_job_adopt` makes the host's. */
  GL->glGenVertexArrays(1, &p->vao);
#ifdef PION_GPU_TESTING
  (void)atomic_fetch_add(&g_test_warm_draws, 1);
  if (atomic_exchange(&g_test_warm_fault, 0)) {
    GL->glEnable(GL_NONE + 0xDEADu);
  }
#endif
  (void)lose_context(6);
  int rc = render_pass_core(&w->d, (gb_rt *)w->rt, &pass, &dr, 1, 1, err);
  GL->glDeleteVertexArrays(1, &p->vao);
  p->vao = 0;
  return rc;
}

static void warm_close(gb_warm *w) {
  if (w->rt) {
    pgb_rt_free(&w->d, w->rt);
  }
  if (w->samp) {
    pgb_sampler_free(&w->d, w->samp);
  }
  if (w->tex) {
    pgb_texture_free(&w->d, w->tex);
  }
  if (w->ub) {
    pgb_buffer_free(&w->d, w->ub);
  }
  if (w->vb) {
    pgb_buffer_free(&w->d, w->vb);
  }
}

int pgb_render_pass(void *dev, void *rtp, const pgb_pass *pass, const pgb_draw *draws, int n,
                    char **err) {
#ifdef PION_GPU_HOST_ONLY
  (void)dev, (void)rtp, (void)pass, (void)draws, (void)n;
  pgb_set_err(err, "synchronous render_pass is disabled under PION_GPU_HOST_ONLY");
  return PION_GPU_E_UNSUPPORTED;
#else
  gb_device *d = (gb_device *)dev;
  if (d->adopted) {
    pgb_set_err(err, "adopted devices must use pion_gpu_render_pass_host");
    return PION_GPU_E_UNSUPPORTED;
  }
  return render_pass_core(d, (gb_rt *)rtp, pass, draws, n, 0, err);
#endif
}

#ifndef PION_GPU_HOST_ONLY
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
#endif

int pgb_read_rgba8(void *dev, void *rtp, int w, int h, unsigned char *out, char **err) {
#ifdef PION_GPU_HOST_ONLY
  (void)dev, (void)rtp, (void)w, (void)h, (void)out;
  pgb_set_err(err, "readback is disabled under PION_GPU_HOST_ONLY");
  return PION_GPU_E_UNSUPPORTED;
#else
  (void)dev;
  gb_rt *rt = (gb_rt *)rtp;
  GL->glBindFramebuffer(GL_READ_FRAMEBUFFER, rt->fbo);
  GL->glPixelStorei(GL_PACK_ALIGNMENT, 4);
  /* Row 0 of the framebuffer is the top of the image (see the file comment). */
  GL->glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, out);
  GL->glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
  return gl_status(err, "glReadPixels");
#endif
}

/* GLES 3 guarantees RGBA / FLOAT reads of a float color buffer (half-float reads are optional),
 * so the floats are read and narrowed here; the values come from a half-float buffer, so the
 * conversion is exact. */
int pgb_read_rgba16f(void *dev, void *rtp, int w, int h, unsigned char *out, char **err) {
#ifdef PION_GPU_HOST_ONLY
  (void)dev, (void)rtp, (void)w, (void)h, (void)out;
  pgb_set_err(err, "readback is disabled under PION_GPU_HOST_ONLY");
  return PION_GPU_E_UNSUPPORTED;
#else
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
#endif
}

/* ---- Host device adoption (GLES3) ---- */

static int parse_host_tex_id(void *native_tex, GLuint *out_id, int trusted, char **err) {
  uintptr_t raw = (uintptr_t)native_tex;
  if (raw == 0 || raw > UINT32_MAX) {
    pgb_set_err(err, "host GL texture id must be a non-zero GLuint");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  GLuint id = (GLuint)raw;
  if (!trusted && GL->glIsTexture(id) != GL_TRUE) {
    pgb_set_err(err, "host handle is not a valid GL texture");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  *out_id = id;
  return PION_GPU_OK;
}

int pgb_device_adopt(int backend, void *device, void *context, void **out, pgb_caps *caps,
                     char **err) {
  if (backend != PION_GPU_HOST_GLES3) {
    pgb_set_err(err, "this build uses the gles3 backend");
    return PION_GPU_E_UNSUPPORTED;
  }
  if (!context) {
    pgb_set_err(err, "GLES3 host context must be non-NULL");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  pthread_mutex_lock(&g_init_lock);
  if (g_gl_state == 0) {
    init_gl_once_locked();
  }
  int st = g_gl_state;
  pthread_mutex_unlock(&g_init_lock);
  if (st < 0) {
    pgb_set_err(err, g_gl_err);
    return PION_GPU_E_UNSUPPORTED;
  }
  if (!GL->eglGetCurrentContext) {
    pgb_set_err(err, "OpenGL ES 3 unavailable: missing eglGetCurrentContext");
    return PION_GPU_E_UNSUPPORTED;
  }
  if (GL->eglGetCurrentContext() != (EGLContext)context) {
    pgb_set_err(err, "host EGLContext is not current on this thread");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  if (device) {
    if (!GL->eglGetCurrentDisplay) {
      pgb_set_err(err, "OpenGL ES 3 unavailable: missing eglGetCurrentDisplay");
      return PION_GPU_E_UNSUPPORTED;
    }
    if (GL->eglGetCurrentDisplay() != (EGLDisplay)device) {
      pgb_set_err(err, "host EGLDisplay does not match the current display");
      return PION_GPU_E_INVALID_ARGUMENT;
    }
  }
  gb_device *d = (gb_device *)calloc(1, sizeof *d);
  if (!d) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  d->adopted = 1;
  d->host_dpy = device;
  d->host_ctx = context;
  t_context_lost = 0;
  int rc = read_context(d, err);
  if (rc != PION_GPU_OK) {
    free(d);
    return rc;
  }
  fill_caps(caps);
  d->share = GL->glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
  GL->glFlush(); /* other contexts may not know it before */
  drain_gl_errors();
  d->lost = t_context_lost;
  *out = d;
  return PION_GPU_OK;
}

int pgb_texture_wrap(void *dev, void *native_tex, int w, int h, int fmt, int levels, void **out,
                     char **err) {
  (void)w, (void)h, (void)levels;
  gb_device *d = (gb_device *)dev;
  if (fmt == PION_GPU_FMT_BGRA8_UNORM) {
    pgb_set_err(err, "Bgra8Unorm textures are not supported on the gles3 backend");
    return PION_GPU_E_UNSUPPORTED;
  }
  GLuint id = 0;
  int rc = parse_host_tex_id(native_tex, &id, d->batch, err);
  if (rc != PION_GPU_OK) {
    return rc;
  }
  if (!d->batch) {
    gl_host_state st;
    gl_state_save(d, &st, GL_SAVE_TEX_BINDING);
    drain_gl_errors();
    GL->glActiveTexture(GL_TEXTURE0);
    GL->glBindTexture(GL_TEXTURE_2D, id);
    GLenum bind_err = gl_error();
    gl_state_restore(&st);
    if (bind_err != GL_NO_ERROR) {
      drain_gl_errors();
      pgb_set_err(err, "host texture is not a GL_TEXTURE_2D texture");
      return PION_GPU_E_INVALID_ARGUMENT;
    }
  }
  gb_texture *t = (gb_texture *)calloc(1, sizeof *t);
  if (!t) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  t->id = id;
  t->owned = 0;
  *out = t;
  return PION_GPU_OK;
}

int pgb_rt_wrap(void *dev, void *native_color, int w, int h, int fmt, int levels, int depth_fmt,
                int samples, void **out, void **color, void **depth, int *sampleable, char **err) {
  (void)levels;
  gb_device *d = (gb_device *)dev;
  *sampleable = 0;
  if (fmt == PION_GPU_FMT_BGRA8_UNORM) {
    pgb_set_err(err, "Bgra8Unorm render targets are not supported on the gles3 backend");
    return PION_GPU_E_UNSUPPORTED;
  }
  GLuint color_id = 0;
  int rc = parse_host_tex_id(native_color, &color_id, 0, err);
  if (rc != PION_GPU_OK) {
    return rc;
  }
  GLenum ifmt = 0, f, type, difmt = 0;
  int bpp;
  fmt_gl(fmt, &ifmt, &f, &type, &bpp);
  if (depth_fmt != PION_GPU_FMT_NONE) {
    fmt_gl(depth_fmt, &difmt, &f, &type, &bpp);
  }
  if (samples > 1) {
    if (max_samples_for(ifmt) < samples) {
      pgb_set_err(err, "host device does not support multisampling for the color format");
      return PION_GPU_E_UNSUPPORTED;
    }
    if (depth_fmt != PION_GPU_FMT_NONE && max_samples_for(difmt) < samples) {
      pgb_set_err(err, "host device does not support multisampling for the depth format");
      return PION_GPU_E_UNSUPPORTED;
    }
  }
  gb_rt *r = (gb_rt *)calloc(1, sizeof *r);
  if (!r) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  r->w = w;
  r->h = h;
  r->samples = samples;
  r->has_depth = depth_fmt != PION_GPU_FMT_NONE;
  r->has_color = 1;
  r->color_owned = 0;
  r->color.id = color_id;
  r->color.owned = 0;
  r->dtex.owned = r->has_depth;

  gl_host_state st;
  gl_state_save(d, &st, GL_SAVE_RT);
  drain_gl_errors();
  GL->glActiveTexture(GL_TEXTURE0);
  GL->glBindTexture(GL_TEXTURE_2D, color_id);
  if (gl_error() != GL_NO_ERROR) {
    drain_gl_errors();
    gl_state_restore(&st);
    free(r);
    pgb_set_err(err, "host render target texture is not a GL_TEXTURE_2D texture");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  GL->glBindTexture(GL_TEXTURE_2D, 0);

  GL->glGenFramebuffers(1, &r->fbo);
  GL->glBindFramebuffer(GL_FRAMEBUFFER, r->fbo);
  GL->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color_id, 0);
  if (r->has_depth) {
    GL->glGenTextures(1, &r->dtex.id);
    GL->glBindTexture(GL_TEXTURE_2D, r->dtex.id);
    GL->glTexStorage2D(GL_TEXTURE_2D, 1, difmt, w, h);
    GL->glBindTexture(GL_TEXTURE_2D, 0);
    GL->glFramebufferTexture2D(GL_FRAMEBUFFER, depth_attachment(depth_fmt), GL_TEXTURE_2D, r->dtex.id, 0);
  }
  int ok = GL->glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
  if (ok && samples > 1) {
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
  rc = gl_status(err, "wrapped render target");
  if (rc == PION_GPU_OK && !ok) {
    pgb_set_err(err, "wrapped render target configuration is not supported by this device");
    rc = PION_GPU_E_UNSUPPORTED;
  }
  if (rc != PION_GPU_OK) {
    rt_delete(r);
    gl_state_restore(&st);
    free(r);
    return rc;
  }
  /* Initialize only bridge-owned attachments; never clear the borrowed color texture. */
  GLbitfield dmask =
      depth_fmt == PION_GPU_FMT_DEPTH24_STENCIL8 ? (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)
                                                 : GL_DEPTH_BUFFER_BIT;
  if (r->has_depth) {
    GL->glBindFramebuffer(GL_FRAMEBUFFER, r->fbo);
    GL->glDisable(GL_RASTERIZER_DISCARD);
    GL->glDisable(GL_SCISSOR_TEST);
    color_mask(d->idx, 0, 0, 0, 0);
    GL->glDepthMask(1);
    GL->glStencilMask(0xFFu);
    GL->glClearDepthf(1.0f);
    GL->glClearStencil(0);
    GL->glClear(dmask);
  }
  if (r->msaa_fbo) {
    GL->glBindFramebuffer(GL_FRAMEBUFFER, r->msaa_fbo);
    GL->glDisable(GL_RASTERIZER_DISCARD);
    GL->glDisable(GL_SCISSOR_TEST);
    color_mask(d->idx, 1, 1, 1, 1);
    GL->glDepthMask(1);
    GL->glStencilMask(0xFFu);
    GL->glClearColor(0, 0, 0, 0);
    GL->glClearDepthf(1.0f);
    GL->glClearStencil(0);
    GL->glClear(GL_COLOR_BUFFER_BIT | (r->has_depth ? dmask : 0));
  }
  gl_state_restore(&st);
  *out = r;
  *color = &r->color;
  *depth = r->dtex.id ? &r->dtex : NULL;
  *sampleable = 1;
  return PION_GPU_OK;
}

int pgb_textures_alias(void *a, void *b) {
  if (!a || !b) {
    return 0;
  }
  GLuint ia = ((const gb_texture *)a)->id;
  GLuint ib = ((const gb_texture *)b)->id;
  return ia != 0 && ia == ib ? 1 : 0;
}

int pgb_render_pass_host(void *dev, void *rt, const pgb_pass *pass, const pgb_draw *draws, int n,
                         void *host_cmd, char **err) {
  gb_device *d = (gb_device *)dev;
  if (!d->adopted) {
    pgb_set_err(err, "pion_gpu_render_pass_host requires an adopted device");
    return PION_GPU_E_UNSUPPORTED;
  }
  if (host_cmd != NULL) {
    pgb_set_err(err, "GLES3 host_cmd must be NULL");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  return render_pass_core(d, (gb_rt *)rt, pass, draws, n, 1, err);
}

#else
typedef int pion_gpu_gles3_unused; /* not a Linux / Android / OHOS build */
#endif
