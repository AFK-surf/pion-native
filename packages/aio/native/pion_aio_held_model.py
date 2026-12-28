#!/usr/bin/env python3
"""Every order in which the tasks of a thread can go to another one while one of them holds it (`pion_aio_held.h`).

A thread that has tasks runs one of them outside of the library: that one may compute for ever. Then the thread that watches shuts the
other one's gate, and hands all the others to a spare thread, for good. The one that computes goes on where it is, as if it were a
thread of its own. Once it calls something that may wait it goes back to the others, and its thread is a spare one. But one that is
bound to its thread (it has a `Mutex` or a `Batch`, or is in `on_one_thread`) waits right there. And so that nobody can keep it from
that, it hands on all the others itself before it waits for the first time. One that never waits, and calls something again and again,
may each time be back before the spare thread is there. So it lets the others go first with the next call that finds the gate shut.

What is to hold:
- The tasks are run by one thread at a time, and each task by one. One that is bound runs at one thread until it is free again.
- Nothing that can go on is forgotten: from each state on there is a way to one where nobody waits for a turn, though whoever computes
  does so for ever.
- Whoever goes on with the others has to be called first, and the system may have no thread. Then all stays as it was, and nothing is
  left without a thread. That is `Called`, a model of its own with two threads that lose their tasks at once.

One step is one access to what the threads share, and the lock (`g_watch_lock`) is a lock. To go in is two steps, a look at the gate and
a write to it: one instruction without a lock, or two of them, and somebody else may write in between. Whoever shuts the gate has the
system stop that thread for a moment (`membarrier`) before it looks whether the gate is still shut: so that look comes before the first
of the two or behind the second. What is only one thread's at that moment is one step.

  pion_aio_held_model.py                 all setups, and each fix taken back in turn, which has to be found
  pion_aio_held_model.py <setup> [fix]   one of them, with the shortest way there
"""
import sys, time
from collections import deque

# The tasks: `x`, `y`, `z` may go anywhere, `k` and `l` are bound now and then. `spares`: so many threads besides the first one.
# `bare`: a bound task waits among the others, as with `Fibers` by name, and may be kept from going on. `calls`: a spare thread is called first,
# comes later, and whoever calls may hear that there is none; else it is there at once. `quick`: this task only makes calls that never wait, and never
# computes for so long that a thread that was called for its others is there in time.
SETUPS = {
    'two':   dict(tasks='xy', spares=1, calls=True),
    'three': dict(tasks='xyz', spares=2),
    'bound': dict(tasks='xk', spares=2),
    'both':  dict(tasks='kl', spares=2),
    'mixed': dict(tasks='xyk', spares=3),
    'few':   dict(tasks='xk', spares=0, calls=True, some=True), # no thread can be had: then it goes on as it is
    'calls': dict(tasks='kl', spares=2, calls=True, some=True),
    'bare':  dict(tasks='xk', spares=1, bare=True, some=True),
    'quick': dict(tasks='xyz', spares=2, calls=True, quick='x'),
    'whose': None, # `Called`
}
# each is one thing the code does; without it the model has to find a state that must not be: in the setup named here
FIXES = {
    'halts': ('two',   'whoever shuts the gate has the other thread stopped for a moment'),
    'still': ('two',   'and has its tasks only if the gate is still shut then'),
    'asks':  ('two',   'who finds the gate shut asks, with the lock, whether its tasks are gone'),
    'takes': ('two',   'somebody takes the tasks from a thread that is held'),
    'gives': ('bound', 'who is bound hands on the others before it waits'),
    'stays': ('bound', 'and does not go back to them'),
    'bare':  ('bare',  'where one that is bound waits among the others they are not taken'),
    'after': ('two',   'a thread is a spare one only once it has given back the task it had'),
    'alone': ('calls', 'who is bound hands on the others only when none of them is bound as well'),
    'aside': ('two',   'what blocks and finds no thread runs behind the call, not in the middle of it'),
    'came':  ('two',   'who comes in in time says so, and whoever was called finds nothing to do'),
    'first': ('quick', 'and lets the others go first, or it would be in time for ever'),
    'giver': ('calls', 'who gave them away and hears that there is no thread takes them back only if nobody had them since'),
    'watch': ('calls', 'and the watch, that hears the same, leaves alone what was given away meanwhile'),
    'own':   ('whose', 'who comes takes only what it was called for'),
    'mine':  ('whose', 'and who hears that there is no thread ends its own call, not that of others'),
}
SHUT = -9 # of the gate; 0: open, 1: inside, SHUT + 1: it came in while that was shut
IS_SHUT = SHUT, SHUT + 1

class Search:
    """All states that `next` leads to. `bad` says what is wrong with one, and each of `goals` what there has to be a way to from everywhere:
    what is so when there is none, when it is reached, and whether by steps for which the system has another thread."""
    goals = ()
    def run(self, most=4_000_000):
        ids = {self.first: 0}; states = [self.first]; back = [[]]; came = [None]
        todo = deque([0])
        while todo:
            n = todo.popleft(); st = states[n]
            why = self.bad(st)
            if why: return len(ids), why, self.way(came, n)
            try: steps = self.next(st)
            except Exception as e:
                if type(e) is not Exception: raise
                return len(ids), str(e), self.way(came, n)
            for what, s in steps:
                k = ids.get(s)
                if k is None:
                    k = ids[s] = len(states); states.append(s); back.append([]); came.append((n, what)); todo.append(k)
                back[k].append((n, what.startswith('+')))
            if len(ids) > most: return len(ids), 'too many states', []
        for why, reached, more in self.goals:
            good = [reached(s) for s in states]
            todo = deque(i for i, g in enumerate(good) if g)
            while todo:
                for p, new in back[todo.popleft()]:
                    if not good[p] and (more or not new): good[p] = True; todo.append(p)
            for i, g in enumerate(good):
                if not g: return len(ids), why, self.way(came, i)
        return len(ids), '', []
    def way(self, came, n):
        w = []
        while came[n]: n, what = came[n]; w.append(what)
        return w[::-1]

class Model(Search):
    def __init__(self, tasks, spares, bare=False, some=False, calls=False, quick='', off=()):
        self.on = {k: k not in off for k in FIXES}
        self.names, self.n, self.bare, self.calls, self.quick = tasks, 1 + spares, bare, calls, quick
        # with `some` there may be too few threads, or one that is bound is kept from going on
        self.goals = () if some else (('something that can go on never does', lambda st: not any(w in ('line', 'post') for w, b in st[0]), True),)
        # a task: where it is ('line', 'post': another thread woke it, 'waits', 'at': a thread has it, 'alone': it waits at its own thread,
        # 'over'), whether it is bound, and to which thread
        F = tuple(('line', None) for _ in tasks)
        # a thread: what it does, its gate, the task that it kept as the others were taken
        T = ((('sched',), 1, None),) + ((('spare',), SHUT, None),) * spares
        # the others: whose they are, who goes on now, in line, woken elsewhere, whether that thread was told, and who called for one that takes them
        self.first = (F, T, (0, None, tuple(range(len(tasks))), (), 0, None), None, 'looks')

    def next(self, st):
        F0, T0, S0, lock, W = st
        by, cur, line, post, told, wants = S0
        out = []
        name = self.names
        def go(what, F=F0, T=T0, S=S0, L=lock, w=W): out.append((what, (F, T, S, L, w)))
        def th(t, pc, gate='as', held='as', T=T0):
            o = T[t]
            return T[:t] + ((pc, o[1] if gate == 'as' else gate, o[2] if held == 'as' else held),) + T[t + 1:]
        def fi(f, where, bound='as', F=F0): return F[:f] + ((where, F[f][1] if bound == 'as' else bound),) + F[f + 1:]
        spare = next((t for t in range(self.n) if T0[t][0] == ('spare',)), None)
        parked = any(w in ('line', 'post', 'waits') and b is not None for w, b in F0) # one that is bound, among the others

        # ---- the thread that watches ----
        if W == 'looks' and lock is None and self.on['takes'] and by is not None and wants is None and T0[by][1] in (0, *IS_SHUT): # that is all it sees
            go('the watch shuts the gate', T=th(by, T0[by][0], T0[by][1] or SHUT), L='w', w='shut')
        elif W == 'shut' and not (T0[by][0][0] == 'enters' and self.on['halts']): # that one is stopped before the instruction or behind it
            if T0[by][1] not in IS_SHUT and self.on['still']: go('the watch sees that it came in', L=None, w='looks')
            elif not (line or post or told) or (spare is None and not self.calls) or (parked and self.on['bare']):
                go('the watch leaves it', L=None, w='looks') # and the gate as it is
            elif self.calls: go('the watch is about to call for one', S=(by, cur, line, post, told, 'watch'), L=None, w='calls')
            else:
                T = th(by, T0[by][0], held=cur)
                go(f'the watch gives the others to {spare}', T=th(spare, ('sched',), 1, None, T),
                   S=(spare, None, line, post, told, None), L=None, w='looks')
        elif W == 'calls':
            if spare is not None: go(f'+ {spare} is called by the watch', T=th(spare, ('comes',)), w='looks')
            go('there is no thread for the watch', w='failed')
        elif W == 'failed' and lock is None:
            go('the watch hears of that', S=(by, cur, line, post, told, None if wants == 'watch' or not self.on['watch'] else wants), w='looks')

        # ---- what wakes those that wait ----
        for f, (where, bound) in enumerate(F0):
            if where == 'waits': go(f'{name[f]} is woken', F=fi(f, 'post'), S=(by, cur, line, post + (f,), 1, wants))
            if where == 'alone': go(f'{name[f]} is woken at its thread', F=fi(f, 'at'), T=th(bound, ('out', f)))

        # ---- the threads ----
        for t in range(self.n):
            pc, gate, held = T0[t]
            op = pc[0]
            if op == 'sched' or (op == 'asleep' and told): # it has the others, and nobody goes on
                if post or told: go(f'{t}: hears of {",".join(name[f] for f in post) or "nothing"}',
                                    F=tuple(('line', b) if w == 'post' else (w, b) for w, b in F0),
                                    T=th(t, ('sched',)), S=(by, None, line + post, (), 0, wants))
                elif line: go(f'{t}: goes on with {name[line[0]]}', F=fi(line[0], 'at'), T=th(t, ('in', line[0])),
                              S=(by, line[0], line[1:], post, told, wants))
                else: go(f'{t}: sleeps', T=th(t, ('asleep',)))
            elif op == 'in': # it leaves the library
                f = pc[1]
                go(f'{t}: {name[f]} goes out', T=th(t, ('out', f), 0))
            elif op == 'out':
                f = pc[1]
                if name[f] not in self.quick: go(f'{t}: {name[f]} computes for ever', T=th(t, ('stuck', f)))
                calls = ['short'] if name[f] in self.quick else ['short', 'waits', 'ends'] + (['binds', 'frees'] if name[f] in 'kl' else []) + ([] if self.on['aside'] else ['aside'])
                for call in calls:
                    if call in ('binds', 'frees') and (call == 'binds') != (F0[f][1] is None): continue
                    if call == 'ends' and F0[f][1] is not None: continue
                    go(f'{t}: {name[f]} looks at the gate ({call})', T=th(t, ('enters', f, gate, call)))
            elif op == 'enters':
                f, was, call = pc[1:]
                go(f'{t}: {name[f]} writes that it is in', T=th(t, ('inside' if was >= 0 else 'asks', f, call), 1 if was >= 0 else SHUT + 1))
            elif op == 'asks':
                f, call = pc[1:]
                if not self.on['asks']: go(f'{t}: {name[f]} goes on as if the others were there', T=th(t, ('inside', f, call), 1)); continue
                if lock is not None: continue
                if held is None:
                    go(f'{t}: {name[f]} still has the others', T=th(t, ('late' if self.on['first'] else 'inside', f, call), 1),
                       S=(by, cur, line, post, told, None if self.on['came'] else wants))
                elif call in ('short', 'aside'): go(f'{t}: {name[f]} does that alone', T=th(t, ('out', f), SHUT))
                elif call == 'binds': go(f'{t}: {name[f]} is bound', F=fi(f, 'at', t), T=th(t, ('out', f), SHUT))
                elif call == 'frees': go(f'{t}: {name[f]} is free', F=fi(f, 'at', None), T=th(t, ('out', f), SHUT))
                elif F0[f][1] is not None and self.on['stays']: go(f'{t}: {name[f]} waits alone', F=fi(f, 'alone'), T=th(t, ('alone', f), SHUT))
                elif self.on['after']: go(f'{t}: {name[f]} leaves its thread', T=th(t, ('gives', f, call), SHUT, None))
                else: go(f'{t}: is a spare one, and still has {name[f]}', T=th(t, ('spare',), SHUT, None))
            elif op == 'gives': # and goes on among the others with the same call. One that is over has that done there
                f, call = pc[1:]
                go(f'{t}: gives {name[f]} back', F=fi(f, 'post' if call == 'waits' else 'over'), T=th(t, ('spare',)),
                   S=(by, cur, line, post + ((f,) if call == 'waits' else ()), 1, wants))
            elif op == 'inside':
                f, call = pc[1:]
                if by != t: raise Exception('a thread without tasks is inside')
                rest = (by, None, line, post, told, wants)
                if (call == 'waits' and F0[f][1] is not None and not self.bare and (spare is not None or self.calls) and self.on['gives']
                        and not (parked and self.on['alone'])):
                    if lock is not None: continue
                    if self.calls: go(f'{t}: {name[f]} gives the others away', T=th(t, ('calls', f, call), SHUT, f),
                                      S=(None, None, line, post, told, t))
                    else: # the others go first, and then it waits as one that lost them
                        go(f'{t}: {name[f]} gives the others to {spare}', T=th(spare, ('sched',), 1, None, th(t, ('asks', f, call), SHUT, f)),
                           S=(spare, None, line, post, told, None))
                    continue
                # `keeps_turn`: one that is bound and goes round without a wait gives them away as well, and goes on
                if (call == 'short' and F0[f][1] is not None and not self.bare and (spare is not None or self.calls) and self.on['gives']
                        and not (parked and self.on['alone']) and lock is None):
                    if self.calls: go(f'{t}: {name[f]} gives the others away and goes on', T=th(t, ('calls', f, call), SHUT, f),
                                      S=(None, None, line, post, told, t))
                    else:
                        go(f'{t}: {name[f]} gives the others to {spare} and goes on', T=th(spare, ('sched',), 1, None, th(t, ('asks', f, call), SHUT, f)),
                           S=(spare, None, line, post, told, None))
                if call == 'aside': go(f'{t}: {name[f]} goes out in the middle of a call', T=th(t, ('blocks', f), 0))
                elif call == 'short': go(f'{t}: {name[f]} is through', T=th(t, ('in', f)))
                elif call == 'binds': go(f'{t}: {name[f]} is bound', F=fi(f, 'at', t), T=th(t, ('in', f)))
                elif call == 'frees': go(f'{t}: {name[f]} is free', F=fi(f, 'at', None), T=th(t, ('in', f)))
                elif call == 'ends': go(f'{t}: {name[f]} is over', F=fi(f, 'over'), T=th(t, ('sched',)), S=rest)
                else:
                    go(f'{t}: {name[f]} waits', F=fi(f, 'waits'), T=th(t, ('sched',)), S=rest)
                    go(f'{t}: {name[f]} lets others go first', F=fi(f, 'line'), T=th(t, ('sched',)), S=(by, None, line + (f,), post, told, wants))
            elif op == 'late': # and goes round again as soon as it has its turn. One that is bound gives them away, and goes on
                f, call = pc[1:]
                if (F0[f][1] is None or self.bare or not (spare is not None or self.calls) or (parked and self.on['alone']) or not self.on['gives']):
                    go(f'{t}: {name[f]} is late, and lets the others go first', F=fi(f, 'line'), T=th(t, ('sched',)), S=(by, None, line + (f,), post, told, wants))
                elif lock is not None: continue
                elif self.calls: go(f'{t}: {name[f]} is late, and gives the others away', T=th(t, ('calls', f, call), SHUT, f), S=(None, None, line, post, told, t))
                else: go(f'{t}: {name[f]} is late, and gives the others to {spare}', T=th(spare, ('sched',), 1, None, th(t, ('asks', f, call), SHUT, f)),
                         S=(spare, None, line, post, told, None))
            elif op == 'blocks': go(f'{t}: {name[f]} ends that call', T=th(t, ('out', pc[1]), 0))
            elif op == 'comes' and lock is None:
                if wants is not None and by is not None and cur is not None and name[cur] in self.quick: continue # that one is back before this
                if wants is None: go(f'{t}: finds nothing to do', T=th(t, ('spare',))); continue
                T = T0
                if by is not None:
                    if T0[by][1] >= 0: raise Exception('a thread loses its tasks, and its gate is open')
                    T = th(by, T0[by][0], held=cur)
                go(f'{t}: takes the others', T=th(t, ('sched',), 1, None, T), S=(t, None, line, post, told, None))
            elif op == 'calls':
                f, call = pc[1:]
                if spare is not None: go(f'+ {spare} is called by {t}', T=th(spare, ('comes',), T=th(t, ('asks', f, call))))
                go(f'{t}: there is no thread', T=th(t, ('failed', f, call)))
            elif op == 'failed' and lock is None:
                f, call = pc[1:]
                if wants == t if self.on['giver'] else wants is not None: # and waits among them
                    if wants != t: raise Exception('who takes them back finds them as another thread left them')
                    go(f'{t}: takes the others back', T=th(t, ('inside', f, 'among'), 1, None), S=(t, f, line, post, told, None))
                else: go(f'{t}: somebody else had them', T=th(t, ('asks', f, call)))
        return out

    def bad(self, st):
        F, T, S, lock, W = st
        if any(pc[0] in ('sched', 'asleep') and S[0] != t for t, (pc, g, h) in enumerate(T)): return 'two threads have the tasks'
        if S[0] is None and not any(pc[0] in ('comes', 'calls', 'failed') for pc, g, h in T): return 'nobody goes on with the others'
        runs = ('in', 'out', 'stuck', 'enters', 'asks', 'late', 'inside', 'gives', 'calls', 'failed', 'blocks')
        at = [(pc[1], t) for t, (pc, g, h) in enumerate(T) if pc[0] in runs]
        if len({f for f, t in at}) < len(at): return 'a task runs on two threads'
        for f, t in at:
            if F[f][1] not in (None, t): return f'{self.names[f]} runs at a thread that is not its own'
        for f, (where, b) in enumerate(F):
            if where == 'at' and all(f != g for g, t in at): return f'nobody has {self.names[f]}'
        return None

class Called(Search):
    """Two threads with tasks, and who is called for whom. A thread gives its tasks away, or is held up while it is outside. One that loses them
    is as good as a new one here. A look of the watch sees one of them, or both, and calls for one after the other."""
    N = 4
    def __init__(self, off=()):
        self.on = {k: k not in off for k in FIXES}
        self.first = ((('in', 0), ('in', 1)) + (('spare',),) * (self.N - 2), ((0, None), (1, None)), None)
        self.goals = (
            ('nobody goes on with some, once there is no thread any more', lambda st: all(by is not None for by, w in st[1]), False),
            ('one that holds its thread keeps the others for ever',
             lambda st: all(by is not None and st[0][by][0] != 'stuck' for by, w in st[1]), True))

    def next(self, st):
        T0, S0, W = st
        out = []
        def go(what, T=T0, S=S0, w=W): out.append((what, (T, S, w)))
        def th(t, pc, T=T0): return T[:t] + (pc,) + T[t + 1:]
        def sc(i, by, wants, S=S0): return S[:i] + ((by, wants),) + S[i + 1:]
        spare = next((t for t in range(self.N) if T0[t] == ('spare',)), None)
        def calls(S, what): # the next one that the watch saw
            i = next((i for i, (by, w) in enumerate(S) if w == 'seen'), None)
            return (S, None) if i is None else (sc(i, S[i][0], 'watch', S), ('calls', i))
        if W is None:
            held = [i for i, (by, w) in enumerate(S0) if by is not None and w is None and T0[by][0] in ('out', 'stuck')]
            for some in [held] + [[i] for i in held if len(held) > 1]:
                S = S0
                for i in some: S = sc(i, S[i][0], 'seen', S)
                if some: S, w = calls(S, ''); go(f'the watch sees {some}', S=S, w=w)
        elif W[0] == 'calls':
            if spare is not None: S, w = calls(S0, ''); go(f'+ {spare} is called for {W[1]} by the watch', T=th(spare, ('comes', W[1])), S=S, w=w)
            go(f'there is no thread for {W[1]}', w=('failed', W[1]))
        else: go('the watch hears of that', w=None, S=tuple(
            (by, None if w == 'seen' or not self.on['mine'] or (i == W[1] and w == 'watch') else w) for i, (by, w) in enumerate(S0)))
        for t in range(self.N):
            op, i = T0[t][0], T0[t][-1]
            if op == 'in':
                go(f'{t}: goes out', T=th(t, ('out', i)))
                go(f'{t}: gives {i} away', T=th(t, ('calls', i)), S=sc(i, None, t))
            elif op == 'out':
                go(f'{t}: computes for ever', T=th(t, ('stuck', i)))
                go(f'{t}: comes in', T=th(t, ('in', i)), S=sc(i, t, None))
            elif op == 'calls':
                if spare is not None: go(f'+ {spare} is called for {i} by {t}', T=th(spare, ('comes', i), th(t, ('spare',))))
                go(f'{t}: there is no thread for {i}', T=th(t, ('failed', i)))
            elif op == 'failed':
                if S0[i][1] == t: go(f'{t}: takes {i} back', T=th(t, ('in', i)), S=sc(i, t, None))
                else: go(f'{t}: somebody else had {i}', T=th(t, ('spare',)))
            elif op == 'comes':
                if not self.on['own']: i = next((k for k, (by, w) in enumerate(S0) if w is not None), i)
                by, wants = S0[i]
                if wants is None: go(f'{t}: finds nothing to do', T=th(t, ('spare',)))
                else: go(f'{t}: goes on with {i}', T=th(t, ('in', i), T0 if by is None else th(by, ('spare',))), S=sc(i, t, None))
        return out

    def bad(self, st):
        for t, pc in enumerate(st[0]):
            if pc[0] in ('in', 'out', 'stuck') and st[1][pc[1]][0] != t: return 'two threads have the same tasks'

def one(setup, off=(), show=False):
    t = time.time()
    n, why, way = (Called(off=off) if setup == 'whose' else Model(**SETUPS[setup], off=off)).run()
    print(f'{setup:6} {"without `" + off[0] + "`" if off else "as it is":16} {n:8} states {time.time() - t:4.0f} s  {why or "holds"}', flush=True)
    if show and why: print('\n'.join('    ' + x for x in way))
    return why

if __name__ == '__main__':
    import multiprocessing as mp
    a = sys.argv[1:]
    if a: sys.exit(bool(one(a[0], tuple(a[1:2]), True)))
    jobs = [(FIXES[f][0], (f,)) for f in FIXES] + [(s, ()) for s in SETUPS]
    with mp.get_context('fork').Pool(min(4, mp.cpu_count())) as p: r = p.starmap(one, jobs, chunksize=1)
    fail = [f'{j[0]} {"without " + j[1][0] if j[1] else "as it is"}' for j, why in zip(jobs, r) if bool(why) != bool(j[1])]
    print('NOT AS IT HAS TO BE: ' + ', '.join(fail) if fail else 'all as it has to be')
    sys.exit(bool(fail))
