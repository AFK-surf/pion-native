#!/usr/bin/env python3
"""compare.py SECONDS NAME=PROGRAM...: `small`, built with several versions of `aio`, one after the other and in the other order
the next time, with 1, 2 and 4 cores. Prints the median for a whole call, and how much each differs from the first one, round by
round. Give the first one a second time, under another name: what those two differ by means nothing."""
import os, platform, re, statistics as st, subprocess, sys, time

secs = int(sys.argv[1])
programs = dict(a.split("=", 1) for a in sys.argv[2:])
first = next(iter(programs))
end, got, rounds = time.time() + secs, {}, 0
while not rounds or time.time() < end:
    for name in (list(programs) if rounds % 2 else list(programs)[::-1]):
        for cores in (1, 2, 4):
            r = subprocess.run([*programs[name].split(), str(cores), "50"], capture_output=True, text=True, timeout=60, check=True)
            for what, c, us, tasks, ns in re.findall(r"(all|apart) (\d+) (\d+) (\d+) (\d+)", r.stdout):
                got.setdefault((what, int(us), int(tasks), int(c)), {}).setdefault(name, []).append(int(ns))
    rounds += 1
print(f"{rounds} rounds, {platform.system()} {platform.release()} {platform.version()} {platform.machine()}, {os.cpu_count()} CPUs; µs")
for key in sorted(got):
    what, us, tasks, cores = key
    line = f"{tasks:2} tasks of {us:2} µs" if what == "all" else "there and back    "
    line += f", {cores} core{'s' if cores > 1 else ' '}:"
    for name in (n for n in programs if n in got[key]):
        ns = got[key][name]
        line += f" {name} {st.median(ns) / 1e3:8.2f}"
        if name != first:
            line += f" ({(st.median(b / a for a, b in zip(got[key][first], ns)) - 1) * 100:+6.1f}%)"
    print(line)
