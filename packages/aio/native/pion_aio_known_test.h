/* Names that the system knows from memory, on Linux: for those a task of `Fibers` asks by itself, in a third of the time. It has to be told what `stat`
 * says, and where the system would have to wait, or only knows what may be old by now, another thread asks. A file with such a name it opens by itself, to
 * read. A part of `pion_aio_test.c`, included once. */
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
/* The same with a file to read: what `open` says, and it is the one that the name leads to. */
static int opens_name(int64_t io, const char *name) {
  int64_t want[7], got[7];
  int32_t e = stat_says(name, 1, want), before = pion_aio_test_asides();
  int64_t f = pion_aio_open_file(io, name, (int32_t)strlen(name), 0, 0);
  int asked = pion_aio_test_asides() - before;
  CHECK(asked == 0 || asked == 1);
  if (e || want[0] == 1) { IS(f, e ? e : -EISDIR); return asked; }
  CHECK(f > 0);
  IS(pion_aio_stat(io, f, got), 0);
  IS(got[5], want[5]);
  pion_aio_close(io, f);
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
  for (int round = 0;; round++) {
    int bad = -1, could = 0, asked = 0, opens = 0;
    for (int i = 0; i < 2 * (int)(sizeof g_names / sizeof *g_names) && bad < 0; i++) {
      const int follow = g_names[i / 2].follow;
      if ((opens = i & 1) && !follow) continue; /* there is no way to open a link */
      snprintf(name, sizeof name, "%s/%s", g_known, g_names[i / 2].name);
      pion_aio_test_refuse_names(0); /* what the system may have old, as before Linux 6.1 all in memory (`tmpfs`), does not count here: see `asks_in_vain` */
      (void)stat_says(name, follow, (int64_t[7]){0}); /* so that it lies there */
      could = is_known(name, follow);
      asked = opens ? opens_name(j->io, name) : asks_name(j->io, name, follow);
      if (could == NO_SUCH_CALL || (could == MAY_BE_OLD && !opens)) IS(asked, 1);
      else if (could == MAY_BE_OLD) continue; /* the first one is open before that is known */
      else if (tells == KNOWN && g_names[i / 2].kept ? could != KNOWN || asked : asked != (could != KNOWN)) bad = i / 2;
    }
    if (bad < 0) break;
    SAY_WHY(round == 1000, "of \"%s\" the system could %stell from memory, and another thread was %sasked%s\n",
            g_names[bad].name, could == KNOWN ? "" : "not ", asked ? "" : "not ", opens ? " to open it" : "");
  }
  int could = is_known("/proc", 1), before = pion_aio_test_asides();
  IS(kind_at(j->io, "/proc", 1), 1);
  if (could == MAY_BE_OLD) IS(pion_aio_test_asides() - before, 1); /* all of it in memory, but that says nothing about its files */
  snprintf(name, sizeof name, "%s/file", g_known);
  static const int32_t refusals[] = {ENOSYS, EINVAL, EPERM, EACCES, EMFILE, ENFILE, ENOMEM, EAGAIN};
  for (int i = 0; i < 2 * (int)(sizeof refusals / sizeof *refusals); i++) {
    pion_aio_test_refuse_names(i & 1 ? -refusals[i / 2] : refusals[i / 2]);
    IS(asks_name(j->io, name, 1), 1);
    IS(opens_name(j->io, name), 1);
  }
  pion_aio_test_refuse_names(0);
  j->got = tells;
}
static _Atomic int g_had_a_turn;
static void asks_until_then(fjob *j) {
  char name[400];
  snprintf(name, sizeof name, "%s/file", g_known);
  for (int asked = 0; !atomic_load(&g_had_a_turn); asked++) {
    CHECK(asked < 100); /* without a bound the other one would have its turn as soon as the system once does not know */
    if (j->nth < 2) IS(j->nth ? pion_aio_open_file(j->io, g_known, (int32_t)strlen(g_known), 0, 0) : kind_at(j->io, g_known, 1), j->nth ? -EISDIR : 1);
    else (void)opens_name(j->io, name);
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
/* What the system knows is said behind all that any call says first: that the task was canceled, that the `Io` is over, or a fake one, which has no names. To
 * open a file does not ask whether the task was canceled. */
static void asks_in_order(fjob *j) {
  int64_t st[7];
  const int64_t ios[] = {j->io, j->io, j->a, j->got};
  static const int32_t want[] = {PION_AIO_E_CANCELED, 0, PION_AIO_E_CLOSED, PION_AIO_E_INVALID}, opens[] = {-EISDIR, -EISDIR, PION_AIO_E_CLOSED, PION_AIO_E_INVALID};
  pion_aio_test_refuse_names(0);
  for (int i = 0; i < 4; i++) IS(pion_aio_open_file(ios[i], g_known, (int32_t)strlen(g_known), 0, 0), opens[i]);
  for (int i = 0; i < 4; i++) IS(pion_aio_path(ios[i], PION_AIO_STAT, g_known, (int32_t)strlen(g_known), "", 0, 1, st), want[i]);
}
static char g_leaves[400];
/* The others have their turn before it goes on with what it was told, and it does not ask again behind that: then the system might take its time. And what it opened
 * it has even if the name is gone by then. */
static void asks_name_once(fjob *j) {
  int64_t st[7], f = 0;
  int before = pion_aio_test_asides();
  pion_aio_test_refuse_names(0);
  int32_t e = 0;
  if (j->nth) f = pion_aio_open_file(j->io, g_leaves, (int32_t)strlen(g_leaves), 0, 0);
  else e = pion_aio_path(j->io, PION_AIO_STAT, g_leaves, (int32_t)strlen(g_leaves), "", 0, 1, st);
  if (pion_aio_test_asides() != before) { if (f > 0) pion_aio_close(j->io, f); return; }
  CHECK(atomic_load(&g_had_a_turn));
  IS(e, 0);
  if (j->nth) {
    CHECK(f > 0);
    IS(pion_aio_stat(j->io, f, st), 0);
    IS(st[6], 0);
    pion_aio_close(j->io, f);
  }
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
  for (int round = 0, done = tells == KNOWN ? 0 : 2; done < 2; round++) {
    SAY_WHY(round == 1000, "the system never knew from memory of a file that was just made\n");
    int fd = open(g_leaves, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    CHECK(fd >= 0 && !close(fd));
    atomic_store(&g_had_a_turn, 0);
    fjob j[2] = {{.f = asks_name_once, .io = io, .nth = done}, {.f = deletes_it, .io = io}};
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 2; i++) fgo(&j[i]);
    pion_aio_group_exit();
    done += j[0].got != 0;
  }
  IS(pion_aio_shutdown(io), 0);
}
/* A file that lies elsewhere takes as long to open as whoever has it likes, here 1 ms, and where it lies shows only once it is open. From the second one on
 * that is timed: then none is opened at once for a hundred times as long, also if one on this machine was meanwhile, and after that one is again. */
enum { SOON_OPEN, SLOW_THERE, SLOW_HERE, SLOW_TO_TELL };
static struct { int how, opened, there, early, told; int64_t until; } g_opens;
static void is_far_away(int32_t at) {
  if (at != 28 && !(at == 53 && g_opens.how == SLOW_TO_TELL)) return;
  int64_t from = now_us();
  if (at == 28) {
    g_opens.early += from < g_opens.until;
    g_opens.opened++;
    if (g_opens.how == SOON_OPEN || g_opens.how == SLOW_TO_TELL) return;
  } else g_opens.told++;
  works(1000);
  int64_t now = now_us();
  if (at == 53 || (g_opens.how == SLOW_THERE && g_opens.there++)) g_opens.until = now + 100 * (now - from - 1); /* 1: what the clock leaves out */
}
static void until_at_once(int64_t io, int how, const char *name) { /* behind one that lies elsewhere only one in 64 is tried: these have to come round before the rest is over */
  g_opens.how = how;
  for (int i = 0; opens_name(io, name); i++) SAY_WHY(i == 1000000, "%s went to a thread each time, after %d that lie elsewhere were opened at once\n", name, g_opens.there);
}
static void opens_elsewhere(fjob *j) {
  pion_aio_test_refuse_names(0);
  memset(&g_opens, 0, sizeof g_opens);
  for (int i = 0; i < 4; i++) {
    until_at_once(j->io, SLOW_THERE, "/proc");
    until_at_once(j->io, SOON_OPEN, g_path);
  }
  IS(g_opens.early, 0);
  /* One on this machine that takes as long says nothing about the next one. */
  pion_aio_test_refuse_names(0);
  g_opens.until = g_opens.how = SOON_OPEN;
  until_at_once(j->io, SOON_OPEN, "/proc"); /* now each is timed */
  until_at_once(j->io, SLOW_HERE, g_path);
  g_opens.how = SOON_OPEN;
  int opened = g_opens.opened;
  (void)opens_name(j->io, g_path);
  IS(g_opens.opened, opened + 1);
  /* What it takes to ask what a system is counts, too (`closes_how`). Now and then the kernel says "not now" even here, and a thread asks. */
  for (int tries = 1, aside = 1; aside; tries++) {
    g_opens.until = 0;
    until_at_once(j->io, SOON_OPEN, "/proc"); /* so the other one is not known any more */
    until_at_once(j->io, SOON_OPEN, g_path);
    pion_aio_test_not_here(1);
    g_opens.how = SLOW_TO_TELL;
    aside = opens_name(j->io, g_path);
    pion_aio_test_not_here(0);
    IS(g_opens.told, tries);
  }
  until_at_once(j->io, SOON_OPEN, g_path);
  IS(g_opens.early, 0);
}
/* Each thread learns that for itself: while one opens none at once any more, here for 1000 s, the next one does so with its first. */
static void opens_none(fjob *j) {
  pion_aio_test_refuse_names(0);
  memset(&g_opens, 0, sizeof g_opens);
  for (int i = 0; i < 2; i++) until_at_once(j->io, SLOW_THERE, "/proc");
  g_opens.how = SOON_OPEN;
}
static void opens_its_first(fjob *j) {
  int opened = g_opens.opened;
  (void)opens_name(j->io, g_path);
  IS(g_opens.opened, opened + 1);
}
static void *is_the_next(void *io) {
  fjob j = {.f = opens_its_first, .io = *(int64_t *)io};
  IS(pion_aio_group_enter(j.io), 0);
  fgo(&j);
  pion_aio_group_exit();
  return NULL;
}
static void test_names_elsewhere(void) {
  if (can_be_known(g_path) != KNOWN || can_be_known("/proc") != MAY_BE_OLD) { CHECK(!getenv("PION_AIO_REQUIRE_URING")); return; } /* CI knows that they are */
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 4);
  CHECK(io > 0);
  fjob j = {.f = opens_elsewhere, .io = io};
  pion_aio_test_gap(is_far_away);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_group_exit();
  pthread_t next;
  pion_aio_test_takes(0); /* else the task of one may go on at another */
  pion_aio_test_rests(1000000);
  j.f = opens_none;
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  pion_aio_group_exit();
  CHECK(!pthread_create(&next, NULL, is_the_next, &io) && !pthread_join(next, NULL));
  pion_aio_test_rests(100);
  pion_aio_test_refuse_names(0);
  pion_aio_test_takes(1);
  pion_aio_test_gap(NULL);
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
  for (int how = 0; how < 3; how++) {
    atomic_store(&g_had_a_turn, 0);
    IS(pion_aio_group_enter(io), 0);
    j[0] = (fjob){.f = asks_until_then, .io = io, .nth = how};
    j[1] = (fjob){.f = has_a_turn, .io = io};
    for (int i = 0; i < 2; i++) fgo(&j[i]);
    pion_aio_group_exit();
  }
  IS(count_fds(), fds);
  atomic_store(&g_looks, 0);
  pion_aio_test_gap(counts_looks);
  IS(kind_at(io, g_known, 1), 1);
  snprintf(name, sizeof name, "%s/file", g_known);
  IS(opens_name(io, name), 0);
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
  if (j->nth) IS(pion_aio_open_file(j->io, "/", 1, 0, 0), -EISDIR);
  else IS(kind_at(j->io, "/", 1), 1);
  CHECK(!pion_aio_test_alone());
}
static void test_names_held_up(int opens) {
  if (is_known("/", 1) == NO_SUCH_CALL) return;
  int64_t io = held_open(1), took = pion_aio_test_took(0);
  pion_aio_test_gap(is_slow);
  for (int round = 0; pion_aio_test_took(0) == took; round++) {
    SAY_WHY(round == 1000, "the system was never asked for what it has in memory\n");
    fjob j[2] = {{.f = asks_slowly, .io = io, .nth = opens}, {.f = sets_it, .io = io}};
    atomic_store(&g_alone.set, 0);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 2; i++) fgo(&j[i]);
    pion_aio_group_exit();
  }
  pion_aio_test_gap(NULL);
  IS(pion_aio_shutdown(io), 0);
}
/* One that is bound keeps the others for a file that the system has in memory: to give them away takes longer than to open it. */
static void opens_bound(fjob *j) {
  bond b;
  counts_from(0, 0);
  binds(j, &b);
  int64_t gave = pion_aio_test_took(2);
  pion_aio_test_refuse_names(0);
  if (!opens_name(j->io, g_path)) {
    IS(pion_aio_test_took(2), gave);
    j->got = 1;
  }
  unbinds(j, &b);
}
static void test_names_bound(void) {
  if (can_be_known(g_path) == NO_SUCH_CALL) return;
  pion_aio_test_takes(0);
  clock_goes(0); /* see `test_held_asks_first` */
  for (int by = BY_STAY; by <= BY_MUTEX; by++) {
    int64_t io = held_open(1);
    fjob j[2] = {{.f = opens_bound, .io = io, .nth = by}, {.f = sets_it, .io = io}};
    for (int round = 0; !j[0].got; round++) {
      SAY_WHY(round == 1000, "the system never had the name of a file in memory\n");
      at_one_thread(io, j, 2, 0);
    }
    IS(pion_aio_shutdown(io), 0);
  }
  clock_goes(-1);
  pion_aio_test_takes(1);
}
/* The `Io` is shut down while the others have their turn: then nobody gets the file that is open by then, and it is closed again. */
static void *shuts_down(void *io) { IS(pion_aio_shutdown(*(int64_t *)io), 0); return NULL; }
static void opens_in_vain(fjob *j) {
  int32_t before = pion_aio_test_asides();
  pion_aio_test_refuse_names(0);
  IS(pion_aio_open_file(j->io, g_path, (int32_t)strlen(g_path), 0, 0), PION_AIO_E_CLOSED);
  j->got = pion_aio_test_asides() == before;
}
static pthread_t g_shuts;
static void has_it_shut(fjob *j) {
  CHECK(!pthread_create(&g_shuts, NULL, shuts_down, &j->io));
  until_over(j->io, j->a);
}
static void test_names_too_late(void) {
  if (can_be_known(g_path) != KNOWN) return;
  for (int round = 0, known = 0, fds = 0; round < 3 || !known; round++) {
    SAY_WHY(round == 1000, "the system never had the name of a file in memory\n");
    int64_t io = pion_aio_open(PION_AIO_FIBERS, 4), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
    CHECK(io > 0 && l > 0);
    fjob j[2] = {{.f = opens_in_vain, .io = io}, {.f = has_it_shut, .io = io, .a = l}};
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < 2; i++) fgo(&j[i]);
    pion_aio_group_exit();
    CHECK(!pthread_join(g_shuts, NULL));
    if (round > 1) IS(count_fds(), fds); /* a ring of the first one may be kept */
    fds = count_fds();
    known |= j[0].got != 0;
  }
}
/* A file system that a program serves, and that takes its time as one over a network may: once it `holds`, it answers only after another task of the
 * same thread had a turn. So whoever has that thread wait for an answer gets none, until the limit of that program ends it: the thread that asks
 * cannot be ended before. It has two files. What the name of `kept` leads to the system asks once, how large that is each time; of `asked` each time
 * what is there, and no more than that. So it knows of both how large they were the last time: `size` is what it was told last. Each of them it asks for
 * whenever it is opened. `asked`: so often it was to say what kind of file system it is. */
typedef struct { _Atomic int holds, others, size, asked; } served;
static served *g_served;
enum { NODE_TOP = 1, NODE_KEPT, NODE_ASKED };
static void answer(int fd, const struct fuse_in_header *to, int error, const void *p, size_t n) {
  struct fuse_out_header h = {.len = (uint32_t)(sizeof h + n), .error = error, .unique = to->unique};
  CHECK(writev(fd, (struct iovec[2]){{&h, sizeof h}, {(void *)(uintptr_t)p, n}}, 2) == (ssize_t)h.len);
}
static void takes_its_time(void) { if (atomic_load(&g_served->holds)) UNTIL(atomic_load(&g_served->others)); }
static struct fuse_attr attr_of(uint64_t node) {
  struct fuse_attr top = {.ino = node, .mode = S_IFDIR | 0755, .nlink = 1, .blksize = 4096}, file = top;
  if (node == NODE_TOP) return top;
  takes_its_time();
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
      case FUSE_OPEN: takes_its_time(); answer(fd, h, 0, &(struct fuse_open_out){.fh = h->nodeid}, sizeof(struct fuse_open_out)); break;
      case FUSE_FLUSH: takes_its_time(); answer(fd, h, 0, NULL, 0); break; /* whoever closes it waits for that */
      case FUSE_RELEASE: answer(fd, h, 0, NULL, 0); break;
      case FUSE_FORGET: case FUSE_BATCH_FORGET: case FUSE_INTERRUPT: break; /* wants no answer */
      case FUSE_STATFS: atomic_fetch_add(&g_served->asked, 1); answer(fd, h, -ENOSYS, NULL, 0); break;
      default: answer(fd, h, -ENOSYS, NULL, 0);
    }
  }
}
static int opens_served(int64_t io, const char *name, int32_t write) {
  int32_t before = pion_aio_test_asides();
  int64_t f = pion_aio_open_file(io, name, (int32_t)strlen(name), 0, write);
  CHECK(f > 0);
  pion_aio_close(io, f);
  return pion_aio_test_asides() - before;
}
enum { STATS, OPENS, OPENS_TO_WRITE, CLOSES, CLOSES_WRITTEN, TO_SERVE };
static void asks_served(fjob *j) {
  char name[400];
  int64_t st[7];
  snprintf(name, sizeof name, "%s/%s", g_known, j->a == NODE_KEPT ? "kept" : "asked");
  pion_aio_test_refuse_names(0);
  /* The name of `kept` lies in memory, so the first time the task opens that by itself. Then it knows that the file does not lie on this machine, and tries one in 64. */
  pion_aio_test_rests(0); /* here the number counts, and in `test_names_elsewhere` the time */
  for (int round = 0, tried = j->nth == OPENS && j->limit == MAY_BE_OLD ? 0 : 8; tried != 8; round++) {
    SAY_WHY(round == 100, "of 449 it opened %d by itself\n", tried);
    pion_aio_test_refuse_names(0);
    tried = 0;
    for (int i = 0; i < 1 + 7 * 64; i++) tried += !opens_served(j->io, name, 0);
    CHECK(tried <= 8);
  }
  pion_aio_test_rests(100);
  pion_aio_test_refuse_names(0);
  for (int i = 0; j->nth == OPENS && j->limit == MAY_BE_OLD && opens_served(j->io, name, 0); i++) {
    SAY_WHY(i == 1000, "the system never knew that name from memory\n");
    pion_aio_test_refuse_names(0);
  }
  int64_t f = 0;
  if (j->nth >= CLOSES) {
    pion_aio_test_refuse_names(0); /* so it opens `kept` by itself once more, and has to see there, too, that this is slow to close */
    f = pion_aio_open_file(j->io, name, (int32_t)strlen(name), 0, j->nth == CLOSES_WRITTEN);
    CHECK(f > 0);
  }
  int32_t before = pion_aio_test_asides();
  atomic_store(&g_served->others, 0);
  atomic_store(&g_served->holds, 1);
  if (j->nth >= CLOSES) {
    pion_aio_close_file(j->io, f);
    IS(pion_aio_test_asides() - before, 1);
  } else if (j->nth == STATS) {
    IS(pion_aio_path(j->io, PION_AIO_STAT, name, (int32_t)strlen(name), "", 0, 1, st), 0);
    IS(pion_aio_test_asides() - before, 1);
    IS(st[1], atomic_load(&g_served->size));
  } else IS(opens_served(j->io, name, j->nth == OPENS_TO_WRITE), 1);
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
enum { NOT_ALLOWED = 77, ANOTHER_NUMBER };
static _Noreturn void has_none(const char *why) {
  printf("names served skipped: %s: %s\n", why, strerror(errno));
  fflush(stdout);
  CHECK(!getenv("PION_AIO_REQUIRE_URING")); /* CI's Linux job lets every program do all of this */
  _exit(NOT_ALLOWED);
}
/* A `tmpfs` that is gone again, and did not say that it lies on this machine, as before Linux 6.1. The next system gets its number, but not what is known of it. */
static dev_t was_there(void) {
  struct stat st;
  char name[400];
  if (mount("pion", g_known, "tmpfs", MS_NOSUID | MS_NODEV, "")) has_none("no `tmpfs` may be mounted there");
  CHECK(!stat(g_known, &st));
  snprintf(name, sizeof name, "%s/file", g_known);
  int64_t io = pion_aio_open(PION_AIO_FIBERS, 4), f;
  pion_aio_test_not_here(1);
  CHECK((f = pion_aio_open_file(io, name, (int32_t)strlen(name), 0, 3)) > 0);
  pion_aio_close_file(io, f);
  pion_aio_test_not_here(0);
  IS(pion_aio_shutdown(io), 0);
  CHECK(!umount(g_known));
  return st.st_dev;
}
static _Noreturn void asks_slow(void) {
  char what[200];
  int uid = (int)getuid(), gid = (int)getgid(), fd;
  struct stat its;
  if (unshare(CLONE_NEWUSER | CLONE_NEWNS)) has_none("no user may be root in a place of its own here");
  put_in("/proc/self/setgroups", "deny");
  snprintf(what, sizeof what, "0 %d 1", uid);
  if (!put_in("/proc/self/uid_map", what)) has_none("uid_map");
  snprintf(what, sizeof what, "0 %d 1", gid);
  if (!put_in("/proc/self/gid_map", what)) has_none("gid_map");
  if ((fd = open("/dev/fuse", O_RDWR | O_CLOEXEC)) < 0) has_none("/dev/fuse");
  const dev_t was = was_there();
  snprintf(what, sizeof what, "fd=%d,rootmode=40000,user_id=0,group_id=0", fd);
  if (mount("pion", g_known, "fuse", MS_NOSUID | MS_NODEV, what)) has_none("no file system may be mounted there");
  pid_t me = getpid(), serving = fork();
  CHECK(serving >= 0);
  if (!serving) {
    alarm(10);
    CHECK(!prctl(PR_SET_PDEATHSIG, SIGKILL) && getppid() == me);
    serves(fd);
  }
  CHECK(!close(fd) && !stat(g_known, &its));
  if (its.st_dev != was) _exit(ANOTHER_NUMBER);
  int64_t st[7], io = pion_aio_open(PION_AIO_FIBERS, 4);
  CHECK(io > 0);
  for (int i = 0; i < 2 * TO_SERVE; i++) {
    int which = i % 2 ? NODE_ASKED : NODE_KEPT;
    snprintf(what, sizeof what, "%.150s/%s", g_known, which == NODE_KEPT ? "kept" : "asked");
    atomic_store(&g_served->holds, 0);
    IS(stat_says(what, 1, st), 0);
    int tells = can_be_known(what);
    if (tells != NO_SUCH_CALL) IS(tells, which == NODE_KEPT ? MAY_BE_OLD : NOT_NOW);
    atomic_store(&g_had_a_turn, 0);
    fjob j[2] = {{.f = asks_served, .io = io, .a = which, .nth = i / 2, .limit = tells}, {.f = lets_it_answer, .io = io}};
    IS(pion_aio_group_enter(io), 0);
    for (int k = 0; k < 2; k++) fgo(&j[k]);
    pion_aio_group_exit();
  }
  IS(atomic_load(&g_served->asked), 1); /* to ask that takes a while as well, so the answer is kept */
  CHECK(!kill(serving, SIGKILL) && waitpid(serving, NULL, 0) == serving && !umount2(g_known, MNT_DETACH)); /* so the next one gets its number */
  if (mount("pion", g_known, "tmpfs", MS_NOSUID | MS_NODEV, "")) has_none("no `tmpfs` may be mounted there");
  snprintf(g_path, sizeof g_path, "%.250s/file", g_known);
  (void)opens_served(io, "/proc/self/stat", 0); /* so nothing is known any more of the one whose number it has got: a test build keeps one answer */
  if (since_linux(6, 1)) test_fiber_closes(io); /* there it takes no time to close what was written anew. Before, `tmpfs` says no more of itself than the one whose number it has got (`closes_how`) */
  IS(pion_aio_shutdown(io), 0);
  _exit(0);
}
static void test_names_served(void) {
  int how;
  g_served = mmap(NULL, sizeof *g_served, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  CHECK(g_served != MAP_FAILED);
  snprintf(g_known, sizeof g_known, "%s.served", g_path);
  CHECK(!mkdir(g_known, 0700));
  do {
    pid_t child = forks();
    if (!child) asks_slow();
    CHECK(waitpid(child, &how, 0) == child);
  } while (WIFEXITED(how) && WEXITSTATUS(how) == ANOTHER_NUMBER); /* somebody else has mounted something just then */
  CHECK(!rmdir(g_known) && !munmap(g_served, sizeof *g_served));
  if (!(WIFEXITED(how) && WEXITSTATUS(how) == NOT_ALLOWED)) IS(how, 0);
}
