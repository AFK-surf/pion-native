#!/usr/bin/env python3
"""Alternating head-to-head runner for the `packages/netwatch` benchmarks.

Runs every workload `--rounds` times per implementation, alternating which implementation goes
first each round, and requires every run's stdout (interface / address counts, default route
interface and the SHA-256 of a canonical state dump) to be byte-identical across implementations
and rounds. Timings come from the single JSON object each run prints on stderr; the reported
median / p95 are the medians over rounds of each run's per-operation median / p95.

usage: bench_compare.py --impl pion=./netwatch_bench --impl rust=./netwatch_bench_rust \
           [--rounds 5] [--md-out out.md] [--json-out out.json]
"""

import argparse
import hashlib
import json
import platform
import statistics
import subprocess

WORKLOADS = [
    # (name, args)
    ("snapshot x2000", ["snapshot", "2000"]),
    ("default_route x5000", ["default_route", "5000"]),
    ("monitor_open_poll_close x500", ["monitor", "500"]),
]


def run(cmd):
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if p.returncode != 0:
        raise SystemExit(f"{' '.join(cmd)} failed ({p.returncode}): {p.stderr.decode(errors='replace')}")
    err = p.stderr.decode().strip().splitlines()
    return p.stdout, json.loads(err[-1])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--impl", action="append", required=True, help="NAME=PATH")
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--baseline", default="rust")
    ap.add_argument("--extra", action="append", default=[], help="NAME=PATH:MODE:COUNT extra row (no ratio)")
    ap.add_argument("--md-out")
    ap.add_argument("--json-out")
    a = ap.parse_args()
    impls = [tuple(s.split("=", 1)) for s in a.impl]
    names = [n for n, _ in impls]
    results = []
    for wname, wargs in WORKLOADS:
        samples = {n: [] for n in names}
        stdout_ref = None
        for r in range(a.rounds):
            order = impls if r % 2 == 0 else list(reversed(impls))
            for name, path in order:
                out, m = run([path] + wargs)
                if stdout_ref is None:
                    stdout_ref = out
                elif out != stdout_ref:
                    raise SystemExit(f"stdout mismatch for {wname} ({name}):\n{out!r}\n!=\n{stdout_ref!r}")
                samples[name].append(m)
        row = {"workload": wname, "stdout": stdout_ref.decode().strip(),
               "stdout_sha256": hashlib.sha256(stdout_ref).hexdigest(), "impls": {}}
        for n in names:
            ss = samples[n]
            row["impls"][n] = {
                "median_us": statistics.median(s["median_ns"] for s in ss) / 1000,
                "p95_us": statistics.median(s["p95_ns"] for s in ss) / 1000,
                "mean_us": statistics.median(s["mean_ns"] for s in ss) / 1000,
            }
        base = row["impls"].get(a.baseline)
        if base:
            for n in names:
                row["impls"][n]["speedup_vs_" + a.baseline] = base["median_us"] / row["impls"][n]["median_us"]
        results.append(row)
        print(json.dumps(row))
    extras = []
    for spec in a.extra:
        name, rest = spec.split("=", 1)
        path, mode, count = rest.rsplit(":", 2)
        ss = [run([path, mode, count])[1] for _ in range(a.rounds)]
        extras.append({"name": name, "workload": f"{mode} x{count}",
                       "median_us": statistics.median(s["median_ns"] for s in ss) / 1000,
                       "p95_us": statistics.median(s["p95_ns"] for s in ss) / 1000})
    host = f"{platform.system()} {platform.machine()} ({platform.platform()})"
    lines = [f"Host: {host}, {a.rounds} alternating rounds; stdout byte-identical across implementations.", "",
             "| Workload | " + " | ".join(f"{n} median µs/op | {n} p95 µs/op" for n in names) +
             f" | {names[0]} vs {a.baseline} |",
             "| --- |" + " ---: |" * (2 * len(names) + 1)]
    for row in results:
        cells = []
        for n in names:
            cells += [f"{row['impls'][n]['median_us']:.1f}", f"{row['impls'][n]['p95_us']:.1f}"]
        sp = row["impls"][names[0]].get("speedup_vs_" + a.baseline, 1.0)
        lines.append(f"| {row['workload']} | " + " | ".join(cells) + f" | **{sp:.2f}x** |")
    for e in extras:
        lines.append(f"| {e['workload']} ({e['name']}) | {e['median_us']:.1f} | {e['p95_us']:.1f} |" +
                     " — |" * (2 * len(names) - 1))
    lines.append("")
    lines.append("stdout: " + "; ".join(f"`{r['stdout']}`" for r in results[:2]))
    md = "\n".join(lines)
    print(md)
    if a.md_out:
        open(a.md_out, "w").write(md + "\n")
    if a.json_out:
        json.dump({"host": host, "rounds": a.rounds, "results": results, "extras": extras},
                  open(a.json_out, "w"), indent=2)


if __name__ == "__main__":
    main()
