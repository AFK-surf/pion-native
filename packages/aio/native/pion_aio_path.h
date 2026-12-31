/* What is done with names in the file system: delete, rename, make, list, look at, open. A part of `pion_aio.c`, included once.
 *
 * All of it may wait for a disk and none can be broken off, so a cancel counts only before it begins. A thread just does
 * it. A task of `Fibers` must not hold up the others: a thread of the `Io`'s pool does it (`path_go`), but for what the system
 * can say of a name from memory (`look_at_once`), or open (`open_at_once`). */
typedef struct {
  char name[4096];
} path;
static int32_t path_of(path *to, const void *from, int32_t len) {
  if (len <= 0 || memchr(from, 0, (size_t)len)) return INVALID;
  if (len >= (int32_t)sizeof to->name) return -ENAMETOOLONG;
  memcpy(to->name, from, (size_t)len);
  to->name[len] = 0;
  return 0;
}
enum { KIND_FILE, KIND_DIR, KIND_LINK, KIND_OTHER };
typedef struct {
  int32_t op, follow;
  path a, b;
  int64_t *out;
  uint8_t *list; /* [kind, length of the name in 4 bytes, the name] for each */
  size_t used, room;
  int32_t said; /* what `look_at_once` found out */
} path_job;

static int32_t list_add(path_job *j, int32_t kind, const char *name, size_t len) {
  if (j->room - j->used < len + 5) {
    size_t room = 2 * j->room + len + 4096;
    uint8_t *more = room > INT32_MAX ? NULL : realloc(j->list, room);
    if (!more) return -ENOMEM;
    j->list = more;
    j->room = room;
  }
  uint8_t *p = j->list + j->used;
  *p++ = (uint8_t)kind;
  for (int i = 0; i < 4; i++) *p++ = (uint8_t)(len >> 8 * i);
  memcpy(p, name, len);
  j->used += len + 5;
  return 0;
}

/* A file system may give times that no such number reaches (before 1677, after 2262): then the first or the last. */
static int64_t ns_of(int64_t sec, int64_t ns) {
  const int64_t most = INT64_MAX / 1000000000;
  return sec >= most ? INT64_MAX : sec < -most ? INT64_MIN : sec * 1000000000 + ns;
}
#ifdef _WIN32
#define IS_SEP(c) ((c) == '/' || (c) == '\\')
static int32_t wide(const char *name, WCHAR *w) { return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, w, 4096) ? 0 : INVALID; }
static int32_t kind_of(DWORD attributes, DWORD tag) {
  if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) && (tag == IO_REPARSE_TAG_SYMLINK || tag == IO_REPARSE_TAG_MOUNT_POINT)) return KIND_LINK;
  return attributes & FILE_ATTRIBUTE_DIRECTORY ? KIND_DIR : attributes & FILE_ATTRIBUTE_DEVICE ? KIND_OTHER : KIND_FILE;
}
static int64_t unix_ns(int64_t t) { return ns_of(t / 10000000 - INT64_C(11644473600), t % 10000000 * 100); }
static int64_t in_one(FILETIME t) { return (int64_t)((uint64_t)t.dwHighDateTime << 32 | t.dwLowDateTime); }
static int32_t look_at(HANDLE f, int64_t *out) {
  BY_HANDLE_FILE_INFORMATION i;
  FILE_BASIC_INFO b;
  FILE_ATTRIBUTE_TAG_INFO t = {0};
  if (GetFileType(f) != FILE_TYPE_DISK) return INVALID;
  if (!GetFileInformationByHandle(f, &i) || !GetFileInformationByHandleEx(f, FileBasicInfo, &b, sizeof b)) return last_error();
  if (!GetFileInformationByHandleEx(f, FileAttributeTagInfo, &t, sizeof t)) t.ReparseTag = 0;
  out[0] = kind_of(i.dwFileAttributes, t.ReparseTag);
  out[1] = (int64_t)((uint64_t)i.nFileSizeHigh << 32 | i.nFileSizeLow);
  out[2] = unix_ns(in_one(i.ftLastWriteTime));
  out[3] = unix_ns(b.ChangeTime.QuadPart);
  out[4] = unix_ns(in_one(i.ftLastAccessTime));
  out[5] = (int64_t)((uint64_t)i.nFileIndexHigh << 32 | i.nFileIndexLow);
  out[6] = i.nNumberOfLinks;
  return 0;
}
static int32_t make_dir(const char *name) {
  WCHAR w[4096];
  int32_t e = wide(name, w);
  return e ? e : CreateDirectoryW(w, NULL) ? 0 : last_error();
}
static int32_t look_up_path(const char *name, int32_t follow, int64_t *out) {
  WCHAR w[4096];
  int32_t e = wide(name, w);
  if (e) return e;
  HANDLE f = CreateFileW(w, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS | (follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT), NULL);
  if (f == INVALID_HANDLE_VALUE) return last_error();
  e = look_at(f, out);
  CloseHandle(f);
  return e;
}
static int32_t list_all(path_job *j) {
  WCHAR w[4100];
  int32_t e = wide(j->a.name, w);
  if (e) return e;
  size_t n = wcslen(w);
  if (n + 2 >= 4096) return -ENAMETOOLONG;
  DWORD a = GetFileAttributesW(w);
  if (a == INVALID_FILE_ATTRIBUTES) return last_error();
  if (!(a & FILE_ATTRIBUTE_DIRECTORY)) return -ENOTDIR;
  if (w[n - 1] != L'/' && w[n - 1] != L'\\') w[n++] = L'\\'; /* "C:" alone would be another place */
  w[n++] = L'*';
  w[n] = 0;
  WIN32_FIND_DATAW d;
  HANDLE f = FindFirstFileExW(w, FindExInfoBasic, &d, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
  if (f == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND ? 0 : last_error(); /* an empty drive */
  do {
    char name[1024];
    if (!wcscmp(d.cFileName, L".") || !wcscmp(d.cFileName, L"..")) continue;
    int len = WideCharToMultiByte(CP_UTF8, 0, d.cFileName, -1, name, sizeof name, NULL, NULL);
    e = len > 0 ? list_add(j, kind_of(d.dwFileAttributes, d.dwReserved0), name, (size_t)len - 1) : last_error();
  } while (!e && FindNextFileW(f, &d));
  if (!e && GetLastError() != ERROR_NO_MORE_FILES) e = last_error();
  FindClose(f);
  return e;
}
#else
#define IS_SEP(c) ((c) == '/')
static int32_t kind_of(mode_t m) { return S_ISREG(m) ? KIND_FILE : S_ISDIR(m) ? KIND_DIR : S_ISLNK(m) ? KIND_LINK : KIND_OTHER; }
static int32_t look_at(const struct stat *st, int64_t *out) {
#ifdef __APPLE__
#define NS_OF(x) ns_of(st->st_##x##timespec.tv_sec, st->st_##x##timespec.tv_nsec)
#else
#define NS_OF(x) ns_of(st->st_##x##tim.tv_sec, st->st_##x##tim.tv_nsec)
#endif
  const int64_t all[] = {kind_of(st->st_mode), st->st_size, NS_OF(m), NS_OF(c), NS_OF(a), (int64_t)st->st_ino, (int64_t)st->st_nlink};
  memcpy(out, all, sizeof all);
  return 0;
}
static int32_t make_dir(const char *name) { return mkdir(name, 0777) ? -errno : 0; }
static int32_t look_up_path(const char *name, int32_t follow, int64_t *out) {
  struct stat st;
  return (follow ? stat(name, &st) : lstat(name, &st)) ? -errno : look_at(&st, out);
}
static int32_t list_all(path_job *j) {
  DIR *d = opendir(j->a.name);
  if (!d && rings_give_way(errno)) d = opendir(j->a.name);
  if (!d) return -errno;
  int32_t e = 0;
  while (!e) {
#ifdef __APPLE__
    *__error() = 0; /* `errno` can only be read there */
#else
    errno = 0;
#endif
    struct dirent *x = readdir(d);
    if (!x) { e = -errno; break; }
    if (!strcmp(x->d_name, ".") || !strcmp(x->d_name, "..")) continue;
    int32_t kind = x->d_type == DT_REG ? KIND_FILE : x->d_type == DT_DIR ? KIND_DIR : x->d_type == DT_LNK ? KIND_LINK : KIND_OTHER;
    struct stat st;
    if (x->d_type == DT_UNKNOWN && !fstatat(dirfd(d), x->d_name, &st, AT_SYMLINK_NOFOLLOW)) kind = kind_of(st.st_mode);
    e = list_add(j, kind, x->d_name, strlen(x->d_name));
  }
  closedir(d);
  return e;
}
#endif

static int is_dir(const char *name) {
  int64_t out[7];
  return !look_up_path(name, 1, out) && out[0] == KIND_DIR;
}
/* What is there already is fine as long as it is a directory: somebody else may make the same ones at the same time. From the
 * end back to what is there, so that nothing has to know how far the name of a drive or of another machine goes. */
static int32_t make_dirs(char *name, size_t n) {
  int32_t e = make_dir(name);
  if (!e || is_dir(name)) return 0;
  if (e != -ENOENT) return e;
  while (n > 0 && IS_SEP(name[n - 1])) n--;
  while (n > 0 && !IS_SEP(name[n - 1])) n--;
  while (n > 0 && IS_SEP(name[n - 1])) n--;
  if (!n) return e;
  char was = name[n];
  name[n] = 0;
  e = make_dirs(name, n);
  name[n] = was;
  if (e) return e == -EEXIST ? -ENOTDIR : e; /* a file; Windows calls what lies below it a path that is not there */
  e = make_dir(name);
  return e && is_dir(name) ? 0 : e;
}
static int32_t path_run(void *with) {
  path_job *j = with;
#ifdef _WIN32
  WCHAR a[4096], b[4096];
  int32_t e = wide(j->a.name, a);
  if (!e && j->op == PION_AIO_RENAME) e = wide(j->b.name, b);
  if (e) return e;
#endif
  switch (j->op) {
#ifdef _WIN32
    case PION_AIO_DELETE_FILE:
      if (DeleteFileW(a)) return 0;
      e = last_error();
      return e == -EACCES && is_dir(j->a.name) ? -EISDIR : e;
    case PION_AIO_DELETE_DIR: return RemoveDirectoryW(a) ? 0 : last_error();
    case PION_AIO_RENAME: return MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING) ? 0 : last_error();
#else
    case PION_AIO_DELETE_FILE:
      if (!unlink(j->a.name)) return 0;
#ifdef __APPLE__
      if (errno == EPERM) {
        int64_t out[7];
        return !look_up_path(j->a.name, 0, out) && out[0] == KIND_DIR ? -EISDIR : -EPERM;
      }
#endif
      return -errno;
    case PION_AIO_DELETE_DIR: return rmdir(j->a.name) ? -errno : 0;
    case PION_AIO_RENAME: return rename(j->a.name, j->b.name) ? -errno : 0;
#endif
    case PION_AIO_MAKE_DIR: return make_dir(j->a.name);
    case PION_AIO_MAKE_DIRS: return make_dirs(j->a.name, strlen(j->a.name));
    case PION_AIO_STAT: return look_up_path(j->a.name, j->follow, j->out);
    default: return list_all(j);
  }
}
#if defined(HELD) && defined(__linux__)
#ifndef RESOLVE_CACHED
#define RESOLVE_CACHED 0x20 /* Linux 5.12 */
#endif
/* So many names in a row went to a thread. From the 8th on only one in 64 is looked at here first, until the system knows one. While many tasks ask, the
 * threads that do it for them go from one name to the next. But with a look in vain before each of these they are through too soon, and have to be called
 * again and again: names in `/proc` took three times the processor time, and less than half of what came on top was the look itself. */
static _Thread_local uint32_t t_unknown;
/* No file is opened at once before then, see `open_at_once`. 0: none that this thread opened lay elsewhere, so it does not ask for the time. */
static _Thread_local int64_t t_elsewhere;
#define RESTS 100 /* for so many times as long as it took to open one that lies elsewhere */
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_refuse_names, g_rests = RESTS;
AS_WIDE(RESTS, g_rests);
void pion_aio_test_refuse_names(int32_t code) {
  atomic_store(&g_refuse_names, code);
  t_unknown = 0;
  t_elsewhere = 0;
}
void pion_aio_test_rests(int32_t times) { atomic_store(&g_rests, times); }
#undef RESTS
#define RESTS atomic_load(&g_rests)
static int refused(int32_t code) { return code > 0 && (errno = code); }
#define REFUSED(sign) refused(atomic_load(&g_refuse_names) * (sign))
#else
#define REFUSED(sign) 0
#endif
/* What the system knows of a name without having to wait for anybody. 1: `said` and `out` are the answer, the one that `stat` gives. 0: a thread has to ask.
 *
 * The first call goes from name to name in memory alone, or gives up with EAGAIN. The second has a file system say what it knows by itself. That may be
 * old where others change the same files: over a network, or behind a daemon, which may even be a task of this very thread. So it counts only from one
 * that keeps its files on this machine. Those tell which files a backup leaves out (NODUMP), and none of the others does.
 *
 * With any other error of either call it does not go this way: an old kernel, the rules of a container, no descriptor left. Some of these come for a
 * single odd name as well, so one alone says nothing about the next name.
 *
 * The call has not come in yet, so this is what the program itself does. Nothing here should take long. But a few file systems ask another machine all the
 * same about the very place where they are mounted, and the last one to close a big file that was just deleted has to clear it away. Then this
 * task holds up its thread as with any other thing that the library knows nothing of, and the others go on elsewhere (`pion_aio_held.h`). */
static int is_in_memory(path_job *j) {
  struct open_how how = {.flags = (uint64_t)(O_PATH | O_CLOEXEC | (j->follow ? 0 : O_NOFOLLOW)), .resolve = RESOLVE_CACHED};
  file_says x;
  int fd = REFUSED(1) ? -1 : (int)syscall(__NR_openat2, AT_FDCWD, j->a.name, &how, sizeof how);
  j->said = fd < 0 ? -errno : 0;
  if (fd < 0) return j->said == -ENOENT || j->said == -ENOTDIR || j->said == -ELOOP;
  gap(28);
  int known = !REFUSED(-1) && !ask_file(fd, &x) && (x.attributes_mask & HERE);
  close(fd);
  if (known) {
#define NS_IN(t) ns_of(x.t##time.tv_sec, x.t##time.tv_nsec)
    const int64_t all[] = {kind_of(x.mode), (int64_t)x.size, NS_IN(m), NS_IN(c), NS_IN(a), (int64_t)x.ino, x.nlink};
    memcpy(j->out, all, sizeof all);
  }
  return known;
}
static int may_be_known(void) { return HAS_TASKS() && (t_unknown++ < 8 || !(t_unknown % 64)); } /* a thread asks by itself */
static AWAY int look_at_once(path_job *j) {
  if (!may_be_known() || !is_in_memory(j)) return 0;
  t_unknown = 0;
  return 1;
}
/* The same to open a file for reading: then it is open already, or there is none, and that took no longer than `open`. -EAGAIN: a thread has to do it.
 *
 * Whether the file lies on this machine nobody can say before that: to ask first would take two thirds as long again. Where it does not, whoever has it
 * was asked just now, and this thread waited for that. So then the next names go to a thread, as behind eight that the system does not know. But one in
 * 64 comes round soon where many tasks open files, and each file on this machine ends that count. So from the second one on it is timed, and none is
 * opened at once for a hundred times as long: this thread waits for some hundredth of the time.
 *
 * One to write goes to a thread each time: it may have to be made, and that the system does not do from memory. Whoever calls does not ask for that by itself:
 * a branch on it in front of `CALL` tells what `at_once` is behind it, so clang goes two ways with a `comes_in` each, and asks in front of both where the
 * thread's data are (`pion_aio_moved.py`). */
static AWAY int open_at_once(const char *name, int direct, int write, uint8_t *drags) {
  if (write || !may_be_known()) return -EAGAIN;
  int64_t from = t_elsewhere ? now_ns() : 0;
  if (from < t_elsewhere) return -EAGAIN;
  struct open_how how = {.flags = (uint64_t)opens_with(0, direct), .resolve = RESOLVE_CACHED};
  file_says x;
  int fd = REFUSED(1) ? -1 : (int)syscall(__NR_openat2, AT_FDCWD, name, &how, sizeof how), e = fd < 0 ? errno : 0;
  gap(28);
  if (e && e != ENOENT && e != ENOTDIR && e != ELOOP) return -EAGAIN;
  if (!e && (REFUSED(-1) || ask_file(fd, &x))) {
    close(fd);
    return -EAGAIN;
  }
  if (e || (x.attributes_mask & HERE)) t_unknown = 0;
  if (e) return -e;
  *drags = drags_as(fd, 0, &x); /* where nobody knows yet what has it, that is asked as well */
  if (!(x.attributes_mask & HERE)) {
    if (t_unknown < 8) t_unknown = 8;
    int64_t now = now_ns();
    t_elsewhere = now + (from ? RESTS * (now - from) : 0);
  }
  return opened(fd, x.mode, direct);
}
#else
#define look_at_once(j) 0
#define open_at_once(name, direct, write, drags) (-EAGAIN)
#endif
/* `known`: whether the answer is there already. Else it is done, and never in io_uring: file system operations run on kernel worker threads (`io-wq`)
 * there, even while the owning thread computes, which would clash with another thread taking over its tasks. */
static int32_t path_go(int64_t io, path_job *j, int32_t named, int known) {
  int32_t e = real_io(io);
  if (!e) e = named;
  if (!e && take_cancel(task_in(io))) e = CANCELED;
  if (e) return e;
#ifdef FIBERS
  if (known && t_sched) fiber_turn_amid(); /* it may go round with this alone */
  else if (t_sched) return fiber_pool(io, path_run, j);
#endif
  return known ? j->said : path_run(j);
}
int32_t pion_aio_path(int64_t io, int32_t op, const void *a, int32_t alen, const void *b, int32_t blen, int32_t follow, void *out) {
  if (op < PION_AIO_DELETE_FILE || op > PION_AIO_STAT) return INVALID;
  int64_t what[7] = {0};
  path_job j;
  j.op = op;
  j.follow = follow;
  j.out = what;
  int32_t named = path_of(&j.a, a, alen);
  if (!named && op == PION_AIO_RENAME) named = path_of(&j.b, b, blen);
  int known = !named && op == PION_AIO_STAT && look_at_once(&j);
  CALL(WAITS);
  int32_t e = path_go(io, &j, named, known);
  if (!e && op == PION_AIO_STAT) memcpy(out, what, sizeof what);
  return e;
}
void *pion_aio_list_dir(int64_t io, const void *name, int32_t len, void *out) {
  CALL(WAITS);
  path_job j;
  j.op = PION_AIO_LIST;
  j.list = NULL;
  j.used = j.room = 0;
  int32_t e = path_go(io, &j, path_of(&j.a, name, len), 0);
  if (e) { free(j.list); j.list = NULL; }
  int32_t r = e ? e : (int32_t)j.used;
  memcpy(out, &r, sizeof r);
  return j.list;
}
void pion_aio_free(void *p) { free(p); }
typedef struct {
  path is;
  io_t *io;
  int32_t write;
  int direct;
  uint8_t drags;
} open_job;
static int32_t open_run(void *with) {
  open_job *j = with;
  gap(36);
  return open_path(j->io, j->is.name, j->write, &j->direct, &j->drags);
}
static int open_go(int64_t io, open_job *j) {
  slot *s = pin(io, K_IO);
  if (!s) return CLOSED;
  j->io = s->p;
#ifdef FIBERS
  int fd = t_sched ? fiber_pool(io, open_run, j) : open_run(j);
#else
  int fd = open_run(j);
#endif
  unpin(s);
  return fd;
}
int64_t pion_aio_open_file(int64_t io, const void *name, int32_t len, int32_t direct, int32_t write) {
  open_job j;
  j.write = write;
  j.direct = direct != 0;
  j.drags = 0;
  int32_t e = real_io(io);
  if (!e) e = write == 2 || (write & ~3) ? INVALID : path_of(&j.is, name, len);
  if (e) return e;
  int fd = open_at_once(j.is.name, j.direct, write, &j.drags);
  const int at_once = fd != -EAGAIN;
  CALL(WAITS + at_once);
  if (!at_once) fd = open_go(io, &j);
#ifdef FIBERS
  else if (t_sched) fiber_turn_amid(); /* it may go round with this alone */
#endif
  int64_t h = fd < 0 ? fd : slot_new(K_FILE, io, fd, NULL, 1);
  if (h > 0) {
    slot *f = slot_at(h);
    f->direct = (uint8_t)j.direct;
    __atomic_store_n(&f->drags, j.drags, __ATOMIC_RELAXED);
    unpin(f);
  } else if (fd >= 0) file_close(fd);
  return h;
}
#ifdef FIBERS
/* Whether the system may take long to close this file, which is over for everybody. One that was deleted while it was open is cleared away by whoever closes it: 128 MiB take
 * 4 ms in ext4, 7 in `tmpfs` and 11 in Btrfs. To ask for that takes half as long as to close one. So only one that was large when it was opened, or was written so far (`fills`), is asked. */
static AWAY int may_drag(const slot *s) {
  const int drags = DRAGS_OF(s);
#ifdef __linux__
  struct stat st;
  if (drags == IF_DELETED) return !fstat(s->fd, &st) && !st.st_nlink;
#endif
  return drags == DRAGS;
}
static int32_t lets_go(void *s) { unpin(s); return 0; }
static AWAY int let_go_elsewhere(int64_t io, slot *s) { /* 0: there is no such thread */
  gap(39);
  CALL(WAITS);
  return t_sched && fiber_pool(io, lets_go, s) != CLOSED;
}
#endif
void pion_aio_close_file(int64_t io, int64_t h) {
  slot *s = ends_file(io, h);
  if (!s) return;
#ifdef FIBERS
  if (HAS_TASKS() && may_drag(s) && let_go_elsewhere(io, s)) return;
#endif
  unpin(s);
}
/* Of a file that is open; that waits for nothing. */
int32_t pion_aio_stat(int64_t io, int64_t h, void *out) {
  slot *s = target_of(io, h, K_FILE);
  if (!s) return CLOSED;
  int64_t what[7] = {0};
  int32_t e;
  if (s->p) {
    e = pion_aio_fake_content(io, h, NULL, 0);
    if (e >= 0) { what[1] = e; e = 0; what[6] = 1; }
  } else {
#ifdef _WIN32
    e = look_at(file_of(s->fd), what);
#else
    struct stat st;
    e = fstat(s->fd, &st) ? -errno : look_at(&st, what);
#endif
  }
  unpin(s);
  if (!e) memcpy(out, what, sizeof what);
  return e;
}
