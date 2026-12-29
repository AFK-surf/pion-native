/* Names that the system knows from memory, on Linux: for those a task of `Fibers` asks by itself, in a third of the time. It has to be told what `stat`
 * says, and where the system would have to wait, or only knows what may be old by now, another thread asks. A part of `pion_aio_test.c`, included once. */
#include <linux/fuse.h>
#include <linux/openat2.h>
#include <sys/uio.h>
enum { NO_SUCH_CALL, NOT_NOW, KNOWN, MAY_BE_OLD };
/* Whether the system can tell from memory just now. */
static int is_known(const char *name, int32_t follow) {
  struct open_how how = {.flags = (uint64_t)(O_PATH | O_CLOEXEC | (follow ? 0 : O_NOFOLLOW)), .resolve = 0x20 /* RESOLVE_CACHED, Linux 5.12 */};
  struct statx x;
  int fd = (int)syscall(__NR_openat2, AT_FDCWD, name, &how, sizeof how);
  if (fd < 0) return errno == EAGAIN ? NOT_NOW : errno == ENOENT || errno == ENOTDIR || errno == ELOOP ? KNOWN : NO_SUCH_CALL;
  int e = statx(fd, "", AT_EMPTY_PATH | AT_STATX_DONT_SYNC, STATX_BASIC_STATS, &x);
  CHECK(!close(fd));
  return e ? NO_SUCH_CALL : x.stx_attributes_mask & 0x40 /* STATX_ATTR_NODUMP, for which musl has no name */ ? KNOWN : MAY_BE_OLD;
}
/* Whether it can at all: a mount anywhere on the machine has it say "not now". */
static int can_be_known(const char *name) {
  int r = NOT_NOW;
  for (int i = 0; i < 1000 && r == NOT_NOW; i++) r = is_known(name, 1);
  return r;
}
static int32_t stat_says(const char *name, int32_t follow, int64_t *out) {
  struct stat s;
  if (follow ? stat(name, &s) : lstat(name, &s)) return -errno;
#define AS_NS(t) ((int64_t)(t).tv_sec * 1000000000 + (t).tv_nsec)
  int kind = S_ISREG(s.st_mode) ? 0 : S_ISDIR(s.st_mode) ? 1 : S_ISLNK(s.st_mode) ? 2 : 3;
  const int64_t all[] = {kind, s.st_size, AS_NS(s.st_mtim), AS_NS(s.st_ctim), AS_NS(s.st_atim), (int64_t)s.st_ino, (int64_t)s.st_nlink};
  memcpy(out, all, sizeof all);
  return 0;
}
/* What a task is told is right in any case. Returns whether another thread was asked for it. */
static int asks_name(int64_t io, const char *name, int32_t follow) {
  int64_t want[7], got[7];
  int32_t e = stat_says(name, follow, want), before = pion_aio_test_asides();
  IS(pion_aio_path(io, PION_AIO_STAT, name, (int32_t)strlen(name), "", 0, follow, got), e);
  for (int i = 0; !e && i < 7; i++) IS(got[i], want[i]);
  int asked = pion_aio_test_asides() - before;
  CHECK(asked == 0 || asked == 1);
  return asked;
}
/* `kept`: a file system on this machine has all that it takes in memory. That there is no such name not each of them does. */
static const struct { const char *name; int32_t follow, kept; } g_names[] = {
    {"file", 1, 1}, {"file", 0, 1}, {"", 1, 1}, {"link", 1, 1}, {"link", 0, 1}, {"loose", 0, 1}, {"file/", 1, 1}, {"circle", 0, 1}, {"circle", 1, 1},
    {"loose", 1, 0}, {"none", 1, 0}, {"none/x", 1, 0}, {"file/x", 1, 0},
};
static char g_known[320]; /* the directory */
static void asks_for_known(fjob *j) {
  char name[400];
  snprintf(name, sizeof name, "%s/file", g_known);
  int tells = can_be_known(name);
  pion_aio_test_refuse_names(0);
  for (int round = 0;; round++) {
    int bad = -1, could = 0, asked = 0;
    for (int i = 0; i < (int)(sizeof g_names / sizeof *g_names) && bad < 0; i++) {
      snprintf(name, sizeof name, "%s/%s", g_known, g_names[i].name);
      (void)stat_says(name, g_names[i].follow, (int64_t[7]){0}); /* so that it lies there */
      could = is_known(name, g_names[i].follow);
      asked = asks_name(j->io, name, g_names[i].follow);
      if (could == MAY_BE_OLD || could == NO_SUCH_CALL) IS(asked, 1);
      else if (tells == KNOWN && g_names[i].kept ? could != KNOWN || asked : asked != (could != KNOWN)) bad = i;
    }
    if (bad < 0) break;
    SAY_WHY(round == 1000, "of \"%s\" the system could %stell from memory, and another thread was %sasked\n",
            g_names[bad].name, could == KNOWN ? "" : "not ", asked ? "" : "not ");
  }
  int could = is_known("/proc", 1), before = pion_aio_test_asides();
  IS(kind_at(j->io, "/proc", 1), 1);
  if (could == MAY_BE_OLD) IS(pion_aio_test_asides() - before, 1); /* all of it in memory, but that says nothing about its files */
  snprintf(name, sizeof name, "%s/file", g_known);
  static const int32_t refusals[] = {ENOSYS, EINVAL, EPERM, EACCES, EMFILE, ENFILE, ENOMEM, EAGAIN};
  for (int i = 0; i < 2 * (int)(sizeof refusals / sizeof *refusals); i++) {
    pion_aio_test_refuse_names(i & 1 ? -refusals[i / 2] : refusals[i / 2]);
    IS(asks_name(j->io, name, 1), 1);
  }
  pion_aio_test_refuse_names(0);
  j->got = tells;
}
static _Atomic int g_had_a_turn;
static void asks_until_then(fjob *j) {
  for (int asked = 0; !atomic_load(&g_had_a_turn); asked++) {
    CHECK(asked < 100); /* without a bound the other one would have its turn as soon as the system once does not know */
    IS(kind_at(j->io, g_known, 1), 1);
  }
}
static void has_a_turn(fjob *j) {
  (void)j;
  atomic_store(&g_had_a_turn, 1);
}
static _Atomic int g_looks;
static void counts_looks(int32_t at) { atomic_fetch_add(&g_looks, at == 28); }
/* Of `/proc` the system tells nothing by itself. Once eight in a row were like that, each look costs more than it is worth: then it looks at one in 64,
 * and at each again from the first one on that the system knows. */
static void asks_in_vain(fjob *j) {
  for (int round = 0;; round++) {
    pion_aio_test_refuse_names(0);
    atomic_store(&g_looks, 0);
    for (int i = 0; i < 192; i++) IS(kind_at(j->io, "/proc", 1), 1);
    int looks = atomic_load(&g_looks), before = pion_aio_test_asides();
    for (int i = 0; i < 64; i++) IS(kind_at(j->io, "/", 1), 1);
    int unseen = pion_aio_test_asides() - before;
    for (int i = 0; i < 7; i++) IS(kind_at(j->io, "/proc", 1), 1);
    before = pion_aio_test_asides();
    IS(kind_at(j->io, "/", 1), 1);
    int again = pion_aio_test_asides() - before;
    if (looks == 8 + 3 && unseen == 63 && !again) break;
    SAY_WHY(round == 100, "%d looks for 192 names in vain, then %d of 64 that it knows went to a thread, and %d behind 7 more\n", looks, unseen, again);
  }
}
/* What the system knows is said behind all that any call says first: that the task was canceled, that the `Io` is over, or a fake one, which has no names. */
static void asks_in_order(fjob *j) {
  int64_t st[7];
  const int64_t ios[] = {j->io, j->io, j->a, j->got};
  static const int32_t want[] = {PION_AIO_E_CANCELED, 0, PION_AIO_E_CLOSED, PION_AIO_E_INVALID};
  pion_aio_test_refuse_names(0);
  for (int i = 0; i < 4; i++) IS(pion_aio_path(ios[i], PION_AIO_STAT, g_known, (int32_t)strlen(g_known), "", 0, 1, st), want[i]);
}
static char g_leaves[400];
/* The others have their turn before it goes on with what it was told, and it does not ask again behind that: then the system might take its time. */
static void asks_name_once(fjob *j) {
  int64_t st[7];
  int before = pion_aio_test_asides();
  pion_aio_test_refuse_names(0);
  int32_t e = pion_aio_path(j->io, PION_AIO_STAT, g_leaves, (int32_t)strlen(g_leaves), "", 0, 1, st);
  if (pion_aio_test_asides() != before) return;
  CHECK(atomic_load(&g_had_a_turn));
  IS(e, 0);
  j->got = 1;
}
static void deletes_it(fjob *j) {
  (void)j;
  CHECK(!unlink(g_leaves));
  atomic_store(&g_had_a_turn, 1);
}
/* With one core, so that it is settled who has the first turn. */
static void names_by_turns(int tells) {
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 4), over = pion_aio_open(PION_AIO_FIBERS, 4), fake = pion_aio_fake_open(NULL, 0, 4);
  CHECK(io > 0 && over > 0 && fake > 0);
  IS(pion_aio_shutdown(over), 0);
  for (int i = 0; i < 8; i++) { /* now and then the system says "not now" */
    fjob j = {.f = asks_in_order, .io = io, .a = over, .got = fake};
    IS(pion_aio_group_enter(io), 0);
    fgo(&j);
    pion_aio_task_cancel(j.id);
    pion_aio_group_exit();
  }
  IS(pion_aio_shutdown(fake), 0);
  snprintf(g_leaves, sizeof g_leaves, "%s/leaves", g_known);
  for (int round = 0, once = tells != KNOWN; !once; round++) {
    SAY_WHY(round == 1000, "the system never knew from memory of a file that was just made\n");
    int fd = open(g_leaves, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    CHECK(fd >= 0 && !close(fd));
    atomic_store(&g_had_a_turn, 0);
    fjob j[2] = {{.f = asks_name_once, .io = io}, {.f = deletes_it, .io = io}};
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 2; i++) fgo(&j[i]);
    pion_aio_group_exit();
    once = j[0].got != 0;
  }
  IS(pion_aio_shutdown(io), 0);
}
static void test_names_in_vain(void) {
  if (can_be_known("/") != KNOWN || can_be_known("/proc") != MAY_BE_OLD) return;
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 4);
  CHECK(io > 0);
  fjob j = {.f = asks_in_vain, .io = io};
  pion_aio_test_gap(counts_looks);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_group_exit();
  pion_aio_test_gap(NULL);
  IS(pion_aio_shutdown(io), 0);
}
static void test_names_known(void) {
  char name[400], other[400];
  snprintf(g_known, sizeof g_known, "%s.known", g_path);
  CHECK(!mkdir(g_known, 0700));
  snprintf(name, sizeof name, "%s/file", g_known);
  int fd = open(name, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
  CHECK(fd >= 0 && write(fd, "12345", 5) == 5 && !close(fd));
  snprintf(other, sizeof other, "%s/other", g_known);
  CHECK(!link(name, other));
  CHECK(!utimensat(AT_FDCWD, name, (struct timespec[2]){{1000000001, 300}, {1000000002, 500}}, 0));
  static const char *const links[][2] = {{"file", "link"}, {"none", "loose"}, {"circle", "circle"}};
  for (int i = 0; i < 3; i++) {
    snprintf(name, sizeof name, "%s/%s", g_known, links[i][1]);
    CHECK(!symlink(links[i][0], name));
  }
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 4);
  CHECK(io > 0);
  int fds = count_fds();
  fjob j[2] = {{.f = asks_for_known, .io = io}};
  IS(pion_aio_group_enter(io), 0);
  fgo(&j[0]);
  pion_aio_group_exit();
  if (j[0].got != KNOWN) printf("names known skipped: here the system tells nothing from memory\n");
  CHECK(j[0].got == KNOWN || !getenv("PION_AIO_REQUIRE_URING")); /* CI knows that it does */
  atomic_store(&g_had_a_turn, 0);
  IS(pion_aio_group_enter(io), 0);
  j[0] = (fjob){.f = asks_until_then, .io = io};
  j[1] = (fjob){.f = has_a_turn, .io = io};
  for (int i = 0; i < 2; i++) fgo(&j[i]);
  pion_aio_group_exit();
  IS(count_fds(), fds);
  atomic_store(&g_looks, 0);
  pion_aio_test_gap(counts_looks);
  IS(kind_at(io, g_known, 1), 1);
  IS(atomic_load(&g_looks), 0); /* a thread without tasks may wait, so it just asks: that is one call and not three */
  pion_aio_test_gap(NULL);
  IS(pion_aio_shutdown(io), 0);
  names_by_turns(can_be_known(g_known));
  static const char *const all[] = {"file", "other", "link", "loose", "circle"};
  for (int i = 0; i < 5; i++) {
    snprintf(name, sizeof name, "%s/%s", g_known, all[i]);
    CHECK(!unlink(name));
  }
  CHECK(!rmdir(g_known));
}
/* Should the system take its time after all, that is as with anything else that the library knows nothing of: the others go on at another thread, and
 * the one that asked goes there behind it. */
static void is_slow(int32_t at) {
  if (at == 28) UNTIL(atomic_load(&g_alone.set));
}
static void asks_slowly(fjob *j) {
  pion_aio_test_refuse_names(0);
  IS(kind_at(j->io, "/", 1), 1);
  CHECK(!pion_aio_test_alone());
}
static void test_names_held_up(void) {
  if (is_known("/", 1) == NO_SUCH_CALL) return;
  int64_t io = held_open(1), took = pion_aio_test_took(0);
  pion_aio_test_gap(is_slow);
  for (int round = 0; pion_aio_test_took(0) == took; round++) {
    SAY_WHY(round == 1000, "the system was never asked for what it has in memory\n");
    fjob j[2] = {{.f = asks_slowly, .io = io}, {.f = sets_it, .io = io}};
    atomic_store(&g_alone.set, 0);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 2; i++) fgo(&j[i]);
    pion_aio_group_exit();
  }
  pion_aio_test_gap(NULL);
  IS(pion_aio_shutdown(io), 0);
}
/* A file system that a program serves, and that takes its time as one over a network may: once it `holds`, it answers only after another task of the
 * same thread had a turn. So whoever has that thread wait for an answer gets none, until the limit of that program ends it: the thread that asks
 * cannot be ended before. It has two files. What the name of `kept` leads to the system asks once, how large that is each time; of `asked` each time
 * what is there, and no more than that. So it knows of both how large they were the last time: `size` is what it was told last. */
typedef struct { _Atomic int holds, others, size; } served;
static served *g_served;
enum { NODE_TOP = 1, NODE_KEPT, NODE_ASKED };
static void answer(int fd, const struct fuse_in_header *to, int error, const void *p, size_t n) {
  struct fuse_out_header h = {.len = (uint32_t)(sizeof h + n), .error = error, .unique = to->unique};
  CHECK(writev(fd, (struct iovec[2]){{&h, sizeof h}, {(void *)(uintptr_t)p, n}}, 2) == (ssize_t)h.len);
}
static struct fuse_attr attr_of(uint64_t node) {
  struct fuse_attr top = {.ino = node, .mode = S_IFDIR | 0755, .nlink = 1, .blksize = 4096}, file = top;
  if (node == NODE_TOP) return top;
  if (atomic_load(&g_served->holds)) UNTIL(atomic_load(&g_served->others));
  file.mode = S_IFREG | 0644;
  file.size = (uint64_t)atomic_fetch_add(&g_served->size, 1) + 1;
  return file;
}
static _Noreturn void serves(int fd) {
  static _Alignas(8) char in[FUSE_MIN_READ_BUFFER];
  for (;;) {
    ssize_t n = read(fd, in, sizeof in);
    if (n < 0 && errno == EINTR) continue;
    if (n < (ssize_t)sizeof(struct fuse_in_header)) _exit(0); /* nobody has it any more */
    const struct fuse_in_header *h = (const void *)in;
    const char *name = in + sizeof *h;
    switch (h->opcode) {
      case FUSE_INIT: {
        const struct fuse_init_in *asks = (const void *)name;
        uint32_t minor = asks->minor < FUSE_KERNEL_MINOR_VERSION ? asks->minor : FUSE_KERNEL_MINOR_VERSION;
        struct fuse_init_out x = {.major = FUSE_KERNEL_VERSION, .minor = minor, .max_write = 4096};
        answer(fd, h, 0, &x, sizeof x);
        break;
      }
      case FUSE_LOOKUP: {
        struct fuse_entry_out x = {.nodeid = !strcmp(name, "kept") ? NODE_KEPT : !strcmp(name, "asked") ? NODE_ASKED : 0};
        if (!x.nodeid) { answer(fd, h, -ENOENT, NULL, 0); break; }
        x.entry_valid = x.nodeid == NODE_KEPT ? 3600 : 0;
        x.attr_valid = x.nodeid == NODE_KEPT ? 0 : 3600;
        x.attr = attr_of(x.nodeid);
        answer(fd, h, 0, &x, sizeof x);
        break;
      }
      case FUSE_GETATTR: {
        struct fuse_attr_out x = {.attr_valid = h->nodeid == NODE_KEPT ? 0 : 3600, .attr = attr_of(h->nodeid)};
        answer(fd, h, 0, &x, sizeof x);
        break;
      }
      case FUSE_FORGET: case FUSE_BATCH_FORGET: case FUSE_INTERRUPT: break; /* wants no answer */
      default: answer(fd, h, -ENOSYS, NULL, 0);
    }
  }
}
static void asks_served(fjob *j) {
  char name[400];
  int64_t st[7];
  snprintf(name, sizeof name, "%s/%s", g_known, j->a == NODE_KEPT ? "kept" : "asked");
  int32_t before = pion_aio_test_asides();
  pion_aio_test_refuse_names(0);
  atomic_store(&g_served->others, 0);
  IS(pion_aio_path(j->io, PION_AIO_STAT, name, (int32_t)strlen(name), "", 0, 1, st), 0);
  IS(pion_aio_test_asides() - before, 1);
  IS(st[1], atomic_load(&g_served->size));
  atomic_store(&g_had_a_turn, 1);
}
static void lets_it_answer(fjob *j) {
  while (!atomic_load(&g_had_a_turn)) {
    atomic_store(&g_served->others, 1);
    IS(pion_aio_sleep(j->io, 1), 0);
  }
}
static int put_in(const char *file, const char *what) {
  int fd = open(file, O_WRONLY | O_CLOEXEC);
  if (fd < 0) return 0;
  int put = write(fd, what, strlen(what)) == (ssize_t)strlen(what);
  return !close(fd) && put;
}
static _Noreturn void has_none(const char *why) {
  printf("names served skipped: %s: %s\n", why, strerror(errno));
  fflush(stdout);
  CHECK(!getenv("PION_AIO_REQUIRE_URING")); /* CI's Linux job lets every program do all of this */
  _exit(77);
}
static _Noreturn void asks_slow(void) {
  char what[200];
  int uid = (int)getuid(), gid = (int)getgid(), fd;
  if (unshare(CLONE_NEWUSER | CLONE_NEWNS)) has_none("no user may be root in a place of its own here");
  put_in("/proc/self/setgroups", "deny");
  snprintf(what, sizeof what, "0 %d 1", uid);
  if (!put_in("/proc/self/uid_map", what)) has_none("uid_map");
  snprintf(what, sizeof what, "0 %d 1", gid);
  if (!put_in("/proc/self/gid_map", what)) has_none("gid_map");
  if ((fd = open("/dev/fuse", O_RDWR | O_CLOEXEC)) < 0) has_none("/dev/fuse");
  snprintf(what, sizeof what, "fd=%d,rootmode=40000,user_id=0,group_id=0", fd);
  if (mount("pion", g_known, "fuse", MS_NOSUID | MS_NODEV, what)) has_none("no file system may be mounted there");
  pid_t me = getpid(), serving = fork();
  CHECK(serving >= 0);
  if (!serving) {
    alarm(10);
    CHECK(!prctl(PR_SET_PDEATHSIG, SIGKILL) && getppid() == me);
    serves(fd);
  }
  CHECK(!close(fd));
  int64_t st[7], io = pion_aio_open(PION_AIO_FIBERS, 4);
  CHECK(io > 0);
  for (int which = NODE_KEPT; which <= NODE_ASKED; which++) {
    snprintf(what, sizeof what, "%.150s/%s", g_known, which == NODE_KEPT ? "kept" : "asked");
    atomic_store(&g_served->holds, 0);
    IS(stat_says(what, 1, st), 0);
    int tells = can_be_known(what);
    if (tells != NO_SUCH_CALL) IS(tells, which == NODE_KEPT ? MAY_BE_OLD : NOT_NOW);
    atomic_store(&g_served->holds, 1);
    atomic_store(&g_had_a_turn, 0);
    fjob j[2] = {{.f = asks_served, .io = io, .a = which}, {.f = lets_it_answer, .io = io}};
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 2; i++) fgo(&j[i]);
    pion_aio_group_exit();
  }
  IS(pion_aio_shutdown(io), 0);
  CHECK(!kill(serving, SIGKILL) && waitpid(serving, NULL, 0) == serving);
  _exit(0);
}
static void test_names_served(void) {
  int how;
  g_served = mmap(NULL, sizeof *g_served, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  CHECK(g_served != MAP_FAILED);
  snprintf(g_known, sizeof g_known, "%s.served", g_path);
  CHECK(!mkdir(g_known, 0700));
  pid_t child = forks();
  if (!child) asks_slow();
  CHECK(waitpid(child, &how, 0) == child);
  CHECK(!rmdir(g_known) && !munmap(g_served, sizeof *g_served));
  if (!(WIFEXITED(how) && WEXITSTATUS(how) == 77)) IS(how, 0);
}
