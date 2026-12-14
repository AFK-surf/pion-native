#!/usr/bin/env python3
"""Alternating head-to-head runner for the `packages/zstd` benchmark.

Writes the shared corpus once (Pion `zstd_bench corpus`), produces the frames the decompression
workloads read, then per workload runs one warmup and `--rounds` measured runs of each
implementation, alternating which goes first, each performing the operation `--iters` times.
Every run's stdout (mode, input and output sizes) must be byte-identical across implementations
and rounds, and every run's output file must have the same SHA-256 for both implementations
(compressed frames byte for byte; decompressed data equal to the corpus). Timings: the in-loop
wall clock each run prints on stderr (one JSON object, last line), plus the child's CPU time
(user + sys, whole process). Pion speed = Rust median / Pion median (>= 1 is faster).

usage: bench_compare.py --pion ./zstd_bench --rust ./zstd_bench_rust [--rounds 9] [--iters 40]
           [--bytes 1048576] [--min-speed 0.95] [--md-out out.md] [--json-out out.json]
"""

import argparse
import hashlib
import json
import os
import platform
import shutil
import statistics
import subprocess
import tempfile

# (workload, mode, input: "corpus" or the mode whose Pion output is the input frame)
WORKLOADS = [
    ("L1 one-shot compress", "c1", "corpus"),
    ("L3 one-shot compress", "c3", "corpus"),
    ("L3 window_log=21 streaming compress (64 KiB pieces)", "s3w21", "corpus"),
    ("one-shot decompress (L3 frame)", "d", "c3"),
    ("streaming decompress, a new buffer per 128 KiB step (64 KiB in, w21 frame)", "sd", "s3w21"),
    ("streaming decompress into the caller's buffer (64 KiB in, w21 frame)", "sdi", "s3w21"),
]


def run(cmd):
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if p.returncode != 0:
        raise SystemExit(f"{' '.join(cmd)} failed ({p.returncode}): {p.stderr.decode(errors='replace')}")
    return p.stdout, json.loads(p.stderr.decode().strip().splitlines()[-1])


def run_timed(cmd):
    before = os.times()
    out, m = run(cmd)
    after = os.times()
    cpu = (after.children_user - before.children_user) + (after.children_system - before.children_system)
    return out, m, cpu


def sha(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def fmt_ms(ns):
    return f"{ns / 1e6:.3f} ms"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--pion", required=True)
    ap.add_argument("--rust", required=True)
    ap.add_argument("--rounds", type=int, default=9)
    ap.add_argument("--iters", type=int, default=40)
    ap.add_argument("--bytes", type=int, default=1048576)
    ap.add_argument("--min-speed", type=float, default=0.95)
    ap.add_argument("--md-out")
    ap.add_argument("--json-out")
    a = ap.parse_args()
    bins = {"pion": a.pion, "rust": a.rust}
    work = tempfile.mkdtemp(prefix="pion-zstd-bench-")
    results = []
    libzstd = None
    try:
        corpus = os.path.join(work, "corpus.bin")
        p = subprocess.run([a.pion, "corpus", corpus, str(a.bytes)], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if p.returncode != 0:
            raise SystemExit(f"corpus failed: {p.stderr.decode(errors='replace')}")
        corpus_sha = sha(corpus)
        inputs = {"corpus": corpus}
        for mode in ("c3", "s3w21"):
            frame = os.path.join(work, f"{mode}.zst")
            run([a.pion, mode, corpus, "1", frame])
            inputs[mode] = frame
        for wname, mode, src in WORKLOADS:
            inp = inputs[src]
            samples = {"pion": [], "rust": []}
            cpu = {"pion": [], "rust": []}
            out_sha = {"pion": set(), "rust": set()}
            ref = None
            for r in range(a.rounds + 1):  # round 0 is the warmup
                order = ["pion", "rust"] if r % 2 == 0 else ["rust", "pion"]
                for impl in order:
                    out_path = os.path.join(work, f"{impl}.out")
                    out, m, c = run_timed([bins[impl], mode, inp, str(a.iters), out_path])
                    if ref is None:
                        ref = out
                    elif out != ref:
                        raise SystemExit(f"stdout mismatch in {wname} ({impl}):\n{out!r}\n!=\n{ref!r}")
                    out_sha[impl].add(sha(out_path))
                    seen = m.get("libzstd")
                    if libzstd is not None and seen != libzstd:
                        raise SystemExit(f"{impl} reports libzstd {seen!r}, another run {libzstd!r}: "
                                         "both sides must load the same library")
                    libzstd = seen
                    if r > 0:
                        samples[impl].append(m["ns_per_op"])
                        cpu[impl].append(c * 1e9 / a.iters)
            if len(out_sha["pion"]) != 1 or out_sha["pion"] != out_sha["rust"]:
                raise SystemExit(f"{wname}: output SHA-256 differs: {out_sha}")
            digest = out_sha["pion"].pop()
            if mode in ("d", "sd", "sdi") and digest != corpus_sha:
                raise SystemExit(f"{wname}: decompressed output is not the corpus")
            row = {"workload": wname, "mode": mode, "stdout": ref.decode().strip(), "output_sha256": digest,
                   "impls": {}}
            for impl in ("pion", "rust"):
                ss = samples[impl]
                row["impls"][impl] = {"median_ns": statistics.median(ss), "min_ns": min(ss), "max_ns": max(ss),
                                      "cpu_median_ns": statistics.median(cpu[impl]), "samples": ss}
            row["speed_vs_rust"] = row["impls"]["rust"]["median_ns"] / row["impls"]["pion"]["median_ns"]
            row["cpu_speed_vs_rust"] = row["impls"]["rust"]["cpu_median_ns"] / row["impls"]["pion"]["cpu_median_ns"]
            results.append(row)
            print(f"{wname}: pion {fmt_ms(row['impls']['pion']['median_ns'])}, rust "
                  f"{fmt_ms(row['impls']['rust']['median_ns'])}, pion speed {row['speed_vs_rust']:.3f}x "
                  f"(CPU {row['cpu_speed_vs_rust']:.3f}x)", flush=True)
    finally:
        shutil.rmtree(work, ignore_errors=True)

    lines = [f"Host: {platform.system()} {platform.machine()} ({platform.platform()}), libzstd {libzstd}; "
             f"1 warmup + {a.rounds} alternating rounds x {a.iters} operations on a {a.bytes:,}-byte mixed "
             f"log / JSON / text corpus (SHA-256 `{corpus_sha[:16]}…`).", "",
             "| Workload | Output | Pion median / op | Pion min | Rust `zstd` median / op | Rust min "
             "| Pion speed vs Rust | CPU-time speed | Output SHA-256 (both) |",
             "|---|---|---:|---:|---:|---:|---:|---:|---|"]
    for row in results:
        p, r = row["impls"]["pion"], row["impls"]["rust"]
        lines.append(f"| {row['workload']} | `{row['stdout']}` | {fmt_ms(p['median_ns'])} | {fmt_ms(p['min_ns'])} | "
                     f"{fmt_ms(r['median_ns'])} | {fmt_ms(r['min_ns'])} | {row['speed_vs_rust']:.3f}x | "
                     f"{row['cpu_speed_vs_rust']:.3f}x | `{row['output_sha256'][:16]}…` |")
    md = "\n".join(lines) + "\n"
    print(md)
    if a.md_out:
        with open(a.md_out, "w") as f:
            f.write(md)
    if a.json_out:
        with open(a.json_out, "w") as f:
            json.dump(results, f, indent=2)
    slow = [row["workload"] for row in results if row["speed_vs_rust"] < a.min_speed]
    if slow:
        raise SystemExit(f"below {a.min_speed}x Rust: {', '.join(slow)}")


if __name__ == "__main__":
    main()
