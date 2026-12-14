#!/usr/bin/env python3
"""Alternating head-to-head runner for the `packages/audio_loopback` pipeline benchmark.

Per workload, runs each implementation `--rounds` times, alternating which goes first, each
producing and reading `--blocks` 20 ms blocks. Every run's stdout (block / frame / drop counts)
must be byte-identical across implementations and rounds, and the PCM each writes (its first
250 blocks) must have the same SHA-256 for both implementations and every round. Timings: the
in-loop wall clock each run prints on stderr (one JSON object, last line) and the child's CPU
time (user + sys, whole process), which is robust to a busy host.

usage: bench_compare.py --pion ./audio_loopback_bench --rust ./audio_loopback_bench_rust
           [--rounds 11] [--blocks 20000] [--md-out out.md] [--json-out out.json]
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

WORKLOADS = [
    ("mono16", "44.1 kHz stereo -> 48 kHz mono i16"),
    ("stereo32", "48 kHz stereo -> 48 kHz stereo f32"),
    ("speech16", "48 kHz stereo -> 16 kHz mono i16"),
]


def run_timed(cmd):
    before = os.times()
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    after = os.times()
    if p.returncode != 0:
        raise SystemExit(f"{' '.join(cmd)} failed ({p.returncode}): {p.stderr.decode(errors='replace')}")
    cpu = (after.children_user - before.children_user) + (after.children_system - before.children_system)
    return p.stdout, json.loads(p.stderr.decode().strip().splitlines()[-1]), cpu


def fmt_us(ns):
    return f"{ns / 1e3:.2f} µs"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--pion", required=True)
    ap.add_argument("--rust", required=True)
    ap.add_argument("--rounds", type=int, default=11)
    ap.add_argument("--blocks", type=int, default=20000)
    ap.add_argument("--md-out")
    ap.add_argument("--json-out")
    a = ap.parse_args()
    bins = {"pion": a.pion, "rust": a.rust}
    work = tempfile.mkdtemp(prefix="pion-audio-loopback-bench-")
    results = []
    try:
        for mode, desc in WORKLOADS:
            wall = {"pion": [], "rust": []}
            cpu = {"pion": [], "rust": []}
            ref_out = None
            ref_sha = None
            for r in range(a.rounds):
                order = ["pion", "rust"] if r % 2 == 0 else ["rust", "pion"]
                for impl in order:
                    pcm_path = os.path.join(work, f"{impl}.pcm")
                    out, m, c = run_timed([bins[impl], mode, str(a.blocks), pcm_path])
                    with open(pcm_path, "rb") as f:
                        sha = hashlib.sha256(f.read()).hexdigest()
                    if ref_out is None:
                        ref_out, ref_sha = out, sha
                    if out != ref_out:
                        raise SystemExit(f"stdout mismatch in {mode} ({impl}):\n{out!r}\n!=\n{ref_out!r}")
                    if sha != ref_sha:
                        raise SystemExit(f"PCM SHA-256 mismatch in {mode} ({impl}): {sha} != {ref_sha}")
                    wall[impl].append(m["ns_per_op"])
                    cpu[impl].append(c * 1e9 / a.blocks)
            row = {"workload": mode, "description": desc, "stdout": ref_out.decode().strip(), "pcm_sha256": ref_sha,
                   "impls": {}}
            for impl in ("pion", "rust"):
                ss = wall[impl]
                row["impls"][impl] = {"median_ns": statistics.median(ss), "min_ns": min(ss), "max_ns": max(ss),
                                      "cpu_median_ns": statistics.median(cpu[impl]), "samples": ss}
            row["speed_vs_rust"] = row["impls"]["rust"]["median_ns"] / row["impls"]["pion"]["median_ns"]
            row["cpu_speed_vs_rust"] = row["impls"]["rust"]["cpu_median_ns"] / row["impls"]["pion"]["cpu_median_ns"]
            results.append(row)
            print(f"{mode}: pion {fmt_us(row['impls']['pion']['median_ns'])}/block, "
                  f"rust {fmt_us(row['impls']['rust']['median_ns'])}/block, "
                  f"pion speed {row['speed_vs_rust']:.2f}x", flush=True)
    finally:
        shutil.rmtree(work, ignore_errors=True)

    lines = [f"Host: {platform.system()} {platform.machine()} ({platform.platform()}); {a.rounds} alternating "
             f"rounds x {a.blocks:,} blocks of 20 ms (one block = 20 ms of source produced, then read back).", "",
             "| Workload | Pion median / block | Pion min | Rust median / block | Rust min | Pion speed vs Rust "
             "| CPU-time speed | Realtime factor (Pion) |",
             "|---|---:|---:|---:|---:|---:|---:|---:|"]
    for row in results:
        p, r = row["impls"]["pion"], row["impls"]["rust"]
        lines.append(f"| `{row['workload']}` {row['description']} | {fmt_us(p['median_ns'])} | {fmt_us(p['min_ns'])} "
                     f"| {fmt_us(r['median_ns'])} | {fmt_us(r['min_ns'])} | {row['speed_vs_rust']:.2f}x "
                     f"| {row['cpu_speed_vs_rust']:.2f}x | {20e6 / p['median_ns']:,.0f}x |")
    lines += ["", "Identical stdout and byte-identical PCM (first 250 blocks) from both implementations:", ""]
    for row in results:
        lines.append(f"- `{row['stdout']}`; PCM SHA-256 `{row['pcm_sha256'][:16]}…`")
    md = "\n".join(lines) + "\n"
    print(md)
    if a.md_out:
        with open(a.md_out, "w") as f:
            f.write(md)
    if a.json_out:
        with open(a.json_out, "w") as f:
            json.dump(results, f, indent=2)


if __name__ == "__main__":
    main()
