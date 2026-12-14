//! Rust twin of `../../pion/src/relay.pion`: the same relay frame pipeline with `httparse`
//! (upgrade request / response), `tungstenite` frames (masked client -> relay, unmasked relay ->
//! client), the iroh relay datagram frame layout (`[type][32-byte endpoint id][ECN][contents]`,
//! client-to-relay type 4, relay-to-client type 6) and libzstd streaming (flush per message).

use std::io::Cursor;
use std::time::Instant;

use sha2::{Digest, Sha256};
use tungstenite::protocol::frame::coding::{Data, OpCode};
use tungstenite::protocol::frame::{Frame, FrameHeader};
use zstd::stream::raw::{CParameter, Decoder, Encoder, InBuffer, Operation, OutBuffer};

use crate::quic_e2e::{hex, log_corpus, ZSTD_WINDOW_LOG};

const WS_KEY: &str = "dGhlIHNhbXBsZSBub25jZQ==";
const PEER_A: &str = "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a";
const PEER_B: &str = "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c";

fn unhex(s: &str) -> Vec<u8> {
    (0..s.len() / 2)
        .map(|i| u8::from_str_radix(&s[2 * i..2 * i + 2], 16).unwrap())
        .collect()
}

fn header<'a>(headers: &'a [httparse::Header<'a>], name: &str) -> Option<&'a str> {
    headers
        .iter()
        .find(|h| h.name.eq_ignore_ascii_case(name))
        .and_then(|h| std::str::from_utf8(h.value).ok())
}

/// Buffered WebSocket frame reader: feed bytes, take whole binary frames (unmasked).
struct WsReader {
    buf: Vec<u8>,
    pos: usize,
}

impl WsReader {
    fn feed(&mut self, b: &[u8]) {
        if self.pos == self.buf.len() {
            self.buf.clear();
            self.pos = 0;
        }
        self.buf.extend_from_slice(b);
    }

    fn next(&mut self, expect_mask: bool) -> Option<Vec<u8>> {
        let mut cur = Cursor::new(&self.buf[self.pos..]);
        let (h, len) = FrameHeader::parse(&mut cur).ok()??;
        let start = self.pos + cur.position() as usize;
        let end = start + len as usize;
        if end > self.buf.len()
            || h.opcode != OpCode::Data(Data::Binary)
            || !h.is_final
            || h.mask.is_some() != expect_mask
        {
            return None;
        }
        let mut payload = self.buf[start..end].to_vec();
        if let Some(m) = h.mask {
            for (i, b) in payload.iter_mut().enumerate() {
                *b ^= m[i & 3];
            }
        }
        self.pos = end;
        Some(payload)
    }
}

fn ws_encode(payload: Vec<u8>, mask: Option<[u8; 4]>) -> Vec<u8> {
    let mut f = Frame::message(payload, OpCode::Data(Data::Binary), true);
    f.header_mut().mask = mask;
    let mut out = Vec::with_capacity(f.len());
    f.format(&mut out).unwrap();
    out
}

/// Timing (stderr JSON): `setup_us` = corpus, keys, codec state; `handshake_us` = the HTTP/1.1
/// upgrade; `relay_us` = the message loop (steady state); `compressed` = zstd output bytes.
pub fn relay_pipeline(messages: usize, size: usize) -> i32 {
    let t0 = Instant::now();
    // 1. Setup.
    let corpus = log_corpus();
    let a = unhex(PEER_A);
    let b = unhex(PEER_B);
    let mut enc = Encoder::new(3).unwrap();
    // Explicit, though it is libzstd's level-3 default for input of unknown size (as in Pion).
    enc.set_parameter(CParameter::WindowLog(ZSTD_WINDOW_LOG))
        .unwrap();
    let mut dec = Decoder::new().unwrap();
    let mut relay_in = WsReader {
        buf: Vec::new(),
        pos: 0,
    };
    let mut client_in = WsReader {
        buf: Vec::new(),
        pos: 0,
    };
    let mut hasher = Sha256::new();
    let mut zbuf = vec![0u8; 1 << 17];
    let t_setup = Instant::now();
    // 2. Upgrade handshake.
    let req = format!(
        "GET /relay HTTP/1.1\r\nHost: relay.example.com\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\
         Sec-WebSocket-Key: {WS_KEY}\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: iroh-relay-v2, iroh-relay-v1\r\n\r\n"
    )
    .into_bytes();
    let mut hs = [httparse::EMPTY_HEADER; 16];
    let mut r = httparse::Request::new(&mut hs);
    if !matches!(r.parse(&req), Ok(httparse::Status::Complete(_)))
        || r.method != Some("GET")
        || r.path != Some("/relay")
    {
        return 1;
    }
    let key = header(r.headers, "sec-websocket-key")
        .unwrap_or("")
        .to_string();
    if !header(r.headers, "upgrade").is_some_and(|v| v.eq_ignore_ascii_case("websocket"))
        || !header(r.headers, "sec-websocket-protocol")
            .is_some_and(|v| v.split(',').any(|p| p.trim() == "iroh-relay-v2"))
    {
        return 1;
    }
    let accept = tungstenite::handshake::derive_accept_key(key.as_bytes());
    let resp = format!(
        "HTTP/1.1 101 Switching Protocols\r\nupgrade: websocket\r\nsec-websocket-accept: {accept}\r\n\
         sec-websocket-protocol: iroh-relay-v2\r\nconnection: upgrade\r\n\r\n"
    )
    .into_bytes();
    let mut hs2 = [httparse::EMPTY_HEADER; 16];
    let mut rr = httparse::Response::new(&mut hs2);
    if !matches!(rr.parse(&resp), Ok(httparse::Status::Complete(_)))
        || rr.code != Some(101)
        || header(rr.headers, "sec-websocket-accept")
            != Some(tungstenite::handshake::derive_accept_key(WS_KEY.as_bytes()).as_str())
    {
        return 1;
    }
    println!(
        "upgrade request_sha256={} response_sha256={} accept={accept}",
        hex(&Sha256::digest(&req)),
        hex(&Sha256::digest(&resp))
    );
    // 3. Frames.
    let t_hs = Instant::now();
    let mut plain = 0usize;
    let mut wire = 0usize;
    let mut compressed = 0usize;
    for i in 0..messages {
        let off = ((i as i64 * 7919 * 61) % (1048576 - size as i64)) as usize;
        // Client: compress + flush, frame for peer B, mask.
        let mut frame = Vec::with_capacity(size / 4 + 64);
        frame.push(4u8);
        frame.extend_from_slice(&b);
        frame.push(0);
        let chunk = &corpus[off..off + size];
        let mut input = InBuffer::around(chunk);
        while input.pos < chunk.len() {
            let mut out = OutBuffer::around(&mut zbuf[..]);
            enc.run(&mut input, &mut out).unwrap();
            let n = out.pos();
            frame.extend_from_slice(&zbuf[..n]);
        }
        loop {
            let mut out = OutBuffer::around(&mut zbuf[..]);
            let left = enc.flush(&mut out).unwrap();
            let n = out.pos();
            frame.extend_from_slice(&zbuf[..n]);
            if left == 0 {
                break;
            }
        }
        compressed += frame.len() - 34;
        let mask = ((i as u64 * 2654435761) & 0xffff_ffff) as u32;
        let up = ws_encode(frame, Some(mask.to_be_bytes()));
        wire += up.len();
        // Relay: decode, check, forward to B as coming from A.
        relay_in.feed(&up);
        let Some(got) = relay_in.next(true) else {
            return 2;
        };
        if got.len() < 34 || got[0] != 4 || got[1..33] != b[..] {
            return 3;
        }
        let mut fwd = Vec::with_capacity(got.len());
        fwd.push(6u8);
        fwd.extend_from_slice(&a);
        fwd.extend_from_slice(&got[33..]);
        let down = ws_encode(fwd, None);
        wire += down.len();
        // Client B: decode, unwrap, decompress, hash.
        client_in.feed(&down);
        let Some(msg) = client_in.next(false) else {
            return 4;
        };
        if msg.len() < 34 || msg[0] != 6 || msg[1..33] != a[..] {
            return 5;
        }
        let contents = &msg[34..];
        let mut input = InBuffer::around(contents);
        loop {
            let mut out = OutBuffer::around(&mut zbuf[..]);
            if dec.run(&mut input, &mut out).is_err() {
                return 6;
            }
            let n = out.pos();
            hasher.update(&zbuf[..n]);
            plain += n;
            if input.pos == contents.len() && n < zbuf.len() {
                break;
            }
        }
    }
    let t_end = Instant::now();
    let total = (t_end - t0).as_nanos();
    println!(
        "relay messages={messages} plain_bytes={plain} sha256={}",
        hex(&hasher.finalize())
    );
    eprintln!(
        "{{\"total_ns\":{total},\"setup_us\":{},\"handshake_us\":{},\"relay_us\":{},\"ops\":{messages},\"wire_bytes\":{wire},\"compressed\":{compressed}}}",
        (t_setup - t0).as_micros(),
        (t_hs - t_setup).as_micros(),
        (t_end - t_hs).as_micros()
    );
    0
}
