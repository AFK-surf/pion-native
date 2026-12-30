#ifndef PION_APPLE_NETWORK_H
#define PION_APPLE_NETWORK_H

#include <stdint.h>

enum {
    AN_OK = 0, AN_INVALID = -1, AN_UNSUPPORTED = -2, AN_BAD_HANDLE = -3,
    AN_BUSY = -4, AN_LIMIT = -5, AN_NATIVE = -6, AN_TIMEOUT = -7,
    AN_CLOSED = -8, AN_SMALL = -9, AN_WAKE = -10,
    AN_CHUNK = 256 * 1024, AN_EVENT_BYTES = 80
};

enum {
    AN_READY = 1, AN_ACCEPTED, AN_READ, AN_WRITTEN, AN_ERROR, AN_CANCELLED,
    AN_BROWSE_ADD, AN_BROWSE_REMOVE, AN_SRV_ADD, AN_SRV_REMOVE
};

enum { AN_SYSTEM, AN_LEAF_SHA256, AN_ANY_CERTIFICATE, AN_NO_CLIENT_AUTH };
enum { AN_P256, AN_RSA };

/* The pump copies this record to out, including on AN_SMALL. It retains
 * the event and its payload on AN_SMALL. All words are little endian. */
typedef struct {
    int64_t kind, object, related, domain, code, port, interface_index, scope, flags, size;
} pion_apple_network_event;

#define AN_TEXT(name) const char *name, int64_t name##_len
#define AN_BYTES(name) const void *name, int64_t name##_len
#define AN_SERVICE AN_TEXT(name), AN_TEXT(type), AN_TEXT(domain)
#define AN_TLS int64_t identity, int32_t trust, AN_BYTES(pin), int32_t min_tls
int32_t pion_apple_network_supported(void);
int32_t pion_apple_network_open(void *out);
int32_t pion_apple_network_identity(int64_t ctx, AN_BYTES(cert), AN_BYTES(key), int32_t kind, void *out);
int32_t pion_apple_network_listen(int64_t ctx, AN_TLS, int32_t port, int32_t peer,
                                  AN_SERVICE, AN_BYTES(txt), void *out);
int32_t pion_apple_network_browse(int64_t ctx, AN_TEXT(type), AN_TEXT(domain), int32_t peer, void *out);
int32_t pion_apple_network_endpoint_service(int64_t endpoint, void *out, int64_t cap);
int32_t pion_apple_network_query_srv(int64_t ctx, AN_SERVICE, int64_t interface_index, int32_t peer, void *out);
int32_t pion_apple_network_connect(int64_t ctx, AN_TLS, int64_t endpoint, AN_TEXT(host),
                                   int32_t port, int64_t interface_index, int32_t peer, void *out);
int32_t pion_apple_network_read(int64_t connection, int32_t max_bytes);
int32_t pion_apple_network_write(int64_t connection, AN_BYTES(data), int32_t final);
/* out points to AN_EVENT_BYTES bytes. buf has cap writable bytes and is
 * disjoint from out. Only one host worker may wait on a context at a time. */
int32_t pion_apple_network_next(int64_t ctx, void *out, void *buf, int64_t cap, int64_t timeout_ms);
int32_t pion_apple_network_cancel(int64_t object, int32_t force);
int32_t pion_apple_network_close(int64_t object);

#endif
