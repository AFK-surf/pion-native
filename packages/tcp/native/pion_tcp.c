// Cross-platform C11 FFI bridge for non-blocking TCP client streams. See pion_tcp.h.
//
// Handle safety: handles are `generation << 16 | (slot + 1)`; each slot carries one atomic word
// `generation << 17 | closing << 16 | inflight`, so a call validates and pins a handle with a
// single compare-and-swap. A close sets `closing`, makes the pollers let go, waits on the table
// condition variable (under `g_table_lock`) until `inflight` drains, then closes the descriptor.
//
// Locks: `g_table_lock`, each poller's lock and each job's lock are leaves. No two of them are ever
// held together, in either order.

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "pion_tcp.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#define PION_TCP_APPLE 1
#endif
#if defined(__linux__)
#define PION_TCP_LINUX 1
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
#include <windows.h>
#include <process.h>

typedef SOCKET pion_tcpio_fd_t;
#define PION_TCP_BAD_FD INVALID_SOCKET
#define PION_TCP_SEND_FLAGS 0
typedef SRWLOCK pion_tcpio_lock_t;
typedef CONDITION_VARIABLE pion_tcpio_cond_t;
#define PION_TCP_LOCK_INIT SRWLOCK_INIT
#define PION_TCP_COND_INIT CONDITION_VARIABLE_INIT
static void pion_tcpio_lock(pion_tcpio_lock_t *l) { AcquireSRWLockExclusive(l); }
static void pion_tcpio_unlock(pion_tcpio_lock_t *l) { ReleaseSRWLockExclusive(l); }
static void pion_tcpio_cond_wait(pion_tcpio_cond_t *c, pion_tcpio_lock_t *l) {
    SleepConditionVariableSRW(c, l, INFINITE, 0);
}
static void pion_tcpio_cond_broadcast(pion_tcpio_cond_t *c) { WakeAllConditionVariable(c); }

#else // POSIX

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#if defined(PION_TCP_APPLE)
#include <sys/event.h>
#endif
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

// Never raise SIGPIPE from a write (Apple sets SO_NOSIGPIPE on the socket).
#if defined(MSG_NOSIGNAL)
#define PION_TCP_SEND_FLAGS MSG_NOSIGNAL
#else
#define PION_TCP_SEND_FLAGS 0
#endif

typedef int pion_tcpio_fd_t;
#define PION_TCP_BAD_FD (-1)
typedef pthread_mutex_t pion_tcpio_lock_t;
typedef pthread_cond_t pion_tcpio_cond_t;
#define PION_TCP_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define PION_TCP_COND_INIT PTHREAD_COND_INITIALIZER
static void pion_tcpio_lock(pion_tcpio_lock_t *l) { pthread_mutex_lock(l); }
static void pion_tcpio_unlock(pion_tcpio_lock_t *l) { pthread_mutex_unlock(l); }
static void pion_tcpio_cond_wait(pion_tcpio_cond_t *c, pion_tcpio_lock_t *l) { pthread_cond_wait(c, l); }
static void pion_tcpio_cond_broadcast(pion_tcpio_cond_t *c) { pthread_cond_broadcast(c); }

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
#else
static uint64_t a_load64(volatile uint64_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static void a_store64(volatile uint64_t *p, uint64_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static int a_cas64(volatile uint64_t *p, uint64_t *expected, uint64_t desired) {
    return __atomic_compare_exchange_n(p, expected, desired, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static uint64_t a_fetch_sub64(volatile uint64_t *p, uint64_t v) {
    return __atomic_fetch_sub(p, v, __ATOMIC_ACQ_REL);
}
#endif

// Where the tests can make a system call fail.
typedef enum pion_tcpio_fault {
    FAULT_NET = 1, // starting the socket library (Windows)
    FAULT_LOCK,    // making a lock
    FAULT_CLOCK,   // reading the clock
    FAULT_CONNECT, // starting a connection attempt
    FAULT_FINISH,  // the outcome of an attempt
    FAULT_WAIT     // waiting for the attempts
} pion_tcpio_fault_t;

#if defined(PION_TCP_TESTING)
// `site` passes `skip` more times and then fails with `error` until this is called again (site 0: no
// fault). All three share one word, so a change is never seen in part.
static volatile uint64_t g_test_fault = 0; // site << 56 | skip << 32 | error
void pion_tcpio_test_set_fault(int32_t site, int32_t error, int32_t skip);
void pion_tcpio_test_set_fault(int32_t site, int32_t error, int32_t skip) {
    a_store64(&g_test_fault, (uint64_t)(uint32_t)site << 56 | (uint64_t)(uint32_t)skip << 32 | (uint32_t)error);
}
// Whoever comes to a site calls this first, and only then sees whether it fails there.
typedef void (*pion_tcpio_test_visitor_t)(int32_t site);
static pion_tcpio_test_visitor_t g_test_visitor = NULL;
void pion_tcpio_test_set_visitor(pion_tcpio_test_visitor_t fn);
void pion_tcpio_test_set_visitor(pion_tcpio_test_visitor_t fn) { __atomic_store_n(&g_test_visitor, fn, __ATOMIC_SEQ_CST); }
static int fault_at(pion_tcpio_fault_t site) {
    pion_tcpio_test_visitor_t visit = __atomic_load_n(&g_test_visitor, __ATOMIC_SEQ_CST);
    if (visit != NULL) {
        visit((int32_t)site);
    }
    uint64_t w = a_load64(&g_test_fault);
    do {
        if (w >> 56 != (uint64_t)site) {
            return 0;
        }
        if ((w >> 32 & 0xFFFFFFu) == 0) {
            return (int)(uint32_t)w;
        }
    } while (!a_cas64(&g_test_fault, &w, w - ((uint64_t)1 << 32)));
    return 0;
}
#else
static int fault_at(pion_tcpio_fault_t site) {
    (void)site;
    return 0;
}
#endif

// Returns 0 or an OS error.
static int lock_init(pion_tcpio_lock_t *l) {
    int e = fault_at(FAULT_LOCK);
    if (e != 0) {
        return e;
    }
#if defined(_WIN32)
    InitializeSRWLock(l);
    return 0;
#else
    return pthread_mutex_init(l, NULL);
#endif
}

// ---------------------------------------------------------------------------------------------
// Handle table
// ---------------------------------------------------------------------------------------------

#define PION_TCP_MAX_SLOTS    4096u
#define PION_TCP_MAX_GEN      (((uint64_t)1u << 47) - 1u)
// The low 16 bits of a handle name a slot of one table only: streams, dials and lookups have the
// numbers from FIRST_SLOT on and pollers those from FIRST_POLLER on, so a call given a handle of the
// other table refuses it whatever its generation.
#define PION_TCP_FIRST_SLOT   1u
#define PION_TCP_FIRST_POLLER (PION_TCP_FIRST_SLOT + PION_TCP_MAX_SLOTS)
_Static_assert(PION_TCP_FIRST_POLLER + PION_TCP_MAX_POLLERS <= 0x10000u, "slot numbers have 16 bits");
#define PION_TCP_ST_CLOSING   ((uint64_t)1u << 16)
#define PION_TCP_ST_INFLIGHT  ((uint64_t)0xFFFFu)
#define PION_TCP_ST_GEN_SHIFT 17

typedef struct pion_tcpio_addr {
    int32_t family; // 4 or 6
    int32_t port;
    int64_t hi;
    int64_t lo;
    uint32_t scope;
} pion_tcpio_addr_t;

typedef enum pion_tcpio_kind { KIND_STREAM = 1, KIND_DIAL, KIND_LOOKUP } pion_tcpio_kind_t;

typedef struct pion_tcpio_job pion_tcpio_job_t;

// What a slot holds. It does not change between the slot's publication and the drain of its close.
typedef struct pion_tcpio_item {
    pion_tcpio_kind_t kind;
    pion_tcpio_fd_t fd;               // KIND_STREAM
    pion_tcpio_addr_t local;          // KIND_STREAM
    pion_tcpio_addr_t peer;           // KIND_STREAM
    pion_tcpio_job_t *job;            // the others: one reference
} pion_tcpio_item_t;

#define PION_TCP_MAX_CLOSE_WATCHERS 16

typedef void (*pion_tcpio_wake_fn_t)(int64_t arg);

typedef struct pion_tcpio_wake_ops {
    pion_tcpio_wake_fn_t wake;
} pion_tcpio_wake_ops_t;

typedef struct pion_tcpio_close_watcher {
    pion_tcpio_wake_fn_t wake;
    int64_t arg;
} pion_tcpio_close_watcher_t;

typedef struct pion_tcpio_foreign_ops {
    size_t struct_size; // MUST equal `sizeof(pion_udp_foreign_ops_t)`
    void *(*pin)(int64_t handle, uintptr_t *out_fd, int *out_closing, int *out_overloaded);
    void (*unpin)(void *pin);
    int (*is_gone)(int64_t handle);
    int32_t (*watch_close)(int64_t handle, pion_tcpio_wake_fn_t wake, int64_t arg);
    void (*unwatch_close)(int64_t handle, pion_tcpio_wake_fn_t wake, int64_t arg);
} pion_tcpio_foreign_ops_t;

typedef struct pion_tcpio_slot {
    volatile uint64_t state;        // generation << 17 | closing << 16 | inflight
    pion_tcpio_item_t it;
    uint64_t gen;                   // last generation handed out (g_table_lock)
    uint8_t in_use;                 // g_table_lock
    uint8_t retired;                // g_table_lock
    uint8_t watcher_count;          // g_table_lock
    pion_tcpio_close_watcher_t watchers[PION_TCP_MAX_CLOSE_WATCHERS]; // g_table_lock
} pion_tcpio_slot_t;

static pion_tcpio_lock_t g_table_lock = PION_TCP_LOCK_INIT;
static pion_tcpio_cond_t g_table_cond = PION_TCP_COND_INIT;
static pion_tcpio_slot_t g_slots[PION_TCP_MAX_SLOTS];

// `first`: the number of the table's slot 0.
static int64_t encode_handle(uint32_t first, uint32_t slot, uint64_t gen) {
    return (int64_t)((gen << 16) | (uint64_t)(first + slot));
}

static int decode_handle_in(int64_t h, uint32_t first, uint32_t max_slots, uint32_t *out_slot, uint64_t *out_gen) {
    if (h <= 0) {
        return 0;
    }
    uint64_t u = (uint64_t)h;
    uint32_t raw_slot = (uint32_t)(u & 0xFFFFu);
    uint64_t gen = u >> 16;
    if (raw_slot < first || raw_slot - first >= max_slots || gen == 0 || gen > PION_TCP_MAX_GEN) {
        return 0;
    }
    *out_slot = raw_slot - first;
    *out_gen = gen;
    return 1;
}

// Pins generation `gen` of a state word (one CAS). Returns 0 when it is stale, closing or saturated.
static int pin_state(volatile uint64_t *state, uint64_t gen) {
    uint64_t st = a_load64(state);
    for (;;) {
        if ((st >> PION_TCP_ST_GEN_SHIFT) != gen ||
            (st & PION_TCP_ST_CLOSING) != 0 ||
            (st & PION_TCP_ST_INFLIGHT) == PION_TCP_ST_INFLIGHT) {
            return 0;
        }
        if (a_cas64(state, &st, st + 1u)) {
            return 1;
        }
    }
}

// Takes g_table_lock when it drops the last pin of a closing handle: never call it with a poller
// lock held.
static void unpin_state(volatile uint64_t *state) {
    uint64_t prev = a_fetch_sub64(state, 1u);
    if ((prev & PION_TCP_ST_CLOSING) != 0 && (prev & PION_TCP_ST_INFLIGHT) == 1u) {
        // The closer checks `inflight` under g_table_lock before waiting, so broadcasting under
        // the same lock after the decrement cannot lose the wakeup.
        pion_tcpio_lock(&g_table_lock);
        pion_tcpio_cond_broadcast(&g_table_cond);
        pion_tcpio_unlock(&g_table_lock);
    }
}

static int state_closing(volatile uint64_t *state) { return (a_load64(state) & PION_TCP_ST_CLOSING) != 0; }

// Pins a live handle of that kind. Returns NULL for forged, stale, closing or saturated handles.
static pion_tcpio_slot_t *acquire(int64_t h, pion_tcpio_kind_t kind) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (!decode_handle_in(h, PION_TCP_FIRST_SLOT, PION_TCP_MAX_SLOTS, &idx, &gen) || !pin_state(&g_slots[idx].state, gen)) {
        return NULL;
    }
    pion_tcpio_slot_t *s = &g_slots[idx];
    if (s->it.kind != kind) {
        unpin_state(&s->state);
        return NULL;
    }
    return s;
}

static void release(pion_tcpio_slot_t *s) { unpin_state(&s->state); }

static int slot_closing(pion_tcpio_slot_t *s) { return state_closing(&s->state); }

// Whether `h` no longer names an open stream (closed, closing, or its slot reused).
static int stream_gone(int64_t h) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (!decode_handle_in(h, PION_TCP_FIRST_SLOT, PION_TCP_MAX_SLOTS, &idx, &gen)) {
        return 1;
    }
    uint64_t st = a_load64(&g_slots[idx].state);
    return (st >> PION_TCP_ST_GEN_SHIFT) != gen || (st & PION_TCP_ST_CLOSING) != 0;
}

// Returns a new handle to `it`, which the table then owns, or PION_TCP_E_TABLE_FULL.
static int64_t publish(const pion_tcpio_item_t *it) {
    int64_t handle = PION_TCP_E_TABLE_FULL;
    pion_tcpio_lock(&g_table_lock);
    for (uint32_t i = 0; i < PION_TCP_MAX_SLOTS; i++) {
        pion_tcpio_slot_t *s = &g_slots[i];
        if (s->in_use || s->retired) {
            continue;
        }
        uint64_t gen = ++s->gen;
        s->it = *it;
        s->in_use = 1;
        s->watcher_count = 0;
        // Publishing the generation (release) makes the fields above visible to acquire().
        a_store64(&s->state, gen << PION_TCP_ST_GEN_SHIFT);
        handle = encode_handle(PION_TCP_FIRST_SLOT, i, gen);
        break;
    }
    pion_tcpio_unlock(&g_table_lock);
    return handle;
}

static void pollers_notify_closing(int64_t stream);

// Ends handle `h` of that kind: every other use is refused from here on, and once those in progress
// have drained, what it held moves to `*out`. Returns 0 or PION_TCP_E_BAD_HANDLE.
static int32_t retract(int64_t h, pion_tcpio_kind_t kind, pion_tcpio_item_t *out) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (!decode_handle_in(h, PION_TCP_FIRST_SLOT, PION_TCP_MAX_SLOTS, &idx, &gen)) {
        return PION_TCP_E_BAD_HANDLE;
    }
    pion_tcpio_slot_t *s = &g_slots[idx];
    pion_tcpio_lock(&g_table_lock);
    uint64_t st = a_load64(&s->state);
    do {
        if (!s->in_use || (st >> PION_TCP_ST_GEN_SHIFT) != gen || (st & PION_TCP_ST_CLOSING) != 0 ||
            s->it.kind != kind) {
            pion_tcpio_unlock(&g_table_lock);
            return PION_TCP_E_BAD_HANDLE;
        }
    } while (!a_cas64(&s->state, &st, st | PION_TCP_ST_CLOSING));
    if (kind == KIND_STREAM) {
        // Make the pollers watching the stream drop their pins. No poller lock is ever taken under
        // g_table_lock; the slot cannot be reused meanwhile (`in_use` stays set and `closing`
        // refuses every other close and pin).
        pion_tcpio_close_watcher_t watchers[PION_TCP_MAX_CLOSE_WATCHERS];
        uint8_t wcount = s->watcher_count;
        for (uint8_t i = 0; i < wcount; i++) {
            watchers[i] = s->watchers[i];
        }
        s->watcher_count = 0;
        pion_tcpio_unlock(&g_table_lock);
        pollers_notify_closing(h);
        for (uint8_t i = 0; i < wcount; i++) {
            if (watchers[i].wake != NULL) {
                watchers[i].wake(watchers[i].arg);
            }
        }
        pion_tcpio_lock(&g_table_lock);
    }
    while ((a_load64(&s->state) & PION_TCP_ST_INFLIGHT) != 0) {
        pion_tcpio_cond_wait(&g_table_cond, &g_table_lock);
    }
    *out = s->it;
    memset(&s->it, 0, sizeof(s->it));
    s->it.fd = PION_TCP_BAD_FD;
    s->in_use = 0;
    if (gen >= PION_TCP_MAX_GEN) {
        s->retired = 1;
    }
    pion_tcpio_unlock(&g_table_lock);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------------------------

#if defined(_WIN32)
#define PION_TCP_SYS_REFUSED WSAECONNREFUSED
#define PION_TCP_SYS_NO_ADDR WSAEADDRNOTAVAIL
static int last_error(void) { return WSAGetLastError(); }
static int is_would_block(int e) { return e == WSAEWOULDBLOCK; }
static int is_interrupted(int e) { return e == WSAEINTR; }
static int is_connecting(int e) { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
#else
#define PION_TCP_SYS_REFUSED ECONNREFUSED
#define PION_TCP_SYS_NO_ADDR EADDRNOTAVAIL
static int last_error(void) { return errno; }
static int is_would_block(int e) { return e == EAGAIN || e == EWOULDBLOCK; }
static int is_interrupted(int e) { return e == EINTR; }
static int is_connecting(int e) { return e == EINPROGRESS || e == EINTR; } // (interrupted: it goes on)
#endif

// The status of an OS error that ends something. It is never PION_TCP_E_WOULD_BLOCK, which would tell
// the caller to try again for ever: `connect`, `poll` and others can fail with EAGAIN too.
static int32_t os_error(int e) {
    if (e <= 0 || e > INT32_MAX + PION_TCP_E_OS_BASE) {
        return PION_TCP_E_OS_BASE;
    }
    return PION_TCP_E_OS_BASE - (int32_t)e;
}

// The status of a failed read, write or signal, which can be tried again once there is room or data.
static int32_t os_status(int e) { return is_would_block(e) ? PION_TCP_E_WOULD_BLOCK : os_error(e); }

// Windows gives out the ports for port 0 from one counter per protocol, never 65535. When 65534 is
// taken as the counter comes to it, the call fails with WSAENOBUFS, however many ports are free. That
// call has moved the counter back to the first port, so the same call made once more gets one. When
// ports or memory did run out, it fails again, and that error stands.
//
// When no socket has 65534 but a connection that ended less than two minutes ago (TIME_WAIT), Windows begins
// anew by itself. It then gives the first port even if another such connection has that one, which it never does
// elsewhere. If that one went to the same address, `connect` fails with WSAEADDRINUSE, however often it is tried:
// the socket keeps its port. A new socket gets the next port that is good, see `is_port_refused`.
#if defined(_WIN32)
#if defined(PION_TCP_TESTING)
static volatile int32_t g_test_last_ports = 0;
int32_t pion_tcpio_test_last_ports(void);
int32_t pion_tcpio_test_last_ports(void) { return __atomic_load_n(&g_test_last_ports, __ATOMIC_SEQ_CST); }
static volatile int32_t g_test_ports_refused = 0;
int32_t pion_tcpio_test_ports_refused(void);
int32_t pion_tcpio_test_ports_refused(void) { return __atomic_load_n(&g_test_ports_refused, __ATOMIC_SEQ_CST); }
#endif

static int is_past_last_port(void) {
    if (WSAGetLastError() != WSAENOBUFS) {
        return 0;
    }
#if defined(PION_TCP_TESTING)
    (void)__atomic_fetch_add(&g_test_last_ports, 1, __ATOMIC_SEQ_CST);
#endif
    return 1;
}
#endif

// `bind`; use it wherever the port may be 0.
static int bind_port(pion_tcpio_fd_t fd, const struct sockaddr *addr, socklen_t len) {
    int rc = bind(fd, addr, len);
#if defined(_WIN32)
    // (the port is at the same place in both families)
    if (rc != 0 && ((const struct sockaddr_in *)(const void *)addr)->sin_port == 0 && is_past_last_port()) {
        rc = bind(fd, addr, len);
    }
#endif
    return rc;
}

// `connect` of a socket that has no port yet.
static int connect_unbound(pion_tcpio_fd_t fd, const struct sockaddr *addr, socklen_t len) {
    int rc = connect(fd, addr, len);
#if defined(_WIN32)
    if (rc != 0 && is_past_last_port()) {
        rc = connect(fd, addr, len);
    }
#endif
    return rc;
}

// Whether this error means that a new socket connects, since only the port that Windows had chosen was wrong.
static int is_port_refused(int e) {
#if defined(_WIN32)
    if (e != WSAEADDRINUSE) {
        return 0;
    }
#if defined(PION_TCP_TESTING)
    (void)__atomic_fetch_add(&g_test_ports_refused, 1, __ATOMIC_SEQ_CST);
#endif
    return 1;
#else
    (void)e;
    return 0;
#endif
}

// ---------------------------------------------------------------------------------------------
// Sockets & addresses
// ---------------------------------------------------------------------------------------------

#if defined(_WIN32)
static INIT_ONCE g_wsa_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK pion_tcpio_wsa_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)ctx;
    WSADATA wsa;
    int e = fault_at(FAULT_NET);
    if (e == 0) {
        e = WSAStartup(MAKEWORD(2, 2), &wsa);
    }
    *(int *)param = e;
    return e == 0; // (FALSE: not started, so the next call tries again)
}
#endif

// Starts the socket library once. Returns 0 or a status.
static int32_t net_init(void) {
#if defined(_WIN32)
    int e = 0;
    if (InitOnceExecuteOnce(&g_wsa_once, pion_tcpio_wsa_init, &e, NULL)) {
        return 0;
    }
    return os_error(e != 0 ? e : (int)GetLastError());
#else
    int e = fault_at(FAULT_NET);
    return e == 0 ? 0 : os_error(e);
#endif
}

static void close_fd(pion_tcpio_fd_t fd) {
#if defined(_WIN32)
    closesocket(fd); // (never the C runtime's `_close`: a SOCKET is not one of its descriptors)
#else
    close(fd);
#endif
}

static void wr_i32(uint8_t *p, int32_t v) { memcpy(p, &v, 4); }
static void wr_i64(uint8_t *p, int64_t v) { memcpy(p, &v, 8); }

static void put_addr(uint8_t *out, const pion_tcpio_addr_t *a) {
    wr_i32(out, a->family);
    wr_i32(out + 4, a->port);
    wr_i64(out + 8, a->hi);
    wr_i64(out + 16, a->lo);
    wr_i32(out + 24, (int32_t)a->scope);
    wr_i32(out + 28, 0);
}

static int64_t be64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v = v << 8 | p[i];
    }
    return (int64_t)v;
}

// Reads an IPv4 or IPv6 address (an IPv4-mapped one as IPv4). Returns 0 for anything else.
static int addr_from_sys(const struct sockaddr *sa, size_t len, pion_tcpio_addr_t *out) {
    memset(out, 0, sizeof(*out));
    if (sa == NULL) {
        return 0;
    }
    if (sa->sa_family == AF_INET && len >= sizeof(struct sockaddr_in)) {
        struct sockaddr_in in;
        memcpy(&in, sa, sizeof(in));
        out->family = 4;
        out->port = ntohs(in.sin_port);
        out->lo = (int64_t)(uint32_t)ntohl(in.sin_addr.s_addr);
        return 1;
    }
    if (sa->sa_family == AF_INET6 && len >= sizeof(struct sockaddr_in6)) {
        struct sockaddr_in6 in6;
        uint8_t ip[16];
        memcpy(&in6, sa, sizeof(in6));
        memcpy(ip, &in6.sin6_addr, 16);
        out->port = ntohs(in6.sin6_port);
        out->hi = be64(ip);
        out->lo = be64(ip + 8);
        if (out->hi == 0 && (uint64_t)out->lo >> 32 == 0xFFFFu) {
            out->family = 4;
            out->lo &= 0xFFFFFFFFLL;
            return 1;
        }
        out->family = 6;
        out->scope = (uint32_t)in6.sin6_scope_id;
        return 1;
    }
    return 0;
}

static socklen_t addr_to_sys(const pion_tcpio_addr_t *a, struct sockaddr_storage *ss) {
    memset(ss, 0, sizeof(*ss));
    if (a->family == 4) {
        struct sockaddr_in in;
        memset(&in, 0, sizeof(in));
        in.sin_family = AF_INET;
        in.sin_port = htons((uint16_t)a->port);
        in.sin_addr.s_addr = htonl((uint32_t)a->lo);
        memcpy(ss, &in, sizeof(in));
        return (socklen_t)sizeof(in);
    }
    struct sockaddr_in6 in6;
    uint8_t ip[16];
    memset(&in6, 0, sizeof(in6));
    for (int i = 0; i < 8; i++) {
        ip[i] = (uint8_t)((uint64_t)a->hi >> (56 - 8 * i));
        ip[i + 8] = (uint8_t)((uint64_t)a->lo >> (56 - 8 * i));
    }
    in6.sin6_family = AF_INET6;
    in6.sin6_port = htons((uint16_t)a->port);
    in6.sin6_scope_id = a->scope;
    memcpy(&in6.sin6_addr, ip, 16);
    memcpy(ss, &in6, sizeof(in6));
    return (socklen_t)sizeof(in6);
}

// Opens a non-blocking, non-inherited socket. Returns 0 or an OS error.
static int open_socket(int32_t family, int type, pion_tcpio_fd_t *out) {
    int domain = family == 4 ? AF_INET : AF_INET6;
#if defined(_WIN32)
    SOCKET fd = WSASocketW(domain, type, 0, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (fd == INVALID_SOCKET) {
        return last_error();
    }
    u_long nb = 1;
    int ok = ioctlsocket(fd, FIONBIO, &nb) == 0;
#elif defined(SOCK_CLOEXEC) && defined(SOCK_NONBLOCK)
    int fd = socket(domain, type | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        return last_error();
    }
    int ok = 1;
#else
    int fd = socket(domain, type, 0);
    if (fd < 0) {
        return last_error();
    }
    int fl = fcntl(fd, F_GETFL, 0);
    int ok = fl >= 0 && fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
#endif
    if (!ok) {
        int e = last_error();
        close_fd(fd);
        return e;
    }
    *out = fd;
    return 0;
}

// Starts a connection attempt without waiting for it. Returns 0 or an OS error.
static int start_connect(const pion_tcpio_addr_t *to, pion_tcpio_fd_t *out) {
    pion_tcpio_fd_t fd = PION_TCP_BAD_FD;
    int e = fault_at(FAULT_CONNECT);
    if (e == 0) {
        e = open_socket(to->family, SOCK_STREAM, &fd);
    }
    if (e != 0) {
        return e;
    }
    int on = 1;
    int ok = setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&on, (socklen_t)sizeof(on)) == 0;
#if defined(SO_NOSIGPIPE)
    ok = ok && setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, (socklen_t)sizeof(on)) == 0;
#endif
    if (ok) {
        struct sockaddr_storage ss;
        socklen_t len = addr_to_sys(to, &ss);
        ok = connect_unbound(fd, (const struct sockaddr *)&ss, len) == 0 || is_connecting(last_error());
    }
    if (!ok) {
        e = last_error();
        close_fd(fd);
        return e;
    }
    *out = fd;
    return 0;
}

// Whether a decided attempt connected (0, with its own end in `*local`) or its OS error.
static int finish_connect(pion_tcpio_fd_t fd, const pion_tcpio_addr_t *to, pion_tcpio_addr_t *local) {
    int e = 0;
    socklen_t len = (socklen_t)sizeof(e);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *)&e, &len) != 0) {
        return last_error();
    }
    if (e == 0) {
        e = fault_at(FAULT_FINISH);
    }
    if (e != 0) {
        return e;
    }
    struct sockaddr_storage ss;
    len = (socklen_t)sizeof(ss);
    memset(&ss, 0, sizeof(ss));
    if (getsockname(fd, (struct sockaddr *)&ss, &len) != 0) {
        return last_error();
    }
    if (!addr_from_sys((const struct sockaddr *)&ss, (size_t)len, local)) {
        return PION_TCP_SYS_NO_ADDR;
    }
    // A dial to a local port nobody listens on can be given that very port and connect to itself.
    if (local->family == to->family && local->port == to->port && local->hi == to->hi && local->lo == to->lo) {
        return PION_TCP_SYS_REFUSED;
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Monotonic clock & poll
// ---------------------------------------------------------------------------------------------

#if defined(_WIN32)
static INIT_ONCE g_qpc_once = INIT_ONCE_STATIC_INIT;
static int64_t g_qpc_freq = 0;

static BOOL CALLBACK pion_tcpio_qpc_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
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

// Reads the monotonic clock. Returns 0 or a status, and then `*out` is 0.
static int32_t read_clock(int64_t *out) {
    *out = 0;
    int fault = fault_at(FAULT_CLOCK);
    if (fault != 0) {
        return os_error(fault);
    }
#if defined(_WIN32)
    LARGE_INTEGER now;
    now.QuadPart = 0;
    if (!InitOnceExecuteOnce(&g_qpc_once, pion_tcpio_qpc_init, NULL, NULL) || !QueryPerformanceCounter(&now)) {
        return os_error((int)GetLastError());
    }
    int64_t q = (int64_t)now.QuadPart;
    int64_t f = g_qpc_freq;
    if (f <= 0) {
        return os_error(ERROR_NOT_SUPPORTED);
    }
    // Integer split keeps full precision (a double loses ns after ~104 days of uptime).
    *out = (q / f) * 1000000000LL + (q % f) * 1000000000LL / f;
#elif defined(PION_TCP_APPLE)
    // CLOCK_MONOTONIC is microsecond-granular on Darwin; CLOCK_UPTIME_RAW (what Rust's Instant
    // uses) has nanosecond resolution.
    uint64_t ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (ns == 0) {
        return os_error(last_error());
    }
    *out = (int64_t)ns;
#else
    struct timespec ts = {0, 0};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return os_error(last_error());
    }
    *out = (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
#endif
    return 0;
}

int64_t pion_tcpio_monotonic_ns(void) {
    int64_t ns = 0;
    int32_t rc = read_clock(&ns);
    return rc == 0 ? ns : rc;
}

#if defined(_WIN32)
typedef WSAPOLLFD pion_tcpio_pollfd_t;
#define PION_TCP_POLL_IN POLLRDNORM
#define PION_TCP_POLL_OUT POLLWRNORM
static int os_poll(pion_tcpio_pollfd_t *fds, int n, int timeout_ms) { return WSAPoll(fds, (ULONG)n, timeout_ms); }
#else
typedef struct pollfd pion_tcpio_pollfd_t;
#define PION_TCP_POLL_IN POLLIN
#define PION_TCP_POLL_OUT POLLOUT
static int os_poll(pion_tcpio_pollfd_t *fds, int n, int timeout_ms) { return poll(fds, (nfds_t)n, timeout_ms); }
#endif

#if !defined(PION_TCP_APPLE)
// os_poll for `left_ns` nanoseconds (0 or less: does not wait), as finely as the system can: `ppoll`, or on systems
// without it `select` for what is left below 20 ms when every descriptor fits its set. Otherwise whole milliseconds,
// rounded up. `forever` ignores `left_ns`.
static int os_poll_ns(pion_tcpio_pollfd_t *fds, int n, int64_t left_ns, int forever) {
    if (forever) {
        return os_poll(fds, n, -1);
    }
    if (left_ns <= 0) {
        return os_poll(fds, n, 0);
    }
#if defined(__linux__)
    struct timespec ts;
    int64_t secs = left_ns / 1000000000LL;
    if (secs > INT32_MAX) { // (`time_t` has 32 bits on 32-bit Android; the caller waits again for the rest)
        ts.tv_sec = (time_t)INT32_MAX;
        ts.tv_nsec = 0;
    } else {
        ts.tv_sec = (time_t)secs;
        ts.tv_nsec = (long)(left_ns % 1000000000LL);
    }
    return ppoll(fds, (nfds_t)n, &ts, NULL);
#else
#if !defined(_WIN32)
    int fits = left_ns < 20000000LL;
    for (int i = 0; fits && i < n; i++) {
        fits = fds[i].fd >= 0 && fds[i].fd < FD_SETSIZE;
    }
    if (fits) {
        // No third set: an error makes a stream readable and writable, and that set would report
        // urgent data, which nothing here reads, again and again.
        fd_set in;
        fd_set out;
        int top = -1;
        FD_ZERO(&in);
        FD_ZERO(&out);
        for (int i = 0; i < n; i++) {
            fds[i].revents = 0;
            if (fds[i].events & POLLIN) {
                FD_SET(fds[i].fd, &in);
            }
            if (fds[i].events & POLLOUT) {
                FD_SET(fds[i].fd, &out);
            }
            top = fds[i].fd > top ? fds[i].fd : top;
        }
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = (suseconds_t)((left_ns + 999LL) / 1000LL);
        int rc = select(top + 1, &in, &out, NULL, &tv);
        if (rc < 0 && errno == EBADF) {
            return os_poll(fds, n, 0); // it says which one (POLLNVAL)
        }
        if (rc <= 0) {
            return rc;
        }
        int hits = 0;
        for (int i = 0; i < n; i++) {
            fds[i].revents = (short)((FD_ISSET(fds[i].fd, &in) ? POLLIN : 0) | (FD_ISSET(fds[i].fd, &out) ? POLLOUT : 0));
            hits += fds[i].revents != 0;
        }
        return hits;
    }
#endif
    int64_t ms = left_ns / 1000000LL + (left_ns % 1000000LL != 0);
    return os_poll(fds, n, ms > INT_MAX ? INT_MAX : (int)ms);
#endif
}
#endif

// `events`: bit 0 readable, bit 1 writable.
static void set_pollfd(pion_tcpio_pollfd_t *pfd, pion_tcpio_fd_t fd, int32_t events) {
    memset(pfd, 0, sizeof(*pfd));
    pfd->fd = fd;
    pfd->events = (short)(((events & 1) ? PION_TCP_POLL_IN : 0) | ((events & 2) ? PION_TCP_POLL_OUT : 0));
}

// The ready subset of `events`. A pending error / hang-up makes every requested operation return
// at once (with the error), so it reports them all ready instead of letting the caller spin on it.
static int32_t ready_mask(const pion_tcpio_pollfd_t *pfd, int32_t events) {
    int32_t mask = 0;
    if (pfd->revents & PION_TCP_POLL_IN) {
        mask |= 1;
    }
    if (pfd->revents & PION_TCP_POLL_OUT) {
        mask |= 2;
    }
    if (pfd->revents & (POLLERR | POLLHUP)) {
        mask |= 3;
    }
    return mask & events;
}

// ---------------------------------------------------------------------------------------------
// Pollers
// ---------------------------------------------------------------------------------------------
//
// A poller keeps up to PION_TCP_POLLER_MAX_STREAMS registrations (stream handles, never
// descriptors) and a wake channel, whose two ends close separately: a pipe, or on Windows a loopback
// TCP connection (WSAPoll takes nothing else, and loopback datagrams can be dropped silently).
// `p->lock` guards every field below it. Lock rules:
//   - `p->lock` and `g_table_lock` never nest, in either order. unpin_state() may take
//     g_table_lock, so pins are dropped with no poller lock held.
//   - only non-blocking calls run under `p->lock`; the OS poll runs with no lock held.
//
// No wakeup is lost. A waiter sets `waiting`, then on every pass holds `p->lock` once to (1) drain
// the wake channel, (2) snapshot the registry and pin each stream it will poll, and (3) check the
// closing flags and `user_woken`. Everyone else, if a waiter exists, signals the channel in the
// same hold of `p->lock` that makes the change (a registry edit or `user_woken`) or that follows it
// (CLOSING in a state word). So a change either comes before the waiter's critical section, which
// sees it, or signals after the drain, which ends the OS poll. An edit is made only once its signal
// was sent, and a signal that was not sent is never recorded in `signaled`.
//
// No waiter is stuck when signals fail either: closing the write end ends the OS poll with a
// hang-up, whatever was or was not sent, and the waiter drops its own pins. The poller's close
// always does that; a stream close or a wake does it once its signal was refused too often. The
// channel is then `broken` for good: waits no longer block, and return that status when nothing is
// due.
//
// Only `user_woken` makes a WAKE event; the other signals just make the waiter take a new snapshot.

typedef struct pion_tcpio_reg {
    int64_t stream;
    int32_t token;
    int32_t events;
} pion_tcpio_reg_t;

typedef struct pion_tcpio_poller {
    volatile uint64_t state;        // generation << 17 | closing << 16 | inflight
    uint64_t gen;                   // last generation handed out (g_table_lock)
    uint8_t in_use;                 // g_table_lock
    uint8_t retired;                // g_table_lock
    uint8_t lock_ready;             // g_table_lock: `lock` is made (before the first handle, for good)
    pion_tcpio_lock_t lock;
    pion_tcpio_fd_t wake_rx;
    pion_tcpio_fd_t wake_tx;          // PION_TCP_BAD_FD once closed by wake_break
#if defined(PION_TCP_APPLE)
    int kq;                         // of the one waiter alone, until its pin drains; -1: made anew by the next wait
#endif
    int32_t broken;                 // the status that ended the channel, or 0
    uint8_t waiting;                // a thread is inside pion_tcpio_poller_wait
    uint8_t signaled;               // the channel was written since the last drain
    uint8_t user_woken;             // a WAKE event is due
    int32_t next;                   // first to report next: 0 the WAKE event, i + 1 regs[i]
    int32_t count;
    pion_tcpio_reg_t regs[PION_TCP_POLLER_MAX_STREAMS];
} pion_tcpio_poller_t;

static pion_tcpio_poller_t g_pollers[PION_TCP_MAX_POLLERS];

static void wake_close(pion_tcpio_fd_t rx, pion_tcpio_fd_t tx) {
    if (rx != PION_TCP_BAD_FD) {
        close_fd(rx);
    }
    if (tx != PION_TCP_BAD_FD) {
        close_fd(tx);
    }
}

#if defined(_WIN32)
// Connects `tx` to `*rx` through a listener that is closed again at once. Another process may
// reach the listener first, so only the connection that comes from `tx` is taken.
static int wake_connect(SOCKET listener, SOCKET *rx, SOCKET tx) {
    BOOL on = TRUE;
    u_long nb = 1;
    struct sockaddr_in addr;
    struct sockaddr_in self;
    int len = (int)sizeof(addr);
    memset(&addr, 0, sizeof(addr));
    memset(&self, 0, sizeof(self));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&on, sizeof(on)) != 0 ||
        ioctlsocket(listener, FIONBIO, &nb) != 0 ||
        bind_port(listener, (const struct sockaddr *)&addr, len) != 0 ||
        listen(listener, 8) != 0 ||
        getsockname(listener, (struct sockaddr *)&addr, &len) != 0 ||
        connect_unbound(tx, (const struct sockaddr *)&addr, len) != 0 ||
        getsockname(tx, (struct sockaddr *)&self, &len) != 0) {
        return last_error();
    }
    for (int i = 0; i < 16; i++) {
        pion_tcpio_pollfd_t pfd;
        set_pollfd(&pfd, listener, 1);
        int rc = os_poll(&pfd, 1, 5000);
        if (rc <= 0) {
            return rc < 0 ? last_error() : WSAETIMEDOUT;
        }
        struct sockaddr_in peer;
        len = (int)sizeof(peer);
        SOCKET fd = accept(listener, (struct sockaddr *)&peer, &len);
        if (fd == INVALID_SOCKET) {
            continue; // reset before it was accepted
        }
        if (peer.sin_port == self.sin_port && peer.sin_addr.s_addr == self.sin_addr.s_addr) {
            *rx = fd;
            return 0;
        }
        closesocket(fd);
    }
    return WSAECONNREFUSED;
}

static int wake_configure(SOCKET fd) {
    BOOL on = TRUE;
    u_long nb = 1;
    struct linger abort_on_close = {1, 0}; // no TIME_WAIT port left behind per poller
    if (ioctlsocket(fd, FIONBIO, &nb) != 0 ||
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&on, sizeof(on)) != 0 ||
        setsockopt(fd, SOL_SOCKET, SO_LINGER, (const char *)&abort_on_close, sizeof(abort_on_close)) != 0) {
        return last_error();
    }
    return SetHandleInformation((HANDLE)fd, HANDLE_FLAG_INHERIT, 0) ? 0 : (int)GetLastError();
}

// Two connected sockets. Returns 0 or an OS error.
static int wake_pair(SOCKET *rx, SOCKET *tx) {
    const DWORD flags = WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT;
    SOCKET listener = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, flags);
    if (listener == INVALID_SOCKET) {
        return last_error();
    }
    SOCKET in = INVALID_SOCKET;
    SOCKET out = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, flags);
    int e = out == INVALID_SOCKET ? last_error() : wake_connect(listener, &in, out);
    closesocket(listener);
    if (e == 0) {
        e = wake_configure(in);
    }
    if (e == 0) {
        e = wake_configure(out);
    }
    if (e != 0) {
        wake_close(in, out);
        return e;
    }
    *rx = in;
    *tx = out;
    return 0;
}
#endif

// Opens the non-blocking, non-inherited wake channel. Returns 0 or a negative status.
static int32_t wake_open(pion_tcpio_fd_t *rx, pion_tcpio_fd_t *tx) {
    int32_t started = net_init();
    if (started != 0) {
        return started;
    }
#if defined(_WIN32)
    int e = wake_pair(rx, tx);
    if (is_port_refused(e)) {
        e = wake_pair(rx, tx);
    }
    return e == 0 ? 0 : os_error(e);
#else
    int fds[2];
#if defined(PION_TCP_LINUX)
    if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) != 0) {
        return os_error(last_error());
    }
#else
    if (pipe(fds) != 0) {
        return os_error(last_error());
    }
    for (int i = 0; i < 2; i++) {
        int fl = fcntl(fds[i], F_GETFL, 0);
        if (fl < 0 || fcntl(fds[i], F_SETFL, fl | O_NONBLOCK) != 0 || fcntl(fds[i], F_SETFD, FD_CLOEXEC) != 0) {
            int e = last_error();
            wake_close(fds[0], fds[1]);
            return os_error(e);
        }
    }
#endif
    *rx = fds[0];
    *tx = fds[1];
    return 0;
#endif
}

#if defined(PION_TCP_APPLE)
static int open_kqueue(int wake_rx) {
    int kq = kqueue();
    if (kq < 0) {
        return -1;
    }
    struct kevent wake;
    EV_SET(&wake, wake_rx, EVFILT_READ, EV_ADD, 0, 0, NULL);
    if (fcntl(kq, F_SETFD, FD_CLOEXEC) < 0 || kevent(kq, &wake, 1, NULL, 0, NULL) < 0) {
        int e = errno;
        close_fd(kq);
        errno = e;
        return -1;
    }
    return kq;
}

// Install just the pinned snapshot. Registry edits wake this pass, and the next pass
// installs the edited interests. Drop the filters before releasing the pins, while
// the descriptors and their udata indices still identify the same streams.
static int poller_kqueue_wait(pion_tcpio_poller_t *p, pion_tcpio_pollfd_t *fds, int n, int64_t left, int forever) {
    if (p->kq < 0) {
        p->kq = open_kqueue(fds[0].fd);
        if (p->kq < 0) {
            return -1;
        }
    }
    struct kevent changes[2 * PION_TCP_POLLER_MAX_STREAMS + 1];
    struct kevent events[2 * PION_TCP_POLLER_MAX_STREAMS + 2];
    int count = 0;
    for (int i = 1; i < n; i++) {
        void *index = (void *)(uintptr_t)i;
        if (fds[i].events & POLLIN) {
            EV_SET(&changes[count], fds[i].fd, EVFILT_READ, EV_ADD, 0, 0, index);
            count++;
        }
        if (fds[i].events & POLLOUT) {
            EV_SET(&changes[count], fds[i].fd, EVFILT_WRITE, EV_ADD, 0, 0, index);
            count++;
        }
    }
    const struct timespec zero = {0, 0};
    if (!forever && left > 0) {
        // A relative kevent timeout is coalesced on background threads.
        EV_SET(&changes[count], 0, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_NSECONDS | NOTE_CRITICAL, left, NULL);
        count++;
    }
    int hits = kevent(p->kq, changes, count, events, (int)(sizeof(events) / sizeof(events[0])),
                      !forever && left <= 0 ? &zero : NULL);
    int e = hits < 0 ? errno : 0;
    for (int i = 0; i < hits; i++) {
        const struct kevent *event = &events[i];
        uintptr_t index = (uintptr_t)event->udata;
        if (event->flags & EV_ERROR) {
            if (index > 0 && index < (uintptr_t)n && event->data == EBADF) {
                fds[index].revents |= POLLNVAL;
            } else if (e == 0) {
                e = (int)event->data;
            }
        } else if (event->filter != EVFILT_TIMER && index < (uintptr_t)n && event->ident == (uintptr_t)fds[index].fd) {
            fds[index].revents |= event->filter == EVFILT_READ ? POLLIN : POLLOUT;
            if (event->flags & EV_EOF) {
                fds[index].revents |= POLLHUP;
            }
        }
    }

    if (count != 0) {
        // Changes may have been applied even on EINTR. Receipt mode checks every
        // deletion, including a one-shot timer that already removed itself.
        for (int i = 0; i < count; i++) {
            changes[i].flags = EV_DELETE | EV_RECEIPT;
            changes[i].fflags = 0;
            changes[i].data = 0;
        }
        int removed = kevent(p->kq, changes, count, events, count, &zero);
        int cleanup = removed < 0 ? errno : removed != count ? EIO : 0;
        for (int i = 0; i < removed; i++) {
            if ((events[i].flags & EV_ERROR) == 0) {
                cleanup = EIO;
            } else if (events[i].data != 0 && events[i].data != ENOENT && events[i].data != EBADF) {
                cleanup = (int)events[i].data;
            }
        }
        if (cleanup != 0) {
            // Discard the queue if it might still contain an old registration.
            close_fd(p->kq);
            p->kq = -1;
            if (e == 0 && cleanup != EINTR) {
                e = cleanup;
            }
        }
    }
    if (e != 0) {
        errno = e;
        return -1;
    }
    return hits;
}
#endif

// Ends the channel for good (`p->lock` held): the write end closes, so the OS poll in progress and
// every later one return at once. All writes happen under the same lock, so none can reach a reused
// descriptor. The read end stays open until the poller's pins have drained.
static void wake_break(pion_tcpio_poller_t *p, int32_t status) {
    if (p->broken == 0) {
        p->broken = status;
    }
    if (p->wake_tx != PION_TCP_BAD_FD) {
#if defined(_WIN32)
        (void)shutdown(p->wake_tx, SD_SEND);
#endif
        close_fd(p->wake_tx);
        p->wake_tx = PION_TCP_BAD_FD;
    }
}

// Reads the channel until it is empty (`p->lock` held). A channel that ended or failed on its own
// would stay readable for ever, so it is marked broken.
static void wake_drain(pion_tcpio_poller_t *p) {
    uint64_t buf[8];
    while (p->broken == 0) {
#if defined(_WIN32)
        int n = recv(p->wake_rx, (char *)buf, (int)sizeof(buf), 0);
        const int eof = WSAECONNRESET;
#else
        ssize_t n = read(p->wake_rx, buf, sizeof(buf));
        const int eof = EPIPE;
#endif
        int e = n < 0 ? last_error() : eof;
        if (n < 0 && is_would_block(e)) {
            return;
        }
        if (n == 0 || (n < 0 && !is_interrupted(e))) {
            wake_break(p, os_error(e));
        }
    }
}

#if defined(PION_TCP_TESTING)
// The next `count` signals (-1: all) are not sent. They fail with `status`, or claim success when it
// is 0. Both values share one word, so a change is never seen by halves.
static volatile uint64_t g_test_wake_fault = 0; // count << 32 | status
static volatile int32_t g_test_wake_faults_met = 0;
void pion_tcpio_test_set_wake_fault(int32_t status, int32_t count);
void pion_tcpio_test_set_wake_fault(int32_t status, int32_t count) {
    a_store64(&g_test_wake_fault, (uint64_t)(uint32_t)count << 32 | (uint32_t)status);
}
int32_t pion_tcpio_test_wake_faults_left(void);
int32_t pion_tcpio_test_wake_faults_left(void) { return (int32_t)(uint32_t)(a_load64(&g_test_wake_fault) >> 32); }
int32_t pion_tcpio_test_wake_faults_met(void);
int32_t pion_tcpio_test_wake_faults_met(void) { return __atomic_load_n(&g_test_wake_faults_met, __ATOMIC_SEQ_CST); }

static int test_wake_fault(int32_t *status) {
    uint64_t w = a_load64(&g_test_wake_fault);
    int32_t count = 0;
    do {
        count = (int32_t)(uint32_t)(w >> 32);
        if (count == 0) {
            return 0;
        }
    } while (count > 0 && !a_cas64(&g_test_wake_fault, &w, w - ((uint64_t)1 << 32)));
    *status = (int32_t)(uint32_t)w;
    (void)__atomic_fetch_add(&g_test_wake_faults_met, 1, __ATOMIC_SEQ_CST);
    return 1;
}
#endif

// Ends the OS poll of the current waiter, if any (`p->lock` held). One unread signal is enough.
// Returns 0 only if there is no waiter or the channel is readable or broken, PION_TCP_E_WOULD_BLOCK
// if the signal was not sent for lack of buffers (release the lock and try again, see wake_again),
// or another negative status.
static int32_t wake_signal(pion_tcpio_poller_t *p) {
    if (!p->waiting || p->signaled || p->broken != 0) {
        return 0;
    }
#if defined(PION_TCP_TESTING)
    int32_t fault = 0;
    if (test_wake_fault(&fault)) {
        p->signaled = fault == 0;
        return fault;
    }
#endif
    for (;;) {
#if defined(_WIN32)
        int n = send(p->wake_tx, "w", 1, 0);
#else
        ssize_t n = write(p->wake_tx, "w", 1);
#endif
        if (n < 0) {
            int e = last_error();
            if (is_interrupted(e)) {
                continue;
            }
            if (!is_would_block(e)) {
                return os_status(e);
            }
#if defined(_WIN32)
            // Send-side pressure: nothing says that the receive side holds a datagram.
            return PION_TCP_E_WOULD_BLOCK;
#endif
            // A full pipe is readable.
        }
        p->signaled = 1;
        return 0;
    }
}

// Pause before a refused signal is tried again (no lock held).
static void wake_backoff(void) {
#if defined(_WIN32)
    Sleep(1);
#else
    struct timespec ms = {0, 1000000L};
    (void)nanosleep(&ms, NULL);
#endif
}

// How often a refused signal is sent in all, about 1 ms apart: a failure that lasts longer is
// taken for permanent.
#define PION_TCP_WAKE_TRIES 8
#if defined(PION_TCP_TESTING)
#define PION_TCP_WAKE_TRIES_BUSY 20 // (the tests use them all many times)
#else
#define PION_TCP_WAKE_TRIES_BUSY 100 // PION_TCP_E_WOULD_BLOCK
#endif

// After a registry edit returned `rc`: whether to repeat it, having paused (no lock held).
static int wake_again(int32_t rc, int32_t *tries) {
    if (rc != PION_TCP_E_WOULD_BLOCK || ++*tries >= PION_TCP_WAKE_TRIES_BUSY) {
        return 0;
    }
    wake_backoff();
    return 1;
}

static pion_tcpio_poller_t *acquire_poller(int64_t h) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (!decode_handle_in(h, PION_TCP_FIRST_POLLER, PION_TCP_MAX_POLLERS, &idx, &gen) || !pin_state(&g_pollers[idx].state, gen)) {
        return NULL;
    }
    return &g_pollers[idx];
}

static void release_poller(pion_tcpio_poller_t *p) { unpin_state(&p->state); }

// Index of `stream` in the registry, or -1 (`p->lock` held).
static int32_t reg_find(const pion_tcpio_poller_t *p, int64_t stream) {
    for (int32_t i = 0; i < p->count; i++) {
        if (p->regs[i].stream == stream) {
            return i;
        }
    }
    return -1;
}

// Keeps the order of the others, so that `next` stays fair.
static void reg_remove(pion_tcpio_poller_t *p, int32_t i) {
    p->count--;
    memmove(&p->regs[i], &p->regs[i + 1], (size_t)(p->count - i) * sizeof(p->regs[0]));
    if (p->next > i + 1) {
        p->next--;
    }
    if (p->next > p->count) {
        p->next = 0;
    }
}

// Ends the current wait on `p` when `stream` is 0 or registered there. It always does: once the
// signal was refused too often, the channel is closed instead.
static void wake_waiter(pion_tcpio_poller_t *p, int64_t stream) {
    for (int32_t tries = 1;; tries++) {
        pion_tcpio_lock(&p->lock);
        int32_t rc = stream == 0 || reg_find(p, stream) >= 0 ? wake_signal(p) : 0;
        if (rc == PION_TCP_E_WOULD_BLOCK && tries >= PION_TCP_WAKE_TRIES_BUSY) {
#if defined(_WIN32)
            rc = os_error(WSAENOBUFS);
#else
            rc = os_error(ENOBUFS);
#endif
        }
        if (rc != 0 && rc != PION_TCP_E_WOULD_BLOCK && tries >= PION_TCP_WAKE_TRIES) {
            wake_break(p, rc);
            rc = 0;
        }
        pion_tcpio_unlock(&p->lock);
        if (rc == 0) {
            return;
        }
        wake_backoff();
    }
}

// Called by pion_tcpio_close after it set CLOSING on `stream`, with no lock held. A registration made
// too late for this scan pinned `stream` before CLOSING, and its pion_tcpio_poller_add signals the
// waiter itself.
static void pollers_notify_closing(int64_t stream) {
    for (int i = 0; i < PION_TCP_MAX_POLLERS; i++) {
        uint64_t st = a_load64(&g_pollers[i].state);
        if (st != 0 && (st & PION_TCP_ST_CLOSING) == 0) { // else never opened, or its close ends the wait
            wake_waiter(&g_pollers[i], stream);
        }
    }
}

int64_t pion_tcpio_poller_open(void) {
    pion_tcpio_fd_t rx = PION_TCP_BAD_FD;
    pion_tcpio_fd_t tx = PION_TCP_BAD_FD;
    int32_t rc = wake_open(&rx, &tx);
    if (rc != 0) {
        return rc;
    }
#if defined(PION_TCP_APPLE)
    int kq = open_kqueue(rx);
    if (kq < 0) {
        rc = os_error(last_error());
        wake_close(rx, tx);
        return rc;
    }
#endif
    rc = PION_TCP_E_TABLE_FULL;
    pion_tcpio_poller_t *p = NULL;
    uint32_t idx = 0;
    uint64_t gen = 0;
    pion_tcpio_lock(&g_table_lock);
    for (; idx < PION_TCP_MAX_POLLERS; idx++) {
        if (g_pollers[idx].in_use || g_pollers[idx].retired) {
            continue;
        }
        // Nobody locks it before the slot's first handle is out (see pollers_notify_closing).
        int e = g_pollers[idx].lock_ready ? 0 : lock_init(&g_pollers[idx].lock);
        if (e != 0) {
            rc = os_error(e); // the slot stays free
            break;
        }
        p = &g_pollers[idx];
        p->lock_ready = 1;
        p->in_use = 1;
        gen = ++p->gen;
        break;
    }
    pion_tcpio_unlock(&g_table_lock);
    if (p == NULL) {
#if defined(PION_TCP_APPLE)
        close_fd(kq);
#endif
        wake_close(rx, tx);
        return rc;
    }
    pion_tcpio_lock(&p->lock);
    p->wake_rx = rx;
    p->wake_tx = tx;
#if defined(PION_TCP_APPLE)
    p->kq = kq;
#endif
    p->broken = 0;
    p->waiting = 0;
    p->signaled = 0;
    p->user_woken = 0;
    p->next = 0;
    p->count = 0;
    pion_tcpio_unlock(&p->lock);
    a_store64(&p->state, gen << PION_TCP_ST_GEN_SHIFT);
    return encode_handle(PION_TCP_FIRST_POLLER, idx, gen);
}

int32_t pion_tcpio_poller_close(int64_t poller) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (!decode_handle_in(poller, PION_TCP_FIRST_POLLER, PION_TCP_MAX_POLLERS, &idx, &gen)) {
        return PION_TCP_E_BAD_HANDLE;
    }
    pion_tcpio_poller_t *p = &g_pollers[idx];
    uint64_t st = a_load64(&p->state);
    do {
        if ((st >> PION_TCP_ST_GEN_SHIFT) != gen || (st & PION_TCP_ST_CLOSING) != 0) {
            return PION_TCP_E_BAD_HANDLE;
        }
    } while (!a_cas64(&p->state, &st, st | PION_TCP_ST_CLOSING));
    // The channel is not needed any more: closing it needs no signal, so nothing can refuse it. Edits
    // that wait for a refused signal go on too.
    pion_tcpio_lock(&p->lock);
    wake_break(p, PION_TCP_E_BAD_HANDLE);
    pion_tcpio_unlock(&p->lock);

    pion_tcpio_lock(&g_table_lock);
    while ((a_load64(&p->state) & PION_TCP_ST_INFLIGHT) != 0) {
        pion_tcpio_cond_wait(&g_table_cond, &g_table_lock);
    }
    pion_tcpio_unlock(&g_table_lock);

    pion_tcpio_lock(&p->lock);
    pion_tcpio_fd_t rx = p->wake_rx;
    p->wake_rx = PION_TCP_BAD_FD;
#if defined(PION_TCP_APPLE)
    int kq = p->kq;
    p->kq = -1;
#endif
    p->count = 0;
    pion_tcpio_unlock(&p->lock);
#if defined(PION_TCP_APPLE)
    if (kq >= 0) {
        close_fd(kq);
    }
#endif
    close_fd(rx);

    pion_tcpio_lock(&g_table_lock);
    p->in_use = 0;
    if (gen >= PION_TCP_MAX_GEN) {
        p->retired = 1;
    }
    pion_tcpio_unlock(&g_table_lock);
    return 0;
}

int32_t pion_tcpio_poller_add(int64_t poller, int64_t stream, int32_t token, int32_t events) {
    if (token < 0 || (events & ~3) != 0) {
        return PION_TCP_E_INVALID_INPUT;
    }
    pion_tcpio_poller_t *p = acquire_poller(poller);
    if (p == NULL) {
        return PION_TCP_E_BAD_HANDLE;
    }
    // Pinned until the registration is visible and signalled, so a racing close of `stream` either
    // refuses it here or is noticed by the waiter (see pollers_notify_closing).
    pion_tcpio_slot_t *s = acquire(stream, KIND_STREAM);
    if (s == NULL) {
        release_poller(p);
        return PION_TCP_E_BAD_HANDLE;
    }
    int32_t rc = 0;
    int32_t tries = 0;
    do {
        pion_tcpio_lock(&p->lock);
        if (reg_find(p, stream) >= 0) {
            rc = PION_TCP_E_INVALID_INPUT;
        } else if (p->count >= PION_TCP_POLLER_MAX_STREAMS) {
            rc = PION_TCP_E_TABLE_FULL;
        } else {
            rc = wake_signal(p); // first, so that a failure registers nothing
            if (rc == 0) {
                pion_tcpio_reg_t *r = &p->regs[p->count++];
                r->stream = stream;
                r->token = token;
                r->events = events;
            }
        }
        pion_tcpio_unlock(&p->lock);
    } while (wake_again(rc, &tries));
    release(s);
    release_poller(p);
    return rc;
}

int32_t pion_tcpio_poller_modify(int64_t poller, int64_t stream, int32_t events) {
    if ((events & ~3) != 0) {
        return PION_TCP_E_INVALID_INPUT;
    }
    pion_tcpio_poller_t *p = acquire_poller(poller);
    if (p == NULL) {
        return PION_TCP_E_BAD_HANDLE;
    }
    int32_t rc = 0;
    int32_t tries = 0;
    do {
        pion_tcpio_lock(&p->lock);
        int32_t i = reg_find(p, stream);
        rc = i >= 0 ? wake_signal(p) : PION_TCP_E_INVALID_INPUT; // first, so that a failure changes nothing
        if (rc == 0) {
            p->regs[i].events = events;
        }
        pion_tcpio_unlock(&p->lock);
    } while (wake_again(rc, &tries));
    release_poller(p);
    return rc;
}

int32_t pion_tcpio_poller_remove(int64_t poller, int64_t stream) {
    pion_tcpio_poller_t *p = acquire_poller(poller);
    if (p == NULL) {
        return PION_TCP_E_BAD_HANDLE;
    }
    int32_t rc = 0;
    int32_t tries = 0;
    do {
        pion_tcpio_lock(&p->lock);
        int32_t i = reg_find(p, stream);
        if (i >= 0) {
            // The waiter may still pin the stream: make it let go, or a later close would wait for
            // it. A failure keeps the registration, so that close still finds this poller.
            rc = wake_signal(p);
            if (rc == 0) {
                reg_remove(p, i);
            }
        } else {
            rc = 0;
        }
        pion_tcpio_unlock(&p->lock);
    } while (wake_again(rc, &tries));
    release_poller(p);
    return rc;
}

int32_t pion_tcpio_poller_wake(int64_t poller) {
    pion_tcpio_poller_t *p = acquire_poller(poller);
    if (p == NULL) {
        return PION_TCP_E_BAD_HANDLE;
    }
    pion_tcpio_lock(&p->lock);
    p->user_woken = 1;
    pion_tcpio_unlock(&p->lock);
    wake_waiter(p, 0); // nothing to do once the waiter has left with the event
    release_poller(p);
    return 0;
}

static void put_event(pion_tcpio_event_t *out, int32_t *n, int32_t token, int32_t events) {
    out[*n].token = token;
    out[*n].events = events;
    (*n)++;
}

// The polled entry of `stream`, searched from `hint` (its place unless the registry changed), or NULL.
static const pion_tcpio_pollfd_t *polled_entry(
    const pion_tcpio_pollfd_t *fds,
    const int64_t *streams,
    int32_t n,
    int64_t stream,
    int32_t hint) {
    for (int32_t k = 0; k < n; k++) {
        int32_t i = (hint + k) % n;
        if (streams[i] == stream) {
            return &fds[i];
        }
    }
    return NULL;
}

#if defined(PION_TCP_TESTING)
// The channel ends with nobody having broken it (as if the OS had reset the connection).
void pion_tcpio_test_cut_channel(int64_t poller);
void pion_tcpio_test_cut_channel(int64_t poller) {
    pion_tcpio_poller_t *p = acquire_poller(poller);
    if (p != NULL) {
        pion_tcpio_lock(&p->lock);
        wake_break(p, 0);
        pion_tcpio_unlock(&p->lock);
        release_poller(p);
    }
}

static volatile int32_t g_test_poller_os_polls = 0;
int32_t pion_tcpio_test_poller_os_polls(void);
int32_t pion_tcpio_test_poller_os_polls(void) { return __atomic_load_n(&g_test_poller_os_polls, __ATOMIC_SEQ_CST); }
#endif

// Both waits. `timeout_ns` -1: no limit.
static int32_t poller_wait_ns(int64_t poller, pion_tcpio_event_t *out_events, int32_t max_events, int64_t timeout_ns) {
    if (out_events == NULL || max_events <= 0 || timeout_ns < -1) {
        return PION_TCP_E_INVALID_INPUT;
    }
    pion_tcpio_poller_t *p = acquire_poller(poller);
    if (p == NULL) {
        return PION_TCP_E_BAD_HANDLE;
    }
    pion_tcpio_lock(&p->lock);
    int busy = p->waiting;
    p->waiting = 1;
    pion_tcpio_unlock(&p->lock);
    if (busy) {
        release_poller(p);
        return PION_TCP_E_INVALID_INPUT;
    }

    int forever = timeout_ns < 0;
    int64_t start = 0; // (only a wait with a limit above 0 needs the clock)
    int32_t result = timeout_ns > 0 ? read_clock(&start) : 0;
    int64_t deadline = timeout_ns > INT64_MAX - start ? INT64_MAX : start + timeout_ns;
    pion_tcpio_pollfd_t fds[PION_TCP_POLLER_MAX_STREAMS + 1]; // the wake channel, then `pins`
    pion_tcpio_slot_t *pins[PION_TCP_POLLER_MAX_STREAMS];
    int64_t streams[PION_TCP_POLLER_MAX_STREAMS];
    int wake_ready = 0;
    int64_t left = timeout_ns;
    while (result == 0) {
        int32_t n = 0;    // events written
        int32_t npin = 0;
        int ready = 0;    // something is due already: do not block
        int32_t fail = 0;
        pion_tcpio_lock(&p->lock);
        // 1. Drain. A late byte of an already drained signal (Windows) shows up in `wake_ready`.
        if (p->signaled || wake_ready) {
            wake_drain(p);
            p->signaled = 0;
        }
        // 2. Snapshot and pin. Streams with no requested event are not polled (WSAPoll rejects an
        // entry with `events == 0`); only their close is reported.
        for (int32_t i = 0; i < p->count; i++) {
            pion_tcpio_reg_t *r = &p->regs[i];
            if (r->events != 0) {
                // The one pin taken under `p->lock`. It takes no other lock: only acquire()'s unpin of a
                // handle of the wrong kind could, and every registered handle was a stream's when it was
                // added and names nothing else later (a reused slot has a new generation).
                pion_tcpio_slot_t *s = acquire(r->stream, KIND_STREAM);
                if (s != NULL) {
                    set_pollfd(&fds[npin + 1], s->it.fd, r->events);
                    pins[npin] = s;
                    streams[npin] = r->stream;
                    npin++;
                    continue;
                }
            }
            if (stream_gone(r->stream)) {
                ready = 1;
            } else if (r->events != 0) {
                fail = PION_TCP_E_TABLE_FULL; // 65535 operations in flight on this stream
            }
        }
        set_pollfd(&fds[0], p->wake_rx, 1);
        // 3. Check every flag again now that the pins are held.
        int closing = state_closing(&p->state);
        for (int32_t i = 0; i < npin; i++) {
            ready |= slot_closing(pins[i]);
        }
        ready |= p->user_woken || p->broken != 0;
        pion_tcpio_unlock(&p->lock);

        int rc = 0;
        int e = 0;
        if (!closing && fail == 0) {
#if defined(PION_TCP_TESTING)
            (void)__atomic_fetch_add(&g_test_poller_os_polls, 1, __ATOMIC_SEQ_CST);
#endif
#if defined(PION_TCP_APPLE)
            rc = poller_kqueue_wait(p, fds, npin + 1, ready ? 0 : left, forever && !ready);
#else
            rc = os_poll_ns(fds, npin + 1, ready ? 0 : left, forever && !ready);
#endif
            e = rc < 0 ? last_error() : 0;
        }
        wake_ready = rc > 0 && fds[0].revents != 0;
        for (int32_t i = 0; i < npin; i++) {
            release(pins[i]);
        }

        pion_tcpio_lock(&p->lock);
        closing = state_closing(&p->state);
        int32_t broken = p->broken;
        if (!closing) {
            // Report through the current registry, so a stream removed or silenced meanwhile is not
            // reported. A closed one leaves the registry only together with its event. When
            // `out_events` fills up, the next wait starts at the first position not looked at, so
            // nothing that stays ready can hide the others.
            int32_t left_over = p->count + 1;
            while (left_over > 0 && n < max_events) {
                left_over--;
                int32_t i = p->next - 1;
                p->next = p->next < p->count ? p->next + 1 : 0;
                if (i < 0) {
                    if (p->user_woken) {
                        put_event(out_events, &n, -1, PION_TCP_EVENT_WAKE);
                        p->user_woken = 0;
                    }
                    continue;
                }
                const pion_tcpio_reg_t *r = &p->regs[i];
                const pion_tcpio_pollfd_t *pfd = rc > 0 ? polled_entry(fds + 1, streams, npin, r->stream, i) : NULL;
                if (stream_gone(r->stream) || (pfd != NULL && (pfd->revents & POLLNVAL) != 0)) {
                    put_event(out_events, &n, r->token, PION_TCP_EVENT_CLOSED);
                    reg_remove(p, i);
                    continue;
                }
                int32_t mask = pfd != NULL ? ready_mask(pfd, r->events) : 0;
                if (mask != 0) {
                    put_event(out_events, &n, r->token, mask);
                }
            }
            if (left_over == 0) {
                p->next = 0; // everything was looked at: WAKE first, then registration order
            }
        }
        pion_tcpio_unlock(&p->lock);

        if (closing) {
            result = PION_TCP_E_BAD_HANDLE;
            break;
        }
        if (n > 0) {
            result = n;
            break;
        }
        if (fail != 0 || broken != 0) {
            result = fail != 0 ? fail : broken;
            break;
        }
        if (rc < 0 && !is_interrupted(e)) {
            result = os_error(e);
            break;
        }
        if (timeout_ns == 0) {
            break;
        }
        if (!forever) {
            int64_t now = 0;
            result = read_clock(&now);
            left = deadline - now;
            if (left <= 0) {
                break;
            }
        }
    }
    pion_tcpio_lock(&p->lock);
    p->waiting = 0;
    pion_tcpio_unlock(&p->lock);
    release_poller(p);
    return result;
}

int32_t pion_tcpio_poller_wait(int64_t poller, pion_tcpio_event_t *out_events, int32_t max_events, int32_t timeout_ms) {
    return poller_wait_ns(poller, out_events, max_events, timeout_ms > 0 ? (int64_t)timeout_ms * 1000000LL : timeout_ms);
}

int32_t pion_tcpio_poller_wait_us(int64_t poller, pion_tcpio_event_t *out_events, int32_t max_events, int64_t timeout_us) {
    int64_t ns = timeout_us <= 0 ? timeout_us : timeout_us > INT64_MAX / 1000 ? INT64_MAX : timeout_us * 1000LL;
    return poller_wait_ns(poller, out_events, max_events, ns);
}

// ---------------------------------------------------------------------------------------------
// Streams
// ---------------------------------------------------------------------------------------------

static int64_t move_bytes(int64_t stream, uint8_t *into, const uint8_t *from, int64_t buf_len, int64_t off, int64_t len) {
    if ((into == NULL && from == NULL) || off < 0 || len <= 0 || buf_len < 0 || off > buf_len || len > buf_len - off) {
        return PION_TCP_E_INVALID_INPUT;
    }
    pion_tcpio_slot_t *s = acquire(stream, KIND_STREAM);
    if (s == NULL) {
        return PION_TCP_E_BAD_HANDLE;
    }
    int64_t n = 0;
    int e = 0;
    do {
#if defined(_WIN32)
        int part = len > INT_MAX ? INT_MAX : (int)len;
        n = into != NULL ? recv(s->it.fd, (char *)into + off, part, 0) : send(s->it.fd, (const char *)from + off, part, 0);
#else
        size_t part = len > INT_MAX ? (size_t)INT_MAX : (size_t)len; // (macOS refuses more)
        n = into != NULL ? recv(s->it.fd, into + off, part, 0) : send(s->it.fd, from + off, part, PION_TCP_SEND_FLAGS);
#endif
        e = n < 0 ? last_error() : 0;
    } while (n < 0 && is_interrupted(e));
    release(s);
    return n >= 0 ? n : os_status(e);
}

int64_t pion_tcpio_read(int64_t stream, uint8_t *buf, int64_t buf_len, int64_t off, int64_t len) {
    return move_bytes(stream, buf, NULL, buf_len, off, len);
}

int64_t pion_tcpio_write(int64_t stream, const uint8_t *buf, int64_t buf_len, int64_t off, int64_t len) {
    return move_bytes(stream, NULL, buf, buf_len, off, len);
}

int32_t pion_tcpio_addrs(int64_t stream, uint8_t *out) {
    if (out == NULL) {
        return PION_TCP_E_INVALID_INPUT;
    }
    pion_tcpio_slot_t *s = acquire(stream, KIND_STREAM);
    if (s == NULL) {
        return PION_TCP_E_BAD_HANDLE;
    }
    put_addr(out, &s->it.local);
    put_addr(out + PION_TCP_ADDR_SIZE, &s->it.peer);
    release(s);
    return 0;
}

// Binds a UDP socket to the address, port 0: only an address of this machine can be bound.
static int32_t addr_gone(const pion_tcpio_addr_t *local) {
    pion_tcpio_addr_t any_port = *local;
    any_port.port = 0;
    struct sockaddr_storage ss;
    socklen_t len = addr_to_sys(&any_port, &ss);
    pion_tcpio_fd_t fd = PION_TCP_BAD_FD;
    int e = open_socket(local->family, SOCK_DGRAM, &fd);
    if (e != 0) {
        return os_error(e);
    }
    e = bind_port(fd, (const struct sockaddr *)&ss, len) == 0 ? 0 : last_error();
    close_fd(fd);
    return e == PION_TCP_SYS_NO_ADDR ? 1 : e == 0 ? 0 : os_error(e);
}

int32_t pion_tcpio_local_addr_gone(int64_t stream) {
    pion_tcpio_slot_t *s = acquire(stream, KIND_STREAM);
    if (s == NULL) {
        return PION_TCP_E_BAD_HANDLE;
    }
    int32_t rc = addr_gone(&s->it.local);
    release(s);
    return rc;
}

static void *tcp_foreign_pin(int64_t handle, uintptr_t *out_fd, int *out_closing, int *out_overloaded) {
    *out_overloaded = 0;
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (!decode_handle_in(handle, PION_TCP_FIRST_SLOT, PION_TCP_MAX_SLOTS, &idx, &gen)) {
        return NULL;
    }
    pion_tcpio_slot_t *s = &g_slots[idx];
    uint64_t st = a_load64(&s->state);
    for (;;) {
        if ((st >> PION_TCP_ST_GEN_SHIFT) != gen || (st & PION_TCP_ST_CLOSING) != 0) {
            return NULL;
        }
        if ((st & PION_TCP_ST_INFLIGHT) == PION_TCP_ST_INFLIGHT) {
            *out_overloaded = 1;
            return NULL;
        }
        if (a_cas64(&s->state, &st, st + 1u)) {
            break;
        }
    }
    if (s->it.kind != KIND_STREAM) {
        // Unreachable for registered `TcpStream` handles (validated outside `p->lock` at
        // `add_foreign` time and generation-checked thereafter); drop the pin lock-free so
        // `tcp_foreign_pin` never touches `g_table_lock` while a foreign poller holds `p->lock`.
        (void)a_fetch_sub64(&s->state, 1u);
        return NULL;
    }
    *out_fd = (uintptr_t)s->it.fd;
    *out_closing = slot_closing(s);
    return s;
}

static void tcp_foreign_unpin(void *pin) { release((pion_tcpio_slot_t *)pin); }

static int tcp_foreign_is_gone(int64_t handle) { return stream_gone(handle); }

static int32_t tcp_foreign_watch_close(int64_t handle, pion_tcpio_wake_fn_t wake, int64_t arg) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (wake == NULL || !decode_handle_in(handle, PION_TCP_FIRST_SLOT, PION_TCP_MAX_SLOTS, &idx, &gen)) {
        return PION_TCP_E_BAD_HANDLE;
    }
    pion_tcpio_slot_t *s = &g_slots[idx];
    int32_t rc = PION_TCP_E_BAD_HANDLE;
    pion_tcpio_lock(&g_table_lock);
    uint64_t st = a_load64(&s->state);
    if (s->in_use && (st >> PION_TCP_ST_GEN_SHIFT) == gen && (st & PION_TCP_ST_CLOSING) == 0 &&
        s->it.kind == KIND_STREAM) {
        int exists = 0;
        for (uint8_t i = 0; i < s->watcher_count; i++) {
            if (s->watchers[i].wake == wake && s->watchers[i].arg == arg) {
                exists = 1;
                break;
            }
        }
        if (exists) {
            rc = 0;
        } else if (s->watcher_count >= PION_TCP_MAX_CLOSE_WATCHERS) {
            rc = PION_TCP_E_TABLE_FULL;
        } else {
            s->watchers[s->watcher_count].wake = wake;
            s->watchers[s->watcher_count].arg = arg;
            s->watcher_count++;
            rc = 0;
        }
    }
    pion_tcpio_unlock(&g_table_lock);
    return rc;
}

static void tcp_foreign_unwatch_close(int64_t handle, pion_tcpio_wake_fn_t wake, int64_t arg) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (wake == NULL || !decode_handle_in(handle, PION_TCP_FIRST_SLOT, PION_TCP_MAX_SLOTS, &idx, &gen)) {
        return;
    }
    pion_tcpio_slot_t *s = &g_slots[idx];
    pion_tcpio_lock(&g_table_lock);
    uint64_t st = a_load64(&s->state);
    if (s->in_use && (st >> PION_TCP_ST_GEN_SHIFT) == gen) {
        for (uint8_t i = 0; i < s->watcher_count; i++) {
            if (s->watchers[i].wake == wake && s->watchers[i].arg == arg) {
                s->watcher_count--;
                if (i < s->watcher_count) {
                    s->watchers[i] = s->watchers[s->watcher_count];
                }
                break;
            }
        }
    }
    pion_tcpio_unlock(&g_table_lock);
}

static const pion_tcpio_foreign_ops_t g_tcp_foreign_ops = {
    sizeof(pion_tcpio_foreign_ops_t),
    tcp_foreign_pin,
    tcp_foreign_unpin,
    tcp_foreign_is_gone,
    tcp_foreign_watch_close,
    tcp_foreign_unwatch_close,
};

const void *pion_tcpio_foreign_ops(void) { return &g_tcp_foreign_ops; }

int32_t pion_tcpio_close(int64_t stream) {
    pion_tcpio_item_t it;
    int32_t rc = retract(stream, KIND_STREAM, &it);
    if (rc == 0) {
        close_fd(it.fd);
    }
    return rc;
}

// ---------------------------------------------------------------------------------------------
// Dials & lookups
// ---------------------------------------------------------------------------------------------
//
// A job is shared by its thread and by the slot of the handle; the last of the two frees it. The
// thread touches nothing else: it stores the result in the job under `lock`, then wakes the poller by
// its handle, which is checked like any other. Closing the handle sets `over` and drops the slot's
// reference, so it never waits. The thread sees `over` before each attempt and at least every
// PION_TCP_CANCEL_MS while it connects; inside the system resolver nothing can interrupt it, and it
// keeps its place among PION_TCP_MAX_THREADS until the resolver returns.

#define PION_TCP_CANCEL_MS 50

struct pion_tcpio_job {
    // Set before the thread starts.
    pion_tcpio_kind_t kind;
    int32_t port;
    int64_t deadline;               // monotonic ns
    int64_t waker;                  // a poller handle or 0
    const pion_tcpio_wake_ops_t *ext_wake_ops;
    int64_t ext_wake_arg;
    char host[PION_TCP_MAX_HOST + 1];

    pion_tcpio_lock_t lock;           // guards what follows
    int32_t refs;
    int32_t over;                   // nobody wants the result any more
    int32_t done;
    int32_t status;                 // done: 0 or why it failed
    pion_tcpio_item_t stream;         // a dial's connection, until it is taken (else `fd` is bad)
    int32_t count;                  // a lookup's addresses
    pion_tcpio_addr_t addrs[PION_TCP_MAX_ADDRS];
};

static volatile uint64_t g_threads = 0; // running, at most PION_TCP_MAX_THREADS

#if defined(PION_TCP_TESTING)
// Stands in for the system resolver: fills at most `max` addresses (their ports too) and returns
// their number, or a negative status.
typedef int32_t (*pion_tcpio_test_resolver_t)(const char *host, int32_t port, pion_tcpio_addr_t *out, int32_t max);
static pion_tcpio_test_resolver_t g_test_resolver = NULL;
void pion_tcpio_test_set_resolver(pion_tcpio_test_resolver_t fn);
void pion_tcpio_test_set_resolver(pion_tcpio_test_resolver_t fn) { __atomic_store_n(&g_test_resolver, fn, __ATOMIC_SEQ_CST); }

// While set, a thread that has its result keeps it to itself. Counts the threads held so.
static int32_t g_test_hold = 0;
static int32_t g_test_held = 0;
void pion_tcpio_test_hold_results(int32_t on);
void pion_tcpio_test_hold_results(int32_t on) { __atomic_store_n(&g_test_hold, on, __ATOMIC_SEQ_CST); }
int32_t pion_tcpio_test_held_results(void);
int32_t pion_tcpio_test_held_results(void) { return __atomic_load_n(&g_test_held, __ATOMIC_SEQ_CST); }

static int32_t g_test_jobs = 0;
int32_t pion_tcpio_test_jobs(void);
int32_t pion_tcpio_test_jobs(void) { return __atomic_load_n(&g_test_jobs, __ATOMIC_SEQ_CST); }
int32_t pion_tcpio_test_threads(void);
int32_t pion_tcpio_test_threads(void) { return (int32_t)a_load64(&g_threads); }
#endif

static void job_unref(pion_tcpio_job_t *j) {
    pion_tcpio_lock(&j->lock);
    int32_t left = --j->refs;
    pion_tcpio_unlock(&j->lock);
    if (left != 0) {
        return;
    }
    if (j->stream.fd != PION_TCP_BAD_FD) {
        close_fd(j->stream.fd);
    }
#if !defined(_WIN32)
    (void)pthread_mutex_destroy(&j->lock);
#endif
    free(j);
#if defined(PION_TCP_TESTING)
    (void)__atomic_fetch_sub(&g_test_jobs, 1, __ATOMIC_SEQ_CST);
#endif
}

#if defined(PION_TCP_TESTING)
// Takes a slot for a stream without a socket, and gives it back: fills the table without 4096 threads.
int64_t pion_tcpio_test_take_slot(void);
int64_t pion_tcpio_test_take_slot(void) {
    pion_tcpio_item_t it;
    memset(&it, 0, sizeof(it));
    it.kind = KIND_STREAM;
    it.fd = PION_TCP_BAD_FD;
    return publish(&it);
}
int32_t pion_tcpio_test_free_slot(int64_t h);
int32_t pion_tcpio_test_free_slot(int64_t h) {
    pion_tcpio_item_t it;
    return retract(h, KIND_STREAM, &it);
}
#endif

static int job_over(pion_tcpio_job_t *j) {
    pion_tcpio_lock(&j->lock);
    int over = j->over;
    pion_tcpio_unlock(&j->lock);
    return over;
}

static int32_t resolver_status(int e) {
    switch (e) {
    case EAI_NONAME:
#if defined(EAI_NODATA) && EAI_NODATA != EAI_NONAME
    case EAI_NODATA:
#endif
        return PION_TCP_E_NAME_NOT_FOUND;
    case EAI_MEMORY:
        return PION_TCP_E_NOMEM;
    default:
        return PION_TCP_E_RESOLVE_FAILED;
    }
}

#if defined(PION_TCP_TESTING)
int32_t pion_tcpio_test_resolver_status(int e);
int32_t pion_tcpio_test_resolver_status(int e) { return resolver_status(e); }
#endif

// The addresses of `host`, each once, in the resolver's order. Returns their number (> 0) or a status.
static int32_t resolve(const char *host, int32_t port, pion_tcpio_addr_t *out) {
#if defined(PION_TCP_TESTING)
    pion_tcpio_test_resolver_t fake = __atomic_load_n(&g_test_resolver, __ATOMIC_SEQ_CST);
    if (fake != NULL) {
        return fake(host, port, out, PION_TCP_MAX_ADDRS);
    }
#endif
    struct addrinfo hints;
    struct addrinfo *list = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int e = getaddrinfo(host, NULL, &hints, &list);
    if (e != 0) {
        return resolver_status(e);
    }
    int32_t n = 0;
    for (const struct addrinfo *a = list; a != NULL && n < PION_TCP_MAX_ADDRS; a = a->ai_next) {
        if (!addr_from_sys(a->ai_addr, (size_t)a->ai_addrlen, &out[n])) {
            continue;
        }
        out[n].port = port;
        int32_t i = 0;
        while (memcmp(&out[i], &out[n], sizeof(out[n])) != 0) {
            i++;
        }
        n += i == n;
    }
    freeaddrinfo(list);
    return n > 0 ? n : PION_TCP_E_NAME_NOT_FOUND;
}

// Alternates the two families, the first one's first; each keeps its own order (RFC 8305, 4).
static void interleave(pion_tcpio_addr_t *a, int32_t n) {
    pion_tcpio_addr_t in[PION_TCP_MAX_ADDRS];
    memcpy(in, a, (size_t)n * sizeof(in[0]));
    int32_t next[2] = {0, 0}; // the first not yet placed of the first address's family, and of the other
    for (int32_t k = 0, turn = 0; k < n; k++, turn ^= 1) {
        for (int32_t tries = 0; tries < 2; tries++, turn ^= 1) {
            while (next[turn] < n && (in[next[turn]].family != in[0].family) != turn) {
                next[turn]++;
            }
            if (next[turn] < n) {
                a[k] = in[next[turn]++];
                break;
            }
        }
    }
}

#if defined(PION_TCP_TESTING)
void pion_tcpio_test_interleave(pion_tcpio_addr_t *a, int32_t n);
void pion_tcpio_test_interleave(pion_tcpio_addr_t *a, int32_t n) { interleave(a, n); }
#endif

// Waits up to `ms` for any of `n` (> 0) attempts to be decided and marks those that are. Returns 0 or
// an OS error: an interruption too, after which nothing is known of them.
static int wait_connects(const pion_tcpio_fd_t *fds, uint8_t *decided, int32_t n, int ms) {
    memset(decided, 0, (size_t)n);
    int fault = fault_at(FAULT_WAIT);
    if (fault != 0) {
        return fault;
    }
#if defined(_WIN32)
    // Older versions of WSAPoll never report a failed connection; `select` does, in its third set.
    fd_set out;
    fd_set err;
    FD_ZERO(&out);
    FD_ZERO(&err);
    for (int32_t i = 0; i < n; i++) { // (at most FD_SETSIZE = 64 = PION_TCP_MAX_ADDRS)
        FD_SET(fds[i], &out);
        FD_SET(fds[i], &err);
    }
    struct timeval tv = {ms / 1000, (ms % 1000) * 1000};
    int rc = select(0, NULL, &out, &err, &tv);
    for (int32_t i = 0; i < n && rc > 0; i++) {
        decided[i] = FD_ISSET(fds[i], &out) || FD_ISSET(fds[i], &err);
    }
#else
    pion_tcpio_pollfd_t p[PION_TCP_MAX_ADDRS];
    for (int32_t i = 0; i < n; i++) {
        set_pollfd(&p[i], fds[i], 2);
    }
    int rc = os_poll(p, n, ms);
    for (int32_t i = 0; i < n && rc > 0; i++) {
        decided[i] = p[i].revents != 0;
    }
#endif
    return rc < 0 ? last_error() : 0;
}

// The first of the addresses to connect, in `*won`. Returns 0 or a status: the last attempt's error.
// The system may hold this thread up at any point, for longer than the delay between two attempts. So that
// delay counts from the first look at the clock after an attempt began, and those under way are asked before
// another one begins: the clock alone would open a second connection although the first one is there.
static int32_t connect_any(pion_tcpio_job_t *j, const pion_tcpio_addr_t *addrs, int32_t count, pion_tcpio_item_t *won) {
    const int64_t ms = 1000000LL;
    pion_tcpio_fd_t fds[PION_TCP_MAX_ADDRS];  // attempts under way
    int32_t to[PION_TCP_MAX_ADDRS];         // and their addresses
    uint8_t decided[PION_TCP_MAX_ADDRS];
    uint8_t again[PION_TCP_MAX_ADDRS] = {0}; // which address has its second attempt: see `is_port_refused`
    int32_t n = 0;
    int32_t next = 0;
    int64_t next_at = 0;                    // when to start `next`, attempts under way or not
    int begun = 0;                          // an attempt, since the last look at the clock
    int32_t status = PION_TCP_E_TIMED_OUT;
    while (n > 0 || next < count) {
        int64_t now = 0;
        int32_t unread = read_clock(&now);
        if (unread != 0 || now >= j->deadline || job_over(j)) {
            status = unread != 0 ? unread : PION_TCP_E_TIMED_OUT;
            break;
        }
        if (begun) {
            next_at = now + PION_TCP_STAGGER_MS * ms;
            begun = 0;
        }
        int due = next < count && now >= next_at; // (always, when none is under way)
        int64_t until = now + PION_TCP_CANCEL_MS * ms;
        until = until < j->deadline ? until : j->deadline;
        until = next < count && next_at < until ? next_at : until;
        int e = n > 0 ? wait_connects(fds, decided, n, due ? 0 : (int)((until - now + ms - 1) / ms)) : 0;
        if (is_interrupted(e)) {
            continue;
        }
        if (e != 0) {
            status = os_error(e);
            break;
        }
        int32_t left = 0; // attempts still under way
        for (int32_t i = 0; i < n; i++) { // (of several that connected meanwhile, the one that began first wins)
            if (!decided[i]) {
                fds[left] = fds[i];
                to[left++] = to[i];
                continue;
            }
            const pion_tcpio_addr_t *peer = &addrs[to[i]];
            e = won->fd == PION_TCP_BAD_FD ? finish_connect(fds[i], peer, &won->local) : PION_TCP_SYS_REFUSED;
            if (e == 0) {
                won->kind = KIND_STREAM;
                won->fd = fds[i];
                won->peer = *peer;
                continue;
            }
            close_fd(fds[i]);
            if (is_port_refused(e) && !again[to[i]]) {
                again[to[i]] = 1;
                e = start_connect(peer, &fds[left]);
                if (e == 0) {
                    to[left++] = to[i];
                    begun = 1;
                    continue;
                }
            }
            status = os_error(e);
            next_at = 0;
        }
        n = left;
        if (won->fd != PION_TCP_BAD_FD) {
            status = 0;
            break;
        }
        if (due) {
            e = start_connect(&addrs[next], &fds[n]);
            if (is_port_refused(e)) {
                again[next] = 1;
                e = start_connect(&addrs[next], &fds[n]);
            }
            if (e != 0) {
                status = os_error(e);
            } else {
                to[n++] = next;
                begun = 1;
            }
            next++;
        }
    }
    for (int32_t i = 0; i < n; i++) {
        close_fd(fds[i]);
    }
    return status;
}

static void run_job(pion_tcpio_job_t *j) {
    pion_tcpio_addr_t addrs[PION_TCP_MAX_ADDRS];
    pion_tcpio_item_t won;
    memset(&won, 0, sizeof(won));
    won.fd = PION_TCP_BAD_FD;
    int32_t n = resolve(j->host, j->port, addrs);
    int32_t status = n < 0 ? n : 0;
    if (status == 0 && j->kind == KIND_DIAL) {
        interleave(addrs, n);
        status = connect_any(j, addrs, n, &won);
    }
#if defined(PION_TCP_TESTING)
    if (__atomic_load_n(&g_test_hold, __ATOMIC_SEQ_CST)) {
        (void)__atomic_fetch_add(&g_test_held, 1, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&g_test_hold, __ATOMIC_SEQ_CST)) {
            wake_backoff();
        }
        (void)__atomic_fetch_sub(&g_test_held, 1, __ATOMIC_SEQ_CST);
    }
#endif
    pion_tcpio_lock(&j->lock);
    int wanted = !j->over;
    if (wanted) {
        // The limit decides, not whether somebody asked before this result came: a late one is dropped.
        int64_t now = 0;
        int32_t late = read_clock(&now);
        if (late == 0 && now >= j->deadline) {
            late = PION_TCP_E_TIMED_OUT;
        }
        status = late != 0 ? late : status;
        if (status == 0) {
            j->stream = won;
            won.fd = PION_TCP_BAD_FD; // (the job's now)
            if (j->kind == KIND_LOOKUP) {
                memcpy(j->addrs, addrs, (size_t)n * sizeof(addrs[0]));
                j->count = n;
            }
        }
        j->status = status;
        j->done = 1;
    }
    pion_tcpio_unlock(&j->lock);
    if (won.fd != PION_TCP_BAD_FD) {
        close_fd(won.fd);
    }
    if (wanted) {
        if (j->waker != 0) {
            (void)pion_tcpio_poller_wake(j->waker); // (closed meanwhile: the handle is refused)
        }
        if (j->ext_wake_ops != NULL && j->ext_wake_ops->wake != NULL) {
            j->ext_wake_ops->wake(j->ext_wake_arg);
        }
    }
    job_unref(j);
    (void)a_fetch_sub64(&g_threads, 1);
}

#if defined(_WIN32)
static unsigned __stdcall job_thread(void *arg) {
    run_job((pion_tcpio_job_t *)arg);
    return 0;
}
#else
static void *job_thread(void *arg) {
    run_job((pion_tcpio_job_t *)arg);
    return NULL;
}
#endif

// Starts the detached thread. Returns 0 or a status.
static int32_t start_thread(pion_tcpio_job_t *j) {
#if defined(_WIN32)
    uintptr_t t = _beginthreadex(NULL, 0, job_thread, j, 0, NULL);
    if (t == 0) {
        return PION_TCP_E_NOMEM;
    }
    CloseHandle((HANDLE)t);
    return 0;
#else
    pthread_t t;
    int e = pthread_create(&t, NULL, job_thread, j);
    if (e != 0) {
        return PION_TCP_E_OS_BASE - (int32_t)e;
    }
    (void)pthread_detach(t);
    return 0;
#endif
}

static int reserve_thread(void) {
    uint64_t n = a_load64(&g_threads);
    do {
        if (n >= PION_TCP_MAX_THREADS) {
            return 0;
        }
    } while (!a_cas64(&g_threads, &n, n + 1));
    return 1;
}

static int64_t start_job_ext(
    pion_tcpio_kind_t kind,
    const uint8_t *host,
    int64_t host_len,
    int32_t port,
    int32_t timeout_ms,
    int64_t waker,
    const void *ext_wake_ops,
    int64_t ext_wake_arg) {
    if (host == NULL || host_len <= 0 || host_len > PION_TCP_MAX_HOST || timeout_ms <= 0) {
        return PION_TCP_E_INVALID_INPUT;
    }
    for (int64_t i = 0; i < host_len; i++) {
        if (host[i] <= ' ' || host[i] > '~') {
            return PION_TCP_E_INVALID_INPUT;
        }
    }
    if (waker != 0) {
        pion_tcpio_poller_t *p = acquire_poller(waker);
        if (p == NULL) {
            return PION_TCP_E_BAD_HANDLE;
        }
        release_poller(p);
    }
    int64_t now = 0;
    int32_t rc = read_clock(&now);
    if (rc == 0) {
        rc = net_init();
    }
    if (rc != 0) {
        return rc;
    }
    if (!reserve_thread()) {
        return PION_TCP_E_TOO_MANY;
    }
    pion_tcpio_job_t *j = (pion_tcpio_job_t *)calloc(1, sizeof(*j));
    int e = j != NULL ? lock_init(&j->lock) : 0;
    if (j == NULL || e != 0) {
        free(j);
        (void)a_fetch_sub64(&g_threads, 1);
        return e != 0 ? os_error(e) : PION_TCP_E_NOMEM;
    }
#if defined(PION_TCP_TESTING)
    (void)__atomic_fetch_add(&g_test_jobs, 1, __ATOMIC_SEQ_CST);
#endif
    j->kind = kind;
    j->port = port;
    j->deadline = now + (int64_t)timeout_ms * 1000000LL;
    j->waker = waker;
    j->ext_wake_ops = (const pion_tcpio_wake_ops_t *)ext_wake_ops;
    j->ext_wake_arg = ext_wake_arg;
    memcpy(j->host, host, (size_t)host_len);
    j->stream.fd = PION_TCP_BAD_FD;
    j->refs = 2;
    // The handle first: once the thread runs, nothing here can fail any more.
    pion_tcpio_item_t it;
    memset(&it, 0, sizeof(it));
    it.kind = kind;
    it.fd = PION_TCP_BAD_FD;
    it.job = j;
    int64_t h = publish(&it);
    rc = h > 0 ? start_thread(j) : PION_TCP_E_TABLE_FULL;
    if (rc == 0) {
        return h;
    }
    if (h > 0) {
        (void)retract(h, kind, &it);
    }
    job_unref(j);
    job_unref(j);
    (void)a_fetch_sub64(&g_threads, 1);
    return rc;
}

int64_t pion_tcpio_dial(const uint8_t *host, int64_t host_len, int32_t port, int32_t timeout_ms, int64_t waker) {
    if (port <= 0 || port > 65535) {
        return PION_TCP_E_INVALID_INPUT;
    }
    return start_job_ext(KIND_DIAL, host, host_len, port, timeout_ms, waker, NULL, 0);
}

int64_t pion_tcpio_dial_ext(
    const uint8_t *host,
    int64_t host_len,
    int32_t port,
    int32_t timeout_ms,
    const void *wake_ops,
    int64_t wake_arg) {
    if (port <= 0 || port > 65535) {
        return PION_TCP_E_INVALID_INPUT;
    }
    return start_job_ext(KIND_DIAL, host, host_len, port, timeout_ms, 0, wake_ops, wake_arg);
}

int64_t pion_tcpio_lookup(const uint8_t *host, int64_t host_len, int32_t timeout_ms, int64_t waker) {
    return start_job_ext(KIND_LOOKUP, host, host_len, 0, timeout_ms, waker, NULL, 0);
}

// The status of a job (`lock` held). Its limit counts even while its thread is stuck: the job then ends
// here, and what the thread still finds is dropped. So does a job whose limit cannot be told.
static int32_t job_status(pion_tcpio_job_t *j) {
    if (!j->done) {
        int64_t now = 0;
        int32_t rc = read_clock(&now);
        if (rc == 0 && now < j->deadline) {
            return PION_TCP_E_WOULD_BLOCK;
        }
        j->over = 1;
        j->done = 1;
        j->status = rc != 0 ? rc : PION_TCP_E_TIMED_OUT;
    }
    return j->status;
}

int64_t pion_tcpio_dial_take(int64_t dial) {
    pion_tcpio_slot_t *s = acquire(dial, KIND_DIAL);
    if (s == NULL) {
        return PION_TCP_E_BAD_HANDLE;
    }
    pion_tcpio_job_t *j = s->it.job;
    pion_tcpio_item_t it;
    pion_tcpio_lock(&j->lock);
    int64_t rc = job_status(j);
    it = j->stream;
    j->stream.fd = PION_TCP_BAD_FD;
    pion_tcpio_unlock(&j->lock);
    if (rc == 0) {
        rc = it.fd == PION_TCP_BAD_FD ? PION_TCP_E_INVALID_INPUT : publish(&it);
        if (rc == PION_TCP_E_TABLE_FULL) { // put it back: it can be taken once there is room
            pion_tcpio_lock(&j->lock);
            j->stream = it;
            pion_tcpio_unlock(&j->lock);
        }
    }
    release(s);
    return rc;
}

int32_t pion_tcpio_lookup_take(int64_t lookup, uint8_t *out) {
    if (out == NULL) {
        return PION_TCP_E_INVALID_INPUT;
    }
    pion_tcpio_slot_t *s = acquire(lookup, KIND_LOOKUP);
    if (s == NULL) {
        return PION_TCP_E_BAD_HANDLE;
    }
    pion_tcpio_job_t *j = s->it.job;
    pion_tcpio_lock(&j->lock);
    int32_t rc = job_status(j);
    if (rc == 0) {
        rc = j->count;
        for (int32_t i = 0; i < rc; i++) {
            put_addr(out + (size_t)i * PION_TCP_ADDR_SIZE, &j->addrs[i]);
        }
    }
    pion_tcpio_unlock(&j->lock);
    release(s);
    return rc;
}

static int32_t end_job(int64_t h, pion_tcpio_kind_t kind) {
    pion_tcpio_item_t it;
    int32_t rc = retract(h, kind, &it);
    if (rc != 0) {
        return rc;
    }
    pion_tcpio_lock(&it.job->lock);
    it.job->over = 1;
    pion_tcpio_unlock(&it.job->lock);
    job_unref(it.job);
    return 0;
}

int32_t pion_tcpio_dial_close(int64_t dial) { return end_job(dial, KIND_DIAL); }

int32_t pion_tcpio_lookup_close(int64_t lookup) { return end_job(lookup, KIND_LOOKUP); }

#if defined(PION_TCP_TESTING)
// The address `local_addr_gone` looks for from now on (nothing else uses the stream meanwhile).
int32_t pion_tcpio_test_set_local_v4(int64_t stream, int64_t ip_lo);
int32_t pion_tcpio_test_set_local_v4(int64_t stream, int64_t ip_lo) {
    pion_tcpio_slot_t *s = acquire(stream, KIND_STREAM);
    if (s == NULL) {
        return PION_TCP_E_BAD_HANDLE;
    }
    memset(&s->it.local, 0, sizeof(s->it.local));
    s->it.local.family = 4;
    s->it.local.lo = ip_lo;
    release(s);
    return 0;
}

int32_t pion_tcpio_test_nodelay(int64_t stream);
int32_t pion_tcpio_test_nodelay(int64_t stream) {
    pion_tcpio_slot_t *s = acquire(stream, KIND_STREAM);
    if (s == NULL) {
        return PION_TCP_E_BAD_HANDLE;
    }
    int on = 0;
    socklen_t len = (socklen_t)sizeof(on);
    int rc = getsockopt(s->it.fd, IPPROTO_TCP, TCP_NODELAY, (char *)&on, &len);
    release(s);
    return rc == 0 ? on != 0 : os_status(last_error());
}
#endif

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

void *pion_tcpio_strerror(int32_t code, int64_t *out_len) {
    char tmp[256];
    const char *msg = NULL;
    switch (code) {
    case 0:
        msg = "ok";
        break;
    case PION_TCP_E_WOULD_BLOCK:
        msg = "operation would block";
        break;
    case PION_TCP_E_BAD_HANDLE:
        msg = "invalid or closed TCP stream, dial, lookup or poller handle";
        break;
    case PION_TCP_E_INVALID_INPUT:
        msg = "invalid argument";
        break;
    case PION_TCP_E_NOMEM:
        msg = "out of memory";
        break;
    case PION_TCP_E_TABLE_FULL:
        msg = "TCP handle or poller table is full";
        break;
    case PION_TCP_E_TOO_MANY:
        msg = "too many dials and lookups are running";
        break;
    case PION_TCP_E_NAME_NOT_FOUND:
        msg = "host name not found";
        break;
    case PION_TCP_E_RESOLVE_FAILED:
        msg = "host name lookup failed";
        break;
    case PION_TCP_E_TIMED_OUT:
        msg = "timed out";
        break;
    default:
        break;
    }
    if (msg == NULL) {
        int os = code <= PION_TCP_E_OS_BASE ? (int)(PION_TCP_E_OS_BASE - code) : 0;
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

void pion_tcpio_free(void *ptr) { free(ptr); }
