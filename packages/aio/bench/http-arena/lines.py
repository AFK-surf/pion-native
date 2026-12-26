"""lines.py SAMPLES BINARY BASE: samples of `perf script -F ip,sym,symoff,dso`, by function and by source line of BINARY.

Shares are of all samples, the kernel's too. A function that the compiler put into another one counts for itself."""
import collections, os, re, subprocess, sys

samples, binary, base = sys.argv[1], sys.argv[2], int(sys.argv[3], 16)
total, at = 0, collections.Counter()
for l in open(samples, errors="replace"):
    m = re.match(r"\s*([0-9a-f]+)\s.*\((.*)\)\s*$", l)
    if not m:
        continue
    total += 1
    if m[2].endswith("/server"):
        at[int(m[1], 16) - base] += 1
if not at:
    sys.exit("no samples of %s among %d" % (binary, total))
out = subprocess.run(["addr2line", "-a", "-f", "-i", "-e", binary], input="\n".join(hex(a) for a in at), capture_output=True, text=True).stdout.splitlines()
here, frames = None, {}
i = 0
while i < len(out):
    if re.match(r"0x[0-9a-f]+$", out[i]):
        here = int(out[i], 16)
        frames[here] = []
        i += 1
    else:
        frames[here].append((out[i], os.path.basename(out[i + 1].split(" (")[0])))
        i += 2
by_line, by_func = collections.Counter(), collections.Counter()
for a, n in at.items():
    f = frames.get(a) or [("??", "??:0")]
    by_line[f[0][0], f[0][1]] += n
    by_func[f[0][0]] += n
print("%d samples, %.2f%% in the program" % (total, 100 * sum(at.values()) / total))
for k, n in by_func.most_common(70):
    print("func %5.2f%% %s" % (100 * n / total, k))
for (k, w), n in by_line.most_common(90):
    if w[:2] != "??":
        print("at %5.2f%% %s %s" % (100 * n / total, w, k))
