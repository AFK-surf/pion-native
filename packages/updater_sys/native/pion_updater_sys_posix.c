// POSIX (macOS + Linux) OS primitives for `updater_sys`.
// Compiled on macOS and Linux; macOS-specific APFS/Security/NSURLSession functions live in `pion_updater_sys_mac.m`.
#ifndef _WIN32

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "pion_updater_sys.h"
#include "pion_updater_sys_slots.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/syscall.h>
#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE (1U << 1)
#endif
#endif

extern char **environ;

static void set_err(char *buf, int64_t cap, const char *msg) {
  if (!buf || cap <= 0) return;
  if (!msg) msg = "";
  snprintf(buf, (size_t)cap, "%s", msg);
}

int64_t pion_updater_sys_pid(void) {
  return (int64_t)getpid();
}

int64_t pion_updater_sys_ppid(void) {
  return (int64_t)getppid();
}

int64_t pion_updater_sys_mono_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

void pion_updater_sys_sleep_ms(int64_t ms) {
  if (ms <= 0) return;
  struct timespec req;
  req.tv_sec = (time_t)(ms / 1000LL);
  req.tv_nsec = (long)((ms % 1000LL) * 1000000LL);
  while (nanosleep(&req, &req) == -1 && errno == EINTR) {}
}

char *pion_updater_sys_os_name(int64_t *out_len) {
#ifdef __APPLE__
  const char *s = "darwin";
#else
  const char *s = "linux";
#endif
  size_t n = strlen(s);
  char *out = (char *)malloc(n + 1);
  if (!out) {
    if (out_len) *out_len = 0;
    return NULL;
  }
  memcpy(out, s, n + 1);
  if (out_len) *out_len = (int64_t)n;
  return out;
}

#ifndef __APPLE__
char *pion_updater_sys_os_version(int64_t *out_len) {
  struct utsname u;
  const char *rel = (uname(&u) == 0) ? u.release : "0.0";
  // Extract leading numeric dotted prefix (e.g. "6.12.118" from "6.12.118+deb13-amd64")
  size_t n = 0;
  while (rel[n] && ((rel[n] >= '0' && rel[n] <= '9') || rel[n] == '.')) n++;
  while (n > 0 && rel[n - 1] == '.') n--;
  if (n == 0) {
    rel = "0.0";
    n = 3;
  }
  char *out = (char *)malloc(n + 1);
  if (!out) {
    if (out_len) *out_len = 0;
    return NULL;
  }
  memcpy(out, rel, n);
  out[n] = '\0';
  if (out_len) *out_len = (int64_t)n;
  return out;
}
#endif

char *pion_updater_sys_random_hex(int32_t nbytes, int64_t *out_len) {
  if (out_len) *out_len = 0;
  if (nbytes <= 0 || nbytes > 256) return NULL;
  unsigned char raw[256];
  int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return NULL;
  size_t got = 0;
  while (got < (size_t)nbytes) {
    ssize_t r = read(fd, raw + got, (size_t)nbytes - got);
    if (r < 0) {
      if (errno == EINTR) continue;
      close(fd);
      return NULL;
    }
    if (r == 0) {
      close(fd);
      return NULL;
    }
    got += (size_t)r;
  }
  close(fd);
  char *hex = (char *)malloc((size_t)nbytes * 2 + 1);
  if (!hex) return NULL;
  static const char HEX[] = "0123456789abcdef";
  for (int32_t i = 0; i < nbytes; i++) {
    hex[2 * i] = HEX[(raw[i] >> 4) & 0xF];
    hex[2 * i + 1] = HEX[raw[i] & 0xF];
  }
  hex[nbytes * 2] = '\0';
  if (out_len) *out_len = (int64_t)nbytes * 2;
  return hex;
}

int64_t pion_updater_sys_lock_try(const char *lock_path, const char *mutex_prefix) {
  if (!lock_path || !*lock_path || !pion_updater_sys_mutex_prefix_or_default(mutex_prefix)) return -EINVAL;
  const char *slash = strrchr(lock_path, '/');
  if (slash && slash > lock_path) {
    size_t dn = (size_t)(slash - lock_path);
    char *dir = (char *)malloc(dn + 1);
    if (dir) {
      memcpy(dir, lock_path, dn);
      dir[dn] = '\0';
      (void)pion_updater_sys_mkdir_p(dir);
      free(dir);
    }
  }
  int fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
  if (fd < 0) return -errno;
  if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    int e = errno;
    close(fd);
    if (e == EWOULDBLOCK || e == EAGAIN) return 0;
    return -e;
  }
  // Write current PID for diagnostics only (lock ownership is the kernel flock).
  if (ftruncate(fd, 0) == 0) {
    char pidbuf[32];
    int pn = snprintf(pidbuf, sizeof pidbuf, "%lld\n", (long long)getpid());
    if (pn > 0) {
      ssize_t wr = write(fd, pidbuf, (size_t)pn);
      (void)wr;
    }
  }
  int64_t handle = pion_updater_sys_slot_put(PION_UPDATER_SYS_KIND_LOCK, fd, 0);
  if (handle > 0) return handle;
  close(fd);
  return -EMFILE;
}

int32_t pion_updater_sys_lock_release(int64_t handle) {
  intptr_t os = -1;
  if (pion_updater_sys_slot_take(handle, PION_UPDATER_SYS_KIND_LOCK, 0, &os) != 0) return -1;
  int fd = (int)os;
  (void)flock(fd, LOCK_UN);
  return close(fd) == 0 ? 0 : -errno;
}

int32_t pion_updater_sys_exists(const char *path) {
  if (!path || !*path) return 0;
  struct stat st;
  return lstat(path, &st) == 0 ? 1 : 0;
}

int32_t pion_updater_sys_is_dir(const char *path) {
  if (!path || !*path) return 0;
  struct stat st;
  return (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) ? 1 : 0;
}

int32_t pion_updater_sys_path_kind(const char *path) {
  if (!path || !*path) return 0;
  struct stat st;
  if (lstat(path, &st) != 0) return 0;
  if (S_ISLNK(st.st_mode)) return 3;
  if (S_ISREG(st.st_mode)) return 1;
  if (S_ISDIR(st.st_mode)) return 2;
  return 4;
}

int32_t pion_updater_sys_is_exec(const char *path) {
  if (!path || !*path) return 0;
  struct stat st;
  if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return 0;
  return access(path, X_OK) == 0 ? 1 : 0;
}

int32_t pion_updater_sys_set_exec(const char *path) {
  if (!path || !*path) return -EINVAL;
  struct stat st;
  if (stat(path, &st) != 0) return -errno;
  if (chmod(path, st.st_mode | 0111) != 0) return -errno;
  return 0;
}

int32_t pion_updater_sys_is_writable_dir(const char *dir_path) {
  if (!dir_path || !*dir_path) return 0;
  return (pion_updater_sys_is_dir(dir_path) && access(dir_path, W_OK | X_OK) == 0) ? 1 : 0;
}

int64_t pion_updater_sys_file_size(const char *path) {
  if (!path || !*path) return -1;
  struct stat st;
  if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return -1;
  return (int64_t)st.st_size;
}

int32_t pion_updater_sys_set_cwd(const char *path) {
  return (path && *path && chdir(path) == 0) ? 0 : -1;
}

int32_t pion_updater_sys_mkdir_p(const char *path) {
  if (!path || !*path) return -EINVAL;
  size_t len = strlen(path);
  char *buf = (char *)malloc(len + 1);
  if (!buf) return -ENOMEM;
  memcpy(buf, path, len + 1);
  for (size_t i = 1; i <= len; i++) {
    if (buf[i] == '/' || buf[i] == '\0') {
      char saved = buf[i];
      buf[i] = '\0';
      if (buf[0] != '\0' && mkdir(buf, 0755) != 0 && errno != EEXIST) {
        int e = errno;
        free(buf);
        return -e;
      }
      buf[i] = saved;
    }
  }
  free(buf);
  return 0;
}

int32_t pion_updater_sys_rm_rf(const char *path) {
  if (!path || !*path) return -EINVAL;
  // Refuse trivial root destruction.
  if (strcmp(path, "/") == 0) return -EPERM;
  struct stat st;
  if (lstat(path, &st) != 0) {
    return errno == ENOENT ? 0 : -errno;
  }
  if (!S_ISDIR(st.st_mode)) {
    return unlink(path) == 0 || errno == ENOENT ? 0 : -errno;
  }
  DIR *d = opendir(path);
  if (!d) return -errno;
  struct dirent *ent;
  int first_err = 0;
  while ((ent = readdir(d)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
    size_t p_len = strlen(path), n_len = strlen(ent->d_name);
    char *child = (char *)malloc(p_len + n_len + 2);
    if (!child) {
      first_err = -ENOMEM;
      break;
    }
    memcpy(child, path, p_len);
    child[p_len] = '/';
    memcpy(child + p_len + 1, ent->d_name, n_len + 1);
    int r = pion_updater_sys_rm_rf(child);
    free(child);
    if (r != 0 && first_err == 0) first_err = r;
  }
  closedir(d);
  if (rmdir(path) != 0 && errno != ENOENT && first_err == 0) first_err = -errno;
  return first_err;
}

static void fsync_parent_dir(const char *path) {
  const char *slash = strrchr(path, '/');
  if (!slash) return;
  size_t dn = (slash == path) ? 1 : (size_t)(slash - path);
  char *dir = (char *)malloc(dn + 1);
  if (!dir) return;
  memcpy(dir, path, dn);
  dir[dn] = '\0';
  int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dfd >= 0) {
    (void)fsync(dfd);
    close(dfd);
  }
  free(dir);
}

int32_t pion_updater_sys_rename(const char *src, const char *dst) {
  if (!src || !dst) return -EINVAL;
  if (rename(src, dst) != 0) return -errno;
  fsync_parent_dir(dst);
  return 0;
}

int32_t pion_updater_sys_rename_retry(const char *src, const char *dst, int64_t timeout_ms) {
  (void)timeout_ms;
  return pion_updater_sys_rename(src, dst);
}

int32_t pion_updater_sys_symlink(const char *target, const char *link_path) {
  if (!target || !*target || !link_path || !*link_path) return -1;
  return symlink(target, link_path) == 0 ? 0 : -1;
}

int32_t pion_updater_sys_link_or_copy(const char *src, const char *dst) {
  if (!src || !*src || !dst || !*dst) return -EINVAL;
  if (link(src, dst) == 0) return 0;
  int in_fd = open(src, O_RDONLY | O_CLOEXEC);
  if (in_fd < 0) return -errno;
  struct stat st;
  if (fstat(in_fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    int e = errno ? errno : EINVAL;
    close(in_fd);
    return -e;
  }
  mode_t mode = (st.st_mode & 0777) ? (st.st_mode & 0777) : 0644;
  int out_fd = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
  if (out_fd < 0) {
    int e = errno;
    close(in_fd);
    return -e;
  }
  char buf[65536];
  int rc = 0;
  for (;;) {
    ssize_t r = read(in_fd, buf, sizeof buf);
    if (r < 0) {
      if (errno == EINTR) continue;
      rc = -errno;
      break;
    }
    if (r == 0) break;
    ssize_t off = 0;
    while (off < r) {
      ssize_t w = write(out_fd, buf + off, (size_t)(r - off));
      if (w < 0) {
        if (errno == EINTR) continue;
        rc = -errno;
        break;
      }
      off += w;
    }
    if (rc != 0) break;
  }
  if (rc == 0 && fsync(out_fd) != 0) rc = -errno;
  if (close(out_fd) != 0 && rc == 0) rc = -errno;
  close(in_fd);
  if (rc != 0) {
    unlink(dst);
    return rc;
  }
  if (chmod(dst, mode) != 0) {
    int e = errno;
    unlink(dst);
    return -e;
  }
  return 0;
}

int32_t pion_updater_sys_exe_in_use(const char *exe_path, const char *env_prefix) {
  const char *prefix = pion_updater_sys_env_prefix_or_default(env_prefix);
  if (!prefix) return -1;
  if (!exe_path || !*exe_path) return 0;
  char test_var[96];
  snprintf(test_var, sizeof test_var, "%s_TEST_IN_USE_PATH", prefix);
  const char *test_busy = getenv(test_var);
  if (test_busy && *test_busy && strcmp(test_busy, exe_path) == 0) {
    return 1;
  }
  int fd = open(exe_path, O_WRONLY | O_CLOEXEC);
  if (fd >= 0) {
    close(fd);
    return 0;
  }
  if (errno == ETXTBSY) return 1;
  if (errno == ENOENT || errno == ENOTDIR) return 0;
  return -1;
}

char *pion_updater_sys_read_file(const char *path, int64_t *out_len) {
  if (out_len) *out_len = 0;
  if (!path || !*path) return NULL;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return NULL;
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    close(fd);
    return NULL;
  }
  size_t sz = (size_t)st.st_size;
  char *buf = (char *)malloc(sz + 1);
  if (!buf) {
    close(fd);
    return NULL;
  }
  size_t got = 0;
  while (got < sz) {
    ssize_t r = read(fd, buf + got, sz - got);
    if (r < 0) {
      if (errno == EINTR) continue;
      free(buf);
      close(fd);
      return NULL;
    }
    if (r == 0) break;
    got += (size_t)r;
  }
  close(fd);
  buf[got] = '\0';
  if (out_len) *out_len = (int64_t)got;
  return buf;
}

char *pion_updater_sys_read_file_range(const char *path, int64_t offset, int64_t len, int64_t *out_len) {
  if (out_len) *out_len = 0;
  if (!path || !*path || offset < 0 || len < 0) return NULL;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return NULL;
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    close(fd);
    return NULL;
  }
  int64_t fsz = (int64_t)st.st_size;
  if (fsz < 0 || offset >= fsz || len == 0) {
    close(fd);
    char *empty = (char *)malloc(1);
    if (!empty) return NULL;
    empty[0] = '\0';
    return empty;
  }
  int64_t avail = fsz - offset;
  int64_t want = len < avail ? len : avail;
  if ((uint64_t)want > SIZE_MAX - 1) {
    close(fd);
    return NULL;
  }
  char *buf = (char *)malloc((size_t)want + 1);
  if (!buf) {
    close(fd);
    return NULL;
  }
  size_t got = 0;
  while (got < (size_t)want) {
    ssize_t r = pread(fd, buf + got, (size_t)want - got, (off_t)(offset + (int64_t)got));
    if (r < 0) {
      if (errno == EINTR) continue;
      free(buf);
      close(fd);
      return NULL;
    }
    if (r == 0) break;
    got += (size_t)r;
  }
  close(fd);
  buf[got] = '\0';
  if (out_len) *out_len = (int64_t)got;
  return buf;
}

char *pion_updater_sys_read_file_prefix(const char *path, int64_t max_bytes, int64_t *out_len) {
  return pion_updater_sys_read_file_range(path, 0, max_bytes, out_len);
}

int64_t pion_updater_sys_file_write_open(const char *path, int32_t exec_mode) {
  if (!path || !*path) return -1;
  mode_t mode = exec_mode ? 0755 : 0644;
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
  if (fd < 0) return -1;
  if (exec_mode != 0 && fchmod(fd, 0755) != 0) {
    close(fd);
    return -1;
  }
  int64_t handle = pion_updater_sys_slot_put(PION_UPDATER_SYS_KIND_WRITER, fd, 0);
  if (handle <= 0) close(fd);
  return handle;
}

int32_t pion_updater_sys_file_write_chunk(int64_t handle, const char *data, int64_t len) {
  intptr_t os = -1;
  if (len < 0 || (len > 0 && !data)) return -1;
  if (pion_updater_sys_slot_pin(handle, PION_UPDATER_SYS_KIND_WRITER, &os) != 0) return -1;
  int64_t put = 0;
  while (put < len) {
    ssize_t w = write((int)os, data + put, (size_t)(len - put));
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) break;
    put += (int64_t)w;
  }
  pion_updater_sys_slot_unpin(handle);
  return put == len ? 0 : -1;
}

int32_t pion_updater_sys_file_write_close(int64_t handle) {
  intptr_t os = -1;
  if (pion_updater_sys_slot_take(handle, PION_UPDATER_SYS_KIND_WRITER, 0, &os) != 0) return -1;
  return close((int)os) == 0 ? 0 : -1;
}

int32_t pion_updater_sys_write_file_atomic(const char *path, const char *data, int64_t len, int64_t retry_ms) {
  (void)retry_ms; // rename(2) replaces a file others hold open
  if (!path || !*path || len < 0 || (len > 0 && !data)) return -EINVAL;
  const char *slash = strrchr(path, '/');
  if (slash && slash > path) {
    size_t dn = (size_t)(slash - path);
    char *dir = (char *)malloc(dn + 1);
    if (!dir) return -ENOMEM;
    memcpy(dir, path, dn);
    dir[dn] = '\0';
    int mr = pion_updater_sys_mkdir_p(dir);
    free(dir);
    if (mr != 0) return mr;
  }
  size_t plen = strlen(path);
  char *tmp = (char *)malloc(plen + 96);
  if (!tmp) return -ENOMEM;
  static _Atomic uint64_t writes;  // (two threads may write one file within a millisecond)
  snprintf(tmp, plen + 96, "%s.tmp.%lld.%lld.%llu", path, (long long)getpid(), (long long)pion_updater_sys_mono_ms(),
           (unsigned long long)atomic_fetch_add(&writes, 1));

  int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
  if (fd < 0) {
    int e = errno;
    free(tmp);
    return -e;
  }
  int64_t put = 0;
  while (put < len) {
    ssize_t w = write(fd, data + put, (size_t)(len - put));
    if (w < 0) {
      if (errno == EINTR) continue;
      int e = errno;
      close(fd);
      unlink(tmp);
      free(tmp);
      return -e;
    }
    put += (int64_t)w;
  }
  int sync_rc = fsync(fd);
  int close_rc = close(fd);
  if (sync_rc != 0 || close_rc != 0) {
    int e = errno;
    unlink(tmp);
    free(tmp);
    return -(e ? e : EIO);
  }
  if (rename(tmp, path) != 0) {
    int e = errno;
    unlink(tmp);
    free(tmp);
    return -e;
  }
  fsync_parent_dir(path);
  free(tmp);
  return 0;
}

char *pion_updater_sys_list_dir(const char *dir_path, int64_t *out_len) {
  if (out_len) *out_len = 0;
  if (!dir_path || !*dir_path) return NULL;
  DIR *d = opendir(dir_path);
  if (!d) return NULL;
  size_t cap = 256, used = 0;
  char *buf = (char *)malloc(cap);
  if (!buf) {
    closedir(d);
    return NULL;
  }
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
    size_t n = strlen(ent->d_name) + 1;
    if (used + n > cap) {
      size_t next_cap = cap * 2;
      while (next_cap < used + n) next_cap *= 2;
      char *nb = (char *)realloc(buf, next_cap);
      if (!nb) {
        free(buf);
        closedir(d);
        return NULL;
      }
      buf = nb;
      cap = next_cap;
    }
    memcpy(buf + used, ent->d_name, n);
    used += n;
  }
  closedir(d);
  if (out_len) *out_len = (int64_t)used;
  return buf;
}

char *pion_updater_sys_list_entries(const char *dir_path, int64_t *out_len) {
  if (out_len) *out_len = 0;
  if (!dir_path || !*dir_path) return NULL;
  DIR *d = opendir(dir_path);
  if (!d) return NULL;
  size_t cap = 256, used = 0;
  char *buf = (char *)malloc(cap);
  if (!buf) {
    closedir(d);
    return NULL;
  }
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
    size_t n = strlen(ent->d_name) + 1;
    if (used + n > cap) {
      size_t next_cap = cap * 2;
      while (next_cap < used + n) next_cap *= 2;
      char *nb = (char *)realloc(buf, next_cap);
      if (!nb) {
        free(buf);
        closedir(d);
        return NULL;
      }
      buf = nb;
      cap = next_cap;
    }
    memcpy(buf + used, ent->d_name, n);
    used += n;
  }
  closedir(d);
  if (out_len) *out_len = (int64_t)used;
  return buf;
}

int32_t pion_updater_sys_signal_usr2(int64_t pid) {
  if (pid <= 0 || pid > (int64_t)INT32_MAX) return -1;
  return kill((pid_t)pid, SIGUSR2) == 0 ? 0 : -1;
}

int32_t pion_updater_sys_win_named_pipe_write(
    const char *pipe_name,
    const char *data,
    int64_t len,
    int64_t timeout_ms,
    char *err_buf,
    int64_t err_cap) {
  (void)pipe_name;
  (void)data;
  (void)len;
  (void)timeout_ms;
  set_err(err_buf, err_cap, "named pipes are only available on Windows");
  return -1;
}

int32_t pion_updater_sys_pid_alive(int64_t pid) {
  if (pid <= 0) return 0;
  // Reap zombie if this pid happens to be our own direct child so crashed children don't look alive until timeout.
  int st = 0;
  pid_t wp = waitpid((pid_t)pid, &st, WNOHANG);
  if (wp == (pid_t)pid) return 0;
  if (kill((pid_t)pid, 0) == 0) return 1;
  if (errno == EPERM) return 1;
  return 0;
}

int32_t pion_updater_sys_wait_pid_gone(int64_t pid, int64_t timeout_ms) {
  if (pid <= 0) return 1;
  int64_t start = pion_updater_sys_mono_ms();
  for (;;) {
    if (pion_updater_sys_pid_alive(pid) == 0) return 1;
    if (timeout_ms >= 0 && (pion_updater_sys_mono_ms() - start) >= timeout_ms) return 0;
    pion_updater_sys_sleep_ms(50);
  }
}

int32_t pion_updater_sys_terminate_pid(int64_t pid, int64_t grace_ms) {
  if (pid <= 0) return 1;
  if (pion_updater_sys_pid_alive(pid) == 0) return 1;
  (void)kill((pid_t)pid, SIGTERM);
  int64_t g = grace_ms > 0 ? grace_ms : 1500;
  if (pion_updater_sys_wait_pid_gone(pid, g) == 1) return 1;
  (void)kill((pid_t)pid, SIGKILL);
  return pion_updater_sys_wait_pid_gone(pid, 3000);
}

static char **split_nul_argv(const char *program, const char *argv_nul, int64_t argv_len, int *out_argc) {
  int count = 0;
  if (argv_nul && argv_len > 0) {
    for (int64_t i = 0; i < argv_len; i++) {
      if (argv_nul[i] == '\0') count++;
    }
  }
  if (count == 0) {
    char **av = (char **)calloc(2, sizeof(char *));
    if (!av) return NULL;
    av[0] = strdup(program);
    *out_argc = 1;
    return av;
  }
  char **av = (char **)calloc((size_t)count + 1, sizeof(char *));
  if (!av) return NULL;
  int idx = 0;
  int64_t start = 0;
  for (int64_t i = 0; i < argv_len && idx < count; i++) {
    if (argv_nul[i] == '\0') {
      av[idx++] = strdup(argv_nul + start);
      start = i + 1;
    }
  }
  *out_argc = idx;
  return av;
}

static void free_argv(char **av, int argc) {
  if (!av) return;
  for (int i = 0; i < argc; i++) free(av[i]);
  free(av);
}

static char *resolve_spawn_program(const char *program, const char *cwd) {
  // If `program` is a relative path containing `/` and `cwd` will change, resolve it before chdir so execvp finds it.
  if (cwd && *cwd && program[0] != '/' && strchr(program, '/') != NULL) {
    char *abs = realpath(program, NULL);
    if (abs) return abs;
  }
  return strdup(program);
}

int64_t pion_updater_sys_spawn_detached(
    const char *program,
    const char *argv_nul,
    int64_t argv_len,
    const char *cwd,
    char *err_buf,
    int64_t err_cap) {
  if (!program || !*program) {
    set_err(err_buf, err_cap, "empty program path");
    return -EINVAL;
  }
  char *resolved_prog = resolve_spawn_program(program, cwd);
  if (!resolved_prog) {
    set_err(err_buf, err_cap, "out of memory");
    return -ENOMEM;
  }
  int argc = 0;
  char **av = split_nul_argv(resolved_prog, argv_nul, argv_len, &argc);
  if (!av) {
    free(resolved_prog);
    set_err(err_buf, err_cap, "out of memory");
    return -ENOMEM;
  }
  // CLOEXEC error pipe: child writes errno if chdir/execvp fails; EOF means execvp succeeded.
  int errpipe[2] = {-1, -1};
  if (pipe(errpipe) != 0) {
    int e = errno;
    free(resolved_prog);
    free_argv(av, argc);
    set_err(err_buf, err_cap, strerror(e));
    return -e;
  }
  (void)fcntl(errpipe[0], F_SETFD, FD_CLOEXEC);
  (void)fcntl(errpipe[1], F_SETFD, FD_CLOEXEC);

  pid_t pid = fork();
  if (pid < 0) {
    int e = errno;
    close(errpipe[0]);
    close(errpipe[1]);
    free(resolved_prog);
    free_argv(av, argc);
    set_err(err_buf, err_cap, strerror(e));
    return -e;
  }
  if (pid == 0) {
    close(errpipe[0]);
    // Detach into its own session so parent termination / logout doesn't SIGHUP us.
    (void)setsid();
    if (cwd && *cwd && chdir(cwd) != 0) {
      int ce = errno ? errno : EIO;
      ssize_t wr = write(errpipe[1], &ce, sizeof ce);
      (void)wr;
      _exit(126);
    }
    execvp(resolved_prog, av);
    int ee = errno ? errno : ENOENT;
    ssize_t wr = write(errpipe[1], &ee, sizeof ee);
    (void)wr;
    _exit(127);
  }
  close(errpipe[1]);
  free(resolved_prog);
  free_argv(av, argc);

  int child_err = 0;
  ssize_t nr = 0;
  do {
    nr = read(errpipe[0], &child_err, sizeof child_err);
  } while (nr < 0 && errno == EINTR);
  close(errpipe[0]);
  if (nr == (ssize_t)sizeof child_err) {
    int st = 0;
    (void)waitpid(pid, &st, 0);
    set_err(err_buf, err_cap, strerror(child_err));
    return -(child_err > 0 ? child_err : EIO);
  }
  return (int64_t)pid;
}

int32_t pion_updater_sys_spawn_wait(
    const char *program,
    const char *argv_nul,
    int64_t argv_len,
    const char *cwd,
    int64_t timeout_ms,
    int32_t *out_exit_code,
    char *err_buf,
    int64_t err_cap) {
  if (out_exit_code) *out_exit_code = -1;
  if (!program || !*program) {
    set_err(err_buf, err_cap, "empty program path");
    return -EINVAL;
  }
  char *resolved_prog = resolve_spawn_program(program, cwd);
  if (!resolved_prog) {
    set_err(err_buf, err_cap, "out of memory");
    return -ENOMEM;
  }
  int argc = 0;
  char **av = split_nul_argv(resolved_prog, argv_nul, argv_len, &argc);
  if (!av) {
    free(resolved_prog);
    set_err(err_buf, err_cap, "out of memory");
    return -ENOMEM;
  }
  int errpipe[2] = {-1, -1};
  if (pipe(errpipe) != 0) {
    int e = errno;
    free(resolved_prog);
    free_argv(av, argc);
    set_err(err_buf, err_cap, strerror(e));
    return -e;
  }
  (void)fcntl(errpipe[0], F_SETFD, FD_CLOEXEC);
  (void)fcntl(errpipe[1], F_SETFD, FD_CLOEXEC);

  pid_t pid = fork();
  if (pid < 0) {
    int e = errno;
    close(errpipe[0]);
    close(errpipe[1]);
    free(resolved_prog);
    free_argv(av, argc);
    set_err(err_buf, err_cap, strerror(e));
    return -e;
  }
  if (pid == 0) {
    close(errpipe[0]);
    if (cwd && *cwd && chdir(cwd) != 0) {
      int ce = errno ? errno : EIO;
      ssize_t wr = write(errpipe[1], &ce, sizeof ce);
      (void)wr;
      _exit(126);
    }
    execvp(resolved_prog, av);
    int ee = errno ? errno : ENOENT;
    ssize_t wr = write(errpipe[1], &ee, sizeof ee);
    (void)wr;
    _exit(127);
  }
  close(errpipe[1]);
  free(resolved_prog);
  free_argv(av, argc);

  int child_err = 0;
  ssize_t nr = 0;
  do {
    nr = read(errpipe[0], &child_err, sizeof child_err);
  } while (nr < 0 && errno == EINTR);
  close(errpipe[0]);
  if (nr == (ssize_t)sizeof child_err) {
    int st = 0;
    (void)waitpid(pid, &st, 0);
    set_err(err_buf, err_cap, strerror(child_err));
    return -(child_err > 0 ? child_err : EIO);
  }

  int64_t start = pion_updater_sys_mono_ms();
  int64_t poll_ms = 1;
  int status = 0;
  for (;;) {
    pid_t r = waitpid(pid, &status, timeout_ms < 0 ? 0 : WNOHANG);
    if (r == pid) {
      if (out_exit_code) {
        if (WIFEXITED(status)) *out_exit_code = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) *out_exit_code = 128 + WTERMSIG(status);
        else *out_exit_code = -1;
      }
      return 0;
    }
    if (r < 0) {
      if (errno == EINTR) continue;
      set_err(err_buf, err_cap, strerror(errno));
      return -errno;
    }
    if (timeout_ms >= 0 && (pion_updater_sys_mono_ms() - start) >= timeout_ms) {
      (void)kill(pid, SIGTERM);
      pion_updater_sys_sleep_ms(200);
      if (waitpid(pid, &status, WNOHANG) == 0) {
        (void)kill(pid, SIGKILL);
        (void)waitpid(pid, &status, 0);
      }
      set_err(err_buf, err_cap, "child timed out");
      return 1;
    }
    int64_t nap = poll_ms;
    if (timeout_ms >= 0) {
      int64_t rem = timeout_ms - (pion_updater_sys_mono_ms() - start);
      if (rem <= 0) continue;
      if (nap > rem) nap = rem;
    }
    pion_updater_sys_sleep_ms(nap);
    if (poll_ms < 25) {
      poll_ms *= 2;
      if (poll_ms > 25) poll_ms = 25;
    }
  }
}

#ifdef PION_UPDATER_SYS_TESTING
static int32_t g_test_start_delay_s = 0;
void pion_updater_sys_test_set_start_delay(int32_t seconds) { g_test_start_delay_s = seconds; }
#endif

// At most this much is read between two looks at the clock, so that a program that never stops writing is ended in time.
#define CAPTURE_PASS 65536

// What there is in the pipe now, at most CAPTURE_PASS bytes of it, kept while it fits. Whether there may be more.
static int capture_take(int fd, char *out, int64_t out_cap, int64_t *used) {
  char buf[4096];
  for (int64_t taken = 0; taken < CAPTURE_PASS;) {
    ssize_t n = read(fd, buf, sizeof buf);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return 0;
    taken += n;
    int64_t room = out_cap - *used;
    int64_t keep = (int64_t)n < room ? (int64_t)n : room;
    if (keep > 0) {
      memcpy(out + *used, buf, (size_t)keep);
      *used += keep;
    }
  }
  return 1;
}

#ifdef PION_UPDATER_SYS_TESTING
int64_t pion_updater_sys_test_capture_pass(const char *path) {
  static char kept[2 * CAPTURE_PASS];
  int64_t used = 0;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  int more = capture_take(fd, kept, sizeof kept, &used);
  close(fd);
  return more ? used : -1;
}
#endif

int32_t pion_updater_sys_run_capture(
    const char *program,
    const char *argv_nul,
    int64_t argv_len,
    int64_t timeout_ms,
    char *out,
    int64_t out_cap,
    int64_t *out_len,
    int32_t *out_exit_code,
    char *err_buf,
    int64_t err_cap) {
  if (out_len) *out_len = 0;
  if (out_exit_code) *out_exit_code = -1;
  if (!program || !*program || !out || out_cap <= 0 || !out_len || !out_exit_code || timeout_ms < 0) {
    set_err(err_buf, err_cap, "invalid arguments");
    return -EINVAL;
  }
  int64_t start = pion_updater_sys_mono_ms();
  int argc = 0;
  char **av = split_nul_argv(program, argv_nul, argv_len, &argc);
  int said[2] = {-1, -1}, failed[2] = {-1, -1};
  int null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
  pid_t pid = -1;
  int e = av ? 0 : ENOMEM;
  if (!e && (null_fd < 0 || pipe(said) != 0 || pipe(failed) != 0)) e = errno;
  if (!e) {
    for (int i = 0; i < 2; i++) {
      (void)fcntl(said[i], F_SETFD, FD_CLOEXEC);
      (void)fcntl(failed[i], F_SETFD, FD_CLOEXEC);
    }
    (void)fcntl(said[0], F_SETFL, O_NONBLOCK);
    (void)fcntl(failed[0], F_SETFL, O_NONBLOCK);
    pid = fork();
    if (pid < 0) e = errno;
  }
  if (pid == 0) {
    // A group of its own, so that whatever it starts can be ended with it.
    (void)setpgid(0, 0);
#ifdef PION_UPDATER_SYS_TESTING
    if (g_test_start_delay_s > 0) (void)sleep((unsigned)g_test_start_delay_s);
#endif
    if (dup2(null_fd, 0) == 0 && dup2(said[1], 1) == 1 && dup2(null_fd, 2) == 2) execv(program, av);
    int ce = errno ? errno : EIO;
    ssize_t wr = write(failed[1], &ce, sizeof ce);
    (void)wr;
    _exit(127);
  }
  if (null_fd >= 0) close(null_fd);
  if (said[1] >= 0) close(said[1]);
  if (failed[1] >= 0) close(failed[1]);
  free_argv(av, argc);
  if (pid > 0) (void)setpgid(pid, pid);
  if (e) {
    if (said[0] >= 0) close(said[0]);
    if (failed[0] >= 0) close(failed[0]);
    set_err(err_buf, err_cap, strerror(e));
    return -e;
  }

  // The end of the program itself is waited for, not that of the pipe: something it started may hold that open. Its start
  // is not waited for apart: one that cannot be started ends too, and says why in `failed`.
  int timed_out = 0;
  for (;;) {
    int more = capture_take(said[0], out, out_cap, out_len);
    siginfo_t si;
    memset(&si, 0, sizeof si);
    if (waitid(P_PID, (id_t)pid, &si, WEXITED | WNOHANG | WNOWAIT) == 0 && si.si_pid == pid) break;
    int64_t left = timeout_ms - (pion_updater_sys_mono_ms() - start);
    if (left <= 0) {
      timed_out = 1;
      break;
    }
    if (!more) pion_updater_sys_sleep_ms(left < 5 ? left : 5);
  }
  (void)kill(-pid, SIGKILL);  // (before it is reaped: until then nobody else has the group's number)
  if (timed_out) (void)kill(pid, SIGKILL);
  int status = 0;
  if (timed_out) {
    // (one held up in the system, by a disk that does not answer say, may not end at once even so: it is left behind)
    for (int i = 0; i < 200 && waitpid(pid, &status, WNOHANG) == 0; i++) pion_updater_sys_sleep_ms(5);
  } else {
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (read(failed[0], &e, sizeof e) != (ssize_t)sizeof e) e = 0;
    if (!e) {
      (void)capture_take(said[0], out, out_cap, out_len);
      *out_exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }
  }
  close(said[0]);
  close(failed[0]);
  if (e) {
    set_err(err_buf, err_cap, strerror(e));
    return -e;
  }
  if (timed_out) set_err(err_buf, err_cap, "timed out");
  return timed_out;
}

// ---- Non-macOS POSIX implementations (Linux) ----
#ifndef __APPLE__

#include <sys/statvfs.h>

char *pion_updater_sys_pid_exe_path(int64_t pid, int64_t *out_len) {
  if (out_len) *out_len = 0;
  if (pid <= 0 || pid > (int64_t)INT32_MAX) return NULL;
  char link_path[64];
  snprintf(link_path, sizeof link_path, "/proc/%lld/exe", (long long)pid);
  size_t cap = 512;
  for (;;) {
    char *buf = (char *)malloc(cap);
    if (!buf) return NULL;
    ssize_t n = readlink(link_path, buf, cap);
    if (n < 0) {
      free(buf);
      return NULL;
    }
    if ((size_t)n < cap) {
      buf[n] = '\0';
      static const char deleted_suffix[] = " (deleted)";
      size_t slen = sizeof(deleted_suffix) - 1;
      if ((size_t)n > slen && memcmp(buf + (size_t)n - slen, deleted_suffix, slen) == 0) {
        n -= (ssize_t)slen;
        buf[n] = '\0';
      }
      if (out_len) *out_len = (int64_t)n;
      return buf;
    }
    free(buf);
    if (cap >= 65536) return NULL;
    cap *= 2;
  }
}

int32_t pion_updater_sys_same_volume(const char *path_a, const char *path_b) {
  struct stat sa, sb;
  if (!path_a || !path_b) return 0;
  if (stat(path_a, &sa) != 0) {
    const char *sl = strrchr(path_a, '/');
    if (!sl) return 0;
    size_t dn = (sl == path_a) ? 1 : (size_t)(sl - path_a);
    char *dir = (char *)malloc(dn + 1);
    if (!dir) return 0;
    memcpy(dir, path_a, dn);
    dir[dn] = '\0';
    int ok = stat(dir, &sa) == 0;
    free(dir);
    if (!ok) return 0;
  }
  if (stat(path_b, &sb) != 0) {
    const char *sl = strrchr(path_b, '/');
    if (!sl) return 0;
    size_t dn = (sl == path_b) ? 1 : (size_t)(sl - path_b);
    char *dir = (char *)malloc(dn + 1);
    if (!dir) return 0;
    memcpy(dir, path_b, dn);
    dir[dn] = '\0';
    int ok = stat(dir, &sb) == 0;
    free(dir);
    if (!ok) return 0;
  }
  return sa.st_dev == sb.st_dev ? 1 : 0;
}

int32_t pion_updater_sys_atomic_swap(const char *path_a, const char *path_b, char *err_buf, int64_t err_cap) {
#if defined(__linux__) && defined(SYS_renameat2)
  if (syscall(SYS_renameat2, AT_FDCWD, path_a, AT_FDCWD, path_b, (unsigned int)RENAME_EXCHANGE) == 0) {
    fsync_parent_dir(path_a);
    fsync_parent_dir(path_b);
    return 0;
  }
  int e = errno;
  set_err(err_buf, err_cap, strerror(e));
  return -e;
#else
  (void)path_a; (void)path_b;
  set_err(err_buf, err_cap, "atomic swap unsupported on this POSIX platform");
  return -ENOTSUP;
#endif
}

int32_t pion_updater_sys_strip_quarantine(const char *path) {
  (void)path;
  return 0;
}

char *pion_updater_sys_resolve_translocated(const char *bundle_path, int64_t *out_len) {
  if (out_len) *out_len = 0;
  if (!bundle_path) return NULL;
  size_t n = strlen(bundle_path);
  char *out = (char *)malloc(n + 1);
  if (!out) return NULL;
  memcpy(out, bundle_path, n + 1);
  if (out_len) *out_len = (int64_t)n;
  return out;
}

int32_t pion_updater_sys_mac_verify_bundle(
    const char *staged_app,
    const char *target_app,
    int64_t expected_build,
    int64_t prev_build,
    int32_t require_signed,
    char *err_buf,
    int64_t err_cap) {
  (void)staged_app; (void)target_app; (void)expected_build; (void)prev_build; (void)require_signed;
  set_err(err_buf, err_cap, "mac bundle verification is only available on macOS");
  return -ENOTSUP;
}

int64_t pion_updater_sys_mac_open_app(
    const char *app_path,
    const char *nonce,
    int64_t build,
    const char *state_dir,
    const char *env_prefix,
    int64_t timeout_ms,
    int64_t *out_end,
    char *err_buf,
    int64_t err_cap) {
  (void)app_path; (void)nonce; (void)build; (void)state_dir; (void)env_prefix; (void)timeout_ms;
  if (out_end) *out_end = -1;
  set_err(err_buf, err_cap, "mac open is only available on macOS");
  return -ENOTSUP;
}

int32_t pion_updater_sys_mac_terminate_bundle(const char *app_path, int64_t grace_ms) {
  (void)app_path; (void)grace_ms;
  return 0;
}

int32_t pion_updater_sys_mac_pid_in_bundle(int64_t pid, const char *app_path) {
  (void)app_path;
  return pion_updater_sys_pid_alive(pid);
}

int32_t pion_updater_sys_mac_refresh_bundle(const char *path) {
  (void)path;
  return 0;
}

int32_t pion_updater_sys_mac_ls_unregister(const char *path) {
  (void)path;
  return 0;
}

int32_t pion_updater_sys_mac_pid_image_in_bundle(int64_t pid, const char *app_path) {
  (void)pid;
  (void)app_path;
  return 0;
}

// Resumable HTTPS download on Linux via system `curl` (zero bundled TLS/CA bloat, inherits OS trust store & proxy).
int32_t pion_updater_sys_http_download(
    const char *url,
    const char *dest_path,
    int64_t expected_size,
    const char *user_agent,
    char *err_buf,
    int64_t err_cap) {
  (void)user_agent;
  if (!url || !*url || !dest_path || !*dest_path) {
    set_err(err_buf, err_cap, "invalid url or dest_path");
    return -EINVAL;
  }
  size_t dlen = strlen(dest_path);
  char *part = (char *)malloc(dlen + 6);
  if (!part) {
    set_err(err_buf, err_cap, "out of memory");
    return -ENOMEM;
  }
  snprintf(part, dlen + 6, "%s.part", dest_path);
  if (expected_size > 0 && pion_updater_sys_file_size(part) > expected_size) {
    unlink(part);
  }
  // Pass strictly via argv array (zero shell interpolation).
  int https_only = strncasecmp(url, "https://", 8) == 0;
  const char *args[] = {
      "curl", "-fsSL", "--retry", "5", "--retry-delay", "1",
      "--connect-timeout", "30", "-C", "-", "-H", "Cache-Control: no-cache",
      https_only ? "--proto" : NULL, https_only ? "=https" : NULL,
      https_only ? "--proto-redir" : NULL, https_only ? "=https" : NULL,
      "-o", part, "--", url};
  size_t total = 0;
  for (size_t i = 0; i < sizeof(args) / sizeof(args[0]); i++) {
    if (args[i]) total += strlen(args[i]) + 1;
  }
  char *nul = (char *)malloc(total);
  if (!nul) {
    free(part);
    set_err(err_buf, err_cap, "out of memory");
    return -ENOMEM;
  }
  size_t pos = 0;
  for (size_t i = 0; i < sizeof(args) / sizeof(args[0]); i++) {
    if (!args[i]) continue;
    size_t n = strlen(args[i]) + 1;
    memcpy(nul + pos, args[i], n);
    pos += n;
  }
  int32_t exit_code = -1;
  int32_t rc = pion_updater_sys_spawn_wait("curl", nul, (int64_t)total, NULL, 600000, &exit_code, err_buf, err_cap);
  free(nul);
  if (rc != 0 || exit_code != 0) {
    if (err_buf && !err_buf[0]) snprintf(err_buf, (size_t)err_cap, "curl failed with exit %d", exit_code);
    free(part);
    return -EIO;
  }
  if (expected_size > 0) {
    int64_t got = pion_updater_sys_file_size(part);
    if (got != expected_size) {
      unlink(part);
      snprintf(err_buf, (size_t)err_cap, "downloaded size %lld != expected %lld", (long long)got, (long long)expected_size);
      free(part);
      return -EIO;
    }
  }
  int32_t rr = pion_updater_sys_rename(part, dest_path);
  free(part);
  if (rr != 0) {
    set_err(err_buf, err_cap, "failed to move downloaded file into place");
    return rr;
  }
  return 0;
}

int64_t pion_updater_sys_mac_bundle_build(const char *app_path) {
  (void)app_path;
  return -1;
}

int32_t pion_updater_sys_mac_bundle_running_count(const char *app_path) {
  (void)app_path;
  return 0;
}

int32_t pion_updater_sys_mac_bundle_supports_non_app_names(const char *app_path) {
  (void)app_path;
  return 0;
}

#endif // !__APPLE__
#endif // !_WIN32
