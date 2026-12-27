#!/usr/bin/env python3
"""Is B faster than A? One command builds both, runs them by turns and says so.

    compare.py A B CELL[,CELL...]             on this machine
    compare.py A B CELL[,CELL...] --github    on GitHub's, several for each cell: only this counts
    compare.py --show DIR                     the table once more, from the results in DIR

A and B are commits or directories (another packages/aio), or `zio` or `zio-main`, as build.sh has them. Behind an @ may stand
the Pion toolchain for that one, a directory or a commit of Pion. The cells are `all`, or some of these:

    spawn  sleep  "1 pair"  "100 pairs"  fan_in  fan_out  fan_in-cpu  fan_out-cpu    tasks
    lat  many  pipe  send1  send8  recv1  recv8  c128  c512                          TCP, and HTTP (c128, c512), which needs wrk

Where its functions happen to lie makes the same code up to a third slower, and every change moves them. So each side is
linked --layouts times, with its functions shuffled each time. All these programs run by turns, and a side is as fast as the
middle one of its layouts. What the same run gives for no change at all stands beside it: every other layout of a side against
the rest of them. And so does the program that nobody shuffled.
"""
import argparse, collections, functools, glob, hashlib, json, math, os, random, re, secrets, shlex, signal, statistics as st, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
ZIO = ("zio", "zio-main")
TASKS = {"spawn": "sleep", "sleep": "sleep", "1 pair": "queue_ping_pong", "100 pairs": "queue_ping_pong",
         "fan_in": "worker_pool", "fan_out": "worker_pool", "fan_in-cpu": "worker_pool", "fan_out-cpu": "worker_pool"}
NET = ("lat", "many", "pipe", "send1", "send8", "recv1", "recv8", "c128", "c512")
CELLS = (*TASKS, *NET)
OTHERS = ("go", "tokio", "asio")
# What goes to the same machine. A run of the network ones takes seconds: there a round has one layout of each side, the next one another.
TOGETHER = (("spawn", "sleep"), ("1 pair", "100 pairs"), ("fan_in", "fan_out"), ("fan_in-cpu",), ("fan_out-cpu",),
            ("lat",), ("many", "pipe"), ("send1", "send8"), ("recv1", "recv8"), ("c128", "c512"))
ACTIONS = {"checkout": "11d5960a326750d5838078e36cf38b85af677262", "upload-artifact": "cf430e030ddbb5b0abf93d22962f4752f3646cd9",
           "download-artifact": "9000827ccba6bdab643e8b6fd33ac0654aef8333"}

def out(*argv, **kw):
    return subprocess.run(argv, check=True, stdout=subprocess.PIPE, **{"text": True, **kw}).stdout
@functools.cache
def top():
    return out("git", "rev-parse", "--show-toplevel", cwd=HERE).strip()
def git(*argv, **kw):
    return out("git", *argv, **{"cwd": top(), **kw}).strip()

# --- what is built and run
@functools.cache
def commit(name):
    """Fetched if it is not here, as a branch that only the server has."""
    if subprocess.run(["git", "cat-file", "-e", name + "^{commit}"], cwd=top(), stderr=subprocess.DEVNULL).returncode:
        if subprocess.run(["git", "fetch", "-q", "origin", name], cwd=top()).returncode:
            sys.exit(f"no {name}, neither here nor at origin, which finds a commit by its whole name alone")
        name = "FETCH_HEAD"
    return git("rev-parse", name + "^{commit}")

def tree_of(side):
    """That packages/aio, or whatever else the directory is, as Git keeps it."""
    if not os.path.isdir(side):
        return git("rev-parse", commit(side) + ":packages/aio")
    with tempfile.TemporaryDirectory() as t:
        env = dict(os.environ, GIT_INDEX_FILE=f"{t}/index", GIT_DIR=git("rev-parse", "--absolute-git-dir"), GIT_WORK_TREE=os.path.abspath(side))
        git("add", "-A", ".", cwd=side, env=env)
        return git("write-tree", cwd=side, env=env)

def versions(args):
    """Those of ours among the others, by the names that their rows have."""
    return [o for o in args.others if o not in OTHERS]

def all_of_it(a, b, args, workflow=None):
    """a/, b/, other versions and zio/, which is this directory: what is built is the same here and on GitHub."""
    with tempfile.TemporaryDirectory() as t:
        env = dict(os.environ, GIT_INDEX_FILE=f"{t}/index")
        for name, side in (("a", a), ("b", b), *((v, v) for v in versions(args)), ("zio", HERE)):
            if side not in ZIO:
                git("read-tree", f"--prefix={name}/", tree_of(side.split("@")[0]), env=env)
        if workflow:
            blob = git("hash-object", "-w", "--stdin", input=workflow)
            git("update-index", "--add", "--cacheinfo", f"100644,{blob},.github/workflows/compare.yml", env=env)
        return git("write-tree", env=env)

def plan(a, b, cells, args):
    """The commands: {name: one that builds}, {cells: one that runs them}."""
    programs = list(dict.fromkeys(TASKS.get(c, "tcp_server") for c in cells))
    builds = {"rest": f'ONLY="{" ".join(programs)}" bash zio/build.sh tree {"base" if set(args.others) & set(OTHERS) else "runner"}'}
    for i, (name, side) in enumerate((("a", a), ("b", b), *((v, v) for v in versions(args)))):
        part = side if side in ZIO else f"{name}={name}" + "".join("@" + x for x in side.split("@")[1:])
        layouts = " ".join(str(i * args.layouts + n if n else 0) for n in range(args.layouts + 1))   # 0 is the one that nobody shuffles
        for p in programs:   # each by itself, since zio takes half a minute for one
            builds[f"{name}-{p}"] = f'ONLY={p} LAYOUTS="{layouts}" bash zio/build.sh tree {part}'
    rows = rf"^({'|'.join(['a', 'b', *ZIO, *versions(args)])})\.\d+-(?!epoll)" + "".join(rf"|^{o}(-|$)" for o in args.others if o in OTHERS)
    runs = {}
    for group in TOGETHER:
        now = [c for c in group if c in cells]
        if now:
            name = "-".join(now).replace(" ", "")
            runs[name] = shlex.join(["python3", "zio/suite.py", "tree", name + ".log", "--cells", ",".join(now), "--rows", rows, "--rounds", "9999",
                                     "--minutes", f"{args.minutes:g}", *(["--every", str(args.layouts)] if now[0] in NET else [])])
    return builds, runs

def differ(tree):
    """Did the linker shuffle? Else all layouts of a side share the luck of one, and nothing in the table would say so. And the
    checksum of each program, without the names in it (zig numbers some of them anew each time) and what else tells only which
    build it is."""
    where = collections.defaultdict(list)   # for each program of a side, in each layout: {function: address}
    for p in sorted(glob.glob(f"{tree}/pion/*.*/*") + glob.glob(f"{tree}/zio/*.*/*")):
        if os.path.isfile(p):
            with tempfile.NamedTemporaryFile() as f:
                out("objcopy", "--strip-all", "-R", ".note.gnu.build-id", "-R", ".pion.prov", p, f.name)
                print(hashlib.sha256(open(f.name, "rb").read()).hexdigest(), os.path.relpath(p, tree))
            side, layout = os.path.basename(os.path.dirname(p)).rsplit(".", 1)
            if layout != "0":
                lines = [l.split() for l in out("nm", p).splitlines()]
                many = collections.Counter(l[-1] for l in lines)
                where[f"{side} {os.path.basename(p)}"].append({l[2]: int(l[0], 16) for l in lines if len(l) == 3 and l[1] in "tT" and many[l[2]] == 1})
    if not where:
        sys.exit("no programs")
    for program, layouts in where.items():
        if len(layouts) == 1:
            continue
        def moves(x, y):
            return max(l[x] - l[y] for l in layouts) - min(l[x] - l[y] for l in layouts)
        names, rnd = sorted(set.intersection(*map(set, layouts)), key=lambda n: (layouts[0][n], n)), random.Random(1)
        far, near = st.median(moves(*rnd.sample(names, 2)) for _ in range(1000)), sum(not moves(x, y) for x, y in zip(names, names[1:]))
        print(f"{program}, {len(layouts)} layouts: the distance between two functions changes by {far:.0f} bytes (the middle one of 1000"
              f" pairs), and {near} of {len(names) - 1} stay right behind the one before them")
        if far < 4096 or near > len(names) / 4:   # the second one tells when only a part of them was shuffled
            sys.exit("the linker did not shuffle them")

def workflow(builds, runs, machines, at_once):
    def use(what, **kw):
        return {"uses": f"actions/{what}@{ACTIONS[what]}", "with": {k.replace("_", "-"): v for k, v in kw.items()}}
    def job(name, *steps, **kw):
        return {"name": name, "runs-on": "ubuntu-latest", "timeout-minutes": 3, **kw, "steps": [use("checkout", persist_credentials=False), *steps]}
    jobs = {}
    for n, line in builds.items():
        check = [] if n == "rest" else [{"run": "python3 zio/compare.py --differ tree | tee programs.txt"},
                                        use("upload-artifact", name=f"log-build-{n}", path="programs.txt", retention_days=7)]
        # Ours take along the C library that a Pion toolchain needs (build.sh). The others need that of the machine that built them: the oldest.
        jobs[f"build-{n}"] = job(f"build {n}", {"run": f"{line}\ntar cf part.tar -C tree ."}, *check,
                                 use("upload-artifact", name=f"part-{n}", path="part.tar", retention_days=3),
                                 **{"runs-on": "ubuntu-latest" if "=" in line.split()[-1] else "ubuntu-22.04"})
    wrk = "command -v wrk || { sudo apt-get update -qq; sudo apt-get install -y -qq wrk; } > /dev/null\n"   # which now and then takes two minutes
    each = [dict(cells=c, run=(wrk if c[0] == "c" else "") + line, n=i + 1, os=("ubuntu-22.04", "ubuntu-latest")[i % 2])
            for c, line in runs.items() for i in range(machines)]
    if len(each) > 256:
        sys.exit(f"GitHub runs 256 jobs at most, not {len(each)}: take fewer cells or --machines, and give another command the same --dir")
    jobs["run"] = job("${{ matrix.cells }} ${{ matrix.n }}", use("download-artifact", path="parts", pattern="part-*"),
        {"run": "mkdir tree; for p in parts/*/part.tar; do tar xf $p -C tree; done\n"
                "sudo prlimit --pid $$ --nofile=65536:65536\n${{ matrix.run }}"},
        {"if": "always()", **use("upload-artifact", name="log-${{ matrix.cells }}-${{ matrix.n }}", path="*.log", retention_days=7)},
        needs=list(jobs), strategy={"fail-fast": False, "max-parallel": at_once, "matrix": {"include": each}}, **{"runs-on": "${{ matrix.os }}"})
    return json.dumps({"name": "compare", "on": {"push": {"branches": ["tmp/zio-suite-*"]}}, "permissions": {"contents": "read"},
                       "defaults": {"run": {"shell": "bash"}}, "jobs": jobs}, indent=1)

def on_github(tree, where):
    branch, who = "tmp/zio-suite-" + secrets.token_hex(4), {"NAME": "compare.py", "EMAIL": "compare@example.com"}
    env = dict(os.environ, **{f"GIT_{x}_{y}": v for x in ("AUTHOR", "COMMITTER") for y, v in who.items()})
    def gh(*argv):
        for again in (20, 40, 80, 0):   # one call that got no answer must not end a run of half an hour
            try:
                return out("gh", "run", *argv, cwd=top())
            except subprocess.CalledProcessError:
                if not again:
                    raise
                time.sleep(again)
    besides = "true"
    try:
        git("push", "-q", "origin", git("commit-tree", tree, "-m", "compare", env=env) + ":refs/heads/" + branch)
        for left in range(30, -1, -1):
            if found := json.loads(gh("list", "--branch", branch, "--json", "databaseId,url")):
                break
            if not left:
                sys.exit("GitHub has started nothing for 5 minutes")
            time.sleep(10)
        number = str(found[0]["databaseId"])
        print(found[0]["url"], flush=True)
        while json.loads(gh("view", number, "--json", "status"))["status"] != "completed":
            time.sleep(30)
        bad = [j["name"] for j in json.loads(gh("view", number, "--json", "jobs"))["jobs"] if j["conclusion"] != "success"]
        if bad:
            print("did not end well:", ", ".join(bad))
        gh("download", number, "-p", "log-*", "-D", f"{where}/{number}")
    except KeyboardInterrupt:
        besides = f"gh run list --branch {branch} --json databaseId -q '.[].databaseId' | xargs -n 1 gh run cancel"
        raise
    finally:
        with subprocess.Popen(besides, shell=True, cwd=top()):   # at the same time: a job that is stopped may have 5 seconds for both
            git("push", "-q", "origin", ":refs/heads/" + branch)

# --- what came out
def faster(pairs, rate):
    """How much faster x is than y, in per cent, and between what that lies nineteen times in twenty. `pairs` has for each machine
    what the layouts of x and of y gave there. The ends come from working it out 500 times, each time with as many machines
    and layouts drawn at random from those that there are, some of them twice and some not at all."""
    pairs = [p for p in pairs if p[0] and p[1]]
    if not pairs:
        return None
    def said(pairs, *times):
        logs = []
        for p in pairs:
            x, y = ([v for l, v in side.items() for _ in range(t[l])] for side, t in zip(p, times))
            if x and y:
                logs.append(math.log(st.median(x) / st.median(y)) * (1 if rate else -1))
        return 100 * math.expm1(st.mean(logs)) if logs else None
    rnd = random.Random(1)
    names, many = [sorted({l for p in pairs for l in p[i]}) for i in (0, 1)], []
    while len(many) < 500:
        some = said(rnd.choices(pairs, k=len(pairs)), *(collections.Counter(rnd.choices(ls, k=len(ls))) for ls in names))
        many += [some] * (some is not None)   # says nothing where no machine drawn had drawn layouts of both sides
    many.sort()
    once = collections.defaultdict(lambda: 1)
    return said(pairs, once, once), many[12], many[487]

def show(where):
    about = json.load(open(f"{where}/about.json"))
    results = collections.defaultdict(lambda: collections.defaultdict(lambda: collections.defaultdict(lambda: collections.defaultdict(list))))
    cpu, linux, bad = {}, {}, collections.Counter()   # results[cell, "" or "-start", cores][machine][side][layout]
    for path in sorted(glob.glob(f"{where}/*.log") + glob.glob(f"{where}/*/*/*.log")):
        name = {}
        for d in map(json.loads, open(path)):
            if "machine" in d:
                words = re.sub(r"\((R|TM)\)|@.*|\b(AMD|Intel|Platinum|\d+-Core|Processor|CPU)\b", " ", d["machine"]["cpu"][0], flags=re.I)
                cpu[path], linux[path] = " ".join(words.replace("XEON", "Xeon").split()), re.match(r"\d+\.\d+", d["machine"]["kernel"])[0]
            elif "cases" in d:
                for b, c in d["cases"].items():
                    name.update({json.dumps(p, sort_keys=True): k.split(" (")[0] for k, p in c.items()} if isinstance(c, dict) else
                                {json.dumps(p) if b == "tcp" else f"-c{p}": k for k, p in c})
            else:
                c = name[json.dumps(d["params"], sort_keys=True) if "params" in d else json.dumps(d["case"]) if d["bench"] == "tcp" else
                         next(x for x in d["case"] if x.startswith("-c"))]
                m = re.match(r"(zio-main|\w+)(?:\.(\d+))?(-start)?(?:-|$)", d["engine"])
                layout, cores = int(m[2] or 0), "one" if re.search(r"-st\b", d["engine"]) else "all"
                sides = [s for s in "AB" if m[1] == about[s] and (not layout or (layout > about["layouts"]) == (s == "B"))]   # zio, for both maybe
                value = d["ms"] if "params" in d else d["value"]
                for side in sides or [{"a": "A", "b": "B"}.get(m[1], m[1])]:
                    if value and not (d["code"] or d.get("wrong") or d.get("alive") is False or "Non-2xx" in d["text"]):
                        results[c, m[3] or "", cores][path][side][layout].append(value)
                    else:
                        bad[f"{c}, {cores}, {side}"] += 1
    if not results:
        sys.exit("no results")
    others = sorted({s for ms in results.values() for m in ms.values() for s in m} - {"A", "B"}, key=lambda o: (o in OTHERS, o))
    def middles(sides):
        return {s: {l: st.median(v) for l, v in ls.items()} for s, ls in sides.items()}
    def shuffled(layouts):   # but one that was linked only once is all there is
        return {l: v for l, v in layouts.items() if l} or layouts
    def number(v, rate):
        return f"{v / 1000:.1f}k" if rate and v > 1000 else f"{v:.2f}" if v < 100 else f"{v:.0f}"
    def words(f):
        return "–" if f is None else f"{f[0]:+.1f} % ({f[1]:+.1f} to {f[2]:+.1f})"
    systems = sorted(set(linux.values()), key=lambda v: [int(x) for x in v.split(".")])
    head = ["", "cores", f"processor (machines with Linux {' + '.join(systems)})", f"A: {about['A']}", "not shuffled", f"B: {about['B']}", "not shuffled", "B is faster by",
            "A against itself", "B against itself", *(x for o in others for x in (o, *["not shuffled"] * (o not in OTHERS), f"B is faster than {o} by"))]
    print("| " + " | ".join(head) + " |\n|" + "---|" * len(head))
    few = False
    for (c, start, cores), machines in sorted(results.items(), key=lambda x: (CELLS.index(x[0][0]), not x[0][1], x[0][2] == "all")):
        rate = c in NET
        for kind in sorted(set(map(cpu.get, machines))):
            on, systems_on = [], collections.Counter()
            for path in (p for p in machines if cpu[p] == kind):
                sides = middles(machines[path])
                if start:   # zio and the others have one way to start a task, which stands beside both of ours
                    sides.update({s: ls for s, ls in middles(results[c, "", cores][path]).items() if s in OTHERS or about.get(s) in ZIO})
                if "A" in sides and "B" in sides:
                    on.append(sides)
                    systems_on[linux[path]] += 1
            if not on:
                continue
            # With one layout of each side on a machine it takes more of them until the ends of the range hold what they say.
            few_here = len(on) < (3 if any(len(shuffled(m[s])) > 1 for m in on for s in "AB") else 6)
            def worth(s):   # its middle layout, the fastest and the slowest one
                has = [shuffled(m[s]) for m in on if s in m]
                if not has:
                    return "–"
                middle, several = st.median(st.median(m.values()) for m in has), [m for m in has if len(m) > 1]   # one alone is neither fast nor slow
                each = sorted((middle * st.median(m[l] / st.median(m.values()) for m in several if l in m) for l in {l for m in several for l in m}), reverse=rate)
                return number(middle, rate) + (f" ({number(each[0], rate)} to {number(each[-1], rate)})" if len(each) > 1 else "")
            def plain(s):
                has = [m[s][0] for m in on if 0 in m.get(s, {})]
                return number(st.median(has), rate) if has else "–"
            def against(s):
                return words(faster([(shuffled(m["B"]), shuffled(m.get(s, {}))) for m in on], rate))
            def itself(s):
                return words(faster([[{l: v for l, v in m[s].items() if l and l % 2 == odd} for odd in (1, 0)] for m in on], rate))
            row = [c + (", `io.start`" if start else ", `io.concurrent`" if TASKS.get(c) == "sleep" else ""), cores,
                   f"{kind} ({' + '.join(str(systems_on[v]) for v in systems)}{' †' * few_here})"]
            few |= few_here
            row += [worth("A"), plain("A"), worth("B"), plain("B"), against("A"), itself("A"), itself("B")]
            row += [x for o in others for x in (worth(o), *[plain(o)] * (o not in OTHERS), against(o))]
            print("| " + " | ".join(row) + " |")
    print(f"\nms, or messages, requests or GB a second: the middle one of {about['layouts']} layouts of each side (the fastest to the slowest)."
          "\nNot shuffled: the one program that everybody else gets, whose functions stand in the order in which they came. By itself it proves little."
          "\nThat of zio is built with a section for each function, too, as the shuffled ones: without, some of them lie elsewhere, and it is as fast."
          "\nBehind each difference: between what it lies nineteen times in twenty. Against itself: half of its layouts against the other half.")
    if few:
        print("\n† Only one or two machines, or less than six with one layout of each side. How much machines of one kind differ is hardly in the"
              "\nnumbers behind the difference then: a hint, no result.")
    if any(TASKS.get(c) == "sleep" for c, _, _ in results) and (others or about["A"] in ZIO or about["B"] in ZIO):
        print("\nThe others start their tasks in one way, which stands beside both of ours. zio's `group.spawn` and Go's `go` keep no result, and"
              "\nneither does `io.start`. `io.concurrent` gives a Future, as Tokio's `spawn` gives a handle.")
    if bad:
        print("\nno result, or a wrong one:", "; ".join(f"{k}: {n} times" for k, n in sorted(bad.items())))

def main():
    ap = argparse.ArgumentParser(formatter_class=argparse.RawDescriptionHelpFormatter, description=__doc__)
    ap.add_argument("what", nargs="*", metavar="A B CELLS")
    ap.add_argument("--github", action="store_true", help="push a branch tmp/zio-suite-.. to origin, wait for it, and delete it")
    ap.add_argument("--machines", type=int, default=8, help="of GitHub, for each of: " + " | ".join(map(", ".join, TOGETHER)))
    ap.add_argument("--at-once", type=int, default=12, metavar="N", help="so many of GitHub's machines at a time, since others need them too")
    ap.add_argument("--minutes", type=float, default=2, help="on each machine")
    ap.add_argument("--layouts", type=int, default=16)
    ap.add_argument("--others", default="", help="further ones on the same machines: go, tokio, and commits of ours")
    ap.add_argument("--dir", default="", help="for all that is made (default: compare/DATE-TIME beside this file)")
    ap.add_argument("--show", metavar="DIR")
    ap.add_argument("--differ", metavar="TREE", help=argparse.SUPPRESS)
    args = ap.parse_args()
    signal.signal(signal.SIGTERM, signal.default_int_handler)   # a job that is stopped tidies up as after Ctrl-C
    if args.show or args.differ:
        return show(args.show) if args.show else differ(args.differ)
    if len(args.what) != 3 or args.layouts < 2:
        ap.error("A, B and the cells" if len(args.what) != 3 else "with a single layout there is nothing to tell")
    a, b, cells = *args.what[:2], CELLS if args.what[2] == "all" else args.what[2].split(",")
    if set(cells) - set(CELLS):
        ap.error("no such cell: " + ", ".join(sorted(set(cells) - set(CELLS))))
    def called(side):
        name = side.split("@")[0]
        if side in ZIO or os.path.isdir(name):
            return side
        short = commit(name)[:8]
        return short + side[len(name):] if name.startswith(short) else f"{side} ({short})"
    args.others = [o if o in OTHERS else commit(o)[:8] for o in filter(None, args.others.split(","))]
    where = os.path.abspath(args.dir or HERE + time.strftime("/compare/%m%d-%H%M%S"))
    about = {"A": called(a), "B": called(b), "layouts": args.layouts}
    os.makedirs(where, exist_ok=True)
    if os.path.exists(f"{where}/about.json") and json.load(open(f"{where}/about.json")) != about:
        ap.error(f"{where} has the results of something else")
    json.dump(about, open(f"{where}/about.json", "w"))
    print("all of it goes to", where, flush=True)
    builds, runs = plan(a, b, cells, args)
    if args.github:
        on_github(all_of_it(a, b, args, workflow(builds, runs, args.machines, args.at_once)), where)
        return show(where)
    out("tar", "x", "-C", where, input=out("git", "archive", all_of_it(a, b, args), cwd=top(), text=False), text=False)
    for name, line in builds.items():
        print(line, flush=True)
        with open(f"{where}/build-{name}.txt", "w") as f:
            if subprocess.run(["bash", "-c", line], cwd=where, env={"WORK": f"{HERE}/work", **os.environ}, stdout=f, stderr=f).returncode:
                sys.exit(f"that did not work: see {f.name}")
    differ(f"{where}/tree")
    for line in runs.values():
        print(line, flush=True)
        subprocess.run(["bash", "-c", line], cwd=where, check=True)
    show(where)

main()
