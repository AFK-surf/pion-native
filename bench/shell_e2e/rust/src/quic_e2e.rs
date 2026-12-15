//! Rust twin of `../../pion/src/quic_e2e.pion`: `noq-proto` (sans-IO QUIC) + `rustls` (aws-lc-rs,
//! X25519 / X25519MLKEM768) over `noq-udp` sockets, driven the same way as the Pion side: a client
//! side and a server side, each with its own non-blocking loopback socket, a real monotonic
//! clock, and the same application protocol (first stream byte `Z` = zstd upload answered with
//! the plain text's SHA-256, `E` = echo; every DATAGRAM echoed).

use std::collections::{HashMap, VecDeque};
use std::io::{self, IoSliceMut};
use std::net::{Ipv4Addr, SocketAddr, UdpSocket};
use std::num::NonZeroUsize;
use std::os::fd::AsRawFd;
use std::sync::Arc;
use std::time::{Duration, Instant};

use bytes::{Bytes, BytesMut};
use noq_proto::{
    crypto::rustls::{QuicClientConfig, QuicServerConfig},
    ClientConfig, Connection, ConnectionHandle, DatagramEvent, Dir, Endpoint, EndpointConfig,
    Event, FourTuple, PathId, ServerConfig, StreamEvent, StreamId, TransportConfig,
};
use noq_udp::{RecvMeta, UdpSocketState};
use rustls::pki_types::{CertificateDer, PrivateKeyDer, PrivatePkcs8KeyDer};
use sha2::{Digest, Sha256};

use crate::fixtures;

const ALPN: &[u8] = b"shell-e2e";
const UDP_PAYLOAD: u16 = 1452;
const DGRAM_SIZE: usize = 1000;
const DGRAM_WINDOW: usize = 64;
const DGRAM_RESEND: Duration = Duration::from_millis(200);

fn unhex(s: &str) -> Vec<u8> {
    (0..s.len() / 2)
        .map(|i| u8::from_str_radix(&s[2 * i..2 * i + 2], 16).unwrap())
        .collect()
}

pub fn hex(b: &[u8]) -> String {
    b.iter().map(|x| format!("{x:02x}")).collect()
}

/// zstd window: 2 MiB, libzstd's own window for level 3 on input of unknown size (set
/// explicitly on both sides so both can reach back across the whole 1 MiB corpus).
pub const ZSTD_WINDOW_LOG: u32 = 21;

/// Draws once from the TLS provider's RNG. aws-lc seeds its DRBG tree on the first draw in a
/// process (CPU jitter entropy, tens of milliseconds of CPU); doing it here keeps that one-time
/// process cost in `setup_us` instead of in the first handshake. The Pion side uses a
/// deterministic counter entropy source and has no such cost.
pub fn warm_rng() {
    let mut b = [0u8; 32];
    rustls::crypto::aws_lc_rs::default_provider()
        .secure_random
        .fill(&mut b)
        .unwrap();
}

fn provider(group: Option<&str>) -> Arc<rustls::crypto::CryptoProvider> {
    let base = rustls::crypto::aws_lc_rs::default_provider();
    let kx = match group {
        Some("x25519mlkem768") => vec![rustls::crypto::aws_lc_rs::kx_group::X25519MLKEM768],
        Some(_) => vec![rustls::crypto::aws_lc_rs::kx_group::X25519],
        None => vec![
            rustls::crypto::aws_lc_rs::kx_group::X25519MLKEM768,
            rustls::crypto::aws_lc_rs::kx_group::X25519,
        ],
    };
    Arc::new(rustls::crypto::CryptoProvider {
        cipher_suites: vec![rustls::crypto::aws_lc_rs::cipher_suite::TLS13_AES_128_GCM_SHA256],
        kx_groups: kx,
        ..base
    })
}

fn transport() -> Arc<TransportConfig> {
    let mut t = TransportConfig::default();
    t.max_idle_timeout(Some(Duration::from_secs(30).try_into().unwrap()));
    t.stream_receive_window((8u32 << 20).into());
    t.receive_window((16u32 << 20).into());
    t.send_window(4 << 20);
    t.initial_mtu(UDP_PAYLOAD);
    t.min_mtu(UDP_PAYLOAD);
    t.mtu_discovery_config(None);
    t.datagram_receive_buffer_size(Some(4 << 20));
    t.datagram_send_buffer_size(1 << 20);
    t.max_concurrent_bidi_streams(100u32.into());
    t.enable_segmentation_offload(false);
    Arc::new(t)
}

/// Server-side session-cache hits: a client PSK (session id or ticket) that the server found
/// again, i.e. a resumption candidate. Installed on every server configuration; `quic-hs` reports
/// it as `resumed`, so a resumed handshake is counted, not inferred from timing.
static RESUMED: std::sync::atomic::AtomicUsize = std::sync::atomic::AtomicUsize::new(0);

#[derive(Debug)]
struct CountingCache(Arc<dyn rustls::server::StoresServerSessions>);

impl rustls::server::StoresServerSessions for CountingCache {
    fn put(&self, key: Vec<u8>, value: Vec<u8>) -> bool {
        self.0.put(key, value)
    }
    fn get(&self, key: &[u8]) -> Option<Vec<u8>> {
        let v = self.0.get(key);
        if v.is_some() {
            RESUMED.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        }
        v
    }
    fn take(&self, key: &[u8]) -> Option<Vec<u8>> {
        let v = self.0.take(key);
        if v.is_some() {
            RESUMED.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        }
        v
    }
    fn can_cache(&self) -> bool {
        self.0.can_cache()
    }
}

/// TLS session resumption: off on both sides unless `resume` (only `quic-hs ... rustls-defaults`,
/// kept to measure what rustls's defaults would change). The Pion `tls13` server issues no
/// NewSessionTicket and the Pion client never offers a PSK, so with `resume == false` both sides
/// run the same full 1-RTT handshake: the rustls server sends no tickets (its default is 2) and
/// the rustls client keeps no session cache (its default stores 256 sessions and offers a PSK on
/// the next connection to the same name).
pub fn server_config(resume: bool) -> Arc<ServerConfig> {
    let leaf = CertificateDer::from(unhex(fixtures::LEAF_DER));
    let mut pkcs8 = unhex("302e020100300506032b657004220420");
    pkcs8.extend(unhex(fixtures::LEAF_SEED));
    let key = PrivateKeyDer::Pkcs8(PrivatePkcs8KeyDer::from(pkcs8));
    let mut tls = rustls::ServerConfig::builder_with_provider(provider(None))
        .with_protocol_versions(&[&rustls::version::TLS13])
        .unwrap()
        .with_no_client_auth()
        .with_single_cert(vec![leaf], key)
        .unwrap();
    tls.alpn_protocols = vec![ALPN.to_vec()];
    tls.max_early_data_size = 0;
    // Every server session lookup goes through the counter, with or without tickets.
    tls.session_storage = Arc::new(CountingCache(
        rustls::server::ServerSessionMemoryCache::new(256),
    ));
    if !resume {
        tls.send_tls13_tickets = 0;
    }
    let mut server = ServerConfig::with_crypto(Arc::new(QuicServerConfig::try_from(tls).unwrap()));
    server.transport_config(transport());
    let mut tokens = noq_proto::ValidationTokenConfig::default();
    tokens.sent(0);
    server.validation_token_config(tokens);
    Arc::new(server)
}

pub fn client_config(group: &str, resume: bool) -> ClientConfig {
    let mut roots = rustls::RootCertStore::empty();
    roots
        .add(CertificateDer::from(unhex(fixtures::CA_DER)))
        .unwrap();
    let mut tls = rustls::ClientConfig::builder_with_provider(provider(Some(group)))
        .with_protocol_versions(&[&rustls::version::TLS13])
        .unwrap()
        .with_root_certificates(roots)
        .with_no_client_auth();
    tls.alpn_protocols = vec![ALPN.to_vec()];
    tls.enable_early_data = false;
    if !resume {
        tls.resumption = rustls::client::Resumption::disabled();
    }
    let mut client = ClientConfig::new(Arc::new(QuicClientConfig::try_from(tls).unwrap()));
    client.transport_config(transport());
    client
}

fn endpoint_config() -> Arc<EndpointConfig> {
    let mut c = EndpointConfig::default();
    c.max_udp_payload_size(UDP_PAYLOAD).unwrap();
    Arc::new(c)
}

// ---------------------------------------------------------------------------------------------
// Sockets
// ---------------------------------------------------------------------------------------------

pub struct Sock {
    pub sock: UdpSocket,
    state: UdpSocketState,
}

pub fn bind_loopback(port: u16) -> Sock {
    let sock = UdpSocket::bind((Ipv4Addr::LOCALHOST, port)).expect("bind");
    sock.set_nonblocking(true).unwrap();
    let state = UdpSocketState::new((&sock).into()).expect("udp state");
    let _ = state.set_recv_buffer_size((&sock).into(), 8 << 20);
    let _ = state.set_send_buffer_size((&sock).into(), 8 << 20);
    // Batched sendmsg_x / recvmsg_x, as the Pion side's `set_apple_fast_path(true)`.
    #[cfg(any(target_os = "macos", target_os = "ios"))]
    // SAFETY: both private calls exist on every macOS / iOS version this benchmark targets.
    unsafe {
        state.set_apple_fast_path();
    }
    Sock { sock, state }
}

impl Sock {
    fn local(&self) -> SocketAddr {
        self.sock.local_addr().unwrap()
    }

    fn send(&self, dst: SocketAddr, data: &[u8], ecn: Option<noq_proto::EcnCodepoint>) {
        let t = noq_udp::Transmit {
            destination: dst,
            ecn: ecn.and_then(|e| noq_udp::EcnCodepoint::from_bits(e as u8)),
            contents: data,
            segment_size: None,
            src_ip: None,
        };
        loop {
            match self.state.send((&self.sock).into(), &t) {
                Ok(()) => return,
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => {
                    poll_fd(&self.sock, libc::POLLOUT, 100);
                }
                Err(_) => return,
            }
        }
    }

    /// Receives one batch: `(addr, ecn, datagram)` per datagram (GRO trains split by stride).
    fn recv(
        &self,
        store: &mut [Vec<u8>],
        out: &mut Vec<(SocketAddr, Option<noq_proto::EcnCodepoint>, BytesMut)>,
    ) -> bool {
        let mut meta = [RecvMeta::default(); noq_udp::BATCH_SIZE];
        let n = {
            let mut slices: Vec<IoSliceMut<'_>> = store
                .iter_mut()
                .map(|b| IoSliceMut::new(&mut b[..]))
                .collect();
            match self.state.recv((&self.sock).into(), &mut slices, &mut meta) {
                Ok(n) => n,
                Err(_) => return false,
            }
        };
        for (i, m) in meta.iter().enumerate().take(n) {
            let ecn = m
                .ecn
                .and_then(|e| noq_proto::EcnCodepoint::from_bits(e as u8));
            let mut at = 0;
            while at < m.len {
                let end = (at + m.stride).min(m.len);
                out.push((m.addr, ecn, BytesMut::from(&store[i][at..end])));
                at = end;
            }
        }
        n > 0
    }
}

pub fn poll_fd(sock: &UdpSocket, events: libc::c_short, timeout_ms: i32) -> bool {
    let mut pfd = libc::pollfd {
        fd: sock.as_raw_fd(),
        events,
        revents: 0,
    };
    loop {
        let rc = unsafe { libc::poll(&mut pfd, 1, timeout_ms) };
        if rc < 0 && io::Error::last_os_error().kind() == io::ErrorKind::Interrupted {
            continue;
        }
        return rc > 0;
    }
}

fn recv_store() -> Vec<Vec<u8>> {
    (0..noq_udp::BATCH_SIZE).map(|_| vec![0u8; 2048]).collect()
}

// ---------------------------------------------------------------------------------------------
// Data (byte-identical to the Pion side)
// ---------------------------------------------------------------------------------------------

fn put_dec(out: &mut Vec<u8>, v: u64, width: usize) {
    let mut d = vec![b'0'; width];
    let mut x = v;
    for i in (0..width).rev() {
        d[i] = b'0' + (x % 10) as u8;
        x /= 10;
    }
    out.extend_from_slice(&d);
}

pub fn log_corpus() -> Vec<u8> {
    let size = 1048576usize;
    let methods: [&[u8]; 4] = [b"GET ", b"PUT ", b"POST", b"HEAD"];
    let paths: [&[u8]; 4] = [
        b"/v1/objects/",
        b"/v1/blobs/",
        b"/api/sync/",
        b"/relay/peer/",
    ];
    let mut out = Vec::with_capacity(size + 256);
    let mut s: u64 = 0x2545F4914F6CDD1D;
    while out.len() < size {
        s = s
            .wrapping_mul(6364136223846793005)
            .wrapping_add(1442695040888963407);
        let r = (s >> 16) as i64;
        out.extend_from_slice(b"2026-12-14T05:");
        put_dec(&mut out, ((r >> 2) % 60) as u64, 2);
        out.push(b':');
        put_dec(&mut out, ((r >> 8) % 60) as u64, 2);
        out.extend_from_slice(b"Z ");
        out.extend_from_slice(methods[((r >> 14) & 3) as usize]);
        out.push(b' ');
        out.extend_from_slice(paths[((r >> 16) & 3) as usize]);
        put_dec(&mut out, ((r >> 18) % 100000) as u64, 6);
        out.extend_from_slice(b" status=");
        put_dec(&mut out, if (r >> 36) & 15 == 0 { 404 } else { 200 }, 3);
        out.extend_from_slice(b" bytes=");
        put_dec(&mut out, ((r >> 40) % 65536) as u64, 5);
        out.extend_from_slice(b" rtt_us=");
        put_dec(&mut out, ((r >> 24) % 9000) as u64 + 100, 4);
        out.push(b'\n');
    }
    out.truncate(size);
    out
}

pub fn window_offset(k: usize) -> usize {
    ((k as i64 * 104729) % (1048576 - 65536)) as usize
}

fn pattern(id: usize, size: usize) -> Vec<u8> {
    let mut out = vec![0u8; size];
    out[..4].copy_from_slice(&(id as u32).to_be_bytes());
    for (i, b) in out.iter_mut().enumerate().skip(4) {
        *b = ((id * 131 + i * 7 + 13) & 255) as u8;
    }
    out
}

fn echo_byte(i: usize) -> u8 {
    ((i * 31 + i / 257) & 255) as u8
}

// ---------------------------------------------------------------------------------------------
// Server side
// ---------------------------------------------------------------------------------------------

struct InStream {
    kind: u8,
    decoder: Option<zstd::stream::raw::Decoder<'static>>,
    hasher: Sha256,
    out: VecDeque<Vec<u8>>,
    fin_in: bool,
    done: bool,
}

pub struct ServerSide {
    pub sock: Sock,
    ep: Endpoint,
    config: Arc<ServerConfig>,
    conn: Option<(ConnectionHandle, Connection)>,
    streams: HashMap<StreamId, InStream>,
    order: Vec<StreamId>,
    echo_backlog: VecDeque<Bytes>,
    pub migrations: u32,
    last_remote: Option<SocketAddr>,
    pub closed: bool,
    store: Vec<Vec<u8>>,
    buf: Vec<u8>,
    zbuf: Vec<u8>,
}

impl ServerSide {
    pub fn new(sock: Sock) -> ServerSide {
        ServerSide::with_config(sock, server_config(false))
    }

    /// A server endpoint with a prebuilt configuration (shared by `quic-hs`'s connections).
    pub fn with_config(sock: Sock, config: Arc<ServerConfig>) -> ServerSide {
        ServerSide {
            sock,
            ep: Endpoint::new(endpoint_config(), Some(config.clone()), false),
            config,
            conn: None,
            streams: HashMap::new(),
            order: Vec::new(),
            echo_backlog: VecDeque::new(),
            migrations: 0,
            last_remote: None,
            closed: false,
            store: recv_store(),
            buf: Vec::with_capacity(65536),
            zbuf: vec![0u8; 1 << 17],
        }
    }

    fn on_data(&mut self, id: StreamId, data: &[u8], fin: bool) {
        let s = self.streams.entry(id).or_insert_with(|| InStream {
            kind: 0,
            decoder: None,
            hasher: Sha256::new(),
            out: VecDeque::new(),
            fin_in: false,
            done: false,
        });
        if !self.order.contains(&id) {
            self.order.push(id);
        }
        let mut body = data;
        if s.kind == 0 && !data.is_empty() {
            s.kind = data[0];
            if s.kind == b'Z' {
                s.decoder = Some(zstd::stream::raw::Decoder::new().unwrap());
            }
            body = &data[1..];
        }
        if s.kind == b'Z' {
            if let Some(d) = s.decoder.as_mut() {
                use zstd::stream::raw::{InBuffer, Operation, OutBuffer};
                let mut input = InBuffer::around(body);
                while input.pos < body.len() {
                    let mut output = OutBuffer::around(&mut self.zbuf[..]);
                    d.run(&mut input, &mut output).expect("zstd");
                    let n = output.pos();
                    s.hasher.update(&self.zbuf[..n]);
                }
                if fin {
                    loop {
                        let mut empty = InBuffer::around(&[][..]);
                        let mut output = OutBuffer::around(&mut self.zbuf[..]);
                        let hint = d.run(&mut empty, &mut output).expect("zstd");
                        let n = output.pos();
                        s.hasher.update(&self.zbuf[..n]);
                        if n == 0 || hint == 0 {
                            break;
                        }
                    }
                }
            }
            if fin {
                let digest = std::mem::take(&mut s.hasher).finalize().to_vec();
                s.out.push_back(digest);
            }
        } else if !body.is_empty() {
            s.out.push_back(body.to_vec());
        }
        if fin {
            s.fin_in = true;
        }
    }

    fn app(&mut self) {
        let Some((_, conn)) = self.conn.as_mut() else {
            return;
        };
        let mut readable = Vec::new();
        while let Some(e) = conn.poll() {
            match e {
                Event::Stream(StreamEvent::Opened { dir: Dir::Bi }) => {
                    while let Some(id) = conn.streams().accept(Dir::Bi) {
                        readable.push(id);
                    }
                }
                Event::Stream(StreamEvent::Readable { id }) => readable.push(id),
                Event::ConnectionLost { .. } => self.closed = true,
                _ => {}
            }
        }
        if let Ok(path) = conn.network_path(PathId::ZERO) {
            let remote = path.remote();
            if self.last_remote.is_some_and(|r| r != remote) {
                self.migrations += 1;
            }
            self.last_remote = Some(remote);
        }
        while let Some(d) = conn.datagrams().recv() {
            self.echo_backlog.push_back(d);
        }
        while let Some(d) = self.echo_backlog.front() {
            if conn.datagrams().send_buffer_space() < d.len() {
                break;
            }
            let d = self.echo_backlog.pop_front().unwrap();
            let _ = conn.datagrams().send(d, false);
        }
        let mut chunks_in: Vec<(StreamId, Vec<u8>, bool)> = Vec::new();
        for id in readable.iter().copied().chain(self.order.iter().copied()) {
            let mut recv = conn.recv_stream(id);
            let read = recv.read(true);
            if let Ok(mut chunks) = read {
                loop {
                    match chunks.next(usize::MAX) {
                        Ok(Some(c)) => chunks_in.push((id, c.bytes.to_vec(), false)),
                        Ok(None) => {
                            chunks_in.push((id, Vec::new(), true));
                            break;
                        }
                        Err(_) => break,
                    }
                }
                let _ = chunks.finalize();
            }
        }
        for (id, data, fin) in chunks_in {
            if fin && self.streams.get(&id).is_some_and(|s| s.fin_in) {
                continue;
            }
            self.on_data(id, &data, fin);
        }
        let (_, conn) = self.conn.as_mut().unwrap();
        for id in self.order.clone() {
            let s = self.streams.get_mut(&id).unwrap();
            if s.done {
                continue;
            }
            while let Some(head) = s.out.front_mut() {
                match conn.send_stream(id).write(head) {
                    Ok(n) if n == head.len() => {
                        s.out.pop_front();
                    }
                    Ok(n) => {
                        head.drain(..n);
                        break;
                    }
                    Err(_) => break,
                }
            }
            if s.out.is_empty() && s.fin_in && conn.send_stream(id).finish().is_ok() {
                s.done = true;
            }
        }
    }

    pub fn turn(&mut self, now: Instant) -> bool {
        let mut moved = false;
        let mut inbound = Vec::new();
        while self.sock.recv(&mut self.store, &mut inbound) {
            moved = true;
        }
        for (addr, ecn, data) in inbound {
            match self
                .ep
                .handle(now, FourTuple::new(addr, None), ecn, data, &mut self.buf)
            {
                Some(DatagramEvent::NewConnection(incoming)) => {
                    if let Ok((ch, conn)) =
                        self.ep
                            .accept(incoming, now, &mut self.buf, Some(self.config.clone()))
                    {
                        self.conn = Some((ch, conn));
                    }
                }
                Some(DatagramEvent::ConnectionEvent(_, event)) => {
                    if let Some((_, conn)) = self.conn.as_mut() {
                        conn.handle_event(event);
                    }
                }
                Some(DatagramEvent::Response(t)) => {
                    self.sock.send(t.destination, &self.buf[..t.size], t.ecn);
                }
                None => {}
            }
            self.buf.clear();
        }
        self.app();
        let Some((ch, conn)) = self.conn.as_mut() else {
            return moved;
        };
        if conn.poll_timeout().is_some_and(|t| t <= now) {
            conn.handle_timeout(now);
        }
        loop {
            let mut any = false;
            while let Some(event) = conn.poll_endpoint_events() {
                any = true;
                if let Some(back) = self.ep.handle_event(*ch, event) {
                    conn.handle_event(back);
                }
            }
            while let Some(t) = conn.poll_transmit(now, NonZeroUsize::MIN, &mut self.buf) {
                self.sock.send(t.destination, &self.buf[..t.size], t.ecn);
                self.buf.clear();
                moved = true;
            }
            if !any {
                break;
            }
        }
        if conn.is_drained() {
            self.closed = true;
        }
        moved
    }

    pub fn next_timeout(&self) -> Option<Instant> {
        self.conn.as_ref().and_then(|(_, c)| c.poll_timeout())
    }
}

// ---------------------------------------------------------------------------------------------
// Client side
// ---------------------------------------------------------------------------------------------

#[derive(Clone, Copy)]
pub struct Script {
    pub upload: usize,
    pub datagrams: usize,
    pub rebind_at: i64,
    pub echo: usize,
}

pub struct ClientSide {
    pub sock: Sock,
    server: SocketAddr,
    ep: Endpoint,
    ch: ConnectionHandle,
    conn: Connection,
    group: String,
    script: Script,
    corpus: Vec<u8>,
    phase: u8,
    connected: bool,
    up_id: Option<StreamId>,
    up_window: usize,
    up_pending: Vec<u8>,
    up_encoder: Option<zstd::stream::raw::Encoder<'static>>,
    pub up_compressed: u64,
    up_fin_sent: bool,
    up_digest: Vec<u8>,
    got: Vec<bool>,
    window_lo: usize,
    next_id: usize,
    window_sent: Instant,
    echoed: usize,
    pub resent: usize,
    rebinds: u32,
    echo_id: Option<StreamId>,
    echo_written: usize,
    echo_read: usize,
    echo_corrupt: bool,
    echo_hash: Sha256,
    pub finished: bool,
    pub failure: String,
    pub lines: Vec<String>,
    pub handshake_us: u64,
    pub upload_us: u64,
    pub dgram_us: u64,
    pub echo_us: u64,
    /// Part of `echo_us`: the client's digest of the echoed DATAGRAM payloads (`pattern` +
    /// SHA-256), timed for attribution only; the echo phase clock starts before it.
    pub digest_us: u64,
    start: Instant,
    phase_start: Instant,
    store: Vec<Vec<u8>>,
    buf: Vec<u8>,
    zbuf: Vec<u8>,
}

impl ClientSide {
    /// Starts the handshake at `now` (the `handshake_us` clock starts here) with a prebuilt
    /// `config` and `corpus` (the upload source, empty without an upload).
    pub fn new(
        sock: Sock,
        server: SocketAddr,
        group: &str,
        config: ClientConfig,
        corpus: Vec<u8>,
        script: Script,
        now: Instant,
    ) -> ClientSide {
        let mut ep = Endpoint::new(endpoint_config(), None, false);
        let (ch, conn) = ep
            .connect(now, config, server, "example.com")
            .expect("connect");
        ClientSide {
            sock,
            server,
            ep,
            ch,
            conn,
            group: group.to_string(),
            script,
            corpus,
            phase: 0,
            connected: false,
            up_id: None,
            up_window: 0,
            up_pending: Vec::new(),
            up_encoder: None,
            up_compressed: 0,
            up_fin_sent: false,
            up_digest: Vec::new(),
            got: vec![false; script.datagrams],
            window_lo: 0,
            next_id: 0,
            window_sent: now,
            echoed: 0,
            resent: 0,
            rebinds: 0,
            echo_id: None,
            echo_written: 0,
            echo_read: 0,
            echo_corrupt: false,
            echo_hash: Sha256::new(),
            finished: false,
            failure: String::new(),
            lines: Vec::new(),
            handshake_us: 0,
            upload_us: 0,
            dgram_us: 0,
            echo_us: 0,
            digest_us: 0,
            start: now,
            phase_start: now,
            store: recv_store(),
            buf: Vec::with_capacity(65536),
            zbuf: vec![0u8; 1 << 17],
        }
    }

    fn fail(&mut self, msg: &str) {
        if self.failure.is_empty() {
            self.failure = msg.to_string();
        }
        self.finished = true;
    }

    fn begin_next(&mut self, now: Instant) {
        if self.phase == 0 {
            self.phase = 1;
            if self.script.upload > 0 {
                self.up_id = self.conn.streams().open(Dir::Bi);
                if self.up_id.is_none() {
                    return self.fail("open upload stream");
                }
                let mut enc = zstd::stream::raw::Encoder::new(3).unwrap();
                enc.set_parameter(zstd::stream::raw::CParameter::WindowLog(ZSTD_WINDOW_LOG))
                    .unwrap();
                self.up_encoder = Some(enc);
                self.up_pending = b"Z".to_vec();
                self.pump();
                return;
            }
        }
        if self.phase == 1 {
            self.upload_us = (now - self.phase_start).as_micros() as u64;
            self.phase_start = now;
            self.phase = 2;
            if self.script.datagrams > 0 {
                self.window_sent = now;
                self.send_more();
                return;
            }
        }
        if self.phase == 2 {
            self.dgram_us = (now - self.phase_start).as_micros() as u64;
            self.phase_start = now;
            self.phase = 3;
            if self.script.echo > 0 {
                self.echo_id = self.conn.streams().open(Dir::Bi);
                if self.echo_id.is_none() {
                    return self.fail("open echo stream");
                }
                self.pump();
                return;
            }
        }
        if self.phase == 3 {
            self.echo_us = (now - self.phase_start).as_micros() as u64;
            self.phase_start = now;
            self.phase = 4;
            self.conn
                .close(now, 0u32.into(), Bytes::from_static(b"done"));
        }
    }

    fn zstd_run(&mut self, chunk: Option<&[u8]>) {
        use zstd::stream::raw::{InBuffer, Operation, OutBuffer};
        let enc = self.up_encoder.as_mut().unwrap();
        match chunk {
            Some(data) => {
                let mut input = InBuffer::around(data);
                while input.pos < data.len() {
                    let mut output = OutBuffer::around(&mut self.zbuf[..]);
                    enc.run(&mut input, &mut output).unwrap();
                    let n = output.pos();
                    self.up_pending.extend_from_slice(&self.zbuf[..n]);
                    self.up_compressed += n as u64;
                }
            }
            None => loop {
                let mut output = OutBuffer::around(&mut self.zbuf[..]);
                let left = enc.finish(&mut output, true).unwrap();
                let n = output.pos();
                self.up_pending.extend_from_slice(&self.zbuf[..n]);
                self.up_compressed += n as u64;
                if left == 0 {
                    break;
                }
            },
        }
    }

    fn pump(&mut self) {
        if self.phase == 1 && !self.up_fin_sent {
            let id = self.up_id.unwrap();
            loop {
                if !self.up_pending.is_empty() {
                    match self.conn.send_stream(id).write(&self.up_pending) {
                        Ok(n) => {
                            self.up_pending.drain(..n);
                            if !self.up_pending.is_empty() {
                                return;
                            }
                        }
                        Err(_) => return,
                    }
                }
                if self.up_encoder.is_none() {
                    if self.conn.send_stream(id).finish().is_ok() {
                        self.up_fin_sent = true;
                    }
                    return;
                }
                if self.up_window * 65536 < self.script.upload {
                    let off = window_offset(self.up_window);
                    let len = (self.script.upload - self.up_window * 65536).min(65536);
                    self.up_window += 1;
                    let chunk = self.corpus[off..off + len].to_vec();
                    self.zstd_run(Some(&chunk));
                } else {
                    self.zstd_run(None);
                    self.up_encoder = None;
                }
            }
        } else if self.phase == 3 {
            let id = self.echo_id.unwrap();
            let total = self.script.echo + 1;
            while self.echo_written < total {
                let len = (total - self.echo_written).min(65536);
                let chunk: Vec<u8> = (0..len)
                    .map(|i| {
                        let pos = self.echo_written + i;
                        if pos == 0 {
                            b'E'
                        } else {
                            echo_byte(pos - 1)
                        }
                    })
                    .collect();
                match self.conn.send_stream(id).write(&chunk) {
                    Ok(n) => {
                        self.echo_written += n;
                        if n < len {
                            return;
                        }
                    }
                    Err(_) => return,
                }
            }
            let _ = self.conn.send_stream(id).finish();
        }
    }

    fn send_more(&mut self) {
        while self.next_id < self.script.datagrams && self.next_id - self.echoed < DGRAM_WINDOW {
            match self
                .conn
                .datagrams()
                .send(Bytes::from(pattern(self.next_id, DGRAM_SIZE)), false)
            {
                Ok(()) => self.next_id += 1,
                Err(_) => return,
            }
        }
    }

    fn resend(&mut self, now: Instant) {
        for id in self.window_lo..self.next_id {
            if !self.got[id] {
                match self
                    .conn
                    .datagrams()
                    .send(Bytes::from(pattern(id, DGRAM_SIZE)), false)
                {
                    Ok(()) => self.resent += 1,
                    Err(_) => break,
                }
            }
        }
        self.window_sent = now;
    }

    fn on_datagram(&mut self, d: Bytes, now: Instant) {
        if self.phase != 2 || d.len() != DGRAM_SIZE {
            return;
        }
        let id = u32::from_be_bytes([d[0], d[1], d[2], d[3]]) as usize;
        if id >= self.next_id || self.got[id] {
            return;
        }
        if d[..] != pattern(id, DGRAM_SIZE)[..] {
            return self.fail("datagram corrupt");
        }
        self.got[id] = true;
        self.echoed += 1;
        self.window_sent = now;
        while self.window_lo < self.script.datagrams && self.got[self.window_lo] {
            self.window_lo += 1;
        }
        if self.echoed == self.script.datagrams {
            let d0 = Instant::now();
            let mut h = Sha256::new();
            for k in 0..self.script.datagrams {
                h.update(pattern(k, DGRAM_SIZE));
            }
            self.digest_us = d0.elapsed().as_micros() as u64;
            self.lines.push(format!(
                "datagrams n={} echoed={} sha256={} rebinds={}",
                self.script.datagrams,
                self.echoed,
                hex(&h.finalize()),
                self.rebinds
            ));
            self.begin_next(now);
            return;
        }
        if self.script.rebind_at >= 0
            && self.echoed as i64 >= self.script.rebind_at
            && self.rebinds == 0
        {
            // NAT rebinding: a fresh socket on a new local port; the connection is not told.
            self.sock = bind_loopback(0);
            self.rebinds += 1;
        }
        self.send_more();
    }

    fn app(&mut self, now: Instant) {
        while let Some(e) = self.conn.poll() {
            match e {
                // Only HandshakeConfirmed (HANDSHAKE_DONE received) ends the handshake, as on the
                // Pion side; `Connected` comes one step earlier. The clock is read after the
                // packet that confirmed it has been processed, again as on the Pion side.
                Event::HandshakeConfirmed if !self.connected => {
                    let t = Instant::now();
                    self.connected = true;
                    self.handshake_us = (t - self.start).as_micros() as u64;
                    let alpn = std::str::from_utf8(ALPN).unwrap();
                    self.lines
                        .push(format!("handshake group={} alpn={alpn}", self.group));
                    self.phase_start = t;
                    self.begin_next(t);
                }
                Event::Stream(StreamEvent::Writable { .. }) => self.pump(),
                Event::ConnectionLost { reason } => {
                    if self.phase != 4 {
                        let msg = format!("closed early: {reason}");
                        self.fail(&msg);
                    }
                    self.finished = true;
                }
                _ => {}
            }
        }
        if self.phase == 1 || self.phase == 3 {
            self.pump();
        }
        while let Some(d) = self.conn.datagrams().recv() {
            self.on_datagram(d, now);
        }
        for (phase, id) in [(1u8, self.up_id), (3u8, self.echo_id)] {
            let Some(id) = id else { continue };
            if self.phase != phase {
                continue;
            }
            let mut data = Vec::new();
            let mut fin = false;
            {
                let mut recv = self.conn.recv_stream(id);
                let read = recv.read(true);
                if let Ok(mut chunks) = read {
                    loop {
                        match chunks.next(usize::MAX) {
                            Ok(Some(c)) => data.extend_from_slice(&c.bytes),
                            Ok(None) => {
                                fin = true;
                                break;
                            }
                            Err(_) => break,
                        }
                    }
                    let _ = chunks.finalize();
                }
            }
            if phase == 1 {
                self.up_digest.extend_from_slice(&data);
                if fin {
                    if self.up_digest.len() != 32 {
                        return self.fail("upload digest length");
                    }
                    self.lines.push(format!(
                        "upload plain_bytes={} sha256={}",
                        self.script.upload,
                        hex(&self.up_digest)
                    ));
                    self.begin_next(now);
                }
            } else {
                for (i, b) in data.iter().enumerate() {
                    if *b != echo_byte(self.echo_read + i) {
                        self.echo_corrupt = true;
                    }
                }
                self.echo_hash.update(&data);
                self.echo_read += data.len();
                if fin {
                    if self.echo_corrupt || self.echo_read != self.script.echo {
                        return self.fail("echo mismatch");
                    }
                    let h = std::mem::take(&mut self.echo_hash).finalize();
                    self.lines
                        .push(format!("echo bytes={} sha256={}", self.echo_read, hex(&h)));
                    self.begin_next(now);
                }
            }
        }
    }

    pub fn turn(&mut self, now: Instant) -> bool {
        let mut moved = false;
        let mut inbound = Vec::new();
        while self.sock.recv(&mut self.store, &mut inbound) {
            moved = true;
        }
        for (_, ecn, data) in inbound {
            match self.ep.handle(
                now,
                FourTuple::new(self.server, None),
                ecn,
                data,
                &mut self.buf,
            ) {
                Some(DatagramEvent::ConnectionEvent(_, event)) => self.conn.handle_event(event),
                Some(DatagramEvent::Response(t)) => {
                    self.sock.send(t.destination, &self.buf[..t.size], t.ecn)
                }
                _ => {}
            }
            self.buf.clear();
        }
        if self.conn.poll_timeout().is_some_and(|t| t <= now) {
            self.conn.handle_timeout(now);
        }
        self.app(now);
        if self.phase == 2 {
            if now.duration_since(self.window_sent) > DGRAM_RESEND {
                self.resend(now);
            }
            self.send_more();
        }
        loop {
            let mut any = false;
            while let Some(event) = self.conn.poll_endpoint_events() {
                any = true;
                if let Some(back) = self.ep.handle_event(self.ch, event) {
                    self.conn.handle_event(back);
                }
            }
            while let Some(t) = self
                .conn
                .poll_transmit(now, NonZeroUsize::MIN, &mut self.buf)
            {
                self.sock.send(self.server, &self.buf[..t.size], t.ecn);
                self.buf.clear();
                moved = true;
            }
            if !any {
                break;
            }
        }
        // Done once the CONNECTION_CLOSE is on the wire (not after the 3 x PTO draining period).
        if self.phase == 4 {
            self.finished = true;
        }
        moved
    }

    pub fn next_timeout(&self) -> Option<Instant> {
        let t = self.conn.poll_timeout();
        if self.phase == 2 {
            let r = self.window_sent + DGRAM_RESEND;
            Some(t.map_or(r, |v| v.min(r)))
        } else {
            t
        }
    }
}

/// Milliseconds to wait for a socket before the earliest timer (0..=`cap`).
pub fn wait_ms(now: Instant, t: Option<Instant>, cap: i32) -> i32 {
    match t {
        Some(v) if v <= now => 0,
        Some(v) => ((v - now).as_micros().div_ceil(1000) as i32).min(cap),
        None => cap,
    }
}

fn min_timeout(a: Option<Instant>, b: Option<Instant>) -> Option<Instant> {
    match (a, b) {
        (Some(x), Some(y)) => Some(x.min(y)),
        (x, None) => x,
        (None, y) => y,
    }
}

/// Timing (stderr JSON, all wall clock inside the process): `setup_us` = sockets, both TLS
/// configurations, the server endpoint, the upload corpus and the RNG seeding (everything before
/// the first handshake byte); `handshake_us` = client start to handshake confirmed; then the
/// steady-state phases `upload_us`, `dgram_us`, `echo_us`; `total_ns` = all of it plus the close.
pub fn run_pair(group: &str, script: Script, label: &str) -> i32 {
    let t0 = Instant::now();
    let ssock = bind_loopback(0);
    let saddr = ssock.local();
    let mut server = ServerSide::new(ssock);
    let csock = bind_loopback(0);
    let config = client_config(group, false);
    let corpus = if script.upload > 0 {
        log_corpus()
    } else {
        Vec::new()
    };
    warm_rng();
    let hs0 = Instant::now();
    let setup_us = (hs0 - t0).as_micros();
    let mut client = ClientSide::new(csock, saddr, group, config, corpus, script, hs0);
    let deadline = Instant::now() + Duration::from_secs(120);
    while !client.finished {
        let now = Instant::now();
        if now > deadline {
            client.fail("timeout");
            break;
        }
        let a = client.turn(now);
        let b = server.turn(now);
        if !a && !b {
            let n2 = Instant::now();
            // Two sockets, one readiness wait each: wait at most 1 ms on the client's, so a
            // datagram for the server is never left waiting for the client's timer (as in Pion).
            let wait = wait_ms(
                n2,
                min_timeout(client.next_timeout(), server.next_timeout()),
                1,
            );
            if wait > 0 {
                poll_fd(&client.sock.sock, libc::POLLIN, wait);
            }
        }
    }
    let _ = server.turn(Instant::now());
    let total = t0.elapsed().as_nanos();
    if !client.failure.is_empty() {
        eprintln!("{label}: {}", client.failure);
        return 1;
    }
    for l in &client.lines {
        println!("{l}");
    }
    println!("server migrations={}", server.migrations);
    eprintln!(
        "{{\"total_ns\":{total},\"setup_us\":{setup_us},\"handshake_us\":{},\"upload_us\":{},\"dgram_us\":{},\"echo_us\":{},\"digest_us\":{},\"compressed\":{},\"resent\":{}}}",
        client.handshake_us,
        client.upload_us,
        client.dgram_us,
        client.echo_us,
        client.digest_us,
        client.up_compressed,
        client.resent
    );
    0
}

pub fn run_server(port: u16) -> i32 {
    let sock = bind_loopback(port);
    eprintln!("PORT {}", sock.local().port());
    let mut server = ServerSide::new(sock);
    let deadline = Instant::now() + Duration::from_secs(120);
    while !server.closed && Instant::now() < deadline {
        if !server.turn(Instant::now()) {
            let n2 = Instant::now();
            let wait = wait_ms(n2, server.next_timeout(), 50);
            poll_fd(&server.sock.sock, libc::POLLIN, wait);
        }
    }
    println!("server migrations={}", server.migrations);
    if server.closed {
        0
    } else {
        1
    }
}

pub fn run_client(port: u16, group: &str, script: Script) -> i32 {
    let csock = bind_loopback(0);
    let server = SocketAddr::from((Ipv4Addr::LOCALHOST, port));
    let config = client_config(group, false);
    let corpus = if script.upload > 0 {
        log_corpus()
    } else {
        Vec::new()
    };
    let mut client = ClientSide::new(csock, server, group, config, corpus, script, Instant::now());
    let deadline = Instant::now() + Duration::from_secs(120);
    while !client.finished {
        let now = Instant::now();
        if now > deadline {
            client.fail("timeout");
            break;
        }
        if !client.turn(now) {
            let n2 = Instant::now();
            let wait = wait_ms(n2, client.next_timeout(), 50);
            if wait > 0 {
                poll_fd(&client.sock.sock, libc::POLLIN, wait);
            }
        }
    }
    if !client.failure.is_empty() {
        eprintln!("client: {}", client.failure);
        return 1;
    }
    for l in &client.lines {
        println!("{l}");
    }
    0
}

/// `quic-hs`: `n` sequential connections in one process, each with a fresh server endpoint and
/// fresh sockets (built before its clock starts) and a full handshake, then an immediate close.
/// The TLS configurations are built once in `setup_us`. `handshakes_us` sums each connection's
/// `handshake_us` (client start to HandshakeConfirmed, as in `run_pair`); a connection that ends
/// without a confirmed handshake fails the run. `mode` `rustls-defaults` (never used by the
/// benchmark) keeps rustls's session tickets and client session cache, shared by the
/// connections: every connection after the first then resumes, the positive control of the
/// `resumed` counter.
pub fn run_handshakes(group: &str, n: usize, mode: &str, label: &str) -> i32 {
    let resume = mode == "rustls-defaults";
    let t0 = Instant::now();
    let sconfig = server_config(resume);
    let config = client_config(group, resume);
    warm_rng();
    let setup_us = t0.elapsed().as_micros();
    let mut total_hs: u64 = 0;
    let mut first = String::new();
    for i in 0..n {
        let ssock = bind_loopback(0);
        let saddr = ssock.local();
        let mut server = ServerSide::with_config(ssock, sconfig.clone());
        let csock = bind_loopback(0);
        let script = Script {
            upload: 0,
            datagrams: 0,
            rebind_at: -1,
            echo: 0,
        };
        let mut client = ClientSide::new(
            csock,
            saddr,
            group,
            config.clone(),
            Vec::new(),
            script,
            Instant::now(),
        );
        let deadline = Instant::now() + Duration::from_secs(120);
        while !client.finished {
            let now = Instant::now();
            if now > deadline {
                client.fail("timeout");
                break;
            }
            let a = client.turn(now);
            let b = server.turn(now);
            if !a && !b {
                let n2 = Instant::now();
                let wait = wait_ms(
                    n2,
                    min_timeout(client.next_timeout(), server.next_timeout()),
                    1,
                );
                if wait > 0 {
                    poll_fd(&client.sock.sock, libc::POLLIN, wait);
                }
            }
        }
        let _ = server.turn(Instant::now());
        if !client.failure.is_empty() {
            eprintln!("{label}: connection {i}: {}", client.failure);
            return 1;
        }
        if !client.connected {
            eprintln!("{label}: connection {i}: handshake never confirmed");
            return 1;
        }
        total_hs += client.handshake_us;
        if i == 0 {
            first = client.lines.first().cloned().unwrap_or_default();
        }
    }
    let total = t0.elapsed().as_nanos();
    let resumed = RESUMED.load(std::sync::atomic::Ordering::Relaxed);
    println!("{first}");
    println!("handshakes={n}");
    eprintln!("{{\"total_ns\":{total},\"setup_us\":{setup_us},\"handshakes_us\":{total_hs},\"resumed\":{resumed}}}");
    0
}
