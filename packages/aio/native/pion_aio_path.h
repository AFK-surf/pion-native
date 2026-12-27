/* What is done with names in the file system: delete, rename, make, list, look at. A part of `pion_aio.c`, included once.
 *
 * All of it may wait for a disk and none can be broken off, so a cancel counts only before it begins. A thread just does
 * it. A task of `Fibers` must not hold up the others: the ring does what it can, and another thread (`fiber_aside`) the rest. */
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
#ifdef FIBERS
#ifndef __linux__
static int32_t path_fiber(int64_t io, path_job *j) { return fiber_pool(io, path_run, j); }
#else
/* What the ring has an operation for; -EINVAL is also what a kernel says that lacks it, and then the other way tells. */
static int32_t path_fiber(int64_t io, path_job *j) {
  if (RINGLESS(t_sched)) return fiber_pool(io, path_run, j);
  uint64_t a = (uint64_t)(uintptr_t)j->a.name, b = (uint64_t)(uintptr_t)j->b.name;
  fiber *me = t_sched->cur;
  struct statx sx = {0};
  int32_t r = -EINVAL;
  me->firm = 1;
  switch (j->op) {
    case PION_AIO_DELETE_FILE: r = fiber_op(IORING_OP_UNLINKAT, AT_FDCWD, a, 0, 0, 0, FOREVER); break;
    case PION_AIO_DELETE_DIR: r = fiber_op(IORING_OP_UNLINKAT, AT_FDCWD, a, 0, 0, AT_REMOVEDIR, FOREVER); break;
    case PION_AIO_RENAME: r = fiber_op(IORING_OP_RENAMEAT, AT_FDCWD, a, (uint32_t)AT_FDCWD, b, 0, FOREVER); break;
    case PION_AIO_MAKE_DIR: r = fiber_op(IORING_OP_MKDIRAT, AT_FDCWD, a, 0777, 0, 0, FOREVER); break;
    case PION_AIO_STAT:
      r = fiber_op(IORING_OP_STATX, AT_FDCWD, a, STATX_BASIC_STATS, (uint64_t)(uintptr_t)&sx, j->follow ? 0 : AT_SYMLINK_NOFOLLOW, FOREVER);
      if (!r) {
#define NS_AT(x) ns_of(sx.stx_##x##time.tv_sec, sx.stx_##x##time.tv_nsec)
        const int64_t all[] = {kind_of(sx.stx_mode), (int64_t)sx.stx_size, NS_AT(m), NS_AT(c), NS_AT(a), (int64_t)sx.stx_ino, sx.stx_nlink};
        memcpy(j->out, all, sizeof all);
      }
      break;
  }
  me->firm = 0;
  return r == -EINVAL ? fiber_aside(path_run, j) : r;
}
#endif
#endif
static int32_t path_start(int64_t io, path_job *j, const void *a, int32_t alen, const void *b, int32_t blen) {
  int32_t e = real_io(io);
  if (!e) e = path_of(&j->a, a, alen);
  if (!e && j->op == PION_AIO_RENAME) e = path_of(&j->b, b, blen);
  if (!e && take_cancel(task_in(io))) e = CANCELED;
  if (e) return e;
#ifdef FIBERS
  if (t_sched) return path_fiber(io, j);
#endif
  return path_run(j);
}
int32_t pion_aio_path(int64_t io, int32_t op, const void *a, int32_t alen, const void *b, int32_t blen, int32_t follow, void *out) {
  CALL(WAITS);
  if (op < PION_AIO_DELETE_FILE || op > PION_AIO_STAT) return INVALID;
  int64_t what[7] = {0};
  path_job j;
  j.op = op;
  j.follow = follow;
  j.out = what;
  int32_t e = path_start(io, &j, a, alen, b, blen);
  if (!e && op == PION_AIO_STAT) memcpy(out, what, sizeof what);
  return e;
}
void *pion_aio_list_dir(int64_t io, const void *name, int32_t len, void *out) {
  CALL(WAITS);
  path_job j;
  j.op = PION_AIO_LIST;
  j.list = NULL;
  j.used = j.room = 0;
  int32_t e = path_start(io, &j, name, len, NULL, 0);
  if (e) { free(j.list); j.list = NULL; }
  int32_t r = e ? e : (int32_t)j.used;
  memcpy(out, &r, sizeof r);
  return j.list;
}
void pion_aio_free(void *p) { free(p); }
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
