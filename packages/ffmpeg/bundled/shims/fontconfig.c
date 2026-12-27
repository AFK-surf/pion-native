// Stands in for fontconfig when libass is linked into the bundled FFmpeg: every function libass calls goes to the
// system's own libfontconfig.so.1, looked up on first use. So a program starts where there is none, and where there is
// one its fonts, its configuration and its cache are the ones that everything else on that system goes by.
// Without the library, one of these functions or a configuration `FcConfigCreate` returns NULL, libass gives this up,
// and `ass_folders.c` looks for fonts itself.
// Check this list, in libass's `ass_fontconfig.c`, whenever libass is updated.
// Compiled into the bundled libraries with hidden symbols; the declarations are fontconfig's own headers.
#include <dlfcn.h>
#include <fontconfig/fontconfig.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

#define CALLS(DO)                                                                                                       \
  DO(void, FcCharSetDestroy, (FcCharSet *set), (set))                                                                  \
  DO(FcBool, FcCharSetHasChar, (const FcCharSet *set, FcChar32 code), (set, code))                                     \
  DO(FcBool, FcConfigSubstitute, (FcConfig *c, FcPattern *p, FcMatchKind kind), (c, p, kind))                          \
  DO(void, FcDefaultSubstitute, (FcPattern *p), (p))                                                                   \
  DO(FcFontSet *, FcFontSetCreate, (void), ())                                                                         \
  DO(void, FcFontSetDestroy, (FcFontSet *set), (set))                                                                  \
  DO(FcFontSet *, FcFontSort, (FcConfig *c, FcPattern *p, FcBool trim, FcCharSet **all, FcResult *how),                \
     (c, p, trim, all, how))                                                                                           \
  DO(FcBool, FcPatternAddBool, (FcPattern *p, const char *object, FcBool b), (p, object, b))                           \
  DO(FcBool, FcPatternAddString, (FcPattern *p, const char *object, const FcChar8 *s), (p, object, s))                 \
  DO(FcPattern *, FcPatternCreate, (void), ())                                                                         \
  DO(FcBool, FcPatternDel, (FcPattern *p, const char *object), (p, object))                                            \
  DO(void, FcPatternDestroy, (FcPattern *p), (p))                                                                      \
  DO(FcResult, FcPatternGetBool, (const FcPattern *p, const char *object, int n, FcBool *b), (p, object, n, b))        \
  DO(FcResult, FcPatternGetCharSet, (const FcPattern *p, const char *object, int n, FcCharSet **set),                  \
     (p, object, n, set))                                                                                              \
  DO(FcResult, FcPatternGetDouble, (const FcPattern *p, const char *object, int n, double *d), (p, object, n, d))      \
  DO(FcResult, FcPatternGetInteger, (const FcPattern *p, const char *object, int n, int *i), (p, object, n, i))        \
  DO(FcResult, FcPatternGetString, (const FcPattern *p, const char *object, int n, FcChar8 **s), (p, object, n, s))    \
  DO(void, FcPatternReference, (FcPattern *p), (p))                                                                    \
  DO(double, FcWeightToOpenTypeDouble, (double weight), (weight))

// Those that do more here than pass on.
#define OWN(DO)                                                                                                         \
  DO(FcBool, FcConfigBuildFonts, (FcConfig *c), (c))                                                                   \
  DO(FcConfig *, FcConfigCreate, (void), ())                                                                           \
  DO(void, FcConfigDestroy, (FcConfig *c), (c))                                                                        \
  DO(FcBool, FcConfigParseAndLoad, (FcConfig *c, const FcChar8 *file, FcBool complain), (c, file, complain))           \
  DO(FcBool, FcConfigParseAndLoadFromMemory, (FcConfig *c, const FcChar8 *text, FcBool complain), (c, text, complain))

#define POINTER(ret, name, params, args) static ret(*g_##name) params;
CALLS(POINTER)
OWN(POINTER)

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static int g_whole;

static void load(void) {
  void *lib = dlopen("libfontconfig.so.1", RTLD_NOW | RTLD_LOCAL);
  g_whole = lib != NULL;
#define FIND(ret, name, params, args) g_whole = g_whole && (*(void **)&g_##name = dlsym(lib, #name)) != NULL;
  CALLS(FIND)
  OWN(FIND)
}

#define PASS_ON(ret, name, params, args) \
  ret name params { return g_##name args; }
CALLS(PASS_ON)

static int is_set(const char *name) { // to something: an empty one names no file
  const char *value = getenv(name);
  return value != NULL && value[0] != 0;
}

// Without a file for it fontconfig says so on the program's stderr, and then takes fonts in no order at all.
static int has_configuration(void) {
  return is_set("FONTCONFIG_FILE") || is_set("FONTCONFIG_PATH") || access("/etc/fonts/fonts.conf", R_OK) == 0;
}

FcConfig *FcConfigCreate(void) {
  pthread_once(&g_once, load);
  return g_whole && has_configuration() ? g_FcConfigCreate() : NULL;
}

void FcConfigDestroy(FcConfig *c) { // libass hands over NULL when there is none
  if (c) g_FcConfigDestroy(c);
}

FcBool FcConfigParseAndLoad(FcConfig *c, const FcChar8 *file, FcBool complain) {
  return g_FcConfigParseAndLoad(c, file, complain);
}

// What libass takes when that one cannot be read.
FcConfig *FcInitLoadConfig(void) { return NULL; }

// Leaves out what the FreeType in here has no driver for (`build_freetype`): libass would take such a font all the same,
// fail to open it and draw nothing. Debian's Helvetica, for one, is there as Type 1 beside the OpenType one.
FcBool FcConfigBuildFonts(FcConfig *c) {
#define FORMAT(name) "<pattern><patelt name=\"fontformat\"><string>" name "</string></patelt></pattern>"
  static const char without[] = "<fontconfig><selectfont><rejectfont><glob>*.woff2</glob>" FORMAT("Type 1") FORMAT("Type 42")
      FORMAT("CID Type 1") FORMAT("BDF") FORMAT("PCF") FORMAT("PFR") FORMAT("Windows FNT") "</rejectfont></selectfont></fontconfig>";
  g_FcConfigParseAndLoadFromMemory(c, (const FcChar8 *)without, FcFalse);
  return g_FcConfigBuildFonts(c);
}
