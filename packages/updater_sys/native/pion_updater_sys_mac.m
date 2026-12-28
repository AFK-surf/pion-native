// macOS-specific OS primitives for `updater_sys`:
// - Single-syscall APFS `renameatx_np(..., RENAME_SWAP)` atomic bundle exchange
// - Same-volume check (`statfs` / `st_dev`)
// - Full `.app` bundle pre-swap verification (`Info.plist`, `CFBundleIdentifier`, `CFBundleVersion`,
//   `LSMinimumSystemVersion`, `CFBundleExecutable` + `X_OK`, `SecStaticCodeCheckValidity` strict/nested/all-arch)
// - Recursive `com.apple.quarantine` xattr cleanup
// - `SecTranslocate` original path resolution
// - Native `NSURLSession` resumable Range HTTPS download
// - LaunchServices launch of the app's one run (zero shell interpolation), and a bundle's record dropped (`lsregister -u`)
#ifdef __APPLE__

#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include "pion_updater_sys.h"

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/event.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <sys/wait.h>
#include <time.h>
#include <crt_externs.h>
#include <spawn.h>
#include <unistd.h>

static void mac_set_err(char *buf, int64_t cap, const char *msg) {
  if (!buf || cap <= 0) return;
  snprintf(buf, (size_t)cap, "%s", msg ? msg : "");
}

static void mac_fsync_parent(const char *path) {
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

char *pion_updater_sys_os_version(int64_t *out_len) {
  @autoreleasepool {
    NSOperatingSystemVersion v = NSProcessInfo.processInfo.operatingSystemVersion;
    NSString *s = [NSString stringWithFormat:@"%ld.%ld.%ld",
                   (long)v.majorVersion, (long)v.minorVersion, (long)v.patchVersion];
    const char *u = s.UTF8String;
    size_t n = strlen(u);
    char *out = (char *)malloc(n + 1);
    if (!out) {
      if (out_len) *out_len = 0;
      return NULL;
    }
    memcpy(out, u, n + 1);
    if (out_len) *out_len = (int64_t)n;
    return out;
  }
}

char *pion_updater_sys_pid_exe_path(int64_t pid, int64_t *out_len) {
  if (out_len) *out_len = 0;
  if (pid <= 0 || pid > (int64_t)INT32_MAX) return NULL;
  char buf[PROC_PIDPATHINFO_MAXSIZE];
  int n = proc_pidpath((int)pid, buf, sizeof buf);
  if (n <= 0) return NULL;
  char *out = (char *)malloc((size_t)n + 1);
  if (!out) return NULL;
  memcpy(out, buf, (size_t)n);
  out[n] = '\0';
  if (out_len) *out_len = (int64_t)n;
  return out;
}

static int mac_statfs_existing(const char *path, struct statfs *out) {
  if (!path || !*path) return -1;
  if (statfs(path, out) == 0) return 0;
  // Walk up to nearest existing parent directory
  size_t len = strlen(path);
  char *cur = (char *)malloc(len + 1);
  if (!cur) return -1;
  memcpy(cur, path, len + 1);
  while (1) {
    char *sl = strrchr(cur, '/');
    if (!sl) break;
    if (sl == cur) {
      cur[1] = '\0';
      int rc = statfs(cur, out);
      free(cur);
      return rc;
    }
    *sl = '\0';
    if (statfs(cur, out) == 0) {
      free(cur);
      return 0;
    }
  }
  free(cur);
  return -1;
}

int32_t pion_updater_sys_same_volume(const char *path_a, const char *path_b) {
  struct statfs a, b;
  if (mac_statfs_existing(path_a, &a) != 0 || mac_statfs_existing(path_b, &b) != 0) return 0;
  return (a.f_fsid.val[0] == b.f_fsid.val[0] && a.f_fsid.val[1] == b.f_fsid.val[1]) ? 1 : 0;
}

static int mac_is_app_bundle_dir(const char *path, struct stat *st) {
  size_t len = strlen(path);
  if (len < 4 || strncasecmp(path + len - 4, ".app", 4) != 0) return 0;
  if (lstat(path, st) != 0 || !S_ISDIR(st->st_mode)) return 0;
  char plist[PATH_MAX];
  int n = snprintf(plist, sizeof plist, "%s/Contents/Info.plist", path);
  if (n <= 0 || (size_t)n >= sizeof plist) return 0;
  struct stat pst;
  return lstat(plist, &pst) == 0 && S_ISREG(pst.st_mode);
}

// LaunchServices validates its cached AppRecord (including the executable inode and Launch Constraint
// on macOS 27.3+) by comparing the `.app` directory's mtime. Deterministic-timestamp archives (e.g.
// DOS epoch 1980-01-01) or same-second swaps leave that mtime unchanged, causing subsequent launches
// to fail with OS_REASON_CODESIGNING / Launch Constraint Violation. Advance the replaced `.app`
// directory's mtime strictly away from both the previous and current mtime, and re-register it
// with LaunchServices. Never touches non-`.app` paths (staged/backup `.bundle` copies stay unregistered).
static int32_t mac_refresh_app_bundle(const char *path, int has_prev, time_t prev_sec) {
  if (!path || !*path) return 0;
  // A trailing slash would make lstat follow a symlink at the bundle path.
  size_t len = strlen(path);
  while (len > 1 && path[len - 1] == '/') len--;
  char bundle[PATH_MAX];
  if (len >= sizeof bundle) return 0;
  memcpy(bundle, path, len);
  bundle[len] = '\0';
  path = bundle;
  struct stat cur;
  if (!mac_is_app_bundle_dir(path, &cur)) return 0;
  time_t cur_sec = cur.st_mtimespec.tv_sec;
  time_t now_sec = time(NULL);
  if (now_sec <= 0) now_sec = 1;
  time_t latest = has_prev && prev_sec > cur_sec ? prev_sec : cur_sec;
  int touched = 0;
  if (latest < INT64_MAX) {
    time_t want = now_sec > latest ? now_sec : latest + 1;
    struct timespec ts[2] = {{0, UTIME_OMIT}, {want, 0}};
    touched = (utimensat(AT_FDCWD, path, ts, AT_SYMLINK_NOFOLLOW) == 0);
  }
  int registered = 0;
  @autoreleasepool {
    static OSStatus (*ls_register_url)(CFURLRef, Boolean);
    static dispatch_once_t once;
    dispatch_once(&once, ^{
      void *cs = dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY | RTLD_LOCAL);
      if (cs) ls_register_url = dlsym(cs, "LSRegisterURL");
    });
    if (ls_register_url) {
      NSURL *url = [NSURL fileURLWithPath:@(path)];
      if (url && ls_register_url((__bridge CFURLRef)url, true) == noErr) registered = 1;
    }
  }
  return (touched || registered) ? 1 : 0;
}

int32_t pion_updater_sys_atomic_swap(const char *path_a, const char *path_b, char *err_buf, int64_t err_cap) {
  if (!path_a || !*path_a || !path_b || !*path_b) {
    mac_set_err(err_buf, err_cap, "empty path for atomic swap");
    return -EINVAL;
  }
  struct stat prev_a;
  int has_prev_a = (lstat(path_a, &prev_a) == 0 && S_ISDIR(prev_a.st_mode));
  if (renameatx_np(AT_FDCWD, path_a, AT_FDCWD, path_b, RENAME_SWAP) == 0) {
    mac_fsync_parent(path_a);
    mac_fsync_parent(path_b);
    (void)mac_refresh_app_bundle(path_a, has_prev_a, has_prev_a ? prev_a.st_mtimespec.tv_sec : 0);
    return 0;
  }
  int e = errno;
  mac_set_err(err_buf, err_cap, strerror(e));
  return -e;
}

int32_t pion_updater_sys_mac_refresh_bundle(const char *path) {
  return mac_refresh_app_bundle(path, 0, 0);
}

#define MAC_QUARANTINE "com.apple.quarantine"

// 0: `path` itself has no quarantine mark; else why it has one, or why that cannot be told (-errno). A volume that
// keeps no attributes keeps no mark.
static int32_t mac_quarantine_mark(const char *path) {
  if (getxattr(path, MAC_QUARANTINE, NULL, 0, 0, XATTR_NOFOLLOW) >= 0) return -EEXIST;
  return errno == ENOATTR || errno == ENOTSUP ? 0 : -errno;
}

// Why a mark is still there: what taking it off was refused with, else what looking at it says.
static int32_t mac_quarantine_left(int32_t left, int32_t rc) {
  return left == 0 ? 0 : rc != 0 && rc != -ENOATTR ? rc : left;
}

// Takes the mark off `path` itself and looks that it is gone. The attributes of a file its owner may not write cannot
// be changed, nor those of one its owner may not read be looked at: its mode is opened for that long and put back. Cut
// off between the two, the file keeps its owner's read and write added: neither its signature nor its running asks for
// less.
static int32_t mac_quarantine_clear(const char *path, const struct stat *st) {
  int32_t seen = mac_quarantine_mark(path);
  if (seen == 0) return 0;
  int32_t rc = removexattr(path, MAC_QUARANTINE, XATTR_NOFOLLOW) == 0 ? 0 : -errno;
  if ((rc == -EACCES || seen == -EACCES) && !S_ISLNK(st->st_mode) && chmod(path, (st->st_mode & 07777) | S_IRUSR | S_IWUSR) == 0) {
    rc = removexattr(path, MAC_QUARANTINE, XATTR_NOFOLLOW) == 0 ? 0 : -errno;
    int32_t left = mac_quarantine_mark(path);
    if (chmod(path, st->st_mode & 07777) != 0) return -errno;
    return mac_quarantine_left(left, rc);
  }
  return mac_quarantine_left(mac_quarantine_mark(path), rc);
}

// The first failure under `path`, the rest cleared all the same.
static int32_t strip_quarantine_tree(const char *path) {
  struct stat st;
  if (lstat(path, &st) != 0) return -errno;
  int32_t rc = mac_quarantine_clear(path, &st);
  if (!S_ISDIR(st.st_mode)) return rc;
  DIR *d = opendir(path);
  if (!d) return rc != 0 ? rc : -errno;
  for (;;) {
    errno = 0;
    struct dirent *ent = readdir(d);
    if (!ent) {
      if (errno != 0 && rc == 0) rc = -errno;
      break;
    }
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
    size_t plen = strlen(path), nlen = strlen(ent->d_name);
    char *child = (char *)malloc(plen + nlen + 2);
    if (!child) {
      if (rc == 0) rc = -ENOMEM;
      continue;
    }
    memcpy(child, path, plen);
    child[plen] = '/';
    memcpy(child + plen + 1, ent->d_name, nlen + 1);
    int32_t of_child = strip_quarantine_tree(child);
    if (rc == 0) rc = of_child;
    free(child);
  }
  closedir(d);
  return rc;
}

int32_t pion_updater_sys_strip_quarantine(const char *path) {
  if (!path || !*path) return -EINVAL;
  return strip_quarantine_tree(path);
}

char *pion_updater_sys_resolve_translocated(const char *bundle_path, int64_t *out_len) {
  if (out_len) *out_len = 0;
  if (!bundle_path || !*bundle_path) return NULL;
  @autoreleasepool {
    static Boolean (*is_translocated)(CFURLRef, bool *, CFErrorRef *);
    static CFURLRef (*original_of)(CFURLRef, CFErrorRef *);
    static dispatch_once_t once;
    dispatch_once(&once, ^{
      void *sec = dlopen("/System/Library/Frameworks/Security.framework/Security", RTLD_LAZY);
      if (!sec) return;
      is_translocated = dlsym(sec, "SecTranslocateIsTranslocatedURL");
      original_of = dlsym(sec, "SecTranslocateCreateOriginalPathForURL");
    });
    NSURL *u = [NSURL fileURLWithPath:@(bundle_path)];
    NSURL *resolved = u;
    bool moved = false;
    if (is_translocated && original_of && is_translocated((__bridge CFURLRef)u, &moved, NULL) && moved) {
      CFURLRef orig = original_of((__bridge CFURLRef)u, NULL);
      if (orig) resolved = (NSURL *)CFBridgingRelease(orig);
    }
    NSString *pathStr = resolved.path.stringByResolvingSymlinksInPath.stringByStandardizingPath;
    char canon[PATH_MAX];
    const char *p = (pathStr.length && realpath(pathStr.fileSystemRepresentation, canon)) ? canon : pathStr.UTF8String;
    size_t n = strlen(p);
    while (n > 1 && p[n - 1] == '/') n--;
    char *out = (char *)malloc(n + 1);
    if (!out) return NULL;
    memcpy(out, p, n);
    out[n] = '\0';
    if (out_len) *out_len = (int64_t)n;
    return out;
  }
}

static int parse_ver_tuple(const char *s, long out[4]) {
  out[0] = out[1] = out[2] = out[3] = 0;
  if (!s || !*s) return -1;
  int idx = 0;
  const char *p = s;
  while (*p && idx < 4) {
    if (*p < '0' || *p > '9') return -1;
    long v = 0;
    while (*p >= '0' && *p <= '9') {
      v = v * 10 + (*p - '0');
      if (v > 1000000L) return -1;
      p++;
    }
    out[idx++] = v;
    if (*p == '.') {
      p++;
      if (!*p) return -1;
    } else if (*p != '\0') {
      return -1;
    }
  }
  return idx > 0 ? 0 : -1;
}

int32_t pion_updater_sys_mac_verify_bundle(
    const char *staged_app,
    const char *target_app,
    int64_t expected_build,
    int64_t prev_build,
    int32_t require_signed,
    char *err_buf,
    int64_t err_cap) {
  if (!staged_app || !*staged_app) {
    mac_set_err(err_buf, err_cap, "staged_app path is empty");
    return -EINVAL;
  }
  @autoreleasepool {
    NSString *stagedPath = @(staged_app);
    NSString *plistPath = [stagedPath stringByAppendingPathComponent:@"Contents/Info.plist"];
    NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:plistPath];
    if (![info isKindOfClass:NSDictionary.class]) {
      mac_set_err(err_buf, err_cap, "staged bundle missing or unreadable Contents/Info.plist");
      return -ENOENT;
    }

    NSString *bundleId = info[@"CFBundleIdentifier"];
    if (![bundleId isKindOfClass:NSString.class] || bundleId.length == 0) {
      mac_set_err(err_buf, err_cap, "staged bundle missing CFBundleIdentifier");
      return -EINVAL;
    }

    if (target_app && *target_app && pion_updater_sys_is_dir(target_app)) {
      NSString *targetPlist = [@(target_app) stringByAppendingPathComponent:@"Contents/Info.plist"];
      NSDictionary *tinfo = [NSDictionary dictionaryWithContentsOfFile:targetPlist];
      NSString *tid = [tinfo isKindOfClass:NSDictionary.class] ? tinfo[@"CFBundleIdentifier"] : nil;
      if ([tid isKindOfClass:NSString.class] && tid.length > 0 && ![tid isEqualToString:bundleId]) {
        snprintf(err_buf, (size_t)err_cap, "bundle id mismatch: staged=%s target=%s",
                 bundleId.UTF8String, tid.UTF8String);
        return -EINVAL;
      }
    }

    NSString *verStr = info[@"CFBundleVersion"];
    if (![verStr isKindOfClass:NSString.class] || verStr.length == 0) {
      mac_set_err(err_buf, err_cap, "staged bundle missing CFBundleVersion");
      return -EINVAL;
    }
    char *endptr = NULL;
    long long verNum = strtoll(verStr.UTF8String, &endptr, 10);
    if (!endptr || *endptr != '\0' || verNum <= 0) {
      snprintf(err_buf, (size_t)err_cap, "invalid CFBundleVersion: %s", verStr.UTF8String);
      return -EINVAL;
    }
    if (expected_build > 0 && (int64_t)verNum != expected_build) {
      snprintf(err_buf, (size_t)err_cap, "CFBundleVersion %lld != expected %lld",
               verNum, (long long)expected_build);
      return -EINVAL;
    }
    if (prev_build > 0 && (int64_t)verNum <= prev_build) {
      snprintf(err_buf, (size_t)err_cap, "CFBundleVersion %lld is not newer than %lld",
               verNum, (long long)prev_build);
      return -EINVAL;
    }

    // Check LSMinimumSystemVersion <= current macOS version
    NSString *minSys = info[@"LSMinimumSystemVersion"];
    if ([minSys isKindOfClass:NSString.class] && minSys.length > 0) {
      long reqV[4], curV[4];
      if (parse_ver_tuple(minSys.UTF8String, reqV) != 0) {
        snprintf(err_buf, (size_t)err_cap, "malformed LSMinimumSystemVersion: %s", minSys.UTF8String);
        return -EINVAL;
      }
      NSOperatingSystemVersion cur = NSProcessInfo.processInfo.operatingSystemVersion;
      curV[0] = (long)cur.majorVersion;
      curV[1] = (long)cur.minorVersion;
      curV[2] = (long)cur.patchVersion;
      curV[3] = 0;
      for (int i = 0; i < 4; i++) {
        if (curV[i] < reqV[i]) {
          snprintf(err_buf, (size_t)err_cap,
                   "macOS %ld.%ld.%ld is older than LSMinimumSystemVersion %s",
                   curV[0], curV[1], curV[2], minSys.UTF8String);
          return -ENOTSUP;
        }
        if (curV[i] > reqV[i]) break;
      }
    }

    // Check CFBundleExecutable exists and is executable (+x)
    NSString *exeName = info[@"CFBundleExecutable"];
    if (![exeName isKindOfClass:NSString.class] || exeName.length == 0 ||
        [exeName containsString:@"/"] || [exeName isEqualToString:@".."]) {
      mac_set_err(err_buf, err_cap, "staged bundle missing or invalid CFBundleExecutable");
      return -EINVAL;
    }
    NSString *exePath = [[stagedPath stringByAppendingPathComponent:@"Contents/MacOS"]
                         stringByAppendingPathComponent:exeName];
    if (!pion_updater_sys_is_exec(exePath.UTF8String)) {
      snprintf(err_buf, (size_t)err_cap, "CFBundleExecutable missing or not executable: %s", exePath.UTF8String);
      return -ENOENT;
    }

    // Code signature verification (strict + nested + all architectures, matching target DR if present)
    if (require_signed) {
      NSURL *stagedURL = [NSURL fileURLWithPath:stagedPath];
      SecStaticCodeRef stagedCode = NULL;
      OSStatus st = SecStaticCodeCreateWithPath((__bridge CFURLRef)stagedURL, kSecCSDefaultFlags, &stagedCode);
      if (st != errSecSuccess || !stagedCode) {
        snprintf(err_buf, (size_t)err_cap, "SecStaticCodeCreateWithPath failed (%d)", (int)st);
        return -EACCES;
      }
      SecRequirementRef req = NULL;
      if (target_app && *target_app && pion_updater_sys_is_dir(target_app)) {
        NSURL *targetURL = [NSURL fileURLWithPath:@(target_app)];
        SecStaticCodeRef targetCode = NULL;
        OSStatus tst = SecStaticCodeCreateWithPath((__bridge CFURLRef)targetURL, kSecCSDefaultFlags, &targetCode);
        if (tst == errSecSuccess && targetCode) {
          tst = SecCodeCopyDesignatedRequirement(targetCode, kSecCSDefaultFlags, &req);
          CFRelease(targetCode);
        }
        if (tst != errSecSuccess || !req) {
          CFRelease(stagedCode);
          snprintf(err_buf, (size_t)err_cap, "could not read target designated requirement (%d)", (int)tst);
          return -EACCES;
        }
      }
      st = SecStaticCodeCheckValidity(
          stagedCode,
          kSecCSCheckAllArchitectures | kSecCSCheckNestedCode | kSecCSStrictValidate,
          req);
      if (req) CFRelease(req);
      CFRelease(stagedCode);
      if (st != errSecSuccess) {
        snprintf(err_buf, (size_t)err_cap, "SecStaticCodeCheckValidity failed (%d)", (int)st);
        return -EACCES;
      }
    }

    return 0;
  }
}

// macOS gives its processes no higher ids.
#define MAC_PID_MOST 99999

// The first process that starts from a bundle while LaunchServices is asked to open it, and how it ends. Nothing else
// tells a process the system did not let run (Gatekeeper, code signing: the kernel ends it with SIGKILL) from one that
// crashed as it started: LaunchServices answers "no error, no process" to both.
typedef struct {
  char bundle[PATH_MAX];  // resolved, with no slash at its end
  size_t bundle_len;
  uint8_t *known;  // by pid: there before the app was asked for, or already looked at to the end
  int kq;
  pid_t pid;    // the process seen, 0 for none
  int64_t end;  // its wait status, -1 for none seen to end
  _Atomic int64_t until;  // when to stop looking (pion_updater_sys_mono_ms)
  pthread_t thread;
  int running;
} MacOpenWatch;

static int mac_list_pids(pid_t **out) {
  int want = proc_listallpids(NULL, 0);
  if (want <= 0) return 0;
  want += 256;
  pid_t *pids = (pid_t *)malloc((size_t)want * sizeof(pid_t));
  if (!pids) return 0;
  int n = proc_listallpids(pids, want * (int)sizeof(pid_t));
  if (n <= 0) {
    free(pids);
    return 0;
  }
  *out = pids;
  return n;
}

static void mac_open_watch_look(MacOpenWatch *w) {
  pid_t *pids = NULL;
  int n = mac_list_pids(&pids);
  for (int i = 0; i < n && !w->pid; i++) {
    pid_t p = pids[i];
    if (p <= 0 || p > MAC_PID_MOST || w->known[p]) continue;
    // launchd's own program is in it first and becomes the app's: one not the app's yet is looked at again
    char path[PROC_PIDPATHINFO_MAXSIZE];
    if (proc_pidpath(p, path, sizeof path) <= (int)w->bundle_len) continue;
    if (strncmp(path, w->bundle, w->bundle_len) != 0 || path[w->bundle_len] != '/') continue;
    w->known[p] = 1;
    struct kevent e;
    EV_SET(&e, p, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT | NOTE_EXITSTATUS, 0, NULL);
    if (kevent(w->kq, &e, 1, NULL, 0, NULL) == 0) w->pid = p;
  }
  free(pids);
}

static void *mac_open_watch_run(void *arg) {
  MacOpenWatch *w = (MacOpenWatch *)arg;
  while (pion_updater_sys_mono_ms() < atomic_load(&w->until)) {
    if (!w->pid) {
      mac_open_watch_look(w);
      // A program that fails at once lives a few milliseconds. (A wait in `kevent` for that long, with nothing to wait
      // for yet, was seen to last 4 to 6 ms and at times over 100.)
      if (!w->pid) usleep(200);
      continue;
    }
    struct timespec wait = {0, 20 * 1000 * 1000};
    struct kevent e;
    if (kevent(w->kq, NULL, 0, &e, 1, &wait) == 1) {
      w->end = (int64_t)e.data;
      break;
    }
  }
  return NULL;
}

static void mac_open_watch_start(MacOpenWatch *w, const char *app_path, int64_t most_ms) {
  memset(w, 0, sizeof *w);
  w->kq = -1;
  w->end = -1;
  if (!realpath(app_path, w->bundle)) return;
  w->bundle_len = strlen(w->bundle);
  while (w->bundle_len > 1 && w->bundle[w->bundle_len - 1] == '/') w->bundle[--w->bundle_len] = '\0';
  w->known = (uint8_t *)calloc(MAC_PID_MOST + 1, 1);
  w->kq = kqueue();
  if (!w->known || w->kq < 0) return;
  pid_t *pids = NULL;
  int n = mac_list_pids(&pids);
  for (int i = 0; i < n; i++) {
    if (pids[i] > 0 && pids[i] <= MAC_PID_MOST) w->known[pids[i]] = 1;
  }
  free(pids);
  atomic_store(&w->until, pion_updater_sys_mono_ms() + most_ms);
  // (at a lower class the system puts its short sleeps off together with others')
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0);
  w->running = pthread_create(&w->thread, &attr, mac_open_watch_run, w) == 0;
  pthread_attr_destroy(&attr);
}

// Looks for `more_ms` yet (the process that ended may be told of after LaunchServices' answer), then stops.
static void mac_open_watch_stop(MacOpenWatch *w, int64_t more_ms) {
  if (w->running) {
    atomic_store(&w->until, pion_updater_sys_mono_ms() + more_ms);
    pthread_join(w->thread, NULL);
    w->running = 0;
  }
  if (w->kq >= 0) close(w->kq);
  w->kq = -1;
  free(w->known);
  w->known = NULL;
}

// Every error's domain and code, the outermost first: the same words in every language, and no path in them.
static NSString *mac_error_chain(NSError *error) {
  NSMutableArray<NSString *> *said = [NSMutableArray array];
  for (NSError *e = error; e && said.count < 5; e = e.userInfo[NSUnderlyingErrorKey]) {
    [said addObject:[NSString stringWithFormat:@"%@ %ld", e.domain, (long)e.code]];
  }
  return said.count ? [said componentsJoinedByString:@"; "] : @"no error, no process";
}

// Keep AppKit loaded after the first LaunchServices operation. Other entry points only need Foundation and Security.
static Class mac_appkit_class(const char *name) {
  static dispatch_once_t once;
  static void *appkit;
  dispatch_once(&once, ^{
    appkit = dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", RTLD_LAZY | RTLD_LOCAL);
  });
  return appkit ? objc_lookUpClass(name) : Nil;
}

// How long LaunchServices is given to drop its record of a process that ended (6 to 16 ms on a quiet Mac, about 1 s seen
// on a busy one).
#define MAC_ENDED_RECORD_MS 2000

// Waits while LaunchServices still lists a process of the app that has ended. Asked for the app meanwhile, it sends the
// request to that process: the open fails (procNotFound, -600), though nothing is wrong with the app. A process that
// runs is not waited for.
static void mac_wait_ended_dropped(NSURL *url, int64_t until) {
  NSMutableArray<NSNumber *> *pids = [NSMutableArray array];
  @autoreleasepool {
    NSDictionary *info = [NSDictionary dictionaryWithContentsOfURL:[url URLByAppendingPathComponent:@"Contents/Info.plist"]];
    NSString *bid = info[@"CFBundleIdentifier"];
    if (![bid isKindOfClass:NSString.class] || bid.length == 0) return;
    for (NSRunningApplication *app in [mac_appkit_class("NSRunningApplication") runningApplicationsWithBundleIdentifier:bid]) {
      if (app.processIdentifier > 0) [pids addObject:@(app.processIdentifier)];
    }
  }
  for (NSNumber *n in pids) {
    pid_t p = n.intValue;
    // Every look leaves objects behind, some hundred of them in two seconds: let go look by look.
    for (BOOL listed = YES; listed && !pion_updater_sys_pid_alive(p) && pion_updater_sys_mono_ms() < until;) {
      @autoreleasepool {
        listed = [mac_appkit_class("NSRunningApplication") runningApplicationWithProcessIdentifier:p] != nil;
      }
      if (listed) usleep(5 * 1000);
    }
  }
}

// One ask of LaunchServices: as `pion_updater_sys_mac_open_app` answers.
static int64_t mac_open_once(
    NSURL *url, NSWorkspaceOpenConfiguration *cfg, const char *app_path, int64_t wait_ms,
    int64_t *out_end, char *err_buf, int64_t err_cap) {
  *out_end = -1;
  MacOpenWatch watch;
  mac_open_watch_start(&watch, app_path, wait_ms + 1000);
  dispatch_semaphore_t sem = dispatch_semaphore_create(0);
  __block int64_t pid = -EIO;
  __block NSString *why = nil;
  NSWorkspace *workspace = [mac_appkit_class("NSWorkspace") sharedWorkspace];
  [workspace openApplicationAtURL:url
                                      configuration:cfg
                                  completionHandler:^(NSRunningApplication *app, NSError *error) {
    if (error || !app || app.processIdentifier <= 0) {
      why = mac_error_chain(error);
    } else {
      pid = (int64_t)app.processIdentifier;
    }
    dispatch_semaphore_signal(sem);
  }];
  if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, wait_ms * NSEC_PER_MSEC)) != 0) {
    // LaunchServices accepted the launch request, but the app has not checked in yet
    // (e.g. Gatekeeper scan or pre-check-in work). Return 0 (launch pending) so the caller
    // continues waiting for the health receipt by nonce and terminates the bundle if needed.
    mac_open_watch_stop(&watch, 0);
    if (watch.end < 0) return 0;
    // (it ran and ended already: a busy LaunchServices tells of that late)
    *out_end = watch.end;
    mac_set_err(err_buf, err_cap, "no answer, process ended");
    return -EIO;
  }
  mac_open_watch_stop(&watch, pid > 0 ? 0 : 200);
  if (pid > 0) return pid;
  // (no answer from LaunchServices for it, yet it runs: it is the app's one run)
  if (watch.pid > 0 && watch.end < 0 && pion_updater_sys_mac_pid_image_in_bundle(watch.pid, app_path)) return watch.pid;
  *out_end = watch.end;
  mac_set_err(err_buf, err_cap, why.UTF8String);
  return -EIO;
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
  int64_t end = -1;
  if (!out_end) out_end = &end;
  *out_end = -1;
  if (!app_path || !*app_path) {
    mac_set_err(err_buf, err_cap, "empty app path");
    return -EINVAL;
  }
  const char *prefix = pion_updater_sys_env_prefix_or_default(env_prefix);
  if (!prefix) {
    mac_set_err(err_buf, err_cap, "invalid env prefix");
    return -EINVAL;
  }
  @autoreleasepool {
    NSURL *appURL = [NSURL fileURLWithPath:@(app_path)];
    NSWorkspaceOpenConfiguration *cfg = [mac_appkit_class("NSWorkspaceOpenConfiguration") configuration];
    if (!cfg) {
      mac_set_err(err_buf, err_cap, "AppKit unavailable");
      return -EIO;
    }
    // LaunchServices' one run of the bundle is the only thing on the Mac that keeps the app single: an instance
    // already running in `app_path` (opened by the person between the swap and this call) is activated and its PID
    // answered, never a second one started beside it (two Dock and menu bar icons). That instance has none of the
    // trial's environment: its health is told through the bundle-bound receipt (`commit-health`), not the nonce.
    cfg.createsNewApplicationInstance = NO;
    cfg.activates = YES;
    // The caller asks again or puts the build before back: a failed ask is its to handle, not a dialog to the person
    // ("The application is not open anymore") over an app that opens a moment later.
    cfg.promptsUserIfNeeded = NO;
    NSMutableDictionary<NSString *, NSString *> *env =
        [NSProcessInfo.processInfo.environment mutableCopy];
    if (!env) env = [NSMutableDictionary dictionary];
    NSString *nonceKey = [@(prefix) stringByAppendingString:@"_NONCE"];
    if (nonce && *nonce) {
      env[nonceKey] = @(nonce);
    } else {
      [env removeObjectForKey:nonceKey];
    }
    if (build > 0) {
      env[[@(prefix) stringByAppendingString:@"_BUILD"]] = [NSString stringWithFormat:@"%lld", (long long)build];
    }
    if (state_dir && *state_dir) {
      env[[@(prefix) stringByAppendingString:@"_STATE_DIR"]] = @(state_dir);
    }
    cfg.environment = env;

    // One limit for all of it: what the wait and the first ask took is not there for the next. An ask left with no time
    // is still made, and told as pending.
    int64_t wait_ms = timeout_ms > 0 ? timeout_ms : 8000;
    int64_t began = pion_updater_sys_mono_ms();
    int64_t (^left)(void) = ^{
      return MAX((int64_t)1, wait_ms - (pion_updater_sys_mono_ms() - began));
    };
    // (before this ask alone: one that starts a new instance is sent to no process)
    mac_wait_ended_dropped(appURL, began + MIN(MAC_ENDED_RECORD_MS, wait_ms / 2));
    int64_t pid = mac_open_once(appURL, cfg, app_path, left(), out_end, err_buf, err_cap);
    // The instance activated is another copy of the app (same bundle identifier, another path) or a quitting process of
    // the build replaced (its executable image moved to backup during swap): this one is not running from `app_path`,
    // so starting it is no second run of it.
    if (pid > 0 && !pion_updater_sys_mac_pid_image_in_bundle(pid, app_path)) {
      cfg.createsNewApplicationInstance = YES;
      pid = mac_open_once(appURL, cfg, app_path, left(), out_end, err_buf, err_cap);
    }
    return pid;
  }
}

int32_t pion_updater_sys_mac_ls_unregister(const char *path) {
  if (!path || !*path) return 0;
  static const char *tool =
      "/System/Library/Frameworks/CoreServices.framework/Versions/A/Frameworks/LaunchServices.framework/"
      "Versions/A/Support/lsregister";
  if (access(tool, X_OK) != 0) return 0;
  char *const argv[] = {(char *)tool, "-u", (char *)path, NULL};
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
  pid_t child = 0;
  int rc = posix_spawn(&child, tool, &actions, NULL, argv, *_NSGetEnviron());
  posix_spawn_file_actions_destroy(&actions);
  if (rc != 0) return 0;
  int st = 0;
  int64_t deadline = pion_updater_sys_mono_ms() + 2000;
  for (;;) {
    pid_t wr = waitpid(child, &st, WNOHANG);
    if (wr == child) return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 1 : 0;
    if (wr < 0) {
      if (errno == EINTR) continue;
      return 0;
    }
    if (pion_updater_sys_mono_ms() >= deadline) {
      kill(child, SIGKILL);
      while (waitpid(child, &st, 0) < 0 && errno == EINTR) {}
      return 0;
    }
    usleep(10 * 1000);
  }
}

int32_t pion_updater_sys_mac_terminate_bundle(const char *app_path, int64_t grace_ms) {
  if (!app_path || !*app_path) return 0;
  @autoreleasepool {
    int32_t killed = 0;
    int32_t failed = 0;
    pid_t self_pid = getpid();
    char resolved[PATH_MAX];
    const char *base = realpath(app_path, resolved) ? resolved : app_path;
    size_t blen = strlen(base);
    while (blen > 1 && base[blen - 1] == '/') blen--;

    // 1. Terminate any process (including pre-check-in / non-AppKit processes) whose executable
    // resides inside `<app_path>/`. Note: proc_listallpids(NULL, 0) returns PID count (not bytes).
    int npids = proc_listallpids(NULL, 0);
    if (npids <= 0) {
      failed = 1;
    } else {
      int cap = npids + 128;
      pid_t *pids = NULL;
      int count = -1;
      int complete = 0;
      for (int attempt = 0; attempt < 4; attempt++) {
        pid_t *next = (pid_t *)realloc(pids, (size_t)cap * sizeof(pid_t));
        if (!next) { free(pids); pids = NULL; count = -1; break; }
        pids = next;
        count = proc_listallpids(pids, cap * (int)sizeof(pid_t));
        if (count <= 0) break;
        if (count < cap) { complete = 1; break; }
        cap *= 2;
      }
      if (!pids || count <= 0 || !complete) {
        failed = 1;
      } else {
        for (int i = 0; i < count; i++) {
          pid_t p = pids[i];
          if (p <= 1 || p == self_pid) continue;
          char pbuf[PROC_PIDPATHINFO_MAXSIZE];
          int rlen = proc_pidpath(p, pbuf, sizeof pbuf);
          if (rlen > (int)blen && strncmp(pbuf, base, blen) == 0 && pbuf[blen] == '/') {
            if (pion_updater_sys_terminate_pid((int64_t)p, grace_ms) == 1) killed++;
            else failed = 1;
          }
        }
      }
      free(pids);
    }

    // 2. Also terminate any checked-in NSRunningApplication matching this bundle's CFBundleIdentifier & bundleURL.
    NSString *plistPath = [@(base) stringByAppendingPathComponent:@"Contents/Info.plist"];
    NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:plistPath];
    NSString *bid = [info isKindOfClass:NSDictionary.class] ? info[@"CFBundleIdentifier"] : nil;
    if ([bid isKindOfClass:NSString.class] && bid.length > 0) {
      NSString *targetStd = [@(base) stringByStandardizingPath];
      for (NSRunningApplication *app in [mac_appkit_class("NSRunningApplication") runningApplicationsWithBundleIdentifier:bid]) {
        pid_t p = app.processIdentifier;
        if (p <= 1 || p == self_pid) continue;
        NSString *bpath = app.bundleURL.path.stringByStandardizingPath;
        if (!bpath || [bpath isEqualToString:targetStd]) {
          if (pion_updater_sys_terminate_pid((int64_t)p, grace_ms) == 1) killed++;
          else failed = 1;
        }
      }
    }
    return failed ? -1 : killed;
  }
}

int32_t pion_updater_sys_mac_pid_image_in_bundle(int64_t pid, const char *app_path) {
  if (pid <= 1 || !app_path || !*app_path || !pion_updater_sys_pid_alive(pid)) return 0;
  char resolved[PATH_MAX];
  if (!realpath(app_path, resolved)) return 0;
  size_t blen = strlen(resolved);
  while (blen > 1 && resolved[blen - 1] == '/') blen--;
  char pbuf[PROC_PIDPATHINFO_MAXSIZE];
  int rlen = proc_pidpath((pid_t)pid, pbuf, sizeof pbuf);
  if (rlen > (int)blen && strncmp(pbuf, resolved, blen) == 0 && pbuf[blen] == '/') return 1;
  // When macOS App Translocation runs a quarantined bundle from `/AppTranslocation/<uuid>/d/<App>.app/...`,
  // resolve the translocated bundle prefix back to its on-disk path so we still recognize its own image.
  const char *contents = rlen > 0 ? strstr(pbuf, "/Contents/") : NULL;
  if (contents && strstr(pbuf, "/AppTranslocation/")) {
    size_t bprefix = (size_t)(contents - pbuf);
    if (bprefix > 0 && bprefix < PATH_MAX) {
      char tbundle[PATH_MAX];
      memcpy(tbundle, pbuf, bprefix);
      tbundle[bprefix] = '\0';
      int64_t orig_len = 0;
      char *orig = pion_updater_sys_resolve_translocated(tbundle, &orig_len);
      if (orig) {
        char orig_resolved[PATH_MAX];
        const char *ob = realpath(orig, orig_resolved) ? orig_resolved : orig;
        size_t olen = strlen(ob);
        while (olen > 1 && ob[olen - 1] == '/') olen--;
        int32_t match = (olen == blen && strncmp(ob, resolved, blen) == 0) ? 1 : 0;
        free(orig);
        return match;
      }
    }
  }
  return 0;
}

// Whether the program at `path` carries the words `caps:non-app-bundles`, which a helper that reads bundles whatever
// their suffix prints in `--version`. Read from the file, never run: the first run of a program macOS has not seen can
// take longer than any limit fit for an update, and a helper that hangs would be taken for an old one.
static int32_t mac_helper_lists_non_app_bundles(const char *path) {
  // One letter short here, so that a program is not taken for such a helper only for having this function in it.
  static const char head[] = "caps:non-app-bundle";
  const size_t hlen = sizeof(head) - 1;
  struct stat st;
  int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) return 0;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || !(st.st_mode & 0111)) {
    close(fd);
    return 0;
  }
  int32_t found = 0;
  char buf[64 * 1024];
  size_t kept = 0;
  for (;;) {
    ssize_t n = read(fd, buf + kept, sizeof(buf) - kept);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    size_t len = kept + (size_t)n;
    const char *p = buf;
    while ((p = memmem(p, len - (size_t)(p - buf), head, hlen)) != NULL) {
      if ((size_t)(p - buf) + hlen < len && p[hlen] == 's') {
        found = 1;
        break;
      }
      p++;
    }
    if (found) break;
    kept = len < hlen ? len : hlen;
    memmove(buf, buf + len - kept, kept);
  }
  close(fd);
  return found;
}

int32_t pion_updater_sys_mac_bundle_supports_non_app_names(const char *app_path) {
  if (!app_path || !*app_path) return 0;
  @autoreleasepool {
    char root_real[PATH_MAX];
    if (!realpath(app_path, root_real)) return 0;
    size_t rlen = strlen(root_real);
    while (rlen > 1 && root_real[rlen - 1] == '/') rlen--;
    NSString *base = @(root_real);
    NSString *plistPath = [base stringByAppendingPathComponent:@"Contents/Info.plist"];
    NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:plistPath];
    NSString *rel = ([info isKindOfClass:NSDictionary.class] && [info[@"InvarUpdaterHelper"] isKindOfClass:NSString.class])
                        ? info[@"InvarUpdaterHelper"]
                        : nil;
    if (!rel.length) rel = @"Contents/Helpers/mbui-updater";
    if ([rel hasPrefix:@"/"]) return 0;
    for (NSString *comp in [rel pathComponents]) {
      if ([comp isEqualToString:@".."]) return 0;
    }
    NSString *helperPath = [base stringByAppendingPathComponent:rel];
    char helper_real[PATH_MAX];
    if (!realpath(helperPath.fileSystemRepresentation, helper_real)) return 0;
    if (strlen(helper_real) <= rlen || strncmp(helper_real, root_real, rlen) != 0 || helper_real[rlen] != '/')
      return 0;
    return mac_helper_lists_non_app_bundles(helperPath.fileSystemRepresentation);
  }
}

int32_t pion_updater_sys_mac_pid_in_bundle(int64_t pid, const char *app_path) {
  if (pid <= 1 || !app_path || !*app_path) return 0;
  if (!pion_updater_sys_pid_alive(pid)) return 0;
  @autoreleasepool {
    char resolved[PATH_MAX];
    const char *base = realpath(app_path, resolved) ? resolved : app_path;
    size_t blen = strlen(base);
    while (blen > 1 && base[blen - 1] == '/') blen--;
    char pbuf[PROC_PIDPATHINFO_MAXSIZE];
    int rlen = proc_pidpath((pid_t)pid, pbuf, sizeof pbuf);
    if (rlen > (int)blen && strncmp(pbuf, base, blen) == 0 && pbuf[blen] == '/') {
      return 1;
    }
    NSRunningApplication *app = [mac_appkit_class("NSRunningApplication") runningApplicationWithProcessIdentifier:(pid_t)pid];
    if (app && app.bundleURL.path.length > 0) {
      NSString *targetStd = [@(base) stringByStandardizingPath];
      NSString *bpath = app.bundleURL.path.stringByStandardizingPath;
      if ([bpath isEqualToString:targetStd]) return 1;
    }
    return 0;
  }
}

int32_t pion_updater_sys_mac_bundle_running_count(const char *app_path) {
  if (!app_path || !*app_path) return 0;
  char resolved[PATH_MAX];
  const char *base = realpath(app_path, resolved) ? resolved : app_path;
  size_t blen = strlen(base);
  while (blen > 1 && base[blen - 1] == '/') blen--;
  pid_t self_pid = getpid();

  int npids = proc_listallpids(NULL, 0);
  if (npids <= 0) return -1;
  int cap = npids + 128;
  pid_t *pids = NULL;
  int count = -1;
  int complete = 0;
  for (int attempt = 0; attempt < 4; attempt++) {
    pid_t *next = (pid_t *)realloc(pids, (size_t)cap * sizeof(pid_t));
    if (!next) {
      free(pids);
      return -1;
    }
    pids = next;
    count = proc_listallpids(pids, (int)((size_t)cap * sizeof(pid_t)));
    if (count <= 0) break;
    if (count < cap) {
      complete = 1;
      break;
    }
    cap = count + 256;
  }
  if (!complete || count <= 0) {
    free(pids);
    return -1;
  }
  int32_t running = 0;
  for (int i = 0; i < count; i++) {
    pid_t p = pids[i];
    if (p <= 0 || p == self_pid) continue;
    char pbuf[PROC_PIDPATHINFO_MAXSIZE];
    int rlen = proc_pidpath(p, pbuf, sizeof pbuf);
    if (rlen > (int)blen && strncmp(pbuf, base, blen) == 0 && pbuf[blen] == '/') {
      if (pion_updater_sys_pid_alive((int64_t)p)) running++;
    }
  }
  free(pids);
  return running;
}

// ---- Native NSURLSession resumable Range download ----

@interface PionUpdaterSysFetchDelegate : NSObject <NSURLSessionDataDelegate>
@property(nonatomic, strong) NSFileHandle *outHandle;
@property(nonatomic) int64_t doneBytes;
@property(nonatomic) NSInteger statusCode;
@property(nonatomic, strong) NSError *netError;
@property(nonatomic, strong) dispatch_semaphore_t doneSem;
@end

@implementation PionUpdaterSysFetchDelegate
- (void)URLSession:(NSURLSession *)session
              task:(NSURLSessionTask *)task
willPerformHTTPRedirection:(NSHTTPURLResponse *)response
        newRequest:(NSURLRequest *)request
 completionHandler:(void (^)(NSURLRequest *))completionHandler {
  (void)session;
  (void)response;
  BOOL requireHTTPS = [task.originalRequest.URL.scheme.lowercaseString isEqualToString:@"https"];
  completionHandler(requireHTTPS && ![request.URL.scheme.lowercaseString isEqualToString:@"https"]
                        ? nil : request);
}

- (void)URLSession:(NSURLSession *)session
          dataTask:(NSURLSessionDataTask *)task
didReceiveResponse:(NSURLResponse *)response
 completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
  (void)session;
  (void)task;
  self.statusCode = [(NSHTTPURLResponse *)response statusCode];
  if (self.statusCode == 200) {
    [self.outHandle truncateFileAtOffset:0];
    self.doneBytes = 0;
  }
  completionHandler((self.statusCode == 200 || self.statusCode == 206)
                        ? NSURLSessionResponseAllow
                        : NSURLSessionResponseCancel);
}

- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task didReceiveData:(NSData *)data {
  (void)session;
  (void)task;
  [self.outHandle writeData:data];
  self.doneBytes += (int64_t)data.length;
}

- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)error {
  (void)session;
  (void)task;
  self.netError = error;
  dispatch_semaphore_signal(self.doneSem);
}
@end

#ifdef PION_UPDATER_SYS_TESTING
int pion_updater_sys_test_mac_redirect(const char *from, const char *to) {
  @autoreleasepool {
    PionUpdaterSysFetchDelegate *delegate = [PionUpdaterSysFetchDelegate new];
    NSURLSession *session = [NSURLSession sessionWithConfiguration:NSURLSessionConfiguration.ephemeralSessionConfiguration];
    NSURLSessionTask *task = [session dataTaskWithURL:[NSURL URLWithString:@(from)]];
    NSURLRequest *request = [NSURLRequest requestWithURL:[NSURL URLWithString:@(to)]];
    __block BOOL allowed = NO;
    NSHTTPURLResponse *redirect = [[NSHTTPURLResponse alloc] initWithURL:task.originalRequest.URL statusCode:302
                                                            HTTPVersion:nil headerFields:nil];
    [delegate URLSession:session task:task willPerformHTTPRedirection:redirect newRequest:request
       completionHandler:^(NSURLRequest *next) { allowed = next == request; }];
    [session invalidateAndCancel];
    return allowed;
  }
}
#endif

static int mac_download_once(NSURL *url, NSString *partPath, int64_t expectedSize, BOOL *canRetry, char *err_buf, int64_t err_cap) {
  *canRetry = NO;
  NSFileManager *fm = NSFileManager.defaultManager;
  if (![fm fileExistsAtPath:partPath]) {
    [fm createFileAtPath:partPath contents:nil attributes:nil];
  }
  NSFileHandle *fh = [NSFileHandle fileHandleForWritingAtPath:partPath];
  if (!fh) {
    mac_set_err(err_buf, err_cap, "cannot open .part file for writing");
    return -EIO;
  }
  PionUpdaterSysFetchDelegate *del = [PionUpdaterSysFetchDelegate new];
  del.outHandle = fh;
  del.doneBytes = (int64_t)[fh seekToEndOfFile];
  del.doneSem = dispatch_semaphore_create(0);

  NSURLSessionConfiguration *cfg = NSURLSessionConfiguration.ephemeralSessionConfiguration;
  cfg.timeoutIntervalForRequest = 30;
  cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
  NSURLSession *session = [NSURLSession sessionWithConfiguration:cfg delegate:del delegateQueue:nil];
  NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
  if (del.doneBytes > 0) {
    [req setValue:[NSString stringWithFormat:@"bytes=%lld-", (long long)del.doneBytes]
        forHTTPHeaderField:@"Range"];
  }
  [[session dataTaskWithRequest:req] resume];
  dispatch_semaphore_wait(del.doneSem, DISPATCH_TIME_FOREVER);
  [session finishTasksAndInvalidate];
  [fh synchronizeFile];
  [fh closeFile];

  if (del.statusCode == 416) {
    if (expectedSize > 0 && del.doneBytes == expectedSize) return 0;
    unlink(partPath.UTF8String);
    *canRetry = YES;
    snprintf(err_buf, (size_t)err_cap, "HTTP 416 with size %lld != expected %lld",
             (long long)del.doneBytes, (long long)expectedSize);
    return -EIO;
  }
  if (del.statusCode != 200 && del.statusCode != 206) {
    *canRetry = (del.statusCode == 0 || del.statusCode >= 500 || del.statusCode == 429);
    if (del.statusCode != 0) {
      snprintf(err_buf, (size_t)err_cap, "HTTP %ld", (long)del.statusCode);
    } else {
      mac_set_err(err_buf, err_cap, del.netError ? del.netError.localizedDescription.UTF8String : "network error");
    }
    return -EIO;
  }
  if (del.netError) {
    *canRetry = YES;
    mac_set_err(err_buf, err_cap, del.netError.localizedDescription.UTF8String);
    return -EIO;
  }
  if (expectedSize > 0 && del.doneBytes != expectedSize) {
    *canRetry = (del.doneBytes < expectedSize);
    snprintf(err_buf, (size_t)err_cap, "downloaded %lld of %lld bytes",
             (long long)del.doneBytes, (long long)expectedSize);
    return -EIO;
  }
  return 0;
}

int32_t pion_updater_sys_http_download(
    const char *url_s,
    const char *dest_path,
    int64_t expected_size,
    const char *user_agent,
    char *err_buf,
    int64_t err_cap) {
  (void)user_agent;
  if (!url_s || !*url_s || !dest_path || !*dest_path) {
    mac_set_err(err_buf, err_cap, "invalid url or dest_path");
    return -EINVAL;
  }
  @autoreleasepool {
    NSURL *url = [NSURL URLWithString:@(url_s)];
    if (!url) {
      mac_set_err(err_buf, err_cap, "malformed URL");
      return -EINVAL;
    }
    NSString *dest = @(dest_path);
    NSString *part = [dest stringByAppendingString:@".part"];
    NSFileManager *fm = NSFileManager.defaultManager;
    [fm createDirectoryAtPath:dest.stringByDeletingLastPathComponent
        withIntermediateDirectories:YES attributes:nil error:NULL];
    int64_t have = pion_updater_sys_file_size(part.UTF8String);
    if (expected_size > 0 && have > expected_size) {
      unlink(part.UTF8String);
    }
    int failures = 0;
    for (;;) {
      int64_t before = pion_updater_sys_file_size(part.UTF8String);
      BOOL retry = NO;
      int rc = mac_download_once(url, part, expected_size, &retry, err_buf, err_cap);
      if (rc == 0) break;
      if (!retry) return rc;
      int64_t after = pion_updater_sys_file_size(part.UTF8String);
      if (after > before) failures = 0;
      if (++failures >= 6) return rc;
      pion_updater_sys_sleep_ms((int64_t)(1000 << (failures - 1)));
    }
    if (expected_size > 0 && pion_updater_sys_file_size(part.UTF8String) != expected_size) {
      unlink(part.UTF8String);
      mac_set_err(err_buf, err_cap, "downloaded file size mismatch");
      return -EIO;
    }
    int32_t rr = pion_updater_sys_rename(part.UTF8String, dest_path);
    if (rr != 0) {
      mac_set_err(err_buf, err_cap, "failed to move downloaded file into place");
      return rr;
    }
    return 0;
  }
}

int64_t pion_updater_sys_mac_bundle_build(const char *app_path) {
  if (!app_path || !*app_path) return -1;
  @autoreleasepool {
    NSString *plistPath = [@(app_path) stringByAppendingPathComponent:@"Contents/Info.plist"];
    NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:plistPath];
    if (![info isKindOfClass:NSDictionary.class]) return -1;
    NSString *verStr = info[@"CFBundleVersion"];
    if (![verStr isKindOfClass:NSString.class] || verStr.length == 0) return -1;
    char *endptr = NULL;
    long long v = strtoll(verStr.UTF8String, &endptr, 10);
    if (!endptr || *endptr != '\0' || v <= 0) return -1;
    return (int64_t)v;
  }
}

#endif // __APPLE__
