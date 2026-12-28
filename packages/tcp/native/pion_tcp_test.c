// Standalone C11 test suite for pion_tcp.{h,c}: streams, dials and lookups over real loopback
// connections (the resolver is replaced where its answers or its speed matter), handle safety,
// races, and the poller tests of `packages/udp` run over TCP streams.
//
//   cc -std=c11 -O2 -Wall -Wextra -Werror -DPION_TCP_TESTING pion_tcp.c pion_tcp_test.c -lpthread -o t && ./t
//   (also with -fsanitize=address,undefined and -fsanitize=thread; MinGW: link -lws2_32)
//   ./t poller                        runs only the tests whose name starts with "poller"
//   PION_TCP_SILENT_MS=60000 ./t poller_silent    a longer wait on silent streams (default 300 ms)

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "pion_tcp.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET fd_t;
#define BAD_FD INVALID_SOCKET
#define SYS_REFUSED WSAECONNREFUSED
#define SYS_AGAIN WSAEWOULDBLOCK
#define SYS_INTR WSAEINTR
#define close_sock closesocket
#else
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int fd_t;
#define BAD_FD (-1)
#define SYS_REFUSED ECONNREFUSED
#define SYS_AGAIN EAGAIN
#define SYS_INTR EINTR
#define close_sock close
#endif

typedef struct addr {
    int32_t family;
    int32_t port;
    int64_t hi;
    int64_t lo;
    uint32_t scope;
} addr_t;

typedef int32_t (*resolver_t)(const char *host, int32_t port, addr_t *out, int32_t max);
extern void pion_tcpio_test_set_resolver(resolver_t fn);
extern void pion_tcpio_test_interleave(addr_t *a, int32_t n);
extern int32_t pion_tcpio_test_resolver_status(int e);
extern int32_t pion_tcpio_test_jobs(void);
extern int64_t pion_tcpio_test_take_slot(void);
extern int32_t pion_tcpio_test_free_slot(int64_t h);
extern int32_t pion_tcpio_test_threads(void);
extern void pion_tcpio_test_hold_results(int32_t on);
extern int32_t pion_tcpio_test_held_results(void);
extern int32_t pion_tcpio_test_set_local_v4(int64_t stream, int64_t ip_lo);
extern int32_t pion_tcpio_test_nodelay(int64_t stream);
extern int32_t pion_tcpio_test_poller_os_polls(void);
extern void pion_tcpio_test_set_wake_fault(int32_t status, int32_t count);
extern int32_t pion_tcpio_test_wake_faults_left(void);
extern int32_t pion_tcpio_test_wake_faults_met(void);
extern void pion_tcpio_test_cut_channel(int64_t poller);
#if defined(_WIN32)
extern int32_t pion_tcpio_test_last_ports(void);
extern int32_t pion_tcpio_test_ports_refused(void);
#endif
extern void pion_tcpio_test_set_fault(int32_t site, int32_t error, int32_t skip);
extern void pion_tcpio_test_set_visitor(void (*fn)(int32_t site));
enum { FAIL_NOTHING, FAIL_NET, FAIL_LOCK, FAIL_CLOCK, FAIL_CONNECT, FAIL_FINISH, FAIL_WAIT }; // (pion_tcpio_fault_t)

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

#define LOCALHOST ((int64_t)0x7F000001)
#define SECOND 1000000000LL

static void sleep_ms(int ms) {
#if defined(_WIN32)
    Sleep((DWORD)ms);
#else
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
#endif
}

// The tests' own reading of the clock behind `pion_tcpio_monotonic_ns`, which some tests make fail.
static int64_t now_ns(void) {
#if defined(_WIN32)
    LARGE_INTEGER f;
    LARGE_INTEGER t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return t.QuadPart / f.QuadPart * SECOND + t.QuadPart % f.QuadPart * SECOND / f.QuadPart;
#elif defined(__APPLE__)
    return (int64_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * SECOND + ts.tv_nsec;
#endif
}
static int64_t ms_since(int64_t t0) { return (now_ns() - t0) / 1000000LL; }

// ---------------------------------------------------------------------------------------------
// The other side: plain sockets
// ---------------------------------------------------------------------------------------------

static addr_t v4_addr(int32_t port) {
    addr_t a = {4, port, 0, LOCALHOST, 0};
    return a;
}

// A bound loopback socket and its port; listening when `backlog` > 0. BAD_FD without that family.
static fd_t server(int32_t family, int backlog, int32_t *port) {
    struct sockaddr_storage ss;
    socklen_t len;
    memset(&ss, 0, sizeof(ss));
    if (family == 4) {
        struct sockaddr_in *in = (struct sockaddr_in *)&ss;
        in->sin_family = AF_INET;
        in->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        len = (socklen_t)sizeof(*in);
    } else {
        struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)&ss;
        in6->sin6_family = AF_INET6;
        in6->sin6_addr.s6_addr[15] = 1;
        len = (socklen_t)sizeof(*in6);
    }
    fd_t fd = socket(family == 4 ? AF_INET : AF_INET6, SOCK_STREAM, 0);
    if (fd == BAD_FD) {
        return BAD_FD;
    }
    int rc = bind(fd, (struct sockaddr *)&ss, len);
#if defined(_WIN32)
    if (rc != 0 && WSAGetLastError() == WSAENOBUFS) { // 65534 was taken: see `bind_port` in pion_tcp.c
        rc = bind(fd, (struct sockaddr *)&ss, len);
    }
#endif
    if (rc != 0) {
        close_sock(fd);
        return BAD_FD;
    }
    CHECK(getsockname(fd, (struct sockaddr *)&ss, &len) == 0, "getsockname");
    *port = ntohs(family == 4 ? ((struct sockaddr_in *)&ss)->sin_port : ((struct sockaddr_in6 *)&ss)->sin6_port);
    CHECK(backlog == 0 || listen(fd, backlog) == 0, "listen");
    return fd;
}

static int can_accept(fd_t fd, int ms) {
    fd_set in;
    FD_ZERO(&in);
    FD_SET(fd, &in);
    struct timeval tv = {ms / 1000, (ms % 1000) * 1000};
    return select((int)fd + 1, &in, NULL, NULL, &tv) == 1;
}

// The next connection. Its close resets it, so that the tests leave no port in TIME_WAIT.
static fd_t accept_one(fd_t listener) {
    CHECK(can_accept(listener, 10000), "no connection came");
    fd_t fd = accept(listener, NULL, NULL);
    CHECK(fd != BAD_FD, "accept");
    struct linger l = {1, 0};
    CHECK(setsockopt(fd, SOL_SOCKET, SO_LINGER, (const char *)&l, sizeof(l)) == 0, "linger");
    return fd;
}

static int64_t dial(const char *host, int32_t port, int32_t timeout_ms, int64_t waker) {
    return pion_tcpio_dial((const uint8_t *)host, (int64_t)strlen(host), port, timeout_ms, waker);
}

static int64_t lookup(const char *host, int32_t timeout_ms, int64_t waker) {
    return pion_tcpio_lookup((const uint8_t *)host, (int64_t)strlen(host), timeout_ms, waker);
}

// Waits for the result of a dial and closes the dial.
static int64_t finish_dial(int64_t d) {
    CHECK(d > 0, "dial %lld", (long long)d);
    int64_t rc = 0;
    int64_t limit = now_ns() + 20 * SECOND;
    while ((rc = pion_tcpio_dial_take(d)) == PION_TCP_E_WOULD_BLOCK) {
        CHECK(now_ns() < limit, "the dial never ended");
        struct timespec ts = {0, 20000};
        nanosleep(&ts, NULL);
    }
    CHECK(pion_tcpio_dial_close(d) == 0, "close dial");
    return rc;
}

static volatile int64_t g_peers[4096]; // atomics: the accepted end of each test stream, + 1

static fd_t peer_of(int64_t s) { return (fd_t)(__atomic_load_n(&g_peers[(s & 0xFFFF) - 1], __ATOMIC_SEQ_CST) - 1); }

// A connected stream; `close_stream` closes both ends.
static int64_t open_stream(void) {
    int32_t port = 0;
    fd_t l = server(4, 8, &port);
    CHECK(l != BAD_FD, "listener");
    int64_t s = finish_dial(dial("127.0.0.1", port, 10000, 0));
    CHECK(s > 0, "connect: %lld", (long long)s);
    fd_t peer = accept_one(l);
    close_sock(l);
    __atomic_store_n(&g_peers[(s & 0xFFFF) - 1], (int64_t)peer + 1, __ATOMIC_SEQ_CST);
    return s;
}

static int32_t close_stream(int64_t s) {
    fd_t peer = peer_of(s);
    int32_t rc = pion_tcpio_close(s);
    if (rc == 0) {
        close_sock(peer);
    }
    return rc;
}

static int peer_send(int64_t s, const char *data, int len) { return send(peer_of(s), data, len, 0) == len; }

// Until every job is freed and every thread is gone.
static void await_jobs_gone(void) {
    int64_t limit = now_ns() + 10 * SECOND;
    while (pion_tcpio_test_jobs() != 0 || pion_tcpio_test_threads() != 0) {
        CHECK(now_ns() < limit, "%d jobs and %d threads are left", pion_tcpio_test_jobs(), pion_tcpio_test_threads());
        sleep_ms(1);
    }
}

// Until every thread is gone; open handles keep their jobs.
static void await_threads_gone(void) {
    int64_t limit = now_ns() + 10 * SECOND;
    while (pion_tcpio_test_threads() != 0) {
        CHECK(now_ns() < limit, "%d threads are left", pion_tcpio_test_threads());
        sleep_ms(1);
    }
}

// Until a thread has its result and keeps it (`pion_tcpio_test_hold_results`).
static void await_held(void) {
    int64_t limit = now_ns() + 10 * SECOND;
    while (pion_tcpio_test_held_results() != 1) {
        CHECK(now_ns() < limit, "the thread never connected");
        sleep_ms(1);
    }
}

// Open descriptors (0 on Windows, where they cannot be told).
static int open_fds(void) {
    int n = 0;
#if !defined(_WIN32)
    for (int fd = 0; fd < 2048; fd++) {
        n += fcntl(fd, F_GETFD) >= 0;
    }
#endif
    return n;
}

// ---------------------------------------------------------------------------------------------
// Resolvers of the tests
// ---------------------------------------------------------------------------------------------

static addr_t g_answers[8];
static int32_t g_answer_count = 0;
static int32_t answer(const char *host, int32_t port, addr_t *out, int32_t max) {
    (void)host;
    (void)port;
    CHECK(g_answer_count <= max, "room");
    memcpy(out, g_answers, (size_t)g_answer_count * sizeof(addr_t));
    return g_answer_count;
}

static void answer_ports(int32_t first, int32_t second) {
    g_answers[0] = v4_addr(first);
    g_answers[1] = v4_addr(second);
    g_answer_count = 2;
    pion_tcpio_test_set_resolver(answer);
}

static pthread_mutex_t g_block_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_block_cond = PTHREAD_COND_INITIALIZER;
static int g_blocked = 0; // resolvers waiting
static int g_open = 0;    // let them go

// Blocks until `unblock_resolvers`, as a resolver whose server never answers does.
static int32_t blocked_answer(const char *host, int32_t port, addr_t *out, int32_t max) {
    pthread_mutex_lock(&g_block_lock);
    g_blocked++;
    pthread_cond_broadcast(&g_block_cond);
    while (!g_open) {
        pthread_cond_wait(&g_block_cond, &g_block_lock);
    }
    g_blocked--;
    pthread_mutex_unlock(&g_block_lock);
    return answer(host, port, out, max);
}

static int blocked_resolvers(void) {
    pthread_mutex_lock(&g_block_lock);
    int n = g_blocked;
    pthread_mutex_unlock(&g_block_lock);
    return n;
}

static void await_blocked(int n) {
    pthread_mutex_lock(&g_block_lock);
    while (g_blocked < n) {
        pthread_cond_wait(&g_block_cond, &g_block_lock);
    }
    pthread_mutex_unlock(&g_block_lock);
}

static void block_resolvers(void) {
    g_open = 0;
    pion_tcpio_test_set_resolver(blocked_answer);
}

static void unblock_resolvers(void) {
    pthread_mutex_lock(&g_block_lock);
    g_open = 1;
    pthread_cond_broadcast(&g_block_cond);
    pthread_mutex_unlock(&g_block_lock);
}

// ---------------------------------------------------------------------------------------------
// Streams
// ---------------------------------------------------------------------------------------------

static int32_t rec_i32(const uint8_t *p) {
    int32_t v;
    memcpy(&v, p, 4);
    return v;
}
static int64_t rec_i64(const uint8_t *p) {
    int64_t v;
    memcpy(&v, p, 8);
    return v;
}

static int64_t read_wait(int64_t s, uint8_t *buf, int64_t cap) {
    int64_t limit = now_ns() + 10 * SECOND;
    for (;;) {
        int64_t n = pion_tcpio_read(s, buf, cap, 0, cap);
        if (n != PION_TCP_E_WOULD_BLOCK) {
            return n;
        }
        CHECK(now_ns() < limit, "nothing to read");
        sleep_ms(1);
    }
}

static void check_echo(int32_t family, const char *host) {
    int32_t port = 0;
    fd_t l = server(family, 8, &port);
    if (l == BAD_FD) {
        CHECK(family == 6, "no IPv4 loopback");
        printf("skip: no IPv6 loopback\n");
        return;
    }
    int64_t s = finish_dial(dial(host, port, 10000, 0));
    CHECK(s > 0, "%s: %lld", host, (long long)s);
    fd_t peer = accept_one(l);
    CHECK(pion_tcpio_test_nodelay(s) == 1, "TCP_NODELAY");

    uint8_t rec[2 * PION_TCP_ADDR_SIZE];
    CHECK(pion_tcpio_addrs(s, rec) == 0, "addrs");
    const uint8_t *to = rec + PION_TCP_ADDR_SIZE;
    int64_t lo = family == 4 ? LOCALHOST : 1;
    CHECK(rec_i32(rec) == family && rec_i32(rec + 4) > 0 && rec_i64(rec + 8) == 0 && rec_i64(rec + 16) == lo, "local");
    CHECK(rec_i32(to) == family && rec_i32(to + 4) == port && rec_i64(to + 8) == 0 && rec_i64(to + 16) == lo, "peer");
    CHECK(pion_tcpio_local_addr_gone(s) == 0, "the loopback address is there");

    uint8_t buf[64];
    CHECK(pion_tcpio_read(s, buf, 64, 0, 64) == PION_TCP_E_WOULD_BLOCK, "nothing to read yet");
    CHECK(pion_tcpio_write(s, (const uint8_t *)"xhello", 6, 1, 5) == 5, "write");
    char got[8];
    int have = 0;
    while (have < 5) {
        int n = (int)recv(peer, got + have, 5 - have, 0);
        CHECK(n > 0, "peer recv");
        have += n;
    }
    CHECK(memcmp(got, "hello", 5) == 0, "bytes");
    CHECK(send(peer, "abc", 3, 0) == 3, "peer send");
    memset(buf, 0, sizeof(buf));
    CHECK(read_wait(s, buf, 2) == 2 && memcmp(buf, "ab", 2) == 0, "a short read");
    CHECK(pion_tcpio_read(s, buf, 64, 10, 54) == 1 && buf[10] == 'c' && buf[9] == 0 && buf[11] == 0, "at its offset");

    // The end of the stream reads as 0, again and again.
    CHECK(shutdown(peer, 1) == 0, "peer shutdown");
    CHECK(read_wait(s, buf, 64) == 0 && pion_tcpio_read(s, buf, 64, 0, 64) == 0, "end");
    CHECK(pion_tcpio_write(s, buf, 1, 0, 1) == 1, "the other direction still works");
    CHECK(pion_tcpio_close(s) == 0 && pion_tcpio_close(s) == PION_TCP_E_BAD_HANDLE, "close twice");
    CHECK(pion_tcpio_read(s, buf, 64, 0, 64) == PION_TCP_E_BAD_HANDLE, "read after close");
    CHECK(pion_tcpio_write(s, buf, 1, 0, 1) == PION_TCP_E_BAD_HANDLE, "write after close");
    CHECK(pion_tcpio_addrs(s, rec) == PION_TCP_E_BAD_HANDLE, "addrs after close");
    CHECK(pion_tcpio_local_addr_gone(s) == PION_TCP_E_BAD_HANDLE, "local_addr_gone after close");
    close_sock(peer);
    close_sock(l);
}

static void test_stream_echo(void) {
    check_echo(4, "127.0.0.1");
    check_echo(4, "::ffff:127.0.0.1"); // dialled as IPv4
    check_echo(6, "::1");
}

// Writes until the OS takes no more, then the peer reads every byte back in order.
static void test_stream_backpressure(void) {
    int64_t s = open_stream();
    fd_t peer = peer_of(s);
    static uint8_t out[1 << 16];
    static uint8_t in[1 << 16];
    for (size_t i = 0; i < sizeof(out); i++) {
        out[i] = (uint8_t)(i * 31 + (i >> 8));
    }
    int64_t p = pion_tcpio_poller_open();
    pion_tcpio_event_t ev[2];
    CHECK(pion_tcpio_poller_add(p, s, 1, PION_TCP_EVENT_WRITE) == 0, "add");
    // The OS may still move bytes to the peer's buffer after it refused some, so this fills up until
    // it stays full. A stream reported writable takes at least a byte each time.
    int64_t sent = 0;
    while (pion_tcpio_poller_wait(p, ev, 2, 20) == 1) {
        CHECK(ev[0].events == PION_TCP_EVENT_WRITE, "events %d", ev[0].events);
        int64_t before = sent;
        for (;;) {
            int64_t at = sent % (int64_t)sizeof(out);
            int64_t n = pion_tcpio_write(s, out, sizeof(out), at, (int64_t)sizeof(out) - at);
            if (n == PION_TCP_E_WOULD_BLOCK) {
                break;
            }
            CHECK(n > 0, "write %lld", (long long)n);
            sent += n;
            CHECK(sent < (1LL << 30), "the OS takes everything");
        }
        CHECK(sent > before, "reported writable, but full");
    }
    CHECK(sent > 0, "never writable");
    int64_t got = 0;
    while (got < sent) {
        int n = (int)recv(peer, (char *)in, sizeof(in), 0);
        CHECK(n > 0, "peer recv");
        for (int i = 0; i < n; i++, got++) {
            if (in[i] != out[got % (int64_t)sizeof(out)]) {
                CHECK(0, "byte %lld differs", (long long)got);
            }
        }
    }
    CHECK(got == sent, "%lld of %lld", (long long)got, (long long)sent);
    CHECK(pion_tcpio_poller_wait(p, ev, 2, 5000) == 1 && ev[0].events == PION_TCP_EVENT_WRITE, "writable again");
    pion_tcpio_poller_close(p);
    close_stream(s);
}

// A write to a connection the peer reset is an error, not a signal, and its addresses are still known.
static void test_stream_reset(void) {
    int64_t s = open_stream();
    int64_t p = pion_tcpio_poller_open();
    pion_tcpio_event_t ev[2];
    CHECK(pion_tcpio_poller_add(p, s, 1, PION_TCP_EVENT_READ) == 0, "add");
    close_sock(peer_of(s)); // (resets)
    CHECK(pion_tcpio_poller_wait(p, ev, 2, 5000) == 1 && ev[0].events == PION_TCP_EVENT_READ, "a reset is ready to be read");
    uint8_t b[1] = {1};
    int64_t rc = pion_tcpio_read(s, b, 1, 0, 1);
    CHECK(rc < PION_TCP_E_OS_BASE, "read: %lld", (long long)rc);
    for (int i = 0; i < 3; i++) {
        rc = pion_tcpio_write(s, b, 1, 0, 1);
        CHECK(rc < PION_TCP_E_OS_BASE, "write: %lld", (long long)rc);
    }
    uint8_t rec[2 * PION_TCP_ADDR_SIZE];
    CHECK(pion_tcpio_addrs(s, rec) == 0 && rec_i64(rec + 16) == LOCALHOST, "addrs of a broken stream");
    CHECK(pion_tcpio_local_addr_gone(s) == 0, "local_addr_gone of a broken stream");
    pion_tcpio_poller_close(p);
    CHECK(pion_tcpio_close(s) == 0, "close");
}

static void test_stream_addr_gone(void) {
    int64_t s = open_stream();
    CHECK(pion_tcpio_local_addr_gone(s) == 0, "there");
    CHECK(pion_tcpio_test_set_local_v4(s, 0xC0000201LL) == 0, "192.0.2.1"); // (no machine has it, RFC 5737)
    CHECK(pion_tcpio_local_addr_gone(s) == 1, "gone");
    close_stream(s);
}

static void test_invalid(void) {
    uint8_t b[8] = {0};
    int64_t s = open_stream();
    CHECK(pion_tcpio_read(s, NULL, 8, 0, 8) == PION_TCP_E_INVALID_INPUT, "NULL");
    const int64_t bad[7][3] = {{8, 0, 0}, {8, 0, -1}, {8, -1, 1}, {8, 0, 9}, {8, 8, 1}, {8, 1, INT64_MAX}, {-1, 0, 1}};
    for (int i = 0; i < 7; i++) {
        CHECK(pion_tcpio_read(s, b, bad[i][0], bad[i][1], bad[i][2]) == PION_TCP_E_INVALID_INPUT, "read %d", i);
        CHECK(pion_tcpio_write(s, b, bad[i][0], bad[i][1], bad[i][2]) == PION_TCP_E_INVALID_INPUT, "write %d", i);
    }
    CHECK(pion_tcpio_addrs(s, NULL) == PION_TCP_E_INVALID_INPUT, "addrs NULL");
    CHECK(pion_tcpio_lookup_take(s, NULL) == PION_TCP_E_INVALID_INPUT, "take NULL");

    CHECK(dial("127.0.0.1", 0, 100, 0) == PION_TCP_E_INVALID_INPUT, "port 0");
    CHECK(dial("127.0.0.1", 65536, 100, 0) == PION_TCP_E_INVALID_INPUT, "port 65536");
    CHECK(dial("127.0.0.1", 1, 0, 0) == PION_TCP_E_INVALID_INPUT, "timeout 0");
    CHECK(dial("127.0.0.1", 1, -1, 0) == PION_TCP_E_INVALID_INPUT, "timeout -1");
    CHECK(pion_tcpio_dial((const uint8_t *)"a\0b", 3, 1, 100, 0) == PION_TCP_E_INVALID_INPUT, "NUL");
    CHECK(pion_tcpio_dial(NULL, 3, 1, 100, 0) == PION_TCP_E_INVALID_INPUT, "NULL host");
    char big[PION_TCP_MAX_HOST + 2];
    memset(big, 'a', sizeof(big));
    CHECK(pion_tcpio_lookup((const uint8_t *)big, PION_TCP_MAX_HOST + 1, 100, 0) == PION_TCP_E_INVALID_INPUT, "long");
    CHECK(lookup("", 100, 0) == PION_TCP_E_INVALID_INPUT && lookup("a b", 100, 0) == PION_TCP_E_INVALID_INPUT, "host");
    CHECK(lookup("\xC3\xA9.example", 100, 0) == PION_TCP_E_INVALID_INPUT, "not ASCII");
    CHECK(lookup("127.0.0.1", 100, 12345) == PION_TCP_E_BAD_HANDLE, "forged waker");
    int64_t p = pion_tcpio_poller_open();
    CHECK(pion_tcpio_poller_close(p) == 0, "close");
    CHECK(lookup("127.0.0.1", 100, p) == PION_TCP_E_BAD_HANDLE, "stale waker");

    // A handle is good for its own kind only, and a wrong call leaves it as it was.
    int64_t l = lookup("127.0.0.1", 5000, 0);
    int64_t d = dial("127.0.0.1", 1, 5000, 0);
    uint8_t out[PION_TCP_MAX_ADDRS * PION_TCP_ADDR_SIZE];
    CHECK(l > 0 && d > 0, "start");
    CHECK(pion_tcpio_read(l, b, 8, 0, 8) == PION_TCP_E_BAD_HANDLE, "a lookup is not a stream");
    CHECK(pion_tcpio_dial_take(l) == PION_TCP_E_BAD_HANDLE, "a lookup is not a dial");
    CHECK(pion_tcpio_lookup_take(d, out) == PION_TCP_E_BAD_HANDLE, "a dial is not a lookup");
    CHECK(pion_tcpio_dial_take(s) == PION_TCP_E_BAD_HANDLE, "a stream is not a dial");
    CHECK(pion_tcpio_close(d) == PION_TCP_E_BAD_HANDLE && pion_tcpio_close(l) == PION_TCP_E_BAD_HANDLE, "close by kind");
    CHECK(pion_tcpio_dial_close(l) == PION_TCP_E_BAD_HANDLE && pion_tcpio_lookup_close(d) == PION_TCP_E_BAD_HANDLE, "close by kind");
    CHECK(pion_tcpio_dial_close(s) == PION_TCP_E_BAD_HANDLE, "close by kind");
    CHECK(pion_tcpio_lookup_close(l) == 0 && pion_tcpio_dial_close(d) == 0, "close");
    CHECK(pion_tcpio_lookup_close(l) == PION_TCP_E_BAD_HANDLE && pion_tcpio_dial_close(d) == PION_TCP_E_BAD_HANDLE, "twice");
    CHECK(pion_tcpio_dial_take(d) == PION_TCP_E_BAD_HANDLE && pion_tcpio_lookup_take(l, out) == PION_TCP_E_BAD_HANDLE, "stale");
    int64_t next = open_stream();
    CHECK(next != l && next != d && pion_tcpio_close(l) == PION_TCP_E_BAD_HANDLE, "a reused slot has a new handle");
    const int64_t forged[4] = {0, -1, ((int64_t)1 << 16) | 4097, INT64_MAX};
    for (int i = 0; i < 4; i++) {
        CHECK(pion_tcpio_close(forged[i]) == PION_TCP_E_BAD_HANDLE, "forged %d", i);
        CHECK(pion_tcpio_read(forged[i], b, 8, 0, 8) == PION_TCP_E_BAD_HANDLE, "forged %d", i);
    }
    close_stream(next);
    CHECK(close_stream(s) == 0, "the stream is still good");
    await_jobs_gone();
}

static void test_strerror(void) {
    const int32_t codes[] = {0, -1, -2, -3, -4, -5, -6, -7, -8, -9, PION_TCP_E_OS_BASE - SYS_REFUSED, INT32_MIN};
    for (size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
        int64_t len = 0;
        char *m = pion_tcpio_strerror(codes[i], &len);
        CHECK(m != NULL && len > 0, "code %d", codes[i]);
        CHECK(codes[i] < -9 || (len < 9 || memcmp(m, "os error ", 9) != 0), "code %d has its own text", codes[i]);
        pion_tcpio_free(m);
    }
}

// ---------------------------------------------------------------------------------------------
// Dials & lookups
// ---------------------------------------------------------------------------------------------

// Keep a connection pending on loopback. On macOS a bound port gives no answer until listen,
// whereas a full queue can reset the connection (Darwin 27). On Windows connect keeps trying
// a refused port for about 2 s. On Linux a full queue drops the attempts.
typedef struct hole {
    fd_t listener;
    int32_t port;
    fd_t fill[16];
    int filled;
} hole_t;

static void dig(hole_t *h) {
    h->filled = 0;
#if defined(_WIN32) || defined(__APPLE__)
    h->listener = server(4, 0, &h->port);
#else
    h->listener = server(4, 1, &h->port);
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons((uint16_t)h->port);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for (int full = 0; !full;) {
        CHECK(h->filled < 16, "the queue never fills");
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        CHECK(fd >= 0 && fcntl(fd, F_SETFL, O_NONBLOCK) == 0, "socket");
        h->fill[h->filled++] = fd;
        (void)connect(fd, (struct sockaddr *)&to, sizeof(to));
        fd_set out;
        FD_ZERO(&out);
        FD_SET(fd, &out);
        struct timeval tv = {0, 30000};
        full = select(fd + 1, NULL, &out, NULL, &tv) == 0;
    }
#endif
    CHECK(h->listener != BAD_FD, "listener");
}

static void fill_in(hole_t *h) {
    for (int i = 0; i < h->filled; i++) {
        close_sock(h->fill[i]);
    }
    close_sock(h->listener);
}

// The first address swallows the attempt: the second is tried 250 ms later and wins, and the first
// attempt is closed. The poller given as waker hears of it.
static void test_dial_blackhole_then_good(void) {
    int before = open_fds();
    hole_t h;
    dig(&h);
    int32_t port = 0;
    fd_t l = server(4, 8, &port);
    answer_ports(h.port, port);
    int64_t p = pion_tcpio_poller_open();
    pion_tcpio_event_t ev[2];
    int64_t t0 = now_ns();
    int64_t d = dial("two.example", 1, 10000, p);
    CHECK(d > 0 && pion_tcpio_dial_take(d) == PION_TCP_E_WOULD_BLOCK, "running");
    CHECK(pion_tcpio_poller_wait(p, ev, 2, 150) == 0, "nothing at 150 ms");
    CHECK(!can_accept(l, 0), "the second address is not tried yet");
    CHECK(pion_tcpio_poller_wait(p, ev, 2, 10000) == 1 && ev[0].events == PION_TCP_EVENT_WAKE, "woken");
    int64_t took = ms_since(t0);
    int64_t s = pion_tcpio_dial_take(d);
    CHECK(s > 0, "connected: %lld", (long long)s);
    CHECK(took >= PION_TCP_STAGGER_MS && took < 1500, "after %lld ms", (long long)took);
    uint8_t rec[2 * PION_TCP_ADDR_SIZE];
    CHECK(pion_tcpio_addrs(s, rec) == 0 && rec_i32(rec + PION_TCP_ADDR_SIZE + 4) == port, "the second address");
    CHECK(pion_tcpio_dial_take(d) == PION_TCP_E_INVALID_INPUT, "a stream is taken once");
    CHECK(pion_tcpio_dial_close(d) == 0 && pion_tcpio_test_nodelay(s) == 1, "the stream outlives its dial");
    close_sock(accept_one(l));
    CHECK(pion_tcpio_close(s) == 0 && pion_tcpio_poller_close(p) == 0, "close");
    close_sock(l);
    fill_in(&h);
    await_jobs_gone();
    CHECK(open_fds() == before, "%d descriptors, %d before", open_fds(), before);
    pion_tcpio_test_set_resolver(NULL);
}

// The other order, and two good addresses: the first wins at once, the second is never tried.
static void test_dial_first_wins(void) {
    int32_t a = 0;
    int32_t b = 0;
    fd_t la = server(4, 8, &a);
    fd_t lb = server(4, 8, &b);
    answer_ports(a, b);
    int64_t s = finish_dial(dial("two.example", 1, 10000, 0));
    CHECK(s > 0, "connected: %lld", (long long)s);
    close_sock(accept_one(la));
    CHECK(!can_accept(lb, PION_TCP_STAGGER_MS + 50), "one connection only");
    CHECK(pion_tcpio_close(s) == 0, "close");
    close_sock(la);
    close_sock(lb);
    pion_tcpio_test_set_resolver(NULL);
}

// Lets in whoever still tries to connect, which nobody does for long on Windows.
static void open_up(hole_t *h) {
#if defined(__APPLE__)
    CHECK(listen(h->listener, 1) == 0, "listen");
#else
    close_sock(h->fill[--h->filled]); // (the one that never got in)
    for (int i = 0; i < h->filled; i++) {
        close_sock(accept_one(h->listener));
    }
#endif
}

// These belong to the thread of the dial while it runs.
static int g_hold_at = FAIL_NOTHING; // where it is held up, once, for longer than the delay between two attempts
static hole_t *g_hole = NULL;        // opens up once the second attempt began, and holds it up until both connected
static fd_t g_first;                 // the listeners
static fd_t g_second;
static int g_interrupts = 0;         // so many of its waits are interrupted
static int g_attempts = 0;
static int64_t g_attempt_ns[2];      // when each began

static void hold_dial_up(int32_t site) {
    if (site < FAIL_CONNECT) {
        return; // (not only that thread comes there)
    }
    if (site == g_hold_at) {
        g_hold_at = FAIL_NOTHING;
        sleep_ms(PION_TCP_STAGGER_MS + 10);
        CHECK(site != FAIL_WAIT || can_accept(g_first, 10000), "the first attempt never connects");
    }
    if (site == FAIL_CONNECT) {
        g_attempt_ns[g_attempts++] = now_ns();
    }
    if (site == FAIL_WAIT) {
        if (g_hole != NULL && g_attempts == 2) {
            open_up(g_hole);
            g_hole = NULL;
            CHECK(can_accept(g_first, 10000) && can_accept(g_second, 10000), "both connect");
        }
        pion_tcpio_test_set_fault(g_interrupts-- > 0 ? FAIL_WAIT : FAIL_NOTHING, SYS_INTR, 0);
    }
}

// The machine has too much to do and holds the thread up, so that the clock says other things than the attempts.
static void test_dial_held_up(void) {
    int before = open_fds();
    uint8_t rec[2 * PION_TCP_ADDR_SIZE];
    hole_t h;
    dig(&h);
    int32_t a = 0;
    int32_t b = 0;
    fd_t la = server(4, 8, &a);
    fd_t lb = server(4, 8, &b);
    pion_tcpio_test_set_visitor(hold_dial_up);

    // Before the first attempt begins: this one, which gets no answer, still has its whole delay. Then until both connected.
    answer_ports(h.port, b);
    g_hold_at = FAIL_CONNECT;
#if !defined(_WIN32)
    g_hole = &h;
#endif
    g_first = h.listener;
    g_second = lb;
    int32_t wins = g_hole != NULL ? h.port : b;
    int64_t s = finish_dial(dial("two.example", 1, 15000, 0));
    await_threads_gone();
    int64_t delay = g_attempt_ns[1] - g_attempt_ns[0];
    CHECK(s > 0 && g_attempts == 2, "%lld after %d attempts", (long long)s, g_attempts);
    CHECK(delay >= PION_TCP_STAGGER_MS * 1000000LL, "the second began %lld ns after the first", (long long)delay);
    CHECK(pion_tcpio_addrs(s, rec) == 0 && rec_i32(rec + PION_TCP_ADDR_SIZE + 4) == wins, "the first to connect wins");
    close_sock(accept_one(lb));
    CHECK(pion_tcpio_close(s) == 0, "close");

    // While it waits, until the first attempt connected and the second is due: the first is asked before, until it answers.
    answer_ports(a, b);
    g_hold_at = FAIL_WAIT;
    g_first = la;
    g_interrupts = 2;
    g_attempts = 0;
    s = finish_dial(dial("two.example", 1, 15000, 0));
    await_threads_gone();
    CHECK(s > 0 && g_attempts == 1, "%lld after %d attempts", (long long)s, g_attempts);
    close_sock(accept_one(la));
    CHECK(pion_tcpio_close(s) == 0, "close");

    pion_tcpio_test_set_visitor(NULL);
    pion_tcpio_test_set_resolver(NULL);
    close_sock(la);
    close_sock(lb);
    fill_in(&h);
    await_jobs_gone();
    CHECK(open_fds() == before, "%d descriptors, %d before", open_fds(), before);
}

static void test_dial_refused(void) {
    // Ports nobody listens on. (macOS never answers for a port that is bound but not listening.)
    const int32_t closed = 1;
    const int32_t closed2 = 2;
    int32_t port = 0;
    fd_t l = server(4, 8, &port);
    answer_ports(closed, port);
#if !defined(_WIN32) // (Windows tries a refused address again for about 2 s, so there the stagger decides)
    int64_t best = INT64_MAX;
    for (int i = 0; i < 5; i++) {
        int64_t t0 = now_ns();
        int64_t s = finish_dial(dial("two.example", 1, 10000, 0));
        int64_t took = ms_since(t0);
        CHECK(s > 0, "connected: %lld", (long long)s);
        close_sock(accept_one(l));
        CHECK(pion_tcpio_close(s) == 0, "close");
        best = took < best ? took : best;
    }
    CHECK(best < 100, "a refused address does not wait for the stagger: %lld ms", (long long)best);
#endif
    answer_ports(closed, closed2);
    int64_t rc = finish_dial(dial("two.example", 1, 10000, 0));
    CHECK(rc == PION_TCP_E_OS_BASE - SYS_REFUSED, "refused: %lld", (long long)rc);
    close_sock(l);
    pion_tcpio_test_set_resolver(NULL);
    await_jobs_gone();
}

static void test_dial_timeout(void) {
    int before = open_fds();
    hole_t h;
    dig(&h);
    int64_t p = pion_tcpio_poller_open();
    pion_tcpio_event_t ev[2];
    int64_t t0 = now_ns();
    int64_t d = dial("127.0.0.1", h.port, 120, p);
    CHECK(pion_tcpio_poller_wait(p, ev, 2, 10000) == 1 && ev[0].events == PION_TCP_EVENT_WAKE, "woken at the limit");
    int64_t took = ms_since(t0);
    CHECK(pion_tcpio_dial_take(d) == PION_TCP_E_TIMED_OUT && pion_tcpio_dial_take(d) == PION_TCP_E_TIMED_OUT, "timed out");
    CHECK(took >= 119 && took < 1500, "after %lld ms", (long long)took);
    CHECK(pion_tcpio_dial_close(d) == 0, "close");

    // Closed while it connects: the attempt is dropped soon, long before its limit.
    d = dial("127.0.0.1", h.port, 60000, p);
    CHECK(d > 0, "dial");
    sleep_ms(20);
    CHECK(pion_tcpio_dial_close(d) == 0, "cancel");
    await_jobs_gone();
    CHECK(pion_tcpio_poller_wait(p, ev, 2, 0) == 0, "a cancelled dial wakes nobody");
    pion_tcpio_poller_close(p);
    fill_in(&h);
    CHECK(open_fds() == before, "%d descriptors, %d before", open_fds(), before);
}

// The resolver hangs: a close returns at once, the job is freed when the resolver lets go, and until
// then its thread counts against the limit.
static void test_blocked_resolver(void) {
    int before = open_fds();
    int32_t port = 0;
    fd_t l = server(4, 8, &port);
    answer_ports(port, port);
    block_resolvers();
    int64_t best_ns = INT64_MAX;
    for (int i = 0; i < 10; i++) {
        int64_t h = i % 2 == 0 ? dial("slow.example", 1, 60000, 0) : lookup("slow.example", 60000, 0);
        CHECK(h > 0, "start %lld", (long long)h);
        await_blocked(i + 1);
        int64_t t0 = now_ns();
        CHECK((i % 2 == 0 ? pion_tcpio_dial_close(h) : pion_tcpio_lookup_close(h)) == 0, "close");
        int64_t ns = now_ns() - t0;
        best_ns = ns < best_ns ? ns : best_ns;
        CHECK(blocked_resolvers() == i + 1, "the close waited for no resolver");
        CHECK(pion_tcpio_test_jobs() == i + 1, "the thread still has its job");
    }
    CHECK(best_ns < 10000000LL, "a close takes %lld ns at best", (long long)best_ns);

    // The limit passes while the resolver hangs: the result is there all the same, and stays.
    int64_t d = dial("slow.example", 1, 30, 0);
    int64_t k = lookup("slow.example", 30, 0);
    uint8_t out[PION_TCP_MAX_ADDRS * PION_TCP_ADDR_SIZE];
    sleep_ms(35);
    CHECK(pion_tcpio_dial_take(d) == PION_TCP_E_TIMED_OUT && pion_tcpio_lookup_take(k, out) == PION_TCP_E_TIMED_OUT, "limit");

    int64_t rest[PION_TCP_MAX_THREADS];
    int n = 0;
    for (; n < PION_TCP_MAX_THREADS - 12; n++) {
        rest[n] = lookup("slow.example", 60000, 0);
        CHECK(rest[n] > 0, "start %d", n);
    }
    CHECK(lookup("slow.example", 60000, 0) == PION_TCP_E_TOO_MANY, "one too many");
    CHECK(dial("127.0.0.1", port, 60000, 0) == PION_TCP_E_TOO_MANY, "one too many");
    CHECK(pion_tcpio_test_threads() == PION_TCP_MAX_THREADS, "threads");
    for (int i = 0; i < n; i++) {
        CHECK(pion_tcpio_lookup_close(rest[i]) == 0, "close %d", i);
    }
    CHECK(lookup("slow.example", 60000, 0) == PION_TCP_E_TOO_MANY, "cancelled ones still hold their threads");
    unblock_resolvers();
    await_threads_gone();
    CHECK(pion_tcpio_test_jobs() == 2, "only the two open handles keep their jobs");
    CHECK(pion_tcpio_dial_take(d) == PION_TCP_E_TIMED_OUT, "a late answer changes nothing");
    CHECK(pion_tcpio_dial_close(d) == 0 && pion_tcpio_lookup_close(k) == 0, "close");
    await_jobs_gone();
    CHECK(!can_accept(l, 0), "a cancelled dial connects nowhere");
    close_sock(l);
    pion_tcpio_test_set_resolver(NULL);
    CHECK(open_fds() == before, "%d descriptors, %d before", open_fds(), before);
}

// A dial closed after its connection was made and before the thread handed it over: the connection is closed.
static void test_late_connection(void) {
    int before = open_fds();
    int32_t port = 0;
    fd_t l = server(4, 8, &port);
    int64_t p = pion_tcpio_poller_open();
    CHECK(p > 0, "poller_open %lld", (long long)p);
    pion_tcpio_test_hold_results(1);
    int64_t d = dial("127.0.0.1", port, 60000, p);
    CHECK(d > 0, "dial %lld", (long long)d);
    await_held();
    CHECK(pion_tcpio_dial_take(d) == PION_TCP_E_WOULD_BLOCK, "not handed over yet");
    CHECK(pion_tcpio_dial_close(d) == 0, "close");
    pion_tcpio_test_hold_results(0);
    await_jobs_gone();
    CHECK(can_accept(l, 1000), "the connection had been made");
    fd_t fd = accept(l, NULL, NULL);
    CHECK(fd != BAD_FD, "accept");
    char b[1];
    CHECK(can_accept(fd, 5000) && recv(fd, b, 1, 0) <= 0, "the other end sees it closed");
    pion_tcpio_event_t ev[2];
    CHECK(pion_tcpio_poller_wait(p, ev, 2, 0) == 0, "a closed dial wakes nobody");
    CHECK(pion_tcpio_poller_close(p) == 0, "close");
    close_sock(fd);
    close_sock(l);
    CHECK(open_fds() == before, "%d descriptors, %d before", open_fds(), before);
}

// Whether the next connection to `l` was closed by the side that dialed.
static int dropped(fd_t l) {
    char b[1];
    fd_t fd = accept_one(l);
    int gone = can_accept(fd, 5000) && recv(fd, b, 1, 0) <= 0;
    close_sock(fd);
    return gone;
}

// The limit decides, not whether somebody asked in time: a result that comes after it is dropped, even
// when nobody looked before; one that came before it can be taken long after.
static void test_late_results(void) {
    int before = open_fds();
    uint8_t out[PION_TCP_MAX_ADDRS * PION_TCP_ADDR_SIZE];
    pion_tcpio_event_t ev[2];
    int32_t port = 0;
    fd_t l = server(4, 8, &port);

    // The resolver answers too late, and its thread is gone before the first look.
    answer_ports(port, port);
    block_resolvers();
    int64_t d = dial("slow.example", 1, 30, 0);
    int64_t k = lookup("slow.example", 30, 0);
    CHECK(d > 0 && k > 0, "start");
    await_blocked(2);
    sleep_ms(40);
    unblock_resolvers();
    await_threads_gone();
    for (int i = 0; i < 2; i++) {
        CHECK(pion_tcpio_lookup_take(k, out) == PION_TCP_E_TIMED_OUT, "late addresses are dropped");
        CHECK(pion_tcpio_dial_take(d) == PION_TCP_E_TIMED_OUT, "a late dial timed out");
    }
    CHECK(!can_accept(l, 0), "nothing was dialed after the limit");
    CHECK(pion_tcpio_dial_close(d) == 0 && pion_tcpio_lookup_close(k) == 0, "close");
    pion_tcpio_test_set_resolver(NULL);

    // In time, but taken after the limit.
    d = dial("127.0.0.1", port, 1000, 0);
    k = lookup("127.0.0.1", 1000, 0);
    await_threads_gone();
    fd_t peer = accept_one(l);
    // Connected in time, but handed over after the limit.
    int64_t p = pion_tcpio_poller_open();
    pion_tcpio_test_hold_results(1);
    int64_t late = dial("127.0.0.1", port, 1000, p);
    int64_t t0 = now_ns();
    CHECK(d > 0 && k > 0 && p > 0 && late > 0, "start");
    await_held();
    CHECK(can_accept(l, 1000), "it is connected");
    while (ms_since(t0) <= 1000) {
        sleep_ms(5);
    }
    pion_tcpio_test_hold_results(0);
    CHECK(pion_tcpio_poller_wait(p, ev, 2, 10000) == 1 && ev[0].events == PION_TCP_EVENT_WAKE, "woken all the same");
    await_threads_gone();
    CHECK(dropped(l), "the late connection is closed although its dial is open");
    CHECK(pion_tcpio_dial_take(late) == PION_TCP_E_TIMED_OUT && pion_tcpio_dial_take(late) == PION_TCP_E_TIMED_OUT, "late");
    int64_t s = pion_tcpio_dial_take(d);
    CHECK(s > 0 && pion_tcpio_lookup_take(k, out) == 1, "what came in time stays: %lld", (long long)s);
    CHECK(send(peer, "z", 1, 0) == 1 && read_wait(s, out, 1) == 1, "and works");

    CHECK(pion_tcpio_close(s) == 0 && pion_tcpio_poller_close(p) == 0, "close");
    CHECK(pion_tcpio_dial_close(d) == 0 && pion_tcpio_dial_close(late) == 0 && pion_tcpio_lookup_close(k) == 0, "close");
    close_sock(peer);
    close_sock(l);
    await_jobs_gone();
    CHECK(open_fds() == before, "%d descriptors, %d before", open_fds(), before);
}

#define AGAIN (PION_TCP_E_OS_BASE - SYS_AGAIN) // "would block" as the OS error that ended something

// An attempt that ends with the OS error of a call that would block ends the dial like any other error:
// it does not say for ever that the dial still runs.
static void test_dial_fatal_would_block(void) {
    int before = open_fds();
    int32_t port = 0;
    fd_t l = server(4, 8, &port);
    for (int site = FAIL_CONNECT; site <= FAIL_WAIT; site++) {
        pion_tcpio_test_set_fault(site, SYS_AGAIN, 0);
        int64_t d = dial("127.0.0.1", port, 60000, 0);
        CHECK(d > 0, "dial %lld", (long long)d);
        await_threads_gone();
        pion_tcpio_test_set_fault(FAIL_NOTHING, 0, 0);
        for (int i = 0; i < 2; i++) {
            int64_t rc = pion_tcpio_dial_take(d);
            CHECK(rc == AGAIN, "site %d: %lld", site, (long long)rc);
        }
        CHECK(pion_tcpio_dial_close(d) == 0, "close");
    }
    close_sock(l);
    await_jobs_gone();
    CHECK(open_fds() == before, "%d descriptors, %d before", open_fds(), before);
}

// Runs first: a poller's lock is made once, and so is the start of the socket library on Windows.
static void test_init_failures(void) {
    int before = open_fds();
    for (int site = FAIL_NET; site <= FAIL_LOCK; site++) {
        pion_tcpio_test_set_fault(site, SYS_AGAIN, 0);
        for (int i = 0; i < 2; i++) { // (a failure is not taken for a success the next time)
            CHECK(pion_tcpio_poller_open() == AGAIN, "poller, site %d", site);
            CHECK(dial("127.0.0.1", 1, 10000, 0) == AGAIN, "dial, site %d", site);
            CHECK(lookup("127.0.0.1", 10000, 0) == AGAIN, "lookup, site %d", site);
        }
        CHECK(pion_tcpio_test_jobs() == 0 && pion_tcpio_test_threads() == 0, "a job or its thread's place is left");
        CHECK(open_fds() == before, "%d descriptors, %d before", open_fds(), before);
        pion_tcpio_test_set_fault(FAIL_NOTHING, 0, 0);
    }
    // Nothing is taken, and the same calls work now.
    int64_t slot = pion_tcpio_test_take_slot();
    CHECK((slot & 0xFFFF) == 1 && pion_tcpio_test_free_slot(slot) == 0, "the first slot is free");
    int64_t p = pion_tcpio_poller_open();
    int64_t s = open_stream();
    pion_tcpio_event_t ev[2];
    CHECK(p > 0 && pion_tcpio_poller_add(p, s, 1, PION_TCP_EVENT_WRITE) == 0, "add");
    CHECK(pion_tcpio_poller_wait(p, ev, 2, 5000) == 1, "wait");
    CHECK(pion_tcpio_poller_close(p) == 0 && close_stream(s) == 0, "close");
    await_jobs_gone();
}

// The clock cannot be read: whatever needs it ends with the error, and holds nothing up.
static void test_clock_failures(void) {
    int before = open_fds();
    uint8_t out[PION_TCP_MAX_ADDRS * PION_TCP_ADDR_SIZE];
    pion_tcpio_event_t ev[2];
    int32_t port = 0;
    fd_t l = server(4, 8, &port);
    int64_t p = pion_tcpio_poller_open();
    CHECK(p > 0, "poller_open %lld", (long long)p);

    pion_tcpio_test_set_fault(FAIL_CLOCK, SYS_AGAIN, 0);
    CHECK(pion_tcpio_monotonic_ns() == AGAIN, "the clock itself");
    CHECK(dial("127.0.0.1", port, 10000, 0) == AGAIN && lookup("127.0.0.1", 10000, 0) == AGAIN, "start");
    CHECK(pion_tcpio_test_jobs() == 0 && pion_tcpio_test_threads() == 0, "nothing started");
    CHECK(pion_tcpio_poller_wait(p, ev, 2, 60000) == AGAIN && pion_tcpio_poller_wait_us(p, ev, 2, 1) == AGAIN, "wait");
    CHECK(pion_tcpio_poller_wait(p, ev, 2, 0) == 0, "a look needs no clock");
    CHECK(pion_tcpio_poller_wake(p) == 0 && pion_tcpio_poller_wait(p, ev, 2, -1) == 1, "nor does an unlimited wait");
    pion_tcpio_test_set_fault(FAIL_CLOCK, SYS_AGAIN, 1);
    CHECK(pion_tcpio_poller_wait(p, ev, 2, 5) == AGAIN, "it fails during the wait");
    pion_tcpio_test_set_fault(FAIL_NOTHING, 0, 0);
    CHECK(pion_tcpio_poller_wait(p, ev, 2, 1) == 0, "the poller is free for the next wait");

    // While jobs run: seen by a take first, or only by their thread.
    answer_ports(port, port);
    block_resolvers();
    int64_t d[2];
    int64_t k[2];
    for (int i = 0; i < 2; i++) {
        d[i] = dial("slow.example", 1, 60000, 0);
        k[i] = lookup("slow.example", 60000, 0);
        CHECK(d[i] > 0 && k[i] > 0, "start");
    }
    await_blocked(4);
    pion_tcpio_test_set_fault(FAIL_CLOCK, SYS_AGAIN, 0);
    CHECK(pion_tcpio_dial_take(d[0]) == AGAIN && pion_tcpio_lookup_take(k[0], out) == AGAIN, "take");
    unblock_resolvers();
    await_threads_gone();
    pion_tcpio_test_set_fault(FAIL_NOTHING, 0, 0);
    for (int i = 0; i < 2; i++) {
        CHECK(pion_tcpio_dial_take(d[i]) == AGAIN && pion_tcpio_lookup_take(k[i], out) == AGAIN, "it stays, %d", i);
        CHECK(pion_tcpio_dial_close(d[i]) == 0 && pion_tcpio_lookup_close(k[i]) == 0, "close");
    }
    CHECK(!can_accept(l, 0), "no attempt without a clock");
    pion_tcpio_test_set_resolver(NULL);

    // Between the connection and its delivery.
    pion_tcpio_test_hold_results(1);
    int64_t c = dial("127.0.0.1", port, 60000, 0);
    CHECK(c > 0, "dial %lld", (long long)c);
    await_held();
    pion_tcpio_test_set_fault(FAIL_CLOCK, SYS_AGAIN, 0);
    pion_tcpio_test_hold_results(0);
    await_threads_gone();
    pion_tcpio_test_set_fault(FAIL_NOTHING, 0, 0);
    CHECK(dropped(l), "the connection is closed");
    CHECK(pion_tcpio_dial_take(c) == AGAIN && pion_tcpio_dial_close(c) == 0, "take");

    CHECK(pion_tcpio_poller_close(p) == 0, "close");
    close_sock(l);
    await_jobs_gone();
    CHECK(open_fds() == before, "%d descriptors, %d before", open_fds(), before);
}

// A poller and a stream, lookup or dial in the same place of their tables, with the same generation:
// neither handle is good for the other's calls, and neither thing is touched by them.
static void test_tables_apart(void) {
    pion_tcpio_event_t ev[2];
    uint8_t b[PION_TCP_MAX_ADDRS * PION_TCP_ADDR_SIZE];
    for (int kind = 0; kind < 3; kind++) {
        int64_t p = pion_tcpio_poller_open();
        int64_t h = pion_tcpio_test_take_slot();
        while (h >> 16 != (p >> 16) - 1) {
            if (h >> 16 >= p >> 16) {
                CHECK(pion_tcpio_poller_close(p) == 0, "close");
                p = pion_tcpio_poller_open();
            } else {
                CHECK(pion_tcpio_test_free_slot(h) == 0, "free");
                h = pion_tcpio_test_take_slot();
            }
            CHECK(p > 0 && h > 0, "open");
        }
        CHECK(pion_tcpio_test_free_slot(h) == 0, "free");
        h = kind == 0 ? pion_tcpio_test_take_slot() : kind == 1 ? lookup("127.0.0.1", 10000, 0) : dial("127.0.0.1", 1, 10000, 0);
        CHECK(h > 0 && h >> 16 == p >> 16 && (h & 0xFFFF) == 1, "the same generation in slot 0");

        CHECK(pion_tcpio_poller_close(h) == PION_TCP_E_BAD_HANDLE, "close");
        CHECK(pion_tcpio_poller_wait(h, ev, 2, 0) == PION_TCP_E_BAD_HANDLE, "wait");
        CHECK(pion_tcpio_poller_wake(h) == PION_TCP_E_BAD_HANDLE, "wake");
        CHECK(pion_tcpio_poller_add(h, h, 1, 0) == PION_TCP_E_BAD_HANDLE, "add");
        CHECK(pion_tcpio_poller_modify(h, h, 0) == PION_TCP_E_BAD_HANDLE, "modify");
        CHECK(pion_tcpio_poller_remove(h, h) == PION_TCP_E_BAD_HANDLE, "remove");
        CHECK(lookup("127.0.0.1", 1000, h) == PION_TCP_E_BAD_HANDLE, "waker");

        CHECK(pion_tcpio_read(p, b, 8, 0, 8) == PION_TCP_E_BAD_HANDLE, "read");
        CHECK(pion_tcpio_write(p, b, 8, 0, 8) == PION_TCP_E_BAD_HANDLE, "write");
        CHECK(pion_tcpio_addrs(p, b) == PION_TCP_E_BAD_HANDLE, "addrs");
        CHECK(pion_tcpio_local_addr_gone(p) == PION_TCP_E_BAD_HANDLE, "local_addr_gone");
        CHECK(pion_tcpio_close(p) == PION_TCP_E_BAD_HANDLE, "close");
        CHECK(pion_tcpio_dial_take(p) == PION_TCP_E_BAD_HANDLE, "dial_take");
        CHECK(pion_tcpio_lookup_take(p, b) == PION_TCP_E_BAD_HANDLE, "lookup_take");
        CHECK(pion_tcpio_dial_close(p) == PION_TCP_E_BAD_HANDLE, "dial_close");
        CHECK(pion_tcpio_lookup_close(p) == PION_TCP_E_BAD_HANDLE, "lookup_close");
        CHECK(pion_tcpio_poller_add(p, p, 1, 0) == PION_TCP_E_BAD_HANDLE, "a poller is not a stream");

        CHECK(pion_tcpio_poller_wait(p, ev, 2, 0) == 0, "no call reached the poller");
        CHECK(pion_tcpio_poller_wake(p) == 0 && pion_tcpio_poller_wait(p, ev, 2, 0) == 1, "it still works");
        CHECK((kind == 0 ? pion_tcpio_test_free_slot(h) : kind == 1 ? pion_tcpio_lookup_close(h) : pion_tcpio_dial_close(h)) == 0,
              "still open");
        CHECK(pion_tcpio_poller_close(p) == 0, "still open");
    }
    await_jobs_gone();
}

static int32_t wait_lookup(int64_t k, uint8_t *out) {
    CHECK(k > 0, "lookup %lld", (long long)k);
    int32_t n = 0;
    int64_t limit = now_ns() + 20 * SECOND;
    while ((n = pion_tcpio_lookup_take(k, out)) == PION_TCP_E_WOULD_BLOCK) {
        CHECK(now_ns() < limit, "the lookup never ended");
        sleep_ms(1);
    }
    return n;
}

static int32_t no_answer(const char *host, int32_t port, addr_t *out, int32_t max) {
    (void)host;
    (void)port;
    (void)out;
    (void)max;
    return PION_TCP_E_NAME_NOT_FOUND;
}

static void test_lookup(void) {
    uint8_t out[PION_TCP_MAX_ADDRS * PION_TCP_ADDR_SIZE];
    int64_t k = lookup("127.0.0.1", 10000, 0);
    CHECK(wait_lookup(k, out) == 1 && rec_i32(out) == 4 && rec_i32(out + 4) == 0 && rec_i64(out + 16) == LOCALHOST, "IPv4 literal");
    CHECK(pion_tcpio_lookup_take(k, out) == 1, "again");
    CHECK(pion_tcpio_lookup_close(k) == 0, "close");
    k = lookup("2001:db8::a:1", 10000, 0);
    CHECK(wait_lookup(k, out) == 1 && rec_i32(out) == 6 && rec_i64(out + 8) == 0x20010DB800000000LL &&
              rec_i64(out + 16) == 0xA0001LL, "IPv6 literal");
    CHECK(pion_tcpio_lookup_close(k) == 0, "close");
    k = lookup("localhost", 10000, 0);
    int32_t n = wait_lookup(k, out);
    int loopback = 0;
    for (int32_t i = 0; i < n; i++) {
        const uint8_t *r = out + i * PION_TCP_ADDR_SIZE;
        loopback += rec_i32(r) == 4 ? rec_i64(r + 16) >> 24 == 127 : rec_i64(r + 8) == 0 && rec_i64(r + 16) == 1;
        for (int32_t j = 0; j < i; j++) {
            CHECK(memcmp(r, out + j * PION_TCP_ADDR_SIZE, PION_TCP_ADDR_SIZE) != 0, "an address twice");
        }
    }
    CHECK(n > 0 && loopback == n, "localhost: %d of %d", loopback, n);
    CHECK(pion_tcpio_lookup_close(k) == 0, "close");

    pion_tcpio_test_set_resolver(no_answer);
    k = lookup("gone.example", 10000, 0);
    CHECK(wait_lookup(k, out) == PION_TCP_E_NAME_NOT_FOUND, "not found");
    CHECK(pion_tcpio_lookup_close(k) == 0, "close");
    CHECK(finish_dial(dial("gone.example", 1, 10000, 0)) == PION_TCP_E_NAME_NOT_FOUND, "a dial says so too");
    pion_tcpio_test_set_resolver(NULL);
    CHECK(pion_tcpio_test_resolver_status(EAI_NONAME) == PION_TCP_E_NAME_NOT_FOUND, "EAI_NONAME");
    CHECK(pion_tcpio_test_resolver_status(EAI_MEMORY) == PION_TCP_E_NOMEM, "EAI_MEMORY");
    CHECK(pion_tcpio_test_resolver_status(EAI_AGAIN) == PION_TCP_E_RESOLVE_FAILED, "EAI_AGAIN");
    CHECK(pion_tcpio_test_resolver_status(EAI_FAIL) == PION_TCP_E_RESOLVE_FAILED, "EAI_FAIL");
    await_jobs_gone();
}

static void test_interleave(void) {
    // family * 10 + place, before and after
    static const int cases[][2][7] = {
        {{60, 61, 62, 40, 41, 0}, {60, 40, 61, 41, 62, 0}},
        {{40, 60, 61, 62, 41, 42}, {40, 60, 41, 61, 42, 62}},
        {{40, 41, 60, 0}, {40, 60, 41, 0}},
        {{60, 40, 41, 42, 0}, {60, 40, 41, 42, 0}},
        {{40, 41, 0}, {40, 41, 0}},
        {{60, 0}, {60, 0}},
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        addr_t a[7];
        int32_t n = 0;
        memset(a, 0, sizeof(a));
        for (; cases[c][0][n] != 0; n++) {
            a[n].family = cases[c][0][n] / 10;
            a[n].port = cases[c][0][n] % 10;
        }
        pion_tcpio_test_interleave(a, n);
        for (int32_t i = 0; i < n; i++) {
            CHECK(a[i].family * 10 + a[i].port == cases[c][1][i], "case %d place %d: %d", (int)c, i, a[i].family * 10 + a[i].port);
        }
    }
}

// With every slot taken a connected dial keeps its stream until there is room for it.
static void test_table_full(void) {
    int32_t port = 0;
    fd_t l = server(4, 8, &port);
    int64_t d = dial("127.0.0.1", port, 60000, 0);
    fd_t peer = accept_one(l);
    static int64_t h[4096];
    int n = 0;
    answer_ports(1, 1);
    for (int64_t rc; (rc = pion_tcpio_test_take_slot()) != PION_TCP_E_TABLE_FULL;) {
        CHECK(rc > 0 && n < 4096, "slot %d: %lld", n, (long long)rc);
        h[n++] = rc;
    }
    CHECK(lookup("x.example", 60000, 0) == PION_TCP_E_TABLE_FULL, "a lookup finds no slot");
    CHECK(n == 4095, "%d handles beside the dial", n);
    int64_t s = 0;
    while ((s = pion_tcpio_dial_take(d)) == PION_TCP_E_WOULD_BLOCK) {
        sleep_ms(1);
    }
    CHECK(s == PION_TCP_E_TABLE_FULL && pion_tcpio_dial_take(d) == PION_TCP_E_TABLE_FULL, "no room: %lld", (long long)s);
    CHECK(pion_tcpio_test_free_slot(h[7]) == 0, "make room");
    s = pion_tcpio_dial_take(d);
    CHECK(s > 0 && send(peer, "z", 1, 0) == 1, "taken: %lld", (long long)s);
    uint8_t b[1];
    CHECK(read_wait(s, b, 1) == 1 && b[0] == 'z', "the stream works");
    for (int i = 0; i < n; i++) {
        CHECK(i == 7 || pion_tcpio_test_free_slot(h[i]) == 0, "close %d", i);
    }
    CHECK(pion_tcpio_close(s) == 0 && pion_tcpio_dial_close(d) == 0, "close");
    close_sock(peer);
    close_sock(l);
    pion_tcpio_test_set_resolver(NULL);
    await_jobs_gone();
}

// ---------------------------------------------------------------------------------------------
// Races
// ---------------------------------------------------------------------------------------------

enum { RACE_ROUNDS = 16 };

typedef struct race {
    int64_t s;
    int64_t p;
    int started;    // atomic
    int refused;    // atomic: calls that met the closed stream
} race_t;

static void race_start(race_t *r) { __atomic_fetch_add(&r->started, 1, __ATOMIC_SEQ_CST); }

static void race_refused(race_t *r, int64_t rc) {
    CHECK(rc == PION_TCP_E_BAD_HANDLE, "expected a refusal, got %lld", (long long)rc);
    __atomic_fetch_add(&r->refused, 1, __ATOMIC_SEQ_CST);
}

static void *race_reader(void *arg) {
    race_t *r = arg;
    uint8_t buf[512];
    race_start(r);
    for (;;) {
        int64_t n = pion_tcpio_read(r->s, buf, sizeof(buf), 0, sizeof(buf));
        if (n < 0 && n != PION_TCP_E_WOULD_BLOCK) {
            race_refused(r, n);
            return NULL;
        }
        CHECK(n != 0, "the peer never ends the stream");
    }
}

static void *race_writer(void *arg) {
    race_t *r = arg;
    uint8_t buf[512] = {0};
    race_start(r);
    for (;;) {
        int64_t n = pion_tcpio_write(r->s, buf, sizeof(buf), 0, sizeof(buf));
        if (n < 0 && n != PION_TCP_E_WOULD_BLOCK) {
            race_refused(r, n);
            return NULL;
        }
    }
}

static void *race_waiter(void *arg) {
    race_t *r = arg;
    pion_tcpio_event_t ev[2];
    race_start(r);
    for (;;) {
        int32_t n = pion_tcpio_poller_wait(r->p, ev, 2, -1);
        CHECK(n == 1 && ev[0].token == 3, "n=%d", n);
        if (ev[0].events == PION_TCP_EVENT_CLOSED) {
            race_refused(r, pion_tcpio_local_addr_gone(r->s));
            return NULL;
        }
    }
}

// close x read x write x poll: every other call ends with BAD_HANDLE, the wait with CLOSED, and exactly
// one of two closes wins.
static void *race_closer(void *arg) {
    race_t *r = arg;
    return pion_tcpio_close(r->s) == 0 ? arg : NULL;
}

static void test_race_close(void) {
    int before = open_fds();
    for (int round = 0; round < RACE_ROUNDS; round++) {
        race_t r;
        memset(&r, 0, sizeof(r));
        r.s = open_stream();
        r.p = pion_tcpio_poller_open();
        fd_t peer = peer_of(r.s);
        CHECK(pion_tcpio_poller_add(r.p, r.s, 3, round % 4) == 0, "add");
        CHECK(send(peer, "some bytes", 10, 0) == 10, "peer send");
        void *(*const fns[5])(void *) = {race_reader, race_writer, race_waiter, race_reader, race_writer};
        pthread_t t[7];
        for (int i = 0; i < 5; i++) {
            CHECK(pthread_create(&t[i], NULL, fns[i], &r) == 0, "thread");
        }
        while (__atomic_load_n(&r.started, __ATOMIC_SEQ_CST) < 5) {
            sched_yield();
        }
        if (round % 2 == 0) {
            sleep_ms(1);
        }
        void *won[2];
        for (int i = 0; i < 2; i++) {
            CHECK(pthread_create(&t[5 + i], NULL, race_closer, &r) == 0, "thread");
        }
        for (int i = 0; i < 2; i++) {
            pthread_join(t[5 + i], &won[i]);
        }
        CHECK((won[0] == NULL) != (won[1] == NULL), "one close wins");
        for (int i = 0; i < 5; i++) {
            pthread_join(t[i], NULL);
        }
        CHECK(r.refused == 5, "%d of 5 calls saw the close", r.refused);
        CHECK(pion_tcpio_poller_close(r.p) == 0, "close poller");
        close_sock(peer);
    }
    await_jobs_gone();
    CHECK(open_fds() == before, "%d descriptors, %d before", open_fds(), before);
}

typedef struct dial_race {
    int64_t p;
    int32_t port;
    int connected;  // atomic
    int stop;       // atomic
    fd_t listener;
} dial_race_t;

static void *race_acceptor(void *arg) {
    dial_race_t *r = arg;
    while (!__atomic_load_n(&r->stop, __ATOMIC_SEQ_CST)) {
        if (can_accept(r->listener, 5)) {
            fd_t fd = accept(r->listener, NULL, NULL);
            if (fd != BAD_FD) {
                struct linger l = {1, 0};
                (void)setsockopt(fd, SOL_SOCKET, SO_LINGER, (const char *)&l, sizeof(l));
                close_sock(fd);
            }
        }
    }
    return NULL;
}

static void *race_dialler(void *arg) {
    dial_race_t *r = arg;
    for (int i = 0; i < 100; i++) {
        int64_t d = dial("127.0.0.1", r->port, 60000, r->p);
        if (d == PION_TCP_E_TOO_MANY) {
            sleep_ms(1);
            continue;
        }
        CHECK(d > 0, "dial %lld", (long long)d);
        for (int k = 0; i % 16 == 15 || k < i % 16; k++) { // closes it at every stage of the thread, or once it is done
            struct timespec ts = {0, 10000};
            nanosleep(&ts, NULL);
            int64_t s = pion_tcpio_dial_take(d);
            if (s > 0) {
                __atomic_fetch_add(&r->connected, 1, __ATOMIC_SEQ_CST);
                CHECK(pion_tcpio_close(s) == 0, "close stream");
                break;
            }
            CHECK(s == PION_TCP_E_WOULD_BLOCK || s < PION_TCP_E_OS_BASE, "take %lld", (long long)s);
            if (s != PION_TCP_E_WOULD_BLOCK) {
                break;
            }
        }
        CHECK(pion_tcpio_dial_close(d) == 0, "close dial");
    }
    return NULL;
}

// Dials closed while their threads run, with a poller that closes under them: nothing leaks.
static void test_race_dial_close(void) {
    int before = open_fds();
    dial_race_t r;
    memset(&r, 0, sizeof(r));
    r.listener = server(4, 128, &r.port);
    r.p = pion_tcpio_poller_open();
    pthread_t t[5];
    CHECK(pthread_create(&t[0], NULL, race_acceptor, &r) == 0, "thread");
    for (int i = 1; i < 5; i++) {
        CHECK(pthread_create(&t[i], NULL, race_dialler, &r) == 0, "thread");
    }
    for (int i = 1; i < 5; i++) {
        pthread_join(t[i], NULL);
    }
    CHECK(r.connected > 0, "some dials connect");
    int64_t last = dial("127.0.0.1", r.port, 60000, r.p);
    CHECK(pion_tcpio_poller_close(r.p) == 0, "close the poller under a dial");
    int64_t s = finish_dial(last);
    CHECK(s > 0 || s < PION_TCP_E_OS_BASE, "the dial does not need its waker: %lld", (long long)s);
    CHECK(s < 0 || pion_tcpio_close(s) == 0, "close");
    await_jobs_gone();
    __atomic_store_n(&r.stop, 1, __ATOMIC_SEQ_CST);
    pthread_join(t[0], NULL);
    close_sock(r.listener);
    CHECK(open_fds() == before, "%d descriptors, %d before", open_fds(), before);
}

// ---------------------------------------------------------------------------------------------
// Pollers
// ---------------------------------------------------------------------------------------------

#define POLL_ALL (PION_TCP_POLLER_MAX_STREAMS + 1)

static int64_t open_poller(void) {
    int64_t p = pion_tcpio_poller_open();
    CHECK(p > 0, "poller_open %lld", (long long)p);
    return p;
}

// OS polls started so far by every wait.
static int32_t os_polls(void) {
    return pion_tcpio_test_poller_os_polls();
}

static int32_t events_of(const pion_tcpio_event_t *ev, int32_t n, int32_t token) {
    int32_t mask = 0;
    for (int32_t i = 0; i < n; i++) {
        if (ev[i].token == token) {
            CHECK(mask == 0, "token %d reported twice", token);
            mask = ev[i].events;
        }
    }
    return mask;
}

static void drain(int64_t s) {
    uint8_t buf[256];
    while (pion_tcpio_read(s, buf, 256, 0, 256) > 0) {
    }
}

// Data a peer sent may take a moment to arrive.
static void await_readable(int64_t s) {
    int64_t p = open_poller();
    pion_tcpio_event_t ev[1];
    CHECK(pion_tcpio_poller_add(p, s, 0, PION_TCP_EVENT_READ) == 0, "add");
    CHECK(pion_tcpio_poller_wait(p, ev, 1, 5000) == 1, "delivered");
    pion_tcpio_poller_close(p);
}

static void test_poller_events(void) {
    int64_t p = open_poller();
    pion_tcpio_event_t ev[POLL_ALL];
    int64_t s[3];
    for (int i = 0; i < 3; i++) {
        s[i] = open_stream();
        CHECK(pion_tcpio_poller_add(p, s[i], i + 10, PION_TCP_EVENT_READ) == 0, "add %d", i);
    }
    CHECK(pion_tcpio_poller_wait(p, ev, POLL_ALL, 0) == 0, "nothing ready");
    CHECK(peer_send(s[1], "a", 1), "send");
    int32_t n = pion_tcpio_poller_wait(p, ev, POLL_ALL, 5000);
    CHECK(n == 1 && ev[0].token == 11 && ev[0].events == PION_TCP_EVENT_READ, "one readable: %d", n);
    n = pion_tcpio_poller_wait(p, ev, POLL_ALL, 5000);
    CHECK(n == 1 && ev[0].token == 11, "level-triggered: %d", n);

    // READ -> 0 -> READ | WRITE -> WRITE on the readable stream.
    CHECK(pion_tcpio_poller_modify(p, s[1], 0) == 0, "silence");
    int32_t before = os_polls();
    CHECK(pion_tcpio_poller_wait(p, ev, POLL_ALL, 20) == 0, "silenced stream is not reported");
    CHECK(os_polls() - before <= 4, "nor does it end the OS poll, %d times", os_polls() - before); // the word of `modify` may come late
    CHECK(pion_tcpio_poller_modify(p, s[1], 3) == 0, "read and write");
    n = pion_tcpio_poller_wait(p, ev, POLL_ALL, 5000);
    CHECK(n == 1 && ev[0].token == 11 && ev[0].events == 3, "both: n=%d events=%d", n, ev[0].events);
    CHECK(pion_tcpio_poller_modify(p, s[1], PION_TCP_EVENT_WRITE) == 0, "write only");
    n = pion_tcpio_poller_wait(p, ev, POLL_ALL, 5000);
    CHECK(n == 1 && ev[0].events == PION_TCP_EVENT_WRITE, "only what is asked for: %d", ev[0].events);

    // Several streams and a wake in one call; what does not fit is kept.
    drain(s[1]);
    CHECK(pion_tcpio_poller_modify(p, s[1], PION_TCP_EVENT_READ) == 0, "read only");
    CHECK(pion_tcpio_poller_modify(p, s[2], PION_TCP_EVENT_WRITE) == 0, "write only");
    CHECK(peer_send(s[0], "b", 1), "send");
    CHECK(can_accept(peer_of(s[0]), 0) == 0, "the peer got nothing");
    await_readable(s[0]);
    CHECK(pion_tcpio_poller_wake(p) == 0, "wake");
    n = pion_tcpio_poller_wait(p, ev, POLL_ALL, 5000);
    CHECK(n == 3 && events_of(ev, n, 10) == PION_TCP_EVENT_READ && events_of(ev, n, 12) == PION_TCP_EVENT_WRITE &&
              events_of(ev, n, -1) == PION_TCP_EVENT_WAKE,
          "three events, got %d", n);
    CHECK(pion_tcpio_poller_wake(p) == 0 && close_stream(s[2]) == 0, "wake and close");
    CHECK(pion_tcpio_poller_modify(p, s[0], 0) == 0, "silence");
    CHECK(pion_tcpio_poller_wait(p, ev, 1, 5000) == 1 && ev[0].events == PION_TCP_EVENT_WAKE, "wake first");
    CHECK(pion_tcpio_poller_wait(p, ev, 1, 5000) == 1 && ev[0].token == 12 && ev[0].events == PION_TCP_EVENT_CLOSED,
          "the close was kept");
    CHECK(pion_tcpio_poller_wait(p, ev, 1, 0) == 0, "each reported once");

    // Removing is idempotent, also after CLOSED unregistered the stream.
    CHECK(pion_tcpio_poller_remove(p, s[2]) == 0, "remove after CLOSED");
    CHECK(pion_tcpio_poller_remove(p, s[0]) == 0 && pion_tcpio_poller_remove(p, s[0]) == 0, "remove twice");
    CHECK(pion_tcpio_poller_modify(p, s[0], 1) == PION_TCP_E_INVALID_INPUT, "modify unregistered");
    CHECK(pion_tcpio_poller_wait(p, ev, POLL_ALL, 0) == 0, "removed stream is not reported");
    CHECK(pion_tcpio_poller_close(p) == 0, "close poller");
    CHECK(pion_tcpio_local_addr_gone(s[0]) == 0, "closing a poller leaves its streams open");
    close_stream(s[0]);
    close_stream(s[1]);
}

static void test_poller_invalid(void) {
    int64_t p = open_poller();
    int64_t s = open_stream();
    pion_tcpio_event_t ev[4];
    CHECK(pion_tcpio_poller_add(p, s, -1, 1) == PION_TCP_E_INVALID_INPUT, "negative token");
    CHECK(pion_tcpio_poller_add(p, s, 1, 4) == PION_TCP_E_INVALID_INPUT, "unknown event");
    CHECK(pion_tcpio_poller_add(p, s, 1, -1) == PION_TCP_E_INVALID_INPUT, "negative events");
    CHECK(pion_tcpio_poller_add(p, s, 1, 1) == 0, "add");
    CHECK(pion_tcpio_poller_add(p, s, 2, 1) == PION_TCP_E_INVALID_INPUT, "registered twice");
    CHECK(pion_tcpio_poller_modify(p, s, 8) == PION_TCP_E_INVALID_INPUT, "modify unknown event");
    CHECK(pion_tcpio_poller_wait(p, NULL, 4, 0) == PION_TCP_E_INVALID_INPUT, "NULL events");
    CHECK(pion_tcpio_poller_wait(p, ev, 0, 0) == PION_TCP_E_INVALID_INPUT, "no room");
    CHECK(pion_tcpio_poller_wait(p, ev, 4, -2) == PION_TCP_E_INVALID_INPUT, "timeout -2");
    int64_t dead = open_stream();
    close_stream(dead);
    CHECK(pion_tcpio_poller_add(p, dead, 1, 1) == PION_TCP_E_BAD_HANDLE, "closed stream");
    CHECK(pion_tcpio_poller_add(p, 0, 1, 1) == PION_TCP_E_BAD_HANDLE, "forged stream");
    CHECK(pion_tcpio_poller_add(s, s, 1, 1) == PION_TCP_E_BAD_HANDLE, "a stream is not a poller");

    CHECK(pion_tcpio_poller_close(p) == 0 && pion_tcpio_poller_close(p) == PION_TCP_E_BAD_HANDLE, "double close");
    int64_t q = open_poller(); // reuses the slot with a new generation
    CHECK(q != p, "new generation");
    // (pollers have the numbers from 4097 on)
    const int64_t bad[6] = {p, 0, -1, (int64_t)1 << 16 | 1, (int64_t)1 << 16 | 4096, (int64_t)1 << 16 | (4097 + PION_TCP_MAX_POLLERS)};
    for (int i = 0; i < 6; i++) {
        CHECK(pion_tcpio_poller_add(bad[i], s, 1, 1) == PION_TCP_E_BAD_HANDLE, "add %d", i);
        CHECK(pion_tcpio_poller_modify(bad[i], s, 1) == PION_TCP_E_BAD_HANDLE, "modify %d", i);
        CHECK(pion_tcpio_poller_remove(bad[i], s) == PION_TCP_E_BAD_HANDLE, "remove %d", i);
        CHECK(pion_tcpio_poller_wake(bad[i]) == PION_TCP_E_BAD_HANDLE, "wake %d", i);
        CHECK(pion_tcpio_poller_wait(bad[i], ev, 4, -1) == PION_TCP_E_BAD_HANDLE, "wait %d", i);
        CHECK(pion_tcpio_poller_close(bad[i]) == PION_TCP_E_BAD_HANDLE, "close %d", i);
    }
    CHECK(pion_tcpio_poller_wait(q, ev, 4, 0) == 0, "stale calls did not reach the new poller");
    pion_tcpio_poller_close(q);
    close_stream(s);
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
    static int64_t ps[PION_TCP_MAX_POLLERS];
    for (int i = 0; i < PION_TCP_MAX_POLLERS; i++) {
        ps[i] = open_poller();
    }
    CHECK(pion_tcpio_poller_open() == PION_TCP_E_TABLE_FULL, "poller table full");
    int64_t streams[PION_TCP_POLLER_MAX_STREAMS + 1];
    for (int i = 0; i <= PION_TCP_POLLER_MAX_STREAMS; i++) {
        streams[i] = open_stream();
        int32_t rc = pion_tcpio_poller_add(ps[0], streams[i], i, PION_TCP_EVENT_WRITE);
        CHECK(rc == (i < PION_TCP_POLLER_MAX_STREAMS ? 0 : PION_TCP_E_TABLE_FULL), "add %d: %d", i, rc);
    }
    pion_tcpio_event_t ev[POLL_ALL];
    CHECK(pion_tcpio_poller_wake(ps[0]) == 0, "wake");
    int32_t n = pion_tcpio_poller_wait(ps[0], ev, POLL_ALL, 5000);
    CHECK(n == POLL_ALL, "every stream and the wake: %d", n);
    CHECK(pion_tcpio_poller_remove(ps[0], streams[0]) == 0, "remove");
    CHECK(pion_tcpio_poller_add(ps[0], streams[PION_TCP_POLLER_MAX_STREAMS], 99, 1) == 0, "room again");
    for (int i = 0; i <= PION_TCP_POLLER_MAX_STREAMS; i++) {
        close_stream(streams[i]);
    }
    n = pion_tcpio_poller_wait(ps[0], ev, POLL_ALL, 5000);
    CHECK(n == PION_TCP_POLLER_MAX_STREAMS, "all closed: %d", n);
    for (int32_t i = 0; i < n; i++) {
        CHECK(ev[i].events == PION_TCP_EVENT_CLOSED, "closed %d", i);
    }
    CHECK(pion_tcpio_poller_wait(ps[0], ev, POLL_ALL, 0) == 0, "unregistered");
    for (int i = 0; i < PION_TCP_MAX_POLLERS; i++) {
        CHECK(pion_tcpio_poller_close(ps[i]) == 0, "close %d", i);
    }
    // More cycles than descriptors: none leaks.
    for (int i = 0; i < 3000; i++) {
        CHECK(pion_tcpio_poller_close(open_poller()) == 0, "cycle %d", i);
    }
}

static void test_poller_wake_before_wait(void) {
    int64_t p = open_poller();
    pion_tcpio_event_t ev[4];
    for (int i = 0; i < 100; i++) {
        CHECK(pion_tcpio_poller_wake(p) == 0 && pion_tcpio_poller_wake(p) == 0, "wake");
        int32_t n = pion_tcpio_poller_wait(p, ev, 4, -1);
        CHECK(n == 1 && ev[0].token == -1 && ev[0].events == PION_TCP_EVENT_WAKE, "round %d: n=%d", i, n);
        CHECK(pion_tcpio_poller_wait(p, ev, 4, 0) == 0, "wakes are merged");
    }
    pion_tcpio_poller_close(p);
}

static void test_poller_idle(void) {
    int64_t p = open_poller();
    int64_t a = open_stream();
    int64_t b = open_stream();
    pion_tcpio_event_t ev[4];
    CHECK(pion_tcpio_poller_add(p, a, 1, PION_TCP_EVENT_READ) == 0, "add");
    CHECK(pion_tcpio_poller_add(p, b, 2, 0) == 0, "add silent");
    int32_t before = os_polls();
    int64_t t0 = pion_tcpio_monotonic_ns();
    int32_t n = pion_tcpio_poller_wait(p, ev, 4, 200);
    int64_t ms = (pion_tcpio_monotonic_ns() - t0) / 1000000LL;
    CHECK(n == 0 && ms >= 199, "idle wait n=%d after %lld ms", n, (long long)ms);
    // One OS poll covers the whole wait (a second only if the first ended a little early); 50 ms
    // slices would take four.
    CHECK(os_polls() - before <= 2, "idle wait polled %d times", os_polls() - before);
    pion_tcpio_poller_close(p);
    close_stream(a);
    close_stream(b);
}

// Waits by the microsecond: bad limits, none too early, none that spins, and what ends one.
static void test_poller_wait_us(void) {
    int64_t p = open_poller();
    int64_t a = open_stream();
    pion_tcpio_event_t ev[4];
    CHECK(pion_tcpio_poller_add(p, a, 1, PION_TCP_EVENT_READ) == 0, "add");
    CHECK(pion_tcpio_poller_wait_us(p, ev, 4, -2) == PION_TCP_E_INVALID_INPUT, "timeout -2");
    CHECK(pion_tcpio_poller_wait_us(p, ev, 4, INT64_MIN) == PION_TCP_E_INVALID_INPUT, "timeout INT64_MIN");
    CHECK(pion_tcpio_poller_wait_us(p, NULL, 4, 5) == PION_TCP_E_INVALID_INPUT, "NULL events");
    int32_t before = os_polls();
    CHECK(pion_tcpio_poller_wait_us(p, ev, 4, 0) == 0, "0 does not wait");
    CHECK(os_polls() - before == 1, "0 polled %d times", os_polls() - before);
    static const int64_t limits[] = {1, 50, 350, 999, 1000, 2750, 19999, 20001, 21300};
    for (size_t i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
        for (int round = 0; round < 4; round++) {
            before = os_polls();
            int64_t t0 = pion_tcpio_monotonic_ns();
            int32_t n = pion_tcpio_poller_wait_us(p, ev, 4, limits[i]);
            int64_t ns = pion_tcpio_monotonic_ns() - t0;
            CHECK(n == 0 && ns >= limits[i] * 1000, "%lld us: n=%d after %lld ns", (long long)limits[i], n, (long long)ns);
            // (a second or third only where the system ended the one before a little early)
            CHECK(os_polls() - before <= 3, "%lld us polled %d times", (long long)limits[i], os_polls() - before);
        }
    }
    static const int64_t longest[] = {-1, 15000, INT64_MAX / 1000, INT64_MAX / 1000 + 1, INT64_MAX};
    for (size_t i = 0; i < sizeof(longest) / sizeof(longest[0]); i++) {
        CHECK(pion_tcpio_poller_wake(p) == 0, "wake");
        int32_t n = pion_tcpio_poller_wait_us(p, ev, 4, longest[i]);
        CHECK(n == 1 && ev[0].events == PION_TCP_EVENT_WAKE, "wake, limit %lld: n=%d", (long long)longest[i], n);
    }
    // Readiness is said alike however long the limit, below 20 ms and beyond.
    CHECK(pion_tcpio_poller_modify(p, a, PION_TCP_EVENT_READ | PION_TCP_EVENT_WRITE) == 0, "modify");
    for (int64_t us = 5000; us <= 50000; us *= 10) {
        int32_t n = pion_tcpio_poller_wait_us(p, ev, 4, us);
        CHECK(n == 1 && ev[0].token == 1 && ev[0].events == PION_TCP_EVENT_WRITE, "room to send: n=%d events=%d", n, ev[0].events);
    }
    CHECK(close_stream(a) == 0, "close");
    int32_t n = pion_tcpio_poller_wait_us(p, ev, 4, 15000);
    CHECK(n == 1 && ev[0].token == 1 && ev[0].events == PION_TCP_EVENT_CLOSED, "closed: n=%d", n);
    pion_tcpio_poller_close(p);
    CHECK(pion_tcpio_poller_wait_us(p, ev, 4, 1000) == PION_TCP_E_BAD_HANDLE, "closed poller");
}

#if defined(__APPLE__)
// To save power macOS ends the sleeps of a thread of little weight late, and those of a program that `launchd` started, by up to
// 0.2 s: not one that waits for a critical timer.
static void *background_thread(void *unused) {
    (void)unused;
    CHECK(pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0) == 0, "background QoS");
    int64_t p = open_poller();
    int64_t s = open_stream();
    pion_tcpio_event_t ev[2];
    CHECK(pion_tcpio_poller_add(p, s, 7, PION_TCP_EVENT_READ) == 0, "add");
    CHECK(peer_send(s, "a", 1), "send");
    int32_t n = pion_tcpio_poller_wait_us(p, ev, 2, 5000000);
    CHECK(n == 1 && ev[0].token == 7 && ev[0].events == PION_TCP_EVENT_READ, "data ends the wait: %d", n);
    drain(s);
    CHECK(pion_tcpio_poller_wake(p) == 0, "wake");
    n = pion_tcpio_poller_wait_us(p, ev, 2, 5000000);
    CHECK(n == 1 && ev[0].events == PION_TCP_EVENT_WAKE, "a wake ends the wait: %d", n);
    // A limit that is not `NOTE_CRITICAL` ends some 13 ms late here. Measured on macOS 15 and 26, alone and beside busy
    // programs: of 30 waits in a row 25 or more were less than 3 ms late with it, 8 at most without. So it goes on until
    // 20 of 30 were, however much else the machine has to do.
    int64_t end = pion_tcpio_monotonic_ns() + 30000000000LL;
    for (int i = 0, timely = 0; i % 30 != 0 || timely < 20; i++) {
        timely = i % 30 == 0 ? 0 : timely;
        int64_t t0 = pion_tcpio_monotonic_ns();
        CHECK(t0 < end, "%d waits, and never 20 of 30 less than 3 ms late", i);
        CHECK(pion_tcpio_poller_wait_us(p, ev, 2, 5000) == 0, "nothing comes");
        int64_t ns = pion_tcpio_monotonic_ns() - t0;
        CHECK(ns >= 5000000LL, "too early: %lld ns", (long long)ns);
        timely += ns < 8000000LL;
    }
    CHECK(pion_tcpio_poller_close(p) == 0, "close poller");
    close_stream(s);
    return NULL;
}

static void test_poller_background(void) {
    pthread_t t;
    CHECK(pthread_create(&t, NULL, background_thread, NULL) == 0 && pthread_join(t, NULL) == 0, "thread");
}
#endif

typedef struct wait_ctx {
    int done;                       // atomic: the thread is about to end
    int64_t poller;
    int32_t timeout_ms;
    int64_t timeout_us;             // not 0: waits by this instead
    int32_t n;
    pion_tcpio_event_t ev[4];
    int64_t done_ns;
} wait_ctx_t;

static void *wait_thread(void *arg) {
    wait_ctx_t *c = (wait_ctx_t *)arg;
    c->n = c->timeout_us != 0 ? pion_tcpio_poller_wait_us(c->poller, c->ev, 4, c->timeout_us)
                              : pion_tcpio_poller_wait(c->poller, c->ev, 4, c->timeout_ms);
    c->done_ns = pion_tcpio_monotonic_ns();
    __atomic_store_n(&c->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

// Starts a thread waiting on `c->poller` and returns once it has pinned its streams and starts the
// OS poll. The count only grows, so a wait that is over by then is not missed.
static void start_wait(pthread_t *t, wait_ctx_t *c) {
    int32_t before = os_polls();
    CHECK(pthread_create(t, NULL, wait_thread, c) == 0, "thread");
    int64_t deadline = pion_tcpio_monotonic_ns() + 20 * 1000000000LL;
    while (os_polls() == before) {
        CHECK(pion_tcpio_monotonic_ns() < deadline, "no wait started in 20 s");
        sleep_ms(1);
    }
}

typedef enum wait_end { END_CLOSE_READ, END_CLOSE_SILENT, END_WAKE, END_POLLER_CLOSE, END_COUNT } wait_end_t;

// An unlimited wait ends promptly, with exactly the right result, however it is ended.
static void test_poller_ends_infinite_wait(void) {
    for (int kind = 0; kind < END_COUNT; kind++) {
        int64_t best_ms = INT64_MAX;
        for (int round = 0; round < 10; round++) {
            int64_t s = open_stream();
            wait_ctx_t c;
            memset(&c, 0, sizeof(c));
            c.poller = open_poller();
            c.timeout_ms = -1;
            CHECK(pion_tcpio_poller_add(c.poller, s, 7, kind == END_CLOSE_SILENT ? 0 : 1) == 0, "add");
            pthread_t t;
            start_wait(&t, &c);
            if (round % 2 == 0) {
                sleep_ms(5); // let it reach the OS poll; the odd rounds race it there
            }
            int64_t t0 = pion_tcpio_monotonic_ns();
            if (kind == END_WAKE) {
                CHECK(pion_tcpio_poller_wake(c.poller) == 0, "wake");
            } else if (kind == END_POLLER_CLOSE) {
                CHECK(pion_tcpio_poller_close(c.poller) == 0, "close poller");
            } else {
                CHECK(close_stream(s) == 0, "close stream");
            }
            int64_t returned = pion_tcpio_monotonic_ns();
            pthread_join(t, NULL);
            int64_t ms = ((c.done_ns > returned ? c.done_ns : returned) - t0) / 1000000LL;
            if (kind == END_POLLER_CLOSE) {
                CHECK(c.n == PION_TCP_E_BAD_HANDLE, "poller closed: %d", c.n);
                CHECK(pion_tcpio_poller_wake(c.poller) == PION_TCP_E_BAD_HANDLE, "stale waker");
            } else {
                int32_t token = kind == END_WAKE ? -1 : 7;
                int32_t events = kind == END_WAKE ? PION_TCP_EVENT_WAKE : PION_TCP_EVENT_CLOSED;
                CHECK(c.n == 1 && c.ev[0].token == token && c.ev[0].events == events,
                      "kind %d: n=%d token=%d events=%d", kind, c.n, c.ev[0].token, c.ev[0].events);
                CHECK(pion_tcpio_poller_close(c.poller) == 0, "close poller");
            }
            if (kind != END_CLOSE_READ && kind != END_CLOSE_SILENT) {
                close_stream(s);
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
        int64_t s = open_stream();
        wait_ctx_t c;
        memset(&c, 0, sizeof(c));
        c.poller = open_poller();
        c.timeout_us = 19000;
        CHECK(pion_tcpio_poller_add(c.poller, s, 7, 1) == 0, "add");
        pthread_t t;
        start_wait(&t, &c);
        CHECK((wake ? pion_tcpio_poller_wake(c.poller) : close_stream(s)) == 0, "end it");
        pthread_join(t, NULL);
        if (c.n == 0) { // (a loaded machine: it ran out first)
            c.n = pion_tcpio_poller_wait_us(c.poller, c.ev, 4, 19000);
        }
        int32_t events = wake ? PION_TCP_EVENT_WAKE : PION_TCP_EVENT_CLOSED;
        CHECK(c.n == 1 && c.ev[0].token == (wake ? -1 : 7) && c.ev[0].events == events, "n=%d events=%d", c.n, c.ev[0].events);
        pion_tcpio_poller_close(c.poller);
        if (wake) {
            close_stream(s);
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
        CHECK(pion_tcpio_poller_wake(c.poller) == 0, "wake");
        pthread_join(t, NULL);
        CHECK(c.n == 1 && c.ev[0].token == -1 && c.ev[0].events == PION_TCP_EVENT_WAKE, "limit %lld: n=%d events=%d",
              (long long)limits[i], c.n, c.ev[0].events);
        pion_tcpio_poller_close(c.poller);
    }
}

// Registry edits reach a wait in progress and never show up as a WAKE event.
static void test_poller_edits_during_wait(void) {
    int64_t a = open_stream();
    int64_t b = open_stream();
    pthread_t t;
    wait_ctx_t c;
    memset(&c, 0, sizeof(c));
    c.poller = open_poller();
    c.timeout_ms = 300;
    start_wait(&t, &c);
    for (int i = 0; i < 20; i++) {
        CHECK(pion_tcpio_poller_add(c.poller, a, 1, PION_TCP_EVENT_READ) == 0, "add");
        CHECK(pion_tcpio_poller_modify(c.poller, a, 0) == 0, "modify");
        CHECK(pion_tcpio_poller_remove(c.poller, a) == 0, "remove");
        sleep_ms(1);
    }
    pthread_join(t, NULL);
    CHECK(c.n == 0, "edits alone end no wait: n=%d events=%d", c.n, c.ev[0].events);

    c.timeout_ms = -1;
    start_wait(&t, &c);
    CHECK(pion_tcpio_poller_add(c.poller, a, 1, PION_TCP_EVENT_READ) == 0, "add");
    // A stream removed during the wait is let go: closing it neither blocks nor is reported.
    CHECK(pion_tcpio_poller_add(c.poller, b, 2, PION_TCP_EVENT_READ) == 0, "add");
    sleep_ms(5);
    CHECK(pion_tcpio_poller_remove(c.poller, b) == 0 && close_stream(b) == 0, "remove and close");
    sleep_ms(5);
    CHECK(pion_tcpio_poller_modify(c.poller, a, PION_TCP_EVENT_WRITE) == 0, "modify to a ready event");
    pthread_join(t, NULL);
    CHECK(c.n == 1 && c.ev[0].token == 1 && c.ev[0].events == PION_TCP_EVENT_WRITE, "n=%d token=%d events=%d", c.n,
          c.ev[0].token, c.ev[0].events);
    pion_tcpio_poller_close(c.poller);
    close_stream(a);
}

// With room for one event per call, a stream that stays writable and a steady stream of wakes hide
// neither a close nor each other.
static void test_poller_small_buffer_is_fair(void) {
    int64_t p = open_poller();
    int64_t busy[2] = {open_stream(), open_stream()};
    int64_t closed[3] = {open_stream(), open_stream(), open_stream()};
    CHECK(pion_tcpio_poller_add(p, busy[0], 0, PION_TCP_EVENT_WRITE) == 0, "add");
    CHECK(pion_tcpio_poller_add(p, closed[0], 10, 0) == 0, "add");
    CHECK(pion_tcpio_poller_add(p, closed[1], 11, 1) == 0, "add");
    CHECK(pion_tcpio_poller_add(p, busy[1], 1, PION_TCP_EVENT_WRITE) == 0, "add");
    CHECK(pion_tcpio_poller_add(p, closed[2], 12, 0) == 0, "add");
    for (int i = 0; i < 3; i++) {
        CHECK(close_stream(closed[i]) == 0, "close");
    }
    int seen[3] = {0, 0, 0}; // wakes, busy[0], busy[1]
    int closes[3] = {0, 0, 0};
    for (int i = 0; i < 30; i++) {
        CHECK(pion_tcpio_poller_wake(p) == 0, "wake");
        pion_tcpio_event_t ev;
        CHECK(pion_tcpio_poller_wait(p, &ev, 1, 5000) == 1, "one event");
        if (ev.token >= 10) {
            CHECK(ev.events == PION_TCP_EVENT_CLOSED, "closed: %d", ev.events);
            closes[ev.token - 10]++;
        } else {
            CHECK(ev.events == (ev.token < 0 ? PION_TCP_EVENT_WAKE : PION_TCP_EVENT_WRITE), "events %d", ev.events);
            seen[ev.token + 1]++;
        }
        if (i == 5) { // WAKE and five streams: one turn each
            CHECK(closes[0] == 1 && closes[1] == 1 && closes[2] == 1, "every close within one turn");
            CHECK(seen[0] == 1 && seen[1] == 1 && seen[2] == 1, "everything else too");
        }
    }
    CHECK(closes[0] == 1 && closes[1] == 1 && closes[2] == 1, "each close once");
    CHECK(seen[0] == 9 && seen[1] == 9 && seen[2] == 9, "equal turns: %d %d %d", seen[0], seen[1], seen[2]);

    // Removing a stream that already had its turn does not skip the next one.
    int64_t c = open_stream();
    CHECK(pion_tcpio_poller_add(p, c, 2, PION_TCP_EVENT_WRITE) == 0, "add");
    pion_tcpio_event_t ev;
    do {
        CHECK(pion_tcpio_poller_wait(p, &ev, 1, 5000) == 1, "one event");
    } while (ev.token != 0);
    CHECK(pion_tcpio_poller_remove(p, busy[0]) == 0, "remove");
    CHECK(pion_tcpio_poller_wait(p, &ev, 1, 5000) == 1 && ev.token == 1, "busy[1] is next, got %d", ev.token);
    CHECK(pion_tcpio_poller_wait(p, &ev, 1, 5000) == 1 && ev.token == 2, "then c, got %d", ev.token);
    pion_tcpio_poller_close(p);
    close_stream(busy[0]);
    close_stream(busy[1]);
    close_stream(c);
}

typedef enum fault_op { FAULT_WAKE, FAULT_ADD, FAULT_MODIFY, FAULT_REMOVE, FAULT_CLOSE, FAULT_POLLER_CLOSE } fault_op_t;

// One call on its own thread, so that the test can give it a time limit.
typedef struct call_ctx {
    int done;                       // atomic
    fault_op_t op;
    int64_t poller;
    int64_t stream;
    int32_t rc;
} call_ctx_t;

static void *call_thread(void *arg) {
    call_ctx_t *c = (call_ctx_t *)arg;
    c->rc = c->op == FAULT_WAKE     ? pion_tcpio_poller_wake(c->poller)
            : c->op == FAULT_ADD    ? pion_tcpio_poller_add(c->poller, c->stream, 6, PION_TCP_EVENT_WRITE)
            : c->op == FAULT_MODIFY ? pion_tcpio_poller_modify(c->poller, c->stream, PION_TCP_EVENT_WRITE)
            : c->op == FAULT_REMOVE ? pion_tcpio_poller_remove(c->poller, c->stream)
            : c->op == FAULT_CLOSE  ? close_stream(c->stream)
                                    : pion_tcpio_poller_close(c->poller);
    __atomic_store_n(&c->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void start_call(pthread_t *t, call_ctx_t *c, fault_op_t op, int64_t poller, int64_t stream) {
    memset(c, 0, sizeof(*c));
    c->op = op;
    c->poller = poller;
    c->stream = stream;
    CHECK(pthread_create(t, NULL, call_thread, c) == 0, "thread");
}

// Joins a thread that must end within 10 s. The limit does not depend on the poller under test.
static void join_soon(pthread_t t, int *done, const char *what, int a, int b) {
    int64_t deadline = pion_tcpio_monotonic_ns() + 10 * 1000000000LL;
    while (!__atomic_load_n(done, __ATOMIC_ACQUIRE)) {
        CHECK(pion_tcpio_monotonic_ns() < deadline, "%s hangs (%d, %d)", what, a, b);
        sleep_ms(1);
    }
    pthread_join(t, NULL);
}

static void await_faults(int32_t before, int32_t n) {
    int64_t deadline = pion_tcpio_monotonic_ns() + 10 * 1000000000LL;
    while (pion_tcpio_test_wake_faults_met() - before < n) {
        CHECK(pion_tcpio_monotonic_ns() < deadline, "no signal was refused");
        sleep_ms(1);
    }
}

// A signal that was not sent for lack of buffers (Windows) is neither forgotten nor taken for sent:
// each operation sends it again until the unlimited wait lets go.
static void test_poller_unsent_signal(void) {
    for (int op = 0; op < FAULT_POLLER_CLOSE; op++) {
        int64_t s = open_stream();
        int64_t s2 = open_stream();
        wait_ctx_t c;
        pthread_t t;
        memset(&c, 0, sizeof(c));
        c.poller = open_poller();
        c.timeout_ms = -1;
        if (op != FAULT_WAKE) { // waits on an empty registry
            CHECK(pion_tcpio_poller_add(c.poller, s, 5, op == FAULT_CLOSE ? 0 : 1) == 0, "add");
        }
        start_wait(&t, &c);
        pion_tcpio_test_set_wake_fault(PION_TCP_E_WOULD_BLOCK, 3);
        int32_t rc = op == FAULT_WAKE     ? pion_tcpio_poller_wake(c.poller)
                     : op == FAULT_ADD    ? pion_tcpio_poller_add(c.poller, s2, 6, PION_TCP_EVENT_WRITE)
                     : op == FAULT_MODIFY ? pion_tcpio_poller_modify(c.poller, s, PION_TCP_EVENT_WRITE)
                     : op == FAULT_REMOVE ? pion_tcpio_poller_remove(c.poller, s)
                                          : close_stream(s);
        CHECK(rc == 0, "op %d: %d", op, rc);
        CHECK(pion_tcpio_test_wake_faults_left() == 0, "op %d met every fault", op);
        if (op == FAULT_REMOVE) { // nothing to report: end the wait
            CHECK(close_stream(s) == 0, "the pin is gone");
            CHECK(pion_tcpio_poller_wake(c.poller) == 0, "wake");
        }
        pthread_join(t, NULL);
        static const int32_t token[] = {-1, 6, 5, -1, 5};
        static const int32_t events[] = {PION_TCP_EVENT_WAKE, PION_TCP_EVENT_WRITE, PION_TCP_EVENT_WRITE,
                                         PION_TCP_EVENT_WAKE, PION_TCP_EVENT_CLOSED};
        CHECK(c.n == 1 && c.ev[0].token == token[op] && c.ev[0].events == events[op],
              "op %d: n=%d token=%d events=%d", op, c.n, c.ev[0].token, c.ev[0].events);
        CHECK(pion_tcpio_poller_wait(c.poller, c.ev, 4, 0) >= 0, "the channel still works");
        CHECK(pion_tcpio_poller_close(c.poller) == 0, "close poller");
        if (op != FAULT_CLOSE && op != FAULT_REMOVE) {
            CHECK(close_stream(s) == 0, "close");
        }
        CHECK(close_stream(s2) == 0, "close");
    }
}

typedef enum lost_wait { LOST_EMPTY, LOST_SILENT, LOST_PINNED, LOST_WAITS } lost_wait_t;

// Signals are refused until every result is in: an unlimited wait still ends when the poller or a
// stream is closed or someone wakes it, each event comes once, and later waits return the error.
static void test_poller_lost_channel(void) {
    const int32_t hard = PION_TCP_E_OS_BASE - ENOBUFS;
    // Refused for good, refused for lack of buffers, and (status 0) claimed as sent but lost.
    const int32_t faults[3] = {hard, PION_TCP_E_WOULD_BLOCK, 0};
    static const fault_op_t ops[3] = {FAULT_POLLER_CLOSE, FAULT_CLOSE, FAULT_WAKE};
    for (int k = 0; k < 9 * LOST_WAITS; k++) {
        const int32_t fault = faults[k % 3];
        const fault_op_t op = ops[k / 3 % 3];
        const lost_wait_t kind = (lost_wait_t)(k / 9);
        if ((fault == 0 && op != FAULT_POLLER_CLOSE) || (op == FAULT_CLOSE && kind == LOST_EMPTY)) {
            continue; // the channel does not lose what the OS took; nothing to close
        }
        int64_t s = open_stream();
        wait_ctx_t c;
        call_ctx_t call;
        pthread_t t;
        pthread_t u;
        memset(&c, 0, sizeof(c));
        c.poller = open_poller();
        c.timeout_ms = -1;
        if (kind != LOST_EMPTY) {
            CHECK(pion_tcpio_poller_add(c.poller, s, 5, kind == LOST_PINNED ? PION_TCP_EVENT_READ : 0) == 0, "add");
        }
        start_wait(&t, &c);
        int32_t met = pion_tcpio_test_wake_faults_met();
        pion_tcpio_test_set_wake_fault(fault, -1);
        if (fault == 0) { // the waiter counts as signalled, but nothing reaches it
            CHECK(pion_tcpio_poller_wake(c.poller) == 0, "lost wake");
        }
        start_call(&u, &call, op, c.poller, s);
        join_soon(u, &call.done, "call", k, op);
        join_soon(t, &c.done, "wait", k, op);
        CHECK(call.rc == 0, "case %d: %d", k, call.rc);
        int broken = pion_tcpio_test_wake_faults_met() - met >= 8;
        CHECK(op == FAULT_POLLER_CLOSE || broken, "case %d met no fault", k);
        if (op == FAULT_POLLER_CLOSE) {
            CHECK(c.n == PION_TCP_E_BAD_HANDLE, "case %d: %d", k, c.n);
        } else {
            CHECK(c.n == 1 && c.ev[0].token == (op == FAULT_WAKE ? -1 : 5) &&
                      c.ev[0].events == (op == FAULT_WAKE ? PION_TCP_EVENT_WAKE : PION_TCP_EVENT_CLOSED),
                  "case %d: n=%d token=%d events=%d", k, c.n, c.ev[0].token, c.ev[0].events);
            for (int i = 0; i < 2 && broken; i++) { // not reported again, and no wait blocks on a dead channel
                int32_t rc = pion_tcpio_poller_wait(c.poller, c.ev, 4, -1);
                CHECK(rc <= PION_TCP_E_OS_BASE, "case %d: later wait %d", k, rc);
                CHECK(fault != hard || rc == hard, "case %d: the first error is kept: %d", k, rc);
            }
            // What is due still comes first, and edits need no signal.
            int64_t s2 = open_stream();
            CHECK(pion_tcpio_poller_add(c.poller, s2, 7, PION_TCP_EVENT_WRITE) == 0, "add");
            CHECK(pion_tcpio_poller_wait(c.poller, c.ev, 4, -1) == 1 && c.ev[0].token == 7, "due events first");
            CHECK(close_stream(s2) == 0 && pion_tcpio_poller_wake(c.poller) == 0, "close and wake");
            CHECK(pion_tcpio_poller_wait(c.poller, c.ev, 4, -1) == 2, "CLOSED and WAKE");
            int32_t rc = pion_tcpio_poller_wait(c.poller, c.ev, 4, 0);
            CHECK(broken ? rc <= PION_TCP_E_OS_BASE : rc == 0, "each once: %d", rc);
            CHECK(pion_tcpio_poller_close(c.poller) == 0, "close poller");
        }
        pion_tcpio_test_set_wake_fault(0, 0);
        CHECK(pion_tcpio_poller_wake(c.poller) == PION_TCP_E_BAD_HANDLE, "closed");
        CHECK(op == FAULT_CLOSE || close_stream(s) == 0, "close");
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
        pion_tcpio_test_cut_channel(c.poller);
        if (!during) {
            CHECK(pthread_create(&t, NULL, wait_thread, &c) == 0, "thread");
        }
        join_soon(t, &c.done, "wait on a cut channel", during, 0);
        CHECK(c.n <= PION_TCP_E_OS_BASE, "cut: %d", c.n);
        CHECK(pion_tcpio_poller_wake(c.poller) == 0, "wake");
        CHECK(pion_tcpio_poller_wait(c.poller, c.ev, 4, -1) == 1 && c.ev[0].events == PION_TCP_EVENT_WAKE, "WAKE");
        CHECK(pion_tcpio_poller_close(c.poller) == 0, "close poller");
    }

    // An edit that keeps being refused pins its stream and the poller; neither close waits for ever.
    for (int which = 0; which < 3; which++) { // no close, the stream's, the poller's
        int64_t s = open_stream();
        wait_ctx_t c;
        call_ctx_t edit;
        call_ctx_t closer;
        pthread_t t[3];
        memset(&c, 0, sizeof(c));
        c.poller = open_poller();
        c.timeout_ms = -1;
        start_wait(&t[0], &c);
        int32_t met = pion_tcpio_test_wake_faults_met();
        pion_tcpio_test_set_wake_fault(PION_TCP_E_WOULD_BLOCK, -1);
        start_call(&t[1], &edit, FAULT_ADD, c.poller, s);
        await_faults(met, 1);
        if (which > 0) {
            start_call(&t[2], &closer, which == 1 ? FAULT_CLOSE : FAULT_POLLER_CLOSE, c.poller, s);
            join_soon(t[2], &closer.done, "close", which, 0);
            CHECK(closer.rc == 0, "close %d", closer.rc);
        }
        join_soon(t[1], &edit.done, "add", which, 0);
        // Once the poller closes, the edit needs no signal any more.
        CHECK(edit.rc == PION_TCP_E_WOULD_BLOCK || (which == 2 && edit.rc == 0), "add %d: %d", which, edit.rc);
        if (which != 2) {
            CHECK(!__atomic_load_n(&c.done, __ATOMIC_ACQUIRE), "a refused edit ends no wait");
            CHECK(pion_tcpio_poller_close(c.poller) == 0, "close poller");
        }
        join_soon(t[0], &c.done, "wait", which, 0);
        CHECK(c.n == PION_TCP_E_BAD_HANDLE, "closed: %d", c.n);
        pion_tcpio_test_set_wake_fault(0, 0);
        CHECK(which == 1 || close_stream(s) == 0, "close");
    }
}

// A signal that fails for good leaves the registration as it was: the caller can retry, and a
// close of the stream still finds the poller.
static void test_poller_failed_signal_changes_nothing(void) {
    const int32_t hard = PION_TCP_E_OS_BASE - ENOBUFS;
    int64_t s = open_stream();
    int64_t s2 = open_stream();
    wait_ctx_t c;
    pthread_t t;
    memset(&c, 0, sizeof(c));
    c.poller = open_poller();
    c.timeout_ms = -1;
    CHECK(pion_tcpio_poller_add(c.poller, s, 5, PION_TCP_EVENT_READ) == 0, "add");
    start_wait(&t, &c);
    pion_tcpio_test_set_wake_fault(hard, -1);
    for (int i = 0; i < 2; i++) { // a retry fails in the same way: the stream is still registered
        CHECK(pion_tcpio_poller_remove(c.poller, s) == hard, "remove");
        CHECK(pion_tcpio_poller_modify(c.poller, s, PION_TCP_EVENT_WRITE) == hard, "modify");
        CHECK(pion_tcpio_poller_add(c.poller, s2, 6, PION_TCP_EVENT_WRITE) == hard, "add");
    }
    pion_tcpio_test_set_wake_fault(0, 0);
    // The old mask is in force: a byte, not writability, ends the wait.
    CHECK(peer_send(s, "m", 1), "send");
    pthread_join(t, NULL);
    CHECK(c.n == 1 && c.ev[0].token == 5 && c.ev[0].events == PION_TCP_EVENT_READ, "n=%d token=%d events=%d", c.n,
          c.ev[0].token, c.ev[0].events);
    drain(s);

    // Closing the stream after a failed remove: the wait lets go of it and reports the close.
    start_wait(&t, &c);
    pion_tcpio_test_set_wake_fault(hard, 1);
    CHECK(pion_tcpio_poller_remove(c.poller, s) == hard, "remove");
    pion_tcpio_test_set_wake_fault(hard, 2);
    CHECK(close_stream(s) == 0, "close");
    pion_tcpio_test_set_wake_fault(0, 0);
    pthread_join(t, NULL);
    CHECK(c.n == 1 && c.ev[0].token == 5 && c.ev[0].events == PION_TCP_EVENT_CLOSED, "n=%d events=%d", c.n,
          c.ev[0].events);

    // The retry succeeds once signals do.
    CHECK(pion_tcpio_poller_add(c.poller, s2, 6, PION_TCP_EVENT_READ) == 0, "add");
    start_wait(&t, &c);
    pion_tcpio_test_set_wake_fault(hard, 1);
    CHECK(pion_tcpio_poller_remove(c.poller, s2) == hard, "remove");
    CHECK(pion_tcpio_poller_remove(c.poller, s2) == 0 && close_stream(s2) == 0, "remove again and close");
    CHECK(pion_tcpio_poller_close(c.poller) == 0, "close poller");
    pthread_join(t, NULL);
    CHECK(c.n == PION_TCP_E_BAD_HANDLE, "closed: %d", c.n);
}

// One stream in two pollers: both report its close.
static void test_poller_shared_stream(void) {
    int64_t s = open_stream();
    wait_ctx_t c[2];
    pthread_t t[2];
    memset(c, 0, sizeof(c));
    for (int i = 0; i < 2; i++) {
        c[i].poller = open_poller();
        c[i].timeout_ms = -1;
        CHECK(pion_tcpio_poller_add(c[i].poller, s, i, PION_TCP_EVENT_READ) == 0, "add");
        start_wait(&t[i], &c[i]);
    }
    CHECK(close_stream(s) == 0, "close");
    for (int i = 0; i < 2; i++) {
        pthread_join(t[i], NULL);
        CHECK(c[i].n == 1 && c[i].ev[0].token == i && c[i].ev[0].events == PION_TCP_EVENT_CLOSED, "poller %d", i);
        pion_tcpio_poller_close(c[i].poller);
    }
}

// Fixed work per thread and round: a loaded machine must not turn a time window into a longer flood.
enum { STRESS_STREAMS = 4, STRESS_CALLS = 1000, STRESS_CLOSES = 60 };

typedef struct stress {
    int64_t poller;
    int64_t streams[STRESS_STREAMS];    // atomics: replaced by the stream closers
    int wakes_sent;                 // atomic
    int wakes_seen;                 // the waiter's
    int closes_seen;                // the waiter's
} stress_t;

static void *stress_waiter(void *arg) {
    stress_t *st = (stress_t *)arg;
    pion_tcpio_event_t ev[POLL_ALL];
    for (;;) {
        int32_t n = pion_tcpio_poller_wait(st->poller, ev, POLL_ALL, -1);
        if (n == PION_TCP_E_BAD_HANDLE) {
            return NULL;
        }
        CHECK(n > 0, "unlimited wait returned %d", n);
        for (int32_t i = 0; i < n; i++) {
            if (ev[i].token == -1) {
                CHECK(ev[i].events == PION_TCP_EVENT_WAKE, "wake events %d", ev[i].events);
                st->wakes_seen++;
            } else {
                CHECK(ev[i].token < STRESS_STREAMS && ev[i].events != 0 && (ev[i].events & PION_TCP_EVENT_WAKE) == 0,
                      "token %d events %d", ev[i].token, ev[i].events);
                st->closes_seen += ev[i].events == PION_TCP_EVENT_CLOSED;
            }
        }
    }
}

static void *stress_waker(void *arg) {
    stress_t *st = (stress_t *)arg;
    for (int i = 0; i < STRESS_CALLS; i++) {
        int32_t rc = pion_tcpio_poller_wake(st->poller);
        CHECK(rc == 0 || rc == PION_TCP_E_BAD_HANDLE, "wake %d", rc);
        if (rc == 0) {
            __atomic_fetch_add(&st->wakes_sent, 1, __ATOMIC_RELAXED);
        }
    }
    return NULL;
}

static void *stress_editor(void *arg) {
    stress_t *st = (stress_t *)arg;
    for (int i = 0; i < STRESS_CALLS; i++) {
        int64_t s = __atomic_load_n(&st->streams[i % STRESS_STREAMS], __ATOMIC_ACQUIRE);
        int32_t rc = i % 7 == 0 ? pion_tcpio_poller_remove(st->poller, s)
                                : pion_tcpio_poller_modify(st->poller, s, (i / STRESS_STREAMS) % 4);
        CHECK(rc == 0 || rc == PION_TCP_E_BAD_HANDLE || rc == PION_TCP_E_INVALID_INPUT, "edit %d", rc);
        rc = pion_tcpio_poller_add(st->poller, s, i % STRESS_STREAMS, i % 4);
        CHECK(rc == 0 || rc == PION_TCP_E_BAD_HANDLE || rc == PION_TCP_E_INVALID_INPUT || rc == PION_TCP_E_TABLE_FULL,
              "add %d", rc);
    }
    return NULL;
}

static void *stress_closer(void *arg) {
    stress_t *st = (stress_t *)arg;
    for (int i = 0; i < STRESS_CLOSES; i++) {
        int64_t fresh = open_stream();
        CHECK(fresh > 0, "bind %lld", (long long)fresh);
        int64_t old = __atomic_exchange_n(&st->streams[i % STRESS_STREAMS], fresh, __ATOMIC_ACQ_REL);
        CHECK(close_stream(old) == 0, "every stream is closed once");
        int32_t rc = pion_tcpio_poller_add(st->poller, fresh, i % STRESS_STREAMS, 1);
        CHECK(rc == 0 || rc == PION_TCP_E_BAD_HANDLE || rc == PION_TCP_E_INVALID_INPUT || rc == PION_TCP_E_TABLE_FULL,
              "add %d", rc);
    }
    return NULL;
}

// wait x wake x add / modify / remove x stream close x poller close. A lost wakeup or a deadlock
// hangs it, a descriptor used after its close trips the sanitizers or a CHECK.
static void test_poller_stress(void) {
    int wakes = 0;
    int closes = 0;
    for (int round = 0; round < 6; round++) {
        stress_t st;
        memset(&st, 0, sizeof(st));
        st.poller = open_poller();
        for (int i = 0; i < STRESS_STREAMS; i++) {
            st.streams[i] = open_stream();
            CHECK(pion_tcpio_poller_add(st.poller, st.streams[i], i, 1) == 0, "add");
        }
        void *(*const fns[6])(void *) = {stress_waiter, stress_waker, stress_waker,
                                         stress_editor, stress_closer, stress_closer};
        pthread_t t[6];
        for (int i = 0; i < 6; i++) {
            CHECK(pthread_create(&t[i], NULL, fns[i], &st) == 0, "thread");
        }
        if (round % 2 == 0) { // halfway: the others keep using the poller while it closes and after
            while (__atomic_load_n(&st.wakes_sent, __ATOMIC_RELAXED) < STRESS_CALLS) {
                sched_yield();
            }
            CHECK(pion_tcpio_poller_close(st.poller) == 0, "close poller");
        }
        for (int i = 1; i < 6; i++) {
            pthread_join(t[i], NULL);
        }
        if (round % 2 != 0) {
            CHECK(pion_tcpio_poller_close(st.poller) == 0, "close poller");
        }
        pthread_join(t[0], NULL);
        CHECK(st.wakes_seen <= st.wakes_sent, "wakes seen %d > sent %d", st.wakes_seen, st.wakes_sent);
        wakes += st.wakes_seen;
        closes += st.closes_seen;
        for (int i = 0; i < STRESS_STREAMS; i++) {
            CHECK(close_stream(st.streams[i]) == 0, "close");
        }
    }
    CHECK(wakes > 0 && closes > 0, "the threads interleaved: wakes=%d closes=%d", wakes, closes);
}

#if defined(_WIN32)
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
    int32_t met = pion_tcpio_test_last_ports();
    for (int i = (65535 - port) / each + 8; i > 0; i--) {
        op();
    }
    int then = next_port(type);
    CHECK(then < port, "still at the end: %d, then %d", port, then);
    printf("note last_port %s: from %d to %d, refused %d\n", what, port, then, (int)(pion_tcpio_test_last_ports() - met));
    closesocket(held);
}

static fd_t g_last_listener = BAD_FD;
static int32_t g_last_port = 0;
static void dial_once(void) {
    int64_t s = finish_dial(dial("127.0.0.1", g_last_port, 10000, 0));
    CHECK(s > 0, "connect: %lld", (long long)s);
    fd_t peer = accept_one(g_last_listener);
    CHECK(pion_tcpio_close(s) == 0, "close");
    close_sock(peer);
}

static void poller_once(void) { CHECK(pion_tcpio_poller_close(open_poller()) == 0, "close poller"); }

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

// Now no socket has 65534 but such a connection, and another one has the first port, both to the same listener.
// Windows gives that first one to the connect that comes to 65534, and refuses it when it goes there, too.
static void first_and_last_ended(SOCKET listener) {
    int first = 49152;
    while (!just_ended(first, listener)) {
        first++;
    }
    CHECK(just_ended(65534, listener), "bind 65534: %d", WSAGetLastError());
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

// Makes `op` when its connect is the one that comes to 65534: it must not show that. It goes to `g_last_listener`, or
// (`own`) to a listener of `op`'s own, which has the last port before 65534 then.
static void past_ended_port(const char *what, int own, void (*op)(void)) {
    int32_t met = pion_tcpio_test_ports_refused();
    int tries = 0;
    int last = 0;
    first_and_last_ended(g_last_listener);
    just_ended(65533, g_last_listener); // else that is nearly always the last one, and nobody sees whether it is found
    do { // Each time it looks anew: what was kept or taken then may be free now, and the connect gets that one.
        CHECK(tries++ < 20, "never refused behind %d: does Windows keep these ports back?", last);
        int before;
        last = last_port(&before);
        if (own) {
            SOCKET listener = listen_at(last);
            if (listener == INVALID_SOCKET) {
                continue; // somebody has it now
            }
            first_and_last_ended(listener);
            closesocket(listener);
        }
        if (comes_to(own ? before : last)) {
            op();
        }
    } while (pion_tcpio_test_ports_refused() == met);
    printf("note last_port %s: refused behind %d, tries %d\n", what, last, tries);
}

static void test_last_port(void) {
    g_last_listener = server(4, 8, &g_last_port);
    CHECK(g_last_listener != BAD_FD, "listener");
    past_last_port("dial", SOCK_STREAM, 1, dial_once);
    past_last_port("poller", SOCK_STREAM, 2, poller_once);
    past_ended_port("dial", 0, dial_once);
    past_ended_port("poller", 1, poller_once);
    close_sock(g_last_listener);
}

// So many of the next attempts are refused for their port, as they begin or later.
static int g_refusals[2];
static int g_attempts;

static void refuses_port(int32_t site) {
    if (site != FAIL_CONNECT && site != FAIL_FINISH) {
        return;
    }
    g_attempts += site == FAIL_CONNECT;
    pion_tcpio_test_set_fault(g_refusals[site == FAIL_FINISH]-- > 0 ? site : FAIL_NOTHING, WSAEADDRINUSE, 0);
}

// Refused for its port, an attempt is made once more, and only once.
static void test_dial_port_refused(void) {
    static const int cases[][2] = {{1, 0}, {0, 1}, {2, 0}, {0, 2}, {1, 1}}; // (the first two succeed then)
    for (int i = 0; i < (int)(sizeof(cases) / sizeof(cases[0])); i++) {
        int32_t port = 0;
        fd_t l = server(4, 8, &port);
        memcpy(g_refusals, cases[i], sizeof(g_refusals));
        g_attempts = 0;
        pion_tcpio_test_set_visitor(refuses_port);
        int64_t s = finish_dial(dial("127.0.0.1", port, 10000, 0));
        pion_tcpio_test_set_visitor(NULL);
        pion_tcpio_test_set_fault(FAIL_NOTHING, 0, 0);
        CHECK(i < 2 ? s > 0 : s == PION_TCP_E_OS_BASE - WSAEADDRINUSE, "case %d: %lld", i, (long long)s);
        CHECK(g_attempts == 2, "case %d: %d attempts", i, g_attempts);
        CHECK(s < 0 || pion_tcpio_close(s) == 0, "close");
        close_sock(l);
    }
}
#endif

// Connected streams on which nothing happens cost no wakeup: one OS poll covers the whole wait.
static void test_poller_silent(void) {
    const char *env = getenv("PION_TCP_SILENT_MS");
    int ms = env != NULL ? atoi(env) : 300;
    int64_t p = open_poller();
    int64_t s[4];
    for (int i = 0; i < 4; i++) {
        s[i] = open_stream();
        CHECK(pion_tcpio_poller_add(p, s[i], i, i < 3 ? PION_TCP_EVENT_READ : 0) == 0, "add");
    }
    pion_tcpio_event_t ev[POLL_ALL];
    int32_t before = os_polls();
    int64_t t0 = now_ns();
    int32_t n = pion_tcpio_poller_wait(p, ev, POLL_ALL, ms);
    int64_t took = ms_since(t0);
    CHECK(n == 0 && took >= ms - 1, "silent for %lld ms: n=%d", (long long)took, n);
    CHECK(os_polls() - before <= 2, "%d OS polls", os_polls() - before);
    printf("     silent for %lld ms: %d events, %d OS poll(s)\n", (long long)took, n, os_polls() - before);
    CHECK(peer_send(s[1], "x", 1), "send");
    CHECK(pion_tcpio_poller_wait(p, ev, POLL_ALL, 5000) == 1 && ev[0].token == 1, "still connected");
    pion_tcpio_poller_close(p);
    for (int i = 0; i < 4; i++) {
        close_stream(s[i]);
    }
}

// Once the other side sends no more, a stream is ready for all that was asked about it on Apple's systems, as `poll` says there:
// for sending too, though there is no room. Elsewhere it is ready to be read.
static void test_poller_other_side_ended(void) {
    int64_t p = open_poller();
    int64_t s = open_stream();
    static uint8_t out[1 << 16];
    pion_tcpio_event_t ev[2];
    CHECK(pion_tcpio_poller_add(p, s, 1, PION_TCP_EVENT_WRITE) == 0, "add");
    int32_t n;
    while ((n = pion_tcpio_poller_wait(p, ev, 2, 20)) == 1) { // (the system may still move bytes to the other side after it refused some)
        int64_t w;
        while ((w = pion_tcpio_write(s, out, sizeof(out), 0, (int64_t)sizeof(out))) > 0) {
        }
        CHECK(w == PION_TCP_E_WOULD_BLOCK, "no room: %lld", (long long)w);
    }
    CHECK(n == 0, "full: %d", n);
    CHECK(shutdown(peer_of(s), 1) == 0, "the other side sends no more");
    await_readable(s);
    CHECK(pion_tcpio_poller_modify(p, s, 3) == 0, "read and write");
    for (int64_t us = 5000; us <= 50000; us *= 10) {
        n = pion_tcpio_poller_wait_us(p, ev, 2, us);
#if defined(__APPLE__)
        CHECK(n == 1 && ev[0].events == 3, "limit %lld us: n=%d events=%d", (long long)us, n, ev[0].events);
#else
        CHECK(n == 1 && (ev[0].events & 1) != 0, "limit %lld us: n=%d events=%d", (long long)us, n, ev[0].events);
#endif
    }
    pion_tcpio_poller_close(p);
    close_stream(s);
}

// Urgent data, which nothing here can read, is no event: it would be one again and again.
static void test_poller_urgent_data(void) {
    int64_t p = open_poller();
    int64_t s = open_stream();
    pion_tcpio_event_t ev[2];
    CHECK(pion_tcpio_poller_add(p, s, 1, PION_TCP_EVENT_READ) == 0, "add");
    CHECK(send(peer_of(s), "!", 1, MSG_OOB) == 1, "send urgent");
    sleep_ms(5);
    uint8_t b[4];
    int32_t n = pion_tcpio_poller_wait_us(p, ev, 2, 15000);
    CHECK(n == 0 || pion_tcpio_read(s, b, 4, 0, 4) >= 0, "an event with nothing to read: %d", ev[0].events);
    CHECK(pion_tcpio_poller_wait_us(p, ev, 2, 15000) == 0, "again: %d", ev[0].events);
    CHECK(pion_tcpio_poller_wait(p, ev, 2, 30) == 0, "with a longer limit: %d", ev[0].events);
    CHECK(peer_send(s, "a", 1) && pion_tcpio_poller_wait_us(p, ev, 2, 5000000) == 1, "data after it");
    CHECK(pion_tcpio_read(s, b, 4, 0, 4) == 1 && b[0] == 'a', "read");
    pion_tcpio_poller_close(p);
    close_stream(s);
}

typedef struct relay {
    int64_t own;
    int64_t other;
    int wakes;      // atomic
} relay_t;

// Wakes the other poller for every wake it gets, until its own poller is closed.
static void *relay_thread(void *arg) {
    relay_t *r = arg;
    pion_tcpio_event_t ev[2];
    for (;;) {
        int32_t n = pion_tcpio_poller_wait(r->own, ev, 2, -1);
        if (n == PION_TCP_E_BAD_HANDLE) {
            return NULL;
        }
        CHECK(n == 1 && ev[0].events == PION_TCP_EVENT_WAKE, "n=%d", n);
        __atomic_fetch_add(&r->wakes, 1, __ATOMIC_RELAXED);
        for (int i = 0; i < 50; i++) { // far more than one: a full channel must not hold it up
            int32_t rc = pion_tcpio_poller_wake(r->other);
            CHECK(rc == 0 || rc == PION_TCP_E_BAD_HANDLE, "wake %d", rc);
        }
    }
}

typedef struct close_ctx {
    int64_t p;
    int done;       // atomic
} close_ctx_t;

static void *close_thread(void *arg) {
    close_ctx_t *c = arg;
    CHECK(pion_tcpio_poller_close(c->p) == 0, "close");
    __atomic_store_n(&c->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

// Two threads wake each other's pollers as fast as they can while both pollers are closed at once: in each round only
// after each was woken twice, so that it is under way, however slow the machine is.
static void test_poller_cross_wake(void) {
    for (int round = 0; round < 30; round++) {
        int64_t p[2] = {open_poller(), open_poller()};
        relay_t r[2] = {{p[0], p[1], 0}, {p[1], p[0], 0}};
        pthread_t t[2];
        for (int i = 0; i < 2; i++) {
            CHECK(pthread_create(&t[i], NULL, relay_thread, &r[i]) == 0, "thread");
        }
        CHECK(pion_tcpio_poller_wake(p[0]) == 0, "first wake");
        int64_t deadline = pion_tcpio_monotonic_ns() + 5 * 1000000000LL;
        for (int i = 0; i < 2; i++) {
            while (__atomic_load_n(&r[i].wakes, __ATOMIC_RELAXED) < 2) {
                CHECK(pion_tcpio_monotonic_ns() < deadline, "they do not wake each other (%d, %d)", round, i);
                sleep_ms(1);
            }
        }
        close_ctx_t c[2] = {{p[0], 0}, {p[1], 0}};
        pthread_t u[2];
        for (int i = 0; i < 2; i++) {
            CHECK(pthread_create(&u[i], NULL, close_thread, &c[i]) == 0, "thread");
        }
        for (int i = 0; i < 2; i++) {
            join_soon(u[i], &c[i].done, "close under cross wakes", round, i);
            pthread_join(t[i], NULL);
        }
    }
}

typedef struct test_ext_wake_ops {
    void (*wake)(int64_t arg);
} test_ext_wake_ops_t;

typedef struct test_tcp_foreign_ops {
    size_t struct_size;
    void *(*pin)(int64_t handle, uintptr_t *out_fd, int *out_closing, int *out_overloaded);
    void (*unpin)(void *pin);
    int (*is_gone)(int64_t handle);
    int32_t (*watch_close)(int64_t handle, void (*wake)(int64_t), int64_t arg);
    void (*unwatch_close)(int64_t handle, void (*wake)(int64_t), int64_t arg);
} test_tcp_foreign_ops_t;

static int32_t g_ext_wake_hits = 0;
static int64_t g_ext_wake_last = 0;
static void test_ext_wake_cb(int64_t arg) {
    __atomic_store_n(&g_ext_wake_last, arg, __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_ext_wake_hits, 1, __ATOMIC_ACQ_REL);
}

static const test_ext_wake_ops_t g_test_ext_wake_ops = {test_ext_wake_cb};

typedef struct foreign_wait_ctx {
    const test_tcp_foreign_ops_t *ops;
    int64_t stream;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int pinned;
    int woken;
    int saw_gone;
} foreign_wait_ctx_t;

static foreign_wait_ctx_t *g_foreign_wait_ctx = NULL;

static void foreign_wait_wake_cb(int64_t arg) {
    (void)arg;
    foreign_wait_ctx_t *ctx = __atomic_load_n(&g_foreign_wait_ctx, __ATOMIC_ACQUIRE);
    if (ctx != NULL) {
        pthread_mutex_lock(&ctx->mu);
        ctx->woken = 1;
        pthread_cond_broadcast(&ctx->cv);
        pthread_mutex_unlock(&ctx->mu);
    }
}

static void *foreign_waiter_thread(void *arg) {
    foreign_wait_ctx_t *ctx = (foreign_wait_ctx_t *)arg;
    uintptr_t raw_fd = 0;
    int closing = 0;
    int overloaded = 0;
    void *pin = ctx->ops->pin(ctx->stream, &raw_fd, &closing, &overloaded);
    CHECK(pin != NULL && !closing && !overloaded, "thread pin");
    pthread_mutex_lock(&ctx->mu);
    ctx->pinned = 1;
    pthread_cond_broadcast(&ctx->cv);
    while (!ctx->woken) {
        pthread_cond_wait(&ctx->cv, &ctx->mu);
    }
    pthread_mutex_unlock(&ctx->mu);
    ctx->ops->unpin(pin);
    ctx->saw_gone = ctx->ops->is_gone(ctx->stream);
    return NULL;
}

static void test_foreign_ops_and_dial_ext(void) {
    int32_t port = 0;
    fd_t l = server(4, 1, &port);
    CHECK(l != BAD_FD, "listener");
    __atomic_store_n(&g_ext_wake_hits, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ext_wake_last, 0, __ATOMIC_RELEASE);
    int64_t d = pion_tcpio_dial_ext((const uint8_t *)"127.0.0.1", 9, port, 5000, &g_test_ext_wake_ops, 4242);
    CHECK(d > 0, "dial_ext");
    for (int i = 0; i < 500 && __atomic_load_n(&g_ext_wake_hits, __ATOMIC_ACQUIRE) == 0; i++) {
        sleep_ms(5);
    }
    CHECK(__atomic_load_n(&g_ext_wake_hits, __ATOMIC_ACQUIRE) == 1, "dial_ext woke once");
    CHECK(__atomic_load_n(&g_ext_wake_last, __ATOMIC_ACQUIRE) == 4242, "dial_ext arg");
    int64_t s = pion_tcpio_dial_take(d);
    CHECK(s > 0, "dial_ext take");
    CHECK(pion_tcpio_dial_close(d) == 0, "dial_ext close");
    fd_t peer = accept_one(l);

    const test_tcp_foreign_ops_t *ops = (const test_tcp_foreign_ops_t *)pion_tcpio_foreign_ops();
    CHECK(ops != NULL && ops->struct_size == sizeof(*ops) && ops->pin != NULL && ops->unpin != NULL &&
              ops->is_gone != NULL,
          "foreign_ops");
    CHECK(!ops->is_gone(s), "stream not gone");
    uintptr_t raw_fd = 0;
    int closing = 1;
    int overloaded = 1;
    void *pin = ops->pin(s, &raw_fd, &closing, &overloaded);
    CHECK(pin != NULL && closing == 0 && overloaded == 0, "foreign pin");
    ops->unpin(pin);

    // Watcher table capacity (16) fails closed with PION_TCP_E_TABLE_FULL.
    for (int i = 0; i < 16; i++) {
        CHECK(ops->watch_close(s, test_ext_wake_cb, 100 + i) == 0, "watch_close %d", i);
    }
    CHECK(ops->watch_close(s, test_ext_wake_cb, 100) == 0, "watch_close idempotent");
    CHECK(ops->watch_close(s, test_ext_wake_cb, 999) == PION_TCP_E_TABLE_FULL, "watch_close full");
    for (int i = 0; i < 16; i++) {
        ops->unwatch_close(s, test_ext_wake_cb, 100 + i);
    }

    // Cross-thread close while a foreign waiter holds a pin wakes the waiter and drains cleanly.
    foreign_wait_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.ops = ops;
    ctx.stream = s;
    CHECK(pthread_mutex_init(&ctx.mu, NULL) == 0, "mu");
    CHECK(pthread_cond_init(&ctx.cv, NULL) == 0, "cv");
    __atomic_store_n(&g_foreign_wait_ctx, &ctx, __ATOMIC_RELEASE);
    CHECK(ops->watch_close(s, foreign_wait_wake_cb, 1) == 0, "watch_close cross-thread");

    pthread_t th;
    CHECK(pthread_create(&th, NULL, foreign_waiter_thread, &ctx) == 0, "spawn waiter");
    pthread_mutex_lock(&ctx.mu);
    while (!ctx.pinned) {
        pthread_cond_wait(&ctx.cv, &ctx.mu);
    }
    pthread_mutex_unlock(&ctx.mu);

    CHECK(pion_tcpio_close(s) == 0, "close stream under foreign pin");
    pthread_join(th, NULL);
    CHECK(ctx.woken == 1 && ctx.saw_gone == 1, "foreign waiter woken and saw gone");
    CHECK(ops->watch_close(s, test_ext_wake_cb, 888) == PION_TCP_E_BAD_HANDLE, "watch after close");
    CHECK(ops->pin(s, &raw_fd, &closing, &overloaded) == NULL, "pin after close");

    __atomic_store_n(&g_foreign_wait_ctx, NULL, __ATOMIC_RELEASE);
    pthread_cond_destroy(&ctx.cv);
    pthread_mutex_destroy(&ctx.mu);
    close_sock(peer);
    close_sock(l);
}

// ---------------------------------------------------------------------------------------------

typedef struct named_test {
    const char *name;
    void (*fn)(void);
} named_test_t;

#define TEST_LIMIT_S 90

static const char *g_running = "";      // atomic
static int64_t g_deadline_ns = 0;       // atomic
static void *watchdog(void *arg) {
    (void)arg;
    for (;;) {
        sleep_ms(200);
        if (now_ns() > __atomic_load_n(&g_deadline_ns, __ATOMIC_ACQUIRE)) {
            fprintf(stderr, "FAIL test exceeded its time limit: %s\n", __atomic_load_n(&g_running, __ATOMIC_ACQUIRE));
            _exit(2);
        }
    }
    return NULL;
}

int main(int argc, char **argv) {
    static const named_test_t tests[] = {
        {"init_failures", test_init_failures}, // (first)
        {"stream_echo", test_stream_echo},
        {"stream_backpressure", test_stream_backpressure},
        {"stream_reset", test_stream_reset},
        {"stream_addr_gone", test_stream_addr_gone},
        {"invalid", test_invalid},
        {"strerror", test_strerror},
        {"dial_blackhole_then_good", test_dial_blackhole_then_good},
        {"dial_first_wins", test_dial_first_wins},
        {"dial_held_up", test_dial_held_up},
        {"dial_refused", test_dial_refused},
        {"dial_timeout", test_dial_timeout},
        {"blocked_resolver", test_blocked_resolver},
        {"late_connection", test_late_connection},
        {"late_results", test_late_results},
        {"dial_fatal_would_block", test_dial_fatal_would_block},
        {"clock_failures", test_clock_failures},
        {"tables_apart", test_tables_apart},
        {"lookup", test_lookup},
        {"interleave", test_interleave},
        {"table_full", test_table_full},
        {"race_close", test_race_close},
        {"race_dial_close", test_race_dial_close},
        {"poller_events", test_poller_events},
        {"poller_invalid", test_poller_invalid},
        {"poller_limits", test_poller_limits},
        {"poller_wake_before_wait", test_poller_wake_before_wait},
        {"poller_idle", test_poller_idle},
        {"poller_wait_us", test_poller_wait_us},
#if defined(__APPLE__)
        {"poller_background", test_poller_background},
#endif
        {"poller_ends_infinite_wait", test_poller_ends_infinite_wait},
        {"poller_wait_us_ends", test_poller_wait_us_ends},
        {"poller_wait_us_longest", test_poller_wait_us_longest},
        {"poller_edits_during_wait", test_poller_edits_during_wait},
        {"poller_small_buffer_is_fair", test_poller_small_buffer_is_fair},
        {"poller_unsent_signal", test_poller_unsent_signal},
        {"poller_failed_signal_changes_nothing", test_poller_failed_signal_changes_nothing},
        {"poller_lost_channel", test_poller_lost_channel},
        {"poller_shared_stream", test_poller_shared_stream},
        {"poller_stress", test_poller_stress},
#if defined(_WIN32)
        {"last_port", test_last_port},
        {"dial_port_refused", test_dial_port_refused},
#endif
        {"poller_silent", test_poller_silent},
        {"poller_other_side_ended", test_poller_other_side_ended},
        {"poller_urgent_data", test_poller_urgent_data},
        {"poller_cross_wake", test_poller_cross_wake},
        {"foreign_ops_and_dial_ext", test_foreign_ops_and_dial_ext},
    };
    size_t n = sizeof(tests) / sizeof(tests[0]);
    const char *prefix = argc > 1 ? argv[1] : "";
    int no_last_port = getenv("PION_SKIP_LAST_PORT") != NULL; // they need the ports of the machine for themselves
    size_t ran = 0;
    pthread_t w;
#if defined(_WIN32)
    WSADATA wsa;
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0, "WSAStartup");
#endif
    __atomic_store_n(&g_deadline_ns, INT64_MAX, __ATOMIC_RELEASE);
    CHECK(pthread_create(&w, NULL, watchdog, NULL) == 0 && pthread_detach(w) == 0, "watchdog");
    for (size_t i = 0; i < n; i++) {
        if (strncmp(tests[i].name, prefix, strlen(prefix)) != 0 || (no_last_port && strstr(tests[i].name, "last_port") != NULL)) {
            continue;
        }
        int64_t t0 = now_ns();
        __atomic_store_n(&g_running, tests[i].name, __ATOMIC_RELEASE);
        __atomic_store_n(&g_deadline_ns, t0 + TEST_LIMIT_S * SECOND, __ATOMIC_RELEASE);
        tests[i].fn();
        printf("ok   %s (%lld ms)\n", tests[i].name, (long long)ms_since(t0));
        fflush(stdout);
        ran++;
    }
    CHECK(ran > 0, "no test is named %s*", prefix);
    printf("pion_tcp_test: %zu tests, %d checks passed\n", ran, g_checks);
    return 0;
}
