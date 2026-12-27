#!/usr/bin/env python3
"""compare.py SECONDS LOAD NAME=PROGRAM...: `steady`, built with several versions of `aio`, one after the other and in the other
order the next time, on four cores, with LOAD (`../load.c`) asking at a fixed rate, and in two cells as fast as it gets answers. For
each kind of request: the server's processor time for one, and how much each version differs from the first one, round by round; the
median and the 99th percentile of how long an answer took; how many came in a second, and how much that differs; how often a thread
of the server went to sleep for each; and how much of a processor the clients took, how much they waited for, and how much nobody
took (all four together: 400%). Give the first version a second time, under another name: what those two differ by means nothing.
Linux only.

What a server can do that has nothing left is told by the cell with two threads of clients, where nobody rests. A single one gets less than it wants beside the four
of the server (what it took and what it waited for make some 100% together): how many answers there are goes by how the system shares the processors out."""
import os, platform, re, statistics as st, subprocess, sys, time

# what a request is, how long it computes, how many come in a second (0: as many as get answered), whether some of them come close together, and how many threads the clients have
CELLS = [("here", 2, 10000, 1, 1), ("here", 2, 100000, 1, 1), ("task", 5, 10000, 1, 1), ("all", 5, 10000, 1, 1), ("all", 5, 10000, 0, 1), ("all", 5, 2000, 1, 1), ("all", 5, 40000, 1, 1),
         ("all", 2, 100000, 1, 1), ("all", 5, 0, 1, 1), ("all", 5, 0, 1, 2)]
secs, load = int(sys.argv[1]), sys.argv[2]
programs = dict(a.split("=", 1) for a in sys.argv[3:])
first = next(iter(programs))
cpus = sorted(os.sched_getaffinity(0))
of_ms = max(int(subprocess.run([*programs[first].split(), "turns"], capture_output=True, text=True, check=True).stdout) for _ in range(3))
end, got, rounds, port = time.time() + secs, {}, 0, 21000
while not rounds or time.time() < end:
    for cell in CELLS:
        kind, us, rate, uneven, threads = cell
        for name in (list(programs) if rounds % 2 else list(programs)[::-1]):
            port = port + 1 if port < 29000 else 21000
            args = [load, port, 100, 1, ",".join(map(str, cpus)), ",".join(map(str, cpus[-threads:])), threads, "--", *programs[name].split(), port, 4, kind, of_ms * us // 1000]
            r = subprocess.run([str(a) for a in args], capture_output=True, text=True, timeout=60, env={**os.environ, **({"RATE": str(rate), "UNEVEN": str(uneven)} if rate else {})})
            if r.returncode:
                print("failed:", *args, r.stderr[-300:], flush=True)
                continue
            n = {k: float(v) for k, v in re.findall(r"(\S+) (-?[\d.]+)", r.stdout)}
            got.setdefault(cell, {}).setdefault(name, {})[rounds] = (n["ns/req"] / 1e3, n["p50us"], n["p99us"], n["rps"], n["sleeps/req"], n["clients%"], n["clients-wait%"], n["idle%"])
    rounds += 1
model = next((l.split(":")[1].strip() for l in open("/proc/cpuinfo") if l.startswith("model name")), platform.machine())
print(f"{rounds} rounds, {platform.system()} {platform.release()}, {len(cpus)} CPUs, {model}")
for cell in CELLS:
    kind, us, rate, uneven, threads = cell
    print(f"\n{kind}, {'4 x ' if kind == 'all' else ''}{us} µs, {f'{rate} a second' if rate else 'as many as get answered'}{'' if uneven else ', evenly'}{f', {threads} threads of clients' if threads > 1 else ''}")
    print(f"  {'':12} {'processor time, µs':>27} | {'an answer took, µs':>18} | {'a second':>16} | sleeps | clients take, wait | nobody")
    for name in programs:
        mine, base = got.get(cell, {}).get(name, {}), got.get(cell, {}).get(first, {})
        both = mine.keys() & base.keys() # one that failed leaves its round out
        if not both: continue
        m = [st.median(x[i] for x in mine.values()) for i in range(8)]
        diff = ["" if name == first else f"{(st.median(mine[r][i] / base[r][i] for r in both) - 1) * 100:+.1f}%" for i in (0, 3)]
        print(f"  {name:12} {m[0]:18.2f} {diff[0]:>8} | {m[1]:9.0f} {m[2]:8.0f} | {m[3]:8.0f}{diff[1]:>8} | {m[4]:6.3f} | {m[5]:12.0f}% {m[6]:4.0f}% | {m[7]:5.0f}%")
