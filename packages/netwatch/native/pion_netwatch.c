// Cross-platform C11 FFI bridge for network interface snapshots, default route lookup and network
// change monitoring.
//
// Behaviour follows the `netwatch` crate (interfaces + netmon): interface enumeration with BSD
// interface flags, MAC address, IPv4/IPv6 prefixes, IPv6 scope ids and per-address state flags
// (`IFA_F_*` / `IN6_IFF_*` / `NL_DAD_STATE`), the default route interface (Linux main-table IPv4
// route first, then any IPv4/IPv6 route with a gateway; BSD routing table dump with
// `RTF_GATEWAY`, skipping Darwin `RTF_IFSCOPE` routes), and the change filters of its route
// monitors (Linux address cache and link-local/multicast route filter, BSD `RTM_MISS` and
// link-local destination filter, Windows route + unicast address notifications).
//
// Handle safety: monitor handles are `generation << 16 | (slot + 1)`; each slot carries one atomic
// word `generation << 17 | closing << 16 | inflight` so operations validate and pin a handle with a
// single compare-and-swap. `close` sets `closing`, signals the monitor's wake descriptor (which
// stays signalled, so every blocked poller wakes), waits on the table condition variable (under
// `g_table_lock`) until `inflight` drains, then releases the kernel objects.

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if (defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) || defined(__DragonFly__)) && \
    !defined(__BSD_VISIBLE)
#define __BSD_VISIBLE 1
#endif
#if defined(_WIN32)
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0600
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#endif

#include "pion_netwatch.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define PION_NW_WINDOWS 1
#elif defined(__linux__)
#define PION_NW_LINUX 1
#elif defined(__APPLE__)
#define PION_NW_APPLE 1
#define PION_NW_ROUTE 1
#elif defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) || defined(__DragonFly__)
#define PION_NW_BSD 1
#define PION_NW_ROUTE 1
#endif

// ---------------------------------------------------------------------------------------------
// Platform layer: locks, atomics
// ---------------------------------------------------------------------------------------------

#if defined(PION_NW_WINDOWS)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>

typedef SRWLOCK pion_nw_lock_t;
typedef CONDITION_VARIABLE pion_nw_cond_t;
#define PION_NW_LOCK_INIT SRWLOCK_INIT
#define PION_NW_COND_INIT CONDITION_VARIABLE_INIT
static void nw_lock(pion_nw_lock_t *l) { AcquireSRWLockExclusive(l); }
static void nw_unlock(pion_nw_lock_t *l) { ReleaseSRWLockExclusive(l); }
static void nw_cond_wait(pion_nw_cond_t *c, pion_nw_lock_t *l) { SleepConditionVariableSRW(c, l, INFINITE, 0); }
static void nw_cond_broadcast(pion_nw_cond_t *c) { WakeAllConditionVariable(c); }
static void nw_lock_init(pion_nw_lock_t *l) { InitializeSRWLock(l); }
static void nw_lock_destroy(pion_nw_lock_t *l) { (void)l; }

#else // POSIX

#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

typedef pthread_mutex_t pion_nw_lock_t;
typedef pthread_cond_t pion_nw_cond_t;
#define PION_NW_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define PION_NW_COND_INIT PTHREAD_COND_INITIALIZER
static void nw_lock(pion_nw_lock_t *l) { pthread_mutex_lock(l); }
static void nw_unlock(pion_nw_lock_t *l) { pthread_mutex_unlock(l); }
static void nw_cond_wait(pion_nw_cond_t *c, pion_nw_lock_t *l) { pthread_cond_wait(c, l); }
static void nw_cond_broadcast(pion_nw_cond_t *c) { pthread_cond_broadcast(c); }
static void nw_lock_init(pion_nw_lock_t *l) { pthread_mutex_init(l, NULL); }
static void nw_lock_destroy(pion_nw_lock_t *l) { pthread_mutex_destroy(l); }

#if defined(PION_NW_LINUX)
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <sys/eventfd.h>
#endif

#if defined(PION_NW_ROUTE)
#include <ifaddrs.h>
#include <net/if_dl.h>
#include <sys/sysctl.h>
#endif
#if defined(PION_NW_APPLE)
#include <TargetConditionals.h>
#if !TARGET_OS_IPHONE
#include <net/if_types.h>
#endif
#endif
#if defined(PION_NW_BSD)
#include <net/route.h>
#include <netinet6/in6_var.h>
#endif

#endif // PION_NW_WINDOWS

#if defined(_MSC_VER) && !defined(__clang__)
static uint64_t a_load64(volatile uint64_t *p) {
    return (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)p, 0, 0);
}
static void a_store64(volatile uint64_t *p, uint64_t v) { InterlockedExchange64((volatile LONG64 *)p, (LONG64)v); }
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
static int32_t a_xchg32(volatile int32_t *p, int32_t v) {
    return (int32_t)InterlockedExchange((volatile LONG *)p, (LONG)v);
}
#else
static uint64_t a_load64(volatile uint64_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static void a_store64(volatile uint64_t *p, uint64_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static int a_cas64(volatile uint64_t *p, uint64_t *expected, uint64_t desired) {
    return __atomic_compare_exchange_n(p, expected, desired, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static uint64_t a_fetch_sub64(volatile uint64_t *p, uint64_t v) { return __atomic_fetch_sub(p, v, __ATOMIC_ACQ_REL); }
static int32_t a_xchg32(volatile int32_t *p, int32_t v) { return __atomic_exchange_n(p, v, __ATOMIC_ACQ_REL); }
#endif

// ---------------------------------------------------------------------------------------------
// Errors and byte helpers
// ---------------------------------------------------------------------------------------------

static int32_t os_status(long e) {
    if (e <= 0 || e > (long)INT32_MAX + PION_NETWATCH_E_OS_BASE) {
        return PION_NETWATCH_E_OS_BASE;
    }
    return PION_NETWATCH_E_OS_BASE - (int32_t)e;
}

#if !defined(PION_NW_WINDOWS)
static int32_t errno_status(void) { return os_status(errno); }
#endif

static uint16_t rd16(const uint8_t *p) {
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}
static uint32_t rd32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}
static void put_le64(uint8_t *p, uint64_t v) {
    put_le32(p, (uint32_t)v);
    put_le32(p + 4, (uint32_t)(v >> 32));
}
static uint64_t be64(const uint8_t *b) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v = (v << 8) | b[i];
    }
    return v;
}

static int zero_bytes(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (p[i] != 0) {
            return 0;
        }
    }
    return 1;
}

// Link-local per `netwatch::ip::is_link_local` (169.254.0.0/16, fe80::/10).
static int ip_is_link_local(int family, const uint8_t *ip) {
    if (family == 4) {
        return ip[0] == 169 && ip[1] == 254;
    }
    return ip[0] == 0xfe && (ip[1] & 0xc0) == 0x80;
}
static int ip_is_multicast(int family, const uint8_t *ip) {
    if (family == 4) {
        return (ip[0] & 0xf0) == 0xe0;
    }
    return ip[0] == 0xff;
}

// ---------------------------------------------------------------------------------------------
// Collected interface list, sorting and serialization
// ---------------------------------------------------------------------------------------------

#define NW_NAME_MAX 64

typedef struct nw_iface {
    uint32_t index;
    uint32_t flags;
    int32_t has_mac;
    uint8_t mac[6];
    int32_t name_len;
    char name[NW_NAME_MAX];
    int32_t addr_start;
    int32_t addr_count;
    int32_t is_physical;
    uint32_t ipv4_index;
    uint32_t ipv6_index;
} nw_iface;

typedef struct nw_addr {
    uint32_t ifindex;
    int32_t owner;     // index into the interface array while collecting (-1: use ifindex)
    int32_t family;
    int32_t prefix;
    uint8_t ip[16];
    uint32_t scope;
    uint32_t flags6;
} nw_addr;

typedef struct nw_route {
    int32_t present;
    uint32_t index;
    int32_t gw_family;
    uint32_t gw_scope;
    uint8_t gw[16];
    int32_t name_len;
    char name[256];
} nw_route;

#define NW_INLINE_IFACES 32
#define NW_INLINE_ADDRS  96

typedef struct nw_list {
    nw_iface *ifs;
    int32_t nifs;
    int32_t cap_ifs;
    nw_addr *addrs;
    int32_t naddrs;
    int32_t cap_addrs;
    nw_iface ifs_inline[NW_INLINE_IFACES];
    nw_addr addrs_inline[NW_INLINE_ADDRS];
} nw_list;

static void list_init(nw_list *l) {
    l->ifs = l->ifs_inline;
    l->nifs = 0;
    l->cap_ifs = NW_INLINE_IFACES;
    l->addrs = l->addrs_inline;
    l->naddrs = 0;
    l->cap_addrs = NW_INLINE_ADDRS;
}

static void list_free(nw_list *l) {
    if (l->ifs != l->ifs_inline) {
        free(l->ifs);
    }
    if (l->addrs != l->addrs_inline) {
        free(l->addrs);
    }
    list_init(l);
}

static void *grow(void *cur, void *inl, int32_t *cap, size_t elem, int32_t used) {
    if (*cap > INT32_MAX / 2) {
        return NULL;
    }
    int32_t ncap = *cap * 2;
    void *p = malloc((size_t)ncap * elem);
    if (p == NULL) {
        return NULL;
    }
    memcpy(p, cur, (size_t)used * elem);
    if (cur != inl) {
        free(cur);
    }
    *cap = ncap;
    return p;
}

static nw_iface *list_add_iface(nw_list *l) {
    if (l->nifs == l->cap_ifs) {
        nw_iface *p = (nw_iface *)grow(l->ifs, l->ifs_inline, &l->cap_ifs, sizeof(nw_iface), l->nifs);
        if (p == NULL) {
            return NULL;
        }
        l->ifs = p;
    }
    nw_iface *f = &l->ifs[l->nifs++];
    memset(f, 0, sizeof(*f));
    f->is_physical = PION_NETWATCH_PHYSICAL_UNKNOWN;
    return f;
}

static nw_addr *list_add_addr(nw_list *l) {
    if (l->naddrs == l->cap_addrs) {
        nw_addr *p = (nw_addr *)grow(l->addrs, l->addrs_inline, &l->cap_addrs, sizeof(nw_addr), l->naddrs);
        if (p == NULL) {
            return NULL;
        }
        l->addrs = p;
    }
    nw_addr *a = &l->addrs[l->naddrs++];
    memset(a, 0, sizeof(*a));
    a->owner = -1;
    return a;
}

static void set_name(nw_iface *f, const char *s, size_t n) {
    while (n > 0 && s[n - 1] == '\0') {
        n--;
    }
    const char *z = memchr(s, '\0', n);
    if (z != NULL) {
        n = (size_t)(z - s);
    }
    if (n >= NW_NAME_MAX) {
        n = NW_NAME_MAX - 1;
    }
    memcpy(f->name, s, n);
    f->name[n] = '\0';
    f->name_len = (int32_t)n;
}

static int cmp_iface(const void *a, const void *b) {
    const nw_iface *x = (const nw_iface *)a;
    const nw_iface *y = (const nw_iface *)b;
    if (x->index != y->index) {
        return x->index < y->index ? -1 : 1;
    }
    return strcmp(x->name, y->name);
}

static int cmp_addr(const void *a, const void *b) {
    const nw_addr *x = (const nw_addr *)a;
    const nw_addr *y = (const nw_addr *)b;
    if (x->ifindex != y->ifindex) {
        return x->ifindex < y->ifindex ? -1 : 1;
    }
    if (x->family != y->family) {
        return x->family < y->family ? -1 : 1;
    }
    return memcmp(x->ip, y->ip, 16);
}

// Sorts interfaces by index and attaches each one's addresses (IPv4 first, then IPv6, each by
// address, matching `netdev_impl::to_interface`). Addresses of unknown interfaces are dropped.
static void list_finish(nw_list *l) {
    for (int32_t i = 0; i < l->naddrs; i++) {
        nw_addr *a = &l->addrs[i];
        if (a->owner >= 0 && a->owner < l->nifs) {
            a->ifindex = l->ifs[a->owner].index;
        }
    }
    qsort(l->ifs, (size_t)l->nifs, sizeof(nw_iface), cmp_iface);
    qsort(l->addrs, (size_t)l->naddrs, sizeof(nw_addr), cmp_addr);
    int32_t j = 0;
    for (int32_t i = 0; i < l->nifs; i++) {
        nw_iface *f = &l->ifs[i];
        while (j < l->naddrs && l->addrs[j].ifindex < f->index) {
            j++;
        }
        f->addr_start = j;
        f->addr_count = 0;
        // Duplicate indices (never seen in practice) keep the addresses on the first interface.
        if (i > 0 && l->ifs[i - 1].index == f->index) {
            continue;
        }
        while (j < l->naddrs && l->addrs[j].ifindex == f->index) {
            j++;
            f->addr_count++;
        }
    }
}

static int64_t pad8(int64_t n) { return (n + 7) & ~(int64_t)7; }

static void ip_to_halves(int family, const uint8_t *ip, uint8_t *dst16) {
    memset(dst16, 0, 16);
    if (family == 4) {
        memcpy(dst16 + 12, ip, 4);
    } else {
        memcpy(dst16, ip, 16);
    }
}

static void write_route(uint8_t *p, const nw_route *r, int32_t name_len) {
    uint8_t h[16];
    ip_to_halves(r->gw_family, r->gw, h);
    memset(p, 0, PION_NETWATCH_ROUTE_SIZE);
    put_le32(p, (uint32_t)r->present);
    put_le32(p + 4, r->index);
    put_le32(p + 8, (uint32_t)r->gw_family);
    put_le32(p + 12, r->gw_scope);
    put_le64(p + 16, be64(h));
    put_le64(p + 24, be64(h + 8));
    put_le32(p + 32, (uint32_t)name_len);
}


static int64_t serialize(const nw_list *l, const nw_route *r, uint8_t *out, int64_t cap, int detailed) {
    const char *dname = "";
    int32_t dlen = 0;
    nw_route none;
    memset(&none, 0, sizeof(none));
    if (r->present) {
        for (int32_t i = 0; i < l->nifs; i++) {
            if (l->ifs[i].index == r->index) {
                dname = l->ifs[i].name;
                dlen = l->ifs[i].name_len;
                break;
            }
        }
        if (dlen == 0) {
            // The route's interface vanished between the dumps: report no default route.
            r = &none;
        }
    }
    int64_t iface_rec_size = detailed ? PION_NETWATCH_DETAILED_IFACE_SIZE : PION_NETWATCH_IFACE_SIZE;
    int64_t size = PION_NETWATCH_HEADER_SIZE + pad8(dlen);
    for (int32_t i = 0; i < l->nifs; i++) {
        size += iface_rec_size + pad8(l->ifs[i].name_len) +
                (int64_t)l->ifs[i].addr_count * PION_NETWATCH_ADDR_SIZE;
    }
    if (out == NULL || size > cap) {
        return size;
    }
    memset(out, 0, (size_t)size);
    put_le32(out, detailed ? 2u : 1u);
    put_le32(out + 4, (uint32_t)l->nifs);
    write_route(out + 8, r, dlen);
    int64_t off = PION_NETWATCH_HEADER_SIZE;
    memcpy(out + off, dname, (size_t)dlen);
    off += pad8(dlen);
    for (int32_t i = 0; i < l->nifs; i++) {
        const nw_iface *f = &l->ifs[i];
        uint8_t *p = out + off;
        put_le32(p, f->index);
        put_le32(p + 4, f->flags);
        put_le32(p + 8, (uint32_t)f->name_len);
        put_le32(p + 12, (uint32_t)f->addr_count);
        put_le32(p + 16, (uint32_t)f->has_mac);
        memcpy(p + 20, f->mac, 6);
        if (detailed) {
            put_le32(p + 32, (uint32_t)f->is_physical);
            put_le32(p + 36, f->ipv4_index);
            put_le32(p + 40, f->ipv6_index);
            put_le32(p + 44, 0u);
        }
        off += iface_rec_size;
        memcpy(out + off, f->name, (size_t)f->name_len);
        off += pad8(f->name_len);
        for (int32_t k = 0; k < f->addr_count; k++) {
            const nw_addr *a = &l->addrs[f->addr_start + k];
            uint8_t *q = out + off;
            uint8_t h[16];
            ip_to_halves(a->family, a->ip, h);
            put_le32(q, (uint32_t)a->family);
            put_le32(q + 4, (uint32_t)a->prefix);
            put_le64(q + 8, be64(h));
            put_le64(q + 16, be64(h + 8));
            put_le32(q + 24, a->scope);
            put_le32(q + 28, a->flags6);
            off += PION_NETWATCH_ADDR_SIZE;
        }
    }
    return size;
}

// ---------------------------------------------------------------------------------------------
// Interface name validation and pure physical / Windows IPv6 flag classifiers
// ---------------------------------------------------------------------------------------------

static int nw_validate_ifname(const uint8_t *name, int64_t len) {
    if (name == NULL || len <= 0 || len >= NW_NAME_MAX) {
        return 0;
    }
    if ((len == 1 && name[0] == '.') || (len == 2 && name[0] == '.' && name[1] == '.')) {
        return 0;
    }
    for (int64_t i = 0; i < len; i++) {
        uint8_t c = name[i];
        if (c == '\0' || c == '/' || c == '\\') {
            return 0;
        }
    }
    return 1;
}

#if defined(PION_NW_WINDOWS) || defined(PION_NETWATCH_TESTING)
#define NW_WIN_DAD_TENTATIVE     1u
#define NW_WIN_DAD_DUPLICATE     2u
#define NW_WIN_DAD_DEPRECATED    3u
#define NW_WIN_SUFFIX_RANDOM     5u
#define NW_WIN_ADDR_DNS_ELIGIBLE 0x01u

#if defined(PION_NW_WINDOWS)
_Static_assert(IpDadStateTentative == NW_WIN_DAD_TENTATIVE, "IpDadStateTentative");
_Static_assert(IpDadStateDuplicate == NW_WIN_DAD_DUPLICATE, "IpDadStateDuplicate");
_Static_assert(IpDadStateDeprecated == NW_WIN_DAD_DEPRECATED, "IpDadStateDeprecated");
_Static_assert(IpSuffixOriginRandom == NW_WIN_SUFFIX_RANDOM, "IpSuffixOriginRandom");
_Static_assert(IP_ADAPTER_ADDRESS_DNS_ELIGIBLE == NW_WIN_ADDR_DNS_ELIGIBLE, "IP_ADAPTER_ADDRESS_DNS_ELIGIBLE");
#endif

static uint32_t win_classify_v6_flags(
    uint32_t dad_state,
    uint32_t suffix_origin,
    uint32_t adapter_addr_flags,
    uint32_t preferred_lifetime) {
    uint32_t out = 0;
    if (dad_state == NW_WIN_DAD_DEPRECATED || preferred_lifetime == 0u) {
        out |= PION_NETWATCH_V6_DEPRECATED;
    }
    if (dad_state == NW_WIN_DAD_TENTATIVE) {
        out |= PION_NETWATCH_V6_TENTATIVE;
    } else if (dad_state == NW_WIN_DAD_DUPLICATE) {
        out |= PION_NETWATCH_V6_DUPLICATED;
    }
    if (suffix_origin == NW_WIN_SUFFIX_RANDOM && (adapter_addr_flags & NW_WIN_ADDR_DNS_ELIGIBLE) == 0u) {
        out |= PION_NETWATCH_V6_TEMPORARY;
    }
    return out;
}

static int32_t win_classify_physical(int32_t get_if_entry_ok, uint32_t hardware_interface) {
    if (!get_if_entry_ok) {
        return PION_NETWATCH_PHYSICAL_UNKNOWN;
    }
    return hardware_interface != 0u ? PION_NETWATCH_PHYSICAL_TRUE : PION_NETWATCH_PHYSICAL_FALSE;
}
#endif

#if (defined(PION_NW_APPLE) && !TARGET_OS_IPHONE) || defined(PION_NETWATCH_TESTING)
#define NW_DARWIN_IFT_ETHER 6u
#if defined(PION_NW_APPLE) && !TARGET_OS_IPHONE
_Static_assert(IFT_ETHER == NW_DARWIN_IFT_ETHER, "IFT_ETHER");
#endif

static int darwin_is_en_name(const uint8_t *name, int64_t len) {
    if (len < 3 || name[0] != 'e' || name[1] != 'n') {
        return 0;
    }
    for (int64_t i = 2; i < len; i++) {
        if (name[i] < '0' || name[i] > '9') {
            return 0;
        }
    }
    return 1;
}

static int32_t darwin_classify_physical(const uint8_t *name, int64_t len, uint32_t ifa_flags, uint32_t ifi_type) {
    if (!nw_validate_ifname(name, len)) {
        return PION_NETWATCH_E_INVALID_INPUT;
    }
    if (!darwin_is_en_name(name, len)) {
        return PION_NETWATCH_PHYSICAL_FALSE;
    }
    if ((ifa_flags & (PION_NETWATCH_IFF_LOOPBACK | PION_NETWATCH_IFF_POINTOPOINT)) != 0u) {
        return PION_NETWATCH_PHYSICAL_FALSE;
    }
    return ifi_type == NW_DARWIN_IFT_ETHER ? PION_NETWATCH_PHYSICAL_TRUE : PION_NETWATCH_PHYSICAL_FALSE;
}
#endif

#if (defined(PION_NW_LINUX) && !defined(__ANDROID__)) || (defined(PION_NETWATCH_TESTING) && !defined(PION_NW_WINDOWS))
static int32_t linux_is_physical_under(const char *sysfs_root, const uint8_t *name, int64_t len) {
    if (sysfs_root == NULL || sysfs_root[0] == '\0' || !nw_validate_ifname(name, len)) {
        return PION_NETWATCH_E_INVALID_INPUT;
    }
    if (access(sysfs_root, F_OK) != 0) {
        return PION_NETWATCH_PHYSICAL_UNKNOWN;
    }
    char path[512];
    int n = snprintf(path, sizeof(path), "%s/%.*s/device", sysfs_root, (int)len, (const char *)name);
    if (n <= 0 || (size_t)n >= sizeof(path)) {
        return PION_NETWATCH_E_INVALID_INPUT;
    }
    return access(path, F_OK) == 0 ? PION_NETWATCH_PHYSICAL_TRUE : PION_NETWATCH_PHYSICAL_FALSE;
}
#endif

static int32_t write_route_out(const nw_route *r, uint8_t *out, int64_t cap) {
    if (!r->present) {
        memset(out, 0, PION_NETWATCH_ROUTE_SIZE);
        return 0;
    }
    int32_t n = r->name_len;
    if ((int64_t)PION_NETWATCH_ROUTE_SIZE + n > cap) {
        n = (int32_t)(cap - PION_NETWATCH_ROUTE_SIZE);
    }
    write_route(out, r, n);
    memcpy(out + PION_NETWATCH_ROUTE_SIZE, r->name, (size_t)n);
    return 1;
}


// ---------------------------------------------------------------------------------------------
// Linux netlink change classifier (portable byte parser; netlink is host-endian)
// ---------------------------------------------------------------------------------------------

#define NW_NLMSG_HDRLEN   16
#define NW_NLMSG_ALIGN(n) (((size_t)(n) + 3u) & ~(size_t)3u)
#define NW_NL_AF_INET     2
#define NW_NL_AF_INET6    10
#define NW_NLMSG_ERROR    2
#define NW_NLMSG_DONE     3
#define NW_NL_RTM_NEWLINK    16
#define NW_NL_RTM_GETLINK    18
#define NW_NL_RTM_NEWADDR    20
#define NW_NL_RTM_DELADDR    21
#define NW_NL_RTM_GETADDR    22
#define NW_NL_RTM_NEWROUTE   24
#define NW_NL_RTM_DELROUTE   25
#define NW_NL_RTM_GETROUTE   26
#define NW_NL_RTM_NEWRULE    32
#define NW_NL_RTM_DELRULE    33
#define NW_IFA_ADDRESS    1
#define NW_IFA_LOCAL      2
#define NW_IFA_FLAGS      8
#define NW_IFLA_ADDRESS   1
#define NW_IFLA_IFNAME    3
#define NW_RTA_DST        1
#define NW_RTA_OIF        4
#define NW_RTA_GATEWAY    5
#define NW_RTA_TABLE      15
#define NW_RT_TABLE_MAIN  254
#define NW_RT_TABLE_LOCAL 255

// Finds attribute `type` in the rtattr list `p[0, n)`; returns its payload and length.
static const uint8_t *nl_attr(const uint8_t *p, size_t n, uint16_t type, size_t *out_len) {
    size_t off = 0;
    while (n - off >= 4) {
        uint16_t alen = rd16(p + off);
        uint16_t atype = (uint16_t)(rd16(p + off + 2) & 0x3fff);
        if (alen < 4 || alen > n - off) {
            return NULL;
        }
        if (atype == type) {
            *out_len = (size_t)alen - 4;
            return p + off + 4;
        }
        off += NW_NLMSG_ALIGN((size_t)alen);
        if (off > n) {
            return NULL;
        }
    }
    return NULL;
}

#define NW_CACHE_MAX 256

typedef struct nw_cache_ent {
    uint32_t index;
    uint32_t family;
    uint8_t ip[16];
} nw_cache_ent;

typedef struct nw_cache {
    int32_t len;
    nw_cache_ent ents[NW_CACHE_MAX];
} nw_cache;

static int cache_find(const nw_cache *c, uint32_t index, uint32_t family, const uint8_t *ip) {
    size_t n = family == 4 ? 4 : 16;
    for (int32_t i = 0; i < c->len; i++) {
        const nw_cache_ent *e = &c->ents[i];
        if (e->index == index && e->family == family && memcmp(e->ip, ip, n) == 0) {
            return i;
        }
    }
    return -1;
}

static void cache_insert(nw_cache *c, uint32_t index, uint32_t family, const uint8_t *ip) {
    if (c->len == NW_CACHE_MAX) {
        // Bounded (upstream keeps an unbounded map): forget everything; at worst a re-announced
        // address reports one extra change.
        c->len = 0;
    }
    nw_cache_ent *e = &c->ents[c->len++];
    memset(e, 0, sizeof(*e));
    e->index = index;
    e->family = family;
    memcpy(e->ip, ip, family == 4 ? 4 : 16);
}

static void cache_remove(nw_cache *c, int32_t i) {
    c->ents[i] = c->ents[c->len - 1];
    c->len--;
}

// `netmon::linux::process_messages`: returns 1 when a message is an interesting change.
static int32_t nl_classify(nw_cache *cache, const uint8_t *buf, size_t len) {
    int32_t changed = 0;
    size_t off = 0;
    while (len - off >= NW_NLMSG_HDRLEN) {
        uint32_t mlen = rd32(buf + off);
        if (mlen < NW_NLMSG_HDRLEN || mlen > len - off) {
            return changed ? 1 : PION_NETWATCH_E_PROTOCOL;
        }
        uint16_t type = rd16(buf + off + 4);
        const uint8_t *pl = buf + off + NW_NLMSG_HDRLEN;
        size_t plen = mlen - NW_NLMSG_HDRLEN;
        switch (type) {
        case NW_NL_RTM_NEWADDR:
        case NW_NL_RTM_DELADDR: {
            if (plen < 8) {
                break;
            }
            uint32_t fam = pl[0] == NW_NL_AF_INET ? 4u : (pl[0] == NW_NL_AF_INET6 ? 6u : 0u);
            uint32_t index = rd32(pl + 4);
            size_t alen = 0;
            const uint8_t *a = nl_attr(pl + 8, plen - 8, NW_IFA_ADDRESS, &alen);
            int have = a != NULL && fam != 0 && alen == (fam == 4 ? 4u : 16u);
            if (type == NW_NL_RTM_NEWADDR) {
                if (have && cache_find(cache, index, fam, a) < 0) {
                    cache_insert(cache, index, fam, a);
                    changed = 1;
                }
            } else {
                if (have) {
                    int32_t i = cache_find(cache, index, fam, a);
                    if (i >= 0) {
                        cache_remove(cache, i);
                    }
                }
                changed = 1;
            }
            break;
        }
        case NW_NL_RTM_NEWROUTE:
        case NW_NL_RTM_DELROUTE: {
            if (plen < 12) {
                changed = 1;
                break;
            }
            size_t tlen = 0;
            size_t dlen = 0;
            const uint8_t *t = nl_attr(pl + 12, plen - 12, NW_RTA_TABLE, &tlen);
            uint32_t table = (t != NULL && tlen >= 4) ? rd32(t) : pl[4];
            const uint8_t *d = nl_attr(pl + 12, plen - 12, NW_RTA_DST, &dlen);
            if (d != NULL && (table == NW_RT_TABLE_MAIN || table == NW_RT_TABLE_LOCAL)) {
                int fam = pl[0] == NW_NL_AF_INET ? 4 : (pl[0] == NW_NL_AF_INET6 ? 6 : 0);
                if (fam != 0 && dlen == (fam == 4 ? 4u : 16u) &&
                    (ip_is_multicast(fam, d) || ip_is_link_local(fam, d))) {
                    break;
                }
            }
            changed = 1;
            break;
        }
        case NW_NL_RTM_NEWRULE:
        case NW_NL_RTM_DELRULE:
            changed = 1;
            break;
        default:
            // NLMSG_ERROR / NLMSG_DONE / links and everything else: not a change.
            break;
        }
        size_t step = NW_NLMSG_ALIGN((size_t)mlen);
        if (step > len - off) {
            break;
        }
        off += step;
    }
    return changed;
}

// ---------------------------------------------------------------------------------------------
// BSD routing messages (portable address parser; native message layouts below)
// ---------------------------------------------------------------------------------------------

#define NW_RTAX_DST     0
#define NW_RTAX_GATEWAY 1
#define NW_RTAX_NETMASK 2
#define NW_RTAX_IFP     4
#define NW_RTAX_MAX     8
#define NW_RTA_IFP      0x10
#define NW_RT_AF_INET   2
#define NW_RT_AF_LINK   18
#if defined(PION_NW_ROUTE)
#define NW_RT_AF_INET6 AF_INET6
#else
#define NW_RT_AF_INET6 30 // Darwin
#endif
#define NW_SIZEOF_SOCKADDR_INET  16
#define NW_SIZEOF_SOCKADDR_INET6 28

enum { NW_RT_NONE = 0, NW_RT_LINK = 1, NW_RT_INET4 = 2, NW_RT_INET6 = 3, NW_RT_OTHER = 4 };

typedef struct nw_rtaddr {
    int32_t kind;
    int32_t index;  // link: interface index; other: address family
    uint8_t ip[16];
    uint32_t zone;
    int32_t name_len;
    char name[16];
    int32_t lladdr_len;
    uint8_t lladdr[12];
} nw_rtaddr;

static size_t rt_roundup(size_t l, size_t align) {
    if (l == 0) {
        return align;
    }
    return (l + align - 1) & ~(align - 1);
}

// `parse_inet_addr`: a sockaddr_in / sockaddr_in6 (KAME embedded scope ids are moved to `zone`).
static int rt_inet_addr(int af, const uint8_t *b, size_t len, nw_rtaddr *a) {
    memset(a, 0, sizeof(*a));
    if (af == NW_RT_AF_INET) {
        if (len < NW_SIZEOF_SOCKADDR_INET) {
            return PION_NETWATCH_E_PROTOCOL;
        }
        a->kind = NW_RT_INET4;
        memcpy(a->ip, b + 4, 4);
        return 0;
    }
    if (len < NW_SIZEOF_SOCKADDR_INET6) {
        return PION_NETWATCH_E_PROTOCOL;
    }
    a->kind = NW_RT_INET6;
    a->zone = rd32(b + 24);
    memcpy(a->ip, b + 8, 16);
    uint8_t *oc = a->ip;
    if ((oc[0] == 0xfe && (oc[1] & 0xc0) == 0x80) ||
        (oc[0] == 0xff && ((oc[1] & 0x0f) == 0x01 || (oc[1] & 0x0f) == 0x02))) {
        uint32_t id = ((uint32_t)oc[2] << 8) | oc[3];
        if (id != 0) {
            a->zone = id;
            oc[2] = 0;
            oc[3] = 0;
        }
    }
    return 0;
}

// `parse_kernel_inet_addr`: an address in BSD kernel form (also used as a filler on Darwin).
static int rt_kernel_inet_addr(const uint8_t *b, size_t len, size_t align, int darwin, nw_rtaddr *a, size_t *out_l) {
    memset(a, 0, sizeof(*a));
    size_t l = b[0];
    if (darwin) {
        if (l == 0 || len > rt_roundup(l, align)) {
            l = rt_roundup(l, align);
        }
    } else {
        l = rt_roundup(l, align);
    }
    if (len < l) {
        return PION_NETWATCH_E_PROTOCOL;
    }
    if (b[0] == NW_SIZEOF_SOCKADDR_INET6) {
        if (len < 24) {
            return PION_NETWATCH_E_PROTOCOL;
        }
        a->kind = NW_RT_INET6;
        memcpy(a->ip, b + 8, 16);
    } else if (b[0] == NW_SIZEOF_SOCKADDR_INET) {
        a->kind = NW_RT_INET4;
        memcpy(a->ip, b + 4, 4);
    } else {
        // BSD convention: AF_UNSPEC or an unknown family is IPv4.
        // sin_addr always starts at offset 4; a short (prefix-only) form carries fewer bytes,
        // e.g. a trailing Darwin `/24` mask {7, 0, 0, 0, 255, 255, 255}.
        a->kind = NW_RT_INET4;
        if (l > 4) {
            memcpy(a->ip, b + 4, l - 4 < 4 ? l - 4 : 4);
        } else {
            memcpy(a->ip, b + 1, l - 1);
        }
    }
    *out_l = b[0];
    return 0;
}

// `parse_link_addr`: a sockaddr_dl.
static int rt_link_addr(const uint8_t *b, size_t len, nw_rtaddr *a) {
    memset(a, 0, sizeof(*a));
    if (len < 8) {
        return PION_NETWATCH_E_PROTOCOL;
    }
    const uint8_t *k = b + 4;
    size_t klen = len - 4;
    size_t nlen = k[1] == 0xff ? 0 : k[1];
    size_t alen = k[2] == 0xff ? 0 : k[2];
    size_t slen = k[3] == 0xff ? 0 : k[3];
    if (klen < 4 + nlen + alen + slen) {
        return PION_NETWATCH_E_PROTOCOL;
    }
    a->kind = NW_RT_LINK;
    a->index = rd16(b + 2);
    size_t n = nlen < sizeof(a->name) ? nlen : sizeof(a->name);
    memcpy(a->name, k + 4, n);
    a->name_len = (int32_t)n;
    size_t m = alen < sizeof(a->lladdr) ? alen : sizeof(a->lladdr);
    memcpy(a->lladdr, k + 4 + nlen, m);
    a->lladdr_len = (int32_t)m;
    return 0;
}

// `parse_addrs`: fills `out[RTAX_*]` positionally for every bit set in `attrs`; returns a mask
// of the indices present, or a negative status.
static int32_t rt_parse_addrs(int32_t attrs, size_t align, int darwin, const uint8_t *b, size_t len, nw_rtaddr *out) {
    int32_t present = 0;
    for (int i = 0; i < NW_RTAX_MAX; i++) {
        out[i].kind = NW_RT_NONE;
    }
    for (int i = 0; i < NW_RTAX_MAX; i++) {
        if (len < rt_roundup(0, align)) {
            break;
        }
        if ((attrs & (1 << i)) == 0) {
            continue;
        }
        int fam = b[1];
        int rc;
        size_t adv;
        if (fam == NW_RT_AF_LINK) {
            rc = rt_link_addr(b, len, &out[i]);
            adv = rt_roundup(b[0], align);
        } else if (fam == NW_RT_AF_INET || fam == NW_RT_AF_INET6) {
            rc = rt_inet_addr(fam, b, len, &out[i]);
            adv = rt_roundup(b[0], align);
        } else {
            size_t l = 0;
            rc = rt_kernel_inet_addr(b, len, align, darwin, &out[i], &l);
            adv = rt_roundup(l, align);
            if (rc == 0 && len < adv) {
                adv = l;
            }
        }
        if (rc != 0) {
            return rc;
        }
        if (len < adv) {
            return PION_NETWATCH_E_PROTOCOL;
        }
        present |= 1 << i;
        b += adv;
        len -= adv;
    }
    return present;
}

int32_t pion_netwatch_route_parse_addrs(
    int32_t attrs,
    int32_t align,
    int32_t darwin,
    const uint8_t *data,
    int64_t len,
    uint8_t *out,
    int32_t max) {
    if ((align != 4 && align != 8) || len < 0 || (data == NULL && len > 0) || max < 0 || (out == NULL && max > 0)) {
        return PION_NETWATCH_E_INVALID_INPUT;
    }
    nw_rtaddr addrs[NW_RTAX_MAX];
    int32_t present = rt_parse_addrs(attrs, (size_t)align, darwin != 0, data, (size_t)len, addrs);
    if (present < 0) {
        return present;
    }
    int32_t n = 0;
    for (int i = 0; i < NW_RTAX_MAX; i++) {
        if ((present & (1 << i)) == 0) {
            continue;
        }
        if (n >= max) {
            return PION_NETWATCH_E_INVALID_INPUT;
        }
        uint8_t *p = out + (size_t)n * PION_NETWATCH_RTADDR_SIZE;
        const nw_rtaddr *a = &addrs[i];
        memset(p, 0, PION_NETWATCH_RTADDR_SIZE);
        put_le32(p, (uint32_t)a->kind);
        put_le32(p + 4, (uint32_t)a->index);
        memcpy(p + 8, a->ip, 16);
        put_le32(p + 24, a->zone);
        put_le32(p + 28, (uint32_t)a->name_len);
        memcpy(p + 32, a->name, 16);
        put_le32(p + 48, (uint32_t)a->lladdr_len);
        memcpy(p + 52, a->lladdr, 12);
        n++;
    }
    return n;
}

// `interfaces::is_interesting_interface`: Darwin/BSD hide AWDL, low-latency Wi-Fi and IPsec
// interfaces (trailing unit digits trimmed).
static int interesting_interface(const char *name, size_t n) {
#if defined(PION_NW_ROUTE)
    while (n > 0 && name[n - 1] >= '0' && name[n - 1] <= '9') {
        n--;
    }
    if ((n == 3 && memcmp(name, "llw", 3) == 0) || (n == 4 && memcmp(name, "awdl", 4) == 0) ||
        (n == 5 && memcmp(name, "ipsec", 5) == 0)) {
        return 0;
    }
#else
    (void)name;
    (void)n;
#endif
    return 1;
}

#if defined(PION_NW_ROUTE)

// Message layouts: Darwin's are fixed (and absent from the iOS SDK headers); the BSDs come from
// <net/route.h>. OpenBSD carries the header length in every message.
#if defined(PION_NW_APPLE)
#define NW_RTM_VERSION      5
#define NW_RTM_ADD          0x1
#define NW_RTM_MISS         0x7
#define NW_RTM_LOCK         0x8
#define NW_RTM_RESOLVE      0xb
#define NW_RTM_NEWADDR      0xc
#define NW_RTM_DELADDR      0xd
#define NW_RTM_IFINFO       0xe
#define NW_RTM_NEWMADDR     0xf
#define NW_RTM_DELMADDR     0x10
#define NW_RTM_IFINFO2      0x12
#define NW_RTM_NEWMADDR2    0x13
#define NW_RTM_GET2         0x14
#define NW_RTF_GATEWAY      0x2
#define NW_RTF_IFSCOPE      0x1000000
#define NW_NET_RT_DUMP      7 // NET_RT_DUMP2
#define NW_RT_ALIGN         4
#define NW_RT_DARWIN        1
#define NW_RTM_HDR          0x5c
#define NW_RTM_OFF_INDEX    4
#define NW_RTM_OFF_FLAGS    8
#define NW_RTM_OFF_ADDRS    12
#define NW_IFAM_HDR         0x14
#define NW_IFAM_OFF_ADDRS   4
#define NW_IFM_HDR          0x70
#define NW_IFM2_HDR         0xa0
#define NW_IFMAM_HDR        0x10
#define NW_IFMAM2_HDR       0x14
#else
#define NW_RTM_VERSION      RTM_VERSION
#define NW_RTM_MISS         RTM_MISS
#define NW_RTM_NEWADDR      RTM_NEWADDR
#define NW_RTM_DELADDR      RTM_DELADDR
#define NW_RTM_IFINFO       RTM_IFINFO
#define NW_RTF_GATEWAY      RTF_GATEWAY
#define NW_NET_RT_DUMP      NET_RT_DUMP
#if defined(__NetBSD__)
#define NW_RT_ALIGN         sizeof(uint64_t)
#else
#define NW_RT_ALIGN         sizeof(long)
#endif
#define NW_RT_DARWIN        0
#define NW_RTM_HDR          sizeof(struct rt_msghdr)
#define NW_RTM_OFF_INDEX    offsetof(struct rt_msghdr, rtm_index)
#define NW_RTM_OFF_FLAGS    offsetof(struct rt_msghdr, rtm_flags)
#define NW_RTM_OFF_ADDRS    offsetof(struct rt_msghdr, rtm_addrs)
#define NW_IFAM_HDR         sizeof(struct ifa_msghdr)
#define NW_IFAM_OFF_ADDRS   offsetof(struct ifa_msghdr, ifam_addrs)
#endif

enum { NW_MSG_SKIP = 0, NW_MSG_ROUTE, NW_MSG_IFACE, NW_MSG_IFADDR, NW_MSG_IFMADDR };

// Maps a message type to its kind and header size (`probe_routing_stack` wire formats).
static int rt_wire(const uint8_t *m, size_t l, size_t *body_off) {
    int type = m[3];
#if defined(PION_NW_APPLE)
    (void)l;
    if ((type >= NW_RTM_ADD && type <= NW_RTM_LOCK) || type == NW_RTM_RESOLVE || type == NW_RTM_GET2) {
        *body_off = NW_RTM_HDR;
        return NW_MSG_ROUTE;
    }
    switch (type) {
    case NW_RTM_NEWADDR:
    case NW_RTM_DELADDR:
        *body_off = NW_IFAM_HDR;
        return NW_MSG_IFADDR;
    case NW_RTM_IFINFO:
        *body_off = NW_IFM_HDR;
        return NW_MSG_IFACE;
    case NW_RTM_IFINFO2:
        *body_off = NW_IFM2_HDR;
        return NW_MSG_IFACE;
    case NW_RTM_NEWMADDR:
    case NW_RTM_DELMADDR:
        *body_off = NW_IFMAM_HDR;
        return NW_MSG_IFMADDR;
    case NW_RTM_NEWMADDR2:
        *body_off = NW_IFMAM2_HDR;
        return NW_MSG_IFMADDR;
    default:
        return NW_MSG_SKIP;
    }
#else
    int kind;
    switch (type) {
    case RTM_ADD:
    case RTM_DELETE:
    case RTM_CHANGE:
    case RTM_GET:
    case RTM_LOSING:
    case RTM_REDIRECT:
    case RTM_MISS:
#if defined(RTM_LOCK)
    case RTM_LOCK:
#endif
#if defined(RTM_RESOLVE)
    case RTM_RESOLVE:
#endif
        kind = NW_MSG_ROUTE;
        *body_off = sizeof(struct rt_msghdr);
        break;
    case RTM_NEWADDR:
    case RTM_DELADDR:
        kind = NW_MSG_IFADDR;
        *body_off = sizeof(struct ifa_msghdr);
        break;
    case RTM_IFINFO:
        kind = NW_MSG_IFACE;
        *body_off = sizeof(struct if_msghdr);
        break;
#if defined(RTM_NEWMADDR) && defined(RTM_DELMADDR)
    case RTM_NEWMADDR:
    case RTM_DELMADDR:
        kind = NW_MSG_IFMADDR;
        *body_off = sizeof(struct ifma_msghdr);
        break;
#endif
    default:
        return NW_MSG_SKIP;
    }
#if defined(__OpenBSD__)
    // Every OpenBSD message carries its header length; it must cover the fixed header we read.
    if (l < offsetof(struct rt_msghdr, rtm_hdrlen) + 2) {
        return PION_NETWATCH_E_PROTOCOL;
    }
    size_t min = *body_off;
    *body_off = rd16(m + offsetof(struct rt_msghdr, rtm_hdrlen));
    if (*body_off < min) {
        return PION_NETWATCH_E_PROTOCOL;
    }
#else
    (void)l;
#endif
    return kind;
#endif
}

#if defined(PION_NW_APPLE)
#define NW_MSG_ADDRS_OFF(kind) ((kind) == NW_MSG_ROUTE ? (size_t)NW_RTM_OFF_ADDRS : (size_t)4)
#else
static size_t nw_msg_addrs_off(int kind) {
    switch (kind) {
    case NW_MSG_ROUTE:
        return offsetof(struct rt_msghdr, rtm_addrs);
    case NW_MSG_IFADDR:
        return offsetof(struct ifa_msghdr, ifam_addrs);
    case NW_MSG_IFACE:
        return offsetof(struct if_msghdr, ifm_addrs);
#if defined(RTM_NEWMADDR) && defined(RTM_DELMADDR)
    case NW_MSG_IFMADDR:
        return offsetof(struct ifma_msghdr, ifmam_addrs);
#endif
    default:
        return 4;
    }
}
#define NW_MSG_ADDRS_OFF(kind) nw_msg_addrs_off(kind)
#endif

// Parses one message. Returns its kind (NW_MSG_SKIP for skipped messages) or a negative status.
static int rt_parse_msg(const uint8_t *m, size_t l, nw_rtaddr *addrs, int32_t *present) {
    *present = 0;
    if (m[2] != NW_RTM_VERSION) {
        return NW_MSG_SKIP;
    }
    size_t body = 0;
    int kind = rt_wire(m, l, &body);
    if (kind <= NW_MSG_SKIP) {
        return kind;
    }
    size_t aoff = NW_MSG_ADDRS_OFF(kind);
    if (l < body || l < aoff + 4) {
        return PION_NETWATCH_E_PROTOCOL;
    }
    int32_t attrs = (int32_t)rd32(m + aoff);
    if (kind == NW_MSG_IFACE) {
        if ((attrs & NW_RTA_IFP) == 0) {
            return NW_MSG_SKIP;
        }
        int rc = rt_link_addr(m + body, l - body, &addrs[NW_RTAX_IFP]);
        if (rc != 0) {
            return rc;
        }
        *present = 1 << NW_RTAX_IFP;
        return kind;
    }
    int32_t p = rt_parse_addrs(attrs, NW_RT_ALIGN, NW_RT_DARWIN, m + body, l - body, addrs);
    if (p < 0) {
        return p;
    }
    *present = p;
    return kind;
}

// `netmon::bsd::is_interesting_message` over one buffer of routing messages (`parse_rib`: any
// malformed message invalidates the whole buffer, which then reports no change).
static int32_t rt_classify(const uint8_t *b, size_t len) {
    int32_t interesting = 0;
    while (len > 4) {
        size_t l = rd16(b);
        if (l < 4 || len < l) {
            return PION_NETWATCH_E_PROTOCOL;
        }
        nw_rtaddr addrs[NW_RTAX_MAX];
        int32_t present = 0;
        int kind = rt_parse_msg(b, l, addrs, &present);
        if (kind < 0) {
            return kind;
        }
        switch (kind) {
        case NW_MSG_IFMADDR:
            interesting = 1;
            break;
        case NW_MSG_IFADDR: {
            const nw_rtaddr *ifp = &addrs[NW_RTAX_IFP];
            if ((present & (1 << NW_RTAX_IFP)) && ifp->kind == NW_RT_LINK && ifp->name_len > 0 &&
                !interesting_interface(ifp->name, (size_t)ifp->name_len)) {
                break;
            }
            interesting = 1;
            break;
        }
        case NW_MSG_ROUTE: {
            // RTM_MISS is not a route change and fires often on dual-stack hosts without IPv6.
            if (b[3] == NW_RTM_MISS) {
                break;
            }
            const nw_rtaddr *dst = &addrs[NW_RTAX_DST];
            if ((present & (1 << NW_RTAX_DST)) &&
                ((dst->kind == NW_RT_INET4 && ip_is_link_local(4, dst->ip)) ||
                 (dst->kind == NW_RT_INET6 && ip_is_link_local(6, dst->ip)))) {
                break;
            }
            interesting = 1;
            break;
        }
        default:
            break;
        }
        b += l;
        len -= l;
    }
    return interesting;
}

// `fetch_rib`: sysctl(CTL_NET, PF_ROUTE, 0, AF_UNSPEC, NET_RT_DUMP[2], 0), retried when the table
// grows between the size probe and the copy. Returns a malloc'd buffer (free it) or NULL.
static uint8_t *fetch_rib(size_t *out_len, int32_t *status) {
    int mib[6] = {CTL_NET, PF_ROUTE, 0, AF_UNSPEC, NW_NET_RT_DUMP, 0};
    for (int round = 1;; round++) {
        size_t n = 0;
        if (sysctl(mib, 6, NULL, &n, NULL, 0) != 0) {
            *status = errno_status();
            return NULL;
        }
        if (n == 0) {
            *out_len = 0;
            *status = 0;
            return NULL;
        }
        n += n / 8;
        uint8_t *b = (uint8_t *)malloc(n);
        if (b == NULL) {
            *status = PION_NETWATCH_E_NOMEM;
            return NULL;
        }
        if (sysctl(mib, 6, b, &n, NULL, 0) != 0) {
            int e = errno;
            free(b);
            if (e == ENOMEM && round < 3) {
                continue;
            }
            *status = os_status(e);
            return NULL;
        }
        *out_len = n;
        *status = 0;
        return b;
    }
}

// `default_route_interface_index` + `likely_home_router` over the routing table dump.
// Scans a routing table dump for the default route. A malformed message makes the whole table
// unusable (upstream `parse_rib`): no default route.
static void rt_find_default(const uint8_t *rib, size_t len, nw_route *r) {
    memset(r, 0, sizeof(*r));
    const uint8_t *b = rib;
    size_t left = len;
    int32_t rc = 0;
    while (left > 4) {
        size_t l = rd16(b);
        if (l < 4 || left < l) {
            rc = PION_NETWATCH_E_PROTOCOL;
            break;
        }
        nw_rtaddr addrs[NW_RTAX_MAX];
        int32_t present = 0;
        int kind = rt_parse_msg(b, l, addrs, &present);
        if (kind < 0) {
            rc = kind;
            break;
        }
        if (kind == NW_MSG_ROUTE && !r->present) {
            uint32_t flags = rd32(b + NW_RTM_OFF_FLAGS);
            int need = (1 << NW_RTAX_DST) | (1 << NW_RTAX_GATEWAY) | (1 << NW_RTAX_NETMASK);
            int is_default = (flags & NW_RTF_GATEWAY) != 0 && (present & need) == need;
#if defined(PION_NW_APPLE)
            if (flags & NW_RTF_IFSCOPE) {
                is_default = 0;
            }
#endif
            if (is_default) {
                const nw_rtaddr *dst = &addrs[NW_RTAX_DST];
                const nw_rtaddr *mask = &addrs[NW_RTAX_NETMASK];
                is_default = (dst->kind == NW_RT_INET4 && mask->kind == NW_RT_INET4 && zero_bytes(dst->ip, 4) &&
                              zero_bytes(mask->ip, 4)) ||
                             (dst->kind == NW_RT_INET6 && zero_bytes(dst->ip, 16) &&
                              ((mask->kind == NW_RT_INET6 && zero_bytes(mask->ip, 16)) ||
                               (mask->kind == NW_RT_INET4 && zero_bytes(mask->ip, 4))));
            }
            if (is_default) {
                r->present = 1;
                r->index = rd16(b + NW_RTM_OFF_INDEX);
                const nw_rtaddr *gw = &addrs[NW_RTAX_GATEWAY];
                if (gw->kind == NW_RT_INET4) {
                    r->gw_family = 4;
                    memcpy(r->gw, gw->ip, 4);
                } else if (gw->kind == NW_RT_INET6) {
                    r->gw_family = 6;
                    memcpy(r->gw, gw->ip, 16);
                    r->gw_scope = gw->zone;
                }
            }
        }
        b += l;
        left -= l;
    }
    if (rc != 0) {
        memset(r, 0, sizeof(*r));
    }
}

static int32_t rt_default_route(nw_route *r) {
    memset(r, 0, sizeof(*r));
    size_t len = 0;
    int32_t status = 0;
    uint8_t *rib = fetch_rib(&len, &status);
    if (rib == NULL) {
        return status;
    }
    rt_find_default(rib, len, r);
    free(rib);
    return 0;
}

// --- getifaddrs snapshot -----------------------------------------------------------------------

#if defined(PION_NW_APPLE)
// <netinet6/in6_var.h> is not in the iOS SDK: Darwin's `struct in6_ifreq` is 288 bytes.
struct nw_in6_ifreq {
    char ifr_name[IFNAMSIZ];
    union {
        struct sockaddr_in6 ifru_addr;
        int ifru_flags6;
        uint8_t ifru_pad[288 - IFNAMSIZ];
    } ifr_ifru;
};
_Static_assert(sizeof(struct nw_in6_ifreq) == 288, "Darwin in6_ifreq layout");
#define NW_SIOCGIFAFLAG_IN6   _IOWR('i', 73, struct nw_in6_ifreq)
#define NW_IN6_IFF_TENTATIVE  0x0002
#define NW_IN6_IFF_DUPLICATED 0x0004
#define NW_IN6_IFF_DEPRECATED 0x0010
#define NW_IN6_IFF_TEMPORARY  0x0080
typedef struct nw_in6_ifreq nw_in6_ifreq_t;
#else
typedef struct in6_ifreq nw_in6_ifreq_t;
#define NW_SIOCGIFAFLAG_IN6   SIOCGIFAFLAG_IN6
#define NW_IN6_IFF_TENTATIVE  IN6_IFF_TENTATIVE
#define NW_IN6_IFF_DUPLICATED IN6_IFF_DUPLICATED
#define NW_IN6_IFF_DEPRECATED IN6_IFF_DEPRECATED
#if defined(IN6_IFF_TEMPORARY)
#define NW_IN6_IFF_TEMPORARY IN6_IFF_TEMPORARY
#elif defined(IN6_IFF_PRIVACY)
#define NW_IN6_IFF_TEMPORARY IN6_IFF_PRIVACY
#else
#define NW_IN6_IFF_TEMPORARY 0
#endif
#endif

static uint32_t v6_addr_flags(int fd, const char *name, const struct sockaddr_in6 *sin6) {
    if (fd < 0) {
        return 0;
    }
    nw_in6_ifreq_t req;
    memset(&req, 0, sizeof(req));
    size_t n = strlen(name);
    if (n >= sizeof(req.ifr_name)) {
        return 0;
    }
    memcpy(req.ifr_name, name, n);
    memcpy(&req.ifr_ifru.ifru_addr, sin6, sizeof(*sin6));
    if (ioctl(fd, NW_SIOCGIFAFLAG_IN6, &req) != 0) {
        return 0;
    }
    int f = req.ifr_ifru.ifru_flags6;
    uint32_t out = 0;
    if (f & NW_IN6_IFF_DEPRECATED) {
        out |= PION_NETWATCH_V6_DEPRECATED;
    }
    if (NW_IN6_IFF_TEMPORARY != 0 && (f & NW_IN6_IFF_TEMPORARY)) {
        out |= PION_NETWATCH_V6_TEMPORARY;
    }
    if (f & NW_IN6_IFF_TENTATIVE) {
        out |= PION_NETWATCH_V6_TENTATIVE;
    }
    if (f & NW_IN6_IFF_DUPLICATED) {
        out |= PION_NETWATCH_V6_DUPLICATED;
    }
    return out;
}

static int prefix_from_mask(const uint8_t *m, size_t n) {
    int bits = 0;
    for (size_t i = 0; i < n; i++) {
        uint8_t b = m[i];
        if (b == 0xff) {
            bits += 8;
            continue;
        }
        while (b & 0x80) {
            bits++;
            b = (uint8_t)(b << 1);
        }
        break;
    }
    return bits;
}

static int32_t find_iface(nw_list *l, const char *name) {
    for (int32_t i = 0; i < l->nifs; i++) {
        if (strcmp(l->ifs[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static void mask_bytes(const struct sockaddr *m, size_t off, size_t n, uint8_t *out) {
    memset(out, 0, n);
    if (m == NULL) {
        return;
    }
    size_t sl = ((const uint8_t *)m)[0];
    for (size_t i = 0; i < n; i++) {
        if (off + i < sl) {
            out[i] = ((const uint8_t *)m)[off + i];
        }
    }
}

static int32_t collect_interfaces(nw_list *l, int detailed) {
#if !(defined(PION_NW_APPLE) && !TARGET_OS_IPHONE)
    (void)detailed;
#endif
    struct ifaddrs *head = NULL;
    if (getifaddrs(&head) != 0) {
        return errno_status();
    }
    int fd6 = socket(AF_INET6, SOCK_DGRAM, 0);
    if (fd6 >= 0) {
        (void)fcntl(fd6, F_SETFD, FD_CLOEXEC);
    }
    int32_t rc = 0;
    for (struct ifaddrs *it = head; it != NULL && rc == 0; it = it->ifa_next) {
        if (it->ifa_name == NULL) {
            continue;
        }
        int32_t pos = find_iface(l, it->ifa_name);
        if (pos < 0) {
            nw_iface *f = list_add_iface(l);
            if (f == NULL) {
                rc = PION_NETWATCH_E_NOMEM;
                break;
            }
            set_name(f, it->ifa_name, strlen(it->ifa_name));
            f->flags = it->ifa_flags;
            pos = l->nifs - 1;
        }
        const struct sockaddr *sa = it->ifa_addr;
        if (sa == NULL) {
            continue;
        }
        if (sa->sa_family == AF_LINK) {
            const struct sockaddr_dl *dl = (const struct sockaddr_dl *)(const void *)sa;
            nw_iface *f = &l->ifs[pos];
            f->index = dl->sdl_index;
            f->ipv4_index = f->index;
            f->ipv6_index = f->index;
            f->flags = it->ifa_flags;
#if defined(PION_NW_APPLE) && !TARGET_OS_IPHONE
            if (detailed) {
                uint32_t nw_f = 0;
                if (it->ifa_flags & IFF_LOOPBACK) {
                    nw_f |= PION_NETWATCH_IFF_LOOPBACK;
                }
                if (it->ifa_flags & IFF_POINTOPOINT) {
                    nw_f |= PION_NETWATCH_IFF_POINTOPOINT;
                }
                uint32_t itype =
                    it->ifa_data != NULL ? (uint32_t)((const struct if_data *)it->ifa_data)->ifi_type : 0u;
                f->is_physical = darwin_classify_physical((const uint8_t *)f->name, f->name_len, nw_f, itype);
            }
#endif
            if (dl->sdl_alen == 6) {
                const uint8_t *mac = (const uint8_t *)LLADDR(dl);
                if (!zero_bytes(mac, 6)) {
                    memcpy(f->mac, mac, 6);
                    f->has_mac = 1;
                }
            }
        } else if (sa->sa_family == AF_INET) {
            nw_addr *a = list_add_addr(l);
            if (a == NULL) {
                rc = PION_NETWATCH_E_NOMEM;
                break;
            }
            const struct sockaddr_in *sin = (const struct sockaddr_in *)(const void *)sa;
            a->owner = pos;
            a->family = 4;
            memcpy(a->ip, &sin->sin_addr, 4);
            uint8_t m[4];
            mask_bytes(it->ifa_netmask, offsetof(struct sockaddr_in, sin_addr), 4, m);
            a->prefix = prefix_from_mask(m, 4);
        } else if (sa->sa_family == AF_INET6) {
            nw_addr *a = list_add_addr(l);
            if (a == NULL) {
                rc = PION_NETWATCH_E_NOMEM;
                break;
            }
            const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)(const void *)sa;
            a->owner = pos;
            a->family = 6;
            memcpy(a->ip, &sin6->sin6_addr, 16);
            a->scope = sin6->sin6_scope_id;
            uint8_t m[16];
            mask_bytes(it->ifa_netmask, offsetof(struct sockaddr_in6, sin6_addr), 16, m);
            a->prefix = prefix_from_mask(m, 16);
            a->flags6 = v6_addr_flags(fd6, it->ifa_name, sin6);
        }
    }
    if (fd6 >= 0) {
        close(fd6);
    }
    freeifaddrs(head);
    if (rc == 0) {
        // An interface without an AF_LINK entry (rare) still needs its index.
        for (int32_t i = 0; i < l->nifs; i++) {
            if (l->ifs[i].index == 0) {
                l->ifs[i].index = if_nametoindex(l->ifs[i].name);
            }
            l->ifs[i].ipv4_index = l->ifs[i].index;
            l->ifs[i].ipv6_index = l->ifs[i].index;
        }
    }
    return rc;
}

static int32_t platform_snapshot(nw_list *l, nw_route *r, int detailed) {
    int32_t rc = collect_interfaces(l, detailed);
    if (rc != 0) {
        return rc;
    }
    rc = rt_default_route(r);
    if (rc != 0) {
        // The interface list is still useful without a routing table.
        memset(r, 0, sizeof(*r));
    }
    return 0;
}

static int32_t platform_default_route(nw_route *r) {
    int32_t rc = rt_default_route(r);
    if (rc != 0) {
        return rc;
    }
    if (r->present) {
        char name[IF_NAMESIZE + 1];
        memset(name, 0, sizeof(name));
        if (if_indextoname(r->index, name) == NULL) {
            // Gone between the dump and the lookup: report no default route (upstream finds the
            // index in a fresh interface list).
            memset(r, 0, sizeof(*r));
            return 0;
        }
        size_t n = strlen(name);
        memcpy(r->name, name, n);
        r->name_len = (int32_t)n;
    }
    return 0;
}

#endif // PION_NW_ROUTE

// ---------------------------------------------------------------------------------------------
// Linux: netlink snapshot and default route
// ---------------------------------------------------------------------------------------------

#if defined(PION_NW_LINUX)

#define NW_NL_BUF (64 * 1024)

typedef int (*nl_cb)(void *ctx, uint16_t type, const uint8_t *pl, size_t plen);

static int nl_socket(int nonblock) {
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | (nonblock ? SOCK_NONBLOCK : 0), NETLINK_ROUTE);
    return fd;
}

static int32_t nl_send(int fd, uint16_t type, uint16_t flags, uint32_t seq, const void *body, size_t blen) {
    uint8_t req[64];
    memset(req, 0, sizeof(req));
    struct nlmsghdr *h = (struct nlmsghdr *)(void *)req;
    h->nlmsg_len = (uint32_t)(NLMSG_HDRLEN + blen);
    h->nlmsg_type = type;
    h->nlmsg_flags = (uint16_t)(NLM_F_REQUEST | flags);
    h->nlmsg_seq = seq;
    memcpy(req + NLMSG_HDRLEN, body, blen);
    struct sockaddr_nl kernel;
    memset(&kernel, 0, sizeof(kernel));
    kernel.nl_family = AF_NETLINK;
    for (;;) {
        ssize_t n = sendto(fd, req, h->nlmsg_len, 0, (struct sockaddr *)&kernel, sizeof(kernel));
        if (n >= 0) {
            return 0;
        }
        if (errno != EINTR) {
            return errno_status();
        }
    }
}

// Reads the reply to request `seq` until NLMSG_DONE (dumps) or the first non-multipart message.
static int32_t nl_recv(int fd, uint32_t seq, uint8_t *buf, nl_cb cb, void *ctx) {
    for (;;) {
        ssize_t n = recv(fd, buf, NW_NL_BUF, MSG_TRUNC);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return errno_status();
        }
        if (n == 0 || (size_t)n > NW_NL_BUF) {
            return PION_NETWATCH_E_PROTOCOL;
        }
        size_t len = (size_t)n;
        size_t off = 0;
        int done = 0;
        while (len - off >= NW_NLMSG_HDRLEN) {
            uint32_t mlen = rd32(buf + off);
            if (mlen < NW_NLMSG_HDRLEN || mlen > len - off) {
                return PION_NETWATCH_E_PROTOCOL;
            }
            uint16_t type = rd16(buf + off + 4);
            uint16_t flags = rd16(buf + off + 6);
            uint32_t mseq = rd32(buf + off + 8);
            const uint8_t *pl = buf + off + NW_NLMSG_HDRLEN;
            size_t plen = mlen - NW_NLMSG_HDRLEN;
            if (mseq == seq) {
                if (type == NW_NLMSG_DONE) {
                    done = 1;
                } else if (type == NW_NLMSG_ERROR) {
                    int32_t err = plen >= 4 ? (int32_t)rd32(pl) : -EPROTO;
                    if (err == 0) {
                        done = 1;
                    } else {
                        return os_status(-(long)err);
                    }
                } else {
                    int rc = cb(ctx, type, pl, plen);
                    if (rc != 0) {
                        return rc;
                    }
                    if ((flags & NLM_F_MULTI) == 0) {
                        done = 1;
                    }
                }
            }
            off += NW_NLMSG_ALIGN((size_t)mlen);
            if (off > len) {
                break;
            }
        }
        if (done) {
            return 0;
        }
    }
}

static int nl_link_cb(void *ctx, uint16_t type, const uint8_t *pl, size_t plen) {
    nw_list *l = (nw_list *)ctx;
    if (type != NW_NL_RTM_NEWLINK || plen < 16) {
        return 0;
    }
    size_t nlen = 0;
    const uint8_t *name = nl_attr(pl + 16, plen - 16, NW_IFLA_IFNAME, &nlen);
    if (name == NULL || nlen == 0) {
        return 0;
    }
    nw_iface *f = list_add_iface(l);
    if (f == NULL) {
        return PION_NETWATCH_E_NOMEM;
    }
    f->index = rd32(pl + 4);
    f->ipv4_index = f->index;
    f->ipv6_index = f->index;
    f->flags = rd32(pl + 8);
    set_name(f, (const char *)name, nlen);
    size_t alen = 0;
    const uint8_t *mac = nl_attr(pl + 16, plen - 16, NW_IFLA_ADDRESS, &alen);
    if (mac != NULL && alen == 6 && !zero_bytes(mac, 6)) {
        memcpy(f->mac, mac, 6);
        f->has_mac = 1;
    }
    return 0;
}

static int nl_addr_cb(void *ctx, uint16_t type, const uint8_t *pl, size_t plen) {
    nw_list *l = (nw_list *)ctx;
    if (type != NW_NL_RTM_NEWADDR || plen < 8) {
        return 0;
    }
    int fam = pl[0] == NW_NL_AF_INET ? 4 : (pl[0] == NW_NL_AF_INET6 ? 6 : 0);
    if (fam == 0) {
        return 0;
    }
    size_t want = fam == 4 ? 4 : 16;
    size_t alen = 0;
    // glibc `getifaddrs`: IFA_LOCAL when present (the peer is in IFA_ADDRESS on point-to-point).
    const uint8_t *a = nl_attr(pl + 8, plen - 8, NW_IFA_LOCAL, &alen);
    if (a == NULL || alen != want) {
        a = nl_attr(pl + 8, plen - 8, NW_IFA_ADDRESS, &alen);
    }
    if (a == NULL || alen != want) {
        return 0;
    }
    nw_addr *x = list_add_addr(l);
    if (x == NULL) {
        return PION_NETWATCH_E_NOMEM;
    }
    x->ifindex = rd32(pl + 4);
    x->family = fam;
    x->prefix = pl[1];
    memcpy(x->ip, a, want);
    if (fam == 6) {
        uint32_t f = pl[2];
        size_t flen = 0;
        const uint8_t *fa = nl_attr(pl + 8, plen - 8, NW_IFA_FLAGS, &flen);
        if (fa != NULL && flen >= 4) {
            f = rd32(fa);
        }
        if (f & IFA_F_DEPRECATED) {
            x->flags6 |= PION_NETWATCH_V6_DEPRECATED;
        }
        if (f & IFA_F_TEMPORARY) {
            x->flags6 |= PION_NETWATCH_V6_TEMPORARY;
        }
        if (f & IFA_F_TENTATIVE) {
            x->flags6 |= PION_NETWATCH_V6_TENTATIVE;
        }
        if (f & IFA_F_DADFAILED) {
            x->flags6 |= PION_NETWATCH_V6_DUPLICATED;
        }
        if (f & IFA_F_PERMANENT) {
            x->flags6 |= PION_NETWATCH_V6_PERMANENT;
        }
        // glibc sets sin6_scope_id to the interface index for link-local addresses only.
        if (ip_is_link_local(6, x->ip)) {
            x->scope = x->ifindex;
        }
    }
    return 0;
}

typedef struct nl_route_ctx {
    nw_route main_v4;   // first main-table IPv4 default (what /proc/net/route lists)
    nw_route gw;        // first default route with a gateway
} nl_route_ctx;

static int nl_route_cb(void *ctx, uint16_t type, const uint8_t *pl, size_t plen) {
    nl_route_ctx *c = (nl_route_ctx *)ctx;
    if (type != NW_NL_RTM_NEWROUTE || plen < 12) {
        return 0;
    }
    int fam = pl[0] == NW_NL_AF_INET ? 4 : (pl[0] == NW_NL_AF_INET6 ? 6 : 0);
    // Default routes only: /0 destination, no source prefix, unicast.
    if (fam == 0 || pl[1] != 0 || pl[2] != 0 || pl[7] != RTN_UNICAST) {
        return 0;
    }
    const uint8_t *attrs = pl + 12;
    size_t alen = plen - 12;
    size_t n = 0;
    const uint8_t *oif = nl_attr(attrs, alen, NW_RTA_OIF, &n);
    uint32_t index = (oif != NULL && n >= 4) ? rd32(oif) : 0;
    if (index == 0) {
        return 0;
    }
    const uint8_t *t = nl_attr(attrs, alen, NW_RTA_TABLE, &n);
    uint32_t table = (t != NULL && n >= 4) ? rd32(t) : pl[4];
    size_t glen = 0;
    const uint8_t *gw = nl_attr(attrs, alen, NW_RTA_GATEWAY, &glen);
    int has_gw = gw != NULL && glen == (fam == 4 ? 4u : 16u);
    nw_route r;
    memset(&r, 0, sizeof(r));
    r.present = 1;
    r.index = index;
    if (has_gw) {
        r.gw_family = fam;
        memcpy(r.gw, gw, glen);
        if (fam == 6 && ip_is_link_local(6, r.gw)) {
            r.gw_scope = index;
        }
    }
    if (fam == 4 && table == NW_RT_TABLE_MAIN && !c->main_v4.present) {
        c->main_v4 = r;
    }
    if (has_gw && !c->gw.present) {
        c->gw = r;
    }
    return 0;
}

static int32_t nl_dump_routes(int fd, uint8_t *buf, uint32_t *seq, nw_route *out) {
    memset(out, 0, sizeof(*out));
    nl_route_ctx c;
    for (int pass = 0; pass < 2; pass++) {
        memset(&c, 0, sizeof(c));
        uint8_t rtm[12];
        memset(rtm, 0, sizeof(rtm));
        rtm[0] = pass == 0 ? NW_NL_AF_INET : NW_NL_AF_INET6;
        uint32_t s = ++*seq;
        int32_t rc = nl_send(fd, NW_NL_RTM_GETROUTE, NLM_F_DUMP, s, rtm, sizeof(rtm));
        if (rc == 0) {
            rc = nl_recv(fd, s, buf, nl_route_cb, &c);
        }
        if (rc != 0) {
            return rc;
        }
        if (pass == 0 && c.main_v4.present) {
            *out = c.main_v4;
            return 0;
        }
        if (c.gw.present) {
            *out = c.gw;
            return 0;
        }
    }
    return 0;
}

typedef struct nl_name_ctx {
    nw_route *r;
} nl_name_ctx;

static int nl_name_cb(void *ctx, uint16_t type, const uint8_t *pl, size_t plen) {
    nw_route *r = ((nl_name_ctx *)ctx)->r;
    if (type != NW_NL_RTM_NEWLINK || plen < 16) {
        return 0;
    }
    size_t n = 0;
    const uint8_t *name = nl_attr(pl + 16, plen - 16, NW_IFLA_IFNAME, &n);
    if (name != NULL) {
        while (n > 0 && name[n - 1] == '\0') {
            n--;
        }
        if (n >= sizeof(r->name)) {
            n = sizeof(r->name) - 1;
        }
        memcpy(r->name, name, n);
        r->name_len = (int32_t)n;
    }
    return 0;
}

static int32_t platform_snapshot(nw_list *l, nw_route *r, int detailed) {
#if defined(__ANDROID__)
    (void)detailed;
#endif
    int fd = nl_socket(0);
    if (fd < 0) {
        return errno_status();
    }
    uint8_t *buf = (uint8_t *)malloc(NW_NL_BUF);
    if (buf == NULL) {
        close(fd);
        return PION_NETWATCH_E_NOMEM;
    }
    uint32_t seq = 0;
    uint8_t ifi[16];
    memset(ifi, 0, sizeof(ifi));
    int32_t rc = nl_send(fd, NW_NL_RTM_GETLINK, NLM_F_DUMP, ++seq, ifi, sizeof(ifi));
    if (rc == 0) {
        rc = nl_recv(fd, seq, buf, nl_link_cb, l);
    }
    if (rc == 0) {
        uint8_t ifa[8];
        memset(ifa, 0, sizeof(ifa));
        rc = nl_send(fd, NW_NL_RTM_GETADDR, NLM_F_DUMP, ++seq, ifa, sizeof(ifa));
        if (rc == 0) {
            rc = nl_recv(fd, seq, buf, nl_addr_cb, l);
        }
    }
    if (rc == 0 && nl_dump_routes(fd, buf, &seq, r) != 0) {
        memset(r, 0, sizeof(*r));
    }
    free(buf);
    close(fd);
#if !defined(__ANDROID__)
    if (rc == 0 && detailed) {
        for (int32_t i = 0; i < l->nifs; i++) {
            l->ifs[i].is_physical =
                linux_is_physical_under("/sys/class/net", (const uint8_t *)l->ifs[i].name, l->ifs[i].name_len);
        }
    }
#endif
    return rc;
}

static int32_t platform_default_route(nw_route *r) {
    int fd = nl_socket(0);
    if (fd < 0) {
        return errno_status();
    }
    uint8_t *buf = (uint8_t *)malloc(NW_NL_BUF);
    if (buf == NULL) {
        close(fd);
        return PION_NETWATCH_E_NOMEM;
    }
    uint32_t seq = 0;
    int32_t rc = nl_dump_routes(fd, buf, &seq, r);
    if (rc == 0 && r->present) {
        // `iface_by_index`: RTM_GETLINK for the route's output interface.
        uint8_t ifi[16];
        memset(ifi, 0, sizeof(ifi));
        uint32_t idx = r->index;
        memcpy(ifi + 4, &idx, 4);
        nl_name_ctx c = {r};
        rc = nl_send(fd, NW_NL_RTM_GETLINK, 0, ++seq, ifi, sizeof(ifi));
        if (rc == 0) {
            rc = nl_recv(fd, seq, buf, nl_name_cb, &c);
        }
        if (rc != 0 || r->name_len == 0) {
            // The interface vanished since the route dump.
            memset(r, 0, sizeof(*r));
            rc = 0;
        }
    }
    free(buf);
    close(fd);
    return rc;
}

#endif // PION_NW_LINUX

// ---------------------------------------------------------------------------------------------
// Windows: IP Helper snapshot and default route
// ---------------------------------------------------------------------------------------------

#if defined(PION_NW_WINDOWS)

static int32_t win_status(DWORD e) { return os_status((long)e); }

static int sockaddr_inet_ip(const SOCKADDR_INET *s, uint8_t *ip, uint32_t *scope) {
    if (s->si_family == AF_INET) {
        memcpy(ip, &s->Ipv4.sin_addr, 4);
        *scope = 0;
        return 4;
    }
    if (s->si_family == AF_INET6) {
        memcpy(ip, &s->Ipv6.sin6_addr, 16);
        *scope = s->Ipv6.sin6_scope_id;
        return 6;
    }
    return 0;
}

static IP_ADAPTER_ADDRESSES *win_adapters_flags(ULONG flags, int32_t *status) {
    ULONG size = 16 * 1024;
    for (int round = 0; round < 4; round++) {
        IP_ADAPTER_ADDRESSES *buf = (IP_ADAPTER_ADDRESSES *)malloc(size);
        if (buf == NULL) {
            *status = PION_NETWATCH_E_NOMEM;
            return NULL;
        }
        ULONG rc = GetAdaptersAddresses(AF_UNSPEC, flags, NULL, buf, &size);
        if (rc == NO_ERROR) {
            *status = 0;
            return buf;
        }
        free(buf);
        if (rc == ERROR_NO_DATA) {
            *status = 0;
            return NULL;
        }
        if (rc != ERROR_BUFFER_OVERFLOW) {
            *status = win_status(rc);
            return NULL;
        }
    }
    *status = win_status(ERROR_BUFFER_OVERFLOW);
    return NULL;
}

static IP_ADAPTER_ADDRESSES *win_adapters(int32_t *status) {
    return win_adapters_flags(
        GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_SKIP_FRIENDLY_NAME, status);
}

static int32_t collect_interfaces(nw_list *l, int detailed) {
    int32_t status = 0;
    IP_ADAPTER_ADDRESSES *head = win_adapters(&status);
    if (head == NULL) {
        return status;
    }
    int32_t rc = 0;
    for (IP_ADAPTER_ADDRESSES *a = head; a != NULL && rc == 0; a = a->Next) {
        nw_iface *f = list_add_iface(l);
        if (f == NULL) {
            rc = PION_NETWATCH_E_NOMEM;
            break;
        }
        int32_t pos = l->nifs - 1;
        set_name(f, a->AdapterName != NULL ? a->AdapterName : "", a->AdapterName != NULL ? strlen(a->AdapterName) : 0);
        f->index = a->IfIndex != 0 ? a->IfIndex : a->Ipv6IfIndex;
        f->ipv4_index = a->IfIndex;
        f->ipv6_index = a->Ipv6IfIndex;
        if (detailed) {
            MIB_IF_ROW2 row;
            memset(&row, 0, sizeof(row));
            row.InterfaceLuid = a->Luid;
            int ok = (GetIfEntry2(&row) == NO_ERROR);
            f->is_physical = win_classify_physical(ok, ok ? (uint32_t)row.InterfaceAndOperStatusFlags.HardwareInterface : 0u);
        }
        uint32_t flags = 0;
        if (a->OperStatus == IfOperStatusUp) {
            flags |= PION_NETWATCH_IFF_UP | PION_NETWATCH_IFF_RUNNING;
        }
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) {
            flags |= PION_NETWATCH_IFF_LOOPBACK;
        } else if (a->IfType == IF_TYPE_PPP || a->IfType == IF_TYPE_TUNNEL || a->IfType == IF_TYPE_PROP_VIRTUAL) {
            flags |= PION_NETWATCH_IFF_POINTOPOINT;
        } else {
            flags |= PION_NETWATCH_IFF_BROADCAST;
        }
        if ((a->Flags & IP_ADAPTER_NO_MULTICAST) == 0) {
            flags |= PION_NETWATCH_IFF_MULTICAST;
        }
        f->flags = flags;
        if (a->PhysicalAddressLength == 6 && !zero_bytes(a->PhysicalAddress, 6)) {
            memcpy(f->mac, a->PhysicalAddress, 6);
            f->has_mac = 1;
        }
        for (IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress; u != NULL; u = u->Next) {
            const struct sockaddr *sa = u->Address.lpSockaddr;
            if (sa == NULL || (sa->sa_family != AF_INET && sa->sa_family != AF_INET6)) {
                continue;
            }
            nw_addr *x = list_add_addr(l);
            if (x == NULL) {
                rc = PION_NETWATCH_E_NOMEM;
                break;
            }
            x->owner = pos;
            x->prefix = u->OnLinkPrefixLength;
            if (sa->sa_family == AF_INET) {
                x->family = 4;
                memcpy(x->ip, &((const struct sockaddr_in *)(const void *)sa)->sin_addr, 4);
            } else {
                const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)(const void *)sa;
                x->family = 6;
                memcpy(x->ip, &s6->sin6_addr, 16);
                x->scope = s6->sin6_scope_id;
                x->flags6 = win_classify_v6_flags(
                    (uint32_t)u->DadState,
                    (uint32_t)u->SuffixOrigin,
                    (uint32_t)u->Flags,
                    (uint32_t)u->PreferredLifetime);
            }
        }
    }
    free(head);
    return rc;
}

// Lowest-metric default route (IPv4 first, then IPv6) from GetIpForwardTable2.
static int32_t win_default_route(nw_route *r) {
    memset(r, 0, sizeof(*r));
    static const ADDRESS_FAMILY fams[2] = {AF_INET, AF_INET6};
    for (int k = 0; k < 2 && !r->present; k++) {
        PMIB_IPFORWARD_TABLE2 table = NULL;
        DWORD rc = GetIpForwardTable2(fams[k], &table);
        if (rc == ERROR_NOT_FOUND) {
            continue;
        }
        if (rc != NO_ERROR) {
            return win_status(rc);
        }
        ULONG best_metric = 0;
        for (ULONG i = 0; i < table->NumEntries; i++) {
            const MIB_IPFORWARD_ROW2 *row = &table->Table[i];
            if (row->DestinationPrefix.PrefixLength != 0 || row->InterfaceIndex == 0) {
                continue;
            }
            if (r->present && row->Metric >= best_metric) {
                continue;
            }
            memset(r, 0, sizeof(*r));
            r->present = 1;
            r->index = row->InterfaceIndex;
            best_metric = row->Metric;
            uint8_t ip[16];
            uint32_t scope = 0;
            memset(ip, 0, sizeof(ip));
            int fam = sockaddr_inet_ip(&row->NextHop, ip, &scope);
            if (fam != 0 && !zero_bytes(ip, fam == 4 ? 4 : 16)) {
                r->gw_family = fam;
                memcpy(r->gw, ip, 16);
                r->gw_scope = fam == 6 ? (scope != 0 ? scope : row->InterfaceIndex) : 0;
                if (fam == 6 && !ip_is_link_local(6, ip)) {
                    r->gw_scope = 0;
                }
            }
        }
        FreeMibTable(table);
    }
    return 0;
}

static int32_t platform_snapshot(nw_list *l, nw_route *r, int detailed) {
    int32_t rc = collect_interfaces(l, detailed);
    if (rc != 0) {
        return rc;
    }
    if (win_default_route(r) != 0) {
        memset(r, 0, sizeof(*r));
    }
    return 0;
}

static int32_t platform_default_route(nw_route *r) {
    int32_t rc = win_default_route(r);
    if (rc != 0 || !r->present) {
        return rc;
    }
    // AdapterName is the adapter GUID: "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}".
    NET_LUID luid;
    GUID g;
    if (ConvertInterfaceIndexToLuid(r->index, &luid) != NO_ERROR || ConvertInterfaceLuidToGuid(&luid, &g) != NO_ERROR) {
        memset(r, 0, sizeof(*r));
        return 0;
    }
    int n = snprintf(r->name, sizeof(r->name), "{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
                     (unsigned long)g.Data1, g.Data2, g.Data3, g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
                     g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    r->name_len = n > 0 ? n : 0;
    return 0;
}

#endif // PION_NW_WINDOWS

#if !defined(PION_NW_LINUX) && !defined(PION_NW_ROUTE) && !defined(PION_NW_WINDOWS)
static int32_t platform_snapshot(nw_list *l, nw_route *r, int detailed) {
    (void)l;
    (void)r;
    (void)detailed;
    return PION_NETWATCH_E_UNSUPPORTED;
}
static int32_t platform_default_route(nw_route *r) {
    (void)r;
    return PION_NETWATCH_E_UNSUPPORTED;
}
#endif

// ---------------------------------------------------------------------------------------------
// Snapshot / default route entry points
// ---------------------------------------------------------------------------------------------

static int64_t snapshot_impl(uint8_t *out, int64_t cap, int detailed) {
    if (cap < 0 || (out == NULL && cap > 0)) {
        return PION_NETWATCH_E_INVALID_INPUT;
    }
    nw_list l;
    nw_route r;
    list_init(&l);
    memset(&r, 0, sizeof(r));
    int32_t rc = platform_snapshot(&l, &r, detailed);
    if (rc != 0) {
        list_free(&l);
        return rc;
    }
    list_finish(&l);
    int64_t size = serialize(&l, &r, out, cap, detailed);
    list_free(&l);
    return size;
}

int64_t pion_netwatch_snapshot(uint8_t *out, int64_t cap) { return snapshot_impl(out, cap, 0); }

int64_t pion_netwatch_detailed_snapshot(uint8_t *out, int64_t cap) { return snapshot_impl(out, cap, 1); }

int32_t pion_netwatch_default_route(uint8_t *out, int64_t cap) {
    if (out == NULL || cap < PION_NETWATCH_ROUTE_SIZE) {
        return PION_NETWATCH_E_INVALID_INPUT;
    }
    nw_route r;
    memset(&r, 0, sizeof(r));
    int32_t rc = platform_default_route(&r);
    if (rc != 0) {
        return rc;
    }
    return write_route_out(&r, out, cap);
}

// ---------------------------------------------------------------------------------------------
// Monitor handle table
// ---------------------------------------------------------------------------------------------

#define NW_MAX_MONITORS 1024u
#define NW_MAX_GEN      (((uint64_t)1u << 47) - 1u)
#define NW_ST_CLOSING   ((uint64_t)1u << 16)
#define NW_ST_INFLIGHT  ((uint64_t)0xFFFFu)
#define NW_ST_GEN_SHIFT 17

typedef struct nw_mon {
    pion_nw_lock_t conn_lock;  // serializes draining and the classifier state
    volatile int32_t pending;  // POSIX: a manual wake not yet reported
    nw_cache cache;            // Linux NEWADDR de-duplication (also used by feed_netlink)
#if defined(PION_NW_WINDOWS)
    HANDLE change_ev;          // auto-reset: route / address notifications and manual wakes
    HANDLE close_ev;           // manual-reset: set once by close
    HANDLE route_notify;
    HANDLE addr_notify;
#else
    int sock;                  // NETLINK_ROUTE multicast or PF_ROUTE socket (-1 if none)
    int wake_r;                // eventfd (Linux) or self-pipe read end
    int wake_w;                // eventfd (Linux) or self-pipe write end
#endif
} nw_mon;

typedef struct nw_slot {
    volatile uint64_t state;   // generation << 17 | closing << 16 | inflight
    nw_mon *mon;
    uint64_t gen;              // g_table_lock
    uint8_t in_use;            // g_table_lock
    uint8_t retired;           // g_table_lock
} nw_slot;

static pion_nw_lock_t g_table_lock = PION_NW_LOCK_INIT;
static pion_nw_cond_t g_table_cond = PION_NW_COND_INIT;
static nw_slot g_slots[NW_MAX_MONITORS];

static int64_t encode_handle(uint32_t slot, uint64_t gen) { return (int64_t)((gen << 16) | (uint64_t)(slot + 1u)); }

static int decode_handle(int64_t h, uint32_t *out_slot, uint64_t *out_gen) {
    if (h <= 0) {
        return 0;
    }
    uint64_t u = (uint64_t)h;
    uint32_t raw_slot = (uint32_t)(u & 0xFFFFu);
    uint64_t gen = u >> 16;
    if (raw_slot == 0 || raw_slot > NW_MAX_MONITORS || gen == 0 || gen > NW_MAX_GEN) {
        return 0;
    }
    *out_slot = raw_slot - 1u;
    *out_gen = gen;
    return 1;
}

// Pins a live handle (one CAS). Returns NULL for forged, stale, closing or saturated handles.
static nw_slot *acquire(int64_t h) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (!decode_handle(h, &idx, &gen)) {
        return NULL;
    }
    nw_slot *s = &g_slots[idx];
    uint64_t st = a_load64(&s->state);
    for (;;) {
        if ((st >> NW_ST_GEN_SHIFT) != gen || (st & NW_ST_CLOSING) != 0 ||
            (st & NW_ST_INFLIGHT) == NW_ST_INFLIGHT) {
            return NULL;
        }
        if (a_cas64(&s->state, &st, st + 1u)) {
            return s;
        }
    }
}

static void release(nw_slot *s) {
    uint64_t prev = a_fetch_sub64(&s->state, 1u);
    if ((prev & NW_ST_CLOSING) != 0 && (prev & NW_ST_INFLIGHT) == 1u) {
        // The closer checks `inflight` under g_table_lock before waiting, so broadcasting under
        // the same lock after the decrement cannot lose the wakeup.
        nw_lock(&g_table_lock);
        nw_cond_broadcast(&g_table_cond);
        nw_unlock(&g_table_lock);
    }
}

static int slot_closing(nw_slot *s) { return (a_load64(&s->state) & NW_ST_CLOSING) != 0; }

// --- platform monitor objects ------------------------------------------------------------------

#if defined(PION_NW_ROUTE)
static int set_nonblock_cloexec(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        return -1;
    }
    return 0;
}
#endif

#if !defined(PION_NW_WINDOWS)
static void signal_wake(nw_mon *m) {
#if defined(PION_NW_LINUX)
    uint64_t one = 1;
    ssize_t n;
    do {
        n = write(m->wake_w, &one, sizeof(one));
    } while (n < 0 && errno == EINTR);
#else
    uint8_t one = 1;
    ssize_t n;
    do {
        n = write(m->wake_w, &one, 1);
    } while (n < 0 && errno == EINTR);
#endif
    (void)n; // EAGAIN: already signalled
}

static void drain_wake(nw_mon *m) {
    uint8_t buf[64];
    for (;;) {
        ssize_t n = read(m->wake_r, buf, sizeof(buf));
        if (n > 0 && (size_t)n == sizeof(buf)) {
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
}
#endif

static void mon_destroy(nw_mon *m) {
    if (m == NULL) {
        return;
    }
#if defined(PION_NW_WINDOWS)
    // CancelMibChangeNotify2 waits for running callbacks, so the events outlive every callback.
    if (m->route_notify != NULL) {
        CancelMibChangeNotify2(m->route_notify);
    }
    if (m->addr_notify != NULL) {
        CancelMibChangeNotify2(m->addr_notify);
    }
    if (m->change_ev != NULL) {
        CloseHandle(m->change_ev);
    }
    if (m->close_ev != NULL) {
        CloseHandle(m->close_ev);
    }
#else
    if (m->sock >= 0) {
        close(m->sock);
    }
    if (m->wake_r >= 0) {
        close(m->wake_r);
    }
    if (m->wake_w >= 0 && m->wake_w != m->wake_r) {
        close(m->wake_w);
    }
#endif
    nw_lock_destroy(&m->conn_lock);
    free(m);
}

#if defined(PION_NW_WINDOWS)
static VOID WINAPI route_change_cb(PVOID ctx, PMIB_IPFORWARD_ROW2 row, MIB_NOTIFICATION_TYPE type) {
    (void)row;
    (void)type;
    if (ctx != NULL) {
        SetEvent(((nw_mon *)ctx)->change_ev);
    }
}
static VOID WINAPI addr_change_cb(PVOID ctx, PMIB_UNICASTIPADDRESS_ROW row, MIB_NOTIFICATION_TYPE type) {
    (void)row;
    (void)type;
    if (ctx != NULL) {
        SetEvent(((nw_mon *)ctx)->change_ev);
    }
}
#endif

static int32_t mon_create(nw_mon **out, int wake_only) {
    (void)wake_only;
    nw_mon *m = (nw_mon *)calloc(1, sizeof(nw_mon));
    if (m == NULL) {
        return PION_NETWATCH_E_NOMEM;
    }
    nw_lock_init(&m->conn_lock);
#if defined(PION_NW_WINDOWS)
    m->change_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    m->close_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (m->change_ev == NULL || m->close_ev == NULL) {
        int32_t rc = win_status(GetLastError());
        mon_destroy(m);
        return rc;
    }
    DWORD rc = NotifyRouteChange2(AF_UNSPEC, route_change_cb, m, FALSE, &m->route_notify);
    if (rc == NO_ERROR) {
        rc = NotifyUnicastIpAddressChange(AF_UNSPEC, addr_change_cb, m, FALSE, &m->addr_notify);
    }
    if (rc != NO_ERROR) {
        mon_destroy(m);
        return win_status(rc);
    }
#else
    m->sock = -1;
    m->wake_r = -1;
    m->wake_w = -1;
#if defined(PION_NW_LINUX)
#if !defined(__ANDROID__)
    if (!wake_only) {
        m->sock = nl_socket(1);
        if (m->sock >= 0) {
            struct sockaddr_nl sa;
            memset(&sa, 0, sizeof(sa));
            sa.nl_family = AF_NETLINK;
            sa.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR | RTMGRP_IPV6_IFADDR | RTMGRP_IPV4_ROUTE |
                           RTMGRP_IPV6_ROUTE | RTMGRP_IPV4_RULE | (1u << (RTNLGRP_IPV6_RULE - 1));
            if (bind(m->sock, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
                int saved_errno = errno;
                close(m->sock);
                m->sock = -1;
                errno = saved_errno;
            }
        }
        if (m->sock < 0 && errno != EACCES && errno != EPERM) {
            int32_t rc = errno_status();
            mon_destroy(m);
            return rc;
        }
    }
#endif
    m->wake_r = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (m->wake_r < 0) {
        int32_t rc = errno_status();
        mon_destroy(m);
        return rc;
    }
    m->wake_w = m->wake_r;
#elif defined(PION_NW_ROUTE)
    m->sock = socket(PF_ROUTE, SOCK_RAW, 0);
    if (m->sock < 0 || set_nonblock_cloexec(m->sock) != 0) {
        int32_t rc = errno_status();
        mon_destroy(m);
        return rc;
    }
    int p[2];
    if (pipe(p) != 0) {
        int32_t rc = errno_status();
        mon_destroy(m);
        return rc;
    }
    m->wake_r = p[0];
    m->wake_w = p[1];
    if (set_nonblock_cloexec(p[0]) != 0 || set_nonblock_cloexec(p[1]) != 0) {
        int32_t rc = errno_status();
        mon_destroy(m);
        return rc;
    }
#else
    mon_destroy(m);
    return PION_NETWATCH_E_UNSUPPORTED;
#endif
#endif
    *out = m;
    return 0;
}

static int64_t monitor_open(int wake_only) {
    nw_mon *m = NULL;
    int32_t rc = mon_create(&m, wake_only);
    if (rc != 0) {
        return rc;
    }
    int64_t handle = PION_NETWATCH_E_TABLE_FULL;
    nw_lock(&g_table_lock);
    for (uint32_t i = 0; i < NW_MAX_MONITORS; i++) {
        nw_slot *s = &g_slots[i];
        if (s->in_use || s->retired) {
            continue;
        }
        uint64_t gen = s->gen + 1u;
        s->gen = gen;
        s->mon = m;
        s->in_use = 1;
        // Publishing the generation (release) makes `mon` visible to acquire().
        a_store64(&s->state, gen << NW_ST_GEN_SHIFT);
        handle = encode_handle(i, gen);
        break;
    }
    nw_unlock(&g_table_lock);
    if (handle <= 0) {
        mon_destroy(m);
    }
    return handle;
}

int64_t pion_netwatch_monitor_open(void) {
    return monitor_open(0);
}

#if defined(PION_NETWATCH_TESTING) && defined(PION_NW_LINUX)
int64_t pion_netwatch_test_monitor_open_wake_only(void) {
    return monitor_open(1);
}
#endif

int32_t pion_netwatch_monitor_close(int64_t mon) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (!decode_handle(mon, &idx, &gen)) {
        return PION_NETWATCH_E_BAD_HANDLE;
    }
    nw_slot *s = &g_slots[idx];
    nw_lock(&g_table_lock);
    uint64_t st = a_load64(&s->state);
    for (;;) {
        if (!s->in_use || (st >> NW_ST_GEN_SHIFT) != gen || (st & NW_ST_CLOSING) != 0) {
            nw_unlock(&g_table_lock);
            return PION_NETWATCH_E_BAD_HANDLE;
        }
        if (a_cas64(&s->state, &st, st | NW_ST_CLOSING)) {
            break;
        }
    }
    // `closing` is set before the signal, so a woken poller always observes it.
#if defined(PION_NW_WINDOWS)
    SetEvent(s->mon->close_ev);
#else
    signal_wake(s->mon);
#endif
    while ((a_load64(&s->state) & NW_ST_INFLIGHT) != 0) {
        nw_cond_wait(&g_table_cond, &g_table_lock);
    }
    nw_mon *m = s->mon;
    s->mon = NULL;
    s->in_use = 0;
    if (gen >= NW_MAX_GEN) {
        s->retired = 1;
    }
    nw_unlock(&g_table_lock);
    mon_destroy(m);
    return 0;
}

int32_t pion_netwatch_monitor_wake(int64_t mon) {
    nw_slot *s = acquire(mon);
    if (s == NULL) {
        return PION_NETWATCH_E_BAD_HANDLE;
    }
    nw_mon *m = s->mon;
#if defined(PION_NW_WINDOWS)
    // The auto-reset event alone carries the wake: one SetEvent releases exactly one poll.
    SetEvent(m->change_ev);
#else
    (void)a_xchg32(&m->pending, 1);
    signal_wake(m);
#endif
    release(s);
    return 0;
}

#if !defined(PION_NW_WINDOWS)
static int32_t classify_native(nw_mon *m, const uint8_t *b, size_t n) {
#if defined(PION_NW_LINUX)
    return nl_classify(&m->cache, b, n);
#elif defined(PION_NW_ROUTE)
    (void)m;
    return rt_classify(b, n);
#else
    (void)m;
    (void)b;
    (void)n;
    return PION_NETWATCH_E_UNSUPPORTED;
#endif
}

// Reads every queued message (the descriptor is level-triggered, but draining keeps one wakeup
// per burst). Returns 1 if any was interesting, 0 if none, or a negative status.
static int32_t drain_socket(nw_mon *m) {
    uint8_t buf[16 * 1024];
    int32_t changed = 0;
    for (;;) {
        ssize_t n = recv(m->sock, buf, sizeof(buf), 0);
        if (n > 0) {
            int32_t rc = classify_native(m, buf, (size_t)n);
            if (rc > 0) {
                changed = 1;
            }
            continue;
        }
        if (n == 0) {
            return changed;
        }
        int e = errno;
        if (e == EINTR) {
            continue;
        }
        if (e == EAGAIN || e == EWOULDBLOCK) {
            return changed;
        }
#if defined(ENOBUFS)
        if (e == ENOBUFS) {
            // The kernel dropped messages: the state is unknown, so report a change.
            changed = 1;
            continue;
        }
#endif
        return changed ? 1 : os_status(e);
    }
}
#endif

int32_t pion_netwatch_monitor_poll(int64_t mon, int32_t timeout_ms) {
    if (timeout_ms < -1) {
        return PION_NETWATCH_E_INVALID_INPUT;
    }
    nw_slot *s = acquire(mon);
    if (s == NULL) {
        return PION_NETWATCH_E_BAD_HANDLE;
    }
    nw_mon *m = s->mon;
    int64_t deadline = timeout_ms > 0 ? pion_netwatch_monotonic_ns() + (int64_t)timeout_ms * 1000000LL : 0;
    int32_t result = 0;
    for (;;) {
        if (slot_closing(s)) {
            result = PION_NETWATCH_E_BAD_HANDLE;
            break;
        }
        if (a_xchg32(&m->pending, 0) != 0) {
            result = 1;
            break;
        }
        int wait_ms = timeout_ms;
        if (timeout_ms > 0) {
            int64_t left = deadline - pion_netwatch_monotonic_ns();
            if (left <= 0) {
                wait_ms = 0;
            } else {
                int64_t ms = (left + 999999LL) / 1000000LL;
                wait_ms = ms > INT_MAX ? INT_MAX : (int)ms;
            }
        }
#if defined(PION_NW_WINDOWS)
        HANDLE hs[2] = {m->close_ev, m->change_ev};
        DWORD w = WaitForMultipleObjects(2, hs, FALSE, wait_ms < 0 ? INFINITE : (DWORD)wait_ms);
        if (slot_closing(s) || w == WAIT_OBJECT_0) {
            result = PION_NETWATCH_E_BAD_HANDLE;
            break;
        }
        if (w == WAIT_OBJECT_0 + 1) {
            result = 1;
            break;
        }
        if (w == WAIT_FAILED) {
            result = win_status(GetLastError());
            break;
        }
        // WAIT_TIMEOUT
        if (wait_ms == 0) {
            result = 0;
            break;
        }
#else
        struct pollfd pfd[2];
        pfd[0].fd = m->wake_r;
        pfd[0].events = POLLIN;
        pfd[0].revents = 0;
        pfd[1].fd = m->sock;
        pfd[1].events = POLLIN;
        pfd[1].revents = 0;
        nfds_t nfds = m->sock >= 0 ? 2 : 1;
        int rc = poll(pfd, nfds, wait_ms);
        // A close that started while we slept wins over whatever poll reported.
        if (slot_closing(s)) {
            result = PION_NETWATCH_E_BAD_HANDLE;
            break;
        }
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            result = errno_status();
            break;
        }
        short socket_events = nfds == 2 ? pfd[1].revents : 0;
        if ((pfd[0].revents | socket_events) & POLLNVAL) {
            result = PION_NETWATCH_E_BAD_HANDLE;
            break;
        }
        int32_t changed = 0;
        int32_t err = 0;
        if (pfd[0].revents != 0 || socket_events != 0) {
            nw_lock(&m->conn_lock);
            if (pfd[0].revents != 0) {
                drain_wake(m);
                if (slot_closing(s)) {
                    // We consumed the close signal: re-arm it for the other pollers.
                    signal_wake(m);
                    nw_unlock(&m->conn_lock);
                    result = PION_NETWATCH_E_BAD_HANDLE;
                    break;
                }
                if (a_xchg32(&m->pending, 0) != 0) {
                    changed = 1;
                }
            }
            if (socket_events != 0) {
                int32_t d = drain_socket(m);
                if (d > 0) {
                    changed = 1;
                } else if (d < 0) {
                    err = d;
                }
            }
            nw_unlock(&m->conn_lock);
        }
        if (changed) {
            result = 1;
            break;
        }
        if (err != 0) {
            result = err;
            break;
        }
        if (wait_ms == 0) {
            result = 0;
            break;
        }
#endif
    }
    release(s);
    return result;
}

int32_t pion_netwatch_monitor_feed(int64_t mon, const uint8_t *msgs, int64_t len) {
    if (len < 0 || (msgs == NULL && len > 0)) {
        return PION_NETWATCH_E_INVALID_INPUT;
    }
    nw_slot *s = acquire(mon);
    if (s == NULL) {
        return PION_NETWATCH_E_BAD_HANDLE;
    }
#if defined(PION_NW_WINDOWS)
    (void)msgs;
    int32_t rc = PION_NETWATCH_E_UNSUPPORTED;
#else
    nw_lock(&s->mon->conn_lock);
    int32_t rc = classify_native(s->mon, msgs, (size_t)len);
    nw_unlock(&s->mon->conn_lock);
#endif
    release(s);
    return rc;
}

int32_t pion_netwatch_monitor_feed_netlink(int64_t mon, const uint8_t *msgs, int64_t len) {
    if (len < 0 || (msgs == NULL && len > 0)) {
        return PION_NETWATCH_E_INVALID_INPUT;
    }
    nw_slot *s = acquire(mon);
    if (s == NULL) {
        return PION_NETWATCH_E_BAD_HANDLE;
    }
    nw_lock(&s->mon->conn_lock);
    int32_t rc = nl_classify(&s->mon->cache, msgs, (size_t)len);
    nw_unlock(&s->mon->conn_lock);
    release(s);
    return rc;
}

// ---------------------------------------------------------------------------------------------
// Misc
// ---------------------------------------------------------------------------------------------

int32_t pion_netwatch_route_find_default(const uint8_t *rib, int64_t len, uint8_t *out, int64_t cap) {
    if (len < 0 || (rib == NULL && len > 0) || out == NULL || cap < PION_NETWATCH_ROUTE_SIZE) {
        return PION_NETWATCH_E_INVALID_INPUT;
    }
#if defined(PION_NW_ROUTE)
    nw_route r;
    rt_find_default(rib, (size_t)len, &r);
    return write_route_out(&r, out, cap);
#else
    return PION_NETWATCH_E_UNSUPPORTED;
#endif
}

int32_t pion_netwatch_interface_is_multicast(uint32_t flags) {
#if defined(PION_NW_LINUX) || defined(PION_NW_ROUTE)
    return (flags & IFF_MULTICAST) != 0u;
#else
    return (flags & PION_NETWATCH_IFF_MULTICAST) != 0u;
#endif
}

int32_t pion_netwatch_platform(void) {
#if defined(PION_NW_LINUX)
    return 1;
#elif defined(PION_NW_APPLE)
    return 2;
#elif defined(PION_NW_BSD)
    return 3;
#elif defined(PION_NW_WINDOWS)
    return 4;
#else
    return 0;
#endif
}

int32_t pion_netwatch_is_interesting_interface(const uint8_t *name, int64_t len) {
    if (len < 0 || (name == NULL && len > 0)) {
        return PION_NETWATCH_E_INVALID_INPUT;
    }
    return interesting_interface((const char *)name, (size_t)len);
}

int64_t pion_netwatch_friendly_name(const uint8_t *name, int64_t len, uint8_t *out, int64_t cap) {
    if (!nw_validate_ifname(name, len) || cap < 0 || (cap > 0 && out == NULL)) {
        return PION_NETWATCH_E_INVALID_INPUT;
    }
#if defined(PION_NW_WINDOWS)
    int32_t status = 0;
    IP_ADAPTER_ADDRESSES *head = win_adapters_flags(
        GAA_FLAG_SKIP_UNICAST | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, &status);
    if (status != 0) {
        return status;
    }
    int64_t size = 0;
    for (IP_ADAPTER_ADDRESSES *a = head; a != NULL; a = a->Next) {
        if (a->AdapterName == NULL || strlen(a->AdapterName) != (size_t)len ||
            memcmp(a->AdapterName, name, (size_t)len) != 0) {
            continue;
        }
        if (a->FriendlyName != NULL && a->FriendlyName[0] != L'\0') {
            int need = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, a->FriendlyName, -1, NULL, 0, NULL, NULL);
            if (need == 0) {
                size = win_status(GetLastError());
            } else if (cap >= need &&
                       WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, a->FriendlyName, -1,
                                           (char *)out, need, NULL, NULL) != need) {
                size = win_status(GetLastError());
            } else {
                size = need;
            }
        }
        break;
    }
    free(head);
    return size;
#else
    return 0;
#endif
}

int32_t pion_netwatch_is_physical_interface(const uint8_t *name, int64_t len) {
    if (!nw_validate_ifname(name, len)) {
        return PION_NETWATCH_E_INVALID_INPUT;
    }
#if defined(PION_NW_LINUX) && !defined(__ANDROID__)
    return linux_is_physical_under("/sys/class/net", name, len);
#elif defined(PION_NW_APPLE) && !TARGET_OS_IPHONE
    if (!darwin_is_en_name(name, len)) {
        return PION_NETWATCH_PHYSICAL_FALSE;
    }
    char nbuf[NW_NAME_MAX];
    memcpy(nbuf, name, (size_t)len);
    nbuf[len] = '\0';
    struct ifaddrs *head = NULL;
    if (getifaddrs(&head) != 0) {
        return PION_NETWATCH_PHYSICAL_UNKNOWN;
    }
    int32_t res = PION_NETWATCH_PHYSICAL_FALSE;
    for (struct ifaddrs *it = head; it != NULL; it = it->ifa_next) {
        if (it->ifa_name == NULL || it->ifa_addr == NULL || it->ifa_addr->sa_family != AF_LINK) {
            continue;
        }
        if (strcmp(it->ifa_name, nbuf) != 0) {
            continue;
        }
        uint32_t nw_f = 0;
        if (it->ifa_flags & IFF_LOOPBACK) {
            nw_f |= PION_NETWATCH_IFF_LOOPBACK;
        }
        if (it->ifa_flags & IFF_POINTOPOINT) {
            nw_f |= PION_NETWATCH_IFF_POINTOPOINT;
        }
        uint32_t itype = it->ifa_data != NULL ? (uint32_t)((const struct if_data *)it->ifa_data)->ifi_type : 0u;
        res = darwin_classify_physical(name, len, nw_f, itype);
        break;
    }
    freeifaddrs(head);
    return res;
#elif defined(PION_NW_WINDOWS)
    char nbuf[NW_NAME_MAX];
    memcpy(nbuf, name, (size_t)len);
    nbuf[len] = '\0';
    int32_t status = 0;
    IP_ADAPTER_ADDRESSES *head = win_adapters(&status);
    if (status != 0) {
        return PION_NETWATCH_PHYSICAL_UNKNOWN;
    }
    int found = 0;
    NET_LUID luid;
    memset(&luid, 0, sizeof(luid));
    for (IP_ADAPTER_ADDRESSES *a = head; a != NULL; a = a->Next) {
        if (a->AdapterName != NULL && strcmp(a->AdapterName, nbuf) == 0) {
            luid = a->Luid;
            found = 1;
            break;
        }
    }
    free(head);
    if (!found && ConvertInterfaceNameToLuidA(nbuf, &luid) == NO_ERROR) {
        found = 1;
    }
    if (!found) {
        return PION_NETWATCH_PHYSICAL_FALSE;
    }
    MIB_IF_ROW2 row;
    memset(&row, 0, sizeof(row));
    row.InterfaceLuid = luid;
    int ok = (GetIfEntry2(&row) == NO_ERROR);
    return win_classify_physical(ok, ok ? (uint32_t)row.InterfaceAndOperStatusFlags.HardwareInterface : 0u);
#else
    return PION_NETWATCH_PHYSICAL_UNKNOWN;
#endif
}

#if defined(PION_NETWATCH_TESTING)
uint32_t pion_netwatch_test_classify_win_v6_flags(
    uint32_t dad_state,
    uint32_t suffix_origin,
    uint32_t adapter_addr_flags,
    uint32_t preferred_lifetime) {
    return win_classify_v6_flags(dad_state, suffix_origin, adapter_addr_flags, preferred_lifetime);
}

int32_t pion_netwatch_test_classify_darwin_physical(
    const uint8_t *name,
    int64_t len,
    uint32_t ifa_flags,
    uint32_t ifi_type) {
    return darwin_classify_physical(name, len, ifa_flags, ifi_type);
}

int32_t pion_netwatch_test_classify_win_physical(int32_t get_if_entry_ok, uint32_t hardware_interface) {
    return win_classify_physical(get_if_entry_ok, hardware_interface);
}

int32_t pion_netwatch_test_is_physical_with_sysfs(const char *sysfs_root, const uint8_t *name, int64_t len) {
#if defined(PION_NW_WINDOWS)
    (void)sysfs_root;
    (void)name;
    (void)len;
    return PION_NETWATCH_E_UNSUPPORTED;
#else
    return linux_is_physical_under(sysfs_root, name, len);
#endif
}
#endif

static int is_space(uint8_t c) { return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v'; }

int32_t pion_netwatch_parse_ip_route(const uint8_t *text, int64_t len, int64_t *name_off, int64_t *name_len) {
    if (len < 0 || (text == NULL && len > 0) || name_off == NULL || name_len == NULL) {
        return PION_NETWATCH_E_INVALID_INPUT;
    }
    int64_t i = 0;
    while (i < len) {
        int64_t start = i;
        while (i < len && text[i] != '\n') {
            i++;
        }
        int64_t end = i;
        i++;
        static const char prefix[] = "default via";
        if (end - start < (int64_t)(sizeof(prefix) - 1) || memcmp(text + start, prefix, sizeof(prefix) - 1) != 0) {
            continue;
        }
        // Whitespace-separated fields: the one after "dev".
        int64_t p = start;
        int want = 0;
        while (p < end) {
            while (p < end && is_space(text[p])) {
                p++;
            }
            int64_t fs = p;
            while (p < end && !is_space(text[p])) {
                p++;
            }
            if (p == fs) {
                break;
            }
            if (want) {
                *name_off = fs;
                *name_len = p - fs;
                return 1;
            }
            if (p - fs == 3 && memcmp(text + fs, "dev", 3) == 0) {
                want = 1;
            }
        }
    }
    return 0;
}

#if defined(PION_NW_WINDOWS)
static INIT_ONCE g_qpc_once = INIT_ONCE_STATIC_INIT;
static int64_t g_qpc_freq = 1;

static BOOL CALLBACK qpc_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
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

int64_t pion_netwatch_monotonic_ns(void) {
#if defined(PION_NW_WINDOWS)
    InitOnceExecuteOnce(&g_qpc_once, qpc_init, NULL, NULL);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    int64_t q = (int64_t)now.QuadPart;
    int64_t f = g_qpc_freq;
    // Integer split keeps full precision (a double loses ns after ~104 days of uptime).
    return (q / f) * 1000000000LL + (q % f) * 1000000000LL / f;
#elif defined(PION_NW_APPLE)
    // CLOCK_MONOTONIC is microsecond-granular on Darwin.
    return (int64_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
#endif
}

#if !defined(PION_NW_WINDOWS)
static const char *strerror_gnu(char *r, char *buf) { return r != NULL ? r : buf; }
static const char *strerror_xsi(int r, char *buf) { return (r == 0 && buf[0] != '\0') ? buf : "unknown error"; }
#endif

void *pion_netwatch_strerror(int32_t code, int64_t *out_len) {
    char tmp[256];
    const char *msg = NULL;
    switch (code) {
    case 0:
        msg = "ok";
        break;
    case PION_NETWATCH_E_BAD_HANDLE:
        msg = "invalid or closed network monitor handle";
        break;
    case PION_NETWATCH_E_INVALID_INPUT:
        msg = "invalid argument";
        break;
    case PION_NETWATCH_E_NOMEM:
        msg = "out of memory";
        break;
    case PION_NETWATCH_E_TABLE_FULL:
        msg = "network monitor table is full";
        break;
    case PION_NETWATCH_E_UNSUPPORTED:
        msg = "operation not supported on this platform";
        break;
    case PION_NETWATCH_E_PROTOCOL:
        msg = "malformed kernel routing message";
        break;
    case PION_NETWATCH_E_NOT_INITIALIZED:
        msg = "not initialized: the Android host has not called pion_netwatch_android_register";
        break;
    default:
        break;
    }
    if (msg == NULL) {
        int os = code <= PION_NETWATCH_E_OS_BASE ? (int)(PION_NETWATCH_E_OS_BASE - code) : 0;
#if defined(PION_NW_WINDOWS)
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

void pion_netwatch_free(void *ptr) { free(ptr); }

// ---------------------------------------------------------------------------------------------
// System DNS servers
// ---------------------------------------------------------------------------------------------
//
// Every source (resolv.conf text, res_getservers sockaddrs, IP Helper sockaddrs, Java
// `InetAddress.getHostAddress()` strings) goes through one validator and formatter, so every
// platform returns the same canonical text: dotted-quad IPv4, RFC 5952 IPv6 (lower case, the
// longest run of two or more zero groups compressed, `::ffff:a.b.c.d` for IPv4-mapped), and an
// optional `%zone` kept verbatim on IPv6 only. The list lives on the stack (at most
// PION_NETWATCH_DNS_MAX entries), so collecting it never allocates.

// Largest resolv.conf prefix read (glibc reads the whole file; real ones are a few hundred bytes).
#define PION_NETWATCH_RESOLV_MAX 65536

typedef struct {
    int32_t count;
    char text[PION_NETWATCH_DNS_MAX][PION_NETWATCH_DNS_TEXT_MAX + 1];
    uint8_t len[PION_NETWATCH_DNS_MAX];
} dns_list;

static int dns_hexval(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

// Strict dotted quad: four decimal octets 0..255, no leading zeros, nothing else.
static int dns_parse_v4(const char *s, size_t n, uint8_t out[4]) {
    size_t i = 0;
    for (int part = 0; part < 4; part++) {
        if (part > 0) {
            if (i >= n || s[i] != '.') {
                return 0;
            }
            i++;
        }
        size_t start = i;
        unsigned v = 0;
        while (i < n && s[i] >= '0' && s[i] <= '9' && i - start < 3) {
            v = v * 10 + (unsigned)(s[i] - '0');
            i++;
        }
        size_t digits = i - start;
        if (digits == 0 || v > 255 || (digits > 1 && s[start] == '0')) {
            return 0;
        }
        out[part] = (uint8_t)v;
    }
    return i == n;
}

// RFC 4291 text form: 1-4 hex digits per group, at most one `::`, an optional trailing dotted quad.
static int dns_parse_v6(const char *s, size_t n, uint8_t out[16]) {
    uint16_t g[8];
    int count = 0;
    int gap = -1;
    size_t i = 0;
    if (n >= 2 && s[0] == ':' && s[1] == ':') {
        gap = 0;
        i = 2;
        if (i == n) {
            memset(out, 0, 16);
            return 1;
        }
    } else if (n > 0 && s[0] == ':') {
        return 0;
    }
    while (i < n) {
        if (count == 8) {
            return 0;
        }
        size_t start = i;
        unsigned v = 0;
        while (i < n && dns_hexval(s[i]) >= 0 && i - start < 4) {
            v = (v << 4) | (unsigned)dns_hexval(s[i]);
            i++;
        }
        if (i < n && s[i] == '.') {
            // Trailing IPv4: needs two groups and must end the address.
            if (count > 6) {
                return 0;
            }
            uint8_t q[4];
            if (!dns_parse_v4(s + start, n - start, q)) {
                return 0;
            }
            g[count++] = (uint16_t)((q[0] << 8) | q[1]);
            g[count++] = (uint16_t)((q[2] << 8) | q[3]);
            i = n;
            break;
        }
        if (i == start) {
            return 0;
        }
        g[count++] = (uint16_t)v;
        if (i == n) {
            break;
        }
        if (s[i] != ':') {
            return 0;
        }
        i++;
        if (i < n && s[i] == ':') {
            if (gap >= 0) {
                return 0;
            }
            gap = count;
            i++;
            if (i == n) {
                break;
            }
        } else if (i == n) {
            return 0; // trailing single ':'
        }
    }
    if (gap < 0) {
        if (count != 8) {
            return 0;
        }
    } else {
        if (count > 7) {
            return 0;
        }
        int tail = count - gap;
        memmove(&g[8 - tail], &g[gap], (size_t)tail * sizeof(uint16_t));
        for (int k = gap; k < 8 - tail; k++) {
            g[k] = 0;
        }
    }
    for (int k = 0; k < 8; k++) {
        out[2 * k] = (uint8_t)(g[k] >> 8);
        out[2 * k + 1] = (uint8_t)(g[k] & 0xff);
    }
    return 1;
}

static size_t dns_put_dec(char *o, unsigned v) {
    char t[4];
    size_t n = 0;
    do {
        t[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v != 0);
    for (size_t k = 0; k < n; k++) {
        o[k] = t[n - 1 - k];
    }
    return n;
}

static size_t dns_fmt_v4(const uint8_t b[4], char *o) {
    size_t n = 0;
    for (int k = 0; k < 4; k++) {
        if (k > 0) {
            o[n++] = '.';
        }
        n += dns_put_dec(o + n, b[k]);
    }
    return n;
}

// RFC 5952 canonical text; `o` must hold 46 bytes. Returns the length.
static size_t dns_fmt_v6(const uint8_t b[16], char *o) {
    static const char hex[] = "0123456789abcdef";
    uint16_t g[8];
    for (int k = 0; k < 8; k++) {
        g[k] = (uint16_t)((b[2 * k] << 8) | b[2 * k + 1]);
    }
    size_t n = 0;
    if (g[0] == 0 && g[1] == 0 && g[2] == 0 && g[3] == 0 && g[4] == 0 && g[5] == 0xffff) {
        memcpy(o, "::ffff:", 7);
        n = 7;
        return n + dns_fmt_v4(b + 12, o + n);
    }
    int best = -1, best_len = 0;
    for (int k = 0; k < 8;) {
        if (g[k] != 0) {
            k++;
            continue;
        }
        int e = k;
        while (e < 8 && g[e] == 0) {
            e++;
        }
        if (e - k > best_len) {
            best = k;
            best_len = e - k;
        }
        k = e;
    }
    if (best_len < 2) {
        best = -1;
    }
    for (int k = 0; k < 8;) {
        if (k == best) {
            o[n++] = ':';
            o[n++] = ':';
            k += best_len;
            continue;
        }
        if (k > 0 && k != best + best_len) {
            o[n++] = ':';
        }
        int started = 0;
        for (int sh = 12; sh >= 0; sh -= 4) {
            unsigned d = (g[k] >> sh) & 0xf;
            if (d != 0 || started || sh == 0) {
                o[n++] = hex[d];
                started = 1;
            }
        }
        k++;
    }
    return n;
}

// Interface names (`wlan0`, `en0`) or numeric scope ids.
static int dns_zone_ok(const char *z, size_t n) {
    if (n == 0 || n > PION_NETWATCH_DNS_ZONE_MAX) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        char c = z[i];
        int ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '_' ||
                 c == '-';
        if (!ok) {
            return 0;
        }
    }
    return 1;
}

// Validates `s[0, n)` as an IP address (optionally IPv6 `%zone`) and writes its canonical text
// into `out` (PION_NETWATCH_DNS_TEXT_MAX + 1 bytes). Returns the length, or 0 when invalid.
static size_t dns_canon(const char *s, size_t n, char *out) {
    if (n == 0 || n > PION_NETWATCH_DNS_TEXT_MAX) {
        return 0;
    }
    size_t pct = n;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '%') {
            pct = i;
            break;
        }
    }
    uint8_t b[16];
    if (pct == n && dns_parse_v4(s, n, b)) {
        return dns_fmt_v4(b, out);
    }
    if (!dns_parse_v6(s, pct, b)) {
        return 0;
    }
    size_t len = dns_fmt_v6(b, out);
    if (pct < n) {
        size_t zl = n - pct - 1;
        if (!dns_zone_ok(s + pct + 1, zl)) {
            return 0;
        }
        out[len++] = '%';
        memcpy(out + len, s + pct + 1, zl);
        len += zl;
    }
    return len;
}

// Adds one server (any accepted text form); invalid text and duplicates are skipped, and so is
// everything past PION_NETWATCH_DNS_MAX. Returns 1 when added.
static int dns_add(dns_list *l, const char *s, size_t n) {
    char c[PION_NETWATCH_DNS_TEXT_MAX + 1];
    size_t len = dns_canon(s, n, c);
    if (len == 0 || l->count >= PION_NETWATCH_DNS_MAX) {
        return 0;
    }
    for (int32_t i = 0; i < l->count; i++) {
        if (l->len[i] == len && memcmp(l->text[i], c, len) == 0) {
            return 0;
        }
    }
    memcpy(l->text[l->count], c, len);
    l->text[l->count][len] = '\0';
    l->len[l->count] = (uint8_t)len;
    l->count++;
    return 1;
}

#if defined(PION_NW_APPLE) || defined(PION_NW_WINDOWS)
// Adds a binary address (4 or 16 bytes) with an optional zone.
static int dns_add_bytes(dns_list *l, int family, const uint8_t *b, const char *zone) {
    char t[PION_NETWATCH_DNS_TEXT_MAX + 1];
    size_t n = family == 4 ? dns_fmt_v4(b, t) : dns_fmt_v6(b, t);
    if (family == 6 && zone != NULL && zone[0] != '\0') {
        size_t zl = strlen(zone);
        if (n + 1 + zl > PION_NETWATCH_DNS_TEXT_MAX) {
            return 0;
        }
        t[n++] = '%';
        memcpy(t + n, zone, zl);
        n += zl;
    }
    return dns_add(l, t, n);
}
#endif

// Serializes the list (`text\n` per server); returns the size even when it exceeds `cap`.
static int64_t dns_write(const dns_list *l, uint8_t *out, int64_t cap) {
    int64_t need = 0;
    for (int32_t i = 0; i < l->count; i++) {
        need += (int64_t)l->len[i] + 1;
    }
    if (need > cap) {
        return need;
    }
    int64_t at = 0;
    for (int32_t i = 0; i < l->count; i++) {
        memcpy(out + at, l->text[i], l->len[i]);
        at += l->len[i];
        out[at++] = '\n';
    }
    return need;
}

static int dns_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f'; }

static void dns_parse_resolv(dns_list *l, const char *buf, size_t len) {
    static const char kw[] = "nameserver";
    const size_t kwn = sizeof(kw) - 1;
    size_t at = 0;
    while (at < len) {
        size_t end = at;
        int has_nul = 0;
        while (end < len && buf[end] != '\n') {
            if (buf[end] == '\0') {
                has_nul = 1;
            }
            end++;
        }
        const char *line = buf + at;
        size_t n = end - at;
        at = end < len ? end + 1 : len;
        if (has_nul) {
            continue; // a line with an embedded NUL is not text: skip it whole
        }
        size_t i = 0;
        while (i < n && dns_space(line[i])) {
            i++;
        }
        if (n - i <= kwn || memcmp(line + i, kw, kwn) != 0 || !dns_space(line[i + kwn])) {
            continue; // comments (`#`, `;`), other keywords, `nameserverX`
        }
        i += kwn;
        while (i < n && dns_space(line[i])) {
            i++;
        }
        size_t s = i;
        while (i < n && !dns_space(line[i]) && line[i] != '#' && line[i] != ';') {
            i++;
        }
        (void)dns_add(l, line + s, i - s);
    }
}

int64_t pion_netwatch_parse_resolv_conf(const char *buf, int64_t len, uint8_t *out, int64_t cap) {
    if (len < 0 || (buf == NULL && len > 0) || cap < 0 || (out == NULL && cap > 0)) {
        return PION_NETWATCH_E_INVALID_INPUT;
    }
    dns_list l;
    l.count = 0;
    dns_parse_resolv(&l, buf, (size_t)len);
    return dns_write(&l, out, cap);
}

#if !defined(PION_NW_WINDOWS) && !defined(__ANDROID__)
// Reads at most PION_NETWATCH_RESOLV_MAX bytes of `path`; a longer file loses its last, partial line.
static int32_t dns_from_resolv_file(dns_list *l, const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        return errno_status();
    }
    char *buf = (char *)malloc(PION_NETWATCH_RESOLV_MAX + 1);
    if (buf == NULL) {
        close(fd);
        return PION_NETWATCH_E_NOMEM;
    }
    size_t got = 0;
    int32_t rc = 0;
    while (got < PION_NETWATCH_RESOLV_MAX + 1) {
        ssize_t r = read(fd, buf + got, PION_NETWATCH_RESOLV_MAX + 1 - got);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            rc = errno_status();
            break;
        }
        if (r == 0) {
            break;
        }
        got += (size_t)r;
    }
    close(fd);
    if (rc == 0) {
        if (got > PION_NETWATCH_RESOLV_MAX) {
            got = PION_NETWATCH_RESOLV_MAX;
            while (got > 0 && buf[got - 1] != '\n') {
                got--;
            }
        }
        dns_parse_resolv(l, buf, got);
    }
    free(buf);
    return rc;
}
#endif

#if defined(__ANDROID__)
#include <jni.h>

static pthread_mutex_t g_dns_android_lock = PTHREAD_MUTEX_INITIALIZER;
static JavaVM *g_dns_vm;
static jobject g_dns_ctx; // global reference to the registered Context

typedef struct {
    JavaVM *vm;
    JNIEnv *env;
    int attached;
} dns_jctx;

static int32_t dns_jenter(dns_jctx *c, JavaVM *vm) {
    c->vm = vm;
    c->env = NULL;
    c->attached = 0;
    jint r = (*vm)->GetEnv(vm, (void **)&c->env, JNI_VERSION_1_6);
    if (r == JNI_EDETACHED) {
        if ((*vm)->AttachCurrentThread(vm, &c->env, NULL) != JNI_OK) {
            c->env = NULL;
            return PION_NETWATCH_E_UNSUPPORTED;
        }
        c->attached = 1;
    } else if (r != JNI_OK) {
        c->env = NULL;
        return PION_NETWATCH_E_UNSUPPORTED;
    } else if ((*c->env)->ExceptionCheck(c->env)) {
        // The caller's own pending exception: no JNI call may run before it is handled, and it is
        // not ours to clear.
        c->env = NULL;
        return PION_NETWATCH_E_INVALID_INPUT;
    }
    if ((*c->env)->PushLocalFrame(c->env, 32) != 0) {
        (*c->env)->ExceptionClear(c->env);
        if (c->attached) {
            (*vm)->DetachCurrentThread(vm);
        }
        c->env = NULL;
        return PION_NETWATCH_E_NOMEM;
    }
    return 0;
}

// No exception may be pending here (every failure path cleared it).
static void dns_jleave(dns_jctx *c) {
    if (c->env != NULL) {
        (*c->env)->PopLocalFrame(c->env, NULL);
        if (c->attached) {
            (*c->vm)->DetachCurrentThread(c->vm);
        }
        c->env = NULL;
    }
}

static int dns_jinstance(JNIEnv *env, jthrowable t, const char *cls) {
    jclass k = (*env)->FindClass(env, cls);
    if (k == NULL) {
        (*env)->ExceptionClear(env);
        return 0;
    }
    int r = (*env)->IsInstanceOf(env, t, k) ? 1 : 0;
    (*env)->DeleteLocalRef(env, k);
    return r;
}

// 0 when no exception is pending; otherwise the exception is cleared and mapped to a status:
// OutOfMemoryError -> NOMEM, SecurityException (missing ACCESS_NETWORK_STATE) -> Os(EACCES),
// NoSuchMethodError / NoClassDefFoundError (API level too old) -> UNSUPPORTED, else Os(EIO).
static int32_t dns_jexc(JNIEnv *env) {
    if (!(*env)->ExceptionCheck(env)) {
        return 0;
    }
    jthrowable t = (*env)->ExceptionOccurred(env);
    (*env)->ExceptionClear(env);
    if (t == NULL) {
        return os_status(EIO);
    }
    int32_t rc = os_status(EIO);
    if (dns_jinstance(env, t, "java/lang/OutOfMemoryError")) {
        rc = PION_NETWATCH_E_NOMEM;
    } else if (dns_jinstance(env, t, "java/lang/SecurityException")) {
        rc = os_status(EACCES);
    } else if (dns_jinstance(env, t, "java/lang/NoSuchMethodError") ||
               dns_jinstance(env, t, "java/lang/NoClassDefFoundError")) {
        rc = PION_NETWATCH_E_UNSUPPORTED;
    }
    (*env)->DeleteLocalRef(env, t);
    return rc;
}

// Checks for a pending exception after every JNI call; a NULL result without one is `nullrc`.
#define DNS_JCHECK(env, x, nullrc)                                                                      \
    do {                                                                                                \
        int32_t jrc_ = dns_jexc(env);                                                                   \
        if (jrc_ != 0) {                                                                                \
            return jrc_;                                                                                \
        }                                                                                               \
        if ((x) == NULL) {                                                                              \
            return (nullrc);                                                                            \
        }                                                                                               \
    } while (0)

int pion_netwatch_android_register(void *java_vm, void *app_context) {
    if (java_vm == NULL || app_context == NULL) {
        return PION_NETWATCH_E_INVALID_INPUT;
    }
    JavaVM *vm = (JavaVM *)java_vm;
    dns_jctx c;
    int32_t rc = dns_jenter(&c, vm);
    if (rc != 0) {
        return rc;
    }
    JNIEnv *env = c.env;
    jobject g = (*env)->NewGlobalRef(env, (jobject)app_context);
    rc = dns_jexc(env);
    if (rc == 0 && g == NULL) {
        rc = PION_NETWATCH_E_NOMEM;
    }
    if (rc == 0) {
        pthread_mutex_lock(&g_dns_android_lock);
        jobject old = g_dns_ctx;
        g_dns_vm = vm;
        g_dns_ctx = g;
        pthread_mutex_unlock(&g_dns_android_lock);
        // Readers take their own local reference under the lock, so the old one can go now.
        if (old != NULL) {
            (*env)->DeleteGlobalRef(env, old);
        }
    }
    dns_jleave(&c);
    return rc;
}

// Context.getSystemService("connectivity") -> getActiveNetwork() -> getLinkProperties(net)
// -> getDnsServers() -> InetAddress.getHostAddress() for each.
static int32_t dns_android_query(JNIEnv *env, jobject ctx, dns_list *l) {
    jclass ctx_cls = (*env)->FindClass(env, "android/content/Context");
    DNS_JCHECK(env, ctx_cls, PION_NETWATCH_E_UNSUPPORTED);
    jmethodID get_svc = (*env)->GetMethodID(env, ctx_cls, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
    DNS_JCHECK(env, get_svc, PION_NETWATCH_E_UNSUPPORTED);
    jstring name = (*env)->NewStringUTF(env, "connectivity");
    DNS_JCHECK(env, name, PION_NETWATCH_E_NOMEM);
    jobject cm = (*env)->CallObjectMethod(env, ctx, get_svc, name);
    DNS_JCHECK(env, cm, PION_NETWATCH_E_UNSUPPORTED);
    jclass cm_cls = (*env)->FindClass(env, "android/net/ConnectivityManager");
    DNS_JCHECK(env, cm_cls, PION_NETWATCH_E_UNSUPPORTED);
    jmethodID active = (*env)->GetMethodID(env, cm_cls, "getActiveNetwork", "()Landroid/net/Network;");
    DNS_JCHECK(env, active, PION_NETWATCH_E_UNSUPPORTED);
    jmethodID link_props =
        (*env)->GetMethodID(env, cm_cls, "getLinkProperties", "(Landroid/net/Network;)Landroid/net/LinkProperties;");
    DNS_JCHECK(env, link_props, PION_NETWATCH_E_UNSUPPORTED);
    jobject net = (*env)->CallObjectMethod(env, cm, active);
    DNS_JCHECK(env, net, 0); // no active network: no DNS servers
    jobject lp = (*env)->CallObjectMethod(env, cm, link_props, net);
    DNS_JCHECK(env, lp, 0); // the network went away meanwhile
    jclass lp_cls = (*env)->FindClass(env, "android/net/LinkProperties");
    DNS_JCHECK(env, lp_cls, PION_NETWATCH_E_UNSUPPORTED);
    jmethodID get_dns = (*env)->GetMethodID(env, lp_cls, "getDnsServers", "()Ljava/util/List;");
    DNS_JCHECK(env, get_dns, PION_NETWATCH_E_UNSUPPORTED);
    jobject list = (*env)->CallObjectMethod(env, lp, get_dns);
    DNS_JCHECK(env, list, 0);
    jclass list_cls = (*env)->FindClass(env, "java/util/List");
    DNS_JCHECK(env, list_cls, PION_NETWATCH_E_UNSUPPORTED);
    jmethodID size = (*env)->GetMethodID(env, list_cls, "size", "()I");
    DNS_JCHECK(env, size, PION_NETWATCH_E_UNSUPPORTED);
    jmethodID get = (*env)->GetMethodID(env, list_cls, "get", "(I)Ljava/lang/Object;");
    DNS_JCHECK(env, get, PION_NETWATCH_E_UNSUPPORTED);
    jclass ia_cls = (*env)->FindClass(env, "java/net/InetAddress");
    DNS_JCHECK(env, ia_cls, PION_NETWATCH_E_UNSUPPORTED);
    jmethodID host = (*env)->GetMethodID(env, ia_cls, "getHostAddress", "()Ljava/lang/String;");
    DNS_JCHECK(env, host, PION_NETWATCH_E_UNSUPPORTED);
    jint n = (*env)->CallIntMethod(env, list, size);
    int32_t rc = dns_jexc(env);
    if (rc != 0) {
        return rc;
    }
    for (jint i = 0; i < n; i++) {
        jobject addr = (*env)->CallObjectMethod(env, list, get, i);
        rc = dns_jexc(env);
        if (rc != 0) {
            return rc;
        }
        if (addr == NULL) {
            continue;
        }
        jstring text = (jstring)(*env)->CallObjectMethod(env, addr, host);
        rc = dns_jexc(env);
        if (rc != 0) {
            return rc;
        }
        if (text != NULL) {
            const char *s = (*env)->GetStringUTFChars(env, text, NULL);
            rc = dns_jexc(env);
            if (rc != 0) {
                return rc;
            }
            if (s == NULL) {
                return PION_NETWATCH_E_NOMEM;
            }
            (void)dns_add(l, s, strlen(s));
            (*env)->ReleaseStringUTFChars(env, text, s);
            (*env)->DeleteLocalRef(env, text);
        }
        (*env)->DeleteLocalRef(env, addr);
    }
    return 0;
}

static int32_t dns_platform(dns_list *l) {
    pthread_mutex_lock(&g_dns_android_lock);
    JavaVM *vm = g_dns_vm;
    pthread_mutex_unlock(&g_dns_android_lock);
    if (vm == NULL) {
        return PION_NETWATCH_E_NOT_INITIALIZED;
    }
    dns_jctx c;
    int32_t rc = dns_jenter(&c, vm);
    if (rc != 0) {
        return rc;
    }
    JNIEnv *env = c.env;
    pthread_mutex_lock(&g_dns_android_lock);
    jobject ctx = (*env)->NewLocalRef(env, g_dns_ctx);
    pthread_mutex_unlock(&g_dns_android_lock);
    rc = dns_jexc(env);
    if (rc == 0) {
        rc = ctx == NULL ? PION_NETWATCH_E_NOT_INITIALIZED : dns_android_query(env, ctx, l);
    }
    (*env)->ExceptionClear(env); // never leave the frame with a pending exception
    dns_jleave(&c);
    return rc;
}

#else // !__ANDROID__

int pion_netwatch_android_register(void *java_vm, void *app_context) {
    (void)java_vm;
    (void)app_context;
    return PION_NETWATCH_E_UNSUPPORTED;
}

#if defined(PION_NW_APPLE)
#include <resolv.h>

// libresolv's per-call resolver state (thread-safe, unlike `res_init`): Darwin fills it from the
// system DNS configuration of the primary service. `/etc/resolv.conf` (written by configd) is the
// fallback when that fails.
static int32_t dns_platform(dns_list *l) {
    struct __res_state st;
    memset(&st, 0, sizeof(st));
    if (res_ninit(&st) != 0) {
        res_ndestroy(&st);
        return dns_from_resolv_file(l, "/etc/resolv.conf");
    }
    union res_sockaddr_union sv[PION_NETWATCH_DNS_MAX];
    memset(sv, 0, sizeof(sv));
    int n = res_getservers(&st, sv, PION_NETWATCH_DNS_MAX);
    for (int i = 0; i < n; i++) {
        if (sv[i].sin.sin_family == AF_INET) {
            (void)dns_add_bytes(l, 4, (const uint8_t *)&sv[i].sin.sin_addr, NULL);
        } else if (sv[i].sin6.sin6_family == AF_INET6) {
            char zone[IF_NAMESIZE + 1];
            zone[0] = '\0';
            uint32_t scope = sv[i].sin6.sin6_scope_id;
            if (scope != 0 && if_indextoname(scope, zone) == NULL) {
                snprintf(zone, sizeof(zone), "%u", (unsigned)scope);
            }
            (void)dns_add_bytes(l, 6, (const uint8_t *)&sv[i].sin6.sin6_addr, zone);
        }
    }
    res_ndestroy(&st);
    return 0;
}

#elif defined(PION_NW_WINDOWS)

// Win32's site-local placeholder resolvers, reported by adapters without a configured server.
static int dns_win_placeholder(const uint8_t *b) {
    static const uint8_t pfx[15] = {0xfe, 0xc0, 0, 0, 0, 0, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 0};
    return memcmp(b, pfx, 15) == 0 && b[15] >= 1 && b[15] <= 3;
}

typedef struct {
    ULONG metric;
    uint32_t order;
    int family;
    uint32_t scope;
    uint8_t ip[16];
} dns_win_cand;

// Servers of every adapter that is up (not loopback), ordered by the adapter's interface metric
// for that address family (lower first), then by adapter and server order.
static int32_t dns_platform(dns_list *l) {
    int32_t status = 0;
    ULONG flags = GAA_FLAG_SKIP_UNICAST | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_FRIENDLY_NAME;
    IP_ADAPTER_ADDRESSES *head = win_adapters_flags(flags, &status);
    if (head == NULL) {
        return status;
    }
    size_t total = 0;
    for (IP_ADAPTER_ADDRESSES *a = head; a != NULL; a = a->Next) {
        for (IP_ADAPTER_DNS_SERVER_ADDRESS *d = a->FirstDnsServerAddress; d != NULL; d = d->Next) {
            total++;
        }
    }
    dns_win_cand *c = total > 0 ? (dns_win_cand *)malloc(total * sizeof(dns_win_cand)) : NULL;
    if (total > 0 && c == NULL) {
        free(head);
        return PION_NETWATCH_E_NOMEM;
    }
    size_t n = 0;
    uint32_t order = 0;
    for (IP_ADAPTER_ADDRESSES *a = head; a != NULL; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) {
            continue;
        }
        for (IP_ADAPTER_DNS_SERVER_ADDRESS *d = a->FirstDnsServerAddress; d != NULL; d = d->Next) {
            const SOCKADDR *sa = d->Address.lpSockaddr;
            if (sa == NULL || n >= total) {
                continue;
            }
            dns_win_cand *e = &c[n];
            if (sa->sa_family == AF_INET && d->Address.iSockaddrLength >= (INT)sizeof(SOCKADDR_IN)) {
                memcpy(e->ip, &((const SOCKADDR_IN *)sa)->sin_addr, 4);
                e->family = 4;
                e->scope = 0;
                e->metric = a->Ipv4Metric;
            } else if (sa->sa_family == AF_INET6 && d->Address.iSockaddrLength >= (INT)sizeof(SOCKADDR_IN6)) {
                const SOCKADDR_IN6 *s6 = (const SOCKADDR_IN6 *)sa;
                memcpy(e->ip, &s6->sin6_addr, 16);
                if (dns_win_placeholder(e->ip)) {
                    continue;
                }
                e->family = 6;
                // Only link-local servers need their zone.
                e->scope = (e->ip[0] == 0xfe && (e->ip[1] & 0xc0) == 0x80) ? s6->sin6_scope_id : 0;
                e->metric = a->Ipv6Metric;
            } else {
                continue;
            }
            e->order = order++;
            n++;
        }
    }
    free(head);
    // Stable insertion sort by metric (lists are a handful of entries).
    for (size_t i = 1; i < n; i++) {
        dns_win_cand t = c[i];
        size_t j = i;
        while (j > 0 && c[j - 1].metric > t.metric) {
            c[j] = c[j - 1];
            j--;
        }
        c[j] = t;
    }
    for (size_t i = 0; i < n; i++) {
        char zone[12];
        zone[0] = '\0';
        if (c[i].scope != 0) {
            snprintf(zone, sizeof(zone), "%lu", (unsigned long)c[i].scope);
        }
        (void)dns_add_bytes(l, c[i].family, c[i].ip, zone);
    }
    free(c);
    return 0;
}

#else // Linux, BSD and other POSIX systems: the libc resolver's own configuration file

static int32_t dns_platform(dns_list *l) { return dns_from_resolv_file(l, "/etc/resolv.conf"); }

#endif
#endif // __ANDROID__

int64_t pion_netwatch_system_dns(uint8_t *out, int64_t cap) {
    if (cap < 0 || (out == NULL && cap > 0)) {
        return PION_NETWATCH_E_INVALID_INPUT;
    }
    dns_list l;
    l.count = 0;
    int32_t rc = dns_platform(&l);
    if (rc != 0) {
        return rc;
    }
    return dns_write(&l, out, cap);
}
