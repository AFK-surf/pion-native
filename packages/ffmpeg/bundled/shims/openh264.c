// Stands in for OpenH264 when the bundled FFmpeg is linked: every function FFmpeg calls is looked up among
// the libraries the process has loaded, where `ffmpeg::load_openh264` puts the one the program names.
// Without one of the version these headers describe, no encoder is created.
// Compiled into the bundled libraries with hidden symbols, so that a lookup never finds this file's own.
#include <dlfcn.h>
#include <stddef.h>
#include <wels/codec_api.h>
#include <wels/codec_ver.h>

static void *find(const char *name) { return dlsym(RTLD_DEFAULT, name); }

OpenH264Version WelsGetCodecVersion(void) {
  OpenH264Version v = {0, 0, 0, 0};
  void (*get)(OpenH264Version *);
  *(void **)&get = find("WelsGetCodecVersionEx");
  if (get) get(&v);
  return v;
}

int WelsCreateSVCEncoder(ISVCEncoder **out) {
  OpenH264Version v = WelsGetCodecVersion();
  int (*create)(ISVCEncoder **);
  *(void **)&create = find("WelsCreateSVCEncoder");
  // The parameter structures change between minor versions.
  if (!create || v.uMajor != OPENH264_MAJOR || v.uMinor != OPENH264_MINOR) {
    *out = NULL;
    return 1;
  }
  return create(out);
}

void WelsDestroySVCEncoder(ISVCEncoder *encoder) {
  void (*destroy)(ISVCEncoder *);
  *(void **)&destroy = find("WelsDestroySVCEncoder");
  if (encoder && destroy) destroy(encoder);
}
