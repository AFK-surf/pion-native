/* What `io.tasks()` says, and what a program prints when a signal comes (`pion_aio_tasks.h`). A part of `pion_aio_test.c`, behind
 * `pion_aio_fiber_test.h`. The text tells the functions that Pion made, which it knows by their names: here some of C are called like
 * that. */
int32_t pion_aio_test_name(const char *raw, char *to, int32_t room), pion_aio_test_code(const void *code, int32_t size, int32_t start, int32_t at);
int32_t pion_aio_test_places(void), pion_aio_test_numbers(void), pion_aio_test_backs(void), pion_aio_test_news(void);
void pion_aio_test_on_piece(void (*f)(const void *, size_t), int32_t bytes), pion_aio_test_on_switch(void (*f)(void)), pion_aio_test_on_over(void (*f)(void));
/* Without how far into each function that is. */
static char *without_offsets(char *text, int32_t n) {
  char *to = text;
  CHECK(text && n > 0);
  text[n] = 0; /* it has room for that */
  for (const char *p = text; *p;) {
    if (!strncmp(p, " +0x", 4)) p += 4 + strspn(p + 4, "0123456789abcdef");
    else *to++ = *p++;
  }
  *to = 0;
  return text;
}
static char *told(void) { /* for `free` */
  int32_t n;
  char *text = pion_aio_tasks(&n);
  return without_offsets(text, n);
}
static void is_text(const char *text, const char *want, int line) {
  if (!strcmp(text, want)) return;
  fprintf(stderr, "%s:%d [%s]: it says\n%s\nand not\n%s\n", __FILE__, line, g_name, text, want);
  test_failed();
}
#define TOLD(want) do { char *text_ = told(); is_text(text_, want, __LINE__); free(text_); } while (0)
/* The caller gives up its turn until each has come to where it waits. On other cores a thread may wake in the meantime. */
static void until_told(int64_t io, const char *want) {
  for (int i = 0;; i++) {
    char *text = told();
    int is = !strcmp(text, want);
    SAY_WHY(i == 5000, "it says\n%s\nand not\n%s\n", text, want);
    free(text);
    if (is) break;
    IS(pion_aio_sleep(io, 0), 0); /* the child of gathers may still need its first turn */
  }
  if (g_cores == 1) TOLD(want);
}
/* What these do behind their call keeps a compiler from making a jump of it, which would leave out the function. */
#define OF_PION static __attribute__((noinline)) void
OF_PION pion_pkg_test_fn_takes(fjob *j) { int64_t v; j->got = 1 + __wrap_pion_chan_recv(j->in, &v); }
OF_PION pion_pkg_test_fn_takes_soon(fjob *j) { int64_t v; j->got = 1 + __wrap_pion_chan_recv_timeout(j->in, 3600000, &v); }
OF_PION pion_pkg_test_fn_sends(fjob *j) { j->got = 1 + __wrap_pion_chan_send(j->out, 1); }
OF_PION pion_pkg_test_fn_naps(fjob *j) { j->got = pion_aio_sleep(j->io, 3600000); }
OF_PION pion_pkg_test_fn_reads(fjob *j) { char x; j->got = 1 + pion_aio_recv(j->io, j->a, &x, 1, -1); }
OF_PION pion_pkg_test_fn_locks(fjob *j) {
  int64_t v = __wrap_pion_mutex_lock(j->m);
  __wrap_pion_mutex_set_and_unlock(j->m, v + 1);
  j->got = 1;
}
OF_PION pion_pkg_test_fn_gets(fjob *j) {
  int64_t b = pion_aio_batch_open(j->io, 4, 64);
  pion_aio_done d;
  CHECK(b > 0 && pion_aio_batch_submit(b, PION_AIO_RECV, j->a, buf_of(b), 0, -1, 0, 0) > 0);
  j->got = pion_aio_batch_wait(b, &d, 1, -1);
  pion_aio_batch_close(b);
}
OF_PION pion_pkg_test_fn_gathers(fjob *j) {
  fjob k = {.f = pion_pkg_test_fn_takes, .io = j->io, .in = j->in}; /* not `*j`: whoever began that one may just write its `id` */
  IS(pion_aio_group_enter(j->io), 0);
  fgo(&k);
  pion_aio_group_exit();
  j->got = k.got;
}
OF_PION pion_pkg_test_fn_asks(fjob *j) {
  int32_t n;
  char *text = pion_aio_tasks(&n);
  j->a = (int64_t)(uintptr_t)without_offsets(text, n);
  j->got = 1;
}
/* A thread with a group of its own. */
typedef struct { fjob *j; int n; pthread_t t; } team;
OF_PION pion_pkg_test_fn_leads(team *of) {
  IS(pion_aio_group_enter(of->j->io), 0);
  for (int i = 0; i < of->n; i++) fgo(&of->j[i]);
  pion_aio_group_exit();
  of->n = 0;
}
static void *leads(void *p) { pion_pkg_test_fn_leads(p); return p; }
static void team_begins(team *of, fjob *j, int n) {
  of->j = j;
  of->n = n;
  CHECK(!pthread_create(&of->t, NULL, leads, of));
}
static void team_ends(team *of) { CHECK(!pthread_join(of->t, NULL)); }

/* Each kind of wait, the same with one core and with several. */
static void test_told(int64_t io) {
  static const char all[] =
    "\n    8  Channel::recv\n       test::takes\n"
    "\n    7  aio::Io::sleep\n       test::naps\n"
    "\n    6  Mutex::lock\n       test::locks\n"
    "\n    5  aio::Io::recv\n       test::reads\n"
    "\n    4  Channel::send\n       test::sends\n"
    "\n    3  Channel::recv_timeout\n       test::takes_soon\n"
    "\n    2  aio::Batch::wait\n       test::gets\n"
    "\n    1  aio::Io::group\n       test::gathers\n", aside[] = "\n    1  outside of any task: aio::Io::group\n       test::leads\n";
  static const struct { void (*f)(fjob *); int n; } kinds[] = {
    {pion_pkg_test_fn_takes, 7}, {pion_pkg_test_fn_naps, 6}, {pion_pkg_test_fn_locks, 6}, {pion_pkg_test_fn_reads, 5}, {pion_pkg_test_fn_sends, 4},
    {pion_pkg_test_fn_takes_soon, 3}, {pion_pkg_test_fn_gets, 2}, {pion_pkg_test_fn_gathers, 1}};
  char want[2000];
  fjob j[40], one = {.f = pion_pkg_test_fn_naps, .io = io}, asks = {.f = pion_pkg_test_fn_asks, .io = io};
  int n = 0, connections = 0, raw[7];
  chan *none = CHAN(1), *full = CHAN(1);
  lock m = {.mu = PTHREAD_MUTEX_INITIALIZER};
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), c[7];
  for (int i = 0; i < 7; i++) c[i] = pair(io, l, &raw[i]);
  team of;
  TOLD("0 tasks wait, 0 run\n");
  IS(__wrap_pion_chan_send(full, 1), 1);
  IS(pion_aio_group_enter(io), 0);
  __wrap_pion_mutex_lock(&m);
  for (size_t k = 0; k < sizeof kinds / sizeof *kinds; k++)
    for (int i = 0; i < kinds[k].n; i++, n++) {
      j[n] = (fjob){.f = kinds[k].f, .io = io, .in = none, .out = full, .m = &m};
      if (j[n].f == pion_pkg_test_fn_reads || j[n].f == pion_pkg_test_fn_gets) j[n].a = c[connections++];
      fgo(&j[n]);
    }
  IS(connections, 7);
  team_begins(&of, &one, 1);
  snprintf(want, sizeof want, "36 tasks wait, 0 run\n%s%s", all, aside);
  until_told(io, want);
  /* With one core, the caller gets its turn while all others still wait. With more it could wake somebody that waits in the kernel
   * and sees to the new task. */
  if (g_cores == 1) {
    fgo(&asks);
    pion_aio_task_wait(asks.id);
    IS(asks.got, 1);
    snprintf(want, sizeof want, "36 tasks wait, 1 runs\n\n    1  running\n       aio::Io::tasks\n       test::asks\n%s%s", all, aside);
    is_text((char *)(uintptr_t)asks.a, want, __LINE__);
    free((char *)(uintptr_t)asks.a);
  }
  for (int i = 0; i < n; i++) if (j[i].f == pion_pkg_test_fn_naps) pion_aio_task_cancel(j[i].id);
  UNTIL(one.id > 0);
  pion_aio_task_cancel(one.id);
  __wrap_pion_mutex_unlock(&m);
  for (int i = 0; i < connections; i++) hang_up(raw[i]);
  __wrap_pion_chan_close(none);
  __wrap_pion_chan_close(full);
  pion_aio_group_exit();
  team_ends(&of);
  for (int i = 0; i < n; i++) IS(j[i].got, j[i].f == pion_pkg_test_fn_naps ? PION_AIO_E_CANCELED : 1);
  TOLD("0 tasks wait, 0 run\n");
  for (int i = 0; i < connections; i++) pion_aio_close(io, c[i]);
  pion_aio_close(io, l);
  pion_rc_dec(none);
  pion_rc_dec(full);
  CHECK(!pthread_mutex_destroy(&m.mu));
}

/* When take and put are inlined, the caller goes directly to C. */
OF_PION pion_pkg_test_fn_pass(fjob *j) {
  int64_t v;
  IS(pion_aio_chan_recv(j->io, j->in, &v), 0);
  IS(pion_aio_chan_send(j->io, j->out, v), 0);
}
static void test_told_inlined(int64_t io) {
  fjob j = {.f = pion_pkg_test_fn_pass, .io = io, .in = CHAN(1), .out = CHAN(1)};
  int64_t v;
  IS(__wrap_pion_chan_send(j.out, 1), 1);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  IS(pion_aio_sleep(io, 0), 0);
  TOLD("1 task waits, 0 run\n\n    1  aio::Io::take\n       test::pass\n");
  IS(__wrap_pion_chan_send(j.in, 2), 1);
  IS(pion_aio_sleep(io, 0), 0);
  TOLD("1 task waits, 0 run\n\n    1  aio::Io::put\n       test::pass\n");
  IS(__wrap_pion_chan_recv(j.out, &v), 1);
  IS(v, 1);
  pion_aio_group_exit();
  IS(__wrap_pion_chan_recv(j.out, &v), 1);
  IS(v, 2);
  pion_rc_dec(j.in);
  pion_rc_dec(j.out);
}

/* Each of seven calls takes one way or the other. Keep all the calls on the stack. */
OF_PION pion_pkg_test_fn_right(fjob *j);
OF_PION pion_pkg_test_fn_left(fjob *j) {
  int n = (int)j->a;
  j->a >>= 1;
  if (n == 1) pion_pkg_test_fn_takes(j);
  else if (n & 1) pion_pkg_test_fn_right(j);
  else pion_pkg_test_fn_left(j);
  j->got++;
}
OF_PION pion_pkg_test_fn_right(fjob *j) {
  int n = (int)j->a;
  j->a >>= 1;
  if (n == 1) pion_pkg_test_fn_takes(j);
  else if (n & 1) pion_pkg_test_fn_right(j);
  else pion_pkg_test_fn_left(j);
  j->got += 2;
}
static void test_told_many(int64_t io) {
  fjob j[111];
  chan *c = CHAN(1);
  IS(pion_aio_group_enter(io), 0);
  /* One more each at the last four places. Those four must all come first. */
  for (int i = 0; i < 111; i++) {
    j[i] = (fjob){.f = pion_pkg_test_fn_left, .io = io, .a = 128 + (i >= 107 ? i - 4 : i), .in = c};
    fgo(&j[i]);
  }
  IS(pion_aio_sleep(io, 0), 0);
  char *text = told();
  int all = 0;
  CHECK(!strncmp(text, "111 tasks wait, 0 run\n", strlen("111 tasks wait, 0 run\n")));
  for (const char *p = text; (p = strstr(p, "  Channel::recv\n")); p += 2) {
    CHECK(p[-1] == (all < 4 ? '2' : '1'));
    all++;
  }
  IS(all, 100);
  CHECK(strstr(text, "\n    7  at 7 more places, which are left out here\n"));
  free(text);
  __wrap_pion_chan_close(c);
  pion_aio_group_exit();
  pion_rc_dec(c);
}

/* The task stops in the middle of a switch and then again while ending, under the lock of its Io. No stack may be shown
 * for it at either point; only in between are the functions there. */
static _Atomic int g_where;
static void stopped_here(void) {
  pion_aio_test_on_switch(NULL);
  g_where = 1;
  UNTIL(g_where != 1);
}
static void stopped_over(void) {
  pion_aio_test_on_over(NULL);
  g_where = 3;
  UNTIL(g_where != 3);
}
OF_PION pion_pkg_test_fn_stops(fjob *j) {
  pion_aio_test_on_switch(stopped_here);
  pion_pkg_test_fn_takes(j);
  pion_aio_test_on_over(stopped_over);
}
static void takes_one_turn(fjob *j) { j->got = 1; }
static void test_told_between(int64_t io) {
  team of;
  /* If nobody else could go on it would ask the kernel itself, without a switch. */
  fjob j[] = {{.f = pion_pkg_test_fn_stops, .io = io, .in = CHAN(1)}, {.f = takes_one_turn, .io = io}};
  g_where = 0;
  team_begins(&of, j, 2);
  UNTIL(g_where == 1);
  char *text = told();
  CHECK(strstr(text, "waiting, but the system holds up its thread") && !strstr(text, "test::takes"));
  free(text);
  g_where = 2;
  until_told(io, "1 task waits, 0 run\n\n    1  Channel::recv\n       test::takes\n       test::stops\n"
                 "\n    1  outside of any task: aio::Io::group\n       test::leads\n");
  __wrap_pion_chan_close(j[0].in);
  UNTIL(g_where == 3);
  text = told();
  CHECK(!strncmp(text, "0 tasks wait, 0 run\n", strlen("0 tasks wait, 0 run\n")) && !strstr(text, "a thread of its own"));
  free(text);
  g_where = 4;
  team_ends(&of);
  pion_rc_dec(j[0].in);
}

/* A stack goes away after the first few bytes have been copied. The same memory may already hold the next task.
 * That one is not the one that was asked about, even when its stack and closure have the same addresses. */
static struct { fjob old, next; uintptr_t at; int changed; } g_replaced;
OF_PION pion_pkg_test_fn_early(fjob *j) {
  /* With AddressSanitizer the address of a local variable may lie on its fake stack. */
  g_replaced.at = (uintptr_t)__builtin_frame_address(0);
  pion_pkg_test_fn_takes(j);
  j->got++;
}
OF_PION pion_pkg_test_fn_both(fjob *j) {
  pion_pkg_test_fn_early(j);
  pion_pkg_test_fn_naps(j);
  j->got++;
}
static void change_task(const void *from, size_t n) {
  if ((uintptr_t)from > g_replaced.at || g_replaced.at - (uintptr_t)from >= n) return;
  pion_aio_test_on_piece(NULL, 0);
  __wrap_pion_chan_close(g_replaced.old.in);
  if (g_replaced.old.f == pion_pkg_test_fn_early) {
    pion_aio_task_wait(g_replaced.old.id);
    fgo(&g_replaced.next);
  }
  IS(pion_aio_sleep(g_replaced.old.io, 0), 0);
  g_replaced.changed = 1;
}
static void test_told_gone(int64_t io, int same) {
  g_replaced.old = (fjob){.f = same ? pion_pkg_test_fn_both : pion_pkg_test_fn_early, .io = io, .in = CHAN(1)};
  g_replaced.next = (fjob){.f = pion_pkg_test_fn_naps, .io = io};
  g_replaced.changed = 0;
  IS(pion_aio_group_enter(io), 0);
  fgo(&g_replaced.old);
  IS(pion_aio_sleep(io, 0), 0);
  if (same) TOLD("1 task waits, 0 run\n\n    1  Channel::recv\n       test::takes\n       test::early\n       test::both\n");
  else TOLD("1 task waits, 0 run\n\n    1  Channel::recv\n       test::takes\n       test::early\n");
  pion_aio_test_on_piece(change_task, 64);
  if (same) { /* Same task and stack, but it went on in the middle of the copy. Only the new call may show up. */
    TOLD("1 task waits, 0 run\n\n    1  aio::Io::sleep\n       test::naps\n       test::both\n");
    pion_aio_task_cancel(g_replaced.old.id);
  } else {
    TOLD("0 tasks wait, 0 run\n");
    TOLD("1 task waits, 0 run\n\n    1  aio::Io::sleep\n       test::naps\n");
    pion_aio_task_cancel(g_replaced.next.id);
  }
  IS(g_replaced.changed, 1);
  pion_aio_group_exit();
  pion_rc_dec(g_replaced.old.in);
}
/* Instructions through which a task may have come, each time with the call ending at `at`. In an odd answer
 * the low bit stands for eight bytes that may be there for alignment. The last two never return. */
static void test_told_code(void) {
#if defined(__x86_64__) && !defined(__APPLE__)
  static const struct { char code[96]; int32_t at, has; } cases[] = {
    /* Pion on Linux */
    {"\x90\x55\x48\x89\xe5\x48\x83\xec\x30\x53\x41\x54\xe8\x00\x00\x00\x00\x41\x5c\x5b\xc9\xc3", 17, 72},
    /* Pion on Windows */
    {"\x90\x55\x53\x48\x83\xec\x40\x48\x8d\x6c\x24\x20\xe8\x00\x00\x00\x00\x48\x8d\x65\x20\x5b\x5d\xc3", 17, 80},
    /* C, no register for it */
    {"\x90\x41\x57\x53\x48\x83\xec\x28\xe8\x00\x00\x00\x00\x48\x83\xc4\x28\x5b\x41\x5f\xc3", 13, 56},
    /* C, aligned */
    {"\x90\x55\x48\x89\xe5\x48\x83\xe4\xf0\x48\x83\xec\x20\xe8\x00\x00\x00\x00\xc9\xc3", 18, 41},
    /* C of MinGW, aligned */
    {"\x90\x55\x48\x89\xe5\x57\x56\x48\x83\xe4\xf0\x48\x83\xec\x30\xe8\x00\x00\x00\x00\x48\x8d\x65\xf0\x5e\x5f\x5d\xc3", 20, 73},
    /* C of MinGW, more than a page */
    {"\x90\x53\xb8\x08\x20\x00\x00\xe8\x11\x00\x00\x00\x48\x29\xc4\xe8\x00\x00\x00\x00\x48\x81\xc4\x08\x20\x00\x00\x5b\xc3\x51\x50\x48\x3d\x00\x10\x00\x00\xc3", 20, 8209},
    /* C, each page touched in a loop */
    {"\x90\x4c\x8d\x9c\x24\x00\xb0\xff\xff\x48\x81\xec\x00\x10\x00\x00\x48\x83\x0c\x24\x00\x4c\x39\xdc\x75\xef\x48\x83\xec\x18\xe8\x00\x00\x00\x00\x48\x81\xc4\x18\x50\x00\x00\xc3", 35, 20504},
    /* behind a jump by a table */
    {"\x90\x53\x48\x83\xec\x10\x83\xff\x05\x77\x0d\xff\xe0\xe8\x00\x00\x00\x00\x48\x83\xc4\x10\x5b\xc3\x48\x83\xc4\x10\x5b\xc3", 18, 24},
    /* there, and it goes on where all others do */
    {"\x90\x53\x48\x83\xec\x10\x83\xff\x05\x77\x09\xff\xe0\xe8\x00\x00\x00\x00\xeb\x00\xe8\x00\x00\x00\x00\x0f\x0b", 18, 24},
    /* behind a call that never returns */
    {"\x90\x48\x83\xec\x18\x85\xff\x74\x07\x50\x50\xe8\x00\x00\x00\x00\xe8\x00\x00\x00\x00\x48\x83\xc4\x18\xc3", 21, 24},
    /* a loop */
    {"\x90\x53\x57\x56\xe8\x00\x00\x00\x00\x48\x83\xc4\x10\xff\xcb\x75\xf1\x5b\xc3", 9, 24},
    /* it never ends */
    {"\x90\xf3\x90\xe8\x00\x00\x00\x00\xeb\xf7", 8, 0},
    /* nothing says how much */
    {"\x90\x48\x89\xfc\xe8\x00\x00\x00\x00\x0f\x0b", 9, -1},
  };
  for (size_t i = 0; i < sizeof cases / sizeof *cases; i++)
    IS(pion_aio_test_code(cases[i].code, sizeof cases[i].code, 1, cases[i].at), cases[i].has);
  IS(pion_aio_test_code(cases[2].code, sizeof cases[2].code, 0, cases[2].at), 56); /* even without a name */
#endif
}

#ifdef __linux__
int32_t pion_aio_test_library(const void *at);
int32_t pion_aio_test_symbols(int fd, ssize_t (*reader)(int, void *, size_t, off_t));
static int g_elf_reads;
static ssize_t read_some(int fd, void *to, size_t n, off_t at) {
  /* Interrupt the second read after returning just part of the first. */
  if (++g_elf_reads == 2) { errno = EINTR; return -1; }
  return pread(fd, to, n > 1 && g_elf_reads < 8 ? n / 2 : n, at);
}
static ssize_t read_none(int fd, void *to, size_t n, off_t at) {
  (void)fd; (void)to; (void)n; (void)at;
  CHECK(++g_elf_reads < 100);
  errno = EINTR;
  return -1;
}
static void test_told_library(void) {
  char dir[] = "/tmp/aio names XXXXXX", name[128], gone[160];
  IS(pion_aio_test_symbols(-1, NULL), 1);
  g_elf_reads = 0;
  IS(pion_aio_test_symbols(-1, read_some), 1);
  CHECK(g_elf_reads > 2);
  g_elf_reads = 0;
  IS(pion_aio_test_symbols(-1, read_none), -1);
  CHECK(g_elf_reads > 1);
  CHECK(mkdtemp(dir));
  snprintf(name, sizeof name, "%s/my library", dir);
  snprintf(gone, sizeof gone, "%s (deleted)", name);
  int fd = open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
  CHECK(fd >= 0 && write(fd, "x", 1) == 1);
  IS(pion_aio_test_symbols(fd, NULL), 0); /* shorter than an ELF header: no use trying again */
  void *m = mmap(NULL, 1, PROT_READ, MAP_PRIVATE, fd, 0);
  CHECK(m != MAP_FAILED);
  close(fd);
  fd = pion_aio_test_library(m);
  char c;
  CHECK(fd >= 0 && read(fd, &c, 1) == 1 && c == 'x');
  close(fd);
  /* The kernel still shows the old mapping. What it prints for its name now exists too, but has another inode. */
  CHECK(!unlink(name));
  fd = open(gone, O_CREAT | O_EXCL | O_WRONLY, 0600);
  CHECK(fd >= 0);
  close(fd);
  IS(pion_aio_test_library(m), -1);
  CHECK(!munmap(m, 1) && !unlink(gone) && !rmdir(dir));
}
#endif
static void test_told_tables(void) {
  IS(pion_aio_test_places(), 0);
  IS(pion_aio_test_numbers(), 0);
  IS(pion_aio_test_backs(), 0);
  static const struct { const char *name, *want; } cases[] = {
    {"pion_pkg_test_fn_runs", "test::runs"},
    {"pion_pkg_test_fn_my_work", "test::my_work"},
    {"pion_clo_h6cfac7d882c3af4f99c2b100d4b68a5b", "a closure h6cfac7d8"},
    {"pion_clo_h6cfac7d882c3af4f99c2b100d4b68a5g", "a closure"},
    {"pion_clo_h6cfac7d8", "a closure"},
    {"pion_pkg_0L12__xe8_xaf_xbb_fn_read", "读::read"},
  };
  for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
    char text[200];
    int n = pion_aio_test_name(cases[i].name, text, sizeof text - 1);
    CHECK(n > 0 && n < (int)sizeof text);
    text[n] = 0;
    is_text(text, cases[i].want, __LINE__);
  }
}

/* An Io whose tasks each have a thread has no other stack to show. */
static void test_told_threads(void) {
  int64_t io = pion_aio_open(PION_AIO_THREADS, 2);
  CHECK(io > 0);
  fjob j[] = {{.f = pion_pkg_test_fn_naps, .io = io}, {.f = pion_pkg_test_fn_naps, .io = io}};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j[0]);
  TOLD("0 tasks wait, 0 run\n\n    1  a thread of its own: a debugger shows where it is\n");
  fgo(&j[1]);
  TOLD("0 tasks wait, 0 run\n\n    2  a thread each: a debugger shows where they are\n");
  for (int i = 0; i < 2; i++) pion_aio_task_cancel(j[i].id);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
}

#ifndef _WIN32
int32_t pion_aio_test_prints_to(int32_t fd);
void pion_aio_test_printer_end(void);
static void child_does(pid_t child, void (*f)(void));
static volatile sig_atomic_t g_heard;
static void heard_it(int sig, siginfo_t *info, void *at) {
  (void)info, (void)at;
  g_heard = sig;
}
/* Only this thread is told, and while it does nothing else: somebody else must be able to write it all. */
static void ask_by_signal(int fd, const char *want) {
  char text[2000];
  struct pollfd p = {.fd = fd, .events = POLLIN};
  CHECK(!raise(SIGUSR1));
  CHECK(poll(&p, 1, 5000) > 0);
  ssize_t n = read(fd, text, sizeof text - 1); /* each answer here is written in one go, less than PIPE_BUF */
  CHECK(n > 0);
  text[n] = 0;
  is_text(without_offsets(text, (int32_t)n), want, __LINE__);
}
static void asks_again(void) {
  /* This signal must not reach the parent's thread. */
  CHECK(!raise(SIGUSR1));
#ifndef __SANITIZE_THREAD__ /* the child cannot begin a thread here */
  int p[2];
  CHECK(!pipe(p));
  pion_aio_test_prints_to(p[1]);
  IS(pion_aio_print_tasks_on(SIGUSR1), 0);
  ask_by_signal(p[0], "0 tasks wait, 0 run\n\n");
  pion_aio_test_printer_end();
  close(p[0]);
  close(p[1]);
#endif
}
/* Keep the reader on its own pipe while we fill a second one. This way the signal always finds a full pipe,
 * whatever its size and however quickly the other thread answers. */
int32_t pion_aio_test_bell(int32_t fd);
static void full_bell(void) {
  int p[2];
  CHECK(!pipe(p));
  int bell = pion_aio_test_bell(p[1]);
  int flags = fcntl(bell, F_GETFL);
  CHECK(flags >= 0 && (flags & O_NONBLOCK));
  no_wait(p[1]);
  char bytes[4096] = {0};
  while (write(p[1], bytes, sizeof bytes) > 0) {}
  while (write(p[1], bytes, 1) > 0) {}
  IS(errno, EAGAIN);
  OWN_ERRNO = EDOM;
  CHECK(!raise(SIGUSR1));
  IS(errno, EDOM);
  IS(pion_aio_test_bell(bell), p[1]);
  close(p[0]);
  close(p[1]);
}
static void test_told_signal(void) {
  struct sigaction had, now, uses = {.sa_sigaction = heard_it, .sa_flags = SA_SIGINFO};
  sigset_t one, old;
  int p[2];
  sigemptyset(&one);
  sigaddset(&one, SIGUSR1);
  CHECK(!sigaction(SIGUSR1, &uses, &had));
  CHECK(!pthread_sigmask(SIG_UNBLOCK, &one, &old));
  g_heard = 0;
  IS(pion_aio_print_tasks_on(SIGUSR1), -EBUSY);
  CHECK(!raise(SIGUSR1));
  IS(g_heard, SIGUSR1);
  uses = (struct sigaction){.sa_handler = SIG_IGN};
  CHECK(!sigaction(SIGUSR1, &uses, NULL));
  IS(pion_aio_print_tasks_on(SIGUSR1), -EBUSY);
  CHECK(!sigaction(SIGUSR1, NULL, &now) && now.sa_handler == SIG_IGN);
  uses.sa_handler = SIG_DFL;
  CHECK(!sigaction(SIGUSR1, &uses, NULL));
  int invalid[] = {-1, 0, SIGKILL, SIGSTOP, SIGSEGV, SIGABRT, INT32_MAX};
  for (size_t i = 0; i < sizeof invalid / sizeof *invalid; i++) IS(pion_aio_print_tasks_on(invalid[i]), PION_AIO_E_INVALID);
  CHECK(!pipe(p));
  IS(pion_aio_test_prints_to(p[1]), 2);
  IS(pion_aio_print_tasks_on(SIGUSR1), 0);
  IS(pion_aio_print_tasks_on(SIGUSR1), 0);
  CHECK(!sigaction(SIGUSR1, NULL, &now) && (now.sa_flags & SA_RESTART) && (now.sa_flags & SA_ONSTACK));
  full_bell();
  ask_by_signal(p[0], "0 tasks wait, 0 run\n\n");
  child_does(forks(), asks_again);
  int64_t io = pion_aio_open(PION_AIO_THREADS, 2);
  CHECK(io > 0);
  fjob thread = {.f = pion_pkg_test_fn_naps, .io = io};
  IS(pion_aio_group_enter(io), 0);
  fgo(&thread);
  ask_by_signal(p[0], "0 tasks wait, 0 run\n\n    1  a thread of its own: a debugger shows where it is\n\n");
  pion_aio_task_cancel(thread.id);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
  ask_by_signal(p[0], "0 tasks wait, 0 run\n\n");
  io = pion_aio_open(PION_AIO_FIBERS, 100);
  CHECK(io > 0);
  fjob j = {.f = pion_pkg_test_fn_naps, .io = io};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  IS(pion_aio_sleep(io, 0), 0);
  for (int i = 0; i < 2; i++) {
    pion_aio_test_news();
    ask_by_signal(p[0], "1 task waits, 0 run\n\n    1  aio::Io::sleep\n       test::naps\n\n    1  outside of any task: running\n\n");
    if (i) IS(pion_aio_test_news(), 0);
  }
  pion_aio_task_cancel(j.id);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(io), 0);
  ask_by_signal(p[0], "0 tasks wait, 0 run\n\n");
  CHECK(!sigaction(SIGUSR1, &had, NULL));
  CHECK(!pthread_sigmask(SIG_SETMASK, &old, NULL));
  pion_aio_test_printer_end();
  IS(pion_aio_test_prints_to(2), p[1]);
  close(p[0]);
  close(p[1]);
}
/* Behind its tasks a thread has its signals where it had them before: on the stack that the program gave it for that, or else on its own. What the tasks had is
 * freed by then, and a signal that still came there would write over what somebody else has in that memory (`stack_ends`). */
static stack_t signals_go(void) {
  stack_t to;
  CHECK(!sigaltstack(NULL, &to));
  return to;
}
static stack_t g_task_signals;
static void asks_where(fjob *j) { (void)j; g_task_signals = signals_go(); }
static void *had_tasks(void *own) {
  stack_t had = signals_go();
  if (own && (had.ss_flags & SS_DISABLE)) { /* a sanitizer gives each thread one */
    CHECK(!sigaltstack(&(stack_t){.ss_sp = own, .ss_size = 64 << 10}, NULL));
    had = signals_go();
  }
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 1);
  CHECK(io > 0);
  for (int i = 0; i < 2; i++) {
    fjob j = {.f = asks_where, .io = io};
    IS(pion_aio_group_enter(io), 0);
    fgo(&j);
    pion_aio_group_exit();
    CHECK(!(g_task_signals.ss_flags & SS_DISABLE)); /* one that has no stack left has to say so somewhere (`out_of_stack`) */
    stack_t now = signals_go();
    if (now.ss_flags == had.ss_flags && ((now.ss_flags & SS_DISABLE) || now.ss_sp == had.ss_sp)) continue;
    fprintf(stderr, "behind its tasks a thread has its signals at %p (%d), before them it had them at %p (%d)\n", now.ss_sp, now.ss_flags, had.ss_sp, had.ss_flags);
    test_failed();
  }
  IS(pion_aio_shutdown(io), 0);
  return NULL;
}
static void test_signals_after(void) {
  static char own[64 << 10];
  for (int i = 0; i < 2; i++) {
    pthread_t t;
    CHECK(!pthread_create(&t, NULL, had_tasks, i ? own : NULL));
    CHECK(!pthread_join(t, NULL));
  }
}
#else
static void test_told_signal(void) { IS(pion_aio_print_tasks_on(10), PION_AIO_E_UNSUPPORTED); }
#define test_signals_after() ((void)0)
#endif

static void test_tasks_all(void) {
  g_cores = 1;
  RUN(test_told_threads());
  RUN(test_told_signal());
  RUN(test_signals_after());
  if (!LINUX_HAS_IT) RUN(test_told_tables());
#ifdef __linux__
  RUN(test_told_library());
#endif
  RUN(test_told_code());
#ifdef _WIN32
  static const int32_t cores[] = {1};
#else
  static const int32_t cores[] = {1, 2, 4};
#endif
  for (size_t i = 0; i < sizeof cores / sizeof *cores; i++) {
    g_cores = cores[i];
    int64_t io = pion_aio_open(PION_AIO_FIBERS, 10000);
    CHECK(io > 0);
    RUN(test_told(io));
    if (g_cores == 1) {
      RUN(test_told_inlined(io));
      RUN(test_told_many(io));
      RUN(test_told_between(io));
      RUN(test_told_gone(io, 0));
      RUN(test_told_gone(io, 1));
    }
    IS(pion_aio_shutdown(io), 0);
  }
  no_stacks();
  g_cores = 1;
}
