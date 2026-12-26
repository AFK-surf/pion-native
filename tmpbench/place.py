#!/usr/bin/env python3
"""place.py TREE ROUNDS VERSIONS: one connection that carries much, and on which hardware threads sender and receiver ran.
Cores of these machines: 0,1 and 2,3 share one each. Prints GB/s, where the two threads that worked most were (the same hardware
thread, the other one of the same core, another core), and what the server did in the kernel."""
import collections as C, os, random, re, socket, subprocess, sys, threading, time
T, rounds, V = os.path.abspath(sys.argv[1]), int(sys.argv[2]), sys.argv[3].split(",")
PIN = [p for p in os.environ.get("PIN", "").split(";") if p]
ver = lambda s: [int(x) for x in s.split(".")]
lib = f"{T}/pionlib"
if os.path.exists(f"{lib}/version") and ver(os.confstr("CS_GNU_LIBC_VERSION").split()[1]) < ver(open(f"{lib}/version").read()):
    for v in V: # as `suite.py` does it
        os.makedirs(f"{T}/pion/{v}/here", exist_ok=True)
        with open(f"{T}/pion/{v}/here/tcp_server", "w") as f: f.write(f"#!/bin/sh\nexec {lib}/ld-linux-x86-64.so.2 --library-path {lib} {T}/pion/{v}/tcp_server \"$@\"\n")
        os.chmod(f"{T}/pion/{v}/here/tcp_server", 0o755)
def prog(v):
    p = f"{T}/pion/{v}"
    return f"{p}/here/tcp_server" if os.path.exists(f"{p}/here/tcp_server") else f"{p}/tcp_server"
def threads(pid):
    r = {}
    try:
        for t in os.listdir(f"/proc/{pid}/task"):
            s = open(f"/proc/{pid}/task/{t}/stat").read().rsplit(")", 1)[1].split()
            r[t] = (int(s[11]) + int(s[12]), int(s[36]))
            try: r[t] = (int(open(f"/proc/{pid}/task/{t}/schedstat").read().split()[0]), r[t][1])
            except OSError: pass
    except OSError: pass
    return r
def kids(pid):
    out = subprocess.run(["pgrep", "-P", str(pid)], capture_output=True, text=True).stdout.split()
    return int(out[0]) if out else pid
port = [21000]
def one(v, mode, way, pin=None):
    port[0] += 1; p = port[0]
    pre = lambda i: ["taskset", "-c", pin.split(",")[i]] if pin else []
    s = subprocess.Popen(pre(0) + [prog(v), f"--{mode}", f"--mode={'sink' if way == 'send' else 'source'}", f"--port={p}"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(100):
        with socket.socket() as c:
            if not c.connect_ex(("127.0.0.1", p)): break
        time.sleep(0.03)
    ev = "context-switches,cpu-migrations,syscalls:sys_enter_io_uring_enter,cycles,instructions"
    pf = subprocess.Popen(["sudo", "perf", "stat", "-x", ";", "-e", ev, "-p", str(s.pid), "-o", f"/tmp/ps.{p}"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) if os.environ.get("STAT") else None
    if pf: time.sleep(0.3)
    d = subprocess.Popen(pre(1) + [f"{T}/driver/tcp_driver", f"--mode={way}", f"--mb={os.environ.get('MB', 4096)}", "--size=65536", "--conns=1", f"--port={p}"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    rel, on, last = C.Counter(), C.Counter(), None
    while d.poll() is None:
        now = threads(s.pid), threads(d.pid)
        if last:
            a, b = ({t: x[0] - l.get(t, (0, 0))[0] for t, x in n.items()} for n, l in zip(now, last))
            if a and b and max(a.values()) > 0 and max(b.values()) > 0:
                x, y = max(a, key=a.get), max(b, key=b.get); cx, cy = now[0][x][1], now[1][y][1]
                rel["same" if cx == cy else "sibling" if cx // 2 == cy // 2 else "apart"] += 1; on[x] += 1
        last = now; time.sleep(0.004)
    o = d.stdout.read(); extra = ""
    if pf:
        subprocess.run(["sudo", "pkill", "-INT", "-P", str(pf.pid)] if False else ["sudo", "kill", "-INT", str(kids(pf.pid))]); pf.wait()
        extra = " ".join(f"{l.split(';')[2].split(':')[-1]}={l.split(';')[0]}" for l in open(f"/tmp/ps.{p}") if l.count(";") > 2)
    s.kill(); s.wait()
    m = re.search(r"([\d.]+)\s*GB/s|mbps[ =:]+([\d.]+)|([\d.]+)\s*(?:Gbit|Gbps|MB/s|GiB)", o)
    n = max(sum(rel.values()), 1)
    print(f"PLACE {way} {mode} {v} {'pin ' + pin if pin else 'free'} | {o.strip()[-120:]} | " + " ".join(f"{k} {100 * rel[k] / n:.0f}%" for k in ("same", "sibling", "apart")) + f" | server threads {len(on)} | {extra}", flush=True)
for r in range(rounds):
    cases = [(v, m, w, None) for v in V for m in ("st", "mt") for w in ("send", "recv")] + [(v, "st", w, p) for v in V for w in ("send", "recv") for p in PIN]
    for c in random.sample(cases, len(cases)): one(*c)
