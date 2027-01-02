/* The rings that threads keep for their next group or batch: few are opened, and none stays for long. A part of
 * `pion_aio_test.c`, Linux only. */
int32_t pion_aio_test_rings(void), pion_aio_test_rings_kept(void), pion_aio_test_rings_unused(int32_t most),
    pion_aio_test_give_way(int32_t err), pion_aio_test_watching(void), pion_aio_test_area_try(void);
void pion_aio_test_as_child(int32_t yes);
typedef struct { int32_t opened; int64_t at; } rings;
static rings rings_now(void) {
  int64_t at = now_us();
  pion_aio_test_rings_back();
  return (rings){pion_aio_test_rings(), at};
}
/* `stall_watch` closes one that lay there for a second, and a busy machine may hold up a thread for that long. */
static void few_rings(rings before, int32_t most) {
  int64_t s = (now_us() - before.at) / 1000000;
  int32_t n = pion_aio_test_rings() - before.opened;
  if (n > most * (1 + s)) fprintf(stderr, "%d rings were opened within %lld s, not %d\n", n, (long long)s, most);
  CHECK(n <= most * (1 + s));
}
static void rests(fjob *j) { IS(pion_aio_sleep(j->io, j->a), 0); }
static void one_group(int64_t io, int64_t ms) { /* negative: of nobody */
  fjob j = {.f = rests, .io = io, .a = ms};
  IS(pion_aio_group_enter(io), 0);
  if (ms >= 0) fgo(&j);
  pion_aio_group_exit();
}
/* All that one can have under way as it closes: a standing receive that has got something, an accept, and in a task the wait
 * for its cancel. Tells whether the kernel had buffers of it, see `lends`. */
static int one_batch(int64_t io, int64_t l, int32_t ops) {
  int raw, n = 1;
  int64_t c = pair(io, l, &raw), b = pion_aio_batch_open(io, ops, 64);
  CHECK(b > 0 && all_of(b, c, 1) > 0);
  CHECK(pion_aio_batch_submit(b, PION_AIO_ACCEPT, l, 0, 0, 0, 0, 2) > 0);
  CHECK(put(raw, "hello", 5) == 5);
  pion_aio_done d = one(b);
  char p[5];
  CHECK(d.tag == 1 && d.res == 5 && pion_aio_batch_copy_out(b, d.buf, 0, p, 5) >= 0 && !memcmp(p, "hello", 5));
  IS(pion_aio_batch_wait(b, &d, 1, 1), 0);
  while (pion_aio_batch_buf(b) > 0) n++;
  pion_aio_batch_close(b);
  pion_aio_close(io, c);
  hang_up(raw);
  return n < ops;
}
static void *many_groups(void *p) {
  fjob *j = p;
  for (int i = 0; i < TIMES(100, 40); i++) one_group(j->io, i % 3 ? i % 3 - 2 : i % 20 == 0);
  return NULL;
}
static const int32_t g_sizes[] = {2, 100, 8, 3000};
static void many_batches(fjob *j) { /* one with a ring that had buffers before lends its own as well as the first one */
  int lent = one_batch(j->io, j->a, 4);
  for (int i = 0; i < 40; i++) IS(one_batch(j->io, j->a, g_sizes[i % 4]), lent);
}
/* What waits in all rings of this program, as the kernel tells it; -1: this one does not. */
static int waits_in_rings(void) {
  DIR *d = opendir("/proc/self/fd");
  int all = 0, told = 0;
  CHECK(d);
  for (struct dirent *e; (e = readdir(d));) {
    char path[300], to[64] = {0}, line[256];
    snprintf(path, sizeof path, "/proc/self/fd/%s", e->d_name);
    if (readlink(path, to, sizeof to - 1) < 0 || !strstr(to, "io_uring")) continue;
    snprintf(path, sizeof path, "/proc/self/fdinfo/%s", e->d_name);
    FILE *f = fopen(path, "r");
    for (int in = 0; f && fgets(line, sizeof line, f);) {
      if (!strncmp(line, "PollList:", 9)) in = told = 1;
      else if (in && !strncmp(line, "  op=", 5)) all++;
      else in = 0;
    }
    if (f) fclose(f);
  }
  closedir(d);
  return told ? all : -1;
}
/* Nor of one that several tasks used, each of which has a descriptor of its own that ends its wait. */
static void waits_for_nothing(fjob *j) {
  pion_aio_done d;
  IS(pion_aio_batch_wait(j->a, &d, 1, 1), 0);
}
static void several_wait(int64_t io, int64_t l) {
  pion_aio_test_rings_back();
  fjob j = {.f = waits_for_nothing, .io = io, .a = pion_aio_batch_open(io, 4, 64)};
  CHECK(j.a > 0 && pion_aio_batch_submit(j.a, PION_AIO_ACCEPT, l, 0, 0, 0, 0, 1) > 0);
  for (int i = 0; i < 3; i++) {
    IS(pion_aio_group_enter(io), 0);
    fgo(&j);
    pion_aio_group_exit();
  }
  pion_aio_batch_close(j.a);
  int32_t kept = pion_aio_test_rings_kept(); /* first, as in `test_rings_few` */
  CHECK(waits_in_rings() <= kept);
}
/* One group or batch after the other needs one ring, not one each: the kernel frees those that are closed much later than a
 * program can open them, and that takes the memory of the whole machine. A thread that the system holds up for some 40 ms would
 * lose its tasks to another one, which has to open a ring for them and those of their batches anew: so nobody takes over here. */
static void test_rings_few(int mode, int32_t cores) {
  g_cores = cores;
  pion_aio_test_takes(0);
  int64_t io = pion_aio_open(mode, 100), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  fjob j = {.f = many_batches, .io = io, .a = l};
  pthread_t t[8];
  CHECK(io > 0 && l > 0);
  if (mode == PION_AIO_FIBERS) {
    rings before = rings_now();
    many_groups(&j);
    few_rings(before, 1 + (cores > 1)); /* and the one of the hired thread */
    before = rings_now();
    for (int i = 0; i < 8; i++) CHECK(!pthread_create(&t[i], NULL, many_groups, &j));
    for (int i = 0; i < 8; i++) CHECK(!pthread_join(t[i], NULL));
    few_rings(before, 8);
    /* The kernel tells tasks in another way what came, so a batch does not take theirs. */
    before = rings_now();
    one_group(io, -1);
    one_batch(io, l, 8);
    CHECK(pion_aio_test_rings() - before.opened > 1);
  }
  /* A small one is no use for a large batch, but the other way round. */
  rings before = rings_now();
  many_batches(&j);
  few_rings(before, 3);
  CHECK(pion_aio_test_rings() - before.opened > 1);
  before = rings_now();
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_group_exit();
  few_rings(before, 3 + 1 + (cores > 1));
  /* Nothing of a batch that is over is left in its ring. How many are kept is asked first: `stall_watch` may close some at any moment. */
  int32_t kept = pion_aio_test_rings_kept();
  CHECK(waits_in_rings() <= kept + (cores > 1));
  if (mode == PION_AIO_FIBERS && cores == 1) several_wait(io, l);
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_test_rings_kept(), 0);
  pion_aio_test_takes(1);
  g_cores = 1;
}
static void *group_and_batch(void *p) {
  fjob *j = p;
  one_group(j->io, 0);
  one_batch(j->io, j->a, 8);
  j->got = 1;
  while (j->limit && !j->id) nap(1);
  return NULL;
}
static void test_rings_given_back(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 100), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  fjob j = {.io = io, .a = l};
  pthread_t t;
  CHECK(io > 0 && l > 0);
  /* With their thread. */
  pion_aio_test_rings_back();
  CHECK(!pthread_create(&t, NULL, group_and_batch, &j) && !pthread_join(t, NULL));
  IS(pion_aio_test_rings_kept(), 0);
  /* What nobody needed from one look to the next, though the thread sleeps elsewhere. `stall_watch` may look between ours. */
  int stayed = 0;
  for (int i = 0; i < 20 && !stayed; i++) {
    one_group(io, 0);
    pion_aio_test_rings_unused(1);
    stayed = pion_aio_test_rings_kept();
  }
  IS(stayed, 1);
  pion_aio_test_rings_unused(1);
  IS(pion_aio_test_rings_kept(), 0);
  /* But not more of them at once than the kernel can free in time. */
  enum { MANY = 40, MOST = 35 };
  int64_t b[MANY];
  int32_t left = 0;
  for (int i = 0; i < 20 && left != MANY - MOST; i++) {
    for (int n = 0; n < MANY; n++) CHECK((b[n] = pion_aio_batch_open(io, 4, 64)) > 0);
    for (int n = 0; n < MANY; n++) pion_aio_batch_close(b[n]);
    for (int n = 0; n < 2; n++) pion_aio_test_rings_unused(MOST);
    left = pion_aio_test_rings_kept();
  }
  IS(left, MANY - MOST);
  /* `stall_watch` does it by itself: for a ring alone too, and again after it had nothing left to look at. */
  for (; pion_aio_test_watching(); nap(1)) pion_aio_test_look();
  one_batch(io, l, 8);
  for (; pion_aio_test_rings_kept(); nap(1)) pion_aio_test_look();
  /* With the last `Io`, those of other threads too. */
  j = (fjob){.io = io, .a = l, .limit = 1};
  CHECK(!pthread_create(&t, NULL, group_and_batch, &j));
  while (!j.got) nap(1);
  one_group(io, 0);
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_test_rings_kept(), 0);
  j.id = 1;
  CHECK(!pthread_join(t, NULL));
}
/* ---- With no descriptor left ---- */
static struct {
  int fd[4096], n;
  struct rlimit had;
} g_full;
static void fill(void) { /* every number that this process may still use */
  int fd = open("/dev/null", O_RDWR | O_CLOEXEC), top = fd;
  DIR *d = opendir("/proc/self/fd");
  CHECK(fd >= 0 && d && !getrlimit(RLIMIT_NOFILE, &g_full.had));
  for (struct dirent *e; (e = readdir(d));) if (atoi(e->d_name) > top) top = atoi(e->d_name);
  closedir(d);
  CHECK(!setrlimit(RLIMIT_NOFILE, &(struct rlimit){(rlim_t)top + 1, g_full.had.rlim_max}));
  for (g_full.n = 0; fd >= 0; fd = dup(g_full.fd[0])) {
    CHECK(g_full.n < 4096);
    g_full.fd[g_full.n++] = fd;
  }
  IS(errno, EMFILE);
}
static void unfill(void) {
  while (g_full.n) close(g_full.fd[--g_full.n]);
  CHECK(!setrlimit(RLIMIT_NOFILE, &g_full.had));
}
static void sem_down(sem_t *s) { while (sem_wait(s)) IS(errno, EINTR); }
/* A thread that keeps two rings again each time it is asked, until it may go. */
static struct {
  sem_t asked, kept;
  int over;
  pthread_t t;
} g_two;
static void *keeps_two(void *p) {
  fjob *j = p;
  for (;;) {
    sem_down(&g_two.asked);
    if (g_two.over) return NULL;
    one_group(j->io, -1);
    pion_aio_batch_close(pion_aio_batch_open(j->io, 4, 64));
    sem_post(&g_two.kept);
  }
}
static void keep_two(void) {
  pion_aio_test_rings_back();
  sem_post(&g_two.asked);
  sem_down(&g_two.kept);
}
static void two_begin(fjob *j) {
  g_two.over = 0;
  CHECK(!sem_init(&g_two.asked, 0, 0) && !sem_init(&g_two.kept, 0, 0) && !pthread_create(&g_two.t, NULL, keeps_two, j));
}
static void two_end(void) {
  g_two.over = 1;
  sem_post(&g_two.asked);
  CHECK(!pthread_join(g_two.t, NULL));
}
/* No descriptor is left, but for what two kept rings have, if `kept`. `stall_watch` may be faster on a busy machine. */
static void fill_up(int kept) {
  if (!kept) { pion_aio_test_rings_back(); fill(); return; }
  for (;; unfill()) {
    keep_two();
    fill();
    if (pion_aio_test_rings_kept() == 2) return;
  }
}
enum { W_ACCEPT, W_ACCEPTS, W_CONNECT, W_CONNECTS, W_LISTEN, W_UDP, W_FILE, W_DIR, W_NAME, W_SEND, W_WAITS, W_BATCH, W_IO, W_GROUP,
       W_TASKS, W_PRINT, WANTS };
static struct { int64_t io, c; int fd; } g_busy; /* somebody sends there, and nobody reads */
static struct { int64_t c; int fd; } g_quiet;    /* nobody sends there, and it is as one that a parent has, too */
static void *keeps_sending(void *p) {
  static char x[1 << 20];
  int32_t r;
  while (!(r = pion_aio_send(g_busy.io, g_busy.c, x, sizeof x, -1))) {}
  IS(r, PION_AIO_E_CLOSED);
  return p;
}
static int64_t asks_for(int what, int64_t io, int64_t l, int64_t b) {
  int32_t port = pion_aio_port(io, l);
  int32_t names = 0;
  int64_t addr[4];
  pion_aio_done d;
  switch (what) {
    case W_ACCEPT: return pion_aio_accept(io, l, 5000);
    case W_CONNECT: return pion_aio_connect(io, "127.0.0.1", 9, port, 5000);
    case W_LISTEN: return pion_aio_listen(io, "127.0.0.1", 9, 0);
    case W_UDP: return pion_aio_udp_open(io, "127.0.0.1", 9, 0);
    case W_FILE: return pion_aio_open_file(io, "/proc/self/exe", 14, 0, 0);
    case W_DIR: pion_aio_free(pion_aio_list_dir(io, "/", 1, &names)); return names;
    case W_NAME: return pion_aio_lookup(io, "localhost", 9, 1, 1, addr, 1);
    case W_SEND: names = pion_aio_send(io, g_busy.c, "a", 1, 5); return names == PION_AIO_E_TIMED_OUT ? 0 : names; /* a thread waits its turn */
    case W_WAITS: /* with a ring, for that and for a `close` (`with_bell`) */
      CHECK((addr[0] = pion_aio_batch_submit(b, PION_AIO_RECV, g_quiet.c, buf_of(b), 0, -1, 0, 1)) > 0);
      if (pion_aio_batch_wait(b, &d, 1, 5)) return d.res;
      pion_aio_batch_cancel(b, addr[0]);
      IS(one(b).res, PION_AIO_E_CANCELED);
      return 0;
    case W_BATCH: return pion_aio_batch_open(io, 100, 64);
    case W_IO: return pion_aio_open(PION_AIO_URING, 4);
    case W_GROUP: return pion_aio_group_enter(io);
    case W_TASKS: {
      char *text = pion_aio_tasks(&names);
      CHECK(text && names > 0);
      int failed = strstr(text, "the tasks cannot be listed") != NULL;
      pion_aio_free(text);
      return failed ? -EMFILE : 0;
    }
    case W_PRINT: {
      struct sigaction was, use = {.sa_handler = SIG_DFL};
      CHECK(!sigaction(SIGUSR1, &use, &was));
      int e = pion_aio_print_tasks_on(SIGUSR1);
      CHECK(!sigaction(SIGUSR1, &was, NULL));
      pion_aio_test_printer_end();
      return e;
    }
    case W_ACCEPTS: CHECK(pion_aio_batch_submit(b, PION_AIO_ACCEPT, l, 0, 0, 0, 0, 1) > 0); break;
    default: CHECK(pion_aio_batch_connect(b, "127.0.0.1", 9, port, 1) > 0);
  }
  d = one(b);
  return d.res < 0 ? d.res : d.made;
}
/* A listener that needs a bell (`is_deaf`) and gets none is refused, and nothing of it stays. To find out whether it needs one takes a
 * descriptor for a moment, but never the last one away from the listener. */
static void test_bell_full(void) {
  int64_t io = pion_aio_open(PION_AIO_EPOLL, 1);
  int32_t has = pion_aio_test_open_handles();
  pion_aio_test_rings_back(); /* as `fill_up` does, or what other tests left would be missed below */
  int fds = count_fds();
  for (int deaf = 0; deaf < 2; deaf++)
    for (int left = 0; left < 3; left++) {
      pion_aio_test_deaf(deaf);
      fill_up(0);
      for (int i = 0; i < left; i++) close(g_full.fd[--g_full.n]);
      int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
      unfill();
      if (left > (deaf || !door_tells())) { CHECK(l > 0); pion_aio_close(io, l); } else IS(l, -EMFILE);
      IS(pion_aio_test_open_handles(), has);
      IS(count_fds(), fds);
    }
  pion_aio_test_deaf(0);
  IS(pion_aio_shutdown(io), 0);
}
/* What is kept for later never keeps anything else from getting a descriptor. `spare`: of the two or three that this one wants
 * so many are there still, so that another call of it finds none. `no_ring`: this `Io` has none, but another one does. */
static void test_rings_give_way(int mode, int no_ring) {
  int64_t keeps = pion_aio_open(PION_AIO_FIBERS, 100);
  pion_aio_test_refuse_uring(no_ring);
  int64_t io = pion_aio_open(mode, 100), l = pion_aio_listen(io, "127.0.0.1", 9, 0), b = pion_aio_batch_open(io, 4, 64), addr[4];
  pion_aio_test_refuse_uring(0);
  fjob j = {.io = keeps};
  CHECK(keeps > 0 && io > 0 && l > 0 && b > 0);
  CHECK(pion_aio_lookup(io, "localhost", 9, 1, 1, addr, 1) > 0); /* the resolver has read by now how to go about it */
  pthread_t t;
  g_busy.io = io;
  g_busy.c = pair(io, l, &g_busy.fd);
  /* Keep the first send at the head of the line. Its 1 MiB cannot fit in the two buffers, and nobody reads. */
  int small = 1;
  CHECK(!setsockopt(g_busy.fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof small));
  CHECK(!setsockopt(pion_aio_test_fd(g_busy.c), SOL_SOCKET, SO_SNDBUF, &small, sizeof small));
  CHECK(!pthread_create(&t, NULL, keeps_sending, NULL));
  UNTIL(pion_aio_test_send_line(g_busy.c) == S_ONE);
  pion_aio_test_as_child(1);
  g_quiet.c = pair(io, l, &g_quiet.fd);
  pion_aio_test_as_child(0);
  IS(pion_aio_recv(io, g_quiet.c, addr, 1, 1), PION_AIO_E_TIMED_OUT); /* its bell is there by now */
  two_begin(&j);
  for (int i = 0, again = 0; i < 3 * WANTS; i++) {
    int what = i / 3, kept = i % 3 != 2, spare = i % 3 == 1;
    if ((what == W_GROUP && mode != PION_AIO_FIBERS) || (spare && what < (mode == PION_AIO_THREADS ? W_IO : W_BATCH))) continue;
    if (what == W_WAITS && (no_ring || (mode != PION_AIO_FIBERS && mode != PION_AIO_URING))) continue;
    int comes = what == W_ACCEPT || what == W_ACCEPTS, raw = comes ? raw_to(pion_aio_port(io, l)) : -1;
    fill_up(kept);
    if (spare) close(g_full.fd[--g_full.n]);
    int64_t got = asks_for(what, io, l, b);
    int32_t left = pion_aio_test_rings_kept();
    unfill();
    if (kept && got == -EMFILE && what >= W_TASKS && again++ < 100) { i--; continue; } /* these do not even wait for the lock of the kept rings, which somebody had just then (`room_retry`) */
    again = 0;
    int fine = kept ? got >= 0 && !left : got == -EMFILE;
    if (!fine) fprintf(stderr, "want %d, %s kept, %d to spare: %lld, %d are left\n", what, kept ? "two" : "none", spare, (long long)got, left);
    CHECK(fine);
    if (comes) {
      if (!kept) got = pion_aio_accept(io, l, 5000); /* it still waits at the door */
      CHECK(got > 0);
      hang_up(raw);
    }
    if (got > 0 && what == W_IO) IS(pion_aio_shutdown(got), 0);
    else if (got > 0 && what == W_BATCH) pion_aio_batch_close(got);
    else if (kept && what == W_GROUP) pion_aio_group_exit();
    else if (got > 0 && what != W_DIR && what != W_NAME) pion_aio_close(io, got);
  }
  /* Nor memory; but for nothing else are they closed. */
  static const int32_t no_room[] = {EMFILE, ENFILE, ENOMEM};
  for (int i = 0; i < 3; i++) {
    keep_two();
    IS(pion_aio_test_give_way(no_room[i]), 1);
    IS(pion_aio_test_rings_kept(), 0);
  }
  keep_two();
  IS(pion_aio_test_give_way(EAGAIN), 0);
  IS(pion_aio_test_rings_kept(), 2);
  /* The kernel needs some as well to keep the pages of a batch from the child of a `fork`. */
  for (int times = 1; times < 3; times++) {
    keep_two();
    pion_aio_test_refuse_apart(ENOMEM, times);
    int64_t got = pion_aio_batch_open(io, 4, 64);
    IS(got > 0 ? 1 : got, times == 1 ? 1 : -ENOMEM);
    IS(pion_aio_test_rings_kept(), 0);
    if (got > 0) pion_aio_batch_close(got);
  }
  two_end();
  pion_aio_close(io, g_busy.c);
  CHECK(!pthread_join(t, NULL));
  hang_up(g_busy.fd);
  hang_up(g_quiet.fd);
  pion_aio_batch_close(b);
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_shutdown(keeps), 0);
}
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__) /* they have more than any limit allows */
/* Nor from getting memory. */
static struct { struct rlimit had; int32_t kept; } g_memory;
static void no_more_memory(void) {
  long pages;
  FILE *f = fopen("/proc/self/statm", "r");
  CHECK(f && fscanf(f, "%ld", &pages) == 1 && !fclose(f) && !getrlimit(RLIMIT_AS, &g_memory.had));
  CHECK(!setrlimit(RLIMIT_AS, &(struct rlimit){(rlim_t)(pages * sysconf(_SC_PAGESIZE)), g_memory.had.rlim_max}));
  g_memory.kept = pion_aio_test_rings_kept();
}
static void memory_again(void) { CHECK(!setrlimit(RLIMIT_AS, &g_memory.had)); }
static void waits_first(fjob *j) { /* without a ring: a thread's table of who waits is as large as many rings */
  char x;
  no_more_memory();
  j->got = pion_aio_recv(j->io, j->a, &x, 1, 1);
  memory_again();
}
static void test_rings_give_way_memory(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 100), many[8];
  pion_aio_test_refuse_uring(1);
  int64_t without = pion_aio_open(PION_AIO_FIBERS, 100), l = pion_aio_listen(without, "127.0.0.1", 9, 0);
  pion_aio_test_refuse_uring(0);
  CHECK(io > 0 && without > 0);
  int raw;
  fjob j = {.f = waits_first, .io = without, .a = pair(without, l, &raw)};
  for (int keeps = 1, again = 0; keeps >= 0;) {
    free(malloc(100000)); /* this much `malloc` has for itself then */
    pion_aio_test_rings_back();
    if (keeps) one_group(io, -1);
    no_more_memory();
    int64_t b = pion_aio_batch_open(io, 4, 64);
    memory_again();
    int kept = g_memory.kept;
    if (b > 0) pion_aio_batch_close(b);
    pion_aio_test_rings_back();
    for (int i = 0; keeps && i < 8; i++) CHECK((many[i] = pion_aio_batch_open(io, 3000, 64)) > 0);
    for (int i = 0; keeps && i < 8; i++) pion_aio_batch_close(many[i]);
    IS(pion_aio_group_enter(without), 0);
    fgo(&j);
    pion_aio_group_exit();
    /* A thread of an earlier test may be on its way out and give back its stack just then: once there is no room. */
    if (!keeps && (b > 0 || j.got == PION_AIO_E_TIMED_OUT)) { SAY_WHY(++again == 100, "there was room each time\n"); continue; }
    if (kept || !keeps) IS(b > 0 ? 1 : b, kept ? 1 : -ENOMEM);
    if (g_memory.kept == 8 || !keeps) IS(j.got, keeps ? PION_AIO_E_TIMED_OUT : -ENOMEM);
    keeps--;
  }
  hang_up(raw);
  IS(pion_aio_shutdown(without), 0);
  IS(pion_aio_shutdown(io), 0);
}
#endif
/* Several find none at the same time, and only one of them closes the kept rings: the others have to get theirs all the same. */
static struct {
  sem_t go, did;
  _Atomic int awake;
  int over;
} g_together;
static void *asks_too(void *p) {
  fjob *j = p;
  for (;;) {
    sem_down(&g_together.go);
    if (g_together.over) return NULL;
    atomic_fetch_add(&g_together.awake, 1);
    UNTIL(atomic_load(&g_together.awake) % 4 == 0); /* all at the same moment */
    j->got = pion_aio_udp_open(j->io, "127.0.0.1", 9, 0);
    sem_post(&g_together.did);
  }
}
static void test_rings_give_way_together(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 100);
  fjob j = {.io = io}, k[4];
  pthread_t w[4];
  CHECK(io > 0 && !sem_init(&g_together.go, 0, 0) && !sem_init(&g_together.did, 0, 0));
  g_together.over = 0;
  two_begin(&j);
  for (int n = 0; n < 4; n++) { k[n] = (fjob){.io = io}; CHECK(!pthread_create(&w[n], NULL, asks_too, &k[n])); }
  for (int i = 0; i < 30; i++) {
    fill_up(1); /* two rings have as many as they want */
    for (int n = 0; n < 4; n++) sem_post(&g_together.go);
    for (int n = 0; n < 4; n++) sem_down(&g_together.did);
    unfill();
    for (int n = 0; n < 4; n++) { CHECK(k[n].got > 0); pion_aio_close(io, k[n].got); }
  }
  g_together.over = 1;
  for (int n = 0; n < 4; n++) sem_post(&g_together.go);
  for (int n = 0; n < 4; n++) CHECK(!pthread_join(w[n], NULL));
  two_end();
  IS(pion_aio_shutdown(io), 0);
}
/* However many threads there are, only so many rings are kept. And when all of those threads go on and on, so many are not
 * closed in a second that the kernel would be behind again. */
enum { GUESTS = 100, MOST_KEPT = 64, MOST_CLOSED = 256 };
static pthread_barrier_t g_crowd; /* all of them and the test: so they go on at the same moment, and nobody has to look for it */
static void crowd_waits(void) { CHECK(pthread_barrier_wait(&g_crowd) <= 0); }
static void *in_a_crowd(void *p) {
  fjob *j = p;
  IS(pion_aio_group_enter(j->io), 0);
  crowd_waits(); /* each has one open */
  pion_aio_group_exit();
  crowd_waits(); /* now all are given back */
  crowd_waits();
  for (int i = 0; i < TIMES(50, 20); i++) one_group(j->io, -1);
  crowd_waits(); /* that was all */
  crowd_waits();
  return NULL;
}
static void test_rings_crowd(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 200);
  fjob j = {.io = io};
  pthread_t t[GUESTS];
  CHECK(io > 0);
  CHECK(!pthread_barrier_init(&g_crowd, NULL, GUESTS + 1));
  rings before = rings_now();
  for (int i = 0; i < GUESTS; i++) CHECK(!pthread_create(&t[i], NULL, in_a_crowd, &j));
  for (int i = 0; i < 2; i++) crowd_waits();
  CHECK(pion_aio_test_rings_kept() <= MOST_KEPT);
  for (int i = 0; i < 2; i++) crowd_waits();
  few_rings(before, GUESTS + MOST_CLOSED);
  /* And that bound is not the one of those who find no descriptor. */
  fill();
  int64_t kept = pion_aio_test_rings_kept(), s = pion_aio_udp_open(io, "127.0.0.1", 9, 0);
  unfill();
  CHECK(!kept || s > 0);
  crowd_waits();
  for (int i = 0; i < GUESTS; i++) CHECK(!pthread_join(t[i], NULL));
  CHECK(!pthread_barrier_destroy(&g_crowd));
  IS(pion_aio_test_rings_kept(), 0);
  IS(pion_aio_shutdown(io), 0);
}
/* Each `Io` is the last one, so it gives all back; but not one after the other without an end. Whom it hires ends with it, and so does the ring that this one waits in: all
 * tasks of `Auto` are at such a thread. */
static void test_rings_io_each(int32_t mode, int cores) {
  rings before = rings_now();
  enum { IOS = 600 };
  g_cores = cores;
  for (int i = 0; i < IOS; i++) {
    int64_t io = pion_aio_open(mode, 4);
    CHECK(io > 0);
    one_group(io, mode == PION_AIO_FIBERS && cores == 1 ? -1 : 0);
    IS(pion_aio_shutdown(io), 0);
  }
  g_cores = 1;
  few_rings(before, 1 + MOST_CLOSED); /* those too with which it tries whether io_uring works */
}
/* io_uring works as the `Io` opens, and then the kernel has no ring for a thread that it hires (`sched_enter`). Its tasks run all the same, at both of its threads.
 * `begun`: the first one has its ring by then, and the second falls back to epoll (one ring seat, one epoll seat). */
static _Atomic int g_seats, g_seat_rings, g_hired_seen;
static void refuse_second_ring(int32_t at) {
  if (at == 29 && atomic_fetch_add(&g_hired_seen, 1) >= 1) pion_aio_test_refuse_uring(1);
}
static void tells_seat(fjob *j) {
  int seat = pion_aio_test_here(14), shown = 0;
  pion_aio_test_asks(&shown);
  atomic_fetch_or(&g_seats, 1 << seat);
  if (shown) atomic_fetch_or(&g_seat_rings, 1 << seat);
  for (int64_t end = now_us() + 1000; now_us() < end;) {}
  IS(pion_aio_sleep(j->io, 1), 0);
}
static void test_rings_none_for_threads(int begun) {
  char why[100] = "";
  int64_t io = (pion_aio_open)(PION_AIO_AUTO, 1000, 2);
  CHECK(io > 0);
  why[pion_aio_reason(io, why, sizeof why - 1)] = 0;
  int auto_ring = !*why;
  atomic_store(&g_hired_seen, 0);
  if (begun) pion_aio_test_gap(refuse_second_ring);
  else pion_aio_test_refuse_uring(1);
  atomic_store(&g_seats, 0);
  atomic_store(&g_seat_rings, 0);
  enum { TASKS = 8 };
  for (int64_t end = now_us() + 5000000; atomic_load(&g_seats) != 3 && now_us() < end;) {
    fjob j[TASKS];
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < TASKS; i++) { j[i] = (fjob){.f = tells_seat, .io = io}; fgo(&j[i]); }
    pion_aio_group_exit();
  }
  IS(atomic_load(&g_seats), 3);
  IS(atomic_load(&g_seat_rings), (begun && auto_ring) ? 1 : 0);
  pion_aio_test_gap(NULL);
  pion_aio_test_refuse_uring(0);
  IS(pion_aio_shutdown(io), 0);
}
/* One that is taken away is never one that is in use. */
static _Atomic int g_no_more;
static void *takes_away(void *p) {
  while (!atomic_load(&g_no_more)) {
    pion_aio_test_rings_unused(INT32_MAX);
    if (p) pion_aio_test_rings_back();
    usleep(50);
  }
  return NULL;
}
static void *groups_and_batches(void *p) {
  fjob *j = p;
  for (int i = 0; i < 30; i++) {
    one_group(j->io, i % 10 == 0);
    one_group(j->io, 0);
    one_batch(j->io, j->a, g_sizes[i % 4]);
  }
  return NULL;
}
static void test_rings_taken_away(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 100), l[3];
  fjob j[3];
  pthread_t t[3], away[2];
  CHECK(io > 0);
  atomic_store(&g_no_more, 0);
  for (int i = 0; i < 2; i++) CHECK(!pthread_create(&away[i], NULL, takes_away, i ? &j : NULL));
  for (int i = 0; i < 3; i++) {
    CHECK((l[i] = pion_aio_listen(io, "127.0.0.1", 9, 0)) > 0);
    j[i] = (fjob){.io = io, .a = l[i]};
    CHECK(!pthread_create(&t[i], NULL, groups_and_batches, &j[i]));
  }
  for (int i = 0; i < 3; i++) CHECK(!pthread_join(t[i], NULL));
  atomic_store(&g_no_more, 1);
  for (int i = 0; i < 2; i++) CHECK(!pthread_join(away[i], NULL));
  IS(pion_aio_shutdown(io), 0);
}
/* A ring is of use only to the thread that made it: the child of a `fork` has none, neither of this thread nor of others, but
 * makes its own, and the parent goes on with what it has. */
static int open_now(void) {
  DIR *d = opendir("/proc/self/fd");
  int n = 0;
  CHECK(d);
  while (readdir(d)) n++;
  closedir(d);
  return n;
}
/* How many a child has as it begins. The parent may have more than that says: it alone has what it is just closing. */
static int open_in_child(void) {
  int how;
  pid_t child = forks();
  if (!child) _exit(open_now());
  CHECK(waitpid(child, &how, 0) == child && WIFEXITED(how));
  return WEXITSTATUS(how);
}
static int g_area_at_fork;
static void try_area(void) { g_area_at_fork = pion_aio_test_area_try(); }
static void test_rings_fork(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 100), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  fjob j = {.io = io, .a = l, .limit = 1};
  pthread_t t;
  int st;
  CHECK(io > 0 && l > 0);
  rings before = rings_now();
  CHECK(!pthread_create(&t, NULL, group_and_batch, &j));
  while (!j.got) nap(1);
  one_group(io, 0);
  one_batch(io, l, 2);
  /* And two that are in use meanwhile. */
  IS(pion_aio_group_enter(io), 0);
  int64_t b = pion_aio_batch_open(io, 100, 64);
  CHECK(b > 0);
  int fds = open_now(), kept = pion_aio_test_rings_kept();
  g_area_at_fork = 0;
  g_amid_fork = try_area;
  pid_t child = forks();
  g_amid_fork = NULL;
  IS(g_area_at_fork, 3);
  IS(pion_aio_test_area_try(), 0); /* both threads can use the list again, each in its own process */
  if (!child) {
    alarm(30);
    IS(pion_aio_test_rings_kept(), 0);
    IS(open_now(), fds - 2 * (kept + 2)); /* of each a ring and what wakes it */
#if !defined(__SANITIZE_THREAD__) /* it allows no thread there */
    pion_aio_batch_close(b);
    pion_aio_group_exit();
    IS(pion_aio_test_rings_kept(), 0);
    rings its = rings_now();
    for (int i = 0; i < 2; i++) { one_group(io, 1); one_batch(io, l, 8); }
    few_rings(its, 2);
#endif
    _exit(0);
  }
  CHECK(waitpid(child, &st, 0) == child);
  IS(st, 0);
  pion_aio_batch_close(b);
  pion_aio_group_exit();
  one_group(io, 1);
  one_batch(io, l, 100);
  few_rings(before, 5);
  j.id = 1;
  CHECK(!pthread_join(t, NULL));
  IS(pion_aio_shutdown(io), 0);
}
/* Whatever the others are at while one forks, the child has none of their rings: also not one that is just being opened or closed, or that somebody has in hand between a
 * group and the next. */
static int rings_here(void) { /* asks for no memory: another thread may have been doing so just then */
  int n = 0;
  for (int fd = 0; fd < 1024; fd++) {
    char path[40], is[64] = "";
    snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
    n += readlink(path, is, sizeof is - 1) > 0 && !strcmp(is, "anon_inode:[io_uring]");
  }
  return n;
}
static void *opens_and_closes(void *p) {
  fjob *j = p;
  while (!atomic_load(&g_no_more)) {
    one_group(j->io, 0);
    one_batch(j->io, j->a, 8);
    int64_t io = pion_aio_open(PION_AIO_URING, 2);
    CHECK(io > 0);
    IS(pion_aio_shutdown(io), 0);
  }
  return NULL;
}
static void test_rings_fork_amid(void) {
  enum { N = 3, FORKED = 200 };
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 100), l[N];
  fjob j[N];
  pthread_t t[N], away;
  int found = 0;
  CHECK(io > 0);
  atomic_store(&g_no_more, 0);
  CHECK(!pthread_create(&away, NULL, takes_away, NULL)); /* so there are always some to be opened */
  for (int i = 0; i < N; i++) {
    CHECK((l[i] = pion_aio_listen(io, "127.0.0.1", 9, 0)) > 0);
    j[i] = (fjob){.io = io, .a = l[i]};
    CHECK(!pthread_create(&t[i], NULL, opens_and_closes, &j[i]));
  }
  for (int i = 0; i < TIMES(FORKED, FORKED / 10); i++) {
    int how;
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) _exit(rings_here());
    CHECK(waitpid(child, &how, 0) == child && WIFEXITED(how));
    found += WEXITSTATUS(how);
  }
  atomic_store(&g_no_more, 1);
  for (int i = 0; i < N; i++) CHECK(!pthread_join(t[i], NULL));
  CHECK(!pthread_join(away, NULL));
  IS(found, 0);
  for (int i = 0; i < N; i++) pion_aio_close(io, l[i]);
  IS(pion_aio_shutdown(io), 0);
}
/* The kernel takes its time to make a ring. Whoever closes others meanwhile does not wait for that, since it has the lock that who takes over the tasks of a
 * held thread needs. Here it is the same thread, in the middle of that. Nor does another one that opens its own. */
static struct { int64_t io; int kept; } g_making;
static void *opens_one(void *p) {
  one_group(g_making.io, -1);
  return p;
}
static void closes_kept(int32_t at) {
  if (at != 56) return;
  pthread_t t;
  pion_aio_test_gap(NULL);
  g_making.kept = pion_aio_test_rings_kept();
  pion_aio_test_rings_back();
  IS(pion_aio_test_rings_kept(), 0);
  CHECK(!pthread_create(&t, NULL, opens_one, NULL) && !pthread_join(t, NULL));
}
static void test_rings_meanwhile(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 100);
  fjob j = {.io = io};
  CHECK(io > 0);
  two_begin(&j);
  g_making.io = io;
  for (g_making.kept = 0; !g_making.kept;) { /* `stall_watch` may be faster on a busy machine */
    keep_two();
    pion_aio_test_gap(closes_kept);
    one_group(io, -1);
    pion_aio_test_gap(NULL);
  }
  two_end();
  IS(pion_aio_shutdown(io), 0);
}
/* The kernel is to be asked for a cancel again (Linux before 5.17). In the child nobody asks, and the socket that was still to be connected is
 * closed with the batch. */
static struct { int64_t b; int fds; } g_canceled;
static void closes_canceled(void) {
  pion_aio_batch_close(g_canceled.b);
  IS(open_now(), g_canceled.fds);
}
static void test_rings_fork_canceled(void) {
  int door[2], port = shut_door(door);
  pion_aio_done d;
  pion_aio_test_old_ring(1);
  pion_aio_test_refuse_uring(12);
  int64_t io = pion_aio_open(PION_AIO_URING, 4), o;
  g_canceled.fds = open_in_child();
  CHECK((g_canceled.b = pion_aio_batch_open(io, 1, 8)) > 0);
  CHECK((o = pion_aio_batch_connect(g_canceled.b, "127.0.0.1", 9, port, 1)) > 0);
  IS(pion_aio_batch_wait(g_canceled.b, &d, 1, 1), 0);
  pion_aio_batch_cancel(g_canceled.b, o);
  child_does(forks(), closes_canceled);
  IS(one(g_canceled.b).res, PION_AIO_E_CANCELED);
  pion_aio_batch_close(g_canceled.b);
  IS(pion_aio_shutdown(io), 0);
  pion_aio_test_refuse_uring(0);
  pion_aio_test_old_ring(0);
  for (int i = 0; i < 2; i++) hang_up(door[i]);
}
/* How a task waits goes by its thread, and what a batch works with by its `Io`: each kind in a group of the other. There the
 * second batch gets the ring of the first, which the epoll set of the thread knows already. */
static void test_rings_two_kinds(void) {
  int64_t io[2];
  for (int i = 0; i < 2; i++) {
    pion_aio_test_refuse_uring(i);
    CHECK((io[i] = pion_aio_open(PION_AIO_FIBERS, 100)) > 0);
  }
  pion_aio_test_refuse_uring(0);
  for (int in = 0; in < 2; in++) {
    int64_t of = io[!in], l = pion_aio_listen(of, "127.0.0.1", 9, 0);
    int raw;
    int64_t c = pair(of, l, &raw);
    IS(pion_aio_group_enter(io[in]), 0);
    for (int i = 0; i < 3; i++) {
      int64_t b = pion_aio_batch_open(of, 4, 64);
      pion_aio_done d;
      fjob k = {.f = says, .io = io[in], .a = raw};
      CHECK(b > 0 && pion_aio_batch_submit(b, PION_AIO_RECV, c, buf_of(b), 0, -1, 0, 0) > 0);
      IS(pion_aio_batch_wait(b, &d, 1, 1), 0);
      fgo(&k);
      IS(pion_aio_batch_wait(b, &d, 1, -1), 1); /* no limit: at its end it finds what nobody told it of */
      IS(d.res, 5);
      pion_aio_batch_close(b);
    }
    pion_aio_group_exit();
    hang_up(raw);
  }
  for (int i = 0; i < 2; i++) IS(pion_aio_shutdown(io[i]), 0);
}
/* And with several cores: whoever has such a group open keeps its kind, and all others have that of the `Io`. So a task comes
 * from one kind to the other, wherever it goes on. */
static void test_rings_mixed(void) {
  int64_t io[2];
  g_cores = 4;
  pion_aio_test_takes(0); /* as in the sections with several cores: what is there has to stay there, whoever the system holds up */
  for (int i = 0; i < 2; i++) {
    pion_aio_test_refuse_uring(i);
    CHECK((io[i] = pion_aio_open(PION_AIO_FIBERS, 400)) > 0);
  }
  pion_aio_test_refuse_uring(0);
  for (int in = 0; in < 2; in++) {
    IS(pion_aio_group_enter(io[!in]), 0);
    test_cores_move(io[in], 1);
    CHECK(has_any("io_uring") && has_any("eventpoll"));
    pion_aio_group_exit();
  }
  for (int i = 0; i < 2; i++) IS(pion_aio_shutdown(io[i]), 0);
  pion_aio_test_takes(1);
  g_cores = 1;
}
/* An epoll set is one and the same in the child, which would take what its parent is told of. So the child closes it, and
 * those of all other threads, and makes its own for what it begins, also amid a group of the parent's. */
#if !defined(__SANITIZE_THREAD__) /* it allows no thread there */
static struct { int64_t io, c; int raw, fds; } g_child;
static void hears_in_time(fjob *j) { char x; j->got = pion_aio_recv(j->io, j->a, &x, 1, 10000); }
static void one_hears(int amid);
static void hears_in_child(void) {
  IS(open_now(), g_child.fds);
  one_hears(0);
  pion_aio_group_exit();
}
static void one_hears(int amid) { /* `amid`: the child does the same meanwhile, and the byte for this one comes behind that */
  fjob j = {.f = hears_in_time, .io = g_child.io, .a = g_child.c};
  IS(pion_aio_group_enter(g_child.io), 0);
  fgo(&j);
  IS(pion_aio_sleep(g_child.io, 1), 0);
  if (amid) child_does(forks(), hears_in_child);
  CHECK(put(g_child.raw, "x", 1) == 1);
  pion_aio_group_exit();
  IS(j.got, 1);
}
static void *has_a_set(void *p) {
  fjob *j = p;
  IS(pion_aio_group_enter(j->io), 0);
  j->got = 1;
  while (!j->id) nap(1);
  pion_aio_group_exit();
  return NULL;
}
static void test_set_fork(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 100), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int st;
  g_child.c = pair(io, l, &g_child.raw);
  g_child.fds = open_in_child();
  int had = open_now();
  fjob other = {.io = io};
  pthread_t t;
  CHECK(!pthread_create(&t, NULL, has_a_set, &other));
  while (!other.got) nap(1);
  g_child.io = io;
  IS(pion_aio_group_enter(io), 0);
  IS(open_now(), had + 4); /* the sets of both threads and what wakes them, which a child has not */
  one_hears(1);
  pid_t child = forks();
  if (!child) {
    alarm(30);
    pion_aio_group_exit();
    for (int i = 0; i < 2; i++) one_hears(0);
    IS(open_now(), g_child.fds + 1); /* the bell of `c`, since somebody waited there */
    _exit(0);
  }
  CHECK(waitpid(child, &st, 0) == child);
  IS(st, 0);
  one_hears(0);
  pion_aio_group_exit();
  other.id = 1;
  CHECK(!pthread_join(t, NULL));
  hang_up(g_child.raw);
  pion_aio_close(io, l);
  IS(pion_aio_shutdown(io), 0);
}
#endif
/* Groups one after the other at a plain thread, and in each a task that reads a page past the cache: all with one context, since the system takes tens
 * of milliseconds to end one. In the child of a `fork` that one is of no use. */
int64_t pion_aio_test_aios(void);
int64_t pion_aio_test_direct_aio(void);
static void reads_a_page(fjob *j) {
  char *b = aligned(4096);
  j->got = pion_aio_read_at(j->io, j->a, 0, b, 4096);
  aligned_free(b);
}
static int64_t pages_read(int64_t io, int64_t f, int32_t groups) { /* so many of them with `io_submit` */
  int64_t had = pion_aio_test_direct_aio();
  for (int32_t i = 0; i < groups; i++) {
    fjob j = {.f = reads_a_page, .io = io, .a = f};
    IS(pion_aio_group_enter(io), 0);
    fgo(&j);
    pion_aio_group_exit();
    IS(j.got, 4096);
  }
  return pion_aio_test_direct_aio() - had;
}
static void test_rings_direct(void) {
  g_cores = 1;
  char *b = aligned(4096);
  memset(b, 7, 4096);
  int w = open(g_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  CHECK(w >= 0 && write(w, b, 4096) == 4096 && !fsync(w) && !close(w));
  aligned_free(b);
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 100), f = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 1, 0);
  CHECK(io > 0);
  if (f >= 0 && pages_read(io, f, 10)) { /* else the file system has no `O_DIRECT`, or begins nothing without waiting */
    int64_t had = pion_aio_test_aios();
    CHECK(pages_read(io, f, 40) > 0);
    IS(pion_aio_test_aios(), had);
#if !defined(__SANITIZE_THREAD__) /* it lets the child of a program with threads begin none */
    pid_t k = fork();
    CHECK(k >= 0);
    if (!k) _exit(pages_read(io, f, 10) > 0 && pion_aio_test_aios() == had + 1 ? 0 : 1);
    int st = 0;
    while (waitpid(k, &st, 0) < 0 && errno == EINTR) {}
    CHECK(WIFEXITED(st) && !WEXITSTATUS(st));
#endif
  }
  if (f >= 0) pion_aio_close(io, f);
  IS(pion_aio_shutdown(io), 0);
}
static void left_nothing(int handles, int fds);
/* ---- A ring that fails ----
 * What a batch has under way then is taken back when it is closed. WORKS: it does not fail. SHORT: nor here, but the kernel has no memory when the close
 * begins. LOST: only the call fails, the kernel did what it was told. UNTOLD: an answer is lost. REFUSED: the kernel is told nothing more before the close.
 * GONE: nor then, nor ever. Whatever comes for a connection is there for whoever waits next, or that one hears that it is closed: nothing is ever missing
 * without a word. And nothing stays open. */
enum { WORKS, SHORT, LOST, UNTOLD, REFUSED, GONE };
/* Something comes before the call that fails, or only then; it is the end of the connection, by a reset or in good order. The program has canceled, sends more
 * than there is room for, keeps all buffers, or submits another one behind the failure. HEARD: what was ready is told before the error. UNHEARD: that of another
 * operation is, and then the program closes. Or the call that fails is one of the close. THRICE: two more fail there, and only the third is heard. */
enum { BEFORE = 1, AFTER = 2, PEER_RESETS = 4, HAS_CANCELED = 8, HEARD = 16, BIG = 32, NO_ROOM = 64, IN_CLOSE = 128, UNHEARD = 256, PEER_ENDS = 512, BEHIND = 1024, THRICE = 2048 };
static const struct { int32_t kind, how, when, over; } g_fails[] = { /* `over`: whether what it was for is closed then; -1: with some kernels */
    {PION_AIO_RECV, WORKS, 0, 0}, {PION_AIO_RECV_ALL, WORKS, 0, 0}, {PION_AIO_ACCEPT, WORKS, 0, 0}, {PION_AIO_TIMER, LOST, 0, 0}, {PION_AIO_TIMER, GONE, 0, 0},
    {PION_AIO_RECV, LOST, 0, 0}, {PION_AIO_RECV, LOST, BEFORE | UNHEARD, 1}, {PION_AIO_RECV, LOST, AFTER, -1}, {PION_AIO_RECV, LOST, BEHIND, 0},
    {PION_AIO_RECV, LOST, BEFORE | HEARD, 0}, {PION_AIO_RECV, LOST, HAS_CANCELED, 0}, {PION_AIO_RECV, LOST, THRICE, 0},
    {PION_AIO_RECV, UNTOLD, BEFORE, 1}, {PION_AIO_RECV, UNTOLD, IN_CLOSE, 1}, {PION_AIO_RECV, LOST, BEFORE | PEER_ENDS | UNHEARD, 0},
    {PION_AIO_RECV, REFUSED, 0, 0}, {PION_AIO_RECV, REFUSED, BEFORE, 0}, {PION_AIO_RECV, REFUSED, HAS_CANCELED, 0},
    {PION_AIO_RECV, GONE, 0, 1}, {PION_AIO_RECV, GONE, AFTER, 1}, {PION_AIO_RECV, GONE, HAS_CANCELED, 1},
    {PION_AIO_RECV, LOST, IN_CLOSE, 0}, {PION_AIO_RECV, LOST, BEFORE | PEER_RESETS | UNHEARD, 1}, {PION_AIO_RECV_ALL, GONE, 0, -1}, {PION_AIO_RECV_ALL, GONE, NO_ROOM, 0},
    {PION_AIO_RECV_ALL, LOST, 0, 0}, {PION_AIO_RECV_ALL, LOST, BEFORE | UNHEARD, 1}, {PION_AIO_RECV_ALL, LOST, AFTER, -1},
    {PION_AIO_RECV_ALL, LOST, BEFORE | HEARD, 0}, {PION_AIO_RECV_ALL, REFUSED, BEFORE, 0}, {PION_AIO_RECV_ALL, GONE, AFTER, -1},
    {PION_AIO_SEND, LOST, UNHEARD, 1}, {PION_AIO_SEND, LOST, HEARD, 0}, {PION_AIO_SEND, LOST, BIG | UNHEARD, 1}, {PION_AIO_SEND, REFUSED, 0, 0}, {PION_AIO_SEND, GONE, BIG, 1},
    {PION_AIO_ACCEPT, LOST, 0, 0}, {PION_AIO_ACCEPT, LOST, BEFORE | UNHEARD, 0}, {PION_AIO_ACCEPT, REFUSED, BEFORE, 0}, {PION_AIO_ACCEPT, GONE, 0, 1}, {PION_AIO_ACCEPT, GONE, AFTER, -1},
    {PION_AIO_CONNECT, LOST, 0, 0}, {PION_AIO_CONNECT, REFUSED, 0, 0}, {PION_AIO_CONNECT, GONE, 0, 0},
    {PION_AIO_READ, LOST, 0, 0}, {PION_AIO_READ, REFUSED, 0, 0}, {PION_AIO_READ, GONE, 0, 1},
    {PION_AIO_WRITE, LOST, 0, 0}, {PION_AIO_WRITE, LOST, HEARD, 0}, {PION_AIO_WRITE, LOST, UNHEARD, 0}, {PION_AIO_WRITE, REFUSED, 0, 0}, {PION_AIO_WRITE, GONE, 0, 1},
    {PION_AIO_RECV, SHORT, 0, 0}, {PION_AIO_RECV_ALL, SHORT, 0, 0}, {PION_AIO_ACCEPT, SHORT, 0, 0}};
/* From now on the kernel takes nothing from the ring of this batch, until what this gives is put back there. */
static int ring_apart(int64_t b) {
  int fd = pion_aio_test_batch_fd(b), kept = dup(fd), null = open("/dev/null", O_RDWR | O_CLOEXEC);
  CHECK(kept >= 0 && dup2(null, fd) == fd && !close(null));
  return kept;
}
static void hang_up_all(const int *fd, size_t n) { for (size_t i = 0; i < n; i++) if (fd[i] >= 0) hang_up(fd[i]); }
/* A file whose reads wait, or its writes, unless there is `room`: these are the ends of a pipe. */
static int64_t slow_file(int64_t io, int writes, int room, int ends[2]) {
  static const char some[4096];
  int64_t f = pion_aio_open_file(io, g_path, (int32_t)strlen(g_path), 0, 1);
  CHECK(f > 0 && !pipe(ends));
  no_wait(ends[1]);
  while (writes && !room && write(ends[1], some, sizeof some) > 0) {}
  CHECK(!fcntl(ends[1], F_SETFL, 0) && dup2(ends[writes], pion_aio_test_fd(f)) >= 0);
  return f;
}
/* Whatever comes on this connection is what was sent, `due` of it before, and there is a way back. With `anew` a new batch is next, and waits before the last of it comes. */
static void still_talks(int64_t io, int64_t c, int raw, const char *due, int anew) {
  const int64_t b = anew ? pion_aio_batch_open(io, 2, 16) : 0;
  char x[32] = "", all[32];
  pion_aio_done d;
  snprintf(all, sizeof all, "%smore", due);
  if (b) sub(b, PION_AIO_RECV, c, 1);
  CHECK(put(raw, "more", 4) == 4);
  for (size_t n = 0; n < strlen(all);) {
    if (b && n) sub(b, PION_AIO_RECV, c, 1);
    if (b) d = one(b);
    const int32_t r = b ? d.res : pion_aio_recv(io, c, x + n, (int32_t)(sizeof x - n), 5000);
    CHECK(r > 0);
    if (b) IS(pion_aio_batch_copy_out(b, d.buf, 0, x + n, r), 0);
    n += (size_t)r;
  }
  CHECK(!strcmp(x, all));
  if (b) pion_aio_batch_close(b);
  IS(pion_aio_send(io, c, "back", 4, 5000), 0);
  raw_read(raw, x, 4);
  CHECK(!memcmp(x, "back", 4));
}
/* Everyone who comes to it hears that it is closed: a batch, and a call of its own. */
static void hears_closed(int64_t io, int64_t of, int32_t kind) {
  char x[32];
  const int64_t b = pion_aio_batch_open(io, 1, 16);
  const int buf = kind != PION_AIO_ACCEPT && kind != PION_AIO_RECV_ALL;
  IS(pion_aio_batch_submit(b, kind, of, buf ? buf_of(b) : 0, 0, buf ? -1 : 0, 0, 1), PION_AIO_E_CLOSED);
  pion_aio_batch_close(b);
  IS(kind == PION_AIO_ACCEPT ? pion_aio_accept(io, of, 0) : kind == PION_AIO_READ ? pion_aio_read_at(io, of, 0, x, 32) : kind == PION_AIO_WRITE ? pion_aio_write_at(io, of, 0, x, 32) :
     kind == PION_AIO_SEND ? pion_aio_send(io, of, x, 32, 0) : pion_aio_recv(io, of, x, 32, 0), PION_AIO_E_CLOSED);
}
static void can_read(int fd) { IS(poll(&(struct pollfd){.fd = fd, .events = POLLIN}, 1, 10000), 1); }
static void clients_there(int fd, unsigned n) { /* so many wait to be let in */
  struct tcp_info x;
  for (x.tcpi_unacked = 0; x.tcpi_unacked < n; sched_yield()) IS(getsockopt(fd, IPPROTO_TCP, TCP_INFO, &x, &(socklen_t){sizeof x}), 0);
}
/* All that somebody reads from a file, after a while. Until then the kernel does not cancel that (11): it finds nothing of that name. */
static void *ends_late(void *p) {
  static const char all[16];
  fjob *j = p;
  nap(j->limit);
  pion_aio_test_refuse_uring(0);
  CHECK(write((int)j->a, all, sizeof all) == sizeof all);
  j->got = now_us();
  return NULL;
}
/* Whether the kernel still asks to be let in where this one is connected, though nobody has such a socket any more. */
static int still_asks(int fd) {
  char line[512], to[16];
  int n = 0;
  FILE *f = fopen("/proc/self/net/tcp", "re");
  CHECK(f != NULL);
  snprintf(to, sizeof to, ":%04X 02 ", (unsigned)port_of(fd, 1)); /* the port there, and SYN_SENT */
  while (fgets(line, sizeof line, f)) n += strstr(line, to) != NULL;
  fclose(f);
  return n;
}
static void fails_amid(fjob *j) {
  const int32_t kind = g_fails[j->limit].kind, how = g_fails[j->limit].how, when = g_fails[j->limit].when, over = g_fails[j->limit].over;
  const int reads = kind == PION_AIO_RECV || kind == PION_AIO_RECV_ALL, of_file = kind == PION_AIO_READ || kind == PION_AIO_WRITE;
  const int works = how == WORKS || how == SHORT, before = how == GONE || works || when & (HAS_CANCELED | IN_CLOSE); /* whether the kernel has it, and then the ring fails */
  int raw, other = -1, next_to = -1, kept = -1, door[2] = {-1, -1}, ends[2] = {-1, -1};
  char x[32] = "", due[32] = "";
  pion_aio_done d;
  int64_t io = j->io, l = pion_aio_listen(io, "127.0.0.1", 9, 0), c = pair_with(io, l, &raw, when & BIG ? 4096 : 0);
  const int beside = how == UNTOLD && (when & BEFORE); /* then a file is read as well, and that only ends while the close waits */
  int64_t f = of_file || beside ? slow_file(io, kind == PION_AIO_WRITE, when & (HEARD | UNHEARD), ends) : 0, b = pion_aio_batch_open(io, 2, when & BIG ? 8 << 20 : 16);
  const int64_t of = kind == PION_AIO_ACCEPT ? l : of_file ? f : c, near = (when & (UNHEARD | BEHIND)) && kind != PION_AIO_ACCEPT ? pair(io, l, &next_to) : 0;
  CHECK(b > 0);
  if (when & UNHEARD) {
    if (near) { /* what it has is there first */
      CHECK(put(next_to, "x", 1) == 1);
      can_read(pion_aio_test_fd(near));
    }
    sub(b, near ? PION_AIO_RECV : kind, near ? near : l, 2);
  }
  if (how == REFUSED && !before) kept = ring_apart(b);
  if (when & NO_ROOM) { buf_of(b); buf_of(b); }
  int64_t o = kind == PION_AIO_CONNECT ? pion_aio_batch_connect(b, "127.0.0.1", 9, shut_door(door), 1) : kind == PION_AIO_RECV_ALL ? all_of(b, c, 1) :
              kind == PION_AIO_TIMER ? pion_aio_batch_submit(b, kind, 0, 0, 0, 0, 60000, 1) : sub(b, kind, of, 1);
  CHECK(o > 0);
  if (beside) sub(b, PION_AIO_READ, f, 2);
  if (before) {
    IS(pion_aio_batch_wait(b, &d, 1, 1), 0);
    if (how == REFUSED || how == GONE) kept = ring_apart(b);
    if (when & HAS_CANCELED) pion_aio_batch_cancel(b, o);
  }
  for (int after = 0; after < 2; after++) {
    if (when & (after ? AFTER : BEFORE)) {
      if (kind == PION_AIO_ACCEPT) {
        if (when & UNHEARD) next_to = raw_to(pion_aio_port(io, l));
        other = raw_to(pion_aio_port(io, l));
        if (!after && how == LOST) clients_there(pion_aio_test_fd(l), when & UNHEARD ? 2 : 1);
      } else if (when & PEER_RESETS) { reset_by_peer(raw); raw = -1; }
      else if (when & PEER_ENDS) CHECK(!shutdown(raw, SHUT_WR));
      else CHECK(put(raw, "some ", 5) == 5);
      if (!after && how == LOST && kind != PION_AIO_ACCEPT) can_read(pion_aio_test_fd(of));
      if (reads && !(when & (HEARD | PEER_ENDS))) strcat(due, "some ");
    }
    if (after) break;
    if (how == LOST) pion_aio_test_lose_ring();
    if (how == UNTOLD) pion_aio_test_lose_answer(0);
    if (works || (when & IN_CLOSE)) continue;
    /* If something comes, the call that fails waits for it: with an older kernel a thread of its own does the write, and may have to wait for a processor. */
    const int32_t n = pion_aio_batch_wait(b, &d, 1, when & (BEFORE | HEARD | UNHEARD) ? 10000 : 10);
    if (when & (HEARD | UNHEARD)) {
      IS(n, 1);
      IS(d.tag, when & HEARD ? 1 : 2);
      if (when & HEARD) IS(d.res, reads ? 5 : 0);
      if (d.made) pion_aio_close(io, d.made);
      if (kind == PION_AIO_RECV_ALL && (when & HEARD)) CHECK(pion_aio_batch_wait(b, &d, 1, 10) < 0 || d.res < 0); /* it only waited, and cannot any more */
      if (kind == PION_AIO_WRITE && (when & UNHEARD)) can_read(ends[0]); /* it is done */
    } else CHECK(n < 0 || ((when & HAS_CANCELED) && d.res == PION_AIO_E_CANCELED));
  }
  if (when & BEHIND) sub(b, PION_AIO_RECV, near, 2); /* the kernel never hears of it, nor does the program of that */
  if (how == REFUSED) CHECK(dup2(kept, pion_aio_test_batch_fd(b)) >= 0);
  if (kept >= 0) close(kept);
  void *place = (void *)(uintptr_t)pion_aio_test_bufs(b);
  const int32_t rings = pion_aio_test_rings_kept();
  const int32_t fails = how == SHORT ? 3 : when & THRICE ? 2 : 0;
  if (fails) pion_aio_test_ring_short(0, when & THRICE ? EBADF : (j->limit + j->nth) % 2 ? EAGAIN : ENOMEM, fails);
  fjob late = {.a = ends[1], .limit = 100};
  pthread_t t;
  if (beside) {
    pion_aio_test_refuse_uring(11);
    CHECK(!pthread_create(&t, NULL, ends_late, &late));
  }
  const int64_t from = now_us();
  pion_aio_batch_close(b);
  if (fails) IS(pion_aio_test_ring_short(0, 0, 0), fails);
  if (kind == PION_AIO_CONNECT) IS(still_asks(door[1]), 0);
  if (beside) {
    CHECK(!pthread_join(t, NULL));
    if (late.got - from < 900000) IS(pion_aio_is_open(f), 1); /* else it came too late */
  }
  if (!works) CHECK(pion_aio_test_rings_kept() <= rings); /* the next batch gets another one */
  const int is_over = !pion_aio_is_open(of), only_waits = j->waits && kind == PION_AIO_RECV_ALL && !(when & UNHEARD);
  if (only_waits || over >= 0) IS(is_over, only_waits ? 0 : over);
  /* The kernel may still be at that: nobody heard of its end, closing a file ends nothing, and since Linux 6.1 the first of these rings ends nothing by itself. */
  if (is_over && !(when & AFTER) && (how == UNTOLD || (how == GONE && (of_file || (reads && !j->nth && since_linux(6, 1)))))) CHECK(!msync(place, 1, MS_ASYNC));
  if (kind == PION_AIO_SEND && (when & HEARD)) raw_read(raw, x, 16);
  if (is_over) hears_closed(io, of, kind);
  if (of == c && is_over) {
    static char much[1 << 16];
    while (raw >= 0 && get(raw, much, sizeof much) > 0) {} /* whoever is at its other end hears that, too */
  } else if (when & PEER_ENDS) { /* that is there for whoever asks next, and there is a way back */
    IS(pion_aio_recv(io, c, x, 32, 5000), 0);
    IS(pion_aio_send(io, c, "back", 4, 5000), 0);
    raw_read(raw, x, 4);
  } else still_talks(io, c, raw, due, (j->limit + j->nth) % 2);
  if (near) still_talks(io, near, next_to, "", j->nth % 2);
  if (kind == PION_AIO_ACCEPT && (how == LOST || how == GONE) && other >= 0) { /* it was let in, and nobody heard of that */
    CHECK(get(other, x, 1) <= 0);
    hang_up(other);
    other = -1;
  }
  if (of != l || !is_over) { /* a connection that is made then is as good as any */
    if (other < 0) other = raw_to(pion_aio_port(io, l));
    int64_t next = pion_aio_accept(io, l, 5000);
    CHECK(next > 0);
    still_talks(io, next, other, "", (j->limit + j->nth) % 2);
    pion_aio_close(io, next);
  }
  pion_aio_close(io, c);
  pion_aio_close(io, l);
  if (f) pion_aio_close(io, f);
  if (near) pion_aio_close(io, near);
  hang_up_all((const int[]){raw, other, next_to, door[0], door[1], ends[0], ends[1]}, 7);
}
/* Only a lost answer has a limit of time: without one what the kernel does not cancel runs to its end. */
static void runs_to_its_end(void) {
  int ends[2];
  pthread_t t;
  pion_aio_done d;
  int64_t io = pion_aio_open(PION_AIO_URING, 4), f = slow_file(io, 0, 0, ends), b = pion_aio_batch_open(io, 1, 16);
  pion_aio_test_refuse_uring(11);
  sub(b, PION_AIO_READ, f, 1);
  pion_aio_test_lose_ring();
  CHECK(pion_aio_batch_wait(b, &d, 1, 1) < 0);
  fjob late = {.a = ends[1], .limit = 1200};
  CHECK(!pthread_create(&t, NULL, ends_late, &late));
  pion_aio_batch_close(b);
  CHECK(!pthread_join(t, NULL));
  IS(pion_aio_is_open(f), 1);
  pion_aio_close(io, f);
  hang_up_all(ends, 2);
  IS(pion_aio_shutdown(io), 0);
}
/* A call of its own, at a connection or a listener. */
static void own_call(fjob *j) {
  char x[4];
  j->got = j->limit == PION_AIO_ACCEPT ? pion_aio_accept(j->io, j->a, 20000) : pion_aio_recv(j->io, j->a, x, 4, 20000);
}
static void *own_call_outside(void *p) { own_call(p); return NULL; }
/* Whoever else waits at what the close of such a batch closes hears that: another batch, in both directions, and a call of its own. */
static void fails_for_others(fjob *j) {
  for (int sends = 0; sends < 2; sends++) {
    const int32_t kind = sends ? PION_AIO_RECV : PION_AIO_ACCEPT;
    int raw;
    pthread_t t;
    pion_aio_done d;
    int64_t io = j->io, l = pion_aio_listen(io, "127.0.0.1", 9, 0), c = pair_with(io, l, &raw, 4096), of = sends ? c : l;
    int64_t b = pion_aio_batch_open(io, 1, 8), others = pion_aio_batch_open(io, 2, 8 << 20);
    fjob call = {.f = own_call, .io = io, .a = of, .limit = kind};
    sub(b, kind, of, 1);
    sub(others, kind, of, 1);
    if (sends) sub(others, PION_AIO_SEND, of, 1);
    IS(pion_aio_batch_wait(b, &d, 1, 1), 0);
    IS(pion_aio_batch_wait(others, &d, 1, 1), 0);
    if (j->id) {
      IS(pion_aio_group_enter(io), 0);
      fgo(&call);
    } else CHECK(!pthread_create(&t, NULL, own_call_outside, &call));
    IS(pion_aio_sleep(io, 5), 0);
    int kept = ring_apart(b);
    CHECK(pion_aio_batch_wait(b, &d, 1, 1) < 0);
    IS(pion_aio_is_open(of), 1);
    close(kept);
    pion_aio_batch_close(b);
    for (int i = 0; i <= sends; i++) IS(one(others).res, PION_AIO_E_CLOSED);
    if (j->id) pion_aio_group_exit();
    else CHECK(!pthread_join(t, NULL));
    IS(call.got, PION_AIO_E_CLOSED);
    hears_closed(io, of, kind);
    pion_aio_batch_close(others);
    pion_aio_close(io, c);
    pion_aio_close(io, l);
    hang_up(raw);
  }
}
/* Something of each kind under way at once, and one failure after the other on the same `Io`: none leaves more open than the one before. What it was for goes on, but for
 * the last of four each time, and then all is made anew. */
static void fails_again(fjob *j) {
  int64_t io = j->io, l = 0, c = 0, f[2] = {0};
  int fd[7], handles = 0, fds = 0;
  for (int i = 0; i < 12; i++) {
    const int how = (int[]){LOST, REFUSED, SHORT, GONE}[i % 4];
    pion_aio_done d;
    if (i % 4 == 0) {
      l = pion_aio_listen(io, "127.0.0.1", 9, 0);
      c = pair(io, l, &fd[0]);
      for (int k = 0; k < 2; k++) f[k] = slow_file(io, k, 0, &fd[1 + 2 * k]);
    }
    int64_t b = pion_aio_batch_open(io, 6, 16);
    sub(b, PION_AIO_RECV, c, 1);
    sub(b, PION_AIO_ACCEPT, l, 1);
    sub(b, PION_AIO_READ, f[0], 1);
    sub(b, PION_AIO_WRITE, f[1], 1);
    CHECK(pion_aio_batch_connect(b, "127.0.0.1", 9, shut_door(&fd[5]), 1) > 0);
    CHECK(pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 60000, 1) > 0);
    IS(pion_aio_batch_wait(b, &d, 1, 1), 0);
    int kept = how == LOST || how == SHORT ? -1 : ring_apart(b);
    if (how == LOST) pion_aio_test_lose_ring();
    if (how == SHORT) pion_aio_test_ring_short(0, i / 4 % 2 ? EAGAIN : ENOMEM, 3);
    else CHECK(pion_aio_batch_wait(b, &d, 1, 1) < 0);
    if (how == REFUSED) CHECK(dup2(kept, pion_aio_test_batch_fd(b)) >= 0);
    if (kept >= 0) close(kept);
    pion_aio_batch_close(b);
    IS(pion_aio_test_ring_short(0, 0, 0), how == SHORT ? 3 : 0);
    IS(still_asks(fd[6]), 0);
    hang_up_all(&fd[5], 2);
    for (int k = 0; k < 4; k++) IS(pion_aio_is_open((int64_t[]){c, l, f[0], f[1]}[k]), how != GONE);
    if (how != GONE) { still_talks(io, c, fd[0], "", i % 2); continue; }
    hang_up_all(fd, 5);
    if (i > 3) left_nothing(handles, fds);
    handles = pion_aio_test_open_handles();
    fds = count_fds();
  }
}
/* The next one of this batch, without an end to the wait, and so often the kernel had no memory until then. */
static void next_is(int64_t b, int64_t tag, int32_t res, int32_t calls) {
  pion_aio_done d;
  IS(pion_aio_batch_wait(b, &d, 1, -1), 1);
  IS(d.tag, tag);
  IS(d.res, res);
  IS(pion_aio_test_ring_short(0, 0, 0), calls);
}
static void wakes_batch(fjob *j) { /* as another task of its thread, or without tasks as another thread: both go on meanwhile */
  if (j->limit) nap(5);
  else IS(pion_aio_sleep(j->io, 5), 0);
  IS(pion_aio_batch_wake(j->a), 0);
}
static void *wakes_outside(void *p) { wakes_batch(p); return NULL; }
/* The kernel has no memory for what it is told, once, a few times or until further notice. Then it takes nothing and never tells of that, so whoever waits
 * may not sleep until it does. */
static void runs_short(fjob *j) {
  const int64_t io = j->io, l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  const int at_tasks = j->nth > 2;
  int raw;
  const int64_t c = pair(io, l, &raw);
  for (int k = 0; k < 4; k++) {
    const int32_t error = k % 2 ? ENOMEM : EAGAIN, calls = k < 2 ? 1 : 3;
    int64_t b = pion_aio_batch_open(io, 8, 16), o;
    pthread_t t;
    pion_aio_done d;
    char x[2];
    CHECK(put(raw, "a", 1) == 1); /* what it is for is there already */
    sub(b, PION_AIO_RECV, c, 1);
    pion_aio_test_ring_short(0, error, calls);
    next_is(b, 1, 1, calls);
    sub(b, PION_AIO_RECV, c, 2);
    pion_aio_test_ring_short(0, error, calls);
    IS(pion_aio_batch_wait(b, &d, 1, 5), 0); /* or comes when the time was over */
    CHECK(put(raw, "b", 1) == 1);
    next_is(b, 2, 1, calls);
    o = sub(b, PION_AIO_RECV, c, 3);
    IS(pion_aio_batch_wait(b, &d, 1, 1), 0);
    pion_aio_batch_cancel(b, o);
    pion_aio_test_ring_short(0, error, calls);
    next_is(b, 3, PION_AIO_E_CANCELED, calls);
    sub(b, PION_AIO_RECV, c, 4);
    pion_aio_batch_waker(b);
    for (int of_tasks = 0; of_tasks <= (j->nth == 3); of_tasks++) { /* then it is the ring of the thread that has no news for this task, and only that `Io` has one */
      pion_aio_test_ring_short(of_tasks, error, of_tasks ? calls : -1);
      IS(pion_aio_batch_wait(b, &d, 1, 5), 0);
      fjob other = {.f = wakes_batch, .io = io, .a = b, .limit = !at_tasks};
      if (at_tasks) {
        IS(pion_aio_group_enter(io), 0);
        fgo(&other);
      } else CHECK(!pthread_create(&t, NULL, wakes_outside, &other));
      const int64_t from = now_us();
      CHECK(pion_aio_test_ring_short(of_tasks, error, of_tasks ? calls : -1) > 0);
      IS(pion_aio_batch_wait(b, &d, 1, -1), 0);
      const int32_t again = pion_aio_test_ring_short(0, 0, 0);
      CHECK(again > 0 && again <= 4 + 2 * (now_us() - from) / 1000); /* it rests in between */
      if (at_tasks) pion_aio_group_exit();
      else CHECK(!pthread_join(t, NULL));
    }
    sub(b, PION_AIO_RECV, c, 5); /* and the close comes before the kernel has heard of it */
    pion_aio_test_ring_short(0, error, calls);
    pion_aio_batch_close(b);
    IS(pion_aio_test_ring_short(0, 0, 0), calls);
    /* With nothing under way the ring is kept for the next batch, but not if the kernel first has to hear that it waits for a cancel of this task no more. */
    b = pion_aio_batch_open(io, 1, 16);
    CHECK(put(raw, "c", 1) == 1);
    sub(b, PION_AIO_RECV, c, 6);
    next_is(b, 6, 1, 0);
    pion_aio_test_ring_short(0, error, -1);
    pion_aio_batch_close(b);
    IS(pion_aio_test_ring_short(0, 0, 0), at_tasks);
    CHECK(put(raw, "d", 1) == 1);
    IS(pion_aio_recv(io, c, x, 2, 5000), 1);
    CHECK(x[0] == 'd');
  }
  /* Nor for the answer to a cancel: that is missed by nobody, but a batch that took over this ring would be told of it. */
  for (int i = 0; i < 2; i++) {
    const int64_t b = pion_aio_batch_open(io, 1, 16), o = sub(b, PION_AIO_RECV, c, 1);
    pion_aio_done d;
    IS(pion_aio_batch_wait(b, &d, 1, 1), 0);
    if (i) CHECK(put(raw, "e", 1) == 1);
    else {
      pion_aio_batch_cancel(b, o);
      pion_aio_test_lose_answer(1);
    }
    IS(one(b).res, i ? 1 : PION_AIO_E_CANCELED);
    pion_aio_batch_close(b);
  }
  still_talks(io, c, raw, "", 1);
  pion_aio_close(io, c);
  pion_aio_close(io, l);
  hang_up(raw);
}
static void test_rings_fail(void) {
  static const struct { int32_t as, old, task; } at[] = {{PION_AIO_URING, 0, 0}, {PION_AIO_URING, 1, 0}, {PION_AIO_FIBERS, 0, 0}, {PION_AIO_FIBERS, 0, 1}, {PION_AIO_AUTO, 0, 1}};
  const int cases = (int)(sizeof g_fails / sizeof *g_fails);
  for (int w = 0; w < 5; w++) {
    pion_aio_test_old_ring(at[w].old);
    for (int i = 0; i < cases + 3; i++) {
      if (i < cases && g_fails[i].how == UNTOLD && w % 3) continue; /* it takes a second */
      int handles = pion_aio_test_open_handles(), fds = count_fds();
      fjob j = {.f = i < cases ? fails_amid : i == cases ? fails_for_others : i == cases + 1 ? fails_again : runs_short, .io = pion_aio_open(at[w].as, 4), .limit = i, .nth = w, .waits = at[w].old}; /* an old ring takes nothing for a standing receive, it only waits */
      if (getenv("SHOW")) fprintf(stderr, "ring %d fails, case %d\n", w, i);
      if (at[w].task) {
        IS(pion_aio_group_enter(j.io), 0);
        fgo(&j);
        pion_aio_group_exit();
      } else j.f(&j);
      IS(pion_aio_shutdown(j.io), 0);
      left_nothing(handles, fds);
    }
    pion_aio_test_old_ring(0);
  }
  runs_to_its_end();
}
/* Without memory the kernel takes nothing, here because a filter says so to this thread, and for the ring of its tasks as well. Whoever waits goes on with that.
 * Where there is no room for more a batch gives up after a while, and by none of the errors that say to try again (`IoError::busy`), since it never works again. */
static void has_no_memory(fjob *j) {
  struct sock_filter f[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_io_uring_enter, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (uint32_t)j->a),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  struct sock_fprog prog = {sizeof f / sizeof *f, f};
  pion_aio_done d;
  int64_t b = pion_aio_batch_open(j->io, 6, 1), o = pion_aio_batch_submit(b, PION_AIO_TIMER, 0, 0, 0, 0, 60000, 0);
  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog)) {
    printf("io_uring without memory skipped: no filter allowed here\n");
    pion_aio_batch_close(b);
    return;
  }
  IS(pion_aio_batch_wait(b, &d, 1, 20), 0);
  pion_aio_batch_cancel(b, o);
  IS(one(b).res, PION_AIO_E_CANCELED);
  fills_ring(b, j->nth, -EIO);
}
static void *no_memory_for_thread(void *p) {
  fjob *j = p;
  if (!j->nth) { has_no_memory(j); return NULL; }
  IS(pion_aio_group_enter(j->io), 0);
  fgo(j);
  pion_aio_group_exit();
  return NULL;
}
static void test_ring_no_memory(void) {
  for (int i = 0; i < 4; i++) {
    int handles = pion_aio_test_open_handles(), fds = count_fds();
    pthread_t t;
    fjob j = {.f = has_no_memory, .io = pion_aio_open(i < 2 ? PION_AIO_URING : PION_AIO_FIBERS, 4), .nth = i / 2, .a = i % 2 ? ENOMEM : EAGAIN}; /* the former from the first call of a thread */
    CHECK(!pthread_create(&t, NULL, no_memory_for_thread, &j) && !pthread_join(t, NULL));
    IS(pion_aio_shutdown(j.io), 0);
    left_nothing(handles, fds);
  }
}
/* With lazy UD_BELL arming, a busy io_uring thread that never sleeps (s->armed == 0) still observes cross-thread cancels via
 * userspace `s->told` checks in `ring_ask`. */
static struct {
  _Atomic int32_t turns, done;
  _Atomic int64_t sleeper;
} g_busy_cancel;
static void busy_cancel_sleeper(fjob *j) {
  atomic_store(&g_busy_cancel.sleeper, j->id);
  j->got = pion_aio_sleep(j->io, 60000);
  atomic_store(&g_busy_cancel.done, 1);
}
static void busy_cancel_spinner(fjob *j) {
  while (!atomic_load(&g_busy_cancel.done)) {
    pion_aio_check(j->io);
    atomic_fetch_add(&g_busy_cancel.turns, 1);
  }
}
static void *busy_cancel_from_outside(void *p) {
  (void)p;
  UNTIL(atomic_load(&g_busy_cancel.sleeper) > 0 && atomic_load(&g_busy_cancel.turns) >= 200);
  pion_aio_task_cancel(atomic_load(&g_busy_cancel.sleeper));
  return NULL;
}
static void test_rings_busy_cancel(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 100);
  CHECK(io > 0);
  atomic_store(&g_busy_cancel.turns, 0);
  atomic_store(&g_busy_cancel.done, 0);
  atomic_store(&g_busy_cancel.sleeper, 0);
  fjob sleeper = {.f = busy_cancel_sleeper, .io = io}, spinner = {.f = busy_cancel_spinner, .io = io};
  pthread_t t;
  CHECK(!pthread_create(&t, NULL, busy_cancel_from_outside, NULL));
  IS(pion_aio_group_enter(io), 0);
  fgo(&sleeper);
  fgo(&spinner);
  pion_aio_group_exit();
  CHECK(!pthread_join(t, NULL));
  IS(sleeper.got, PION_AIO_E_CANCELED);
  IS(pion_aio_shutdown(io), 0);
}
static void test_rings(void) {
  RUN(test_rings_busy_cancel());
  RUN(test_rings_none_for_threads(0));
  RUN(test_rings_none_for_threads(1));
  RUN(test_rings_fail());
  RUN(test_ring_no_memory());
  RUN(test_rings_direct());
  RUN(test_rings_few(PION_AIO_FIBERS, 1));
  RUN(test_rings_few(PION_AIO_FIBERS, 2));
  RUN(test_rings_few(PION_AIO_URING, 1));
  RUN(test_rings_given_back());
  RUN(test_rings_crowd());
  RUN(test_rings_io_each(PION_AIO_FIBERS, 1));
  RUN(test_rings_io_each(PION_AIO_FIBERS, 2));
  RUN(test_rings_io_each(PION_AIO_AUTO, 1));
  RUN(test_rings_taken_away());
  RUN(test_rings_fork());
  RUN(test_rings_fork_amid());
  RUN(test_rings_meanwhile());
  RUN(test_rings_fork_canceled());
  RUN(test_rings_two_kinds());
  RUN(test_rings_mixed());
  pion_aio_test_as_child(1); /* so there no ring reads or sends, and each wait has a bell */
  RUN(test_rings_mixed());
  pion_aio_test_as_child(0);
  RUN(test_rings_give_way(PION_AIO_FIBERS, 0));
  RUN(test_rings_give_way(PION_AIO_FIBERS, 1));
  RUN(test_rings_give_way(PION_AIO_URING, 0));
  RUN(test_rings_give_way(PION_AIO_EPOLL, 0));
  RUN(test_rings_give_way(PION_AIO_THREADS, 0));
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
  RUN(test_rings_give_way_memory());
#endif
  RUN(test_rings_give_way_together());
}
