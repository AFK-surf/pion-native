// Stands between FFmpeg and OpenH264 on Linux. The bundled libraries contain an OpenH264 built from its source, whose
// functions `build.sh` gives other names (`pion_built_in_*`); a program that wants Cisco's own binary instead names it to
// `ffmpeg::load_openh264`, which puts it among the libraries the process has loaded, where it is looked up here.
// One of another minor version than these headers is passed over, since the parameter structures change between those.
// Compiled into the bundled libraries with hidden symbols, so that a lookup never finds this file's own.
#include <dlfcn.h>
#include <stddef.h>
#include <wels/codec_api.h>
#include <wels/codec_ver.h>

int pion_built_in_create(ISVCEncoder **out);
void pion_built_in_destroy(ISVCEncoder *encoder);
void pion_built_in_version(OpenH264Version *out);

static void *find(const char *name) { return dlsym(RTLD_DEFAULT, name); }

// The version of the loaded one, or false when there is none that fits.
static int is_loaded(OpenH264Version *v) {
  void (*get)(OpenH264Version *);
  *(void **)&get = find("WelsGetCodecVersionEx");
  if (get == NULL) return 0;
  get(v);
  return v->uMajor == OPENH264_MAJOR && v->uMinor == OPENH264_MINOR;
}

OpenH264Version WelsGetCodecVersion(void) {
  OpenH264Version v = {0, 0, 0, 0};
  if (!is_loaded(&v)) pion_built_in_version(&v);
  return v;
}

int WelsCreateSVCEncoder(ISVCEncoder **out) {
  OpenH264Version v = {0, 0, 0, 0};
  int (*create)(ISVCEncoder **);
  *(void **)&create = find("WelsCreateSVCEncoder");
  return create != NULL && is_loaded(&v) ? create(out) : pion_built_in_create(out);
}

// Each goes back to the library that made it: another may have been loaded since. The table of an encoder's functions
// lies in that library.
void WelsDestroySVCEncoder(ISVCEncoder *encoder) {
  Dl_info ours, its;
  if (encoder == NULL) return;
  if (dladdr((void *)(size_t)&pion_built_in_destroy, &ours) != 0 && dladdr(*(void *const *)encoder, &its) != 0 &&
      ours.dli_fbase != its.dli_fbase) {
    void (*destroy)(ISVCEncoder *);
    *(void **)&destroy = find("WelsDestroySVCEncoder");
    if (destroy != NULL) destroy(encoder);
    return;
  }
  pion_built_in_destroy(encoder);
}
