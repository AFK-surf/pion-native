#!/usr/bin/env python3
"""Alternating head-to-head runner for the `packages/opus` decode benchmark.

Writes the shared packet corpus once (Pion `opus_bench corpus`), then per workload runs each
implementation `--rounds` times, alternating which goes first, each decoding `--packets`
packets (cycling through the corpus) with one decoder. Every run's stdout (packet and sample
counts) must be byte-identical across implementations and rounds; each implementation's PCM of
the first pass must be byte-identical across its own rounds (stable checksum); and the two
implementations' PCM must agree to `--min-snr` dB over every packet that keeps the previous
packet's mode (mode-switch packets are reported one by one). Timings: the in-loop wall clock each run
prints on stderr (one JSON object, last line), plus the child's CPU time (user + sys, whole
process), which is robust to a busy host.

usage: bench_compare.py --pion ./opus_bench --rust ./opus_bench_rust [--rounds 11]
           [--packets 10000] [--min-snr 84] [--md-out out.md] [--json-out out.json]
"""

import argparse
import array
import hashlib
import json
import math
import os
import platform
import shutil
import statistics
import subprocess
import tempfile

# (workload, pion mode, rust mode, pcm sample type)
WORKLOADS = [
    ("decode float (f32 PCM)", "decode", "decode", "f"),
    ("decode pcm16 (i16 PCM)", "decode16", "decode16", "h"),
]


def run(cmd):
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    out, err = p.stdout, p.stderr
    if p.returncode != 0:
        raise SystemExit(f"{' '.join(cmd)} failed ({p.returncode}): {err.decode(errors='replace')}")
    lines = err.decode().strip().splitlines()
    return out, json.loads(lines[-1])


def run_timed(cmd):
    """Runs `cmd`, returning (stdout, timing json, child cpu seconds)."""
    before = os.times()
    out, m = run(cmd)
    after = os.times()
    cpu = (after.children_user - before.children_user) + (after.children_system - before.children_system)
    return out, m, cpu


def corpus_modes(path):
    """TOC mode of every corpus packet: 0 SILK, 1 Hybrid, 2 CELT."""
    with open(path, "rb") as f:
        raw = f.read()
    modes = []
    at = 0
    while at + 2 <= len(raw):
        n = raw[at] | (raw[at + 1] << 8)
        cfg = raw[at + 2] >> 3
        modes.append(0 if cfg < 12 else (1 if cfg < 16 else 2))
        at += 2 + n
    return modes


def energy(a, b, lo, hi):
    s = 0.0
    n = 0.0
    for i in range(lo, hi):
        x = float(a[i])
        d = x - float(b[i])
        s += x * x
        n += d * d
    return s, n


def db(s, n):
    return math.inf if n == 0.0 else 10.0 * math.log10(s / n)


def compare_pcm(ref_bytes, got_bytes, typecode, modes, frame):
    """SNR of `got` against `ref` over the packets that keep the previous packet's mode, and
    the per-packet SNR of each mode switch (where the decoders' transition smoothing differs)."""
    a = array.array(typecode)
    a.frombytes(ref_bytes)
    b = array.array(typecode)
    b.frombytes(got_bytes)
    if len(a) != len(b) or len(a) != len(modes) * frame:
        raise SystemExit(f"PCM length mismatch: {len(a)} vs {len(b)} samples ({len(modes)} packets)")
    s_all = n_all = 0.0
    switches = []
    for k in range(len(modes)):
        s, n = energy(a, b, k * frame, (k + 1) * frame)
        if k > 0 and modes[k] != modes[k - 1]:
            switches.append((k, "SILK Hybrid CELT".split()[modes[k - 1]] + "->" + "SILK Hybrid CELT".split()[modes[k]],
                             db(s, n)))
        else:
            s_all += s
            n_all += n
    return db(s_all, n_all), switches


def fmt_us(ns):
    return f"{ns / 1e3:.2f} µs"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--pion", required=True)
    ap.add_argument("--rust", required=True)
    ap.add_argument("--rounds", type=int, default=11)
    ap.add_argument("--packets", type=int, default=10000)
    ap.add_argument("--min-snr", type=float, default=84.0)
    ap.add_argument("--md-out")
    ap.add_argument("--json-out")
    a = ap.parse_args()
    bins = {"pion": a.pion, "rust": a.rust}
    work = tempfile.mkdtemp(prefix="pion-opus-bench-")
    results = []
    try:
        corpus = os.path.join(work, "corpus.bin")
        corpus_out, _ = run_corpus(a.pion, corpus)
        with open(corpus, "rb") as f:
            corpus_sha = hashlib.sha256(f.read()).hexdigest()
        modes = corpus_modes(corpus)
        libopus = None
        for wname, pmode, rmode, tc in WORKLOADS:
            impl_modes = {"pion": pmode, "rust": rmode}
            samples = {"pion": [], "rust": []}
            cpu = {"pion": [], "rust": []}
            pcm_sha = {"pion": None, "rust": None}
            pcm = {}
            ref = None
            for r in range(a.rounds):
                order = ["pion", "rust"] if r % 2 == 0 else ["rust", "pion"]
                for impl in order:
                    pcm_path = os.path.join(work, f"{impl}.pcm")
                    out, m, c = run_timed([bins[impl], impl_modes[impl], corpus, str(a.packets), pcm_path])
                    if ref is None:
                        ref = out
                    elif out != ref:
                        raise SystemExit(f"stdout mismatch in {wname} ({impl}):\n{out!r}\n!=\n{ref!r}")
                    with open(pcm_path, "rb") as f:
                        data = f.read()
                    h = hashlib.sha256(data).hexdigest()
                    if pcm_sha[impl] is None:
                        pcm_sha[impl] = h
                        pcm[impl] = data
                    elif h != pcm_sha[impl]:
                        raise SystemExit(f"{impl} PCM checksum changed between rounds in {wname}")
                    samples[impl].append(m["ns_per_op"])
                    cpu[impl].append(c * 1e9 / a.packets)
                    libopus = m.get("libopus", libopus)
            snr, switches = compare_pcm(pcm["rust"], pcm["pion"], tc, modes, 960 * 2)
            if snr < a.min_snr:
                raise SystemExit(f"{wname}: Pion vs opus-rs SNR {snr:.2f} dB < {a.min_snr} dB")
            row = {"workload": wname, "stdout": ref.decode().strip(), "snr_db": snr,
                   "mode_switches": [{"packet": k, "switch": w, "snr_db": v} for k, w, v in switches],
                   "pcm_sha256": pcm_sha, "impls": {}}
            for impl in ("pion", "rust"):
                ss = samples[impl]
                row["impls"][impl] = {"median_ns": statistics.median(ss), "min_ns": min(ss), "max_ns": max(ss),
                                      "cpu_median_ns": statistics.median(cpu[impl]), "samples": ss}
            row["speed_vs_rust"] = row["impls"]["rust"]["median_ns"] / row["impls"]["pion"]["median_ns"]
            row["cpu_speed_vs_rust"] = row["impls"]["rust"]["cpu_median_ns"] / row["impls"]["pion"]["cpu_median_ns"]
            results.append(row)
            print(f"{wname}: pion {fmt_us(row['impls']['pion']['median_ns'])}/packet, "
                  f"opus-rs {fmt_us(row['impls']['rust']['median_ns'])}/packet, "
                  f"pion speed {row['speed_vs_rust']:.2f}x, SNR {snr:.1f} dB", flush=True)
    finally:
        shutil.rmtree(work, ignore_errors=True)

    snr_txt = lambda s: "bit-identical" if math.isinf(s) else f"{s:.1f} dB"
    lines = [f"Host: {platform.system()} {platform.machine()} ({platform.platform()}), {libopus}; "
             f"{a.rounds} alternating rounds x {a.packets:,} packets (48 kHz stereo 20 ms), "
             f"corpus `{corpus_out.decode().strip()}` (SHA-256 `{corpus_sha[:16]}…`).", "",
             "| Workload | Pion median / packet | Pion min | Pion packets/s | opus-rs median / packet | opus-rs min "
             "| opus-rs packets/s | Pion speed vs opus-rs | CPU-time speed | PCM SNR vs opus-rs |",
             "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|"]
    for row in results:
        p, r = row["impls"]["pion"], row["impls"]["rust"]
        lines.append(f"| {row['workload']} | {fmt_us(p['median_ns'])} | {fmt_us(p['min_ns'])} | "
                     f"{1e9 / p['median_ns']:,.0f} | {fmt_us(r['median_ns'])} | {fmt_us(r['min_ns'])} | "
                     f"{1e9 / r['median_ns']:,.0f} | {row['speed_vs_rust']:.2f}x | {row['cpu_speed_vs_rust']:.2f}x | "
                     f"{snr_txt(row['snr_db'])} |")
    lines += ["", "PCM SNR vs opus-rs is over every packet that keeps the previous packet's mode. At a mode "
              "switch the two decoders smooth the transition differently (libopus is the RFC 6716 "
              "reference); those packets, per packet:", ""]
    for row in results:
        sw = ", ".join(f"#{m['packet']} {m['switch']} {snr_txt(m['snr_db'])}" for m in row["mode_switches"])
        lines.append(f"- {row['workload']}: {sw or 'none'}")
    lines += ["", "Identical stdout and stable PCM checksums per workload:", ""]
    for row in results:
        lines.append(f"- {row['workload']}: `{row['stdout']}`; PCM SHA-256 pion `{row['pcm_sha256']['pion'][:16]}…`, "
                     f"opus-rs `{row['pcm_sha256']['rust'][:16]}…`")
    md = "\n".join(lines) + "\n"
    print(md)
    if a.md_out:
        with open(a.md_out, "w") as f:
            f.write(md)
    if a.json_out:
        with open(a.json_out, "w") as f:
            json.dump(results, f, indent=2, default=str)


def run_corpus(pion, path):
    p = subprocess.run([pion, "corpus", path], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if p.returncode != 0:
        raise SystemExit(f"corpus failed: {p.stderr.decode(errors='replace')}")
    return p.stdout, None


if __name__ == "__main__":
    main()
