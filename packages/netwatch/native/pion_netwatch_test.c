// Standalone C11 test for the netwatch bridge: snapshot / default route decoding, the ported
// upstream parser tests (`parse_addrs`, `parse_android_ip_route`, version-mismatched routing
// messages, the Linux netlink change filter and address cache, the BSD route message filter),
// handle safety (forged / stale / closed handles), manual wakeups, and concurrent close racing
// blocked pollers. Run it plain, under ASan+UBSan and under TSan:
//
//   cc -std=c11 -O2 -Wall -Wextra -Werror pion_netwatch.c pion_netwatch_test.c -lpthread

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#include "pion_netwatch.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

static int g_failed = 0;
static int g_checks = 0;

#define CHECK(cond)                                                                \
    do {                                                                           \
        g_checks++;                                                                \
        if (!(cond)) {                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
            g_failed++;                                                            \
        }                                                                          \
    } while (0)

static uint32_t r32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t r64(const uint8_t *p) { return (uint64_t)r32(p) | ((uint64_t)r32(p + 4) << 32); }
static int64_t pad8(int64_t n) { return (n + 7) & ~(int64_t)7; }
static void w16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void w32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static void test_interface_multicast(void) {
#if defined(__linux__)
    CHECK(pion_netwatch_interface_is_multicast(0x1000u | PION_NETWATCH_IFF_UP));
    // Linux IFF_DYNAMIC is 0x8000.
    CHECK(!pion_netwatch_interface_is_multicast(0x8000u));
#elif defined(__APPLE__) || defined(_WIN32)
    CHECK(pion_netwatch_interface_is_multicast(0x8000u | PION_NETWATCH_IFF_UP));
    CHECK(!pion_netwatch_interface_is_multicast(0x1000u));
#endif
    CHECK(!pion_netwatch_interface_is_multicast(PION_NETWATCH_IFF_UP));
}

// --- snapshot ----------------------------------------------------------------------------------

static void test_snapshot(void) {
    // A too-small buffer reports the size it needs.
    int64_t need = pion_netwatch_snapshot(NULL, 0);
    CHECK(need >= PION_NETWATCH_HEADER_SIZE);
    uint8_t tiny[8];
    CHECK(pion_netwatch_snapshot(tiny, sizeof(tiny)) >= PION_NETWATCH_HEADER_SIZE);
    CHECK(pion_netwatch_snapshot(NULL, 16) == PION_NETWATCH_E_INVALID_INPUT);
    CHECK(pion_netwatch_snapshot(tiny, -1) == PION_NETWATCH_E_INVALID_INPUT);

    int64_t cap = need + 4096;
    uint8_t *buf = (uint8_t *)malloc((size_t)cap);
    CHECK(buf != NULL);
    int64_t n = pion_netwatch_snapshot(buf, cap);
    CHECK(n > 0 && n <= cap);
    if (n <= 0 || n > cap) {
        free(buf);
        return;
    }
    CHECK(r32(buf) == 1);
    uint32_t nifs = r32(buf + 4);
    CHECK(nifs > 0);
    const uint8_t *rt = buf + 8;
    uint32_t def_present = r32(rt);
    uint32_t def_index = r32(rt + 4);
    int32_t dlen = (int32_t)r32(rt + 32);
    CHECK(def_present <= 1);
    CHECK(dlen >= 0 && dlen < 256);
    int64_t off = PION_NETWATCH_HEADER_SIZE + pad8(dlen);
    int found_loopback = 0;
    int found_default = 0;
    uint32_t prev_index = 0;
    for (uint32_t i = 0; i < nifs; i++) {
        CHECK(off + PION_NETWATCH_IFACE_SIZE <= n);
        if (off + PION_NETWATCH_IFACE_SIZE > n) {
            break;
        }
        const uint8_t *p = buf + off;
        uint32_t index = r32(p);
        uint32_t flags = r32(p + 4);
        int32_t nlen = (int32_t)r32(p + 8);
        int32_t na = (int32_t)r32(p + 12);
        CHECK(index >= prev_index);   // sorted by index
        prev_index = index;
        CHECK(nlen > 0 && nlen < 64);
        CHECK(na >= 0);
        off += PION_NETWATCH_IFACE_SIZE + pad8(nlen);
        if (def_present && index == def_index) {
            found_default = 1;
            CHECK(dlen == nlen && memcmp(buf + PION_NETWATCH_HEADER_SIZE, p + PION_NETWATCH_IFACE_SIZE, (size_t)nlen) == 0);
        }
        int prev_family = 0;
        for (int32_t k = 0; k < na; k++) {
            const uint8_t *q = buf + off;
            int32_t fam = (int32_t)r32(q);
            int32_t prefix = (int32_t)r32(q + 4);
            CHECK(fam == 4 || fam == 6);
            CHECK(fam >= prev_family); // IPv4 first
            prev_family = fam;
            CHECK(prefix >= 0 && prefix <= (fam == 4 ? 32 : 128));
            if (fam == 4) {
                CHECK(r64(q + 8) == 0);
                CHECK(r32(q + 28) == 0);  // no IPv6 flags on IPv4
                uint64_t lo = r64(q + 16);
                if ((lo >> 24) == 127 && (flags & PION_NETWATCH_IFF_LOOPBACK)) {
                    found_loopback = 1;
                }
            } else if (r64(q + 8) == 0 && r64(q + 16) == 1 && (flags & PION_NETWATCH_IFF_LOOPBACK)) {
                found_loopback = 1;
            }
            off += PION_NETWATCH_ADDR_SIZE;
        }
    }
    CHECK(off == n);
    CHECK(found_loopback);
    CHECK(!def_present || found_default);
    free(buf);
}

static void test_default_route(void) {
    uint8_t out[PION_NETWATCH_ROUTE_SIZE + 256];
    CHECK(pion_netwatch_default_route(NULL, 0) == PION_NETWATCH_E_INVALID_INPUT);
    CHECK(pion_netwatch_default_route(out, 8) == PION_NETWATCH_E_INVALID_INPUT);
    int32_t rc = pion_netwatch_default_route(out, sizeof(out));
    CHECK(rc == 0 || rc == 1);
    if (rc == 1) {
        CHECK(r32(out) == 1);
        CHECK(r32(out + 4) != 0);
        int32_t nlen = (int32_t)r32(out + 32);
        CHECK(nlen > 0 && nlen <= 256);
        int32_t fam = (int32_t)r32(out + 8);
        CHECK(fam == 0 || fam == 4 || fam == 6);
    } else {
        printf("  (no default route on this host)\n");
    }
}

// --- parsers -----------------------------------------------------------------------------------

static void test_parse_ip_route(void) {
    // `test_parse_android_ip_route`
    const char *s = "default via 10.0.2.2. dev radio0 table 1016 proto static mtu 1500";
    int64_t off = -1;
    int64_t len = -1;
    CHECK(pion_netwatch_parse_ip_route((const uint8_t *)s, (int64_t)strlen(s), &off, &len) == 1);
    CHECK(len == 6 && memcmp(s + off, "radio0", 6) == 0);
    const char *multi = "10.0.0.0/8 dev wlan0 scope link\ndefault via 1.1.1.1 dev rmnet0\n";
    CHECK(pion_netwatch_parse_ip_route((const uint8_t *)multi, (int64_t)strlen(multi), &off, &len) == 1);
    CHECK(len == 6 && memcmp(multi + off, "rmnet0", 6) == 0);
    const char *none = "10.0.0.0/8 dev wlan0\n default via 1.1.1.1 dev x\n";
    CHECK(pion_netwatch_parse_ip_route((const uint8_t *)none, (int64_t)strlen(none), &off, &len) == 0);
    const char *nodev = "default via 1.1.1.1 dev";
    CHECK(pion_netwatch_parse_ip_route((const uint8_t *)nodev, (int64_t)strlen(nodev), &off, &len) == 0);
    CHECK(pion_netwatch_parse_ip_route(NULL, 0, &off, &len) == 0);
    CHECK(pion_netwatch_parse_ip_route(NULL, 4, &off, &len) == PION_NETWATCH_E_INVALID_INPUT);
}

// `test_parse_addrs` (little-endian vectors from upstream).
static const uint8_t ADDRS_1[] = {
    0x38, 0x12, 0x0, 0x0, 0xff, 0xff, 0xff, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0,
    0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0,
    0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x38, 0x12, 0x2, 0x0,
    0x6, 0x3, 0x6, 0x0, 0x65, 0x6d, 0x31, 0x0, 0xc, 0x29, 0x66, 0x2c, 0xdc, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0,
    0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0,
    0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x10, 0x2, 0x0, 0x0, 0xac, 0x10, 0xdc, 0xb4,
    0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x10, 0x2, 0x0, 0x0, 0xac, 0x10, 0xdc, 0xff, 0x0, 0x0, 0x0, 0x0,
    0x0, 0x0, 0x0, 0x0,
};
static const uint8_t ADDRS_2[] = {
    0x7, 0x0, 0x0, 0x0, 0xff, 0xff, 0xff, 0x0, 0x18, 0x12, 0xa, 0x0, 0x87, 0x8, 0x0, 0x0, 0x76, 0x6c, 0x61, 0x6e,
    0x35, 0x36, 0x38, 0x32, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x10, 0x2, 0x0, 0x0, 0xa9, 0xfe, 0x0, 0x1,
    0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0,
};

static void test_parse_addrs(void) {
    uint8_t out[8 * PION_NETWATCH_RTADDR_SIZE];
    int32_t n;
    for (int variant = 0; variant < 2; variant++) {
        int32_t align = variant == 0 ? 4 : 8;
        int32_t darwin = variant == 0;
        // RTA_DST | RTA_GATEWAY | RTA_NETMASK | RTA_BRD
        n = pion_netwatch_route_parse_addrs(0x1 | 0x2 | 0x4 | 0x80, align, darwin, ADDRS_1, sizeof(ADDRS_1), out, 8);
        CHECK(n == 4);
        if (n == 4) {
            const uint8_t *a = out;
            CHECK(r32(a) == 1 && r32(a + 4) == 0 && r32(a + 28) == 0 && r32(a + 48) == 0);
            a += PION_NETWATCH_RTADDR_SIZE;
            static const uint8_t mac[6] = {0x00, 0x0c, 0x29, 0x66, 0x2c, 0xdc};
            CHECK(r32(a) == 1 && r32(a + 4) == 2 && r32(a + 28) == 3 && memcmp(a + 32, "em1", 3) == 0);
            CHECK(r32(a + 48) == 6 && memcmp(a + 52, mac, 6) == 0);
            a += PION_NETWATCH_RTADDR_SIZE;
            static const uint8_t ip1[4] = {172, 16, 220, 180};
            CHECK(r32(a) == 2 && memcmp(a + 8, ip1, 4) == 0);
            a += PION_NETWATCH_RTADDR_SIZE;
            static const uint8_t ip2[4] = {172, 16, 220, 255};
            CHECK(r32(a) == 2 && memcmp(a + 8, ip2, 4) == 0);
        }
        // RTA_NETMASK | RTA_IFP | RTA_IFA
        n = pion_netwatch_route_parse_addrs(0x4 | 0x10 | 0x20, align, darwin, ADDRS_2, sizeof(ADDRS_2), out, 8);
        CHECK(n == 3);
        if (n == 3) {
            const uint8_t *a = out;
            static const uint8_t mask[4] = {255, 255, 255, 0};
            CHECK(r32(a) == 2 && memcmp(a + 8, mask, 4) == 0);
            a += PION_NETWATCH_RTADDR_SIZE;
            CHECK(r32(a) == 1 && r32(a + 4) == 10 && r32(a + 28) == 8 && memcmp(a + 32, "vlan5682", 8) == 0);
            CHECK(r32(a + 48) == 0);
            a += PION_NETWATCH_RTADDR_SIZE;
            static const uint8_t ip[4] = {169, 254, 0, 1};
            CHECK(r32(a) == 2 && memcmp(a + 8, ip, 4) == 0);
        }
    }
    // A trailing short kernel-form IPv4 mask (Darwin keeps its unrounded length): /24.
    static const uint8_t tail_mask[8] = {7, 0, 0, 0, 255, 255, 255, 0};
    for (int variant = 0; variant < 2; variant++) {
        n = pion_netwatch_route_parse_addrs(0x4, variant == 0 ? 4 : 8, variant == 0, tail_mask, 8, out, 8);
        CHECK(n == 1);
        static const uint8_t m24[4] = {255, 255, 255, 0};
        CHECK(n == 1 && r32(out) == 2 && memcmp(out + 8, m24, 4) == 0);
    }
    // Truncated input is rejected rather than over-read.
    CHECK(pion_netwatch_route_parse_addrs(0x1 | 0x2, 4, 1, ADDRS_1, 60, out, 8) == PION_NETWATCH_E_PROTOCOL);
    uint8_t short_link[8] = {0x14, 0x12, 0x01, 0x00, 0x06, 0x10, 0x00, 0x00}; // name longer than buffer
    CHECK(pion_netwatch_route_parse_addrs(0x10, 4, 1, short_link, sizeof(short_link), out, 8) == PION_NETWATCH_E_PROTOCOL);
    // Not enough output records.
    CHECK(pion_netwatch_route_parse_addrs(0x4 | 0x10 | 0x20, 4, 1, ADDRS_2, sizeof(ADDRS_2), out, 2) ==
          PION_NETWATCH_E_INVALID_INPUT);
    CHECK(pion_netwatch_route_parse_addrs(0x1, 3, 1, ADDRS_1, sizeof(ADDRS_1), out, 8) == PION_NETWATCH_E_INVALID_INPUT);
    // IPv6 with a KAME embedded scope id: fe80:4::1 -> fe80::1 zone 4.
    uint8_t six[28];
    memset(six, 0, sizeof(six));
    six[0] = 28;
    // The sockaddr's own AF_INET6 (Darwin 30, FreeBSD 28, NetBSD/OpenBSD 24; Darwin's elsewhere).
#if defined(__FreeBSD__) || defined(__DragonFly__)
    six[1] = 28;
#elif defined(__NetBSD__) || defined(__OpenBSD__)
    six[1] = 24;
#else
    six[1] = 30;
#endif
    six[8] = 0xfe;
    six[9] = 0x80;
    six[11] = 4;
    six[23] = 1;
    n = pion_netwatch_route_parse_addrs(0x1, 4, 1, six, sizeof(six), out, 8);
    CHECK(n == 1);
    if (n == 1) {
        CHECK(r32(out) == 3 && r32(out + 24) == 4 && out[8] == 0xfe && out[9] == 0x80 && out[11] == 0 && out[23] == 1);
    }
}

static void test_interesting_interface(void) {
    int bsd = pion_netwatch_platform() == 2 || pion_netwatch_platform() == 3;
    CHECK(pion_netwatch_is_interesting_interface((const uint8_t *)"en0", 3) == 1);
    CHECK(pion_netwatch_is_interesting_interface((const uint8_t *)"awdl0", 5) == !bsd);
    CHECK(pion_netwatch_is_interesting_interface((const uint8_t *)"llw12", 5) == !bsd);
    CHECK(pion_netwatch_is_interesting_interface((const uint8_t *)"ipsec3", 6) == !bsd);
    CHECK(pion_netwatch_is_interesting_interface((const uint8_t *)"awdlx0", 6) == 1);
    CHECK(pion_netwatch_is_interesting_interface(NULL, 1) == PION_NETWATCH_E_INVALID_INPUT);
}

// --- netlink classifier -------------------------------------------------------------------------

// Appends one netlink message; returns the new length.
static size_t nl_msg(uint8_t *buf, size_t off, uint16_t type, const uint8_t *body, size_t blen) {
    size_t len = 16 + blen;
    memset(buf + off, 0, (len + 3) & ~(size_t)3);
    w32(buf + off, (uint32_t)len);
    w16(buf + off + 4, type);
    memcpy(buf + off + 16, body, blen);
    return off + ((len + 3) & ~(size_t)3);
}

static size_t rta(uint8_t *b, size_t off, uint16_t type, const void *data, size_t n) {
    w16(b + off, (uint16_t)(4 + n));
    w16(b + off + 2, type);
    memcpy(b + off + 4, data, n);
    size_t step = (4 + n + 3) & ~(size_t)3;
    memset(b + off + 4 + n, 0, step - 4 - n);
    return off + step;
}

static size_t addr_body(uint8_t *b, uint8_t family, uint32_t index, const uint8_t *ip, size_t iplen) {
    memset(b, 0, 8);
    b[0] = family;
    b[1] = iplen == 4 ? 24 : 64;
    w32(b + 4, index);
    return ip != NULL ? rta(b, 8, 1 /* IFA_ADDRESS */, ip, iplen) : 8;
}

static size_t route_body(uint8_t *b, uint8_t family, uint32_t table, const uint8_t *dst, size_t dlen) {
    memset(b, 0, 12);
    b[0] = family;
    b[1] = (uint8_t)(dst != NULL ? dlen * 8 : 0);
    size_t off = rta(b, 12, 15 /* RTA_TABLE */, &table, 4);
    if (dst != NULL) {
        off = rta(b, off, 1 /* RTA_DST */, dst, dlen);
    }
    return off;
}

static void test_netlink_classifier(void) {
    int64_t mon = pion_netwatch_monitor_open();
    CHECK(mon > 0);
    if (mon <= 0) {
        return;
    }
    uint8_t buf[512];
    uint8_t body[128];
    static const uint8_t v4[4] = {192, 168, 1, 10};
    static const uint8_t v6[16] = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    size_t bl;
    size_t n;

    // NEWADDR: first sighting is a change, a repeat is not (address cache).
    bl = addr_body(body, 2, 3, v4, 4);
    n = nl_msg(buf, 0, 20, body, bl);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, (int64_t)n) == 1);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, (int64_t)n) == 0);
    // Same address on another interface is new.
    bl = addr_body(body, 2, 4, v4, 4);
    n = nl_msg(buf, 0, 20, body, bl);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, (int64_t)n) == 1);
    // IPv6 NEWADDR.
    bl = addr_body(body, 10, 3, v6, 16);
    n = nl_msg(buf, 0, 20, body, bl);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, (int64_t)n) == 1);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, (int64_t)n) == 0);
    // NEWADDR without IFA_ADDRESS: nothing to cache, not a change.
    bl = addr_body(body, 2, 3, NULL, 0);
    n = nl_msg(buf, 0, 20, body, bl);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, (int64_t)n) == 0);
    // DELADDR is always a change and forgets the address.
    bl = addr_body(body, 2, 3, v4, 4);
    n = nl_msg(buf, 0, 21, body, bl);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, (int64_t)n) == 1);
    n = nl_msg(buf, 0, 20, body, bl);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, (int64_t)n) == 1);

    // Routes: link-local / multicast destinations in the main and local tables are ignored.
    static const uint8_t ll6[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    static const uint8_t mc6[16] = {0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    static const uint8_t ll4[4] = {169, 254, 0, 0};
    static const uint8_t mc4[4] = {224, 0, 0, 251};
    static const uint8_t net4[4] = {10, 0, 0, 0};
    bl = route_body(body, 10, 254, ll6, 16);
    n = nl_msg(buf, 0, 24, body, bl);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, (int64_t)n) == 0);
    bl = route_body(body, 10, 255, mc6, 16);
    n = nl_msg(buf, 0, 25, body, bl);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, (int64_t)n) == 0);
    bl = route_body(body, 2, 254, ll4, 4);
    n = nl_msg(buf, 0, 24, body, bl);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, (int64_t)n) == 0);
    bl = route_body(body, 2, 255, mc4, 4);
    n = nl_msg(buf, 0, 24, body, bl);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, (int64_t)n) == 0);
    // ... but not in other tables, and every other destination is a change.
    bl = route_body(body, 10, 100, ll6, 16);
    n = nl_msg(buf, 0, 24, body, bl);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, (int64_t)n) == 1);
    bl = route_body(body, 2, 254, net4, 4);
    n = nl_msg(buf, 0, 24, body, bl);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, (int64_t)n) == 1);
    bl = route_body(body, 2, 254, NULL, 0); // default route
    n = nl_msg(buf, 0, 25, body, bl);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, (int64_t)n) == 1);
    // Rules are changes; links, errors and DONE are not.
    memset(body, 0, 12);
    n = nl_msg(buf, 0, 32, body, 12);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, (int64_t)n) == 1);
    n = nl_msg(buf, 0, 33, body, 12);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, (int64_t)n) == 1);
    memset(body, 0, 16);
    n = nl_msg(buf, 0, 16, body, 16);
    n = nl_msg(buf, n, 17, body, 16);
    n = nl_msg(buf, n, 2, body, 16);
    n = nl_msg(buf, n, 3, body, 4);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, (int64_t)n) == 0);
    // A batch is interesting when any message is.
    bl = route_body(body, 2, 254, net4, 4);
    n = nl_msg(buf, n, 24, body, bl);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, (int64_t)n) == 1);
    // Malformed: a length running past the buffer.
    memset(buf, 0, 32);
    w32(buf, 200);
    w16(buf + 4, 24);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, 32) == PION_NETWATCH_E_PROTOCOL);
    w32(buf, 8);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, 32) == PION_NETWATCH_E_PROTOCOL);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, 0) == 0);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, NULL, 4) == PION_NETWATCH_E_INVALID_INPUT);
    // A cache overflow forgets everything instead of growing without bound.
    for (uint32_t i = 0; i < 600; i++) {
        uint8_t ip[4] = {10, (uint8_t)(i >> 8), (uint8_t)i, 1};
        bl = addr_body(body, 2, 9, ip, 4);
        n = nl_msg(buf, 0, 20, body, bl);
        CHECK(pion_netwatch_monitor_feed_netlink(mon, buf, (int64_t)n) == 1);
    }
    CHECK(pion_netwatch_monitor_close(mon) == 0);
}

// --- BSD routing-message classifier (native layouts) --------------------------------------------

#if defined(__APPLE__)
// `test_parse_rib_skips_version_mismatch` and `is_interesting_message` over Darwin messages.
static size_t darwin_msg(uint8_t *b, uint8_t type, int32_t addrs, size_t hdr, const uint8_t *sa, size_t salen) {
    size_t len = hdr + salen;
    memset(b, 0, len);
    w16(b, (uint16_t)len);
    b[2] = 5; // RTM_VERSION
    b[3] = type;
    if (hdr == 0x5c) {
        w32(b + 12, (uint32_t)addrs);
    } else {
        w32(b + 4, (uint32_t)addrs);
    }
    memcpy(b + hdr, sa, salen);
    return len;
}

static void test_route_classifier(void) {
    int64_t mon = pion_netwatch_monitor_open();
    CHECK(mon > 0);
    if (mon <= 0) {
        return;
    }
    uint8_t m[256];
    // A message with the wrong version is skipped: no change, no error.
    memset(m, 0, 8);
    w16(m, 8);
    m[2] = 0xff;
    CHECK(pion_netwatch_monitor_feed(mon, m, 8) == 0);
    uint8_t many[64];
    for (int i = 0; i < 8; i++) {
        memcpy(many + i * 8, m, 8);
    }
    CHECK(pion_netwatch_monitor_feed(mon, many, sizeof(many)) == 0);

    uint8_t sin[16];
    memset(sin, 0, sizeof(sin));
    sin[0] = 16;
    sin[1] = 2;
    sin[4] = 10;
    // RTM_ADD to 10.0.0.0: change.
    size_t n = darwin_msg(m, 0x1, 0x1, 0x5c, sin, 16);
    CHECK(pion_netwatch_monitor_feed(mon, m, (int64_t)n) == 1);
    // RTM_MISS: not a change.
    n = darwin_msg(m, 0x7, 0x1, 0x5c, sin, 16);
    CHECK(pion_netwatch_monitor_feed(mon, m, (int64_t)n) == 0);
    // Route to a link-local destination: not a change.
    sin[4] = 169;
    sin[5] = 254;
    n = darwin_msg(m, 0x1, 0x1, 0x5c, sin, 16);
    CHECK(pion_netwatch_monitor_feed(mon, m, (int64_t)n) == 0);
    // RTM_NEWADDR on awdl0 (RTA_IFP only): ignored; on en0: change.
    uint8_t dl[20];
    memset(dl, 0, sizeof(dl));
    dl[0] = 20;
    dl[1] = 18;
    dl[2] = 7;
    dl[5] = 5;
    memcpy(dl + 8, "awdl0", 5);
    n = darwin_msg(m, 0xc, 0x10, 0x14, dl, 20);
    CHECK(pion_netwatch_monitor_feed(mon, m, (int64_t)n) == 0);
    dl[5] = 3;
    memcpy(dl + 8, "en0\0\0", 5);
    n = darwin_msg(m, 0xc, 0x10, 0x14, dl, 20);
    CHECK(pion_netwatch_monitor_feed(mon, m, (int64_t)n) == 1);
    // RTM_NEWMADDR: change. RTM_IFINFO: not.
    n = darwin_msg(m, 0xf, 0, 0x10, dl, 0);
    CHECK(pion_netwatch_monitor_feed(mon, m, (int64_t)n) == 1);
    n = darwin_msg(m, 0xe, 0x10, 0x70, dl, 20);
    CHECK(pion_netwatch_monitor_feed(mon, m, (int64_t)n) == 0);
    // Truncated message: the buffer is unusable.
    n = darwin_msg(m, 0x1, 0x1, 0x5c, sin, 16);
    w16(m, (uint16_t)(n + 40));
    CHECK(pion_netwatch_monitor_feed(mon, m, (int64_t)n) == PION_NETWATCH_E_PROTOCOL);
    CHECK(pion_netwatch_monitor_close(mon) == 0);
}

// Darwin RTM_GET2 routing table entry: DST | GATEWAY | NETMASK sockaddrs after the 0x5c header.
static size_t darwin_route(uint8_t *b, uint32_t flags, uint16_t index, const uint8_t *sas, size_t salen) {
    size_t len = 0x5c + salen;
    memset(b, 0, len);
    w16(b, (uint16_t)len);
    b[2] = 5;
    b[3] = 0x14; // RTM_GET2
    w16(b + 4, index);
    w32(b + 8, flags);
    w32(b + 12, 0x7);
    memcpy(b + 0x5c, sas, salen);
    return len;
}

static void test_route_find_default(void) {
    uint8_t rib[1024];
    uint8_t out[PION_NETWATCH_ROUTE_SIZE + 256];
    size_t n = 0;
    // 1. IPv4 default with RTF_IFSCOPE: skipped (Darwin).
    uint8_t v4[16 + 16 + 8];
    memset(v4, 0, sizeof(v4));
    v4[0] = 16;
    v4[1] = 2;
    v4[16] = 16;
    v4[17] = 2;
    v4[20] = 10;
    v4[21] = 0;
    v4[22] = 0;
    v4[23] = 1;
    v4[32] = 0; // mask: zero-length kernel form
    n += darwin_route(rib + n, 0x2 | 0x1000000, 29, v4, 36);
    // 2. IPv6 default whose /0 mask is the zero-length (IPv4-shaped) kernel form; gateway fe80::1
    //    with KAME embedded scope 4.
    uint8_t v6[28 + 28 + 4];
    memset(v6, 0, sizeof(v6));
    v6[0] = 28;
    v6[1] = 30;
    v6[28] = 28;
    v6[29] = 30;
    v6[36] = 0xfe;
    v6[37] = 0x80;
    v6[39] = 4;
    v6[51] = 1;
    n += darwin_route(rib + n, 0x2, 4, v6, sizeof(v6));
    CHECK(pion_netwatch_route_find_default(rib, (int64_t)n, out, sizeof(out)) == 1);
    CHECK(r32(out + 4) == 4 && r32(out + 8) == 6 && r32(out + 12) == 4);
    CHECK(r64(out + 16) == 0xfe80000000000000ULL && r64(out + 24) == 1);
    // Only the scoped route: no default.
    size_t first = darwin_route(rib, 0x2 | 0x1000000, 29, v4, 36);
    CHECK(pion_netwatch_route_find_default(rib, (int64_t)first, out, sizeof(out)) == 0);
    // Unscoped IPv4 default via 10.0.0.1.
    first = darwin_route(rib, 0x2, 7, v4, 36);
    CHECK(pion_netwatch_route_find_default(rib, (int64_t)first, out, sizeof(out)) == 1);
    CHECK(r32(out + 4) == 7 && r32(out + 8) == 4 && r64(out + 24) == 0x0a000001ULL);
    // A malformed message (length < 4) invalidates the table.
    w16(rib + first, 2);
    CHECK(pion_netwatch_route_find_default(rib, (int64_t)first + 8, out, sizeof(out)) == 0);
    CHECK(pion_netwatch_route_find_default(NULL, 4, out, sizeof(out)) == PION_NETWATCH_E_INVALID_INPUT);
}
#endif

// --- monitor handles ---------------------------------------------------------------------------

#if defined(PION_NETWATCH_TESTING) && defined(__linux__)
int64_t pion_netwatch_test_monitor_open_wake_only(void);

static void test_monitor_wake_only(void) {
    int64_t mon = pion_netwatch_test_monitor_open_wake_only();
    CHECK(mon > 0);
    if (mon <= 0) {
        return;
    }
    CHECK(pion_netwatch_monitor_poll(mon, 0) == 0);
    CHECK(pion_netwatch_monitor_wake(mon) == 0);
    CHECK(pion_netwatch_monitor_poll(mon, 0) == 1);
    CHECK(pion_netwatch_monitor_poll(mon, 0) == 0);
    CHECK(pion_netwatch_monitor_close(mon) == 0);
    CHECK(pion_netwatch_monitor_poll(mon, 0) == PION_NETWATCH_E_BAD_HANDLE);
}
#endif

static void test_monitor_basics(void) {
    int64_t mon = pion_netwatch_monitor_open();
    CHECK(mon > 0);
    if (mon <= 0) {
        return;
    }
    int32_t rc = pion_netwatch_monitor_poll(mon, 0);
    CHECK(rc == 0 || rc == 1);
    int64_t t0 = pion_netwatch_monotonic_ns();
    rc = pion_netwatch_monitor_poll(mon, 30);
    int64_t dt = pion_netwatch_monotonic_ns() - t0;
    CHECK(rc == 0 || rc == 1);
    CHECK(rc == 1 || dt >= 25 * 1000000LL);
    CHECK(pion_netwatch_monitor_poll(mon, -2) == PION_NETWATCH_E_INVALID_INPUT);
    // A manual wake is reported once.
    CHECK(pion_netwatch_monitor_wake(mon) == 0);
    CHECK(pion_netwatch_monitor_poll(mon, 1000) == 1);
    CHECK(pion_netwatch_monitor_poll(mon, 0) == 0); // one wake, one report
    CHECK(pion_netwatch_monitor_wake(mon) == 0);
    CHECK(pion_netwatch_monitor_wake(mon) == 0);
    CHECK(pion_netwatch_monitor_poll(mon, -1) == 1);
    // Forged handles.
    CHECK(pion_netwatch_monitor_poll(0, 0) == PION_NETWATCH_E_BAD_HANDLE);
    CHECK(pion_netwatch_monitor_poll(-1, 0) == PION_NETWATCH_E_BAD_HANDLE);
    CHECK(pion_netwatch_monitor_poll(mon + (1LL << 16), 0) == PION_NETWATCH_E_BAD_HANDLE);
    CHECK(pion_netwatch_monitor_poll((mon & ~0xFFFFLL) | 0xFFFF, 0) == PION_NETWATCH_E_BAD_HANDLE);
    CHECK(pion_netwatch_monitor_poll(INT64_MAX, 0) == PION_NETWATCH_E_BAD_HANDLE);
    CHECK(pion_netwatch_monitor_close(12345) == PION_NETWATCH_E_BAD_HANDLE);
    CHECK(pion_netwatch_monitor_wake(1LL << 16) == PION_NETWATCH_E_BAD_HANDLE);
    // Closed handles stay dead.
    CHECK(pion_netwatch_monitor_close(mon) == 0);
    CHECK(pion_netwatch_monitor_close(mon) == PION_NETWATCH_E_BAD_HANDLE);
    CHECK(pion_netwatch_monitor_poll(mon, 0) == PION_NETWATCH_E_BAD_HANDLE);
    CHECK(pion_netwatch_monitor_wake(mon) == PION_NETWATCH_E_BAD_HANDLE);
    uint8_t b[4] = {0};
    CHECK(pion_netwatch_monitor_feed(mon, b, 4) == PION_NETWATCH_E_BAD_HANDLE);
    CHECK(pion_netwatch_monitor_feed_netlink(mon, b, 4) == PION_NETWATCH_E_BAD_HANDLE);
    // Slot reuse hands out a new generation; the old handle never aliases it.
    int64_t again = pion_netwatch_monitor_open();
    CHECK(again > 0 && again != mon);
    CHECK(pion_netwatch_monitor_poll(mon, 0) == PION_NETWATCH_E_BAD_HANDLE);
    CHECK(pion_netwatch_monitor_close(mon) == PION_NETWATCH_E_BAD_HANDLE);
    CHECK(pion_netwatch_monitor_close(again) == 0);
    // Many monitors at once, each independent.
    int64_t hs[32];
    for (int i = 0; i < 32; i++) {
        hs[i] = pion_netwatch_monitor_open();
        CHECK(hs[i] > 0);
    }
    CHECK(pion_netwatch_monitor_wake(hs[7]) == 0);
    CHECK(pion_netwatch_monitor_poll(hs[7], 0) == 1);
    for (int i = 0; i < 32; i++) {
        CHECK(pion_netwatch_monitor_close(hs[i]) == 0);
    }
    for (int i = 0; i < 200; i++) {
        int64_t h = pion_netwatch_monitor_open();
        CHECK(h > 0);
        CHECK(pion_netwatch_monitor_close(h) == 0);
    }
}

typedef struct poll_arg {
    int64_t mon;
    int32_t rc;
    volatile int *started;
    pthread_mutex_t *mu;
} poll_arg;

static void *poll_forever(void *p) {
    poll_arg *a = (poll_arg *)p;
    pthread_mutex_lock(a->mu);
    (*a->started)++;
    pthread_mutex_unlock(a->mu);
    int32_t rc;
    // Manual wakes from the stress thread may return 1; keep waiting until the close.
    do {
        rc = pion_netwatch_monitor_poll(a->mon, -1);
    } while (rc == 1);
    a->rc = rc;
    return NULL;
}

typedef struct wake_arg {
    int64_t mon;
    int rounds;
} wake_arg;

static void *wake_loop(void *p) {
    wake_arg *a = (wake_arg *)p;
    for (int i = 0; i < a->rounds; i++) {
        int32_t rc = pion_netwatch_monitor_wake(a->mon);
        if (rc != 0) {
            break;
        }
    }
    return NULL;
}

// Concurrent close wakes every poller blocked forever with BAD_HANDLE (no hang, no UAF).
static void test_concurrent_close(void) {
    enum { POLLERS = 4, ROUNDS = 60 };
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    int64_t worst = 0;
    int bad = 0;
    for (int r = 0; r < ROUNDS; r++) {
        int64_t mon = pion_netwatch_monitor_open();
        CHECK(mon > 0);
        if (mon <= 0) {
            return;
        }
        volatile int started = 0;
        pthread_t th[POLLERS];
        poll_arg args[POLLERS];
        for (int i = 0; i < POLLERS; i++) {
            args[i].mon = mon;
            args[i].rc = 99;
            args[i].started = &started;
            args[i].mu = &mu;
            pthread_create(&th[i], NULL, poll_forever, &args[i]);
        }
        pthread_t waker;
        wake_arg wa = {mon, 50};
        int with_waker = (r % 2) == 1;
        if (with_waker) {
            pthread_create(&waker, NULL, wake_loop, &wa);
        }
        for (;;) {
            pthread_mutex_lock(&mu);
            int s = started;
            pthread_mutex_unlock(&mu);
            if (s == POLLERS) {
                break;
            }
            (void)pion_netwatch_monitor_poll(mon, 1);
        }
        (void)pion_netwatch_monitor_poll(mon, 2);
        int64_t t0 = pion_netwatch_monotonic_ns();
        CHECK(pion_netwatch_monitor_close(mon) == 0);
        for (int i = 0; i < POLLERS; i++) {
            pthread_join(th[i], NULL);
            if (args[i].rc != PION_NETWATCH_E_BAD_HANDLE) {
                bad++;
            }
        }
        if (with_waker) {
            pthread_join(waker, NULL);
        }
        int64_t dt = pion_netwatch_monotonic_ns() - t0;
        if (dt > worst) {
            worst = dt;
        }
        CHECK(pion_netwatch_monitor_poll(mon, 0) == PION_NETWATCH_E_BAD_HANDLE);
    }
    CHECK(bad == 0);
    CHECK(worst < 2000LL * 1000000LL);
    printf("  concurrent close: %d rounds x %d pollers, worst close+join %.2f ms\n", ROUNDS, POLLERS,
           (double)worst / 1e6);
}

static void *snapshot_loop(void *p) {
    int *ok = (int *)p;
    uint8_t *buf = (uint8_t *)malloc(1 << 16);
    for (int i = 0; i < 20 && buf != NULL; i++) {
        int64_t n = pion_netwatch_snapshot(buf, 1 << 16);
        uint8_t r[PION_NETWATCH_ROUTE_SIZE + 256];
        int32_t d = pion_netwatch_default_route(r, sizeof(r));
        if (n > 0 && n <= (1 << 16) && d >= 0) {
            (*ok)++;
        }
    }
    free(buf);
    return NULL;
}

static void test_parallel_snapshots(void) {
    enum { T = 6 };
    pthread_t th[T];
    int ok[T];
    for (int i = 0; i < T; i++) {
        ok[i] = 0;
        pthread_create(&th[i], NULL, snapshot_loop, &ok[i]);
    }
    for (int i = 0; i < T; i++) {
        pthread_join(th[i], NULL);
        CHECK(ok[i] == 20);
    }
}

// --- system DNS --------------------------------------------------------------------------------

// Parses `len` bytes of resolv.conf text; the output (`a\nb\n`) NUL-terminated in `out`.
static int64_t resolv(const char *text, size_t len, char *out, size_t cap) {
    int64_t n = pion_netwatch_parse_resolv_conf(text, (int64_t)len, (uint8_t *)out, (int64_t)cap - 1);
    out[(n >= 0 && (size_t)n < cap) ? (size_t)n : 0] = '\0';
    return n;
}

#define RESOLV_IS(text, want)                                                                        \
    do {                                                                                             \
        char o_[2048];                                                                               \
        int64_t n_ = resolv((text), strlen(text), o_, sizeof(o_));                                   \
        CHECK(n_ == (int64_t)strlen(want) && strcmp(o_, (want)) == 0);                               \
        if (strcmp(o_, (want)) != 0) {                                                               \
            fprintf(stderr, "  got [%s] want [%s]\n", o_, (want));                                   \
        }                                                                                            \
    } while (0)

static void test_resolv_conf(void) {
    // Empty input, blank lines, comment lines, other keywords.
    RESOLV_IS("", "");
    RESOLV_IS("\n\n  \t \n", "");
    RESOLV_IS("# nameserver 1.1.1.1\n; nameserver 8.8.8.8\n  # nameserver 9.9.9.9\n", "");
    RESOLV_IS("search example.com\noptions edns0 trust-ad\ndomain lan\n", "");
    // The common forms, file order kept.
    RESOLV_IS("# Generated by NetworkManager\nsearch lan\nnameserver 192.168.1.1\nnameserver 1.1.1.1\n",
              "192.168.1.1\n1.1.1.1\n");
    RESOLV_IS("nameserver 127.0.0.53\noptions edns0 trust-ad\nsearch .\n", "127.0.0.53\n");
    // Leading / trailing blanks, tabs, CRLF, trailing comments, extra tokens, no final newline.
    RESOLV_IS("  \tnameserver\t\t8.8.4.4   \r\nnameserver 9.9.9.9# quad9\nnameserver 1.0.0.1 ; cf\n"
              "nameserver 4.2.2.1 extra tokens\nnameserver 208.67.222.222",
              "8.8.4.4\n9.9.9.9\n1.0.0.1\n4.2.2.1\n208.67.222.222\n");
    // IPv6: canonical RFC 5952 text, zones kept on IPv6 only, IPv4-mapped in dotted form.
    RESOLV_IS("nameserver 2001:4860:4860::8888\nnameserver 2001:4860:4860:0:0:0:0:8844\n"
              "nameserver FE80::1%eth0\nnameserver ::1\nnameserver 2001:DB8:0:0:1:0:0:1\n"
              "nameserver 0:0:0:0:0:ffff:c000:0201\nnameserver ::ffff:10.0.0.1\nnameserver 64:ff9b::192.0.2.33\n",
              "2001:4860:4860::8888\n2001:4860:4860::8844\nfe80::1%eth0\n::1\n2001:db8::1:0:0:1\n"
              "::ffff:192.0.2.1\n::ffff:10.0.0.1\n64:ff9b::c000:221\n");
    RESOLV_IS("nameserver fe80::1%12\nnameserver 1:0:0:2:0:0:0:3\nnameserver 0:1:0:0:0:0:0:0\n",
              "fe80::1%12\n1:0:0:2::3\n0:1::\n");
    // Duplicates (also in another spelling) are dropped.
    RESOLV_IS("nameserver 1.1.1.1\nnameserver 1.1.1.1\nnameserver 2606:4700:4700::1111\n"
              "nameserver 2606:4700:4700:0000:0000:0000:0000:1111\n",
              "1.1.1.1\n2606:4700:4700::1111\n");
    // Invalid lines are skipped, never guessed at.
    RESOLV_IS("nameserver\nnameserver \nnameserver1.1.1.1\nnameservers 1.1.1.1\nNAMESERVER 1.1.1.1\n"
              "nameserver 256.1.1.1\nnameserver 1.1.1\nnameserver 1.1.1.1.1\nnameserver 01.1.1.1\n"
              "nameserver 1.1.1.1%eth0\nnameserver example.com\nnameserver 1::2::3\nnameserver :1::2\n"
              "nameserver 1:2:3:4:5:6:7:8:9\nnameserver 12345::1\nnameserver fe80::1%\nnameserver fe80::1%a/b\n"
              "nameserver fe80::1%abcdefghijklmnopq\nnameserver 1:2:3:4:5:6:7:8::\nnameserver ::1.2.3\n"
              "nameserver 1:2:3:4:5:6:7:1.2.3.4\nnameserver -1.0.0.1\n",
              "");
    // A NUL byte poisons only its own line.
    {
        static const char t[] = "nameserver 1.1.1.1\nnameserver 8.8\0.8.8\nnameserver 9.9.9.9 \0\nnameserver 8.8.4.4\n";
        char o[256];
        CHECK(resolv(t, sizeof(t) - 1, o, sizeof(o)) == 16 && strcmp(o, "1.1.1.1\n8.8.4.4\n") == 0);
    }
    // An over-long address token and an over-long line.
    {
        char *big = (char *)malloc(20000);
        CHECK(big != NULL);
        if (big != NULL) {
            size_t n = 0;
            n += (size_t)snprintf(big + n, 20000 - n, "nameserver ");
            for (int i = 0; i < 70; i++) {
                big[n++] = '1';
            }
            n += (size_t)snprintf(big + n, 20000 - n, "\nnameserver 1.2.3.4 ");
            for (int i = 0; i < 10000; i++) {
                big[n++] = 'x';
            }
            n += (size_t)snprintf(big + n, 20000 - n, "\n#");
            for (int i = 0; i < 5000; i++) {
                big[n++] = 'y';
            }
            n += (size_t)snprintf(big + n, 20000 - n, "\nnameserver 5.6.7.8\n");
            char o[256];
            CHECK(resolv(big, n, o, sizeof(o)) == 16 && strcmp(o, "1.2.3.4\n5.6.7.8\n") == 0);
            free(big);
        }
    }
    // More than PION_NETWATCH_DNS_MAX servers: the first ones are kept, the rest dropped.
    {
        char t[2048];
        size_t n = 0;
        for (int i = 0; i < PION_NETWATCH_DNS_MAX + 9; i++) {
            n += (size_t)snprintf(t + n, sizeof(t) - n, "nameserver 10.0.0.%d\n", i + 1);
        }
        char o[2048];
        int64_t r = resolv(t, n, o, sizeof(o));
        int lines = 0;
        for (char *c = o; *c != '\0'; c++) {
            lines += *c == '\n';
        }
        CHECK(r > 0 && lines == PION_NETWATCH_DNS_MAX);
        CHECK(strncmp(o, "10.0.0.1\n10.0.0.2\n", 18) == 0);
        CHECK(strstr(o, "10.0.0.16\n") != NULL && strstr(o, "10.0.0.17\n") == NULL);
    }
    // Size protocol and argument checks.
    {
        static const char t[] = "nameserver 1.1.1.1\nnameserver ::1\n";
        CHECK(pion_netwatch_parse_resolv_conf(t, (int64_t)strlen(t), NULL, 0) == 12);
        uint8_t small[4];
        CHECK(pion_netwatch_parse_resolv_conf(t, (int64_t)strlen(t), small, sizeof(small)) == 12);
        CHECK(pion_netwatch_parse_resolv_conf(NULL, 0, NULL, 0) == 0);
        CHECK(pion_netwatch_parse_resolv_conf(NULL, 5, small, 4) == PION_NETWATCH_E_INVALID_INPUT);
        CHECK(pion_netwatch_parse_resolv_conf(t, -1, small, 4) == PION_NETWATCH_E_INVALID_INPUT);
        CHECK(pion_netwatch_parse_resolv_conf(t, 3, NULL, 4) == PION_NETWATCH_E_INVALID_INPUT);
        CHECK(pion_netwatch_parse_resolv_conf(t, 3, small, -1) == PION_NETWATCH_E_INVALID_INPUT);
    }
}

#if !defined(__ANDROID__)
// Every server the platform reports must be canonical text that parses back to itself.
static void check_dns_list(const char *o, int64_t n) {
    CHECK(n == 0 || o[n - 1] == '\n');
    int64_t at = 0;
    while (at < n) {
        const char *nl = memchr(o + at, '\n', (size_t)(n - at));
        CHECK(nl != NULL);
        if (nl == NULL) {
            return;
        }
        size_t len = (size_t)(nl - (o + at));
        CHECK(len > 0 && len <= PION_NETWATCH_DNS_TEXT_MAX);
        char line[128];
        int w = snprintf(line, sizeof(line), "nameserver %.*s\n", (int)len, o + at);
        char back[128];
        CHECK(resolv(line, (size_t)w, back, sizeof(back)) == (int64_t)len + 1 && memcmp(back, o + at, len) == 0);
        at += (int64_t)len + 1;
    }
}
#endif

static void test_system_dns(void) {
    int64_t need = pion_netwatch_system_dns(NULL, 0);
#if defined(__ANDROID__)
    // Nothing registered in a standalone test binary.
    CHECK(need == PION_NETWATCH_E_NOT_INITIALIZED);
    CHECK(pion_netwatch_android_register(NULL, NULL) == PION_NETWATCH_E_INVALID_INPUT);
#else
    CHECK(pion_netwatch_android_register(NULL, NULL) == PION_NETWATCH_E_UNSUPPORTED);
    int dummy = 0;
    CHECK(pion_netwatch_android_register(&dummy, &dummy) == PION_NETWATCH_E_UNSUPPORTED);
    // A machine without a resolver configuration reports the OS error, never a guess.
    CHECK(need >= 0 || need <= PION_NETWATCH_E_OS_BASE);
    if (need >= 0) {
        char o[PION_NETWATCH_DNS_MAX * (PION_NETWATCH_DNS_TEXT_MAX + 1)];
        int64_t n = pion_netwatch_system_dns((uint8_t *)o, sizeof(o));
        CHECK(n >= 0 && n <= (int64_t)sizeof(o));
        if (n >= 0 && n <= (int64_t)sizeof(o)) {
            check_dns_list(o, n);
            printf("system DNS: %.*s", (int)n, n > 0 ? o : "(none)\n");
            for (char *c = o; c < o + n; c++) {
                CHECK(*c != '\0');
            }
        }
        if (n > 1) {
            uint8_t tiny[1];
            CHECK(pion_netwatch_system_dns(tiny, 1) == n);
        }
    }
#endif
    CHECK(pion_netwatch_system_dns(NULL, 8) == PION_NETWATCH_E_INVALID_INPUT);
    uint8_t b[4];
    CHECK(pion_netwatch_system_dns(b, -1) == PION_NETWATCH_E_INVALID_INPUT);
}

static void *dns_loop(void *arg) {
    int *ok = (int *)arg;
    char o[PION_NETWATCH_DNS_MAX * (PION_NETWATCH_DNS_TEXT_MAX + 1)];
    int64_t first = pion_netwatch_system_dns((uint8_t *)o, sizeof(o));
    for (int i = 0; i < 50; i++) {
        int64_t n = pion_netwatch_system_dns((uint8_t *)o, sizeof(o));
        if (n == first) {
            (*ok)++;
        }
    }
    return NULL;
}

static void test_parallel_dns(void) {
    enum { T = 6 };
    pthread_t th[T];
    int ok[T];
    for (int i = 0; i < T; i++) {
        ok[i] = 0;
        pthread_create(&th[i], NULL, dns_loop, &ok[i]);
    }
    for (int i = 0; i < T; i++) {
        pthread_join(th[i], NULL);
        CHECK(ok[i] == 50);
    }
}

static void test_strerror(void) {
    int32_t codes[] = {0, PION_NETWATCH_E_BAD_HANDLE, PION_NETWATCH_E_INVALID_INPUT, PION_NETWATCH_E_NOMEM,
                       PION_NETWATCH_E_TABLE_FULL, PION_NETWATCH_E_UNSUPPORTED, PION_NETWATCH_E_PROTOCOL,
                       PION_NETWATCH_E_NOT_INITIALIZED, PION_NETWATCH_E_OS_BASE - 2, -12345};
    for (size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
        int64_t len = -1;
        void *p = pion_netwatch_strerror(codes[i], &len);
        CHECK(p != NULL && len > 0);
        pion_netwatch_free(p);
    }
    int64_t len = 0;
    char *p = (char *)pion_netwatch_strerror(PION_NETWATCH_E_BAD_HANDLE, &len);
    CHECK(p != NULL && len == 40 && memcmp(p, "invalid or closed network monitor handle", 40) == 0);
    pion_netwatch_free(p);
}

static void test_detailed_snapshot(void) {
    int64_t need = pion_netwatch_detailed_snapshot(NULL, 0);
    CHECK(need >= PION_NETWATCH_HEADER_SIZE);
    uint8_t tiny[8];
    CHECK(pion_netwatch_detailed_snapshot(tiny, sizeof(tiny)) >= PION_NETWATCH_HEADER_SIZE);
    CHECK(pion_netwatch_detailed_snapshot(NULL, 16) == PION_NETWATCH_E_INVALID_INPUT);
    CHECK(pion_netwatch_detailed_snapshot(tiny, -1) == PION_NETWATCH_E_INVALID_INPUT);

    int64_t cap = need + 4096;
    uint8_t *buf = (uint8_t *)malloc((size_t)cap);
    CHECK(buf != NULL);
    int64_t n = pion_netwatch_detailed_snapshot(buf, cap);
    CHECK(n > 0 && n <= cap);
    if (n <= 0 || n > cap) {
        free(buf);
        return;
    }
    CHECK(r32(buf) == 2); // version 2
    uint32_t nifs = r32(buf + 4);
    CHECK(nifs >= 1);
    uint32_t dlen = r32(buf + 8 + 32);
    int64_t off = PION_NETWATCH_HEADER_SIZE + pad8(dlen);
    int saw_loopback = 0;
    for (uint32_t i = 0; i < nifs; i++) {
        CHECK(off + PION_NETWATCH_DETAILED_IFACE_SIZE <= n);
        uint32_t idx = r32(buf + off);
        uint32_t flags = r32(buf + off + 4);
        uint32_t nlen = r32(buf + off + 8);
        uint32_t na = r32(buf + off + 12);
        int32_t is_phys = (int32_t)r32(buf + off + 32);
        uint32_t v4_idx = r32(buf + off + 36);
        uint32_t v6_idx = r32(buf + off + 40);
        uint32_t rsv = r32(buf + off + 44);
        CHECK(is_phys == PION_NETWATCH_PHYSICAL_UNKNOWN ||
              is_phys == PION_NETWATCH_PHYSICAL_FALSE ||
              is_phys == PION_NETWATCH_PHYSICAL_TRUE);
        CHECK(rsv == 0);
        if (pion_netwatch_platform() != 4) {
            CHECK(v4_idx == idx && v6_idx == idx);
        }
        off += PION_NETWATCH_DETAILED_IFACE_SIZE;
        CHECK(off + pad8(nlen) <= n);
        char name[128];
        size_t cp = nlen < sizeof(name) - 1 ? nlen : sizeof(name) - 1;
        memcpy(name, buf + off, cp);
        name[cp] = '\0';
        off += pad8(nlen);
        if ((flags & PION_NETWATCH_IFF_LOOPBACK) != 0) {
            saw_loopback = 1;
            int32_t direct = pion_netwatch_is_physical_interface((const uint8_t *)name, (int64_t)nlen);
            CHECK(direct == is_phys);
            // On Linux (non-Android) and macOS, loopback is definitely non-physical (0).
#if (defined(__linux__) && !defined(__ANDROID__)) || (defined(__APPLE__) && !TARGET_OS_IPHONE)
            CHECK(is_phys == PION_NETWATCH_PHYSICAL_FALSE);
#endif
        }
        CHECK(off + (int64_t)na * PION_NETWATCH_ADDR_SIZE <= n);
        off += (int64_t)na * PION_NETWATCH_ADDR_SIZE;
    }
    CHECK(off == n);
    CHECK(saw_loopback);
    free(buf);
}

static void test_is_physical_interface(void) {
    // Input validation must reject bad inputs on EVERY platform (including unsupported ones).
    CHECK(pion_netwatch_is_physical_interface(NULL, 0) == PION_NETWATCH_E_INVALID_INPUT);
    CHECK(pion_netwatch_is_physical_interface(NULL, 4) == PION_NETWATCH_E_INVALID_INPUT);
    static const uint8_t empty[] = "";
    CHECK(pion_netwatch_is_physical_interface(empty, 0) == PION_NETWATCH_E_INVALID_INPUT);
    CHECK(pion_netwatch_is_physical_interface(empty, -1) == PION_NETWATCH_E_INVALID_INPUT);
    static const uint8_t nul_inside[] = {'e', 't', 'h', '\0', '0'};
    CHECK(pion_netwatch_is_physical_interface(nul_inside, 5) == PION_NETWATCH_E_INVALID_INPUT);
    static const uint8_t slash[] = "a/b";
    CHECK(pion_netwatch_is_physical_interface(slash, 3) == PION_NETWATCH_E_INVALID_INPUT);
    static const uint8_t bslash[] = "a\\b";
    CHECK(pion_netwatch_is_physical_interface(bslash, 3) == PION_NETWATCH_E_INVALID_INPUT);
    static const uint8_t dot[] = ".";
    CHECK(pion_netwatch_is_physical_interface(dot, 1) == PION_NETWATCH_E_INVALID_INPUT);
    static const uint8_t dotdot[] = "..";
    CHECK(pion_netwatch_is_physical_interface(dotdot, 2) == PION_NETWATCH_E_INVALID_INPUT);
    // Overlong name (>= NW_NAME_MAX = 64) rejected.
    uint8_t long_name[80];
    memset(long_name, 'a', sizeof(long_name));
    CHECK(pion_netwatch_is_physical_interface(long_name, 64) == PION_NETWATCH_E_INVALID_INPUT);

    // Valid name on unsupported platforms returns UNKNOWN (-1); on Linux/macOS returns 0 or 1 (or -1 if no sysfs).
    static const uint8_t lo[] = "lo";
    int32_t lo_rc = pion_netwatch_is_physical_interface(lo, 2);
    CHECK(lo_rc == PION_NETWATCH_PHYSICAL_FALSE || lo_rc == PION_NETWATCH_PHYSICAL_UNKNOWN);
    static const uint8_t fake[] = "nonexistent_if99";
    int32_t fake_rc = pion_netwatch_is_physical_interface(fake, 16);
    CHECK(fake_rc == PION_NETWATCH_PHYSICAL_FALSE || fake_rc == PION_NETWATCH_PHYSICAL_UNKNOWN);
}

#if defined(PION_NETWATCH_TESTING)
static void test_physical_classifiers_and_win_v6_flags(void) {
    // --- Windows IPv6 unicast address flag classifier ---
    // Constants: IpDadStateTentative=1, Duplicate=2, Deprecated=3, Preferred=4;
    // IpSuffixOriginRandom=5; IP_ADAPTER_ADDRESS_DNS_ELIGIBLE=0x01.
    CHECK(pion_netwatch_test_classify_win_v6_flags(4, 2, 0x01, 3600) == 0);
    // PreferredLifetime == 0 marks deprecated even when DadState == Preferred (4).
    CHECK(pion_netwatch_test_classify_win_v6_flags(4, 2, 0x01, 0) == PION_NETWATCH_V6_DEPRECATED);
    // DadState == Deprecated (3) marks deprecated even with positive PreferredLifetime.
    CHECK(pion_netwatch_test_classify_win_v6_flags(3, 2, 0x01, 100) == PION_NETWATCH_V6_DEPRECATED);
    // Tentative & Duplicate.
    CHECK(pion_netwatch_test_classify_win_v6_flags(1, 2, 0x01, 3600) == PION_NETWATCH_V6_TENTATIVE);
    CHECK(pion_netwatch_test_classify_win_v6_flags(2, 2, 0x01, 3600) == PION_NETWATCH_V6_DUPLICATED);
    // SuffixOrigin == Random WITHOUT DNS_ELIGIBLE -> RFC 4941 temporary address.
    CHECK(pion_netwatch_test_classify_win_v6_flags(4, 5, 0x00, 3600) == PION_NETWATCH_V6_TEMPORARY);
    // SuffixOrigin == Random WITH DNS_ELIGIBLE -> RFC 7217 stable privacy address (NOT temporary!).
    CHECK(pion_netwatch_test_classify_win_v6_flags(4, 5, 0x01, 3600) == 0);
    // Combined: Random without DNS_ELIGIBLE AND PreferredLifetime == 0 -> temporary | deprecated.
    CHECK(pion_netwatch_test_classify_win_v6_flags(4, 5, 0x00, 0) ==
          (PION_NETWATCH_V6_TEMPORARY | PION_NETWATCH_V6_DEPRECATED));

    // --- macOS physical interface classifier (enN + non-loopback/non-p2p + IFT_ETHER=6) ---
    CHECK(pion_netwatch_test_classify_darwin_physical((const uint8_t *)"en0", 3, PION_NETWATCH_IFF_UP, 6) ==
          PION_NETWATCH_PHYSICAL_TRUE);
    CHECK(pion_netwatch_test_classify_darwin_physical((const uint8_t *)"en12", 4, PION_NETWATCH_IFF_BROADCAST, 6) ==
          PION_NETWATCH_PHYSICAL_TRUE);
    // Wrong ifi_type (not IFT_ETHER).
    CHECK(pion_netwatch_test_classify_darwin_physical((const uint8_t *)"en0", 3, PION_NETWATCH_IFF_UP, 24) ==
          PION_NETWATCH_PHYSICAL_FALSE);
    // Loopback or point-to-point flags rejected even for en0.
    CHECK(pion_netwatch_test_classify_darwin_physical((const uint8_t *)"en0", 3, PION_NETWATCH_IFF_LOOPBACK, 6) ==
          PION_NETWATCH_PHYSICAL_FALSE);
    CHECK(pion_netwatch_test_classify_darwin_physical((const uint8_t *)"en0", 3, PION_NETWATCH_IFF_POINTOPOINT, 6) ==
          PION_NETWATCH_PHYSICAL_FALSE);
    // Virtual / non-enN names rejected.
    static const char *const non_en[] = {"awdl0", "utun0", "llw0", "bridge0", "lo0", "anpi0", "en", "en0a", "eth0"};
    for (size_t i = 0; i < sizeof(non_en) / sizeof(non_en[0]); i++) {
        CHECK(pion_netwatch_test_classify_darwin_physical(
                  (const uint8_t *)non_en[i], (int64_t)strlen(non_en[i]), PION_NETWATCH_IFF_UP, 6) ==
              PION_NETWATCH_PHYSICAL_FALSE);
    }
    // Invalid input rejected.
    CHECK(pion_netwatch_test_classify_darwin_physical(NULL, 3, 0, 6) == PION_NETWATCH_E_INVALID_INPUT);
    CHECK(pion_netwatch_test_classify_darwin_physical((const uint8_t *)"", 0, 0, 6) == PION_NETWATCH_E_INVALID_INPUT);

    // --- Windows physical interface classifier ---
    CHECK(pion_netwatch_test_classify_win_physical(1, 1) == PION_NETWATCH_PHYSICAL_TRUE);
    CHECK(pion_netwatch_test_classify_win_physical(1, 0) == PION_NETWATCH_PHYSICAL_FALSE);
    CHECK(pion_netwatch_test_classify_win_physical(0, 1) == PION_NETWATCH_PHYSICAL_UNKNOWN);
    CHECK(pion_netwatch_test_classify_win_physical(0, 0) == PION_NETWATCH_PHYSICAL_UNKNOWN);

    // --- Linux sysfs physical classifier with mock temp directory ---
#if !defined(_WIN32)
    char tmpl[] = "/tmp/pion-nw-sysfs-XXXXXX";
    char *root = mkdtemp(tmpl);
    CHECK(root != NULL);
    if (root != NULL) {
        char p_eth[256], p_eth_dev[256], p_lo[256];
        snprintf(p_eth, sizeof(p_eth), "%s/eth0", root);
        snprintf(p_eth_dev, sizeof(p_eth_dev), "%s/eth0/device", root);
        snprintf(p_lo, sizeof(p_lo), "%s/lo", root);
        CHECK(mkdir(p_eth, 0700) == 0);
        CHECK(mkdir(p_eth_dev, 0700) == 0);
        CHECK(mkdir(p_lo, 0700) == 0);

        CHECK(pion_netwatch_test_is_physical_with_sysfs(root, (const uint8_t *)"eth0", 4) ==
              PION_NETWATCH_PHYSICAL_TRUE);
        CHECK(pion_netwatch_test_is_physical_with_sysfs(root, (const uint8_t *)"lo", 2) ==
              PION_NETWATCH_PHYSICAL_FALSE);
        CHECK(pion_netwatch_test_is_physical_with_sysfs(root, (const uint8_t *)"veth0", 5) ==
              PION_NETWATCH_PHYSICAL_FALSE);
        // Traversal rejected.
        CHECK(pion_netwatch_test_is_physical_with_sysfs(root, (const uint8_t *)"../eth0", 7) ==
              PION_NETWATCH_E_INVALID_INPUT);
        // Missing sysfs root returns UNKNOWN (-1), not false!
        CHECK(pion_netwatch_test_is_physical_with_sysfs("/tmp/pion-nw-nonexistent-root-999999",
                                                       (const uint8_t *)"eth0", 4) ==
              PION_NETWATCH_PHYSICAL_UNKNOWN);

        rmdir(p_eth_dev);
        rmdir(p_eth);
        rmdir(p_lo);
        rmdir(root);
    }
#endif
}
#endif

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "multicast") == 0) {
        test_interface_multicast();
        printf("netwatch multicast: %d of %d checks passed\n", g_checks - g_failed, g_checks);
        return g_failed != 0;
    }
    printf("netwatch C bridge test (platform %d)\n", pion_netwatch_platform());
    test_interface_multicast();
    test_snapshot();
    test_detailed_snapshot();
    test_is_physical_interface();
#if defined(PION_NETWATCH_TESTING)
    test_physical_classifiers_and_win_v6_flags();
#endif
    test_default_route();
    test_parse_ip_route();
    test_parse_addrs();
    test_interesting_interface();
    test_netlink_classifier();
#if defined(__APPLE__)
    test_route_classifier();
    test_route_find_default();
#else
    if (pion_netwatch_platform() != 3) {
        uint8_t rr[PION_NETWATCH_ROUTE_SIZE];
        CHECK(pion_netwatch_route_find_default(rr, 0, rr, sizeof(rr)) == PION_NETWATCH_E_UNSUPPORTED);
    }
#endif
    test_monitor_basics();
#if defined(PION_NETWATCH_TESTING) && defined(__linux__)
    test_monitor_wake_only();
#endif
    test_concurrent_close();
    test_parallel_snapshots();
    test_resolv_conf();
    test_system_dns();
    test_parallel_dns();
    test_strerror();
    if (g_failed != 0) {
        fprintf(stderr, "%d of %d checks failed\n", g_failed, g_checks);
        return 1;
    }
    printf("all %d checks passed\n", g_checks);
    return 0;
}
