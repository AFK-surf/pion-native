#!/usr/bin/env python3
"""Every order in which the threads of `pion_aio_cores.h` can hand over who looks after tasks that have not begun, and after
those that were woken: in the ring of the thread that woke them, in its hand, or where they waited.

What is to hold: there is no state in which nobody is on the way to do something, a task lies at a thread that computes, and
another thread that may run it sleeps for good, or could be hired and is not. A guest that looks for tasks of its own counts
for these alone, and whoever looks and leaves a task where it lies, since that thread gets on (`seat_look`), looks again. The
backstop (idle threads look again after 5 ms while anything lies there) is left out here: it must not be needed. Two things
may wait for a thread that computes, and do so without any of this, too: what the kernel tells of, and a task that was given
to a thread and has not begun there.

A thread that runs may at any time start a task, put one that it woke into its ring or keep it in its hand, compute for ever
(it makes no step), or wait, and a guest may be done and leave. Or its task gives its turn, and the first one of its ring stands in
line before it from then on (`line_begins`). Nobody else gets at that one, so whoever goes on before it must not compute for ever.
Nothing here knows how long a turn takes: that this is done only while turns are short is taken for granted. One that sleeps may at
any time go on because something came for one of its own tasks. One step is one access to what the threads share; what is under a
seat's `mu` is one step, the Io's lock is a lock. All accesses that matter are seq_cst in C, so one order of all steps is right.
That a task is taken out of a hand (`soon_rob`) is one step here, too: `test_woken_robbed` is for how. And a thread here is whoever
goes on with its tasks: that another one may take over from one that computes is what `pion_aio_held_model.py` is for.

A thread without a seat (`X0`, `X1`), as who opened a group is where `Auto` took `Fibers`, only starts tasks (`group_home`). It puts
them at the first thread that was hired, which may sleep just then, or hires that one.

  pion_aio_cores_model.py                 all setups, and each fix taken back in turn, which has to be found
  pion_aio_cores_model.py -s              without the biggest setups
  pion_aio_cores_model.py <setup> [fix]   one of them, with the shortest way to what is wrong, and no limit for its memory

With PyPy, which is several times as fast as CPython here, all of it takes an hour and a half, `-s` up to ten minutes. As many run at
a time as there is memory for, four at most, and none gets more than `MODEL_GB` (8), but on a Mac, which knows no such limit. One
that had too little is INCOMPLETE and counts as a failure, since nobody knows what is in the states that it has not seen. So a setup
has to be small enough to be gone through. `three`, which is `one` with a third task, takes more than a day of processor time,
and some of its parts 13 GB. So it runs only when it is named, in 56 parts: each has three given tasks (who starts it, and for
which guest), and any three are one part.

`new+` and `held+` run only when they are named as well: both have many 10^8 states, and nobody has gone through all of either.
`new` and `held` are what is left of them. `new` has no guest. In `held` two threads compute from the beginning to the end, one of
them keeps a woken one, and a task for the second guest lies there. So neither has a guest, a task that is started and a woken one
that somebody begins to keep, all in one. `meet0` and `meet1` do, but with one other thread only: how these three meet where two or
three others are there is looked at only in the two that have to be named.

Where `wakes` is given so many are put into a ring; which guest they are for makes no difference, since a guest takes none
while there is another one. Whoever looked in vain may look a few times more (`STAYS_FOR`), and does so only while somebody
runs: here it may do so any number of times, and always. So may one that looks for tasks that have not begun, which in C is
only who just had such a one, or was called and came too late, for some us (`lingers`), and here anybody.
"""
import itertools, os, sys, time
from array import array
from collections import deque

# setup: Ios as (hired at the start, most hired); guests as the Ios each has a group in; tasks that may be started; those that
# may be woken; the guests that may leave; and how many threads without a seat start tasks, too. `busy`: threads that compute from
# the beginning to the end; `keeps`: who has one in its hand by then; `lies`: what was started by then, as (at which seat, for which)
SETUPS = {
    'one':   dict(ios=[(2, 2)], guests=[(0,), (0,)], tasks=2),
    'three': dict(ios=[(2, 2)], guests=[(0,), (0,)], tasks=3), # in parts
    'hire1': dict(ios=[(0, 1)], guests=[(0,), (0,)], tasks=3),
    'hire2': dict(ios=[(0, 2)], guests=[(0,), (0,)], tasks=2),
    'grow':  dict(ios=[(1, 2)], guests=[(0,)], tasks=3),
    'four':  dict(ios=[(1, 1)], guests=[(0,), (0,)], tasks=4),
    'two':   dict(ios=[(1, 1), (0, 0)], guests=[(0, 1), (1,)], tasks=3),
    # here each task has one who starts it, as (the seat, for which seat): the hired one of the first Io for the guest that is
    # in both, the other guest for itself, and the hired one of the second Io for the first guest again
    'apart': dict(ios=[(1, 1), (1, 1)], guests=[(0, 1), (0,)], tasks=[(0, 2), (4, 4), (1, 3)]),
    'both':  dict(ios=[(0, 0), (0, 0)], guests=[(0, 1), (0, 1)], tasks=3),
    'woken': dict(ios=[(1, 1)], guests=[(0,)], tasks=1, wakes=2),
    'rings': dict(ios=[(2, 2)], guests=[(0,)], tasks=0, wakes=3),
    'mixed': dict(ios=[(2, 2)], guests=[(0,), (0,)], tasks=1, wakes=1), # a guest looks for its own, and may not take a woken one
    'left':  dict(ios=[(1, 1)], guests=[(0,), (0,)], tasks=0, wakes=1, leaves=[1]),
    # and these with the thread that watches; `acts`: what becomes of a woken one
    'hand':  dict(ios=[(1, 1)], guests=[(0,)], tasks=0, wakes=2, acts=['keeps']),
    'new':   dict(ios=[(0, 2)], guests=[], tasks=1, wakes=1, acts=['keeps'], out=1), # started from outside, and nobody is hired yet
    'may':   dict(ios=[(1, 1)], guests=[(0,), (0,)], tasks=0, wakes=1, acts=['keeps']),
    'home':  dict(ios=[(1, 1)], guests=[(0,)], tasks=0, wakes=2, acts=['leaves']),
    # H0 keeps one, and one for the second guest lies at its seat: that one so looks on, and may not take what H0 keeps
    'held':  dict(ios=[(2, 2)], guests=[(0,), (0,)], tasks=0, acts=['keeps'], busy=[0, 2], keeps=[0], lies=[(0, 3)]),
    'leads': dict(ios=[(1, 1)], guests=[(0,)], tasks=0, wakes=1, acts=['leads']), # the one that sends for all others next
    # here nobody sleeps who may take what was woken, and one more can be hired. The last one with the thread that watches
    'lack0': dict(ios=[(0, 1)], guests=[(0,)], tasks=0, wakes=2),
    'lack':  dict(ios=[(1, 2)], guests=[(0,)], tasks=0, wakes=2),
    'lack2': dict(ios=[(1, 2)], guests=[(0,), (0,)], tasks=1, wakes=1),
    'late':  dict(ios=[(0, 1)], guests=[(0,), (0,)], tasks=0, wakes=1, acts=['keeps']),
    # and these without a guest, started from outside
    'out1':  dict(ios=[(0, 1)], guests=[], tasks=4, out=1),
    'out2':  dict(ios=[(0, 2)], guests=[], tasks=2, out=2),
    'out3':  dict(ios=[(1, 2)], guests=[], tasks=2, wakes=1, out=1),
    # and here all others have more to do than one that sleeps, so none of them takes what lies at its seat
    'more':  dict(ios=[(2, 2)], guests=[], tasks=2, out=1, more=1),
    # and here one that gives a task away sends all that lie at its seat, or some of them, along (`fresh_share`)
    'sent':  dict(ios=[(2, 2)], guests=[(0,)], tasks=2, sends=1),
    # with the thread that watches again: a guest, a task that is started and a woken one that is kept, all in one. In the first one the
    # other thread has to be hired, in the second it is there
    'meet0': dict(ios=[(0, 1)], guests=[(0,)], tasks=1, wakes=1, acts=['keeps']),
    'meet1': dict(ios=[(1, 1)], guests=[(0,)], tasks=1, wakes=1, acts=['keeps']),
    # and with more threads: what `new` and `held` are a part of
    'new+':  dict(ios=[(1, 2)], guests=[(0,)], tasks=1, wakes=1, acts=['keeps']),
    'held+': dict(ios=[(2, 2)], guests=[(0,), (0,)], tasks=[(0, 3)], wakes=1, acts=['keeps']),
}
# each is one thing the code does; without it the model has to find a state that must not be: in the setup named here
FIXES = {
    'recheck':  ('hire1', 'who stops looking looks once more what lies there, and calls another one'),
    'now':      ('apart', 'it does that at once, not before it sleeps: another of its Ios may have something for it first'),
    'busy':     ('grow',  'the same, when it stops because it has something to do'),
    'default':  ('hire1', 'a task goes to an idle thread that may run it, never by default to the one that looks'),
    'behind':   ('four',  'a guest finds its own task behind those of others'),
    'found':    ('hire1', 'it says that somebody looks once it has found one, not while it still searches'),
    'refused':  ('hire2', 'who hires calls again if somebody else wanted a thread meanwhile'),
    'hire':     ('grow',  'a thread that was not hired yet counts as one that sleeps'),
    'more':     ('lack',  'and one is hired for what was woken, too'),
    'helper':   ('lack2', 'the same by a guest that may not take it, and looks on for a task of its own'),
    'calls':    ('woken', 'whoever puts a woken one into its ring calls an idle thread if nobody looks'),
    'laid':     ('woken', 'whoever has nothing to do looks at once if one was put there'),
    'stops':    ('woken', 'who stops looking asks what was woken, too'),
    'leaves':   ('rings', 'the same, when it stops because it has something to do'),
    'lost':     ('new',   'who calls one that has something to do again looks for another one: what was started meanwhile was left to that one'),
    'first':    ('woken', 'that something lies there is forgotten before the rings are looked through, not after that'),
    'rest':     ('rings', 'and said again if anything is left'),
    'own':      ('mixed', 'only who may take it forgets it'),
    'pass':     ('mixed', 'a guest that may not take it, and looks on for a task of its own, has an idle thread look that may'),
    'has':      ('mixed', 'it stops only once it has got hold of that one, which may just have found something to do'),
    'hidden':   ('held',  'it has one look though it knows of nothing that was woken: what lies in a hand shows nowhere'),
    'last':     ('left',  'who leaves calls the only guest that is left, since that one may take it from now on'),
    'watch':    ('hand',  'when nobody looks the thread that watches sees what somebody keeps in its hand, and calls one'),
    'forgets':  ('hand',  'it forgets that somebody runs before it looks who does, not after that'),
    'says':     ('hand',  'who has something to do again tells it so'),
    'new':      ('new',   'and so does a thread that was just hired'),
    'find':     ('hand',  'whom it calls looks once, however often that was in vain before'),
    'kept':     ('late',  'it hires one if nobody sleeps who may take it'),
    'for it':   ('late',  'a guest that may not does not count as such a one'),
    'may':      ('may',   'who may not take what was woken does not look for it: whoever may could not meanwhile'),
    'turn':     ('hand',  'what lies in its ring stays there until its turn has come, while the thread goes on with others that stand in line'),
    'short':    ('hand',  'one of these stands in line only while whoever goes on before it is soon through'),
    'rests':    ('home',  'a woken one is left at its thread only if that has nothing to do'),
    'at once':  ('home',  'whoever leaves it there finds that out and does it in one go, with that thread\'s `mu`'),
    'after':    ('home',  'who has something to do again says so, and then looks what was left there'),
    'in line':  ('home',  'who slept goes on with the one that stands in line, not with one of its ring: others get at that meanwhile, and at nobody in line'),
    'own seat': ('out1',  'who sleeps is called for what lies at its own seat, too: a thread without one puts it there'),
    'outside':  ('out2',  'who hires the first one calls again as well: its own task may be refused behind that'),
    'counts':   ('sent',  'what is on its way to another seat counts where it lay until it lies there: nobody gets at it meanwhile'),
    'least':    ('hire1', 'of those that sleep it calls one that it found, though it goes through all of them for the one with the least to do'),
    'itself':   ('more',  'whoever looks may give a task to the very thread at whose seat it lies: that one may sleep, with less to do than any other'),
}
BIG = {'one', 'hire2', 'lack2', 'mixed', 'apart', 'new', 'may', 'late'}
PARTS = {'three': list(itertools.combinations_with_replacement([(0, 2), (0, 3), (1, 2), (1, 3), (2, 2), (3, 3)], 3))}
NAMED = {'three', 'new+', 'held+'} # these run only when they are named

SENT = 64 # a task that lies nowhere just now, but is counted at this seat still: its root and so much
class Hashes:
    """Hashes of 64 bits, 10 to 20 bytes for each: a `set` takes several times that. The odds that
    two states share one are 1 in 300,000 for 10 million states, and 1 in 190 for the 440 million of `one`."""
    def __init__(self): self.n, self.at = 0, array('q', [0]) * (1 << 16)
    def add(self, h): # whether it is a new one
        at = self.at; last = len(at) - 1
        h = h or 1 # 0 is a free place
        i = h & last
        while at[i]:
            if at[i] == h: return False
            i = i + 1 & last
        at[i] = h; self.n += 1
        if self.n * 6 > last * 5: # `one` fills 82 % of 4 GB: at four in five it would go on in 8 GB, and need 12 to get there
            self.n, self.at = 0, array('q', [0]) * (2 * len(at))
            for h in at:
                if h: self.add(h)
        return True

class Model:
    def __init__(self, ios, guests, tasks, wakes=0, leaves=(), acts=(), out=0, more=0, sends=0, busy=(), keeps=(), lies=(), off=()):
        self.on = {k: k not in off for k in FIXES}
        self.stays = wakes > 0 or bool(keeps) # who looks in vain may do so again: only then, or there would be ten times as many states
        self.leaves = leaves   # these guests may
        self.acts = acts       # with these there is a watch
        self.more = more       # whoever sleeps has less to do than all others
        self.sends = sends     # whoever gives one away sends others along
        self.busy = busy
        self.only = tasks if isinstance(tasks, list) else None # then `left` has a bit for each
        if self.only: tasks = (1 << len(tasks)) - 1
        self.nio = len(ios)
        self.seats = []   # (io, thread, hired)
        self.threads = [] # seats of each thread
        self.most = [m for _, m in ios]
        for k, (_, most) in enumerate(ios):
            for _ in range(most):
                self.threads.append([len(self.seats)]); self.seats.append((k, len(self.threads) - 1, 1))
        self.nh = len(self.threads)
        for g in guests:
            self.threads.append([])
            for k in g:
                self.threads[-1].append(len(self.seats)); self.seats.append((k, len(self.threads) - 1, 0))
        self.out = len(self.threads) # from here on they have no seat
        self.threads += [[] for _ in range(out)]
        self.w = len(self.threads) # the one that watches: it is there only while it hires
        if acts: self.threads.append([])
        self.of_io = [[i for i, s in enumerate(self.seats) if s[0] == k] for k in range(self.nio)]
        # seat: idle, on the list, tuple of roots that lie there, how many in the ring, one in the hand, seen there by whoever
        # looks. io: lock, watched, nfresh, nidle, hiring, nhired, laid, guests
        # thread: pc, poked, posted, ready (2: it has not begun, 3: see `line_begins`, 4: only without 'in line'), rests, find, how many were left there
        S = []
        T = []
        left = [n for n, _ in ios]
        for i, (k, t, hired) in enumerate(self.seats):
            there = 1
            if hired:
                there = left[k] > 0; left[k] -= there
            S.append((0, int(there), tuple(r for v, r in lies if v == i), 0, int(i in keeps), 0))
        # the list of each Io, who came last in front: those that are hired later, the guests, and those that were hired before
        self.line = [sorted(vs, key=lambda v: (1 if not self.seats[v][2] else 2 * S[v][1], -v)) for vs in self.of_io]
        for t, own in enumerate(self.threads):
            there = S[own[0]][1] if own else t < self.w
            T.append((('run',) if there else ('none',), 0, 0, 0, 0, 0, 0))
        I = tuple((-1, 0, len(lies), most - n if self.on['hire'] else 0, 0, n, 0, sum(k in g for g in guests)) for k, (n, most) in enumerate(ios))
        # the watch: whether it has to look, pc, somebody runs, somebody keeps one, for each thread whether it had one at the last
        # look and did not switch since then, and how many looks nobody else did anything
        self.first = (tuple(S), I, tuple(T), (tasks, wakes), (1, 0, 0, 0, (0,) * self.out, 0) if acts else ())

    def may_run(self, seat, root): return self.seats[seat][2] or root == seat
    def lies_for(self, S, v, x):
        q = S[v][2]
        if self.sends: q = [r for r in q if r < SENT]
        if not q: return False
        if self.on['behind']: return any(self.may_run(x, r) for r in q)
        return self.may_run(x, q[0])
    def takes(self, I, w): return self.seats[w][2] or I[self.seats[w][0]][7] == 1 # `takes_woken`
    def rings(self, S, I, w): # `woken_sees`
        k = self.seats[w][0]
        return I[k][6] and self.takes(I, w) and any(v != w and S[v][3] for v in self.of_io[k])
    def sees(self, S, I, w):
        if self.sends and self.on['counts'] and any(r >= SENT and self.may_run(w, r - SENT) for v in self.of_io[self.seats[w][0]] for r in S[v][2]): return True
        return self.rings(S, I, w) or any((v != w or self.on['own seat']) and S[v][1] and self.lies_for(S, v, w) for v in self.of_io[self.seats[w][0]])
    def takers(self, S, v): # `seat_look`: who may be given what lies at seat `v`. That a thread with more to do takes one all the same after `STUCK_FOR` is left out
        return [x for x in self.of_io[self.seats[v][0]] if S[x][0] and S[x][1] and self.lies_for(S, v, x) and
                (self.on['itself'] if x == v else not (self.more and S[v][0]))]
    def hires(self, I, T, k): return next(x for x in range(self.nh) if self.seats[self.threads[x][0]][0] == k and T[x][0] == ('none',))
    def outside(self): return self.out < self.w
    def begins(self, S, t): return (self.outside() or self.sends) and any(S[v][2] for v in self.threads[t]) # `fresh_here`

    def next(self, st):
        """(what happens, state) for each step any thread can do."""
        out = []
        for t in range(len(self.threads)):
            for what, s in self.steps(st, t): out.append((f'{self.name(t)} {what}', s))
        if self.acts: out += self.watch(st)
        return out
    def still(self, S, I, T): # nobody does anything any more, but compute, or look again and leave what lies in a hand there
        return all(x[0][0] == 'none' or (x[0][0] == 'run' and x[3] != 3) or (x[0][0] == 'ask' and not x[1] and not (x[0][1] and any(self.gets_held(S, I, w) for w in own))) for x, own in zip(T, self.threads))
    def watch(self, st): # `soon_seen`, by the thread that watches
        S, I, T, left, (brisk, pc, runs, kept, held, looks) = st
        n = self.out # a thread without a seat has nothing that it looks at
        def go(what, pc, I=I, T=T, brisk=brisk, runs=runs, kept=kept, held=held, looks=looks):
            return [('W ' + what, (S, I, T, left, (brisk, pc, runs, kept, held, looks)))]
        if T[self.w][0] != ('none',): return [] # it hires, see `step`
        if pc == 0:
            if not brisk or looks > 2 or not self.on['watch']: return []
            return go('looks', 1, brisk=0 if self.on['forgets'] else 1, looks=looks + self.still(S, I, T))
        if pc <= n:
            t = pc - 1
            if T[t][0][0] == 'none' or not S[self.threads[t][0]][1] or T[t][4]: return go('.', pc + 1, held=held[:t] + (0,) + held[t + 1:])
            has = int(any(S[v][4] for v in self.threads[t]))
            return go(f'sees that {self.name(t)} runs' + ' and has one in its hand' * has, pc + 1, runs=1, kept=int(kept or has and held[t]), held=held[:t] + (has,) + held[t + 1:])
        if pc == n + 1: return go('will look again' if runs else 'need not look again', n + 2 if kept else 0, brisk=1 if runs else brisk if self.on['forgets'] else 0, runs=0, kept=0)
        t = pc - n - 2
        if t == n: # `seat_kept`: here all is one Io's
            if not self.on['kept']: return go('has told them', 0)
            if I[0][0] >= 0: return []
            may = [v for v in self.of_io[0] if S[v][0] and (self.takes(I, v) or not self.on['for it'])]
            if may or I[0][5] >= self.most[0]: return go('sees that one sleeps, or that there will be no more', 0)
            io = lambda i, x: (I[0][:i] + (x,) + I[0][i + 1:],) + I[1:]
            if I[0][4]: return go('sees that one is on its way', 0, I=io(4, 2))
            new = self.hires(I, T, 0)
            T = list(T); T[new] = (('born', 0), 0, 0, 0, 0, 0, 0); T[self.w] = (('hired', new, 0, 0, ('none',)), 0, 0, 0, 0, 0, 0)
            return go(f'hires {self.name(new)}', 0, I=io(4, 1), T=tuple(T), looks=0)
        if not T[t][4]: return go('.', pc + 1)
        x = T[t]
        return go(f'calls {self.name(t)}', pc + 1, T=T[:t] + ((x[0], 1, x[2], x[3], x[4], 1, x[6]),) + T[t + 1:])
    ALONE = {'locks', 'has nothing to do', 'goes on', 'sleeps', 'sleeps a little', 'runs'}
    def steps(self, st, t):
        """`step`, but what only this thread can tell is one with what it does next. Taking the lock is such a step too:
        whatever others can do between that and the next one, they can as well do before it."""
        for what, s in self.step(st, t):
            while what in self.ALONE or (what == '.' and s[2][t][0][0] == 'begin'):
                if s[2][t][0][0] in ('run', 'ask'): break
                more = self.step(s, t)
                if len(more) != 1: break
                what, s = more[0]
            if what == 'locks': yield from self.step(s, t)
            else: yield what, s
    def name(self, t): return ('H%d' % t) if t < self.nh else 'G%d' % (t - self.nh) if t < self.out else 'X%d' % (t - self.out) if t < self.w else 'W'

    def step(self, st, t):
        S, I, T, (left, wakes), W = st
        pc, poked, posted, ready, rests, find, home = T[t]
        own = self.threads[t]
        op = pc[0]
        S_, I_, T_ = list(S), list(I), list(T)
        if W and (op == 'run' or (op == 'ask' and not poked)): W = W[:5] + (0,) # it does something by itself
        def go(pc, **kw):
            _, a, b, c, d, e, f = was = T_[t]
            T_[t] = (pc, kw.get('poked', a), kw.get('posted', b), kw.get('ready', c), kw.get('rests', d), kw.get('find', e), kw.get('home', f))
            r = (tuple(S_), tuple(I_), tuple(T_), (kw.get('left', left), kw.get('wakes', wakes)), kw.get('W', W))
            T_[t] = was # what it does instead begins there, too
            return r
        def io(k, i, x): v = list(I_[k]); v[i] = x; I_[k] = tuple(v)
        def seat(v, i, x): z = list(S_[v]); z[i] = x; S_[v] = tuple(z)
        LOCK, WATCHED, NFRESH, NIDLE, HIRING, NHIRED, LAID, GUESTS = range(8)
        IDLE, LISTED, LIE, RING, HAND, NOTED = range(6)
        def lock(k, then):
            if I[k][LOCK] >= 0: return []
            io(k, LOCK, t); return [('locks', go(then))]
        def take(v, x):
            q = list(S_[v][LIE])
            for i, r in enumerate(q):
                if r >= SENT: continue # it is not there any more
                if self.may_run(x, r):
                    del q[i]; seat(v, LIE, tuple(q)); return True
                if not self.on['behind']: return False
            return False
        def give(x):
            o = self.seats[x][1]
            p, a, b, c, *more = T_[o]
            T_[o] = (p, a, b, 1, *more) if o == t else (p, 1, 1, c, *more)

        if op == 'none' or op == 'run' and t in self.busy: return []
        if op == 'run' and t >= self.out: return [('wants to start one', go(('outside', 0), left=left - 1))] if left else []
        if op == 'outside': # `group_home`, then `fresh_add`
            k, v = 0, self.of_io[0][0]
            if pc[1] == 0: return lock(k, ('outside', 1)) if I[k][NHIRED] or not I[k][HIRING] else []
            if pc[1] == 1 and I[k][NHIRED]: io(k, LOCK, -1); return [('knows where to', go(('outside', 2)))]
            if pc[1] == 1:
                io(k, HIRING, 1); io(k, LOCK, -1); T_[0] = (('born', 0), 0, 0, 0, 0, 0, 0)
                return [('hires H0', go(('hired', 0, k, 0, ('outside', 2))))]
            no = ('is refused', go(('run',)))
            S_, I_, T_ = list(S), list(I), list(T)
            seat(v, LIE, S[v][LIE] + (v,)); return [no, (f'starts one at seat {v}', go(('add', v, 0, len(S[v][LIE]))))]
        if op == 'run':
            if W: # it is one switch further
                for v in own: seat(v, NOTED, 0)
            r = [('waits', go(('begin', 0, 0), W=W and W[:4] + (W[4][:t] + (0,) + W[4][t + 1:], 0)))]
            if self.only:
                for b, (v, root) in enumerate(self.only):
                    if v in own and left >> b & 1:
                        S_, I_, T_ = list(S), list(I), list(T)
                        seat(v, LIE, S[v][LIE] + (root,))
                        r.append((f'starts one for seat {root} at seat {v}', go(('add', v, 0, len(S[v][LIE])), left=left & ~(1 << b))))
            elif left:
                for v in own:
                    k, _, hired = self.seats[v]
                    roots = [x for x in self.of_io[k] if not self.seats[x][2]] if hired else [v]
                    for root in roots or [v]:
                        S_, I_, T_ = list(S), list(I), list(T)
                        seat(v, LIE, S[v][LIE] + (root,))
                        r.append((f'starts one for seat {root} at seat {v}', go(('add', v, 0, len(S[v][LIE])), left=left - 1)))
            for v in own if wakes and not self.acts else ():
                S_, I_, T_ = list(S), list(I), list(T)
                seat(v, RING, S[v][RING] + 1)
                r.append((f'puts one that it woke into the ring of seat {v}', go(('lay', v, 0), wakes=wakes - 1)))
            if wakes and 'keeps' in self.acts: # `soon_put`
                S_, I_, T_ = list(S), list(I), list(T)
                v = own[0]; seat(v, HAND, 1); seat(v, NOTED, 0)
                if S[v][HAND]: seat(v, RING, S[v][RING] + 1); r.append(('keeps another one that it woke', go(('lay', v, 0), wakes=wakes - 1)))
                else: r.append(('keeps one that it woke', go(('run',), wakes=wakes - 1)))
            if S[own[0]][HAND]: # `soon_on`
                S_, I_, T_ = list(S), list(I), list(T)
                v = own[0]; seat(v, HAND, 0); seat(v, NOTED, 0); seat(v, RING, S[v][RING] + 1)
                r.append(('goes on, and puts what it kept into its ring', go(('lay', v, 0))))
            for v in own if not ready else (): # `line_begins`
                if not S[v][RING]: continue
                S_, I_, T_ = list(S), list(I), list(T)
                seat(v, RING, S[v][RING] - 1)
                r.append(('gives its turn, and one of its ring stands in line before it', go(('run',), ready=3 if self.on['short'] else 1)))
            for how in ('leaves', 'leads'): # `fiber_fetch`, of one that goes on for long; and `call_next` in `pion_aio_send.h`
                for x in range(self.out) if wakes and how in self.acts else ():
                    S_, I_, T_ = list(S), list(I), list(T)
                    if x != t and T[x][0][0] != 'none': r.append((f'wakes one that waits at {self.name(x)}', go(('fetch', x, 0, how), wakes=wakes - 1)))
            if t - self.nh in self.leaves and ready != 3 and not any(S[v][RING] or S[v][LIE] for v in own):
                S_, I_, T_ = list(S), list(I), list(T)
                r.append(('is done', go(('leave', 0))))
            return r
        if op == 'lay': # `woken_lay`
            v, i = pc[1:3]; k = self.seats[v][0]; then = pc[3:]; on = then[0] if then else ('run',)
            if i == 0: return [('sees that this is known', go(('lay', v, 2, *then)))] if I[k][LAID] else [('.', go(('lay', v, 1, *then)))]
            if i == 1: io(k, LAID, 1); return [('says that one lies there', go(('lay', v, 2, *then)))]
            if i == 2:
                if I[k][WATCHED] or not self.on['calls']: return [('sees that somebody looks', go(on))]
                return [('sees that nobody looks', go(('lay', v, 3, *then)))]
            if not I[k][NIDLE]: return [('sees no idle one', go(on))]
            return [('calls', go(('call', 0, k, on)))]
        if op == 'fetch':
            x, i, how = pc[1:]; v = own[0]
            if i == 2: q = T_[x]; T_[x] = (q[0], 1, *q[2:]); return [(f'tells {self.name(x)}', go(('run',)))]
            if i == 0 and self.on['rests'] and not T[x][4]:
                if how == 'leads' and not S[v][HAND]: seat(v, HAND, 1); seat(v, NOTED, 0); return [('keeps it, since that one is busy', go(('run',)))]
                seat(v, RING, S[v][RING] + 1); return [('takes it along, since that one is busy', go(('lay', v, 0)))]
            if i == 0 and not self.on['at once']: return [('sees that it has nothing to do', go(('fetch', x, 1, how)))]
            q = T_[x]; T_[x] = (*q[:6], q[6] + 1)
            return [('leaves it there', go(('run',) if q[6] else ('fetch', x, 2, how)))] # whoever was first tells it
        if op == 'heard': # `sched_posted`, of `n`
            n, then = pc[1:]
            if not n: return [('.', go(then))]
            v = own[0]
            if n == 1 and rests and not (ready or S[v][RING] or S[v][HAND]): return [('has nothing else to do, so it goes on with the one that was left here', go(then, ready=1))]
            seat(v, RING, S[v][RING] + n)
            return [(f'puts {n} that were left here into its ring', go(('lay', v, 0, then)))]
        if op == 'back': # the end of `sched_rests`
            if pc[1] == 0: return [('rests no longer', go(('back', 1), rests=0))]
            if pc[1] == 1: return [('looks what was left here', go(('heard', home, ('back', 2)), home=0))] if home and self.on['after'] else [('.', go(('back', 2)))]
            return [('runs', go(('run',), ready=int(ready == 4), W=(1 if self.on['says'] else W[0], *W[1:])))]
        if op == 'leave': # `seat_leave`, of a guest with a seat in one Io
            v = own[0]; k = self.seats[v][0]
            if pc[1] == 0: return lock(k, ('leave', 1))
            if pc[1] == 1: seat(v, LISTED, 0); io(k, GUESTS, I[k][GUESTS] - 1); io(k, LOCK, -1); return [('leaves', go(('leave', 2)))]
            if pc[1] == 2:
                if I_[k][LAID] and I_[k][GUESTS] == 1 and self.on['last']: return [('sees that something lies there', go(('call', 0, k, ('none',))))]
                return [('sees nothing', go(('none',)))]
        if op == 'begin': # `fresh_begin` of a thread that waits; those it gives away are left out, they begin elsewhere
            i, idle = pc[1], pc[2]
            if ready and i == len(own) or i > len(own): # `ready_await`
                r = [('goes on', go(('busy', 0) if idle else ('run',), ready=int(idle and bool(W))))]
                for v in own if ready == 1 and idle and W and not self.on['in line'] else ():
                    if S[v][RING]: S_ = list(S); seat(v, RING, S[v][RING] - 1); r.append(('goes on with one of its ring, though one stands in line', go(('busy', 0), ready=4)))
                return r
            if i == len(own): return [('rests', go(('idle', 0, 0), rests=1))] if W and not rests else [('has nothing to do', go(('idle', 0, 0)))]
            v = own[i]
            if i == 0 and posted and W: return [('has the one that was given to it', go(pc, posted=0, ready=ready or 2))] # 2: it has not begun
            if i == 0 and home: return [('looks what was left here', go(('heard', home, pc), home=0))]
            if S[v][HAND]: seat(v, HAND, 0); return [('goes on with the one it kept', go(('run',)))]
            if ready == 3:
                r = [('goes on with the one that stands in line', go(('run',), ready=0))]
                for v in own:
                    if S[v][RING]: S_ = list(S); seat(v, RING, S[v][RING] - 1); r.append(('goes on with one of its ring before that', go(('run',))))
                return r
            if S[v][RING] and ready != 1: # `woken_next`: not before those that stood in line first. Of these there may be some, unless it had nothing to do
                r = [] if idle else [('goes on with one that stands in line, and leaves those in its ring there', go(('run',)))]
                if not idle and W and not self.on['turn']: seat(v, RING, 0); r = [('takes all of its ring into its line, and goes on with one of that', go(('run',), ready=1))]
                S_ = list(S); seat(v, RING, S[v][RING] - 1)
                return r + [('goes on with one of its ring', go(('busy', 0) if idle else ('run',), ready=int(idle and bool(W))))]
            if not S[v][LIE]: return [('.', go(('begin', i + 1, idle)))]
            k = self.seats[v][0]
            take(v, v); io(k, NFRESH, I[k][NFRESH] - 1)
            r = [('begins one of its own', go(('busy', 0) if idle else ('run',), ready=int(idle and bool(W))))]
            if W and I[k][NHIRED] < self.most[k]: r.append(('wants to give away one of its own', go(('seek', 0, v, pc))))
            for x in self.of_io[k] if self.sends else ():
                for n in range(1, len(S_[v][LIE]) + 1) if x != v and self.seats[x][2] and S[x][LISTED] else ():
                    r.append((f'is about to give one to seat {x}, and {n} more', go(('send', 0, v, x, n, pc))))
            return r
        if op == 'seek': # `seat_for`, when it hires, and `seat_give`
            i, v, then = pc[1:4]; k = self.seats[v][0]
            here = ('busy', 0) if then[2] else ('run',)
            if i == 0: return lock(k, ('seek', 1, v, then))
            if i == 1:
                if I[k][HIRING] or I[k][NHIRED] >= self.most[k]:
                    if I[k][HIRING]: io(k, HIRING, 2)
                    io(k, LOCK, -1); return [('begins it, since there will be none', go(here, ready=int(bool(then[2]))))]
                io(k, HIRING, 1); io(k, LOCK, -1)
                new = self.hires(I, T, k)
                T_[new] = (('born', 0), 0, 0, 0, 0, 0, 0)
                return [(f'hires {self.name(new)}', go(('hired', new, k, 0, ('seek', 2, v, then, new))))]
            new = pc[4]; q = T_[new]; T_[new] = (q[0], 1, 1, *q[3:])
            return [(f'gives it to {self.name(new)}', go(then))]
        if op == 'send': # `fresh_share`, and `seat_give`
            i, v, x, n, then = pc[1:]
            q = S[v][LIE]
            if i == 0: seat(v, LIE, q[n:] + tuple(r + SENT for r in q[:n])); return [('takes them out', go(('send', 1, v, x, n, then)))]
            if i == 1: seat(x, LIE, S[x][LIE] + tuple(r - SENT for r in q if r >= SENT)); return [(f'puts them at seat {x}', go(('send', 2, v, x, n, then)))]
            if i == 2: seat(v, LIE, tuple(r for r in q if r < SENT)); return [('counts them here no longer', go(('send', 3, v, x, n, then)))]
            give(x) # then it looks for the next one, or goes on with what else stands in its line
            return [(f'gives one to seat {x}', go(then)), (f'gives one to seat {x}, and has something else to do', go(('busy', 0) if then[2] else ('run',), ready=int(bool(then[2]) and bool(W))))]
        if op == 'add':
            v, i, n = pc[1:]; k = self.seats[v][0]
            if i == 0: io(k, NFRESH, I[k][NFRESH] + 1); return [('counts it', go(('add', v, 1, n)))]
            if i == 1:
                if I[k][WATCHED]: return [('sees that somebody looks', go(('run',)))]
                return [('sees that nobody looks', go(('add', v, 2, n)))]
            if not I[k][NIDLE]: return [('sees no idle one', go(('run',)))]
            return [('calls', go(('call', 0, k, ('run',))))]
        if op == 'call':
            i, k, then = pc[1:4]
            best = pc[4:] # with one that sleeps and may: it goes on through the list for one with less to do, and the model takes each of them for that one
            if i == 0: return lock(k, ('call', 1, k, then))
            early = not self.on['found'] # it said that somebody looks before it had found one
            if i == 1:
                if I[k][WATCHED] or not (I[k][NFRESH] or I[k][LAID]): io(k, LOCK, -1); return [('somebody looks, or nothing is left', go(then))]
                if early: io(k, WATCHED, 1)
                return [('will find one', go(('call', 2, k, then)))]
            j = i - 2
            if j <= len(self.of_io[k]): # first the one that was hired first, if some lie there, and then the list
                v = self.line[k][j - 1] if j else self.of_io[k][0]
                if not (S[v][LISTED] and S[v][IDLE] == 1 and (self.sees(S, I, v) if j else self.on['own seat'] and self.seats[v][2] and S[v][LIE])):
                    return [('.', go(('call', i + 1, k, then, *best)))]
                if j: return [(f'finds seat {v}', go(('call', i + 1, k, then, v)))] + ([('.', go(('call', i + 1, k, then, *best)))] if best else [])
                best = (v,)
            if best and self.on['least']: io(k, WATCHED, 1); return [(f'calls seat {best[0]}', go(('calls', best[0], k, then)))]
            if early: io(k, WATCHED, 0)
            hire = I[k][NFRESH] or (self.on['more'] and any(S[v][RING] for v in self.of_io[k])) # `laid` may be out of date
            if hire and I[k][HIRING] and self.on['refused']: io(k, HIRING, 2)
            if hire and not I[k][HIRING] and I[k][NHIRED] < self.most[k]:
                io(k, HIRING, 1); io(k, LOCK, -1)
                new = self.hires(I, T, k)
                T_[new] = (('born', 0), 0, 0, 0, 0, 0, 0)
                return [(f'hires {self.name(new)}', go(('hired', new, k, 0, then)))]
            io(k, LOCK, -1); return [('finds none', go(then))]
        if op == 'calls':
            v, k, then = pc[1:]
            if S[v][IDLE] == 1: seat(v, IDLE, 2); return [(f'makes seat {v} look', go(('poke', v, k, then)))]
            io(k, WATCHED, 0)
            if not self.on['lost']: io(k, LOCK, -1); return [('which has something to do again', go(then))]
            return [('which has something to do again', go(('call', 1, k, then)))]
        if op == 'poke':
            v, k, then = pc[1:3] + pc[-1:]; o = self.seats[v][1]
            if len(pc) == 4: io(k, LOCK, -1); return [('is done with the lock', go(('poke', v, k, 0, then)))]
            q = T_[o]; T_[o] = (q[0], 1, *q[2:])
            return [('wakes it', go(then))]
        if op == 'born':
            v = own[0]; k = self.seats[v][0]
            if pc[1] == 0: return lock(k, ('born', 1))
            if pc[1] == 2: return [('says that it runs', go(('begin', 0, 0), W=(1, *W[1:])))]
            io(k, LOCK, -1)
            seat(v, LISTED, 1); io(k, NHIRED, I[k][NHIRED] + 1)
            if self.on['hire']: io(k, NIDLE, I[k][NIDLE] - 1)
            return [('is there', go(('born', 2) if W and self.on['new'] else ('begin', 0, 0)))]
        if op == 'hired':
            new, k, i, then = pc[1:]
            if i == 0:
                if T[new][0][0] == 'born': return []
                return lock(k, ('hired', new, k, 1, then))
            io(k, HIRING, 0); io(k, LOCK, -1)
            if I[k][HIRING] == 2 and then[0] != 'idle' and (then[0] != 'outside' or self.on['outside']): return [('has hired, and somebody else asked', go(('call', 0, k, then)))]
            return [('has hired', go(then))]
        if op == 'idle':
            i, a = pc[1], pc[2]
            some = pc[3] if len(pc) > 3 else 0 # 1: it looks again soon, 4: it was called to look, 8 and 16: see `spin`, 32: beside the one that looks
            if i == len(own): some &= 3
            if i == len(own) and some & 2: return [('goes on', go(('late', 0, some & 1)))]
            if i == len(own) and self.begins(S, t): return [('sees that one was put at its seat', go(('begin', 0, 1)))]
            if i == len(own): return [('sleeps' + (' a little' if some else ''), go(('ask', some)))]
            v = own[i]; k = self.seats[v][0]
            nxt = ('idle', i + 1, 0, some)
            if a == 0:
                was = S[v][IDLE]
                if find and self.on['find']: T_[t] = (*T_[t][:5], 0, home); some |= 4
                if was == 0: seat(v, IDLE, 1); return [('is idle', go(('idle', i, 1, some)))]
                return [('.', go(('idle', i, 7 if was == 2 else 2, some)))]
            if a == 1: io(k, NIDLE, I[k][NIDLE] + 1); return [('counts as idle', go(('idle', i, 2, some)))]
            if a == 2:
                if I[k][LAID] and self.takes(I, v) and self.on['laid']: return [('sees that a woken one lies there', go(('idle', i, 13, some)))]
                looks = self.takes(I, v) or not self.on['may']
                if some & 4 and looks and self.stays: return [('will look, as it was called', go(('idle', i, 13, some)))]
                r = [('sees that something lies there', go(('idle', i, 3, some)))] if I[k][NFRESH] else [('sees nothing', go(nxt))]
                if looks: r.append(('will look all the same', go(('idle', i, 13, some)))) # it just had one, or looks for woken ones
                return r
            if a == 3: return lock(k, ('idle', i, 4, some))
            if a == 13: return lock(k, ('idle', i, 5, some))
            if a == 4:
                if self.sees(S, I, v): return [('could run it', go(('idle', i, 5, some)))]
                io(k, LOCK, -1); return [('cannot run it', go(nxt))]
            if a == 5: # `looks_for_woken` or `seat_sees`, with the lock
                io(k, LOCK, -1)
                if I[k][WATCHED]: return [('somebody looks', go(nxt))] + ([('somebody looks, and it does so once, too', go(('idle', i, 17, some)))] if I[k][NFRESH] else [])
                r = []
                may = self.takes(I, v) or not self.on['may']
                if not self.sees(S, I, v) and not (may and (I[k][LAID] or some & 4)): r.append(('has no reason any more', go(nxt)))
                if self.sees(S, I, v) or may:
                    io(k, LOCK, t); io(k, WATCHED, 1); r.append(('will look', go(('idle', i, 6, some))))
                return r
            if a == 6: seat(v, IDLE, 2); io(k, LOCK, -1); return [('looks', go(('idle', i, 7, some)))]
            if a == 16: return lock(k, ('look', i, 0, some))
            if a == 17: return lock(k, ('look', i, 0, some | 32))
            if a == 7 and W: return lock(k, ('rings', i, 0, some) if I[k][LAID] else ('note', i, some)) if self.takes(I, v) else [('may not take one', go(('idle', i, 16, some)))]
            if a == 7:
                if I[k][LAID] and (self.takes(I, v) or not self.on['own']): return [('looks for woken ones', go(('idle', i, 14, some)))]
                return lock(k, ('look', i, 0, some))
            if a == 14: return lock(k, ('rings', i, 0, some))
            if a == 8: return lock(k, ('idle', i, 9, some))
            if a == 9:
                if not self.takes(I, v) and self.on['pass'] and (I[k][LAID] or (self.on['hidden'] and self.sees(S, I, v))): return [('may not take it', go(('pass', i, 0, some)))]
                return [('.', go(('idle', i, 15, some)))]
            if a == 15:
                if self.sees(S, I, v): io(k, LOCK, -1); return [('will look again', go(('idle', i + 1, 0, some | 1)))]
                r = [('sees nothing more', go(('idle', i, 10, some)))]
                if self.stays and (self.takes(I, v) or not self.on['may']): io(k, LOCK, -1); r.append(('will look again all the same', go(('idle', i + 1, 0, some | 1))))
                return r
            if a == 10: seat(v, IDLE, 1); return [('is idle only', go(('idle', i, 11, some)))]
            if a == 11: io(k, WATCHED, 0); io(k, LOCK, -1); return [('stops looking', go(nxt if not self.on['recheck'] else ('idle', i, 12, some) if self.on['now'] else ('idle', i + 1, 0, some | 2)))]
            if a == 12:
                if I[k][NFRESH] or (I[k][LAID] and self.on['stops']): return [('sees that something is left', go(('call', 0, k, nxt)))]
                return [('sees nothing left', go(nxt))]
        if op == 'pass': # `watch_pass`, with the lock
            i, j, some = pc[1:]
            v = own[i]; k = self.seats[v][0]; vs = self.of_io[k]
            if j == len(vs):
                on = ('idle', i + 1, 0, some | 1)
                if self.on['helper'] and self.sees(S, I, v) and any(S[x][RING] for x in vs) and I[k][NHIRED] < self.most[k]:
                    if I[k][HIRING]: io(k, HIRING, 2); io(k, LOCK, -1); return [('finds nobody for it, but one is on its way', go(on))]
                    new = self.hires(I, T, k); io(k, HIRING, 1); io(k, LOCK, -1); T_[new] = (('born', 0), 0, 0, 0, 0, 0, 0)
                    return [(f'hires {self.name(new)} for it', go(('hired', new, k, 0, on)))]
                return [('finds nobody for it', go(('idle', i, 15, some)))]
            x = vs[j]
            if not S[x][LISTED] or not self.seats[x][2] or not (self.on['hidden'] or self.rings(S, I, x)) or S[x][IDLE] != 1: return [('.', go(('pass', i, j + 1, some)))]
            return [(f'finds seat {x} for it', go(('passes', i, x, 0 if self.on['has'] else 1, some)))]
        if op == 'passes':
            i, x, a, some = pc[1:]
            v = own[i]; k = self.seats[v][0]
            if a == 0:
                if S[x][IDLE] != 1: return [('which has something to do again', go(('pass', i, x - self.of_io[k][0] + 1, some)))]
                seat(x, IDLE, 2); return [(f'makes seat {x} look', go(('passes', i, x, 2, some)))]
            if a == 1: # not as it is: it lets go of it first
                if S[x][IDLE] == 1: seat(x, IDLE, 2)
                return [(f'makes seat {x} look, if that still sleeps', go(('passes', i, x, 2, some)))]
            if a == 2: seat(v, IDLE, 1); return [('is idle only', go(('passes', i, x, 3, some)))]
            if a == 3: io(k, LOCK, -1); return [('is done with the lock', go(('passes', i, x, 4, some)))]
            o = self.seats[x][1]; q = T_[o]; T_[o] = (q[0], 1, *q[2:])
            return [('wakes it', go(('idle', i + 1, 0, some)))]
        if op == 'rings': # `woken_look`, with the lock
            i, j, some = pc[1:]
            w = own[i]; k = self.seats[w][0]; vs = self.of_io[k]
            if j == 0:
                if not self.takes(I, w): io(k, LOCK, -1); return [('may not take it any more', go(('idle', i, 16, some & 7)))] if self.on['own'] else [('forgets it', go(('idle', i, 16, some)))] if not io(k, LAID, 0) else []
                if self.on['first']: io(k, LAID, 0)
                return [('begins to look', go(('rings', i, 1, some)))]
            if j <= len(vs):
                v = vs[j - 1]; n = S[v][RING]
                if v == w or not n: return [('.', go(('rings', i, j + 1, some)))]
                r = [] # half of one of its two rings, for which there is one count here: so it may be any number up to half of all
                for took in range(1, (n + 1) // 2 + 1):
                    seat(v, RING, n - took)
                    r.append((f'takes {took} of {n} from the rings of seat {v}', go(('rest', i, 0, some, took))))
                return r
            return [('found none', go(('rest', i, 0, some, 0)))]
        if op == 'note': # `soon_note`, with the lock, and `woken_look` until it has that again
            i, some = pc[1:]
            k = self.seats[own[i]][0]; any_ = 0
            for v in self.of_io[k]:
                if v != own[i]: seat(v, NOTED, S[v][HAND]); any_ |= S[v][HAND]
            io(k, LOCK, -1)
            return [('sees what others keep', go(('spin', i, some)))] if any_ else [('sees that nobody keeps one', go(('idle', i, 16, some)))]
        if op == 'spin': # 8: it has waited long enough, 16: it did not, since there is something else
            i, some = pc[1:]
            k = self.seats[own[i]][0]
            r = [('waits a little', go(('spun', i, some | 8)))]
            if I[k][LAID] or home: r.append(('stops waiting', go(('spun', i, some | 16))))
            return r
        if op == 'spun':
            i, some = pc[1:]
            k = self.seats[own[i]][0]
            return lock(k, ('rings', i, 0, some) if I[k][LAID] and self.takes(I, own[i]) else ('left', i, some))
        if op == 'left': # `soon_left`, with the lock
            i, some = pc[1:]
            w = own[i]; k = self.seats[w][0]
            io(k, LOCK, -1)
            for v in self.of_io[k] if some & 8 and self.takes(I, w) else ():
                if v != w and S[v][HAND] and S[v][NOTED]:
                    seat(v, HAND, 0); seat(v, NOTED, 0)
                    return [(f'takes what seat {v} kept', go(('begin', len(own), 1), ready=1))]
            return [('takes none', go(('idle', i, 16, some & 7)))]
        if op == 'rest': # whether anything is left, then it is done with the lock
            i, j, some, n = pc[1:]
            w = own[i]; k = self.seats[w][0]; vs = self.of_io[k]
            if j == 0 and not self.on['first']: io(k, LAID, 0)
            if j < len(vs) and self.on['rest']:
                if j == 0 and not self.on['first']: return [('forgets it', go(('rest', i, 1, some, n)))]
                if not S[vs[j]][RING]: return [('.', go(('rest', i, j + 1, some, n)))]
                io(k, LAID, 1)
            if W and not n: return [('is through', go(('left', i, some) if some & 24 else ('note', i, some)))]
            io(k, LOCK, -1)
            if not n: return [('is through', go(('idle', i, 16, some)))]
            if n > 1: return [('has them', go(('own', w, 0, n - 1)))]
            return [('has it', go(('begin', len(own), 1), ready=1))]
        if op == 'own': # `woken_put` of all but the first one, without a call: it stops looking, and calls then
            w, a, n = pc[1:]; k = self.seats[w][0]
            if a == 0: seat(w, RING, S[w][RING] + n); return [(f'puts {n} into its own ring', go(('own', w, 1, n)))]
            if a == 1 and I[k][LAID]: return [('sees that this is known', go(('begin', len(own), 1), ready=1))]
            if a == 1: return [('.', go(('own', w, 2, n)))]
            io(k, LAID, 1); return [('says that some lie there', go(('begin', len(own), 1), ready=1))]
        if op == 'late':
            i, some = pc[1:]
            if i == len(own): return [('sleeps' + (' a little' if some else ''), go(('ask', some)))]
            k = self.seats[own[i]][0]
            if I[k][NFRESH] or I[k][LAID]: return [('sees that something is left', go(('call', 0, k, ('late', i + 1, some))))]
            return [('sees nothing left', go(('late', i + 1, some)))]
        if op == 'look':
            i, j, some = pc[1:]
            w = own[i]; k = self.seats[w][0]; vs = self.of_io[k]
            if j == len(vs) and some & 32: io(k, LOCK, -1); return [('found none', go(('idle', i + 1, 0, some & 31)))]
            if j == len(vs): io(k, LOCK, -1); return [('found none', go(('idle', i, 8, some))), ('found none, and looks once more', go(('idle', i, 16, some)))]
            v = vs[j]
            on = go(('look', i, j + 1, some))
            if v == w or not S[v][LISTED] or not S[v][LIE]: return [('.', on)]
            r = [('leaves it there for now', on)]
            if self.on['default']: xs = self.takers(S, v)
            else: xs = [w] # and whoever has less to do than that; here nobody has
            for x in xs: r.append((f'finds one at seat {v} for seat {x}', go(('give', i, v, x, j, some))))
            return r
        if op == 'give':
            i, v, x, j, some = pc[1:]
            k = self.seats[v][0]
            if not take(v, x): return [('too late', go(('look', i, j + 1, some)))]
            io(k, NFRESH, I_[k][NFRESH] - 1); io(k, LOCK, -1)
            return [(f'takes it for seat {x}', go(('gives', i, x, some)))]
        if op == 'gives':
            i, x, some = pc[1:]
            give(x)
            return [(f'gives it to seat {x}', go(('begin', len(own), 1) if self.seats[x][1] == t else ('idle', i + 1, 0, some & 31) if some & 32 else ('idle', i, 8, some)))]
        if op == 'ask':
            r = []
            if poked and home: r.append(('wakes', go(('heard', home, ('begin', 0, 1)), poked=0, posted=0, ready=1 if posted else ready, home=0)))
            elif poked: r.append(('wakes', go(('begin', len(own) if posted else 0, 1), poked=0, posted=0, ready=1 if posted else ready)))
            else:
                r.append(('goes on with a task that waited', go(('busy', 0), ready=int(bool(W)))))
                if pc[1]: r.append(('looks again', go(('begin', 0, 1) if self.outside() or self.sends else ('idle', 0, 0))))
            return r
        if op == 'busy':
            i = pc[1]
            if i == len(own): return [('has something to do', go(('back', 0)))] if W else [('runs', go(('run',)))]
            v = own[i]; k = self.seats[v][0]
            a = pc[2] if len(pc) > 2 else 0
            if a == 0:
                was = S[v][IDLE]
                if not was: return [('.', go(('busy', i + 1)))]
                seat(v, IDLE, 0); return [('is not idle', go(('busy', i, was)))]
            if a in (1, 2):
                io(k, NIDLE, I[k][NIDLE] - 1); return [('counts so', go(('busy', i, 3) if a == 2 else ('busy', i + 1)))]
            if a == 3: io(k, WATCHED, 0); return [('stops looking', go(('busy', i, 4) if self.on['busy'] else ('busy', i + 1)))]
            if a == 4:
                if I[k][NFRESH] or (I[k][LAID] and self.on['leaves']): return [('sees that something is left', go(('call', 0, k, ('busy', i + 1))))]
                return [('.', go(('busy', i + 1)))]
        raise Exception(pc)

    def bad(self, st):
        S, I, T, _, W = st
        rest = []; soon = set() # they sleep; and the Ios of those who look again soon
        rings = set(); lies = set(); hands = set() # and those where that will do for what was woken, for what has not begun, and for what lies in a hand
        for t, (pc, poked, _, ready, *_) in enumerate(T):
            if pc[0] == 'run' and ready == 3: return None # soon it goes on with the one that stands in line
            if pc[0] in ('none', 'run'): continue
            if pc[0] == 'ask' and not poked:
                if not pc[1]: rest.append(t); continue
                for w in self.threads[t]:
                    k = self.seats[w][0]; soon.add(k)
                    if S[w][0] == 2 and self.gets_woken(S, I, w): rings.add(k)
                    if S[w][0] == 2 and self.gets_fresh(S, w): lies.add(k)
                    if self.gets_held(S, I, w): hands.add(k)
                rest.append(t); continue
            return None # it is on its way
        if W and not W[1]: # and the watch waits
            for t, x in enumerate(T[:self.out]):
                if not soon and x[6] and x[0][0] == 'ask': return f'one was left at {self.name(t)}, which sleeps, and nobody tells it'
                if x[0][0] != 'run' or t >= self.out: continue
                if rest and not soon and (x[6] or x[3] == 1): return f'one that can go on lies where only {self.name(t)} gets at it, which computes'
                v = self.threads[t][0]; k = self.seats[v][0]
                if k in hands or not S[v][4]: continue
                if I[k][5] == self.most[k] and not any(self.takes(I, w) for u in rest for w in self.threads[u] if self.seats[w][0] == k and S[w][1]): continue
                if not W[0] or not self.on['watch']: return f'{self.name(t)} computes and keeps one, and nobody looks'
                if W[5] > 1: return f'{self.name(t)} computes and keeps one, and it was there at two looks'
        for v, (idle, listed, lie, ring, *_) in enumerate(S):
            k = self.seats[v][0]
            if lie and k not in lies and T[self.seats[v][1]][0] == ('ask', 0): return f'a task lies at seat {v}, whose thread sleeps'
            if T[self.seats[v][1]][0][0] != 'run': continue
            for x in self.of_io[k] if ring and k not in rings else ():
                if x != v and self.seats[x][1] in rest and S[x][1] and self.takes(I, x):
                    return f'one that was woken lies at seat {v}, whose thread computes, and {self.name(self.seats[x][1])}, which may run it, sleeps'
            for x in self.of_io[k] if lie and k not in lies else ():
                if x != v and self.seats[x][1] in rest and any(self.may_run(x, r) for r in lie):
                    return f'a task lies at seat {v}, whose thread computes, and {self.name(self.seats[x][1])}, which may run it, sleeps'
            # Nobody who sleeps may run it, see above, and one could be hired. Whoever looks again soon stops then, and calls.
            for what in ['a task'] * (lie != () and k not in soon) + ['one that was woken'] * (ring > 0 and k not in rings):
                if self.most[k] > I[k][5] and all(T[self.seats[x][1]][0][0] in ('run', 'none') or self.seats[x][1] in rest for x in self.of_io[k]):
                    return f'{what} lies at seat {v}, whose thread computes, nobody who may run it is idle, and nobody was hired'
        return None
    # `w` looks again soon, and will do something about it then
    def gets_woken(self, S, I, w): # it takes it, or finds one who may, or hires one
        k = self.seats[w][0]
        if not I[k][6] or not any(S[v][3] for v in self.of_io[k] if v != w): return False
        if self.takes(I, w) or (self.on['helper'] and I[k][5] < self.most[k]): return True
        return self.on['pass'] and any(self.seats[x][2] and S[x][0] == 1 and self.rings(S, I, x) for x in self.of_io[k])
    def gets_held(self, S, I, w): # the same for one that lies in a hand
        return S[w][0] == 2 and (self.takes(I, w) or (self.on['pass'] and self.on['hidden'] and any(self.seats[x][2] and S[x][:2] == (1, 1) for x in self.of_io[self.seats[w][0]])))
    def gets_fresh(self, S, w):
        for v in self.of_io[self.seats[w][0]]:
            if v == w or not S[v][2]: continue
            if self.on['default']: found = bool(self.takers(S, v))
            else: found = self.lies_for(S, v, w)
            if found: return True
        return False

    def run(self, deep):
        """How many states there are, and what is wrong with the first bad one. None: there was no memory to see them all, and then nobody knows.
        `deep` goes on from what it found last: then next to none wait. A fault is found sooner the other way."""
        seen, todo = Hashes(), deque([self.first])
        seen.add(hash(self.first))
        try:
            while todo:
                st = todo.pop() if deep else todo.popleft()
                why = self.bad(st)
                if why: return seen.n, why
                for _, s in self.next(st):
                    if seen.add(hash(s)): todo.append(s)
        except MemoryError: return seen.n, None
        return seen.n, ''
    def way(self):
        """The shortest one to a bad state, and what is wrong there."""
        seen, todo = {self.first: None}, deque([self.first])
        while True:
            st = todo.popleft()
            why = self.bad(st)
            if why: break
            for what, s in self.next(st):
                if s not in seen: seen[s] = (st, what); todo.append(s)
        w = [why]
        while seen[st]: st, what = seen[st]; w.append(what)
        return [x for x in reversed(w) if not x.endswith(' .')]

HOLDS, FOUND, INCOMPLETE = 0, 3, 4 # what a process ends with; with 1 after an exception, and below 0 when the system ended it
GB = int(os.environ.get('MODEL_GB', 8))
def one(setup, off=(), show=False, tasks=None):
    t = time.time()
    m = Model(**dict(SETUPS[setup], tasks=tasks or SETUPS[setup]['tasks']), off=off)
    n, why = m.run(not off)
    print(f'{setup:6} {"without " + off[0] if off else "as it is":18} {n:9} states {time.time() - t:6.0f} s  {"INCOMPLETE, out of memory" if why is None else why or "holds"}', *tasks or (), flush=True)
    if show and why: print('\n'.join('    ' + x for x in m.way()))
    return INCOMPLETE if why is None else FOUND if why else HOLDS

def alone(job):
    """In a process of its own, with at most so much memory. It ends with the one that began it: left behind it went on until the machine was full."""
    if sys.platform == 'linux': # a Mac refuses such a limit
        import ctypes, resource, signal
        resource.setrlimit(resource.RLIMIT_AS, (GB << 30, GB << 30))
        ctypes.CDLL(None).prctl(1, signal.SIGKILL) # PR_SET_PDEATHSIG
    sys.exit(one(*job))
def beside(jobs):
    """What each of them ended with. As many run at a time as there is memory for. A `Pool` would wait for ever for one that the system ended."""
    import multiprocessing as mp, multiprocessing.connection
    most = max(1, min(4, os.cpu_count(), os.sysconf('SC_PHYS_PAGES') * os.sysconf('SC_PAGE_SIZE') // (GB << 30)))
    todo, runs, ends = deque(enumerate(jobs)), {}, [None] * len(jobs)
    while todo or runs:
        while todo and len(runs) < most:
            i, job = todo.popleft()
            p = mp.get_context('fork').Process(target=alone, args=(job,))
            p.start()
            runs[p.sentinel] = i, p
        for s in mp.connection.wait(list(runs)):
            i, p = runs.pop(s)
            p.join()
            ends[i] = p.exitcode
    return ends

if __name__ == '__main__':
    a = sys.argv[1:]
    if a and a[0] != '-s' and a[0] not in PARTS: sys.exit(one(a[0], tuple(a[1:2]), True))
    if a and a[0] in PARTS: jobs = [(a[0], (), False, list(x)) for x in PARTS[a[0]]]
    else: jobs = [(FIXES[f][0], (f,)) for f in FIXES] + [(s, ()) for s in SETUPS if s not in NAMED and not (a and s in BIG)]
    fail = [f'{j[0]} {"without " + j[1][0] if j[1] else "as it is"}{"" if end in (HOLDS, FOUND) else " (INCOMPLETE)"}'
            for j, end in zip(jobs, beside(jobs)) if end != (FOUND if j[1] else HOLDS)]
    print('NOT AS IT HAS TO BE: ' + ', '.join(fail) if fail else 'all as it has to be')
    sys.exit(bool(fail))
