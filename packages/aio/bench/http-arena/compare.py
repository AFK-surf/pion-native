#!/usr/bin/env python3
"""compare.py [--against NAME] LOG...: from the logs of compare.sh, each copy of aio against the first one that was named, or against NAME.

A ratio is taken in the same round on the same machine: its median over the rounds of a machine, then over the machines.
"from..to" are the lowest and the highest machine. A wrong answer is one whose status is not 2xx: nobody looks at what lies in it.
Where a round failed or is missing, or had wrong answers, the numbers do not count: it says so and exits with 1."""
import collections, json, re, statistics as st, sys


def us(s):
    n, unit = re.fullmatch(r"([\d.]+)(us|ms|s)", s).groups()
    return float(n) * {"us": 1, "ms": 1e3, "s": 1e6}[unit]


def row(name, profile, turn, cpu, memory):
    """compare.sh gives what the generator said, the µs that the server ran and its KiB: one line for the log."""
    said = sys.stdin.read()
    if '"achieved_rate"' in said:  # zrk, which holds a rate
        d = json.loads(said[said.index("{"):said.rindex("}") + 1])
        if d["requests"]:
            return "ROW " + json.dumps(dict(name=name, profile=profile, round=int(turn), rate=d["achieved_rate"], each=int(cpu) / d["requests"],
                                            mean=d["latency_us"]["mean"], p99=d["latency_us"]["p99"], memory=int(memory) / 1024,
                                            wrong=sum(d["status_codes"][k] for k in ("3xx", "4xx", "5xx"))))
    done = re.search(r"in ([\d.]+)s, (\d+) responses", said)
    late = re.search(r"Latency +(\S+) +(\S+) +(\S+) +(\S+)", said)
    codes = re.search(r"3xx=(\d+), 4xx=(\d+), 5xx=(\d+)", said)
    if not (done and late and codes and int(done[2])):
        return "FAILED %s %s %s " % (name, profile, turn) + said[-300:].replace("\n", " | ")
    n = int(done[2])
    return "ROW " + json.dumps(dict(name=name, profile=profile, round=int(turn), rate=n / float(done[1]), each=int(cpu) / n, mean=us(late[1]),
                                    p99=us(late[4]), memory=int(memory) / 1024, wrong=sum(map(int, codes.groups()))))


def table(paths, against=None):
    rows, names, entries, failed = {}, [], {}, set()
    for path in paths:
        for line in open(path, errors="replace"):
            if "NAMES " in line:
                entries[path] = line.split("NAMES ", 1)[1].split()
                names += [n for n in line.split("NAMES ", 1)[1].split() if n not in names]
            elif "ROW {" in line:
                r = json.loads(line[line.index("ROW {") + 4:])
                key = path, r["round"], r["profile"], r["name"]
                if key in rows:
                    sys.exit(f"{path}: round {key[1]} of {key[3]}, {key[2]}, is there twice")
                rows[key] = r
            elif "FAILED " in line:
                name, profile, turn = line.split("FAILED ", 1)[1].split()[:3]
                failed.add((path, int(turn), profile, name))
    for path, turn, profile, _ in {*rows, *failed}:  # in a round each has its turn
        failed |= {(path, turn, profile, name) for name in entries.get(path, []) if (path, turn, profile, name) not in rows}
    for profile in dict.fromkeys(k[2] for k in [*rows, *sorted(failed)]):
        print(f"\n{profile:14}{'requests/s':>11}{'ratio':>8}{'from..to':>12}{'CPU each':>12}{'ratio':>8}{'mean':>11}{'p99':>11}{'ratio':>8}{'memory':>10}")
        for name in names:
            own, ratio = collections.defaultdict(list), collections.defaultdict(list)
            for (path, turn, p, n), r in rows.items():
                base = rows.get((path, turn, profile, against or names[0]))
                if p == profile and n == name and base:
                    own[path].append(r)
                    ratio[path].append({k: 100 * r[k] / base[k] for k in ("rate", "each", "p99")})
            no = sum(k[2:] == (profile, name) for k in failed)
            if not own:
                if no:
                    print(f"{name:14}  {no} without an answer")
                continue
            of = lambda by, k: [st.median(r[k] for r in rs) for rs in by.values()]
            mid = lambda by, k: st.median(of(by, k))
            wrong = sum(r["wrong"] for rs in own.values() for r in rs)
            print(f"{name:14}{mid(own, 'rate'):11,.0f}{mid(ratio, 'rate'):7.1f}%{min(of(ratio, 'rate')):6.0f}..{max(of(ratio, 'rate')):<4.0f}"
                  f"{mid(own, 'each'):9.2f} µs{mid(ratio, 'each'):7.1f}%{mid(own, 'mean') / 1e3:8.2f} ms{mid(own, 'p99') / 1e3:8.2f} ms"
                  f"{mid(ratio, 'p99'):7.1f}%{mid(own, 'memory'):6.0f} MiB" + (f"  {wrong} wrong answers" * (wrong > 0)) + f"  {no} without an answer" * (no > 0))
    wrong = sum(r["wrong"] for r in rows.values())
    if failed or wrong:
        sys.exit(f"These numbers do not count: {len(failed)} measurements without an answer, {wrong} wrong answers")


if sys.argv[1] == "--row":
    print(row(*sys.argv[2:]))
elif sys.argv[1] == "--against":
    table(sys.argv[3:], sys.argv[2])
else:
    table(sys.argv[1:])
