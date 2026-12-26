#!/usr/bin/env python3
"""Every order in which the threads of `pion_aio_cores.h` can hand over who looks after tasks that have not begun, and after
those that were woken and lie in the ring of the thread that woke them.

What is to hold: there is no state in which nobody is on the way to do something, a task lies at a thread that computes, and
another thread that may run it sleeps for good. The backstop (idle threads look again after 5 ms while anything lies there)
is left out here: it must not be needed.

A thread that runs may at any time start a task, put one that it woke into its ring, compute for ever (it makes no step), or
wait, and a guest may be done and leave. One that sleeps may at any time go on because something came for one of its own tasks. One step is one access to what the threads share; what is under a
seat's `mu` is one step, the Io's lock is a lock. All accesses that matter are seq_cst in C, so one order of all steps is right.

  pion_aio_cores_model.py                 all setups, and each fix taken back in turn, which has to be found
  pion_aio_cores_model.py -s              without the two biggest setups: two or three minutes with PyPy
  pion_aio_cores_model.py <setup> [fix]   one of them, with the shortest way there

PyPy is several times as fast as CPython here. `hire2` has tens of millions of states and takes gigabytes. `one` has more, so
it is gone through in 56 parts: each has three given tasks (who starts it, and for which guest), and any three are one part.
Where `wakes` is given so many are put into a ring; which guest they are for makes no difference, since a guest takes none
while there is another one. Whoever looked in vain may do so again a few times (`ST_STAY`): here any number of times.
"""
import itertools, sys, time
from collections import deque

# setup: Ios as (hired at the start, most hired); guests as the Ios each has a group in; tasks that may be started; those that
# may be woken; and the guests that may leave
SETUPS = {
    'one':   dict(ios=[(2, 2)], guests=[(0,), (0,)], tasks=3),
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
    'hire':     ('grow',  'one task is enough to hire the first thread'),
    'calls':    ('woken', 'whoever puts a woken one into its ring calls an idle thread if nobody looks'),
    'laid':     ('woken', 'whoever has nothing to do looks at once if one was put there'),
    'stops':    ('woken', 'who stops looking asks what was woken, too'),
    'leaves':   ('rings', 'the same, when it stops because it has something to do'),
    'first':    ('woken', 'that something lies there is forgotten before the rings are looked through, not after that'),
    'rest':     ('rings', 'and said again if anything is left'),
    'own':      ('mixed', 'only who may take it forgets it'),
    'pass':     ('mixed', 'a guest that may not take it has an idle thread look that may'),
    'has':      ('mixed', 'it stops only once it has got hold of that one, which may just have found something to do'),
    'last':     ('left',  'who leaves calls the only guest that is left, since that one may take it from now on'),
}
BIG = {'one', 'hire2'}
PARTS = {'one': list(itertools.combinations_with_replacement([(0, 2), (0, 3), (1, 2), (1, 3), (2, 2), (3, 3)], 3))}

class Model:
    def __init__(self, ios, guests, tasks, wakes=0, leaves=(), off=()):
        self.on = {k: k not in off for k in FIXES}
        self.stays = wakes > 0 # who looks in vain may do so again: only then, or there would be ten times as many states
        self.leaves = leaves   # these guests may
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
        self.of_io = [[i for i, s in enumerate(self.seats) if s[0] == k] for k in range(self.nio)]
        # seat: idle, on the list, tuple of roots that lie there, how many in the ring. io: lock, watched, nfresh, nidle,
        # hiring, nhired, laid, guests
        # thread: pc, poked, posted, ready
        S = []
        T = []
        left = [n for n, _ in ios]
        for i, (k, t, hired) in enumerate(self.seats):
            there = 1
            if hired:
                there = left[k] > 0; left[k] -= there
            S.append((0, int(there), (), 0))
        for t, own in enumerate(self.threads):
            there = S[own[0]][1]
            T.append((('run',) if there else ('none',), 0, 0, 0))
        I = tuple((-1, 0, 0, 0, 0, n, 0, sum(k in g for g in guests)) for k, (n, _) in enumerate(ios))
        self.first = (tuple(S), I, tuple(T), (tasks, wakes))

    def may_run(self, seat, root): return self.seats[seat][2] or root == seat
    def lies_for(self, S, v, x):
        q = S[v][2]
        if not q: return False
        if self.on['behind']: return any(self.may_run(x, r) for r in q)
        return self.may_run(x, q[0])
    def takes(self, I, w): return self.seats[w][2] or I[self.seats[w][0]][7] == 1 # `takes_woken`
    def rings(self, S, I, w): # `woken_sees`
        k = self.seats[w][0]
        return I[k][6] and self.takes(I, w) and any(v != w and S[v][3] for v in self.of_io[k])
    def sees(self, S, I, w):
        return self.rings(S, I, w) or any(v != w and S[v][1] and self.lies_for(S, v, w) for v in self.of_io[self.seats[w][0]])

    def next(self, st):
        """(what happens, state) for each step any thread can do."""
        out = []
        for t in range(len(self.threads)):
            for what, s in self.steps(st, t): out.append((f'{self.name(t)} {what}', s))
        return out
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
    def name(self, t): return ('H%d' % t) if t < self.nh else 'G%d' % (t - self.nh)

    def step(self, st, t):
        S, I, T, (left, wakes) = st
        pc, poked, posted, ready = T[t]
        own = self.threads[t]
        op = pc[0]
        S_, I_, T_ = list(S), list(I), list(T)
        def go(pc, **kw):
            _, a, b, c = T_[t]
            T_[t] = (pc, kw.get('poked', a), kw.get('posted', b), kw.get('ready', c))
            return (tuple(S_), tuple(I_), tuple(T_), (kw.get('left', left), kw.get('wakes', wakes)))
        def io(k, i, x): v = list(I_[k]); v[i] = x; I_[k] = tuple(v)
        def seat(v, i, x): z = list(S_[v]); z[i] = x; S_[v] = tuple(z)
        LOCK, WATCHED, NFRESH, NIDLE, HIRING, NHIRED, LAID, GUESTS = range(8)
        IDLE, LISTED, LIE, RING = range(4)
        def lock(k, then):
            if I[k][LOCK] >= 0: return []
            io(k, LOCK, t); return [('locks', go(then))]
        def take(v, x):
            q = list(S_[v][LIE])
            for i, r in enumerate(q):
                if self.may_run(x, r):
                    del q[i]; seat(v, LIE, tuple(q)); return True
                if not self.on['behind']: return False
            return False
        def give(x):
            o = self.seats[x][1]
            p, a, b, c = T_[o]
            T_[o] = (p, a, b, 1) if o == t else (p, 1, 1, c)

        if op == 'none': return []
        if op == 'run':
            r = [('waits', go(('begin', 0, 0)))]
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
            for v in own if wakes else ():
                S_, I_, T_ = list(S), list(I), list(T)
                seat(v, RING, S[v][RING] + 1)
                r.append((f'puts one that it woke into the ring of seat {v}', go(('lay', v, 0), wakes=wakes - 1)))
            if t - self.nh in self.leaves and not any(S[v][RING] or S[v][LIE] for v in own):
                S_, I_, T_ = list(S), list(I), list(T)
                r.append(('is done', go(('leave', 0))))
            return r
        if op == 'lay': # `woken_lay`
            v, i = pc[1:]; k = self.seats[v][0]
            if i == 0: return [('sees that this is known', go(('lay', v, 2)))] if I[k][LAID] else [('.', go(('lay', v, 1)))]
            if i == 1: io(k, LAID, 1); return [('says that one lies there', go(('lay', v, 2)))]
            if i == 2:
                if I[k][WATCHED] or not self.on['calls']: return [('sees that somebody looks', go(('run',)))]
                return [('sees that nobody looks', go(('lay', v, 3)))]
            if not I[k][NIDLE]: return [('sees no idle one', go(('run',)))]
            return [('calls', go(('call', 0, k, 0, ('run',))))]
        if op == 'leave': # `seat_leave`, of a guest with a seat in one Io
            v = own[0]; k = self.seats[v][0]
            if pc[1] == 0: return lock(k, ('leave', 1))
            if pc[1] == 1: seat(v, LISTED, 0); io(k, GUESTS, I[k][GUESTS] - 1); io(k, LOCK, -1); return [('leaves', go(('leave', 2)))]
            if pc[1] == 2:
                if I_[k][LAID] and I_[k][GUESTS] == 1 and self.on['last']: return [('sees that something lies there', go(('call', 0, k, 1, ('none',))))]
                return [('sees nothing', go(('none',)))]
        if op == 'begin': # `fresh_begin` of a thread that waits; those it gives away are left out, they begin elsewhere
            i, idle = pc[1], pc[2]
            if ready and i == len(own) or i > len(own): return [('goes on', go(('busy', 0) if idle else ('run',), ready=0))]
            if i == len(own): return [('has nothing to do', go(('idle', 0, 0)))]
            v = own[i]
            if S[v][RING]: seat(v, RING, S[v][RING] - 1); return [('goes on with one of its ring', go(('busy', 0) if idle else ('run',), ready=0))]
            if not S[v][LIE]: return [('.', go(('begin', i + 1, idle)))]
            r = []
            take(v, v); io(self.seats[v][0], NFRESH, I[self.seats[v][0]][NFRESH] - 1)
            r.append((f'begins one of its own', go(('busy', 0) if idle else ('run',), ready=0)))
            return r
        if op == 'add':
            v, i, n = pc[1:]; k = self.seats[v][0]
            if i == 0: io(k, NFRESH, I[k][NFRESH] + 1); return [('counts it', go(('add', v, 1, n)))]
            if i == 1:
                if I[k][WATCHED]: return [('sees that somebody looks', go(('run',)))]
                return [('sees that nobody looks', go(('add', v, 2, n)))]
            hire = I[k][NHIRED] < self.most[k] and (self.on['hire'] or n > 2 * I[k][NHIRED])
            if not hire and not I[k][NIDLE]: return [('sees no idle one', go(('run',)))]
            return [('calls', go(('call', 0, k, int(hire), ('run',))))]
        if op == 'call':
            i, k, hire, then = pc[1:]
            if i == 0: return lock(k, ('call', 1, k, hire, then))
            early = not self.on['found'] # it said that somebody looks before it had found one
            if i == 1:
                if I[k][WATCHED] or not (I[k][NFRESH] or I[k][LAID]): io(k, LOCK, -1); return [('somebody looks, or nothing is left', go(then))]
                if early: io(k, WATCHED, 1)
                return [('will find one', go(('call', 2, k, hire, then)))]
            j = i - 2
            if j < len(self.of_io[k]):
                v = self.of_io[k][j]
                if S[v][LISTED] and S[v][IDLE] == 1 and self.sees(S, I, v):
                    io(k, WATCHED, 1)
                    return [(f'finds seat {v}', go(('calls', v, k, hire, then)))]
                return [('.', go(('call', i + 1, k, hire, then)))]
            if early: io(k, WATCHED, 0)
            hire = hire and I[k][NFRESH]
            if hire and I[k][HIRING] and self.on['refused']: io(k, HIRING, 2)
            if hire and not I[k][HIRING] and I[k][NHIRED] < self.most[k]:
                io(k, HIRING, 1); io(k, LOCK, -1)
                new = [x for x in range(self.nh) if self.seats[self.threads[x][0]][0] == k and T[x][0] == ('none',)][0]
                T_[new] = (('born', 0), 0, 0, 0)
                return [(f'hires {self.name(new)}', go(('hired', new, k, 0, then)))]
            io(k, LOCK, -1); return [('finds none', go(then))]
        if op == 'calls':
            v, k, hire, then = pc[1:]
            if S[v][IDLE] == 1: seat(v, IDLE, 2); return [(f'makes seat {v} look', go(('poke', v, k, then)))]
            io(k, WATCHED, 0); return [('which has something to do again', go(('call', 1, k, hire, then)))]
        if op == 'poke':
            v, k, then = pc[1:]; o = self.seats[v][1]
            p, a, b, c = T_[o]; T_[o] = (p, 1, b, c); io(k, LOCK, -1)
            return [('wakes it', go(then))]
        if op == 'born':
            v = own[0]; k = self.seats[v][0]
            if pc[1] == 0: return lock(k, ('born', 1))
            io(k, LOCK, -1)
            seat(v, LISTED, 1); io(k, NHIRED, I[k][NHIRED] + 1)
            return [('is there', go(('begin', 0, 0)))]
        if op == 'hired':
            new, k, i, then = pc[1:]
            if i == 0:
                if T[new][0][0] == 'born': return []
                return lock(k, ('hired', new, k, 1, then))
            io(k, HIRING, 0); io(k, LOCK, -1)
            if I[k][HIRING] == 2: return [('has hired, and somebody else asked', go(('call', 0, k, 1, then)))]
            return [('has hired', go(then))]
        if op == 'idle':
            i, a = pc[1], pc[2]
            some = pc[3] if len(pc) > 3 else 0 # it looks again soon
            if i == len(own) and some & 2: return [('goes on', go(('late', 0, some & 1)))]
            if i == len(own): return [('sleeps' + (' a little' if some else ''), go(('ask', some)))]
            v = own[i]; k = self.seats[v][0]
            nxt = ('idle', i + 1, 0, some)
            if a == 0:
                was = S[v][IDLE]
                if was == 0: seat(v, IDLE, 1); return [('is idle', go(('idle', i, 1, some)))]
                return [('.', go(('idle', i, 7 if was == 2 else 2, some)))]
            if a == 1: io(k, NIDLE, I[k][NIDLE] + 1); return [('counts as idle', go(('idle', i, 2, some)))]
            if a == 2:
                if I[k][LAID] and self.takes(I, v) and self.on['laid']: return [('sees that a woken one lies there', go(('idle', i, 13, some)))]
                r = [('sees that something lies there', go(('idle', i, 3, some)))] if I[k][NFRESH] else [('sees nothing', go(nxt))]
                if self.stays: r.append(('will look all the same', go(('idle', i, 13, some))))
                return r
            if a == 3: return lock(k, ('idle', i, 4, some))
            if a == 13: return lock(k, ('idle', i, 5, some))
            if a == 4:
                if self.sees(S, I, v): return [('could run it', go(('idle', i, 5, some)))]
                io(k, LOCK, -1); return [('cannot run it', go(nxt))]
            if a == 5:
                if I[k][WATCHED]: io(k, LOCK, -1); return [('somebody looks', go(nxt))]
                io(k, WATCHED, 1); return [('will look', go(('idle', i, 6, some)))]
            if a == 6: seat(v, IDLE, 2); io(k, LOCK, -1); return [('looks', go(('idle', i, 7, some)))]
            if a == 7:
                if I[k][LAID] and (self.takes(I, v) or not self.on['own']): return [('looks for woken ones', go(('idle', i, 14, some)))]
                return lock(k, ('look', i, 0, some))
            if a == 14: return lock(k, ('rings', i, 0, some))
            if a == 8: return lock(k, ('idle', i, 9, some))
            if a == 9:
                if I[k][LAID] and not self.takes(I, v) and self.on['pass']: return [('may not take it', go(('pass', i, 0, some)))]
                return [('.', go(('idle', i, 15, some)))]
            if a == 15:
                if self.sees(S, I, v): io(k, LOCK, -1); return [('will look again', go(('idle', i + 1, 0, some | 1)))]
                r = [('sees nothing more', go(('idle', i, 10, some)))]
                if self.stays: io(k, LOCK, -1); r.append(('will look again all the same', go(('idle', i + 1, 0, some | 1))))
                return r
            if a == 10: seat(v, IDLE, 1); return [('is idle only', go(('idle', i, 11, some)))]
            if a == 11: io(k, WATCHED, 0); io(k, LOCK, -1); return [('stops looking', go(nxt if not self.on['recheck'] else ('idle', i, 12, some) if self.on['now'] else ('idle', i + 1, 0, some | 2)))]
            if a == 12:
                if I[k][NFRESH] or (I[k][LAID] and self.on['stops']): return [('sees that something is left', go(('call', 0, k, 1, nxt)))]
                return [('sees nothing left', go(nxt))]
        if op == 'pass': # `watch_pass`, with the lock
            i, j, some = pc[1:]
            v = own[i]; k = self.seats[v][0]; vs = self.of_io[k]
            if j == len(vs): return [('finds nobody for it', go(('idle', i, 15, some)))]
            x = vs[j]
            if not S[x][LISTED] or not self.seats[x][2] or not self.rings(S, I, x) or S[x][IDLE] != 1: return [('.', go(('pass', i, j + 1, some)))]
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
            o = self.seats[x][1]; q = T_[o]; T_[o] = (q[0], 1, q[2], q[3]); io(k, LOCK, -1)
            return [('wakes it', go(('idle', i + 1, 0, some)))]
        if op == 'rings': # `woken_look`, with the lock
            i, j, some = pc[1:]
            w = own[i]; k = self.seats[w][0]; vs = self.of_io[k]
            if j == 0:
                if not self.takes(I, w): io(k, LOCK, -1); return [('may not take it any more', go(('idle', i, 16, some)))] if self.on['own'] else [('forgets it', go(('idle', i, 16, some)))] if not io(k, LAID, 0) else []
                if self.on['first']: io(k, LAID, 0)
                return [('begins to look', go(('rings', i, 1, some)))]
            if j <= len(vs):
                v = vs[j - 1]; n = S[v][RING]
                if v == w or not n: return [('.', go(('rings', i, j + 1, some)))]
                seat(v, RING, n // 2); n -= n // 2
                return [(f'takes {n} from the ring of seat {v}', go(('rest', i, 0, some, n)))]
            return [('found none', go(('rest', i, 0, some, 0)))]
        if op == 'rest': # whether anything is left, then it is done with the lock
            i, j, some, n = pc[1:]
            w = own[i]; k = self.seats[w][0]; vs = self.of_io[k]
            if j == 0 and not self.on['first']: io(k, LAID, 0)
            if j < len(vs) and self.on['rest']:
                if j == 0 and not self.on['first']: return [('forgets it', go(('rest', i, 1, some, n)))]
                if not S[vs[j]][RING]: return [('.', go(('rest', i, j + 1, some, n)))]
                io(k, LAID, 1)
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
            if I[k][NFRESH] or I[k][LAID]: return [('sees that something is left', go(('call', 0, k, 1, ('late', i + 1, some))))]
            return [('sees nothing left', go(('late', i + 1, some)))]
        if op == 'look':
            i, j, some = pc[1:]
            w = own[i]; k = self.seats[w][0]; vs = self.of_io[k]
            if j == len(vs): io(k, LOCK, -1); return [('found none', go(('idle', i, 8, some)))]
            v = vs[j]
            on = go(('look', i, j + 1, some))
            if v == w or not S[v][LISTED] or not S[v][LIE]: return [('.', on)]
            r = [('leaves it there for now', on)]
            if self.on['default']: xs = [x for x in vs if x != v and S[x][LISTED] and S[x][IDLE] and self.lies_for(S, v, x)]
            else: xs = [w] # and whoever has less to do than that; here nobody has
            for x in xs: r.append((f'finds one at seat {v} for seat {x}', go(('give', i, v, x, j, some))))
            return r
        if op == 'give':
            i, v, x, j, some = pc[1:]
            k = self.seats[v][0]
            if not take(v, x): return [('too late', go(('look', i, j + 1, some)))]
            io(k, NFRESH, I_[k][NFRESH] - 1); io(k, LOCK, -1); give(x)
            return [(f'gives it to seat {x}', go(('begin', len(own), 1) if self.seats[x][1] == t else ('idle', i, 8, some)))]
        if op == 'ask':
            r = []
            if poked: r.append(('wakes', go(('begin', len(own) if posted else 0, 1), poked=0, posted=0, ready=1 if posted else ready)))
            else:
                r.append(('goes on with a task that waited', go(('busy', 0))))
                if pc[1]: r.append(('looks again', go(('idle', 0, 0))))
            return r
        if op == 'busy':
            i = pc[1]
            if i == len(own): return [('runs', go(('run',)))]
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
                if I[k][NFRESH] or (I[k][LAID] and self.on['leaves']): return [('sees that something is left', go(('call', 0, k, 1, ('busy', i + 1))))]
                return [('.', go(('busy', i + 1)))]
        raise Exception(pc)

    def bad(self, st):
        S, I, T, _ = st
        rest = []; soon = set() # they sleep; and the Ios of those who look again soon, but cannot do anything there
        for t, (pc, poked, posted, ready) in enumerate(T):
            if pc[0] in ('none', 'run'): continue
            if pc[0] == 'ask' and not poked:
                if not pc[1]: rest.append(t); continue
                # it looks again soon: that counts only if there is something it could do then
                if any(S[w][0] == 2 and self.helps(S, I, w) for w in self.threads[t]): return None
                rest.append(t); soon |= {self.seats[w][0] for w in self.threads[t]}; continue
            return None # it is on its way
        for v, (idle, listed, lie, ring) in enumerate(S):
            if T[self.seats[v][1]][0][0] != 'run': continue
            k = self.seats[v][0]
            for x in self.of_io[k] if ring else ():
                if x != v and self.seats[x][1] in rest and S[x][1] and self.takes(I, x):
                    return f'one that was woken lies at seat {v}, whose thread computes, and {self.name(self.seats[x][1])}, which may run it, sleeps'
            if not lie: continue
            for x in self.of_io[k]:
                if x != v and self.seats[x][1] in rest and any(self.may_run(x, r) for r in lie):
                    return f'a task lies at seat {v}, whose thread computes, and {self.name(self.seats[x][1])}, which may run it, sleeps'
            # Nobody who sleeps may run it, see above, and one could be hired. Whoever looks again soon stops then, and calls.
            if self.most[k] > I[k][5] and k not in soon:
                if all(T[self.seats[x][1]][0][0] in ('run', 'none') or self.seats[x][1] in rest for x in self.of_io[k]):
                    return f'a task lies at seat {v}, whose thread computes, nobody who may run it is idle, and nobody was hired'
        return None
    def helps(self, S, I, w):
        k = self.seats[w][0]
        if I[k][6] and any(S[v][3] for v in self.of_io[k] if v != w): # it takes it, or finds one who may
            if self.takes(I, w) or any(self.seats[x][2] and S[x][0] == 1 and self.rings(S, I, x) for x in self.of_io[k]): return True
        for v in self.of_io[k]:
            if v == w or not S[v][2]: continue
            xs = [x for x in self.of_io[k] if x != v and S[x][0] and self.lies_for(S, v, x)] if self.on['default'] else [w] if self.lies_for(S, v, w) else []
            if xs: return True
        return False

    def run(self, limit, way=False):
        """Of the states seen only a hash of 64 bits is kept: for 10 million of them the odds that two share one are 1 in 300,000."""
        seen = {self.first: None} if way else {hash(self.first)}
        todo = deque([self.first])
        while todo:
            st = todo.popleft()
            why = self.bad(st)
            if why: return len(seen), why, self.way(seen, st) if way else None
            for what, s in self.next(st):
                h = s if way else hash(s)
                if h not in seen:
                    if way: seen[s] = (st, what)
                    else: seen.add(h)
                    todo.append(s)
            if len(seen) > limit: return len(seen), None, None
        return len(seen), '', []
    def way(self, seen, st):
        w = []
        while seen[st]: st, what = seen[st]; w.append(what)
        return [x for x in reversed(w) if not x.endswith(' .')]

def one(setup, off=(), show=False, tasks=None):
    t = time.time()
    n, why, way = Model(**dict(SETUPS[setup], tasks=tasks or SETUPS[setup]['tasks']), off=off).run(10**9, show)
    print(f'{setup:6} {"without " + off[0] if off else "as it is":18} {n:9} states {time.time() - t:6.0f} s  {why or "holds"}', *tasks or (), flush=True)
    if show and why: print('\n'.join('    ' + x for x in way))
    return why

if __name__ == '__main__':
    import multiprocessing as mp
    a = sys.argv[1:]
    if a and a[0] != '-s' and a[0] not in PARTS: sys.exit(bool(one(a[0], tuple(a[1:2]), True)))
    named = a[0] if a and a[0] in PARTS else None
    jobs = [] if named else [(FIXES[f][0], (f,)) for f in FIXES]
    for s in [named] if named else [s for s in SETUPS if not a or s not in BIG]:
        jobs += [(s, (), False, list(x)) for x in PARTS[s]] if s in PARTS else [(s, ())]
    with mp.get_context('fork').Pool(min(4, mp.cpu_count()), maxtasksperchild=1) as p: r = p.starmap(one, jobs, chunksize=1)
    fail = [f'{j[0]} {"without " + j[1][0] if j[1] else "as it is"}' for j, why in zip(jobs, r) if bool(why) != bool(j[1])]
    print('NOT AS IT HAS TO BE: ' + ', '.join(fail) if fail else 'all as it has to be')
    sys.exit(bool(fail))
