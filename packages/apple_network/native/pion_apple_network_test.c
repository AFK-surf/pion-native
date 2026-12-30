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
    CHECK(pion_apple_network_connect(fake, fake, AN_NO_CLIENT_AUTH, NULL, 0, 13, 0,
        "::1", 3, 443, 0, 0, &h) == AN_INVALID);
    CHECK(pion_apple_network_listen(fake, fake, AN_NO_CLIENT_AUTH, "x", 1, 13, 0, 0,
        NULL, 0, NULL, 0, NULL, 0, NULL, 0, &h) == AN_INVALID);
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
#include <Network/Network.h>
#include <Security/Security.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdbool.h>
#include <time.h>
#include <unistd.h>
#include "test_identities.h"

enum { KIND, SOURCE, RELATED, ERROR_DOMAIN, CODE, PORT, INDEX, SCOPE, FLAGS, SIZE };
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

static int tls(int version, bool reject, int client_trust, int64_t endpoint, int64_t ifindex, const char *host, int port,
               int64_t pump, int64_t client, int64_t listener) {
    int64_t dial, accepted = 0;
    const void *pin = client_trust == AN_LEAF_SHA256 ? server_pin : NULL;
    CHECK(pion_apple_network_connect(pump, client, client_trust, pin, pin ? 32 : 0, version,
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
                (long long)ev[ERROR_DOMAIN], (long long)ev[CODE], ev[SOURCE] == dial ? "client" : "server");
            CHECK(reject);
            if (ev[SOURCE] == dial) {
                CHECK(ev[ERROR_DOMAIN] == 3);
                CHECK(ev[CODE] == (client_trust == AN_SYSTEM ? errSSLBadCert : -9825));
                denied = true;
            }
        }
        if (ev[KIND] == AN_READY) {
            CHECK(!reject || client_trust == AN_LEAF_SHA256);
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

static int loopback(int version, int server_trust, int client_trust, bool reject, const char *host) {
    int64_t ctx, server, client, listener, ev[10];
    uint8_t buf[64];
    uint8_t bad[32] = {0};
    CHECK(pion_apple_network_open(&ctx) == AN_OK);
    CHECK(pion_apple_network_identity(ctx, FIXTURE(server), AN_P256, &server) == AN_OK);
    CHECK(pion_apple_network_identity(ctx, FIXTURE(client), AN_P256, &client) == AN_OK);
    const void *pin = server_trust == AN_LEAF_SHA256 ? (reject ? bad : client_pin) : NULL;
    CHECK(pion_apple_network_listen(ctx, server, server_trust, pin,
        pin ? 32 : 0, version, 0, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &listener) == AN_OK);
    CHECK(pion_apple_network_next(ctx, ev, buf, sizeof(buf), 4000) == AN_OK);
    CHECK(ev[KIND] == AN_READY && ev[SOURCE] == listener && ev[PORT] > 0);
    CHECK(tls(version, reject, client_trust, 0, 0, host, (int)ev[PORT], ctx, client, listener) == 0);
    CHECK(pion_apple_network_close(ctx) == AN_OK);
    CHECK(pion_apple_network_close(listener) == AN_BAD_HANDLE);
    return 0;
}

static int no_client_auth(const char *host, const void *address, size_t address_len) {
    int64_t ctx, server, listener, ev[10];
    uint8_t buf[128];
    static const char request[] = "POST /Discover HTTP/1.1\r\nContent-Length: 0\r\n\r\n";
    static const char response[] = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
    CHECK(pion_apple_network_open(&ctx) == AN_OK);
    CHECK(pion_apple_network_identity(ctx, FIXTURE(server), AN_P256, &server) == AN_OK);
    CHECK(pion_apple_network_listen(ctx, server, AN_NO_CLIENT_AUTH, NULL, 0, 13, 0, 0,
        NULL, 0, NULL, 0, NULL, 0, NULL, 0, &listener) == AN_OK);
    CHECK(pion_apple_network_next(ctx, ev, buf, sizeof(buf), 4000) == AN_OK);
    CHECK(ev[KIND] == AN_READY && ev[SOURCE] == listener && ev[PORT] > 0);

    dispatch_queue_t queue = dispatch_queue_create("pion.apple_network.test.client", DISPATCH_QUEUE_SERIAL);
    nw_parameters_t params = nw_parameters_create_secure_tcp(^(nw_protocol_options_t options) {
        sec_protocol_options_t tls = nw_tls_copy_sec_protocol_options(options);
        // The test client deliberately has no local identity.
        sec_protocol_options_set_verify_block(tls, ^(sec_protocol_metadata_t metadata,
            sec_trust_t trust, sec_protocol_verify_complete_t complete) {
            (void)metadata;
            (void)trust;
            complete(true);
        }, queue);
        sec_release(tls);
    }, NW_PARAMETERS_DEFAULT_CONFIGURATION);
    CHECK(params);
    char service[6];
    snprintf(service, sizeof(service), "%u", (unsigned)ev[PORT]);
    nw_endpoint_t endpoint = nw_endpoint_create_host(host, service);
    CHECK(endpoint);
    nw_connection_t client = nw_connection_create(endpoint, params);
    nw_release(endpoint);
    nw_release(params);
    CHECK(client);

    dispatch_semaphore_t cancelled = dispatch_semaphore_create(0);
    nw_connection_set_queue(client, queue);
    nw_connection_set_state_changed_handler(client, ^(nw_connection_state_t state, nw_error_t err) {
        if (state == nw_connection_state_failed)
            fprintf(stderr, "anonymous TLS client failed: %d/%d\n",
                nw_error_get_error_domain(err), nw_error_get_error_code(err));
        if (state == nw_connection_state_cancelled) dispatch_semaphore_signal(cancelled);
    });
    nw_connection_start(client);
    dispatch_data_t bytes = dispatch_data_create(request, sizeof(request) - 1, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    nw_connection_send(client, bytes, NW_CONNECTION_DEFAULT_MESSAGE_CONTEXT, true, ^(nw_error_t err) {
        if (err) fprintf(stderr, "anonymous TLS request send failed: %d\n", nw_error_get_error_code(err));
    });
    dispatch_release(bytes);

    CHECK(pion_apple_network_next(ctx, ev, buf, sizeof(buf), 4000) == AN_OK);
    CHECK(ev[KIND] == AN_ACCEPTED && ev[SOURCE] == listener);
    int64_t accepted = ev[RELATED];
    CHECK(pion_apple_network_next(ctx, ev, buf, sizeof(buf), 4000) == AN_OK);
    CHECK(ev[KIND] == AN_READY && ev[SOURCE] == accepted && ev[PORT] > 0 && ev[FLAGS] == 0x304);
    CHECK(ev[SIZE] == (int64_t)address_len && !memcmp(buf, address, address_len));
    size_t received = 0;
    while (received < sizeof(request) - 1) {
        CHECK(pion_apple_network_read(accepted, (int)(sizeof(request) - 1 - received)) == AN_OK);
        CHECK(pion_apple_network_next(ctx, ev, buf, sizeof(buf), 4000) == AN_OK);
        CHECK(ev[KIND] == AN_READ && ev[SOURCE] == accepted && ev[SIZE] > 0);
        CHECK((size_t)ev[SIZE] <= sizeof(request) - 1 - received);
        CHECK(!memcmp(buf, request + received, (size_t)ev[SIZE]));
        received += (size_t)ev[SIZE];
    }
    dispatch_semaphore_t replied = dispatch_semaphore_create(0);
    __block bool response_ok = false;
    nw_connection_receive(client, sizeof(response) - 1, sizeof(response) - 1,
        ^(dispatch_data_t content, nw_content_context_t context, bool complete, nw_error_t err) {
            (void)context;
            (void)complete;
            if (!err && content) {
                const void *data;
                size_t size;
                dispatch_data_t mapped = dispatch_data_create_map(content, &data, &size);
                response_ok = size == sizeof(response) - 1 && !memcmp(data, response, size);
                dispatch_release(mapped);
            }
            dispatch_semaphore_signal(replied);
        });
    CHECK(pion_apple_network_write(accepted, response, sizeof(response) - 1, 0) == AN_OK);
    CHECK(pion_apple_network_next(ctx, ev, buf, sizeof(buf), 4000) == AN_OK);
    CHECK(ev[KIND] == AN_WRITTEN && ev[SOURCE] == accepted);
    CHECK(dispatch_semaphore_wait(replied, dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC)) == 0);
    CHECK(response_ok);
    // Force-cancel tears down the client socket before the FD delta check, matching close_slot.
    nw_connection_force_cancel(client);
    CHECK(dispatch_semaphore_wait(cancelled, dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC)) == 0);
    // The cancelled handler signals before it has returned to Network.framework.
    dispatch_sync(queue, ^{});
    nw_release(client);
    dispatch_release(replied);
    dispatch_release(cancelled);
    dispatch_release(queue);
    CHECK(pion_apple_network_close(ctx) == AN_OK);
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
            (long long)ev[ERROR_DOMAIN], (long long)ev[CODE]);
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
        CHECK(tls(13, false, AN_LEAF_SHA256, endpoint, endpoint_index, NULL, 0, ctx, client, listener) == 0);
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
    CHECK(loopback(120, AN_LEAF_SHA256, AN_LEAF_SHA256, false, "127.0.0.1") == 0);
    CHECK(loopback(13, AN_LEAF_SHA256, AN_LEAF_SHA256, false, "::1") == 0);
    CHECK(loopback(13, AN_LEAF_SHA256, AN_LEAF_SHA256, true, "::1") == 0);
    CHECK(loopback(13, AN_ANY_CERTIFICATE, AN_ANY_CERTIFICATE, false, "::1") == 0);
    CHECK(loopback(13, AN_ANY_CERTIFICATE, AN_SYSTEM, true, "::1") == 0);
    int baseline = descriptors();
    for (int i = 0; i < 12; ++i) CHECK(loopback(13, AN_LEAF_SHA256, AN_LEAF_SHA256, false, "::1") == 0);
    CHECK(descriptors() == baseline);
    const uint8_t ipv4[] = {127, 0, 0, 1};
    int nca_baseline = descriptors();
    for (int i = 0; i < 6; ++i) {
        CHECK(no_client_auth("127.0.0.1", ipv4, sizeof(ipv4)) == 0);
        CHECK(no_client_auth("::1", &in6addr_loopback, sizeof(in6addr_loopback)) == 0);
    }
    int nca_final = descriptors();
    if (nca_final != nca_baseline)
        fprintf(stderr, "certificate-free TLS descriptors: before=%d after=%d\n", nca_baseline, nca_final);
    CHECK(nca_final == nca_baseline);
    puts("12 certificate-free TLS 1.3 /Discover round trips, IPv4/IPv6 Ready payloads, FD delta 0");
    CHECK(close_race() == 0);
    CHECK(discovery(false) == 0);
    if (getenv("PION_APPLE_NETWORK_AWDL")) CHECK(discovery(true) == 0);
    printf("TLS 1.2/1.3 mutual auth, any certificate and pin modes, system trust and pin rejection, 12 loopbacks FD delta 0, 100 close races\n");
#endif
    return 0;
}

#ifndef PION_APPLE_NETWORK_PION_TEST
int main(void) { return pion_apple_network_test() ? EXIT_FAILURE : EXIT_SUCCESS; }
#endif
