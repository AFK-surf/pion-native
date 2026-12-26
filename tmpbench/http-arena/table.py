#!/usr/bin/env python3
"""table.py LOG...: the tables, from the logs of run.sh (the log of a GitHub job will do), one log or more for each machine.

A number is the median of the machines' medians over their rounds. "against" is what an entry reached of the rate of pion-aio
in the same round on the same machine: the median of the machines' medians, and in brackets the lowest and the highest one."""
import collections, json, re, statistics as st, sys

US = "pion-aio"
PROFILES = ["baseline", "limited-conn", "async", "latency-10k", "latency-1m"]


def number(s, units):
    m = re.fullmatch(r"([\d.]+)(\D+)", s or "")
    return float(m[1]) * units[m[2]] if m else None


def of(row):
    g = row["got"]
    if not g or row["exit"] or not g["rps"]:
        return None
    us, cpu = {"ns": 1e-3, "us": 1, "ms": 1e3, "s": 1e6}, number(g["cpu"], {"%": 1})
    return dict(rate=g["rps"], mean=number(g["avg_latency"], us), p99=number(g["p99_latency"], us), cpu=cpu,
                each=g.get("cpu_per_req_us") or cpu * 1e4 / g["rps"], memory=number(g["memory"], {"MiB": 1, "GiB": 1024}),
                held=100 * g.get("rate_ratio", 0), wrong=sum(g["status_%dxx" % k] for k in (3, 4, 5)))


def table(rows, mode, profile):
    here = {k[2:]: of(r) for k, r in rows.items() if k[:2] == (mode, profile)}
    if not here:
        return
    paced = profile.startswith("latency")  # a rate is given, so what counts is the CPU time that a request takes
    key = "each" if paced else "rate"
    lines = []
    for entry in {k[0] for k in here}:
        own, against = collections.defaultdict(list), collections.defaultdict(list)
        for (e, machine, turn), r in here.items():
            if e == entry and r:
                own[machine].append(r)
                ours = here.get((US, machine, turn))
                if ours:
                    against[machine].append(100 * r[key] / ours[key])
        runs = [sum(map(len, own.values())), sum(k[0] == entry for k in here)]
        if not own:
            lines.append((float("inf"), f"| {entry} | failed |" + " |" * (6 + paced) + " 0/%d |" % runs[1]))
            continue
        mid = lambda k: st.median(st.median(r[k] for r in rs) for rs in own.values())
        time = lambda k: f"{mid(k) / 1e3:.2f} ms" if mid(k) >= 1e3 else f"{mid(k):.0f} µs"
        ratio = [st.median(v) for v in against.values()]
        wrong = sum(r["wrong"] for rs in own.values() for r in rs)
        lines.append((mid("each") if paced else -mid("rate"), " | ".join(
            [f"| **{entry}**" if entry == US else f"| {entry}", f"{mid('rate'):,.0f}",
             f"{st.median(ratio):.0f}% ({min(ratio):.0f}–{max(ratio):.0f})" if ratio else "–", time("mean"), time("p99"),
             f"{mid('cpu'):.0f}%", f"{mid('each'):.2f} µs", f"{mid('memory'):.0f} MiB"]
            + [f"{mid('held'):.0f}%"] * paced + ["%d/%d" % tuple(runs) + f", {wrong} wrong answers" * (wrong > 0) + " |"])))
    print(f"\n### {profile}, {mode}\n")
    print("| Entry | Requests/s | against | Mean | p99 | CPU | CPU for a request | Memory |" + " Rate held |" * paced + " Runs |")
    print("|---" * (9 + paced) + "|")
    print("\n".join(line for _, line in sorted(lines)))
    if paced:
        print("\nHere \"against\" compares the CPU time for a request: less is better.")
    away = sorted({k[2] for k in rows} - {k[0] for k in here})
    if away:
        print(f"\nNot in this profile: {', '.join(away)}.")


rows, machines = {}, collections.Counter()
for path in sys.argv[1:]:
    for line in open(path, errors="replace"):
        if "ROW {" in line:
            r = json.loads(line[line.index("ROW {") + 4:])
            rows[r["mode"], r["profile"], r["entry"], r["machine"], r["round"]] = r
        elif "MACHINE " in line and " CPUs" in line:
            machines[line.split("MACHINE ", 1)[1].strip()] += 1
for m, n in sorted(machines.items()):
    print(f"- {n} x {m}")
for mode in ("split", "shared"):
    for profile in PROFILES:
        table(rows, mode, profile)
