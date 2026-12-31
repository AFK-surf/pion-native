/* Names in the file system, addresses, half a close and datagrams. A part of `pion_aio_test.c`, included once.
 * What is called `*_calls` waits only for itself, so that a task of `Fibers` can run it too. */
static int32_t on_path(int64_t io, int op, const char *a, const char *b, void *out) {
  return pion_aio_path(io, op, a, (int32_t)strlen(a), b, (int32_t)strlen(b), 1, out);
}
static int64_t kind_at(int64_t io, const char *a, int32_t follow) {
  int64_t st[7];
  int32_t e = pion_aio_path(io, PION_AIO_STAT, a, (int32_t)strlen(a), "", 0, follow, st);
  return e ? e : st[0];
}
/* How many names there are; `find`: also of which kind that one is. */
static int count_names(int64_t io, const char *dir, const char *find, int *kind) {
  int32_t n;
  uint8_t *all = pion_aio_list_dir(io, dir, (int32_t)strlen(dir), &n);
  if (n < 0) { CHECK(!all); return n; }
  int names = 0;
  *kind = -1;
  for (int32_t at = 0, len; at < n; at += 5 + len, names++) {
    len = all[at + 1] | all[at + 2] << 8 | all[at + 3] << 16 | all[at + 4] << 24;
    CHECK(len > 0 && at + 5 + len <= n);
    if ((size_t)len == strlen(find) && !memcmp(all + at + 5, find, (size_t)len)) *kind = all[at];
  }
  pion_aio_free(all);
  return names;
}
/* The year 1650 (Windows: 1601) or 2400. */
static int set_time(const char *name, int old) {
#ifdef _WIN32
  WCHAR w[700];
  uint64_t t = old ? 1 : UINT64_C(252139392000000000);
  CHECK(MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 700) > 0);
  HANDLE f = CreateFileW(w, FILE_WRITE_ATTRIBUTES, 7, NULL, OPEN_EXISTING, 0, NULL);
  CHECK(f != INVALID_HANDLE_VALUE);
  int bad = !SetFileTime(f, NULL, NULL, &(FILETIME){(DWORD)t, (DWORD)(t >> 32)});
  CHECK(CloseHandle(f));
  return bad;
#else
  struct timespec t[2] = {{.tv_sec = old ? -10098000000 : 13569465600}, {.tv_sec = old ? -10098000000 : 13569465600}};
  return utimensat(AT_FDCWD, name, t, 0);
#endif
}
#ifndef _WIN32
/* What a file was opened with. That something of it is missing shows only once the program starts another one, or reads what is not on the disk.
 * macOS leaves O_NONBLOCK as it is, see `settle`, and takes no notice of it for a file. */
static void opened_as(int64_t io, const char *name, int32_t direct, int32_t write) {
  int64_t f = pion_aio_open_file(io, name, (int32_t)strlen(name), direct, write);
  if (direct && f == -EINVAL) return; /* a file system without `O_DIRECT` */
  CHECK(f > 0);
  IS(fcntl(pion_aio_test_fd(f), F_GETFD), FD_CLOEXEC);
#ifdef __linux__
  int how = fcntl(pion_aio_test_fd(f), F_GETFL);
  CHECK(!(how & O_NONBLOCK));
  IS((how & O_DIRECT) != 0, direct);
#endif
  pion_aio_close(io, f);
}
#endif
static void names_calls(int64_t io) {
  static _Atomic int nth;
  char base[600], a[700], b[700], deep[700];
  int64_t st[7], now;
  int kind;
  snprintf(base, sizeof base, "%s.%d", g_path, atomic_fetch_add(&nth, 1));
  IS(kind_at(io, base, 1), -ENOENT);
  IS(on_path(io, PION_AIO_MAKE_DIR, base, "", NULL), 0);
  IS(on_path(io, PION_AIO_MAKE_DIR, base, "", NULL), -EEXIST);
  snprintf(deep, sizeof deep, "%s/one//two/three/", base);
  IS(on_path(io, PION_AIO_MAKE_DIR, deep, "", NULL), -ENOENT);
  IS(on_path(io, PION_AIO_MAKE_DIRS, deep, "", NULL), 0);
  IS(on_path(io, PION_AIO_MAKE_DIRS, deep, "", NULL), 0);
  int at = snprintf(a, sizeof a, "%s/new/", base);
  CHECK(at + 300 < (int)sizeof a);
  memset(a + at, 'x', 300); /* longer than a name may be, which the system says once `new` is there */
  a[at + 300] = 0;
  CHECK(on_path(io, PION_AIO_MAKE_DIRS, a, "", NULL) < 0);
  a[at - 1] = 0;
  on_path(io, PION_AIO_DELETE_DIR, a, "", NULL);
  IS(kind_at(io, deep, 1), 1);
  IS(count_names(io, base, "one", &kind), 1);
  IS(kind, 1);
  IS(count_names(io, deep, "", &kind), 0);
#ifdef _WIN32 /* a name that begins with what is no directory, and cannot be made */
  snprintf(a, sizeof a, "\\\\?\\%s\\four\\five\\six", base);
  IS(on_path(io, PION_AIO_MAKE_DIRS, a, "", NULL), 0);
  IS(kind_at(io, a, 1), 1);
  for (int i = 0; i < 3; i++) {
    IS(on_path(io, PION_AIO_DELETE_DIR, a, "", NULL), 0);
    *strrchr(a, '\\') = 0;
  }
#endif

  snprintf(a, sizeof a, "%s/\xc3\xa9\xe4\xb8\xad", base); /* names are UTF-8 on every system */
  snprintf(b, sizeof b, "%s/b", base);
  int64_t f = pion_aio_open_file(io, a, (int32_t)strlen(a), 0, 1);
  CHECK(f > 0);
  IS(pion_aio_write_at(io, f, 0, "12345", 5), 0);
  IS(pion_aio_stat(io, f, st), 0);
  IS(st[0], 0);
  IS(st[1], 5);
  now = (int64_t)time(NULL);
  for (int i = 2; i < 5; i++) CHECK(st[i] / 1000000000 > now - 3600 && st[i] / 1000000000 < now + 3600);
  CHECK(st[5] != 0);
  IS(st[6], 1);
  int64_t same[7];
  IS(on_path(io, PION_AIO_STAT, a, "", same), 0);
  CHECK(st[0] == same[0] && st[1] == same[1] && st[2] == same[2] && st[5] == same[5] && st[6] == same[6]);
  pion_aio_close(io, f);
  IS(pion_aio_stat(io, f, st), PION_AIO_E_CLOSED);
  for (int old = 0; old < 2; old++) { /* so far away that no number of ns reaches it, unless the file system has nearer ends */
    IS(set_time(a, old), 0);
    IS(on_path(io, PION_AIO_STAT, a, "", st), 0);
    CHECK(old ? st[2] < 0 : st[2] > now);
  }
  IS(count_names(io, base, "\xc3\xa9\xe4\xb8\xad", &kind), 2);
  IS(kind, 0);
  for (int empty = 0; empty < 2; empty++) { /* what is written anew is empty first, and counts as changed even if it was empty before */
    IS(set_time(a, 1), 0);
    f = pion_aio_open_file(io, a, (int32_t)strlen(a), 0, 1);
    CHECK(f > 0);
    IS(pion_aio_stat(io, f, st), 0);
    CHECK(st[1] == (empty ? 0 : 5) && st[2] < 0);
    pion_aio_close(io, f);
    f = pion_aio_open_file(io, a, (int32_t)strlen(a), 0, 3);
    CHECK(f > 0);
    IS(pion_aio_stat(io, f, st), 0);
    IS(st[1], 0);
#ifndef _WIN32 /* there it stays as it was if it was empty */
    CHECK(st[2] / 1000000000 > now - 3600);
#endif
    if (empty) IS(pion_aio_write_at(io, f, 0, "12345", 5), 0);
    pion_aio_close(io, f);
  }

  f = pion_aio_open_file(io, b, (int32_t)strlen(b), 0, 1);
  CHECK(f > 0);
  pion_aio_close(io, f);
  IS(on_path(io, PION_AIO_RENAME, a, b, NULL), 0); /* takes the place of what was there */
  IS(kind_at(io, a, 1), -ENOENT);
  IS(on_path(io, PION_AIO_STAT, b, "", st), 0);
  IS(st[1], 5);
  IS(on_path(io, PION_AIO_RENAME, a, b, NULL), -ENOENT);
  snprintf(a, sizeof a, "%s/b/c", base);
  IS(on_path(io, PION_AIO_MAKE_DIRS, a, "", NULL), -ENOTDIR); /* there is a file in the way */
  snprintf(a, sizeof a, "%s/b/c/d", base);
  IS(on_path(io, PION_AIO_MAKE_DIRS, a, "", NULL), -ENOTDIR);
  IS(on_path(io, PION_AIO_MAKE_DIRS, b, "", NULL), -EEXIST);
  IS(count_names(io, b, "", &kind), -ENOTDIR);

  IS(on_path(io, PION_AIO_DELETE_FILE, base, "", NULL), -EISDIR);
  IS(on_path(io, PION_AIO_DELETE_DIR, base, "", NULL), -ENOTEMPTY);
  IS(on_path(io, PION_AIO_DELETE_DIR, b, "", NULL), -ENOTDIR);
#ifndef _WIN32
  snprintf(a, sizeof a, "%s/link", base);
  for (int how = 0; how < 4; how++) opened_as(io, b, how & 1, how >> 1);
  CHECK(!symlink("one", a));
  IS(kind_at(io, a, 1), 1);
  IS(kind_at(io, a, 0), 2);
  IS(count_names(io, base, "link", &kind), 3);
  IS(kind, 2);
  IS(on_path(io, PION_AIO_DELETE_FILE, a, "", NULL), 0); /* the link, not the directory */
  CHECK(!mkfifo(a, 0600));
  IS(kind_at(io, a, 1), 3); /* and that waits for nobody */
  for (int write = 0; write < 2; write++) IS(pion_aio_open_file(io, a, (int32_t)strlen(a), 0, write), PION_AIO_E_INVALID); /* nor does this */
  IS(on_path(io, PION_AIO_DELETE_FILE, a, "", NULL), 0);
#endif
  IS(on_path(io, PION_AIO_DELETE_FILE, b, "", NULL), 0);
  IS(on_path(io, PION_AIO_DELETE_FILE, b, "", NULL), -ENOENT);
  for (int i = 0; i < 300; i++) { /* more than fits at first */
    snprintf(a, sizeof a, "%s/one/a-name-that-takes-a-little-room-%d", base, i);
    IS(on_path(io, PION_AIO_MAKE_DIR, a, "", NULL), 0);
  }
  snprintf(b, sizeof b, "%s/one", base);
  IS(count_names(io, b, "a-name-that-takes-a-little-room-299", &kind), 301);
  IS(kind, 1);
  for (int i = 0; i < 300; i++) {
    snprintf(a, sizeof a, "%s/one/a-name-that-takes-a-little-room-%d", base, i);
    IS(on_path(io, PION_AIO_DELETE_DIR, a, "", NULL), 0);
  }
  IS(on_path(io, PION_AIO_DELETE_DIR, deep, "", NULL), 0);
  snprintf(a, sizeof a, "%s/one/two", base);
  IS(on_path(io, PION_AIO_DELETE_DIR, a, "", NULL), 0);
  IS(on_path(io, PION_AIO_DELETE_DIR, b, "", NULL), 0);
  IS(on_path(io, PION_AIO_DELETE_DIR, base, "", NULL), 0);
  IS(kind_at(io, base, 1), -ENOENT);

  char *huge = calloc(1, 4097); /* a stack here may be small, and others do the same at once */
  CHECK(huge);
  memset(huge, 'x', 4096);
  IS(on_path(io, PION_AIO_MAKE_DIR, huge, "", NULL), -ENAMETOOLONG);
  IS(on_path(io, PION_AIO_RENAME, base, huge, NULL), -ENAMETOOLONG);
  IS(pion_aio_open_file(io, huge, 4096, 0, 1), -ENAMETOOLONG);
  free(huge);
  IS(on_path(io, PION_AIO_MAKE_DIR, "", "", NULL), PION_AIO_E_INVALID);
  IS(on_path(io, PION_AIO_RENAME, base, "", NULL), PION_AIO_E_INVALID);
  IS(pion_aio_path(io, PION_AIO_DELETE_FILE, "a\0b", 3, "", 0, 0, NULL), PION_AIO_E_INVALID);
  IS(on_path(io, 0, base, "", NULL), PION_AIO_E_INVALID);
  IS(on_path(io, PION_AIO_LIST, base, "", NULL), PION_AIO_E_INVALID); /* has a call of its own */
  IS(on_path(io + 1, PION_AIO_MAKE_DIR, base, "", NULL), PION_AIO_E_CLOSED);
  for (int write = 0; write < 4; write += write ? 2 : 1) {
    IS(pion_aio_open_file(io, "", 0, 0, write), PION_AIO_E_INVALID);
    IS(pion_aio_open_file(io, "a\0b", 3, 0, write), PION_AIO_E_INVALID);
    IS(pion_aio_open_file(io, a, (int32_t)strlen(a), 0, write), -ENOENT); /* what it would lie in is gone */
    IS(pion_aio_open_file(io, ".", 1, 0, write), -EISDIR);
    IS(pion_aio_open_file(io + 1, a, (int32_t)strlen(a), 0, write), PION_AIO_E_CLOSED);
  }
}

typedef struct { int64_t n[4], cut; } from_t;
static void address(int64_t *to, const char *host, int port) { IS(pion_aio_lookup(0, host, (int32_t)strlen(host), port, 0, to, 1), 1); }
static void has_text(const int64_t *a, const char *want) {
  char p[64];
  int32_t n = pion_aio_addr_text(a, p, sizeof p - 1);
  CHECK(n > 0);
  p[n] = 0;
  if (strcmp(p, want)) { fprintf(stderr, "[%s] %s, not %s\n", g_name, p, want); abort(); }
}
static int64_t udp_at(int64_t io, const char *host, int64_t *at) {
  int64_t s = pion_aio_udp_open(io, host, (int32_t)strlen(host), 0);
  if (s > 0) IS(pion_aio_addr(io, s, 0, at), 0);
  return s;
}
/* From one to the other. A busy system may drop a datagram even here, so then it is sent again: but late, or one that only took its time comes a second time, to whoever
 * waits for another one by then. */
static int32_t arrives(int64_t io, int64_t from, int64_t to, const int64_t *at, const char *p, int32_t len, char *into, int32_t room, from_t *who) {
  for (int i = 0; i < 4; i++) {
    IS(pion_aio_send_to(io, from, p, len, at, 5000), 0);
    int32_t r = pion_aio_receive_from(io, to, into, room, who, 5000);
    if (r != PION_AIO_E_TIMED_OUT) return r;
  }
  CHECK(!"a datagram that arrives");
  return 0;
}
static void address_calls(int64_t io) {
  int64_t a[4], b[4], l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  address(a, "1.2.3.4", 65535);
  has_text(a, "1.2.3.4");
  IS(a[2], 65535);
  address(a, "2001:DB8::1", 80);
  has_text(a, "2001:db8::1");
  IS(a[2], 80 | 1 << 16);
  address(a, "::ffff:1.2.3.4", 80); /* the same as without what stands before */
  address(b, "1.2.3.4", 80);
  CHECK(!memcmp(a, b, sizeof a));
  CHECK(pion_aio_lookup(0, "localhost", 9, 80, 0, a, 1) < 0);
  IS(pion_aio_lookup(0, "", 0, 80, 0, a, 1), PION_AIO_E_INVALID);
  IS(pion_aio_lookup(0, "::1", 3, 65536, 0, a, 1), PION_AIO_E_INVALID);
  int64_t many[8][4];
  int32_t n = pion_aio_lookup(io, "localhost", 9, 80, 1, many, 8);
  CHECK(n > 0 && n <= 8);
  for (int i = 0; i < n; i++) IS(many[i][2] & 65535, 80);

  int64_t c = pion_aio_connect(io, "127.0.0.1", 9, pion_aio_port(io, l), 5000), s = pion_aio_accept(io, l, 5000);
  IS_OPEN(c);
  IS_OPEN(s);
  IS(pion_aio_addr(io, c, 0, a), 0);
  IS(pion_aio_addr(io, s, 1, b), 0);
  has_text(a, "127.0.0.1");
  CHECK(!memcmp(a, b, sizeof a));
  IS(pion_aio_addr(io, c, 1, a), 0);
  IS(pion_aio_addr(io, l, 0, b), 0);
  CHECK(!memcmp(a, b, sizeof a));
  IS(a[2], pion_aio_port(io, l));
  IS(pion_aio_addr(io, io, 0, a), PION_AIO_E_CLOSED); /* no kind that has one */
  /* Half a close: the peer reads to the end, and can still answer. */
  char p[8];
  IS(pion_aio_send(io, c, "last", 4, 5000), 0);
  IS(pion_aio_shutdown_send(io, c), 0);
  IS(pion_aio_shutdown_send(io, l), PION_AIO_E_CLOSED);
  IS(pion_aio_recv(io, s, p, 8, 5000), 4);
  IS(pion_aio_recv(io, s, p, 8, 5000), 0);
  IS(pion_aio_send(io, c, "x", 1, 5000), -EPIPE);
  IS(pion_aio_send(io, s, "answer", 6, 5000), 0);
  IS(pion_aio_recv(io, c, p, 8, 5000), 6);
  pion_aio_close(io, s);
  IS(pion_aio_recv(io, c, p, 8, 5000), 0);
  pion_aio_close(io, c);
  IS(pion_aio_shutdown_send(io, c), PION_AIO_E_CLOSED);
  IS(pion_aio_addr(io, c, 1, a), PION_AIO_E_CLOSED);
  pion_aio_close(io, l);
}
static void udp_calls(int64_t io) {
  int64_t a[4], b[4], six[4];
  from_t who;
  char p[16], *big = malloc(65508), *got = malloc(65508);
  int64_t s = udp_at(io, "127.0.0.1", a), t = udp_at(io, "localhost", b);
  CHECK(s > 0 && t > 0 && big && got);
  pion_aio_close(io, t);
  CHECK((t = udp_at(io, "127.0.0.1", b)) > 0);
  CHECK(a[2] > 0 && a[2] < 65536 && a[2] != b[2]);
  IS(pion_aio_udp_open(io, "127.0.0.1", 9, (int32_t)a[2]), -EADDRINUSE);
  IS(pion_aio_receive_from(io, s, p, 16, &who, 0), PION_AIO_E_TIMED_OUT);
  IS(pion_aio_receive_from(io, s, p, 16, &who, 20), PION_AIO_E_TIMED_OUT);
  IS(arrives(io, t, s, a, "hello", 5, p, 16, &who), 5);
  CHECK(!memcmp(p, "hello", 5) && !memcmp(who.n, b, sizeof b) && !who.cut);
  IS(arrives(io, s, t, who.n, "ten bytes!", 10, p, 4, &who), 4); /* longer than the buffer */
  CHECK(!memcmp(p, "ten ", 4) && !memcmp(who.n, a, sizeof a) && who.cut == 1);
  IS(arrives(io, t, s, a, "", 0, p, 16, &who), 0);
  CHECK(!memcmp(who.n, b, sizeof b) && !who.cut);
  for (int i = 0; i < 65508; i++) big[i] = (char)(i * 7);
  IS(arrives(io, t, s, a, big, 65507, got, 65507, &who), 65507);
  CHECK(!memcmp(big, got, 65507) && !who.cut);
  IS(pion_aio_send_to(io, t, big, 65508, a, 5000), -EMSGSIZE);
  address(six, "::1", (int)a[2]);
  IS(pion_aio_send_to(io, t, "x", 1, six, 5000), -EAFNOSUPPORT);
  IS(pion_aio_receive_from(io, s, p, 0, &who, 0), PION_AIO_E_INVALID);
  IS(pion_aio_send_to(io, t, "x", -1, a, 0), PION_AIO_E_INVALID);
  IS(pion_aio_recv(io, s, p, 16, 0), PION_AIO_E_CLOSED); /* a call for connections */
  /* Nobody there: neither this call nor the next receive says so. */
  int64_t gone[4], g = udp_at(io, "127.0.0.1", gone);
  CHECK(g > 0);
  pion_aio_close(io, g);
  IS(pion_aio_send_to(io, s, "x", 1, gone, 5000), 0);
  IS(pion_aio_receive_from(io, s, p, 16, &who, 20), PION_AIO_E_TIMED_OUT);
  pion_aio_close(io, s);
  IS(pion_aio_send_to(io, s, "x", 1, a, 0), PION_AIO_E_CLOSED);
  /* One for both kinds, and whoever comes by IPv4 has an address of IPv4. */
  s = udp_at(io, "::", six);
  if (s < 0) fprintf(stderr, "[%s] no IPv6 here\n", g_name);
  else {
    address(a, "127.0.0.1", (int)(six[2] & 65535));
    IS(arrives(io, t, s, a, "four", 4, p, 16, &who), 4);
    CHECK(!memcmp(who.n, b, sizeof b));
    IS(arrives(io, s, t, who.n, "back", 4, p, 16, &who), 4);
    has_text(who.n, "127.0.0.1");
    pion_aio_close(io, s);
  }
  pion_aio_close(io, t);
  free(big);
  free(got);
}
/* The system has no memory for it: it is tried again after 1, 2 and 4 ms, or until the limit. One at a time, since that holds for
 * all who send. */
static void udp_no_memory(int64_t io) {
#ifndef _WIN32
  int64_t a[4], b[4], s = udp_at(io, "127.0.0.1", a), t = udp_at(io, "127.0.0.1", b), at = now_us();
  from_t who;
  char p[16];
  CHECK(s > 0 && t > 0);
  IS(pion_aio_test_no_memory(3), 0);
  IS(arrives(io, t, s, a, "late", 4, p, 16, &who), 4);
  CHECK(now_us() - at >= 7000);
  IS(pion_aio_test_no_memory(-1), 0);
  IS(pion_aio_send_to(io, t, "x", 1, a, 0), PION_AIO_E_TIMED_OUT);
  IS(pion_aio_send_to(io, t, "x", 1, a, 5), PION_AIO_E_TIMED_OUT);
  IS(pion_aio_test_no_memory(0), -1);
  pion_aio_close(io, s);
  pion_aio_close(io, t);
#else
  (void)io;
#endif
}
/* What is at `::` hears both kinds, so it never gets the port of an IPv4 socket, which would hear all that comes by IPv4. */
static void both_kinds(int64_t io) {
  enum { HELD = 100, TRIES = 500 };
  static uint8_t has[65536];
  int held[HELD];
  int64_t a[4], l = pion_aio_listen(io, "::", 2, 0);
  if (l < 0) return; /* no IPv6 here */
  for (int six = 0; six < 2; six++) {
    int64_t c = pion_aio_connect(io, six ? "::1" : "127.0.0.1", six ? 3 : 9, pion_aio_port(io, l), 5000), s = pion_aio_accept(io, l, 5000);
    IS_OPEN(c);
    IS_OPEN(s);
    pion_aio_close(io, c);
    pion_aio_close(io, s);
  }
  pion_aio_close(io, l);
  memset(has, 0, sizeof has);
  for (int i = 0; i < HELD; i++) {
    struct sockaddr_in four = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t n = sizeof four;
    held[i] = (int)socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(held[i] >= 0 && !bind(held[i], (struct sockaddr *)&four, n) && !getsockname(held[i], (struct sockaddr *)&four, &n));
    has[ntohs(four.sin_port)] = 1;
  }
  for (int i = 0; i < TRIES; i++) {
    int64_t s = udp_at(io, "::", a);
    CHECK(s > 0 && (a[2] & 65535) && !has[a[2] & 65535]);
    pion_aio_close(io, s);
  }
  for (int i = 0; i < HELD; i++) hang_up(held[i]);
}

/* Waits that somebody else ends: with a cancel, by closing the socket, by shutting the Io down. */
static void waits_for_one(void *v) {
  job *j = v;
  char p[8];
  from_t who;
  j->step = 1;
  j->got[0] = pion_aio_receive_from(j->io, j->a, p, 8, &who, -1);
  j->got[1] = pion_aio_receive_from(j->io, j->a, p, 8, &who, 0);
}
static void makes_one(void *v) {
  job *j = v;
  char name[600];
  snprintf(name, sizeof name, "%s.canceled", g_path);
  while (!j->step) nap(1);
  j->got[0] = on_path(j->io, PION_AIO_MAKE_DIR, name, "", NULL);
  j->got[1] = kind_at(j->io, name, 1);
}
static void *shuts_it(void *p) {
  job *j = p;
  while (!j->step) nap(1);
  IS(pion_aio_shutdown(j->io), 0);
  return NULL;
}
/* Until nobody gets a new handle of an `Io` that another thread shuts down: it says so before it closes what there is, and `l` is open until then. Many calls
 * answer `Closed` earlier, so that is no sign of it. This waits with the whole thread. */
static void until_over(int64_t io, int64_t l) { UNTIL(pion_aio_port(io, l) == PION_AIO_E_CLOSED); }
/* Whoever opens a file is not through before the `Io` is shut down: then nobody gets it, and it is closed again. */
void pion_aio_test_gap(void (*f)(int32_t));
static _Atomic int64_t g_opens_of, g_open_until;
static void is_too_late(int32_t at) { if (at == 36) until_over(atomic_load(&g_opens_of), atomic_load(&g_open_until)); }
static void opens_for_nobody(void *v) {
  job *j = v;
  j->step = 1;
  j->got[0] = pion_aio_open_file(j->io, g_path, (int32_t)strlen(g_path), 0, 1);
}
static void test_opens_too_late(void) {
#ifndef _WIN32
  int fds = 0;
#endif
  for (int i = 0; i < 3; i++) {
    int64_t io = io_open(4), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
    CHECK(l > 0);
    job j = {0};
    pthread_t t;
    atomic_store(&g_opens_of, io);
    atomic_store(&g_open_until, l);
    pion_aio_test_gap(is_too_late);
    IS(pion_aio_group_enter(io), 0);
    go(&j, io, opens_for_nobody, 0, 0);
    CHECK(!pthread_create(&t, NULL, shuts_it, &j));
    done_with(&j);
    pion_aio_group_exit();
    CHECK(!pthread_join(t, NULL));
    pion_aio_test_gap(NULL);
    IS(j.got[0], PION_AIO_E_CLOSED);
#ifndef _WIN32 /* there a thread that is over may still count */
    if (i > 1) IS(count_fds(), fds); /* a ring of the first one may be kept */
    fds = count_fds();
#endif
  }
}
static void test_names_and_datagrams(int64_t io) {
  int64_t a[4];
  names_calls(io);
  address_calls(io);
  udp_calls(io);
  udp_no_memory(io);
  both_kinds(io);
  if (g_mode == PION_AIO_SINGLE) return; /* no task runs beside another one there */
  RUN(test_opens_too_late());
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 60; i++) {
    job j = {0};
    int64_t s = udp_at(io, "127.0.0.1", a);
    CHECK(s > 0);
    go(&j, io, waits_for_one, s, 0);
    while (!j.step) nap(0);
    if (i % 3) nap(1); /* asleep, or only about to be */
    if (i & 1) pion_aio_task_cancel(j.id);
    else pion_aio_close(io, s);
    done_with(&j);
    IS(j.got[0], i & 1 ? PION_AIO_E_CANCELED : PION_AIO_E_CLOSED);
    IS(j.got[1], i & 1 ? PION_AIO_E_TIMED_OUT : PION_AIO_E_CLOSED);
    pion_aio_close(io, s);
  }
  job j = {0};
  int64_t other = io_open(4), s = udp_at(other, "127.0.0.1", a);
  IS(pion_aio_group_enter(other), 0);
  go(&j, other, waits_for_one, s, 0);
  pthread_t t;
  CHECK(!pthread_create(&t, NULL, shuts_it, &j));
  done_with(&j);
  pion_aio_group_exit();
  CHECK(!pthread_join(t, NULL));
  CHECK(j.got[0] == PION_AIO_E_CLOSED || j.got[0] == PION_AIO_E_CANCELED);
  job k = {0};
  go(&k, io, makes_one, 0, 0);
  pion_aio_task_cancel(k.id);
  k.step = 1;
  done_with(&k);
  pion_aio_group_exit();
  IS(k.got[0], PION_AIO_E_CANCELED);
  IS(k.got[1], -ENOENT); /* it was told before it began */
}
static void test_fake_names(void) {
  int64_t io = pion_aio_fake_open(NULL, 0, 4), a[4];
  int32_t n;
  IS(on_path(io, PION_AIO_MAKE_DIR, "/tmp/never", "", NULL), PION_AIO_E_INVALID);
  CHECK(!pion_aio_list_dir(io, "/tmp", 4, &n));
  IS(n, PION_AIO_E_INVALID);
  IS(pion_aio_udp_open(io, "127.0.0.1", 9, 0), PION_AIO_E_INVALID);
  int64_t c = pion_aio_fake_conn(io, -1), f = pion_aio_fake_file(io, "abc", 3, -1), st[7];
  CHECK(c > 0 && f > 0);
  IS(pion_aio_addr(io, c, 1, a), PION_AIO_E_INVALID);
  IS(pion_aio_shutdown_send(io, c), 0);
  IS(pion_aio_stat(io, f, st), 0);
  IS(st[1], 3);
  IS(pion_aio_shutdown(io), 0);
}
