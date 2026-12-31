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
/* Each `Io` is the last one, so it gives all back; but not one after the other without an end. */
static void test_rings_io_each(void) {
  rings before = rings_now();
  enum { IOS = 600 };
  for (int i = 0; i < IOS; i++) {
    int64_t io = pion_aio_open(PION_AIO_FIBERS, 4);
    CHECK(io > 0);
    one_group(io, -1);
    IS(pion_aio_shutdown(io), 0);
  }
  few_rings(before, 1 + MOST_CLOSED); /* those too with which it tries whether io_uring works */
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
/* How many a child has as it begins. The parent may have more than that says: it alone has what it is just closing, and a batch
 * whose ring broke keeps such ones for ever (`test_lost_ring`). */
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
static void test_rings(void) {
  RUN(test_rings_direct());
  RUN(test_rings_few(PION_AIO_FIBERS, 1));
  RUN(test_rings_few(PION_AIO_FIBERS, 2));
  RUN(test_rings_few(PION_AIO_URING, 1));
  RUN(test_rings_given_back());
  RUN(test_rings_crowd());
  RUN(test_rings_io_each());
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
