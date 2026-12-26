#!/usr/bin/env python3
"""The tables, from the logs of suite.py: one log for each machine (the log of a GitHub job will do).

    table.py LOG... [--compact NAME[,NAME...] [--others LIST]] [--against NAME] [--by-cpu NAME] [--name OLD=NEW] [--only REGEX] [--zh]

A cell is the median of the machines' medians, ± the median of their standard deviations over the rounds, as bench.py
computes them. "Faster than" is worked out within each machine first; then the median of the machines is taken.
With --compact each other runtime has one column, the best of its rows. Of several NAMEs, versions of `aio` in the order
of their age, the last one is the one that is compared, with the first too. NAME is always the one in the logs, also with
--name. `threaded`, the threads of Zig's own library, stands only in the full tables.
"""
import argparse, json, re, statistics as st, sys
from collections import Counter, defaultdict

ap = argparse.ArgumentParser()
ap.add_argument("logs", nargs="+")
ap.add_argument("--zh", action="store_true", help="in Chinese")
ap.add_argument("--name", action="append", default=[], help="OLD=NEW: rows OLD-st, OLD-mt are shown as NEW-st, NEW-mt")
ap.add_argument("--compact", default="", help="NAME[,NAME...]: only one table, a line for each case, NAME beside the best row of each other runtime")
ap.add_argument("--others", default="zio,zio-main,tokio,go,asio,photon", help="the other runtimes that --compact shows")
ap.add_argument("--only", default="", help="regular expression: rows to show")
ap.add_argument("--against", default="", help="NAME: a second table, NAME-st and NAME-mt against the best of each other runtime")
ap.add_argument("--by-cpu", default="", help="NAME: only one table, NAME against the best row of zio, apart for each kind of processor")
a = ap.parse_args()
NONE, ROUNDS, OF = ("没跑出来", "遍", "台") if a.zh else ("no result", " rounds", " machines")
CORES = {"st": "单核", "mt": "多核"} if a.zh else {"st": "one core", "mt": "all cores"}
renamed = dict(x.split("=") for x in a.name)
def shown(e):
    n, _, m = e.rpartition("-")
    return f"{renamed[n]}-{m}" if n in renamed else e

CASES = [("sleep", "spawn (0ms)"), ("sleep", "sleep (10ms)"), ("queue_ping_pong", "1 pair"), ("queue_ping_pong", "100 pairs"),
         ("worker_pool", "fan_in"), ("worker_pool", "fan_out"), ("worker_pool", "fan_in-cpu"), ("worker_pool", "fan_out-cpu"),
         ("tcp", "lat"), ("tcp", "many"), ("tcp", "pipe"), ("tcp", "send1"), ("tcp", "send8"), ("tcp", "recv1"), ("tcp", "recv8"),
         ("http", "c128"), ("http", "c512")]
data = defaultdict(lambda: defaultdict(list))  # (bench, case, engine) -> machine -> results
order, wrong, failed, machines = {}, [], defaultdict(int), {}
for path in a.logs:
    names = {}
    for line in open(path, errors="replace"):
        i = line.find("@@{") + 2 if "@@{" in line else 0
        if not line[i:].startswith("{"): continue
        d = json.loads(line[i:])
        if "machine" in d: machines[path] = d["machine"]
        elif "cases" in d:
            for b, c in d["cases"].items():
                if isinstance(c, dict): names.update({(b, json.dumps(p, sort_keys=True)): k for k, p in c.items()})
                elif b == "tcp": names.update({(b, json.dumps(p)): k for k, p in c})
                else: names.update({(b, str(n)): k for k, n in c})
        else:
            b = d["bench"]
            if "params" in d: case, v = names[b, json.dumps(d["params"], sort_keys=True)], d["ms"]
            elif b == "tcp": case, v = names[b, json.dumps(d["case"])], d["value"]
            else: case, v = names[b, [x for x in d["case"] if x.startswith("-c")][0][2:]], d["value"]
            mode = d.get("mode") or "net"
            order.setdefault((b, d["engine"]), mode)
            k = (b, case, d["engine"])
            if d.get("wrong"): wrong.append((path, k))
            elif v is None: failed[k] += 1; data[k][path]
            else: data[k][path].append(v)

def cell(k):
    ms = [v for v in data.get(k, {}).values() if v]
    if not ms: return None
    return st.median(map(st.median, ms)), st.median([st.stdev(v) if len(v) > 1 else 0 for v in ms]), len(ms), min(map(len, ms))
def show(b, c, x):
    if x is None: return NONE
    m, d, _, n = x
    f = (lambda v: f"{v/1000:.0f}k") if c in ("lat", "many", "pipe", "c128", "c512") else (lambda v: f"{v:.2f}")
    return f"{f(m)} ±{f(d)}" + (f" ({n}{ROUNDS})" if n < 9 else "")
def table(title, b, modes):
    cs = [c for bb, c in CASES if bb == b] if isinstance(b, str) else b[1]
    b = b if isinstance(b, str) else b[0]
    es = [e for (bb, e), m in order.items() if bb == b and m == modes and (not a.only or re.search(a.only, e))]
    if not es: return
    print(f"\n**{title}**\n\n| | " + " | ".join(cs) + " |\n|" + "---|" * (len(cs) + 1))
    for e in es: print(f"| {shown(e)} | " + " | ".join(show(b, c, cell((b, c, e))) for c in cs) + " |")

OTHERS = [f for f in a.others.split(",") if f]
def rivals(b, m, f): # the rows of one runtime that NAME-m is compared with: in the network ones those that exist without a mode too
    return [e for (bb, e), mode in order.items() if bb == b and family(e) == f and
            (mode == m if mode != "net" else (e.endswith("-" + m) if f.startswith("zio") else m == "mt" or f == "photon"))]
def family(e):
    return "zio-main" if e.startswith("zio-main") else e.split("-")[0]
def ratio(b, c, us, es, cpu=None): # how many times faster `us` is than the best of `es`, machine by machine
    net, rs = b in ("tcp", "http"), []
    for mach, v in data.get((b, c, us), {}).items():
        if cpu is not None and kind(mach) != cpu: continue
        xs = [st.median(data[b, c, e][mach]) for e in es if data.get((b, c, e), {}).get(mach)]
        if v and xs: rs.append(st.median(v) / max(xs) if net else min(xs) / st.median(v))
    return st.median(rs) if rs else None
def kind(mach): # `EPYC 7763` of `AMD EPYC 7763 64-Core Processor`, `Xeon 8573C` of `INTEL(R) XEON(R) PLATINUM 8573C`
    name = machines[mach]["cpu"][0] if mach in machines else "?"
    return " ".join(re.sub(r"\((R|TM)\)|@.*|\b(AMD|Intel|Platinum|\d+-Core|Processor|CPU)\b", " ", name, flags=re.I).replace("XEON", "Xeon").split()) or name
def trouble():
    if wrong: print("\nWRONG CHECKSUMS:", wrong)
    if failed: print("\nno result:", {f"{b} {c} {e}": n for (b, c, e), n in failed.items()})
def known(names):
    for n in names:
        if not any(e in (n + "-st", n + "-mt") for _, e in order): sys.exit(f"no {n}-st or {n}-mt in the logs, only " + ", ".join(sorted({e for _, e in order})))
if a.by_cpu:
    known([a.by_cpu])
    kinds = sorted({kind(p) for p in a.logs})
    n = Counter(kind(p) for p in a.logs)
    print("| | | " + " | ".join(f"{k} ({n[k]}{OF if a.zh or n[k] > 1 else OF[:-1]})" for k in kinds) + " |\n|" + "---|" * (len(kinds) + 2))
    for b, c in CASES:
        for m in ("st", "mt"):
            rs = [ratio(b, c, f"{a.by_cpu}-{m}", rivals(b, m, "zio"), k) for k in kinds]
            if any(rs): print(f"| {c} | {CORES[m]} | " + " | ".join(f"{r:.2f}" if r else "—" for r in rs) + " |")
    trouble()
    sys.exit()
if a.compact:
    ours = a.compact.split(",")
    known(ours)
    title = lambda n: shown(n + "-x")[:-2]
    def lines(b, c, m): # what the last of ours is compared with
        if len(ours) > 1: yield title(ours[0]), [f"{ours[0]}-{m}"]
        if "zio" in OTHERS: yield "zio", rivals(b, m, "zio")
        if OTHERS not in ([], ["zio"]): yield ("最快的" if a.zh else "the fastest"), [e for f in OTHERS for e in rivals(b, m, f)]
    to = lambda n: "to " + n if not a.zh else "比 " + n if n.isascii() else "比" + n
    heads = [title(n) for n in ours] + OTHERS + [to(n) for n, _ in lines("", "", "")]
    print("| | | " + " | ".join(heads) + " |\n|" + "---|" * (len(heads) + 2))
    for b, c in CASES:
        for m in ("st", "mt"):
            keys = [(b, c, f"{n}-{m}") for n in ours]
            if not any(map(cell, keys)): continue
            row = [show(b, c, cell(k)) if k in data else "—" for k in keys]
            for f in OTHERS:
                cs = [x for x in (cell((b, c, e)) for e in rivals(b, m, f)) if x]
                row.append(show(b, c, (max if b in ("tcp", "http") else min)(cs)) if cs else "—")
            for _, es in lines(b, c, m):
                r = ratio(b, c, keys[-1][2], es)
                row.append("—" if r is None else f"{r:.2f}")
            print(f"| {c} | {CORES[m]} | " + " | ".join(row) + " |")
    trouble()
    sys.exit()
print(f"{len(a.logs)} logs, " + "; ".join(sorted({f'{m["cpu"][0]}, {m["cores"]} cores, Linux {m["kernel"]}' for m in machines.values()})))
for b in ("sleep", "queue_ping_pong", "worker_pool"):
    table(f"{b}, single-threaded, ms", b, "st"); table(f"{b}, multi-threaded, ms", b, "mt")
table("tcp, msgs/s", ("tcp", ["lat", "many", "pipe"]), "net")
table("tcp, GB/s", ("tcp", ["send1", "send8", "recv1", "recv8"]), "net")
table("http, req/s", "http", "net")

if a.against:
    print(f"\n**{a.against} against the others** (how much faster we are, x; below 1: we lose)\n")
    fams = ["zio", "tokio", "go", "asio", "photon"]
    print("| case | cores | " + " | ".join(fams) + " |\n|" + "---|" * (len(fams) + 2))
    for b, c in CASES:
        for m in ("st", "mt"):
            rs = [ratio(b, c, f"{a.against}-{m}", rivals(b, m, f)) for f in fams]
            if any(rs): print(f"| {b} {c} | {m} | " + " | ".join(f"{r:.2f}" if r else "—" for r in rs) + " |")
trouble()
