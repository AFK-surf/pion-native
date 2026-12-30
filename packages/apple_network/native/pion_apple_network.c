#include "pion_apple_network.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(__APPLE__) && TARGET_OS_OSX
#include <arpa/inet.h>
#include <CommonCrypto/CommonDigest.h>
#include <CoreFoundation/CoreFoundation.h>
#include <Network/Network.h>
#include <Security/Security.h>
#include <dlfcn.h>
#include <dns_sd.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

extern void *objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void *);
static void pop_pool(void **pool) { objc_autoreleasePoolPop(*pool); }
#define POOL void *pool __attribute__((cleanup(pop_pool))) = objc_autoreleasePoolPush()
#else
#define POOL ((void)0)
#endif

static bool handle_ok(int64_t h) { return h > UINT16_MAX && (h & UINT16_MAX) != 0; }
static bool boolean(int32_t n) { return n == 0 || n == 1; }
static bool bytes_ok(const void *p, int64_t n, int64_t max) {
    return n >= 0 && n <= max && (n == 0 || p);
}
static bool text_ok(const char *p, int64_t n, int64_t max) {
    if (!bytes_ok(p, n, max)) return false;
    const uint8_t *text = (const uint8_t *)p;
    for (int64_t i = 0; i < n;) {
        uint32_t scalar = text[i++];
        if (!scalar) return false;
        if (scalar < 0x80) continue;
        unsigned tail;
        uint32_t minimum;
        if (scalar >= 0xc2 && scalar <= 0xdf) {
            scalar &= 0x1f;
            tail = 1;
            minimum = 0x80;
        } else if (scalar >= 0xe0 && scalar <= 0xef) {
            scalar &= 0x0f;
            tail = 2;
            minimum = 0x800;
        } else if (scalar >= 0xf0 && scalar <= 0xf4) {
            scalar &= 0x07;
            tail = 3;
            minimum = 0x10000;
        } else return false;
        if (tail > n - i) return false;
        while (tail--) {
            uint8_t byte = text[i++];
            if ((byte & 0xc0) != 0x80) return false;
            scalar = (scalar << 6) | (byte & 0x3f);
        }
        if (scalar < minimum || scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff)) return false;
    }
    return true;
}
static bool tls_ok(AN_TLS) {
    return handle_ok(identity) && (min_tls == 12 || min_tls == 13 || min_tls == 120) &&
        trust >= AN_SYSTEM && trust <= AN_NO_CLIENT_AUTH &&
        bytes_ok(pin, pin_len, 32) && pin_len == (trust == AN_LEAF_SHA256 ? 32 : 0);
}
static bool type_ok(AN_TEXT(type)) {
    if (type_len < 7 || !text_ok(type, type_len, 21) || type[0] != '_') return false;
    const char *suffix = type + type_len - 5;
    if (memcmp(suffix, "._tcp", 5) && memcmp(suffix, "._udp", 5)) return false;
    for (const char *p = type + 1; p < suffix; ++p) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '-')) return false;
    }
    return true;
}
static bool service_ok(AN_SERVICE) {
    return name_len > 0 && text_ok(name, name_len, 63) && type_ok(type, type_len) &&
        domain_len > 0 && text_ok(domain, domain_len, 253);
}
static bool txt_ok(AN_BYTES(txt)) {
    if (!bytes_ok(txt, txt_len, UINT16_MAX)) return false;
    const uint8_t *p = txt;
    for (int64_t i = 0; i < txt_len;) {
        i += 1 + p[i];
        if (i > txt_len) return false;
    }
    return true;
}
static bool interface_ok(int64_t n) { return n >= 0 && n <= UINT32_MAX; }

#if defined(__APPLE__) && TARGET_OS_OSX
enum {
    SLOT_COUNT = 1024, OBJECT_LIMIT = 128, EVENT_LIMIT = 256,
    BYTE_LIMIT = 4 * 1024 * 1024, DOMAIN_BRIDGE = 0, DOMAIN_DNS = 4
};
typedef enum { FREE, CONTEXT, IDENTITY, LISTENER, CONNECTION, BROWSER, ENDPOINT, QUERY } Kind;

// The event ABI is ten little-endian 64-bit words on supported macOS hosts.
typedef pion_apple_network_event Event;
_Static_assert(sizeof(Event) == AN_EVENT_BYTES, "event ABI");

typedef struct Node {
    struct Node *next;
    Event event;
    bool reserved;
} Node;

typedef struct {
    dispatch_queue_t queue;
    Node *head, *tail;
    size_t events, bytes, sending, objects;
    bool waiting;
    uint64_t wake;
} Context;

typedef struct {
    uint64_t generation;
    Kind kind;
    bool closing, cancelling, forced, stopped, failed, had_tls_error, ready;
    bool reading, writing, receiving, sending, final, eof, allow_no_peer_cert;
    int64_t owner, parent;
    Context *ctx;
    Node error, tls_error, cancelled;
    union {
        nw_listener_t listener;
        nw_connection_t connection;
        nw_browser_t browser;
        nw_endpoint_t endpoint;
        sec_identity_t identity;
        DNSServiceRef query;
    } nw;
    nw_interface_t interface;
} Slot;

// This mutex protects slot identity, context queues and operation state.
// Every asynchronous operation looks its slot up again by generation. Close
// keeps the slot occupied through the platform's terminal callbacks and queue drain.
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static Slot slots[SLOT_COUNT];

static int64_t id_of(const Slot *s) {
    return (int64_t)((s->generation << 16) | (uint64_t)(s - slots + 1));
}
static Slot *lookup(int64_t id) {
    uint64_t i = (uint64_t)id & UINT16_MAX;
    if (!i || i > SLOT_COUNT) return NULL;
    Slot *s = &slots[i - 1];
    return s->kind != FREE && id_of(s) == id ? s : NULL;
}
static Slot *live(int64_t id, Kind kind) {
    Slot *s = lookup(id);
    return s && s->kind == kind && !s->closing ? s : NULL;
}
static Slot *allocate(Kind kind, Slot *owner) {
    if (owner && owner->ctx->objects == OBJECT_LIMIT) return NULL;
    for (size_t i = 0; i < SLOT_COUNT; ++i) {
        Slot *s = &slots[i];
        if (s->kind != FREE || s->generation == (UINT64_C(1) << 47) - 1) continue;
        uint64_t gen = s->generation + 1;
        *s = (Slot){.generation = gen, .kind = kind};
        if (owner) {
            s->owner = id_of(owner);
            s->ctx = owner->ctx;
            ++s->ctx->objects;
        }
        return s;
    }
    return NULL;
}
static void retire(Slot *s) {
    if (s->owner) --s->ctx->objects;
    s->kind = FREE;
    pthread_cond_broadcast(&changed);
}
static void discard_endpoint(Slot *s) {
    nw_release(s->nw.endpoint);
    if (s->interface) nw_release(s->interface);
    retire(s);
}
static bool publishes(const Slot *s) {
    Slot *owner = lookup(s->owner);
    return !s->closing && owner && !owner->closing;
}
static void append(Context *c, Node *n) {
    n->next = NULL;
    if (c->tail) c->tail->next = n;
    else c->head = n;
    c->tail = n;
    pthread_cond_broadcast(&changed);
}
static Event event_for(Slot *s, int kind) {
    return (Event){.kind = kind, .object = id_of(s)};
}
static void stop_locked(Slot *, bool);
static bool emit(Slot *s, Event ev, const void *bytes, size_t len) {
    Context *c = s->ctx;
    if (!publishes(s) || s->cancelling) return false;
    Node *n = NULL;
    if (c->events < EVENT_LIMIT && len <= BYTE_LIMIT - c->bytes)
        n = malloc(sizeof(*n) + len);
    if (!n) {
        if (!s->failed) {
            s->failed = true;
            s->error = (Node){.event = event_for(s, AN_ERROR), .reserved = true};
            s->error.event.code = AN_LIMIT;
            append(c, &s->error);
        }
        stop_locked(s, true);
        return false;
    }
    ev.size = (int64_t)len;
    *n = (Node){.event = ev};
    if (len) memcpy(n + 1, bytes, len);
    ++c->events;
    c->bytes += len;
    append(c, n);
    return true;
}
static void failure(Slot *s, int domain, int code) {
    if (!publishes(s)) return;
    Node *node = &s->error;
    if (domain == nw_error_domain_tls) {
        if (s->had_tls_error) return;
        s->had_tls_error = true;
        node = &s->tls_error;
    } else if (s->failed) return;
    s->failed = true;
    *node = (Node){.event = event_for(s, AN_ERROR), .reserved = true};
    node->event.domain = domain;
    node->event.code = code;
    append(s->ctx, node);
}
static void network_error(Slot *s, nw_error_t e) {
    if (!e || s->stopped) return;
    nw_error_domain_t domain = nw_error_get_error_domain(e);
    if (!s->cancelling || domain == nw_error_domain_tls)
        failure(s, domain, nw_error_get_error_code(e));
}
static void stopped(Slot *s) {
    if (s->stopped) return;
    s->stopped = true;
    if (publishes(s)) {
        s->cancelled = (Node){.event = event_for(s, AN_CANCELLED), .reserved = true};
        append(s->ctx, &s->cancelled);
    }
    pthread_cond_broadcast(&changed);
}
static void stop_locked(Slot *s, bool force) {
    if (s->stopped || (s->cancelling && !(force && s->kind == CONNECTION && !s->forced))) return;
    s->cancelling = true;
    s->forced = force;
    if (s->kind == CONNECTION) {
        if (force) nw_connection_force_cancel(s->nw.connection);
        else nw_connection_cancel(s->nw.connection);
    } else if (s->kind == LISTENER) nw_listener_cancel(s->nw.listener);
    else if (s->kind == BROWSER) nw_browser_cancel(s->nw.browser);
    else if (s->kind == QUERY) {
        int64_t id = id_of(s);
        DNSServiceRef ref = s->nw.query;
        dispatch_async(s->ctx->queue, ^{
            POOL;
            DNSServiceRefDeallocate(ref);
            pthread_mutex_lock(&lock);
            Slot *current = lookup(id);
            stopped(current);
            pthread_mutex_unlock(&lock);
        });
    } else stopped(s);
}
static void release_node(Context *c, Node *n) {
    if (n->reserved) return;
    --c->events;
    c->bytes -= (size_t)n->event.size;
    free(n);
}
static void purge(Slot *s) {
    Context *c = s->ctx;
    Node **link = &c->head;
    c->tail = NULL;
    while (*link) {
        Node *n = *link;
        if (n->event.object != id_of(s)) {
            c->tail = n;
            link = &n->next;
            continue;
        }
        *link = n->next;
        Slot *related = lookup(n->event.related);
        if (related && related->kind == ENDPOINT) discard_endpoint(related);
        release_node(c, n);
    }
}
// Called with lock held, including on return. No callback waits for this close.
static void close_slot(Slot *s) {
    int64_t id = id_of(s);
    if (s->closing) {
        while (lookup(id)) pthread_cond_wait(&changed, &lock);
        return;
    }
    s->closing = true;
    Context *c = s->ctx;
    ++c->wake;
    pthread_cond_broadcast(&changed);
    if (s->kind == CONTEXT) {
        while (c->waiting) pthread_cond_wait(&changed, &lock);
        for (size_t i = 0; i < SLOT_COUNT; ++i)
            if (slots[i].kind != FREE && slots[i].owner == id) close_slot(&slots[i]);
        dispatch_release(c->queue);
        free(c);
    } else {
        purge(s);
        if (s->kind == ENDPOINT) {
            discard_endpoint(s);
            return;
        }
        if (s->kind == IDENTITY) sec_release(s->nw.identity);
        else {
            stop_locked(s, true);
            while (!s->stopped || s->receiving || s->sending)
                pthread_cond_wait(&changed, &lock);
            pthread_mutex_unlock(&lock);
            dispatch_sync(c->queue, ^{ POOL; });
            if (s->kind == LISTENER) nw_release(s->nw.listener);
            if (s->kind == BROWSER) nw_release(s->nw.browser);
            if (s->kind == CONNECTION) nw_release(s->nw.connection);
            pthread_mutex_lock(&lock);
        }
        // Only accepted connections whose events have not reached the caller belong to the listener.
        if (s->kind == LISTENER)
            for (size_t i = 0; i < SLOT_COUNT; ++i)
                if (slots[i].kind != FREE && slots[i].parent == id) close_slot(&slots[i]);
    }
    retire(s);
}

static void copy_text(char *out, const char *p, size_t n) {
    if (n) memcpy(out, p, n);
    out[n] = '\0';
}
static int32_t result(Slot *s, void *out) {
    if (!s) return AN_LIMIT;
    int64_t id = id_of(s);
    memcpy(out, &id, sizeof(id));
    return AN_OK;
}
static bool fingerprint(SecCertificateRef cert, uint8_t out[32]) {
    CFDataRef der = cert ? SecCertificateCopyData(cert) : NULL;
    if (!der) return false;
    CFIndex len = CFDataGetLength(der);
    bool ok = len > 0 && len <= UINT32_MAX;
    if (ok) CC_SHA256(CFDataGetBytePtr(der), (CC_LONG)len, out);
    CFRelease(der);
    return ok;
}
typedef struct { uint8_t bytes[32]; } Pin;
static nw_parameters_t parameters(sec_identity_t identity, bool server, int trust, const void *pin,
                                  int min_tls, bool peer, dispatch_queue_t queue) {
    bool allow_no_peer_cert = server && trust == AN_NO_CLIENT_AUTH;
    Pin expected = {0};
    if (trust == AN_LEAF_SHA256) memcpy(expected.bytes, pin, sizeof(expected.bytes));
    nw_parameters_t p = nw_parameters_create_secure_tcp(^(nw_protocol_options_t options) {
        POOL;
        sec_protocol_options_t tls = nw_tls_copy_sec_protocol_options(options);
        sec_protocol_options_set_min_tls_protocol_version(tls, min_tls != 13 ?
            tls_protocol_version_TLSv12 : tls_protocol_version_TLSv13);
        if (min_tls == 120) sec_protocol_options_set_max_tls_protocol_version(tls, tls_protocol_version_TLSv12);
        sec_protocol_options_set_local_identity(tls, identity);
        sec_protocol_options_set_peer_authentication_required(tls, !allow_no_peer_cert);
        sec_protocol_options_set_verify_block(tls, ^(sec_protocol_metadata_t metadata,
            sec_trust_t trust_object, sec_protocol_verify_complete_t complete) {
            POOL;
            (void)metadata;
            if (allow_no_peer_cert) {
                complete(true);
                return;
            }
            SecTrustRef ref = sec_trust_copy_ref(trust_object);
            CFArrayRef chain = ref ? SecTrustCopyCertificateChain(ref) : NULL;
            SecCertificateRef leaf = chain && CFArrayGetCount(chain) ?
                (SecCertificateRef)CFArrayGetValueAtIndex(chain, 0) : NULL;
            bool ok = false;
            if (leaf && trust == AN_SYSTEM) {
                // A listener validates client authentication. A client retains
                // Network.framework's SSL hostname policy for its destination.
                if (server) {
                    SecPolicyRef policy = SecPolicyCreateSSL(false, NULL);
                    ok = policy && SecTrustSetPolicies(ref, policy) == errSecSuccess;
                    if (policy) CFRelease(policy);
                } else ok = true;
                ok = ok && SecTrustEvaluateWithError(ref, NULL);
            } else if (leaf && trust == AN_ANY_CERTIFICATE) ok = true;
            else if (leaf) {
                uint8_t actual[32];
                ok = fingerprint(leaf, actual) &&
                    timingsafe_bcmp(actual, expected.bytes, sizeof(actual)) == 0;
            }
            if (chain) CFRelease(chain);
            if (ref) CFRelease(ref);
            complete(ok);
        }, queue);
        sec_release(tls);
    }, NW_PARAMETERS_DEFAULT_CONFIGURATION);
    if (p) nw_parameters_set_include_peer_to_peer(p, peer);
    return p;
}

static void connection_ready(Slot *s) {
    Event ev = event_for(s, AN_READY);
    // Optional SHA-256 of the DER leaf, followed by the network-order remote address.
    uint8_t data[48] = {0};
    nw_connection_t conn = s->nw.connection;
    nw_protocol_definition_t def = nw_protocol_copy_tls_definition();
    nw_protocol_metadata_t meta = nw_connection_copy_protocol_metadata(conn, def);
    nw_release(def);
    sec_protocol_metadata_t tls = meta ? nw_tls_copy_sec_protocol_metadata(meta) : NULL;
    __block bool first = true, has_leaf = false;
    uint8_t *hash = data;
    if (tls) {
        ev.flags = sec_protocol_metadata_get_negotiated_tls_protocol_version(tls);
        sec_protocol_metadata_access_peer_certificate_chain(tls, ^(sec_certificate_t certificate) {
            POOL;
            if (!first) return;
            first = false;
            SecCertificateRef cert = sec_certificate_copy_ref(certificate);
            has_leaf = fingerprint(cert, hash);
            if (cert) CFRelease(cert);
        });
        sec_release(tls);
    }
    if (meta) nw_release(meta);
    nw_path_t path = nw_connection_copy_current_path(conn);
    nw_endpoint_t remote = path ? nw_path_copy_effective_remote_endpoint(path) : NULL;
    if (!remote) remote = nw_connection_copy_endpoint(conn);
    if (path) {
        __block uint32_t index = 0;
        nw_path_enumerate_interfaces(path, ^bool(nw_interface_t interface) {
            POOL;
            index = nw_interface_get_index(interface);
            return false;
        });
        ev.interface_index = index;
        nw_release(path);
    }
    size_t prefix = has_leaf ? 32 : 0;
    size_t length = prefix;
    const struct sockaddr *addr = remote ? nw_endpoint_get_address(remote) : NULL;
    if (addr && addr->sa_family == AF_INET6) {
        const struct sockaddr_in6 *a = (const struct sockaddr_in6 *)addr;
        ev.scope = a->sin6_scope_id;
        ev.port = ntohs(a->sin6_port);
        memcpy(data + length, &a->sin6_addr, 16);
        length += 16;
    } else if (addr && addr->sa_family == AF_INET) {
        const struct sockaddr_in *a = (const struct sockaddr_in *)addr;
        ev.port = ntohs(a->sin_port);
        memcpy(data + length, &a->sin_addr, 4);
        length += 4;
    }
    if (remote) nw_release(remote);
    if ((!has_leaf && !s->allow_no_peer_cert) || length == prefix) {
        failure(s, DOMAIN_BRIDGE, AN_NATIVE);
        stop_locked(s, true);
        return;
    }
    s->ready = emit(s, ev, data, length);
}
static void start_connection(Slot *s) {
    int64_t id = id_of(s);
    nw_connection_t conn = s->nw.connection;
    nw_connection_set_queue(conn, s->ctx->queue);
    nw_connection_set_state_changed_handler(conn, ^(nw_connection_state_t state, nw_error_t err) {
        POOL;
        pthread_mutex_lock(&lock);
        Slot *current = lookup(id);
        if (current) {
            if (state == nw_connection_state_cancelled) stopped(current);
            if (state == nw_connection_state_failed ||
                (err && nw_error_get_error_domain(err) == nw_error_domain_tls)) network_error(current, err);
            if (state == nw_connection_state_ready && !current->ready &&
                !current->cancelling && publishes(current)) connection_ready(current);
        }
        pthread_mutex_unlock(&lock);
    });
    nw_connection_start(conn);
}

// An explicit interface from a browse endpoint can be passed straight to Network.framework.
// For a numeric IPv6 destination, bind a source address on the requested interface and
// construct a scoped sockaddr as well. A scope on the destination alone does not bind.
static nw_endpoint_t host_endpoint(nw_parameters_t p, const char *host, int port, uint32_t index) {
    struct sockaddr_in6 dst = {.sin6_len = sizeof(dst), .sin6_family = AF_INET6,
                               .sin6_port = htons((uint16_t)port)};
    char literal[INET6_ADDRSTRLEN] = {0};
    const char *zone = strchr(host, '%');
    size_t len = zone ? (size_t)(zone - host) : strlen(host);
    bool ipv6 = false;
    if (len < sizeof(literal)) {
        memcpy(literal, host, len);
        ipv6 = inet_pton(AF_INET6, literal, &dst.sin6_addr) == 1;
    }
    if (zone) {
        uint32_t scoped = if_nametoindex(zone + 1);
        if (!scoped) {
            char *end;
            unsigned long n = strtoul(zone + 1, &end, 10);
            if (end == zone + 1 || *end || n > UINT32_MAX) return NULL;
            scoped = (uint32_t)n;
        }
        if (!ipv6 || !scoped || (index && index != scoped)) return NULL;
        index = scoped;
    }
    if (index) {
        if (!ipv6 || !IN6_IS_ADDR_LINKLOCAL(&dst.sin6_addr)) return NULL;
        struct ifaddrs *addresses;
        if (getifaddrs(&addresses)) return NULL;
        nw_endpoint_t local = NULL;
        for (struct ifaddrs *a = addresses; a; a = a->ifa_next) {
            if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET6 ||
                if_nametoindex(a->ifa_name) != index) continue;
            struct sockaddr_in6 src = *(const struct sockaddr_in6 *)a->ifa_addr;
            if (!IN6_IS_ADDR_LINKLOCAL(&src.sin6_addr)) continue;
            src.sin6_scope_id = index;
            src.sin6_port = 0;
            local = nw_endpoint_create_address((const struct sockaddr *)&src);
            break;
        }
        freeifaddrs(addresses);
        if (!local) return NULL;
        nw_parameters_set_local_endpoint(p, local);
        nw_release(local);
        dst.sin6_scope_id = index;
        return nw_endpoint_create_address((const struct sockaddr *)&dst);
    }
    char service[6];
    snprintf(service, sizeof(service), "%u", (unsigned)port);
    return nw_endpoint_create_host(host, service);
}

static void browse_endpoint(Slot *s, nw_browse_result_t info, bool add) {
    nw_endpoint_t endpoint = nw_browse_result_copy_endpoint(info);
    if (!endpoint) return;
    nw_txt_record_t txt = nw_browse_result_copy_txt_record_object(info);
    void (^deliver)(nw_interface_t) = ^(nw_interface_t interface) {
        POOL;
        if (s->cancelling) return;
        Slot *entry = allocate(ENDPOINT, lookup(s->owner));
        if (!entry) {
            failure(s, DOMAIN_BRIDGE, AN_LIMIT);
            stop_locked(s, true);
            return;
        }
        nw_retain(endpoint);
        entry->nw.endpoint = endpoint;
        entry->interface = interface;
        if (interface) nw_retain(interface);
        Event ev = event_for(s, add ? AN_BROWSE_ADD : AN_BROWSE_REMOVE);
        ev.related = id_of(entry);
        ev.interface_index = interface ? nw_interface_get_index(interface) : 0;
        __block bool emitted = false, accessed = false;
        if (txt) nw_txt_record_access_bytes(txt, ^bool(const uint8_t *bytes, size_t len) {
            POOL;
            accessed = true;
            emitted = emit(s, ev, bytes, len);
            return true;
        });
        if (!accessed) emitted = emit(s, ev, NULL, 0);
        if (!emitted) discard_endpoint(entry);
    };
    __block bool has_interface = false;
    nw_browse_result_enumerate_interfaces(info, ^bool(nw_interface_t interface) {
        POOL;
        has_interface = true;
        deliver(interface);
        return !s->cancelling;
    });
    if (!has_interface) deliver(NULL);
    if (txt) nw_release(txt);
    nw_release(endpoint);
}

static void DNSSD_API srv_result(DNSServiceRef ref, DNSServiceFlags flags, uint32_t index,
    DNSServiceErrorType error, const char *name, uint16_t type, uint16_t rrclass,
    uint16_t len, const void *data, uint32_t ttl, void *context) {
    POOL;
    (void)ref;
    (void)name;
    (void)ttl;
    pthread_mutex_lock(&lock);
    Slot *s = lookup((int64_t)(uintptr_t)context);
    if (s && publishes(s) && !s->cancelling) {
        if (error) {
            failure(s, DOMAIN_DNS, error);
            stop_locked(s, true);
        } else if (type == kDNSServiceType_SRV && rrclass == kDNSServiceClass_IN && len >= 7 && data) {
            const uint8_t *record = data;
            Event ev = event_for(s, flags & kDNSServiceFlagsAdd ? AN_SRV_ADD : AN_SRV_REMOVE);
            ev.port = (record[4] << 8) | record[5];
            ev.interface_index = index;
            ev.flags = !!(flags & kDNSServiceFlagsMoreComing);
            emit(s, ev, data, len);
        }
    }
    pthread_mutex_unlock(&lock);
}
#endif

int32_t pion_apple_network_supported(void) {
    POOL;
#if defined(__APPLE__) && TARGET_OS_OSX
    return 1;
#else
    return 0;
#endif
}
int32_t pion_apple_network_open(void *out) {
    POOL;
    if (!out) return AN_INVALID;
#if defined(__APPLE__) && TARGET_OS_OSX
    Context *c = calloc(1, sizeof(*c));
    if (!c) return AN_LIMIT;
    c->queue = dispatch_queue_create("org.pion.apple-network", DISPATCH_QUEUE_SERIAL);
    if (!c->queue) {
        free(c);
        return AN_LIMIT;
    }
    pthread_mutex_lock(&lock);
    Slot *s = allocate(CONTEXT, NULL);
    if (s) s->ctx = c;
    int32_t rc = result(s, out);
    pthread_mutex_unlock(&lock);
    if (rc) {
        dispatch_release(c->queue);
        free(c);
    }
    return rc;
#else
    return AN_UNSUPPORTED;
#endif
}

int32_t pion_apple_network_identity(int64_t ctx, AN_BYTES(cert), AN_BYTES(key), int32_t kind, void *out) {
    POOL;
    if (!handle_ok(ctx) || !out || !bytes_ok(cert, cert_len, 65536) || cert_len == 0 ||
        !bytes_ok(key, key_len, 65536) || key_len == 0 ||
        (kind != AN_P256 && kind != AN_RSA) ||
        (kind == AN_P256 && (key_len != 97 || *(const uint8_t *)key != 4))) return AN_INVALID;
#if defined(__APPLE__) && TARGET_OS_OSX
    // Older SDKs omit the declaration even when Security.framework exports it.
    typedef SecIdentityRef (*pion_sec_identity_create_fn)(CFAllocatorRef, SecCertificateRef, SecKeyRef);
    pion_sec_identity_create_fn create_identity =
        (pion_sec_identity_create_fn)dlsym(RTLD_DEFAULT, "SecIdentityCreate");
    if (!create_identity) return AN_UNSUPPORTED;

    CFDataRef der = CFDataCreate(NULL, cert, cert_len);
    CFDataRef raw = CFDataCreate(NULL, key, key_len);
    if (!der || !raw) {
        if (der) CFRelease(der);
        if (raw) CFRelease(raw);
        return AN_LIMIT;
    }
    const void *keys[] = {kSecAttrKeyType, kSecAttrKeyClass, kSecAttrIsPermanent};
    const void *values[] = {kind == AN_P256 ? kSecAttrKeyTypeECSECPrimeRandom : kSecAttrKeyTypeRSA,
                            kSecAttrKeyClassPrivate, kCFBooleanFalse};
    CFDictionaryRef attrs = CFDictionaryCreate(NULL, keys, values, 3, NULL, NULL);
    SecCertificateRef certificate = SecCertificateCreateWithData(NULL, der);
    SecKeyRef private_key = attrs ? SecKeyCreateWithData(raw, attrs, NULL) : NULL;
    SecIdentityRef identity = private_key && certificate ? create_identity(NULL, certificate, private_key) : NULL;
    sec_identity_t native = identity ? sec_identity_create(identity) : NULL;
    if (identity) CFRelease(identity);
    if (private_key) CFRelease(private_key);
    if (certificate) CFRelease(certificate);
    if (attrs) CFRelease(attrs);
    CFRelease(raw);
    CFRelease(der);
    if (!native) return AN_NATIVE;
    pthread_mutex_lock(&lock);
    Slot *owner = live(ctx, CONTEXT);
    Slot *s = owner ? allocate(IDENTITY, owner) : NULL;
    if (s) s->nw.identity = native;
    int32_t rc = owner ? result(s, out) : AN_BAD_HANDLE;
    pthread_mutex_unlock(&lock);
    if (rc) sec_release(native);
    return rc;
#else
    return AN_UNSUPPORTED;
#endif
}

int32_t pion_apple_network_listen(int64_t ctx, AN_TLS, int32_t port, int32_t peer,
                                  AN_SERVICE, AN_BYTES(txt), void *out) {
    POOL;
    bool advertisement = name_len || type_len || domain_len || txt_len;
    if (!handle_ok(ctx) || !out || !tls_ok(identity, trust, pin, pin_len, min_tls) ||
        port < 0 || port > UINT16_MAX || !boolean(peer) || !txt_ok(txt, txt_len) ||
        (advertisement && (!service_ok(name, name_len, type, type_len, domain, domain_len) ||
                           memcmp(type + type_len - 5, "._tcp", 5)))) return AN_INVALID;
#if defined(__APPLE__) && TARGET_OS_OSX
    pthread_mutex_lock(&lock);
    Slot *owner = live(ctx, CONTEXT), *id = live(identity, IDENTITY);
    if (!owner || !id || id->owner != ctx) {
        pthread_mutex_unlock(&lock);
        return AN_BAD_HANDLE;
    }
    nw_parameters_t p = parameters(id->nw.identity, true, trust, pin, min_tls, peer, owner->ctx->queue);
    char service[6];
    snprintf(service, sizeof(service), "%u", (unsigned)port);
    nw_endpoint_t local = nw_endpoint_create_host("::", service);
    if (p) {
        nw_parameters_set_reuse_local_address(p, true);
        if (local) nw_parameters_set_local_endpoint(p, local);
    }
    nw_listener_t listener = p && local ? nw_listener_create(p) : NULL;
    if (local) nw_release(local);
    if (p) nw_release(p);
    if (listener && advertisement) {
        char n[64], t[23], d[254];
        copy_text(n, name, (size_t)name_len);
        copy_text(t, type, (size_t)type_len);
        copy_text(d, domain, (size_t)domain_len);
        nw_advertise_descriptor_t ad = nw_advertise_descriptor_create_bonjour_service(n, t, d);
        if (ad) {
            uint8_t *copy = txt_len ? malloc((size_t)txt_len) : NULL;
            if (txt_len && !copy) {
                nw_release(listener);
                listener = NULL;
            } else {
                if (copy) {
                    memcpy(copy, txt, (size_t)txt_len);
                    nw_advertise_descriptor_set_txt_record(ad, copy, (size_t)txt_len);
                    free(copy);
                }
                nw_listener_set_advertise_descriptor(listener, ad);
            }
            nw_release(ad);
        } else {
            nw_release(listener);
            listener = NULL;
        }
    }
    Slot *s = listener ? allocate(LISTENER, owner) : NULL;
    if (s) {
        int64_t listener_id = id_of(s);
        s->nw.listener = listener;
        s->allow_no_peer_cert = trust == AN_NO_CLIENT_AUTH;
        nw_listener_set_queue(listener, s->ctx->queue);
        nw_listener_set_state_changed_handler(listener, ^(nw_listener_state_t state, nw_error_t err) {
            POOL;
            pthread_mutex_lock(&lock);
            Slot *current = lookup(listener_id);
            if (current) {
                if (state == nw_listener_state_ready) {
                    Event ev = event_for(current, AN_READY);
                    ev.port = nw_listener_get_port(current->nw.listener);
                    emit(current, ev, NULL, 0);
                }
                if (state == nw_listener_state_failed) network_error(current, err);
                if (state == nw_listener_state_cancelled) stopped(current);
            }
            pthread_mutex_unlock(&lock);
        });
        nw_listener_set_new_connection_handler(listener, ^(nw_connection_t conn) {
            POOL;
            pthread_mutex_lock(&lock);
            Slot *current = lookup(listener_id);
            if (current && publishes(current) && !current->cancelling) {
                Slot *child = allocate(CONNECTION, lookup(ctx));
                if (child) {
                    Event ev = event_for(current, AN_ACCEPTED);
                    ev.related = id_of(child);
                    if (emit(current, ev, NULL, 0)) {
                        nw_retain(conn);
                        child->nw.connection = conn;
                        child->parent = listener_id;
                        child->allow_no_peer_cert = current->allow_no_peer_cert;
                        start_connection(child);
                        conn = NULL;
                    } else retire(child);
                } else {
                    failure(current, DOMAIN_BRIDGE, AN_LIMIT);
                    stop_locked(current, true);
                }
            }
            if (conn) nw_connection_cancel(conn);
            pthread_mutex_unlock(&lock);
        });
        nw_listener_start(listener);
    } else if (listener) nw_release(listener);
    int32_t rc = listener ? result(s, out) : AN_NATIVE;
    pthread_mutex_unlock(&lock);
    return rc;
#else
    return AN_UNSUPPORTED;
#endif
}

int32_t pion_apple_network_browse(int64_t ctx, AN_TEXT(type), AN_TEXT(domain), int32_t peer, void *out) {
    POOL;
    if (!handle_ok(ctx) || !out || !type_ok(type, type_len) ||
        !text_ok(domain, domain_len, 253) || !domain_len || !boolean(peer)) return AN_INVALID;
#if defined(__APPLE__) && TARGET_OS_OSX
    char t[23], d[254];
    copy_text(t, type, (size_t)type_len);
    copy_text(d, domain, (size_t)domain_len);
    nw_browse_descriptor_t desc = nw_browse_descriptor_create_bonjour_service(t, d);
    nw_parameters_t p = nw_parameters_create();
    if (desc) nw_browse_descriptor_set_include_txt_record(desc, true);
    if (p) nw_parameters_set_include_peer_to_peer(p, peer);
    nw_browser_t browser = desc && p ? nw_browser_create(desc, p) : NULL;
    if (desc) nw_release(desc);
    if (p) nw_release(p);
    if (!browser) return AN_NATIVE;
    pthread_mutex_lock(&lock);
    Slot *owner = live(ctx, CONTEXT);
    Slot *s = owner ? allocate(BROWSER, owner) : NULL;
    if (s) {
        int64_t id = id_of(s);
        s->nw.browser = browser;
        nw_browser_set_queue(browser, s->ctx->queue);
        nw_browser_set_state_changed_handler(browser, ^(nw_browser_state_t state, nw_error_t err) {
            POOL;
            pthread_mutex_lock(&lock);
            Slot *current = lookup(id);
            if (current) {
                if (state == nw_browser_state_ready) emit(current, event_for(current, AN_READY), NULL, 0);
                if (state == nw_browser_state_failed) network_error(current, err);
                if (state == nw_browser_state_cancelled) stopped(current);
            }
            pthread_mutex_unlock(&lock);
        });
        nw_browser_set_browse_results_changed_handler(browser,
            ^(nw_browse_result_t old, nw_browse_result_t now, bool complete) {
                POOL;
                (void)complete;
                pthread_mutex_lock(&lock);
                Slot *current = lookup(id);
                if (current && publishes(current) && !current->cancelling) {
                    if (old) browse_endpoint(current, old, false);
                    if (now) browse_endpoint(current, now, true);
                }
                pthread_mutex_unlock(&lock);
            });
        nw_browser_start(browser);
    } else nw_release(browser);
    int32_t rc = owner ? result(s, out) : AN_BAD_HANDLE;
    pthread_mutex_unlock(&lock);
    return rc;
#else
    return AN_UNSUPPORTED;
#endif
}

int32_t pion_apple_network_endpoint_service(int64_t endpoint, void *out, int64_t cap) {
    POOL;
    if (!handle_ok(endpoint) || !out || cap < 24 || cap > AN_CHUNK) return AN_INVALID;
#if defined(__APPLE__) && TARGET_OS_OSX
    pthread_mutex_lock(&lock);
    Slot *s = live(endpoint, ENDPOINT);
    int32_t rc = AN_BAD_HANDLE;
    if (s && publishes(s)) {
        nw_endpoint_t ep = s->nw.endpoint;
        const char *parts[] = {nw_endpoint_get_bonjour_service_name(ep),
                               nw_endpoint_get_bonjour_service_type(ep),
                               nw_endpoint_get_bonjour_service_domain(ep)};
        int64_t lengths[3];
        size_t total = sizeof(lengths);
        rc = AN_OK;
        for (size_t i = 0; i < 3; ++i) {
            if (!parts[i]) {
                rc = AN_NATIVE;
                break;
            }
            size_t n = strlen(parts[i]);
            if (n > (size_t)cap - total) {
                rc = AN_SMALL;
                break;
            }
            lengths[i] = (int64_t)n;
            total += n;
        }
        if (!rc) {
            uint8_t *data = out;
            memcpy(data, lengths, sizeof(lengths));
            data += sizeof(lengths);
            for (size_t i = 0; i < 3; ++i) {
                memcpy(data, parts[i], (size_t)lengths[i]);
                data += lengths[i];
            }
        }
    }
    pthread_mutex_unlock(&lock);
    return rc;
#else
    return AN_UNSUPPORTED;
#endif
}

int32_t pion_apple_network_query_srv(int64_t ctx, AN_SERVICE, int64_t interface_index, int32_t peer, void *out) {
    POOL;
    if (!handle_ok(ctx) || !out || !interface_ok(interface_index) || !boolean(peer) ||
        !service_ok(name, name_len, type, type_len, domain, domain_len)) return AN_INVALID;
#if defined(__APPLE__) && TARGET_OS_OSX
    char n[64], t[23], d[254], full[kDNSServiceMaxDomainName];
    copy_text(n, name, (size_t)name_len);
    copy_text(t, type, (size_t)type_len);
    copy_text(d, domain, (size_t)domain_len);
    if (DNSServiceConstructFullName(full, n, t, d)) return AN_INVALID;
    pthread_mutex_lock(&lock);
    Slot *owner = live(ctx, CONTEXT);
    Slot *s = owner ? allocate(QUERY, owner) : NULL;
    int32_t rc = owner ? result(s, out) : AN_BAD_HANDLE;
    if (s) {
        DNSServiceFlags flags = peer ? kDNSServiceFlagsIncludeAWDL | kDNSServiceFlagsIncludeP2P : 0;
        DNSServiceErrorType error = DNSServiceQueryRecord(&s->nw.query, flags, (uint32_t)interface_index,
            full, kDNSServiceType_SRV, kDNSServiceClass_IN, srv_result, (void *)(uintptr_t)id_of(s));
        if (!error) error = DNSServiceSetDispatchQueue(s->nw.query, s->ctx->queue);
        if (error) {
            if (s->nw.query) DNSServiceRefDeallocate(s->nw.query);
            failure(s, DOMAIN_DNS, error);
            stopped(s);
        }
    }
    pthread_mutex_unlock(&lock);
    return rc;
#else
    return AN_UNSUPPORTED;
#endif
}

int32_t pion_apple_network_connect(int64_t ctx, AN_TLS, int64_t endpoint, AN_TEXT(host),
                                   int32_t port, int64_t interface_index, int32_t peer, void *out) {
    POOL;
    if (!handle_ok(ctx) || !out || !tls_ok(identity, trust, pin, pin_len, min_tls) ||
        trust == AN_NO_CLIENT_AUTH || !interface_ok(interface_index) || !boolean(peer) ||
        (endpoint ? (!handle_ok(endpoint) || host_len || port) :
            (!text_ok(host, host_len, 253) || !host_len || port <= 0 || port > UINT16_MAX))) return AN_INVALID;
#if defined(__APPLE__) && TARGET_OS_OSX
    pthread_mutex_lock(&lock);
    Slot *owner = live(ctx, CONTEXT), *id = live(identity, IDENTITY), *target = live(endpoint, ENDPOINT);
    if (!owner || !id || id->owner != ctx || (endpoint && (!target || target->owner != ctx))) {
        pthread_mutex_unlock(&lock);
        return AN_BAD_HANDLE;
    }
    nw_parameters_t p = parameters(id->nw.identity, false, trust, pin, min_tls, peer, owner->ctx->queue);
    nw_endpoint_t destination = NULL;
    if (p && target) {
        nw_interface_t interface = target->interface;
        if (!interface_index || (interface && nw_interface_get_index(interface) == (uint32_t)interface_index)) {
            if (interface) nw_parameters_require_interface(p, interface);
            destination = target->nw.endpoint;
            nw_retain(destination);
        }
    } else if (p) {
        char h[254];
        copy_text(h, host, (size_t)host_len);
        destination = host_endpoint(p, h, port, (uint32_t)interface_index);
    }
    nw_connection_t conn = destination ? nw_connection_create(destination, p) : NULL;
    if (destination) nw_release(destination);
    if (p) nw_release(p);
    Slot *s = conn ? allocate(CONNECTION, owner) : NULL;
    if (s) {
        s->nw.connection = conn;
        start_connection(s);
    } else if (conn) nw_release(conn);
    int32_t rc = conn ? result(s, out) : AN_NATIVE;
    pthread_mutex_unlock(&lock);
    return rc;
#else
    return AN_UNSUPPORTED;
#endif
}

#if defined(__APPLE__) && TARGET_OS_OSX
static int32_t io_status(Slot *s) {
    if (!s || !publishes(s)) return AN_BAD_HANDLE;
    if (s->cancelling || s->stopped || s->failed) return AN_CLOSED;
    return s->ready ? AN_OK : AN_BUSY;
}
#endif

int32_t pion_apple_network_read(int64_t connection, int32_t max_bytes) {
    POOL;
    if (!handle_ok(connection) || max_bytes < 1 || max_bytes > AN_CHUNK) return AN_INVALID;
#if defined(__APPLE__) && TARGET_OS_OSX
    pthread_mutex_lock(&lock);
    Slot *s = live(connection, CONNECTION);
    int32_t rc = io_status(s);
    if (!rc && s->eof) rc = AN_CLOSED;
    if (!rc && s->reading) rc = AN_BUSY;
    if (!rc) {
        s->reading = s->receiving = true;
        nw_connection_receive(s->nw.connection, 1, (uint32_t)max_bytes,
            ^(dispatch_data_t data, nw_content_context_t context, bool complete, nw_error_t error) {
                POOL;
                bool eof = complete && context && nw_content_context_get_is_final(context);
                size_t len = 0;
                const void *base = NULL;
                dispatch_data_t mapped = data ? dispatch_data_create_map(data, &base, &len) : NULL;
                pthread_mutex_lock(&lock);
                Slot *current = lookup(connection);
                current->receiving = false;
                if (publishes(current)) {
                    // Error and payload can arrive together. The payload precedes the error.
                    if ((!error || len) && (!data || mapped) && len <= (size_t)max_bytes) {
                        Event ev = event_for(current, AN_READ);
                        ev.flags = eof;
                        current->eof = eof;
                        emit(current, ev, base, len);
                    } else if (!error) {
                        failure(current, DOMAIN_BRIDGE, AN_NATIVE);
                        stop_locked(current, true);
                    }
                    network_error(current, error);
                }
                pthread_cond_broadcast(&changed);
                pthread_mutex_unlock(&lock);
                if (mapped) dispatch_release(mapped);
            });
    }
    pthread_mutex_unlock(&lock);
    return rc;
#else
    return AN_UNSUPPORTED;
#endif
}

int32_t pion_apple_network_write(int64_t connection, AN_BYTES(data), int32_t final) {
    POOL;
    if (!handle_ok(connection) || !boolean(final) || !bytes_ok(data, data_len, AN_CHUNK) ||
        (!data_len && !final)) return AN_INVALID;
#if defined(__APPLE__) && TARGET_OS_OSX
    pthread_mutex_lock(&lock);
    Slot *s = live(connection, CONNECTION);
    int32_t rc = io_status(s);
    if (!rc && s->writing) rc = AN_BUSY;
    if (!rc && s->final) rc = AN_CLOSED;
    if (!rc && (size_t)data_len > BYTE_LIMIT - s->ctx->sending) rc = AN_LIMIT;
    if (!rc) {
        // The DEFAULT destructor selects a synchronous copy of the caller's data.
        dispatch_data_t owned = data_len ?
            dispatch_data_create(data, (size_t)data_len, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT) : NULL;
        if (data_len && !owned) rc = AN_LIMIT;
        else {
            s->writing = s->sending = true;
            s->final = final;
            s->ctx->sending += (size_t)data_len;
            nw_connection_send(s->nw.connection, owned, NW_CONNECTION_FINAL_MESSAGE_CONTEXT, final, ^(nw_error_t error) {
                    POOL;
                    pthread_mutex_lock(&lock);
                    Slot *current = lookup(connection);
                    current->sending = false;
                    current->ctx->sending -= (size_t)data_len;
                    if (publishes(current)) {
                        if (error) network_error(current, error);
                        else emit(current, event_for(current, AN_WRITTEN), NULL, 0);
                    }
                    pthread_cond_broadcast(&changed);
                    pthread_mutex_unlock(&lock);
                });
            if (owned) dispatch_release(owned);
        }
    }
    pthread_mutex_unlock(&lock);
    return rc;
#else
    return AN_UNSUPPORTED;
#endif
}

int32_t pion_apple_network_next(int64_t ctx, void *out, void *buf, int64_t cap, int64_t timeout_ms) {
    POOL;
    if (!handle_ok(ctx) || !out || !bytes_ok(buf, cap, AN_CHUNK) ||
        timeout_ms < -1 || timeout_ms > INT32_MAX) return AN_INVALID;
#if defined(__APPLE__) && TARGET_OS_OSX
    pthread_mutex_lock(&lock);
    Slot *s = live(ctx, CONTEXT);
    if (!s || s->ctx->waiting) {
        pthread_mutex_unlock(&lock);
        return s ? AN_BUSY : AN_BAD_HANDLE;
    }
    Context *c = s->ctx;
    c->waiting = true;
    uint64_t wake = c->wake;
    uint64_t deadline = timeout_ms > 0 ? clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) +
        (uint64_t)timeout_ms * UINT64_C(1000000) : 0;
    int32_t rc = AN_OK;
    while (!s->closing && !c->head && wake == c->wake) {
        if (timeout_ms < 0) pthread_cond_wait(&changed, &lock);
        else {
            uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
            if (now >= deadline) {
                rc = AN_TIMEOUT;
                break;
            }
            uint64_t remaining = deadline - now;
            struct timespec wait = {(time_t)(remaining / UINT64_C(1000000000)),
                                    (long)(remaining % UINT64_C(1000000000))};
            pthread_cond_timedwait_relative_np(&changed, &lock, &wait);
        }
    }
    if (s->closing) rc = AN_CLOSED;
    else if (!rc && !c->head) rc = AN_WAKE;
    else if (!rc) {
        Node *n = c->head;
        memcpy(out, &n->event, sizeof(n->event));
        if (n->event.size > cap) rc = AN_SMALL;
        else {
            if (n->event.size) memcpy(buf, n + 1, (size_t)n->event.size);
            c->head = n->next;
            if (!c->head) c->tail = NULL;
            Slot *related = lookup(n->event.related);
            if (related) related->parent = 0;
            Slot *source = lookup(n->event.object);
            if (n->event.kind == AN_WRITTEN) source->writing = false;
            if (n->event.kind == AN_READ) source->reading = false;
            release_node(c, n);
        }
    }
    c->waiting = false;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
    return rc;
#else
    return AN_UNSUPPORTED;
#endif
}

int32_t pion_apple_network_cancel(int64_t object, int32_t force) {
    POOL;
    if (!handle_ok(object) || !boolean(force)) return AN_INVALID;
#if defined(__APPLE__) && TARGET_OS_OSX
    pthread_mutex_lock(&lock);
    Slot *s = lookup(object);
    int32_t rc = AN_BAD_HANDLE;
    if (s && (s->kind == LISTENER || s->kind == CONNECTION || s->kind == BROWSER || s->kind == QUERY)) {
        stop_locked(s, force);
        rc = AN_OK;
    }
    pthread_mutex_unlock(&lock);
    return rc;
#else
    return AN_UNSUPPORTED;
#endif
}

int32_t pion_apple_network_close(int64_t object) {
    POOL;
    if (!handle_ok(object)) return AN_INVALID;
#if defined(__APPLE__) && TARGET_OS_OSX
    pthread_mutex_lock(&lock);
    Slot *s = lookup(object);
    if (s) close_slot(s);
    pthread_mutex_unlock(&lock);
    return s ? AN_OK : AN_BAD_HANDLE;
#else
    return AN_UNSUPPORTED;
#endif
}
