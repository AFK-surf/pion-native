//! Head-to-head twin of `../pion` for `packages/zstd`: the same five operations (six modes:
//! streaming decompression two ways) through the Rust `zstd` crate (0.13.3) over the same
//! system libzstd (`pkg-config` feature).
//!
//! usage: zstd_bench_rust c1|c3|s3w21|d|sd|sdi <in> <iters> <out>
//!
//! `c1` / `c3`: `zstd::bulk::compress` at level 1 / 3. `s3w21`: `zstd::stream::raw::Encoder`
//! at level 3 with `WindowLog(21)`, fed 64 KiB pieces, then `finish`. `d`:
//! `zstd::bulk::decompress` with a 256 MiB capacity limit. `sd`: `zstd::stream::raw::Decoder`
//! (window limit 2^27) fed 64 KiB input pieces with a 128 KiB output buffer, appended to a Vec
//! sized up front. `sdi`: the same decoder writing straight into a zeroed Vec of the expected
//! size (the rest of it as room each step). Each mode runs `iters` times, writes the last result
//! to `<out>`, prints the sizes on stdout and one JSON timing object on stderr.

use std::time::Instant;
use zstd::stream::raw::{CParameter, DParameter, Decoder, Encoder, InBuffer, Operation, OutBuffer};

const PIECE: usize = 64 * 1024;
const STEP: usize = 128 * 1024;
const MAX_OUTPUT: usize = 256 * 1024 * 1024;

fn die(msg: &str) -> ! {
    eprintln!("zstd_bench_rust: {msg}");
    std::process::exit(2)
}

fn stream_compress(src: &[u8]) -> Vec<u8> {
    let mut enc = Encoder::new(3).unwrap_or_else(|e| die(&e.to_string()));
    enc.set_parameter(CParameter::WindowLog(21)).unwrap_or_else(|e| die(&e.to_string()));
    let mut out = Vec::new();
    let mut buf = vec![0u8; zstd::zstd_safe::compress_bound(PIECE) + zstd::zstd_safe::CCtx::out_size()];
    for piece in src.chunks(PIECE) {
        let mut input = InBuffer::around(piece);
        while input.pos < piece.len() {
            let mut ob = OutBuffer::around(&mut buf[..]);
            enc.run(&mut input, &mut ob).unwrap_or_else(|e| die(&e.to_string()));
            let n = ob.pos();
            out.extend_from_slice(&buf[..n]);
        }
    }
    loop {
        let mut ob = OutBuffer::around(&mut buf[..]);
        let remaining = enc.finish(&mut ob, true).unwrap_or_else(|e| die(&e.to_string()));
        let n = ob.pos();
        out.extend_from_slice(&buf[..n]);
        if remaining == 0 {
            break;
        }
    }
    out
}

fn stream_decompress(frame: &[u8], expect: usize) -> Vec<u8> {
    let mut dec = Decoder::new().unwrap_or_else(|e| die(&e.to_string()));
    dec.set_parameter(DParameter::WindowLogMax(27)).unwrap_or_else(|e| die(&e.to_string()));
    let mut out = Vec::with_capacity(expect);
    let mut buf = vec![0u8; STEP];
    let mut at = 0;
    loop {
        let end = (at + PIECE).min(frame.len());
        let mut input = InBuffer::around(&frame[at..end]);
        let mut ob = OutBuffer::around(&mut buf[..]);
        let hint = dec.run(&mut input, &mut ob).unwrap_or_else(|e| die(&e.to_string()));
        let n = ob.pos();
        out.extend_from_slice(&buf[..n]);
        at += input.pos;
        // 0: the frame is decoded and fully flushed.
        if at == frame.len() && hint == 0 {
            break;
        }
    }
    out
}

fn stream_decompress_into(frame: &[u8], expect: usize) -> Vec<u8> {
    let mut dec = Decoder::new().unwrap_or_else(|e| die(&e.to_string()));
    dec.set_parameter(DParameter::WindowLogMax(27)).unwrap_or_else(|e| die(&e.to_string()));
    let mut out = vec![0u8; expect];
    let mut got = 0;
    let mut at = 0;
    loop {
        let end = (at + PIECE).min(frame.len());
        let mut input = InBuffer::around(&frame[at..end]);
        let mut ob = OutBuffer::around(&mut out[got..]);
        let hint = dec.run(&mut input, &mut ob).unwrap_or_else(|e| die(&e.to_string()));
        let n = ob.pos();
        got += n;
        at += input.pos;
        if at == frame.len() && hint == 0 {
            break;
        }
        if n == 0 && input.pos == 0 {
            die("stalled");
        }
    }
    if got != expect {
        die("size mismatch");
    }
    out
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() < 5 {
        die("usage: zstd_bench_rust c1|c3|s3w21|d|sd|sdi <in> <iters> <out>");
    }
    let mode = args[1].as_str();
    let input = std::fs::read(&args[2]).unwrap_or_else(|e| die(&format!("{}: {e}", args[2])));
    let iters: u64 = args[3].parse().unwrap_or_else(|_| die("bad iters"));
    let expect = if mode == "d" || mode == "sd" || mode == "sdi" {
        zstd::bulk::decompress(&input, MAX_OUTPUT).unwrap_or_else(|e| die(&e.to_string())).len()
    } else {
        0
    };
    let mut last = Vec::new();
    let t0 = Instant::now();
    for _ in 0..iters {
        last = match mode {
            "c1" => zstd::bulk::compress(&input, 1).unwrap_or_else(|e| die(&e.to_string())),
            "c3" => zstd::bulk::compress(&input, 3).unwrap_or_else(|e| die(&e.to_string())),
            "s3w21" => stream_compress(&input),
            "d" => zstd::bulk::decompress(&input, MAX_OUTPUT).unwrap_or_else(|e| die(&e.to_string())),
            "sd" => stream_decompress(&input, expect),
            "sdi" => stream_decompress_into(&input, expect),
            _ => die(&format!("unknown mode {mode}")),
        };
    }
    let total_ns = t0.elapsed().as_nanos() as u64;
    std::fs::write(&args[4], &last).unwrap_or_else(|e| die(&e.to_string()));
    println!("{mode} in={} out={} iters={iters}", input.len(), last.len());
    eprintln!(
        "{{\"total_ns\":{total_ns},\"ops\":{iters},\"ns_per_op\":{},\"libzstd\":\"{}\"}}",
        total_ns / iters,
        zstd::zstd_safe::version_string()
    );
}
