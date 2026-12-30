# apple_network

A bounded event pump for TLS over TCP, Bonjour and DNS-SD on macOS 13 and later.
On Linux, Windows, iOS and Android, the same entry points validate inputs and
return `Unsupported` without platform libraries. A downstream Pion application
enables the bridge with `[native] allow_deps = ["apple_network"]`.

## Lifecycle

1. Open a `Pump`. Import the local certificate and private key with
   `Pump::identity`. The API accepts DER certificates, 97-byte uncompressed
   P-256 private keys in X9.63 format, and RSA PKCS#1 DER private keys.
   Security.framework creates an in-memory identity.
2. Start a listener, connection, browser or SRV query on the pump. Use
   `Pump::next` on one host thread with a reusable `Bytes::new(MAX_CHUNK)`.
   A timeout of zero polls and -1 waits indefinitely. When the buffer is too
   small, the event stays queued and the error carries the required size.
3. Pass the object from an `Accepted` event to `read` and `write` after its
   `Ready` event. Each operation stays pending until its completion event
   is consumed. Writes copy at most 256 KiB per call. A final write completes
   the sending stream. Frame application messages explicitly, since a TLS
   peer may receive the final payload before Network.framework reports EOF.
4. Cancel to request cancellation and receive its event. Close each object
   when finished with it. Close drains callbacks outside the dispatch queue
   and removes queued events for the closed object. It wakes a blocked pump
   even if its event queue is full. Closing the pump wakes its waiter with
   `Closed` and closes every remaining object. `Woken` means an object was
   closed while the pump was waiting and there is no event to return.

A pump owns up to 128 objects. It queues up to 256 normal events and 4 MiB of
event payloads. It also caps in-flight writes at 4 MiB across connections.
Overflows emit a bridge `Error` and cancel the affected source. Errors,
cancellation and close wakeups have reserved space independent of that budget.

## TLS and interfaces

`System` requires peer certificates and uses Security.framework trust
evaluation. `LeafSha256` compares the SHA-256 of the peer's DER leaf against
the supplied 32-byte pin. `AnyPresentedCertificate` checks that the peer
presents a certificate and supplies its digest to the application. This mode
accepts untrusted certificates. The application must authorize peers under
its own policy before acting on their data. `NoClientAuth` is a listener-only
mode that does not request a client certificate. The TLS server still presents
its certificate.

`Tls12` permits TLS 1.2 and newer. `Tls12Only` and `Tls13` select exactly
TLS 1.2 and a minimum of TLS 1.3, respectively.

`listen` takes a port and binds a dual-stack wildcard. Use port zero for a
system-assigned port. An optional `Service` advertises the listener and
accepts a raw DNS TXT record, encoded as length-prefixed strings. A browse
event carries an owned endpoint and its interface. Call `Object::service`
for its Bonjour name, type and domain and pass those to `query_srv`.
A destination made from a browse endpoint requires the advertised interface
if present. For a link-local IPv6 host destination, an explicit interface
index or a scope suffix binds a local link-local source address on that
interface. Close endpoints after use, including those from removal events.

## Event payloads

| Kind | Fields and payload |
| --- | --- |
| Ready | Listener port, or connection remote port, interface, scope and TLS version in `flags`. Connection payload is 4 or 16 network-order IP address bytes, preceded by the 32-byte leaf SHA-256 when a certificate is present. Only a `NoClientAuth` listener can emit an IP-only connection payload. |
| Accepted | `related` is the new connection. |
| Read | The payload is the received data. Bit 0 in `flags` indicates read EOF. |
| Written | Network.framework completed the outstanding write. |
| Error | Native code in `error_code`. Domain 0 is the bridge, 1 POSIX, 2 Network.framework DNS, 3 TLS and 4 DNS-SD. |
| Cancelled | The source entered the cancelled state. |
| BrowseAdded / BrowseRemoved | `related` is an owned endpoint. The payload is the raw DNS TXT bytes and `interface_index` identifies the interface. A change is expressed as removal of the old result and addition of the new result. |
| SrvAdded / SrvRemoved | The SRV port and interface are explicit. The payload is the raw SRV record data. Bit 0 of `flags` indicates more records in the DNS-SD batch. |

The native ABI is in `native/pion_apple_network.h`. Creators return a status
and write handles to an output pointer only on success. Statuses and native
errors are separate from the handle space.

On a Mac with AWDL, run the tests with
`PION_APPLE_NETWORK_AWDL=1 pionc test --no-test-cache packages/apple_network`.
The AWDL test advertises a temporary randomized local service, discovers its
endpoint on the AWDL interface and connects with mutual TLS on that interface.
