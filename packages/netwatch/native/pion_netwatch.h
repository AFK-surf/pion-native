#ifndef PION_NATIVE_NETWATCH_H
#define PION_NATIVE_NETWATCH_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Cross-platform C11 bridge for network interface snapshots, default route lookup and network
// change monitoring (Linux/Android, macOS/iOS, FreeBSD/OpenBSD/NetBSD/DragonFly, Windows).
//
//   Linux / Android   AF_NETLINK NETLINK_ROUTE: RTM_GETLINK + RTM_GETADDR (IFA_FLAGS) snapshots,
//                     RTM_GETROUTE default route, multicast groups for change monitoring.
//   macOS / iOS / BSD getifaddrs + SIOCGIFAFLAG_IN6 snapshots, sysctl(CTL_NET, PF_ROUTE) routing
//                     table dump for the default route, a PF_ROUTE socket for change monitoring.
//   Windows           IP Helper only (GetAdaptersAddresses, GetIpForwardTable2,
//                     NotifyRouteChange2, NotifyUnicastIpAddressChange); never WMI.
//
// Monitor handles encode a 16-bit slot index and a 47-bit monotonic generation (never a raw
// descriptor). Every operation validates the handle and bumps the slot's in-flight count with one
// compare-and-swap on a packed `generation | closing | inflight` word; `close` marks the slot
// closing, wakes every blocked poller through the monitor's wake descriptor (eventfd / self-pipe /
// Win32 event), waits on the table condition variable until in-flight operations drain, and only
// then releases the kernel objects. Slots retire instead of wrapping their generation.
//
// Addresses cross the boundary as `family` (4 or 6) plus the 16 address bytes as two big-endian
// 64-bit halves (`hi`, `lo`; IPv4 is `hi = 0`, `lo = a<<24|b<<16|c<<8|d`). All records are
// little-endian.

// Negative status codes. OS errors are `PION_NETWATCH_E_OS_BASE - errno` (Windows: Win32 error).
#define PION_NETWATCH_E_BAD_HANDLE    (-2)
#define PION_NETWATCH_E_INVALID_INPUT (-3)
#define PION_NETWATCH_E_NOMEM         (-4)
#define PION_NETWATCH_E_TABLE_FULL    (-5)
#define PION_NETWATCH_E_UNSUPPORTED   (-6)
#define PION_NETWATCH_E_PROTOCOL      (-7)
#define PION_NETWATCH_E_OS_BASE       (-1000)

// Interface flags (POSIX values; Windows derives them from the adapter state).
#define PION_NETWATCH_IFF_UP          0x1
#define PION_NETWATCH_IFF_BROADCAST   0x2
#define PION_NETWATCH_IFF_LOOPBACK    0x8
#define PION_NETWATCH_IFF_POINTOPOINT 0x10
#define PION_NETWATCH_IFF_RUNNING     0x40
#define PION_NETWATCH_IFF_MULTICAST   0x8000

// IPv6 address state bits in an address record.
#define PION_NETWATCH_V6_DEPRECATED 0x1
#define PION_NETWATCH_V6_TEMPORARY  0x2
#define PION_NETWATCH_V6_TENTATIVE  0x4
#define PION_NETWATCH_V6_DUPLICATED 0x8
#define PION_NETWATCH_V6_PERMANENT  0x10

// Route record (PION_NETWATCH_ROUTE_SIZE bytes, then `name_len` name bytes):
//   0 i32 present (0/1)   4 u32 interface_index   8 i32 gateway_family (0 none, 4, 6)
//   12 u32 gateway_scope_id   16 i64 gateway_hi   24 i64 gateway_lo   32 i32 name_len  36 i32 0
#define PION_NETWATCH_ROUTE_SIZE 40

// Snapshot layout written by `pion_netwatch_snapshot`:
//   header  : 0 i32 version (1)  4 i32 interface_count  8 route record (40 bytes)
//             48 i32 reserved (0)  52 i32 reserved (0), then the default-route name padded to 8
//   per interface (PION_NETWATCH_IFACE_SIZE bytes, then the name padded to 8, then the addresses):
//             0 u32 index  4 u32 flags  8 i32 name_len  12 i32 addr_count  16 i32 has_mac
//             20 u8[6] mac  26 u8[2] 0  28 i32 0
//   per address (PION_NETWATCH_ADDR_SIZE bytes):
//             0 i32 family  4 i32 prefix_len  8 i64 hi  16 i64 lo  24 u32 scope_id  28 u32 v6 flags
// Interfaces are sorted by index; each interface's addresses are IPv4 first, then IPv6, each
// sorted by address bytes.
#define PION_NETWATCH_HEADER_SIZE 56
#define PION_NETWATCH_IFACE_SIZE  32
#define PION_NETWATCH_ADDR_SIZE   32

// Writes the snapshot into `out[0, cap)` and returns its total size. When the result exceeds `cap`
// nothing usable was written: grow the buffer to at least the returned size and call again.
// Returns a negative status on failure.
int64_t pion_netwatch_snapshot(uint8_t *out, int64_t cap);

// Looks up the default route (IPv4 first, then IPv6). Writes a route record plus the interface
// name into `out` (`cap` must be at least PION_NETWATCH_ROUTE_SIZE + 256) and returns 1, returns 0
// when there is no default route, or a negative status.
int32_t pion_netwatch_default_route(uint8_t *out, int64_t cap);

// Opens a network change monitor (link, address, route and rule changes).
int64_t pion_netwatch_monitor_open(void);
// Waits up to `timeout_ms` (-1: until a change or close; 0: a non-blocking check) for an
// interesting change. Returns 1 on change, 0 on timeout, or a negative status
// (PION_NETWATCH_E_BAD_HANDLE once a concurrent close starts).
int32_t pion_netwatch_monitor_poll(int64_t mon, int32_t timeout_ms);
// Reports a potential change detected elsewhere: the next (or a blocked) poll returns 1.
int32_t pion_netwatch_monitor_wake(int64_t mon);
int32_t pion_netwatch_monitor_close(int64_t mon);
// Classifies `len` bytes of kernel change messages with the monitor's state, as if they had been
// read from its socket: Linux netlink messages, BSD routing socket messages. Returns 1 when one
// of them is an interesting change, 0 when none is, or a negative status
// (PION_NETWATCH_E_UNSUPPORTED on Windows).
int32_t pion_netwatch_monitor_feed(int64_t mon, const uint8_t *msgs, int64_t len);
// Same as `pion_netwatch_monitor_feed`, but always parses Linux netlink route messages (so the
// netlink classifier and its address cache are testable on every platform).
int32_t pion_netwatch_monitor_feed_netlink(int64_t mon, const uint8_t *msgs, int64_t len);

// BSD routing-message address parser (`parse_addrs`), exposed as a pure function for tests.
// `align` is the kernel sockaddr alignment (4 on Darwin, sizeof(long) on FreeBSD/OpenBSD);
// `darwin` selects Darwin's handling of kernel-form fillers. Writes up to `max` records of
// PION_NETWATCH_RTADDR_SIZE bytes:
//   0 i32 kind (1 link, 2 inet4, 3 inet6, 4 other)  4 i32 index or family  8 u8[16] ip
//   24 u32 zone  28 i32 name_len  32 u8[16] name  48 i32 lladdr_len  52 u8[12] lladdr
// Returns the record count or a negative status.
#define PION_NETWATCH_RTADDR_SIZE 64
int32_t pion_netwatch_route_parse_addrs(
    int32_t attrs,
    int32_t align,
    int32_t darwin,
    const uint8_t *data,
    int64_t len,
    uint8_t *out,
    int32_t max);

// Default-route selection over a native routing table dump (`sysctl(NET_RT_DUMP[2])` format), for
// tests: writes a route record like `pion_netwatch_default_route` (without a name) and returns 1,
// 0 when there is none, or PION_NETWATCH_E_UNSUPPORTED off Darwin/BSD.
int32_t pion_netwatch_route_find_default(const uint8_t *rib, int64_t len, uint8_t *out, int64_t cap);

// Finds the interface of the first `default via ... dev <name>` line of `ip route` output
// (Android). Returns 1 and the name's offset/length, or 0.
int32_t pion_netwatch_parse_ip_route(const uint8_t *text, int64_t len, int64_t *name_off, int64_t *name_len);

// 1 Linux/Android, 2 macOS/iOS, 3 FreeBSD/OpenBSD/NetBSD/DragonFly, 4 Windows, 0 other.
int32_t pion_netwatch_platform(void);

// `is_interesting_interface`: 0 for interfaces whose churn is ignored (Darwin/BSD `awdl*`,
// `llw*`, `ipsec*`), else 1.
int32_t pion_netwatch_is_interesting_interface(const uint8_t *name, int64_t len);

// Monotonic clock in nanoseconds.
int64_t pion_netwatch_monotonic_ns(void);

// Human-readable message for a status code (malloc'd, free with pion_netwatch_free).
void *pion_netwatch_strerror(int32_t code, int64_t *out_len);
void pion_netwatch_free(void *ptr);

#ifdef __cplusplus
}
#endif

#endif // PION_NATIVE_NETWATCH_H
