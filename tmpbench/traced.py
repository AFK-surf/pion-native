# traced.py FILE...: what the threads did, from the lines of a traced run with one producer
import sys, collections as C, bisect
def one(path):
    th = C.defaultdict(list)
    for l in open(path):
        i, t, k, a, b = l.split(); th[int(i)].append((int(t), k, a, int(b)))
    al = sorted((t, k, a, b, i) for i, v in th.items() for t, k, a, b in v)
    prod = C.Counter(a for t, k, a, b, i in al if k in "FT").most_common(1)
    if not prod: return None
    prod = prod[0][0]
    # the producer: when it runs, waits, was woken, turned
    st = [(al[0][0], "before")]
    run_on = None
    for t, k, a, b, i in al:
        if k == "R":
            if a == prod: st.append((t, "runs")); run_on = i
            elif run_on == i and st[-1][1] == "runs": st.append((t, "over"))  # it ended, or stopped elsewhere
        elif a == prod and k == "F": st.append((t, "full"))
        elif a == prod and k == "L": st.append((t, "woken"))
        elif a == prod and k == "T": st.append((t, "turned"))
    first = next(t for t, k, a, b, i in al if k == "H"); end = al[-1][0]
    ts = [t for t, _ in st]
    idle = C.Counter(); spans = C.Counter(); long_ = C.Counter()
    for i, v in th.items():
        at = None
        ev = v + [(end, "W", "", 0)]
        begun = None
        for t, k, a, b in ev:
            if k == "I" and begun is None: begun = t
            elif k in "R" and begun is not None or (k == "W" and t == end and begun is not None):
                lo, hi = max(begun, first), min(t, end)
                begun = None
                if hi <= lo: continue
                spans["n"] += 1; spans["ns"] += hi - lo
                j = bisect.bisect_right(ts, lo) - 1; x = lo
                while x < hi:
                    nx = ts[j + 1] if j + 1 < len(ts) else end
                    e = min(hi, nx); idle[st[j][1]] += e - x; x = max(e, x); j += 1
                    if j >= len(st): idle[st[-1][1]] += hi - x; break
    time = C.Counter(); num = C.Counter()
    for (t, s), (u, _) in zip(st, st[1:] + [(end, "")]): time[s] += max(0, u - max(t, first)); num[s] += 1
    kinds = C.Counter(k for t, k, a, b, i in al if t >= first)
    ran = C.Counter()
    for i, v in th.items(): ran[i] = sum(k == "R" for _, k, _, _ in v)
    # how long each waits between being woken and running
    lat = []; at = {}
    for t, k, a, b, i in al:
        if k in "LH": at[a] = t
        elif k == "R" and a in at: lat.append((t - at.pop(a), a == prod))
    lat.sort()
    return dict(wall=(end - al[0][0]) / 1e6, start=(first - al[0][0]) / 1e6, main=(end - first) / 1e6, idle=spans["ns"] / 1e6, spans=spans["n"], by={k: round(v / 1e6, 2) for k, v in idle.most_common()},
                prod={k: (num[k], round(v / 1e6, 2)) for k, v in time.most_common()}, kinds={k: kinds[k] for k in "RTFELHKSI"}, ran=[ran[i] for i in sorted(ran)],
                wake_us=[round(lat[int(len(lat) * q)][0] / 1000, 1) for q in (.5, .9, .99)] if lat else None, prod_us=[round(x[int(len(x) * q)] / 1000, 1) for x in [[a for a, p in lat if p]] if x for q in (.5, .9, .99)])
for p in sys.argv[1:]:
    r = one(p)
    print("@T", p.split("/")[-1], r and " ".join(f"{k} {v if not isinstance(v, float) else round(v, 2)}" for k, v in r.items()))
