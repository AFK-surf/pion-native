// Standalone C11 test suite for pion_udp.{h,c}: a 1:1 port of the upstream QUIC UDP datapath
// tests (basic, src_ip, ECN v4/v6/dual-stack/v4-mapped, GSO, socket buffers, ICMP-unreachable
// recv survival, Apple fast datapath, recvmsg_x/recvmsg after SHUT_RD, truncated datagrams,
// effective segment size) plus handle-safety, DSCP, batch, poll, poller and close-race tests.
//
//   cc -std=c11 -O2 -Wall -Wextra -Werror pion_udp.c pion_udp_test.c -lpthread -o t && ./t
//   (also with -fsanitize=address,undefined and -fsanitize=thread)
//   ./t poller    runs only the tests whose name starts with "poller" (MinGW: link -lws2_32)

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "pion_udp.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/resource.h>
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(PION_UDP_TESTING)
extern int32_t pion_udp_test_poller_os_polls(void);
extern void pion_udp_test_set_wake_fault(int32_t status, int32_t count);
extern int32_t pion_udp_test_wake_faults_left(void);
extern int32_t pion_udp_test_wake_faults_met(void);
extern void pion_udp_test_cut_channel(int64_t poller);
#if defined(_WIN32)
extern int32_t pion_udp_test_last_ports(void);
extern int32_t pion_udp_test_ports_refused(void);
#endif
#endif

static int g_checks = 0;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        __atomic_fetch_add(&g_checks, 1, __ATOMIC_RELAXED);                    \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);    \
            fprintf(stderr, __VA_ARGS__);                                      \
            fprintf(stderr, "\n");                                             \
            exit(1);                                                           \
        }                                                                      \
    } while (0)

#define V4_LOCALHOST ((int64_t)0x7F000001)
#define V6_LOCALHOST_LO ((int64_t)1)
#define V4_MAPPED_LOCALHOST_LO ((int64_t)0x0000FFFF7F000001LL)

typedef struct addr {
    int32_t family;
    int32_t port;
    int64_t hi;
    int64_t lo;
    uint32_t scope;
} addr_t;

static int32_t rd32(const uint8_t *p) {
    int32_t v;
    memcpy(&v, p, 4);
    return v;
}
static int64_t rd64(const uint8_t *p) {
    int64_t v;
    memcpy(&v, p, 8);
    return v;
}
static void wr32(uint8_t *p, int32_t v) { memcpy(p, &v, 4); }
static void wr64(uint8_t *p, int64_t v) { memcpy(p, &v, 8); }

static addr_t local_addr(int64_t s) {
    uint8_t rec[PION_UDP_ADDR_SIZE];
    int32_t rc = pion_udp_local_addr(s, rec);
    CHECK(rc == 0, "local_addr rc=%d", rc);
    addr_t a;
    a.family = rd32(rec);
    a.port = rd32(rec + 4);
    a.hi = rd64(rec + 8);
    a.lo = rd64(rec + 16);
    a.scope = (uint32_t)rd32(rec + 24);
    return a;
}

static int64_t bind_v4(void) { return pion_udp_bind(4, 0, V4_LOCALHOST, 0, 0, -1); }
static int64_t bind_v6(void) { return pion_udp_bind(6, 0, V6_LOCALHOST_LO, 0, 0, -1); }
// `UdpSocket::bind((Ipv6Addr::LOCALHOST, 0)).or_else(|_| bind((Ipv4Addr::LOCALHOST, 0)))`
static int64_t bind_v6_or_v4(void) {
    int64_t s = bind_v6();
    if (s <= 0) {
        s = bind_v4();
    }
    CHECK(s > 0, "bind failed: %lld", (long long)s);
    return s;
}

typedef struct meta {
    int32_t len;
    int32_t stride;
    int32_t family;
    int32_t port;
    int64_t hi;
    int64_t lo;
    int32_t ecn;
    int32_t tclass;
    int32_t dst_family;
    int64_t dst_hi;
    int64_t dst_lo;
    int32_t has_ifindex;
    int32_t truncated;
} meta_t;

static meta_t read_meta(const uint8_t *m) {
    meta_t r;
    r.len = rd32(m);
    r.stride = rd32(m + 4);
    r.family = rd32(m + 8);
    r.port = rd32(m + 12);
    r.hi = rd64(m + 16);
    r.lo = rd64(m + 24);
    r.ecn = rd32(m + 40);
    r.tclass = rd32(m + 44);
    r.dst_family = rd32(m + 48);
    r.has_ifindex = rd32(m + 52);
    r.dst_hi = rd64(m + 56);
    r.dst_lo = rd64(m + 64);
    r.truncated = rd32(m + 76) & 1;
    return r;
}

static int32_t send_simple(int64_t s, addr_t dst, int32_t ecn, const uint8_t *data, int64_t len, int32_t seg) {
    return pion_udp_send(s, dst.family, dst.hi, dst.lo, dst.port, dst.scope, ecn, 0, 0, 0, seg, -1, data, len);
}

// Blocking receive of one batch: waits up to 5 s for readability.
static int32_t recv_wait(int64_t s, uint8_t *buf, int64_t slot, int32_t max_msgs, uint8_t *meta) {
    for (int attempt = 0; attempt < 200; attempt++) {
        int32_t ready = pion_udp_poll(s, 1, 5000);
        CHECK(ready >= 0, "poll rc=%d", ready);
        CHECK(ready != 0, "timed out waiting for a datagram");
        int32_t n = pion_udp_recv(s, buf, slot * max_msgs, slot, max_msgs, meta);
        if (n == PION_UDP_E_WOULD_BLOCK) {
            continue; // spurious readiness
        }
        return n;
    }
    CHECK(0, "recv kept returning WouldBlock");
    return -1;
}

static int is_v4_or_mapped(addr_t a) {
    return a.family == 4 || (a.hi == 0 && ((uint64_t)a.lo >> 32) == 0xFFFFu);
}

// Port of `test_send_recv`.
static void test_send_recv(int64_t send, int64_t recv, addr_t dst, int32_t ecn, const uint8_t *contents,
                           int64_t len, int32_t segment_size, int32_t src_family, int64_t src_hi, int64_t src_lo) {
    int32_t rc = pion_udp_send(send, dst.family, dst.hi, dst.lo, dst.port, dst.scope, ecn, src_family, src_hi, src_lo,
                               segment_size, -1, contents, len);
#if defined(_WIN32)
    if (rc == PION_UDP_E_OS_BASE - 10022 /* WSAEINVAL */) {
        CHECK(pion_udp_max_gso_segments(send) == 1, "GSO should be disabled after failure");
        return;
    }
#endif
    CHECK(rc == 0, "send failed: %d", rc);
    static uint8_t buf[65535];
    uint8_t meta_buf[PION_UDP_META_SIZE];
    int64_t seg = segment_size > 0 ? segment_size : len;
    int64_t expected = len / seg;
    int64_t datagrams = 0;
    addr_t send_addr = local_addr(send);
    addr_t recv_addr = local_addr(recv);
    while (datagrams < expected) {
        int32_t n = recv_wait(recv, buf, (int64_t)sizeof(buf), 1, meta_buf);
        CHECK(n == 1, "recv returned %d", n);
        meta_t m = read_meta(meta_buf);
        CHECK(m.stride > 0, "stride %d", m.stride);
        int64_t segments = m.len / m.stride;
        for (int64_t i = 0; i < segments; i++) {
            CHECK(memcmp(buf + i * m.stride, contents + (datagrams + i) * seg, (size_t)seg) == 0,
                  "segment %lld content mismatch", (long long)(datagrams + i));
        }
        datagrams += segments;
        CHECK(m.port == send_addr.port, "source port %d != %d", m.port, send_addr.port);
        int send_v6 = send_addr.family == 6;
        int recv_v6 = recv_addr.family == 6;
        addr_t cands[2];
        int ncands = 0;
        cands[ncands].family = m.family;
        cands[ncands].hi = m.hi;
        cands[ncands].lo = m.lo;
        ncands++;
        if (m.dst_family != 0) {
            cands[ncands].family = m.dst_family;
            cands[ncands].hi = m.dst_hi;
            cands[ncands].lo = m.dst_lo;
            ncands++;
        }
        for (int i = 0; i < ncands; i++) {
            addr_t a = cands[i];
            if (!recv_v6) {
                CHECK(a.family == 4 && a.lo == V4_LOCALHOST, "expected 127.0.0.1, got fam %d lo %llx", a.family,
                      (unsigned long long)a.lo);
            } else if (!send_v6) {
                // Canonicalize to v4-mapped (Windows reports real IPv4 addresses).
                int64_t lo = a.family == 4 ? (int64_t)(0x0000FFFF00000000LL | a.lo) : a.lo;
                CHECK((a.family == 4 || a.hi == 0) && lo == V4_MAPPED_LOCALHOST_LO, "expected ::ffff:127.0.0.1");
            } else {
                CHECK(a.family == 6 && a.hi == 0 && (a.lo == V6_LOCALHOST_LO || a.lo == V4_MAPPED_LOCALHOST_LO),
                      "expected ::1 or ::ffff:127.0.0.1, got %llx:%llx", (unsigned long long)a.hi,
                      (unsigned long long)a.lo);
            }
        }
        (void)is_v4_or_mapped;
        int32_t want_ecn = ecn < 0 ? 0 : ecn;
        CHECK(m.ecn == want_ecn, "ecn %d != %d", m.ecn, want_ecn);
    }
    CHECK(datagrams == expected, "datagrams %lld != %lld", (long long)datagrams, (long long)expected);
}

static void test_basic(void) {
    int64_t send = bind_v6_or_v4();
    int64_t recv = bind_v6_or_v4();
    addr_t dst = local_addr(recv);
    test_send_recv(send, recv, dst, -1, (const uint8_t *)"hello", 5, 0, 0, 0, 0);
    CHECK(pion_udp_close(send) == 0, "close");
    CHECK(pion_udp_close(recv) == 0, "close");
}

static void test_basic_src_ip(void) {
    int64_t send = bind_v6_or_v4();
    int64_t recv = bind_v6_or_v4();
    addr_t src = local_addr(send);
    addr_t dst = local_addr(recv);
    test_send_recv(send, recv, dst, -1, (const uint8_t *)"hello", 5, 0, src.family, src.hi, src.lo);
    pion_udp_close(send);
    pion_udp_close(recv);
}

static void test_ecn_v6(void) {
    int64_t send = bind_v6();
    int64_t recv = bind_v6();
    CHECK(send > 0 && recv > 0, "bind v6");
    for (int32_t cp = 0; cp < 2; cp++) {
        int32_t ecn = cp == 0 ? 2 /* ECT0 */ : 1 /* ECT1 */;
        test_send_recv(send, recv, local_addr(recv), ecn, (const uint8_t *)"hello", 5, 0, 0, 0, 0);
    }
    pion_udp_close(send);
    pion_udp_close(recv);
}

static void test_ecn_v4(void) {
    int64_t send = bind_v4();
    int64_t recv = bind_v4();
    CHECK(send > 0 && recv > 0, "bind v4");
    for (int32_t cp = 0; cp < 2; cp++) {
        int32_t ecn = cp == 0 ? 2 : 1;
        test_send_recv(send, recv, local_addr(recv), ecn, (const uint8_t *)"hello", 5, 0, 0, 0, 0);
    }
    pion_udp_close(send);
    pion_udp_close(recv);
}

static void test_ecn_v6_dualstack(void) {
    // Must bind the unspecified address to support dual-stack mode.
    int64_t recv = pion_udp_bind(6, 0, 0, 0, 0, 0);
    CHECK(recv > 0, "bind [::]:0 dual-stack: %lld", (long long)recv);
    CHECK(pion_udp_only_v6(recv) == 0, "dual-stack socket must not be v6-only");
    int32_t port = local_addr(recv).port;
    addr_t recv_v6 = {6, port, 0, V6_LOCALHOST_LO, 0};
    addr_t recv_v4 = {4, port, 0, V4_LOCALHOST, 0};
    for (int k = 0; k < 2; k++) {
        int64_t send = k == 0 ? bind_v6() : bind_v4();
        CHECK(send > 0, "bind sender");
        addr_t dst = k == 0 ? recv_v6 : recv_v4;
        for (int32_t cp = 0; cp < 2; cp++) {
            test_send_recv(send, recv, dst, cp == 0 ? 2 : 1, (const uint8_t *)"hello", 5, 0, 0, 0, 0);
        }
        pion_udp_close(send);
    }
    pion_udp_close(recv);
}

static void test_ecn_v4_mapped_v6(void) {
    int64_t send = pion_udp_bind(6, 0, 0, 0, 0, 0);
    CHECK(send > 0, "bind [::]:0");
    int64_t recv = bind_v4();
    addr_t dst = {6, local_addr(recv).port, 0, V4_MAPPED_LOCALHOST_LO, 0};
    for (int32_t cp = 0; cp < 2; cp++) {
        test_send_recv(send, recv, dst, cp == 0 ? 2 : 1, (const uint8_t *)"hello", 5, 0, 0, 0, 0);
    }
    pion_udp_close(send);
    pion_udp_close(recv);
}

static void test_gso(void) {
    int64_t send = bind_v6_or_v4();
    int64_t recv = bind_v6_or_v4();
    int32_t max_segments = pion_udp_max_gso_segments(send);
    CHECK(max_segments >= 1, "max_gso_segments %d", max_segments);
#if defined(__linux__) && !defined(__ANDROID__)
    CHECK(max_segments == 64 || max_segments == 1, "linux gso segments %d", max_segments);
#elif defined(__APPLE__)
    CHECK(max_segments == 1, "apple gso segments without fast path %d", max_segments);
#endif
    const int32_t seg = 128;
    int64_t len = (int64_t)seg * max_segments;
    uint8_t *msg = (uint8_t *)malloc((size_t)len);
    CHECK(msg != NULL, "oom");
    memset(msg, 0xAB, (size_t)len);
    test_send_recv(send, recv, local_addr(recv), -1, msg, len, seg, 0, 0, 0);
    free(msg);
    pion_udp_close(send);
    pion_udp_close(recv);
}

static void test_socket_buffers(void) {
    const int64_t size = 123456;
#if defined(__linux__)
    const int64_t factor = 2; // Linux and Android double the requested size.
#else
    const int64_t factor = 1;
#endif
    int64_t socks[2];
    for (int i = 0; i < 2; i++) {
        socks[i] = bind_v4();
        CHECK(socks[i] > 0, "bind");
        int64_t s = socks[i];
        int64_t before = pion_udp_send_buffer_size(s);
        CHECK(before > 0, "send buffer %lld", (long long)before);
        CHECK(before != size * factor, "make sure buffer is not already desired size");
        CHECK(pion_udp_set_send_buffer_size(s, size) == 0, "set send buffer");
        CHECK(pion_udp_send_buffer_size(s) == size * factor, "send buffer %lld -> %lld", (long long)before,
              (long long)pion_udp_send_buffer_size(s));
        CHECK(pion_udp_set_recv_buffer_size(s, size) == 0, "set recv buffer");
        CHECK(pion_udp_recv_buffer_size(s) == size * factor, "recv buffer %lld",
              (long long)pion_udp_recv_buffer_size(s));
    }
    test_send_recv(socks[0], socks[1], local_addr(socks[1]), -1, (const uint8_t *)"hello", 5, 0, 0, 0, 0);
    pion_udp_close(socks[0]);
    pion_udp_close(socks[1]);
}

static void sleep_ms(int ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

// A recv must survive an ICMP port-unreachable drawn by an earlier send on the same socket
// (Windows reports it as WSAECONNRESET on the next recv unless SIO_UDP_CONNRESET is disabled).
static void test_recv_survives_icmp_unreachable(void) {
    int64_t receiver = bind_v4();
    int64_t sender = bind_v4();
    addr_t receiver_addr = local_addr(receiver);
    addr_t sender_addr = local_addr(sender);
    int64_t tmp = bind_v4();
    addr_t closed = local_addr(tmp);
    pion_udp_close(tmp);
    CHECK(send_simple(receiver, closed, -1, (const uint8_t *)"void", 4, 0) == 0, "send to closed port");
    sleep_ms(100); // Let the ICMP reply arrive before the real datagram and the recv.
    CHECK(send_simple(sender, receiver_addr, -1, (const uint8_t *)"hello", 5, 0) == 0, "send hello");
    uint8_t buf[16];
    uint8_t meta_buf[PION_UDP_META_SIZE];
    int32_t n = recv_wait(receiver, buf, (int64_t)sizeof(buf), 1, meta_buf);
    CHECK(n == 1, "recv must not surface the ICMP error: %d", n);
    meta_t m = read_meta(meta_buf);
    CHECK(m.len == 5 && memcmp(buf, "hello", 5) == 0, "payload");
    CHECK(m.port == sender_addr.port, "port");
    pion_udp_close(receiver);
    pion_udp_close(sender);
}

// `recv_single_after_truncation_returns_would_block_instead_of_spin` +
// `recv_single_skips_truncated_datagrams`. Apple/BSD `recvmsg` drops truncated datagrams;
// Linux `recvmmsg` (like upstream) returns them flagged as truncated.
static void test_truncation(void) {
    int64_t receiver = bind_v4();
    int64_t sender = bind_v4();
    addr_t recv_addr = local_addr(receiver);
    uint8_t big[256];
    memset(big, 0xAB, sizeof(big));
    uint8_t buf[64];
    uint8_t meta_buf[PION_UDP_META_SIZE];
    meta_t m;

    // 1. A lone oversized datagram must not spin: WouldBlock (or a flagged datagram on Linux).
    CHECK(send_simple(sender, recv_addr, -1, big, (int64_t)sizeof(big), 0) == 0, "send big");
    CHECK(pion_udp_poll(receiver, 1, 5000) == 1, "readable");
    int32_t n = pion_udp_recv(receiver, buf, (int64_t)sizeof(buf), (int64_t)sizeof(buf), 1, meta_buf);
#if defined(__linux__)
    CHECK(n == 1, "linux recvmmsg returns the truncated datagram: %d", n);
    m = read_meta(meta_buf);
    CHECK(m.truncated == 1 && m.len == (int32_t)sizeof(buf), "truncated flag len=%d", m.len);
    n = pion_udp_recv(receiver, buf, (int64_t)sizeof(buf), (int64_t)sizeof(buf), 1, meta_buf);
#endif
    CHECK(n == PION_UDP_E_WOULD_BLOCK, "expected WouldBlock when no valid datagram remains: %d", n);

    // 2. A truncated datagram followed by a valid one yields the valid one.
    CHECK(send_simple(sender, recv_addr, -1, big, (int64_t)sizeof(big), 0) == 0, "send big");
    CHECK(send_simple(sender, recv_addr, -1, (const uint8_t *)"valid", 5, 0) == 0, "send valid");
    sleep_ms(20);
    n = recv_wait(receiver, buf, (int64_t)sizeof(buf), 1, meta_buf);
#if defined(__linux__)
    CHECK(n == 1 && read_meta(meta_buf).truncated == 1, "linux: truncated first");
    n = recv_wait(receiver, buf, (int64_t)sizeof(buf), 1, meta_buf);
#endif
    CHECK(n == 1, "recv valid %d", n);
    m = read_meta(meta_buf);
    CHECK(m.len == 5 && memcmp(buf, "valid", 5) == 0 && m.truncated == 0, "valid payload");
    pion_udp_close(receiver);
    pion_udp_close(sender);
}

static void test_recv_after_shutdown_rd(int fast) {
    int64_t sender = bind_v4();
    int64_t recv = bind_v4();
    addr_t s = local_addr(sender);
    CHECK(pion_udp_connect(recv, s.family, s.hi, s.lo, s.port, 0) == 0, "connect");
    if (fast) {
        CHECK(pion_udp_set_apple_fast_path(recv, 1) == 0, "enable apple fast path");
    }
    CHECK(pion_udp_shutdown(recv, 0) == 0, "shutdown(SHUT_RD)");
    uint8_t buf[64];
    uint8_t meta_buf[PION_UDP_META_SIZE];
    int32_t n = pion_udp_recv(recv, buf, (int64_t)sizeof(buf), (int64_t)sizeof(buf), 1, meta_buf);
    CHECK(n == PION_UDP_E_WOULD_BLOCK, "recv after SHUT_RD must be WouldBlock, got %d", n);
    pion_udp_close(sender);
    pion_udp_close(recv);
}

#if defined(__APPLE__)
static void test_apple_fast_datapath(void) {
    int64_t send = bind_v4();
    int64_t recv = bind_v4();
    addr_t dst = local_addr(recv);
    CHECK(pion_udp_apple_fast_path(send) == 0, "fast path disabled initially");
    CHECK(pion_udp_max_gso_segments(send) == 1, "max_gso_segments 1 before enabling");
    CHECK(pion_udp_batch_size(recv) == 1, "batch 1 before enabling");
    CHECK(pion_udp_set_apple_fast_path(send, 1) == 0, "enable send");
    CHECK(pion_udp_set_apple_fast_path(recv, 1) == 0, "enable recv");
    CHECK(pion_udp_apple_fast_path(send) == 1, "enabled");
    CHECK(pion_udp_max_gso_segments(send) == PION_UDP_BATCH_MAX, "max_gso_segments == BATCH_SIZE");
    CHECK(pion_udp_batch_size(recv) == PION_UDP_BATCH_MAX, "batch size");
    const int32_t seg = 128;
    int32_t segments = pion_udp_max_gso_segments(send);
    uint8_t msg[128 * PION_UDP_BATCH_MAX];
    for (int i = 0; i < (int)sizeof(msg); i++) {
        msg[i] = (uint8_t)(0xAB ^ (i / seg));
    }
    CHECK(send_simple(send, dst, -1, msg, (int64_t)seg * segments, seg) == 0, "sendmsg_x");
    static uint8_t buf[65535];
    uint8_t meta_buf[PION_UDP_META_SIZE];
    int32_t total = 0;
    while (total < segments) {
        int32_t n = recv_wait(recv, buf, (int64_t)sizeof(buf), 1, meta_buf);
        CHECK(n == 1, "recv %d", n);
        meta_t m = read_meta(meta_buf);
        int32_t got = m.len / m.stride;
        for (int32_t i = 0; i < got; i++) {
            CHECK(memcmp(buf + i * m.stride, msg + (total + i) * seg, (size_t)seg) == 0, "segment %d", total + i);
        }
        total += got;
    }
    CHECK(total == segments, "all segments");

    // Batched receive through recvmsg_x with 32 slots, and MSG_TRUNC reporting.
    CHECK(send_simple(send, dst, -1, msg, (int64_t)seg * segments, seg) == 0, "sendmsg_x 2");
    static uint8_t slots[PION_UDP_BATCH_MAX * 2048];
    uint8_t metas[PION_UDP_BATCH_MAX * PION_UDP_META_SIZE];
    total = 0;
    while (total < segments) {
        int32_t n = recv_wait(recv, slots, 2048, PION_UDP_BATCH_MAX, metas);
        CHECK(n >= 1, "batched recv %d", n);
        for (int32_t i = 0; i < n; i++) {
            meta_t m = read_meta(metas + i * PION_UDP_META_SIZE);
            CHECK(m.len == seg && m.truncated == 0, "slot len %d", m.len);
            CHECK(memcmp(slots + i * 2048, msg + (total + i) * seg, (size_t)seg) == 0, "slot payload");
        }
        total += n;
    }
    uint8_t big[300];
    memset(big, 1, sizeof(big));
    CHECK(send_simple(send, dst, -1, big, (int64_t)sizeof(big), 0) == 0, "send big");
    int32_t n = recv_wait(recv, slots, 100, 1, metas);
    CHECK(n == 1, "recvmsg_x truncated %d", n);
    meta_t m = read_meta(metas);
    // xnu's recvmsg_x clips to the slot without reporting MSG_TRUNC per message; the flag is set
    // whenever the kernel does report it (or reports a datalen above the slot).
    CHECK(m.len == 100 && (m.truncated == 0 || m.truncated == 1), "clipped len %d", m.len);
    CHECK(slots[0] == 1 && slots[99] == 1, "clipped payload");
    CHECK(pion_udp_set_apple_fast_path(send, 0) == 0, "disable");
    CHECK(pion_udp_max_gso_segments(send) == 1 && pion_udp_apple_fast_path(send) == 0, "disabled");
    pion_udp_close(send);
    pion_udp_close(recv);
}
#endif

static void test_effective_segment_size(void) {
    // segment_size >= len (or 0) means one datagram: the receiver sees stride == len.
    int64_t send = bind_v4();
    int64_t recv = bind_v4();
    addr_t dst = local_addr(recv);
    static const int32_t segs[3] = {15, 10, 0};
    uint8_t ten[10];
    memset(ten, 7, sizeof(ten));
    static uint8_t buf[2048];
    uint8_t meta_buf[PION_UDP_META_SIZE];
    for (int i = 0; i < 3; i++) {
        CHECK(send_simple(send, dst, -1, ten, 10, segs[i]) == 0, "send");
        int32_t n = recv_wait(recv, buf, (int64_t)sizeof(buf), 1, meta_buf);
        CHECK(n == 1, "recv");
        meta_t m = read_meta(meta_buf);
        CHECK(m.len == 10 && m.stride == 10, "single datagram len=%d stride=%d", m.len, m.stride);
    }
    // segment_size < len on a GSO platform gives two 5-byte datagrams (or one 10-byte datagram
    // where segmentation offload is unavailable, as upstream).
    CHECK(send_simple(send, dst, -1, ten, 10, pion_udp_max_gso_segments(send) > 1 ? 5 : 0) == 0, "send seg");
    int32_t got = 0;
    while (got < 10) {
        int32_t n = recv_wait(recv, buf, (int64_t)sizeof(buf), 1, meta_buf);
        CHECK(n == 1, "recv");
        got += read_meta(meta_buf).len;
    }
    CHECK(got == 10, "bytes");
    pion_udp_close(send);
    pion_udp_close(recv);
}

static void test_handles(void) {
    CHECK(pion_udp_close(0) == PION_UDP_E_BAD_HANDLE, "close 0");
    CHECK(pion_udp_close(-1) == PION_UDP_E_BAD_HANDLE, "close -1");
    CHECK(pion_udp_close(((int64_t)1 << 16) | 0xFFFF) == PION_UDP_E_BAD_HANDLE, "out of range slot");
    CHECK(pion_udp_max_gso_segments(123456789) == PION_UDP_E_BAD_HANDLE, "forged");
    int64_t s = bind_v4();
    CHECK(s > 0, "bind");
    CHECK(pion_udp_close(s) == 0, "close");
    CHECK(pion_udp_close(s) == PION_UDP_E_BAD_HANDLE, "double close");
    uint8_t buf[16];
    uint8_t meta_buf[PION_UDP_META_SIZE];
    CHECK(pion_udp_recv(s, buf, 16, 16, 1, meta_buf) == PION_UDP_E_BAD_HANDLE, "recv after close");
    addr_t d = {4, 9, 0, V4_LOCALHOST, 0};
    CHECK(send_simple(s, d, -1, buf, 1, 0) == PION_UDP_E_BAD_HANDLE, "send after close");
    CHECK(pion_udp_poll(s, 1, 0) == PION_UDP_E_BAD_HANDLE, "poll after close");
    // The slot is reused with a new generation; the stale handle stays dead.
    int64_t s2 = bind_v4();
    CHECK(s2 > 0 && s2 != s, "new generation");
    CHECK(pion_udp_max_gso_segments(s) == PION_UDP_E_BAD_HANDLE, "stale handle");
    CHECK(pion_udp_max_gso_segments(s2) >= 1, "live handle");
    pion_udp_close(s2);
    // Many open/close cycles never exhaust the table.
    for (int i = 0; i < 2000; i++) {
        int64_t t = bind_v4();
        CHECK(t > 0, "bind %d", i);
        CHECK(pion_udp_close(t) == 0, "close %d", i);
    }
}

static void test_invalid_input(void) {
    CHECK(pion_udp_bind(5, 0, 0, 0, 0, -1) == PION_UDP_E_BAD_ADDRESS, "bad family");
    CHECK(pion_udp_bind(4, 0, V4_LOCALHOST, 70000, 0, -1) == PION_UDP_E_BAD_ADDRESS, "bad port");
    CHECK(pion_udp_bind(4, 0, (int64_t)1 << 32, 0, 0, -1) == PION_UDP_E_BAD_ADDRESS, "bad v4");
    CHECK(pion_udp_bind(4, 0, V4_LOCALHOST, 0, 0, 1) == PION_UDP_E_INVALID_INPUT, "v6only on v4");
    int64_t s = bind_v4();
    addr_t d = local_addr(s);
    CHECK(send_simple(s, d, -1, NULL, 3, 0) == PION_UDP_E_INVALID_INPUT, "NULL data");
    CHECK(send_simple(s, d, 9, (const uint8_t *)"x", 1, 0) == PION_UDP_E_INVALID_INPUT, "bad ecn");
    CHECK(pion_udp_send(s, 4, 0, V4_LOCALHOST, d.port, 0, -1, 0, 0, 0, 0, 64, (const uint8_t *)"x", 1) ==
              PION_UDP_E_INVALID_INPUT,
          "bad dscp");
    CHECK(send_simple(s, d, -1, (const uint8_t *)"x", 1, 70000) == PION_UDP_E_INVALID_INPUT, "segment_size > u16");
    uint8_t buf[8];
    uint8_t meta_buf[PION_UDP_META_SIZE];
    CHECK(pion_udp_recv(s, NULL, 8, 8, 1, meta_buf) == PION_UDP_E_INVALID_INPUT, "NULL buf");
    CHECK(pion_udp_recv(s, buf, 8, 16, 1, meta_buf) == PION_UDP_E_INVALID_INPUT, "slot > buf");
    CHECK(pion_udp_recv(s, buf, 8, 8, 0, meta_buf) == PION_UDP_E_INVALID_INPUT, "zero msgs");
    CHECK(pion_udp_recv(s, buf, 8, 8, 1, meta_buf) == PION_UDP_E_WOULD_BLOCK, "empty socket would block");
    CHECK(pion_udp_poll(s, 0, 0) == PION_UDP_E_INVALID_INPUT, "poll events");
    CHECK(pion_udp_poll(s, 4, 0) == PION_UDP_E_INVALID_INPUT, "unknown poll bit");
    CHECK(pion_udp_poll(s, 5, 0) == PION_UDP_E_INVALID_INPUT, "unknown poll bit with a valid one");
    CHECK(pion_udp_poll(s, -1, 0) == PION_UDP_E_INVALID_INPUT, "negative events");
    CHECK(pion_udp_poll(s, 1, -2) == PION_UDP_E_INVALID_INPUT, "bad timeout");
    {
        // A bounded wait honours its deadline across 50 ms slices.
        int64_t t0 = pion_udp_monotonic_ns();
        CHECK(pion_udp_poll(s, 1, 120) == 0, "timeout");
        int64_t waited = pion_udp_monotonic_ns() - t0;
        CHECK(waited >= 110000000LL && waited < 1000000000LL, "poll waited %lld ns", (long long)waited);
    }
    CHECK(pion_udp_poll(s, 1, 0) == 0, "poll timeout 0");
    CHECK(pion_udp_poll(s, 2, 0) == 2, "writable");
    uint8_t desc[PION_UDP_TX_DESC_SIZE];
    memset(desc, 0, sizeof(desc));
    CHECK(pion_udp_send_batch(s, desc, 0, buf, 8, -1) == PION_UDP_E_INVALID_INPUT, "zero batch");
    CHECK(pion_udp_send_batch(s, desc, PION_UDP_BATCH_MAX + 1, buf, 8, -1) == PION_UDP_E_INVALID_INPUT, "big batch");
    wr32(desc, 4);
    wr32(desc + 4, d.port);
    wr64(desc + 16, V4_LOCALHOST);
    wr32(desc + 28, -1);
    wr64(desc + 56, 4);
    wr64(desc + 64, 8);
    CHECK(pion_udp_send_batch(s, desc, 1, buf, 8, -1) == PION_UDP_E_INVALID_INPUT, "desc out of range");
    void *msg = pion_udp_strerror(PION_UDP_E_OS_BASE - 22, NULL);
    CHECK(msg != NULL, "strerror");
    pion_udp_free(msg);
    pion_udp_close(s);
}

static void test_dscp(void) {
    // Per-call DSCP (EF = 46) above the ECN bits; the receiver sees the full traffic class where
    // the platform reports it.
    for (int fam = 4; fam <= 6; fam += 2) {
        int64_t send = fam == 4 ? bind_v4() : bind_v6();
        int64_t recv = fam == 4 ? bind_v4() : bind_v6();
        if (send <= 0 || recv <= 0) {
            continue;
        }
        addr_t dst = local_addr(recv);
        static uint8_t buf[2048];
        uint8_t meta_buf[PION_UDP_META_SIZE];
        CHECK(pion_udp_send(send, dst.family, dst.hi, dst.lo, dst.port, 0, 2, 0, 0, 0, 0, 46, (const uint8_t *)"d", 1) ==
                  0,
              "send dscp");
        CHECK(recv_wait(recv, buf, (int64_t)sizeof(buf), 1, meta_buf) == 1, "recv");
        meta_t m = read_meta(meta_buf);
        CHECK(m.ecn == 2, "ecn kept below dscp: %d", m.ecn);
        if (m.tclass >= 0) {
            CHECK(m.tclass == ((46 << 2) | 2), "tclass %d", m.tclass);
        }
        // Process-wide DSCP.
        pion_udp_set_dscp(0x40 | 10); // only the six low bits are taken
        CHECK(pion_udp_dscp() == 10, "dscp masked");
        CHECK(send_simple(send, dst, 1, (const uint8_t *)"e", 1, 0) == 0, "send");
        CHECK(recv_wait(recv, buf, (int64_t)sizeof(buf), 1, meta_buf) == 1, "recv");
        m = read_meta(meta_buf);
        CHECK(m.ecn == 1, "ecn ect1");
        if (m.tclass >= 0) {
            CHECK(m.tclass == ((10 << 2) | 1), "tclass process dscp %d", m.tclass);
        }
        pion_udp_set_dscp(0);
        CHECK(pion_udp_sendmsg_einval(send) == 0, "no EINVAL latch on a healthy kernel");
        pion_udp_close(send);
        pion_udp_close(recv);
    }
}

static void test_dst_ip_and_ifindex(void) {
    int64_t send = bind_v4();
    int64_t recv = bind_v4();
    static uint8_t buf[64];
    uint8_t meta_buf[PION_UDP_META_SIZE];
    CHECK(send_simple(send, local_addr(recv), -1, (const uint8_t *)"x", 1, 0) == 0, "send");
    CHECK(recv_wait(recv, buf, (int64_t)sizeof(buf), 1, meta_buf) == 1, "recv");
    meta_t m = read_meta(meta_buf);
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32) || defined(__FreeBSD__)
    CHECK(m.dst_family == 4 && m.dst_lo == V4_LOCALHOST, "dst_ip reported: fam %d", m.dst_family);
#endif
#if defined(__linux__)
    CHECK(m.has_ifindex == 1, "interface index on linux");
#endif
    pion_udp_close(send);
    pion_udp_close(recv);
}

static void test_send_batch(void) {
    int64_t send = bind_v4();
    int64_t recv = bind_v4();
    addr_t dst = local_addr(recv);
    const int count = PION_UDP_BATCH_MAX;
    uint8_t data[PION_UDP_BATCH_MAX * 100];
    uint8_t descs[PION_UDP_BATCH_MAX * PION_UDP_TX_DESC_SIZE];
    memset(descs, 0, sizeof(descs));
    for (int i = 0; i < count; i++) {
        memset(data + i * 100, i + 1, 100);
        uint8_t *d = descs + i * PION_UDP_TX_DESC_SIZE;
        wr32(d, 4);
        wr32(d + 4, dst.port);
        wr64(d + 16, V4_LOCALHOST);
        wr32(d + 28, i % 2 == 0 ? 2 : -1);
        wr64(d + 56, (int64_t)i * 100);
        wr64(d + 64, 60 + i);
    }
    int sent = 0;
    while (sent < count) {
        int32_t r = pion_udp_send_batch(send, descs + sent * PION_UDP_TX_DESC_SIZE, count - sent, data,
                                        (int64_t)sizeof(data), -1);
        if (r == PION_UDP_E_WOULD_BLOCK) {
            CHECK(pion_udp_poll(send, 2, 5000) == 2, "writable");
            continue;
        }
        CHECK(r > 0, "send_batch %d", r);
        sent += r;
    }
    static uint8_t slots[PION_UDP_BATCH_MAX * 2048];
    uint8_t metas[PION_UDP_BATCH_MAX * PION_UDP_META_SIZE];
    int got = 0;
    while (got < count) {
        int32_t n = recv_wait(recv, slots, 2048, PION_UDP_BATCH_MAX, metas);
        CHECK(n >= 1 && n <= pion_udp_batch_size(recv), "recv batch %d", n);
        for (int i = 0; i < n; i++) {
            meta_t m = read_meta(metas + i * PION_UDP_META_SIZE);
            int k = got + i;
            CHECK(m.len == 60 + k, "len %d for %d", m.len, k);
            CHECK(slots[i * 2048] == (uint8_t)(k + 1) && slots[i * 2048 + m.len - 1] == (uint8_t)(k + 1), "payload");
            CHECK(m.ecn == (k % 2 == 0 ? 2 : 0), "ecn %d", m.ecn);
        }
        got += n;
    }
    CHECK(got == count, "all datagrams");
    pion_udp_close(send);
    pion_udp_close(recv);
}

// ---------------------------------------------------------------------------------------------
// Concurrency: many senders/receivers on shared handles while another thread closes them.
// ---------------------------------------------------------------------------------------------

typedef struct race_ctx {
    int64_t sock;
    addr_t dst;
    int iterations;
    int closed_seen;
} race_ctx_t;

static void *race_sender(void *arg) {
    race_ctx_t *c = (race_ctx_t *)arg;
    uint8_t payload[200];
    memset(payload, 0x5A, sizeof(payload));
    for (int i = 0; i < c->iterations; i++) {
        int32_t r = send_simple(c->sock, c->dst, 2, payload, (int64_t)sizeof(payload), 0);
        if (r == PION_UDP_E_BAD_HANDLE) {
            c->closed_seen = 1;
            break;
        }
        CHECK(r == 0 || r == PION_UDP_E_WOULD_BLOCK || r <= PION_UDP_E_OS_BASE, "send rc %d", r);
    }
    return NULL;
}

static void *race_receiver(void *arg) {
    race_ctx_t *c = (race_ctx_t *)arg;
    uint8_t *slots = (uint8_t *)malloc(PION_UDP_BATCH_MAX * 256);
    uint8_t metas[PION_UDP_BATCH_MAX * PION_UDP_META_SIZE];
    CHECK(slots != NULL, "oom");
    for (int i = 0; i < c->iterations; i++) {
        int32_t p = pion_udp_poll(c->sock, 1, 20);
        if (p == PION_UDP_E_BAD_HANDLE) {
            c->closed_seen = 1;
            break;
        }
        int32_t n = pion_udp_recv(c->sock, slots, PION_UDP_BATCH_MAX * 256, 256, PION_UDP_BATCH_MAX, metas);
        if (n == PION_UDP_E_BAD_HANDLE) {
            c->closed_seen = 1;
            break;
        }
        CHECK(n > 0 || n == PION_UDP_E_WOULD_BLOCK || n <= PION_UDP_E_OS_BASE, "recv rc %d", n);
        for (int k = 0; k < n; k++) {
            meta_t m = read_meta(metas + k * PION_UDP_META_SIZE);
            CHECK(m.len == 200 && slots[k * 256] == 0x5A, "payload");
        }
    }
    free(slots);
    return NULL;
}

typedef struct closer_ctx {
    int64_t sock;
    int delay_ms;
    int32_t rc;
} closer_ctx_t;

static void *race_closer(void *arg) {
    closer_ctx_t *c = (closer_ctx_t *)arg;
    sleep_ms(c->delay_ms);
    c->rc = pion_udp_close(c->sock);
    return NULL;
}

static void test_concurrent_close_race(void) {
    for (int round = 0; round < 8; round++) {
        int64_t a = bind_v4();
        int64_t b = bind_v4();
        CHECK(a > 0 && b > 0, "bind");
        enum { NS = 3, NR = 3 };
        race_ctx_t senders[NS];
        race_ctx_t receivers[NR];
        pthread_t ts[NS + NR + 2];
        for (int i = 0; i < NS; i++) {
            senders[i].sock = a;
            senders[i].dst = local_addr(b);
            senders[i].iterations = 2000;
            senders[i].closed_seen = 0;
            CHECK(pthread_create(&ts[i], NULL, race_sender, &senders[i]) == 0, "thread");
        }
        for (int i = 0; i < NR; i++) {
            receivers[i].sock = b;
            receivers[i].iterations = 1000000;
            receivers[i].closed_seen = 0;
            CHECK(pthread_create(&ts[NS + i], NULL, race_receiver, &receivers[i]) == 0, "thread");
        }
        closer_ctx_t ca = {a, 5 + round, 0};
        closer_ctx_t cb = {b, 30 + round, 0};
        CHECK(pthread_create(&ts[NS + NR], NULL, race_closer, &ca) == 0, "thread");
        CHECK(pthread_create(&ts[NS + NR + 1], NULL, race_closer, &cb) == 0, "thread");
        for (int i = 0; i < NS + NR + 2; i++) {
            pthread_join(ts[i], NULL);
        }
        CHECK(ca.rc == 0 && cb.rc == 0, "close rc %d %d", ca.rc, cb.rc);
        for (int i = 0; i < NR; i++) {
            CHECK(receivers[i].closed_seen, "receiver %d observed close", i);
        }
        CHECK(pion_udp_close(a) == PION_UDP_E_BAD_HANDLE && pion_udp_close(b) == PION_UDP_E_BAD_HANDLE,
              "closed");
    }
}

static void *poll_forever(void *arg) {
    closer_ctx_t *c = (closer_ctx_t *)arg;
    c->rc = pion_udp_poll(c->sock, 1, -1);
    return NULL;
}

static void test_close_wakes_infinite_poll(void) {
    int64_t s = bind_v4();
    closer_ctx_t pc = {s, 0, 99};
    pthread_t t;
    CHECK(pthread_create(&t, NULL, poll_forever, &pc) == 0, "thread");
    sleep_ms(30);
    int64_t t0 = pion_udp_monotonic_ns();
    CHECK(pion_udp_close(s) == 0, "close");
    pthread_join(t, NULL);
    int64_t waited = pion_udp_monotonic_ns() - t0;
    CHECK(pc.rc == PION_UDP_E_BAD_HANDLE, "poll must report the close, got %d", pc.rc);
    CHECK(waited < 2000000000LL, "close took %lld ns", (long long)waited);
}

static void test_may_fragment(void) {
    int64_t s4 = bind_v4();
    int64_t s6 = bind_v6_or_v4();
#if defined(__linux__) || defined(__APPLE__)
    CHECK(pion_udp_may_fragment(s4) == 0, "v4 DONTFRAG/PMTUDISC_PROBE");
    CHECK(pion_udp_may_fragment(s6) == 0, "v6 DONTFRAG");
#endif
#if defined(__linux__) && !defined(__ANDROID__)
    CHECK(pion_udp_gro_segments(s4) == 64 || pion_udp_gro_segments(s4) == 1, "gro");
#else
    CHECK(pion_udp_gro_segments(s4) >= 1, "gro");
#endif
    CHECK(pion_udp_set_gro(s4, 1) == PION_UDP_E_UNSUPPORTED || pion_udp_set_gro(s4, 1) == 0, "set_gro");
    pion_udp_close(s4);
    pion_udp_close(s6);
}

// A send after shutdown(SHUT_WR) must return an error status, never raise SIGPIPE.
static void test_send_after_shutdown_wr(void) {
    int64_t s = bind_v4();
    int64_t peer = bind_v4();
    addr_t d = local_addr(peer);
    CHECK(pion_udp_connect(s, d.family, d.hi, d.lo, d.port, 0) == 0, "connect");
    CHECK(pion_udp_shutdown(s, 1) == 0, "shutdown(SHUT_WR)");
    int32_t rc = send_simple(s, d, -1, (const uint8_t *)"x", 1, 0);
    CHECK(rc <= PION_UDP_E_OS_BASE, "send after SHUT_WR must fail with an OS error, got %d", rc);
    pion_udp_close(s);
    pion_udp_close(peer);
}

// A plain datagram's EINVAL (here: destination port 0) must neither disable GSO for the socket
// nor latch the IP_TOS fallback.
static void test_einval_keeps_gso(void) {
    for (int fam = 4; fam <= 6; fam += 2) {
        int64_t s = fam == 4 ? bind_v4() : bind_v6();
        if (s <= 0) {
            continue;
        }
        int32_t before = pion_udp_max_gso_segments(s);
        addr_t zero = {fam, 0, 0, fam == 4 ? V4_LOCALHOST : V6_LOCALHOST_LO, 0};
        int32_t rc = send_simple(s, zero, 2, (const uint8_t *)"x", 1, 0);
#if defined(__linux__)
        CHECK(rc == PION_UDP_E_OS_BASE - 22, "linux: send to port 0 is EINVAL, got %d", rc);
#else
        CHECK(rc == 0 || rc <= PION_UDP_E_OS_BASE, "send to port 0: %d", rc); // macOS drops it silently
#endif
        CHECK(pion_udp_max_gso_segments(s) == before, "GSO kept: %d -> %d", before, pion_udp_max_gso_segments(s));
        CHECK(pion_udp_sendmsg_einval(s) == 0, "no IP_TOS latch from a destination EINVAL");
        void *msg = pion_udp_strerror(rc, NULL);
        CHECK(msg != NULL, "strerror");
        pion_udp_free(msg);
        pion_udp_close(s);
    }
}

// Zero-byte datagrams (NULL payload) go through every send path without pointer arithmetic on
// NULL, and arrive as zero-length datagrams.
static void test_zero_length_datagram(int fast) {
    int64_t send = bind_v4();
    int64_t recv = bind_v4();
    if (fast) {
        if (pion_udp_set_apple_fast_path(send, 1) != 0) {
            pion_udp_close(send);
            pion_udp_close(recv);
            return;
        }
        CHECK(pion_udp_set_apple_fast_path(recv, 1) == 0, "fast recv");
    }
    addr_t dst = local_addr(recv);
    CHECK(send_simple(send, dst, -1, NULL, 0, 0) == 0, "empty send");
    CHECK(send_simple(send, dst, -1, NULL, 0, 1200) == 0, "empty send with segment size");
    static uint8_t buf[64];
    uint8_t meta_buf[PION_UDP_META_SIZE];
    for (int i = 0; i < 2; i++) {
        CHECK(recv_wait(recv, buf, (int64_t)sizeof(buf), 1, meta_buf) == 1, "recv empty");
        CHECK(read_meta(meta_buf).len == 0 && read_meta(meta_buf).port == local_addr(send).port, "empty datagram");
    }
    if (fast) {
        // More segments than one sendmsg_x call carries is rejected instead of truncated.
        static uint8_t big[330];
        memset(big, 3, sizeof(big));
        CHECK(send_simple(send, dst, -1, big, (int64_t)sizeof(big), 10) == PION_UDP_E_INVALID_INPUT,
              "33 segments rejected");
        CHECK(send_simple(send, dst, -1, big, 320, 10) == 0, "32 segments accepted");
        int got = 0;
        while (got < 32) {
            CHECK(recv_wait(recv, buf, (int64_t)sizeof(buf), 1, meta_buf) == 1, "recv seg");
            CHECK(read_meta(meta_buf).len == 10, "segment len");
            got++;
        }
    }
    pion_udp_close(send);
    pion_udp_close(recv);
}

static void test_zero_length_slow(void) { test_zero_length_datagram(0); }
static void test_zero_length_fast(void) { test_zero_length_datagram(1); }

static void test_send_segments(void) {
    int64_t send = bind_v4();
    int64_t recv = bind_v4();
    addr_t dst = local_addr(recv);
    static uint8_t buf[2048];
    uint8_t meta_buf[PION_UDP_META_SIZE];
    // Single packet: seg=0, seg>=len, zero-length.
    const uint8_t *msg = (const uint8_t *)"hello";
    CHECK(pion_udp_send_segments(send, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, 0, -1, msg, 5) == 1,
          "single seg=0");
    CHECK(pion_udp_send_segments(send, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, 10, -1, msg, 5) == 1,
          "single seg>len");
    CHECK(pion_udp_send_segments(send, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, 5, -1, msg, 5) == 1,
          "single seg==len");
    CHECK(pion_udp_send_segments(send, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, 0, -1, NULL, 0) == 1,
          "single empty");
    CHECK(pion_udp_send_segments(send, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, 1200, -1, NULL, 0) == 1,
          "single empty with seg");
    for (int i = 0; i < 5; i++) {
        CHECK(recv_wait(recv, buf, (int64_t)sizeof(buf), 1, meta_buf) == 1, "recv single");
        meta_t m = read_meta(meta_buf);
        if (i < 3) {
            CHECK(m.len == 5 && memcmp(buf, "hello", 5) == 0, "single payload");
        } else {
            CHECK(m.len == 0, "empty payload");
        }
    }
    // Invalid input & bad handle.
    CHECK(pion_udp_send_segments(send, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, 0, -1, NULL, 4) ==
              PION_UDP_E_INVALID_INPUT,
          "NULL data with len");
    CHECK(pion_udp_send_segments(send, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, 70000, -1, msg, 5) ==
              PION_UDP_E_INVALID_INPUT,
          "seg > u16");
    CHECK(pion_udp_send_segments(send, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, 0, 64, msg, 5) ==
              PION_UDP_E_INVALID_INPUT,
          "bad dscp");
    CHECK(pion_udp_send_segments(0, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, 0, -1, msg, 5) ==
              PION_UDP_E_BAD_HANDLE,
          "bad handle");
    // Multi-segment behavior depends on max_gso_segments.
    uint8_t multi[10 * 5 + 3];
    for (size_t i = 0; i < sizeof(multi); i++) {
        multi[i] = (uint8_t)(i + 1);
    }
    int32_t max_gso = pion_udp_max_gso_segments(send);
    if (max_gso <= 1) {
        CHECK(pion_udp_send_segments(send, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, 10, -1, multi,
                                     (int64_t)sizeof(multi)) == PION_UDP_E_INVALID_INPUT,
              "multi-segment refused when max_gso_segments <= 1");
    } else {
        // Exact multiple (5 * 10 = 50)
        int32_t sent = pion_udp_send_segments(send, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, 10, -1,
                                              multi, 50);
        CHECK(sent == 5, "exact multi sent %d", sent);
        int32_t got_bytes = 0;
        while (got_bytes < 50) {
            CHECK(recv_wait(recv, buf, (int64_t)sizeof(buf), 1, meta_buf) == 1, "recv exact");
            meta_t m = read_meta(meta_buf);
            CHECK(memcmp(buf, multi + got_bytes, (size_t)m.len) == 0, "exact payload");
            got_bytes += m.len;
        }
        // Short trailing segment (5 * 10 + 3 = 53 -> 6 segments)
        sent = pion_udp_send_segments(send, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, 10, -1, multi,
                                      (int64_t)sizeof(multi));
        CHECK(sent == 6, "short-tail multi sent %d", sent);
        got_bytes = 0;
        while (got_bytes < (int32_t)sizeof(multi)) {
            CHECK(recv_wait(recv, buf, (int64_t)sizeof(buf), 1, meta_buf) == 1, "recv short tail");
            meta_t m = read_meta(meta_buf);
            CHECK(memcmp(buf, multi + got_bytes, (size_t)m.len) == 0, "short-tail payload");
            got_bytes += m.len;
        }
    }
    pion_udp_close(send);
    pion_udp_close(recv);
}

#if defined(__APPLE__) && defined(PION_UDP_TESTING)
#include <errno.h>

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

extern void pion_udp_test_set_sendmsg_x_hook(pion_udp_test_sendmsg_x_hook_fn fn, void *ctx);

typedef struct hook_state {
    int calls;
    int mode;
    uint8_t captured[32 * 100];
    size_t captured_len;
    unsigned int last_cnt;
} hook_state_t;

static ssize_t test_hook_fn(int fd, const pion_udp_test_msg_t *msgs, unsigned int cnt, int flags, void *ctx) {
    (void)fd;
    (void)flags;
    hook_state_t *st = (hook_state_t *)ctx;
    st->calls++;
    st->last_cnt = cnt;
    switch (st->mode) {
    case 1: // partial 8/32, then second call captures remaining 24 (short tail)
        if (st->calls == 1) {
            for (unsigned int i = 0; i < 8 && i < cnt; i++) {
                memcpy(st->captured + st->captured_len, msgs[i].data, msgs[i].len);
                st->captured_len += msgs[i].len;
            }
            return 8;
        }
        if (st->calls == 2) {
            for (unsigned int i = 0; i < cnt; i++) {
                memcpy(st->captured + st->captured_len, msgs[i].data, msgs[i].len);
                st->captured_len += msgs[i].len;
            }
            return (ssize_t)cnt;
        }
        errno = EAGAIN;
        return -1;
    case 2: // EINTR then 5
        if (st->calls == 1) {
            errno = EINTR;
            return -1;
        }
        return 5;
    case 3: // return 0
        return 0;
    case 4: // return -1 / EAGAIN
        errno = EAGAIN;
        return -1;
    case 5: // return -1 / ENOBUFS
        errno = ENOBUFS;
        return -1;
    case 6: // over-range cnt + 5
        return (ssize_t)(cnt + 5);
    case 7: // batch partial 8
        return 8;
    default:
        errno = EAGAIN;
        return -1;
    }
}

static void test_apple_sendmsg_x_nonblocking_hook(void) {
    int64_t send = bind_v4();
    int64_t recv = bind_v4();
    CHECK(pion_udp_set_apple_fast_path(send, 1) == 0, "enable apple fast path");
    addr_t dst = local_addr(recv);
    const size_t seg = 100;
    const size_t total_len = 31 * seg + 37; // 32 segments, last is short (37 bytes)
    uint8_t payload[31 * 100 + 37];
    for (size_t i = 0; i < total_len; i++) {
        payload[i] = (uint8_t)((i * 13 + 7) & 0xFF);
    }

    hook_state_t st;
    pion_udp_test_set_sendmsg_x_hook(test_hook_fn, &st);

    // 1. Partial 8/32 with send_segments: does not block, returns 8, 1 call; resume remaining 24 (short tail) byte-exact.
    memset(&st, 0, sizeof(st));
    st.mode = 1;
    int64_t t0 = pion_udp_monotonic_ns();
    int32_t rc = pion_udp_send_segments(send, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, (int32_t)seg, -1,
                                        payload, (int64_t)total_len);
    int64_t ms = (pion_udp_monotonic_ns() - t0) / 1000000LL;
    CHECK(rc == 8 && st.calls == 1 && st.last_cnt == 32 && ms < 2000, "partial 8/32 rc=%d calls=%d ms=%lld", rc,
          st.calls, (long long)ms);
    size_t off = (size_t)rc * seg;
    rc = pion_udp_send_segments(send, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, (int32_t)seg, -1,
                                payload + off, (int64_t)(total_len - off));
    CHECK(rc == 24 && st.calls == 2 && st.last_cnt == 24, "resume 24 rc=%d calls=%d last_cnt=%u", rc, st.calls,
          st.last_cnt);
    CHECK(st.captured_len == total_len && memcmp(st.captured, payload, total_len) == 0, "resumed payload byte-exact");

    // 2. Partial 8/32 with pion_udp_send: does not block, returns 0 (not WouldBlock), 1 call.
    memset(&st, 0, sizeof(st));
    st.mode = 1;
    t0 = pion_udp_monotonic_ns();
    rc = pion_udp_send(send, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, (int32_t)seg, -1, payload,
                       (int64_t)total_len);
    ms = (pion_udp_monotonic_ns() - t0) / 1000000LL;
    CHECK(rc == 0 && st.calls == 1 && ms < 2000, "send partial rc=%d calls=%d ms=%lld", rc, st.calls, (long long)ms);

    // 3. EINTR then 5: retries EINTR (2 calls) and returns 5 (0 for pion_udp_send).
    memset(&st, 0, sizeof(st));
    st.mode = 2;
    rc = pion_udp_send_segments(send, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, (int32_t)seg, -1, payload,
                                (int64_t)total_len);
    CHECK(rc == 5 && st.calls == 2, "EINTR then 5 (segments) rc=%d calls=%d", rc, st.calls);
    memset(&st, 0, sizeof(st));
    st.mode = 2;
    rc = pion_udp_send(send, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, (int32_t)seg, -1, payload,
                       (int64_t)total_len);
    CHECK(rc == 0 && st.calls == 2, "EINTR then 5 (send) rc=%d calls=%d", rc, st.calls);

    // 4. Return 0 and -1/EAGAIN map to WouldBlock immediately.
    memset(&st, 0, sizeof(st));
    st.mode = 3;
    rc = pion_udp_send_segments(send, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, (int32_t)seg, -1, payload,
                                (int64_t)total_len);
    CHECK(rc == PION_UDP_E_WOULD_BLOCK && st.calls == 1, "return 0 -> WouldBlock");
    memset(&st, 0, sizeof(st));
    st.mode = 4;
    rc = pion_udp_send_segments(send, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, (int32_t)seg, -1, payload,
                                (int64_t)total_len);
    CHECK(rc == PION_UDP_E_WOULD_BLOCK && st.calls == 1, "EAGAIN -> WouldBlock");

    // 5. Return -1/ENOBUFS maps to PION_UDP_E_OS_BASE - ENOBUFS.
    memset(&st, 0, sizeof(st));
    st.mode = 5;
    rc = pion_udp_send_segments(send, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, (int32_t)seg, -1, payload,
                                (int64_t)total_len);
    CHECK(rc == PION_UDP_E_OS_BASE - ENOBUFS && st.calls == 1, "ENOBUFS rc=%d", rc);

    // 6. Over-range return (cnt + 5) clamped defensively to cnt.
    memset(&st, 0, sizeof(st));
    st.mode = 6;
    rc = pion_udp_send_segments(send, dst.family, dst.hi, dst.lo, dst.port, 0, -1, 0, 0, 0, (int32_t)seg, -1, payload,
                                (int64_t)total_len);
    CHECK(rc == 32 && st.calls == 1, "over-range clamped rc=%d", rc);

    // 7. pion_udp_send_batch partial return 8 returns 8 immediately.
    uint8_t descs[PION_UDP_BATCH_MAX * PION_UDP_TX_DESC_SIZE];
    memset(descs, 0, sizeof(descs));
    for (int i = 0; i < PION_UDP_BATCH_MAX; i++) {
        uint8_t *d = descs + i * PION_UDP_TX_DESC_SIZE;
        wr32(d, 4);
        wr32(d + 4, dst.port);
        wr64(d + 16, V4_LOCALHOST);
        wr32(d + 28, -1);
        wr64(d + 56, 0);
        wr64(d + 64, 16);
    }
    memset(&st, 0, sizeof(st));
    st.mode = 7;
    rc = pion_udp_send_batch(send, descs, PION_UDP_BATCH_MAX, payload, (int64_t)total_len, -1);
    CHECK(rc == 8 && st.calls == 1, "send_batch partial rc=%d calls=%d", rc, st.calls);

    // 8. Reset hook to NULL before subsequent real-kernel Apple fast path tests.
    pion_udp_test_set_sendmsg_x_hook(NULL, NULL);
    pion_udp_close(send);
    pion_udp_close(recv);
}
#endif

// ---------------------------------------------------------------------------------------------
// Pollers
// ---------------------------------------------------------------------------------------------

#define POLL_ALL (PION_UDP_POLLER_MAX_SOCKETS + 1)

static int64_t open_poller(void) {
    int64_t p = pion_udp_poller_open();
    CHECK(p > 0, "poller_open %lld", (long long)p);
    return p;
}

// OS polls started so far by every wait: 0 where the bridge was built without its test hooks.
static int32_t os_polls(void) {
#if defined(PION_UDP_TESTING)
    return pion_udp_test_poller_os_polls();
#else
    return 0;
#endif
}

static int32_t events_of(const pion_udp_event_t *ev, int32_t n, int32_t token) {
    int32_t mask = 0;
    for (int32_t i = 0; i < n; i++) {
        if (ev[i].token == token) {
            CHECK(mask == 0, "token %d reported twice", token);
            mask = ev[i].events;
        }
    }
    return mask;
}

static void drain_socket(int64_t s) {
    uint8_t buf[256];
    uint8_t meta_buf[PION_UDP_META_SIZE];
    while (pion_udp_recv(s, buf, 256, 256, 1, meta_buf) > 0) {
    }
}

static void test_poller_events(void) {
    int64_t p = open_poller();
    pion_udp_event_t ev[POLL_ALL];
    int64_t s[3];
    for (int i = 0; i < 3; i++) {
        s[i] = bind_v4();
        CHECK(pion_udp_poller_add(p, s[i], i + 10, PION_UDP_EVENT_READ) == 0, "add %d", i);
    }
    CHECK(pion_udp_poller_wait(p, ev, POLL_ALL, 0) == 0, "nothing ready");
    CHECK(send_simple(s[0], local_addr(s[1]), -1, (const uint8_t *)"a", 1, 0) == 0, "send");
    int32_t n = pion_udp_poller_wait(p, ev, POLL_ALL, 5000);
    CHECK(n == 1 && ev[0].token == 11 && ev[0].events == PION_UDP_EVENT_READ, "one readable: %d", n);
    n = pion_udp_poller_wait(p, ev, POLL_ALL, 5000);
    CHECK(n == 1 && ev[0].token == 11, "level-triggered: %d", n);

    // READ -> 0 -> READ | WRITE -> WRITE on the readable socket.
    CHECK(pion_udp_poller_modify(p, s[1], 0) == 0, "silence");
    int32_t before = os_polls();
    CHECK(pion_udp_poller_wait(p, ev, POLL_ALL, 20) == 0, "silenced socket is not reported");
    CHECK(os_polls() - before <= 4, "nor does it end the OS poll, %d times", os_polls() - before); // the word of `modify` may come late
    CHECK(pion_udp_poller_modify(p, s[1], 3) == 0, "read and write");
    n = pion_udp_poller_wait(p, ev, POLL_ALL, 5000);
    CHECK(n == 1 && ev[0].token == 11 && ev[0].events == 3, "both: n=%d events=%d", n, ev[0].events);
    CHECK(pion_udp_poller_modify(p, s[1], PION_UDP_EVENT_WRITE) == 0, "write only");
    n = pion_udp_poller_wait(p, ev, POLL_ALL, 5000);
    CHECK(n == 1 && ev[0].events == PION_UDP_EVENT_WRITE, "only what is asked for: %d", ev[0].events);

    // Several sockets and a wake in one call; what does not fit is kept.
    drain_socket(s[1]);
    CHECK(pion_udp_poller_modify(p, s[1], PION_UDP_EVENT_READ) == 0, "read only");
    CHECK(pion_udp_poller_modify(p, s[2], PION_UDP_EVENT_WRITE) == 0, "write only");
    CHECK(send_simple(s[1], local_addr(s[0]), -1, (const uint8_t *)"b", 1, 0) == 0, "send");
    CHECK(pion_udp_poll(s[0], 1, 5000) == 1, "delivered");
    CHECK(pion_udp_poller_wake(p) == 0, "wake");
    n = pion_udp_poller_wait(p, ev, POLL_ALL, 5000);
    CHECK(n == 3 && events_of(ev, n, 10) == PION_UDP_EVENT_READ && events_of(ev, n, 12) == PION_UDP_EVENT_WRITE &&
              events_of(ev, n, -1) == PION_UDP_EVENT_WAKE,
          "three events, got %d", n);
    CHECK(pion_udp_poller_wake(p) == 0 && pion_udp_close(s[2]) == 0, "wake and close");
    CHECK(pion_udp_poller_modify(p, s[0], 0) == 0, "silence");
    CHECK(pion_udp_poller_wait(p, ev, 1, 5000) == 1 && ev[0].events == PION_UDP_EVENT_WAKE, "wake first");
    CHECK(pion_udp_poller_wait(p, ev, 1, 5000) == 1 && ev[0].token == 12 && ev[0].events == PION_UDP_EVENT_CLOSED,
          "the close was kept");
    CHECK(pion_udp_poller_wait(p, ev, 1, 0) == 0, "each reported once");

    // Removing is idempotent, also after CLOSED unregistered the socket.
    CHECK(pion_udp_poller_remove(p, s[2]) == 0, "remove after CLOSED");
    CHECK(pion_udp_poller_remove(p, s[0]) == 0 && pion_udp_poller_remove(p, s[0]) == 0, "remove twice");
    CHECK(pion_udp_poller_modify(p, s[0], 1) == PION_UDP_E_INVALID_INPUT, "modify unregistered");
    CHECK(pion_udp_poller_wait(p, ev, POLL_ALL, 0) == 0, "removed socket is not reported");
    CHECK(pion_udp_poller_close(p) == 0, "close poller");
    CHECK(pion_udp_max_gso_segments(s[0]) >= 1, "closing a poller leaves its sockets open");
    pion_udp_close(s[0]);
    pion_udp_close(s[1]);
}

static void test_poller_invalid(void) {
    int64_t p = open_poller();
    int64_t s = bind_v4();
    pion_udp_event_t ev[4];
    CHECK(pion_udp_poller_add(p, s, -1, 1) == PION_UDP_E_INVALID_INPUT, "negative token");
    CHECK(pion_udp_poller_add(p, s, 1, 4) == PION_UDP_E_INVALID_INPUT, "unknown event");
    CHECK(pion_udp_poller_add(p, s, 1, -1) == PION_UDP_E_INVALID_INPUT, "negative events");
    CHECK(pion_udp_poller_add(p, s, 1, 1) == 0, "add");
    CHECK(pion_udp_poller_add(p, s, 2, 1) == PION_UDP_E_INVALID_INPUT, "registered twice");
    CHECK(pion_udp_poller_modify(p, s, 8) == PION_UDP_E_INVALID_INPUT, "modify unknown event");
    CHECK(pion_udp_poller_wait(p, NULL, 4, 0) == PION_UDP_E_INVALID_INPUT, "NULL events");
    CHECK(pion_udp_poller_wait(p, ev, 0, 0) == PION_UDP_E_INVALID_INPUT, "no room");
    CHECK(pion_udp_poller_wait(p, ev, 4, -2) == PION_UDP_E_INVALID_INPUT, "timeout -2");
    int64_t dead = bind_v4();
    pion_udp_close(dead);
    CHECK(pion_udp_poller_add(p, dead, 1, 1) == PION_UDP_E_BAD_HANDLE, "closed socket");
    CHECK(pion_udp_poller_add(p, 0, 1, 1) == PION_UDP_E_BAD_HANDLE, "forged socket");
    CHECK(pion_udp_poller_add(s, s, 1, 1) == PION_UDP_E_BAD_HANDLE || s == p, "a socket is not a poller");

    CHECK(pion_udp_poller_close(p) == 0 && pion_udp_poller_close(p) == PION_UDP_E_BAD_HANDLE, "double close");
    int64_t q = open_poller(); // reuses the slot with a new generation
    CHECK(q != p, "new generation");
    const int64_t bad[4] = {p, 0, -1, ((int64_t)1 << 16) | (PION_UDP_MAX_POLLERS + 1)};
    for (int i = 0; i < 4; i++) {
        CHECK(pion_udp_poller_add(bad[i], s, 1, 1) == PION_UDP_E_BAD_HANDLE, "add %d", i);
        CHECK(pion_udp_poller_modify(bad[i], s, 1) == PION_UDP_E_BAD_HANDLE, "modify %d", i);
        CHECK(pion_udp_poller_remove(bad[i], s) == PION_UDP_E_BAD_HANDLE, "remove %d", i);
        CHECK(pion_udp_poller_wake(bad[i]) == PION_UDP_E_BAD_HANDLE, "wake %d", i);
        CHECK(pion_udp_poller_wait(bad[i], ev, 4, -1) == PION_UDP_E_BAD_HANDLE, "wait %d", i);
        CHECK(pion_udp_poller_close(bad[i]) == PION_UDP_E_BAD_HANDLE, "close %d", i);
    }
    CHECK(pion_udp_poller_wait(q, ev, 4, 0) == 0, "stale calls did not reach the new poller");
    pion_udp_poller_close(q);
    pion_udp_close(s);
}

static void test_poller_limits(void) {
#if !defined(_WIN32)
    // 256 pollers take 512 descriptors (pipes); macOS starts processes with a limit of 256.
    struct rlimit lim;
    CHECK(getrlimit(RLIMIT_NOFILE, &lim) == 0, "getrlimit");
    if (lim.rlim_cur < 2048) {
        lim.rlim_cur = 2048;
        CHECK(setrlimit(RLIMIT_NOFILE, &lim) == 0, "setrlimit");
    }
#endif
    static int64_t ps[PION_UDP_MAX_POLLERS];
    for (int i = 0; i < PION_UDP_MAX_POLLERS; i++) {
        ps[i] = open_poller();
    }
    CHECK(pion_udp_poller_open() == PION_UDP_E_TABLE_FULL, "poller table full");
    int64_t socks[PION_UDP_POLLER_MAX_SOCKETS + 1];
    for (int i = 0; i <= PION_UDP_POLLER_MAX_SOCKETS; i++) {
        socks[i] = bind_v4();
        int32_t rc = pion_udp_poller_add(ps[0], socks[i], i, PION_UDP_EVENT_WRITE);
        CHECK(rc == (i < PION_UDP_POLLER_MAX_SOCKETS ? 0 : PION_UDP_E_TABLE_FULL), "add %d: %d", i, rc);
    }
    pion_udp_event_t ev[POLL_ALL];
    CHECK(pion_udp_poller_wake(ps[0]) == 0, "wake");
    int32_t n = pion_udp_poller_wait(ps[0], ev, POLL_ALL, 5000);
    CHECK(n == POLL_ALL, "every socket and the wake: %d", n);
    CHECK(pion_udp_poller_remove(ps[0], socks[0]) == 0, "remove");
    CHECK(pion_udp_poller_add(ps[0], socks[PION_UDP_POLLER_MAX_SOCKETS], 99, 1) == 0, "room again");
    for (int i = 0; i <= PION_UDP_POLLER_MAX_SOCKETS; i++) {
        pion_udp_close(socks[i]);
    }
    n = pion_udp_poller_wait(ps[0], ev, POLL_ALL, 5000);
    CHECK(n == PION_UDP_POLLER_MAX_SOCKETS, "all closed: %d", n);
    for (int32_t i = 0; i < n; i++) {
        CHECK(ev[i].events == PION_UDP_EVENT_CLOSED, "closed %d", i);
    }
    CHECK(pion_udp_poller_wait(ps[0], ev, POLL_ALL, 0) == 0, "unregistered");
    for (int i = 0; i < PION_UDP_MAX_POLLERS; i++) {
        CHECK(pion_udp_poller_close(ps[i]) == 0, "close %d", i);
    }
    // More cycles than descriptors: none leaks.
    for (int i = 0; i < 3000; i++) {
        CHECK(pion_udp_poller_close(open_poller()) == 0, "cycle %d", i);
    }
}

static void test_poller_wake_before_wait(void) {
    int64_t p = open_poller();
    pion_udp_event_t ev[4];
    for (int i = 0; i < 100; i++) {
        CHECK(pion_udp_poller_wake(p) == 0 && pion_udp_poller_wake(p) == 0, "wake");
        int32_t n = pion_udp_poller_wait(p, ev, 4, -1);
        CHECK(n == 1 && ev[0].token == -1 && ev[0].events == PION_UDP_EVENT_WAKE, "round %d: n=%d", i, n);
        CHECK(pion_udp_poller_wait(p, ev, 4, 0) == 0, "wakes are merged");
    }
    pion_udp_poller_close(p);
}

static void test_poller_idle(void) {
    int64_t p = open_poller();
    int64_t a = bind_v4();
    int64_t b = bind_v4();
    pion_udp_event_t ev[4];
    CHECK(pion_udp_poller_add(p, a, 1, PION_UDP_EVENT_READ) == 0, "add");
    CHECK(pion_udp_poller_add(p, b, 2, 0) == 0, "add silent");
    int32_t before = os_polls();
    int64_t t0 = pion_udp_monotonic_ns();
    int32_t n = pion_udp_poller_wait(p, ev, 4, 200);
    int64_t ms = (pion_udp_monotonic_ns() - t0) / 1000000LL;
    CHECK(n == 0 && ms >= 199, "idle wait n=%d after %lld ms", n, (long long)ms);
    // One OS poll covers the whole wait (a second only if the first ended a little early); 50 ms
    // slices would take four.
    CHECK(os_polls() - before <= 2, "idle wait polled %d times", os_polls() - before);
    pion_udp_poller_close(p);
    pion_udp_close(a);
    pion_udp_close(b);
}

// Waits by the microsecond: bad limits, none too early, none that spins, and what ends one.
static void test_poller_wait_us(void) {
    int64_t p = open_poller();
    int64_t a = bind_v4();
    pion_udp_event_t ev[4];
    CHECK(pion_udp_poller_add(p, a, 1, PION_UDP_EVENT_READ) == 0, "add");
    CHECK(pion_udp_poller_wait_us(p, ev, 4, -2) == PION_UDP_E_INVALID_INPUT, "timeout -2");
    CHECK(pion_udp_poller_wait_us(p, ev, 4, INT64_MIN) == PION_UDP_E_INVALID_INPUT, "timeout INT64_MIN");
    CHECK(pion_udp_poller_wait_us(p, NULL, 4, 5) == PION_UDP_E_INVALID_INPUT, "NULL events");
    int32_t before = os_polls();
    CHECK(pion_udp_poller_wait_us(p, ev, 4, 0) == 0, "0 does not wait");
#if defined(PION_UDP_TESTING)
    CHECK(os_polls() - before == 1, "0 polled %d times", os_polls() - before);
#endif
    static const int64_t limits[] = {1, 50, 350, 999, 1000, 2750, 19999, 20001, 21300};
    for (size_t i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
        for (int round = 0; round < 10; round++) {
            before = os_polls();
            int64_t t0 = pion_udp_monotonic_ns();
            int32_t n = pion_udp_poller_wait_us(p, ev, 4, limits[i]);
            int64_t ns = pion_udp_monotonic_ns() - t0;
            CHECK(n == 0 && ns >= limits[i] * 1000, "%lld us: n=%d after %lld ns", (long long)limits[i], n, (long long)ns);
            // (a second or third only where the system ended the one before a little early)
            CHECK(os_polls() - before <= 3, "%lld us polled %d times", (long long)limits[i], os_polls() - before);
        }
    }
    static const int64_t longest[] = {-1, 15000, INT64_MAX / 1000, INT64_MAX / 1000 + 1, INT64_MAX};
    for (size_t i = 0; i < sizeof(longest) / sizeof(longest[0]); i++) {
        CHECK(pion_udp_poller_wake(p) == 0, "wake");
        int32_t n = pion_udp_poller_wait_us(p, ev, 4, longest[i]);
        CHECK(n == 1 && ev[0].events == PION_UDP_EVENT_WAKE, "wake, limit %lld: n=%d", (long long)longest[i], n);
    }
    // Readiness is said alike however long the limit, below 20 ms and beyond.
    CHECK(pion_udp_poller_modify(p, a, PION_UDP_EVENT_READ | PION_UDP_EVENT_WRITE) == 0, "modify");
    for (int64_t us = 5000; us <= 50000; us *= 10) {
        int32_t n = pion_udp_poller_wait_us(p, ev, 4, us);
        CHECK(n == 1 && ev[0].token == 1 && ev[0].events == PION_UDP_EVENT_WRITE, "room to send: n=%d events=%d", n, ev[0].events);
    }
    CHECK(pion_udp_close(a) == 0, "close");
    int32_t n = pion_udp_poller_wait_us(p, ev, 4, 15000);
    CHECK(n == 1 && ev[0].token == 1 && ev[0].events == PION_UDP_EVENT_CLOSED, "closed: n=%d", n);
    pion_udp_poller_close(p);
    CHECK(pion_udp_poller_wait_us(p, ev, 4, 1000) == PION_UDP_E_BAD_HANDLE, "closed poller");
}

#if defined(__APPLE__)
static void *poller_background_thread(void *unused) {
    (void)unused;
    CHECK(pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0) == 0, "set background QoS");
    int64_t p = open_poller();
    int64_t rx = bind_v4();
    int64_t tx = bind_v4();
    pion_udp_event_t ev[2];
    CHECK(pion_udp_poller_add(p, rx, 7, PION_UDP_EVENT_READ) == 0, "add");

    CHECK(send_simple(tx, local_addr(rx), -1, (const uint8_t *)"a", 1, 0) == 0, "send");
    CHECK(pion_udp_poller_wait_us(p, ev, 2, 1000000) == 1 && ev[0].token == 7 &&
              ev[0].events == PION_UDP_EVENT_READ, "readable socket ends the wait");
    drain_socket(rx);
    CHECK(pion_udp_poller_wake(p) == 0, "wake");
    CHECK(pion_udp_poller_wait_us(p, ev, 2, 1000000) == 1 && ev[0].events == PION_UDP_EVENT_WAKE,
          "waker ends the wait");

    // A limit that is not `NOTE_CRITICAL` ends some 13 ms late here. Measured on macOS 15 and 26, alone and beside busy
    // programs: of 30 waits in a row 25 or more were less than 3 ms late with it, 8 at most without. So it goes on until
    // 20 of 30 were, however much else the machine has to do.
    int64_t end = pion_udp_monotonic_ns() + 30000000000LL;
    for (int i = 0, timely = 0; i % 30 != 0 || timely < 20; i++) {
        timely = i % 30 == 0 ? 0 : timely;
        int64_t t0 = pion_udp_monotonic_ns();
        CHECK(t0 < end, "%d waits, and never 20 of 30 less than 3 ms late", i);
        CHECK(pion_udp_poller_wait_us(p, ev, 2, 5000) == 0, "nothing comes");
        int64_t ns = pion_udp_monotonic_ns() - t0;
        CHECK(ns >= 5000000LL, "too early: %lld ns", (long long)ns);
        timely += ns < 8000000LL;
    }
    CHECK(pion_udp_poller_close(p) == 0, "close poller");
    CHECK(pion_udp_close(tx) == 0 && pion_udp_close(rx) == 0, "close sockets");
    return NULL;
}

static void test_poller_background(void) {
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, poller_background_thread, NULL) == 0, "start background waiter");
    CHECK(pthread_join(thread, NULL) == 0, "join background waiter");
}
#endif

typedef struct wait_ctx {
    int done;                       // atomic: the thread is about to end
    int64_t poller;
    int32_t timeout_ms;
    int64_t timeout_us;             // not 0: waits by this instead
    int32_t n;
    pion_udp_event_t ev[4];
    int64_t done_ns;
} wait_ctx_t;

static void *wait_thread(void *arg) {
    wait_ctx_t *c = (wait_ctx_t *)arg;
    c->n = c->timeout_us != 0 ? pion_udp_poller_wait_us(c->poller, c->ev, 4, c->timeout_us)
                              : pion_udp_poller_wait(c->poller, c->ev, 4, c->timeout_ms);
    c->done_ns = pion_udp_monotonic_ns();
    __atomic_store_n(&c->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

// Starts a thread waiting on `c->poller` and returns once it has pinned its sockets and starts the
// OS poll. The count only grows, so a wait that is over by then is not missed.
static void start_wait(pthread_t *t, wait_ctx_t *c) {
#if defined(PION_UDP_TESTING)
    int32_t before = os_polls();
    CHECK(pthread_create(t, NULL, wait_thread, c) == 0, "thread");
    int64_t deadline = pion_udp_monotonic_ns() + 20 * 1000000000LL;
    while (os_polls() == before) {
        CHECK(pion_udp_monotonic_ns() < deadline, "no wait started in 20 s");
        sleep_ms(1);
    }
#else
    CHECK(pthread_create(t, NULL, wait_thread, c) == 0, "thread");
    sleep_ms(50);
#endif
}

typedef enum wait_end { END_CLOSE_READ, END_CLOSE_SILENT, END_WAKE, END_POLLER_CLOSE, END_COUNT } wait_end_t;

// An unlimited wait ends promptly, with exactly the right result, however it is ended.
static void test_poller_ends_infinite_wait(void) {
    for (int kind = 0; kind < END_COUNT; kind++) {
        int64_t best_ms = INT64_MAX;
        for (int round = 0; round < 10; round++) {
            int64_t s = bind_v4();
            wait_ctx_t c;
            memset(&c, 0, sizeof(c));
            c.poller = open_poller();
            c.timeout_ms = -1;
            CHECK(pion_udp_poller_add(c.poller, s, 7, kind == END_CLOSE_SILENT ? 0 : 1) == 0, "add");
            pthread_t t;
            start_wait(&t, &c);
            if (round % 2 == 0) {
                sleep_ms(5); // let it reach the OS poll; the odd rounds race it there
            }
            int64_t t0 = pion_udp_monotonic_ns();
            if (kind == END_WAKE) {
                CHECK(pion_udp_poller_wake(c.poller) == 0, "wake");
            } else if (kind == END_POLLER_CLOSE) {
                CHECK(pion_udp_poller_close(c.poller) == 0, "close poller");
            } else {
                CHECK(pion_udp_close(s) == 0, "close socket");
            }
            int64_t returned = pion_udp_monotonic_ns();
            pthread_join(t, NULL);
            int64_t ms = ((c.done_ns > returned ? c.done_ns : returned) - t0) / 1000000LL;
            if (kind == END_POLLER_CLOSE) {
                CHECK(c.n == PION_UDP_E_BAD_HANDLE, "poller closed: %d", c.n);
                CHECK(pion_udp_poller_wake(c.poller) == PION_UDP_E_BAD_HANDLE, "stale waker");
            } else {
                int32_t token = kind == END_WAKE ? -1 : 7;
                int32_t events = kind == END_WAKE ? PION_UDP_EVENT_WAKE : PION_UDP_EVENT_CLOSED;
                CHECK(c.n == 1 && c.ev[0].token == token && c.ev[0].events == events,
                      "kind %d: n=%d token=%d events=%d", kind, c.n, c.ev[0].token, c.ev[0].events);
                CHECK(pion_udp_poller_close(c.poller) == 0, "close poller");
            }
            if (kind != END_CLOSE_READ && kind != END_CLOSE_SILENT) {
                pion_udp_close(s);
            }
            best_ms = ms < best_ms ? ms : best_ms;
        }
        // The best of ten rounds, so that a loaded machine does not fail it.
        CHECK(best_ms < 50, "kind %d took %lld ms at best", kind, (long long)best_ms);
    }
}

// A close or a wake from another thread during a wait below 20 ms is heard by it, or by the next at once.
static void test_poller_wait_us_ends(void) {
    for (int round = 0; round < 60; round++) {
        int wake = round % 2;
        int64_t s = bind_v4();
        wait_ctx_t c;
        memset(&c, 0, sizeof(c));
        c.poller = open_poller();
        c.timeout_us = 19000;
        CHECK(pion_udp_poller_add(c.poller, s, 7, 1) == 0, "add");
        pthread_t t;
        start_wait(&t, &c);
        CHECK((wake ? pion_udp_poller_wake(c.poller) : pion_udp_close(s)) == 0, "end it");
        pthread_join(t, NULL);
        if (c.n == 0) { // (a loaded machine: it ran out first)
            c.n = pion_udp_poller_wait_us(c.poller, c.ev, 4, 19000);
        }
        int32_t events = wake ? PION_UDP_EVENT_WAKE : PION_UDP_EVENT_CLOSED;
        CHECK(c.n == 1 && c.ev[0].token == (wake ? -1 : 7) && c.ev[0].events == events, "n=%d events=%d", c.n, c.ev[0].events);
        pion_udp_poller_close(c.poller);
        if (wake) {
            pion_udp_close(s);
        }
    }
}

// A limit of more seconds than 32 bits hold blocks like any other, with nothing due when it starts, until a wake.
static void test_poller_wait_us_longest(void) {
    static const int64_t limits[] = {2147483647999999LL, 2147483648000000LL, 4294967296000000LL, INT64_MAX};
    for (size_t i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
        wait_ctx_t c;
        memset(&c, 0, sizeof(c));
        c.poller = open_poller();
        c.timeout_us = limits[i];
        pthread_t t;
        start_wait(&t, &c);
        sleep_ms(20);
        CHECK(!__atomic_load_n(&c.done, __ATOMIC_ACQUIRE), "limit %lld ended by itself: n=%d", (long long)limits[i], c.n);
        CHECK(pion_udp_poller_wake(c.poller) == 0, "wake");
        pthread_join(t, NULL);
        CHECK(c.n == 1 && c.ev[0].token == -1 && c.ev[0].events == PION_UDP_EVENT_WAKE, "limit %lld: n=%d events=%d",
              (long long)limits[i], c.n, c.ev[0].events);
        pion_udp_poller_close(c.poller);
    }
}

// Registry edits reach a wait in progress and never show up as a WAKE event.
static void test_poller_edits_during_wait(void) {
    int64_t a = bind_v4();
    int64_t b = bind_v4();
    pthread_t t;
    wait_ctx_t c;
    memset(&c, 0, sizeof(c));
    c.poller = open_poller();
    c.timeout_ms = 300;
    start_wait(&t, &c);
    for (int i = 0; i < 20; i++) {
        CHECK(pion_udp_poller_add(c.poller, a, 1, PION_UDP_EVENT_READ) == 0, "add");
        CHECK(pion_udp_poller_modify(c.poller, a, 0) == 0, "modify");
        CHECK(pion_udp_poller_remove(c.poller, a) == 0, "remove");
        sleep_ms(1);
    }
    pthread_join(t, NULL);
    CHECK(c.n == 0, "edits alone end no wait: n=%d events=%d", c.n, c.ev[0].events);

    c.timeout_ms = -1;
    start_wait(&t, &c);
    CHECK(pion_udp_poller_add(c.poller, a, 1, PION_UDP_EVENT_READ) == 0, "add");
    // A socket removed during the wait is let go: closing it neither blocks nor is reported.
    CHECK(pion_udp_poller_add(c.poller, b, 2, PION_UDP_EVENT_READ) == 0, "add");
    sleep_ms(5);
    CHECK(pion_udp_poller_remove(c.poller, b) == 0 && pion_udp_close(b) == 0, "remove and close");
    sleep_ms(5);
    CHECK(pion_udp_poller_modify(c.poller, a, PION_UDP_EVENT_WRITE) == 0, "modify to a ready event");
    pthread_join(t, NULL);
    CHECK(c.n == 1 && c.ev[0].token == 1 && c.ev[0].events == PION_UDP_EVENT_WRITE, "n=%d token=%d events=%d", c.n,
          c.ev[0].token, c.ev[0].events);
    pion_udp_poller_close(c.poller);
    pion_udp_close(a);
}

// With room for one event per call, a socket that stays writable and a steady stream of wakes hide
// neither a close nor each other.
static void test_poller_small_buffer_is_fair(void) {
    int64_t p = open_poller();
    int64_t busy[2] = {bind_v4(), bind_v4()};
    int64_t closed[3] = {bind_v4(), bind_v4(), bind_v4()};
    CHECK(pion_udp_poller_add(p, busy[0], 0, PION_UDP_EVENT_WRITE) == 0, "add");
    CHECK(pion_udp_poller_add(p, closed[0], 10, 0) == 0, "add");
    CHECK(pion_udp_poller_add(p, closed[1], 11, 1) == 0, "add");
    CHECK(pion_udp_poller_add(p, busy[1], 1, PION_UDP_EVENT_WRITE) == 0, "add");
    CHECK(pion_udp_poller_add(p, closed[2], 12, 0) == 0, "add");
    for (int i = 0; i < 3; i++) {
        CHECK(pion_udp_close(closed[i]) == 0, "close");
    }
    int seen[3] = {0, 0, 0}; // wakes, busy[0], busy[1]
    int closes[3] = {0, 0, 0};
    for (int i = 0; i < 30; i++) {
        CHECK(pion_udp_poller_wake(p) == 0, "wake");
        pion_udp_event_t ev;
        CHECK(pion_udp_poller_wait(p, &ev, 1, 5000) == 1, "one event");
        if (ev.token >= 10) {
            CHECK(ev.events == PION_UDP_EVENT_CLOSED, "closed: %d", ev.events);
            closes[ev.token - 10]++;
        } else {
            CHECK(ev.events == (ev.token < 0 ? PION_UDP_EVENT_WAKE : PION_UDP_EVENT_WRITE), "events %d", ev.events);
            seen[ev.token + 1]++;
        }
        if (i == 5) { // WAKE and five sockets: one turn each
            CHECK(closes[0] == 1 && closes[1] == 1 && closes[2] == 1, "every close within one turn");
            CHECK(seen[0] == 1 && seen[1] == 1 && seen[2] == 1, "everything else too");
        }
    }
    CHECK(closes[0] == 1 && closes[1] == 1 && closes[2] == 1, "each close once");
    CHECK(seen[0] == 9 && seen[1] == 9 && seen[2] == 9, "equal turns: %d %d %d", seen[0], seen[1], seen[2]);

    // Removing a socket that already had its turn does not skip the next one.
    int64_t c = bind_v4();
    CHECK(pion_udp_poller_add(p, c, 2, PION_UDP_EVENT_WRITE) == 0, "add");
    pion_udp_event_t ev;
    do {
        CHECK(pion_udp_poller_wait(p, &ev, 1, 5000) == 1, "one event");
    } while (ev.token != 0);
    CHECK(pion_udp_poller_remove(p, busy[0]) == 0, "remove");
    CHECK(pion_udp_poller_wait(p, &ev, 1, 5000) == 1 && ev.token == 1, "busy[1] is next, got %d", ev.token);
    CHECK(pion_udp_poller_wait(p, &ev, 1, 5000) == 1 && ev.token == 2, "then c, got %d", ev.token);
    pion_udp_poller_close(p);
    pion_udp_close(busy[0]);
    pion_udp_close(busy[1]);
    pion_udp_close(c);
}

#if defined(PION_UDP_TESTING)
typedef enum fault_op { FAULT_WAKE, FAULT_ADD, FAULT_MODIFY, FAULT_REMOVE, FAULT_CLOSE, FAULT_POLLER_CLOSE } fault_op_t;

// One call on its own thread, so that the test can give it a time limit.
typedef struct call_ctx {
    int done;                       // atomic
    fault_op_t op;
    int64_t poller;
    int64_t sock;
    int32_t rc;
} call_ctx_t;

static void *call_thread(void *arg) {
    call_ctx_t *c = (call_ctx_t *)arg;
    c->rc = c->op == FAULT_WAKE     ? pion_udp_poller_wake(c->poller)
            : c->op == FAULT_ADD    ? pion_udp_poller_add(c->poller, c->sock, 6, PION_UDP_EVENT_WRITE)
            : c->op == FAULT_MODIFY ? pion_udp_poller_modify(c->poller, c->sock, PION_UDP_EVENT_WRITE)
            : c->op == FAULT_REMOVE ? pion_udp_poller_remove(c->poller, c->sock)
            : c->op == FAULT_CLOSE  ? pion_udp_close(c->sock)
                                    : pion_udp_poller_close(c->poller);
    __atomic_store_n(&c->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void start_call(pthread_t *t, call_ctx_t *c, fault_op_t op, int64_t poller, int64_t sock) {
    memset(c, 0, sizeof(*c));
    c->op = op;
    c->poller = poller;
    c->sock = sock;
    CHECK(pthread_create(t, NULL, call_thread, c) == 0, "thread");
}

// Joins a thread that must end within 10 s. The limit does not depend on the poller under test.
static void join_soon(pthread_t t, int *done, const char *what, int a, int b) {
    int64_t deadline = pion_udp_monotonic_ns() + 10 * 1000000000LL;
    while (!__atomic_load_n(done, __ATOMIC_ACQUIRE)) {
        CHECK(pion_udp_monotonic_ns() < deadline, "%s hangs (%d, %d)", what, a, b);
        sleep_ms(1);
    }
    pthread_join(t, NULL);
}

static void await_faults(int32_t before, int32_t n) {
    int64_t deadline = pion_udp_monotonic_ns() + 10 * 1000000000LL;
    while (pion_udp_test_wake_faults_met() - before < n) {
        CHECK(pion_udp_monotonic_ns() < deadline, "no signal was refused");
        sleep_ms(1);
    }
}

// A signal that was not sent for lack of buffers (Windows) is neither forgotten nor taken for sent:
// each operation sends it again until the unlimited wait lets go.
static void test_poller_unsent_signal(void) {
    for (int op = 0; op < FAULT_POLLER_CLOSE; op++) {
        int64_t s = bind_v4();
        int64_t s2 = bind_v4();
        wait_ctx_t c;
        pthread_t t;
        memset(&c, 0, sizeof(c));
        c.poller = open_poller();
        c.timeout_ms = -1;
        if (op != FAULT_WAKE) { // waits on an empty registry
            CHECK(pion_udp_poller_add(c.poller, s, 5, op == FAULT_CLOSE ? 0 : 1) == 0, "add");
        }
        start_wait(&t, &c);
        pion_udp_test_set_wake_fault(PION_UDP_E_WOULD_BLOCK, 3);
        int32_t rc = op == FAULT_WAKE     ? pion_udp_poller_wake(c.poller)
                     : op == FAULT_ADD    ? pion_udp_poller_add(c.poller, s2, 6, PION_UDP_EVENT_WRITE)
                     : op == FAULT_MODIFY ? pion_udp_poller_modify(c.poller, s, PION_UDP_EVENT_WRITE)
                     : op == FAULT_REMOVE ? pion_udp_poller_remove(c.poller, s)
                                          : pion_udp_close(s);
        CHECK(rc == 0, "op %d: %d", op, rc);
        CHECK(pion_udp_test_wake_faults_left() == 0, "op %d met every fault", op);
        if (op == FAULT_REMOVE) { // nothing to report: end the wait
            CHECK(pion_udp_close(s) == 0, "the pin is gone");
            CHECK(pion_udp_poller_wake(c.poller) == 0, "wake");
        }
        pthread_join(t, NULL);
        static const int32_t token[] = {-1, 6, 5, -1, 5};
        static const int32_t events[] = {PION_UDP_EVENT_WAKE, PION_UDP_EVENT_WRITE, PION_UDP_EVENT_WRITE,
                                         PION_UDP_EVENT_WAKE, PION_UDP_EVENT_CLOSED};
        CHECK(c.n == 1 && c.ev[0].token == token[op] && c.ev[0].events == events[op],
              "op %d: n=%d token=%d events=%d", op, c.n, c.ev[0].token, c.ev[0].events);
        CHECK(pion_udp_poller_wait(c.poller, c.ev, 4, 0) >= 0, "the channel still works");
        CHECK(pion_udp_poller_close(c.poller) == 0, "close poller");
        if (op != FAULT_CLOSE && op != FAULT_REMOVE) {
            CHECK(pion_udp_close(s) == 0, "close");
        }
        CHECK(pion_udp_close(s2) == 0, "close");
    }
}

typedef enum lost_wait { LOST_EMPTY, LOST_SILENT, LOST_PINNED, LOST_WAITS } lost_wait_t;

// Signals are refused until every result is in: an unlimited wait still ends when the poller or a
// socket is closed or someone wakes it, each event comes once, and later waits return the error.
static void test_poller_lost_channel(void) {
    const int32_t hard = PION_UDP_E_OS_BASE - ENOBUFS;
    // Refused for good, refused for lack of buffers, and (status 0) claimed as sent but lost.
    const int32_t faults[3] = {hard, PION_UDP_E_WOULD_BLOCK, 0};
    static const fault_op_t ops[3] = {FAULT_POLLER_CLOSE, FAULT_CLOSE, FAULT_WAKE};
    for (int k = 0; k < 9 * LOST_WAITS; k++) {
        const int32_t fault = faults[k % 3];
        const fault_op_t op = ops[k / 3 % 3];
        const lost_wait_t kind = (lost_wait_t)(k / 9);
        if ((fault == 0 && op != FAULT_POLLER_CLOSE) || (op == FAULT_CLOSE && kind == LOST_EMPTY)) {
            continue; // the channel does not lose what the OS took; nothing to close
        }
        int64_t s = bind_v4();
        wait_ctx_t c;
        call_ctx_t call;
        pthread_t t;
        pthread_t u;
        memset(&c, 0, sizeof(c));
        c.poller = open_poller();
        c.timeout_ms = -1;
        if (kind != LOST_EMPTY) {
            CHECK(pion_udp_poller_add(c.poller, s, 5, kind == LOST_PINNED ? PION_UDP_EVENT_READ : 0) == 0, "add");
        }
        start_wait(&t, &c);
        int32_t met = pion_udp_test_wake_faults_met();
        pion_udp_test_set_wake_fault(fault, -1);
        if (fault == 0) { // the waiter counts as signalled, but nothing reaches it
            CHECK(pion_udp_poller_wake(c.poller) == 0, "lost wake");
        }
        start_call(&u, &call, op, c.poller, s);
        join_soon(u, &call.done, "call", k, op);
        join_soon(t, &c.done, "wait", k, op);
        CHECK(call.rc == 0, "case %d: %d", k, call.rc);
        // The shutdown in a socket close may end the OS poll by itself; then the channel is still good.
        int broken = pion_udp_test_wake_faults_met() - met >= 8;
        CHECK(op == FAULT_POLLER_CLOSE || broken || (op == FAULT_CLOSE && kind == LOST_PINNED), "case %d met no fault", k);
        if (op == FAULT_POLLER_CLOSE) {
            CHECK(c.n == PION_UDP_E_BAD_HANDLE, "case %d: %d", k, c.n);
        } else {
            CHECK(c.n == 1 && c.ev[0].token == (op == FAULT_WAKE ? -1 : 5) &&
                      c.ev[0].events == (op == FAULT_WAKE ? PION_UDP_EVENT_WAKE : PION_UDP_EVENT_CLOSED),
                  "case %d: n=%d token=%d events=%d", k, c.n, c.ev[0].token, c.ev[0].events);
            for (int i = 0; i < 2 && broken; i++) { // not reported again, and no wait blocks on a dead channel
                int32_t rc = pion_udp_poller_wait(c.poller, c.ev, 4, -1);
                CHECK(rc <= PION_UDP_E_OS_BASE, "case %d: later wait %d", k, rc);
                CHECK(fault != hard || rc == hard, "case %d: the first error is kept: %d", k, rc);
            }
            // What is due still comes first, and edits need no signal.
            int64_t s2 = bind_v4();
            CHECK(pion_udp_poller_add(c.poller, s2, 7, PION_UDP_EVENT_WRITE) == 0, "add");
            CHECK(pion_udp_poller_wait(c.poller, c.ev, 4, -1) == 1 && c.ev[0].token == 7, "due events first");
            CHECK(pion_udp_close(s2) == 0 && pion_udp_poller_wake(c.poller) == 0, "close and wake");
            CHECK(pion_udp_poller_wait(c.poller, c.ev, 4, -1) == 2, "CLOSED and WAKE");
            int32_t rc = pion_udp_poller_wait(c.poller, c.ev, 4, 0);
            CHECK(broken ? rc <= PION_UDP_E_OS_BASE : rc == 0, "each once: %d", rc);
            CHECK(pion_udp_poller_close(c.poller) == 0, "close poller");
        }
        pion_udp_test_set_wake_fault(0, 0);
        CHECK(pion_udp_poller_wake(c.poller) == PION_UDP_E_BAD_HANDLE, "closed");
        CHECK(op == FAULT_CLOSE || pion_udp_close(s) == 0, "close");
    }

    // A channel that ends by itself is an error too, neither a busy loop nor a wait without end.
    for (int during = 0; during < 2; during++) {
        wait_ctx_t c;
        pthread_t t;
        memset(&c, 0, sizeof(c));
        c.poller = open_poller();
        c.timeout_ms = -1;
        if (during) {
            start_wait(&t, &c);
        }
        pion_udp_test_cut_channel(c.poller);
        if (!during) {
            CHECK(pthread_create(&t, NULL, wait_thread, &c) == 0, "thread");
        }
        join_soon(t, &c.done, "wait on a cut channel", during, 0);
        CHECK(c.n <= PION_UDP_E_OS_BASE, "cut: %d", c.n);
        CHECK(pion_udp_poller_wake(c.poller) == 0, "wake");
        CHECK(pion_udp_poller_wait(c.poller, c.ev, 4, -1) == 1 && c.ev[0].events == PION_UDP_EVENT_WAKE, "WAKE");
        CHECK(pion_udp_poller_close(c.poller) == 0, "close poller");
    }

    // An edit that keeps being refused pins its socket and the poller; neither close waits for ever.
    for (int which = 0; which < 3; which++) { // no close, the socket's, the poller's
        int64_t s = bind_v4();
        wait_ctx_t c;
        call_ctx_t edit;
        call_ctx_t closer;
        pthread_t t[3];
        memset(&c, 0, sizeof(c));
        c.poller = open_poller();
        c.timeout_ms = -1;
        start_wait(&t[0], &c);
        int32_t met = pion_udp_test_wake_faults_met();
        pion_udp_test_set_wake_fault(PION_UDP_E_WOULD_BLOCK, -1);
        start_call(&t[1], &edit, FAULT_ADD, c.poller, s);
        await_faults(met, 1);
        if (which > 0) {
            start_call(&t[2], &closer, which == 1 ? FAULT_CLOSE : FAULT_POLLER_CLOSE, c.poller, s);
            join_soon(t[2], &closer.done, "close", which, 0);
            CHECK(closer.rc == 0, "close %d", closer.rc);
        }
        join_soon(t[1], &edit.done, "add", which, 0);
        // Once the poller closes, the edit needs no signal any more.
        CHECK(edit.rc == PION_UDP_E_WOULD_BLOCK || (which == 2 && edit.rc == 0), "add %d: %d", which, edit.rc);
        if (which != 2) {
            CHECK(!__atomic_load_n(&c.done, __ATOMIC_ACQUIRE), "a refused edit ends no wait");
            CHECK(pion_udp_poller_close(c.poller) == 0, "close poller");
        }
        join_soon(t[0], &c.done, "wait", which, 0);
        CHECK(c.n == PION_UDP_E_BAD_HANDLE, "closed: %d", c.n);
        pion_udp_test_set_wake_fault(0, 0);
        CHECK(which == 1 || pion_udp_close(s) == 0, "close");
    }
}

// A signal that fails for good leaves the registration as it was: the caller can retry, and a
// close of the socket still finds the poller.
static void test_poller_failed_signal_changes_nothing(void) {
    const int32_t hard = PION_UDP_E_OS_BASE - ENOBUFS;
    int64_t s = bind_v4();
    int64_t s2 = bind_v4();
    wait_ctx_t c;
    pthread_t t;
    memset(&c, 0, sizeof(c));
    c.poller = open_poller();
    c.timeout_ms = -1;
    CHECK(pion_udp_poller_add(c.poller, s, 5, PION_UDP_EVENT_READ) == 0, "add");
    start_wait(&t, &c);
    pion_udp_test_set_wake_fault(hard, -1);
    for (int i = 0; i < 2; i++) { // a retry fails in the same way: the socket is still registered
        CHECK(pion_udp_poller_remove(c.poller, s) == hard, "remove");
        CHECK(pion_udp_poller_modify(c.poller, s, PION_UDP_EVENT_WRITE) == hard, "modify");
        CHECK(pion_udp_poller_add(c.poller, s2, 6, PION_UDP_EVENT_WRITE) == hard, "add");
    }
    pion_udp_test_set_wake_fault(0, 0);
    // The old mask is in force: a datagram, not writability, ends the wait.
    CHECK(send_simple(s2, local_addr(s), -1, (const uint8_t *)"m", 1, 0) == 0, "send");
    pthread_join(t, NULL);
    CHECK(c.n == 1 && c.ev[0].token == 5 && c.ev[0].events == PION_UDP_EVENT_READ, "n=%d token=%d events=%d", c.n,
          c.ev[0].token, c.ev[0].events);
    drain_socket(s);

    // Closing the socket after a failed remove: the wait lets go of it and reports the close.
    start_wait(&t, &c);
    pion_udp_test_set_wake_fault(hard, 1);
    CHECK(pion_udp_poller_remove(c.poller, s) == hard, "remove");
    pion_udp_test_set_wake_fault(hard, 2);
    CHECK(pion_udp_close(s) == 0, "close");
    pion_udp_test_set_wake_fault(0, 0);
    pthread_join(t, NULL);
    CHECK(c.n == 1 && c.ev[0].token == 5 && c.ev[0].events == PION_UDP_EVENT_CLOSED, "n=%d events=%d", c.n,
          c.ev[0].events);

    // The retry succeeds once signals do.
    CHECK(pion_udp_poller_add(c.poller, s2, 6, PION_UDP_EVENT_READ) == 0, "add");
    start_wait(&t, &c);
    pion_udp_test_set_wake_fault(hard, 1);
    CHECK(pion_udp_poller_remove(c.poller, s2) == hard, "remove");
    CHECK(pion_udp_poller_remove(c.poller, s2) == 0 && pion_udp_close(s2) == 0, "remove again and close");
    CHECK(pion_udp_poller_close(c.poller) == 0, "close poller");
    pthread_join(t, NULL);
    CHECK(c.n == PION_UDP_E_BAD_HANDLE, "closed: %d", c.n);
}
#endif

// One socket in two pollers: both report its close.
static void test_poller_shared_socket(void) {
    int64_t s = bind_v4();
    wait_ctx_t c[2];
    pthread_t t[2];
    memset(c, 0, sizeof(c));
    for (int i = 0; i < 2; i++) {
        c[i].poller = open_poller();
        c[i].timeout_ms = -1;
        CHECK(pion_udp_poller_add(c[i].poller, s, i, PION_UDP_EVENT_READ) == 0, "add");
        start_wait(&t[i], &c[i]);
    }
    CHECK(pion_udp_close(s) == 0, "close");
    for (int i = 0; i < 2; i++) {
        pthread_join(t[i], NULL);
        CHECK(c[i].n == 1 && c[i].ev[0].token == i && c[i].ev[0].events == PION_UDP_EVENT_CLOSED, "poller %d", i);
        pion_udp_poller_close(c[i].poller);
    }
}

// Fixed work per thread and round: a loaded machine must not turn a time window into a longer flood.
enum { STRESS_SOCKS = 4, STRESS_CALLS = 2000, STRESS_CLOSES = 200 };

typedef struct stress {
    int64_t poller;
    int64_t socks[STRESS_SOCKS];    // atomics: replaced by the socket closers
    int wakes_sent;                 // atomic
    int wakes_seen;                 // the waiter's
    int closes_seen;                // the waiter's
} stress_t;

static void *stress_waiter(void *arg) {
    stress_t *st = (stress_t *)arg;
    pion_udp_event_t ev[POLL_ALL];
    for (;;) {
        int32_t n = pion_udp_poller_wait(st->poller, ev, POLL_ALL, -1);
        if (n == PION_UDP_E_BAD_HANDLE) {
            return NULL;
        }
        CHECK(n > 0, "unlimited wait returned %d", n);
        for (int32_t i = 0; i < n; i++) {
            if (ev[i].token == -1) {
                CHECK(ev[i].events == PION_UDP_EVENT_WAKE, "wake events %d", ev[i].events);
                st->wakes_seen++;
            } else {
                CHECK(ev[i].token < STRESS_SOCKS && ev[i].events != 0 && (ev[i].events & PION_UDP_EVENT_WAKE) == 0,
                      "token %d events %d", ev[i].token, ev[i].events);
                st->closes_seen += ev[i].events == PION_UDP_EVENT_CLOSED;
            }
        }
    }
}

static void *stress_waker(void *arg) {
    stress_t *st = (stress_t *)arg;
    for (int i = 0; i < STRESS_CALLS; i++) {
        int32_t rc = pion_udp_poller_wake(st->poller);
        CHECK(rc == 0 || rc == PION_UDP_E_BAD_HANDLE, "wake %d", rc);
        if (rc == 0) {
            __atomic_fetch_add(&st->wakes_sent, 1, __ATOMIC_RELAXED);
        }
    }
    return NULL;
}

static void *stress_editor(void *arg) {
    stress_t *st = (stress_t *)arg;
    for (int i = 0; i < STRESS_CALLS; i++) {
        int64_t s = __atomic_load_n(&st->socks[i % STRESS_SOCKS], __ATOMIC_ACQUIRE);
        int32_t rc = i % 7 == 0 ? pion_udp_poller_remove(st->poller, s)
                                : pion_udp_poller_modify(st->poller, s, (i / STRESS_SOCKS) % 4);
        CHECK(rc == 0 || rc == PION_UDP_E_BAD_HANDLE || rc == PION_UDP_E_INVALID_INPUT, "edit %d", rc);
        rc = pion_udp_poller_add(st->poller, s, i % STRESS_SOCKS, i % 4);
        CHECK(rc == 0 || rc == PION_UDP_E_BAD_HANDLE || rc == PION_UDP_E_INVALID_INPUT || rc == PION_UDP_E_TABLE_FULL,
              "add %d", rc);
    }
    return NULL;
}

static void *stress_socket_closer(void *arg) {
    stress_t *st = (stress_t *)arg;
    for (int i = 0; i < STRESS_CLOSES; i++) {
        int64_t fresh = bind_v4();
        CHECK(fresh > 0, "bind %lld", (long long)fresh);
        int64_t old = __atomic_exchange_n(&st->socks[i % STRESS_SOCKS], fresh, __ATOMIC_ACQ_REL);
        CHECK(pion_udp_close(old) == 0, "every socket is closed once");
        int32_t rc = pion_udp_poller_add(st->poller, fresh, i % STRESS_SOCKS, 1);
        CHECK(rc == 0 || rc == PION_UDP_E_BAD_HANDLE || rc == PION_UDP_E_INVALID_INPUT || rc == PION_UDP_E_TABLE_FULL,
              "add %d", rc);
    }
    return NULL;
}

// wait x wake x add / modify / remove x socket close x poller close. A lost wakeup or a deadlock
// hangs it, a descriptor used after its close trips the sanitizers or a CHECK.
static void test_poller_stress(void) {
    int wakes = 0;
    int closes = 0;
    for (int round = 0; round < 12; round++) {
        stress_t st;
        memset(&st, 0, sizeof(st));
        st.poller = open_poller();
        for (int i = 0; i < STRESS_SOCKS; i++) {
            st.socks[i] = bind_v4();
            CHECK(pion_udp_poller_add(st.poller, st.socks[i], i, 1) == 0, "add");
        }
        void *(*const fns[6])(void *) = {stress_waiter, stress_waker, stress_waker,
                                         stress_editor, stress_socket_closer, stress_socket_closer};
        pthread_t t[6];
        for (int i = 0; i < 6; i++) {
            CHECK(pthread_create(&t[i], NULL, fns[i], &st) == 0, "thread");
        }
        if (round % 2 == 0) { // halfway: the others keep using the poller while it closes and after
            while (__atomic_load_n(&st.wakes_sent, __ATOMIC_RELAXED) < STRESS_CALLS) {
                sched_yield();
            }
            CHECK(pion_udp_poller_close(st.poller) == 0, "close poller");
        }
        for (int i = 1; i < 6; i++) {
            pthread_join(t[i], NULL);
        }
        if (round % 2 != 0) {
            CHECK(pion_udp_poller_close(st.poller) == 0, "close poller");
        }
        pthread_join(t[0], NULL);
        CHECK(st.wakes_seen <= st.wakes_sent, "wakes seen %d > sent %d", st.wakes_seen, st.wakes_sent);
        wakes += st.wakes_seen;
        closes += st.closes_seen;
        for (int i = 0; i < STRESS_SOCKS; i++) {
            CHECK(pion_udp_close(st.socks[i]) == 0, "close");
        }
    }
    CHECK(wakes > 0 && closes > 0, "the threads interleaved: wakes=%d closes=%d", wakes, closes);
}

#if defined(_WIN32) && defined(PION_UDP_TESTING)
// A port of 127.0.0.1 as Windows gives it, or 0.
static int next_port(int type) {
    struct sockaddr_in in;
    int len = (int)sizeof(in);
    memset(&in, 0, sizeof(in));
    in.sin_family = AF_INET;
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    SOCKET s = socket(AF_INET, type, 0);
    CHECK(s != INVALID_SOCKET, "socket");
    int port = bind(s, (struct sockaddr *)&in, len) == 0 && getsockname(s, (struct sockaddr *)&in, &len) == 0
                   ? ntohs(in.sin_port)
                   : 0;
    closesocket(s);
    return port;
}

// Makes `op`, which takes `each` ports, until Windows begins with the first port again, while 65534
// is taken: the call that comes to 65534 fails inside of `op`, which must not show it.
static void past_last_port(const char *what, int type, int each, void (*op)(void)) {
    struct sockaddr_in in;
    memset(&in, 0, sizeof(in));
    in.sin_family = AF_INET;
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    in.sin_port = htons(65534);
    SOCKET held = socket(AF_INET, type, 0);
    CHECK(held != INVALID_SOCKET, "socket");
    // Somebody else may have it, or Windows keeps it for itself: then the counter still goes round.
    if (bind(held, (struct sockaddr *)&in, sizeof(in)) != 0) {
        int e = WSAGetLastError();
        CHECK(e == WSAEADDRINUSE || e == WSAEACCES, "bind 65534: %d", e);
    }
    int port = 0;
    // Other processes take ports as well, and Windows may keep blocks of 100 back: the aim is wide.
    for (int i = 0; port < 65000 || port > 65500; i++) {
        CHECK(i < 100000, "the ports do not go up one by one: %d", port);
        port = next_port(type);
    }
    int32_t met = pion_udp_test_last_ports();
    for (int i = (65535 - port) / each + 8; i > 0; i--) {
        op();
    }
    int then = next_port(type);
    CHECK(then < port, "still at the end: %d, then %d", port, then);
    printf("note last_port %s: from %d to %d, refused %d\n", what, port, then, (int)(pion_udp_test_last_ports() - met));
    closesocket(held);
}

static void bind_once(void) {
    int64_t s = bind_v4();
    CHECK(s > 0, "bind %lld", (long long)s);
    CHECK(pion_udp_close(s) == 0, "close");
}

static void bind_multicast_once(void) {
    int64_t s = pion_udp_bind_multicast(4, 0);
    CHECK(s > 0, "bind_multicast %lld", (long long)s);
    CHECK(pion_udp_close(s) == 0, "close");
}

static void poller_once(void) { CHECK(pion_udp_poller_close(open_poller()) == 0, "close poller"); }

// A connection from this port to the listener that has just ended: Windows keeps it for two minutes. Returns 0
// when somebody has the port.
static int just_ended(int port, SOCKET listener) {
    struct sockaddr_in from;
    struct sockaddr_in to;
    int len = (int)sizeof(to);
    char c;
    memset(&from, 0, sizeof(from));
    from.sin_family = AF_INET;
    from.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    from.sin_port = htons((uint16_t)port);
    CHECK(getsockname(listener, (struct sockaddr *)&to, &len) == 0, "getsockname");
    SOCKET near_end = socket(AF_INET, SOCK_STREAM, 0);
    int is_there = bind(near_end, (struct sockaddr *)&from, sizeof(from)) == 0;
    if (is_there && connect(near_end, (struct sockaddr *)&to, len) == 0) {
        SOCKET far_end = accept(listener, NULL, NULL);
        CHECK(shutdown(near_end, SD_SEND) == 0 && recv(far_end, &c, 1, 0) == 0 && shutdown(far_end, SD_SEND) == 0 &&
                  recv(near_end, &c, 1, 0) == 0,
              "end: %d", WSAGetLastError());
        closesocket(far_end);
    } else if (is_there) { // that very one is there from before
        CHECK(WSAGetLastError() == WSAEADDRINUSE, "connect from %d: %d", port, WSAGetLastError());
    }
    closesocket(near_end);
    return is_there;
}

// The last port that Windows gives before it begins with the first one anew, and the one before that. It passes by those
// that such connections keep, and the tests before this leave many of them: any port may be the last one.
static int last_port(int *before) {
    int last = 0;
    int port;
    for (*before = 0; (port = next_port(SOCK_STREAM)) > last; last = port) {
        *before = last;
    }
    return last;
}

// Goes on until Windows gives this port. Returns 0 when it begins anew before that: somebody has it.
static int comes_to(int at) {
    int last = 0;
    int port;
    while ((port = next_port(SOCK_STREAM)) > last && port != at) {
        last = port;
    }
    return port == at;
}

static SOCKET listen_at(int port) {
    struct sockaddr_in in;
    memset(&in, 0, sizeof(in));
    in.sin_family = AF_INET;
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    in.sin_port = htons((uint16_t)port);
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    if (bind(s, (struct sockaddr *)&in, sizeof(in)) == 0 && listen(s, 8) == 0) {
        return s;
    }
    closesocket(s);
    return INVALID_SOCKET;
}

// Now no socket has 65534 but such a connection, and another one has the first port, both to the last port before
// 65534. Windows gives that first one to the connect that comes to 65534, and refuses it when it goes to the last port,
// too. The poller whose listener has that one meets this, and must not show it.
static void poller_past_ended_port(void) {
    int32_t met = pion_udp_test_ports_refused();
    int tries = 0;
    int last = 0;
    SOCKET listener = listen_at(0);
    CHECK(listener != INVALID_SOCKET && just_ended(65534, listener), "65534: %d", WSAGetLastError());
    just_ended(65533, listener); // else that is nearly always the last one, and nobody sees whether it is found
    closesocket(listener);
    do { // Each time it looks anew: what was kept or taken then may be free now, and the connect gets that one.
        CHECK(tries++ < 20, "never refused behind %d: does Windows keep these ports back?", last);
        int before;
        last = last_port(&before);
        listener = listen_at(last);
        if (listener == INVALID_SOCKET) {
            continue; // somebody has it now
        }
        int first = 49152;
        while (!just_ended(first, listener)) {
            first++;
        }
        CHECK(just_ended(65534, listener), "bind 65534: %d", WSAGetLastError());
        closesocket(listener);
        if (comes_to(before)) {
            poller_once();
        }
    } while (pion_udp_test_ports_refused() == met);
    printf("note last_port poller: refused behind %d, tries %d\n", last, tries);
}

static void test_poller_last_port(void) {
    poller_once(); // starts Winsock
    past_last_port("bind", SOCK_DGRAM, 1, bind_once);
    past_last_port("bind_multicast", SOCK_DGRAM, 1, bind_multicast_once);
    past_last_port("poller", SOCK_STREAM, 2, poller_once);
    poller_past_ended_port();
}
#endif

// ---------------------------------------------------------------------------------------------
// Strict DSCP
// ---------------------------------------------------------------------------------------------

#if defined(__APPLE__) && TARGET_OS_IPHONE
#define DSCP_SUPPORTED 0
#else
#define DSCP_SUPPORTED 1
#endif

// Sends one datagram alone and one through `send_batch`; both must arrive as (dscp << 2) | ecn.
static void check_marking(int64_t send, int64_t recv, int32_t dscp, int32_t ecn) {
    addr_t dst = local_addr(recv);
    uint8_t desc[PION_UDP_TX_DESC_SIZE];
    memset(desc, 0, sizeof(desc));
    wr32(desc, dst.family);
    wr32(desc + 4, dst.port);
    wr64(desc + 8, dst.hi);
    wr64(desc + 16, dst.lo);
    wr32(desc + 28, ecn);
    wr64(desc + 64, 1);
    for (int batch = 0; batch < 2; batch++) {
        int32_t rc = batch ? pion_udp_send_batch(send, desc, 1, (const uint8_t *)"b", 1, -1)
                           : send_simple(send, dst, ecn, (const uint8_t *)"s", 1, 0);
        CHECK(rc == batch, "send rc=%d batch=%d", rc, batch);
        uint8_t buf[2048];
        uint8_t meta_buf[PION_UDP_META_SIZE];
        CHECK(recv_wait(recv, buf, (int64_t)sizeof(buf), 1, meta_buf) == 1, "recv");
        meta_t m = read_meta(meta_buf);
        CHECK(m.ecn == ecn, "ecn %d != %d", m.ecn, ecn);
#if defined(__linux__) || defined(__APPLE__)
        CHECK(m.tclass == ((dscp << 2) | ecn), "family %d batch %d: traffic class %d for dscp %d", dst.family, batch,
              m.tclass, dscp);
#else
        (void)dscp;
#endif
    }
}

static void test_try_set_dscp(void) {
    static const int32_t bad[] = {INT32_MIN, -1, 0, 64, 0x40 | 10, INT32_MAX};
    pion_udp_set_dscp(12);
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(pion_udp_try_set_dscp(bad[i]) == PION_UDP_E_INVALID_INPUT, "dscp %d", bad[i]);
        CHECK(pion_udp_dscp() == 12, "unchanged by %d", bad[i]);
    }
#if DSCP_SUPPORTED
    for (int32_t d = 1; d <= 63; d++) {
        CHECK(pion_udp_try_set_dscp(d) == 0 && pion_udp_dscp() == d, "dscp %d", d);
    }
#else
    CHECK(pion_udp_try_set_dscp(46) == PION_UDP_E_UNSUPPORTED && pion_udp_dscp() == 12, "unsupported");
#endif
    pion_udp_clear_dscp();
    CHECK(pion_udp_dscp() == 0, "cleared");
#if DSCP_SUPPORTED
    for (int fam = 4; fam <= 6; fam += 2) {
        int64_t send = fam == 4 ? bind_v4() : bind_v6();
        int64_t recv = fam == 4 ? bind_v4() : bind_v6();
        if (send <= 0 || recv <= 0) {
            continue;
        }
        static const int32_t marks[] = {1, 10, 46, 63};
        for (size_t i = 0; i < sizeof(marks) / sizeof(marks[0]); i++) {
            CHECK(pion_udp_try_set_dscp(marks[i]) == 0, "set");
            check_marking(send, recv, marks[i], (int32_t)(i % 4));
        }
#if defined(__linux__)
        // An EINVAL that the destination causes (port 0) must not turn marking off.
        int64_t probe = fam == 4 ? bind_v4() : bind_v6();
        addr_t zero = local_addr(recv);
        zero.port = 0;
        int32_t rc = send_simple(probe, zero, 2, (const uint8_t *)"x", 1, 0);
        CHECK(rc == PION_UDP_E_OS_BASE - EINVAL, "port 0: %d", rc);
        CHECK(pion_udp_sendmsg_einval(probe) == 0, "no IP_TOS latch");
        check_marking(probe, recv, 63, 2);
        pion_udp_close(probe);
#endif
        pion_udp_clear_dscp();
        check_marking(send, recv, 0, 1);
        pion_udp_close(send);
        pion_udp_close(recv);
    }
#endif
}

typedef struct named_test {
    const char *name;
    void (*fn)(void);
} named_test_t;

static void test_recv_after_shutdown_slow(void) { test_recv_after_shutdown_rd(0); }
#if defined(__APPLE__)
static void test_recv_after_shutdown_fast(void) { test_recv_after_shutdown_rd(1); }

static size_t apple_raise_nofile_for_bind_test(void) {
    struct rlimit rl;
    size_t cur = 256;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        if (rl.rlim_cur < 2048 && rl.rlim_max > rl.rlim_cur) {
            rlim_t target = rl.rlim_max < 2048 ? rl.rlim_max : 2048;
            struct rlimit next = {target, rl.rlim_max};
            if (setrlimit(RLIMIT_NOFILE, &next) == 0) {
                rl.rlim_cur = target;
            }
        }
        if (rl.rlim_cur > 0) {
            cur = (size_t)rl.rlim_cur;
        }
    }
    return cur;
}

static int apple_default_is_dual_stack(void) {
    int64_t s = pion_udp_bind(6, 0, 0, 0, 0, -1);
    CHECK(s > 0, "default [::]:0 bind probe failed: %lld", (long long)s);
    int dual = (pion_udp_only_v6(s) == 0);
    CHECK(pion_udp_close(s) == 0, "close default [::]:0 probe");
    return dual;
}

static int apple_count_open_fds(void) {
    struct rlimit rl;
    int limit = 4096;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < (rlim_t)limit) {
        limit = (int)rl.rlim_cur;
    }
    int count = 0;
    for (int fd = 0; fd < limit; fd++) {
        if (fcntl(fd, F_GETFD) != -1) {
            count++;
        }
    }
    return count;
}

static void check_v4_loopback_echo(int64_t sender, int64_t recv, int32_t port, uint32_t tag) {
    uint8_t tx[8];
    uint8_t rx[64];
    uint8_t meta_buf[PION_UDP_META_SIZE];
    wr32(tx, (int32_t)tag);
    wr32(tx + 4, port);
    int32_t rc = pion_udp_send(sender, 4, 0, V4_LOCALHOST, port, 0, -1, 0, 0, 0, 0, -1, tx, (int64_t)sizeof(tx));
    CHECK(rc == 0, "send v4 to 127.0.0.1:%d failed: %d", port, rc);
    int32_t n = recv_wait(recv, rx, (int64_t)sizeof(rx), 1, meta_buf);
    CHECK(n == 1, "recv v4 on dual-stack port %d returned %d", port, n);
    meta_t m = read_meta(meta_buf);
    CHECK(m.len == (int32_t)sizeof(tx) && memcmp(rx, tx, sizeof(tx)) == 0,
          "payload mismatch on port %d (tag=%u)", port, tag);
}

static void check_v4_port_blocked(int32_t port) {
    int64_t probe_any = pion_udp_bind(4, 0, 0, port, 0, -1);
    if (probe_any > 0) {
        pion_udp_close(probe_any);
    }
    CHECK(probe_any == PION_UDP_E_OS_BASE - EADDRINUSE,
          "0.0.0.0:%d bind should fail with EADDRINUSE, got %lld", port, (long long)probe_any);
    int64_t probe_lo = pion_udp_bind(4, 0, V4_LOCALHOST, port, 0, -1);
    if (probe_lo > 0) {
        pion_udp_close(probe_lo);
    }
    CHECK(probe_lo == PION_UDP_E_OS_BASE - EADDRINUSE,
          "127.0.0.1:%d bind should fail with EADDRINUSE, got %lld", port, (long long)probe_lo);
}

static void test_apple_dual_stack_ephemeral_no_v4_collision(void) {
    size_t nofile = apple_raise_nofile_for_bind_test();
    size_t n_occ = nofile / 3;
    if (n_occ > 512) {
        n_occ = 512;
    }
    CHECK(n_occ >= 16, "RLIMIT_NOFILE too small: %zu", nofile);

    int64_t occ[512];
    uint8_t occupied[65536];
    memset(occupied, 0, sizeof(occupied));
    for (size_t i = 0; i < n_occ; i++) {
        int64_t ip_lo = (i % 2 == 0) ? 0 : V4_LOCALHOST;
        int64_t s = pion_udp_bind(4, 0, ip_lo, 0, 0, -1);
        CHECK(s > 0, "occupy v4 socket %zu failed: %lld", i, (long long)s);
        occ[i] = s;
        int32_t port = local_addr(s).port;
        CHECK(port > 0 && port < 65536, "occupied port out of range: %d", port);
        occupied[port] = (i % 2 == 0) ? 1 : 2;
    }

    int64_t sender = bind_v4();
    CHECK(sender > 0, "bind sender");

    int default_dual = apple_default_is_dual_stack();
    int total_collisions = 0;
    for (int mode = 0; mode < 2; mode++) {
        int32_t v6only = (mode == 0) ? 0 : -1;
        int iters = (mode == 0) ? 512 : 256;
        if (mode == 1 && !default_dual) {
            continue;
        }
        int mode_collisions = 0;
        for (int i = 0; i < iters; i++) {
            int64_t s = pion_udp_bind(6, 0, 0, 0, 0, v6only);
            CHECK(s > 0, "dual-stack bind mode=%d iter=%d failed: %lld", v6only, i, (long long)s);
            CHECK(pion_udp_only_v6(s) == 0, "dual-stack bind mode=%d iter=%d has only_v6=1", v6only, i);
            int32_t port = local_addr(s).port;
            CHECK(port > 0 && port < 65536, "dual-stack port out of range: %d", port);
            if (occupied[port] != 0) {
                mode_collisions++;
                if (mode_collisions <= 5) {
                    fprintf(stderr, "collision mode=%d iter=%d port=%d kind=%s\n", v6only, i, port,
                            occupied[port] == 1 ? "0.0.0.0" : "127.0.0.1");
                }
            } else {
                check_v4_loopback_echo(sender, s, port, (uint32_t)((mode << 16) | i));
                check_v4_port_blocked(port);
            }
            CHECK(pion_udp_close(s) == 0, "close dual-stack");
        }
        if (mode_collisions > 0) {
            fprintf(stderr, "SUMMARY v6only=%d: %d/%d collisions (n_occ=%zu)\n", v6only, mode_collisions, iters,
                    n_occ);
        }
        total_collisions += mode_collisions;
    }

    pion_udp_close(sender);
    for (size_t i = 0; i < n_occ; i++) {
        pion_udp_close(occ[i]);
    }
    CHECK(total_collisions == 0, "apple dual-stack ephemeral bind collided %d times with %zu occupied IPv4 sockets",
          total_collisions, n_occ);
}

static void test_apple_dual_stack_bind_boundaries(void) {
    // 1. v6only=1 on [::]:0 stays v6-only.
    int64_t v6_only = pion_udp_bind(6, 0, 0, 0, 0, 1);
    CHECK(v6_only > 0, "bind [::]:0 v6only=1 failed: %lld", (long long)v6_only);
    CHECK(pion_udp_only_v6(v6_only) == 1, "expected only_v6=1");
    addr_t a6 = local_addr(v6_only);
    CHECK(a6.family == 6 && a6.port > 0, "v6only=1 local_addr");
    pion_udp_close(v6_only);

    // 2. Explicit non-zero port on [::]:P binds P directly and receives IPv4 traffic.
    int64_t explicit_sock = -1;
    int32_t target_port = 0;
    for (int attempt = 0; attempt < 8; attempt++) {
        int64_t tmp = pion_udp_bind(6, 0, 0, 0, 0, 0);
        CHECK(tmp > 0, "pick free port");
        target_port = local_addr(tmp).port;
        pion_udp_close(tmp);
        explicit_sock = pion_udp_bind(6, 0, 0, target_port, 0, 0);
        if (explicit_sock > 0) {
            break;
        }
        CHECK(explicit_sock == PION_UDP_E_OS_BASE - EADDRINUSE, "explicit bind failed: %lld",
              (long long)explicit_sock);
    }
    CHECK(explicit_sock > 0, "explicit [::]:%d bind failed", target_port);
    CHECK(local_addr(explicit_sock).port == target_port, "explicit port mismatch");
    CHECK(pion_udp_only_v6(explicit_sock) == 0, "explicit dual-stack only_v6");
    int64_t sender_v4 = bind_v4();
    check_v4_loopback_echo(sender_v4, explicit_sock, target_port, 0xE701u);
    pion_udp_close(sender_v4);
    pion_udp_close(explicit_sock);

    // 3. Non-wildcard [::1]:0 is unaffected.
    int64_t sender_v6 = bind_v6();
    for (int mode = 0; mode < 2; mode++) {
        int32_t v6only = (mode == 0) ? 0 : -1;
        int64_t lo6 = pion_udp_bind(6, 0, V6_LOCALHOST_LO, 0, 0, v6only);
        CHECK(lo6 > 0, "bind [::1]:0 v6only=%d failed: %lld", v6only, (long long)lo6);
        addr_t al = local_addr(lo6);
        CHECK(al.family == 6 && al.hi == 0 && al.lo == V6_LOCALHOST_LO && al.port > 0, "loopback v6 local_addr");
        test_send_recv(sender_v6, lo6, al, -1, (const uint8_t *)"lo6", 3, 0, 0, 0, 0);
        pion_udp_close(lo6);
    }
    pion_udp_close(sender_v6);
}

static void test_apple_dual_stack_bind_no_fd_leak(void) {
    int before = apple_count_open_fds();
    // Self-check that the fd counter actually detects an open descriptor.
    int64_t probe = pion_udp_bind(6, 0, 0, 0, 0, 0);
    CHECK(probe > 0, "fd leak probe bind failed: %lld", (long long)probe);
    CHECK(apple_count_open_fds() == before + 1, "open fd count did not increment by 1");
    CHECK(pion_udp_close(probe) == 0, "fd leak probe close failed");
    CHECK(apple_count_open_fds() == before, "open fd count did not return to baseline");

    for (int i = 0; i < 64; i++) {
        int64_t s = pion_udp_bind(6, 0, 0, 0, 0, (i % 2 == 0) ? 0 : -1);
        CHECK(s > 0, "bind %d failed: %lld", i, (long long)s);
        CHECK(pion_udp_close(s) == 0, "close %d failed", i);
    }
    int after = apple_count_open_fds();
    CHECK(after == before, "fd leak: before=%d after=%d", before, after);
}

typedef struct bind_race_arg {
    const uint8_t *occupied;
    int default_dual;
    int id;
    int collisions;
} bind_race_arg_t;

static void *bind_race_worker(void *raw) {
    bind_race_arg_t *arg = (bind_race_arg_t *)raw;
    for (int i = 0; i < 64; i++) {
        int32_t v6only = (i % 2 == 0) ? 0 : -1;
        if (v6only == -1 && !arg->default_dual) {
            v6only = 0;
        }
        int64_t s = pion_udp_bind(6, 0, 0, 0, 0, v6only);
        CHECK(s > 0, "thread %d iter %d bind failed: %lld", arg->id, i, (long long)s);
        CHECK(pion_udp_only_v6(s) == 0, "thread %d iter %d only_v6=1", arg->id, i);
        int32_t port = local_addr(s).port;
        CHECK(port > 0 && port < 65536, "thread %d iter %d bad port %d", arg->id, i, port);
        if (arg->occupied[port] != 0) {
            arg->collisions++;
        } else {
            check_v4_port_blocked(port);
        }
        CHECK(pion_udp_close(s) == 0, "thread %d iter %d close failed", arg->id, i);
    }
    return NULL;
}

static void test_apple_dual_stack_bind_concurrent(void) {
    size_t nofile = apple_raise_nofile_for_bind_test();
    size_t n_occ = nofile / 4;
    if (n_occ > 128) {
        n_occ = 128;
    }
    CHECK(n_occ >= 16, "RLIMIT_NOFILE too small: %zu", nofile);

    int64_t occ[128];
    uint8_t occupied[65536];
    memset(occupied, 0, sizeof(occupied));
    for (size_t i = 0; i < n_occ; i++) {
        int64_t ip_lo = (i % 2 == 0) ? 0 : V4_LOCALHOST;
        int64_t s = pion_udp_bind(4, 0, ip_lo, 0, 0, -1);
        CHECK(s > 0, "occupy v4 %zu failed: %lld", i, (long long)s);
        occ[i] = s;
        int32_t port = local_addr(s).port;
        CHECK(port > 0 && port < 65536, "occupied port out of range: %d", port);
        occupied[port] = 1;
    }

    int default_dual = apple_default_is_dual_stack();
    pthread_t th[4];
    bind_race_arg_t args[4];
    for (int t = 0; t < 4; t++) {
        args[t].occupied = occupied;
        args[t].default_dual = default_dual;
        args[t].id = t;
        args[t].collisions = 0;
        CHECK(pthread_create(&th[t], NULL, bind_race_worker, &args[t]) == 0, "pthread_create %d", t);
    }
    int total_collisions = 0;
    for (int t = 0; t < 4; t++) {
        pthread_join(th[t], NULL);
        total_collisions += args[t].collisions;
    }
    for (size_t i = 0; i < n_occ; i++) {
        pion_udp_close(occ[i]);
    }
    CHECK(total_collisions == 0, "concurrent dual-stack bind collided %d times", total_collisions);
}
#endif

#if defined(_WIN32)
#define TEST_EADDRINUSE WSAEADDRINUSE
#define TEST_EBADF WSAEBADF
#define TEST_ENOTSOCK WSAENOTSOCK
static int is_mcast_env_unavailable(int32_t rc) {
    return rc == PION_UDP_E_OS_BASE - WSAENETUNREACH ||
           rc == PION_UDP_E_OS_BASE - WSAEHOSTUNREACH ||
           rc == PION_UDP_E_OS_BASE - WSAEADDRNOTAVAIL;
}
#else
#define TEST_EADDRINUSE EADDRINUSE
#define TEST_EBADF EBADF
#define TEST_ENOTSOCK ENOTSOCK
static int is_mcast_env_unavailable(int32_t rc) {
    return rc == PION_UDP_E_OS_BASE - ENODEV ||
           rc == PION_UDP_E_OS_BASE - ENETUNREACH ||
           rc == PION_UDP_E_OS_BASE - EHOSTUNREACH ||
           rc == PION_UDP_E_OS_BASE - EADDRNOTAVAIL;
}
#endif

static int is_v6_unavailable(int32_t rc) {
#if defined(_WIN32)
    return rc == PION_UDP_E_OS_BASE - WSAEAFNOSUPPORT ||
           rc == PION_UDP_E_OS_BASE - WSAEPROTONOSUPPORT ||
           rc == PION_UDP_E_OS_BASE - WSAEADDRNOTAVAIL;
#else
    return rc == PION_UDP_E_OS_BASE - EAFNOSUPPORT ||
           rc == PION_UDP_E_OS_BASE - EPROTONOSUPPORT ||
           rc == PION_UDP_E_OS_BASE - EADDRNOTAVAIL;
#endif
}

static void check_all_v4_ops(int64_t s, int32_t want, const char *label) {
    const int64_t group = (int64_t)0xEFFF2A63ULL; // 239.255.42.99
    CHECK(pion_udp_join_multicast_v4(s, group, V4_LOCALHOST) == want, "%s join_v4", label);
    CHECK(pion_udp_leave_multicast_v4(s, group, V4_LOCALHOST) == want, "%s leave_v4", label);
    CHECK(pion_udp_set_multicast_if_v4(s, 0) == want, "%s if_v4", label);
    CHECK(pion_udp_set_multicast_ttl_v4(s, 1) == want, "%s ttl_v4", label);
    CHECK(pion_udp_set_multicast_loop_v4(s, 1) == want, "%s loop_v4", label);
}

static void check_all_v6_ops(int64_t s, int32_t want, const char *label) {
    const int64_t group_hi = (int64_t)0xFF02000000000000ULL; // ff02::1
    const int64_t group_lo = 1;
    CHECK(pion_udp_join_multicast_v6(s, group_hi, group_lo, 0) == want, "%s join_v6", label);
    CHECK(pion_udp_leave_multicast_v6(s, group_hi, group_lo, 0) == want, "%s leave_v6", label);
    CHECK(pion_udp_set_multicast_if_v6(s, 0) == want, "%s if_v6", label);
    CHECK(pion_udp_set_multicast_hops_v6(s, 1) == want, "%s hops_v6", label);
    CHECK(pion_udp_set_multicast_loop_v6(s, 1) == want, "%s loop_v6", label);
}

static int64_t bind_multicast_pair(int32_t family, int64_t *out_second, int32_t *out_port) {
    for (int attempt = 0; attempt < 8; attempt++) {
        int64_t tmp = pion_udp_bind_multicast(family, 0);
        if (tmp <= 0) {
            return tmp;
        }
        int32_t port = local_addr(tmp).port;
        pion_udp_close(tmp);
        int64_t s1 = pion_udp_bind_multicast(family, port);
        if (s1 <= 0) {
            if (s1 == PION_UDP_E_OS_BASE - TEST_EADDRINUSE) {
                continue;
            }
            return s1;
        }
        int64_t s2 = pion_udp_bind_multicast(family, port);
        if (s2 <= 0) {
            pion_udp_close(s1);
            if (s2 == PION_UDP_E_OS_BASE - TEST_EADDRINUSE) {
                continue;
            }
            return s2;
        }
        *out_second = s2;
        *out_port = port;
        return s1;
    }
    return PION_UDP_E_OS_BASE - TEST_EADDRINUSE;
}

static void test_multicast_bind_and_validation(void) {
    const int64_t group_v4 = (int64_t)0xEFFF2A63ULL; // 239.255.42.99
    const int64_t group_v6_hi = (int64_t)0xFF02000000000000ULL;
    const int64_t group_v6_lo = 1;

    // 1. Invalid bind parameters.
    CHECK(pion_udp_bind_multicast(0, 0) == PION_UDP_E_INVALID_INPUT, "family 0");
    CHECK(pion_udp_bind_multicast(5, 0) == PION_UDP_E_INVALID_INPUT, "family 5");
    CHECK(pion_udp_bind_multicast(-4, 0) == PION_UDP_E_INVALID_INPUT, "family -4");
    CHECK(pion_udp_bind_multicast(4, -1) == PION_UDP_E_INVALID_INPUT, "port -1");
    CHECK(pion_udp_bind_multicast(4, 65536) == PION_UDP_E_INVALID_INPUT, "port 65536");
    CHECK(pion_udp_bind_multicast(6, 70000) == PION_UDP_E_INVALID_INPUT, "v6 port 70000");

    // 2. IPv4 shared-port dual bind + unicast exclusivity invariant.
    int64_t r2 = 0;
    int32_t mport = 0;
    int64_t r1 = bind_multicast_pair(4, &r2, &mport);
    CHECK(r1 > 0 && r2 > 0, "v4 multicast dual bind failed: %lld / %lld", (long long)r1, (long long)r2);
    addr_t a1 = local_addr(r1);
    addr_t a2 = local_addr(r2);
    CHECK(a1.family == 4 && a1.hi == 0 && a1.lo == 0 && a1.port == mport, "r1 addr");
    CHECK(a2.family == 4 && a2.hi == 0 && a2.lo == 0 && a2.port == mport, "r2 addr");
    printf("note multicast_dual_bind_v4: ok port=%d\n", mport);

    // Unicast bind remains exclusive on its own port and on a multicast-held port.
    int64_t u1 = pion_udp_bind(4, 0, 0, 0, 0, -1);
    CHECK(u1 > 0, "unicast bind failed");
    int64_t recv_buf = pion_udp_recv_buffer_size(u1);
    int64_t send_buf = pion_udp_send_buffer_size(u1);
    printf("note unicast_default_buffers: recv=%lld send=%lld bytes\n", (long long)recv_buf, (long long)send_buf);
    CHECK(recv_buf > 0 && send_buf > 0, "positive default socket buffers");
#if defined(__APPLE__) || defined(_WIN32)
    CHECK(recv_buf >= 1024 * 1024 && send_buf >= 512 * 1024, "unicast default buffer floors");
#endif
    // Multicast retains the system defaults even when unicast requests larger buffers.
#if defined(_WIN32)
    SOCKET raw = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    CHECK(raw != INVALID_SOCKET, "raw UDP socket");
    int opt_len = (int)sizeof(int);
#else
    int raw = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    CHECK(raw >= 0, "raw UDP socket");
    socklen_t opt_len = (socklen_t)sizeof(int);
#endif
    int raw_recv = 0;
    int raw_send = 0;
    CHECK(getsockopt(raw, SOL_SOCKET, SO_RCVBUF, (char *)&raw_recv, &opt_len) == 0, "raw SO_RCVBUF");
    opt_len = sizeof(raw_send);
    CHECK(getsockopt(raw, SOL_SOCKET, SO_SNDBUF, (char *)&raw_send, &opt_len) == 0, "raw SO_SNDBUF");
#if defined(_WIN32)
    closesocket(raw);
#else
    close(raw);
#endif
    CHECK(pion_udp_recv_buffer_size(r1) == raw_recv, "multicast receive buffer changed");
    CHECK(pion_udp_send_buffer_size(r1) == raw_send, "multicast send buffer changed");
    int32_t uport = local_addr(u1).port;
    CHECK(pion_udp_bind(4, 0, 0, uport, 0, -1) == PION_UDP_E_OS_BASE - TEST_EADDRINUSE,
          "unicast duplicate port must return EADDRINUSE");
    CHECK(pion_udp_bind(4, 0, 0, mport, 0, -1) == PION_UDP_E_OS_BASE - TEST_EADDRINUSE,
          "unicast bind on multicast port must return EADDRINUSE");
    pion_udp_close(u1);

    // 3. Cross-family and scalar validation on IPv4 socket.
    check_all_v6_ops(r1, PION_UDP_E_INVALID_INPUT, "v4 socket rejects");

    CHECK(pion_udp_join_multicast_v4(r1, V4_LOCALHOST, 0) == PION_UDP_E_INVALID_INPUT, "127.0.0.1");
    CHECK(pion_udp_join_multicast_v4(r1, (int64_t)0xDFFFFFFFULL, 0) == PION_UDP_E_INVALID_INPUT, "223.255.255.255");
    CHECK(pion_udp_join_multicast_v4(r1, (int64_t)0xF0000001ULL, 0) == PION_UDP_E_INVALID_INPUT, "240.0.0.1");
    CHECK(pion_udp_join_multicast_v4(r1, ((int64_t)1 << 32) | group_v4, 0) == PION_UDP_E_INVALID_INPUT,
          "high bits group_lo");
    CHECK(pion_udp_join_multicast_v4(r1, -1, 0) == PION_UDP_E_INVALID_INPUT, "negative group_lo");
    CHECK(pion_udp_join_multicast_v4(r1, group_v4, ((int64_t)1 << 32) | V4_LOCALHOST) == PION_UDP_E_INVALID_INPUT,
          "high bits iface_lo");
    CHECK(pion_udp_leave_multicast_v4(r1, V4_LOCALHOST, 0) == PION_UDP_E_INVALID_INPUT, "leave non-mcast");
    CHECK(pion_udp_set_multicast_if_v4(r1, ((int64_t)1 << 32) | V4_LOCALHOST) == PION_UDP_E_INVALID_INPUT,
          "if high bits");
    CHECK(pion_udp_set_multicast_if_v4(r1, -1) == PION_UDP_E_INVALID_INPUT, "if negative");

    CHECK(pion_udp_set_multicast_ttl_v4(r1, -1) == PION_UDP_E_INVALID_INPUT, "ttl -1");
    CHECK(pion_udp_set_multicast_ttl_v4(r1, 256) == PION_UDP_E_INVALID_INPUT, "ttl 256");
    CHECK(pion_udp_set_multicast_loop_v4(r1, -1) == PION_UDP_E_INVALID_INPUT, "loop -1");
    CHECK(pion_udp_set_multicast_loop_v4(r1, 2) == PION_UDP_E_INVALID_INPUT, "loop 2");

    CHECK(pion_udp_set_multicast_ttl_v4(r1, 0) == 0, "ttl 0");
    CHECK(pion_udp_set_multicast_ttl_v4(r1, 1) == 0, "ttl 1");
    CHECK(pion_udp_set_multicast_ttl_v4(r1, 255) == 0, "ttl 255");
    CHECK(pion_udp_set_multicast_loop_v4(r1, 0) == 0, "loop 0");
    CHECK(pion_udp_set_multicast_loop_v4(r1, 1) == 0, "loop 1");
    CHECK(pion_udp_set_multicast_if_v4(r1, 0) == 0, "if 0");
    CHECK(pion_udp_set_multicast_if_v4(r1, V4_LOCALHOST) == 0, "if 127.0.0.1");

    // 4. Loopback IPv4 multicast send/recv check (gracefully skipped only if host lacks multicast
    // route/device; EINVAL is never ignored). Set loop=1 on both sockets because Windows applies
    // IP_MULTICAST_LOOP on the receiver while POSIX applies it on the sender.
    CHECK(pion_udp_set_multicast_if_v4(r2, V4_LOCALHOST) == 0, "r2 if");
    CHECK(pion_udp_set_multicast_ttl_v4(r1, 1) == 0, "r1 ttl");
    CHECK(pion_udp_set_multicast_loop_v4(r1, 1) == 0, "r1 loop");
    CHECK(pion_udp_set_multicast_loop_v4(r2, 1) == 0, "r2 loop");
    int32_t j1 = pion_udp_join_multicast_v4(r1, group_v4, V4_LOCALHOST);
    int32_t j2 = j1 == 0 ? pion_udp_join_multicast_v4(r2, group_v4, V4_LOCALHOST) : j1;
    if (is_mcast_env_unavailable(j1) || is_mcast_env_unavailable(j2)) {
        printf("note multicast_loopback_v4: skipped join j1=%d j2=%d\n", j1, j2);
        if (j1 == 0) {
            CHECK(pion_udp_leave_multicast_v4(r1, group_v4, V4_LOCALHOST) == 0, "leave r1");
        }
    } else {
        CHECK(j1 == 0 && j2 == 0, "join v4 failed: j1=%d j2=%d", j1, j2);
        const uint8_t payload[] = "mcast-v4";
        int32_t src = pion_udp_send(r1, 4, 0, group_v4, mport, 0, -1, 0, 0, 0, 0, -1, payload, 8);
        if (is_mcast_env_unavailable(src)) {
            printf("note multicast_loopback_v4: skipped send rc=%d\n", src);
        } else {
            CHECK(src == 0, "multicast send failed: %d", src);
            int got[2] = {0, 0};
            int64_t socks[2] = {r1, r2};
            int64_t deadline = pion_udp_monotonic_ns() + 1500LL * 1000000LL;
            while (!(got[0] && got[1])) {
                int64_t now = pion_udp_monotonic_ns();
                if (now >= deadline) {
                    break;
                }
                int32_t wait_ms = (int32_t)((deadline - now + 999999LL) / 1000000LL);
                if (wait_ms > 100) {
                    wait_ms = 100;
                }
                int progressed = 0;
                for (int i = 0; i < 2; i++) {
                    if (got[i]) {
                        continue;
                    }
                    int32_t ready = pion_udp_poll(socks[i], 1, wait_ms);
                    CHECK(ready >= 0, "mcast poll rc=%d", ready);
                    if (ready > 0) {
                        uint8_t buf[64];
                        uint8_t meta_buf[PION_UDP_META_SIZE];
                        int32_t n = pion_udp_recv(socks[i], buf, (int64_t)sizeof(buf), (int64_t)sizeof(buf), 1, meta_buf);
                        if (n == PION_UDP_E_WOULD_BLOCK) {
                            continue;
                        }
                        CHECK(n == 1, "mcast recv %d returned %d", i, n);
                        meta_t m = read_meta(meta_buf);
                        CHECK(m.len == 8 && memcmp(buf, payload, 8) == 0, "mcast payload mismatch on %d", i);
                        got[i] = 1;
                        progressed = 1;
                    }
                }
                if (!progressed && !(got[0] && got[1])) {
                    sched_yield();
                }
            }
            CHECK(got[0] && got[1], "expected 2/2 multicast loopback delivery, got r1=%d r2=%d", got[0], got[1]);
            printf("note multicast_loopback_v4: delivered=2/2 port=%d\n", mport);
        }
        CHECK(pion_udp_leave_multicast_v4(r1, group_v4, V4_LOCALHOST) == 0, "leave r1");
        CHECK(pion_udp_leave_multicast_v4(r2, group_v4, V4_LOCALHOST) == 0, "leave r2");
    }

    // 5. Closed handle returns BAD_HANDLE for all 10 calls.
    pion_udp_close(r2);
    check_all_v4_ops(r2, PION_UDP_E_BAD_HANDLE, "closed socket");
    check_all_v6_ops(r2, PION_UDP_E_BAD_HANDLE, "closed socket");
    pion_udp_close(r1);

    // 6. IPv6 bind (mandatory IPV6_V6ONLY = 1), dual bind, cross-family and scalar validation.
    int64_t v6_2 = 0;
    int32_t v6_port = 0;
    int64_t v6_1 = bind_multicast_pair(6, &v6_2, &v6_port);
    if (v6_1 <= 0 && is_v6_unavailable((int32_t)v6_1)) {
        printf("note multicast_dual_bind_v6: skipped unavailable rc=%lld\n", (long long)v6_1);
    } else {
        CHECK(v6_1 > 0 && v6_2 > 0, "v6 multicast dual bind failed: %lld / %lld", (long long)v6_1, (long long)v6_2);
        CHECK(pion_udp_only_v6(v6_1) == 1, "v6_1 must enforce IPV6_V6ONLY=1");
        CHECK(pion_udp_only_v6(v6_2) == 1, "v6_2 must enforce IPV6_V6ONLY=1");
        addr_t av6 = local_addr(v6_1);
        CHECK(av6.family == 6 && av6.hi == 0 && av6.lo == 0 && av6.port == v6_port, "v6_1 addr");
        printf("note multicast_dual_bind_v6: ok port=%d only_v6=1\n", v6_port);

        check_all_v4_ops(v6_1, PION_UDP_E_INVALID_INPUT, "v6 socket rejects");
        CHECK(pion_udp_join_multicast_v6(v6_1, 0, 1, 0) == PION_UDP_E_INVALID_INPUT, "::1");
        CHECK(pion_udp_join_multicast_v6(v6_1, (int64_t)0xFE80000000000000ULL, 1, 0) == PION_UDP_E_INVALID_INPUT,
              "fe80::1");
        CHECK(pion_udp_join_multicast_v6(v6_1, 0, 0, 0) == PION_UDP_E_INVALID_INPUT, "::");
        CHECK(pion_udp_leave_multicast_v6(
                  v6_1,
                  (int64_t)((uint64_t)group_v6_hi & ~(0xFFULL << 56)),
                  group_v6_lo,
                  0) == PION_UDP_E_INVALID_INPUT,
              "leave non-mcast v6");
        CHECK(pion_udp_set_multicast_hops_v6(v6_1, -1) == PION_UDP_E_INVALID_INPUT, "hops -1");
        CHECK(pion_udp_set_multicast_hops_v6(v6_1, 256) == PION_UDP_E_INVALID_INPUT, "hops 256");
        CHECK(pion_udp_set_multicast_loop_v6(v6_1, -1) == PION_UDP_E_INVALID_INPUT, "v6 loop -1");
        CHECK(pion_udp_set_multicast_loop_v6(v6_1, 2) == PION_UDP_E_INVALID_INPUT, "v6 loop 2");

        CHECK(pion_udp_set_multicast_hops_v6(v6_1, 0) == 0, "hops 0");
        CHECK(pion_udp_set_multicast_hops_v6(v6_1, 1) == 0, "hops 1");
        CHECK(pion_udp_set_multicast_hops_v6(v6_1, 255) == 0, "hops 255");
        CHECK(pion_udp_set_multicast_loop_v6(v6_1, 0) == 0, "v6 loop 0");
        CHECK(pion_udp_set_multicast_loop_v6(v6_1, 1) == 0, "v6 loop 1");
        int32_t if0_rc = pion_udp_set_multicast_if_v6(v6_1, 0);
        unsigned int join_idx = 0;
#if defined(__APPLE__)
        // Darwin/XNU rejects interface index 0 on IPV6_MULTICAST_IF with EINVAL.
        CHECK(if0_rc == 0 || if0_rc == PION_UDP_E_OS_BASE - EINVAL, "v6 if 0 rc=%d", if0_rc);
        unsigned int lo_idx = if_nametoindex("lo0");
        if (lo_idx != 0) {
            CHECK(pion_udp_set_multicast_if_v6(v6_1, lo_idx) == 0, "v6 if lo0 (%u)", lo_idx);
            join_idx = lo_idx;
        }
        printf("note multicast_if_v6: idx0_rc=%d lo0_idx=%u\n", if0_rc, lo_idx);
#else
        CHECK(if0_rc == 0, "v6 if 0 rc=%d", if0_rc);
#if !defined(_WIN32)
        unsigned int lo_idx = if_nametoindex("lo");
        if (lo_idx != 0) {
            CHECK(pion_udp_set_multicast_if_v6(v6_1, lo_idx) == 0, "v6 if lo (%u)", lo_idx);
            join_idx = lo_idx;
        }
        printf("note multicast_if_v6: idx0_rc=%d lo_idx=%u\n", if0_rc, lo_idx);
#else
        printf("note multicast_if_v6: idx0_rc=%d\n", if0_rc);
#endif
#endif

        // Exercise legal IPv6 join/leave on a link-local test group (ff02::4299).
        const int64_t test_v6_group_lo = 0x4299;
        int32_t j6 = pion_udp_join_multicast_v6(v6_1, group_v6_hi, test_v6_group_lo, join_idx);
        if (is_mcast_env_unavailable(j6)) {
            printf("note multicast_join_v6: skipped rc=%d if_index=%u\n", j6, join_idx);
        } else {
            CHECK(j6 == 0, "join_multicast_v6 failed: rc=%d if_index=%u", j6, join_idx);
            int32_t l6 = pion_udp_leave_multicast_v6(v6_1, group_v6_hi, test_v6_group_lo, join_idx);
            CHECK(l6 == 0, "leave_multicast_v6 failed: rc=%d if_index=%u", l6, join_idx);
            printf("note multicast_join_v6: ok if_index=%u\n", join_idx);
        }

        pion_udp_close(v6_1);
        pion_udp_close(v6_2);
    }
}

typedef struct mcast_race_shared {
    volatile int64_t sock;
    volatile int stop;
    volatile int ready;
    volatile int32_t port;
} mcast_race_shared_t;

typedef struct mcast_race_ctx {
    mcast_race_shared_t *shared;
    int64_t ops; // atomic
    int id;
} mcast_race_ctx_t;

static void *mcast_race_worker(void *raw) {
    mcast_race_ctx_t *ctx = (mcast_race_ctx_t *)raw;
    mcast_race_shared_t *sh = ctx->shared;
    const int64_t group = (int64_t)0xEFFF2A63ULL;
    const uint8_t msg[] = "r";
    __atomic_fetch_add(&sh->ready, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&sh->stop, __ATOMIC_ACQUIRE)) {
        int64_t s = __atomic_load_n(&sh->sock, __ATOMIC_ACQUIRE);
        if (s <= 0) {
            sched_yield();
            continue;
        }
        int32_t port = __atomic_load_n(&sh->port, __ATOMIC_ACQUIRE);
        int32_t rc = 0;
        switch (ctx->id % 5) {
        case 0:
            rc = pion_udp_join_multicast_v4(s, group, V4_LOCALHOST);
            break;
        case 1:
            rc = pion_udp_leave_multicast_v4(s, group, V4_LOCALHOST);
            break;
        case 2:
            rc = pion_udp_set_multicast_ttl_v4(s, 1);
            break;
        case 3:
            rc = pion_udp_set_multicast_loop_v4(s, 0);
            break;
        default:
            rc = pion_udp_send(s, 4, 0, group, port, 0, -1, 0, 0, 0, 0, -1, msg, 1);
            break;
        }
        __atomic_fetch_add(&ctx->ops, 1, __ATOMIC_RELEASE);
        CHECK(rc != PION_UDP_E_OS_BASE - TEST_EBADF && rc != PION_UDP_E_OS_BASE - TEST_ENOTSOCK,
              "unexpected fd-reuse/close race rc=%d (worker=%d)", rc, ctx->id);
        CHECK(rc == 0 || rc == PION_UDP_E_BAD_HANDLE || rc == PION_UDP_E_WOULD_BLOCK || rc <= PION_UDP_E_OS_BASE,
              "unexpected mcast race rc=%d (worker=%d)", rc, ctx->id);
    }
    return NULL;
}

static int mcast_race_all_began(mcast_race_ctx_t *ctxs) {
    for (int i = 0; i < 5; i++) {
        if (__atomic_load_n(&ctxs[i].ops, __ATOMIC_ACQUIRE) == 0) {
            return 0;
        }
    }
    return 1;
}

static void test_multicast_concurrent_close(void) {
    mcast_race_shared_t sh;
    __atomic_store_n(&sh.sock, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&sh.stop, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&sh.ready, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&sh.port, 9999, __ATOMIC_RELEASE);

    pthread_t th[5];
    mcast_race_ctx_t ctxs[5];
    for (int i = 0; i < 5; i++) {
        ctxs[i].shared = &sh;
        ctxs[i].ops = 0;
        ctxs[i].id = i;
        CHECK(pthread_create(&th[i], NULL, mcast_race_worker, &ctxs[i]) == 0, "pthread_create %d", i);
    }
    while (__atomic_load_n(&sh.ready, __ATOMIC_ACQUIRE) < 5) {
        sched_yield();
    }
    for (int iter = 0; iter < 200; iter++) {
        int64_t s = pion_udp_bind_multicast(4, 0);
        CHECK(s > 0, "race bind_multicast failed: %lld", (long long)s);
        // Pin outgoing traffic to loopback with loop disabled before publishing to workers.
        CHECK(pion_udp_set_multicast_if_v4(s, V4_LOCALHOST) == 0, "race set_if failed");
        CHECK(pion_udp_set_multicast_loop_v4(s, 0) == 0, "race set_loop failed");
        __atomic_store_n(&sh.port, local_addr(s).port, __ATOMIC_RELEASE);
        __atomic_store_n(&sh.sock, s, __ATOMIC_RELEASE);
        // The first socket stays until each worker has used it: on a busy machine one may get no turn in all the rounds.
        for (int y = 0; y < 8 || !mcast_race_all_began(ctxs); y++) {
            sched_yield();
        }
        __atomic_store_n(&sh.sock, 0, __ATOMIC_RELEASE);
        CHECK(pion_udp_close(s) == 0, "race close failed");
    }
    __atomic_store_n(&sh.stop, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 5; i++) {
        pthread_join(th[i], NULL);
    }
}

typedef struct fake_foreign_sock {
#if defined(_WIN32)
    SOCKET fd;
#else
    int fd;
#endif
    pthread_mutex_t lock;
    int closing;
    int gone;
    int pins;
    int watch_calls;
    int unwatch_calls;
    int fail_watch_rc;
    pion_udp_wake_fn_t close_wake;
    int64_t close_arg;
} fake_foreign_sock_t;

static fake_foreign_sock_t g_fake_foreign;

static void *fake_foreign_pin(int64_t handle, uintptr_t *out_fd, int *out_closing, int *out_overloaded) {
    *out_overloaded = 0;
    if (handle != 101 || __atomic_load_n(&g_fake_foreign.gone, __ATOMIC_ACQUIRE)) {
        return NULL;
    }
    __atomic_fetch_add(&g_fake_foreign.pins, 1, __ATOMIC_ACQ_REL);
    *out_fd = (uintptr_t)g_fake_foreign.fd;
    *out_closing = __atomic_load_n(&g_fake_foreign.closing, __ATOMIC_ACQUIRE);
    return &g_fake_foreign;
}

static void fake_foreign_unpin(void *pin) {
    if (pin == &g_fake_foreign) {
        __atomic_fetch_sub(&g_fake_foreign.pins, 1, __ATOMIC_ACQ_REL);
    }
}

static int fake_foreign_is_gone(int64_t handle) {
    return handle != 101 || __atomic_load_n(&g_fake_foreign.gone, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&g_fake_foreign.closing, __ATOMIC_ACQUIRE);
}

static int32_t fake_foreign_watch(int64_t handle, pion_udp_wake_fn_t wake, int64_t arg) {
    if (handle != 101) {
        return PION_UDP_E_BAD_HANDLE;
    }
    int32_t fail_rc = __atomic_load_n(&g_fake_foreign.fail_watch_rc, __ATOMIC_ACQUIRE);
    if (fail_rc != 0) {
        return fail_rc;
    }
    pthread_mutex_lock(&g_fake_foreign.lock);
    if (__atomic_load_n(&g_fake_foreign.closing, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&g_fake_foreign.gone, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&g_fake_foreign.lock);
        return PION_UDP_E_BAD_HANDLE;
    }
    g_fake_foreign.close_wake = wake;
    g_fake_foreign.close_arg = arg;
    __atomic_fetch_add(&g_fake_foreign.watch_calls, 1, __ATOMIC_ACQ_REL);
    pthread_mutex_unlock(&g_fake_foreign.lock);
    return 0;
}

static void fake_foreign_unwatch(int64_t handle, pion_udp_wake_fn_t wake, int64_t arg) {
    if (handle != 101) {
        return;
    }
    pthread_mutex_lock(&g_fake_foreign.lock);
    if (g_fake_foreign.close_wake == wake && g_fake_foreign.close_arg == arg) {
        g_fake_foreign.close_wake = NULL;
        g_fake_foreign.close_arg = 0;
        __atomic_fetch_add(&g_fake_foreign.unwatch_calls, 1, __ATOMIC_ACQ_REL);
    }
    pthread_mutex_unlock(&g_fake_foreign.lock);
}

static const pion_udp_foreign_ops_t g_fake_foreign_ops = {
    sizeof(pion_udp_foreign_ops_t),
    fake_foreign_pin,
    fake_foreign_unpin,
    fake_foreign_is_gone,
    fake_foreign_watch,
    fake_foreign_unwatch,
};

static const pion_udp_foreign_ops_t g_bad_size_foreign_ops = {
    sizeof(pion_udp_foreign_ops_t) - 1,
    fake_foreign_pin,
    fake_foreign_unpin,
    fake_foreign_is_gone,
    fake_foreign_watch,
    fake_foreign_unwatch,
};

static void *close_foreign_soon(void *arg) {
    (void)arg;
    sleep_ms(20);
    pthread_mutex_lock(&g_fake_foreign.lock);
    __atomic_store_n(&g_fake_foreign.closing, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fake_foreign.gone, 1, __ATOMIC_RELEASE);
    pion_udp_wake_fn_t wake = g_fake_foreign.close_wake;
    int64_t wake_arg = g_fake_foreign.close_arg;
    g_fake_foreign.close_wake = NULL;
    g_fake_foreign.close_arg = 0;
    pthread_mutex_unlock(&g_fake_foreign.lock);
    if (wake != NULL) {
        wake(wake_arg);
    }
    return NULL;
}

static void test_poller_foreign(void) {
    int64_t p = pion_udp_poller_open();
    CHECK(p > 0, "poller_open");
    // Open a real loopback UDP fd as the foreign descriptor.
    memset(&g_fake_foreign, 0, sizeof(g_fake_foreign));
    CHECK(pthread_mutex_init(&g_fake_foreign.lock, NULL) == 0, "foreign mutex");
#if defined(_WIN32)
    g_fake_foreign.fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    CHECK(g_fake_foreign.fd != INVALID_SOCKET, "foreign socket");
    u_long nb = 1;
    CHECK(ioctlsocket(g_fake_foreign.fd, FIONBIO, &nb) == 0, "foreign nonblock");
#else
    g_fake_foreign.fd = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(g_fake_foreign.fd >= 0, "foreign socket");
    CHECK(fcntl(g_fake_foreign.fd, F_SETFL, O_NONBLOCK) == 0, "foreign nonblock");
#endif
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(g_fake_foreign.fd, (const struct sockaddr *)&sin, (socklen_t)sizeof(sin)) == 0, "foreign bind");
    socklen_t slen = (socklen_t)sizeof(sin);
    CHECK(getsockname(g_fake_foreign.fd, (struct sockaddr *)&sin, &slen) == 0, "foreign getsockname");

    CHECK(pion_udp_poller_add_foreign(p, 101, NULL, 1, PION_UDP_EVENT_READ) == PION_UDP_E_INVALID_INPUT, "null ops");
    CHECK(pion_udp_poller_add_foreign(p, 101, &g_bad_size_foreign_ops, 1, PION_UDP_EVENT_READ) == PION_UDP_E_INVALID_INPUT, "bad struct_size");
    CHECK(pion_udp_poller_add_foreign(p, 999, &g_fake_foreign_ops, 1, PION_UDP_EVENT_READ) == PION_UDP_E_BAD_HANDLE, "bad handle");
    __atomic_store_n(&g_fake_foreign.fail_watch_rc, PION_UDP_E_TABLE_FULL, __ATOMIC_RELEASE);
    CHECK(pion_udp_poller_add_foreign(p, 101, &g_fake_foreign_ops, 9, PION_UDP_EVENT_READ) == PION_UDP_E_TABLE_FULL, "watch_close table full");
    __atomic_store_n(&g_fake_foreign.fail_watch_rc, 0, __ATOMIC_RELEASE);
    CHECK(pion_udp_poller_add_foreign(p, 101, &g_fake_foreign_ops, 9, PION_UDP_EVENT_READ) == 0, "add_foreign");
    CHECK(pion_udp_poller_add_foreign(p, 101, &g_fake_foreign_ops, 9, PION_UDP_EVENT_READ) == PION_UDP_E_INVALID_INPUT, "dup foreign");
    CHECK(__atomic_load_n(&g_fake_foreign.watch_calls, __ATOMIC_ACQUIRE) == 2, "watch_close called");

    // Wake ops posts EVENT_WAKE.
    const pion_udp_wake_ops_t *wops = (const pion_udp_wake_ops_t *)pion_udp_poller_wake_ops();
    CHECK(wops != NULL && wops->wake != NULL, "wake_ops");
    wops->wake(p);
    pion_udp_event_t evs[4];
    int32_t n = pion_udp_poller_wait(p, evs, 4, 5000);
    CHECK(n == 1 && evs[0].token == -1 && evs[0].events == PION_UDP_EVENT_WAKE, "wake_ops event");

    // Modify to WRITE fires immediately.
    CHECK(pion_udp_poller_modify_foreign(p, 101, &g_fake_foreign_ops, PION_UDP_EVENT_READ | PION_UDP_EVENT_WRITE) == 0, "modify write");
    n = pion_udp_poller_wait(p, evs, 4, 5000);
    CHECK(n == 1 && evs[0].token == 9 && (evs[0].events & PION_UDP_EVENT_WRITE) != 0, "foreign writable");
    CHECK(pion_udp_poller_modify_foreign(p, 101, &g_fake_foreign_ops, PION_UDP_EVENT_READ) == 0, "modify read");

    // Send a datagram to foreign fd and verify READ wakes immediately.
    int64_t sender = bind_v4();
    const uint8_t msg[4] = {1, 2, 3, 4};
    CHECK(pion_udp_send(sender, 4, 0, V4_LOCALHOST, ntohs(sin.sin_port), 0, -1, 0, 0, 0, 0, -1, msg, 4) == 0, "send to foreign");
    n = pion_udp_poller_wait(p, evs, 4, 5000);
    CHECK(n == 1 && evs[0].token == 9 && (evs[0].events & PION_UDP_EVENT_READ) != 0, "foreign readable");
    uint8_t drain[16];
    (void)recv(g_fake_foreign.fd, (char *)drain, sizeof(drain), 0);
    CHECK(pion_udp_close(sender) == 0, "close sender");

    // Concurrent close wakes an unlimited wait and emits EVENT_CLOSED.
    pthread_t th;
    CHECK(pthread_create(&th, NULL, close_foreign_soon, NULL) == 0, "spawn closer");
    n = pion_udp_poller_wait(p, evs, 4, -1);
    pthread_join(th, NULL);
    CHECK(n == 1 && evs[0].token == 9 && evs[0].events == PION_UDP_EVENT_CLOSED, "foreign closed event");
    CHECK(__atomic_load_n(&g_fake_foreign.pins, __ATOMIC_ACQUIRE) == 0, "pins drained");

#if defined(_WIN32)
    closesocket(g_fake_foreign.fd);
#else
    close(g_fake_foreign.fd);
#endif
    CHECK(pion_udp_poller_close(p) == 0, "poller_close");
    pthread_mutex_destroy(&g_fake_foreign.lock);
}

// A test that hangs fails by name instead of holding up the suite.
enum { TEST_LIMIT_S = 60 };
static const char *g_running = "";      // atomic
static int64_t g_deadline_ns = 0;       // atomic
static void *watchdog(void *arg) {
    (void)arg;
    for (;;) {
        sleep_ms(200);
        if (pion_udp_monotonic_ns() > __atomic_load_n(&g_deadline_ns, __ATOMIC_ACQUIRE)) {
            fprintf(stderr, "FAIL test exceeded its time limit: %s\n", __atomic_load_n(&g_running, __ATOMIC_ACQUIRE));
            _exit(2);
        }
    }
    return NULL;
}

int main(int argc, char **argv) {
    static const named_test_t tests[] = {
        {"basic", test_basic},
        {"basic_src_ip", test_basic_src_ip},
        {"ecn_v6", test_ecn_v6},
        {"ecn_v4", test_ecn_v4},
        {"ecn_v6_dualstack", test_ecn_v6_dualstack},
        {"ecn_v4_mapped_v6", test_ecn_v4_mapped_v6},
        {"gso", test_gso},
        {"socket_buffers", test_socket_buffers},
        {"recv_survives_icmp_unreachable_from_prior_send", test_recv_survives_icmp_unreachable},
        {"recv_single_truncation", test_truncation},
        {"recv_single_after_shutdown_rd_returns_would_block", test_recv_after_shutdown_slow},
#if defined(__APPLE__) && defined(PION_UDP_TESTING)
        {"apple_sendmsg_x_nonblocking_hook", test_apple_sendmsg_x_nonblocking_hook},
#endif
#if defined(__APPLE__)
        {"apple_fast_datapath", test_apple_fast_datapath},
        {"apple_fast_recv_after_shutdown_rd_returns_would_block", test_recv_after_shutdown_fast},
        {"apple_dual_stack_ephemeral_no_v4_collision", test_apple_dual_stack_ephemeral_no_v4_collision},
        {"apple_dual_stack_bind_boundaries", test_apple_dual_stack_bind_boundaries},
        {"apple_dual_stack_bind_no_fd_leak", test_apple_dual_stack_bind_no_fd_leak},
        {"apple_dual_stack_bind_concurrent", test_apple_dual_stack_bind_concurrent},
#endif
        {"effective_segment_size", test_effective_segment_size},
        {"handles", test_handles},
        {"invalid_input", test_invalid_input},
        {"dscp", test_dscp},
        {"dst_ip_and_ifindex", test_dst_ip_and_ifindex},
        {"send_batch", test_send_batch},
        {"send_segments", test_send_segments},
        {"may_fragment", test_may_fragment},
        {"send_after_shutdown_wr_no_sigpipe", test_send_after_shutdown_wr},
        {"einval_keeps_gso", test_einval_keeps_gso},
        {"zero_length_datagram", test_zero_length_slow},
        {"zero_length_datagram_apple_fast", test_zero_length_fast},
        {"concurrent_close_race", test_concurrent_close_race},
        {"close_wakes_infinite_poll", test_close_wakes_infinite_poll},
        {"poller_events", test_poller_events},
        {"poller_invalid", test_poller_invalid},
        {"poller_limits", test_poller_limits},
        {"poller_wake_before_wait", test_poller_wake_before_wait},
        {"poller_idle_without_slices", test_poller_idle},
        {"poller_wait_us", test_poller_wait_us},
#if defined(__APPLE__)
        {"poller_background", test_poller_background},
#endif
        {"poller_ends_infinite_wait", test_poller_ends_infinite_wait},
        {"poller_wait_us_ends", test_poller_wait_us_ends},
        {"poller_wait_us_longest", test_poller_wait_us_longest},
        {"poller_edits_during_wait", test_poller_edits_during_wait},
        {"poller_small_buffer_is_fair", test_poller_small_buffer_is_fair},
#if defined(PION_UDP_TESTING)
        {"poller_unsent_signal", test_poller_unsent_signal},
        {"poller_failed_signal_changes_nothing", test_poller_failed_signal_changes_nothing},
        {"poller_lost_channel", test_poller_lost_channel},
#endif
#if defined(_WIN32) && defined(PION_UDP_TESTING)
        {"poller_last_port", test_poller_last_port},
#endif
        {"poller_shared_socket", test_poller_shared_socket},
        {"poller_foreign", test_poller_foreign},
        {"poller_stress", test_poller_stress},
        {"try_set_dscp", test_try_set_dscp},
        {"multicast_bind_and_validation", test_multicast_bind_and_validation},
        {"multicast_concurrent_close", test_multicast_concurrent_close},
    };
    size_t n = sizeof(tests) / sizeof(tests[0]);
    const char *prefix = argc > 1 ? argv[1] : "";
    int no_last_port = getenv("PION_SKIP_LAST_PORT") != NULL; // they need the ports of the machine for themselves
    size_t ran = 0;
    pthread_t w;
    __atomic_store_n(&g_deadline_ns, INT64_MAX, __ATOMIC_RELEASE);
    CHECK(pthread_create(&w, NULL, watchdog, NULL) == 0 && pthread_detach(w) == 0, "watchdog");
    for (size_t i = 0; i < n; i++) {
        if (strncmp(tests[i].name, prefix, strlen(prefix)) != 0 || (no_last_port && strstr(tests[i].name, "last_port") != NULL)) {
            continue;
        }
        __atomic_store_n(&g_running, tests[i].name, __ATOMIC_RELEASE);
        __atomic_store_n(&g_deadline_ns, pion_udp_monotonic_ns() + TEST_LIMIT_S * 1000000000LL, __ATOMIC_RELEASE);
        int64_t t0 = pion_udp_monotonic_ns();
        tests[i].fn();
        printf("ok   %s (%lld ms)\n", tests[i].name, (long long)((pion_udp_monotonic_ns() - t0) / 1000000LL));
        fflush(stdout);
        ran++;
    }
    CHECK(ran > 0, "no test is named %s*", prefix);
    printf("pion_udp_test: %zu tests, %d checks passed\n", ran, g_checks);
    return 0;
}
