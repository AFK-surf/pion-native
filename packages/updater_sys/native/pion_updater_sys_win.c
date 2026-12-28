// Windows OS primitives for `updater_sys` (compatible with zig cc x86_64-windows-gnu & MSVC):
// - Named Mutex cross-process lock (handles abandoned mutexes cleanly)
// - Durable atomic file writes (`FlushFileBuffers` + a write-through rename over the file, open elsewhere or not)
// - Exact Windows OS version via `RtlGetVersion`
// - Native `WinHTTP` resumable Range HTTPS download (inherits OS proxy & TLS trust store)
// - `CreateProcessW` with proper Win32 argv quoting & clean `CreateEnvironmentBlock`
#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include "pion_updater_sys.h"
#include "pion_updater_sys_slots.h"

#include <windows.h>
#include <bcrypt.h>
#include <tlhelp32.h>
#include <userenv.h>
#include <winhttp.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void win_set_err(char *buf, int64_t cap, const char *msg) {
  if (!buf || cap <= 0) return;
  snprintf(buf, (size_t)cap, "%s", msg ? msg : "");
}

static wchar_t *utf8_to_wide(const char *s) {
  if (!s) return NULL;
  int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
  if (n <= 0) return NULL;
  wchar_t *w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
  if (!w) return NULL;
  if (MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n) <= 0) {
    free(w);
    return NULL;
  }
  return w;
}

static char *wide_to_utf8(const wchar_t *w, int64_t *out_len) {
  if (out_len) *out_len = 0;
  if (!w) return NULL;
  int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
  if (n <= 0) return NULL;
  char *s = (char *)malloc((size_t)n);
  if (!s) return NULL;
  if (WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL) <= 0) {
    free(s);
    return NULL;
  }
  if (out_len) *out_len = (int64_t)(n - 1);
  return s;
}

int64_t pion_updater_sys_pid(void) {
  return (int64_t)GetCurrentProcessId();
}

int64_t pion_updater_sys_ppid(void) {
  DWORD self = GetCurrentProcessId();
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return 0;
  PROCESSENTRY32W pe;
  memset(&pe, 0, sizeof pe);
  pe.dwSize = sizeof pe;
  int64_t parent = 0;
  if (Process32FirstW(snap, &pe)) {
    do {
      if (pe.th32ProcessID == self) {
        parent = (int64_t)pe.th32ParentProcessID;
        break;
      }
    } while (Process32NextW(snap, &pe));
  }
  CloseHandle(snap);
  return parent;
}

int64_t pion_updater_sys_mono_ms(void) {
  return (int64_t)GetTickCount64();
}

void pion_updater_sys_sleep_ms(int64_t ms) {
  if (ms > 0) Sleep((DWORD)ms);
}

char *pion_updater_sys_os_name(int64_t *out_len) {
  const char *s = "windows";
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

typedef LONG(WINAPI *rtl_get_version_fn)(PRTL_OSVERSIONINFOW);

char *pion_updater_sys_os_version(int64_t *out_len) {
  if (out_len) *out_len = 0;
  RTL_OSVERSIONINFOW rovi;
  memset(&rovi, 0, sizeof rovi);
  rovi.dwOSVersionInfoSize = sizeof rovi;
  HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  rtl_get_version_fn fn = ntdll ? (rtl_get_version_fn)(void *)GetProcAddress(ntdll, "RtlGetVersion") : NULL;
  char tmp[64];
  if (fn && fn(&rovi) == 0) {
    snprintf(tmp, sizeof tmp, "%lu.%lu.%lu",
             (unsigned long)rovi.dwMajorVersion,
             (unsigned long)rovi.dwMinorVersion,
             (unsigned long)rovi.dwBuildNumber);
  } else {
    snprintf(tmp, sizeof tmp, "10.0.0");
  }
  size_t n = strlen(tmp);
  char *out = (char *)malloc(n + 1);
  if (!out) return NULL;
  memcpy(out, tmp, n + 1);
  if (out_len) *out_len = (int64_t)n;
  return out;
}

char *pion_updater_sys_random_hex(int32_t nbytes, int64_t *out_len) {
  if (out_len) *out_len = 0;
  if (nbytes <= 0 || nbytes > 256) return NULL;
  unsigned char raw[256];
  if (BCryptGenRandom(NULL, raw, (ULONG)nbytes, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return NULL;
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

// Hash lock_path into a safe Windows Local\ Named Mutex identifier (FNV-1a 64-bit).
static void mutex_name_for_path(const char *path, const char *prefix, wchar_t out[128]) {
  uint64_t h1 = 14695981039346656037ULL;
  uint64_t h2 = 1099511628211ULL;
  for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
    unsigned char c = (*p >= 'A' && *p <= 'Z') ? (unsigned char)(*p + 32) : *p;
    if (c == '/') c = '\\';
    h1 = (h1 ^ c) * 1099511628211ULL;
    h2 = (h2 ^ (uint64_t)(c + 17)) * 14695981039346656037ULL;
  }
  // (at most 64 ASCII bytes of prefix: always within 128)
  _snwprintf(out, 128, L"Local\\%hs-%016llx%016llx", prefix,
             (unsigned long long)h1, (unsigned long long)h2);
}

int64_t pion_updater_sys_lock_try(const char *lock_path, const char *mutex_prefix) {
  const char *prefix = pion_updater_sys_mutex_prefix_or_default(mutex_prefix);
  if (!lock_path || !*lock_path || !prefix) return -1;
  wchar_t mname[128];
  mutex_name_for_path(lock_path, prefix, mname);
  HANDLE h = CreateMutexW(NULL, FALSE, mname);
  if (!h) return -1;
  DWORD w = WaitForSingleObject(h, 0);
  if (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED) {
    int64_t handle = pion_updater_sys_slot_put(PION_UPDATER_SYS_KIND_LOCK, (intptr_t)h, GetCurrentThreadId());
    if (handle > 0) return handle;
    ReleaseMutex(h);
    CloseHandle(h);
    return -1;
  }
  CloseHandle(h);
  return w == WAIT_TIMEOUT ? 0 : -1;  // busy, or it cannot be waited for
}

int32_t pion_updater_sys_lock_release(int64_t handle) {
  intptr_t os = 0;
  // (a mutex belongs to the thread that took it: no other can let it go)
  if (pion_updater_sys_slot_take(handle, PION_UPDATER_SYS_KIND_LOCK, GetCurrentThreadId(), &os) != 0) return -1;
  HANDLE h = (HANDLE)os;
  ReleaseMutex(h);
  CloseHandle(h);
  return 0;
}

int32_t pion_updater_sys_exists(const char *path) {
  wchar_t *w = utf8_to_wide(path);
  if (!w) return 0;
  DWORD a = GetFileAttributesW(w);
  free(w);
  return a != INVALID_FILE_ATTRIBUTES ? 1 : 0;
}

int32_t pion_updater_sys_is_dir(const char *path) {
  wchar_t *w = utf8_to_wide(path);
  if (!w) return 0;
  DWORD a = GetFileAttributesW(w);
  free(w);
  return (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) ? 1 : 0;
}

int32_t pion_updater_sys_path_kind(const char *path) {
  if (!path || !*path) return 0;
  wchar_t *w = utf8_to_wide(path);
  if (!w) return 0;
  DWORD a = GetFileAttributesW(w);
  free(w);
  if (a == INVALID_FILE_ATTRIBUTES) return 0;
  if (a & FILE_ATTRIBUTE_REPARSE_POINT) return 3;
  if (a & FILE_ATTRIBUTE_DIRECTORY) return 2;
  if (a & FILE_ATTRIBUTE_DEVICE) return 4;
  return 1;
}

int32_t pion_updater_sys_is_exec(const char *path) {
  wchar_t *w = utf8_to_wide(path);
  if (!w) return 0;
  DWORD a = GetFileAttributesW(w);
  free(w);
  return (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY)) ? 1 : 0;
}

int32_t pion_updater_sys_set_exec(const char *path) {
  (void)path;
  return 0;
}

int32_t pion_updater_sys_is_writable_dir(const char *dir_path) {
  if (!pion_updater_sys_is_dir(dir_path)) return 0;
  wchar_t *wd = utf8_to_wide(dir_path);
  if (!wd) return 0;
  size_t dlen = wcslen(wd);
  wchar_t *probe = (wchar_t *)malloc((dlen + 64) * sizeof(wchar_t));
  if (!probe) {
    free(wd);
    return 0;
  }
  _snwprintf(probe, dlen + 64, L"%ls\\.invar-write-probe-%lu-%llu", wd,
             (unsigned long)GetCurrentProcessId(), (unsigned long long)GetTickCount64());
  free(wd);
  HANDLE h = CreateFileW(probe, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
  free(probe);
  if (h == INVALID_HANDLE_VALUE) return 0;
  CloseHandle(h);
  return 1;
}

int64_t pion_updater_sys_file_size(const char *path) {
  wchar_t *w = utf8_to_wide(path);
  if (!w) return -1;
  WIN32_FILE_ATTRIBUTE_DATA fa;
  int ok = GetFileAttributesExW(w, GetFileExInfoStandard, &fa) && !(fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
  free(w);
  if (!ok) return -1;
  return (int64_t)(((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow);
}

int32_t pion_updater_sys_set_cwd(const char *path) {
  if (!path || !*path) return -1;
  wchar_t *w = utf8_to_wide(path);
  if (!w) return -1;
  BOOL ok = SetCurrentDirectoryW(w);
  free(w);
  return ok ? 0 : -1;
}

int32_t pion_updater_sys_mkdir_p(const char *path) {
  wchar_t *w = utf8_to_wide(path);
  if (!w) return -1;
  size_t len = wcslen(w);
  for (size_t i = 0; i <= len; i++) {
    if (w[i] == L'/' || w[i] == L'\\' || w[i] == L'\0') {
      if (i == 2 && w[1] == L':') continue; // skip drive root "C:"
      wchar_t saved = w[i];
      w[i] = L'\0';
      if (w[0] != L'\0') {
        if (!CreateDirectoryW(w, NULL)) {
          DWORD e = GetLastError();
          if (e != ERROR_ALREADY_EXISTS && e != ERROR_ACCESS_DENIED) {
            free(w);
            return -1;
          }
        }
      }
      w[i] = saved;
    }
  }
  free(w);
  return 0;
}

static int remove_tree_w(const wchar_t *dir) {
  DWORD attr = GetFileAttributesW(dir);
  if (attr == INVALID_FILE_ATTRIBUTES) return 0;
  if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
    if (attr & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(dir, attr & ~FILE_ATTRIBUTE_READONLY);
    return DeleteFileW(dir) ? 0 : -1;
  }
  if (attr & FILE_ATTRIBUTE_REPARSE_POINT) {
    return RemoveDirectoryW(dir) ? 0 : -1;
  }
  size_t dlen = wcslen(dir);
  wchar_t *pat = (wchar_t *)malloc((dlen + 4) * sizeof(wchar_t));
  if (!pat) return -1;
  _snwprintf(pat, dlen + 4, L"%ls\\*", dir);
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(pat, &fd);
  free(pat);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
      size_t nlen = wcslen(fd.cFileName);
      wchar_t *child = (wchar_t *)malloc((dlen + nlen + 2) * sizeof(wchar_t));
      if (!child) continue;
      _snwprintf(child, dlen + nlen + 2, L"%ls\\%ls", dir, fd.cFileName);
      (void)remove_tree_w(child);
      free(child);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  return RemoveDirectoryW(dir) ? 0 : -1;
}

int32_t pion_updater_sys_rm_rf(const char *path) {
  wchar_t *w = utf8_to_wide(path);
  if (!w) return -1;
  int rc = remove_tree_w(w);
  free(w);
  return rc;
}

int32_t pion_updater_sys_rename(const char *src, const char *dst) {
  wchar_t *ws = utf8_to_wide(src);
  wchar_t *wd = utf8_to_wide(dst);
  if (!ws || !wd) {
    free(ws); free(wd);
    return -1;
  }
  DWORD attr = GetFileAttributesW(ws);
  // MoveFileExW rejects MOVEFILE_REPLACE_EXISTING on directories, but supports MOVEFILE_WRITE_THROUGH.
  DWORD flags = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
                    ? MOVEFILE_WRITE_THROUGH
                    : (MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
  BOOL ok = MoveFileExW(ws, wd, flags);
  free(ws);
  free(wd);
  return ok ? 0 : -1;
}

// FILE_RENAME_INFO with its Flags, and what goes with it, whatever the SDK's version (Windows 10 1709).
typedef struct {
  DWORD Flags;
  HANDLE RootDirectory;
  DWORD FileNameLength;
  WCHAR FileName[1];
} RenameInfoEx;
#define PION_UPDATER_SYS_FILE_RENAME_INFO_EX ((FILE_INFO_BY_HANDLE_CLASS)22)
#define PION_UPDATER_SYS_RENAME_REPLACE_POSIX 0x3u  // FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS

// The file `ws` put in the place of the file `wd`, one that others have open (shared for deleting) too: they go on with
// the old one. MoveFileExW refuses that with ERROR_ACCESS_DENIED however they share it.
static BOOL replace_open_file_w(const wchar_t *ws, const wchar_t *wd) {
  DWORD n = GetFullPathNameW(wd, 0, NULL, NULL);  // (its NUL counted)
  if (!n) return FALSE;
  size_t size = offsetof(RenameInfoEx, FileName) + (size_t)n * sizeof(WCHAR);
  if (size < sizeof(RenameInfoEx)) size = sizeof(RenameInfoEx);
  RenameInfoEx *info = (RenameInfoEx *)calloc(1, size);
  if (!info) return FALSE;
  DWORD len = GetFullPathNameW(wd, n, info->FileName, NULL);
  BOOL ok = FALSE;
  if (len > 0 && len < n) {
    info->Flags = PION_UPDATER_SYS_RENAME_REPLACE_POSIX;
    info->FileNameLength = len * (DWORD)sizeof(WCHAR);
    HANDLE f = CreateFileW(ws, DELETE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_FLAG_WRITE_THROUGH | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (f != INVALID_HANDLE_VALUE) {
      ok = SetFileInformationByHandle(f, PION_UPDATER_SYS_FILE_RENAME_INFO_EX, info, (DWORD)size);
      CloseHandle(f);
    }
  }
  free(info);
  return ok;
}

// MoveFileExW, retried for up to `timeout_ms` while another process holds either path open (<= 0: tried once).
// `over_open`: replace_open_file_w first, each time (MoveFileExW is for a file system or a Windows without it).
static BOOL move_file_retry_w(const wchar_t *ws, const wchar_t *wd, DWORD flags, int over_open, int64_t timeout_ms) {
  int64_t start = pion_updater_sys_mono_ms();
  int64_t delay = 5;
  for (;;) {
    if (over_open && replace_open_file_w(ws, wd)) return TRUE;
    if (MoveFileExW(ws, wd, flags)) return TRUE;
    DWORD err = GetLastError();
    if (err != ERROR_SHARING_VIOLATION && err != ERROR_ACCESS_DENIED && err != ERROR_LOCK_VIOLATION) return FALSE;
    // (time spent against the timeout: a sum with the clock could overflow)
    int64_t spent = pion_updater_sys_mono_ms() - start;
    if (timeout_ms <= 0 || spent >= timeout_ms) return FALSE;
    int64_t rem = timeout_ms - spent;
    pion_updater_sys_sleep_ms(delay < rem ? delay : rem);
    if (delay < 200) delay *= 2;
  }
}

int32_t pion_updater_sys_rename_retry(const char *src, const char *dst, int64_t timeout_ms) {
  wchar_t *ws = utf8_to_wide(src);
  wchar_t *wd = utf8_to_wide(dst);
  if (!ws || !wd) {
    free(ws); free(wd);
    return -1;
  }
  DWORD attr = GetFileAttributesW(ws);
  // MoveFileExW rejects MOVEFILE_REPLACE_EXISTING on directories, but supports MOVEFILE_WRITE_THROUGH.
  DWORD flags = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
                    ? MOVEFILE_WRITE_THROUGH
                    : (MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
  BOOL ok = move_file_retry_w(ws, wd, flags, 0, timeout_ms);
  free(ws);
  free(wd);
  return ok ? 0 : -1;
}

int32_t pion_updater_sys_symlink(const char *target, const char *link_path) {
  (void)target;
  (void)link_path;
  return -1;
}

int32_t pion_updater_sys_link_or_copy(const char *src, const char *dst) {
  wchar_t *ws = utf8_to_wide(src);
  wchar_t *wd = utf8_to_wide(dst);
  if (!ws || !wd) {
    free(ws); free(wd);
    return -1;
  }
  BOOL ok = CreateHardLinkW(wd, ws, NULL);
  if (!ok) {
    ok = CopyFileW(ws, wd, TRUE);
  }
  free(ws);
  free(wd);
  return ok ? 0 : -1;
}

int32_t pion_updater_sys_exe_in_use(const char *exe_path, const char *env_prefix) {
  if (!pion_updater_sys_env_prefix_or_default(env_prefix)) return -1;
  if (!exe_path || !*exe_path) return 0;
  wchar_t *w = utf8_to_wide(exe_path);
  if (!w) return -1;
  HANDLE f = CreateFileW(w, GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (f != INVALID_HANDLE_VALUE) {
    CloseHandle(f);
    free(w);
    return 0;
  }
  DWORD err = GetLastError();
  if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
    free(w);
    return 0;
  }
  if (err == ERROR_SHARING_VIOLATION) {
    free(w);
    return 1;
  }
  if (err == ERROR_ACCESS_DENIED) {
    wchar_t full[MAX_PATH * 4], want[MAX_PATH * 4];
    DWORD wn = GetFullPathNameW(w, MAX_PATH * 4, full, NULL);
    free(w);
    if (wn == 0 || wn >= MAX_PATH * 4) return -1;
    DWORD ln = GetLongPathNameW(full, want, MAX_PATH * 4);
    const wchar_t *cmp_want = (ln > 0 && ln < MAX_PATH * 4) ? want : full;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return -1;
    DWORD self_pid = GetCurrentProcessId();
    PROCESSENTRY32W pe;
    memset(&pe, 0, sizeof pe);
    pe.dwSize = sizeof pe;
    int32_t found = 0;
    if (Process32FirstW(snap, &pe)) {
      do {
        if (pe.th32ProcessID == self_pid || pe.th32ProcessID == 0) continue;
        HANDLE ph = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
        if (!ph) continue;
        wchar_t pbuf[MAX_PATH * 4], plong[MAX_PATH * 4];
        DWORD pn = MAX_PATH * 4;
        if (QueryFullProcessImageNameW(ph, 0, pbuf, &pn)) {
          DWORD pln = GetLongPathNameW(pbuf, plong, MAX_PATH * 4);
          const wchar_t *cmp_proc = (pln > 0 && pln < MAX_PATH * 4) ? plong : pbuf;
          if (_wcsicmp(cmp_proc, cmp_want) == 0) {
            found = 1;
            CloseHandle(ph);
            break;
          }
        }
        CloseHandle(ph);
      } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
  }
  free(w);
  return -1;
}

char *pion_updater_sys_read_file(const char *path, int64_t *out_len) {
  if (out_len) *out_len = 0;
  wchar_t *w = utf8_to_wide(path);
  if (!w) return NULL;
  HANDLE f = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
  free(w);
  if (f == INVALID_HANDLE_VALUE) return NULL;
  LARGE_INTEGER sz;
  if (!GetFileSizeEx(f, &sz) || sz.QuadPart < 0) {
    CloseHandle(f);
    return NULL;
  }
  size_t n = (size_t)sz.QuadPart;
  char *buf = (char *)malloc(n + 1);
  if (!buf) {
    CloseHandle(f);
    return NULL;
  }
  size_t got = 0;
  while (got < n) {
    DWORD chunk = (DWORD)((n - got) > (1u << 24) ? (1u << 24) : (n - got));
    DWORD rd = 0;
    if (!ReadFile(f, buf + got, chunk, &rd, NULL) || rd == 0) break;
    got += rd;
  }
  CloseHandle(f);
  if (got != n) {
    free(buf);
    return NULL;
  }
  buf[n] = '\0';
  if (out_len) *out_len = (int64_t)n;
  return buf;
}

char *pion_updater_sys_read_file_range(const char *path, int64_t offset, int64_t len, int64_t *out_len) {
  if (out_len) *out_len = 0;
  if (!path || !*path || offset < 0 || len < 0) return NULL;
  wchar_t *w = utf8_to_wide(path);
  if (!w) return NULL;
  HANDLE f = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
  free(w);
  if (f == INVALID_HANDLE_VALUE) return NULL;
  LARGE_INTEGER sz;
  if (!GetFileSizeEx(f, &sz) || sz.QuadPart < 0) {
    CloseHandle(f);
    return NULL;
  }
  if (offset >= sz.QuadPart || len == 0) {
    CloseHandle(f);
    char *empty = (char *)malloc(1);
    if (!empty) return NULL;
    empty[0] = '\0';
    return empty;
  }
  int64_t avail = sz.QuadPart - offset;
  int64_t want = len < avail ? len : avail;
  if ((uint64_t)want > SIZE_MAX - 1) {
    CloseHandle(f);
    return NULL;
  }
  char *buf = (char *)malloc((size_t)want + 1);
  if (!buf) {
    CloseHandle(f);
    return NULL;
  }
  LARGE_INTEGER pos;
  pos.QuadPart = offset;
  if (!SetFilePointerEx(f, pos, NULL, FILE_BEGIN)) {
    free(buf);
    CloseHandle(f);
    return NULL;
  }
  size_t got = 0;
  while (got < (size_t)want) {
    DWORD chunk = (DWORD)(((size_t)want - got) > (1u << 24) ? (1u << 24) : ((size_t)want - got));
    DWORD rd = 0;
    if (!ReadFile(f, buf + got, chunk, &rd, NULL)) {
      free(buf);
      CloseHandle(f);
      return NULL;
    }
    if (rd == 0) break;
    got += (size_t)rd;
  }
  CloseHandle(f);
  buf[got] = '\0';
  if (out_len) *out_len = (int64_t)got;
  return buf;
}

char *pion_updater_sys_read_file_prefix(const char *path, int64_t max_bytes, int64_t *out_len) {
  return pion_updater_sys_read_file_range(path, 0, max_bytes, out_len);
}

int64_t pion_updater_sys_file_write_open(const char *path, int32_t exec_mode) {
  (void)exec_mode;
  if (!path || !*path) return -1;
  wchar_t *w = utf8_to_wide(path);
  if (!w) return -1;
  HANDLE h = CreateFileW(w, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE,
                         NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  free(w);
  if (h == INVALID_HANDLE_VALUE) return -1;
  int64_t handle = pion_updater_sys_slot_put(PION_UPDATER_SYS_KIND_WRITER, (intptr_t)h, 0);
  if (handle <= 0) CloseHandle(h);
  return handle;
}

int32_t pion_updater_sys_file_write_chunk(int64_t handle, const char *data, int64_t len) {
  intptr_t os = 0;
  if (len < 0 || (len > 0 && !data)) return -1;
  if (pion_updater_sys_slot_pin(handle, PION_UPDATER_SYS_KIND_WRITER, &os) != 0) return -1;
  int64_t put = 0;
  while (put < len) {
    DWORD chunk = (DWORD)((len - put) > (1u << 24) ? (1u << 24) : (len - put));
    DWORD wr = 0;
    if (!WriteFile((HANDLE)os, data + put, chunk, &wr, NULL) || wr == 0) break;
    put += (int64_t)wr;
  }
  pion_updater_sys_slot_unpin(handle);
  return put == len ? 0 : -1;
}

int32_t pion_updater_sys_file_write_close(int64_t handle) {
  intptr_t os = 0;
  if (pion_updater_sys_slot_take(handle, PION_UPDATER_SYS_KIND_WRITER, 0, &os) != 0) return -1;
  return CloseHandle((HANDLE)os) ? 0 : -1;
}

int32_t pion_updater_sys_write_file_atomic(const char *path, const char *data, int64_t len, int64_t retry_ms) {
  if (!path || !*path || len < 0 || (len > 0 && !data)) return -1;
  // Ensure parent dir exists
  const char *sl = strrchr(path, '/');
  const char *bs = strrchr(path, '\\');
  const char *sep = (bs && (!sl || bs > sl)) ? bs : sl;
  if (sep && sep > path) {
    size_t dn = (size_t)(sep - path);
    char *dir = (char *)malloc(dn + 1);
    if (dir) {
      memcpy(dir, path, dn);
      dir[dn] = '\0';
      (void)pion_updater_sys_mkdir_p(dir);
      free(dir);
    }
  }
  // (counted: the clock goes in steps of 16 ms, and two threads may write one file)
  static volatile LONG64 writes;
  size_t plen = strlen(path);
  char *tmp8 = (char *)malloc(plen + 96);
  if (!tmp8) return -1;
  snprintf(tmp8, plen + 96, "%s.tmp.%lu.%llu.%lld", path, (unsigned long)GetCurrentProcessId(),
           (unsigned long long)GetTickCount64(), (long long)InterlockedIncrement64(&writes));
  wchar_t *wtmp = utf8_to_wide(tmp8);
  wchar_t *wdst = utf8_to_wide(path);
  free(tmp8);
  if (!wtmp || !wdst) {
    free(wtmp); free(wdst);
    return -1;
  }
  HANDLE f = CreateFileW(wtmp, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  if (f == INVALID_HANDLE_VALUE) {
    free(wtmp); free(wdst);
    return -1;
  }
  int64_t put = 0;
  int ok = 1;
  while (put < len) {
    DWORD chunk = (DWORD)((len - put) > (1u << 24) ? (1u << 24) : (len - put));
    DWORD wr = 0;
    if (!WriteFile(f, data + put, chunk, &wr, NULL) || wr != chunk) {
      ok = 0;
      break;
    }
    put += wr;
  }
  if (ok) ok = FlushFileBuffers(f) ? 1 : 0;
  CloseHandle(f);
  if (!ok || !move_file_retry_w(wtmp, wdst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH, 1, retry_ms)) {
    DeleteFileW(wtmp);
    free(wtmp); free(wdst);
    return -1;
  }
  free(wtmp);
  free(wdst);
  return 0;
}

char *pion_updater_sys_list_dir(const char *dir_path, int64_t *out_len) {
  if (out_len) *out_len = 0;
  wchar_t *wd = utf8_to_wide(dir_path);
  if (!wd) return NULL;
  size_t dlen = wcslen(wd);
  wchar_t *pat = (wchar_t *)malloc((dlen + 4) * sizeof(wchar_t));
  if (!pat) { free(wd); return NULL; }
  _snwprintf(pat, dlen + 4, L"%ls\\*", wd);
  free(wd);
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(pat, &fd);
  free(pat);
  if (h == INVALID_HANDLE_VALUE) return NULL;
  size_t cap = 256, used = 0;
  char *buf = (char *)malloc(cap);
  if (!buf) { FindClose(h); return NULL; }
  do {
    if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
    int64_t ulen = 0;
    char *u = wide_to_utf8(fd.cFileName, &ulen);
    if (!u) continue;
    size_t need = (size_t)ulen + 1;
    if (used + need > cap) {
      size_t nc = cap * 2;
      while (nc < used + need) nc *= 2;
      char *nb = (char *)realloc(buf, nc);
      if (!nb) { free(u); free(buf); FindClose(h); return NULL; }
      buf = nb;
      cap = nc;
    }
    memcpy(buf + used, u, need);
    used += need;
    free(u);
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  if (out_len) *out_len = (int64_t)used;
  return buf;
}

char *pion_updater_sys_list_entries(const char *dir_path, int64_t *out_len) {
  if (out_len) *out_len = 0;
  if (!dir_path || !*dir_path) return NULL;
  wchar_t *wd = utf8_to_wide(dir_path);
  if (!wd) return NULL;
  size_t dlen = wcslen(wd);
  wchar_t *pat = (wchar_t *)malloc((dlen + 4) * sizeof(wchar_t));
  if (!pat) { free(wd); return NULL; }
  _snwprintf(pat, dlen + 4, L"%ls\\*", wd);
  free(wd);
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(pat, &fd);
  free(pat);
  if (h == INVALID_HANDLE_VALUE) return NULL;
  size_t cap = 256, used = 0;
  char *buf = (char *)malloc(cap);
  if (!buf) { FindClose(h); return NULL; }
  do {
    if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
    int64_t ulen = 0;
    char *u = wide_to_utf8(fd.cFileName, &ulen);
    if (!u) continue;
    size_t need = (size_t)ulen + 1;
    if (used + need > cap) {
      size_t nc = cap * 2;
      while (nc < used + need) nc *= 2;
      char *nb = (char *)realloc(buf, nc);
      if (!nb) { free(u); free(buf); FindClose(h); return NULL; }
      buf = nb;
      cap = nc;
    }
    memcpy(buf + used, u, need);
    used += need;
    free(u);
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  if (out_len) *out_len = (int64_t)used;
  return buf;
}

int32_t pion_updater_sys_signal_usr2(int64_t pid) {
  (void)pid;
  return -1;
}

int32_t pion_updater_sys_win_named_pipe_write(
    const char *pipe_name,
    const char *data,
    int64_t len,
    int64_t timeout_ms,
    char *err_buf,
    int64_t err_cap) {
  if (!pipe_name || strncmp(pipe_name, "\\\\.\\pipe\\", 9) != 0 || pipe_name[9] == '\0') {
    win_set_err(err_buf, err_cap, "pipe name must start with \\\\.\\pipe\\");
    return -1;
  }
  if (len < 0 || (len > 0 && !data)) {
    win_set_err(err_buf, err_cap, "invalid pipe payload");
    return -1;
  }
  wchar_t *wpipe = utf8_to_wide(pipe_name);
  if (!wpipe) {
    win_set_err(err_buf, err_cap, "invalid pipe name");
    return -1;
  }
  int64_t start = pion_updater_sys_mono_ms();
  DWORD pipe_attrs = FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION;
  HANDLE h = INVALID_HANDLE_VALUE;
  for (;;) {
    h = CreateFileW(wpipe, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, pipe_attrs, NULL);
    if (h != INVALID_HANDLE_VALUE) break;
    DWORD gle = GetLastError();
    if (gle != ERROR_PIPE_BUSY) {
      if (err_buf && err_cap > 0) {
        snprintf(err_buf, (size_t)err_cap, "CreateFileW pipe failed (%lu)", (unsigned long)gle);
      }
      free(wpipe);
      return -1;
    }
    int64_t spent = pion_updater_sys_mono_ms() - start;
    if (timeout_ms <= 0 || spent >= timeout_ms) {
      if (err_buf && err_cap > 0) {
        snprintf(err_buf, (size_t)err_cap, "timed out waiting for named pipe (%lu)", (unsigned long)gle);
      }
      free(wpipe);
      return -1;
    }
    int64_t rem = timeout_ms - spent;
    DWORD wait_ms = rem > (int64_t)0xFFFFFFFEu ? (DWORD)0xFFFFFFFEu : (DWORD)rem;
    if (!WaitNamedPipeW(wpipe, wait_ms)) {
      DWORD werr = GetLastError();
      if (werr == ERROR_SEM_TIMEOUT) {
        if (err_buf && err_cap > 0) {
          snprintf(err_buf, (size_t)err_cap, "timed out waiting for named pipe (%lu)", (unsigned long)werr);
        }
        free(wpipe);
        return -1;
      }
      if (werr != ERROR_PIPE_BUSY) {
        if (err_buf && err_cap > 0) {
          snprintf(err_buf, (size_t)err_cap, "WaitNamedPipeW failed (%lu)", (unsigned long)werr);
        }
        free(wpipe);
        return -1;
      }
    }
  }
  free(wpipe);
  if (len == 0) {
    CloseHandle(h);
    return 0;
  }
  HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!ev) {
    DWORD eerr = GetLastError();
    CloseHandle(h);
    if (err_buf && err_cap > 0) {
      snprintf(err_buf, (size_t)err_cap, "CreateEventW failed (%lu)", (unsigned long)eerr);
    }
    return -1;
  }
  int64_t put = 0;
  int ok = 1;
  DWORD io_err = 0;
  while (put < len) {
    int64_t spent = pion_updater_sys_mono_ms() - start;
    if (timeout_ms > 0 && spent >= timeout_ms) {
      io_err = ERROR_TIMEOUT;
      ok = 0;
      break;
    }
    int64_t rem = timeout_ms > 0 ? (timeout_ms - spent) : 0;
    DWORD wait_ms = rem > (int64_t)0xFFFFFFFEu ? (DWORD)0xFFFFFFFEu : (DWORD)rem;
    ResetEvent(ev);
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.hEvent = ev;
    DWORD chunk = (DWORD)((len - put) > (1u << 24) ? (1u << 24) : (len - put));
    DWORD wr = 0;
    if (!WriteFile(h, data + put, chunk, &wr, &ov)) {
      DWORD gle = GetLastError();
      if (gle != ERROR_IO_PENDING) {
        io_err = gle;
        ok = 0;
        break;
      }
      DWORD w = WaitForSingleObject(ev, wait_ms);
      if (w != WAIT_OBJECT_0) {
        DWORD wait_err = (w == WAIT_TIMEOUT) ? ERROR_TIMEOUT : GetLastError();
        // It may have finished meanwhile, all or a part of it: what the reader was given is never told as not sent.
        (void)CancelIoEx(h, &ov);
        BOOL done = GetOverlappedResult(h, &ov, &wr, TRUE);
        io_err = pion_updater_sys_cancelled_write_error(done, done ? 0 : GetLastError(), wait_err);
      } else if (!GetOverlappedResult(h, &ov, &wr, FALSE)) {
        io_err = GetLastError();
      }
      if (io_err != 0) {
        ok = 0;
        break;
      }
    }
    if (wr == 0) {
      io_err = ERROR_WRITE_FAULT;
      ok = 0;
      break;
    }
    put += (int64_t)wr;
  }
  CloseHandle(ev);
  CloseHandle(h);
  if (!ok) {
    if (err_buf && err_cap > 0) {
      snprintf(err_buf, (size_t)err_cap,
               io_err == ERROR_TIMEOUT ? "timed out writing to named pipe (%lu)" : "named pipe write failed (%lu)",
               (unsigned long)io_err);
    }
    return -1;
  }
  return 0;
}

char *pion_updater_sys_pid_exe_path(int64_t pid, int64_t *out_len) {
  if (out_len) *out_len = 0;
  if (pid <= 0 || pid > (int64_t)0xFFFFFFFFULL) return NULL;
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
  if (!h) return NULL;
  DWORD cap = 512;
  for (;;) {
    wchar_t *wbuf = (wchar_t *)malloc((size_t)cap * sizeof(wchar_t));
    if (!wbuf) {
      CloseHandle(h);
      return NULL;
    }
    DWORD sz = cap;
    if (QueryFullProcessImageNameW(h, 0, wbuf, &sz)) {
      CloseHandle(h);
      char *out = wide_to_utf8(wbuf, out_len);
      free(wbuf);
      return out;
    }
    DWORD err = GetLastError();
    free(wbuf);
    if (err != ERROR_INSUFFICIENT_BUFFER || cap >= 65536) {
      CloseHandle(h);
      return NULL;
    }
    cap *= 2;
  }
}

int32_t pion_updater_sys_pid_alive(int64_t pid) {
  if (pid <= 0) return 0;
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
  if (!h) return 0;
  DWORD code = 0;
  int alive = (GetExitCodeProcess(h, &code) && code == STILL_ACTIVE) ? 1 : 0;
  CloseHandle(h);
  return alive;
}

int32_t pion_updater_sys_wait_pid_gone(int64_t pid, int64_t timeout_ms) {
  if (pid <= 0) return 1;
  HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
  if (!h) return 1;
  DWORD w = WaitForSingleObject(h, timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms);
  CloseHandle(h);
  return w == WAIT_OBJECT_0 ? 1 : 0;
}

int32_t pion_updater_sys_terminate_pid(int64_t pid, int64_t grace_ms) {
  (void)grace_ms;
  if (pid <= 0) return 1;
  HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
  if (!h) return pion_updater_sys_pid_alive(pid) == 0 ? 1 : 0;
  DWORD code = 0;
  if (GetExitCodeProcess(h, &code) && code == STILL_ACTIVE) {
    TerminateProcess(h, 1);
    WaitForSingleObject(h, 5000);
  }
  DWORD w = WaitForSingleObject(h, 100);
  CloseHandle(h);
  return w == WAIT_OBJECT_0 ? 1 : (pion_updater_sys_pid_alive(pid) == 0 ? 1 : 0);
}

static wchar_t *build_win_cmdline(const char *program, const char *argv_nul, int64_t argv_len) {
  // Build properly quoted Windows command line from NUL-separated UTF-8 argv.
  size_t cap = 512, used = 0;
  wchar_t *cmd = (wchar_t *)malloc(cap * sizeof(wchar_t));
  if (!cmd) return NULL;
  int count = 0;
  if (argv_nul && argv_len > 0) {
    for (int64_t i = 0; i < argv_len; i++) if (argv_nul[i] == '\0') count++;
  }
  const char *fallback[1] = {program};
  int n = count > 0 ? count : 1;
  int64_t pos = 0;
  for (int idx = 0; idx < n; idx++) {
    const char *arg8 = count > 0 ? (argv_nul + pos) : fallback[0];
    if (count > 0) {
      while (pos < argv_len && argv_nul[pos] != '\0') pos++;
      pos++;
    }
    wchar_t *w = utf8_to_wide(arg8);
    if (!w) continue;
    size_t wl = wcslen(w);
    if (used + wl * 2 + 8 > cap) {
      size_t nc = (used + wl * 2 + 8) * 2;
      wchar_t *nb = (wchar_t *)realloc(cmd, nc * sizeof(wchar_t));
      if (!nb) { free(w); free(cmd); return NULL; }
      cmd = nb;
      cap = nc;
    }
    if (idx > 0) cmd[used++] = L' ';
    cmd[used++] = L'"';
    // MSVC CommandLineToArgvW rules: backslashes are literal unless followed by `"` or end-of-arg closing `"`.
    size_t k = 0;
    while (k < wl) {
      size_t bs = 0;
      while (k < wl && w[k] == L'\\') { bs++; k++; }
      if (k == wl) {
        for (size_t b = 0; b < bs * 2; b++) cmd[used++] = L'\\';
      } else if (w[k] == L'"') {
        for (size_t b = 0; b < bs * 2 + 1; b++) cmd[used++] = L'\\';
        cmd[used++] = L'"';
        k++;
      } else {
        for (size_t b = 0; b < bs; b++) cmd[used++] = L'\\';
        cmd[used++] = w[k++];
      }
    }
    cmd[used++] = L'"';
    free(w);
  }
  cmd[used] = L'\0';
  return cmd;
}

static int win_spawn_impl(
    const char *program,
    const char *argv_nul,
    int64_t argv_len,
    const char *cwd,
    DWORD extra_flags,
    BOOL inherit_handles,
    PROCESS_INFORMATION *pi_out,
    DWORD *out_gle,
    char *err_buf,
    int64_t err_cap) {
  if (out_gle) *out_gle = 0;
  wchar_t *wprog = utf8_to_wide(program);
  wchar_t *wcmd = build_win_cmdline(program, argv_nul, argv_len);
  wchar_t *wcwd = (cwd && *cwd) ? utf8_to_wide(cwd) : NULL;
  if (!wprog || !wcmd) {
    free(wprog); free(wcmd); free(wcwd);
    win_set_err(err_buf, err_cap, "invalid spawn arguments");
    return -1;
  }
  void *env = NULL;
  HANDLE tok = NULL;
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &tok)) {
    if (!CreateEnvironmentBlock(&env, tok, TRUE)) env = NULL;
    CloseHandle(tok);
  }
  STARTUPINFOW si;
  memset(&si, 0, sizeof si);
  si.cb = sizeof si;
  memset(pi_out, 0, sizeof *pi_out);
  DWORD flags = extra_flags | (env ? CREATE_UNICODE_ENVIRONMENT : 0);
  // If `program` is a bare command name (e.g. "tar"), prefer System32\<program>.exe to avoid
  // CWD hijacking, else pass NULL lpApplicationName so CreateProcessW resolves via PATH + .exe.
  int has_sep = (strchr(program, '\\') != NULL || strchr(program, '/') != NULL);
  wchar_t sys_app[MAX_PATH * 2];
  const wchar_t *app_name = NULL;
  if (has_sep) {
    app_name = wprog;
  } else {
    UINT slen = GetSystemDirectoryW(sys_app, MAX_PATH);
    if (slen > 0 && slen + wcslen(wprog) + 6 < (sizeof(sys_app) / sizeof(sys_app[0]))) {
      swprintf(sys_app + slen, (sizeof(sys_app) / sizeof(sys_app[0])) - slen, L"\\%ls.exe", wprog);
      DWORD attr = GetFileAttributesW(sys_app);
      if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        app_name = sys_app;
      }
    }
  }
  BOOL ok = CreateProcessW(app_name, wcmd, NULL, NULL, inherit_handles, flags, env, wcwd, &si, pi_out);
  DWORD gle = ok ? 0 : GetLastError();
  if (out_gle) *out_gle = gle;
  if (env) DestroyEnvironmentBlock(env);
  free(wprog); free(wcmd); free(wcwd);
  if (!ok) {
    if (err_buf && err_cap > 0) {
      snprintf(err_buf, (size_t)err_cap, "CreateProcessW failed (%lu)", (unsigned long)gle);
    }
    return -1;
  }
  return 0;
}

int64_t pion_updater_sys_spawn_detached(
    const char *program,
    const char *argv_nul,
    int64_t argv_len,
    const char *cwd,
    char *err_buf,
    int64_t err_cap) {
  // Preserve redirected stdout/stderr pipes/files (e.g. CLI/E2E harnesses reading `[core] started`)
  // while keeping normal desktop GUI launches detached with zero console flash.
  HANDLE h_out = GetStdHandle(STD_OUTPUT_HANDLE);
  DWORD ft = (h_out && h_out != INVALID_HANDLE_VALUE) ? GetFileType(h_out) : FILE_TYPE_UNKNOWN;
  BOOL inherit = (ft == FILE_TYPE_PIPE || ft == FILE_TYPE_DISK);
  DWORD flags = inherit
                    ? CREATE_NEW_PROCESS_GROUP
                    : (DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP);
  PROCESS_INFORMATION pi;
  DWORD gle = 0;
  int rc = -1;
  if (!inherit) {
    rc = win_spawn_impl(program, argv_nul, argv_len, cwd, flags | CREATE_BREAKAWAY_FROM_JOB,
                        inherit, &pi, &gle, err_buf, err_cap);
    if (rc != 0 && gle == ERROR_ACCESS_DENIED) {
      if (err_buf && err_cap > 0) err_buf[0] = '\0';
      rc = win_spawn_impl(program, argv_nul, argv_len, cwd, flags, inherit, &pi, &gle, err_buf, err_cap);
    }
  } else {
    rc = win_spawn_impl(program, argv_nul, argv_len, cwd, flags, inherit, &pi, &gle, err_buf, err_cap);
  }
  if (rc != 0) {
    return -1;
  }
  int64_t pid = (int64_t)pi.dwProcessId;
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return pid;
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
  PROCESS_INFORMATION pi;
  if (win_spawn_impl(program, argv_nul, argv_len, cwd, CREATE_NO_WINDOW, FALSE, &pi, NULL, err_buf, err_cap) != 0) {
    return -1;
  }
  DWORD w = WaitForSingleObject(pi.hProcess, timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms);
  int32_t rc = 0;
  if (w == WAIT_OBJECT_0) {
    DWORD code = 0;
    if (GetExitCodeProcess(pi.hProcess, &code) && out_exit_code) *out_exit_code = (int32_t)code;
  } else {
    TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, 5000);
    win_set_err(err_buf, err_cap, "child timed out");
    rc = 1;
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return rc;
}

// ---- Native WinHTTP resumable Range download ----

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
    win_set_err(err_buf, err_cap, "invalid arguments");
    return -1;
  }
  int64_t start = pion_updater_sys_mono_ms();
  wchar_t *wprog = utf8_to_wide(program);
  wchar_t *wcmd = build_win_cmdline(program, argv_nul, argv_len);
  SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
  HANDLE rd = NULL, wr = NULL, job = NULL;
  HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
  LPPROC_THREAD_ATTRIBUTE_LIST list = NULL;
  int listed = 0, started = 0;
  PROCESS_INFORMATION pi;
  memset(&pi, 0, sizeof pi);
  DWORD gle = 0;
  if (!wprog || !wcmd) {
    gle = ERROR_NOT_ENOUGH_MEMORY;
    goto out;
  }
  if (nul == INVALID_HANDLE_VALUE || !CreatePipe(&rd, &wr, &sa, 0) || !SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0)) {
    gle = GetLastError();
    goto out;
  }
  // A job, so that whatever it starts is ended with it.
  job = CreateJobObjectW(NULL, NULL);
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits;
  memset(&limits, 0, sizeof limits);
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits)) {
    gle = GetLastError();
    goto out;
  }
  // It gets these two handles and no other one of this process.
  HANDLE given[2] = {nul, wr};
  SIZE_T size = 0;
  (void)InitializeProcThreadAttributeList(NULL, 1, 0, &size);
  list = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(size ? size : 1);
  if (!list) {
    gle = ERROR_NOT_ENOUGH_MEMORY;
    goto out;
  }
  listed = InitializeProcThreadAttributeList(list, 1, 0, &size) != 0;
  if (!listed ||
      !UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, given, sizeof given, NULL, NULL)) {
    gle = GetLastError();
    goto out;
  }
  STARTUPINFOEXW si;
  memset(&si, 0, sizeof si);
  si.StartupInfo.cb = sizeof si;
  si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  si.StartupInfo.hStdInput = nul;
  si.StartupInfo.hStdOutput = wr;
  si.StartupInfo.hStdError = nul;
  si.lpAttributeList = list;
  if (!CreateProcessW(wprog, wcmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT,
                      NULL, NULL, &si.StartupInfo, &pi)) {
    gle = GetLastError();
    goto out;
  }
  if (!AssignProcessToJobObject(job, pi.hProcess) || ResumeThread(pi.hThread) == (DWORD)-1) {
    gle = GetLastError();
    TerminateProcess(pi.hProcess, 1);
    goto out;
  }
  started = 1;
out:
  if (list) {
    if (listed) DeleteProcThreadAttributeList(list);
    free(list);
  }
  free(wprog);
  free(wcmd);
  if (wr) CloseHandle(wr);
  if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
  int32_t rc = -1;
  if (started) {
    // The end of the program itself is waited for, not that of the pipe: something it started may hold that open.
    // At most 64 KiB are read between two looks at the clock, so that one that never stops writing is ended in time.
    for (int ended = 0;;) {
      DWORD there = 0;
      int64_t taken = 0;
      while (taken < 65536 && PeekNamedPipe(rd, NULL, 0, NULL, &there, NULL) && there > 0) {
        char buf[4096];
        DWORD got = 0;
        if (!ReadFile(rd, buf, there < sizeof buf ? there : (DWORD)sizeof buf, &got, NULL) || got == 0) break;
        taken += got;
        int64_t room = out_cap - *out_len;
        int64_t keep = (int64_t)got < room ? (int64_t)got : room;
        if (keep > 0) {
          memcpy(out + *out_len, buf, (size_t)keep);
          *out_len += keep;
        }
      }
      if (ended) {
        DWORD code = 0;
        if (GetExitCodeProcess(pi.hProcess, &code)) *out_exit_code = (int32_t)code;
        rc = 0;
        break;
      }
      int64_t left = timeout_ms - (pion_updater_sys_mono_ms() - start);
      if (left <= 0) {
        win_set_err(err_buf, err_cap, "timed out");
        rc = 1;
        break;
      }
      DWORD nap = taken >= 65536 ? 0 : left < 10 ? (DWORD)left : 10;
      ended = WaitForSingleObject(pi.hProcess, nap) == WAIT_OBJECT_0;
    }
    (void)TerminateJobObject(job, 1);
    (void)WaitForSingleObject(pi.hProcess, 5000);
  } else if (err_buf && err_cap > 0) {
    snprintf(err_buf, (size_t)err_cap, "cannot start it (%lu)", (unsigned long)gle);
  }
  if (pi.hThread) CloseHandle(pi.hThread);
  if (pi.hProcess) CloseHandle(pi.hProcess);
  if (job) CloseHandle(job);
  if (rd) CloseHandle(rd);
  return rc;
}

static BOOL win_set_redirect_policy(HINTERNET request) {
  DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
  return WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof policy);
}

#ifdef PION_UPDATER_SYS_TESTING
int pion_updater_sys_test_win_redirect_policy(void) {
  HINTERNET session = WinHttpOpen(L"test", WINHTTP_ACCESS_TYPE_NO_PROXY, NULL, NULL, 0);
  HINTERNET connection = session ? WinHttpConnect(session, L"localhost", INTERNET_DEFAULT_HTTPS_PORT, 0) : NULL;
  HINTERNET request = connection ? WinHttpOpenRequest(connection, L"GET", L"/", NULL, NULL, NULL, WINHTTP_FLAG_SECURE) : NULL;
  DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS, size = sizeof policy;
  int ok = request && WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &policy, size) &&
           win_set_redirect_policy(request) &&
           WinHttpQueryOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &policy, &size) &&
           policy == WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
  if (request) WinHttpCloseHandle(request);
  if (connection) WinHttpCloseHandle(connection);
  if (session) WinHttpCloseHandle(session);
  return ok;
}
#endif

static int win_download_once(const wchar_t *wurl, const wchar_t *wpart, int64_t expected_size, const wchar_t *wagent, int *can_retry, char *err_buf, int64_t err_cap) {
  *can_retry = 0;
  URL_COMPONENTS uc;
  memset(&uc, 0, sizeof uc);
  uc.dwStructSize = sizeof uc;
  wchar_t host[256], path[2048];
  uc.lpszHostName = host;
  uc.dwHostNameLength = 256;
  uc.lpszUrlPath = path;
  uc.dwUrlPathLength = 2048;
  if (!WinHttpCrackUrl(wurl, 0, 0, &uc)) {
    win_set_err(err_buf, err_cap, "malformed URL");
    return -1;
  }
  WIN32_FILE_ATTRIBUTE_DATA fa;
  int64_t have = GetFileAttributesExW(wpart, GetFileExInfoStandard, &fa)
                     ? (int64_t)(((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow)
                     : 0;
  if (expected_size > 0 && have > expected_size) {
    DeleteFileW(wpart);
    have = 0;
  }
  if (expected_size > 0 && have == expected_size) return 0;

  HINTERNET s = WinHttpOpen(wagent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  HINTERNET c = s ? WinHttpConnect(s, host, uc.nPort, 0) : NULL;
  HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", path, NULL, WINHTTP_NO_REFERER,
                                       WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)
                  : NULL;
  int rc = -1;
  wchar_t range[64] = L"";
  if (have > 0) _snwprintf(range, 64, L"Range: bytes=%lld-", (long long)have);
  DWORD status = 0, sn = sizeof status;
  if (r && win_set_redirect_policy(r) &&
      WinHttpSendRequest(r, have > 0 ? range : WINHTTP_NO_ADDITIONAL_HEADERS,
                         have > 0 ? (DWORD)-1 : 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
      WinHttpReceiveResponse(r, NULL) &&
      WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                          WINHTTP_HEADER_NAME_BY_INDEX, &status, &sn, WINHTTP_NO_HEADER_INDEX)) {
    if (status == 416) {
      // HTTP 416 is only valid if we already hold the exact expected byte count; otherwise wipe stale .part and retry.
      if (expected_size > 0 && have == expected_size) {
        rc = 0;
      } else {
        DeleteFileW(wpart);
        *can_retry = 1;
        snprintf(err_buf, (size_t)err_cap, "HTTP 416 with size %lld != expected %lld",
                 (long long)have, (long long)expected_size);
      }
    } else if (status == 200 || status == 206) {
      if (status == 200 && have > 0) {
        DeleteFileW(wpart);
        have = 0;
      }
      HANDLE f = CreateFileW(wpart, FILE_APPEND_DATA, 0, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
      if (f != INVALID_HANDLE_VALUE) {
        unsigned char *buf = (unsigned char *)malloc(65536);
        if (buf) {
          DWORD n = 0;
          int write_ok = 1;
          while (WinHttpReadData(r, buf, 65536, &n) && n > 0) {
            DWORD put = 0;
            if (!WriteFile(f, buf, n, &put, NULL) || put != n) {
              write_ok = 0;
              break;
            }
            have += n;
          }
          free(buf);
          FlushFileBuffers(f);
          CloseHandle(f);
          if (write_ok && (expected_size <= 0 || have == expected_size)) {
            rc = 0;
          } else {
            *can_retry = 1;
            snprintf(err_buf, (size_t)err_cap, "downloaded %lld of %lld bytes",
                     (long long)have, (long long)expected_size);
          }
        } else {
          CloseHandle(f);
        }
      }
    } else {
      *can_retry = (status >= 500 || status == 408 || status == 429);
      snprintf(err_buf, (size_t)err_cap, "HTTP %lu", (unsigned long)status);
    }
  } else {
    *can_retry = 1;
    snprintf(err_buf, (size_t)err_cap, "WinHTTP request failed (%lu)", (unsigned long)GetLastError());
  }
  if (r) WinHttpCloseHandle(r);
  if (c) WinHttpCloseHandle(c);
  if (s) WinHttpCloseHandle(s);
  return rc;
}

int32_t pion_updater_sys_http_download(
    const char *url,
    const char *dest_path,
    int64_t expected_size,
    const char *user_agent,
    char *err_buf,
    int64_t err_cap) {
  if (!url || !*url || !dest_path || !*dest_path) {
    win_set_err(err_buf, err_cap, "invalid url or dest_path");
    return -1;
  }
  size_t dlen = strlen(dest_path);
  char *part8 = (char *)malloc(dlen + 6);
  if (!part8) return -1;
  snprintf(part8, dlen + 6, "%s.part", dest_path);
  wchar_t *wurl = utf8_to_wide(url);
  wchar_t *wpart = utf8_to_wide(part8);
  wchar_t *wagent = utf8_to_wide(user_agent && *user_agent ? user_agent : PION_UPDATER_SYS_DEFAULT_USER_AGENT);
  int failures = 0;
  int rc = -1;
  for (;;) {
    int64_t before = pion_updater_sys_file_size(part8);
    int retry = 0;
    rc = win_download_once(wurl, wpart, expected_size, wagent, &retry, err_buf, err_cap);
    if (rc == 0) break;
    if (!retry) break;
    if (pion_updater_sys_file_size(part8) > before) failures = 0;
    if (++failures >= 5) break;
    pion_updater_sys_sleep_ms((int64_t)(1000 << (failures - 1)));
  }
  if (rc == 0 && expected_size > 0) {
    int64_t got = pion_updater_sys_file_size(part8);
    if (got != expected_size) {
      DeleteFileW(wpart);
      snprintf(err_buf, (size_t)err_cap, "downloaded size %lld != expected %lld",
               (long long)got, (long long)expected_size);
      rc = -1;
    }
  }
  free(wurl);
  free(wpart);
  free(wagent);
  if (rc == 0) {
    rc = pion_updater_sys_rename(part8, dest_path);
    if (rc != 0) win_set_err(err_buf, err_cap, "failed to move downloaded file into place");
  }
  free(part8);
  return rc;
}

int32_t pion_updater_sys_same_volume(const char *path_a, const char *path_b) {
  if (!path_a || !path_b) return 0;
  char da = (path_a[0] >= 'a' && path_a[0] <= 'z') ? (char)(path_a[0] - 32) : path_a[0];
  char db = (path_b[0] >= 'a' && path_b[0] <= 'z') ? (char)(path_b[0] - 32) : path_b[0];
  return (path_a[1] == ':' && path_b[1] == ':' && da == db) ? 1 : 0;
}

int32_t pion_updater_sys_atomic_swap(const char *path_a, const char *path_b, char *err_buf, int64_t err_cap) {
  (void)path_a; (void)path_b;
  win_set_err(err_buf, err_cap, "Windows uses immutable versioned slots instead of directory swap");
  return -1;
}

int32_t pion_updater_sys_strip_quarantine(const char *path) { (void)path; return 0; }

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
    const char *staged_app, const char *target_app, int64_t expected_build,
    int64_t prev_build, int32_t require_signed, char *err_buf, int64_t err_cap) {
  (void)staged_app; (void)target_app; (void)expected_build; (void)prev_build; (void)require_signed;
  win_set_err(err_buf, err_cap, "mac bundle verification is only available on macOS");
  return -1;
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
  win_set_err(err_buf, err_cap, "mac open is only available on macOS");
  return -1;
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

#endif // _WIN32
