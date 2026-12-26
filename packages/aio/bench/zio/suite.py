#!/usr/bin/env python3
"""Runs the bench.py of zio-benchmarks, unchanged, with more rows, and writes every single result to a log.

    suite.py TREE LOG [--bench sleep,queue_ping_pong,worker_pool,tcp,http] [--rounds 9] [--minutes 0] [--rows REGEX]
             [--cells "1 pair,fan_in"] [--every K]

TREE is what build.sh makes: bench.py and the programs where it looks for them, `pion/NAME/` for each `aio` that is
measured (rows NAME-st and NAME-mt, and without io_uring NAME-epoll-st and NAME-epoll-mt) and `zio/NAME/` for each
further zio. A cell that needs more than SLOW ms is run
three times only, and says so by its number of results. Of programs that were linked several times (NAME.1, NAME.2 .., see
compare.py) --every K takes only each K-th in a round, and in the next round those behind them. NAME.0 runs in every round.
"""
import argparse, importlib.util, json, os, random, re, shlex, subprocess, sys, time

SLOW = 3000
LIMIT = 60

ap = argparse.ArgumentParser()
ap.add_argument("tree")
ap.add_argument("log")
ap.add_argument("--bench", default="sleep,queue_ping_pong,worker_pool,tcp,http")
ap.add_argument("--rounds", type=int, default=9)
ap.add_argument("--minutes", type=float, default=0, help="begin no further round that would end later, if it took as long as the longest one so far")
ap.add_argument("--net", default="", help="only these of pion/ in tcp and http (default: all)")
ap.add_argument("--rows", default="", help="regular expression: only the rows whose names have it")
ap.add_argument("--cells", default="", help="only these, by the names that table.py gives them, without what stands in brackets there")
ap.add_argument("--every", type=int, default=1, metavar="K")
args = ap.parse_args()
tree = os.path.abspath(args.tree)
spec = importlib.util.spec_from_file_location("bench", os.path.join(tree, "bench.py"))
bench = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bench)

log = open(args.log, "a", buffering=1)
def note(**kw):
    log.write(json.dumps(kw) + "\n")

# --- the rows that are added
def names(kind):
    d = os.path.join(tree, kind)
    return sorted(os.listdir(d)) if os.path.isdir(d) else []

E = bench.Engine
for n in names("zio"):
    z = os.path.join(tree, "zio", n)
    for prog, engines in (("sleep", bench._SLEEP_ENGINES), ("queue_ping_pong", bench._PING_PONG_ENGINES),
                          ("worker_pool", bench._WORKER_POOL_ENGINES)):
        engines += [E(f"{n}-st-native", "st", [f"{z}/{prog}_native", "--zio"]),
                    E(f"{n}-mt-native", "mt", [f"{z}/{prog}_native", "--zio-mt"])]
    uring = f"{z}/tcp_server_native_io_uring"
    bench._TCP_SERVERS += [E(f"{n}-uring-st", "mt", [uring, "--zio"]), E(f"{n}-uring-mt", "mt", [uring, "--zio-mt"])]
    bench._HTTP_SERVERS += [E(f"{n}-uring-st", "mt", [uring, "--zio", "--mode=http"]),
                            E(f"{n}-uring-mt", "mt", [uring, "--zio-mt", "--mode=http"])]
def version(s):
    return [int(x) for x in s.split(".")]
lib = os.path.join(tree, "pionlib")
older = os.path.exists(f"{lib}/version") and version(os.confstr("CS_GNU_LIBC_VERSION").split()[1]) < version(open(f"{lib}/version").read())
for n in names("pion"):
    p = os.path.join(tree, "pion", n)
    start = os.path.isfile(f"{p}/sleep_start")
    if older:  # see build.sh
        os.makedirs(f"{p}/here", exist_ok=True)
        for prog in ("sleep", "queue_ping_pong", "worker_pool", "tcp_server", "sleep_start"):
            if not os.path.isfile(f"{p}/{prog}"):
                continue
            with open(f"{p}/here/{prog}", "w") as f:
                f.write("#!/bin/sh\nexec " + shlex.join([f"{lib}/ld-linux-x86-64.so.2", "--library-path", lib, f"{p}/{prog}"]) + ' "$@"\n')
            os.chmod(f"{p}/here/{prog}", 0o755)
        p += "/here"
    for row, begin in ((n, []), (f"{n}-epoll", ["/usr/bin/env", f"LD_PRELOAD={tree}/no_uring.so"])):
        for prog, engines in (("sleep", bench._SLEEP_ENGINES), ("queue_ping_pong", bench._PING_PONG_ENGINES),
                              ("worker_pool", bench._WORKER_POOL_ENGINES)):
            engines += [E(f"{row}-{m}", m, [*begin, f"{p}/{prog}", f"--{m}"]) for m in ("st", "mt")]
        if start and row + "-start" in names("pion"):
            ap.error(f"both {n} and {row}-start would give a row called {row}-start-st")
        if start:
            bench._SLEEP_ENGINES += [E(f"{row}-start-{m}", m, [*begin, f"{p}/sleep_start", f"--{m}"]) for m in ("st", "mt")]
        if not args.net or n in args.net.split(","):
            for m in ("st", "mt"):
                bench._TCP_SERVERS += [E(f"{row}-{m}", "mt", [*begin, f"{p}/tcp_server", f"--{m}"])]
                bench._HTTP_SERVERS += [E(f"{row}-{m}", "mt", [*begin, f"{p}/tcp_server", f"--{m}", "--mode=http"])]

tables = (bench._SLEEP_ENGINES, bench._PING_PONG_ENGINES, bench._WORKER_POOL_ENGINES, bench._TCP_SERVERS, bench._HTTP_SERVERS)
if args.rows:
    for rows in tables:
        rows[:] = [e for e in rows if re.search(args.rows, e.label)]
if args.cells:
    cells = args.cells.split(",")
    def only(make):
        def made(tasks):
            b = make(tasks)
            b.cases = {c: p for c, p in b.cases.items() if c.split(" (")[0] in cells}
            return b
        return made
    bench.BENCHMARKS = {b: only(make) for b, make in bench.BENCHMARKS.items()}
    for scenarios in (bench._TCP_SCENARIOS, bench._HTTP_SCENARIOS):
        scenarios[:] = [s for s in scenarios if s[0] in cells]

# --- every result to the log
now = {}
slow = {}
sums = {}

def run_one(engine, params):
    case = json.dumps(params, sort_keys=True)
    key = (now["bench"], engine.label, case)
    if slow.get(key) and now["round"] > 3:
        return None
    env = dict(os.environ, **engine.env)
    try:
        r = subprocess.run(engine.command(params), capture_output=True, text=True, env=env, timeout=LIMIT)
        text, code = r.stdout + r.stderr, r.returncode
    except subprocess.TimeoutExpired:
        text, code = f"no end after {LIMIT} s", -1
    ms = bench.parse_ms(text)
    if ms is None or ms > SLOW:
        slow[key] = True
    sum_ = re.search(r"checksum=([0-9a-f]+)", text)
    wrong = False
    if sum_:
        wrong = sums.setdefault(case, sum_.group(1)) != sum_.group(1)
    note(bench=now["bench"], round=now["round"], engine=engine.label, mode=engine.mode, params=params, ms=ms, code=code,
         checksum=sum_ and sum_.group(1), wrong=wrong, text=text[-300:] if ms is None or wrong else "")
    return None if wrong else ms

bench.run_one = run_one

class Watch:
    """`subprocess` for the network benchmarks of bench.py: notes which server runs and what its client said."""
    def __getattr__(self, name):
        return getattr(subprocess, name)
    def Popen(self, argv, **kw):
        self.server = argv
        self.started = subprocess.Popen(argv, **kw)
        return self.started
    def run(self, argv, **kw):
        t = time.time()
        r = subprocess.run(argv, **kw)
        text = r.stdout + r.stderr
        http = now["bench"] == "http"
        servers = bench._HTTP_SERVERS if http else bench._TCP_SERVERS
        own = self.server[:-1] if http else self.server[:-2]
        label = [s.label for s in servers if s.argv == own][0]
        note(bench=now["bench"], round=now["round"], engine=label, case=argv[1:-1] if http else argv[2:],
             value=bench.parse_rps(text) if http else bench.parse_throughput(text), code=r.returncode,
             seconds=round(time.time() - t, 2), alive=self.started.poll() is None, text=text[-400:])
        return r

watch = Watch()
real = bench.subprocess
begun = time.time()
todo = [b for b in args.bench.split(",") if (bench.BENCHMARKS[b](0).cases if b in bench.BENCHMARKS else
                                             bench._TCP_SCENARIOS if b == "tcp" else bench._HTTP_SCENARIOS)]
first = random.randrange(args.every)  # another one on each machine
all_rows = [(rows, list(rows)) for rows in tables]
def in_turn(e, r):
    layout = re.search(r"\.([1-9]\d*)-", e.label)
    return not layout or (int(layout[1]) - r) % args.every == 0
note(machine=dict(own_libc=bool(older), libc=os.confstr("CS_GNU_LIBC_VERSION"), cpu=[l.split(":")[1].strip() for l in open("/proc/cpuinfo") if l.startswith("model name")][:1],
                  cores=os.cpu_count(), kernel=os.uname().release, load=os.getloadavg()))
for b in todo:
    note(cases={b: {c: p for c, p in bench.BENCHMARKS[b](10000).cases.items()} if b in bench.BENCHMARKS else
                [[s[0], s[2]] if b == "tcp" else list(s) for s in (bench._TCP_SCENARIOS if b == "tcp" else bench._HTTP_SCENARIOS)]})
longest = 0
for r in range(1, args.rounds + 1):
    began = time.time()
    if args.minutes and r > 1 and began - begun + longest > args.minutes * 60:
        print(f"no time for round {r}", flush=True)
        break
    for rows, all_of_them in all_rows:
        rows[:] = [e for e in all_of_them if in_turn(e, first + r)]
        random.shuffle(rows)  # or one row would always run right behind the same other one
    for b in todo:
        now.update(bench=b, round=r)
        if b == "tcp":
            bench.subprocess = watch
            bench.tcp_run_matrix(bench._TCP_SERVERS, 1, True)
        elif b == "http":
            bench.subprocess = watch
            bench.http_run_matrix(bench._HTTP_SERVERS, 1, True)
        else:
            bench.subprocess = real
            bench.run_matrix(bench.BENCHMARKS[b](10000), 1, True)
    longest = max(longest, time.time() - began)
    print(f"round {r} done after {time.time() - begun:.0f} s", flush=True)
