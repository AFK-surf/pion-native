#!/usr/bin/env python3
"""Whether the machine code of the library uses, behind a wait, an address that belongs to the thread it has left.

Behind some waits a task goes on at another thread (`pion_aio_move.h`). `errno`, a thread-local variable and the thread's own
block lie somewhere else there. But a compiler works such an address out once and keeps it for the rest of the function, in a
register or on the stack: glibc even tells it that `__errno_location` always answers the same. The source does not show that,
and a test does only if a task moves at just that wait. So this compiles the library as it is released with each compiler for
each system, follows every such address on every way through the functions, and tells where one is used behind such a wait.
One row is the library as the C tests have it, with their hooks.

  pion_aio_moved.py [gcc-linux ...]     with all of COMPILERS, or only with these. Ends with 1 if there is a use that is not in KNOWN

`GCC`, `ZIG` (0.17), `MINGW_CC` and `ARM64_CC` say where those compilers are if they are not in PATH, or name another one. It takes up to a minute
on four processors. Run it before a review of whatever switches tasks or waits, and before each release of the package. A new compiler may do it in another
way: since 16 GCC asks for such an address once in a function, and that can be before `comes_in`. So run its rows with the newest release, too.

Behind which calls a task may be at another thread: all that lead to `fiber_jump`, but for those in STAY, since another thread may take over the
tasks of one that is held up (`pion_aio_held.h`). In a source without that only those that do in a function that sets `roams` of a `fiber`, and
further down in what does the switch for it. And those that may run the program's own code, which may wait (THEIRS), but for those in STILL; and
those of whoever calls such a function.

What is told as a use: behind the wait, to read or write at such an address, to compare it or to work something out of it, to put it
anywhere, to give it to a function, in memory too, or to answer with it. And before the wait too, to put it into other memory than
the task's own stack, or to give it to a function that does so or that uses it behind a wait. It is followed through all registers
and the task's stack, also into the functions of the library that get it there. A way to such an address that this script does not
know ends it, and so does an instruction that is not in its lists. What it does not see: what a thread-local variable held that was
read before the wait, a `sched *` for example; an address that was put into memory whose own address lies in memory, or of which
single bytes are written over; and of a function of another library, or behind a pointer, what it does with one that it is given
before the wait, whom it calls back, and what it is given on the stack, since nothing tells how much of that is for it. Nor does it
see that a line sets `roams` through the address of what lies beside it or as if it were in another structure, or that a compiler has
made one step of such a line and a like one for another structure, if nothing else of the first one's function is left there. And it
goes every way that the code has, also one that cannot come. Each time it has to find all of BROKEN with each compiler, too.
"""
import collections, concurrent.futures, functools, os, re, shutil, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SYSTEMS = "x86_64-linux-gnu aarch64-linux-gnu x86_64-macos aarch64-macos x86_64-windows-gnu".split()
COMPILERS = {"gcc-linux": [os.environ.get("GCC", "gcc")], "gcc-linux-arm64": [os.environ.get("ARM64_CC", "aarch64-linux-gnu-gcc")],
             "gcc-windows": [os.environ.get("MINGW_CC", "x86_64-w64-mingw32-gcc")],
             **{"clang-" + s: [os.environ.get("ZIG", "zig"), "cc", "-target", s] for s in SYSTEMS}}
# On Linux a variable of the thread is reached in one way in a program, and in another in a library, for which `pionc` says -fPIC.
COMPILERS |= {n + "-lib": [*COMPILERS[n], "-fPIC"] for n in ("gcc-linux", "gcc-linux-arm64")}
COMPILERS |= {n + "-program": [*COMPILERS[n], "-ftls-model=local-exec"] for n in ("clang-x86_64-linux-gnu", "clang-aarch64-linux-gnu")}
# For newer processors alone, as some distributions have their GCC do by itself, and GitHub's Ubuntu 26.04 does.
COMPILERS |= {"gcc-linux-v3": [*COMPILERS["gcc-linux"], "-march=x86-64-v3"], "clang-x86_64-linux-gnu-v3": [*COMPILERS["clang-x86_64-linux-gnu"], "-mcpu=x86_64_v3"]}
# As the C tests have it, whose clock is a thing of the thread's as well: with two of these in a function GCC worked out before the wait where they are, and a test crashed there now and then.
# The last flag Ubuntu's GCC has by itself: without it GCC did so in one of the two places alone.
COMPILERS["gcc-linux-arm64-tests"] = [*COMPILERS["gcc-linux-arm64"], "-DPION_AIO_TESTING", "-fstack-protector-strong"]
# With ThreadSanitizer, which is told of each look at memory by a call. So GCC keeps the address over a call on arm64, and then works it out before a wait already.
TOLD = "gcc-linux-arm64-tsan"
COMPILERS[TOLD] = [*COMPILERS["gcc-linux-arm64"], "-fsanitize=thread"]
ATOMIC = {"broken_left", "broken_taken_out", "broken_taken_out_there"} # each atomic step is a call there, too, so these mistakes do not stand in the code
# As `pionc` does, but where a jump goes has to stand in the code. The other two add only what this script reads: the line in the source that
# something came from (`-g1`), and which places on the stack are the compiler's own.
FLAGS = "-std=c11 -O2 -w -fno-jump-tables -g1 -fverbose-asm".split()
# From 14 on GCC does not say that of two places which it reads or writes in one step on arm64. It makes one step of two at the very end, when each address has
# its place already. So here it leaves that out.
SINGLE = "-fno-peephole2 -mno-late-ldp-fusion".split()
# In these a variable of the thread is used behind a wait, and that is right for the reason given. `errno` never is.
KNOWN = {
    "batch_run": "it waits only for an `Io` of `Single`, and whoever opened the batch stays at its thread (`stays`): no other task can use one, since it is not `Send`",
    "hand_main": "it notes which thread it is, on Windows by such an address (`pthread_self`), and in a `sched` that it takes over what is this thread's; no task runs on its stack",
    **dict.fromkeys(("helm_give", "hired_main"), "a `sched` notes where its own thread keeps its gate, for whoever takes over"),
    "pion_aio_batch_wait": "whoever opened the batch stays at its thread, as with `batch_run`",
    "sched_enter": "a `sched` notes where its own thread keeps `t_task`, for whoever lists the tasks of the program",
}
# These switch tasks, too, but come back at their own thread, for the reason given: nothing counts as moved behind a call of one.
STAY = {
    "fiber_alone": "only a thread without `seats` calls it, and nobody ever takes over the tasks of such a one",
    "helm_park": "it comes back on the thread's own stack, which never goes to another thread",
}
RUNS = {"fiber_once"} # calls the task's own code, and behind that another task goes on in the same call
# What may run the program's own code, which may wait: a call through a pointer, and what lets go of an object. But not in these functions, for the reason given.
THEIRS = {"*", "pion_rc_dec"}
STILL = {
    "__wrap_pion_chan_try_drain": "it lets go of a box, and what lies in that was counted once more just before: so nothing else goes",
    "elf_part": "it reads the program's own file, for which a test may give another function",
    "fiber_jump": "that is the switch itself",
    "fiber_pool": "it calls what the library does with a file, where no thread is left for that",
    "grow": "it lets go of plain memory, with nothing to be called at its end",
    "mutex_asks": "it gives a lock back that it has just taken, with the runtime's own function, which on macOS stands behind a pointer",
    "pion_aio_task_start": "it lets go of a closure that whoever called it has as well: so nothing goes",
    "program_index": "it reads the names in the program's own file, with a function for that kind of file",
    "ring_now": "it wakes whoever waits for a word, with a function that older systems do not have",
    "thread_sleep": "it waits for a word, with a function that older systems do not have",
    **dict.fromkeys(("hand_main", "pool_thread", "win_thread_main", "worker_main"), "a thread begins there that runs no task of `Fibers`"),
}
START = """
#include "pion_aio.c"
enum { ROAMS_AT = __builtin_offsetof(fiber, roams) };
const int pion_aio_roams[] = {ROAMS_AT, sizeof((fiber *)0)->roams};
"""
# The mistake, in each of the ways in which it can stand in the machine code. `KEPT`: the compiler does not know that it could ask anew.
# Whatever only helps begins with `b_`, so that the library may call its own as it likes.
BROKEN = """
#include <errno.h>
#ifdef __APPLE__
#undef errno /* the library's own is only read */
#define errno (*__error())
#endif
#define KEPT(p) __asm__ volatile("" : "+r"(p))
#define MINE(p) int *p = &t_broken; KEPT(p)
#define WAIT pion_aio_sleep(io, 1)
#define APART __attribute__((noinline, noipa))
struct b_lent { long much; int *p; };
struct b_long { char much[1200]; int *p; };
struct b_before { int *p; long much; };
typedef void b_called(void);
static _Thread_local int t_broken;
static _Thread_local struct { long first, second; } t_broken_two;
int b_other(int *p), b_others(struct b_lent *s), b_far(struct b_long *s), b_many(long a, long b, long c, long d, long e, long f, long g, long h, long i, long j);
int broken_errno(int64_t io) { int *p = &errno; KEPT(p); WAIT; return *p; }
int broken_variable(int64_t io) { MINE(p); WAIT; return *p; }
int broken_field(int64_t io) { long *p = &t_broken_two.second; KEPT(p); long was = t_broken_two.second; WAIT; return *p + was; }
int broken_handed_on(int64_t io) { MINE(p); WAIT; return b_other(p) + 1; }
int broken_handed_on_last(int64_t io) { MINE(p); WAIT; return b_many(1, 2, 3, 4, 5, 6, 7, 8, 9, (long)p) + 1; }
int broken_compared(int64_t io, int *q) { MINE(p); WAIT; return p == q; }
int *broken_answered(int64_t io) { MINE(p); WAIT; return p; }
int broken_stored(int64_t io, int **q) { MINE(p); WAIT; *q = p; return 0; }
int broken_expected(int64_t io, int **q) { MINE(p); WAIT; int *e = p; return __atomic_compare_exchange_n(q, &e, 0, 0, 5, 5); }
int broken_exchanged(int64_t io, int **q) { MINE(p); WAIT; int *e = 0; return __atomic_compare_exchange_n(q, &e, p, 0, 5, 5); }
int broken_swapped(int64_t io, int **q) { MINE(p); WAIT; return __atomic_exchange_n(q, p, 5) != 0; }
long broken_added(int64_t io, long *q) { MINE(p); WAIT; return __atomic_fetch_add(q, (long)p, 5); }
static APART int *b_where(void) { MINE(p); return p; }
int broken_asked(int64_t io) { int *p = b_where(); WAIT; return *p; }
int broken_on_the_stack(int64_t io) { MINE(q); int *volatile p = q; WAIT; return b_many(1, 2, 3, 4, 5, 6, *p, *p, *p, *p); }
static __attribute__((noinline)) int b_waits_last(int64_t io) { return io ? WAIT : b_other(0); }
int broken_behind_the_last(int64_t io) { MINE(p); b_waits_last(io); return *p; }
#ifdef __APPLE__ /* there no function has two names */
#define b_waits_too b_waits_last
#else
extern int b_waits_too(int64_t io) __attribute__((alias("b_waits_last")));
#endif
int broken_behind_its_other_name(int64_t io) { MINE(p); b_waits_too(io); return *p; }
static __attribute__((noinline)) int b_waits_with(int64_t io, int *p) { WAIT; return *p; }
int broken_lent(int64_t io) { MINE(p); return b_waits_with(io, p) + 1; }
int broken_put_away(int64_t io, int **q) { MINE(p); *q = p; return WAIT; }
int broken_two_away(int64_t io, int **q) { MINE(p); q[0] = q[1] = p; return WAIT; }
int broken_left(int64_t io, int **q) { MINE(p); int *e = 0; __atomic_compare_exchange_n(q, &e, p, 0, 5, 5); return WAIT; }
static __attribute__((noinline)) void b_puts_away(int **q, int *p) { *q = p; }
int broken_put_away_there(int64_t io, int **q) { MINE(p); b_puts_away(q, p); return WAIT; }
static __attribute__((noinline)) int *b_the_same(int *p) { KEPT(p); return p; }
int broken_passed_back(int64_t io) { MINE(q); int *p = b_the_same(q); WAIT; return *p; }
int broken_called(int64_t io, b_called *f) { MINE(p); f(); return *p; } /* perhaps the program's own code, which may wait */
int broken_let_go(int64_t io, void *v) { MINE(p); pion_rc_dec(v); return *p; }
extern int64_t pion_mutex_lock(void *);
int broken_led_here(int64_t io, void *m) { MINE(p); return pion_mutex_lock(m) + *p; }
/* One way brings the one address, another way another one, in either order. */
int broken_errno_or_not(int64_t io, int *q) { int *p; if (q) p = &errno; else p = &t_broken; KEPT(p); WAIT; return *p; }
int broken_not_or_errno(int64_t io, int *q) { int *p; if (q) p = &t_broken; else p = &errno; KEPT(p); WAIT; return *p; }
int broken_one_of_two(int64_t io, int *q) { MINE(p); int *a = p, *b = 0, **w = q ? &a : &b; __asm__("" : "+r"(w), "+m"(a), "+m"(b)); WAIT; return **w; }
int broken_taken_out(int64_t io) { MINE(q); int *there = q; __asm__("" : "+m"(there)); int *p = __atomic_exchange_n(&there, 0, 5); WAIT; return *p; }
static APART int *b_takes_out(int **there) { return __atomic_exchange_n(there, 0, 5); }
int broken_taken_out_there(int64_t io) { MINE(q); int *there = q; __asm__("" : "+m"(there)); int *p = b_takes_out(&there); WAIT; return *p; }
/* With what lies beside it, which newer processors take along in one step. */
struct b_four { long a, b; int *p; long c; };
int broken_taken_along(int64_t io) { MINE(q); struct b_four s = {1, 2, q, 3}, t; __asm__("" : "+m"(s)); t = s; __asm__("" : "+m"(t)); WAIT; return *t.p; }
/* Given on the stack, or in memory. */
APART int b_waits_long(int64_t io, long a, long b, long c, long d, long e, long f, long g, long h, int *p) { WAIT; return *p + a; }
int broken_lent_last(int64_t io) { MINE(p); return b_waits_long(io, 1, 2, 3, 4, 5, 6, 7, 8, p) + 1; }
APART int b_waits_there(int64_t io, struct b_lent *s) { WAIT; return *s->p; }
int broken_lent_there(int64_t io) { MINE(q); struct b_lent s = {1, q}; return b_waits_there(io, &s) + 1; }
APART int b_looks(struct b_lent *s) { return *s->p; }
int broken_looked_at(int64_t io) { MINE(q); struct b_lent s = {1, q}; __asm__("" : "+m"(s)); WAIT; return b_looks(&s) + 1; }
int broken_looked_at_elsewhere(int64_t io) { MINE(q); struct b_lent s = {1, q}; __asm__("" : "+m"(s)); WAIT; return b_others(&s) + 1; }
int broken_looked_at_far(int64_t io) { MINE(q); struct b_long s; s.p = q; __asm__("" : "+m"(s)); WAIT; return b_far(&s) + 1; }
APART int b_waits_far(int64_t io, struct b_long *s) { WAIT; return *s->p; }
int broken_lent_somewhere(int64_t io, long n) { MINE(q); struct b_lent s[4]; for (int i = 0; i < 4; i++) s[i].p = q; return b_waits_there(io, &s[n & 3]) + 1; }
int broken_lent_far(int64_t io) { MINE(q); struct b_long s; s.p = q; return b_waits_far(io, &s) + 1; }
APART int b_waits_whole(int64_t io, struct b_long s) { WAIT; return *s.p; }
int broken_lent_whole(int64_t io) { MINE(q); struct b_long s; s.p = q; return b_waits_whole(io, s) + 1; }
APART int b_waits_before(int64_t io, long *much) { WAIT; return **((int **)much - 1); }
int broken_lent_before(int64_t io) { MINE(q); struct b_before s = {q, 1}; return b_waits_before(io, &s.much) + 1; }
APART int b_waits_there_long(int64_t io, long a, long b, long c, long d, long e, long f, long g, long h, struct b_lent *s) { WAIT; return *s->p + a; }
int broken_lent_there_last(int64_t io) { MINE(q); struct b_lent s = {1, q}; return b_waits_there_long(io, 1, 2, 3, 4, 5, 6, 7, 8, &s) + 1; }
#ifdef _WIN32 /* there a compiler makes this out of the other one */
int broken_second(int64_t io, struct b_lent *s) { MINE(p); *s = (struct b_lent){1, p}; return WAIT; }
#else
static APART struct b_lent b_both(void) { MINE(p); return (struct b_lent){1, p}; }
int broken_second(int64_t io) { int *p = b_both().p; WAIT; return *p; }
#endif
/* And what is none: another structure has something where a `fiber` has `roams`, just as wide, or several things that a compiler writes in one step. */
struct b_there { char before[ROAMS_AT]; __typeof__(((fiber *)0)->roams) b1; };
struct b_wider { int64_t before[ROAMS_AT / 8]; int b1, b2, b3, b4; };
void b_writes_there(struct b_there *s, long n) { s->b1 = n; }
void b_writes_wider(struct b_wider *s) { s->b1 = s->b2 = 1, s->b3 = -1, s->b4 = 2; }
/* And this has to be right, as the library: the same is asked in front of `comes_in` and behind it, so a compiler may make two ways with a `comes_in` on each (`NEW_BLOCK`). */
int right_asked_twice(int64_t ms, int *q) { CALL(ms > 0 ? TRIES : NO_WAIT); if (ms > 0) return b_other(q) + (TASKS() != NULL); return *q + (t_group != NULL); }
"""

ITS_OWN = set(re.findall(r"\w+(?=\((?:void|(?:int64_t|int|struct \w+) \*{0,2}\w+[^;()]*)\) \{)", BROKEN)) # its functions
ERRNO = {"__errno_location", "__error", "_errno"}
ANSWERS = ERRNO | {"__emutls_get_address", "__tls_get_addr", "pthread_self"} # with an address of the thread's, or with what stands for the thread
COPIES = {"memcpy", "memmove", "__memcpy_chk", "__memmove_chk"}
SAME = COPIES | {"memset", "__memset_chk"} # with the first that they are given, as a compiler knows
QUIET = {"___chkstk_ms", "__chkstk_darwin", "____chkstk_darwin", "___chkstk_darwin"} # leave all registers as they are
NEVER = {"abort", "exit", "_exit", "__stack_chk_fail", "__assert_fail", "__chk_fail", "__fortify_fail"} # do not come back
LIST = "the thread's list of its variables" # Windows: one for each library, and what stands there is an address of the thread's as well
# The ways to what is a thread's, and those of them that are followed here. One that is not ends this, or it would find nothing.
WAYS = re.compile(r"tpidr|%[fg]s:|@tls|:tls|tp(?:off|rel)|dtp|secrel|_tls_|emutls|(?<![a-z])_errno(?:_location)?\b|__error\b|pthread_self", re.I)
FOLLOWED = re.compile(r"\btpidr_el0\b|%fs:(?=0$|(?:\d+)?\(%r|(?:\d+\+)?[\w.$]+(?:[+-]\d+)?@tpoff)|%fs:(?:40|0x28)$|%gs:(?=\(%[re]|0x[\da-f]+$|\d+$)"
                      r"|@(?:tls[lg]d|gottpoff|tpoff|dtpoff|TLVP(?:PAGE|PAGEOFF)?|SECREL32)\b|:(?:tlsdesc|gottprel|tprel)\w*:|_tls_index|__emutls_v\."
                      r"|^\*?(?:__imp_)?_?(?:" + "|".join(ANSWERS) + r")\b(?=$|@PLT$|(?:@GOTPCREL)?\(%rip\)$)", re.I)
X86 = {n: "r" + n for n in ("ax", "bx", "cx", "dx", "si", "di", "bp", "sp")}
REGISTERS = {"fp": "x29", "lr": "x30", "sp": "sp", "wsp": "sp", "wzr": "#0", "xzr": "#0", **{f"{k}{i}": f"x{i}" for i in range(31) for k in "xw"},
             **{f"{k}{i}": f"v{i}" for i in range(32) for k in "vqdshb"}, **{f"%{k}mm{i}": f"v{i}" for i in range(16) for k in "xy"},
             **{f"%{r}{s}": r for r in (f"r{i}" for i in range(8, 16)) for s in ("", "d", "w", "b")},
             **{f"%{k}{n}": r for n, r in X86.items() for k in ("", "e", "r")}, **{f"%{n}l": r for n, r in X86.items()},
             **{f"%{n[0]}{k}": r for n, r in X86.items() if n[1] == "x" for k in "lh"}}
MEANWHILE = ["tmp", "tmph", "tmpi", "tmpj"] # for what an instruction holds meanwhile
PLACES = set(REGISTERS.values()) - {"#0"} | {f"v{i}{k}" for i in range(32) for k in "hij"} | {*MEANWHILE} # `v3h`: the upper half of a vector; `v3i`, `v3j`: what one of 32 bytes has above that

# What is known of what stands somewhere: a set of these, for it may be one or another. None: or something that is not followed.
At = collections.namedtuple("At", "base off") # an address on the task's own stack, `off` from where that stood at `base`, or in memory that begins where a register showed (`base`). None: somewhere there
Of = collections.namedtuple("Of", "line whose wait") # one of the thread's. `wait`: behind which that may be another thread
Ask = collections.namedtuple("Ask", "name own") # what one calls to get one (`own`: macOS, where each variable has something of its own to be called)
NOTHING = frozenset([None])
SOMETHING = "$0x" + "55" * 16 # what comes out of a table of constants: no byte of it counts as 0
Mem = collections.namedtuple("Mem", "base index off size then", defaults=[None]) # a place in memory. `then`: how far its register goes on behind that
# An instruction. `kind`: call, jump (perhaps), goes (always): to `to`; ends; stops; on. `does`: what it does, one after the other, the same for both processors: (how, where to, out of what).
# copy. either: one of these. sum: a register, another one and a number, added up. mix: something is worked out. look: it is only looked at.
Step = collections.namedtuple("Step", "line text kind to does spill", defaults=[False]) # `spill`: the place on the stack is one where the compiler keeps a register: no pointer leads there
# What is known of the functions. `waits`: for each one those behind which its task may be at another thread. `giving`: (one, a register) in which it answers with an address of the thread's.
# `keeps`: (one, where it is given an address, whether behind a wait), which puts that away or uses it behind a wait. `passes`: the same with a register, in which it answers with it.
# `outs`: in how many registers one answers, if the source tells.
Known = collections.namedtuple("Known", "waits giving keeps passes outs")


def together(*values):
    """What there is if there is one of these."""
    ats, ofs, rest = {}, {}, set()
    for v in (v for vs in values for v in vs):
        if isinstance(v, At): ats[v.base] = v if ats.get(v.base, v) == v else At(v.base, None)
        elif isinstance(v, Of): ofs[v[:2]] = min((x for x in (v, ofs.get(v[:2])) if x), key=lambda x: (not x.wait, x.wait))
        elif v: rest.add(v)
    return frozenset([*ats.values(), *ofs.values(), *rest, *([None] if ats and any(None in vs for vs in values) else [])]) or NOTHING


def somewhere(values): return frozenset(At(v.base, None) if isinstance(v, At) else v for v in values)


def plain(f): return f.split(".")[0] # GCC puts `.isra.0` or the like behind the name of a function that it has changed


def begins(text, end):
    """Where the expression begins that ends there: names joined by `->` and `.`, each with what stands in brackets behind it."""
    i = len(text[:end].rstrip())
    while True:
        last = i
        while text[i - 1:i] in (")", "]"):
            depth = 1
            while depth and i > 1:
                i -= 1
                depth += (text[i - 1] in ")]") - (text[i - 1] in "([")
            i -= 1
        word = re.search(r"\w*$", text[:i])[0]
        if i == last or word not in ("if", "while", "for", "switch", "return", "else", "do", "sizeof"): i -= len(word)
        if i == last or not (m := re.search(r"(->|\.)\s*$", text[:i])): return i
        i = len(text[:m.start()].rstrip())


Told = collections.namedtuple("Told", "lines homes names answers")


def told_by(source):
    """What the source says, as the preprocessor leaves it: each of its lines, where the function begins that it is in, the names in a `fiber`, and in how many
    registers each function answers."""
    lines, homes, answers, file, no, home = collections.defaultdict(str), {}, {}, None, 0, None
    for k, line in enumerate(text := source.split("\n")):
        if m := re.match(r'#(?:line)? (\d+) "([^"]*)"', line): file, no = os.path.basename(m[2]), int(m[1]) - 1
        else:
            no += 1
            lines[f"{file}:{no}"] += " " + line # a macro of the system comes in pieces
            if line[:1] not in ("", " ", "}"): home = f"{file}:{no}"
            homes[f"{file}:{no}"] = home
            if m := line[:1].strip() and re.match(r"(\w[\w *]*?)\b(\w+) ?\(", re.sub(r"__attribute__ ?\(\(.*?\)\)+ ?", "", line)): # what it answers with, and its name
                answers[m[2]] = 0 if re.search(r"\bvoid *$", m[1]) else 1 if re.search(r"(\*|\b(int|char|long|short|unsigned|signed|_Bool|float|double|u?int(8|16|32|64|ptr)_t|s?size_t|pthread_t)) *$", m[1]) else 2
            for m in re.finditer(r"\broams\b", line): # also where it stands in several lines
                near = "\n".join(x for x in (*text[max(0, k - 30):k], line[:m.end()]) if x[:1] != "#")
                if re.search(r"(^|[^&])&$", near[:begins(near, len(near))].rstrip(" (\n")) or re.search(r"(?<!ROAMS_AT = __builtin_)offsetof *\([^()]*$", near):
                    sys.exit(f"{file}:{no}: this script does not see what is written through the address of `roams`")
    if "roams" not in (names := names_in("fiber", source)): sys.exit("there is no `roams` in a `fiber`: is this script behind the code?")
    return Told(lines, homes, names, answers)


def names_in(kind, source):
    """What is in a structure, and in those that are a part of it."""
    m = re.search(rf"\bstruct {kind} {{(.*?)\n}}", source, re.S) or re.search(rf"\bstruct(?: \w+)? {{([^{{}}]*)}} {kind};", source)
    return {*re.findall(r"([A-Za-z_]\w*) *[][,;:)]", m[1])}.union(*(names_in(part, source) for part in {*re.findall(r"\b(\w+) (?=\w)", m[1])})) if m else set()


def set_by_name(line):
    """The names in structures that a line of the source sets, if it writes in no other way: not through a pointer, nor by a function that writes where it is told to."""
    def is_first(before): # whether an expression can begin behind that, and is not one that `*` or a cast stands in front of
        return re.search(r"(^|[;{}(,?:=]|\b(else|do|return))$", before) or before[-1:] == ")" and re.search(r"\b(if|while|for|switch)\s*$", before[:begins(before, len(before))])
    line, names = re.sub(r"\"(?:[^\"\\]|\\.)*\"|'(?:[^'\\]|\\.)+'", "0", line), set()
    line = re.sub(r"__c11_atomic_(?:store|exchange|fetch_\w+) ?\(&([\w\s.>-]*(?:->|\.)\s*\w+),[^,()]*, ?\d\)", r"(\1 = 0)", line) # an atomic step, as clang has it, to a name. GCC makes several of one
    if re.search(r"mem(cpy|move|set)|atomic|_sync_|str\w*cpy|printf", line): return set()
    for m in re.finditer(r"(?<![=!<>])(<<|>>|[-+*/%&|^])?=(?!=)|\+\+|--", line):
        start = begins(line, m.start())
        what, before = line[start:m.start()].rstrip(), line[:start].rstrip()
        if m[0] in ("++", "--") and is_first(line[:m.start()].rstrip()): what, before = re.match(r"\s*(\w+((\s*(->|\.)\s*\w+)|\[[^][]*\])*|)", line[m.end():])[1], "" # it stands in front
        if re.fullmatch(r"\.\s*\w+", what) and before[-1:] in ("{", ","): continue # a part of what stands before the brace
        if is_first(before) and (m := re.search(r"(->|\.)\s*([A-Za-z_]\w*)$", what)): names.add(m[2])
        elif not re.fullmatch(r"[A-Za-z_]\w*", what) or not is_first(before) and not re.search(r"\b(?!(return|else|do|case)\b)[A-Za-z_]\w*[\s*]*$", before): return set() # nor is it a variable
    return names


def is_elsewhere(line, just_as_wide, names):
    """Whether what a line of the source writes lies in another structure, where that has something at the place of `roams`. Only what sets a name shows that. And a
    compiler makes one step of several constants that lie side by side, under the line of any of them: so where a step is wider, its line may not set a name that is in
    a `fiber` as well (`names`)."""
    its = set_by_name(line)
    return bool(its) and not re.search(r"\broams\b", line) and (just_as_wide or not its & names)


def is_quiet(whom): return whom in QUIET or whom.startswith("__aarch64_") # GCC's own for an instruction that a processor may not have: what it changes stands in `does`


def number(x): return int(x[1:], 0) if isinstance(x, str) and re.fullmatch(r"[$#]-?(0x[\da-f]+|\d+)", x) else None


def is_vector(x): return isinstance(x, str) and x[0] == "v" and x in PLACES


@functools.cache
def is_one(names, op): return re.fullmatch(names, op)


def halves(x, n=2):
    """Each 8 bytes of a vector, or of as many in memory. `n`: 4 where it is one of 32 bytes."""
    if isinstance(x, Mem): return [x._replace(size=8, off=None if x.off is None else x.off + 8 * i) for i in range(n)]
    return [x + k for k in ("", "h", "i", "j")[:n]] if is_vector(x) and x[-1] != "h" else [x] * n


def copies(to, x, n=2): return [("copy", t, (h,)) for t, h in zip(halves(to, n), halves(x, n))]


def works_out(to, *of, n=2):
    """`to` is made out of these."""
    if any(map(is_vector, (to, *of))): of = [h for x in of for h in halves(x, n)]
    return [("mix", "tmp", tuple(of))] + [("copy", t, ("tmp",)) for t in (halves(to, n) if is_vector(to) else (to,))]


WORKED = (r"p(abs|ack|add|align|and|andn|avg|blend|broadcast|cmp|extr|h?add|h?sub|insr|madd|max|min|movmsk|mov[sz]x|mul|or|perm|sad|shuf|sign|s[lr][la]|sub|unpck|xor)[a-z\d]*"
          r"|(add|sub|mul|div|sqrt|min|max|andn?|x?or|cmp[a-z]*|shuf|unpck[lh]|h(add|sub)|addsub|blendv?|dp|rcp|round|rsqrt|permil|perm|insert|extract|broadcast|fn?m(add|sub)[a-z\d]*)[ps][sd]"
          r"|cvt[a-z\d]+|movmskp[sd]|mov(d|s[lh])dup|permd|perm2[if]128|broadcast[if]128")


def avx(op, ops, raw):
    """What an instruction does whose name begins with a `v`, given without that. It may be about 32 bytes, most take from two places what they put into a third one,
    and of a register that they write the rest is 0 then."""
    if op == "zeroupper": return [("copy", f"v{i}{k}", (None,)) for i in range(16) for k in "ij"]
    if any(isinstance(x, str) and re.match(r"%([xyz]mm|k)\d", x) for x in ops): return None # AVX-512
    *of, to = ops
    n, most = (4 if "%ymm" in x else 2 for x in (raw[-1], "".join(raw)))
    rest = [("copy", to + k, (None,)) for k in "ij"] if is_vector(to) and n == 2 else []
    if len(of) == 1 and is_one(r"mov([au]p[sd]|dq[au]|ntdq|ntp[sd])|lddqu", op): return copies(to, of[0], most) + rest
    if len(of) == 1 and is_one(r"mov([dq]|s[sd]|[lh]p[sd])", op): return x86(op, ops, raw) + rest
    if is_one(r"u?comis[sd]|ptest|testp[sd]", op): return [("look", None, tuple(h for x in ops for h in halves(x, most)))]
    if len(of) == 2 and of[0] == of[1] and is_one(r"p?xor(p[sd])?|psub[bwdq]|pcmpeq[bwdq]", op): return copies(to, None, n) + rest
    which, comes = number(of[0]), None # where each 8 bytes come from, if nothing else is done with them
    if is_one(r"extract[if]128", op): return [("copy", t, (h,)) for t, h in zip(halves(to), halves(of[1], 4)[which * 2:])] + rest
    if is_one(r"insert[if]128", op): comes = halves(of[1]) + halves(of[2], 4)[2:] if which == 0 else halves(of[2]) + halves(of[1])
    elif op == "pextrq": return [("copy", to, (halves(of[1])[which],))]
    elif op == "pinsrq": comes = [of[1], halves(of[2])[1]] if which == 0 else [halves(of[2])[0], of[1]]
    elif is_one(r"p?broadcast(q|sd)", op) or op == "movddup" and n == 2: comes = halves(of[0])[:1] * n
    elif is_one(r"perm(q|pd)", op): comes = [halves(of[1], 4)[which >> 2 * k & 3] for k in range(4)]
    elif len(of) == 2 and most == 2:
        second, first = map(halves, of)
        if is_one(r"punpcklqdq|unpcklpd|movlhps|movhp[sd]", op): comes = [first[0], second[0]]
        elif is_one(r"punpckhqdq|unpckhpd", op): comes = [first[1], second[1]]
        elif is_one(r"movlp[sd]|movsd", op): comes = [second[0], first[1]]
        elif op == "movhlps": comes = [second[1], first[1]]
    if comes: return [("copy", t, (x,)) for t, x in [*zip(MEANWHILE, comes), *zip(halves(to, n), MEANWHILE)]] + rest
    if is_one(WORKED, op): return works_out(to, *of, *[to] * (op[0] == "f"), n=most) + rest


def x86(op, ops, raw):
    """What an instruction of x86-64 does. None: it is not in the lists."""
    wide = {"b": 1, "w": 2, "l": 4, "q": 8}
    if is_one(r"sh[lr]x|sarx|rorx|andn|bextr|bzhi|mulx|pdep|pext|bls([ri]|msk)", op): op += "l" if re.match(r"%(e|r\d+d)", raw[-1]) else "q" # GCC leaves it at that
    ops = [x._replace(size=wide.get(op[-1], 8)) if isinstance(x, Mem) else x for x in ops]
    a, b, vectors = ops[0] if ops else None, ops[-1] if ops else None, any(map(is_vector, ops))
    if op[0] == "v": return avx(op[1:], ops, raw)
    if is_one(r"callq?|jmpq?|j[a-z]{1,3}|retq?|ud2|int3|hlt|nop[wl]?|endbr64|pause|f?wait|fn?clex|[lms]fence", op): return []
    if is_one(r"(cmp|test|bt)[bwlq]|u?comis[sd]|prefetch\w+|ldmxcsr|fldcw", op): return [("look", None, tuple(ops))]
    if is_one(r"set[a-z]{1,3}|fnstcw|fnstsw|stmxcsr|rdsspq", op): return [("copy", b._replace(size=4 if op == "stmxcsr" else 2 if op[0] == "f" else 1) if isinstance(b, Mem) else b, (None,))]
    if is_one(r"cmov[a-z]{1,4}", op): return [("either", b, (b, a))]
    if is_one(r"lea[lqw]", op): return [("sum", b, (a.base, a.index, a.off if op[3] == "q" else None))] if isinstance(a, Mem) else [("copy", b, (a,))]
    if is_one(r"mov[au]p[sd]|movdq[au]", op): return copies(b, a)
    if is_one(r"mov[sz][bw][wlq]", op) or a in PLACES and b in PLACES and is_one(r"mov[bw]", op): return [("sum", b, (a, None, None))]
    if len(ops) == 2 and (is_one(r"mov[bwlq]|movabsq|mov[sz]lq", op) or vectors and is_one(r"mov[ds]|movs[sd]", op)):
        if op in ("movd", "movss") and isinstance(b, Mem): b = b._replace(size=4)
        if is_vector(a) and is_vector(b) and op != "movq": return [("copy" if op == "movsd" else "either", b, (a, b) if op != "movsd" else (a,))]
        return [("copy", b, (a,))] + ([("copy", b + "h", (None,))] if is_vector(b) else [])
    if vectors and is_one(r"mov[hl]p[sd]", op): return [("copy", b + "h" * (op[3] == "h"), (a,))] if is_vector(b) else [("copy", b, (a + "h" * (op[3] == "h"),))]
    if vectors and is_one(r"movlhps|punpcklqdq|unpcklpd", op): return [("copy", b + "h", (halves(a)[0],))]
    if vectors and is_one(r"movhlps", op): return [("copy", b, (a + "h",))]
    if vectors and is_one(r"punpckhqdq|unpckhpd", op): return [("copy", b, (b + "h",)), ("copy", b + "h", (halves(a)[1],))]
    if vectors and len(ops) == 2 and a == b and is_one(r"p?xor(p[sd])?|psub[bwdq]|pcmpeq[bwdq]", op): return copies(b, None)
    if vectors and is_one(WORKED, op): return works_out(b, *ops)
    if is_one(r"(add|sub)q", op) and number(a) is not None: return [("sum", b, (b, None, number(a) if op[0] == "a" else -number(a)))]
    if is_one(r"add[bwlq]", op): return [("sum", b, (b, a, None))]
    if len(ops) == 1 and is_one(r"(inc|dec)[bwlq]", op): return [("sum", b, (b, None, None if op[3] != "q" else 1 if op[0] == "i" else -1))]
    if len(ops) == 2 and a == b and is_one(r"(xor|sub|sbb)[lq]", op): return [("copy", b, (None,))]
    if len(ops) == 2 and number(a) == 0 and is_one(r"(or|xor)[bwlq]", op): return []
    if len(ops) == 1 and is_one(r"(i?mul|i?div)[bwlq]", op): return [*works_out("rax", "rax", a, *(["rdx"] if "div" in op else [])), ("copy", "rdx", ("tmp",))]
    if len(ops) in (1, 2) and is_one(r"(sub|and|or|xor|adc|sbb|imul|sh[lr]|sa[lr]|ro[lr]|rc[lr]|bt[src]|neg|not|bswap)[bwlq]?", op): return works_out(b, *ops)
    if len(ops) == 3 and is_one(r"imul[wlq]|sh[lr]d[wlq]", op) or len(ops) == 2 and is_one(r"(bs[fr]|[tl]zcnt|popcnt)[wlq]", op): return works_out(b, *(ops if op[0] == "s" else ops[:-1]))
    if is_one(r"(sh[lr]x|sarx|rorx|andn|bextr|bzhi|pdep|pext|bls([ri]|msk)|movbe)[wlq]", op): return works_out(b, *ops[:-1])
    if is_one(r"mulx[lq]", op): return [*works_out(ops[1], "rdx", a), ("copy", b, ("tmp",))]
    if is_one(r"cltq|cwtl|cbtw", op): return works_out("rax", "rax")
    if is_one(r"cqto|cltd|cwtd", op): return [("copy", "rdx", (None,))]
    if is_one(r"rdtscp?|cpuid|xgetbv", op): return [("copy", r, (None,)) for r in ("rax", "rdx", "rcx", "rbx")]
    if op == "syscall": return [("look", None, ("rdi", "rsi", "rdx", "r10", "r8", "r9")), *(("copy", r, (None,)) for r in ("rax", "rcx", "r11"))]
    if is_one(r"push[q]?", op): return [("copy", "tmp", (a,)), ("sum", "rsp", ("rsp", None, -8)), ("copy", Mem("rsp", None, 0, 8), ("tmp",))]
    if is_one(r"pop[q]?", op): return [("copy", "tmp", (Mem("rsp", None, 0, 8),)), ("sum", "rsp", ("rsp", None, 8)), ("copy", b, ("tmp",))]
    if is_one(r"leaveq?", op): return [("copy", "rsp", ("rbp",)), *x86("popq", ["rbp"], raw)]
    if isinstance(a, Mem): a, b = b, a # of these two it does not matter which one stands first
    if is_one(r"xchg[bw]", op): return [("copy", "tmp", (b,)), ("sum", b, (a, None, None)), ("sum", a, ("tmp", None, None))]
    if is_one(r"xchg[lq]", op): return [("copy", "tmp", (b,)), ("copy", b, (a,)), ("copy", a, ("tmp",))]
    if is_one(r"xadd[bwlq]", op): return [("copy", "tmp", (b,)), ("mix", b, ("tmp", a)), ("copy", a, ("tmp",))]
    if is_one(r"cmpxchg[bwlq]", op): return [("look", None, ("rax",)), ("copy", "tmp", (b,)), ("either", b, ("tmp", a)), ("either", "rax", ("rax", "tmp"))]
    there, here = Mem("rdi", "rcx", 0, 8), Mem("rsi", "rcx", 0, 8)
    if not ops and is_one(r"stos[bwlq]", op): return [("copy", there, ("rax",)), ("mix", "rdi", ("rdi",)), ("copy", "rcx", (None,))]
    if not ops and is_one(r"movs[bwlq]", op): return [("copy", there, (here,)), ("mix", "rdi", ("rdi",)), ("mix", "rsi", ("rsi",)), ("copy", "rcx", (None,))]


def swaps(op, s, t, m):
    """What an instruction of arm64 that changes memory in one go does, or GCC's function that stands for one."""
    if op == "cas": return [("look", None, (s,)), ("copy", "tmp", (m,)), ("either", m, ("tmp", t)), ("either", s, (s, "tmp"))]
    return [("copy", "tmp", (m,)), ("copy", m, (s,)) if op == "swp" else ("mix", m, ("tmp", s)), *([("copy", t, ("tmp",))] if t != "#0" else [])]


def in_a_row(registers):
    """Those that stand in braces: `v2.2d, v3.2d` or `v2.2d - v5.2d`."""
    if m := re.fullmatch(r" *v(\d+)(\.\w+) *- *v(\d+)\.\w+ *", registers): return [f"v{(int(m[1]) + i) % 32}{m[2]}" for i in range((int(m[3]) - int(m[1])) % 32 + 1)]
    return [r.strip() for r in registers.split(",")]


def arm64(op, ops, raw):
    """What an instruction of arm64 does. None: it is not in the lists."""
    wide = {"b": 1, "h": 2, "w": 4, "s": 4, "x": 8, "d": 8, "q": 16}
    a, rest, vectors, m = ops[0] if ops else None, ops[1:], any(map(is_vector, ops)), ops[-1] if ops and isinstance(ops[-1], Mem) else None
    lane = raw and re.search(r"\.([bhsd])\[(\d+)\]$", raw[0])
    if is_one(r"blr?|br?|b\.[a-z]{2}|ret|brk|udf|nop|hint|yield|clrex|d[ms]b|isb|bti", op): return []
    if is_one(r"cbn?z|tbn?z", op): return [("look", None, (a,))]
    if is_one(r"cm[pn]|tst|ccm[pn]|fcmpe?|prfu?m|msr", op): return [("look", None, tuple(ops))]
    if m and is_one(r"(ld(u?r|ap?u?r|a?xr)(s?[bh]|sw)?|ldn?p|ldpsw|str[bh]?|stl?u?r[bh]?|stn?p)", op):
        size = 4 if op == "ldpsw" else 1 if op[-1] == "b" else 2 if op[-1] == "h" else wide.get(raw[0][0], 8)
        does = []
        for i, r in enumerate(ops[:-1]):
            there = m._replace(size=size, off=None if m.off is None else m.off + i * size)
            does += [("copy", x, (y,)) for x, y in ([(r, there)] if size < 16 else zip(halves(r), halves(there)))]
            if is_vector(r) and size < 16: does.append(("copy", r + "h", (None,)))
        if op[0] == "s": return [("copy", y, (x,)) for _, x, (y,) in does if y]
        return does if vectors or len(ops) < 3 else [("copy", "tmp", does[1][2]), does[0], ("copy", ops[1], ("tmp",))] # the first one may be where the place of the second is told
    if m and is_one(r"stl?xr[bh]?", op): return [("either", m._replace(size=1 if op[-1] == "b" else 2 if op[-1] == "h" else wide[raw[1][0]]), (m, ops[1])), ("copy", a, (None,))]
    if m and (x := is_one(r"(cas|swp|ld(?:add|set|clr|eor|[su]max|[su]min))a?l?[bh]?", op)): return swaps(x[1], *ops[:2], m._replace(size=1 if op[-1] == "b" else 2 if op[-1] == "h" else wide.get(raw[0][0], 8)))
    if m and vectors and (x := is_one(r"(ld|st)([1-4])(r?)", op)): # of each structure of so many parts the first one is for the first register, the second one for the second
        several, n, size, half = ops[:-1], int(x[2]), wide[re.search(r"\.\d*([bhsd])", raw[0])[1]], re.search(r"\.(8b|4h|2s|1d)$", raw[0]) is not None
        def there(k, size=8): return m._replace(size=size, off=None if m.off is None else m.off + k)
        if lane or x[3]: pairs = [(r, there(i * size, size)) for i, r in enumerate(several)]
        elif n == 1: pairs = [(h, there(i * 8)) for i, h in enumerate(h for r in several for h in halves(r)[:2 - half])]
        elif size == 8: pairs = [(h, there(k * 8)) for k, h in enumerate([*several, *(r + "h" for r in several)])]
        else:
            registers, places = [h for r in several for h in halves(r)], [there(k) for k in range(0, (16 - 8 * half) * n, 8)]
            of, to = (places, registers) if op[0] == "l" else (registers, places)
            return [("mix", "tmp", tuple(of)), *(("copy", one, ("tmp",)) for one in to)]
        if op[0] == "s": return [("copy", place, (r,)) for r, place in pairs]
        if x[3]: return [("copy", h, (place,)) for r, place in pairs for h in halves(r)]
        return [("either", r, (r, place)) if lane and size < 8 else ("copy", r, (place,)) for r, place in pairs] + [("copy", r + "h", (None,)) for r in several if half]
    if vectors and (is_one(r"(mov|ins|umov|fmov)", op) and len(ops) == 2):
        if lane: return [("copy" if lane[1] == "d" else "either", a, (rest[0],) if lane[1] == "d" else (a, rest[0]))]
        if not is_vector(a) or not re.search(r"\.(16b|2d|4s|8h)$", raw[0]): return [("copy", a, (rest[0],))] + ([("copy", a + "h", (None,))] if is_vector(a) else [])
        return copies(a, rest[0])
    if vectors and op == "dup": return [("copy", "tmp", (rest[0],))] + copies(a, "tmp")
    if vectors and (x := {"ext": (1, 0), "zip1": (0, 0), "uzp1": (0, 0), "trn1": (0, 0), "zip2": (1, 1), "uzp2": (1, 1), "trn2": (1, 1)}.get(op)) and (raw[0].endswith(".2d") if op != "ext" else number(ops[-1]) == 8):
        return [("copy", "tmp", (halves(rest[0])[x[0]],)), ("copy", a + "h", (halves(rest[1])[x[1]],)), ("copy", a, ("tmp",))]
    if vectors and is_one(r"mvni|movi", op): return copies(a, None)
    if vectors and is_one(r"([us]q|[us]r?h)?(add|sub)|[us](add|sub)[lw]2?|r?(add|sub)hn2?|addp|addv|[us]addl[pv]|[us]adalp|[us]ab[ad](l2?)?|mul|ml[as]|[us](mul|ml[as])l2?|neg|abs|cnt|cl[sz]|and|orr|eor|bic|orn|mvn|not|rbit|rev(16|32|64)"
                          r"|(s|u|[us]r|[us]q)?shl|[us]r?s(hr|ra)|s[lr]i|[us]?shll2?|r?shrn2?|[us]xtl2?|(xt|[us]qxt|sqxtu)n2?|cm(eq|gt|ge|hi|hs|le|lt|tst)|[us](min|max)[vp]?|zip[12]|uzp[12]|trn[12]|ext|tb[lx]|bsl|bi[tf]|smov|[su]cvtf"
                          r"|f(add|sub|mul|ml[as]|div|neg|abs|sqrt|n?madd|n?msub|min|max|minnm|maxnm|csel|cvt[a-z]*2?|rint[a-z])", op):
        stays = is_one(r"[usf]?ml[as](l2?)?|[us]adalp|[us]aba(l2?)?|[us]r?sra|s[lr]i|bsl|bi[tf]|tbx|.*n2", op) or op in ("orr", "bic") and number(ops[1]) is not None # what was there counts too
        return works_out(a, *(ops if stays else rest))
    if vectors: return None
    if is_one(r"movz?|movn|adrp?|mrs", op): return [("copy", a, (rest[0],))]
    if is_one(r"add|sub", op) and number(rest[1]) is not None: return [("sum", a, (rest[0], None, (number(rest[1]) if op == "add" else -number(rest[1])) << (12 if rest[2:] else 0)))]
    if op == "add": return [("sum", a, (rest[0], rest[1] if rest[1] in PLACES else None, None))]
    if op == "csel": return [("either", a, tuple(rest[:2]))]
    if is_one(r"adds|subs?|ands?|orr|orn|eor|eon|bics?|mvn|negs?|lsl|lsr|asr|ror|madd|msub|mul|mneg|[su]maddl|[su]msubl|[su]mull|[su]mulh|[su]div|clz|cls|rbit|rev(16|32)?|[su]bfi?[xz]|sxt[bhw]|uxt[bhw]|extr|adcs?|sbcs?|ngcs?"
              r"|csin[cv]|csneg|cin[cv]|cneg|csetm?", op): return works_out(a, *rest)
    if is_one(r"movk|bfi|bfxil|bfc", op): return works_out(a, *ops)


class Code:
    """What `cc -S` wrote. `funcs`: for each function its steps. `labels`: where one is. `source`: for the line of a step the line in the source."""

    def __init__(self, text):
        lines = text.split("\n")
        self.arm = any(re.match(r"\s+(adrp|stp|ldp)\s", l) for l in lines)
        self.mac = any(".subsections_via_symbols" in l for l in lines[-50:])
        windows = any("seh_proc" in l for l in lines)
        self.sp, self.outs = ("sp", ("x0", "x1")) if self.arm else ("rsp", ("rax", "rdx"))
        kept = {"sp", *(f"x{i}" for i in range(19, 30)), *(f"v{i}" for i in range(8, 16))} if self.arm else {"rsp", "rbx", "rbp", "r12", "r13", "r14", "r15"} | ({"rsi", "rdi", *(f"v{i}{h}" for i in range(6, 16) for h in ("", "h"))} if windows else set())
        self.lost = PLACES - kept # what a call may change
        self.given = [f"x{i}" for i in range(8)] if self.arm else ["rcx", "rdx", "r8", "r9"] if windows else ["rdi", "rsi", "rdx", "rcx", "r8", "r9"]
        comment = r"\s*#.*|^/(NO_)?APP$" if not self.arm else r"\s*;.*" if self.mac else r"\s*//.*|^#.*"
        self.funcs, self.labels, self.source, self.unsaid, self.same, now, variable, seen, files, source, unsaid = {}, {}, {}, set(), {}, None, None, {}, {}, "?", True
        for no, line in enumerate(lines, 1):
            if m := re.match(r'\s*\.(cv_)?file\s+(\d+) "', line): files[m[2]] = os.path.basename(re.findall(r'"([^"]*)"', line)[0 if m[1] else -1])
            if m := re.match(r"\s*\.(?:cv_loc\s+\d+|loc)\s+(\d+)\s+(\d+)", line):
                unsaid = m[2] == "0" # clang, where it made one step out of two lines
                if not unsaid: source = f"{files.get(m[1])}:{m[2]}"
            spill = re.search(r"%sfp|-byte (Folded )?(Spill|Reload)", line) is not None
            line = re.sub(comment, "", line)
            if m := re.match(r'"?([A-Za-z_.$][^:\s"]*)"?:', line):
                if re.match(r"\.?L|l_[A-Z\d]|ltmp", m[1]): self.labels[now, m[1]] = len(self.funcs.get(now, ()))
                else: now = re.sub(r"\.cold(\.\d+)?$", "", self.name(m[1])) # GCC puts what seldom runs elsewhere: it is a part of its function all the same
                continue
            if m := re.match(r"\s+\.tlsdesccall\s+(\S+)", line): variable = m[1] # arm64: the next call gives how far it is from the thread's block
            if m := re.match(r'\s*(?:\.(?:set|equ|weakref)\s+)?"?([A-Za-z_][\w$]*)"?\s*[,=]\s*"?([A-Za-z_][\w$]*)"?\s*$', line): self.same[self.name(m[1])] = self.name(m[2]) # GCC, where two functions are alike
            line = re.sub(r"^\s*\d+:", "", line)
            if not line.strip() or line.lstrip()[0] == "." or re.match(r"\s*[\w@.$]+ = ", line): continue # nor is it one that gives a name a value (`Lset0 = `, `@feat.00 = `)
            for part in line.split(";") if self.arm else [line]:
                if part not in seen:
                    try: seen[part] = self.step(" ".join(part.split()))
                    except (AttributeError, IndexError, KeyError, TypeError, ValueError): sys.exit(f"line {no}, `{part.strip()}`: this script does not know what that does")
                step, self.source[no] = seen[part]._replace(line=no, spill=spill), source
                if unsaid: self.unsaid.add(no)
                if variable: step, variable = step._replace(to=Ask(variable, True)), None
                self.funcs.setdefault(now, []).append(step)
        self.whoms = {f: [self.whom(f, s) for s in body] for f, body in self.funcs.items()}
        self.never = set(NEVER)
        while more := {f for f in self.funcs if f not in self.never and not self.comes_back(f)}: self.never |= more
        self.changes, more = {f: self.lost if "fiber_jump" in f else {to for s in body for _, to, _ in s.does if isinstance(to, str)} & self.lost for f, body in self.funcs.items()}, True
        while more: # with what those change that it calls: GCC keeps in a register that nobody there touches what it needs behind the call
            more = False
            for f, whoms in self.whoms.items():
                now = self.changes[f].union(*(self.changes.get(w, self.lost) for w in {*whoms} - {None} if not is_quiet(w)))
                more, self.changes[f] = more or now != self.changes[f], now

    def step(self, text):
        """What one instruction does. An error: this script does not know that."""
        if not self.arm: text = re.sub(r"^(rep\w*)[; ]((movs|stos)[bwlq]) .*", r"\1 \2", text) # clang names what they always work on
        _, op, ops = re.fullmatch(r"((?:lock|rep|repz|notrack|data16|rex64|rex\.W) )*([a-z][a-z0-9_.]*) ?(.*)", text).groups()
        if self.arm: # GCC and clang write it a little differently, and clang does for macOS: here it is clang's way for Linux
            if re.fullmatch(r"b(eq|ne|cs|cc|hs|lo|mi|pl|vs|vc|hi|ls|ge|lt|gt|le)", op): op = "b." + op[1:]
            ops = re.sub(r"(?<=[ ,\t])(-?\d+)(?=[\],!]|$)", r"#\1", ops)
            ops = re.sub(r"\{([^}]*)\}(\[\d+\])?", lambda x: ", ".join(r + (x[2] or "") for r in in_a_row(x[1])), ops)
            if m := re.fullmatch(r"([a-z]+\d?)\.(\d*([bhsdq]))", op): op, ops = m[1], re.sub(r"\b(v\d+)(\[\d+\])?", lambda x: f"{x[1]}.{m[3]}{x[2]}" if x[2] else f"{x[1]}.{m[2]}", ops)
        raw = [x.strip() for x in re.split(r",(?![^(\[]*[)\]])", ops) if x.strip()]
        kind = "call" if re.fullmatch(r"callq?|blr?", op) else "goes" if re.fullmatch(r"jmpq?|br?", op) else "jump" if re.fullmatch(r"b\.[a-z]+|[ct]bn?z" if self.arm else r"j[a-z]+", op) else \
               "ends" if re.fullmatch(r"retq?", op) else "stops" if op in ("ud2", "int3", "hlt", "brk", "udf") else "on"
        for x in raw:
            if WAYS.search(FOLLOWED.sub("", x)): sys.exit(f"`{text}`: a way to what is a thread's that this script does not know")
            if kind in ("call", "goes", "jump") and re.fullmatch(r"\d+[bf]", x): sys.exit(f"`{text}`: this script does not know where that goes")
        parsed = [self.operand(x) for x in raw]
        if self.arm and len(parsed) > 1 and isinstance(parsed[-2], Mem): parsed[-2:] = [parsed[-2]._replace(then=parsed[-1] if number(parsed[-1]) is None else number(parsed[-1]))]
        does = (arm64 if self.arm else x86)(op, parsed, raw)
        if self.arm and kind in ("call", "goes") and raw[0].startswith("__aarch64_"):
            what, size = re.match(r"__aarch64_(cas|swp|ld[a-z]+?)([1248])_", raw[0]).groups()
            does = [*swaps(what, "x0", "x1" if what == "cas" else "x0", Mem("x2" if what == "cas" else "x1", None, 0, int(size))), *(("copy", r, (None,)) for r in ("x16", "x17", "x30"))]
        does = does + [("sum", x.base, (x.base, *((None, x.then) if isinstance(x.then, int) else (x.then, None)))) for x in parsed if isinstance(x, Mem) and x.then is not None]
        return Step(None, text, kind, parsed[-1] if kind in ("call", "goes", "jump") else None, does)

    def operand(self, x):
        if m := re.match(r"\*?(?:__imp_([\w.$]+)|([\w.$]+)@GOTPCREL)\(%rip\)", x): # where a function of another library lies
            name = m[1] or self.name(m[2])
            return name if x[0] == "*" else Ask(name, False)
        x = x.lstrip("*")
        if m := re.fullmatch(r"%fs:0|%gs:(?:48|0x30|(88|0x58))|tpidr_el0", x, re.I): return Of(None, LIST if m[1] else "the thread's block", None)
        if m := re.fullmatch(r"(v\d+)\.(?:\d*[bhsdq])(?:\[(\d+)\])?", x): return m[1] + "h" * (m[2] is not None and int(m[2]) * {"b": 1, "h": 2, "s": 4, "d": 8}[x[x.index("[") - 1]] >= 8)
        if m := re.match(r"([\w.$]+)@TLVP", x): return Ask(self.name(m[1]), True)
        if self.arm and (m := re.fullmatch(r"\[(\w+)(?:, ([^\]]*))?\](!?)", x)):
            off, index = number(m[2]) if m[2] else 0, REGISTERS.get(re.match(r"\w*", m[2] or "")[0])
            return Mem(REGISTERS.get(m[1]), None if index == "#0" else index, off, 8, off if m[3] else None)
        if not self.arm and (m := re.fullmatch(r"([^()%]*)\((%\w+)?(?:,(%\w+))?(?:,\d)?\)", x.replace(" ", ""))):
            return Mem(REGISTERS.get(m[2]), REGISTERS.get(m[3]), int(m[1] or "0", 0) if re.fullmatch(r"-?(0x[\da-f]+|\d*)", m[1]) else None, 8)
        return REGISTERS.get(x, x)

    def name(self, n):
        n = n.split("@")[0]
        return n[1:] if self.mac and n.startswith("_") else n

    def whom(self, f, step):
        """Whom this calls, or where it goes for good; `*`: through a pointer."""
        if step.kind in ("call", "jump", "goes") and (f, step.to) not in self.labels:
            name = self.name(step.to) if isinstance(step.to, str) and step.to not in PLACES else "*"
            name = self.same.get(name, name)
            return "__wrap_" + name if name not in self.funcs and "__wrap_" + name in self.funcs else name # as the linker does it

    def after(self, f, n):
        """The steps that may come next."""
        s = self.funcs[f][n]
        there = self.labels.get((f, s.to)) if s.kind in ("jump", "goes") else None
        on = s.kind not in ("goes", "ends", "stops") and not (s.kind == "call" and self.whoms[f][n] in self.never) and n + 1 < len(self.funcs[f])
        return ([n + 1] if on else []) + ([there] if there is not None else [])

    def comes_back(self, f):
        """Whether some way leads out of it."""
        seen, todo = set(), {0}
        while todo:
            seen |= todo
            if any(self.funcs[f][n].kind == "ends" or self.funcs[f][n].kind != "call" and self.whoms[f][n] not in (None, *self.never) for n in todo): return True
            todo = {k for n in todo for k in self.after(f, n)} - seen
        return False

    def sets(self, f, offset, size, told):
        """The lines of the source that write something else than 0 to `roams`, alone, or a constant together with what lies beside it; and those that do so at its place in
        another structure."""
        body, starts, found = self.funcs[f], {0, *(n for (g, _), n in self.labels.items() if g == f)}, (set(), set())
        for k, s in enumerate(body):
            for how, to, of in s.does:
                x = of[0] if of else None
                if how != "copy" or not isinstance(to, Mem) or to.base in (None, self.sp) or to.off is None or not 0 <= (n := offset - to.off) < to.size: continue
                if x in PLACES: # what was put into that register: behind the last label, or else anywhere
                    puts = [p for p in body[max(i for i in starts if i <= k):k] if p.kind == "call" and x in self.lost or any(x == t for _, t, _ in p.does)][-1:] or [p for p in body if any(x == t for _, t, _ in p.does)]
                    values = [SOMETHING if re.search(r"\bL?CPI|\.LC", p.text) else next((of[0] or "$0" for h, t, of in p.does if t == x and h == "copy"), None) for p in puts] or [None]
                else: values = [x or "$0"]
                values = [number(v) for v in values]
                said = told.lines.get(self.source[s.line]) if s.line not in self.unsaid else None
                if to.size == size if None in values else any(v >> 8 * n & 255 for v in values): found[bool(said) and is_elsewhere(said, to.size == size, told.names)].add(self.source[s.line])
        return found

    def asks(self, f, giving):
        """Whether `f` gets an address of the thread's anywhere."""
        return any(w in giving for w in self.whoms[f]) or any(isinstance(x, (Ask, Of)) for s in self.funcs[f] for x in (s.to, *(x for *_, of in s.does for x in of)))


class Walk:
    """Goes every way through a function. `found`: {(line, line of the address, whose it is): what is wrong}. `answers`: (whose address, the register in which it answers with it).
    `lends`: {(another function, where that is given one, whether behind a wait)}. `anywhere`: it calls through a pointer. `given`: where it is given one itself, a register or a place in memory; `whose` is (`given`,) then."""

    def __init__(self, code, known, f, given=None, waited=False):
        self.code, self.of, self.f, self.found, self.answers, self.lends, self.spills, self.anywhere = code, known, f, {}, set(), set(), set(), False
        self.outs, first = code.outs[:known.outs.get(plain(f), 2)], {code.sp: frozenset([At(0, 0)])}
        if given: first[given] = frozenset([Of(0, (given,), "a wait before the call" if waited else None)])
        if isinstance(given, tuple) and given[0] != 0: first[given[0]] = frozenset([At(given[0], 0)])
        states, todo = {(0, first[code.sp]): first}, [(0, first[code.sp])] # what is known before each step, for each place where the stack may end there
        while todo:
            at = todo.pop()
            self.now, self.known = code.funcs[f][at[0]], dict(states[at])
            self.step(code.whoms[f][at[0]])
            for n in code.after(f, at[0]):
                key = n, self.known[code.sp]
                there, new = states.get(key), self.known
                if there is not None: new = {p: there[p] if there.get(p) == new.get(p) else together(there.get(p, NOTHING), new.get(p, NOTHING)) for p in there.keys() | new.keys()}
                if new != there:
                    states[key] = new
                    todo.append(key)

    def tell(self, v, what):
        source = self.code.source
        self.found.setdefault((self.now.line, v.line, v.whose), f"{source[self.now.line]} {what} the address of {v.whose} from {source.get(v.line, 'its caller')}" + (f", behind {v.wait}" if v.wait else "") + f": `{self.now.text}`")

    def use(self, values):
        for v in values:
            if isinstance(v, Of) and v.wait: self.tell(v, "uses")

    def where(self, m):
        """What is known of where that place in memory is."""
        self.use(both := self.known.get(m.base, NOTHING) | (self.known.get(m.index, NOTHING) if m.index else frozenset()))
        at = frozenset(At(v.base, None if v.off is None or m.index or m.off is None else v.off + m.off) if isinstance(v, At) else v for v in both)
        if self.now.spill: self.spills |= at
        return at

    def lies(self):
        """What lies in memory where a pointer may lead."""
        return [(p, v) for p, v in self.known.items() if isinstance(p, tuple) and p not in self.spills]

    def there(self, at):
        """What lies at that place, or if nobody knows where that is, at each place of what it is in: of the stack only what is this function's."""
        if at.off is None: return [v for p, v in self.lies() if p[0] == at.base and (p[0] != 0 or p[1] < 0)]
        return [self.known.get(at, NOTHING)] + [self.known[p] for p in [(at.base, None)] if p in self.known] # and what lies somewhere there

    def value(self, x):
        if isinstance(x, str) or x is None: return self.known.get(x, NOTHING)
        if isinstance(x, Ask): return frozenset([x])
        if isinstance(x, Of): return frozenset([x._replace(line=self.now.line)])
        found = [NOTHING]
        for v in self.where(x):
            if isinstance(v, At): found += self.there(v)
            elif isinstance(v, Ask): found.append(frozenset([v]))
            elif v and v.whose == LIST: found.append(frozenset([v._replace(line=self.now.line, whose="the thread's variables")]))
        return found[1] if len(found) == 2 else together(*found)

    def put(self, x, values):
        if x == "#0": return
        if x in PLACES:
            if x == self.code.sp and (len(values) > 1 or not isinstance(at := next(iter(values)), At) or at.off is None): values = frozenset([At(self.now.line, 0)])
            if values == NOTHING: self.known.pop(x, None)
            else: self.known[x] = values
            return
        at = self.where(x) if isinstance(x, Mem) else NOTHING
        ours = all(isinstance(v, At) and v.off is not None and isinstance(v.base, int) for v in at)
        for v in values: # which thread it is may be written down
            if isinstance(v, Of) and (v.wait or not ours and v.whose != "pthread_self"): self.tell(v, "puts away" if ours else "puts where it is not followed")
        if len(at) == 1 and isinstance(one := next(iter(at)), At) and one.off is not None:
            self.known.pop(one, None)
            if values != NOTHING: self.known[one] = values
        else:
            for one in at:
                if isinstance(one, At) and one.off is not None: self.known[one] = together(self.known.get(one, NOTHING), values)

    def step(self, whom):
        """What this step does to `known`."""
        for how, to, of in self.now.does:
            if how == "sum":
                base, index, off = of
                values = self.value(base)
                values = together([v._replace(off=v.off + off) if isinstance(v, At) and v.off is not None else v for v in values]) if index is None and off is not None else somewhere(together(values, self.value(index)))
            else:
                values = [self.value(x) for x in of]
                if how in ("look", "mix"): [self.use(v) for v in values]
                values = values[0] if how == "copy" else somewhere(together(*values)) if how == "mix" else together(*values)
            if to: self.put(to, values)
        for t in MEANWHILE: self.known.pop(t, None)
        if whom and not is_quiet(whom): self.call(whom)
        elif self.now.kind == "ends" or whom and self.now.kind == "goes": self.give({r: self.known.get(r, NOTHING) for r in self.outs})

    def give(self, answers):
        for r, values in answers.items():
            self.use(values)
            self.answers |= {(v.whose, r) for v in values if isinstance(v, Of)}

    def lent(self, back):
        """The addresses that a function gets: (where it finds it, the address). In a register, on the stack, or in memory that one of these leads to (None: somewhere there)."""
        (top,), places = self.known[self.code.sp], self.lies()
        stack = [((0, p[1] - top.off + (8 if back and not self.code.arm else 0)), values) for p, values in places if p[0] == top.base and p[1] >= top.off and (p[0] != 0 or p[1] < 0 or not back)]
        for place, values in [*((r, self.known.get(r, ())) for r in self.code.given), *stack]:
            for v in values:
                if isinstance(v, Of): yield place, v
                elif isinstance(v, At): yield from (((place, None if None in (p[1], v.off) else p[1] - v.off), x) for p, there in places if p[0] == v.base for x in there if isinstance(x, Of))

    def call(self, whom):
        """It calls that one, or goes there for good."""
        code, known, of, line, back = self.code, self.known, self.of, self.now.line, self.now.kind == "call"
        ask = next((v for v in self.value(self.now.to) if isinstance(v, Ask)), None)
        if ask: whom = ask.name
        elif whom == "*": self.anywhere = True
        waits = f"{'a call through a pointer' if whom == '*' else whom} at {code.source[line]}" if whom in of.waits[self.f] else None
        answers = {r: {Of(line, whom, None)} if (whom, r) in of.giving else set() for r in code.outs}
        if ask and ask.own: answers[code.outs[0]] = {Of(line, whom, None)}
        else:
            for place, v in self.lent(back):
                one = whom, place, bool(v.wait)
                self.lends.add(one)
                if one in of.keeps: self.tell(v, "gives to one that puts it away or uses it behind a wait")
                elif v.wait and (isinstance(place, str) or whom not in code.funcs and place[0] in PLACES and (place[1] or 0) >= 0): self.tell(v, "gives away")
                for r in code.outs:
                    if (*one, r) in of.passes: answers[r].add(v._replace(wait=v.wait or waits))
            if whom in COPIES: self.put(Mem(code.given[0], None, None, 8), self.value(Mem(code.given[1], None, None, 8)))
        if not back: return self.give({r: answers[r] for r in self.outs})
        if not (ask and ask.own): # that one leaves all other registers as they are
            for p in code.changes.get(whom, code.lost) & known.keys(): del known[p]
        if waits:
            for p, values in known.items():
                if any(isinstance(v, Of) and not v.wait for v in values): known[p] = together([v._replace(wait=waits) if isinstance(v, Of) and not v.wait else v for v in values])
        for r, values in answers.items():
            if values: known[r] = together(values)


def is_hook(told, at):
    """Whether what that line calls through a pointer is what a test wants done there, by `f = atomic_load(&g_gap)` a few lines further up."""
    file, _, no = at.rpartition(":")
    near = " ".join(told.lines.get(f"{file}:{k}", "") for k in range(int(no) - 6, int(no) + 1))
    return any(re.search(rf"\b{f}\(", told.lines.get(at, "")) for f in re.findall(r"\*(\w+)\)?[^=;]* = [^;]*&\(?g_\w+", near))


def those_that_wait(code, offset, size, told, every):
    """For each function: behind whom its task may be at another thread, of those that it calls. With `every`: behind all that switch.
    `offset`, `size`: where `roams` is."""
    moves = {at for at, line in told.lines.items() if re.search(r"\broams *([-+|&^]?=(?!=)|\+\+|--)(?! *0 *[;,)}])", line)} # those that let a task move
    calls = {f: {*whoms} - {None} for f, whoms in code.whoms.items()}

    def and_their_callers(some):
        while more := {f for f in calls if f not in some and plain(f) not in STAY and calls[f] & some}: some = some | more
        return some
    nobody = Known(collections.defaultdict(set), set(), set(), set(), {})
    theirs = {f for f in calls if calls[f] & THEIRS and plain(f) not in STILL and (calls[f] & THEIRS != {"*"} or Walk(code, nobody, f).anywhere)}
    switches = and_their_callers({f for f in calls if "fiber_jump" in f} | theirs)
    writes = {f: code.sets(f, offset, size, told) for f in calls}
    hooks = {at for at in moves.union(*(x for x, _ in writes.values())) if "pion_aio_test_" in told.lines.get(told.homes.get(at), "")} # in a `fiber` of a test's own, which no thread ever runs
    moves -= hooks
    sets, others = ({f: x[k] - hooks for f, x in writes.items()} for k in (0, 1))
    lets = {f: calls[f] & switches for f in calls if (plain(f) in RUNS or sets[f]) and calls[f] & switches}
    for f, body in code.funcs.items(): # those of them that became a part of this one
        here = (all_here := {code.source[s.line] for s in body}) & moves
        if sets[f] != here or here and f not in lets: sys.exit(f"{f}, {min(sets[f] ^ here or here)}: that may let a task move, but this script does not see how, by {offset} in a `fiber`. Is it behind the code?")
        # GCC makes one step of two that are alike on two ways, and leaves it the line of either: then one that lets a task move is missing in a function that has more of what stands round it
        if others[f] and (gone := {at for at in moves - here if told.homes[at] in {told.homes.get(x) for x in all_here}}):
            sys.exit(f"{f}: {min(gone)} lets a task move and does not stand there. Is it one step with {min(others[f])}?")
    lost = moves - set().union(*sets.values())
    if lost or not moves: sys.exit(f"{len(moves)} lines of the source let a task move, and nothing in the code comes from {sorted(lost) or 'any'}: is this script behind the code?")
    behind, todo = dict(lets), list(lets)
    while todo: # and those that do the switch for it
        for g in behind[todo.pop()] - behind.keys():
            behind[g] = calls[g] & switches
            todo.append(g)
    moved = switches if every else and_their_callers(set(lets) | theirs)
    return {f: calls[f] & (moved | behind.get(f, set()) | (THEIRS if f in theirs else set())) for f in calls}


def look_through(text, source):
    """All uses in what a compiler wrote, each as (function, line in the source, whose address it is, what is wrong), and how many functions wait. `source`: what it was made of."""
    code, told = Code(text), told_by(source)
    if "pion_aio_test_gap(" in source: # what a test wants done in the middle of a call comes back at its thread
        for f, whoms in code.whoms.items(): whoms[:] = ["a hook" if w == "*" and is_hook(told, code.source[s.line]) else w for w, s in zip(whoms, code.funcs[f])]
    offset, size = map(int, re.search(r"pion_aio_roams\"?:\s*\.(?:long|word)\s+(\d+).*\s+\.(?:long|word)\s+(\d+)", text).groups())
    waits = those_that_wait(code, offset, size, told, "helm_takes(" in source)
    known = Known(waits, {(f, code.outs[0]) for f in ANSWERS}, set(), {(f, code.given[0], w, code.outs[0]) for f in SAME for w in (False, True)}, told.answers)
    walks, todo = {}, [(f, None, False) for f in code.funcs if code.asks(f, ANSWERS)]
    while todo:
        at = f, given, waited = todo.pop()
        w = walks[at] = Walk(code, known, f, given, waited)
        if len(walks) > 9999: sys.exit(f"{f}, {given}: this goes on without an end")
        todo += [x for x in w.lends if x[0] in code.funcs and x not in walks]
        if not given:
            if new := {(f, r) for _, r in w.answers} - known.giving:
                known.giving.update(new)
                todo += [(g, None, False) for g, whoms in code.whoms.items() if f in whoms]
            continue
        for some, one in [(known.keeps, at)] * any(whose == (given,) for *_, whose in w.found) + [(known.passes, (*at, r)) for whose, r in w.answers if whose == (given,)]:
            if one not in some:
                some.add(one)
                todo += [x for x, other in walks.items() if at in other.lends]
    return [(f, code.source[line], whose, what) for f, given, _ in sorted(walks, key=str) if not given for (line, _, whose), what in sorted(walks[f, None, False].found.items())], sum(bool(w) for f, w in waits.items() if plain(f) not in ITS_OWN)


def look_at(compiler, out):
    """`look_through` what this compiler makes of the library."""
    source, asm = os.path.join(out, compiler + ".c"), os.path.join(out, compiler + ".s")
    with open(source, "w") as c: c.write(START + BROKEN)
    knows = compiler.startswith("gcc-linux-arm64") and not subprocess.run([*COMPILERS[compiler], *SINGLE, "-E", "-x", "c", os.devnull], capture_output=True).returncode
    for more in (["-S", "-o", asm], ["-E", "-o", asm + ".c"]):
        r = subprocess.run([*COMPILERS[compiler], *FLAGS, *SINGLE * knows, "-I", HERE, *more, source], capture_output=True, text=True)
        if r.returncode: sys.exit(f"{compiler} does not compile it:\n{r.stderr[-2000:]}")
    return look_through(*(open(name, encoding="utf-8", errors="replace").read() for name in (asm, asm + ".c")))


def main(args):
    names = args or list(COMPILERS)
    missing = [n for n in names if n not in COMPILERS or not shutil.which(COMPILERS[n][0])]
    if missing: sys.exit(f"no such compiler here: {', '.join(missing)}")
    if bare := [n for n, why in (*KNOWN.items(), *STAY.items(), *STILL.items()) if len(why.split()) < 4]: sys.exit(f"without a reason: {', '.join(bare)}")
    broken, failed = {f for f in ITS_OWN if f.startswith("broken_")}, False
    with tempfile.TemporaryDirectory() as out, concurrent.futures.ProcessPoolExecutor(os.cpu_count()) as pool:
        for n, job in [(n, pool.submit(look_at, n, out)) for n in names]:
            try: uses, many = job.result()
            except SystemExit as e: sys.exit(f"{n}: {e}")
            known = collections.Counter(plain(f) for f, _, whose, _ in uses if plain(f) in KNOWN and whose not in ERRNO)
            bad = [f"  {f}, {what}" for f, _, whose, what in uses if (plain(f) not in ITS_OWN or plain(f).startswith("right_")) and (whose in ERRNO or plain(f) not in known)]
            missed = broken - {plain(f) for f, _, whose, _ in uses if whose in ERRNO or "errno" not in f} - (ATOMIC if n == TOLD else set())
            failed |= bool(bad or missed)
            print(f"{n}: {many} functions wait, {len(bad)} uses that must not be" + "".join(f"; known: {k} in {f}" for f, k in known.items()), *bad, sep="\n")
            if missed: print(f"  NOT found: {', '.join(sorted(missed))}")
    sys.exit(failed)


if __name__ == "__main__": main(sys.argv[1:])
