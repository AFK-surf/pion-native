#!/usr/bin/env python3
"""Alternating head-to-head runner for the `packages/udp` loopback benchmarks.

Runs every workload `--rounds` times per implementation, alternating which implementation goes
first each round, and requires every run's stdout (datagram/byte counts and the SHA-256 of all
received payload bytes) to be byte-identical across implementations and rounds. Timings come from
the single JSON object each run prints on stderr.

usage: bench_compare.py --impl pion=./udp_bench --impl rust=./udp_bench_rust \
           [--rounds 7] [--families 4,6] [--md-out out.md] [--json-out out.json]
"""

import argparse
import hashlib
import json
import platform
import statistics
import subprocess
import sys

WORKLOADS = [
    # (name, args, kind)
    ("pingpong 64B x10000", ["pingpong", "{fam}", "10000", "64"], "rtt"),
    ("pingpong 1200B x10000", ["pingpong", "{fam}", "10000", "1200"], "rtt"),
    ("burst 1200B x50000 single", ["burst", "{fam}", "50000", "1200", "single"], "burst"),
    ("burst 1200B x50000 gso", ["burst", "{fam}", "50000", "1200", "gso"], "burst"),
]
COUNT = {"burst": 50000}
SIZE = 1200


def run(cmd):
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if p.returncode != 0:
        raise SystemExit(f"{' '.join(cmd)} failed ({p.returncode}): {p.stderr.decode(errors='replace')}")
    err = p.stderr.decode().strip().splitlines()
    return p.stdout, json.loads(err[-1])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--impl", action="append", required=True, help="NAME=PATH")
    ap.add_argument("--rounds", type=int, default=7)
    ap.add_argument("--families", default="4,6")
    ap.add_argument("--baseline", default="rust")
    ap.add_argument("--extra", action="append", default=[], help="NAME=PATH:MODE extra burst mode (no ratio)")
    ap.add_argument("--md-out")
    ap.add_argument("--json-out")
    a = ap.parse_args()
    impls = [tuple(s.split("=", 1)) for s in a.impl]
    names = [n for n, _ in impls]
    results = []
    burst_stdout = {}
    for fam in a.families.split(","):
        for wname, wargs, kind in WORKLOADS:
            args = [x.replace("{fam}", fam) for x in wargs]
            samples = {n: [] for n in names}
            stdout_ref = None
            for r in range(a.rounds):
                order = impls if r % 2 == 0 else list(reversed(impls))
                for name, path in order:
                    out, m = run([path] + args)
                    if stdout_ref is None:
                        stdout_ref = out
                    elif out != stdout_ref:
                        raise SystemExit(
                            f"stdout mismatch for {wname} v{fam} ({name}):\n{out!r}\n!=\n{stdout_ref!r}")
                    samples[name].append(m)
            if kind == "burst":
                prev = burst_stdout.setdefault(fam, stdout_ref)
                if prev != stdout_ref:
                    raise SystemExit(f"burst stdout differs between modes for v{fam}")
            row = {"family": f"v{fam}", "workload": wname, "kind": kind,
                   "stdout": stdout_ref.decode().strip(),
                   "stdout_sha256": hashlib.sha256(stdout_ref).hexdigest(), "impls": {}}
            for n in names:
                ss = samples[n]
                if kind == "rtt":
                    med = statistics.median(s["median_ns"] for s in ss)
                    row["impls"][n] = {
                        "median_rtt_us": med / 1000,
                        "best_round_rtt_us": min(s["median_ns"] for s in ss) / 1000,
                        "p95_rtt_us": statistics.median(s["p95_ns"] for s in ss) / 1000,
                        "p99_rtt_us": statistics.median(s["p99_ns"] for s in ss) / 1000,
                        "us_per_op": statistics.median(s["total_ns"] for s in ss) / 10000 / 1000,
                        "rounds_median_rtt_us": [s["median_ns"] / 1000 for s in ss],
                    }
                else:
                    tot = statistics.median(s["total_ns"] for s in ss)
                    row["impls"][n] = {
                        "total_ms": tot / 1e6,
                        "min_total_ms": min(s["total_ns"] for s in ss) / 1e6,
                        "pps": COUNT["burst"] / (tot / 1e9),
                        "mb_per_s": COUNT["burst"] * SIZE / (tot / 1e9) / 1e6,
                        "per_burst": ss[0]["per_burst"],
                        "gro": ss[0]["gro"],
                        "rounds_total_ms": [s["total_ns"] / 1e6 for s in ss],
                    }
            base = row["impls"].get(a.baseline)
            for n in names:
                d = row["impls"][n]
                if base is None:
                    continue
                # speed ratio vs baseline: > 1.0 means faster than the baseline.
                if kind == "rtt":
                    d["speed_vs_" + a.baseline] = base["median_rtt_us"] / d["median_rtt_us"]
                    d["best_round_speed_vs_" + a.baseline] = base["best_round_rtt_us"] / d["best_round_rtt_us"]
                else:
                    d["speed_vs_" + a.baseline] = base["total_ms"] / d["total_ms"]
                    d["best_round_speed_vs_" + a.baseline] = base["min_total_ms"] / d["min_total_ms"]
            results.append(row)
            print(json.dumps(row), file=sys.stderr)
    for spec in a.extra:
        name, rest = spec.split("=", 1)
        path, mode = rest.rsplit(":", 1)
        for fam in a.families.split(","):
            ss = []
            out_ref = None
            for _ in range(a.rounds):
                out, m = run([path, "burst", fam, "50000", "1200", mode])
                out_ref = out_ref or out
                # Same datagrams, same bytes: the extra mode must reproduce the compared runs'
                # stdout (and so their payload SHA-256) exactly, in every round.
                want = burst_stdout.get(fam, out_ref)
                if out != want:
                    raise SystemExit(f"stdout mismatch for extra mode {mode} v{fam}:\n{out!r}\n!=\n{want!r}")
                ss.append(m)
            tot = statistics.median(s["total_ns"] for s in ss)
            results.append({"family": f"v{fam}", "workload": f"burst 1200B x50000 {mode}", "kind": "burst",
                            "stdout": out_ref.decode().strip(),
                            "stdout_sha256": hashlib.sha256(out_ref).hexdigest(),
                            "impls": {name: {"total_ms": tot / 1e6,
                                             "min_total_ms": min(s["total_ns"] for s in ss) / 1e6,
                                             "pps": 50000 / (tot / 1e9),
                                             "mb_per_s": 50000 * SIZE / (tot / 1e9) / 1e6,
                                             "rounds_total_ms": [s["total_ns"] / 1e6 for s in ss]}}})
    env = {"system": platform.system(), "release": platform.release(), "machine": platform.machine(),
           "rounds": a.rounds}
    lines = [f"Host: {env['system']} {env['release']} {env['machine']}, {a.rounds} alternating rounds, "
             f"medians across rounds.", "",
             "| family | workload | impl | median RTT / total | best round | p95 RTT | µs/op or packets/s | MB/s "
             f"| speed vs {a.baseline} (median / best round) | stdout SHA-256 |",
             "| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |"]
    for row in results:
        for n, d in row["impls"].items():
            ratio = d.get("speed_vs_" + a.baseline)
            best = d.get("best_round_speed_vs_" + a.baseline)
            rs = f"{ratio:.3f}x / {best:.3f}x" if ratio is not None else "—"
            sha = row["stdout_sha256"][:16]
            if row["kind"] == "rtt":
                lines.append(f"| {row['family']} | {row['workload']} | {n} | {d['median_rtt_us']:.2f} µs | "
                             f"{d['best_round_rtt_us']:.2f} µs | {d['p95_rtt_us']:.2f} µs | {d['us_per_op']:.2f} µs/op | — | {rs} | `{sha}` |")
            else:
                best_ms = d.get("min_total_ms")
                bs = f"{best_ms:.1f} ms" if best_ms is not None else "—"
                lines.append(f"| {row['family']} | {row['workload']} | {n} | {d['total_ms']:.1f} ms | {bs} | — | "
                             f"{d['pps']:,.0f} pkt/s | {d['mb_per_s']:.1f} | {rs} | `{sha}` |")
    md = "\n".join(lines) + "\n"
    print(md)
    if a.md_out:
        open(a.md_out, "w").write(md)
    if a.json_out:
        json.dump({"env": env, "results": results}, open(a.json_out, "w"), indent=2)


if __name__ == "__main__":
    main()
