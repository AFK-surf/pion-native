#!/usr/bin/env python3
"""Alternating head-to-head runner for the end-to-end shell stack (`bench/shell_e2e`).

Runs every workload `--rounds` times per implementation (after `--warmup` unrecorded runs),
alternating which implementation goes first each round, and requires every run's stdout to be
byte-identical across implementations and rounds (SHA-256 compared; any mismatch aborts).
Per run it records, for the measured process itself (`os.wait4` on the direct child, no shell
in between): wall time, user + system CPU time and peak RSS; plus the program's own timing
object printed as the last stderr line. Binary sizes are measured on stripped copies.

usage: bench_compare.py --impl pion=PATH --impl rust=PATH --corpus opus.corpus
           [--rounds 7] [--warmup 1] [--only NAME] [--md-out F] [--json-out F]
"""

import argparse
import hashlib
import json
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

MIB = 1 << 20

WORKLOADS = [
    # (name, args, bytes moved for throughput or None)
    ("E2E real-UDP QUIC + zstd streaming upload, 16 MiB, X25519",
     ["quic-stream", "x25519", str(16 * MIB)], 16 * MIB),
    ("E2E real-UDP QUIC + zstd streaming upload, 16 MiB, X25519MLKEM768",
     ["quic-stream", "x25519mlkem768", str(16 * MIB)], 16 * MIB),
    ("E2E real-UDP QUIC 10,000 DATAGRAM echoes + NAT rebind at 5,000 + 256 KiB echo stream",
     ["quic-dgram", "x25519", "10000", "5000", "262144"], None),
    ("E2E HTTP/1.1 upgrade + WebSocket + iroh relay frames + zstd, 2,048 x 16 KiB",
     ["relay-pipeline", "2048", "16384"], 2048 * 16384),
    ("E2E local storage + media: netwatch, fs_ops (64 atomic writes + CoW clones + flock), "
     "sqlite 5,000 rows + query_all_binary + budget, opus 404 packets",
     ["storage", "{dir}", "{corpus}"], None),
]


def run_measured(path, args, corpus):
    """Spawns the program directly and reaps it with wait4 to read its own rusage."""
    tmp = None
    real = []
    for a in args:
        if a == "{dir}":
            tmp = tempfile.mkdtemp(prefix="shell-e2e-")
            real.append(tmp)
        elif a == "{corpus}":
            real.append(corpus)
        else:
            real.append(a)
    out_f = tempfile.TemporaryFile()
    err_f = tempfile.TemporaryFile()
    try:
        t0 = time.perf_counter()
        pid = os.posix_spawn(path, [path] + real, os.environ,
                             file_actions=[(os.POSIX_SPAWN_DUP2, out_f.fileno(), 1),
                                           (os.POSIX_SPAWN_DUP2, err_f.fileno(), 2)])
        _, status, ru = os.wait4(pid, 0)
        wall = time.perf_counter() - t0
    finally:
        if tmp:
            shutil.rmtree(tmp, ignore_errors=True)
    out_f.seek(0)
    err_f.seek(0)
    out = out_f.read()
    err = err_f.read().decode(errors="replace")
    code = os.waitstatus_to_exitcode(status)
    if code != 0:
        raise SystemExit(f"{path} {' '.join(real)} failed ({code}):\n{err}")
    lines = [l for l in err.strip().splitlines() if l.startswith("{")]
    own = json.loads(lines[-1]) if lines else {}
    # ru_maxrss: bytes on macOS, KiB on Linux.
    rss = ru.ru_maxrss if platform.system() == "Darwin" else ru.ru_maxrss * 1024
    return out, {"wall_s": wall, "cpu_s": ru.ru_utime + ru.ru_stime, "user_s": ru.ru_utime,
                 "sys_s": ru.ru_stime, "rss_bytes": rss, "own": own}


def med(xs):
    return statistics.median(xs)


def stripped_size(path):
    d = tempfile.mkdtemp(prefix="shell-e2e-strip-")
    try:
        c = os.path.join(d, "bin")
        shutil.copy2(path, c)
        subprocess.run(["strip", c], check=True, stderr=subprocess.DEVNULL)
        return os.path.getsize(path), os.path.getsize(c)
    finally:
        shutil.rmtree(d, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--impl", action="append", required=True, help="NAME=PATH")
    ap.add_argument("--corpus", required=True)
    ap.add_argument("--rounds", type=int, default=7)
    ap.add_argument("--warmup", type=int, default=1)
    ap.add_argument("--baseline", default="rust")
    ap.add_argument("--only", action="append", default=[], help="run workloads whose command matches")
    ap.add_argument("--md-out")
    ap.add_argument("--json-out")
    a = ap.parse_args()
    impls = [tuple(s.split("=", 1)) for s in a.impl]
    names = [n for n, _ in impls]
    results = []
    for wname, wargs, nbytes in WORKLOADS:
        if a.only and wargs[0] not in a.only and " ".join(wargs[:2]) not in a.only:
            continue
        ref = None
        samples = {n: [] for n in names}
        for r in range(a.warmup + a.rounds):
            order = impls if r % 2 == 0 else list(reversed(impls))
            for name, path in order:
                out, m = run_measured(path, wargs, a.corpus)
                if ref is None:
                    ref = out
                elif out != ref:
                    raise SystemExit(f"stdout mismatch for {wname} ({name}, round {r}):\n{out.decode()}\n!=\n{ref.decode()}")
                if r >= a.warmup:
                    samples[name].append(m)
        row = {"workload": wname, "args": wargs, "stdout": ref.decode(),
               "stdout_sha256": hashlib.sha256(ref).hexdigest(), "impls": {}}
        for n in names:
            ss = samples[n]
            d = {
                "wall_ms": med([s["wall_s"] for s in ss]) * 1e3,
                "wall_min_ms": min(s["wall_s"] for s in ss) * 1e3,
                "wall_p95_ms": sorted(s["wall_s"] for s in ss)[min(len(ss) - 1, int(len(ss) * 0.95))] * 1e3,
                "cpu_ms": med([s["cpu_s"] for s in ss]) * 1e3,
                "cpu_min_ms": min(s["cpu_s"] for s in ss) * 1e3,
                "user_ms": med([s["user_s"] for s in ss]) * 1e3,
                "sys_ms": med([s["sys_s"] for s in ss]) * 1e3,
                "rss_mib": med([s["rss_bytes"] for s in ss]) / MIB,
                "rss_max_mib": max(s["rss_bytes"] for s in ss) / MIB,
                "own_total_ms": med([s["own"].get("total_ns", 0) for s in ss]) / 1e6,
                "rounds_wall_ms": [round(s["wall_s"] * 1e3, 2) for s in ss],
                "rounds_cpu_ms": [round(s["cpu_s"] * 1e3, 2) for s in ss],
                # The program's own timing object of the median-wall round.
                "own": sorted(ss, key=lambda s: s["wall_s"])[len(ss) // 2]["own"],
            }
            if nbytes:
                d["mb_per_s_wall"] = nbytes / (d["wall_ms"] / 1e3) / 1e6
            row["impls"][n] = d
        base = row["impls"].get(a.baseline)
        if base:
            for n in names:
                d = row["impls"][n]
                # > 1.0: faster / smaller than the baseline.
                d["wall_vs_base"] = base["wall_ms"] / d["wall_ms"]
                d["cpu_vs_base"] = base["cpu_ms"] / d["cpu_ms"] if d["cpu_ms"] > 0 else None
                d["rss_vs_base"] = base["rss_mib"] / d["rss_mib"]
        results.append(row)
        print(json.dumps({"workload": wname, "impls": {n: {k: v for k, v in row["impls"][n].items() if not k.startswith("rounds")} for n in names}}), file=sys.stderr)
    sizes = {}
    for n, p in impls:
        full, stripped = stripped_size(p)
        sizes[n] = {"bytes": full, "stripped_bytes": stripped}
    env = {"system": platform.system(), "release": platform.release(), "machine": platform.machine(),
           "rounds": a.rounds, "warmup": a.warmup}
    try:
        env["load_avg"] = os.getloadavg()
    except OSError:
        pass
    lines = [f"Host: {env['system']} {env['release']} {env['machine']}; {a.warmup} warm-up + {a.rounds} alternating "
             f"rounds; medians across rounds; every run's stdout byte-identical (SHA-256 shown).", "",
             f"| workload | impl | wall median | wall min | CPU (user+sys) median | peak RSS | MB/s (wall) "
             f"| wall vs {a.baseline} | CPU vs {a.baseline} | stdout SHA-256 |",
             "| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |"]
    for row in results:
        for n, d in row["impls"].items():
            mbs = f"{d['mb_per_s_wall']:.1f}" if "mb_per_s_wall" in d else "—"
            wv = f"{d['wall_vs_base']:.2f}x" if "wall_vs_base" in d else "—"
            cv = f"{d['cpu_vs_base']:.2f}x" if d.get("cpu_vs_base") else "—"
            lines.append(f"| {row['workload']} | {n} | {d['wall_ms']:.1f} ms | {d['wall_min_ms']:.1f} ms | "
                         f"{d['cpu_ms']:.1f} ms | {d['rss_mib']:.1f} MiB | {mbs} | {wv} | {cv} | "
                         f"`{row['stdout_sha256'][:16]}` |")
    lines += ["", "| binary | size | stripped |", "| --- | ---: | ---: |"]
    for n, s in sizes.items():
        lines.append(f"| {n} | {s['bytes'] / 1024:.1f} KB ({s['bytes'] / MIB:.2f} MiB) | "
                     f"{s['stripped_bytes'] / 1024:.1f} KB ({s['stripped_bytes'] / MIB:.2f} MiB) |")
    md = "\n".join(lines) + "\n"
    print(md)
    if a.md_out:
        with open(a.md_out, "w") as f:
            f.write(md)
    if a.json_out:
        with open(a.json_out, "w") as f:
            json.dump({"env": env, "sizes": sizes, "results": results}, f, indent=2)


if __name__ == "__main__":
    main()
