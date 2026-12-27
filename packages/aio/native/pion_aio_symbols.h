/* What an address in the code of this program stands for: which function it lies in, and what its author calls that. A part of
 * `pion_aio.c`, for `pion_aio_tasks.h`.
 *
 * It reads the program's own table of symbols, on macOS where that lies in memory, else in the file that the program was started
 * from. `dladdr` and its like would not do: they take a lock of the loader, which a program that hangs may have, and they know only
 * what is exported. Whoever asks first reads it, and it is kept. A function without a name there (`--strip`) has only an address to
 * tell, as the file counts it: `addr2line`, on macOS `atos`, finds it in a copy that still has them. */
#ifdef __linux__
#include <elf.h>
#include <link.h>
extern const char __ehdr_start[] __attribute__((weak, visibility("hidden")));
#elif defined(__APPLE__)
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
extern const char __dso_handle[] __attribute__((visibility("hidden")));
#endif

/* ---- Text ---- */
typedef struct { char *at, *end; int bare; } text; /* what does not fit is left out. `bare`: some of it is an address */
typedef struct { const char *s; size_t n; } span;
static void put_bytes(text *t, const char *s, size_t n) {
  if (n > (size_t)(t->end - t->at)) n = (size_t)(t->end - t->at);
  memcpy(t->at, s, n);
  t->at += n;
}
static void put_part(text *t, span p) { put_bytes(t, p.s, p.n); }
static void put(text *t, const char *s) { put_bytes(t, s, strlen(s)); }
static void put_number(text *t, uint64_t v, unsigned base, int width) {
  char s[24];
  int n = 0;
  do s[sizeof s - 1 - n++] = "0123456789abcdef"[v % base];
  while ((v /= base));
  for (; width > n; width--) put(t, " ");
  put_bytes(t, s + sizeof s - n, (size_t)n);
}
static int eat(span *p, const char *head) {
  size_t n = strlen(head);
  if (p->n < n || memcmp(p->s, head, n)) return 0;
  p->s += n;
  p->n -= n;
  return 1;
}
static int eat_number(span *p, size_t *v) {
  size_t n = 0;
  for (*v = 0; n < p->n && n < 9 && p->s[n] >= '0' && p->s[n] <= '9'; n++) *v = *v * 10 + (size_t)(p->s[n] - '0');
  p->s += n;
  p->n -= n;
  return n > 0;
}
static size_t find(span p, const char *what) { /* `p.n`: it is not in there */
  size_t n = strlen(what);
  for (size_t i = 0; i + n <= p.n; i++)
    if (!memcmp(p.s + i, what, n)) return i;
  return p.n;
}
static int hex_of(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }
static size_t hex_run(span p) {
  size_t n = 0;
  while (n < p.n && hex_of(p.s[n]) >= 0) n++;
  return n;
}

/* ---- Pion's names ----
 * How they are made is written in Pion's `compiler/src/core/demangle.pion`. Told apart here is what may stand on the stack of a task;
 * all else comes as it is. */
/* `_u` stands for `_`, `_d` for `-`, and `_x2b` for anything else that a symbol may not have. */
static void put_ident(text *t, span p) {
  for (size_t i = 0; i < p.n; i++) {
    char c = p.s[i];
    if (c == '_' && i + 1 < p.n) {
      if (p.s[i + 1] == 'u') i++;
      else if (p.s[i + 1] == 'd') { c = '-'; i++; }
      else if (p.s[i + 1] == 'x' && i + 3 < p.n && hex_of(p.s[i + 2]) >= 0 && hex_of(p.s[i + 3]) >= 0) {
        c = (char)(hex_of(p.s[i + 2]) << 4 | hex_of(p.s[i + 3]));
        i += 3;
      }
    }
    put_bytes(t, &c, 1);
  }
}
static int eat_sized(span *p, span *out) { /* `<length>_<so much>` */
  span q = *p;
  size_t n;
  if (!eat_number(&q, &n) || !eat(&q, "_") || n > q.n) return 0;
  *out = (span){q.s, n};
  *p = (span){q.s + n, q.n - n};
  return 1;
}
static int eat_pair(span *p, span *a, span *b) {
  span q = *p;
  if (!eat(&q, "0P") || !eat_sized(&q, a) || !eat(&q, "_N") || !eat_sized(&q, b)) return 0;
  *p = q;
  return 1;
}
/* A package that comes from elsewhere has the first digits of its hash behind its name. */
static span package_of(span p) {
  if (p.n > 12 && !memcmp(p.s + p.n - 12, "_u_u", 4) && hex_run((span){p.s + p.n - 8, 8}) == 8) p.n -= 12;
  return p;
}
static int eat_package(span *p, span *out) {
  span q = *p;
  if (!eat(&q, "pkg_")) return 0;
  if (eat(&q, "0L")) {
    if (!eat_sized(&q, out)) return 0;
  } else {
    *out = (span){q.s, find(q, "_")};
    q.s += out->n;
    q.n -= out->n;
  }
  if (!out->n || !eat(&q, "_")) return 0;
  *out = package_of(*out);
  *p = q;
  return 1;
}
static void put_type(text *t, span p) {
  span a, b;
  if (eat_pair(&p, &a, &b)) {
    put_ident(t, package_of(a));
    put(t, "::");
    put_ident(t, b);
    put_part(t, p);
  } else if (eat(&p, "0U_")) put_ident(t, p);
  else put_part(t, p);
}
/* What a function that is made for more than one type was made for here. */
static void put_types(text *t, span p) {
  static const char marks[][6] = {"A[", "S, ", "E]", "T(", "Ffn(", "R)->", "P", "QEq", "G", "H", "VMap", "OObj", "DObj", "MObj", "WWord"};
  put(t, "[");
  while (p.n) {
    span q = p, name;
    if (eat(&q, "0L") && eat_sized(&q, &name)) {
      put_type(t, name);
      p = q;
      continue;
    }
    if (eat(&q, "_Z") && q.n) {
      size_t i = 0, most = sizeof marks / sizeof *marks;
      while (i < most && marks[i][0] != q.s[0]) i++;
      if (i < most) {
        put(t, marks[i] + 1);
        p = (span){q.s + 1, q.n - 1};
        if (marks[i][0] == 'G') eat(&p, "_");
        continue;
      }
      if (q.s[0] == 'C' && q.n > 16) { p = (span){q.s + 17, q.n - 17}; continue; }
    }
    if (eat(&p, "_")) put(t, ", ");
    else {
      put_bytes(t, p.s, 1);
      p.s++;
      p.n--;
    }
  }
  put(t, "]");
}
/* `<type>__<method>`, or a pair of both. */
static void put_method(text *t, span p) {
  span a, b;
  if (eat_pair(&p, &a, &b)) {
    put_ident(t, a);
    put(t, "::");
    put_ident(t, b);
    put_part(t, p);
    return;
  }
  size_t i = find(p, "__");
  if (i < p.n && i) {
    put_type(t, (span){p.s, i});
    put(t, "::");
    p = (span){p.s + i + 2, p.n - i - 2};
  }
  put_part(t, p);
}
/* Whose method it is of which trait: `Show for Point::to_string`. */
static void put_impl(text *t, span p) {
  span a, b, m;
  if (eat(&p, "0_")) {
    if (!eat_pair(&p, &a, &b)) {
      size_t i = find(p, "__"), j = find(p, "_M");
      if (i + 2 > j) { put_part(t, p); return; }
      a = (span){p.s, i};
      b = (span){p.s + i + 2, j - i - 2};
      p = (span){p.s + j, p.n - j};
    }
    if (!eat(&p, "_M") || !eat_sized(&p, &m)) m = p;
    put_ident(t, a);
    put(t, " for ");
    put_ident(t, b);
    put(t, "::");
    put_ident(t, m);
    return;
  }
  size_t i = find(p, "_");
  a = (span){p.s, i};
  b = i < p.n ? (span){p.s + i + 1, p.n - i - 1} : (span){p.s, 0};
  size_t j = find(b, "_");
  if (j == b.n) { put_part(t, p); return; }
  put_part(t, a);
  put(t, " for ");
  put_bytes(t, b.s, j);
  put(t, "::");
  put_bytes(t, b.s + j + 1, b.n - j - 1);
}

/* ---- The table ---- */
typedef struct {
  uintptr_t bias;      /* an address less this is what the file has for it */
  uintptr_t text, end; /* all of the program's code; 0: not known */
  uintptr_t stubs;     /* macOS: from here on lies what leads to a function through a place that holds its address */
  const char *names;   /* where those of the functions lie. NULL: there is no table */
  uint64_t *starts;    /* by where each one begins, from `text` on, in the upper half; its name in the lower */
  uint64_t *hashes;    /* the same by what Pion makes of their names, see `hash_of` */
  int32_t n, named;
  size_t table_size, file_size; /* to give it all back when somebody read it first */
  int untold; /* nobody could look whether there is a table: the system had nothing left for that */
} program;
/* From here on nobody knows a name: there is a function that has lost it (`strip -x` leaves some), or one ends. */
#define NO_NAME UINT32_MAX
static const program *_Atomic g_program;

/* By the upper half of each. `other`: room for as many. */
static void keys_sort(uint64_t *a, uint64_t *other, int32_t n) {
  for (int shift = 32; shift < 64; shift += 8) {
    int32_t first[257] = {0};
    for (int32_t i = 0; i < n; i++) first[(a[i] >> shift & 255) + 1]++;
    for (int i = 0; i < 256; i++) first[i + 1] += first[i];
    for (int32_t i = 0; i < n; i++) other[first[a[i] >> shift & 255]++] = a[i];
    uint64_t *was = a;
    a = other;
    other = was;
  }
}
/* The last one whose upper half is no more than `key`; -1: there is none. */
static int32_t keys_find(const uint64_t *a, int32_t n, uint32_t key) {
  int32_t from = 0, to = n;
  while (from < to) {
    int32_t mid = from + (to - from) / 2;
    if (a[mid] >> 32 <= key) from = mid + 1;
    else to = mid;
  }
  return from - 1;
}
/* What macOS writes in front of each name goes, and so does what the compiler puts there when it makes a package in several
 * pieces. */
static span name_plain(const char *s) {
  span p = {s, strlen(s)}, q;
#ifdef __APPLE__
  eat(&p, "_");
#endif
  q = p;
  if (eat(&q, "pion_pkg_u") && q.n > 9 && hex_run((span){q.s, 8}) == 8 && q.s[8] == '_') {
    q = (span){q.s + 9, q.n - 9};
    if (find((span){q.s, q.n < 5 ? q.n : 5}, "pion_") == 0 || q.s[0] == '_') return q;
  }
  return p;
}
/* A closure is named after a hash of the function around it. */
static uint32_t hash_of(span p) {
  uint64_t h = 14695981039346656037u;
  h = (h ^ '$') * 1099511628211u;
  for (size_t i = 0; i < p.n; i++) h = (h ^ (uint8_t)p.s[i]) * 1099511628211u;
  h = (h ^ (h >> 33 & 0x7fffffff)) * (uint64_t)-49064778989728563;
  return (uint32_t)(h ^ (h >> 33 & 0x7fffffff));
}

#ifndef _WIN32
static void *room_of(size_t n, int how, int what, int fd) {
  void *m = mmap(NULL, n, how, MAP_PRIVATE | what, fd, 0);
  if (m == MAP_FAILED && room_retry(errno)) m = mmap(NULL, n, how, MAP_PRIVATE | what, fd, 0);
  return m == MAP_FAILED ? NULL : m;
}
#endif
static void *room_new(size_t n) { /* not from `malloc`, whose lock somebody else may have */
#ifdef _WIN32
  return VirtualAlloc(NULL, n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif
  return room_of(n, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_NORESERVE, -1);
#endif
}
static void room_gone(void *m, size_t n) {
#ifdef _WIN32
  (void)n;
  VirtualFree(m, 0, MEM_RELEASE);
#else
  munmap(m, n);
#endif
}

typedef struct { uint64_t at, size; uint32_t name; } symbol; /* where, as the file has it; so long, 0: not known; where its name lies */
typedef struct { /* what each kind of file is asked for */
  const char *names;
  int32_t most;
  int (*next)(const void *file, int32_t i, symbol *to); /* whether the entry is a function */
  const void *file;
  uint64_t from; /* macOS: how far it is from there to the first function, from that to the next, and so on, seven bits to a byte */
  const uint8_t *starts, *end;
} table;
/* Whether `g` has names now. They count only if the table knows this very function: a library that another program has loaded finds
 * that program's here. */
static int program_index(program *g, const table *b) {
  int32_t n = 0, named = 0, begins = b->starts ? (int32_t)(b->end - b->starts) : 0;
  symbol is = {0, 0, 0};
  int ours = 0;
  if (b->most <= 0 || b->most > 1 << 25 || begins > 1 << 25) return 0;
  size_t most = (size_t)b->most * 2 + (size_t)begins, room = (2 * most + (size_t)b->most) * sizeof(uint64_t);
  uint64_t *m = room_new(room);
  if (!m) { g->untold = 1; return 0; }
  uint64_t *hashes = m + most, *other = hashes + b->most;
  for (int32_t i = 0; i < b->most; i++) {
    if (!b->next(b->file, i, &is)) continue;
    uint64_t at = is.at + g->bias - g->text;
    if (at >= g->end - g->text || !b->names[is.name] || b->names[is.name] == '$' || b->names[is.name] == '.') continue; /* `$x` marks code on arm64, `.text$..` is a section */
    ours |= at + g->text == (uintptr_t)pion_aio_tasks && find(name_plain(b->names + is.name), "pion_aio_tasks") == 0;
    m[n++] = at << 32 | is.name;
    if (is.size && is.size < g->end - g->text - at) m[n++] = (at + is.size) << 32 | NO_NAME;
    hashes[named++] = (uint64_t)hash_of(name_plain(b->names + is.name)) << 32 | is.name;
  }
  if (!ours) {
    room_gone(m, room);
    return 0;
  }
  uint64_t at = 0, by = 0;
  for (const uint8_t *p = b->starts, *from = p; p < b->end; p++) {
    by |= (uint64_t)(*p & 127) << (p - from) * 7;
    if (*p & 128 && p - from < 8) continue;
    at += by;
    if (by && at + g->bias + b->from - g->text < g->end - g->text) m[n++] = (at + g->bias + b->from - g->text) << 32 | NO_NAME;
    by = 0;
    from = p + 1;
  }
  g->n = n;
  g->named = named;
  g->table_size = room;
  g->starts = m;
  g->hashes = hashes;
  keys_sort(g->starts, other, n);
  keys_sort(g->hashes, other, named);
  g->names = b->names;
  return 1;
}

#ifdef __linux__
typedef struct { const ElfW(Sym) *syms; uint32_t names, size; } elf_table;
static int elf_next(const void *file, int32_t i, symbol *to) {
  const elf_table *e = file;
  const ElfW(Sym) *s = &e->syms[i];
  int type = s->st_info & 15;
  if ((type != STT_FUNC && type != STT_NOTYPE) || s->st_shndx == SHN_UNDEF || s->st_shndx >= SHN_LORESERVE || s->st_name >= e->size) return 0;
  *to = (symbol){s->st_value, s->st_size, e->names + s->st_name};
  return 1;
}
static void program_read(program *g) {
  const char *base = __ehdr_start;
  if (!base) return;
  const ElfW(Ehdr) *image = (const void *)base;
  const ElfW(Phdr) *ph = (const void *)(base + image->e_phoff);
  int known = 0;
  for (int i = 0; i < image->e_phnum; i++)
    if (ph[i].p_type == PT_LOAD && !ph[i].p_offset) { g->bias = (uintptr_t)base - ph[i].p_vaddr; known = 1; }
  for (int i = 0; known && i < image->e_phnum; i++) {
    uintptr_t at = g->bias + ph[i].p_vaddr;
    if (ph[i].p_type != PT_LOAD || !(ph[i].p_flags & PF_X) || (uintptr_t)pion_aio_tasks - at >= ph[i].p_memsz) continue;
    g->text = at;
    g->end = at + ph[i].p_memsz;
  }
  g->untold = 1;
  int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
  if (fd < 0 && room_retry(errno)) fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
  struct stat st;
  size_t size = fd >= 0 && !fstat(fd, &st) ? (size_t)st.st_size : 0;
  const char *m = size > sizeof(ElfW(Ehdr)) ? room_of(size, PROT_READ, 0, fd) : NULL;
  if (fd >= 0) close(fd);
  if (!m) return;
  g->untold = 0;
  const ElfW(Ehdr) *h = (const void *)m;
  const ElfW(Shdr) *sh;
#define WITHIN(at, n) ((at) <= size && (n) <= size - (at))
  if (!memcmp(m, ELFMAG, SELFMAG) && h->e_shentsize == sizeof *sh && h->e_shoff % 8 == 0 && WITHIN(h->e_shoff, h->e_shnum * sizeof *sh)) {
    sh = (const void *)(m + h->e_shoff);
    for (int i = 0; i < h->e_shnum; i++) {
      if (sh[i].sh_type != SHT_SYMTAB || sh[i].sh_link >= h->e_shnum) continue;
      const ElfW(Shdr) *names = &sh[sh[i].sh_link];
      if (sh[i].sh_offset % 8 || !WITHIN(sh[i].sh_offset, sh[i].sh_size) || !WITHIN(names->sh_offset, names->sh_size) || !names->sh_size) continue;
      if (m[names->sh_offset + names->sh_size - 1] || names->sh_offset + names->sh_size > UINT32_MAX) continue;
      elf_table e = {(const void *)(m + sh[i].sh_offset), (uint32_t)names->sh_offset, (uint32_t)names->sh_size};
      if (program_index(g, &(table){.names = m, .most = (int32_t)(sh[i].sh_size / sizeof(ElfW(Sym))), .next = elf_next, .file = &e})) {
        g->file_size = size;
        return;
      }
    }
  }
#undef WITHIN
  room_gone((void *)(uintptr_t)m, size);
}
#elif defined(__APPLE__)
typedef struct { const struct nlist_64 *syms; uint32_t size, section; } mach_table;
static int mach_next(const void *file, int32_t i, symbol *to) {
  const mach_table *e = file;
  const struct nlist_64 *s = &e->syms[i];
  if (s->n_type & N_STAB || (s->n_type & N_TYPE) != N_SECT || s->n_sect != e->section || s->n_un.n_strx >= e->size) return 0;
  *to = (symbol){s->n_value, 0, s->n_un.n_strx};
  return 1;
}
static void program_read(program *g) {
  const char *base = __dso_handle, *links = NULL;
  const struct mach_header_64 *image = (const void *)base;
  const struct symtab_command *tab = NULL;
  const struct linkedit_data_command *begin = NULL;
  const struct load_command *c = (const void *)(base + sizeof *image);
  mach_table e = {0};
  uint32_t sections = 0;
  for (uint32_t i = 0; i < image->ncmds; i++, c = (const void *)((const char *)c + c->cmdsize)) {
    if (c->cmd == LC_SYMTAB) tab = (const void *)c;
    if (c->cmd == LC_FUNCTION_STARTS) begin = (const void *)c;
    if (c->cmd != LC_SEGMENT_64) continue;
    const struct segment_command_64 *s = (const void *)c;
    if (!strcmp(s->segname, SEG_TEXT)) {
      const struct section_64 *sec = (const void *)(s + 1);
      g->bias = (uintptr_t)base - s->vmaddr;
      for (uint32_t k = 0; k < s->nsects; k++)
        if (!strncmp(sec[k].sectname, SECT_TEXT, sizeof sec[k].sectname)) {
          g->text = g->bias + sec[k].addr;
          g->end = g->text + sec[k].size;
          e.section = sections + k + 1;
        } else if (!strncmp(sec[k].sectname, "__stubs", sizeof sec[k].sectname) && g->end && g->bias + sec[k].addr >= g->end) {
          g->stubs = g->bias + sec[k].addr;
          g->end = g->stubs + sec[k].size;
        }
    }
    if (!strcmp(s->segname, SEG_LINKEDIT)) links = (const char *)(g->bias + s->vmaddr - s->fileoff);
    sections += s->nsects;
  }
  if (!tab || !links || !e.section) return;
  e.syms = (const void *)(links + tab->symoff);
  e.size = tab->strsize;
  table all = {.names = links + tab->stroff, .most = (int32_t)tab->nsyms, .next = mach_next, .file = &e, .from = (uintptr_t)base - g->bias};
  if (begin) {
    all.starts = (const uint8_t *)links + begin->dataoff;
    all.end = all.starts + begin->datasize;
  }
  program_index(g, &all);
}
#else
extern const uint8_t g_image[] __asm__("__ImageBase"); /* where the linker says that the program begins */
#pragma pack(push, 2)
typedef struct { /* of the table that GNU's linker leaves in the file */
  union { char brief[8]; struct { uint32_t zero, at; } name; };
  uint32_t value;
  int16_t section;
  uint16_t type;
  uint8_t class, more;
} coff_symbol;
#pragma pack(pop)
_Static_assert(sizeof(coff_symbol) == 18, "as it lies in the file");
typedef struct {
  const coff_symbol *syms;
  const IMAGE_SECTION_HEADER *sections;
  int32_t nsections;
  uint32_t names; /* so long are those that are longer than eight bytes, together */
  int32_t skip;   /* what belongs to the entry before */
  uint64_t base;  /* there the file would like to lie, and there its addresses count from */
} coff_table;
static int coff_next(const void *file, int32_t i, symbol *to) {
  coff_table *e = (coff_table *)(uintptr_t)file;
  const coff_symbol *s = &e->syms[i];
  if (!i) e->skip = 0;
  if (e->skip) { e->skip--; return 0; }
  e->skip = s->more;
  if (s->section <= 0 || s->section > e->nsections || (s->class != IMAGE_SYM_CLASS_EXTERNAL && s->class != IMAGE_SYM_CLASS_STATIC)) return 0;
  const IMAGE_SECTION_HEADER *h = &e->sections[s->section - 1];
  if (!(h->Characteristics & IMAGE_SCN_MEM_EXECUTE) || (s->name.zero && s->brief[0] == '.')) return 0; /* the section itself */
  if (!s->name.zero && s->name.at >= e->names) return 0;
  *to = (symbol){e->base + h->VirtualAddress + s->value, 0, s->name.zero ? e->names + 9 * (uint32_t)i : s->name.at};
  return 1;
}
static void program_read(program *g) {
  const uint8_t *base = g_image;
  uint32_t head = (uint32_t)((const IMAGE_DOS_HEADER *)(const void *)base)->e_lfanew;
  const IMAGE_NT_HEADERS *nt = (const void *)(base + head);
  const IMAGE_SECTION_HEADER *in = IMAGE_FIRST_SECTION(nt);
  g->bias = (uintptr_t)base;
  uint64_t wants = 0;
  for (int i = 0; i < nt->FileHeader.NumberOfSections; i++) {
    uintptr_t at = (uintptr_t)base + in[i].VirtualAddress;
    if ((uintptr_t)pion_aio_tasks - at >= in[i].Misc.VirtualSize) continue;
    g->text = at;
    g->end = at + in[i].Misc.VirtualSize;
  }
  DWORD n = 32768;
  WCHAR *path = room_new(n * sizeof *path);
  if (!path) { g->untold = 1; return; }
  HANDLE f = QueryFullProcessImageNameW(GetCurrentProcess(), 0, path, &n)
                 ? CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL) : INVALID_HANDLE_VALUE, map = NULL;
  room_gone(path, 0);
  LARGE_INTEGER size = {0};
  const char *m = NULL;
  if (f != INVALID_HANDLE_VALUE && GetFileSizeEx(f, &size)) map = CreateFileMappingW(f, NULL, PAGE_READONLY, 0, 0, NULL);
  if (map) m = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
  /* In memory the system has written there where the program lies now. */
  if (m && (uint64_t)size.QuadPart >= (uint64_t)head + sizeof *nt) wants = ((const IMAGE_NT_HEADERS *)(const void *)(m + head))->OptionalHeader.ImageBase;
  g->bias -= (uintptr_t)wants;
  uint64_t from = nt->FileHeader.PointerToSymbolTable, most = nt->FileHeader.NumberOfSymbols, end = from + most * sizeof(coff_symbol);
  if (m && from && end + 4 <= (uint64_t)size.QuadPart) {
    uint32_t names;
    memcpy(&names, m + end, 4);
    /* A name of eight bytes has no end there, so all go into a place of their own. */
    char *all = names < 1u << 30 && end + names <= (uint64_t)size.QuadPart && most < 1 << 24 ? room_new(names + 9 * most + 1) : NULL;
    if (all) {
      coff_table e = {(const void *)(m + from), in, nt->FileHeader.NumberOfSections, names, 0, wants};
      memcpy(all, m + end, names);
      if (names) all[names - 1] = 0;
      for (uint64_t i = 0; i < most; i++) memcpy(all + names + 9 * i, e.syms[i].brief, 8);
      if (!program_index(g, &(table){.names = all, .most = (int32_t)most, .next = coff_next, .file = &e})) room_gone(all, 0);
    }
  }
  if (m) UnmapViewOfFile(m);
  if (map) CloseHandle(map);
  if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
}
#endif
/* What somebody was given stays. There can be one replacement: the names came back. What lost the race was
 * never seen by anybody else, and goes at once. */
static const program *program_get(void) {
  const program *had = atomic_load_explicit(&g_program, memory_order_acquire);
  if (had && !had->untold) return had;
  program *g = room_new(sizeof *g);
  if (!g) return had;
  program_read(g);
  if ((!had || !g->untold) && atomic_compare_exchange_strong(&g_program, &had, g)) return g;
  if (g->starts) room_gone(g->starts, g->table_size);
#ifndef __APPLE__ /* on macOS the names are part of the loaded image */
  if (g->names) room_gone((void *)(uintptr_t)g->names, g->file_size);
#endif
  room_gone(g, sizeof *g);
  return had;
}

/* The name of the function that `a` lies in, and where that begins. NULL: not known. */
static const char *function_at(const program *g, uintptr_t a, uintptr_t *start) {
  const char *name = NULL;
  if (!g->names || a < g->text || a >= g->end || (g->stubs && a >= g->stubs)) return NULL;
  int32_t i = keys_find(g->starts, g->n, (uint32_t)(a - g->text));
  if (i >= 0) *start = g->text + (g->starts[i] >> 32);
  for (int32_t k = i; k >= 0 && g->starts[k] >> 32 == g->starts[i] >> 32; k--) {
    if ((uint32_t)g->starts[k] == NO_NAME) continue;
    const char *s = g->names + (uint32_t)g->starts[k];
    if (find(name_plain(s), "pion_") == 0) return s; /* of several for the same code Pion's own */
    if (!name) name = s;
  }
  return name;
}

/* A closure says in which function it stands, and which one it is there: `demo::run, closure 2`, and the third in that one
 * `demo::run, closure 2.3`. */
static void put_name(text *t, const program *g, const char *raw, int deep) {
  span p = name_plain(raw), pkg, types = {NULL, 0};
  if (eat(&p, "pion_clo_")) {
    /* A closure shared by several callers has a hash in place of its enclosing function. */
    if (p.n == 33 && p.s[0] == 'h' && hex_run((span){p.s + 1, 32}) == 32) {
      put(t, "a closure ");
      put_part(t, (span){p.s, 9});
      return;
    }
    size_t nth;
    span q = p.n > 9 ? (span){p.s + 9, p.n - 9} : (span){p.s, 0};
    uint32_t hash = 0;
    int32_t i = -1;
    if (hex_run(p) == 8 && p.n > 9 && p.s[8] == '_' && eat_number(&q, &nth) && !q.n) {
      for (int k = 0; k < 8; k++) hash = hash << 4 | (uint32_t)hex_of(p.s[k]);
      i = keys_find(g->hashes, g->named, hash);
    }
    if (i < 0 || g->hashes[i] >> 32 != hash || deep > 8) { put(t, "a closure"); return; }
    const char *around = g->names + (uint32_t)g->hashes[i];
    put_name(t, g, around, deep + 1);
    put(t, find(name_plain(around), "pion_clo_") ? ", closure " : ".");
    put_number(t, nth + 1, 10, 0);
    return;
  }
  span all = p, body = p, a;
  size_t out = find(body, "__pion_ol_");
  if (out < body.n) body.n = out; /* the compiler has taken a piece out of it */
  if (!eat(&body, "pion_") || !eat_package(&body, &pkg)) { put_part(t, all); return; }
  size_t i = find(body, "__mono_");
  if (i < body.n) {
    types = (span){body.s + i + 7, body.n - i - 7};
    body.n = i;
  }
  put_ident(t, pkg);
  put(t, "::");
  if (eat(&body, "fn_")) put_part(t, body);
  else if (eat(&body, "m_")) put_method(t, body);
  else if (eat(&body, "impl_")) put_impl(t, body);
  else if (eat(&body, "builtin_eq_")) { put(t, "Eq for "); put_type(t, body); put(t, "::eq"); }
  else if (eat(&body, "const_")) { a = body; put_part(t, a); }
  else put_part(t, body);
  if (types.n) put_types(t, types);
}
