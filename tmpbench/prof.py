#!/usr/bin/env python3
"""prof.py TREE ROUNDS: on what the processors spend their time in fan_out-cpu, in ms a run, by function; kernel time by how one came into it"""
import importlib.util, os, re, subprocess, sys, collections as C
T = os.path.abspath(sys.argv[1]); rounds = int(sys.argv[2])
spec = importlib.util.spec_from_file_location("bench", T + "/bench.py")
bench = importlib.util.module_from_spec(spec); spec.loader.exec_module(bench)
cells = bench.BENCHMARKS["worker_pool"](10000).cases
def ours(n):
    p = f"{T}/pion/{n}"
    return f"{p}/here/worker_pool" if os.path.exists(f"{p}/here/worker_pool") else f"{p}/worker_pool"
def run(cmd, **kw):
    try: return subprocess.run(cmd, capture_output=True, text=True, timeout=60, **kw)
    except subprocess.TimeoutExpired: return None
E = [(f"{v}-{m}", [ours(v), "--" + m], {}, "--") for v in os.environ.get("ST", "now").split(",") for m in ("mt", "st")]
E += [(e.label, e.argv, e.env, e.dash) for e in bench._WORKER_POOL_ENGINES if e.label in ("zio-mt-native", "tokio-mt", "go-mt")]
F = 20000
for c in os.environ.get("CELLS", "fan_out-cpu").split(","):
    p = cells[c]
    # what the tasks alone cost: hardly any work, and few numbers
    for name, argv, env, dash in E:
        for n in (1000, 10000):
            ms = []
            for r in range(11):
                x = run(argv + [f"{dash}{k}={v}" for k, v in dict(p, **{"num-items": n, "work": 0}).items()], env=dict(os.environ, **env))
                if x: ms.append(bench.parse_ms(x.stdout + x.stderr))
            ms = sorted(m for m in ms if m); print(f"@@T {c} {name} items={n} work=0 ms {ms[len(ms) // 2] if ms else None}", flush=True)
    for name, argv, env, dash in E:
        by = C.Counter(); n = 0; wall = []
        for r in range(rounds):
            x = run(["sudo", "perf", "record", "-q", "-g", "-e", "cpu-clock", "-F", str(F), "-o", "/tmp/p.data", "--", "env", *[f"{k}={v}" for k, v in env.items()], *argv, *[f"{dash}{k}={v}" for k, v in p.items()]])
            if not x: continue
            wall.append(bench.parse_ms(x.stdout + x.stderr) or 0)
            y = run(["sudo", "perf", "script", "-i", "/tmp/p.data", "-F", "tid,ip,sym,dso"]); n += 1
            for s in y.stdout.split("\n\n"):
                fr = [m for m in (re.match(r"\s*([0-9a-f]+)\s+(.+?)\s+\((.*)\)\s*$", l) for l in s.splitlines()) if m]
                if not fr: continue
                kern = lambda m: "kernel" in m[3] or m[3].startswith("[")
                if not kern(fr[0]): by["u " + fr[0][2][:70]] += 1; continue
                ks = [m[2] for m in fr if kern(m)]
                way = next((k for k in reversed(ks) if re.match(r"(__x64_sys_|__do_sys_|asm_exc_|asm_sysvec_|asm_common_|ret_from_fork|exc_page)", k)), ks[-1])
                by[f"k {way} : {ks[0]}"] += 1; by["K " + way] += 1
        ms = 1000 / F / max(n, 1)
        tot = sum(v for k, v in by.items() if k[0] in "uk") * ms
        print(f"@@P {c} {name} runs {n} wall {sorted(wall)[len(wall) // 2] if wall else 0:.1f} ms, on processors {tot:.1f} ms", flush=True)
        for k, v in by.most_common(46): print(f"@@P {c} {name} {v * ms:8.2f} ms  {k}")
