#!/usr/bin/env python3
"""Real-UDP QUIC interoperability matrix between the Pion and Rust shell stacks.

For every (server, client) pair of implementations and every key exchange group, starts
`<server> serve 0` (it binds 127.0.0.1:0 and prints `PORT <n>` on stderr), runs
`<client> connect <n> <group> <upload> <datagrams> <rebind_at> <echo>` against it, and checks:
both exit 0, the server saw exactly one migration (the client's NAT rebind), and the client's
stdout is byte-identical across every pair for that group.

usage: interop.py --impl pion=PATH --impl rust=PATH
"""

import argparse
import hashlib
import subprocess
import sys

GROUPS = ["x25519", "x25519mlkem768"]
SCRIPT = ["4194304", "2000", "1000", "1048576"]  # upload, datagrams, rebind_at, echo bytes


def one(server, client, group):
    s = subprocess.Popen([server, "serve", "0"], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        line = s.stderr.readline().decode().strip()
        if not line.startswith("PORT "):
            raise SystemExit(f"server did not report its port: {line!r}")
        port = line.split()[1]
        c = subprocess.run([client, "connect", port, group] + SCRIPT, capture_output=True, timeout=120)
        s_out, s_err = s.communicate(timeout=120)
    except BaseException:
        s.kill()
        s.wait()
        raise
    return c.returncode, c.stdout, c.stderr.decode(errors="replace"), s.returncode, s_out.decode(), s_err.decode()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--impl", action="append", required=True, help="NAME=PATH")
    a = ap.parse_args()
    impls = [tuple(x.split("=", 1)) for x in a.impl]
    failed = False
    for group in GROUPS:
        ref = None
        for sname, spath in impls:
            for cname, cpath in impls:
                crc, cout, cerr, src, sout, serr = one(spath, cpath, group)
                ok = crc == 0 and src == 0 and sout.strip() == "server migrations=1"
                if ref is None:
                    ref = cout
                same = cout == ref
                print(f"{group:15s} server={sname:5s} client={cname:5s} client_rc={crc} server_rc={src} "
                      f"[{sout.strip()}] stdout_sha256={hashlib.sha256(cout).hexdigest()[:16]} "
                      f"{'OK' if ok and same else 'FAIL'}")
                if not (ok and same):
                    failed = True
                    print(cerr, serr, file=sys.stderr)
        print(ref.decode(), end="")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
