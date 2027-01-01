/* What the tests ask about the names of functions and the calls of a task. Part of `pion_aio_tasks.h`, for the tests alone. */
#ifdef __linux__
int32_t pion_aio_test_library(const void *at) { return elf_library((uintptr_t)at); }
/* With a different main program this same file would be the library. 1: names, 0: none, -1: try again. */
int32_t pion_aio_test_symbols(int fd, ssize_t (*reader)(int, void *, size_t, off_t)) {
  program g = {0};
  t_elf_pread = reader;
  if (fd < 0) elf_read(&g, 0);
  else elf_load(&g, fd, 1);
  t_elf_pread = NULL;
  if (!g.names) return g.untold ? -1 : 0;
  room_gone(g.starts, g.table_size);
  room_gone((void *)(uintptr_t)g.names, g.file_size);
  return 1;
}
#endif
/* A name made of continuation bytes must not take a byte off the preceding line. */
int32_t pion_aio_test_places(void) {
  char raw[NAME_MOST + 1], out[NAME_MOST + 1];
  memset(raw, 0x80, NAME_MOST);
  raw[NAME_MOST] = 0;
  uint64_t at = 0;
  program g = {.names = raw, .starts = &at, .n = 1, .end = 16};
  text t = {out + 1, out + sizeof out, 0};
  out[0] = ' ';
  put_function(&t, &g, 4, 1);
  if (t.at != out + 4 || memcmp(out, " ...", 4)) return 1;
#ifdef FIBERS
  /* BLR x1 (TLS), BLR x9 (the task), B (fiber_done), BLR x0 in the next function. */
  uint32_t code[] = {0xd63f0020, 0xd63f0120, 0x14000000, 0xd63f0000};
  g = (program){.text = (uintptr_t)code};
  if (last_blr(&g, 0, sizeof code) != 8 || last_blr(&g, 4, sizeof code) != 8) return 2;
  code[2] = 0xd65f03c0; /* ret */
  if (last_blr(&g, 0, sizeof code) != 8) return 3;
  at = UINT64_C(4) << 32;
  g.starts = &at;
  g.n = 1;
  if (last_blr(&g, 0, sizeof code) != 4) return 4;
#endif
  return 0;
}
/* What a function is called in the text, up to `room` bytes: so many. */
int32_t pion_aio_test_name(const char *raw, char *to, int32_t room) {
  const program *g = program_get();
  text t = {to, to + room, 0};
  if (!g) return -1;
  put_name(&t, g, raw, 0);
  return (int32_t)(t.at - to);
}
/* So much has a function on the stack at `at` that begins at `start`, both from `code` on. 0 for `start`: that is not known. -1: it cannot be
 * told. -2: nobody reads code here. */
int32_t pion_aio_test_code(const void *code, int32_t size, int32_t start, int32_t at) {
#if defined(FIBERS) && READS_CODE
  program g = {.text = (uintptr_t)code, .end = (uintptr_t)code + (uint32_t)size};
  back b = {.at = (uint32_t)at, .start = (uint32_t)start};
  listing *l = room_new(sizeof *l);
  if (!l) return -2;
  l->g = &g;
  back_has(l, &b);
  room_gone(l, sizeof *l);
  return b.has == NOT_KNOWN ? -1 : b.has;
#else
  (void)code, (void)size, (void)start, (void)at;
  return -2;
#endif
}
/* As many as are kept, half of which would like to lie at one place, and the others at another: each is found again. With one more only that one is
 * there. 0, or what was wrong. */
int32_t pion_aio_test_backs(void) {
#ifdef FIBERS
  listing *l = room_new(sizeof *l);
  int32_t wrong = 0;
  if (!l) return -1;
  for (int32_t i = 0; i < BACKS / 2; i++) back_new(l, (uint32_t)(i / 2 + 1) * 4097, i & 1)->has = i;
  for (int32_t i = 0; i < BACKS / 2; i++) {
    const back *b = back_at(l, (uint32_t)(i / 2 + 1) * 4097, i & 1);
    if (!b->at || b->has != i) wrong |= 1;
  }
  back_new(l, 1, 0);
  if (!back_at(l, 1, 0)->at) wrong |= 2;
  if (back_at(l, 4097, 0)->at || back_at(l, 4097, 1)->at) wrong |= 4;
  room_gone(l, sizeof *l);
  return wrong;
#else
  return 0;
#endif
}
#ifndef _WIN32
int32_t pion_aio_test_bell(int32_t fd) { return atomic_exchange(&g_bell, fd); }
int32_t pion_aio_test_prints_to(int32_t fd) { return atomic_exchange(&g_prints_to, fd); }
/* Takes away the thread that prints, and what it has. The signal is the test's own affair. */
void pion_aio_test_printer_end(void) {
  mu_lock(&g_table_lock);
  listing *l = g_printer;
  g_printer = NULL;
  mu_unlock(&g_table_lock);
  if (!l) return;
  close(l->bell.in);
  l->bell.in = -1;
  while (atomic_load(&g_bell) >= 0) usleep(100);
  printer_gone(l);
}
#endif
