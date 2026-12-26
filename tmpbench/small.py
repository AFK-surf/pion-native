#!/usr/bin/env python3
"""small.py TREE ROUNDS: 1000 tasks that each get one number and are done (what making them costs), and even work of 1.4 and 4 us, each engine in turn"""
import importlib.util, os, random, subprocess, sys
T = os.path.abspath(sys.argv[1]); rounds = int(sys.argv[2])
spec = importlib.util.spec_from_file_location("bench", T + "/bench.py")
bench = importlib.util.module_from_spec(spec); spec.loader.exec_module(bench)
def ours(n):
    p = f"{T}/pion/{n}"
    return f"{p}/here/worker_pool" if os.path.exists(f"{p}/here/worker_pool") else f"{p}/worker_pool"
E = [(f"{v}-mt", [ours(v), "--mt"], {}, "--") for v in os.environ["ST"].split(",")]
E += [(e.label, e.argv, e.env, e.dash) for e in bench._WORKER_POOL_ENGINES if e.label in ("zio-mt-native", "tokio-mt", "go-mt")]
L = {"make1000": (1000, 1, 1000, 0), "out-1us": (100000, 1, 1000, 1000), "out-4us": (30000, 1, 1000, 3000), "in-1us": (100000, 1000, 1, 1000), "mid-1us": (100000, 16, 64, 1000)}
for r in range(rounds):
    for l, (n, p, c, w) in L.items():
        for name, argv, env, dash in random.sample(E, len(E)):
            try: x = subprocess.run(argv + [f"{dash}num-items={n}", f"{dash}num-producers={p}", f"{dash}num-consumers={c}", f"{dash}work={w}"], capture_output=True, text=True, timeout=20, env=dict(os.environ, **env))
            except subprocess.TimeoutExpired: print(f"SMALL {l} {name} late"); continue
            print(f"SMALL {l} {name} {bench.parse_ms(x.stdout + x.stderr)}", flush=True)
