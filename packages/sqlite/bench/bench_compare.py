#!/usr/bin/env python3
"""Alternating head-to-head runner for the `packages/sqlite` benchmarks.

Runs every workload `--rounds` times per implementation, alternating which implementation goes
first each round, on a fresh database file per run, and requires every run's stdout (row counts,
commits and the SHA-256 of every row frame) to be byte-identical across implementations, modes
and rounds. Timings come from the single JSON object each run prints on stderr.

usage: bench_compare.py --pion ./sqlite_bench --rust ./sqlite_bench_rust [--rounds 9]
           [--md-out out.md] [--json-out out.json]
"""

import argparse
import hashlib
import json
import os
import platform
import statistics
import subprocess
import tempfile

LOOKUPS = "50000"
WRITE = ["10000", "100"]
BULK_ITERS = "30"
BACKUP_ITERS = "15"

# (workload, [(label, impl, mode, args)], metric)
WORKLOADS = [
    ("Point lookup x50,000 (prepared, by primary key)", [
        ("pion query_all_binary", "pion", "point", [LOOKUPS]),
        ("pion step+column_*", "pion", "point-step", [LOOKUPS]),
        ("rust rusqlite", "rust", "point", [LOOKUPS]),
        ("rust rusqlite FULLMUTEX", "rust", "point-fm", [LOOKUPS]),
    ], "total_ns"),
    ("Batch write 10,000 rows in 100 txns (commit hook on)", [
        ("pion execute(Params)", "pion", "write", WRITE),
        ("rust rusqlite", "rust", "write", WRITE),
        ("rust rusqlite FULLMUTEX", "rust", "write-fm", WRITE),
    ], "total_ns"),
    ("Bulk read 10,000 rows x 5 cols into a binary frame (median of 30)", [
        ("pion query_all_binary", "pion", "bulk", [BULK_ITERS]),
        ("pion step+column_*", "pion", "bulk-step", [BULK_ITERS]),
        ("rust rusqlite", "rust", "bulk", [BULK_ITERS]),
        ("rust rusqlite FULLMUTEX", "rust", "bulk-fm", [BULK_ITERS]),
    ], "median_iter_ns"),
    ("Online backup of a 13 MB database into :memory:, 100 pages per step (median of 15)", [
        ("pion backup_to", "pion", "backup", [BACKUP_ITERS]),
        ("rust rusqlite Backup", "rust", "backup", [BACKUP_ITERS]),
        ("rust rusqlite Backup FULLMUTEX", "rust", "backup-fm", [BACKUP_ITERS]),
    ], "median_iter_ns"),
    ("Online backup of a 13 MB database into :memory:, all pages in one step (median of 15)", [
        ("pion backup_to", "pion", "backup-all", [BACKUP_ITERS]),
        ("rust rusqlite Backup", "rust", "backup-all", [BACKUP_ITERS]),
        ("rust rusqlite Backup FULLMUTEX", "rust", "backup-all-fm", [BACKUP_ITERS]),
    ], "median_iter_ns"),
    ("Point lookup x50,000 under a budget (progress handler every 1000)", [
        ("pion query_all_binary+budget", "pion", "budget", [LOOKUPS]),
        ("rust rusqlite+progress_handler", "rust", "budget", [LOOKUPS]),
    ], "total_ns"),
]


def run(cmd):
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if p.returncode != 0:
        raise SystemExit(f"{' '.join(cmd)} failed ({p.returncode}): {p.stderr.decode(errors='replace')}")
    return p.stdout, json.loads(p.stderr.decode().strip().splitlines()[-1])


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
    ap.add_argument("--rounds", type=int, default=9)
    ap.add_argument("--md-out")
    ap.add_argument("--json-out")
    a = ap.parse_args()
    bins = {"pion": a.pion, "rust": a.rust}
    results = []
    with tempfile.TemporaryDirectory(prefix="pion-sqlite-bench-") as tmp:
        seq = 0
        for wname, variants, metric in WORKLOADS:
            samples = {v[0]: [] for v in variants}
            ref = None
            for r in range(a.rounds):
                order = variants if r % 2 == 0 else list(reversed(variants))
                for label, impl, mode, args in order:
                    seq += 1
                    db = os.path.join(tmp, f"run{seq}.db")
                    out, m = run([bins[impl], mode, db] + args)
                    for suffix in ("", "-wal", "-shm"):
                        if os.path.exists(db + suffix):
                            os.remove(db + suffix)
                    if ref is None:
                        ref = out
                    elif out != ref:
                        raise SystemExit(f"stdout mismatch in {wname} ({label}):\n{out!r}\n!=\n{ref!r}")
                    samples[label].append(m[metric])
            row = {"workload": wname, "metric": metric, "stdout": ref.decode().strip(),
                   "stdout_sha256": hashlib.sha256(ref).hexdigest(), "impls": {}}
            for label, _, _, _ in variants:
                ss = samples[label]
                row["impls"][label] = {"median_ns": statistics.median(ss), "min_ns": min(ss),
                                       "max_ns": max(ss), "samples": ss}
            results.append(row)
            print(f"{wname}: " + ", ".join(
                f"{k} {fmt_ns(v['median_ns'])}" for k, v in row["impls"].items()), flush=True)

    lines = [f"Host: {platform.system()} {platform.machine()} ({platform.platform()}), "
             f"{a.rounds} alternating rounds, fresh database file per run, "
             "WAL + synchronous=NORMAL + secure_delete=OFF, same system libsqlite3.", "",
             "| Workload | Implementation | Median | Min | vs rusqlite default (NO_MUTEX) | vs rusqlite FULLMUTEX |",
             "|---|---|---:|---:|---:|---:|"]
    for row in results:
        imp = row["impls"]
        rust = [v for k, v in imp.items() if k.startswith("rust") and "FULLMUTEX" not in k][0]["median_ns"]
        fm = [v for k, v in imp.items() if k.endswith("FULLMUTEX")]
        fm = fm[0]["median_ns"] if fm else None
        for k, v in imp.items():
            r1 = "—" if k.startswith("rust") else f"{rust / v['median_ns']:.2f}x"
            r2 = "—" if (k.startswith("rust") or fm is None) else f"{fm / v['median_ns']:.2f}x"
            lines.append(f"| {row['workload']} | {k} | {fmt_ns(v['median_ns'])} | {fmt_ns(v['min_ns'])} | {r1} | {r2} |")
    point = {k.split()[0]: v["median_ns"] for k, v in results[0]["impls"].items()
             if "step" not in k and "FULLMUTEX" not in k}
    budget = {k.split()[0]: v["median_ns"] for k, v in results[-1]["impls"].items()}
    lines += ["", "Budget overhead on 50,000 point lookups (budget median / plain median - 1): " +
              ", ".join(f"{k} {100 * (budget[k] / point[k] - 1):+.1f}%" for k in ("pion", "rust")), "",
              "Byte-identical stdout per workload (SHA-256 of every row frame):", ""]
    for row in results:
        lines.append(f"- {row['workload']}: `{row['stdout']}`")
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
