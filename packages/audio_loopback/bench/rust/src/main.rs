//! Head-to-head twin of `../pion` for `packages/audio_loopback`: the same capture pipeline in
//! safe Rust (no dependencies), built `--release` with fat LTO. A thread-safe stream like the
//! native one: the producer writes a sequence-locked ring of `AtomicU32` sample words (release
//! stores, acquire loads, no fences), a reader
//! `Mutex` serializes consumers, a feed `Mutex` serializes fed producers.
//!
//! usage: audio_loopback_bench_rust mono16|stereo32|speech16 <blocks> <pcm_out>
//!
//! Every arithmetic step matches the C bridge bit for bit (no fused multiply-adds, the same
//! operation order, `round_ties_even` for i16), so the PCM written to `pcm_out` is
//! byte-identical. Prints the block and frame counts on stdout and one JSON timing object on
//! stderr.

use std::sync::atomic::{AtomicU32, AtomicU64, Ordering};
use std::sync::Mutex;
use std::time::Instant;

const KEEP: usize = 250;

fn die(msg: &str) -> ! {
    eprintln!("audio_loopback_bench_rust: {msg}");
    std::process::exit(2)
}

struct Producer {
    src_rate: u32,
    src_channels: u32,
    phase: u32,
    phase_inc: u32,
    synth: Vec<f32>,
    synth_frames: u32,
    rel: u32,
    prev: [f32; 2],
    fill: u32,
    wslot: usize,
    wp: usize,
}

struct Stream {
    rate: u32,
    channels: u32,
    block_frames: u32,
    block_samples: u32,
    nblocks: u32,
    seq: Vec<AtomicU64>,
    data: Vec<AtomicU32>,
    head: AtomicU64,
    captured: AtomicU64,
    waiters: AtomicU32,
    frames_read: AtomicU64,
    frames_dropped: AtomicU64,
    producer: Mutex<Producer>,
    next: Mutex<u64>,
}

fn triangle(phase: u32) -> f32 {
    let u = (phase >> 8) as i32;
    let tri = if u < (1 << 23) { u * 2 - (1 << 23) } else { (3 << 23) - u * 2 };
    tri as f32 * (0.5f32 / 8388608.0f32)
}

fn to_i16(x: f32) -> i16 {
    if x.is_nan() {
        return 0;
    }
    let s = x * 32768.0f32;
    if s >= 32767.0 {
        32767
    } else if s <= -32768.0 {
        -32768
    } else {
        s.round_ties_even() as i16
    }
}

impl Stream {
    fn new(rate: u32, channels: u32, frame_ms: u32, ring_ms: u32, src_rate: u32, src_channels: u32, tone_hz: u32) -> Stream {
        let block_frames = rate / 1000 * frame_ms;
        let block_samples = block_frames * channels;
        let nblocks = ((ring_ms + frame_ms - 1) / frame_ms).max(2);
        let synth_frames = src_rate / 100;
        Stream {
            rate,
            channels,
            block_frames,
            block_samples,
            nblocks,
            seq: (0..nblocks).map(|_| AtomicU64::new(0)).collect(),
            data: (0..(nblocks * block_samples)).map(|_| AtomicU32::new(0)).collect(),
            head: AtomicU64::new(0),
            captured: AtomicU64::new(0),
            waiters: AtomicU32::new(0),
            frames_read: AtomicU64::new(0),
            frames_dropped: AtomicU64::new(0),
            producer: Mutex::new(Producer {
                src_rate,
                src_channels,
                phase: 0,
                phase_inc: (((tone_hz as u64) << 32) / src_rate as u64) as u32,
                synth: vec![0.0; (synth_frames * src_channels) as usize],
                synth_frames,
                rel: rate,
                prev: [0.0, 0.0],
                fill: 0,
                wslot: 0,
                wp: 0,
            }),
            next: Mutex::new(0),
        }
    }

    fn push_frame(&self, p: &mut Producer, a: f32, b: f32) {
        if p.fill == 0 {
            let n = self.head.load(Ordering::Relaxed);
            let slot = (n % self.nblocks as u64) as usize;
            self.seq[slot].store(2 * n + 1, Ordering::Relaxed);
            p.wslot = slot;
            p.wp = slot * self.block_samples as usize;
        }
        self.data[p.wp].store(a.to_bits(), Ordering::Release);
        if self.channels == 2 {
            self.data[p.wp + 1].store(b.to_bits(), Ordering::Release);
        }
        p.wp += self.channels as usize;
        p.fill += 1;
        if p.fill == self.block_frames {
            let n = self.head.load(Ordering::Relaxed);
            p.fill = 0;
            self.seq[p.wslot].store(2 * n + 2, Ordering::Release);
            self.head.store(n + 1, Ordering::SeqCst);
            self.captured.fetch_add(self.block_frames as u64, Ordering::Relaxed);
            if self.waiters.load(Ordering::SeqCst) != 0 {
                // A reader would be woken here (never in this single-threaded benchmark).
            }
        }
    }

    fn push_input(&self, p: &mut Producer, a: f32, b: f32) {
        let out_rate = self.rate;
        if p.src_rate == out_rate {
            self.push_frame(p, a, b);
            return;
        }
        while p.rel <= out_rate {
            if p.rel == out_rate {
                self.push_frame(p, a, b);
            } else {
                let t = p.rel as f32 / out_rate as f32;
                let oa = p.prev[0] + (a - p.prev[0]) * t;
                let ob = p.prev[1] + (b - p.prev[1]) * t;
                self.push_frame(p, oa, ob);
            }
            p.rel += p.src_rate;
        }
        p.rel -= out_rate;
        p.prev = [a, b];
    }

    fn feed_interleaved(&self, p: &mut Producer, frames: u32) {
        let nch = p.src_channels as usize;
        let inv = 1.0f32 / nch as f32;
        for i in 0..frames as usize {
            let x0 = p.synth[i * nch];
            let (a, b) = if self.channels == 2 {
                (x0, if nch >= 2 { p.synth[i * nch + 1] } else { x0 })
            } else if nch == 1 {
                (x0, 0.0)
            } else if nch == 2 {
                ((x0 + p.synth[i * nch + 1]) * 0.5f32, 0.0)
            } else {
                let mut s = x0;
                for c in 1..nch {
                    s += p.synth[i * nch + c];
                }
                (s * inv, 0.0)
            };
            self.push_input(p, a, b);
        }
    }

    fn synthetic_feed(&self, frames: u32) {
        let mut guard = self.producer.lock().unwrap();
        let p = &mut *guard;
        let ch = p.src_channels as usize;
        let mut left = frames;
        while left > 0 {
            let n = left.min(p.synth_frames);
            for i in 0..n as usize {
                for c in 0..ch {
                    p.synth[i * ch + c] = triangle(p.phase.wrapping_sub(c as u32 * 0x4000_0000));
                }
                p.phase = p.phase.wrapping_add(p.phase_inc);
            }
            self.feed_interleaved(p, n);
            left -= n;
        }
    }

    // Copies block `n` into `out`; true when it is complete and untorn.
    fn copy_block(&self, n: u64, out: &mut [u8], f32_out: bool) -> bool {
        let slot = (n % self.nblocks as u64) as usize;
        let want = 2 * n + 2;
        if self.seq[slot].load(Ordering::Acquire) != want {
            return false;
        }
        let src = &self.data[slot * self.block_samples as usize..(slot + 1) * self.block_samples as usize];
        if f32_out {
            for (d, s) in out.chunks_exact_mut(4).zip(src) {
                d.copy_from_slice(&s.load(Ordering::Acquire).to_le_bytes());
            }
        } else {
            for (d, s) in out.chunks_exact_mut(2).zip(src) {
                d.copy_from_slice(&to_i16(f32::from_bits(s.load(Ordering::Acquire))).to_le_bytes());
            }
        }
        self.seq[slot].load(Ordering::Relaxed) == want
    }

    // Non-blocking read of one block: frames per channel, or None when no block is ready.
    fn read(&self, out: &mut [u8], f32_out: bool) -> Option<u32> {
        let width = if f32_out { 4 } else { 2 };
        if out.len() < (self.block_samples * width) as usize {
            die("buffer too small");
        }
        let mut next = self.next.lock().unwrap();
        loop {
            let h = self.head.load(Ordering::SeqCst);
            if *next + (self.nblocks as u64) < h {
                let lost = h - self.nblocks as u64 - *next;
                self.frames_dropped.fetch_add(lost * self.block_frames as u64, Ordering::Relaxed);
                *next = h - self.nblocks as u64;
            }
            if *next < h {
                let n = *next;
                *next += 1;
                if self.copy_block(n, out, f32_out) {
                    self.frames_read.fetch_add(self.block_frames as u64, Ordering::Relaxed);
                    return Some(self.block_frames);
                }
                self.frames_dropped.fetch_add(self.block_frames as u64, Ordering::Relaxed);
                continue;
            }
            return None;
        }
    }
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() < 4 {
        die("usage: audio_loopback_bench_rust mono16|stereo32|speech16 <blocks> <pcm_out>");
    }
    let mode = args[1].as_str();
    let blocks: u32 = args[2].parse().unwrap_or(10000);
    let (out_rate, out_ch, src_rate, f32_out) = match mode {
        "mono16" => (48000, 1, 44100, false),
        "stereo32" => (48000, 2, 48000, true),
        "speech16" => (16000, 1, 48000, false),
        _ => die(&format!("unknown mode {mode}")),
    };
    let s = Stream::new(out_rate, out_ch, 20, 400, src_rate, 2, 440);
    let feed = src_rate / 50;
    let block_bytes = (s.block_samples * if f32_out { 4 } else { 2 }) as usize;
    let mut buf = vec![0u8; block_bytes];
    let mut kept = vec![0u8; KEEP * block_bytes];
    let mut read = 0usize;
    let t0 = Instant::now();
    for _ in 0..blocks {
        s.synthetic_feed(feed);
        while s.read(&mut buf, f32_out).is_some() {
            if read < KEEP {
                kept[read * block_bytes..(read + 1) * block_bytes].copy_from_slice(&buf);
            }
            read += 1;
        }
    }
    let total_ns = t0.elapsed().as_nanos() as u64;
    let keep_n = read.min(KEEP);
    std::fs::write(&args[3], &kept[..keep_n * block_bytes]).unwrap_or_else(|e| die(&format!("{}: {e}", args[3])));
    println!(
        "{mode} blocks_fed={blocks} blocks_read={read} frames={} dropped={}",
        s.frames_read.load(Ordering::Relaxed),
        s.frames_dropped.load(Ordering::Relaxed)
    );
    eprintln!(
        "{{\"total_ns\":{total_ns},\"ops\":{blocks},\"ns_per_op\":{},\"captured\":{}}}",
        total_ns / blocks as u64,
        s.captured.load(Ordering::Relaxed)
    );
}
