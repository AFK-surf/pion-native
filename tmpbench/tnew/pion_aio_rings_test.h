/* The rings that threads keep for their next group or batch: few are opened, and none stays for long. A part of
 * `pion_aio_test.c`, Linux only. */
int32_t pion_aio_test_rings(void), pion_aio_test_rings_kept(void), pion_aio_test_rings_unused(void), pion_aio_test_give_way(int32_t err);
typedef struct { int32_t opened; int64_t at; } rings;
static rings rings_now(void) {
  pion_aio_test_rings_back();
  return (rings){pion_aio_test_rings(), now_us()};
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
  for (int i = 0; i < 100; i++) one_group(j->io, i % 3 ? i % 3 - 2 : i % 20 == 0);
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
/* One group or batch after the other needs one ring, not one each: the kernel frees those that are closed much later than a
 * program can open them, and that takes the memory of the whole machine. */
static void test_rings_few(int mode, int32_t cores) {
  g_cores = cores;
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
  }
  /* A small one is no use for a large batch, but the other way round. */
  rings before = rings_now();
  many_batches(&j);
  few_rings(before, 3);
  before = rings_now();
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_group_exit();
  few_rings(before, 3 + 1 + (cores > 1));
  /* Nothing of a batch that is over is left in its ring. */
  CHECK(waits_in_rings() <= pion_aio_test_rings_kept() + (cores > 1));
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_test_rings_kept(), 0);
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
    pion_aio_test_rings_unused();
    stayed = pion_aio_test_rings_kept();
  }
  IS(stayed, 1);
  pion_aio_test_rings_unused();
  IS(pion_aio_test_rings_kept(), 0);
  one_group(io, 0);
  one_batch(io, l, 8);
  for (int i = 0; pion_aio_test_rings_kept(); i++) { CHECK(i < 1000); nap(10); }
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
/* A thread that keeps two rings again each time it is asked, and goes with -1. */
static _Atomic int g_asked, g_kept_two;
static void *keeps_two(void *p) {
  fjob *j = p;
  for (int did = 0, now;;) {
    while ((now = atomic_load(&g_asked)) == did) nap(1);
    if (now < 0) return NULL;
    one_group(j->io, -1);
    pion_aio_batch_close(pion_aio_batch_open(j->io, 4, 64));
    atomic_store(&g_kept_two, did = now);
  }
}
static void keep_two(void) {
  int n = atomic_load(&g_asked) + 1;
  pion_aio_test_rings_back();
  atomic_store(&g_asked, n);
  while (atomic_load(&g_kept_two) != n) nap(1);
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
enum { W_ACCEPT, W_ACCEPTS, W_CONNECT, W_CONNECTS, W_LISTEN, W_UDP, W_FILE, W_DIR, W_NAME, W_BATCH, W_IO, W_GROUP, WANTS };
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
    case W_BATCH: return pion_aio_batch_open(io, 100, 64);
    case W_IO: return pion_aio_open(PION_AIO_URING, 4);
    case W_GROUP: return pion_aio_group_enter(io);
    case W_ACCEPTS: CHECK(pion_aio_batch_submit(b, PION_AIO_ACCEPT, l, 0, 0, 0, 0, 1) > 0); break;
    default: CHECK(pion_aio_batch_connect(b, "127.0.0.1", 9, port, 1) > 0);
  }
  d = one(b);
  return d.res < 0 ? d.res : d.made;
}
/* What is kept for later never keeps anything else from getting a descriptor. `spare`: of the two or three that this one wants
 * so many are there still, so that another call of it finds none. */
static void test_rings_give_way(int mode) {
  int64_t keeps = pion_aio_open(PION_AIO_FIBERS, 100), io = pion_aio_open(mode, 100), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  int64_t b = pion_aio_batch_open(io, 4, 64), addr[4];
  fjob j = {.io = keeps};
  pthread_t t;
  CHECK(keeps > 0 && io > 0 && l > 0 && b > 0);
  CHECK(pion_aio_lookup(io, "localhost", 9, 1, 1, addr, 1) > 0); /* the resolver has read by now how to go about it */
  atomic_store(&g_asked, 0);
  atomic_store(&g_kept_two, 0);
  CHECK(!pthread_create(&t, NULL, keeps_two, &j));
  for (int i = 0; i < 3 * WANTS; i++) {
    int what = i / 3, kept = i % 3 != 2, spare = i % 3 == 1;
    if ((what == W_GROUP && mode != PION_AIO_FIBERS) || (spare && what < (mode == PION_AIO_THREADS ? W_IO : W_BATCH))) continue;
    int comes = what == W_ACCEPT || what == W_ACCEPTS, raw = comes ? raw_to(pion_aio_port(io, l)) : -1;
    fill_up(kept);
    if (spare) close(g_full.fd[--g_full.n]);
    int64_t got = asks_for(what, io, l, b);
    int32_t left = pion_aio_test_rings_kept();
    unfill();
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
  atomic_store(&g_asked, -1);
  CHECK(!pthread_join(t, NULL));
  pion_aio_batch_close(b);
  IS(pion_aio_shutdown(io), 0);
  IS(pion_aio_shutdown(keeps), 0);
}
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__) /* they have more than any limit allows */
/* Nor from getting memory. */
static void test_rings_give_way_memory(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 100);
  CHECK(io > 0);
  for (int keeps = 1; keeps >= 0; keeps--) {
    struct rlimit had;
    long pages;
    free(malloc(100000)); /* this much `malloc` has for itself then */
    pion_aio_test_rings_back();
    if (keeps) one_group(io, -1);
    FILE *f = fopen("/proc/self/statm", "r");
    CHECK(f && fscanf(f, "%ld", &pages) == 1 && !fclose(f) && !getrlimit(RLIMIT_AS, &had));
    CHECK(!setrlimit(RLIMIT_AS, &(struct rlimit){(rlim_t)(pages * sysconf(_SC_PAGESIZE)), had.rlim_max}));
    int32_t kept = pion_aio_test_rings_kept();
    int64_t b = pion_aio_batch_open(io, 4, 64);
    CHECK(!setrlimit(RLIMIT_AS, &had));
    if (kept || !keeps) CHECK(kept ? b > 0 : b == -ENOMEM);
    if (b > 0) pion_aio_batch_close(b);
  }
  IS(pion_aio_shutdown(io), 0);
}
#endif
/* Several find none at the same time, and only one of them closes the kept rings: the others have to get theirs all the same. */
static _Atomic int g_together;
static void *asks_too(void *p) {
  fjob *j = p;
  atomic_fetch_add(&g_together, 1);
  while (atomic_load(&g_together) >= 0) {}
  j->got = pion_aio_udp_open(j->io, "127.0.0.1", 9, 0);
  return NULL;
}
static void test_rings_give_way_together(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 100);
  fjob j = {.io = io}, k[4];
  pthread_t t, w[4];
  CHECK(io > 0);
  atomic_store(&g_asked, 0);
  atomic_store(&g_kept_two, 0);
  CHECK(!pthread_create(&t, NULL, keeps_two, &j));
  for (int i = 0; i < 100; i++) {
    atomic_store(&g_together, 0);
    for (int n = 0; n < 4; n++) { k[n] = (fjob){.io = io}; CHECK(!pthread_create(&w[n], NULL, asks_too, &k[n])); }
    while (atomic_load(&g_together) < 4) sched_yield();
    fill_up(1); /* two rings have as many as they want */
    atomic_store(&g_together, -100);
    for (int n = 0; n < 4; n++) CHECK(!pthread_join(w[n], NULL));
    unfill();
    for (int n = 0; n < 4; n++) { CHECK(k[n].got > 0); pion_aio_close(io, k[n].got); }
  }
  atomic_store(&g_asked, -1);
  CHECK(!pthread_join(t, NULL));
  IS(pion_aio_shutdown(io), 0);
}
/* However many threads there are, only so many rings are kept. And when all of those threads go on and on, so many are not
 * closed in a second that the kernel would be behind again. */
enum { GUESTS = 100, MOST_KEPT = 64, MOST_CLOSED = 256 };
static _Atomic int g_crowd;
static void crowd_waits(int n) { while (atomic_load(&g_crowd) < n) nap(1); }
static void *in_a_crowd(void *p) {
  fjob *j = p;
  IS(pion_aio_group_enter(j->io), 0);
  atomic_fetch_add(&g_crowd, 1);
  crowd_waits(GUESTS); /* each has one open */
  pion_aio_group_exit();
  atomic_fetch_add(&g_crowd, 1);
  crowd_waits(2 * GUESTS + 1);
  for (int i = 0; i < 50; i++) one_group(j->io, -1);
  atomic_fetch_add(&g_crowd, 1);
  crowd_waits(3 * GUESTS + 2);
  return NULL;
}
static void test_rings_crowd(void) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 200);
  fjob j = {.io = io};
  pthread_t t[GUESTS];
  CHECK(io > 0);
  atomic_store(&g_crowd, 0);
  rings before = rings_now();
  for (int i = 0; i < GUESTS; i++) CHECK(!pthread_create(&t[i], NULL, in_a_crowd, &j));
  crowd_waits(2 * GUESTS);
  CHECK(pion_aio_test_rings_kept() <= MOST_KEPT);
  atomic_fetch_add(&g_crowd, 1);
  crowd_waits(3 * GUESTS + 1);
  few_rings(before, GUESTS + MOST_CLOSED);
  /* And that bound is not the one of those who find no descriptor. */
  fill();
  int64_t kept = pion_aio_test_rings_kept(), s = pion_aio_udp_open(io, "127.0.0.1", 9, 0);
  unfill();
  CHECK(!kept || s > 0);
  atomic_fetch_add(&g_crowd, 1);
  for (int i = 0; i < GUESTS; i++) CHECK(!pthread_join(t[i], NULL));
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
    pion_aio_test_rings_unused();
    if (p) pion_aio_test_rings_back();
    sched_yield();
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
  pid_t child = fork();
  CHECK(child >= 0);
  if (!child) {
    alarm(30);
    IS(pion_aio_test_rings_kept(), 0);
    IS(open_now(), fds - 2 * kept);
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
static void test_rings(void) {
  RUN(test_rings_few(PION_AIO_FIBERS, 1));
  RUN(test_rings_few(PION_AIO_FIBERS, 2));
  RUN(test_rings_few(PION_AIO_URING, 1));
  RUN(test_rings_given_back());
  RUN(test_rings_crowd());
  RUN(test_rings_io_each());
  RUN(test_rings_taken_away());
  RUN(test_rings_fork());
  RUN(test_rings_give_way(PION_AIO_FIBERS));
  RUN(test_rings_give_way(PION_AIO_URING));
  RUN(test_rings_give_way(PION_AIO_EPOLL));
  RUN(test_rings_give_way(PION_AIO_THREADS));
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
  RUN(test_rings_give_way_memory());
#endif
  RUN(test_rings_give_way_together());
}
