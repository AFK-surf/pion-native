#!/usr/bin/env python3
"""Alternating head-to-head runner for the `packages/keyring` benchmarks.

Runs every workload `--rounds` times per implementation, alternating which implementation goes
first each round, in a fresh directory per run, and requires every run's stdout (counts and
SHA-256 digests of every secret read) to be byte-identical across implementations and rounds.
Timings come from the single JSON object each run prints last on stderr. The `keychain`
workload (macOS only, `--keychain`) uses a fresh random service name per run and deletes every
item it creates.

usage: bench_compare.py --pion ./keyring_bench --rust ./keyring_bench_rust [--rounds 11]
           [--workdir DIR] [--keychain] [--md-out out.md] [--json-out out.json]
"""

import argparse
import hashlib
import json
import os
import platform
import secrets
import shutil
import statistics
import subprocess
import tempfile

# (workload, args)
WORKLOADS = [
    ("file set (overwrite 64 B: flock, O_EXCL temp, fsync, renameat, fsync root, zero old) x2,000", ["set", "2000"]),
    ("file get 64 B x20,000", ["get", "20000"]),
    ("file exists (fstatat, half misses) x50,000", ["exists", "50000"]),
    ("file set + get + delete cycle x1,000", ["cycle", "1000"]),
]
KEYCHAIN = ("macOS login keychain set + get + delete x200", ["keychain", "200"])


def run(binary, mode_args, workdir):
    d = tempfile.mkdtemp(prefix="run-", dir=workdir)
    try:
        cmd = [binary, mode_args[0], d] + mode_args[1:]
        if mode_args[0] == "keychain":
            cmd.append(secrets.token_hex(8))
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if p.returncode != 0:
            raise SystemExit(f"{' '.join(cmd)} failed ({p.returncode}): {p.stderr.decode(errors='replace')}")
        err = p.stderr.decode().strip().splitlines()
        extra = [line for line in err[:-1]]
        return p.stdout, json.loads(err[-1]), extra
    finally:
        shutil.rmtree(d, ignore_errors=True)


def fmt_ns(ns):
    if ns >= 1e6:
        return f"{ns / 1e6:.2f} ms"
    if ns >= 1e3:
        return f"{ns / 1e3:.2f} µs"
    return f"{ns:.0f} ns"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--pion", required=True)
    ap.add_argument("--rust", required=True)
    ap.add_argument("--rounds", type=int, default=11)
    ap.add_argument("--workdir", default=None, help="filesystem to run on (default: $TMPDIR)")
    ap.add_argument("--only", default=None, help="comma-separated workload modes to run")
    ap.add_argument("--keychain", action="store_true", help="also time the macOS login keychain")
    ap.add_argument("--md-out")
    ap.add_argument("--json-out")
    a = ap.parse_args()
    bins = {"pion": a.pion, "rust": a.rust}
    workdir = tempfile.mkdtemp(prefix="pion-keyring-bench-", dir=a.workdir)
    only = set(a.only.split(",")) if a.only else None
    results = []
    try:
        for wname, wargs in WORKLOADS + ([KEYCHAIN] if a.keychain else []):
            if only and wargs[0] not in only:
                continue
            samples = {"pion": [], "rust": []}
            notes = set()
            ref = None
            for r in range(a.rounds):
                order = ["pion", "rust"] if r % 2 == 0 else ["rust", "pion"]
                for impl in order:
                    out, m, extra = run(bins[impl], wargs, workdir)
                    for line in extra:
                        notes.add(f"{impl}: {line}")
                    if ref is None:
                        ref = out
                    elif out != ref:
                        raise SystemExit(f"stdout mismatch in {wname} ({impl}):\n{out!r}\n!=\n{ref!r}")
                    samples[impl].append(m["ns_per_op"])
            row = {"workload": wname, "stdout": ref.decode().strip(),
                   "stdout_sha256": hashlib.sha256(ref).hexdigest(), "notes": sorted(notes), "impls": {}}
            for impl, ss in samples.items():
                row["impls"][impl] = {"median_ns": statistics.median(ss), "min_ns": min(ss), "max_ns": max(ss),
                                      "samples": ss}
            row["speed_vs_rust"] = row["impls"]["rust"]["median_ns"] / row["impls"]["pion"]["median_ns"]
            results.append(row)
            print(f"{wname}: pion {fmt_ns(row['impls']['pion']['median_ns'])}/op, "
                  f"rust {fmt_ns(row['impls']['rust']['median_ns'])}/op, "
                  f"pion speed {row['speed_vs_rust']:.3f}x", flush=True)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)

    fs_note = a.workdir or os.environ.get("TMPDIR", "/tmp")
    lines = [f"Host: {platform.system()} {platform.machine()} ({platform.platform()}), "
             f"{a.rounds} alternating rounds, fresh directory per run under {fs_note}.", "",
             "| Workload | Pion median / op | Pion min | Rust median / op | Rust min | Pion speed vs Rust |",
             "|---|---:|---:|---:|---:|---:|"]
    for row in results:
        p, r = row["impls"]["pion"], row["impls"]["rust"]
        lines.append(f"| {row['workload']} | {fmt_ns(p['median_ns'])} | {fmt_ns(p['min_ns'])} | "
                     f"{fmt_ns(r['median_ns'])} | {fmt_ns(r['min_ns'])} | {row['speed_vs_rust']:.3f}x |")
    lines += ["", "Byte-identical stdout per workload:", ""]
    for row in results:
        lines.append(f"- {row['workload']}: `{row['stdout']}` (stdout SHA-256 `{row['stdout_sha256'][:16]}…`)")
        for n in row["notes"]:
            lines.append(f"  - {n}")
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
