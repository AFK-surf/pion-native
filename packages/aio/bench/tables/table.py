"""table.py LOG.. [zh]: the README's tables from what run.sh printed, one LOG for each machine, in English or in Chinese.

A number is the middle one of the machines with that kernel, for each of them the middle one of its rounds. "More" and "less" are medians of what one round of one machine gave, and
"the same" stands where the rounds do not tell: a coin thrown as often would be as one-sided in more than one case of ten."""
import math
import re
import sys
from collections import Counter, defaultdict
from statistics import median

KINDS = ["auto", "fibers", "threads", "batch", "zig17", "zig18"]
BATCH = {"batch": "`recv`, `Uring`", "batch-epoll": "`recv`, `Epoll`", "standing": "`recv_all`, `Uring`", "standing-epoll": "`recv_all`, `Epoll`"}
NAMES = {"auto": "`Auto`", "fibers": "`Fibers`", "threads": "`Threads`", "batch": "`Batch`, `Uring`",
         "zig17": "Zig 0.17.1 `Threaded`", "zig18": "Zig 0.18-dev `Evented`"}


class En:
    hand, by_hand = "By hand", "By hand, `pread`, `pwrite`"
    more, less, same = "{}% more", "{}% less", "the same"
    ms, mb, late = "{} ms", "{} MB", "more than 2 s"
    names = NAMES
    connections, clients, talking, each = "Connections", "Clients", "Who talks", "4 KB each, µs"
    easy = "5000, not busy all the time"
    who = {"all": "all", "half": "half of them, drawn at random", "one": "half of them, all on one core"}
    rows = {"rps1": "One core, answers a second", "p50": "One core, half of the answers within", "p99": "One core, the slowest 1%", "all": "One core, 4000 come at once beside 1000: until all had an answer",
            "rps2": "Two cores, answers a second", "mem": "Memory, page tables too"}
    of_5000 = "5000 connections"
    files = {"read": "Read, in memory, ", "write": "Write, ", "dread": "`direct` read, ", "dwrite": "`direct` write, "}
    at_once = {1: "one at a time", 32: "32 at a time"}
    one_core = "the same, `cores=1`"


class Zh(En):
    hand, by_hand = "手写", "手写，`pread`、`pwrite`"
    more, less, same = "多 {}%", "少 {}%", "一样"
    ms, mb, late = "{} 毫秒", "{} MB", "超过 2 秒"
    names = {**NAMES, "batch": "`Batch`，`Uring`"}
    connections, clients, talking, each = "连接数", "客户", "谁在说话", "每次 4 KB，微秒"
    easy = "5000，没有跑满"
    who = {"all": "全部", "half": "随机一半", "one": "一半，全挤在一个核上"}
    rows = {"rps1": "一个核，每秒回答", "p50": "一个核，一半的回答不超过", "p99": "一个核，最慢的 1%", "all": "一个核，已有 1000 个，又同时来 4000 个：到全部答过一次", "rps2": "两个核，每秒回答", "mem": "内存，含页表"}
    of_5000 = "5000 个连接"
    files = {"read": "读内存里已有的，", "write": "写，", "dread": "`direct` 读，", "dwrite": "`direct` 写，"}
    at_once = {1: "一次一个", 32: "同时 32 个"}
    one_core = "同上，`cores=1`"


def thousands(w, n):
    return f"{n / 1e4:.1f} 万" if w is Zh else f"{round(n, -3):,.0f}"


def read(logs):
    echo, file, lacks, machines = defaultdict(dict), defaultdict(dict), Counter(), []
    for log in logs:
        text = open(log, encoding="utf-8", errors="replace").read()
        kernel = re.search(r"^system Linux (\d+\.\d+)", text, re.M).group(1)
        machines.append((kernel, re.search(r"^processor (.*)", text, re.M).group(1)))
        for line in text.splitlines():
            what, *p = line.split()
            if what not in ("echo", "file"):
                continue
            fields, rest = (p[1:6], p[6:]) if what == "echo" else (p[1:5], p[5:])
            v = {a: float(b) for a, b in zip(rest[::2], rest[1::2]) if re.fullmatch(r"-?[\d.]+", b)}
            if v.get("rps" if what == "echo" else "cpu", 0) <= 0:
                lacks[(kernel, what, *fields)] += 1
            else:
                (echo if what == "echo" else file)[(kernel, *fields)][log, p[0]] = v
    return echo, file, lacks, machines


def tell(w, ratios, bold=10):
    """What a median of ratios says, in words."""
    n, up = len(ratios), sum(r > 1 for r in ratios)
    if not n:
        return ""
    chance = 2 * sum(math.comb(n, k) for k in range(max(up, n - up), n + 1)) / 2 ** n
    by = round(100 * abs(median(ratios) - 1))
    if chance > 0.1 or not by:
        return w.same
    said = (w.more if median(ratios) > 1 else w.less).format(by)
    return f"**{said}**" if median(ratios) > 1 and by >= bold else said


def against(cells, base, field):
    return [v[field] / base[at][field] for at, v in cells.items() if at in base]


def table(head, rows):
    return "\n".join("| " + " | ".join(r) + " |" for r in [head, ["---"] * len(head), *rows]) + "\n"


def main():
    args = sys.argv[1:]
    w = Zh if "zh" in args else En
    echo, file, lacks, machines = read([a for a in args if a not in ("zh", "en")])
    kernels = sorted({k for k, _ in machines}, key=lambda k: [-int(x) for x in k.split(".")])
    mid = lambda cells, f: median(median(f(v) for at, v in cells.items() if at[0] == log) for log in {at[0] for at in cells}) if cells else None
    get = lambda *key: echo.get(key, {})

    for kinds in (w.names, {k: v.replace(", ", "，") if w is Zh else v for k, v in BATCH.items()}):
        rows = []
        for conns, rate, says in (("100", "0", "100"), ("1000", "0", "1000"), ("5000", "0", "5000"), ("5000", "40000", w.easy)):
            for k in kernels:
                base = get(k, conns, rate, "1", "all", "hand")
                rows.append([says, k] + [tell(w, against(get(k, conns, rate, "1", "all", kind), base, "ns/req")) for kind in kinds])
        print(table([w.connections, "Linux", *kinds.values()], rows))

    rows = []
    shows = {"rps1": ("1", lambda v: v["rps"], lambda x: thousands(w, x)), "p99": ("1", lambda v: v["p99us"] / 1e3, lambda x: w.ms.format(round(x))),
             "p50": ("1", lambda v: v["p50us"] / 1e3, lambda x: w.ms.format(round(x) if x >= 10 else round(x, 1))),
             "all": ("1", lambda v: v["all"] if v["all"] >= 0 else math.inf, lambda x: w.late if x == math.inf else w.ms.format(round(x))), "rps2": ("2", lambda v: v["rps"], lambda x: thousands(w, x)),
             "mem": ("1", lambda v: (v["rssK"] + v["pteK"]) / 1024, lambda x: w.mb.format(round(x)))}
    for row in w.rows:
        cores, f, show = shows[row]
        for k in kernels:
            had = [mid(get(k, "5000", "0", cores, "come" if row == "all" else "all", kind), f) for kind in ["hand"] + KINDS]
            rows.append([w.rows[row], k] + ["" if x is None else show(x) for x in had])
    print(table([w.of_5000, "Linux", w.hand] + [w.names[k] for k in KINDS], rows))

    rows = []
    for conns, who in (("100", "all"), ("5000", "all"), ("5000", "half"), ("5000", "one")):
        for k in kernels:
            cells = {kind: get(k, conns, "0", "2", who, kind) for kind in ("auto", "fibers", "zig18")}
            had = [thousands(w, mid(c, lambda v: v["rps"])) if c else "" for c in cells.values()]
            rows.append([conns, w.who[who], k] + had + [tell(w, against(cells["fibers"], cells["zig18"], "rps"), bold=1000)])
    print(table([w.clients, w.talking, "Linux", w.names["auto"], w.names["fibers"], w.names["zig18"], ""], rows))

    rows = []
    for direct in ("0", "1"):
        for how in ("read", "write"):
            for many, cores in ((1, ""), (32, ""), (32, "-1")):
                for k in kernels:
                    had = [mid(file.get((k, how, str(many), direct, kind + cores), {}), lambda v: v["cpu"] / v["ops"]) for kind in ["hand"] + KINDS]
                    if not cores or any(had):
                        rows.append([w.one_core if cores else w.files["d" * int(direct) + how] + w.at_once[many], k] + ["" if x is None else f"{x:.1f}" for x in had])
    print(table([w.each, "Linux", w.by_hand] + [w.names[k] for k in KINDS], rows))

    for k, n in sorted(Counter(machines).items()):
        print(n, *k, file=sys.stderr)
    rounds = [len(c) for c in list(echo.values()) + list(file.values())]
    print("rounds in a cell:", min(rounds, default=0), "to", max(rounds, default=0), "; gave nothing:", dict(lacks), file=sys.stderr)


main()
