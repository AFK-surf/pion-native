//! Rust `noq-udp` twin of `../pion/src/main.pion`: identical workloads, identical stdout.
//!
//! usage: udp_bench_rust pingpong <4|6> <count> <size>
//!        udp_bench_rust burst <4|6> <count> <size> <single|gso>

use std::io::{self, IoSliceMut};
use std::net::{Ipv4Addr, Ipv6Addr, SocketAddr, UdpSocket};
use std::os::fd::AsRawFd;
use std::process::exit;
use std::time::Instant;

use noq_udp::{RecvMeta, Transmit, UdpSocketState, BATCH_SIZE};
use sha2::{Digest, Sha256};

fn payload_byte(i: usize, j: usize) -> u8 {
    ((i * 131 + j * 7 + 13) & 0xFF) as u8
}

fn make_packets(count: usize, size: usize) -> Vec<u8> {
    let mut b = vec![0u8; count * size];
    for i in 0..count {
        for j in 0..size {
            b[i * size + j] = payload_byte(i, j);
        }
    }
    b
}

fn die(msg: &str) -> ! {
    eprintln!("udp_bench_rust: {msg}");
    exit(2)
}

fn bind_loopback(family: u32) -> (UdpSocket, UdpSocketState) {
    let sock = if family == 6 {
        UdpSocket::bind((Ipv6Addr::LOCALHOST, 0))
    } else {
        UdpSocket::bind((Ipv4Addr::LOCALHOST, 0))
    }
    .unwrap_or_else(|e| die(&format!("bind: {e}")));
    let state = UdpSocketState::new((&sock).into()).unwrap_or_else(|e| die(&format!("state: {e}")));
    (sock, state)
}

/// Same readiness wait as the Pion side: `poll(2)` on the descriptor.
fn poll_fd(sock: &UdpSocket, events: libc::c_short, timeout_ms: i32) -> bool {
    let mut pfd = libc::pollfd { fd: sock.as_raw_fd(), events, revents: 0 };
    loop {
        let rc = unsafe { libc::poll(&mut pfd, 1, timeout_ms) };
        if rc < 0 {
            if io::Error::last_os_error().kind() == io::ErrorKind::Interrupted {
                continue;
            }
            die("poll failed");
        }
        return rc > 0;
    }
}

fn send_one(state: &UdpSocketState, sock: &UdpSocket, t: &Transmit<'_>) {
    loop {
        match state.try_send(sock.into(), t) {
            Ok(()) => return,
            Err(e) if e.kind() == io::ErrorKind::WouldBlock => {
                poll_fd(sock, libc::POLLOUT, 1000);
            }
            Err(e) => die(&format!("send: {e}")),
        }
    }
}

fn recv_some(
    state: &UdpSocketState,
    sock: &UdpSocket,
    bufs: &mut [IoSliceMut<'_>],
    meta: &mut [RecvMeta],
) -> usize {
    loop {
        match state.recv(sock.into(), bufs, meta) {
            Ok(n) => return n,
            Err(e) if e.kind() == io::ErrorKind::WouldBlock => {
                if !poll_fd(sock, libc::POLLIN, 2000) {
                    die("recv timed out (datagrams lost?)");
                }
            }
            Err(e) => die(&format!("recv: {e}")),
        }
    }
}

fn now_ns(origin: Instant) -> i64 {
    origin.elapsed().as_nanos() as i64
}

fn pingpong(family: u32, count: usize, size: usize) {
    let (a, sa) = bind_loopback(family);
    let (b, sb) = bind_loopback(family);
    let a_addr: SocketAddr = a.local_addr().unwrap();
    let b_addr: SocketAddr = b.local_addr().unwrap();
    let packets = make_packets(count, size);
    let mut echoed = vec![0u8; count * size];
    prefault(&mut echoed);
    let mut buf_a = vec![0u8; 2048];
    let mut buf_b = vec![0u8; 2048];
    let mut meta_a = [RecvMeta::default()];
    let mut meta_b = [RecvMeta::default()];
    let mut rtts: Vec<i64> = Vec::with_capacity(count);
    let origin = Instant::now();
    let t_start = now_ns(origin);
    for i in 0..count {
        let t0 = now_ns(origin);
        send_one(
            &sa,
            &a,
            &Transmit {
                destination: b_addr,
                ecn: None,
                contents: &packets[i * size..(i + 1) * size],
                segment_size: None,
                src_ip: None,
            },
        );
        recv_some(&sb, &b, &mut [IoSliceMut::new(&mut buf_b)], &mut meta_b);
        let n_b = meta_b[0].len;
        send_one(
            &sb,
            &b,
            &Transmit {
                destination: a_addr,
                ecn: None,
                contents: &buf_b[..n_b],
                segment_size: None,
                src_ip: None,
            },
        );
        recv_some(&sa, &a, &mut [IoSliceMut::new(&mut buf_a)], &mut meta_a);
        let t1 = now_ns(origin);
        rtts.push(t1 - t0);
        let n = meta_a[0].len;
        if n != size {
            die("short echo");
        }
        echoed[i * size..(i + 1) * size].copy_from_slice(&buf_a[..n]);
    }
    let total = now_ns(origin) - t_start;
    rtts.sort_unstable();
    println!(
        "pingpong family=v{family} size={size} rtts={count} bytes={} sha256={}",
        count * size,
        hex(&Sha256::digest(&echoed))
    );
    eprintln!(
        "{{\"total_ns\":{total},\"median_ns\":{},\"p95_ns\":{},\"p99_ns\":{},\"min_ns\":{}}}",
        rtts[count / 2],
        rtts[count * 95 / 100],
        rtts[count * 99 / 100],
        rtts[0]
    );
}

fn burst(family: u32, count: usize, size: usize, mode: &str) {
    let (a, sa) = bind_loopback(family);
    let (b, sb) = bind_loopback(family);
    let b_addr: SocketAddr = b.local_addr().unwrap();
    if mode == "gso" {
        #[cfg(target_vendor = "apple")]
        unsafe {
            // SAFETY: sendmsg_x/recvmsg_x exist on the macOS hosts this benchmark runs on.
            sa.set_apple_fast_path();
            sb.set_apple_fast_path();
        }
    } else if mode != "single" {
        die("rust twin supports single|gso");
    }
    let gso = sa.max_gso_segments().get();
    let gro = sb.gro_segments().get();
    let per_burst = if mode == "gso" { gso.min(32) } else { 32 };
    if mode == "gso" && per_burst < 2 {
        die("segmentation offload unavailable");
    }
    let slot = (size * gro).max(2048);
    let batch = BATCH_SIZE.min(32);
    let mut backing = vec![0u8; slot * batch];
    let mut metas = vec![RecvMeta::default(); batch];
    let packets = make_packets(count, size);
    let mut received = vec![0u8; count * size];
    prefault(&mut received);
    prefault(&mut backing);
    let mut slices: Vec<IoSliceMut<'_>> = backing.chunks_mut(slot).map(IoSliceMut::new).collect();
    let mut sent = 0usize;
    let mut got = 0usize;
    let origin = Instant::now();
    while sent < count {
        let k = (count - sent).min(per_burst);
        if mode == "gso" {
            send_one(
                &sa,
                &a,
                &Transmit {
                    destination: b_addr,
                    ecn: None,
                    contents: &packets[sent * size..(sent + k) * size],
                    segment_size: Some(size),
                    src_ip: None,
                },
            );
        } else {
            for j in 0..k {
                let p = (sent + j) * size;
                send_one(
                    &sa,
                    &a,
                    &Transmit {
                        destination: b_addr,
                        ecn: None,
                        contents: &packets[p..p + size],
                        segment_size: None,
                        src_ip: None,
                    },
                );
            }
        }
        sent += k;
        while got < sent {
            let n = recv_some(&sb, &b, &mut slices, &mut metas);
            for i in 0..n {
                let len = metas[i].len;
                let stride = metas[i].stride;
                let mut off = 0;
                while off < len {
                    let seg = (len - off).min(stride);
                    if seg != size || got >= count {
                        die("unexpected datagram size");
                    }
                    received[got * size..(got + 1) * size].copy_from_slice(&slices[i][off..off + seg]);
                    got += 1;
                    off += seg;
                }
            }
        }
    }
    let total = origin.elapsed().as_nanos() as i64;
    println!(
        "burst family=v{family} size={size} datagrams={got} bytes={} sha256={}",
        got * size,
        hex(&Sha256::digest(&received))
    );
    eprintln!("{{\"total_ns\":{total},\"per_burst\":{per_burst},\"gro\":{gro}}}");
}

/// `vec![0; n]` is lazily mapped zero pages; Pion's `Bytes::new` zero-fills eagerly. Touch every
/// page before timing so neither side pays first-touch page faults inside the measured loop.
fn prefault(b: &mut [u8]) {
    for x in b.iter_mut() {
        unsafe { std::ptr::write_volatile(x, 0) };
    }
}

fn hex(b: &[u8]) -> String {
    b.iter().map(|x| format!("{x:02x}")).collect()
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() < 3 {
        die("usage: udp_bench_rust pingpong|burst <4|6> <count> <size> [single|gso]");
    }
    let arg = |i: usize, d: usize| args.get(i).and_then(|s| s.parse().ok()).unwrap_or(d);
    let family = arg(2, 4) as u32;
    match args[1].as_str() {
        "pingpong" => pingpong(family, arg(3, 10000), arg(4, 64)),
        "burst" => burst(family, arg(3, 50000), arg(4, 1200), args.get(5).map(String::as_str).unwrap_or("single")),
        w => die(&format!("unknown workload {w}")),
    }
}
