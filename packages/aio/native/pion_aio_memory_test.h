/* One allocation of the library after the other finds no memory, while a program does each thing once with an `Io` of its own. Whoever is hit
 * says so, with an error that is `busy()`, or does without. Nothing crashes or hangs, nothing stays behind, and the next `Io` is like any other.
 * What has no way to say so ends the program with words for it, as Pion's own runtime does (`test_memory_ends`). */
static struct { _Atomic int32_t lacks, others; } g_scarce; /* so many calls said that something is missing, and so many anything else */
static int64_t m_got(int64_t got) {
  if (got < 0) atomic_fetch_add(got == -ENOMEM || got == -EAGAIN || got == -ENFILE ? &g_scarce.lacks : &g_scarce.others, 1);
  return got;
}
typedef struct m_task { void (*f)(struct m_task *); int64_t io, l, id; int32_t port; _Atomic int32_t ran; } m_task;
static void m_run(void *p) { m_task *t = p; t->f(t); t->ran = 1; pion_aio_task_end(); }
enum { M_LONG = 20000 };
/* The two ends of a connection. Each waits for the other one: so whoever gives up lets go of what it has. */
static void m_answers(m_task *t) {
  char p[8];
  int64_t c = m_got(pion_aio_accept(t->io, t->l, M_LONG)), n;
  if (c < 0) { pion_aio_close(t->io, t->l); return; }
  if ((n = m_got(pion_aio_recv(t->io, c, p, sizeof p, M_LONG))) > 0) m_got(pion_aio_send(t->io, c, p, (int32_t)n, M_LONG));
  pion_aio_close(t->io, c);
}
static void m_asks(m_task *t) {
  char p[8];
  m_got(pion_aio_sleep(t->io, 1)); /* the other one waits by now */
  int64_t c = m_got(pion_aio_connect(t->io, "127.0.0.1", 9, t->port, M_LONG));
  if (c < 0) { pion_aio_close(t->io, t->l); return; }
  if (!m_got(pion_aio_send(t->io, c, "hello", 5, M_LONG))) m_got(pion_aio_recv(t->io, c, p, sizeof p, M_LONG));
  pion_aio_close(t->io, c);
}
static void m_outside(void *p) { ++*(int *)p; }
static void m_files(int64_t io) { /* and what else needs no second one */
  char p[700], text[sizeof g_path + 8];
  int64_t out[8], v = 0, u = m_got(pion_aio_udp_open(io, "127.0.0.1", 9, 0));
  if (u > 0) {
    IS(pion_aio_addr(io, u, 0, out), 0);
    if (!m_got(pion_aio_send_to(io, u, "x", 1, out, M_LONG))) m_got(pion_aio_receive_from(io, u, p, 4, out, M_LONG));
    pion_aio_close(io, u);
  }
  m_got(pion_aio_lookup(io, "localhost", 9, 80, 1, p, 4));
  int64_t f = m_got(pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 0, 1));
  if (f > 0) {
    m_got(pion_aio_write_at(io, f, 0, "hello", 5));
    m_got(pion_aio_read_at(io, f, 0, p, 5));
    m_got(pion_aio_stat(io, f, out));
    pion_aio_close_file(io, f);
  }
  snprintf(text, sizeof text, "%s.d/a", g_path);
  int32_t n = (int32_t)strlen(text);
  m_got(pion_aio_path(io, PION_AIO_MAKE_DIRS, text, n, NULL, 0, 0, NULL));
  void *list = pion_aio_list_dir(io, text, n - 2, &v);
  m_got(v);
  pion_aio_free(list);
  for (int i = 0; i < 2; i++) while (pion_aio_path(io, PION_AIO_DELETE_DIR, text, n - 2 * i, NULL, 0, 0, NULL) == -ENOMEM) {} /* only once is there none */
  int runs = 0;
  int64_t cell = (int64_t)(uintptr_t)&runs;
  pion_aio_blocking((void *)(uintptr_t)m_outside, &cell);
  IS(runs, 1);
}
static void m_batch(int64_t io, int64_t l) {
  pion_aio_done d;
  int64_t c = 0, s = 0, h, b = m_got(pion_aio_batch_open(io, 6, 256));
  if (b < 0) return;
  m_got(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 1, 1));
  int under_way = m_got(pion_aio_batch_submit(b, PION_AIO_ACCEPT, l, 0, 0, 0, 0, 2)) > 0 && m_got(pion_aio_batch_connect(b, "127.0.0.1", 9, pion_aio_port(io, l), 3)) > 0;
  for (int left = 1 + 2 * under_way; left && m_got(pion_aio_batch_wait(b, &d, 1, M_LONG)) > 0; left--)
    if (m_got(d.res) >= 0 && d.made) *(d.tag == 2 ? &s : &c) = d.made;
  if (c && s && m_got(pion_aio_batch_submit(b, PION_AIO_RECV_ALL, s, 0, 0, 0, 0, 4)) > 0 && (h = m_got(pion_aio_batch_buf(b))) > 0) {
    under_way = m_got(pion_aio_batch_submit(b, PION_AIO_SEND, c, h, 0, 5, 0, 5)) > 0;
    for (int left = 2 * under_way; left && m_got(pion_aio_batch_wait(b, &d, 1, M_LONG)) > 0; left--) {
      m_got(d.res);
      if (d.buf) pion_aio_batch_free(b, d.buf);
    }
  }
  pion_aio_batch_waker(b);
  m_got(pion_aio_batch_wake(b));
  m_got(pion_aio_batch_wait(b, &d, 1, 0));
  pion_aio_batch_close(b);
  if (c) pion_aio_close(io, c);
  if (s) pion_aio_close(io, s);
}
static void m_naps(m_task *t) { m_got(pion_aio_sleep(t->io, 1)); }
static void m_alone(m_task *t) { /* and with a group of its own in the one that it is in */
  m_task k = {.f = m_naps, .io = t->io};
  m_files(t->io);
  if (m_got(pion_aio_group_enter(t->io)) < 0) return;
  k.id = m_got(pion_aio_task_start(t->io, (void *)(uintptr_t)m_run, &k, NULL, 1));
  pion_aio_group_exit();
  IS(k.ran, k.id > 0);
}
static void m_all(int32_t as) {
  int64_t len = 0, io = m_got(pion_aio_open(as, 20)), l = io < 0 ? io : m_got(pion_aio_listen(io, "127.0.0.1", 9, 0));
  if (io < 0) return;
  m_files(io);
  if (l > 0) m_batch(io, l);
  if (l > 0 && !m_got(pion_aio_group_enter(io))) {
    m_task t[3] = {{.f = m_answers}, {.f = m_asks}, {.f = m_alone}};
    for (int i = 0; i < 3; i++) {
      t[i].io = io;
      t[i].l = l;
      t[i].port = pion_aio_port(io, l);
    }
    for (int i = 0; i < 3; i++)
      if ((t[i].id = m_got(pion_aio_task_start(io, (void *)(uintptr_t)m_run, &t[i], NULL, 0))) < 0) pion_aio_close(io, l);
    pion_aio_free(pion_aio_tasks(&len));
    pion_aio_group_exit();
    for (int i = 0; i < 3; i++) IS(t[i].ran, t[i].id > 0);
  }
  IS(pion_aio_shutdown(io), 0);
}
static void test_memory(int32_t as) {
  int fds = count_fds(), handles = pion_aio_test_open_handles(), finds = 0;
  for (int behind = 0; !finds; behind++) {
    g_scarce.lacks = g_scarce.others = 0;
    pion_aio_test_no_room(behind);
    m_all(as);
    finds = pion_aio_test_no_room(-1) >= 0; /* it takes no more than so many */
    int as_it_should = finds ? !g_scarce.lacks && !g_scarce.others : !g_scarce.others || g_scarce.lacks;
    if (!as_it_should || getenv("SHOW_ROOM")) fprintf(stderr, "behind %d, %s: %d calls lacked something, %d said anything else\n", behind, finds ? "none" : pion_aio_test_no_room_at(), g_scarce.lacks, g_scarce.others);
    CHECK(as_it_should);
#ifdef FIBERS
    no_stacks(); /* so the next round needs memory for its own. And the thread that gives them back ends, which has handles of its own on Windows */
#endif
    left_nothing(handles, fds);
  }
}
#if defined(FIBERS) && !defined(_WIN32)
/* No room, for memory or in an epoll set, while a task waits for its batch: what it asked for comes all the same, and a close goes on until the file is done with. Given up
 * there, a batch, its buffers, the file and the `Io` stayed open for good, and one with a ring failed ever after. */
enum { M_EACH = -2 };
static struct { void (*what)(fjob *); int64_t io; int32_t in_set, behind, left; } g_lack;
static int32_t m_lacks(int32_t behind) {
#ifdef __linux__
  if (g_lack.in_set) return pion_aio_test_set_full(behind);
#endif
  return pion_aio_test_no_room(behind);
}
static void m_waits_for_it(fjob *j) {
  pion_aio_done d;
  int64_t b = pion_aio_batch_open(j->io, 2, 64);
  CHECK(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 1, 7) > 0);
  m_lacks(g_lack.behind);
  IS(pion_aio_batch_wait(b, &d, 1, M_LONG), 1);
  g_lack.left = m_lacks(-1);
  IS(d.tag, 7);
  pion_aio_batch_close(b);
}
static void m_closes_it(fjob *j) {
  enum { LONG = 32 << 20 }; /* that takes some ms, and what nobody has begun yet would only be canceled */
  int64_t f = pion_aio_open_file(j->io, g_path, (int32_t)strlen(g_path), 0, 1), b = pion_aio_batch_open(j->io, 1, LONG);
  CHECK(pion_aio_batch_submit(b, PION_AIO_WRITE, f, buf_of(b), 0, LONG, 0, 0) > 0);
  IS(pion_aio_sleep(j->io, 1), 0);
  m_lacks(g_lack.behind);
  pion_aio_batch_close(b);
  g_lack.left = m_lacks(-1);
  pion_aio_close_file(j->io, f);
}
/* As long as there is none the others of its thread have their turn between two looks, also with nobody to take them over. One of them gives the room back. */
static void m_gives_it_back(fjob *j) {
  while (!j->got) IS(pion_aio_sleep(j->io, 1), 0);
  IS(pion_aio_sleep(j->io, 3), 0);
  IS(m_lacks(-1), M_EACH);
  j->got = 2;
  IS(pion_aio_batch_wake(j->a), 0);
}
static void m_lets_others(fjob *j) {
  pion_aio_done d;
  fjob other = {.f = m_gives_it_back, .io = g_lack.io, .a = pion_aio_batch_open(j->io, 1, 64)};
  pion_aio_batch_waker(other.a);
  pion_aio_test_takes(0);
  fgo(&other);
  IS(pion_aio_sleep(j->io, 1), 0); /* it has begun, which takes memory */
  m_lacks(M_EACH);
  other.got = 1;
  IS(pion_aio_batch_wait(other.a, &d, 1, M_LONG), 0);
  IS(other.got, 2);
  pion_aio_test_takes(1);
  pion_aio_batch_close(other.a);
  g_lack.left = 0;
}
/* Any other error the program hears of, each time: here what tells of the batch is gone, and a task that only looked at it would wait for good. */
static void m_hears_of_it(fjob *j) {
  pion_aio_done d;
  int low[8];
  (void)j;
  for (int i = 0; i < 8; i++) CHECK((low[i] = dup(2)) >= 0);
  int64_t io = pion_aio_open(PION_AIO_THREADS, 1), b = pion_aio_batch_open(io, 1, 64);
  pion_aio_batch_waker(b);
  int fd = pion_aio_test_batch_fd(b), kept = dup(fd);
  CHECK(kept >= 0);
  for (int i = 0; i < 8; i++) CHECK(!close(low[i])); /* so nobody gets its number meanwhile */
  CHECK(!close(fd));
  for (int i = 0; i < 3; i++) IS(pion_aio_batch_wait(b, &d, 1, M_LONG), -EBADF);
  CHECK(dup2(kept, fd) == fd && !close(kept));
  IS(pion_aio_batch_wake(b), 0);
  IS(pion_aio_batch_wait(b, &d, 1, M_LONG), 0);
  pion_aio_batch_close(b);
  IS(pion_aio_shutdown(io), 0);
  g_lack.left = 0;
}
#ifdef __linux__
/* And where it is the thread's own epoll set that failed the batch goes on, with its ring. */
static void m_blames_no_ring(fjob *j) {
  pion_aio_done d;
  int64_t b = pion_aio_batch_open(j->io, 1, 64);
  CHECK(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 20, 7) > 0);
  pion_aio_test_set_says(-EBADF);
  pion_aio_test_set_full(0);
  int32_t r = pion_aio_batch_wait(b, &d, 1, M_LONG);
  if (pion_aio_test_set_full(-1) < 0) { /* not where the tasks of a thread wait by a ring */
    IS(r, -EBADF);
    r = pion_aio_batch_wait(b, &d, 1, M_LONG);
  }
  pion_aio_test_set_says(-ENOSPC);
  IS(r, 1);
  IS(d.tag, 7);
  pion_aio_batch_close(b);
  g_lack.left = 0;
}
#endif
/* With `Auto` the others leave the thread of a task with a batch before it waits, which it then does as a thread without tasks. Not while the task has a group of another `Io` open. */
static void m_within(fjob *j) {
  g_lack.io = pion_aio_open(PION_AIO_FIBERS, 1);
  IS(pion_aio_group_enter(g_lack.io), 0);
  g_lack.what(j);
  pion_aio_group_exit();
  IS(pion_aio_shutdown(g_lack.io), 0);
}
static void m_rounds(int32_t as, void (*what)(fjob *)) {
  int fds = count_fds(), handles = pion_aio_test_open_handles();
  g_lack.what = what;
  for (g_lack.left = -1, g_lack.behind = 0; g_lack.left < 0; g_lack.behind++) {
    fjob j = {.f = m_within, .io = pion_aio_open(as, 10)}; /* of its own: the thread of another one has that room already */
    IS(pion_aio_group_enter(j.io), 0);
    fgo(&j);
    pion_aio_group_exit();
    IS(pion_aio_shutdown(j.io), 0);
    left_nothing(handles, fds);
  }
}
static void test_memory_batch(int32_t as) {
#ifdef __linux__
  enum { LACKS = 2 };
#else
  enum { LACKS = 1 }; /* there are no such sets */
#endif
  for (g_lack.in_set = 0; g_lack.in_set < LACKS; g_lack.in_set++) { m_rounds(as, m_waits_for_it); m_rounds(as, m_closes_it); m_rounds(as, m_lets_others); }
  cut_file(0);
}
static void test_batch_untold(int32_t as) {
  m_rounds(as, m_hears_of_it);
#ifdef __linux__
  m_rounds(as, m_blames_no_ring);
#endif
}
#endif
#if defined(FIBERS) && !defined(__SANITIZE_THREAD__) && !defined(_WIN32)
static void m_locks(fjob *j) { /* one after the other: first what tests before this one let go of is used up (`shard.spare`) */
  static lock m[1 << 16];
  (void)j;
  for (size_t i = 0; i < sizeof m / sizeof *m; i++) { m[i] = (lock){.mu = PTHREAD_MUTEX_INITIALIZER}; __wrap_pion_mutex_lock(&m[i]); }
}
static void m_has_its_own(fjob *j) { (void)j; OWN_OF(0, own_plain); }
#ifdef __APPLE__
static void m_waits(void) { /* for a value, as before macOS 14.4: only there a thread needs a bed */
  int64_t v;
  chan *c = CHAN(1);
  pion_aio_test_words(0);
  pion_aio_test_no_room(0);
  __wrap_pion_chan_recv_timeout(c, 1, &v);
}
#endif
static void (*g_wants)(fjob *j);
static void m_in_a_task(void) {
  fjob j = {.f = g_wants, .io = pion_aio_open(PION_AIO_FIBERS, 1)};
  if (pion_aio_group_enter(j.io)) return;
  fgo(&j);
  pion_aio_test_no_room(0);
  pion_aio_group_exit();
}
static void test_memory_ends(void) {
  void (*const how[])(fjob *) = {m_locks, m_has_its_own};
  for (int i = 0; i < 2; i++) { g_wants = how[i]; ends_with(m_in_a_task, "aio: out of memory"); }
#ifdef __APPLE__
  ends_with(m_waits, "panic: out of memory");
#endif
}
#elif !defined(_WIN32)
static void test_memory_ends(void) {}
#endif
