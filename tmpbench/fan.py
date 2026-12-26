#!/usr/bin/env python3
"""fan.py TREE PART: where the time of fan_in and fan_out goes, with several cores. PART: count | stat | lines"""
import importlib.util, json, os, re, subprocess, sys, collections as C, time
T = os.path.abspath(sys.argv[1]); part = sys.argv[2]
spec = importlib.util.spec_from_file_location("bench", T + "/bench.py")
bench = importlib.util.module_from_spec(spec); spec.loader.exec_module(bench)
cells = bench.BENCHMARKS["worker_pool"](10000).cases
only = os.environ.get("CELLS"); cells = {k: v for k, v in cells.items() if not only or k in only.split(",")}
def ours(n):
    p = f"{T}/pion/{n}"
    return f"{p}/here/worker_pool" if os.path.exists(f"{p}/here/worker_pool") else f"{p}/worker_pool"
def flags(p, dash="--"): return [f"{dash}{k}={v}" for k, v in p.items()]
def run(cmd, **kw):
    try: return subprocess.run(cmd, capture_output=True, text=True, timeout=60, **kw)
    except subprocess.TimeoutExpired: return None
if part == "count":
    for r in range(int(os.environ.get("ROUNDS", 7))):
        for v in os.environ.get("KINDS", "mainc,movesc,pullc,spinc").split(","):
            for mode in ("--mt", "--st") if r < 3 else ("--mt",):
                for c, p in cells.items():
                    x = run([ours(v), mode, *flags(p)])
                    if not x: print("no end", v, c); continue
                    ms = bench.parse_ms(x.stdout + x.stderr)
                    for l in x.stderr.splitlines():
                        if l.startswith("@@C "): print("@@C " + json.dumps(dict(kind=v, mode=mode[2:], cell=c, ms=ms, items=p["num-items"], d=json.loads(l[4:]))), flush=True)
elif part == "stat":
    calls = "futex write read io_uring_enter epoll_wait epoll_pwait epoll_pwait2 epoll_ctl nanosleep clock_nanosleep sched_yield membarrier".split()
    ev = ",".join(["task-clock", "context-switches", "cpu-migrations", "raw_syscalls:sys_enter"] + [f"syscalls:sys_enter_{c}" for c in calls])
    E = [(f"{v}-mt", [ours(v), "--mt"], {}, "--") for v in os.environ.get("ST", "main,now,lap").split(",")]
    E += [(e.label, e.argv, e.env, e.dash) for e in bench._WORKER_POOL_ENGINES if e.label in ("zio-mt-native", "tokio-mt", "go-mt")]
    for r in range(int(os.environ.get("ROUNDS", 5))):
        for name, argv, env, dash in E:
            for c, p in cells.items():
                x = run(["sudo", "-E", "perf", "stat", "-x,", "-o", "/tmp/stat.out", "-e", ev, "--", "env", *[f"{k}={v}" for k, v in env.items()], *argv, *flags(p, dash)], env=dict(os.environ))
                if not x: print("no end", name, c); continue
                d = {}
                for l in open("/tmp/stat.out"):
                    f = l.strip().split(",")
                    if len(f) > 2 and f[0] and f[0][0].isdigit(): d[f[2].replace("syscalls:sys_enter_", "").replace("raw_syscalls:sys_enter", "all")] = float(f[0])
                print("@@S " + json.dumps(dict(engine=name, cell=c, ms=bench.parse_ms(x.stdout + x.stderr), items=p["num-items"], n=d)), flush=True)
elif part == "lines":
    exe = f"{T}/pion/maing/worker_pool"
    sym = {}
    for l in run(["nm", exe]).stdout.splitlines():
        f = l.split()
        if len(f) == 3 and f[1] in "tT": sym[f[2]] = int(f[0], 16)
    for c, p in cells.items():
        tot = C.Counter(); at = C.Counter(); n = 0; ms = []
        for r in range(int(os.environ.get("ROUNDS", 12))):
            x = run(["sudo", "perf", "record", "-q", "-e", "cpu-clock", "-F", "20000", "-o", "/tmp/p.data", "--", ours("maing"), "--mt", *flags(p)])
            if not x: continue
            ms.append(bench.parse_ms(x.stdout + x.stderr))
            y = run(["sudo", "perf", "script", "-i", "/tmp/p.data", "-F", "tid,ip,sym,symoff,dso"])
            by = C.defaultdict(C.Counter); k = C.Counter()
            for l in y.stdout.splitlines():
                m = re.match(r"\s*(\d+)\s+([0-9a-f]+)\s+(.+?)\s+\((.*)\)\s*$", l)
                if not m: continue
                tid, ip, s, dso = m[1], m[2], m[3], m[4]
                name, _, off = s.partition("+")
                u = "worker_pool" in dso
                by[tid][("u" if u else "k" if "kernel" in dso else "o", name, int(off, 16) if off else 0)] += 1
                if u and name.startswith("chan_" + ("recv" if c.startswith("fan_in") else "send")): k[tid] += 1
            if not k: continue
            tid = k.most_common(1)[0][0]   # the thread of the one consumer or producer
            at.update(by[tid]); n += 1
        whole = sum(at.values()) or 1
        kern = sum(v for (w, _, _), v in at.items() if w == "k"); other = sum(v for (w, _, _), v in at.items() if w == "o")
        print("@@L " + json.dumps(dict(cell=c, runs=n, ms=ms, samples=whole, kernel=kern / whole, libs=other / whole)))
        addrs = C.Counter()
        for (w, name, off), v in at.items():
            if w == "u" and name in sym: addrs[sym[name] + off] += v
        fn = C.Counter(); ln = C.Counter(); cur = None; chain = {}
        if addrs:
            q = run(["addr2line", "-a", "-i", "-f", "-e", exe, *[hex(a) for a in addrs]]).stdout.split("\n"); i = 0
            while i < len(q) - 1:
                if q[i].startswith("0x"): cur = int(q[i], 16); chain[cur] = []; i += 1; continue
                chain[cur].append((q[i], os.path.basename(q[i + 1].split(" ")[0]))); i += 2
        for a, v in addrs.items():
            x = chain.get(a) or [("?", "?")]
            fn["<".join(y[0] for y in x[:3])] += v; ln[x[0][1] + " " + x[0][0]] += v
        for name, v in fn.most_common(25): print(f"@@l {c:12} {100 * v / whole:5.1f}%  {name}")
        for name, v in ln.most_common(40): print(f"@@l {c:12} {100 * v / whole:5.1f}%      {name}")
        ks = C.Counter()
        for (w, name, off), v in at.items():
            if w != "u": ks[name] += v
        for name, v in ks.most_common(25): print(f"@@l {c:12} {100 * v / whole:5.1f}%  [k] {name}")
