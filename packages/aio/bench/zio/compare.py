#!/usr/bin/env python3
"""Is B faster than A? One command builds both, runs them by turns and says so.

    compare.py A B CELL[,CELL...]             on this machine
    compare.py A B CELL[,CELL...] --github    on GitHub's, several for each cell: only this counts
    compare.py --show DIR                     the table once more, from the results in DIR

A and B are commits or directories (another packages/aio), or `zio` or `zio-main`, as build.sh has them. Behind an @ may stand
the Pion toolchain for that one, a directory or a commit of Pion. The cells are `all`, or some of these:

    spawn  sleep  "1 pair"  "100 pairs"  fan_in  fan_out  fan_in-cpu  fan_out-cpu    tasks
    lat  many  pipe  send1  send8  recv1  recv8  c128  c512                          TCP, and HTTP (c128, c512), which needs wrk

Try the cells that changed here first. With --github, identical requests share a run for 24 hours, even from different
checkouts. Repeat the command after a partial run to fill just the gaps. Odd machines use ubuntu-22.04 and even ones
ubuntu-latest, so that the programs run with both old and new system libraries.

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

def tree_of(side, results):
    """That packages/aio, or whatever else the directory is, as Git keeps it."""
    if not os.path.isdir(side):
        return git("rev-parse", commit(side) + ":packages/aio")
    with tempfile.TemporaryDirectory() as t:
        env = dict(os.environ, GIT_INDEX_FILE=f"{t}/index", GIT_DIR=git("rev-parse", "--absolute-git-dir"), GIT_WORK_TREE=os.path.abspath(side))
        # Keep a --dir inside the checkout out of the next snapshot.
        src, dest = os.path.realpath(side), os.path.realpath(results)
        if src == dest:
            sys.exit("--dir must be separate from the sources")
        omit = [":(exclude,literal)" + os.path.relpath(dest, src)] if os.path.commonpath([src, dest]) == src else []
        git("add", "-A", "--", ".", *omit, cwd=side, env=env)
        return git("write-tree", cwd=side, env=env)

def versions(args):
    """Those of ours among the others, by the names that their rows have."""
    return [o for o in args.others if o not in OTHERS]

def all_of_it(a, b, args, results):
    """a/, b/, other versions and zio/, which is this directory: what is built is the same here and on GitHub."""
    with tempfile.TemporaryDirectory() as t:
        env = dict(os.environ, GIT_INDEX_FILE=f"{t}/index")
        for name, side in (("a", a), ("b", b), *((v, v) for v in versions(args)), ("zio", HERE)):
            if side not in ZIO:
                git("read-tree", f"--prefix={name}/", tree_of(side.split("@")[0], results), env=env)
        return git("write-tree", env=env)

def with_workflow(source, workflow):
    with tempfile.TemporaryDirectory() as t:
        env = dict(os.environ, GIT_INDEX_FILE=f"{t}/index")
        git("read-tree", source, env=env)
        blob = git("hash-object", "-w", "--stdin", input=workflow)
        git("update-index", "--add", "--cacheinfo", f"100644,{blob},.github/workflows/compare.yml", env=env)
        return git("write-tree", env=env)

def plan(a, b, cells, args, done=()):
    """The builds still needed and one command per independent (group, machine)."""
    rows = rf"^({'|'.join(['a', 'b', *ZIO, *versions(args)])})\.\d+-(?!epoll)" + "".join(rf"|^{o}(-|$)" for o in args.others if o in OTHERS)
    runs, programs = {}, []
    machines = range(1, (args.machines if args.github else 1) + 1)
    for group in TOGETHER:
        now = [c for c in group if c in cells]
        if not now:
            continue
        name = "-".join(now).replace(" ", "")
        line = shlex.join([*(["env", "PION_AIO_TASKS=" + args.auto] if args.auto else []), "python3", "zio/suite.py", "tree", name + ".log",
                           "--cells", ",".join(now), "--rows", rows, "--rounds", "9999", "--minutes", f"{args.minutes:g}", *(["--every", str(args.layouts)] if now[0] in NET else [])])
        left = [(name, n) for n in machines if (name, n) not in done]
        if left:
            runs.update(dict.fromkeys(left, line))
            program = TASKS.get(now[0], "tcp_server")
            if program not in programs:
                programs.append(program)
    if not runs:
        return {}, {}
    builds = {"rest": f'ONLY="{" ".join(programs)}" bash zio/build.sh tree {"base" if set(args.others) & set(OTHERS) else "runner"}'}
    # Share a compiler download and checkout within a side. Leave room in the three minutes for extra links.
    batch = 2 if args.github and args.layouts <= 16 else 1
    for i, (name, side) in enumerate((("a", a), ("b", b), *((v, v) for v in versions(args)))):
        part = side if side in ZIO else f"{name}={name}" + "".join("@" + x for x in side.split("@")[1:])
        layouts = " ".join(str(i * args.layouts + n if n else 0) for n in range(args.layouts + 1))   # 0 is the one that nobody shuffles
        for j in range(0, len(programs), batch):
            group = programs[j:j + batch]
            builds[f"{name}-{'-'.join(group)}"] = f'ONLY="{" ".join(group)}" LAYOUTS="{layouts}" {"AUTO=1 " if args.auto is not None else ""}bash zio/build.sh tree {part}'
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

def workflow(builds, runs, at_once):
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
    each = [dict(cells=c, run=(wrk if c[0] == "c" else "") + line, n=n, os="ubuntu-22.04" if n % 2 else "ubuntu-latest")
            for (c, n), line in runs.items()]
    if len(each) > 256:
        sys.exit(f"GitHub runs 256 jobs at most, not {len(each)}: take fewer cells or --machines, and give another command the same --dir")
    jobs["run"] = job("${{ matrix.cells }} ${{ matrix.n }}", use("download-artifact", path="parts", pattern="part-*"),
        {"run": "mkdir tree; for p in parts/*/part.tar; do tar xf $p -C tree; done\n"
                "sudo prlimit --pid $$ --nofile=65536:65536\n${{ matrix.run }}"},
        {"if": "always()", **use("upload-artifact", name="log-${{ matrix.cells }}-${{ matrix.n }}", path="*.log", retention_days=7)},
        needs=list(jobs), strategy={"fail-fast": False, "max-parallel": at_once, "matrix": {"include": each}}, **{"runs-on": "${{ matrix.os }}"})
    return json.dumps({"name": "compare", "on": {"push": {"branches": ["tmp/zio-suite-*"]}}, "permissions": {"contents": "read"},
                       "defaults": {"run": {"shell": "bash"}}, "jobs": jobs}, indent=1)

def gh(*argv):
    for again in (20, 40, 80, 0):   # one call that got no answer must not end a run of half an hour
        try:
            return out("gh", *argv, cwd=top())
        except subprocess.CalledProcessError:
            if not again:
                raise
            time.sleep(again)

def recent(branch, tree, head=None):
    """GitHub keeps the run even after the branch is gone. Check what it actually built."""
    since = time.strftime(">=%Y-%m-%dT%H:%M:%SZ", time.gmtime(time.time() - 86400))
    found = json.loads(gh("run", "list", "--branch", branch, "--event", "push", "--created", since, "--limit", "1",
                          "--json", "databaseId,url,headSha,status,workflowName", *(["--commit", head] if head else [])))
    if found:
        run = found[0]
        commit = "repos/{owner}/{repo}/git/commits/" + run["headSha"]
        if run["workflowName"] != "compare" or gh("api", commit, "--jq", ".tree.sha").strip() != tree:
            sys.exit(f"{run['url']} ran something else")
        return run

def logs(where):
    path = glob.escape(where)
    return glob.glob(f"{path}/*.log") + glob.glob(f"{path}/*/*/*.log")

def check_log(path):
    with open(path) as f:
        rows = map(json.loads, f)
        if "machine" not in next(rows, {}) or "cases" not in next(rows, {}) or not sum("engine" in row for row in rows):
            sys.exit(f"no measurements in {path}")

def collect(run, where, runs):
    """A failed job uploads whatever it wrote, too. Keep those logs out of --show."""
    number = str(run["databaseId"])
    print(run["url"], flush=True)
    while run["status"] != "completed":
        time.sleep(30)
        run = json.loads(gh("run", "view", number, "--json", "status"))
    jobs = json.loads(gh("run", "view", number, "--json", "jobs"))["jobs"]
    if not jobs:
        sys.exit(f"no job records for {number}, use --fresh with a new directory to start over")
    if bad := [j["name"] for j in jobs if j["conclusion"] != "success"]:
        print("did not end well:", ", ".join(bad), file=sys.stderr)
    good = {j["name"] for j in jobs if j["conclusion"] == "success"}
    kept = {(c, n) for c, n in runs if f"{c} {n}" in good}
    if not kept:
        if not bad:
            sys.exit(f"no matching jobs for {number}")
        return kept
    # Publish the whole download at once. An interrupted transfer must not add a machine.
    with tempfile.TemporaryDirectory(dir=where) as t:
        src = f"{t}/{number}"
        gh("run", "download", number, "-p", "log-*", "-D", src)
        expected = {f"{src}/log-{c}-{n}/{c}.log" for c, n in kept}
        for path in glob.glob(f"{glob.escape(src)}/*/*.log"):
            if path not in expected:
                os.rename(path, path + ".partial")
        for path in expected:
            check_log(path)
        os.rename(src, f"{where}/{number}")
    return kept

def on_github(tree, where, runs, fresh):
    """Return the successful (group, machine) pairs and whether this was an already finished run."""
    # The tree covers both versions, the toolchain pins in build.sh and every command in the workflow.
    branch = "tmp/zio-suite-" + (secrets.token_hex(12) if fresh else tree)
    if not fresh and (run := recent(branch, tree)):
        print("reusing", end=" ")
        finished = run["status"] == "completed"
        kept = collect(run, where, runs)
        if kept or not finished:
            return kept, finished
    who = {"NAME": "compare.py", "EMAIL": "compare@example.com"}
    env = dict(os.environ, **{f"GIT_{x}_{y}": v for x in ("AUTHOR", "COMMITTER") for y, v in who.items()})
    ref = "refs/heads/" + branch
    mine = git("commit-tree", tree, "-m", "compare", "-m", secrets.token_hex(8), env=env)
    head, besides = None, "true"
    try:
        try:
            git("push", "-q", "origin", mine + ":" + ref, stderr=subprocess.PIPE)
            head = mine
        except subprocess.CalledProcessError as e:
            # Two callers saw no run yet. Only the one that created the branch may cancel or delete it.
            other = git("ls-remote", "--heads", "origin", ref)
            if not other:
                sys.exit(e.stderr or str(e))
            head = other.split()[0]
            print("following", branch)
        for left in range(30, -1, -1):
            if run := recent(branch, tree, head):
                return collect(run, where, runs), False
            if not left:
                sys.exit("GitHub has started nothing for 5 minutes")
            time.sleep(10)
    except KeyboardInterrupt:
        if head is None:   # interrupted during the push
            head = git("ls-remote", "--heads", "origin", ref).partition("\t")[0]
        besides = f"gh run list --branch {branch} --commit {mine} --json databaseId -q '.[].databaseId' | xargs -n 1 gh run cancel"
        raise
    finally:
        if head == mine:
            with subprocess.Popen(besides, shell=True, cwd=top()):   # a job that is stopped may have 5 seconds for both
                git("push", "-q", f"--force-with-lease={ref}:{head}", "origin", ":" + ref)

def github(a, b, cells, args, source, where):
    done = set()
    for path in glob.glob(f"{glob.escape(where)}/*/log-*/*.log"):
        group, n = os.path.basename(os.path.dirname(path))[4:].rsplit("-", 1)
        check_log(path)
        done.add((group, int(n)))
    if done:
        print("reusing", len(done), "measurements here")
    while True:
        builds, runs = plan(a, b, cells, args, done)
        if not runs:
            return True
        tree = with_workflow(source, workflow(builds, runs, args.at_once))
        kept, previous = on_github(tree, where, runs, args.fresh)
        done.update(kept)
        # Walk previous partial runs, but never launch more than one workflow for one command.
        if not previous and (missing := runs.keys() - kept):
            print("missing:", ", ".join(f"{c} {n}" for c, n in sorted(missing)), file=sys.stderr)
            print(f"repeat with --dir {shlex.quote(where)} to fill the gaps", file=sys.stderr)
            return False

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
    for path in sorted(logs(where)):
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
    def all_sides(c, start, cores, path):
        sides = middles(results[c, start, cores][path])
        if start:   # zio and the others have one way to start a task, which stands beside both of ours
            sides.update({s: ls for s, ls in middles(results[c, "", cores][path]).items() if s in OTHERS or about.get(s) in ZIO})
        return sides
    few, short = False, []
    for (c, start, cores), machines in sorted(results.items(), key=lambda x: (CELLS.index(x[0][0]), not x[0][1], x[0][2] == "all")):
        rate = c in NET
        called = c + (", `io.start`" if start else ", `io.concurrent`" if TASKS.get(c) == "sleep" else "")
        def from_to(s):   # the machine where B does worst against that one, and the one where it does best
            pairs = ([st.median(shuffled(m[x]).values()) for x in ("B", s)] for m in everywhere if s in m)
            by = sorted(100 * ((b / x if rate else x / b) - 1) for b, x in pairs)
            return f"{by[0]:+.0f} to {by[-1]:+.0f} %" if by else "–"
        everywhere = [m for m in (all_sides(c, start, cores, path) for path in machines) if "A" in m and "B" in m]
        if everywhere:
            short.append([called, cores, str(len(everywhere)), *map(from_to, ["A", *others])])
        for kind in sorted(set(map(cpu.get, machines))):
            on, systems_on = [], collections.Counter()
            for path in (p for p in machines if cpu[p] == kind):
                sides = all_sides(c, start, cores, path)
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
            row = [called, cores,
                   f"{kind} ({' + '.join(str(systems_on[v]) for v in systems)}{' †' * few_here})"]
            few |= few_here
            row += [worth("A"), plain("A"), worth("B"), plain("B"), against("A"), itself("A"), itself("B")]
            row += [x for o in others for x in (worth(o), *[plain(o)] * (o not in OTHERS), against(o))]
            print("| " + " | ".join(row) + " |")
    print(f"\nms, or messages, requests or GB a second: the middle one of {about['layouts']} layouts of each side (the fastest to the slowest)."
          "\nNot shuffled: the one program that everybody else gets, whose functions stand in the order in which they came. By itself it proves little."
          "\nThat of zio is built with a section for each function, too, as the shuffled ones: without, some of them lie elsewhere, and it is as fast."
          "\nBehind each difference: between what it lies nineteen times in twenty. Against itself: half of its layouts against the other half.")
    print("\nHow much more B gets done in the same time, from the machine where it does worst to the one where it does best:\n")
    print("| | cores | machines | " + " | ".join([about["A"], *others]) + " |\n|" + "---|" * (4 + len(others)))
    print("\n".join("| " + " | ".join(row) + " |" for row in short))
    if "auto" in about:
        print("\nOur programs asked for no backend" + f", and ran with `PION_AIO_TASKS={about['auto']}`" * bool(about["auto"]) + ".")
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
    ap.add_argument("--github", action="store_true", help="use the same run for 24 hours, pushing tmp/zio-suite-.. to origin if needed")
    ap.add_argument("--fresh", action="store_true", help="use new machines for any results missing from this directory")
    ap.add_argument("--machines", type=int, default=8, help="of GitHub, for each of: " + " | ".join(map(", ".join, TOGETHER)))
    ap.add_argument("--at-once", type=int, default=12, metavar="N", help="so many of GitHub's machines at a time, since others need them too")
    ap.add_argument("--minutes", type=float, default=2, help="on each machine")
    ap.add_argument("--layouts", type=int, default=16)
    ap.add_argument("--auto", nargs="?", const="", choices=("", "fibers", "threads"), metavar="fibers|threads", help="our programs ask for no backend. With a word, that is PION_AIO_TASKS")
    ap.add_argument("--others", default="", help="further ones on the same machines: go, tokio, and commits of ours")
    ap.add_argument("--dir", default="", help="keep results here and count them towards --machines (default: a new directory under compare/)")
    ap.add_argument("--show", metavar="DIR")
    ap.add_argument("--differ", metavar="TREE", help=argparse.SUPPRESS)
    args = ap.parse_args()
    signal.signal(signal.SIGTERM, signal.default_int_handler)   # a job that is stopped tidies up as after Ctrl-C
    if args.show or args.differ:
        return show(args.show) if args.show else differ(args.differ)
    if len(args.what) != 3 or args.layouts < 2:
        ap.error("A, B and the cells" if len(args.what) != 3 else "with a single layout there is nothing to tell")
    if args.fresh and not args.github:
        ap.error("--fresh needs --github")
    if args.github and (args.machines < 1 or args.at_once < 1):
        ap.error("--machines and --at-once must be positive")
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
    where = os.path.abspath(args.dir or HERE + time.strftime("/compare/%m%d-%H%M%S-") + secrets.token_hex(3))
    about = {"A": called(a), "B": called(b), "layouts": args.layouts, **({"auto": args.auto} if args.auto is not None else {})}
    source = all_of_it(a, b, args, where)
    if args.github:
        about.update(source=source, minutes=args.minutes, others=args.others, fresh=args.fresh)
    os.makedirs(where, exist_ok=True)
    print("all of it goes to", where, flush=True)
    with open(f"{where}/about.json", "a+") as f:
        if args.github:
            import fcntl
            fcntl.flock(f, fcntl.LOCK_EX)   # two calls may add to the same --dir
        f.seek(0)
        old = f.read()
        if old:
            if json.loads(old) != about:
                ap.error(f"{where} has the results of something else")
        else:
            if args.github and logs(where):
                ap.error(f"{where} has logs without their settings")
            json.dump(about, f)
            f.flush()
        if args.github:
            complete = github(a, b, cells, args, source, where)
            show(where)
            return 0 if complete else 1
    builds, runs = plan(a, b, cells, args)
    out("tar", "x", "-C", where, input=out("git", "archive", source, cwd=top(), text=False), text=False)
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

if __name__ == "__main__":
    sys.exit(main())
