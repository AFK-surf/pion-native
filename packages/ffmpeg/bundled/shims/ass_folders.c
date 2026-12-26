// The fonts of a Linux system without fontconfig, or without a configuration for it, as small containers are: all that
// lie in the folders where such systems keep them. One more provider for libass, which asks it when fontconfig's gave up
// (`libass.patch` puts it on the list).
#include "config.h"
#include "ass_compat.h"

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "ass_font.h"
#include "ass_fontselect.h"

#include FT_MULTIPLE_MASTERS_H

#define MOST_FILES 20000
#define DEEPEST 8 // a link may lead back up
#define MOST_FACES 64
#define PAGES (0x110000 >> 8)

typedef struct fonts fonts_t;

typedef struct font {
  struct font *next;
  fonts_t *of;
  char *path, *family;
  int index, rank;
  // Which characters it has, read when that is first asked: for each 256 of them the number of a page, 0 for none.
  uint16_t *page_of;
  uint8_t (*pages)[32];
  int n_pages;
} font_t;

struct fonts {
  ASS_Library *lib;
  FT_Library ft;
  ASS_FontProvider *provider;
  font_t *first; // by rank
  int n_files;
};

static void font_free(font_t *f) {
  if (f != NULL) {
    free(f->path);
    free(f->family);
    free(f->page_of);
    free(f->pages);
    free(f);
  }
}

static void read_characters(font_t *f) {
  FT_Face face = NULL;
  FT_UInt glyph = 0;
  f->page_of = calloc(PAGES, sizeof(*f->page_of));
  if (f->page_of == NULL || (face = ass_face_open(f->of->lib, f->of->ft, f->path, NULL, f->index)) == NULL) return;
  ass_charmap_magic(f->of->lib, face);
  for (FT_ULong c = FT_Get_First_Char(face, &glyph); glyph != 0 && c < 0x110000; c = FT_Get_Next_Char(face, c, &glyph)) {
    uint16_t *at = &f->page_of[c >> 8];
    if (*at == 0) {
      void *more = (f->n_pages & 31) != 0 ? f->pages : realloc(f->pages, (size_t)(f->n_pages + 32) * sizeof(*f->pages));
      if (more == NULL) break;
      f->pages = more;
      memset(f->pages[f->n_pages], 0, sizeof(*f->pages));
      *at = (uint16_t)++f->n_pages;
    }
    f->pages[*at - 1][(c >> 3) & 31] |= (uint8_t)(1 << (c & 7));
  }
  FT_Done_Face(face);
}

static bool check_glyph(void *priv, uint32_t code) {
  font_t *f = priv;
  if (code == 0) return true;
  if (f->page_of == NULL) read_characters(f);
  int page = f->page_of == NULL || code >= 0x110000 ? 0 : f->page_of[code >> 8];
  return page != 0 && (f->pages[page - 1][(code >> 3) & 31] >> (code & 7) & 1) != 0;
}

static char *get_fallback(void *priv, ASS_Library *lib, const char *family, uint32_t code) {
  (void)lib, (void)family;
  for (font_t *f = ((fonts_t *)priv)->first; f != NULL; f = f->next) {
    if (check_glyph(f, code)) return strdup(f->family);
  }
  return NULL;
}

static void destroy_font(void *priv) { (void)priv; } // they go with the provider

static void destroy_provider(void *priv) {
  fonts_t *fonts = priv;
  for (font_t *f = fonts->first, *next; f != NULL; f = next) {
    next = f->next;
    font_free(f);
  }
  free(fonts);
}

// Which of the shapes that differ from place to place, when the text does not say: those of the program's locale.
static const char *region(void) {
  const char *names[] = {getenv("LC_ALL"), getenv("LC_CTYPE"), getenv("LANG")};
  for (int i = 0; i < 3; i++) {
    const char *name = names[i];
    if (name != NULL && name[0] != 0) {
      return strncmp(name, "ja", 2) == 0      ? " JP"
             : strncmp(name, "ko", 2) == 0    ? " KR"
             : strncmp(name, "zh_TW", 5) == 0 ? " TC"
             : strncmp(name, "zh_HK", 5) == 0 ? " HK"
                                              : " SC";
    }
  }
  return " SC";
}

// What to take first where the font that was asked for is not there or lacks the character: plain ones for Latin letters,
// then those with Chinese, Japanese and Korean, then what else there is.
static int rank_of(const char *family) {
  static const char *const plain[] = {"Liberation Sans", "Arimo", "DejaVu Sans", "Noto Sans", "Roboto"};
  static const char *const last[] = {"Mono", "Serif", "Emoji", "Symbol", "Math"};
  const int n = sizeof(plain) / sizeof(plain[0]);
  for (int i = 0; i < n; i++) {
    if (strcasecmp(family, plain[i]) == 0) return i;
  }
  for (int i = 0; i < (int)(sizeof(last) / sizeof(last[0])); i++) {
    if (strstr(family, last[i]) != NULL) return n + 3 + i;
  }
  const char *here = region();
  size_t len = strlen(family);
  if (len > 3 && strcmp(family + len - 3, here) == 0) return n;
  return strstr(family, "Sans") != NULL ? n + 1 : n + 2;
}

static void add_face(fonts_t *fonts, FT_Face face, const char *path, FT_Long index, ASS_FontProviderMetaData *meta) {
  font_t *f = face->family_name != NULL ? calloc(1, sizeof(*f)) : NULL;
  if (f == NULL) return;
  f->of = fonts;
  f->path = strdup(path);
  f->family = strdup(face->family_name);
  f->index = (int)index;
  meta->extended_family = f->family;
  if (f->path == NULL || f->family == NULL || !ass_font_provider_add_font(fonts->provider, meta, path, f->index, f)) {
    font_free(f);
    return;
  }
  f->rank = rank_of(f->family);
  font_t **at = &fonts->first;
  while (*at != NULL && (*at)->rank <= f->rank) at = &(*at)->next;
  f->next = *at;
  *at = f;
}

// Whether a variable font is as usual in everything but its weight, as in its width.
static bool only_weight_differs(FT_Library ft, FT_Face face) {
  FT_MM_Var *var;
  FT_Fixed at[16];
  if (FT_Get_MM_Var(face, &var) != 0) return false;
  bool only = var->num_axis <= 16 && FT_Get_Var_Design_Coordinates(face, var->num_axis, at) == 0;
  for (FT_UInt i = 0; only && i < var->num_axis; i++) {
    only = var->axis[i].tag == FT_MAKE_TAG('w', 'g', 'h', 't') || at[i] == var->axis[i].def;
  }
  FT_Done_MM_Var(ft, var);
  return only;
}

static void add_file(fonts_t *fonts, const char *path) {
  FT_Face face;
  FT_Long faces = 1, kinds;
  for (FT_Long i = 0; i < faces && i < MOST_FACES; i++) {
    if (FT_New_Face(fonts->ft, path, i, &face) != 0) return;
    faces = face->num_faces;
    kinds = face->style_flags >> 16; // those a variable font has names for: Thin, Regular, Bold
    if (kinds == 0) add_face(fonts, face, path, i, &(ASS_FontProviderMetaData){0}); // libass reads the names itself
    FT_Done_Face(face);
    for (FT_Long kind = 1; kind <= kinds && kind < MOST_FACES; kind++) {
      if (FT_New_Face(fonts->ft, path, i | kind << 16, &face) != 0) continue;
      ASS_FontProviderMetaData meta = {
          .families = &face->family_name,
          .n_family = 1,
          .postscript_name = (char *)FT_Get_Postscript_Name(face),
          .weight = ass_face_get_weight(face),
          .style_flags = ass_face_get_style_flags(face),
      };
      if (only_weight_differs(fonts->ft, face)) add_face(fonts, face, path, i | kind << 16, &meta);
      FT_Done_Face(face);
    }
  }
}

static int is_font(const char *name) {
  static const char *const ends[] = {".ttf", ".ttc", ".otf", ".otc", ".woff"};
  const char *dot = strrchr(name, '.');
  for (int i = 0; dot != NULL && i < (int)(sizeof(ends) / sizeof(ends[0])); i++) {
    if (strcasecmp(dot, ends[i]) == 0) return 1;
  }
  return 0;
}

static int by_name(const struct dirent **a, const struct dirent **b) { return strcmp((*a)->d_name, (*b)->d_name); }

static char *join(const char *dir, const char *name) {
  size_t len = strlen(dir) + strlen(name) + 2;
  char *path = malloc(len);
  if (path != NULL) snprintf(path, len, "%s/%s", dir, name);
  return path;
}

static void add_folder(fonts_t *fonts, const char *dir, int depth) {
  struct dirent **names;
  int n = scandir(dir, &names, NULL, by_name); // sorted: the same fonts are taken every time
  for (int i = 0; i < n; i++) {
    const char *name = names[i]->d_name;
    char *path = name[0] == '.' ? NULL : join(dir, name);
    struct stat st;
    if (path != NULL && stat(path, &st) == 0) {
      if (S_ISDIR(st.st_mode) && depth < DEEPEST) {
        add_folder(fonts, path, depth + 1);
      } else if (S_ISREG(st.st_mode) && is_font(name) && fonts->n_files < MOST_FILES) {
        fonts->n_files++;
        add_file(fonts, path);
      }
    }
    free(path);
    free(names[i]);
  }
  if (n >= 0) free(names);
}

static void add_folder_of(fonts_t *fonts, const char *home, const char *name) {
  char *path = home != NULL && home[0] == '/' ? join(home, name) : NULL;
  if (path != NULL) add_folder(fonts, path, 0);
  free(path);
}

ASS_FontProvider *ass_folders_add_provider(ASS_Library *lib, ASS_FontSelector *selector, const char *config, FT_Library ft);
ASS_FontProvider *ass_folders_add_provider(ASS_Library *lib, ASS_FontSelector *selector, const char *config, FT_Library ft) {
  static ASS_FontProviderFuncs calls = {
      .check_glyph = check_glyph,
      .destroy_font = destroy_font,
      .destroy_provider = destroy_provider,
      .get_fallback = get_fallback,
  };
  (void)config;
  fonts_t *fonts = calloc(1, sizeof(*fonts));
  if (fonts == NULL) return NULL;
  fonts->lib = lib;
  fonts->ft = ft;
  fonts->provider = ass_font_provider_new(selector, &calls, fonts);
  if (fonts->provider == NULL) {
    free(fonts);
    return NULL;
  }
  const char *home = getenv("HOME"), *data = getenv("XDG_DATA_HOME");
  if (data != NULL && data[0] == '/') {
    add_folder_of(fonts, data, "fonts");
  } else {
    add_folder_of(fonts, home, ".local/share/fonts");
  }
  add_folder_of(fonts, home, ".fonts");
  add_folder(fonts, "/usr/local/share/fonts", 0);
  add_folder(fonts, "/usr/share/fonts", 0);
  return fonts->provider;
}
