"""Where the tasks of a stopped Pion program wait, including in a core file.

(gdb) source packages/aio/tools/aio_tasks.py
(lldb) command script import packages/aio/tools/aio_tasks.py
Then: aio-tasks

Read only. Neither debugger calls a function in the program or changes a register.
"""

import re
import struct
from collections import Counter, namedtuple


# The table at the start of pion_aio_tasks.h is part of the executable even
# when the program never calls io.tasks(). Only the library knows the offsets.
Layout = namedtuple("Layout", """
    tag slots used watched chunk limit bits gen closing task fibers
    size state kind p self over io fib mode sp bp on of run closure stack
    cur asleep first next seats hired runs owner nth number numbers saved idler
""")


class Missing(Exception):
    """A core need not contain every page of memory."""


def plain(name):
    # A leading underscore on Darwin, and sometimes which part of the
    # compiled package the function comes from.
    return re.sub(r"^pion_pkg_u[0-9a-f]{8}_(?=pion_|_)", "", name.lstrip("_"))


def parent_key(name):
    # A closure is named after a hash of its enclosing function.
    mask = (1 << 64) - 1
    h = 14695981039346656037
    for c in ("$" + name).encode():
        h = (h ^ c) * 1099511628211 & mask
    h = (h ^ (h >> 33)) * -49064778989728563 & mask
    return "%08x" % ((h ^ (h >> 33)) & 0xffffffff)


def ident(s):
    return re.sub(rb"_u|_d|_x([0-9a-f]{2})",
                  lambda m: {b"_u": b"_", b"_d": b"-"}.get(m[0]) or bytes([int(m[1], 16)]),
                  s.encode()).decode(errors="replace")


def sized(s):
    m = re.match(r"(\d{1,9})_", s)
    if not m or m.end() + int(m[1]) > len(s):
        return "", s
    end = m.end() + int(m[1])
    return s[m.end():end], s[end:]


def package(s):
    return ident(re.sub("_u_u[0-9a-f]{8}$", "", s))


def pair(s):
    if s.startswith("0P"):
        a, tail = sized(s[2:])
        if a and tail.startswith("_N"):
            b, tail = sized(tail[2:])
            if b:
                return a, b, tail
    return "", "", s


def type_name(s):
    a, b, tail = pair(s)
    if a:
        return package(a) + "::" + ident(b) + tail
    return ident(s[3:]) if s.startswith("0U_") else s


def method(s):
    a, b, tail = pair(s)
    if a:
        return ident(a) + "::" + ident(b) + tail
    a, sep, b = s.partition("__")
    return type_name(a) + "::" + b if sep else s


def implementation(s):
    if not s.startswith("0_"):
        parts = s.split("_", 2)
        return "%s for %s::%s" % tuple(parts) if len(parts) == 3 else s
    a, b, tail = pair(s[2:])
    if not a:
        names, marker, m = tail.partition("_M")
        a, sep, b = names.partition("__")
        if not marker or not sep:
            return tail
        tail = marker + m
    m, _ = sized(tail[2:]) if tail.startswith("_M") else ("", "")
    return ident(a) + " for " + ident(b) + "::" + ident(m or tail)


def types(s):
    marks = dict(A="[", S=", ", E="]", T="(", F="fn(", R=")->", P="", Q="Eq",
                 G="", H="", V="Map", O="Obj", D="Obj", M="Obj", W="Word")
    out = []
    while s:
        if s.startswith("0L"):
            name, tail = sized(s[2:])
            if name:
                out.append(type_name(name))
                s = tail
                continue
        if s.startswith("_ZC") and len(s) >= 19:
            s = s[19:]
        elif s.startswith("_Z") and len(s) > 2 and s[2] in marks:
            out.append(marks[s[2]])
            s = s[4 if s.startswith("_ZG_") else 3:]
        else:
            out.append(", " if s[0] == "_" else s[0])
            s = s[1:]
    return "[" + "".join(out) + "]"


def pretty(name, parents, depth=0):
    if name.startswith("pion_clo_"):
        shared = re.fullmatch(r"pion_clo_(h[0-9a-f]{8})[0-9a-f]{24}", name)
        if shared:
            return "a closure " + shared[1]
        m = re.fullmatch(r"pion_clo_([0-9a-f]{8})_(\d{1,9})", name)
        parent = m and parents.get(m[1])
        if not parent or depth >= 8:
            return "a closure"
        join = "." if parent.startswith("pion_clo_") else ", closure "
        return pretty(parent, parents, depth + 1) + join + str(int(m[2]) + 1)
    if not name.startswith("pion_pkg_"):
        return name
    s = name[9:].partition("__pion_ol_")[0]
    if s.startswith("0L"):
        pkg, tail = sized(s[2:])
        s = tail[1:]
    else:
        pkg, _, s = s.partition("_")
    body, _, args = s.partition("__mono_")
    if body.startswith("m_"):
        body = method(body[2:])
    elif body.startswith("impl_"):
        body = implementation(body[5:])
    elif body.startswith("builtin_eq_"):
        body = "Eq for " + type_name(body[11:]) + "::eq"
    elif body.startswith("fn_"):
        body = body[3:]
    elif body.startswith("const_"):
        body = body[6:]
    return package(pkg) + "::" + body + (types(args) if args else "")


def word(data, off=0):
    return struct.unpack_from("<Q", data, off)[0]


def integer(data, off=0):
    return struct.unpack_from("<I", data, off)[0]


class Program:
    def __init__(self, target):
        self.target = target
        self.read = target.read
        self.start, self.end = target.text
        self.startup = target.startup
        self.stubs = target.stubs if target.apple else (0, 0)
        self.parents = {}
        for name in target.names():
            name = plain(name)
            if name.startswith(("pion_pkg_", "pion_clo_")):
                key = parent_key(name)
                if self.parents.setdefault(key, name) != name:
                    self.parents[key] = None
        self.symbols = {}
        self.calls = {}
        self.frames = {}
        self.bare = False

    def in_text(self, pc, before=0):
        # lld can keep main and the initializers in .text.startup.
        return (self.start + before <= pc < self.end
                or self.startup[0] + before <= pc < self.startup[1])

    def in_code(self, pc):
        # On Darwin a direct call can go through a named stub outside __text.
        return self.in_text(pc) or self.stubs[0] <= pc < self.stubs[1]

    def symbol(self, pc):
        if not self.in_code(pc):
            return 0, ""
        if pc not in self.symbols:
            start, raw = self.target.symbol(pc)
            self.symbols[pc] = start, plain(raw)
        return self.symbols[pc]

    def show(self, pc, ret=False):
        start, name = self.symbol(pc - int(ret))
        if not name:
            self.bare = True
            return hex(pc)
        s = pretty(name, self.parents)
        return s + (" +0x%x" % (pc - start) if ret else "")

    def call(self, pc):
        if pc not in self.calls:
            self.calls[pc] = self.call_before(pc)
        return self.calls[pc]

    def call_before(self, pc):
        """Destination of the call before a return address. Zero for an indirect call."""
        if not self.in_text(pc, 8):
            return None
        try:
            b = self.read(pc - 8, 8)
        except Missing:
            return None
        if self.target.arm:
            insn = integer(b, 4)
            if insn & 0xfc000000 == 0x94000000:
                return pc - 4 + ((insn & 0x3ffffff) ^ 0x2000000) * 4 - 0x8000000
            if insn & 0xfffffc1f == 0xd63f0000:
                return 0
        else:
            if b[3] == 0xe8:
                to = pc + struct.unpack_from("<i", b, 4)[0]
                # The E8 can be part of an indirect call or of an earlier
                # instruction. With symbols, require a function boundary.
                if self.in_code(to) and self.symbol(to)[0] in (0, to):
                    return to
            # FF /2: ModR/M, optionally a SIB byte and a displacement.
            for i in range(7):
                if b[i] != 0xff or b[i + 1] & 0x38 != 0x10:
                    continue
                mod, rm = b[i + 1] >> 6, b[i + 1] & 7
                j = i + 2
                if rm == 4 and mod < 3 and j < 8:
                    rm = b[j] & 7
                    j += 1
                if j + (4 if rm == 5 else 0, 1, 4, 0)[mod] == 8:
                    return 0
        return None

    def pion_frame(self, pc):
        """Distance to the saved return address in a Pion function on x86-64."""
        if pc in self.frames:
            return self.frames[pc]
        result = self.frame_size(pc)
        self.frames[pc] = result
        return result

    def frame_size(self, pc):
        start, name = self.symbol(pc - 1)
        if not name and not self.target.windows:
            # Even after strip, QBE functions on Linux keep their frame pointers.
            code = self.read(max(self.start, pc - 65536), min(pc - self.start, 65536))
            at = code.rfind(b"\x55\x48\x89\xe5")
            if at < 0:
                return None
            start = pc - len(code) + at
        elif not name.startswith(("pion_pkg_", "pion_clo_")):
            return None
        return self.prologue(start, pc)

    def prologue(self, start, pc):
        b = self.read(start, min(pc - start, 64))
        frame = b.startswith(b"\x55\x48\x89\xe5")
        if not frame and not self.target.windows:
            return None
        n, i = (8, 4) if frame else (0, 0)
        while i < len(b):
            if 0x50 <= b[i] <= 0x57:
                n += 8
                i += 1
            elif b[i] == 0x41 and i + 1 < len(b) and 0x50 <= b[i + 1] <= 0x57:
                n += 8
                i += 2
            elif b[i:i + 3] == b"\x48\x83\xec" and i + 4 <= len(b):
                n += b[i + 3]
                i += 4
            elif b[i:i + 3] == b"\x48\x81\xec" and i + 7 <= len(b):
                n += integer(b, i + 3)
                i += 7
            else:
                break
        # When arguments also went on the stack, QBE takes them back just
        # after the call.
        after = self.read(pc, min(7, self.end - pc))
        if after.startswith(b"\x48\x83\xc4") and len(after) >= 4:
            n += after[3]
        elif after.startswith(b"\x48\x81\xc4") and len(after) == 7:
            n += integer(after, 3)
        return start, n

    def at_root(self, pc, name):
        if name in ("pion_aio_task_run", "fiber_once", "main"):
            return True
        if not name or name.startswith(("pion_pkg_", "pion_clo_")):
            return False
        # --entry-symbol can rename main. The wrapper still calls the
        # program's Pion main, and there is no Pion frame above it.
        to = self.call(pc)
        called = self.symbol(to)[1] if to else ""
        return called.startswith("pion_pkg_") and called.endswith("_fn_main")

    def chain(self, stack, sp, bp, start=0):
        """Saved frame pointers, as on arm64, Darwin and in Pion on Linux."""
        result = []
        while 0 <= bp - sp <= len(stack) - 16 and bp % 8 == 0:
            up, pc = struct.unpack_from("<QQ", stack, bp - sp)
            if self.target.arm:
                pc &= (1 << 48) - 1  # leave off the return address signature
            if self.in_text(pc):
                if not self.target.arm and not self.target.apple:
                    called = self.call(pc)
                    if called is None or (start and called and called != start):
                        break
                start, name = self.symbol(pc - 1)
                if not up or self.at_root(pc, name):
                    return result, True
                if not name or name.startswith(("pion_pkg_", "pion_clo_")):
                    result.append(pc)
                    if len(result) == 40:
                        break
            else:
                start = 0
            if up <= bp:
                break
            bp = up
        return result, False

    def windows_bare(self, stack, sp, closure):
        # Without symbols or frame pointers we can still check a pair of
        # return addresses. The outer call gives the start of the inner
        # function, whose prologue must account for the distance between
        # them. The task's entry point is known even for an indirect call.
        returns = []
        for i in range((8 - sp) % 16, len(stack) - 7, 16):
            pc = word(stack, i)
            if self.start <= pc < self.end and self.call(pc) is not None:
                returns.append((i, pc))
        paths = {}
        for k in range(len(returns) - 1, -1, -1):
            i, pc = returns[k]
            for j, caller in returns[k + 1:k + 17]:
                start = self.call(caller) or closure
                if not self.start <= start < pc or pc - start > 65536:
                    continue
                _, size = self.prologue(start, pc)
                if i + 8 + size == j:
                    paths[i] = [pc] + paths.get(j, [caller])[:40]
                    break
        return max(paths.values(), key=len, default=[]), False

    def x86(self, stack, sp, closure):
        # A saved rbp in C can be an ordinary register. Find the first Pion
        # call instead. Check the next return address against that function
        # before accepting it: remnants of older calls also occur on a stack.
        for i in range(0, len(stack) - 7, 8):
            pc = word(stack, i)
            if not self.start <= pc < self.end or self.call(pc) is None:
                continue
            if self.target.windows and not self.symbol(pc - 1)[1]:
                return self.windows_bare(stack, sp, closure)
            f = self.pion_frame(pc)
            if not f:
                continue
            start, size = f
            if not self.target.windows:
                frames, whole = self.chain(stack, sp, sp + i + size, start)
                if frames or whole:
                    return [pc] + frames, whole
                continue
            frames = [pc]
            while len(frames) < 40 and i + size + 16 <= len(stack):
                i += size + 8
                pc = word(stack, i)
                if self.call(pc) not in (0, start):
                    break
                if self.at_root(pc, self.symbol(pc - 1)[1]):
                    return frames, True
                f = self.pion_frame(pc)
                if not f:
                    break
                start, size = f
                frames.append(pc)
            if len(frames) > 1:
                return frames, False
        return [], False

    def trace(self, sp, bp, top, closure):
        # Use the actual top. The space above a guard varies from stack
        # to stack. Bound the read independently of that space.
        if not sp or sp % 8 or (top and top <= sp):
            return (), False
        # A thread's own stack has no known end. A partial core can also
        # have holes. Read only up to the first such page.
        data = bytearray()
        missing = False
        n = min(top - sp, 65536) if top else 65536
        while len(data) < n:
            p = sp + len(data)
            try:
                data.extend(self.read(p, min(4096 - p % 4096, n - len(data))))
            except Missing:
                # For the initial thread this may just be the end of its stack.
                missing = bool(top) or not data
                break
        if self.target.arm or self.target.apple:
            frames, whole = self.chain(data, sp, bp)
        else:
            frames, whole = self.x86(data, sp, closure)
        pcs = tuple(frames[:40])
        if pcs and (not whole or len(frames) > 40):
            pcs += (0,)
        return pcs, missing and not whole

    def lines(self, pcs):
        first = pcs[0]
        # An aio closure can itself call a wait, as in Io::all. Only an
        # aio function plays the part of the wait (see back_of in C).
        _, raw = self.symbol(first - 1)
        name = pretty(raw, self.parents)
        if raw.startswith("pion_pkg_") and name.startswith("aio::"):
            result = [name]
            pcs = pcs[1:]
        else:
            result = []
            callee = self.call(first)
            if callee:
                _, name = self.symbol(callee)
                if name.startswith(("pion_pkg_", "pion_clo_")):
                    result.append(pretty(name, self.parents))
                elif name:
                    result.append(wait_name(name))
        return result + [self.show(pc, True) if pc else "..." for pc in pcs]


def wait_name(name):
    names = {"chan_recv": "Channel::recv", "chan_recv_timeout": "Channel::recv_timeout",
             "chan_send": "Channel::send", "chan_try_send": "Channel::try_send",
             "chan_try_drain": "Channel::try_drain", "mutex_lock": "Mutex::lock",
             "aio_chan_recv": "aio::Io::take", "aio_chan_send": "aio::Io::put",
             "scope_end": "scope", "aio_task_wait": "aio::Io::wait",
             "aio_group_exit": "aio::Io::group", "aio_batch_wait": "aio::Batch::wait"}
    # As in put_what, drop the compiler's suffix on a copy of a function.
    name = re.sub(r"^_*wrap_", "", name.partition(".")[0])
    if name.startswith("pion_"):
        name = name[5:]
        if name in names:
            return names[name]
        if name.startswith("aio_"):
            return "aio::Io::" + name[4:]
    return name


class Listing:
    def __init__(self, target):
        if not target.layout:
            raise ValueError("No aio task table. Check the executable and the version of aio.")
        self.read = target.read
        form = struct.Struct("<8s3Q36I")
        # The linker can put g_watched before the table on Windows.
        at = self.read(target.layout, 64).find(b"AioList3")
        if at < 0:
            raise ValueError("Use the script from the same version of aio.")
        d = self.d = Layout(*form.unpack(self.read(target.layout + at, form.size)))
        if (not 0 < d.chunk <= d.limit <= 1 << 20
                or max(d[11:]) > 1 << 16 or not 8 <= d.size <= 1024
                or max(d.state + 8, d.kind + 1, d.p + 8) > d.size
                or not d.numbers or max(d.bits, d.gen) >= 64):
            raise ValueError("Unrecognized aio task table. Use the script from the same version of aio.")
        self.program = Program(target)
        self.groups = Counter()
        self.counts = Counter()
        self.threads = self.missing = 0

    def ptr(self, p):
        return word(self.read(p, 8))

    def slots(self):
        d = self.d
        used = integer(self.read(d.used, 4))
        if used > d.limit:
            raise ValueError("The task table is inconsistent.")
        for base in range(0, used, d.chunk):
            try:
                table = self.ptr(d.slots + base // d.chunk * 8)
                if not table:
                    raise Missing()
            except Missing:
                self.missing += 1
                continue
            # A hole in a core need not cost the rest of the table.
            step = 4096 // d.size
            for i in range(0, min(d.chunk, used - base), step):
                n = min(step, used - base - i, d.chunk - i)
                try:
                    data = self.read(table + i * d.size, n * d.size)
                except Missing:
                    self.missing += 1
                    continue
                for j in range(n):
                    off = j * d.size
                    if data[off + d.kind] != d.task:
                        continue
                    state = word(data, off + d.state)
                    gen = state >> d.gen
                    if gen and not state & d.closing:
                        yield gen << d.bits | (base + i + j), word(data, off + d.p)

    def add(self, task, state, pcs):
        self.groups[not task, state, pcs] += 1
        if task:
            self.counts["waiting" if state == "unknown" else state] += 1

    def fiber(self, task, f):
        d = self.d
        n = max(d.sp, d.bp, d.stack, d.of, d.on, d.run, d.closure, d.saved) + 8
        data = self.read(f, max(n, d.owner + 4, d.nth + 4))
        if task and word(data, d.of) != task:
            return
        top, sched = word(data, d.stack), word(data, d.on)
        fresh = task and (word(data, d.run) or not top)
        current = 0 if fresh else self.ptr(sched + d.cur)
        cur = current == f
        asleep = self.ptr(sched + d.asleep) if cur else 0
        closure = word(data, d.closure)
        if fresh or (cur and not asleep):
            self.add(task, "not begun" if fresh else "running", self.entry(closure) if task else 0)
            return
        if not cur:
            if task and integer(data, d.owner):
                nth = integer(data, d.nth)
                if nth == d.numbers:
                    # It keeps a thread for itself: `helm_parts` in pion_aio_held.h.
                    self.add(task, "running", self.entry(closure))
                    return
                # As in look_judge, the saved stack of a task that can move
                # must be from this thread. It may be running elsewhere.
                number = integer(self.read(sched + d.number, 4))
                if not number or nth % d.numbers != number:
                    self.add(task, "switching", 0)
                    return
            runs = self.ptr(sched + d.runs)
            # is_away in pion_aio_tasks.h: between changing cur and saving
            # the old stack, the thread still has the old task (or none).
            if runs and self.ptr(runs) == word(data, d.saved) and (task or current != sched + d.idler):
                self.add(task, "switching", 0)
                return
        sp = asleep or word(data, d.sp)
        bp = asleep or word(data, d.bp)
        windows = self.program.target.windows
        pc = self.entry(closure) if task and windows else 0
        try:
            pcs, missing = self.program.trace(sp, bp, top, pc)
        except Missing:
            pcs, missing = (), True
        if missing:
            self.missing += 1
        if pcs:
            self.add(task, "waiting", pcs)
        elif task:
            # A stack with no Pion frames need not be missing any memory.
            # As in entry_end, omit a non-task with no identifiable wait.
            self.add(task, "unknown", pc if windows else self.entry(closure))

    def entry(self, closure):
        if closure:
            try:
                return self.ptr(closure)
            except Missing:
                self.missing += 1
        return 0

    def collect(self):
        d = self.d
        for handle, t in self.slots():
            try:
                rec = self.read(t, max(d.self, d.over, d.io, d.fib) + 8)
                if word(rec, d.self) != handle or integer(rec, d.over):
                    continue
                f = word(rec, d.fib)
                if f:
                    self.fiber(t, f)
                elif integer(self.read(word(rec, d.io) + d.mode, 4)) != d.fibers:
                    self.threads += 1
            except Missing:
                self.missing += 1
        # Someone other than a task may also be waiting in io.group().
        try:
            seen = set()
            s = self.ptr(d.watched)
            while s and s not in seen and len(seen) < 1024:
                seen.add(s)
                try:
                    seats = self.ptr(s + d.seats)
                    if not seats or not integer(self.read(seats + d.hired, 4)):
                        self.fiber(0, s + d.first)
                except Missing:
                    self.missing += 1
                s = self.ptr(s + d.next)
            if s:
                self.missing += 1
        except Missing:
            self.missing += 1

    def report(self):
        self.collect()
        wait, run, fresh, switch = (self.counts[k] for k in ("waiting", "running", "not begun", "switching"))
        title = "%d %s, %d %s" % (wait, "task waits" if wait == 1 else "tasks wait",
                                   run, "runs" if run == 1 else "run")
        if fresh:
            title += ", %d %s not begun" % (fresh, "has" if fresh == 1 else "have")
        if switch:
            title += ", %d switching" % switch
        result = [title]
        if self.threads:
            result.append("\n%5d  %s: see the debugger's thread list" %
                          (self.threads, "a thread of its own" if self.threads == 1 else "a thread each"))
        rank = {"running": 0, "waiting": 1, "switching": 1, "unknown": 1, "not begun": 2}
        order = sorted(self.groups, key=lambda g: (g[0], rank[g[1]], -self.groups[g]))
        for g in order[:100]:
            outside, state, pcs = g
            if state == "waiting":
                lines = self.program.lines(pcs)
            else:
                text = "waiting, it cannot be told where" if state == "unknown" else state
                if pcs:
                    text += (": " if state == "not begun" else ", began in ") + self.program.show(pcs)
                lines = [text]
            prefix = "outside of any task: " if outside else ""
            result.append("\n%5d  %s%s" % (self.groups[g], prefix, "\n       ".join(lines)))
        for outside in (False, True):
            more = [g for g in order[100:] if g[0] == outside]
            if more:
                result.append("\n%5d  %sat %d more place%s" %
                              (sum(self.groups[g] for g in more), "outside of any task: " if outside else "",
                               len(more), "s" if len(more) != 1 else ""))
        if self.missing:
            result.append("\nSome memory was unavailable. The list may be incomplete.")
        if self.program.bare:
            result.append("\nAddresses are load addresses. Load matching symbols to see names.")
        return "\n".join(result)


class LLDB:
    def __init__(self, debugger):
        import lldb
        self.target = t = debugger.GetSelectedTarget()
        self.process = t.GetProcess()
        if self.process.GetState() not in (lldb.eStateStopped, lldb.eStateCrashed, lldb.eStateSuspended):
            raise ValueError("Stop the program first or open a core file.")
        self.arm = t.triple.startswith(("arm64", "aarch64"))
        self.windows = "windows" in t.triple
        self.apple = "apple" in t.triple
        # The code and symbols belong to the file with the table, which
        # can be a shared library loaded by a host written in C.
        for module in t.module_iter():
            if self.apple:
                section = module.FindSection("__DATA").FindSubSection("__aio_tasks")
            else:
                section = module.FindSection(".aiotask")
            if section:
                self.module = module
                break
        else:
            self.layout = 0
            return
        self.layout = section.GetLoadAddress(t)
        self.startup = (0, 0)
        if self.apple:
            text = self.module.FindSection("__TEXT")
            code = text.FindSubSection("__text")
            stubs = text.FindSubSection("__stubs")
            at = stubs.GetLoadAddress(t)
            self.stubs = at, at + stubs.GetByteSize()
        else:
            code = self.module.FindSection(".text")
            init = self.module.FindSection(".text.startup")
            if init:
                at = init.GetLoadAddress(t)
                self.startup = at, at + init.GetByteSize()
        self.text = code.GetLoadAddress(t), code.GetLoadAddress(t) + code.GetByteSize()

    def read(self, addr, n):
        import lldb
        error = lldb.SBError()
        if addr < 0 or addr + n > 1 << 64:
            raise Missing()
        if (self.text[0] <= addr and addr + n <= self.text[1]
                or self.startup[0] <= addr and addr + n <= self.startup[1]):
            # LLDB's modified-memory cores omit code. Let LLDB read those
            # bytes from the matching object file, never globals or stacks.
            data = self.target.ReadMemory(self.target.ResolveLoadAddress(addr), n, error)
        else:
            data = self.process.ReadMemory(addr, n, error)
        if error.Fail() or not data or len(data) != n:
            raise Missing()
        return data

    def symbol(self, pc):
        s = self.target.ResolveLoadAddress(pc).GetSymbol()
        if not s or not s.name or s.name.startswith("___lldb_unnamed_symbol"):
            return 0, ""
        return s.GetStartAddress().GetLoadAddress(self.target), s.name

    def names(self):
        return (s.name for s in self.module.symbols if s.name and "pion_" in s.name)


def aio_tasks(debugger, command, result, internal_dict):
    """Report the tasks of a stopped program."""
    try:
        result.PutCString(Listing(LLDB(debugger)).report())
    except ValueError as e:
        result.SetError(str(e))
    except Missing:
        result.SetError("Cannot read the task table. Check the executable and core file.")


def __lldb_init_module(debugger, internal_dict):
    debugger.HandleCommand("command script add -f %s.aio_tasks aio-tasks" % __name__)


class GDB:
    def __init__(self):
        self.inferior = gdb.selected_inferior()
        if not self.inferior.threads() or any(t.is_running() for t in self.inferior.threads()):
            raise ValueError("Stop the program first or open a core file.")
        arch = self.inferior.architecture().name()
        self.arm = "aarch64" in arch
        files = gdb.execute("info files", to_string=True)
        self.windows = "pei-x86-64" in files
        self.apple = "mach-o" in files
        # aio can be in a shared library. Take the code from the file that has the table.
        table = "__DATA.__aio_tasks" if self.apple else ".aiotask"
        parts = {}
        for a, b, name, file in re.findall(r"(0x\w+) - (0x\w+) is (\S+)(?: in (.+))?", files):
            parts.setdefault(file, {}).setdefault(name, (int(a, 16), int(b, 16)))
        sections = next((s for s in parts.values() if table in s), {})
        self.layout = sections.get(table, (0, 0))[0]
        self.text = sections.get("__TEXT.__text" if self.apple else ".text", (0, 0))
        self.stubs = sections.get("__TEXT.__stubs", (0, 0))
        self.startup = sections.get(".text.startup", (0, 0))

    def read(self, addr, n):
        try:
            return bytes(self.inferior.read_memory(addr, n))
        except (gdb.error, OverflowError):
            raise Missing() from None

    def symbol(self, pc):
        line = gdb.execute("info symbol 0x%x" % pc, to_string=True)
        m = re.match(r"(\S+)(?: \+ (\d+))? in section ", line)
        return (pc - int(m[2] or 0), m[1]) if m else (0, "")

    def names(self):
        return re.findall(r"\b(pion_\w+)", gdb.execute("info functions -q ^pion_", to_string=True))


try:
    import gdb
except ImportError:
    pass
else:
    class AioTasks(gdb.Command):
        """Report the tasks of a stopped program."""

        def __init__(self):
            super().__init__("aio-tasks", gdb.COMMAND_STACK)

        def invoke(self, arg, from_tty):
            try:
                gdb.write(Listing(GDB()).report() + "\n")
            except ValueError as e:
                raise gdb.GdbError(str(e)) from None
            except Missing:
                raise gdb.GdbError("Cannot read the task table. Check the executable and core file.")

    AioTasks()
