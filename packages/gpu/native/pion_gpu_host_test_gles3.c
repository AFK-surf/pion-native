/* OpenGL ES 3.0 host-adoption C11 test suite (Linux / Android).
 *
 * Acts as a headless EGL/GLES3 host renderer (loading libEGL / libGLESv2 at run time with
 * `dlopen`, no GL development headers needed), adopts its current EGLContext through
 * `pion_gpu_host.h`, wraps host textures, and reads pixels back on the host side.
 *
 * Covers:
 *   1. Adoption succeeds, `backend_name == "gles3"`, caps filled (bgra8_targets == 0), and
 *      fail-closed rejections: wrong context, NULL context, non-NULL host_cmd, zero/oversized/
 *      uninitialized GLuint, non-2D texture (cubemap), BGRA8_UNORM, mismatched display,
 *      context switched away on subsequent calls, and self-aliasing via two wrappers over the
 *      same GLuint.
 *   2. `rt_wrap` with `samples = 1` (both `has_clear_color = 0` preserving host pixels and
 *      `has_clear_color = 1` clearing) and `samples = 4` (4x MSAA render + depth resolve +
 *      second pass sampling both resolved color and depth textures, verifying exact pixels and
 *      top-left origin).
 *   3. `texture_wrap` sampling host mipmapped textures (`RGBA8_UNORM`, `RGBA8_UNORM_SRGB`,
 *      `RG16_FLOAT`, `RGBA16_FLOAT`) and `RGBA32_FLOAT` (nearest accepted, linear/compare
 *      rejected, mipmaps rejected), plus `texture_new(mipmaps=1)` / `generate_mipmaps` /
 *      `read_*` / synchronous `render_pass` refused on adopted devices.
 *   4. Strict GL state canary: configures non-default host GL state (custom FBOs for draw and
 *      read, RBO, VAO, EBO, VBO, UBO generic + indexed ranges, PBO, program, viewport, scissor,
 *      blend, depth, cull, front_face, polygon_offset, dither, color mask, clear values, unpack
 *      parameters, active unit 3 texture + sampler), exercises `buffer_*`, `texture_*`,
 *      `sampler_*`, `pipeline_*`, `rt_new_ex`, `rt_wrap`, `render_pass_host` (including failure
 *      paths), and asserts every state item is restored identically with `GL_NO_ERROR`.
 *   5. After `device_close`, the host EGLContext remains current and borrowed host textures
 *      remain valid (`glIsTexture == GL_TRUE`) with intact pixel contents.
 *   6. Pipeline jobs (`pion_gpu_job_test.h`), and the contexts they run and finish in.
 *   7. Compiles and runs cleanly under `-DPION_GPU_HOST_ONLY`.
 *   8. Host batches, including deferred driver errors and GL dispatch counts. */
#if defined(__linux__) || defined(__ANDROID__)

#define _GNU_SOURCE 1

#include "pion_gpu.h"
#include "pion_gpu_host.h"
#ifdef PION_GPU_TESTING
#include "pion_gpu_gles3_test.h"

static int queries(gl_counts c) {
  return c.get + c.program + c.enabled + c.is_texture + c.error;
}
#endif

#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Minimal Khronos EGL 1.5 / GLES 3.0 declarations ---- */
typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLContext;
typedef void *EGLSurface;
typedef int32_t EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;

#define EGL_FALSE 0
#define EGL_NONE 0x3038
#define EGL_SURFACE_TYPE 0x3033
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_PBUFFER_BIT 0x0001
#define EGL_OPENGL_ES3_BIT 0x0040
#define EGL_EXTENSIONS 0x3055
#define EGL_HEIGHT 0x3056
#define EGL_WIDTH 0x3057
#define EGL_OPENGL_ES_API 0x30A0
#define EGL_CONTEXT_CLIENT_VERSION 0x3098
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD

typedef unsigned int GLenum;
typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;
typedef float GLfloat;
typedef unsigned char GLboolean;
typedef unsigned char GLubyte;
typedef char GLchar;
typedef intptr_t GLintptr;
typedef intptr_t GLsizeiptr;
typedef int64_t GLint64;

#define GL_FALSE 0
#define GL_TRUE 1
#define GL_NO_ERROR 0
#define GL_DEPTH_BUFFER_BIT 0x00000100
#define GL_COLOR_BUFFER_BIT 0x00004000
#define GL_ZERO 0
#define GL_ONE 1
#define GL_SRC_COLOR 0x0300
#define GL_ONE_MINUS_SRC_COLOR 0x0301
#define GL_SRC_ALPHA 0x0302
#define GL_ONE_MINUS_SRC_ALPHA 0x0303
#define GL_DST_ALPHA 0x0304
#define GL_ONE_MINUS_DST_ALPHA 0x0305
#define GL_FRONT 0x0404
#define GL_BACK 0x0405
#define GL_CW 0x0900
#define GL_CCW 0x0901
#define GL_CULL_FACE 0x0B44
#define GL_CULL_FACE_MODE 0x0B45
#define GL_FRONT_FACE 0x0B46
#define GL_ALIASED_LINE_WIDTH_RANGE 0x846E
#define GL_LINE_WIDTH 0x0B21
#define GL_DEPTH_RANGE 0x0B70
#define GL_DEPTH_TEST 0x0B71
#define GL_DEPTH_WRITEMASK 0x0B72
#define GL_DEPTH_CLEAR_VALUE 0x0B73
#define GL_DEPTH_FUNC 0x0B74
#define GL_STENCIL_TEST 0x0B90
#define GL_STENCIL_CLEAR_VALUE 0x0B91
#define GL_STENCIL_FUNC 0x0B92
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
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE_CUBE_MAP 0x8513
#define GL_TEXTURE_CUBE_MAP_POSITIVE_X 0x8515
#define GL_UNSIGNED_BYTE 0x1401
#define GL_FLOAT 0x1406
#define GL_HALF_FLOAT 0x140B
#define GL_RGBA 0x1908
#define GL_RG 0x8227
#define GL_RG16F 0x822F
#define GL_POLYGON_OFFSET_UNITS 0x2A00
#define GL_POLYGON_OFFSET_FILL 0x8037
#define GL_POLYGON_OFFSET_FACTOR 0x8038
#define GL_SAMPLE_ALPHA_TO_COVERAGE 0x809E
#define GL_SAMPLE_COVERAGE 0x80A0
#define GL_SAMPLE_MASK 0x8E51
#define GL_PRIMITIVE_RESTART_FIXED_INDEX 0x8D69
#define GL_VERSION 0x1F02
#define GL_EXTENSIONS 0x1F03
#define GL_NUM_EXTENSIONS 0x821D
#define GL_TRIANGLES 0x0004
#define GL_UNSIGNED_SHORT 0x1403
#define GL_BUFFER_SIZE 0x8764
#define GL_MULTIPLY_KHR 0x9294
#define GL_NEAREST 0x2600
#define GL_LINEAR 0x2601
#define GL_LINEAR_MIPMAP_LINEAR 0x2703
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_REPEAT 0x2901
#define GL_FUNC_ADD 0x8006
#define GL_BLEND_EQUATION_RGB 0x8009
#define GL_FUNC_SUBTRACT 0x800A
#define GL_FUNC_REVERSE_SUBTRACT 0x800B
#define GL_RGBA8 0x8058
#define GL_TEXTURE_BINDING_2D 0x8069
#define GL_BLEND_DST_RGB 0x80C8
#define GL_BLEND_SRC_RGB 0x80C9
#define GL_BLEND_DST_ALPHA 0x80CA
#define GL_BLEND_SRC_ALPHA 0x80CB
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_NEVER 0x0200
#define GL_GREATER 0x0204
#define GL_TEXTURE0 0x84C0
#define GL_ACTIVE_TEXTURE 0x84E0
#define GL_VERTEX_ARRAY_BINDING 0x85B5
#define GL_RGBA32F 0x8814
#define GL_RGBA16F 0x881A
#define GL_MAX_DRAW_BUFFERS 0x8824
#define GL_BLEND_EQUATION_ALPHA 0x883D
#define GL_ARRAY_BUFFER 0x8892
#define GL_ELEMENT_ARRAY_BUFFER 0x8893
#define GL_ARRAY_BUFFER_BINDING 0x8894
#define GL_ELEMENT_ARRAY_BUFFER_BINDING 0x8895
#define GL_STATIC_DRAW 0x88E4
#define GL_DYNAMIC_DRAW 0x88E8
#define GL_PIXEL_UNPACK_BUFFER 0x88EC
#define GL_PIXEL_UNPACK_BUFFER_BINDING 0x88EF
#define GL_SAMPLER_BINDING 0x8919
#define GL_UNIFORM_BUFFER 0x8A11
#define GL_UNIFORM_BUFFER_BINDING 0x8A28
#define GL_UNIFORM_BUFFER_START 0x8A29
#define GL_UNIFORM_BUFFER_SIZE 0x8A2A
#define GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT 0x8A34
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_DELETE_STATUS 0x8B80
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_CURRENT_PROGRAM 0x8B8D
#define GL_SRGB8_ALPHA8 0x8C43
#define GL_RASTERIZER_DISCARD 0x8C89
#define GL_INTERLEAVED_ATTRIBS 0x8C8C
#define GL_TRANSFORM_FEEDBACK_BUFFER 0x8C8E
#define GL_STENCIL_BACK_WRITEMASK 0x8CA5
#define GL_DRAW_FRAMEBUFFER_BINDING 0x8CA6
#define GL_RENDERBUFFER_BINDING 0x8CA7
#define GL_READ_FRAMEBUFFER 0x8CA8
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#define GL_READ_FRAMEBUFFER_BINDING 0x8CAA
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_FRAMEBUFFER 0x8D40
#define GL_RENDERBUFFER 0x8D41
#define GL_TRANSFORM_FEEDBACK_PAUSED 0x8E23
#define GL_TRANSFORM_FEEDBACK_ACTIVE 0x8E24
#define GL_COPY_WRITE_BUFFER 0x8F37
#define GL_DEPTH_COMPONENT16 0x81A5

#define TEST_EGL_FUNCS(X)                                                                   \
  X(EGLDisplay, eglGetDisplay, (void *))                                                    \
  X(EGLBoolean, eglInitialize, (EGLDisplay, EGLint *, EGLint *))                            \
  X(const char *, eglQueryString, (EGLDisplay, EGLint))                                     \
  X(EGLBoolean, eglBindAPI, (EGLenum))                                                      \
  X(EGLBoolean, eglChooseConfig, (EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *)) \
  X(EGLContext, eglCreateContext, (EGLDisplay, EGLConfig, EGLContext, const EGLint *))      \
  X(EGLBoolean, eglDestroyContext, (EGLDisplay, EGLContext))                                \
  X(EGLSurface, eglCreatePbufferSurface, (EGLDisplay, EGLConfig, const EGLint *))           \
  X(EGLBoolean, eglDestroySurface, (EGLDisplay, EGLSurface))                                \
  X(EGLBoolean, eglMakeCurrent, (EGLDisplay, EGLSurface, EGLSurface, EGLContext))           \
  X(EGLContext, eglGetCurrentContext, (void))                                               \
  X(EGLDisplay, eglGetCurrentDisplay, (void))                                               \
  X(void *, eglGetProcAddress, (const char *))

#define TEST_GL_FUNCS(X)                                                                    \
  X(GLenum, glGetError, (void))                                                             \
  X(const GLubyte *, glGetString, (GLenum))                                                 \
  X(const GLubyte *, glGetStringi, (GLenum, GLuint))                                        \
  X(void, glGetIntegerv, (GLenum, GLint *))                                                 \
  X(void, glGetIntegeri_v, (GLenum, GLuint, GLint *))                                       \
  X(void, glGetInteger64i_v, (GLenum, GLuint, GLint64 *))                                   \
  X(void, glGetBooleanv, (GLenum, GLboolean *))                                             \
  X(void, glGetFloatv, (GLenum, GLfloat *))                                                 \
  X(GLboolean, glIsEnabled, (GLenum))                                                       \
  X(GLboolean, glIsBuffer, (GLuint))                                                        \
  X(GLboolean, glIsFramebuffer, (GLuint))                                                   \
  X(GLboolean, glIsTexture, (GLuint))                                                       \
  X(void, glGenBuffers, (GLsizei, GLuint *))                                                \
  X(void, glDeleteBuffers, (GLsizei, const GLuint *))                                       \
  X(void, glBindBuffer, (GLenum, GLuint))                                                   \
  X(void, glDrawElements, (GLenum, GLsizei, GLenum, const void *))                        \
  X(void, glGetBufferParameteriv, (GLenum, GLenum, GLint *))                              \
  X(void, glBufferData, (GLenum, GLsizeiptr, const void *, GLenum))                         \
  X(void, glBindBufferBase, (GLenum, GLuint, GLuint))                                       \
  X(void, glBindBufferRange, (GLenum, GLuint, GLuint, GLintptr, GLsizeiptr))                \
  X(void, glGenTextures, (GLsizei, GLuint *))                                               \
  X(void, glDeleteTextures, (GLsizei, const GLuint *))                                      \
  X(void, glBindTexture, (GLenum, GLuint))                                                  \
  X(void, glTexStorage2D, (GLenum, GLsizei, GLenum, GLsizei, GLsizei))                      \
  X(void, glTexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *)) \
  X(void, glGenerateMipmap, (GLenum))                                                       \
  X(void, glActiveTexture, (GLenum))                                                        \
  X(void, glPixelStorei, (GLenum, GLint))                                                   \
  X(void, glGenSamplers, (GLsizei, GLuint *))                                               \
  X(void, glDeleteSamplers, (GLsizei, const GLuint *))                                      \
  X(void, glSamplerParameteri, (GLuint, GLenum, GLint))                                     \
  X(void, glBindSampler, (GLuint, GLuint))                                                  \
  X(void, glGenFramebuffers, (GLsizei, GLuint *))                                           \
  X(void, glDeleteFramebuffers, (GLsizei, const GLuint *))                                  \
  X(void, glBindFramebuffer, (GLenum, GLuint))                                              \
  X(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint))                  \
  X(GLenum, glCheckFramebufferStatus, (GLenum))                                             \
  X(void, glGenRenderbuffers, (GLsizei, GLuint *))                                          \
  X(void, glDeleteRenderbuffers, (GLsizei, const GLuint *))                                 \
  X(void, glBindRenderbuffer, (GLenum, GLuint))                                             \
  X(void, glRenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei))                        \
  X(void, glGenVertexArrays, (GLsizei, GLuint *))                                           \
  X(void, glDeleteVertexArrays, (GLsizei, const GLuint *))                                  \
  X(void, glBindVertexArray, (GLuint))                                                      \
  X(GLuint, glCreateShader, (GLenum))                                                       \
  X(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *))          \
  X(void, glCompileShader, (GLuint))                                                        \
  X(void, glGetShaderiv, (GLuint, GLenum, GLint *))                                         \
  X(void, glDeleteShader, (GLuint))                                                         \
  X(GLuint, glCreateProgram, (void))                                                        \
  X(void, glAttachShader, (GLuint, GLuint))                                                 \
  X(void, glLinkProgram, (GLuint))                                                          \
  X(void, glGetProgramiv, (GLuint, GLenum, GLint *))                                        \
  X(void, glDeleteProgram, (GLuint))                                                        \
  X(GLboolean, glIsProgram, (GLuint))                                                       \
  X(void, glUseProgram, (GLuint))                                                           \
  X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                                     \
  X(void, glScissor, (GLint, GLint, GLsizei, GLsizei))                                      \
  X(void, glEnable, (GLenum))                                                               \
  X(void, glDisable, (GLenum))                                                              \
  X(void, glCullFace, (GLenum))                                                             \
  X(void, glFrontFace, (GLenum))                                                            \
  X(void, glDepthFunc, (GLenum))                                                            \
  X(void, glDepthMask, (GLboolean))                                                         \
  X(void, glLineWidth, (GLfloat))                                                         \
  X(void, glDepthRangef, (GLfloat, GLfloat))                                                \
  X(void, glStencilFunc, (GLenum, GLint, GLuint))                                           \
  X(void, glStencilMaskSeparate, (GLenum, GLuint))                                          \
  X(void, glClearStencil, (GLint))                                                          \
  X(void, glColorMask, (GLboolean, GLboolean, GLboolean, GLboolean))                        \
  X(void, glBlendFuncSeparate, (GLenum, GLenum, GLenum, GLenum))                            \
  X(void, glBlendEquation, (GLenum))                                                      \
  X(void, glBlendEquationSeparate, (GLenum, GLenum))                                        \
  X(void, glPolygonOffset, (GLfloat, GLfloat))                                              \
  X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))                               \
  X(void, glClearDepthf, (GLfloat))                                                         \
  X(void, glClear, (unsigned int))                                                          \
  X(void, glTransformFeedbackVaryings, (GLuint, GLsizei, const GLchar *const *, GLenum))    \
  X(void, glBeginTransformFeedback, (GLenum))                                               \
  X(void, glPauseTransformFeedback, (void))                                                 \
  X(void, glResumeTransformFeedback, (void))                                                \
  X(void, glEndTransformFeedback, (void))                                                   \
  X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))           \
  X(void, glGenQueries, (GLsizei, GLuint *))                                                \
  X(void, glDeleteQueries, (GLsizei, const GLuint *))                                       \
  X(void, glBeginQuery, (GLenum, GLuint))                                                   \
  X(void, glEndQuery, (GLenum))                                                             \
  X(void, glGetQueryObjectuiv, (GLuint, GLenum, GLuint *))                                  \
  X(void, glFinish, (void))

#define TEST_GL_INDEXED_FUNCS(X)                                                            \
  X(GLboolean, glIsEnabledi, (GLenum, GLuint))                                              \
  X(void, glEnablei, (GLenum, GLuint))                                                      \
  X(void, glDisablei, (GLenum, GLuint))                                                     \
  X(void, glColorMaski, (GLuint, GLboolean, GLboolean, GLboolean, GLboolean))               \
  X(void, glBlendFuncSeparatei, (GLuint, GLenum, GLenum, GLenum, GLenum))                   \
  X(void, glBlendEquationi, (GLuint, GLenum))                                             \
  X(void, glBlendEquationSeparatei, (GLuint, GLenum, GLenum))

#define F(ret, name, args) ret(*name) args;
typedef struct {
  TEST_GL_INDEXED_FUNCS(F)
  int ready;
} test_indexed;

static struct {
  TEST_EGL_FUNCS(F)
  TEST_GL_FUNCS(F)
#undef F
  test_indexed indexed[3];
  void (*glSampleMaski)(GLuint, GLuint);
  EGLDisplay (*eglGetPlatformDisplayEXT)(EGLenum, void *, const EGLint *);
} H;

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
  if (!p && H.eglGetProcAddress) {
    p = H.eglGetProcAddress(name);
  }
  memcpy(slot, &p, sizeof p);
  return p != NULL;
}

static int load_host_gl(void) {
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
    return 0;
  }
#define LE(ret, name, args) \
  if (!load_sym(egl, #name, &H.name)) return 0;
  TEST_EGL_FUNCS(LE)
#undef LE
#define LG(ret, name, args) \
  if (!load_sym(gles, #name, &H.name)) return 0;
  TEST_GL_FUNCS(LG)
#undef LG
  load_sym(gles, "glSampleMaski", &H.glSampleMaski);
  static const char *const suffixes[] = {"", "EXT", "OES"};
  for (size_t i = 0; i < sizeof suffixes / sizeof suffixes[0]; i++) {
    char sym[64];
    int ok = 1;
#define LGI(ret, name, args)                                        \
  do {                                                              \
    snprintf(sym, sizeof sym, "%s%s", #name, suffixes[i]);          \
    if (!load_sym(gles, sym, &H.indexed[i].name)) {                 \
      ok = 0;                                                       \
    }                                                               \
  } while (0);
    TEST_GL_INDEXED_FUNCS(LGI)
#undef LGI
    H.indexed[i].ready = ok;
  }
  return 1;
}

#if !defined(_WIN32)
/* Mesa / the system GL stack allocate process-lifetime state we never own. */
const char *__lsan_default_suppressions(void);
const char *__lsan_default_suppressions(void) {
  return "leak:libEGL\nleak:libGLESv2\nleak:libgallium\nleak:_dri.so\nleak:libLLVM\nleak:libglapi\n"
         "leak:libexpat\nleak:libdrm\n";
}
#endif

static int g_checks = 0, g_failed = 0;

#define CHECK(cond)                                                               \
  do {                                                                            \
    g_checks++;                                                                   \
    if (!(cond)) {                                                                \
      g_failed++;                                                                 \
      fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);    \
    }                                                                             \
  } while (0)

#define CHECK_EQ(a, b)                                                                            \
  do {                                                                                            \
    long long _a = (long long)(a), _b = (long long)(b);                                           \
    g_checks++;                                                                                   \
    if (_a != _b) {                                                                               \
      g_failed++;                                                                                 \
      fprintf(stderr, "%s:%d: CHECK_EQ failed: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, \
              _a, #b, _b);                                                                        \
    }                                                                                             \
  } while (0)

static void drop_err(char **err) {
  if (err && *err) {
    pion_gpu_free(*err);
    *err = NULL;
  }
}

#define CHECK_HANDLE(h, what, errp)                                                               \
  do {                                                                                            \
    int64_t _h = (h);                                                                             \
    g_checks++;                                                                                   \
    if (_h <= 0) {                                                                                \
      g_failed++;                                                                                 \
      fprintf(stderr, "%s:%d: %s failed (rc=%lld, err=%s)\n", __FILE__, __LINE__, (what),         \
              (long long)_h, (*(errp) ? *(errp) : "(null)"));                                     \
    }                                                                                             \
    drop_err(errp);                                                                               \
  } while (0)

#define CHECK_OK(rc, what, errp)                                                                  \
  do {                                                                                            \
    int _rc = (rc);                                                                               \
    g_checks++;                                                                                   \
    if (_rc != PION_GPU_OK) {                                                                     \
      g_failed++;                                                                                 \
      fprintf(stderr, "%s:%d: %s failed (rc=%d, err=%s)\n", __FILE__, __LINE__, (what), _rc,      \
              (*(errp) ? *(errp) : "(null)"));                                                    \
    }                                                                                             \
    drop_err(errp);                                                                               \
  } while (0)

/* ---- Minimal descriptor / pass writers ---- */
typedef struct wb {
  unsigned char *p;
  size_t n, cap;
} wb;

static void wb_put(wb *b, const void *src, size_t len) {
  if (b->n + len > b->cap) {
    size_t nc = b->cap ? b->cap * 2 : 256;
    while (nc < b->n + len) {
      nc *= 2;
    }
    unsigned char *q = (unsigned char *)realloc(b->p, nc);
    if (!q) {
      abort();
    }
    b->p = q;
    b->cap = nc;
  }
  if (len) {
    memcpy(b->p + b->n, src, len);
  }
  b->n += len;
}

static void w32(wb *b, int32_t v) { wb_put(b, &v, 4); }
static void w64(wb *b, int64_t v) { wb_put(b, &v, 8); }
static void wf32(wb *b, float v) { wb_put(b, &v, 4); }
static void wstr(wb *b, const char *s) {
  size_t l = strlen(s);
  w32(b, (int32_t)l);
  wb_put(b, s, l);
}

static uint16_t f32_to_f16(float f) {
  uint32_t u;
  memcpy(&u, &f, 4);
  uint32_t sign = (u >> 16) & 0x8000u, exp = (u >> 23) & 0xFFu, man = u & 0x7FFFFFu;
  if (exp == 0xFFu) {
    return (uint16_t)(sign | 0x7C00u | (man ? 0x200u : 0u));
  }
  int e = (int)exp - 127 + 15;
  if (e >= 31) {
    return (uint16_t)(sign | 0x7C00u);
  }
  if (e <= 0) {
    if (e < -10) {
      return (uint16_t)sign;
    }
    man |= 0x800000u;
    int shift = 14 - e;
    uint32_t h = man >> shift, rem = man & ((1u << shift) - 1), half = 1u << (shift - 1);
    if (rem > half || (rem == half && (h & 1u))) {
      h++;
    }
    return (uint16_t)(sign | h);
  }
  uint32_t h = ((uint32_t)e << 10) | (man >> 13), rem = man & 0x1FFFu;
  if (rem > 0x1000u || (rem == 0x1000u && (h & 1u))) {
    h++;
  }
  return (uint16_t)(sign | h);
}

static const char *GLSL_SOLID_VS =
    "#version 300 es\n"
    "layout(location=0) in vec2 a_pos;\n"
    "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); }\n";

static const char *GLSL_SOLID_FS =
    "#version 300 es\n"
    "precision highp float;\n"
    "layout(std140) uniform UCol { vec4 u_col; };\n"
    "out vec4 o_col;\n"
    "void main() { o_col = u_col; }\n";

static const char *GLSL_TEX_VS =
    "#version 300 es\n"
    "layout(location=0) in vec2 a_pos;\n"
    "layout(location=1) in vec2 a_uv;\n"
    "out vec2 v_uv;\n"
    "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); v_uv = a_uv; }\n";

static const char *GLSL_TEX_FS =
    "#version 300 es\n"
    "precision highp float;\n"
    "uniform sampler2D u_tex;\n"
    "in vec2 v_uv;\n"
    "out vec4 o_col;\n"
    "void main() { o_col = texture(u_tex, v_uv); }\n";

static const char *GLSL_CMP_FS =
    "#version 300 es\n"
    "precision highp float;\n"
    "precision highp sampler2DShadow;\n"
    "uniform sampler2DShadow u_tex;\n"
    "in vec2 v_uv;\n"
    "out vec4 o_col;\n"
    "void main() { float s = texture(u_tex, vec3(v_uv, 0.6)); o_col = vec4(s, s, s, 1.0); }\n";

static wb encode_solid_vs(const char *vs, int color_fmt, int has_depth, int samples, int topology) {
  wb b = {0};
  wstr(&b, vs);
  wstr(&b, GLSL_SOLID_FS);
  wstr(&b, "");
  wstr(&b, "");
  wstr(&b, "");
  w32(&b, 1);
  w32(&b, 0);
  wstr(&b, "UCol");
  w32(&b, 0);
  w32(&b, 8);
  w32(&b, 1);
  w32(&b, 0);
  w32(&b, PION_GPU_VF_FLOAT32X2);
  w32(&b, 0);
  w32(&b, color_fmt);
  w32(&b, has_depth);
  w32(&b, samples);
  w32(&b, topology);
  w32(&b, PION_GPU_CULL_NONE);
  w32(&b, PION_GPU_FRONT_CCW);
  w32(&b, has_depth);
  w32(&b, has_depth);
  w32(&b, PION_GPU_CMP_LESS);
  w32(&b, 1); /* Replace via blending to exercise equation restoration. */
  w32(&b, PION_GPU_BLEND_ONE);
  w32(&b, PION_GPU_BLEND_ZERO);
  w32(&b, PION_GPU_OP_ADD);
  w32(&b, PION_GPU_BLEND_ONE);
  w32(&b, PION_GPU_BLEND_ZERO);
  w32(&b, PION_GPU_OP_ADD);
  return b;
}

static wb encode_solid_topology(int color_fmt, int has_depth, int samples, int topology) {
  return encode_solid_vs(GLSL_SOLID_VS, color_fmt, has_depth, samples, topology);
}

static int64_t make_solid_topology(int64_t dev, int color_fmt, int has_depth, int samples,
                                   int topology, char **err) {
  wb b = encode_solid_topology(color_fmt, has_depth, samples, topology);
  int64_t p = pion_gpu_pipeline_new(dev, b.p, (int64_t)b.n, err);
  free(b.p);
  return p;
}

static int64_t make_solid_pipe(int64_t dev, int color_fmt, int has_depth, int samples, char **err) {
  return make_solid_topology(dev, color_fmt, has_depth, samples, PION_GPU_TOPO_TRIANGLES, err);
}

static int64_t make_tex_pipe_fs(int64_t dev, const char *fs, int color_fmt, int samples, char **err) {
  wb b = {0};
  wstr(&b, GLSL_TEX_VS);
  wstr(&b, fs);
  wstr(&b, "");
  wstr(&b, "");
  wstr(&b, "");
  w32(&b, 0);
  w32(&b, 1);
  w32(&b, 0);
  w32(&b, 0);
  wstr(&b, "u_tex");
  w32(&b, 16);
  w32(&b, 2);
  w32(&b, 0);
  w32(&b, PION_GPU_VF_FLOAT32X2);
  w32(&b, 0);
  w32(&b, 1);
  w32(&b, PION_GPU_VF_FLOAT32X2);
  w32(&b, 8);
  w32(&b, color_fmt);
  w32(&b, 0);
  w32(&b, samples);
  w32(&b, PION_GPU_TOPO_TRIANGLES);
  w32(&b, PION_GPU_CULL_NONE);
  w32(&b, PION_GPU_FRONT_CCW);
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, PION_GPU_CMP_ALWAYS);
  w32(&b, 0);
  w32(&b, PION_GPU_BLEND_ONE);
  w32(&b, PION_GPU_BLEND_ZERO);
  w32(&b, PION_GPU_OP_ADD);
  w32(&b, PION_GPU_BLEND_ONE);
  w32(&b, PION_GPU_BLEND_ZERO);
  w32(&b, PION_GPU_OP_ADD);
  int64_t p = pion_gpu_pipeline_new(dev, b.p, (int64_t)b.n, err);
  free(b.p);
  return p;
}

static wb encode_solid_pass(int w, int h, int has_cc, const float cc[4], int has_cd, float cd,
                            int64_t pipe, int64_t vb, int64_t ub) {
  wb b = {0};
  w32(&b, has_cc);
  wf32(&b, cc ? cc[0] : 0.0f);
  wf32(&b, cc ? cc[1] : 0.0f);
  wf32(&b, cc ? cc[2] : 0.0f);
  wf32(&b, cc ? cc[3] : 1.0f);
  w32(&b, has_cd);
  wf32(&b, cd);
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, w);
  w32(&b, h);
  w32(&b, pipe > 0 ? 1 : 0);
  if (pipe > 0) {
    w64(&b, pipe);
    w64(&b, vb);
    w64(&b, 0);
    w32(&b, 0);
    w32(&b, 6);
    w32(&b, 0);
    w32(&b, 1);
    w32(&b, 0);
    w64(&b, ub);
    w32(&b, 0);
    w32(&b, 0);
    w32(&b, 0);
    w32(&b, 0);
    w32(&b, 0);
    w32(&b, 0);
  }
  return b;
}

static wb encode_tex_pass(int w, int h, int has_cc, int64_t pipe, int64_t vb, int64_t tex,
                          int64_t samp) {
  wb b = {0};
  w32(&b, has_cc);
  wf32(&b, 0.0f);
  wf32(&b, 0.0f);
  wf32(&b, 0.0f);
  wf32(&b, 1.0f);
  w32(&b, 0);
  wf32(&b, 1.0f);
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, w);
  w32(&b, h);
  w32(&b, 1);
  w64(&b, pipe);
  w64(&b, vb);
  w64(&b, 0);
  w32(&b, 0);
  w32(&b, 6);
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, 1);
  w32(&b, 0);
  w32(&b, 0);
  w64(&b, tex);
  w64(&b, samp);
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, 0);
  return b;
}

static GLuint make_gl_tex2d(int w, int h, GLenum ifmt, GLenum fmt, GLenum type, int levels,
                            const void *data) {
  GLuint t = 0;
  GLint prev_pbo = 0, prev_align = 4, prev_row = 0, prev_sr = 0, prev_sp = 0;
  H.glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &prev_pbo);
  H.glGetIntegerv(GL_UNPACK_ALIGNMENT, &prev_align);
  H.glGetIntegerv(GL_UNPACK_ROW_LENGTH, &prev_row);
  H.glGetIntegerv(GL_UNPACK_SKIP_ROWS, &prev_sr);
  H.glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &prev_sp);
  H.glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
  H.glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  H.glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  H.glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
  H.glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
  H.glGenTextures(1, &t);
  H.glActiveTexture(GL_TEXTURE0);
  H.glBindTexture(GL_TEXTURE_2D, t);
  H.glTexStorage2D(GL_TEXTURE_2D, levels, ifmt, w, h);
  if (data) {
    for (int lv = 0; lv < levels; lv++) {
      int lw = w >> lv;
      int lh = h >> lv;
      if (lw < 1) {
        lw = 1;
      }
      if (lh < 1) {
        lh = 1;
      }
      /* Upload each mip level directly so tests do not depend on glGenerateMipmap for sRGB/float. */
      H.glTexSubImage2D(GL_TEXTURE_2D, lv, 0, 0, lw, lh, fmt, type, data);
    }
  }
  H.glBindTexture(GL_TEXTURE_2D, 0);
  H.glBindBuffer(GL_PIXEL_UNPACK_BUFFER, (GLuint)prev_pbo);
  H.glPixelStorei(GL_UNPACK_ALIGNMENT, prev_align);
  H.glPixelStorei(GL_UNPACK_ROW_LENGTH, prev_row);
  H.glPixelStorei(GL_UNPACK_SKIP_ROWS, prev_sr);
  H.glPixelStorei(GL_UNPACK_SKIP_PIXELS, prev_sp);
  return t;
}

static void host_read_rgba8(GLuint tex, int w, int h, unsigned char *out) {
  GLuint fbo = 0;
  H.glGenFramebuffers(1, &fbo);
  H.glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
  H.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
  H.glPixelStorei(GL_PACK_ALIGNMENT, 4);
  H.glFinish();
  H.glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, out);
  H.glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
  H.glDeleteFramebuffers(1, &fbo);
}

/* ---- Host GL state canary ---- */
typedef struct host_canary {
  GLuint draw_fbo, read_fbo, draw_tex, read_tex, rbo;
  GLuint vao, vbo, ebo, ubo_gen, ubo_idx3, ubo_idx5, cwb, pbo;
  GLuint tex3, samp3, prog;
  GLint ubo3_start, ubo3_size;
  const test_indexed *idx;
  GLfloat line_width;
  int es_minor;
} host_canary;

static int host_ext_supported(const char *name) {
  GLint n = 0;
  H.glGetIntegerv(GL_NUM_EXTENSIONS, &n);
  for (GLint i = 0; i < n; i++) {
    const GLubyte *e = H.glGetStringi(GL_EXTENSIONS, (GLuint)i);
    if (e && !strcmp((const char *)e, name)) {
      return 1;
    }
  }
  return 0;
}

static GLuint make_tf_prog(void) {
  const char *vs =
      "#version 300 es\n"
      "out float v_tf;\n"
      "void main(){v_tf=1.0;gl_Position=vec4(0.0,0.0,0.0,1.0);}\n";
  const char *fs =
      "#version 300 es\nprecision mediump float;out vec4 c;void main(){c=vec4(1.0);}\n";
  const GLchar *varyings[1] = {"v_tf"};
  GLuint v = H.glCreateShader(GL_VERTEX_SHADER);
  H.glShaderSource(v, 1, &vs, NULL);
  H.glCompileShader(v);
  GLuint f = H.glCreateShader(GL_FRAGMENT_SHADER);
  H.glShaderSource(f, 1, &fs, NULL);
  H.glCompileShader(f);
  GLuint p = H.glCreateProgram();
  H.glAttachShader(p, v);
  H.glAttachShader(p, f);
  H.glTransformFeedbackVaryings(p, 1, varyings, GL_INTERLEAVED_ATTRIBS);
  H.glLinkProgram(p);
  H.glDeleteShader(v);
  H.glDeleteShader(f);
  return p;
}

#define MAX_ID_PROBE 4096

static void probe_buffers(unsigned char *seen) {
  for (GLuint i = 1; i < MAX_ID_PROBE; i++) {
    seen[i] = H.glIsBuffer(i) ? 1 : 0;
  }
}

static GLuint find_new_buffer(const unsigned char *before) {
  for (GLuint i = 1; i < MAX_ID_PROBE; i++) {
    if (!before[i] && H.glIsBuffer(i)) {
      return i;
    }
  }
  return 0;
}

static void probe_fbos(unsigned char *seen) {
  for (GLuint i = 1; i < MAX_ID_PROBE; i++) {
    seen[i] = H.glIsFramebuffer(i) ? 1 : 0;
  }
}

static int find_new_fbos(const unsigned char *before, GLuint *out, int cap) {
  int n = 0;
  for (GLuint i = 1; i < MAX_ID_PROBE && n < cap; i++) {
    if (!before[i] && H.glIsFramebuffer(i)) {
      out[n++] = i;
    }
  }
  return n;
}

#ifndef PION_GPU_HOST_ONLY
typedef struct self_worker_arg {
  atomic_int done;
  atomic_int failed;
} self_worker_arg;

static void *self_device_worker(void *arg) {
  self_worker_arg *w = (self_worker_arg *)arg;
  for (int i = 0; i < 4; i++) {
    char *err = NULL;
    int64_t sd = pion_gpu_device_new(&err);
    if (sd <= 0) {
      fprintf(stderr, "concurrent device_new failed: %lld (%s)\n", (long long)sd,
              err ? err : "(null)");
      drop_err(&err);
      atomic_store(&w->failed, 1);
      break;
    }
    drop_err(&err);
    const float data[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    int64_t sb = pion_gpu_buffer_new(sd, PION_GPU_BUF_UNIFORM, data, sizeof data, &err);
    if (sb <= 0) {
      fprintf(stderr, "concurrent buffer_new failed: %lld (%s)\n", (long long)sb,
              err ? err : "(null)");
      drop_err(&err);
      pion_gpu_device_close(sd);
      atomic_store(&w->failed, 1);
      break;
    }
    drop_err(&err);
    pion_gpu_buffer_destroy(sd, sb);
    pion_gpu_device_close(sd);
  }
  atomic_store(&w->done, 1);
  return NULL;
}
#endif

static GLuint make_dummy_prog(GLuint *vertex) {
  const char *vs = "#version 300 es\nvoid main(){gl_Position=vec4(0.0,0.0,0.0,1.0);}\n";
  const char *fs = "#version 300 es\nprecision mediump float;out vec4 c;void main(){c=vec4(1.0);}\n";
  GLuint v = H.glCreateShader(GL_VERTEX_SHADER);
  H.glShaderSource(v, 1, &vs, NULL);
  H.glCompileShader(v);
  GLuint f = H.glCreateShader(GL_FRAGMENT_SHADER);
  H.glShaderSource(f, 1, &fs, NULL);
  H.glCompileShader(f);
  GLuint p = H.glCreateProgram();
  H.glAttachShader(p, v);
  H.glAttachShader(p, f);
  H.glLinkProgram(p);
  if (vertex) {
    *vertex = v;
  } else {
    H.glDeleteShader(v);
  }
  H.glDeleteShader(f);
  return p;
}

static const unsigned char CANARY_RGBA[16] = {
    255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 0, 255};

static void canary_setup(host_canary *c) {
  memset(c, 0, sizeof *c);
  GLint align = 256;
  H.glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &align);
  if (align <= 0) {
    align = 256;
  }
  c->ubo3_start = align;
  c->ubo3_size = 64;

  c->draw_tex = make_gl_tex2d(2, 2, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 1, CANARY_RGBA);
  c->read_tex = make_gl_tex2d(2, 2, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 1, CANARY_RGBA);
  c->tex3 = make_gl_tex2d(2, 2, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 1, CANARY_RGBA);
  H.glGenFramebuffers(1, &c->draw_fbo);
  H.glGenFramebuffers(1, &c->read_fbo);
  H.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, c->draw_fbo);
  H.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c->draw_tex, 0);
  H.glBindFramebuffer(GL_READ_FRAMEBUFFER, c->read_fbo);
  H.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c->read_tex, 0);
  H.glGenRenderbuffers(1, &c->rbo);
  H.glBindRenderbuffer(GL_RENDERBUFFER, c->rbo);
  H.glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, 4, 4);

  H.glGenVertexArrays(1, &c->vao);
  H.glBindVertexArray(c->vao);
  H.glGenBuffers(1, &c->vbo);
  H.glGenBuffers(1, &c->ebo);
  H.glGenBuffers(1, &c->ubo_gen);
  H.glGenBuffers(1, &c->ubo_idx3);
  H.glGenBuffers(1, &c->ubo_idx5);
  H.glGenBuffers(1, &c->cwb);
  H.glGenBuffers(1, &c->pbo);
  unsigned char zeros[1024] = {0};
  H.glBindBuffer(GL_ARRAY_BUFFER, c->vbo);
  H.glBufferData(GL_ARRAY_BUFFER, 64, zeros, GL_STATIC_DRAW);
  H.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, c->ebo);
  H.glBufferData(GL_ELEMENT_ARRAY_BUFFER, 64, zeros, GL_STATIC_DRAW);
  H.glBindBuffer(GL_UNIFORM_BUFFER, c->ubo_idx3);
  H.glBufferData(GL_UNIFORM_BUFFER, (GLsizeiptr)(c->ubo3_start + c->ubo3_size + 64), zeros, GL_DYNAMIC_DRAW);
  H.glBindBuffer(GL_UNIFORM_BUFFER, c->ubo_idx5);
  H.glBufferData(GL_UNIFORM_BUFFER, 64, zeros, GL_DYNAMIC_DRAW);
  H.glBindBuffer(GL_UNIFORM_BUFFER, c->ubo_gen);
  H.glBufferData(GL_UNIFORM_BUFFER, 64, zeros, GL_DYNAMIC_DRAW);
  H.glBindBuffer(GL_COPY_WRITE_BUFFER, c->cwb);
  H.glBufferData(GL_COPY_WRITE_BUFFER, 64, zeros, GL_DYNAMIC_DRAW);
  H.glBindBuffer(GL_PIXEL_UNPACK_BUFFER, c->pbo);
  H.glBufferData(GL_PIXEL_UNPACK_BUFFER, 64, zeros, GL_DYNAMIC_DRAW);
  H.glGenSamplers(1, &c->samp3);
  H.glSamplerParameteri(c->samp3, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  GLfloat widths[2] = {0};
  H.glGetFloatv(GL_ALIASED_LINE_WIDTH_RANGE, widths);
  CHECK(widths[1] >= 1.0f);
  c->line_width = fminf(6.0f, widths[1]);
  c->prog = make_dummy_prog(NULL);
  const char *ver = (const char *)H.glGetString(GL_VERSION);
  int minor = (ver && strncmp(ver, "OpenGL ES 3", 11) == 0 && ver[11] == '.' &&
               ver[12] >= '0' && ver[12] <= '9')
                  ? (ver[12] - '0')
                  : 0;
  c->es_minor = minor;
  GLint max_db = 0;
  H.glGetIntegerv(GL_MAX_DRAW_BUFFERS, &max_db);
  if (minor >= 2) {
    c->idx = &H.indexed[0];
  } else if (host_ext_supported("GL_EXT_draw_buffers_indexed")) {
    c->idx = &H.indexed[1];
  } else if (host_ext_supported("GL_OES_draw_buffers_indexed")) {
    c->idx = &H.indexed[2];
  } else {
    c->idx = NULL;
  }
  if (c->idx) {
    CHECK(c->idx->ready && max_db >= 2);
    printf("indexed draw buffers: %s\n", c->idx == &H.indexed[0] ? "core" :
           c->idx == &H.indexed[1] ? "EXT" : "OES");
  }
  CHECK_EQ(H.glGetError(), GL_NO_ERROR);
}

static void canary_apply(const host_canary *c) {
  H.glUseProgram(c->prog);
  H.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, c->draw_fbo);
  H.glBindFramebuffer(GL_READ_FRAMEBUFFER, c->read_fbo);
  H.glBindRenderbuffer(GL_RENDERBUFFER, c->rbo);
  H.glBindVertexArray(c->vao);
  H.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, c->ebo);
  H.glBindBuffer(GL_ARRAY_BUFFER, c->vbo);
  H.glBindBuffer(GL_COPY_WRITE_BUFFER, c->cwb);
  H.glBindBuffer(GL_PIXEL_UNPACK_BUFFER, c->pbo);
  H.glBindBufferRange(GL_UNIFORM_BUFFER, 3, c->ubo_idx3, c->ubo3_start, c->ubo3_size);
  H.glBindBufferBase(GL_UNIFORM_BUFFER, 5, c->ubo_idx5);
  H.glBindBuffer(GL_UNIFORM_BUFFER, c->ubo_gen);
  H.glActiveTexture(GL_TEXTURE0 + 3);
  H.glBindTexture(GL_TEXTURE_2D, c->tex3);
  H.glBindSampler(3, c->samp3);
  H.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  H.glPixelStorei(GL_UNPACK_ROW_LENGTH, 7);
  H.glPixelStorei(GL_UNPACK_SKIP_ROWS, 2);
  H.glPixelStorei(GL_UNPACK_SKIP_PIXELS, 3);
  H.glViewport(3, 5, 11, 13);
  H.glEnable(GL_SCISSOR_TEST);
  H.glScissor(1, 2, 3, 4);
  if (c->idx) {
    c->idx->glEnablei(GL_BLEND, 0);
    c->idx->glColorMaski(0, GL_FALSE, GL_TRUE, GL_FALSE, GL_TRUE);
    c->idx->glBlendFuncSeparatei(0, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_DST_ALPHA,
                                 GL_ONE_MINUS_DST_ALPHA);
    c->idx->glBlendEquationSeparatei(0, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT);
    c->idx->glDisablei(GL_BLEND, 1);
    c->idx->glColorMaski(1, GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE);
    c->idx->glBlendFuncSeparatei(1, GL_ONE, GL_ZERO, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    c->idx->glBlendEquationSeparatei(1, GL_FUNC_ADD, GL_FUNC_SUBTRACT);
  } else {
    H.glEnable(GL_BLEND);
    H.glBlendFuncSeparate(GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_DST_ALPHA,
                          GL_ONE_MINUS_DST_ALPHA);
    H.glBlendEquationSeparate(GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT);
    H.glColorMask(GL_FALSE, GL_TRUE, GL_FALSE, GL_TRUE);
  }
  H.glEnable(GL_DEPTH_TEST);
  H.glDepthMask(GL_FALSE);
  H.glDepthFunc(GL_GREATER);
  H.glLineWidth(c->line_width);
  H.glDepthRangef(0.6f, 0.9f);
  H.glEnable(GL_STENCIL_TEST);
  H.glStencilFunc(GL_NEVER, 0, 0xFFu);
  H.glStencilMaskSeparate(GL_FRONT, 0x0Fu);
  H.glStencilMaskSeparate(GL_BACK, 0xF0u);
  H.glClearStencil(0x5A);
  H.glEnable(GL_RASTERIZER_DISCARD);
  H.glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
  H.glEnable(GL_SAMPLE_COVERAGE);
  H.glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
  H.glEnable(GL_CULL_FACE);
  H.glCullFace(GL_FRONT);
  H.glFrontFace(GL_CW);
  H.glEnable(GL_POLYGON_OFFSET_FILL);
  H.glPolygonOffset(2.5f, 3.25f);
  H.glDisable(GL_DITHER);
  H.glClearColor(0.25f, 0.5f, 0.75f, 0.125f);
  H.glClearDepthf(0.375f);
  CHECK_EQ(H.glGetError(), GL_NO_ERROR);
}

static void canary_verify(const host_canary *c) {
  GLint v = 0, v4[4] = {0};
  GLint64 v64 = 0;
  GLboolean b = 0, b4[4] = {0};
  GLfloat f = 0.0f, f2[2] = {0}, f4[4] = {0};
  CHECK_EQ(H.glGetError(), GL_NO_ERROR);
  H.glGetIntegerv(GL_CURRENT_PROGRAM, &v);
  CHECK_EQ(v, (GLint)c->prog);
  H.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &v);
  CHECK_EQ(v, (GLint)c->draw_fbo);
  H.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &v);
  CHECK_EQ(v, (GLint)c->read_fbo);
  H.glGetIntegerv(GL_RENDERBUFFER_BINDING, &v);
  CHECK_EQ(v, (GLint)c->rbo);
  H.glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &v);
  CHECK_EQ(v, (GLint)c->vao);
  H.glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &v);
  CHECK_EQ(v, (GLint)c->ebo);
  H.glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &v);
  CHECK_EQ(v, (GLint)c->vbo);
  H.glGetIntegerv(GL_UNIFORM_BUFFER_BINDING, &v);
  CHECK_EQ(v, (GLint)c->ubo_gen);
  H.glGetIntegerv(GL_COPY_WRITE_BUFFER, &v);
  CHECK_EQ(v, (GLint)c->cwb);
  H.glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &v);
  CHECK_EQ(v, (GLint)c->pbo);
  H.glGetIntegeri_v(GL_UNIFORM_BUFFER_BINDING, 3, &v);
  CHECK_EQ(v, (GLint)c->ubo_idx3);
  H.glGetInteger64i_v(GL_UNIFORM_BUFFER_START, 3, &v64);
  CHECK_EQ(v64, (GLint64)c->ubo3_start);
  H.glGetInteger64i_v(GL_UNIFORM_BUFFER_SIZE, 3, &v64);
  CHECK_EQ(v64, (GLint64)c->ubo3_size);
  H.glGetIntegeri_v(GL_UNIFORM_BUFFER_BINDING, 5, &v);
  CHECK_EQ(v, (GLint)c->ubo_idx5);
  H.glGetIntegerv(GL_ACTIVE_TEXTURE, &v);
  CHECK_EQ(v, GL_TEXTURE0 + 3);
  H.glGetIntegerv(GL_TEXTURE_BINDING_2D, &v);
  CHECK_EQ(v, (GLint)c->tex3);
  H.glGetIntegerv(GL_SAMPLER_BINDING, &v);
  CHECK_EQ(v, (GLint)c->samp3);
  H.glGetIntegerv(GL_UNPACK_ALIGNMENT, &v);
  CHECK_EQ(v, 1);
  H.glGetIntegerv(GL_UNPACK_ROW_LENGTH, &v);
  CHECK_EQ(v, 7);
  H.glGetIntegerv(GL_UNPACK_SKIP_ROWS, &v);
  CHECK_EQ(v, 2);
  H.glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &v);
  CHECK_EQ(v, 3);
  H.glGetIntegerv(GL_VIEWPORT, v4);
  CHECK(v4[0] == 3 && v4[1] == 5 && v4[2] == 11 && v4[3] == 13);
  CHECK_EQ(H.glIsEnabled(GL_SCISSOR_TEST), GL_TRUE);
  H.glGetIntegerv(GL_SCISSOR_BOX, v4);
  CHECK(v4[0] == 1 && v4[1] == 2 && v4[2] == 3 && v4[3] == 4);
  if (c->idx) {
    CHECK_EQ(c->idx->glIsEnabledi(GL_BLEND, 0), GL_TRUE);
    H.glGetBooleanv(GL_COLOR_WRITEMASK, b4);
    CHECK(b4[0] == GL_FALSE && b4[1] == GL_TRUE && b4[2] == GL_FALSE && b4[3] == GL_TRUE);
    H.glGetIntegeri_v(GL_BLEND_SRC_RGB, 0, &v);
    CHECK_EQ(v, GL_SRC_COLOR);
    H.glGetIntegeri_v(GL_BLEND_DST_RGB, 0, &v);
    CHECK_EQ(v, GL_ONE_MINUS_SRC_COLOR);
    H.glGetIntegeri_v(GL_BLEND_SRC_ALPHA, 0, &v);
    CHECK_EQ(v, GL_DST_ALPHA);
    H.glGetIntegeri_v(GL_BLEND_DST_ALPHA, 0, &v);
    CHECK_EQ(v, GL_ONE_MINUS_DST_ALPHA);
    H.glGetIntegeri_v(GL_BLEND_EQUATION_RGB, 0, &v);
    CHECK_EQ(v, GL_FUNC_SUBTRACT);
    H.glGetIntegeri_v(GL_BLEND_EQUATION_ALPHA, 0, &v);
    CHECK_EQ(v, GL_FUNC_REVERSE_SUBTRACT);
    CHECK_EQ(c->idx->glIsEnabledi(GL_BLEND, 1), GL_FALSE);
    GLint mask[4] = {0};
    H.glGetIntegeri_v(GL_COLOR_WRITEMASK, 1, mask);
    CHECK(mask[0] == 1 && mask[1] == 0 && mask[2] == 1 && mask[3] == 0);
    H.glGetIntegeri_v(GL_BLEND_SRC_RGB, 1, &v);
    CHECK_EQ(v, GL_ONE);
    H.glGetIntegeri_v(GL_BLEND_DST_RGB, 1, &v);
    CHECK_EQ(v, GL_ZERO);
    H.glGetIntegeri_v(GL_BLEND_SRC_ALPHA, 1, &v);
    CHECK_EQ(v, GL_SRC_ALPHA);
    H.glGetIntegeri_v(GL_BLEND_DST_ALPHA, 1, &v);
    CHECK_EQ(v, GL_ONE_MINUS_SRC_ALPHA);
    H.glGetIntegeri_v(GL_BLEND_EQUATION_RGB, 1, &v);
    CHECK_EQ(v, GL_FUNC_ADD);
    H.glGetIntegeri_v(GL_BLEND_EQUATION_ALPHA, 1, &v);
    CHECK_EQ(v, GL_FUNC_SUBTRACT);
  } else {
    CHECK_EQ(H.glIsEnabled(GL_BLEND), GL_TRUE);
    H.glGetIntegerv(GL_BLEND_SRC_RGB, &v);
    CHECK_EQ(v, GL_SRC_COLOR);
    H.glGetIntegerv(GL_BLEND_DST_RGB, &v);
    CHECK_EQ(v, GL_ONE_MINUS_SRC_COLOR);
    H.glGetIntegerv(GL_BLEND_SRC_ALPHA, &v);
    CHECK_EQ(v, GL_DST_ALPHA);
    H.glGetIntegerv(GL_BLEND_DST_ALPHA, &v);
    CHECK_EQ(v, GL_ONE_MINUS_DST_ALPHA);
    H.glGetIntegerv(GL_BLEND_EQUATION_RGB, &v);
    CHECK_EQ(v, GL_FUNC_SUBTRACT);
    H.glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &v);
    CHECK_EQ(v, GL_FUNC_REVERSE_SUBTRACT);
    H.glGetBooleanv(GL_COLOR_WRITEMASK, b4);
    CHECK(b4[0] == GL_FALSE && b4[1] == GL_TRUE && b4[2] == GL_FALSE && b4[3] == GL_TRUE);
  }
  CHECK_EQ(H.glIsEnabled(GL_DEPTH_TEST), GL_TRUE);
  H.glGetBooleanv(GL_DEPTH_WRITEMASK, &b);
  CHECK_EQ(b, GL_FALSE);
  H.glGetIntegerv(GL_DEPTH_FUNC, &v);
  CHECK_EQ(v, GL_GREATER);
  H.glGetFloatv(GL_LINE_WIDTH, &f);
  CHECK(fabsf(f - c->line_width) < 1e-6f);
  H.glGetFloatv(GL_DEPTH_RANGE, f2);
  CHECK(fabsf(f2[0] - 0.6f) < 1e-6f && fabsf(f2[1] - 0.9f) < 1e-6f);
  CHECK_EQ(H.glIsEnabled(GL_STENCIL_TEST), GL_TRUE);
  H.glGetIntegerv(GL_STENCIL_FUNC, &v);
  CHECK_EQ(v, GL_NEVER);
  H.glGetIntegerv(GL_STENCIL_WRITEMASK, &v);
  CHECK_EQ(v, 0x0F);
  H.glGetIntegerv(GL_STENCIL_BACK_WRITEMASK, &v);
  CHECK_EQ(v, 0xF0);
  H.glGetIntegerv(GL_STENCIL_CLEAR_VALUE, &v);
  CHECK_EQ(v, 0x5A);
  CHECK_EQ(H.glIsEnabled(GL_RASTERIZER_DISCARD), GL_TRUE);
  CHECK_EQ(H.glIsEnabled(GL_PRIMITIVE_RESTART_FIXED_INDEX), GL_TRUE);
  CHECK_EQ(H.glIsEnabled(GL_SAMPLE_COVERAGE), GL_TRUE);
  CHECK_EQ(H.glIsEnabled(GL_SAMPLE_ALPHA_TO_COVERAGE), GL_TRUE);
  CHECK_EQ(H.glIsEnabled(GL_CULL_FACE), GL_TRUE);
  H.glGetIntegerv(GL_CULL_FACE_MODE, &v);
  CHECK_EQ(v, GL_FRONT);
  H.glGetIntegerv(GL_FRONT_FACE, &v);
  CHECK_EQ(v, GL_CW);
  CHECK_EQ(H.glIsEnabled(GL_POLYGON_OFFSET_FILL), GL_TRUE);
  H.glGetFloatv(GL_POLYGON_OFFSET_FACTOR, &f);
  CHECK(fabsf(f - 2.5f) < 1e-6f);
  H.glGetFloatv(GL_POLYGON_OFFSET_UNITS, &f);
  CHECK(fabsf(f - 3.25f) < 1e-6f);
  CHECK_EQ(H.glIsEnabled(GL_DITHER), GL_FALSE);
  H.glGetFloatv(GL_COLOR_CLEAR_VALUE, f4);
  CHECK(fabsf(f4[0] - 0.25f) < 1e-5f && fabsf(f4[1] - 0.5f) < 1e-5f &&
        fabsf(f4[2] - 0.75f) < 1e-5f && fabsf(f4[3] - 0.125f) < 1e-5f);
  H.glGetFloatv(GL_DEPTH_CLEAR_VALUE, &f);
  CHECK(fabsf(f - 0.375f) < 1e-5f);
  CHECK_EQ(H.glGetError(), GL_NO_ERROR);
}

static void canary_destroy(const host_canary *c) {
  H.glUseProgram(0);
  H.glBindFramebuffer(GL_FRAMEBUFFER, 0);
  H.glBindRenderbuffer(GL_RENDERBUFFER, 0);
  H.glBindVertexArray(0);
  H.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
  H.glBindBuffer(GL_ARRAY_BUFFER, 0);
  H.glBindBuffer(GL_UNIFORM_BUFFER, 0);
  H.glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
  H.glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
  H.glBindBufferBase(GL_UNIFORM_BUFFER, 3, 0);
  H.glBindBufferBase(GL_UNIFORM_BUFFER, 5, 0);
  H.glActiveTexture(GL_TEXTURE0 + 3);
  H.glBindTexture(GL_TEXTURE_2D, 0);
  H.glBindSampler(3, 0);
  H.glDeleteProgram(c->prog);
  H.glDeleteSamplers(1, &c->samp3);
  H.glDeleteBuffers(1, &c->vbo);
  H.glDeleteBuffers(1, &c->ebo);
  H.glDeleteBuffers(1, &c->ubo_gen);
  H.glDeleteBuffers(1, &c->ubo_idx3);
  H.glDeleteBuffers(1, &c->ubo_idx5);
  H.glDeleteBuffers(1, &c->cwb);
  H.glDeleteBuffers(1, &c->pbo);
  H.glDeleteVertexArrays(1, &c->vao);
  H.glDeleteRenderbuffers(1, &c->rbo);
  H.glDeleteFramebuffers(1, &c->draw_fbo);
  H.glDeleteFramebuffers(1, &c->read_fbo);
  H.glDeleteTextures(1, &c->draw_tex);
  H.glDeleteTextures(1, &c->read_tex);
  H.glDeleteTextures(1, &c->tex3);
}

/* Fullscreen quad with v=0 at top (NDC y=+1) and v=1 at bottom (NDC y=-1). */
/* ---- Pipeline jobs ---- */

#include "pion_gpu_job_test.h"

typedef struct gl_jobs {
  EGLDisplay dpy;
  EGLContext ctx, foreign, worker[JT_WORKERS]; /* workers share with ctx, foreign does not */
  EGLSurface surf, wsurf[JT_WORKERS];
  GLuint tex;
} gl_jobs;

static int64_t gj_adopt(void *p) {
  const gl_jobs *c = (const gl_jobs *)p;
  pion_gpu_host_device hd = {(uint32_t)sizeof hd, PION_GPU_HOST_GLES3, c->dpy, c->ctx};
  return pion_gpu_device_adopt(&hd, NULL);
}

static int64_t gj_wrap(void *p, int64_t dev) {
  const gl_jobs *c = (const gl_jobs *)p;
  pion_gpu_host_texture ht = {(uint32_t)sizeof ht, (void *)(uintptr_t)c->tex, JT_W, JT_H,
                              PION_GPU_FMT_RGBA8_UNORM, 1};
  return pion_gpu_rt_wrap(dev, &ht, PION_GPU_FMT_NONE, 1, NULL);
}

static int gj_pass(void *p, int64_t dev, int64_t rt, const void *pass, int64_t len, int submit,
                   char **err) {
  (void)p;
  (void)submit;
  return pion_gpu_render_pass_host(dev, rt, pass, len, NULL, err);
}

static void gj_read(void *p, unsigned char px[4]) {
  const gl_jobs *c = (const gl_jobs *)p;
  unsigned char all[JT_W * JT_H * 4];
  host_read_rgba8(c->tex, JT_W, JT_H, all);
  memcpy(px, all + (JT_H / 2 * JT_W + JT_W / 2) * 4, 4);
}

static void gj_enter(void *p, int slot) {
  const gl_jobs *c = (const gl_jobs *)p;
  H.eglBindAPI(EGL_OPENGL_ES_API);
  if (!H.eglMakeCurrent(c->dpy, c->wsurf[slot], c->wsurf[slot], c->worker[slot])) {
    fprintf(stderr, "gpu host (gles3): cannot make worker context %d current\n", slot);
    abort();
  }
}

static void gj_leave(void *p, int slot) {
  const gl_jobs *c = (const gl_jobs *)p;
  if (H.eglGetCurrentContext() != c->worker[slot]) {
    fprintf(stderr, "gpu host (gles3): a job changed the worker's context\n");
    abort();
  }
  H.eglMakeCurrent(c->dpy, NULL, NULL, NULL);
}

#ifdef PION_GPU_TESTING
void pion_gpu_test_gles3_fault(int how);
int pion_gpu_test_gles3_lose_at(int n);
static void gj_lose(int mode) { pion_gpu_test_gles3_fault(mode + 1); }
void pion_gpu_test_gles3_fail_warm_up(void);
int pion_gpu_test_gles3_warm_ups(void);

/* The draw `run` makes with every program: which jobs have it, that it leaves the worker's context
 * alone, and that its failure costs nothing but the draw. */
static void test_job_warm_ups(const jt_env *e, const gl_jobs *c) {
  const pion_gpu_host_api *api = e->api;
  jt_scene s = jt_scene_new(e);
  /* Every kind of target and topology in one batch. A note would tell of a draw that failed. */
  static const int kinds[][4] = {{PION_GPU_FMT_RGBA8_UNORM, 0, 1, PION_GPU_TOPO_TRIANGLES},
                                 {PION_GPU_FMT_RGBA8_UNORM, 1, 1, PION_GPU_TOPO_TRIANGLES},
                                 {PION_GPU_FMT_RGBA8_UNORM, 1, 4, PION_GPU_TOPO_TRIANGLES},
                                 {PION_GPU_FMT_RGBA8_UNORM_SRGB, 0, 4, PION_GPU_TOPO_LINES},
                                 {PION_GPU_FMT_RGBA16_FLOAT, 1, 1, PION_GPU_TOPO_POINTS},
                                 {PION_GPU_FMT_DEPTH32_FLOAT, 1, 1, PION_GPU_TOPO_TRIANGLES},
                                 {PION_GPU_FMT_DEPTH24_STENCIL8, 1, 1, PION_GPU_TOPO_TRIANGLES}};
  enum { KINDS = sizeof kinds / sizeof kinds[0] };
  int64_t out[KINDS] = {0};
  char *err = NULL;
  wb b = {0};
  w32(&b, KINDS);
  for (int i = 0; i < KINDS; i++) {
    wb d = encode_solid_topology(kinds[i][0], kinds[i][1], kinds[i][2], kinds[i][3]);
    w32(&b, (int32_t)d.n);
    wb_put(&b, d.p, d.n);
    free(d.p);
  }
  int64_t job = api->pipeline_job_new(s.dev, b.p, (int64_t)b.n, &err);
  CHECK(job > 0);
  if (err) {
    fprintf(stderr, "warm-up kinds: %s\n", err);
  }
  drop_err(&err);
  int before = pion_gpu_test_gles3_warm_ups();
  CHECK_EQ(jt_run_on_worker(e, job), PION_GPU_OK);
  CHECK_EQ(pion_gpu_test_gles3_warm_ups() - before, KINDS);
  CHECK_EQ(api->pipeline_job_finish(s.dev, job, out, KINDS, NULL, &err), KINDS);
  CHECK(!err);
  if (err) {
    fprintf(stderr, "warm-up kinds: %s\n", err);
  }
  drop_err(&err);

  /* None by `pipelines_new`: it would stop the thread that draws. */
  const jt_pipe red = {JT_SOLID, 1, 0, 0, 0, 0}, tex = {JT_TWO_TEX, 0, 0, 0, 0, 0};
  before = pion_gpu_test_gles3_warm_ups();
  CHECK_EQ(api->pipelines_new(s.dev, b.p, (int64_t)b.n, out, KINDS, NULL, NULL), KINDS);
  CHECK_EQ(pion_gpu_test_gles3_warm_ups(), before);
  free(b.p);

  /* One that fails: `finish` succeeds, with a note, and the other pipeline still gets its own. */
  const jt_pipe two[2] = {red, tex};
  job = jt_job(e, s.dev, two, 2);
  pion_gpu_test_gles3_fail_warm_up();
  before = pion_gpu_test_gles3_warm_ups();
  CHECK_EQ(jt_run_on_worker(e, job), PION_GPU_OK);
  CHECK_EQ(pion_gpu_test_gles3_warm_ups() - before, 2);
  int32_t bad = 77;
  CHECK_EQ(api->pipeline_job_finish(s.dev, job, out, 2, &bad, &err), 2);
  CHECK_EQ(bad, -1);
  CHECK(err && strstr(err, "pipeline 0: no warm-up draw: GL error 0x0500"));
  drop_err(&err);
  CHECK_EQ(H.glGetError(), GL_NO_ERROR);
  jt_draw(e, &s, JT_SOLID, out[0], 1, 0, 0);
  jt_draw(e, &s, JT_TWO_TEX, out[1], 0, 0, 1);

  /* The worker's context keeps its state; one that shares with the host's, run on this thread. */
  CHECK(H.eglMakeCurrent(c->dpy, c->surf, c->surf, c->worker[0]));
  host_canary canary;
  canary_setup(&canary);
  canary_apply(&canary);
  job = jt_job(e, s.dev, two, 2);
  before = pion_gpu_test_gles3_warm_ups();
  CHECK_EQ(api->pipeline_job_run(job), PION_GPU_OK);
  CHECK_EQ(pion_gpu_test_gles3_warm_ups() - before, 2);
  canary_verify(&canary);
  canary_destroy(&canary);
  CHECK(H.eglMakeCurrent(c->dpy, c->surf, c->surf, c->ctx));
  CHECK_EQ(jt_finish(e, s.dev, job, out, 2), 2);
  jt_draw(e, &s, JT_SOLID, out[0], 1, 0, 0);
  jt_draw(e, &s, JT_TWO_TEX, out[1], 0, 0, 1);
  api->device_close(s.dev);
  JT_CHECK_NO_LIVE_JOBS();
}
#endif

#ifdef PION_GPU_TESTING
/* A query the application has open in the worker's context while a job runs: it sees nothing of the
 * warm-up draws, although this shader fills its target whatever the vertex data. */
static void test_job_queries(const jt_env *e, const gl_jobs *c) {
  enum { GL_ANY = 0x8C2F, GL_ANY_CONSERVATIVE = 0x8D6A, GL_PRIMITIVES = 0x8C87, GL_RESULT = 0x8866 };
  const pion_gpu_host_api *api = e->api;
  jt_scene s = jt_scene_new(e);
  wb d = encode_solid_vs("#version 300 es\nlayout(location = 0) in vec2 pos;\nvoid main() {\n"
                         "  gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0,"
                         " 0.0, 1.0);\n}\n",
                         PION_GPU_FMT_RGBA8_UNORM, 0, 1, PION_GPU_TOPO_TRIANGLES);
  wb b = {0};
  w32(&b, 1);
  w32(&b, (int32_t)d.n);
  wb_put(&b, d.p, d.n);
  free(d.p);
  const GLenum targets[] = {GL_ANY, GL_ANY_CONSERVATIVE, GL_PRIMITIVES, 0};
  CHECK(H.eglMakeCurrent(c->dpy, c->surf, c->surf, c->worker[0]));
  GLint minor = 0;
  H.glGetIntegerv(0x821C /* GL_MINOR_VERSION */, &minor);
  int tried = 0;
  for (int i = 0; i < 4; i++) {
    const GLenum t = targets[i];
    if (t == GL_PRIMITIVES && minor < 2) {
      continue;
    }
    tried++;
    char *err = NULL;
    int64_t out = 0;
    GLuint q = 0, seen = 77;
    int64_t job = api->pipeline_job_new(s.dev, b.p, (int64_t)b.n, &err);
    CHECK(job > 0 && !err);
    const int before = pion_gpu_test_gles3_warm_ups();
    if (t) {
      H.glGenQueries(1, &q);
      H.glBeginQuery(t, q);
    }
    CHECK_EQ(api->pipeline_job_run(job), PION_GPU_OK);
    CHECK_EQ(pion_gpu_test_gles3_warm_ups() - before, !t);
    if (t) {
      H.glEndQuery(t);
      H.glGetQueryObjectuiv(q, GL_RESULT, &seen);
      CHECK_EQ(seen, 0);
      H.glDeleteQueries(1, &q);
    }
    CHECK_EQ(H.glGetError(), GL_NO_ERROR);
    CHECK(H.eglMakeCurrent(c->dpy, c->surf, c->surf, c->ctx));
    CHECK_EQ(api->pipeline_job_finish(s.dev, job, &out, 1, NULL, &err), 1);
    CHECK(t ? err && strstr(err, "no warm-up draws: a query") : !err);
    drop_err(&err);
    jt_draw(e, &s, JT_UNIFORM, out, 0, 1, 0);
    CHECK(H.eglMakeCurrent(c->dpy, c->surf, c->surf, c->worker[0]));
  }
  CHECK(tried >= 3);
  printf("pipeline jobs: %d kinds of query saw nothing of a warm-up\n", tried - 1);
  free(b.p);
  CHECK(H.eglMakeCurrent(c->dpy, c->surf, c->surf, c->ctx));
  api->device_close(s.dev);
  JT_CHECK_NO_LIVE_JOBS();
}

/* The loss of the context is told as that, whichever step reads the error first, and never as a fault
 * of a pipeline; the other modes of `gj_lose` are in the shared test. */
static void test_job_lost_context(const jt_env *e) {
  jt_scene s = jt_scene_new(e);
  const jt_pipe two[2] = {{JT_SOLID, 1, 0, 0, 0, 0}, {JT_SOLID, 0, 1, 0, 0, 0}};
  for (int how = 3; how <= 7; how++) {
    char *err = NULL;
    int32_t bad = 77;
    int64_t out[2] = {0}, job = jt_job(e, s.dev, two, 2);
    pion_gpu_test_gles3_fault(how);
    CHECK_EQ(jt_run_on_worker(e, job), how == 7 ? PION_GPU_OK : PION_GPU_E_DEVICE_LOST);
    CHECK_EQ(e->api->pipeline_job_finish(s.dev, job, out, 2, &bad, &err), PION_GPU_E_DEVICE_LOST);
    CHECK_EQ(bad, -1);
    CHECK(err && !strcmp(err, "the context is lost"));
    drop_err(&err);
    CHECK_EQ(jt_finish(e, s.dev, job, out, 2), PION_GPU_E_INVALID_HANDLE);
    JT_CHECK_NO_LIVE_JOBS();
  }
  e->api->device_close(s.dev);
}

/* A job run in the adopted context is refused without an error read there: a loss that waits to be
 * read is still found by the next call on the device, so no job that had compiled is published. */
static void test_job_lost_in_own_context(const jt_env *e) {
  const jt_pipe red = {JT_SOLID, 1, 0, 0, 0, 0};
  for (int order = 0; order < 3; order++) {
    for (int lost = 0; lost <= 1; lost++) {
      jt_scene s = jt_scene_new(e);
      int64_t out = -5, a = jt_job(e, s.dev, &red, 1), b = jt_job(e, s.dev, &red, 1);
      CHECK_EQ(jt_run_on_worker(e, b), PION_GPU_OK);
      (void)pion_gpu_test_gles3_lose_at(lost); /* the next error read, whoever makes it */
      CHECK_EQ(e->api->pipeline_job_run(a), PION_GPU_E_INVALID_ARGUMENT);
      if (order == 0) {
        CHECK_EQ(jt_finish(e, s.dev, a, &out, 1),
                 lost ? PION_GPU_E_DEVICE_LOST : PION_GPU_E_INVALID_ARGUMENT);
      } else if (order == 1) {
        e->api->pipeline_job_drop(a);
      }
      CHECK_EQ(jt_finish(e, s.dev, b, &out, 1), lost ? PION_GPU_E_DEVICE_LOST : 1);
      CHECK(lost ? out == -5 : out > 0);
      if (order == 2) {
        CHECK_EQ(jt_finish(e, s.dev, a, &out, 1),
                 lost ? PION_GPU_E_DEVICE_LOST : PION_GPU_E_INVALID_ARGUMENT);
      }
      CHECK_EQ(pion_gpu_test_gles3_lose_at(0), 0);
      e->api->device_close(s.dev);
      JT_CHECK_NO_LIVE_JOBS();
    }
  }
}

/* The loss read at each error read of `finish` in turn, the first of which are not the adoption's
 * own: with `dropped` jobs whose pipelines it frees on the way, and for a job that had failed. */
static void test_job_lost_in_finish(const jt_env *e) {
  const jt_pipe good = {JT_SOLID, 1, 0, 0, 0, 0}, broken = {JT_BROKEN, 0, 0, 0, 0, 0};
  int reads[2][2] = {{0, 0}, {0, 0}};
  for (int fails = 0; fails < 2; fails++) {
    for (int dropped = 0; dropped < 2; dropped++) {
      for (int at = 1, left = 0; left == 0; at++) {
        jt_scene s = jt_scene_new(e);
        for (int i = 0; i < dropped; i++) {
          int64_t gone = jt_job(e, s.dev, &good, 1);
          CHECK_EQ(jt_run_on_worker(e, gone), PION_GPU_OK);
          e->api->pipeline_job_drop(gone);
        }
        CHECK_EQ(pion_gpu_test_live_jobs(), dropped);
        int64_t job = jt_job(e, s.dev, fails ? &broken : &good, 1);
        int64_t next = jt_job(e, s.dev, &good, 1);
        CHECK_EQ(jt_run_on_worker(e, job), fails ? PION_GPU_E_SHADER_COMPILE : PION_GPU_OK);
        CHECK_EQ(jt_run_on_worker(e, next), PION_GPU_OK);
        char *err = NULL;
        int32_t bad = 77;
        int64_t out = -5;
        (void)pion_gpu_test_gles3_lose_at(at);
        int rc = e->api->pipeline_job_finish(s.dev, job, &out, 1, &bad, &err);
        left = pion_gpu_test_gles3_lose_at(0);
        if (left == 0) {
          reads[fails][dropped] = at;
          CHECK_EQ(rc, PION_GPU_E_DEVICE_LOST);
          CHECK_EQ(bad, -1);
          CHECK_EQ(out, -5);
          CHECK(err && !strcmp(err, "the context is lost"));
          /* and the next one, which reads no error itself */
          CHECK_EQ(jt_finish(e, s.dev, next, &out, 1), PION_GPU_E_DEVICE_LOST);
          CHECK_EQ(out, -5);
        } else { /* fewer reads than that: nothing was lost */
          CHECK_EQ(rc, fails ? PION_GPU_E_SHADER_COMPILE : 1);
          CHECK_EQ(bad, fails ? 0 : -1);
          CHECK_EQ(jt_finish(e, s.dev, next, &out, 1), 1);
        }
        drop_err(&err);
        JT_CHECK_NO_LIVE_JOBS();
        e->api->device_close(s.dev);
      }
    }
  }
  /* Lost, and told, as the device was adopted. */
  (void)pion_gpu_test_gles3_lose_at(1);
  int64_t dev = e->adopt(e->ctx), out = -5, job = jt_job(e, dev, &good, 1);
  CHECK_EQ(pion_gpu_test_gles3_lose_at(0), 0);
  CHECK_EQ(jt_run_on_worker(e, job), PION_GPU_OK);
  CHECK_EQ(jt_finish(e, dev, job, &out, 1), PION_GPU_E_DEVICE_LOST);
  CHECK_EQ(out, -5);
  e->api->device_close(dev);
  /* The context check and the adoption read at least once each, the clean-up once more. */
  CHECK(reads[0][0] >= 3 && reads[0][1] > reads[0][0] && reads[1][0] >= 2 && reads[1][1] > reads[1][0]);
  printf("pipeline jobs: the loss of the context told at each of the %d and %d error reads of finish\n",
         reads[0][0], reads[0][1]);
}

static int programs_alive(void) {
  int n = 0;
  for (GLuint name = 1; name < 4096; name++) {
    n += H.glIsProgram(name) == GL_TRUE;
  }
  return n;
}
#endif

/* The context a job runs in, and the one it is finished in. */
static void test_job_contexts(const jt_env *e, const gl_jobs *c) {
  enum { OWN = 200 };
  const pion_gpu_host_api *api = e->api;
  jt_scene s = jt_scene_new(e);
  const jt_pipe red = {JT_SOLID, 1, 0, 0, 0, 0};
  char *err = NULL;
  int64_t out = 0;

  /* No context at all. */
  int64_t job = jt_job(e, s.dev, &red, 1);
  H.eglMakeCurrent(c->dpy, NULL, NULL, NULL);
  CHECK_EQ(api->pipeline_job_run(job), PION_GPU_E_DEVICE_LOST);
  CHECK(H.eglMakeCurrent(c->dpy, c->surf, c->surf, c->ctx));
  CHECK_EQ(api->pipeline_job_finish(s.dev, job, &out, 1, NULL, &err), PION_GPU_E_DEVICE_LOST);
  CHECK(err && strstr(err, "no EGL context"));
  drop_err(&err);

  /* A context that shares nothing: refused before anything is made in it. Where a driver's names
   * hide that (`blind`), `finish` finds out. Then the program that was linked has a name that is also
   * one of the host's own programs here; that one must be neither drawn with nor deleted. */
  static GLuint own[OWN];
  for (int i = 0; i < OWN; i++) {
    own[i] = H.glCreateProgram();
  }
  for (int k = 0; k < 4; k++) {
    const int dropped = k & 1, blind = k >> 1;
    job = jt_job(e, s.dev, &red, 1);
    CHECK(H.eglMakeCurrent(c->dpy, c->surf, c->surf, c->foreign));
#ifdef PION_GPU_TESTING
    const int before = programs_alive();
    pion_gpu_test_gles3_fault(blind ? 8 : 0);
    CHECK_EQ(api->pipeline_job_run(job), blind ? PION_GPU_OK : PION_GPU_E_INVALID_ARGUMENT);
    CHECK_EQ(programs_alive() - before, blind);
#else
    (void)blind;
    CHECK_EQ(api->pipeline_job_run(job), PION_GPU_E_INVALID_ARGUMENT);
#endif
    CHECK(H.eglMakeCurrent(c->dpy, c->surf, c->surf, c->ctx));
    if (dropped) {
      api->pipeline_job_drop(job);
    } else {
      CHECK_EQ(api->pipeline_job_finish(s.dev, job, &out, 1, NULL, &err),
               PION_GPU_E_INVALID_ARGUMENT);
      CHECK(err && strstr(err, "shares no objects"));
      drop_err(&err);
      CHECK_EQ(jt_finish(e, s.dev, job, &out, 1), PION_GPU_E_INVALID_HANDLE);
    }
  }

  /* Finished with the wrong context current: nothing happens, and a second try works. */
  job = jt_job(e, s.dev, &red, 1);
  CHECK_EQ(jt_run_on_worker(e, job), PION_GPU_OK);
  CHECK(H.eglMakeCurrent(c->dpy, c->surf, c->surf, c->foreign));
  CHECK_EQ(jt_finish(e, s.dev, job, &out, 1), PION_GPU_E_DEVICE_LOST);
  CHECK(H.eglMakeCurrent(c->dpy, c->surf, c->surf, c->ctx));
  CHECK_EQ(jt_finish(e, s.dev, job, &out, 1), 1);
  jt_draw(e, &s, JT_SOLID, out, 1, 0, 0);
  JT_CHECK_NO_LIVE_JOBS();
  int alive = 0;
  for (int i = 0; i < OWN; i++) {
    alive += H.glIsProgram(own[i]) == GL_TRUE;
    H.glDeleteProgram(own[i]);
  }
  CHECK_EQ(alive, OWN);

#ifdef PION_GPU_TESTING
  /* Reaping a dropped job tests ownership with GL queries. Even with work
   * pending, a pass in a batch must leave that check to the boundary. */
  job = jt_job(e, s.dev, &red, 1);
  CHECK_EQ(jt_run_on_worker(e, job), PION_GPU_OK);
  api->pipeline_job_drop(job);
  CHECK_EQ(pion_gpu_test_live_jobs(), 1);
  wb pass = jt_encode_pass(&s, JT_SOLID, out, s.ub);
  CHECK_EQ(api->gles3_batch_begin(s.dev, NULL), PION_GPU_OK);
  gl_counts submitted = {0};
  pion_gpu_test_gles3_record(&submitted);
  CHECK_EQ(api->render_pass_host(s.dev, s.rt, pass.p, (int64_t)pass.n, NULL, NULL), PION_GPU_OK);
  pion_gpu_test_gles3_record(NULL);
  CHECK_EQ(submitted.arrays, 1);
  CHECK_EQ(queries(submitted), 0);
  CHECK_EQ(pion_gpu_test_live_jobs(), 1);
  CHECK_EQ(api->gles3_batch_end(s.dev, NULL), PION_GPU_OK);
  JT_CHECK_NO_LIVE_JOBS();
  free(pass.p);
#endif

  /* With the adopted context itself: refused, and neither it nor another job notices. */
  host_canary canary;
  canary_setup(&canary);
  canary_apply(&canary);
  const jt_pipe tex = {JT_TWO_TEX, 0, 0, 0, 0, 0};
  int32_t bad = 77;
  int64_t kept = out;
  job = jt_job(e, s.dev, &tex, 1);
  CHECK_EQ(api->pipeline_job_run(job), PION_GPU_E_INVALID_ARGUMENT);
  canary_verify(&canary);
  CHECK_EQ(api->pipeline_job_run(job), PION_GPU_E_INVALID_ARGUMENT); /* it has run */
  CHECK_EQ(api->pipeline_job_finish(s.dev, job, &out, 1, &bad, &err), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(bad, -1);
  CHECK(out == kept && err && strstr(err, "ran in the adopted context"));
  drop_err(&err);
  canary_verify(&canary);
  job = jt_job(e, s.dev, &tex, 1);
  CHECK_EQ(jt_run_on_worker(e, job), PION_GPU_OK);
  CHECK_EQ(jt_finish(e, s.dev, job, &out, 1), 1);
  canary_verify(&canary);
  jt_draw(e, &s, JT_TWO_TEX, out, 0, 0, 1);
  canary_destroy(&canary);
  api->device_close(s.dev);
  JT_CHECK_NO_LIVE_JOBS();
}

static void test_pipeline_jobs(EGLDisplay dpy, EGLConfig cfg, EGLContext ctx, EGLContext foreign,
                               EGLSurface surf, const char *self, int child) {
  static gl_jobs c; /* static: an exit child's worker may still use it */
  const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
  const EGLint pb[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
  c.dpy = dpy;
  c.ctx = ctx;
  c.foreign = foreign;
  c.surf = surf;
  for (int i = 0; i < JT_WORKERS; i++) {
    c.worker[i] = H.eglCreateContext(dpy, cfg, ctx, ctx_attrs);
    c.wsurf[i] = surf ? H.eglCreatePbufferSurface(dpy, cfg, pb) : NULL;
    CHECK(c.worker[i] != NULL);
  }
  c.tex = make_gl_tex2d(JT_W, JT_H, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 1, NULL);
  static jt_env e;
  e.api = pion_gpu_host_api_v1();
  e.ctx = &c;
  e.adopt = gj_adopt;
  e.wrap_target = gj_wrap;
  e.pass = gj_pass;
  e.read = gj_read;
  e.enter_worker = gj_enter;
  e.leave_worker = gj_leave;
  e.serial = 1;
  e.exit_waits = 1;
  e.heavy = 1000;
  e.late_free = 1;
#ifdef PION_GPU_TESTING
  e.lose_next = gj_lose;
  e.lost_modes = 6;
  if (child) {
    jt_exit_child(&e, child - 1);
  }
#else
  (void)child;
#endif
  jt_run(&e, self);
  test_job_contexts(&e, &c);
#ifdef PION_GPU_TESTING
  test_job_warm_ups(&e, &c);
  test_job_queries(&e, &c);
  test_job_lost_context(&e);
  test_job_lost_in_own_context(&e);
  test_job_lost_in_finish(&e);
#endif
  H.glDeleteTextures(1, &c.tex);
  for (int i = 0; i < JT_WORKERS; i++) {
    H.eglDestroyContext(dpy, c.worker[i]);
    if (c.wsurf[i]) {
      H.eglDestroySurface(dpy, c.wsurf[i]);
    }
  }
}

static const float FULL_UV[24] = {
    -1.0f, 1.0f,  0.0f, 0.0f, -1.0f, -1.0f, 0.0f, 1.0f, 1.0f, -1.0f, 1.0f, 1.0f,
    -1.0f, 1.0f,  0.0f, 0.0f, 1.0f,  -1.0f, 1.0f, 1.0f, 1.0f, 1.0f,  1.0f, 0.0f,
};
/* Top-left quadrant quad: NDC [-1,0] x [0,1] -> rows [0, H/2), cols [0, W/2). */
static const float TOP_LEFT_XY[12] = {
    -1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f,
    -1.0f, 0.0f, 0.0f, 1.0f, -1.0f, 1.0f,
};

static int near_u8(int a, int b, int tol) { return abs(a - b) <= tol; }

#ifdef PION_GPU_TESTING
/* Keep the boundary counts separate. Re-wrap and destroy the same input every
 * time, upload real data and draw from it. The host's reads go through H. */
static void test_batch_counts(int64_t dev, int64_t rt, GLuint target, const host_canary *host,
                              int64_t pipe, int64_t vb, int64_t samp, int batch, int n) {
  const pion_gpu_host_api *api = pion_gpu_host_api_v1();
  const pion_gpu_host_texture t = {PION_GPU_HOST_TEXTURE_V1_SIZE, (void *)(uintptr_t)host->tex3,
                                   2, 2, PION_GPU_FMT_RGBA8_UNORM, 1};
  gl_counts begin = {0}, wrap = {0}, update = {0}, pass = {0}, destroy = {0}, end = {0};
  canary_apply(host);
  if (batch) {
    pion_gpu_test_gles3_record(&begin);
    CHECK_EQ(api->gles3_batch_begin(dev, NULL), PION_GPU_OK);
    CHECK_EQ(begin.program, 2);
    CHECK_EQ(begin.get, 3);
    CHECK_EQ(begin.error, 2);
  }
  for (int i = 0; i < n; i++) {
    pion_gpu_test_gles3_record(&wrap);
    int64_t tex = api->texture_wrap(dev, &t, NULL);
    CHECK(tex > 0);
    pion_gpu_test_gles3_record(&update);
    CHECK_EQ(api->buffer_update(dev, vb, 0, FULL_UV, sizeof FULL_UV, NULL), PION_GPU_OK);
    wb p = encode_tex_pass(16, 16, 1, pipe, vb, tex, samp);
    pion_gpu_test_gles3_record(&pass);
    CHECK_EQ(api->render_pass_host(dev, rt, p.p, (int64_t)p.n, NULL, NULL), PION_GPU_OK);
    free(p.p);
    pion_gpu_test_gles3_record(&destroy);
    api->texture_destroy(dev, tex);
  }
  if (batch) {
    pion_gpu_test_gles3_record(&end);
    CHECK_EQ(api->gles3_batch_end(dev, NULL), PION_GPU_OK);
    CHECK_EQ(end.error, 1);
  }
  pion_gpu_test_gles3_record(NULL);
  CHECK_EQ(update.writes, n);
  CHECK_EQ(pass.arrays, n);
  int total = queries(wrap) + queries(update) + queries(pass) + queries(destroy);
  printf("GLES3 %s x%d GL queries: wrap=%d update=%d pass=%d destroy=%d total=%d "
         "(begin=%d end=%d)\n", batch ? "batch" : "default", n, queries(wrap), queries(update),
         queries(pass), queries(destroy), total, queries(begin), queries(end));
  if (batch) {
    CHECK_EQ(total, 0);
    CHECK_EQ(wrap.calls, 0);
    CHECK_EQ(destroy.calls, 0);
    GLint v = -1;
    H.glActiveTexture(GL_TEXTURE0);
    H.glGetIntegerv(GL_TEXTURE_BINDING_2D, &v);
    CHECK_EQ(v, 0);
    H.glGetIntegerv(GL_SAMPLER_BINDING, &v);
    CHECK_EQ(v, 0);
    H.glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &v);
    CHECK_EQ(v, 0);
    H.glGetIntegerv(GL_COPY_WRITE_BUFFER, &v);
    CHECK_EQ(v, 0);
  } else {
    CHECK_EQ(wrap.get, 2 * n); /* active texture and unit 0 binding, no unpack parameters */
    CHECK_EQ(wrap.is_texture, n);
    CHECK_EQ(wrap.error, 3 * n);
    CHECK_EQ(update.get, n);
    CHECK_EQ(update.error, 2 * n);
    CHECK_EQ(pass.program, 2 * n); /* delete and link status of the host program */
    CHECK_EQ(pass.enabled, (11 + (host->es_minor >= 1)) * n);
    /* 33 fixed reads, then texture + sampler and UBO name + start + size. */
    CHECK_EQ(pass.get, (33 + 2 * PION_GPU_MAX_TEXTURE_BINDINGS + 3 * (PION_GPU_MAX_BINDING_SLOT + 1)) * n);
    CHECK_EQ(pass.error, 2 * n);
    CHECK_EQ(destroy.error, 2 * n);
    canary_verify(host);
  }
  unsigned char px[16 * 16 * 4];
  host_read_rgba8(target, 16, 16, px);
  for (int y = 0; y < 16; y++) {
    for (int x = 0; x < 16; x++) {
      CHECK(!memcmp(px + (y * 16 + x) * 4, CANARY_RGBA + (y / 8 * 2 + x / 8) * 4, 4));
    }
  }
}
#endif

/* The last index is out of bounds. Replacing it would both change the shadow
 * and shrink its maximum. The old prefix is drawable throughout. */
static void test_batch_indices(int64_t dev, int64_t rt, GLuint target, int64_t pipe,
                               int64_t vb, int64_t ub, int wide) {
  const pion_gpu_host_api *api = pion_gpu_host_api_v1();
  const uint16_t short_idx[] = {0, 1, 2, 3, 4, 5, 6};
  const uint32_t long_idx[] = {0, 1, 2, 3, 4, 5, 6};
  int step = wide ? 4 : 2;
  int64_t ib = api->buffer_new(dev, wide ? PION_GPU_BUF_INDEX32 : PION_GPU_BUF_INDEX16,
                               wide ? (const void *)long_idx : (const void *)short_idx, 7 * step, NULL);
  CHECK(ib > 0);
  wb p = encode_solid_pass(16, 16, 1, NULL, 0, 1, pipe, vb, ub);
  /* The pass header is 48 bytes. The draw starts with the pipeline and vertex buffer. */
  memcpy(p.p + 48 + 16, &ib, 8);
  memcpy(p.p + 48 + 24, &wide, 4);
  int32_t first = 1;
  memcpy(p.p + 48 + 32, &first, 4);
  uint32_t zero = 0;
  CHECK_EQ(api->gles3_batch_begin(dev, NULL), PION_GPU_OK);
#ifdef PION_GPU_TESTING
  gl_counts c = {0};
  pion_gpu_test_gles3_record(&c);
#endif
  CHECK_EQ(api->buffer_update(dev, ib, 6 * step, &zero, step, NULL), PION_GPU_E_UNSUPPORTED);
  CHECK_EQ(api->buffer_update(dev, ib, 0, NULL, 0, NULL), PION_GPU_E_UNSUPPORTED);
  CHECK_EQ(api->buffer_update(dev, ib, 1, &zero, step, NULL), PION_GPU_E_UNSUPPORTED);
  CHECK_EQ(api->render_pass_host(dev, rt, p.p, (int64_t)p.n, NULL, NULL), PION_GPU_E_INVALID_ARGUMENT);
#ifdef PION_GPU_TESTING
  CHECK_EQ(c.calls, 0);
#endif
  first = 0;
  memcpy(p.p + 48 + 32, &first, 4);
  const float blue[4] = {0, 0, 1, 1};
  CHECK_EQ(api->buffer_update(dev, ub, 0, blue, sizeof blue, NULL), PION_GPU_OK);
  CHECK_EQ(api->render_pass_host(dev, rt, p.p, (int64_t)p.n, NULL, NULL), PION_GPU_OK);
#ifdef PION_GPU_TESTING
  pion_gpu_test_gles3_record(NULL);
  CHECK_EQ(queries(c), 0);
  CHECK_EQ(c.writes, 1);
  CHECK_EQ(c.elements, 1);
#endif
  CHECK_EQ(api->gles3_batch_end(dev, NULL), PION_GPU_OK);
  GLint binding = -1;
  H.glGetIntegeri_v(GL_UNIFORM_BUFFER_BINDING, 0, &binding);
  CHECK_EQ(binding, 0);
  H.glGetIntegerv(GL_UNIFORM_BUFFER_BINDING, &binding);
  CHECK_EQ(binding, 0);
  unsigned char px[16 * 16 * 4];
  host_read_rgba8(target, 16, 16, px);
  CHECK(!memcmp(px + (2 * 16 + 2) * 4, (unsigned char[]){0, 0, 255, 255}, 4));
  first = 1;
  memcpy(p.p + 48 + 32, &first, 4);
  CHECK_EQ(api->render_pass_host(dev, rt, p.p, (int64_t)p.n, NULL, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(api->buffer_update(dev, ib, 6 * step, &zero, step, NULL), PION_GPU_OK);
  CHECK_EQ(api->render_pass_host(dev, rt, p.p, (int64_t)p.n, NULL, NULL), PION_GPU_OK);
  api->buffer_destroy(dev, ib);
  free(p.p);
}

int main(int argc, char **argv) {
  int child = jt_child_index(argc, argv);
  setenv("LP_NUM_THREADS", "0", 0);
  if (!load_host_gl()) {
    if (getenv("PION_GPU_REQUIRE_DEVICE")) {
      fprintf(stderr, "gpu host (gles3): PION_GPU_REQUIRE_DEVICE=1 but libEGL/libGLESv2 missing\n");
      return 1;
    }
    printf("gpu host (gles3): skipped (libEGL/libGLESv2 unavailable)\n");
    return 0;
  }

  const char *client_ext = H.eglQueryString(NULL, EGL_EXTENSIONS);
  EGLDisplay dpy = NULL;
  if (has_ext(client_ext, "EGL_MESA_platform_surfaceless")) {
    load_sym(NULL, "eglGetPlatformDisplayEXT", &H.eglGetPlatformDisplayEXT);
    if (H.eglGetPlatformDisplayEXT) {
      dpy = H.eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
      if (dpy && !H.eglInitialize(dpy, NULL, NULL)) {
        dpy = NULL;
      }
    }
  }
  if (!dpy) {
    dpy = H.eglGetDisplay(NULL);
    if (dpy && !H.eglInitialize(dpy, NULL, NULL)) {
      dpy = NULL;
    }
  }
  if (!dpy) {
    if (getenv("PION_GPU_REQUIRE_DEVICE")) {
      fprintf(stderr, "gpu host (gles3): PION_GPU_REQUIRE_DEVICE=1 but no EGL display\n");
      return 1;
    }
    printf("gpu host (gles3): skipped (no EGL display)\n");
    return 0;
  }
  int surfaceless = has_ext(H.eglQueryString(dpy, EGL_EXTENSIONS), "EGL_KHR_surfaceless_context");
  const EGLint cfg_attrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE,
                              surfaceless ? 0 : EGL_PBUFFER_BIT, EGL_NONE};
  EGLConfig cfg = NULL;
  EGLint ncfg = 0;
  if (!H.eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg < 1) {
    if (getenv("PION_GPU_REQUIRE_DEVICE")) {
      fprintf(stderr, "gpu host (gles3): no ES3 EGL config\n");
      return 1;
    }
    printf("gpu host (gles3): skipped (no ES3 EGL config)\n");
    return 0;
  }
  H.eglBindAPI(EGL_OPENGL_ES_API);
  const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
  EGLContext ctx = H.eglCreateContext(dpy, cfg, NULL, ctx_attrs);
  EGLContext ctx2 = H.eglCreateContext(dpy, cfg, NULL, ctx_attrs);
  EGLSurface surf = NULL;
  if (!surfaceless) {
    const EGLint pb[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    surf = H.eglCreatePbufferSurface(dpy, cfg, pb);
  }
  if (!ctx || !ctx2 || !H.eglMakeCurrent(dpy, surf, surf, ctx)) {
    if (getenv("PION_GPU_REQUIRE_DEVICE")) {
      fprintf(stderr, "gpu host (gles3): failed to create/bind ES3 context\n");
      return 1;
    }
    printf("gpu host (gles3): skipped (cannot create ES3 context)\n");
    return 0;
  }

  if (child) {
    test_pipeline_jobs(dpy, cfg, ctx, ctx2, surf, argv[0], child);
  }
  char *err = NULL;
#ifdef PION_GPU_HOST_ONLY
  CHECK_EQ(pion_gpu_device_new(&err), PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
#endif
  const pion_gpu_host_api *api = pion_gpu_host_api_v1();
  CHECK(api != NULL && api->version == PION_GPU_HOST_API_VERSION);
  CHECK(strcmp(pion_gpu_backend_name(), "gles3") == 0);
  CHECK(strcmp(api->backend_name(), "gles3") == 0);

  /* 1. Adopt failures: NULL context, wrong context, wrong display. */
  pion_gpu_host_device hd;
  memset(&hd, 0, sizeof hd);
  hd.struct_size = PION_GPU_HOST_DEVICE_V1_SIZE;
  hd.backend = PION_GPU_HOST_GLES3;
  hd.device = dpy;
  hd.context = NULL;
  CHECK_EQ(pion_gpu_device_adopt(&hd, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);

  hd.context = ctx2;
  CHECK_EQ(pion_gpu_device_adopt(&hd, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);

  hd.device = (void *)(uintptr_t)0xdeadbeefu;
  hd.context = ctx;
  CHECK_EQ(pion_gpu_device_adopt(&hd, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);

  /* Unbound context rejected. */
  H.eglMakeCurrent(dpy, NULL, NULL, NULL);
  hd.device = NULL;
  hd.context = ctx;
  CHECK_EQ(pion_gpu_device_adopt(&hd, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);

  /* Adopt with device == NULL succeeds when ctx is current. */
  CHECK(H.eglMakeCurrent(dpy, surf, surf, ctx));
  hd.device = NULL;
  hd.context = ctx;
  int64_t dev_null_dpy = pion_gpu_device_adopt(&hd, &err);
  CHECK_HANDLE(dev_null_dpy, "adopt with NULL display", &err);
#ifdef PION_GPU_TESTING
  /* A loss reported only after a different error wins, and sticks to this device. */
  CHECK_EQ(api->gles3_batch_begin(dev_null_dpy, NULL), PION_GPU_OK);
  gl_counts loss = {0};
  loss.inject = 0x0505; /* GL_OUT_OF_MEMORY */
  pion_gpu_test_gles3_record(&loss);
  (void)pion_gpu_test_gles3_lose_at(2);
  CHECK_EQ(api->gles3_batch_end(dev_null_dpy, NULL), PION_GPU_E_DEVICE_LOST);
  pion_gpu_test_gles3_record(NULL);
  CHECK_EQ(pion_gpu_test_gles3_lose_at(0), 0);
  CHECK_EQ(api->gles3_batch_begin(dev_null_dpy, NULL), PION_GPU_E_DEVICE_LOST);
#endif
  pion_gpu_device_close(dev_null_dpy);
  CHECK_EQ(api->gles3_batch_begin(dev_null_dpy, NULL), PION_GPU_E_INVALID_HANDLE);
  CHECK_EQ(api->gles3_batch_end(dev_null_dpy, NULL), PION_GPU_E_INVALID_HANDLE);
  CHECK(H.eglGetCurrentContext() == ctx);

  /* Adopt with matching display + context. */
  hd.device = dpy;
  hd.context = ctx;
  int64_t dev = pion_gpu_device_adopt(&hd, &err);
  CHECK_HANDLE(dev, "adopt with matching display", &err);
  pion_gpu_host_caps caps;
  memset(&caps, 0, sizeof caps);
  caps.struct_size = PION_GPU_HOST_CAPS_V1_SIZE;
  CHECK_OK(pion_gpu_device_caps(dev, &caps, &err), "device_caps", &err);
  CHECK(caps.max_texture_dim >= 2048);
  CHECK_EQ(caps.bgra8_targets, 0);

  /* Set up canary GL state before every adopted operation. */
  host_canary canary;
  canary_setup(&canary);
  canary_apply(&canary);

  /* 1b. Invalid texture wraps (zero, > UINT32_MAX, unbound gen'd id, cubemap, BGRA8). */
  pion_gpu_host_texture ht;
  memset(&ht, 0, sizeof ht);
  ht.struct_size = PION_GPU_HOST_TEXTURE_V1_SIZE;
  ht.w = 8;
  ht.h = 8;
  ht.fmt = PION_GPU_FMT_RGBA8_UNORM;
  ht.levels = 1;

  ht.texture = NULL;
  CHECK_EQ(pion_gpu_texture_wrap(dev, &ht, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
#if UINTPTR_MAX > UINT32_MAX
  ht.texture = (void *)((uintptr_t)UINT32_MAX + 1u);
  CHECK_EQ(pion_gpu_texture_wrap(dev, &ht, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  CHECK_EQ(pion_gpu_rt_wrap(dev, &ht, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
#endif
  GLuint uninit_id = 0;
  H.glGenTextures(1, &uninit_id);
  ht.texture = (void *)(uintptr_t)uninit_id;
  CHECK_EQ(pion_gpu_texture_wrap(dev, &ht, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  CHECK_EQ(pion_gpu_rt_wrap(dev, &ht, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  H.glDeleteTextures(1, &uninit_id);

  GLuint cube_id = 0;
  H.glGenTextures(1, &cube_id);
  H.glActiveTexture(GL_TEXTURE0);
  H.glBindTexture(GL_TEXTURE_CUBE_MAP, cube_id);
  H.glTexStorage2D(GL_TEXTURE_CUBE_MAP, 1, GL_RGBA8, 4, 4);
  H.glBindTexture(GL_TEXTURE_CUBE_MAP, 0);
  canary_apply(&canary);
  ht.w = 4;
  ht.h = 4;
  ht.texture = (void *)(uintptr_t)cube_id;
  CHECK_EQ(pion_gpu_texture_wrap(dev, &ht, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  canary_verify(&canary);
  CHECK_EQ(pion_gpu_rt_wrap(dev, &ht, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  canary_verify(&canary);

  /* Buffer / sampler / pipeline / texture_new creation under hostile canary state. */
  const int W = 16, H_SZ = 16;
  const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
  const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
  const float bg[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  int64_t vb_tl = pion_gpu_buffer_new(dev, PION_GPU_BUF_VERTEX, TOP_LEFT_XY, sizeof TOP_LEFT_XY, &err);
  CHECK_HANDLE(vb_tl, "vb_tl", &err);
  canary_verify(&canary);
  int64_t vb_uv = pion_gpu_buffer_new(dev, PION_GPU_BUF_VERTEX, FULL_UV, sizeof FULL_UV, &err);
  CHECK_HANDLE(vb_uv, "vb_uv", &err);
  canary_verify(&canary);
  int64_t ub = pion_gpu_buffer_new(dev, PION_GPU_BUF_UNIFORM, green, sizeof green, &err);
  CHECK_HANDLE(ub, "ub", &err);
  canary_verify(&canary);
  CHECK_OK(pion_gpu_buffer_update(dev, ub, 0, blue, sizeof blue, &err), "buffer_update", &err);
  canary_verify(&canary);
  CHECK_OK(pion_gpu_buffer_update(dev, ub, 0, green, sizeof green, &err), "buffer_update2", &err);
  canary_verify(&canary);

  /* texture_new ignores host PBO and unpack row_length/skip_rows/skip_pixels, rejects mipmaps. */
  unsigned char upload_px[4 * 4 * 4];
  for (int i = 0; i < 4 * 4; i++) {
    upload_px[i * 4 + 0] = 200;
    upload_px[i * 4 + 1] = 100;
    upload_px[i * 4 + 2] = 50;
    upload_px[i * 4 + 3] = 255;
  }
  CHECK_EQ(pion_gpu_texture_new(dev, 4, 4, PION_GPU_FMT_RGBA8_UNORM, 1, upload_px, sizeof upload_px, &err),
           PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  canary_verify(&canary);
  int64_t owned_tex = pion_gpu_texture_new(dev, 4, 4, PION_GPU_FMT_RGBA8_UNORM, 0, upload_px, sizeof upload_px, &err);
  CHECK_HANDLE(owned_tex, "owned_tex", &err);
  canary_verify(&canary);

  int64_t samp_n = pion_gpu_sampler_new(dev, PION_GPU_ADDR_CLAMP, PION_GPU_ADDR_CLAMP,
                                        PION_GPU_FILTER_NEAREST, PION_GPU_FILTER_NEAREST,
                                        PION_GPU_CMP_NONE, &err);
  CHECK_HANDLE(samp_n, "samp_n", &err);
  canary_verify(&canary);
  int64_t samp_l = pion_gpu_sampler_new(dev, PION_GPU_ADDR_CLAMP, PION_GPU_ADDR_CLAMP,
                                        PION_GPU_FILTER_LINEAR, PION_GPU_FILTER_LINEAR,
                                        PION_GPU_CMP_NONE, &err);
  CHECK_HANDLE(samp_l, "samp_l", &err);
  int64_t samp_mip = pion_gpu_sampler_new(dev, PION_GPU_ADDR_CLAMP, PION_GPU_ADDR_CLAMP,
                                          PION_GPU_FILTER_LINEAR, PION_GPU_FILTER_LINEAR_MIPMAP_LINEAR,
                                          PION_GPU_CMP_NONE, &err);
  CHECK_HANDLE(samp_mip, "samp_mip", &err);
  int64_t samp_cmp = pion_gpu_sampler_new(dev, PION_GPU_ADDR_CLAMP, PION_GPU_ADDR_CLAMP,
                                          PION_GPU_FILTER_LINEAR, PION_GPU_FILTER_LINEAR,
                                          PION_GPU_CMP_LESS, &err);
  CHECK_HANDLE(samp_cmp, "samp_cmp", &err);
  canary_verify(&canary);

  int64_t pipe_s1 = make_solid_pipe(dev, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err);
  CHECK_HANDLE(pipe_s1, "pipe_s1", &err);
  canary_verify(&canary);
  int64_t pipe_s4d = make_solid_pipe(dev, PION_GPU_FMT_RGBA8_UNORM, 1, 4, &err);
  CHECK_HANDLE(pipe_s4d, "pipe_s4d", &err);
  int64_t pipe_tex = make_tex_pipe_fs(dev, GLSL_TEX_FS, PION_GPU_FMT_RGBA8_UNORM, 1, &err);
  CHECK_HANDLE(pipe_tex, "pipe_tex", &err);
  int64_t pipe_cmp = make_tex_pipe_fs(dev, GLSL_CMP_FS, PION_GPU_FMT_RGBA8_UNORM, 1, &err);
  CHECK_HANDLE(pipe_cmp, "pipe_cmp", &err);
  canary_verify(&canary);

  /* BGRA8 rejected on both texture_wrap and rt_wrap. */
  unsigned char red_img[16 * 16 * 4];
  for (int i = 0; i < W * H_SZ; i++) {
    red_img[i * 4 + 0] = 255;
    red_img[i * 4 + 1] = 0;
    red_img[i * 4 + 2] = 0;
    red_img[i * 4 + 3] = 255;
  }
  GLuint host_rt1_id = make_gl_tex2d(W, H_SZ, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 1, red_img);
  ht.w = W;
  ht.h = H_SZ;
  ht.levels = 1;
  ht.texture = (void *)(uintptr_t)host_rt1_id;
  ht.fmt = PION_GPU_FMT_BGRA8_UNORM;
  CHECK_EQ(pion_gpu_texture_wrap(dev, &ht, &err), PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  CHECK_EQ(pion_gpu_rt_wrap(dev, &ht, PION_GPU_FMT_NONE, 1, &err), PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  ht.fmt = PION_GPU_FMT_RGBA8_UNORM;

  /* 2a. rt_wrap samples=1 with has_clear_color=0 preserves red background; top-left quad draws green. */
  canary_apply(&canary);
  int64_t rt1 = pion_gpu_rt_wrap(dev, &ht, PION_GPU_FMT_NONE, 1, &err);
  CHECK_HANDLE(rt1, "rt_wrap s1", &err);
  canary_verify(&canary);
  wb ps_noclear = encode_solid_pass(W, H_SZ, 0, NULL, 0, 1.0f, pipe_s1, vb_tl, ub);
  /* Non-NULL host_cmd must fail with PION_GPU_E_INVALID_ARGUMENT and restore state. */
  CHECK_EQ(pion_gpu_render_pass_host(dev, rt1, ps_noclear.p, (int64_t)ps_noclear.n, ctx, &err),
           PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  canary_verify(&canary);

  /* Self-aliasing via two different wrappers over the exact same GLuint must fail. */
  int64_t alias_tex = pion_gpu_texture_wrap(dev, &ht, &err);
  CHECK_HANDLE(alias_tex, "alias_tex", &err);
  wb ps_alias = encode_tex_pass(W, H_SZ, 1, pipe_tex, vb_uv, alias_tex, samp_n);
  CHECK_EQ(pion_gpu_render_pass_host(dev, rt1, ps_alias.p, (int64_t)ps_alias.n, NULL, &err),
           PION_GPU_E_INVALID_ARGUMENT);
  drop_err(&err);
  free(ps_alias.p);
  pion_gpu_texture_destroy(dev, alias_tex);
  canary_verify(&canary);

  CHECK_OK(pion_gpu_render_pass_host(dev, rt1, ps_noclear.p, (int64_t)ps_noclear.n, NULL, &err),
           "pass s1 preserve", &err);
  canary_verify(&canary);
  unsigned char px[16 * 16 * 4];
  host_read_rgba8(host_rt1_id, W, H_SZ, px);
  /* Row 2, col 2 (top-left) is green; row 13, col 13 (bottom-right) preserved red! */
  CHECK(px[(2 * W + 2) * 4 + 0] == 0 && px[(2 * W + 2) * 4 + 1] == 255 &&
        px[(2 * W + 2) * 4 + 2] == 0 && px[(2 * W + 2) * 4 + 3] == 255);
  CHECK(px[(13 * W + 13) * 4 + 0] == 255 && px[(13 * W + 13) * 4 + 1] == 0 &&
        px[(13 * W + 13) * 4 + 2] == 0 && px[(13 * W + 13) * 4 + 3] == 255);
  free(ps_noclear.p);

  /* has_clear_color=1 clears bottom-right to black. */
  canary_apply(&canary);
  wb ps_clear = encode_solid_pass(W, H_SZ, 1, bg, 0, 1.0f, pipe_s1, vb_tl, ub);
  CHECK_OK(pion_gpu_render_pass_host(dev, rt1, ps_clear.p, (int64_t)ps_clear.n, NULL, &err),
           "pass s1 clear", &err);
  canary_verify(&canary);
  host_read_rgba8(host_rt1_id, W, H_SZ, px);
  CHECK(px[(2 * W + 2) * 4 + 1] == 255);
  CHECK(px[(13 * W + 13) * 4 + 0] == 0 && px[(13 * W + 13) * 4 + 1] == 0 &&
        px[(13 * W + 13) * 4 + 2] == 0);
  /* Default and batched submissions, both with a hostile initial state. */
#ifdef PION_GPU_TESTING
  for (int n = 1; n <= 100; n *= 100) {
    test_batch_counts(dev, rt1, host_rt1_id, &canary, pipe_tex, vb_uv, samp_n, 0, n);
    test_batch_counts(dev, rt1, host_rt1_id, &canary, pipe_tex, vb_uv, samp_n, 1, n);
  }
#endif
  for (int wide = 0; wide <= 1; wide++) {
    canary_apply(&canary);
    test_batch_indices(dev, rt1, host_rt1_id, pipe_s1, vb_tl, ub, wide);
  }
  canary_apply(&canary);
  CHECK_EQ(api->gles3_batch_end(dev, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(api->gles3_batch_begin(dev, NULL), PION_GPU_OK);
  CHECK_EQ(api->gles3_batch_begin(dev, NULL), PION_GPU_E_INVALID_ARGUMENT);
  CHECK_EQ(api->buffer_update(dev, ub, 0, green, sizeof green, NULL), PION_GPU_OK);
  {
    pion_gpu_host_texture bad = ht;
    bad.texture = NULL;
    CHECK_EQ(api->texture_wrap(dev, &bad, NULL), PION_GPU_E_INVALID_ARGUMENT);
#if UINTPTR_MAX > UINT32_MAX
    bad.texture = (void *)((uintptr_t)UINT32_MAX + 1u);
    CHECK_EQ(api->texture_wrap(dev, &bad, NULL), PION_GPU_E_INVALID_ARGUMENT);
#endif
    bad = ht;
    bad.levels = 0;
    CHECK_EQ(api->texture_wrap(dev, &bad, NULL), PION_GPU_E_INVALID_ARGUMENT);
    bad = ht;
    bad.fmt = PION_GPU_FMT_BGRA8_UNORM;
    CHECK_EQ(api->texture_wrap(dev, &bad, NULL), PION_GPU_E_UNSUPPORTED);
    CHECK_EQ(api->buffer_update(dev, ub, 1, green, sizeof green, NULL), PION_GPU_E_INVALID_ARGUMENT);
    CHECK_EQ(api->render_pass_host(dev, rt1, ps_clear.p, (int64_t)ps_clear.n, ctx, NULL),
             PION_GPU_E_INVALID_ARGUMENT);
    /* A real driver error between calls must still be there at end, even
     * across a failed pass, destruction, an attempted allocation and a draw. */
    H.glEnable(0xDEADu);
    int64_t alias = api->texture_wrap(dev, &ht, NULL);
    CHECK(alias > 0);
    wb p = encode_tex_pass(W, H_SZ, 1, pipe_tex, vb_uv, alias, samp_n);
    CHECK_EQ(api->render_pass_host(dev, rt1, p.p, (int64_t)p.n, NULL, NULL), PION_GPU_E_INVALID_ARGUMENT);
    free(p.p);
    api->texture_destroy(dev, alias);
    CHECK_EQ(api->rt_wrap(dev, &ht, PION_GPU_FMT_NONE, 1, NULL), PION_GPU_E_UNSUPPORTED);
    CHECK_EQ(api->buffer_new(dev, PION_GPU_BUF_UNIFORM, green, sizeof green, NULL), PION_GPU_E_UNSUPPORTED);
    CHECK_EQ(api->buffer_update(dev, ub, 0, green, sizeof green, NULL), PION_GPU_OK);
    CHECK_EQ(api->render_pass_host(dev, rt1, ps_clear.p, (int64_t)ps_clear.n, NULL, NULL), PION_GPU_OK);
    CHECK(H.eglMakeCurrent(dpy, surf, surf, ctx2));
    CHECK_EQ(api->gles3_batch_end(dev, NULL), PION_GPU_E_DEVICE_LOST);
    CHECK_EQ(api->buffer_update(dev, ub, 0, green, sizeof green, NULL), PION_GPU_E_DEVICE_LOST);
    CHECK_EQ(api->texture_wrap(dev, &ht, NULL), PION_GPU_E_DEVICE_LOST);
    CHECK_EQ(api->render_pass_host(dev, rt1, ps_clear.p, (int64_t)ps_clear.n, NULL, NULL),
             PION_GPU_E_DEVICE_LOST);
    CHECK(H.eglMakeCurrent(dpy, surf, surf, ctx));
    CHECK_EQ(api->gles3_batch_end(dev, &err), PION_GPU_E_IO);
    CHECK(err && strstr(err, "0x0500")); /* GL_INVALID_ENUM */
    drop_err(&err);
    CHECK_EQ(H.glGetError(), GL_NO_ERROR);
    CHECK_EQ(api->gles3_batch_end(dev, NULL), PION_GPU_E_INVALID_ARGUMENT);
  }
#ifdef PION_GPU_TESTING
  {
    CHECK_EQ(api->gles3_batch_begin(dev, NULL), PION_GPU_OK);
    gl_counts c = {0};
    c.inject = 0x0505; /* GL_OUT_OF_MEMORY */
    pion_gpu_test_gles3_record(&c);
    CHECK_EQ(api->buffer_update(dev, ub, 0, green, sizeof green, NULL), PION_GPU_OK);
    CHECK_EQ(c.error, 0);
    CHECK_EQ(api->gles3_batch_end(dev, NULL), PION_GPU_E_OUT_OF_MEMORY);
    pion_gpu_test_gles3_record(NULL);
    CHECK_EQ(c.error, 2);
  }
#endif
  canary_apply(&canary);
  CHECK_OK(pion_gpu_render_pass_host(dev, rt1, ps_clear.p, (int64_t)ps_clear.n, NULL, &err),
           "default pass after a failed batch", &err);
  canary_verify(&canary);
  /* The VAO holds a live buffer whose name is no longer valid for rebinding. */
  {
    canary_apply(&canary);
    GLuint vao, ebo;
    const uint16_t indices[] = {0, 1, 2};
    H.glGenVertexArrays(1, &vao);
    H.glBindVertexArray(vao);
    H.glGenBuffers(1, &ebo);
    H.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
    H.glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof indices, indices, GL_STATIC_DRAW);
    H.glBindVertexArray(0);
    H.glDeleteBuffers(1, &ebo);
    H.glBindVertexArray(vao);
    CHECK_EQ(H.glGetError(), GL_NO_ERROR);
    CHECK_OK(pion_gpu_render_pass_host(dev, rt1, ps_clear.p, (int64_t)ps_clear.n, NULL, &err),
             "VAO-retained index buffer", &err);
    GLint size = 0;
    H.glGetBufferParameteriv(GL_ELEMENT_ARRAY_BUFFER, GL_BUFFER_SIZE, &size);
    CHECK_EQ(size, (GLint)sizeof indices);
    H.glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, NULL);
    CHECK_EQ(H.glGetError(), GL_NO_ERROR);
    H.glBindVertexArray(canary.vao);
    H.glDeleteVertexArrays(1, &vao);
    canary_verify(&canary);
  }
  if (canary.es_minor >= 2 || host_ext_supported("GL_KHR_blend_equation_advanced")) {
    H.glBlendEquation(GL_MULTIPLY_KHR);
    CHECK_EQ(H.glGetError(), GL_NO_ERROR);
    CHECK_OK(pion_gpu_render_pass_host(dev, rt1, ps_clear.p, (int64_t)ps_clear.n, NULL, &err),
             "advanced blend restoration", &err);
    GLint rgb = 0, alpha = 0;
    H.glGetIntegerv(GL_BLEND_EQUATION_RGB, &rgb);
    H.glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &alpha);
    CHECK_EQ(rgb, GL_MULTIPLY_KHR);
    CHECK_EQ(alpha, GL_MULTIPLY_KHR);
    CHECK_EQ(H.glGetError(), GL_NO_ERROR);
    H.glBlendEquation(GL_FUNC_ADD);
  }
  free(ps_clear.p);

  /* Interpret the same six vertices as three line segments on a black target. */
  if (canary.line_width > 1.0f) {
    int64_t lines = make_solid_topology(dev, PION_GPU_FMT_RGBA8_UNORM, 0, 1, PION_GPU_TOPO_LINES, &err);
    CHECK_HANDLE(lines, "lines", &err);
    wb pass = encode_solid_pass(W, H_SZ, 1, bg, 0, 1.0f, lines, vb_tl, ub);
    int colored[2] = {0};
    for (int i = 0; i < 2; i++) {
      host_canary state = canary;
      if (i == 0) state.line_width = 1.0f;
      canary_apply(&state);
      CHECK_OK(pion_gpu_render_pass_host(dev, rt1, pass.p, (int64_t)pass.n, NULL, &err),
               "line width isolation", &err);
      canary_verify(&state);
      host_read_rgba8(host_rt1_id, W, H_SZ, px);
      for (int j = 0; j < W * H_SZ; j++) {
        if (px[j * 4 + 1] == 255) colored[i]++;
      }
    }
    printf("host line widths 1 and %g: %d and %d green pixels\n",
           canary.line_width, colored[0], colored[1]);
    CHECK(colored[0] > 0 && colored[0] < W * H_SZ);
    CHECK_EQ(colored[0], colored[1]);
    free(pass.p);
    pion_gpu_pipeline_destroy(dev, lines);
  } else {
    puts("SKIP wide line comparison: GL_ALIASED_LINE_WIDTH_RANGE ends at 1");
  }

  /* rt_wrap samples=1 WITH depth must NOT clear the borrowed color texture during rt_wrap
   * or during a pass with has_clear_color=0, has_clear_depth=1. */
  {
    GLuint host_s1d_id = make_gl_tex2d(W, H_SZ, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 1, red_img);
    pion_gpu_host_texture hd1 = ht;
    hd1.texture = (void *)(uintptr_t)host_s1d_id;
    int64_t pipe_s1d = make_solid_pipe(dev, PION_GPU_FMT_RGBA8_UNORM, 1, 1, &err);
    CHECK_HANDLE(pipe_s1d, "pipe_s1d", &err);
    canary_apply(&canary);
    int64_t rt1d = pion_gpu_rt_wrap(dev, &hd1, PION_GPU_FMT_DEPTH24_STENCIL8, 1, &err);
    CHECK_HANDLE(rt1d, "rt_wrap s1 depth", &err);
    canary_verify(&canary);
    /* Verify rt_wrap itself did not touch borrowed red pixels. */
    host_read_rgba8(host_s1d_id, W, H_SZ, px);
    CHECK(px[(13 * W + 13) * 4 + 0] == 255 && px[(13 * W + 13) * 4 + 1] == 0);
    canary_apply(&canary);
    wb ps_d = encode_solid_pass(W, H_SZ, 0, NULL, 1, 1.0f, pipe_s1d, vb_tl, ub);
    CHECK_OK(pion_gpu_render_pass_host(dev, rt1d, ps_d.p, (int64_t)ps_d.n, NULL, &err),
             "pass s1 depth preserve color", &err);
    canary_verify(&canary);
    free(ps_d.p);
    host_read_rgba8(host_s1d_id, W, H_SZ, px);
    CHECK(px[(2 * W + 2) * 4 + 1] == 255 && px[(2 * W + 2) * 4 + 0] == 0);
    CHECK(px[(13 * W + 13) * 4 + 0] == 255 && px[(13 * W + 13) * 4 + 1] == 0);
    pion_gpu_pipeline_destroy(dev, pipe_s1d);
    pion_gpu_rt_destroy(dev, rt1d);
    CHECK_EQ(H.glIsTexture(host_s1d_id), GL_TRUE);
    H.glDeleteTextures(1, &host_s1d_id);
  }

  /* Failed shader compile preserves host GL state. */
  canary_apply(&canary);
  CHECK(make_tex_pipe_fs(dev, "#version 300 es\nthis is invalid glsl\n",
                         PION_GPU_FMT_RGBA8_UNORM, 1, &err) == PION_GPU_E_SHADER_COMPILE);
  drop_err(&err);
  canary_verify(&canary);

  /* Verify owned_tex uploaded cleanly despite hostile PBO + unpack params. */
  canary_apply(&canary);
  wb ps_owned = encode_tex_pass(W, H_SZ, 1, pipe_tex, vb_uv, owned_tex, samp_n);
  CHECK_OK(pion_gpu_render_pass_host(dev, rt1, ps_owned.p, (int64_t)ps_owned.n, NULL, &err),
           "sample owned_tex", &err);
  canary_verify(&canary);
  host_read_rgba8(host_rt1_id, W, H_SZ, px);
  CHECK(px[(8 * W + 8) * 4 + 0] == 200 && px[(8 * W + 8) * 4 + 1] == 100 &&
        px[(8 * W + 8) * 4 + 2] == 50 && px[(8 * W + 8) * 4 + 3] == 255);
  free(ps_owned.p);

  /* 2b. Unsupported calls on adopted device. */
  CHECK_EQ(pion_gpu_texture_generate_mipmaps(dev, owned_tex, &err), PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  CHECK_EQ(pion_gpu_read_rgba8(dev, rt1, px, sizeof px, &err), PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  CHECK_EQ(pion_gpu_read_rgba16f(dev, rt1, px, sizeof px, &err), PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  wb ps_empty = encode_solid_pass(W, H_SZ, 1, bg, 0, 1.0f, 0, 0, 0);
  CHECK_EQ(pion_gpu_render_pass(dev, rt1, ps_empty.p, (int64_t)ps_empty.n, &err),
           PION_GPU_E_UNSUPPORTED);
  drop_err(&err);
  free(ps_empty.p);

  /* 2c. rt_wrap samples=4 with depth resolve + sampling both color and depth textures. */
  if (caps.msaa_4x && caps.depth_resolve_4x) {
    GLuint host_msaa_id = make_gl_tex2d(W, H_SZ, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 1, red_img);
    ht.texture = (void *)(uintptr_t)host_msaa_id;
    canary_apply(&canary);
    int64_t rt4 = pion_gpu_rt_wrap(dev, &ht, PION_GPU_FMT_DEPTH24_STENCIL8, 4, &err);
    CHECK_HANDLE(rt4, "rt_wrap s4 depth", &err);
    canary_verify(&canary);
    /* Wrapped 4x RT without clear_color or clear_depth must fail without altering host state. */
    wb ps_bad = encode_solid_pass(W, H_SZ, 0, NULL, 1, 1.0f, pipe_s4d, vb_tl, ub);
    CHECK_EQ(pion_gpu_render_pass_host(dev, rt4, ps_bad.p, (int64_t)ps_bad.n, NULL, &err),
             PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    free(ps_bad.p);
    canary_verify(&canary);

    /* A zero sample mask would suppress the green quad checked after resolve below. */
    if (canary.es_minor >= 1) {
      CHECK(H.glSampleMaski != NULL);
      H.glEnable(GL_SAMPLE_MASK);
      H.glSampleMaski(0, 0);
      CHECK_EQ(H.glGetError(), GL_NO_ERROR);
    }
    wb ps4 = encode_solid_pass(W, H_SZ, 1, bg, 1, 1.0f, pipe_s4d, vb_tl, ub);
    CHECK_OK(pion_gpu_render_pass_host(dev, rt4, ps4.p, (int64_t)ps4.n, NULL, &err),
             "pass s4 depth", &err);
    canary_verify(&canary);
    if (canary.es_minor >= 1) {
      CHECK_EQ(H.glIsEnabled(GL_SAMPLE_MASK), GL_TRUE);
      GLint mask = -1;
      H.glGetIntegeri_v(0x8E52 /* GL_SAMPLE_MASK_VALUE */, 0, &mask);
      CHECK_EQ(mask, 0);
      H.glDisable(GL_SAMPLE_MASK);
      CHECK_EQ(H.glGetError(), GL_NO_ERROR);
    }
    int64_t ctex4 = pion_gpu_rt_texture(dev, rt4, &err);
    int64_t dtex4 = pion_gpu_rt_depth_texture(dev, rt4, &err);
    CHECK_HANDLE(ctex4, "rt_texture s4", &err);
    CHECK_HANDLE(dtex4, "rt_depth_texture s4", &err);

    /* Wrong-context destruction must leave both view handles usable below. */
    CHECK(H.eglMakeCurrent(dpy, surf, surf, ctx2));
    pion_gpu_texture_destroy(dev, ctex4);
    pion_gpu_texture_destroy(dev, dtex4);
    CHECK(H.eglMakeCurrent(dpy, surf, surf, ctx));

    /* Sample resolved color texture into rt1. */
    canary_apply(&canary);
    wb ps_sc = encode_tex_pass(W, H_SZ, 1, pipe_tex, vb_uv, ctex4, samp_n);
    CHECK_OK(pion_gpu_render_pass_host(dev, rt1, ps_sc.p, (int64_t)ps_sc.n, NULL, &err),
             "sample s4 color", &err);
    canary_verify(&canary);
    host_read_rgba8(host_rt1_id, W, H_SZ, px);
    CHECK(px[(2 * W + 2) * 4 + 1] == 255 && px[(2 * W + 2) * 4 + 0] == 0);
    CHECK(px[(13 * W + 13) * 4 + 0] == 0 && px[(13 * W + 13) * 4 + 1] == 0);
    /* Two passes without a host reset: scissor the MSAA draw, resolve the
     * entire target, then sample it in an unscissored pass into another FBO. */
    canary_apply(&canary);
    int32_t clip[] = {1, 0, 0, 4, 4};
    memcpy(ps4.p + ps4.n - sizeof clip, clip, sizeof clip);
    CHECK_EQ(api->gles3_batch_begin(dev, NULL), PION_GPU_OK);
    CHECK_EQ(api->render_pass_host(dev, rt4, ps4.p, (int64_t)ps4.n, NULL, NULL), PION_GPU_OK);
    CHECK_EQ(api->render_pass_host(dev, rt1, ps_sc.p, (int64_t)ps_sc.n, NULL, NULL), PION_GPU_OK);
    CHECK_EQ(api->gles3_batch_end(dev, NULL), PION_GPU_OK);
    GLint binding = -1;
    H.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &binding);
    CHECK_EQ(binding, 0);
    H.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &binding);
    CHECK_EQ(binding, 0);
    H.glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &binding);
    CHECK_EQ(binding, 0);
    CHECK_EQ(H.glIsEnabled(GL_SCISSOR_TEST), GL_FALSE);
    CHECK_EQ(H.glIsEnabled(GL_BLEND), GL_FALSE);
    host_read_rgba8(host_rt1_id, W, H_SZ, px);
    CHECK_EQ(px[(2 * W + 2) * 4 + 1], 255);
    CHECK_EQ(px[(6 * W + 6) * 4 + 1], 0);
    memset(ps4.p + ps4.n - sizeof clip, 0, sizeof clip);
    canary_apply(&canary);
    CHECK_EQ(api->render_pass_host(dev, rt4, ps4.p, (int64_t)ps4.n, NULL, NULL), PION_GPU_OK);
    canary_verify(&canary);
    free(ps4.p);
    free(ps_sc.p);

    /* Sample resolved depth texture (raw nearest): top-left z=0 -> depth 0.5 (~128), rest = 1.0 (255). */
    canary_apply(&canary);
    wb ps_sd = encode_tex_pass(W, H_SZ, 1, pipe_tex, vb_uv, dtex4, samp_n);
    CHECK_OK(pion_gpu_render_pass_host(dev, rt1, ps_sd.p, (int64_t)ps_sd.n, NULL, &err),
             "sample s4 depth", &err);
    canary_verify(&canary);
    host_read_rgba8(host_rt1_id, W, H_SZ, px);
    CHECK(near_u8(px[(2 * W + 2) * 4 + 0], 128, 2));
    CHECK_EQ(px[(13 * W + 13) * 4 + 0], 255);
    free(ps_sd.p);

    /* Also sample resolved depth with compare sampler (ref=0.6 LESS depth: 0.5->0, 1.0->1). */
    canary_apply(&canary);
    wb ps_cmp = encode_tex_pass(W, H_SZ, 1, pipe_cmp, vb_uv, dtex4, samp_cmp);
    CHECK_OK(pion_gpu_render_pass_host(dev, rt1, ps_cmp.p, (int64_t)ps_cmp.n, NULL, &err),
             "sample s4 depth cmp", &err);
    canary_verify(&canary);
    host_read_rgba8(host_rt1_id, W, H_SZ, px);
    CHECK_EQ(px[(2 * W + 2) * 4 + 0], 0);
    CHECK_EQ(px[(13 * W + 13) * 4 + 0], 255);
    free(ps_cmp.p);
    pion_gpu_texture_destroy(dev, ctex4);
    pion_gpu_texture_destroy(dev, dtex4);
    int64_t new_color = pion_gpu_rt_texture(dev, rt4, &err);
    int64_t new_depth = pion_gpu_rt_depth_texture(dev, rt4, &err);
    CHECK_HANDLE(new_color, "recreate color view", &err);
    CHECK_HANDLE(new_depth, "recreate depth view", &err);
    CHECK(new_color != ctex4 && new_depth != dtex4);

    /* Also check 4x MSAA with DEPTH32_FLOAT. */
    {
      GLuint host_d32_id = make_gl_tex2d(W, H_SZ, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 1, red_img);
      pion_gpu_host_texture hd32 = ht;
      hd32.texture = (void *)(uintptr_t)host_d32_id;
      canary_apply(&canary);
      int64_t rt4_d32 = pion_gpu_rt_wrap(dev, &hd32, PION_GPU_FMT_DEPTH32_FLOAT, 4, &err);
      CHECK_HANDLE(rt4_d32, "rt_wrap s4 depth32f", &err);
      canary_verify(&canary);
      wb ps_d32 = encode_solid_pass(W, H_SZ, 1, bg, 1, 1.0f, pipe_s4d, vb_tl, ub);
      CHECK_OK(pion_gpu_render_pass_host(dev, rt4_d32, ps_d32.p, (int64_t)ps_d32.n, NULL, &err),
               "pass s4 depth32f", &err);
      canary_verify(&canary);
      free(ps_d32.p);
      int64_t dtex4_d32 = pion_gpu_rt_depth_texture(dev, rt4_d32, &err);
      CHECK_HANDLE(dtex4_d32, "rt_depth_texture s4 d32f", &err);
      canary_apply(&canary);
      wb ps_sd32 = encode_tex_pass(W, H_SZ, 1, pipe_tex, vb_uv, dtex4_d32, samp_n);
      CHECK_OK(pion_gpu_render_pass_host(dev, rt1, ps_sd32.p, (int64_t)ps_sd32.n, NULL, &err),
               "sample s4 depth32f", &err);
      canary_verify(&canary);
      free(ps_sd32.p);
      host_read_rgba8(host_rt1_id, W, H_SZ, px);
      CHECK(near_u8(px[(2 * W + 2) * 4 + 0], 128, 2));
      CHECK_EQ(px[(13 * W + 13) * 4 + 0], 255);
      pion_gpu_rt_destroy(dev, rt4_d32);
      CHECK_EQ(H.glIsTexture(host_d32_id), GL_TRUE);
      H.glDeleteTextures(1, &host_d32_id);
    }

    pion_gpu_rt_destroy(dev, rt4);
    CHECK_EQ(H.glIsTexture(host_msaa_id), GL_TRUE);
    H.glDeleteTextures(1, &host_msaa_id);
  }

  /* 3. texture_wrap mipmapped formats + RGBA32_FLOAT rules. */
  {
    unsigned char rgba8[4 * 4 * 4];
    for (int i = 0; i < 16; i++) {
      rgba8[i * 4 + 0] = 128;
      rgba8[i * 4 + 1] = 64;
      rgba8[i * 4 + 2] = 192;
      rgba8[i * 4 + 3] = 255;
    }
    GLuint id_rgba8 = make_gl_tex2d(4, 4, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 3, rgba8);
    GLuint id_srgb = make_gl_tex2d(4, 4, GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE, 3, rgba8);
    uint16_t rg16f[4 * 4 * 2];
    uint16_t rgba16f[4 * 4 * 4];
    float rgba32f[4 * 4 * 4];
    for (int i = 0; i < 16; i++) {
      rg16f[i * 2 + 0] = f32_to_f16(0.5f);
      rg16f[i * 2 + 1] = f32_to_f16(0.25f);
      rgba16f[i * 4 + 0] = f32_to_f16(0.5f);
      rgba16f[i * 4 + 1] = f32_to_f16(0.75f);
      rgba16f[i * 4 + 2] = f32_to_f16(0.25f);
      rgba16f[i * 4 + 3] = f32_to_f16(1.0f);
      rgba32f[i * 4 + 0] = 0.25f;
      rgba32f[i * 4 + 1] = 0.5f;
      rgba32f[i * 4 + 2] = 0.75f;
      rgba32f[i * 4 + 3] = 1.0f;
    }
    GLuint id_rg16f = make_gl_tex2d(4, 4, GL_RG16F, GL_RG, GL_HALF_FLOAT, 3, rg16f);
    GLuint id_rgba16f = make_gl_tex2d(4, 4, GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, 3, rgba16f);
    GLuint id_rgba32f = make_gl_tex2d(4, 4, GL_RGBA32F, GL_RGBA, GL_FLOAT, 1, rgba32f);
    CHECK_EQ(H.glGetError(), GL_NO_ERROR);

    const struct {
      GLuint id;
      int fmt;
      int levels;
      int er, eg, eb;
      const char *name;
    } cases[] = {
        {id_rgba8, PION_GPU_FMT_RGBA8_UNORM, 3, 128, 64, 192, "wrap rgba8 mip"},
        {id_srgb, PION_GPU_FMT_RGBA8_UNORM_SRGB, 3, 55, 13, 134, "wrap srgb mip"},
        {id_rg16f, PION_GPU_FMT_RG16_FLOAT, 3, 128, 64, 0, "wrap rg16f mip"},
        {id_rgba16f, PION_GPU_FMT_RGBA16_FLOAT, 3, 128, 191, 64, "wrap rgba16f mip"},
    };
    for (int i = 0; i < 4; i++) {
      pion_gpu_host_texture wt;
      memset(&wt, 0, sizeof wt);
      wt.struct_size = PION_GPU_HOST_TEXTURE_V1_SIZE;
      wt.texture = (void *)(uintptr_t)cases[i].id;
      wt.w = 4;
      wt.h = 4;
      wt.fmt = cases[i].fmt;
      wt.levels = cases[i].levels;
      canary_apply(&canary);
      int64_t tw = pion_gpu_texture_wrap(dev, &wt, &err);
      CHECK_HANDLE(tw, cases[i].name, &err);
      canary_verify(&canary);
      wb p = encode_tex_pass(W, H_SZ, 1, pipe_tex, vb_uv, tw, samp_mip);
      CHECK_OK(pion_gpu_render_pass_host(dev, rt1, p.p, (int64_t)p.n, NULL, &err),
               cases[i].name, &err);
      canary_verify(&canary);
      free(p.p);
      host_read_rgba8(host_rt1_id, W, H_SZ, px);
      CHECK(near_u8(px[(8 * W + 8) * 4 + 0], cases[i].er, 3) &&
            near_u8(px[(8 * W + 8) * 4 + 1], cases[i].eg, 3) &&
            near_u8(px[(8 * W + 8) * 4 + 2], cases[i].eb, 3));
      pion_gpu_texture_destroy(dev, tw);
      CHECK_EQ(H.glIsTexture(cases[i].id), GL_TRUE);
    }

    /* RGBA32_FLOAT: mipmaps rejected, linear/compare rejected, nearest accepted. */
    pion_gpu_host_texture f32t;
    memset(&f32t, 0, sizeof f32t);
    f32t.struct_size = PION_GPU_HOST_TEXTURE_V1_SIZE;
    f32t.texture = (void *)(uintptr_t)id_rgba32f;
    f32t.w = 4;
    f32t.h = 4;
    f32t.fmt = PION_GPU_FMT_RGBA32_FLOAT;
    f32t.levels = 2;
    CHECK_EQ(pion_gpu_texture_wrap(dev, &f32t, &err), PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    f32t.levels = 1;
    canary_apply(&canary);
    int64_t t32 = pion_gpu_texture_wrap(dev, &f32t, &err);
    CHECK_HANDLE(t32, "wrap rgba32f", &err);
    canary_verify(&canary);
    wb p_lin = encode_tex_pass(W, H_SZ, 1, pipe_tex, vb_uv, t32, samp_l);
    CHECK_EQ(pion_gpu_render_pass_host(dev, rt1, p_lin.p, (int64_t)p_lin.n, NULL, &err),
             PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    free(p_lin.p);
    wb p_cmp = encode_tex_pass(W, H_SZ, 1, pipe_cmp, vb_uv, t32, samp_cmp);
    CHECK_EQ(pion_gpu_render_pass_host(dev, rt1, p_cmp.p, (int64_t)p_cmp.n, NULL, &err),
             PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    free(p_cmp.p);
    canary_verify(&canary);
    wb p_near = encode_tex_pass(W, H_SZ, 1, pipe_tex, vb_uv, t32, samp_n);
    CHECK_OK(pion_gpu_render_pass_host(dev, rt1, p_near.p, (int64_t)p_near.n, NULL, &err),
             "sample rgba32f nearest", &err);
    canary_verify(&canary);
    free(p_near.p);
    host_read_rgba8(host_rt1_id, W, H_SZ, px);
    CHECK(near_u8(px[(8 * W + 8) * 4 + 0], 64, 2) &&
          near_u8(px[(8 * W + 8) * 4 + 1], 128, 2) &&
          near_u8(px[(8 * W + 8) * 4 + 2], 191, 2));
    pion_gpu_texture_destroy(dev, t32);
    CHECK_EQ(H.glIsTexture(id_rgba32f), GL_TRUE);

    H.glDeleteTextures(1, &id_rgba8);
    H.glDeleteTextures(1, &id_srgb);
    H.glDeleteTextures(1, &id_rg16f);
    H.glDeleteTextures(1, &id_rgba16f);
    H.glDeleteTextures(1, &id_rgba32f);
  }

#ifndef PION_GPU_HOST_ONLY
  /* 3b. Concurrent self-created device_new alongside active adopted device calls (TSan). */
  {
    canary_apply(&canary);
    self_worker_arg w;
    atomic_init(&w.done, 0);
    atomic_init(&w.failed, 0);
    pthread_t th;
    CHECK_EQ(pthread_create(&th, NULL, self_device_worker, &w), 0);
    wb p_conc = encode_solid_pass(W, H_SZ, 1, bg, 0, 1.0f, pipe_s1, vb_tl, ub);
    int iters = 0;
    while (!atomic_load(&w.done) || iters < 8) {
      CHECK_OK(pion_gpu_buffer_update(dev, ub, 0, (iters & 1) ? blue : green, sizeof green, &err),
               "concurrent host buffer_update", &err);
      CHECK_OK(pion_gpu_render_pass_host(dev, rt1, p_conc.p, (int64_t)p_conc.n, NULL, &err),
               "concurrent host render_pass", &err);
      iters++;
    }
    CHECK_EQ(pthread_join(th, NULL), 0);
    CHECK_EQ(atomic_load(&w.failed), 0);
    free(p_conc.p);
    CHECK_OK(pion_gpu_buffer_update(dev, ub, 0, green, sizeof green, &err),
             "restore ub after concurrent test", &err);
    canary_verify(&canary);
  }
#endif

  /* 3c. Pending-deletion current program and active unpaused transform feedback fail closed. */
  {
    GLuint del_prog = make_dummy_prog(NULL);
    H.glUseProgram(del_prog);
    H.glDeleteProgram(del_prog);
    GLint cur = 0, del_st = 0;
    H.glGetIntegerv(GL_CURRENT_PROGRAM, &cur);
    H.glGetProgramiv(del_prog, GL_DELETE_STATUS, &del_st);
    CHECK_EQ(cur, (GLint)del_prog);
    CHECK_EQ(del_st, GL_TRUE);
    CHECK_EQ(api->gles3_batch_begin(dev, NULL), PION_GPU_E_INVALID_ARGUMENT);
    CHECK_EQ(make_solid_pipe(dev, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err),
             PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    wb p_del = encode_solid_pass(W, H_SZ, 1, bg, 0, 1.0f, pipe_s1, vb_tl, ub);
    CHECK_EQ(pion_gpu_render_pass_host(dev, rt1, p_del.p, (int64_t)p_del.n, NULL, &err),
             PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    H.glGetIntegerv(GL_CURRENT_PROGRAM, &cur);
    H.glGetProgramiv(del_prog, GL_DELETE_STATUS, &del_st);
    CHECK_EQ(cur, (GLint)del_prog);
    CHECK_EQ(del_st, GL_TRUE);
    CHECK_EQ(H.glGetError(), GL_NO_ERROR);
    H.glUseProgram(0);
    /* A failed relink leaves the previous executable current until switched away. */
    GLuint vertex = 0;
    GLuint broken = make_dummy_prog(&vertex);
    H.glUseProgram(broken);
    const char *bad_vs = "#version 300 es\n#error intentional relink failure\n";
    H.glShaderSource(vertex, 1, &bad_vs, NULL);
    H.glCompileShader(vertex);
    H.glLinkProgram(broken);
    GLint linked = GL_TRUE;
    H.glGetProgramiv(broken, GL_LINK_STATUS, &linked);
    CHECK_EQ(linked, GL_FALSE);
    H.glGetIntegerv(GL_CURRENT_PROGRAM, &cur);
    CHECK_EQ(cur, (GLint)broken);
    CHECK_EQ(H.glGetError(), GL_NO_ERROR);
    CHECK_EQ(pion_gpu_render_pass_host(dev, rt1, p_del.p, (int64_t)p_del.n, NULL, &err),
             PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    CHECK_EQ(H.glGetError(), GL_NO_ERROR);
    CHECK_EQ(make_solid_pipe(dev, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err),
             PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    H.glGetIntegerv(GL_CURRENT_PROGRAM, &cur);
    CHECK_EQ(cur, (GLint)broken);
    CHECK_EQ(H.glGetError(), GL_NO_ERROR);
    H.glUseProgram(0);
    H.glDeleteShader(vertex);
    H.glDeleteProgram(broken);
    free(p_del.p);

    GLuint tf_prog = make_tf_prog();
    GLuint tf_buf = 0;
    unsigned char tf_zeros[64] = {0};
    H.glGenBuffers(1, &tf_buf);
    H.glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, tf_buf);
    H.glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, sizeof tf_zeros, tf_zeros, GL_DYNAMIC_DRAW);
    H.glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, tf_buf);
    H.glUseProgram(tf_prog);
    H.glBeginTransformFeedback(GL_TRIANGLES);
    CHECK_EQ(H.glGetError(), GL_NO_ERROR);
    pion_gpu_host_texture tf_target = ht;
    tf_target.texture = (void *)(uintptr_t)host_rt1_id;
    int64_t tf_rt = pion_gpu_rt_wrap(dev, &tf_target, PION_GPU_FMT_DEPTH24_STENCIL8, 1, &err);
    CHECK_HANDLE(tf_rt, "rt_wrap during transform feedback", &err);
    CHECK_EQ(H.glGetError(), GL_NO_ERROR);
    tf_target.texture = (void *)(uintptr_t)cube_id;
    CHECK_EQ(pion_gpu_rt_wrap(dev, &tf_target, PION_GPU_FMT_NONE, 1, &err),
             PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    CHECK_EQ(H.glGetError(), GL_NO_ERROR);
    H.glGetIntegerv(GL_CURRENT_PROGRAM, &cur);
    CHECK_EQ(cur, (GLint)tf_prog);
    GLint tf_active = 0, tf_paused = 0;
    H.glGetIntegerv(GL_TRANSFORM_FEEDBACK_ACTIVE, &tf_active);
    H.glGetIntegerv(GL_TRANSFORM_FEEDBACK_PAUSED, &tf_paused);
    CHECK(tf_active == 1 && tf_paused == 0);
    CHECK_EQ(api->gles3_batch_begin(dev, NULL), PION_GPU_E_INVALID_ARGUMENT);
    CHECK_EQ(make_solid_pipe(dev, PION_GPU_FMT_RGBA8_UNORM, 0, 1, &err),
             PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    wb p_tf = encode_solid_pass(W, H_SZ, 1, bg, 0, 1.0f, pipe_s1, vb_tl, ub);
    CHECK_EQ(pion_gpu_render_pass_host(dev, rt1, p_tf.p, (int64_t)p_tf.n, NULL, &err),
             PION_GPU_E_INVALID_ARGUMENT);
    drop_err(&err);
    H.glGetIntegerv(GL_TRANSFORM_FEEDBACK_ACTIVE, &tf_active);
    H.glGetIntegerv(GL_TRANSFORM_FEEDBACK_PAUSED, &tf_paused);
    H.glGetIntegerv(GL_CURRENT_PROGRAM, &cur);
    CHECK(tf_active == 1 && tf_paused == 0 && cur == (GLint)tf_prog);
    CHECK_EQ(H.glGetError(), GL_NO_ERROR);
    H.glPauseTransformFeedback();
    H.glGetIntegerv(GL_TRANSFORM_FEEDBACK_PAUSED, &tf_paused);
    CHECK_EQ(tf_paused, 1);
    CHECK_OK(pion_gpu_render_pass_host(dev, rt1, p_tf.p, (int64_t)p_tf.n, NULL, &err),
             "pass while TF paused", &err);
    H.glGetIntegerv(GL_TRANSFORM_FEEDBACK_ACTIVE, &tf_active);
    H.glGetIntegerv(GL_TRANSFORM_FEEDBACK_PAUSED, &tf_paused);
    H.glGetIntegerv(GL_CURRENT_PROGRAM, &cur);
    CHECK(tf_active == 1 && tf_paused == 1 && cur == (GLint)tf_prog);
    CHECK_EQ(H.glGetError(), GL_NO_ERROR);
    H.glResumeTransformFeedback();
    H.glEndTransformFeedback();
    pion_gpu_rt_destroy(dev, tf_rt);
    H.glDeleteTextures(1, &cube_id);
    H.glUseProgram(0);
    H.glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, 0);
    H.glDeleteBuffers(1, &tf_buf);
    H.glDeleteProgram(tf_prog);
    free(p_tf.p);
    host_read_rgba8(host_rt1_id, W, H_SZ, px);
    CHECK(px[(2 * W + 2) * 4 + 0] == 0 && px[(2 * W + 2) * 4 + 1] == 255 &&
          px[(2 * W + 2) * 4 + 2] == 0 && px[(2 * W + 2) * 4 + 3] == 255);
    CHECK(px[(13 * W + 13) * 4 + 0] == 0 && px[(13 * W + 13) * 4 + 1] == 0 &&
          px[(13 * W + 13) * 4 + 2] == 0 && px[(13 * W + 13) * 4 + 3] == 255);
    canary_apply(&canary);
  }

  /* 4. Switching away from host context makes calls fail closed (PION_GPU_E_DEVICE_LOST), and
   * wrong-context *_destroy retains handles so retrying on the right context frees GL objects. */
  {
    unsigned char before_buf[MAX_ID_PROBE];
    unsigned char before_fbo[MAX_ID_PROBE];
    GLuint rt_fbos[4] = {0};
    probe_buffers(before_buf);
    int64_t retry_buf = pion_gpu_buffer_new(dev, PION_GPU_BUF_UNIFORM, green, sizeof green, &err);
    CHECK_HANDLE(retry_buf, "retry_buf", &err);
    GLuint retry_buf_id = find_new_buffer(before_buf);
    CHECK(retry_buf_id != 0);

    GLuint retry_host_tex = make_gl_tex2d(W, H_SZ, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 1, red_img);
    pion_gpu_host_texture rht = ht;
    rht.texture = (void *)(uintptr_t)retry_host_tex;
    probe_fbos(before_fbo);
    int64_t retry_rt = pion_gpu_rt_wrap(dev, &rht, PION_GPU_FMT_DEPTH24_STENCIL8,
                                        caps.msaa_4x ? 4 : 1, &err);
    CHECK_HANDLE(retry_rt, "retry_rt", &err);
    int n_rt_fbos = find_new_fbos(before_fbo, rt_fbos, 4);
    CHECK_EQ(n_rt_fbos, caps.msaa_4x ? 2 : 1);

    CHECK(H.eglMakeCurrent(dpy, surf, surf, ctx2));
    CHECK_EQ(pion_gpu_buffer_update(dev, ub, 0, blue, sizeof blue, &err), PION_GPU_E_DEVICE_LOST);
    drop_err(&err);
    pion_gpu_buffer_destroy(dev, retry_buf);
    pion_gpu_rt_destroy(dev, retry_rt);
    CHECK(H.eglMakeCurrent(dpy, surf, surf, ctx));

    /* Handles and underlying GL objects remain live after wrong-context destroy. */
    CHECK_EQ(H.glIsBuffer(retry_buf_id), GL_TRUE);
    for (int i = 0; i < n_rt_fbos; i++) {
      CHECK_EQ(H.glIsFramebuffer(rt_fbos[i]), GL_TRUE);
    }
    CHECK_OK(pion_gpu_buffer_update(dev, retry_buf, 0, blue, sizeof blue, &err),
             "retry_buf still live", &err);
    wb p_retry = encode_solid_pass(W, H_SZ, 1, bg, 1, 1.0f,
                                   caps.msaa_4x ? pipe_s4d : pipe_s1, vb_tl, retry_buf);
    if (caps.msaa_4x) {
      CHECK_OK(pion_gpu_render_pass_host(dev, retry_rt, p_retry.p, (int64_t)p_retry.n, NULL, &err),
               "retry_rt still live", &err);
    }
    free(p_retry.p);

    /* Retrying destroy on the adopted context deletes owned GL objects and keeps host texture. */
    pion_gpu_buffer_destroy(dev, retry_buf);
    pion_gpu_rt_destroy(dev, retry_rt);
    CHECK_EQ(H.glIsBuffer(retry_buf_id), GL_FALSE);
    for (int i = 0; i < n_rt_fbos; i++) {
      CHECK_EQ(H.glIsFramebuffer(rt_fbos[i]), GL_FALSE);
    }
    CHECK_EQ(H.glIsTexture(retry_host_tex), GL_TRUE);
    H.glDeleteTextures(1, &retry_host_tex);
    canary_apply(&canary);
  }

  /* Self-created rt_new_ex on adopted device preserves host GL state. */
  canary_apply(&canary);
  int64_t self_rt = pion_gpu_rt_new_ex(dev, W, H_SZ, PION_GPU_FMT_RGBA8_UNORM,
                                       PION_GPU_FMT_DEPTH24_STENCIL8, 1, 0, &err);
  CHECK_HANDLE(self_rt, "rt_new_ex adopted", &err);
  canary_verify(&canary);
  pion_gpu_rt_destroy(dev, self_rt);
  canary_verify(&canary);

  /* 5. Destroy owned objects + device_close under canary state; host context & texture survive. */
  pion_gpu_pipeline_destroy(dev, pipe_cmp);
  pion_gpu_pipeline_destroy(dev, pipe_tex);
  pion_gpu_pipeline_destroy(dev, pipe_s4d);
  pion_gpu_pipeline_destroy(dev, pipe_s1);
  pion_gpu_sampler_destroy(dev, samp_cmp);
  pion_gpu_sampler_destroy(dev, samp_mip);
  pion_gpu_sampler_destroy(dev, samp_l);
  pion_gpu_sampler_destroy(dev, samp_n);
  pion_gpu_texture_destroy(dev, owned_tex);
  pion_gpu_buffer_destroy(dev, ub);
  pion_gpu_buffer_destroy(dev, vb_uv);
  pion_gpu_buffer_destroy(dev, vb_tl);
  pion_gpu_rt_destroy(dev, rt1);
  canary_verify(&canary);
  pion_gpu_device_close(dev);
  canary_verify(&canary);
  CHECK(H.eglGetCurrentContext() == ctx);
  CHECK(H.eglGetCurrentDisplay() == dpy);
  CHECK_EQ(H.glIsTexture(host_rt1_id), GL_TRUE);
  host_read_rgba8(host_rt1_id, W, H_SZ, px);
  CHECK(px[(2 * W + 2) * 4 + 0] == 0 && px[(2 * W + 2) * 4 + 1] == 255 &&
        px[(2 * W + 2) * 4 + 2] == 0 && px[(2 * W + 2) * 4 + 3] == 255);
  CHECK(px[(13 * W + 13) * 4 + 0] == 0 && px[(13 * W + 13) * 4 + 1] == 0 &&
        px[(13 * W + 13) * 4 + 2] == 0 && px[(13 * W + 13) * 4 + 3] == 255);

  canary_destroy(&canary);
  H.glDeleteTextures(1, &host_rt1_id);
  test_pipeline_jobs(dpy, cfg, ctx, ctx2, surf, argv[0], 0);
  H.eglMakeCurrent(dpy, NULL, NULL, NULL);
  if (surf) {
    H.eglDestroySurface(dpy, surf);
  }
  H.eglDestroyContext(dpy, ctx2);
  H.eglDestroyContext(dpy, ctx);

  if (g_failed) {
    fprintf(stderr, "gpu host (gles3): %d of %d checks failed\n", g_failed, g_checks);
    return 1;
  }
#ifdef PION_GPU_HOST_ONLY
  printf("gpu host-only (gles3): %d checks ok\n", g_checks);
#else
  printf("gpu host (gles3): %d checks ok\n", g_checks);
#endif
  return 0;
}

#else
int main(void) { return 0; }
#endif
