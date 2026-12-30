#include "pion_apple_network.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); return __LINE__; \
} } while (0)

static int validation(void) {
    int64_t h = 0, fake = 65537;
    uint8_t event[AN_EVENT_BYTES];
    CHECK(pion_apple_network_open(NULL) == AN_INVALID);
    CHECK(pion_apple_network_close(1) == AN_INVALID);
    CHECK(pion_apple_network_cancel(fake, 3) == AN_INVALID);
    CHECK(pion_apple_network_next(fake, event, NULL, 1, 0) == AN_INVALID);
    CHECK(pion_apple_network_read(fake, AN_CHUNK + 1) == AN_INVALID);
    CHECK(pion_apple_network_write(fake, NULL, 0, 0) == AN_INVALID);
    CHECK(pion_apple_network_browse(fake, "_t._tcp", 7, "x\0z", 3, 1, &h) == AN_INVALID);
    CHECK(pion_apple_network_browse(fake, "_t._tcp", 7, "\xed\xa0\x80", 3, 1, &h) == AN_INVALID);
    CHECK(pion_apple_network_listen(fake, fake, AN_SYSTEM, NULL, 0, 13, 0, 0,
        "n", 1, "_t._tcp", 7, "local.", 6, "\x05""x", 2, &h) == AN_INVALID);
    CHECK(pion_apple_network_connect(fake, fake, AN_LEAF_SHA256, "x", 1, 13, 0,
        "::1", 3, 443, 0, 0, &h) == AN_INVALID);
    CHECK(pion_apple_network_query_srv(fake, "n", 1, "_t._tcp", 7, "local.", 6, -1, 0, &h) == AN_INVALID);
    if (!pion_apple_network_supported()) {
        CHECK(pion_apple_network_open(&h) == AN_UNSUPPORTED);
        CHECK(h == 0);
        CHECK(pion_apple_network_browse(fake, "_t._tcp", 7, "local.", 6, 1, &h) == AN_UNSUPPORTED);
        CHECK(pion_apple_network_write(fake, NULL, 0, 1) == AN_UNSUPPORTED);
    }
    return 0;
}

#if defined(__APPLE__) && TARGET_OS_OSX
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdbool.h>
#include <time.h>
#include <unistd.h>
#include "test_identities.h"

enum { KIND, SOURCE, RELATED, DOMAIN, CODE, PORT, INDEX, SCOPE, FLAGS, SIZE };
#define FIXTURE(x) x##_cert, sizeof(x##_cert), x##_key, sizeof(x##_key)
#define TYPE "_pion-net-test._tcp", 19
#define LOCAL "local.", 6

static int descriptors(void) {
    int n = 0;
    for (int i = 0; i < 4096; ++i) n += fcntl(i, F_GETFD) >= 0;
    return n;
}

typedef struct { int64_t handle; int32_t rc; } Close;
static void *close_connection(void *opaque) {
    Close *c = opaque;
    c->rc = pion_apple_network_close(c->handle);
    return NULL;
}

static int tls(int version, bool reject, int64_t endpoint, int64_t ifindex, const char *host, int port,
               int64_t pump, int64_t client, int64_t listener) {
    int64_t dial, accepted = 0;
    const void *pin = server_pin;
    CHECK(pion_apple_network_connect(pump, client, AN_LEAF_SHA256, pin, 32, version,
        endpoint, host, host ? (int64_t)strlen(host) : 0, port, ifindex, !!ifindex, &dial) == AN_OK);
    uint8_t buf[512];
    int64_t ev[10] = {0};
    bool sent = false, read = false, written = false, finalized = false, client_ready = false, server_ready = false, denied = false;
    for (int i = 0; i < 128 && !(reject ? denied : read && finalized && client_ready && server_ready); ++i) {
        int32_t rc = pion_apple_network_next(pump, ev, buf, sizeof(buf), 4000);
        if (rc) fprintf(stderr, "next rc=%d last_kind=%lld ready=%d/%d read=%d written=%d\n",
            rc, (long long)ev[KIND], client_ready, server_ready, read, written);
        CHECK(rc == AN_OK);
        if (ev[KIND] == AN_ACCEPTED && ev[SOURCE] == listener) accepted = ev[RELATED];
        if (ev[SOURCE] != dial && (!accepted || ev[SOURCE] != accepted)) {
            if (ev[KIND] == AN_BROWSE_ADD || ev[KIND] == AN_BROWSE_REMOVE)
                CHECK(pion_apple_network_close(ev[RELATED]) == AN_OK);
            continue;
        }
        if (ev[KIND] == AN_ERROR) {
            if (!reject) fprintf(stderr, "unexpected TLS failure %lld/%lld on %s\n",
                (long long)ev[DOMAIN], (long long)ev[CODE], ev[SOURCE] == dial ? "client" : "server");
            CHECK(reject);
            denied |= ev[SOURCE] == dial && ev[DOMAIN] == 3 && ev[CODE] == -9825;
        }
        if (ev[KIND] == AN_READY) {
            CHECK(ev[FLAGS] == (version == 120 ? 0x303 : 0x304));
            CHECK(ev[SIZE] == 36 || ev[SIZE] == 48);
            CHECK(ev[PORT] > 0);
            if (ev[SOURCE] == dial) {
                CHECK(!memcmp(buf, server_pin, 32));
                if (ifindex) CHECK(ev[SCOPE] == ifindex || endpoint);
                client_ready = true;
                if (!reject) {
                    char data[] = "pump";
                    CHECK(pion_apple_network_write(dial, data, 4, 0) == AN_OK);
                    CHECK(pion_apple_network_write(dial, data, 4, 0) == AN_BUSY);
                    memset(data, '!', 4);
                    sent = true;
                }
            } else {
                CHECK(!reject && !memcmp(buf, client_pin, 32));
                server_ready = true;
                CHECK(pion_apple_network_read(accepted, 512) == AN_OK);
                CHECK(pion_apple_network_read(accepted, 512) == AN_BUSY);
            }
        }
        if (ev[KIND] == AN_WRITTEN) {
            if (!written) CHECK(pion_apple_network_write(dial, NULL, 0, 1) == AN_OK);
            else {
                CHECK(pion_apple_network_write(dial, "x", 1, 0) == AN_CLOSED);
                finalized = true;
            }
            written = true;
        }
        if (ev[KIND] == AN_READ && ev[SIZE]) {
            CHECK(ev[SIZE] == 4 && !memcmp(buf, "pump", 4));
            read = true;
            if (!ev[FLAGS]) CHECK(pion_apple_network_read(accepted, 512) == AN_OK);
        }
    }
    CHECK(reject ? denied : sent && read && finalized && client_ready && server_ready);
    if (accepted) {
        CHECK(pion_apple_network_cancel(accepted, 0) == AN_OK);
        Close close = {.handle = accepted};
        pthread_t closer;
        CHECK(pthread_create(&closer, NULL, close_connection, &close) == 0);
        int32_t cancel = pion_apple_network_cancel(accepted, 1);
        CHECK(cancel == AN_OK || cancel == AN_BAD_HANDLE);
        CHECK(pthread_join(closer, NULL) == 0);
        CHECK(close.rc == AN_OK);
    }
    CHECK(pion_apple_network_close(dial) == AN_OK);
    return 0;
}

static int loopback(int version, bool reject, const char *host) {
    int64_t ctx, server, client, listener, ev[10];
    uint8_t buf[64];
    uint8_t bad[32] = {0};
    CHECK(pion_apple_network_open(&ctx) == AN_OK);
    CHECK(pion_apple_network_identity(ctx, FIXTURE(server), AN_P256, &server) == AN_OK);
    CHECK(pion_apple_network_identity(ctx, FIXTURE(client), AN_P256, &client) == AN_OK);
    CHECK(pion_apple_network_listen(ctx, server, AN_LEAF_SHA256, reject ? bad : client_pin,
        32, version, 0, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &listener) == AN_OK);
    CHECK(pion_apple_network_next(ctx, ev, buf, sizeof(buf), 4000) == AN_OK);
    CHECK(ev[KIND] == AN_READY && ev[SOURCE] == listener && ev[PORT] > 0);
    CHECK(tls(version, reject, 0, 0, host, (int)ev[PORT], ctx, client, listener) == 0);
    CHECK(pion_apple_network_close(ctx) == AN_OK);
    CHECK(pion_apple_network_close(listener) == AN_BAD_HANDLE);
    return 0;
}

static int discovery(bool awdl) {
    int64_t ctx, server, client, listener, browser, query, endpoint = 0, ev[10];
    uint32_t index = awdl ? if_nametoindex("awdl0") : 0;
    CHECK(!awdl || index != 0);
    uint8_t buf[1024];
    char name[32], type[32];
    snprintf(name, sizeof(name), "pion-%08x", arc4random());
    snprintf(type, sizeof(type), "_pion-%08x._tcp", arc4random());
    int64_t nn = (int64_t)strlen(name), tn = (int64_t)strlen(type);
    char txt[] = "\x03""a=b";
    CHECK(pion_apple_network_open(&ctx) == AN_OK);
    CHECK(pion_apple_network_identity(ctx, FIXTURE(server), AN_P256, &server) == AN_OK);
    CHECK(pion_apple_network_identity(ctx, FIXTURE(client), AN_P256, &client) == AN_OK);
    CHECK(pion_apple_network_listen(ctx, server, AN_LEAF_SHA256, client_pin, 32, 13,
        0, awdl, name, nn, type, tn, LOCAL, txt, 4, &listener) == AN_OK);
    memset(txt, 0, sizeof(txt));
    CHECK(pion_apple_network_browse(ctx, type, tn, LOCAL, awdl, &browser) == AN_OK);
    CHECK(pion_apple_network_query_srv(ctx, name, nn, type, tn, LOCAL, index, awdl, &query) == AN_OK);
    int port = 0, srv_port = 0;
    int64_t endpoint_index = 0;
    for (int i = 0; i < 128 && (!port || !srv_port || !endpoint); ++i) {
        int32_t rc = pion_apple_network_next(ctx, ev, buf, sizeof(buf), 8000);
        if (rc) fprintf(stderr, "discovery next rc=%d listener=%d srv=%d endpoint=%lld awdl=%d\n",
            rc, port, srv_port, (long long)endpoint, awdl);
        CHECK(rc == AN_OK);
        if (ev[KIND] == AN_ERROR) fprintf(stderr, "discovery error %lld/%lld\n",
            (long long)ev[DOMAIN], (long long)ev[CODE]);
        CHECK(ev[KIND] != AN_ERROR);
        if (ev[SOURCE] == listener && ev[KIND] == AN_READY) port = (int)ev[PORT];
        if (ev[SOURCE] == query && ev[KIND] == AN_SRV_ADD) {
            CHECK(!index || ev[INDEX] == index);
            srv_port = (int)ev[PORT];
        }
        if (ev[SOURCE] == browser && (ev[KIND] == AN_BROWSE_ADD || ev[KIND] == AN_BROWSE_REMOVE)) {
            if (ev[KIND] == AN_BROWSE_ADD && !endpoint && (!index || ev[INDEX] == index)) {
                CHECK(ev[SIZE] == 4 && !memcmp(buf, "\x03""a=b", 4));
                endpoint = ev[RELATED];
                endpoint_index = ev[INDEX];
                int64_t lens[3];
                CHECK(pion_apple_network_endpoint_service(endpoint, buf, sizeof(buf)) == AN_OK);
                memcpy(lens, buf, sizeof(lens));
                CHECK(lens[0] == nn && lens[1] == tn && lens[2] == 6);
                CHECK(!memcmp(buf + 24, name, (size_t)nn));
                CHECK(!memcmp(buf + 24 + nn, type, (size_t)tn));
            } else CHECK(pion_apple_network_close(ev[RELATED]) == AN_OK);
        }
    }
    CHECK(port && port == srv_port && endpoint);
    if (awdl) {
        CHECK(tls(13, false, endpoint, endpoint_index, NULL, 0, ctx, client, listener) == 0);
        printf("AWDL require_interface index=%u, mTLS endpoint and SRV port=%d\n", index, port);
    }
    CHECK(pion_apple_network_close(listener) == AN_OK);
    bool removed = false;
    for (int i = 0; i < 128 && !removed; ++i) {
        int32_t rc = pion_apple_network_next(ctx, ev, buf, sizeof(buf), 8000);
        if (rc) fprintf(stderr, "discovery removal next rc=%d awdl=%d\n", rc, awdl);
        CHECK(rc == AN_OK);
        if (ev[SOURCE] == query && ev[KIND] == AN_SRV_REMOVE) {
            CHECK(ev[PORT] == port);
            removed = true;
        }
        if (ev[KIND] == AN_BROWSE_ADD || ev[KIND] == AN_BROWSE_REMOVE)
            CHECK(pion_apple_network_close(ev[RELATED]) == AN_OK);
    }
    CHECK(removed);
    CHECK(pion_apple_network_close(endpoint) == AN_OK);
    CHECK(pion_apple_network_close(ctx) == AN_OK);
    printf("Bonjour advertisement, browse TXT, endpoint Service and SRV add/remove\n");
    return 0;
}

typedef struct { int64_t ctx; int32_t rc; } Wait;
static void *wait_for_close(void *opaque) {
    Wait *w = opaque;
    int64_t ev[10];
    w->rc = pion_apple_network_next(w->ctx, ev, NULL, 0, 1000);
    return NULL;
}

static int close_race(void) {
    int woken = 0;
    for (int i = 0; i < 100; ++i) {
        int64_t ctx, replacement;
        pthread_t thread;
        CHECK(pion_apple_network_open(&ctx) == AN_OK);
        Wait w = {.ctx = ctx};
        CHECK(pthread_create(&thread, NULL, wait_for_close, &w) == 0);
        if (i & 1) {
            // Give this round a chance to enter the wait before the close.
            struct timespec delay = {0, 1000000};
            nanosleep(&delay, NULL);
        }
        CHECK(pion_apple_network_close(ctx) == AN_OK);
        CHECK(pion_apple_network_open(&replacement) == AN_OK);
        CHECK(replacement != ctx);
        CHECK(pthread_join(thread, NULL) == 0);
        CHECK(w.rc == AN_CLOSED || w.rc == AN_BAD_HANDLE);
        woken += w.rc == AN_CLOSED;
        CHECK(pion_apple_network_close(replacement) == AN_OK);
    }
    CHECK(woken > 0);
    printf("close waiter races: %d woken, %d stale generations rejected\n", woken, 100 - woken);
    return 0;
}
#endif

int32_t pion_apple_network_test(void) {
    int rc = validation();
    if (rc) return rc;
#if defined(__APPLE__) && TARGET_OS_OSX
    int64_t ctx, rsa;
    CHECK(pion_apple_network_open(&ctx) == AN_OK);
    CHECK(pion_apple_network_identity(ctx, FIXTURE(rsa), AN_RSA, &rsa) == AN_OK);
    CHECK(pion_apple_network_close(ctx) == AN_OK);
    CHECK(loopback(120, false, "127.0.0.1") == 0);
    CHECK(loopback(13, false, "::1") == 0);
    CHECK(loopback(13, true, "::1") == 0);
    int baseline = descriptors();
    for (int i = 0; i < 12; ++i) CHECK(loopback(13, false, "::1") == 0);
    CHECK(descriptors() == baseline);
    CHECK(close_race() == 0);
    CHECK(discovery(false) == 0);
    if (getenv("PION_APPLE_NETWORK_AWDL")) CHECK(discovery(true) == 0);
    printf("TLS 1.2/1.3 mutual auth, TLS -9825, 12 loopbacks FD delta 0, 100 close races\n");
#endif
    return 0;
}

#ifndef PION_APPLE_NETWORK_PION_TEST
int main(void) { return pion_apple_network_test() ? EXIT_FAILURE : EXIT_SUCCESS; }
#endif
