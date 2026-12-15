#!/usr/bin/env python3
"""Alternating head-to-head runner for the end-to-end shell stack (`bench/shell_e2e`).

Runs every workload `--rounds` times per implementation (after `--warmup` unrecorded runs),
alternating which implementation goes first each round, and requires every run's stdout to be
byte-identical across implementations and rounds (SHA-256 compared; any mismatch aborts).
Per run it records, for the measured process itself (`os.wait4` on the direct child, no shell
in between): wall time, user + system CPU time and peak RSS; plus the program's own timing
object printed as the last stderr line. On Linux the program is started through `rss_spawn.c`
(built here with `cc`), because Linux carries a process's peak RSS across `execve`: a program
spawned straight from this runner would report at least the runner's own RSS. Binary sizes are measured on stripped copies.

Gates (any failure aborts the run, nothing is reported):
- every run of every implementation prints every phase its workload declares (`WORKLOADS`), as a
  non-negative number; a missing phase is an error, never a skipped table row;
- on the compression workloads every run reports `compressed`: the same count in every round of
  an implementation, between 1 byte and the plain bytes moved, and within `--max-compressed-skew`
  (default 5%) of the baseline implementation's count (both sides must do the same work);
- on the `quic-hs` workloads every run reports `resumed` = 0: no connection resumed a TLS
  session, so both sides run the same full handshake every time;
- on Linux the `rss_spawn` trampoline must read a small program's own peak RSS (`/bin/true`
  under 16 MiB) before anything is measured.
The report ends with one North-Star line per implementation other than the baseline (in `--impl`
order): the worst and the range of its steady-state phase ratios (`STEADY`) against the
baseline; a steady-state phase without a positive median aborts the run.

usage: bench_compare.py --impl pion=PATH --impl rust=PATH --corpus opus.corpus
           [--rounds 7] [--warmup 1] [--only NAME] [--md-out F] [--json-out F]
"""

import argparse
import atexit
import hashlib
import json
import math
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

MIB = 1 << 20

# Phases of the QUIC and relay workloads, by command.
QUIC_STREAM_PHASES = ["setup_us", "handshake_us", "upload_us"]
QUIC_DGRAM_PHASES = ["setup_us", "handshake_us", "dgram_us", "echo_us"]
QUIC_HS_PHASES = ["setup_us", "handshakes_us"]
RELAY_PHASES = ["setup_us", "handshake_us", "relay_us"]
STORAGE_PHASES = ["net_ns", "fs_ns", "sqlite_ns", "opus_ns"]

WORKLOADS = [
    # (name, args, bytes moved for throughput or None, phases every run must print,
    #  whether the run reports zstd output bytes as `compressed`)
    ("E2E real-UDP QUIC + zstd streaming upload, 16 MiB, X25519",
     ["quic-stream", "x25519", str(16 * MIB)], 16 * MIB, QUIC_STREAM_PHASES, True),
    ("E2E real-UDP QUIC + zstd streaming upload, 16 MiB, X25519MLKEM768",
     ["quic-stream", "x25519mlkem768", str(16 * MIB)], 16 * MIB, QUIC_STREAM_PHASES, True),
    ("E2E real-UDP QUIC 10,000 DATAGRAM echoes + NAT rebind at 5,000 + 256 KiB echo stream",
     ["quic-dgram", "x25519", "10000", "5000", "262144"], None, QUIC_DGRAM_PHASES, False),
    ("E2E real-UDP QUIC 200 sequential full handshakes (fresh endpoint each, no resumption), X25519",
     ["quic-hs", "x25519", "200"], None, QUIC_HS_PHASES, False),
    ("E2E real-UDP QUIC 200 sequential full handshakes (fresh endpoint each, no resumption), "
     "X25519MLKEM768",
     ["quic-hs", "x25519mlkem768", "200"], None, QUIC_HS_PHASES, False),
    ("E2E HTTP/1.1 upgrade + WebSocket + iroh relay frames + zstd, 2,048 x 16 KiB",
     ["relay-pipeline", "2048", "16384"], 2048 * 16384, RELAY_PHASES, True),
    ("E2E local storage + media: netwatch, fs_ops (64 atomic writes + CoW clones + flock), "
     "sqlite 5,000 rows + query_all_binary + budget, opus 404 packets",
     ["storage", "{dir}", "{corpus}"], None, STORAGE_PHASES, False),
]

# Steady-state phases (after setup and handshake; storage sub-steps are system-call and library
# bound, see the README) that the North-Star line summarizes.
STEADY = ["upload_us", "dgram_us", "echo_us", "relay_us"]


RSS_SPAWN = None  # Linux: path of the built rss_spawn trampoline


def build_rss_spawn():
    """Linux only: builds rss_spawn.c into a temporary directory and returns its path."""
    d = tempfile.mkdtemp(prefix="shell-e2e-rss-")
    exe = os.path.join(d, "rss_spawn")
    src = os.path.join(os.path.dirname(os.path.abspath(__file__)), "rss_spawn.c")
    atexit.register(shutil.rmtree, d, True)
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O2", "-o", exe, src], check=True)
    return exe


def check_rss_spawn():
    """Linux: the trampoline must read a small program's own peak RSS, not this runner's."""
    fd, ru_file = tempfile.mkstemp(prefix="shell-e2e-ru-")
    os.close(fd)
    try:
        argv = [RSS_SPAWN, ru_file, "/bin/true"]
        pid = os.posix_spawn(argv[0], argv, os.environ)
        _, status, _ = os.wait4(pid, 0)
        if os.waitstatus_to_exitcode(status) != 0:
            raise SystemExit("rss_spawn /bin/true failed")
        with open(ru_file) as f:
            kib = int(f.read().split()[0])
    finally:
        os.unlink(ru_file)
    if not 0 < kib < 16 * 1024:
        raise SystemExit(f"rss_spawn reads {kib} KiB for /bin/true: not the program's own peak RSS")
    return kib


def finite_number(x):
    """A JSON number that is finite (not a bool, not NaN or an infinity)."""
    return isinstance(x, (int, float)) and not isinstance(x, bool) and math.isfinite(x)


def check_phases(wname, impl, rnd, own, phases):
    """Every declared phase must be present and a finite, non-negative number in every run."""
    required = phases + ["total_ns"]
    missing = [k for k in required if k not in own]
    if missing:
        raise SystemExit(f"{wname}: {impl} round {rnd} did not report phase(s) {missing}: {own}")
    bad = [k for k in required if not finite_number(own[k]) or own[k] < 0]
    if bad:
        raise SystemExit(f"{wname}: {impl} round {rnd} reported invalid phase value(s) {bad}: {own}")


def check_no_resumption(wname, impl, rnd, own):
    """`quic-hs`: every run, warm-up included, must report `resumed` as the integer 0 (every
    handshake a full one on both sides)."""
    v = own.get("resumed")
    if type(v) is not int or v != 0:
        raise SystemExit(f"{wname}: {impl} round {rnd} reported resumed={v!r}: not a full handshake each")


def check_compressed(wname, samples, nbytes, baseline, max_skew):
    """`compressed` in every run, constant per implementation, sane, and like the baseline's."""
    per_impl = {}
    for n, ss in samples.items():
        counts = [s["own"].get("compressed") for s in ss]
        if any(not isinstance(c, int) for c in counts):
            raise SystemExit(f"{wname}: {n} did not report `compressed` in every round: {counts}")
        if len(set(counts)) != 1:
            raise SystemExit(f"{wname}: {n} compressed byte counts differ across rounds: {counts}")
        c = counts[0]
        if not 0 < c < nbytes:
            raise SystemExit(f"{wname}: {n} compressed {c} B, outside (0, {nbytes}) plain bytes")
        per_impl[n] = c
    base = per_impl.get(baseline)
    if base:
        for n, c in per_impl.items():
            if abs(c - base) > max_skew * base:
                raise SystemExit(f"{wname}: {n} compressed {c} B vs {baseline} {base} B "
                                 f"(more than {max_skew:.0%} apart: not the same work)")
    return per_impl


def run_measured(path, args, corpus):
    """Spawns the program directly (Linux: through rss_spawn) and reads its own rusage."""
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
    ru_file = None
    argv = [path] + real
    if RSS_SPAWN:
        fd, ru_file = tempfile.mkstemp(prefix="shell-e2e-ru-")
        os.close(fd)
        argv = [RSS_SPAWN, ru_file] + argv
    try:
        t0 = time.perf_counter()
        pid = os.posix_spawn(argv[0], argv, os.environ,
                             file_actions=[(os.POSIX_SPAWN_DUP2, out_f.fileno(), 1),
                                           (os.POSIX_SPAWN_DUP2, err_f.fileno(), 2)])
        _, status, ru = os.wait4(pid, 0)
        wall = time.perf_counter() - t0
        if ru_file:
            with open(ru_file) as f:
                kib, ut, st = (int(x) for x in f.read().split())
    finally:
        if tmp:
            shutil.rmtree(tmp, ignore_errors=True)
        if ru_file:
            os.unlink(ru_file)
    out_f.seek(0)
    err_f.seek(0)
    out = out_f.read()
    err = err_f.read().decode(errors="replace")
    code = os.waitstatus_to_exitcode(status)
    if code != 0:
        raise SystemExit(f"{path} {' '.join(real)} failed ({code}):\n{err}")
    lines = [l for l in err.strip().splitlines() if l.startswith("{")]
    own = json.loads(lines[-1]) if lines else {}
    if ru_file:  # the program's own rusage, read by rss_spawn (ru_maxrss in KiB)
        return out, {"wall_s": wall, "cpu_s": (ut + st) / 1e6, "user_s": ut / 1e6, "sys_s": st / 1e6,
                     "rss_bytes": kib * 1024, "own": own}
    # ru_maxrss: bytes on macOS, KiB on other systems.
    rss = ru.ru_maxrss if platform.system() == "Darwin" else ru.ru_maxrss * 1024
    return out, {"wall_s": wall, "cpu_s": ru.ru_utime + ru.ru_stime, "user_s": ru.ru_utime,
                 "sys_s": ru.ru_stime, "rss_bytes": rss, "own": own}


def med(xs):
    return statistics.median(xs)


# Phase timings each program prints in its stderr JSON (microseconds unless named *_ns), in
# table order: setup, handshake, steady state, then the storage sub-steps.
PHASES = [("setup_us", "setup"), ("handshake_us", "handshake"), ("handshakes_us", "200 handshakes"), ("upload_us", "upload"),
          ("dgram_us", "DATAGRAM echoes"), ("echo_us", "echo stream"), ("relay_us", "relay messages"),
          ("net_ns", "netwatch"), ("fs_ns", "fs_ops"), ("sqlite_ns", "sqlite"), ("opus_ns", "opus")]


def cpu_model():
    try:
        with open("/proc/cpuinfo") as f:
            for line in f:
                if line.startswith("model name"):
                    return line.split(":", 1)[1].strip()
    except OSError:
        pass
    try:
        return subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"], capture_output=True,
                              text=True).stdout.strip()
    except OSError:
        return ""


def loadavg():
    try:
        return [round(x, 2) for x in os.getloadavg()]
    except OSError:
        return None


def stripped_size(path):
    d = tempfile.mkdtemp(prefix="shell-e2e-strip-")
    try:
        c = os.path.join(d, "bin")
        shutil.copy2(path, c)
        subprocess.run(["strip", c], check=True, stderr=subprocess.DEVNULL)
        return os.path.getsize(path), os.path.getsize(c)
    finally:
        shutil.rmtree(d, ignore_errors=True)


def north_star(results, names, baseline):
    """Worst and range of the steady-state phase ratios (baseline time / implementation time), one
    entry per implementation other than the baseline, in `--impl` order. A steady-state phase that
    a workload declares but an implementation or the baseline did not time (missing or not
    positive) aborts the run instead of leaving the phase out of the summary."""
    others = [n for n in names if n != baseline]
    if baseline not in names or not others:
        return []
    out = []
    for impl in others:
        ratios = []
        for row in results:
            for k in row["phases"]:
                if k not in STEADY:
                    continue
                b = row["impls"][baseline]["phases_ms"].get(k)
                v = row["impls"][impl]["phases_ms"].get(k)
                if not finite_number(b) or not finite_number(v) or b <= 0 or v <= 0:
                    raise SystemExit(f"North-Star: {row['workload']}: steady-state phase {dict(PHASES)[k]} "
                                     f"has no positive median for {impl} ({v}) or {baseline} ({b})")
                ratios.append((b / v, row["workload"], dict(PHASES)[k]))
        if not ratios:
            continue
        lo = min(ratios)
        hi = max(ratios)
        line = (f"**North-Star steady state ({impl} vs {baseline}, above 1.00x = {impl} faster):** "
                f"worst {lo[0]:.2f}x ({lo[1]}, {lo[2]}); all {len(ratios)} steady-state phases "
                f"{lo[0]:.2f}x–{hi[0]:.2f}x.")
        out.append({"impl": impl, "baseline": baseline, "min_ratio": round(lo[0], 4), "min_workload": lo[1],
                    "min_phase": lo[2], "max_ratio": round(hi[0], 4), "phases": len(ratios),
                    "ratios": [{"workload": w, "phase": p, "ratio": round(r, 4)} for r, w, p in ratios],
                    "line": line})
    return out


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
    ap.add_argument("--max-load", type=float, default=None,
                    help="before measuring, wait (up to --max-wait s) until the 1-minute load average is below this")
    ap.add_argument("--max-wait", type=int, default=900)
    ap.add_argument("--max-compressed-skew", type=float, default=0.05,
                    help="largest relative difference of zstd output bytes from the baseline's")
    a = ap.parse_args()
    global RSS_SPAWN
    rss_probe_kib = None
    if platform.system() == "Linux":
        RSS_SPAWN = build_rss_spawn()
        rss_probe_kib = check_rss_spawn()
        print(f"rss_spawn: /bin/true peak RSS {rss_probe_kib} KiB", file=sys.stderr)
    if a.max_load is not None:
        t_end = time.time() + a.max_wait
        while loadavg() is not None and loadavg()[0] >= a.max_load and time.time() < t_end:
            time.sleep(5)
        la = loadavg()
        if la is not None and la[0] >= a.max_load:
            raise SystemExit(f"host not idle: load average {la} (wanted 1-minute < {a.max_load})")
        print(f"idle: load average {la}", file=sys.stderr)
    impls = [tuple(s.split("=", 1)) for s in a.impl]
    names = [n for n, _ in impls]
    results = []
    load_before = loadavg()
    for wname, wargs, nbytes, phases, compressing in WORKLOADS:
        if a.only and wargs[0] not in a.only and " ".join(wargs[:2]) not in a.only:
            continue
        ref = None
        samples = {n: [] for n in names}
        for r in range(a.warmup + a.rounds):
            order = impls if r % 2 == 0 else list(reversed(impls))
            for name, path in order:
                out, m = run_measured(path, wargs, a.corpus)
                check_phases(wname, name, r, m["own"], phases)
                if wargs[0] == "quic-hs":
                    check_no_resumption(wname, name, r, m["own"])
                if ref is None:
                    ref = out
                elif out != ref:
                    raise SystemExit(f"stdout mismatch for {wname} ({name}, round {r}):\n{out.decode()}\n!=\n{ref.decode()}")
                if r >= a.warmup:
                    samples[name].append(m)
        compressed = check_compressed(wname, samples, nbytes, a.baseline, a.max_compressed_skew) if compressing else {}
        row = {"workload": wname, "args": wargs, "phases": phases, "stdout": ref.decode(),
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
                # Every measured round's own timing object, in round order (the implementations
                # alternate within each round, so round r of two implementations form a pair).
                "rounds_own": [s["own"] for s in ss],
                # The program's own timing object of the median-wall round.
                "own": sorted(ss, key=lambda s: s["wall_s"])[len(ss) // 2]["own"],
                # Per-phase medians across rounds (ms), and the compressed byte count.
                "phases_ms": {k: med([s["own"][k] for s in ss]) / (1e6 if k.endswith("_ns") else 1e3)
                              for k in phases},
                "compressed": compressed.get(n),
                # QUIC workloads: datagrams resent, per measured round (all must be read, not
                # just the median round's).
                "resent_rounds": [s["own"].get("resent") for s in ss if "resent" in s["own"]],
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
           "cpu": cpu_model(), "cpus": os.cpu_count(), "rounds": a.rounds, "warmup": a.warmup,
           "load_avg_before": load_before, "load_avg_after": loadavg(), "rss_probe_true_kib": rss_probe_kib}
    lines = [f"Host: {env['system']} {env['release']} {env['machine']}, {env['cpu']} ({env['cpus']} CPUs); "
             f"load average {env['load_avg_before']} before, {env['load_avg_after']} after (1/5/15 min); "
             f"{a.warmup} warm-up + {a.rounds} alternating "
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
    # Phases: each program's own clock, medians across rounds; ratio > 1.00x: Pion faster.
    others = [n for n in names if n != a.baseline]
    lines += ["", f"| workload | phase | " + " | ".join(names) + " | " +
              " | ".join(f"{n} vs {a.baseline}" for n in others) + " |",
              "| --- | --- | " + " | ".join("---:" for _ in names) + " | " + " | ".join("---:" for _ in others) + " |"]
    for row in results:
        for k in row["phases"]:
            label = dict(PHASES)[k]
            vals = [row["impls"][n]["phases_ms"][k] for n in names]
            base = row["impls"][a.baseline]["phases_ms"][k] if a.baseline in names else None
            ratios = [(f"{base / row['impls'][n]['phases_ms'][k]:.2f}x"
                       if base is not None and row["impls"][n]["phases_ms"][k] > 0 else "—") for n in others]
            lines.append(f"| {row['workload']} | {label} | " + " | ".join(f"{v:.2f} ms" for v in vals) + " | " +
                         " | ".join(ratios) + " |")
        rs = [row["impls"][n]["resent_rounds"] for n in names]
        if all(rs):
            lines.append(f"| {row['workload']} | datagrams resent (max over rounds) | " +
                         " | ".join(str(max(r)) for r in rs) + " | " + " | ".join("—" for _ in others) + " |")
        comp = [row["impls"][n].get("compressed") for n in names]
        if all(c is not None for c in comp):
            lines.append(f"| {row['workload']} | zstd output | " + " | ".join(f"{c:,} B" for c in comp) + " | " +
                         " | ".join("—" for _ in others) + " |")
    lines += ["", "| binary | size | stripped |", "| --- | ---: | ---: |"]
    for n, s in sizes.items():
        lines.append(f"| {n} | {s['bytes'] / 1024:.1f} KB ({s['bytes'] / MIB:.2f} MiB) | "
                     f"{s['stripped_bytes'] / 1024:.1f} KB ({s['stripped_bytes'] / MIB:.2f} MiB) |")
    north = north_star(results, names, a.baseline)
    if north:
        lines += [""] + [n["line"] for n in north]
    md = "\n".join(lines) + "\n"
    print(md)
    if a.md_out:
        with open(a.md_out, "w") as f:
            f.write(md)
    if a.json_out:
        with open(a.json_out, "w") as f:
            # `north_star`: the first implementation's entry (the shape a two-way run has always
            # written); `north_star_by_impl`: every implementation other than the baseline.
            json.dump({"env": env, "sizes": sizes, "results": results,
                       "north_star": north[0] if north else None,
                       "north_star_by_impl": {n["impl"]: n for n in north}}, f, indent=2, allow_nan=False)


if __name__ == "__main__":
    main()
