// Cross-platform C11 bridge to the operating system's secret store (see pion_keyring.h).
//
// Layout of this file:
//   1. portable helpers: secure zeroing, argument validation, SHA-256 entry names, records
//   2. POSIX file backend (Linux, Android, macOS, iOS, BSD)
//   3. Windows: DPAPI file backend and Credential Manager
//   4. Apple: Security.framework keychain
//   5. Android: Android Keystore over JNI, ciphertext in the POSIX file backend
//   6. public entry points (dispatch)
//
// Nothing here keeps a handle: every call opens what it needs and releases it before
// returning, so there is no handle table to forge or drain.

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if defined(__APPLE__) && !defined(__STDC_WANT_LIB_EXT1__)
#define __STDC_WANT_LIB_EXT1__ 1 // memset_s
#endif

#include "pion_keyring.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincred.h>
#include <wincrypt.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__) && !defined(__ANDROID__)
#include <sys/syscall.h>
#endif
#endif

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <TargetConditionals.h>
#endif

#if defined(__ANDROID__)
#include <jni.h>
#endif

// Record payloads carry a little more than the secret on Windows (DPAPI) and Android (key
// alias, IV, GCM tag).
#define PKR_MAX_PAYLOAD (PION_KEYRING_MAX_SECRET + 4096)
#define PKR_HEADER 16
#define PKR_MAX_RECORD (PKR_HEADER + 2 * PION_KEYRING_MAX_NAME + PKR_MAX_PAYLOAD)
#define PKR_READ_RETRIES 64

// =============================================================================================
// 1. Portable helpers
// =============================================================================================

#if defined(_MSC_VER) && !defined(__clang__)
static __declspec(thread) int64_t g_last_os;
#else
static _Thread_local int64_t g_last_os;
#endif

static int32_t io_error(int64_t os) {
    g_last_os = os;
    return PION_KEYRING_E_IO;
}

int64_t pion_keyring_last_os_error(void) { return g_last_os; }

void pion_keyring_secure_zero(void *p, int64_t len) {
    if (p == NULL || len <= 0) {
        return;
    }
#if defined(_WIN32)
    SecureZeroMemory(p, (SIZE_T)len);
#elif defined(__APPLE__)
    (void)memset_s(p, (rsize_t)len, 0, (rsize_t)len);
#elif defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 25))
    explicit_bzero(p, (size_t)len);
#elif defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__DragonFly__)
    explicit_bzero(p, (size_t)len);
#else
    volatile unsigned char *v = (volatile unsigned char *)p;
    for (int64_t i = 0; i < len; i++) {
        v[i] = 0;
    }
#if defined(__GNUC__) || defined(__clang__)
    __asm__ __volatile__("" : : "r"(p) : "memory");
#endif
#endif
}

static void wipe_free(void *p, size_t len) {
    if (p != NULL) {
        pion_keyring_secure_zero(p, (int64_t)len);
        free(p);
    }
}

void pion_keyring_free(void *p, int64_t len) { wipe_free(p, len > 0 ? (size_t)len : 0); }

// Strict UTF-8 (no overlongs, surrogates or code points past U+10FFFF), no NUL.
static int utf8_ok(const unsigned char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        unsigned c = s[i];
        if (c == 0) {
            return 0;
        }
        if (c < 0x80) {
            i++;
            continue;
        }
        size_t need;
        unsigned cp;
        if (c >= 0xC2 && c <= 0xDF) {
            need = 1;
            cp = c & 0x1F;
        } else if (c >= 0xE0 && c <= 0xEF) {
            need = 2;
            cp = c & 0x0F;
        } else if (c >= 0xF0 && c <= 0xF4) {
            need = 3;
            cp = c & 0x07;
        } else {
            return 0;
        }
        if (n - i - 1 < need) {
            return 0;
        }
        for (size_t k = 1; k <= need; k++) {
            unsigned d = s[i + k];
            if ((d & 0xC0) != 0x80) {
                return 0;
            }
            cp = (cp << 6) | (d & 0x3F);
        }
        if ((need == 2 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) || (need == 3 && (cp < 0x10000 || cp > 0x10FFFF))) {
            return 0;
        }
        i += need + 1;
    }
    return 1;
}

static int name_ok(const char *p, int64_t len) {
    return p != NULL && len >= 1 && len <= PION_KEYRING_MAX_NAME && utf8_ok((const unsigned char *)p, (size_t)len);
}

static int prompt_ok(const char *p, int64_t len) {
    if (len == 0) {
        return 1;
    }
    return p != NULL && len > 0 && len <= PION_KEYRING_MAX_PROMPT && utf8_ok((const unsigned char *)p, (size_t)len);
}

// A path: 1..=4096 bytes, no NUL before `len`.
static int path_ok(const char *p, int64_t len) {
    return p != NULL && len >= 1 && len <= 4096 && memchr(p, 0, (size_t)len) == NULL;
}

static int policy_known(int32_t policy) {
    return policy >= PION_KEYRING_POLICY_DEFAULT && policy <= PION_KEYRING_POLICY_USER_PRESENCE;
}

// ---- SHA-256 (FIPS 180-4) ----------------------------------------------------------------------

typedef struct {
    uint32_t h[8];
    uint64_t bytes;
    uint8_t buf[64];
    size_t fill;
} sha256_t;

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

static uint32_t ror32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(sha256_t *s, const uint8_t *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) | ((uint32_t)p[4 * i + 2] << 8) | p[4 * i + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        uint32_t t2 = (ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    s->h[0] += a;
    s->h[1] += b;
    s->h[2] += c;
    s->h[3] += d;
    s->h[4] += e;
    s->h[5] += f;
    s->h[6] += g;
    s->h[7] += h;
}

static void sha256_init(sha256_t *s) {
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, iv, sizeof(iv));
    s->bytes = 0;
    s->fill = 0;
}

static void sha256_update(sha256_t *s, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    s->bytes += n;
    while (n > 0) {
        size_t take = 64 - s->fill < n ? 64 - s->fill : n;
        memcpy(s->buf + s->fill, p, take);
        s->fill += take;
        p += take;
        n -= take;
        if (s->fill == 64) {
            sha256_block(s, s->buf);
            s->fill = 0;
        }
    }
}

static void sha256_final(sha256_t *s, uint8_t out[32]) {
    uint64_t bits = s->bytes * 8;
    uint8_t pad = 0x80;
    sha256_update(s, &pad, 1);
    pad = 0;
    while (s->fill != 56) {
        sha256_update(s, &pad, 1);
    }
    uint8_t len[8];
    for (int i = 0; i < 8; i++) {
        len[i] = (uint8_t)(bits >> (56 - 8 * i));
    }
    sha256_update(s, len, 8);
    for (int i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(s->h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(s->h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(s->h[i] >> 8);
        out[4 * i + 3] = (uint8_t)s->h[i];
    }
}

static void be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void hex_encode(const uint8_t *in, size_t n, char *out) {
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = hx[in[i] >> 4];
        out[2 * i + 1] = hx[in[i] & 15];
    }
    out[2 * n] = 0;
}

// SHA-256("pion-keyring-v1\0" || be32(len(service)) || service || be32(len(account)) || account).
static void entry_digest(const char *svc, size_t sl, const char *acct, size_t al, uint8_t out[32]) {
    sha256_t s;
    uint8_t l[4];
    sha256_init(&s);
    sha256_update(&s, "pion-keyring-v1", 16); // includes the terminating NUL
    be32(l, (uint32_t)sl);
    sha256_update(&s, l, 4);
    sha256_update(&s, svc, sl);
    be32(l, (uint32_t)al);
    sha256_update(&s, l, 4);
    sha256_update(&s, acct, al);
    sha256_final(&s, out);
}

static void entry_hex(const char *svc, size_t sl, const char *acct, size_t al, char out[65]) {
    uint8_t d[32];
    entry_digest(svc, sl, acct, al, d);
    hex_encode(d, 32, out);
}

int32_t pion_keyring_entry_name(const char *service, int64_t service_len, const char *account, int64_t account_len,
                                char out[65]) {
    if (out == NULL || !name_ok(service, service_len) || !name_ok(account, account_len)) {
        return PION_KEYRING_E_INVALID_ARG;
    }
    entry_hex(service, (size_t)service_len, account, (size_t)account_len, out);
    return 0;
}

// ---- records ------------------------------------------------------------------------------------
//   0 "PKR1"   4 u32le len(service)   8 u32le len(account)   12 u32le len(payload)
//   16 service, account, payload

static void le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint8_t *record_build(const char *svc, size_t sl, const char *acct, size_t al, const uint8_t *payload, size_t pl,
                             size_t *out_len) {
    size_t n = PKR_HEADER + sl + al + pl;
    uint8_t *r = (uint8_t *)malloc(n);
    if (r == NULL) {
        return NULL;
    }
    memcpy(r, "PKR1", 4);
    le32(r + 4, (uint32_t)sl);
    le32(r + 8, (uint32_t)al);
    le32(r + 12, (uint32_t)pl);
    memcpy(r + PKR_HEADER, svc, sl);
    memcpy(r + PKR_HEADER + sl, acct, al);
    if (pl > 0) {
        memcpy(r + PKR_HEADER + sl + al, payload, pl);
    }
    *out_len = n;
    return r;
}

// Checks `rec` belongs to (`svc`, `acct`) and returns the payload offset and length.
static int record_parse(const uint8_t *rec, size_t n, const char *svc, size_t sl, const char *acct, size_t al,
                        size_t *off, size_t *pl) {
    if (n < PKR_HEADER || memcmp(rec, "PKR1", 4) != 0) {
        return 0;
    }
    uint32_t rs = rd_le32(rec + 4), ra = rd_le32(rec + 8), rp = rd_le32(rec + 12);
    if (rs != sl || ra != al || rp > PKR_MAX_PAYLOAD || (uint64_t)PKR_HEADER + rs + ra + rp != (uint64_t)n) {
        return 0;
    }
    if (memcmp(rec + PKR_HEADER, svc, sl) != 0 || memcmp(rec + PKR_HEADER + sl, acct, al) != 0) {
        return 0;
    }
    *off = PKR_HEADER + sl + al;
    *pl = rp;
    return 1;
}

#if defined(_WIN32) || defined(__APPLE__)
// Copies `n` bytes into a fresh malloc'd buffer (at least 1 byte, so it is never NULL on success).
static uint8_t *dup_secret(const uint8_t *p, size_t n) {
    uint8_t *o = (uint8_t *)malloc(n > 0 ? n : 1);
    if (o != NULL && n > 0) {
        memcpy(o, p, n);
    }
    return o;
}
#endif

static void set64(int64_t *p, int64_t v) {
    if (p != NULL) {
        *p = v;
    }
}

static void set32(int32_t *p, int32_t v) {
    if (p != NULL) {
        *p = v;
    }
}

// =============================================================================================
// 2. POSIX file backend
// =============================================================================================

#if !defined(_WIN32)

static int32_t map_errno(int e) {
    switch (e) {
    case ENOENT:
        return PION_KEYRING_E_NOT_FOUND;
    case EACCES:
    case EPERM:
    case EROFS:
    case ELOOP:
    case ENOTDIR:
    case EISDIR:
    case ENXIO:
        return PION_KEYRING_E_ACCESS_DENIED;
    case ENOSPC:
#ifdef EDQUOT
    case EDQUOT:
#endif
        return PION_KEYRING_E_QUOTA_EXCEEDED;
    case ENOMEM:
        return PION_KEYRING_E_NOMEM;
    default:
        return io_error(e);
    }
}

static int retry_openat(int dfd, const char *p, int flags, mode_t mode) {
    int fd;
    do {
        fd = openat(dfd, p, flags, mode);
    } while (fd < 0 && errno == EINTR);
    return fd;
}

static int retry_fsync(int fd) {
    int rc;
    do {
        rc = fsync(fd);
    } while (rc != 0 && errno == EINTR);
    return rc;
}

static int dir_sync_ignorable(int e) {
    return e == EINVAL || e == EROFS || e == EBADF || e == ENOTSUP || e == EOPNOTSUPP || e == ENOSYS || e == EPERM ||
           e == EACCES;
}

static int write_all(int fd, const uint8_t *p, size_t n) {
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static int pread_all(int fd, uint8_t *p, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, p + got, n - got, (off_t)got);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (r == 0) {
            errno = EIO; // shrank under us
            return -1;
        }
        got += (size_t)r;
    }
    return 0;
}

// Overwrites the whole file behind `fd` with zeros and flushes it (best effort).
static void wipe_fd(int fd) {
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_nlink != 0) {
        return; // only a record no name points at any more
    }
    static const uint8_t zeros[4096];
    off_t size = st.st_size, off = 0;
    while (off < size) {
        size_t n = (size_t)(size - off) < sizeof(zeros) ? (size_t)(size - off) : sizeof(zeros);
        ssize_t w = pwrite(fd, zeros, n, off);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        off += w;
    }
    (void)retry_fsync(fd);
}

static void rand_bytes(uint8_t *buf, size_t n) {
#if defined(__APPLE__) || defined(__ANDROID__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || \
    defined(__DragonFly__)
    arc4random_buf(buf, n);
#else
    size_t got = 0;
#if defined(__linux__) && defined(SYS_getrandom)
    while (got < n) {
        long r = syscall(SYS_getrandom, buf + got, n - got, 0);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        got += (size_t)r;
    }
#endif
    if (got < n) { // fallback: unique enough for O_EXCL temporary names
        static unsigned long counter;
        unsigned long c = __atomic_fetch_add(&counter, 1, __ATOMIC_RELAXED);
        uint64_t v = ((uint64_t)getpid() << 32) ^ (uint64_t)time(NULL) ^ ((uint64_t)c * 0x9E3779B97F4A7C15ull) ^
                     (uint64_t)(uintptr_t)buf;
        for (size_t i = got; i < n; i++) {
            buf[i] = (uint8_t)(v >> ((i % 8) * 8));
            v = v * 6364136223846793005ull + 1442695040888963407ull;
        }
    }
#endif
}

static void rand_hex16(char out[17]) {
    uint8_t r[8];
    rand_bytes(r, sizeof(r));
    hex_encode(r, 8, out);
}

// Opens the root directory no-follow and checks it is ours and private (0700 at most). With
// `create`, a missing root is made 0700 (its parent must exist).
static int32_t open_root(const char *root, size_t len, int create, int *out_fd) {
    *out_fd = -1;
    char small[512];
    char *path = len + 1 <= sizeof(small) ? small : (char *)malloc(len + 1);
    if (path == NULL) {
        return PION_KEYRING_E_NOMEM;
    }
    memcpy(path, root, len);
    while (len > 1 && path[len - 1] == '/') {
        len--; // `open("link/", O_NOFOLLOW)` would resolve the link
    }
    path[len] = 0;
    int32_t rc = 0;
    int fd = -1;
    for (int attempt = 0; attempt < 2; attempt++) {
        do {
            fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        } while (fd < 0 && errno == EINTR);
        if (fd >= 0 || errno != ENOENT || !create || attempt == 1) {
            break;
        }
        if (mkdir(path, 0700) != 0 && errno != EEXIST) {
            break;
        }
    }
    if (fd < 0) {
        rc = map_errno(errno);
    } else {
        struct stat st;
        if (fstat(fd, &st) != 0) {
            rc = map_errno(errno);
        } else if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077) != 0) {
            rc = PION_KEYRING_E_ACCESS_DENIED;
        }
        if (rc != 0) {
            close(fd);
            fd = -1;
        }
    }
    if (path != small) {
        free(path);
    }
    *out_fd = fd;
    return rc;
}

typedef struct {
    int dfd;
    int locked; // 1: exclusive writer lock, 2: shared (a reader waiting out a writer)
    char name[65];
} fent_t;

static int32_t fent_open(fent_t *f, const char *root, size_t root_len, const char *svc, size_t sl, const char *acct,
                         size_t al, int create) {
    entry_hex(svc, sl, acct, al, f->name);
    f->locked = 0;
    return open_root(root, root_len, create, &f->dfd);
}

static void fent_close(fent_t *f) {
    if (f->dfd >= 0) {
        close(f->dfd); // also releases the writer lock
        f->dfd = -1;
    }
}

// Exclusive writer lock on the root directory (cross-thread and cross-process).
static int32_t fent_lock(fent_t *f) {
    int rc;
    do {
        rc = flock(f->dfd, LOCK_EX);
    } while (rc != 0 && errno == EINTR);
    if (rc != 0 && errno != ENOLCK && errno != ENOTSUP && errno != EOPNOTSUPP) {
        return map_errno(errno);
    }
    f->locked = 1;
    return 0;
}

// A lock-free reader that caught a writer mid-replace (an unlinked record, which a name lookup
// can keep returning until the writer's rename completes) waits the writer out: a shared lock
// on the root is granted only once no writer holds it. Kept until fent_close.
static void fent_wait_writer(fent_t *f) {
    if (f->locked != 0) {
        return;
    }
    int rc;
    do {
        rc = flock(f->dfd, LOCK_SH);
    } while (rc != 0 && errno == EINTR);
    f->locked = 2;
}

// A private regular file of ours with exactly one name: a hard link elsewhere would let a
// planted name alias (and a delete zero) a file outside the root, and would hide an unlink
// from the reader's `st_nlink` re-check.
static int entry_stat_ok(const struct stat *st) {
    return S_ISREG(st->st_mode) && st->st_uid == geteuid() && (st->st_mode & 077) == 0 && st->st_nlink == 1;
}

// Reads the record's payload into a malloc'd buffer (zero it before freeing).
static int32_t fent_read(fent_t *f, const char *svc, size_t sl, const char *acct, size_t al, uint8_t **out,
                         size_t *out_len) {
    *out = NULL;
    *out_len = 0;
    for (int attempt = 0; attempt < PKR_READ_RETRIES; attempt++) {
        int fd = retry_openat(f->dfd, f->name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
        if (fd < 0) {
            return map_errno(errno);
        }
        struct stat st;
        if (fstat(fd, &st) != 0) {
            int32_t rc = map_errno(errno);
            close(fd);
            return rc;
        }
        if (S_ISREG(st.st_mode) && st.st_nlink == 0) {
            close(fd); // unlinked between our open and fstat: a writer replaced or deleted it
            fent_wait_writer(f);
            continue;
        }
        if (!entry_stat_ok(&st)) {
            close(fd);
            return PION_KEYRING_E_ACCESS_DENIED;
        }
        if (st.st_size < PKR_HEADER || st.st_size > PKR_MAX_RECORD) {
            close(fd);
            return PION_KEYRING_E_INTERNAL;
        }
        size_t n = (size_t)st.st_size;
        uint8_t *rec = (uint8_t *)malloc(n);
        if (rec == NULL) {
            close(fd);
            return PION_KEYRING_E_NOMEM;
        }
        if (pread_all(fd, rec, n) != 0) {
            int32_t rc = map_errno(errno);
            close(fd);
            wipe_free(rec, n);
            return rc;
        }
        // Unlinked while we read: a writer replaced or deleted it and may be zeroing it.
        int stale = fstat(fd, &st) != 0 || st.st_nlink == 0;
        close(fd);
        if (stale) {
            wipe_free(rec, n);
            fent_wait_writer(f);
            continue;
        }
        size_t off, pl;
        if (!record_parse(rec, n, svc, sl, acct, al, &off, &pl)) {
            wipe_free(rec, n);
            return PION_KEYRING_E_INTERNAL;
        }
        if (pl > 0) {
            memmove(rec, rec + off, pl);
        }
        pion_keyring_secure_zero(rec + pl, (int64_t)(n - pl));
        *out = rec;
        *out_len = pl;
        return 0;
    }
    return PION_KEYRING_E_INTERNAL;
}

// Publishes a record atomically (call with the writer lock held).
static int32_t fent_write(fent_t *f, const char *svc, size_t sl, const char *acct, size_t al, const uint8_t *payload,
                          size_t pl) {
    size_t rn = 0;
    uint8_t *rec = record_build(svc, sl, acct, al, payload, pl, &rn);
    if (rec == NULL) {
        return PION_KEYRING_E_NOMEM;
    }
    char tmp[32];
    int fd = -1;
    for (int i = 0; i < 16 && fd < 0; i++) {
        char hx[17];
        rand_hex16(hx);
        snprintf(tmp, sizeof(tmp), ".tmp-%s", hx);
        fd = retry_openat(f->dfd, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0 && errno != EEXIST) {
            break;
        }
    }
    if (fd < 0) {
        int32_t rc = map_errno(errno);
        wipe_free(rec, rn);
        return rc;
    }
    int32_t rc = 0;
    if (fchmod(fd, 0600) != 0 || write_all(fd, rec, rn) != 0 || retry_fsync(fd) != 0) {
        rc = map_errno(errno);
    }
    wipe_free(rec, rn);
    if (close(fd) != 0 && rc == 0 && errno != EINTR) {
        rc = map_errno(errno);
    }
    if (rc != 0) {
        (void)unlinkat(f->dfd, tmp, 0);
        return rc;
    }
    // The record being replaced, zeroed once it is unlinked.
    int old = retry_openat(f->dfd, f->name, O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
    if (old >= 0) {
        struct stat st;
        if (fstat(old, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1) {
            close(old); // never zero a file that has another name
            old = -1;
        }
    }
    if (renameat(f->dfd, tmp, f->dfd, f->name) != 0) {
        rc = map_errno(errno);
        (void)unlinkat(f->dfd, tmp, 0);
        if (old >= 0) {
            close(old);
        }
        return rc;
    }
    if (retry_fsync(f->dfd) != 0 && !dir_sync_ignorable(errno)) {
        rc = map_errno(errno);
    }
    if (old >= 0) {
        wipe_fd(old);
        close(old);
    }
    return rc;
}

// 1 removed, 0 absent (call with the writer lock held).
static int32_t fent_remove(fent_t *f) {
    int fd = retry_openat(f->dfd, f->name, O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
    if (fd < 0) {
        return errno == ENOENT ? 0 : map_errno(errno);
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1) {
        close(fd);
        return PION_KEYRING_E_ACCESS_DENIED;
    }
    if (unlinkat(f->dfd, f->name, 0) != 0) {
        int32_t rc = errno == ENOENT ? 0 : map_errno(errno);
        close(fd);
        return rc;
    }
    int32_t rc = 1;
    if (retry_fsync(f->dfd) != 0 && !dir_sync_ignorable(errno)) {
        rc = map_errno(errno);
    }
    wipe_fd(fd);
    close(fd);
    return rc;
}

static int32_t fent_exists(fent_t *f) {
    struct stat st;
    for (int attempt = 0; attempt < PKR_READ_RETRIES; attempt++) {
        if (fstatat(f->dfd, f->name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            return errno == ENOENT ? 0 : map_errno(errno);
        }
        // The lookup can land on a record a concurrent writer just unlinked: wait the writer
        // out, then look again.
        if (!(S_ISREG(st.st_mode) && st.st_nlink == 0)) {
            return entry_stat_ok(&st) ? 1 : PION_KEYRING_E_ACCESS_DENIED;
        }
        fent_wait_writer(f);
    }
    return PION_KEYRING_E_INTERNAL;
}

// ---- plain file backend (payload == secret) ---------------------------------------------------

static int32_t file_set(const char *root, size_t rl, const char *svc, size_t sl, const char *acct, size_t al,
                        const uint8_t *sec, size_t n) {
    fent_t f;
    int32_t rc = fent_open(&f, root, rl, svc, sl, acct, al, 1);
    if (rc == 0) {
        rc = fent_lock(&f);
    }
    if (rc == 0) {
        rc = fent_write(&f, svc, sl, acct, al, sec, n);
    }
    fent_close(&f);
    return rc;
}

static int32_t file_get(const char *root, size_t rl, const char *svc, size_t sl, const char *acct, size_t al,
                        uint8_t **out, size_t *out_len) {
    fent_t f;
    int32_t rc = fent_open(&f, root, rl, svc, sl, acct, al, 0);
    if (rc == 0) {
        rc = fent_read(&f, svc, sl, acct, al, out, out_len);
    }
    fent_close(&f);
    if (rc == 0 && *out_len == 0) { // never hand back NULL for an empty secret
        free(*out);
        *out = (uint8_t *)malloc(1);
        if (*out == NULL) {
            rc = PION_KEYRING_E_NOMEM;
        }
    }
    return rc;
}

static int32_t file_delete(const char *root, size_t rl, const char *svc, size_t sl, const char *acct, size_t al) {
    fent_t f;
    int32_t rc = fent_open(&f, root, rl, svc, sl, acct, al, 0);
    if (rc == PION_KEYRING_E_NOT_FOUND) {
        return 0;
    }
    if (rc == 0) {
        rc = fent_lock(&f);
    }
    if (rc == 0) {
        rc = fent_remove(&f);
    }
    fent_close(&f);
    return rc;
}

static int32_t file_exists(const char *root, size_t rl, const char *svc, size_t sl, const char *acct, size_t al) {
    fent_t f;
    int32_t rc = fent_open(&f, root, rl, svc, sl, acct, al, 0);
    if (rc == PION_KEYRING_E_NOT_FOUND) {
        return 0;
    }
    if (rc == 0) {
        rc = fent_exists(&f);
    }
    fent_close(&f);
    return rc;
}

#if !defined(__APPLE__) && !defined(__ANDROID__)
// Default root of the system backend on Linux / other POSIX: $XDG_DATA_HOME/pion-keyring
// (absolute XDG_DATA_HOME only) or $HOME/.local/share/pion-keyring. Missing parents are
// created 0700; the leaf itself by open_root.
static char *default_root(int create, int32_t *st) {
    const char *xdg = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    char *p = NULL;
    size_t n;
    if (xdg != NULL && xdg[0] == '/') {
        n = strlen(xdg) + sizeof("/pion-keyring");
        p = (char *)malloc(n);
        if (p != NULL) {
            snprintf(p, n, "%s/pion-keyring", xdg);
        }
    } else if (home != NULL && home[0] == '/') {
        n = strlen(home) + sizeof("/.local/share/pion-keyring");
        p = (char *)malloc(n);
        if (p != NULL) {
            snprintf(p, n, "%s/.local/share/pion-keyring", home);
        }
    } else {
        *st = PION_KEYRING_E_BACKEND_UNAVAILABLE; // neither variable usable
        return NULL;
    }
    if (p == NULL) {
        *st = PION_KEYRING_E_NOMEM;
        return NULL;
    }
    if (create) {
        // Every missing ancestor is made 0700 (existing ones are left as they are).
        for (char *c = p + 1; *c != 0; c++) {
            if (*c == '/') {
                *c = 0;
                (void)mkdir(p, 0700);
                *c = '/';
            }
        }
    }
    return p;
}
#endif

#endif // !_WIN32

// =============================================================================================
// 3. Windows: DPAPI file backend and Credential Manager
// =============================================================================================

#if defined(_WIN32)

static int32_t map_win(DWORD e) {
    switch (e) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_NOT_FOUND:
        return PION_KEYRING_E_NOT_FOUND;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
    case ERROR_WRITE_PROTECT:
    case ERROR_CANT_RESOLVE_FILENAME:
    case ERROR_DIRECTORY:
        return PION_KEYRING_E_ACCESS_DENIED;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
        return PION_KEYRING_E_QUOTA_EXCEEDED;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
        return PION_KEYRING_E_NOMEM;
    case ERROR_NO_SUCH_LOGON_SESSION:
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
    case ERROR_INVALID_PARAMETER:
    case ERROR_BAD_USERNAME:
    case ERROR_INVALID_NAME:
        return PION_KEYRING_E_INVALID_ARG;
    default:
        return io_error((int64_t)e);
    }
}

static int32_t last_win(void) { return map_win(GetLastError()); }

// Strict UTF-8 -> NUL-terminated UTF-16 (malloc'd).
static wchar_t *widen(const char *s, size_t n) {
    if (n == 0) {
        wchar_t *w = (wchar_t *)malloc(sizeof(wchar_t));
        if (w != NULL) {
            w[0] = 0;
        }
        return w;
    }
    int wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, (int)n, NULL, 0);
    if (wn <= 0) {
        return NULL;
    }
    wchar_t *w = (wchar_t *)malloc(((size_t)wn + 1) * sizeof(wchar_t));
    if (w == NULL) {
        return NULL;
    }
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, (int)n, w, wn);
    w[wn] = 0;
    return w;
}

static wchar_t *wjoin(const wchar_t *dir, const char *leaf) {
    size_t dl = wcslen(dir), ll = strlen(leaf);
    wchar_t *w = (wchar_t *)malloc((dl + 1 + ll + 1) * sizeof(wchar_t));
    if (w == NULL) {
        return NULL;
    }
    memcpy(w, dir, dl * sizeof(wchar_t));
    w[dl] = L'\\';
    for (size_t i = 0; i < ll; i++) {
        w[dl + 1 + i] = (wchar_t)(unsigned char)leaf[i]; // ASCII names only
    }
    w[dl + 1 + ll] = 0;
    return w;
}

static int handle_is_plain_file(HANDLE h, uint64_t *size) {
    BY_HANDLE_FILE_INFORMATION bi;
    if (!GetFileInformationByHandle(h, &bi)) {
        return 0;
    }
    if ((bi.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0 ||
        bi.nNumberOfLinks != 1) {
        return 0; // a reparse point, directory or hard-linked file is never an entry
    }
    if (size != NULL) {
        *size = ((uint64_t)bi.nFileSizeHigh << 32) | bi.nFileSizeLow;
    }
    return 1;
}

typedef struct {
    wchar_t *dir;    // root, no trailing separator
    HANDLE dir_h;    // held (no FILE_SHARE_DELETE) so the root cannot be swapped under us
    HANDLE lock_h;   // root\.lock, exclusively locked by writers
    char name[65];
    wchar_t *path;   // root\<name>
} went_t;

static void went_close(went_t *f) {
    if (f->lock_h != INVALID_HANDLE_VALUE) {
        CloseHandle(f->lock_h);
    }
    if (f->dir_h != INVALID_HANDLE_VALUE) {
        CloseHandle(f->dir_h);
    }
    free(f->dir);
    free(f->path);
    f->dir = NULL;
    f->path = NULL;
    f->dir_h = f->lock_h = INVALID_HANDLE_VALUE;
}

static int32_t went_open(went_t *f, const char *root, size_t rl, const char *svc, size_t sl, const char *acct, size_t al,
                         int create) {
    f->dir = NULL;
    f->path = NULL;
    f->dir_h = f->lock_h = INVALID_HANDLE_VALUE;
    entry_hex(svc, sl, acct, al, f->name);
    while (rl > 1 && (root[rl - 1] == '/' || root[rl - 1] == '\\') &&
           !(rl == 3 && root[1] == ':')) { // keep `C:\` (bare `C:` is the drive's current directory)
        rl--;
    }
    f->dir = widen(root, rl);
    if (f->dir == NULL) {
        return PION_KEYRING_E_INVALID_ARG;
    }
    for (int attempt = 0; attempt < 2; attempt++) {
        f->dir_h = CreateFileW(f->dir, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        if (f->dir_h != INVALID_HANDLE_VALUE) {
            break;
        }
        DWORD e = GetLastError();
        if (!create || attempt == 1 || (e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND)) {
            int32_t rc = map_win(e);
            went_close(f);
            return rc;
        }
        if (!CreateDirectoryW(f->dir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
            int32_t rc = last_win();
            went_close(f);
            return rc;
        }
    }
    BY_HANDLE_FILE_INFORMATION bi;
    if (!GetFileInformationByHandle(f->dir_h, &bi) || (bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
        (bi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        went_close(f);
        return PION_KEYRING_E_ACCESS_DENIED;
    }
    f->path = wjoin(f->dir, f->name);
    if (f->path == NULL) {
        went_close(f);
        return PION_KEYRING_E_NOMEM;
    }
    return 0;
}

static int32_t went_lock(went_t *f) {
    wchar_t *lp = wjoin(f->dir, ".lock");
    if (lp == NULL) {
        return PION_KEYRING_E_NOMEM;
    }
    f->lock_h = CreateFileW(lp, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
                            FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    free(lp);
    if (f->lock_h == INVALID_HANDLE_VALUE) {
        return last_win();
    }
    if (!handle_is_plain_file(f->lock_h, NULL)) {
        return PION_KEYRING_E_ACCESS_DENIED;
    }
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    if (!LockFileEx(f->lock_h, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &ov)) {
        return last_win();
    }
    return 0;
}

// Opens the entry, retrying while another process holds it without sharing.
static HANDLE went_open_entry(went_t *f, DWORD access, DWORD share, DWORD *err) {
    for (int i = 0; i < 2000; i++) {
        HANDLE h = CreateFileW(f->path, access, share, NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            return h;
        }
        *err = GetLastError();
        if (*err != ERROR_SHARING_VIOLATION) {
            return INVALID_HANDLE_VALUE;
        }
        Sleep(1);
    }
    return INVALID_HANDLE_VALUE;
}

static void wipe_handle(HANDLE h, uint64_t size) {
    static const uint8_t zeros[4096];
    LARGE_INTEGER zero;
    zero.QuadPart = 0;
    if (!SetFilePointerEx(h, zero, NULL, FILE_BEGIN)) {
        return;
    }
    while (size > 0) {
        DWORD n = size < sizeof(zeros) ? (DWORD)size : (DWORD)sizeof(zeros), w = 0;
        if (!WriteFile(h, zeros, n, &w, NULL) || w == 0) {
            return;
        }
        size -= w;
    }
    FlushFileBuffers(h);
}

static int32_t dpapi(int seal, const uint8_t *in, size_t n, const char *name, uint8_t **out, size_t *out_len) {
    DATA_BLOB src, ent, dst;
    src.pbData = (BYTE *)in;
    src.cbData = (DWORD)n;
    ent.pbData = (BYTE *)name;
    ent.cbData = 64;
    memset(&dst, 0, sizeof(dst));
    BOOL ok = seal ? CryptProtectData(&src, NULL, &ent, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &dst)
                   : CryptUnprotectData(&src, NULL, &ent, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &dst);
    if (!ok) {
        return seal ? last_win() : PION_KEYRING_E_INTERNAL;
    }
    *out = dup_secret(dst.pbData, dst.cbData);
    *out_len = dst.cbData;
    SecureZeroMemory(dst.pbData, dst.cbData);
    LocalFree(dst.pbData);
    return *out == NULL ? PION_KEYRING_E_NOMEM : 0;
}

static int32_t wfile_set(const char *root, size_t rl, const char *svc, size_t sl, const char *acct, size_t al,
                         const uint8_t *sec, size_t n) {
    went_t f;
    int32_t rc = went_open(&f, root, rl, svc, sl, acct, al, 1);
    if (rc == 0) {
        rc = went_lock(&f);
    }
    uint8_t *blob = NULL, *rec = NULL;
    size_t bl = 0, rn = 0;
    wchar_t *tmp = NULL;
    if (rc == 0) {
        rc = dpapi(1, sec, n, f.name, &blob, &bl);
    }
    if (rc == 0) {
        rec = record_build(svc, sl, acct, al, blob, bl, &rn);
        if (rec == NULL) {
            rc = PION_KEYRING_E_NOMEM;
        }
    }
    HANDLE h = INVALID_HANDLE_VALUE;
    if (rc == 0) {
        LARGE_INTEGER ctr;
        QueryPerformanceCounter(&ctr);
        for (int i = 0; i < 16 && h == INVALID_HANDLE_VALUE; i++) {
            char leaf[48];
            snprintf(leaf, sizeof(leaf), ".tmp-%08lx%08lx%02x", (unsigned long)GetCurrentThreadId(),
                     (unsigned long)ctr.LowPart, (unsigned)i);
            free(tmp);
            tmp = wjoin(f.dir, leaf);
            if (tmp == NULL) {
                rc = PION_KEYRING_E_NOMEM;
                break;
            }
            h = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
            if (h == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_EXISTS) {
                rc = last_win();
                break;
            }
        }
        if (rc == 0 && h == INVALID_HANDLE_VALUE) {
            rc = PION_KEYRING_E_ACCESS_DENIED;
        }
    }
    if (rc == 0) {
        DWORD w = 0;
        if (!WriteFile(h, rec, (DWORD)rn, &w, NULL) || w != rn || !FlushFileBuffers(h)) {
            rc = last_win();
        }
        CloseHandle(h);
        if (rc == 0) {
            // Atomic replace only: the record being replaced is DPAPI-sealed, and zeroing it in
            // place first would leave neither record readable after a crash in between.
            BOOL moved = FALSE;
            for (int i = 0; i < 2000 && !moved; i++) {
                moved = MoveFileExW(tmp, f.path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
                if (!moved) {
                    DWORD me = GetLastError();
                    if (me != ERROR_SHARING_VIOLATION && me != ERROR_ACCESS_DENIED) {
                        break;
                    }
                    Sleep(1);
                }
            }
            if (!moved) {
                rc = last_win();
            }
        }
        if (rc != 0) {
            DeleteFileW(tmp);
        }
    }
    free(tmp);
    wipe_free(blob, bl);
    wipe_free(rec, rn);
    went_close(&f);
    return rc;
}

static int32_t wfile_get(const char *root, size_t rl, const char *svc, size_t sl, const char *acct, size_t al,
                         uint8_t **out, size_t *out_len) {
    *out = NULL;
    *out_len = 0;
    went_t f;
    int32_t rc = went_open(&f, root, rl, svc, sl, acct, al, 0);
    for (int attempt = 0; rc == 0 && attempt < PKR_READ_RETRIES; attempt++) {
        DWORD e = 0;
        HANDLE h = went_open_entry(&f, GENERIC_READ, FILE_SHARE_READ, &e);
        if (h == INVALID_HANDLE_VALUE) {
            rc = map_win(e);
            break;
        }
        uint64_t sz = 0;
        if (!handle_is_plain_file(h, &sz)) {
            CloseHandle(h);
            rc = PION_KEYRING_E_ACCESS_DENIED;
            break;
        }
        if (sz < PKR_HEADER || sz > PKR_MAX_RECORD) {
            CloseHandle(h);
            rc = PION_KEYRING_E_INTERNAL;
            break;
        }
        uint8_t *rec = (uint8_t *)malloc((size_t)sz);
        if (rec == NULL) {
            CloseHandle(h);
            rc = PION_KEYRING_E_NOMEM;
            break;
        }
        DWORD got = 0;
        BOOL ok = ReadFile(h, rec, (DWORD)sz, &got, NULL) && got == sz;
        CloseHandle(h);
        size_t off = 0, pl = 0;
        if (ok && record_parse(rec, (size_t)sz, svc, sl, acct, al, &off, &pl)) {
            rc = dpapi(0, rec + off, pl, f.name, out, out_len);
            wipe_free(rec, (size_t)sz);
            if (rc == 0 || attempt + 1 == PKR_READ_RETRIES) {
                break;
            }
        } else {
            wipe_free(rec, (size_t)sz);
            rc = PION_KEYRING_E_INTERNAL;
            if (attempt + 1 == PKR_READ_RETRIES) {
                break;
            }
        }
        rc = 0; // a writer may have been zeroing the record: read it again
        Sleep(1);
    }
    went_close(&f);
    return rc;
}

static int32_t wfile_delete(const char *root, size_t rl, const char *svc, size_t sl, const char *acct, size_t al) {
    went_t f;
    int32_t rc = went_open(&f, root, rl, svc, sl, acct, al, 0);
    if (rc == PION_KEYRING_E_NOT_FOUND) {
        return 0;
    }
    if (rc == 0) {
        rc = went_lock(&f);
    }
    if (rc == 0) {
        DWORD e = 0;
        HANDLE h = went_open_entry(&f, GENERIC_WRITE | DELETE, 0, &e);
        if (h == INVALID_HANDLE_VALUE) {
            rc = (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? 0 : map_win(e);
        } else {
            uint64_t sz = 0;
            if (!handle_is_plain_file(h, &sz)) {
                rc = PION_KEYRING_E_ACCESS_DENIED;
            } else {
                // Delete-on-close first, then zero: a crash in between still removes the entry.
                FILE_DISPOSITION_INFO di;
                di.DeleteFile = TRUE;
                rc = SetFileInformationByHandle(h, FileDispositionInfo, &di, sizeof(di)) ? 1 : last_win();
                if (rc == 1) {
                    wipe_handle(h, sz);
                }
            }
            CloseHandle(h);
        }
    }
    went_close(&f);
    return rc;
}

static int32_t wfile_exists(const char *root, size_t rl, const char *svc, size_t sl, const char *acct, size_t al) {
    went_t f;
    int32_t rc = went_open(&f, root, rl, svc, sl, acct, al, 0);
    if (rc == PION_KEYRING_E_NOT_FOUND) {
        return 0;
    }
    if (rc == 0) {
        HANDLE h = CreateFileW(f.path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                               OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            DWORD e = GetLastError();
            rc = (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? 0 : map_win(e);
        } else {
            rc = handle_is_plain_file(h, NULL) ? 1 : PION_KEYRING_E_ACCESS_DENIED;
            CloseHandle(h);
        }
    }
    went_close(&f);
    return rc;
}

// ---- Credential Manager ------------------------------------------------------------------------
// Target name "<len(service)>:<service>:<account>" (length-prefixed, so unambiguous).

static wchar_t *cred_target(const char *svc, size_t sl, const char *acct, size_t al) {
    size_t n = 12 + sl + 1 + al;
    char *t = (char *)malloc(n);
    if (t == NULL) {
        return NULL;
    }
    int k = snprintf(t, n, "%u:", (unsigned)sl);
    memcpy(t + k, svc, sl);
    t[k + sl] = ':';
    memcpy(t + k + sl + 1, acct, al);
    wchar_t *w = widen(t, (size_t)k + sl + 1 + al);
    free(t);
    return w;
}

static int32_t cred_set(const char *svc, size_t sl, const char *acct, size_t al, const uint8_t *sec, size_t n) {
    if (n > CRED_MAX_CREDENTIAL_BLOB_SIZE) {
        return PION_KEYRING_E_QUOTA_EXCEEDED;
    }
    wchar_t *target = cred_target(svc, sl, acct, al);
    wchar_t *user = widen(acct, al);
    int32_t rc = 0;
    if (target == NULL || user == NULL) {
        rc = PION_KEYRING_E_NOMEM;
    } else {
        CREDENTIALW c;
        memset(&c, 0, sizeof(c));
        c.Type = CRED_TYPE_GENERIC;
        c.TargetName = target;
        c.UserName = user;
        c.CredentialBlobSize = (DWORD)n;
        c.CredentialBlob = (LPBYTE)sec;
        c.Persist = CRED_PERSIST_LOCAL_MACHINE;
        if (!CredWriteW(&c, 0)) {
            rc = last_win();
        }
    }
    free(target);
    free(user);
    return rc;
}

static int32_t cred_get_target(const wchar_t *target, uint8_t **out, size_t *out_len, int probe) {
    PCREDENTIALW c = NULL;
    int32_t rc = 0;
    if (!CredReadW(target, CRED_TYPE_GENERIC, 0, &c)) {
        rc = last_win();
    } else {
        if (!probe) {
            *out = dup_secret(c->CredentialBlob, c->CredentialBlobSize);
            *out_len = c->CredentialBlobSize;
            if (*out == NULL) {
                rc = PION_KEYRING_E_NOMEM;
            }
        }
        if (c->CredentialBlob != NULL && c->CredentialBlobSize > 0) {
            SecureZeroMemory(c->CredentialBlob, c->CredentialBlobSize);
        }
        CredFree(c);
    }
    return rc;
}

static int32_t cred_get(const char *svc, size_t sl, const char *acct, size_t al, uint8_t **out, size_t *out_len,
                        int probe) {
    wchar_t *target = cred_target(svc, sl, acct, al);
    if (target == NULL) {
        return PION_KEYRING_E_NOMEM;
    }
    int32_t rc = cred_get_target(target, out, out_len, probe);
    free(target);
    return rc;
}

static int32_t cred_delete_target(const wchar_t *target) {
    if (CredDeleteW(target, CRED_TYPE_GENERIC, 0)) {
        return 1;
    }
    DWORD e = GetLastError();
    return e == ERROR_NOT_FOUND ? 0 : map_win(e);
}

static int32_t cred_delete(const char *svc, size_t sl, const char *acct, size_t al) {
    wchar_t *target = cred_target(svc, sl, acct, al);
    if (target == NULL) {
        return PION_KEYRING_E_NOMEM;
    }
    int32_t rc = cred_delete_target(target);
    free(target);
    return rc;
}

#endif // _WIN32

// =============================================================================================
// 4. Apple: Security.framework keychain
// =============================================================================================

#define KCS_NO_DP 101

#if defined(__APPLE__)

// kSecUseOperationPrompt / kSecUseAuthenticationUI are deprecated in favour of an
// LAContext (LocalAuthentication, Objective-C); they still work and keep this file plain C.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

#if TARGET_OS_OSX
#define KC_HAS_LEGACY 1
#else
#define KC_HAS_LEGACY 0
#endif

#if KC_HAS_LEGACY
// Whether this process lacks the data-protection keychain entitlement. Entitlements are fixed
// for the life of a process, so after the first errSecMissingEntitlement every call goes
// straight to the login keychain instead of paying a failing round trip to securityd.
static int g_kc_dp_missing;

static int kc_dp_missing(void) { return __atomic_load_n(&g_kc_dp_missing, __ATOMIC_RELAXED); }

static OSStatus kc_dp_note(OSStatus st) {
    if (st == errSecMissingEntitlement) {
        __atomic_store_n(&g_kc_dp_missing, 1, __ATOMIC_RELAXED);
    }
    return st;
}
#endif

static int32_t kc_map(OSStatus st) {
    switch (st) {
    case errSecSuccess:
        return 0;
    case errSecItemNotFound:
        return PION_KEYRING_E_NOT_FOUND;
    case errSecUserCanceled:
        return PION_KEYRING_E_AUTH_CANCELED;
    case errSecAuthFailed:
        return PION_KEYRING_E_AUTH_FAILED;
    case errSecInteractionNotAllowed:
    case -61:     // errSecWrPerm
    case -25243:  // errSecNoAccessForItem
    case -25244:  // errSecInvalidOwnerEdit
        return PION_KEYRING_E_ACCESS_DENIED;
    case errSecMissingEntitlement:
    case errSecNotAvailable:
    case -25294:  // errSecNoSuchKeychain
    case -25307:  // errSecNoDefaultKeychain
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
    case errSecAllocate:
        return PION_KEYRING_E_NOMEM;
    case -34:     // errSecDiskFull
        return PION_KEYRING_E_QUOTA_EXCEEDED;
    default:
        return io_error((int64_t)st);
    }
}

static CFStringRef cf_str(const char *p, size_t n) {
    return CFStringCreateWithBytes(NULL, (const UInt8 *)p, (CFIndex)n, kCFStringEncodingUTF8, false);
}

static CFMutableDictionaryRef kc_query(CFStringRef svc, CFStringRef acct, int dp) {
    CFMutableDictionaryRef q =
        CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (q == NULL) {
        return NULL;
    }
    CFDictionarySetValue(q, kSecClass, kSecClassGenericPassword);
    CFDictionarySetValue(q, kSecAttrService, svc);
    CFDictionarySetValue(q, kSecAttrAccount, acct);
#if KC_HAS_LEGACY
    if (dp) {
        CFDictionarySetValue(q, kSecUseDataProtectionKeychain, kCFBooleanTrue);
    }
#else
    (void)dp;
#endif
    return q;
}

// Adds the protection attributes of `policy` to `d` (data-protection keychain only).
static int32_t kc_protect(CFMutableDictionaryRef d, int32_t policy) {
    if (policy == PION_KEYRING_POLICY_DEFAULT) {
        CFDictionarySetValue(d, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
        return 0;
    }
    if (policy == PION_KEYRING_POLICY_WHEN_UNLOCKED_THIS_DEVICE_ONLY) {
        CFDictionarySetValue(d, kSecAttrAccessible, kSecAttrAccessibleWhenUnlockedThisDeviceOnly);
        return 0;
    }
    SecAccessControlCreateFlags flags = policy == PION_KEYRING_POLICY_BIOMETRY_ANY           ? kSecAccessControlBiometryAny
                                        : policy == PION_KEYRING_POLICY_BIOMETRY_CURRENT_SET ? kSecAccessControlBiometryCurrentSet
                                                                                             : kSecAccessControlUserPresence;
    CFErrorRef err = NULL;
    SecAccessControlRef ac =
        SecAccessControlCreateWithFlags(NULL, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly, flags, &err);
    if (ac == NULL) {
        int32_t rc = err != NULL ? io_error((int64_t)CFErrorGetCode(err)) : PION_KEYRING_E_INTERNAL;
        if (err != NULL) {
            CFRelease(err);
        }
        return rc;
    }
    CFDictionarySetValue(d, kSecAttrAccessControl, ac);
    CFRelease(ac);
    return 0;
}

static OSStatus kc_delete_store(CFStringRef svc, CFStringRef acct, int dp) {
    CFMutableDictionaryRef q = kc_query(svc, acct, dp);
    if (q == NULL) {
        return errSecAllocate;
    }
    OSStatus st = SecItemDelete(q);
    CFRelease(q);
    return st;
}

// Add, else update in place (no window without an item), else delete + add (e.g. an existing
// item whose access control needs authentication to change).
static OSStatus kc_put(CFStringRef svc, CFStringRef acct, CFDataRef data, int32_t policy, int dp, int32_t *prot_rc) {
    CFMutableDictionaryRef add = kc_query(svc, acct, dp);
    CFMutableDictionaryRef match = kc_query(svc, acct, dp);
    CFMutableDictionaryRef upd =
        CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    OSStatus st = errSecAllocate;
    *prot_rc = 0;
    if (add == NULL || match == NULL || upd == NULL) {
        goto out;
    }
    CFDictionarySetValue(add, kSecValueData, data);
    CFDictionarySetValue(upd, kSecValueData, data);
    if (dp) {
        *prot_rc = kc_protect(add, policy);
        if (*prot_rc == 0) {
            *prot_rc = kc_protect(upd, policy);
        }
        if (*prot_rc != 0) {
            goto out;
        }
    }
    CFDictionarySetValue(match, kSecUseAuthenticationUI, kSecUseAuthenticationUIFail);
    for (int attempt = 0; attempt < 4; attempt++) {
        st = SecItemAdd(add, NULL);
        if (st != errSecDuplicateItem) {
            break;
        }
        st = SecItemUpdate(match, upd);
        if (st == errSecSuccess) {
            break;
        }
        if (st != errSecItemNotFound && attempt < 3) { // cannot update in place: replace
            (void)kc_delete_store(svc, acct, dp);
        }
    }
out:
    if (add != NULL) {
        CFRelease(add);
    }
    if (match != NULL) {
        CFRelease(match);
    }
    if (upd != NULL) {
        CFRelease(upd);
    }
    return st;
}

static int32_t kc_names(const char *svc, size_t sl, const char *acct, size_t al, CFStringRef *cs, CFStringRef *ca) {
    *cs = cf_str(svc, sl);
    *ca = cf_str(acct, al);
    if (*cs == NULL || *ca == NULL) {
        if (*cs != NULL) {
            CFRelease(*cs);
        }
        if (*ca != NULL) {
            CFRelease(*ca);
        }
        return PION_KEYRING_E_NOMEM;
    }
    return 0;
}

static int32_t kc_write_store(int dp, const char *svc, size_t sl, const char *acct, size_t al,
                              const uint8_t *sec, size_t n, int32_t policy) {
#if KC_HAS_LEGACY
    if (dp && kc_dp_missing()) {
        return KCS_NO_DP;
    }
#endif
    CFStringRef cs, ca;
    int32_t rc = kc_names(svc, sl, acct, al, &cs, &ca);
    if (rc != 0) {
        return rc;
    }
    CFDataRef data = CFDataCreateWithBytesNoCopy(NULL, sec, (CFIndex)n, kCFAllocatorNull);
    if (data == NULL) {
        rc = PION_KEYRING_E_NOMEM;
    } else {
        int32_t prot = 0;
        OSStatus st = kc_put(cs, ca, data, policy, dp, &prot);
        rc = prot != 0 ? prot : kc_map(st);
#if KC_HAS_LEGACY
        if (dp && prot == 0 && kc_dp_note(st) == errSecMissingEntitlement) {
            rc = KCS_NO_DP;
        }
#endif
        CFRelease(data);
    }
    CFRelease(cs);
    CFRelease(ca);
    return rc;
}

#if KC_HAS_LEGACY
static void kc_cleanup_login(const char *svc, size_t sl, const char *acct, size_t al) {
    CFStringRef cs, ca;
    if (kc_names(svc, sl, acct, al, &cs, &ca) == 0) {
        (void)kc_delete_store(cs, ca, 0);
        CFRelease(cs);
        CFRelease(ca);
    }
}
#endif

static OSStatus kc_copy(CFStringRef cs, CFStringRef ca, int dp, int want_data, CFStringRef prompt, CFTypeRef *res) {
    CFMutableDictionaryRef q = kc_query(cs, ca, dp);
    if (q == NULL) {
        return errSecAllocate;
    }
#if !KC_HAS_LEGACY
    if (dp) {
        CFDictionarySetValue(q, kSecUseDataProtectionKeychain, kCFBooleanTrue);
    }
#endif
    CFDictionarySetValue(q, kSecMatchLimit, kSecMatchLimitOne);
    if (want_data) {
        CFDictionarySetValue(q, kSecReturnData, kCFBooleanTrue);
        if (want_data == 2) {
            // Migration reads: never show UI (an item that needs it reads as ACCESS_DENIED).
            CFDictionarySetValue(q, kSecUseAuthenticationUI, kSecUseAuthenticationUIFail);
        } else if (prompt != NULL) {
            CFDictionarySetValue(q, kSecUseOperationPrompt, prompt);
        }
    } else {
        CFDictionarySetValue(q, kSecReturnAttributes, kCFBooleanTrue);
        CFDictionarySetValue(q, kSecUseAuthenticationUI, kSecUseAuthenticationUIFail);
    }
    *res = NULL;
    OSStatus st = SecItemCopyMatching(q, res);
    CFRelease(q);
    return st;
}

// Data-protection keychain first, then (macOS) the login keychain.
static OSStatus kc_lookup(CFStringRef cs, CFStringRef ca, int want_data, CFStringRef prompt, CFTypeRef *res) {
#if KC_HAS_LEGACY
    OSStatus st = kc_dp_missing() ? errSecMissingEntitlement : kc_dp_note(kc_copy(cs, ca, 1, want_data, prompt, res));
    if (st == errSecItemNotFound || st == errSecMissingEntitlement) {
        // With a usable data-protection keychain the login keychain only holds stale copies of
        // older writes: a hit there counts, its errors (no default / locked keychain) do not.
        OSStatus st2 = kc_copy(cs, ca, 0, want_data, prompt, res);
        if (st2 == errSecSuccess || st == errSecMissingEntitlement) {
            st = st2;
        }
    }
#else
    OSStatus st = kc_copy(cs, ca, 0, want_data, prompt, res);
#endif
    return st;
}

// `noui`: refuse any authentication UI (migration reads).
static int32_t kc_get(const char *svc, size_t sl, const char *acct, size_t al, const char *prompt, size_t pl,
                      uint8_t **out, size_t *out_len, int noui, int dp_only) {
    CFStringRef cs, ca, cp = NULL;
    int32_t rc = kc_names(svc, sl, acct, al, &cs, &ca);
    if (rc != 0) {
        return rc;
    }
    if (pl > 0) {
        cp = cf_str(prompt, pl);
    }
    CFTypeRef res = NULL;
    int want_data = noui ? 2 : 1;
    OSStatus st = dp_only ? kc_copy(cs, ca, 1, want_data, cp, &res)
                          : kc_lookup(cs, ca, want_data, cp, &res);
    if (st == errSecSuccess && (res == NULL || CFGetTypeID(res) != CFDataGetTypeID())) {
        rc = PION_KEYRING_E_INTERNAL;
    } else if (st == errSecSuccess) {
        CFDataRef d = (CFDataRef)res;
        size_t n = (size_t)CFDataGetLength(d);
        const uint8_t *bytes = CFDataGetBytePtr(d);
        *out = dup_secret(bytes, n);
        *out_len = n;
        rc = *out == NULL ? PION_KEYRING_E_NOMEM : 0;
        if (n > 0 && bytes != NULL) {
            // The returned CFData is a private heap copy made for this call: wipe it too.
            pion_keyring_secure_zero((void *)(uintptr_t)bytes, (int64_t)n);
        }
    } else {
        rc = kc_map(st);
    }
    if (res != NULL) {
        CFRelease(res);
    }
    if (cp != NULL) {
        CFRelease(cp);
    }
    CFRelease(cs);
    CFRelease(ca);
    return rc;
}

static int32_t kc_exists(const char *svc, size_t sl, const char *acct, size_t al, int dp_only) {
    CFStringRef cs, ca;
    int32_t rc = kc_names(svc, sl, acct, al, &cs, &ca);
    if (rc != 0) {
        return rc;
    }
    CFTypeRef res = NULL;
    OSStatus st = dp_only ? kc_copy(cs, ca, 1, 0, NULL, &res) : kc_lookup(cs, ca, 0, NULL, &res);
    rc = st == errSecSuccess ? 1 : st == errSecItemNotFound ? 0 : kc_map(st);
    if (res != NULL) {
        CFRelease(res);
    }
    CFRelease(cs);
    CFRelease(ca);
    return rc;
}

static int32_t kc_delete(const char *svc, size_t sl, const char *acct, size_t al) {
    CFStringRef cs, ca;
    int32_t rc = kc_names(svc, sl, acct, al, &cs, &ca);
    if (rc != 0) {
        return rc;
    }
#if KC_HAS_LEGACY
    OSStatus st = kc_dp_missing() ? errSecMissingEntitlement : kc_dp_note(kc_delete_store(cs, ca, 1));
#else
    OSStatus st = kc_delete_store(cs, ca, 1);
#endif
    int removed = st == errSecSuccess;
    rc = (st == errSecSuccess || st == errSecItemNotFound) ? 0 : kc_map(st);
#if KC_HAS_LEGACY
    if (st == errSecMissingEntitlement) {
        rc = 0; // no data-protection keychain for this process: only the login keychain
    }
    OSStatus st2 = kc_delete_store(cs, ca, 0);
    if (st2 == errSecSuccess) {
        removed = 1;
    } else if (st2 != errSecItemNotFound && rc == 0 && st == errSecMissingEntitlement) {
        rc = kc_map(st2); // the login keychain is this process's only store
    }
#endif
    CFRelease(cs);
    CFRelease(ca);
    return rc != 0 ? rc : removed;
}

#pragma clang diagnostic pop

#endif // __APPLE__

// =============================================================================================
// 5. Android: Android Keystore (AES-256-GCM, one key per record version) over JNI
// =============================================================================================
//
// Record payload: u8 alias_len | alias | u8 iv_len | iv | ciphertext+tag. The alias is the
// entry name plus a random per-write suffix, so a writer never re-keys a record a reader is
// decrypting: it publishes the new record (new key) first and deletes the old key after; a
// reader whose key vanished retries with the new record.

#if defined(__ANDROID__)

static pthread_mutex_t g_android_lock = PTHREAD_MUTEX_INITIALIZER;
static JavaVM *g_vm;
static char *g_android_root;

int32_t pion_keyring_android_register_vm(void *jvm) {
    if (jvm == NULL) {
        return PION_KEYRING_E_INVALID_ARG;
    }
    pthread_mutex_lock(&g_android_lock);
    g_vm = (JavaVM *)jvm;
    pthread_mutex_unlock(&g_android_lock);
    return 0;
}

int32_t pion_keyring_android_set_data_dir(const char *dir, int64_t dir_len) {
    if (!path_ok(dir, dir_len) || dir[0] != '/') {
        return PION_KEYRING_E_INVALID_ARG;
    }
    size_t n = (size_t)dir_len + sizeof("/pion-keyring");
    char *p = (char *)malloc(n);
    if (p == NULL) {
        return PION_KEYRING_E_NOMEM;
    }
    memcpy(p, dir, (size_t)dir_len);
    memcpy(p + dir_len, "/pion-keyring", sizeof("/pion-keyring"));
    pthread_mutex_lock(&g_android_lock);
    char *old = g_android_root;
    g_android_root = p;
    pthread_mutex_unlock(&g_android_lock);
    free(old); // a concurrent reader holds its own copy (android_root)
    return 0;
}

// A private copy of the registered root, or NULL (BACKEND_UNAVAILABLE).
static char *android_root(JavaVM **vm) {
    pthread_mutex_lock(&g_android_lock);
    char *r = (g_vm != NULL && g_android_root != NULL) ? strdup(g_android_root) : NULL;
    *vm = g_vm;
    pthread_mutex_unlock(&g_android_lock);
    return r;
}

typedef struct {
    JavaVM *vm;
    JNIEnv *env;
    int attached;
} jctx_t;

static int32_t jctx_enter(jctx_t *c, JavaVM *vm) {
    c->vm = vm;
    c->env = NULL;
    c->attached = 0;
    jint r = (*vm)->GetEnv(vm, (void **)&c->env, JNI_VERSION_1_6);
    if (r == JNI_EDETACHED) {
        if ((*vm)->AttachCurrentThread(vm, &c->env, NULL) != JNI_OK) {
            return PION_KEYRING_E_BACKEND_UNAVAILABLE;
        }
        c->attached = 1;
    } else if (r != JNI_OK) {
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
    }
    if ((*c->env)->PushLocalFrame(c->env, 64) != 0) {
        (*c->env)->ExceptionClear(c->env);
        if (c->attached) {
            (*vm)->DetachCurrentThread(vm);
        }
        return PION_KEYRING_E_NOMEM;
    }
    return 0;
}

static void jctx_leave(jctx_t *c) {
    if (c->env != NULL) {
        (*c->env)->PopLocalFrame(c->env, NULL);
        if (c->attached) {
            (*c->vm)->DetachCurrentThread(c->vm);
        }
    }
}

static int is_instance(JNIEnv *env, jthrowable t, const char *cls) {
    jclass k = (*env)->FindClass(env, cls);
    if (k == NULL) {
        (*env)->ExceptionClear(env);
        return 0;
    }
    return (*env)->IsInstanceOf(env, t, k) ? 1 : 0;
}

// 0 when no exception is pending, else a status (the exception is cleared).
static int32_t jexc(JNIEnv *env) {
    if (!(*env)->ExceptionCheck(env)) {
        return 0;
    }
    jthrowable t = (*env)->ExceptionOccurred(env);
    (*env)->ExceptionClear(env);
    if (t == NULL) {
        return PION_KEYRING_E_INTERNAL;
    }
    if (is_instance(env, t, "android/security/keystore/UserNotAuthenticatedException")) {
        return PION_KEYRING_E_ACCESS_DENIED;
    }
    if (is_instance(env, t, "android/security/keystore/KeyPermanentlyInvalidatedException")) {
        return PION_KEYRING_E_AUTH_FAILED;
    }
    if (is_instance(env, t, "java/lang/NoSuchMethodError")) {
        return PION_KEYRING_E_UNSUPPORTED_POLICY;
    }
    if (is_instance(env, t, "java/lang/OutOfMemoryError")) {
        return PION_KEYRING_E_NOMEM;
    }
    if (is_instance(env, t, "java/security/KeyStoreException")) {
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
    }
    return PION_KEYRING_E_INTERNAL;
}

#define JCHECK(env, x)                                                                                  \
    do {                                                                                                \
        int32_t jrc_ = jexc(env);                                                                       \
        if (jrc_ != 0 || (x) == NULL) {                                                                 \
            return jrc_ != 0 ? jrc_ : PION_KEYRING_E_INTERNAL;                                          \
        }                                                                                               \
    } while (0)

static int32_t ks_load(JNIEnv *env, jobject *ks) {
    jclass c = (*env)->FindClass(env, "java/security/KeyStore");
    JCHECK(env, c);
    jmethodID gi = (*env)->GetStaticMethodID(env, c, "getInstance", "(Ljava/lang/String;)Ljava/security/KeyStore;");
    JCHECK(env, gi);
    jstring name = (*env)->NewStringUTF(env, "AndroidKeyStore");
    JCHECK(env, name);
    *ks = (*env)->CallStaticObjectMethod(env, c, gi, name);
    JCHECK(env, *ks);
    jmethodID load = (*env)->GetMethodID(env, c, "load", "(Ljava/security/KeyStore$LoadStoreParameter;)V");
    JCHECK(env, load);
    (*env)->CallVoidMethod(env, *ks, load, (jobject)NULL);
    return jexc(env);
}

static int32_t ks_get_key(JNIEnv *env, jobject ks, const char *alias, jobject *key) {
    jclass c = (*env)->FindClass(env, "java/security/KeyStore");
    JCHECK(env, c);
    jmethodID gk = (*env)->GetMethodID(env, c, "getKey", "(Ljava/lang/String;[C)Ljava/security/Key;");
    JCHECK(env, gk);
    jstring a = (*env)->NewStringUTF(env, alias);
    JCHECK(env, a);
    *key = (*env)->CallObjectMethod(env, ks, gk, a, (jobject)NULL);
    int32_t rc = jexc(env);
    if (rc == 0 && *key == NULL) {
        rc = PION_KEYRING_E_NOT_FOUND;
    }
    return rc;
}

static void ks_delete(JNIEnv *env, jobject ks, const char *alias) {
    jclass c = (*env)->FindClass(env, "java/security/KeyStore");
    jmethodID de = c != NULL ? (*env)->GetMethodID(env, c, "deleteEntry", "(Ljava/lang/String;)V") : NULL;
    jstring a = de != NULL ? (*env)->NewStringUTF(env, alias) : NULL;
    if (a != NULL) {
        (*env)->CallVoidMethod(env, ks, de, a);
    }
    (*env)->ExceptionClear(env);
}

static jobjectArray str_array1(JNIEnv *env, const char *s) {
    jclass sc = (*env)->FindClass(env, "java/lang/String");
    if (sc == NULL) {
        return NULL;
    }
    jstring v = (*env)->NewStringUTF(env, s);
    if (v == NULL) {
        return NULL;
    }
    return (*env)->NewObjectArray(env, 1, sc, v);
}

static int32_t ks_generate(JNIEnv *env, const char *alias, int32_t policy, jobject *key) {
    const char *bsig = "Landroid/security/keystore/KeyGenParameterSpec$Builder;";
    char sig[160];
    jclass bc = (*env)->FindClass(env, "android/security/keystore/KeyGenParameterSpec$Builder");
    JCHECK(env, bc);
    jmethodID ctor = (*env)->GetMethodID(env, bc, "<init>", "(Ljava/lang/String;I)V");
    JCHECK(env, ctor);
    jstring a = (*env)->NewStringUTF(env, alias);
    JCHECK(env, a);
    jobject b = (*env)->NewObject(env, bc, ctor, a, (jint)3); // PURPOSE_ENCRYPT | PURPOSE_DECRYPT
    JCHECK(env, b);
    snprintf(sig, sizeof(sig), "([Ljava/lang/String;)%s", bsig);
    jmethodID modes = (*env)->GetMethodID(env, bc, "setBlockModes", sig);
    JCHECK(env, modes);
    jobjectArray gcm = str_array1(env, "GCM");
    JCHECK(env, gcm);
    (*env)->CallObjectMethod(env, b, modes, gcm);
    JCHECK(env, b);
    jmethodID pads = (*env)->GetMethodID(env, bc, "setEncryptionPaddings", sig);
    JCHECK(env, pads);
    jobjectArray nopad = str_array1(env, "NoPadding");
    JCHECK(env, nopad);
    (*env)->CallObjectMethod(env, b, pads, nopad);
    JCHECK(env, b);
    snprintf(sig, sizeof(sig), "(I)%s", bsig);
    jmethodID ksz = (*env)->GetMethodID(env, bc, "setKeySize", sig);
    JCHECK(env, ksz);
    (*env)->CallObjectMethod(env, b, ksz, (jint)256);
    JCHECK(env, b);
    if (policy == PION_KEYRING_POLICY_WHEN_UNLOCKED_THIS_DEVICE_ONLY) {
        snprintf(sig, sizeof(sig), "(Z)%s", bsig);
        jmethodID ud = (*env)->GetMethodID(env, bc, "setUnlockedDeviceRequired", sig); // API 28+
        if (ud == NULL) {
            (*env)->ExceptionClear(env);
            return PION_KEYRING_E_UNSUPPORTED_POLICY;
        }
        (*env)->CallObjectMethod(env, b, ud, (jboolean)JNI_TRUE);
        JCHECK(env, b);
    }
    jmethodID build = (*env)->GetMethodID(env, bc, "build", "()Landroid/security/keystore/KeyGenParameterSpec;");
    JCHECK(env, build);
    jobject spec = (*env)->CallObjectMethod(env, b, build);
    JCHECK(env, spec);
    jclass kgc = (*env)->FindClass(env, "javax/crypto/KeyGenerator");
    JCHECK(env, kgc);
    jmethodID kgi =
        (*env)->GetStaticMethodID(env, kgc, "getInstance", "(Ljava/lang/String;Ljava/lang/String;)Ljavax/crypto/KeyGenerator;");
    JCHECK(env, kgi);
    jstring aes = (*env)->NewStringUTF(env, "AES");
    JCHECK(env, aes);
    jstring prov = (*env)->NewStringUTF(env, "AndroidKeyStore");
    JCHECK(env, prov);
    jobject kg = (*env)->CallStaticObjectMethod(env, kgc, kgi, aes, prov);
    JCHECK(env, kg);
    jmethodID init = (*env)->GetMethodID(env, kgc, "init", "(Ljava/security/spec/AlgorithmParameterSpec;)V");
    JCHECK(env, init);
    (*env)->CallVoidMethod(env, kg, init, spec);
    JCHECK(env, kg);
    jmethodID gen = (*env)->GetMethodID(env, kgc, "generateKey", "()Ljavax/crypto/SecretKey;");
    JCHECK(env, gen);
    *key = (*env)->CallObjectMethod(env, kg, gen);
    JCHECK(env, *key);
    return 0;
}

static jbyteArray jbytes(JNIEnv *env, const uint8_t *p, size_t n) {
    jbyteArray a = (*env)->NewByteArray(env, (jsize)n);
    if (a != NULL && n > 0) {
        (*env)->SetByteArrayRegion(env, a, 0, (jsize)n, (const jbyte *)p);
    }
    return a;
}

// Overwrites a Java byte[] holding secret bytes.
static void jwipe(JNIEnv *env, jbyteArray a) {
    if (a == NULL) {
        return;
    }
    jsize n = (*env)->GetArrayLength(env, a);
    static const jbyte zeros[256];
    for (jsize off = 0; off < n; off += 256) {
        jsize k = n - off < 256 ? n - off : 256;
        (*env)->SetByteArrayRegion(env, a, off, k, zeros);
    }
}

// mode 1: encrypt `in` -> `iv`, `out`; mode 2: decrypt `in` with `iv` -> `out` (malloc'd).
static int32_t aes_gcm(JNIEnv *env, int mode, jobject key, const uint8_t *aad, size_t aadl, const uint8_t *iv, size_t ivl,
                       const uint8_t *in, size_t n, uint8_t *iv_out, size_t *iv_out_len, uint8_t **out,
                       size_t *out_len) {
    jclass cc = (*env)->FindClass(env, "javax/crypto/Cipher");
    JCHECK(env, cc);
    jmethodID gi = (*env)->GetStaticMethodID(env, cc, "getInstance", "(Ljava/lang/String;)Ljavax/crypto/Cipher;");
    JCHECK(env, gi);
    jstring tr = (*env)->NewStringUTF(env, "AES/GCM/NoPadding");
    JCHECK(env, tr);
    jobject cipher = (*env)->CallStaticObjectMethod(env, cc, gi, tr);
    JCHECK(env, cipher);
    if (mode == 1) {
        jmethodID init = (*env)->GetMethodID(env, cc, "init", "(ILjava/security/Key;)V");
        JCHECK(env, init);
        (*env)->CallVoidMethod(env, cipher, init, (jint)1, key);
        JCHECK(env, cipher);
        jmethodID giv = (*env)->GetMethodID(env, cc, "getIV", "()[B");
        JCHECK(env, giv);
        jbyteArray jiv = (jbyteArray)(*env)->CallObjectMethod(env, cipher, giv);
        JCHECK(env, jiv);
        jsize il = (*env)->GetArrayLength(env, jiv);
        if (il <= 0 || il > 32) {
            return PION_KEYRING_E_INTERNAL;
        }
        (*env)->GetByteArrayRegion(env, jiv, 0, il, (jbyte *)iv_out);
        *iv_out_len = (size_t)il;
    } else {
        jclass gc = (*env)->FindClass(env, "javax/crypto/spec/GCMParameterSpec");
        JCHECK(env, gc);
        jmethodID gctor = (*env)->GetMethodID(env, gc, "<init>", "(I[B)V");
        JCHECK(env, gctor);
        jbyteArray jiv = jbytes(env, iv, ivl);
        JCHECK(env, jiv);
        jobject spec = (*env)->NewObject(env, gc, gctor, (jint)128, jiv);
        JCHECK(env, spec);
        jmethodID init = (*env)->GetMethodID(env, cc, "init", "(ILjava/security/Key;Ljava/security/spec/AlgorithmParameterSpec;)V");
        JCHECK(env, init);
        (*env)->CallVoidMethod(env, cipher, init, (jint)2, key, spec);
        JCHECK(env, cipher);
    }
    // The entry name is authenticated data: a ciphertext moved under another entry fails.
    // (Legacy ciphertexts may carry none: `aadl` 0 skips it.)
    if (aadl > 0) {
        jmethodID upd = (*env)->GetMethodID(env, cc, "updateAAD", "([B)V");
        JCHECK(env, upd);
        jbyteArray jaad = jbytes(env, aad, aadl);
        JCHECK(env, jaad);
        (*env)->CallVoidMethod(env, cipher, upd, jaad);
        JCHECK(env, cipher);
    }
    jmethodID fin = (*env)->GetMethodID(env, cc, "doFinal", "([B)[B");
    JCHECK(env, fin);
    jbyteArray jin = jbytes(env, in, n);
    if (jin == NULL) {
        int32_t jrc = jexc(env);
        return jrc != 0 ? jrc : PION_KEYRING_E_NOMEM;
    }
    jbyteArray jout = (jbyteArray)(*env)->CallObjectMethod(env, cipher, fin, jin);
    // Clear a pending exception before any further JNI call (jwipe), as JNI requires.
    int32_t rc = jexc(env);
    if (mode == 1) {
        jwipe(env, jin); // plaintext
    }
    if (rc != 0 || jout == NULL) {
        return rc != 0 ? rc : PION_KEYRING_E_INTERNAL;
    }
    jsize ol = (*env)->GetArrayLength(env, jout);
    *out = (uint8_t *)malloc(ol > 0 ? (size_t)ol : 1);
    if (*out == NULL) {
        jwipe(env, jout);
        return PION_KEYRING_E_NOMEM;
    }
    (*env)->GetByteArrayRegion(env, jout, 0, ol, (jbyte *)*out);
    *out_len = (size_t)ol;
    if (mode == 2) {
        jwipe(env, jout); // plaintext
    }
    return 0;
}

// Splits a payload into its alias (NUL-terminated copy), IV and ciphertext.
static int payload_split(const uint8_t *p, size_t n, char alias[96], const uint8_t **iv, size_t *ivl,
                         const uint8_t **ct, size_t *ctl) {
    if (n < 2 || p[0] == 0 || p[0] > 95 || (size_t)p[0] + 2 > n) {
        return 0;
    }
    size_t al = p[0];
    memcpy(alias, p + 1, al);
    alias[al] = 0;
    size_t il = p[1 + al];
    if (il == 0 || 2 + al + il > n) {
        return 0;
    }
    *iv = p + 2 + al;
    *ivl = il;
    *ct = p + 2 + al + il;
    *ctl = n - 2 - al - il;
    return 1;
}

static int32_t android_set(const char *svc, size_t sl, const char *acct, size_t al, const uint8_t *sec, size_t n,
                           int32_t policy) {
    JavaVM *vm;
    char *root = android_root(&vm);
    if (root == NULL) {
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
    }
    fent_t f;
    int32_t rc = fent_open(&f, root, strlen(root), svc, sl, acct, al, 1);
    if (rc == 0) {
        rc = fent_lock(&f);
    }
    uint8_t *old = NULL, *ct = NULL, *payload = NULL;
    size_t oldl = 0, ctl = 0, payl = 0;
    jctx_t jc;
    jc.env = NULL;
    if (rc == 0) {
        int32_t orc = fent_read(&f, svc, sl, acct, al, &old, &oldl);
        if (orc != 0 && orc != PION_KEYRING_E_NOT_FOUND && orc != PION_KEYRING_E_INTERNAL) {
            rc = orc;
        }
    }
    if (rc == 0) {
        rc = jctx_enter(&jc, vm);
    }
    jobject ks = NULL, key = NULL;
    char alias[96];
    if (rc == 0) {
        char sfx[17];
        rand_hex16(sfx);
        snprintf(alias, sizeof(alias), "%s.%s", f.name, sfx);
        rc = ks_load(jc.env, &ks);
    }
    int generated = 0;
    if (rc == 0) {
        rc = ks_generate(jc.env, alias, policy, &key);
        generated = rc == 0;
    }
    uint8_t iv[32];
    size_t ivl = 0;
    if (rc == 0) {
        rc = aes_gcm(jc.env, 1, key, (const uint8_t *)f.name, strlen(f.name), NULL, 0, sec, n, iv, &ivl, &ct, &ctl);
    }
    if (rc == 0) {
        size_t alen = strlen(alias);
        payl = 2 + alen + ivl + ctl;
        payload = (uint8_t *)malloc(payl);
        if (payload == NULL) {
            rc = PION_KEYRING_E_NOMEM;
        } else {
            payload[0] = (uint8_t)alen;
            memcpy(payload + 1, alias, alen);
            payload[1 + alen] = (uint8_t)ivl;
            memcpy(payload + 2 + alen, iv, ivl);
            memcpy(payload + 2 + alen + ivl, ct, ctl);
            rc = fent_write(&f, svc, sl, acct, al, payload, payl);
        }
        if (rc == 0 && old != NULL) {
            char oalias[96];
            const uint8_t *oiv, *oct;
            size_t oivl, octl;
            if (payload_split(old, oldl, oalias, &oiv, &oivl, &oct, &octl)) {
                ks_delete(jc.env, ks, oalias);
            }
        }
    }
    if (rc != 0 && generated) {
        ks_delete(jc.env, ks, alias); // no orphan key for a record that was never published
    }
    jctx_leave(&jc);
    fent_close(&f);
    wipe_free(old, oldl);
    wipe_free(ct, ctl);
    wipe_free(payload, payl);
    free(root);
    return rc;
}

static int32_t android_get(const char *svc, size_t sl, const char *acct, size_t al, uint8_t **out, size_t *out_len) {
    JavaVM *vm;
    char *root = android_root(&vm);
    if (root == NULL) {
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
    }
    fent_t f;
    int32_t rc = fent_open(&f, root, strlen(root), svc, sl, acct, al, 0);
    jctx_t jc;
    jc.env = NULL;
    jobject ks = NULL;
    if (rc == 0) {
        rc = jctx_enter(&jc, vm);
    }
    if (rc == 0) {
        rc = ks_load(jc.env, &ks);
    }
    for (int attempt = 0; rc == 0 && attempt < 8; attempt++) {
        uint8_t *p = NULL;
        size_t pl = 0;
        rc = fent_read(&f, svc, sl, acct, al, &p, &pl);
        if (rc != 0) {
            break;
        }
        char alias[96];
        const uint8_t *iv, *ct;
        size_t ivl, ctl;
        jobject key = NULL;
        if (!payload_split(p, pl, alias, &iv, &ivl, &ct, &ctl)) {
            rc = PION_KEYRING_E_INTERNAL;
        } else {
            rc = ks_get_key(jc.env, ks, alias, &key);
            if (rc == PION_KEYRING_E_NOT_FOUND) {
                wipe_free(p, pl);
                if (attempt + 1 < 8) {
                    rc = 0; // replaced by a concurrent writer: read the new record
                    continue;
                }
                rc = PION_KEYRING_E_INTERNAL; // the record's key stays missing
                break;
            }
            if (rc == 0) {
                rc = aes_gcm(jc.env, 2, key, (const uint8_t *)f.name, strlen(f.name), iv, ivl, ct, ctl, NULL, NULL, out,
                             out_len);
            }
        }
        wipe_free(p, pl);
        break;
    }
    jctx_leave(&jc);
    fent_close(&f);
    free(root);
    return rc;
}

static int32_t android_delete(const char *svc, size_t sl, const char *acct, size_t al) {
    JavaVM *vm;
    char *root = android_root(&vm);
    if (root == NULL) {
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
    }
    fent_t f;
    int32_t rc = fent_open(&f, root, strlen(root), svc, sl, acct, al, 0);
    if (rc == PION_KEYRING_E_NOT_FOUND) {
        free(root);
        return 0;
    }
    if (rc == 0) {
        rc = fent_lock(&f);
    }
    uint8_t *p = NULL;
    size_t pl = 0;
    if (rc == 0) {
        (void)fent_read(&f, svc, sl, acct, al, &p, &pl);
        rc = fent_remove(&f);
    }
    char alias[96];
    const uint8_t *iv, *ct;
    size_t ivl, ctl;
    if (rc == 1 && p != NULL && payload_split(p, pl, alias, &iv, &ivl, &ct, &ctl)) {
        jctx_t jc;
        jc.env = NULL;
        jobject ks = NULL;
        if (jctx_enter(&jc, vm) == 0 && ks_load(jc.env, &ks) == 0) {
            ks_delete(jc.env, ks, alias);
        }
        jctx_leave(&jc);
    }
    wipe_free(p, pl);
    fent_close(&f);
    free(root);
    return rc;
}

static int32_t android_exists(const char *svc, size_t sl, const char *acct, size_t al) {
    JavaVM *vm;
    char *root = android_root(&vm);
    if (root == NULL) {
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
    }
    int32_t rc = file_exists(root, strlen(root), svc, sl, acct, al);
    free(root);
    return rc;
}

#else // !__ANDROID__

int32_t pion_keyring_android_register_vm(void *jvm) {
    (void)jvm;
    return PION_KEYRING_E_INVALID_ARG;
}

int32_t pion_keyring_android_set_data_dir(const char *dir, int64_t dir_len) {
    (void)dir;
    (void)dir_len;
    return PION_KEYRING_E_INVALID_ARG;
}

#endif // __ANDROID__

// =============================================================================================
// 6. Public entry points
// =============================================================================================

static int dp_available(void);
static int32_t dp_read(const char *svc, size_t sl, const char *acct, size_t al, const char *prompt, size_t pl,
                       uint8_t **out, size_t *n, int noui);
static int32_t dp_write(const char *svc, size_t sl, const char *acct, size_t al, const uint8_t *sec, size_t n,
                        int32_t policy);
static int32_t dp_remove(const char *svc, size_t sl, const char *acct, size_t al);
static int32_t dp_exists(const char *svc, size_t sl, const char *acct, size_t al);

int32_t pion_keyring_policy_status(int32_t backend, int32_t policy) {
    if (!policy_known(policy)) {
        return PION_KEYRING_E_INVALID_ARG;
    }
    if (backend == PION_KEYRING_BACKEND_FILE) {
        return policy == PION_KEYRING_POLICY_DEFAULT ? 0 : PION_KEYRING_E_UNSUPPORTED_POLICY;
    }
    if (backend == PION_KEYRING_BACKEND_APPLE_DATA_PROTECTION) {
        return dp_available() ? 0 : PION_KEYRING_E_BACKEND_UNAVAILABLE;
    }
    if (backend != PION_KEYRING_BACKEND_SYSTEM) {
        return PION_KEYRING_E_INVALID_ARG;
    }
#if defined(__APPLE__)
    return 0;
#elif defined(__ANDROID__)
    return policy <= PION_KEYRING_POLICY_WHEN_UNLOCKED_THIS_DEVICE_ONLY ? 0 : PION_KEYRING_E_UNSUPPORTED_POLICY;
#else
    return policy == PION_KEYRING_POLICY_DEFAULT ? 0 : PION_KEYRING_E_UNSUPPORTED_POLICY;
#endif
}

int32_t pion_keyring_capabilities(int32_t backend) {
    if (backend == PION_KEYRING_BACKEND_FILE) {
        return PION_KEYRING_CAP_AVAILABLE | PION_KEYRING_CAP_PERSISTENT;
    }
    if (backend == PION_KEYRING_BACKEND_APPLE_DATA_PROTECTION) {
        if (!dp_available()) {
            return 0;
        }
        return PION_KEYRING_CAP_AVAILABLE | PION_KEYRING_CAP_BIOMETRY | PION_KEYRING_CAP_HARDWARE_ISOLATION |
               PION_KEYRING_CAP_PERSISTENT;
    }
    if (backend != PION_KEYRING_BACKEND_SYSTEM) {
        return PION_KEYRING_E_INVALID_ARG;
    }
#if defined(__APPLE__)
    return PION_KEYRING_CAP_AVAILABLE | PION_KEYRING_CAP_BIOMETRY | PION_KEYRING_CAP_HARDWARE_ISOLATION |
           PION_KEYRING_CAP_PERSISTENT;
#elif defined(__ANDROID__)
    JavaVM *vm;
    char *root = android_root(&vm);
    int32_t caps = PION_KEYRING_CAP_HARDWARE_ISOLATION | PION_KEYRING_CAP_PERSISTENT;
    if (root != NULL) {
        caps |= PION_KEYRING_CAP_AVAILABLE;
        free(root);
    }
    return caps;
#else
    return PION_KEYRING_CAP_AVAILABLE | PION_KEYRING_CAP_PERSISTENT;
#endif
}

const char *pion_keyring_backend_name(int32_t backend) {
    if (backend == PION_KEYRING_BACKEND_FILE) {
#if defined(_WIN32)
        return "file-dpapi";
#else
        return "file";
#endif
    }
    if (backend == PION_KEYRING_BACKEND_APPLE_DATA_PROTECTION) {
        return "apple-data-protection";
    }
    if (backend != PION_KEYRING_BACKEND_SYSTEM) {
        return "";
    }
#if defined(__APPLE__)
    return "apple-keychain";
#elif defined(_WIN32)
    return "windows-credential-manager";
#elif defined(__ANDROID__)
    return "android-keystore";
#else
    return "file";
#endif
}

// Common argument checks; `secret` only for `set` (`check_secret`).
static int32_t check_args(int32_t backend, const char *root, int64_t root_len, const char *svc, int64_t sl,
                          const char *acct, int64_t al) {
    if (backend == PION_KEYRING_BACKEND_FILE) {
        if (!path_ok(root, root_len)) {
            return PION_KEYRING_E_INVALID_ARG;
        }
    } else if (backend != PION_KEYRING_BACKEND_SYSTEM && backend != PION_KEYRING_BACKEND_APPLE_DATA_PROTECTION) {
        return PION_KEYRING_E_INVALID_ARG;
    }
    if (!name_ok(svc, sl) || !name_ok(acct, al)) {
        return PION_KEYRING_E_INVALID_ARG;
    }
    return 0;
}

static int32_t kc_system_set(const char *svc, size_t sl, const char *acct, size_t al,
                             const uint8_t *sec, size_t n, int32_t policy, int32_t flags, int *handled);

int32_t pion_keyring_set(int32_t backend, const char *root, int64_t root_len, const char *service, int64_t service_len,
                         const char *account, int64_t account_len, const uint8_t *secret, int64_t secret_len,
                         int32_t policy, const char *prompt, int64_t prompt_len) {
    return pion_keyring_set_with_flags(backend, root, root_len, service, service_len, account, account_len,
                                       secret, secret_len, policy, prompt, prompt_len, 0);
}

int32_t pion_keyring_set_with_flags(int32_t backend, const char *root, int64_t root_len, const char *service,
                                    int64_t service_len, const char *account, int64_t account_len,
                                    const uint8_t *secret, int64_t secret_len, int32_t policy,
                                    const char *prompt, int64_t prompt_len, int32_t flags) {
    int32_t rc = check_args(backend, root, root_len, service, service_len, account, account_len);
    if (rc != 0) {
        return rc;
    }
    if (secret_len < 0 || (secret == NULL && secret_len > 0) || !prompt_ok(prompt, prompt_len) ||
        !policy_known(policy) ||
        (flags != 0 && flags != PION_KEYRING_SET_KEEP_LEGACY && flags != PION_KEYRING_SET_MIRROR_LEGACY)) {
        return PION_KEYRING_E_INVALID_ARG;
    }
    if (flags == PION_KEYRING_SET_MIRROR_LEGACY && backend == PION_KEYRING_BACKEND_APPLE_DATA_PROTECTION) {
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
    }
    if (flags == PION_KEYRING_SET_MIRROR_LEGACY && policy != PION_KEYRING_POLICY_DEFAULT) {
        return PION_KEYRING_E_UNSUPPORTED_POLICY;
    }
    if (secret_len > PION_KEYRING_MAX_SECRET) {
        return PION_KEYRING_E_QUOTA_EXCEEDED;
    }
    static const uint8_t empty = 0;
    const uint8_t *sec = secret_len > 0 ? secret : &empty;
    size_t sl = (size_t)service_len, al = (size_t)account_len, n = (size_t)secret_len;
    if (backend == PION_KEYRING_BACKEND_APPLE_DATA_PROTECTION) {
        return dp_write(service, sl, account, al, sec, n, policy);
    }
    if (backend == PION_KEYRING_BACKEND_SYSTEM) {
        int handled;
        rc = kc_system_set(service, sl, account, al, sec, n, policy, flags, &handled);
        if (handled) {
            return rc;
        }
    }
    if (flags == PION_KEYRING_SET_MIRROR_LEGACY) {
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
    }
    rc = pion_keyring_policy_status(backend, policy);
    if (rc != 0) {
        return rc;
    }
    if (backend == PION_KEYRING_BACKEND_FILE) {
#if defined(_WIN32)
        return wfile_set(root, (size_t)root_len, service, sl, account, al, sec, n);
#else
        return file_set(root, (size_t)root_len, service, sl, account, al, sec, n);
#endif
    }
#if defined(__APPLE__)
    return kc_write_store(1, service, sl, account, al, sec, n, policy);
#elif defined(_WIN32)
    return cred_set(service, sl, account, al, sec, n);
#elif defined(__ANDROID__)
    return android_set(service, sl, account, al, sec, n, policy);
#else
    char *dr = default_root(1, &rc);
    if (dr == NULL) {
        return rc;
    }
    rc = file_set(dr, strlen(dr), service, sl, account, al, sec, n);
    free(dr);
    return rc;
#endif
}

void *pion_keyring_get(int32_t backend, const char *root, int64_t root_len, const char *service, int64_t service_len,
                       const char *account, int64_t account_len, const char *prompt, int64_t prompt_len,
                       int64_t *out_len, int32_t *out_status) {
    set64(out_len, 0);
    if (out_len == NULL || out_status == NULL) {
        set32(out_status, PION_KEYRING_E_INVALID_ARG);
        return NULL;
    }
    int32_t rc = check_args(backend, root, root_len, service, service_len, account, account_len);
    if (rc == 0 && !prompt_ok(prompt, prompt_len)) {
        rc = PION_KEYRING_E_INVALID_ARG;
    }
    if (rc != 0) {
        *out_status = rc;
        return NULL;
    }
    size_t sl = (size_t)service_len, al = (size_t)account_len;
    uint8_t *out = NULL;
    size_t n = 0;
    if (backend == PION_KEYRING_BACKEND_FILE) {
#if defined(_WIN32)
        rc = wfile_get(root, (size_t)root_len, service, sl, account, al, &out, &n);
#else
        rc = file_get(root, (size_t)root_len, service, sl, account, al, &out, &n);
#endif
    } else if (backend == PION_KEYRING_BACKEND_APPLE_DATA_PROTECTION) {
        rc = dp_read(service, sl, account, al, prompt, (size_t)prompt_len, &out, &n, 0);
    } else {
#if defined(__APPLE__)
        rc = kc_get(service, sl, account, al, prompt, (size_t)prompt_len, &out, &n, 0, 0);
#elif defined(_WIN32)
        (void)prompt;
        rc = cred_get(service, sl, account, al, &out, &n, 0);
#elif defined(__ANDROID__)
        (void)prompt;
        rc = android_get(service, sl, account, al, &out, &n);
#else
        (void)prompt;
        char *dr = default_root(0, &rc);
        if (dr != NULL) {
            rc = file_get(dr, strlen(dr), service, sl, account, al, &out, &n);
            free(dr);
        }
#endif
    }
    if (rc == 0 && out != NULL && n == 0) {
        // keep the non-NULL contract for an empty secret
    } else if (rc == 0 && out == NULL) {
        rc = PION_KEYRING_E_NOMEM;
    }
    if (rc != 0) {
        wipe_free(out, n);
        *out_status = rc;
        return NULL;
    }
    *out_len = (int64_t)n;
    *out_status = 0;
    return out;
}

int32_t pion_keyring_delete(int32_t backend, const char *root, int64_t root_len, const char *service,
                            int64_t service_len, const char *account, int64_t account_len) {
    int32_t rc = check_args(backend, root, root_len, service, service_len, account, account_len);
    if (rc != 0) {
        return rc;
    }
    size_t sl = (size_t)service_len, al = (size_t)account_len;
    if (backend == PION_KEYRING_BACKEND_FILE) {
#if defined(_WIN32)
        return wfile_delete(root, (size_t)root_len, service, sl, account, al);
#else
        return file_delete(root, (size_t)root_len, service, sl, account, al);
#endif
    }
    if (backend == PION_KEYRING_BACKEND_APPLE_DATA_PROTECTION) {
        return dp_remove(service, sl, account, al);
    }
#if defined(__APPLE__)
    return kc_delete(service, sl, account, al);
#elif defined(_WIN32)
    return cred_delete(service, sl, account, al);
#elif defined(__ANDROID__)
    return android_delete(service, sl, account, al);
#else
    char *dr = default_root(0, &rc);
    if (dr == NULL) {
        return rc;
    }
    rc = file_delete(dr, strlen(dr), service, sl, account, al);
    free(dr);
    return rc;
#endif
}

int32_t pion_keyring_exists(int32_t backend, const char *root, int64_t root_len, const char *service,
                            int64_t service_len, const char *account, int64_t account_len) {
    int32_t rc = check_args(backend, root, root_len, service, service_len, account, account_len);
    if (rc != 0) {
        return rc;
    }
    size_t sl = (size_t)service_len, al = (size_t)account_len;
    if (backend == PION_KEYRING_BACKEND_FILE) {
#if defined(_WIN32)
        return wfile_exists(root, (size_t)root_len, service, sl, account, al);
#else
        return file_exists(root, (size_t)root_len, service, sl, account, al);
#endif
    }
    if (backend == PION_KEYRING_BACKEND_APPLE_DATA_PROTECTION) {
        return dp_exists(service, sl, account, al);
    }
#if defined(__APPLE__)
    return kc_exists(service, sl, account, al, 0);
#elif defined(_WIN32)
    uint8_t *unused = NULL;
    size_t unused_len = 0;
    rc = cred_get(service, sl, account, al, &unused, &unused_len, 1);
    return rc == 0 ? 1 : rc == PION_KEYRING_E_NOT_FOUND ? 0 : rc;
#elif defined(__ANDROID__)
    return android_exists(service, sl, account, al);
#else
    char *dr = default_root(0, &rc);
    if (dr == NULL) {
        return rc;
    }
    rc = file_exists(dr, strlen(dr), service, sl, account, al);
    free(dr);
    return rc;
#endif
}

// =============================================================================================
// 7. Legacy sources and migration (v0.2.0)
// =============================================================================================
//
// `pion_keyring_migrate` copies a credential another store (or an older namespace of this one)
// holds into a keyring entry: read the legacy item (never modifying it) -> decode -> write the
// new entry -> read it back and compare -> only then, if asked, remove the legacy item. A
// failure at any step before the removal leaves the legacy item exactly as it was and the
// destination as it was before the call (a new entry that fails verification is removed, an
// overwritten one is restored from the copy taken first). Every copy of the secret is zeroed.

// ---- fault injection (tests) -------------------------------------------------------------------

#if defined(_MSC_VER) && !defined(__clang__)
static __declspec(thread) int32_t g_fault_step;
#else
static _Thread_local int32_t g_fault_step;
#endif

// Arms step `step` (1..=30; several may be armed at once), 0 disarms all.
void pion_keyring_test_inject_fault(int32_t step) {
    if (step <= 0 || step > 30) {
        g_fault_step = 0;
    } else {
        g_fault_step |= (int32_t)1 << step;
    }
}

#if defined(_MSC_VER) && !defined(__clang__)
static __declspec(thread) void (*g_release_hook)(void *);
static __declspec(thread) void *g_release_hook_arg;
#else
static _Thread_local void (*g_release_hook)(void *);
static _Thread_local void *g_release_hook_arg;
#endif

void pion_keyring_test_set_release_hook(void (*fn)(void *), void *arg) {
    g_release_hook = fn;
    g_release_hook_arg = arg;
}

// 1 when step `step` is armed (it fires once, on the calling thread).
static int fault_fires(int32_t step) {
    int32_t bit = (int32_t)1 << step;
    if ((g_fault_step & bit) == 0) {
        return 0;
    }
    g_fault_step &= ~bit;
    return 1;
}

// ---- locators ----------------------------------------------------------------------------------

// A locator is a sequence of `u32le key_len, key, u32le value_len, value` records: keys
// 1..=64 bytes, values 0..=65536 bytes, no key twice, at most 64 records and 1 MiB.
#define LOC_MAX_BYTES (1u << 20)
#define LOC_MAX_RECORDS 64

static int loc_walk(const uint8_t *loc, size_t n, size_t idx, const uint8_t **k, size_t *kl, const uint8_t **v,
                    size_t *vl, size_t *next) {
    if (idx + 4 > n) {
        return 0;
    }
    size_t a = rd_le32(loc + idx);
    if (a == 0 || a > 64 || idx + 4 + a + 4 > n) {
        return 0;
    }
    size_t b = rd_le32(loc + idx + 4 + a);
    if (b > PION_KEYRING_MAX_SECRET || idx + 8 + a + b > n) {
        return 0;
    }
    *k = loc + idx + 4;
    *kl = a;
    *v = loc + idx + 8 + a;
    *vl = b;
    *next = idx + 8 + a + b;
    return 1;
}

static int loc_valid(const uint8_t *loc, int64_t len) {
    if (len < 0 || (size_t)len > LOC_MAX_BYTES || (loc == NULL && len > 0)) {
        return 0;
    }
    size_t n = (size_t)len, at = 0, count = 0;
    while (at < n) {
        const uint8_t *k, *v;
        size_t kl, vl, next;
        if (!loc_walk(loc, n, at, &k, &kl, &v, &vl, &next) || ++count > LOC_MAX_RECORDS) {
            return 0;
        }
        // No key twice (the first record of a key would otherwise shadow a later one).
        for (size_t at2 = 0; at2 < at;) {
            const uint8_t *k2, *v2;
            size_t kl2, vl2, next2;
            (void)loc_walk(loc, n, at2, &k2, &kl2, &v2, &vl2, &next2);
            if (kl2 == kl && memcmp(k2, k, kl) == 0) {
                return 0;
            }
            at2 = next2;
        }
        at = next;
    }
    return 1;
}

// The value of `key` (1 found, 0 absent). The locator was validated.
static int loc_get(const uint8_t *loc, size_t n, const char *key, const uint8_t **v, size_t *vl) {
    size_t want = strlen(key);
    for (size_t at = 0; at < n;) {
        const uint8_t *k;
        size_t kl, next;
        (void)loc_walk(loc, n, at, &k, &kl, v, vl, &next);
        if (kl == want && memcmp(k, key, kl) == 0) {
            return 1;
        }
        at = next;
    }
    return 0;
}

// A NUL-terminated copy of a UTF-8 text value without NUL (1..=max bytes), or NULL.
static char *loc_text(const uint8_t *loc, size_t n, const char *key, size_t max, size_t *out_len) {
    const uint8_t *v;
    size_t vl;
    if (!loc_get(loc, n, key, &v, &vl) || vl == 0 || vl > max || memchr(v, 0, vl) != NULL || !utf8_ok(v, vl)) {
        return NULL;
    }
    char *s = (char *)malloc(vl + 1);
    if (s != NULL) {
        memcpy(s, v, vl);
        s[vl] = 0;
        if (out_len != NULL) {
            *out_len = vl;
        }
    }
    return s;
}

static int ct_equal(const uint8_t *a, size_t an, const uint8_t *b, size_t bn) {
    if (an != bn) {
        return 0;
    }
    volatile uint8_t d = 0;
    for (size_t i = 0; i < an; i++) {
        d |= (uint8_t)(a[i] ^ b[i]);
    }
    return d == 0;
}

// ---- the keyring itself as a source (another root / backend, or older names) ---------------------

typedef struct {
    int32_t backend;
    char *root;
    size_t rl;
    char *svc;
    size_t sl;
    char *acct;
    size_t al;
} kr_loc_t;

static void kr_loc_free(kr_loc_t *k) {
    free(k->root);
    free(k->svc);
    free(k->acct);
}

static int32_t kr_loc_parse(const uint8_t *loc, size_t n, kr_loc_t *k) {
    memset(k, 0, sizeof *k);
    const uint8_t *v;
    size_t vl;
    if (!loc_get(loc, n, "backend", &v, &vl) || vl != 1 || v[0] < '0' || v[0] > '2') {
        return PION_KEYRING_E_INVALID_ARG;
    }
    k->backend = v[0] - '0';
    k->svc = loc_text(loc, n, "service", PION_KEYRING_MAX_NAME, &k->sl);
    k->acct = loc_text(loc, n, "account", PION_KEYRING_MAX_NAME, &k->al);
    if (k->backend == PION_KEYRING_BACKEND_FILE) {
        k->root = loc_text(loc, n, "root", 4096, &k->rl);
    }
    if (k->svc == NULL || k->acct == NULL || (k->backend == PION_KEYRING_BACKEND_FILE && k->root == NULL)) {
        kr_loc_free(k);
        return PION_KEYRING_E_INVALID_ARG;
    }
    return 0;
}

// Reads an entry of this keyring without ever showing UI (Apple: authentication UI refused).
static int32_t kr_read_noui(int32_t backend, const char *root, size_t rl, const char *svc, size_t sl, const char *acct,
                            size_t al, uint8_t **out, size_t *out_len) {
    if (backend == PION_KEYRING_BACKEND_APPLE_DATA_PROTECTION) {
        return dp_read(svc, sl, acct, al, NULL, 0, out, out_len, 1);
    }
#if defined(__APPLE__)
    if (backend == PION_KEYRING_BACKEND_SYSTEM) {
        int32_t rc = kc_get(svc, sl, acct, al, NULL, 0, out, out_len, 1, 0);
        if (rc == 0 && *out == NULL) {
            rc = PION_KEYRING_E_NOMEM;
        }
        return rc;
    }
#endif
    int64_t n = 0;
    int32_t st = 0;
    void *p = pion_keyring_get(backend, root, (int64_t)rl, svc, (int64_t)sl, acct, (int64_t)al, NULL, 0, &n, &st);
    if (p == NULL) {
        return st != 0 ? st : PION_KEYRING_E_INTERNAL;
    }
    *out = (uint8_t *)p;
    *out_len = (size_t)n;
    return 0;
}

// ---- POSIX: a whole small regular file, never through a final link ---------------------------------

#if !defined(_WIN32)
__attribute__((unused)) static int32_t posix_read_small(const char *path, size_t max, uint8_t **out, size_t *out_len) {
    int fd;
    do {
        fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        return errno == ELOOP ? PION_KEYRING_E_ACCESS_DENIED : map_errno(errno);
    }
    struct stat st;
    int32_t rc = 0;
    if (fstat(fd, &st) != 0) {
        rc = map_errno(errno);
    } else if (!S_ISREG(st.st_mode)) {
        rc = PION_KEYRING_E_ACCESS_DENIED;
    } else if ((uint64_t)st.st_size > max) {
        rc = PION_KEYRING_E_QUOTA_EXCEEDED;
    }
    if (rc == 0) {
        size_t n = (size_t)st.st_size;
        uint8_t *buf = (uint8_t *)malloc(n > 0 ? n : 1);
        if (buf == NULL) {
            rc = PION_KEYRING_E_NOMEM;
        } else if (pread_all(fd, buf, n) != 0) {
            rc = map_errno(errno);
            wipe_free(buf, n);
        } else {
            *out = buf;
            *out_len = n;
        }
    }
    close(fd);
    return rc;
}
#endif

// ---- Linux / BSD: Secret Service through libsecret, loaded at run time ----------------------------

#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__ANDROID__)
#include <dlfcn.h>

// libsecret's `SecretSchema` (ABI-stable since 0.7).
typedef struct {
    const char *name;
    int type; // SECRET_SCHEMA_ATTRIBUTE_STRING = 0
} ls_attr_t;
typedef struct {
    const char *name;
    int flags; // SECRET_SCHEMA_DONT_MATCH_NAME = 2
    ls_attr_t attributes[32];
    int reserved;
    void *reserved1, *reserved2, *reserved3, *reserved4, *reserved5, *reserved6, *reserved7;
} ls_schema_t;
typedef struct {
    uint32_t domain;
    int code;
    char *message;
} ls_gerror_t;

static struct {
    void *(*ht_new)(unsigned (*)(const void *), int (*)(const void *, const void *));
    int (*ht_insert)(void *, void *, void *);
    void (*ht_unref)(void *);
    unsigned (*str_hash)(const void *);
    int (*str_equal)(const void *, const void *);
    void (*error_free)(void *);
    void *(*lookup_binary)(const ls_schema_t *, void *, void *, ls_gerror_t **); // may be NULL (< 0.19)
    const char *(*value_get)(void *, size_t *);
    void (*value_unref)(void *);
    char *(*lookup_text)(const ls_schema_t *, void *, void *, ls_gerror_t **);
    void (*password_free)(char *);
    int (*clear)(const ls_schema_t *, void *, void *, ls_gerror_t **);
} g_ls;
static pthread_once_t g_ls_once = PTHREAD_ONCE_INIT;
static int g_ls_ok;

#define LS_SYM(lib, field, name)                                                                        \
    do {                                                                                                \
        void *sym_ = dlsym(lib, name);                                                                  \
        memcpy(&g_ls.field, &sym_, sizeof sym_);                                                        \
    } while (0)

// Loads glib + libsecret once and keeps them loaded (no build-time dependency).
static void ls_load_once(void) {
    void *glib = dlopen("libglib-2.0.so.0", RTLD_NOW | RTLD_LOCAL);
    void *sec = glib != NULL ? dlopen("libsecret-1.so.0", RTLD_NOW | RTLD_LOCAL) : NULL;
    if (sec == NULL) {
        return;
    }
    LS_SYM(glib, ht_new, "g_hash_table_new");
    LS_SYM(glib, ht_insert, "g_hash_table_insert");
    LS_SYM(glib, ht_unref, "g_hash_table_unref");
    LS_SYM(glib, str_hash, "g_str_hash");
    LS_SYM(glib, str_equal, "g_str_equal");
    LS_SYM(glib, error_free, "g_error_free");
    LS_SYM(sec, lookup_binary, "secret_password_lookupv_binary_sync");
    LS_SYM(sec, value_get, "secret_value_get");
    LS_SYM(sec, value_unref, "secret_value_unref");
    LS_SYM(sec, lookup_text, "secret_password_lookupv_sync");
    LS_SYM(sec, password_free, "secret_password_free");
    LS_SYM(sec, clear, "secret_password_clearv_sync");
    g_ls_ok = g_ls.ht_new != NULL && g_ls.ht_insert != NULL && g_ls.ht_unref != NULL && g_ls.str_hash != NULL &&
              g_ls.str_equal != NULL && g_ls.error_free != NULL && g_ls.lookup_text != NULL &&
              g_ls.password_free != NULL && g_ls.clear != NULL &&
              (g_ls.lookup_binary == NULL || (g_ls.value_get != NULL && g_ls.value_unref != NULL));
}

static int ls_available(void) {
    pthread_once(&g_ls_once, ls_load_once);
    return g_ls_ok;
}

// A parsed libsecret locator: `schema` (optional; absent = match items of any schema) and one
// or more `attr.<name>` string attributes (at most 32).
typedef struct {
    ls_schema_t schema;
    char *schema_name;
    char *keys[32];
    char *vals[32];
    int count;
    void *table; // GHashTable *
} ls_loc_t;

static void ls_loc_free(ls_loc_t *l) {
    if (l->table != NULL) {
        g_ls.ht_unref(l->table);
    }
    for (int i = 0; i < l->count; i++) {
        free(l->keys[i]);
        free(l->vals[i]);
    }
    free(l->schema_name);
}

static int32_t ls_loc_parse(const uint8_t *loc, size_t n, ls_loc_t *l) {
    memset(l, 0, sizeof *l);
    const uint8_t *v;
    size_t vl;
    if (loc_get(loc, n, "schema", &v, &vl)) {
        l->schema_name = loc_text(loc, n, "schema", 255, NULL);
        if (l->schema_name == NULL) {
            return PION_KEYRING_E_INVALID_ARG;
        }
    } else {
        l->schema_name = strdup("org.freedesktop.Secret.Generic");
        if (l->schema_name == NULL) {
            return PION_KEYRING_E_NOMEM;
        }
        l->schema.flags = 2; // SECRET_SCHEMA_DONT_MATCH_NAME: any item with these attributes
    }
    l->schema.name = l->schema_name;
    for (size_t at = 0; at < n;) {
        const uint8_t *k;
        size_t kl, next;
        (void)loc_walk(loc, n, at, &k, &kl, &v, &vl, &next);
        at = next;
        if (kl <= 5 || memcmp(k, "attr.", 5) != 0) {
            continue;
        }
        if (l->count == 32 || memchr(k + 5, 0, kl - 5) != NULL || !utf8_ok(k + 5, kl - 5) || memchr(v, 0, vl) != NULL ||
            !utf8_ok(v, vl)) {
            ls_loc_free(l);
            return PION_KEYRING_E_INVALID_ARG;
        }
        char *key = (char *)malloc(kl - 4);
        char *val = (char *)malloc(vl + 1);
        if (key == NULL || val == NULL) {
            free(key);
            free(val);
            ls_loc_free(l);
            return PION_KEYRING_E_NOMEM;
        }
        memcpy(key, k + 5, kl - 5);
        key[kl - 5] = 0;
        memcpy(val, v, vl);
        val[vl] = 0;
        l->keys[l->count] = key;
        l->vals[l->count] = val;
        l->schema.attributes[l->count].name = key;
        l->schema.attributes[l->count].type = 0;
        l->count++;
    }
    if (l->count == 0) {
        ls_loc_free(l);
        return PION_KEYRING_E_INVALID_ARG;
    }
    return 0;
}

// Builds the attribute table (loaded library required).
static int32_t ls_table(ls_loc_t *l) {
    l->table = g_ls.ht_new(g_ls.str_hash, g_ls.str_equal);
    if (l->table == NULL) {
        return PION_KEYRING_E_NOMEM;
    }
    for (int i = 0; i < l->count; i++) {
        g_ls.ht_insert(l->table, l->keys[i], l->vals[i]);
    }
    return 0;
}

static int32_t ls_error(ls_gerror_t *err) {
    if (err == NULL) {
        return 0;
    }
    g_last_os = err->code;
    g_ls.error_free(err);
    // No session bus, no Secret Service, a locked collection whose unlock was dismissed, ...
    return PION_KEYRING_E_BACKEND_UNAVAILABLE;
}

static int32_t ls_read(const uint8_t *loc, size_t n, uint8_t **out, size_t *out_len) {
    ls_loc_t l;
    int32_t rc = ls_loc_parse(loc, n, &l);
    if (rc != 0) {
        return rc;
    }
    if (!ls_available()) {
        ls_loc_free(&l);
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
    }
    rc = ls_table(&l);
    ls_gerror_t *err = NULL;
    if (rc == 0 && g_ls.lookup_binary != NULL) {
        void *value = g_ls.lookup_binary(&l.schema, l.table, NULL, &err);
        rc = ls_error(err);
        if (rc == 0 && value == NULL) {
            rc = PION_KEYRING_E_NOT_FOUND;
        } else if (rc == 0) {
            size_t vn = 0;
            const char *bytes = g_ls.value_get(value, &vn);
            *out = (uint8_t *)malloc(vn > 0 ? vn : 1);
            if (*out == NULL || (bytes == NULL && vn > 0)) {
                rc = *out == NULL ? PION_KEYRING_E_NOMEM : PION_KEYRING_E_INTERNAL;
            } else {
                if (vn > 0) {
                    memcpy(*out, bytes, vn);
                }
                *out_len = vn;
            }
            g_ls.value_unref(value); // libsecret keeps secret values in wiped secure memory
        }
    } else if (rc == 0) {
        char *pw = g_ls.lookup_text(&l.schema, l.table, NULL, &err);
        rc = ls_error(err);
        if (rc == 0 && pw == NULL) {
            rc = PION_KEYRING_E_NOT_FOUND;
        } else if (rc == 0) {
            size_t vn = strlen(pw);
            *out = (uint8_t *)malloc(vn > 0 ? vn : 1);
            if (*out == NULL) {
                rc = PION_KEYRING_E_NOMEM;
            } else {
                memcpy(*out, pw, vn);
                *out_len = vn;
            }
            g_ls.password_free(pw); // wipes
        }
    }
    if (rc != 0 && *out != NULL) {
        wipe_free(*out, *out_len);
        *out = NULL;
    }
    ls_loc_free(&l);
    return rc;
}

static int32_t ls_delete(const uint8_t *loc, size_t n) {
    ls_loc_t l;
    int32_t rc = ls_loc_parse(loc, n, &l);
    if (rc != 0) {
        return rc;
    }
    if (!ls_available()) {
        ls_loc_free(&l);
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
    }
    rc = ls_table(&l);
    if (rc == 0) {
        ls_gerror_t *err = NULL;
        int removed = g_ls.clear(&l.schema, l.table, NULL, &err);
        rc = ls_error(err);
        if (rc == 0) {
            rc = removed ? 1 : 0;
        }
    }
    ls_loc_free(&l);
    return rc;
}
#endif

// ---- Windows: a DPAPI-sealed blob in a file ---------------------------------------------------------

#if defined(_WIN32)
static int32_t dpapi_file_open(const uint8_t *loc, size_t n, wchar_t **wpath) {
    size_t pl = 0;
    char *path = loc_text(loc, n, "path", 4096, &pl);
    if (path == NULL) {
        return PION_KEYRING_E_INVALID_ARG;
    }
    *wpath = widen(path, pl);
    free(path);
    return *wpath == NULL ? PION_KEYRING_E_INVALID_ARG : 0;
}

static int32_t dpapi_file_read(const uint8_t *loc, size_t n, uint8_t **out, size_t *out_len) {
    wchar_t *w = NULL;
    int32_t rc = dpapi_file_open(loc, n, &w);
    if (rc != 0) {
        return rc;
    }
    const uint8_t *ent = NULL;
    size_t entl = 0;
    (void)loc_get(loc, n, "entropy", &ent, &entl);
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) {
        return last_win();
    }
    uint64_t size = 0;
    uint8_t *blob = NULL;
    if (!handle_is_plain_file(h, &size)) {
        rc = PION_KEYRING_E_ACCESS_DENIED;
    } else if (size == 0 || size > PKR_MAX_PAYLOAD) {
        rc = size == 0 ? PION_KEYRING_E_INTERNAL : PION_KEYRING_E_QUOTA_EXCEEDED;
    } else if ((blob = (uint8_t *)malloc((size_t)size)) == NULL) {
        rc = PION_KEYRING_E_NOMEM;
    } else {
        DWORD got = 0;
        if (!ReadFile(h, blob, (DWORD)size, &got, NULL) || got != (DWORD)size) {
            rc = last_win();
        }
    }
    CloseHandle(h);
    if (rc == 0) {
        if (fault_fires(2)) {
            rc = PION_KEYRING_E_INTERNAL;
        } else {
            DATA_BLOB src, e, dst;
            src.pbData = blob;
            src.cbData = (DWORD)size;
            e.pbData = (BYTE *)(uintptr_t)ent;
            e.cbData = (DWORD)entl;
            memset(&dst, 0, sizeof dst);
            if (!CryptUnprotectData(&src, NULL, entl > 0 ? &e : NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &dst)) {
                rc = PION_KEYRING_E_INTERNAL; // another user's, a wrong entropy, or not DPAPI at all
            } else {
                *out = dup_secret(dst.pbData, dst.cbData);
                *out_len = dst.cbData;
                SecureZeroMemory(dst.pbData, dst.cbData);
                LocalFree(dst.pbData);
                rc = *out == NULL ? PION_KEYRING_E_NOMEM : 0;
            }
        }
    }
    free(blob);
    return rc;
}

static int32_t dpapi_file_delete(const uint8_t *loc, size_t n) {
    wchar_t *w = NULL;
    int32_t rc = dpapi_file_open(loc, n, &w);
    if (rc != 0) {
        return rc;
    }
    rc = DeleteFileW(w) ? 1 : (GetLastError() == ERROR_FILE_NOT_FOUND ? 0 : last_win());
    free(w);
    return rc;
}
#endif

// ---- Android: an AES-GCM key under a Keystore alias, its ciphertext in a file ------------------------

#if defined(__ANDROID__)
static JavaVM *android_vm(void) {
    pthread_mutex_lock(&g_android_lock);
    JavaVM *vm = g_vm;
    pthread_mutex_unlock(&g_android_lock);
    return vm;
}

// `alias` (1..=95 bytes), `path` (absolute: `iv (12 bytes) || ciphertext || tag (16 bytes)`), `aad`
// (optional additional authenticated data).
static int32_t ak_parse(const uint8_t *loc, size_t n, char **alias, char **path) {
    *alias = loc_text(loc, n, "alias", 95, NULL);
    *path = loc_text(loc, n, "path", 4096, NULL);
    if (*alias == NULL || *path == NULL || (*path)[0] != '/') {
        free(*alias);
        free(*path);
        *alias = *path = NULL;
        return PION_KEYRING_E_INVALID_ARG;
    }
    return 0;
}

static int32_t ak_read(const uint8_t *loc, size_t n, uint8_t **out, size_t *out_len) {
    char *alias, *path;
    int32_t rc = ak_parse(loc, n, &alias, &path);
    if (rc != 0) {
        return rc;
    }
    const uint8_t *aad = NULL;
    size_t aadl = 0;
    (void)loc_get(loc, n, "aad", &aad, &aadl);
    JavaVM *vm = android_vm();
    uint8_t *blob = NULL;
    size_t bl = 0;
    if (vm == NULL) {
        rc = PION_KEYRING_E_BACKEND_UNAVAILABLE;
    } else {
        rc = posix_read_small(path, PKR_MAX_PAYLOAD, &blob, &bl);
    }
    if (rc == 0 && bl < 12 + 16) {
        rc = PION_KEYRING_E_INTERNAL;
    }
    if (rc == 0 && fault_fires(2)) {
        rc = PION_KEYRING_E_INTERNAL;
    }
    if (rc == 0) {
        jctx_t jc;
        jc.env = NULL;
        jobject ks = NULL, key = NULL;
        rc = jctx_enter(&jc, vm);
        if (rc == 0) {
            rc = ks_load(jc.env, &ks);
        }
        if (rc == 0) {
            rc = ks_get_key(jc.env, ks, alias, &key);
        }
        if (rc == 0) {
            // A wrong key, a wrong AAD or a tampered file all fail authentication: INTERNAL.
            rc = aes_gcm(jc.env, 2, key, aad, aadl, blob, 12, blob + 12, bl - 12, NULL, NULL, out, out_len);
        }
        jctx_leave(&jc);
    }
    wipe_free(blob, bl);
    free(alias);
    free(path);
    return rc;
}

// The ciphertext file goes first (once it is gone nothing can be decrypted any more), then the
// key; a failure to unlink leaves both in place.
static int32_t ak_delete(const uint8_t *loc, size_t n) {
    char *alias, *path;
    int32_t rc = ak_parse(loc, n, &alias, &path);
    if (rc != 0) {
        return rc;
    }
    JavaVM *vm = android_vm();
    if (vm == NULL) {
        rc = PION_KEYRING_E_BACKEND_UNAVAILABLE;
    } else if (unlink(path) == 0) {
        rc = 1;
    } else {
        rc = errno == ENOENT ? 0 : map_errno(errno);
    }
    if (rc >= 0) {
        jctx_t jc;
        jc.env = NULL;
        jobject ks = NULL;
        if (jctx_enter(&jc, vm) == 0 && ks_load(jc.env, &ks) == 0) {
            jobject key = NULL;
            if (ks_get_key(jc.env, ks, alias, &key) == 0) {
                ks_delete(jc.env, ks, alias);
                rc = 1;
            }
        }
        jctx_leave(&jc);
    }
    free(alias);
    free(path);
    return rc;
}
#endif

// ---- macOS keychains as two separate stores (data-protection, legacy login) -------------------------
//
// A migration must never confuse the two keychains macOS keeps: `pion_keyring_get` /
// `pion_keyring_set` of the system backend fall back to (and clean up) the login keychain, so
// using them for a migration destination could read a login-only source back as "already
// migrated", or clear the login source while overwriting. Migrations go through these
// single-store primitives instead: `dp` 1 is the data-protection keychain only (KCS_NO_DP when
// this process has none: an unentitled process, whose system store *is* the login keychain),
// `dp` 0 the file-based login keychain only. A test double with the same semantics
// (`pion_keyring_test_fake_keychain`) stands in for both on every platform.

typedef struct {
    int32_t (*read)(int dp, const char *svc, size_t sl, const char *acct, size_t al, uint8_t **out, size_t *n);
    int32_t (*write)(int dp, const char *svc, size_t sl, const char *acct, size_t al, const uint8_t *sec, size_t n,
                     int32_t policy);
    int32_t (*remove)(int dp, const char *svc, size_t sl, const char *acct, size_t al); // 1 / 0
} kcs_t;

// Test double: two tiny in-memory stores (tests only, on the calling thread).
#define FKC_SLOTS 16
typedef struct {
    int used;
    char svc[256], acct[256];
    size_t sl, al;
    uint8_t sec[512];
    size_t n;
} fkc_item_t;
#if defined(_MSC_VER) && !defined(__clang__)
static __declspec(thread) int g_fkc_mode;
static __declspec(thread) fkc_item_t (*g_fkc)[FKC_SLOTS];
#else
static _Thread_local int g_fkc_mode;
static _Thread_local fkc_item_t (*g_fkc)[FKC_SLOTS];
#endif

static fkc_item_t *fkc_find(int dp, const char *svc, size_t sl, const char *acct, size_t al) {
    for (int i = 0; i < FKC_SLOTS; i++) {
        fkc_item_t *it = &g_fkc[dp ? 1 : 0][i];
        if (it->used && it->sl == sl && it->al == al && memcmp(it->svc, svc, sl) == 0 && memcmp(it->acct, acct, al) == 0) {
            return it;
        }
    }
    return NULL;
}

static int32_t fkc_read(int dp, const char *svc, size_t sl, const char *acct, size_t al, uint8_t **out, size_t *n) {
    if (dp && g_fkc_mode == 2) {
        return KCS_NO_DP;
    }
    fkc_item_t *it = fkc_find(dp, svc, sl, acct, al);
    if (it == NULL) {
        return PION_KEYRING_E_NOT_FOUND;
    }
    *out = (uint8_t *)malloc(it->n > 0 ? it->n : 1);
    if (*out == NULL) {
        return PION_KEYRING_E_NOMEM;
    }
    memcpy(*out, it->sec, it->n);
    *n = it->n;
    return 0;
}

static int32_t fkc_write(int dp, const char *svc, size_t sl, const char *acct, size_t al, const uint8_t *sec, size_t n,
                         int32_t policy) {
    if (dp && g_fkc_mode == 2) {
        return KCS_NO_DP;
    }
    if (!dp && policy != PION_KEYRING_POLICY_DEFAULT) {
        return PION_KEYRING_E_UNSUPPORTED_POLICY;
    }
    if (!dp && fault_fires(9)) {
        return io_error(5);
    }
    if (sl > 255 || al > 255 || n > sizeof g_fkc[0][0].sec) {
        return PION_KEYRING_E_QUOTA_EXCEEDED;
    }
    fkc_item_t *it = fkc_find(dp, svc, sl, acct, al);
    if (dp && it != NULL && fault_fires(10)) {
        return io_error(5);
    }
    for (int i = 0; it == NULL && i < FKC_SLOTS; i++) {
        if (!g_fkc[dp ? 1 : 0][i].used) {
            it = &g_fkc[dp ? 1 : 0][i];
        }
    }
    if (it == NULL) {
        return PION_KEYRING_E_QUOTA_EXCEEDED;
    }
    it->used = 1;
    memcpy(it->svc, svc, sl);
    memcpy(it->acct, acct, al);
    it->sl = sl;
    it->al = al;
    memcpy(it->sec, sec, n);
    it->n = n;
    return 0;
}

static int32_t fkc_remove(int dp, const char *svc, size_t sl, const char *acct, size_t al) {
    // Armed step 8 (until disarmed): every data-protection removal reports no DP keychain.
    if (dp && (g_fkc_mode == 2 || (g_fault_step & ((int32_t)1 << 8)) != 0)) {
        return KCS_NO_DP;
    }
    fkc_item_t *it = fkc_find(dp, svc, sl, acct, al);
    if (it == NULL) {
        return 0;
    }
    memset(it, 0, sizeof *it);
    return 1;
}

static const kcs_t g_fkc_ops = {fkc_read, fkc_write, fkc_remove};

int32_t pion_keyring_test_fake_keychain(int32_t mode) {
    if (mode < 0 || mode > 2) {
        return PION_KEYRING_E_INVALID_ARG;
    }
    if (mode != 0 && g_fkc == NULL) {
        g_fkc = calloc(2, sizeof *g_fkc);
        if (g_fkc == NULL) {
            return PION_KEYRING_E_NOMEM;
        }
    } else if (g_fkc != NULL) {
        pion_keyring_secure_zero(g_fkc, 2 * sizeof *g_fkc);
        if (mode == 0) {
            free(g_fkc);
            g_fkc = NULL;
        }
    }
    g_fkc_mode = mode;
    return 0;
}

int32_t pion_keyring_test_fake_keychain_put(int32_t dp, const char *svc, int64_t sl, const char *acct, int64_t al,
                                            const uint8_t *sec, int64_t n) {
    if (g_fkc_mode == 0 || sl < 1 || al < 1 || n < 0) {
        return PION_KEYRING_E_INVALID_ARG;
    }
    int32_t rc = fkc_write(dp, svc, (size_t)sl, acct, (size_t)al, sec, (size_t)n, PION_KEYRING_POLICY_DEFAULT);
    return rc == KCS_NO_DP ? PION_KEYRING_E_BACKEND_UNAVAILABLE : rc;
}

// 1 and the secret copied into `out` (`cap` bytes, `*len`), 0 when absent.
int32_t pion_keyring_test_fake_keychain_get(int32_t dp, const char *svc, int64_t sl, const char *acct, int64_t al,
                                            uint8_t *out, int64_t cap, int64_t *len) {
    if (g_fkc_mode == 0 || sl < 1 || al < 1) {
        return PION_KEYRING_E_INVALID_ARG;
    }
    fkc_item_t *it = fkc_find(dp, svc, (size_t)sl, acct, (size_t)al);
    if (it == NULL) {
        return 0;
    }
    if ((int64_t)it->n > cap) {
        return PION_KEYRING_E_QUOTA_EXCEEDED;
    }
    memcpy(out, it->sec, it->n);
    *len = (int64_t)it->n;
    return 1;
}

#if defined(__APPLE__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static int32_t akc_read(int dp, const char *svc, size_t sl, const char *acct, size_t al, uint8_t **out, size_t *n) {
    CFStringRef cs, ca;
    int32_t rc = kc_names(svc, sl, acct, al, &cs, &ca);
    if (rc != 0) {
        return rc;
    }
    CFMutableDictionaryRef q = kc_query(cs, ca, 1);
    CFRelease(cs);
    CFRelease(ca);
    if (q == NULL) {
        return PION_KEYRING_E_NOMEM;
    }
    // Explicitly one keychain: true = data-protection only, false = the file-based ones only.
    CFDictionarySetValue(q, kSecUseDataProtectionKeychain, dp ? kCFBooleanTrue : kCFBooleanFalse);
    CFDictionarySetValue(q, kSecReturnData, kCFBooleanTrue);
    CFDictionarySetValue(q, kSecMatchLimit, kSecMatchLimitOne);
    CFDictionarySetValue(q, kSecUseAuthenticationUI, kSecUseAuthenticationUIFail);
    CFTypeRef res = NULL;
    OSStatus st = SecItemCopyMatching(q, &res);
    CFRelease(q);
    if (dp && st == errSecMissingEntitlement) {
        rc = KCS_NO_DP;
    } else if (st != errSecSuccess) {
        rc = kc_map(st);
    } else if (res == NULL || CFGetTypeID(res) != CFDataGetTypeID()) {
        rc = PION_KEYRING_E_INTERNAL;
    } else {
        CFDataRef d = (CFDataRef)res;
        size_t len = (size_t)CFDataGetLength(d);
        const uint8_t *bytes = CFDataGetBytePtr(d);
        *out = dup_secret(bytes, len);
        *n = len;
        rc = *out == NULL ? PION_KEYRING_E_NOMEM : 0;
        if (len > 0 && bytes != NULL) {
            pion_keyring_secure_zero((void *)(uintptr_t)bytes, (int64_t)len);
        }
    }
    if (res != NULL) {
        CFRelease(res);
    }
    return rc;
}

// Exactly one keychain: add, or update the existing item in place; never delete-then-add (a
// failed update leaves the previous value and is reported as it is).
static int32_t akc_write(int dp, const char *svc, size_t sl, const char *acct, size_t al, const uint8_t *sec, size_t n,
                         int32_t policy) {
    if (!dp && policy != PION_KEYRING_POLICY_DEFAULT) {
        return PION_KEYRING_E_UNSUPPORTED_POLICY; // the login keychain cannot enforce it
    }
    CFStringRef cs, ca;
    int32_t rc = kc_names(svc, sl, acct, al, &cs, &ca);
    if (rc != 0) {
        return rc;
    }
    static const uint8_t empty = 0;
    CFDataRef data = CFDataCreateWithBytesNoCopy(NULL, n > 0 ? sec : &empty, (CFIndex)n, kCFAllocatorNull);
    CFMutableDictionaryRef add = kc_query(cs, ca, 1);
    CFMutableDictionaryRef match = kc_query(cs, ca, 1);
    CFMutableDictionaryRef upd =
        CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(cs);
    CFRelease(ca);
    if (data == NULL || add == NULL || match == NULL || upd == NULL) {
        rc = PION_KEYRING_E_NOMEM;
        goto out;
    }
    CFBooleanRef which = dp ? kCFBooleanTrue : kCFBooleanFalse;
    CFDictionarySetValue(add, kSecUseDataProtectionKeychain, which);
    CFDictionarySetValue(match, kSecUseDataProtectionKeychain, which);
    CFDictionarySetValue(add, kSecUseAuthenticationUI, kSecUseAuthenticationUIFail);
    CFDictionarySetValue(match, kSecUseAuthenticationUI, kSecUseAuthenticationUIFail);
    CFDictionarySetValue(add, kSecValueData, data);
    CFDictionarySetValue(upd, kSecValueData, data);
    if (dp) {
        rc = kc_protect(add, policy);
        if (rc == 0) {
            rc = kc_protect(upd, policy);
        }
        if (rc != 0) {
            goto out;
        }
    }
    OSStatus st = SecItemAdd(add, NULL);
    if (st == errSecDuplicateItem) {
        st = SecItemUpdate(match, upd);
    }
    rc = (dp && st == errSecMissingEntitlement) ? KCS_NO_DP : kc_map(st);
out:
    if (data != NULL) {
        CFRelease(data);
    }
    if (add != NULL) {
        CFRelease(add);
    }
    if (match != NULL) {
        CFRelease(match);
    }
    if (upd != NULL) {
        CFRelease(upd);
    }
    return rc;
}

static int32_t akc_remove(int dp, const char *svc, size_t sl, const char *acct, size_t al) {
    CFStringRef cs, ca;
    int32_t rc = kc_names(svc, sl, acct, al, &cs, &ca);
    if (rc != 0) {
        return rc;
    }
    CFMutableDictionaryRef q = kc_query(cs, ca, 1);
    CFRelease(cs);
    CFRelease(ca);
    if (q == NULL) {
        return PION_KEYRING_E_NOMEM;
    }
    CFDictionarySetValue(q, kSecUseDataProtectionKeychain, dp ? kCFBooleanTrue : kCFBooleanFalse);
    CFDictionarySetValue(q, kSecUseAuthenticationUI, kSecUseAuthenticationUIFail);
    OSStatus st = SecItemDelete(q);
    CFRelease(q);
    if (dp && st == errSecMissingEntitlement) {
        return KCS_NO_DP;
    }
    return st == errSecSuccess ? 1 : st == errSecItemNotFound ? 0 : kc_map(st);
}
#pragma clang diagnostic pop

static const kcs_t g_akc_ops = {akc_read, akc_write, akc_remove};
#endif

// The two-keychain primitives in use, or NULL where there are none (not macOS, no test double).
static const kcs_t *kcs_get(void) {
    if (g_fkc_mode != 0) {
        return &g_fkc_ops;
    }
#if defined(__APPLE__) && KC_HAS_LEGACY
    return &g_akc_ops;
#else
    return NULL;
#endif
}

static int32_t kcs_status(int32_t rc) { return rc == KCS_NO_DP ? PION_KEYRING_E_BACKEND_UNAVAILABLE : rc; }

static const kcs_t *dp_ops(void) {
#if defined(__APPLE__)
    return g_fkc_mode != 0 ? &g_fkc_ops : &g_akc_ops;
#else
    return kcs_get();
#endif
}

static int dp_available(void) { return dp_ops() != NULL; }

static int32_t dp_read(const char *svc, size_t sl, const char *acct, size_t al, const char *prompt, size_t pl,
                       uint8_t **out, size_t *n, int noui) {
    if (g_fkc_mode != 0) {
        return kcs_status(g_fkc_ops.read(1, svc, sl, acct, al, out, n));
    }
#if defined(__APPLE__)
    return kc_get(svc, sl, acct, al, prompt, pl, out, n, noui, 1);
#else
    (void)prompt;
    (void)pl;
    (void)noui;
    return PION_KEYRING_E_BACKEND_UNAVAILABLE;
#endif
}

static int32_t dp_write(const char *svc, size_t sl, const char *acct, size_t al, const uint8_t *sec, size_t n,
                        int32_t policy) {
    const kcs_t *k = dp_ops();
    return k == NULL ? PION_KEYRING_E_BACKEND_UNAVAILABLE : kcs_status(k->write(1, svc, sl, acct, al, sec, n, policy));
}

static int32_t dp_remove(const char *svc, size_t sl, const char *acct, size_t al) {
    const kcs_t *k = dp_ops();
    return k == NULL ? PION_KEYRING_E_BACKEND_UNAVAILABLE : kcs_status(k->remove(1, svc, sl, acct, al));
}

static int32_t dp_exists(const char *svc, size_t sl, const char *acct, size_t al) {
#if defined(__APPLE__)
    if (g_fkc_mode == 0) {
        return kc_exists(svc, sl, acct, al, 1);
    }
#endif
    uint8_t *value = NULL;
    size_t n = 0;
    int32_t rc = dp_read(svc, sl, acct, al, NULL, 0, &value, &n, 1);
    wipe_free(value, n);
    return rc == 0 ? 1 : rc == PION_KEYRING_E_NOT_FOUND ? 0 : rc;
}

// Ordinary writes preserve the login fallback and cleanup. Mirror requires DP and uses
// the single-store write on both keychains, so a failed update cannot delete the old item.
static int32_t kc_system_set(const char *svc, size_t sl, const char *acct, size_t al,
                             const uint8_t *sec, size_t n, int32_t policy, int32_t flags, int *handled) {
    const kcs_t *k = kcs_get();
    *handled = k != NULL;
    if (k == NULL) {
        return 0;
    }
    int mirror = flags == PION_KEYRING_SET_MIRROR_LEGACY;
    int32_t (*write_store)(int, const char *, size_t, const char *, size_t, const uint8_t *, size_t, int32_t) =
        k->write;
#if defined(__APPLE__) && KC_HAS_LEGACY
    if (!mirror && k == &g_akc_ops) {
        write_store = kc_write_store;
    }
#endif
    int32_t rc = write_store(1, svc, sl, acct, al, sec, n, policy);
    if (rc == KCS_NO_DP) {
        if (!mirror && policy == PION_KEYRING_POLICY_DEFAULT) {
            return write_store(0, svc, sl, acct, al, sec, n, policy);
        }
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
    }
    if (rc != 0 || flags == PION_KEYRING_SET_KEEP_LEGACY) {
        return rc;
    }
    if (mirror) {
        return k->write(0, svc, sl, acct, al, sec, n, policy);
    }
#if defined(__APPLE__) && KC_HAS_LEGACY
    if (k == &g_akc_ops) {
        kc_cleanup_login(svc, sl, acct, al);
        return 0;
    }
#endif
    (void)k->remove(0, svc, sl, acct, al);
    return 0;
}

// The login-keychain source's names (`service`, `account`: 1..=255 bytes each here).
static int32_t login_loc(const uint8_t *loc, size_t n, char **svc, size_t *sl, char **acct, size_t *al) {
    *svc = loc_text(loc, n, "service", PION_KEYRING_MAX_NAME, sl);
    *acct = loc_text(loc, n, "account", PION_KEYRING_MAX_NAME, al);
    if (*svc == NULL || *acct == NULL) {
        free(*svc);
        free(*acct);
        *svc = *acct = NULL;
        return PION_KEYRING_E_INVALID_ARG;
    }
    return 0;
}

static int32_t login_read(const uint8_t *loc, size_t n, uint8_t **out, size_t *out_len) {
    const kcs_t *k = kcs_get();
    if (k == NULL) {
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
    }
    char *svc, *acct;
    size_t sl, al;
    int32_t rc = login_loc(loc, n, &svc, &sl, &acct, &al);
    if (rc == 0) {
        rc = k->read(0, svc, sl, acct, al, out, out_len);
        free(svc);
        free(acct);
    }
    return rc;
}

static int32_t login_remove(const uint8_t *loc, size_t n) {
    const kcs_t *k = kcs_get();
    if (k == NULL) {
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
    }
    char *svc, *acct;
    size_t sl, al;
    int32_t rc = login_loc(loc, n, &svc, &sl, &acct, &al);
    if (rc == 0) {
        rc = k->remove(0, svc, sl, acct, al);
        free(svc);
        free(acct);
    }
    return rc;
}

// 1 when the login-keychain locator names (`service`, `account`) exactly.
static int login_same_names(const uint8_t *loc, size_t n, const char *svc, size_t sl, const char *acct, size_t al) {
    char *ls, *la;
    size_t lsl, lal;
    if (login_loc(loc, n, &ls, &lsl, &la, &lal) != 0) {
        return 1; // unprovable: treat as the same item (keeps the source)
    }
    int same = lsl == sl && lal == al && memcmp(ls, svc, sl) == 0 && memcmp(la, acct, al) == 0;
    free(ls);
    free(la);
    return same;
}

// ---- the migration destination -------------------------------------------------------------------------
//
// On macOS the system destination is one keychain, never both: the data-protection keychain, or
// (an unentitled process) the login keychain. `dest_login` tells which (set by the first read).

typedef struct {
    int32_t backend;
    const char *root;
    size_t rl;
    const char *svc;
    size_t sl;
    const char *acct;
    size_t al;
    const kcs_t *kc; // non-NULL: a system destination on macOS (or the test double)
    int login;       // with `kc`: the destination is the login keychain (fixed by dest_open)
} dest_t;

// The keychain is chosen once, by the destination snapshot (`dest_open`), and every later
// write / verify / rollback goes to that one keychain only: a KCS_NO_DP then is an error,
// never a switch to the other keychain.
// The snapshot read that also locks the keychain (`login`).
static int32_t dest_open(dest_t *d, uint8_t **out, size_t *n) {
    *out = NULL;
    *n = 0;
    if (d->kc == NULL) {
        return kr_read_noui(d->backend, d->root, d->rl, d->svc, d->sl, d->acct, d->al, out, n);
    }
    int32_t rc = d->kc->read(1, d->svc, d->sl, d->acct, d->al, out, n);
    d->login = d->backend == PION_KEYRING_BACKEND_SYSTEM && rc == KCS_NO_DP;
    if (d->login) {
        rc = d->kc->read(0, d->svc, d->sl, d->acct, d->al, out, n);
    }
    return kcs_status(rc);
}

static int32_t dest_read(const dest_t *d, uint8_t **out, size_t *n) {
    *out = NULL;
    *n = 0;
    if (d->kc == NULL) {
        return kr_read_noui(d->backend, d->root, d->rl, d->svc, d->sl, d->acct, d->al, out, n);
    }
    return kcs_status(d->kc->read(d->login ? 0 : 1, d->svc, d->sl, d->acct, d->al, out, n));
}

static int32_t dest_write(const dest_t *d, const uint8_t *sec, size_t n, int32_t policy) {
    if (d->kc == NULL) {
        return pion_keyring_set(d->backend, d->root, (int64_t)d->rl, d->svc, (int64_t)d->sl, d->acct, (int64_t)d->al,
                                sec, (int64_t)n, policy, NULL, 0);
    }
    return kcs_status(d->kc->write(d->login ? 0 : 1, d->svc, d->sl, d->acct, d->al, sec, n, policy));
}

static int32_t dest_remove(const dest_t *d) {
    if (d->kc == NULL) {
        return pion_keyring_delete(d->backend, d->root, (int64_t)d->rl, d->svc, (int64_t)d->sl, d->acct,
                                   (int64_t)d->al);
    }
    return kcs_status(d->kc->remove(d->login ? 0 : 1, d->svc, d->sl, d->acct, d->al));
}

// ---- releasing a migrated source -------------------------------------------------------------------
//
// A source is removed only when (a) it is provably a different entry from the destination and
// (b) it still holds exactly the secret that was copied, checked under the source store's writer
// lock where the store has one (file backends, Android records), so a concurrent update of the
// source is never lost. Anything else keeps the source (PION_KEYRING_MIGRATED_SOURCE_KEPT).

#define KR_KEPT 100 // internal: the source stays (same entry, unprovable, or changed meanwhile)

#if !defined(_WIN32)
// Removes a plain file-backend entry only if it still holds `want`: 1 removed, 0 absent, KR_KEPT.
static int32_t file_delete_if(const char *root, size_t rl, const char *svc, size_t sl, const char *acct, size_t al,
                              const uint8_t *want, size_t wl) {
    fent_t f;
    int32_t rc = fent_open(&f, root, rl, svc, sl, acct, al, 0);
    if (rc == PION_KEYRING_E_NOT_FOUND) {
        return 0;
    }
    if (rc == 0) {
        rc = fent_lock(&f);
    }
    if (rc == 0) {
        uint8_t *cur = NULL;
        size_t cl = 0;
        int32_t r = fent_read(&f, svc, sl, acct, al, &cur, &cl);
        if (r == PION_KEYRING_E_NOT_FOUND) {
            rc = 0;
        } else if (r != 0) {
            rc = r;
        } else if (fault_fires(7) || !ct_equal(cur, cl, want, wl)) {
            rc = KR_KEPT; // rewritten since it was copied: the newer secret stays where it is
        } else {
            rc = fent_remove(&f);
        }
        wipe_free(cur, cl);
    }
    fent_close(&f);
    return rc;
}

// The identity (device, inode) of a root directory, opened no-follow like every access to it.
static int32_t root_identity(const char *root, size_t rl, uint64_t id[2]) {
    int fd = -1;
    int32_t rc = open_root(root, rl, 0, &fd);
    if (rc != 0) {
        return rc;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        rc = map_errno(errno);
    } else {
        id[0] = (uint64_t)st.st_dev;
        id[1] = (uint64_t)st.st_ino;
    }
    close(fd);
    return rc;
}
#else
static int32_t wfile_delete_if(const char *root, size_t rl, const char *svc, size_t sl, const char *acct, size_t al,
                               const uint8_t *want, size_t wl) {
    went_t f;
    int32_t rc = went_open(&f, root, rl, svc, sl, acct, al, 0);
    if (rc == PION_KEYRING_E_NOT_FOUND) {
        return 0;
    }
    if (rc == 0) {
        rc = went_lock(&f);
    }
    if (rc == 0) {
        // No sharing while it is compared and marked for deletion: nobody can replace it between.
        DWORD e = 0;
        HANDLE h = went_open_entry(&f, GENERIC_READ | GENERIC_WRITE | DELETE, 0, &e);
        if (h == INVALID_HANDLE_VALUE) {
            rc = (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? 0 : map_win(e);
        } else {
            uint64_t sz = 0;
            uint8_t *rec = NULL;
            if (!handle_is_plain_file(h, &sz)) {
                rc = PION_KEYRING_E_ACCESS_DENIED;
            } else if (sz < PKR_HEADER || sz > PKR_MAX_RECORD) {
                rc = PION_KEYRING_E_INTERNAL;
            } else if ((rec = (uint8_t *)malloc((size_t)sz)) == NULL) {
                rc = PION_KEYRING_E_NOMEM;
            } else {
                DWORD got = 0;
                size_t off = 0, pl = 0;
                uint8_t *cur = NULL;
                size_t cl = 0;
                if (!ReadFile(h, rec, (DWORD)sz, &got, NULL) || got != sz ||
                    !record_parse(rec, (size_t)sz, svc, sl, acct, al, &off, &pl)) {
                    rc = PION_KEYRING_E_INTERNAL;
                } else if ((rc = dpapi(0, rec + off, pl, f.name, &cur, &cl)) == 0) {
                    if (fault_fires(7) || !ct_equal(cur, cl, want, wl)) {
                        rc = KR_KEPT;
                    } else {
                        FILE_DISPOSITION_INFO di;
                        di.DeleteFile = TRUE;
                        rc = SetFileInformationByHandle(h, FileDispositionInfo, &di, sizeof(di)) ? 1 : last_win();
                        if (rc == 1) {
                            wipe_handle(h, sz);
                        }
                    }
                }
                wipe_free(cur, cl);
                wipe_free(rec, (size_t)sz);
            }
            CloseHandle(h);
        }
    }
    went_close(&f);
    return rc;
}

// The identity (volume serial, file index) of a root directory.
static int32_t root_identity(const char *root, size_t rl, uint64_t id[2]) {
    went_t f;
    int32_t rc = went_open(&f, root, rl, "x", 1, "x", 1, 0);
    if (rc != 0) {
        return rc;
    }
    BY_HANDLE_FILE_INFORMATION bi;
    if (!GetFileInformationByHandle(f.dir_h, &bi)) {
        rc = last_win();
    } else {
        id[0] = bi.dwVolumeSerialNumber;
        id[1] = ((uint64_t)bi.nFileIndexHigh << 32) | bi.nFileIndexLow;
    }
    went_close(&f);
    return rc;
}
#endif

#if defined(__ANDROID__)
// `android_delete` that removes the record (and its key) only if it still decrypts to `want`.
static int32_t android_delete_if(const char *svc, size_t sl, const char *acct, size_t al, const uint8_t *want,
                                 size_t wl) {
    JavaVM *vm;
    char *root = android_root(&vm);
    if (root == NULL) {
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
    }
    fent_t f;
    int32_t rc = fent_open(&f, root, strlen(root), svc, sl, acct, al, 0);
    if (rc == PION_KEYRING_E_NOT_FOUND) {
        free(root);
        return 0;
    }
    jctx_t jc;
    jc.env = NULL;
    jobject ks = NULL;
    uint8_t *p = NULL, *cur = NULL;
    size_t pl = 0, cl = 0;
    char alias[96];
    const uint8_t *iv, *ct;
    size_t ivl, ctl;
    if (rc == 0) {
        rc = fent_lock(&f);
    }
    if (rc == 0) {
        rc = fent_read(&f, svc, sl, acct, al, &p, &pl);
        if (rc == PION_KEYRING_E_NOT_FOUND) {
            rc = 0; // absent: nothing to remove
            goto out;
        }
    }
    if (rc == 0 && !payload_split(p, pl, alias, &iv, &ivl, &ct, &ctl)) {
        rc = PION_KEYRING_E_INTERNAL;
    }
    if (rc == 0) {
        rc = jctx_enter(&jc, vm);
    }
    if (rc == 0) {
        rc = ks_load(jc.env, &ks);
    }
    if (rc == 0) {
        jobject key = NULL;
        rc = ks_get_key(jc.env, ks, alias, &key);
        if (rc == 0) {
            rc = aes_gcm(jc.env, 2, key, (const uint8_t *)f.name, strlen(f.name), iv, ivl, ct, ctl, NULL, NULL, &cur,
                         &cl);
        }
    }
    if (rc == 0) {
        if (fault_fires(7) || !ct_equal(cur, cl, want, wl)) {
            rc = KR_KEPT;
        } else {
            rc = fent_remove(&f);
            if (rc == 1) {
                ks_delete(jc.env, ks, alias);
            }
        }
    }
out:
    jctx_leave(&jc);
    wipe_free(cur, cl);
    wipe_free(p, pl);
    fent_close(&f);
    free(root);
    return rc;
}
#endif

// Where the entries of (`backend`, `root`) live as files: 1 with `*froot` (malloc'd), 0 for an
// opaque platform store (Keychain, Credential Manager), negative on error.
static int32_t kr_file_root(int32_t backend, const char *root, size_t rl, char **froot, size_t *frl) {
    *froot = NULL;
    *frl = 0;
    if (backend == PION_KEYRING_BACKEND_FILE) {
        *froot = (char *)malloc(rl + 1);
        if (*froot == NULL) {
            return PION_KEYRING_E_NOMEM;
        }
        memcpy(*froot, root, rl);
        (*froot)[rl] = 0;
        *frl = rl;
        return 1;
    }
#if defined(__APPLE__) || defined(_WIN32)
    return 0;
#elif defined(__ANDROID__)
    JavaVM *vm;
    *froot = android_root(&vm);
    if (*froot == NULL) {
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
    }
    *frl = strlen(*froot);
    return 1;
#else
    int32_t st = 0;
    *froot = default_root(0, &st);
    if (*froot == NULL) {
        return st;
    }
    *frl = strlen(*froot);
    return 1;
#endif
}

// 1 when the source and destination are provably the same entry, 0 provably different, -1
// when it cannot be proven either way.
static int kr_same_entry(const kr_loc_t *k, int32_t backend, const char *root, size_t rl, const char *svc, size_t sl,
                         const char *acct, size_t al) {
    if (k->sl != sl || k->al != al || memcmp(k->svc, svc, sl) != 0 || memcmp(k->acct, acct, al) != 0) {
        return 0; // entries are keyed by (service, account) in every store
    }
    if (k->backend == PION_KEYRING_BACKEND_APPLE_DATA_PROTECTION || backend == PION_KEYRING_BACKEND_APPLE_DATA_PROTECTION) {
        // A system keyring can address the same data-protection entry.
        return k->backend != PION_KEYRING_BACKEND_FILE && backend != PION_KEYRING_BACKEND_FILE;
    }
    char *a = NULL, *b = NULL;
    size_t an = 0, bn = 0;
    int32_t ka = kr_file_root(k->backend, k->root, k->rl, &a, &an);
    int32_t kb = kr_file_root(backend, root, rl, &b, &bn);
    int same;
    if (ka < 0 || kb < 0) {
        same = -1;
    } else if (ka == 0 && kb == 0) {
        same = 1; // one opaque platform store
    } else if (ka != kb) {
        same = 0; // a platform store and a directory
    } else {
        uint64_t ia[2], ib[2];
        if (root_identity(a, an, ia) != 0 || root_identity(b, bn, ib) != 0) {
            same = -1;
        } else {
            same = ia[0] == ib[0] && ia[1] == ib[1];
        }
    }
    free(a);
    free(b);
    return same;
}

// Removes a keyring-entry source after its copy verified: 1 removed, 0 absent, KR_KEPT, or an error.
static int32_t kr_release(const kr_loc_t *k, int32_t backend, const char *root, size_t rl, const char *svc, size_t sl,
                          const char *acct, size_t al, const uint8_t *sec, size_t secl) {
    if (kr_same_entry(k, backend, root, rl, svc, sl, acct, al) != 0) {
        return KR_KEPT;
    }
    if (k->backend == PION_KEYRING_BACKEND_APPLE_DATA_PROTECTION) {
        uint8_t *cur = NULL;
        size_t cl = 0;
        int32_t rc = dp_read(k->svc, k->sl, k->acct, k->al, NULL, 0, &cur, &cl, 1);
        if (rc == 0) {
            rc = (fault_fires(7) || !ct_equal(cur, cl, sec, secl))
                     ? KR_KEPT
                     : dp_remove(k->svc, k->sl, k->acct, k->al);
        }
        wipe_free(cur, cl);
        return rc == PION_KEYRING_E_NOT_FOUND ? 0 : rc;
    }
    if (k->backend == PION_KEYRING_BACKEND_FILE) {
#if defined(_WIN32)
        return wfile_delete_if(k->root, k->rl, k->svc, k->sl, k->acct, k->al, sec, secl);
#else
        return file_delete_if(k->root, k->rl, k->svc, k->sl, k->acct, k->al, sec, secl);
#endif
    }
#if defined(__ANDROID__)
    return android_delete_if(k->svc, k->sl, k->acct, k->al, sec, secl);
#elif defined(__APPLE__) || defined(_WIN32)
    // No compare-and-delete in these stores: re-read, compare, then delete (a write landing
    // between the two is the only window).
    uint8_t *cur = NULL;
    size_t cl = 0;
    int32_t rc = kr_read_noui(k->backend, NULL, 0, k->svc, k->sl, k->acct, k->al, &cur, &cl);
    if (rc == PION_KEYRING_E_NOT_FOUND) {
        return 0;
    }
    if (rc == 0) {
        rc = (fault_fires(7) || !ct_equal(cur, cl, sec, secl))
                 ? KR_KEPT
                 : pion_keyring_delete(k->backend, NULL, 0, k->svc, (int64_t)k->sl, k->acct, (int64_t)k->al);
    }
    wipe_free(cur, cl);
    return rc;
#else
    int32_t st = 0;
    char *dr = default_root(0, &st);
    if (dr == NULL) {
        return st;
    }
    st = file_delete_if(dr, strlen(dr), k->svc, k->sl, k->acct, k->al, sec, secl);
    free(dr);
    return st;
#endif
}

// A Windows locator is exactly one record with a UTF-8 target.
static int legacy_loc_valid(int32_t source, const uint8_t *loc, int64_t len) {
    if (source != PION_KEYRING_LEGACY_WINDOWS_CREDENTIAL) {
        return loc_valid(loc, len);
    }
    const uint8_t *key, *target;
    size_t kl, tl, next;
    return loc != NULL && len >= 0 && len <= 14 + PION_KEYRING_MAX_LEGACY_TARGET &&
           loc_walk(loc, (size_t)len, 0, &key, &kl, &target, &tl, &next) &&
           next == (size_t)len && kl == 6 && memcmp(key, "target", 6) == 0 && tl > 0 && utf8_ok(target, tl);
}

#if defined(_WIN32)
static wchar_t *legacy_cred_target(const uint8_t *loc) {
    // The locator was validated before dispatch: u32 key length, "target", u32 value length.
    return widen((const char *)loc + 14, rd_le32(loc + 10));
}
#endif

// ---- dispatch ------------------------------------------------------------------------------------------

static int32_t legacy_fetch(int32_t source, const uint8_t *loc, size_t n, uint8_t **out, size_t *out_len) {
    *out = NULL;
    *out_len = 0;
    if (fault_fires(1)) {
        g_last_os = 5; // EIO
        return PION_KEYRING_E_IO;
    }
    int32_t rc;
    switch (source) {
    case PION_KEYRING_LEGACY_KEYRING: {
        kr_loc_t k;
        rc = kr_loc_parse(loc, n, &k);
        if (rc == 0) {
            rc = kr_read_noui(k.backend, k.root, k.rl, k.svc, k.sl, k.acct, k.al, out, out_len);
            if (rc == 0 && fault_fires(2)) {
                rc = PION_KEYRING_E_INTERNAL; // as a record that fails to parse
            }
            kr_loc_free(&k);
        }
        break;
    }
    case PION_KEYRING_LEGACY_LIBSECRET:
#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__ANDROID__)
        rc = ls_read(loc, n, out, out_len);
        if (rc == 0 && fault_fires(2)) {
            rc = PION_KEYRING_E_INTERNAL;
        }
#else
        rc = PION_KEYRING_E_BACKEND_UNAVAILABLE;
#endif
        break;
    case PION_KEYRING_LEGACY_DPAPI_FILE:
#if defined(_WIN32)
        rc = dpapi_file_read(loc, n, out, out_len);
#else
        rc = PION_KEYRING_E_BACKEND_UNAVAILABLE;
#endif
        break;
    case PION_KEYRING_LEGACY_MACOS_LOGIN_KEYCHAIN:
        rc = login_read(loc, n, out, out_len);
        if (rc == 0 && fault_fires(2)) {
            rc = PION_KEYRING_E_INTERNAL;
        }
        break;
    case PION_KEYRING_LEGACY_ANDROID_KEYSTORE:
#if defined(__ANDROID__)
        rc = ak_read(loc, n, out, out_len);
#else
        rc = PION_KEYRING_E_BACKEND_UNAVAILABLE;
#endif
        break;
    case PION_KEYRING_LEGACY_WINDOWS_CREDENTIAL:
#if defined(_WIN32)
    {
        wchar_t *target = legacy_cred_target(loc);
        rc = target != NULL ? cred_get_target(target, out, out_len, 0) : PION_KEYRING_E_NOMEM;
        free(target);
        break;
    }
#else
        rc = PION_KEYRING_E_BACKEND_UNAVAILABLE;
        break;
#endif
    default:
        rc = PION_KEYRING_E_INVALID_ARG;
    }
    if (rc == 0 && *out == NULL) {
        rc = PION_KEYRING_E_NOMEM;
    }
    if (rc == 0 && *out_len > PION_KEYRING_MAX_SECRET) {
        rc = PION_KEYRING_E_QUOTA_EXCEEDED;
    }
    if (rc != 0) {
        wipe_free(*out, *out_len);
        *out = NULL;
        *out_len = 0;
    }
    return rc;
}

static int32_t legacy_remove(int32_t source, const uint8_t *loc, size_t n) {
    switch (source) {
    case PION_KEYRING_LEGACY_KEYRING: {
        kr_loc_t k;
        int32_t rc = kr_loc_parse(loc, n, &k);
        if (rc == 0) {
            rc = pion_keyring_delete(k.backend, k.root, (int64_t)k.rl, k.svc, (int64_t)k.sl, k.acct, (int64_t)k.al);
            kr_loc_free(&k);
        }
        return rc;
    }
    case PION_KEYRING_LEGACY_LIBSECRET:
#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__ANDROID__)
        return ls_delete(loc, n);
#else
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
#endif
    case PION_KEYRING_LEGACY_DPAPI_FILE:
#if defined(_WIN32)
        return dpapi_file_delete(loc, n);
#else
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
#endif
    case PION_KEYRING_LEGACY_MACOS_LOGIN_KEYCHAIN:
        return login_remove(loc, n);
    case PION_KEYRING_LEGACY_ANDROID_KEYSTORE:
#if defined(__ANDROID__)
        return ak_delete(loc, n);
#else
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
#endif
    case PION_KEYRING_LEGACY_WINDOWS_CREDENTIAL:
#if defined(_WIN32)
    {
        wchar_t *target = legacy_cred_target(loc);
        int32_t rc = target != NULL ? cred_delete_target(target) : PION_KEYRING_E_NOMEM;
        free(target);
        return rc;
    }
#else
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
#endif
    default:
        return PION_KEYRING_E_INVALID_ARG;
    }
}

int32_t pion_keyring_legacy_available(int32_t source) {
    switch (source) {
    case PION_KEYRING_LEGACY_KEYRING:
        return 0;
    case PION_KEYRING_LEGACY_LIBSECRET:
#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__ANDROID__)
        return ls_available() ? 0 : PION_KEYRING_E_BACKEND_UNAVAILABLE;
#else
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
#endif
    case PION_KEYRING_LEGACY_WINDOWS_CREDENTIAL:
    case PION_KEYRING_LEGACY_DPAPI_FILE:
#if defined(_WIN32)
        return 0;
#else
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
#endif
    case PION_KEYRING_LEGACY_MACOS_LOGIN_KEYCHAIN:
        return kcs_get() != NULL ? 0 : PION_KEYRING_E_BACKEND_UNAVAILABLE;
    case PION_KEYRING_LEGACY_ANDROID_KEYSTORE:
#if defined(__ANDROID__)
        return android_vm() != NULL ? 0 : PION_KEYRING_E_BACKEND_UNAVAILABLE;
#else
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
#endif
    default:
        return PION_KEYRING_E_INVALID_ARG;
    }
}

void *pion_keyring_legacy_read(int32_t source, const uint8_t *loc, int64_t loc_len, int64_t *out_len,
                               int32_t *out_status) {
    set64(out_len, 0);
    if (out_len == NULL || out_status == NULL) {
        set32(out_status, PION_KEYRING_E_INVALID_ARG);
        return NULL;
    }
    if (!legacy_loc_valid(source, loc, loc_len)) {
        *out_status = PION_KEYRING_E_INVALID_ARG;
        return NULL;
    }
    uint8_t *out = NULL;
    size_t n = 0;
    int32_t rc = legacy_fetch(source, loc, (size_t)loc_len, &out, &n);
    *out_status = rc;
    if (rc != 0) {
        return NULL;
    }
    *out_len = (int64_t)n;
    return out;
}

int32_t pion_keyring_legacy_delete(int32_t source, const uint8_t *loc, int64_t loc_len) {
    if (!legacy_loc_valid(source, loc, loc_len)) {
        return PION_KEYRING_E_INVALID_ARG;
    }
    return legacy_remove(source, loc, (size_t)loc_len);
}

// Test visibility: restore attempts of the last rollback on this thread.
#if defined(_MSC_VER) && !defined(__clang__)
static __declspec(thread) int32_t g_restore_attempts;
#else
static _Thread_local int32_t g_restore_attempts;
#endif

int32_t pion_keyring_test_restore_attempts(void) { return g_restore_attempts; }

// Puts the destination back the way it was: `prev` (its value before the call) or nothing.
// Up to 3 attempts; 0 when the destination is back, else the last failure (never swallowed:
// the caller reports PION_KEYRING_E_ROLLBACK_FAILED). An armed fault 6 fails every attempt.
static int32_t dest_restore(const dest_t *d, int32_t policy, const uint8_t *prev, size_t prevl, int had_prev) {
    int fail_all = fault_fires(6);
    int32_t rc = PION_KEYRING_E_INTERNAL;
    g_restore_attempts = 0;
    for (int attempt = 0; attempt < 3; attempt++) {
        g_restore_attempts++;
        if (fail_all) {
            g_last_os = 28; // ENOSPC
            rc = PION_KEYRING_E_IO;
            continue;
        }
        rc = had_prev ? dest_write(d, prev, prevl, policy) : dest_remove(d);
        if (rc >= 0) {
            return 0;
        }
    }
    return rc;
}

int32_t pion_keyring_migrate(int32_t source, const uint8_t *loc, int64_t loc_len, int32_t backend, const char *root,
                             int64_t root_len, const char *service, int64_t service_len, const char *account,
                             int64_t account_len, int32_t policy, int32_t flags) {
    int32_t rc = check_args(backend, root, root_len, service, service_len, account, account_len);
    if (rc != 0) {
        return rc;
    }
    if ((flags & ~(PION_KEYRING_MIGRATE_DELETE_SOURCE | PION_KEYRING_MIGRATE_OVERWRITE)) != 0 ||
        !legacy_loc_valid(source, loc, loc_len) || !policy_known(policy)) {
        return PION_KEYRING_E_INVALID_ARG;
    }
    if (source == PION_KEYRING_LEGACY_WINDOWS_CREDENTIAL) {
#if defined(_WIN32)
        if (backend == PION_KEYRING_BACKEND_SYSTEM) {
            wchar_t *from = legacy_cred_target(loc);
            wchar_t *to = cred_target(service, (size_t)service_len, account, (size_t)account_len);
            if (from == NULL || to == NULL) {
                free(from);
                free(to);
                return PION_KEYRING_E_NOMEM;
            }
            // Credential Manager target names are case-insensitive.
            int cmp = CompareStringOrdinal(from, -1, to, -1, TRUE);
            rc = cmp == 0 ? last_win() : 0;
            free(from);
            free(to);
            if (cmp == 0 || cmp == CSTR_EQUAL) {
                return rc != 0 ? rc : PION_KEYRING_E_INVALID_ARG;
            }
        }
#else
        return PION_KEYRING_E_BACKEND_UNAVAILABLE;
#endif
    }
    // A migration reads its result back to verify it: a policy that needs a person for every
    // read cannot be verified without UI, so it is refused rather than written unverified.
    if (policy != PION_KEYRING_POLICY_DEFAULT && policy != PION_KEYRING_POLICY_WHEN_UNLOCKED_THIS_DEVICE_ONLY) {
        return PION_KEYRING_E_UNSUPPORTED_POLICY;
    }
    rc = pion_keyring_policy_status(backend, policy);
    if (rc != 0) {
        return rc;
    }
    size_t n = (size_t)loc_len, sl = (size_t)service_len, al = (size_t)account_len;
    size_t rl = backend == PION_KEYRING_BACKEND_FILE ? (size_t)root_len : 0;
    if (source == PION_KEYRING_LEGACY_KEYRING) {
        kr_loc_t k;
        rc = kr_loc_parse(loc, n, &k);
        if (rc != 0) {
            return rc;
        }
        // The very same entry as source and destination would be "migrated" onto itself: refused.
        // (Two spellings of one root are recognized by directory identity before any removal
        // and keep the source, below.)
        int same = k.backend == backend && k.sl == sl && k.al == al && memcmp(k.svc, service, sl) == 0 &&
                   memcmp(k.acct, account, al) == 0 &&
                   (backend != PION_KEYRING_BACKEND_FILE || (k.rl == rl && memcmp(k.root, root, rl) == 0));
        kr_loc_free(&k);
        if (same) {
            return PION_KEYRING_E_INVALID_ARG;
        }
    }

    // 1-2. Read and decode the legacy credential (never modified).
    uint8_t *sec = NULL;
    size_t secl = 0;
    rc = legacy_fetch(source, loc, n, &sec, &secl);
    if (rc != 0) {
        return rc;
    }

    // The destination as it is now (restored on any later failure). On macOS a system
    // destination is exactly one keychain (see `dest_t`).
    dest_t d;
    d.backend = backend;
    d.root = root;
    d.rl = rl;
    d.svc = service;
    d.sl = sl;
    d.acct = account;
    d.al = al;
    d.kc = backend == PION_KEYRING_BACKEND_APPLE_DATA_PROTECTION ? dp_ops()
           : backend == PION_KEYRING_BACKEND_SYSTEM                ? kcs_get()
                                                                  : NULL;
    d.login = 0;
    uint8_t *prev = NULL;
    size_t prevl = 0;
    int had_prev = 0;
    int32_t pr = dest_open(&d, &prev, &prevl);
    if (pr == 0) {
        had_prev = 1;
    } else if (pr != PION_KEYRING_E_NOT_FOUND) {
        wipe_free(sec, secl);
        return pr;
    }
    int already = had_prev && ct_equal(prev, prevl, sec, secl);
    if (had_prev && !already && (flags & PION_KEYRING_MIGRATE_OVERWRITE) == 0) {
        wipe_free(sec, secl);
        wipe_free(prev, prevl);
        return PION_KEYRING_E_ALREADY_EXISTS;
    }

    // 3. Write the new entry (an identical one is left as it is).
    if (!already) {
        if (fault_fires(3)) {
            g_last_os = 28; // ENOSPC
            rc = PION_KEYRING_E_IO;
        } else {
            rc = dest_write(&d, sec, secl, policy);
        }
        if (rc != 0) {
            // writes replace atomically: on failure the destination still holds what it held.
            wipe_free(sec, secl);
            wipe_free(prev, prevl);
            return rc;
        }
    }

    // 4. Verify: read the destination back and compare.
    uint8_t *back = NULL;
    size_t backl = 0;
    rc = dest_read(&d, &back, &backl);
    if (fault_fires(4) || (rc == 0 && !ct_equal(back, backl, sec, secl))) {
        rc = PION_KEYRING_E_VERIFY_FAILED;
    }
    wipe_free(back, backl);
    if (rc != 0) {
        if (rc == PION_KEYRING_E_NOT_FOUND) {
            rc = PION_KEYRING_E_VERIFY_FAILED;
        }
        if (!already && dest_restore(&d, policy, prev, prevl, had_prev) != 0) {
            // The source is still intact, but the destination could not be put back: it may hold
            // the copied secret instead of its previous value (or a new entry was left behind).
            rc = PION_KEYRING_E_ROLLBACK_FAILED;
        }
        wipe_free(sec, secl);
        wipe_free(prev, prevl);
        return rc;
    }
    wipe_free(prev, prevl);

    // 5. Only a verified copy lets the legacy credential go, and only if it is not the
    // destination itself and still holds the secret that was copied (a newer value stays).
    int32_t result = PION_KEYRING_MIGRATED;
    if ((flags & PION_KEYRING_MIGRATE_DELETE_SOURCE) != 0) {
        int32_t dr;
        if (g_release_hook != NULL) {
            void (*fn)(void *) = g_release_hook;
            g_release_hook = NULL; // one-shot
            fn(g_release_hook_arg);
        }
        if (fault_fires(5)) {
            dr = PION_KEYRING_E_IO;
        } else if (source == PION_KEYRING_LEGACY_KEYRING) {
            kr_loc_t k;
            dr = kr_loc_parse(loc, n, &k);
            if (dr == 0) {
                dr = kr_release(&k, backend, root, rl, service, sl, account, al, sec, secl);
                kr_loc_free(&k);
            }
        } else if (source == PION_KEYRING_LEGACY_MACOS_LOGIN_KEYCHAIN && d.kc != NULL && d.login &&
                   login_same_names(loc, n, service, sl, account, al)) {
            // The destination *is* the login keychain (no data-protection keychain in this
            // process) and the names match: one item. It stays.
            dr = KR_KEPT;
        } else {
            // These stores have no compare-and-delete: re-read and compare right before removing.
            uint8_t *cur = NULL;
            size_t cl = 0;
            dr = legacy_fetch(source, loc, n, &cur, &cl);
            if (dr == PION_KEYRING_E_NOT_FOUND) {
                dr = 0;
            } else if (dr == 0) {
                dr = (fault_fires(7) || !ct_equal(cur, cl, sec, secl)) ? KR_KEPT : legacy_remove(source, loc, n);
            }
            wipe_free(cur, cl);
        }
        result = dr == KR_KEPT ? PION_KEYRING_MIGRATED_SOURCE_KEPT
                 : dr >= 0     ? PION_KEYRING_MIGRATED_SOURCE_REMOVED
                               : PION_KEYRING_MIGRATED_SOURCE_NOT_REMOVED;
    }
    wipe_free(sec, secl);
    return result;
}
