#!/usr/bin/env python3
"""compare.py SECONDS WAYS NAME=PROGRAM...: `fair`, built with several versions of `aio`, one after the other and in the other order
the next time, each with `Fibers`. The first one runs with a thread for each task as well: on Linux on as many processors as the
others have cores, elsewhere on all of them. WAYS are some of those in `src/main.pion` (`recv,mutex`), each once, or `all`. Each program
needs a name of its own, and none is called `threads`.

Prints a table for each way: the longest that anybody waited in a run (the lowest and the highest of all rounds), how much of its
share the task with the fewest pieces had, and how many pieces were done in a second, with how much that differs from the first one,
round by round. In bold: more than 0.1 s, and more than twice as long as with threads, in half of the rounds or more. A run lasts
for 0.3 s as a rule, so nobody waits for much longer than that. Every run's own line goes to stderr.

With `ask` and `box` it also says how often the system was asked to send for each piece, which has a question and an answer. That says little about the
machine, but all about whether what those who share a connection send still goes together. A row is in bold there if a version asks more than twice as
often as the first one. The same program a second time does that now and then too, in 2 of 360 rows of a single round of `ask`. So the exit code goes by
the middle of all rows of a way with as many cores: it is 1 if a version asks more than twice as often there, with any number of them.

Where a run failed the row says so, and is never in bold: it does not count for that version, and for none if the one that failed was
with threads. The exit code is 1 then.

Give the first one a second time, under another name: what those two differ by means nothing. And take two rounds or more: the longest wait
of a row was more than twice as long, or less than half as long, that second time in 55 of 360 rows of a single round, and in 5 of 84 by the
middle of two. A round of one way takes each program, and the threads as well, 4 to 20 s, and one of `all` 3 minutes. With SECONDS=0 there is
one round."""
import os, platform, re, statistics as st, subprocess, sys, time

ALONE = {"none": "each only computes", "recv": "each takes a value out of a queue and computes", "try_recv": "each takes a value out of a queue and computes",
         "take": "each takes a value out of a queue (`io.take`) and computes", "bound": "each takes a value out of a queue and computes, inside `aio::on_one_thread`",
         "send": "each puts a value into a queue and computes", "try_send": "each puts a value into a queue and computes", "put": "each puts a value into a queue (`io.put`) and computes",
         "locked": "each reads 100 bytes of a file and computes, both while it has a `Mutex` of its own"}
SHARED = {"mutex": "each computes while it has the one `Mutex`", "lock": "each computes while it has the one `aio::Lock`",
          "pool": "each takes one of 6 values out of a queue, computes and puts it back", "room": "each puts a value into a queue with room for 6, computes and takes one out",
          "ask": "each asks over the one connection that they all share, and at its other end a task computes for it and answers",
          "box": "each asks over the one connection that they all share, and at its other end a task computes for it and answers, but at each end one task sends for all others"}
TOGETHER = "ask", "box"
programs = {name: program for name, is_one, program in (a.partition("=") for a in sys.argv[3:]) if is_one and name != "threads"}
ways = [*ALONE, *SHARED] if sys.argv[2:3] == ["all"] else "".join(sys.argv[2:3]).split(",")
if not programs or len(programs) < len(sys.argv) - 3 or len({*ways}) < len(ways) or not {*ways} <= {*ALONE, *SHARED}:
    sys.exit(__doc__)
secs, first, cpus = int(sys.argv[1]), next(iter(programs)), sorted(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity") else []

def cells(way): # µs for each piece, cores, tasks, µs behind it without the lock
    for us in (1000,) if way == "none" else (1, 10, 100, 1000, 10000):
        for cores in [c for c in (1, 2, 4) if c <= (len(cpus) or os.cpu_count())]:
            yield from ((us, cores, 24, between) for between in (0, us)) if way in SHARED else ((us, cores, tasks, 0) for tasks in (cores + 1, 8 * cores, 32 * cores))

def run(name, way, us, cores, tasks, between):
    """What `fair` said, or None if it failed."""
    kind = "threads" if name == "threads" else "fibers"
    ms = max(300, 4 * tasks * us // 1000 // (1 if way in SHARED else cores)) # each could have at least four turns
    args = [*programs[first if name == "threads" else name].split(), cores, way, us, tasks, ms, between]
    fewer = {"preexec_fn": lambda: os.sched_setaffinity(0, cpus[-cores:])} if kind == "threads" and cpus else {}
    try:
        r = subprocess.run([str(a) for a in args], capture_output=True, text=True, timeout=60, env={**os.environ, "PION_AIO_TASKS": kind}, **fewer)
        good = r.returncode == 0 and r.stdout.startswith(kind + " ")
        said = r.stdout.strip() if good else f"FAILED with {r.returncode}: {(r.stdout + r.stderr).strip()[-300:]}"
    except subprocess.TimeoutExpired:
        good, said = False, "FAILED: not over after 60 s"
    print(f"{name}: {way} {us} µs, {cores} cores, {tasks} tasks, {between} µs without: {said}", file=sys.stderr, flush=True)
    return {k: int(v) for k, v in re.findall(r"(\w+) (\d+)", said)} if good else None

def model():
    if os.path.exists("/proc/cpuinfo"):
        return next((l.split(":")[1].strip() for l in open("/proc/cpuinfo") if l.startswith("model name")), platform.machine())
    r = subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"], capture_output=True, text=True) if platform.system() == "Darwin" else None
    return r.stdout.strip() if r else platform.processor()

def load(): return f"{os.getloadavg()[0]:.1f}" if hasattr(os, "getloadavg") else "?"

names, end, got, rounds, before = ["threads", *programs], time.time() + secs, {}, 0, load() # got: for each cell and name what each round brought
while not rounds or time.time() < end:
    for way in ways:
        for cell in cells(way):
            for name in names if rounds % 2 else names[::-1]:
                got.setdefault((way, *cell), {}).setdefault(name, []).append(run(name, way, *cell))
    rounds += 1

def ms(us): return f"{us / 1000:.0f}" if us >= 9950 else f"{us / 1000:.1f}"

def whole(cell, name): # whether that row counts for that version
    return None not in got[cell][name] + got[cell]["threads"]

def starves(cell, name):
    if name == "threads" or not whole(cell, name):
        return False
    long = [a["longest"] > 100000 and a["longest"] > 2 * b["longest"] for a, b in zip(got[cell][name], got[cell]["threads"])]
    return 2 * sum(long) >= len(long)

def longest(cell, name):
    waits = sorted(a["longest"] for a in got[cell][name] if a)
    text = "" if not waits else ms(waits[0]) if ms(waits[0]) == ms(waits[-1]) else f"{ms(waits[0])}–{ms(waits[-1])}"
    if None in got[cell][name]:
        text = f"{text} ({got[cell][name].count(None)} failed)".strip()
    return f"**{text}**" if starves(cell, name) else text

def fewest(cell, name): # in % of what each would have if all had the same
    share = [a["fewest"] * cell[3] / a["pieces"] * 100 for a in got[cell][name] if a and a["pieces"]]
    return f"{st.median(share):.0f}" if share else "–"

def calls(cell, name): # of the system to send, for each piece; None where nobody counts them
    each = [a["sends"] / a["pieces"] for a in got[cell][name] if a and a["pieces"] and a.get("sends", -1) >= 0]
    return st.median(each) if each else None

def times_as_many(cell, name): # of them as the first one makes
    was, now = calls(cell, first), calls(cell, name)
    return now / was if was and now else 0

def a_piece(cell, name):
    n = calls(cell, name)
    return "–" if n is None else f"**{n:.2f}**" if name != "threads" and times_as_many(cell, name) > 2 else f"{n:.2f}"

def a_second(cell, name):
    rate = {n: [a["pieces"] / a["took"] * 1e6 if a else 0 for a in got[cell][n]] for n in (first, name)}
    both = [b / a for a, b in zip(rate[first], rate[name]) if a and b]
    text = f"{st.median([r for r in rate[name] if r]):,.0f}" if any(rate[name]) else "–"
    return text + (f" ({(st.median(both) - 1) * 100:+.1f}%)" if both and name != first else "")

print(f"{rounds} round{'s' if rounds > 1 else ''}, {platform.system()} {platform.release()}, {len(cpus) or os.cpu_count()} CPUs, {model()}, load {before} before and {load()} behind it")
for way in ways:
    print(f"\n`{way}`: {ALONE.get(way) or SHARED[way]}. " + ("How long one of 24 waits for that:" if way in SHARED else "How late one goes on that sleeps for 1 ms beside them:") + "\n")
    heads = [f"longest, ms: {names[0]}", *names[1:], f"fewest, % of its share: {names[0]}", *names[1:], f"pieces a second: {first}", *names[2:]]
    if way in TOGETHER:
        heads += [f"sends for a piece: {names[0]}", *names[1:]]
    print("| µs | cores |", "µs without it" if way in SHARED else "tasks", "|", " | ".join(heads), "|\n" + "| ---: " * (3 + len(heads)) + "|")
    for cell in [c for c in got if c[0] == way]:
        _, us, cores, tasks, between = cell
        row = [us, cores, between if way in SHARED else tasks, *(longest(cell, n) for n in names), *(fewest(cell, n) for n in names), *(a_second(cell, n) for n in programs)]
        if way in TOGETHER:
            row += [a_piece(cell, n) for n in names]
        print("|", " | ".join(map(str, row)), "|")
print("\nSomebody waits for more than 0.1 s, and more than twice as long as with threads: "
      + ", ".join(f"{n} in {sum(starves(c, n) for c in got)} of {sum(whole(c, n) for c in got)}" for n in programs) + " rows.")
alone = set()
for way in [w for w in ways if w in TOGETHER and len(programs) > 1]:
    asked = {cores: [c for c in got if c[0] == way and c[2] == cores] for cores in sorted({c[2] for c in got if c[0] == way})}
    more = {n: [st.median(times_as_many(c, n) for c in rows) for rows in asked.values()] for n in programs if n != first}
    alone |= {n for n, by in more.items() if any(k > 2 for k in by)}
    print(f"`{way}`: times as many sends for a piece as `{first}`, by the middle of all rows with {', '.join(map(str, asked))} cores: " + "; ".join(f"{n} {', '.join(f'{k:.2f}' for k in by)}" for n, by in more.items()) + ".")
if alone:
    print(f"What those who share a connection send does NOT go together any more with: {', '.join(n for n in programs if n in alone)}.")
failed = sum(runs.count(None) for cell in got.values() for runs in cell.values())
if failed:
    print(f"{failed} runs FAILED, and stderr says how. Of the {len(got)} rows only those count for a version where all its runs went well, and all with threads.")
if failed or alone:
    sys.exit(1)
