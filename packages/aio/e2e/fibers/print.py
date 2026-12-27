"""Ask what the tasks wait for 100 times a second while a thousand clients come and go."""
import os
import re
import resource
import select
import signal
import socket
import subprocess
import sys
import tempfile
import time


def ask(c):
    with c:
        c.sendall(b"GET / HTTP/1.0\r\n\r\n")
        with c.makefile('rb') as f:
            got = f.read()
        if got != b"HTTP/1.0 200 OK\r\nContent-Length: 1\r\n\r\nx":
            raise ValueError(got)


def clients(p):
    if not select.select([p.stdout], [], [], 10)[0]:
        raise RuntimeError("no port")
    port = int(p.stdout.readline())

    def connect():
        return socket.create_connection(('127.0.0.1', port), timeout=10)

    live = [connect() for _ in range(1000)]
    start = time.monotonic()
    for i in range(100):
        if p.poll() is not None:
            raise RuntimeError("server gone")
        p.send_signal(signal.SIGUSR1)
        for j in range(10 * i, 10 * i + 10):
            ask(live[j])
            live[j] = connect()
        time.sleep(max(0, start + (i + 1) / 100 - time.monotonic()))
    for c in live:
        ask(c)
    if p.wait(timeout=10):
        raise RuntimeError("server failed")


def check(text):
    # Signals may come together. Every answer must agree with itself, and at least one must show our clients.
    seen = False
    for listing in re.split(r'(?m)^(?=\d+ tasks? waits?, )', text):
        if not listing:
            continue
        head = re.match(r'(\d+) tasks? waits?, (\d+) runs?(?:, (\d+) (?:has|have) not begun)?\n', listing)
        count = sum(map(int, re.findall(r'(?m)^ *(\d+)  (?!outside)', listing)))
        if not head or sum(map(int, head.groups('0'))) != count or not listing.endswith('\n\n'):
            raise ValueError(listing[:1000])
        if 'aio::Io::recv\n       aio_e2e_fibers::answer ' in listing:
            seen = True
    if not seen:
        raise ValueError("no task reading a request: " + text[:1000])


soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
if soft < 2048:
    resource.setrlimit(resource.RLIMIT_NOFILE, (2048, hard))
with tempfile.TemporaryFile() as log:
    with subprocess.Popen(['stdbuf', '-oL', sys.argv[1]], env=dict(os.environ, PION_AIO_FIBERS_DO='serve'),
                          stdout=subprocess.PIPE, stderr=log) as server:
        try:
            clients(server)
        except BaseException:
            if server.poll() is None:
                server.terminate()
            log.seek(0)
            sys.stderr.buffer.write(log.read()[-2000:])
            raise
    log.seek(0)
    check(log.read().decode())
print("fibers: every client got its answer while the server printed tasks")
