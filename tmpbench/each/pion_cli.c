/* pion_cli.c — CLI-only native host helpers linked exclusively into `pionc`
 * (and runtime tests), never into `libpionrt.a` so user binaries pay 0 bytes. */

/* `pion_cli_exec_env` capture mode 2 (a failing tool's output) keeps at most
 * this many bytes, plus one that marks the rest as dropped. Capture mode 4
 * (timed test child) keeps all bytes up to `PION_CLI_CAPTURE4_FULL` (`"F"` +
 * raw bytes), or on overflow returns `"T256"` + last 256 bytes + first
 * `PION_CLI_CAPTURE2_MAX + 1` bytes so a huge child never OOMs and its `-3`
 * timing trailer is never truncated. */
#define PION_CLI_CAPTURE2_MAX 8192
#define PION_CLI_CAPTURE4_TAIL 256
#define PION_CLI_CAPTURE4_FULL (PION_CLI_CAPTURE2_MAX + PION_CLI_CAPTURE4_TAIL + 1)
/* Capture mode 5 (shared test batch) is mode 3 with stderr kept in an
 * unlinked temporary file instead of the null device: its last
 * `PION_CLI_ERR_TAIL` bytes (cut at a UTF-8 boundary) follow stdout in the
 * returned buffer, then their length as 4 ASCII decimal digits. */
#define PION_CLI_ERR_TAIL 4096
/* Capture mode 6 (a failing tool's output that people see as well) is mode 2
 * with everything read, past the cap too, also written to this process's
 * stderr as it comes. `pion_cli_exec_env` alone takes it. */

#include <stddef.h>

static char *pion_cli_sha256_stream(void *file, int (*read_chunk)(void *, unsigned char *, size_t *));

/* Appends the mode-5 stderr tail and its 4-digit length to `buf` (`*len`
 * bytes, `*cap` allocated); a failed realloc frees `buf` and returns NULL. */
static unsigned char *pion_cli_err_tail_append(unsigned char *buf, size_t *len, size_t *cap,
                                               const unsigned char *tail, size_t tn);
static size_t pion_cli_err_tail_append_timeout(unsigned char *tail, size_t tn, long long timeout_ms);
static void pion_cli_echo_stderr(const unsigned char *data, size_t n);

#ifndef __APPLE__
void pion_cli_unwatch_parent(void) {}
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "pion_rt.h"
#include <windows.h>
#include <winioctl.h>
#include <direct.h>
#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef WC_ERR_INVALID_CHARS
#define WC_ERR_INVALID_CHARS 0x80
#endif
#ifndef ERROR_CANT_RESOLVE_FILENAME
#define ERROR_CANT_RESOLVE_FILENAME 1921
#endif
#ifndef IO_REPARSE_TAG_SYMLINK
#define IO_REPARSE_TAG_SYMLINK 0xA000000CL
#endif
#ifndef IO_REPARSE_TAG_MOUNT_POINT
#define IO_REPARSE_TAG_MOUNT_POINT 0xA0000003L
#endif
#ifndef MAXIMUM_REPARSE_DATA_BUFFER_SIZE
#define MAXIMUM_REPARSE_DATA_BUFFER_SIZE (16 * 1024)
#endif
#ifndef PROC_THREAD_ATTRIBUTE_JOB_LIST
#define PROC_THREAD_ATTRIBUTE_JOB_LIST 0x0002000D
#endif

static wchar_t *pion_cli_utf8_to_wide(const char *data, size_t len) {
    if (!data || len == 0 || len > (size_t)INT_MAX ||
        memchr(data, '\0', len) != NULL) {
        return NULL;
    }
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                   data, (int)len, NULL, 0);
    if (wlen <= 0) return NULL;
    wchar_t *wp = (wchar_t *)malloc(((size_t)wlen + 1) * sizeof(wchar_t));
    if (!wp) return NULL;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                            data, (int)len, wp, wlen) != wlen) {
        free(wp);
        return NULL;
    }
    wp[wlen] = L'\0';
    return wp;
}

static wchar_t *pion_cli_final_path(HANDLE h, wchar_t **src_out, DWORD *slen_out) {
    DWORD cap = 260;
    wchar_t *wbuf = NULL;
    DWORD n = 0;
    for (;;) {
        wchar_t *nb = (wchar_t *)realloc(wbuf, (size_t)cap * sizeof(wchar_t));
        if (!nb) { free(wbuf); return NULL; }
        wbuf = nb;
        n = GetFinalPathNameByHandleW(h, wbuf, cap, FILE_NAME_NORMALIZED);
        if (n == 0) { free(wbuf); return NULL; }
        if (n < cap) break;
        if (n > (1u << 20)) { free(wbuf); return NULL; }
        cap = n + 1;
    }
    wchar_t *src = wbuf;
    DWORD slen = n;
    if (slen >= 8 && memcmp(src, L"\\\\?\\UNC\\", 8 * sizeof(wchar_t)) == 0) {
        src += 6;
        slen -= 6;
        src[0] = L'\\';
    } else if (slen >= 4 && memcmp(src, L"\\\\?\\", 4 * sizeof(wchar_t)) == 0) {
        src += 4;
        slen -= 4;
    }
    if (slen == 0 || slen > (DWORD)INT_MAX) { free(wbuf); return NULL; }
    *src_out = src;
    *slen_out = slen;
    return wbuf;
}

static char *pion_cli_wide_to_cstr(const wchar_t *src, DWORD slen) {
    if (slen == 0 || slen > (DWORD)INT_MAX) return NULL;
    int u8len = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                                    src, (int)slen, NULL, 0, NULL, NULL);
    if (u8len <= 0) return NULL;
    char *u8buf = (char *)malloc((size_t)u8len + 1);
    if (!u8buf) return NULL;
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                            src, (int)slen, u8buf, u8len, NULL, NULL) != u8len) {
        free(u8buf);
        return NULL;
    }
    u8buf[u8len] = '\0';
    return u8buf;
}

char *pion_fs_canon_path(const char *path) {
    if (!path || path[0] == '\0') return NULL;
    wchar_t *wp = pion_cli_utf8_to_wide(path, strlen(path));
    if (!wp) return NULL;
    DWORD fcap = GetFullPathNameW(wp, 0, NULL, NULL);
    if (fcap == 0 || fcap > (1u << 20)) { free(wp); return NULL; }
    wchar_t *full = (wchar_t *)malloc(((size_t)fcap + 1) * sizeof(wchar_t));
    if (!full) { free(wp); return NULL; }
    DWORD flen = GetFullPathNameW(wp, fcap, full, NULL);
    free(wp);
    if (flen == 0 || flen >= fcap) { free(full); return NULL; }
    full[flen] = L'\0';
    DWORD cut = flen;
    char *out = NULL;
    for (;;) {
        wchar_t saved = full[cut];
        full[cut] = L'\0';
        HANDLE h = CreateFileW(full, 0,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            full[cut] = saved;
            wchar_t *src = NULL;
            DWORD slen = 0;
            wchar_t *wbuf = pion_cli_final_path(h, &src, &slen);
            CloseHandle(h);
            if (!wbuf) { free(full); return NULL; }
            DWORD tail_off = cut;
            while (tail_off < flen && full[tail_off] == L'\\') tail_off++;
            DWORD tail_len = flen - tail_off;
            if (tail_len == 0) {
                out = pion_cli_wide_to_cstr(src, slen);
            } else {
                int need_sep = (slen > 0 && src[slen - 1] != L'\\') ? 1 : 0;
                DWORD total = slen + (DWORD)need_sep + tail_len;
                wchar_t *comb = (wchar_t *)malloc((size_t)total * sizeof(wchar_t));
                if (comb) {
                    memcpy(comb, src, (size_t)slen * sizeof(wchar_t));
                    if (need_sep) comb[slen] = L'\\';
                    memcpy(comb + slen + need_sep, full + tail_off, (size_t)tail_len * sizeof(wchar_t));
                    out = pion_cli_wide_to_cstr(comb, total);
                    free(comb);
                }
            }
            free(wbuf);
            free(full);
            return out;
        }
        DWORD gle = GetLastError();
        DWORD attr = GetFileAttributesW(full);
        full[cut] = saved;
        if (gle == ERROR_CANT_RESOLVE_FILENAME) { free(full); return NULL; }
        /* Reject dangling reparse points (symlink/junction whose target does not exist). */
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
            free(full);
            return NULL;
        }
        if (cut == 0 || (cut == 3 && full[1] == L':' && full[2] == L'\\')) break;
        DWORD prev = cut;
        while (prev > 0 && full[prev - 1] == L'\\') prev--;
        while (prev > 0 && full[prev - 1] != L'\\') prev--;
        if (prev == 0) break;
        if (prev == 3 && full[1] == L':' && full[2] == L'\\') {
            cut = 3;
        } else {
            cut = prev - 1;
            if (cut == 2 && full[1] == L':') cut = 3;
            else if (cut == 0) break;
        }
    }
    out = pion_cli_wide_to_cstr(full, flen);
    free(full);
    return out;
}

/* Exclusive single-directory create (no shell, no parents): 0 if this call
 * created `path`, -1 if it already exists or cannot be created. */
int32_t pion_fs_mkdir_excl(const char *path) {
    wchar_t *wp = path ? pion_cli_utf8_to_wide(path, strlen(path)) : NULL;
    int32_t rc = (wp && _wmkdir(wp) == 0) ? 0 : -1;
    free(wp);
    return rc;
}

/* Like pion_fs_mkdir_excl, but tells a taken name apart: 0 if this call
 * created `path`, 1 if something already exists there
 * (ERROR_ALREADY_EXISTS), -1 on any other failure (NULL / empty / invalid
 * UTF-8 path, missing parent, access denied, ...). */
int32_t pion_fs_mkdir_excl_status(const char *path) {
    if (!path || !*path) return -1;
    wchar_t *wp = pion_cli_utf8_to_wide(path, strlen(path));
    if (!wp) return -1;
    int32_t rc = 0;
    if (!CreateDirectoryW(wp, NULL)) {
        rc = GetLastError() == ERROR_ALREADY_EXISTS ? 1 : -1;
    }
    free(wp);
    return rc;
}

/* Single empty-directory remove (no shell): 0 on success, -1 on error. */
int32_t pion_fs_rmdir(const char *path) {
    wchar_t *wp = path ? pion_cli_utf8_to_wide(path, strlen(path)) : NULL;
    int32_t rc = (wp && _wrmdir(wp) == 0) ? 0 : -1;
    free(wp);
    return rc;
}

/* Non-blocking exclusive lock on `path` (created if missing, never removed):
 * a handle >= 0, or -1 when another process holds it. The kernel drops the
 * lock when the holder exits or is killed. */
int64_t pion_fs_trylock(const char *path) {
    wchar_t *wp = path ? pion_cli_utf8_to_wide(path, strlen(path)) : NULL;
    HANDLE h = wp ? CreateFileW(wp, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL)
                  : INVALID_HANDLE_VALUE;
    free(wp);
    if (h == INVALID_HANDLE_VALUE) return -1;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    if (!LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov)) {
        CloseHandle(h);
        return -1;
    }
    return (int64_t)(uintptr_t)h & INT64_MAX;
}

/* Blocking exclusive lock on `path` (created if missing, never removed):
 * waits until no other holder remains; a handle >= 0, or -1 on error.
 * Released with pion_fs_unlock. */
int64_t pion_fs_lock(const char *path) {
    wchar_t *wp = path ? pion_cli_utf8_to_wide(path, strlen(path)) : NULL;
    HANDLE h = wp ? CreateFileW(wp, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL)
                  : INVALID_HANDLE_VALUE;
    free(wp);
    if (h == INVALID_HANDLE_VALUE) return -1;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    if (!LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &ov)) {
        CloseHandle(h);
        return -1;
    }
    return (int64_t)(uintptr_t)h & INT64_MAX;
}

/* Releases a `pion_fs_trylock` / `pion_fs_lock` handle (the lock file stays). */
void pion_fs_unlock(int64_t handle) {
    if (handle < 0) return;
    HANDLE h = (HANDLE)(uintptr_t)handle;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    UnlockFileEx(h, 0, 1, 0, &ov);
    CloseHandle(h);
}

/* This process's id (unique among live processes; `pionc` temp-file names). */
int64_t pion_cli_getpid(void) {
    return (int64_t)GetCurrentProcessId();
}

int64_t pion_cli_getppid(void) {
    return 0;
}

/* Process-wide monotonically increasing sequence (0, 1, 2, ...), safe across
 * threads: every call returns a value no other call in this process got. */
int64_t pion_cli_next_seq(void) {
    static volatile LONG64 s_seq = 0;
    return (int64_t)(InterlockedIncrement64(&s_seq) - 1);
}

/* 1 on a Windows host build of pionc (host path rules), else 0. */
int32_t pion_cli_is_windows(void) {
#if defined(_M_ARM64) || defined(__aarch64__)
    return 2; /* Windows on ARM64: pionc's native target is arm64_win */
#else
    return 1;
#endif
}

/* No uname(2) on Windows: NULL makes the caller run `uname -sm` (MSYS). */
char *pion_cli_uname_sm(void) {
    return NULL;
}

/* Compile-time Linux host architecture of this pionc build (0 on non-Linux):
 * 1 = amd64_sysv, 2 = arm64, 3 = rv64. */
int32_t pion_cli_linux_host_arch(void) {
    return 0;
}

int32_t pion_cli_cpu_count(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    DWORD n = si.dwNumberOfProcessors;
    if (n < 1) return 1;
    if (n > 1024) return 1024;
    return (int32_t)n;
}

int32_t pion_cli_pid_alive(int64_t pid) {
    if (pid <= 0 || pid > (int64_t)UINT32_MAX) return 0;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!h) {
        return GetLastError() == ERROR_INVALID_PARAMETER ? 0 : 1;
    }
    DWORD code = 0;
    BOOL ok = GetExitCodeProcess(h, &code);
    CloseHandle(h);
    if (!ok) return 1; /* conservative: query failure never means dead */
    return code == STILL_ACTIVE ? 1 : 0;
}

static DWORD WINAPI pion_cli_win_parent_watch_thread(LPVOID arg) {
    HANDLE h = (HANDLE)arg;
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
    TerminateProcess(GetCurrentProcess(), 1);
    return 0;
}

int32_t pion_cli_watch_parent(int64_t expected_ppid) {
    if (expected_ppid <= 0 || expected_ppid > (int64_t)UINT32_MAX) return -1;
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)expected_ppid);
    if (!h) {
        if (GetLastError() == ERROR_INVALID_PARAMETER) {
            TerminateProcess(GetCurrentProcess(), 1);
        }
        return -1;
    }
    HANDLE th = CreateThread(NULL, 0, pion_cli_win_parent_watch_thread, (LPVOID)h, 0, NULL);
    if (!th) {
        CloseHandle(h);
        return -1;
    }
    CloseHandle(th);
    return 0;
}

static wchar_t *pion_cli_win_self_exe_wide(DWORD *len_out) {
    DWORD cap = 260;
    wchar_t *wbuf = NULL;
    for (;;) {
        wchar_t *nb = (wchar_t *)realloc(wbuf, (size_t)cap * sizeof(wchar_t));
        if (!nb) { free(wbuf); return NULL; }
        wbuf = nb;
        SetLastError(0);
        DWORD n = GetModuleFileNameW(NULL, wbuf, cap);
        if (n == 0) { free(wbuf); return NULL; }
        if (n < cap && GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
            wbuf[n] = L'\0';
            if (len_out) *len_out = n;
            return wbuf;
        }
        if (cap >= (1u << 20)) { free(wbuf); return NULL; }
        cap *= 2;
    }
}

char *pion_cli_self_exe_path(void) {
    DWORD n = 0;
    wchar_t *wbuf = pion_cli_win_self_exe_wide(&n);
    if (!wbuf) return NULL;
    char *out = pion_cli_wide_to_cstr(wbuf, n);
    free(wbuf);
    return out;
}

static int pion_cli_read_image(void *file, uint8_t *buf, size_t *n) {
    DWORD got;
    if (!ReadFile(file, buf, (DWORD)*n, &got, NULL)) return 0;
    *n = got;
    return 1;
}

static char *pion_cli_compute_image_id(void) {
    HMODULE mod = GetModuleHandleW(NULL);
    if (!mod) return NULL;
    const uint8_t *base = (const uint8_t *)mod;
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0) return NULL;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(base + (size_t)dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return NULL;
    uint32_t ts = (uint32_t)nt->FileHeader.TimeDateStamp;
    uint32_t sz = (uint32_t)nt->OptionalHeader.SizeOfImage;
    uint32_t cs = (uint32_t)nt->OptionalHeader.CheckSum;
    char buf[160];
    int pos = snprintf(buf, sizeof(buf), "pe-img:%08lx:%08lx:%08lx",
                       (unsigned long)ts, (unsigned long)sz, (unsigned long)cs);
    if (pos <= 0 || (size_t)pos >= sizeof(buf)) return NULL;
    int has_cv = 0;
    const IMAGE_DATA_DIRECTORY *dd =
        &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    if (dd->VirtualAddress > 0 && dd->Size >= sizeof(IMAGE_DEBUG_DIRECTORY) &&
        dd->VirtualAddress < sz && dd->Size <= sz - dd->VirtualAddress) {
        size_t count = dd->Size / sizeof(IMAGE_DEBUG_DIRECTORY);
        const IMAGE_DEBUG_DIRECTORY *dirs =
            (const IMAGE_DEBUG_DIRECTORY *)(base + dd->VirtualAddress);
        static const char hex[] = "0123456789abcdef";
        for (size_t i = 0; i < count; i++) {
            if (dirs[i].Type == IMAGE_DEBUG_TYPE_CODEVIEW &&
                dirs[i].AddressOfRawData > 0 &&
                dirs[i].SizeOfData >= 24 &&
                dirs[i].AddressOfRawData < sz &&
                dirs[i].SizeOfData <= sz - dirs[i].AddressOfRawData) {
                const uint8_t *cv = base + dirs[i].AddressOfRawData;
                if (cv[0] == 'R' && cv[1] == 'S' && cv[2] == 'D' && cv[3] == 'S') {
                    uint32_t age = 0;
                    memcpy(&age, cv + 20, 4);
                    char ghex[33];
                    for (int b = 0; b < 16; b++) {
                        ghex[b * 2] = hex[(cv[4 + b] >> 4) & 15u];
                        ghex[b * 2 + 1] = hex[cv[4 + b] & 15u];
                    }
                    ghex[32] = '\0';
                    int extra = snprintf(buf + pos, sizeof(buf) - (size_t)pos,
                                         ":cv:%s-%08lx", ghex, (unsigned long)age);
                    if (extra > 0 && (size_t)(pos + extra) < sizeof(buf)) {
                        pos += extra;
                        has_cv = 1;
                    }
                    break;
                }
            }
        }
    }
    if (!has_cv) {
        DWORD wlen = 0;
        wchar_t *wexe = pion_cli_win_self_exe_wide(&wlen);
        if (wexe) {
            WIN32_FILE_ATTRIBUTE_DATA fad;
            HANDLE file = CreateFileW(wexe, GENERIC_READ,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      NULL, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
            char *hash = NULL;
            if (file != INVALID_HANDLE_VALUE) {
                hash = pion_cli_sha256_stream(file, pion_cli_read_image);
                CloseHandle(file);
            }
            if (hash) {
                int extra = snprintf(buf + pos, sizeof(buf) - (size_t)pos, ":sha256:%s", hash);
                free(hash);
                if (extra <= 0 || (size_t)(pos + extra) >= sizeof(buf)) {
                    free(wexe);
                    return NULL;
                }
                pos += extra;
            } else if (GetFileAttributesExW(wexe, GetFileExInfoStandard, &fad)) {
                unsigned long long fsz =
                    (((unsigned long long)fad.nFileSizeHigh) << 32) |
                    (unsigned long long)fad.nFileSizeLow;
                int extra = snprintf(buf + pos, sizeof(buf) - (size_t)pos,
                                     ":stat:%llx:%lx:%lx",
                                     fsz,
                                     (unsigned long)fad.ftLastWriteTime.dwHighDateTime,
                                     (unsigned long)fad.ftLastWriteTime.dwLowDateTime);
                if (extra > 0 && (size_t)(pos + extra) < sizeof(buf)) {
                    pos += extra;
                }
            }
            free(wexe);
        }
    }
    char *out = (char *)malloc((size_t)pos + 1);
    if (!out) return NULL;
    memcpy(out, buf, (size_t)pos + 1);
    return out;
}

char *pion_cli_self_image_id(void) {
    static volatile LONG s_state = 0; /* 0 = uninit, 1 = initing, 2 = ready */
    static char s_id[160];
    if (InterlockedCompareExchange(&s_state, 0, 0) != 2) {
        if (InterlockedCompareExchange(&s_state, 1, 0) == 0) {
            char *tmp = pion_cli_compute_image_id();
            if (tmp) {
                size_t n = strlen(tmp);
                if (n < sizeof(s_id)) memcpy(s_id, tmp, n + 1);
                free(tmp);
            }
            InterlockedExchange(&s_state, 2);
        } else {
            while (InterlockedCompareExchange(&s_state, 0, 0) != 2) {
                SwitchToThread();
            }
        }
    }
    if (s_id[0] == '\0') return NULL;
    size_t n = strlen(s_id);
    char *out = (char *)malloc(n + 1);
    if (out) memcpy(out, s_id, n + 1);
    return out;
}

/* Single-threaded async worker subprocess launcher & reaper (keeps parent
 * pionc in ST biased-RC mode without entering pion_enter_mt()). */
static HANDLE  g_ws_win_handles[64];
static int64_t g_ws_win_ids[64];
static int     g_ws_win_count = 0;
static int64_t g_ws_win_next_id = 1;
static int32_t g_ws_win_last_rc = -1;

static int pion_cli_win_append_quoted(wchar_t **buf, size_t *len, size_t *cap, const wchar_t *arg) {
    size_t alen = wcslen(arg);
    size_t need = *len + alen * 2 + 4;
    if (need > *cap) {
        size_t ncap = (*cap ? *cap * 2 : 256);
        while (ncap < need) ncap *= 2;
        wchar_t *nb = (wchar_t *)realloc(*buf, ncap * sizeof(wchar_t));
        if (!nb) return -1;
        *buf = nb;
        *cap = ncap;
    }
    if (*len > 0) (*buf)[(*len)++] = L' ';
    (*buf)[(*len)++] = L'"';
    size_t bs = 0;
    for (size_t i = 0; i < alen; i++) {
        wchar_t c = arg[i];
        if (c == L'\\') {
            bs++;
        } else if (c == L'"') {
            for (size_t k = 0; k < bs * 2 + 1; k++) (*buf)[(*len)++] = L'\\';
            (*buf)[(*len)++] = L'"';
            bs = 0;
        } else {
            for (size_t k = 0; k < bs; k++) (*buf)[(*len)++] = L'\\';
            bs = 0;
            (*buf)[(*len)++] = c;
        }
    }
    for (size_t k = 0; k < bs * 2; k++) (*buf)[(*len)++] = L'\\';
    (*buf)[(*len)++] = L'"';
    (*buf)[*len] = L'\0';
    return 0;
}

/* `pion_cli_exec_env`: see the POSIX definition for the contract. */
static SRWLOCK g_cli_exec_env_lock = SRWLOCK_INIT;

static int pion_cli_env_key_eq_ci(const wchar_t *a, size_t alen, const wchar_t *b, size_t blen) {
    if (alen != blen) return 0;
    for (size_t i = 0; i < alen; i++) {
        wchar_t x = a[i], y = b[i];
        if (x >= L'a' && x <= L'z') x = (wchar_t)(x - 32);
        if (y >= L'a' && y <= L'z') y = (wchar_t)(y - 32);
        if (x != y) return 0;
    }
    return 1;
}

static size_t pion_cli_env_key_len(const wchar_t *e) {
    /* `=C:=C:\x` style drive entries keep their leading `=` in the key. */
    const wchar_t *eq = wcschr(e + (e[0] == L'=' ? 1 : 0), L'=');
    return eq ? (size_t)(eq - e) : wcslen(e);
}

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
    uint8_t tail[PION_CLI_CAPTURE4_TAIL];
    size_t tail_pos;
    int truncated;
} PionCliCap4;

static void pion_cli_cap4_tail_push(PionCliCap4 *c, const uint8_t *data, size_t n);
static int pion_cli_cap4_feed(PionCliCap4 *c, const uint8_t *data, size_t n);
static uint8_t *pion_cli_cap4_finish(PionCliCap4 *c, size_t *out_len);

typedef struct {
    HANDLE h;
    const char *data;
    size_t len;
} PionCliWinStdinWriter;

static DWORD WINAPI pion_cli_win_stdin_thread(LPVOID arg) {
    PionCliWinStdinWriter *w = (PionCliWinStdinWriter *)arg;
    size_t off = 0;
    while (off < w->len) {
        DWORD chunk = (w->len - off > 65536u) ? 65536u : (DWORD)(w->len - off);
        DWORD wrote = 0;
        if (!WriteFile(w->h, w->data + off, chunk, &wrote, NULL) || wrote == 0) {
            break;
        }
        off += (size_t)wrote;
    }
    CloseHandle(w->h);
    return 0;
}

typedef struct {
    HANDLE done_ev;
    HANDLE job;
    HANDLE proc;
    DWORD timeout_ms;
    volatile LONG timed_out;
} PionCliWinWatchdog;

static DWORD WINAPI pion_cli_win_timeout_thread(LPVOID arg) {
    PionCliWinWatchdog *wd = (PionCliWinWatchdog *)arg;
    if (WaitForSingleObject(wd->done_ev, wd->timeout_ms) == WAIT_TIMEOUT) {
        InterlockedExchange(&wd->timed_out, 1);
        if (wd->job) {
            (void)TerminateJobObject(wd->job, 124);
        } else {
            (void)TerminateProcess(wd->proc, 124);
        }
    }
    return 0;
}

static wchar_t *pion_cli_win_dup_wide(const wchar_t *s) {
    if (!s) return NULL;
    size_t bytes = (wcslen(s) + 1) * sizeof(wchar_t);
    wchar_t *copy = (wchar_t *)malloc(bytes);
    if (copy) memcpy(copy, s, bytes);
    return copy;
}

/* Builds a PROC_THREAD_ATTRIBUTE_LIST with optional HANDLE_LIST and JOB_LIST.
 * When `job_ptr` is non-NULL, *out_job_in_list is set to 1 iff
 * PROC_THREAD_ATTRIBUTE_JOB_LIST was attached so CreateProcessW binds the
 * child atomically without CREATE_SUSPENDED. If attaching JOB_LIST fails
 * (older Windows), we rebuild with HANDLE_LIST alone so the caller falls back
 * to CREATE_SUSPENDED + immediate AssignProcessToJobObject + ResumeThread. */
static LPPROC_THREAD_ATTRIBUTE_LIST pion_cli_win_build_attr_list(
    HANDLE *list, DWORD n, HANDLE *job_ptr, int *out_job_in_list, int *out_inherit) {
    *out_job_in_list = 0;
    *out_inherit = 0;
    DWORD count = (n > 0 ? 1u : 0u) + (job_ptr ? 1u : 0u);
    if (count == 0) return NULL;
    SIZE_T asz = 0;
    (void)InitializeProcThreadAttributeList(NULL, count, 0, &asz);
    LPPROC_THREAD_ATTRIBUTE_LIST al = asz > 0 ? (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(asz) : NULL;
    if (!al || !InitializeProcThreadAttributeList(al, count, 0, &asz)) {
        free(al);
        return NULL;
    }
    if (n > 0) {
        if (UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list,
                                      (SIZE_T)n * sizeof(HANDLE), NULL, NULL)) {
            *out_inherit = 1;
        } else {
            DeleteProcThreadAttributeList(al);
            free(al);
            if (!job_ptr) return NULL;
            return pion_cli_win_build_attr_list(NULL, 0, job_ptr, out_job_in_list, out_inherit);
        }
    }
    if (job_ptr) {
        if (UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST,
                                      job_ptr, sizeof(HANDLE), NULL, NULL)) {
            *out_job_in_list = 1;
        } else {
            DeleteProcThreadAttributeList(al);
            free(al);
            if (n == 0) return NULL;
            return pion_cli_win_build_attr_list(list, n, NULL, out_job_in_list, out_inherit);
        }
    }
    return al;
}

static uint8_t *pion_cli_exec_core_win(const char *argv_blob, int64_t argv_len, const char *env_blob, int64_t env_len,
                                       const char *stdin_data, int64_t stdin_len, int use_stdin_pipe,
                                       int32_t capture, int64_t timeout_ms, int32_t *exit_code_out, int64_t *out_len) {
    if (exit_code_out) *exit_code_out = 127;
    if (out_len) *out_len = 0;
    if (!argv_blob || argv_len <= 0 || argv_blob[argv_len - 1] != '\0') return NULL;
    if (stdin_len < 0) stdin_len = 0;
    if (stdin_len > 0 && !stdin_data) return NULL;
    const int echo = capture == 6;
    if (echo) capture = 2;
    /* Command line: every NUL-terminated argv item quoted. */
    wchar_t *cmd = NULL;
    size_t clen = 0, ccap = 0;
    for (int64_t i = 0; i < argv_len;) {
        size_t n = strlen(argv_blob + i);
        wchar_t *wa = n == 0 ? (wchar_t *)calloc(1, sizeof(wchar_t)) : pion_cli_utf8_to_wide(argv_blob + i, n);
        if (!wa || pion_cli_win_append_quoted(&cmd, &clen, &ccap, wa) != 0) {
            free(wa);
            free(cmd);
            return NULL;
        }
        free(wa);
        i += (int64_t)n + 1;
    }
    if (!cmd) return NULL;
    /* Edits: `K=V` sets, `K` unsets (any number). */
    int max_edits = 0;
    for (int64_t i = 0; env_blob && i < env_len; i++) {
        if (env_blob[i] == '\0') max_edits++;
    }
    wchar_t **edits = (wchar_t **)calloc((size_t)max_edits + 1, sizeof(wchar_t *));
    if (!edits) {
        free(cmd);
        return NULL;
    }
    int n_edits = 0;
    for (int64_t i = 0; env_blob && i < env_len && n_edits < max_edits;) {
        size_t n = strnlen(env_blob + i, (size_t)(env_len - i));
        if (n > 0) {
            wchar_t *we = pion_cli_utf8_to_wide(env_blob + i, n);
            if (!we) {
                for (int k = 0; k < n_edits; k++) free(edits[k]);
                free(edits);
                free(cmd);
                return NULL;
            }
            edits[n_edits++] = we;
        }
        i += (int64_t)n + 1;
    }
    wchar_t *cur = GetEnvironmentStringsW();
    size_t blen = 0, bcap = 4096;
    wchar_t *block = (wchar_t *)malloc(bcap * sizeof(wchar_t));
    int ok_block = block != NULL;
    for (int pass = 0; pass < 2 && ok_block; pass++) {
        const wchar_t *e = cur;
        int ei = 0;
        while (ok_block) {
            const wchar_t *item = NULL;
            if (pass == 0) {
                if (!e || !*e) break;
                item = e;
                e += wcslen(e) + 1;
                size_t kl = pion_cli_env_key_len(item);
                int drop = 0;
                for (int k = 0; k < n_edits && !drop; k++) {
                    drop = pion_cli_env_key_eq_ci(item, kl, edits[k], pion_cli_env_key_len(edits[k]));
                }
                if (drop) continue;
            } else {
                if (ei >= n_edits) break;
                item = edits[ei++];
                if (!wcschr(item, L'=')) continue;
            }
            size_t il = wcslen(item);
            if (blen + il + 2 > bcap) {
                while (blen + il + 2 > bcap) bcap *= 2;
                wchar_t *nb = (wchar_t *)realloc(block, bcap * sizeof(wchar_t));
                if (!nb) { ok_block = 0; break; }
                block = nb;
            }
            memcpy(block + blen, item, il * sizeof(wchar_t));
            blen += il;
            block[blen++] = L'\0';
        }
    }
    if (cur) FreeEnvironmentStringsW(cur);
    for (int k = 0; k < n_edits; k++) free(edits[k]);
    free(edits);
    if (!ok_block) {
        free(block);
        free(cmd);
        return NULL;
    }
    if (blen == 0) block[blen++] = L'\0';
    block[blen++] = L'\0';

    HANDLE job = NULL;
    wchar_t *cmd_retry = NULL;
    if (timeout_ms > 0) {
        job = CreateJobObjectW(NULL, NULL);
        if (job) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
            memset(&li, 0, sizeof(li));
            li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, (DWORD)sizeof(li))) {
                CloseHandle(job);
                job = NULL;
            }
        }
        if (job) {
            /* CreateProcessW may modify lpCommandLine in place; keep an
             * unmodified copy for the JOB_LIST fallback retry. */
            cmd_retry = pion_cli_win_dup_wide(cmd);
            if (!cmd_retry) {
                CloseHandle(job);
                free(block);
                free(cmd);
                return NULL;
            }
        }
    }

    SECURITY_ATTRIBUTES sa = { (DWORD)sizeof(sa), NULL, TRUE };
    HANDLE rd = NULL, wr = NULL;
    HANDLE in_rd = NULL, in_wr = NULL;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));
    BOOL ok = FALSE;
    int resume_failed = 0;
    AcquireSRWLockExclusive(&g_cli_exec_env_lock);
    /* Inheritable handles live only inside this lock and reach the child
     * through an explicit handle list, so concurrent spawns never leak them. */
    HANDLE h_in = INVALID_HANDLE_VALUE;
    BOOL in_ok = TRUE;
    if (use_stdin_pipe) {
        in_ok = CreatePipe(&in_rd, &in_wr, &sa, 0);
        if (in_ok) {
            SetHandleInformation(in_wr, HANDLE_FLAG_INHERIT, 0);
            h_in = in_rd;
        }
    } else {
        h_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        in_ok = (h_in != INVALID_HANDLE_VALUE);
    }
    HANDLE err_file = INVALID_HANDLE_VALUE;
    if (capture == 5) {
        wchar_t tdir[MAX_PATH + 1];
        wchar_t tname[MAX_PATH + 1];
        DWORD tl = GetTempPathW(MAX_PATH + 1, tdir);
        if (tl > 0 && tl <= MAX_PATH && GetTempFileNameW(tdir, L"pte", 0, tname) != 0) {
            err_file = CreateFileW(tname, GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
            if (err_file == INVALID_HANDLE_VALUE) (void)DeleteFileW(tname);
        }
    }
    /* Mode 5 falls back to mode 3 (no stderr tail) without a temporary file. */
    HANDLE nul_err = capture == 3 || (capture == 5 && err_file == INVALID_HANDLE_VALUE)
        ? CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL)
        : NULL;
    BOOL piped = !capture || CreatePipe(&rd, &wr, &sa, 0);
    if (piped && capture) SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    if (piped && in_ok && ((capture != 3 && capture != 5) || nul_err != INVALID_HANDLE_VALUE)) {
        HANDLE h_out = capture ? wr : GetStdHandle(STD_OUTPUT_HANDLE);
        HANDLE h_err = (capture == 2 || capture == 4 || capture == 7) ? wr
            : capture == 5 && err_file != INVALID_HANDLE_VALUE ? err_file
            : (capture == 3 || capture == 5) ? nul_err : GetStdHandle(STD_ERROR_HANDLE);
        STARTUPINFOEXW siex;
        memset(&siex, 0, sizeof(siex));
        siex.StartupInfo.cb = (DWORD)sizeof(STARTUPINFOW);
        siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        siex.StartupInfo.hStdInput = h_in;
        siex.StartupInfo.hStdOutput = h_out;
        siex.StartupInfo.hStdError = h_err;
        HANDLE raw[3] = { h_in, h_out, h_err };
        HANDLE list[3];
        DWORD n = 0;
        for (int i = 0; i < 3; i++) {
            DWORD fl = 0;
            HANDLE h = raw[i];
            if (!h || h == INVALID_HANDLE_VALUE || !GetHandleInformation(h, &fl) || !(fl & HANDLE_FLAG_INHERIT)) continue;
            DWORD j = 0;
            while (j < n && list[j] != h) j++;
            if (j == n) list[n++] = h;
        }
        DWORD flags = CREATE_UNICODE_ENVIRONMENT;
        int job_in_list = 0;
        int inherit = 0;
        LPPROC_THREAD_ATTRIBUTE_LIST al =
            pion_cli_win_build_attr_list(list, n, job ? &job : NULL, &job_in_list, &inherit);
        if (al) {
            siex.StartupInfo.cb = (DWORD)sizeof(siex);
            siex.lpAttributeList = al;
            flags |= EXTENDED_STARTUPINFO_PRESENT;
        }
        int need_suspend = (job != NULL && !job_in_list);
        int tried_suspended = 0;
        ok = CreateProcessW(NULL, cmd, NULL, NULL, inherit ? TRUE : FALSE,
                            flags | (need_suspend ? CREATE_SUSPENDED : 0),
                            block, NULL, &siex.StartupInfo, &pi);
        if (ok) {
            tried_suspended = need_suspend;
        } else if (job_in_list) {
            DWORD ce = GetLastError();
            if (ce == ERROR_NOT_SUPPORTED || ce == ERROR_INVALID_PARAMETER || ce == ERROR_ACCESS_DENIED) {
                /* Keep `job` and retry once with the unmodified command line
                 * copy, no JOB_LIST, and CREATE_SUSPENDED + immediate assign
                 * so a transient/unexpected ACCESS_DENIED does not weaken
                 * containment to no job; only AssignProcessToJobObject failure
                 * drops `job`. */
                if (al) {
                    DeleteProcThreadAttributeList(al);
                    free(al);
                    al = NULL;
                }
                int unused_job_in_list = 0;
                al = pion_cli_win_build_attr_list(list, n, NULL, &unused_job_in_list, &inherit);
                siex.lpAttributeList = al;
                siex.StartupInfo.cb = al ? (DWORD)sizeof(siex) : (DWORD)sizeof(STARTUPINFOW);
                flags = CREATE_UNICODE_ENVIRONMENT | (al ? EXTENDED_STARTUPINFO_PRESENT : 0);
                ok = CreateProcessW(NULL, cmd_retry ? cmd_retry : cmd, NULL, NULL,
                                    inherit ? TRUE : FALSE,
                                    flags | CREATE_SUSPENDED,
                                    block, NULL, &siex.StartupInfo, &pi);
                tried_suspended = ok ? 1 : 0;
            }
        }
        if (ok && job && tried_suspended) {
            /* Fallback (UpdateProcThreadAttribute or CreateProcessW rejected
             * JOB_LIST): assign immediately with no intervening
             * free/CloseHandle/unlock. */
            if (!AssignProcessToJobObject(job, pi.hProcess)) {
                CloseHandle(job);
                job = NULL;
            }
            if (ResumeThread(pi.hThread) == (DWORD)-1) {
                resume_failed = 1;
                if (job) {
                    (void)TerminateJobObject(job, 1);
                } else {
                    (void)TerminateProcess(pi.hProcess, 1);
                }
            }
        }
        if (al) {
            DeleteProcThreadAttributeList(al);
            free(al);
        }
    }
    if (wr) CloseHandle(wr);
    if (nul_err && nul_err != INVALID_HANDLE_VALUE) CloseHandle(nul_err);
    if (use_stdin_pipe) {
        if (in_rd) CloseHandle(in_rd);
    } else if (h_in != INVALID_HANDLE_VALUE) {
        CloseHandle(h_in);
    }
    ReleaseSRWLockExclusive(&g_cli_exec_env_lock);
    free(cmd_retry);
    free(cmd);
    free(block);
    if (resume_failed) {
        (void)WaitForSingleObject(pi.hProcess, INFINITE);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    if (!ok || resume_failed) {
        if (job) CloseHandle(job);
        if (in_wr) CloseHandle(in_wr);
        if (rd) CloseHandle(rd);
        if (err_file != INVALID_HANDLE_VALUE) CloseHandle(err_file);
        return NULL;
    }
    HANDLE wd_th = NULL;
    PionCliWinWatchdog wd;
    memset(&wd, 0, sizeof(wd));
    if (timeout_ms > 0) {
        wd.done_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (wd.done_ev) {
            wd.job = job;
            wd.proc = pi.hProcess;
            wd.timeout_ms = timeout_ms > (int64_t)(INFINITE - 1) ? (DWORD)(INFINITE - 1) : (DWORD)timeout_ms;
            wd.timed_out = 0;
            wd_th = CreateThread(NULL, 0, pion_cli_win_timeout_thread, &wd, 0, NULL);
            if (!wd_th) {
                CloseHandle(wd.done_ev);
                wd.done_ev = NULL;
            }
        }
    }
    HANDLE writer_th = NULL;
    PionCliWinStdinWriter wctx;
    if (use_stdin_pipe && in_wr) {
        if (stdin_len > 0) {
            wctx.h = in_wr;
            wctx.data = stdin_data;
            wctx.len = (size_t)stdin_len;
            writer_th = CreateThread(NULL, 0, pion_cli_win_stdin_thread, &wctx, 0, NULL);
            if (!writer_th) {
                /* Fail-open: never block synchronously writing stdin while stdout
                 * is unread (would deadlock when both pipes fill). */
                CloseHandle(in_wr);
            }
            in_wr = NULL;
        } else {
            CloseHandle(in_wr);
            in_wr = NULL;
        }
    }
    uint8_t *buf = NULL;
    size_t len = 0;
    if (capture == 4) {
        PionCliCap4 c4;
        memset(&c4, 0, sizeof(c4));
        int ok4 = 1;
        while (ok4) {
            uint8_t chunk[4096];
            DWORD got = 0;
            if (!ReadFile(rd, chunk, (DWORD)sizeof(chunk), &got, NULL) || got == 0) break;
            ok4 = pion_cli_cap4_feed(&c4, chunk, (size_t)got);
        }
        CloseHandle(rd);
        if (ok4) buf = pion_cli_cap4_finish(&c4, &len);
        else free(c4.buf);
    } else if (capture) {
        size_t cap = 4096;
        size_t keep = capture == 2 ? (size_t)PION_CLI_CAPTURE2_MAX + 1 : (size_t)-1;
        buf = (uint8_t *)malloc(cap);
        while (buf) {
            DWORD got = 0;
            if (len >= keep) {
                /* Drain to EOF so the child never blocks on a full pipe. */
                uint8_t sink[4096];
                if (!ReadFile(rd, sink, (DWORD)sizeof(sink), &got, NULL) || got == 0) break;
                if (echo) pion_cli_echo_stderr(sink, (size_t)got);
                continue;
            }
            if (len + 4096 > cap) {
                cap *= 2;
                uint8_t *nb = (uint8_t *)realloc(buf, cap);
                if (!nb) { free(buf); buf = NULL; break; }
                buf = nb;
            }
            size_t want = cap - len < keep - len ? cap - len : keep - len;
            if (!ReadFile(rd, buf + len, (DWORD)want, &got, NULL) || got == 0) break;
            if (echo) pion_cli_echo_stderr(buf + len, (size_t)got);
            len += (size_t)got;
        }
        CloseHandle(rd);
    }
    if (writer_th) {
        WaitForSingleObject(writer_th, INFINITE);
        CloseHandle(writer_th);
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    if (wd_th) {
        SetEvent(wd.done_ev);
        WaitForSingleObject(wd_th, INFINITE);
        CloseHandle(wd_th);
        CloseHandle(wd.done_ev);
    }
    int timed_out = (timeout_ms > 0 && InterlockedCompareExchange(&wd.timed_out, 0, 0) != 0);
    if (job) CloseHandle(job);
    DWORD code = 1;
    (void)GetExitCodeProcess(pi.hProcess, &code);
    if (timed_out) code = 124;
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (capture == 5) {
        unsigned char tail[PION_CLI_ERR_TAIL];
        size_t tn = 0;
        LARGE_INTEGER sz;
        if (err_file != INVALID_HANDLE_VALUE && GetFileSizeEx(err_file, &sz) && sz.QuadPart > 0) {
            LARGE_INTEGER off;
            off.QuadPart = sz.QuadPart > PION_CLI_ERR_TAIL ? sz.QuadPart - PION_CLI_ERR_TAIL : 0;
            if (SetFilePointerEx(err_file, off, NULL, FILE_BEGIN)) {
                size_t want = (size_t)(sz.QuadPart - off.QuadPart);
                while (tn < want) {
                    DWORD got = 0;
                    if (!ReadFile(err_file, tail + tn, (DWORD)(want - tn), &got, NULL) || got == 0) break;
                    tn += (size_t)got;
                }
            }
        }
        if (timed_out) tn = pion_cli_err_tail_append_timeout(tail, tn, timeout_ms);
        size_t bcap = len;
        buf = pion_cli_err_tail_append(buf, &len, &bcap, tail, tn);
    }
    if (err_file != INVALID_HANDLE_VALUE) CloseHandle(err_file);
    if (exit_code_out) *exit_code_out = (int32_t)code;
    if (out_len) *out_len = (int64_t)len;
    return buf;
}

uint8_t *pion_cli_exec_env(const char *argv_blob, int64_t argv_len, const char *env_blob, int64_t env_len,
                           int32_t capture, int32_t *exit_code_out, int64_t *out_len) {
    return pion_cli_exec_core_win(argv_blob, argv_len, env_blob, env_len, NULL, 0, 0, capture, 0, exit_code_out, out_len);
}

uint8_t *pion_cli_exec_env_timeout(const char *argv_blob, int64_t argv_len, const char *env_blob, int64_t env_len,
                                   int32_t capture, int64_t timeout_ms, int32_t *exit_code_out, int64_t *out_len) {
    return pion_cli_exec_core_win(argv_blob, argv_len, env_blob, env_len, NULL, 0, 0, capture,
                                  timeout_ms > 0 ? timeout_ms : 0, exit_code_out, out_len);
}

uint8_t *pion_cli_exec_stdin(const char *argv_blob, int64_t argv_len, const char *env_blob, int64_t env_len,
                             const char *stdin_data, int64_t stdin_len,
                             int32_t capture, int32_t *exit_code_out, int64_t *out_len) {
    return pion_cli_exec_core_win(argv_blob, argv_len, env_blob, env_len, stdin_data, stdin_len, 1, capture, 0, exit_code_out, out_len);
}

/* The overlapped `c_sources` runner (`pionc --internal-cstub-runner`) runs
 * in a job object of its own with JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE: the
 * kernel kills it and every compiler it started when this process ends,
 * however it ends (the POSIX parent-death pipe's role, so the runner gets no
 * `--parent-fd`). One runner at a time. */
static HANDLE  g_cstub_win_proc = NULL;
static HANDLE  g_cstub_win_job = NULL;
static int64_t g_cstub_win_id = 0;
static int64_t g_cstub_win_next_id = 2;

/* Waits until no process is left in `job` (the processes TerminateJobObject
 * kills end asynchronously, and a dying compiler can still hold a file in
 * the staging directory open). */
static void pion_cli_cstub_win_drain_job(HANDLE job) {
    for (;;) {
        struct {
            JOBOBJECT_BASIC_PROCESS_ID_LIST h;
            ULONG_PTR more[63];
        } l;
        memset(&l, 0, sizeof(l));
        if (!QueryInformationJobObject(job, JobObjectBasicProcessIdList, &l, (DWORD)sizeof(l), NULL) &&
            GetLastError() != ERROR_MORE_DATA) {
            return;
        }
        if (l.h.NumberOfProcessIdsInList == 0) return;
        DWORD waited = 0;
        for (DWORD i = 0; i < l.h.NumberOfProcessIdsInList; i++) {
            HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                   (DWORD)l.h.ProcessIdList[i]);
            if (!h) continue;
            BOOL in_job = FALSE;
            /* The id may have been reused since the list was taken. */
            if (IsProcessInJob(h, job, &in_job) && in_job) {
                (void)WaitForSingleObject(h, INFINITE);
                waited++;
            }
            CloseHandle(h);
        }
        if (waited == 0) return;
    }
}

int64_t pion_cli_spawn_cstub_runner(const char *exe, const char *spec_path,
                                    const char *res_path, const char *parent_pid_str) {
    if (!exe || !*exe || !spec_path || !res_path || !parent_pid_str) return -1;
    if (g_cstub_win_proc != NULL) return -1;
    const char *args[8] = {
        exe, "--internal-cstub-runner",
        "--spec", spec_path,
        "--result", res_path,
        "--parent-pid", parent_pid_str
    };
    wchar_t *wexe = pion_cli_utf8_to_wide(exe, strlen(exe));
    if (!wexe) return -1;
    wchar_t *cmd = NULL;
    size_t clen = 0, ccap = 0;
    for (int i = 0; i < 8; i++) {
        wchar_t *wa = pion_cli_utf8_to_wide(args[i], strlen(args[i]));
        if (!wa || pion_cli_win_append_quoted(&cmd, &clen, &ccap, wa) != 0) {
            free(wa);
            free(cmd);
            free(wexe);
            return -1;
        }
        free(wa);
    }
    HANDLE job = CreateJobObjectW(NULL, NULL);
    if (!job) {
        free(cmd);
        free(wexe);
        return -1;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
    memset(&li, 0, sizeof(li));
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, (DWORD)sizeof(li))) {
        CloseHandle(job);
        free(cmd);
        free(wexe);
        return -1;
    }
    /* CreateProcessW may modify lpCommandLine in place; preserve an unmodified
     * copy for the legacy fallback retry. */
    wchar_t *cmd_retry = pion_cli_win_dup_wide(cmd);
    if (!cmd_retry) {
        CloseHandle(job);
        free(cmd);
        free(wexe);
        return -1;
    }
    /* Bind the runner atomically into `job` via PROC_THREAD_ATTRIBUTE_JOB_LIST
     * on Windows 10/11 so a parent crash cannot leave it suspended outside the
     * job. Fall back to CREATE_SUSPENDED + immediate AssignProcessToJobObject
     * only when JOB_LIST is unsupported by an older kernel. */
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));
    int job_in_list = 0;
    int unused_inherit = 0;
    LPPROC_THREAD_ATTRIBUTE_LIST al =
        pion_cli_win_build_attr_list(NULL, 0, &job, &job_in_list, &unused_inherit);
    BOOL ok = FALSE;
    int need_legacy = 0;
    if (job_in_list) {
        STARTUPINFOEXW siex;
        memset(&siex, 0, sizeof(siex));
        siex.StartupInfo.cb = (DWORD)sizeof(siex);
        siex.lpAttributeList = al;
        ok = CreateProcessW(wexe, cmd, NULL, NULL, FALSE, EXTENDED_STARTUPINFO_PRESENT,
                            NULL, NULL, &siex.StartupInfo, &pi);
        DWORD ce = ok ? 0 : GetLastError();
        DeleteProcThreadAttributeList(al);
        free(al);
        al = NULL;
        if (!ok && (ce == ERROR_NOT_SUPPORTED || ce == ERROR_INVALID_PARAMETER)) {
            need_legacy = 1;
        }
    } else {
        if (al) {
            DeleteProcThreadAttributeList(al);
            free(al);
            al = NULL;
        }
        need_legacy = 1;
    }
    if (need_legacy) {
        STARTUPINFOW si;
        memset(&si, 0, sizeof(si));
        si.cb = sizeof(si);
        ok = CreateProcessW(wexe, cmd_retry, NULL, NULL, FALSE, CREATE_SUSPENDED,
                            NULL, NULL, &si, &pi);
        if (ok) {
            if (!AssignProcessToJobObject(job, pi.hProcess)) {
                (void)TerminateProcess(pi.hProcess, 1);
                (void)WaitForSingleObject(pi.hProcess, INFINITE);
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                CloseHandle(job);
                free(cmd_retry);
                free(cmd);
                free(wexe);
                return -1;
            }
            if (ResumeThread(pi.hThread) == (DWORD)-1) {
                (void)TerminateJobObject(job, 1);
                (void)WaitForSingleObject(pi.hProcess, INFINITE);
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                CloseHandle(job);
                free(cmd_retry);
                free(cmd);
                free(wexe);
                return -1;
            }
        }
    }
    free(cmd_retry);
    free(cmd);
    free(wexe);
    if (!ok) {
        CloseHandle(job);
        return -1;
    }
    CloseHandle(pi.hThread);
    g_cstub_win_proc = pi.hProcess;
    g_cstub_win_job = job;
    g_cstub_win_id = g_cstub_win_next_id++;
    return g_cstub_win_id;
}

/* Waits for the runner `pid` (the id `pion_cli_spawn_cstub_runner` returned)
 * and returns its exit code, or -1. `terminate` first kills its job: the
 * runner and every compiler it started. Whatever is still in the job once the
 * runner has ended (a compiler of a runner that died, a lingering helper such
 * as `mspdbsrv.exe`) is killed too, and no process of the job is left when
 * this returns, so none holds a file in the staging directory open. */
int32_t pion_cli_wait_cstub_runner(int64_t pid, int32_t terminate) {
    if (pid <= 1 || g_cstub_win_proc == NULL || pid != g_cstub_win_id) return -1;
    if (terminate != 0) (void)TerminateJobObject(g_cstub_win_job, 1);
    (void)WaitForSingleObject(g_cstub_win_proc, INFINITE);
    DWORD code = 0;
    int32_t st = GetExitCodeProcess(g_cstub_win_proc, &code) ? (int32_t)code : -1;
    (void)TerminateJobObject(g_cstub_win_job, 1);
    pion_cli_cstub_win_drain_job(g_cstub_win_job);
    CloseHandle(g_cstub_win_proc);
    CloseHandle(g_cstub_win_job);
    g_cstub_win_proc = NULL;
    g_cstub_win_job = NULL;
    g_cstub_win_id = 0;
    return st;
}

int32_t pion_cli_watch_parent_pgroup(int64_t parent_fd) {
    (void)parent_fd;
    return -1;
}

int64_t pion_cli_spawn_ws_worker(const char *exe, const char *spec_path,
                                 const char *res_path, const char *expected_fp,
                                 const char *parent_pid_str) {
    if (!exe || !spec_path || !res_path || !expected_fp || !parent_pid_str) return -1;
    if (g_ws_win_count >= 64) return -1;
    const char *args[10] = {
        exe, "--internal-ws-pkg-worker",
        "--spec", spec_path,
        "--result", res_path,
        "--expected-fp", expected_fp,
        "--parent-pid", parent_pid_str
    };
    wchar_t *wexe = pion_cli_utf8_to_wide(exe, strlen(exe));
    if (!wexe) return -1;
    wchar_t *cmd = NULL;
    size_t clen = 0, ccap = 0;
    for (int i = 0; i < 10; i++) {
        wchar_t *wa = pion_cli_utf8_to_wide(args[i], strlen(args[i]));
        if (!wa || pion_cli_win_append_quoted(&cmd, &clen, &ccap, wa) != 0) {
            free(wa);
            free(cmd);
            free(wexe);
            return -1;
        }
        free(wa);
    }
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));
    BOOL ok = CreateProcessW(wexe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    free(cmd);
    free(wexe);
    if (!ok) return -1;
    CloseHandle(pi.hThread);
    int64_t id = g_ws_win_next_id++;
    g_ws_win_handles[g_ws_win_count] = pi.hProcess;
    g_ws_win_ids[g_ws_win_count] = id;
    g_ws_win_count++;
    return id;
}

int64_t pion_cli_wait_any_ws_worker(void) {
    if (g_ws_win_count <= 0) return -1;
    DWORD r = WaitForMultipleObjects((DWORD)g_ws_win_count, g_ws_win_handles, FALSE, INFINITE);
    if (r >= WAIT_OBJECT_0 + (DWORD)g_ws_win_count) return -1;
    int idx = (int)(r - WAIT_OBJECT_0);
    HANDLE h = g_ws_win_handles[idx];
    int64_t id = g_ws_win_ids[idx];
    DWORD code = 1;
    if (!GetExitCodeProcess(h, &code)) code = 1;
    CloseHandle(h);
    g_ws_win_count--;
    g_ws_win_handles[idx] = g_ws_win_handles[g_ws_win_count];
    g_ws_win_ids[idx] = g_ws_win_ids[g_ws_win_count];
    g_ws_win_last_rc = (int32_t)code;
    return id;
}

int64_t pion_cli_try_wait_any_ws_worker(void) {
    if (g_ws_win_count <= 0) return 0;
    DWORD r = WaitForMultipleObjects((DWORD)g_ws_win_count, g_ws_win_handles, FALSE, 0);
    if (r == WAIT_TIMEOUT) return 0;
    if (r >= WAIT_OBJECT_0 + (DWORD)g_ws_win_count) return -1;
    int idx = (int)(r - WAIT_OBJECT_0);
    HANDLE h = g_ws_win_handles[idx];
    int64_t id = g_ws_win_ids[idx];
    DWORD code = 1;
    if (!GetExitCodeProcess(h, &code)) code = 1;
    CloseHandle(h);
    g_ws_win_count--;
    g_ws_win_handles[idx] = g_ws_win_handles[g_ws_win_count];
    g_ws_win_ids[idx] = g_ws_win_ids[g_ws_win_count];
    g_ws_win_last_rc = (int32_t)code;
    return id;
}

int32_t pion_cli_last_ws_worker_rc(void) {
    return g_ws_win_last_rc;
}

int32_t pion_cli_can_reap_children(void) {
    return 1;
}

/* Copy-on-write emit workers need fork(): unavailable on Windows, where the
 * driver emits on its own thread instead. */
int64_t pion_cli_fork_worker(void) { return -1; }
void    pion_cli_exit_worker(int32_t code) { ExitProcess((UINT)code); }
int32_t pion_cli_wait_worker(int64_t pid) { (void)pid; return -1; }
int64_t pion_cli_pipe(int32_t nonblock_write) { (void)nonblock_write; return -1; }
int32_t pion_cli_pipe_put(int64_t fd, int32_t v) { (void)fd; (void)v; return -1; }
int32_t pion_cli_pipe_get(int64_t fd) { (void)fd; return -1; }
void    pion_cli_fork_live_clear(void) {}
void    pion_cli_fork_live_add(int64_t fd) { (void)fd; }
int32_t pion_cli_pipe_get_watched_timeout(int64_t fd, int32_t timeout_ms) {
    (void)fd; (void)timeout_ms; return -1;
}
int32_t pion_cli_pipe_get_watched(int64_t fd) { (void)fd; return -1; }
void    pion_cli_fd_close(int64_t fd) { (void)fd; }

/* lstat kind without following links: 0 confirmed missing, 1 regular file,
 * 2 directory, 3 symlink / reparse point (junction), 4 other, -1 when the
 * query itself fails (access denied, I/O, invalid path) — never "missing". */
int32_t pion_fs_lstat_kind(const char *path) {
    wchar_t *wp = path ? pion_cli_utf8_to_wide(path, strlen(path)) : NULL;
    if (!wp) return -1;
    DWORD a = GetFileAttributesW(wp);
    DWORD err = a == INVALID_FILE_ATTRIBUTES ? GetLastError() : 0;
    free(wp);
    if (a == INVALID_FILE_ATTRIBUTES) {
        return (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) ? 0 : -1;
    }
    if (a & FILE_ATTRIBUTE_REPARSE_POINT) return 3;
    if (a & FILE_ATTRIBUTE_DIRECTORY) return 2;
    return 1;
}

int32_t pion_cli_is_exec_file(const char *path) {
    if (!path || !*path) return 0;
    wchar_t *wp = pion_cli_utf8_to_wide(path, strlen(path));
    if (!wp) return 0;
    DWORD attrs = GetFileAttributesW(wp);
    free(wp);
    return (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) ? 1 : 0;
}

static int64_t pion_cli_win_change_ms(const char *path, DWORD extra_flags) {
    if (!path || !*path) return -1;
    wchar_t *wp = pion_cli_utf8_to_wide(path, strlen(path));
    if (!wp) return -1;
    HANDLE h = CreateFileW(
        wp,
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | extra_flags,
        NULL
    );
    free(wp);
    if (h == INVALID_HANDLE_VALUE) return -1;
    FILE_BASIC_INFO bi;
    BOOL ok = GetFileInformationByHandleEx(h, FileBasicInfo, &bi, sizeof(bi));
    CloseHandle(h);
    if (!ok) return -1;
    int64_t w = (bi.LastWriteTime.QuadPart - 116444736000000000LL) / 10000LL;
    int64_t c = (bi.ChangeTime.QuadPart - 116444736000000000LL) / 10000LL;
    return w >= c ? w : c;
}

int64_t pion_cli_path_change_ms(const char *path) {
    return pion_cli_win_change_ms(path, 0);
}

int64_t pion_cli_lpath_change_ms(const char *path) {
    return pion_cli_win_change_ms(path, FILE_FLAG_OPEN_REPARSE_POINT);
}

char *pion_cli_lpath_identity(const char *path) {
    if (!path || !*path) return NULL;
    wchar_t *wp = pion_cli_utf8_to_wide(path, strlen(path));
    if (!wp) return NULL;
    HANDLE h = CreateFileW(
        wp,
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
        NULL
    );
    free(wp);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    BY_HANDLE_FILE_INFORMATION fi;
    BOOL ok = GetFileInformationByHandle(h, &fi);
    if (!ok) {
        CloseHandle(h);
        return NULL;
    }
    char kind = (fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ? 'l'
              : (fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 'd' : 'f';
    char buf[128];
    int n = 0;
#if defined(_WIN32_WINNT) && _WIN32_WINNT >= 0x0602
    FILE_ID_INFO fii;
    if (GetFileInformationByHandleEx(h, FileIdInfo, &fii, sizeof(fii))) {
        static const char hex[] = "0123456789abcdef";
        char idhex[33];
        for (int i = 0; i < 16; i++) {
            unsigned char v = (unsigned char)fii.FileId.Identifier[i];
            idhex[i * 2] = hex[(v >> 4) & 15u];
            idhex[i * 2 + 1] = hex[v & 15u];
        }
        idhex[32] = '\0';
        n = snprintf(buf, sizeof(buf), "%c:id:%llx:%s",
                     kind,
                     (unsigned long long)fii.VolumeSerialNumber,
                     idhex);
    }
#endif
    CloseHandle(h);
    if (n <= 0) {
        n = snprintf(buf, sizeof(buf), "%c:%lx:%lx:%lx",
                     kind,
                     (unsigned long)fi.dwVolumeSerialNumber,
                     (unsigned long)fi.nFileIndexHigh,
                     (unsigned long)fi.nFileIndexLow);
    }
    if (n <= 0 || (size_t)n >= sizeof(buf)) return NULL;
    char *out = (char *)malloc((size_t)n + 1);
    if (!out) return NULL;
    memcpy(out, buf, (size_t)n + 1);
    return out;
}

/* No stable (ino, ctime_ns) pair is cheap to get here: the driver's
 * source-hash cache stays off and every source is hashed (fail-open). */
char *pion_cli_stat_fp(const char *path, int64_t racy_ms) {
    (void)path;
    (void)racy_ms;
    return NULL;
}

char *pion_cli_read_file_with_fp(const char *path, int64_t racy_ms) {
    (void)path;
    (void)racy_ms;
    return NULL;
}

int32_t pion_cli_lpath_is_coarse(const char *path) {
    if (!path || !*path) return 1;
    wchar_t *wp = pion_cli_utf8_to_wide(path, strlen(path));
    if (!wp) return 1;
    HANDLE h = CreateFileW(
        wp,
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
        NULL
    );
    free(wp);
    if (h == INVALID_HANDLE_VALUE) return 1;
    FILE_BASIC_INFO bi;
    BOOL ok = GetFileInformationByHandleEx(h, FileBasicInfo, &bi, sizeof(bi));
    CloseHandle(h);
    if (!ok) return 1;
    int64_t w100 = bi.LastWriteTime.QuadPart - 116444736000000000LL;
    int64_t c100 = bi.ChangeTime.QuadPart - 116444736000000000LL;
    return ((w100 % 10000000LL) == 0 && (c100 % 10000000LL) == 0) ? 1 : 0;
}

int32_t pion_cli_is_native_exe(const char *path) {
    if (!path || !*path) return 0;
    wchar_t *wp = pion_cli_utf8_to_wide(path, strlen(path));
    if (!wp) return 0;
    HANDLE h = CreateFileW(
        wp,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL
    );
    free(wp);
    if (h == INVALID_HANDLE_VALUE) return 0;
    unsigned char b[4] = {0, 0, 0, 0};
    DWORD got = 0;
    BOOL ok = ReadFile(h, b, 4, &got, NULL);
    CloseHandle(h);
    if (!ok || got < 2) return 0;
    if (b[0] == 'M' && b[1] == 'Z') return 1;
    if (got < 4) return 0;
    if (b[0] == 0x7fu && b[1] == 'E' && b[2] == 'L' && b[3] == 'F') return 1;
    return 0;
}

typedef struct {
    ULONG  ReparseTag;
    USHORT ReparseDataLength;
    USHORT Reserved;
    union {
        struct {
            USHORT SubstituteNameOffset;
            USHORT SubstituteNameLength;
            USHORT PrintNameOffset;
            USHORT PrintNameLength;
            ULONG  Flags;
            WCHAR  PathBuffer[1];
        } SymbolicLinkReparseBuffer;
        struct {
            USHORT SubstituteNameOffset;
            USHORT SubstituteNameLength;
            USHORT PrintNameOffset;
            USHORT PrintNameLength;
            WCHAR  PathBuffer[1];
        } MountPointReparseBuffer;
    } u;
} PionReparseDataBuffer;

char *pion_fs_readlink(const char *path) {
    if (!path || path[0] == '\0') return NULL;
    wchar_t *wp = pion_cli_utf8_to_wide(path, strlen(path));
    if (!wp) return NULL;
    HANDLE h = CreateFileW(
        wp,
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
        NULL
    );
    free(wp);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    unsigned char *buf = (unsigned char *)malloc(MAXIMUM_REPARSE_DATA_BUFFER_SIZE);
    if (!buf) {
        CloseHandle(h);
        return NULL;
    }
    DWORD bytes_ret = 0;
    BOOL ok = DeviceIoControl(
        h,
        FSCTL_GET_REPARSE_POINT,
        NULL,
        0,
        buf,
        MAXIMUM_REPARSE_DATA_BUFFER_SIZE,
        &bytes_ret,
        NULL
    );
    CloseHandle(h);
    if (!ok || bytes_ret < 8) {
        free(buf);
        return NULL;
    }
    const PionReparseDataBuffer *rdb = (const PionReparseDataBuffer *)buf;
    size_t data_end = 8u + (size_t)rdb->ReparseDataLength;
    if (data_end > (size_t)bytes_ret) {
        free(buf);
        return NULL;
    }
    const unsigned char *pbuf = NULL;
    size_t avail = 0;
    USHORT off = 0;
    USHORT len_bytes = 0;
    if (rdb->ReparseTag == IO_REPARSE_TAG_SYMLINK) {
        size_t hdr = offsetof(PionReparseDataBuffer, u.SymbolicLinkReparseBuffer.PathBuffer);
        if (data_end < hdr) { free(buf); return NULL; }
        pbuf = buf + hdr;
        avail = data_end - hdr;
        if (rdb->u.SymbolicLinkReparseBuffer.PrintNameLength > 0) {
            off = rdb->u.SymbolicLinkReparseBuffer.PrintNameOffset;
            len_bytes = rdb->u.SymbolicLinkReparseBuffer.PrintNameLength;
        } else {
            off = rdb->u.SymbolicLinkReparseBuffer.SubstituteNameOffset;
            len_bytes = rdb->u.SymbolicLinkReparseBuffer.SubstituteNameLength;
        }
    } else if (rdb->ReparseTag == IO_REPARSE_TAG_MOUNT_POINT) {
        size_t hdr = offsetof(PionReparseDataBuffer, u.MountPointReparseBuffer.PathBuffer);
        if (data_end < hdr) { free(buf); return NULL; }
        pbuf = buf + hdr;
        avail = data_end - hdr;
        if (rdb->u.MountPointReparseBuffer.PrintNameLength > 0) {
            off = rdb->u.MountPointReparseBuffer.PrintNameOffset;
            len_bytes = rdb->u.MountPointReparseBuffer.PrintNameLength;
        } else {
            off = rdb->u.MountPointReparseBuffer.SubstituteNameOffset;
            len_bytes = rdb->u.MountPointReparseBuffer.SubstituteNameLength;
        }
    } else {
        free(buf);
        return NULL;
    }
    if (len_bytes == 0 || (off & 1u) != 0 || (len_bytes & 1u) != 0 ||
        (size_t)off + (size_t)len_bytes > avail) {
        free(buf);
        return NULL;
    }
    size_t wlen = (size_t)len_bytes / sizeof(wchar_t);
    wchar_t *wtmp = (wchar_t *)malloc((wlen + 1) * sizeof(wchar_t));
    if (!wtmp) {
        free(buf);
        return NULL;
    }
    memcpy(wtmp, pbuf + off, len_bytes);
    wtmp[wlen] = L'\0';
    free(buf);
    wchar_t *wsrc = wtmp;
    if (wlen >= 8 && memcmp(wsrc, L"\\??\\UNC\\", 8 * sizeof(wchar_t)) == 0) {
        wsrc += 6;
        wlen -= 6;
        wsrc[0] = L'\\';
    } else if (wlen >= 4 && memcmp(wsrc, L"\\??\\", 4 * sizeof(wchar_t)) == 0) {
        wsrc += 4;
        wlen -= 4;
        if (wlen >= 7 &&
            (wsrc[0] == L'V' || wsrc[0] == L'v') &&
            (wsrc[1] == L'O' || wsrc[1] == L'o') &&
            (wsrc[2] == L'L' || wsrc[2] == L'l') &&
            (wsrc[3] == L'U' || wsrc[3] == L'u') &&
            (wsrc[4] == L'M' || wsrc[4] == L'm') &&
            (wsrc[5] == L'E' || wsrc[5] == L'e') &&
            wsrc[6] == L'{') {
            free(wtmp);
            return NULL;
        }
    }
    if (wlen == 0 || wlen > (size_t)INT_MAX) {
        free(wtmp);
        return NULL;
    }
    int u8len = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, wsrc, (int)wlen, NULL, 0, NULL, NULL
    );
    if (u8len <= 0) {
        free(wtmp);
        return NULL;
    }
    char *out = (char *)malloc((size_t)u8len + 1);
    if (!out) {
        free(wtmp);
        return NULL;
    }
    if (WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, wsrc, (int)wlen, out, u8len, NULL, NULL
        ) != u8len) {
        free(out);
        free(wtmp);
        return NULL;
    }
    out[u8len] = '\0';
    free(wtmp);
    return out;
}

typedef LPWSTR *(WINAPI *pion_cmd_to_argv_fn)(LPCWSTR, int *);
static LPWSTR *g_pion_win_wargv = NULL;
static int g_pion_win_wargc = -1;

static void pion_cli_win_args_init(void) {
    if (g_pion_win_wargc >= 0) return;
    HMODULE sh = LoadLibraryA("shell32.dll");
    if (!sh) return;
    pion_cmd_to_argv_fn fn = (pion_cmd_to_argv_fn)(void *)GetProcAddress(sh, "CommandLineToArgvW");
    if (!fn) return;
    int argc = 0;
    LPWSTR *wargv = fn(GetCommandLineW(), &argc);
    if (!wargv || argc <= 0) return;
    g_pion_win_wargv = wargv;
    g_pion_win_wargc = argc;
}

int32_t pion_cli_win_argc(void) {
    pion_cli_win_args_init();
    return (int32_t)g_pion_win_wargc;
}

char *pion_cli_win_argv(int32_t idx) {
    pion_cli_win_args_init();
    if (!g_pion_win_wargv || idx < 0 || idx >= g_pion_win_wargc) return NULL;
    const wchar_t *w = g_pion_win_wargv[idx];
    if (!w || !w[0]) {
        char *empty = (char *)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    size_t wlen = wcslen(w);
    if (wlen > (size_t)INT_MAX) return NULL;
    return pion_cli_wide_to_cstr(w, (DWORD)wlen);
}

/* Atomically create a new file at `path` without ever replacing an existing
 * entry (file, symlink/reparse point, directory). Returns 0 on success,
 * 1 if `path` already exists, -1 on IO error. */
typedef struct {
    ULONG Flags;
} PionCliFileCaseSensitiveInfo;

int32_t pion_cli_dir_is_case_insensitive(const char *dir) {
    if (!dir || !*dir) return 1;
    wchar_t *wdir = pion_cli_utf8_to_wide(dir, strlen(dir));
    if (!wdir) return 1;
    HANDLE h = CreateFileW(
        wdir,
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        NULL
    );
    free(wdir);
    if (h == INVALID_HANDLE_VALUE) return 1;
    PionCliFileCaseSensitiveInfo info;
    info.Flags = 0;
    /* FileCaseSensitiveInfo = 23, FILE_CS_FLAG_CASE_SENSITIVE_DIR = 0x1 */
    BOOL ok = GetFileInformationByHandleEx(h, (FILE_INFO_BY_HANDLE_CLASS)23, &info, sizeof(info));
    CloseHandle(h);
    if (ok && (info.Flags & 1UL) != 0) return 0;
    return 1;
}

static int pion_cli_is_all_ascii(const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p >= 0x80) return 0;
    }
    return 1;
}

static int pion_cli_ascii_eq_ci(const char *a, const char *b) {
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + 32);
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + 32);
        if (ca != cb) return 0;
    }
    return *a == '\0' && *b == '\0';
}

/* Return 1 when absent basenames `name_a` and `name_b` resolve to the same
 * entry under `dir`'s actual filesystem case/normalization rules, 0 when
 * confirmed distinct, or -1 if the directory probe could not execute. */
int32_t pion_cli_same_absent_name(const char *dir, const char *name_a, const char *name_b) {
    if (!dir || !*dir || !name_a || !*name_a || !name_b || !*name_b) return -1;
    if (strcmp(name_a, name_b) == 0) return 1;
    if (pion_cli_is_all_ascii(name_a) && pion_cli_is_all_ascii(name_b)) {
        if (!pion_cli_ascii_eq_ci(name_a, name_b)) return 0;
        return pion_cli_dir_is_case_insensitive(dir) ? 1 : 0;
    }
    if (!pion_cli_dir_is_case_insensitive(dir)) return 0;
    /* Non-ASCII names in a case-insensitive directory: probe kernel semantics
     * inside an isolated temporary subdirectory without touching real targets. */
    char sub_suffix[96];
    snprintf(sub_suffix, sizeof(sub_suffix), ".pion-eq.%lu.%lld",
             (unsigned long)GetCurrentProcessId(), (long long)pion_cli_next_seq());
    size_t dlen = strlen(dir);
    size_t slen = strlen(sub_suffix);
    int need_sep = (dlen > 0 && dir[dlen - 1] != '\\' && dir[dlen - 1] != '/');
    char *sub = (char *)malloc(dlen + (size_t)need_sep + slen + 1);
    if (!sub) return -1;
    memcpy(sub, dir, dlen);
    if (need_sep) sub[dlen] = '\\';
    memcpy(sub + dlen + need_sep, sub_suffix, slen + 1);
    wchar_t *wsub = pion_cli_utf8_to_wide(sub, strlen(sub));
    if (!wsub) { free(sub); return -1; }
    if (!CreateDirectoryW(wsub, NULL)) {
        free(wsub); free(sub);
        return -1;
    }
    size_t sublen = strlen(sub);
    size_t alen = strlen(name_a);
    size_t blen = strlen(name_b);
    char *pa = (char *)malloc(sublen + 1 + alen + 1);
    char *pb = (char *)malloc(sublen + 1 + blen + 1);
    int32_t same = -1;
    if (pa && pb) {
        memcpy(pa, sub, sublen); pa[sublen] = '\\'; memcpy(pa + sublen + 1, name_a, alen + 1);
        memcpy(pb, sub, sublen); pb[sublen] = '\\'; memcpy(pb + sublen + 1, name_b, blen + 1);
        wchar_t *wpa = pion_cli_utf8_to_wide(pa, strlen(pa));
        wchar_t *wpb = pion_cli_utf8_to_wide(pb, strlen(pb));
        if (wpa && wpb) {
            HANDLE fh = CreateFileW(wpa, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
            if (fh != INVALID_HANDLE_VALUE) {
                CloseHandle(fh);
                DWORD attr_b = GetFileAttributesW(wpb);
                if (attr_b != INVALID_FILE_ATTRIBUTES) {
                    same = 1;
                } else {
                    DWORD gerr = GetLastError();
                    if (gerr == ERROR_FILE_NOT_FOUND || gerr == ERROR_PATH_NOT_FOUND) {
                        same = 0;
                    }
                }
                DeleteFileW(wpa);
            }
        }
        free(wpa); free(wpb);
    }
    free(pa); free(pb);
    RemoveDirectoryW(wsub);
    free(wsub); free(sub);
    return same;
}

static char *pion_cli_make_sibling_tmp_path(const char *path, const char *suffix) {
    size_t plen = strlen(path);
    size_t dir_len = 0;
    for (size_t i = plen; i > 0; i--) {
        if (path[i - 1] == '/' || path[i - 1] == '\\') {
            dir_len = i;
            break;
        }
    }
    if (dir_len == 0 && plen >= 2 && path[1] == ':') {
        dir_len = 2;
    }
    size_t slen = strlen(suffix);
    char *tmp = (char *)malloc(dir_len + slen + 1);
    if (!tmp) return NULL;
    if (dir_len > 0) memcpy(tmp, path, dir_len);
    memcpy(tmp + dir_len, suffix, slen + 1);
    return tmp;
}

/* Atomically create a new file at `path` without replacing any existing entry.
 * Uses a short sibling temp file + MoveFileExW(tmp, path, 0) (no replace).
 * Returns 0 created, 1 already exists, -1 IO error. */
int32_t pion_cli_create_file_excl(const char *path, const char *data, int64_t len) {
    if (!path || !*path || (!data && len > 0) || len < 0) return -1;
    wchar_t *wpath = pion_cli_utf8_to_wide(path, strlen(path));
    if (!wpath) return -1;
    char tmp_buf[128];
    snprintf(tmp_buf, sizeof(tmp_buf), ".pion-diag.%lu.%lld.tmp",
             (unsigned long)GetCurrentProcessId(), (long long)pion_cli_next_seq());
    char *tmp_path = pion_cli_make_sibling_tmp_path(path, tmp_buf);
    if (!tmp_path) { free(wpath); return -1; }
    wchar_t *wtmp = pion_cli_utf8_to_wide(tmp_path, strlen(tmp_path));
    free(tmp_path);
    if (!wtmp) { free(wpath); return -1; }
    HANDLE h = CreateFileW(wtmp, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        free(wtmp); free(wpath);
        return -1;
    }
    int ok = 1;
    int64_t off = 0;
    while (off < len) {
        DWORD chunk = (len - off) > (int64_t)0x40000000 ? (DWORD)0x40000000 : (DWORD)(len - off);
        DWORD wr = 0;
        if (!WriteFile(h, data + off, chunk, &wr, NULL) || wr == 0) { ok = 0; break; }
        off += (int64_t)wr;
    }
    CloseHandle(h);
    if (!ok) {
        DeleteFileW(wtmp);
        free(wtmp); free(wpath);
        return -1;
    }
    if (MoveFileExW(wtmp, wpath, 0)) {
        free(wtmp); free(wpath);
        return 0;
    }
    DWORD err = GetLastError();
    DeleteFileW(wtmp);
    free(wtmp); free(wpath);
    if (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS) return 1;
    return -1;
}

/* Atomically publish an already-staged file `src_tmp` to `dst` without
 * replacing any existing entry at `dst`. Returns 0 published, 1 already
 * exists (leaving `dst` untouched; caller cleans `src_tmp`), -1 IO error. */
int32_t pion_cli_publish_file_excl(const char *src_tmp, const char *dst) {
    if (!src_tmp || !*src_tmp || !dst || !*dst) return -1;
    wchar_t *wsrc = pion_cli_utf8_to_wide(src_tmp, strlen(src_tmp));
    wchar_t *wdst = pion_cli_utf8_to_wide(dst, strlen(dst));
    if (!wsrc || !wdst) {
        free(wsrc);
        free(wdst);
        return -1;
    }
    int32_t result = -1;
    for (int tries = 0; tries < 5; tries++) {
        if (MoveFileExW(wsrc, wdst, 0)) {
            result = 0;
            break;
        }
        DWORD err = GetLastError();
        if (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS) {
            result = 1;
            break;
        }
        if (tries == 4 || (err != ERROR_SHARING_VIOLATION && err != ERROR_ACCESS_DENIED)) break;
        Sleep(tries ? (DWORD)(tries * 5) : 1);
    }
    free(wsrc);
    free(wdst);
    return result;
}

/* Open an existing regular file at `path` (without following reparse points)
 * for read/write and acquire an exclusive lock on the handle.
 * Returns handle >= 0 on success, -2 if missing, -3 if symlink/dir/readonly/
 * non-regular conflict, -1 on IO error. */
int64_t pion_cli_open_regular_rw_locked(const char *path) {
    if (!path || !*path) return -1;
    wchar_t *wp = pion_cli_utf8_to_wide(path, strlen(path));
    if (!wp) return -1;
    DWORD attr = GetFileAttributesW(wp);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        free(wp);
        return (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) ? -2 : -1;
    }
    if (attr & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY)) {
        free(wp);
        return -3;
    }
    HANDLE h = CreateFileW(
        wp,
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL,
        OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT,
        NULL
    );
    free(wp);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) return -2;
        if (err == ERROR_ACCESS_DENIED) return -3;
        return -1;
    }
    BY_HANDLE_FILE_INFORMATION bi;
    if (!GetFileInformationByHandle(h, &bi) ||
        (bi.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
        CloseHandle(h);
        return -3;
    }
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    if (!LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &ov)) {
        CloseHandle(h);
        return -1;
    }
    return (int64_t)(uintptr_t)h;
}

static char *pion_cli_non_report_tag(void) {
    char *s = (char *)malloc(2);
    if (!s) return NULL;
    s[0] = 'N';
    s[1] = '\0';
    return s;
}

static int pion_cli_win_write_all(HANDLE h, const char *data, int64_t len) {
    int64_t off = 0;
    while (off < len) {
        DWORD chunk = (len - off) > (int64_t)0x40000000 ? (DWORD)0x40000000 : (DWORD)(len - off);
        DWORD wr = 0;
        if (!WriteFile(h, data + off, chunk, &wr, NULL) || wr == 0) return -1;
        off += (int64_t)wr;
    }
    return 0;
}

/* Read locked open handle up to `max_bytes`.
 * Returns NULL on IO error, "N" on definite non-report content (empty, >max_bytes,
 * extra bytes, NUL), or "V<content>" on clean read. */
char *pion_cli_read_fd_bounded(int64_t handle, int64_t max_bytes) {
    if (handle <= 0 || max_bytes <= 0) return NULL;
    HANDLE h = (HANDLE)(uintptr_t)handle;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz)) return NULL;
    if (sz.QuadPart <= 0 || sz.QuadPart > max_bytes) return pion_cli_non_report_tag();
    LARGE_INTEGER zero;
    zero.QuadPart = 0;
    if (!SetFilePointerEx(h, zero, NULL, FILE_BEGIN)) return NULL;
    size_t n = (size_t)sz.QuadPart;
    char *buf = (char *)malloc(n + 2);
    if (!buf) return NULL;
    buf[0] = 'V';
    size_t got = 0;
    while (got < n) {
        DWORD rd = 0;
        if (!ReadFile(h, buf + 1 + got, (DWORD)(n - got), &rd, NULL) || rd == 0) {
            free(buf);
            return NULL;
        }
        got += (size_t)rd;
    }
    char extra = 0;
    DWORD erd = 0;
    if (!ReadFile(h, &extra, 1, &erd, NULL)) {
        DWORD err = GetLastError();
        if (err != ERROR_HANDLE_EOF) {
            free(buf);
            return NULL;
        }
    } else if (erd > 0) {
        free(buf);
        return pion_cli_non_report_tag();
    }
    if (memchr(buf + 1, '\0', n) != NULL) {
        free(buf);
        return pion_cli_non_report_tag();
    }
    buf[n + 1] = '\0';
    return buf;
}

int32_t pion_cli_overwrite_fd_and_close(
    int64_t handle,
    const char *data,
    int64_t len,
    const char *old_data,
    int64_t old_len
) {
    if (handle <= 0) return -1;
    HANDLE h = (HANDLE)(uintptr_t)handle;
    int32_t rc = -1;
    LARGE_INTEGER zero;
    zero.QuadPart = 0;
    if (len >= 0 && (data || len == 0) && SetFilePointerEx(h, zero, NULL, FILE_BEGIN)) {
        if (pion_cli_win_write_all(h, data, len) == 0 && SetEndOfFile(h)) {
            rc = 0;
        } else if (old_data && old_len > 0 && SetFilePointerEx(h, zero, NULL, FILE_BEGIN)) {
            if (pion_cli_win_write_all(h, old_data, old_len) == 0) {
                (void)SetEndOfFile(h);
            }
        }
    }
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    UnlockFileEx(h, 0, MAXDWORD, MAXDWORD, &ov);
    CloseHandle(h);
    return rc;
}

void pion_cli_close_locked_fd(int64_t handle) {
    if (handle <= 0) return;
    HANDLE h = (HANDLE)(uintptr_t)handle;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    UnlockFileEx(h, 0, MAXDWORD, MAXDWORD, &ov);
    CloseHandle(h);
}

#else /* POSIX */

#ifdef __linux__
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE /* flock() in <sys/file.h> */
#define _DEFAULT_SOURCE  /* flock() on glibc / musl */

#include "pion_rt.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
extern char **environ;
#ifdef __linux__
#include <elf.h>
#include <link.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#ifndef FS_CASEFOLD_FL
#define FS_CASEFOLD_FL 0x40000000
#endif
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <mach-o/ldsyms.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <pthread.h>
#include <sched.h>
#include <sys/event.h>
#endif

#ifdef __linux__
/* `pionc` is short-lived and allocation-heavy: huge pages cut its page faults
 * (SPEC.md §4). Runs before main, while the process has one thread.
 * PION_NO_THP=1 uses the default slab mmap reservation without MADV_HUGEPAGE. */
__attribute__((constructor)) static void pion_cli_thp_init(void) {
    const char *off = getenv("PION_NO_THP");
    if (!off || strcmp(off, "1") != 0) pion_rt_enable_thp();
}
#endif

static char *pion_cli_strdup(const char *s) {
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

static char *pion_cli_readlink(const char *path) {
    char *buf = NULL;
    for (size_t cap = 256; ; cap *= 2) {
        char *nb = (char *)realloc(buf, cap);
        if (!nb) { free(buf); return NULL; }
        buf = nb;
        ssize_t n = readlink(path, buf, cap);
        if (n < 0) { free(buf); return NULL; }
        if ((size_t)n < cap) {
            buf[n] = '\0';
            return buf;
        }
        if (cap >= (1u << 20)) { free(buf); return NULL; }
    }
}

static char *pion_cli_join_norm(const char *base, const char *tail) {
    size_t rlen = strlen(base);
    size_t tlen = tail ? strlen(tail) : 0;
    char *buf = (char *)malloc(rlen + tlen + 2);
    if (!buf) return NULL;
    memcpy(buf, base, rlen);
    size_t out_len = rlen;
    while (out_len > 1 && buf[out_len - 1] == '/') out_len--;
    const char *p = tail ? tail : "";
    int missing_depth = 0;
    int left_existing = 0;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        if (left_existing && missing_depth == 0) {
            /* Returned to an existing directory after canceling missing segment(s):
             * append remaining tail verbatim so the outer loop resolves any symlinks
             * (e.g. dir/nope/../hop/../out.mjs) before folding subsequent `..`. */
            size_t rem = strlen(p);
            if (out_len == 0 || buf[out_len - 1] != '/') buf[out_len++] = '/';
            memcpy(buf + out_len, p, rem);
            out_len += rem;
            break;
        }
        const char *seg = p;
        while (*p && *p != '/') p++;
        size_t slen = (size_t)(p - seg);
        if (slen == 1 && seg[0] == '.') continue;
        if (slen == 2 && seg[0] == '.' && seg[1] == '.') {
            while (out_len > 1 && buf[out_len - 1] != '/') out_len--;
            if (out_len > 1) out_len--;
            if (missing_depth > 0) missing_depth--;
            else left_existing = 1;
            continue;
        }
        if (out_len == 0 || buf[out_len - 1] != '/') buf[out_len++] = '/';
        memcpy(buf + out_len, seg, slen);
        out_len += slen;
        missing_depth++;
        left_existing = 1;
    }
    buf[out_len] = '\0';
    return buf;
}

static char *pion_cli_splice_symlink(const char *prefix, const char *tgt, const char *tail) {
    size_t tlen = strlen(tgt);
    size_t tail_len = tail ? strlen(tail) : 0;
    if (tgt[0] == '/') {
        size_t need = tlen + (tail_len > 0 ? 1 + tail_len : 0) + 1;
        char *out = (char *)malloc(need);
        if (!out) return NULL;
        memcpy(out, tgt, tlen);
        size_t pos = tlen;
        if (tail_len > 0) {
            if (pos == 0 || out[pos - 1] != '/') out[pos++] = '/';
            memcpy(out + pos, tail, tail_len);
            pos += tail_len;
        }
        out[pos] = '\0';
        return out;
    }
    const char *last_slash = strrchr(prefix, '/');
    const char *dir = ".";
    size_t dlen = 1;
    if (last_slash) {
        if (last_slash == prefix) {
            dir = "/";
            dlen = 1;
        } else {
            dir = prefix;
            dlen = (size_t)(last_slash - prefix);
        }
    }
    size_t need = dlen + 1 + tlen + (tail_len > 0 ? 1 + tail_len : 0) + 1;
    char *out = (char *)malloc(need);
    if (!out) return NULL;
    memcpy(out, dir, dlen);
    size_t pos = dlen;
    if (pos == 0 || out[pos - 1] != '/') out[pos++] = '/';
    memcpy(out + pos, tgt, tlen);
    pos += tlen;
    if (tail_len > 0) {
        if (pos == 0 || out[pos - 1] != '/') out[pos++] = '/';
        memcpy(out + pos, tail, tail_len);
        pos += tail_len;
    }
    out[pos] = '\0';
    return out;
}

char *pion_fs_canon_path(const char *path) {
    if (!path || path[0] == '\0') return NULL;
    char *cur = pion_cli_strdup(path);
    if (!cur) return NULL;
    int hops = 0;
    for (;;) {
        char *rp = realpath(cur, NULL);
        if (rp) {
            free(cur);
            return rp;
        }
        if (errno == ELOOP) {
            free(cur);
            return NULL;
        }
        size_t clen = strlen(cur);
        char *work = (char *)malloc(clen + 1);
        if (!work) { free(cur); return NULL; }
        memcpy(work, cur, clen + 1);

        const char *prefix = NULL;
        const char *tail = "";
        struct stat st;
        int is_sym = 0;

        if (lstat(work, &st) == 0) {
            prefix = work;
            tail = "";
            is_sym = S_ISLNK(st.st_mode);
        } else {
            size_t cut = clen;
            while (cut > 0) {
                size_t s = cut;
                while (s > 0 && work[s - 1] != '/') s--;
                if (s == 0) {
                    prefix = ".";
                    tail = cur;
                    is_sym = 0;
                    break;
                }
                size_t slash = s - 1;
                if (slash == 0) {
                    prefix = "/";
                    tail = cur + 1;
                    is_sym = 0;
                    break;
                }
                work[slash] = '\0';
                if (lstat(work, &st) == 0) {
                    prefix = work;
                    tail = cur + slash + 1;
                    is_sym = S_ISLNK(st.st_mode);
                    break;
                }
                if (errno == ELOOP) {
                    free(work);
                    free(cur);
                    return NULL;
                }
                cut = slash;
            }
        }

        if (!prefix) {
            free(work);
            free(cur);
            return NULL;
        }

        if (is_sym) {
            if (++hops > 32) {
                free(work);
                free(cur);
                return NULL;
            }
            char *tgt = pion_cli_readlink(prefix);
            if (!tgt) {
                free(work);
                free(cur);
                return NULL;
            }
            char *next = pion_cli_splice_symlink(prefix, tgt, tail);
            free(tgt);
            free(work);
            free(cur);
            if (!next) return NULL;
            cur = next;
            continue;
        }

        rp = realpath(prefix, NULL);
        free(work);
        if (!rp) {
            free(cur);
            return NULL;
        }
        char *collapsed = pion_cli_join_norm(rp, tail);
        free(rp);
        if (!collapsed) {
            free(cur);
            return NULL;
        }
        if (strcmp(collapsed, cur) != 0) {
            if (++hops > 32) {
                free(collapsed);
                free(cur);
                return NULL;
            }
            free(cur);
            cur = collapsed;
            continue;
        }
        free(cur);
        return collapsed;
    }
}

/* Exclusive single-directory create (no shell, no parents): 0 if this call
 * created `path`, -1 if it already exists or cannot be created. */
int32_t pion_fs_mkdir_excl(const char *path) {
    return (path && *path && mkdir(path, 0700) == 0) ? 0 : -1;
}

/* Like pion_fs_mkdir_excl, but tells a taken name apart: 0 if this call
 * created `path`, 1 if something already exists there (EEXIST), -1 on any
 * other failure (NULL / empty path, missing parent, EACCES, ENOSPC, ...). */
int32_t pion_fs_mkdir_excl_status(const char *path) {
    if (!path || !*path) return -1;
    if (mkdir(path, 0700) == 0) return 0;
    return errno == EEXIST ? 1 : -1;
}

/* Single empty-directory remove (no shell): 0 on success, -1 on error. */
int32_t pion_fs_rmdir(const char *path) {
    return (path && *path && rmdir(path) == 0) ? 0 : -1;
}

/* Non-blocking exclusive lock on `path` (created if missing, never removed):
 * a handle >= 0, or -1 when another process holds it. The lock lives on the
 * open file description (close-on-exec, not inherited), so the kernel drops
 * it when the holder exits or is killed. */
int64_t pion_fs_trylock(const char *path) {
    if (!path || !*path) return -1;
    int fd = open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        return -1;
    }
    return (int64_t)fd;
}

/* Blocking exclusive lock on `path` (created if missing, never removed):
 * waits until no other holder remains; a handle >= 0, or -1 on error.
 * Released with pion_fs_unlock; the kernel drops it if the holder dies. */
int64_t pion_fs_lock(const char *path) {
    if (!path || !*path) return -1;
    int fd = open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    int rc;
    do {
        rc = flock(fd, LOCK_EX);
    } while (rc != 0 && errno == EINTR);
    if (rc != 0) {
        close(fd);
        return -1;
    }
    return (int64_t)fd;
}

/* Releases a `pion_fs_trylock` / `pion_fs_lock` handle (the lock file stays). */
void pion_fs_unlock(int64_t handle) {
    if (handle >= 0) close((int)handle);
}

/* This process's id (unique among live processes; `pionc` temp-file names). */
int64_t pion_cli_getpid(void) {
    return (int64_t)getpid();
}

int64_t pion_cli_getppid(void) {
    return (int64_t)getppid();
}

/* Process-wide monotonically increasing sequence (0, 1, 2, ...), safe across
 * threads: every call returns a value no other call in this process got. */
int64_t pion_cli_next_seq(void) {
    static _Atomic uint64_t s_seq = 0;
    return (int64_t)atomic_fetch_add_explicit(&s_seq, 1, memory_order_relaxed);
}

/* 1 on a Windows host build of pionc (host path rules), else 0. */
int32_t pion_cli_is_windows(void) {
    return 0;
}

/* What `uname -sm` prints ("<sysname> <machine>", malloc'd), from uname(2)
 * instead of a subprocess; NULL on failure. (Under Rosetta 2 both report
 * x86_64: a translated process launches `uname` translated too.) */
char *pion_cli_uname_sm(void) {
    struct utsname u;
    if (uname(&u) != 0) return NULL;
    const char *m = u.machine;
    size_t ls = strlen(u.sysname);
    size_t lm = strlen(m);
    char *out = (char *)malloc(ls + lm + 2);
    if (!out) return NULL;
    memcpy(out, u.sysname, ls);
    out[ls] = ' ';
    memcpy(out + ls + 1, m, lm + 1);
    return out;
}

/* Compile-time Linux host architecture of this pionc build (0 on non-Linux):
 * 1 = amd64_sysv, 2 = arm64, 3 = rv64. */
int32_t pion_cli_linux_host_arch(void) {
#if defined(__linux__)
#if defined(__x86_64__)
    return 1;
#elif defined(__aarch64__)
    return 2;
#elif defined(__riscv) && defined(__riscv_xlen) && (__riscv_xlen == 64)
    return 3;
#else
    return 0;
#endif
#else
    return 0;
#endif
}

int32_t pion_cli_cpu_count(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1) return 1;
    if (n > 1024) return 1024;
    return (int32_t)n;
}

int32_t pion_cli_pid_alive(int64_t pid) {
    if (pid <= 0) return 0;
    pid_t p = (pid_t)pid;
    if ((int64_t)p != pid || p <= 0) return 0;
    if (kill(p, 0) == 0) return 1;
    if (errno == ESRCH) return 0;
    return 1;
}

#ifdef __APPLE__
/* Only the worker's main thread changes the watch, between fork waves. */
static int g_watch_kq = -1;
static pthread_t g_watch_th;
static mach_port_t g_watch_mth = MACH_PORT_NULL;
static int g_watch_active;

static int pion_cli_mach_thread_draining(mach_port_t target) {
    thread_act_array_t list = NULL;
    mach_msg_type_number_t cnt = 0;
    if (task_threads(mach_task_self(), &list, &cnt) != KERN_SUCCESS) return 0;
    int draining = 0;
    for (mach_msg_type_number_t i = 0; i < cnt; i++) {
        /* XNU clears a terminating thread's port to MACH_PORT_NULL before unlinking it from task_threads(). */
        if (list[i] == MACH_PORT_NULL || (target != MACH_PORT_NULL && list[i] == target)) {
            draining = 1;
        }
        if (list[i] != MACH_PORT_NULL) {
            mach_port_deallocate(mach_task_self(), list[i]);
        }
    }
    if (list) vm_deallocate(mach_task_self(), (vm_address_t)list, cnt * sizeof(thread_act_t));
    return draining;
}

void pion_cli_unwatch_parent(void) {
    if (!g_watch_active) return;
    struct kevent ev;
    EV_SET(&ev, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
    while (kevent(g_watch_kq, &ev, 1, NULL, 0, NULL) < 0) {
        if (errno != EINTR) _exit(1);
    }
    if (pthread_join(g_watch_th, NULL) != 0) _exit(1);
    mach_port_t mth = g_watch_mth;
    g_watch_mth = MACH_PORT_NULL;
    g_watch_active = 0;
    g_watch_kq = -1;
    for (int spin = 0; spin < 400 && pion_cli_mach_thread_draining(mth); spin++) {
        if (spin < 32) {
            sched_yield();
        } else {
            struct timespec ts = {0, 50000};
            nanosleep(&ts, NULL);
        }
    }
    if (mth != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), mth);
}

struct pion_cli_kqueue_watch_arg {
    int kq;
    int64_t expected_ppid;
};

static void *pion_cli_macos_parent_watch_thread(void *raw) {
    g_watch_mth = mach_thread_self();
    struct pion_cli_kqueue_watch_arg *arg = (struct pion_cli_kqueue_watch_arg *)raw;
    int kq = arg->kq;
    int64_t expected_ppid = arg->expected_ppid;
    free(arg);
    if ((int64_t)getppid() != expected_ppid) {
        close(kq);
        _exit(1);
    }
    struct kevent ev;
    for (;;) {
        int n = kevent(kq, NULL, 0, &ev, 1, NULL);
        if (n < 0 && errno == EINTR) continue;
        close(kq);
        if (n == 1 && ev.filter == EVFILT_USER && (int64_t)getppid() == expected_ppid)
            return NULL;
        _exit(1);
    }
}
#endif

int32_t pion_cli_watch_parent(int64_t expected_ppid) {
    if (expected_ppid <= 1) return -1;
#ifdef __linux__
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0) return -1;
    if ((int64_t)getppid() != expected_ppid) _exit(1);
    return 0;
#elif defined(__APPLE__)
    pion_cli_unwatch_parent();
    int kq = kqueue();
    if (kq < 0) return -1;
    (void)fcntl(kq, F_SETFD, FD_CLOEXEC);
    struct kevent kev[2];
    EV_SET(&kev[0], (uintptr_t)expected_ppid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
    EV_SET(&kev[1], 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
    if (kevent(kq, kev, 2, NULL, 0, NULL) != 0) {
        close(kq);
        if ((int64_t)getppid() != expected_ppid) _exit(1);
        return -1;
    }
    if ((int64_t)getppid() != expected_ppid) {
        close(kq);
        _exit(1);
    }
    struct pion_cli_kqueue_watch_arg *arg =
        (struct pion_cli_kqueue_watch_arg *)malloc(sizeof(*arg));
    if (!arg) {
        close(kq);
        return -1;
    }
    arg->kq = kq;
    arg->expected_ppid = expected_ppid;
    g_watch_mth = MACH_PORT_NULL;
    int rc = pthread_create(&g_watch_th, NULL, pion_cli_macos_parent_watch_thread, arg);
    if (rc != 0) {
        free(arg);
        close(kq);
        return -1;
    }
    g_watch_kq = kq;
    g_watch_active = 1;
    return 0;
#else
    if ((int64_t)getppid() != expected_ppid) _exit(1);
    return 0;
#endif
}

char *pion_cli_self_exe_path(void) {
#ifdef __linux__
    char *p = pion_cli_readlink("/proc/self/exe");
    if (!p) return NULL;
    struct stat st;
    if (lstat(p, &st) != 0 || !S_ISREG(st.st_mode)) {
        free(p);
        return NULL;
    }
    return p;
#elif defined(__APPLE__)
    uint32_t sz = 0;
    (void)_NSGetExecutablePath(NULL, &sz);
    if (sz == 0 || sz > (1u << 20)) return NULL;
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) return NULL;
    if (_NSGetExecutablePath(buf, &sz) != 0) {
        free(buf);
        return NULL;
    }
    buf[sz] = '\0';
    char *rp = realpath(buf, NULL);
    free(buf);
    return rp;
#else
    return NULL;
#endif
}

#ifdef __linux__
struct pion_cli_elf_bid_ctx {
    char out[160];
    int found;
};

static int pion_cli_elf_bid_cb(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    struct pion_cli_elf_bid_ctx *ctx = (struct pion_cli_elf_bid_ctx *)data;
    if (ctx->found) return 1;
    /* Main executable always has an empty dlpi_name. */
    if (info->dlpi_name && info->dlpi_name[0] != '\0') return 0;
    static const char hex[] = "0123456789abcdef";
    for (ElfW(Half) i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_NOTE || ph->p_memsz < sizeof(ElfW(Nhdr))) continue;
        const uint8_t *p = (const uint8_t *)(uintptr_t)(info->dlpi_addr + ph->p_vaddr);
        const uint8_t *end = p + ph->p_memsz;
        size_t align = (ph->p_align == 8) ? 8 : 4;
        while (p + sizeof(ElfW(Nhdr)) <= end) {
            ElfW(Nhdr) nh;
            memcpy(&nh, p, sizeof(nh));
            const uint8_t *name = p + sizeof(nh);
            size_t name_sz = (size_t)nh.n_namesz;
            size_t name_pad = (name_sz + align - 1) & ~(align - 1);
            if (name_pad > (size_t)(end - name)) break;
            const uint8_t *desc = name + name_pad;
            size_t desc_sz = (size_t)nh.n_descsz;
            size_t desc_pad = (desc_sz + align - 1) & ~(align - 1);
            if (desc_sz > (size_t)(end - desc)) break;
            if (nh.n_type == NT_GNU_BUILD_ID && name_sz == 4 &&
                memcmp(name, "GNU\0", 4) == 0 && desc_sz > 0 && desc_sz <= 64) {
                memcpy(ctx->out, "elf-bid:", 8);
                for (size_t b = 0; b < desc_sz; b++) {
                    ctx->out[8 + b * 2] = hex[(desc[b] >> 4) & 15u];
                    ctx->out[8 + b * 2 + 1] = hex[desc[b] & 15u];
                }
                ctx->out[8 + desc_sz * 2] = '\0';
                ctx->found = 1;
                return 1;
            }
            if (desc_pad > (size_t)(end - desc)) break;
            p = desc + desc_pad;
        }
    }
    return 1;
}
#endif

static void pion_cli_compute_image_id_posix(char out[160]) {
    out[0] = '\0';
#ifdef __APPLE__
    static const char hex[] = "0123456789abcdef";
    const struct mach_header_64 *mh = &_mh_execute_header;
    const uint8_t *cmdp = (const uint8_t *)(mh + 1);
    const uint8_t *end = cmdp + mh->sizeofcmds;
    for (uint32_t i = 0; i < mh->ncmds && cmdp + sizeof(struct load_command) <= end; i++) {
        const struct load_command *lc = (const struct load_command *)cmdp;
        if (lc->cmdsize < sizeof(struct load_command) || lc->cmdsize > (uint32_t)(end - cmdp)) break;
        if (lc->cmd == LC_UUID && lc->cmdsize >= sizeof(struct uuid_command)) {
            const struct uuid_command *uc = (const struct uuid_command *)cmdp;
            memcpy(out, "macho-uuid:", 11);
            for (int b = 0; b < 16; b++) {
                out[11 + b * 2] = hex[(uc->uuid[b] >> 4) & 15u];
                out[11 + b * 2 + 1] = hex[uc->uuid[b] & 15u];
            }
            out[11 + 32] = '\0';
            return;
        }
        cmdp += lc->cmdsize;
    }
    char *path = pion_cli_self_exe_path();
    char *hash = path ? pion_cli_sha256_file(path) : NULL;
    free(path);
    if (hash) {
        snprintf(out, 160, "macho:sha256:%s", hash);
        free(hash);
    }
#elif defined(__linux__)
    struct pion_cli_elf_bid_ctx ctx;
    ctx.out[0] = '\0';
    ctx.found = 0;
    dl_iterate_phdr(pion_cli_elf_bid_cb, &ctx);
    if (ctx.found) {
        memcpy(out, ctx.out, strlen(ctx.out) + 1);
        return;
    }
    /* /proc/self/exe stays bound to the running image even after replacement. */
    char *hash = pion_cli_sha256_file("/proc/self/exe");
    if (hash) {
        snprintf(out, 160, "proc-exe:sha256:%s", hash);
        free(hash);
        return;
    }
    struct stat st;
    if (stat("/proc/self/exe", &st) == 0) {
        snprintf(out, 160, "proc-exe:%llx:%llx:%llx:%llx:%llx",
                 (unsigned long long)st.st_dev,
                 (unsigned long long)st.st_ino,
                 (unsigned long long)st.st_size,
                 (unsigned long long)st.st_mtim.tv_sec,
                 (unsigned long long)st.st_mtim.tv_nsec);
    }
#endif
}

char *pion_cli_self_image_id(void) {
    static _Atomic int s_state = 0; /* 0 = uninit, 1 = initing, 2 = ready */
    static char s_id[160];
    int cur = atomic_load_explicit(&s_state, memory_order_acquire);
    if (cur != 2) {
        int expected = 0;
        if (atomic_compare_exchange_strong_explicit(
                &s_state, &expected, 1, memory_order_acq_rel, memory_order_acquire)) {
            pion_cli_compute_image_id_posix(s_id);
            atomic_store_explicit(&s_state, 2, memory_order_release);
        } else {
            while (atomic_load_explicit(&s_state, memory_order_acquire) != 2) {
                /* Wait for the initializing thread to publish the identity. */
            }
        }
    }
    if (s_id[0] == '\0') return NULL;
    return pion_cli_strdup(s_id);
}

/* Single-threaded async worker subprocess launcher & reaper (keeps parent
 * pionc in ST biased-RC mode without entering pion_enter_mt()). */
static pid_t   g_ws_posix_pids[128];
static int     g_ws_posix_count = 0;
static int32_t g_ws_posix_last_rc = -1;

int64_t pion_cli_spawn_ws_worker(const char *exe, const char *spec_path,
                                 const char *res_path, const char *expected_fp,
                                 const char *parent_pid_str) {
    if (!exe || !*exe || !spec_path || !res_path || !expected_fp || !parent_pid_str) return -1;
    if (g_ws_posix_count >= 128) return -1;
    char *argv[11];
    argv[0] = (char *)exe;
    argv[1] = (char *)"--internal-ws-pkg-worker";
    argv[2] = (char *)"--spec";
    argv[3] = (char *)spec_path;
    argv[4] = (char *)"--result";
    argv[5] = (char *)res_path;
    argv[6] = (char *)"--expected-fp";
    argv[7] = (char *)expected_fp;
    argv[8] = (char *)"--parent-pid";
    argv[9] = (char *)parent_pid_str;
    argv[10] = NULL;
    pid_t pid = 0;
    int err = posix_spawn(&pid, exe, NULL, NULL, argv, environ);
    if (err != 0 || pid <= 0) return -1;
    g_ws_posix_pids[g_ws_posix_count++] = pid;
    return (int64_t)pid;
}

/* The overlapped `c_sources` runner (`pionc --internal-cstub-runner`): at
 * most one at a time. It leads a process group of its own, which every
 * compiler it starts joins, so the group can be killed as a whole. Its
 * outcome travels in a result file. The DAG's `pion_cli_wait_any_ws_worker`
 * may see it exit first: it then reaps it through `pion_cli_cstub_reap`
 * (recording the status), so no pid is waited on or signalled after reaping. */
static pid_t   g_cstub_pid = 0;
static int     g_cstub_reaped = 0;
static int32_t g_cstub_status = -1;
/* Write end of the runner's parent-death pipe: only this process holds it
 * (close-on-exec, closed in fork workers), so the runner reads EOF as soon as
 * this process is gone, however it ended. */
static int     g_cstub_pipe_w = -1;

static void pion_cli_cstub_close_pipe(void) {
    if (g_cstub_pipe_w >= 0) {
        close(g_cstub_pipe_w);
        g_cstub_pipe_w = -1;
    }
}

static int32_t pion_cli_decode_status(int status) {
    if (WIFEXITED(status)) return (int32_t)WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return (int32_t)(128 + WTERMSIG(status));
    return 1;
}

/* Reaps the runner. With `kill_group`, or when it ended other than by exit 0
 * (it may have left compilers running), kills its process group first, while
 * the unreaped runner still holds the group's id. */
static void pion_cli_cstub_reap(int kill_group) {
    pid_t pid = g_cstub_pid;
    if (pid <= 1 || g_cstub_reaped) return;
    if (!kill_group) {
        siginfo_t si;
        memset(&si, 0, sizeof si);
        int r;
        do {
            r = waitid(P_PID, (id_t)pid, &si, WEXITED | WNOWAIT);
        } while (r != 0 && errno == EINTR);
        if (r != 0 && errno == ECHILD) {
            g_cstub_reaped = 1;
            g_cstub_status = -1;
            pion_cli_cstub_close_pipe();
            return;
        }
        /* Another waitid failure: reap it below without the peek. */
        kill_group = r == 0 && !(si.si_code == CLD_EXITED && si.si_status == 0);
    }
    if (kill_group) (void)kill(-pid, SIGKILL);
    int status = 0;
    pid_t w;
    do {
        w = waitpid(pid, &status, 0);
    } while (w < 0 && errno == EINTR);
    g_cstub_reaped = 1;
    g_cstub_status = w == pid ? pion_cli_decode_status(status) : -1;
    pion_cli_cstub_close_pipe();
}

int64_t pion_cli_spawn_cstub_runner(const char *exe, const char *spec_path,
                                    const char *res_path, const char *parent_pid_str) {
    if (!exe || !*exe || !spec_path || !res_path || !parent_pid_str) return -1;
    if (g_cstub_pid > 0) return -1;
    /* The runner inherits the read end (not close-on-exec); the write end
     * stays here alone. */
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    if (fcntl(pfd[1], F_SETFD, FD_CLOEXEC) != 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    char fd_str[24];
    snprintf(fd_str, sizeof fd_str, "%d", pfd[0]);
    char *argv[11];
    argv[0] = (char *)exe;
    argv[1] = (char *)"--internal-cstub-runner";
    argv[2] = (char *)"--spec";
    argv[3] = (char *)spec_path;
    argv[4] = (char *)"--result";
    argv[5] = (char *)res_path;
    argv[6] = (char *)"--parent-pid";
    argv[7] = (char *)parent_pid_str;
    argv[8] = (char *)"--parent-fd";
    argv[9] = fd_str;
    argv[10] = NULL;
    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr) != 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    int err = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    if (err == 0) err = posix_spawnattr_setpgroup(&attr, 0);
    pid_t pid = 0;
    if (err == 0) err = posix_spawn(&pid, exe, NULL, &attr, argv, environ);
    posix_spawnattr_destroy(&attr);
    close(pfd[0]);
    if (err != 0 || pid <= 1) {
        close(pfd[1]);
        return -1;
    }
    g_cstub_pipe_w = pfd[1];
    g_cstub_pid = pid;
    g_cstub_reaped = 0;
    g_cstub_status = -1;
    return (int64_t)pid;
}

/* Waits for the runner `pid` (the one `pion_cli_spawn_cstub_runner` started)
 * and returns its exit code (128 + signal), or -1. `terminate` first kills
 * its process group: the runner and every compiler it started. */
int32_t pion_cli_wait_cstub_runner(int64_t pid, int32_t terminate) {
    if (pid <= 1 || g_cstub_pid <= 1 || (pid_t)pid != g_cstub_pid) return -1;
    pion_cli_cstub_reap(terminate != 0);
    int32_t st = g_cstub_status;
    g_cstub_pid = 0;
    g_cstub_reaped = 0;
    g_cstub_status = -1;
    return st;
}

static void *pion_cli_parent_pipe_watch_thread(void *arg) {
    int fd = (int)(intptr_t)arg;
    char b;
    ssize_t n;
    do {
        n = read(fd, &b, 1);
    } while (n < 0 && errno == EINTR);
    /* EOF (or a broken pipe): the parent is gone. Take the whole process
     * group, this runner and every compiler it started, down with it. */
    pid_t self = getpid();
    if (self > 1 && getpgrp() == self) (void)kill(-self, SIGKILL);
    _exit(86);
    return NULL;
}

/* In the runner: `parent_fd` is the read end of the parent-death pipe
 * (`pion_cli_spawn_cstub_runner`). Marks it close-on-exec (no compiler
 * inherits it) and watches it on a thread; 0, or -1 when this process does
 * not lead its own process group or the watch cannot start. */
int32_t pion_cli_watch_parent_pgroup(int64_t parent_fd) {
    pid_t self = getpid();
    if (parent_fd < 0 || parent_fd > INT32_MAX || self <= 1 || getpgrp() != self) return -1;
    int fd = (int)parent_fd;
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) return -1;
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&th, &attr, pion_cli_parent_pipe_watch_thread, (void *)(intptr_t)fd);
    pthread_attr_destroy(&attr);
    return rc == 0 ? 0 : -1;
}

int64_t pion_cli_wait_any_ws_worker(void) {
    if (g_ws_posix_count <= 0) return -1;
    for (;;) {
        pid_t target = -1;
        if (g_cstub_pid > 1 && !g_cstub_reaped) {
            /* Peek first and reap exactly the child seen: the runner is
             * reaped only through `pion_cli_cstub_reap`. */
            siginfo_t si;
            memset(&si, 0, sizeof si);
            if (waitid(P_ALL, 0, &si, WEXITED | WNOWAIT) != 0) {
                if (errno == EINTR) continue;
                if (errno == ECHILD) return -1;
                /* Another waitid failure: wait for a registered worker
                 * only, never for the runner. */
                target = g_ws_posix_pids[0];
            } else if (si.si_pid == g_cstub_pid) {
                pion_cli_cstub_reap(0);
                continue;
            } else if (si.si_pid > 0) {
                target = si.si_pid;
            }
        }
        int status = 0;
        pid_t w = waitpid(target, &status, 0);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (g_cstub_pid > 1 && !g_cstub_reaped && w == g_cstub_pid) {
            /* Reaped here after all: record it, no signal may follow. */
            g_cstub_reaped = 1;
            g_cstub_status = pion_cli_decode_status(status);
            pion_cli_cstub_close_pipe();
            continue;
        }
        for (int i = 0; i < g_ws_posix_count; i++) {
            if (g_ws_posix_pids[i] == w) {
                g_ws_posix_count--;
                g_ws_posix_pids[i] = g_ws_posix_pids[g_ws_posix_count];
                if (WIFEXITED(status)) {
                    g_ws_posix_last_rc = (int32_t)WEXITSTATUS(status);
                } else if (WIFSIGNALED(status)) {
                    g_ws_posix_last_rc = (int32_t)(128 + WTERMSIG(status));
                } else {
                    g_ws_posix_last_rc = 1;
                }
                return (int64_t)w;
            }
        }
    }
}

int64_t pion_cli_try_wait_any_ws_worker(void) {
    for (int i = 0; i < g_ws_posix_count; i++) {
        pid_t target = g_ws_posix_pids[i];
        int status = 0;
        pid_t w;
        do {
            w = waitpid(target, &status, WNOHANG);
        } while (w < 0 && errno == EINTR);
        if (w == target || (w < 0 && errno == ECHILD)) {
            g_ws_posix_count--;
            g_ws_posix_pids[i] = g_ws_posix_pids[g_ws_posix_count];
            if (w == target) {
                if (WIFEXITED(status)) {
                    g_ws_posix_last_rc = (int32_t)WEXITSTATUS(status);
                } else if (WIFSIGNALED(status)) {
                    g_ws_posix_last_rc = (int32_t)(128 + WTERMSIG(status));
                } else {
                    g_ws_posix_last_rc = 1;
                }
            } else {
                g_ws_posix_last_rc = 1;
            }
            return (int64_t)target;
        }
    }
    return 0;
}

int32_t pion_cli_last_ws_worker_rc(void) {
    return g_ws_posix_last_rc;
}

int32_t pion_cli_can_reap_children(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    if (sigaction(SIGCHLD, NULL, &sa) != 0) return 1;
    if (sa.sa_handler == SIG_IGN) return 0;
#ifdef SA_NOCLDWAIT
    if ((sa.sa_flags & SA_NOCLDWAIT) != 0) return 0;
#endif
    return 1;
}

/* Copy-on-write emit workers. The driver forks only while it runs a single
 * thread, after type checking, so every child reads the prepared package as
 * a private snapshot instead of a serialized copy. Children talk to the
 * parent only through `pion_cli_pipe` records and files, never touch the
 * parent's stdio buffers, and leave with `pion_cli_exit_worker` (_exit: no
 * atexit handlers, no flush). -1 when fork fails. */
int64_t pion_cli_fork_worker(void) {
#ifdef __linux__
    /* Refuse unless this process runs exactly one thread (field 20 of
     * /proc/self/stat), so no lock can be held by a thread the child lacks. */
    char buf[1024];
    int fd = open("/proc/self/stat", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n;
    do {
        n = read(fd, buf, sizeof buf - 1);
    } while (n < 0 && errno == EINTR);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    char *p = strrchr(buf, ')');
    int field = 2;
    while (p && field < 20) {
        p = strchr(p + 1, ' ');
        field++;
    }
    if (!p || strtol(p + 1, NULL, 10) != 1) return -1;
#elif defined(__APPLE__)
    /* The same check through Mach (counts the parent-watch thread too). */
    thread_act_array_t ths = NULL;
    mach_msg_type_number_t nth = 0;
    if (task_threads(mach_task_self(), &ths, &nth) != KERN_SUCCESS) return -1;
    for (mach_msg_type_number_t i = 0; i < nth; i++) {
        (void)mach_port_deallocate(mach_task_self(), ths[i]);
    }
    (void)vm_deallocate(mach_task_self(), (vm_address_t)ths, (vm_size_t)nth * sizeof ths[0]);
    if (nth != 1) return -1;
#else
    return -1;
#endif
    /* Nothing buffered may be written twice, once by each process. */
    if (fflush(NULL) == EOF) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        /* Only the parent may hold the runner's parent-death pipe. */
        pion_cli_cstub_close_pipe();
        /* A closed event pipe reaches the worker as EPIPE. Keep the
         * parent's signal disposition unchanged. */
        struct sigaction sa = {0};
        sa.sa_handler = SIG_IGN;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGPIPE, &sa, NULL) != 0) _exit(1);
    }
    return (int64_t)pid;
}

void pion_cli_exit_worker(int32_t code) {
    _exit(code);
}

/* Reaps exactly `pid`: its exit code, 128 + signal, or -1. */
int32_t pion_cli_wait_worker(int64_t pid) {
    int status = 0;
    for (;;) {
        pid_t w = waitpid((pid_t)pid, &status, 0);
        if (w == (pid_t)pid) break;
        if (w < 0 && errno == EINTR) continue;
        return -1;
    }
    if (WIFEXITED(status)) return (int32_t)WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return (int32_t)(128 + WTERMSIG(status));
    return 1;
}

/* A close-on-exec pipe as `(read_fd << 32) | write_fd`, or -1. No concurrent
 * spawn can inherit it: Linux sets the flag with the pipe, and macOS, which has
 * no pipe2, spawns with POSIX_SPAWN_CLOEXEC_DEFAULT. With `nonblock_write`, a write into a full pipe fails instead of
 * waiting for a reader. */
int64_t pion_cli_pipe(int32_t nonblock_write) {
    int fds[2];
#ifdef __linux__
    if (pipe2(fds, O_CLOEXEC) != 0) return -1;
#else
    if (pipe(fds) != 0) return -1;
#endif
    if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) != 0 || fcntl(fds[1], F_SETFD, FD_CLOEXEC) != 0) {
        close(fds[0]);
        close(fds[1]);
        return -1;
    }
    if (nonblock_write) {
        int fl = fcntl(fds[1], F_GETFL);
        if (fl < 0 || fcntl(fds[1], F_SETFL, fl | O_NONBLOCK) != 0) {
            close(fds[0]);
            close(fds[1]);
            return -1;
        }
    }
    return ((int64_t)fds[0] << 32) | (int64_t)(uint32_t)fds[1];
}

/* One 4-byte record per write (< PIPE_BUF, so atomic among writers, and
 * readers that only ever read 4 bytes never split one).
 * Returns: 0 on success, 1 on EAGAIN/EWOULDBLOCK (non-blocking pipe full),
 * -1 on EPIPE or other fatal write error. Blocks SIGPIPE for the duration of
 * write() and consumes any newly-generated SIGPIPE so callers never die with
 * SIGPIPE while preserving the process's global SIGPIPE disposition. */
int32_t pion_cli_pipe_put(int64_t fd, int32_t v) {
    sigset_t sp_set, old_mask;
    sigemptyset(&sp_set);
    sigaddset(&sp_set, SIGPIPE);
    int blocked = (pthread_sigmask(SIG_BLOCK, &sp_set, &old_mask) == 0);
    int was_blocked = blocked && (sigismember(&old_mask, SIGPIPE) == 1);
    int32_t rc = -1;
    for (;;) {
        ssize_t n = write((int)fd, &v, sizeof v);
        if (n == (ssize_t)sizeof v) {
            rc = 0;
            break;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            rc = 1;
            break;
        }
        if (n < 0 && errno == EPIPE && blocked && !was_blocked) {
            sigset_t pend;
            sigemptyset(&pend);
            if (sigpending(&pend) == 0 && sigismember(&pend, SIGPIPE) == 1) {
                int sig = 0;
                (void)sigwait(&sp_set, &sig);
            }
        }
        rc = -1;
        break;
    }
    if (blocked) {
        (void)pthread_sigmask(SIG_SETMASK, &old_mask, NULL);
    }
    return rc;
}

/* The next non-negative record, or -1 at end of file or on an error. */
int32_t pion_cli_pipe_get(int64_t fd) {
    int32_t v = 0;
    size_t got = 0;
    while (got < sizeof v) {
        ssize_t n = read((int)fd, (char *)&v + got, sizeof v - got);
        if (n > 0) {
            got += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return -1;
        }
    }
    return v < 0 ? -1 : v;
}

static int g_ws_fork_live_fds[64];
static int g_ws_fork_live_count = 0;

void pion_cli_fork_live_clear(void) {
    g_ws_fork_live_count = 0;
}

void pion_cli_fork_live_add(int64_t fd) {
    if (fd >= 0 && g_ws_fork_live_count < 64) {
        g_ws_fork_live_fds[g_ws_fork_live_count++] = (int)fd;
    }
}

/* Waits for either a 4-byte record on `events_rd` or any registered worker
 * liveness pipe closing (POLLHUP/POLLERR). Returns: >= 0 event value, -1 on
 * events_rd EOF/error, -2 when a worker liveness pipe closed while events_rd
 * has no remaining readable data, -3 on timeout or interrupted timed wait. */
int32_t pion_cli_pipe_get_watched_timeout(int64_t events_rd, int32_t timeout_ms) {
    int to = timeout_ms < 0 ? -1 : (int)timeout_ms;
    struct pollfd pfds[65];
    for (;;) {
        int nfds = 0;
        pfds[nfds].fd = (int)events_rd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
        for (int i = 0; i < g_ws_fork_live_count && nfds < 65; i++) {
            pfds[nfds].fd = g_ws_fork_live_fds[i];
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        int r = poll(pfds, (nfds_t)nfds, to);
        if (r < 0) {
            if (errno == EINTR) {
                if (to >= 0) return -3;
                continue;
            }
            return -1;
        }
        if (r == 0) return -3;
        if (pfds[0].revents & POLLIN) {
            return pion_cli_pipe_get(events_rd);
        }
        if (pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) {
            return -1;
        }
        for (int i = 1; i < nfds; i++) {
            if (pfds[i].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
                return -2;
            }
        }
    }
}

int32_t pion_cli_pipe_get_watched(int64_t events_rd) {
    return pion_cli_pipe_get_watched_timeout(events_rd, -1);
}

void pion_cli_fd_close(int64_t fd) {
    if (fd >= 0) (void)close((int)fd);
}

/* lstat kind without following links: 0 confirmed missing (ENOENT), 1
 * regular file, 2 directory, 3 symlink, 4 other (FIFO, socket, device), -1
 * when the query itself fails (EACCES, ENOTDIR, EIO, ...) — never "missing". */
int32_t pion_fs_lstat_kind(const char *path) {
    if (!path || !*path) return -1;
    struct stat st;
    if (lstat(path, &st) != 0) return errno == ENOENT ? 0 : -1;
    if (S_ISREG(st.st_mode)) return 1;
    if (S_ISDIR(st.st_mode)) return 2;
    if (S_ISLNK(st.st_mode)) return 3;
    return 4;
}

int32_t pion_cli_is_exec_file(const char *path) {
    if (!path || !*path) return 0;
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return (S_ISREG(st.st_mode) && access(path, X_OK) == 0) ? 1 : 0;
}

static int64_t pion_cli_stat_change_ms(const struct stat *st) {
#ifdef __APPLE__
    int64_t m = (int64_t)st->st_mtimespec.tv_sec * 1000LL +
                (int64_t)(st->st_mtimespec.tv_nsec / 1000000L);
    int64_t c = (int64_t)st->st_ctimespec.tv_sec * 1000LL +
                (int64_t)(st->st_ctimespec.tv_nsec / 1000000L);
#else
    int64_t m = (int64_t)st->st_mtim.tv_sec * 1000LL +
                (int64_t)(st->st_mtim.tv_nsec / 1000000L);
    int64_t c = (int64_t)st->st_ctim.tv_sec * 1000LL +
                (int64_t)(st->st_ctim.tv_nsec / 1000000L);
#endif
    return m >= c ? m : c;
}

int64_t pion_cli_path_change_ms(const char *path) {
    if (!path || !*path) return -1;
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    return pion_cli_stat_change_ms(&st);
}

int64_t pion_cli_lpath_change_ms(const char *path) {
    if (!path || !*path) return -1;
    struct stat st;
    if (lstat(path, &st) != 0) return -1;
    return pion_cli_stat_change_ms(&st);
}

char *pion_cli_lpath_identity(const char *path) {
    if (!path || !*path) return NULL;
    struct stat st;
    if (lstat(path, &st) != 0) return NULL;
    char kind = S_ISLNK(st.st_mode) ? 'l'
              : S_ISDIR(st.st_mode) ? 'd'
              : S_ISREG(st.st_mode) ? 'f' : 'o';
    char buf[96];
    int n = snprintf(buf, sizeof(buf), "%c:%llx:%llx",
                     kind,
                     (unsigned long long)st.st_dev,
                     (unsigned long long)st.st_ino);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return NULL;
    return pion_cli_strdup(buf);
}

/* Fingerprint of a regular file for the driver's hash caches:
 * "<s|r>:<dev>:<ino>:<size>:<mtime ns>:<ctime ns>" (hex), NULL if `path` is
 * not a regular file. Any write moves ctime to "now" (userspace cannot set
 * it), so an unchanged fingerprint means unchanged content -- unless the file
 * changed again within the timestamp granularity of its last change. Such a
 * file is "r" (racy): changed less than `racy_ms` ago (at least 5 s when both
 * timestamps have a zero nanosecond part, i.e. a coarse file system or clock),
 * and the caller must hash it and not cache the result. A clock running
 * behind the file's timestamps also reads as racy. */
static void pion_cli_stat_times(const struct stat *st, int64_t *m_ns_out, int64_t *c_ns_out, int64_t *mn_out, int64_t *cn_out) {
#ifdef __APPLE__
    int64_t ms = (int64_t)st->st_mtimespec.tv_sec, mn = (int64_t)st->st_mtimespec.tv_nsec;
    int64_t cs = (int64_t)st->st_ctimespec.tv_sec, cn = (int64_t)st->st_ctimespec.tv_nsec;
#else
    int64_t ms = (int64_t)st->st_mtim.tv_sec, mn = (int64_t)st->st_mtim.tv_nsec;
    int64_t cs = (int64_t)st->st_ctim.tv_sec, cn = (int64_t)st->st_ctim.tv_nsec;
#endif
    *m_ns_out = ms * 1000000000LL + mn;
    *c_ns_out = cs * 1000000000LL + cn;
    *mn_out = mn;
    *cn_out = cn;
}

static int pion_cli_stat_same(const struct stat *a, const struct stat *b) {
    int64_t am, ac, amn, acn, bm, bc, bmn, bcn;
    pion_cli_stat_times(a, &am, &ac, &amn, &acn);
    pion_cli_stat_times(b, &bm, &bc, &bmn, &bcn);
    return a->st_dev == b->st_dev &&
           a->st_ino == b->st_ino &&
           a->st_size == b->st_size &&
           am == bm && ac == bc;
}

static int pion_cli_format_stat_fp_struct(const struct stat *st, int64_t racy_ms, char *buf, size_t cap) {
    if (!S_ISREG(st->st_mode)) return 0;
    int64_t m_ns, c_ns, mn, cn;
    pion_cli_stat_times(st, &m_ns, &c_ns, &mn, &cn);
    int64_t chg = m_ns > c_ns ? m_ns : c_ns;
    struct timespec now;
    int racy = 1;
    if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
        int64_t now_ns = (int64_t)now.tv_sec * 1000000000LL + (int64_t)now.tv_nsec;
        int64_t window = racy_ms > 0 ? racy_ms * 1000000LL : 0;
        if (racy_ms > 0 && mn == 0 && cn == 0 && window < 5000000000LL) window = 5000000000LL;
        racy = now_ns < chg || now_ns - chg < window;
    }
    int n = snprintf(buf, cap, "%c:%llx:%llx:%llx:%llx:%llx",
                     racy ? 'r' : 's',
                     (unsigned long long)st->st_dev,
                     (unsigned long long)st->st_ino,
                     (unsigned long long)st->st_size,
                     (unsigned long long)m_ns,
                     (unsigned long long)c_ns);
    return n > 0 && (size_t)n < cap;
}

char *pion_cli_stat_fp(const char *path, int64_t racy_ms) {
    if (!path || !*path) return NULL;
    struct stat st;
    if (stat(path, &st) != 0) return NULL;
    char buf[128];
    if (!pion_cli_format_stat_fp_struct(&st, racy_ms, buf, sizeof(buf))) return NULL;
    return pion_cli_strdup(buf);
}

/* Open a regular file once, fstat before and after reading its full content on
 * that same fd, and return "<fp>\n<content>" where <fp> is non-empty (`s:...`)
 * only when pre-read and post-read fstat match, size equals bytes read, and the
 * file is outside `racy_ms`. Returns NULL on error, non-regular file, >128 MiB,
 * or embedded NUL so callers fall back to `fs_read` without recording `hstat/`. */
char *pion_cli_read_file_with_fp(const char *path, int64_t racy_ms) {
    if (!path || !*path) return NULL;
    int fd;
    do {
        fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return NULL;
    struct stat st1;
    if (fstat(fd, &st1) != 0 || !S_ISREG(st1.st_mode) || st1.st_size < 0 ||
        (uint64_t)st1.st_size > (128ULL << 20)) {
        close(fd);
        return NULL;
    }
    char fp1[128];
    int ok1 = pion_cli_format_stat_fp_struct(&st1, racy_ms, fp1, sizeof(fp1));
    size_t cap = (size_t)st1.st_size + 64u;
    if (cap < 256u) cap = 256u;
    char *body = (char *)malloc(cap);
    if (!body) {
        close(fd);
        return NULL;
    }
    size_t total = 0;
    for (;;) {
        if (total == cap) {
            if (cap >= (128u << 20)) {
                free(body);
                close(fd);
                return NULL;
            }
            size_t ncap = cap * 2u;
            if (ncap > (128u << 20)) ncap = (128u << 20);
            char *nb = (char *)realloc(body, ncap);
            if (!nb) {
                free(body);
                close(fd);
                return NULL;
            }
            body = nb;
            cap = ncap;
        }
        ssize_t r = read(fd, body + total, cap - total);
        if (r > 0) {
            total += (size_t)r;
        } else if (r == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            free(body);
            close(fd);
            return NULL;
        }
    }
    struct stat st2;
    int ok2 = (fstat(fd, &st2) == 0);
    close(fd);
    if (total > 0 && memchr(body, '\0', total) != NULL) {
        free(body);
        return NULL;
    }
    int use_fp = ok1 && ok2 && fp1[0] == 's' &&
                 pion_cli_stat_same(&st1, &st2) &&
                 (uint64_t)st1.st_size == (uint64_t)total;
    int is_racy = !use_fp && ok1 && ok2 && fp1[0] == 'r' &&
                  pion_cli_stat_same(&st1, &st2) &&
                  (uint64_t)st1.st_size == (uint64_t)total;
    size_t fp_len = use_fp ? strlen(fp1) : (is_racy ? 2u : 0u);
    char *out = (char *)malloc(fp_len + 1u + total + 1u);
    if (!out) {
        free(body);
        return NULL;
    }
    if (use_fp) memcpy(out, fp1, fp_len);
    else if (is_racy) memcpy(out, "r:", 2u);
    out[fp_len] = '\n';
    if (total > 0) memcpy(out + fp_len + 1u, body, total);
    out[fp_len + 1u + total] = '\0';
    free(body);
    return out;
}

int32_t pion_cli_lpath_is_coarse(const char *path) {
    if (!path || !*path) return 1;
    struct stat st;
    if (lstat(path, &st) != 0) return 1;
#ifdef __APPLE__
    return (st.st_mtimespec.tv_nsec == 0 && st.st_ctimespec.tv_nsec == 0) ? 1 : 0;
#else
    return (st.st_mtim.tv_nsec == 0 && st.st_ctim.tv_nsec == 0) ? 1 : 0;
#endif
}

int32_t pion_cli_is_native_exe(const char *path) {
    if (!path || !*path) return 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    unsigned char b[4] = {0, 0, 0, 0};
    ssize_t got = read(fd, b, 4);
    close(fd);
    if (got < 2) return 0;
    if (b[0] == 'M' && b[1] == 'Z') return 1;
    if (got < 4) return 0;
    if (b[0] == 0x7fu && b[1] == 'E' && b[2] == 'L' && b[3] == 'F') return 1;
    if ((b[0] == 0xfeu && b[1] == 0xedu && b[2] == 0xfau && (b[3] == 0xceu || b[3] == 0xcfu)) ||
        ((b[0] == 0xceu || b[0] == 0xcfu) && b[1] == 0xfau && b[2] == 0xedu && b[3] == 0xfeu) ||
        (b[0] == 0xcau && b[1] == 0xfeu && b[2] == 0xbau && b[3] == 0xbeu) ||
        (b[0] == 0xbeu && b[1] == 0xbau && b[2] == 0xfeu && b[3] == 0xcau)) {
        return 1;
    }
    return 0;
}

char *pion_fs_readlink(const char *path) {
    if (!path || !*path) return NULL;
    return pion_cli_readlink(path);
}

/* Runs a child for `pionc test`: `argv_blob` holds `argv_len` bytes of
 * NUL-terminated arguments (argv[0] resolved through PATH); the child's
 * environment is this process's with the NUL-terminated `env_blob` edits
 * applied (`KEY=VALUE` sets, a bare `KEY` removes; at most 64); its stdin
 * is the null device. `capture` = 1 pipes stdout into the returned malloc'd
 * buffer (`*out_len` bytes, free with `pion_cli_free_buf`; stderr inherited),
 * 2 pipes stdout and stderr into that one buffer (interleaved as written)
 * but keeps only the first PION_CLI_CAPTURE2_MAX + 1 bytes (one byte past
 * the limit marks dropped output; the rest is read and discarded so the
 * child never blocks), 3 pipes stdout unbounded into the returned buffer and
 * redirects stderr to the null device (`/dev/null` / `NUL`), 5 is 3 with
 * stderr's tail appended (see `PION_CLI_ERR_TAIL`), 7 is 2 without the
 * limit, and 0 inherits
 * stdout and returns NULL. `*exit_code_out` is the exit code,
 * 128 + signal, or 127 when the child could not be started (returning
 * `<argv[0]>: <strerror>\n` in each mode's format for stderr-capturing modes
 * 2, 4, 5, 6 and 7, or NULL for modes 0, 1 and 3). */
#if !defined(__linux__) && !defined(__APPLE__)
static pthread_mutex_t g_cli_exec_env_mu = PTHREAD_MUTEX_INITIALIZER;
#endif

static int pion_cli_env_key_match(const char *entry, const char *edit) {
    size_t kl = 0;
    while (edit[kl] && edit[kl] != '=') kl++;
    return strncmp(entry, edit, kl) == 0 && entry[kl] == '=';
}

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
    uint8_t tail[PION_CLI_CAPTURE4_TAIL];
    size_t tail_pos;
    int truncated;
} PionCliCap4;

static void pion_cli_cap4_tail_push(PionCliCap4 *c, const uint8_t *data, size_t n);
static int pion_cli_cap4_feed(PionCliCap4 *c, const uint8_t *data, size_t n);
static uint8_t *pion_cli_cap4_finish(PionCliCap4 *c, size_t *out_len);

static int pion_cli_set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return -1;
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static ssize_t pion_cli_write_nosigpipe(int fd, const void *buf, size_t count) {
#ifdef F_SETNOSIGPIPE
    /* Caller sets F_SETNOSIGPIPE on fd; write() returns EPIPE directly with no SIGPIPE. */
    ssize_t n;
    for (;;) {
        n = write(fd, buf, count);
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    return n;
#else
    sigset_t sp_set, old_mask;
    sigemptyset(&sp_set);
    sigaddset(&sp_set, SIGPIPE);
    int blocked = (pthread_sigmask(SIG_BLOCK, &sp_set, &old_mask) == 0);
    int was_blocked = blocked && (sigismember(&old_mask, SIGPIPE) == 1);
    ssize_t n;
    for (;;) {
        n = write(fd, buf, count);
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    int saved_errno = errno;
    if (n < 0 && saved_errno == EPIPE && blocked && !was_blocked) {
        /* Non-blocking zero-timeout drain: never blocks even if another thread
         * consumed a process-directed SIGPIPE concurrently. */
        struct timespec zero_ts;
        zero_ts.tv_sec = 0;
        zero_ts.tv_nsec = 0;
        while (sigtimedwait(&sp_set, NULL, &zero_ts) < 0 && errno == EINTR) {}
    }
    if (blocked) {
        (void)pthread_sigmask(SIG_SETMASK, &old_mask, NULL);
    }
    errno = saved_errno;
    return n;
#endif
}

/* An unlinked close-on-exec temporary file for capture mode 5's stderr, or -1. */
static int pion_cli_err_tmpfile(void) {
    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = "/tmp";
    char path[4096];
    int n = snprintf(path, sizeof(path), "%s/pion-test-err-XXXXXX", dir);
    if (n <= 0 || (size_t)n >= sizeof(path)) return -1;
#ifdef __linux__
    int fd = mkostemp(path, O_CLOEXEC);
#else
    int fd = mkstemp(path);
    if (fd >= 0) (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif
    if (fd >= 0) (void)unlink(path);
    return fd;
}

static int64_t pion_cli_mono_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

static const char *pion_cli_strerror_msg(int err, char *buf, size_t cap) {
#if defined(__GLIBC__) && defined(_GNU_SOURCE)
    const char *m = strerror_r(err, buf, cap);
    if (m && m[0]) return m;
#else
    if (strerror_r(err, buf, cap) == 0 && buf[0]) return buf;
#endif
    snprintf(buf, cap, "errno %d", err);
    return buf;
}

static uint8_t *pion_cli_spawn_err_buf(const char *prog, int err, int32_t capture, int echo, int64_t *out_len) {
    if (out_len) *out_len = 0;
    if (capture != 2 && capture != 4 && capture != 5 && capture != 7) return NULL;
    char errbuf[128];
    const char *emsg = pion_cli_strerror_msg(err > 0 ? err : EIO, errbuf, sizeof(errbuf));
    const char *p = prog ? prog : "";
    size_t plen = strlen(p);
    size_t elen = strlen(emsg);
    /* Format as "<prog>: <emsg>\n", keeping ": <emsg>\n" intact when capped. */
    size_t suffix_len = 2 + elen + 1;
    size_t max_len = capture == 5 ? (size_t)PION_CLI_ERR_TAIL
                   : capture == 2 ? (size_t)PION_CLI_CAPTURE2_MAX
                   : (size_t)-1;
    if (plen > max_len || max_len - plen < suffix_len) {
        size_t keep = max_len > suffix_len ? max_len - suffix_len : 0;
        while (keep > 0 && ((unsigned char)p[keep] & 0xC0) == 0x80) keep--;
        plen = keep;
    }
    size_t mlen = plen + suffix_len;
    if (mlen > max_len) {
        size_t trim = mlen - max_len;
        if (trim >= elen) return NULL;
        elen -= trim;
        suffix_len = 2 + elen + 1;
        mlen = plen + suffix_len;
    }
    uint8_t *msg = (uint8_t *)malloc(mlen);
    if (!msg) return NULL;
    if (plen > 0) memcpy(msg, p, plen);
    msg[plen] = ':';
    msg[plen + 1] = ' ';
    if (elen > 0) memcpy(msg + plen + 2, emsg, elen);
    msg[plen + 2 + elen] = '\n';
    if (capture == 4) {
        PionCliCap4 c4;
        memset(&c4, 0, sizeof(c4));
        int ok4 = pion_cli_cap4_feed(&c4, msg, mlen);
        free(msg);
        if (!ok4) return NULL;
        size_t len = 0;
        uint8_t *res = pion_cli_cap4_finish(&c4, &len);
        if (out_len) *out_len = (int64_t)len;
        return res;
    }
    if (capture == 5) {
        size_t len = 0, cap = mlen + 4;
        uint8_t *res = (uint8_t *)malloc(cap);
        if (!res) { free(msg); return NULL; }
        res = pion_cli_err_tail_append(res, &len, &cap, msg, mlen);
        free(msg);
        if (res && out_len) *out_len = (int64_t)len;
        return res;
    }
    if (echo) pion_cli_echo_stderr(msg, mlen);
    if (out_len) *out_len = (int64_t)mlen;
    return msg;
}

/* The output of a child until it exits. A process it left behind may hold the
 * pipe open for good, and may keep writing: so the child is looked at every
 * 50 ms by the clock, and once it is gone only the `left` bytes that were in the
 * pipe then are read. All the child wrote is among them. */
typedef struct {
    int fd;
    pid_t pid;
    int64_t deadline_ms; /* 0 = none */
    int64_t check_ms;
    int64_t left; /* -1 while the child runs */
} PionCliChildOut;

/* Reads up to `n` bytes: 0 = end, -1 = the deadline passed. The child stays
 * unreaped. */
static ssize_t pion_cli_child_read(PionCliChildOut *o, uint8_t *dst, size_t n) {
    while (o->left != 0) {
        int64_t wait_ms = 0;
        if (o->left < 0) {
            int64_t now = pion_cli_mono_ms();
            int late = o->deadline_ms > 0 && now >= o->deadline_ms;
            if (late || now >= o->check_ms) {
                siginfo_t si;
                memset(&si, 0, sizeof(si));
                int wr = waitid(P_PID, (id_t)o->pid, &si, WEXITED | WNOHANG | WNOWAIT);
                if (wr < 0 && errno == EINTR) continue;
                /* ECHILD: SIGCHLD is ignored, so nothing is left to wait for. */
                if (wr < 0 ? errno == ECHILD : si.si_pid == o->pid) {
                    int avail = 0;
                    o->left = ioctl(o->fd, FIONREAD, &avail) == 0 ? avail : 1 << 20;
                    continue;
                }
                if (late) return -1;
                o->check_ms = now + 50;
            }
            wait_ms = o->check_ms - now;
            if (o->deadline_ms > 0 && o->deadline_ms - now < wait_ms) wait_ms = o->deadline_ms - now;
        }
        struct pollfd pf = {o->fd, POLLIN, 0};
        int pr = poll(&pf, 1, (int)wait_ms);
        if (pr < 0 && errno != EINTR) return 0;
        if (pr == 0 && o->left > 0) return 0;
        if (pr <= 0) continue;
        ssize_t got = read(o->fd, dst, o->left > 0 && (size_t)o->left < n ? (size_t)o->left : n);
        if (got < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (got <= 0) return 0;
        if (o->left > 0) o->left -= got;
        return got;
    }
    return 0;
}

static uint8_t *pion_cli_exec_core_posix(const char *argv_blob, int64_t argv_len, const char *env_blob, int64_t env_len,
                                         const char *stdin_data, int64_t stdin_len, int use_stdin_pipe,
                                         int32_t capture, int64_t timeout_ms, int32_t *exit_code_out, int64_t *out_len) {
    if (exit_code_out) *exit_code_out = 127;
    if (out_len) *out_len = 0;
    if (!argv_blob || argv_len <= 0 || argv_blob[argv_len - 1] != '\0') return NULL;
    if (stdin_len < 0) stdin_len = 0;
    if (stdin_len > 0 && !stdin_data) return NULL;
    /* A descriptor the child keeps under the same number (a test batch's claim pipe). */
    const int keep_fd = capture >> 8;
    capture &= 255;
    const int echo = capture == 6;
    if (echo) capture = 2;
    size_t argc = 0;
    for (int64_t i = 0; i < argv_len; i++) {
        if (argv_blob[i] == '\0') argc++;
    }
    size_t max_edits = 0;
    for (int64_t i = 0; env_blob && i < env_len; i++) {
        if (env_blob[i] == '\0') max_edits++;
    }
    const char **edits = (const char **)calloc(max_edits + 1, sizeof(char *));
    size_t n_edits = 0;
    for (int64_t i = 0; edits && env_blob && i < env_len && n_edits < max_edits;) {
        size_t n = strnlen(env_blob + i, (size_t)(env_len - i));
        if (n > 0 && (int64_t)n < env_len - i) edits[n_edits++] = env_blob + i;
        i += (int64_t)n + 1;
    }
    size_t n_env = 0;
    while (environ && environ[n_env]) n_env++;
    char **argv = (char **)calloc(argc + 1, sizeof(char *));
    char **envp = (char **)calloc(n_env + n_edits + 1, sizeof(char *));
    if (!argv || !envp || !edits) {
        free(argv);
        free(envp);
        free(edits);
        return NULL;
    }
    size_t ai = 0;
    for (int64_t i = 0; i < argv_len; i += (int64_t)strlen(argv_blob + i) + 1) argv[ai++] = (char *)(argv_blob + i);
    size_t ne = 0;
    for (size_t i = 0; i < n_env; i++) {
        int drop = 0;
        for (size_t k = 0; k < n_edits && !drop; k++) drop = pion_cli_env_key_match(environ[i], edits[k]);
        if (!drop) envp[ne++] = environ[i];
    }
    for (size_t k = 0; k < n_edits; k++) {
        if (strchr(edits[k], '=')) envp[ne++] = (char *)edits[k];
    }
    int pfd[2] = {-1, -1};
    int in_pfd[2] = {-1, -1};
    pid_t pid = 0;
    int rc = -1;
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    if (posix_spawn_file_actions_init(&fa) != 0) {
        free(argv);
        free(envp);
        free(edits);
        return NULL;
    }
    if (posix_spawnattr_init(&attr) != 0) {
        posix_spawn_file_actions_destroy(&fa);
        free(argv);
        free(envp);
        free(edits);
        return NULL;
    }
#if !defined(__linux__) && !defined(__APPLE__)
    pthread_mutex_lock(&g_cli_exec_env_mu);
#endif
    int prc = 0;
    int frc = 0;
    int spawn_err = 0;
    if (use_stdin_pipe) {
#ifdef __linux__
        prc = pipe2(in_pfd, O_CLOEXEC);
#else
        prc = pipe(in_pfd);
        if (prc == 0) {
            (void)fcntl(in_pfd[0], F_SETFD, FD_CLOEXEC);
            (void)fcntl(in_pfd[1], F_SETFD, FD_CLOEXEC);
        }
#endif
        if (prc != 0) spawn_err = errno != 0 ? errno : EIO;
    }
    int err_fd = -1;
    if (prc == 0 && capture == 5) err_fd = pion_cli_err_tmpfile();
    if (prc == 0 && capture) {
#ifdef __linux__
        prc = pipe2(pfd, O_CLOEXEC);
#else
        prc = pipe(pfd);
        if (prc == 0) {
            (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
            (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
        }
#endif
        if (prc != 0) spawn_err = errno != 0 ? errno : EIO;
    }
    const char *prog = argv[0];
    if (prc == 0) {
        frc = use_stdin_pipe
            ? posix_spawn_file_actions_adddup2(&fa, in_pfd[0], STDIN_FILENO)
            : posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
        short sflags = 0;
#ifdef __APPLE__
        /* Lock-free: only the stdio slots reach the child (no other thread's pipe). */
        sflags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
        for (int fd = 1; fd <= 2 && frc == 0; fd++) {
            if (capture && (fd == STDOUT_FILENO || capture >= 2)) continue;
            int fl = fcntl(fd, F_GETFD);
            if (fl >= 0 && !(fl & FD_CLOEXEC)) frc = posix_spawn_file_actions_addinherit_np(&fa, fd);
        }
#endif
#ifdef __APPLE__
        if (keep_fd > 2 && frc == 0) frc = posix_spawn_file_actions_addinherit_np(&fa, keep_fd);
#else
        if (keep_fd > 2 && frc == 0) frc = posix_spawn_file_actions_adddup2(&fa, keep_fd, keep_fd);
#endif
        if (timeout_ms > 0) {
            sflags |= POSIX_SPAWN_SETPGROUP;
            if (frc == 0) frc = posix_spawnattr_setpgroup(&attr, 0);
        }
        if (frc == 0 && sflags != 0) frc = posix_spawnattr_setflags(&attr, sflags);
        if (frc == 0 && capture) frc = posix_spawn_file_actions_adddup2(&fa, pfd[1], STDOUT_FILENO);
        if (frc == 0 && (capture == 2 || capture == 4 || capture == 7)) frc = posix_spawn_file_actions_adddup2(&fa, pfd[1], STDERR_FILENO);
        if (frc == 0 && (capture == 3 || (capture == 5 && err_fd < 0))) {
            frc = posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
        }
        if (frc == 0 && capture == 5 && err_fd >= 0) frc = posix_spawn_file_actions_adddup2(&fa, err_fd, STDERR_FILENO);
        if (frc == 0) {
            rc = posix_spawnp(&pid, prog, &fa, &attr, argv, envp);
            if (rc != 0) spawn_err = rc;
        } else {
            spawn_err = frc;
        }
    }
#if !defined(__linux__) && !defined(__APPLE__)
    pthread_mutex_unlock(&g_cli_exec_env_mu);
#endif
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    free(argv);
    free(envp);
    free(edits);
    if (in_pfd[0] >= 0) close(in_pfd[0]);
    if (pfd[1] >= 0) close(pfd[1]);
    if (prc != 0 || frc != 0 || rc != 0) {
        if (in_pfd[1] >= 0) close(in_pfd[1]);
        if (pfd[0] >= 0) close(pfd[0]);
        if (err_fd >= 0) close(err_fd);
        return pion_cli_spawn_err_buf(prog, spawn_err, capture, echo, out_len);
    }
    int has_timeout = (timeout_ms > 0);
    int64_t deadline_ms = has_timeout ? (pion_cli_mono_ms() + timeout_ms) : 0;
    int timed_out = 0;
    uint8_t *buf = NULL;
    size_t len = 0;
    if (use_stdin_pipe && in_pfd[1] >= 0 && stdin_len > 0) {
        /* Concurrent non-blocking stdin write + stdout read via poll() to avoid
         * bidirectional pipe deadlock when stdin > PIPE_BUF. */
        (void)pion_cli_set_nonblock(in_pfd[1]);
#ifdef F_SETNOSIGPIPE
        (void)fcntl(in_pfd[1], F_SETNOSIGPIPE, 1);
#endif
        if (capture && pfd[0] >= 0) (void)pion_cli_set_nonblock(pfd[0]);
        size_t in_off = 0;
        size_t in_total = (size_t)stdin_len;
        PionCliCap4 c4;
        int ok4 = 1;
        size_t cap = 4096;
        size_t keep = capture == 2 ? (size_t)PION_CLI_CAPTURE2_MAX + 1 : (size_t)-1;
        if (capture == 4) {
            memset(&c4, 0, sizeof(c4));
        } else if (capture) {
            buf = (uint8_t *)malloc(cap);
        }
        int out_fd = capture ? pfd[0] : -1;
        int in_fd = in_pfd[1];
        while (in_fd >= 0 || out_fd >= 0) {
            struct pollfd pfds[2];
            nfds_t nf = 0;
            int in_idx = -1, out_idx = -1;
            if (in_fd >= 0) {
                in_idx = (int)nf;
                pfds[nf].fd = in_fd;
                pfds[nf].events = POLLOUT;
                pfds[nf].revents = 0;
                nf++;
            }
            if (out_fd >= 0) {
                out_idx = (int)nf;
                pfds[nf].fd = out_fd;
                pfds[nf].events = POLLIN;
                pfds[nf].revents = 0;
                nf++;
            }
            int poll_ms = -1;
            if (has_timeout) {
                int64_t rem = deadline_ms - pion_cli_mono_ms();
                if (rem <= 0) {
                    timed_out = 1;
                    break;
                }
                poll_ms = rem > INT_MAX ? INT_MAX : (int)rem;
            }
            int pr = poll(pfds, nf, poll_ms);
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pr == 0 && has_timeout) {
                if (pion_cli_mono_ms() >= deadline_ms) {
                    timed_out = 1;
                    break;
                }
                continue;
            }
            if (in_idx >= 0 && (pfds[in_idx].revents & (POLLOUT | POLLERR | POLLHUP | POLLNVAL))) {
                if (pfds[in_idx].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    close(in_fd);
                    in_fd = -1;
                } else {
                    ssize_t w = pion_cli_write_nosigpipe(in_fd, stdin_data + in_off, in_total - in_off);
                    if (w > 0) {
                        in_off += (size_t)w;
                        if (in_off >= in_total) {
                            close(in_fd);
                            in_fd = -1;
                        }
                    } else if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                        close(in_fd);
                        in_fd = -1;
                    }
                }
            }
            if (out_idx >= 0 && (pfds[out_idx].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) {
                uint8_t chunk[4096];
                ssize_t got = read(out_fd, chunk, sizeof(chunk));
                if (got > 0) {
                    if (capture == 4) {
                        if (ok4) ok4 = pion_cli_cap4_feed(&c4, chunk, (size_t)got);
                    } else if (buf && len < keep) {
                        size_t take = (size_t)got;
                        if (take > keep - len) take = keep - len;
                        if (len + take > cap) {
                            while (len + take > cap) cap *= 2;
                            uint8_t *nb = (uint8_t *)realloc(buf, cap);
                            if (!nb) {
                                free(buf);
                                buf = NULL;
                            } else {
                                buf = nb;
                            }
                        }
                        if (buf) {
                            memcpy(buf + len, chunk, take);
                            len += take;
                        }
                    }
                } else if (got == 0 || (got < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    close(out_fd);
                    out_fd = -1;
                }
            }
        }
        if (in_fd >= 0) close(in_fd);
        if (out_fd >= 0) close(out_fd);
        if (capture == 4) {
            if (ok4) buf = pion_cli_cap4_finish(&c4, &len);
            else free(c4.buf);
        }
    } else {
        if (in_pfd[1] >= 0) close(in_pfd[1]);
        if (capture && has_timeout) (void)pion_cli_set_nonblock(pfd[0]);
        PionCliChildOut out = {pfd[0], pid, deadline_ms, pion_cli_mono_ms() + 50, -1};
        if (capture == 4) {
            PionCliCap4 c4;
            memset(&c4, 0, sizeof(c4));
            int ok4 = 1;
            while (ok4) {
                uint8_t chunk[4096];
                ssize_t got = pion_cli_child_read(&out, chunk, sizeof(chunk));
                timed_out = got < 0;
                if (got <= 0) break;
                ok4 = pion_cli_cap4_feed(&c4, chunk, (size_t)got);
            }
            close(pfd[0]);
            if (ok4) buf = pion_cli_cap4_finish(&c4, &len);
            else free(c4.buf);
        } else if (capture) {
            size_t cap = 4096;
            size_t keep = capture == 2 ? (size_t)PION_CLI_CAPTURE2_MAX + 1 : (size_t)-1;
            buf = (uint8_t *)malloc(cap);
            while (buf) {
                if (len >= keep) {
                    /* Drain to EOF so the child never blocks on a full pipe. */
                    uint8_t sink[4096];
                    ssize_t got = pion_cli_child_read(&out, sink, sizeof(sink));
                    timed_out = got < 0;
                    if (got <= 0) break;
                    if (echo) pion_cli_echo_stderr(sink, (size_t)got);
                    continue;
                }
                if (len + 4096 > cap) {
                    cap *= 2;
                    uint8_t *nb = (uint8_t *)realloc(buf, cap);
                    if (!nb) { free(buf); buf = NULL; break; }
                    buf = nb;
                }
                size_t want = cap - len < keep - len ? cap - len : keep - len;
                ssize_t got = pion_cli_child_read(&out, buf + len, want);
                timed_out = got < 0;
                if (got <= 0) break;
                if (echo) pion_cli_echo_stderr(buf + len, (size_t)got);
                len += (size_t)got;
            }
            close(pfd[0]);
        }
    }
    int status = 0;
    int32_t code = -1;
    int waited = 0;
    if (timed_out) {
        if (pid > 1) (void)kill(-pid, SIGKILL);
        while (!(waited = waitpid(pid, &status, 0) >= 0)) {
            if (errno != EINTR) break;
        }
    } else if (has_timeout) {
        for (;;) {
            pid_t wr = waitpid(pid, &status, WNOHANG);
            if (wr > 0) { waited = 1; break; }
            if (wr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            int64_t rem = deadline_ms - pion_cli_mono_ms();
            if (rem <= 0) {
                timed_out = 1;
                if (pid > 1) (void)kill(-pid, SIGKILL);
                while (!(waited = waitpid(pid, &status, 0) >= 0)) {
                    if (errno != EINTR) break;
                }
                break;
            }
            struct timespec sl;
            int64_t step = rem < 5 ? rem : 5;
            sl.tv_sec = 0;
            sl.tv_nsec = (long)(step * 1000000);
            (void)nanosleep(&sl, NULL);
        }
    } else {
        while (!(waited = waitpid(pid, &status, 0) >= 0)) {
            if (errno != EINTR) break;
        }
    }
    if (timed_out) code = 124;
    else if (waited && WIFEXITED(status)) code = WEXITSTATUS(status);
    else if (waited && WIFSIGNALED(status)) code = 128 + WTERMSIG(status);
    if (capture == 5) {
        unsigned char tail[PION_CLI_ERR_TAIL];
        size_t tn = 0;
        off_t end = err_fd >= 0 ? lseek(err_fd, 0, SEEK_END) : -1;
        if (end > 0) {
            off_t start = end > PION_CLI_ERR_TAIL ? end - PION_CLI_ERR_TAIL : 0;
            while (start + (off_t)tn < end) {
                ssize_t got = pread(err_fd, tail + tn, (size_t)(end - start) - tn, start + (off_t)tn);
                if (got < 0 && errno == EINTR) continue;
                if (got <= 0) break;
                tn += (size_t)got;
            }
        }
        if (timed_out) tn = pion_cli_err_tail_append_timeout(tail, tn, timeout_ms);
        size_t bcap = len;
        buf = pion_cli_err_tail_append(buf, &len, &bcap, tail, tn);
    }
    if (err_fd >= 0) close(err_fd);
    if (exit_code_out) *exit_code_out = code;
    if (out_len) *out_len = (int64_t)len;
    return buf;
}

uint8_t *pion_cli_exec_env(const char *argv_blob, int64_t argv_len, const char *env_blob, int64_t env_len,
                           int32_t capture, int32_t *exit_code_out, int64_t *out_len) {
    return pion_cli_exec_core_posix(argv_blob, argv_len, env_blob, env_len, NULL, 0, 0, capture, 0, exit_code_out, out_len);
}

uint8_t *pion_cli_exec_env_timeout(const char *argv_blob, int64_t argv_len, const char *env_blob, int64_t env_len,
                                   int32_t capture, int64_t timeout_ms, int32_t *exit_code_out, int64_t *out_len) {
    return pion_cli_exec_core_posix(argv_blob, argv_len, env_blob, env_len, NULL, 0, 0, capture,
                                    timeout_ms > 0 ? timeout_ms : 0, exit_code_out, out_len);
}

uint8_t *pion_cli_exec_stdin(const char *argv_blob, int64_t argv_len, const char *env_blob, int64_t env_len,
                             const char *stdin_data, int64_t stdin_len,
                             int32_t capture, int32_t *exit_code_out, int64_t *out_len) {
    return pion_cli_exec_core_posix(argv_blob, argv_len, env_blob, env_len, stdin_data, stdin_len, 1, capture, 0, exit_code_out, out_len);
}

#endif /* _WIN32 */

static void pion_cli_echo_stderr(const unsigned char *data, size_t n) {
    while (n > 0) {
#ifdef _WIN32
        DWORD put = 0;
        if (!WriteFile(GetStdHandle(STD_ERROR_HANDLE), data, (DWORD)n, &put, NULL) || put == 0) return;
#else
        ssize_t put = write(STDERR_FILENO, data, n);
        if (put < 0 && errno == EINTR) continue;
        if (put <= 0) return;
#endif
        data += put;
        n -= (size_t)put;
    }
}

static void pion_cli_cap4_tail_push(PionCliCap4 *c, const uint8_t *data, size_t n) {
    if (n == 0) return;
    if (n >= PION_CLI_CAPTURE4_TAIL) {
        memcpy(c->tail, data + (n - PION_CLI_CAPTURE4_TAIL), PION_CLI_CAPTURE4_TAIL);
        c->tail_pos = 0;
        return;
    }
    size_t first = PION_CLI_CAPTURE4_TAIL - c->tail_pos;
    if (first >= n) {
        memcpy(c->tail + c->tail_pos, data, n);
        c->tail_pos = (c->tail_pos + n) % PION_CLI_CAPTURE4_TAIL;
    } else {
        memcpy(c->tail + c->tail_pos, data, first);
        memcpy(c->tail, data + first, n - first);
        c->tail_pos = n - first;
    }
}

static int pion_cli_cap4_feed(PionCliCap4 *c, const uint8_t *data, size_t n) {
    if (n == 0) return 1;
    if (c->truncated) {
        pion_cli_cap4_tail_push(c, data, n);
        return 1;
    }
    if (c->len + n <= PION_CLI_CAPTURE4_FULL) {
        if (c->len + n > c->cap) {
            size_t ncap = c->cap ? c->cap : 4096;
            while (ncap < c->len + n) ncap *= 2;
            uint8_t *nb = (uint8_t *)realloc(c->buf, ncap);
            if (!nb) { free(c->buf); c->buf = NULL; return 0; }
            c->buf = nb;
            c->cap = ncap;
        }
        memcpy(c->buf + c->len, data, n);
        c->len += n;
        return 1;
    }
    size_t head_keep = (size_t)PION_CLI_CAPTURE2_MAX + 1;
    if (c->len > 0) {
        size_t keep_old = c->len < PION_CLI_CAPTURE4_TAIL ? c->len : PION_CLI_CAPTURE4_TAIL;
        pion_cli_cap4_tail_push(c, c->buf + (c->len - keep_old), keep_old);
    }
    pion_cli_cap4_tail_push(c, data, n);
    if (c->len < head_keep) {
        if (c->cap < head_keep) {
            uint8_t *nb = (uint8_t *)realloc(c->buf, head_keep);
            if (!nb) { free(c->buf); c->buf = NULL; return 0; }
            c->buf = nb;
            c->cap = head_keep;
        }
        size_t need = head_keep - c->len;
        memcpy(c->buf + c->len, data, need);
    }
    c->len = head_keep;
    c->truncated = 1;
    return 1;
}

static uint8_t *pion_cli_cap4_finish(PionCliCap4 *c, size_t *out_len) {
    if (!c->truncated) {
        uint8_t *res = (uint8_t *)malloc(1 + c->len);
        if (!res) { free(c->buf); *out_len = 0; return NULL; }
        res[0] = 'F';
        if (c->len > 0) memcpy(res + 1, c->buf, c->len);
        free(c->buf);
        *out_len = 1 + c->len;
        return res;
    }
    size_t total = 4 + PION_CLI_CAPTURE4_TAIL + c->len;
    uint8_t *res = (uint8_t *)malloc(total);
    if (!res) { free(c->buf); *out_len = 0; return NULL; }
    res[0] = 'T';
    res[1] = '2';
    res[2] = '5';
    res[3] = '6';
    size_t tail_first = PION_CLI_CAPTURE4_TAIL - c->tail_pos;
    memcpy(res + 4, c->tail + c->tail_pos, tail_first);
    if (c->tail_pos > 0) memcpy(res + 4 + tail_first, c->tail, c->tail_pos);
    memcpy(res + 4 + PION_CLI_CAPTURE4_TAIL, c->buf, c->len);
    free(c->buf);
    *out_len = total;
    return res;
}

/* Streaming SHA-256 of any file on disk (64 KiB buffer, O(1) memory, raw bytes).
 * Returns a heap-allocated 64-char lowercase hex C string (caller frees via free),
 * or NULL on open/read error or if `path` is a directory. */
static const uint32_t PION_CLI_SHA256_K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

#if !defined(PION_CLI_NO_HW_SHA256)
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__)) && !defined(_MSC_VER)
#include <cpuid.h>
#include <immintrin.h>
#include <stdatomic.h>
#define PION_CLI_CAN_SHANI 1
#elif (defined(__aarch64__) || defined(_M_ARM64)) && (defined(__GNUC__) || defined(__clang__)) && (defined(__APPLE__) || defined(__linux__)) && (!defined(__BYTE_ORDER__) || __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
#include <arm_neon.h>
#if defined(__linux__)
#include <stdatomic.h>
#include <sys/auxv.h>
#endif
#define PION_CLI_CAN_ARM_SHA2 1
#endif
#endif

static inline uint32_t pion_cli_rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static inline uint32_t pion_cli_load_be32(const uint8_t *p) {
#if (defined(__GNUC__) || defined(__clang__)) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint32_t v;
    memcpy(&v, p, 4);
    return __builtin_bswap32(v);
#else
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
#endif
}

static void pion_cli_sha256_blocks_scalar(uint32_t st[8], const uint8_t *buf, size_t nblocks) {
    uint32_t w[64];
    for (size_t nb = 0; nb < nblocks; nb++, buf += 64) {
        for (int i = 0; i < 16; i++) {
            w[i] = pion_cli_load_be32(buf + (size_t)i * 4u);
        }
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = pion_cli_rotr32(w[i - 15], 7) ^ pion_cli_rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = pion_cli_rotr32(w[i - 2], 17) ^ pion_cli_rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
        uint32_t e = st[4], f = st[5], g = st[6], h = st[7];
#define PION_SHA_R(A, B, C, D, E, F, G, H, IDX) do { \
            uint32_t S1_ = pion_cli_rotr32((E), 6) ^ pion_cli_rotr32((E), 11) ^ pion_cli_rotr32((E), 25); \
            uint32_t ch_ = ((E) & (F)) ^ ((~(E)) & (G)); \
            uint32_t t1_ = (H) + S1_ + ch_ + PION_CLI_SHA256_K[(IDX)] + w[(IDX)]; \
            uint32_t S0_ = pion_cli_rotr32((A), 2) ^ pion_cli_rotr32((A), 13) ^ pion_cli_rotr32((A), 22); \
            uint32_t maj_ = ((A) & (B)) ^ ((A) & (C)) ^ ((B) & (C)); \
            (D) += t1_; \
            (H) = t1_ + S0_ + maj_; \
        } while (0)
        for (int i = 0; i < 64; i += 8) {
            PION_SHA_R(a, b, c, d, e, f, g, h, i + 0);
            PION_SHA_R(h, a, b, c, d, e, f, g, i + 1);
            PION_SHA_R(g, h, a, b, c, d, e, f, i + 2);
            PION_SHA_R(f, g, h, a, b, c, d, e, i + 3);
            PION_SHA_R(e, f, g, h, a, b, c, d, i + 4);
            PION_SHA_R(d, e, f, g, h, a, b, c, i + 5);
            PION_SHA_R(c, d, e, f, g, h, a, b, i + 6);
            PION_SHA_R(b, c, d, e, f, g, h, a, i + 7);
        }
#undef PION_SHA_R
        st[0] += a; st[1] += b; st[2] += c; st[3] += d;
        st[4] += e; st[5] += f; st[6] += g; st[7] += h;
    }
}

#ifdef PION_CLI_CAN_SHANI
static int pion_cli_has_shani(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v >= 0) return v;
    unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
    int ok = 0;
    if (__get_cpuid_max(0, NULL) >= 7) {
        __cpuid(1, eax, ebx, ecx, edx);
        int has_ssse3 = (ecx & (1u << 9)) != 0;
        int has_sse41 = (ecx & (1u << 19)) != 0;
        __cpuid_count(7, 0, eax, ebx, ecx, edx);
        int has_sha = (ebx & (1u << 29)) != 0;
        ok = (has_ssse3 && has_sse41 && has_sha) ? 1 : 0;
    }
    atomic_store_explicit(&cached, ok, memory_order_relaxed);
    return ok;
}

__attribute__((target("sha,sse4.1,ssse3")))
static void pion_cli_sha256_blocks_shani(uint32_t st[8], const uint8_t *buf, size_t nblocks) {
    const __m128i shuf_mask = _mm_set_epi64x(0x0c0d0e0f08090a0bLL, 0x0405060700010203LL);
    __m128i tmp = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i *)&st[0]), 0xB1);
    __m128i efgh = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i *)&st[4]), 0x1B);
    __m128i abef = _mm_alignr_epi8(tmp, efgh, 8);
    __m128i cdgh = _mm_blend_epi16(efgh, tmp, 0xF0);

    for (size_t nb = 0; nb < nblocks; nb++, buf += 64) {
        __m128i abef_save = abef;
        __m128i cdgh_save = cdgh;

        __m128i msg0 = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(buf + 0)), shuf_mask);
        __m128i msg1 = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(buf + 16)), shuf_mask);
        __m128i msg2 = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(buf + 32)), shuf_mask);
        __m128i msg3 = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(buf + 48)), shuf_mask);

#define PION_SHANI_4(M, KOFF) do { \
            __m128i wk_ = _mm_add_epi32((M), _mm_loadu_si128((const __m128i *)&PION_CLI_SHA256_K[(KOFF)])); \
            cdgh = _mm_sha256rnds2_epu32(cdgh, abef, wk_); \
            wk_ = _mm_shuffle_epi32(wk_, 0x0E); \
            abef = _mm_sha256rnds2_epu32(abef, cdgh, wk_); \
        } while (0)
#define PION_SHANI_SCHED(M0, M1, M2, M3) do { \
            (M0) = _mm_sha256msg1_epu32((M0), (M1)); \
            __m128i t_ = _mm_alignr_epi8((M3), (M2), 4); \
            (M0) = _mm_add_epi32((M0), t_); \
            (M0) = _mm_sha256msg2_epu32((M0), (M3)); \
        } while (0)

        PION_SHANI_4(msg0, 0);
        PION_SHANI_4(msg1, 4);
        PION_SHANI_SCHED(msg0, msg1, msg2, msg3);
        PION_SHANI_4(msg2, 8);
        PION_SHANI_SCHED(msg1, msg2, msg3, msg0);
        PION_SHANI_4(msg3, 12);
        PION_SHANI_SCHED(msg2, msg3, msg0, msg1);

        PION_SHANI_4(msg0, 16);
        PION_SHANI_SCHED(msg3, msg0, msg1, msg2);
        PION_SHANI_4(msg1, 20);
        PION_SHANI_SCHED(msg0, msg1, msg2, msg3);
        PION_SHANI_4(msg2, 24);
        PION_SHANI_SCHED(msg1, msg2, msg3, msg0);
        PION_SHANI_4(msg3, 28);
        PION_SHANI_SCHED(msg2, msg3, msg0, msg1);

        PION_SHANI_4(msg0, 32);
        PION_SHANI_SCHED(msg3, msg0, msg1, msg2);
        PION_SHANI_4(msg1, 36);
        PION_SHANI_SCHED(msg0, msg1, msg2, msg3);
        PION_SHANI_4(msg2, 40);
        PION_SHANI_SCHED(msg1, msg2, msg3, msg0);
        PION_SHANI_4(msg3, 44);
        PION_SHANI_SCHED(msg2, msg3, msg0, msg1);

        PION_SHANI_4(msg0, 48);
        PION_SHANI_SCHED(msg3, msg0, msg1, msg2);
        PION_SHANI_4(msg1, 52);
        PION_SHANI_4(msg2, 56);
        PION_SHANI_4(msg3, 60);

#undef PION_SHANI_4
#undef PION_SHANI_SCHED

        abef = _mm_add_epi32(abef, abef_save);
        cdgh = _mm_add_epi32(cdgh, cdgh_save);
    }

    tmp = _mm_shuffle_epi32(abef, 0x1B);
    efgh = _mm_shuffle_epi32(cdgh, 0xB1);
    _mm_storeu_si128((__m128i *)&st[0], _mm_blend_epi16(tmp, efgh, 0xF0));
    _mm_storeu_si128((__m128i *)&st[4], _mm_alignr_epi8(efgh, tmp, 8));
}
#endif

#ifdef PION_CLI_CAN_ARM_SHA2
static int pion_cli_has_arm_sha2(void) {
#if defined(__APPLE__)
    return 1;
#else
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v >= 0) return v;
    /* Linux ARM64 AT_HWCAP bit 6 = HWCAP_SHA2 */
    int ok = ((getauxval(AT_HWCAP) & (1UL << 6)) != 0) ? 1 : 0;
    atomic_store_explicit(&cached, ok, memory_order_relaxed);
    return ok;
#endif
}

#if !defined(__ARM_FEATURE_CRYPTO)
__attribute__((target("+crypto")))
#endif
static void pion_cli_sha256_blocks_arm(uint32_t st[8], const uint8_t *buf, size_t nblocks) {
    uint32x4_t abcd = vld1q_u32(&st[0]);
    uint32x4_t efgh = vld1q_u32(&st[4]);
    for (size_t nb = 0; nb < nblocks; nb++, buf += 64) {
        uint32x4_t abcd0 = abcd;
        uint32x4_t efgh0 = efgh;
        uint32x4_t m0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(buf + 0)));
        uint32x4_t m1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(buf + 16)));
        uint32x4_t m2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(buf + 32)));
        uint32x4_t m3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(buf + 48)));

#define PION_ARM_SHA4(M, KOFF) do { \
            uint32x4_t tmp_ = vaddq_u32((M), vld1q_u32(&PION_CLI_SHA256_K[(KOFF)])); \
            uint32x4_t prev_ = abcd; \
            abcd = vsha256hq_u32(abcd, efgh, tmp_); \
            efgh = vsha256h2q_u32(efgh, prev_, tmp_); \
        } while (0)
#define PION_ARM_SCHED(M0, M1, M2, M3) do { \
            (M0) = vsha256su1q_u32(vsha256su0q_u32((M0), (M1)), (M2), (M3)); \
        } while (0)

        PION_ARM_SHA4(m0, 0);
        PION_ARM_SHA4(m1, 4);
        PION_ARM_SCHED(m0, m1, m2, m3);
        PION_ARM_SHA4(m2, 8);
        PION_ARM_SCHED(m1, m2, m3, m0);
        PION_ARM_SHA4(m3, 12);
        PION_ARM_SCHED(m2, m3, m0, m1);

        PION_ARM_SHA4(m0, 16);
        PION_ARM_SCHED(m3, m0, m1, m2);
        PION_ARM_SHA4(m1, 20);
        PION_ARM_SCHED(m0, m1, m2, m3);
        PION_ARM_SHA4(m2, 24);
        PION_ARM_SCHED(m1, m2, m3, m0);
        PION_ARM_SHA4(m3, 28);
        PION_ARM_SCHED(m2, m3, m0, m1);

        PION_ARM_SHA4(m0, 32);
        PION_ARM_SCHED(m3, m0, m1, m2);
        PION_ARM_SHA4(m1, 36);
        PION_ARM_SCHED(m0, m1, m2, m3);
        PION_ARM_SHA4(m2, 40);
        PION_ARM_SCHED(m1, m2, m3, m0);
        PION_ARM_SHA4(m3, 44);
        PION_ARM_SCHED(m2, m3, m0, m1);

        PION_ARM_SHA4(m0, 48);
        PION_ARM_SCHED(m3, m0, m1, m2);
        PION_ARM_SHA4(m1, 52);
        PION_ARM_SHA4(m2, 56);
        PION_ARM_SHA4(m3, 60);

#undef PION_ARM_SHA4
#undef PION_ARM_SCHED

        abcd = vaddq_u32(abcd, abcd0);
        efgh = vaddq_u32(efgh, efgh0);
    }
    vst1q_u32(&st[0], abcd);
    vst1q_u32(&st[4], efgh);
}
#endif

static void pion_cli_sha256_blocks(uint32_t st[8], const uint8_t *buf, size_t nblocks) {
    if (nblocks == 0) return;
#ifdef PION_CLI_CAN_SHANI
    if (pion_cli_has_shani()) {
        pion_cli_sha256_blocks_shani(st, buf, nblocks);
        return;
    }
#elif defined(PION_CLI_CAN_ARM_SHA2)
    if (pion_cli_has_arm_sha2()) {
        pion_cli_sha256_blocks_arm(st, buf, nblocks);
        return;
    }
#endif
    pion_cli_sha256_blocks_scalar(st, buf, nblocks);
}

static void pion_cli_sha256_block(uint32_t st[8], const uint8_t blk[64]) {
    pion_cli_sha256_blocks(st, blk, 1);
}

typedef struct PionCliSha256Ctx {
    uint32_t state[8];
    uint8_t tail[64];
    size_t tail_len;
    uint64_t total_bytes;
} PionCliSha256Ctx;

static void pion_cli_sha256_init(PionCliSha256Ctx *ctx) {
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
    ctx->tail_len = 0;
    ctx->total_bytes = 0;
}

static void pion_cli_sha256_update(PionCliSha256Ctx *ctx, const uint8_t *data, size_t len) {
    if (len == 0) return;
    ctx->total_bytes += (uint64_t)len;
    size_t off = 0;
    if (ctx->tail_len > 0) {
        size_t need = 64u - ctx->tail_len;
        size_t take = len < need ? len : need;
        memcpy(ctx->tail + ctx->tail_len, data, take);
        ctx->tail_len += take;
        off += take;
        if (ctx->tail_len == 64u) {
            pion_cli_sha256_block(ctx->state, ctx->tail);
            ctx->tail_len = 0;
        }
    }
    size_t full = (len - off) >> 6;
    if (full > 0) {
        pion_cli_sha256_blocks(ctx->state, data + off, full);
        off += full << 6;
    }
    if (off < len) {
        ctx->tail_len = len - off;
        memcpy(ctx->tail, data + off, ctx->tail_len);
    }
}

static void pion_cli_sha256_finish_hex_buf(PionCliSha256Ctx *ctx, char out[65]) {
    uint64_t bit_len = ctx->total_bytes * 8ULL;
    ctx->tail[ctx->tail_len++] = 0x80u;
    if (ctx->tail_len > 56u) {
        memset(ctx->tail + ctx->tail_len, 0, 64u - ctx->tail_len);
        pion_cli_sha256_block(ctx->state, ctx->tail);
        ctx->tail_len = 0;
    }
    memset(ctx->tail + ctx->tail_len, 0, 56u - ctx->tail_len);
    for (int i = 0; i < 8; i++) {
        ctx->tail[56 + i] = (uint8_t)((bit_len >> (56 - i * 8)) & 0xFFu);
    }
    pion_cli_sha256_block(ctx->state, ctx->tail);

    static const char HEX[] = "0123456789abcdef";
    for (int i = 0; i < 8; i++) {
        uint32_t w = ctx->state[i];
        for (int j = 0; j < 8; j++) {
            out[i * 8 + j] = HEX[(w >> (28 - j * 4)) & 0xFu];
        }
    }
    out[64] = '\0';
}

static char *pion_cli_sha256_finish_hex(PionCliSha256Ctx *ctx) {
    char *out = (char *)malloc(65);
    if (!out) return NULL;
    pion_cli_sha256_finish_hex_buf(ctx, out);
    return out;
}

static int pion_cli_parse_dec_len(const uint8_t *buf, size_t total, size_t *pos, size_t *out_len) {
    size_t p = *pos;
    size_t val = 0;
    size_t digits = 0;
    while (p < total) {
        uint8_t c = buf[p];
        if (c == ':') {
            if (digits == 0) return 0;
            *pos = p + 1u;
            *out_len = val;
            return 1;
        }
        if (c < '0' || c > '9') return 0;
        if (digits == 1u && val == 0u) return 0;
        size_t d = (size_t)(c - '0');
        if (val > (SIZE_MAX - d) / 10u) return 0;
        val = val * 10u + d;
        digits++;
        p++;
    }
    return 0;
}

char *pion_cli_sha256_bytes(const void *data, int64_t len) {
    PionCliSha256Ctx ctx;
    pion_cli_sha256_init(&ctx);
    if (data && len > 0) {
        pion_cli_sha256_update(&ctx, (const uint8_t *)data, (size_t)len);
    }
    return pion_cli_sha256_finish_hex(&ctx);
}

void *pion_cli_sha256_new(void) {
    PionCliSha256Ctx *ctx = (PionCliSha256Ctx *)malloc(sizeof(*ctx));
    if (!ctx) return NULL;
    pion_cli_sha256_init(ctx);
    return ctx;
}

int32_t pion_cli_sha256_update_frame(void *ctx_ptr,
                                     const void *key, int64_t key_len,
                                     const void *data, int64_t data_len) {
    if (!ctx_ptr || key_len < 0 || data_len < 0 ||
        (uint64_t)key_len > (uint64_t)SIZE_MAX ||
        (uint64_t)data_len > (uint64_t)SIZE_MAX ||
        (!key && key_len > 0) || (!data && data_len > 0)) {
        return -1;
    }
    PionCliSha256Ctx *ctx = (PionCliSha256Ctx *)ctx_ptr;
    if (key_len > 0) {
        pion_cli_sha256_update(ctx, (const uint8_t *)key, (size_t)key_len);
    }
    char hdr[32];
    int hn = snprintf(hdr + 1, sizeof(hdr) - 2, "%llu", (unsigned long long)data_len);
    if (hn < 0 || (size_t)hn >= sizeof(hdr) - 2) return -1;
    hdr[0] = '\0';
    hdr[hn + 1] = '\0';
    pion_cli_sha256_update(ctx, (const uint8_t *)hdr, (size_t)hn + 2u);
    if (data_len > 0) {
        pion_cli_sha256_update(ctx, (const uint8_t *)data, (size_t)data_len);
    }
    return 0;
}

/* Whether the `n` bytes at `p` contain the non-empty string `needle`. */
int32_t pion_cli_mem_contains(const void *p, int64_t n, const char *needle) {
    if (!p || n <= 0 || !needle || !*needle) return 0;
    size_t m = strlen(needle);
    const char *s = (const char *)p, *end = s + n;
    while ((size_t)(end - s) >= m) {
        /* The last byte of `needle` leads: `_` is rarer than a letter. */
        const char *hit = (const char *)memchr(s + m - 1, needle[m - 1], (size_t)(end - s) - (m - 1));
        if (!hit) return 0;
        if (memcmp(hit - (m - 1), needle, m) == 0) return 1;
        s = hit - (m - 1) + 1;
    }
    return 0;
}

/* Whether the `n` bytes at `p` contain `"\0" sym "\0"` for non-empty `sym`. */
int32_t pion_cli_mem_has_nul_sym(const void *p, int64_t n, const char *sym) {
    if (!p || n < 2 || !sym || !*sym) return 0;
    size_t m = strlen(sym);
    if (m > (uint64_t)n - 2u) return 0;
    const char *base = (const char *)p;
    const char *s = base + 1;
    const char *end = base + (size_t)n - 1;
    while ((size_t)(end - s) >= m) {
        /* The last byte of `sym` leads; confirm both enclosing NULs before `memcmp`. */
        const char *hit = (const char *)memchr(s + m - 1, sym[m - 1], (size_t)(end - s) - (m - 1));
        if (!hit) return 0;
        const char *cand = hit - (m - 1);
        if (cand[-1] == '\0' && cand[m] == '\0' && memcmp(cand, sym, m) == 0) return 1;
        s = cand + 1;
    }
    return 0;
}

char *pion_cli_sha256_finish_free(void *ctx_ptr) {
    if (!ctx_ptr) return NULL;
    PionCliSha256Ctx *ctx = (PionCliSha256Ctx *)ctx_ptr;
    char *hex = pion_cli_sha256_finish_hex(ctx);
    free(ctx);
    return hex;
}

void pion_cli_sha256_free(void *ctx_ptr) {
    free(ctx_ptr);
}

/* Stream SHA-256 over framed file records: <key_len>:<key><path_len>:<path>.
 * Each file is opened once and checked for regular type and exact byte count
 * before hashing `key + '\0' + decimal(size) + '\0' + file_bytes`. When
 * `with_fp` is non-zero on POSIX and every file (count > 0) stays linked,
 * unchanged across pre/post `fstat(fd)`, and outside `racy_ms`, returns
 * `"<64-hex>\n<fp0>\n<fp1>..."`; otherwise returns `"<64-hex>"`. */
static char *pion_cli_sha256_framed_files_impl(const void *spec, int64_t spec_len,
                                               int with_fp, int64_t racy_ms) {
    if (spec_len < 0 || (!spec && spec_len > 0) || (uint64_t)spec_len > (uint64_t)SIZE_MAX) {
        return NULL;
    }
    PionCliSha256Ctx ctx;
    pion_cli_sha256_init(&ctx);
    if (spec_len == 0) {
        return pion_cli_sha256_finish_hex(&ctx);
    }
    uint8_t *io_buf = (uint8_t *)malloc(65536);
    if (!io_buf) return NULL;
#ifdef _WIN32
    (void)with_fp;
    (void)racy_ms;
#else
    int all_fp_ok = with_fp ? 1 : 0;
    size_t fp_count = 0;
    char *fps_buf = NULL;
    size_t fps_len = 0;
    size_t fps_cap = 0;
#endif
    const uint8_t *buf = (const uint8_t *)spec;
    size_t total = (size_t)spec_len;
    size_t pos = 0;
    char path_stack[512];
    while (pos < total) {
        size_t key_len = 0;
        size_t path_len = 0;
        if (!pion_cli_parse_dec_len(buf, total, &pos, &key_len) || key_len > total - pos) {
#ifndef _WIN32
            free(fps_buf);
#endif
            free(io_buf);
            return NULL;
        }
        const uint8_t *key = buf + pos;
        pos += key_len;
        if (!pion_cli_parse_dec_len(buf, total, &pos, &path_len) ||
            path_len == 0 || path_len > total - pos) {
#ifndef _WIN32
            free(fps_buf);
#endif
            free(io_buf);
            return NULL;
        }
        const uint8_t *path_raw = buf + pos;
        pos += path_len;
        if (memchr(path_raw, 0, path_len) != NULL) {
#ifndef _WIN32
            free(fps_buf);
#endif
            free(io_buf);
            return NULL;
        }
        char *path = path_stack;
        if (path_len >= sizeof(path_stack)) {
            path = (char *)malloc(path_len + 1u);
            if (!path) {
#ifndef _WIN32
                free(fps_buf);
#endif
                free(io_buf);
                return NULL;
            }
        }
        memcpy(path, path_raw, path_len);
        path[path_len] = '\0';
#ifdef _WIN32
        wchar_t *wp = pion_cli_utf8_to_wide(path, path_len);
        if (path != path_stack) free(path);
        if (!wp) {
            free(io_buf);
            return NULL;
        }
        HANDLE h = CreateFileW(wp, GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        free(wp);
        if (h == INVALID_HANDLE_VALUE) {
            free(io_buf);
            return NULL;
        }
        BY_HANDLE_FILE_INFORMATION fi;
        LARGE_INTEGER li;
        if (GetFileType(h) != FILE_TYPE_DISK ||
            !GetFileInformationByHandle(h, &fi) ||
            (fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            !GetFileSizeEx(h, &li) ||
            li.QuadPart < 0 ||
            li.QuadPart > INT32_MAX) {
            CloseHandle(h);
            free(io_buf);
            return NULL;
        }
        uint64_t sz = (uint64_t)li.QuadPart;
        pion_cli_sha256_update(&ctx, key, key_len);
        char hdr[32];
        hdr[0] = '\0';
        int hn = snprintf(hdr + 1, sizeof(hdr) - 1, "%llu", (unsigned long long)sz);
        if (hn <= 0 || (size_t)hn >= sizeof(hdr) - 2u) {
            CloseHandle(h);
            free(io_buf);
            return NULL;
        }
        hdr[1 + hn] = '\0';
        pion_cli_sha256_update(&ctx, (const uint8_t *)hdr, (size_t)hn + 2u);
        uint64_t got = 0;
        for (;;) {
            DWORD n = 0;
            if (!ReadFile(h, io_buf, 65536u, &n, NULL)) {
                CloseHandle(h);
                free(io_buf);
                return NULL;
            }
            if (n == 0) break;
            if ((uint64_t)n > sz - got) {
                CloseHandle(h);
                free(io_buf);
                return NULL;
            }
            got += (uint64_t)n;
            pion_cli_sha256_update(&ctx, io_buf, (size_t)n);
        }
        CloseHandle(h);
        if (got != sz) {
            free(io_buf);
            return NULL;
        }
#else
        int fd;
        do {
            fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
        } while (fd < 0 && errno == EINTR);
        if (path != path_stack) free(path);
        if (fd < 0) {
            free(fps_buf);
            free(io_buf);
            return NULL;
        }
        struct stat st;
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
            (uint64_t)st.st_size > (uint64_t)INT32_MAX) {
            close(fd);
            free(fps_buf);
            free(io_buf);
            return NULL;
        }
        char fp1[128];
        if (all_fp_ok) {
            if (!pion_cli_format_stat_fp_struct(&st, racy_ms, fp1, sizeof(fp1)) ||
                fp1[0] != 's' || fp1[1] != ':') {
                all_fp_ok = 0;
                free(fps_buf);
                fps_buf = NULL;
                fps_len = 0;
                fps_cap = 0;
            }
        }
        uint64_t sz = (uint64_t)st.st_size;
        pion_cli_sha256_update(&ctx, key, key_len);
        char hdr[32];
        hdr[0] = '\0';
        int hn = snprintf(hdr + 1, sizeof(hdr) - 1, "%llu", (unsigned long long)sz);
        if (hn <= 0 || (size_t)hn >= sizeof(hdr) - 2u) {
            close(fd);
            free(fps_buf);
            free(io_buf);
            return NULL;
        }
        hdr[1 + hn] = '\0';
        pion_cli_sha256_update(&ctx, (const uint8_t *)hdr, (size_t)hn + 2u);
        uint64_t got = 0;
        for (;;) {
            ssize_t r = read(fd, io_buf, 65536);
            if (r > 0) {
                size_t n = (size_t)r;
                if ((uint64_t)n > sz - got) {
                    close(fd);
                    free(fps_buf);
                    free(io_buf);
                    return NULL;
                }
                got += (uint64_t)n;
                pion_cli_sha256_update(&ctx, io_buf, n);
            } else if (r == 0) {
                break;
            } else if (errno == EINTR) {
                continue;
            } else {
                close(fd);
                free(fps_buf);
                free(io_buf);
                return NULL;
            }
        }
        if (all_fp_ok) {
            struct stat st2;
            char fp2[128];
            if (got == sz &&
                fstat(fd, &st2) == 0 &&
                st2.st_nlink > 0 &&
                pion_cli_stat_same(&st, &st2) &&
                pion_cli_format_stat_fp_struct(&st2, racy_ms, fp2, sizeof(fp2)) &&
                fp2[0] == 's' && fp2[1] == ':' &&
                strcmp(fp1, fp2) == 0) {
                size_t fpl = strlen(fp1);
                if (fpl > SIZE_MAX - 2u || fps_len > SIZE_MAX - fpl - 2u) {
                    all_fp_ok = 0;
                    free(fps_buf);
                    fps_buf = NULL;
                    fps_len = 0;
                    fps_cap = 0;
                } else {
                    size_t need = fps_len + fpl + 2u;
                    if (need > fps_cap) {
                        size_t ncap = fps_cap ? fps_cap : 256u;
                        while (ncap < need) {
                            if (ncap > SIZE_MAX / 2u) { ncap = need; break; }
                            ncap *= 2u;
                        }
                        char *nb = (char *)realloc(fps_buf, ncap);
                        if (!nb) {
                            all_fp_ok = 0;
                            free(fps_buf);
                            fps_buf = NULL;
                            fps_len = 0;
                            fps_cap = 0;
                        } else {
                            fps_buf = nb;
                            fps_cap = ncap;
                        }
                    }
                    if (all_fp_ok) {
                        fps_buf[fps_len++] = '\n';
                        memcpy(fps_buf + fps_len, fp1, fpl);
                        fps_len += fpl;
                        fp_count++;
                    }
                }
            } else {
                all_fp_ok = 0;
                free(fps_buf);
                fps_buf = NULL;
                fps_len = 0;
                fps_cap = 0;
            }
        }
        close(fd);
        if (got != sz) {
            free(fps_buf);
            free(io_buf);
            return NULL;
        }
#endif
    }
    free(io_buf);
    char *hex = pion_cli_sha256_finish_hex(&ctx);
#ifndef _WIN32
    if (hex && all_fp_ok && fp_count > 0 && fps_buf && fps_len > 0) {
        size_t hlen = strlen(hex);
        if (fps_len <= SIZE_MAX - hlen - 1u) {
            char *out = (char *)malloc(hlen + fps_len + 1u);
            if (out) {
                memcpy(out, hex, hlen);
                memcpy(out + hlen, fps_buf, fps_len);
                out[hlen + fps_len] = '\0';
                free(hex);
                free(fps_buf);
                return out;
            }
        }
    }
    free(fps_buf);
#endif
    return hex;
}

char *pion_cli_sha256_framed_files(const void *spec, int64_t spec_len) {
    return pion_cli_sha256_framed_files_impl(spec, spec_len, 0, -1);
}

char *pion_cli_sha256_framed_files_with_fp(const void *spec, int64_t spec_len, int64_t racy_ms) {
    return pion_cli_sha256_framed_files_impl(spec, spec_len, 1, racy_ms);
}

static int pion_cli_read_file_chunk(void *file, uint8_t *buf, size_t *n) {
    FILE *fp = (FILE *)file;
    *n = fread(buf, 1, *n, fp);
    return !ferror(fp);
}

char *pion_cli_sha256_file(const char *path) {
    if (!path || !*path) return NULL;
#ifdef _WIN32
    wchar_t *wp = pion_cli_utf8_to_wide(path, strlen(path));
    if (!wp) return NULL;
    DWORD attr = GetFileAttributesW(wp);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        free(wp);
        return NULL;
    }
    FILE *fp = _wfopen(wp, L"rbN");
    free(wp);
    if (!fp) return NULL;
#else
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st_buf;
    if (fstat(fd, &st_buf) != 0 || S_ISDIR(st_buf.st_mode)) {
        close(fd);
        return NULL;
    }
    FILE *fp = fdopen(fd, "rb");
    if (!fp) {
        close(fd);
        return NULL;
    }
#endif
    char *hash = pion_cli_sha256_stream(fp, pion_cli_read_file_chunk);
    fclose(fp);
    return hash;
}

/* Borrow the open file. A short read is data, only zero bytes means EOF. */
static char *pion_cli_sha256_stream(void *file, int (*read_chunk)(void *, unsigned char *, size_t *)) {
    uint8_t *io_buf = (uint8_t *)malloc(65536);
    if (!io_buf) return NULL;
    PionCliSha256Ctx ctx;
    pion_cli_sha256_init(&ctx);
    for (;;) {
        size_t n = 65536;
        if (!read_chunk(file, io_buf, &n)) {
            free(io_buf);
            return NULL;
        }
        if (n == 0) break;
        pion_cli_sha256_update(&ctx, io_buf, n);
    }
    free(io_buf);
    return pion_cli_sha256_finish_hex(&ctx);
}

/* Stream SHA-256 of a regular file on one open fd with pre/post fstat binding.
 * Returns "<fp_body>\t<sha256>" when pre/post fstat match, size equals bytes
 * hashed, and the file is outside `racy_ms`; otherwise "\t<sha256>" (never
 * pairs a hash with a different inode). Returns NULL on Windows or error. */
char *pion_cli_sha256_file_with_fp(const char *path, int64_t racy_ms) {
#ifdef _WIN32
    (void)path;
    (void)racy_ms;
    return NULL;
#else
    if (!path || !*path) return NULL;
    int fd;
    do {
        fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return NULL;
    struct stat st1;
    if (fstat(fd, &st1) != 0 || !S_ISREG(st1.st_mode) || st1.st_size < 0) {
        close(fd);
        return NULL;
    }
    char fp1[128];
    int ok1 = pion_cli_format_stat_fp_struct(&st1, racy_ms, fp1, sizeof(fp1));
    uint8_t *io_buf = (uint8_t *)malloc(65536);
    if (!io_buf) {
        close(fd);
        return NULL;
    }
    PionCliSha256Ctx ctx;
    pion_cli_sha256_init(&ctx);
    for (;;) {
        ssize_t r = read(fd, io_buf, 65536);
        if (r > 0) {
            pion_cli_sha256_update(&ctx, io_buf, (size_t)r);
        } else if (r == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            free(io_buf);
            close(fd);
            return NULL;
        }
    }
    free(io_buf);
    struct stat st2;
    int ok2 = (fstat(fd, &st2) == 0);
    close(fd);

    char hex[65];
    pion_cli_sha256_finish_hex_buf(&ctx, hex);

    int use_fp = ok1 && ok2 && fp1[0] == 's' &&
                 pion_cli_stat_same(&st1, &st2) &&
                 (uint64_t)st1.st_size == ctx.total_bytes;
    const char *fp_body = use_fp ? (fp1 + 2) : "";
    size_t fp_len = strlen(fp_body);
    char *out = (char *)malloc(fp_len + 1u + 64u + 1u);
    if (!out) return NULL;
    if (fp_len > 0) memcpy(out, fp_body, fp_len);
    out[fp_len] = '\t';
    memcpy(out + fp_len + 1u, hex, 64u);
    out[fp_len + 1u + 64u] = '\0';
    return out;
#endif
}

#include <stdio.h>

#ifdef _WIN32
#define PION_CLI_GETC(fp) fgetc(fp)
#else
#define PION_CLI_GETC(fp) getc_unlocked(fp)
#endif

/* Compiler-only bounded line reader (used by `pionc check --server`).
 * Reads one line from `fp` up to `max_bytes` payload bytes (strictly capping
 * heap allocation at `max_bytes + 1` for NUL termination). Strips trailing
 * '\n' or "\r\n" and handles a final line without trailing '\n'.
 * When a line exceeds `max_bytes`, stops buffering immediately, frees the
 * buffer, and drains remaining bytes through '\n' or EOF so the next frame
 * stays cleanly framed.
 * Returns:
 *   0 = OK (*out_buf_slot = heap NUL-terminated buffer or NULL if len==0,
 *           *out_len_slot = payload byte length)
 *   1 = clean EOF (0 bytes read, !ferror(fp))
 *   2 = line exceeded `max_bytes`
 *   3 = I/O read error (ferror(fp)) or allocation failure */
int32_t pion_cli_read_line_bounded_fp(FILE *fp, int64_t max_bytes,
                                      void *out_buf_slot, void *out_len_slot) {
    char **buf_out = (char **)out_buf_slot;
    int64_t *len_out = (int64_t *)out_len_slot;
    if (buf_out) *buf_out = NULL;
    if (len_out) *len_out = 0;
    if (!fp || max_bytes < 0) return 3;

    size_t limit = (size_t)max_bytes;
    char *buf = NULL;
    size_t cap = 0;
    size_t len = 0;
    int saw_any = 0;
    int exceeded = 0;
    int pending_cr = 0;
    int oom = 0;

    for (;;) {
        int c = PION_CLI_GETC(fp);
        if (c == EOF) {
            if (ferror(fp) || oom) {
                free(buf);
                return 3;
            }
            if (exceeded || pending_cr) {
                free(buf);
                return 2;
            }
            if (!saw_any) {
                free(buf);
                return 1;
            }
            if (buf) buf[len] = '\0';
            if (buf_out) *buf_out = buf;
            else free(buf);
            if (len_out) *len_out = (int64_t)len;
            return 0;
        }
        saw_any = 1;
        if (c == '\n') {
            if (oom) {
                free(buf);
                return 3;
            }
            if (exceeded) {
                free(buf);
                return 2;
            }
            if (!pending_cr && len > 0 && buf[len - 1] == '\r') {
                len--;
            }
            if (len == 0) {
                free(buf);
                buf = NULL;
            } else if (buf) {
                buf[len] = '\0';
            }
            if (buf_out) *buf_out = buf;
            else free(buf);
            if (len_out) *len_out = (int64_t)len;
            return 0;
        }
        if (exceeded || oom) {
            continue;
        }
        if (pending_cr) {
            free(buf);
            buf = NULL;
            cap = 0;
            len = 0;
            pending_cr = 0;
            exceeded = 1;
            continue;
        }
        if (len == limit) {
            if (c == '\r') {
                pending_cr = 1;
            } else {
                free(buf);
                buf = NULL;
                cap = 0;
                len = 0;
                exceeded = 1;
            }
            continue;
        }
        /* Buffer holds up to `limit` payload bytes plus 1 byte for trailing NUL
         * (total allocation <= limit + 1). */
        if (len == cap) {
            size_t new_cap = cap ? cap * 2 : 4096;
            if (new_cap < len + 1) new_cap = len + 1;
            if (new_cap > limit) new_cap = limit;
            char *nb = (char *)realloc(buf, new_cap + 1);
            if (!nb) {
                free(buf);
                buf = NULL;
                cap = 0;
                len = 0;
                oom = 1;
                continue;
            }
            buf = nb;
            cap = new_cap;
        }
        buf[len++] = (char)c;
    }
}

int32_t pion_cli_read_line_bounded(int64_t max_bytes,
                                   void *out_buf_slot, void *out_len_slot) {
    return pion_cli_read_line_bounded_fp(stdin, max_bytes, out_buf_slot, out_len_slot);
}

void pion_cli_free_buf(void *buf) {
    free(buf);
}

/* Writes a single complete JSON-lines frame with one fwrite + '\n' + one fflush.
 * Returns 0 on success, -1 on I/O error. */
int32_t pion_cli_write_line_fp(FILE *fp, const char *data, int64_t len) {
    if (!fp || len < 0) return -1;
    if (len > 0) {
        if (!data) return -1;
        if (fwrite(data, 1, (size_t)len, fp) != (size_t)len) return -1;
    }
    if (fputc('\n', fp) == EOF) return -1;
    if (fflush(fp) != 0) return -1;
    return 0;
}

int32_t pion_cli_write_line(const char *data, int64_t len) {
    return pion_cli_write_line_fp(stdout, data, len);
}

int32_t pion_cli_setenv(const char *name, const char *val) {
    if (!name || !name[0]) return -1;
#ifdef _WIN32
    return _putenv_s(name, val ? val : "") == 0 ? 0 : -1;
#else
    return setenv(name, val ? val : "", 1) == 0 ? 0 : -1;
#endif
}

int32_t pion_cli_unsetenv(const char *name) {
    if (!name || !name[0]) return -1;
#ifdef _WIN32
    return _putenv_s(name, "") == 0 ? 0 : -1;
#else
    return unsetenv(name) == 0 ? 0 : -1;
#endif
}

/* ============================================================================
 * CAS dirfd-bound no-follow & staging owner-lock helpers (CLI-only, 0B in libpionrt.a)
 * ============================================================================ */

static int pion_cli_is_safe_rel_component(const char *s) {
    if (!s || !s[0]) return 0;
    if (strcmp(s, ".") == 0 || strcmp(s, "..") == 0) return 0;
    for (const char *p = s; *p; p++) {
        if (*p == '/' || *p == '\\') return 0;
    }
    return 1;
}

#ifdef _WIN32

static int pion_cli_win_is_real_dir_w(const wchar_t *wp) {
    DWORD a = GetFileAttributesW(wp);
    if (a == INVALID_FILE_ATTRIBUTES) return 0;
    if ((a & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return 0;
    return (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

static int64_t pion_cli_win_ft_to_ms(FILETIME ft) {
    ULARGE_INTEGER ui;
    ui.LowPart = ft.dwLowDateTime;
    ui.HighPart = ft.dwHighDateTime;
    const uint64_t EPOCH_DIFF = 116444736000000000ULL;
    if (ui.QuadPart < EPOCH_DIFF) return 0;
    return (int64_t)((ui.QuadPart - EPOCH_DIFF) / 10000ULL);
}

static wchar_t *pion_cli_win_join_w(const wchar_t *a, const wchar_t *b) {
    size_t la = wcslen(a), lb = wcslen(b);
    int need_sep = (la > 0 && a[la - 1] != L'\\' && a[la - 1] != L'/') ? 1 : 0;
    wchar_t *out = (wchar_t *)malloc((la + (size_t)need_sep + lb + 1) * sizeof(wchar_t));
    if (!out) return NULL;
    memcpy(out, a, la * sizeof(wchar_t));
    if (need_sep) out[la] = L'\\';
    memcpy(out + la + need_sep, b, lb * sizeof(wchar_t));
    out[la + need_sep + lb] = L'\0';
    return out;
}

static wchar_t *pion_cli_win_final_path_w(HANDLE h) {
    DWORD need = GetFinalPathNameByHandleW(h, NULL, 0, FILE_NAME_NORMALIZED);
    if (need == 0) return NULL;
    wchar_t *buf = (wchar_t *)malloc((size_t)(need + 1) * sizeof(wchar_t));
    if (!buf) return NULL;
    DWORD got = GetFinalPathNameByHandleW(h, buf, need + 1, FILE_NAME_NORMALIZED);
    if (got == 0 || got > need) {
        free(buf);
        return NULL;
    }
    buf[got] = L'\0';
    return buf;
}

/* Verifies that `child_final` is a direct child of the exact directory object
 * identified by `parent_info` via NTFS volume+file-index identity (immune to
 * NTFS per-directory case-sensitivity and drive-letter casing). */
static int pion_cli_win_is_direct_child_of(const BY_HANDLE_FILE_INFORMATION *parent_info,
                                           const wchar_t *child_final) {
    const wchar_t *last_sep = wcsrchr(child_final, L'\\');
    if (!last_sep || last_sep == child_final || last_sep[1] == L'\0') return 0;
    size_t plen = (size_t)(last_sep - child_final);
    size_t alloc_len = (plen > 0 && child_final[plen - 1] == L':') ? plen + 1 : plen;
    wchar_t *pbuf = (wchar_t *)malloc((alloc_len + 1) * sizeof(wchar_t));
    if (!pbuf) return 0;
    memcpy(pbuf, child_final, alloc_len * sizeof(wchar_t));
    pbuf[alloc_len] = L'\0';
    HANDLE hp = CreateFileW(
        pbuf, FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    free(pbuf);
    if (hp == INVALID_HANDLE_VALUE) return 0;
    BY_HANDLE_FILE_INFORMATION pinfo;
    int match = GetFileInformationByHandle(hp, &pinfo) &&
        (pinfo.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
        (pinfo.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
        pinfo.dwVolumeSerialNumber == parent_info->dwVolumeSerialNumber &&
        pinfo.nFileIndexHigh == parent_info->nFileIndexHigh &&
        pinfo.nFileIndexLow == parent_info->nFileIndexLow;
    CloseHandle(hp);
    return match;
}

/* Opens a verified bucket directory handle under `cache_dir`. `cache_dir` itself
 * may be a symlink/junction (e.g. a shared cache mount); `bucket` MUST be a real
 * non-reparse directory directly inside the resolved root. Caller closes handle
 * and frees `*bucket_final_out`. */
static HANDLE pion_cli_win_open_bucket_handle(const char *cache_dir, const char *bucket,
                                              wchar_t **bucket_final_out,
                                              BY_HANDLE_FILE_INFORMATION *bucket_info_out,
                                              int *missing_out) {
    *bucket_final_out = NULL;
    if (missing_out) *missing_out = 0;
    if (!cache_dir || !cache_dir[0] || !pion_cli_is_safe_rel_component(bucket)) {
        return INVALID_HANDLE_VALUE;
    }
    wchar_t *wc = pion_cli_utf8_to_wide(cache_dir, strlen(cache_dir));
    if (!wc) return INVALID_HANDLE_VALUE;
    HANDLE h_root = CreateFileW(
        wc, FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    DWORD root_err = (h_root == INVALID_HANDLE_VALUE) ? GetLastError() : 0;
    free(wc);
    if (h_root == INVALID_HANDLE_VALUE) {
        if (missing_out && (root_err == ERROR_FILE_NOT_FOUND || root_err == ERROR_PATH_NOT_FOUND)) {
            *missing_out = 1;
        }
        return INVALID_HANDLE_VALUE;
    }
    BY_HANDLE_FILE_INFORMATION rinfo;
    if (!GetFileInformationByHandle(h_root, &rinfo) ||
        (rinfo.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        CloseHandle(h_root);
        return INVALID_HANDLE_VALUE;
    }
    wchar_t *root_final = pion_cli_win_final_path_w(h_root);
    if (!root_final) {
        CloseHandle(h_root);
        return INVALID_HANDLE_VALUE;
    }
    wchar_t *wb_name = pion_cli_utf8_to_wide(bucket, strlen(bucket));
    if (!wb_name) {
        free(root_final);
        CloseHandle(h_root);
        return INVALID_HANDLE_VALUE;
    }
    wchar_t *wb_path = pion_cli_win_join_w(root_final, wb_name);
    free(wb_name);
    free(root_final);
    if (!wb_path) {
        CloseHandle(h_root);
        return INVALID_HANDLE_VALUE;
    }
    HANDLE h_bucket = CreateFileW(
        wb_path, FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    DWORD bucket_err = (h_bucket == INVALID_HANDLE_VALUE) ? GetLastError() : 0;
    free(wb_path);
    if (h_bucket == INVALID_HANDLE_VALUE) {
        CloseHandle(h_root);
        if (missing_out && (bucket_err == ERROR_FILE_NOT_FOUND || bucket_err == ERROR_PATH_NOT_FOUND)) {
            *missing_out = 1;
        }
        return INVALID_HANDLE_VALUE;
    }
    BY_HANDLE_FILE_INFORMATION binfo;
    wchar_t *bucket_final = pion_cli_win_final_path_w(h_bucket);
    if (!GetFileInformationByHandle(h_bucket, &binfo) ||
        (binfo.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
        (binfo.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
        !bucket_final ||
        !pion_cli_win_is_direct_child_of(&rinfo, bucket_final)) {
        free(bucket_final);
        CloseHandle(h_bucket);
        CloseHandle(h_root);
        return INVALID_HANDLE_VALUE;
    }
    CloseHandle(h_root);
    if (bucket_info_out) *bucket_info_out = binfo;
    *bucket_final_out = bucket_final;
    return h_bucket;
}

/* Handle-bound delete of a direct child inside `parent_final` via FileDispositionInfo
 * (no path re-resolution on delete). Returns:
 *   1 if deleted, 0 if ENOENT (when `ok_if_missing`), -1 on error / boundary violation. */
static int pion_cli_win_dispose_bound_child(const BY_HANDLE_FILE_INFORMATION *parent_info,
                                            const wchar_t *parent_final, const wchar_t *child_name,
                                            int allow_reparse,
                                            int check_age, int64_t now_ms, int64_t grace_ms,
                                            int ok_if_missing, int64_t *bytes_out) {
    wchar_t *child_path = pion_cli_win_join_w(parent_final, child_name);
    if (!child_path) return -1;
    HANDLE h = CreateFileW(
        child_path, DELETE | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
        OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE && allow_reparse) {
        /* Reparse-point directory symlink/junction needs BACKUP_SEMANTICS to open. */
        h = CreateFileW(
            child_path, DELETE | FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
            OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    }
    DWORD err = GetLastError();
    free(child_path);
    if (h == INVALID_HANDLE_VALUE) {
        if (ok_if_missing && (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)) {
            return 0;
        }
        return -1;
    }
    BY_HANDLE_FILE_INFORMATION fi;
    wchar_t *child_final = pion_cli_win_final_path_w(h);
    if (!GetFileInformationByHandle(h, &fi) || !child_final ||
        !pion_cli_win_is_direct_child_of(parent_info, child_final)) {
        free(child_final);
        CloseHandle(h);
        return -1;
    }
    free(child_final);
    DWORD a = fi.dwFileAttributes;
    int is_rep = (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    int is_dir = (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!allow_reparse && is_rep) {
        CloseHandle(h);
        return -1;
    }
    if (is_dir && !is_rep) {
        CloseHandle(h);
        return -1;
    }
    if (check_age) {
        int64_t mt = pion_cli_win_ft_to_ms(fi.ftLastWriteTime);
        if (mt <= 0 || now_ms - mt < grace_ms) {
            CloseHandle(h);
            return -1;
        }
    }
    int64_t sz = (!is_dir && !is_rep)
        ? (((int64_t)fi.nFileSizeHigh << 32) | (int64_t)fi.nFileSizeLow)
        : 0;
    FILE_DISPOSITION_INFO disp;
    disp.DeleteFile = TRUE;
    BOOL ok = SetFileInformationByHandle(h, FileDispositionInfo, &disp, sizeof(disp));
    CloseHandle(h);
    if (!ok) return -1;
    if (bytes_out && sz > 0) *bytes_out += sz;
    return 1;
}

/* Length-prefixed listing (`<byte_len>:<utf8_name>\n`) so filenames containing
 * newlines or arbitrary UTF-8 round-trip losslessly. With `sizes`, each name is
 * followed by `\t<bytes>` (`-1` for a directory or reparse point). */
static char *pion_cli_cas_list_bucket_impl(const char *cache_dir, const char *bucket, int sizes) {
    wchar_t *bucket_final = NULL;
    HANDLE hb = INVALID_HANDLE_VALUE;
    if (!bucket || !bucket[0]) {
        if (!cache_dir || !cache_dir[0]) return NULL;
        wchar_t *wc = pion_cli_utf8_to_wide(cache_dir, strlen(cache_dir));
        if (!wc) return NULL;
        hb = CreateFileW(
            wc, FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        free(wc);
        if (hb == INVALID_HANDLE_VALUE) return NULL;
        BY_HANDLE_FILE_INFORMATION binfo;
        bucket_final = pion_cli_win_final_path_w(hb);
        if (!GetFileInformationByHandle(hb, &binfo) ||
            (binfo.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
            (binfo.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
            !bucket_final) {
            free(bucket_final);
            CloseHandle(hb);
            return NULL;
        }
    } else {
        hb = pion_cli_win_open_bucket_handle(cache_dir, bucket, &bucket_final, NULL, NULL);
        if (hb == INVALID_HANDLE_VALUE) return NULL;
    }
    wchar_t *pat = pion_cli_win_join_w(bucket_final, L"*");
    free(bucket_final);
    if (!pat) { CloseHandle(hb); return NULL; }
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
    free(pat);
    if (h == INVALID_HANDLE_VALUE) { CloseHandle(hb); return NULL; }
    size_t cap = 4096, len = 0;
    char *out = (char *)malloc(cap);
    if (!out) { FindClose(h); CloseHandle(hb); return NULL; }
    out[0] = '\0';
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        char *u8 = pion_cli_wide_to_cstr(fd.cFileName, (DWORD)wcslen(fd.cFileName));
        if (!u8) {
            if (sizes) { free(out); FindClose(h); CloseHandle(hb); return NULL; }
            continue;
        }
        size_t ul = strlen(u8);
        char hdr[32];
        int hl = snprintf(hdr, sizeof(hdr), "%zu:", ul);
        char tail[32];
        int tl = 0;
        if (sizes) {
            long long sz = (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0
                ? -1LL
                : (long long)((((unsigned long long)fd.nFileSizeHigh) << 32) | (unsigned long long)fd.nFileSizeLow);
            tl = snprintf(tail, sizeof(tail), "\t%lld", sz);
            if (tl < 0) tl = 0;
        }
        if (hl <= 0 || len + (size_t)hl + ul + (size_t)tl + 2 > cap) {
            size_t need = len + (size_t)(hl > 0 ? hl : 0) + ul + (size_t)tl + 2;
            size_t nc = cap * 2;
            while (nc < need) nc *= 2;
            char *nb = (char *)realloc(out, nc);
            if (!nb) { free(u8); free(out); FindClose(h); CloseHandle(hb); return NULL; }
            out = nb;
            cap = nc;
        }
        memcpy(out + len, hdr, (size_t)hl);
        len += (size_t)hl;
        memcpy(out + len, u8, ul);
        len += ul;
        if (tl > 0) {
            memcpy(out + len, tail, (size_t)tl);
            len += (size_t)tl;
        }
        out[len++] = '\n';
        out[len] = '\0';
        free(u8);
    } while (FindNextFileW(h, &fd));
    /* With `sizes`, only ERROR_NO_MORE_FILES ends an enumeration. */
    if (sizes && GetLastError() != ERROR_NO_MORE_FILES) {
        free(out);
        FindClose(h);
        CloseHandle(hb);
        return NULL;
    }
    FindClose(h);
    CloseHandle(hb);
    return out;
}

char *pion_cli_cas_list_bucket_nofollow(const char *cache_dir, const char *bucket) {
    return pion_cli_cas_list_bucket_impl(cache_dir, bucket, 0);
}

char *pion_cli_cas_list_bucket_sizes_nofollow(const char *cache_dir, const char *bucket) {
    return pion_cli_cas_list_bucket_impl(cache_dir, bucket, 1);
}

/* Appends `<byte_len>:<name>\n` to the growable buffer `*out`; 0 on OOM. */
static int pion_cli_list_put(char **out, size_t *len, size_t *cap, const char *name, size_t nl) {
    char hdr[32];
    int hl = snprintf(hdr, sizeof(hdr), "%zu:", nl);
    if (hl <= 0) return 0;
    size_t need = *len + (size_t)hl + nl + 2;
    if (need > *cap) {
        size_t nc = *cap * 2;
        while (nc < need) nc *= 2;
        char *nb = (char *)realloc(*out, nc);
        if (!nb) return 0;
        *out = nb;
        *cap = nc;
    }
    memcpy(*out + *len, hdr, (size_t)hl);
    *len += (size_t)hl;
    memcpy(*out + *len, name, nl);
    *len += nl;
    (*out)[(*len)++] = '\n';
    (*out)[*len] = '\0';
    return 1;
}

/* Every entry of `path` (following a symlink or junction at `path`, as the C
 * driver does for a search directory) as a length-prefixed listing
 * (`<byte_len>:<utf8_name>\n`); "" for an empty directory, NULL when it cannot
 * be opened or the enumeration stops on anything but ERROR_NO_MORE_FILES. */
char *pion_cli_list_dir_exact(const char *path) {
    if (!path || !path[0]) return NULL;
    wchar_t *wp = pion_cli_utf8_to_wide(path, strlen(path));
    if (!wp) return NULL;
    wchar_t *pat = pion_cli_win_join_w(wp, L"*");
    free(wp);
    if (!pat) return NULL;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
    free(pat);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    size_t cap = 4096, len = 0;
    char *out = (char *)malloc(cap);
    if (!out) { FindClose(h); return NULL; }
    out[0] = '\0';
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        char *u8 = pion_cli_wide_to_cstr(fd.cFileName, (DWORD)wcslen(fd.cFileName));
        int ok = u8 && pion_cli_list_put(&out, &len, &cap, u8, strlen(u8));
        free(u8);
        if (!ok) { free(out); FindClose(h); return NULL; }
    } while (FindNextFileW(h, &fd));
    DWORD err = GetLastError();
    FindClose(h);
    if (err != ERROR_NO_MORE_FILES) { free(out); return NULL; }
    return out;
}

/* pion_cli_list_dir_stat: see the POSIX definition below; here the names are
 * those of `pion_cli_cas_list_bucket_nofollow` and the fingerprint is empty. */
char *pion_cli_list_dir_stat(const char *dir, int64_t racy_ms) {
    (void)racy_ms;
    char *names = pion_cli_cas_list_bucket_nofollow(dir, "");
    if (!names) return NULL;
    size_t dl = strlen(dir), cap = 4096, len = 0;
    char *out = (char *)malloc(cap);
    if (out) out[0] = '\0';
    for (char *p = names; out && *p;) {
        char *name = NULL;
        size_t nl = (size_t)strtoull(p, &name, 10);
        name++;
        char *path = (char *)malloc(dl + nl + 2);
        char *row = (char *)malloc(nl + 16);
        int ok = path && row;
        if (ok) {
            memcpy(path, dir, dl);
            path[dl] = '/';
            memcpy(path + dl + 1, name, nl);
            path[dl + 1 + nl] = '\0';
            int32_t kind = pion_fs_lstat_kind(path);
            int hl = snprintf(row, 16, "%d\t\t", (int)(kind == 0 ? -1 : kind));
            memcpy(row + hl, name, nl);
            ok = pion_cli_list_put(&out, &len, &cap, row, (size_t)hl + nl);
        }
        free(path);
        free(row);
        if (!ok) { free(out); out = NULL; }
        p = name + nl + 1;
    }
    free(names);
    return out;
}

int32_t pion_cli_cas_unlink_in_bucket_nofollow(const char *cache_dir, const char *bucket, const char *name) {
    if (!pion_cli_is_safe_rel_component(name)) return -1;
    wchar_t *bucket_final = NULL;
    BY_HANDLE_FILE_INFORMATION binfo;
    int missing = 0;
    HANDLE hb = pion_cli_win_open_bucket_handle(cache_dir, bucket, &bucket_final, &binfo, &missing);
    if (hb == INVALID_HANDLE_VALUE) return missing ? 0 : -1;
    wchar_t *wn = pion_cli_utf8_to_wide(name, strlen(name));
    if (!wn) { free(bucket_final); CloseHandle(hb); return -1; }
    int rc = pion_cli_win_dispose_bound_child(&binfo, bucket_final, wn, 1, 0, 0, 0, 1, NULL);
    free(wn);
    free(bucket_final);
    CloseHandle(hb);
    return rc >= 0 ? 0 : -1;
}

int64_t pion_cli_cas_unlink_regular_if_old(const char *cache_dir, const char *bucket,
                                           const char *name, int64_t now_ms, int64_t grace_ms) {
    if (!pion_cli_is_safe_rel_component(name)) return -1;
    wchar_t *bucket_final = NULL;
    BY_HANDLE_FILE_INFORMATION binfo;
    HANDLE hb = pion_cli_win_open_bucket_handle(cache_dir, bucket, &bucket_final, &binfo, NULL);
    if (hb == INVALID_HANDLE_VALUE) return -1;
    wchar_t *wn = pion_cli_utf8_to_wide(name, strlen(name));
    if (!wn) { free(bucket_final); CloseHandle(hb); return -1; }
    int64_t removed_bytes = 0;
    int rc = pion_cli_win_dispose_bound_child(
        &binfo, bucket_final, wn, 0, 1, now_ms, grace_ms, 0, &removed_bytes);
    free(wn);
    free(bucket_final);
    CloseHandle(hb);
    return rc > 0 ? removed_bytes : -1;
}

static int64_t pion_cli_bucket_child_size(const wchar_t *bucket_final,
                                          const BY_HANDLE_FILE_INFORMATION *binfo,
                                          const char *name) {
    wchar_t *wn = pion_cli_utf8_to_wide(name, strlen(name));
    if (!wn) return -1;
    wchar_t *child_path = pion_cli_win_join_w(bucket_final, wn);
    free(wn);
    if (!child_path) return -1;
    HANDLE hc = CreateFileW(
        child_path, FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
        OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    free(child_path);
    int64_t out_sz = -1;
    if (hc != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION fi;
        wchar_t *child_final = pion_cli_win_final_path_w(hc);
        if (GetFileInformationByHandle(hc, &fi) && child_final &&
            (fi.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0 &&
            pion_cli_win_is_direct_child_of(binfo, child_final)) {
            out_sz = (((int64_t)fi.nFileSizeHigh) << 32) | (int64_t)fi.nFileSizeLow;
        }
        free(child_final);
        CloseHandle(hc);
    }
    return out_sz;
}

static void pion_cli_win_dir_stats_w(const wchar_t *dir, int depth, int64_t *files, int64_t *bytes) {
    if (depth > 32) return;
    if (depth > 0 && !pion_cli_win_is_real_dir_w(dir)) return;
    size_t dl = wcslen(dir);
    wchar_t *pat = (wchar_t *)malloc((dl + 3) * sizeof(wchar_t));
    if (!pat) return;
    memcpy(pat, dir, dl * sizeof(wchar_t));
    pat[dl] = L'\\'; pat[dl + 1] = L'*'; pat[dl + 2] = L'\0';
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
    free(pat);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        DWORD a = fd.dwFileAttributes;
        if ((a & FILE_ATTRIBUTE_REPARSE_POINT) != 0) continue;
        if ((a & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            size_t fl = wcslen(fd.cFileName);
            wchar_t *child = (wchar_t *)malloc((dl + 1 + fl + 1) * sizeof(wchar_t));
            if (child) {
                memcpy(child, dir, dl * sizeof(wchar_t));
                child[dl] = L'\\';
                memcpy(child + dl + 1, fd.cFileName, fl * sizeof(wchar_t));
                child[dl + 1 + fl] = L'\0';
                pion_cli_win_dir_stats_w(child, depth + 1, files, bytes);
                free(child);
            }
        } else {
            (*files)++;
            int64_t sz = ((int64_t)fd.nFileSizeHigh << 32) | (int64_t)fd.nFileSizeLow;
            if (sz > 0) *bytes += sz;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

char *pion_cli_cas_dir_stats_nofollow(const char *root_dir, const char *subdir) {
    if (!root_dir || !root_dir[0]) return NULL;
    int64_t files = 0, bytes = 0;
    if (subdir && subdir[0]) {
        /* Follow symlink/junction on `root_dir`, strictly refuse reparse point on `subdir` and below. */
        wchar_t *bfinal = NULL;
        HANDLE hb = pion_cli_win_open_bucket_handle(root_dir, subdir, &bfinal, NULL, NULL);
        if (hb != INVALID_HANDLE_VALUE) {
            if (bfinal) pion_cli_win_dir_stats_w(bfinal, 0, &files, &bytes);
            free(bfinal);
            CloseHandle(hb);
        }
    } else {
        wchar_t *wd = pion_cli_utf8_to_wide(root_dir, strlen(root_dir));
        if (!wd) return NULL;
        HANDLE hr = CreateFileW(
            wd, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        free(wd);
        if (hr != INVALID_HANDLE_VALUE) {
            BY_HANDLE_FILE_INFORMATION ri;
            wchar_t *rf = pion_cli_win_final_path_w(hr);
            if (GetFileInformationByHandle(hr, &ri) &&
                (ri.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 && rf) {
                pion_cli_win_dir_stats_w(rf, 0, &files, &bytes);
            }
            free(rf);
            CloseHandle(hr);
        }
    }
    char *out = (char *)malloc(64);
    if (!out) return NULL;
    snprintf(out, 64, "%lld\t%lld", (long long)files, (long long)bytes);
    return out;
}


/* pion_cli_embed_read: a compile-time builtin's file, opened once and checked
 * as that opened object (no check-then-open gap): it must be a regular file
 * whose final path lies at or below `root` (the resolved package root), of at
 * most `cap` bytes. Returns a malloc'd block: int64 at offset 0 = the byte
 * count n (>= 0) followed by the n bytes, or a negative code alone: -1 not
 * found, -2 not a regular readable file, -3 outside `root`, -4 over `cap`,
 * -5 the opened file's path is unknown. NULL only when out of memory. */
static void *pion_cli_embed_code(int64_t code) {
    int64_t *b = (int64_t *)malloc(sizeof(int64_t));
    if (b) b[0] = code;
    return b;
}

static int pion_cli_embed_wchar_eq(wchar_t a, wchar_t b) {
    if (a == L'/') a = L'\\';
    if (b == L'/') b = L'\\';
    if (a >= L'A' && a <= L'Z') a = (wchar_t)(a - L'A' + L'a');
    if (b >= L'A' && b <= L'Z') b = (wchar_t)(b - L'A' + L'a');
    return a == b;
}

static void *pion_cli_embed_read_impl(const char *path, const char *root, int64_t cap,
                                      int with_fp, int64_t racy_ms) {
    (void)racy_ms;
    if (!path || !*path || !root || !*root || cap < 0) return pion_cli_embed_code(-2);
    wchar_t *wp = pion_cli_utf8_to_wide(path, strlen(path));
    wchar_t *wr = pion_cli_utf8_to_wide(root, strlen(root));
    if (!wp || !wr) {
        free(wp);
        free(wr);
        return pion_cli_embed_code(-2);
    }
    HANDLE h = CreateFileW(wp, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(wp);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        free(wr);
        return pion_cli_embed_code((e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ||
                                    e == ERROR_CANT_RESOLVE_FILENAME) ? -1 : -2);
    }
    BY_HANDLE_FILE_INFORMATION fi;
    if (GetFileType(h) != FILE_TYPE_DISK || !GetFileInformationByHandle(h, &fi) ||
        (fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        CloseHandle(h);
        free(wr);
        return pion_cli_embed_code(-2);
    }
    wchar_t *src = NULL;
    DWORD slen = 0;
    wchar_t *wbuf = pion_cli_final_path(h, &src, &slen);
    if (!wbuf) {
        CloseHandle(h);
        free(wr);
        return pion_cli_embed_code(-5);
    }
    size_t rl = wcslen(wr);
    while (rl > 1 && (wr[rl - 1] == L'\\' || wr[rl - 1] == L'/')) rl--;
    int inside = (size_t)slen >= rl;
    for (size_t i = 0; inside && i < rl; i++) {
        if (!pion_cli_embed_wchar_eq(src[i], wr[i])) inside = 0;
    }
    if (inside && (size_t)slen > rl && src[rl] != L'\\' && src[rl] != L'/') inside = 0;
    free(wbuf);
    free(wr);
    if (!inside) {
        CloseHandle(h);
        return pion_cli_embed_code(-3);
    }
    uint64_t size = ((uint64_t)fi.nFileSizeHigh << 32) | (uint64_t)fi.nFileSizeLow;
    if (size > (uint64_t)cap) {
        CloseHandle(h);
        return pion_cli_embed_code(-4);
    }
    size_t want = (size_t)size;
    size_t hdr_sz = with_fp ? (2u * sizeof(int64_t)) : sizeof(int64_t);
    char *blk = (char *)malloc(hdr_sz + want + 1);
    if (!blk) {
        CloseHandle(h);
        return NULL;
    }
    size_t total = 0;
    for (;;) {
        size_t room = want + 1 - total;
        if (room == 0) break;
        DWORD got = 0;
        DWORD ask = (DWORD)(room > 0x40000000u ? 0x40000000u : room);
        if (!ReadFile(h, blk + hdr_sz + total, ask, &got, NULL)) {
            free(blk);
            CloseHandle(h);
            return pion_cli_embed_code(-2);
        }
        if (got == 0) break;
        total += got;
        if (total > want) break;
    }
    CloseHandle(h);
    if (total > want || (int64_t)total > cap) {
        free(blk);
        return pion_cli_embed_code(-4);
    }
    int64_t n = (int64_t)total;
    memcpy(blk, &n, sizeof(n));
    if (with_fp) {
        int64_t meta_len = 0;
        memcpy(blk + sizeof(int64_t), &meta_len, sizeof(meta_len));
    }
    return blk;
}

void *pion_cli_embed_read(const char *path, const char *root, int64_t cap) {
    return pion_cli_embed_read_impl(path, root, cap, 0, -1);
}

void *pion_cli_embed_read_with_fp(const char *path, const char *root, int64_t cap, int64_t racy_ms) {
    return pion_cli_embed_read_impl(path, root, cap, 1, racy_ms);
}


#else /* POSIX */

static int64_t pion_cli_stat_mtime_ms(const struct stat *st) {
#ifdef __APPLE__
    return (int64_t)st->st_mtimespec.tv_sec * 1000LL +
           (int64_t)(st->st_mtimespec.tv_nsec / 1000000L);
#else
    return (int64_t)st->st_mtim.tv_sec * 1000LL +
           (int64_t)(st->st_mtim.tv_nsec / 1000000L);
#endif
}

/* Follows symlinks on the user-configured `cache_dir` root itself (e.g. a
 * symlinked `PION_CACHE_DIR` mount), then strictly refuses symlinks for
 * `bucket` and every entry underneath it via `openat(..., O_NOFOLLOW)`. */
static int pion_cli_open_bucket_fd(const char *cache_dir, const char *bucket) {
    if (!cache_dir || !cache_dir[0] || !pion_cli_is_safe_rel_component(bucket)) {
        errno = EINVAL;
        return -1;
    }
    int cfd = open(cache_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (cfd < 0) return -1;
    int bfd = openat(cfd, bucket, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int err = errno;
    close(cfd);
    if (bfd < 0) errno = err;
    return bfd;
}

/* Length-prefixed listing (`<byte_len>:<raw_name>\n`) so filenames containing
 * newlines or arbitrary bytes round-trip losslessly. With `sizes`, each name is
 * followed by `\t<bytes>` (`-1` for anything but a regular file, never
 * following a symlink), and an entry whose state cannot be read (anything but
 * ENOENT) or a `readdir` that stops on an error fails the whole listing (NULL). */
static char *pion_cli_cas_list_bucket_impl(const char *cache_dir, const char *bucket, int sizes) {
    int bfd = (bucket && bucket[0])
        ? pion_cli_open_bucket_fd(cache_dir, bucket)
        : ((cache_dir && cache_dir[0])
            ? open(cache_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
            : -1);
    if (bfd < 0) return NULL;
    DIR *dp = fdopendir(bfd);
    if (!dp) {
        close(bfd);
        return NULL;
    }
    size_t cap = 4096, len = 0;
    char *out = (char *)malloc(cap);
    if (!out) { closedir(dp); return NULL; }
    out[0] = '\0';
    struct dirent *de;
    for (;;) {
        errno = 0;
        de = readdir(dp);
        if (de == NULL) {
            /* With `sizes`, a listing cut short by an error is no enumeration. */
            if (sizes && errno != 0) {
                free(out);
                closedir(dp);
                return NULL;
            }
            break;
        }
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        size_t nl = strlen(de->d_name);
        char hdr[32];
        int hl = snprintf(hdr, sizeof(hdr), "%zu:", nl);
        if (hl <= 0) continue;
        char tail[32];
        int tl = 0;
        if (sizes) {
            struct stat st;
            long long sz = -1LL;
            if (fstatat(dirfd(dp), de->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
                if (S_ISREG(st.st_mode)) sz = (long long)st.st_size;
            } else if (errno != ENOENT) {
                /* An entry whose state cannot be read: the bucket was not
                 * enumerated (a vanished entry is just absent). */
                free(out);
                closedir(dp);
                return NULL;
            }
            tl = snprintf(tail, sizeof(tail), "\t%lld", sz);
            if (tl < 0) tl = 0;
        }
        if (len + (size_t)hl + nl + (size_t)tl + 2 > cap) {
            size_t nc = cap * 2;
            while (nc < len + (size_t)hl + nl + (size_t)tl + 2) nc *= 2;
            char *nb = (char *)realloc(out, nc);
            if (!nb) { free(out); closedir(dp); return NULL; }
            out = nb;
            cap = nc;
        }
        memcpy(out + len, hdr, (size_t)hl);
        len += (size_t)hl;
        memcpy(out + len, de->d_name, nl);
        len += nl;
        if (tl > 0) {
            memcpy(out + len, tail, (size_t)tl);
            len += (size_t)tl;
        }
        out[len++] = '\n';
        out[len] = '\0';
    }
    closedir(dp);
    return out;
}

char *pion_cli_cas_list_bucket_nofollow(const char *cache_dir, const char *bucket) {
    return pion_cli_cas_list_bucket_impl(cache_dir, bucket, 0);
}

char *pion_cli_cas_list_bucket_sizes_nofollow(const char *cache_dir, const char *bucket) {
    return pion_cli_cas_list_bucket_impl(cache_dir, bucket, 1);
}

/* Appends `<byte_len>:<name>\n` to the growable buffer `*out`; 0 on OOM. */
static int pion_cli_list_put(char **out, size_t *len, size_t *cap, const char *name, size_t nl) {
    char hdr[32];
    int hl = snprintf(hdr, sizeof(hdr), "%zu:", nl);
    if (hl <= 0) return 0;
    size_t need = *len + (size_t)hl + nl + 2;
    if (need > *cap) {
        size_t nc = *cap * 2;
        while (nc < need) nc *= 2;
        char *nb = (char *)realloc(*out, nc);
        if (!nb) return 0;
        *out = nb;
        *cap = nc;
    }
    memcpy(*out + *len, hdr, (size_t)hl);
    *len += (size_t)hl;
    memcpy(*out + *len, name, nl);
    *len += nl;
    (*out)[(*len)++] = '\n';
    (*out)[*len] = '\0';
    return 1;
}

/* Every entry of `path` (following a symlink at `path`, as the C driver does
 * for a search directory) as a length-prefixed listing
 * (`<byte_len>:<raw_name>\n`); "" for an empty directory, NULL when it cannot
 * be opened or `readdir` stops on an error (never a partial listing). */
char *pion_cli_list_dir_exact(const char *path) {
    if (!path || !path[0]) return NULL;
    DIR *dp = opendir(path);
    if (!dp) return NULL;
    size_t cap = 4096, len = 0;
    char *out = (char *)malloc(cap);
    if (!out) { closedir(dp); return NULL; }
    out[0] = '\0';
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(dp);
        if (de == NULL) {
            if (errno != 0) { free(out); closedir(dp); return NULL; }
            break;
        }
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        if (!pion_cli_list_put(&out, &len, &cap, de->d_name, strlen(de->d_name))) {
            free(out);
            closedir(dp);
            return NULL;
        }
    }
    closedir(dp);
    return out;
}

/* Every entry of the directory `dir` itself (never a symlink to one) with what
 * `lstat` says of it, read with one directory open and one `fstatat` each:
 * `<byte_len>:<kind>\t<fp>\t<raw_name>\n`, <kind> as `pion_fs_lstat_kind` (-1
 * when the entry vanished or cannot be read) and <fp> as `pion_cli_stat_fp` for
 * a regular file, else empty. NULL as `pion_cli_list_dir_exact`. */
char *pion_cli_list_dir_stat(const char *dir, int64_t racy_ms) {
    if (!dir || !dir[0]) return NULL;
    int fd;
    do {
        fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return NULL;
    DIR *dp = fdopendir(fd);
    if (!dp) { close(fd); return NULL; }
    size_t cap = 4096, len = 0;
    char *out = (char *)malloc(cap);
    if (!out) { closedir(dp); return NULL; }
    out[0] = '\0';
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(dp);
        if (!de) {
            if (errno == 0) break;
            free(out);
            closedir(dp);
            return NULL;
        }
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        struct stat st;
        int kind = -1;
        char fp[128] = "";
        if (fstatat(dirfd(dp), de->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
            kind = S_ISREG(st.st_mode) ? 1 : S_ISDIR(st.st_mode) ? 2 : S_ISLNK(st.st_mode) ? 3 : 4;
            if (kind == 1 && !pion_cli_format_stat_fp_struct(&st, racy_ms, fp, sizeof(fp))) fp[0] = '\0';
        }
        char row[sizeof(de->d_name) + sizeof(fp) + 16];
        int rl = snprintf(row, sizeof(row), "%d\t%s\t%s", kind, fp, de->d_name);
        if (rl < 0 || (size_t)rl >= sizeof(row) || !pion_cli_list_put(&out, &len, &cap, row, (size_t)rl)) {
            free(out);
            closedir(dp);
            return NULL;
        }
    }
    closedir(dp);
    return out;
}

int32_t pion_cli_cas_unlink_in_bucket_nofollow(const char *cache_dir, const char *bucket, const char *name) {
    if (!pion_cli_is_safe_rel_component(name)) return -1;
    int bfd = pion_cli_open_bucket_fd(cache_dir, bucket);
    if (bfd < 0) return (errno == ENOENT) ? 0 : -1;
    int rc = unlinkat(bfd, name, 0);
    int err = errno;
    close(bfd);
    return (rc == 0 || err == ENOENT) ? 0 : -1;
}

int64_t pion_cli_cas_unlink_regular_if_old(const char *cache_dir, const char *bucket,
                                           const char *name, int64_t now_ms, int64_t grace_ms) {
    if (!pion_cli_is_safe_rel_component(name)) return -1;
    int bfd = pion_cli_open_bucket_fd(cache_dir, bucket);
    if (bfd < 0) return -1;
    struct stat st;
    if (fstatat(bfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode)) {
        close(bfd);
        return -1;
    }
    int64_t mt = pion_cli_stat_mtime_ms(&st);
    if (mt <= 0 || now_ms - mt < grace_ms) {
        close(bfd);
        return -1;
    }
    int64_t sz = st.st_size >= 0 ? (int64_t)st.st_size : 0;
    int rc = unlinkat(bfd, name, 0);
    close(bfd);
    return rc == 0 ? sz : -1;
}

static int64_t pion_cli_bucket_child_size(int bfd, const char *name) {
    struct stat st;
    int ok = (fstatat(bfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode));
    return ok ? (st.st_size >= 0 ? (int64_t)st.st_size : 0) : -1;
}

static void pion_cli_posix_dir_stats_fd(int dfd, int depth, int64_t *files, int64_t *bytes) {
    if (depth > 32) {
        close(dfd);
        return;
    }
    DIR *dp = fdopendir(dfd);
    if (!dp) {
        close(dfd);
        return;
    }
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        struct stat st;
        if (fstatat(dfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            int sub = openat(dfd, de->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub >= 0) pion_cli_posix_dir_stats_fd(sub, depth + 1, files, bytes);
        } else if (S_ISREG(st.st_mode)) {
            (*files)++;
            if (st.st_size > 0) *bytes += (int64_t)st.st_size;
        }
    }
    closedir(dp);
}

char *pion_cli_cas_dir_stats_nofollow(const char *root_dir, const char *subdir) {
    if (!root_dir || !root_dir[0]) return NULL;
    int64_t files = 0, bytes = 0;
    int dfd = (subdir && subdir[0])
        ? pion_cli_open_bucket_fd(root_dir, subdir)
        : open(root_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        pion_cli_posix_dir_stats_fd(dfd, 0, &files, &bytes);
    }
    char *out = (char *)malloc(64);
    if (!out) return NULL;
    snprintf(out, 64, "%lld\t%lld", (long long)files, (long long)bytes);
    return out;
}

int32_t pion_cli_win_argc(void) {
    return -1;
}

char *pion_cli_win_argv(int32_t idx) {
    (void)idx;
    return NULL;
}

int32_t pion_cli_dir_is_case_insensitive(const char *dir) {
    if (!dir || !*dir) return 0;
#if defined(__APPLE__) && defined(_PC_CASE_SENSITIVE)
    long v = pathconf(dir, _PC_CASE_SENSITIVE);
    if (v == 0) return 1;
    if (v > 0) return 0;
#elif defined(__linux__) && defined(FS_IOC_GETFLAGS)
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        int flags = 0;
        int ok = (ioctl(dfd, FS_IOC_GETFLAGS, &flags) == 0);
        close(dfd);
        if (ok && (flags & FS_CASEFOLD_FL) != 0) return 1;
    }
#endif
    return 0;
}

static int pion_cli_is_all_ascii(const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p >= 0x80) return 0;
    }
    return 1;
}

static int pion_cli_ascii_eq_ci(const char *a, const char *b) {
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + 32);
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + 32);
        if (ca != cb) return 0;
    }
    return *a == '\0' && *b == '\0';
}

/* Return 1 when absent basenames `name_a` and `name_b` resolve to the same
 * entry under `dir`'s actual filesystem case/normalization rules, 0 when
 * confirmed distinct, or -1 if the directory probe could not execute.
 * Pure-ASCII distinct names return 0 in memory without syscalls; on macOS,
 * non-ASCII names always probe kernel semantics because even case-sensitive
 * APFS/HFS+ volumes apply Unicode normalization equivalence. */
int32_t pion_cli_same_absent_name(const char *dir, const char *name_a, const char *name_b) {
    if (!dir || !*dir || !name_a || !*name_a || !name_b || !*name_b) return -1;
    if (strcmp(name_a, name_b) == 0) return 1;
    if (pion_cli_is_all_ascii(name_a) && pion_cli_is_all_ascii(name_b)) {
        if (!pion_cli_ascii_eq_ci(name_a, name_b)) return 0;
        return pion_cli_dir_is_case_insensitive(dir) ? 1 : 0;
    }
#ifndef __APPLE__
    if (!pion_cli_dir_is_case_insensitive(dir)) return 0;
#endif
    /* Non-ASCII names on macOS (NFC/NFD normalization even on case-sensitive
     * APFS) or in a case-insensitive/casefolded directory: probe kernel
     * semantics inside an isolated 0700 subdir without touching real targets. */
    char sub_suffix[96];
    snprintf(sub_suffix, sizeof(sub_suffix), ".pion-eq.%lld.%lld",
             (long long)getpid(), (long long)pion_cli_next_seq());
    size_t dlen = strlen(dir);
    size_t slen = strlen(sub_suffix);
    int need_sep = (dlen > 0 && dir[dlen - 1] != '/');
    char *sub = (char *)malloc(dlen + (size_t)need_sep + slen + 1);
    if (!sub) return -1;
    memcpy(sub, dir, dlen);
    if (need_sep) sub[dlen] = '/';
    memcpy(sub + dlen + need_sep, sub_suffix, slen + 1);
    if (mkdir(sub, 0700) != 0) {
        free(sub);
        return -1;
    }
    size_t sublen = strlen(sub);
    size_t alen = strlen(name_a);
    size_t blen = strlen(name_b);
    char *pa = (char *)malloc(sublen + 1 + alen + 1);
    char *pb = (char *)malloc(sublen + 1 + blen + 1);
    int32_t same = -1;
    if (pa && pb) {
        memcpy(pa, sub, sublen); pa[sublen] = '/'; memcpy(pa + sublen + 1, name_a, alen + 1);
        memcpy(pb, sub, sublen); pb[sublen] = '/'; memcpy(pb + sublen + 1, name_b, blen + 1);
        int fd = open(pa, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) {
            close(fd);
            struct stat st;
            if (lstat(pb, &st) == 0) {
                same = 1;
            } else if (errno == ENOENT) {
                same = 0;
            }
            (void)unlink(pa);
        }
    }
    free(pa); free(pb);
    (void)rmdir(sub);
    free(sub);
    return same;
}

static int pion_cli_exceeds_fsize_limit(int64_t len) {
    if (len <= 0) return 0;
    struct rlimit rl;
    if (getrlimit(RLIMIT_FSIZE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
        if ((uint64_t)len > (uint64_t)rl.rlim_cur) return 1;
    }
    return 0;
}

#ifdef SIGXFSZ
static pthread_mutex_t g_pion_cli_sigxfsz_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_pion_cli_sigxfsz_depth = 0;
static struct sigaction g_pion_cli_sigxfsz_saved;
#endif

static int pion_cli_suppress_sigxfsz(void) {
#ifdef SIGXFSZ
    pthread_mutex_lock(&g_pion_cli_sigxfsz_mu);
    int ok = 1;
    if (g_pion_cli_sigxfsz_depth == 0) {
        struct sigaction ign;
        memset(&ign, 0, sizeof(ign));
        ign.sa_handler = SIG_IGN;
        sigemptyset(&ign.sa_mask);
        if (sigaction(SIGXFSZ, &ign, &g_pion_cli_sigxfsz_saved) != 0) {
            ok = 0;
        }
    }
    if (ok) g_pion_cli_sigxfsz_depth++;
    pthread_mutex_unlock(&g_pion_cli_sigxfsz_mu);
    return ok;
#else
    return 0;
#endif
}

static void pion_cli_restore_sigxfsz(int saved) {
#ifdef SIGXFSZ
    if (!saved) return;
    pthread_mutex_lock(&g_pion_cli_sigxfsz_mu);
    if (g_pion_cli_sigxfsz_depth > 0) {
        g_pion_cli_sigxfsz_depth--;
        if (g_pion_cli_sigxfsz_depth == 0) {
            (void)sigaction(SIGXFSZ, &g_pion_cli_sigxfsz_saved, NULL);
        }
    }
    pthread_mutex_unlock(&g_pion_cli_sigxfsz_mu);
#else
    (void)saved;
#endif
}

static char *pion_cli_make_sibling_tmp_path(const char *path, const char *suffix) {
    size_t plen = strlen(path);
    size_t dir_len = 0;
    for (size_t i = plen; i > 0; i--) {
        if (path[i - 1] == '/') {
            dir_len = i;
            break;
        }
    }
    size_t slen = strlen(suffix);
    char *tmp = (char *)malloc(dir_len + slen + 1);
    if (!tmp) return NULL;
    if (dir_len > 0) memcpy(tmp, path, dir_len);
    memcpy(tmp + dir_len, suffix, slen + 1);
    return tmp;
}

static char *pion_cli_non_report_tag(void) {
    char *s = (char *)malloc(2);
    if (!s) return NULL;
    s[0] = 'N';
    s[1] = '\0';
    return s;
}

static int pion_cli_write_all_fd(int fd, const char *data, int64_t len) {
    int64_t off = 0;
    while (off < len) {
        ssize_t wr = write(fd, data + off, (size_t)(len - off));
        if (wr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (wr == 0) return -1;
        off += (int64_t)wr;
    }
    return 0;
}

/* Atomically create a new file at `path` without ever replacing an existing
 * directory entry (file, symlink, directory). Uses a short sibling temp file +
 * POSIX link(2) (which never overwrites `path`). Returns 0 created,
 * 1 already exists, -1 IO error (including filesystems without hardlinks,
 * letting the driver degrade cleanly to an IO warning without exposing a
 * partial file at `path`). */
int32_t pion_cli_create_file_excl(const char *path, const char *data, int64_t len) {
    if (!path || !*path || (!data && len > 0) || len < 0) return -1;
    if (pion_cli_exceeds_fsize_limit(len)) return -1;
    char suffix[96];
    snprintf(suffix, sizeof(suffix), ".pion-diag.%lld.%lld.tmp",
             (long long)getpid(), (long long)pion_cli_next_seq());
    char *tmp = pion_cli_make_sibling_tmp_path(path, suffix);
    if (!tmp) return -1;
    int tfd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
    if (tfd < 0) {
        free(tmp);
        return -1;
    }
    int saved_sig = pion_cli_suppress_sigxfsz();
    int wr_ok = (pion_cli_write_all_fd(tfd, data, len) == 0);
    if (close(tfd) != 0) wr_ok = 0;
    pion_cli_restore_sigxfsz(saved_sig);
    if (!wr_ok) {
        (void)unlink(tmp);
        free(tmp);
        return -1;
    }
    if (link(tmp, path) == 0) {
        (void)unlink(tmp);
        free(tmp);
        return 0;
    }
    int lerr = errno;
    (void)unlink(tmp);
    free(tmp);
    if (lerr == EEXIST) return 1;
    return -1;
}

/* Atomically publish an already-staged file `src_tmp` to `dst` without
 * replacing any existing entry (regular file, symlink, or directory) at `dst`.
 * Returns 0 published (and unlinks `src_tmp`), 1 already exists (leaving `dst`
 * untouched; caller cleans `src_tmp`), -1 IO error.
 * On APFS `link` + `unlink` costs about four times one rename (5.8M against
 * 1.4M instructions), and a build publishes each object this way. */
int32_t pion_cli_publish_file_excl(const char *src_tmp, const char *dst) {
    if (!src_tmp || !*src_tmp || !dst || !*dst) return -1;
#if defined(__APPLE__) && defined(RENAME_EXCL)
    if (renamex_np(src_tmp, dst, RENAME_EXCL) == 0) return 0;
    if (errno == EEXIST) return 1;
    /* A file system without it (ENOTSUP): link. */
#endif
    if (link(src_tmp, dst) == 0) {
        (void)unlink(src_tmp);
        return 0;
    }
    int err = errno;
    if (err == EEXIST) return 1;
    return -1;
}

/* Open an existing regular file at `path` (without following symlinks) for
 * read/write, acquire exclusive flock(2), and verify the open fd still matches
 * lstat(path). Returns fd >= 0 on success, -2 missing, -3 non-regular/symlink/
 * readonly conflict, -4 replaced concurrently (retry), -1 IO error. */
int64_t pion_cli_open_regular_rw_locked(const char *path) {
    if (!path || !*path) return -1;
    int fd = open(path, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        int err = errno;
        if (err == ENOENT) return -2;
        if (err == ELOOP || err == EISDIR || err == ENXIO || err == EOPNOTSUPP ||
            err == EACCES || err == EROFS) {
            struct stat lst;
            if (lstat(path, &lst) == 0) return -3;
            if (errno == ENOENT) return -2;
            return -1;
        }
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return -3;
    }
    while (flock(fd, LOCK_EX) != 0) {
        if (errno == EINTR) continue;
        close(fd);
        return -1;
    }
    struct stat lst;
    if (lstat(path, &lst) != 0) {
        int err = errno;
        (void)flock(fd, LOCK_UN);
        close(fd);
        return err == ENOENT ? -2 : -1;
    }
    if (!S_ISREG(lst.st_mode)) {
        (void)flock(fd, LOCK_UN);
        close(fd);
        return -3;
    }
    if (fstat(fd, &st) != 0 || st.st_dev != lst.st_dev || st.st_ino != lst.st_ino) {
        (void)flock(fd, LOCK_UN);
        close(fd);
        return -4;
    }
    return (int64_t)fd;
}

/* Read locked open fd up to `max_bytes`.
 * Returns NULL on IO error, "N" on definite non-report content (non-regular,
 * empty, >max_bytes, extra bytes, NUL), or "V<content>" on clean read. */
char *pion_cli_read_fd_bounded(int64_t handle, int64_t max_bytes) {
    if (handle < 0 || max_bytes <= 0) return NULL;
    int fd = (int)handle;
    struct stat st;
    if (fstat(fd, &st) != 0) return NULL;
    if (!S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > max_bytes) {
        return pion_cli_non_report_tag();
    }
    if (lseek(fd, 0, SEEK_SET) != 0) return NULL;
    size_t n = (size_t)st.st_size;
    char *buf = (char *)malloc(n + 2);
    if (!buf) return NULL;
    buf[0] = 'V';
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, buf + 1 + got, n - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            free(buf);
            return NULL;
        }
        if (r == 0) { free(buf); return NULL; }
        got += (size_t)r;
    }
    /* Ensure no extra bytes appeared beyond expected size. */
    char extra;
    ssize_t er;
    do {
        er = read(fd, &extra, 1);
    } while (er < 0 && errno == EINTR);
    if (er < 0) {
        free(buf);
        return NULL;
    }
    if (er > 0) {
        free(buf);
        return pion_cli_non_report_tag();
    }
    if (memchr(buf + 1, '\0', n) != NULL) {
        free(buf);
        return pion_cli_non_report_tag();
    }
    buf[n + 1] = '\0';
    return buf;
}

int32_t pion_cli_overwrite_fd_and_close(
    int64_t handle,
    const char *data,
    int64_t len,
    const char *old_data,
    int64_t old_len
) {
    if (handle < 0) return -1;
    int fd = (int)handle;
    int32_t rc = -1;
    if (len >= 0 && (data || len == 0) && !pion_cli_exceeds_fsize_limit(len) &&
        lseek(fd, 0, SEEK_SET) == 0) {
        int saved_sig = pion_cli_suppress_sigxfsz();
        if (pion_cli_write_all_fd(fd, data, len) == 0 && ftruncate(fd, (off_t)len) == 0) {
            rc = 0;
        } else if (old_data && old_len > 0 && lseek(fd, 0, SEEK_SET) == 0) {
            int rb_ok = (pion_cli_write_all_fd(fd, old_data, old_len) == 0);
            if (rb_ok && ftruncate(fd, (off_t)old_len) != 0) {
                rb_ok = 0;
            }
            (void)rb_ok;
        }
        pion_cli_restore_sigxfsz(saved_sig);
    }
    (void)flock(fd, LOCK_UN);
    if (close(fd) != 0) rc = -1;
    return rc;
}

void pion_cli_close_locked_fd(int64_t handle) {
    if (handle < 0) return;
    int fd = (int)handle;
    (void)flock(fd, LOCK_UN);
    close(fd);
}

/* pion_cli_embed_read: see the Windows definition above (same contract). */
static void *pion_cli_embed_code(int64_t code) {
    int64_t *b = (int64_t *)malloc(sizeof(int64_t));
    if (b) b[0] = code;
    return b;
}

#if defined(__APPLE__)
static int pion_cli_embed_errno_code(int err) {
    if (err == ENOENT) return -1;
    if (err == ELOOP || err == ENOTDIR) return -3;
    return -2;
}

/* On macOS, XNU's vnode path cache can drift to an external alias during
 * concurrent access to, or creation/removal of, sibling hardlinks, causing
 * F_GETPATH to return a sibling link outside `root` or fail. Re-open strictly
 * from `root` via openat(..., O_NOFOLLOW) and re-check the parent directory's
 * F_GETPATH after opening the leaf so symlinks and ancestor swaps stay
 * rejected. Returns 0 on success, or a negative embed_read error code. */
static int pion_cli_embed_reopen_hardlink_apple(const char *path,
                                                const char *root,
                                                size_t rl,
                                                int *fd_out,
                                                struct stat *st_out,
                                                char *real_out,
                                                size_t real_cap) {
#ifdef O_SEARCH
    const int dir_flags = O_SEARCH | O_DIRECTORY | O_CLOEXEC;
#else
    const int dir_flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
#endif
    char root_norm[4096];
    if (rl == 0 || rl >= sizeof(root_norm)) return -3;
    memcpy(root_norm, root, rl);
    root_norm[rl] = '\0';

    char cand[4096];
    if (!realpath(path, cand)) return pion_cli_embed_errno_code(errno);
    if (strncmp(cand, root_norm, rl) != 0) return -3;
    int root_is_slash = (rl == 1 && root_norm[0] == '/');
    if (!root_is_slash && cand[rl] != '/') return -3;
    const char *rel = root_is_slash ? (cand + 1) : (cand + rl + 1);
    if (!*rel) return -3;

    int dir_fd;
    do {
        dir_fd = open(root_norm, dir_flags);
    } while (dir_fd < 0 && errno == EINTR);
    if (dir_fd < 0) return pion_cli_embed_errno_code(errno);

    char dir_real[4096];
    if (fcntl(dir_fd, F_GETPATH, dir_real) == -1) {
        close(dir_fd);
        return -3;
    }
    size_t drl = strlen(dir_real);
    while (drl > 1 && dir_real[drl - 1] == '/') drl--;
    dir_real[drl] = '\0';
    if (strcmp(dir_real, root_norm) != 0) {
        close(dir_fd);
        return -3;
    }

    char comp[4096];
    const char *p = rel;
    for (;;) {
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if (len == 0 || len >= sizeof(comp) ||
            (len == 1 && p[0] == '.') ||
            (len == 2 && p[0] == '.' && p[1] == '.')) {
            close(dir_fd);
            return -3;
        }
        memcpy(comp, p, len);
        comp[len] = '\0';
        if (slash) {
            int next_fd;
            do {
                next_fd = openat(dir_fd, comp, dir_flags | O_NOFOLLOW);
            } while (next_fd < 0 && errno == EINTR);
            if (next_fd < 0) {
                int err = errno;
                close(dir_fd);
                return pion_cli_embed_errno_code(err);
            }
            close(dir_fd);
            dir_fd = next_fd;
            p = slash + 1;
            continue;
        }
        int fd2;
        do {
            fd2 = openat(dir_fd, comp, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
        } while (fd2 < 0 && errno == EINTR);
        if (fd2 < 0) {
            int err = errno;
            close(dir_fd);
            return pion_cli_embed_errno_code(err);
        }
        if (fcntl(dir_fd, F_GETPATH, dir_real) == -1) {
            close(fd2);
            close(dir_fd);
            return -3;
        }
        close(dir_fd);
        drl = strlen(dir_real);
        while (drl > 1 && dir_real[drl - 1] == '/') drl--;
        dir_real[drl] = '\0';
        size_t parent_len = (size_t)(p - cand);
        if (parent_len > 1 && cand[parent_len - 1] == '/') parent_len--;
        if (drl != parent_len || memcmp(dir_real, cand, parent_len) != 0) {
            close(fd2);
            return -3;
        }
        struct stat st_new;
        if (fstat(fd2, &st_new) != 0 || !S_ISREG(st_new.st_mode) || st_new.st_size < 0) {
            close(fd2);
            return -2;
        }
        int need_sep = !(drl == 1 && dir_real[0] == '/');
        if (drl + (size_t)need_sep + len >= real_cap) {
            close(fd2);
            return -5;
        }
        memcpy(real_out, dir_real, drl);
        size_t pos = drl;
        if (need_sep) real_out[pos++] = '/';
        memcpy(real_out + pos, comp, len);
        real_out[pos + len] = '\0';
        *fd_out = fd2;
        *st_out = st_new;
        return 0;
    }
}
#endif /* __APPLE__ */

static void *pion_cli_embed_read_impl(const char *path, const char *root, int64_t cap,
                                      int with_fp, int64_t racy_ms) {
    if (!path || !*path || !root || !*root || cap < 0) return pion_cli_embed_code(-2);
    int fd;
    do {
        fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        return pion_cli_embed_code((errno == ENOENT || errno == ELOOP || errno == ENOTDIR) ? -1 : -2);
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        close(fd);
        return pion_cli_embed_code(-2);
    }
    char fp1[128];
    int ok1 = with_fp ? pion_cli_format_stat_fp_struct(&st, racy_ms, fp1, sizeof(fp1)) : 0;
    /* The opened object's own path, not the name that was opened. */
    char real[4096];
#if defined(__APPLE__)
    if (fcntl(fd, F_GETPATH, real) == -1) real[0] = '\0';
#elif defined(__linux__)
    {
        char link[64];
        snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
        ssize_t rn = readlink(link, real, sizeof(real) - 1);
        if (rn <= 0 || (size_t)rn >= sizeof(real) - 1) {
            close(fd);
            return pion_cli_embed_code(-5);
        }
        real[rn] = '\0';
    }
#else
    close(fd);
    return pion_cli_embed_code(-5);
#endif
    size_t rl = strlen(root);
    while (rl > 1 && root[rl - 1] == '/') rl--;
    int inside = strncmp(real, root, rl) == 0 &&
                 (real[rl] == '\0' || real[rl] == '/' || (rl == 1 && root[0] == '/'));
    if (!inside) {
#if defined(__APPLE__)
        {
            int fd2 = -1;
            struct stat st_new;
            int rc = pion_cli_embed_reopen_hardlink_apple(path, root, rl, &fd2, &st_new, real, sizeof(real));
            if (rc != 0) {
                close(fd);
                return pion_cli_embed_code(rc);
            }
            close(fd);
            fd = fd2;
            st = st_new;
            if (with_fp) {
                ok1 = pion_cli_format_stat_fp_struct(&st, racy_ms, fp1, sizeof(fp1));
            }
            inside = 1;
        }
#else
        close(fd);
        return pion_cli_embed_code(-3);
#endif
    }
    if ((uint64_t)st.st_size > (uint64_t)cap) {
        close(fd);
        return pion_cli_embed_code(-4);
    }
    size_t want = (size_t)st.st_size;
    size_t hdr_sz = with_fp ? (2u * sizeof(int64_t)) : sizeof(int64_t);
    size_t real_len = strlen(real);
    size_t max_meta = with_fp ? (sizeof(fp1) + 1u + real_len) : 0u;
    if (want > SIZE_MAX - hdr_sz - 1u - max_meta) {
        close(fd);
        return NULL;
    }
    char *blk = (char *)malloc(hdr_sz + want + 1u + max_meta);
    if (!blk) {
        close(fd);
        return NULL;
    }
    size_t total = 0;
    for (;;) {
        size_t room = want + 1u - total;
        if (room == 0) break;
        ssize_t got = read(fd, blk + hdr_sz + total, room > (1u << 30) ? (1u << 30) : room);
        if (got < 0) {
            if (errno == EINTR) continue;
            free(blk);
            close(fd);
            return pion_cli_embed_code(-2);
        }
        if (got == 0) break;
        total += (size_t)got;
        if (total > want) break;
    }
    int64_t meta_len = 0;
    if (with_fp && ok1 && total == want && fp1[0] == 's' && fp1[1] == ':') {
        struct stat st2;
        char fp2[128];
        if (fstat(fd, &st2) == 0 &&
            st2.st_nlink > 0 &&
            pion_cli_stat_same(&st, &st2) &&
            pion_cli_format_stat_fp_struct(&st2, racy_ms, fp2, sizeof(fp2)) &&
            fp2[0] == 's' && fp2[1] == ':' &&
            strcmp(fp1, fp2) == 0 &&
            strchr(real, '\n') == NULL &&
            strchr(real, '\t') == NULL &&
            strchr(real, '\r') == NULL) {
            size_t fp_len = strlen(fp1);
            char *dst = blk + hdr_sz + total;
            memcpy(dst, fp1, fp_len);
            dst[fp_len] = '\n';
            memcpy(dst + fp_len + 1u, real, real_len);
            meta_len = (int64_t)(fp_len + 1u + real_len);
        }
    }
    close(fd);
    if (total > want || (int64_t)total > cap) {
        free(blk);
        return pion_cli_embed_code(-4);
    }
    int64_t n = (int64_t)total;
    memcpy(blk, &n, sizeof(n));
    if (with_fp) {
        memcpy(blk + sizeof(int64_t), &meta_len, sizeof(meta_len));
    }
    return blk;
}

void *pion_cli_embed_read(const char *path, const char *root, int64_t cap) {
    return pion_cli_embed_read_impl(path, root, cap, 0, -1);
}

void *pion_cli_embed_read_with_fp(const char *path, const char *root, int64_t cap, int64_t racy_ms) {
    return pion_cli_embed_read_impl(path, root, cap, 1, racy_ms);
}

#endif /* _WIN32 */

int64_t pion_cli_cas_file_size_nofollow(const char *cache_dir, const char *bucket, const char *name) {
    if (!pion_cli_is_safe_rel_component(name)) return -1;
#ifdef _WIN32
    wchar_t *bucket_final = NULL;
    BY_HANDLE_FILE_INFORMATION binfo;
    HANDLE hb = pion_cli_win_open_bucket_handle(cache_dir, bucket, &bucket_final, &binfo, NULL);
    if (hb == INVALID_HANDLE_VALUE) return -1;
    int64_t size = pion_cli_bucket_child_size(bucket_final, &binfo, name);
    free(bucket_final);
    CloseHandle(hb);
#else
    int bfd = pion_cli_open_bucket_fd(cache_dir, bucket);
    if (bfd < 0) return -1;
    int64_t size = pion_cli_bucket_child_size(bfd, name);
    close(bfd);
#endif
    return size;
}

/* One decimal result per input row, including invalid or missing children.
 * Keep the directory open only for this snapshot, never across batches. */
char *pion_cli_cas_bucket_sizes_nofollow(const char *cache_dir, const char *bucket, const char *names_nl) {
    if (!names_nl) return NULL;
    if (!*names_nl) return (char *)calloc(1, 1);
    size_t rows = 0;
    for (const char *p = names_nl; *p; p++)
        if (*p == '\n' || !p[1]) rows++;
    if (rows > (SIZE_MAX - 1) / 21) return NULL;
#ifdef _WIN32
    wchar_t *bucket_final = NULL;
    BY_HANDLE_FILE_INFORMATION binfo;
    HANDLE hb = pion_cli_win_open_bucket_handle(cache_dir, bucket, &bucket_final, &binfo, NULL);
    if (hb == INVALID_HANDLE_VALUE) return NULL;
#else
    int bfd = pion_cli_open_bucket_fd(cache_dir, bucket);
    if (bfd < 0) return NULL;
#endif
    size_t len = strlen(names_nl) + 1;
    char *names = (char *)malloc(len);
    char *out = (char *)malloc(rows * 21 + 1);
    if (names && out) {
        memcpy(names, names_nl, len);
        char *dst = out;
        for (char *name = names; *name;) {
            char *end = strchr(name, '\n');
            if (end) *end = 0;
            int64_t size = -1;
            if (pion_cli_is_safe_rel_component(name)) {
#ifdef _WIN32
                size = pion_cli_bucket_child_size(bucket_final, &binfo, name);
#else
                size = pion_cli_bucket_child_size(bfd, name);
#endif
            }
            dst += snprintf(dst, 22, "%lld\n", (long long)size);
            if (!end) break;
            name = end + 1;
        }
    } else {
        free(out);
        out = NULL;
    }
    free(names);
#ifdef _WIN32
    free(bucket_final);
    CloseHandle(hb);
#else
    close(bfd);
#endif
    return out;
}

/* ---- Semantic compiler identity for CAS keys (SPEC.md §6 "Compiler Fingerprint") ----
 *
 * `pion_cli_compiler_id` names what decides this `pionc`'s output, never how
 * the host C toolchain linked it: `pion_cli_link_id` is the SHA-256 over the
 * content of every Pion object `pionc` linked into itself (a strong definition
 * that `pionc build` adds when it links against `libpionrt_cli*.a`, overriding
 * the empty seed definition), and `PION_CLI_SRC_ID` the SHA-256 of the runtime
 * sources `scripts/build-runtime.sh` compiled into `libpionrt_cli.a`. Either
 * missing (a seed linked by hand, a hand-built archive) returns NULL
 * and `pionc` falls back to `pion_cli_self_image_id`. */
#ifndef PION_CLI_SRC_ID
#define PION_CLI_SRC_ID ""
#endif

#ifndef PION_GIT_REV
#define PION_GIT_REV ""
#endif

const char *pion_cli_git_rev(void) {
    return PION_GIT_REV;
}

static int pion_cli_is_hex64(const volatile char *s) {
    for (int i = 0; i < 64; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return 0;
    }
    return 1;
}

#if defined(_WIN32)
/* COFF: the seed fallback is a separate archive member. A generated object
 * before the archive satisfies this reference without pulling it in. */
extern const char pion_cli_link_id[65];
#else
__attribute__((weak)) const char pion_cli_link_id[65] = {0};
#endif

char *pion_cli_compiler_id(void) {
    static const char src[] = PION_CLI_SRC_ID;
    const volatile char *lid = pion_cli_link_id;
    if (sizeof(src) != 65 || !pion_cli_is_hex64(src) || !pion_cli_is_hex64(lid) || lid[64] != '\0') {
        return NULL;
    }
    char *out = (char *)malloc(3 + 64 + 1 + 64 + 1);
    if (!out) return NULL;
    memcpy(out, "v1:", 3);
    for (int i = 0; i < 64; i++) out[3 + i] = lid[i];
    out[67] = ':';
    memcpy(out + 68, src, 64);
    out[132] = '\0';
    return out;
}

/* The source identity `scripts/build-qbe.sh` compiles into `qbe`
 * (`"\nPION-QBE-SRC-ID:<64 hex>\n"`, SHA-256 of `vendor/qbe/`), read from the
 * binary at `path`; NULL when absent, ambiguous or unreadable (`pionc` then
 * keys on the binary's content hash). */
char *pion_cli_qbe_src_id(const char *path) {
    static const char tag[] = "\nPION-QBE-SRC-ID:";
    const size_t tlen = sizeof(tag) - 1;
    const size_t mlen = tlen + 65;
    const size_t keep = mlen - 1;
    const size_t aoff = 6; /* 'Q' in tag: far rarer than '\n' in executables */
    const size_t bsz = 65536; /* stays below glibc's 128 KiB mmap threshold */
    const size_t max_bytes = (size_t)64 << 20;
    if (!path || !*path) return NULL;
#ifdef _WIN32
    wchar_t *wp = pion_cli_utf8_to_wide(path, strlen(path));
    if (!wp) return NULL;
    FILE *f = _wfopen(wp, L"rbN");
    free(wp);
    if (!f) return NULL;
#else
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
#endif
    char *buf = (char *)malloc(bsz);
    if (!buf) {
#ifdef _WIN32
        fclose(f);
#else
        close(fd);
#endif
        return NULL;
    }
    char found[65];
    int nfound = 0, err = 0;
    size_t carry = 0, total = 0;
    for (;;) {
        size_t want = bsz - carry;
        size_t got = 0;
#ifdef _WIN32
        got = fread(buf + carry, 1, want, f);
        if (got == 0 && ferror(f)) { err = 1; break; }
#else
        ssize_t r;
        do {
            r = read(fd, buf + carry, want);
        } while (r < 0 && errno == EINTR);
        if (r < 0) { err = 1; break; }
        got = (size_t)r;
#endif
        if (got == 0) break;
        if (got >= max_bytes - total) { err = 1; break; }
        total += got;
        size_t len = carry + got;
        if (len >= mlen) {
            const char *s = buf;
            const char *limit = buf + (len - mlen) + 1;
            while (s < limit) {
                const char *hit = (const char *)memchr(s + aoff, tag[aoff], (size_t)(limit - s));
                if (!hit) break;
                const char *cand = hit - aoff;
                if (memcmp(cand, tag, tlen) == 0 &&
                    pion_cli_is_hex64(cand + tlen) &&
                    cand[tlen + 64] == '\n') {
                    if (nfound > 0 && memcmp(found, cand + tlen, 64) != 0) {
                        err = 1;
                        break;
                    }
                    memcpy(found, cand + tlen, 64);
                    found[64] = '\0';
                    nfound++;
                }
                s = cand + 1;
            }
            if (err) break;
            memmove(buf, buf + (len - keep), keep);
            carry = keep;
        } else {
            carry = len;
        }
    }
    free(buf);
#ifdef _WIN32
    fclose(f);
#else
    close(fd);
#endif
    if (err || nfound == 0) return NULL;
    char *out = (char *)malloc(65);
    if (out) memcpy(out, found, 65);
    return out;
}

static unsigned char *pion_cli_err_tail_append(unsigned char *buf, size_t *len, size_t *cap,
                                               const unsigned char *tail, size_t tn) {
    if (!buf) return NULL;
    size_t s = 0;
    while (s < tn && (tail[s] & 0xC0) == 0x80) s++;
    tn -= s;
    if (*len + tn + 4 > *cap) {
        size_t nc = *len + tn + 4;
        unsigned char *nb = (unsigned char *)realloc(buf, nc);
        if (!nb) { free(buf); return NULL; }
        buf = nb;
        *cap = nc;
    }
    if (tn) memcpy(buf + *len, tail + s, tn);
    *len += tn;
    buf[(*len)++] = (unsigned char)('0' + (tn / 1000) % 10);
    buf[(*len)++] = (unsigned char)('0' + (tn / 100) % 10);
    buf[(*len)++] = (unsigned char)('0' + (tn / 10) % 10);
    buf[(*len)++] = (unsigned char)('0' + tn % 10);
    return buf;
}

static size_t pion_cli_err_tail_append_timeout(unsigned char *tail, size_t tn, long long timeout_ms) {
    char msg[64];
    int n = snprintf(msg, sizeof(msg), "timed out after %lldms\n", timeout_ms);
    if (n <= 0) return tn;
    size_t mn = (size_t)n;
    if (mn >= sizeof(msg)) mn = sizeof(msg) - 1;
    if (mn >= PION_CLI_ERR_TAIL) {
        memcpy(tail, msg + (mn - PION_CLI_ERR_TAIL), PION_CLI_ERR_TAIL);
        return PION_CLI_ERR_TAIL;
    }
    if (tn + mn > PION_CLI_ERR_TAIL) {
        size_t keep = PION_CLI_ERR_TAIL - mn;
        memmove(tail, tail + (tn - keep), keep);
        tn = keep;
    }
    memcpy(tail + tn, msg, mn);
    return tn + mn;
}
