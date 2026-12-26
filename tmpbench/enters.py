#!/usr/bin/env python3
"""enters.py TREE ROUNDS VERSIONS: 1000 connections, one core: what one answer costs, and how often the kernel is asked."""
import os, random, re, socket, subprocess, sys, time
T, rounds, V = os.path.abspath(sys.argv[1]), int(sys.argv[2]), sys.argv[3].split(",")
def prog(v):
    p = f"{T}/pion/{v}"
    return f"{p}/here/tcp_server" if os.path.exists(f"{p}/here/tcp_server") else f"{p}/tcp_server"
port = 23000
for r in range(rounds):
    for v in random.sample(V, len(V)):
        port += 1
        s = subprocess.Popen([prog(v), "--st", "--mode=echo", f"--port={port}"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(100):
            with socket.socket() as c:
                if not c.connect_ex(("127.0.0.1", port)): break
            time.sleep(0.03)
        ev = "syscalls:sys_enter_io_uring_enter,instructions:u,instructions:k,cycles,context-switches"
        pf = subprocess.Popen(["sudo", "perf", "stat", "-x", ";", "-e", ev, "-p", str(s.pid), "-o", f"/tmp/en.{port}"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(0.4)
        n = 1000 * 400
        o = subprocess.run([f"{T}/driver/tcp_driver", "--mode=echo", "--conns=1000", "--msgs=400", "--size=64", f"--port={port}"], capture_output=True, text=True).stdout.strip()
        kid = subprocess.run(["pgrep", "-P", str(pf.pid)], capture_output=True, text=True).stdout.split()
        subprocess.run(["sudo", "kill", "-INT", kid[0] if kid else str(pf.pid)]); pf.wait()
        x = {l.split(";")[2]: l.split(";")[0] for l in open(f"/tmp/en.{port}") if l.count(";") > 2}
        s.kill(); s.wait()
        f = lambda k: (float(x[k]) / n) if re.fullmatch(r"[\d.]+", x.get(k, "")) else float("nan")
        print(f"ENTERS {v} | {o[-90:]} | each: asks {f('syscalls:sys_enter_io_uring_enter'):.4f} user {f('instructions:u'):.0f} kernel {f('instructions:k'):.0f} instructions {f('cycles'):.0f} cycles, {f('context-switches'):.4f} switches", flush=True)
