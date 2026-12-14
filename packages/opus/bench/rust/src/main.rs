//! Head-to-head twin of `../pion` for `packages/opus`: decodes the same corpus of 48 kHz stereo
//! Opus packets with the pure-Rust `opus-rs` decoder (a port of libopus 1.6).
//!
//! usage: opus_bench_rust decode <corpus> <packets> <pcm_out>
//!        opus_bench_rust decode16 <corpus> <packets> <pcm_out>
//!
//! The corpus is a sequence of `u16 LE length + packet` records. `decode` decodes `packets`
//! packets (cycling through the corpus) into one reused 20 ms float buffer and writes the float
//! samples of the first pass over the corpus to `pcm_out` (f32 LE, interleaved); `decode16`
//! also converts each frame to i16 (`round(x * 32768)`, saturated, as libopus's own pcm16
//! output) in a reused buffer and writes i16 LE. Both print the packet and sample counts on
//! stdout and one JSON timing object on stderr.

use std::time::Instant;

const FRAME: usize = 960;
const CHANNELS: usize = 2;

fn die(msg: &str) -> ! {
    eprintln!("opus_bench_rust: {msg}");
    std::process::exit(2)
}

fn load(path: &str) -> Vec<Vec<u8>> {
    let raw = std::fs::read(path).unwrap_or_else(|e| die(&format!("{path}: {e}")));
    let mut out = Vec::new();
    let mut at = 0;
    while at + 2 <= raw.len() {
        let n = u16::from_le_bytes([raw[at], raw[at + 1]]) as usize;
        at += 2;
        if at + n > raw.len() {
            die("truncated corpus");
        }
        out.push(raw[at..at + n].to_vec());
        at += n;
    }
    if out.is_empty() {
        die("empty corpus");
    }
    out
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() < 5 || (args[1] != "decode" && args[1] != "decode16") {
        die("usage: opus_bench_rust decode|decode16 <corpus> <packets> <pcm_out>");
    }
    let pcm16 = args[1] == "decode16";
    let corpus = load(&args[2]);
    let packets: usize = args[3].parse().unwrap_or_else(|_| die("bad packet count"));
    let mut dec = opus_rs::OpusDecoder::new(48_000, CHANNELS).unwrap_or_else(|e| die(e));
    let mut buf = vec![0f32; FRAME * CHANNELS];
    let mut ibuf = vec![0i16; FRAME * CHANNELS];
    let mut first = Vec::with_capacity(corpus.len() * FRAME * CHANNELS * 4);
    let mut samples: u64 = 0;
    let t0 = Instant::now();
    for i in 0..packets {
        let p = &corpus[i % corpus.len()];
        let n = match dec.decode(p, FRAME, &mut buf) {
            Ok(n) => n,
            Err(e) => die(&format!("packet {i}: {e}")),
        };
        samples += n as u64;
        if pcm16 {
            for (o, v) in ibuf[..n * CHANNELS].iter_mut().zip(&buf[..n * CHANNELS]) {
                *o = (v * 32768.0).round().clamp(-32768.0, 32767.0) as i16;
            }
            if i < corpus.len() {
                for v in &ibuf[..n * CHANNELS] {
                    first.extend_from_slice(&v.to_le_bytes());
                }
            }
        } else if i < corpus.len() {
            for v in &buf[..n * CHANNELS] {
                first.extend_from_slice(&v.to_le_bytes());
            }
        }
    }
    let total_ns = t0.elapsed().as_nanos() as u64;
    std::fs::write(&args[4], &first).unwrap_or_else(|e| die(&format!("{}: {e}", args[4])));
    println!("decode packets={packets} corpus={} samples_per_channel={samples}", corpus.len());
    eprintln!(
        "{{\"total_ns\":{total_ns},\"ops\":{packets},\"ns_per_op\":{}}}",
        total_ns / packets as u64
    );
}
