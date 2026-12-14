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

static int32_t cred_get(const char *svc, size_t sl, const char *acct, size_t al, uint8_t **out, size_t *out_len,
                        int probe) {
    wchar_t *target = cred_target(svc, sl, acct, al);
    if (target == NULL) {
        return PION_KEYRING_E_NOMEM;
    }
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
    free(target);
    return rc;
}

static int32_t cred_delete(const char *svc, size_t sl, const char *acct, size_t al) {
    wchar_t *target = cred_target(svc, sl, acct, al);
    if (target == NULL) {
        return PION_KEYRING_E_NOMEM;
    }
    int32_t rc = 1;
    if (!CredDeleteW(target, CRED_TYPE_GENERIC, 0)) {
        rc = GetLastError() == ERROR_NOT_FOUND ? 0 : last_win();
    }
    free(target);
    return rc;
}

#endif // _WIN32

// =============================================================================================
// 4. Apple: Security.framework keychain
// =============================================================================================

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

static int32_t kc_set(const char *svc, size_t sl, const char *acct, size_t al, const uint8_t *sec, size_t n,
                      int32_t policy) {
    CFStringRef cs, ca;
    int32_t rc = kc_names(svc, sl, acct, al, &cs, &ca);
    if (rc != 0) {
        return rc;
    }
    // No copy of the secret on our side: CF borrows the caller's bytes for this call.
    static const uint8_t empty = 0;
    CFDataRef data = CFDataCreateWithBytesNoCopy(NULL, n > 0 ? sec : &empty, (CFIndex)n, kCFAllocatorNull);
    if (data == NULL) {
        CFRelease(cs);
        CFRelease(ca);
        return PION_KEYRING_E_NOMEM;
    }
    int32_t prot = 0;
    OSStatus st;
#if KC_HAS_LEGACY
    st = kc_dp_missing() ? errSecMissingEntitlement : kc_dp_note(kc_put(cs, ca, data, policy, 1, &prot));
#else
    st = kc_put(cs, ca, data, policy, 1, &prot);
#endif
    if (prot != 0) {
        rc = prot;
    } else if (st == errSecSuccess) {
#if KC_HAS_LEGACY
        (void)kc_delete_store(cs, ca, 0); // drop a stale login-keychain copy
#endif
        rc = 0;
    }
#if KC_HAS_LEGACY
    else if (st == errSecMissingEntitlement && policy == PION_KEYRING_POLICY_DEFAULT) {
        // Unentitled process: the login keychain (encrypted, per-user, never synced) is the
        // platform store for DEFAULT. Stronger policies are not downgraded to it.
        st = kc_put(cs, ca, data, policy, 0, &prot);
        rc = kc_map(st);
    }
#endif
    else {
        rc = kc_map(st);
    }
    CFRelease(data);
    CFRelease(cs);
    CFRelease(ca);
    return rc;
}

static OSStatus kc_copy(CFStringRef cs, CFStringRef ca, int dp, int want_data, CFStringRef prompt, CFTypeRef *res) {
    CFMutableDictionaryRef q = kc_query(cs, ca, dp);
    if (q == NULL) {
        return errSecAllocate;
    }
    CFDictionarySetValue(q, kSecMatchLimit, kSecMatchLimitOne);
    if (want_data) {
        CFDictionarySetValue(q, kSecReturnData, kCFBooleanTrue);
        if (prompt != NULL) {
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
    OSStatus st = kc_copy(cs, ca, 1, want_data, prompt, res);
#endif
    return st;
}

static int32_t kc_get(const char *svc, size_t sl, const char *acct, size_t al, const char *prompt, size_t pl,
                      uint8_t **out, size_t *out_len) {
    CFStringRef cs, ca, cp = NULL;
    int32_t rc = kc_names(svc, sl, acct, al, &cs, &ca);
    if (rc != 0) {
        return rc;
    }
    if (pl > 0) {
        cp = cf_str(prompt, pl);
    }
    CFTypeRef res = NULL;
    OSStatus st = kc_lookup(cs, ca, 1, cp, &res);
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

static int32_t kc_exists(const char *svc, size_t sl, const char *acct, size_t al) {
    CFStringRef cs, ca;
    int32_t rc = kc_names(svc, sl, acct, al, &cs, &ca);
    if (rc != 0) {
        return rc;
    }
    CFTypeRef res = NULL;
    OSStatus st = kc_lookup(cs, ca, 0, NULL, &res);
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
static int32_t aes_gcm(JNIEnv *env, int mode, jobject key, const char *aad, const uint8_t *iv, size_t ivl,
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
    jmethodID upd = (*env)->GetMethodID(env, cc, "updateAAD", "([B)V");
    JCHECK(env, upd);
    jbyteArray jaad = jbytes(env, (const uint8_t *)aad, strlen(aad));
    JCHECK(env, jaad);
    (*env)->CallVoidMethod(env, cipher, upd, jaad);
    JCHECK(env, cipher);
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
        rc = aes_gcm(jc.env, 1, key, f.name, NULL, 0, sec, n, iv, &ivl, &ct, &ctl);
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
                rc = aes_gcm(jc.env, 2, key, f.name, iv, ivl, ct, ctl, NULL, NULL, out, out_len);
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

int32_t pion_keyring_policy_status(int32_t backend, int32_t policy) {
    if (!policy_known(policy)) {
        return PION_KEYRING_E_INVALID_ARG;
    }
    if (backend == PION_KEYRING_BACKEND_FILE) {
        return policy == PION_KEYRING_POLICY_DEFAULT ? 0 : PION_KEYRING_E_UNSUPPORTED_POLICY;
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
    } else if (backend != PION_KEYRING_BACKEND_SYSTEM) {
        return PION_KEYRING_E_INVALID_ARG;
    }
    if (!name_ok(svc, sl) || !name_ok(acct, al)) {
        return PION_KEYRING_E_INVALID_ARG;
    }
    return 0;
}

int32_t pion_keyring_set(int32_t backend, const char *root, int64_t root_len, const char *service, int64_t service_len,
                         const char *account, int64_t account_len, const uint8_t *secret, int64_t secret_len,
                         int32_t policy, const char *prompt, int64_t prompt_len) {
    int32_t rc = check_args(backend, root, root_len, service, service_len, account, account_len);
    if (rc != 0) {
        return rc;
    }
    if (secret_len < 0 || (secret == NULL && secret_len > 0) || !prompt_ok(prompt, prompt_len)) {
        return PION_KEYRING_E_INVALID_ARG;
    }
    if (secret_len > PION_KEYRING_MAX_SECRET) {
        return PION_KEYRING_E_QUOTA_EXCEEDED;
    }
    rc = pion_keyring_policy_status(backend, policy);
    if (rc != 0) {
        return rc;
    }
    static const uint8_t empty = 0;
    const uint8_t *sec = secret_len > 0 ? secret : &empty;
    size_t sl = (size_t)service_len, al = (size_t)account_len, n = (size_t)secret_len;
    if (backend == PION_KEYRING_BACKEND_FILE) {
#if defined(_WIN32)
        return wfile_set(root, (size_t)root_len, service, sl, account, al, sec, n);
#else
        return file_set(root, (size_t)root_len, service, sl, account, al, sec, n);
#endif
    }
#if defined(__APPLE__)
    return kc_set(service, sl, account, al, sec, n, policy);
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
    } else {
#if defined(__APPLE__)
        rc = kc_get(service, sl, account, al, prompt, (size_t)prompt_len, &out, &n);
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
#if defined(__APPLE__)
    return kc_exists(service, sl, account, al);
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
