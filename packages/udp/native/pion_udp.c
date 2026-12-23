// Cross-platform C11 FFI bridge for QUIC-grade UDP sockets.
//
// Behaviour follows the `quinn-udp` / `noq-udp` family of QUIC datapaths: ECN via IP_TOS /
// IPV6_TCLASS control messages, a process-wide DSCP above the ECN bits, destination address and
// interface reporting (IP_PKTINFO / IP_RECVDSTADDR / IPV6_PKTINFO), explicit source addresses,
// disabled fragmentation (IP_PMTUDISC_PROBE / IP_DONTFRAG / IPV6_DONTFRAG), Linux GSO (UDP_SEGMENT)
// with the EIO/EINVAL downgrade, GRO (UDP_GRO, 64 segments), `recvmmsg`/`sendmmsg`, the
// `sendmsg` EINVAL latch for kernels that reject IP_TOS, Apple `sendmsg_x`/`recvmsg_x` resolved at
// run time, and Windows `WSASendMsg`/`WSARecvMsg` with USO/URO and ICMP-reset suppression.
//
// Handle safety: handles are `generation << 16 | (slot + 1)`; each slot carries one atomic word
// `generation << 17 | closing << 16 | inflight` so the hot path validates and pins a handle with a
// single compare-and-swap. `close` sets `closing`, wakes pollers, waits on the table condition
// variable (under `g_table_lock`) until `inflight` drains, then closes the descriptor.

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__)
#ifndef __APPLE_USE_RFC_3542
#define __APPLE_USE_RFC_3542
#endif
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#endif
#if (defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) || defined(__DragonFly__)) && \
    !defined(__BSD_VISIBLE)
#define __BSD_VISIBLE 1
#endif

#include "pion_udp.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#define PION_UDP_APPLE 1
#endif
#if defined(__linux__)
#define PION_UDP_LINUX 1
#endif
#if defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#define PION_UDP_BSD 1
#endif
#if defined(__sun)
#define PION_UDP_SOLARISH 1
#endif

// ---------------------------------------------------------------------------------------------
// Platform layer: locks, atomics, sockets
// ---------------------------------------------------------------------------------------------

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <mstcpip.h>
#include <windows.h>

typedef SOCKET pion_udp_fd_t;
#define PION_UDP_BAD_FD INVALID_SOCKET
typedef SRWLOCK pion_udp_lock_t;
typedef CONDITION_VARIABLE pion_udp_cond_t;
#define PION_UDP_LOCK_INIT SRWLOCK_INIT
#define PION_UDP_COND_INIT CONDITION_VARIABLE_INIT
static void pion_udp_lock(pion_udp_lock_t *l) { AcquireSRWLockExclusive(l); }
static void pion_udp_unlock(pion_udp_lock_t *l) { ReleaseSRWLockExclusive(l); }
static void pion_udp_cond_wait(pion_udp_cond_t *c, pion_udp_lock_t *l) {
    SleepConditionVariableSRW(c, l, INFINITE, 0);
}
static void pion_udp_cond_broadcast(pion_udp_cond_t *c) { WakeAllConditionVariable(c); }

#ifndef IP_ECN
#define IP_ECN 50
#endif
#ifndef IPV6_ECN
#define IPV6_ECN 50
#endif
#ifndef IP_RECVECN
#define IP_RECVECN 50
#endif
#ifndef IPV6_RECVECN
#define IPV6_RECVECN 50
#endif
#ifndef UDP_SEND_MSG_SIZE
#define UDP_SEND_MSG_SIZE 2
#endif
#ifndef UDP_RECV_MAX_COALESCED_SIZE
#define UDP_RECV_MAX_COALESCED_SIZE 3
#endif
#ifndef UDP_COALESCED_INFO
#define UDP_COALESCED_INFO 3
#endif
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#ifndef SIO_UDP_NETRESET
#define SIO_UDP_NETRESET _WSAIOW(IOC_VENDOR, 15)
#endif
#ifndef IP_DONTFRAGMENT
#define IP_DONTFRAGMENT 14
#endif
#ifndef IPV6_DONTFRAG
#define IPV6_DONTFRAG 14
#endif

#else // POSIX

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/udp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#if defined(PION_UDP_LINUX)
#include <sys/utsname.h>
#endif
#if defined(PION_UDP_APPLE)
#include <dlfcn.h>
#endif

// Never raise SIGPIPE from a send after shutdown (Apple sets SO_NOSIGPIPE on the socket).
#if defined(MSG_NOSIGNAL)
#define PION_UDP_SEND_FLAGS MSG_NOSIGNAL
#else
#define PION_UDP_SEND_FLAGS 0
#endif

typedef int pion_udp_fd_t;
#define PION_UDP_BAD_FD (-1)
typedef pthread_mutex_t pion_udp_lock_t;
typedef pthread_cond_t pion_udp_cond_t;
#define PION_UDP_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define PION_UDP_COND_INIT PTHREAD_COND_INITIALIZER
static void pion_udp_lock(pion_udp_lock_t *l) { pthread_mutex_lock(l); }
static void pion_udp_unlock(pion_udp_lock_t *l) { pthread_mutex_unlock(l); }
static void pion_udp_cond_wait(pion_udp_cond_t *c, pion_udp_lock_t *l) { pthread_cond_wait(c, l); }
static void pion_udp_cond_broadcast(pion_udp_cond_t *c) { pthread_cond_broadcast(c); }

#if defined(PION_UDP_LINUX)
#ifndef SOL_UDP
#define SOL_UDP 17
#endif
#ifndef UDP_SEGMENT
#define UDP_SEGMENT 103
#endif
#ifndef UDP_GRO
#define UDP_GRO 104
#endif
#ifndef IP_PMTUDISC_PROBE
#define IP_PMTUDISC_PROBE 3
#endif
#ifndef IPV6_PMTUDISC_PROBE
#define IPV6_PMTUDISC_PROBE 3
#endif
#endif

#endif // _WIN32

#if defined(_MSC_VER) && !defined(__clang__)
static uint64_t a_load64(volatile uint64_t *p) {
    return (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)p, 0, 0);
}
static void a_store64(volatile uint64_t *p, uint64_t v) {
    InterlockedExchange64((volatile LONG64 *)p, (LONG64)v);
}
static int a_cas64(volatile uint64_t *p, uint64_t *expected, uint64_t desired) {
    LONG64 prev = InterlockedCompareExchange64((volatile LONG64 *)p, (LONG64)desired, (LONG64)*expected);
    if ((uint64_t)prev == *expected) {
        return 1;
    }
    *expected = (uint64_t)prev;
    return 0;
}
static uint64_t a_fetch_sub64(volatile uint64_t *p, uint64_t v) {
    return (uint64_t)InterlockedExchangeAdd64((volatile LONG64 *)p, -(LONG64)v);
}
static int32_t a_load32(volatile int32_t *p) {
    return (int32_t)InterlockedCompareExchange((volatile LONG *)p, 0, 0);
}
static void a_store32(volatile int32_t *p, int32_t v) {
    InterlockedExchange((volatile LONG *)p, (LONG)v);
}
#else
static uint64_t a_load64(volatile uint64_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static void a_store64(volatile uint64_t *p, uint64_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static int a_cas64(volatile uint64_t *p, uint64_t *expected, uint64_t desired) {
    return __atomic_compare_exchange_n(p, expected, desired, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static uint64_t a_fetch_sub64(volatile uint64_t *p, uint64_t v) {
    return __atomic_fetch_sub(p, v, __ATOMIC_ACQ_REL);
}
static int32_t a_load32(volatile int32_t *p) { return __atomic_load_n(p, __ATOMIC_RELAXED); }
static void a_store32(volatile int32_t *p, int32_t v) { __atomic_store_n(p, v, __ATOMIC_RELAXED); }
#endif

// ---------------------------------------------------------------------------------------------
// Handle table
// ---------------------------------------------------------------------------------------------

#define PION_UDP_MAX_SOCKETS  4096u
#define PION_UDP_MAX_GEN      (((uint64_t)1u << 47) - 1u)
#define PION_UDP_ST_CLOSING   ((uint64_t)1u << 16)
#define PION_UDP_ST_INFLIGHT  ((uint64_t)0xFFFFu)
#define PION_UDP_ST_GEN_SHIFT 17

// Control message buffer per datagram (quinn/noq use 96 on Unix, 128 on Windows).
#if defined(_WIN32)
#define PION_UDP_CMSG_LEN 128
#else
#define PION_UDP_CMSG_LEN 96
#endif

typedef struct pion_udp_slot {
    volatile uint64_t state;        // generation << 17 | closing << 16 | inflight
    pion_udp_fd_t fd;
    int32_t family;                 // AF_INET / AF_INET6 of the bound socket
    int32_t only_v6;
    int32_t gro_segments;
    int32_t may_fragment;
    int32_t encode_src_ip;          // FreeBSD: IPv4 source only when bound to INADDR_ANY
    volatile int32_t max_gso_segments;
    volatile int32_t sendmsg_einval;
    volatile int32_t apple_fast;
    int32_t ecn_v4_enabled;         // Windows
    int32_t ecn_v6_enabled;         // Windows
    int32_t pktinfo_v4_enabled;     // Windows
    int32_t pktinfo_v6_enabled;     // Windows
    uint64_t gen;                   // last generation handed out (g_table_lock)
    uint8_t in_use;                 // g_table_lock
    uint8_t retired;                // g_table_lock
} pion_udp_slot_t;

static pion_udp_lock_t g_table_lock = PION_UDP_LOCK_INIT;
static pion_udp_cond_t g_table_cond = PION_UDP_COND_INIT;
static pion_udp_slot_t g_slots[PION_UDP_MAX_SOCKETS];
static volatile int32_t g_dscp = 0;

static int64_t encode_handle(uint32_t slot, uint64_t gen) {
    return (int64_t)((gen << 16) | (uint64_t)(slot + 1u));
}

static int decode_handle(int64_t h, uint32_t *out_slot, uint64_t *out_gen) {
    if (h <= 0) {
        return 0;
    }
    uint64_t u = (uint64_t)h;
    uint32_t raw_slot = (uint32_t)(u & 0xFFFFu);
    uint64_t gen = u >> 16;
    if (raw_slot == 0 || raw_slot > PION_UDP_MAX_SOCKETS || gen == 0 || gen > PION_UDP_MAX_GEN) {
        return 0;
    }
    *out_slot = raw_slot - 1u;
    *out_gen = gen;
    return 1;
}

// Pins a live handle (one CAS). Returns NULL for forged, stale, closing or saturated handles.
static pion_udp_slot_t *acquire(int64_t h) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (!decode_handle(h, &idx, &gen)) {
        return NULL;
    }
    pion_udp_slot_t *s = &g_slots[idx];
    uint64_t st = a_load64(&s->state);
    for (;;) {
        if ((st >> PION_UDP_ST_GEN_SHIFT) != gen ||
            (st & PION_UDP_ST_CLOSING) != 0 ||
            (st & PION_UDP_ST_INFLIGHT) == PION_UDP_ST_INFLIGHT) {
            return NULL;
        }
        if (a_cas64(&s->state, &st, st + 1u)) {
            return s;
        }
    }
}

static void release(pion_udp_slot_t *s) {
    uint64_t prev = a_fetch_sub64(&s->state, 1u);
    if ((prev & PION_UDP_ST_CLOSING) != 0 && (prev & PION_UDP_ST_INFLIGHT) == 1u) {
        // The closer checks `inflight` under g_table_lock before waiting, so broadcasting under
        // the same lock after the decrement cannot lose the wakeup.
        pion_udp_lock(&g_table_lock);
        pion_udp_cond_broadcast(&g_table_cond);
        pion_udp_unlock(&g_table_lock);
    }
}

static int slot_closing(pion_udp_slot_t *s) {
    return (a_load64(&s->state) & PION_UDP_ST_CLOSING) != 0;
}

// ---------------------------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------------------------

#if defined(_WIN32)
static int last_error(void) { return WSAGetLastError(); }
static int is_would_block(int e) { return e == WSAEWOULDBLOCK; }
static int is_interrupted(int e) { return e == WSAEINTR; }
static int is_unsupported(int e) { return e == WSAEOPNOTSUPP || e == WSAENOPROTOOPT || e == WSAEINVAL; }
#else
static int last_error(void) { return errno; }
static int is_would_block(int e) { return e == EAGAIN || e == EWOULDBLOCK; }
static int is_interrupted(int e) { return e == EINTR; }
static int is_unsupported(int e) {
    return e == ENOPROTOOPT || e == EOPNOTSUPP;
}
#endif

static int32_t os_status(int e) {
    if (is_would_block(e)) {
        return PION_UDP_E_WOULD_BLOCK;
    }
    if (e <= 0 || e > INT32_MAX + PION_UDP_E_OS_BASE) {
        return PION_UDP_E_OS_BASE;
    }
    return PION_UDP_E_OS_BASE - (int32_t)e;
}

// ---------------------------------------------------------------------------------------------
// Address helpers
// ---------------------------------------------------------------------------------------------

static void put_be64(uint8_t *out, uint64_t v) {
    for (int i = 7; i >= 0; i--) {
        out[i] = (uint8_t)(v & 0xFFu);
        v >>= 8;
    }
}

static uint64_t get_be64(const uint8_t *in) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v = (v << 8) | in[i];
    }
    return v;
}

static int is_v4_mapped(int64_t hi, int64_t lo) {
    return hi == 0 && (((uint64_t)lo) >> 32) == 0xFFFFu;
}

static int make_sockaddr(
    int32_t family,
    int64_t hi,
    int64_t lo,
    int32_t port,
    uint32_t scope_id,
    struct sockaddr_storage *ss,
    socklen_t *out_len) {
    if (port < 0 || port > 65535) {
        return 0;
    }
    memset(ss, 0, sizeof(*ss));
    if (family == 4) {
        if (hi != 0 || ((uint64_t)lo >> 32) != 0) {
            return 0;
        }
        struct sockaddr_in *sin = (struct sockaddr_in *)ss;
        sin->sin_family = AF_INET;
        sin->sin_port = htons((uint16_t)port);
        sin->sin_addr.s_addr = htonl((uint32_t)lo);
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__DragonFly__)
        sin->sin_len = (uint8_t)sizeof(*sin);
#endif
        *out_len = (socklen_t)sizeof(*sin);
        return 1;
    }
    if (family == 6) {
        struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)ss;
        sin6->sin6_family = AF_INET6;
        sin6->sin6_port = htons((uint16_t)port);
        uint8_t b[16];
        put_be64(b, (uint64_t)hi);
        put_be64(b + 8, (uint64_t)lo);
        memcpy(&sin6->sin6_addr, b, 16);
        sin6->sin6_scope_id = scope_id;
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__DragonFly__)
        sin6->sin6_len = (uint8_t)sizeof(*sin6);
#endif
        *out_len = (socklen_t)sizeof(*sin6);
        return 1;
    }
    return 0;
}

// Decodes a kernel-filled address of `len` bytes. Returns 0 for unknown families or a length too
// short for the family (never reads bytes the kernel did not write).
static int decode_sockaddr(
    const struct sockaddr_storage *ss,
    size_t len,
    int32_t *fam,
    int32_t *port,
    int64_t *hi,
    int64_t *lo,
    uint32_t *flowinfo,
    uint32_t *scope_id) {
    if (len < offsetof(struct sockaddr_storage, ss_family) + sizeof(ss->ss_family) || len > sizeof(*ss)) {
        return 0;
    }
    if (ss->ss_family == AF_INET && len >= sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)ss;
        *fam = 4;
        *port = (int32_t)ntohs(sin->sin_port);
        *hi = 0;
        *lo = (int64_t)(uint64_t)ntohl(sin->sin_addr.s_addr);
        *flowinfo = 0;
        *scope_id = 0;
        return 1;
    }
    if (ss->ss_family == AF_INET6 && len >= sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)ss;
        uint8_t b[16];
        memcpy(b, &sin6->sin6_addr, 16);
        *fam = 6;
        *port = (int32_t)ntohs(sin6->sin6_port);
        *hi = (int64_t)get_be64(b);
        *lo = (int64_t)get_be64(b + 8);
        *flowinfo = (uint32_t)sin6->sin6_flowinfo;
        *scope_id = (uint32_t)sin6->sin6_scope_id;
        return 1;
    }
    return 0;
}

static void wr_i32(uint8_t *p, int32_t v) { memcpy(p, &v, 4); }
static void wr_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr_i64(uint8_t *p, int64_t v) { memcpy(p, &v, 8); }
static int32_t rd_i32(const uint8_t *p) {
    int32_t v;
    memcpy(&v, p, 4);
    return v;
}
static uint32_t rd_u32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static int64_t rd_i64(const uint8_t *p) {
    int64_t v;
    memcpy(&v, p, 8);
    return v;
}

// Outgoing datagram after boundary validation.
typedef struct pion_udp_tx {
    struct sockaddr_storage dst;
    socklen_t dst_len;
    int32_t dst_is_ipv4;            // IPv4 or IPv4-mapped IPv6 destination
    int32_t ecn;                    // 0..3
    int32_t src_family;             // 0, 4 or 6
    uint8_t src[16];                // v4: first 4 bytes (network order)
    int32_t segment_size;           // effective segment size, 0 = single datagram
    int32_t dscp;                   // 0..63
    const uint8_t *data;
    size_t len;
} pion_udp_tx_t;

static int32_t fill_tx(
    pion_udp_tx_t *tx,
    int32_t family,
    int64_t hi,
    int64_t lo,
    int32_t port,
    uint32_t scope_id,
    int32_t ecn,
    int32_t src_family,
    int64_t src_hi,
    int64_t src_lo,
    int32_t segment_size,
    int32_t dscp,
    const uint8_t *data,
    int64_t len) {
    if (len < 0 || (data == NULL && len > 0) || (uint64_t)len > (uint64_t)INT32_MAX) {
        return PION_UDP_E_INVALID_INPUT;
    }
    if (!make_sockaddr(family, hi, lo, port, scope_id, &tx->dst, &tx->dst_len)) {
        return PION_UDP_E_BAD_ADDRESS;
    }
    if (ecn < -1 || ecn > 3 || segment_size < 0 || segment_size > 65535 || dscp < -1 || dscp > 63) {
        return PION_UDP_E_INVALID_INPUT;
    }
    tx->dst_is_ipv4 = family == 4 || is_v4_mapped(hi, lo);
    tx->ecn = ecn < 0 ? 0 : ecn;
    tx->src_family = src_family;
    memset(tx->src, 0, sizeof(tx->src));
    if (src_family == 4) {
        if (src_hi != 0 || ((uint64_t)src_lo >> 32) != 0) {
            return PION_UDP_E_BAD_ADDRESS;
        }
        uint32_t be = htonl((uint32_t)src_lo);
        memcpy(tx->src, &be, 4);
    } else if (src_family == 6) {
        put_be64(tx->src, (uint64_t)src_hi);
        put_be64(tx->src + 8, (uint64_t)src_lo);
    } else if (src_family != 0) {
        return PION_UDP_E_BAD_ADDRESS;
    }
    // `effective_segment_size`: a segment size >= the payload means a single datagram.
    tx->segment_size = (segment_size > 0 && (int64_t)segment_size < len) ? segment_size : 0;
    tx->dscp = dscp < 0 ? a_load32(&g_dscp) : dscp;
    tx->data = data;
    tx->len = (size_t)len;
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Monotonic clock & poll
// ---------------------------------------------------------------------------------------------

#if defined(_WIN32)
static INIT_ONCE g_qpc_once = INIT_ONCE_STATIC_INIT;
static int64_t g_qpc_freq = 1;

static BOOL CALLBACK pion_udp_qpc_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    LARGE_INTEGER f;
    if (QueryPerformanceFrequency(&f) && f.QuadPart > 0) {
        g_qpc_freq = (int64_t)f.QuadPart;
    }
    return TRUE;
}
#endif

int64_t pion_udp_monotonic_ns(void) {
#if defined(_WIN32)
    InitOnceExecuteOnce(&g_qpc_once, pion_udp_qpc_init, NULL, NULL);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    int64_t q = (int64_t)now.QuadPart;
    int64_t f = g_qpc_freq;
    // Integer split keeps full precision (a double loses ns after ~104 days of uptime).
    return (q / f) * 1000000000LL + (q % f) * 1000000000LL / f;
#elif defined(PION_UDP_APPLE)
    // CLOCK_MONOTONIC is microsecond-granular on Darwin; CLOCK_UPTIME_RAW (what Rust's Instant
    // uses) has nanosecond resolution.
    return (int64_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
#endif
}

// Longest single wait before re-checking for a concurrent close.
#define PION_UDP_POLL_SLICE_MS 50

int32_t pion_udp_poll(int64_t sock, int32_t events, int32_t timeout_ms) {
    if (events <= 0 || (events & ~3) != 0 || timeout_ms < -1) {
        return PION_UDP_E_INVALID_INPUT;
    }
    pion_udp_slot_t *s = acquire(sock);
    if (s == NULL) {
        return PION_UDP_E_BAD_HANDLE;
    }
    int64_t deadline = timeout_ms >= 0 ? pion_udp_monotonic_ns() + (int64_t)timeout_ms * 1000000LL : 0;
    int first = 1;
    int32_t result = 0;
    for (;;) {
        if (slot_closing(s)) {
            result = PION_UDP_E_BAD_HANDLE;
            break;
        }
        int slice = PION_UDP_POLL_SLICE_MS;
        if (timeout_ms >= 0) {
            if (first) {
                if (timeout_ms < slice) {
                    slice = timeout_ms;
                }
            } else {
                // Checked on every pass (timeout, EINTR or spurious wakeup alike).
                int64_t now = pion_udp_monotonic_ns();
                if (now >= deadline) {
                    result = 0;
                    break;
                }
                int64_t left_ms = (deadline - now + 999999LL) / 1000000LL;
                if (left_ms < slice) {
                    slice = (int)left_ms;
                }
            }
        }
        first = 0;
#if defined(_WIN32)
        WSAPOLLFD pfd;
        pfd.fd = s->fd;
        pfd.events = (SHORT)(((events & 1) ? POLLRDNORM : 0) | ((events & 2) ? POLLWRNORM : 0));
        pfd.revents = 0;
        int rc = WSAPoll(&pfd, 1, slice);
        int readable_bits = POLLRDNORM;
        int writable_bits = POLLWRNORM;
#else
        struct pollfd pfd;
        pfd.fd = s->fd;
        pfd.events = (short)(((events & 1) ? POLLIN : 0) | ((events & 2) ? POLLOUT : 0));
        pfd.revents = 0;
        int rc = poll(&pfd, 1, slice);
        int readable_bits = POLLIN;
        int writable_bits = POLLOUT;
#endif
        // A close that started while we slept wins over whatever poll reported.
        if (slot_closing(s)) {
            result = PION_UDP_E_BAD_HANDLE;
            break;
        }
        if (rc < 0) {
            int e = last_error();
            if (is_interrupted(e)) {
                continue;
            }
            result = os_status(e);
            break;
        }
        if (rc > 0) {
            if (pfd.revents & POLLNVAL) {
                result = PION_UDP_E_BAD_HANDLE;
                break;
            }
            int32_t mask = 0;
            if ((events & 1) && (pfd.revents & readable_bits)) {
                mask |= 1;
            }
            if ((events & 2) && (pfd.revents & writable_bits)) {
                mask |= 2;
            }
            if (pfd.revents & (POLLERR | POLLHUP)) {
                // A pending error / hang-up makes every requested operation return at once
                // (with the error), so report it ready instead of spinning on it.
                mask |= events & 3;
            }
            if (mask != 0) {
                result = mask;
                break;
            }
        }
    }
    release(s);
    return result;
}

// ---------------------------------------------------------------------------------------------
// Socket options
// ---------------------------------------------------------------------------------------------

static int set_opt_int(pion_udp_fd_t fd, int level, int name, int value) {
#if defined(_WIN32)
    DWORD v = (DWORD)value;
    return setsockopt(fd, level, name, (const char *)&v, (int)sizeof(v)) == 0 ? 0 : last_error();
#else
    return setsockopt(fd, level, name, &value, (socklen_t)sizeof(value)) == 0 ? 0 : last_error();
#endif
}

// 1 = set, 0 = unsupported (ENOPROTOOPT/EOPNOTSUPP), -errno otherwise.
static int set_opt_supported(pion_udp_fd_t fd, int level, int name, int value) {
    int e = set_opt_int(fd, level, name, value);
    if (e == 0) {
        return 1;
    }
    if (is_unsupported(e)) {
        return 0;
    }
    return -e;
}

static int get_opt_int(pion_udp_fd_t fd, int level, int name, int *out) {
#if defined(_WIN32)
    DWORD v = 0;
    int len = (int)sizeof(v);
    if (getsockopt(fd, level, name, (char *)&v, &len) != 0) {
        return last_error();
    }
    *out = (int)v;
    return 0;
#else
    int v = 0;
    socklen_t len = (socklen_t)sizeof(v);
    if (getsockopt(fd, level, name, &v, &len) != 0) {
        return last_error();
    }
    *out = v;
    return 0;
#endif
}

static void close_fd(pion_udp_fd_t fd) {
#if defined(_WIN32)
    closesocket(fd);
#else
    close(fd);
#endif
}

#if defined(PION_UDP_LINUX)
// UDP GSO needs Linux >= 4.18 (UDP_SEGMENT); Android never segments (emulator networks accept a
// segmented burst and drop all of it).
#if !defined(__ANDROID__)
static int32_t g_kernel_gso_ok = -1;

static int kernel_supports_gso(void) {
    int32_t cached = a_load32(&g_kernel_gso_ok);
    if (cached >= 0) {
        return cached;
    }
    int ok = 0;
    struct utsname u;
    if (uname(&u) == 0) {
        const char *r = u.release;
        long major = 0;
        long minor = 0;
        int have_major = 0;
        int have_minor = 0;
        while (*r >= '0' && *r <= '9') {
            major = major * 10 + (*r - '0');
            have_major = 1;
            r++;
            if (major > 255) {
                have_major = 0;
                break;
            }
        }
        if (have_major && *r == '.') {
            r++;
            while (*r >= '0' && *r <= '9') {
                minor = minor * 10 + (*r - '0');
                have_minor = 1;
                r++;
                if (minor > 255) {
                    have_minor = 0;
                    break;
                }
            }
        }
        if (have_major && have_minor && (*r == '\0' || *r == '.' || *r == '-')) {
            ok = major > 4 || (major == 4 && minor >= 18);
        }
    }
    a_store32(&g_kernel_gso_ok, ok);
    return ok;
}
#endif

static int32_t linux_max_gso_segments(pion_udp_fd_t fd) {
#if defined(__ANDROID__)
    (void)fd;
    return 1;
#else
    if (!kernel_supports_gso()) {
        return 1;
    }
    if (set_opt_int(fd, SOL_UDP, UDP_SEGMENT, 1500) == 0) {
        // Disable GSO again so it is only enabled per datagram via the UDP_SEGMENT cmsg.
        (void)set_opt_int(fd, SOL_UDP, UDP_SEGMENT, 0);
        return 64; // UDP_MAX_SEGMENTS
    }
    return 1;
#endif
}
#endif

#if defined(_WIN32)
static INIT_ONCE g_wsa_once = INIT_ONCE_STATIC_INIT;
static LPFN_WSARECVMSG g_wsarecvmsg = NULL;
static int32_t g_win_max_gso = 1;

static BOOL CALLBACK pion_udp_wsa_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return TRUE;
    }
    SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == INVALID_SOCKET) {
        return TRUE;
    }
    GUID guid = WSAID_WSARECVMSG;
    LPFN_WSARECVMSG fn = NULL;
    DWORD bytes = 0;
    if (WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid, sizeof(guid), &fn, sizeof(fn), &bytes, NULL,
                 NULL) == 0 &&
        bytes == sizeof(fn)) {
        g_wsarecvmsg = fn;
    }
    // Empirically 512 segments on Windows 11 when UDP_SEND_MSG_SIZE is accepted.
    if (set_opt_int(s, IPPROTO_UDP, UDP_SEND_MSG_SIZE, 1500) == 0) {
        g_win_max_gso = 512;
    }
    closesocket(s);
    return TRUE;
}

static void disable_udp_ioctl(SOCKET s, DWORD code) {
    DWORD disabled = 0;
    DWORD bytes = 0;
    (void)WSAIoctl(s, code, &disabled, sizeof(disabled), NULL, 0, &bytes, NULL, NULL);
}
#endif

// Applies the QUIC socket configuration to a freshly bound non-blocking socket.
static int32_t configure_socket(pion_udp_fd_t fd, pion_udp_slot_t *cfg) {
    struct sockaddr_storage local;
    socklen_t local_len = (socklen_t)sizeof(local);
    memset(&local, 0, sizeof(local));
    if (getsockname(fd, (struct sockaddr *)&local, &local_len) != 0) {
        return os_status(last_error());
    }
    int is_ipv4 = local.ss_family == AF_INET;
    cfg->family = is_ipv4 ? AF_INET : AF_INET6;
    cfg->only_v6 = 0;
    if (!is_ipv4) {
        int v = 0;
        if (get_opt_int(fd, IPPROTO_IPV6, IPV6_V6ONLY, &v) == 0) {
            cfg->only_v6 = v != 0;
        }
    }
    cfg->gro_segments = 1;
    cfg->may_fragment = 0;
    cfg->max_gso_segments = 1;
    cfg->sendmsg_einval = 0;
    cfg->apple_fast = 0;
    cfg->encode_src_ip = 1;

#if defined(_WIN32)
    disable_udp_ioctl(fd, SIO_UDP_CONNRESET);
    disable_udp_ioctl(fd, SIO_UDP_NETRESET);
    if (g_wsarecvmsg == NULL) {
        return PION_UDP_E_UNSUPPORTED;
    }
    int win_v4 = is_ipv4 || !cfg->only_v6;
    int win_v6 = !is_ipv4;
    cfg->ecn_v4_enabled = 1;
    cfg->ecn_v6_enabled = 1;
    cfg->pktinfo_v4_enabled = 1;
    cfg->pktinfo_v6_enabled = 1;
    if (win_v4) {
        int r = set_opt_supported(fd, IPPROTO_IP, IP_DONTFRAGMENT, 1);
        if (r < 0) {
            return os_status(-r);
        }
        if (r == 0) {
            cfg->may_fragment = 1;
        }
        r = set_opt_supported(fd, IPPROTO_IP, IP_PKTINFO, 1);
        if (r < 0) {
            return os_status(-r);
        }
        if (r == 0) {
            cfg->pktinfo_v4_enabled = 0;
        }
        r = set_opt_supported(fd, IPPROTO_IP, IP_RECVECN, 1);
        if (r < 0) {
            return os_status(-r);
        }
        if (r == 0) {
            cfg->ecn_v4_enabled = 0;
        }
    }
    if (win_v6) {
        int r = set_opt_supported(fd, IPPROTO_IPV6, IPV6_DONTFRAG, 1);
        if (r < 0) {
            return os_status(-r);
        }
        if (r == 0) {
            cfg->may_fragment = 1;
        }
        r = set_opt_supported(fd, IPPROTO_IPV6, IPV6_PKTINFO, 1);
        if (r < 0) {
            return os_status(-r);
        }
        if (r == 0) {
            cfg->pktinfo_v6_enabled = 0;
        }
        r = set_opt_supported(fd, IPPROTO_IPV6, IPV6_RECVECN, 1);
        if (r < 0) {
            return os_status(-r);
        }
        if (r == 0) {
            cfg->ecn_v6_enabled = 0;
        }
    }
    cfg->gro_segments = 64;
    cfg->max_gso_segments = g_win_max_gso;
    return 0;
#else
    // macOS/iOS reject IP_RECVTOS on IPv6-only sockets; older ones lack it: ignore errors.
#if defined(IP_RECVTOS) && !defined(__OpenBSD__) && !defined(__NetBSD__) && !defined(__DragonFly__) && \
    !defined(PION_UDP_SOLARISH)
    if (is_ipv4 || !cfg->only_v6) {
        (void)set_opt_int(fd, IPPROTO_IP, IP_RECVTOS, 1);
    }
#endif

#if defined(PION_UDP_LINUX)
    {
        // Forbid IPv4 fragmentation; set even for IPv6 sockets to cover IPv4-mapped peers.
        int r = set_opt_supported(fd, IPPROTO_IP, IP_MTU_DISCOVER, IP_PMTUDISC_PROBE);
        if (r < 0) {
            return os_status(-r);
        }
        cfg->may_fragment |= r == 0;
        if (is_ipv4) {
            int e = set_opt_int(fd, IPPROTO_IP, IP_PKTINFO, 1);
            if (e != 0) {
                return os_status(e);
            }
        } else {
            r = set_opt_supported(fd, IPPROTO_IPV6, IPV6_MTU_DISCOVER, IPV6_PMTUDISC_PROBE);
            if (r < 0) {
                return os_status(-r);
            }
            cfg->may_fragment |= r == 0;
        }
        if (set_opt_int(fd, SOL_UDP, UDP_GRO, 1) == 0) {
            // Must equal UDP_GRO_CNT_MAX so a receive buffer of gro_segments * MTU always fits.
            cfg->gro_segments = 64;
        }
    }
#endif

#if (defined(__FreeBSD__) || defined(PION_UDP_APPLE)) && defined(IP_DONTFRAG)
    if (is_ipv4) {
        int r = set_opt_supported(fd, IPPROTO_IP, IP_DONTFRAG, 1);
        if (r < 0) {
            return os_status(-r);
        }
        cfg->may_fragment |= r == 0;
    }
#endif

#if (defined(PION_UDP_BSD) || defined(PION_UDP_APPLE) || defined(PION_UDP_SOLARISH)) && defined(IP_RECVDSTADDR)
    // IP_RECVDSTADDR == IP_SENDSRCADDR on FreeBSD; macOS reports the destination through it.
    if (is_ipv4) {
        int e = set_opt_int(fd, IPPROTO_IP, IP_RECVDSTADDR, 1);
        if (e != 0) {
            return os_status(e);
        }
    }
#endif

    if (!is_ipv4) {
        int e = set_opt_int(fd, IPPROTO_IPV6, IPV6_RECVPKTINFO, 1);
        if (e != 0) {
            return os_status(e);
        }
        e = set_opt_int(fd, IPPROTO_IPV6, IPV6_RECVTCLASS, 1);
        if (e != 0) {
            return os_status(e);
        }
#if defined(IPV6_DONTFRAG)
        // IP_PMTUDISC_PROBE alone does not stop IPv6 fragmentation (__ip6_append_data).
        int r = set_opt_supported(fd, IPPROTO_IPV6, IPV6_DONTFRAG, 1);
        if (r < 0) {
            return os_status(-r);
        }
        cfg->may_fragment |= r == 0;
#else
        cfg->may_fragment = 1;
#endif
    }

#if defined(PION_UDP_LINUX)
    cfg->max_gso_segments = linux_max_gso_segments(fd);
#endif

#if defined(__FreeBSD__)
    if (is_ipv4) {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)&local;
        cfg->encode_src_ip = sin->sin_addr.s_addr == htonl(INADDR_ANY);
    }
#endif
    return 0;
#endif
}

int64_t pion_udp_bind(
    int32_t family,
    int64_t ip_hi,
    int64_t ip_lo,
    int32_t port,
    uint32_t scope_id,
    int32_t v6only) {
    struct sockaddr_storage ss;
    socklen_t ss_len = 0;
    if (!make_sockaddr(family, ip_hi, ip_lo, port, scope_id, &ss, &ss_len)) {
        return PION_UDP_E_BAD_ADDRESS;
    }
    if (v6only < -1 || v6only > 1 || (v6only != -1 && family != 6)) {
        return PION_UDP_E_INVALID_INPUT;
    }
#if defined(_WIN32)
    InitOnceExecuteOnce(&g_wsa_once, pion_udp_wsa_init, NULL, NULL);
    SOCKET fd = WSASocketW(family == 4 ? AF_INET : AF_INET6, SOCK_DGRAM, IPPROTO_UDP, NULL, 0,
                           WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (fd == INVALID_SOCKET) {
        return os_status(last_error());
    }
    u_long nb = 1;
    if (ioctlsocket(fd, FIONBIO, &nb) != 0) {
        int e = last_error();
        closesocket(fd);
        return os_status(e);
    }
#else
    int domain = family == 4 ? AF_INET : AF_INET6;
#if defined(SOCK_CLOEXEC) && defined(SOCK_NONBLOCK)
    int fd = socket(domain, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_UDP);
    if (fd < 0) {
        return os_status(last_error());
    }
#else
    int fd = socket(domain, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        return os_status(last_error());
    }
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        int e = last_error();
        close(fd);
        return os_status(e);
    }
#endif
#if defined(SO_NOSIGPIPE)
    (void)set_opt_int(fd, SOL_SOCKET, SO_NOSIGPIPE, 1);
#endif
#endif
    if (v6only != -1) {
        int e = set_opt_int(fd, IPPROTO_IPV6, IPV6_V6ONLY, v6only);
        if (e != 0) {
            close_fd(fd);
            return os_status(e);
        }
    }
    if (bind(fd, (const struct sockaddr *)&ss, ss_len) != 0) {
        int e = last_error();
        close_fd(fd);
        return os_status(e);
    }
    pion_udp_slot_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    int32_t rc = configure_socket(fd, &cfg);
    if (rc != 0) {
        close_fd(fd);
        return rc;
    }

    int64_t handle = PION_UDP_E_TABLE_FULL;
    pion_udp_lock(&g_table_lock);
    for (uint32_t i = 0; i < PION_UDP_MAX_SOCKETS; i++) {
        pion_udp_slot_t *s = &g_slots[i];
        if (s->in_use || s->retired) {
            continue;
        }
        uint64_t gen = s->gen + 1u;
        s->gen = gen;
        s->fd = fd;
        s->family = cfg.family;
        s->only_v6 = cfg.only_v6;
        s->gro_segments = cfg.gro_segments;
        s->may_fragment = cfg.may_fragment;
        s->encode_src_ip = cfg.encode_src_ip;
        a_store32(&s->max_gso_segments, cfg.max_gso_segments);
        a_store32(&s->sendmsg_einval, 0);
        a_store32(&s->apple_fast, 0);
        s->ecn_v4_enabled = cfg.ecn_v4_enabled;
        s->ecn_v6_enabled = cfg.ecn_v6_enabled;
        s->pktinfo_v4_enabled = cfg.pktinfo_v4_enabled;
        s->pktinfo_v6_enabled = cfg.pktinfo_v6_enabled;
        s->in_use = 1;
        // Publishing the generation (release) makes the fields above visible to acquire().
        a_store64(&s->state, gen << PION_UDP_ST_GEN_SHIFT);
        handle = encode_handle(i, gen);
        break;
    }
    pion_udp_unlock(&g_table_lock);
    if (handle <= 0) {
        close_fd(fd);
    }
    return handle;
}

int32_t pion_udp_close(int64_t sock) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (!decode_handle(sock, &idx, &gen)) {
        return PION_UDP_E_BAD_HANDLE;
    }
    pion_udp_slot_t *s = &g_slots[idx];
    pion_udp_lock(&g_table_lock);
    uint64_t st = a_load64(&s->state);
    for (;;) {
        if (!s->in_use || (st >> PION_UDP_ST_GEN_SHIFT) != gen || (st & PION_UDP_ST_CLOSING) != 0) {
            pion_udp_unlock(&g_table_lock);
            return PION_UDP_E_BAD_HANDLE;
        }
        if (a_cas64(&s->state, &st, st | PION_UDP_ST_CLOSING)) {
            break;
        }
    }
    // Wake any poller blocked on the descriptor (best effort; pollers also re-check `closing`).
#if defined(_WIN32)
    (void)shutdown(s->fd, SD_BOTH);
#else
    (void)shutdown(s->fd, SHUT_RDWR);
#endif
    while ((a_load64(&s->state) & PION_UDP_ST_INFLIGHT) != 0) {
        pion_udp_cond_wait(&g_table_cond, &g_table_lock);
    }
    pion_udp_fd_t fd = s->fd;
    s->fd = PION_UDP_BAD_FD;
    s->in_use = 0;
    if (gen >= PION_UDP_MAX_GEN) {
        s->retired = 1;
    }
    pion_udp_unlock(&g_table_lock);
    close_fd(fd);
    return 0;
}

int32_t pion_udp_local_addr(int64_t sock, uint8_t *out) {
    if (out == NULL) {
        return PION_UDP_E_INVALID_INPUT;
    }
    pion_udp_slot_t *s = acquire(sock);
    if (s == NULL) {
        return PION_UDP_E_BAD_HANDLE;
    }
    struct sockaddr_storage ss;
    socklen_t len = (socklen_t)sizeof(ss);
    memset(&ss, 0, sizeof(ss));
    int32_t rc = 0;
    if (getsockname(s->fd, (struct sockaddr *)&ss, &len) != 0) {
        rc = os_status(last_error());
    }
    release(s);
    if (rc != 0) {
        return rc;
    }
    int32_t fam = 0;
    int32_t port = 0;
    int64_t hi = 0;
    int64_t lo = 0;
    uint32_t flow = 0;
    uint32_t scope = 0;
    if (!decode_sockaddr(&ss, (size_t)len, &fam, &port, &hi, &lo, &flow, &scope)) {
        return PION_UDP_E_BAD_ADDRESS;
    }
    wr_i32(out, fam);
    wr_i32(out + 4, port);
    wr_i64(out + 8, hi);
    wr_i64(out + 16, lo);
    wr_u32(out + 24, scope);
    wr_u32(out + 28, flow);
    return 0;
}

int32_t pion_udp_connect(int64_t sock, int32_t family, int64_t ip_hi, int64_t ip_lo, int32_t port, uint32_t scope_id) {
    struct sockaddr_storage ss;
    socklen_t len = 0;
    if (!make_sockaddr(family, ip_hi, ip_lo, port, scope_id, &ss, &len)) {
        return PION_UDP_E_BAD_ADDRESS;
    }
    pion_udp_slot_t *s = acquire(sock);
    if (s == NULL) {
        return PION_UDP_E_BAD_HANDLE;
    }
    int32_t rc = connect(s->fd, (const struct sockaddr *)&ss, len) == 0 ? 0 : os_status(last_error());
    release(s);
    return rc;
}

int32_t pion_udp_shutdown(int64_t sock, int32_t how) {
    if (how < 0 || how > 2) {
        return PION_UDP_E_INVALID_INPUT;
    }
    pion_udp_slot_t *s = acquire(sock);
    if (s == NULL) {
        return PION_UDP_E_BAD_HANDLE;
    }
#if defined(_WIN32)
    int h = how == 0 ? SD_RECEIVE : (how == 1 ? SD_SEND : SD_BOTH);
#else
    int h = how == 0 ? SHUT_RD : (how == 1 ? SHUT_WR : SHUT_RDWR);
#endif
    int32_t rc = shutdown(s->fd, h) == 0 ? 0 : os_status(last_error());
    release(s);
    return rc;
}

#define PION_UDP_GETTER(name, expr)                    \
    int32_t name(int64_t sock) {                       \
        pion_udp_slot_t *s = acquire(sock);            \
        if (s == NULL) {                               \
            return PION_UDP_E_BAD_HANDLE;              \
        }                                              \
        int32_t v = (expr);                            \
        release(s);                                    \
        return v;                                      \
    }

PION_UDP_GETTER(pion_udp_max_gso_segments, a_load32(&s->max_gso_segments))
PION_UDP_GETTER(pion_udp_gro_segments, s->gro_segments)
PION_UDP_GETTER(pion_udp_may_fragment, s->may_fragment)
PION_UDP_GETTER(pion_udp_sendmsg_einval, a_load32(&s->sendmsg_einval))
PION_UDP_GETTER(pion_udp_only_v6, s->only_v6)
PION_UDP_GETTER(pion_udp_apple_fast_path, a_load32(&s->apple_fast))

static int32_t batch_size_of(pion_udp_slot_t *s) {
#if defined(PION_UDP_LINUX)
    (void)s;
    return PION_UDP_BATCH_MAX;
#elif defined(PION_UDP_APPLE)
    return a_load32(&s->apple_fast) ? PION_UDP_BATCH_MAX : 1;
#else
    (void)s;
    return 1;
#endif
}

PION_UDP_GETTER(pion_udp_batch_size, batch_size_of(s))

static int64_t buffer_size(int64_t sock, int name) {
    pion_udp_slot_t *s = acquire(sock);
    if (s == NULL) {
        return PION_UDP_E_BAD_HANDLE;
    }
    int v = 0;
    int e = get_opt_int(s->fd, SOL_SOCKET, name, &v);
    release(s);
    return e == 0 ? (int64_t)v : (int64_t)os_status(e);
}

static int32_t set_buffer_size(int64_t sock, int name, int64_t bytes) {
    if (bytes < 0 || bytes > INT_MAX) {
        return PION_UDP_E_INVALID_INPUT;
    }
    pion_udp_slot_t *s = acquire(sock);
    if (s == NULL) {
        return PION_UDP_E_BAD_HANDLE;
    }
    int e = set_opt_int(s->fd, SOL_SOCKET, name, (int)bytes);
    release(s);
    return e == 0 ? 0 : os_status(e);
}

int64_t pion_udp_send_buffer_size(int64_t sock) { return buffer_size(sock, SO_SNDBUF); }
int64_t pion_udp_recv_buffer_size(int64_t sock) { return buffer_size(sock, SO_RCVBUF); }
int32_t pion_udp_set_send_buffer_size(int64_t sock, int64_t bytes) { return set_buffer_size(sock, SO_SNDBUF, bytes); }
int32_t pion_udp_set_recv_buffer_size(int64_t sock, int64_t bytes) { return set_buffer_size(sock, SO_RCVBUF, bytes); }

int32_t pion_udp_set_gro(int64_t sock, int32_t enable) {
    pion_udp_slot_t *s = acquire(sock);
    if (s == NULL) {
        return PION_UDP_E_BAD_HANDLE;
    }
#if defined(_WIN32)
    int e = set_opt_int(s->fd, IPPROTO_UDP, UDP_RECV_MAX_COALESCED_SIZE, enable ? 65535 : 0);
    release(s);
    return e == 0 ? 0 : os_status(e);
#else
    (void)enable;
    release(s);
    return PION_UDP_E_UNSUPPORTED;
#endif
}

void pion_udp_set_dscp(int32_t dscp) { a_store32(&g_dscp, dscp & 0x3f); }
int32_t pion_udp_dscp(void) { return a_load32(&g_dscp); }

// ---------------------------------------------------------------------------------------------
// Apple sendmsg_x / recvmsg_x
// ---------------------------------------------------------------------------------------------

#if defined(PION_UDP_APPLE)
// From xnu bsd/sys/socket_private.h.
struct pion_msghdr_x {
    void *msg_name;
    socklen_t msg_namelen;
    struct iovec *msg_iov;
    int msg_iovlen;
    void *msg_control;
    socklen_t msg_controllen;
    int msg_flags;
    size_t msg_datalen;
};
typedef ssize_t (*pion_sendmsg_x_fn)(int, const struct pion_msghdr_x *, unsigned int, int);
typedef ssize_t (*pion_recvmsg_x_fn)(int, struct pion_msghdr_x *, unsigned int, int);

// Resolved exactly once; pthread_once orders the stores before every reader.
static pthread_once_t g_apple_once = PTHREAD_ONCE_INIT;
static void *g_sendmsg_x = NULL;
static void *g_recvmsg_x = NULL;

static void apple_resolve_once(void) {
    g_sendmsg_x = dlsym(RTLD_DEFAULT, "sendmsg_x");
    g_recvmsg_x = dlsym(RTLD_DEFAULT, "recvmsg_x");
}

static void apple_resolve(void) { (void)pthread_once(&g_apple_once, apple_resolve_once); }

#if defined(PION_UDP_TESTING)
typedef struct pion_udp_test_msg {
    const uint8_t *data;
    size_t len;
} pion_udp_test_msg_t;

typedef ssize_t (*pion_udp_test_sendmsg_x_hook_fn)(
    int fd,
    const pion_udp_test_msg_t *msgs,
    unsigned int cnt,
    int flags,
    void *ctx);

static void *g_test_sendmsg_x_hook = NULL;
static void *g_test_sendmsg_x_ctx = NULL;

void pion_udp_test_set_sendmsg_x_hook(pion_udp_test_sendmsg_x_hook_fn fn, void *ctx) {
    if (fn == NULL) {
        __atomic_store_n(&g_test_sendmsg_x_hook, (void *)NULL, __ATOMIC_SEQ_CST);
        __atomic_store_n(&g_test_sendmsg_x_ctx, (void *)NULL, __ATOMIC_SEQ_CST);
        return;
    }
    void *p = NULL;
    memcpy(&p, &fn, sizeof(p));
    __atomic_store_n(&g_test_sendmsg_x_ctx, ctx, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_test_sendmsg_x_hook, p, __ATOMIC_SEQ_CST);
}

static ssize_t test_sendmsg_x_trampoline(int fd, const struct pion_msghdr_x *hdrs, unsigned int cnt, int flags) {
    void *p = __atomic_load_n(&g_test_sendmsg_x_hook, __ATOMIC_SEQ_CST);
    void *ctx = __atomic_load_n(&g_test_sendmsg_x_ctx, __ATOMIC_SEQ_CST);
    pion_udp_test_sendmsg_x_hook_fn hook = NULL;
    memcpy(&hook, &p, sizeof(hook));
    if (hook == NULL) {
        errno = EAGAIN;
        return -1;
    }
    pion_udp_test_msg_t msgs[PION_UDP_BATCH_MAX];
    unsigned int n = cnt < PION_UDP_BATCH_MAX ? cnt : PION_UDP_BATCH_MAX;
    for (unsigned int i = 0; i < n; i++) {
        if (hdrs[i].msg_iov != NULL && hdrs[i].msg_iovlen > 0) {
            msgs[i].data = (const uint8_t *)hdrs[i].msg_iov[0].iov_base;
            msgs[i].len = hdrs[i].msg_iov[0].iov_len;
        } else {
            msgs[i].data = NULL;
            msgs[i].len = 0;
        }
    }
    return hook(fd, msgs, n, flags, ctx);
}
#endif

static pion_sendmsg_x_fn apple_sendmsg_x(void) {
#if defined(PION_UDP_TESTING)
    if (__atomic_load_n(&g_test_sendmsg_x_hook, __ATOMIC_SEQ_CST) != NULL) {
        return test_sendmsg_x_trampoline;
    }
#endif
    apple_resolve();
    void *p = g_sendmsg_x;
    pion_sendmsg_x_fn fn;
    memcpy(&fn, &p, sizeof(fn));
    return fn;
}

static pion_recvmsg_x_fn apple_recvmsg_x(void) {
    apple_resolve();
    void *p = g_recvmsg_x;
    pion_recvmsg_x_fn fn;
    memcpy(&fn, &p, sizeof(fn));
    return fn;
}

static void apple_disable_fast(pion_udp_slot_t *s) {
    a_store32(&s->apple_fast, 0);
    a_store32(&s->max_gso_segments, 1);
}
#endif

int32_t pion_udp_set_apple_fast_path(int64_t sock, int32_t enable) {
    pion_udp_slot_t *s = acquire(sock);
    if (s == NULL) {
        return PION_UDP_E_BAD_HANDLE;
    }
#if defined(PION_UDP_APPLE)
    int32_t rc = 0;
    if (enable) {
        if (apple_sendmsg_x() == NULL || apple_recvmsg_x() == NULL) {
            rc = PION_UDP_E_UNSUPPORTED;
        } else {
            a_store32(&s->apple_fast, 1);
            a_store32(&s->max_gso_segments, PION_UDP_BATCH_MAX);
        }
    } else {
        apple_disable_fast(s);
    }
    release(s);
    return rc;
#else
    release(s);
    return enable ? PION_UDP_E_UNSUPPORTED : 0;
#endif
}

// ---------------------------------------------------------------------------------------------
// Control messages (POSIX)
// ---------------------------------------------------------------------------------------------

#if !defined(_WIN32)

typedef struct pion_udp_cbuf {
    union {
        struct cmsghdr align;
        uint8_t bytes[PION_UDP_CMSG_LEN];
    } u;
} pion_udp_cbuf_t;

typedef struct pion_udp_enc {
    uint8_t *base;
    size_t used;
} pion_udp_enc_t;

static void enc_push(pion_udp_enc_t *enc, int level, int type, const void *value, size_t size) {
    size_t space = (size_t)CMSG_SPACE(size);
    if (enc->used + space > PION_UDP_CMSG_LEN) {
        return; // Statically sized for every combination below; never taken.
    }
    struct cmsghdr *cm = (struct cmsghdr *)(void *)(enc->base + enc->used);
    memset(cm, 0, space);
    cm->cmsg_level = level;
    cm->cmsg_type = type;
    cm->cmsg_len = (socklen_t)CMSG_LEN(size);
    memcpy(CMSG_DATA(cm), value, size);
    enc->used += space;
}

// `prepare_msg`: fills iov/name/control for one datagram. Returns the control length.
static size_t encode_cmsgs(
    const pion_udp_tx_t *tx,
    uint8_t *ctrl,
    int encode_src_ip,
    int sendmsg_einval,
    int for_sendmsg_x,
    int with_gso) {
    pion_udp_enc_t enc;
    enc.base = ctrl;
    enc.used = 0;
    int tos = tx->ecn | (tx->dscp << 2);
    (void)encode_src_ip;
    (void)for_sendmsg_x;
    (void)with_gso;
    if (tx->dst_is_ipv4) {
        if (!sendmsg_einval) {
#if defined(__FreeBSD__)
            unsigned char v = (unsigned char)tos;
            enc_push(&enc, IPPROTO_IP, IP_TOS, &v, sizeof(v));
#elif !defined(__NetBSD__)
            int v = tos;
            enc_push(&enc, IPPROTO_IP, IP_TOS, &v, sizeof(v));
#endif
        }
    } else {
        int v = tos;
        enc_push(&enc, IPPROTO_IPV6, IPV6_TCLASS, &v, sizeof(v));
    }
#if defined(PION_UDP_LINUX)
    if (with_gso && tx->segment_size > 0) {
        uint16_t seg = (uint16_t)tx->segment_size;
        enc_push(&enc, SOL_UDP, UDP_SEGMENT, &seg, sizeof(seg));
    }
#endif
    if (tx->src_family == 4) {
#if defined(PION_UDP_APPLE)
        if (for_sendmsg_x) {
            // `sendmsg_x` keeps the upstream IP_RECVDSTADDR encoding.
            struct in_addr a;
            memcpy(&a.s_addr, tx->src, 4);
            enc_push(&enc, IPPROTO_IP, IP_RECVDSTADDR, &a, sizeof(a));
        } else {
            // macOS takes the IPv4 source from IP_PKTINFO and ignores IP_RECVDSTADDR on send.
            struct in_pktinfo pi;
            memset(&pi, 0, sizeof(pi));
            memcpy(&pi.ipi_spec_dst.s_addr, tx->src, 4);
            enc_push(&enc, IPPROTO_IP, IP_PKTINFO, &pi, sizeof(pi));
        }
#elif defined(PION_UDP_LINUX)
        struct in_pktinfo pi;
        memset(&pi, 0, sizeof(pi));
        memcpy(&pi.ipi_spec_dst.s_addr, tx->src, 4);
        enc_push(&enc, IPPROTO_IP, IP_PKTINFO, &pi, sizeof(pi));
#elif (defined(PION_UDP_BSD) || defined(PION_UDP_SOLARISH)) && defined(IP_RECVDSTADDR)
        if (encode_src_ip) {
            struct in_addr a;
            memcpy(&a.s_addr, tx->src, 4);
            enc_push(&enc, IPPROTO_IP, IP_RECVDSTADDR, &a, sizeof(a));
        }
#endif
    } else if (tx->src_family == 6) {
        struct in6_pktinfo pi6;
        memset(&pi6, 0, sizeof(pi6));
        memcpy(&pi6.ipi6_addr, tx->src, 16);
        enc_push(&enc, IPPROTO_IPV6, IPV6_PKTINFO, &pi6, sizeof(pi6));
    }
    return enc.used;
}

static void prepare_msg(
    const pion_udp_tx_t *tx,
    struct msghdr *hdr,
    struct iovec *iov,
    pion_udp_cbuf_t *ctrl,
    int encode_src_ip,
    int sendmsg_einval) {
    memset(hdr, 0, sizeof(*hdr));
    iov->iov_base = (void *)(uintptr_t)tx->data;
    iov->iov_len = tx->len;
    hdr->msg_name = (void *)(uintptr_t)&tx->dst;
    hdr->msg_namelen = tx->dst_len;
    hdr->msg_iov = iov;
    hdr->msg_iovlen = 1;
    size_t used = encode_cmsgs(tx, ctrl->u.bytes, encode_src_ip, sendmsg_einval, 0, 1);
    if (used == 0) {
        // NetBSD insists on a NULL control pointer when there is no control data.
        hdr->msg_control = NULL;
        hdr->msg_controllen = 0;
    } else {
        hdr->msg_control = ctrl->u.bytes;
        hdr->msg_controllen = (socklen_t)used;
    }
}

// Per-datagram metadata decoded from control messages.
typedef struct pion_udp_ctrl_meta {
    int32_t ecn_bits;
    int32_t tclass;
    int32_t dst_family;
    uint8_t dst[16];
    int32_t has_ifindex;
    uint32_t ifindex;
    int32_t stride;
} pion_udp_ctrl_meta_t;

// The payload of `size` bytes is inside both the header's own length and the control buffer the
// kernel filled (`end`), so a header cut short by MSG_CTRUNC is never read past the buffer.
static int cmsg_fits(const struct cmsghdr *cm, size_t size, const uint8_t *end) {
    const uint8_t *p = (const uint8_t *)cm;
    return (size_t)cm->cmsg_len >= (size_t)CMSG_LEN(size) && (size_t)(end - p) >= (size_t)cm->cmsg_len;
}

static void decode_cmsg(const struct cmsghdr *cm, pion_udp_ctrl_meta_t *m, const uint8_t *end) {
    if (cm->cmsg_level == IPPROTO_IP && cm->cmsg_type == IP_TOS && cmsg_fits(cm, 1, end)) {
        uint8_t v = *(const uint8_t *)CMSG_DATA(cm);
        m->ecn_bits = v;
        m->tclass = v;
        return;
    }
#if defined(IP_RECVTOS) && !defined(__OpenBSD__) && !defined(__NetBSD__) && !defined(__DragonFly__) && \
    !defined(PION_UDP_SOLARISH)
    // FreeBSD/macOS deliver the received TOS byte under IP_RECVTOS.
    if (cm->cmsg_level == IPPROTO_IP && cm->cmsg_type == IP_RECVTOS && cmsg_fits(cm, 1, end)) {
        uint8_t v = *(const uint8_t *)CMSG_DATA(cm);
        m->ecn_bits = v;
        m->tclass = v;
        return;
    }
#endif
    if (cm->cmsg_level == IPPROTO_IPV6 && cm->cmsg_type == IPV6_TCLASS) {
#if defined(PION_UDP_APPLE)
        // macOS may report the traffic class as a single byte (broken ABI).
        if ((size_t)cm->cmsg_len == (size_t)CMSG_LEN(1) && cmsg_fits(cm, 1, end)) {
            uint8_t v = *(const uint8_t *)CMSG_DATA(cm);
            m->ecn_bits = v;
            m->tclass = v;
            return;
        }
#endif
        if (cmsg_fits(cm, sizeof(int), end)) {
            int v;
            memcpy(&v, CMSG_DATA(cm), sizeof(v));
            m->ecn_bits = (uint8_t)v;
            m->tclass = (uint8_t)v;
        }
        return;
    }
#if defined(PION_UDP_LINUX)
    if (cm->cmsg_level == IPPROTO_IP && cm->cmsg_type == IP_PKTINFO && cmsg_fits(cm, sizeof(struct in_pktinfo), end)) {
        struct in_pktinfo pi;
        memcpy(&pi, CMSG_DATA(cm), sizeof(pi));
        m->dst_family = 4;
        memcpy(m->dst, &pi.ipi_addr.s_addr, 4);
        m->has_ifindex = 1;
        m->ifindex = (uint32_t)pi.ipi_ifindex;
        return;
    }
    if (cm->cmsg_level == SOL_UDP && cm->cmsg_type == UDP_GRO && cmsg_fits(cm, sizeof(int), end)) {
        int v;
        memcpy(&v, CMSG_DATA(cm), sizeof(v));
        m->stride = v;
        return;
    }
#endif
#if (defined(PION_UDP_BSD) || defined(PION_UDP_APPLE)) && defined(IP_RECVDSTADDR)
    if (cm->cmsg_level == IPPROTO_IP && cm->cmsg_type == IP_RECVDSTADDR && cmsg_fits(cm, sizeof(struct in_addr), end)) {
        struct in_addr a;
        memcpy(&a, CMSG_DATA(cm), sizeof(a));
        m->dst_family = 4;
        memcpy(m->dst, &a.s_addr, 4);
        return;
    }
#endif
    if (cm->cmsg_level == IPPROTO_IPV6 && cm->cmsg_type == IPV6_PKTINFO && cmsg_fits(cm, sizeof(struct in6_pktinfo), end)) {
        struct in6_pktinfo pi6;
        memcpy(&pi6, CMSG_DATA(cm), sizeof(pi6));
        m->dst_family = 6;
        memcpy(m->dst, &pi6.ipi6_addr, 16);
        m->has_ifindex = 1;
        m->ifindex = (uint32_t)pi6.ipi6_ifindex;
        return;
    }
}

// `decode_recv`: writes one metadata record. Returns 0 or PION_UDP_E_BAD_ADDRESS.
static int32_t decode_recv(
    const struct sockaddr_storage *name,
    size_t name_len,
    struct msghdr *hdr,
    size_t len,
    int truncated,
    uint8_t *meta) {
    pion_udp_ctrl_meta_t m;
    memset(&m, 0, sizeof(m));
    m.tclass = -1;
    m.stride = (int32_t)len;
    if (hdr->msg_controllen > PION_UDP_CMSG_LEN) {
        hdr->msg_controllen = PION_UDP_CMSG_LEN;
    }
    const uint8_t *end = (const uint8_t *)hdr->msg_control + hdr->msg_controllen;
    if (hdr->msg_control != NULL && hdr->msg_controllen >= (socklen_t)sizeof(struct cmsghdr)) {
// musl's CMSG_NXTHDR compares size_t with ptrdiff_t.
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#endif
        for (struct cmsghdr *cm = CMSG_FIRSTHDR(hdr); cm != NULL; cm = CMSG_NXTHDR(hdr, cm)) {
            // A zeroed header ends the chain (macOS < 14 recvmsg_x may leave one; CMSG_NXTHDR
            // would otherwise return it forever).
            if ((size_t)cm->cmsg_len < sizeof(struct cmsghdr) ||
                (size_t)(end - (const uint8_t *)cm) < sizeof(struct cmsghdr)) {
                break;
            }
            decode_cmsg(cm, &m, end);
        }
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
    }
    int32_t fam = 0;
    int32_t port = 0;
    int64_t hi = 0;
    int64_t lo = 0;
    uint32_t flow = 0;
    uint32_t scope = 0;
    if (!decode_sockaddr(name, name_len, &fam, &port, &hi, &lo, &flow, &scope)) {
        return PION_UDP_E_BAD_ADDRESS;
    }
    wr_i32(meta + 0, (int32_t)len);
    wr_i32(meta + 4, m.stride);
    wr_i32(meta + 8, fam);
    wr_i32(meta + 12, port);
    wr_i64(meta + 16, hi);
    wr_i64(meta + 24, lo);
    wr_u32(meta + 32, flow);
    wr_u32(meta + 36, scope);
    wr_i32(meta + 40, m.ecn_bits & 3);
    wr_i32(meta + 44, m.tclass);
    wr_i32(meta + 48, m.dst_family);
    wr_i32(meta + 52, m.has_ifindex);
    if (m.dst_family == 4) {
        uint32_t be;
        memcpy(&be, m.dst, 4);
        wr_i64(meta + 56, 0);
        wr_i64(meta + 64, (int64_t)(uint64_t)ntohl(be));
    } else if (m.dst_family == 6) {
        wr_i64(meta + 56, (int64_t)get_be64(m.dst));
        wr_i64(meta + 64, (int64_t)get_be64(m.dst + 8));
    } else {
        wr_i64(meta + 56, 0);
        wr_i64(meta + 64, 0);
    }
    wr_u32(meta + 72, m.ifindex);
    wr_i32(meta + 76, truncated ? 1 : 0);
    return 0;
}

#if defined(PION_UDP_APPLE) || defined(__OpenBSD__) || defined(__NetBSD__)
static ssize_t sendmsg_retry(int fd, const struct msghdr *hdr) {
    for (;;) {
        ssize_t n = sendmsg(fd, hdr, PION_UDP_SEND_FLAGS);
        if (n >= 0 || !is_interrupted(errno)) {
            return n;
        }
    }
}

// `send_single`: one `sendmsg`, EINTR retried, no fallbacks (Apple / OpenBSD / NetBSD).
static int32_t send_single(pion_udp_slot_t *s, const pion_udp_tx_t *tx) {
    struct msghdr hdr;
    struct iovec iov;
    pion_udp_cbuf_t ctrl;
    prepare_msg(tx, &hdr, &iov, &ctrl, 1, a_load32(&s->sendmsg_einval));
    if (sendmsg_retry(s->fd, &hdr) < 0) {
        return os_status(errno);
    }
    return 0;
}
#endif

#if !defined(PION_UDP_APPLE) && !defined(__OpenBSD__) && !defined(__NetBSD__)
// Linux / FreeBSD / others: GSO downgrade on EIO/EINVAL and the IP_TOS EINVAL latch, which is
// only committed once the retry without IP_TOS succeeds (or would block), so an EINVAL caused by
// the destination itself (port 0, route/source mismatch) never disables DSCP/ECN marking.
static int32_t send_linux_like(pion_udp_slot_t *s, const pion_udp_tx_t *tx) {
    struct msghdr hdr;
    struct iovec iov;
    pion_udp_cbuf_t ctrl;
    int trying_einval_fallback = 0;
    prepare_msg(tx, &hdr, &iov, &ctrl, s->encode_src_ip, a_load32(&s->sendmsg_einval));
    for (;;) {
        ssize_t n = sendmsg(s->fd, &hdr, PION_UDP_SEND_FLAGS);
        if (n >= 0) {
            if (trying_einval_fallback) {
                a_store32(&s->sendmsg_einval, 1);
            }
            return 0;
        }
        int e = errno;
        if (is_interrupted(e)) {
            continue;
        }
        if (is_would_block(e)) {
            if (trying_einval_fallback) {
                a_store32(&s->sendmsg_einval, 1);
            }
            return PION_UDP_E_WOULD_BLOCK;
        }
        // Old kernels reject the IP_TOS cmsg with EINVAL: retry once without it (IPv4 and
        // IPv4-mapped destinations only; IPv6 never carries IP_TOS, so a retry would be identical).
        if (e == EINVAL && tx->dst_is_ipv4 && !a_load32(&s->sendmsg_einval) && !trying_einval_fallback) {
            trying_einval_fallback = 1;
            prepare_msg(tx, &hdr, &iov, &ctrl, s->encode_src_ip, 1);
            continue;
        }
#if defined(PION_UDP_LINUX)
        // Some drivers reject GSO only at send time; stop scheduling segmented transmits. Only a
        // segmented send can blame GSO: EIO, or EINVAL that survived the IP_TOS fallback (or had
        // none to try). A plain datagram's EINVAL (port 0, route mismatch) leaves GSO alone.
        if (tx->segment_size > 0 && (e == EIO || e == EINVAL) && a_load32(&s->max_gso_segments) > 1) {
            a_store32(&s->max_gso_segments, 1);
        }
#endif
        return os_status(e);
    }
}
#endif

#if defined(PION_UDP_APPLE)
// Upstream segments `contents` into <= BATCH_SIZE `msghdr_x` entries and ignores the count
// `sendmsg_x` returns. Here a transmit needing more segments than one call carries is rejected,
// a single non-blocking `sendmsg_x` call is made (retrying only `EINTR`), `0` maps to
// `WouldBlock`, and a positive count returns the exact number of segments sent (clamped to `cnt`)
// without blocking or losing progress.
static int32_t send_sendmsg_x_n(pion_udp_slot_t *s, const pion_udp_tx_t *tx, pion_sendmsg_x_fn fn) {
    struct pion_msghdr_x hdrs[PION_UDP_BATCH_MAX];
    struct iovec iovs[PION_UDP_BATCH_MAX];
    pion_udp_cbuf_t ctrls[PION_UDP_BATCH_MAX];
    size_t seg = tx->segment_size > 0 ? (size_t)tx->segment_size : tx->len;
    if (tx->len > 0 && seg > 0 && (tx->len - 1) / seg + 1 > PION_UDP_BATCH_MAX) {
        return PION_UDP_E_INVALID_INPUT;
    }
    int einval = a_load32(&s->sendmsg_einval);
    unsigned int cnt = 0;
    size_t off = 0;
    memset(hdrs, 0, sizeof(hdrs));
    do {
        size_t chunk = tx->len - off < seg ? tx->len - off : seg;
        // No pointer arithmetic on a NULL (zero-length) payload.
        iovs[cnt].iov_base = tx->data == NULL ? NULL : (void *)(uintptr_t)(tx->data + off);
        iovs[cnt].iov_len = chunk;
        hdrs[cnt].msg_name = (void *)(uintptr_t)&tx->dst;
        hdrs[cnt].msg_namelen = tx->dst_len;
        hdrs[cnt].msg_iov = &iovs[cnt];
        hdrs[cnt].msg_iovlen = 1;
        size_t used = encode_cmsgs(tx, ctrls[cnt].u.bytes, 1, einval, 1, 0);
        hdrs[cnt].msg_control = used ? ctrls[cnt].u.bytes : NULL;
        hdrs[cnt].msg_controllen = (socklen_t)used;
        hdrs[cnt].msg_datalen = chunk;
        cnt++;
        off += chunk;
    } while (off < tx->len && cnt < PION_UDP_BATCH_MAX);
    for (;;) {
        ssize_t n = fn(s->fd, hdrs, cnt, 0);
        if (n > 0) {
            return n > (ssize_t)cnt ? (int32_t)cnt : (int32_t)n;
        }
        if (n == 0) {
            return PION_UDP_E_WOULD_BLOCK;
        }
        if (is_interrupted(errno)) {
            continue;
        }
        return os_status(errno);
    }
}
#endif

static int32_t send_tx(pion_udp_slot_t *s, const pion_udp_tx_t *tx) {
#if defined(PION_UDP_APPLE)
    if (a_load32(&s->apple_fast)) {
        pion_sendmsg_x_fn fn = apple_sendmsg_x();
        if (fn != NULL) {
            int32_t rc = send_sendmsg_x_n(s, tx, fn);
            return rc > 0 ? 0 : rc;
        }
        apple_disable_fast(s);
    }
    return send_single(s, tx);
#elif defined(__OpenBSD__) || defined(__NetBSD__)
    return send_single(s, tx);
#else
    return send_linux_like(s, tx);
#endif
}

#if defined(PION_UDP_LINUX)
static int32_t recv_mmsg(pion_udp_slot_t *s, uint8_t *buf, size_t slot, int n, uint8_t *meta) {
    struct mmsghdr hdrs[PION_UDP_BATCH_MAX];
    struct sockaddr_storage names[PION_UDP_BATCH_MAX];
    pion_udp_cbuf_t ctrls[PION_UDP_BATCH_MAX];
    struct iovec iovs[PION_UDP_BATCH_MAX];
    for (int i = 0; i < n; i++) {
        // decode_sockaddr only reads within the msg_namelen the kernel returns; resetting the
        // family keeps a short or missing name from ever decoding as a stale address without
        // clearing 4 KiB per call.
        names[i].ss_family = AF_UNSPEC;
        memset(&hdrs[i], 0, sizeof(hdrs[i]));
        iovs[i].iov_base = buf + (size_t)i * slot;
        iovs[i].iov_len = slot;
        hdrs[i].msg_hdr.msg_name = &names[i];
        hdrs[i].msg_hdr.msg_namelen = (socklen_t)sizeof(names[i]);
        hdrs[i].msg_hdr.msg_iov = &iovs[i];
        hdrs[i].msg_hdr.msg_iovlen = 1;
        hdrs[i].msg_hdr.msg_control = ctrls[i].u.bytes;
        hdrs[i].msg_hdr.msg_controllen = PION_UDP_CMSG_LEN;
        hdrs[i].msg_hdr.msg_flags = 0;
    }
    int r;
    for (;;) {
        r = recvmmsg(s->fd, hdrs, (unsigned int)n, 0, NULL);
        if (r >= 0 || !is_interrupted(errno)) {
            break;
        }
    }
    if (r < 0) {
        return os_status(errno);
    }
    for (int i = 0; i < r; i++) {
        if (hdrs[i].msg_len == 0 && hdrs[i].msg_hdr.msg_namelen == 0) {
            // Zero-byte nameless read: end of stream after shutdown(SHUT_RD), not a datagram.
            return i == 0 ? PION_UDP_E_WOULD_BLOCK : i;
        }
        int32_t rc = decode_recv(&names[i], hdrs[i].msg_hdr.msg_namelen, &hdrs[i].msg_hdr, hdrs[i].msg_len,
                                 (hdrs[i].msg_hdr.msg_flags & MSG_TRUNC) != 0, meta + (size_t)i * PION_UDP_META_SIZE);
        if (rc != 0) {
            return rc;
        }
    }
    return r;
}
#endif

#if !defined(PION_UDP_LINUX)
// `recv_single`: resets the header on every attempt and checks errors before MSG_TRUNC so a
// truncated datagram followed by EAGAIN cannot spin; a zero-byte nameless read
// (SS_CANTRCVMORE after shutdown) maps to WouldBlock instead of decoding an empty sockaddr.
static int32_t recv_single(pion_udp_slot_t *s, uint8_t *buf, size_t slot, uint8_t *meta) {
    struct sockaddr_storage name;
    pion_udp_cbuf_t ctrl;
    struct msghdr hdr;
    struct iovec iov;
    ssize_t n;
    for (;;) {
        memset(&hdr, 0, sizeof(hdr));
        memset(&name, 0, sizeof(name));
        iov.iov_base = buf;
        iov.iov_len = slot;
        hdr.msg_name = &name;
        hdr.msg_namelen = (socklen_t)sizeof(name);
        hdr.msg_iov = &iov;
        hdr.msg_iovlen = 1;
        hdr.msg_control = ctrl.u.bytes;
        hdr.msg_controllen = PION_UDP_CMSG_LEN;
        hdr.msg_flags = 0;
        n = recvmsg(s->fd, &hdr, 0);
        if (n < 0) {
            if (is_interrupted(errno)) {
                continue;
            }
            return os_status(errno);
        }
        if (hdr.msg_flags & MSG_TRUNC) {
            continue;
        }
        if (n == 0 && hdr.msg_namelen == 0) {
            return PION_UDP_E_WOULD_BLOCK;
        }
        break;
    }
    int32_t rc = decode_recv(&name, hdr.msg_namelen, &hdr, (size_t)n, 0, meta);
    return rc != 0 ? rc : 1;
}
#endif

#if defined(PION_UDP_APPLE)
static int32_t recv_recvmsg_x(pion_udp_slot_t *s, uint8_t *buf, size_t slot, int n, uint8_t *meta, pion_recvmsg_x_fn fn) {
    struct pion_msghdr_x hdrs[PION_UDP_BATCH_MAX];
    struct sockaddr_storage names[PION_UDP_BATCH_MAX];
    // recvmsg_x on macOS 10.15 does not rewrite msg_controllen: zero the control buffers so a
    // stale header is never decoded (a zeroed header ends the chain).
    pion_udp_cbuf_t ctrls[PION_UDP_BATCH_MAX];
    struct iovec iovs[PION_UDP_BATCH_MAX];
    memset(hdrs, 0, sizeof(hdrs[0]) * (size_t)n);
    memset(ctrls, 0, sizeof(ctrls[0]) * (size_t)n);
    memset(names, 0, sizeof(names[0]) * (size_t)n);
    for (int i = 0; i < n; i++) {
        iovs[i].iov_base = buf + (size_t)i * slot;
        iovs[i].iov_len = slot;
        hdrs[i].msg_name = &names[i];
        hdrs[i].msg_namelen = (socklen_t)sizeof(names[i]);
        hdrs[i].msg_iov = &iovs[i];
        hdrs[i].msg_iovlen = 1;
        hdrs[i].msg_control = ctrls[i].u.bytes;
        hdrs[i].msg_controllen = PION_UDP_CMSG_LEN;
        hdrs[i].msg_flags = 0;
        hdrs[i].msg_datalen = slot;
    }
    ssize_t r;
    for (;;) {
        r = fn(s->fd, hdrs, (unsigned int)n, 0);
        if (r >= 0 || !is_interrupted(errno)) {
            break;
        }
    }
    if (r < 0) {
        return os_status(errno);
    }
    // recvmsg_x returns 0 on SS_CANTRCVMORE (e.g. after shutdown(SHUT_RD)): report WouldBlock so
    // callers treating Ok(0) as readiness do not busy-loop.
    if (r == 0) {
        return PION_UDP_E_WOULD_BLOCK;
    }
    for (ssize_t i = 0; i < r; i++) {
        struct msghdr view;
        memset(&view, 0, sizeof(view));
        view.msg_control = hdrs[i].msg_control;
        view.msg_controllen = hdrs[i].msg_controllen;
        if (view.msg_controllen > PION_UDP_CMSG_LEN) {
            view.msg_controllen = PION_UDP_CMSG_LEN;
        }
        size_t len = hdrs[i].msg_datalen;
        int truncated = (hdrs[i].msg_flags & MSG_TRUNC) != 0;
        if (len > slot) {
            len = slot;
            truncated = 1;
        }
        int32_t rc = decode_recv(&names[i], hdrs[i].msg_namelen, &view, len, truncated,
                                 meta + (size_t)i * PION_UDP_META_SIZE);
        if (rc != 0) {
            return rc;
        }
    }
    return (int32_t)r;
}
#endif

#endif // !_WIN32

// ---------------------------------------------------------------------------------------------
// Windows datapath
// ---------------------------------------------------------------------------------------------

#if defined(_WIN32)
typedef struct pion_udp_wcbuf {
    union {
        WSACMSGHDR align;
        uint64_t a64;
        uint8_t bytes[PION_UDP_CMSG_LEN];
    } u;
} pion_udp_wcbuf_t;

static void wenc_push(uint8_t *base, size_t *used, int level, int type, const void *value, size_t size) {
    size_t space = WSA_CMSG_SPACE(size);
    if (*used + space > PION_UDP_CMSG_LEN) {
        return;
    }
    WSACMSGHDR *cm = (WSACMSGHDR *)(void *)(base + *used);
    memset(cm, 0, space);
    cm->cmsg_level = level;
    cm->cmsg_type = type;
    cm->cmsg_len = WSA_CMSG_LEN(size);
    memcpy(WSA_CMSG_DATA(cm), value, size);
    *used += space;
}

static int32_t send_tx(pion_udp_slot_t *s, const pion_udp_tx_t *tx) {
    pion_udp_wcbuf_t ctrl;
    size_t used = 0;
    if (tx->src_family == 4 && s->pktinfo_v4_enabled) {
        IN_PKTINFO pi;
        memset(&pi, 0, sizeof(pi));
        memcpy(&pi.ipi_addr, tx->src, 4);
        wenc_push(ctrl.u.bytes, &used, IPPROTO_IP, IP_PKTINFO, &pi, sizeof(pi));
    } else if (tx->src_family == 6 && s->pktinfo_v6_enabled) {
        IN6_PKTINFO pi6;
        memset(&pi6, 0, sizeof(pi6));
        memcpy(&pi6.ipi6_addr, tx->src, 16);
        wenc_push(ctrl.u.bytes, &used, IPPROTO_IPV6, IPV6_PKTINFO, &pi6, sizeof(pi6));
    }
    INT ecn = tx->ecn;
    if (tx->dst_is_ipv4) {
        if (s->ecn_v4_enabled) {
            wenc_push(ctrl.u.bytes, &used, IPPROTO_IP, IP_ECN, &ecn, sizeof(ecn));
        }
    } else if (s->ecn_v6_enabled) {
        wenc_push(ctrl.u.bytes, &used, IPPROTO_IPV6, IPV6_ECN, &ecn, sizeof(ecn));
    }
    if (tx->segment_size > 0) {
        DWORD seg = (DWORD)tx->segment_size;
        wenc_push(ctrl.u.bytes, &used, IPPROTO_UDP, UDP_SEND_MSG_SIZE, &seg, sizeof(seg));
    }
    WSABUF data;
    data.buf = (CHAR *)(uintptr_t)tx->data;
    data.len = (ULONG)tx->len;
    WSAMSG msg;
    memset(&msg, 0, sizeof(msg));
    msg.name = (LPSOCKADDR)(uintptr_t)&tx->dst;
    msg.namelen = (INT)tx->dst_len;
    msg.lpBuffers = &data;
    msg.dwBufferCount = 1;
    msg.Control.buf = used ? (CHAR *)ctrl.u.bytes : NULL;
    msg.Control.len = (ULONG)used;
    DWORD sent = 0;
    if (WSASendMsg(s->fd, &msg, 0, &sent, NULL, NULL) == 0) {
        return 0;
    }
    int e = last_error();
    if (e == WSAEINVAL && tx->segment_size > 0 && a_load32(&s->max_gso_segments) > 1) {
        // Some Windows versions advertise USO but fail the send: stop segmenting.
        a_store32(&s->max_gso_segments, 1);
    }
    return os_status(e);
}

// The payload of `size` bytes lies inside the header's own length and the returned control
// buffer.
static int wcmsg_fits(const WSACMSGHDR *cm, size_t size, const uint8_t *end) {
    const uint8_t *p = (const uint8_t *)cm;
    return (size_t)cm->cmsg_len >= (size_t)WSA_CMSG_LEN(size) && (size_t)(end - p) >= (size_t)cm->cmsg_len;
}

static int32_t recv_single(pion_udp_slot_t *s, uint8_t *buf, size_t slot, uint8_t *meta) {
    pion_udp_wcbuf_t ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    SOCKADDR_INET source;
    memset(&source, 0, sizeof(source));
    WSABUF data;
    data.buf = (CHAR *)buf;
    data.len = (ULONG)slot;
    WSAMSG msg;
    memset(&msg, 0, sizeof(msg));
    msg.name = (LPSOCKADDR)&source;
    msg.namelen = (INT)sizeof(source);
    msg.lpBuffers = &data;
    msg.dwBufferCount = 1;
    msg.Control.buf = (CHAR *)ctrl.u.bytes;
    msg.Control.len = PION_UDP_CMSG_LEN;
    DWORD len = 0;
    if (g_wsarecvmsg(s->fd, &msg, &len, NULL, NULL) != 0) {
        return os_status(last_error());
    }
    int32_t ecn = 0;
    int32_t dst_family = 0;
    uint8_t dst[16];
    memset(dst, 0, sizeof(dst));
    int32_t has_ifindex = 0;
    uint32_t ifindex = 0;
    uint32_t stride = len;
    if (msg.Control.len > PION_UDP_CMSG_LEN) {
        msg.Control.len = PION_UDP_CMSG_LEN;
    }
    const uint8_t *cend = ctrl.u.bytes + msg.Control.len;
    for (WSACMSGHDR *cm = WSA_CMSG_FIRSTHDR(&msg); cm != NULL; cm = WSA_CMSG_NXTHDR(&msg, cm)) {
        if (cm->cmsg_len < sizeof(WSACMSGHDR) || (size_t)(cend - (const uint8_t *)cm) < sizeof(WSACMSGHDR)) {
            break;
        }
        if (cm->cmsg_level == IPPROTO_IP && cm->cmsg_type == IP_PKTINFO && s->pktinfo_v4_enabled &&
            wcmsg_fits(cm, sizeof(IN_PKTINFO), cend)) {
            IN_PKTINFO pi;
            memcpy(&pi, WSA_CMSG_DATA(cm), sizeof(pi));
            dst_family = 4;
            memcpy(dst, &pi.ipi_addr, 4);
            has_ifindex = 1;
            ifindex = (uint32_t)pi.ipi_ifindex;
        } else if (cm->cmsg_level == IPPROTO_IPV6 && cm->cmsg_type == IPV6_PKTINFO && s->pktinfo_v6_enabled &&
                   wcmsg_fits(cm, sizeof(IN6_PKTINFO), cend)) {
            IN6_PKTINFO pi6;
            memcpy(&pi6, WSA_CMSG_DATA(cm), sizeof(pi6));
            dst_family = 6;
            memcpy(dst, &pi6.ipi6_addr, 16);
            has_ifindex = 1;
            ifindex = (uint32_t)pi6.ipi6_ifindex;
        } else if (((cm->cmsg_level == IPPROTO_IP && cm->cmsg_type == IP_ECN) ||
                    (cm->cmsg_level == IPPROTO_IPV6 && cm->cmsg_type == IPV6_ECN)) &&
                   wcmsg_fits(cm, sizeof(INT), cend)) {
            INT v;
            memcpy(&v, WSA_CMSG_DATA(cm), sizeof(v));
            ecn = v;
        } else if (cm->cmsg_level == IPPROTO_UDP && cm->cmsg_type == UDP_COALESCED_INFO &&
                   wcmsg_fits(cm, sizeof(DWORD), cend)) {
            DWORD v;
            memcpy(&v, WSA_CMSG_DATA(cm), sizeof(v));
            stride = v;
        }
    }
    struct sockaddr_storage ss;
    memset(&ss, 0, sizeof(ss));
    memcpy(&ss, &source, sizeof(source) < sizeof(ss) ? sizeof(source) : sizeof(ss));
    int32_t fam = 0;
    int32_t port = 0;
    int64_t hi = 0;
    int64_t lo = 0;
    uint32_t flow = 0;
    uint32_t scope = 0;
    size_t name_len = msg.namelen > 0 ? (size_t)msg.namelen : 0;
    if (!decode_sockaddr(&ss, name_len, &fam, &port, &hi, &lo, &flow, &scope)) {
        return PION_UDP_E_BAD_ADDRESS;
    }
    wr_i32(meta + 0, (int32_t)len);
    wr_i32(meta + 4, (int32_t)stride);
    wr_i32(meta + 8, fam);
    wr_i32(meta + 12, port);
    wr_i64(meta + 16, hi);
    wr_i64(meta + 24, lo);
    wr_u32(meta + 32, flow);
    wr_u32(meta + 36, scope);
    wr_i32(meta + 40, ecn & 3);
    wr_i32(meta + 44, -1);
    wr_i32(meta + 48, dst_family);
    wr_i32(meta + 52, has_ifindex);
    if (dst_family == 4) {
        uint32_t be;
        memcpy(&be, dst, 4);
        wr_i64(meta + 56, 0);
        wr_i64(meta + 64, (int64_t)(uint64_t)ntohl(be));
    } else if (dst_family == 6) {
        wr_i64(meta + 56, (int64_t)get_be64(dst));
        wr_i64(meta + 64, (int64_t)get_be64(dst + 8));
    } else {
        wr_i64(meta + 56, 0);
        wr_i64(meta + 64, 0);
    }
    wr_u32(meta + 72, ifindex);
    wr_i32(meta + 76, (msg.dwFlags & MSG_TRUNC) ? 1 : 0);
    return 1;
}
#endif

// ---------------------------------------------------------------------------------------------
// Public send / recv
// ---------------------------------------------------------------------------------------------

#if !defined(PION_UDP_APPLE) && !defined(__OpenBSD__) && !defined(__NetBSD__)
static int32_t tx_segment_count(const pion_udp_tx_t *tx) {
    if (tx->segment_size <= 0 || tx->len == 0) {
        return 1;
    }
    size_t seg = (size_t)tx->segment_size;
    size_t cnt = (tx->len - 1) / seg + 1;
    return cnt > (size_t)INT32_MAX ? INT32_MAX : (int32_t)cnt;
}
#endif

static int32_t send_tx_segments(pion_udp_slot_t *s, const pion_udp_tx_t *tx) {
    if (tx->segment_size > 0 && a_load32(&s->max_gso_segments) <= 1) {
        return PION_UDP_E_INVALID_INPUT;
    }
#if defined(PION_UDP_APPLE)
    if (a_load32(&s->apple_fast)) {
        pion_sendmsg_x_fn fn = apple_sendmsg_x();
        if (fn != NULL) {
            return send_sendmsg_x_n(s, tx, fn);
        }
        apple_disable_fast(s);
    }
    if (tx->segment_size > 0) {
        return PION_UDP_E_INVALID_INPUT;
    }
    int32_t rc = send_single(s, tx);
    return rc == 0 ? 1 : rc;
#elif defined(__OpenBSD__) || defined(__NetBSD__)
    if (tx->segment_size > 0) {
        return PION_UDP_E_INVALID_INPUT;
    }
    int32_t rc = send_single(s, tx);
    return rc == 0 ? 1 : rc;
#elif defined(PION_UDP_LINUX)
    int32_t rc = send_linux_like(s, tx);
    return rc == 0 ? tx_segment_count(tx) : rc;
#elif defined(_WIN32)
    int32_t rc = send_tx(s, tx);
    return rc == 0 ? tx_segment_count(tx) : rc;
#else
    int32_t rc = send_linux_like(s, tx);
    return rc == 0 ? tx_segment_count(tx) : rc;
#endif
}

int32_t pion_udp_send(
    int64_t sock,
    int32_t family,
    int64_t ip_hi,
    int64_t ip_lo,
    int32_t port,
    uint32_t scope_id,
    int32_t ecn,
    int32_t src_family,
    int64_t src_hi,
    int64_t src_lo,
    int32_t segment_size,
    int32_t dscp,
    const uint8_t *data,
    int64_t len) {
    pion_udp_tx_t tx;
    int32_t rc = fill_tx(&tx, family, ip_hi, ip_lo, port, scope_id, ecn, src_family, src_hi, src_lo,
                         segment_size, dscp, data, len);
    if (rc != 0) {
        return rc;
    }
    pion_udp_slot_t *s = acquire(sock);
    if (s == NULL) {
        return PION_UDP_E_BAD_HANDLE;
    }
    rc = send_tx(s, &tx);
    release(s);
    return rc;
}

int32_t pion_udp_send_segments(
    int64_t sock,
    int32_t family,
    int64_t ip_hi,
    int64_t ip_lo,
    int32_t port,
    uint32_t scope_id,
    int32_t ecn,
    int32_t src_family,
    int64_t src_hi,
    int64_t src_lo,
    int32_t segment_size,
    int32_t dscp,
    const uint8_t *data,
    int64_t len) {
    pion_udp_tx_t tx;
    int32_t rc = fill_tx(&tx, family, ip_hi, ip_lo, port, scope_id, ecn, src_family, src_hi, src_lo,
                         segment_size, dscp, data, len);
    if (rc != 0) {
        return rc;
    }
    pion_udp_slot_t *s = acquire(sock);
    if (s == NULL) {
        return PION_UDP_E_BAD_HANDLE;
    }
    rc = send_tx_segments(s, &tx);
    release(s);
    return rc;
}

static int32_t fill_tx_desc(pion_udp_tx_t *tx, const uint8_t *d, const uint8_t *data, int64_t data_len, int32_t dscp) {
    int64_t off = rd_i64(d + 56);
    int64_t len = rd_i64(d + 64);
    if (off < 0 || len < 0 || off > data_len || len > data_len - off) {
        return PION_UDP_E_INVALID_INPUT;
    }
    return fill_tx(tx, rd_i32(d + 0), rd_i64(d + 8), rd_i64(d + 16), rd_i32(d + 4), rd_u32(d + 24), rd_i32(d + 28),
                   rd_i32(d + 32), rd_i64(d + 40), rd_i64(d + 48), 0, dscp, data == NULL ? NULL : data + off, len);
}

int32_t pion_udp_send_batch(
    int64_t sock,
    const uint8_t *descs,
    int32_t count,
    const uint8_t *data,
    int64_t data_len,
    int32_t dscp) {
    if (descs == NULL || count <= 0 || count > PION_UDP_BATCH_MAX || data_len < 0 || (data == NULL && data_len > 0)) {
        return PION_UDP_E_INVALID_INPUT;
    }
    pion_udp_tx_t txs[PION_UDP_BATCH_MAX];
    for (int32_t i = 0; i < count; i++) {
        int32_t rc = fill_tx_desc(&txs[i], descs + (size_t)i * PION_UDP_TX_DESC_SIZE, data, data_len, dscp);
        if (rc != 0) {
            return rc;
        }
    }
    pion_udp_slot_t *s = acquire(sock);
    if (s == NULL) {
        return PION_UDP_E_BAD_HANDLE;
    }
    int32_t result = 0;
#if defined(PION_UDP_LINUX)
    {
        struct mmsghdr hdrs[PION_UDP_BATCH_MAX];
        struct iovec iovs[PION_UDP_BATCH_MAX];
        pion_udp_cbuf_t ctrls[PION_UDP_BATCH_MAX];
        int einval = a_load32(&s->sendmsg_einval);
        int trying_einval_fallback = 0;
        for (int32_t i = 0; i < count; i++) {
            prepare_msg(&txs[i], &hdrs[i].msg_hdr, &iovs[i], &ctrls[i], s->encode_src_ip, einval);
            hdrs[i].msg_len = 0;
        }
        for (;;) {
            int r = sendmmsg(s->fd, hdrs, (unsigned int)count, PION_UDP_SEND_FLAGS);
            if (r > 0) {
                if (trying_einval_fallback) {
                    a_store32(&s->sendmsg_einval, 1);
                }
                result = r;
                break;
            }
            int e = r == 0 ? EAGAIN : errno;
            if (is_interrupted(e)) {
                continue;
            }
            if (is_would_block(e)) {
                if (trying_einval_fallback) {
                    a_store32(&s->sendmsg_einval, 1);
                }
                result = PION_UDP_E_WOULD_BLOCK;
                break;
            }
            // sendmmsg fails as a whole only on its first datagram: retry without IP_TOS only
            // when that datagram carried one.
            if (e == EINVAL && txs[0].dst_is_ipv4 && !einval && !trying_einval_fallback) {
                trying_einval_fallback = 1;
                for (int32_t i = 0; i < count; i++) {
                    prepare_msg(&txs[i], &hdrs[i].msg_hdr, &iovs[i], &ctrls[i], s->encode_src_ip, 1);
                }
                continue;
            }
            result = os_status(e);
            break;
        }
    }
#elif defined(PION_UDP_APPLE)
    pion_sendmsg_x_fn fn = a_load32(&s->apple_fast) ? apple_sendmsg_x() : NULL;
    if (a_load32(&s->apple_fast) && fn == NULL) {
        apple_disable_fast(s);
    }
    if (fn != NULL) {
        struct pion_msghdr_x hdrs[PION_UDP_BATCH_MAX];
        struct iovec iovs[PION_UDP_BATCH_MAX];
        pion_udp_cbuf_t ctrls[PION_UDP_BATCH_MAX];
        int einval = a_load32(&s->sendmsg_einval);
        memset(hdrs, 0, sizeof(hdrs[0]) * (size_t)count);
        for (int32_t i = 0; i < count; i++) {
            iovs[i].iov_base = (void *)(uintptr_t)txs[i].data;
            iovs[i].iov_len = txs[i].len;
            hdrs[i].msg_name = &txs[i].dst;
            hdrs[i].msg_namelen = txs[i].dst_len;
            hdrs[i].msg_iov = &iovs[i];
            hdrs[i].msg_iovlen = 1;
            size_t used = encode_cmsgs(&txs[i], ctrls[i].u.bytes, 1, einval, 1, 0);
            hdrs[i].msg_control = used ? ctrls[i].u.bytes : NULL;
            hdrs[i].msg_controllen = (socklen_t)used;
            hdrs[i].msg_datalen = txs[i].len;
        }
        for (;;) {
            ssize_t r = fn(s->fd, hdrs, (unsigned int)count, 0);
            if (r > 0) {
                result = r > (ssize_t)count ? count : (int32_t)r;
                break;
            }
            int e = r == 0 ? EAGAIN : errno;
            if (is_interrupted(e)) {
                continue;
            }
            result = os_status(e);
            break;
        }
    } else {
        for (int32_t i = 0; i < count; i++) {
            int32_t rc = send_tx(s, &txs[i]);
            if (rc != 0) {
                result = i > 0 ? i : rc;
                break;
            }
            result = i + 1;
        }
    }
#else
    for (int32_t i = 0; i < count; i++) {
        int32_t rc = send_tx(s, &txs[i]);
        if (rc != 0) {
            result = i > 0 ? i : rc;
            break;
        }
        result = i + 1;
    }
#endif
    release(s);
    return result;
}

int32_t pion_udp_recv(
    int64_t sock,
    uint8_t *buf,
    int64_t buf_len,
    int64_t slot_size,
    int32_t max_msgs,
    uint8_t *meta) {
    if (buf == NULL || meta == NULL || max_msgs <= 0 || slot_size <= 0 || slot_size > INT32_MAX ||
        buf_len < slot_size) {
        return PION_UDP_E_INVALID_INPUT;
    }
    int n = max_msgs < PION_UDP_BATCH_MAX ? max_msgs : PION_UDP_BATCH_MAX;
    if ((int64_t)n > buf_len / slot_size) {
        n = (int)(buf_len / slot_size);
    }
    pion_udp_slot_t *s = acquire(sock);
    if (s == NULL) {
        return PION_UDP_E_BAD_HANDLE;
    }
    int32_t rc;
#if defined(PION_UDP_LINUX)
    rc = recv_mmsg(s, buf, (size_t)slot_size, n, meta);
#elif defined(PION_UDP_APPLE)
    pion_recvmsg_x_fn fn = a_load32(&s->apple_fast) ? apple_recvmsg_x() : NULL;
    if (fn != NULL) {
        rc = recv_recvmsg_x(s, buf, (size_t)slot_size, n, meta, fn);
    } else {
        if (a_load32(&s->apple_fast)) {
            apple_disable_fast(s);
        }
        rc = recv_single(s, buf, (size_t)slot_size, meta);
    }
#else
    (void)n;
    rc = recv_single(s, buf, (size_t)slot_size, meta);
#endif
    release(s);
    return rc;
}

// ---------------------------------------------------------------------------------------------
// Messages
// ---------------------------------------------------------------------------------------------

#if !defined(_WIN32)
static const char *strerror_gnu(char *r, char *buf) {
    return r != NULL ? r : buf;
}
static const char *strerror_xsi(int r, char *buf) {
    return (r == 0 && buf[0] != '\0') ? buf : "unknown error";
}
#endif

void *pion_udp_strerror(int32_t code, int64_t *out_len) {
    char tmp[256];
    const char *msg = NULL;
    switch (code) {
    case 0:
        msg = "ok";
        break;
    case PION_UDP_E_WOULD_BLOCK:
        msg = "operation would block";
        break;
    case PION_UDP_E_BAD_HANDLE:
        msg = "invalid or closed UDP socket handle";
        break;
    case PION_UDP_E_INVALID_INPUT:
        msg = "invalid argument";
        break;
    case PION_UDP_E_NOMEM:
        msg = "out of memory";
        break;
    case PION_UDP_E_TABLE_FULL:
        msg = "UDP socket table is full";
        break;
    case PION_UDP_E_UNSUPPORTED:
        msg = "operation not supported on this platform";
        break;
    case PION_UDP_E_BAD_ADDRESS:
        msg = "invalid or unsupported socket address";
        break;
    default:
        break;
    }
    if (msg == NULL) {
        int os = code <= PION_UDP_E_OS_BASE ? (int)(PION_UDP_E_OS_BASE - code) : 0;
#if defined(_WIN32)
        snprintf(tmp, sizeof(tmp), "os error %d", os);
#else
        char sys[200];
        sys[0] = '\0';
        // Thread-safe strerror_r: _Generic picks the GNU (char *) or XSI (int) variant by its
        // return type, whichever the libc declares.
        const char *text = _Generic(strerror_r(os, sys, sizeof(sys)), char *: strerror_gnu, int: strerror_xsi)(
            strerror_r(os, sys, sizeof(sys)), sys);
        snprintf(tmp, sizeof(tmp), "%s (os error %d)", text, os);
#endif
        msg = tmp;
    }
    size_t len = strlen(msg);
    void *out = malloc(len == 0 ? 1 : len);
    if (out == NULL) {
        if (out_len != NULL) {
            *out_len = 0;
        }
        return NULL;
    }
    memcpy(out, msg, len);
    if (out_len != NULL) {
        *out_len = (int64_t)len;
    }
    return out;
}

void pion_udp_free(void *ptr) { free(ptr); }
